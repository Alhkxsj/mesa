// Copyright © 2026 Collabora, Ltd.
// SPDX-License-Identifier: MIT

use crate::ir::*;
use crate::ops::{OpBranch, OpNop};
use compiler::cfg::*;
use rustc_hash::{FxBuildHasher, FxHashMap, FxHashSet};

fn validate_jump_instr(instr: &Instr) {
    match &instr.op {
        Op::Branch(_) => (),
        Op::Nop(_) if instr.flow.get_end_shader() => (),
        _ => panic!("All blocks must end in BRANCH or NOP.end"),
    }
}

fn as_uncond_jump(b: &BasicBlock) -> Option<&OpBranch> {
    match &b.instrs[..] {
        [instr] => match &instr.op {
            Op::Branch(op) if op.is_unconditional() => Some(op.as_ref()),
            _ => None,
        },
        _ => None,
    }
}

enum Jump {
    End,
    Branch(Label),
}

// Repairs the block CFG by checking the Branches and fall-throughs encoded
// in the real blocks, this will also clean-up empty blocks by replacing
// them with their fall-throughs.
pub fn repair_cfg(s: &mut Shader) {
    // CFGBuilder takes care of removing dead blocks for us
    // We use the basic block's label to identify it
    let mut cfg = CFGBuilder::<_, _, FxBuildHasher>::new();
    let n = s.blocks.len();

    // Resolve empty blocks to the first fallthrough non-empty label
    let mut remap: FxHashMap<Label, Label> = Default::default();
    for i in (0..n).rev() {
        let label = s.blocks[i].label;
        if s.blocks[i].instrs.is_empty() {
            assert!(i + 1 < n);
            let next_label = s.blocks[i + 1].label;
            remap.insert(label, *remap.get(&next_label).unwrap());
        } else {
            remap.insert(label, label);
        }
    }

    for bi in 0..n {
        let current_label = s.blocks[bi].label;
        let fall_label = s.blocks.get(bi + 1).map(|x| x.label);

        let Some(last) = s.blocks[bi].instrs.last_mut() else {
            continue; // Skip, will be removed by remapping
        };

        match &mut last.op {
            Op::Branch(op) => {
                if let Some(&target) = remap.get(&op.label) {
                    op.label = target;
                }
                cfg.add_edge(current_label, op.label);
                if op.is_unconditional() || Some(op.label) == fall_label {
                    continue; // No fall-through
                }

                let succ = s.blocks.succ_indices(bi);
                assert!(succ.len() == 2);
                assert!(succ[0] == bi + 1 || succ[1] == bi + 1);

                let fall_label =
                    fall_label.expect("Cannot fall through last block");
                let fall_through = *remap.get(&fall_label).unwrap();
                cfg.add_edge(current_label, fall_through);
            }
            Op::Nop(_) => {
                assert!(last.flow.get_end_shader());
            }
            _ => {
                panic!("All blocks must end in BRANCH or NOP.end");
            }
        }
    }

    for block in s.blocks.drain() {
        if !block.instrs.is_empty() {
            cfg.add_node(block.label, block);
        }
    }

    s.blocks = cfg.as_cfg(false);
}

impl Shader<'_> {
    /// This pass replaces jumps to empty blocks with a single successor with
    /// jumps to the successor.  This is especially common with if ladders
    /// where we go 2 or 3 ifs deep and then everyone reconverges at the end.
    /// We need those extra blocks when doing RA in case we need to place a phi.
    /// But once RA is complete, if any empty blocks with a single successor
    /// remain, they can be eliminated.
    ///
    /// The one exception here is loop headers.  We can't thread a jump to a
    /// loop header because that would let control flow jump into the middle of
    /// a loop, breaking dominance.  Every path into a loop must go through the
    /// loop header.
    pub fn opt_jump_thread(&mut self) {
        let mut progress = false;

        // A branch to label can be replaced with Jump
        let mut jumps: FxHashMap<Label, Jump> = Default::default();

        // Labels of all blocks which are potential jump targets.  This prevents
        // us from threading through loop headers or back edges, which might
        // break our CFG assumptions.
        let mut labels: FxHashSet<Label> = Default::default();

        // Invariant 1:
        //
        //      At the end of each loop iteration, every trivial block with
        //      an index in [i, blocks.len()) is represented in jumps.keys()
        //
        // Invariant 2:
        //
        //      jumps.values() never contains a branch to a trivial block
        //
        for bi in (0..self.blocks.len()).into_iter().rev() {
            let is_loop_header = self.blocks.is_loop_header(bi);
            let block = &mut self.blocks[bi];
            let label = block.label;

            // Prior to jump threading, every block ends in BRANCH or NOP.end
            let is_empty = block.instrs.len() == 1;
            let last = block.instrs.last_mut().unwrap();
            validate_jump_instr(last);

            if let Op::Branch(op) = &mut last.op {
                match jumps.get(&op.label) {
                    Some(Jump::Branch(label)) => {
                        // A branch label can always be replaced
                        op.label = *label;
                        progress = true;
                    }
                    Some(Jump::End) => {
                        // We can only replace a branch with NOP.end if it's
                        // unconditional.  We can't predicate flow modifiers
                        if op.is_unconditional() {
                            last.op = Op::Nop(OpNop {});
                            last.flow.set_end_shader();
                            progress = true;
                        }
                    }
                    None => (),
                }
                // If the branch target was previously a trivial block then the
                // branch was previously a forward edge (see above) and by
                // invariants 1 and 2 we just updated the branch to target a
                // nontrivial block
            }

            // Disallow threading through loop headers.  While we want to thread
            // forward edges, loop headers need to act as a barrier so we don't
            // end up breaking dominance by having a block jump directly to the
            // inside of a loop.
            if is_empty && !is_loop_header {
                match &last.op {
                    Op::Branch(op) => {
                        // We can only add a branch if it is an unconditional
                        // forward branch.
                        if op.is_unconditional() && labels.contains(&op.label) {
                            jumps.insert(label, Jump::Branch(op.label));
                        }
                    }
                    Op::Nop(_) => {
                        assert!(last.flow.get_end_shader());
                        jumps.insert(label, Jump::End);
                    }
                    _ => panic!("All blocks must end in BRANCH or NOP.end"),
                }
            }

            labels.insert(label);
        }

        if progress {
            // We don't update the CFG above, so rewrite it now
            repair_cfg(self);
        }
    }

    /// Optimizes branches where the fall-through block jumps
    ///
    /// Case 1:
    /// Before              After
    /// b1: ...           | b1: ...
    ///     BRANCH %0 b3  |     BRANCH.not %0 bN
    /// b2: JUMP bN       | b2: (empty)
    /// b3: ...           | b3: ...
    ///
    /// That takes care of most loop breaks.  Even if bN is a backwards jump we
    /// don't break thread order.
    ///
    /// Case 2:
    /// Before
    /// b1: ...           | b1: ...
    ///     BRANCH b3     |     BRANCH back
    /// b2: JUMP forward  | b2: JUMP forward
    /// b3: JUMP back     | b3: (empty)
    /// b4: ...           | b4: ...
    ///
    /// This case only works if the b2 is forward, otherwise we could invert the
    /// backward jumps, breaking divergent threads execution order.  b3 could
    /// never be a forward jump due to jump-threading
    pub fn opt_branch_over_jump(&mut self) {
        // Labels seen
        let mut fw_labels: FxHashSet<Label> = Default::default();
        let mut progress = false;

        for bi in (0..self.blocks.len()).into_iter().rev() {
            if let Some(next_block) = self.blocks.get(bi + 1) {
                fw_labels.insert(next_block.label);
            }
            let only_predecessor = |si| self.blocks.pred_indices(si) == [bi];

            let last = self.blocks[bi].instrs.last().unwrap();
            let branch = match &last.op {
                Op::Branch(op) if !op.is_unconditional() => op,
                _ => continue,
            };

            let Some(else_branch) =
                self.blocks.get(bi + 1).and_then(|x| as_uncond_jump(x))
            else {
                continue; // bi+1 isn't an uncond jump
            };
            let Some(then_block) = self.blocks.get(bi + 2) else {
                continue; // no bi+2 exists
            };

            if then_block.label != branch.label {
                continue; // bi doesn't branch to bi+2
            }

            // Now we're sure that there's the following CFG:
            // if (!cond) {
            //   else_block (unconditional jump block)
            // } else {
            //   then_block
            // }
            //
            // IF then_block is a jump too, and else_block is forwards we can be
            // smarter and rewrite everything as:
            // if (cond) -> then_jump
            //
            // This breaks if else_block is backwards too (we could reorder
            // backward jumps, breaking reconvergence).
            if fw_labels.contains(&else_branch.label)
                && only_predecessor(bi + 2)
            {
                if let Some(then_branch) = as_uncond_jump(then_block) {
                    let next = then_branch.label;
                    let Op::Branch(op) =
                        &mut self.blocks[bi].instrs.last_mut().unwrap().op
                    else {
                        unreachable!();
                    };
                    op.label = next;

                    // then_block will be removed by repair_cfg
                    progress = true;

                    continue;
                }
            }

            if !only_predecessor(bi + 1) {
                continue; // bi+1 is not reached only by falling through bi
            }

            let next = else_branch.label;
            let Op::Branch(op) =
                &mut self.blocks[bi].instrs.last_mut().unwrap().op
            else {
                unreachable!();
            };
            op.not ^= true;
            op.label = next;

            // The next block can be removed entirely (it was just a jump)
            self.blocks[bi + 1].instrs.clear();
            progress = true;
        }

        if progress {
            // Fix CFG successors and remove empty blocks
            repair_cfg(self);
        }
    }

    /// This pass replaces jumps to the following block with fall-through
    pub fn opt_fall_through(&mut self) {
        for bi in (0..self.blocks.len()).into_iter().rev() {
            // Every block ends in something
            let last = self.blocks[bi].instrs.last().unwrap();
            match &last.op {
                Op::Branch(op) => {
                    let next = self.blocks.get(bi + 1);
                    if next.is_some_and(|next| op.label == next.label) {
                        let branch = self.blocks[bi].instrs.pop().unwrap();
                        assert!(matches!(branch.op, Op::Branch(_)));
                        assert!(branch.flow == FlowCtrl::NONE);
                    }
                }
                Op::Nop(_) => {
                    assert!(last.flow.get_end_shader());
                }
                _ => panic!("All blocks must end in BRANCH or NOP.end"),
            }
        }
    }
}
