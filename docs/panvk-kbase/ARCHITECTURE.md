[English](README.md) | [简体中文](README.zh-CN.md)

# PanVK kbase 架构与环境变量参考

## 1. 核心架构概览

本驱动在 Mesa PanVK 基础上实现了独立的 `pan_kmod` kbase CSF 后端（`src/panfrost/lib/kmod/kbase_*.c` 与 `src/panfrost/vulkan/panvk_kbase_*.c`），直接经 `/dev/mali0`（闭源 `mali_kbase` CSF UAPI 1.30）驱动 Mali-G925，不依赖内核 DRM/panthor。

### 关键子系统

1. **单 CSG + 固件 Tiler-OOM 增量渲染**（默认开启）：
   - 每条 Vulkan 队列使用单个持久 kbase CSG（Queue Group），启用 `BASE_CSF_TILER_OOM_EXCEPTION_FLAG` 与命令流驱动的 tiler heap 维护，由固件自动触发增量 fragment pass 并回收 chunk，取代旧版用户态整堆重建。
   - **DVS 物理核缓冲尺寸**（`csf/panvk_kbase_compute_queue.inc`）：按 `util_last_bit64(shader_present)`（而非 `util_bitcount64`）分配 `dvs_buf` 槽位。Mali-G925 `shader_present=0xee0077` 虽仅 12 个活跃核，但最高物理核号为 23，必须按 24 个槽位分配（145 页），否则高编号核心（如 Core 19）写入时会触发 L3 `TRANSLATION_FAULT` / `CS_BUS_FAULT`。
2. **全 GPU 原生同步（Timeline / Binary / External）**：
   - 跨 Vulkan 队列 Timeline Semaphore 与同队列 Binary Semaphore 在命令流中走 `SYNC_WAIT` / `SYNC_ADD` + CSF event memory，避免 CPU 串行轮询阻塞。
   - `VK_KHR_external_fence_fd` / `VK_KHR_external_semaphore_fd` 接入 kbase KCPU `sync_file` 导入导出路径。
3. **非 IO 一致性设备的缓存与 X11 DRI3 WSI**：
   - Swapchain 缓冲通过 `/dev/dma_heap/system` 分配，支持 Termux:X11 原生 DRI3（`raw` / `std`）呈现与 Present Fence 等待。
   - 在 `src/vulkan/wsi/wsi_common_x11.c`（`x11_present_to_x11_dri3`）中，对启用 `wait_present_before_queue` 且携带 `dma_buf_fd` 的缓冲执行 `DMA_BUF_IOCTL_SYNC`（`START|READ` → `END|READ`，含 `EINTR` 重试），修复非 IO 一致性平台上 Termux:X11 CPU `mmap` 读取到陈旧/全零像素的问题（零拷贝、原生性能）。
4. **CSF 原生二级命令缓冲遮挡查询继承（`inheritedQueries`）**：
   - `panvk_cmd_query.h` / `csf/panvk_cmd_buffer.h` / `csf/panvk_vX_cmd_buffer.c` / `csf/panvk_vX_cmd_draw.c` / `csf/panvk_vX_cmd_query.c`：二级 CB 声明 `occlusionQueryEnable` 时，直接配置 `MALI_OCCLUSION_MODE_COUNTER`，绘制阶段保留主 CB 的 `IDVS.OQ` 寄存器；若主 CB 未开启遮挡查询，则安全重定向至子队列 `dummy_oq` 地址。
5. **Arch 12+ 编译器修复（`bifrost_nir.c`）**：
   - 修复 `bifrost_make_unified_idvs_shader` 漏遍历控制流后的 `load_shader_output_pan`，以及 `bifrost_compile_shader_nir` 对带 `writes_memory` 的顶点着色器在 `POSITION`/`ATTRIB`/`VARY` 间误克隆 3 份的问题。
6. **GPU 原生多视口与视口索引（`multiViewport` / `VK_EXT_shader_viewport_index_layer`）**：
   - 在 CSF（`PAN_ARCH >= 10`）上启用 `maxViewports=16`、`multiViewport`、`shaderOutputViewportIndex` 和 `VK_EXT_shader_viewport_index_layer`；低于 Vulkan 1.4 时回退到单视口。
   - 顶点着色器写 `gl_ViewportIndex` 时，在收集 varying 格式前从硬件输出中移除 `VARYING_SLOT_VIEWPORT`，避免它和 `VARYING_SLOT_LAYER` 在 Position FIFO 偏移 2 处冲突；同时编译 `PANVK_VS_VARIANT_POLY_POS`，把每顶点视口索引写入 GPU 缓冲。
   - 片元着色器读取 `VARYING_SLOT_VIEWPORT` 时，改为读 `sysvals.vs.viewport_index`，复用原来的 4 字节 `_pad_xfb` 槽位。
   - GPU 图元提取/剔除管线按 provoking vertex 的 `gl_ViewportIndex` 过滤图元，越界值映射到视口 0，然后按视口逐个发起 IDVS 绘制，并为每个视口设置变换、scissor、深度范围和负高度时的绕序符号。

---

## 2. 运行时环境变量全表（按源码核实）

### 常用运行配置

| 环境变量 | 默认值 | 说明 |
|---|---|---|
| `PANVK_KBASE_DEVICE` | 无（`/etc/profile.d` 设为 `/dev/mali0`） | 指定 kbase 设备节点路径（须匹配 `/dev/mali<N>`）。 |
| `PAN_KMOD_RESTRICT_TO_BACKENDS` | 无（`/etc/profile.d` 设为 `kbase`） | 限制 `pan_kmod` 仅使用 `kbase` 后端，跳过 DRM 探测。 |
| `PANVK_KBASE_WSI_NATIVE` | 未设置（`/etc/profile.d` 设为 `1`） | 启用原生 X11 DRI3/Present WSI 与 swapchain 扩展。注意：运行无窗口 CTS 时须取消该变量（见 `DEVELOPMENT.md`）。 |
| `PANVK_KBASE_DRI3` | `std`（`/etc/profile.d` 设为 `raw`） | X11 DRI3 呈现模式：`raw`（Termux:X11 raw-FD 路径）或 `std`（标准 DRI3）。 |
| `PANVK_KBASE_WSI_SW` | 未设置 | 仅在无 `PANVK_KBASE_WSI_NATIVE` 时启用软件 X11 WSI（如 Xvfb 调试）。 |
| `PANVK_KBASE_DMA_HEAP` | `/dev/dma_heap/system` | 覆盖 swapchain / 外部内存使用的 dma-heap 设备路径。 |
| `PANVK_KBASE_DVFS` | 默认启用 | 调整或禁用 kbase DVFS 提示策略（`panvk_kbase_dvfs.c`）。 |

### 调试、回退与实验开关（`PANVK_KBASE_EXPERIMENT` 逗号分隔）

| 环境变量 / Token | 作用 |
|---|---|
| `PANVK_KBASE_EXPERIMENT=apiVersion1.3` / `1.2` / `1.1` / `1.0` | 显式逐级回退对外报告的 Vulkan API 版本与对应特性面（4 档回退校验）。 |
| `PANVK_KBASE_EXPERIMENT=csgPerSubqueue` | 回退到旧版每 subqueue 独立 CSG 布局（同时关闭 tiler heap ops）。 |
| `PANVK_KBASE_EXPERIMENT=noTilerHeapOps` | 保持单 CSG，关闭命令流 tiler heap ops（回退用户态换堆）。 |
| `PANVK_KBASE_EXPERIMENT=vertexPipelineStoresAndAtomics` | 实验性开启 `vertexPipelineStoresAndAtomics`（详见 `STATUS.md` 中硬件重复执行限制）。 |
| `PANVK_KBASE_USER_CACHE_SYNC` | 覆盖用户态缓存同步行为（`kbase_kmod.c`）。 |
| `PANVK_KBASE_WSI_KCPU_FENCES` | 控制 WSI KCPU fence 路径（`panvk_wsi.c`）。 |
| `PANVK_KBASE_DRI3_IDLE_FENCE` / `MESA_X11_NO_PRESENT_IDLE_FENCE` | 调试 X11 DRI3 present idle fence 行为。 |
| `PANVK_KBASE_WAIT_SPIN_US` | 设置等待完成前的用户态短自旋微秒数（`kbase_csf.c`）。 |
| `PANVK_KBASE_DIAG_CSF` | 输出 CSF 队列诊断日志（`kbase_csf.c`）。 |
| `PANVK_KBASE_TIMELINE_NO_WAKE` | 调试开关：禁用 timeline 主动唤醒（`panvk_kbase_timeline.c`）。 |

---

## 3. 本地验证资料（不随仓库分发）

以下目录只存在于开发机，公开构建不需要它们。`$WORKSPACE` 指开发机
放置这些同级仓库的目录，不是仓库内的变量。仓库文档和脚本不应依赖这些
路径；需要复现时，用 `PANVK_BUILD_ROOT` 或命令参数显式指定。

| 资源 | 示例路径 | 用途 |
|---|---|---|
| 发布、验证资产与历史归档 | `$WORKSPACE/mesa-port-backups/` | `release/current`、`release/frozen`（不可覆盖）、`validation/`（CTS 与探针）、`archive/`（仅历史追溯）。 |
| r49p1 原厂内核参考源码 | `$WORKSPACE/mt6991-kernel-src/` | 核对 kbase UAPI、CSF 寄存器（如 `CSG_DVS_BUF`）、OOM/sync 内核语义。 |
| 本机厂商 ABI 逆向资料 | `$WORKSPACE/mali-re/` | 同机闭源 r49p1 库与 ioctl 抓包对照（仅供本机研究，不分发）。 |
| Manet 对照树 | `$WORKSPACE/mesa-manet/` | 独立历史对照实现（`c6ffbdc5…`）。 |
| 逆向工具链 | `$WORKSPACE/re-tools/` | Ghidra / JADX / Rizin 本地路径与版本说明。 |
