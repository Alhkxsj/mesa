[English](ROADMAP.md) | [简体中文](ROADMAP.zh-CN.md) | [Index](README.md) | [Branches](BRANCHES.md) | [Architecture](ARCHITECTURE.md) | [Development](DEVELOPMENT.md) | [Status](STATUS.md) | [Changelog](CHANGELOG.md) | [Roadmap](ROADMAP.md) | [Licensing](LICENSING.md)

# Roadmap & Upstream Mesa Diff

Tracks current work items and major differences from upstream Mesa.

---

## 1. Work Items

| # | Item | Status | Done | Remaining |
|---:|---|---|---|---|
| 1 | **Anland Wayland zero-copy** | Working; desktop compositor paused | Driver `VK_KHR_wayland_surface`, DRM format modifiers, DRM-less `kopper`, KCPU `sync_file`; `Alhkxsj/anland@feat/mtk-mali-kbase` (`f18ba72`) verified at 122.1 FPS | Submit PR to upstream Anland; test KWin resize/rotation when resuming compositor work |
| 2 | **PanVK / CSF / Zink / KRAID performance** | Ongoing | 58 upstream perf patches, MTK SLC (incl. tiler heap), 12-bucket BO cache, 52-OPP `panvk-kbase-powerd`, per-subqueue CSF barriers + timeline fusion, VS/FS/CS FAU Push-UBO (16 KiB + 64B burst), DVS + HSR + lazy FS + `U_INTERLEAVED` compressed blocks, Draw/Dispatch hot path + WLS reuse (`6a49367`), KRAID Valhall NIR + global CFG scoreboard + 32-reg remat (`2b229dd`), Zink Sector A/B (`068d491` + `97e027a`) | Profile specific heavy workloads (Godot, DXVK/Wine, emulators, Vulkan inference) as needed |
| 3 | **GPU Compute BC1–BC7 & heavy app compat** | BC1–BC7 done | Dual-plane GPU compute BC1–BC7 decode (`20261203-4`, CTS 898/898 PASS), Zink S3TC/RGTC/BPTC | Broader DXVK / Box64+Wine / emulator testing |
| 4 | **Remaining raster features (`smoothLines`, `stippled*Lines`)** | Skipped (HW missing) | `fillModeNonSolid`, `rectangularLines`, `bresenhamLines`, clip/cull distance, `multiViewport`, GS/TES | `v13.xml` confirms Mali-G925 has no stipple or smooth-line hardware |
| 5 | **Fixed GPU VA (`captureReplay` / `EXT_map_memory_placed`)** | Skipped (kernel missing) | — | MTK `mali_kbase` 1.30 `MEM_ALLOC_EX` rejects `BASE_MEM_FIXED` / `BASE_MEM_FIXABLE` |
| 6 | **Sparse Binding / Residency** | Skipped (kernel missing) | — | MTK `mali_kbase` 1.30 `MEM_ALIAS` rejects 0-handle holes |
| 7 | **Batch 1** (Multiview GS/TES, PatchList Restart, EDS3 Neg1to1, DeviceClock, PresentTiming) | Done (`20261205-3`) | All 6 features 0 Fail on `-O0`/`-O3`/KRAID CTS | — |
| 8 | **Batch 2** (ASTC 3D, HW VRS, `robustImageAccess2`, 4-stream GS/XFB) | Done (`20261205-4`) | All 5 features 0 Fail on `-O0`/`-O3`/KRAID CTS | — |
| 9 | **Batch 3** (Compute RT: `AS` + `ray_query` + `position_fetch` + BVH4/HPLOC/Refit) | Done (`20261205-5`, `050ab38` v2) | Initial LBVH + `ray_query`; `050ab38` upgraded to 4-wide AoS BVH4 + HPLOC + 64-bit Morton + cull flags + bottom-up BLAS Refit (`panvk-bvh-v2`, RT CTS 882/882 PASS) | Evaluate `VK_KHR_ray_tracing_pipeline` if needed; HW RTU blocked on Arm publishing ISA |
| 10 | **Cross-SoC & branch sync** | Todo | `main` runtime-compatible with G720 + r44; `panfrost-9300` active for native GL 4.6 | Run Batch 1–3 / BVH4 RT validation on Dimensity 9300+ (G720); rebase `termux` (`6ef838e`) onto `main` |

---

## 2. Diff vs Upstream Mesa

- **Fork base**: Upstream Mesa `e54b94fd` (2026-10-14, `26.3.0-devel`).
- **Backported from upstream (`e54b94fd..be9c2e25`, 58 commits)**: `pan_compute_max_threads_per_core`, CSE before `load_store_vectorize`, `fpow` expansion, `bi_helper_invocations` OOB fix, wide FP16 cooperative matrix, KRAID Rust compiler (integrated in CI and actively tuned in `2b229dd`/`050ab38`), `VK_EXT_descriptor_buffer`, 2 GiB `maxUniformBufferRange`, CSF Tiler OOM FBD protection, AFBC 10-bit YUV 128B alignment, packed YUV422, Zink `GL_KHR_shader_subgroup`, and WSI/EGL leak fixes.
- **Fork-only additions**:
  1. `mali_kbase` CSF backend, 12-bucket BO cache, MTK SLC (`group 6`), and `panvk-kbase-powerd`.
  2. Default-on GS / TES / 4-stream XFB / `multiViewport` / `shaderCullDistance` / `fillModeNonSolid` / compute BC1–BC7 decode / BVH4+HPLOC+Refit compute RT.
  3. DRM-less Wayland/X11 EGL `kopper` zero-copy, scoped X11 `IMMEDIATE`, and Zink Sector A/B optimizations.
