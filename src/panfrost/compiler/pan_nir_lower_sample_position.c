/*
 * Copyright (C) 2021 Collabora, Ltd.
 * SPDX-License-Identifier: MIT
 */

#include "compiler/nir/nir_builder.h"
#include "pan_nir.h"

/* Sample positions are supplied in a packed 8:8 fixed-point vec2 format in GPU
 * memory indexed by the sample. We lower in NIR to take advantage of possible
 * ALU optimizations at the end. This is convenient for Bifrost, since the
 * sample positions are passed in this format and it saves the driver from any
 * system value handling. For Midgard, it's a bit suboptimal (fp16 positions
 * could be supplied directly), but this lets us unify the implementation, and
 * it's a pretty trivial difference */

static bool
pan_lower_sample_pos_impl(struct nir_builder *b, nir_intrinsic_instr *intr,
                          void *data)
{
   unsigned arch = *(unsigned *)data;
   if (intr->intrinsic != nir_intrinsic_load_sample_pos &&
       intr->intrinsic != nir_intrinsic_load_sample_pos_or_center)
      return false;

   b->cursor = nir_before_instr(&intr->instr);

   if (!b->shader->info.fs.uses_sample_shading) {
      assert(intr->intrinsic == nir_intrinsic_load_sample_pos_or_center);

      if (arch >= 11) {
         /* Under VRS, the fragment center is (W / 2, H / 2) where W = 1 <<
          * ((rate >> 2) & 3) and H = 1 << (rate & 3). In IEEE-754 float32,
          * 0.5 * 2^k == 0x3f000000 + (k << 23) for k in {0, 1, 2}. */
         nir_def *rate = nir_load_frag_shading_rate(b);
         nir_def *w_log2 = nir_iand_imm(b, nir_ushr_imm(b, rate, 2), 3);
         nir_def *h_log2 = nir_iand_imm(b, rate, 3);
         nir_def *cx = nir_iadd_imm(b, nir_ishl_imm(b, w_log2, 23), 0x3f000000);
         nir_def *cy = nir_iadd_imm(b, nir_ishl_imm(b, h_log2, 23), 0x3f000000);
         nir_def *center = nir_vec2(b, cx, cy);
         if (intr->def.bit_size != 32)
            center = nir_f2fN(b, center, intr->def.bit_size);
         nir_def_replace(&intr->def, center);
         return true;
      }

      nir_def_replace(&intr->def, nir_imm_vec2(b, 0.5, 0.5));

      return true;
   }

   /* Elements are 4 bytes */
   nir_def *addr =
      nir_iadd(b, nir_load_sample_positions_pan(b),
               nir_u2u64(b, nir_imul_imm(b, nir_load_sample_id(b), 4)));

   /* Decode 8:8 fixed-point */
   nir_def *raw = nir_load_global(b, 2, 16, addr);
   nir_def *decoded = nir_fmul_imm(b, nir_i2f16(b, raw), 1.0 / 256.0);

   /* Make NIR validator happy */
   if (decoded->bit_size != intr->def.bit_size)
      decoded = nir_f2fN(b, decoded, intr->def.bit_size);

   nir_def_rewrite_uses(&intr->def, decoded);
   return true;
}

bool
pan_nir_lower_sample_pos(nir_shader *shader, unsigned arch)
{
   if (shader->info.stage != MESA_SHADER_FRAGMENT)
      return false;

   return nir_shader_intrinsics_pass(
      shader, pan_lower_sample_pos_impl,
      nir_metadata_control_flow, &arch);
}
