# Copyright © 2026 Alhkxsj / PanVK contributors
# SPDX-License-Identifier: MIT

panvk_bvh_shaders = [
  ['panvk_bvh_encode_init.comp', 'panvk_bvh_encode_init'],
  ['panvk_bvh_encode_level.comp', 'panvk_bvh_encode_level'],
  ['panvk_bvh_encode_finalize.comp', 'panvk_bvh_encode_finalize'],
  ['panvk_bvh_update.comp', 'panvk_bvh_update'],
  ['panvk_bvh_copy.comp', 'panvk_bvh_copy'],
]

panvk_bvh_include_dir = dir_source_root + '/src/panfrost/vulkan/bvh'
panvk_bvh_includes = files('panvk_bvh_defines.h') + vk_bvh_includes

panvk_bvh_spv = []
foreach s : panvk_bvh_shaders
  command = [
    prog_glslang, '-V',
    '-I' + panvk_bvh_include_dir,
    '-I' + vk_bvh_include_dir,
    '-I' + spirv_include_dir,
    '--target-env', 'spirv1.5',
    '-x', '-o', '@OUTPUT@', '@INPUT@',
  ] + (with_mesa_debug ? ['-g'] : [])
  command += glslang_quiet
  command += vk_glsl_shader_preamble

  panvk_bvh_spv += custom_target(
    s[1] + '.spv.h',
    input : s[0],
    output : s[1] + '.spv.h',
    command : command,
    depend_files : panvk_bvh_includes,
  )
endforeach
