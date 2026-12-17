[Project overview](../../README.md) | [简体中文](STATUS.zh-CN.md) | [Index](README.md) | [Branches](BRANCHES.md) | [Architecture](ARCHITECTURE.md) | [Development](DEVELOPMENT.md) | [Status](STATUS.md) | [Changelog](CHANGELOG.md) | [Roadmap](ROADMAP.md) | [Termux](TERMUX.md) | [Licensing](LICENSING.md)

# Current status

Last updated: 2026-12-18. The current release is [kbase-20261208](https://github.com/Alhkxsj/mesa/releases/tag/kbase-20261208). Release history, the driver hash chain and older measurements are in [CHANGELOG.md](CHANGELOG.md).

## Release

| Item | Value |
|---|---|
| Release | `kbase-20261208` (tag points to the Debian package source), assets updated 2026-12-18 |
| Debian 13 arm64 | package `20261218-2`, source tag `kbase-20261208` |
| Termux aarch64 | package `termux20261218.7`, source `termux` branch at the release commit, built by GitHub Actions |
| Kernel UAPI | 1.12–1.38; hardware validation covers 1.18–1.30 on Mali-G925 and Mali-G720; 1.12–1.17 and 1.35–1.38 are source- and host-mock-tested only |
| Vulkan / OpenGL | Vulkan 1.4.0, 196 device extensions; Zink OpenGL 4.6 / GLES 3.2; native Panfrost OpenGL 3.3 / GLES 3.1 |

The release page contains the package files and `SHA256SUMS.txt`. Package checksums and the exact source commits are published there and are not repeated in this file: the Debian package embeds this documentation, so a checksum table would no longer match the package that contains it.

## Validation for the current release

- Host unit tests: `pan-kmod-host` 87/87 and `panfrost` 12/12 pass.
- Mali-G925 MC12 (UAPI 1.30): with the Debian package and KRAID enabled, `vkcube` and `rt_scene_probe` pass. The driver reports `Mesa 26.3.0-devel (git-3574de86bd)`. The tests ran on `20261218-1`; `20261218-2` carries the same driver binary (`14226899…`) and only updates the bundled documentation.
- `vkmark` was not re-run for these packages. On the test host, `vkmark` fails to create a Vulkan instance with `ErrorExtensionNotPresent` even with the previously installed ICD, so no controlled A/B result is recorded.
- Termux: the CI build of `termux20261218.7` completed. Its driver source is unchanged from `termux20261217.6`; the profile now exports `PANVK_KBASE_POWERD`. It was not separately tested on hardware. The previous Bionic package (`termux20261217.5`) passed the 7-scene `vkmark` run and the host tests on Mali-G925.
- UAPI 1.12–1.17 (Pixel 7, Mali-G710) and 1.35–1.38 (Mali-G1, Pixel 9 Mali-G715) are covered by host-mock tests only. They have not been run on hardware.
- Mali-G720 is runtime-compatible on `main` (UAPI 1.21). The full CTS, ray-tracing and `panvk-kbase-powerd` matrix has not been run on G720.

## Historical measurements

The following results were recorded on earlier builds. They are reference data and have not been re-run for the 2026-12-18 packages.

- `20261207-1`: Fast CTS 411/411; 7-scene headless `vkmark` (800×600, `auto`) 23,252 median of five runs; `rt_scene_probe` (1280×720×30) 155.64 FPS / 345.35 MRays/s at `auto` and 212.71 FPS / 471.98 MRays/s at `max`; Zink `glmark2` (33 scenes, 1280×720) 12,468; Godot 4.7 TPS Demo 27.81 FPS.
- `20261208-1`: 13-scene headless `vkmark` (800×600, `auto`) 19,399 with Bifrost and 21,177 with KRAID; `rt_scene_probe` (1280×720×30) 177.68 FPS with Bifrost and 193.72 FPS with KRAID; KRAID-vs-Bifrost differential CTS 657/657.
- The full 43-suite CTS (10,378 pass), 1,600-round pixel regression and 600 s X11 DRI3 run were completed on older baselines. See [CHANGELOG.md](CHANGELOG.md) for the release notes.

## Open gaps

1. Run the full CTS, ray-tracing and `panvk-kbase-powerd` matrix on Mali-G720.
2. Validate UAPI 1.12–1.17 and 1.35–1.38 on hardware (Pixel 7 Mali-G710, Mali-G1 and Pixel 9 Mali-G715), and validate the Mali-G610/G615 paths at 1.18–1.21.
3. Validate the merged Termux package on hardware and add a current `vkmark` A/B once the test host's Vulkan instance issue is resolved.
4. Keep `panfrost-9300` and `dimensity-9300` synced with `main` as needed.
5. See [ROADMAP.md](ROADMAP.md) for feature work.

## Known limitations

- Hardware ray tracing is not available; ray tracing is implemented with compute shaders.
- Sparse binding, residency and fixed GPU VA allocations are not exposed by MediaTek `mali_kbase` 1.30.
- `smoothLines`, `stippled*Lines`, `shaderFloat64` and `protectedMemory` are unavailable on the hardware or from a non-TEE Linux chroot.
- `vertexPipelineStoresAndAtomics` remains opt-in because of TILER_OOM retry behavior on Mali-G925.
