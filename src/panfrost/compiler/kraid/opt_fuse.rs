// Copyright © 2026 Collabora, Ltd.
// SPDX-License-Identifier: MIT

use crate::ir::*;
use crate::ops::*;
use crate::ssa_value::SSAValueIndexedVec;

/// Checks if all sources for the Opcode support swizzles and modifiers
fn op_supports_srcs(model: &dyn Model, op: &Op) -> bool {
    op.srcs().iter().all(|src| {
        model.op_src_supports_swizzle(op, src, src.swizzle)
            && model.op_src_supports_mod(op, src, src.src_mod)
    })
}

enum CmpRef<'a> {
    Float(&'a OpFCmp),
    Int(&'a OpICmp),
}

impl<'a> CmpRef<'a> {
    fn from_op(op: &'a Op) -> Option<Self> {
        match op {
            Op::FCmp(c) => Some(CmpRef::Float(c.as_ref())),
            Op::ICmp(c) => Some(CmpRef::Int(c.as_ref())),
            _ => None,
        }
    }

    fn is_float(&self) -> bool {
        matches!(self, CmpRef::Float(_))
    }

    fn src_type(&self) -> DataType {
        match self {
            CmpRef::Float(c) => c.src_type,
            CmpRef::Int(c) => c.src_type,
        }
    }

    fn res_type(&self) -> CmpResultType {
        match self {
            CmpRef::Float(c) => c.res_type,
            CmpRef::Int(c) => c.res_type,
        }
    }

    fn cmp_op(&self) -> CmpOp {
        match self {
            CmpRef::Float(c) => c.cmp_op,
            CmpRef::Int(c) => c.cmp_op,
        }
    }

    fn srcs(&self) -> &[Src; 2] {
        match self {
            CmpRef::Float(c) => &c.srcs,
            CmpRef::Int(c) => &c.srcs,
        }
    }

    fn accum_op(&self) -> CmpAccumOp {
        match self {
            CmpRef::Float(c) => c.accum_op,
            CmpRef::Int(c) => c.accum_op,
        }
    }

    fn with_accum(&self, dst: Dst, accum: Src, accum_op: CmpAccumOp) -> Op {
        match self {
            CmpRef::Float(c) => Op::from(OpFCmp {
                dst,
                src_type: c.src_type,
                res_type: c.res_type,
                cmp_op: c.cmp_op,
                srcs: c.srcs.clone(),
                accum,
                accum_op,
            }),
            CmpRef::Int(c) => Op::from(OpICmp {
                dst,
                src_type: c.src_type,
                res_type: c.res_type,
                cmp_op: c.cmp_op,
                srcs: c.srcs.clone(),
                accum,
                accum_op,
            }),
        }
    }
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
struct InstrIdx {
    instr_idx: usize,
    block_idx: usize,
}

// Default is OOB (for safety)
impl Default for InstrIdx {
    fn default() -> Self {
        Self {
            instr_idx: usize::MAX,
            block_idx: usize::MAX,
        }
    }
}

#[derive(Clone, Copy, Default)]
struct SSAEntry {
    use_count: u32,
    mux_foldable_uses: u32,
    def_site: InstrIdx,
}

struct Fuse {
    ssa_map: SSAValueIndexedVec<SSAEntry>,
}

impl Fuse {
    pub fn new(ssa_count: u32) -> Self {
        Self {
            ssa_map: SSAValueIndexedVec::with_count(ssa_count),
        }
    }

    pub fn prepass_visit(&mut self, i: &Instr, idx: InstrIdx) {
        for ssa in i.iter_ssa_uses() {
            self.ssa_map[ssa].use_count += 1;
        }
        for ssa in i.iter_ssa_defs() {
            debug_assert_eq!(self.ssa_map[ssa].def_site, Default::default());
            self.ssa_map[ssa].def_site = idx;
        }
    }

    /// Get the res_type of the compare instruction
    fn cmp_res_type(
        &self,
        s: &Shader,
        ssa: SSAValue,
    ) -> Option<(CmpResultType, u8)> {
        let entry = &self.ssa_map[ssa];
        let def = entry.def_site;
        let i = &s.blocks[def.block_idx].instrs[def.instr_idx];

        let cmp = CmpRef::from_op(&i.op)?;
        Some((cmp.res_type(), cmp.src_type().bits()))
    }

    /// Returns a FCmp/ICmp entry regardless of use count
    fn get_cmp<'a>(&self, s: &'a Shader, ssa: SSAValue) -> Option<CmpRef<'a>> {
        let entry = &self.ssa_map[ssa];
        let def = entry.def_site;
        if def.block_idx == usize::MAX {
            return None;
        }
        let i = &s.blocks[def.block_idx].instrs[def.instr_idx];

        let cmp = CmpRef::from_op(&i.op)?;

        debug_assert!(cmp.res_type() != CmpResultType::C);
        debug_assert!(cmp.src_type().bits() <= 32);

        Some(cmp)
    }

    /// Returns a FCmp/ICmp entry only when its result is used once
    fn get_foldable_cmp<'a>(
        &self,
        s: &'a Shader,
        ssa: SSAValue,
    ) -> Option<CmpRef<'a>> {
        if self.ssa_map[ssa].use_count != 1 {
            return None;
        }
        self.get_cmp(s, ssa)
    }

    // y.h0 = FCMP.v2f16.lt.m1 x 0
    // DISCARD.f32.ne y.h0 0
    //      =>
    // DISCARD.f32.lt x.h0 0
    fn fuse_discard(&self, s: &Shader, op: &OpDiscard) -> Option<Op> {
        let cond_src = if op.srcs[0].is_zero() {
            &op.srcs[1]
        } else if op.srcs[1].is_zero() {
            &op.srcs[0]
        } else {
            return None;
        };
        if op.cmp_op != CmpOp::Ne || !cond_src.src_mod.is_none() {
            return None;
        }

        let SrcRef::SSA(cond_vec) = &cond_src.src_ref else {
            return None;
        };
        debug_assert_eq!(cond_vec.len(), 1);
        let cond_ssa = cond_vec[0];

        let cmp = self.get_foldable_cmp(s, cond_ssa)?;
        if !cmp.is_float() || cmp.accum_op() != CmpAccumOp::None {
            return None;
        }

        let srcs = if cond_ssa.bits() == 16 {
            if !cond_src.swizzle.is_f16_widen() || cmp.src_type().bits() != 16 {
                return None;
            }

            cmp.srcs().clone().map(|x| x.swizzle(cond_src.swizzle))
        } else {
            if !cond_src.swizzle.is_none() || cmp.src_type().bits() != 32 {
                return None;
            }
            cmp.srcs().clone()
        };

        Some(Op::from(OpDiscard {
            cmp_op: cmp.cmp_op(),
            srcs,
        }))
    }

    fn build_mux_csel(&self, s: &Shader, mux: &OpMux) -> Option<(SSAValue, Op)> {
        if mux.mux_op != MuxOp::IntZero || !mux.sel.src_mod.is_none() {
            return None;
        }
        debug_assert!(mux.dst_type.total_bits() <= 32);

        let SrcRef::SSA(sel_ssa) = &mux.sel.src_ref else {
            return None;
        };
        let sel_ssa = sel_ssa[0];
        let cmp = self.get_cmp(s, sel_ssa)?;
        if cmp.accum_op() != CmpAccumOp::None
            || cmp.src_type().bits() != mux.dst_type.bits()
        {
            return None;
        }

        let cmp_srcs = cmp.srcs().clone().map(|x| x.swizzle(mux.sel.swizzle));
        let op = OpCSel {
            dst: mux.dst.clone(),
            cmp_type: cmp.src_type(),
            cmp_op: cmp.cmp_op(),
            cmp_srcs,
            sel_srcs: [mux.src1.clone(), mux.src0.clone()],
        };

        if !op.is_valid_variant(op.cmp_type) {
            return None;
        }
        Some((sel_ssa, op.into()))
    }

    // c = FCMP.f32.lt a, b
    // d = MUX.i32.int_zero y, x, c
    //      =>
    // d = CSEL.f32.lt a, b, x, y
    fn fuse_mux_csel(&self, s: &Shader, mux: &OpMux) -> Option<Op> {
        let (sel_ssa, op) = self.build_mux_csel(s, mux)?;
        let entry = &self.ssa_map[sel_ssa];
        // Allow multi-use vector selects when EVERY use of `c` folds into CSEL,
        // so the original FCMP/ICMP becomes dead (-1 instr, -1 live reg).
        if entry.use_count != 1 && entry.mux_foldable_uses != entry.use_count {
            return None;
        }
        Some(op)
    }

    // c = FCMP.f32.lt a, b
    // f = FCMP.f32.lt d, e
    // g = OR c, d
    //      =>
    // c = FCMP.f32.lt a, b
    // g = FCMP_OR.f32.lt d, e, c
    fn fuse_shift_lop_accum(
        &self,
        s: &Shader,
        lop: &OpShiftLop,
    ) -> Option<Op> {
        if lop.not_result
            || lop.shift_op != ShiftOp::None
            || lop.dst_type.total_bits() > 32
        {
            return None;
        }

        let accum_op = match lop.logic_op {
            LogicOp::And => CmpAccumOp::And,
            LogicOp::Or => CmpAccumOp::Or,
            _ => return None,
        };

        let src0_ssa = lop.src0.as_ssa()?[0];
        let src2_ssa = lop.src2.as_ssa()?[0];

        let no_accum = |x: &CmpRef| x.accum_op() == CmpAccumOp::None;
        let (cmp_entry, accum_src) = if let Some(cmp) =
            self.get_foldable_cmp(s, src0_ssa).filter(no_accum)
        {
            (cmp, src2_ssa)
        } else if let Some(cmp) =
            self.get_foldable_cmp(s, src2_ssa).filter(no_accum)
        {
            (cmp, src0_ssa)
        } else {
            return None;
        };

        // Check if the other source is a cmp-result with the same type
        if (cmp_entry.res_type(), cmp_entry.src_type().bits())
            != self.cmp_res_type(s, accum_src)?
        {
            return None;
        }

        Some(cmp_entry.with_accum(lop.dst.clone(), accum_src.into(), accum_op))
    }

    // n = ICMP.ne c 0
    // BRANCH.not n
    //      =>
    // BRANCH.not c
    // Also flips the polarity:
    // n = ICMP.eq c 0
    // BRANCH.not n
    //      =>
    // BRANCH c
    fn fuse_branch(&self, s: &Shader, branch: &OpBranch) -> Option<Op> {
        if branch.combine_op != BranchCombineOp::None
            || !branch.cond.src_mod.is_none()
        {
            return None;
        }

        let SrcRef::SSA(cond_vec) = &branch.cond.src_ref else {
            return None;
        };
        debug_assert_eq!(cond_vec.len(), 1);
        let cond_ssa = cond_vec[0];

        let cmp = self.get_foldable_cmp(s, cond_ssa)?;
        if cmp.is_float() || cmp.accum_op() != CmpAccumOp::None {
            return None;
        }

        if cmp.cmp_op() != CmpOp::Eq && cmp.cmp_op() != CmpOp::Ne {
            return None;
        }

        let c = if cmp.srcs()[0].is_zero() {
            &cmp.srcs()[1]
        } else if cmp.srcs()[1].is_zero() {
            &cmp.srcs()[0]
        } else {
            return None;
        };

        if cond_ssa.bits() != 32 || cmp.src_type().bits() != 32 {
            return None;
        }

        Some(Op::from(OpBranch {
            not: branch.not ^ (cmp.cmp_op() == CmpOp::Eq),
            cond: c.clone(),
            combine_op: branch.combine_op,
            label: branch.label,
        }))
    }

    pub fn visit(&self, s: &Shader, i: &Instr) -> Option<Op> {
        match &i.op {
            Op::Discard(op) => self.fuse_discard(s, op),
            Op::Mux(op) => self.fuse_mux_csel(s, op),
            Op::ShiftLop(op) => self.fuse_shift_lop_accum(s, op),
            Op::Branch(op) => self.fuse_branch(s, op),
            _ => None,
        }
    }
}

/// Fuses instruction sequences into equivalent but shorter ones
///
/// Many instructions can do an "implicit" AND X, OR X. For example:
/// FCMP.ge.or A B ACCUM.  This pass fuses (OR (FCMP A B) ACCUM) into
/// (FCMP_OR A B ACCUM).
impl Shader<'_> {
    pub fn opt_fuse(&mut self) -> bool {
        let mut ctx = Fuse::new(self.ssa_alloc.count());

        // Pass 1: gather SSA use_count and def_site
        for (block_idx, block) in self.blocks.iter().enumerate() {
            for (instr_idx, instr) in block.instrs.iter().enumerate() {
                let idx = InstrIdx {
                    instr_idx,
                    block_idx,
                };
                ctx.prepass_visit(instr, idx);
            }
        }

        // Pass 1b: count how many uses of multi-use compares are foldable OpMux
        for block in self.blocks.iter() {
            for instr in block.instrs.iter() {
                if let Op::Mux(mux) = &instr.op {
                    if let Some((sel_ssa, op)) = ctx.build_mux_csel(self, mux) {
                        if ctx.ssa_map[sel_ssa].use_count > 1
                            && op_supports_srcs(self.model, &op)
                        {
                            ctx.ssa_map[sel_ssa].mux_foldable_uses += 1;
                        }
                    }
                }
            }
        }

        // Pass 2: actual fusions
        let mut progress = false;
        for block_idx in 0..self.blocks.len() {
            for instr_idx in 0..self.blocks[block_idx].instrs.len() {
                let i = &self.blocks[block_idx].instrs[instr_idx];
                let repl = ctx
                    .visit(self, i)
                    .filter(|op| op_supports_srcs(self.model, op));
                let Some(repl_op) = repl else {
                    continue;
                };
                progress = true;
                // No need to update the prepass map
                self.blocks[block_idx].instrs[instr_idx].op = repl_op;
            }
        }
        progress
    }
}
