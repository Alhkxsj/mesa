[English](STATUS.md) | [简体中文](STATUS.zh-CN.md) | [Index](README.md) | [Branches](BRANCHES.md) | [Architecture](ARCHITECTURE.md) | [Development](DEVELOPMENT.md) | [Status](STATUS.md) | [Changelog](CHANGELOG.md) | [Roadmap](ROADMAP.md) | [Licensing](LICENSING.md)

# Current Status, Verified Numbers & Feature Coverage

Historical release notes and the full SHA-256 replacement chain are in [CHANGELOG.md](CHANGELOG.md). This page tracks the currently installed release, `main` HEAD changes, key benchmark numbers, and Vulkan 1.4 coverage.

---

## 1. Current Release State

### 1.1 Installed System Package (`20261208-1`)

| Item | Value |
|---|---|
| Debian packages | `mesa-panvk-kbase 26.3.0~devel+kbase20261208-1` + `mesa-panfrost-gl-kbase 26.3.0~devel+kbase20261208-1` (`arm64`, both `hold ok installed`, built via `./build.sh --deb-full-only` from `18bb4a0`) |
| APT pin | `apt-mark hold mesa-panvk-kbase mesa-panfrost-gl-kbase` + `/etc/apt/preferences.d/99-pin-panvk-kbase` |
| Release driver (`-O3` + KRAID, stripped) | `857c8d7bbb3f47c471f5e75092406403e761647a83b8804fa38c2125ba11f9d7` (27,696,704 B) |
| Power arbiter (`panvk-kbase-powerd`) | `8862053af80fb20d150f594518b0ee52a6bdc9ce2025cf3db022644adebd3ce1` (89,208 B) |
| Matching Gallium Panfrost + Zink / EGL / GLX / GBM (`-O3` + KRAID, stripped) | `libgallium-26.3.0-devel.so` (`c8c2a199…`, 33,777,792 B), `dri/libdril_dri.so` (`161f66ba…`, with `panfrost_dri.so` & `zink_dri.so` symlinks), `libEGL_mesa.so.0.0.0` (`6026760c…`), `libGLX_mesa.so.0.0.0` (`a6fcf20c…`), `libgbm.so.1.0.0` (`269c53df…`) |
| Frozen baseline (never overwritten) | `f111a22abf1886749ddfa12c807df958e72dbf41553c2711d105ab41499a0895` (`$WORKSPACE/mesa-port-backups/release/frozen/`) |

### 1.2 Changes Since `20261207-1` (Shipped in `20261208-1`)

1. **Full-stack `panfrost-g925-gl` merged into `main`**: Brings opt-in native Gallium Panfrost OpenGL/GLES (`MESA_LOADER_DRIVER_OVERRIDE=panfrost`, `PAN_MESA_DEBUG=gl3`), KRAID `force_half_regs`, `./build.sh --profile full`, and CI `full-o3` packaging onto `main` alongside PanVK Vulkan 1.4 and default Zink OpenGL 4.6 / GLES 3.2.
2. **6 CTS-verified driver & KRAID fixes (`eb1a07b..18bb4a0`)**: `gs_compact` OOB load guard (`geometry_shader.*` 133/133), `fn_set_fbds_provoking_vertex` FRAGMENT dump region (`blend_equation_advanced.*` 88/88), KRAID `legalize_message()` FAU limits (`texture_view.view_sampling`), TES CS execution under `rasterizerDiscardEnable` (`loadStoreTES`), `VT -> COMPUTE` barrier & TCS/TES/GS stage mapping (`gpu_shader5.*` 22/22, `texture_view.*` 7/7), and Zink 16K 3D/cube/array clamp (`direct_state_access.framebuffers_texture_layer_attachment`).
3. **System-installed verification (no `LD_LIBRARY_PATH` / ICD overrides)**: `pan-kmod-host` + `panfrost` unit tests 99/99 PASS; `vulkaninfo` Mali-G925 Vulkan 1.4 (`f97d263`, 64-bit timeline `device_host` 331/331 PASS); `eglinfo` Zink GL 4.6 / GLES 3.2 & native Panfrost GL 3.3 (205 exts, incl. all GL 4.2/4.4 features; capped at GL 3.3/GLES 3.1 only by missing compute GS/Tess) / GLES 3.1; full 13-scene headless `vkmark` (800×600, `auto`): Bifrost **19,399** / KRAID **21,177** (+9.2%, `cube` 32,003 FPS, `effect2d blur` +19.6%); `rt_scene_probe` (1280×720×30): Bifrost **177.68 FPS / 394.24 MRays/s** vs KRAID **193.72 FPS / 429.84 MRays/s** (+9.0%, 2.17× faster BLAS build, bit-exact parity); full-stack KRAID vs Bifrost differential CTS **657/657 PASS, 0 diffs, 0 GPU faults** — KRAID enabled by default in `/etc/profile.d/panvk-kbase.sh` (`PAN_USE_KRAID=all`, fallback `PAN_USE_KRAID=none`).

---

## 2. Verified On-Device Numbers (Mali-G925 MC12, Dimensity 9400+)

Power profile (`auto` / `balanced` / `max`) is noted for each result; do not compare numbers across different profiles directly.

### 2.1 `20261207-1` Installed Acceptance (`run-acceptance.sh --fast`, default `auto`)

| Check | Result | Notes |
|---|---|---|
| Vulkan capability & rollback | Vulkan 1.4 · 195 device extensions (`1.4 → 1.0` PASS) | `conformanceVersion = 0.0.0.0` |
| Host & compiler unit tests | `pan-kmod-host` 87/87, `bifrost_tests`, `valhall_tests`, `cs_builder_tests`, `panvk symbols check` 4/4, `kraid_test --skip hw_tests` 36/36 | 0 Fail |
| Dual-queue timestamps / Cached BO | 64/64 PASS (`failures=0/7`), Cached BO `mismatches=0` | `submit_us_p50 = 10.46 µs` |
| `dvfs_ddr_probe.sh` (6 phases) | PASS (incl. client & arbiter `SIGKILL` recovery) | Pins `max` profile; one anti-clobber jitter on a cold first run, 3/4 subsequent runs clean |
| Khronos Fast CTS | **411 / 411 PASS** (`Fail=0`, all `pa > 0`) | BC1–7, Batch 1–3, KRAID |
| Headless `vkmark` (7-scene, 800×600) | **23,252** median of 5 runs (23,025 / 23,140 / 23,761 / 23,252 / 23,441; `20261206-9`: 23,324) | `auto` profile |
| GPU ray tracing (`rt_scene_probe`, 1280×720×30) | Bifrost **155.64 FPS / 345.35 MRays/s**, KRAID **152.65 FPS / 338.71 MRays/s**, pixel parity `max_abs_diff=0`, VVL 0 errors | `auto` profile (local `max` numbers in §2.2) |
| X11 lifecycle & 15s capture | `DEVICE_LEAK fd_delta=0`, `SWAPCHAIN_LEAK fd_delta=0`, `RESIZE 0/20` | 484 frames / 450 captured, 0 drops |
| Zink `glmark2` (33-scene, 1280×720) | **12,468** (`build:use-vbo=true` 20,113, `shadow` 6,365, `buffer:map` 1,988, `buffer:subdata` 1,629) | `DISPLAY=:1`, `libgallium` `e60d2430…`; not re-run on `20261207-1` (Zink unchanged since `20261206-9`) |
| Godot 4.7 Forward+ TPS Demo (1080p) | **27.81 FPS** / CPU `3.40 ms` / `1,287.4 MB` VRAM (`20261206-5/6`, vs `20261206-2` `24.52 FPS / 4.50 ms / 1,340.5 MB`) | `balanced` profile (1,170 MHz knee); not re-run on `20261207-1` |

### 2.2 `20261207-1` Ray Tracing at `max` Profile (BVH4 + HPLOC + BLAS Refit)

| Check | Result | Notes |
|---|---|---|
| Khronos RT CTS (`dEQP-VK.ray_query.*`) | **882 / 882 supported PASS (0 Fail)** | KRAID **549/549** + Bifrost C **333/333** |
| `rt_scene_probe` (1280×720×60, `max`) | **212.71 FPS / 471.98 MRays/s**, VVL 0 errors, compacted BLAS `53,312 B` | Bit-exact vs BVH2 and Bifrost/KRAID |
| 32,768-tri deforming-mesh BLAS Refit | `updateScratchSize`: `4.38 MiB → 85.4 KiB` (**52.5×**); Refit: `2.50 ms → 0.44–0.48 ms` (**5.2×–5.7×**); Trace: `114.78 → 119.58 MRays/s` (**+4.2%**) | `max` profile, VVL 0 errors, exact hit parity |

### 2.3 Full Soak Reference

Full 43-suite CTS (`10,378 Pass / 0 Fail`), 1,600-round A–E pixel regression (`1,600/1,600`), and 600s X11 DRI3 capture (`17,965` GPU readbacks / `18,074` captures, 0 drops) were verified on baseline releases (`adf672c6` / `20261202-13`), with `--fast` regression run on every subsequent release.

---

## 3. Vulkan 1.4 & OpenGL Coverage

- **Vulkan**: **1.4.0**, **17** instance extensions, **195** device extensions on `main` (non-conformant `0.0.0.0`).
- **OpenGL / GLES (Zink)**: **OpenGL 4.6** (Core + Compat, GLSL 4.60) and **OpenGL ES 3.2** (GLSL ES 3.20) with S3TC/RGTC/BPTC, `GL_KHR_shader_subgroup`, `GL_EXT_depth_bounds_test`, full EDS3 + GPL fast-linking, zero base-requirement warnings.
- **Vulkan 1.1–1.4 promoted extensions**: 85 / 86 (only `VK_EXT_pipeline_protected_access` missing due to TEE).
- **Default-off core features**:
  - Hardware missing (5): `shaderFloat64`, `smoothLines`, `stippled*Lines` ×3.
  - Kernel (`mali_kbase` 1.30) missing (11): Sparse Binding & Residency (10), `bufferDeviceAddressCaptureReplay` (1).
  - Environment N/A (3): `protectedMemory`, `pipelineProtectedAccess`, `bufferDeviceAddressMultiDevice`.
  - Hardware retry boundary, opt-in (1): `vertexPipelineStoresAndAtomics`.

---

## 4. Open Gaps

1. `vertexPipelineStoresAndAtomics` remains opt-in (`PANVK_KBASE_EXPERIMENT=vertexPipelineStoresAndAtomics`) due to rare 256-vertex-group retries on Mali-G925.
2. Mali-G720 (Dimensity 9300+ / r44) has not yet run the full Batch 1–3 / BVH4 RT / `powerd` scorecard on `main`.
3. `termux` branch (`6ef838e`) has not yet been rebased onto `main` HEAD.
4. See [ROADMAP.md](ROADMAP.md) for remaining items.
