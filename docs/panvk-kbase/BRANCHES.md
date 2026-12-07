[English](BRANCHES.md) | [简体中文](BRANCHES.zh-CN.md) | [Index](README.md) | [Branches](BRANCHES.md) | [Architecture](ARCHITECTURE.md) | [Development](DEVELOPMENT.md) | [Status](STATUS.md) | [Changelog](CHANGELOG.md) | [Roadmap](ROADMAP.md) | [Licensing](LICENSING.md)

# Branches & Tags

This repository (`Alhkxsj/mesa`) maintains five branches targeting different driver stacks, C libraries, and SoCs. Check this table before checking out source or submitting patches.

## 1. Active Branches

| Branch | Maintainer | Target Userspace | Target Hardware | Role |
|---|---|---|---|---|
| `main` | [@Alhkxsj](https://github.com/Alhkxsj) | Linux arm64 glibc (Debian 13 chroot / containers) | Primary: Mali-G925 MC12 (Dimensity 9400+, r49p1); runtime-compatible with Mali-G720 MC12 (Dimensity 9300+, r44) | Primary branch (PanVK Vulkan 1.4 + Zink OpenGL 4.6). Includes 195 device extensions, KRAID Rust compiler, BVH4/HPLOC/Refit RT, BC1–BC7 decode, Batch 1–2, 12-bucket BO cache, Zink Sector A/B, and `panvk-kbase-powerd`. |
| `panfrost-g925-gl` | [@Alhkxsj](https://github.com/Alhkxsj) | Linux arm64 glibc (Debian 13 chroot / containers) | Mali-G925 MC12 (Dimensity 9400+, MT6991, r49p1) & Mali-G720 MC12 | **Mali-G925 full-stack integration branch (Native Gallium Panfrost + Zink + PanVK + KRAID)**. Merges `panfrost-9300` onto `main`, cherry-picks `b0560d0` (EDS3 + Zink/TC `storeOp` fix), enforces `force_half_regs` (32-reg cap for 1024-thread CS) in KRAID RA, and adds `./build.sh --profile full` + CI `full-o3` packaging. Native Panfrost is opt-in via `MESA_LOADER_DRIVER_OVERRIDE=panfrost` (`PAN_MESA_DEBUG=gl3` exposes GL 3.3 + GL 4.3–4.6 extensions); Zink stays default. |
| `panfrost-9300` | [@fengyun-shaohua](https://github.com/fengyun-shaohua) | Linux arm64 glibc (Debian / Anland) | Mali-G720 MC12 (Dimensity 9300+, MT6989, r44) | **Native Gallium Panfrost OpenGL 4.6 over `mali_kbase` CSF**. Continuously merges `main` and unlocks native Panfrost GL 4.3–4.6 (`ARB_base_instance`, `ARB_shader_draw_parameters`, SoftFP64 `ARB_gpu_shader_fp64`/`ARB_vertex_attrib_64bit`, `ARB_query_buffer_object`, 1024-thread CS, multi-core `OCCLUSION_PREDICATE` fix, native Panfrost `powerd` telemetry, and tile-writeback LSC clean skip). |
| `dimensity-9300` | [@fengyun-shaohua](https://github.com/fengyun-shaohua) | Linux arm64 glibc (Debian / Anland) | Mali-G720 MC12 (Dimensity 9300+, MT6989, r44 / UAPI 1.21) | Dimensity 9300+ PanVK bring-up branch. General fixes (G720 ID, r44 UAPI & KCPU fence handling, SLC, DVFS, WFE/ISB spin, 64-bit split dedup) are merged into `main`; only a few 9300-specific experimental flags (such as `PANVK_FORCE_BC`) remain here. |
| `termux` | [@Alhkxsj](https://github.com/Alhkxsj) | Android Termux native (Bionic libc, non-chroot) | Mali-G925 MC12 | Based on `20261203-5` (`ccb8bdf`) plus Bionic compatibility patches (`6ef838e`: no glibc dependency, Termux / `adpkg` packaging). Does not yet include KRAID, Batch 1–3, or `powerd`. |

## 2. Tags

| Tag | Commit | Branch | Notes |
|---|---|---|---|
| `debian-13-26.3.0-devel` | `ccb8bdf` | `main` snapshot | `20261203-5` pure C/Bifrost baseline (BC1–BC7, Valhall scheduling, CSF hot-path knobs; before KRAID and Batch 1–3). |
| `termux-26.3.0-devel` | `6ef838e` | `termux` | Buildable Termux Bionic snapshot (`ccb8bdf` + `6ef838e`). |
| `g925-adpkg-26.3.0-devel` | `6ef838e` | `termux` | `adpkg` snapshot for Mali-G925 (same commit as `termux-26.3.0-devel`). |

## 3. Which Branch to Use

- **Debian / Ubuntu arm64 (glibc chroot / container, PanVK Vulkan 1.4 + Zink GL 4.6)**: Use `main` for both Dimensity 9400/9400+ (G925) and Dimensity 9300/9300+ (G720).
- **Dimensity 9400/9400+ (G925) full stack with opt-in Native Gallium Panfrost + Zink + PanVK + KRAID**: Use `panfrost-g925-gl` (`./build.sh --profile full`).
- **Dimensity 9300/9300+ native Gallium Panfrost OpenGL 4.6 (without Zink)**: Use `panfrost-9300`.
- **Legacy 9300-only flags (e.g., `PANVK_FORCE_BC`)**: Check `dimensity-9300`.
- **Android Termux native (Bionic, non-chroot)**: Use `termux` (or rebase `6ef838e` onto `main` HEAD on a separate branch).

## 4. Sync Policy

1. **Upstream Mesa base**: Forked from upstream Mesa `e54b94fd` (2026-10-14, `26.3.0-devel`), with 58 selected performance/correctness commits through `be9c2e25` (2026-12-02) plus KRAID backported to `main` (see [ROADMAP.md](ROADMAP.md)).
2. **`dimensity-9300` → `main`**: General Valhall and MTK kbase improvements are merged into `main`. Runtime `prod_id` (`PAN_PROD_ID(12, 8, 0)` / `PAN_PROD_ID(13, 8, 0)`) and kbase UAPI version (`>= 1.18`) handle both generations without maintaining parallel core trees.
3. **Companion repos**:
   - On-device validation suite: [Alhkxsj/panvk-kbase-validation](https://github.com/Alhkxsj/panvk-kbase-validation)
   - Wayland zero-copy display bridge: [Alhkxsj/anland (`feat/mtk-mali-kbase`)](https://github.com/Alhkxsj/anland)
