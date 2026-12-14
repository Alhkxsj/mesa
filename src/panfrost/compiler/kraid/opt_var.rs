// Copyright © 2026 Collabora, Ltd.
// SPDX-License-Identifier: MIT

use compiler::dataflow::ForwardDataflow;

use crate::ir::{
    BasicBlock, DataType, DstRef, Instr, Op, Opcode, Shader, Src, SrcRef,
};
use crate::ops::{
    OpVarTexBufSingle, SamplePosition, TexDim, TexLodMode, TexWriteMask,
    VaryingUpdateMode,
};
use crate::ssa_value::SSAValueIndexedVec;

#[derive(PartialEq, Clone)]
enum HiddenRegister {
    /// Nothing seen yet
    Unknown,
    Known(SamplePosition, SrcRef),
    /// Clobbered or conflicting registers
    Undefined,
}

impl HiddenRegister {
    fn from_instr(i: &Instr) -> Option<HiddenRegister> {
        let (update_mode, sample_pos, src) = match &i.op {
            Op::LdVar(op) => (op.update, op.sample_position, Some(&op.src)),
            Op::LdVarBuf(op) => (op.update, op.sample_position, Some(&op.src)),
            Op::LdVarSpecial(op) => {
                (op.update, op.sample_position, Some(&op.src))
            }
            Op::VarTexBufSingle(op) => (op.update, op.sample_position, None),
            _ => return None,
        };

        match update_mode {
            VaryingUpdateMode::Store => {
                let src_ref = if let Some(src) = src {
                    assert!(src.swizzle.is_none());
                    assert!(src.src_mod.is_none());
                    if src.is_zero() {
                        SrcRef::Zero
                    } else {
                        src.src_ref.clone()
                    }
                } else {
                    SrcRef::Zero
                };
                Some(HiddenRegister::Known(sample_pos, src_ref))
            }
            VaryingUpdateMode::Clobber => Some(HiddenRegister::Undefined),
            VaryingUpdateMode::Retrieve | VaryingUpdateMode::None => None,
        }
    }

    fn join(&mut self, new: &HiddenRegister) {
        match self {
            HiddenRegister::Unknown => *self = new.clone(),
            HiddenRegister::Known(_, _) => {
                if self != new {
                    *self = HiddenRegister::Undefined;
                }
            }
            HiddenRegister::Undefined => {}
        }
    }
}

fn clear_update_mode(i: &mut Instr) {
    match &mut i.op {
        Op::LdVar(op) => {
            op.update = VaryingUpdateMode::Retrieve;
            op.sample_position = SamplePosition::None;
            op.src = 0_u32.into();
        }
        Op::LdVarBuf(op) => {
            op.update = VaryingUpdateMode::Retrieve;
            op.sample_position = SamplePosition::None;
            op.src = 0_u32.into();
        }
        Op::LdVarSpecial(op) => {
            op.update = VaryingUpdateMode::Retrieve;
            op.sample_position = SamplePosition::None;
            op.src = 0_u32.into();
        }
        Op::VarTexBufSingle(op) => {
            op.update = VaryingUpdateMode::Retrieve;
            op.sample_position = SamplePosition::None;
        }
        _ => panic!("Instr doesn't use any hidden register"),
    }
}

fn last_reg_set(b: &BasicBlock) -> Option<HiddenRegister> {
    b.instrs
        .iter()
        .filter_map(HiddenRegister::from_instr)
        .next_back()
}

fn var_tex_write_mask_supported(
    dst_type: DataType,
    write_mask: TexWriteMask,
) -> bool {
    let comps = write_mask.comps();
    let contiguous_mask = (1u8 << comps) - 1;
    if write_mask.to_bits() != contiguous_mask {
        return false;
    }
    match dst_type.bits() {
        32 => (1..=4).contains(&comps),
        16 => comps == 2 || comps == 4,
        _ => false,
    }
}

fn var_tex_expected_coord_comps(
    dim: TexDim,
    projection_enable: bool,
    array_enable: bool,
    compare_enable: bool,
) -> u8 {
    let base = match dim {
        TexDim::Tex1D => 1,
        TexDim::Tex2D => 2,
        TexDim::Tex3D => 3,
        TexDim::Cube => 2,
    };
    base + u8::from(projection_enable)
        + u8::from(array_enable)
        + u8::from(compare_enable)
}

#[derive(Clone, Copy)]
struct LdVarDef {
    block_idx: usize,
    instr_idx: usize,
    comp_idx: u8,
}

struct VarTexCandidate {
    tex_bi: usize,
    tex_ii: usize,
    ld_bi: usize,
    ld_ii: usize,
    start_comp: u8,
    coord_comps: u8,
    offset: Src,
}

impl Shader<'_> {
    /// Fuse `LD_VAR_BUF` + `TEX_SINGLE` into hardware `VAR_TEX_BUF_SINGLE`
    /// when all uses of the varying load are fusible texture samples.
    pub fn opt_var_tex(&mut self) {
        let arch = self.model.arch();
        if !self.info.is_fragment || self.info.is_blend || !(9..=14).contains(&arch) {
            return;
        }

        let ssa_count = self.ssa_alloc.count();
        let mut total_uses: SSAValueIndexedVec<u32> =
            SSAValueIndexedVec::with_count(ssa_count);
        let mut ld_defs: SSAValueIndexedVec<Option<LdVarDef>> =
            SSAValueIndexedVec::with_count(ssa_count);

        for (bi, block) in self.blocks.iter().enumerate() {
            for (ii, instr) in block.instrs.iter().enumerate() {
                for ssa in instr.iter_ssa_uses() {
                    total_uses[ssa] += 1;
                }
                if let Op::LdVarBuf(ld) = &instr.op {
                    if ld.dst_type.scalar_type() == DataType::F32
                        && matches!(ld.mem_type, DataType::F32 | DataType::F16)
                        && (arch >= 10 || ld.mem_type == DataType::F32)
                        && ld.sample_position == SamplePosition::Center
                        && ld.update == VaryingUpdateMode::Store
                        && ld.src.is_zero()
                    {
                        if let DstRef::SSA(ssa_ref) = &ld.dst.dst_ref {
                            for (comp_idx, &ssa) in
                                ssa_ref.iter().enumerate()
                            {
                                ld_defs[ssa] = Some(LdVarDef {
                                    block_idx: bi,
                                    instr_idx: ii,
                                    comp_idx: comp_idx as u8,
                                });
                            }
                        }
                    }
                }
            }
        }

        let mut candidates: Vec<VarTexCandidate> = Vec::new();
        let mut fused_uses: SSAValueIndexedVec<u32> =
            SSAValueIndexedVec::with_count(ssa_count);

        for (bi, block) in self.blocks.iter().enumerate() {
            for (ii, instr) in block.instrs.iter().enumerate() {
                let Op::TexSingle(tex) = &instr.op else {
                    continue;
                };
                if tex.texel_offset
                    || !matches!(
                        tex.lod_mode,
                        TexLodMode::None | TexLodMode::Computed
                    )
                    || !var_tex_write_mask_supported(
                        tex.dst_type,
                        tex.write_mask,
                    )
                    || (arch < 11
                        && (tex.projection_enable || tex.dim == TexDim::Cube))
                    || !tex.data.src_mod.is_none()
                    || !tex.data.swizzle.is_none()
                    || !tex.handle.src_mod.is_none()
                    || !tex.handle.swizzle.is_none()
                {
                    continue;
                }

                let SrcRef::SSA(data_ssa) = &tex.data.src_ref else {
                    continue;
                };
                let expected = var_tex_expected_coord_comps(
                    tex.dim,
                    tex.projection_enable,
                    tex.array_enable,
                    tex.compare_enable,
                );
                if data_ssa.comps() != expected || expected == 0 {
                    continue;
                }

                let Some(first) = ld_defs[data_ssa[0]] else {
                    continue;
                };
                let mut contiguous = true;
                for k in 1..usize::from(expected) {
                    match ld_defs[data_ssa[k]] {
                        Some(def)
                            if def.block_idx == first.block_idx
                                && def.instr_idx == first.instr_idx
                                && def.comp_idx == first.comp_idx + k as u8 => {}
                        _ => {
                            contiguous = false;
                            break;
                        }
                    }
                }
                if !contiguous {
                    continue;
                }

                let Op::LdVarBuf(ld) =
                    &self.blocks[first.block_idx].instrs[first.instr_idx].op
                else {
                    unreachable!();
                };

                let offset = if first.comp_idx == 0 {
                    ld.offset.clone()
                } else {
                    if !ld.offset.src_mod.is_none()
                        || !ld.offset.swizzle.is_none()
                    {
                        continue;
                    }
                    let Ok(base) = u32::try_from(&ld.offset.src_ref) else {
                        continue;
                    };
                    let comp_bytes = u32::from(ld.mem_type.bits()) / 8;
                    let Some(new_off) =
                        base.checked_add(u32::from(first.comp_idx) * comp_bytes)
                    else {
                        continue;
                    };
                    Src::from(new_off)
                };

                for &ssa in data_ssa.iter() {
                    fused_uses[ssa] += 1;
                }
                candidates.push(VarTexCandidate {
                    tex_bi: bi,
                    tex_ii: ii,
                    ld_bi: first.block_idx,
                    ld_ii: first.instr_idx,
                    start_comp: first.comp_idx,
                    coord_comps: expected,
                    offset,
                });
            }
        }

        if candidates.is_empty() {
            return;
        }

        for cand in candidates {
            let (mem_type, sample_position, update, can_eliminate_ld) = {
                let Op::LdVarBuf(ld) =
                    &self.blocks[cand.ld_bi].instrs[cand.ld_ii].op
                else {
                    unreachable!();
                };
                let DstRef::SSA(ld_ssa) = &ld.dst.dst_ref else {
                    unreachable!();
                };
                let all_dead = ld_ssa.iter().all(|&ssa| {
                    total_uses[ssa] == fused_uses[ssa] && fused_uses[ssa] <= 2
                });
                (ld.mem_type, ld.sample_position, ld.update, all_dead)
            };

            if !can_eliminate_ld {
                continue;
            }
            let _ = (cand.start_comp, cand.coord_comps);

            let tex_instr = &mut self.blocks[cand.tex_bi].instrs[cand.tex_ii];
            let Op::TexSingle(tex) = &tex_instr.op else {
                unreachable!();
            };
            tex_instr.op = Op::from(OpVarTexBufSingle {
                dst: tex.dst.clone(),
                dst_type: tex.dst_type,
                mem_type,
                sample_position,
                update,
                skip: tex.skip,
                dim: tex.dim,
                projection_enable: tex.projection_enable,
                write_mask: tex.write_mask,
                wide_indices: tex.wide_indices,
                array_enable: tex.array_enable,
                compare_enable: tex.compare_enable,
                lod_mode: tex.lod_mode,
                handle: tex.handle.clone(),
                offset: cand.offset,
            });
        }
    }

    pub fn opt_var(&mut self) {
        let cfg = &self.blocks;
        // First pass: gather the last register set by each block
        let block_usage: Vec<_> = cfg.iter().map(|b| last_reg_set(b)).collect();

        // Second pass: forward dataflow to get the initial register state for
        //              each block
        let mut reg_in: Vec<HiddenRegister> =
            vec![HiddenRegister::Unknown; cfg.len()];
        let mut reg_out: Vec<HiddenRegister> =
            vec![HiddenRegister::Unknown; cfg.len()];
        reg_in[0] = HiddenRegister::Undefined;
        ForwardDataflow {
            cfg,
            block_in: &mut reg_in[..],
            block_out: &mut reg_out[..],
            transfer: |block_idx, _block, live_out, live_in| {
                let old = live_out.clone();
                if let Some(reg) = &block_usage[block_idx] {
                    *live_out = reg.clone();
                } else {
                    *live_out = live_in.clone();
                }
                *live_out != old
            },
            join: |live_in, pred_live_out| live_in.join(pred_live_out),
        }
        .solve();

        // Third pass: simulate each instruction with the (now known) initial
        //             state and remove the Update if the computed register is
        //             the same
        for (bi, b) in &mut self.blocks.iter_mut().enumerate() {
            let mut current_reg = reg_in[bi].clone();
            debug_assert!(current_reg != HiddenRegister::Unknown);

            for i in &mut b.instrs {
                let Some(reg_usage) = HiddenRegister::from_instr(i) else {
                    continue;
                };
                if reg_usage == current_reg
                    && reg_usage != HiddenRegister::Undefined
                {
                    clear_update_mode(i);
                }
                current_reg = reg_usage;
            }
        }
    }
}
