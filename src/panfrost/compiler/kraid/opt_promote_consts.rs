// Copyright © 2026 Arm Ltd.
// SPDX-License-Identifier: MIT

use std::cmp::Reverse;
use std::num::{NonZeroU32, NonZeroU64};

use crate::ir::*;
use kraid_bindings::*;
use rustc_hash::FxHashMap;

#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, PartialOrd, Ord)]
enum ConstEntry {
    I32(NonZeroU32),
    I64(NonZeroU64),
}

impl ConstEntry {
    fn from_src_promotable(
        model: &dyn Model,
        op: &Op,
        src: &Src,
    ) -> Option<Self> {
        match &src.src_ref {
            SrcRef::Imm32(v) => {
                // Already encodable inline, so it needs no FAU slot
                if model.op_src_supports_imm32(op, src, v.get()) {
                    None
                } else {
                    Some(ConstEntry::I32(*v))
                }
            }
            SrcRef::Imm64(v) => Some(ConstEntry::I64(*v)),
            _ => None,
        }
    }

    fn words(self) -> u8 {
        match self {
            ConstEntry::I32(_) => 1,
            ConstEntry::I64(_) => 2,
        }
    }
}

#[derive(Default)]
struct ConstTable(FxHashMap<ConstEntry, u32>);

impl ConstTable {
    fn add_op_src(
        &mut self,
        model: &dyn Model,
        op: &Op,
        src: &Src,
        weight: u32,
    ) {
        let Some(key) = ConstEntry::from_src_promotable(model, op, src) else {
            return;
        };

        self.0
            .entry(key)
            .and_modify(|w| *w = w.saturating_add(weight))
            .or_insert(weight);
    }

    fn into_sorted(self) -> Vec<(ConstEntry, u32)> {
        let mut weighted: Vec<_> = self.0.into_iter().collect();
        // Break ties using the entry itself
        weighted.sort_by_key(|(e, w)| Reverse((*w, *e)));
        weighted
    }
}

fn fau_available(fau: &pan_fau_layout) -> u32 {
    unsafe { pan_fau_available(fau) as u32 }
}

fn fau_emit_const(fau: &mut pan_fau_layout, imm: u32) -> u16 {
    unsafe { pan_fau_emit_const(fau, imm) }.try_into().unwrap()
}

fn instr_fau_usage(instr: &Instr) -> (bool, u8) {
    let mut has_non_small = false;
    let mut words: u8 = 0;
    for src in instr.srcs() {
        if let SrcRef::FAU(fau) = &src.src_ref {
            if !fau.page.is_small_const() {
                has_non_small = true;
            }
            words = words.saturating_add(if fau.load64 { 2 } else { 1 });
        }
    }
    (has_non_small, words)
}

fn promote_consts(s: &mut Shader, fau: &mut pan_fau_layout) {
    let single_fau_idx = s.model.fau().single_fau_ram_index;
    let mut const_table = ConstTable::default();
    let mut pair_weights: FxHashMap<(NonZeroU32, NonZeroU32), u32> =
        FxHashMap::default();

    // Weight constant uses exponentially by loop nesting depth so hot loop
    // constants take priority for limited FAU slots.
    for (bi, block) in s.blocks.iter().enumerate() {
        let depth = s.blocks.loop_depth(bi).min(3);
        let weight = 1u32 << (depth * 3);
        for instr in block.instrs.iter() {
            let (has_non_small, existing_words) = instr_fau_usage(instr);
            // On arch < 14 (single_fau_ram_index), promoting an immediate into
            // an op that already reads a non-SmallConst FAU slot guarantees
            // eviction to MOV in legalize_early, wasting an FAU slot for 0 gain.
            if (single_fau_idx && has_non_small) || existing_words >= 2 {
                continue;
            }

            let mut op_i32s: [Option<NonZeroU32>; 2] = [None, None];
            let mut op_i32_count = 0usize;

            for src in instr.srcs() {
                let Some(entry) =
                    ConstEntry::from_src_promotable(s.model, &instr.op, src)
                else {
                    continue;
                };
                if existing_words + entry.words() > 2 {
                    continue;
                }
                const_table.add_op_src(s.model, &instr.op, src, weight);

                if single_fau_idx && existing_words == 0 {
                    if let ConstEntry::I32(v) = entry {
                        if op_i32_count == 0 {
                            op_i32s[0] = Some(v);
                            op_i32_count = 1;
                        } else if op_i32_count == 1 && op_i32s[0] != Some(v) {
                            op_i32s[1] = Some(v);
                            op_i32_count = 2;
                        }
                    }
                }
            }

            if op_i32_count == 2 {
                let a = op_i32s[0].unwrap();
                let b = op_i32s[1].unwrap();
                let key = if a < b { (a, b) } else { (b, a) };
                pair_weights
                    .entry(key)
                    .and_modify(|w| *w = w.saturating_add(weight))
                    .or_insert(weight);
            }
        }
    }

    let avail = fau_available(fau);
    // Carve a range aligned to 64-bits (2 words)
    let mut aligned = avail.saturating_sub(fau.count % 2) & !1;
    // But let's still fill the holes
    let mut holes = avail - aligned;

    let mut selected32 = Vec::new();
    let mut selected64 = Vec::new();
    for (entry, _) in const_table.into_sorted() {
        if aligned == 0 && holes == 0 {
            break;
        }
        let words = u32::from(entry.words());
        if words == 1 && holes > 0 {
            holes -= 1;
        } else if words <= aligned {
            aligned -= words;
        } else {
            continue;
        }

        match entry {
            ConstEntry::I32(imm32) => selected32.push(imm32),
            ConstEntry::I64(imm64) => selected64.push(imm64),
        }
    }

    let mut entry_to_idx = FxHashMap::default();
    let mut placed32 = rustc_hash::FxHashSet::default();

    // Greedily pick disjoint co-occurring 32-bit constant pairs to pack into
    // aligned (2k, 2k+1) 64-bit FAU slots on single_fau_ram_index hardware.
    let mut packed_pairs: Vec<(NonZeroU32, NonZeroU32)> = Vec::new();
    if single_fau_idx && !pair_weights.is_empty() && selected32.len() >= 2 {
        let sel_set: rustc_hash::FxHashSet<NonZeroU32> =
            selected32.iter().copied().collect();
        let mut sorted_pairs: Vec<((NonZeroU32, NonZeroU32), u32)> =
            pair_weights
                .into_iter()
                .filter(|((a, b), _)| sel_set.contains(a) && sel_set.contains(b))
                .collect();
        sorted_pairs.sort_by_key(|(pair, w)| Reverse((*w, *pair)));

        let mut paired = rustc_hash::FxHashSet::default();
        for ((a, b), _) in sorted_pairs {
            if !paired.contains(&a) && !paired.contains(&b) {
                paired.insert(a);
                paired.insert(b);
                packed_pairs.push((a, b));
            }
        }
    }

    let paired_set: rustc_hash::FxHashSet<NonZeroU32> = packed_pairs
        .iter()
        .flat_map(|&(a, b)| [a, b])
        .collect();
    let mut unpaired32: Vec<NonZeroU32> = selected32
        .iter()
        .copied()
        .filter(|v| !paired_set.contains(v))
        .collect();
    let mut unpaired_iter = unpaired32.drain(..);

    let needs_align = !selected64.is_empty() || !packed_pairs.is_empty();
    // If we have an unaligned hole before 64-bit/paired entries, fill it with
    // an unpaired 32-bit constant so pairs and 64-bit entries stay 64-bit aligned.
    if needs_align && (fau.count % 2) != 0 {
        if let Some(imm32) = unpaired_iter.next() {
            let fau_idx = fau_emit_const(fau, imm32.get());
            entry_to_idx.insert(ConstEntry::I32(imm32), fau_idx);
            placed32.insert(imm32);
        } else if !selected64.is_empty() {
            fau_emit_const(fau, 0);
        }
    }

    for imm64 in selected64 {
        let fau_idx = fau_emit_const(fau, imm64.get() as u32);
        fau_emit_const(fau, (imm64.get() >> 32) as u32);
        debug_assert_eq!(fau_idx % 2, 0);
        entry_to_idx.insert(ConstEntry::I64(imm64), fau_idx);
    }

    for (a, b) in packed_pairs {
        if (fau.count % 2) == 0 && fau_available(fau) >= 2 {
            let idx_a = fau_emit_const(fau, a.get());
            let idx_b = fau_emit_const(fau, b.get());
            debug_assert_eq!(idx_a >> 1, idx_b >> 1);
            entry_to_idx.insert(ConstEntry::I32(a), idx_a);
            entry_to_idx.insert(ConstEntry::I32(b), idx_b);
            placed32.insert(a);
            placed32.insert(b);
        }
    }

    for imm32 in unpaired_iter {
        if fau_available(fau) == 0 {
            break;
        }
        let fau_idx = fau_emit_const(fau, imm32.get());
        entry_to_idx.insert(ConstEntry::I32(imm32), fau_idx);
        placed32.insert(imm32);
    }

    // Emit any remaining selected32 from pairs that couldn't align (e.g. odd hole only)
    for imm32 in selected32 {
        if placed32.contains(&imm32) {
            continue;
        }
        if fau_available(fau) == 0 {
            break;
        }
        let fau_idx = fau_emit_const(fau, imm32.get());
        entry_to_idx.insert(ConstEntry::I32(imm32), fau_idx);
        placed32.insert(imm32);
    }

    for block in s.blocks.iter_mut() {
        for instr in block.instrs.iter_mut() {
            let (has_non_small, mut used_words) = instr_fau_usage(instr);
            if (single_fau_idx && has_non_small) || used_words >= 2 {
                continue;
            }
            let mut chosen_slot64: Option<u16> = None;

            for src_idx in 0..instr.srcs().len() {
                let src = &instr.srcs()[src_idx];

                let Some(entry) =
                    ConstEntry::from_src_promotable(s.model, &instr.op, src)
                else {
                    continue;
                };
                let Some(&idx) = entry_to_idx.get(&entry) else {
                    continue;
                };
                let slot64 = idx >> 1;
                if single_fau_idx {
                    if let Some(prev_slot) = chosen_slot64 {
                        if prev_slot != slot64 {
                            // Avoid introducing a second distinct FAU slot that
                            // legalize_early would immediately evict to MOV.
                            continue;
                        }
                    }
                }
                let need_words = if chosen_slot64 == Some(slot64)
                    && matches!(entry, ConstEntry::I32(_))
                {
                    // Same 64-bit slot (same word or paired word) fits in 2 words total
                    let already_same_word = instr.srcs()[..src_idx].iter().any(|s| {
                        matches!(
                            s.src_ref,
                            SrcRef::FAU(f) if f.page == FAUPage::User && f.idx == idx
                        )
                    });
                    if already_same_word { 0 } else { 1 }
                } else {
                    entry.words()
                };
                if used_words + need_words > 2 {
                    continue;
                }

                let fau_ref = match entry {
                    ConstEntry::I32(_) => FAURef::user_i32(idx),
                    ConstEntry::I64(_) => FAURef::user_i64(idx),
                };

                instr.srcs_mut()[src_idx].src_ref = SrcRef::FAU(fau_ref);
                used_words += need_words;
                chosen_slot64 = Some(slot64);
            }
        }
    }
}

impl Shader<'_> {
    pub fn opt_promote_consts(&mut self, fau: &mut pan_fau_layout) {
        promote_consts(self, fau);
    }
}
