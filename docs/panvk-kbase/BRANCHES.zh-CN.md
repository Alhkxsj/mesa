[English](BRANCHES.md) | [简体中文](BRANCHES.zh-CN.md) | [首页](README.zh-CN.md) | [分支](BRANCHES.zh-CN.md) | [架构与参数](ARCHITECTURE.zh-CN.md) | [开发与CI](DEVELOPMENT.zh-CN.md) | [状态与数据](STATUS.zh-CN.md) | [更新日志](CHANGELOG.zh-CN.md) | [路线图](ROADMAP.zh-CN.md) | [Termux](TERMUX.zh-CN.md) | [许可证](LICENSING.md)

# 分支与标签说明

本仓库有四个活跃分支，分别面向不同的用户态环境和驱动栈。切换源码或应用补丁前，请先确认目标分支。

## 活跃分支

| 分支 | 维护者 | 目标环境 | 职责 |
|---|---|---|---|
| `main` | [@Alhkxsj](https://github.com/Alhkxsj) | Debian 13 arm64（glibc；chroot 或容器） | 主全栈分支。包含 PanVK Vulkan 1.4、Zink OpenGL 4.6 / GLES 3.2、按需启用的原生 Gallium Panfrost、KRAID、计算光追、`panvk-kbase-powerd` 和 Debian 打包配置。 |
| `termux` | [@Alhkxsj](https://github.com/Alhkxsj) | Termux aarch64（Bionic，非 chroot） | Termux 原生分支。它持续合并 `main` 并保留 Bionic 兼容改动；Termux `.deb` 由该分支构建。详见 [TERMUX.zh-CN.md](TERMUX.zh-CN.md)。 |
| `panfrost-9300` | [@fengyun-shaohua](https://github.com/fengyun-shaohua) | Debian / Anland arm64 | Mali-G720 上的原生 Gallium Panfrost OpenGL 4.6。它在分支历史中增加了原生 Panfrost 扩展和修复。上次合并 `main` 为 `8a8f36e`（2026-12-07），因此不包含 2026-12-09 到 2026-12-18 的改动。 |
| `dimensity-9300` | [@fengyun-shaohua](https://github.com/fengyun-shaohua) | Debian / Anland arm64 | MediaTek 天玑 9300+ 的 PanVK 适配分支。通用的 G720/r44 和 MTK 修复已合入 `main`；该分支保留 9300 专属实验开关。上次合并 `main` 为 `29e76a4`（2026-12-09）。 |

`panfrost-g925-gl` 分支已合并进 `main` 并删除。

当前 Debian 安装包构建自 `main` 上的 `kbase-20261208` 标签；Termux 安装包构建自 `termux` 分支。两个包的实际源码提交见发布页。

## 标签

| 标签 | 说明 |
|---|---|
| `kbase-20261208` | 当前发布的发布标签。它指向 Debian 安装包的源码提交；Termux 安装包构建自发布时的 `termux` 分支。[发布页](https://github.com/Alhkxsj/mesa/releases/tag/kbase-20261208)列出了两个包的实际源码提交和校验值。最后更新于 2026-12-18。 |
| `g925-adpkg-26.3.0-devel` | `6ef838e`（2026-12-04）上的 Termux `adpkg` 历史快照，早于 Termux CI `.deb` 打包。 |

## 如何选择分支

- **Debian / Ubuntu arm64 完整栈**：使用 `main`。发布页的 Debian 安装包和本地构建都来自该分支。
- **Termux aarch64（Bionic）**：使用 `termux`。该分支跟踪 `main` 并应用 Bionic 改动，由 Termux 工作流构建。
- **Mali-G720 原生 Gallium Panfrost OpenGL 4.6**：使用 `panfrost-9300`。
- **天玑 9300+ 的 PanVK 适配或历史实验开关**：使用 `dimensity-9300`。

## 同步规则

1. 本 fork 始于上游 Mesa `e54b94fd`（2026-10-14，`26.3.0-devel`）。截至 `be9c2e25`（2026-12-02）期间选取的上游修复（含 KRAID）已回迁到 `main`，见 [ROADMAP.md](ROADMAP.zh-CN.md)。
2. `dimensity-9300` 上的通用 Valhall、G720 和 MTK kbase 改动会合入 `main`。运行时通过 `prod_id` 和 UAPI 版本判断 G720/G925 行为，因此 `main` 不按 SoC 维护两套核心代码。
3. `termux` 合并 `main` 并保留 Bionic 兼容改动。推送到 `termux` 会触发 GitHub Actions 构建 `panvk-vulkan-termux-aarch64.deb`；发布页上的副本为手动同步。
4. `panfrost-9300` 由其维护者按需合并 `main`。使用前请核对上面的最近合并记录，不要假定较新的 `main` 改动已经包含在内。

## 相关仓库

- [Alhkxsj/panvk-kbase-validation](https://github.com/Alhkxsj/panvk-kbase-validation)：真机验收、光追探针、DVFS/DDR 探针和 VVL/CTS 测试。
- [Alhkxsj/anland (`feat/mtk-mali-kbase`)](https://github.com/Alhkxsj/anland)：MediaTek `mali_kbase` 的 Wayland 零拷贝显示桥接。
