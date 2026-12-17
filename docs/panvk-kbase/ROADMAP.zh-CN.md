[English](ROADMAP.md) | [简体中文](ROADMAP.zh-CN.md) | [首页](README.zh-CN.md) | [分支](BRANCHES.zh-CN.md) | [架构与参数](ARCHITECTURE.zh-CN.md) | [开发与CI](DEVELOPMENT.zh-CN.md) | [状态与数据](STATUS.zh-CN.md) | [更新日志](CHANGELOG.zh-CN.md) | [路线图](ROADMAP.zh-CN.md) | [Termux](TERMUX.zh-CN.md) | [许可证](LICENSING.md)

# 路线图

本页列出待办事项以及与上游 Mesa 的主要差异。已完成的改动见 [CHANGELOG.zh-CN.md](CHANGELOG.zh-CN.md)，验证结果见 [STATUS.zh-CN.md](STATUS.zh-CN.md)。

## 待办事项

| 领域 | 当前状态 | 下一步 |
|---|---|---|
| 其他 GPU/UAPI 路径 | G1（1.36/1.38）、G715（1.18/1.38）、G710（1.14/1.18）、G610（1.18）和 G615（1.20–1.21）路径已实现，但只做过源码核对和主机侧模拟测试 | 在真机上验证，并将结果记录到 STATUS |
| Mali-G720 验证 | 在 `main` 上可运行（UAPI 1.21）；尚未完成完整测试矩阵 | 在 G720 上运行 CTS、光线追踪、`panvk-kbase-powerd`、WSI 和 Zink 测试 |
| Termux 验证 | 当前安装包为 `termux20261218.7`；profile 已启用 `panvk-kbase-powerd`，驱动源码与 `termux20261217.6` 相同。`termux20261217.5` 在 G925 上通过 vkmark | 对当前安装包和其他 SoC 重新进行硬件验证 |
| 受控性能测试 | 最近一次 `vkmark` A/B 早于当前安装包；测试主机上的 `vkmark` 目前报 `ErrorExtensionNotPresent` | 在可用的 Vulkan 实例上重跑，并记录构建版本 |
| 分支同步 | `panfrost-9300` 上次合并 `main` 为 `8a8f36e`；`dimensity-9300` 为 `29e76a4` | 按需将 `main` 合入这两个分支 |
| `vertexPipelineStoresAndAtomics` | 受 Mali-G925 的 `TILER_OOM` 重试行为影响，保持默认关闭 | 检查 tiler heap 或调度器改动能否使默认开启变得安全 |
| 原生 Panfrost OpenGL | `main` 提供 OpenGL 3.3 / GLES 3.1；`panfrost-9300` 在 Mali-G720 上提供 OpenGL 4.6 | 只移植低风险扩展；不计划做 compute GS/Tess |
| 应用兼容性 | 已有 BC1–BC7 解码和计算光追；DXVK、Box64/Wine 和模拟器覆盖有限 | 测试更多应用并记录失败案例 |
| 光线追踪 | 计算着色器 BVH4 路径，含 HPLOC 和 BLAS Refit | 评估 `VK_KHR_ray_tracing_pipeline`；硬件 RTU 需等待 Arm 公开 ISA 和 BVH 格式 |
| Sparse Binding 与固定 GPU VA | MediaTek `mali_kbase` 1.30 不支持 | 如果内核提供所需 ioctl，再重新评估 |
| Anland Wayland 桥接 | 零拷贝路径可用；桌面合成器工作暂停 | 向上游提交 Anland 改动；恢复合成器工作时再测 KWin 缩放和旋转 |

## 实现里程碑

以下条目记录已实现的改动，不构成当前版本的验证结论；当前验证结果见 [STATUS.zh-CN.md](STATUS.zh-CN.md)。

- UAPI 1.12–1.38 支持，包括 1.35 的 CS_USER 偏移、按 UAPI 选择的 CSG 布局回退和 MediaTek PBHA 回退（`3574de8`）。
- `termux` 分支合并 `main`，并改用 CI 构建的 `.deb`（`3119e5c`、`29c9e79`）。
- 2026-12-09 到 2026-12-15 的 `main` 系列改动，包括多 SoC 与 WSI、双队列纯图形提交、延迟 Clear 与 Render Pass 合并、KRAID 和 Zink 热路径优化，以及 `-23` 到 `-25` 的性能项。
- Vulkan 1.4 支持、196 项设备扩展、Batch 1–3、BVH4/HPLOC/Refit 计算光追、GPU 计算 BC1–BC7 解码、原生 ASTC 3D、VRS 和 DVS。
- 在编入 KRAID 的构建和 Debian 安装包配置中，CSF Valhall 默认使用 KRAID；已实现 14 桶 BO 缓存、MediaTek SLC 和 `panvk-kbase-powerd` 调频/温控仲裁器。
- 2026-12-08 跨驱动审计确定的改进已合入 `main`；具体内容和测量数据见提交历史和 [CHANGELOG.zh-CN.md](CHANGELOG.zh-CN.md)。
- `panfrost-g925-gl` 已合并进 `main` 并删除。

## 与上游 Mesa 的差异

- 分叉起点：上游 Mesa `e54b94fd`（2026-10-14，`26.3.0-devel`）。截至 `be9c2e25`（2026-12-02）期间选取的上游改动（含 KRAID）已回迁到 `main`。
- 本 fork 独有的代码：
  1. `mali_kbase` CSF 后端、14 桶 BO 缓存、MediaTek SLC 绑定和 `panvk-kbase-powerd`。
  2. 默认开启的 GS/TES、4 流 XFB、`multiViewport`、`shaderCullDistance`、`fillModeNonSolid`、计算 BC1–BC7 解码，以及 BVH4/HPLOC/Refit 计算光追。
  3. 无 DRM 的 Wayland/X11 EGL `kopper` 零拷贝、受作用域限制的 X11 `IMMEDIATE` 和 Zink 热路径改动。
- 从上游更新时，Mesa 的 WSI、EGL、Zink、PanVK 命令录制和 KRAID 热路径改动最容易产生合并冲突。
