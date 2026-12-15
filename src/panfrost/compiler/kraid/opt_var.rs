// Copyright © 2026 Collabora, Ltd.
// SPDX-License-Identifier: MIT

use compiler::dataflow::ForwardDataflow;

use crate::ir::{
    BasicBlock, DataType, Dst, DstRef, Instr, Op, Opcode, Shader, Src, SrcRef,
};
use crate::ops::{
    OpVarTexBufGather, OpVarTexBufSingle, SamplePosition, TexCoordMode, TexDim,
    TexLodMode, TexWriteMask, VaryingUpdateMode,
};
use crate::ssa_value::{SSARef, SSAValueIndexedVec};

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
            Op::VarTexBufGather(op) => (op.update, op.sample_position, None),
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
        Op::VarTexBufGather(op) => {
            op.update = VaryingUpdateMode::Retrieve;
            op.sample_position = SamplePosition::None;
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

#[derive(Clone, Copy)]
enum VarTexKind {
    Single,
    Gather,
}

struct VarTexCandidate {
    kind: VarTexKind,
    tex_bi: usize,
    tex_ii: usize,
    ld_bi: usize,
    ld_ii: usize,
    start_comp: u8,
    coord_comps: u8,
    offset: Src,
}

fn f32_vec_type(comps: usize) -> DataType {
    match comps {
        1 => DataType::F32,
        2 => DataType::V2F32,
        3 => DataType::V3F32,
        4 => DataType::V4F32,
        _ => panic!("Invalid varying vector component count"),
    }
}

impl Shader<'_> {
    /// Fuse `LD_VAR_BUF` + `TEX_SINGLE`/`TEX_GATHER` into hardware
    /// `VAR_TEX_BUF_SINGLE`/`VAR_TEX_BUF_GATHER` when the texture coordinate
    /// lanes have no other uses and either the entire `LD_VAR_BUF` becomes dead
    /// or its remaining live lanes form a contiguous sub-slice.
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
                        && matches!(
                            ld.sample_position,
                            SamplePosition::Center
                                | SamplePosition::Centroid
                                | SamplePosition::Sample
                        )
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
                let (kind, data_src, handle_src, expected) = match &instr.op {
                    Op::TexSingle(tex) => {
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
                                && (tex.projection_enable
                                    || tex.dim == TexDim::Cube))
                        {
                            continue;
                        }
                        let expected = var_tex_expected_coord_comps(
                            tex.dim,
                            tex.projection_enable,
                            tex.array_enable,
                            tex.compare_enable,
                        );
                        (VarTexKind::Single, &tex.data, &tex.handle, expected)
                    }
                    Op::TexGather(tex) => {
                        if tex.texel_offset
                            || tex.dim != TexDim::Tex2D
                            || tex.coord_mode != TexCoordMode::F32
                            || !var_tex_write_mask_supported(
                                tex.dst_type,
                                tex.write_mask,
                            )
                            || (arch < 11 && tex.projection_enable)
                        {
                            continue;
                        }
                        let expected = var_tex_expected_coord_comps(
                            TexDim::Tex2D,
                            tex.projection_enable,
                            tex.array_enable,
                            tex.compare_enable,
                        );
                        (VarTexKind::Gather, &tex.data, &tex.handle, expected)
                    }
                    _ => continue,
                };

                if !data_src.src_mod.is_none()
                    || !data_src.swizzle.is_none()
                    || !handle_src.src_mod.is_none()
                    || !handle_src.swizzle.is_none()
                {
                    continue;
                }

                let SrcRef::SSA(data_ssa) = &data_src.src_ref else {
                    continue;
                };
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
                    kind,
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

        // Group candidates by their source LD_VAR_BUF so we can decide per-load
        // whether all lanes die or whether the surviving lanes form a clean
        // contiguous sub-slice we can shrink the LD_VAR_BUF to.
        let mut by_ld: std::collections::HashMap<(usize, usize), Vec<usize>> =
            std::collections::HashMap::new();
        for (idx, cand) in candidates.iter().enumerate() {
            by_ld.entry((cand.ld_bi, cand.ld_ii)).or_default().push(idx);
        }

        for ((ld_bi, ld_ii), group) in by_ld {
            let (mem_type, sample_position, update, ld_ssa, ld_offset) = {
                let Op::LdVarBuf(ld) = &self.blocks[ld_bi].instrs[ld_ii].op
                else {
                    unreachable!();
                };
                let DstRef::SSA(ssa_ref) = &ld.dst.dst_ref else {
                    unreachable!();
                };
                (
                    ld.mem_type,
                    ld.sample_position,
                    ld.update,
                    ssa_ref.clone(),
                    ld.offset.clone(),
                )
            };

            let comps = usize::from(ld_ssa.comps());
            let mut lane_dead = [false; 4];
            for k in 0..comps {
                let ssa = ld_ssa[k];
                lane_dead[k] = total_uses[ssa] == fused_uses[ssa]
                    && fused_uses[ssa] <= 2;
            }

            // Fixpoint: any candidate that touches a surviving lane cannot be
            // fused, so all lanes it reads must stay live in the LD_VAR_BUF.
            let mut fuse_cand = vec![false; group.len()];
            loop {
                let mut changed = false;
                for (gi, &ci) in group.iter().enumerate() {
                    let c = &candidates[ci];
                    let start = usize::from(c.start_comp);
                    let end = start + usize::from(c.coord_comps);
                    let all_dead = (start..end).all(|k| lane_dead[k]);
                    fuse_cand[gi] = all_dead;
                    if !all_dead {
                        for k in start..end {
                            if lane_dead[k] {
                                lane_dead[k] = false;
                                changed = true;
                            }
                        }
                    }
                }
                if !changed {
                    break;
                }
            }

            if !fuse_cand.iter().any(|&f| f) {
                continue;
            }

            let first_live = (0..comps).find(|&k| !lane_dead[k]);
            let last_live = (0..comps).rfind(|&k| !lane_dead[k]);

            if let (Some(rem_start), Some(rem_end)) = (first_live, last_live) {
                // Partial split: surviving lanes must form one contiguous slice
                // so we can shrink the LD_VAR_BUF cleanly without adding loads.
                if !(rem_start..=rem_end).all(|k| !lane_dead[k]) {
                    continue;
                }
                let new_offset = if rem_start == 0 {
                    ld_offset
                } else {
                    if !ld_offset.src_mod.is_none()
                        || !ld_offset.swizzle.is_none()
                    {
                        continue;
                    }
                    let Ok(base) = u32::try_from(&ld_offset.src_ref) else {
                        continue;
                    };
                    let comp_bytes = u32::from(mem_type.bits()) / 8;
                    let Some(off) =
                        base.checked_add((rem_start as u32) * comp_bytes)
                    else {
                        continue;
                    };
                    Src::from(off)
                };
                let new_ssa =
                    SSARef::try_from(&ld_ssa[rem_start..=rem_end]).unwrap();
                let Op::LdVarBuf(ld) = &mut self.blocks[ld_bi].instrs[ld_ii].op
                else {
                    unreachable!();
                };
                ld.dst = Dst::from(new_ssa);
                ld.dst_type = f32_vec_type(rem_end - rem_start + 1);
                ld.offset = new_offset;
            }

            for (gi, &ci) in group.iter().enumerate() {
                if !fuse_cand[gi] {
                    continue;
                }
                let cand = &candidates[ci];
                let tex_instr = &mut self.blocks[cand.tex_bi].instrs[cand.tex_ii];
                match cand.kind {
                    VarTexKind::Single => {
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
                            offset: cand.offset.clone(),
                        });
                    }
                    VarTexKind::Gather => {
                        let Op::TexGather(tex) = &tex_instr.op else {
                            unreachable!();
                        };
                        tex_instr.op = Op::from(OpVarTexBufGather {
                            dst: tex.dst.clone(),
                            dst_type: tex.dst_type,
                            mem_type,
                            sample_position,
                            update,
                            skip: tex.skip,
                            projection_enable: tex.projection_enable,
                            write_mask: tex.write_mask,
                            wide_indices: tex.wide_indices,
                            array_enable: tex.array_enable,
                            compare_enable: tex.compare_enable,
                            gather_comp: tex.gather_comp,
                            handle: tex.handle.clone(),
                            offset: cand.offset.clone(),
                        });
                    }
                }
            }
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
