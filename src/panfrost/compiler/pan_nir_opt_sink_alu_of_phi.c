/*
 * Copyright © 2026 Alhkxsj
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
   case nir_op_umax:
      *identity_out = 0;
      return true;
   case nir_op_iand:
   case nir_op_umin:
      *identity_out = BITFIELD64_MASK(bit_size);
      return true;
   default:
      return false;
   }
}

/* Sink commutative scalar integer ALU ops through a two-source nir_if phi
 * whenever one branch supplies the operation's identity element:
 *
 *    if (cond) {
 *       v = ...;
 *    } else {
 *    }
 *    p = phi(then: v, else: identity);
 *    r = op(acc, p);
 *
 * becomes:
 *
 *    if (cond) {
 *       v = ...;
 *       v2 = op(acc, v);
 *    } else {
 *    }
 *    r = phi(then: v2, else: acc);
 *
 * Supporting ior/ixor/iadd/umax (identity 0) and iand/umin (identity ~0) lets
 * Valhall eliminate identity constant moves, empty else blocks, and redundant
 * post-merge reconvergence ALU instructions.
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

      nir_phi_src *then_src = NULL;
      nir_phi_src *else_src = NULL;
      unsigned num_srcs = 0;
      nir_foreach_phi_src(src, phi) {
         num_srcs++;
         if (src->pred == last_then)
            then_src = src;
         else if (src->pred == last_else)
            else_src = src;
      }

      if (num_srcs != 2 || !then_src || !else_src)
         continue;

      nir_phi_src *id_src = NULL;
      nir_phi_src *val_src = NULL;
      nir_block *val_block = NULL;

      if (nir_src_is_const(then_src->src) &&
          (nir_src_as_uint(then_src->src) & BITFIELD64_MASK(alu->def.bit_size)) ==
             identity) {
         id_src = then_src;
         val_src = else_src;
         val_block = last_else;
      } else if (nir_src_is_const(else_src->src) &&
                 (nir_src_as_uint(else_src->src) &
                  BITFIELD64_MASK(alu->def.bit_size)) == identity) {
         id_src = else_src;
         val_src = then_src;
         val_block = last_then;
      } else {
         continue;
      }

      if (nir_block_ends_in_jump(val_block))
         continue;

      b->cursor = nir_after_block(val_block);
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

   /* Walk blocks in reverse so nested if-merges sink outward-in in one pass. */
   nir_foreach_block_reverse(block, impl) {
      nir_cf_node *prev = nir_cf_node_prev(&block->cf_node);
      if (!prev || prev->type != nir_cf_node_if)
         continue;

      progress |= opt_sink_alu_of_phi_block(&b, block, nir_cf_node_as_if(prev));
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
