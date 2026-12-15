// Copyright © 2026 Arm Ltd.
// Copyright © 2026 Collabora, Ltd.
// SPDX-License-Identifier: MIT

use compiler::dataflow::{BackwardDataflow, ForwardDataflow};

use crate::flow::FlowWaitBit;
use crate::ir::*;
use crate::ops::{OpNop, TexGradientCoordMode, TexLodMode};

#[derive(Clone, Copy, PartialEq, Eq)]
pub enum SlotState {
    Unknown,
    Signaled,
    Waited,
}

impl SlotState {
    pub fn then(&mut self, other: Self) {
        *self = match (*self, other) {
            (a, SlotState::Unknown) => a,
            (_, b) => b,
        };
    }

    pub fn join(&mut self, other: Self) {
        *self = match (*self, other) {
            (SlotState::Unknown, a) | (a, SlotState::Unknown) => a,
            (SlotState::Waited, SlotState::Waited) => SlotState::Waited,
            _ => SlotState::Signaled,
        };
    }
}

#[derive(Clone, Copy, PartialEq, Eq)]
struct WaitSlots {
    resource: SlotState,
    zs: SlotState,
    barrier: SlotState,
}

impl WaitSlots {
    pub fn unknown() -> Self {
        Self {
            barrier: SlotState::Unknown,
            resource: SlotState::Unknown,
            zs: SlotState::Unknown,
        }
    }

    pub fn signaled() -> Self {
        Self {
            barrier: SlotState::Signaled,
            resource: SlotState::Signaled,
            zs: SlotState::Signaled,
        }
    }

    pub fn issue(&mut self, instr: &Instr) {
        if matches!(&instr.op, Op::Barrier(_)) {
            self.barrier = SlotState::Signaled;
        }
    }

    pub fn wait_bit(&mut self, bit: FlowWaitBit) {
        match bit {
            FlowWaitBit::Resource => {
                self.resource = SlotState::Waited;
            }
            FlowWaitBit::ZS => {
                self.zs = SlotState::Waited;
            }
            FlowWaitBit::Barrier => {
                self.barrier = SlotState::Waited;
                // resource is used to wait on read-only resources
                // barrier is used to wait on both read-only and read-write resources
                // so it effectively waits for both
                self.resource = SlotState::Waited;
                // barrier also waits for dependency slot 6
                self.zs = SlotState::Waited;
            }
            _ => {}
        }
    }

    pub fn wait(&mut self, flow: FlowCtrl) {
        for bit in
            [FlowWaitBit::Resource, FlowWaitBit::ZS, FlowWaitBit::Barrier]
        {
            if flow.get_wait_bit(bit) {
                self.wait_bit(bit);
            }
        }
    }

    pub fn is_waited(&self, bit: FlowWaitBit) -> bool {
        let slot = match bit {
            FlowWaitBit::Resource => self.resource,
            FlowWaitBit::ZS => self.zs,
            FlowWaitBit::Barrier => self.barrier,
            _ => return false,
        };
        slot == SlotState::Waited
    }

    pub fn then(&mut self, other: Self) {
        self.resource.then(other.resource);
        self.zs.then(other.zs);
        self.barrier.then(other.barrier);
    }

    pub fn join(&mut self, other: Self) {
        self.resource.join(other.resource);
        self.zs.join(other.zs);
        self.barrier.join(other.barrier);
    }
}

fn dce_flow(shader: &mut Shader) {
    let cfg = &shader.blocks;
    // First pass: gather waits per-block
    let block_usage: Vec<_> = cfg
        .iter()
        .map(|b| {
            b.instrs.iter().fold(WaitSlots::unknown(), |mut s, instr| {
                s.issue(instr);
                s.wait(instr.flow);
                s
            })
        })
        .collect();

    // Second pass: forward dataflow to get the initial register state for each
    //              block
    let mut reg_in = vec![WaitSlots::unknown(); cfg.len()];
    let mut reg_out = vec![WaitSlots::unknown(); cfg.len()];
    reg_in[0] = WaitSlots::signaled();
    if shader.info.is_blend {
        // blend shaders come from a BLEND call, those require a zs + barrier
        // wait, so we can clear those slots
        reg_in[0].wait_bit(FlowWaitBit::Barrier);
    }
    ForwardDataflow {
        cfg,
        block_in: &mut reg_in[..],
        block_out: &mut reg_out[..],
        transfer: |block_idx, _block, live_out, live_in| {
            let old = *live_out;
            let mut state = *live_in;
            state.then(block_usage[block_idx]);
            *live_out = state;

            *live_out != old
        },
        join: |live_in, pred_live_out| live_in.join(*pred_live_out),
    }
    .solve();

    // Third pass: Remove useless waits
    for (bi, block) in shader.blocks.iter_mut().enumerate() {
        let mut state = reg_in[bi];
        for instr in &mut block.instrs {
            state.issue(instr);
            for bit in
                [FlowWaitBit::ZS, FlowWaitBit::Resource, FlowWaitBit::Barrier]
            {
                if state.is_waited(bit) {
                    instr.flow.take_wait_bit(bit);
                }
            }
            state.wait(instr.flow);
        }
    }
}

fn merge_waits(shader: &mut Shader) {
    for block in &mut shader.blocks {
        for i in (1..block.instrs.len()).rev() {
            if !matches!(block.instrs[i].op, Op::Nop(_)) {
                continue;
            }
            let nop_flow = block.instrs[i].flow;
            if nop_flow.get_end_shader()
                || nop_flow.get_discard()
                || nop_flow.get_reconverge()
                || nop_flow == FlowCtrl::NONE
            {
                continue;
            }

            let prev_flow = &mut block.instrs[i - 1].flow;

            // In theory we can promote a .wait_resource into a .barrier but that
            // is not useful in practice (as it also waits for r/w resources)
            if nop_flow.get_wait_bit(FlowWaitBit::Resource)
                && prev_flow.wait != 0
            {
                continue;
            }

            prev_flow.wait |= nop_flow.wait;
            block.instrs[i].flow.wait = 0;
        }

        block.instrs.retain(|i| {
            i.flow != FlowCtrl::NONE || !matches!(i.op, Op::Nop(_))
        });
    }
}

fn has_nop_end(block: &BasicBlock) -> bool {
    block
        .instrs
        .last()
        .is_some_and(|i| matches!(&i.op, Op::Nop(_)) && i.flow.get_end_shader())
}

/// This pass will remove NOP.end instructions if the .end modifier can
/// be encoded on the instruction before. Barriers at the end of shaders
/// are also safe to remove.
fn merge_end(shader: &mut Shader) {
    for block in &mut shader.blocks {
        if !has_nop_end(block) || block.instrs.len() == 0 {
            continue;
        }

        let nop_end = block.instrs.pop().unwrap();

        while block
            .instrs
            .last()
            .is_some_and(|i| matches!(i.op, Op::Barrier(_)))
        {
            block.instrs.pop();
        }

        if let Some(last) = block.instrs.last_mut() {
            let slot = last.flow.get_msg_slot_idx();
            last.flow = FlowCtrl::NONE;
            if let Some(slot) = slot {
                last.flow.set_msg_slot_idx(slot);
            }
            last.flow.set_end_shader();
        } else {
            block.instrs.push(nop_end);
        }
    }
}

fn op_uses_helpers(op: &Op) -> bool {
    match op {
        Op::TexSingle(op) => matches!(
            op.lod_mode,
            TexLodMode::Computed
                | TexLodMode::ComputedForceDelta
                | TexLodMode::ComputedBias
                | TexLodMode::ComputedBiasForceDelta
        ),
        Op::VarTexBufSingle(op) => op.lod_mode == TexLodMode::Computed,
        Op::TexGradient(op) => op.coord_mode != TexGradientCoordMode::Derivative,
        Op::Clper(_) | Op::WMask(_) => true,
        _ => false,
    }
}

fn flow_is_free_for_discard(instr: &Instr) -> bool {
    !matches!(instr.op, Op::Branch(_))
        && instr.flow.wait == 0
        && !instr.flow.get_reconverge()
        && !instr.flow.get_discard()
        && !instr.flow.get_end_shader()
}

/// Insert and merge `.discard` flow control in fragment shaders to terminate
/// helper invocations as soon as they are no longer needed by implicit-LOD
/// texture ops, derivatives, or quad/subgroup ops.
fn insert_helper_discards(shader: &mut Shader) {
    if !shader.info.is_fragment
        || shader.info.is_blend
        || shader.blocks.len() == 0
    {
        return;
    }

    let cfg = &shader.blocks;
    let num_blocks = cfg.len();
    let block_uses_helpers: Vec<bool> = cfg
        .iter()
        .map(|b| b.instrs.iter().any(|i| op_uses_helpers(&i.op)))
        .collect();

    let mut helpers_in = vec![false; num_blocks];
    let mut helpers_out = vec![false; num_blocks];

    BackwardDataflow {
        cfg,
        block_in: &mut helpers_in[..],
        block_out: &mut helpers_out[..],
        transfer: |bi, _, h_in, h_out| {
            let new_in = *h_out || block_uses_helpers[bi];
            let changed = new_in != *h_in;
            *h_in = new_in;
            changed
        },
        join: |h_out, succ_in| {
            *h_out |= *succ_in;
        },
    }
    .solve();

    let mut discard_at_start = vec![false; num_blocks];
    if !helpers_in[0] {
        discard_at_start[0] = true;
    }
    for bi in 1..num_blocks {
        if helpers_in[bi] {
            continue;
        }
        let preds = cfg.pred_indices(bi);
        if preds.len() == 1 && helpers_out[preds[0]] {
            discard_at_start[bi] = true;
        }
    }

    let is_exit: Vec<bool> = (0..num_blocks)
        .map(|bi| cfg.succ_indices(bi).is_empty())
        .collect();

    for (bi, block) in shader.blocks.iter_mut().enumerate() {
        if block.instrs.is_empty() {
            continue;
        }

        if discard_at_start[bi] {
            // Merge into the first free instruction in the block; if none
            // exists, only emit a NOP.discard if this is not a shader exit.
            if let Some(instr) =
                block.instrs.iter_mut().find(|i| flow_is_free_for_discard(i))
            {
                instr.flow.set_discard();
            } else if !is_exit[bi] {
                let mut nop = Instr::from(OpNop {});
                nop.flow.set_discard();
                block.instrs.insert(0, nop);
            }
            continue;
        }

        if helpers_in[bi] && !helpers_out[bi] {
            let Some(last_helper_ip) =
                block.instrs.iter().rposition(|i| op_uses_helpers(&i.op))
            else {
                continue;
            };

            // `.discard` takes effect after the instruction executes, so try
            // attaching it to `last_helper_ip` itself first, then merge down
            // into the first following free instruction.
            if flow_is_free_for_discard(&block.instrs[last_helper_ip]) {
                block.instrs[last_helper_ip].flow.set_discard();
            } else if let Some(instr) = block.instrs[last_helper_ip + 1..]
                .iter_mut()
                .find(|i| flow_is_free_for_discard(i))
            {
                instr.flow.set_discard();
            } else if !is_exit[bi] {
                let mut nop = Instr::from(OpNop {});
                nop.flow.set_discard();
                block.instrs.insert(last_helper_ip + 1, nop);
            }
        }
    }
}

impl Shader<'_> {
    /// This pass optimizes and merges flow wait bits.
    ///
    /// 1. Performs data-flow analysis to remove waits on already waited slots
    /// 2. Merges NOP waits into previous instructions where possible
    /// 3. Merges NOP.end with the previous instructions
    /// 4. Inserts and merges helper-invocation `.discard` flow control
    pub fn opt_flow(&mut self) {
        dce_flow(self);
        merge_waits(self);
        merge_end(self);
        insert_helper_discards(self);
    }
}
