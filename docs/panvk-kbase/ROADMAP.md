[English](ROADMAP.md) | [简体中文](ROADMAP.zh-CN.md) | [Index](README.md) | [Branches](BRANCHES.md) | [Architecture](ARCHITECTURE.md) | [Development](DEVELOPMENT.md) | [Status](STATUS.md) | [Changelog](CHANGELOG.md) | [Roadmap](ROADMAP.md) | [Termux](TERMUX.md) | [Licensing](LICENSING.md)

# Roadmap

This page lists open work and the main differences from upstream Mesa. Completed changes are in [CHANGELOG.md](CHANGELOG.md); validation results are in [STATUS.md](STATUS.md).

## Open work

| Area | Current state | Next step |
|---|---|---|
| Additional GPU/UAPI paths | G1 (1.36/1.38), G715 (1.18/1.38), G710 (1.14/1.18), G610 (1.18) and G615 (1.20–1.21) paths are implemented but only source- and host-mock-tested | Validate on hardware and record the results in STATUS |
| Mali-G720 validation | Runtime-compatible on `main` (UAPI 1.21); full test matrix not run | Run CTS, ray tracing, `panvk-kbase-powerd`, WSI and Zink tests on G720 |
| Termux validation | Current package is `termux20261218.7`; its profile enables `panvk-kbase-powerd` and its driver source is unchanged from `termux20261217.6`. The `termux20261217.5` package passed vkmark on G925 | Re-run hardware tests on the current package and on other SoCs |
| Controlled performance measurement | The latest `vkmark` A/B predates the current package; the test host's `vkmark` currently fails with `ErrorExtensionNotPresent` | Re-run with a working Vulkan instance and record the build and version |
| Branch synchronization | `panfrost-9300` last merged `main` at `8a8f36e`; `dimensity-9300` at `29e76a4` | Merge `main` into these branches as needed |
| `vertexPipelineStoresAndAtomics` | Opt-in because of `TILER_OOM` retry behavior on Mali-G925 | Check whether tiler-heap or scheduler changes can make the default safe |
| Native Panfrost OpenGL | `main` provides OpenGL 3.3 / GLES 3.1; `panfrost-9300` provides OpenGL 4.6 on Mali-G720 | Port low-risk extensions only; compute GS/Tess is not planned |
| Application compatibility | BC1–BC7 decode and compute ray tracing are available; DXVK, Box64/Wine and emulator coverage is limited | Test more applications and record failures |
| Ray tracing | Compute BVH4 path, including HPLOC and BLAS refit | Evaluate `VK_KHR_ray_tracing_pipeline`; hardware RTU work is blocked until Arm publishes the ISA and BVH formats |
| Sparse binding and fixed GPU VA | Not supported by MediaTek `mali_kbase` 1.30 | Revisit if a kernel exposes the required ioctls |
| Anland Wayland bridge | Zero-copy path works; desktop compositor work is paused | Submit the Anland changes upstream; test KWin resize/rotation if compositor work resumes |

## Implementation milestones

The entries below record implemented work. They are not a validation claim for the current release; see [STATUS.md](STATUS.md).

- UAPI 1.12–1.38 support, including the 1.35 CS_USER offsets, UAPI-dependent CSG layout fallbacks and MediaTek PBHA fallbacks (`3574de8`).
- Termux branch merged with `main` and moved to the CI-built `.deb` (`3119e5c`, `29c9e79`).
- The 2026-12-09 to 2026-12-15 `main` series, including multi-SoC and WSI work, 2-queue pure-graphics submission, deferred clear and render-pass merging, KRAID and Zink hot-path changes, and the `-23` to `-25` performance items.
- Vulkan 1.4 support with 196 device extensions, Batch 1–3, compute ray tracing with BVH4/HPLOC/refit, GPU compute BC1–BC7 decode, native ASTC 3D, VRS and DVS.
- KRAID as the default compiler for CSF Valhall in KRAID-enabled builds and the Debian package profile, the 14-bucket BO cache, MediaTek SLC, and the `panvk-kbase-powerd` DVFS/thermal arbiter.
- The 2026-12-08 cross-driver audit items are implemented in `main`; details and measurements are in the commit history and [CHANGELOG.md](CHANGELOG.md).
- `panfrost-g925-gl` merged into `main` and retired.

## Differences from upstream Mesa

- Fork base: upstream Mesa `e54b94fd` (2026-10-14, `26.3.0-devel`). Selected upstream changes through `be9c2e25` (2026-12-02), including KRAID, were backported to `main`.
- Fork-only code:
  1. The `mali_kbase` CSF backend, 14-bucket BO cache, MediaTek SLC binding and `panvk-kbase-powerd`.
  2. Default-on GS/TES, 4-stream XFB, `multiViewport`, `shaderCullDistance`, `fillModeNonSolid`, compute BC1–BC7 decode, and the BVH4/HPLOC/Refit compute ray-tracing path.
  3. DRM-less Wayland/X11 EGL `kopper` zero-copy, scoped X11 `IMMEDIATE`, and the Zink hot-path changes.
- Changes to Mesa's WSI, EGL, Zink, PanVK command-recording and KRAID hot paths are the most likely source of merge conflicts when updating from upstream.
