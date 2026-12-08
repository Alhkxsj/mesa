[English](ROADMAP.md) | [简体中文](ROADMAP.zh-CN.md) | [首页](README.zh-CN.md) | [分支](BRANCHES.zh-CN.md) | [架构与参数](ARCHITECTURE.zh-CN.md) | [开发与CI](DEVELOPMENT.zh-CN.md) | [状态与数据](STATUS.zh-CN.md) | [更新日志](CHANGELOG.zh-CN.md) | [路线图](ROADMAP.zh-CN.md) | [许可证](LICENSING.md)

# 路线图与上游 Mesa 对比

本页跟踪当前开发事项的完成状态，以及与上游 Mesa 的主要差异。

---

## 1. 工作项状态

| # | 事项 | 状态 | 已完成内容 | 后续 / 遗留 |
|---:|---|---|---|---|
| 1 | **Anland Wayland 零拷贝闭环** | 已点亮，暂缓桌面合成器 | 驱动侧 `VK_KHR_wayland_surface` + DRM format modifiers + DRM-less `kopper` + KCPU `sync_file` 全通；`Alhkxsj/anland@feat/mtk-mali-kbase`（`f18ba72`）在真机跑通 122.1 FPS 零拷贝链路 | 向上游 Anland 提 PR；后续启用桌面合成器时补测 KWin 缩放与旋转重连 |
| 2 | **PanVK / CSF / Zink / KRAID 性能持续优化** | 持续推进 | 已落地：上游 58 笔 + 2026-12 回迁（`20e4585`：v12+ `ST_CHECKED`、`nir_opt_offsets`、`opt_fuse`、`MKVEC.v2i16`、`has_uclz`、Spill 循环优化、`wild-life-mediump`、`pan_nir_lower_subgroups`、`DEFERRED_SYNC` timestamp 屏障）、MTK SLC（含 Tiler Heap）、12 桶 BO 缓存、52 档能量模型 `panvk-kbase-powerd`、CSF 子队列精细屏障 + Timeline 融合、VS/FS/Compute FAU Push-UBO（16 KiB + 64B 突发）、DVS + HSR + FS 懒编译 + `U_INTERLEAVED` 压缩块、Draw/Dispatch 热路径 + WLS 复用（`6a49367`）、KRAID Valhall NIR + 全局 CFG scoreboard + 32-reg 重算（`2b229dd`）、Zink 板块 A/B（`068d491` + `97e027a`） | 见下方「§1.1 短平快高回报计划清单」 |
| 3 | **GPU Compute BC1–BC7 解码 & 重负载兼容** | BC1–BC7 完成 | `20261203-4` 完成双平面 GPU Compute BC1–BC7 解码（CTS 898/898 PASS），解锁 Zink S3TC/RGTC/BPTC | 补充 DXVK / Box64+Wine / 模拟器实际应用兼容测试 |
| 4 | **光栅化剩余项（`smoothLines`、`stippled*Lines`）** | 跳过（硬件缺失） | 非实心多边形、`rectangularLines`、`bresenhamLines`、`shaderClipDistance`/`shaderCullDistance`、`multiViewport`、GS/TES 已完成 | `v13.xml` 确认 Mali-G925 无硬件点画与平滑线光栅器 |
| 5 | **固定 GPU VA（`captureReplay` / `EXT_map_memory_placed`）** | 跳过（内核不支持） | — | MTK kbase 1.30 `MEM_ALLOC_EX` 拒绝 `BASE_MEM_FIXED` / `BASE_MEM_FIXABLE` |
| 6 | **Sparse Binding / Residency** | 跳过（内核不支持） | — | MTK kbase 1.30 `MEM_ALIAS` 拒绝 0-handle 稀疏空洞 |
| 7 | **Batch 1（Multiview GS/TES、PatchList Restart、EDS3 Neg1to1、DeviceClock、PresentTiming）** | 完成（`20261205-3`） | 全部 6 项在 `-O0`/`-O3`/KRAID CTS 0 Fail | — |
| 8 | **Batch 2（原生 ASTC 3D、原生 HW VRS、robustImageAccess2、4 流 GS/XFB）** | 完成（`20261205-4`） | 全部 5 项在 `-O0`/`-O3`/KRAID CTS 0 Fail | — |
| 9 | **Batch 3（纯 GPU 光追：`AS` + `ray_query` + `position_fetch` + BVH4/HPLOC/Refit）** | 完成（`20261205-5` 首版，`050ab38` v2） | 首版 LBVH + `ray_query`（`20261205-5`）；`050ab38` 升级至 4 叉 AoS BVH4 + HPLOC + 64-bit Morton + cull flags + 自底向上 BLAS Refit（`panvk-bvh-v2`，RT CTS 882/882 PASS） | 如后续需要可评估 `VK_KHR_ray_tracing_pipeline`；Valhall 硬件 RTU 需等待 Arm 公开 ISA 后再议 |
| 10 | **跨平台与分支同步** | 待办 | `main` 已运行时兼容 G720 + r44 | 在天玑 9300+（G720）补跑 Batch 1–3 与光追回归；将 `termux` 分支的 Bionic 补丁（`6ef838e`）rebase 到最新 `main` |

### 1.1 下一阶段短平快高回报计划清单（2026-12-08 审计定稿）

| 优先级 | 计划项 | 为什么值得做（可行性已核实） | 预估周期 |
|---:|---|---|---|
| **P1** | **AFBC 实际命中率审计 + AFRC 评估** | PanVK 默认已开 AFBC，但 Zink 的 `STORAGE`/`MUTABLE`/`HOST_TRANSFER` usage 或交换链易导致静默回退到非压缩 `U_INTERLEAVED`；核查 Zink FBO / WSI 的 AFBC 命中率，并评估 G925 v13 硬件 AFRC（[pan_afrc.h](../../src/panfrost/lib/pan_afrc.h)）对只读纹理的可行性。 | 短（数小时） |
| **P1** | **上游 `!47040` Push Descriptor 简化 + 描述符 CPU 开销核查** | 回迁上游 `panvk: simplify push sets`（`!47040`），减少高 DrawCall 负载（Zink / DXVK / 游戏）在描述符更新与绑定上的 CPU 开销。 | 短（1–2 小时） |
| **P2** | **磁盘着色器缓存命中率与 GPL 热启动实测** | `panvk_physical_device.c` 已为 kbase 接通 `disk_cache`（且区分 KRAID/Bifrost），需在 Zink `glmark2` / Godot / 实际游戏上验证冷热启动缓存命中率与编译停顿是否真正归零。 | 短（1 小时） |
| **P2** | **CPU-GPU 同步气泡与 Zink 翻译层瓶颈分离** | 排查真实负载里残留的同步等待（`vkDeviceWaitIdle`、Zink `flush_batch(wait=true)`、多余 Render Pass 切分与过重 Barrier），对比同场景原生 Vulkan vs Zink vs 原生 Panfrost 帧时分布。 | 短（半天） |
| **P3** | **原生 Gallium Panfrost 轻量扩展补齐（可选）** | 不硬啃 1,500–2,500 行的 Compute GS/Tess（桌面 GL 4.6 由默认 Zink 覆盖）；按需可补几个百行级小扩展（如 `GL_EXT_YUV_target`、`ARB_draw_buffers_blend`、`ARB_sample_shading` 等）。 | 短（按需单项） |

> **已核实排除（不列入计划）**：① 骁龙 Turnip 的 `GMEM ↔ Sysmem` 动态切换（Mali-G925 为纯硬件 TBDR，硅片无 Sysmem 立即渲染模式；Mali 侧对应项 Tile CRC / Preload skip 均已落地）；② Turnip `VPC` 缓存组（Adreno 专属硬件）；③ “补着色器缓存 / 修复 Zink 间接绘制退化 CPU”（本 fork 基于 Mesa 26.3+，两者均已具备且硬件原生支持 `multiDrawIndirect` / `VK_KHR_draw_indirect_count`）。

---

## 2. 与上游 Mesa 的差异

- **分叉起点**：上游 Mesa `e54b94fd`（2026-10-14，`26.3.0-devel`）。
- **已回迁上游提交**：已将至 `be9c2e25`（2026-12-02）期间的 58 笔高价值提交回迁到 `main`，包括：
  - Compute / 编译器：`pan_compute_max_threads_per_core`（`a0d59380`）、CSE 前置向量化（`1fe05a79`）、`fpow` 展开（`aa0c6515`）、`bi_helper_invocations` 越界修复（`763ae2af` / `4be8828e`）、宽 FP16 Cooperative Matrix（`4be9918e..4bc43557`）以及 **KRAID Rust 编译器**（已集成至 CI 并持续做 Valhall 专项修复，见 `2b229dd` 与 `050ab38`）；
  - PanVK / 显存 / 显示：`VK_EXT_descriptor_buffer`、`maxUniformBufferRange` 2 GiB（`76419839`）、CSF Tiler OOM FBD 保护、AFBC 10-bit YUV 128B 对齐（`681b4df9`）、硬件打包 YUV422、Zink `GL_KHR_shader_subgroup` 及多笔 WSI/EGL 泄漏修复。
- **本 fork 独有部分（合入上游更新时需注意冲突）**：
  1. `mali_kbase` CSF 用户态后端、12 桶 BO 缓存、MTK SLC（`group 6`）与 `panvk-kbase-powerd` 仲裁器；
  2. 默认开启的 GS / TES / 4 流 XFB / `multiViewport` / `shaderCullDistance` / `fillModeNonSolid` / GPU BC1–BC7 解码 / BVH4+HPLOC+Refit 纯计算光追；
  3. DRM-less Wayland/X11 EGL `kopper` 零拷贝、scoped X11 `IMMEDIATE` 与 Zink 板块 A/B 优化。
