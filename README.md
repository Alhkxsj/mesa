# Mesa — PanVK & Panfrost `mali_kbase` CSF Fork

[中文说明](docs/panvk-kbase/README.zh-CN.md) | [Docs Index](docs/panvk-kbase/README.md) | [Branches](docs/panvk-kbase/BRANCHES.md) | [Architecture](docs/panvk-kbase/ARCHITECTURE.md) | [Development](docs/panvk-kbase/DEVELOPMENT.md) | [Status](docs/panvk-kbase/STATUS.md) | [Changelog](docs/panvk-kbase/CHANGELOG.md) | [Roadmap](docs/panvk-kbase/ROADMAP.md) | [Licensing](docs/panvk-kbase/LICENSING.md)

A Mesa `26.3.0-devel` fork that talks directly to Arm's `mali_kbase` CSF kernel driver (`/dev/mali0`) from Linux arm64 userspace (Android chroot / container), without DRM/`panthor`. It runs Vulkan 1.4 via PanVK, OpenGL 4.6 / GLES 3.2 via Zink, and opt-in native Gallium Panfrost OpenGL/GLES (`MESA_LOADER_DRIVER_OVERRIDE=panfrost`) directly on `main`.

Independent fork — not affiliated with Mesa, Arm, MediaTek, or Khronos. Reports `conformanceVersion = 0.0.0.0` (not Khronos-conformant). Do not file issues from this fork on upstream Mesa GitLab.

## What Works

Developed and tested on **Mali-G925-Immortalis MC12** (Dimensity 9400+ / MT6991, `mali_kbase` r49p1, UAPI `1.30`), with runtime support for **Mali-G720-Immortalis MC12** (Dimensity 9300+ / MT6989, `mali_kbase` r44, UAPI `>= 1.18`):

- **Kernel compatibility**: UAPI `1.12`–`1.38`; group creation probes the 120/112/40/32-byte CSG layouts with 1.18/1.6 and legacy `MEM_ALLOC` fallbacks, plus MTK PBHA `MEM_IMPORT`/`MEM_ALLOC_EX` variants. Pre-v12 GPUs report 96 CS registers; G710 (Pixel 7, UAPI `1.14`) is modeled.
- **Vulkan 1.4** (195 device extensions on `main`) with a 4-tier API version fallback (`1.4` → `1.0`) for debugging.
- **OpenGL 4.6 / GLES 3.2 via Zink** (including `GL_EXT_texture_compression_s3tc`, `rgtc`, `bptc`, `GL_KHR_shader_subgroup`, EDS3/GPL fast-linking, and zero-stall UMA buffer shadowing).
- **Two Valhall shader compilers**: KRAID Rust (enabled by default in `/etc/profile.d/panvk-kbase.sh` via `PAN_USE_KRAID=all`, ~9% faster on `vkmark` and RT; instant fallback via `PAN_USE_KRAID=none`) and Bifrost C, both built in GitHub Actions arm64 CI (`.github/workflows/build-panvk-kraid.yml`).
- **Compute-based Ray Tracing**: `VK_KHR_acceleration_structure`, `VK_KHR_ray_query`, `VK_KHR_ray_tracing_position_fetch`, and `VK_KHR_deferred_host_operations` (4-wide BVH4 + HPLOC + 64-bit Morton + bottom-up BLAS refit on `main` HEAD; all GPU compute, no CPU fallback).
- **Valhall hardware & compute features**: native ASTC 3D (30 formats), native HW VRS (`VK_KHR_fragment_shading_rate`, 7 rates), 5th-gen DVS, v13 HSR prepass, 4-stream GS/XFB, multiview GS/TES, patch-list restart, GPU compute BC1–BC7 decoding, `shaderDeviceClock`, `VK_EXT_present_timing`, and `VK_EXT_descriptor_buffer`.
- **Platform integration**: MediaTek SLC (`group 6`, including tiler heaps), kbase 12-bucket BO cache, WFE / adaptive-ISB wait loop, socket-bound `panvk-kbase-powerd` continuous DVFS/DDR/IPA thermal arbiter, X11 DRI3 (`raw` and `std`), and DRM-less Wayland `kopper`.

## Known Limits & Non-Goals

- **No hardware RTU acceleration**: Arm has not published Valhall/5th-gen RTU ISA encodings or HW BVH formats; all ray tracing runs on compute shaders.
- **No sparse binding / residency**: MediaTek `mali_kbase` 1.30 rejects 0-handle alias holes (`ENOMEM`) and fixed GPU VA allocations (`EINVAL`), so sparse binding and capture/replay address pinning are not exposed.
- **No `smoothLines`, `stippled*Lines`, `shaderFloat64`, or `protectedMemory`**: missing from Valhall hardware or inaccessible from a non-TEE Linux chroot.
- **`vertexPipelineStoresAndAtomics` is opt-in**: Mali-G925 exhibits rare 256-vertex-group retries under `TILER_OOM`; kept off by default (`PANVK_KBASE_EXPERIMENT=vertexPipelineStoresAndAtomics`).

## Hardware & Maintainers

| Target | Maintainer | Branch | GPU / SoC | Kernel | Testing Status |
|---|---|---|---|---|---|
| Primary | [@Alhkxsj](https://github.com/Alhkxsj) | `main`, `termux` | Mali-G925 MC12 (Dimensity 9400+, MT6991) | `mali_kbase` r49p1 (UAPI 1.30) | Full on-device CTS, VVL, RT, Zink, DVFS, WSI |
| Supported | [@fengyun-shaohua](https://github.com/fengyun-shaohua) | `dimensity-9300` (core patches in `main`) | Mali-G720 MC12 (Dimensity 9300+, MT6989) | `mali_kbase` r44 (UAPI 1.21) | Runtime-compatible on `main`; Batch 1–3 / RT not yet verified on G720 |

## Branches

See [docs/panvk-kbase/BRANCHES.md](docs/panvk-kbase/BRANCHES.md) for details:

- **`main`** — Primary Debian/glibc arm64 full-stack branch: PanVK Vulkan 1.4 + Zink OpenGL 4.6 (default) + opt-in native Gallium Panfrost OpenGL/GLES (`MESA_LOADER_DRIVER_OVERRIDE=panfrost`), KRAID Rust compiler, `./build.sh --deb-full`, CI `full-o3` dual-`.deb` packaging, and `panvk-kbase-powerd`. (`panfrost-g925-gl` has been merged into `main` and retired.)
- **`panfrost-9300`** — Native Gallium Panfrost OpenGL over `mali_kbase` CSF for Dimensity 9300+ (Mali-G720), tracking `main` with native Panfrost GL 4.3–4.6 extensions (SoftFP64, query buffer objects, draw parameters) and `powerd` telemetry.
- **`dimensity-9300`** — Dimensity 9300+ (G720, r44) PanVK bring-up branch. General platform fixes are merged into `main`.
- **`termux`** — Native Android Termux (Bionic) branch (`termux-26.3.0-devel`), based on an earlier `main` snapshot (`20261203-5`) with Bionic compatibility patches; does not yet include KRAID or Batch 1–3.

## Quick Start (Debian 13 arm64)

```bash
# Check build dependencies
./build.sh --check-deps

# Build release (-O3) driver + panvk-kbase-powerd
./build.sh

# Build debug (-O0, assertions on) and run host unit tests
./build.sh --profile debug --test

# Build both profiles and package a local .deb
./build.sh --profile both --deb

# Build full stack (PanVK + Gallium Panfrost/Zink + EGL/GLX/GBM + KRAID) and package both .debs
./build.sh --deb-full
```

For KRAID (`-Dpanfrost-rust=true`), see [docs/panvk-kbase/DEVELOPMENT.md](docs/panvk-kbase/DEVELOPMENT.md) or [`.github/workflows/build-panvk-kraid.yml`](.github/workflows/build-panvk-kraid.yml).

Install and pin the `.deb` packages so APT does not replace them with upstream Mesa:

```bash
sudo dpkg -i build/packages/mesa-panvk-kbase_*_arm64.deb build/packages/mesa-panfrost-gl-kbase_*_arm64.deb
sudo apt-mark hold mesa-panvk-kbase mesa-panfrost-gl-kbase
sudo apt-mark hold mesa-panvk-kbase
```

Basic checks:

```bash
vulkaninfo --summary
vkmark --winsys xcb -p mailbox -s 800x600
PAN_USE_KRAID=all vkmark --winsys xcb -p mailbox -s 800x600
MESA_LOADER_DRIVER_OVERRIDE=zink GALLIUM_DRIVER=zink glmark2 -s 800x600
```

## Documentation

| File | Language | Contents |
|---|---|---|
| [docs/panvk-kbase/README.zh-CN.md](docs/panvk-kbase/README.zh-CN.md) | 中文 | Chinese overview and quick start |
| [docs/panvk-kbase/BRANCHES.md](docs/panvk-kbase/BRANCHES.md) | EN / [中文](docs/panvk-kbase/BRANCHES.zh-CN.md) | Branch/tag layout and selection |
| [docs/panvk-kbase/ARCHITECTURE.md](docs/panvk-kbase/ARCHITECTURE.md) | EN / [中文](docs/panvk-kbase/ARCHITECTURE.zh-CN.md) | Backend internals, `powerd`, BVH4 RT, env var reference, HW/kernel limits |
| [docs/panvk-kbase/DEVELOPMENT.md](docs/panvk-kbase/DEVELOPMENT.md) | EN / [中文](docs/panvk-kbase/DEVELOPMENT.zh-CN.md) | Codebase map, local/KRAID/Zink builds, `powerd` ops, CI, testing |
| [docs/panvk-kbase/STATUS.md](docs/panvk-kbase/STATUS.md) | EN / [中文](docs/panvk-kbase/STATUS.zh-CN.md) | Current release, verified numbers, Vulkan capability matrix |
| [docs/panvk-kbase/CHANGELOG.md](docs/panvk-kbase/CHANGELOG.md) | EN / [中文](docs/panvk-kbase/CHANGELOG.zh-CN.md) | Release history and SHA-256 replacement chain |
| [docs/panvk-kbase/ROADMAP.md](docs/panvk-kbase/ROADMAP.md) | EN / [中文](docs/panvk-kbase/ROADMAP.zh-CN.md) | Work items and upstream Mesa diff notes |
| [docs/panvk-kbase/LICENSING.md](docs/panvk-kbase/LICENSING.md) | EN / 中文 | MIT license policy, SPDX headers, third-party dependencies |
| [Alhkxsj/panvk-kbase-validation](https://github.com/Alhkxsj/panvk-kbase-validation) | EN / 中文 | Standalone on-device acceptance, RT probe, DVFS/DDR, and VVL suite |
