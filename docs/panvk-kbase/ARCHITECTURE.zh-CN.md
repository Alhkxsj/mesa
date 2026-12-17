[English](ARCHITECTURE.md) | [简体中文](ARCHITECTURE.zh-CN.md) | [首页](README.zh-CN.md) | [分支](BRANCHES.zh-CN.md) | [架构与参数](ARCHITECTURE.zh-CN.md) | [开发与CI](DEVELOPMENT.zh-CN.md) | [状态与数据](STATUS.zh-CN.md) | [更新日志](CHANGELOG.zh-CN.md) | [路线图](ROADMAP.zh-CN.md) | [Termux](TERMUX.zh-CN.md) | [许可证](LICENSING.md)

# 架构与运行时参数

本文说明 PanVK `mali_kbase` 后端的内部模块、运行时环境变量，以及已验证的硬件与内核限制。

## 1. 整体架构

```text
  Vulkan 应用 / Zink (OpenGL 4.6 / GLES 3.2) / DXVK / 游戏引擎
                             │
               libvulkan_panfrost_kbase.so
    ┌────────────────────────┴────────────────────────┐
    │ PanVK Vulkan 1.4 前端 + NIR Lowering            │
    │  • BVH4/HPLOC/Refit 光追 · BC1-7 解码 · VRS     │
    │  • FAU Push-UBO · FS 懒编译 · TBDR 优化         │
    ├────────────────────────┬────────────────────────┤
    │ Bifrost C              │ KRAID Rust             │
    └───────────┬────────────┴────────────┬───────────┘
                ▼                         ▼
┌─────────────────────────────┐  ┌─────────────────────────────┐
│ pan_kmod kbase CSF 后端     │  │ WSI (X11 DRI3 / Wayland)    │
│  • 双队列 (Compute/Graphics)│  │  • DRI3 raw / std           │
│  • 多 CmdBuf 批处理提交     │  │  • DRM-less Wayland kopper  │
│  • 14 桶 LIFO/LRU BO 缓存   │  │  • KCPU sync_file 围栏      │
│  • WFE / 自适应 ISB 等待    │  └─────────────────────────────┘
│  • MTK SLC (group 6)        │
└──────────────┬──────────────┘
               │ ioctl / mmap
      /dev/mali0 (mali_kbase)      @panvk-kbase-powerd (SOCK_SEQPACKET)
                                     └─ panvk-kbase-powerd + guardian
                                        52-OPP Energy Model / 40Hz 遥测 / IPA PID
                                        GED GPU + DCS + DVFSRC DDR
```

## 2. 核心子系统

### 2.1 `kbase` 内核对接、CSF 提交与缓存管理

- **UAPI 与队列模型**（`src/panfrost/lib/kmod/kbase_{kmod,csf}.c`、`src/panfrost/vulkan/csf/panvk_kbase_compute_queue.inc`）：
  - 直接通过 `/dev/mali0` 对接 `mali_kbase` CSF（UAPI `1.12`–`1.38`），向 Vulkan 暴露 Compute 和 Graphics 队列族。UAPI `1.18`–`1.30` 已在 G720/G925 实机验证；`1.12`–`1.17`（Pixel 7，G710）和 `1.35`–`1.38`（G1、Pixel 9 G715）依据厂商内核头文件实现，并通过主机侧模拟测试。低于 1.12 的 UAPI 不在支持范围内。
  - CSG 创建依次尝试 120（UAPI 1.36+）、112、40、32 字节 ioctl 布局，遇到 `ENOTTY` 时回退，并按上下文缓存被拒绝的布局；1.6 布局只作为最终回退。UAPI 1.35 起 CSG 拥有 CS_USER 页，每个 stream 使用 16 字节槽位（`csi_index * 16`）访问 `CS_INSERT`、`CS_EXTRACT` 和 `CS_ACTIVE`。v12 之前上报 96 个 CS 寄存器；可执行 BO 会清除 `SAME_VA`、CPU 缓存和 coherent 标志。
  - MediaTek PBHA 内核的 `MEM_ALLOC_EX` 为 72 字节。后端在 `ENOTTY` 后回退到旧版 `MEM_ALLOC` 并缓存该选择；`MEM_IMPORT` 支持 24 字节和 40 字节布局。
  - 修复了 `KBASE_GPUPROP_RAW_THREAD_FEATURES` 位掩码（`& 0x3fffff`，`65,536` 寄存器/核）和上游 `pan_compute_max_threads_per_core()` 截断问题，恢复 Valhall 2048 线程/核调度。
  - 单次 `vkQueueSubmit` 内最多 32 个 Command Buffer 合并为每个活跃子队列单条 ring entry / 单次 doorbell（`PANVK_KBASE_SUBMIT_BATCH=1`）；Secondary Command Buffer 结尾不做全芯片 `L2+LSC` 清理；提交尾清与纯图形 Timeline Semaphore 信号融合进尾批，省去空队列多余 doorbell。
  - 屏障刷新按子队列归属细化（`collect_subqueue_cache_flushes()`）：`HOST_WRITE` 仅刷目标子队列，RO L1 `OTHERS=INVALIDATE` 按目标阶段过滤，避免纯图形 RTT 采样误唤醒空闲 `COMPUTE` 子队列。
- **低开销同步等待**：
  - `kbase_csf_wait()` 在 `IO_COHERENT` BO 上默认使用 `CNTVCT_EL0` 计时与自适应 `1× / 4× / 8× ISB` 退避短自旋（`PANVK_KBASE_WAIT_WFE=0`，避免 `WFE` 依赖内核中断唤醒带来的 ~20 µs 短帧延迟；显式设 `=1` 可启用 `sevl/wfe/ldaxr`）。`panvk_kbase_timeline.c` 的 Timeline Semaphore 等待仍默认使用最长 2 ms 的 `ldaxr/wfe`（可用 `PANVK_KBASE_NO_WFE=1` 关闭），规避 `glFinish`/`vkWaitSemaphores` 的 condvar 唤醒悬崖。
- **用户态 14 桶 BO 缓存与天玑 SLC**：
  - `kbase_kmod.c` 内置 14 档 2 的幂分桶 BO 缓存（`4 KiB`–`32 MiB`，按 `(vm, size, req_flags)` 精确匹配，桶内 LIFO 保热 TLB/SLC、全局 LRU 默认 128 MiB 上限 / 2 s TTL，`munmap`/`MEM_FREE` 在锁外执行，遇 OOM 自动清空重试）。
  - 通过 `kbase_kmod_dev_gpu_mem_group()` 统一探测 `/sys/devices/platform/mgm` 与 `prod_id`，在天玑 G720/G925 上自动对纯 GPU 显存和 Tiler Heap 绑定 MTK SLC `group 6`（失败退回 `group 0`）；驱动内部控制流/同步 BO（CSF ring、seqno、timeline、priv_bo）默认开启硬件 ACE-Lite `IO_COHERENT`。

### 2.2 功耗、调频与温控仲裁器（`panvk-kbase-powerd`）

源码位于 `src/panfrost/vulkan/panvk_kbase_powerd.c`、`panvk_kbase_dvfs.c` 与 `panvk_kbase_power_proto.h`：

- **单点进程隔离与故障恢复**：
  - Vulkan 进程不再直接写 GED/DVFSRC sysfs，而是按需拉起 `/usr/lib/aarch64-linux-gnu/panvk-kbase-powerd`（仅依赖 `libc.so.6`），通过抽象命名空间 `SOCK_SEQPACKET`（`@panvk-kbase-powerd`）建立一连接一投票的关系，并使用 `SO_PEERCRED` 校验与单 PID 限额（最多 8 连接/PID，全局 64 客户端）。
  - 客户端崩溃或被 `SIGKILL` 时，内核立即断开 socket，仲裁器撤票并回落至剩余客户端所需档位或空闲基线；仲裁器自身带管道守护子进程 `panvk-powerd-g`，即便仲裁器本身被 `SIGKILL`，守护进程也会在管道 EOF 时还原硬件基线。
- **52 档连续能量模型与 40 Hz 硬件忙碌度闭环**：
  - 启动时直接读取 `/proc/gpufreqv2/stack_working_opp_table`（MT6991 为 52 档，`338..1612 MHz`）与 `/sys/class/devfreq/mtk-dvfsrc-devfreq/available_frequencies`（10 档，`754..9594 MHz`），按 $P(f) \propto f \cdot V(f)^2$ 动态计算核数优先 DCS 拐点（约 `572 MHz`）和 `balanced` 55% 功耗效率拐点（约 `1,170 MHz`）。
  - 驱动通过 `kbase_csf_queue_is_busy()` 以 4 ms 粒度无系统调用采样 `IO_COHERENT` CSF `seqno_map`，上报每个客户端真实的 `gpu_busy_us / gpu_wall_us`（空闲自动停泊）；仲裁器以 40 Hz（25 ms）比例闭环 $f_{\text{next}} = f_{\text{cur}} \cdot (U / U_{\text{target}})$ 连续调频，并解耦控制 DDR 频点（结合 GPU 频率比与内存停顿压力）。
- **ARM IPA 连续温控 PID**：
  - 以 250 ms 周期读取 SoC 温度，在 `74°C` 开启、`82°C` 目标、`92°C` 临界区间内做比例-微分平滑限频（每次调整 1–3 档），避免阶跃降频震荡。
- **策略档位**（`PANVK_KBASE_MTK_PROFILE`）：
  - `auto`（默认）：连续闭环，低负载回落低频与省电核数，高负载可拉满 OPP 0 与最高 DDR；
  - `balanced`：频率上限锁定在能量模型 55% 功耗拐点（MT6991 约 `1,170 MHz`），适合长时间游戏或散热受限场景；
  - `max`：锁定满核、满频、最高 DDR，适合固定条件基准测试；
  - `off`：不连接仲裁器，完全交由内核/系统默认调频。

### 2.3 着色器管线、TBDR 与热路径优化

- **FAU Push-UBO（VS / FS / Compute）**：
  - `lower_fau_push_ubos()` 将静态常量偏移 UBO 读取提升为 0 周期 FAU `nir_load_push_constant`，偏移上限 `16 KiB`，支持多区间切分并按 `load_count` 排序优选；
  - 共享发射路径 `cmd_emit_fau_push_ubos()` 在 Mali v12+ 使用 `r16..r31` 64B cacheline 突发加载，并对 VS/FS 与 Compute 分别维护精确的 set 脏掩码与屏障失效。
- **Draw / Dispatch CPU 热路径**：
  - `CmdPushConstants2KHR` 字节比对早退、`CmdBindPipeline` / `CmdBindDescriptorSets` 重复绑定跳过、`PANVK_CSF_DESC_DIRTY` / `PANVK_VB_DIRTY_CMP` / `PANVK_CSF_FS_IDLE_CLEAN` 细粒度脏位追踪、设备级 64 KiB Command Buffer Slab 缓存（`PANVK_CMD_SLAB_CACHE`），以及 Compute WLS 内存复用（新需求 `<= wls_size` 时避免每 dispatch 重新分配）。
- **TBDR 与 Valhall 硬件特性**：
  - **v13 HSR Prepass**：默认开启，修复 KRAID `fs.hsr` 元数据与 `tile_z_budget` 边界，可通过 `PANVK_DEBUG=no_hsr_prepass` 关闭。
  - **第 5 代 DVS（Deferred Vertex Shading）**：`PANVK_KBASE_DVS=1` 默认开启，在 `arch >= 12` 满足条件时自动切入 `MALI_IDVS_SHADING_MODE_DEFERRED`，深度/阴影 pass 或含全局写 VS 回退 `EARLY`。
  - **片元着色器懒编译变体**：`PANVK_FS_LAZY_VARIANTS=1` 延迟生成 `DEPTH_BOUNDS` 与 `STATISTICS` 变体，降低管线冷编译耗时。
  - **存储/带宽减负**：`LOAD_OP_DONT_CARE/NONE` 与 `STORE_OP_NONE` 消除无效 DRAM 预载/写回；ASTC/ETC2 采用 4×4 `U_INTERLEAVED` + GPU 直接计算拷贝（`PANVK_COMPRESSED_U_TILED=1`）减少小 mip 显存膨胀；CRC 事务消除覆盖 `MUTABLE_FORMAT` 与 `<= 8 Bpp` 格式。
  - **硬件原生与计算补齐特性**：原生 ASTC 3D（全部 30 种 LDR/sRGB/HDR 格式）、原生 HW VRS（`VK_KHR_fragment_shading_rate`，7 档速率，U-interleaved `R8_UINT` 附件）、4 流 GS/XFB、多视图 GS/TES、PatchList Restart、GPU Compute 双平面 BC1–BC7 透明解码（Plane 0 保原始块、Plane 1 存 `U_INTERLEAVED` 解码图）。

### 2.4 双 Valhall 编译器（Bifrost C & KRAID Rust）

- **共享 NIR 优化**：`arch >= 9` 收紧 `nir_opt_peephole_select(limit=8, expensive_alu_ok=false)`，并增加 `pan_nir_opt_sink_alu_of_phi()` 将合并块里与单位元组合的整数 ALU 下沉到非单位元分支。
- **Bifrost C**：修复 `bi_find_loop_blocks()` 反向 BFS 为 O(V+E)、压力感知输入消息前移（隐藏纹理/属性/访存延迟）、块内 64-bit split 去重与小常量 `fpow` 展开。在 `PAN_USE_KRAID=0` 或未编入 KRAID 时使用。
- **KRAID Rust（`PAN_USE_KRAID=all|cs|vs,fs`）**：在 `src/panfrost/compiler/kraid/` 中补齐 Valhall NIR 优化、全局 CFG scoreboard（`assign_sb`）、32-reg 重算与 helper discard，并在 `spill.rs` 中为喂给溢出 `PhiDst` 的常量/非 SSA `PhiSrc` 预留 `edge_temp_bytes` 寄存器余量（避免 `live_out` 超出 `248 B` 上限）。在编入 KRAID 的构建中，它是 CSF Valhall（arch >= 10）的默认编译器。Debian 安装包的 profile 设置 `PAN_USE_KRAID=all`；Termux profile 使用驱动默认值。设 `PAN_USE_KRAID=0` 可强制使用 Bifrost。

### 2.5 纯 GPU 光线追踪（`panvk-bvh-v2`）

源码位于 `src/panfrost/vulkan/bvh/`、`panvk_vX_acceleration_structure.c`、`panvk_nir_ray_tracing.{h,c}` 与 `panvk_nir_lower_ray_queries.c`（`main` HEAD `050ab38`）：

- **节点格式与内存布局**：
  - `panvk_bvh_box_node` 为 128 字节 4 叉 AoS BVH4（`bounds[4]`、`children[4]`、`parent`、`child_opaque_flags`、`child_inv_cull_mask`）；`panvk_bvh_header` 保持 64 字节（记录 `root_flags`、`non_root_boxes_offset`、`box_node_count`）；序列化兼容 UUID 为 `panvk-bvh-v2`。
  - 布局把叶子节点放在固定根节点（offset 192）之后、非根 box 节点放在叶子之后，使 `COMPACT` 能直接裁掉未使用的 box 槽位而不产生空洞。
- **BVH 构建与折叠**：
  - 在 `!PREFER_FAST_BUILD && leaf_node_count > 4` 时走无锁 `VK_INTERNAL_BUILD_TYPE_HPLOC`（已修复上游 `hploc_internal.comp` 负索引越界读与 Valhall WLS 共享内存 `barrier()`），否则走 LBVH；
  - `leaf_node_count > 4096` 或非快速构建 TLAS 启用 64-bit Morton 排序（小场景保留 32-bit 避免 64-bit 排序着色器长编译）；
  - 编码阶段改为 CSF 驱动的逐层自顶向下 SAH BVH4 折叠（`panvk_bvh_encode_{init,level,finalize}.comp`），双队列乒乓复用排序缓冲（额外 `buildScratchSize = 0`）。动态 `cs_while` 循环内使用 `PANVK_CSF_BARRIER_WAIT`（而非递增 CPU sync point 的 `PANVK_CSF_BARRIER_SYNC`），保证同步计数一致。
- **自底向上 BLAS Refit（`VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR`）**：
  - 通过 `panvk_bvh_update.comp` 对固定槽位叶子（`VK_BUILD_FLAG_ALWAYS_ACTIVE`，零额外 AS 内存）执行无锁自底向上 AABB 刷新，支持三角形与 AABB、原地（`src == dst`）与异地（`src != dst`）更新及 NaN 安全非活跃图元处理。
- **标量 SIMT 友好的 BVH4 遍历**：
  - 针对 Mali Valhall 标量寄存器压力，采用两两配对的 16B 对齐 128-bit AoS 边界流式加载（`children[2] == INVALID` 时直接跳过后半段）、6-CAS 稳定相邻交换排序网络（保证等 `tmin` 节点顺序与下溢重启一致，满足水密性）、16 槽（64B = 1 cacheline）环形短栈 + `panvk_rt_find_next_sibling` 下溢重启、cull flags 与 TLAS `inv_cull_mask` 子树剪枝，以及单 `rcp_det` 早退 Woop 三角形求交。

### 2.6 WSI 与 Zink

- **X11 DRI3**：支持 `PANVK_KBASE_DRI3=raw`（Termux:X11 等无 DRM 代理）和 `std`（原生 Xorg）。`x11_use_composited_immediate()` 仅在合成/raw-fd/无 idle fence 代理上对 `IMMEDIATE` 走最新帧替换与 6 缓冲池，原生 Xorg 保持规范 `ASYNC_MAY_TEAR` 与 4 缓冲 `MAILBOX`。非一致交换链的 `DMA_BUF_IOCTL_SYNC` 在无锁区间完成，避免阻塞 Present 事件线程。
- **Wayland**：支持无 DRM render node 的 EGL `kopper` 零拷贝（`zwp_linux_dmabuf_v1` 自动协商 AFBC / U-interleaved / LINEAR），在 UAPI `>= 1.30` 默认启用 KCPU `sync_file` 围栏直通。
- **Zink**：
  - `zink_can_reorder()` 惰性启用 `reordered_cmdbuf`，消除非 renderpass 场景每帧多余的全局屏障；
  - 板块 A（`068d491`）：无等待 `shadow_readonly_busy_buffer()`、`HOST_CACHED` 门控 CPU 拷贝、非一致按区刷盘、按 batch 写脏门控 `TRANSFER_WRITE→HOST_READ` 屏障；
  - 板块 B（`97e027a`）：解耦 Valhall 不支持的动态 provoking vertex（改为 1-bit 静态键 `pv_last`），启用完整 EDS3、`have_full_ds3`、32-bit `optimal_keys`、GPL Fast-Linking，并合并 FBO 双附件屏障。

## 3. 运行时环境变量参考

默认值与当前 `main` 源码一致；生成的 `/etc/profile.d/panvk-kbase.sh` 覆盖某项时，表中会注明。

### 3.1 设备选择与内核后端

| 变量 | 默认值 | 说明 |
|---|---|---|
| `PANVK_KBASE_DEVICE` | 未设置（`/etc/profile.d/panvk-kbase.sh` 设为 `/dev/mali0`） | 显式指定 `mali_kbase` 设备节点路径 |
| `PAN_KMOD_RESTRICT_TO_BACKENDS` | `all`（profile 设为 `kbase`） | 限定 `pan_kmod` 后端列表（如 `kbase`） |
| `PANVK_KBASE_MEM_GROUP` | 自动探测（天玑 G720/G925 为 `6`，其余 `0`） | 覆盖 MTK SLC memory group（`0..15`；设为 `0` 关闭 SLC） |
| `PANVK_KBASE_IO_COHERENT` | `1` | 驱动内部控制流/同步 BO 启用硬件 ACE-Lite（`0` 关闭） |
| `PANVK_KBASE_BO_CACHE` | `1` | 启用 kbase 14 桶用户态 BO 缓存（`0` 关闭） |
| `PANVK_KBASE_BO_CACHE_MB` | `128` | 用户态 BO 缓存容量上限（MiB，最大 `512`） |
| `PANVK_KBASE_USER_CACHE_SYNC` | `1` | 在 ARM64 用户态执行 `dc civac` 缓存维护（`0` 强制走内核 ioctl） |
| `PANVK_KBASE_DMA_HEAP` | 自动探测（依次尝试 `/dev/dma_heap/system`、`mtk_mm`、`system-uncached`、`mtk_mm-uncached`） | 导出 dma-buf 时使用的 DMA-HEAP 路径；设为 `0` 可禁用 |
| `PANVK_KBASE_WAIT_WFE` | `0`（opt-in） | 设 `1` 时 `kbase_csf_wait()` 使用 `sevl/wfe/ldaxr`；默认 `0` 走 `CNTVCT_EL0` + 自适应 ISB 自旋 |
| `PANVK_KBASE_NO_WFE` | `0` | 设 `1` 关闭 `panvk_kbase_timeline.c` 中的 Timeline `ldaxr/wfe` 等待 |
| `PANVK_KBASE_WAIT_SPIN_US` | `250`；arch 12（G720）为 `600` | 进 `ppoll` 睡眠前的用户态短自旋上限（微秒） |
| `PANVK_KBASE_ASYNC_SUBMIT` | `1` | 异步提交门铃控制（`0` 退回同步等待每次提交） |

### 3.2 功耗、调频与 `panvk-kbase-powerd`

| 变量 | 默认值 | 说明 |
|---|---|---|
| `PANVK_KBASE_MTK_PROFILE` | `auto` | MTK 调频策略：`auto` / `balanced` / `max` / `off` |
| `PANVK_KBASE_MTK_BOOST` | `1` | 兼容总开关；设为 `0` 等同于 `PANVK_KBASE_MTK_PROFILE=off` |
| `PANVK_KBASE_DDR_BOOST` | `1` | 允许仲裁器调节 `mtk-dvfsrc-devfreq` DDR 频点（`0` 仅调 GPU） |
| `PANVK_KBASE_IDLE_HYSTERESIS_MS` | `0` | 客户端空闲进入降频衰减前的保持时间（毫秒）；默认 0 以避免 r44 单 CSG 的 power_policy 竞争 |
| `PANVK_KBASE_POWERD` | 自动查找库同目录或 `/usr/lib/aarch64-linux-gnu/panvk-kbase-powerd` | 手动指定 `panvk-kbase-powerd` 可执行文件路径 |
| `PANVK_KBASE_POWERD_SOCKET` | `panvk-kbase-powerd`（抽象命名空间 `@panvk-kbase-powerd`） | 覆盖仲裁器监听/连接的抽象 socket 名 |
| `PANVK_KBASE_POWERD_VERBOSE` | 未设置 | 设为 `1` 让自动拉起的 `panvk-kbase-powerd` 输出详细调频日志 |
| `PANVK_KBASE_DVFS` | 未设置 | 可选 devfreq 覆盖：`none`（禁用）、`auto`（`quickstep_use_mcu`，不可用时回退 `capacity_use_mcu`）、`default`（`quickstep`）、`max` 或数值频率 |

### 3.3 编译器、特性开关与性能旋钮

| 变量 | 默认值 | 说明 |
|---|---|---|
| `PAN_USE_KRAID` | 编入 KRAID 时，CSF Valhall（arch >= 10）默认 `all`；Debian 安装包 profile 设为 `all` | 选择 KRAID Rust 编译器：`0` / `all` / `cs` / `vs,fs`；`0` 强制使用 Bifrost |
| `PANVK_KBASE_BC_EMULATION` / `PANVK_EMULATE_BC` | `1`（Valhall 无原生 BC 时） | 设为 `0` 关闭 GPU Compute BC1–BC7 解码并隐藏 `textureCompressionBC` |
| `PANVK_KBASE_EXPERIMENT` | 未设置 | 逗号分隔实验/回退开关：`apiVersion1.3` / `1.2` / `1.1` / `1.0`、`vertexPipelineStoresAndAtomics` |
| `PANVK_DEBUG` | 未设置 | 调试标志（含上游标志与本 fork 扩展：`no_hsr_prepass`、`startup`、`alias_writeback`、`first_frame`、`alias_geometry`、`kcpu_event`） |

所有 `panvk_perf_knobs`（`src/panfrost/vulkan/panvk_perf_knobs.h`）均**默认开启（`1`）**，设 `<NAME>=0` 可单独关闭做 A/B 排查：

| 旋钮 | 控制内容 |
|---|---|
| `PANVK_CSF_FS_IDLE_CLEAN` | 连续无 FS 绘制（如 depth-only）保持 FS 状态干净不重发 |
| `PANVK_CSF_DESC_DIRTY` | 仅标脏实际使用变更 set 的着色器阶段 |
| `PANVK_VB_DIRTY_CMP` | `CmdBindVertexBuffers2` 仅在地址/大小/数量变更时标脏 VB |
| `PANVK_DESC_POOL_HINT` | 描述符池维护最低空闲字提示并按字重置 |
| `PANVK_PRELOAD_BARRIER_TRACK` | 追踪片元写集，未触及附件的 preload 跳过片元队列排空 |
| `PANVK_LOGICOP_FPK` | 不读目标的 LogicOp（`CLEAR`/`COPY`/`COPY_INVERTED`/`SET`）保留 FPK/HSR |
| `PANVK_CMD_SLAB_CACHE` | 跨 CommandPool 的 64 KiB CS/Descriptor/TLS Slab 缓存 |
| `PANVK_PRINTF_FAST_SKIP` | 无着色器引用 printf 时跳过 `vk_check_printf_status()` |
| `PANVK_CSF_FAU_PUSH_UBO` | Valhall CSF VS/FS/Compute 静态 UBO 提升至 FAU（含 v12+ 64B 突发） |
| `PANVK_KBASE_SUBMIT_BATCH` | 单次提交多 CmdBuf 合并及尾清收敛 |
| `PANVK_KBASE_DVS` | 第 5 代 Valhall（`arch >= 12`）硬件 Deferred Vertex Shading |
| `PANVK_FS_LAZY_VARIANTS` | 懒编译 `DEPTH_BOUNDS` / `STATISTICS` 片元着色器变体 |
| `PANVK_COMPRESSED_U_TILED` | ASTC/ETC2 采用 4×4 `U_INTERLEAVED` + GPU 直接计算拷贝 |

### 3.4 WSI 与显示

| 变量 | 默认值 | 说明 |
|---|---|---|
| `PANVK_KBASE_WSI_NATIVE` | 默认原生（profile 设为 `1`）；设为 `0` 关闭 | 原生 X11 DRI3 / Wayland WSI；非零值优先于 `PANVK_KBASE_WSI_SW` |
| `PANVK_KBASE_WSI_SW` | 未设置 | 软件回退 WSI；需与 `PANVK_KBASE_WSI_NATIVE=0` 同时设置 |
| `PANVK_KBASE_DRI3` | 未设置（profile 设为 `raw`） | `raw` / `termux` 走 Termux:X11 兼容 raw-fd 路径；`std` 走标准 DRI3（兼容别名 `WSI_X11_TERMUX=1`） |
| `PANVK_KBASE_DRI3_IDLE_FENCE` | 自动 | 覆盖 X11 DRI3 Present idle fence 行为（`0` / `1`） |
| `PANVK_KBASE_WSI_KCPU_FENCES` | UAPI `>= 1.30` 默认 `1`；`1.18..1.29` 默认 `0` | 启用或禁用 KCPU `sync_file` 围栏；设为 `0` 强制 CPU 等待，设为 `1` 可在 1.18–1.29 手动开启 |
| `PANVK_KBASE_WSI_NO_MODIFIERS` | `0` | 设为 `1` 强制 WSI 禁用 DRM format modifiers（回退线性缓冲） |

### 3.5 其他功能与诊断开关

以下功能开关默认开启，设为 `0` 可关闭对应优化。诊断开关只增加输出，或改变保护路径。

| 变量 | 默认值 | 说明 |
|---|---|---|
| `PANVK_FAST_INDIRECT_PATCH` | `1` | 使用快速间接实例化属性修补；`0` 恢复软件循环 |
| `PANVK_SKIP_CLEAN_ROL1` | `1` | 在跨内存屏障延迟 Clear 后跳过 RO L1 clean；`0` 恢复 |
| `PANVK_DEFER_CLEAR` | `1` | 将纯 Clear 延迟到后续 Render Pass；`0` 关闭 |
| `PANVK_DEFER_CLEAR_MEMBAR` | `1` | 在依赖允许时跨内存屏障保留延迟 Clear；`0` 关闭 |
| `PANVK_MERGE_RP` | `1` | 合并连续同 FBO Render Pass；`0` 关闭 |
| `PANVK_CSF_INLINE_COPY` | `1` | 在 CSF 命令流中内联小 buffer 拷贝；`0` 关闭 |
| `PANVK_BLIT_DOWNSCALE_2X` | `1` | 将两级 mipmap 合并为硬件 `RT_DOWNSCALE_2X` pass；`0` 关闭 |
| `PANVK_KBASE_TILER_INITIAL_CHUNKS` | 未设置 | 覆盖初始 tiler heap chunk 数（`1`..`max_chunks`） |
| `PANVK_KBASE_LOCK_DIR` | `/run/anland-mobilegl` 可写时使用，否则 `/tmp` | `panvk-kbase-powerd` active lock 文件目录 |
| `PANVK_KBASE_DIAG_CSF` | 未设置 | 向 stderr 输出每次 prepare/publish 的 CSF 诊断 |
| `PANVK_KBASE_DIAG_RES` | 未设置 | 输出 Render Pass 资源诊断 |
| `PANVK_KBASE_HIDE_TIMING` | 未设置 | 启用堆换新计时诊断；只打印，不改变行为 |
| `PANVK_KBASE_TS_QUERY_REJECT` | 未设置 | 恢复对包含 timestamp query 的命令缓冲的拒绝 |
| `PANVK_KBASE_TIMELINE_NO_WAKE` | 未设置 | 仅测试：跳过 timeline 唤醒信号，不应随产品启用 |
| `PANVK_KBASE_ALIAS_ENTRIES` | `2` | `alias_geometry` 调试探针的 alias entry 数（2–4） |

`PANVK_KBASE_PROBE_DEBUG`、`PANVK_KBASE_TEST_*` 等测试变量不属于运行时接口。

## 4. 已验证的硬件与内核边界

以下限制均经过 Mali-G925 MC12 硬件文档/genxml 核查或 `mali_kbase` 1.30 真机 ioctl 探针确认：

| 项目 | 状态 | 原因与实测依据 |
|---|---|---|
| **Valhall / 5th-Gen 硬件 RTU 指令加速** | 不支持 | Mali-G925 虽带有 `GPU_FEAT_RAY_INTERSECTION` 能力位（仅用于 Immortalis SKU 识别），但 Arm 未在文档或上游 Mesa（`isa-v9-v14.xml`、`valhall/ISA.xml`、`kraid/ops.rs`、`genxml/v13.xml`）中公开 RTU 指令编码与硬件 BVH 格式。当前光追完全基于 GPU Compute BVH4 实现。 |
| **Sparse Binding / Residency**（10 项核心特性 + 3 项稀疏原子） | 不支持 | 直调 MTK `mali_kbase` 1.30：`KBASE_IOCTL_MEM_ALIAS` 拒绝 0-handle 稀疏空洞（`ENOMEM`），`MEM_COMMIT` 仅支持连续线性扩缩，内核不开放 64 KiB 离散页表重映射。 |
| **`bufferDeviceAddressCaptureReplay` / `descriptorBufferCaptureReplay` / `EXT_map_memory_placed`** | 不支持 | 直调 MTK `mali_kbase` 1.30 `KBASE_IOCTL_MEM_ALLOC_EX`：`flags` bit `22..31`（含 `BASE_MEM_FIXED` / `BASE_MEM_FIXABLE`）全部返回 `EINVAL`/`ENOMEM`，内核不开放固定 GPU VA 分配。 |
| **`smoothLines`、`stippled*Lines` ×3** | 不支持 | `src/panfrost/genxml/v13.xml` 确认 Mali-G925 硬件无点画（stipple）寄存器与原生平滑线光栅器。 |
| **`shaderFloat64`** | 不支持 | Valhall 指令集无原生 FP64 算术。 |
| **`protectedMemory` / `pipelineProtectedAccess` / `bufferDeviceAddressMultiDevice`** | 不适用 | 受保护内存依赖 Android TEE 提交路径，Linux chroot 不可用；多设备 BDA 不适用于单 GPU 平台。 |
| **`vertexPipelineStoresAndAtomics`** | 默认关闭（opt-in） | 预分配 64–128 MiB Tiler Heap 可压掉绝大部分 `TILER_OOM` 重试，但实测在 288 次 `atomicrmw.vert` 中仍有 1 例 256 连续顶点组重试失败（99.65%）。与闭源 r49p1 和上游一致，保持默认关闭，可通过 `PANVK_KBASE_EXPERIMENT=vertexPipelineStoresAndAtomics` 手动开启。 |
