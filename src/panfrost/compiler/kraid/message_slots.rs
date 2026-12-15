// Copyright © 2026 Collabora, Ltd.
// Copyright © 2026 Arm Ltd.
// SPDX-License-Identifier: MIT

use crate::debug::{DEBUG, DebugFlags};
use crate::flow::FlowWaitBit;
use crate::ir::*;
use crate::ops::{MemoryEffect, OpNop, VaryingUpdateMode};
use compiler::dataflow::ForwardDataflow;
use std::cmp::Reverse;

#[derive(Default)]
struct Slot {
    count: usize,
    wait_ip: Option<usize>,
}

fn slot_wait_bit(slot: usize) -> FlowWaitBit {
    match slot {
        0 => FlowWaitBit::Slot0,
        1 => FlowWaitBit::Slot1,
        2 => FlowWaitBit::Slot2,
        _ => unreachable!(),
    }
}

fn fixed_wait_slot(i: &Instr) -> Option<usize> {
    match i.op {
        Op::ATest(_) => Some(0),
        _ => None,
    }
}

#[derive(Clone, Copy, Default, PartialEq, Eq)]
struct ScoreboardState {
    write: [u128; 3],
    mem_read: u8,
    mem_write: u8,
    varying: u8,
}

impl ScoreboardState {
    fn join(&mut self, other: &Self) {
        for s in 0..3 {
            self.write[s] |= other.write[s];
        }
        self.mem_read |= other.mem_read;
        self.mem_write |= other.mem_write;
        self.varying |= other.varying;
    }

    fn slot_pending(&self, slot: usize) -> bool {
        let bit = 1u8 << slot;
        self.write[slot] != 0
            || ((self.mem_read | self.mem_write | self.varying) & bit) != 0
    }

    fn pop_slot(&mut self, slot: usize) -> u8 {
        let bit = 1u8 << slot;
        self.write[slot] = 0;
        self.mem_read &= !bit;
        self.mem_write &= !bit;
        self.varying &= !bit;
        bit
    }

    fn wait_for_instr(&mut self, instr: &Instr) -> u8 {
        let mut wait_mask = 0u8;

        if matches!(&instr.op, Op::Barrier(_) | Op::ScheduleBarrier(_)) {
            for s in 0..3 {
                if self.slot_pending(s) {
                    wait_mask |= self.pop_slot(s);
                }
            }
            return wait_mask;
        }

        let mut reg_mask = 0u128;
        for reg in instr.op.iter_reg_defs().chain(instr.op.iter_reg_uses()) {
            for r in reg.reg_range() {
                reg_mask |= 1u128 << r;
            }
        }
        if reg_mask != 0 {
            for s in 0..3 {
                if (self.write[s] & reg_mask) != 0 {
                    wait_mask |= self.pop_slot(s);
                }
            }
        }

        let mem_conflict = match instr.op.memory_effect() {
            MemoryEffect::None | MemoryEffect::ConstRead => 0,
            MemoryEffect::Read => self.mem_write,
            MemoryEffect::Write | MemoryEffect::ReadWrite => {
                self.mem_read | self.mem_write
            }
        };
        if mem_conflict != 0 {
            for s in 0..3 {
                if (mem_conflict & (1u8 << s)) != 0 {
                    wait_mask |= self.pop_slot(s);
                }
            }
        }

        if matches!(
            instr.op.var_update_mode(),
            VaryingUpdateMode::Store | VaryingUpdateMode::Clobber
        ) && self.varying != 0
        {
            for s in 0..3 {
                if (self.varying & (1u8 << s)) != 0 {
                    wait_mask |= self.pop_slot(s);
                }
            }
        }

        wait_mask
    }

    fn push_message(&mut self, instr: &Instr) {
        let Some(slot) = instr.flow.get_msg_slot_idx() else {
            return;
        };
        let s = usize::from(slot);
        let bit = 1u8 << s;

        for reg in instr.op.iter_reg_defs() {
            for r in reg.reg_range() {
                self.write[s] |= 1u128 << r;
            }
        }

        match instr.op.memory_effect() {
            MemoryEffect::None | MemoryEffect::ConstRead => {}
            MemoryEffect::Read => self.mem_read |= bit,
            MemoryEffect::Write => self.mem_write |= bit,
            MemoryEffect::ReadWrite => {
                self.mem_read |= bit;
                self.mem_write |= bit;
            }
        }

        if instr.op.var_update_mode() != VaryingUpdateMode::None {
            self.varying |= bit;
        }
    }

    fn drain_varying(&mut self) -> u8 {
        let mut wait_mask = 0u8;
        if self.varying != 0 {
            for s in 0..3 {
                if (self.varying & (1u8 << s)) != 0 {
                    wait_mask |= self.pop_slot(s);
                }
            }
        }
        wait_mask
    }
}

fn apply_wait_mask(flow: &mut FlowCtrl, wait_mask: u8) {
    for s in 0..3 {
        if (wait_mask & (1u8 << s)) != 0 {
            flow.set_wait_bit(slot_wait_bit(s));
        }
    }
}

fn calc_message_deadlines_in_bb(
    model: &dyn Model,
    block: &BasicBlock,
) -> Vec<Option<usize>> {
    let reg_count = model.max_reg_count();
    let mut deadlines = vec![None; block.instrs.len()];
    let mut next_access = vec![None; reg_count as usize];
    let mut next_load = None;
    let mut next_store = None;
    let mut next_barrier = None;
    let mut next_ld_var = None;

    for (ip, instr) in block.instrs.iter().enumerate().rev() {
        let effect = instr.op.memory_effect();
        let var_usage = instr.op.var_update_mode();

        if model.op_is_message(&instr.op) {
            let next_reg_access = instr
                .op
                .iter_reg_defs()
                .flat_map(RegRef::reg_range)
                .filter_map(|reg| next_access[usize::from(reg)])
                .min();

            let next_mem_hazard = match effect {
                MemoryEffect::None | MemoryEffect::ConstRead => None,
                MemoryEffect::Read => next_store,
                MemoryEffect::Write | MemoryEffect::ReadWrite => {
                    [next_load, next_store].into_iter().flatten().min()
                }
            };

            // All LD_VAR has a hidden register, we only care about WaR/WaW.
            // RaW is handled for us in hw
            let next_hidden_reg_hazard = match var_usage {
                VaryingUpdateMode::Store | VaryingUpdateMode::Clobber => {
                    next_ld_var
                }
                _ => None,
            };

            deadlines[ip] = [
                next_reg_access,
                next_mem_hazard,
                next_barrier,
                next_hidden_reg_hazard,
            ]
            .into_iter()
            .flatten()
            .min();
        }

        if matches!(instr.op, Op::Barrier(_) | Op::ScheduleBarrier(_)) {
            next_barrier = Some(ip);
        }

        match effect {
            MemoryEffect::None | MemoryEffect::ConstRead => (),
            MemoryEffect::Read => next_load = Some(ip),
            MemoryEffect::Write => next_store = Some(ip),
            MemoryEffect::ReadWrite => {
                next_load = Some(ip);
                next_store = Some(ip);
            }
        }

        if var_usage != VaryingUpdateMode::None {
            next_ld_var = Some(ip);
        }

        for reg in instr.op.iter_reg_defs().chain(instr.op.iter_reg_uses()) {
            for reg_index in reg.reg_range() {
                next_access[reg_index as usize] = Some(ip);
            }
        }
    }

    deadlines
}

impl Shader<'_> {
    pub fn assign_message_slots(&mut self) {
        if DEBUG.contains(DebugFlags::SERIAL) {
            for b in self.blocks.iter_mut() {
                for i in b.instrs.iter_mut() {
                    if matches!(&i.op, Op::Barrier(_)) {
                        i.flow.set_wait_bit(FlowWaitBit::Barrier);
                    } else if self.model.op_is_message(&i.op) {
                        i.flow.set_msg_slot_idx(0);
                        i.flow.set_wait_bit(FlowWaitBit::Slot0);
                    }
                }
                // Remove virtual schedule barriers.
                b.instrs.retain(|instr| {
                    !matches!(&instr.op, Op::ScheduleBarrier(_))
                });
            }
            return;
        }

        debug_assert!(self.model.max_reg_count() <= 128);

        // Pass 1: Assign message slots (0..3) using intra-BB deadline affinity
        // and round-robin spread for cross-BB messages so independent loads
        // overlapping across branches do not alias onto the same slot.
        let mut cross_bb_rr = 0usize;
        for block in self.blocks.iter_mut() {
            let deadlines = calc_message_deadlines_in_bb(self.model, block);
            let mut slots: [Slot; 3] = Default::default();

            for ip in 0..block.instrs.len() {
                if block.instrs[ip].flow.get_end_shader() {
                    break;
                }

                for slot in &mut slots {
                    if slot.wait_ip == Some(ip) {
                        *slot = Slot::default();
                    }
                }

                if matches!(&block.instrs[ip].op, Op::Barrier(_)) {
                    block.instrs[ip].flow.set_wait_bit(FlowWaitBit::Barrier);
                    continue;
                }
                if !self.model.op_is_message(&block.instrs[ip].op) {
                    continue;
                }

                let deadline = deadlines[ip];
                let slot_idx = fixed_wait_slot(&block.instrs[ip])
                    .unwrap_or_else(|| {
                        if deadline.is_some() {
                            slots
                                .iter()
                                .enumerate()
                                .min_by_key(|(_, slot)| {
                                    (
                                        Reverse(slot.wait_ip == deadline),
                                        slot.count,
                                    )
                                })
                                .map(|(idx, _)| idx)
                                .unwrap()
                        } else {
                            let idx = cross_bb_rr % 3;
                            cross_bb_rr = cross_bb_rr.wrapping_add(1);
                            idx
                        }
                    });

                block.instrs[ip].flow.set_msg_slot_idx(slot_idx as u8);

                let slot = &mut slots[slot_idx];
                slot.count += 1;
                if let Some(deadline) = deadline {
                    slot.wait_ip = Some(
                        slot.wait_ip.map_or(deadline, |old| old.min(deadline)),
                    );
                }
            }
        }

        // Pass 2: Global CFG forward dataflow to propagate pending message
        // writes, memory ops, and varying hidden-register usage across basic
        // block boundaries without stalling at every block exit.
        let num_blocks = self.blocks.len();
        let mut state_in = vec![ScoreboardState::default(); num_blocks];
        let mut state_out = vec![ScoreboardState::default(); num_blocks];
        let model = self.model;

        ForwardDataflow {
            cfg: &self.blocks,
            block_in: &mut state_in[..],
            block_out: &mut state_out[..],
            transfer: |_bi, block, out_st, in_st| {
                let old = *out_st;
                let mut st = *in_st;
                let mut ended = false;
                for instr in &block.instrs {
                    if instr.flow.get_end_shader() {
                        ended = true;
                        break;
                    }
                    let _ = st.wait_for_instr(instr);
                    if model.op_is_message(&instr.op) {
                        st.push_message(instr);
                    }
                }
                if !ended {
                    // Drain varying hidden registers at block exit to remain
                    // safe under quad divergence across branches.
                    let _ = st.drain_varying();
                } else {
                    st = ScoreboardState::default();
                }
                *out_st = st;
                *out_st != old
            },
            join: |in_st, pred_out| in_st.join(pred_out),
        }
        .solve();

        // Pass 3: Materialize the exact required waits in each block and drop
        // virtual schedule barriers.
        for (bi, block) in self.blocks.iter_mut().enumerate() {
            let mut st = state_in[bi];
            let mut out_instrs = Vec::with_capacity(block.instrs.len());
            let mut ended = false;

            for instr in block.instrs.drain(..) {
                if instr.flow.get_end_shader() {
                    out_instrs.push(instr);
                    ended = true;
                    break;
                }

                let wait_mask = st.wait_for_instr(&instr);
                if wait_mask != 0 {
                    let can_attach_prev = out_instrs.last().is_some_and(|p| {
                        !matches!(
                            &p.op,
                            Op::Barrier(_)
                                | Op::ScheduleBarrier(_)
                                | Op::Branch(_)
                        ) && !p.flow.get_end_shader()
                            && !p.flow.get_reconverge()
                            && !p.flow.get_discard()
                    });
                    if can_attach_prev {
                        let prev = out_instrs.last_mut().unwrap();
                        apply_wait_mask(&mut prev.flow, wait_mask);
                    } else {
                        let mut nop = Instr::from(OpNop {});
                        apply_wait_mask(&mut nop.flow, wait_mask);
                        out_instrs.push(nop);
                    }
                }

                if matches!(&instr.op, Op::ScheduleBarrier(_)) {
                    continue;
                }

                if model.op_is_message(&instr.op) {
                    st.push_message(&instr);
                }

                out_instrs.push(instr);
            }

            if !ended {
                let var_wait = st.drain_varying();
                if var_wait != 0 {
                    if let Some(last) = out_instrs.last_mut() {
                        if !last.flow.get_end_shader() {
                            apply_wait_mask(&mut last.flow, var_wait);
                        }
                    }
                }
            }

            block.instrs = out_instrs;
        }
    }
}
