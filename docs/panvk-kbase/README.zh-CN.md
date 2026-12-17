[English](README.md) | [简体中文](README.zh-CN.md) | [分支拓扑](BRANCHES.zh-CN.md) | [架构与参数](ARCHITECTURE.zh-CN.md) | [开发与CI](DEVELOPMENT.zh-CN.md) | [状态与数据](STATUS.zh-CN.md) | [更新日志](CHANGELOG.zh-CN.md) | [路线图](ROADMAP.zh-CN.md) | [Termux](TERMUX.md) | [许可证](LICENSING.md)

# PanVK & Panfrost `mali_kbase` CSF 后端

基于 Mesa `26.3.0-devel` 的独立 fork，直接从 Linux arm64 用户态（Android chroot / 容器）对接 Arm 厂商内核驱动 `mali_kbase` CSF（`/dev/mali0`），不依赖 DRM/`panthor`。支持 PanVK Vulkan 1.4、Zink OpenGL 4.6 / GLES 3.2，以及 `panfrost-g925-gl` / `panfrost-9300` 分支上的原生 Gallium Panfrost OpenGL/GLES。

与上游 Mesa、Arm、联发科和 Khronos 无关；驱动上报 `conformanceVersion = 0.0.0.0`，未申请 Khronos 一致性认证。本 fork 的问题请不要提给上游 Mesa GitLab。

## 当前支持范围

主开发与测试硬件是 **Mali-G925-Immortalis MC12**（天玑 9400+ / MT6991，`mali_kbase` r49p1，UAPI `1.30`），同时在运行时兼容 **Mali-G720-Immortalis MC12**（天玑 9300+ / MT6989，`mali_kbase` r44，UAPI `>= 1.18`）：

- **内核兼容层**：支持 UAPI `1.12`–`1.38`；按内核版本探测 120/112/40/32 字节 CSG 创建布局，带 1.18/1.6 与旧版 `MEM_ALLOC` 回退，并适配 MTK PBHA 的 `MEM_IMPORT`/`MEM_ALLOC_EX` 变体。v12 之前按 96 个 CS 寄存器上报，补上了 G710（Pixel 7，UAPI `1.14`）型号。
- **Vulkan 1.4**：当前 `main` 暴露 **195** 项设备扩展，支持 4 档 API 版本回退（`1.4` → `1.0`）排查兼容问题。
- **Zink（OpenGL 4.6 / GLES 3.2）**：支持 S3TC / RGTC / BPTC、`GL_KHR_shader_subgroup`、EDS3/GPL fast-linking 和 UMA 无停顿 BO shadowing。
- **双 Valhall 着色器编译器**：默认 Bifrost C，可通过 `PAN_USE_KRAID=all|cs|vs,fs` 切换到 KRAID Rust 编译器（arm64 GitHub Actions CI 自动构建双档产物）。
- **纯计算着色器光线追踪**：支持 `VK_KHR_acceleration_structure`、`VK_KHR_ray_query`、`VK_KHR_ray_tracing_position_fetch`、`VK_KHR_deferred_host_operations`。`main` HEAD 已升级到 4 叉 BVH4 + HPLOC + 64-bit Morton + 自底向上 BLAS Refit（`panvk-bvh-v2`），不依赖 CPU 回退。
- **Valhall 特性与显示/平台适配**：原生 ASTC 3D（30 种格式）、原生硬件 VRS（7 档速率）、第 5 代 DVS、v13 HSR prepass、4 流 GS/XFB、多视图 GS/TES、PatchList Restart、GPU Compute BC1–BC7 解码、天玑 SLC（`group 6`，含 Tiler Heap）、12 桶 kbase BO 缓存、独立的 `panvk-kbase-powerd` 连续调频/温控仲裁器，以及 X11 DRI3（`raw`/`std`）和无 DRM Wayland `kopper`。

## 已知边界（不支持或默认关闭）

- **无硬件 RTU 加速**：Arm 未公开 Valhall / 第 5 代硬件 RTU 的 ISA 编码和 BVH 节点格式，光线追踪全部走 GPU 计算着色器。
- **无 Sparse Binding / 固定 GPU VA**：天玑 `mali_kbase` 1.30 内核拒绝 `MEM_ALIAS` 空洞和 `BASE_MEM_FIXED`，因此不暴露稀疏绑定与 `captureReplay` 固定地址特性。
- **无 `smoothLines`、`stippled*Lines`、`shaderFloat64`、`protectedMemory`**：硬件缺失或 Linux chroot 无法访问 TEE 受保护提交路径。
- **`vertexPipelineStoresAndAtomics` 默认关闭**：Mali-G925 在 `TILER_OOM` 时存在极低概率的 256 顶点组重试，保留 `PANVK_KBASE_EXPERIMENT=vertexPipelineStoresAndAtomics` 手动开启。

## 整体结构

```text
Vulkan 应用 / Zink (OpenGL 4.6 / GLES 3.2) / DXVK / 引擎
                          │
            libvulkan_panfrost_kbase.so
  ┌───────────────────────┴───────────────────────┐
  │ PanVK Frontend + NIR Lowering                 │
  │  • BVH4/HPLOC/Refit RT · BC1-7 Decode · VRS   │
  │  • FAU Push-UBO · FS Lazy Variants · TBDR     │
  ├───────────────────────┬───────────────────────┤
  │ Bifrost (C, 默认)     │ KRAID (Rust, 可选)    │
  └───────────┬───────────┴───────────┬───────────┘
              ▼                       ▼
┌───────────────────────────┐   ┌───────────────────────────┐
│ pan_kmod kbase CSF        │   │ WSI (X11 DRI3 / Wayland)  │
│  • Ring / Queue / WFE-ISB │   │  • raw/std DRI3           │
│  • 12-Bucket BO Cache     │   │  • DRM-less kopper        │
│  • MTK SLC (group 6)      │   │  • KCPU sync_file         │
└─────────────┬─────────────┘   └───────────────────────────┘
              │
     /dev/mali0 (kbase)         @panvk-kbase-powerd (SOCK_SEQPACKET)
                                  └─ panvk-kbase-powerd + guardian
                                     52-OPP Energy Model / IPA PID
                                     GED + DVFSRC DDR
```

## 维护与硬件支持

| 分级 | 维护者 | 分支 | GPU / SoC | 内核接口 | 验证范围 |
|---|---|---|---|---|---|
| 主目标 | [@Alhkxsj](https://github.com/Alhkxsj) | `main`, `panfrost-g925-gl`, `termux` | Mali-G925 MC12（天玑 9400+，MT6991） | `mali_kbase` r49p1（UAPI 1.30） | 完整实机 CTS、VVL、光追、Zink、原生 Panfrost、DVFS、WSI |
| 兼容支持 | [@fengyun-shaohua](https://github.com/fengyun-shaohua) | `panfrost-9300`, `dimensity-9300`（通用改动已并入 `main`） | Mali-G720 MC12（天玑 9300+，MT6989） | `mali_kbase` r44（UAPI 1.21） | `main` 运行时兼容 G720 与 r44；`panfrost-9300` 另提供原生 Gallium Panfrost OpenGL 4.6 |

分支与标签差异见 [BRANCHES.zh-CN.md](BRANCHES.zh-CN.md)。

## 构建与安装（Debian 13 arm64）

```bash
# 检查编译依赖
./build.sh --check-deps

# 构建 Release (-O3) 驱动与 panvk-kbase-powerd
./build.sh

# 构建 Debug (-O0，开启断言) 并运行宿主单测
./build.sh --profile debug --test

# 同时构建 -O3/-O0 并生成本地 .deb
./build.sh --profile both --deb
```

如需本地启用 KRAID（`-Dpanfrost-rust=true`）或单独构建 Zink，见 [DEVELOPMENT.zh-CN.md](DEVELOPMENT.zh-CN.md)。

安装 `.deb` 并锁定包版本，防止 APT 用 Debian 上游 `mesa-vulkan-drivers` 覆盖：

```bash
sudo dpkg -i build/packages/mesa-panvk-kbase_*_arm64.deb
sudo apt-mark hold mesa-panvk-kbase
```

安装内容包括：
- `/usr/lib/aarch64-linux-gnu/libvulkan_panfrost_kbase.so`
- `/usr/lib/aarch64-linux-gnu/panvk-kbase-powerd`
- `/usr/share/vulkan/icd.d/panfrost_kbase_icd.aarch64.json`
- `/etc/profile.d/panvk-kbase.sh`

## 基本验证

```bash
# 查看设备与扩展列表
vulkaninfo --summary

# X11 Vulkan 基准（默认 Bifrost / 切换 KRAID）
vkmark --winsys xcb -p mailbox -s 800x600
PAN_USE_KRAID=all vkmark --winsys xcb -p mailbox -s 800x600

# Zink (OpenGL 4.6)
MESA_LOADER_DRIVER_OVERRIDE=zink GALLIUM_DRIVER=zink glmark2 -s 800x600

# 独立真机验收套件
git clone https://github.com/Alhkxsj/panvk-kbase-validation.git
cd panvk-kbase-validation && make && ./scripts/run-acceptance.sh --fast /tmp/accept-out
```

## 文档导航

| 文档 | 内容 |
|---|---|
| [BRANCHES.zh-CN.md](BRANCHES.zh-CN.md) | `main`、`panfrost-9300`、`dimensity-9300`、`termux` 分支与标签说明 |
| [ARCHITECTURE.zh-CN.md](ARCHITECTURE.zh-CN.md) | 各子系统实现细节、`powerd` 调频模型、BVH4 光追、全部环境变量与硬件/内核边界 |
| [DEVELOPMENT.zh-CN.md](DEVELOPMENT.zh-CN.md) | 代码目录导航、本地/离线 KRAID/Zink 构建、`powerd` 运维、测试与打包 |
| [STATUS.zh-CN.md](STATUS.zh-CN.md) | 当前装机版本（`20261207-1`）、相对 `20261206-9` 的新增内容、实测数据与特性覆盖表 |
| [CHANGELOG.zh-CN.md](CHANGELOG.zh-CN.md) | 历史版本变更记录与 SHA-256 替换链 |
| [ROADMAP.zh-CN.md](ROADMAP.zh-CN.md) | 待办事项与上游 Mesa 对比记录 |
| [TERMUX.md](TERMUX.md) | Termux 原生（bionic）构建与运行说明（无需 chroot） |
| [LICENSING.md](LICENSING.md) | MIT 许可证说明、SPDX 文件头规范与第三方依赖 |
| [Alhkxsj/panvk-kbase-validation](https://github.com/Alhkxsj/panvk-kbase-validation) | 配套真机验收、光追基准、DVFS/DDR 与 VVL 测试套件 |
