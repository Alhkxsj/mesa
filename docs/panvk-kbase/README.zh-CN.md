# Mesa PanVK 与 Panfrost 的 `mali_kbase` 后端

[English](../../README.md) | [简体中文](README.zh-CN.md) | [文档索引](README.md) | [分支](BRANCHES.zh-CN.md) | [架构](ARCHITECTURE.zh-CN.md) | [开发](DEVELOPMENT.zh-CN.md) | [状态](STATUS.zh-CN.md) | [更新日志](CHANGELOG.zh-CN.md) | [路线图](ROADMAP.zh-CN.md) | [Termux](TERMUX.zh-CN.md) | [许可证](LICENSING.md)

本仓库是 Mesa 26.3.0-devel 的独立 fork，为 PanVK、Zink 和原生 Gallium Panfrost 增加了 `mali_kbase` CSF 后端，使它们可以直接在 Arm 厂商内核驱动（`/dev/mali0`）上运行，不依赖 `panthor` DRM 驱动。目标环境为 Debian 13 arm64（chroot 或容器）和 Termux（Bionic）。

本 fork 与 Mesa、Arm、MediaTek 和 Khronos 无关；驱动上报 `conformanceVersion = 0.0.0.0`，未通过 Khronos 一致性认证。请不要把本 fork 的问题反馈到上游 Mesa。

## 当前发布

当前发布版本为 [kbase-20261208](https://github.com/Alhkxsj/mesa/releases/tag/kbase-20261208)，更新于 2026-12-18。发布页提供安装包、SHA-256 校验值、各包的实际源码提交和完整 GPU/UAPI 支持表。

- Debian 13 arm64：安装包 `20261218-2`，构建自 `main` 上的 `kbase-20261208` 标签。
- Termux aarch64：安装包 `termux20261218.7`，由 CI 从 `termux` 分支构建。

`kbase-20261208` 标签指向 Debian 安装包的源码提交；两个包的实际源码提交见发布页。

内核 UAPI 支持范围为 1.12–1.38。UAPI 1.18–1.30 已在 Mali-G925 和 Mali-G720 实机验证。UAPI 1.12–1.17（Pixel 7，Mali-G710）与 1.35–1.38（Mali-G1、Pixel 9 Mali-G715）依据厂商内核头文件实现，并通过主机侧模拟测试，尚未实机验证。UAPI 1.6–1.11 不在支持范围内；1.6 的 CSG 创建布局仅作为回退保留。

## 硬件与维护者

| 目标 | 维护者 | 分支 | GPU / SoC | 内核 | 累计验证 |
|---|---|---|---|---|---|
| 主目标 | [@Alhkxsj](https://github.com/Alhkxsj) | `main`、`termux` | Mali-G925 MC12（天玑 9400+ / MT6991） | `mali_kbase` r49p1（UAPI 1.30） | CTS、VVL、光追、Zink、原生 Panfrost、DVFS 和 WSI |
| 兼容支持 | [@fengyun-shaohua](https://github.com/fengyun-shaohua) | `panfrost-9300`、`dimensity-9300`；G720 修复已进入 `main` | Mali-G720 MC12（天玑 9300+ / MT6989） | `mali_kbase` r44（UAPI 1.21） | `main` 上可运行；完整 G720 测试矩阵尚未完成 |

累计验证覆盖历次发布；当前发布的验证结果见 [STATUS.zh-CN.md](STATUS.zh-CN.md)。

Mali-G1、Mali-G715/G615、Mali-G710/G610 的其他 UAPI/GPU 路径已经实现，但尚未在本 fork 中进行硬件验证。

## 已实现

PanVK 提供 Vulkan 1.4，共 196 项设备扩展，并支持从 1.4 到 1.0 的 API 版本回退，便于排查兼容问题。Zink 提供 OpenGL 4.6 和 GLES 3.2。原生 Gallium Panfrost 提供 OpenGL 3.3 / GLES 3.1，通过 `MESA_LOADER_DRIVER_OVERRIDE=panfrost` 启用。

项目包含两个 Valhall 着色器编译器：Bifrost C 与 KRAID Rust。在编入 KRAID 的构建中（如 `--profile full` 和 `--deb-full`），CSF Valhall（arch >= 10）默认使用 KRAID。Debian 安装包的 profile 还会设置 `PAN_USE_KRAID=all`；Termux profile 使用驱动默认值。设置 `PAN_USE_KRAID=0` 可强制使用 Bifrost。光线追踪使用计算着色器实现（4 叉 BVH4、HPLOC、64 位 Morton 和自底向上 BLAS Refit），不使用硬件光线追踪单元。

Valhall 特性包括原生 ASTC 3D、硬件 VRS、DVS、HSR 预通道、4 流 GS/XFB、多视图 GS/TES、PatchList Restart 和 GPU 计算 BC1–BC7 解码。平台适配包括 MediaTek SLC、kbase 14 桶 BO 缓存、`panvk-kbase-powerd` 调频与温控仲裁、X11 DRI3 和无 DRM 的 Wayland。

## 已知限制

- Mali-G720 已在 `main` 上兼容运行，但尚未完成完整 CTS、光线追踪和 `panvk-kbase-powerd` 测试矩阵。
- 硬件光线追踪不可用：Arm 未公开 Valhall 和第 5 代 RTU 的 ISA 编码或硬件 BVH 格式。所有光线追踪都在计算着色器上执行。
- 不提供 sparse binding 和 capture/replay：MediaTek `mali_kbase` 1.30 拒绝 0-handle alias 空洞（`ENOMEM`）和固定 GPU VA 分配（`EINVAL`）。
- `smoothLines`、`stippled*Lines`、`shaderFloat64` 和 `protectedMemory` 在硬件上不受支持，或在非 TEE 的 Linux chroot 中不可用。
- `vertexPipelineStoresAndAtomics` 默认关闭。Mali-G925 在 256 顶点组边界可能触发 `TILER_OOM` 重试；可通过 `PANVK_KBASE_EXPERIMENT=vertexPipelineStoresAndAtomics` 手动开启。

## 分支

分支选择、标签和同步规则见 [BRANCHES.zh-CN.md](BRANCHES.zh-CN.md)。

- `main`：Debian/glibc 全栈分支，也是主开发分支。
- `termux`：Termux 原生（Bionic）分支。它跟踪 `main` 并保留 Bionic 改动；当前发布的 Termux 安装包构建自该分支。详见 [TERMUX.zh-CN.md](TERMUX.zh-CN.md)。
- `panfrost-9300`：Mali-G720 上的原生 Gallium Panfrost OpenGL 4.6 分支。上次合并 `main` 的提交为 `8a8f36e`（2026-12-07），因此不包含 2026-12-09 到 2026-12-18 的改动。
- `dimensity-9300`：G720 PanVK 适配和 9300 专属实验开关。上次合并 `main` 的提交为 `29e76a4`（2026-12-09）。

`panfrost-g925-gl` 分支已合并进 `main` 并删除。

## 构建与安装

发布页提供预编译安装包。在 Debian 13 arm64 上本地构建：

```bash
# 检查构建依赖
./build.sh --check-deps

# 构建 Release 版 PanVK 驱动和 panvk-kbase-powerd
./build.sh

# 构建 Debug 版驱动并运行宿主单测
./build.sh --profile debug --test

# 构建完整栈并生成两个 .deb 包
./build.sh --deb-full
```

`--deb` 只生成 `mesa-panvk-kbase`，`--deb-full` 同时生成 `mesa-panvk-kbase` 和 `mesa-panfrost-gl-kbase`。`--profile full` 和 `--deb-full` 会编入 KRAID；release 和 debug 配置默认不编入 KRAID，可通过 `--kraid` 启用 KRAID。Termux 安装包由 `termux` 分支上的 `.github/workflows/build-panvk-termux.yml` 构建，详见 [TERMUX.zh-CN.md](TERMUX.zh-CN.md)。

安装本地包并锁定版本，避免被 APT 更新覆盖：

```bash
sudo dpkg -i build/packages/mesa-panvk-kbase_*_arm64.deb build/packages/mesa-panfrost-gl-kbase_*_arm64.deb
sudo apt-mark hold mesa-panvk-kbase mesa-panfrost-gl-kbase
source /etc/profile.d/panvk-kbase.sh
```

基本检查：

```bash
vulkaninfo --summary
vkmark --winsys xcb -p mailbox -s 800x600
PAN_USE_KRAID=0 vkmark --winsys xcb -p mailbox -s 800x600
MESA_LOADER_DRIVER_OVERRIDE=zink GALLIUM_DRIVER=zink glmark2 -s 800x600
```

## 文档

| 文档 | 语言 | 内容 |
|---|---|---|
| [BRANCHES.zh-CN.md](BRANCHES.zh-CN.md) | 中文 / [EN](BRANCHES.md) | 分支布局、标签和同步规则 |
| [ARCHITECTURE.zh-CN.md](ARCHITECTURE.zh-CN.md) | 中文 / [EN](ARCHITECTURE.md) | 后端设计、`powerd`、光线追踪、环境变量和硬件限制 |
| [DEVELOPMENT.zh-CN.md](DEVELOPMENT.zh-CN.md) | 中文 / [EN](DEVELOPMENT.md) | 代码目录、构建、测试、CI 和打包 |
| [STATUS.zh-CN.md](STATUS.zh-CN.md) | 中文 / [EN](STATUS.md) | 当前发布、验证结果、历史基准和未完成项 |
| [CHANGELOG.zh-CN.md](CHANGELOG.zh-CN.md) | 中文 / [EN](CHANGELOG.md) | 发布历史与驱动哈希链 |
| [ROADMAP.zh-CN.md](ROADMAP.zh-CN.md) | 中文 / [EN](ROADMAP.md) | 待办事项和与上游 Mesa 的差异 |
| [TERMUX.zh-CN.md](TERMUX.zh-CN.md) | 中文 / [EN](TERMUX.md) | Termux 安装、OpenGL 与构建说明 |
| [LICENSING.md](LICENSING.md) | EN / 中文 | MIT 许可证、SPDX 文件头和第三方依赖 |
| [Alhkxsj/panvk-kbase-validation](https://github.com/Alhkxsj/panvk-kbase-validation) | EN / 中文 | 真机验收、光线追踪、DVFS 和 VVL 测试套件 |
