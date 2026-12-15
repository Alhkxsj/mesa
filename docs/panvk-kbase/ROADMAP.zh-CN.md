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

### 1.1 下一阶段短平快高回报计划清单（2026-12-08 跨驱动审计定稿）

综合审计了骁龙 **Turnip**（`freedreno/vulkan`）、苹果 **Honeykrisp**（`asahi/vulkan`）、树莓派 **V3DV**（`broadcom/vulkan`）、**PowerVR**（`imagination/vulkan`）与 **NVK/NAK** 中适用于 Mali-G925（纯硬件 TBDR + CSF 三子队列 + KRAID）的优化项，按优先级与周期排序如下：

| 优先级 | 计划项 | 状态 | 借鉴来源 | 结果 / 源码核实 | 预估周期 |
|---:|---|---|---|---|---|
| **P1** | **磁盘着色器缓存命中率与 GPL 热启动实测** | **已完成** | Turnip / Honeykrisp | 实测原生 PanVK（`vkmark`）首轮热启动 **100%**（28/28）；Zink GL 4.6（已开 GPL）热启动下 PanVK 缓存 **100%**（`gpu_shader5` 98/98，-26.2%；`geometry_shader` 556/556，-43.7%）。 | 已完结 |
| **P1** | **回迁 `!47040`（`simplify push sets`）+ 描述符脏位去重** | **已完成** | 骁龙 Turnip（Draw-State 去重） | 回迁 `bd1ca50`+`d584545`（14 文件净减 ~200 行，Push Descriptor 直写 GPU 池，零 CPU 暂存拷贝），并将 `CmdSetDescriptorBufferOffsets2EXT` / 嵌入式采样器 / FAU Push-UBO 统一接入按 Set 粒度的 `CSF_DESC_DIRTY`（CTS 194/194 PASS）。 | 已完结 |
| **P1** | **AFBC 保活与命中率审计（含 `EXT_host_image_copy`）+ AFRC 评估** | **已完成** | 骁龙 Turnip（UBWC 保活） | 实机探针揪出双平面 `VK_FORMAT_D32_SFLOAT_S8_UINT` 误用单平面检查导致 `optimalDeviceAccess=TRUE`，使 Zink 给所有 `D32S8` FBO 附带 `HOST_TRANSFER_BIT` 而静默丢掉 AFBC；已修复 [panvk_physical_device.c](../../src/panfrost/vulkan/panvk_physical_device.c) 并为 `STORAGE_BIT`/VRS 保留高速主机拷贝（CTS 456/456 PASS）。AFRC 属有损固定压缩率，需应用显式申请，不静默启用。 | 已完结 |
| **P2** | **`LD_TILE` 下放宽 HSR/Early-ZS 限制 & 空 Render Pass 核查** | **已完成** | V3DV / Honeykrisp（纯 TBDR） | 确认 0 Draw 纯 Clear Render Pass 在 CSF 已零 Tiler 开销；在 Bifrost/KRAID 新增 `ld_tile_quad_op` 精确判定，放宽 [panvk_vX_cmd_draw.c](../../src/panfrost/vulkan/csf/panvk_vX_cmd_draw.c) 中无 `CLPER`/隐式导数纹理的 `LD_TILE` 对 `hsr_can_be_culled` 的限制（KRAID+Bifrost `local_read` + `input_output` 144/144 PASS）。 | 已完结 |
| **P1** | **修复 Zink `general_layout` 过度屏障与只读源写屏障 Bug** | **已完成** | RADV（`general_depth_layout`）+ `glmark2` 热点排查 | 修复 [zink_blit.c](../../src/gallium/drivers/zink/zink_blit.c) 与 [zink_context.c](../../src/gallium/drivers/zink/zink_context.c) 对只读 `src` 误插 `TRANSFER_WRITE` 屏障，并对 PanVK 改为 `general_depth_layout=true` / `general_layout=false` 启用延迟精准 Image Barrier；实测 `glmark2` `terrain` **+20.0%**、`refract` **+13.7%**、`shadow` **+4.0%**、`build:vbo` **+3.8%**、`texture` **+3.4%**（Zink GL 4.6 CTS 183/183 PASS）。 | 已完结 |
| **P1** | **`panvk_instr` 内联 `u_trace` 快速逃逸** | **已完成** | 稳态 `perf` 热点定位 | 在 [panvk_instr.h](../../src/panfrost/vulkan/csf/panvk_instr.h) 为 `panvk_instr_begin_work` / `end_work` / `end_work_async` 增加 `likely(!u_trace_enabled(...))` 内联短路，`glmark2 ideas` 稳态 `perf` 中 `panvk_instr` 占比由 **4.21% → 0.00%**。 | 已完结 |
| **P1** | **`panvk-kbase-powerd` 稳帧低频 / DCS / DDR 调优** | **已完成** | 安卓 MTK FPSGO+GED（CODM 146 FPS 遥测） | 借鉴 CODM 真机遥测（169/338 MHz 83% 负载稳跑 146.4 FPS），在 [panvk_kbase_powerd.c](../../src/panfrost/vulkan/panvk_kbase_powerd.c) 将稳帧目标利用率提升至 **84%**（突升阈值 94%），最低电压档允许稳帧保持 DCS 6 核（最高 ~86% 负载），并在低频低阻塞时释放 DVFSRC DDR 地板交还内核按需调频；不限帧/满载路径保持 100% 满速。 | 已完结 |
| **P2** | **CSF 三子队列并行度 & CPU-GPU 同步气泡审计** | **已完成** | Turnip（并发 Binning / 非阻塞队列） | 已落地：空闲子队列与只读 L1 屏障剪枝（`f35e96d`）、纯图形 2 队列提交与 LSC 跳过（`1fe5c78`）、无锁 `timeline_wait` 轮询（`0d4a543`）、补齐 `COMPUTE` `CLEAR_BIT`、消除 Buffer `TRANSFER_WRITE` 假 `FRAG→VT` 停顿、kbase 提交去重编码/跨队列 `last_frag` 融合/跳过空闲子队列与 noop `IMM_FLUSH`、ZSD/DCD 缓存（`-21`）。 | 已完结 |
| **P2** | **KRAID 编译器深挖：`VAR_TEX` + FAU 配对 + SFU→CVT + 融合** | **已完成** | NVK/NAK + Turnip `tex_prefetch` | 已落地：默认启用 KRAID（`0d4a543`）、`VAR_TEX_BUF_SINGLE`/`GATHER` + `opt_dce` 前置 + `Centroid`/`Sample` 支持（`a740d03`/`77c051c`/`50bf5d1`/`-21`）、v13 冲突感知 + 64-bit 配对 FAU 常量提升、`v2i16`/`v4i8` 位运算 SFU→CVT + `ShiftLop`/`ISUB` 立即数内联、多使用 `CMP→CSEL` 融合 + `f16` 修饰符传播修复 + 单指令 `MKVEC.v2i8`（`-21`，183 着色器 `-112` 指令 / `CVT -2.6%`）；`opt_cse` 与 `TEX_DUAL` 经实机 A/B 证伪已弃用。 | 已完结 |
| **P3** | **非固定功能混合内联（Inline Blend Shader）** | 暂缓（低 ROI） | Honeykrisp + PanVK 上游实验 | 源码审计确认 Mali v13 硬件固定混合已覆盖 UNORM/sRGB/FP16 标准混合（~90–95% 绘制），软件混合仅见于 HDR 非标准因子/FP32/双源混合，且在 GPL/EDS3 动态混合下需全量 FS 变体键控（~500–700 行），性价比低，暂缓。 | 暂缓 |
| **P3** | **Compute 路径 Clear/Copy 异步化 & 同 FBO 连续 Render Pass 合并** | **已完成** | Turnip `tu_clear_blit` + Honeykrisp `merge_control_streams` | 已落地：非 AFBC 图像 Copy 走 Compute 路径、CSF 内联小 Buffer Copy/Fill/Update、延迟纯 Clear RP（含 Color+DS 合并）、同 FBO 连续动态渲染合并（`0d4a543`/`a740d03`/`77c051c`），并在 `-21` 解除 Compute 传输与纯 Compute 屏障对 `deferred_rp` 合并的误刷。 | 已完结 |
| **P3** | **原生 Gallium Panfrost 轻量扩展补齐（可选）** | 待办 | 上游 Panfrost | 仅补百行级小扩展（如 `GL_EXT_YUV_target`、`ARB_draw_buffers_blend`、`ARB_sample_shading`）；不做 1,500–2,500 行的 Compute GS/Tess。 | 短（按需单项） |

> **已核实排除（不列入计划）**：① 骁龙 Turnip 的 `GMEM ↔ Sysmem` 动态切换（Mali-G925 为纯硬件 TBDR，硅片无 Sysmem 立即渲染模式；Mali 侧对应项 Tile CRC / Preload skip 均已落地）；② Turnip `VPC` 缓存组（Adreno 专属硬件）；③ “补着色器缓存 / 修复 Zink 间接绘制退化 CPU”（本 fork 基于 Mesa 26.3+，两者均已具备且硬件原生支持 `multiDrawIndirect` / `VK_KHR_draw_indirect_count`）；④ 骁龙 Freedreno 的硬件 GS/Tess（硅片自带硬件单元，无 Compute 模拟代码可借）。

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
