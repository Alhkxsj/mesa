# Clean-room optimization backlog: PanVK / KRAID / kbase

This document turns static, black-box observations of the `rutabaga` Mali driver distributed by GameHub 7.0.1 (primarily `rutabaga-26.12.16-mali-gen1`) into independently implementable optimization tasks. The goal is not to copy GameHub's code, but to turn observed optimization directions into verifiable, MIT-licensed, clean-room work for this repository.

> **Rules for follow-up work (human or AI)**
>
> 1. Use only the goal, implementation direction, and acceptance criteria in this document. Do not translate GameHub's binary line by line, and do not copy its machine code, constant tables, private function names, or internal strings.
> 2. Follow this repository's MIT license and file-header conventions. Do not introduce third-party code of unknown origin.
> 3. Every new optimization must be off by default or enabled only for diagnostics. Keep the `PAN_USE_KRAID=0` Bifrost fallback and do not change defaults on unvalidated devices.
> 4. One task per commit/PR, with same-device, same-condition A/B measurements. Do not claim "faster" or "more complete" without measurements.
> 5. Use this repository's own environment-variable names and model detection. Do not copy GameHub's private variable names or scatter per-SoC magic constants.
> 6. Binary strings are hints only; they do not prove an implementation, correctness, or performance benefit.

## 1. Observation baseline

| Item | Value |
|---|---|
| Primary observation target | `rutabaga-26.12.16-mali-gen1` (Catalog component id 567) |
| Size / SHA-256 | 6,207,729 B / `726205454cc91cc20416bb9886cdbaa86c0a5bf90a40f7acac3bf3802ca00a91` |
| Embedded Mesa / build info | `Mesa 26.3.0-devel (git-da651f4b34)`, build path `/opt/panvk-mt6983-6kDZGq/release-build/...`, file timestamp 2026-12-16 18:30 +0800 |
| Secondary target | `rutabaga-26.12.8-mali-gen2`, SHA-256 `811b16081965e285adb8dab3fcc2d5d76f554629e279fe076751db295f06d9a4`, `g2-release-9c3c7cf1-exact` |
| Method | Binary `strings`, exported symbols, environment-variable names, log formats, source paths, official Catalog metadata |
| Analysis date | 2026-12-22 |
| Repository baseline | `main` `1d45bee2`, release `kbase-20261208` (2026-12-18) |

GameHub's driver is a stripped binary and its private source is unavailable. Every "observed" item below is a **static hint**. It may be experimental code, a debug switch, or an unused path, and it is not equivalent to real behavior or performance.

## 2. Current state of this repository (avoid duplicate work)

- **KRAID pipeline** (`src/panfrost/compiler/kraid/compile.rs`): NIR translation, `remat_constants`, `widen_alu_ops`, `legalize_src_swizzles`, the `opt_copy_prop` / `opt_dst_mod_prop` / `opt_fuse` loop, `lower_mkvec_swz`, `opt_dce`, `opt_var_tex` / `opt_var`, `opt_exec_units`, `opt_normalize_consts`, `lower_small_constants`, `opt_promote_consts`, `legalize_early`, `schedule_for_pressure`, `legalize_late`, `assign_registers`, `lower_copy`, `jump_thread` / `fall_through`, `assign_message_slots`, `insert_required_waits`, `mark_reconvergence`, `opt_flow`, `lower_blend_call`, and encoding.
- **KRAID scheduling**: bottom-up register-pressure `schedule_for_pressure`, with a 32-register occupancy cliff on v9–v14 and 16 registers on v15.
- **HSR**: upstream pipeline/descriptor HSR prepass controls (`pan_fb.c`, `pan_desc.c`, `panvk_vX_cmd_draw.c`; enabled for `PAN_ARCH >= 13` and controlled by `PANVK_DEBUG(NO_HSR_PREPASS)` / `HSR_PREPASS`), plus this fork's `tile_z_budget` fix. There is **no** KRAID-side prepass generation or coverage certificate yet.
- **kbase / runtime**: `mali_kbase` backend, 14-bucket BO cache, MediaTek SLC binding (`PANVK_KBASE_MEM_GROUP` / group 6), `panvk-kbase-powerd` DVFS/thermal arbitration, timeline/semaphore, WSI, X11 DRI3, DRM-less Wayland, deferred clear/render-pass merge, BC1–BC7 compute decode, native ASTC 3D, DVS, and compute ray tracing.
- **Environment-variable scale**: GameHub gen1 exposes 258 distinct `KRAID_*` / `PANVK_*` names; the public Debian driver has about 74, with only 6 generic Mesa names in common. **A larger count is not evidence of better quality or performance**; it only shows different switch surfaces.

## 3. Task overview

| ID | Priority | Area | Task | Risk |
|---|---|---|---|---|
| CR-01 | P0 | KRAID observability | Structured stats, shader hash, pass / pressure / schedule counters | Low |
| CR-02 | P1 | KRAID optimization | Constants, compare/clamp fusion, dead varying trimming, texture handle promotion | Low–medium |
| CR-03 | P1 | KRAID scheduling | Pre-RA scheduling experiments, FS/VS message and VS attribute scheduling | Medium |
| CR-04 | P3 | KRAID v15 | v15 encoding and flow lowering | Medium–high |
| CR-05 | P2 | KRAID experiments | Deferred fused/position, varying reuse, `read_physical` | High |
| CR-06 | P2 | KRAID HSR | HSR prepass formation and coverage certificate | Very high |
| CR-07 | P3 | KRAID internals | Checked nonspill / owned pipeline / forward CFG | Medium |
| CR-08 | P1 | kbase | Bounded delayed BO free | Medium |
| CR-09 | P2 | kbase sync | CQS / external-sync queue reuse and fast paths | High |
| CR-10 | P2 | kbase memory | Memory groups, TLS/scratch, cache policies | Medium–high |
| CR-11 | P1–P2 | Command recording | Uniform preamble, FAU / UBO preload | High |
| CR-12 | P2 | Command recording | PASSGAP, deferred / pipeline-pass batching | Medium–high |
| CR-13 | P3 | Textures | AFBC / BC mip caching and packing | Medium |
| CR-14 | P3 | Platform tuning | Per-GPU/SoC tuning framework and telemetry | Medium |

Priority: P0 first (without it later gains cannot be judged); P1 implement and measure first; P2 after P1 data or a clear bottleneck; P3 when the relevant hardware or requirement appears.

## 4. Task details

### CR-01 Structured statistics and diagnostics infrastructure (P0, low risk)

**Binary hints**: `KRAID_FS_GATES`, `KRAID_FS_CENSUS`, `KRAID_FS_LIVE`, `KRAID_FS_PRESSURE`, `KRAID_FS_SCHEDULE`, `KRAID_CMP_FUSION`, `KRAID_CONST_PROMOTION`, `KRAID_TEXTURE_HANDLE_PROMOTION`, `KRAID_PRE_PRESSURE`, `KRAID_PRE_RA`, `KRAID_VS_ATTRIBUTE`, `KRAID_VS_SCHEDULE`, `KRAID_PCF_*`, with fields such as `hash=`, `eligible=`, `regs=`, `instructions=`, `messages=`, `waits=`, `peak_B=`, and `peak_ever_staging_B=`.

**Goal**: add optional, parseable KRAID statistics so instruction count, register pressure, message placement, staging peak, and compile time can be compared before and after an optimization. This is a prerequisite for all later tasks.

**Implementation direction**:

- Extend `KRAID_DEBUG` flags in `src/panfrost/compiler/kraid/lib.rs` (for example `census`, `schedule-stats`, `pressure`); emit nothing by default.
- Record pass names, instruction counts, message counts, waits, and bytes at pass boundaries in `compile.rs`; record `peak_B`, `peak_ever_staging_B`, message positions, and register peaks in `schedule.rs` / `liveness.rs`.
- Correlate records with a stable shader hash; avoid per-frame spam and allow filtering to one shader or the first N shaders.
- Document the switches in `docs/panvk-kbase/ARCHITECTURE.md`.

**Acceptance**: no output and negligible overhead when disabled; `kraid_test` covers both enabled and disabled paths; output is stable and script-parseable.

### CR-02 KRAID constants, compare/clamp fusion, dead varying, and texture handles (P1, low–medium risk)

**Binary hints**: `opt_fuse_cmp.rs`, `opt_fuse_clamp.rs`, `after comparison fusion`, `after adjacent varying prefix containment`, `after dead center varying component trim`, `after nearby scalar literal reuse`, `lower_small_constants`, `lower_f32_half_constants`, `after scalar PKA literal promotion`, `KRAID_TEXTURE_HANDLE_PROMOTION promoted= after=`, `KRAID_CONST_PROMOTION stage= reserved=`, `KRAID_PRE_PRESSURE before= after=`.

**Goal**: implement several local, verifiable instruction-reduction optimizations in KRAID, prioritising FS/VS hot paths.

**Implementation direction**:

- Audit the existing `opt_fuse.rs`; add compare-result use fusion (for example compare followed by select/ALU) and clamp-sequence fusion with strict semantic checks, especially NaN, signed/unsigned, saturation, and swizzle semantics.
- Extend `small_constants.rs`, `opt_promote_consts.rs`, and `remat_constants.rs` with scalar PKA literal reuse and f32/half constant handling; ensure FAU / uniform updates invalidate correctly.
- Add dead center varying component trimming and adjacent varying prefix containment only for provably equivalent cases, with boundary checks and validation.
- Texture-handle promotion: remove repeated loads on safe uniform/descriptor handle chains without changing descriptor updates or bindless/robustness semantics.
- Keep every pass independently switchable, placed near `opt_dce` / `legalize_early` in `compile.rs`, and print before/after statistics.

**Acceptance**: KRAID unit tests and on-device shader regression pass; target shaders show fewer instructions or lower register pressure; `vkmark` / `rt_scene_probe` / CTS do not regress; Bifrost is unchanged.

### CR-03 Pre-RA scheduling, FS/VS message and VS attribute scheduling (P1, medium risk)

**Binary hints**: `pre_ra_schedule.rs`, `fs_pressure.rs`, `fs_message_schedule.rs`, `vs_message_schedule.rs`, `schedule_fs_messages`, `schedule_vs_messages`, `schedule_vs_attributes`, `schedule_buffer_fau_loads`, `KRAID_PRE_RA moved= accepted= baseline= candidate= post_only=`, `KRAID_VS_ATTRIBUTE`, `KRAID_VS_SCHEDULE`, `KRAID_PCF_STAGING_TRIAL/HOLD`, `KRAID_BOUNDED_PCF_PAIRS`, `KRAID_PCF_COORD_PAIRS`, `KRAID_COORD_PRESSURE_SINK`, `KRAID_R112_AFFINITY`, `KRAID_R114_COMPONENT`, `KRAID_R115_COMPONENT`, `KRAID_R117_FMA`.

**Goal**: explore targeted scheduling in addition to the existing `schedule_for_pressure`, and separately tune FS message, VS message, and VS attribute issue order.

**Implementation direction**:

- First add CR-01 metrics for peak registers, live bytes, message positions, and spills.
- Add a candidate pre-RA schedule: compare candidate against the existing order and accept only when pressure does not increase, messages move earlier, and validation passes; keep a fallback path and `moved/accepted` counters.
- Build separate FS message scheduling and VS message / attribute scheduling; distinguish texture loads and UBO/TLS/SSBO/immediate message classes; validate IDVS / varying semantics for VS attribute ordering.
- Keep PCF / pressure experiments (`PCF_*`, `COORD_PRESSURE_SINK`, `R11x_*`) behind experimental switches until validated.
- Do not copy GameHub's thresholds or heuristics; derive thresholds from this repository's shader corpus and hardware measurements.

**Acceptance**: no extra spills or significant compile-time regression; improved register/message metrics on hot shaders; on-device A/B and CTS pass; disabled switch matches baseline.

### CR-04 KRAID v15 encoding and flow lowering (P3, medium–high risk)

**Binary hints**: `encode_v15.rs`, `lower_v15_flow.rs`, `lower_v9_pixel_flow`, `arch=15`.

**Goal**: if v15 devices such as Mali-G1 are to be supported later, add dedicated KRAID v15 encoding and flow lowering.

**Notes**: this repository already has `isa-v15.xml` and some version branches inside `encode_v9.rs`, but no separate v15 encoder or flow lowering. The current primary target, Mali-G925 on MT6991, is v13, so this is not an immediate win for current hardware. Establish v15 ISA tests and host-side encoding verification first.

**Acceptance**: v15 host tests and on-device tests when available; no change to v9–v13 encoding.

### CR-05 Deferred / varying reuse / `read_physical` experiments (P2, high risk)

**Binary hints**: `deferred_fused.rs`, `deferred_position.rs`, `reuse_varying.rs`, `read_physical.rs`, `bitview.rs`.

**Goal**: research whether these correspond to provably safe deferred computation, position/IDVS variants, varying reuse, or physical-register reads.

**Notes**: the names do not prove what the code does. Require shader-level profiling and a correctness argument before implementing any isolated transformation; do not guess and patch. `bitview.rs` may just be a utility module and can be ignored.

**Acceptance**: any merge needs a clear semantics description, boundary tests, CTS/pixel regression, and a fallback switch; close the task if there is no measurable benefit.

### CR-06 HSR prepass formation and coverage certificate (P2, very high risk)

**Binary hints**: `form_hsr.rs`, `KRAID_PREPASS formed= certified= kills=`, `KRAID_PREPASS cert_fail ...` (`branch`, `cc_write`, `cov_not_reg`, `cov_operand`, `discard_flow`, `dst_not_reg`, `dst_range`, `gate`, `loop_in_region`, `multi_exit`, `no_boundary`, `no_cc`, `prefix_flow`, `prefix_msg`, `prefix_op`, `prefix_skip`, `prefix_wait`, `src_class`, `src_undef`, `tail_op`, etc.), `KRAID_HSR`, `hsr-coverage-certificate-schema-v1`.

**Goal**: evaluate and, when ready, implement KRAID-side HSR prepass formation and a coverage certificate so the driver can form/verify HSR prepasses more aggressively.

**Current state**: upstream HSR prepass pipeline/descriptor controls and `PANVK_DEBUG(HSR_PREPASS)` exist, but KRAID has no prepass formation or certificate mechanism.

**Implementation direction**:

- First determine on which games/benchmarks the existing HSR prepass is enabled or rejected by `no_boundary` / `discard` / `multi_exit` cases.
- Using public hardware documentation, upstream Mesa, and this repository's ISA/tests, design minimal prepass formation conditions and invariants; fall back safely whenever certification fails.
- Cover center/centroid interpolation, discard, alpha-to-coverage, stencil, depth writes, multiple render targets, MSAA, and viewport edge cases.

**Acceptance**: strict depth/stencil/pixel regression and CTS; bail out on any uncertain case; never enable by default before completion.

### CR-07 Checked nonspill / owned pipeline / forward CFG (P3, medium risk)

**Binary hints**: `checked_nonspill.rs`, `checked_nonspill/normalize.rs`, `normalize/compare64.rs`, `normalize/scalar32.rs`, `owned_pipeline.rs`, `owned_pipeline/forward_cfg.rs`.

**Goal**: determine whether these support "no spill after optimization" verification, IR ownership/pipeline analysis, or CFG preconditions. If so, implement them as an optional validation mode and safety net for aggressive scheduling, not as a direct user feature.

**Acceptance**: affects validation mode only, can be disabled, has unit tests, and does not change normal compiler output.

### CR-08 Bounded delayed BO free (P1, medium risk)

**Binary hints**: `PANVK_KBASE_DELAY_FREE`, `PANVK_KBASE_DELAY_FREE_MAX_BYTES`, `PANVK_KBASE_DELAY_FREE_MAX_COUNT`.

**Goal**: check whether the current BO free path synchronously waits for the GPU on the CPU submission thread. If it does, add a delayed-retire queue bounded by bytes and count, reaping safely at sync points.

**Current state**: the fork already has a 14-bucket BO cache (`src/panfrost/lib/kmod/kbase_kmod.c`, `panvk_priv_bo.c`, `PANVK_KBASE_BO_CACHE`). Audit whether it already covers deferred release/reuse before adding another mechanism.

**Implementation direction**:

- On release, enqueue the BO with its timeline/sync point; reap when caps are reached or memory pressure occurs.
- Force-drain on device destroy, process exit, OOM, and fork/teardown; count queue length, bytes, and hits.
- Enable by default only if local measurements show lower CPU submission overhead or allocation jitter; otherwise keep opt-in.

**Acceptance**: 600-second WSI stress, CTS, memory-growth monitoring, and no use-after-free; report CPU submission time and resident memory.

### CR-09 CQS / external-sync queue reuse and fast paths (P2, high risk)

**Binary hints**: `failed to allocate mali_kbase CQS pool page`, `mali_kbase CQS retired page reuse`, `KBASE_IOCTL_KCPU_QUEUE_ENQUEUE failed for external sync`, `panvk_kbase_legacy_sync.c`, `panvk_kbase_sync.c`, `PANVK_KBASE_LOG_SYNCS`, `PANVK_KBASE_LOG_EXTERNAL_SYNCS`, `PANVK_KBASE_MEM_SYNC_LEGACY_TYPE`.

**Goal**: audit overlap between this repository's `panvk_kbase_sync.c` / `panvk_kbase_semaphore.c` / `panvk_kbase_timeline.c` / `panvk_kbase_csf_sync.c` and kbase KCPU/CQS paths. Add only missing pieces: CPU wait/signal queue page reuse, external-sync fast paths, and error propagation/reset handling.

**Notes**: sync bugs cause hangs or GPU loss; priority is below optimizations with clear correctness semantics. Write stress tests before changing implementation.

**Acceptance**: host sync unit tests, on-device fence/semaphore/syncobj stress, CTS, and 600-second WSI tests; logs are env-gated.

### CR-10 Memory groups, TLS/scratch, and cache policies (P2, medium–high risk)

**Binary hints**: `PANVK_KBASE_MEMORY_GROUP_ID`, `PANVK_KBASE_NATIVE_MEMORY_GROUP_ID`, `PANVK_KBASE_MEM_SYNC_LEGACY_TYPE`, `PANVK_KBASE_BO_PAD_PAGES`, `PANVK_KBASE_LAZY_SCRATCH`, `PANVK_KBASE_GLOBAL_TLS_CACHE`, `PANVK_KBASE_TLS_CACHE_MB`, `PANVK_KBASE_TRIM_TLS`, `PANVK_KBASE_G715/G720/G925_BOUNDED_SHARED`, `..._LOCAL_COHERENT`, `..._FP16_RTZ`, `..._MULTI_ENDPOINTS`, `PANVK_KBASE_ENABLE_GPU_UNCACHED`, `PANVK_KBASE_GPU_UNCACHED_SYSTEM`, `PANVK_KBASE_G720_SHAREABLE`.

**Goal**: on top of the existing MediaTek SLC / BO cache / `PANVK_KBASE_MEM_GROUP`, validate generic memory-policy and TLS/scratch lifetime optimizations.

**Implementation direction**: start with generic, portable options (TLS cache size/trim, lazy scratch, bounded shared, local coherent, system uncached policy); measure allocation latency, memory footprint, GPU cache hits, and bandwidth independently. Defer per-GPU options until the CR-14 framework exists. Do not copy GameHub defaults.

**Acceptance**: memory stress, OOM/leak checks, `vkmark` and texture/memory-heavy A/B, CTS pass.

### CR-11 Uniform preamble, FAU, and UBO preload (P1–P2, high risk)

**Binary hints**: GameHub-only path `panfrost/vulkan/csf/panvk_uniform_preamble.h`, `PANVK_UNIFORM_PREAMBLE_DUMP`, many `PANVK_DEBUG_UNIFORM_PREAMBLE_*` diagnostics (check/budget/batch/counters), `schedule_buffer_fau_loads`, `PANVK_PASSGAP_TD0_PRELOAD`, `PANVK_DEBUG_PRELOAD_*`, `PANVK_PASSGAP_UBO_VS_ONLY`.

**Goal**: if profiling shows many draws repeat fixed uniform/FAU data with significant CPU recording or GPU fetch cost, design a unified uniform-preamble mechanism that uploads and reuses common descriptor/uniform data in batches.

**Current state**: the fork already has descriptor preload tracking and FAU push UBO, but no separate uniform preamble. First audit coverage of the existing preload and push-constant/descriptor update paths.

**Implementation direction**:

- Define preamble lifetime and invalidation (push constants, dynamic offsets, buffer binding changes, descriptor updates, bindless, etc.).
- In stats mode, first count repeated uniform bytes and draws per command buffer; then choose batch size and upload policy.
- Keep this decoupled from CR-12 PASSGAP to avoid changing two state-tracking systems at once.

**Acceptance**: repeatable gains in CPU recording time, command-stream size, or GPU frame time; descriptor-update and robustness tests pass; keep off if there is no gain.

### CR-12 PASSGAP / deferred / pipeline-pass batching (P2, medium–high risk)

**Binary hints**: 37 `PANVK_PASSGAP_*` variables (`FS_CENSUS`, `FS_OWNERSHIP`, `DEP_STATS`, `DEFERRED_LEDGER`, `DEFERRED_LIVE`, `VT_HEAP`, `PUBLICATION_CENSUS`, etc.), `PANVK_DEFERRED`, `PANVK_PIPELINE_PASS` / `_DRAWS` / `_WINDOW`, `PANVK_FRAG_PREFIX_DRAWS`, `PANVK_FS_PREPASS_ROBUST_CLONE`, `PANVK_TRACE_EMPTY_PASS`, `PANVK_DEBUG_NO_FPK_VICTIM`, `PANVK_TILER_CHUNK_SIZE` / `MAX_CHUNKS`.

**Goal**: on top of the existing deferred clear / render-pass merge, evaluate further pass-gap elimination, deferred draw batching, empty-pass skipping, and tiler chunk tuning.

**Implementation direction**:

- Start with statistics: per-frame render passes, empty passes, deferred ledger, and attachment usage to identify the real CPU or GPU bottleneck.
- Prefer generic rules (skip empty passes, prune attachmentless passes, safely defer draw batches), each with verifiable state tracking. Keep FPK victim, frag prefix, etc. experimental.
- Do not rewrite the existing deferred path; make small independently switchable changes.

**Acceptance**: fewer draws/passes and better CPU/GPU frame time; renderer tests, CTS, and VVL pass; state-dependency cases (clear/loadOp/storeOp, feedback loops, queries, conditional rendering) do not regress.

### CR-13 AFBC / BC mip caching and packing (P3, medium risk)

**Binary hints**: `PANVK_BC_AFBC_CACHE`, `PANVK_DEBUG_AFBC_*`, `PANVK_D9000_BC12345_COMPACT`, `PANVK_D9000_BC7_MUTABLE_RECOMPRESS`, `PANVK_D9200_BC_AFBC_*` (cache, compact, defer snapshot, mip tail, pack, redecode), `PANVK_G720_BC_AFBC_*`, `PANVK_G925_BC_ALL_MIPS` / `BC_MIP_CACHE` / `BC_MIP_CACHE_STATS`, `PANVK_KBASE_LAZY_BC_AUX`.

**Goal**: on top of the existing GPU compute BC1–BC7 decode, evaluate decoded-result caching, mip handling, AFBC packing/compression, and lazy aux. Mainly consider this for texture-heavy, bandwidth-bound workloads.

**Acceptance**: decoded-pixel regression, memory-bandwidth and footprint measurements, texture-heavy benchmark A/B; do not enable variants on unvalidated SoCs.

### CR-14 Per-GPU/SoC tuning framework and telemetry (P3, medium risk)

**Binary hints**: 17 `PANVK_XRING_*`, 19 `PANVK_D9000_*`, 11 `PANVK_D9200_*`, 6 `PANVK_G715_*`, 9 `PANVK_G720_*`, 6 `PANVK_G925_*`; also `PANVK_GPU_TRACEPOINT`, `PANVK_CS_TRACEBUF_SIZE`, `PANVK_DESC_TRACEBUF_SIZE`, `PANVK_CPU_LEDGER_DIR`, `PANVK_DEBUG_CPU_LEDGER*`, `PANVK_UTRACE_*`, `PANVK_MEMORY_BUDGET_TRACE`.

**Goal**: after CR-01–CR-13 have data, converge genuinely device-specific differences into a capability table in `pan_model` / `panvk_perf_knobs`, and add opt-in CPU/GPU telemetry to help localize bottlenecks.

**Rules**: no device default without measurements on that exact device; follow this repository's variable naming; document applicable GPU, kernel UAPI, and test conditions.

## 5. Suggested order

1. **Phase 0**: CR-01 (stats) + baseline rerun (`PAN_USE_KRAID=0` Bifrost and KRAID).
2. **Phase 1**: CR-02 constants/fusion, CR-03 scheduling, CR-08 delayed free; run a CR-11 data-collection spike in parallel.
3. **Phase 2**: CR-12 PASSGAP/deferred, CR-09 sync, CR-10 memory/TLS, and a CR-06 HSR feasibility spike.
4. **Phase 3**: CR-13 texture caches, CR-14 tuning/telemetry, CR-04 v15, CR-05/CR-07 research items.

After each item: update environment-variable documentation (`ARCHITECTURE*.md`), record behavior changes and driver hashes in `CHANGELOG*.md`, and record test conditions, data, and validation in `STATUS*.md`.

## 6. Validation and A/B protocol

**Build and unit tests** (Debian arm64 or CI):

```bash
./build.sh --profile full --test
meson test -C build/kraid-release --suite pan-kmod-host
./build/kraid-release/src/panfrost/compiler/kraid/kraid_test --skip hw_tests
```

**Quick on-device comparison**:

```bash
vkmark --winsys xcb -p mailbox -s 800x600
PAN_USE_KRAID=0 vkmark --winsys xcb -p mailbox -s 800x600
```

If X11 is unavailable, use the headless winsys if the build supports it; record the actual winsys and ICD every time. A formal comparison includes at least:

- the same device, driver commit, winsys, resolution, present mode, and power/thermal mode;
- at least five runs per side of `vkmark` (7 scenes or fixed scenes): median score and p50/p95 frame time;
- software render/compile time (for example `KRAID_DEBUG=census` shader stats and compile time);
- Bifrost vs KRAID, switch-on vs switch-off, peak memory, and GPU temperature;
- at least one regression result from CTS / VVL / `rt_scene_probe` / 600-second WSI stress.

**PR template**: problem/goal, binary hints, changed files, switch names, test commands, A/B table, risk and rollback. Write "not measured" rather than inferred gains.

## Appendix A: KRAID source files observed in GameHub gen1 but absent here/upstream

Names come from source paths in binary strings (20 unique; hints only, not copyable implementation):

```text
bitview.rs
checked_nonspill.rs
checked_nonspill/normalize.rs
checked_nonspill/normalize/compare64.rs
checked_nonspill/normalize/scalar32.rs
deferred_fused.rs
deferred_position.rs
encode_v15.rs
form_hsr.rs
fs_message_schedule.rs
fs_pressure.rs
lower_v15_flow.rs
opt_fuse_cmp.rs
opt_fuse_clamp.rs
owned_pipeline.rs
owned_pipeline/forward_cfg.rs
pre_ra_schedule.rs
read_physical.rs
reuse_varying.rs
vs_message_schedule.rs
```

## Appendix B: non-KRAID paths observed in GameHub gen1 but absent from this repository's public source

```text
src/panfrost/vulkan/csf/panvk_uniform_preamble.h
src/panfrost/vulkan/panvk_android.c
src/panfrost/vulkan/panvk_bc_gfx.h
src/panfrost/vulkan/panvk_cache_sync.h
src/panfrost/vulkan/panvk_kbase_legacy_sync.c
src/panfrost/vulkan/csf/panvk_vX_cmd_push_constant.c
```

## Appendix C: observed KRAID pass / log fragments

Listed roughly in string proximity order; **this is not guaranteed to be the real execution order**. Use it to compare against the current pass pipeline:

```text
after translation from NIR
remat_constants
widen_alu_ops
legalize_src_swizzles
opt_copy_prop
after comparison fusion
after adjacent varying prefix containment
lower_mkvec_swz
opt_dce
after constant texture handle promotion
lower_small_constants
lower_f32_half_constants
after scalar PKA literal promotion
opt_promote_consts
KRAID_PRE_PRESSURE before= after=
after dead center varying component trim
after nearby scalar literal reuse
lower_copy_with_plain_fs_word_pairs
assign_message_slots
KRAID_BOUNDED_PCF_PAIRS pairs=
schedule_buffer_fau_loads
schedule_fs_messages
schedule_vs_messages
schedule_vs_attributes
lower_v9_pixel_flow
lower_v15_flow
remove_fallthrough_branches
after closed scalar PKA pair staging
KRAID_PRE_RA moved= accepted= baseline= candidate= post_only=
KRAID_PREPASS formed= certified= kills=
KRAID_FS_GATES nir= hash=
KRAID_FS_CENSUS hash= eligible= scheduled= ra32= regs= instructions= messages= waits= bytes=
KRAID_FS_SCHEDULE hash= block=
XRING_IMM_REUSE_NATIVE hash= prepass=
```

Other notable diagnostic / counter names:

```text
KRAID_CMP_FUSION stage= fused=
KRAID_CONST_PROMOTION stage= reserved=
KRAID_TEXTURE_HANDLE_PROMOTION promoted= after=
KRAID_FS_LIVE value= bytes= def_block= last_block= last_ip= class= staging= at_peak=_B=
KRAID_FS_PRESSURE peak_B= block= peak_ever_staging_B=
KRAID_PCF_STAGING_HOLD block=
KRAID_PCF_STAGING_TRIAL block= accepted=
KRAID_PCF_ALLOCATION_FALLBACK registers= tls=
KRAID_PCF_COORD_PAIRS pairs=
KRAID_COORD_PRESSURE_SINK moved=
KRAID_R112_AFFINITY groups= hits=
KRAID_R114_COMPONENT lane_preference=1
KRAID_R115_COMPONENT lane_preference=1
KRAID_R117_FMA overlap=1
KRAID_VS_ATTRIBUTE before=
KRAID_VS_ATTRIBUTE_GATE no_idvs=
KRAID_VS_SCHEDULE moved=
KRAID_HSR
```

## Appendix D: GameHub gen1 environment variables (258, grouped by prefix)

For clean-room comparison and research only. **Do not use these private names directly in this repository.**

| Group | Count |
|---|---:|
| `PANVK_KBASE_*` | 43 |
| `PANVK_XRING_*` | 17 |
| `PANVK_D9000_*` | 19 |
| `PANVK_D9200_*` | 11 |
| `PANVK_G715_*` | 6 |
| `PANVK_G720_*` | 9 |
| `PANVK_G925_*` | 6 |
| `PANVK_DEBUG` / `PANVK_DEBUG_*` | 70 |
| `PANVK_PASSGAP_*` | 37 |
| `PANVK_BC_*` | 7 |
| `PANVK_CSF_*` | 3 |
| Other (including `KRAID_DEBUG`) | 30 |
| **Total** | **258** |

**PANVK_KBASE (43)**

```text
PANVK_KBASE_BO_PAD_PAGES
PANVK_KBASE_D9000_IMPORT_LOCAL
PANVK_KBASE_D9000_LOCAL_COHERENT
PANVK_KBASE_D9000_NATIVE_BC_ONLY
PANVK_KBASE_D9000_SERIAL_DRAW
PANVK_KBASE_DELAY_FREE
PANVK_KBASE_DELAY_FREE_MAX_BYTES
PANVK_KBASE_DELAY_FREE_MAX_COUNT
PANVK_KBASE_DISABLE_R8_SNORM_BLEND_SHADER
PANVK_KBASE_DUMP_CS
PANVK_KBASE_ENABLE_GPU_UNCACHED
PANVK_KBASE_EXPERIMENTAL_CSF1
PANVK_KBASE_G715_BOUNDED_SHARED
PANVK_KBASE_G715_FP16_RTZ
PANVK_KBASE_G715_GLOBAL_TLS_CACHE
PANVK_KBASE_G715_MULTI_ENDPOINTS
PANVK_KBASE_G720_BOUNDED_SHARED
PANVK_KBASE_G720_FP16_RTZ
PANVK_KBASE_G720_LOCAL_COHERENT
PANVK_KBASE_G720_MULTI_ENDPOINTS
PANVK_KBASE_G720_SHAREABLE
PANVK_KBASE_G925_BOUNDED_SHARED
PANVK_KBASE_G925_FP16_RTZ
PANVK_KBASE_G925_LOCAL_COHERENT
PANVK_KBASE_G925_MULTI_ENDPOINTS
PANVK_KBASE_GLOBAL_TLS_CACHE
PANVK_KBASE_GPU_UNCACHED_SYSTEM
PANVK_KBASE_INJECT_INVALID_CS_CSI
PANVK_KBASE_INJECT_ZERO_CALL_CSI
PANVK_KBASE_LAZY_BC_AUX
PANVK_KBASE_LAZY_SCRATCH
PANVK_KBASE_LOG_BO_LIFETIME
PANVK_KBASE_LOG_CSF_IFACE
PANVK_KBASE_LOG_EXTERNAL_SYNCS
PANVK_KBASE_LOG_GROUP
PANVK_KBASE_LOG_MEM_ALLOC
PANVK_KBASE_LOG_MEM_SYNC
PANVK_KBASE_LOG_SYNCS
PANVK_KBASE_MEMORY_GROUP_ID
PANVK_KBASE_MEM_SYNC_LEGACY_TYPE
PANVK_KBASE_NATIVE_MEMORY_GROUP_ID
PANVK_KBASE_TLS_CACHE_MB
PANVK_KBASE_TRIM_TLS
```

**PANVK_XRING (17)**

```text
PANVK_XRING_ATTACHMENT_CACHE_SCOPE
PANVK_XRING_BARRIER_CENSUS_FILE
PANVK_XRING_BARRIER_FOLD_STATS
PANVK_XRING_BUFFER_DISPATCH_PREFLUSH
PANVK_XRING_BUFFER_DISPATCH_STATS
PANVK_XRING_COHERENT_COLOR
PANVK_XRING_COHERENT_DISPATCH_POSTCLEAN
PANVK_XRING_COHERENT_DISPATCH_STATS
PANVK_XRING_COMPACT_CMD
PANVK_XRING_COMPUTE_BARRIER_FOLD
PANVK_XRING_COMPUTE_SYNC
PANVK_XRING_DEFERRED_TLS
PANVK_XRING_ELIDE_UNUSED_MDI_DRAW_ID
PANVK_XRING_META_DISPATCH_PREFLUSH
PANVK_XRING_META_DISPATCH_STATS
PANVK_XRING_ONE_TIME_TESS_RETIRE
PANVK_XRING_TES_LAYER_EXPORT
```

**PANVK_D9000 (19)**

```text
PANVK_D9000_BC12345_COMPACT
PANVK_D9000_BC123_EMULATION_TEST
PANVK_D9000_BC6_UFLOAT_PACKED
PANVK_D9000_BC7_MUTABLE_RECOMPRESS
PANVK_D9000_BC_MEMORY_TRACE
PANVK_D9000_BOUNDED_SHARED
PANVK_D9000_CORE_ID_TLS
PANVK_D9000_DEFERRED_TLS
PANVK_D9000_DEFERRED_TLS_CACHE
PANVK_D9000_DISABLE_DX11_DEFAULTS
PANVK_D9000_DISABLE_MSRTSS
PANVK_D9000_LAZY_SCRATCH
PANVK_D9000_MEMORY_RESERVE_MB
PANVK_D9000_ORDERED_VT_COMPLETION
PANVK_D9000_RE_CULL_SYNC
PANVK_D9000_SERIAL_COMPUTE
PANVK_D9000_TEST_ROBUST2
PANVK_D9000_VIEW_CACHE_TRACE
PANVK_D9000_WAIT_RETIREMENT
```

**PANVK_D9200 (11)**

```text
PANVK_D9200_ATTACHMENT_TRACE
PANVK_D9200_BC7_AFBC_CACHE
PANVK_D9200_BC_AFBC_CACHE
PANVK_D9200_BC_AFBC_COMPACT_MIPS
PANVK_D9200_BC_AFBC_DEFER_SNAPSHOT
PANVK_D9200_BC_AFBC_GPU_UNPACK_TEST
PANVK_D9200_BC_AFBC_INPLACE_TEST
PANVK_D9200_BC_AFBC_MIP_TAIL
PANVK_D9200_BC_AFBC_PACK_STATS
PANVK_D9200_BC_AFBC_PACK_TEST
PANVK_D9200_BC_AFBC_REDECODE
```

**PANVK_G715 (6)**

```text
PANVK_G715_CORE_ID_TLS
PANVK_G715_DEFERRED_TLS
PANVK_G715_DISABLE_MSRTSS
PANVK_G715_MEMORY_RESERVE_MB
PANVK_G715_VIEW_CACHE
PANVK_G715_VIEW_CACHE_TRACE
```

**PANVK_G720 (9)**

```text
PANVK_G720_ARRAY_SELECT
PANVK_G720_BC_AFBC_CACHE
PANVK_G720_BC_AFBC_GPU_UNPACK_TEST
PANVK_G720_BC_AFBC_INPLACE_TEST
PANVK_G720_BC_AFBC_PACK_STATS
PANVK_G720_BC_AFBC_PACK_TEST
PANVK_G720_FLUSH_INDIRECT_FAUS
PANVK_G720_LINKED_CLIP
PANVK_G720_PROCESS_MEMORY_BUDGET
```

**PANVK_G925 (6)**

```text
PANVK_G925_BC_ALL_MIPS
PANVK_G925_BC_MIP_CACHE
PANVK_G925_BC_MIP_CACHE_STATS
PANVK_G925_DISABLE_MSRTSS
PANVK_G925_LINKED_CLIP
PANVK_G925_PRUNE_ATTACHMENTLESS
```

**PANVK_DEBUG (70)**

```text
PANVK_DEBUG
PANVK_DEBUG_AFBC_CRC
PANVK_DEBUG_AFBC_HEADERS
PANVK_DEBUG_AFBC_R32
PANVK_DEBUG_BC_U_INTERLEAVED
PANVK_DEBUG_BUFFER_POINTER
PANVK_DEBUG_BUFFER_POINTER_FAU_SCHEDULE
PANVK_DEBUG_BUFFER_POINTER_GROUPED
PANVK_DEBUG_BUFFER_POINTER_LOCAL
PANVK_DEBUG_BUFFER_POINTER_WHOLE
PANVK_DEBUG_CACHE_PROVENANCE
PANVK_DEBUG_CLOCK_DIAG
PANVK_DEBUG_CPU_LEDGER
PANVK_DEBUG_CPU_LEDGER_RUSAGE
PANVK_DEBUG_CRC_DIAG
PANVK_DEBUG_EXEC_PAGE_BACKING
PANVK_DEBUG_GEOMETRY_BUFFER_256K
PANVK_DEBUG_KBASE_UNUSED_WAIT_SPACE
PANVK_DEBUG_NO_FPK_VICTIM
PANVK_DEBUG_NO_TEXEL_INTERLEAVE
PANVK_DEBUG_P9_SEGMENT
PANVK_DEBUG_PIXEL_DIAG
PANVK_DEBUG_PRELOAD_BATCH
PANVK_DEBUG_PRELOAD_DIAG
PANVK_DEBUG_PROMOTE_CONSTS
PANVK_DEBUG_SCOPED_NO_FPK_VICTIM
PANVK_DEBUG_SEGMENT_CLEAN_ONLY
PANVK_DEBUG_SHADER_CACHE_SALT
PANVK_DEBUG_SPATIAL_CUT
PANVK_DEBUG_SPATIAL_FINE
PANVK_DEBUG_SPATIAL_FOCUS
PANVK_DEBUG_SPATIAL_GROUP_RETIRE
PANVK_DEBUG_SPATIAL_GROUP_STAMPS
PANVK_DEBUG_SPATIAL_ISSUE_PROBE
PANVK_DEBUG_SPATIAL_OVERLAP
PANVK_DEBUG_SPATIAL_QUADRANTS
PANVK_DEBUG_SPATIAL_REVERSE
PANVK_DEBUG_SPATIAL_SPLIT
PANVK_DEBUG_STRUCTURED_VERTEX
PANVK_DEBUG_TEM_BIT11_OFF
PANVK_DEBUG_TEM_KEEP_BIT11
PANVK_DEBUG_TEM_SCOPE
PANVK_DEBUG_TILER_INITIAL_CHUNKS
PANVK_DEBUG_TILER_LARGE_CHUNKS
PANVK_DEBUG_TYPED_DATA_DEPENDENCE
PANVK_DEBUG_TYPED_DATA_DEPENDENCE_MASK
PANVK_DEBUG_TYPED_PRODUCER_WITNESS
PANVK_DEBUG_TYPED_PRODUCER_WITNESS_SEED
PANVK_DEBUG_TYPED_UNIFORM_ROUTE_DIAG
PANVK_DEBUG_UNIFORM_PREAMBLE
PANVK_DEBUG_UNIFORM_PREAMBLE_ADMISSION_BUDGET
PANVK_DEBUG_UNIFORM_PREAMBLE_BATCH
PANVK_DEBUG_UNIFORM_PREAMBLE_BATCH_COUNTER_WITNESS
PANVK_DEBUG_UNIFORM_PREAMBLE_CHECKED_NONSPILL
PANVK_DEBUG_UNIFORM_PREAMBLE_CHECKED_RESULT
PANVK_DEBUG_UNIFORM_PREAMBLE_COMPUTE
PANVK_DEBUG_UNIFORM_PREAMBLE_COUNT_COLOR
PANVK_DEBUG_UNIFORM_PREAMBLE_COUNT_TWO
PANVK_DEBUG_UNIFORM_PREAMBLE_EXECUTE
PANVK_DEBUG_UNIFORM_PREAMBLE_IMMEDIATE
PANVK_DEBUG_UNIFORM_PREAMBLE_INPUT_CENSUS
PANVK_DEBUG_UNIFORM_PREAMBLE_NO_COUNTER
PANVK_DEBUG_UNIFORM_PREAMBLE_NO_VT_JOIN
PANVK_DEBUG_UNIFORM_PREAMBLE_PACKED_SOURCE
PANVK_DEBUG_UNIFORM_PREAMBLE_REPEAT
PANVK_DEBUG_UNIFORM_PREAMBLE_SCALAR_DIAGNOSTIC
PANVK_DEBUG_UNIFORM_PREAMBLE_SHARED
PANVK_DEBUG_UNIFORM_PREAMBLE_SOURCE_SELECTOR
PANVK_DEBUG_VARY_DIAG
PANVK_DEBUG_VERTEX_LAYOUT_PATH
```

**PANVK_PASSGAP (37)**

```text
PANVK_PASSGAP_API_PUBLIC_LAYOUT
PANVK_PASSGAP_API_SPIRV_DIR
PANVK_PASSGAP_API_SPIRV_NATIVE_TARGET
PANVK_PASSGAP_API_SPIRV_TARGET
PANVK_PASSGAP_BUFFER_POINTER_CENSUS
PANVK_PASSGAP_BUFFER_POINTER_DUMP
PANVK_PASSGAP_BUFFER_POINTER_FAU_CENSUS
PANVK_PASSGAP_COMPUTE_DUMP
PANVK_PASSGAP_CS_CENSUS
PANVK_PASSGAP_DEFERRED_CENSUS
PANVK_PASSGAP_DEFERRED_DIAG
PANVK_PASSGAP_DEFERRED_LEDGER
PANVK_PASSGAP_DEFERRED_LEDGER_DRAWS_ONLY
PANVK_PASSGAP_DEFERRED_LIVE
PANVK_PASSGAP_DEFERRED_NOFUSED
PANVK_PASSGAP_DEFERRED_RUNTIME
PANVK_PASSGAP_DEFERRED_STRIP
PANVK_PASSGAP_DEP_STATS
PANVK_PASSGAP_FS_CENSUS
PANVK_PASSGAP_FS_OWNERSHIP
PANVK_PASSGAP_FS_OWNERSHIP_DUMP
PANVK_PASSGAP_GEOMETRY_CENSUS
PANVK_PASSGAP_NATIVE_CENSUS
PANVK_PASSGAP_PUBLICATION_CENSUS
PANVK_PASSGAP_SURFACE_CENSUS
PANVK_PASSGAP_TD0_PRELOAD
PANVK_PASSGAP_TD0_RECTS
PANVK_PASSGAP_TEXTURE_CENSUS
PANVK_PASSGAP_TRACE
PANVK_PASSGAP_UBO_VS_ONLY
PANVK_PASSGAP_VS_BIND
PANVK_PASSGAP_VS_DUMP
PANVK_PASSGAP_VS_DUMP_DIR
PANVK_PASSGAP_VT_HEAP
PANVK_PASSGAP_VT_RETIRE
PANVK_PASSGAP_VT_SCOPE
PANVK_PASSGAP_VT_TIMING
```

**PANVK_BC (7)**

```text
PANVK_BC_AFBC_CACHE
PANVK_BC_AFBC_CACHE_STATS
PANVK_BC_AFRC
PANVK_BC_AUX_LINEAR
PANVK_BC_GFX
PANVK_BC_MEMORY_TRACE
PANVK_BC_STATS
```

**PANVK_CSF (3)**

```text
PANVK_CSF_CORE_ID_TLS
PANVK_CSF_GLOBAL_TLS_CACHE
PANVK_CSF_TLS_CACHE_MB
```

**OTHER (30)**

```text
KRAID_DEBUG
PANVK_BIG_BO_POOL_MAX_BYTES
PANVK_CPU_LEDGER_DIR
PANVK_CS_TRACEBUF_SIZE
PANVK_DEFERRED
PANVK_DESC_TRACEBUF_SIZE
PANVK_FORCE_BC_EMULATION
PANVK_FORCE_NATIVE_BC
PANVK_FRAG_PREFIX_DRAWS
PANVK_FS_CACHE_PROOF
PANVK_FS_PREPASS_ROBUST_CLONE
PANVK_GPU_TRACEPOINT
PANVK_MALI_KBASE_DEV
PANVK_MEMORY_BUDGET_TRACE
PANVK_MEMORY_RESERVE_MB
PANVK_NATIVE_STORAGE_DIAG
PANVK_PIPELINE_PASS
PANVK_PIPELINE_PASS_DRAWS
PANVK_PIPELINE_PASS_WINDOW
PANVK_TEST_DISABLE_GPL
PANVK_TEST_TESSELLATION
PANVK_TILER_CHUNK_SIZE
PANVK_TILER_MAX_CHUNKS
PANVK_TRACE_EMPTY_PASS
PANVK_UNIFORM_PREAMBLE_DUMP
PANVK_UTRACE_CLONE_MEM_SIZE
PANVK_UTRACE_WORK_ONLY
PANVK_V12_ENABLE_EDS3
PANVK_V12_ENABLE_GPL
PANVK_V12_TILER_INITIAL_CHUNKS
```

