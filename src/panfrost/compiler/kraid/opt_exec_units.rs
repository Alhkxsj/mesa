// Copyright © 2026 Collabora, Ltd.
// SPDX-License-Identifier: MIT

use crate::data_type::NumericType;
use crate::ir::*;
use crate::ops::{
    CmpOp, MuxOp, OpCSel, OpIAdd, OpISub, OpMux, OpShiftLop, ShiftOp,
};

fn src_has_no_swizzle_or_zero(src: &Src) -> bool {
    src.swizzle == Swizzle::NONE || src.is_zero()
}

fn normalize_zero_swizzle(mut src: Src) -> Src {
    if src.is_zero() {
        src.swizzle = Swizzle::NONE;
    }
    src
}

/// MUX executes in the SFU unit, while CSEL executes in the CVT unit.  CVT is
/// always wider than the SFU unit by at least 4x, this is always an optimization.
fn try_replace_mux_csel(op: &OpMux) -> Option<OpCSel> {
    if !matches!(op.dst_type, DataType::I32 | DataType::V2I16) {
        return None;
    };

    if !src_has_no_swizzle_or_zero(&op.src0)
        || !src_has_no_swizzle_or_zero(&op.src1)
        || !src_has_no_swizzle_or_zero(&op.sel)
    {
        return None;
    }

    let (cmp_op, num) = match op.mux_op {
        MuxOp::Neg => (CmpOp::Ge, NumericType::SignedInteger),
        MuxOp::IntZero => (CmpOp::Ne, NumericType::SignedInteger),
        MuxOp::FpZero => (CmpOp::Ne, NumericType::Float),
        MuxOp::Bit => return None,
    };

    Some(OpCSel {
        dst: op.dst.clone(),
        cmp_type: DataType::get(op.dst_type.comps(), num, op.dst_type.bits()),
        cmp_op,
        cmp_srcs: [normalize_zero_swizzle(op.sel.clone()), 0u32.into()],
        sel_srcs: [
            normalize_zero_swizzle(op.src1.clone()),
            normalize_zero_swizzle(op.src0.clone()),
        ],
    })
}

/// On Valhall v11+, plain bitwise AND/OR/XOR.i32 execute on CVT (and support
/// inline _IMM forms), whereas v2i16/v4i8 variants execute on SFU (4x narrower)
/// and lack _IMM forms. When neither operand swizzles, widening dst_type to U32
/// is bit-exact and preserves DstLanes (All/H0/H1).
fn try_widen_bitwise_to_u32(op: &mut OpShiftLop, arch: u8) {
    if arch < 11
        || op.shift_op != ShiftOp::None
        || !matches!(
            op.dst_type,
            DataType::V2I16 | DataType::V2U16 | DataType::V4I8 | DataType::V4U8
        )
        || !src_has_no_swizzle_or_zero(&op.src0)
        || !src_has_no_swizzle_or_zero(&op.src2)
    {
        return;
    }

    op.dst_type = DataType::U32;
    if op.src0.is_zero() {
        op.src0.swizzle = Swizzle::NONE;
    }
    if op.src2.is_zero() {
        op.src2.swizzle = Swizzle::NONE;
    }
}

/// Non-saturating ISUB(x, imm) has no inline ISUB_IMM form; converting to
/// IADD(x, -imm) unlocks IADD_IMM (saving an FAU slot or MOV_IMM).
fn try_replace_isub_imm_with_iadd(op: &OpISub) -> Option<OpIAdd> {
    if op.saturate
        || !op.srcs[0].src_mod.is_none()
        || !op.srcs[1].src_mod.is_none()
        || op.srcs[0].swizzle != Swizzle::NONE
        || op.srcs[1].swizzle != Swizzle::NONE
    {
        return None;
    }
    let SrcRef::Imm32(imm) = op.srcs[1].src_ref else {
        return None;
    };
    let neg_val = match op.dst_type {
        DataType::I32 | DataType::U32 => imm.get().wrapping_neg(),
        DataType::V2I16 | DataType::V2U16 => {
            let lo = (imm.get() as u16).wrapping_neg() as u32;
            let hi = ((imm.get() >> 16) as u16).wrapping_neg() as u32;
            lo | (hi << 16)
        }
        _ => return None,
    };

    Some(OpIAdd {
        dst: op.dst.clone(),
        dst_type: op.dst_type,
        saturate: false,
        srcs: [op.srcs[0].clone(), Src::from(neg_val)],
    })
}

fn translate_instr(i: &mut Instr, arch: u8) {
    match &mut i.op {
        Op::Mux(op) => {
            if let Some(csel) = try_replace_mux_csel(op) {
                i.op = csel.into();
            }
        }
        Op::ShiftLop(op) => {
            try_widen_bitwise_to_u32(op, arch);
        }
        Op::ISub(op) => {
            if let Some(iadd) = try_replace_isub_imm_with_iadd(op) {
                i.op = iadd.into();
            }
        }
        _ => {}
    }
}

impl Shader<'_> {
    /// Tries to replace operations with cheaper, equivalent ones (MUX -> CSEL,
    /// v2i16/v4i8 bitwise -> i32 on CVT, ISUB imm -> IADD -imm). Runs before
    /// constant lowering/promotion so newly unlocked _IMM forms avoid FAU use.
    pub fn opt_exec_units(&mut self) {
        let arch = self.model.arch();
        self.map_instrs(|mut i, _| {
            translate_instr(&mut i, arch);
            [i].into()
        });
    }
}
