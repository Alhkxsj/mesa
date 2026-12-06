/*
 * Copyright © 2026 Collabora Ltd.
 * SPDX-License-Identifier: MIT
 */

#include "nir_builder.h"
extern "C" {
#include "panfrost/compiler/pan_nir.h"
}

#include <gtest/gtest.h>

class PanNirOptSinkAluOfPhi : public testing::Test {
 protected:
   PanNirOptSinkAluOfPhi()
   {
      glsl_type_singleton_init_or_ref();
      memset(&options, 0, sizeof(options));
      b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &options,
                                         "sink_alu_of_phi_test");
   }

   ~PanNirOptSinkAluOfPhi()
   {
      ralloc_free(b.shader);
      glsl_type_singleton_decref();
   }

   unsigned count_alu_in_block(nir_block *blk, nir_op op)
   {
      unsigned count = 0;
      nir_foreach_instr(instr, blk) {
         if (instr->type == nir_instr_type_alu &&
             nir_instr_as_alu(instr)->op == op)
            count++;
      }
      return count;
   }

   nir_shader_compiler_options options;
   nir_builder b;
};

TEST_F(PanNirOptSinkAluOfPhi, BasicIorIdentityElse)
{
   nir_def *cond = nir_load_local_invocation_index(&b);
   nir_def *c = nir_ine_imm(&b, cond, 0);
   nir_def *acc = nir_channel(&b, nir_load_workgroup_id(&b), 0);
   nir_def *val = nir_imm_int(&b, 8);
   nir_def *zero = nir_imm_int(&b, 0);

   nir_if *nif = nir_push_if(&b, c);
   nir_block *then_blk = nir_if_last_then_block(nif);
   nir_push_else(&b, nif);
   nir_block *else_blk = nir_if_last_else_block(nif);
   nir_pop_if(&b, nif);

   nir_def *phi = nir_if_phi(&b, val, zero);
   nir_def *res = nir_ior(&b, acc, phi);
   nir_store_shared(&b, res, nir_imm_int(&b, 0));

   nir_block *after_blk = nir_cursor_current_block(b.cursor);

   ASSERT_TRUE(pan_nir_opt_sink_alu_of_phi(b.shader));
   nir_validate_shader(b.shader, "after BasicIorIdentityElse");

   EXPECT_EQ(count_alu_in_block(after_blk, nir_op_ior), 0u);
   EXPECT_EQ(count_alu_in_block(then_blk, nir_op_ior), 1u);
   EXPECT_EQ(count_alu_in_block(else_blk, nir_op_ior), 0u);
   EXPECT_FALSE(pan_nir_opt_sink_alu_of_phi(b.shader));
}

TEST_F(PanNirOptSinkAluOfPhi, CommutativeIdentityInThenAndIand64)
{
   nir_def *idx = nir_load_local_invocation_index(&b);
   nir_def *c = nir_ine_imm(&b, idx, 0);
   nir_def *acc = nir_u2u64(&b, idx);
   nir_def *all_ones = nir_imm_int64(&b, -1);
   nir_def *mask = nir_imm_int64(&b, 0x00ff00ff00ff00ffULL);

   nir_if *nif = nir_push_if(&b, c);
   nir_block *then_blk = nir_if_last_then_block(nif);
   nir_push_else(&b, nif);
   nir_block *else_blk = nir_if_last_else_block(nif);
   nir_pop_if(&b, nif);

   nir_def *phi = nir_if_phi(&b, all_ones, mask);
   nir_def *res = nir_iand(&b, phi, acc);
   nir_store_shared(&b, res, nir_imm_int(&b, 0));

   nir_block *after_blk = nir_cursor_current_block(b.cursor);

   ASSERT_TRUE(pan_nir_opt_sink_alu_of_phi(b.shader));
   nir_validate_shader(b.shader, "after CommutativeIdentityInThenAndIand64");

   EXPECT_EQ(count_alu_in_block(after_blk, nir_op_iand), 0u);
   EXPECT_EQ(count_alu_in_block(then_blk, nir_op_iand), 0u);
   EXPECT_EQ(count_alu_in_block(else_blk, nir_op_iand), 1u);
}

TEST_F(PanNirOptSinkAluOfPhi, NestedIfSinksInOnePass)
{
   nir_def *idx = nir_load_local_invocation_index(&b);
   nir_def *c1 = nir_ine_imm(&b, idx, 0);
   nir_def *c2 = nir_ine_imm(&b, idx, 1);
   nir_def *acc = nir_iadd_imm(&b, idx, 3);
   nir_def *eight = nir_imm_int(&b, 8);
   nir_def *zero = nir_imm_int(&b, 0);

   nir_if *outer = nir_push_if(&b, c1);
   nir_if *inner = nir_push_if(&b, c2);
   nir_block *inner_then = nir_if_last_then_block(inner);
   nir_push_else(&b, inner);
   nir_block *inner_else = nir_if_last_else_block(inner);
   nir_pop_if(&b, inner);
   nir_def *inner_phi = nir_if_phi(&b, eight, zero);
   nir_block *outer_then = nir_if_last_then_block(outer);
   nir_push_else(&b, outer);
   nir_block *outer_else = nir_if_last_else_block(outer);
   nir_pop_if(&b, outer);

   nir_def *outer_phi = nir_if_phi(&b, inner_phi, zero);
   nir_def *res = nir_ior(&b, acc, outer_phi);
   nir_store_shared(&b, res, nir_imm_int(&b, 0));

   nir_block *after_blk = nir_cursor_current_block(b.cursor);

   ASSERT_TRUE(pan_nir_opt_sink_alu_of_phi(b.shader));
   nir_validate_shader(b.shader, "after NestedIfSinksInOnePass");

   EXPECT_EQ(count_alu_in_block(after_blk, nir_op_ior), 0u);
   EXPECT_EQ(count_alu_in_block(outer_then, nir_op_ior), 0u);
   EXPECT_EQ(count_alu_in_block(outer_else, nir_op_ior), 0u);
   EXPECT_EQ(count_alu_in_block(inner_else, nir_op_ior), 0u);
   EXPECT_EQ(count_alu_in_block(inner_then, nir_op_ior), 1u);
}

TEST_F(PanNirOptSinkAluOfPhi, BothBranchesIdentityCollapses)
{
   nir_def *idx = nir_load_local_invocation_index(&b);
   nir_def *c = nir_ine_imm(&b, idx, 0);
   nir_def *zero = nir_imm_int(&b, 0);

   nir_if *nif = nir_push_if(&b, c);
   nir_push_else(&b, nif);
   nir_pop_if(&b, nif);

   nir_def *phi = nir_if_phi(&b, zero, zero);
   nir_def *res = nir_iadd(&b, idx, phi);
   nir_store_shared(&b, res, nir_imm_int(&b, 0));

   nir_block *after_blk = nir_cursor_current_block(b.cursor);

   ASSERT_TRUE(pan_nir_opt_sink_alu_of_phi(b.shader));
   nir_validate_shader(b.shader, "after BothBranchesIdentityCollapses");

   EXPECT_EQ(count_alu_in_block(after_blk, nir_op_iadd), 0u);
}

TEST_F(PanNirOptSinkAluOfPhi, NegativeCasesUntouched)
{
   nir_def *idx = nir_load_local_invocation_index(&b);
   nir_def *c = nir_ine_imm(&b, idx, 0);
   nir_def *one = nir_imm_int(&b, 1);
   nir_def *two = nir_imm_int(&b, 2);
   nir_def *zero = nir_imm_int(&b, 0);
   nir_def *half_mask = nir_imm_int(&b, 0x7fffffff);
   nir_def *bool_t = nir_imm_true(&b);
   nir_def *bool_f = nir_imm_false(&b);

   nir_if *nif = nir_push_if(&b, c);
   nir_push_else(&b, nif);
   nir_pop_if(&b, nif);

   /* Emit all phis at the top of the merge block (required by NIR). */
   nir_def *phi_noid = nir_if_phi(&b, one, two);
   nir_def *phi_multi = nir_if_phi(&b, one, zero);
   nir_def *phi_acc = nir_if_phi(&b, idx, one);
   nir_def *phi_val = nir_if_phi(&b, two, zero);
   nir_def *phi_bad_and = nir_if_phi(&b, one, half_mask);
   nir_def *phi_bool = nir_if_phi(&b, bool_t, bool_f);

   /* 1. Non-identity constants for ior */
   nir_def *r1 = nir_ior(&b, idx, phi_noid);
   /* 2. Multi-use phi */
   nir_def *r2 = nir_ior(&b, idx, phi_multi);
   /* 3. Non-dominating accumulator (another phi in after_blk) */
   nir_def *r3 = nir_ixor(&b, phi_acc, phi_val);
   /* 4. Non-identity for iand (0x7fffffff != ~0) */
   nir_def *r4 = nir_iand(&b, idx, phi_bad_and);
   /* 5. 1-bit boolean ior must be skipped */
   nir_def *r5 = nir_b2i32(&b, nir_ior(&b, c, phi_bool));

   nir_store_shared(&b, r1, nir_imm_int(&b, 0));
   nir_store_shared(&b, phi_multi, nir_imm_int(&b, 4));
   nir_store_shared(&b, r2, nir_imm_int(&b, 8));
   nir_store_shared(&b, r3, nir_imm_int(&b, 12));
   nir_store_shared(&b, r4, nir_imm_int(&b, 16));
   nir_store_shared(&b, r5, nir_imm_int(&b, 20));

   nir_validate_shader(b.shader, "before NegativeCasesUntouched");
   EXPECT_FALSE(pan_nir_opt_sink_alu_of_phi(b.shader));
   nir_validate_shader(b.shader, "after NegativeCasesUntouched");
}

TEST_F(PanNirOptSinkAluOfPhi, HandlesInBranchDef)
{
   nir_def *idx = nir_load_local_invocation_index(&b);
   nir_def *c = nir_ine_imm(&b, idx, 0);
   nir_def *zero = nir_imm_int(&b, 0);

   nir_if *nif = nir_push_if(&b, c);
   nir_def *in_then = nir_imul_imm(&b, idx, 3);
   nir_block *then_blk = nir_if_last_then_block(nif);
   nir_push_else(&b, nif);
   nir_block *else_blk = nir_if_last_else_block(nif);
   nir_pop_if(&b, nif);

   nir_def *phi = nir_if_phi(&b, in_then, zero);
   nir_def *res = nir_iadd(&b, idx, phi);
   nir_store_shared(&b, res, nir_imm_int(&b, 0));

   nir_block *after_blk = nir_cursor_current_block(b.cursor);

   ASSERT_TRUE(pan_nir_opt_sink_alu_of_phi(b.shader));
   nir_validate_shader(b.shader, "after HandlesInBranchDef");

   EXPECT_EQ(count_alu_in_block(after_blk, nir_op_iadd), 0u);
   EXPECT_EQ(count_alu_in_block(then_blk, nir_op_iadd), 1u);
   EXPECT_EQ(count_alu_in_block(else_blk, nir_op_iadd), 0u);

}

TEST_F(PanNirOptSinkAluOfPhi, SmallBitSizesAndChainedMergeAlus)
{
   nir_def *idx = nir_load_local_invocation_index(&b);
   nir_def *c = nir_ine_imm(&b, idx, 0);
   nir_def *acc8 = nir_u2u8(&b, idx);
   nir_def *acc16 = nir_u2u16(&b, idx);
   nir_def *v8 = nir_imm_intN_t(&b, 0x55, 8);
   nir_def *id8 = nir_imm_intN_t(&b, 0xff, 8);
   nir_def *v16 = nir_imm_intN_t(&b, 0x1234, 16);
   nir_def *id16 = nir_imm_intN_t(&b, 0xffff, 16);
   nir_def *zero = nir_imm_int(&b, 0);
   nir_def *one = nir_imm_int(&b, 1);
   nir_def *two = nir_imm_int(&b, 2);

   nir_if *nif = nir_push_if(&b, c);
   nir_block *then_blk = nir_if_last_then_block(nif);
   nir_push_else(&b, nif);
   nir_block *else_blk = nir_if_last_else_block(nif);
   nir_pop_if(&b, nif);

   nir_def *p8 = nir_if_phi(&b, v8, id8);
   nir_def *p16 = nir_if_phi(&b, id16, v16);
   nir_def *pc1 = nir_if_phi(&b, one, zero);
   nir_def *pc2 = nir_if_phi(&b, two, zero);

   nir_def *r8 = nir_iand(&b, acc8, p8);
   nir_def *r16 = nir_iand(&b, acc16, p16);
   /* Chained: r_c1 sinks, r_c2 uses r_c1 (now pc1 in after_blk) so stays put */
   nir_def *r_c1 = nir_ixor(&b, idx, pc1);
   nir_def *r_c2 = nir_ixor(&b, r_c1, pc2);

   nir_store_shared(&b, nir_u2u32(&b, r8), nir_imm_int(&b, 0));
   nir_store_shared(&b, nir_u2u32(&b, r16), nir_imm_int(&b, 4));
   nir_store_shared(&b, r_c2, nir_imm_int(&b, 8));

   nir_block *after_blk = nir_cursor_current_block(b.cursor);

   ASSERT_TRUE(pan_nir_opt_sink_alu_of_phi(b.shader));
   nir_validate_shader(b.shader, "after SmallBitSizesAndChainedMergeAlus");

   EXPECT_EQ(count_alu_in_block(after_blk, nir_op_iand), 0u);
   EXPECT_EQ(count_alu_in_block(then_blk, nir_op_iand), 1u);
   EXPECT_EQ(count_alu_in_block(else_blk, nir_op_iand), 1u);
   EXPECT_EQ(count_alu_in_block(then_blk, nir_op_ixor), 1u);
   EXPECT_EQ(count_alu_in_block(after_blk, nir_op_ixor), 1u);
   EXPECT_FALSE(pan_nir_opt_sink_alu_of_phi(b.shader));
}
