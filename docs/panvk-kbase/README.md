[English](README.md) | [简体中文](README.zh-CN.md) | [Branches (中文)](BRANCHES.md) | [Architecture (中文)](ARCHITECTURE.md) | [Development (中文)](DEVELOPMENT.md) | [Status (中文)](STATUS.md) | [Changelog (中文)](CHANGELOG.md) | [Roadmap (中文)](ROADMAP.md) | [Licensing](LICENSING.md)

# PanVK `mali_kbase` Documentation

This directory holds the technical documentation for the PanVK `mali_kbase` CSF fork (`Alhkxsj/mesa`). For the project overview, supported hardware, and known limits, see the root [README.md](../../README.md).

## Index

| Document | Language | What's Inside |
|---|---|---|
| [../../README.md](../../README.md) | English | Project overview, hardware support, quick start |
| [README.zh-CN.md](README.zh-CN.md) | 中文 | Chinese overview, architecture diagram, quick start |
| [BRANCHES.md](BRANCHES.md) | 中文 | `main`, `dimensity-9300`, `termux` branches, tags, sync rules |
| [ARCHITECTURE.md](ARCHITECTURE.md) | 中文 | Backend subsystems (`kbase`, BO cache, `powerd`, FAU Push-UBO, BVH4 RT, KRAID, WSI, Zink), full env var reference, hardware/kernel limits |
| [DEVELOPMENT.md](DEVELOPMENT.md) | 中文 | Codebase layout, local & offline KRAID builds, Zink build, `powerd` CLI/ops, tests, CI & `.deb` packaging |
| [STATUS.md](STATUS.md) | 中文 | Installed release (`20261206-9`), `main` HEAD changes, benchmark summary, Vulkan 1.4 feature matrix |
| [CHANGELOG.md](CHANGELOG.md) | 中文 | Chronological release notes and SHA-256 replacement chain |
| [ROADMAP.md](ROADMAP.md) | 中文 | Active work items and upstream Mesa diff notes |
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
