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

### 1.1 Short-Cycle High-ROI Plan (2026-12-08 Cross-Driver Audit)

Based on a source-level audit of Qualcomm **Turnip** (`freedreno/vulkan`), Apple **Honeykrisp** (`asahi/vulkan`), Broadcom **V3DV** (`broadcom/vulkan`), **PowerVR** (`imagination/vulkan`), and **NVK/NAK** for techniques applicable to Mali-G925 (pure TBDR + CSF 3-subqueue + KRAID):

| Priority | Item | Status | Reference Driver | Result / Code-Verified Notes | Effort |
|---:|---|---|---|---|---|
| **P1** | **Disk shader cache & GPL warm-start measurement** | **Done** | Turnip / Honeykrisp | Verified **100%** warm hit on native PanVK (`vkmark` 28/28) and **100%** PanVK warm hit under Zink GL 4.6 + GPL (`gpu_shader5` 98/98, -26.2%; `geometry_shader` 556/556, -43.7%). | Done |
| **P1** | **Backport `!47040` (`simplify push sets`) + descriptor dirty-state dedup** | **Done** | Qualcomm Turnip (draw-state groups) | Backported `bd1ca50`+`d584545` (net -200 LOC across 14 files, direct GPU push-set writes with zero CPU staging copy), and wired `CmdSetDescriptorBufferOffsets2EXT`, embedded samplers, and FAU Push-UBO into per-set `CSF_DESC_DIRTY` (CTS 194/194 PASS). | Done |
| **P1** | **AFBC preservation & hit-rate audit (`EXT_host_image_copy`) + AFRC eval** | **Done** | Qualcomm Turnip (UBWC preservation) | Hardware probe caught `panvk_physical_device_can_use_afbc()` testing single-plane `Z32_FLOAT_S8X24` for planar `VK_FORMAT_D32_SFLOAT_S8_UINT`, falsely reporting `optimalDeviceAccess=TRUE` and causing Zink to keep `HOST_TRANSFER_BIT` and silently drop AFBC on all `D32S8` depth-stencil FBOs. Fixed in [panvk_physical_device.c](../../src/panfrost/vulkan/panvk_physical_device.c) and allowed fast host copy on `STORAGE_BIT`/VRS images (CTS 456/456 PASS). AFRC is lossy fixed-rate and opt-in only. | Done |
| **P2** | **Relax `LD_TILE` HSR/Early-ZS restriction & verify clear-only RP tiler skip** | **Done** | V3DV / Honeykrisp (pure TBDR) | Verified 0-draw clear-only render passes already incur zero tiler work in CSF; added exact `ld_tile_quad_op` analysis in Bifrost and KRAID so `LD_TILE` shaders without `CLPER`/derivatives/implicit-LOD textures keep `hsr_can_be_culled` enabled (KRAID+Bifrost `local_read` + `input_output` 144/144 PASS). | Done |
| **P1** | **Fix Zink `general_layout` over-synchronization & read-only `src` write barrier** | **Done** | RADV (`general_depth_layout`) + `glmark2` profiling | Guarded `TRANSFER_WRITE` on `src` with `src == dst` in [zink_blit.c](../../src/gallium/drivers/zink/zink_blit.c) and [zink_context.c](../../src/gallium/drivers/zink/zink_context.c), and switched PanVK to `general_depth_layout=true` / `general_layout=false` for deferred per-image barriers; `glmark2` `terrain` **+20.0%**, `refract` **+13.7%**, `shadow` **+4.0%**, `build:vbo` **+3.8%**, `texture` **+3.4%** (Zink GL 4.6 CTS 183/183 PASS). | Done |
| **P1** | **Inline `panvk_instr` `u_trace` fast-path escape** | **Done** | Steady-state `perf` hotspot audit | Added inline `u_trace_enabled()` fast-path wrappers in [panvk_instr.h](../../src/panfrost/vulkan/csf/panvk_instr.h) for `begin_work`/`end_work`/`end_work_async`, cutting `panvk_instr` CPU share on `glmark2 ideas` from **4.21% → 0.00%**. | Done |
| **P1** | **Tune `panvk-kbase-powerd` steady-frame low-freq / DCS / DDR policy** | **Done** | Android MTK FPSGO+GED (CODM 146 FPS telemetry) | Modeled on live CODM telemetry (146.4 FPS steady at 169/338 MHz, 83% GPU load): raised steady frame-paced `u_target` to **84%** (saturation threshold 94%), kept DCS 6-core active at floor OPP up to ~86% steady load, and released DVFSRC DDR floor (`0`) during low-freq low-stall steady frames while preserving 100% uncapped/max throughput. | Done |
| **P2** | **CSF 3-subqueue overlap & CPU-GPU sync bubble audit** | **Done** | Turnip (concurrent binning / non-blocking queues) | Shipped idle-subqueue & RO L1 barrier pruning (`f35e96d`), 2-queue pure-graphics submits & LSC-skip (`1fe5c78`), lock-free `timeline_wait` poll (`0d4a543`), `COMPUTE` `CLEAR_BIT` fix, pure buffer `TRANSFER_WRITE` false `FRAG→VT` stall removal, single-pass kbase submit encoding / cross-queue `last_frag` signal fusion / idle-wait & noop `IMM_FLUSH` skip, and ZSD/DCD caching (`-21`). | Done |
| **P2** | **KRAID compiler follow-ups: `VAR_TEX` + FAU pairing + SFU→CVT + fusion** | **Done** | NVK/NAK + Turnip `tex_prefetch` | Shipped KRAID default on CSF (`0d4a543`), `VAR_TEX_BUF_SINGLE`/`GATHER` + pre-DCE + `Centroid`/`Sample` (`a740d03`/`77c051c`/`50bf5d1`/`-21`), conflict-aware & 64-bit pair-packed FAU const promotion on v13, `v2i16`/`v4i8` bitwise SFU→CVT + `ShiftLop`/`ISUB` `_IMM` lowering, multi-use `CMP→CSEL` fusion + `f16` mod-prop fix + 1-instr `MKVEC.v2i8` (`-21`, -112 Valhall instrs / -2.6% CVT across 183 shaders). `opt_cse` and `TEX_DUAL` were benchmarked and dropped. | Done |
| **P3** | **Inline blend shaders into FS** | Deferred (low ROI) | Honeykrisp + PanVK upstream WIP | Audit confirmed Mali v13 HW fixed-function blend already covers ~90–95% of draws (UNORM/sRGB/FP16 standard blends); software blend shaders only trigger on exotic HDR/FP32/dual-src modes and clash with GPL/EDS3 dynamic blend (~500–700 LOC). Deferred. | Deferred |
| **P3** | **Async Compute Clear/Copy & consecutive same-FBO Dynamic Rendering merge** | **Done** | Turnip `tu_clear_blit` + Honeykrisp `merge_control_streams` | Shipped Compute-path non-AFBC copies, inline CSF small buffer copy/fill/update, deferred clear-only RPs (incl. combined Color+DS), same-FBO dynamic rendering merge (`0d4a543`/`a740d03`/`77c051c`), and preserving `deferred_rp` across Compute transfers & pure-Compute barriers (`-21`). | Done |
| **P3** | **Native Gallium Panfrost lightweight extensions (optional)** | Todo | Upstream Panfrost | Optionally port ~100-LOC extensions (`GL_EXT_YUV_target`, `ARB_draw_buffers_blend`, `ARB_sample_shading`); skip 1,500–2,500 LOC compute GS/Tess. | Short (per-ext) |

> **Rejected / Not Applicable**: (1) Turnip `GMEM ↔ Sysmem` autotuner (Mali-G925 is pure hardware TBDR with no Sysmem immediate-mode pipeline; Mali equivalents Tile CRC & preload-skip are already implemented); (2) Turnip VPC cache groups (Adreno-only hardware); (3) adding pre-26.0 shader cache or fixing CPU-fallback indirect draw in Zink (already present on Mesa 26.3+ with hardware `multiDrawIndirect` and `VK_KHR_draw_indirect_count`); (4) Freedreno HW GS/Tess (fixed silicon stages, no compute-emulation code to port).

---

## 2. Diff vs Upstream Mesa

- **Fork base**: Upstream Mesa `e54b94fd` (2026-10-14, `26.3.0-devel`).
- **Backported from upstream (`e54b94fd..be9c2e25`, 58 commits)**: `pan_compute_max_threads_per_core`, CSE before `load_store_vectorize`, `fpow` expansion, `bi_helper_invocations` OOB fix, wide FP16 cooperative matrix, KRAID Rust compiler (integrated in CI and actively tuned in `2b229dd`/`050ab38`), `VK_EXT_descriptor_buffer`, 2 GiB `maxUniformBufferRange`, CSF Tiler OOM FBD protection, AFBC 10-bit YUV 128B alignment, packed YUV422, Zink `GL_KHR_shader_subgroup`, and WSI/EGL leak fixes.
- **Fork-only additions**:
  1. `mali_kbase` CSF backend, 12-bucket BO cache, MTK SLC (`group 6`), and `panvk-kbase-powerd`.
  2. Default-on GS / TES / 4-stream XFB / `multiViewport` / `shaderCullDistance` / `fillModeNonSolid` / compute BC1–BC7 decode / BVH4+HPLOC+Refit compute RT.
  3. DRM-less Wayland/X11 EGL `kopper` zero-copy, scoped X11 `IMMEDIATE`, and Zink Sector A/B optimizations.
