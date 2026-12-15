[English](README.md) | [简体中文](README.zh-CN.md) | [Branches](BRANCHES.md) | [Architecture](ARCHITECTURE.md) | [Development](DEVELOPMENT.md) | [Status](STATUS.md) | [Changelog](CHANGELOG.md) | [Roadmap](ROADMAP.md) | [Termux](TERMUX.md) | [Licensing](LICENSING.md)

# PanVK `mali_kbase` Documentation

This directory holds the technical documentation for the PanVK `mali_kbase` CSF fork (`Alhkxsj/mesa`). For the project overview, supported hardware, and known limits, see the root [README.md](../../README.md).

## Index

| Document | Language | What's Inside |
|---|---|---|
| [../../README.md](../../README.md) | English | Project overview, hardware support, quick start |
| [README.zh-CN.md](README.zh-CN.md) | 中文 | Chinese overview, architecture diagram, quick start |
| [BRANCHES.md](BRANCHES.md) | EN / [中文](BRANCHES.zh-CN.md) | `main`, `panfrost-9300`, `dimensity-9300`, `termux` branches, tags, sync rules |
| [ARCHITECTURE.md](ARCHITECTURE.md) | EN / [中文](ARCHITECTURE.zh-CN.md) | Backend subsystems (`kbase`, BO cache, `powerd`, FAU Push-UBO, BVH4 RT, KRAID, WSI, Zink), full env var reference, hardware/kernel limits |
| [DEVELOPMENT.md](DEVELOPMENT.md) | EN / [中文](DEVELOPMENT.zh-CN.md) | Codebase layout, local & offline KRAID builds, Zink build, `powerd` CLI/ops, tests, CI & `.deb` packaging |
| [STATUS.md](STATUS.md) | EN / [中文](STATUS.zh-CN.md) | Installed release (`20261207-1`), post-`20261206-9` changes, benchmark summary, Vulkan 1.4 feature matrix |
| [CHANGELOG.md](CHANGELOG.md) | EN / [中文](CHANGELOG.zh-CN.md) | Chronological release notes and SHA-256 replacement chain |
| [ROADMAP.md](ROADMAP.md) | EN / [中文](ROADMAP.zh-CN.md) | Active work items and upstream Mesa diff notes |
| [LICENSING.md](LICENSING.md) | EN / 中文 | MIT licensing, SPDX header rules, third-party dependencies |

## Companion Repositories

- **[Alhkxsj/panvk-kbase-validation](https://github.com/Alhkxsj/panvk-kbase-validation)** — On-device acceptance scripts, 1280×720 GPU RT probe, `panvk-kbase-powerd` DVFS/DDR/SIGKILL probe, WSI stability/leak probes, and VVL/CTS runners.
- **[Alhkxsj/anland (`feat/mtk-mali-kbase`)](https://github.com/Alhkxsj/anland)** — Wayland zero-copy display bridge for MediaTek `mali_kbase`.

## Quick Commands

```bash
# Build release (-O3) driver + panvk-kbase-powerd
./build.sh

# Build debug (-O0) + host unit tests
./build.sh --profile debug --test

# Package local .deb (both -O3 and -O0)
./build.sh --profile both --deb
sudo dpkg -i build/packages/mesa-panvk-kbase_*_arm64.deb
sudo apt-mark hold mesa-panvk-kbase
```

```bash
# Runtime checks
vulkaninfo --summary
vkmark --winsys xcb -p mailbox -s 800x600
PAN_USE_KRAID=all vkmark --winsys xcb -p mailbox -s 800x600
MESA_LOADER_DRIVER_OVERRIDE=zink GALLIUM_DRIVER=zink glmark2 -s 800x600
```
