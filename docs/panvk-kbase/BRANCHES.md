[Project overview](../../README.md) | [简体中文](BRANCHES.zh-CN.md) | [Index](README.md) | [Branches](BRANCHES.md) | [Architecture](ARCHITECTURE.md) | [Development](DEVELOPMENT.md) | [Status](STATUS.md) | [Changelog](CHANGELOG.md) | [Roadmap](ROADMAP.md) | [Termux](TERMUX.md) | [Licensing](LICENSING.md)

# Branches and tags

This repository has four active branches. They target different userspace environments and driver stacks; choose the branch before checking out source or applying patches.

## Active branches

| Branch | Maintainer | Target | Role |
|---|---|---|---|
| `main` | [@Alhkxsj](https://github.com/Alhkxsj) | Debian 13 arm64 (glibc; chroot or container) | Primary full-stack branch. Contains PanVK Vulkan 1.4, Zink OpenGL 4.6 / GLES 3.2, opt-in native Gallium Panfrost, KRAID, compute ray tracing, `panvk-kbase-powerd` and the Debian packaging. |
| `termux` | [@Alhkxsj](https://github.com/Alhkxsj) | Termux aarch64 (Bionic, no chroot) | Native Termux branch. It merges `main` and keeps the Bionic compatibility changes; the Termux `.deb` is built from this branch. See [TERMUX.md](TERMUX.md). |
| `panfrost-9300` | [@fengyun-shaohua](https://github.com/fengyun-shaohua) | Debian / Anland arm64 | Native Gallium Panfrost OpenGL 4.6 on Mali-G720. It adds the Panfrost extensions and fixes listed in its branch history. Its last merge from `main` is `8a8f36e` (2026-12-07), so it does not include the 2026-12-09 to 2026-12-18 changes. |
| `dimensity-9300` | [@fengyun-shaohua](https://github.com/fengyun-shaohua) | Debian / Anland arm64 | MediaTek Dimensity 9300+ PanVK bring-up. General G720/r44 and MTK fixes are merged into `main`; this branch keeps the 9300-specific experiment flags. Its last merge from `main` is `29e76a4` (2026-12-09). |

The former `panfrost-g925-gl` branch was merged into `main` and deleted.

The current Debian package is built from the `kbase-20261208` tag on `main`; the Termux package is built from the `termux` branch. The release page lists the exact source commits.

## Tags

| Tag | Notes |
|---|---|
| `kbase-20261208` | Release tag for the current release. It points to the Debian package source commit. The Termux package is built from the `termux` branch at the release commit; the [release page](https://github.com/Alhkxsj/mesa/releases/tag/kbase-20261208) lists both commits and the package checksums. Updated on 2026-12-18. |
| `g925-adpkg-26.3.0-devel` | Historical Termux `adpkg` snapshot at `6ef838e` (2026-12-04). It predates the Termux CI `.deb` packaging. |

## Choosing a branch

- **Debian / Ubuntu arm64, full stack:** use `main`. Both the released Debian packages and local builds come from this branch.
- **Termux aarch64 (Bionic):** use `termux`. The branch tracks `main` with the Bionic changes applied and is built by the Termux workflow.
- **Native Gallium Panfrost OpenGL 4.6 on Mali-G720:** use `panfrost-9300`.
- **Dimensity 9300+ PanVK bring-up or legacy 9300 experiment flags:** use `dimensity-9300`.

## Sync rules

1. The fork starts from upstream Mesa `e54b94fd` (2026-10-14, `26.3.0-devel`). Upstream fixes selected through `be9c2e25` (2026-12-02), including KRAID, were backported to `main` (see [ROADMAP.md](ROADMAP.md)).
2. General Valhall, G720 and MTK kbase changes from `dimensity-9300` are merged into `main`. Runtime `prod_id` and UAPI version checks select the G720/G925 behavior, so `main` does not keep a separate core tree per SoC.
3. `termux` merges `main` and carries the Bionic compatibility changes. A push to `termux` builds `panvk-vulkan-termux-aarch64.deb` through GitHub Actions; the release page copy is synced manually.
4. `panfrost-9300` merges `main` when its maintainer updates it. Check its last merge above before assuming that a recent `main` change is present.

## Related repositories

- [Alhkxsj/panvk-kbase-validation](https://github.com/Alhkxsj/panvk-kbase-validation): on-device acceptance tests, ray-tracing probe, DVFS/DDR probe and VVL/CTS runners.
- [Alhkxsj/anland (`feat/mtk-mali-kbase`)](https://github.com/Alhkxsj/anland): Wayland zero-copy display bridge for MediaTek `mali_kbase`.
