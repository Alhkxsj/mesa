[English](TERMUX.md) | [简体中文](TERMUX.zh-CN.md) | [Index](README.md) | [Branches](BRANCHES.md) | [Architecture](ARCHITECTURE.md) | [Development](DEVELOPMENT.md) | [Status](STATUS.md) | [Changelog](CHANGELOG.md) | [Roadmap](ROADMAP.md) | [Termux](TERMUX.md) | [Licensing](LICENSING.md)

# Termux (Bionic)

The `termux` branch builds the driver for Termux on Android without a chroot. It uses Bionic libc and the Termux sysroot. The release package is `panvk-vulkan-termux-aarch64.deb` (current version `termux20261217.6`, source `termux@3119e5c`). It contains the PanVK Vulkan ICD, KRAID and `panvk-kbase-powerd`.

Termux builds of the driver have been validated on Mali-G925 MC12. See [STATUS.md](STATUS.md) for the exact packages and test coverage.

## Install

Install the Vulkan loader, tools and the shared libraries the package expects:

```sh
pkg install libandroid-shmem libdrm libx11 libxcb libxshmfence xcb-util-keysyms libdisplay-info libexpat zlib zstd libc++ vulkan-loader-generic vulkan-tools
```

Download `panvk-vulkan-termux-aarch64.deb` from the [release page](https://github.com/Alhkxsj/mesa/releases/tag/kbase-20261208), then install it and load the profile:

```sh
dpkg -i panvk-vulkan-termux-aarch64.deb
source $PREFIX/etc/profile.d/panvk-kbase.sh
# Optional: use the bundled power arbiter
export PANVK_KBASE_POWERD=$PREFIX/bin/panvk-kbase-powerd
vulkaninfo --summary
```

The profile sets `PANVK_KBASE_DEVICE`, `PAN_KMOD_RESTRICT_TO_BACKENDS`, `PANVK_KBASE_WSI_NATIVE`, `PANVK_KBASE_DRI3`, `VK_ICD_FILENAMES` and `VK_DRIVER_FILES`. It does not set `PAN_USE_KRAID` (KRAID is the driver default) or `PANVK_KBASE_POWERD`. The package installs the arbiter at `$PREFIX/bin/panvk-kbase-powerd`; export that path as shown above to let the driver spawn it. Without the variable, the driver uses the kernel DVFS defaults. Add the export to your shell startup file if you want the arbiter enabled in new sessions.

## OpenGL and GLES

The package does not ship a Gallium driver. For OpenGL 4.6 and GLES 3.2, use the Zink driver from Termux's `mesa` package:

```sh
GALLIUM_DRIVER=zink glmark2-es2 -s 640x360
```

## Build

The supported build is the Termux workflow (`.github/workflows/build-panvk-termux.yml` on the `termux` branch). It cross-compiles with the Android NDK and a Termux aarch64 sysroot, builds the host precompilers and KRAID, and produces the `.deb`. Pushing to `termux` runs the workflow; the artifact is kept for 14 days, and the release page copy is synced manually.

To reproduce or change the build, use the workflow as the reference for the Meson options and toolchain flags. The hand-written native build instructions in older revisions of this page predate KRAID and the current packaging and are no longer maintained.

## Current limits

- Hardware validation is on Mali-G925 MC12. G720 and the other SoC paths have not been validated in Termux.
- The package does not include Gallium or Zink; OpenGL and GLES depend on Termux's `mesa` package.
- If an application is launched from a context that has not sourced the profile, set at least `PANVK_KBASE_DEVICE=/dev/mali0`, `PAN_KMOD_RESTRICT_TO_BACKENDS=kbase`, and `VK_DRIVER_FILES=$PREFIX/share/vulkan/icd.d/panfrost_kbase_icd.aarch64.json`.
