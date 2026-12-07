[English](BRANCHES.md) | [简体中文](BRANCHES.zh-CN.md) | [首页](README.zh-CN.md) | [分支](BRANCHES.zh-CN.md) | [架构与参数](ARCHITECTURE.zh-CN.md) | [开发与CI](DEVELOPMENT.zh-CN.md) | [状态与数据](STATUS.zh-CN.md) | [更新日志](CHANGELOG.zh-CN.md) | [路线图](ROADMAP.zh-CN.md) | [许可证](LICENSING.md)

# 分支与标签说明

本仓库（`Alhkxsj/mesa`）包含五个面向不同驱动栈、C 库或芯片平台的分支。切源码或提补丁前先确认对应的目标环境。

## 1. 活跃分支

| 分支 | 维护者 | 目标用户态 | 目标硬件 | 说明 |
|---|---|---|---|---|
| `main` | [@Alhkxsj](https://github.com/Alhkxsj) | Linux arm64 glibc（Debian 13 chroot / 容器） | 主目标：Mali-G925 MC12（天玑 9400+，r49p1）；运行时兼容 Mali-G720 MC12（天玑 9300+，r44） | 主开发与发布分支（PanVK Vulkan 1.4 + Zink OpenGL 4.6）。包含 195 项设备扩展、KRAID Rust 编译器、BVH4/HPLOC/Refit 光追、BC1–BC7 解码、Batch 1–2、12 桶 BO 缓存、Zink 板块 A/B 与 `panvk-kbase-powerd`。 |
| `panfrost-g925-gl` | [@Alhkxsj](https://github.com/Alhkxsj) | Linux arm64 glibc（Debian 13 chroot / 容器） | Mali-G925 MC12（天玑 9400+，MT6991，r49p1）与 Mali-G720 MC12 | **Mali-G925 全栈整合分支（原生 Gallium Panfrost + Zink + PanVK + KRAID）**。在 `main` 基础上合并 `panfrost-9300`、合入 `b0560d0`（EDS3 与 Zink/TC `storeOp` 修复）、在 KRAID 寄存器分配中落地 `force_half_regs`（1024-thread CS 32 寄存器上限），并提供 `./build.sh --profile full` 与 CI `full-o3` 打包。默认仍走 Zink，通过 `MESA_LOADER_DRIVER_OVERRIDE=panfrost` 按需启用原生 Panfrost（`PAN_MESA_DEBUG=gl3` 暴露 GL 3.3 + GL 4.3–4.6 扩展）。 |
| `panfrost-9300` | [@fengyun-shaohua](https://github.com/fengyun-shaohua) | Linux arm64 glibc（Debian / Anland） | Mali-G720 MC12（天玑 9300+，MT6989，r44） | **原生 Gallium Panfrost OpenGL 4.6 on `mali_kbase` CSF** 分支。在持续同步 `main` 的基础上，直接为原生 Panfrost 驱动解锁 OpenGL 4.3–4.6（`ARB_base_instance`、`ARB_shader_draw_parameters`、SoftFP64 `ARB_gpu_shader_fp64`/`ARB_vertex_attrib_64bit`、`ARB_query_buffer_object`、1024-thread CS、多核 `OCCLUSION_PREDICATE` 修复、原生 Panfrost `powerd` 遥测与纯 tile-writeback 批优化）。 |
| `dimensity-9300` | [@fengyun-shaohua](https://github.com/fengyun-shaohua) | Linux arm64 glibc（Debian / Anland） | Mali-G720 MC12（天玑 9300+，MT6989，r44 / UAPI 1.21） | 天玑 9300+ PanVK 适配与调优分支。通用改动（G720 ID、r44 UAPI 与 KCPU fence 兼容、SLC、DVFS、WFE/ISB 自旋、64-bit split 去重等）均已合入 `main`；分支仅保留少量 9300 专属实验开关（如 `PANVK_FORCE_BC`）。 |
| `termux` | [@Alhkxsj](https://github.com/Alhkxsj) | Android Termux 原生（Bionic libc，非 chroot） | Mali-G925 MC12 | 基于 `20261203-5`（`ccb8bdf`）叠加 Bionic 兼容补丁（`6ef838e`，移除 glibc 依赖、适配 Termux 与 `adpkg`）。尚未同步 `main` 后续的 KRAID、Batch 1–3 与 `powerd`。 |

## 2. 里程碑标签

| Tag | 提交 | 所在分支 | 说明 |
|---|---|---|---|
| `debian-13-26.3.0-devel` | `ccb8bdf` | `main` 历史快照 | `20261203-5` 纯 C/Bifrost 基线快照（含 BC1–BC7、Valhall 调度与 CSF 热路径优化，在接入 KRAID 和 Batch 1–3 之前）。 |
| `termux-26.3.0-devel` | `6ef838e` | `termux` | Termux 原生 Bionic 可构建快照（`ccb8bdf` + `6ef838e`）。 |
| `g925-adpkg-26.3.0-devel` | `6ef838e` | `termux` | 面向 Mali-G925 的 `adpkg` 打包快照，与 `termux-26.3.0-devel` 同提交。 |

## 3. 分支选择

- **Debian / Ubuntu arm64（glibc chroot / 容器，PanVK Vulkan 1.4 + Zink GL 4.6）**：无论天玑 9400/9400+（G925）还是天玑 9300/9300+（G720），直接使用 `main`。
- **天玑 9400/9400+（G925）全栈（原生 Gallium Panfrost + Zink + PanVK + KRAID）**：使用 `panfrost-g925-gl`（`./build.sh --profile full`）。
- **天玑 9300/9300+ 原生 Gallium Panfrost OpenGL 4.6（不走 Zink）**：使用 `panfrost-9300`。
- **仅复现 9300 历史实验开关（如 `PANVK_FORCE_BC`）**：参考 `dimensity-9300`。
- **Android Termux 原生（Bionic，非 chroot）**：使用 `termux`。若要在 Bionic 上用最新的 `main` 特性，需要另建分支把 `6ef838e` rebase 到 `main` HEAD 并重新验证 Bionic 编译。

## 4. 同步规则

1. **上游 Mesa 基线**：从上游 Mesa `e54b94fd`（2026-10-14，`26.3.0-devel`）分叉，并陆续回迁了至 `be9c2e25`（2026-12-02）期间的 58 笔性能/正确性补丁以及 KRAID 编译器（见 [ROADMAP.md](ROADMAP.zh-CN.md)）。
2. **`dimensity-9300` → `main`**：对 Valhall 和 MTK kbase 通用的修改统一合入 `main`，由运行时 `prod_id`（`PAN_PROD_ID(12, 8, 0)` / `PAN_PROD_ID(13, 8, 0)`）和 kbase UAPI 版本（`>= 1.18`）自动区分芯片，不维护两套并行核心代码。
3. **配套仓库**：
   - 真机验收与探针：[Alhkxsj/panvk-kbase-validation](https://github.com/Alhkxsj/panvk-kbase-validation)
   - Wayland 零拷贝显示桥接：[Alhkxsj/anland (`feat/mtk-mali-kbase`)](https://github.com/Alhkxsj/anland)
