[English](README.md) | [简体中文](README.zh-CN.md) | [Branches](BRANCHES.md) | [Architecture](ARCHITECTURE.md) | [Development & CI](DEVELOPMENT.md) | [Status](STATUS.md) | [Roadmap](ROADMAP.md) | [Licensing](LICENSING.md)

# PanVK `mali_kbase` CSF Backend

[![Vulkan](https://img.shields.io/badge/Vulkan-1.4%20(195%20ext)-AC162C)](#executive-capability-summary-main)
[![Primary GPU](https://img.shields.io/badge/Primary%20GPU-Immortalis--G925%20MC12-0091BD)](#maintainers--hardware-support)
[![Also Supported](https://img.shields.io/badge/Supported-Immortalis--G720%20MC12-4B7BEC)](#maintainers--hardware-support)
[![Compilers](https://img.shields.io/badge/Compilers-Bifrost%20%2B%20KRAID%20(Rust)-CE422B)](#executive-capability-summary-main)
[![License: MIT](https://img.shields.io/badge/License-MIT-2EA44F.svg)](LICENSING.md)

Production-tested Mesa `26.3.0-devel` fork providing a standalone **PanVK Vulkan 1.4** (and OpenGL 4.6 / GLES 3.2 via Zink) driver over Arm's vendor **`mali_kbase` CSF** kernel interface (`/dev/mali0`), without requiring kernel DRM/`panthor`.

> **Non-Conformance & Independence Notice**: This fork is **not** upstream Mesa and is **not** affiliated with Arm, MediaTek, or Khronos. It reports `conformanceVersion = 0.0.0.0` and does not claim Khronos Vulkan Conformance certification.

---

## Executive Capability Summary (`main`)

| Dimension | Current Capability (Verified on Mali-G925 MC12) |
|---|---|
| **Vulkan API & Extensions** | **Vulkan 1.4** · **195 Device Extensions** · 4-tier version rollback (`1.4` → `1.0`) |
| **OpenGL / GLES (via Zink)** | **OpenGL 4.6** / **OpenGL ES 3.2** (with `GL_EXT_texture_compression_s3tc`, `rgtc`, `bptc`, `GL_KHR_shader_subgroup`, lazy `reordered_cmdbuf`) |
| **Shader Compilers** | Dual Valhall backends: **Bifrost** (default) + **KRAID** Rust compiler (`PAN_USE_KRAID=all\|cs\|vs,fs`), built via arm64 GitHub Actions CI |
| **Ray Tracing (Batch 3)** | **100% GPU Compute BVH + GPU Shader Ray Query** (`VK_KHR_acceleration_structure`, `VK_KHR_ray_query`, `VK_KHR_ray_tracing_position_fetch`, `VK_KHR_deferred_host_operations`; zero CPU fallback; **730/730 KRAID CTS PASS**; **212.9 FPS / 472.3 MRays/s** at 1280×720) |
| **Native Valhall HW Features (Batch 1–2)** | Native **ASTC 3D** (30 LDR/sRGB/HDR formats), Native HW **VRS** (`VK_KHR_fragment_shading_rate`, 7 rates), **4-stream GS/XFB** (`geometryStreams`), **Multiview GS/TES**, **PatchList Restart**, **GPU Compute BC1–BC7** decode, `robustImageAccess2`, `shaderDeviceClock`, `VK_EXT_present_timing` |
| **Platform & Display** | MediaTek **SLC (`group 6`)**, ACE-Lite `IO_COHERENT` `cntvct_el0 + 4×ISB` wait loop, lazy **GED GPU + DCS 12-core + LPDDR5X-9600 DVFS** with dual-`flock` coordination; X11 DRI3 (`raw`/`std` 6-buffer `IMMEDIATE`) & Wayland DRM-less `kopper` zero-copy |

---

## Maintainers & Hardware Support

| Tier | Maintainer | Branch(es) | GPU | SoC / Device | Kernel Interface | Verification Scope |
|---|---|---|---|---|---|---|
| **Primary Target** | **[@Alhkxsj](https://github.com/Alhkxsj)** | `main`, `termux` | **Immortalis-G925 MC12** (`Mali-G925-Immortalis MC12`) | Dimensity 9400+ (`MT6991`, OnePlus Ace 5 Supreme / `PLC110`) | `mali_kbase` r49p1 CSF (UAPI `1.30`) | Full CI + on-device acceptance (195 ext, KRAID, Batch 1–3, GPU RT, DVFS, VVL) |
| **Supported (Co-maintained)** | **[@fengyun-shaohua](https://github.com/fengyun-shaohua)** | `dimensity-9300` *(core patches merged into `main`)* | **Immortalis-G720 MC12** (`Mali-G720-Immortalis MC12`) | Dimensity 9300+ (`MT6989`) | `mali_kbase` r44 CSF (UAPI `1.21` / `>= 1.18`) | Runtime-compatible in `main` (G720 ID, r44 UAPI, SLC, GED/DDR DVFS); Batch 1–3 / RT pending G720 validation |

---

## Branch & Platform Matrix

Different branches serve different libc/SoC targets. See **[BRANCHES.md](BRANCHES.md)** for full divergence details and selection rules:

| Branch / Tag | Target Userspace | Primary Target (and Compatibility) | Role |
|---|---|---|---|
| **`main`** *(recommended)* | Linux arm64 **glibc** (Debian 13 chroot / Linux containers) | **Primary: Immortalis-G925 MC12** (r49p1); runtime-compatible with Immortalis-G720 MC12 (r44) | Primary branch: all 195 extensions, KRAID, Batch 1–3 (incl. GPU RT), MTK DVFS |
| **`dimensity-9300`** | Linux arm64 **glibc** | **Immortalis-G720 MC12** (Dimensity 9300+, kbase r44) | Dimensity 9300+ bring-up & tuning branch (core patches merged into `main`) |
| **`termux`** (`termux-26.3.0-devel`) | Android **Termux native (Bionic libc)** | **Primary: Immortalis-G925 MC12** (Valhall CSF) | Bionic compatibility & `adpkg` snapshot based on `debian-13-26.3.0-devel` (`20261203-5`) |

---

## Quick Start

### 1. Prerequisites (Debian 13 arm64)

```bash
./build.sh --check-deps
```

For KRAID (`-Dpanfrost-rust=true`) and GPU BVH shaders (`-DPANVK_HAS_RT=1`), ensure `glslang-tools`, `spirv-tools`, `rustc`, `cargo`, and `bindgen` are installed (see [`.github/workflows/build-panvk-kraid.yml`](../../.github/workflows/build-panvk-kraid.yml) for the exact Debian Trixie arm64 package list).

### 2. Build & Unit Test

```bash
# Release (-O3) build (uses ../mesa-port-builds if present, else ./build)
./build.sh

# Debug (-O0, full NIR/driver assertions) + 87 host unit tests
./build.sh --profile debug --test

# Dual (-O3 + -O0) build + local Debian package
./build.sh --profile both --deb
```

> Cloud arm64 KRAID builds (`-O3` and `-O0`, with `pan-kmod-host`, `bifrost_tests`, `valhall_tests`, and `kraid_test`) are automated via **GitHub Actions** (`workflow_dispatch` on `build-panvk-kraid.yml`).

### 3. Install & Pin (APT Hold)

```bash
sudo dpkg -i build/packages/mesa-panvk-kbase_*_arm64.deb
sudo apt-mark hold mesa-panvk-kbase
```

The package installs `/usr/lib/aarch64-linux-gnu/libvulkan_panfrost_kbase.so`, `/usr/share/vulkan/icd.d/panfrost_kbase_icd.aarch64.json`, and `/etc/profile.d/panvk-kbase.sh` (setting `PANVK_KBASE_DEVICE=/dev/mali0`, `PAN_KMOD_RESTRICT_TO_BACKENDS=kbase`, `PANVK_KBASE_WSI_NATIVE=1`, `PANVK_KBASE_DRI3=raw`).

### 4. Run & Validate

```bash
# Vulkan 1.4 summary & benchmark
vulkaninfo --summary
vkmark --winsys xcb -p mailbox -s 800x600

# Enable KRAID Rust Valhall compiler at runtime
PAN_USE_KRAID=all vkmark --winsys xcb -p mailbox -s 800x600

# OpenGL 4.6 / GLES 3.2 via Zink
MESA_LOADER_DRIVER_OVERRIDE=zink GALLIUM_DRIVER=zink glmark2 -s 800x600

# On-device validation suite (RT benchmark, DVFS/DDR, VVL, CTS, leaks)
git clone https://github.com/Alhkxsj/panvk-kbase-validation.git
cd panvk-kbase-validation && make && ./scripts/run-acceptance.sh --fast /tmp/accept-out
```

---

## Documentation Index

| Document | Audience & Scope |
|---|---|
| **[README.zh-CN.md](README.zh-CN.md)** | Chinese entry point with full parity |
| **[BRANCHES.md](BRANCHES.md)** | Branch & tag topology (`main`, `dimensity-9300`, `termux`), decision tree, sync policy |
| **[ARCHITECTURE.md](ARCHITECTURE.md)** | System architecture diagram, CSF/KRAID/RT/VRS/DVFS subsystem internals, complete runtime env var table, hardware/kernel boundaries |
| **[DEVELOPMENT.md](DEVELOPMENT.md)** | Engineering rules (E1–E5), local & CI builds, unit tests, on-device validation, packaging, troubleshooting |
| **[STATUS.md](STATUS.md)** | Current release identity, SHA-256 replacement chain, CTS pass counts, real benchmark logs |
| **[ROADMAP.md](ROADMAP.md)** | Ordered milestone tracker & upstream Mesa diff inventory |
| **[LICENSING.md](LICENSING.md)** | MIT policy, SPDX headers, upstream & third-party component notices |
| **[Alhkxsj/panvk-kbase-validation](https://github.com/Alhkxsj/panvk-kbase-validation)** | Companion standalone validation, 1280×720 GPU RT benchmark, DVFS/DDR & VVL suite |
