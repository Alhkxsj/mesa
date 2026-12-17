[English](LICENSING.md) | [简体中文](README.zh-CN.md) | [Index](README.md) | [Branches](BRANCHES.md) | [Architecture](ARCHITECTURE.md) | [Development](DEVELOPMENT.md) | [Status](STATUS.md) | [Changelog](CHANGELOG.md) | [Roadmap](ROADMAP.md) | [Termux](TERMUX.md) | [Licensing](LICENSING.md)

# Licensing

Mesa is distributed under the MIT license. This fork uses MIT for new code and preserves the original copyright and SPDX headers of inherited Mesa files. The full MIT text is in `licenses/MIT`.

## File Headers

New source files use:

```c
/*
 * Copyright © 2026 Alhkxsj
 * SPDX-License-Identifier: MIT
 */
```

Keep the SPDX identifier in the first comment block where the file format allows. Do not replace existing Mesa or Collabora copyright headers on modified or derived files.

## File Groups

| Path | License & Copyright |
|---|---|
| `src/panfrost/lib/kmod/kbase_*.{c,h}` | MIT. Files that already carried a Collabora copyright keep it. |
| `src/panfrost/vulkan/panvk_kbase_*.{c,h}` | MIT. New files carry the fork copyright; derived files keep existing notices. |
| `src/panfrost/vulkan/bvh/panvk_bvh_*.{h,comp}` | MIT. New/derived files carry both original (where applicable) and fork notices. |
| `src/panfrost/vulkan/csf/panvk_kbase_*` | MIT, fork copyright unless a prior header exists. |
| `src/panfrost/vulkan/tests/panvk_kbase_*` | MIT, fork copyright unless a prior header exists. |
| `src/vulkan/wsi/*` | Mesa MIT code with original Intel and contributor notices. |
| `build.sh` | MIT, with SPDX header after the shebang. |
| `docs/panvk-kbase/*` | MIT. Documentation files do not carry per-file SPDX headers. |

## Upstream Mesa

This fork is not upstream Mesa. Do not rewrite upstream copyright headers, and do not submit changes to Mesa's GitLab without following upstream contribution and AI policies. See `docs/license.rst` for upstream licensing details.

## Third-Party Dependencies

- **Runtime shared libraries (Debian `.deb`)**: `mesa-panvk-kbase` links dynamically against standard Debian arm64 system libraries (`libc6`, `libdrm2`, `libgcc-s1`, `libstdc++6`, `libx11-xcb1`, `libxcb-*`, `libxshmfence1`, `libwayland-client0`, `zlib1g`, `libvulkan1`). Those libraries are not bundled inside the `.deb` and remain under their respective Debian package licenses.
- **Build-time Rust crates (KRAID)**: Building with `-Dpanfrost-rust=true` uses Meson subproject wraps under `subprojects/` (e.g., `rustc-hash`, `paste`, `syn`, `proc-macro2`, `quote`, `unicode-ident`, `bitview` and Mesa's internal crates), which are statically compiled into `libvulkan_panfrost_kbase.so` when KRAID is enabled. Check each crate's license (`MIT` / `Apache-2.0`) in `subprojects/` before redistributing binaries.

## 中文摘要

本 fork 新增代码采用 MIT 协议；继承或派生的 Mesa / Collabora 文件保留原有版权与 SPDX 头。新增源文件统一使用 `Copyright © 2026 Alhkxsj` 与 `SPDX-License-Identifier: MIT`。`.deb` 安装包仅动态链接 Debian 系统库，不随包分发系统依赖；开启 KRAID 编译时会静态链接 `subprojects/` 中的 Rust crate（MIT / Apache-2.0），对外分发二进制前需自行核对相关许可证。
