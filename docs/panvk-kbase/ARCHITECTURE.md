[English](ARCHITECTURE.md) | [简体中文](ARCHITECTURE.zh-CN.md) | [Index](README.md) | [Branches](BRANCHES.md) | [Architecture](ARCHITECTURE.md) | [Development](DEVELOPMENT.md) | [Status](STATUS.md) | [Changelog](CHANGELOG.md) | [Roadmap](ROADMAP.md) | [Termux](TERMUX.md) | [Licensing](LICENSING.md)

# Architecture and environment variables

This page describes the PanVK `mali_kbase` CSF backend, its runtime environment variables and the verified hardware and kernel limits.

## 1. Overview

```text
  Vulkan Apps / Zink (OpenGL 4.6 / GLES 3.2) / DXVK / Engines
                             │
               libvulkan_panfrost_kbase.so
    ┌────────────────────────┴────────────────────────┐
    │ PanVK Vulkan 1.4 Frontend + NIR Lowering        │
    │  • BVH4/HPLOC/Refit RT · BC1-7 Decode · VRS     │
    │  • FAU Push-UBO · FS Lazy Variants · TBDR       │
    ├────────────────────────┬────────────────────────┤
    │ Bifrost C              │ KRAID Rust             │
    └───────────┬────────────┴────────────┬───────────┘
                ▼                         ▼
┌─────────────────────────────┐  ┌─────────────────────────────┐
│ pan_kmod kbase CSF Backend  │  │ WSI (X11 DRI3 / Wayland)    │
│  • Dual Queues (CS / GFX)   │  │  • DRI3 raw / std           │
│  • Multi-CmdBuf Batching    │  │  • DRM-less Wayland kopper  │
│  • 14-Bucket LIFO/LRU Cache │  │  • KCPU sync_file fences    │
│  • WFE / Adaptive-ISB Wait  │  └─────────────────────────────┘
│  • MTK SLC (group 6)        │
└──────────────┬──────────────┘
               │ ioctl / mmap
      /dev/mali0 (mali_kbase)      @panvk-kbase-powerd (SOCK_SEQPACKET)
                                     └─ panvk-kbase-powerd + guardian
                                        52-OPP Energy Model / 40Hz / IPA PID
                                        GED GPU + DCS + DVFSRC DDR
```

## 2. Subsystems

### 2.1 `kbase` Kernel Interface, CSF Submission & Caching

- **UAPI & queues** (`src/panfrost/lib/kmod/kbase_{kmod,csf}.c`, `src/panfrost/vulkan/csf/panvk_kbase_compute_queue.inc`):
  - Talks directly to `/dev/mali0` (`mali_kbase` CSF) with UAPI `1.12`–`1.38`, exposing Compute and Graphics queue families. UAPI `1.18`–`1.30` is hardware-verified on G720/G925; `1.12`–`1.17` (Pixel 7, G710) and `1.35`–`1.38` (G1, Pixel 9 G715) are implemented from vendor headers and covered by host-mock tests. UAPI below 1.12 is outside the supported range.
  - CSG creation tries the 120-byte (UAPI 1.36+), 112-byte, 40-byte and 32-byte ioctl layouts, with `ENOTTY` fallbacks cached per context. The 1.6 layout is used only as a final fallback. From UAPI 1.35, the CSG owns the CS_USER pages and each stream addresses a 16-byte slot (`csi_index * 16`) for `CS_INSERT`, `CS_EXTRACT` and `CS_ACTIVE`. GPUs before v12 report 96 CS registers, and executable BOs clear `SAME_VA`, CPU-cached and coherent flags.
  - MediaTek PBHA kernels use a 72-byte `MEM_ALLOC_EX` request. The backend falls back to legacy `MEM_ALLOC` after `ENOTTY` and caches that choice; `MEM_IMPORT` supports 24-byte and 40-byte layouts.
  - Fixes `KBASE_GPUPROP_RAW_THREAD_FEATURES` masking (`& 0x3fffff`, 65,536 regs/core) and upstream `pan_compute_max_threads_per_core()` truncation, restoring 2048 threads/core occupancy on Valhall.
  - Batches up to 32 command buffers per `vkQueueSubmit` into one ring entry / doorbell per active subqueue (`PANVK_KBASE_SUBMIT_BATCH=1`), skips full-chip `L2+LSC` clean at secondary command buffer boundaries, and fuses pure-graphics timeline semaphore signals into the trailing batch to avoid extra doorbells.
  - Per-subqueue cache flush attribution (`collect_subqueue_cache_flushes()`): `HOST_WRITE` flushes only target subqueues and RO L1 `OTHERS=INVALIDATE` filters by destination stages, avoiding waking idle `COMPUTE` subqueues on graphics RTT barriers.
- **Low-overhead waiting**:
  - `kbase_csf_wait()` atomically polls `seqno_map` on `IO_COHERENT` BOs using `CNTVCT_EL0` with adaptive `1× / 4× / 8× ISB` backoff by default (`PANVK_KBASE_WAIT_WFE=0`; opt-in `=1` uses AArch64 `sevl/wfe/ldaxr`, which adds ~20 µs kernel IRQ wakeup latency on ultra-short submits). Timeline semaphore waits in `panvk_kbase_timeline.c` use `sevl/wfe/ldaxr` up to 2 ms by default (`PANVK_KBASE_NO_WFE=1` disables) to avoid the condvar/timer-slack cliff on `glFinish`/`vkWaitSemaphores`.
- **14-bucket BO cache & MediaTek SLC**:
  - `kbase_kmod.c` implements a 14-bucket power-of-2 BO cache (`4 KiB`–`32 MiB`), exact `(vm, size, req_flags)` matching, per-bucket LIFO (warm TLB/SLC) + global LRU (128 MiB default cap / 2 s TTL, `munmap`/`MEM_FREE` outside locks, automatic flush-and-retry on OOM).
  - `kbase_kmod_dev_gpu_mem_group()` detects `/sys/devices/platform/mgm` and `prod_id` to bind GPU-only memory and tiler heaps to MTK SLC `group 6` on Dimensity G720/G925 (falling back to `group 0` on error). Internal control/sync BOs (CSF rings, seqno, timeline, `priv_bo`) use hardware ACE-Lite `IO_COHERENT`.

### 2.2 Power, DVFS & Thermal Arbiter (`panvk-kbase-powerd`)

Implemented in `src/panfrost/vulkan/panvk_kbase_powerd.c`, `panvk_kbase_dvfs.c`, and `panvk_kbase_power_proto.h`:

- **Process isolation & crash recovery**:
  - Vulkan processes do not write GED/DVFSRC sysfs directly. They connect to `/usr/lib/aarch64-linux-gnu/panvk-kbase-powerd` (depends only on `libc.so.6`, auto-spawned on demand) over abstract `SOCK_SEQPACKET` (`@panvk-kbase-powerd`) with `SO_PEERCRED` auth (max 8 conns/PID, 64 clients).
  - If a client crashes or receives `SIGKILL`, the kernel closes the socket and the arbiter immediately drops its vote. A pipe-watched guardian child (`panvk-powerd-g`) restores hardware baseline if the arbiter itself is killed with `SIGKILL`.
- **52-OPP Energy Model & 40 Hz hardware busy telemetry**:
  - Parses `/proc/gpufreqv2/stack_working_opp_table` (52 OPPs on MT6991, `338..1612 MHz`) and `/sys/class/devfreq/mtk-dvfsrc-devfreq/available_frequencies` (10 DDR OPPs, `754..9594 MHz`). Computes normalized dynamic power $P(f) \propto f \cdot V(f)^2$ to find the core-first DCS knee (~`572 MHz`) and the `balanced` 55% efficiency knee (~`1,170 MHz`).
  - Clients sample `IO_COHERENT` CSF `seqno_map` at 4 ms granularity via `kbase_csf_queue_is_busy()` (zero syscalls, parks when idle) and report `gpu_busy_us / gpu_wall_us`. The arbiter runs a 40 Hz (25 ms) proportional loop $f_{\text{next}} = f_{\text{cur}} \cdot (U / U_{\text{target}})$ and scales DDR independently from GPU ratio and stall pressure.
- **ARM IPA thermal PID**:
  - 250 ms PD loop (`74°C` switch-on, `82°C` target, `92°C` critical) stepping 1–3 OPPs smoothly instead of cliff-throttling.
- **Profiles** (`PANVK_KBASE_MTK_PROFILE`): `auto` (default continuous loop), `balanced` (capped at 55% power knee, ~`1,170 MHz`), `max` (locked max OPP / 12-core / max DDR for fixed-clock benchmarking), `off` (disabled).

### 2.3 Shader Pipeline, TBDR & Hot-Path Optimizations

- **FAU Push-UBO (VS / FS / Compute)**: `lower_fau_push_ubos()` promotes static-offset UBO loads up to `16 KiB` into 0-cycle FAU push constants (multi-range split, sorted by `load_count`). `cmd_emit_fau_push_ubos()` uses `r16..r31` 64B cacheline bursts on Mali v12+ with per-set dirty tracking.
- **Draw/Dispatch hot path**: `CmdPushConstants2KHR` `memcmp` early-out, redundant pipeline/descriptor bind skips, fine-grained dirty bits (`PANVK_CSF_DESC_DIRTY`, `PANVK_VB_DIRTY_CMP`, `PANVK_CSF_FS_IDLE_CLEAN`), 64 KiB device-wide command buffer slab cache (`PANVK_CMD_SLAB_CACHE`), and compute WLS reuse when `size <= wls_size`.
- **TBDR & Valhall features**: v13 HSR prepass (`PANVK_DEBUG=no_hsr_prepass`), 5th-gen DVS (`PANVK_KBASE_DVS=1`), lazy FS variants (`PANVK_FS_LAZY_VARIANTS=1`), `LOAD_OP_DONT_CARE/NONE` + `STORE_OP_NONE` DRAM elimination, `U_INTERLEAVED` ASTC/ETC2 (`PANVK_COMPRESSED_U_TILED=1`), CRC transaction elimination on mutable & `<= 8 Bpp` formats, native ASTC 3D (30 formats), native HW VRS (7 rates), 4-stream GS/XFB, multiview GS/TES, patch-list restart, and dual-plane GPU compute BC1–BC7 decode.

### 2.4 Dual Valhall Compilers (Bifrost C & KRAID Rust)

- **Shared NIR**: `nir_opt_peephole_select(limit=8, expensive_alu_ok=false)` and `pan_nir_opt_sink_alu_of_phi()` for `arch >= 9`.
- **Bifrost C**: O(V+E) `bi_find_loop_blocks()`, pressure-safe input message latency hiding, 64-bit split dedup, and small-constant `fpow` expansion. Selected when `PAN_USE_KRAID=0` or when KRAID is not built.
- **KRAID Rust (`PAN_USE_KRAID=all|cs|vs,fs`)**: Valhall NIR opts, global CFG scoreboard (`assign_sb`), 32-reg remat + helper discard, and `spill.rs` `edge_temp_bytes` headroom reservation for spilled `PhiDst` edge staging copies. In KRAID-enabled builds it is the default for CSF Valhall (arch >= 10). The Debian package profile sets `PAN_USE_KRAID=all`; the Termux profile uses the driver default. Set `PAN_USE_KRAID=0` to force Bifrost.

### 2.5 Compute Ray Tracing (`panvk-bvh-v2`)

Implemented in `src/panfrost/vulkan/bvh/`, `panvk_vX_acceleration_structure.c`, `panvk_nir_ray_tracing.{h,c}`, and `panvk_nir_lower_ray_queries.c`:

- **Node layout**: 128B 4-wide AoS BVH4 (`panvk_bvh_box_node`), 64B header (`panvk_bvh_header`), compat UUID `panvk-bvh-v2`. Leaves sit right after the root box (offset 192) and non-root boxes follow leaves so `COMPACT` trims unused box slots cleanly.
- **Build & collapse**: Lock-free HPLOC (`!PREFER_FAST_BUILD && leaf_node_count > 4`, with upstream `hploc_internal.comp` negative-index and WLS `barrier()` fixes) or LBVH; 64-bit Morton keys for `leaf_node_count > 4096` or non-fast TLAS; CSF-driven lock-free ping-pong level-by-level SAH BVH4 collapse (`encode_init`/`level`/`finalize`, zero extra build scratch, using `PANVK_CSF_BARRIER_WAIT` inside dynamic `cs_while`).
- **BLAS Refit**: Lock-free bottom-up `panvk_bvh_update.comp` (`has_update = true`, deterministic leaf slots via `VK_BUILD_FLAG_ALWAYS_ACTIVE`, triangles + AABBs, in-place and out-of-place, NaN-safe inactive handling).
- **Traversal**: Scalar-SIMT-friendly pair-wise 128-bit AoS bounds streaming, 6-CAS stable adjacent-swap sort, 16-entry (64B) short stack + `panvk_rt_find_next_sibling` underflow restart, cull-flag + TLAS `inv_cull_mask` pruning, and single-`rcp_det` early-reject Woop triangle intersection.

### 2.6 WSI & Zink

- **X11 DRI3**: `raw` (Termux:X11) and `std` (Xorg). `x11_use_composited_immediate()` scopes drop-mode + 6-image pool to composited/raw-fd/no-idle-fence proxies; native Xorg keeps spec `ASYNC_MAY_TEAR` + 4-buf `MAILBOX`. Unlocked `DMA_BUF_IOCTL_SYNC` avoids stalling Present event handling.
- **Wayland**: DRM-less EGL `kopper` zero-copy (`zwp_linux_dmabuf_v1` with AFBC/U-interleaved/LINEAR) and KCPU `sync_file` fences (default ON for UAPI `>= 1.30`).
- **Zink**: Lazy `reordered_cmdbuf` (`zink_can_reorder()`), Sector A UMA zero-stall `shadow_readonly_busy_buffer()` + `HOST_CACHED` CPU copy + ranged non-coherent flush + gated `TRANSFER_WRITE→HOST_READ` barrier, and Sector B static provoking-vertex decoupling enabling full EDS3 / `full_ds3` / 32-bit `optimal_keys` / GPL fast-linking + merged FBO barriers.

## 3. Runtime Environment Variables

Defaults match `main` source. Where the generated `/etc/profile.d/panvk-kbase.sh` overrides a value, the table notes it.

### 3.1 Device & Kernel Backend

| Variable | Default | Description |
|---|---|---|
| `PANVK_KBASE_DEVICE` | unset (`/etc/profile.d/panvk-kbase.sh` sets `/dev/mali0`) | Explicit `mali_kbase` device node |
| `PAN_KMOD_RESTRICT_TO_BACKENDS` | `all` (profile sets `kbase`) | Restrict `pan_kmod` backend list |
| `PANVK_KBASE_MEM_GROUP` | auto (`6` on Dimensity G720/G925, else `0`) | Override MTK SLC memory group (`0..15`; `0` disables SLC) |
| `PANVK_KBASE_IO_COHERENT` | `1` | Hardware ACE-Lite on internal control/sync BOs (`0` disables) |
| `PANVK_KBASE_BO_CACHE` | `1` | Enable 14-bucket userland BO cache (`0` disables) |
| `PANVK_KBASE_BO_CACHE_MB` | `128` | BO cache size cap in MiB (max `512`) |
| `PANVK_KBASE_USER_CACHE_SYNC` | `1` | ARM64 userland `dc civac` cache maintenance (`0` forces kernel ioctl) |
| `PANVK_KBASE_DMA_HEAP` | auto (tries `/dev/dma_heap/system`, `mtk_mm`, `system-uncached`, `mtk_mm-uncached`) | DMA-HEAP path for dma-buf export; `0` disables it |
| `PANVK_KBASE_WAIT_WFE` | `0` (opt-in) | Set `1` to use `sevl/wfe/ldaxr` in `kbase_csf_wait()`; default `0` uses `CNTVCT_EL0` + adaptive ISB |
| `PANVK_KBASE_NO_WFE` | `0` | Set `1` to disable `ldaxr/wfe` in `panvk_kbase_timeline.c` timeline waits |
| `PANVK_KBASE_WAIT_SPIN_US` | `250`; `600` on arch 12 (G720) | Userland spin budget (µs) before `ppoll` |
| `PANVK_KBASE_ASYNC_SUBMIT` | `1` | Async doorbell submission (`0` forces sync wait per submit) |

### 3.2 Power, DVFS & `panvk-kbase-powerd`

| Variable | Default | Description |
|---|---|---|
| `PANVK_KBASE_MTK_PROFILE` | `auto` | MTK governor profile: `auto` / `balanced` / `max` / `off` |
| `PANVK_KBASE_MTK_BOOST` | `1` | Legacy toggle; `0` is equivalent to `PANVK_KBASE_MTK_PROFILE=off` |
| `PANVK_KBASE_DDR_BOOST` | `1` | Allow arbiter to scale `mtk-dvfsrc-devfreq` DDR (`0` = GPU only) |
| `PANVK_KBASE_IDLE_HYSTERESIS_MS` | `0` | Idle hold time (ms) before decay; default 0 avoids the r44 single-CSG power_policy race |
| `PANVK_KBASE_POWERD` | auto-discovered beside ICD or `/usr/lib/aarch64-linux-gnu/panvk-kbase-powerd` | Override `panvk-kbase-powerd` binary path |
| `PANVK_KBASE_POWERD_SOCKET` | `panvk-kbase-powerd` (`@panvk-kbase-powerd`) | Override abstract socket name |
| `PANVK_KBASE_POWERD_VERBOSE` | unset | Set `1` to enable verbose logs on auto-spawned arbiter |
| `PANVK_KBASE_DVFS` | unset | Optional devfreq override: `none` (disabled), `auto` (`quickstep_use_mcu`, falling back to `capacity_use_mcu`), `default` (`quickstep`), `max`, or a numeric frequency |

### 3.3 Compilers, Features & Performance Knobs

| Variable | Default | Description |
|---|---|---|
| `PAN_USE_KRAID` | `all` for CSF Valhall (arch >= 10) when built with KRAID; the Debian package profile sets `all` | Select the KRAID Rust compiler: `0` / `all` / `cs` / `vs,fs`; `0` forces Bifrost |
| `PANVK_KBASE_BC_EMULATION` / `PANVK_EMULATE_BC` | `1` | Set `0` to disable compute BC1–BC7 decode and hide `textureCompressionBC` |
| `PANVK_KBASE_EXPERIMENT` | unset | Comma-separated flags: `apiVersion1.3`/`1.2`/`1.1`/`1.0`, `vertexPipelineStoresAndAtomics` |
| `PANVK_DEBUG` | unset | Upstream + fork debug tokens (`no_hsr_prepass`, `startup`, `alias_writeback`, `first_frame`, `alias_geometry`, `kcpu_event`) |

All 13 `panvk_perf_knobs` (`src/panfrost/vulkan/panvk_perf_knobs.h`) default to **`1`**; set `<NAME>=0` to disable individually for A/B testing:
`PANVK_CSF_FS_IDLE_CLEAN`, `PANVK_CSF_DESC_DIRTY`, `PANVK_VB_DIRTY_CMP`, `PANVK_DESC_POOL_HINT`, `PANVK_PRELOAD_BARRIER_TRACK`, `PANVK_LOGICOP_FPK`, `PANVK_CMD_SLAB_CACHE`, `PANVK_PRINTF_FAST_SKIP`, `PANVK_CSF_FAU_PUSH_UBO`, `PANVK_KBASE_SUBMIT_BATCH`, `PANVK_KBASE_DVS`, `PANVK_FS_LAZY_VARIANTS`, `PANVK_COMPRESSED_U_TILED`.

### 3.4 WSI & Display

| Variable | Default | Description |
|---|---|---|
| `PANVK_KBASE_WSI_NATIVE` | native (profile sets `1`); set `0` to disable | Native X11 DRI3 / Wayland WSI. A non-zero value takes precedence over `PANVK_KBASE_WSI_SW` |
| `PANVK_KBASE_WSI_SW` | unset | Software WSI fallback; set together with `PANVK_KBASE_WSI_NATIVE=0` |
| `PANVK_KBASE_DRI3` | unset (profile sets `raw`) | `raw`/`termux` for Termux:X11 raw-fd path; `std` for standard Xorg DRI3 (alias: `WSI_X11_TERMUX=1`) |
| `PANVK_KBASE_DRI3_IDLE_FENCE` | auto | Override X11 DRI3 Present idle fence (`0` / `1`) |
| `PANVK_KBASE_WSI_KCPU_FENCES` | `1` on UAPI `>= 1.30`; `0` on `1.18..1.29` | Enable or disable KCPU `sync_file` fences; `0` forces a CPU wait, and `1` enables them on UAPI 1.18–1.29 |
| `PANVK_KBASE_WSI_NO_MODIFIERS` | `0` | Set `1` to force linear swapchains without DRM format modifiers |

### 3.5 Additional feature and diagnostic switches

The feature switches below default to enabled; set them to `0` to disable the corresponding optimization. Diagnostic switches only add output or change a guard path.

| Variable | Default | Description |
|---|---|---|
| `PANVK_FAST_INDIRECT_PATCH` | `1` | Use fast indirect-instanced attribute patching; `0` restores the software loop |
| `PANVK_SKIP_CLEAN_ROL1` | `1` | Skip the RO L1 clean after cross-membar deferred clears; `0` restores it |
| `PANVK_DEFER_CLEAR` | `1` | Defer clear-only work into a later render pass; `0` disables it |
| `PANVK_DEFER_CLEAR_MEMBAR` | `1` | Keep deferred clears across memory barriers where the dependency allows; `0` disables it |
| `PANVK_MERGE_RP` | `1` | Merge consecutive same-FBO render passes; `0` disables it |
| `PANVK_CSF_INLINE_COPY` | `1` | Emit small buffer copies in the CSF command stream; `0` disables it |
| `PANVK_BLIT_DOWNSCALE_2X` | `1` | Coalesce two mipmap levels into a hardware `RT_DOWNSCALE_2X` pass; `0` disables it |
| `PANVK_KBASE_TILER_INITIAL_CHUNKS` | unset | Override the initial tiler-heap chunk count (`1`..`max_chunks`) |
| `PANVK_KBASE_LOCK_DIR` | `/run/anland-mobilegl` when writable, else `/tmp` | Directory for the `panvk-kbase-powerd` active lock file |
| `PANVK_KBASE_DIAG_CSF` | unset | Print per-prepare and per-publish CSF diagnostics to stderr |
| `PANVK_KBASE_DIAG_RES` | unset | Print render-pass resource diagnostics to stderr |
| `PANVK_KBASE_HIDE_TIMING` | unset | Enable heap-renewal timing diagnostics; prints only and does not change behavior |
| `PANVK_KBASE_TS_QUERY_REJECT` | unset | Restore rejection of command buffers that contain timestamp queries |
| `PANVK_KBASE_TIMELINE_NO_WAKE` | unset | Test-only control that skips the timeline wake signal; do not ship with it set |
| `PANVK_KBASE_ALIAS_ENTRIES` | `2` | Alias entry count for the `alias_geometry` debug probe (2–4) |

Test-harness variables such as `PANVK_KBASE_PROBE_DEBUG` and `PANVK_KBASE_TEST_*` are not part of the runtime interface.

## 4. Verified Hardware & Kernel Limits

| Item | Status | Evidence |
|---|---|---|
| **Valhall / 5th-Gen HW RTU** | Unsupported | Mali-G925 exposes `GPU_FEAT_RAY_INTERSECTION` only for SKU naming; Arm has not published RTU ISA encodings or HW BVH node formats in docs or upstream Mesa. All RT runs on compute shaders. |
| **Sparse Binding / Residency** (10 core + 3 sparse atomics) | Unsupported | Direct MTK `mali_kbase` 1.30 probes: `KBASE_IOCTL_MEM_ALIAS` rejects 0-handle holes (`ENOMEM`); `MEM_COMMIT` only resizes contiguous linear ranges. |
| **`bufferDeviceAddressCaptureReplay` / `descriptorBufferCaptureReplay` / `EXT_map_memory_placed`** | Unsupported | Direct MTK `mali_kbase` 1.30 `KBASE_IOCTL_MEM_ALLOC_EX` rejects `BASE_MEM_FIXED` / `BASE_MEM_FIXABLE` (`EINVAL`/`ENOMEM`). |
| **`smoothLines`, `stippled*Lines` ×3** | Unsupported | `src/panfrost/genxml/v13.xml` confirms no stipple or smooth-line hardware on Mali-G925. |
| **`shaderFloat64`** | Unsupported | No native FP64 ALU in Valhall ISA. |
| **`protectedMemory` / `pipelineProtectedAccess` / `bufferDeviceAddressMultiDevice`** | N/A | Protected memory requires Android TEE submission; single-GPU platform. |
| **`vertexPipelineStoresAndAtomics`** | Off by default (opt-in) | Even with 64–128 MiB preallocated tiler heap, 1/288 `atomicrmw.vert` runs hit a 256-vertex-group retry boundary (99.65%). Opt-in via `PANVK_KBASE_EXPERIMENT=vertexPipelineStoresAndAtomics`. |
