[English](CHANGELOG.md) | [简体中文](CHANGELOG.zh-CN.md) | [Index](README.md) | [Branches](BRANCHES.md) | [Architecture](ARCHITECTURE.md) | [Development](DEVELOPMENT.md) | [Status](STATUS.md) | [Changelog](CHANGELOG.md) | [Roadmap](ROADMAP.md) | [Termux](TERMUX.md) | [Licensing](LICENSING.md)

# Changelog

This page records releases of the `mali_kbase` backend and the `-O3` `libvulkan_panfrost_kbase.so` SHA-256 chain on Mali-G925 MC12. Current release information and validation are in [STATUS.md](STATUS.md); packages and checksums are on the [release page](https://github.com/Alhkxsj/mesa/releases/tag/kbase-20261208).

## SHA-256 hash chain (`-O3`)

```text
f111a22a (frozen) -> 43fc363c -> 53fb2930 -> cb34e2ea -> 4f983d2f -> adf672c6 ->
8c092512 -> 142f870f -> ec4c1374 -> a57e466d -> b18bf026 -> 33086689 -> d4b74ed5 ->
1a419da1 -> 9743cf13 -> 03504011 -> 85599ddf -> 01860bed -> cbc0a43f -> 5edcfb54 ->
c495ab3b -> f526c982 -> 4d6dc93f -> 34583484 -> cea4de42 -> f7cbe2c2 -> 3821ded1 ->
6f8c0f0f -> a3b5426c -> 76878b2b -> 09e70191 -> 2c734df4 -> a5462f88 -> ec73ab46 ->
11bc88b3 -> 4faa0cb2 -> b580eb1e -> b9f11a64 -> d84341ad -> 8b37cd7a -> 9c48b019 ->
25ff13ae (20261207-1) -> 857c8d7b (20261208-1) -> 14226899 (20261218-1, 20261218-2)
```

## 2026-12-18 — Debian `20261218-2` / Termux `termux20261218.7`

Repackaged with the rewritten documentation and the Termux profile change.

- Debian `20261218-2` bundles the current documentation; the driver binary is unchanged (`14226899…`). Package checksums are no longer duplicated in the bundled [STATUS.md](STATUS.md); the release page's `SHA256SUMS.txt` is authoritative.
- Termux `termux20261218.7` exports `PANVK_KBASE_POWERD` in the profile when the bundled arbiter is executable. Its driver source is unchanged from `termux20261217.6`.
- `kbase-20261208` now points to the Debian package source commit. The release page lists the exact commits for both packages.

## 2026-12-18 — Debian `20261218-1` / Termux `termux20261217.6`

This entry records the first 2026-12-18 packages. At that time the remote `kbase-20261208` tag resolved to `bc25abe`; the Debian package was built from `main@3574de8` and the Termux package from `termux@3119e5c`.

### UAPI 1.12–1.38

- CSG creation selects the 120-byte (UAPI 1.36+), 112-byte or 40-byte ioctl layout by kernel UAPI, with the 1.6 32-byte layout as a final fallback. `ENOTTY` tries the next layout, and each rejected layout is cached per context. The accepted PanVK UAPI floor is now 1.12.
- UAPI 1.35 changed CS_USER IO from queue-owned to CSG-owned pages. Each stream now addresses `csi_index * 16` for `CS_INSERT`, `CS_EXTRACT` and `CS_ACTIVE`.
- MediaTek PBHA kernels use a 72-byte `MEM_ALLOC_EX` instead of 64 bytes. The driver falls back to legacy `MEM_ALLOC` after `ENOTTY` and caches that choice. `MEM_IMPORT` is probed in 24-byte and 40-byte forms.
- The main branch ported the G710 model, pre-v12 96 CS-register handling, executable BO flags and the 1.6 CSG-create fallback. Pixel 7 G710 (UAPI 1.14) can now use the 1.12+ OOM handler path.
- The Termux branch merged main, including the G710 and old-kernel fixes. `termux20261217.6` is built by CI and includes KRAID and `panvk-kbase-powerd`.

### Performance and platform series (2026-12-09 – 2026-12-15)

The performance figures in this section are developer-local measurements on the Mali-G925 development system; run logs are not stored in this repository. They are not part of the current-release validation in [STATUS.md](STATUS.md).

- Main gained multi-SoC probing, support for arbitrary G925/CSF core counts, default native WSI, EGLDevice Zink and native Wayland synchronization.
- The submission path gained 2-queue pure-graphics submission, post-clean LSC skipping, deferred clear-only render passes, same-FBO render-pass merging, and tighter barrier and cache-flush attribution.
- KRAID gained Valhall NIR optimizations, the global CFG scoreboard, 32-register remat and spill/FAU improvements. Zink gained lazy descriptors, `general_layout` fixes, self-transfer barrier merging and CPU recording hot-path reductions. PanVK disables its threaded command buffer path by default.
- Indirect instanced attribute patching, cross-membar deferred clears and RO L1 clean skipping: Minecraft 26.3 at 1280×720 without Sodium, Vulkan 502 → 653 FPS and Zink about 510 → 750 FPS; related CTS 911/911 pass.
- Two-level mipmap blit coalescing with `MALI_RT_DOWNSCALE_2X`: glmark2 `terrain` 511 → 636 FPS.
- Lazy descriptors, `rp_tc_info`, `cs_builder` splitting and flat FAU push-UBO: glmark2 `ideas` CPU cycles per frame reduced by 51%.
- The Termux workflow (`.github/workflows/build-panvk-termux.yml`, on the `termux` branch) was added; pushes to `termux` build the `.deb`, and the release copy is synced manually.

### Verification

- `pan-kmod-host` 87/87 and `panfrost` 12/12 pass.
- Mali-G925 MC12 (UAPI 1.30): `vkcube` and `rt_scene_probe` pass with the Debian package and KRAID enabled. `vkmark` was not re-run on this package; see [STATUS.md](STATUS.md).
- UAPI 1.12–1.17 and 1.35–1.38 have source and host-mock coverage only.

## `20261208-1` (`857c8d7b…` · Full-stack `main` merge of `panfrost-g925-gl` · `b3f0e42..18bb4a0`)

- **Merged `panfrost-g925-gl` (and `panfrost-9300`) into `main`**: Unified PanVK Vulkan 1.4, Zink OpenGL 4.6 / GLES 3.2 (default), and opt-in native Gallium Panfrost OpenGL/GLES (`MESA_LOADER_DRIVER_OVERRIDE=panfrost`, `PAN_MESA_DEBUG=gl3`) on `main`, with `./build.sh --profile full` and CI `full-o3` packaging.
- **Native Panfrost + KRAID + OpenGL 4.6 fixes (`b01f76a..74e460e`)**: KRAID RA `force_half_regs` (32-reg cap for 1024-thread CS), `ARB_cull_distance` / `ARB_transform_feedback_overflow_query`, KRAID multi-DISCARD scheduling, EDS3 `attachment_count` & Zink/TC `storeOp` blackout fix, `point_size_mov` output base, Valhall adjacency modes, CSF reinit crash, TES `point_mode` `gl_Position`, non-layered FBO `gl_Layer`, and v11+ `flush_tiling` drain.
- **6 CTS-driven hardware fault & compiler fixes (`eb1a07b..18bb4a0`)**:
  - `eb1a07b`: Guard `gs_compact` v1/v2 global loads with `nir_push_if` (fixes OOB read GPU fault in `KHR-GL46.geometry_shader.*`: 133/133 PASS).
  - `47dd195`: Track `fn_set_fbds_provoking_vertex` `dump_region_size` on `PANVK_SUBQUEUE_FRAGMENT` (fixes CSF VA `0x0` write fault in `KHR-GL46.blend_equation_advanced.*`: 88/88 PASS).
  - `71d19c8`: Enforce Valhall FAU slot and bandwidth limits in `kraid/legalize.rs` `legalize_message()` (fixes illegal dual-uniform-slot `LD_PKA` in `KHR-GL46.texture_view.view_sampling`).
  - `a11dc92`: Run TES compute shader when `rasterizerDiscardEnable` is set and TES writes global memory (fixes `KHR-GL46.shader_image_load_store.basic-allTargets-loadStoreTES`).
  - `8efdb83`: Bridge `VERTEX_SHADER -> COMPUTE_SHADER` barriers for compute-emulated VS/XFB/GS/Tess/non-solid-poly draws and map TCS/TES/GS subqueue stages (fixes `KHR-GL46.gpu_shader5.*` 22/22 PASS and `KHR-GL46.texture_view.*` 7/7 PASS).
  - `18bb4a0`: Clamp Zink 3D/cube/array texture limits to 16K so `pipe_resource::array_size` (`uint16_t`) and `pipe_box::z/depth` (`int16_t`) cannot overflow (fixes `tb0`/`tb1` writeback page fault in `KHR-GL46.direct_state_access.framebuffers_texture_layer_attachment`).
- **Verification (system-installed `-O3 + KRAID` full stack, no `LD_LIBRARY_PATH` overrides)**: `pan-kmod-host` + `panfrost` unit tests 99/99 PASS; `dEQP-VK.subgroups.basic.*` 21/21 PASS; `KHR-GL46.geometry_shader.*` 133/133, `blend_equation_advanced.*` 88/88, `gpu_shader5.*` 22/22, `texture_view.*` 7/7 PASS; native Panfrost `dEQP-GLES31.functional.ssbo.atomic.*` 48/48 PASS; 0 GPU faults.

## `20261207-1` (`25ff13ae…` · CI Run `47692964589` · `6a49367` + `2b229dd` + `050ab38` + `aab9c64`)

- **`050ab38` (RT v2: BVH4 + HPLOC + 64-bit Morton + BLAS Refit)**: 128B 4-wide AoS BVH4 (`panvk-bvh-v2`), CSF lock-free ping-pong SAH collapse (0 extra build scratch), HPLOC (`hploc_internal.comp` OOB & WLS `barrier()` fixes), 64-bit Morton gating, lock-free bottom-up BLAS Refit (52.5× smaller `updateScratchSize`, 5.2×–5.7× faster refit on 32k-tri mesh), scalar-SIMT traversal with 6-CAS stable sort & 16-entry short stack, `PANVK_CSF_BARRIER_WAIT` for dynamic `cs_while` indirect dispatches, and `kraid/spill.rs` `edge_temp_bytes` fix. RT CTS 882/882 PASS; `rt_scene_probe` (`max`) 212.71 FPS / 471.98 MRays/s.
- **`2b229dd` (KRAID tuning)**: Valhall NIR optimizations, global CFG scoreboard (`assign_sb`), 32-reg remat, helper discard.
- **`6a49367` (Draw/Dispatch hot path & WLS reuse)**: `CmdPushConstants2KHR` `memcmp` early-out, redundant bind skips, compute WLS reuse.
- **`aab9c64` (CI `.deb` packaging)**: Added `--deb-only` to `build.sh`, fixed missing `.deb` runtime `Depends`, and enabled direct `.deb` packaging in `build-panvk-kraid.yml` (`o3`).
- Verification: `run-acceptance.sh --fast` all green (Fast CTS 411/411, headless `vkmark` 23,252 5-run median, RT `155.64` FPS / `345.35 MRays/s` with bit-exact Bifrost/KRAID parity, `dvfs_ddr_probe.sh` PASS, X11 DRI3 lifecycle 0 leaks).

## `20261206-9` (`9c48b019…` · CI Run `47659336879` · `555653f` + `1a368f6` + `a0b2f6d`)

- Per-subqueue CSF cache flush attribution, `DRAW_INDIRECT_BIT` self-wait removal, and pure-graphics timeline signal fusion (`555653f`; sync/timeline/UBO CTS 983/983 PASS).
- Compute FAU Push-UBO + 16 KiB offset cap + v12+ 64B cacheline bursts + per-set compute dirty tracking (`1a368f6`; CTS 1,235/1,235 PASS; +74.2% on 16×`vec4` UBO microbench).
- 12-bucket LIFO/LRU userland BO cache (4 KiB–8 MiB, 64 MiB cap / 2 s TTL) and trimmed `transient_bo` flush (`a0b2f6d`; memory CTS 205/205 PASS; `WC 64K` alloc+map+free 130×–230× faster).

## `20261206-8` (`8b37cd7a…` · CI Run `47641048197` · `b820982` + `4c2d2e7` + `8275eb2` + Zink `068d491` / `97e027a`)

- Fixed MTK SLC Tiler Heap `prod_id` mismatch (`b820982`, unified `kbase_kmod_dev_gpu_mem_group()`, headless `vkmark` +3.7%, `texture aniso=16` +31%).
- Shared `CNTVCT_EL0` + adaptive ISB spin, FAU 128-bit descriptor burst, exact 512-word CSF batch budgeting (`b820982`).
- Valhall NIR `nir_opt_peephole_select(limit=8, expensive_alu_ok=false)` and `pan_nir_opt_sink_alu_of_phi()` (`4c2d2e7` + `8275eb2`).
- Zink Sector A + B (`libgallium` `e60d2430…`): UMA zero-stall BO shadowing, ranged non-coherent flush, gated host-read barrier, static provoking-vertex decoupling unlocking full EDS3 / `full_ds3` / `optimal_keys` / GPL fast-linking, merged FBO barriers (33-scene `glmark2` 1280×720 `10,641 → 12,694`, +19.3%).

## `20261206-7` (`d84341ad…` · CI Run `47631686974` · `676e204` + `88e9010`)

- Replaced fixed 7-tier `powerd` with 52-OPP continuous Energy Model ($f \cdot V^2$), 40 Hz real CSF hardware busy telemetry, decoupled DDR scaling, and ARM IPA thermal PID (`88e9010`).
- Scoped composited X11 `IMMEDIATE` drop-mode via `x11_use_composited_immediate()` (`676e204`; `vkmark` X11 `immediate` 23,155 / `mailbox` 23,299).

## `20261206-6` (`b9f11a64…` · CI Run `47626110221` · `43c60ec`)

- Lazy FS variants (`PANVK_FS_LAZY_VARIANTS=1`, `depth.format` compile -23.2%, CTS 1,302/1,302 PASS), TBDR `LOAD_OP_DONT_CARE/NONE` + `STORE_OP_NONE` elimination (CTS 84/84), and `U_INTERLEAVED` ASTC/ETC2 (Godot 4.7 TPS VRAM `1,340.5 → 1,287.4 MB`).

## `20261206-5` (`b580eb1e…` · CI Run `47583556898` · `2671c0b`)

- 5th-gen Valhall DVS (`PANVK_KBASE_DVS=1`), tiler heap SLC binding, dead IR FBD skip, `IDVS VARY_SIZE` dirty gating, compute FAU reuse, mempool slab enlargement (`exec 256 KiB`, `rw/rw_nc 128 KiB`). Godot 4.7 TPS (`balanced`) reached `27.81 FPS / 3.40 ms CPU`.

## `20261206-4` (`4faa0cb2…` · CI Run `47579658664` · `55e0044` + `8a7d71e` + `94df08a`)

- KRAID HSR metadata, FAU offset sign, non-coherent WFE, and `powerd` hardening fixes (`55e0044`); kbase CSF multi-CmdBuf submit batching (`94df08a`, `PANVK_KBASE_SUBMIT_BATCH=1`).

## `20261206-3` (`11bc88b3…` · CI Run `47575853788` · `4517e46`)

- Introduced standalone `panvk-kbase-powerd` (`@panvk-kbase-powerd` + `panvk-powerd-g` guardian), replacing per-process sysfs writes and dual-`flock` and fixing `SIGKILL` frequency stickiness.

## `20261206-2` (`ec73ab46…` · CI Run `47564667242` · `bf5fde4` + `ca927cd` + `d06b562`)

- Mali-G925 v13 HSR prepass on by default, sRGB AFBC YTR, `tile_z_budget` fix, `PANVK_KBASE_MTK_PROFILE`, AArch64 `WFE` waits, and CRC expansion for `MUTABLE_FORMAT` / `<= 8 Bpp`.

## `20261206-1` (`a5462f88…` · CI Run `47558577675` · `3bd8ca4` + `e2ffc16` + `5b0160f`)

- Fixed Bifrost `bi_find_loop_blocks()` to O(V+E) reverse BFS (Godot 4.7 TPS cold compile `>240s → 66.5s`; KRAID ~`11s`) and added DVFS write-failure warnings / refresh guard.

## `20261205-5` (`2c734df4…` · CI Run `47525409789` · `5d79d9b`)

- **Batch 3 (first GPU RT release, 195 device extensions)**: `VK_KHR_deferred_host_operations`, `VK_KHR_acceleration_structure`, `VK_KHR_ray_query`, `VK_KHR_ray_tracing_position_fetch` (LBVH + `panvk_bvh_encode/copy.comp` + NIR ray query); fixed upstream `morton_sort.comp` `shared_kvs[512]` OOB read; KRAID RT CTS 730/730 PASS.

## `20261205-4` (`09e70191…` · CI Run `47507994482` · `63ac84a`)

- **Batch 2 (191 device extensions)**: Native ASTC 3D (30 formats), native HW VRS (7 rates, Bifrost + KRAID), `robustImageAccess2`, `cooperativeMatrixRobustBufferAccess`, 4-stream `geometryStreams` & `extendedDynamicState3RasterizationStream`.

## `20261205-3` (`76878b2b…` · CI Run `47487215449`)

- **Batch 1 (189 device extensions)**: `multiviewGeometryShader`, `multiviewTessellationShader`, `primitiveTopologyPatchListRestart`, `extendedDynamicState3DepthClipNegativeOneToOne`, `shaderDeviceClock`, `VK_EXT_present_timing`, `VK_EXT_hdr_metadata`.

## `20261205-2` (`a3b5426c…` · CI Run `47478430288`)

- Integrated KRAID Rust compiler and arm64 CI; merged 3 `dimensity-9300` patches (`cntvct_el0 + 4×ISB`, ready-image acquire, `va_lower_split_64bit` dedup); Zink `zink_can_reorder()` (X11 `glmark2` 5-scene `9,875 → 13,864`, Geekbench 6 Compute `15,783`).

## `20261205-1` (`6f8c0f0f…`)

- Removed redundant `dc civac` in `kbase_csf_wait()` on `IO_COHERENT` queues, added `printf` fast-skip, initial VS/FS FAU Push-UBO (384B), and base `dimensity-9300` platform support (G720 ID, r44 UAPI `>= 1.18`, MTK DVFS).

## `20261203-1` – `20261203-5` (`4d6dc93f…` → `3821ded1…`)

- `20261203-5` (`ccb8bdf`): Valhall message latency hiding, `panvk_perf_knobs.h`, command buffer slab cache, early `nir_opt_large_constants(256B)`.
- `20261203-4`: Dual-plane GPU compute BC1–BC7 decode (`textureCompressionBC`, BC CTS 898/898 PASS).
- `20261203-3`: Backported 58 upstream Mesa commits (`e54b94fd..be9c2e25`: `max_threads_per_core`, CSE before vectorize, `fpow` expansion, `VK_EXT_descriptor_buffer`, wide FP16 cooperative matrix, YUV422, Tiler OOM FBD protection, Zink `GL_KHR_shader_subgroup`).
- `20261203-2`: Fixed `num_registers_per_core` mask, enabled MTK SLC `group 6` + internal ACE-Lite, cached X11 Zink `kopper` geometry.
- `20261203-1`: Fixed DRM-less Wayland/X11 EGL `kopper` zero-copy, Wayland KCPU `sync_file` passthrough, removed `kopper` double-throttling and `zfq0` futex ping-pong.

## `20261201-4` – `20261202-13` (`ec4c1374…` → `f526c982…`)

- Implemented `VK_EXT_transform_feedback`, `shaderClipDistance`, `fillModeNonSolid`, `shaderCullDistance`, `multiViewport`, `shaderStorageImageMultisample`, `shaderResourceMinLod`, `depthBounds`, `geometryShader`, and `tessellationShader`, bringing Zink from OpenGL 2.1 to full OpenGL 4.6 / GLES 3.2; added delayed X11 `MAILBOX` fence waits, empty-subqueue flush skipping, and unlocked `DMA_BUF_IOCTL_SYNC`.
