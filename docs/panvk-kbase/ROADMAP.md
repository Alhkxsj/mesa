[English](ROADMAP.md) | [简体中文](ROADMAP.zh-CN.md) | [Index](README.md) | [Branches](BRANCHES.md) | [Architecture](ARCHITECTURE.md) | [Development](DEVELOPMENT.md) | [Status](STATUS.md) | [Changelog](CHANGELOG.md) | [Roadmap](ROADMAP.md) | [Licensing](LICENSING.md)

# Roadmap & Upstream Mesa Diff

Tracks current work items and major differences from upstream Mesa.

---

## 1. Work Items

| # | Item | Status | Done | Remaining |
|---:|---|---|---|---|
| 1 | **Anland Wayland zero-copy** | Working; desktop compositor paused | Driver `VK_KHR_wayland_surface`, DRM format modifiers, DRM-less `kopper`, KCPU `sync_file`; `Alhkxsj/anland@feat/mtk-mali-kbase` (`f18ba72`) verified at 122.1 FPS | Submit PR to upstream Anland; test KWin resize/rotation when resuming compositor work |
| 2 | **PanVK / CSF / Zink / KRAID performance** | Ongoing | 58 upstream perf patches + Dec 2026 backport (`20e4585`: v12+ `ST_CHECKED`, `nir_opt_offsets`, `opt_fuse`, `MKVEC.v2i16`, `has_uclz`, loop spill opts, `wild-life-mediump`, `pan_nir_lower_subgroups`, `DEFERRED_SYNC` timestamp barrier), MTK SLC (incl. tiler heap), 12-bucket BO cache, 52-OPP `panvk-kbase-powerd`, per-subqueue CSF barriers + timeline fusion, VS/FS/CS FAU Push-UBO (16 KiB + 64B burst), DVS + HSR + lazy FS + `U_INTERLEAVED` compressed blocks, Draw/Dispatch hot path + WLS reuse (`6a49367`), KRAID Valhall NIR + global CFG scoreboard + 32-reg remat (`2b229dd`), Zink Sector A/B (`068d491` + `97e027a`) | See §1.1 Short-Cycle High-ROI Plan below |
| 3 | **GPU Compute BC1–BC7 & heavy app compat** | BC1–BC7 done | Dual-plane GPU compute BC1–BC7 decode (`20261203-4`, CTS 898/898 PASS), Zink S3TC/RGTC/BPTC | Broader DXVK / Box64+Wine / emulator testing |
| 4 | **Remaining raster features (`smoothLines`, `stippled*Lines`)** | Skipped (HW missing) | `fillModeNonSolid`, `rectangularLines`, `bresenhamLines`, clip/cull distance, `multiViewport`, GS/TES | `v13.xml` confirms Mali-G925 has no stipple or smooth-line hardware |
| 5 | **Fixed GPU VA (`captureReplay` / `EXT_map_memory_placed`)** | Skipped (kernel missing) | — | MTK `mali_kbase` 1.30 `MEM_ALLOC_EX` rejects `BASE_MEM_FIXED` / `BASE_MEM_FIXABLE` |
| 6 | **Sparse Binding / Residency** | Skipped (kernel missing) | — | MTK `mali_kbase` 1.30 `MEM_ALIAS` rejects 0-handle holes |
| 7 | **Batch 1** (Multiview GS/TES, PatchList Restart, EDS3 Neg1to1, DeviceClock, PresentTiming) | Done (`20261205-3`) | All 6 features 0 Fail on `-O0`/`-O3`/KRAID CTS | — |
| 8 | **Batch 2** (ASTC 3D, HW VRS, `robustImageAccess2`, 4-stream GS/XFB) | Done (`20261205-4`) | All 5 features 0 Fail on `-O0`/`-O3`/KRAID CTS | — |
| 9 | **Batch 3** (Compute RT: `AS` + `ray_query` + `position_fetch` + BVH4/HPLOC/Refit) | Done (`20261205-5`, `050ab38` v2) | Initial LBVH + `ray_query`; `050ab38` upgraded to 4-wide AoS BVH4 + HPLOC + 64-bit Morton + cull flags + bottom-up BLAS Refit (`panvk-bvh-v2`, RT CTS 882/882 PASS) | Evaluate `VK_KHR_ray_tracing_pipeline` if needed; HW RTU blocked on Arm publishing ISA |
| 10 | **Cross-SoC & branch sync** | Todo | `main` runtime-compatible with G720 + r44; `panfrost-9300` active for native GL 4.6 | Run Batch 1–3 / BVH4 RT validation on Dimensity 9300+ (G720); rebase `termux` (`6ef838e`) onto `main` |

### 1.1 Short-Cycle High-ROI Plan (2026-12-08 Audit)

| Priority | Item | Rationale (Verified Feasible) | Effort |
|---:|---|---|---|
| **P1** | **AFBC hit-rate audit + AFRC evaluation** | AFBC is on by default in PanVK, but Zink `STORAGE`/`MUTABLE`/`HOST_TRANSFER` usage or WSI swapchains can silently fall back to uncompressed `U_INTERLEAVED`; audit real AFBC hit rate on Zink FBOs/swapchains and evaluate Mali-G925 v13 AFRC ([pan_afrc.h](../../src/panfrost/lib/pan_afrc.h)) for read-only textures. | Short (hours) |
| **P1** | **Backport upstream `!47040` (`panvk: simplify push sets`) + descriptor CPU audit** | Reduce CPU overhead on high-draw-call descriptor updates (Zink / DXVK / games). | Short (1–2h) |
| **P2** | **Disk shader cache & GPL warm-start measurement** | `disk_cache` is already wired on kbase (`panvk_physical_device.c`, hashed per KRAID/Bifrost); measure real cold vs warm hit rates on Zink `glmark2` / Godot / games to verify compile stutter drops to near-zero. | Short (1h) |
| **P2** | **CPU-GPU sync bubble & Zink overhead isolation** | Audit residual `vkDeviceWaitIdle`, Zink `flush_batch(wait=true)`, unnecessary Render Pass splits, and heavy barriers by comparing native Vulkan vs Zink vs native Panfrost frame timelines. | Short (half-day) |
| **P3** | **Native Gallium Panfrost lightweight extensions (optional)** | Skip 1,500–2,500 LOC compute GS/Tess in Gallium Panfrost (desktop GL 4.6 is covered by default Zink); optionally port small ~100-LOC extensions (`GL_EXT_YUV_target`, `ARB_draw_buffers_blend`, `ARB_sample_shading`). | Short (per-ext) |

> **Rejected / Not Applicable**: (1) Turnip `GMEM ↔ Sysmem` autotuner (Mali-G925 is pure hardware TBDR with no Sysmem immediate-mode pipeline; Mali equivalents Tile CRC & preload-skip are already implemented); (2) Turnip VPC cache groups (Adreno-only hardware); (3) adding pre-26.0 shader cache or fixing CPU-fallback indirect draw in Zink (already present on Mesa 26.3+ with hardware `multiDrawIndirect` and `VK_KHR_draw_indirect_count`).

---

## 2. Diff vs Upstream Mesa

- **Fork base**: Upstream Mesa `e54b94fd` (2026-10-14, `26.3.0-devel`).
- **Backported from upstream (`e54b94fd..be9c2e25`, 58 commits)**: `pan_compute_max_threads_per_core`, CSE before `load_store_vectorize`, `fpow` expansion, `bi_helper_invocations` OOB fix, wide FP16 cooperative matrix, KRAID Rust compiler (integrated in CI and actively tuned in `2b229dd`/`050ab38`), `VK_EXT_descriptor_buffer`, 2 GiB `maxUniformBufferRange`, CSF Tiler OOM FBD protection, AFBC 10-bit YUV 128B alignment, packed YUV422, Zink `GL_KHR_shader_subgroup`, and WSI/EGL leak fixes.
- **Fork-only additions**:
  1. `mali_kbase` CSF backend, 12-bucket BO cache, MTK SLC (`group 6`), and `panvk-kbase-powerd`.
  2. Default-on GS / TES / 4-stream XFB / `multiViewport` / `shaderCullDistance` / `fillModeNonSolid` / compute BC1–BC7 decode / BVH4+HPLOC+Refit compute RT.
  3. DRM-less Wayland/X11 EGL `kopper` zero-copy, scoped X11 `IMMEDIATE`, and Zink Sector A/B optimizations.
