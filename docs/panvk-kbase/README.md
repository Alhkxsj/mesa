[English](README.md) | [简体中文](README.zh-CN.md) | [Termux](TERMUX.md)

# PanVK kbase

This directory documents the PanVK kbase backend in this Mesa fork. The
backend drives Arm Mali GPUs through the vendor `mali_kbase` CSF kernel
interface (`/dev/mali0`). It does not use the DRM/panthor interface that
upstream PanVK uses, and it is not part of upstream Mesa.

The backend is developed and tested on a Mali-G925-Immortalis MC12
(Dimensity 9400+) running Debian arm64 in a chroot. It is not a Khronos
conformant implementation.

## Requirements

- Mali GPU with a kbase CSF kernel driver and `/dev/mali0`
- Linux arm64 userspace; tested on a Debian chroot and on **Termux native
  (bionic)**, see [TERMUX.md](TERMUX.md)
- A C compiler, `meson`, `ninja`, `python3`, `pkg-config`, and the
  Python modules `mako` and `yaml`
- X11 development headers for the default `x11` platform
- `dpkg-deb` when building the Debian package

Run `./build.sh --check-deps` for the checks the script performs.

## Build

From the top of the tree:

```sh
./build.sh
```

The default profile builds a release (`-O3`) `libvulkan_panfrost.so`.
Other profiles and targets:

```sh
./build.sh --profile debug --test
./build.sh --profile both
./build.sh --deb
./build.sh --check-deps
./build.sh --help
```

`build.sh` uses `../mesa-port-builds` when that directory exists, and
`./build` otherwise. Override the location with `--build-root` or
`PANVK_BUILD_ROOT`.

The script configures Mesa with `-Dplatforms=x11`, the `kbase` and
`panthor` panfrost KMDs, and the `panfrost` Vulkan driver. Extra Meson
options can be passed with `--meson-arg`.

## Termux

Builds and runs on Termux (bionic) without a chroot. See
[TERMUX.md](TERMUX.md).

## Install

```sh
sudo dpkg -i build/packages/mesa-panvk-kbase_*_arm64.deb
sudo apt-mark hold mesa-panvk-kbase
```

The package installs the ICD, a profile script for `/dev/mali0`, and the
documents in this directory. `apt-mark hold` prevents
`mesa-vulkan-drivers` from replacing the library.

## Run

```sh
vulkaninfo --summary
vkmark --winsys xcb -p mailbox -s 800x600
```

The profile script sets:

```sh
PANVK_KBASE_DEVICE=/dev/mali0
PAN_KMOD_RESTRICT_TO_BACKENDS=kbase
PANVK_KBASE_WSI_NATIVE=1
PANVK_KBASE_DRI3=raw
```

For OpenGL and OpenGL ES through Zink:

```sh
MESA_LOADER_DRIVER_OVERRIDE=zink GALLIUM_DRIVER=zink glmark2-es2 -s 640x360
```

[ARCHITECTURE.md](ARCHITECTURE.md) lists the runtime variables and the
fallback switches.

## Status

[STATUS.md](STATUS.md) records the source revision, package hashes, CTS
results, and known gaps. The current source implements `multiViewport`
and `VK_EXT_shader_viewport_index_layer` on CSF; the last packaged
binary may be older. Treat the file as a dated snapshot, not a
conformance statement.

## Documentation

- [STATUS.md](STATUS.md): tested revisions, results, known gaps
- [ARCHITECTURE.md](ARCHITECTURE.md): kbase backend design and variables
- [DEVELOPMENT.md](DEVELOPMENT.md): build, test, package, troubleshooting
- [LICENSING.md](LICENSING.md): MIT terms and file-header policy
- [README.zh-CN.md](README.zh-CN.md): Chinese entry point
- [TERMUX.md](TERMUX.md): native bionic build (Termux, no chroot)

`ARCHITECTURE.md`, `DEVELOPMENT.md`, and `STATUS.md` are currently
written in Chinese. This page is the English entry point and summarizes
the parts needed to build and run the driver.

## License

New code in this fork is MIT. Files inherited from Mesa keep their
original copyright and SPDX headers. See [LICENSING.md](LICENSING.md)
and `licenses/MIT`.

This project is not upstream Mesa and is not affiliated with Arm or
Khronos.
