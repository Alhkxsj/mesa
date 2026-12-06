/*
 * Copyright © 2026 Collabora Ltd.
 * SPDX-License-Identifier: MIT
 */

#include "nir_builder.h"
#include "pan_nir.h"

static bool
alu_identity_value(nir_op op, unsigned bit_size, uint64_t *identity_out)
{
   switch (op) {
   case nir_op_ior:
   case nir_op_ixor:
   case nir_op_iadd:
      *identity_out = 0;
      return true;
   case nir_op_iand:
      *identity_out = BITFIELD64_MASK(bit_size);
      return true;
   default:
      return false;
   }
}

/* Sink commutative integer ALU operations of the form:
 *
 *    if (cond) {
 *       v = ...;
 *    } else {
 *    }
 *    p = phi(then: v, else: identity);
 *    r = op(acc, p);
 *
 * into the non-identity branch:
 *
 *    if (cond) {
 *       v = ...;
 *       v2 = op(acc, v);
 *    } else {
 *    }
 *    r = phi(then: v2, else: acc);
 *
 * When the identity branch is empty, this eliminates both the identity constant
 * materialization on that path and the post-merge ALU instruction (allowing
 * empty-block and reconvergence elimination on Valhall).
 */
static bool
opt_sink_alu_of_phi_block(nir_builder *b, nir_block *block, nir_if *nif)
{
   nir_cf_node *prev_before = nir_cf_node_prev(&nif->cf_node);
   if (!prev_before || prev_before->type != nir_cf_node_block)
      return false;

   nir_block *before_if = nir_cf_node_as_block(prev_before);
   nir_block *last_then = nir_if_last_then_block(nif);
   nir_block *last_else = nir_if_last_else_block(nif);
   bool progress = false;

   nir_foreach_instr_safe(instr, block) {
      if (instr->type != nir_instr_type_alu)
         continue;

      nir_alu_instr *alu = nir_instr_as_alu(instr);
      uint64_t identity = 0;
      if (alu->def.num_components != 1 || alu->def.bit_size == 1 ||
          !alu_identity_value(alu->op, alu->def.bit_size, &identity))
         continue;

      if (nir_src_num_components(alu->src[0].src) != 1 ||
          nir_src_num_components(alu->src[1].src) != 1 ||
          alu->src[0].src.ssa == alu->src[1].src.ssa)
         continue;

      nir_phi_instr *phi = NULL;
      nir_def *acc = NULL;

      for (unsigned i = 0; i < 2; i++) {
         nir_def *cand_phi = alu->src[i].src.ssa;
         nir_def *cand_acc = alu->src[1 - i].src.ssa;

         if (nir_def_instr(cand_phi)->type != nir_instr_type_phi ||
             nir_def_instr(cand_phi)->block != block)
            continue;

         if (!list_is_singular(&cand_phi->uses))
            continue;

         if (!nir_block_dominates(nir_def_instr(cand_acc)->block, before_if))
            continue;

         phi = nir_instr_as_phi(nir_def_instr(cand_phi));
         acc = cand_acc;
         break;
      }

      if (!phi)
         continue;

      nir_phi_src *srcs[2] = { NULL, NULL };
      unsigned num_srcs = 0;
      nir_foreach_phi_src(ps, phi) {
         if (num_srcs >= 2) {
            num_srcs = 3;
            break;
         }
         srcs[num_srcs++] = ps;
      }
      if (num_srcs != 2)
         continue;

      if (srcs[0]->pred == srcs[1]->pred ||
          (srcs[0]->pred != last_then && srcs[0]->pred != last_else) ||
          (srcs[1]->pred != last_then && srcs[1]->pred != last_else) ||
          nir_block_ends_in_jump(srcs[0]->pred) ||
          nir_block_ends_in_jump(srcs[1]->pred))
         continue;

      bool s0_id = nir_src_is_const(srcs[0]->src) &&
                   nir_src_as_uint(srcs[0]->src) == identity;
      bool s1_id = nir_src_is_const(srcs[1]->src) &&
                   nir_src_as_uint(srcs[1]->src) == identity;

      if (!s0_id && !s1_id)
         continue;

      if (s0_id && s1_id) {
         nir_def_rewrite_uses(&alu->def, acc);
         nir_instr_remove(&alu->instr);
         nir_instr_remove(&phi->instr);
         progress = true;
         continue;
      }

      nir_phi_src *id_src = s0_id ? srcs[0] : srcs[1];
      nir_phi_src *val_src = s0_id ? srcs[1] : srcs[0];

      b->cursor = nir_after_block_before_jump(val_src->pred);
      nir_def *sunk = nir_build_alu2(b, alu->op, acc, val_src->src.ssa);

      nir_src_rewrite(&id_src->src, acc);
      nir_src_rewrite(&val_src->src, sunk);

      nir_def_rewrite_uses(&alu->def, &phi->def);
      nir_instr_remove(&alu->instr);
      progress = true;
   }

   return progress;
}

static bool
opt_sink_alu_of_phi_impl(nir_function_impl *impl)
{
   nir_metadata_require(impl, nir_metadata_dominance);

   nir_builder b = nir_builder_create(impl);
   bool progress = false;

   /* Walk in reverse so sinking out of an outer if immediately exposes the
    * inner if's merge block in the same pass.
    */
   nir_foreach_block_reverse(block, impl) {
      nir_cf_node *prev = nir_cf_node_prev(&block->cf_node);
      if (prev && prev->type == nir_cf_node_if)
         progress |=
            opt_sink_alu_of_phi_block(&b, block, nir_cf_node_as_if(prev));
   }

   return nir_progress(progress, impl, nir_metadata_control_flow);
}

bool
pan_nir_opt_sink_alu_of_phi(nir_shader *nir)
{
   bool progress = false;

   nir_foreach_function_impl(impl, nir) {
      progress |= opt_sink_alu_of_phi_impl(impl);
   }

   return progress;
}
