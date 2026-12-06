[English](README.md) | [简体中文](README.zh-CN.md) | [分支拓扑](BRANCHES.md) | [架构与参数](ARCHITECTURE.md) | [开发与CI](DEVELOPMENT.md) | [状态与数据](STATUS.md) | [路线图](ROADMAP.md) | [许可证](LICENSING.md)

# PanVK `mali_kbase` CSF 后端驱动

[![Vulkan](https://img.shields.io/badge/Vulkan-1.4%20(195%20ext)-AC162C)](#核心能力总览main-分支)
[![Primary GPU](https://img.shields.io/badge/Primary%20GPU-Immortalis--G925%20MC12-0091BD)](#维护者与硬件支持层级)
[![Also Supported](https://img.shields.io/badge/Supported-Immortalis--G720%20MC12-4B7BEC)](#维护者与硬件支持层级)
[![Compilers](https://img.shields.io/badge/Compilers-Bifrost%20%2B%20KRAID%20(Rust)-CE422B)](#核心能力总览main-分支)
[![License: MIT](https://img.shields.io/badge/License-MIT-2EA44F.svg)](LICENSING.md)

本仓库（`Alhkxsj/mesa`）是基于 Mesa `26.3.0-devel` 的工程级分叉，实现了直接运行在 Arm 厂商闭源 **`mali_kbase` CSF** 内核驱动（`/dev/mali0`）之上的独立 **PanVK Vulkan 1.4**（及基于 Zink 的 OpenGL 4.6 / GLES 3.2）图形驱动，无需内核 DRM/`panthor`。

> **合规与独立性声明**：本项目为独立社区分叉，**不属于**上游 Mesa，亦与 Arm、联发科、Khronos 无隶属关系。驱动上报 `conformanceVersion = 0.0.0.0`，不宣称 Khronos 官方一致性认证。

---

## 核心能力总览（`main` 分支）

| 能力维度 | 当前交付状态（Mali-G925 MC12 实机验收） |
|---|---|
| **Vulkan API 与扩展** | **Vulkan 1.4** · **195 项设备扩展** · 4 档 API 版本显式回退（`1.4` → `1.0`） |
| **OpenGL / GLES（Zink）** | **OpenGL 4.6** / **OpenGL ES 3.2**（解锁 `S3TC`/`RGTC`/`BPTC` 与 `GL_KHR_shader_subgroup`，内置按需惰性重排） |
| **双 Valhall 编译器** | 默认 **Bifrost** + 内置 **KRAID** Rust 新一代编译器（运行时 `PAN_USE_KRAID=all\|cs\|vs,fs` 零风险切换），云端 arm64 CI 自动构建 |
| **纯 GPU 光线追踪（Batch 3）** | **100% GPU Compute BVH + GPU 着色器光线查询**（`VK_KHR_acceleration_structure`、`VK_KHR_ray_query`、`VK_KHR_ray_tracing_position_fetch`、`VK_KHR_deferred_host_operations`；零 CPU 回退；**KRAID 光追 CTS 730/730 全绿**；1280×720 多反射实景 **`212.9 FPS / 472.3 MRays/s`**） |
| **Valhall 硬件原生特性（Batch 1–2）** | 原生 **ASTC 3D**（全部 30 种 LDR/sRGB/HDR 格式）、原生硬件 **VRS**（`VK_KHR_fragment_shading_rate` 7 档速率）、**4 流 GS/XFB**（`geometryStreams`）、**Multiview GS/TES**、**PatchList Restart**、**纯 GPU Compute BC1–BC7** 透明解码、`robustImageAccess2`、`shaderDeviceClock`、`VK_EXT_present_timing` |
| **天玑平台与显示链路** | 联发科 **SLC（`group 6`）**、ACE-Lite `IO_COHERENT` `cntvct_el0 + 4×ISB` 零 vDSO 自旋等待、**GED GPU + DCS 12 核 + LPDDR5X-9600** 双 `flock` 协同提频与退出恢复；X11 DRI3（`raw`/`std` + 6 缓冲 `IMMEDIATE` 合并）与 Wayland DRM-less `kopper` 零拷贝 |

---

## 维护者与硬件支持层级

| 支持层级 | 维护者 | 负责分支 | GPU 型号 | SoC / 实机设备 | 内核接口 | 验证范围 |
|---|---|---|---|---|---|---|
| **主目标（Primary）** | **[@Alhkxsj](https://github.com/Alhkxsj)** | `main`、`termux` | **Immortalis-G925 MC12**（`Mali-G925-Immortalis MC12`） | 天玑 9400+（`MT6991`，一加 Ace 5 至尊版 / `PLC110`） | `mali_kbase` r49p1 CSF（UAPI `1.30`） | 全套 CI + 真机验收（195 扩展、KRAID、Batch 1–3、纯 GPU 光追、DVFS、VVL） |
| **兼容支持（协维）** | **[@fengyun-shaohua](https://github.com/fengyun-shaohua)** | `dimensity-9300` *(核心补丁已合入 `main`)* | **Immortalis-G720 MC12**（`Mali-G720-Immortalis MC12`） | 天玑 9300+（`MT6989`） | `mali_kbase` r44 CSF（UAPI `1.21` / `>= 1.18`） | `main` 运行时兼容（G720 ID、r44 UAPI、SLC、GED/DDR DVFS）；Batch 1–3 与光追待 G720 实机复核 |

---

## 分支与平台矩阵

仓库各分支对应不同的目标 C 库、SoC 与验证阶段。完整差异、标签说明与选型决策树详见 **[BRANCHES.md](BRANCHES.md)**：

| 分支 / 标签 | 目标用户态 | 主目标硬件（及兼容范围） | 定位 |
|---|---|---|---|
| **`main`** *(推荐)* | Linux arm64 **glibc**（Debian 13 chroot / Linux 容器） | **主目标：Immortalis-G925 MC12**（天玑 9400+，r49p1）；运行时兼容 Immortalis-G720 MC12（r44） | 主开发与发布干线：完整 195 扩展、KRAID、Batch 1–3（含纯 GPU 光追）、MTK DVFS |
| **`dimensity-9300`** | Linux arm64 **glibc** | **Immortalis-G720 MC12**（天玑 9300+，kbase r44） | 天玑 9300+ 平台适配与调优分支（核心补丁均已合入 `main`） |
| **`termux`**（`termux-26.3.0-devel`） | Android **Termux 原生（Bionic libc）** | **主目标：Immortalis-G925 MC12**（Valhall CSF） | 基于 `debian-13-26.3.0-devel`（`20261203-5`）的 Bionic 兼容与 `adpkg` 打包分支 |

---

## 快速开始

### 1. 依赖检查（Debian 13 arm64）

```bash
./build.sh --check-deps
```

如需启用 **KRAID**（`-Dpanfrost-rust=true`）与 **GPU 光追 BVH 着色器**（`-DPANVK_HAS_RT=1`），须安装 `glslang-tools`、`spirv-tools`、`rustc`、`cargo`、`bindgen`（完整包列表见 [`.github/workflows/build-panvk-kraid.yml`](../../.github/workflows/build-panvk-kraid.yml)）。

### 2. 编译与宿主单测

```bash
# 默认 Release (-O3) 构建（同级存在 ../mesa-port-builds 时复用，否则输出至 ./build）
./build.sh

# Debug (-O0，开启完整 NIR/驱动断言) + 87 项 pan-kmod-host 宿主单测
./build.sh --profile debug --test

# -O3 / -O0 双档构建并打出本地 .deb 安装包
./build.sh --profile both --deb
```

> 云端 arm64 KRAID 双档构建与单测（`pan-kmod-host` 87/87、`bifrost_tests`、`valhall_tests`、`kraid_test`）由 GitHub Actions 工作流 `build-panvk-kraid.yml` 自动化执行。

### 3. 安装与 APT 锁包

```bash
sudo dpkg -i build/packages/mesa-panvk-kbase_*_arm64.deb
sudo apt-mark hold mesa-panvk-kbase
```

安装包落盘 `/usr/lib/aarch64-linux-gnu/libvulkan_panfrost_kbase.so`、ICD 声明 `/usr/share/vulkan/icd.d/panfrost_kbase_icd.aarch64.json` 以及环境变量脚本 `/etc/profile.d/panvk-kbase.sh`。

### 4. 运行与真机验证

```bash
# Vulkan 1.4 信息与基准测试
vulkaninfo --summary
vkmark --winsys xcb -p mailbox -s 800x600

# 运行时切换 KRAID Rust Valhall 编译器
PAN_USE_KRAID=all vkmark --winsys xcb -p mailbox -s 800x600

# 通过 Zink 运行 OpenGL 4.6 / GLES 3.2
MESA_LOADER_DRIVER_OVERRIDE=zink GALLIUM_DRIVER=zink glmark2 -s 800x600

# 独立真机验证套件（1280×720 光追、DDR/GPU 提频、VVL、CTS、泄漏与 X11 DRI3）
git clone https://github.com/Alhkxsj/panvk-kbase-validation.git
cd panvk-kbase-validation && make && ./scripts/run-acceptance.sh --fast /tmp/accept-out
```

---

## 文档导航

| 文档 | 内容定位 |
|---|---|
| **[README.md](README.md)** | 英文主入口 |
| **[BRANCHES.md](BRANCHES.md)** | 全部分支与发布标签拓扑（`main` / `dimensity-9300` / `termux`）、选型决策树与合入策略 |
| **[ARCHITECTURE.md](ARCHITECTURE.md)** | 系统分层架构图、CSF / KRAID / 光追 / VRS / ASTC 3D / DVFS 子系统实现、环境变量全表与硬件/内核边界 |
| **[DEVELOPMENT.md](DEVELOPMENT.md)** | 工程规范（E1–E5 证据分级）、本地与 CI 构建、单测、真机验收、打包锁包与排障手册 |
| **[STATUS.md](STATUS.md)** | 当前交付身份、SHA-256 替换链、CTS 逐项数据与真机基准纪录 |
| **[ROADMAP.md](ROADMAP.md)** | 严格顺序路线图与 Mesa 上游增量对比清单 |
| **[LICENSING.md](LICENSING.md)** | MIT 许可、SPDX 文件头规范与第三方依赖说明 |
| **[Alhkxsj/panvk-kbase-validation](https://github.com/Alhkxsj/panvk-kbase-validation)** | 独立真机验收、1280×720 GPU 光追基准、DVFS/DDR 频率探测与 VVL 套件仓库 |
