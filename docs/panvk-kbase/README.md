[Project overview](../../README.md) | [简体中文](README.zh-CN.md) | [Branches](BRANCHES.md) | [Architecture](ARCHITECTURE.md) | [Development](DEVELOPMENT.md) | [Status](STATUS.md) | [Changelog](CHANGELOG.md) | [Roadmap](ROADMAP.md) | [Termux](TERMUX.md) | [Licensing](LICENSING.md)

# PanVK `mali_kbase` documentation

This directory contains the reference documentation for the PanVK and Panfrost `mali_kbase` backend in `Alhkxsj/mesa`. For the current release, packages and the full GPU/UAPI support table, see the [release page](https://github.com/Alhkxsj/mesa/releases/tag/kbase-20261208). For installation and a quick start, see the [project overview](../../README.md) or the [Chinese overview](README.zh-CN.md).

The documents describe the current release (`kbase-20261208`, 2026-12-18) unless a page states otherwise.

## Documents

### Getting started

| Document | Language | Contents |
|---|---|---|
| [../../README.md](../../README.md) | English | Project overview, release information, hardware support, build and install |
| [README.zh-CN.md](README.zh-CN.md) | 中文 | 中文总览、发布信息、硬件支持、构建和安装；目录见[中文总览](README.zh-CN.md#文档) |
| [TERMUX.md](TERMUX.md) | EN / [中文](TERMUX.zh-CN.md) | Termux installation, OpenGL and build notes |

### Reference

| Document | Language | Contents |
|---|---|---|
| [BRANCHES.md](BRANCHES.md) | EN / [中文](BRANCHES.zh-CN.md) | Branch roles, tags and sync state |
| [ARCHITECTURE.md](ARCHITECTURE.md) | EN / [中文](ARCHITECTURE.zh-CN.md) | Backend design, `powerd`, ray tracing, environment variable reference and hardware/kernel limits |
| [DEVELOPMENT.md](DEVELOPMENT.md) | EN / [中文](DEVELOPMENT.zh-CN.md) | Code map, local and CI builds, tests, and `.deb` packaging |
| [STATUS.md](STATUS.md) | EN / [中文](STATUS.zh-CN.md) | Current release, validation results, benchmark history and open gaps |

### History and licensing

| Document | Language | Contents |
|---|---|---|
| [CHANGELOG.md](CHANGELOG.md) | EN / [中文](CHANGELOG.zh-CN.md) | Release history and driver hash chain |
| [ROADMAP.md](ROADMAP.md) | EN / [中文](ROADMAP.zh-CN.md) | Open work items and differences from upstream Mesa |
| [CLEANROOM-BACKLOG.md](CLEANROOM-BACKLOG.md) | EN / [中文](CLEANROOM-BACKLOG.zh-CN.md) | Clean-room KRAID/kbase optimization tasks, priorities, acceptance criteria and A/B protocol |
| [LICENSING.md](LICENSING.md) | EN / 中文 | MIT licensing, SPDX headers and third-party dependencies |

## Related repositories

- [Alhkxsj/panvk-kbase-validation](https://github.com/Alhkxsj/panvk-kbase-validation) contains on-device acceptance scripts, the 1280×720 ray-tracing probe, the `panvk-kbase-powerd` DVFS/DDR/SIGKILL probe, WSI stability tests and VVL/CTS runners.
- [Alhkxsj/anland (`feat/mtk-mali-kbase`)](https://github.com/Alhkxsj/anland) contains the Wayland zero-copy display bridge for MediaTek `mali_kbase`.
