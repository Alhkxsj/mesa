[English](README.md) | [简体中文](README.zh-CN.md) | [分支拓扑](BRANCHES.md) | [架构与参数](ARCHITECTURE.md) | [开发与CI](DEVELOPMENT.md) | [状态与数据](STATUS.md) | [路线图](ROADMAP.md) | [许可证](LICENSING.md)

# 系统架构、核心子系统与运行时环境变量参考

本文档面向图形驱动开发者，完整阐述 `Alhkxsj/mesa`（`main` 分支）中 PanVK `mali_kbase` CSF 后端的分层架构、核心子系统设计、源码核实环境变量以及实机确认的硬件/内核边界。

---

## 1. 系统分层架构

```text
┌────────────────────────────────────────────────────────────────────────────┐
│  Applications: Vulkan 1.4 Apps · DXVK / VKD3D · Emulators · Zink (GL 4.6) │
└──────────────────────────────────────┬─────────────────────────────────────┘
                                       ▼
┌────────────────────────────────────────────────────────────────────────────┐
│  PanVK Frontend & CSF Command Stream (src/panfrost/vulkan/)                │
│  • Vulkan 1.4 (195 ext) · Descriptor Buffer · 4-Stream GS/XFB · HW VRS     │
│  • 100% GPU Compute BVH + NIR Ray Query (AS / ray_query / position_fetch)  │
│  • GPU Compute BC1–BC7 Decode · Native ASTC 3D (30 formats) · Multiview    │
│  • CSF Single-CSG + FAU Push-UBO + Per-Stage Descriptor Dirty Tracking     │
└───────────────────┬──────────────────────────────────┬─────────────────────┘
                    ▼                                  ▼
┌──────────────────────────────────────┐ ┌───────────────────────────────────┐
│  Dual Valhall Shader Compilers       │ │  WSI & Display Pipelines          │
│  • Bifrost (C, default)              │ │  • X11 DRI3 (raw/std, 6-buf IMM,  │
│    - Latency hiding, CSE+vec, split64│ │    DMA_BUF_IOCTL_SYNC)            │
│  • KRAID (Rust, PAN_USE_KRAID=...)   │ │  • Wayland DRM-less kopper        │
│    - Native VRS R58[11:8] + RT ready │ │  • KCPU sync_file external fences │
└───────────────────┬──────────────────┘ └─────────────────┬─────────────────┘
                    └──────────────────┬───────────────────┘
                                       ▼
┌────────────────────────────────────────────────────────────────────────────┐
│  pan_kmod kbase Backend & MediaTek Platform Integration                    │
│  • src/panfrost/lib/kmod/kbase_*.c (CSF UAPI 1.18–1.30, /dev/mali0)        │
│  • ACE-Lite IO_COHERENT + SLC group 6 + cntvct_el0/4×ISB wait spin         │
│  • panvk_kbase_dvfs.c + panvk-kbase-powerd: socket-bound 7-tier MTK arbiter│
└───────────────────┬──────────────────────────────────┬─────────────────────┘
                    ▼                                  ▼
        /dev/mali0 (mali_kbase CSF)       /dev/dma_heap/system · /sys/kernel/ged
```

---

## 2. 核心子系统详解

### 2.1 单 CSG 持久队列与固件 Tiler-OOM 增量渲染
- **持久单 CSG（`kbase_csf.c`）**：每条 Vulkan 队列绑定单个持久 kbase CSG，启用 `BASE_CSF_TILER_OOM_EXCEPTION_FLAG` 及命令流 tiler heap 指令，由 MCU 固件自动触发增量片元通道并回收 chunk，避免用户态整堆重建。
- **DVS 物理核槽位分配（`csf/panvk_kbase_compute_queue.inc`）**：按 `util_last_bit64(shader_present)` 而非 `util_bitcount64` 分配 `dvs_buf`。Mali-G925 `shader_present = 0xee0077`（12 个活跃核、最高物理核号 23）必须分配 24 槽（145 页），否则高核号写入会触发 L3 `TRANSLATION_FAULT`。
- **CSF 绘制 CPU 热路径与 FAU Push-UBO（`PAN_ARCH >= 11`）**：
  - 分阶段描述符 dirty 追踪（`PANVK_CSF_DESC_DIRTY`）、顶点缓冲变更比对与设备级 Slab 缓存显著压低每帧 CPU 开销；
  - 静态常量偏移 UBO（单着色器上限 44 qwords / 384 B / 4 UBO）提升为 0 周期 FAU `nir_load_push_constant`，GPU 端由 `emit_fau_push_ubos()` 以 32B 突发拷贝填充 `push_uniforms.gpu`，典型着色器 LS 周期下降 **60%–63%**。

### 2.2 全 GPU 同步与无 vDSO 零争用等待
- **命令流同步**：跨队列 Timeline Semaphore 与同队列 Binary Semaphore 经 CSF `SYNC_WAIT` / `SYNC_ADD` + event memory 全 GPU 流水推进；`VK_KHR_external_{fence,semaphore}_fd` 接入 kbase KCPU `sync_file`。
- **`IO_COHERENT` 等待热路径（`kbase_csf.c`）**：对 `IO_COHERENT` 队列使用 `__atomic_load_n(..., __ATOMIC_ACQUIRE)` 替代冗余 `dc civac`，内层短自旋采用 AArch64 `cntvct_el0` + `cntfrq_el0`（零 `clock_gettime` vDSO 开销）配合 `4× ISB` 退避；发布侧以单条 `dmb ishst` 替换双屏障。

### 2.3 双 Valhall 编译器架构（Bifrost + KRAID）
- **Bifrost（默认）**：已集成消息延迟隐藏（`bi_pressure_schedule.c`）、向量化前 CSE、小常量 `fpow` 展开、块内 64-bit split 去重（`va_lower_split_64bit.c`）、巨常量下沉（`nir_opt_large_constants(256B)`）及 `bi_helper_invocations` 越界修复。
- **KRAID（`-Dpanfrost-rust=true`）**：Rust 编写的新一代 Valhall 编译器，已补齐 VRS `R58[11:8]` 读取并完整支持 Batch 1–3（含 100% GPU 光追着色器），运行时通过 `PAN_USE_KRAID=0|vs,fs|cs|all` 零风险热切换。

### 2.4 100% GPU 光线追踪（Batch 3，零 CPU 回退）
- **扩展面**：`VK_KHR_deferred_host_operations`（rev 4）、`VK_KHR_acceleration_structure`（rev 13）、`VK_KHR_ray_query`（rev 1）、`VK_KHR_ray_tracing_position_fetch`（rev 1）。
- **GPU Compute BVH（`panvk_vX_acceleration_structure.c` + `bvh/*.comp`）**：复用 Mesa `vk_acceleration_structure` LBVH 管线与 PanVK 专用 GPU `panvk_bvh_encode.comp` / `panvk_bvh_copy.comp`（支持 `COPY`/`COMPACT`/`SERIALIZE`/`DESERIALIZE`、8B 对齐序列化头与实例 VA 修正），并新增 `unaligned_invocations_x` 计算 sysval 支持 `leaf.comp` 非对齐派发；同步修复上游 `src/vulkan/runtime/bvh/morton_sort.comp` 越界读 `shared_kvs[512]` 导致的 Mali WLS L3 MMU 缺页。
- **GPU NIR 光线查询下沉（`panvk_nir_ray_tracing.c` / `panvk_nir_lower_ray_queries.c`）**：128-bit 向量化 BVH 节点读取、水密 Woop 三角形求交、Slab AABB 求交、32 槽环形短栈 + `parent` 指针下溢重启（BLAS/TLAS 双层支持），在 Bifrost 与 KRAID 下均通过全量 CTS 且 1280×720 渲染像素逐 bit 一致。
- **描述符支持**：`VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR`（32B 槽存 64-bit AS GPU VA）覆盖常规集、Push Descriptor、Update-After-Bind、模板、拷贝、`VK_EXT_descriptor_buffer` 及非均匀数组。

### 2.5 Valhall 硬件原生图形特性（Batch 1–2 & BC1–BC7）
- **原生 ASTC 3D（`VK_EXT_texture_compression_astc_3d`）**：全部 30 种 LDR/sRGB/HDR `3x3x3..6x6x6` 格式经 `ASTC_3D_HDR` + `ASTC_3D_PLANE` 硬件原生解码，修复 `interleaved_64k` 3D 切片除块与 Host Image Copy Z 步进。
- **原生硬件 VRS（`VK_KHR_fragment_shading_rate`）**：修复 `v11..v14.xml` `VRS Image Plane shr(5)`，打通 32B 对齐 `GENERIC_PLANE` 附件、`FRAMEBUFFER.PARAMETERS`、`PRIMITIVE_FLAGS_2`、`DCD_FLAGS_0.disable_vrs_clamp_2x2`，在 Bifrost 与 KRAID 中均实现 `R58[11:8]` 读取及 `gl_FragCoord` 中心偏移，准确暴露 Mali-G925 原生 7 档速率。
- **4 流 GS/XFB（`geometryStreams`）与 Multiview GS/TES**：支持 4 路独立流顶点/索引/计数缓冲与逐流查询；Multiview 管线经 `VARYING_SLOT_LAYER = view_idx` 硬件路由并由 `tess_helper.cl` 执行 GPU 端 PatchList Restart 索引压实。
- **纯 GPU Compute BC1–BC7 透明解码**：双平面计算着色器在 GPU 端透明解码 S3TC / RGTC / BPTC，解锁 `textureCompressionBC` 及 Zink OpenGL 4.6 桌面压缩纹理。

### 2.6 天玑平台集成与 WSI / Zink 显示优化
- **联发科功耗仲裁器与 SLC（`panvk_kbase_dvfs.c` + `panvk-kbase-powerd`）**：借鉴 amdgpu/msm fd 生命周期绑定、Linux PM QoS 单点聚合、Android ADPF 需求上报与 Honeykrisp 失败安全理念——驱动进程本身不再直接写任何全局 GED / DVFSRC sysfs，而是按需拉起单一用户态仲裁器 `panvk-kbase-powerd`（抽象命名空间 `SOCK_SEQPACKET` 连接 `@panvk-kbase-powerd`，**一条连接即一张投票**），仅上报提交/呈现计数、帧间隔 EMA 与档位上限（`auto|balanced|max`）。仲裁器统一执行 7 档“先 12 核后拉频”自适应策略、多客户端取最大值聚合、250 ms 空闲回落与 500 ms 抗 `urcc-service` 保活；任意客户端遭遇 `SIGKILL`/OOM/崩溃时内核自动关闭 socket，仲裁器毫秒级撤票并精准回落至剩余活跃客户端档位或基线；仲裁器自身带守护子进程（`panvk-powerd-g`），即便仲裁器被 `SIGKILL` 也会立刻还原硬件基线；找不到仲裁器时静默退回平台默认 DVFS。内存分配自动绑定天玑 SLC `group 6`。
- **硬件 HSR Prepass、AFBC YTR 与 Transaction Elimination（CRC）**：在 Mali-G925（v13）上默认启用硬件 HSR Prepass（`PANVK_DEBUG=no_hsr_prepass` 可关，同时覆盖 Bifrost 与 KRAID 着色器）；修复 `pan_afbc_can_ytr()` 支持 sRGB 交换链无损压缩；扩展 CRC 写回消除至 `MUTABLE_FORMAT` 与 `v11+` 8 Bpp HDR/2× MSAA，并在多 RT 场景优先保护最高 Bpp 附件。
- **WSI 与 Zink**：X11 DRI3 路径对 `dma_buf_fd` 执行 `DMA_BUF_IOCTL_SYNC` 修复非一致性读回，并启用 `IMMEDIATE` 合并与 6 缓冲加深；Zink 新增 `zink_can_reorder()` 按需惰性重排，消除非 renderpass 场景每帧多余 `ALL_COMMANDS` 全局重屏障。

---

## 3. 运行时环境变量全表（按源码核实）

### 3.1 核心后端与编译器

| 环境变量 | 默认值 | 说明 |
|---|---|---|
| `PANVK_KBASE_DEVICE` | `/etc/profile.d` 设为 `/dev/mali0` | 指定 kbase 设备节点路径（`/dev/mali<N>`）。 |
| `PAN_KMOD_RESTRICT_TO_BACKENDS` | `/etc/profile.d` 设为 `kbase` | 限制 `pan_kmod` 仅使用 `kbase` 后端，跳过 DRM 探测。 |
| `PAN_USE_KRAID` | `0`（默认 Bifrost） | 启用 KRAID Rust Valhall 编译器：`all`、`cs`、`vs,fs` 等阶段组合。 |
| `PANVK_KBASE_DMA_HEAP` | `/dev/dma_heap/system` | 覆盖 Swapchain / 外部内存使用的 dma-heap 设备路径。 |

### 3.2 性能调优与联发科 DVFS

| 环境变量 | 默认值 | 说明 |
|---|---|---|
| `PANVK_KBASE_MTK_PROFILE` | `auto` | 天玑能效调速档位：`auto`（7 档自适应 + 250 ms 空闲回落）、`balanced`（封顶 `T4 ~1,040 MHz / 7,488 MHz` 控温档）、`max`（立即满血锁频）、`off`（关闭）。 |
| `PANVK_KBASE_MTK_BOOST` | 天玑 G720/G925 默认 `1` | 联发科 DVFS 总开关；设 `0` 禁用，设 `1` 强制开启（含桌面壳白名单进程）。 |
| `PANVK_KBASE_DDR_BOOST` | `1`（随 `MTK_BOOST`） | 控制 `mtk-dvfsrc-devfreq/userspace/set_freq` 随档位调节 LPDDR5X 频率；设 `0` 仅调 GPU 不调 DDR。 |
| `PANVK_KBASE_POWERD` | 自动探测（同目录 / `/usr/lib/aarch64-linux-gnu`） | 覆盖 `panvk-kbase-powerd` 功耗仲裁器可执行文件路径；未找到时安全退回平台默认 DVFS。 |
| `PANVK_KBASE_POWERD_VERBOSE` | 未设置 | 设 `1` 开启 `panvk-kbase-powerd` 档位切换与客户端连接 syslog 诊断日志。 |
| `PANVK_KBASE_DVFS` | 未设置 | 通用 GPU devfreq 策略覆盖：`auto` / `default` / `max` / `none` / 指定 Hz。 |
| `PANVK_KBASE_IDLE_HYSTERESIS_MS` | `0`（r44 单 CSG 禁用） | `power_policy=always_on` 空闲回滞毫秒数（默认关闭以规避 MCU `CS_FAULT 0x69`）。 |
| `PANVK_CSF_FAU_PUSH_UBO` | `1` | Valhall `arch >= 11` 静态 UBO 提升至 FAU Push Constant；设 `0` 回退。 |
| `PANVK_KBASE_SUBMIT_BATCH` | `1` | 合并单次提交多 CmdBuf 波次（单 ring entry / 单 doorbell），跳过 Secondary CmdBuf 冗余 L2 清理并将提交尾清收敛为单次 `CLEAN(L2, LSC, OTHER=NONE)` 保留 L2/纹理 L1 热度；设 `0` 回退。 |
| `PANVK_KBASE_DVS` | `1` | 5th-Gen Valhall（`arch >= 12`）启用 Deferred Vertex Shading（`MALI_IDVS_SHADING_MODE_DEFERRED` + `dvs_buf`），对无内存写入且含通用 varying 的着色器将 varying 着色延迟至剔除/HSR 后的可见图元；设 `0` 回退早期顶点着色。 |
| `PANVK_FS_LAZY_VARIANTS` | `1` | 按需懒编译片元着色器辅助变体（`DEPTH_BOUNDS` / `STATISTICS`），仅在绘制实际启用深度边界测试或片元统计查询时线程安全编译并上传，减少首次建管线编译耗时与代码池内存；设 `0` 回退全量预编译。 |
| `PANVK_COMPRESSED_U_TILED` | `1` | `arch >= 10` 上为 ASTC/ETC2 压缩纹理启用 `U_INTERLEAVED`（4×4 块平铺）并走原生 GPU 计算直拷路径，避免 `INTERLEAVED_64K` 每 mip 64 KiB 显存膨胀与 `LINEAR` 退化；设 `0` 回退。 |
| `PANVK_PRINTF_FAST_SKIP` | `1` | 无 `printf` 着色器零开销跳过 `vk_check_printf_status()`；设 `0` 回退。 |
| `PANVK_KBASE_WAIT_SPIN_US` | `250` | CSF 等待完成前的用户态低功耗等待窗口微秒数（`kbase_csf.c`）。 |
| `PANVK_KBASE_WAIT_WFE` | `1`（默认开启） | AArch64 `IO_COHERENT` 等待默认使用低功耗 `sevl/wfe/ldaxr` 监视器指令（设 `0` 回退 `4× ISB` 忙等）。 |

### 3.3 WSI 显示与回退诊断开关

| 环境变量 / Token | 默认值 | 说明 |
|---|---|---|
| `PANVK_KBASE_WSI_NATIVE` | `/etc/profile.d` 设为 `1` | 启用原生 X11 DRI3/Present 与 Wayland WSI。跑无窗口 CTS 时须 `unset`。 |
| `PANVK_KBASE_DRI3` | `/etc/profile.d` 设为 `raw` | X11 DRI3 模式：`raw`（Termux:X11 raw-FD 路径）或 `std`（标准 DRI3）。 |
| `PANVK_KBASE_WSI_SW` | 未设置 | 无 `WSI_NATIVE` 时启用软件 X11 WSI（用于 Xvfb 调试）。 |
| `PANVK_KBASE_WSI_KCPU_FENCES` | 未设置（r44 opt-in） | 设 `1` 启用 WSI KCPU fence 路径。 |
| `PANVK_KBASE_EXPERIMENT` | 未设置（逗号分隔） | 4 档版本回退：`apiVersion1.3` / `1.2` / `1.1` / `1.0`；诊断回退：`csgPerSubqueue`、`noTilerHeapOps`、`vertexPipelineStoresAndAtomics`。 |
| `PANVK_KBASE_DIAG_CSF` | 未设置 | 输出 CSF 队列提交与完成诊断日志。 |
| `PANVK_KBASE_USER_CACHE_SYNC` / `PANVK_KBASE_TIMELINE_NO_WAKE` | 未设置 | 缓存同步策略覆盖 / 禁用 timeline 主动唤醒（仅调试用）。 |

---

## 4. 实机确认的硬件与内核边界（Non-Goals）

以下能力经寄存器定义（`src/panfrost/genxml/v13.xml`）或实机 ioctl 探针确认为硬件/闭源内核物理限制，按“不做虚假模拟”原则显式保持关闭：

| 特性组 | 状态 | 实证依据 |
|---|---|---|
| `smoothLines`、`stippled*Lines` ×3 | 跳过（硬件无支持） | `v13.xml` 确认 Mali-G925 无硬件点画寄存器及原生平滑线光栅器。 |
| `bufferDeviceAddressCaptureReplay`、`descriptorBufferCaptureReplay`、`EXT_map_memory_placed` | 跳过（内核不支持） | MTK kbase 1.30 `KBASE_IOCTL_MEM_ALLOC_EX` 对 `BASE_MEM_FIXED`/`FIXABLE`（bit 22..31）全部返回 `EINVAL`/`ENOMEM`，不开放固定 GPU VA 区间。 |
| Sparse Binding / Residency（10 核心 + 3 稀疏原子） | 跳过（内核不支持） | MTK kbase 1.30 `KBASE_IOCTL_MEM_ALIAS` 拒绝 0-handle 稀疏空洞（`ENOMEM`），`MEM_COMMIT` 仅支持连续线性页扩缩，不开放 64 KiB 离散页表重映射。 |
| `vertexPipelineStoresAndAtomics` | 默认关闭（opt-in） | Mali-G925 256 连续顶点组硬件重试语义与规范存在边界冲突，与闭源驱动及上游保持一致默认关闭。 |
| Android AHB / Gralloc / SurfaceFlinger | 不在范围 | 本分叉面向 Linux arm64 / Termux 用户态，不介入 Android HAL。 |
