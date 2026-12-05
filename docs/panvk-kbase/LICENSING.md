[English](README.md) | [简体中文](README.zh-CN.md) | [分支拓扑](BRANCHES.md) | [架构与参数](ARCHITECTURE.md) | [开发与CI](DEVELOPMENT.md) | [状态与数据](STATUS.md) | [路线图](ROADMAP.md) | [许可证](LICENSING.md)

# Licensing

Mesa is distributed under the MIT license. This fork keeps the MIT terms
for its new code and preserves the copyright and license notices of the
Mesa files it modifies. The full MIT text is in `licenses/MIT`.

## File headers

New source files use this form:

```c
/*
 * Copyright © 2026 Alhkxsj
 * SPDX-License-Identifier: MIT
 */
```

The SPDX line is the machine-readable license. Keep it in the first
comment block where the file format allows. Mesa files that already have
a copyright or SPDX header keep their original text; do not replace it
with the fork header.

## File groups

| Files | Header |
| --- | --- |
| `src/panfrost/lib/kmod/kbase_*.c` and `.h` | MIT. Files that already carried a Collabora copyright keep it. |
| `src/panfrost/vulkan/panvk_kbase_*.c` and `.h` | MIT. New files carry the fork copyright; derived files keep their existing notices. |
| `src/panfrost/vulkan/tests/panvk_kbase_*` | MIT, fork copyright unless a prior header exists. |
| `src/panfrost/vulkan/csf/panvk_kbase_*` | MIT, fork copyright unless a prior header exists. |
| `src/vulkan/wsi/*` | Mesa's MIT code with the original Intel and contributor notices. |
| `build.sh` | MIT, with an SPDX line after the shebang. |
| `docs/panvk-kbase/*` | MIT. Documentation does not carry a per-file SPDX header. |

Some kbase files were imported with a `Copyright © 2026 Collabora, Ltd.`
notice. Those notices are accurate for the code they cover and are not
removed. If a file is later derived from another Mesa source, copy that
source's copyright and SPDX header as well.

## Upstream Mesa

This fork is not upstream Mesa. Do not rewrite Mesa headers, and do not
send these changes to Mesa's GitLab without following its contribution
and AI policies. The upstream license statement is in `docs/license.rst`
and the per-file SPDX identifiers.

## Third-party components

The build downloads glib, pixman, libffi, pcre2, liburing, libepoxy,
libucontext and virglrenderer into `build/`. They are not vendored in
this repository and keep their own licenses. A redistributed `.deb` or
APK includes their shared libraries, so check the license files under
`build/src/` before shipping.

## 中文摘要

这个 fork 的新代码使用 MIT。来自 Mesa 的文件保留原版权和 SPDX 头；
已有 Collabora 版权的 kbase 文件保留该声明。新增文件统一写
`Copyright © 2026 Alhkxsj` 和 `SPDX-License-Identifier: MIT`。第三方
依赖不随仓库分发，发布安装包前需要单独核对它们的许可证。
