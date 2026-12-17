[English](CHANGELOG.md) | [简体中文](CHANGELOG.zh-CN.md) | [首页](README.zh-CN.md) | [分支](BRANCHES.zh-CN.md) | [架构与参数](ARCHITECTURE.zh-CN.md) | [开发与CI](DEVELOPMENT.zh-CN.md) | [状态与数据](STATUS.zh-CN.md) | [更新日志](CHANGELOG.zh-CN.md) | [路线图](ROADMAP.zh-CN.md) | [Termux](TERMUX.zh-CN.md) | [许可证](LICENSING.md)

# 版本变更记录（Changelog）

本页记录 `mali_kbase` 后端的发布沿革，以及 Mali-G925 MC12 上 `libvulkan_panfrost_kbase.so`（`-O3`）的 SHA-256 链。当前发布信息与验证结果见 [STATUS.zh-CN.md](STATUS.zh-CN.md)；安装包和校验值见[发布页](https://github.com/Alhkxsj/mesa/releases/tag/kbase-20261208)。

## SHA-256 哈希链（`-O3`）

```text
f111a22a (frozen) -> 43fc363c -> 53fb2930 -> cb34e2ea -> 4f983d2f -> adf672c6 ->
8c092512 -> 142f870f -> ec4c1374 -> a57e466d -> b18bf026 -> 33086689 -> d4b74ed5 ->
1a419da1 -> 9743cf13 -> 03504011 -> 85599ddf -> 01860bed -> cbc0a43f -> 5edcfb54 ->
c495ab3b -> f526c982 -> 4d6dc93f -> 34583484 -> cea4de42 -> f7cbe2c2 -> 3821ded1 ->
6f8c0f0f -> a3b5426c -> 76878b2b -> 09e70191 -> 2c734df4 -> a5462f88 -> ec73ab46 ->
11bc88b3 -> 4faa0cb2 -> b580eb1e -> b9f11a64 -> d84341ad -> 8b37cd7a -> 9c48b019 ->
25ff13ae (20261207-1) -> 857c8d7b (20261208-1) -> 14226899 (20261218-1, 20261218-2)
```

## 2026-12-18 — Debian `20261218-2` / Termux `termux20261218.7`

重打安装包，以包含重写后的文档和 Termux profile 改动。

- Debian `20261218-2` 内嵌当前文档；驱动二进制不变（`14226899…`）。包校验值不再重复写入包内的 [STATUS.zh-CN.md](STATUS.zh-CN.md)，以发布页的 `SHA256SUMS.txt` 为准。
- Termux `termux20261218.7` 在包内仲裁器可执行时由 profile 导出 `PANVK_KBASE_POWERD`。驱动源码与 `termux20261217.6` 相同。
- `kbase-20261208` 现指向 Debian 安装包的源码提交；两个包的实际源码提交见发布页。

## 2026-12-18 — Debian `20261218-1` / Termux `termux20261217.6`

本条目记录 2026-12-18 的首批安装包。当时远端 `kbase-20261208` 标签指向 `bc25abe`；Debian 包构建自 `main@3574de8`，Termux 包构建自 `termux@3119e5c`。

### UAPI 1.12–1.38

- CSG 创建按内核 UAPI 选择 120（1.36+）、112 或 40 字节 ioctl 布局，并以 1.6 的 32 字节布局作为最终回退。遇到 `ENOTTY` 时尝试下一布局，并按上下文缓存被拒绝的布局。PanVK 接受的最低 UAPI 现为 1.12。
- UAPI 1.35 将 CS_USER IO 从队列所有改为 CSG 所有。每个 stream 的 `CS_INSERT`、`CS_EXTRACT` 和 `CS_ACTIVE` 现在使用 `csi_index * 16` 的偏移。
- MediaTek PBHA 内核的 `MEM_ALLOC_EX` 为 72 字节，而非 64 字节。驱动在 `ENOTTY` 后回退到旧版 `MEM_ALLOC` 并缓存该选择；`MEM_IMPORT` 按 24 字节和 40 字节布局探测。
- `main` 分支移植了 G710 型号、v12 之前 96 个 CS 寄存器、可执行 BO 标志和 1.6 CSG 创建回退。Pixel 7 G710（UAPI 1.14）现在可以使用 1.12+ 的 OOM handler 路径。
- `termux` 分支合并了 `main`，包含 G710 和旧内核修复。`termux20261217.6` 由 CI 构建，包含 KRAID 和 `panvk-kbase-powerd`。

### 性能与平台改动（2026-12-09 – 2026-12-15）

本节的性能数字是 Mali-G925 开发机上的实测结果，运行日志未保存在仓库中；它们不属于 [STATUS.zh-CN.md](STATUS.zh-CN.md) 中的当前版本验证。

- `main` 增加了多 SoC 探测、任意 G925/CSF 核心数支持、默认原生 WSI、EGLDevice Zink 和原生 Wayland 同步。
- 提交路径增加了双队列纯图形提交、post-clean LSC 跳过、延迟纯 Clear Render Pass、同 FBO Render Pass 合并，以及更精细的屏障和缓存刷新归属。
- KRAID 增加了 Valhall NIR 优化、全局 CFG scoreboard、32 寄存器重算和 spill/FAU 改进。Zink 增加了惰性描述符、`general_layout` 修复、自传输屏障合并和 CPU 录制热路径优化。PanVK 默认关闭线程化 Command Buffer 路径。
- 间接实例化属性修补、跨内存屏障延迟 Clear 和 RO L1 跳过：Minecraft 26.3（1280×720，无 Sodium）Vulkan 502 → 653 FPS，Zink 约 510 → 750 FPS；相关 CTS 911/911 通过。
- 用 `MALI_RT_DOWNSCALE_2X` 合并两级 mipmap blit：glmark2 `terrain` 511 → 636 FPS。
- 惰性描述符、`rp_tc_info`、`cs_builder` 拆分和扁平 FAU push-UBO：glmark2 `ideas` 每帧 CPU 周期减少 51%。
- 新增 Termux 工作流（`termux` 分支上的 `.github/workflows/build-panvk-termux.yml`）；推送到 `termux` 会构建 `.deb`，发布页副本为手动同步。

完整提交列表见 `git log 18bb4a0..3574de8`。

### 验证

- `pan-kmod-host` 87/87，`panfrost` 12/12，通过。
- Mali-G925 MC12（UAPI 1.30）：使用 Debian 安装包并启用 KRAID 时，`vkcube` 和 `rt_scene_probe` 通过。当前安装包未重新运行 `vkmark`，详见 [STATUS.zh-CN.md](STATUS.zh-CN.md)。
- UAPI 1.12–1.17 和 1.35–1.38 只有源码与主机侧模拟测试。

## `20261208-1`（`857c8d7b…` · `panfrost-g925-gl` 全栈合并回 `main` · `b3f0e42..18bb4a0`）

- **全栈合并回 `main`**：将 `panfrost-g925-gl`（含 `panfrost-9300`）快进合入 `main`，统一交付 PanVK Vulkan 1.4、Zink OpenGL 4.6 / GLES 3.2（默认）以及按需启用的原生 Gallium Panfrost OpenGL/GLES（`MESA_LOADER_DRIVER_OVERRIDE=panfrost`、`PAN_MESA_DEBUG=gl3`），同步接入 `./build.sh --profile full` 与 CI `full-o3` 打包。
- **原生 Panfrost + KRAID + OpenGL 4.6 能力补齐（`b01f76a..74e460e`）**：KRAID RA 强制 `force_half_regs`（1024-thread CS 32 寄存器上限）、`ARB_cull_distance` / `ARB_transform_feedback_overflow_query`、KRAID multi-DISCARD 调度、EDS3 `attachment_count` 与 Zink/TC `storeOp` 黑屏修复、`point_size_mov` 输出基址、Valhall 邻接图元、CSF 重初始化崩溃、TES `point_mode` 位置丢失、非分层 FBO `gl_Layer` 与 v11+ `flush_tiling` 排空。
- **6 项 CTS 驱动硬件故障与编译器修复（`eb1a07b..18bb4a0`）**：
  - `eb1a07b`：`gs_compact` v1/v2 全局加载改用 `nir_push_if` 保护（修复 `KHR-GL46.geometry_shader.*` 越界读 GPU 故障，133/133 PASS）。
  - `47dd195`：`fn_set_fbds_provoking_vertex` 的 `dump_region_size` 归属修正为 `PANVK_SUBQUEUE_FRAGMENT`（修复 `KHR-GL46.blend_equation_advanced.*` 空指针写 CSF 故障，88/88 PASS）。
  - `71d19c8`：`kraid/legalize.rs` `legalize_message()` 补齐 Valhall FAU 单槽位与带宽约束（修复 `KHR-GL46.texture_view.view_sampling` 非法双 uniform 槽 `LD_PKA`）。
  - `a11dc92`：`rasterizerDiscardEnable` 且 TES 写全局内存时启用 TES compute 路径（修复 `KHR-GL46.shader_image_load_store.basic-allTargets-loadStoreTES`）。
  - `8efdb83`：补齐 `VERTEX_SHADER -> COMPUTE_SHADER` 跨子队列屏障与 TCS/TES/GS stage 映射（修复 `KHR-GL46.gpu_shader5.*` 22/22 PASS 与 `KHR-GL46.texture_view.*` 7/7 PASS）。
  - `18bb4a0`：Zink 将 3D/Cube/Array 纹理上限钳制到 16K，防止溢出 `pipe_resource::array_size`（`uint16_t`）和 `pipe_box::z/depth`（`int16_t`）（修复 `KHR-GL46.direct_state_access.framebuffers_texture_layer_attachment` 的 `tb0`/`tb1` 写回缺页）。
- **系统安装态直跑验证（`-O3 + KRAID` 全栈，无 `LD_LIBRARY_PATH` 覆盖）**：`pan-kmod-host` + `panfrost` 单元测试 99/99 PASS；`dEQP-VK.subgroups.basic.*` 21/21 PASS；`KHR-GL46.geometry_shader.*` 133/133、`blend_equation_advanced.*` 88/88、`gpu_shader5.*` 22/22、`texture_view.*` 7/7 PASS；原生 Panfrost `dEQP-GLES31.functional.ssbo.atomic.*` 48/48 PASS；0 硬件故障。

## `20261207-1`（`25ff13ae…` · CI Run `47692964589` · `6a49367` + `2b229dd` + `050ab38` + `aab9c64`）

- **`050ab38`（RT v2：BVH4 + HPLOC + 64-bit Morton + BLAS Refit）**：
  - 节点升级至 128B 4 叉 AoS BVH4（`panvk-bvh-v2`），通过 CSF 逐层无锁乒乓队列做 SAH 折叠（零额外 build scratch）；
  - 接入 HPLOC（修复 `hploc_internal.comp` 负索引越界与 Valhall WLS 屏障）、按规模门控 64-bit Morton、实现自底向上 BLAS Refit（`panvk_bvh_update.comp`，32k 三角形 `updateScratchSize` 缩小 52.5×、Refit 提速 5.2×–5.7×）；
  - 优化标量 SIMT 遍历（配对 128-bit AoS 流式加载、6-CAS 稳定排序、16 槽短栈、cull flags / `inv_cull_mask` 剪枝、单 `rcp_det` Woop 求交）；
  - 修复动态 `cs_while` 间接派发使用 `PANVK_CSF_BARRIER_WAIT` 避免 timeline sync point 失步；修复 `kraid/spill.rs` `edge_temp_bytes` 预留防止寄存器溢出 panic。
  - 实测：`dEQP-VK.ray_query.*` 882/882 PASS（KRAID 549/549 + Bifrost 333/333），`rt_scene_probe 1280x720x60`（`max` 档）212.71 FPS / 471.98 MRays/s，VVL 0 错误。
- **`2b229dd`（KRAID 编译器优化）**：补齐 Valhall NIR 优化、全局 CFG scoreboard（`assign_sb`）、32-reg 重算与 helper discard。
- **`6a49367`（Draw / Dispatch 热路径与 Compute WLS 复用）**：`CmdPushConstants2KHR` 字节比较早退、重复管线/描述符绑定跳过、Compute WLS 小尺寸复用。
- **`aab9c64`（CI `.deb` 打包）**：`build.sh` 增加 `--deb-only`，补齐 `.deb` 运行时 `Depends`，CI `build-panvk-kraid.yml` 的 `o3` 任务直接产出 `.deb`。
- 验收：`run-acceptance.sh --fast` 全绿（Fast CTS 411/411、headless `vkmark` 五次中位 23,252、光追 155.64 FPS / 345.35 MRays/s 且 Bifrost/KRAID 逐像素一致、`dvfs_ddr_probe.sh` PASS、X11 DRI3 生命周期 0 泄漏）。

## `20261206-9`（`9c48b019…` · CI Run `47659336879` · `555653f` + `1a368f6` + `a0b2f6d`）

- **CSF 屏障按子队列精细化 + 纯图形 Timeline 融合（`555653f`）**：按子队列归属细化 `collect_subqueue_cache_flushes()`，恢复 `DRAW_INDIRECT_BIT` 免自等待，将纯图形批的 Timeline Signal 融合进尾批消除多余 doorbell（同步/Timeline/UBO CTS 983/983 PASS，多 Pass `glmark2` +5.9%~+6.2%）。
- **Compute FAU Push-UBO + 16 KiB 偏移 + v12+ 64B 突发（`1a368f6`）**：向用户 Compute 着色器开放 FAU Push-UBO，支持多区间切分与 `r16..r31` 64B 突发加载（CTS 1,235/1,235 PASS；16×`vec4` Compute UBO 微基准提速 +74.2%）。
- **kbase 12 桶 LIFO/LRU BO 缓存（`a0b2f6d`）**：4 KiB–8 MiB 分桶缓存（默认 64 MiB / 2 s TTL，锁外释放），并裁剪 `transient_bo` 刷盘范围（memory CTS 205/205 PASS；`WC 64K` Alloc+Map+Free 提速 130×–230×，`glmark2` `buffer:map` +13.8%）。
- 验收：`run-acceptance.sh --fast` 全绿（Fast CTS 411/411、headless `vkmark` 23,324、33 场景 `glmark2` 12,468）。

## `20261206-8`（`8b37cd7a…` · CI Run `47641048197` · `b820982` + `4c2d2e7` + `8275eb2` + Zink `068d491` / `97e027a`）

- **修复 MTK SLC Tiler Heap 永远未命中 Bug（`b820982`）**：修复 `(gpu_id >> 16)` 误比导致 `group 6` 未生效的问题，统一为 `kbase_kmod_dev_gpu_mem_group()`（12 场景 headless `vkmark` +3.7%，`texture aniso=16` +31%）。
- **共享 `CNTVCT_EL0` + 自适应 ISB 自旋 + FAU 128-bit 突发读 + CSF 512-word 精确批预算（`b820982`）**。
- **Valhall NIR 优化（`4c2d2e7` + `8275eb2`）**：`nir_opt_peephole_select(limit=8, expensive_alu_ok=false)` 与 `pan_nir_opt_sink_alu_of_phi()`。
- **Zink 板块 A + B（`libgallium` `e60d2430…`）**：UMA 无停顿 BO shadowing + 非一致按区刷盘 + 屏障门控；解耦静态 provoking vertex 解锁完整 EDS3 / `full_ds3` / `optimal_keys` / GPL fast-linking + FBO 双屏障合并（33 场景 `glmark2` 1280×720 从 `10,641 → 12,694`，累计 +19.3%）。

## `20261206-7`（`d84341ad…` · CI Run `47631686974` · `676e204` + `88e9010`）

- **连续 52 档能量模型 + 40 Hz CSF 硬件忙碌度遥测 + ARM IPA PID 温控仲裁器（`88e9010`）**：替代固定 7 档预设，直接解析硬件 OPP 表与 DVFSRC DDR 表，以 `f * V^2` 动态求拐点并以 40 Hz 闭环调频；74/82/92°C IPA PID 平滑温控。
- **合成显示 X11 `IMMEDIATE` 呈现修复（`676e204`）**：经 `x11_use_composited_immediate()` 限定仅在合成/raw-fd/无 idle fence 代理上走 drop-mode + 6 缓冲池，原生 Xorg 保留规范 `ASYNC_MAY_TEAR`（`DISPLAY=:1` 7 场景 `vkmark` `immediate` 23,155、`mailbox` 23,299）。

## `20261206-6`（`b9f11a64…` · CI Run `47626110221` · `43c60ec`）

- 片元着色器懒编译变体（`PANVK_FS_LAZY_VARIANTS=1`，`depth.format` 管线编译耗时 -23.2%，CTS 1,302/1,302 PASS）。
- TBDR `LOAD_OP_DONT_CARE/NONE` 与 `STORE_OP_NONE` DRAM 预载/写回消除（CTS 84/84 PASS）。
- ASTC/ETC2 `U_INTERLEAVED` 4×4 压缩块布局与 GPU 直接拷贝（`PANVK_COMPRESSED_U_TILED=1`，Godot 4.7 TPS Demo 显存 `1,340.5 MB → 1,287.4 MB`）。

## `20261206-5`（`b580eb1e…` · CI Run `47583556898` · `2671c0b`）

- 第 5 代 Valhall 硬件 Deferred Vertex Shading（`PANVK_KBASE_DVS=1` 默认开启）与 Tiler Heap SLC 绑定；
- 跳过无效 IR FBD、`IDVS VARY_SIZE` 脏位触发、FAU Push-UBO 屏障窄标脏、Compute FAU 复用、设备 mempool Slab 扩容（`exec 256 KiB`、`rw/rw_nc 128 KiB`）；
- Godot 4.7 TPS Demo（1080p，`balanced` 档）提升至 `27.81 FPS / CPU 3.40 ms`。

## `20261206-4`（`4faa0cb2…` · CI Run `47579658664` · `55e0044` + `8a7d71e` + `94df08a`）

- 修复 KRAID HSR 元数据、FAU 偏移符号溢出、非一致 BO WFE 退化与 `powerd` 并发/鉴权加固（`55e0044`）；
- 清理 X11 `IMMEDIATE` 无条件丢帧（`8a7d71e`，后在 `676e204` 按代理作用域重构）；
- kbase CSF 多 CmdBuf 提交批处理与提交尾清收敛（`94df08a`，`PANVK_KBASE_SUBMIT_BATCH=1`，定向 CTS 214/214 PASS）。

## `20261206-3`（`11bc88b3…` · CI Run `47575853788` · `4517e46`）

- 引入独立单点功耗仲裁器 `panvk-kbase-powerd`（`@panvk-kbase-powerd` + 管道守护 `panvk-powerd-g`），取代多进程直写 sysfs + 双 `flock`，彻底解决客户端或仲裁器遭遇 `SIGKILL` 后锁频不恢复的问题。

## `20261206-2`（`ec73ab46…` · CI Run `47564667242` · `bf5fde4` + `ca927cd` + `d06b562`）

- Mali-G925（v13+）硬件 HSR Prepass 默认开启、AFBC YTR 支持 sRGB、修复 `tile_z_budget` 差一；
- 引入 `PANVK_KBASE_MTK_PROFILE=auto|balanced|max|off`、AArch64 `WFE` 等待；
- CRC 事务消除扩容至 `MUTABLE_FORMAT` 与 `<= 8 Bpp`（HDR / 2× MSAA），修复 `fold_resolve_into_store_target()` border 拷贝。

## `20261206-1`（`a5462f88…` · CI Run `47558577675` · `3bd8ca4` + `e2ffc16` + `5b0160f`）

- Bifrost `bi_find_loop_blocks()` 改为 O(V+E) 反向 BFS，`spill_count == 0` 跳过 `compute_spill_cost()`（Godot 4.7 TPS Demo 冷编译耗时从 `>240s` 降至 `66.5s`，KRAID 约 `11s`）；
- MTK DVFS 写失败告警与抗 `urcc-service` 冲刷保活。

## `20261205-5`（`2c734df4…` · CI Run `47525409789` · `5d79d9b`）

- **Batch 3（纯 GPU 光追首版，`Device Extensions` 增至 `195`）**：启用 `VK_KHR_deferred_host_operations`、`VK_KHR_acceleration_structure`、`VK_KHR_ray_query`、`VK_KHR_ray_tracing_position_fetch`（GPU LBVH + `panvk_bvh_encode/copy.comp` + NIR ray query 32 槽短栈）；修复上游 `morton_sort.comp` `shared_kvs[512]` 越界读导致的 Mali WLS 缺页；KRAID RT CTS 730/730 PASS。

## `20261205-4`（`09e70191…` · CI Run `47507994482` · `63ac84a`）

- **Batch 2（`Device Extensions` 增至 `191`）**：原生硬件 ASTC 3D（30 种格式）、原生硬件 VRS（`VK_KHR_fragment_shading_rate`，7 档速率，Bifrost + KRAID `R58[11:8]`）、`robustImageAccess2`、`cooperativeMatrixRobustBufferAccess`、4 流 `geometryStreams` 与 `extendedDynamicState3RasterizationStream`。

## `20261205-3`（`76878b2b…` · CI Run `47487215449`）

- **Batch 1（`Device Extensions` 增至 `189`）**：`multiviewGeometryShader`、`multiviewTessellationShader`、`primitiveTopologyPatchListRestart`、`extendedDynamicState3DepthClipNegativeOneToOne`、`shaderDeviceClock`、`VK_EXT_present_timing`、`VK_EXT_hdr_metadata`。

## `20261205-2`（`a3b5426c…` · CI Run `47478430288`）

- 正式内置 **KRAID** Rust Valhall 编译器并打通 arm64 GitHub Actions CI；
- 合入 `dimensity-9300` 3 笔优化（`cntvct_el0 + 4×ISB`、X11 acquire 就绪帧优先、`va_lower_split_64bit` 块内去重）；
- Zink 落地 `zink_can_reorder()` 消除非 renderpass 多余 `reordered_cmdbuf` 全局排空（X11 `glmark2` 5 场景中位 `9,875 → 13,864`，Geekbench 6 Compute 达到 `15,783`）。

## `20261205-1`（`6f8c0f0f…`）

- 修复 `kbase_csf_wait()` 在 `IO_COHERENT` 队列内层自旋误做 `dc civac` 导致的温控掉频；
- 无 `printf` 着色器跳过 `vk_check_printf_status()`；
- 首版 Valhall CSF FAU Push-UBO（VS/FS，384B）；合入 `dimensity-9300` 基础平台适配（G720 ID、r44 UAPI `>= 1.18`、MTK DVFS）。

## `20261203-1` – `20261203-5`（`4d6dc93f…` → `3821ded1…`）

- **`20261203-5`（`ccb8bdf`）**：Valhall 压力感知消息延迟隐藏、CSF CPU 绘制热路径旋钮集（`panvk_perf_knobs.h`）、设备级 Command Buffer Slab 缓存、`nir_opt_large_constants(256B)` 提前下沉。
- **`20261203-4`**：纯 GPU Compute 双平面 BC1–BC7 解码，启用 `textureCompressionBC` 与 Zink S3TC/RGTC/BPTC（BC CTS 898/898 PASS）。
- **`20261203-3`**：回迁 Mesa 上游 2026-10-14 → 2026-12-02 共 58 笔提交（`pan_compute_max_threads_per_core`、CSE 前置向量化、`fpow` 展开、`VK_EXT_descriptor_buffer`、宽 FP16 Cooperative Matrix、硬件 YUV422、Tiler OOM FBD 保护、Zink `GL_KHR_shader_subgroup`）。
- **`20261203-2`**：修复 `num_registers_per_core` 截断、激活 MTK SLC `group 6` 与内部 ACE-Lite、消除 X11 Zink `kopper` 每帧同步 `xcb_get_geometry` 往返。
- **`20261203-1`**：修复 DRM-less Wayland/X11 EGL `kopper` 零拷贝、Wayland KCPU `sync_file` 直通、消除 `kopper` 双重限流与 `zfq0` futex 往返。

## `20261201-4` – `20261202-13`（`ec4c1374…` → `f526c982…`）

- 依次落地 `VK_EXT_transform_feedback`、`shaderClipDistance`、`fillModeNonSolid`、`shaderCullDistance`、`multiViewport`、`shaderStorageImageMultisample`、`shaderResourceMinLod`、`depthBounds`、`geometryShader` 与 `tessellationShader`，使 Zink 从 OpenGL 2.1 逐步推进至完整的桌面 OpenGL 4.6 与 OpenGL ES 3.2；同期完成 X11 `MAILBOX` 延迟 fence 等待、空子队列缓存刷洗消除与呈现线程无锁 `DMA_BUF_IOCTL_SYNC`。
