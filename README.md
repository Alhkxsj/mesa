# Mesa PanVK and Panfrost on `mali_kbase`

[简体中文](docs/panvk-kbase/README.zh-CN.md) | [Documentation](docs/panvk-kbase/README.md) | [Branches](docs/panvk-kbase/BRANCHES.md) | [Architecture](docs/panvk-kbase/ARCHITECTURE.md) | [Development](docs/panvk-kbase/DEVELOPMENT.md) | [Status](docs/panvk-kbase/STATUS.md) | [Changelog](docs/panvk-kbase/CHANGELOG.md) | [Roadmap](docs/panvk-kbase/ROADMAP.md) | [Termux](docs/panvk-kbase/TERMUX.md) | [Licensing](docs/panvk-kbase/LICENSING.md)

This is an independent fork of Mesa 26.3.0-devel. It adds a `mali_kbase` CSF backend to PanVK, Zink and the native Gallium Panfrost driver, so they can run on Arm's vendor kernel driver (`/dev/mali0`) without the `panthor` DRM driver. The fork targets Debian 13 arm64 (chroot or container) and Termux (Bionic).

The fork is not affiliated with Mesa, Arm, MediaTek or Khronos. It reports `conformanceVersion = 0.0.0.0` and is not Khronos-conformant. Do not report issues found in this fork to Mesa upstream.

## Current release

The current release is [kbase-20261208](https://github.com/Alhkxsj/mesa/releases/tag/kbase-20261208), updated on 2026-12-18. The release page has the packages, SHA-256 checksums, exact source commits and the full GPU/UAPI support table.

- Debian 13 arm64: package `20261218-2`, built from the `kbase-20261208` tag on `main`.
- Termux aarch64: package `termux20261218.7`, built by CI from the `termux` branch.

The `kbase-20261208` tag points to the Debian package source commit. The release page lists the exact commits for both packages.

Kernel UAPI support is 1.12–1.38. UAPI 1.18–1.30 has hardware validation on Mali-G925 and Mali-G720. UAPI 1.12–1.17 (Pixel 7, Mali-G710) and 1.35–1.38 (Mali-G1, Pixel 9 Mali-G715) are implemented from vendor kernel headers and covered by host-mock tests, but have not been verified on hardware. UAPI 1.6–1.11 is outside the supported range; the 1.6 CSG-create layout is kept only as a fallback.

## Hardware and maintainers

| Target | Maintainer | Branches | GPU / SoC | Kernel | Cumulative validation |
|---|---|---|---|---|---|
| Primary | [@Alhkxsj](https://github.com/Alhkxsj) | `main`, `termux` | Mali-G925 MC12 (Dimensity 9400+ / MT6991) | `mali_kbase` r49p1 (UAPI 1.30) | CTS, VVL, ray tracing, Zink, native Panfrost, DVFS and WSI |
| Supported | [@fengyun-shaohua](https://github.com/fengyun-shaohua) | `panfrost-9300`, `dimensity-9300`; G720 fixes are in `main` | Mali-G720 MC12 (Dimensity 9300+ / MT6989) | `mali_kbase` r44 (UAPI 1.21) | Runtime support on `main`; the full G720 test matrix has not been completed |

Cumulative validation covers all releases; see [STATUS.md](docs/panvk-kbase/STATUS.md) for the current release.

Additional UAPI and GPU paths for Mali-G1, Mali-G715/G615, Mali-G710/G610 are implemented but have not been validated on hardware in this fork.

## Implemented

PanVK exposes Vulkan 1.4 with 196 device extensions and provides API version fallback from 1.4 to 1.0 for debugging. Zink provides OpenGL 4.6 and GLES 3.2. The native Gallium Panfrost driver provides OpenGL 3.3 / GLES 3.1 and is enabled with `MESA_LOADER_DRIVER_OVERRIDE=panfrost`.

Two Valhall compilers are included: Bifrost C and KRAID Rust. KRAID is the default for CSF Valhall (arch >= 10) when it is built in, as in `--profile full` and `--deb-full`. The Debian package profile also sets `PAN_USE_KRAID=all`; the Termux profile uses the driver default. Set `PAN_USE_KRAID=0` to force Bifrost. Ray tracing uses compute shaders (4-wide BVH4, HPLOC, 64-bit Morton and bottom-up BLAS refit) and does not use the hardware ray-tracing unit.

Valhall-specific support includes native ASTC 3D, hardware VRS, DVS, HSR prepass, 4-stream GS/XFB, multiview GS/TES, patch-list restart and GPU compute BC1–BC7 decoding. Platform support includes MediaTek SLC, the kbase 14-bucket BO cache, `panvk-kbase-powerd` DVFS/thermal arbitration, X11 DRI3 and DRM-less Wayland.

## Known limitations

- Mali-G720 is runtime-compatible on `main`, but it has not been through the full CTS, ray-tracing and `panvk-kbase-powerd` test matrix.
- Hardware ray tracing is not available: Arm has not published Valhall or 5th-generation RTU ISA encodings or hardware BVH formats. Ray tracing runs on compute shaders.
- Sparse binding and capture/replay are not exposed: MediaTek `mali_kbase` 1.30 rejects 0-handle alias holes (`ENOMEM`) and fixed GPU VA allocations (`EINVAL`).
- `smoothLines`, `stippled*Lines`, `shaderFloat64` and `protectedMemory` are unavailable on the hardware or from a non-TEE Linux chroot.
- `vertexPipelineStoresAndAtomics` is opt-in. Mali-G925 can hit `TILER_OOM` retries at 256-vertex-group boundaries; set `PANVK_KBASE_EXPERIMENT=vertexPipelineStoresAndAtomics` to enable it.

## Branches

[BRANCHES.md](docs/panvk-kbase/BRANCHES.md) describes branch selection, tags and sync rules.

- `main`: Debian/glibc full-stack branch and primary development branch.
- `termux`: native Termux (Bionic) branch. It tracks `main` and keeps the Bionic changes. The current release's Termux package is built from this branch. See [TERMUX.md](docs/panvk-kbase/TERMUX.md).
- `panfrost-9300`: native Gallium Panfrost OpenGL 4.6 on Mali-G720. Its last merge from `main` is `8a8f36e` (2026-12-07), so it does not include the 2026-12-09 to 2026-12-18 changes.
- `dimensity-9300`: G720 PanVK bring-up and 9300-specific experiment flags. Its last merge from `main` is `29e76a4` (2026-12-09).

The former `panfrost-g925-gl` branch was merged into `main` and deleted.

## Build and install

Prebuilt packages are available on the release page. To build locally on Debian 13 arm64:

```bash
# Check build dependencies
./build.sh --check-deps

# Build the release PanVK driver and panvk-kbase-powerd
./build.sh

# Build the debug driver and run host unit tests
./build.sh --profile debug --test

# Build the full stack and create both .deb packages
./build.sh --deb-full
```

`--deb` creates only `mesa-panvk-kbase`; `--deb-full` creates both `mesa-panvk-kbase` and `mesa-panfrost-gl-kbase`. `--profile full` and `--deb-full` build with KRAID; the release and debug profiles do not include KRAID unless `--kraid` is passed. The Termux package is built by the Termux workflow (`.github/workflows/build-panvk-termux.yml` on the `termux` branch); see [TERMUX.md](docs/panvk-kbase/TERMUX.md).

Install the local packages and pin them against APT updates:

```bash
sudo dpkg -i build/packages/mesa-panvk-kbase_*_arm64.deb build/packages/mesa-panfrost-gl-kbase_*_arm64.deb
sudo apt-mark hold mesa-panvk-kbase mesa-panfrost-gl-kbase
source /etc/profile.d/panvk-kbase.sh
```

Basic checks:

```bash
vulkaninfo --summary
vkmark --winsys xcb -p mailbox -s 800x600
PAN_USE_KRAID=0 vkmark --winsys xcb -p mailbox -s 800x600
MESA_LOADER_DRIVER_OVERRIDE=zink GALLIUM_DRIVER=zink glmark2 -s 800x600
```

## Documentation

| Document | Language | Contents |
|---|---|---|
| [docs/panvk-kbase/README.zh-CN.md](docs/panvk-kbase/README.zh-CN.md) | 中文 | Chinese overview and quick start |
| [docs/panvk-kbase/BRANCHES.md](docs/panvk-kbase/BRANCHES.md) | EN / [中文](docs/panvk-kbase/BRANCHES.zh-CN.md) | Branch layout, tags and sync rules |
| [docs/panvk-kbase/ARCHITECTURE.md](docs/panvk-kbase/ARCHITECTURE.md) | EN / [中文](docs/panvk-kbase/ARCHITECTURE.zh-CN.md) | Backend design, `powerd`, ray tracing, environment variables and hardware limits |
| [docs/panvk-kbase/DEVELOPMENT.md](docs/panvk-kbase/DEVELOPMENT.md) | EN / [中文](docs/panvk-kbase/DEVELOPMENT.zh-CN.md) | Codebase map, builds, tests, CI and packaging |
| [docs/panvk-kbase/STATUS.md](docs/panvk-kbase/STATUS.md) | EN / [中文](docs/panvk-kbase/STATUS.zh-CN.md) | Current release, validation results, historical benchmarks and open gaps |
| [docs/panvk-kbase/CHANGELOG.md](docs/panvk-kbase/CHANGELOG.md) | EN / [中文](docs/panvk-kbase/CHANGELOG.zh-CN.md) | Release history and driver hash chain |
| [docs/panvk-kbase/ROADMAP.md](docs/panvk-kbase/ROADMAP.md) | EN / [中文](docs/panvk-kbase/ROADMAP.zh-CN.md) | Open work items and differences from upstream Mesa |
| [docs/panvk-kbase/TERMUX.md](docs/panvk-kbase/TERMUX.md) | EN / [中文](docs/panvk-kbase/TERMUX.zh-CN.md) | Termux installation, OpenGL and build notes |
| [docs/panvk-kbase/LICENSING.md](docs/panvk-kbase/LICENSING.md) | EN / 中文 | MIT licensing, SPDX headers and third-party dependencies |
| [Alhkxsj/panvk-kbase-validation](https://github.com/Alhkxsj/panvk-kbase-validation) | EN / 中文 | On-device acceptance, ray-tracing, DVFS and VVL tests |
