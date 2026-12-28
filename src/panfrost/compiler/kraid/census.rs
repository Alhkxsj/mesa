// Copyright © 2026 Collabora, Ltd.
// Copyright © 2026 Alhkxsj
// SPDX-License-Identifier: MIT

use std::sync::atomic::{AtomicU32, Ordering};
use std::sync::OnceLock;

use crate::ir::*;
use crate::liveness::Liveness;

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct ShaderCensus {
    pub hash: u64,
    pub blocks: usize,
    pub instrs: usize,
    pub messages: usize,
    pub waits: usize,
    pub bytes: usize,
    pub regs: u8,
    pub peak_reg_bytes: u32,
    pub peak_staging_bytes: u32,
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct ScheduleStats {
    pub blocks: usize,
    pub accepted: usize,
    pub moved: usize,
    pub orig_max_reg: u32,
    pub new_max_reg: u32,
    pub orig_msg_pos: usize,
    pub new_msg_pos: usize,
}

fn fnv1a_mix(mut h: u64, val: u64) -> u64 {
    for b in val.to_le_bytes() {
        h ^= u64::from(b);
        h = h.wrapping_mul(0x100000001b3);
    }
    h
}

pub fn shader_hash(s: &Shader) -> u64 {
    let mut h: u64 = 0xcbf29ce484222325;
    h = fnv1a_mix(h, s.blocks.len() as u64);
    h = fnv1a_mix(h, u64::from(s.info.is_fragment));
    h = fnv1a_mix(h, u64::from(s.info.is_blend));
    for block in &s.blocks {
        h = fnv1a_mix(h, block.instrs.len() as u64);
        for instr in &block.instrs {
            let disc = std::mem::discriminant(&instr.op);
            let mut hasher = rustc_hash::FxHasher::default();
            std::hash::Hash::hash(&disc, &mut hasher);
            h = fnv1a_mix(h, std::hash::Hasher::finish(&hasher));
            h = fnv1a_mix(h, instr.srcs().len() as u64);
            h = fnv1a_mix(h, instr.dsts().len() as u64);
            for src in instr.srcs() {
                match src.src_ref {
                    SrcRef::Zero => h = fnv1a_mix(h, 1),
                    SrcRef::Imm32(v) => {
                        h = fnv1a_mix(h, 2);
                        h = fnv1a_mix(h, u64::from(v.get()));
                    }
                    SrcRef::Imm64(v) => {
                        h = fnv1a_mix(h, 3);
                        h = fnv1a_mix(h, v.get());
                    }
                    SrcRef::FAU(f) => {
                        h = fnv1a_mix(h, 4);
                        h = fnv1a_mix(h, u64::from(f.idx));
                    }
                    SrcRef::SSA(_) => h = fnv1a_mix(h, 5),
                    SrcRef::Reg(r) => {
                        h = fnv1a_mix(h, 6);
                        h = fnv1a_mix(h, u64::from(r.idx));
                    }
                    SrcRef::Mem(_) => h = fnv1a_mix(h, 7),
                }
            }
        }
    }
    h
}

pub fn compute_peak_staging_bytes(s: &Shader) -> u32 {
    let mut peak: u32 = 0;
    for block in &s.blocks {
        for instr in &block.instrs {
            let mut cur: u32 = 0;
            for src in instr.srcs() {
                if s.model.op_src_is_staging_reg(&instr.op, src) {
                    cur = cur.saturating_add(u32::from(src.src_ref.bytes_read()));
                }
            }
            if s.model.op_dst_is_staging_reg(&instr.op) {
                for dst in instr.dsts() {
                    cur = cur
                        .saturating_add(u32::from(dst.dst_ref.bytes_written()));
                }
            }
            peak = peak.max(cur);
        }
    }
    peak
}

pub fn compute_census(
    s: &Shader,
    hash: u64,
    code_bytes: usize,
    peak_reg_bytes: u32,
) -> ShaderCensus {
    let mut instrs = 0usize;
    let mut messages = 0usize;
    let mut waits = 0usize;
    for block in &s.blocks {
        for instr in &block.instrs {
            instrs += 1;
            if s.model.op_is_message(&instr.op) {
                messages += 1;
            }
            if instr.flow.wait != 0 {
                waits += 1;
            }
        }
    }

    ShaderCensus {
        hash,
        blocks: s.blocks.len(),
        instrs,
        messages,
        waits,
        bytes: code_bytes,
        regs: s.info.registers_used,
        peak_reg_bytes,
        peak_staging_bytes: compute_peak_staging_bytes(s),
    }
}

pub fn compute_peak_reg_bytes(s: &Shader) -> u32 {
    let live = Liveness::for_shader(s);
    let mut peak = 0u32;
    for bi in 0..s.blocks.len() {
        peak = peak.max(live.block(bi).max_live_bytes().reg);
    }
    peak
}

fn stats_limit() -> u32 {
    static LIMIT: OnceLock<u32> = OnceLock::new();
    *LIMIT.get_or_init(|| {
        std::env::var("PAN_KRAID_STATS_LIMIT")
            .ok()
            .and_then(|v| v.parse::<u32>().ok())
            .unwrap_or(u32::MAX)
    })
}

pub fn should_log_shader() -> bool {
    static COUNT: AtomicU32 = AtomicU32::new(0);
    let limit = stats_limit();
    if limit == u32::MAX {
        return true;
    }
    COUNT.fetch_add(1, Ordering::Relaxed) < limit
}

pub fn format_census_line(
    stage: &str,
    c: &ShaderCensus,
    compile_us: u64,
) -> String {
    format!(
        "KRAID_CENSUS stage={stage} hash={:016x} blocks={} instrs={} \
         messages={} waits={} regs={} bytes={} peak_B={} peak_staging_B={} \
         compile_us={compile_us}",
        c.hash,
        c.blocks,
        c.instrs,
        c.messages,
        c.waits,
        c.regs,
        c.bytes,
        c.peak_reg_bytes,
        c.peak_staging_bytes,
    )
}

pub fn format_schedule_line(hash: u64, st: &ScheduleStats) -> String {
    format!(
        "KRAID_SCHEDULE hash={hash:016x} blocks={} accepted={} moved={} \
         orig_max_reg_B={} new_max_reg_B={} orig_msg_pos={} new_msg_pos={}",
        st.blocks,
        st.accepted,
        st.moved,
        st.orig_max_reg,
        st.new_max_reg,
        st.orig_msg_pos,
        st.new_msg_pos,
    )
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_format_census_line() {
        let c = ShaderCensus {
            hash: 0x0123_4567_89ab_cdef,
            blocks: 2,
            instrs: 42,
            messages: 5,
            waits: 3,
            bytes: 336,
            regs: 16,
            peak_reg_bytes: 64,
            peak_staging_bytes: 16,
        };
        let line = format_census_line("FS", &c, 125);
        assert!(line.starts_with("KRAID_CENSUS stage=FS hash=0123456789abcdef "));
        assert!(line.contains("instrs=42"));
        assert!(line.contains("messages=5"));
        assert!(line.contains("waits=3"));
        assert!(line.contains("regs=16"));
        assert!(line.contains("peak_B=64"));
        assert!(line.contains("peak_staging_B=16"));
        assert!(line.contains("compile_us=125"));
    }

    #[test]
    fn test_format_schedule_line() {
        let st = ScheduleStats {
            blocks: 3,
            accepted: 2,
            moved: 7,
            orig_max_reg: 96,
            new_max_reg: 80,
            orig_msg_pos: 24,
            new_msg_pos: 10,
        };
        let line = format_schedule_line(0xdeadbeef, &st);
        assert_eq!(
            line,
            "KRAID_SCHEDULE hash=00000000deadbeef blocks=3 accepted=2 moved=7 \
             orig_max_reg_B=96 new_max_reg_B=80 orig_msg_pos=24 new_msg_pos=10"
        );
    }

    #[test]
    fn test_fnv1a_deterministic() {
        let a = fnv1a_mix(0xcbf29ce484222325, 0x1234);
        let b = fnv1a_mix(0xcbf29ce484222325, 0x1234);
        let c = fnv1a_mix(0xcbf29ce484222325, 0x1235);
        assert_eq!(a, b);
        assert_ne!(a, c);
    }
}
