// Copyright © 2026 Collabora, Ltd.
// SPDX-License-Identifier: MIT

use crate::census::{self, ScheduleStats};
use crate::debug::{DEBUG, DebugFlags};
use crate::ir::*;
use crate::liveness::*;
use crate::ops::{MemoryEffect, VaryingUpdateMode};
use crate::ssa_value::SSAValueAllocator;
use compiler::bitset::BitSet;
use rustc_hash::FxHashMap;
use std::ops::Range;

fn is_mem(op: &Op) -> bool {
    match op.memory_effect() {
        // We ignore ConstRead since the value of constant memory should never
        // be affected by other memory ops
        MemoryEffect::None | MemoryEffect::ConstRead => false,
        MemoryEffect::Read | MemoryEffect::Write | MemoryEffect::ReadWrite => {
            true
        }
    }
}

fn is_mem_write(op: &Op) -> bool {
    match op.memory_effect() {
        MemoryEffect::None | MemoryEffect::ConstRead | MemoryEffect::Read => {
            false
        }
        MemoryEffect::Write | MemoryEffect::ReadWrite => true,
    }
}

fn is_barrier(op: &Op) -> bool {
    matches!(op, Op::Barrier(_) | Op::ScheduleBarrier(_))
}

/// Classify latency-hiding read messages so long-latency texture/buffer/
/// attribute loads hoist ahead of shorter varying/tile reads without
/// exceeding the register occupancy budget.
///   0 = non-message / write / barrier / blend
///   1 = medium-latency varying/tile read
///   2 = long-latency texture / memory / attribute load
fn msg_latency_tier(model: &dyn Model, op: &Op) -> u8 {
    if !model.op_is_message(op)
        || is_mem_write(op)
        || op.writes_discard()
        || matches!(op, Op::Blend(_) | Op::BlendCall(_) | Op::Barrier(_))
    {
        return 0;
    }
    match op {
        Op::TexSingle(_)
        | Op::TexFetch(_)
        | Op::TexGather(_)
        | Op::TexGradient(_)
        | Op::VarTexBufSingle(_)
        | Op::VarTexBufGather(_)
        | Op::Load(_)
        | Op::LdCvt(_)
        | Op::LdPka(_)
        | Op::LdTex(_)
        | Op::LdAttr(_) => 2,
        _ => 1,
    }
}

fn respects_barrier(op: &Op) -> bool {
    // ALU can freely slide past barriers
    is_barrier(op) || is_mem(op)
}

fn writes_var_hidden(op: &Op) -> bool {
    match op.var_update_mode() {
        VaryingUpdateMode::Store | VaryingUpdateMode::Clobber => true,
        VaryingUpdateMode::Retrieve | VaryingUpdateMode::None => false,
    }
}

fn uses_var_hidden(op: &Op) -> bool {
    op.var_update_mode() != VaryingUpdateMode::None
}

struct DepTracker {
    /// For each instruction, the bitset of instructions which depend on it
    deps: Vec<BitSet<usize>>,
    /// For each instruction, the number of instructions it depends on
    count: Vec<u32>,
    /// Bitset of instructions for which count == 0
    ready: BitSet<usize>,
}

impl DepTracker {
    fn add_ip(&mut self, ip: usize) {
        debug_assert!(self.count[ip] == 0);
        self.ready.insert(ip);
    }

    fn add_dep(&mut self, ip: usize, dep_ip: usize) {
        if self.deps[ip].insert(dep_ip) {
            self.count[dep_ip] += 1;
            self.ready.remove(dep_ip);
        }
    }

    fn ready(&self) -> impl Iterator<Item = usize> + use<'_> {
        self.ready.iter()
    }

    fn remove_ip(&mut self, ip: usize) {
        debug_assert!(self.count[ip] == 0);
        debug_assert!(self.ready.contains(ip));

        self.ready.remove(ip);
        for dep_ip in self.deps[ip].iter() {
            self.count[dep_ip] -= 1;
            if self.count[dep_ip] == 0 {
                self.ready.insert(dep_ip);
            }
        }
        self.deps[ip].clear();
    }

    fn for_block(block: &BasicBlock, body_range: Range<usize>) -> DepTracker {
        let instr_count = block.instrs.len();
        let mut deps = DepTracker {
            deps: (0..instr_count).map(|_| BitSet::new()).collect(),
            count: (0..instr_count).map(|_| 0_u32).collect(),
            ready: BitSet::new(),
        };

        // Map from an SSAValue to its definition in this block, if any.
        let mut def_ip: FxHashMap<SSAValue, usize> = Default::default();

        // IP of the last memory instruction
        let mut bar_ip = usize::MAX;

        // IP of the last barrier instruction
        let mut mem_ip = usize::MAX;

        // IP of the last instruction to access the varying hidden register
        let mut var_ip = usize::MAX;

        // IP of the last discard instruction
        let mut discard_ip = usize::MAX;

        for ip in body_range.clone() {
            let instr = &block.instrs[ip];
            deps.add_ip(ip);

            for ssa in instr.iter_ssa_uses() {
                if let Some(&def_ip) = def_ip.get(ssa) {
                    deps.add_dep(ip, def_ip);
                }
            }

            if bar_ip != usize::MAX && respects_barrier(&instr.op) {
                deps.add_dep(ip, bar_ip);
            }
            if is_barrier(&instr.op) {
                bar_ip = ip;
            }

            // Capture WaW and RaW hazards
            if mem_ip != usize::MAX && is_mem(&instr.op) {
                deps.add_dep(ip, mem_ip);
            }
            if is_mem_write(&instr.op) {
                mem_ip = ip;
            }

            // Capture WaW and RaW hazards
            if var_ip != usize::MAX && uses_var_hidden(&instr.op) {
                deps.add_dep(ip, var_ip);
            }
            if writes_var_hidden(&instr.op) {
                var_ip = ip;
            }

            // Capture WaW and RaW hazards for discard state
            if discard_ip != usize::MAX
                && (instr.reads_discard() || instr.writes_discard())
            {
                deps.add_dep(ip, discard_ip);
            }
            if instr.writes_discard() {
                discard_ip = ip;
            }

            for ssa in instr.iter_ssa_defs() {
                def_ip.insert(*ssa, ip);
            }
        }

        bar_ip = usize::MAX;
        mem_ip = usize::MAX;
        var_ip = usize::MAX;
        discard_ip = usize::MAX;
        for ip in body_range.clone().rev() {
            let instr = &block.instrs[ip];

            if bar_ip != usize::MAX && respects_barrier(&instr.op) {
                deps.add_dep(bar_ip, ip);
            }
            if is_barrier(&instr.op) {
                bar_ip = ip;
            }

            // Capture WaR hazards
            if mem_ip != usize::MAX && is_mem(&instr.op) {
                deps.add_dep(mem_ip, ip);
            }
            if is_mem_write(&instr.op) {
                mem_ip = ip;
            }

            // Capture WaR hazards
            if var_ip != usize::MAX && uses_var_hidden(&instr.op) {
                deps.add_dep(var_ip, ip);
            }
            if writes_var_hidden(&instr.op) {
                var_ip = ip;
            }

            if discard_ip != usize::MAX && instr.reads_discard() {
                deps.add_dep(discard_ip, ip);
            }
            if instr.writes_discard() {
                discard_ip = ip;
            }
        }

        deps
    }
}

fn pressure_schedule_block(
    model: &dyn Model,
    ssa_alloc: &SSAValueAllocator,
    b: &mut BasicBlock,
    bl: &BlockLiveness,
    stats: &mut ScheduleStats,
) {
    let body_range = b.body_ip_range();

    let mut deps = DepTracker::for_block(b, body_range.clone());

    let mut live = LiveSet::new();
    for idx in bl.live_out_set().iter() {
        live.insert(ssa_alloc.lookup_by_idx(idx));
    }

    // We're not going to schedule the postlude but we need to account for it
    // in the live set or our estimates will be all out of whack.
    let mut max_live = LiveBytes::default();
    for ip in body_range.end..b.instrs.len() {
        let bytes = live.insert_instr_bottom_up(model, &b.instrs[ip]);
        max_live = max_live.max(bytes);
    }

    let mut end_ip = body_range.end;
    let mut schedule: Vec<_> = (0..b.instrs.len())
        .map(|ip| {
            if body_range.contains(&ip) {
                usize::MAX
            } else {
                ip
            }
        })
        .collect();

    let orig_max_reg = bl.max_live_bytes().reg;
    // Target 32-register (128B) 100% occupancy budget on v9-v14 (including
    // Mali-G925 v13), using a soft hoisting target (22 regs on v9-v14) and a
    // hard acceptance ceiling (28 regs, leaving 4-register headroom before the
    // 32-reg occupancy cliff for post-schedule legalize()) so transient 3/4-vec
    // TEX+ALU live-set peaks do not discard latency-hiding schedules.
    let cliff_budget: u32 = if model.arch() < 15 { 32 * 4 } else { 16 * 4 };
    let safe_headroom: u32 = if model.arch() < 15 { 22 * 4 } else { 10 * 4 };
    let accept_headroom: u32 = if model.arch() < 15 { 28 * 4 } else { 14 * 4 };
    let pressure_budget = orig_max_reg.max(safe_headroom).min(cliff_budget);
    let max_allowed_reg = if orig_max_reg <= cliff_budget {
        orig_max_reg.max(accept_headroom).min(cliff_budget)
    } else {
        orig_max_reg
    };

    let mut orig_msg_pos_sum: usize = 0;
    let mut new_msg_pos_sum: usize = 0;
    for ip in body_range.clone() {
        let tier = usize::from(msg_latency_tier(model, &b.instrs[ip].op));
        if tier > 0 {
            orig_msg_pos_sum += ip * tier;
        }
    }

    loop {
        let mut best_ip = usize::MAX;
        let mut best_key = (u8::MAX, u8::MAX, i32::MAX);
        let cur_reg = live.bytes().reg;
        for ip in deps.ready() {
            let mut rel_pressure = 0_i32;
            for ssa in b.instrs[ip].iter_ssa_defs() {
                if live.contains(ssa) {
                    rel_pressure -= i32::from(ssa.bytes());
                }
            }
            for ssa in b.instrs[ip].iter_ssa_uses() {
                if !live.contains(ssa) {
                    rel_pressure += i32::from(ssa.bytes());
                }
            }

            let msg_tier = msg_latency_tier(model, &b.instrs[ip].op);
            let next_reg = (cur_reg as i32 + rel_pressure).max(0) as u32;
            // In bottom-up scheduling, picking smaller msg_tier first places
            // ALU at the bottom, medium-latency reads in the middle, and
            // long-latency TEX/LOAD/LD_ATTR closest to the top of the block.
            //   tier 0: <= pressure_budget (hoist by msg_tier, then min pressure)
            //   tier 1: (pressure_budget, max_allowed_reg] (min pressure only)
            //   tier 2: > max_allowed_reg (min pressure only, last resort)
            let key = if orig_max_reg <= cliff_budget
                && next_reg <= pressure_budget
            {
                (0u8, msg_tier, rel_pressure)
            } else if next_reg <= max_allowed_reg {
                (1u8, 0u8, rel_pressure)
            } else {
                (2u8, 0u8, rel_pressure)
            };

            if key <= best_key {
                best_ip = ip;
                best_key = key;
            }
        }

        if best_ip == usize::MAX {
            break;
        }

        // Assert that no instruction gets placed twice
        assert!(schedule[best_ip] == usize::MAX);
        end_ip -= 1;
        schedule[best_ip] = end_ip;
        let tier = usize::from(msg_latency_tier(model, &b.instrs[best_ip].op));
        if tier > 0 {
            new_msg_pos_sum += end_ip * tier;
        }

        let bytes = live.insert_instr_bottom_up(model, &b.instrs[best_ip]);
        max_live = max_live.max(bytes);

        deps.remove_ip(best_ip);
    }

    // Assert we placed all of them
    assert!(end_ip == body_range.start);

    stats.blocks += 1;
    stats.orig_max_reg = stats.orig_max_reg.max(orig_max_reg);
    stats.orig_msg_pos += orig_msg_pos_sum;

    // Accept the new schedule if it reduces register pressure, OR (only when
    // already within the 32-reg occupancy cliff) keeps pressure within the safe
    // headroom while hoisting read messages earlier. Never extend live ranges
    // in high-pressure / spilling (>32-reg) shaders.
    let better_pressure = max_live.reg < orig_max_reg;
    let better_latency = orig_max_reg <= cliff_budget
        && max_live.reg <= max_allowed_reg
        && new_msg_pos_sum < orig_msg_pos_sum;
    if better_pressure || better_latency {
        let mut moved = 0usize;
        for ip in body_range {
            if schedule[ip] != ip {
                moved += 1;
            }
        }
        stats.accepted += 1;
        stats.moved += moved;
        stats.new_max_reg = stats.new_max_reg.max(max_live.reg);
        stats.new_msg_pos += new_msg_pos_sum;
        // SAFETY:
        //
        // We already asserted that we placed each instruction exactly once.
        unsafe {
            b.reorder_instrs(|ip| Some(schedule[ip]), b.instrs.len());
        }
    } else {
        stats.new_max_reg = stats.new_max_reg.max(orig_max_reg);
        stats.new_msg_pos += orig_msg_pos_sum;
    }
}

impl Shader<'_> {
    pub fn schedule_for_pressure(&mut self) {
        let log_sched = DEBUG.contains(DebugFlags::SCHEDULE_STATS)
            || DEBUG.contains(DebugFlags::PRESSURE);
        let hash = if log_sched {
            census::shader_hash(self)
        } else {
            0
        };
        let mut stats = ScheduleStats::default();
        let live = Liveness::for_shader(self);
        for (bi, block) in self.blocks.iter_mut().enumerate() {
            pressure_schedule_block(
                self.model,
                &self.ssa_alloc,
                block,
                live.block(bi),
                &mut stats,
            );
        }
        if log_sched && census::should_log_shader() {
            eprintln!("{}", census::format_schedule_line(hash, &stats));
        }
    }
}
