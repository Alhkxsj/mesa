/*
 * Copyright © 2026 Alhkxsj
 * SPDX-License-Identifier: MIT
 */

#include <gtest/gtest.h>

#include "nir_builder.h"

extern "C" bool pan_nir_opt_sink_alu_of_phi(nir_shader *nir);

class SinkAluOfPhiTest : public ::testing::Test {
protected:
   SinkAluOfPhiTest()
   {
      glsl_type_singleton_init_or_ref();
      nir_shader_compiler_options options = {};
      b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options,
                                         "sink_alu_of_phi_test");
   }

   ~SinkAluOfPhiTest() override
   {
      ralloc_free(b.shader);
      glsl_type_singleton_decref();
   }

   nir_builder b;
};

static unsigned
count_alu_op(nir_block *block, nir_op op)
{
   unsigned n = 0;
   nir_foreach_instr(instr, block) {
      if (instr->type == nir_instr_type_alu && nir_instr_as_alu(instr)->op == op)
         n++;
   }
   return n;
}

TEST_F(SinkAluOfPhiTest, SinkIorWithZeroElse)
{
   nir_def *cond = nir_i2b(&b, nir_load_input(&b, 1, 32, nir_imm_int(&b, 0)));
   nir_def *acc = nir_load_input(&b, 1, 32, nir_imm_int(&b, 1));
   nir_def *val = nir_load_input(&b, 1, 32, nir_imm_int(&b, 2));

   nir_if *nif = nir_push_if(&b, cond);
   nir_def *then_v = nir_ishl_imm(&b, val, 1);
   nir_push_else(&b, nif);
   nir_def *else_v = nir_imm_int(&b, 0);
   nir_pop_if(&b, nif);

   nir_def *phi = nir_if_phi(&b, then_v, else_v);
   nir_def *res = nir_ior(&b, acc, phi);
   nir_store_output(&b, res, nir_imm_int(&b, 0));

   EXPECT_TRUE(pan_nir_opt_sink_alu_of_phi(b.shader));
   nir_validate_shader(b.shader, "after sink ior");

   nir_block *merge = nir_cf_node_as_block(nir_cf_node_next(&nif->cf_node));
   EXPECT_EQ(count_alu_op(merge, nir_op_ior), 0u);
   EXPECT_EQ(count_alu_op(nir_if_last_then_block(nif), nir_op_ior), 1u);
}

TEST_F(SinkAluOfPhiTest, SinkIandWithAllOnesThen)
{
   nir_def *cond = nir_i2b(&b, nir_load_input(&b, 1, 32, nir_imm_int(&b, 0)));
   nir_def *acc = nir_load_input(&b, 1, 16, nir_imm_int(&b, 1));
   nir_def *val = nir_load_input(&b, 1, 16, nir_imm_int(&b, 2));

   nir_if *nif = nir_push_if(&b, cond);
   nir_def *then_v = nir_imm_intN_t(&b, 0xffff, 16);
   nir_push_else(&b, nif);
   nir_def *else_v = nir_iadd_imm(&b, val, 3);
   nir_pop_if(&b, nif);

   nir_def *phi = nir_if_phi(&b, then_v, else_v);
   nir_def *res = nir_iand(&b, phi, acc);
   nir_store_output(&b, res, nir_imm_int(&b, 0));

   EXPECT_TRUE(pan_nir_opt_sink_alu_of_phi(b.shader));
   nir_validate_shader(b.shader, "after sink iand 16-bit");

   nir_block *merge = nir_cf_node_as_block(nir_cf_node_next(&nif->cf_node));
   EXPECT_EQ(count_alu_op(merge, nir_op_iand), 0u);
   EXPECT_EQ(count_alu_op(nir_if_last_else_block(nif), nir_op_iand), 1u);
}

TEST_F(SinkAluOfPhiTest, SinkUmaxAndUmin)
{
   nir_def *cond = nir_i2b(&b, nir_load_input(&b, 1, 32, nir_imm_int(&b, 0)));
   nir_def *acc = nir_load_input(&b, 1, 32, nir_imm_int(&b, 1));
   nir_def *val = nir_load_input(&b, 1, 32, nir_imm_int(&b, 2));

   nir_if *nif1 = nir_push_if(&b, cond);
   nir_def *t1 = nir_iadd_imm(&b, val, 1);
   nir_push_else(&b, nif1);
   nir_def *e1 = nir_imm_int(&b, 0);
   nir_pop_if(&b, nif1);
   nir_def *r1 = nir_umax(&b, acc, nir_if_phi(&b, t1, e1));

   nir_if *nif2 = nir_push_if(&b, cond);
   nir_def *t2 = nir_imm_int(&b, 0xffffffffu);
   nir_push_else(&b, nif2);
   nir_def *e2 = nir_iadd_imm(&b, val, 2);
   nir_pop_if(&b, nif2);
   nir_def *r2 = nir_umin(&b, r1, nir_if_phi(&b, t2, e2));

   nir_store_output(&b, r2, nir_imm_int(&b, 0));

   EXPECT_TRUE(pan_nir_opt_sink_alu_of_phi(b.shader));
   nir_validate_shader(b.shader, "after sink umax/umin");

   EXPECT_EQ(count_alu_op(nir_if_last_then_block(nif1), nir_op_umax), 1u);
   EXPECT_EQ(count_alu_op(nir_if_last_else_block(nif2), nir_op_umin), 1u);
}

TEST_F(SinkAluOfPhiTest, NestedSinksInSinglePass)
{
   nir_def *c1 = nir_i2b(&b, nir_load_input(&b, 1, 32, nir_imm_int(&b, 0)));
   nir_def *c2 = nir_i2b(&b, nir_load_input(&b, 1, 32, nir_imm_int(&b, 1)));
   nir_def *acc = nir_load_input(&b, 1, 32, nir_imm_int(&b, 2));
   nir_def *val = nir_load_input(&b, 1, 32, nir_imm_int(&b, 3));

   nir_if *outer = nir_push_if(&b, c1);
   nir_if *inner = nir_push_if(&b, c2);
   nir_def *in_then = nir_iadd_imm(&b, val, 5);
   nir_push_else(&b, inner);
   nir_def *in_else = nir_imm_int(&b, 0);
   nir_pop_if(&b, inner);
   nir_def *in_phi = nir_if_phi(&b, in_then, in_else);
   nir_push_else(&b, outer);
   nir_def *out_else = nir_imm_int(&b, 0);
   nir_pop_if(&b, outer);

   nir_def *out_phi = nir_if_phi(&b, in_phi, out_else);
   nir_def *res = nir_iadd(&b, acc, out_phi);
   nir_store_output(&b, res, nir_imm_int(&b, 0));

   EXPECT_TRUE(pan_nir_opt_sink_alu_of_phi(b.shader));
   nir_validate_shader(b.shader, "after nested sink");

   nir_block *outer_merge = nir_cf_node_as_block(nir_cf_node_next(&outer->cf_node));
   nir_block *inner_merge = nir_cf_node_as_block(nir_cf_node_next(&inner->cf_node));
   EXPECT_EQ(count_alu_op(outer_merge, nir_op_iadd), 0u);
   EXPECT_EQ(count_alu_op(inner_merge, nir_op_iadd), 0u);
   EXPECT_EQ(count_alu_op(nir_if_last_then_block(inner), nir_op_iadd), 2u);
}

TEST_F(SinkAluOfPhiTest, RejectsMultiUsePhi)
{
   nir_def *cond = nir_i2b(&b, nir_load_input(&b, 1, 32, nir_imm_int(&b, 0)));
   nir_def *acc = nir_load_input(&b, 1, 32, nir_imm_int(&b, 1));
   nir_def *val = nir_load_input(&b, 1, 32, nir_imm_int(&b, 2));

   nir_if *nif = nir_push_if(&b, cond);
   nir_def *then_v = nir_iadd_imm(&b, val, 1);
   nir_push_else(&b, nif);
   nir_def *else_v = nir_imm_int(&b, 0);
   nir_pop_if(&b, nif);

   nir_def *phi = nir_if_phi(&b, then_v, else_v);
   nir_def *res = nir_ixor(&b, acc, phi);
   nir_store_output(&b, res, nir_imm_int(&b, 0));
   nir_store_output(&b, phi, nir_imm_int(&b, 1));

   EXPECT_FALSE(pan_nir_opt_sink_alu_of_phi(b.shader));
}

TEST_F(SinkAluOfPhiTest, RejectsNonIdentityConstantAndNonCommutative)
{
   nir_def *cond = nir_i2b(&b, nir_load_input(&b, 1, 32, nir_imm_int(&b, 0)));
   nir_def *acc = nir_load_input(&b, 1, 32, nir_imm_int(&b, 1));
   nir_def *val = nir_load_input(&b, 1, 32, nir_imm_int(&b, 2));

   nir_if *nif = nir_push_if(&b, cond);
   nir_def *then_v = nir_iadd_imm(&b, val, 1);
   nir_push_else(&b, nif);
   nir_def *else_v = nir_imm_int(&b, 1);
   nir_pop_if(&b, nif);

   nir_def *phi = nir_if_phi(&b, then_v, else_v);
   nir_def *res = nir_ior(&b, acc, phi);
   nir_store_output(&b, res, nir_imm_int(&b, 0));

   EXPECT_FALSE(pan_nir_opt_sink_alu_of_phi(b.shader));
}
