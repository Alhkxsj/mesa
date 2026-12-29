# Clean-room 优化清单：PanVK / KRAID / kbase

本文把对 GameHub 7.0.1 动态下发的 `rutabaga` Mali 驱动（以 `rutabaga-26.12.16-mali-gen1` 为主）的**静态黑盒观察**整理成可独立实现的优化待办。目标不是复制它的代码，而是把观察到的优化方向转化为本仓库可验证、可合入、MIT 许可的 clean-room 任务，方便后续由人或 AI 逐项实现。

> **给后续 AI 的硬性规则**
>
> 1. 只以本文的“目标 / 实现方向 / 验收标准”为输入。不要反汇编 GameHub 二进制后逐行翻译，不复制它的机器码、常量表、私有函数名或内部字符串。
> 2. 新代码遵守本仓库的 MIT 许可和文件头约定；不得引入来源不明的第三方代码。
> 3. 所有新优化默认关闭或仅诊断模式开启，保留 `PAN_USE_KRAID=0` 的 Bifrost 对照路径，不改变未验证设备的默认行为。
> 4. 每项单独提交，必须附同机同条件的 A/B 测量；没有测量结果不得宣称“更快”或“更完善”。
> 5. 环境变量和调优常量使用本仓库自己的命名与模型检测，不要照搬 GameHub 的私有环境变量名或按 SoC 散落的魔法数。
> 6. 二进制字符串只是线索，不代表已经验证的实现、正确性或性能收益。

## 1. 观察基线

| 项目 | 值 |
|---|---|
| 主要观察对象 | `rutabaga-26.12.16-mali-gen1`（Catalog 组件 id 567） |
| 大小 / SHA-256 | 6,207,729 B / `726205454cc91cc20416bb9886cdbaa86c0a5bf90a40f7acac3bf3802ca00a91` |
| 内嵌 Mesa / 构建信息 | `Mesa 26.3.0-devel (git-da651f4b34)`，构建路径 `/opt/panvk-mt6983-6kDZGq/release-build/...`，文件时间 2026-12-16 18:30 +0800 |
| 对照对象 | `rutabaga-26.12.8-mali-gen2`，SHA-256 `811b16081965e285adb8dab3fcc2d5d76f554629e279fe076751db295f06d9a4`，`g2-release-9c3c7cf1-exact` |
| 分析手段 | 二进制 `strings`、导出符号、环境变量名、日志格式、源文件路径、官方 Catalog 元数据 |
| 分析日期 | 2026-12-22 |
| 本仓库参考基线 | `main` `1d45bee2`，发布 `kbase-20261208`（2026-12-18） |

GameHub 的驱动是 stripped 二进制，私有源码不可得。因此本文中的所有“观察到 X”都只是**静态线索**；它可能对应实验性代码、调试开关或未启用的路径，不能等同于真实行为或性能。

## 2. 本仓库现状（避免重复实现）

- **KRAID 已实现**（`src/panfrost/compiler/kraid/compile.rs`）：NIR 翻译、`remat_constants`、`widen_alu_ops`、`legalize_src_swizzles`、`opt_copy_prop` / `opt_dst_mod_prop` / `opt_fuse` 循环、`lower_mkvec_swz`、`opt_dce`、`opt_var_tex` / `opt_var`、`opt_exec_units`、`opt_normalize_consts`、`lower_small_constants`、`opt_promote_consts`、`legalize_early`、`schedule_for_pressure`、`legalize_late`、`assign_registers`、`lower_copy`、`jump_thread` / `fall_through`、`assign_message_slots`、`insert_required_waits`、`mark_reconvergence`、`opt_flow`、`lower_blend_call`、编码。
- **KRAID 调度**：已有基于寄存器压力的自底向上 `schedule_for_pressure`，v9–v14 以 32 寄存器占用悬崖为约束，v15 以 16 寄存器为约束。
- **HSR**：已有上游的 pipeline / descriptor 级 HSR prepass 控制（`pan_fb.c`、`pan_desc.c`、`panvk_vX_cmd_draw.c`，`PAN_ARCH >= 13` 且受 `PANVK_DEBUG(NO_HSR_PREPASS)` / `HSR_PREPASS` 控制），以及本 fork 的 `tile_z_budget` 修复；目前**没有** KRAID 端的 prepass 生成和 coverage certificate。
- **kbase / 运行时**：已有 `mali_kbase` 后端、14 桶 BO 缓存、MediaTek SLC 绑定（`PANVK_KBASE_MEM_GROUP` / group 6）、`panvk-kbase-powerd` DVFS / 温控、timeline / semaphore、WSI、X11 DRI3、无 DRM Wayland、deferred clear / render pass 合并、BC1–BC7 计算解码、原生 ASTC 3D、DVS、计算光追。
- **已提取的环境变量规模**：GameHub gen1 有 258 个去重后的 `KRAID_*` / `PANVK_*` 名称；本仓库公开 Debian 驱动约 74 个，交集只有 6 个通用 Mesa 名称。**数量差异不是质量或性能证据**，只说明两边的开关面不同。

## 3. 任务总览

| ID | 优先级 | 领域 | 任务 | 风险 |
|---|---|---|---|---|
| CR-01 | P0 | KRAID 观测 | 结构化统计、shader hash、pass / pressure / schedule 计数器 | 低 |
| CR-02 | P1 | KRAID 优化 | 常量、比较/夹取融合、死 varying 裁剪、纹理句柄提升 | 低–中 |
| CR-03 | P1 | KRAID 调度 | Pre-RA 调度实验、FS/VS message 与 VS attribute 调度 | 中 |
| CR-04 | P3 | KRAID v15 | v15 编码与 flow lowering | 中–高 |
| CR-05 | P2 | KRAID 实验 | deferred fused/position、varying 复用、read_physical | 高 |
| CR-06 | P2 | KRAID HSR | HSR prepass 生成与 coverage certificate | 很高 |
| CR-07 | P3 | KRAID 内部 | checked nonspill / owned pipeline / forward CFG | 中 |
| CR-08 | P1 | kbase | 有上限的延迟 BO 释放（delay-free） | 中 |
| CR-09 | P2 | kbase 同步 | CQS / external sync 队列复用与快路径 | 高 |
| CR-10 | P2 | kbase 内存 | 内存组、TLS/scratch、缓存策略 | 中–高 |
| CR-11 | P1–P2 | 命令录制 | uniform preamble、FAU / UBO preload | 高 |
| CR-12 | P2 | 命令录制 | PASSGAP、deferred / pipeline pass 批处理 | 中–高 |
| CR-13 | P3 | 纹理 | AFBC / BC mip 缓存与打包优化 | 中 |
| CR-14 | P3 | 平台适配 | 按 GPU/SoC 的调优框架与遥测 | 中 |

优先级含义：P0 先做（没有它无法判断后续收益）；P1 优先实现和测量；P2 在 P1 有数据或明确瓶颈后做；P3 在对应硬件/需求出现时再做。

## 4. 详细任务

### CR-01 结构化统计与诊断基础设施（P0，低风险）

**观察线索**：`KRAID_FS_GATES`、`KRAID_FS_CENSUS`、`KRAID_FS_LIVE`、`KRAID_FS_PRESSURE`、`KRAID_FS_SCHEDULE`、`KRAID_CMP_FUSION`、`KRAID_CONST_PROMOTION`、`KRAID_TEXTURE_HANDLE_PROMOTION`、`KRAID_PRE_PRESSURE`、`KRAID_PRE_RA`、`KRAID_VS_ATTRIBUTE`、`KRAID_VS_SCHEDULE`、`KRAID_PCF_*` 等输出，包含 `hash=`、`eligible=`、`regs=`、`instructions=`、`messages=`、`waits=`、`peak_B=`、`peak_ever_staging_B=` 等字段。

**目标**：在 KRAID 中增加可选的、可解析的统计输出，用来比较优化前后的指令数、寄存器压力、消息位置、staging 峰值和编译耗时；这是后续所有任务的前置条件。

**实现方向**：

- 扩展 `src/panfrost/compiler/kraid/lib.rs` 的 `KRAID_DEBUG` 标志（例如新增 `census` / `schedule-stats` / `pressure`），默认不输出。
- 在 `compile.rs` 的 pass 边界记录阶段名、指令数、消息数、waits、字节数；在 `schedule.rs` / `liveness.rs` 记录 `peak_B`、`peak_ever_staging_B`、调度前后消息位置和寄存器峰值。
- 用 shader 的稳定 hash 关联统计；避免每帧打印，提供只对指定 shader 或前 N 个 shader 输出的限制。
- 文档补充到 `docs/panvk-kbase/ARCHITECTURE.zh-CN.md` 的环境变量章节。

**验收**：关闭时无额外输出且性能可忽略；`kraid_test` 覆盖统计生成与关闭路径；输出格式固定、可被脚本解析。

### CR-02 KRAID 常量、比较/夹取融合、死 varying 与纹理句柄优化（P1，低–中风险）

**观察线索**：`opt_fuse_cmp.rs`、`opt_fuse_clamp.rs`、`after comparison fusion`、`after adjacent varying prefix containment`、`after dead center varying component trim`、`after nearby scalar literal reuse`、`lower_small_constants`、`lower_f32_half_constants`、`after scalar PKA literal promotion`、`KRAID_TEXTURE_HANDLE_PROMOTION promoted= after=`、`KRAID_CONST_PROMOTION stage= reserved=`、`KRAID_PRE_PRESSURE before= after=`。

**目标**：在 KRAID 中实现若干局部、可验证的指令削减优化，优先覆盖 FS/VS 热路径。

**实现方向**：

- 审计现有 `opt_fuse.rs`：保留强语义校验，按模式增加比较结果的使用融合（比较后直接接 select/ALU 等）与 clamp 序列融合；特别注意 NaN、有符号/无符号、饱和和 swizzle 语义。
- 复用并扩展现有 `small_constants.rs`、`opt_promote_consts.rs`、`remat_constants.rs`：增加标量 PKA literal 复用、f32/half 常量提升、附近标量 literal 复用；确保 FAU / uniform 更新能正确失效。
- 增加“死 center varying component 裁剪”和“相邻 varying prefix containment”：只做可证明不影响插值结果的情况，保留边界检查与验证 pass。
- 纹理句柄提升：在安全的 uniform/描述符句柄链上减少重复 load；不要改变描述符更新和 bindless/robustness 语义。
- 新 pass 应可单独开关，并在 `compile.rs` 中放在 `opt_dce` / `legalize_early` 附近；输出 pass 前后计数。

**验收**：KRAID 单测和真机 shader 回归通过；统计显示目标 shader 指令数或寄存器压力下降；`vkmark` / `rt_scene_probe` / CTS 无回归；Bifrost 路径不受影响。

### CR-03 Pre-RA 调度、FS/VS message 与 VS attribute 调度（P1，中风险）

**观察线索**：`pre_ra_schedule.rs`、`fs_pressure.rs`、`fs_message_schedule.rs`、`vs_message_schedule.rs`、`schedule_fs_messages`、`schedule_vs_messages`、`schedule_vs_attributes`、`schedule_buffer_fau_loads`、`KRAID_PRE_RA moved= accepted= baseline= candidate= post_only=`、`KRAID_VS_ATTRIBUTE`、`KRAID_VS_SCHEDULE`、`KRAID_PCF_STAGING_TRIAL/HOLD`、`KRAID_BOUNDED_PCF_PAIRS`、`KRAID_PCF_COORD_PAIRS`、`KRAID_COORD_PRESSURE_SINK`、`KRAID_R112_AFFINITY`、`KRAID_R114_COMPONENT`、`KRAID_R115_COMPONENT`、`KRAID_R117_FMA`。

**目标**：在现有 `schedule_for_pressure` 之外，探索更有针对性的调度策略，并分别优化 FS message、VS message 和 VS attribute 的发射顺序。

**实现方向**：

- 先由 CR-01 记录当前调度的峰值寄存器、live bytes、消息位置、spill 情况。
- 增加候选 pre-RA 调度：生成候选顺序后与现有顺序比较，只有压力不增、消息更早且通过验证时才接受；保留回退路径和 `moved/accepted` 计数。
- 分别建立 FS message 调度和 VS message / attribute 调度：区分 texture load、UBO/TLS/SSBO/immediate 等消息类别；VS attribute 调度要验证 IDVS / varying 语义。
- PCF / 压力实验（`PCF_*`、`COORD_PRESSURE_SINK`、`R11x_*`）先作为独立实验分支，不在未验证时改默认调度。
- 不复制 GameHub 的阈值或启发式常量；阈值必须由本仓库的 shader 集和硬件测量确定。

**验收**：不增加 spill 或编译时间明显恶化；热点 shader 的寄存器/位置指标改善；真机 A/B 和 CTS 通过；关闭开关时结果与基线一致。

### CR-04 KRAID v15 编码与 flow lowering（P3，中–高风险）

**观察线索**：`encode_v15.rs`、`lower_v15_flow.rs`、`lower_v9_pixel_flow`、`arch=15`。

**目标**：如果后续需要支持 Mali-G1 等 v15 设备，再补齐 KRAID 在 v15 上的独立编码和 flow lowering。

**说明**：本仓库已有 `isa-v15.xml` 和 `encode_v9.rs` 中的部分版本分支，但没有独立的 v15 encoder / flow lowering 文件。当前主目标 MT6991 的 Mali-G925 是 v13，因此本项对现有设备不是优先收益。先建立 v15 ISA 测试与主机侧编码验证，再决定是否拆分 `encode_v15.rs` / `lower_v15_flow.rs`。

**验收**：v15 主机测试和可用时的真机测试；不得影响 v9–v13 编码路径。

### CR-05 Deferred / varying 复用 / read_physical 实验（P2，高风险）

**观察线索**：`deferred_fused.rs`、`deferred_position.rs`、`reuse_varying.rs`、`read_physical.rs`、`bitview.rs`。

**目标**：作为研究项，分析这些方向在 KRAID 中是否对应可证明安全的延迟计算、位置/IDVS 变体、varying 复用或物理寄存器读取优化。

**说明**：这些名称无法证明具体语义。必须先有 shader 级 profiling 和正确性证明，再决定是否实现小的独立变换；不要猜测后直接改代码。`bitview.rs` 可能只是工具模块，可忽略。

**验收**：任何合入都必须有明确的语义说明、边界测试、CTS/像素回归和可回退开关；没有收益证据就关闭任务。

### CR-06 HSR prepass 生成与 coverage certificate（P2，很高风险）

**观察线索**：`form_hsr.rs`、`KRAID_PREPASS formed= certified= kills=`、`KRAID_PREPASS cert_fail ...`（`branch`、`cc_write`、`cov_not_reg`、`cov_operand`、`discard_flow`、`dst_not_reg`、`dst_range`、`gate`、`loop_in_region`、`multi_exit`、`no_boundary`、`no_cc`、`prefix_flow`、`prefix_msg`、`prefix_op`、`prefix_skip`、`prefix_wait`、`src_class`、`src_undef`、`tail_op` 等）、`KRAID_HSR`、`hsr-coverage-certificate-schema-v1`。

**目标**：评估并在条件成熟时实现 KRAID 端的 HSR prepass 形成与覆盖证书，使驱动能更主动地生成/校验 HSR prepass。

**现状**：本仓库已有上游的 HSR prepass pipeline/descriptor 控制和 `PANVK_DEBUG(HSR_PREPASS)`，但没有 KRAID 端的 prepass 形成与证书机制。

**实现方向**：

- 先查清现有 HSR prepass 在哪些游戏/基准上启用、是否被 `no_boundary` / `discard` / `multi_exit` 等情况禁用。
- 从公开硬件文档、上游 Mesa 和本仓库的 ISA/测试出发，设计最小的 prepass 生成条件和不变量；无法证书化时安全回退现有路径。
- 覆盖中心/质心插值、discard、alpha-to-coverage、stencil、深度写入、多渲染目标、MSAA、viewport 等边界情况。

**验收**：严格的深度/模板/像素回归和 CTS；任何不确定情况必须 bail out；未完成前不作为默认行为。

### CR-07 Checked nonspill / owned pipeline / forward CFG（P3，中风险）

**观察线索**：`checked_nonspill.rs`、`checked_nonspill/normalize.rs`、`normalize/compare64.rs`、`normalize/scalar32.rs`、`owned_pipeline.rs`、`owned_pipeline/forward_cfg.rs`。

**目标**：理解这些结构是否用于“优化后不引入 spill”的验证、IR 所有权/管道化分析或 CFG 前置条件检查；若是，可在本仓库中以独立验证模式实现，作为激进调度的安全网，而不是直接的用户功能。

**验收**：只影响验证模式，开销可关闭；配套单测；不改变正常编译输出。

### CR-08 有上限的延迟 BO 释放（P1，中风险）

**观察线索**：`PANVK_KBASE_DELAY_FREE`、`PANVK_KBASE_DELAY_FREE_MAX_BYTES`、`PANVK_KBASE_DELAY_FREE_MAX_COUNT`。

**目标**：检查当前 BO 释放路径是否在 CPU 提交线程同步等待 GPU 完成；若是，增加按字节数和数量上限的延迟 retire 队列，在安全同步点后批量回收。

**现状**：本仓库已有 14 桶 BO 缓存（`src/panfrost/lib/kmod/kbase_kmod.c`、`panvk_priv_bo.c`、`PANVK_KBASE_BO_CACHE`），先确认它是否已经覆盖释放/复用延迟，避免重复实现。

**实现方向**：

- 释放时把 BO 挂到延迟队列并关联 timeline / sync 点；达到上限或内存压力时同步回收。
- 设备销毁、进程退出、OOM、fork/teardown 时强制清空；统计队列长度、字节数、命中率。
- 只在本机数据表明 CPU 提交开销或分配抖动下降后默认启用，否则保持 opt-in。

**验收**：600 秒 WSI 压力、CTS、内存增长监控、无 use-after-free；记录帧提交 CPU 时间和常驻内存。

### CR-09 CQS / external sync 队列复用与快路径（P2，高风险）

**观察线索**：`failed to allocate mali_kbase CQS pool page`、`mali_kbase CQS retired page reuse`、`KBASE_IOCTL_KCPU_QUEUE_ENQUEUE failed for external sync`、`panvk_kbase_legacy_sync.c`、`panvk_kbase_sync.c`、`PANVK_KBASE_LOG_SYNCS`、`PANVK_KBASE_LOG_EXTERNAL_SYNCS`、`PANVK_KBASE_MEM_SYNC_LEGACY_TYPE`。

**目标**：审计本仓库 `panvk_kbase_sync.c` / `panvk_kbase_semaphore.c` / `panvk_kbase_timeline.c` / `panvk_kbase_csf_sync.c` 与 kbase KCPU/CQS 路径的重叠部分，补齐 CPU wait/signal 队列页复用、external sync 快速路径和错误传递/复位处理。

**说明**：同步错误会表现为挂死或 GPU 丢失，优先级低于正确性明确的优化；先写压力测试再改实现。

**验收**：主机同步单测、真机 fence/semaphore/syncobj 压力、CTS 和 600 秒 WSI 测试；日志通过环境变量开启。

### CR-10 内存组、TLS/scratch 与缓存策略（P2，中–高风险）

**观察线索**：`PANVK_KBASE_MEMORY_GROUP_ID`、`PANVK_KBASE_NATIVE_MEMORY_GROUP_ID`、`PANVK_KBASE_MEM_SYNC_LEGACY_TYPE`、`PANVK_KBASE_BO_PAD_PAGES`、`PANVK_KBASE_LAZY_SCRATCH`、`PANVK_KBASE_GLOBAL_TLS_CACHE`、`PANVK_KBASE_TLS_CACHE_MB`、`PANVK_KBASE_TRIM_TLS`、`PANVK_KBASE_G715/G720/G925_BOUNDED_SHARED`、`..._LOCAL_COHERENT`、`..._FP16_RTZ`、`..._MULTI_ENDPOINTS`、`PANVK_KBASE_ENABLE_GPU_UNCACHED`、`PANVK_KBASE_GPU_UNCACHED_SYSTEM`、`PANVK_KBASE_G720_SHAREABLE`。

**目标**：在现有 MediaTek SLC / BO 缓存 / `PANVK_KBASE_MEM_GROUP` 基础上，验证通用内存策略和 TLS/scratch 生命周期优化。

**实现方向**：先做通用、可携带的选项（TLS 缓存大小/裁剪、lazy scratch、bounded shared、local coherent、system uncached 策略），每项独立测量分配延迟、内存占用、GPU cache 命中和带宽；per-GPU 选项等 CR-14 框架建立后再做。不要直接照搬 GameHub 的默认值。

**验收**：内存压力测试、OOM/泄漏检查、vkmark 与纹理/内存密集场景 A/B、CTS 通过。

### CR-11 Uniform preamble、FAU 与 UBO preload（P1–P2，高风险）

**观察线索**：GameHub 独有路径 `panfrost/vulkan/csf/panvk_uniform_preamble.h`，以及 `PANVK_UNIFORM_PREAMBLE_DUMP`、`PANVK_DEBUG_UNIFORM_PREAMBLE_*`（检查/预算/批量/计数等大量诊断项）、`schedule_buffer_fau_loads`、`PANVK_PASSGAP_TD0_PRELOAD`、`PANVK_DEBUG_PRELOAD_*`、`PANVK_PASSGAP_UBO_VS_ONLY`。

**目标**：如果 profiling 显示多数 draw 的固定 uniform / FAU 数据重复且 CPU 录制或 GPU 取数开销明显，设计一个统一的 uniform preamble 机制，把公共 descriptor/uniform 数据批量上传并复用，减少每 draw 的 push 和重复 load。

**现状**：本仓库已有 descriptor preload tracking、FAU push UBO 等基础，但没有名为 uniform preamble 的独立实现；先确认现有 preload 与 push constant/descriptor 更新路径的覆盖范围。

**实现方向**：

- 定义 preamble 的生命周期与失效条件（push constant、动态 offset、buffer 绑定变化、descriptor 更新、bindless 等）。
- 先在统计模式统计每个 command buffer 的重复 uniform 字节数和 draw 数，再决定批次大小与上传策略。
- 与 CR-12 的 PASSGAP 解耦，避免同时改两套状态跟踪。

**验收**：CPU 录制时间、命令流大小、GPU 提交帧时间有可重复收益；所有 descriptor 更新与鲁棒性测试通过；无收益时保持关闭。

### CR-12 PASSGAP / deferred / pipeline pass 批处理（P2，中–高风险）

**观察线索**：37 个 `PANVK_PASSGAP_*`（`FS_CENSUS`、`FS_OWNERSHIP`、`DEP_STATS`、`DEFERRED_LEDGER`、`DEFERRED_LIVE`、`VT_HEAP`、`PUBLICATION_CENSUS` 等）、`PANVK_DEFERRED`、`PANVK_PIPELINE_PASS` / `_DRAWS` / `_WINDOW`、`PANVK_FRAG_PREFIX_DRAWS`、`PANVK_FS_PREPASS_ROBUST_CLONE`、`PANVK_TRACE_EMPTY_PASS`、`PANVK_DEBUG_NO_FPK_VICTIM`、`PANVK_TILER_CHUNK_SIZE` / `MAX_CHUNKS`。

**目标**：在现有 deferred clear / render pass 合并基础上，评估进一步的 pass gap 消除、deferred draw 批处理、空 pass 跳过和 tiler chunk 调优。

**实现方向**：

- 先做统计：统计每帧 render pass、空 pass、deferred ledger、attachment 使用情况，定位真正的 CPU 或 GPU 瓶颈。
- 优先实现通用规则（空 pass 跳过、无附件附件裁剪、可安全延迟的 draw 合并），每项保持状态跟踪可验证；FPK victim、frag prefix 等先作为实验开关。
- 不重写现有 deferred 路径；按可独立开关的小改动推进。

**验收**：draw/pass 数量和 CPU/GPU 帧时间改善；renderer 测试、CTS、VVL 通过；状态依赖用例（clear/loadOp/storeOp、反馈循环、query、conditional rendering）无回归。

### CR-13 AFBC / BC mip 缓存与打包（P3，中风险）

**观察线索**：`PANVK_BC_AFBC_CACHE`、`PANVK_DEBUG_AFBC_*`、`PANVK_D9000_BC12345_COMPACT`、`PANVK_D9000_BC7_MUTABLE_RECOMPRESS`、`PANVK_D9200_BC_AFBC_*`（缓存、compact、defer snapshot、mip tail、pack、redecode）、`PANVK_G720_BC_AFBC_*`、`PANVK_G925_BC_ALL_MIPS` / `BC_MIP_CACHE` / `BC_MIP_CACHE_STATS`、`PANVK_KBASE_LAZY_BC_AUX`。

**目标**：在现有 GPU compute BC1–BC7 解码基础上，评估解码结果缓存、mip 处理、AFBC 打包/压缩和 lazy aux 的收益，主要在纹理密集且带宽受限时考虑。

**验收**：解码像素回归、内存占用与带宽测量、纹理密集基准 A/B；未验证的 SoC 不启用变体。

### CR-14 按 GPU/SoC 调优框架与遥测（P3，中风险）

**观察线索**：`PANVK_XRING_*` 17 个、`PANVK_D9000_*` 19 个、`PANVK_D9200_*` 11 个、`PANVK_G715_*` 6 个、`PANVK_G720_*` 9 个、`PANVK_G925_*` 6 个；以及 `PANVK_GPU_TRACEPOINT`、`PANVK_CS_TRACEBUF_SIZE`、`PANVK_DESC_TRACEBUF_SIZE`、`PANVK_CPU_LEDGER_DIR`、`PANVK_DEBUG_CPU_LEDGER*`、`PANVK_UTRACE_*`、`PANVK_MEMORY_BUDGET_TRACE`。

**目标**：当 CR-01～CR-13 的通用优化完成并有数据后，把确实依赖具体 GPU/SoC 的差异收敛到 `pan_model` / `panvk_perf_knobs` 的统一能力表中，并提供可开关的 CPU/GPU 遥测辅助定位瓶颈。

**规则**：没有对应真机测量不得合入设备默认值；变量命名使用本仓库规范；文档记录适用 GPU、内核 UAPI 和测量条件。

## 5. 建议执行顺序

1. **阶段 0**：CR-01（统计）＋复测基线（`PAN_USE_KRAID=0` Bifrost 与 KRAID 各一遍）。
2. **阶段 1**：CR-02 常量/融合、CR-03 调度、CR-08 延迟释放；并行做 CR-11 的数据采集 spike。
3. **阶段 2**：CR-12 PASSGAP/deferred、CR-09 同步、CR-10 内存/TLS、CR-06 HSR 可行性 spike。
4. **阶段 3**：CR-13 纹理缓存、CR-14 设备调优与遥测、CR-04 v15、CR-05/CR-07 研究项。

每完成一项：更新对应环境变量文档（`ARCHITECTURE*.md`）、在 `CHANGELOG*.md` 记录行为变化和驱动哈希链，在 `STATUS*.md` 记录测量条件、数据和验证结果。

## 6. 验证与 A/B 规范

**构建与单测**（Debian arm64 或 CI）：

```bash
./build.sh --profile full --test
meson test -C build/kraid-release --suite pan-kmod-host
./build/kraid-release/src/panfrost/compiler/kraid/kraid_test --skip hw_tests
```

**真机快速对比**：

```bash
vkmark --winsys xcb -p mailbox -s 800x600
PAN_USE_KRAID=0 vkmark --winsys xcb -p mailbox -s 800x600
```

如果环境没有可用 X11，可在允许 headless 的构建上使用 headless winsys；每次记录实际使用的 winsys 和 ICD。正式对比至少包含：

- 相同设备、驱动提交、winsys、分辨率、present mode、电源/温控模式；
- 每侧至少 5 次运行的 `vkmark`（7 场景或固定场景）中位数与帧时间 p50/p95；
- 软件渲染/编译时间（如 `KRAID_DEBUG=census` 的 shader 统计和编译耗时）；
- Bifrost / KRAID 对照、开关打开/关闭对照、内存峰值、GPU 温度；
- CTS / VVL / `rt_scene_probe` / 600 秒 WSI 压力至少一组回归结果。

**提交模板**：问题/目标、二进制线索、改动文件、开关名称、测试命令、A/B 数据表、风险与回滚方式。没有数据时写“未测量”，不要写推断性收益。

## 附录 A：GameHub gen1 中观察到、本仓库/上游没有的 KRAID 源文件

以下名称来自二进制字符串中的源文件路径（去重后 20 个；仅作为线索，不是可复制实现）：

```text
bitview.rs
checked_nonspill.rs
checked_nonspill/normalize.rs
checked_nonspill/normalize/compare64.rs
checked_nonspill/normalize/scalar32.rs
deferred_fused.rs
deferred_position.rs
encode_v15.rs
form_hsr.rs
fs_message_schedule.rs
fs_pressure.rs
lower_v15_flow.rs
opt_fuse_cmp.rs
opt_fuse_clamp.rs
owned_pipeline.rs
owned_pipeline/forward_cfg.rs
pre_ra_schedule.rs
read_physical.rs
reuse_varying.rs
vs_message_schedule.rs
```

## 附录 B：GameHub gen1 中观察到、本仓库公开源码没有的非 KRAID 路径

```text
src/panfrost/vulkan/csf/panvk_uniform_preamble.h
src/panfrost/vulkan/panvk_android.c
src/panfrost/vulkan/panvk_bc_gfx.h
src/panfrost/vulkan/panvk_cache_sync.h
src/panfrost/vulkan/panvk_kbase_legacy_sync.c
src/panfrost/vulkan/csf/panvk_vX_cmd_push_constant.c
```

## 附录 C：观察到的 KRAID pass / 日志片段

以下按字符串出现的邻近顺序整理，**不保证等于真实执行顺序**；用于对照现有 pass 管线：

```text
after translation from NIR
remat_constants
widen_alu_ops
legalize_src_swizzles
opt_copy_prop
after comparison fusion
after adjacent varying prefix containment
lower_mkvec_swz
opt_dce
after constant texture handle promotion
lower_small_constants
lower_f32_half_constants
after scalar PKA literal promotion
opt_promote_consts
KRAID_PRE_PRESSURE before= after=
after dead center varying component trim
after nearby scalar literal reuse
lower_copy_with_plain_fs_word_pairs
assign_message_slots
KRAID_BOUNDED_PCF_PAIRS pairs=
schedule_buffer_fau_loads
schedule_fs_messages
schedule_vs_messages
schedule_vs_attributes
lower_v9_pixel_flow
lower_v15_flow
remove_fallthrough_branches
after closed scalar PKA pair staging
KRAID_PRE_RA moved= accepted= baseline= candidate= post_only=
KRAID_PREPASS formed= certified= kills=
KRAID_FS_GATES nir= hash=
KRAID_FS_CENSUS hash= eligible= scheduled= ra32= regs= instructions= messages= waits= bytes=
KRAID_FS_SCHEDULE hash= block=
XRING_IMM_REUSE_NATIVE hash= prepass=
```

其他值得注意的诊断 / 计数器名称：

```text
KRAID_CMP_FUSION stage= fused=
KRAID_CONST_PROMOTION stage= reserved=
KRAID_TEXTURE_HANDLE_PROMOTION promoted= after=
KRAID_FS_LIVE value= bytes= def_block= last_block= last_ip= class= staging= at_peak=_B=
KRAID_FS_PRESSURE peak_B= block= peak_ever_staging_B=
KRAID_PCF_STAGING_HOLD block=
KRAID_PCF_STAGING_TRIAL block= accepted=
KRAID_PCF_ALLOCATION_FALLBACK registers= tls=
KRAID_PCF_COORD_PAIRS pairs=
KRAID_COORD_PRESSURE_SINK moved=
KRAID_R112_AFFINITY groups= hits=
KRAID_R114_COMPONENT lane_preference=1
KRAID_R115_COMPONENT lane_preference=1
KRAID_R117_FMA overlap=1
KRAID_VS_ATTRIBUTE before=
KRAID_VS_ATTRIBUTE_GATE no_idvs=
KRAID_VS_SCHEDULE moved=
KRAID_HSR
```

## 附录 D：GameHub gen1 环境变量清单（258 个，按前缀分组）

仅为 clean-room 对照和研究线索，**不要在本仓库直接使用这些私有名称**。

| 分组 | 数量 |
|---|---:|
| `PANVK_KBASE_*` | 43 |
| `PANVK_XRING_*` | 17 |
| `PANVK_D9000_*` | 19 |
| `PANVK_D9200_*` | 11 |
| `PANVK_G715_*` | 6 |
| `PANVK_G720_*` | 9 |
| `PANVK_G925_*` | 6 |
| `PANVK_DEBUG` / `PANVK_DEBUG_*` | 70 |
| `PANVK_PASSGAP_*` | 37 |
| `PANVK_BC_*` | 7 |
| `PANVK_CSF_*` | 3 |
| 其他（含 `KRAID_DEBUG`） | 30 |
| **合计** | **258** |

**PANVK_KBASE (43)**

```text
PANVK_KBASE_BO_PAD_PAGES
PANVK_KBASE_D9000_IMPORT_LOCAL
PANVK_KBASE_D9000_LOCAL_COHERENT
PANVK_KBASE_D9000_NATIVE_BC_ONLY
PANVK_KBASE_D9000_SERIAL_DRAW
PANVK_KBASE_DELAY_FREE
PANVK_KBASE_DELAY_FREE_MAX_BYTES
PANVK_KBASE_DELAY_FREE_MAX_COUNT
PANVK_KBASE_DISABLE_R8_SNORM_BLEND_SHADER
PANVK_KBASE_DUMP_CS
PANVK_KBASE_ENABLE_GPU_UNCACHED
PANVK_KBASE_EXPERIMENTAL_CSF1
PANVK_KBASE_G715_BOUNDED_SHARED
PANVK_KBASE_G715_FP16_RTZ
PANVK_KBASE_G715_GLOBAL_TLS_CACHE
PANVK_KBASE_G715_MULTI_ENDPOINTS
PANVK_KBASE_G720_BOUNDED_SHARED
PANVK_KBASE_G720_FP16_RTZ
PANVK_KBASE_G720_LOCAL_COHERENT
PANVK_KBASE_G720_MULTI_ENDPOINTS
PANVK_KBASE_G720_SHAREABLE
PANVK_KBASE_G925_BOUNDED_SHARED
PANVK_KBASE_G925_FP16_RTZ
PANVK_KBASE_G925_LOCAL_COHERENT
PANVK_KBASE_G925_MULTI_ENDPOINTS
PANVK_KBASE_GLOBAL_TLS_CACHE
PANVK_KBASE_GPU_UNCACHED_SYSTEM
PANVK_KBASE_INJECT_INVALID_CS_CSI
PANVK_KBASE_INJECT_ZERO_CALL_CSI
PANVK_KBASE_LAZY_BC_AUX
PANVK_KBASE_LAZY_SCRATCH
PANVK_KBASE_LOG_BO_LIFETIME
PANVK_KBASE_LOG_CSF_IFACE
PANVK_KBASE_LOG_EXTERNAL_SYNCS
PANVK_KBASE_LOG_GROUP
PANVK_KBASE_LOG_MEM_ALLOC
PANVK_KBASE_LOG_MEM_SYNC
PANVK_KBASE_LOG_SYNCS
PANVK_KBASE_MEMORY_GROUP_ID
PANVK_KBASE_MEM_SYNC_LEGACY_TYPE
PANVK_KBASE_NATIVE_MEMORY_GROUP_ID
PANVK_KBASE_TLS_CACHE_MB
PANVK_KBASE_TRIM_TLS
```

**PANVK_XRING (17)**

```text
PANVK_XRING_ATTACHMENT_CACHE_SCOPE
PANVK_XRING_BARRIER_CENSUS_FILE
PANVK_XRING_BARRIER_FOLD_STATS
PANVK_XRING_BUFFER_DISPATCH_PREFLUSH
PANVK_XRING_BUFFER_DISPATCH_STATS
PANVK_XRING_COHERENT_COLOR
PANVK_XRING_COHERENT_DISPATCH_POSTCLEAN
PANVK_XRING_COHERENT_DISPATCH_STATS
PANVK_XRING_COMPACT_CMD
PANVK_XRING_COMPUTE_BARRIER_FOLD
PANVK_XRING_COMPUTE_SYNC
PANVK_XRING_DEFERRED_TLS
PANVK_XRING_ELIDE_UNUSED_MDI_DRAW_ID
PANVK_XRING_META_DISPATCH_PREFLUSH
PANVK_XRING_META_DISPATCH_STATS
PANVK_XRING_ONE_TIME_TESS_RETIRE
PANVK_XRING_TES_LAYER_EXPORT
```

**PANVK_D9000 (19)**

```text
PANVK_D9000_BC12345_COMPACT
PANVK_D9000_BC123_EMULATION_TEST
PANVK_D9000_BC6_UFLOAT_PACKED
PANVK_D9000_BC7_MUTABLE_RECOMPRESS
PANVK_D9000_BC_MEMORY_TRACE
PANVK_D9000_BOUNDED_SHARED
PANVK_D9000_CORE_ID_TLS
PANVK_D9000_DEFERRED_TLS
PANVK_D9000_DEFERRED_TLS_CACHE
PANVK_D9000_DISABLE_DX11_DEFAULTS
PANVK_D9000_DISABLE_MSRTSS
PANVK_D9000_LAZY_SCRATCH
PANVK_D9000_MEMORY_RESERVE_MB
PANVK_D9000_ORDERED_VT_COMPLETION
PANVK_D9000_RE_CULL_SYNC
PANVK_D9000_SERIAL_COMPUTE
PANVK_D9000_TEST_ROBUST2
PANVK_D9000_VIEW_CACHE_TRACE
PANVK_D9000_WAIT_RETIREMENT
```

**PANVK_D9200 (11)**

```text
PANVK_D9200_ATTACHMENT_TRACE
PANVK_D9200_BC7_AFBC_CACHE
PANVK_D9200_BC_AFBC_CACHE
PANVK_D9200_BC_AFBC_COMPACT_MIPS
PANVK_D9200_BC_AFBC_DEFER_SNAPSHOT
PANVK_D9200_BC_AFBC_GPU_UNPACK_TEST
PANVK_D9200_BC_AFBC_INPLACE_TEST
PANVK_D9200_BC_AFBC_MIP_TAIL
PANVK_D9200_BC_AFBC_PACK_STATS
PANVK_D9200_BC_AFBC_PACK_TEST
PANVK_D9200_BC_AFBC_REDECODE
```

**PANVK_G715 (6)**

```text
PANVK_G715_CORE_ID_TLS
PANVK_G715_DEFERRED_TLS
PANVK_G715_DISABLE_MSRTSS
PANVK_G715_MEMORY_RESERVE_MB
PANVK_G715_VIEW_CACHE
PANVK_G715_VIEW_CACHE_TRACE
```

**PANVK_G720 (9)**

```text
PANVK_G720_ARRAY_SELECT
PANVK_G720_BC_AFBC_CACHE
PANVK_G720_BC_AFBC_GPU_UNPACK_TEST
PANVK_G720_BC_AFBC_INPLACE_TEST
PANVK_G720_BC_AFBC_PACK_STATS
PANVK_G720_BC_AFBC_PACK_TEST
PANVK_G720_FLUSH_INDIRECT_FAUS
PANVK_G720_LINKED_CLIP
PANVK_G720_PROCESS_MEMORY_BUDGET
```

**PANVK_G925 (6)**

```text
PANVK_G925_BC_ALL_MIPS
PANVK_G925_BC_MIP_CACHE
PANVK_G925_BC_MIP_CACHE_STATS
PANVK_G925_DISABLE_MSRTSS
PANVK_G925_LINKED_CLIP
PANVK_G925_PRUNE_ATTACHMENTLESS
```

**PANVK_DEBUG (70)**

```text
PANVK_DEBUG
PANVK_DEBUG_AFBC_CRC
PANVK_DEBUG_AFBC_HEADERS
PANVK_DEBUG_AFBC_R32
PANVK_DEBUG_BC_U_INTERLEAVED
PANVK_DEBUG_BUFFER_POINTER
PANVK_DEBUG_BUFFER_POINTER_FAU_SCHEDULE
PANVK_DEBUG_BUFFER_POINTER_GROUPED
PANVK_DEBUG_BUFFER_POINTER_LOCAL
PANVK_DEBUG_BUFFER_POINTER_WHOLE
PANVK_DEBUG_CACHE_PROVENANCE
PANVK_DEBUG_CLOCK_DIAG
PANVK_DEBUG_CPU_LEDGER
PANVK_DEBUG_CPU_LEDGER_RUSAGE
PANVK_DEBUG_CRC_DIAG
PANVK_DEBUG_EXEC_PAGE_BACKING
PANVK_DEBUG_GEOMETRY_BUFFER_256K
PANVK_DEBUG_KBASE_UNUSED_WAIT_SPACE
PANVK_DEBUG_NO_FPK_VICTIM
PANVK_DEBUG_NO_TEXEL_INTERLEAVE
PANVK_DEBUG_P9_SEGMENT
PANVK_DEBUG_PIXEL_DIAG
PANVK_DEBUG_PRELOAD_BATCH
PANVK_DEBUG_PRELOAD_DIAG
PANVK_DEBUG_PROMOTE_CONSTS
PANVK_DEBUG_SCOPED_NO_FPK_VICTIM
PANVK_DEBUG_SEGMENT_CLEAN_ONLY
PANVK_DEBUG_SHADER_CACHE_SALT
PANVK_DEBUG_SPATIAL_CUT
PANVK_DEBUG_SPATIAL_FINE
PANVK_DEBUG_SPATIAL_FOCUS
PANVK_DEBUG_SPATIAL_GROUP_RETIRE
PANVK_DEBUG_SPATIAL_GROUP_STAMPS
PANVK_DEBUG_SPATIAL_ISSUE_PROBE
PANVK_DEBUG_SPATIAL_OVERLAP
PANVK_DEBUG_SPATIAL_QUADRANTS
PANVK_DEBUG_SPATIAL_REVERSE
PANVK_DEBUG_SPATIAL_SPLIT
PANVK_DEBUG_STRUCTURED_VERTEX
PANVK_DEBUG_TEM_BIT11_OFF
PANVK_DEBUG_TEM_KEEP_BIT11
PANVK_DEBUG_TEM_SCOPE
PANVK_DEBUG_TILER_INITIAL_CHUNKS
PANVK_DEBUG_TILER_LARGE_CHUNKS
PANVK_DEBUG_TYPED_DATA_DEPENDENCE
PANVK_DEBUG_TYPED_DATA_DEPENDENCE_MASK
PANVK_DEBUG_TYPED_PRODUCER_WITNESS
PANVK_DEBUG_TYPED_PRODUCER_WITNESS_SEED
PANVK_DEBUG_TYPED_UNIFORM_ROUTE_DIAG
PANVK_DEBUG_UNIFORM_PREAMBLE
PANVK_DEBUG_UNIFORM_PREAMBLE_ADMISSION_BUDGET
PANVK_DEBUG_UNIFORM_PREAMBLE_BATCH
PANVK_DEBUG_UNIFORM_PREAMBLE_BATCH_COUNTER_WITNESS
PANVK_DEBUG_UNIFORM_PREAMBLE_CHECKED_NONSPILL
PANVK_DEBUG_UNIFORM_PREAMBLE_CHECKED_RESULT
PANVK_DEBUG_UNIFORM_PREAMBLE_COMPUTE
PANVK_DEBUG_UNIFORM_PREAMBLE_COUNT_COLOR
PANVK_DEBUG_UNIFORM_PREAMBLE_COUNT_TWO
PANVK_DEBUG_UNIFORM_PREAMBLE_EXECUTE
PANVK_DEBUG_UNIFORM_PREAMBLE_IMMEDIATE
PANVK_DEBUG_UNIFORM_PREAMBLE_INPUT_CENSUS
PANVK_DEBUG_UNIFORM_PREAMBLE_NO_COUNTER
PANVK_DEBUG_UNIFORM_PREAMBLE_NO_VT_JOIN
PANVK_DEBUG_UNIFORM_PREAMBLE_PACKED_SOURCE
PANVK_DEBUG_UNIFORM_PREAMBLE_REPEAT
PANVK_DEBUG_UNIFORM_PREAMBLE_SCALAR_DIAGNOSTIC
PANVK_DEBUG_UNIFORM_PREAMBLE_SHARED
PANVK_DEBUG_UNIFORM_PREAMBLE_SOURCE_SELECTOR
PANVK_DEBUG_VARY_DIAG
PANVK_DEBUG_VERTEX_LAYOUT_PATH
```

**PANVK_PASSGAP (37)**

```text
PANVK_PASSGAP_API_PUBLIC_LAYOUT
PANVK_PASSGAP_API_SPIRV_DIR
PANVK_PASSGAP_API_SPIRV_NATIVE_TARGET
PANVK_PASSGAP_API_SPIRV_TARGET
PANVK_PASSGAP_BUFFER_POINTER_CENSUS
PANVK_PASSGAP_BUFFER_POINTER_DUMP
PANVK_PASSGAP_BUFFER_POINTER_FAU_CENSUS
PANVK_PASSGAP_COMPUTE_DUMP
PANVK_PASSGAP_CS_CENSUS
PANVK_PASSGAP_DEFERRED_CENSUS
PANVK_PASSGAP_DEFERRED_DIAG
PANVK_PASSGAP_DEFERRED_LEDGER
PANVK_PASSGAP_DEFERRED_LEDGER_DRAWS_ONLY
PANVK_PASSGAP_DEFERRED_LIVE
PANVK_PASSGAP_DEFERRED_NOFUSED
PANVK_PASSGAP_DEFERRED_RUNTIME
PANVK_PASSGAP_DEFERRED_STRIP
PANVK_PASSGAP_DEP_STATS
PANVK_PASSGAP_FS_CENSUS
PANVK_PASSGAP_FS_OWNERSHIP
PANVK_PASSGAP_FS_OWNERSHIP_DUMP
PANVK_PASSGAP_GEOMETRY_CENSUS
PANVK_PASSGAP_NATIVE_CENSUS
PANVK_PASSGAP_PUBLICATION_CENSUS
PANVK_PASSGAP_SURFACE_CENSUS
PANVK_PASSGAP_TD0_PRELOAD
PANVK_PASSGAP_TD0_RECTS
PANVK_PASSGAP_TEXTURE_CENSUS
PANVK_PASSGAP_TRACE
PANVK_PASSGAP_UBO_VS_ONLY
PANVK_PASSGAP_VS_BIND
PANVK_PASSGAP_VS_DUMP
PANVK_PASSGAP_VS_DUMP_DIR
PANVK_PASSGAP_VT_HEAP
PANVK_PASSGAP_VT_RETIRE
PANVK_PASSGAP_VT_SCOPE
PANVK_PASSGAP_VT_TIMING
```

**PANVK_BC (7)**

```text
PANVK_BC_AFBC_CACHE
PANVK_BC_AFBC_CACHE_STATS
PANVK_BC_AFRC
PANVK_BC_AUX_LINEAR
PANVK_BC_GFX
PANVK_BC_MEMORY_TRACE
PANVK_BC_STATS
```

**PANVK_CSF (3)**

```text
PANVK_CSF_CORE_ID_TLS
PANVK_CSF_GLOBAL_TLS_CACHE
PANVK_CSF_TLS_CACHE_MB
```

**OTHER (30)**

```text
KRAID_DEBUG
PANVK_BIG_BO_POOL_MAX_BYTES
PANVK_CPU_LEDGER_DIR
PANVK_CS_TRACEBUF_SIZE
PANVK_DEFERRED
PANVK_DESC_TRACEBUF_SIZE
PANVK_FORCE_BC_EMULATION
PANVK_FORCE_NATIVE_BC
PANVK_FRAG_PREFIX_DRAWS
PANVK_FS_CACHE_PROOF
PANVK_FS_PREPASS_ROBUST_CLONE
PANVK_GPU_TRACEPOINT
PANVK_MALI_KBASE_DEV
PANVK_MEMORY_BUDGET_TRACE
PANVK_MEMORY_RESERVE_MB
PANVK_NATIVE_STORAGE_DIAG
PANVK_PIPELINE_PASS
PANVK_PIPELINE_PASS_DRAWS
PANVK_PIPELINE_PASS_WINDOW
PANVK_TEST_DISABLE_GPL
PANVK_TEST_TESSELLATION
PANVK_TILER_CHUNK_SIZE
PANVK_TILER_MAX_CHUNKS
PANVK_TRACE_EMPTY_PASS
PANVK_UNIFORM_PREAMBLE_DUMP
PANVK_UTRACE_CLONE_MEM_SIZE
PANVK_UTRACE_WORK_ONLY
PANVK_V12_ENABLE_EDS3
PANVK_V12_ENABLE_GPL
PANVK_V12_TILER_INITIAL_CHUNKS
```

