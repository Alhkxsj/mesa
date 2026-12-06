[English](README.md) | [简体中文](README.zh-CN.md) | [分支拓扑](BRANCHES.md) | [架构与参数](ARCHITECTURE.md) | [开发与CI](DEVELOPMENT.md) | [状态与数据](STATUS.md) | [路线图](ROADMAP.md) | [许可证](LICENSING.md)

# PanVK kbase 当前状态、验收数据与能力矩阵（2026-12-06）

## 1. 当前交付身份

| 项目 | 当前值 |
|---|---|
| 系统安装包 | `mesa-panvk-kbase 26.3.0~devel+kbase20261206-9`（`arm64`，`Maintainer: Alhkxsj`，`Status: hold ok installed`，内置 **KRAID** + **纯 GPU 光追** + v13 HSR Prepass + 5th-Gen 硬件 DVS + 真激活 MTK SLC Tiler Heap + CSF 分队列缓存刷写精细化与纯图形 Timeline 融合 + Compute FAU Push-UBO 与 v12+ 64B 突发 + kbase 分桶 LIFO/LRU 用户态 BO 缓存 + Valhall NIR 优化 + FS 懒编译变体 + TBDR `DONT_CARE/NONE` 减负 + ASTC/ETC2 `U_INTERLEAVED` + 52 档连续能量模型 / IPA PID 温控 `panvk-kbase-powerd`） |
| APT 防覆盖锁定 | `apt-mark hold mesa-panvk-kbase` + `/etc/apt/preferences.d/99-pin-panvk-kbase`（本包 `1001`，上游 `mesa-vulkan-drivers` `-1`） |
| 当前 Pin（`-O3` 性能版 + KRAID） | `9c48b019128870f1a235c24acc2a673b6b80c19984f17695baed45845ceab9f3`（38,890,144 bytes） |
| 同期调试版（`-O0` + KRAID） | `33b37d9269f8a7ccb4fd77e7b483aa9b7207c64cc17f4b78c1ccb13b56e01434`（182,233,352 bytes） |
| 同期仲裁器（`panvk-kbase-powerd`） | `0a36c3bed00a0f4f5b2e2aac17bf23f02167070c85144d76320bf6193e94279f`（89,368 bytes，仅依赖 `libc.so.6`） |
| 同期 GLVND Zink/EGL/GLX（`-O3`） | `libEGL_mesa.so.0.0.0`（`57e5182c…`）、`libGLX_mesa.so.0.0.0`（`3427bc13…`）、`libgallium-26.3.0-devel.so`（`e60d2430…`，含板块 A UMA 零停顿 BO Shadowing + 非一致按区刷盘 + 屏障门控，及板块 B EDS3/`full_ds3`/`optimal_keys`/GPL 解锁 + FBO 双屏障合并）、`dri/libdril_dri.so`（`44efc5a9…`） |
| 首代冻结件（永不覆盖） | `f111a22abf1886749ddfa12c807df958e72dbf41553c2711d105ab41499a0895`（`$WORKSPACE/mesa-port-backups/release/frozen/`） |
| 替换链 | `f111a22a…` → `43fc363c…` → `53fb2930…` → `cb34e2ea…` → `4f983d2f…` → `adf672c6…` → `8c092512…` → `142f870f…` → `ec4c1374…` → `a57e466d…` → `b18bf026…` → `33086689…` → `d4b74ed5…` → `1a419da1…` → `9743cf13…` → `03504011…` → `85599ddf…` → `01860bed…` → `cbc0a43f…` → `5edcfb54…` → `c495ab3b…` → `f526c982…` → `4d6dc93f…` → `34583484…` → `cea4de42…` → `f7cbe2c2…` → `3821ded1…` → `6f8c0f0f…` → `a3b5426c…` → `76878b2b…` → `09e70191…` → `2c734df4…` → `a5462f88…` → `ec73ab46…` → `11bc88b3…` → `4faa0cb2…` → `b580eb1e…` → `b9f11a64…` → `d84341ad…` → `8b37cd7a…` → **`9c48b019…`（现行）** |
| 系统运行库 / ICD | `/usr/lib/aarch64-linux-gnu/libvulkan_panfrost_kbase.so` · `/usr/lib/aarch64-linux-gnu/panvk-kbase-powerd` · `/usr/share/vulkan/icd.d/panfrost_kbase_icd.aarch64.json` |

### 当前安装包（`20261206-9` + Zink `e60d2430…`）

本版相对上一版（`8b37cd7a…` / `20261206-8`）的核心增量（云端 arm64 KRAID CI Run **`47659336879`**，`555653f` + `1a368f6` + `a0b2f6d`）：

1. **CSF 屏障按子队列精细化 + `DRAW_INDIRECT` 自等待消除 + 纯图形 Timeline 融合（`555653f`）**：
   - 将全局 `collect_cache_flush_info()` 替换为按子队列精确归属的 `collect_subqueue_cache_flushes()`（`HOST_WRITE` 仅刷目标子队列、`HOST_READ/WRITE` 仅清生产子队列、RO L1 `OTHERS=INVALIDATE` 按目标子队列实际 `dst.stages` 过滤，纯图形 RTT 采样屏障从 3 队列全刷/唤醒空闲 `COMPUTE` 降为仅 `FRAGMENT` 单次刷写）；
   - 修复 `add_execution_dependency()` 仅对 `waited_srcs` 自等待，恢复 `DRAW_INDIRECT_BIT` 免自等待；将 FAU Push-UBO 标脏门控收窄至 `VK_ACCESS_2_UNIFORM_READ_BIT`（并在 `cmd_wait_event()` 同步生效）；
   - 将纯图形批（`last_compute_stream_count == 0`）的 Timeline Semaphore 信号直接融合进尾批空 `COMPUTE` 槽位（`skip_pre_flush = true, post_clean = false`），消除每帧多余的第二轮 `kbase_compute_execute()` doorbell；
   - 调试版同步/事件/Timeline/UBO CTS **983/983 PASS**，多 Pass `glmark2` 交错 B-A-B 总分 **+5.9% ~ +6.2%**。
2. **Compute FAU Push-UBO + 多区间/高偏移 UBO 排序 + v12+ 64B 突发 + Compute 按 Set 脏追踪（`1a368f6`）**：
   - 对用户态 `MESA_SHADER_COMPUTE` 开放 `lower_fau_push_ubos()`（严格排除 XFB/TCS/TES/GS/POLY_POS 模拟计算着色器），全阶段将 UBO 偏移上限由 `384 B` 放宽至 `16 KiB`、自动切分多区间、按 `load_count` 优先入选并去重；
   - 抽离共享 `cmd_emit_fau_push_ubos()`，在 Mali v12+（50 个 scratch 寄存器）采用 `r16..r31` 64B cacheline 突发搬运使 CSF 访存与 LS 等待减半；补齐 `csf_compute_desc_dirty_sets` 与 `dirty_cs_push_ubo` 屏障精确失效；
   - 调试版 Compute/UBO/Robustness/Sync2/BindingModel CTS **1,235/1,235 PASS**；真机稳态 Compute UBO A/B（关闭 disk cache）8×`vec4` **+26.5%**（`3.044 → 2.407 ms`）、16×`vec4` **+74.2%**（`5.896 → 3.384 ms`）。
3. **kbase 用户态分桶 LIFO/LRU BO 缓存 + 非一致内存池脏区间刷写裁剪（`a0b2f6d`）**：
   - 在 `kbase_kmod.c` 实现 12 档 2 的幂分桶（4 KiB–8 MiB）、精确 `(vm, size, req_flags)` 匹配、桶内 LIFO（保热 TLB/SLC）+ 全局 LRU（64 MiB 上限 / 2 秒 TTL，全部 `munmap`/`MEM_FREE` 在锁外执行）、OOM 自动清空重试、`vm_destroy`/`dev_destroy` 零泄漏清理的 BO 缓存（`PANVK_KBASE_BO_CACHE=0` / `PANVK_KBASE_BO_CACHE_MB` 可控），并在 `panvk_mempool.c` 裁剪 `transient_bo` 刷盘长度至 `transient_offset`；
   - 新增 `test_bo_cache()` 宿主单测（87/87 PASS），调试版 `memory.allocation/mapping/requirements` CTS **205/205 PASS**；真机 Vulkan `Alloc+Map+逐页写+Free` 延迟实测 `WC 64K` **130×–230×**（`64–130 µs → 0.49–0.56 µs`）、`WC 256K` **19.6×**、`WC 1M` **17.5×**、`WC 4M` **9×–16×**、`WB 256K` **4×–6×**；`glmark2` `buffer:map` **+13.8%**（`1,757 → 2,000 FPS`）、`buffer:subdata` **+11.9%**（`1,516 → 1,697 FPS`）。
4. **装机全链路验收与实测数据**：
   - `run-acceptance.sh --fast`（48s 全绿）：`FINAL_RELEASE_ACCEPTANCE_V2_PASSED` — 195 扩展 + 4 档回退、双队列时间戳 64/64 + Cached BO 0 错（`submit_us_p50 = 12.54 µs`）、`DVFS_DDR_PROBE PASS`（含双 `SIGKILL` 恢复）、1280×720 光追 KRAID **357.92 MRays/s（161.31 FPS）**（0 diff、VVL 0 错）、Fast CTS **411 / 411**、headless `vkmark` **23,324**、`DEVICE_LEAK fd_delta=0 (rss -80 KB)`、`SWAPCHAIN_LEAK fd_delta=0`、`RESIZE 0/20`、15s X11 窗采 483 帧 / 438 捕获 0 丢帧；
   - 完整 33 场景 `glmark2`（`1280x720`，`DISPLAY=:1`，Zink `e60d2430…`）：总分 **12,468**，其中多项重负载/缓冲周转场景刷新历史纪录：`build:use-vbo=true` **20,113 FPS**、`shadow` **6,365 FPS**、`refract` **1,073 FPS**、`buffer:map` **1,988 FPS**、`buffer:subdata` **1,629 FPS**、`terrain` **328 FPS**。

### 上一版（`8b37cd7a…` / `20261206-8` + Zink `e60d2430…`）

本版相对上一版（`d84341ad…` / `20261206-7`）的核心增量（云端 arm64 KRAID CI Run **`47641048197`**，`b820982` + `4c2d2e7` + `8275eb2`，吸收并改进自 `dimensity-9300` 分支；同期更新系统 Zink `e60d2430…`）：

1. **修复 MTK SLC Tiler Heap 永远未命中 Bug 并建立唯一真相来源（`b820982`）**：
   - 此前 `kbase_graphics_heap_create()` 用 `(gpu_id >> 16)`（`0xd800`）与 `PAN_PROD_ID(13, 8, 0)`（`0x0d0800`）比较导致条件永远为假、SLC group 6 从未实际启用；
   - 新增 `kbase_kmod_dev_gpu_mem_group()` 统一复用设备初始化期求出的 `dev->gpu_mem_group`（含 `pan_prod_id()` + `/sys/devices/platform/mgm` + `PANVK_KBASE_MEM_GROUP` 回退覆盖），省去建队列时的重复 `access()` 系统调用，且遇真实 `ENOMEM` 不误回退；
   - 同机 A/B 实测（12 场景 headless `vkmark`）：SLC group 6 相对 `PANVK_KBASE_MEM_GROUP=0` 总分提升 **`16,992 → 17,628`（+3.7%）**，`texture aniso=16` **+31%**，`shading` 各场景 **+7% ~ +14%**。
2. **共享 AArch64 `CNTVCT_EL0` + 自适应 ISB 自旋退避（`b820982`）**：
   - 在 `kbase_csf.h` 抽离共享的 `kbase_arch_cntvct()` / `kbase_arch_cntfrq()` / `kbase_spin_backoff()`（前 16 次 `1x ISB` 保持极低尾延迟，16..63 次 `4x ISB`，64+ 次 `8x ISB` 降低功耗与总线 snoop），统一服务 `kbase_csf_wait()` 与 `panvk_kbase_timeline.c`；首轮自旋直接复用 `start_ns` 省去多余 `monotonic_ns()` vDSO 调用，并将 `ctx_is_lost()` 节流至每 16 次迭代检查一次。
3. **FAU Push UBOs 128-bit 突发读 + 非 robust 精简 + 窄脏标 & CSF 512-word 精确批预算（`b820982`）**：
   - `emit_fau_push_ubos()` 将相邻 16B buffer 描述符加载（`desc_type` / `buf_size` / `ubo_ptr` -> `r2..r5`）合并为单条 128-bit `cs_load_to`；关闭 `robustBufferAccess` 时跳过逐 16B partial-OOB `cs_else` 分支生成（并在内层 `cs_if` 边界正确调用 `cs_flush_pending_if`）；按 `push_ubo_set_mask` 精准触发 `VS/FS_PUSH_UNIFORMS` 重写；
   - `kbase_compute_submit_immediate()` 按 512-word ring entry 精确扣减首批 GPU waits 与尾批融合 `completion_waits + timeline_signals` 字数预算，并按实际 `planned_batches` 分配 `entries`（多 cmdbuf 合并为单 batch 时直接走栈内存零 `calloc`）。
4. **Valhall NIR 编译器优化（KRAID + Bifrost 双后端共同受益，`4c2d2e7` + `8275eb2`）**：
   - 在 `bifrost_nir.c` 与 `panvk_vX_shader.c` 将 `arch >= 9` 的 `nir_opt_peephole_select` 调整为 `limit = 8, expensive_alu_ok = false`（对齐 RADV/Honeykrisp），避免展平含 SFU/长 ALU/条件 SSBO 的分支；
   - 新增 `pan_nir_opt_sink_alu_of_phi()`（`arch >= 9`），在单遍逆序遍历中将合并块里与单位元分支组合的标量整数 ALU（`ior`/`ixor`/`iadd`/`umax` 单位元 `0`，`iand`/`umin` 单位元 `~0`）下沉到非单位元分支，配套 6 项 `SinkAluOfPhiTest` 单测（含 debug `nir_validate_shader` 全绿）。
5. **装机全链路验收与实测数据**：
   - `run-acceptance.sh --fast`（46s 全绿）：`FINAL_RELEASE_ACCEPTANCE_V2_PASSED` — 195 扩展 + 4 档回退、`DVFS_DDR_PROBE PASS`（含双 `SIGKILL` 恢复）、1280×720 光追 Bifrost **`194.07 FPS / 430.62 MRays/s`**（较 `-7` +8.1%）& KRAID **`181.03 ~ 188.46 FPS / 401.68 ~ 418.17 MRays/s`**（较 `-7` +5.4% ~ +9.7%，0 像素差异、VVL 0 错）、Fast CTS **411 / 411**、headless `vkmark` **`23,699`**（历史新高）、`DEVICE_LEAK fd_delta=0`、`SWAPCHAIN_LEAK fd_delta=0`、`RESIZE 0/20`、15s X11 窗采 479 帧 / 450 捕获 0 丢帧；
   - 定向 KRAID CTS：`ubo.random.scalar_types.*` **25/25**、`robustness2.bind.*uniform_buffer.*` **748/748**、`timeline_semaphore.one_to_n.*` **12/12**（全部 0 Fail）；宿主单测 **87/87 `pan-kmod-host` + 76/76 `bifrost_tests` + `valhall_tests` PASS**。
6. **Zink-on-PanVK 板块 A：UMA 零停顿 BO Shadowing + 非一致按区刷盘 + 批量屏障门控（`libgallium` `df4cada0…`）**：
   - 融合 Panfrost 无等待 BO Shadowing 与 Freedreno 未覆写前后缀拷贝，在 `zink_resource.c` 新增 `shadow_readonly_busy_buffer()` 与 `HOST_CACHED` 门控的 `zink_try_cpu_copy_buffer()`（规避 ARM64 读 WC 非缓存内存惩罚），彻底消除无 `DISCARD` 动态 `glMapBuffer(WRITE)` 在 GPU 只读忙碌时的 CPU-GPU 同步停顿，且不拆 TBDR RenderPass；
   - 修复 `zink_transfer_flush_region()` 非一致 buffer 整块过刷为按区间 `src_offset..size` 刷盘；在 `zink_batch.c` / `zink_blit.c` / `zink_clear.c` / `zink_context.c` / `zink_query.c` 门控每 batch 末尾 `TRANSFER_WRITE→HOST_READ` 全局屏障（仅本 batch 写入过 `host_visible` 资源时发射）；
   - 真机 33 场景 `glmark2`（`1280x720`，`DISPLAY=:1`）：总分 **`10,641 → 12,314`（+15.7%）**，`buffer:map` **`625 → 1,953 FPS`（3.12×）**，`buffer:interleave=true` **`863 → 1,423 FPS`（+64.9%）**，`ideas` **`949 → 1,503~1,876 FPS`（+58% ~ +98%）**，`shading:phong` **`6,215 → 12,903 FPS`（+107.6%）**。
7. **Zink-on-PanVK 板块 B：解耦静态 Provoking Vertex 解锁完整 EDS3 / `full_ds3` / `optimal_keys` / GPL Fast-Linking + TBDR FBO 屏障合并（`libgallium` `e60d2430…`）**：
   - 此前 PanVK 因 Valhall 硬件 provoking vertex 编码于 FBD（`extendedDynamicState3ProvokingVertexMode = false`）被 `zink_screen.c` 一刀切禁用整套 `EXT_extended_dynamic_state3`、`have_full_ds3` 与 `EXT_graphics_pipeline_library`，且因无硬件 `stippledBresenhamLines` 未列入 `init_optimal_keys()` 白名单导致 32-bit `optimal_keys` 被禁；
   - 精细解耦 `extendedDynamicState3ProvokingVertexMode`：在 `!extendedDynamicState3ProvokingVertexMode` 时自动将 `pv_last`（1 bit）纳入静态管线哈希/比较（`STAGE_MASK_STATIC_PV`）与 GPL pre-rasterization library 缓存（`zink_gfx_library_key.pv_last`，预编译对齐 OpenGL 默认 `GL_LAST_VERTEX_CONVENTION`），不发射不支持的 `vkCmdSetProvokingVertexModeEXT`，合法解锁 PanVK 完整 EDS3 + `have_full_ds3` + 32-bit `optimal_keys` + GPL Fast-Linking（`ZINK_DEBUG=optimal_keys` 0 警告，VVL 0 管线/动态状态/GPL/屏障错误）；
   - 合并 `prep_fb_attachment()` 与 `zink_flush_clears()` 中每附件 `READ` + `WRITE` 双 `image_barrier` 循环为单次复合 `VkAccessFlags` 屏障，消除每 Pass 翻倍的冗余 `vkCmdPipelineBarrier2`；
   - 真机 33 场景 `glmark2`（`1280x720`，`DISPLAY=:1`）：总分进一步提升 **`12,314 → 12,694`（+3.1%，较基线 10,641 累计 +19.3%）**，`build:use-vbo=true` 首破 2 万达 **`20,002 FPS`**，`shading:phong` **`12,903 → 15,120 FPS`（+17.2%，较基线 +143%）**，`bump:normals` **`23,081 FPS`**，`desktop:blur` **`1,963 FPS`**，`terrain` **`332 FPS`**，`refract` **`1,068 FPS`**。

### 上一版（`d84341ad…` / `20261206-7` + Zink `88d41428…`）

本版相对上一版（`b9f11a64…` / `20261206-6`）的核心增量（云端 arm64 KRAID CI Run **`47631686974`**，`676e204` + `88e9010`）：

1. **合成显示 X11 `IMMEDIATE` 呈现修复（`676e204`）**：
   - 修复 `8a7d71e` 导致 Termux:X11 等合成 X11 代理下 `VK_PRESENT_MODE_IMMEDIATE_KHR` 吞吐暴跌与画面异常的问题；
   - 借鉴 AOSP `BufferQueue` async drop-mode 与 Wayland `wl_surface` 语义，仅在 `async_present_fence_wait && !explicit_sync && (no_present_idle_fence || use_raw_fd_modifier) && image_count >= 3` 时通过统一辅助函数 `x11_use_composited_immediate()` 抑制无效的 `XCB_PRESENT_OPTION_ASYNC`、限制 X server 侧在飞帧为 1 并以最新完成帧原子替换待发帧（6 图像池避免 Zink/Vulkan acquire 阻塞），同时保留原生桌面 Xorg（`explicit_sync` 或硬件 idle fence）上的真 `ASYNC_MAY_TEAR` 行为；
   - 装机实测 `DISPLAY=:1` 7 场景 `vkmark`：**`immediate` 23,155**（达无头 `23,528` 的 98.4%，画面零花屏）、**`mailbox` 23,299**。
2. **连续 52 档能量模型 + 真实 CSF 硬件忙碌度遥测 + ARM IPA PID 温控功耗仲裁器（`88e9010`）**：
   - **彻底摒弃固定 7 档预设**：直接解析 `/proc/gpufreqv2/stack_working_opp_table` 全部 52 档真实 `(freq, volt)` OPP（`338..1612 MHz`）与 `/sys/class/devfreq/mtk-dvfsrc-devfreq/available_frequencies` 全部 10 档 DDR（`754..9594 MHz`），按 Linux Energy Model $P(f) \propto f \cdot V(f)^2$ 动态求出核数优先 DCS 拐点（`572 MHz`）与 `balanced` 55% 功耗效率拐点（`1170 MHz`）；
   - **零 root 真实硬件 GPU 忙碌度遥测（v2 协议，兼容 v1）**：在 `kbase_csf.c` 新增 `kbase_csf_queue_is_busy()`，经由 `panvk_kbase_dvfs` 队列探针在活跃期以 4 ms 粒度零系统调用读取 `IO_COHERENT` CSF 硬件 `seqno_map` 累积真实 `gpu_busy_us / gpu_wall_us`（空闲自动停泊 0% CPU，单次长 compute/RT 任务期间不会误掉频），以 40 Hz 闭环比例律 $f_{\text{next}} = f_{\text{cur}} \cdot (U / U_{\text{target}})$ 驱动连续调频（无关刷新率，自动适配任意 30/60/90/120/144 Hz 稳帧）；
   - **ARM IPA 连续温控 PID**：在 `74°C` 激活、`82°C` 目标、`92°C` 临界区间以 250 ms PD 反馈平滑限频（每次 1–3 档），彻底消除原 78°C/85°C 阶跃掉崖震荡；`panvk-kbase-powerd` 仍保持仅依赖 `libc.so.6` 与管道守护进程 `panvk-powerd-g`。
3. **装机全链路验收与实测数据**：
   - `run-acceptance.sh --fast`（49s 全绿）：`FINAL_RELEASE_ACCEPTANCE_V2_PASSED` — 195 扩展 + 4 档回退、`DVFS_DDR_PROBE PASS`（含双 `SIGKILL` 恢复）、1280×720 光追 Bifrost **179.53 FPS / 398.36 MRays/s** & KRAID **171.82 FPS / 381.24 MRays/s**（0 像素差异、VVL 0 错）、Fast CTS **411 / 411**、headless `vkmark` **23,528**、`DEVICE_LEAK fd_delta=0`、`SWAPCHAIN_LEAK fd_delta=0`、`RESIZE 0/20`、15s X11 窗采 480 帧 / 450 捕获 0 丢帧；
   - 宿主单测 **87/87 `pan-kmod-host` + `bifrost_tests` + `valhall_tests` PASS**；
   - 真机连续调频实证：`vkmark fifo` 120 Hz 轻载逐档回落并稳停 `338 MHz / dcs=1 / DDR 754 MHz`（`util=21%` 零震荡）；`vkmark immediate` 100 ms 内 `572→780→1040→1378→1612 MHz` / `DDR 3094→9594 MHz` 连续爬升；`balanced` 精准停在能量模型拐点 `1170 MHz / DDR 7488 MHz`；Godot 4.7 Forward+ TPS Demo 持续负载下显存保持 **`1287.4 MB`**，温升至 `88..92°C` 时 IPA PID 平滑逐档回落 `1170→1092→1014→936→858→780→572 MHz`。

### 上一版（`b9f11a64…` / `20261206-6` + Zink `88d41428…`）

本版相对上一版（`b580eb1e…` / `20261206-5`）的核心增量（云端 arm64 KRAID CI Run **`47626110221`**，`43c60ec`）：

1. **片元着色器懒编译变体（`PANVK_FS_LAZY_VARIANTS=1`）**：延迟编译 `DEPTH_BOUNDS`（非静态启用时）与 `STATISTICS` 变体，通过序列化 descriptor-lowered NIR + 原子 `compiled_variant_mask`（`LDAR/STLR`）+ `lazy_lock` + 管线缓存序列化实现按需生成；`depth.format` 19 条管线构建耗时下降 **23.2%**（`0.56s → 0.43s`），`-O0` CTS **1,302/1,302 PASS**。
2. **TBDR `LOAD_OP_DONT_CARE/NONE + STORE_OP_NONE` DRAM 预载/写回消除**：跳过无意义 DRAM preload/border/barrier 及双方面均不写回的 interleaved Z/S 写回（`-O0` `load_store_op_none` CTS **84/84 PASS**）。
3. **ASTC / ETC2 `U_INTERLEAVED` 4×4 压缩块布局 + 64-bit GPU 直接计算拷贝（`PANVK_COMPRESSED_U_TILED=1`）**：消除 `INTERLEAVED_64K` 64 KiB/mip 显存膨胀，Godot 4.7 TPS Demo 显存占用从 **`1340.5 MB → 1287.4 MB`（-53.1 MB）**，`-O0` ASTC/ETC2 2D/3D CTS **34/34 PASS**。
4. **装机验收**：`run-acceptance.sh --fast` 全绿（411/411 CTS、VVL 0 错、`DVFS_DDR_PROBE PASS`、488 帧 X11 0 丢帧）。

### 上一版（`b580eb1e…` / `20261206-5` + Zink `88d41428…`）

本版相对上一版（`4faa0cb2…` / `20261206-4`）的核心增量（云端 arm64 KRAID CI Run **`47583556898`**，`2671c0b`）：

1. **5th-Gen Valhall 硬件 Deferred Vertex Shading（DVS，`PANVK_KBASE_DVS=1` 默认开启）+ 天玑 SLC Tiler Heap**：
   - 单 CSG 队列默认分配 `dvs_buf`（旧 UAPI `< 1.18` 遇 `ENOTSUP` 自动回退，多队列通过 `dvs_disabled` 保持设备级一致）；
   - `csf/panvk_vX_cmd_draw.c` 全部 4 处 `cs_trace_run_idvs2()` 接线 `get_idvs_shading_mode()`：在 `arch >= 12`、`vs->info.vs.idvs && secondary_enable && !vs->info.writes_global && fs && !rasterizer_discard` 时真正切换为 `MALI_IDVS_SHADING_MODE_DEFERRED`（深度/阴影 pass 与含内存写入 VS 自动回退 `EARLY`）；
   - 天玑 G720/G925（MT6989/MT6991）Tiler Heap 优先绑定 MTK SLC `memory_group = 6`（失败无缝回退 group 0），让多边形列表驻留 SLC 降低 DRAM 带宽。
2. **低风险 TBDR / Barrier / Compute / Mempool 批量优化**：
   - `cmdbuf_skips_gpu_heap_ops()` 路径跳过 3× 无效增量渲染（IR）FBD 分配与死 spill 帧着色器；
   - `IDVS VARY_SIZE` 寄存器写入改为按 `VS | TES | GS` 脏位触发；
   - `emit_barrier()` 仅在当前绑定 VS/FS 实际使用 `push_ubo_count > 0`（或 Secondary CmdBuf）时标脏 FAU Push Uniform；
   - 连续同状态 Compute Dispatch 复用 `push_uniforms` FAU 内存（GPU 回填 `num_work_groups` 的间接派发主动清缓存防串用）；
   - 扩大设备内存池 Slab（`exec` `16 KiB → 256 KiB`，`rw` / `rw_nc` `16 KiB → 128 KiB`），降低 `kbase` BO 分配 ioctl 与 TLB 压力。
3. **装机实机验收与真实游戏收益**：
   - `run-acceptance.sh --fast`（48s 全绿）：195 扩展 + 4 档回退、`DVFS_DDR_PROBE PASS`（1612 MHz / 9594 MHz + 双 `SIGKILL` 恢复）、1280×720 光追 **190.01 FPS / 421.61 MRays/s**（Bifrost vs KRAID 0 差异，VVL 0 错）、Fast CTS **411 / 411**、`vkmark` headless **23,606**（`vertex` 23,278 FPS、`shading` 17,020 FPS）、`DEVICE_LEAK fd_delta=0`、`SWAPCHAIN_LEAK fd_delta=0`、`RESIZE 0/20`、15s X11 窗采 487 帧 / 0 丢帧；
   - `-O0` 定向 CTS（`mv_gs_tes` / `tf_multistream` / `draw_indirect` / `dynrend_4x_res` / `oq_precise` / `compute.pipeline.basic` / `indirect_dispatch` / `statistics_query.compute_shader_invocations` 等 400+ 用例）**0 Fail**；宿主单测 **87/87 + `bifrost_tests` + `valhall_tests` PASS**；
   - **Godot 4.7 Forward+ TPS Demo**（1080p 内部分辨率 VoxelGI High，`balanced` 档同功耗）：**`24.52 FPS / cpu 4.50 ms`（`20261206-2`）→ `26.79 FPS / cpu 3.59 ms`（`20261206-4`）→ `27.81 FPS / cpu 3.40 ms`（`20261206-5`，较 `-2` +13.4% FPS / -24.4% CPU，较 `-4` +3.8% FPS）**。

### 上一版（`4faa0cb2…` / `20261206-4` + Zink `88d41428…`）

本版相对上一版（`11bc88b3…` / `20261206-3`）的核心增量（云端 arm64 KRAID CI Run **`47579658664`**，`94df08a`）：

1. **深度复查缺陷清零（`55e0044`）**：
   - 修复 KRAID HSR 元数据 3 处遗漏（`atest_pan`、`load_tile_res_pan`、lowering 后 `PAN_SAMPLE_LOC_CENTROID`）；修复 `pan_fb.c` `allow_hsr_prepass` 拷贝错读与 `pan_fb_fold_resolve_into_store` 传入 `sample_count=0`；补齐 `v13+` 遮挡查询 `DCD2` 脏位；修复 `FAU_PUSH_UBO` 有符号 16 位偏移溢出与 `>= 2 GiB` 边界符号问题；
   - 非一致 BO 上禁止 `WFE` 退化为 CPU 忙等且剩余超时 `< 100 µs` 不进 `WFE`；
   - 加固 `panvk-kbase-powerd`（`be54f3cb…`）：`SO_PEERCRED` 鉴权 + 单 PID 限额、排空 `SOCK_SEQPACKET` 与截断/下溢校验、消除冷唤醒双 tick 与 80 ms 节拍抖动、识别 30/40/45/60/90/120 FPS 稳帧带不再误锁 T6、接入 `soc_max` 温控封顶（78°C/85°C）、守护进程 `bind()` 防覆盖新仲裁器、ARM64 `SEQ_CST` Dekker 唤醒与 `MSG_DONTWAIT` 发送。
2. **X11 WSI 去除 `IMMEDIATE` 刷分嫌疑（`8a7d71e`）**：
   - 移除 `coalesce_immediate` 对 `VK_PRESENT_MODE_IMMEDIATE_KHR` 的静默丢帧、`ASYNC` 剥离与 6 缓冲膨胀；保留符合 Vulkan 规范的 `MAILBOX` 4 缓冲最新帧替换与 `x11_acquire_next_image` 无阻塞就绪帧优先。
3. **kbase CSF 多 CmdBuf 提交批处理与缓存保热（`94df08a`，`PANVK_KBASE_SUBMIT_BATCH=1`）**：
   - Secondary Command Buffer 结尾不再做全芯片 `L2+LSC` 清理；
   - 单次 `vkQueueSubmit` 内最多 32 个 CmdBuf 合并为每个活跃子队列单条 ring entry / 单次 doorbell，消除波次间 `CLEAN_AND_INVALIDATE` 冲刷；
   - 提交尾清与 Timeline Signal 统一收敛为单次 `CLEAN(L2, LSC, OTHER=NONE)`，保留 L2、12 核 LSC 与纹理 L1 热度并补齐 `skip_vt_clean` 顺序空洞。
4. **装机与定向验证全绿**：
   - `run-acceptance.sh --fast` 全绿：195 扩展 + 4 档回退、`DVFS_DDR_PROBE PASS`（含 1612 MHz 满频 + `SIGKILL` 客户端/仲裁器双恢复）、1280×720 光追 `185.32 FPS / 411.21 MRays/s`（Bifrost vs KRAID 0 差异、VVL 0 错）、Fast CTS **411 / 411**、`DEVICE_LEAK fd_delta=0 / rss_delta=0`、`RESIZE 0/20`、15s X11 窗采 486 帧 0 丢帧；
   - `-O0` 定向 CTS（多 CmdBuf 提交、Secondary/Nested 执行、遮挡查询、4× MSAA 动态渲染 Secondary Resolve、Binary/Fence/Timeline Sync & Sync2）**214 / 214 PASS（`Fail=0`）**；宿主单测 **87/87 + `bifrost_tests` + `valhall_tests` PASS**。

### 上一版（`11bc88b3…` / `20261206-3`）

本版相对上一版（`ec73ab46…` / `20261206-2`）的核心增量（云端 arm64 KRAID CI Run **`47575853788`**，`4517e46`）：

1. **单点功耗仲裁器 `panvk-kbase-powerd` 取代多进程直写 sysfs（`4517e46`）**：
   - 彻底移除 Vulkan 进程内直写 GED/DVFSRC sysfs 与双 `flock` 逻辑；改为按需拉起单一用户态仲裁器 `/usr/lib/aarch64-linux-gnu/panvk-kbase-powerd`（`2364aa17…`，79 KB，仅依赖 `libc.so.6`），通过抽象命名空间 `SOCK_SEQPACKET`（`@panvk-kbase-powerd`）将投票生命周期绑定至内核连接。
   - 任意客户端遭遇 `SIGKILL` / OOM / 崩溃时内核即时断连、仲裁器毫秒级撤票并精确回落至剩余活跃客户端档位或基线；仲裁器自身带管道守护子进程 `panvk-powerd-g`，即便仲裁器被 `SIGKILL` 也会立刻还原基线；缺失仲裁器时失败安全退回平台默认 DVFS。
2. **装机实机验收（`run-acceptance.sh --fast`，49s 全绿）**：
   - 195 扩展 + 4 档回退 + 双队列时间戳 `64/64` + `cache-submit-bench` `mismatches=0`；
   - 增强版 `dvfs_ddr_probe.sh` 全项 **`PASS`**：包含单进程升降频、多进程防踩低、**客户端 `SIGKILL` 即时恢复**（`OPP 0 → OPP 51 / DDR 0`）与**仲裁器 `SIGKILL` 守护兜底**；
   - 1280×720 光追 Bifrost vs KRAID **0 差异**、严格 VVL `0 errors`；Fast CTS **411 / 411**；`DEVICE_LEAK fd_delta=0`、`SWAPCHAIN_LEAK fd_delta=0`、`RESIZE 0/20`、15s X11 DRI3 窗采 491 帧 / 0 丢帧。

### 上一版（`ec73ab46…` / `20261206-2`）

本版相对上一版（`a5462f88…` / `20261206-1`）的核心增量（云端 arm64 KRAID CI Run **`47564667242`**，`d06b562`）：

1. **TBDR 硬件剔除与带宽（`bf5fde4`）**：Mali-G925（v13+）硬件 HSR Prepass 默认开启（`PANVK_DEBUG=no_hsr_prepass` 可关）；修复 `hsr_can_be_culled` 先读后写；KRAID 片元着色器补齐 `fs.hsr` 元数据；修复 `tile_z_budget` 差一（恢复 4× MSAA HSR / Z-pipelining）；AFBC YTR 接受 sRGB 色彩空间。
2. **7 档核数优先自适应 MTK DVFS + 低功耗等待（`ca927cd`）**：`PANVK_KBASE_MTK_PROFILE=auto|balanced|max|off`（默认 `auto`），解析 MT6991 OPP 表，先在低压区打开 12 核再爬高压 OPP，轻负载稳帧回落 `442–572 MHz`、空闲 250 ms 衰减到 T0，多进程地板保护；AArch64 `WFE` 等待默认开启，`ppoll` 切片 1→8 ms，`reader_lock` 指数退避。
3. **CRC 事务消除扩容 + Resolve 修复（`d06b562`）**：`MUTABLE_FORMAT` 与 v11+ ≤8 Bpp（HDR `RGBA16F` / 2× MSAA）启用 CRC，按最大 Bpp 选择 CRC RT；修复 `fold_resolve_into_store_target()` 的 `border` 拷贝错误；`VkSubpassResolvePerformanceQueryEXT::optimal` 回报 `VK_TRUE`。
4. **装机实机验收（`run-acceptance.sh --fast` 全绿）**：195 扩展 + 4 档回退；`DVFS_DDR_PROBE PASS`（探针固定 `max` 档验证满频/恢复/防踩）；1280×720 光追 `180.78 FPS / 401 MRays/s`，Bifrost vs KRAID **0 差异**，严格 VVL `0 errors`；Fast CTS **411 / 411**；`fd_delta=0`、`RESIZE 0/20`、15s X11 DRI3 504 帧 0 丢帧；`-O0` 定向 CTS（HSR/MSAA/sRGB AFBC/CRC/mutable/resolve，4,900+ 用例）`Fail=0`。
5. **Godot 4.7 TPS Demo（1080p 内部分辨率 VoxelGI High，未锁帧）**：`max` 23.67 FPS @ 平均 1335 MHz / DDR 7441 MHz；`auto` 24.38 FPS @ 1336 MHz / 7180 MHz；**`balanced` 24.52 FPS @ 1048 MHz / 5677 MHz**——降低约 22% GPU 频率与 24% DDR 频率而帧率不降，说明该负载并非受 GPU 核心频率限制。

> [!WARNING]
> 进程被 `SIGKILL` 强杀时析构不会运行，GED `custom_boost_gpu_freq` / DDR `set_freq` 会停留在高档，直到下一个 PanVK 进程启动并退出。计划后续加入随父进程死亡自动还原的看门狗。

### 上一版（`a5462f88…` / `20261206-1`）

本版相对上一版（`2c734df4…` / `20261205-5`）的核心增量（云端 arm64 KRAID CI Run **`47558577675`**，`5b0160f`）：

1. **MTK DVFS 写失败告警与 `cntvct_el0` 无锁抗冲刷保活（`3bd8ca4` + `e2ffc16`）**：
   - `panvk_kbase_dvfs.c` 写 GED `dcs_mode` / `custom_boost_gpu_freq` 或 `mtk-dvfsrc-devfreq/userspace/set_freq` 失败（非 `ENOENT`）时输出 `mesa_logw`；
   - 在提交热路径新增 AArch64 `cntvct_el0` 无锁周期检查（默认 `500 ms`，`PANVK_KBASE_MTK_BOOST_REFRESH_MS` 可调），仅在 Android `urcc-service` 冲刷 sysfs 时自动写回，退出时正常还原。
2. **Bifrost 编译器 `bi_find_loop_blocks()` O(V+E) 反向 BFS 修复（`5b0160f`）**：
   - 替换 `bifrost_compile.c` 中无提前退出的 O(N³) `find_all_dominated_predecessors()` 全图循环传播，并在 `bi_ra.c` 中当 `spill_count == 0` 时跳过 `compute_spill_cost()`；
   - 重度原生 ARM64 AAA Forward+ 游戏（Godot 4.7 TPS Demo）冷编译耗时由 **>240s（19 CPU-分钟）压至 66.5s**（`PAN_USE_KRAID=all` 仅 **~11s**）。
3. **装机实机验收（`run-acceptance.sh --fast`，47s 全绿）**：
   - `195` 项扩展 + 4 档回退（`1.4 → 1.0`）、`timestamp-queues` `64/64`（`failures=0/7`）、`cache-submit-bench` `mismatches=0`（`submit_us_p50=2.69 µs`）；
   - `DVFS_DDR_PROBE PASS`（单进程 + 双进程 `flock` 防误恢复 + 退出恢复）；
   - 1280×720 多反射 GPU 光追：**KRAID `220.24 FPS / 488.70 MRays/s`**（Bifrost `200.05 FPS`，276 万字节 **0 差异**，严格 VVL `0 errors`）；
   - Khronos Fast CTS **411 / 411 PASS（`Fail=0`）**；`DEVICE_LEAK fd_delta=0`、`SWAPCHAIN_LEAK fd_delta=0`、`RESIZE 0/20`、15s X11 DRI3 窗采 488 帧 / 0 丢帧。

### 上一版（`2c734df4…` / `20261205-5` + Zink `88d41428…`）已合入的核心增量

本版相对上一版（`09e70191…` / `20261205-4`）的核心增量（**完成 Batch 3 全部 4 项纯 GPU 光线追踪扩展，`Device Extensions` 增至 `195`**，`5d79d9b`）：

1. **100% GPU Compute BVH + 加速结构（`VK_KHR_deferred_host_operations` rev 4 + `VK_KHR_acceleration_structure` rev 13）**：
   - 接入 Mesa `vk_acceleration_structure` LBVH 计算管线与 PanVK 纯 GPU `panvk_bvh_encode.comp` / `panvk_bvh_copy.comp`（支持 `COPY` / `COMPACT` / `SERIALIZE` / `DESERIALIZE` 及 8B 对齐序列化头与实例 VA 修正），并在 CSF 侧实现 `CmdWriteAccelerationStructuresPropertiesKHR`（`COMPACTED_SIZE` / `SERIALIZATION_SIZE`）；零 CPU 构建/遍历回退；
   - 复用 `panvk_compute_sysvals` 填充槽新增 `unaligned_invocations_x` 下沉 `VK_SHADER_CREATE_UNALIGNED_DISPATCH_BIT_MESA`，原生支持任意图元数 `leaf.comp` 精确非对齐派发；
   - 修复 Mesa 上游 `src/vulkan/runtime/bvh/morton_sort.comp` 中 `merge_shared_kv_list()` 对 `shared_kvs[512]` 的越界读取（该缺陷在 Mali MMU 支撑的 WLS 边界触发 Level-3 MMU 翻译缺页）；
   - 完整打通 `VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR`（32B 槽位存 64-bit AS GPU VA），覆盖常规描述符集、Push Descriptor、Update-After-Bind、模板更新、描述符拷贝、`VK_EXT_descriptor_buffer` 及动态/非均匀数组索引。
2. **纯 GPU 着色器光线查询与位置提取（`VK_KHR_ray_query` rev 1 + `VK_KHR_ray_tracing_position_fetch` rev 1）**：
   - 新增 `panvk_nir_ray_tracing.{c,h}` 与 `panvk_nir_lower_ray_queries.c`，采用 128-bit 向量化 BVH 节点读取、水密 Woop 光线-三角形求交、Slab 光线-AABB 求交、32 槽环形短栈 + `parent` 指针下溢重启（BLAS/TLAS 双层支持），与 Bifrost 及 **KRAID** Rust 编译器 100% 兼容。
3. **实机门禁与云端 KRAID 双档全量光追 CTS 验证（Run `47525409789`）**：
   - 本地 `-O0`/`-O3` 与 CI arm64 KRAID `-O0`（6m25s）/`-O3`（9m50s）全部通过 `pan-kmod-host` **87/87** + `bifrost_tests` + `valhall_tests` + `kraid_test`；
   - 本地 `-O0` 全断言（`nir_validate` 开启）Khronos Vulkan RT/AS/描述符缓冲 CTS **678/678 Pass（0 Fail / 0 Warnings）**；`-O0` KRAID 预检 `ray_query.misc.*` **52/52 Pass**（11s）；
   - 装机态 **`PAN_USE_KRAID=all`** 全量光追 CTS **730/730 Pass（0 Fail / 0 Warnings，16s）**（`api_feat` 3/3、`misc` 52/52、`barycentric` 1/1、`procedural_geometry`/`non_uniform_args`/`multiple_ray_queries`/`watertightness`/`traversal_control`/`direction_length`/`position_fetch`/`inside_aabbs`/`ray_flags`/`advanced`/`stress` 269/269、`builtin`/`helper_invocations`/`dynamic_indexing`/`function_argument`/`instance_update`/`operations`/`empty`/`instance_triangle_culling` 228/228、全顶点格式 `format` 120/120、`descriptor_buffer`/`mutable_descriptor` 57/57），默认安装态 Bifrost 冒烟 **102/102 Pass（0 Fail）**；
   - 装机后 `run-acceptance.sh --check` OK（`frozen/` `f111a22a…` 完好）、`timestamp-queues` **64/64（`failures=0/7`）**、`cache-submit-bench 512 64` **`mismatches=0`（`submit_us_p50=2.46 µs`，`fence_us_p50=41.00 µs`）**、`present-draw-probe 200` **`0/200`**。

### 上一版（`09e70191…` / `20261205-4` + Zink `88d41428…`）已合入的核心增量

本版相对上一版（`76878b2b…` / `20261205-3`）的核心增量（**完成 Batch 2 全部 5 项 Mali-G925 硬件原生支持特性，`Device Extensions` 增至 `191`**，`63ac84a`）：

1. **原生硬件 ASTC 3D（`VK_EXT_texture_compression_astc_3d` + `textureCompressionASTC_3D`）**：
   - 在 `u_format.yaml` / `u_format.h` / `vk_format.c` / `pan_format.c` 中补齐全部 30 种 LDR/sRGB/HDR `3x3x3..6x6x6` 格式映射（`ASTC_3D_HDR` + `ASTC_3D_PLANE` 硬件原生解码）；移除 `pan_texture.c` 过时的 `block.depth == 1` 断言，修复 `pan_mod.c` `interleaved_64k` 切片深度块除与 `panvk_host_copy.c` 的 Z 步进；
   - `-O0` / `-O3` / `PAN_USE_KRAID=all` CTS：`blit_image.all_formats.color.3d.astc_*x*x*_block_ext.*` **280/280**、`sampler` **186/186**、`sampling` **57/57**、`image_view` **27/27** 全部 0 Fail。
2. **原生硬件 VRS（`VK_KHR_fragment_shading_rate`：`pipelineFragmentShadingRate` + `attachmentFragmentShadingRate`）**：
   - 修复 `v11..v14.xml` 中 `VRS Image Plane` 缺失的 `modifier="shr(5)"`，在 `pan_fb.{h,c}` 与 `csf/panvk_vX_cmd_draw.c` 中打通每层 32B 对齐 `GENERIC_PLANE` VRS 附件描述符、`FRAMEBUFFER.PARAMETERS`、`PRIMITIVE_FLAGS_2`（draw rate + combiner 0/1，遇 `sample_shading` 时强制 `1x1/KEEP/KEEP`）及 `DCD_FLAGS_0.disable_vrs_clamp_2x2`；
   - 在 Bifrost（`bifrost_compile.c`）与 **KRAID**（`kraid/nir.rs`）中同步实现从 `R58[11:8]`（`PrimitiveFlags`）读取 `nir_intrinsic_load_frag_shading_rate`，并在 `pan_nir_lower_sample_position.c`（`arch >= 11`）将 VRS 下 `gl_FragCoord` 中心偏移按 `(0.5*W, 0.5*H)` 下沉；
   - 依实机硬件探查准确暴露 Mali-G925 原生 7 档速率（`1x1`/`1x2`/`2x1`/`2x2` 支持 1×/2×/4× MSAA，`2x4`/`4x2`/`4x4` 限 1× MSAA，`maxFragmentSizeAspectRatio = 2`，VRS 附件强制 U-interleaved `R8_UINT`）；
   - `-O0` / `-O3` / `PAN_USE_KRAID=all` CTS：`attachment_rate` **48/48**、`sampleshadingenable` **90/90**、`multiview` **90/90**、`multiviewsrlayered` **30/30**、`fragdepth` **90/90**、`conservativeover` **90/90**（`basic`/`samplemask`/`renderpass2`/`secondary` 全部 0 Fail）。
3. **`robustImageAccess2` + `cooperativeMatrixRobustBufferAccess`**：
   - 基于 Valhall 硬件描述符边界与 NIR 健壮下沉启用两项健壮性特性；
   - `-O0` / `-O3` / `PAN_USE_KRAID=all` CTS：`dEQP-VK.robustness.image_robustness.*` **3,464/3,464**、`dEQP-VK.robustness.robustness2.bind.notemplate.rgba32f.*` **1,080/1,080**（全部 11 种格式 + `oob_access` 0 Fail）。
4. **`geometryStreams`（4 流 GS + XFB + 索引查询）+ `extendedDynamicState3RasterizationStream`**：
   - 在 `panvk_vX_shader.c` / `csf/panvk_vX_cmd_draw.c` / `csf/panvk_vX_cmd_query.c` 中落地 4 流独立顶点/图元索引/计数缓冲、逐分量 `gs_streams` 路由、逐流 XFB 拷贝与索引查询（`maxTransformFeedbackStreams = 4`、`transformFeedbackStreamsLinesTriangles = true`、`transformFeedbackRasterizationStreamSelect = true`），并对无 GS 时非零 `rasterizationStream` 按隐式光栅化丢弃处理；
   - `-O0` / `-O3` / `PAN_USE_KRAID=all` CTS：`extended_dynamic_state.*.rasterization_stream_*` **61/61**、`simple_optimized_gpl.*stream*` **592/592**、`transform_feedback.fuzz.*` **830/830**、`multi_stream`/`multistreams`/`streams`/`multiquery` 全部 0 Fail。
5. **实机门禁与云端 KRAID 双档验证（Run `47507994482`）**：
   - 本地 `-O0`/`-O3` 与 CI arm64 KRAID `-O0`/`-O3` 全部通过 `pan-kmod-host` **87/87** + `bifrost_tests` + `valhall_tests` + `kraid_test`；
   - 装机后 `run-acceptance.sh --check` OK（`frozen/` `f111a22a…` 完好）、`timestamp-queues` **64/64（`failures=0/7`）**、`cache-submit-bench 512 64` **`mismatches=0`**、`present-draw-probe 200` **`0/200`**，`PAN_USE_KRAID=all` Batch 2 CTS **2,077 Pass / 0 Fail**。

### 上一版（`76878b2b…` / `20261205-3` + Zink `88d41428…`）已合入的核心增量

本版相对上一版（`a3b5426c…` / `20261205-2`）的核心增量（**直探 Mali-G925 实机寄存器与 MTK kbase 1.30 内核边界，补齐 Batch 1 全部 6 项硬件原生支持特性，`Device Extensions` 增至 `189`**）：

1. **`multiviewGeometryShader` + `multiviewTessellationShader`（Vulkan 1.1 核心特性 ×2）**：
   - `panvk_vX_shader.c` / `csf/panvk_vX_cmd_draw.c` / `panvk_cmd_draw.h`：为 `PANVK_GS_VARIANT_RAST` 与 `PANVK_TES_VARIANT_HW` 在 multiview 管线中注入 `VARYING_SLOT_LAYER = view_idx`（从 `gs_params`/`tess_params` 实时读取当前视角），绘制侧经 `use_layer_for_multiview` 关闭 `PRIMITIVE_FLAGS.view_mask` 并开启硬件 `layer_index_enable`，彻底解决 Valhall v13 IDVS 按 `view_index * view_stride` 偏移寻址导致的 1..N 层空渲染问题；
   - `-O0` & `-O3` & `PAN_USE_KRAID=all` CTS：`dEQP-VK.multiview.*geometry*` **72/72**、`dEQP-VK.multiview.*tessellation*` **24/24**、`dEQP-VK.multiview.masks.*` **8/8**、`dEQP-VK.multiview.queries.*` **16/16** 全部 0 Fail。
2. **`primitiveTopologyPatchListRestart`（`VK_EXT_primitive_topology_list_restart` 完整补齐）**：
   - `tess_helper.h` / `tess_helper.cl` / `csf/panvk_vX_cmd_draw.c`：在 `panlib_tess_prep` 计算着色器中新增 GPU 端索引缓冲压实（支持 `uint8`/`uint16`/`uint32` 与直接/间接绘制，遇到 restart 值丢弃未满 patch 并重排为连续 32-bit 索引缓冲）；
   - `-O0` & `-O3` & `PAN_USE_KRAID=all` CTS：`dEQP-VK.pipeline.monolithic.input_assembly.primitive_restart.*patch_list*` **17/17** 0 Fail。
3. **`extendedDynamicState3DepthClipNegativeOneToOne`**：
   - 打通已有深度裁剪 `[-1, 1]` 硬件路径的动态状态 3 暴露；`-O0` CTS `depth_clip_control.*` **60/60** + `extended_dynamic_state.*negative_one_to_one*` **23/23**（`-O0`/`-O3`）0 Fail。
4. **`shaderDeviceClock` + `VK_EXT_present_timing`（rev 3）**：
   - `panvk_kbase_device.c` 为 kbase GPU 时钟置位 `props->timestamp_device_coherent = true`（`dEQP-VK.glsl.shader_clock.*` **12/12** 全档+KRAID 0 Fail），并在 `api14` WSI 下启用 `VK_EXT_present_timing`（`presentTiming` + `presentAtRelativeTime`）。
5. **实机门禁与云端 KRAID 双档验证（Run `47487215449`）**：
   - 本地 `-O0`/`-O3` 与 CI arm64 KRAID `-O0`/`-O3` 全部通过 `pan-kmod-host` **87/87** + `bifrost_tests` + `valhall_tests` + `kraid_test`；
   - 装机后 `run-acceptance.sh --check` OK（`frozen/` `f111a22a…` 完好）、`timestamp-queues` **64/64（`failures=0/7`）**、`cache-submit-bench 512 64` **`mismatches=0`（`submit_us_p50=3.08 µs`）**、`present-draw-probe 200` **`0/200`**。

### 上一版（`a3b5426c…` / `20261205-2` + Zink `88d41428…`）已合入的核心增量

本版相对上一版（`6f8c0f0f…` / `20261205-1`）的核心增量（**合入 `dimensity-9300` 最新 3 笔核心优化 + 集成 KRAID 新一代 Rust Valhall 编译器 + 修复 DVFS 进程退出兜底恢复 + 根治 Zink 每帧多余 `reordered_cmdbuf` 全局排空瓶颈**）：

1. **合入 `origin/dimensity-9300` 最新 3 笔提交（`d69f559` + `ee8d647` + `34e35c6`）**：
   - `kbase_csf.c`：`kbase_csf_wait()` 内层自旋改用 AArch64 `cntvct_el0` + `cntfrq_el0`（零 `clock_gettime` vDSO 开销）与 `4× ISB` 退避（替代在 Cortex-X4/A720 上为 NOP 的 `yield`）；
   - `wsi_common_x11.c`：为 kbase `async_present_fence_wait` 启用 `IMMEDIATE` 合并呈现、获取图像时优先轮询挑选已完成的帧（避免阻塞在未完成 fence），并将 X11 `IMMEDIATE`/`MAILBOX` 交换链缓冲加深至 6 张；
   - `va_lower_split_64bit.c`：块内缓存去重重复不变的 64-bit split 源（如模糊卷积 `TEX_SINGLE` 反复重载的纹理/采样器描述符对），消除冗余 `MOV`。
2. **正式内置 KRAID（`-Dpanfrost-rust=true`）与 Debian 13 arm64 云端 CI**：
   - 补齐 `subprojects/.gitignore` / `subprojects/packagefiles/` 与 `.github/workflows/build-panvk-kraid.yml`（Run `47478430288` `-O3`/`-O0` 双档均过 `pan-kmod-host` 87/87、`bifrost_tests`、`valhall_tests`、`kraid_test`）；
   - 运行时通过 `PAN_USE_KRAID=0`（默认 Bifrost）/`vs,fs`/`cs`/`all` 零风险切换；`-O0` 全断言 `PAN_USE_KRAID=all` 实测 `present-draw-probe` 0/20、`cache-submit-bench` 0 错、CTS `synchronization.basic` 24/24 + `ubo` 6/6 + `compute.pipeline.basic` 80/80 全部 0 Fail。
3. **修复 `panvk_kbase_dvfs.c` 进程退出兜底恢复**：
   - 维护进程级活跃 DVFS 状态链表并添加 `__attribute__((destructor))` 钩子，即使程序（如 `geekbench6`）未调用 `vkDestroyInstance()` 直接退出，也能自动释放 `flock` 并干净恢复 `dcs_mode=1`、`custom_boost_gpu_freq=51`、`ddr_set_freq=0`（3/3 轮实测通过）。
4. **根治 Zink 每帧多余 `reordered_cmdbuf` 全局排空瓶颈（`zink_context.h` / `zink_synchronization.cpp` / `zink_context.c`）**：
   - 剖析 X11 `glmark2` 发现即便不在 render pass 内（`!ctx->in_rp`），每帧 swapchain 布局切换屏障仍会被推入 `reordered_cmdbuf`，触发 `zink_batch.c` 尾部 `ALL_COMMANDS → ALL_COMMANDS` 全局重屏障与双 wave 提交，摧毁 Mali 跨帧流水线；
   - 新增 `zink_can_reorder(ctx)` 按需惰性重排（仅在 `in_rp || has_reordered_work || unordered_blitting` 时启用 `reordered_cmdbuf`，100% 保留 renderpass 中途上传重排能力）；Khronos Vulkan Validation Layer 在 `build`/`texture`/`phong`/`blur`/`clear`/`buffer:subdata`/`buffer:map`/`shadow`/`refract`/`desktop`/`jellyfish`/`ideas`/`terrain` 全部 **0 VUID 错误**。
5. **实机 10× / 5× 基准再破全线纪录（默认系统安装态）**：
   - **`vkmark --winsys xcb :1`（6 场景，10×）**：Bifrost 中位 **`22,497.0`** / KRAID-all 中位 **`22,643.5`**（均值 `22,634.3`，峰值 **`22,829`**，较 `20261203-5` **+24.8%**，`cube` `33,950`、`clear` `28,553`、`texture` `26,435`、`blur` `11,380` +8.2%）；
   - **`vkmark --winsys xcb :1`（全 11 场景默认命令，5×）**：Bifrost 中位 **`20,575.0`** / KRAID-all 中位 **`20,787.0`**（均值 `20,841.2`，峰值 **`21,099`**，X11 全 11 场景首破 21,000！`effect2d:edge` `22,123` +9.9%、`blur` `11,300` +8.4%）；
   - **`glmark2` X11 `:1`（Zink GL 4.6，5 场景，5×，零环境变量）**：中位数 **`9,875 → 13,864.0`（+40.4%！峰值 `13,942`）**，`clear` `15,870`（峰值 `16,012`）、`blur` `15,780`（峰值 `15,988`）、`texture` `15,776`、`build` `13,171`、`shading:phong` `8,825`；
   - **`glmark2-es2` X11 `:1`（Zink GLES 3.2，5 场景，5×，零环境变量）**：中位数首破 14,000——**`14,029.0`**（峰值 **`14,059`**，`texture` `16,356`、`blur` `15,907`、`clear` `15,776`、`build` `13,248`）；
   - **冷机 Geekbench 6 Vulkan Compute 全线刷新本机历史新高**（较此前 `15,195` 净涨 `+588` 分）：
     - Run A（`7003590`，`MTK_BOOST=1` + Bifrost）：**`15,783`**（Background Blur `8,071` / Face `5,098` / Horizon `22,660` / Edge `29,307` / Gaussian `19,882` / Feature `5,408` / Stereo `33,443` / Particle `39,179`）；
     - Run B（`7003595`，`MTK_BOOST=1` + KRAID-cs）：**`15,756`**（Background Blur `8,193` / Face `5,133` / Horizon `23,118` / Feature `5,434` 创子项新高）；
     - Run C（`7003600`，`MTK_BOOST=0` 纯驱动）：**`15,699`**（纯驱动优化净涨 `+504` 分，Background Blur `8,223` / Gaussian `20,058` / Stereo `33,921`）；
   - 核心探针 `cache-submit-bench 512 64` 0 错、`timestamp-queues 64` 64/64、`present-draw-probe 200/500` 0 错、`run-acceptance.sh --check` OK。

### 上一版（`6f8c0f0f…` / `20261205-1`）已合入的核心增量

本版相对上一版（`3821ded1…` / `20261203-5`）的核心增量（**`kbase_csf_wait` `IO_COHERENT` 热路径修复 + `printf` 零开销跳过 + Valhall CSF FAU Push-UBO + 合并并针对天玑 9400+ 升级 `dimensity-9300` 全部改动与 MTK 动态 DVFS/DCS/LPDDR5X 提频**）：

1. **修复 `kbase_csf_wait()` `IO_COHERENT` 内层自旋冗余 `dc civac` + 收紧 `publish_locked()` 屏障（`kbase_csf.c`）**：
   - 修复 250 µs 内层轮询对 `IO_COHERENT` 队列仍无条件执行 `cache_invalidate_range()`（`dc civac + dsb sy`）导致的 75%–85% 大核空转、ACE-Lite 缓存行争用与连续 5 轮后大核撞温降频 50% 问题；改为 `read_seqno_pair()` 直接 `__atomic_load_n(..., __ATOMIC_ACQUIRE)`，同时保留 `PANVK_KBASE_WAIT_WFE=1` 可选开关（默认 `0`，10× A/B 实测默认高于 `WFE=1` `+405` headless / `+1,000` xcb 且完全消除撞温崩溃）；
   - `publish_locked()` 在全环 `IO_COHERENT` 时以单条 `dmb ishst` 替代冗余 `seq_cst + gpu_wmb` 双屏障，门铃 MMIO 前使用 `dsb ishst`。
2. **无 `printf` 着色器零开销跳过 `vk_check_printf_status()`（`panvk_device.h` / `panvk_vX_device.c` / `panvk_vX_shader.c`）**：
   - 为 `dev->printf` 增加原子标记 `used`（仅当编译或缓存反序列化的着色器实际引用 `common.printf_buffer_address` 时置位），未启用时在 `panvk_common_check_status()` / `panvk_device_check_status()` 跳过检查（回退开关 `PANVK_PRINTF_FAST_SKIP=0`）。
3. **Valhall (`PAN_ARCH >= 11`) CSF FAU Push-UBO 静态提升（`panvk_shader.h` / `panvk_vX_shader.c` / `panvk_vX_cmd_push_constant.c` / `csf/panvk_vX_cmd_draw.c` / `csf/panvk_vX_cmd_buffer.c`）**：
   - 将静态常量偏移 UBO 读取（`table 1..MAX_SETS`，排除动态缓冲与 IUB，单着色器上限 44 qwords / 384B / 4 UBO，预留 8 槽给编译器常量）提升为 0 周期 FAU `nir_load_push_constant`；
   - CSF 绘制侧 `emit_fau_push_ubos()` 在 GPU 端以 32 字节（`8×32-bit` 寄存器 `8..15`）突发拷贝填充 `push_uniforms.gpu`，完整支持 `MALI_DESCRIPTOR_TYPE_BUFFER` 校验、16B 对齐局部越界回退（`robustBufferAccess`）、`VK_EXT_descriptor_buffer`、push descriptor 及二级命令缓冲继承 SRT（回退开关 `PANVK_CSF_FAU_PUSH_UBO=0`）；
   - `BIFROST_MESA_DEBUG=statsfull` 实测：`shading:gouraud` VS `LS 15.0 → 6.0`（**-60%**）、`Work regs 17 → 15`；`shading:phong` VS `LS 19.0 → 7.0`（**-63%**）、`Work regs 23 → 17`。
4. **合入 `origin/dimensity-9300`（`d9a24a3` + `a56395b`）并针对天玑 9400+ (`Mali-G925`) 升级**：
   - 同步 Mali-G720（`PAN_PROD_ID(12, 8, 0)`）+ kbase r44 UAPI `>= 1.18` + MTK SLC `group 6` + r44 WSI KCPU fence opt-in（`PANVK_KBASE_WSI_KCPU_FENCES=1`）；
   - 集成并升级 `panvk_kbase_dvfs.{c,h}`：为天玑 9300+（G720）与天玑 9400/9400+（G925）默认开启 MediaTek GED `custom_boost_gpu_freq=0` + `dcs_mode=0`（解除 6/12 核心休眠锁定全部 12 核）+ LPDDR5X `mtk-dvfsrc-devfreq` 9.6 Gbps 惰性提频（`PANVK_KBASE_MTK_BOOST=0` 可随时关闭），增加热路径无锁原子快路径、排除常见桌面壳/面板/窗口管理器，并在最后一个持有者退出时自动干净恢复 `custom_boost_gpu_freq=51`、`dcs_mode=1` 与 `ddr_set_freq=0`（`754 MHz`）。
5. **实测门禁与 10× / 5× 真机基准（`-O0` & `-O3` 双构建 + 默认安装态）**：
   - 宿主单测：`pan-kmod-host` **87/87 OK × 2** + 编译器单测 `bifrost_tests` & `valhall_tests` **2/2 OK**；
   - Khronos Vulkan CTS（`-O0` 全断言，**2,136 Pass / 0 Fail / 0 Warnings**）：
     - `dEQP-VK.ubo.single_basic_type.std140.*`：**846/846**；`binding_model.descriptor_buffer.traditional_buffer.*`：**678/678**；`draw.renderpass.indirect_draw.*`：**372/372**；`pipeline.monolithic.logic_op.*`：**176/176**；`synchronization.basic.*`：**24/24**；`synchronization2.basic.*`：**18/18**；`geometry.basic.*`：**12/12**；`api.descriptor_pool.*`：**6/6**；`tessellation.geometry_interaction.limits.*`：**3/3**；`record_many_draws_secondary_2`：**1/1**；
   - 核心探针：`cache-submit-bench 512 64` `mismatches=0`（`submit_us_p50=3.15 µs`，`fence_us_p50=90.77 µs`）、`timestamp-queues 64` **64/64 PASS**、`present-draw-probe 500` **`0/500`**、`run-acceptance.sh --check` OK；
   - **同机 10× / 5× 基准跃升（`20261203-5` → `20261205-1`）**：
     - `vkmark --winsys headless`（6 场景，**10×**）：基线中位数 `18,433`（均值 `16,213.5`，最低 `10,063` 撞温崩溃）→ 纯驱动（`MTK_BOOST=0`）中位数 **`20,665.5`（+12.1%）** / 均值 **`20,633.6`（+27.3%）**（最低 `20,314`，零撞温）→ 默认（`MTK_BOOST=1`）中位数 **`23,320.5`（+26.5%）** / 均值 **`23,417.6`（+44.4%）** / 峰值 **`23,930`**（`vertex` `24,919`、`texture` `29,122.5`、`phong` `12,577`、`blur` `10,244`、`cube` `34,827`、`clear` `28,183`）；
     - `vkmark --winsys xcb`（`:1` 6 场景，**10×**）：基线（5×）中位数 `18,139` / 均值 `17,963.2` → 默认（10×）中位数 **`20,788.5`（+14.6%）** / 均值 **`20,809.2`（+15.8%）** / 峰值 **`21,040`**（10 次极差 `< 1.7%`，`cube` `30,223.5`、`clear` `26,660`、`texture` `24,098.5`、`vertex` `22,665`、`phong` `11,307`）；
     - `vkmark --winsys xcb`（`:1` 全 11 场景默认命令，**5×**）：中位数 **`19,029.0`** / 均值 **`18,903.6`** / 峰值 **`19,397`**；
     - `glmark2` X11 `:1`（Zink GL 4.6，5 场景，**5×**）：基线中位数 `8,129` / 均值 `8,139.0` → 默认中位数 **`9,410.0`（+15.8%）** / 均值 **`9,385.8`（+15.3%）** / 峰值 **`9,546`**（`texture` `10,324`、`blur` `10,704`、`clear` `10,771`、`build` `8,779`、`shading` `6,734`）。

### 上一版（`3821ded1…` / `20261203-5`）已合入的核心增量

本版相对上一版（`f7cbe2c2…` / `20261203-4`）的核心增量（**Valhall 编译器消息延迟隐藏 + CSF 绘制 CPU 热路径减负 + 设备级 Slab 缓存 + 巨常量快速下沉**）：

1. **Valhall 编译器输入消息延迟隐藏（`bi_pressure_schedule.c`）**：
   - 在 `ctx->arch >= 9` 不增加寄存器峰值压力（`pressure + min_non_message_delta <= orig_max_pressure`）的前提下，将 `VARYING`/`ATTRIBUTE`/`TEX`/`VARTEX`/`LOAD`/`64BIT` 输入消息前移，利用独立 ALU 隐藏访存与纹理延迟。
2. **CSF 每帧绘制 CPU 热路径全面减负（`panvk_perf_knobs.h` + `panvk_vX_cmd_desc_state.c` / `csf/panvk_vX_cmd_draw.c` / `panvk_vX_cmd_draw.c` / `panvk_vX_descriptor_set.c` / `panvk_vX_blend.c`）**：
   - **分阶段描述符 dirty 追踪（`PANVK_CSF_DESC_DIRTY`）**：仅按实际发生变化的 set 位图刷新引用该 set 的着色器阶段（兼容 `VK_EXT_descriptor_buffer` 与 `TES` 硬件 VS），相同重绑零开销，并移除 `prepare_{vs,fs}_driver_set()` 互触发对方重建的冗余 `DESC_STATE` 标记；
   - **顶点缓冲变更比对（`PANVK_VB_DIRTY_CMP`）**：`CmdBindVertexBuffers2` 仅在地址/大小/数量变化时置位 `VB`；
   - **无 FS 绘制免重发（`PANVK_CSF_FS_IDLE_CLEAN`）**：连续 depth-only / null-FS 绘制不再每 draw 重建 FS 描述符、混合与 DCD 状态；
   - **描述符池 O(1) 空槽提示与按字重置（`PANVK_DESC_POOL_HINT`）**：记录最低空闲字 `free_sets_hint` 并在 `ResetDescriptorPool` 仅遍历已分配槽位；
   - **CSF Preload 屏障写集追踪（`PANVK_PRELOAD_BARRIER_TRACK`）**：记录自上次片元队列全等待以来片元作业写过的页对齐范围，未触及附件的 LOAD 通道仅失效纹理缓存而免排空片元队列；
   - **LogicOp FPK 保护与 DCD 重发修复（`PANVK_LOGICOP_FPK`）**：修复 `prepare_dcd()` 漏检 `CB_LOGIC_OP_ENABLE`/`CB_LOGIC_OP`，同时让不读目标的 `CLEAR`/`COPY`/`COPY_INVERTED`/`SET` 保留前向像素剔除与 HSR；
   - **巨型常量表提前下沉（`panvk_vX_shader.c`）**：在 `panvk_preprocess_nir()` 中先执行 `nir_lower_var_copies` + `nir_opt_large_constants(256B)` 再跑 `nir_opt_copy_prop_vars`，消除巨常量 LUT 的二次方编译停顿；
   - **设备级命令缓冲 Slab 缓存（`PANVK_CMD_SLAB_CACHE`）**：跨 `VkCommandPool` 共享 64 KiB CS/Descriptor/TLS 空闲 Slab 并按 2 s 滑动窗口回收，减少多池分配抖动与常驻内存。
3. **实测门禁与同机 A/B 性能跃升（`-O0` & `-O3` 双构建 + 默认安装态）**：
   - 宿主单测：`pan-kmod-host` **87/87 OK × 2** + 编译器单测 `bifrost_tests` & `valhall_tests` **2/2 OK**；
   - Khronos Vulkan CTS（`-O0` 全断言 + `nir_validate`，**10,681 Pass / 0 Fail / 0 Warnings**）：
     - `dEQP-VK.pipeline.monolithic.logic_op*`：**592/592**；`depth.format.d32_sfloat.*depth_bounds*`：**243/243**；`draw.renderpass.indirect_draw.*`：**372/372**；`pipeline.monolithic.vertex_input.multiple_attributes.*`：**8,721/8,721**；`binding_model.descriptor_buffer.traditional_buffer.*`：**678/678**；`geometry.basic.*`：**12/12**；`tessellation.geometry_interaction.limits.*`：**3/3**；`texture.compressed.bc7*`：**12/12**；`api.descriptor_pool.*`：**6/6**；`synchronization.basic.*`：**24/24**；`synchronization2.basic.*`：**18/18**；
   - 核心硬件探针与同机 A/B 基准对比：
     - `cache-submit-bench 512 64`：**`submit_us_p50` 由 `5.31 µs` 骤降至 `2.38 µs`（`mismatches=0`）**；
     - `timestamp-queues 64` 双档 **64/64 PASS（`failures=0/7`）**、`present-draw-probe 500` **`0/500`**、`run-acceptance.sh --check` OK；
     - 同机连续 `vkmark --winsys headless` 9 场景 A/B（`20261203-4` → **`20261203-5`**）：总分 **16,693 → 18,094（+8.4%）**，`texture` **18,889 → 22,669（+20.0%）**、`shading phong` **5,915 → 11,012**、`shading cel` **10,460 → 11,392（+8.9%）**、`effect2d blur` **9,247 → 10,358（+12.0%，首破 10,350+）**、`cube` **27,634 → 29,280（+6.0%）**。

### 上一版（`f7cbe2c2…` / `20261203-4`）已合入的核心增量

本版相对上一版（`cea4de42…` / `20261203-3`）的核心增量（**顺序清单第 3 项：PanVK BC1–BC7 GPU Compute 透明压缩纹理解码，正式解锁 `textureCompressionBC` 与桌面 OpenGL S3TC / RGTC / BPTC**）：

1. **纯 GPU Compute 双平面 BC1–BC7（S3TC / RGTC / BPTC）透明解码架构**：
   - 新增 [`src/panfrost/vulkan/panvk_bc_decode.comp`](../../src/panfrost/vulkan/panvk_bc_decode.comp)、[`panvk_bc_emu.h`](../../src/panfrost/vulkan/panvk_bc_emu.h)、[`panvk_bc_decode_spv.c`](../../src/panfrost/vulkan/panvk_bc_decode_spv.c) 与 [`panvk_vX_meta_bc_decode.c`](../../src/panfrost/vulkan/panvk_vX_meta_bc_decode.c)，在构建期通过 `glslangValidator` 编译 1D/2D/3D 三套 SPIR-V 并按 10 种格式族（`BC1` / `BC2` / `BC3` / `BC4_{UNORM,SNORM}` / `BC5_{UNORM,SNORM}` / `BC6H_{UFLOAT,SFLOAT}` / `BC7`）通过 `specialization constant` 零分支死码消除；
   - 采用双平面零拷贝整合方案：**Plane 0** 保留原始线性 BC 压缩块（`vk_meta` 拷贝与 `image_to_buffer` / `BLOCK_TEXEL_VIEW_COMPATIBLE` 块视图零修改且字节精确回环）；**Plane 1** 自动选用 Mali `ARM_16X16_BLOCK_U_INTERLEAVED` 平铺（1D 为线性），由 GPU 计算着色器按整型 storage image（`RGBA8UI` / `R16UI` / `RG16UI` / `RGBA16UI`）位精确写入解码像素（BC4/BC5 16-bit 精度、BC6H 精确 IEEE-754 FP16 位型零非规格化清零、BC1_RGB/BC6H 通过视图 `RGB1` swizzle 兼容 `BC1_RGB↔BC1_RGBA` / `UNORM↔SRGB` 可变视图）；
   - 在 `panvk_vX_cmd_meta.c`（`CmdCopyMemoryToImageKHR` / `CmdCopyImage2`，含未压缩→BC 4×4 尺寸换算与裁剪）后自动插入计算屏障并派发 GPU 解压；在 `PAN_ARCH >= 10` 硬件无原生 BC 时默认于 `api14` 启用（`PANVK_KBASE_BC_EMULATION=0` / `PANVK_EMULATE_BC=0` 开关与 `< 1.4` 回退自动关闭）。
2. **实测门禁（`-O0` & `-O3` 双构建 + 默认安装态）**：
   - `pan-kmod-host`：**87/87 OK × 2（`-O3` & `-O0`）**；
   - Khronos Vulkan CTS BC1–BC7 实机全绿（**898 Pass / 0 Fail / 0 Warnings**）：
     - `dEQP-VK.texture.compressed{,_3D}.bc1..bc7`：**192/192（`-O3`）+ 192/192（`-O0`）**（全 16 种格式、2D/3D、POT/NPOT、mip1、图形+计算）；
     - `dEQP-VK.api.info.format_properties.bc*`：**16/16（`-O0`）**；`dEQP-VK.api.format_features.*bc*`：**16/16（`-O0`）**；
     - `dEQP-VK.pipeline.monolithic.image_view.view_type.*.format.bc*`：**150/150（`-O0`）**；
     - `dEQP-VK.image.texel_view_compatible.*bc*`：**21/21（`-O0`）**；
     - `dEQP-VK.api.copy_and_blit.core.*bc*`：**203/203 + 108/108 专项（`-O0`，含 `blit_image`、1D BC、`r32g32`↔BC 互拷、`image_to_buffer`）**；
   - **Zink OpenGL 4.6 自动解锁**：暴露 `GL_EXT_texture_compression_s3tc` / `s3tc_srgb`、`GL_ARB_texture_compression_rgtc`、`GL_ARB_texture_compression_bptc`；实机 `zink_bc_probe`（BC1/BC3/BC4/BC7 上传→片段采样→像素读回）**4/4 PASS**；
   - **策略与回归**：`PANVK_KBASE_BC_EMULATION=0` 与 `PANVK_KBASE_EXPERIMENT=apiVersion1.3` 均正确回退 `textureCompressionBC = false`；`synchronization.basic` **24/24**、`synchronization2.basic` **18/18**、`timestamp-queues 64` 双档 **64/64**、`cache-submit-bench 512 64` `mismatches=0`、`present-draw-probe 500` `0/500`、`run-acceptance.sh --check` OK。

### 上一版（`cea4de42…` / `20261203-3`）已合入的核心增量

本版相对上一版（`34583484…` / `20261203-2`）的核心增量（**系统性回迁 Mesa 上游 2026-10-14 → 2026-12-02 高价值 P0 + P1 + 3A + 3B 全套提交，共计 58 笔上游补丁**）：

1. **上游 P0 Compute 性能三件套（`a9de461`：`a0d59380`、`1fe05a79`、`aa0c6515`）**：
   - 将 `pan_compute_max_thread_count` 升级为 `pan_compute_max_threads_per_core`（移除对 Valhall 核级线程数的 1024 `max_threads_per_wg` 误截断，恢复 2048 线程/核占用率）；
   - 在 `bifrost_postprocess_nir` 中于 `nir_opt_load_store_vectorize` 之前运行 `nir_opt_cse`，恢复跨标量地址计算的 UBO/SSBO 向量化合并；
   - 在 `bifrost_nir_algebraic.py` 中将小常量（5/6）及 2 的幂次（8..64）`fpow` 展开为 `fmul` 链，压低 SFU/CVT 负载（同时提升 `vkmark shading phong` 至 **10,758 FPS**）。
   - **独立实测 Geekbench 6 Vulkan Compute（`7000075`）**：总分创新高 **15,195**（较基线 `13,364` **+13.7%**），Feature Matching **4,699 → 5,313（+13.1%）**、Particle Physics **36,919 → 39,489（+7.0%）**、Background Blur **7,204**、Horizon Detection **22,836**；终态组合版（`20261203-3`，`7000140`）总分 **15,036**（Background Blur **7,398**、Face Detection **4,999** 再刷新本机新高，Gaussian Blur **20,361**、Particle Physics **39,360**）。
2. **上游 P1 Zink + PanVK 稳定性与能力修复包（`1415459`，24 笔上游提交）**：
   - **Zink**：无 `shaderFloat64` 的 Mali-G925 正式解锁 **`GL_KHR_shader_subgroup`**（`44989e5a`、`b26645ea`）；合并 flush 内存屏障（`608a6321`）、修复 suballocated BO 按整块 slab 计入 batch 压力（`23f2d102`）、修复单采样错误 resolve（`0e9e1086`）、修复 `kopper` 交换链尺寸与跨上下文过期索引（`c1997d08`、`c2179435`）；
   - **PanVK / 编译器 / AFBC / Tiler OOM**：修复 `bi_helper_invocations.c` 非 SSA bitset 越界（`763ae2af`、`4be8828e`）、AFBC 10-bit YUV 128 字节 superblock 对齐（`681b4df9`）、`maxUniformBufferRange` 从 1 MiB 提升至 **2 GiB**（`76419839`）、CSF Tiler OOM 独立 `oom_final_fbds` 保护与 `copy_fbd` 缺 flush 修复（`141f953e` 等 7 笔，并同步完成 kbase 队列 `panvk_kbase_compute_queue.inc` 分配/绑定/释放适配），以及 6 笔编译器/空描述符正确性修复（`9c988b2d`、`e3b2cefc`、`ea40598a`、`555d65ac`、`bf472102`、`13ebbc00`）。
3. **上游第 3 梯队高价值特性（`482a343`、`04f1d8c`、`0420d14`，31 笔上游提交）**：
   - **WSI/EGL 稳定与泄漏修复**（`3b4bc36e`、`cce5fbbd`、`2016921b`、`6a4e9948`、`3d2a7e8a`）；
   - **硬件打包 YUV422 采样**（`ce1d8992`、`8a971b01`，支持 `G8B8_G8R8` / `B8G8_R8G8`）；
   - **宽 FP16 Cooperative Matrix (`MMUL.v2f16`) 原生子矩阵选择器建模**（`2a5a7141` + `4bc43557..4be9918e`）；
   - **完整 `VK_EXT_descriptor_buffer` + 紧致 CombinedImageSampler / IUB 打包**（`63454ef4..e233d9a0` + kbase `api14` 白名单与单测放行，设备扩展增至 **188** 个）。
4. **实测门禁（`-O0` & `-O3` 双构建 + 默认安装态）**：
   - 全量宿主单测：**123/123 OK**（含双档 `pan-kmod-host` **87/87** + 新增 `cs_builder_tests` 与 `test-layout`）；
   - 真机基础探针：`cache-submit-bench 512 64` **`mismatches=0`（`submit_us_p50=4.38`）**、`timestamp-queues 64` **64/64 PASS（`-O3` & `-O0`，`failures=0/7`）**、`present-draw-probe 500` **`readback_fail=0/500`**、`resize_oldswapchain_probe` **20/20（0 失败）**；
   - 新特性 Khronos CTS（0 Fail / 0 Warnings）：
     - `dEQP-VK.binding_model.descriptor_buffer.traditional_buffer.{basic,single,push_descriptor,embedded_imm_samplers}.*`：**354/354 supported Pass**（含 `basic` `-O3`/`-O0` 双过）；
     - `dEQP-VK.compute.pipeline.cooperative_matrix.khr_r.subgroupscope.matrixmuladd.*.buffer.rowmajor.linear`：**4/4 supported Pass**（`float16_float32` / `float32_float32` / `sint8_sint32` / `uint8_uint32`）；
     - `dEQP-VK.ycbcr.format.g8b8g8r8_422_unorm.*`：**12/12 supported Pass**；
     - `dEQP-VK.draw.renderpass.shader_invocation.*`：**3/3 Pass**；
     - 回归：`synchronization.basic` **24/24**、`synchronization2.basic` **18/18**、`api.external.memory.dma_buf` **44/44**；
   - 安装态默认环境：`vulkaninfo` 确认 `VK_EXT_descriptor_buffer` 与 `maxUniformBufferRange = 2147483648`；`glxinfo` 确认 OpenGL 4.6 Core/Compat + GLES 3.2 + **`GL_KHR_shader_subgroup`**；`vkmark xcb mailbox` 5 场景 **Score 18,944**（`shading phong` **10,758 FPS**）；Termux:X11 `glmark2` **6,633** / `glmark2-es2` **6,905**；`run-acceptance.sh --check` OK。

### 上一版（`34583484…` / `20261203-2`）已合入的核心增量

本版相对上一版（`4d6dc93f…` / `20261203-1`）的核心增量（**Mali-G925 寄存器上限修复 + 天玑 9400 SLC/PBHA 激活 + 驱动内部 ACE-Lite + X11 Zink `kopper` 去每帧同步几何往返**）：

1. **修复 `num_registers_per_core` 被截断为 0 的 Compute 调度缺陷（`kbase_kmod.c`）**：
   - 将 `KBASE_GPUPROP_RAW_THREAD_FEATURES`（Mali-G925 实测 `0x10010000`）的掩码由 `& 0xffff`（截断为 `0`）修正为与上游 `panthor_kmod.c` 一致的 `& 0x3fffff`（`65,536` 寄存器/核），修复 `pan_compute_max_thread_count()` 恒返回 `0` 导致所有 Compute dispatch 被钉死在 `wgs_per_task = 1` 的问题（单此一项 Geekbench 6 Horizon Detection 暴涨 **+83.7%**）。
2. **激活天玑 9400（MT6991）大容量系统级缓存 SLC / PBHA（`kbase_kmod.c`）**：
   - 核实内核 `mali_mgm_mt6991_r49.ko` 将 `BASE_MEM_GROUP_ID_SET(6)`（`GPU_ONLY_PBHA`）映射至 GPU 页表 PBHA `[62:59]` 位（设备树 `propagate-bits = 0x0f`）；在检测到 `/sys/devices/platform/mgm` 的 Mali-G925 真机上自动对纯 GPU `COHERENT_LOCAL` 显存启用 `group_id = 6`（保留 `PANVK_KBASE_MEM_GROUP=0..15` 覆盖开关），将 `/sys/kernel/ged/hal/gpu_slc_policy` 实测命中率由 `Final HitRate = 28`（`Common_LSC=3`）拉升至 **`Final HitRate = 5,397`（`Common_LSC=4,624`、`Common_TEX=4,617`）**；
   - 同步在 `kbase_kmod.c` / `kbase_csf.c` / `panvk_priv_bo.c` / `panvk_kbase_timeline.c` 仅对驱动内部 CPU 共享控制流与同步 BO（CSF `ring`、`seqno`、`timeline`、`priv_bo` 命令流/描述符池）启用硬件 ACE-Lite（`BASE_MEM_COHERENT_SYSTEM` + `PAN_KMOD_BO_FLAG_IO_COHERENT`，保留 `PANVK_KBASE_IO_COHERENT=0` 开关），避免用户态大缓冲走慢速 CPU ACP 侦听口的同时将 `cache-submit-bench` 提交延迟从 `11.38 µs` 压至 **`3.62 µs`**（`mismatches=0`）。
3. **消除 X11 Zink `kopper` 每帧同步 `xcb_get_geometry` 往返（`zink_kopper.h` / `zink_kopper.c`）**：
   - 稳态 X11 交换链下复用已缓存的 `caps.currentExtent`，仅在 `VK_SUBOPTIMAL_KHR` / `VK_ERROR_OUT_OF_DATE_KHR` / `new_dt` 或 50 ms 兜底窗口内重新查询 `vkGetPhysicalDeviceSurfaceCapabilitiesKHR`，消除每帧阻塞单线程 Termux:X11 的同步几何查询，将 X11 Zink 吞吐直接翻倍并追平 Wayland 档位。
4. **实测门禁与性能跃升（安装态默认环境，无 `LD_LIBRARY_PATH` / 无 `VK_DRIVER_FILES`）**：
   - `pan-kmod-host`：**87/87 OK（`-O0` & `-O3` 双构建）**；
   - **Termux:X11 Zink `glmark2`（GLX 4.6, `mailbox`）**：Score **3,772 → 8,025（+112.8%，`clear` 9,648 / `build` 8,105 / `shading phong` 6,326 FPS，较最初 778 提升 10.3×）**；
   - **Termux:X11 Zink `glmark2-es2`（EGL 3.2, `mailbox`）**：Score **3,692 → 7,613（+106.2%，`clear` 8,549 / `build` 7,924 / `shading phong` 6,369 FPS，较最初 575 提升 13.2×）**；
   - **Geekbench 6 Vulkan Compute**：由 `13,364`（`6999944`）→ `13,812`（`6999983`，仅修寄存器）→ **`15,043`（`7000002`，+ MTK SLC `group 6`，Edge Detection 达 29,032 = 闭源 82.3%、Horizon Detection 22,765 = 较基线 +97.5%）** / 终态组合默认环境 **`14,751`（`7000032`，Background Blur 7,033 / Feature Matching 4,699 / Stereo Matching 33,993 / Particle Physics 36,919 创本机新高）**；
   - **回归与一致性**：`cache-submit-bench 512 64` **`mismatches=0`（`-O3` `submit_us_p50=3.62`）**、`timestamp-queues 64` **64/64 PASS（`-O3` & `-O0`，`failures=0/7`）**、`present-draw-probe 500` **`readback_fail=0/500`**、`resize_oldswapchain_probe` **20/20（0 失败）**、CTS `synchronization.basic` **24/24**、`synchronization2.basic` **18/18**、`api.external.memory.dma_buf` **44/44**（0 Fail）、`vkmark xcb mailbox` `vertex` **20,427** / `shading phong` **10,110 FPS**、`glxinfo -B` **OpenGL 4.6 Core/Compat + GLES 3.2**、`run-acceptance.sh --check` OK。

### 上一版（`4d6dc93f…` / `20261203-1`）已合入的核心增量

本版相对上一版（`f526c982…` / `20261202-13`）的核心增量（**Anland / Wayland 零拷贝闭环修复 + Zink/PanVK/kbase 吞吐压榨**）：

1. **修复 DRM-less Wayland / X11 EGL `kopper` 零拷贝路径（`8303587`）**：
   - 修复 `src/egl/drivers/dri2/platform_wayland.c` 与 `egl_dri2.c` 在无 DRM render node（Mali kbase / Anland）环境下初始化失败后清零 `Options.Zink` 并静默退回 `wl_shm` CPU 拷像素（~480 FPS）的上游缺陷：对 `dri2_dpy->kopper && dri2_dpy->fd_render_gpu < 0` 允许走无 DRM fd 的 `dri2_setup_device(disp, true)` 并保留 `Options.Zink` 走 `dri2_wl_kopper_display_vtbl`（`VK_KHR_wayland_surface` + `zwp_linux_dmabuf_v1` 零拷贝，自动协商 ARM AFBC 16×16 YTR SP / U-interleaved / LINEAR）；
   - 补齐 `dri2_wl_kopper_display_vtbl` 遗漏的 `.swap_interval = dri2_wl_swap_interval`，使 Wayland EGL `eglSwapInterval(0)` 正确切换 Vulkan swapchain 呈现模式；
   - 修复 `src/egl/drivers/dri2/platform_x11.c` 在 `dri3_x11_connect` 之前尚未调用 `dri2_detect_swrast_kopper` 及 `fd_render_gpu < 0` 导致无 DRM render node 时 X11 EGL 回退 `swrast` 的缺陷。
2. **消除 Zink / PanVK / kbase / WSI 吞吐瓶颈（`8303587`）**：
   - **Wayland KCPU sync_file fence 默认直通**：`panvk_wsi.c` 解耦全局 X11 `PANVK_KBASE_DRI3=raw` 与 `panvk_wsi_kcpu_fences_enabled()`，使 Wayland 在默认系统环境下自动通过 `KCPU sync_file` + `DMA_BUF_IOCTL_IMPORT_SYNC_FILE` 移交 GPU 完成同步，彻底消除每帧主线程同步 `WaitForFences`；
   - **消除 Zink `kopper` 双重限流与 `zfq0` futex 乒乓**：`src/gallium/frontends/dri/kopper.c` 对真实 Vulkan swapchain 窗口（`drawable->is_window`）使用 `__DRI2_NOTHROTTLE_SWAPBUFFER`，交由 Vulkan WSI 的 `vkAcquireNextImageKHR` + `swapchain->fences[image_index]` 执行自然 N 帧流水线限流（消除 1 帧 `throttle_fence` 锁死与 GPU 降频）；`src/gallium/drivers/zink/zink_screen.c` 对 `VK_DRIVER_ID_MESA_PANVK` 默认关闭 `threaded_submit`（除非显式设置 `GALLIUM_THREAD`），消除 13 µs doorbell 提交被丢给 `zfq0` 带来的 ~500 µs futex 往返；
   - **压缩 `kbase_csf_wait` 与 `timeline_watcher` CPU 开销**：`kbase_csf.c` 新增 `abs_timeout_ns == 0 && !diag` 无锁/零 `clock_gettime`/零 `getenv` 极速轮询路径，并在阻塞自旋中每 16 次迭代采样一次时钟；`panvk_kbase_timeline.c` 在 ARM64 用户态缓存维护下对 `timeline_read_payload` 直接内联 `dc civac + dsb sy`，并将 `panvk:tlwatch` 改为本地无锁 `pending` 轮询 + 仅在存在真实阻塞等待者或跨队列 GPU 等待时短自旋（消除无等待者时 46.9% Cortex-X4 大核空转与 `seqno_map` 缓存行争用）。
   - **实测门禁与性能跃升（安装态默认环境，无 `LD_LIBRARY_PATH` / 无 `VK_DRIVER_FILES` / 无额外 hack）**：
     - `pan-kmod-host`：**87/87 OK（debug + opt 双构建）**；
     - `dEQP-VK.synchronization.basic.*` **24/24**、`synchronization2.basic.*` **18/18**、`synchronization{,2}.timeline_semaphore.device_host.write_*` **329/329 + 329/329**（`-O0` & `-O3`，0 Fail）；
     - **Anland 合成器侧（`SURFACELESS_MESA` + Zink + PanVK）**：67 种 dma-buf 格式 + 全部 8 种 Mali modifiers（含 10-bit `AB30`）；外部 `/dev/dma_heap/system` dma-buf 导入 FBO 渲染（65,536/65,536 PASS）、客户端导出→合成器采样→Android Surface 双跳零拷贝（65,536/65,536 PASS）、`EGL_ANDROID_native_fence_sync` 导出/导入（PASS）；
     - **Wayland 零拷贝（`800×600`）**：`clear` 从 **480.7 → 8,737–12,635 FPS（最高 26.3×）**，`phong`（5,000 三角形）从 **432.4 → 7,036–8,980 FPS（最高 20.8×）**，`dmabuf=100% / shm=0`（自动协商 AFBC `0x800000000000051`，合成器 EGL 采样像素 `0xffbf8040` 精确匹配）；GPU 频率由 404 MHz 拉升至 **1,326–1,430 MHz**；标准 `weston --backend=headless` 496.5 FPS PASS；
     - **Termux:X11 Zink `glmark2`（`mailbox`）**：GLX 4.6 Score **778 → 3,772（4.85×，`build` 3,331 / `clear` 4,024 / `shading phong` 3,964 FPS）**；EGL 3.2 `glmark2-es2` Score **575 → 3,692（6.42×，`build` 3,300 / `clear` 3,924 / `shading phong` 3,857 FPS）**；
     - **回归**：`timestamp-queues 64` **64/64 PASS（`failures=0/7`）**、`present-draw-probe 2000` **`readback_fail=0/2000`**、`vkmark xcb mailbox` **16,809 分（`cube` 16,932 / `clear` 16,687 FPS）**、`glxinfo -B` **OpenGL 4.6 Core/Compat + GLES 3.2**、`run-acceptance.sh --check` OK。

### 上一版（`f526c982…` / `20261202-13`）已合入的核心特性

本版相对上一版（`c495ab3b…` / `20261202-12`）的核心增量（**路线 A 第二阶段收尾：`tessellationShader` 完整落地，Zink 正式解锁桌面 OpenGL 4.6 与 OpenGL ES 3.2**）：

1. **完整实现 `tessellationShader`、`extendedDynamicState2PatchControlPoints` 与 `extendedDynamicState3TessellationDomainOrigin`（`53cd67d`）**：
   - 在 Valhall CSF（`PAN_ARCH >= 10`）及 kbase `api14` 面启用 Vulkan 1.0 `tessellationShader`、全部细分限额（`maxTessellationGenerationLevel=64`、`maxTessellationPatchSize=32`、`maxTessellationControlPerVertexInputComponents=128`、`maxTessellationControlPerVertexOutputComponents=128`、`maxTessellationControlPerPatchOutputComponents=120`、`maxTessellationControlTotalOutputComponents=4096`、`maxTessellationEvaluationInputComponents=128`、`maxTessellationEvaluationOutputComponents=128`），以及动态控制点数（`extendedDynamicState2PatchControlPoints`）与动态域原点（`extendedDynamicState3TessellationDomainOrigin`）（`< 1.4` 回退自动关闭）；
   - 新增预编译 Valhall OpenCL C GPU 细分内核 [`src/panfrost/libpan/tess_helper.h`](../../src/panfrost/libpan/tess_helper.h) / [`tess_helper.cl`](../../src/panfrost/libpan/tess_helper.cl)（封装 Khronos 验证过的 `poly/cl/tessellator.h`）：实现 `panlib_tess_prep`、`panlib_tess_{isoline,tri,quad}`（含 `ccw ^ LOWER_LEFT` 原地绕序翻转）、Valhall 16-lane subgroup 专属 `panlib_tess_prefix_sum`、`panlib_tess_finish_stats`、`panlib_tess_xfb_prep` 与 `panlib_tess_compact`；同步修复 `pan_compile.c` 中 `optimize()` 顺序导致 32-bit `function_temp` deref 断言的编译缺陷；
   - 在 `panvk_vX_shader.c` 实现 TCS→CS 降级（在 `panvk_preprocess_nir` 跳过 `nir_lower_io_vars_to_temporaries` 保持跨 invocation 共享输出与 `barrier()` 语义）、TES 双变体（`PANVK_TES_VARIANT_HW` 原生硬件 IDVS 顶点着色器直出，`PANVK_TES_VARIANT_CS` 供 `TES -> GS` / `TES -> XFB` / 非实心 / cull distance / 多视口使用）、64-bit `i64vec3`/`i64vec4` 跨双 slot 变元收集与读写、以及 `TES -> GS` 路径下符合 Vulkan 规范的 patch 级 `gl_PrimitiveIDIn`；
   - 在 `csf/panvk_vX_cmd_draw.c` 贯通完整 Tessellation 管线（复用 `dev->poly_heap`、补齐 `panvk_vX_device.c` kbase 非一致性 `poly_heap.state` 缓存刷洗与 `cmd_init_poly_heap` 二级命令缓冲初始化、解除 `panvk_kbase_compute_queue.inc` 遗留的 `uses_poly_heap` 拦截、补齐 `TCS_PATCHES` 与 `TES_INVOCATIONS` 管线统计及其二级命令缓冲继承），并更新 `panvk_kbase_{device,enum_probe,runtime}_test.c`。
   - **实测门禁（`-O0` Debug & `-O3` Release 双构建）**：
     - `pan-kmod-host`：**87/87 OK（debug + opt）**；
     - `dEQP-VK.tessellation.*`：**534 / 534 supported Pass（0 Fail，0 Warnings）**；
     - `dEQP-VK.clipping.*`：**308 / 308 supported Pass（0 Fail，0 Warnings）**（+128 项 `vert_tess*`/`vert_tess_geom*`）；
     - `dEQP-VK.geometry.*`：**190 / 190 supported Pass（0 Fail，0 Warnings）**（含 `primitive_id.matching`）；
     - `dEQP-VK.transform_feedback.*`：**7,353 / 7,353 supported Pass（0 Fail，0 Warnings）**（+30 项 `TES -> XFB` 与 `TES -> GS -> XFB`）；
     - `dEQP-VK.query_pool.statistics_query.*`：**18,770 / 18,770 supported Pass（0 Fail，0 Warnings）**（+1,466 项 `TCS_PATCHES` / `TES_INVOCATIONS` 与二级命令缓冲继承）；
     - `dEQP-VK.pipeline.monolithic.extended_dynamic_state.*patch*` **32/32**、`*tess*` **24/24**（0 Fail）；
     - **Zink 实机解锁（安装态 `-O3`）**：正式解锁 **OpenGL 4.6 (Core Profile)**、**OpenGL 4.6 (Compatibility Profile)**、**GLSL 4.60**、**OpenGL ES 3.2** 与 **GLSL ES 3.20**；
     - **安装态系统回归**：`timestamp-queues 64` **64/64 PASS（`failures=0/7`）**、`present-draw-probe 2000` **`readback_fail=0/2000`**、`vkmark xcb clear` **19,811 FPS**、Zink `glmark2` PASS、`run-acceptance.sh --check` OK。

### 上一版（`c495ab3b…` / `20261202-12`）已合入的核心特性

本版相对上一版（`5edcfb54…` / `20261202-11`）的核心增量（**路线 A 第一阶段：`geometryShader` + `shaderTessellationAndGeometryPointSize`**）：

1. **完整实现 `geometryShader` 与 `shaderTessellationAndGeometryPointSize`（`a074347`）**：
   - 在 Valhall CSF（`PAN_ARCH >= 10`）及 kbase `api14` 面启用 Vulkan 1.0 `geometryShader`、`shaderTessellationAndGeometryPointSize` 及全部 GS 限额（`maxGeometryShaderInvocations=32`、`maxGeometryInputComponents=128`、`maxGeometryOutputComponents=128`、`maxGeometryOutputVertices=256`、`maxGeometryTotalOutputComponents=1024`，`< 1.4` 回退自动关闭）；
   - 在 `panvk_vX_shader.c` 新增 3 套着色器路径：`PANVK_VS_VARIANT_GS_IN`（计算前端 VS，适配 Valhall 计算态 `LD_ATTR_IMM` per-instance `src0` 路由）、`PANVK_GS_VARIANT_CS`（降低为计算着色器执行用户 GS，支持全部 10 种输入拓扑、索引与 primitive restart、邻接图元、多实例与 GS invocations、`EndPrimitive`、provoking vertex 绕序及 `gl_PointSize`/`gl_Layer`/`gl_ViewportIndex`/`gl_PrimitiveID`）、`PANVK_GS_VARIANT_RAST`（硬件 IDVS 顶点着色器，读取 GS 输出缓冲并完整输出 clip/cull distances 供 FS 读取），同步支持 GS XFB 拷贝表提取与二进制序列化，并在纯 VS XFB 中补全 4 种邻接拓扑；
   - 在 `csf/panvk_vX_cmd_draw.c` 实现 5 阶段 GS 管线（`gs_prep` → `vs_gs_in` → `gs_cs` → `gs_compact` → IDVS 光栅化）及 `gs_xfb_prep` + 64 线程并行 `gs_xfb_copy`（支持 `VK_EXT_transform_feedback` 与 `VK_QUERY_TYPE_PRIMITIVES_GENERATED_EXT`）；补全 `GEOMETRY_SHADER_INVOCATIONS` / `GEOMETRY_SHADER_PRIMITIVES` 管线统计（含二级命令缓冲继承传播），并修复内部计算着色器溢出 TLS 时的全局 TLS 描述符拷贝；
   - 修复 GS 分层渲染验证期间暴露的 2 处上游 PanVK 缺陷：`panvk_vX_cmd_frame_shaders.c` 预加载 cube/cube_array 帧缓冲层时将 `MALI_TEXTURE_DIMENSION_CUBE` 转为 `2D`（匹配 `pan_fb_nir` 的 `2D_ARRAY` 采样），以及 `cmd_run_fullscreen()` 中动态 `layer_count == 0` 的 `set_run_fullscreen_tiler_flags()` 参数顺序颠倒问题；
   - 同步更新 `panvk_kbase_{device,enum_probe,runtime}_test.c` 策略门禁断言。
   - **实测门禁（`-O0` Debug & `-O3` Release 双构建）**：
     - `pan-kmod-host`：**87/87 OK（debug + opt）**；
     - `dEQP-VK.geometry.*`：**189 / 189 supported Pass（0 Fail，0 Warnings）**；
     - `dEQP-VK.clipping.*`：**180 / 180 supported Pass（0 Fail，0 Warnings）**；
     - `dEQP-VK.transform_feedback.*`：**7,323 / 7,323 supported Pass（0 Fail，0 Warnings）**（含全部 GS XFB 与 4 种邻接拓扑）；
     - `dEQP-VK.query_pool.statistics_query.*`：**17,304 / 17,304 supported Pass（0 Fail，0 Warnings）**（含 GS 统计与全部二级命令缓冲继承）；
     - 回归：`input_assembly.*adjacency*` **68/68**、`present-draw-probe 2000` **`readback_fail=0/2000`**、`timestamp-queues 64` **64/64 PASS（`failures=0/7`）**、`vkmark xcb` `clear` **20,441 FPS**、Zink `glmark2` `build` **1,498 FPS**（Score **1,493**）、Zink `glxinfo` **OpenGL 3.3 Core & Compat（GLSL 3.30）**、`run-acceptance.sh --check` OK。

### 上一版（`5edcfb54…` / `20261202-11`）已合入的核心特性

本版相对上一版（`cbc0a43f…` / `20261202-10`）的核心增量（**Anland 原生 Wayland WSI + DRM Format Modifiers 前置接入**）：

1. **启用 `VK_KHR_wayland_surface` 与 `VK_EXT_image_drm_format_modifier`（`7987ce5`）**：
   - `build.sh` 默认平台扩展为 `x11,wayland` 并在 `.deb` `Depends` 中补齐 `libwayland-client0 (>= 1.20)`；
   - `panvk_kbase_device.c` 在 `api12+` 开放 `VK_EXT_image_drm_format_modifier`（rev 2），实例扩展新增 `VK_KHR_wayland_surface`（rev 6）（实例扩展 **17** 个，设备扩展增至 **187** 个）；
   - `panvk_physical_device.c` 解除 kbase 上的 DRM format modifier 枚举限制（按 `EXT_image_drm_format_modifier` 开关门控，保障 `< 1.2` 回退干净）与 dma-buf/opaque_fd 图像及缓冲导入/导出属性限制（底层由 `kbase_kmod_bo_import` 与 `/dev/dma_heap/system` 导出支撑）；
   - `panvk_wsi.c` 与 `wsi_common_x11.c` 在 kbase 上默认启用 `wsi_device.supports_modifiers = true`（支持 `PANVK_KBASE_WSI_NO_MODIFIERS=1` 回退），同时强制 Termux:X11 / Winlator 的 raw-FD 与 `no_present_idle_fence` X11 路径保持纯线性，避免破坏 X11 兼容；
   - `panvk_kbase_{device,physical_device}_test.c` 同步策略断言并清洗 `PANVK_KBASE_WSI_*` 环境变量实现宿主单测完全隔离。
   - **实测门禁（`-O0` Debug & `-O3` Release 双构建）**：
     - `pan-kmod-host`：**87/87 OK（debug + opt）**；
     - `dEQP-VK.drm_format_modifiers.*`：**969 / 969 supported Pass（0 Fail，0 Warnings）**；
     - `dEQP-VK.api.external.memory.dma_buf.*`：**44 / 44 supported Pass（0 Fail，0 Warnings）**；
     - **Anland 同款实机探针**：`/dev/dma_heap/system` 分配 → `VkImageDrmFormatModifierExplicitCreateInfoEXT` 显式 pitch 导入 → GPU 渲染 → 合成器侧 `DMA_BUF_IOCTL_SYNC` CPU 回读 **65,536/65,536 像素精确通过**；Mali-G925 全部 **8 种 DRM format modifiers**（`LINEAR` + ARM 16×16 U-interleaved + 6 种 AFBC）导出→显式导入→GPU 回读 **100% 精确通过**；
     - **真实 Wayland WSI 端到端**：headless Weston（`wl_shm` / `PANVK_KBASE_WSI_SW=1`）`vkmark --winsys wayland` 通过（337 分）；自建 `zwp_linux_dmabuf_v1` Wayland 合成器下原生零拷贝呈现通过（`LINEAR` 2,578 帧且实读非零渲染像素、`ARM_16X16_BLOCK_U_INTERLEAVED` 5,393 帧 / `cube` **1,424 FPS**、`-O0` debug 1,395 帧零断言）；
     - **X11 / Zink 零退化回归**：`present-draw-probe 2000` 双档 **`readback_fail=0/2000`**、`timestamp-queues 64` **64/64 PASS（`failures=0/7`）**、`vkmark --winsys xcb` **23,096 分（22,921 / 23,272 FPS）**、Zink `glmark2` **919 分**、`run-acceptance.sh --check` OK。

### 上一版（`cbc0a43f…` / `20261202-10`）已合入的核心优化

本版相对上一版（`01860bed…` / `20261202-9`）的核心增量（**Zink / Timeline / kbase / WSI 性能与高吞吐环回优化**）：

1. **Timeline 信号/等待与 kbase CSF 热路径重构（`738cb46`）**：
   - 将 `panvk_kbase_timeline.c` 中每次提交的 `calloc + thrd_create + thrd_detach` 与每次等待的 `eventfd2 + ppoll + close` 替换为按设备懒启动的常驻单一 watcher 线程 + watch 节点复用池 + 渐进退避 condvar（`50–500 µs`）及 `timeline_wait()` 直接 payload 自旋快路径（`clone3` `996 → 12`、`madvise` `996 → 0`、`eventfd2` `491 → 0`）；
   - 追踪 `last_signal_queue`，同队列有序 timeline 信号免发冗余前值 `SYNC_WAIT64` 与每帧 `KBASE_IOCTL_CS_EVENT_SIGNAL`（`ioctl` 总数下降 **69%**：`930 → 290/s`）；将有序 `timeline_signals` 直接融合到末波 `COMPUTE` 条目尾部并把 `kbase_flush_caches()` 提至批量循环外，独立 noop `signal_entry` 跳过前置缓存冲刷；
   - `kbase_csf_wait()` 改为无锁原子读 `published_target`（消除与 `kbase_csf_submit()` 的 `ctx->lock` 竞争）与 `50–1000 µs` 渐进 `ppoll` 退避，并在多页 CSF 环形缓冲上保留 1 页余量（4 KB），修复高频提交环回时的硬件 `CS_FATAL (0x40)`；
   - `wsi/x11` 移除非 IO 一致性 kbase 交换链上冗余的第二次 `DMA_BUF_IOCTL_SYNC`（`END|READ`，单帧 sync 从 ~950 µs 降至 ~150–250 µs），并为 kbase `IMMEDIATE`/`MAILBOX` 分配 4 缓冲 + 单帧在途 X11 节流与最新帧替换。
   - **实测门禁（`-O0` Debug & 安装态 `-O3` 双构建）**：
     - `pan-kmod-host`：**87/87 OK（debug + opt）**；
     - `dEQP-VK.synchronization.basic.*`：**24/24 supported Pass（0 Fail）**（含 65,536 次高频环回的 `timeline_semaphore.chain`）；
     - `dEQP-VK.synchronization2.basic.*`：**18/18 supported Pass（0 Fail）**；
     - `dEQP-VK.synchronization{,2}.timeline_semaphore.device_host.write_*`：**329/329 + 329/329 supported Pass（0 Fail）**；
     - `timestamp-queues 64`：**64/64 PASS（`failures=0/7`）**；`present-draw-probe 2000`：**`readback_fail=0/2000`**；`run-acceptance.sh --check` OK；
     - **实机性能定位结论**：原生 Vulkan `vkmark 640×480` 达 **22,613 FPS（0.044 ms/帧）**；Zink 在 **1920×1080 Full HD** 下 `build`/`shading phong` **776 FPS**、`jellyfish` **683 FPS**、`shadow` **580 FPS**；`glmark2 640×480` 在 Termux:X11 上约 **900–1,040 FPS** 的剩余固定上限经 `strace`/`perf` 实证来自 `libGLX_mesa` 每帧同步 `XGetGeometry` 往返阻塞单线程 Termux:X11，以及内核 `mcu_shader_pwroff_timeout_ns=10000`（10 µs）在 `glFinish()` 间隔触发的硬件 MCU 下电唤醒代价——接入原生 Wayland WSI（无 `XGetGeometry` 与 X11 像素拷贝）将直接绕开该 X11 瓶颈。

### 上一版（`01860bed…` / `20261202-9`）已合入的核心特性

本版相对上一版（`85599ddf…` / `20261202-8`）的核心增量（**路线 B 收尾**）：

1. **管线统计查询 `pipelineStatisticsQuery`（`27f6854`）**：
   - 在 Valhall CSF（`PAN_ARCH >= 10`）及 kbase `api14` 面完整实现 Vulkan 1.0 `pipelineStatisticsQuery`（`< 1.4` 自动回退为 `false`）：
     - 新增按需编译片元变体 `PANVK_FS_VARIANT_STATISTICS`（仅在设备开启 `pipelineStatisticsQuery` 时编译，未激活统计查询时走原生 `PANVK_FS_VARIANT_HW`，保持零 Early-Z/HSR 开销）；在 `STATISTICS` 与 `DEPTH_BOUNDS` 变体中将每 subgroup 非 helper 原子累加（`!is_helper_invocation` + `ballot` + `bit_count` + `elect` + 64-bit `global_atomic_iadd`）置于 `clip_fs` 与 `depth_bounds` 的 `demote_if` 之后，避免裁剪/深度边界淘汰与 helper 像素误计数；
     - 在 `libpan/draw_helper.cl` 中新增 3 个精简 GPU 辅助 kernel（间接/间接计数绘制、含 primitive restart 的直接/间接索引绘制、间接计算派发），直接绘制与直接计算派发走零派发开销的 CSF 原生指令累加；
     - 在 `panvk_vX_query_pool.c` 与 `csf/panvk_vX_cmd_query.c` 完整支持 `VK_QUERY_TYPE_PIPELINE_STATISTICS`（含 multiview 连续查询、`COMPUTE -> FRAGMENT` 跨子队列屏障与渲染通道延迟 signal、`WAIT` / `PARTIAL` / `WITH_AVAILABILITY` 全组合拷贝、条件渲染保护、`vk_meta` 隔离、`subqueue_ctx.pipeline_stat_addrs` 二级命令缓冲继承传播，以及 Zink 所需的并发互不相交多统计查询叠加）。
   - **实测门禁（安装态默认 `-O3` & `-O0` Debug 双构建）**：
     - `dEQP-VK.query_pool.statistics_query.*`：**6,208 / 6,208 supported Pass（0 Fail，0 Warnings）**（全量 18,775 用例中其余 12,567 项为 GS/TS 不支持项）；
     - `dEQP-VK.multiview.queries.*`：**16 / 16 Pass（0 Fail）**、`dEQP-VK.query_pool.concurrent_queries.*`：**2 / 2 Pass（0 Fail）**；
     - 回归：`depth.format.d32_sfloat.*depth_bounds*` **243/243**、`multisample.variable_rate.*` **340/340**、`textureclamp.*` **32/32**、`load_store_multisample.*` **156/156**、双队列时间戳 **64/64（`failures=0/7`）**、`panvk_kbase_enum_probe --cpu` PASS、`pan-kmod-host` **87/87 OK（debug + opt 双档）**；
     - **Zink 实机解锁（安装态 `-O3`）**：在桌面 OpenGL 3.3（Core + Compatibility）下额外暴露 **`GL_ARB_pipeline_statistics_query`**；实机并发 6 路 OpenGL 管线统计查询读回 **PASS（`VERTICES=6`、`PRIMITIVES=2`、`VS=6`、`CLIP_IN=2`、`CLIP_OUT=2`、`FS=4096`）**。

### 上一版（`85599ddf…` / `20261202-8`）已合入的核心特性

本版相对上一版（`03504011…` / `20261202-7`）的核心增量：

1. **无附着可变多重采样率 `variableMultisampleRate`（`fcaa91a`）**：
   - 在 `csf/panvk_vX_cmd_draw.c` 中新增 `flush_attachmentless_render_ctx()`：当无附着渲染通道中切换 `rasterizationSamples`（或主命令缓冲恢复无附着通道、或执行不同采样率的无附着次级命令缓冲）时，自动冲刷当前批次的 tiling 与 fragment job（保留跨批次开启中的遮挡查询并封装已结束的遮挡查询）、重置 tiler/FBD 与 tile layout `sample_count`/`tile_size_px`，由 `get_render_ctx()` 为新采样率重新生成 tiler 与 FBD。
   - 在 Valhall CSF（`PAN_ARCH >= 10`）及 kbase `api14` 面启用 `variableMultisampleRate = true`（`< 1.4` 自动回退为 `false`）。
   - **实测门禁（安装态默认 `-O3` & `-O0` Debug 双构建）**：
     - `dEQP-VK.pipeline.monolithic.multisample.variable_rate.*`：**340 / 340 supported Pass（0 Fail，0 Warnings）**；
     - `dEQP-VK.pipeline.fast_linked_library.multisample.variable_rate.*`：**340 / 340 supported Pass（0 Fail，0 Warnings）**；
     - `dEQP-VK.pipeline.pipeline_library.multisample.variable_rate.*`：**340 / 340 supported Pass（0 Fail，0 Warnings）**；
     - 合计新增 **1,020 / 1,020 supported Pass（0 Fail，0 Warnings）**；
     - 回归：`depth.format.d32_sfloat.*depth_bounds*` **243/243**、`textureclamp.*` **32/32**、`load_store_multisample.*` **156/156**、`shader_viewport_index.*` **33/33**、双队列时间戳 **64/64（`failures=0/7`）**、`panvk_kbase_enum_probe --live` PASS、`pan-kmod-host` **87/87 OK**。

### 上一版（`03504011…` / `20261202-7`）已合入的核心特性

本版相对上一版（`9743cf13…` / `20261202-6`）的核心增量：

1. **片上 Tilebuffer 深度边界测试 `depthBounds`（`3f55e1f`）**：
   - 在 Valhall CSF（`PAN_ARCH >= 10`）上基于片上 `LD_TILE`（`nir_load_tile_image` + `ACCESS_COHERENT`）实现静态及动态（`VK_DYNAMIC_STATE_DEPTH_BOUNDS` / `VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE`）深度边界测试：
     - 引入按需编译的片元变体 `PANVK_FS_VARIANT_DEPTH_BOUNDS`（仅在静态开启、动态使能或 GPL/无 DS 状态时编译），对常规静态关闭 `depthBounds` 的管线零编译耗时、零运行/Early-Z/HSR 开销；
     - 在片元入口注入 `panvk_nir_lower_depth_bounds_fs()`，按采样点读取当前深度附件 `FRAG_RESULT_DEPTH` 并与 8 字节 `sysvals.fs.depth_bounds[0..1]` 比较，越界执行 `nir_demote_if` 并通过 `tile_image_z_read` 走 late-ZS，确保未通过边界测试的采样不触发模板/深度更新、颜色写入或遮挡查询计数；
     - 为无用户片元着色器的纯深度/模板管线增加懒编译内部兜底片元着色器 `dev->depth_bounds.null_fs`；无深度附着时按 Vulkan §27.9 自动跳过；
     - 在 kbase `api14` 面暴露 `depthBounds = true`（`< 1.4` 自动回退为 `false`）。
   - **实测门禁（安装态默认 `-O3` & `-O0` Debug 双构建）**：
     - `dEQP-VK.pipeline.monolithic.depth.format.*depth_bounds*`：**1,704 / 1,704 supported Pass（0 Fail，0 Warnings）**（覆盖 `D16_UNORM` / `X8_D24_UNORM_PACK32` / `D24_UNORM_S8_UINT` / `D32_SFLOAT` / `D32_SFLOAT_S8_UINT` 及模板/general 布局全组合）；
     - `dEQP-VK.pipeline.fast_linked_library.depth.format.d32_sfloat.*depth_bounds*`（GPL）：**243 / 243 Pass（0 Fail）**；
     - `dEQP-VK.pipeline.{monolithic,fast_linked_library,pipeline_library}.extended_dynamic_state.*.depth_bounds*`：**48 / 48 supported Pass（0 Fail）**；
     - 回归：`textureclamp.*` **32/32**、`texturegradclamp.*` **33/33**、`load_store_multisample.*` **156/156**、`shader_viewport_index.*` **33/33**、`clipping.*` **100/100**、双队列时间戳 **64/64（`failures=0/7`）**、`panvk_kbase_enum_probe --live` PASS、`pan-kmod-host` **87/87 OK**；
     - **Zink 实机解锁（安装态 `-O3`）**：在桌面 OpenGL 3.3（Core + Compatibility）下额外暴露 **`GL_EXT_depth_bounds_test`**；OpenGL 3.3 Core 三深度带（`z = 0.2 / 0.5 / 0.8`）动态 `glDepthBoundsEXT` 像素读回 **PASS（`L=(255,0,0) M=(0,255,0) R=(0,0,255)`）**。

### 上一版（`9743cf13…` / `20261202-6`）已合入的核心特性

本版相对上一版（`1a419da1…` / `20261202-5`）的核心增量：

1. **硬件原生 `shaderResourceMinLod`（`d8e5cea`）**：
   - 修复 `pan_nir_lower_tex.c` 中的两处 Valhall 纹理降级缺陷：
     - 在 `build_lod_bias_clamp()` 中以无符号 8.8 定点（`build_ufixed_8_8`，钳位至 `[0.0, 16.0]`）编码 `min_lod`，避免负值 `min_lod` 写入 `VA_TEX_SR_LOD[31:16]` 时回绕为极大正 LOD；
     - 在 `va_lower_tex()` 中先于 `srcs.bias || srcs.min_lod` 处理显式梯度 `srcs.ddx || srcs.ddy`（避免 `txd` + `min_lod` 丢弃显式导数），并在存在 `srcs.min_lod` 时对 `TEX_GRADIENT` 返回的 `grdesc0[15:0]` 有符号 8.8 LOD 执行 `imax(..., build_sfixed_8_8(min_lod))`，在保留硬件各向异性过滤的同时精确完成最小 LOD 下界钳位。
   - 在 Valhall CSF（`PAN_ARCH >= 10`）与 kbase `api14` 面启用 `shaderResourceMinLod = true`（`< 1.4` 自动回退为 `false`）。
   - **实测门禁（安装态默认 `-O3` & `-O0` Debug 双构建）**：
     - `dEQP-VK.glsl.texture_functions.textureclamp.*`：**32 / 32 supported Pass（0 Fail，0 Warnings）**；
     - `dEQP-VK.glsl.texture_functions.textureoffsetclamp.*`：**115 / 115 supported Pass（0 Fail，0 Warnings）**；
     - `dEQP-VK.glsl.texture_functions.texturegradclamp.*`：**33 / 33 supported Pass（0 Fail，0 Warnings）**；
     - `dEQP-VK.glsl.texture_functions.texturegradoffsetclamp.*`：**120 / 120 supported Pass（0 Fail，0 Warnings）**；
     - 合计新增 **300 / 300 supported Pass（0 Fail，0 Warnings）**；VVL（`textureclamp` / `texturegradclamp` 2D & Cube）**0 Validation Errors**；
     - 回归：`texturegrad.*` **66/66**、`texture.*` **99/99**、`explicit_lod.2d.derivatives.*` **8/8**、`mipmap.2d.min_lod.*` **4/4**、`load_store_multisample.*` **156/156**、`shader_viewport_index.*` **33/33**、`clipping.*` **100/100**、双队列时间戳 **64/64（`failures=0/7`）**、`panvk_kbase_enum_probe --live` PASS、`pan-kmod-host` **87/87 OK**。

### 上一版（`1a419da1…` / `20261202-5`）已合入的核心特性

本版相对上一版（`d4b74ed5…` / `20261202-4`）的核心增量：

1. **WSI X11 呈现线程去锁抖动修复（`9d88fbf`）**：
   - 将非 IO 一致性 kbase 交换链的 `DMA_BUF_IOCTL_SYNC`（CPU 缓存失效）从持 `chain->thread_state_lock` 的 `x11_present_to_x11_dri3()` 移至 `x11_manage_present_queue()` 中 `WaitForFences()` 之后、加锁之前，避免缓存失效期间阻塞事件线程接收 `PresentCompleteNotify`/`PresentIdleNotify` 引发大小帧交替抖动；`present-draw-probe` **2,000 / 2,000 零失败**。
2. **硬件原生 `shaderStorageImageMultisample`（`0321fb2`）**：
   - 补齐 `pan_nir_lower_image.c` 中 `lower_image_texel_addr()` 对 `GLSL_SAMPLER_DIM_MS` 的 `msaa_idx` 传递，使 Valhall（`PAN_ARCH >= 10`）通过原生 `LEA_TEX` / `LD_TEX` 完整支持 MSAA 存储图像读写、`imageSize`/`imageSamples` 与原子操作；按 Vulkan 规范仅对支持颜色/深度模板附着的 2D `OPTIMAL` 格式开放多重采样 `STORAGE_BIT`（`R64_UINT`/`R64_SINT` 保持 `1_BIT`）；在 `api14` 面启用 `shaderStorageImageMultisample = true`、`storageImageSampleCounts = 1|2|4|8|16`（`< 1.4` 自动回退）。
   - **实测门禁（安装态默认 `-O3` & `-O0` Debug 双构建）**：
     - `dEQP-VK.image.load_store_multisample.*`：**156 / 156 supported Pass（0 Fail，0 Warnings）**；
     - `dEQP-VK.texture.multisample.atomic.*`：**2 / 2 supported Pass（0 Fail）**；
     - `dEQP-VK.api.info.image_format_properties.2d.optimal.*`：**223 / 223 Pass（0 Fail）**；
     - `dEQP-VK.image.atomic_operations.*r64*`：**1,232 / 1,232 supported Pass（0 Fail）**；VVL `load_store_multisample` **0 Validation Errors**；
     - 回归：`shader_viewport_index.*` **33/33**、`clipping.*` **100/100**、`rasterization.culling.*` **42/42**、双队列时间戳 **64/64（`failures=0/7`）**、`present-draw-probe` **2,000/2,000**、`pan-kmod-host` **87/87 OK**。

### 上一版（`d4b74ed5…` / `20261202-4`）已合入的核心特性

本版相对上一版（`33086689…` / `20261202-3`）的核心增量：

1. **GPU 原生 `multiViewport` + `VK_EXT_shader_viewport_index_layer`（`shaderOutputViewportIndex`）（`2da812d`）**：
   - 在 CSF（`PAN_ARCH >= 10`，API ≥ 1.4）上实现 `multiViewport`（`maxViewports=16`）、`shaderOutputViewportIndex` 与 `VK_EXT_shader_viewport_index_layer`；API < 1.4 时自动回退到单视口（`maxViewports=1`）。
   - 编译期从硬件 VS 输出剥离 `VARYING_SLOT_VIEWPORT`（避免在 Position FIFO 偏移 2 处与 `VARYING_SLOT_LAYER` 冲突），并在 VS 写 `gl_ViewportIndex` 时编译 `PANVK_VS_VARIANT_POLY_POS` 将每顶点视口索引写入 GPU 缓冲；片元着色器 `VARYING_SLOT_VIEWPORT` 读取直接降级为 `sysvals.vs.viewport_index`（复用原 4 字节 `_pad_xfb` 槽，零结构体膨胀）。
   - 扩展 GPU 图元提取 / 剔除发射管线，按 provoking vertex 的 `gl_ViewportIndex`（越界映射至视口 0）分区过滤，并对每个视口发起独立硬件 IDVS 绘制，保证每视口精确的硬件视口变换、裁剪矩形、深度范围、负高视口正面翻转以及片元 `gl_ViewportIndex`。
   - **实测门禁（安装态默认 `-O3` & `-O0` Debug 双构建）**：
     - `dEQP-VK.draw.renderpass.shader_viewport_index.*`：**33 / 33 supported Pass（0 Fail）**（含全部 `vertex_shader_1..16`、`fragment_shader_1..16`、`fragment_shader_implicit`）；
     - `dEQP-VK.draw.dynamic_rendering.*.shader_viewport_index.*`：**99 / 99 supported Pass（0 Fail）**（覆盖 primary / complete_secondary / partial_secondary）；
     - `dEQP-VK.draw.renderpass.shader_layer.*`：**9 / 9 supported Pass（0 Fail）**（`gl_Layer` 零冲突）；
     - VVL 检查（`vertex_shader_4`）**0 Validation Errors**；
     - 回归：`clipping.*` **100/100**、`rasterization.culling.*` **42/42**、`transform_feedback.simple.*` **327/327**、双队列时间戳 **64/64（`failures=0/7`）**、`pan-kmod-host` **87/87 OK**；
     - **Zink 实机解锁（安装态 `-O3`）**：一次性解锁 **`GL_ARB_viewport_array`**、**`GL_ARB_fragment_layer_viewport`**、**`GL_ARB_shader_viewport_layer_array`** 与 **`GL_AMD_vertex_shader_viewport_index`**（`GL_MAX_VIEWPORTS = 16`）；桌面 OpenGL 3.3 Core 四象限 `glViewportIndexedf` + `glScissorIndexed` + `gl_ViewportIndex` GPU 像素读回 **5/5 PASS**。

### 上一版（`33086689…` / `20261202-3`）已合入的核心特性

本版相对上一版（`b18bf026…` / `20261202-2`）的核心增量：

1. **GPU 原生 `shaderCullDistance`（`69d3b40`）**：
   - 复用并扩展 CSF（`PAN_ARCH >= 10`）上的 `PANVK_VS_VARIANT_POLY_POS` / `panvk_poly_tri_extract` / `panvk_poly_cull_emit` GPU 管线，支持全部 6 种基础图元拓扑（`POINTS`/`LINES`/`LINE_STRIP`/`TRIANGLES`/`TRIANGLE_STRIP`/`TRIANGLE_FAN`）与 `FIRST`/`LAST` provoking vertex，在片元前按 Vulkan 规范精确完成每图元全顶点 `< 0.0` 剔除（`-0.0` 与 `NaN` 不误剔除）。
   - 严格区分合并存储于 `VARYING_SLOT_CLIP_DIST0/1` 中的 `gl_ClipDistance` 与 `gl_CullDistance` 平面索引（FS 仅对 `clip_dist_count` 平面执行 `nir_demote_if`，同时完整透传 `gl_CullDistance` 供 FS 读回），对未声明 `gl_CullDistance` 的常规着色器零开销。
   - 默认在 `api14` 面启用 `shaderCullDistance = true`、`maxCullDistances = 8`、`maxCombinedClipAndCullDistances = 8`（`< 1.4` 回退自动清零）。
   - **实测门禁（安装态默认 `-O3` & `-O0` Debug）**：
     - `dEQP-VK.clipping.*` 从 71 例跃升至 **100 / 100 Pass（0 Fail，0 Warnings）**（全量顶点阶段 `clip_cull_distance`、`*_fragmentshader_read`、`*_dynamic_index` 与 `negative_and_non_negative_cull_distance` 全过）；
     - 额外联动解锁 54 例 `transform_feedback` 组合用例：`dEQP-VK.transform_feedback.simple.*` 从 273 例跃升至 **327 / 327 Pass（0 Fail）**；
     - 回归：`rasterization.culling.*` **42/42**、`extended_dynamic_state.*.polygon_mode_*` **48/48**、双队列时间戳 **64/64（`failures=0/7`）**、`pan-kmod-host` **87/87 OK**；
     - **Zink 实机解锁**：在 OpenGL 3.3（Core + Compatibility）下额外暴露 **`GL_ARB_cull_distance`**（OpenGL 4.5 核心扩展），继续保持零 Zink 基础要求缺失告警。

### 上一版（`b18bf026…` / `20261202-2`）已合入的核心特性

1. **GPU 原生 `fillModeNonSolid` + `extendedDynamicState3PolygonMode` + `polygonModePointSize`（`8db13f5`）**：
   - 在 CSF（`PAN_ARCH >= 10`）上实现完整的非实心多边形（`VK_POLYGON_MODE_LINE` / `VK_POLYGON_MODE_POINT`）GPU 管线，对常规 `VK_POLYGON_MODE_FILL` 零编译/零运行开销：
     - 仅在静态非 FILL、动态 `VK_DYNAMIC_STATE_POLYGON_MODE_EXT` 或 GPL 管线编译轻量级位置计算着色器变体 `PANVK_VS_VARIANT_POLY_POS`（复用于前/背面剔除）；
     - 内置 GPU 计算着色器 `panvk_poly_tri_extract`（支持 direct/indexed `uint8`/`uint16`/`uint32`/indirect/indirect-count、primitive restart、`TRIANGLES`/`TRIANGLE_STRIP`/`TRIANGLE_FAN`）与 `panvk_poly_cull_emit`（按 Vulkan §27.7.1 齐次有符号面积行列式精确执行 `FRONT`/`BACK` 面剔除与负高视口翻转），再交由硬件 IDVS 以 `LINES`/`POINTS` 渲染（同步修正 `build_dcd_flags`/`prepare_dcd`，避免硬件 DCD 在线/点光栅化时误剔除正面图元）。
   - 默认在 `api14` 面启用 `fillModeNonSolid = true`、`extendedDynamicState3PolygonMode = true` 与 `polygonModePointSize = true`。
   - **实测门禁（`-O0` Debug & `-O3` Release 双构建）**：
     - `dEQP-VK.rasterization.culling.*` **42/42 Pass（0 Fail）**（含全部 24 例 `front_*`/`back_*` `*_line`/`*_point` 面剔除用例）；
     - `dEQP-VK.rasterization.polygon_as_large_points.*` **2/2 Pass**、`default_size.polygon_as_points.*` **2/2 Pass**、`line_continuity.polygon-mode-lines` **1/1 Pass**；
     - `dEQP-VK.pipeline.*.extended_dynamic_state.*.polygon_mode_*` **48/48 Pass**、`dEQP-VK.rasterization.primitives.*` **47/47 Pass**、`flatshading.*` **15/15 Pass**、`provoking_vertex.*` **25/25 Pass**；
     - 回归：`clipping.*` **71/71 Pass**、`transform_feedback.simple.*` **273/273 Pass**、双队列时间戳 **64/64 Pass（`failures=0/7`）**、`pan-kmod-host` **87/87 OK**。
   - **Zink 基础要求 100% 满足**：彻底消除最后一条 `doesn't support base Zink requirements` 启动告警；OpenGL 3.3 Core 实测 `glPolygonMode(GL_LINE / GL_POINT)` + `GL_CULL_FACE` + `gl_PointSize` 像素读回精确通过（`fill=2888`、`line=230`、`cull_line=0`、`point=75`）。

### 上一版（`a57e466d…` / `20261202-1`）已合入的核心特性

1. **核心特性 `shaderClipDistance`（`71ff54d`）**：
   - 在 `panvk_vX_shader.c` 中实现 `varying_layout_clip_dist_mask` 与 `panvk_nir_lower_clip_fs`（在 `nir_assign_io_var_locations` / `panvk_lower_nir_io` 之前通过 compact `gl_ClipDistance` 输入与 `nir_demote_if` 完成每像素裁剪距离测试），在 `PAN_ARCH >= 9` 默认开启 `shaderClipDistance = true`、`maxClipDistances = 8`、`maxCombinedClipAndCullDistances = 8`（`api12+` 暴露，`< 1.2` 自动清零）。
   - **实测门禁**：`dEQP-VK.clipping.*` 全量 **71/71 Pass（0 Fail，0 Warnings）**（`-O0` 与 `-O3` 双构建通过），消除 Zink 启动时的 `shaderClipDistance` 缺失告警。
2. **GPU 原生 `VK_EXT_transform_feedback`（`19628da`）**：
   - 基于 Valhall 统一 SRT 在 `PAN_ARCH >= 10` CSF 管线上实现全 GPU 路径的 Transform Feedback：编译 `PANVK_VS_VARIANT_XFB` 计算着色器变体（复用 `vs.desc`、`LD_ATTR`、支持 6 种拓扑、provoke vertex、`uint8`/`uint16`/`uint32` 索引与 OOB 保护）；内置单线程 GPU `prep_shader` 与 `byte_count_shader` 完成间接参数读取、GPU 侧 primitive restart 展开、精确 OOB 图元丢弃、计数器更新、间接派发网格生成及 `VK_QUERY_TYPE_TRANSFORM_FEEDBACK_STREAM_EXT`（`primitives_written`/`primitives_needed`）累加。
   - 默认在 `api14` 面暴露 `VK_EXT_transform_feedback`（`maxTransformFeedbackStreams=1`、`maxTransformFeedbackBuffers=4`、`transformFeedbackQueries=true`、`transformFeedbackDraw=true`、`transformFeedbackPreservesTriangleFanProvokingVertex=true`）。
   - **实测门禁**：
     - `-O0` Debug（全断言 + `nir_validate`）：`dEQP-VK.transform_feedback.{simple,simple_fast_gpl,simple_optimized_gpl,primitive_restart,fuzz}.*` 总计 **1,238 / 1,238 Pass（0 Fail，0 Warnings）**；
     - `-O3` 默认安装态：`simple` **273/273**、`primitive_restart` **4/4**、`fuzz` **415/415**、`clipping` **71/71** 全过；VVL（`basic_4_512`/`resume_4_512`/`draw_indirect_508`）**0 XFB errors**；`pan-kmod-host` 单元测试 **87/87 OK**；双队列时间戳回归 **64/64 Pass（`failures=0/7`）**。
   - **Zink 实机解锁**：在 Termux:X11（`DISPLAY=:1`）上将 Zink 从 OpenGL 2.1 / GLES 2.0 直接推进至 **OpenGL 3.3（Core + Compatibility，GLSL 3.30）与 OpenGL ES 3.1（GLSL ES 3.10）**；桌面版 `glmark2`（640×480）Score **1,003**（`build` 1,332 FPS / `shading phong` 1,162 FPS），`glmark2-es2` Score **654**，自定义 OpenGL 3.3 Core XFB GPU 读回验证（`GL_TRIANGLE_STRIP` + `GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN`）**PASS**。

### 上一版（`ec4c1374…` / `20261201-4`）已合入的优化与修复

1. **X11 `MAILBOX` 延迟 fence 等待（`de85a1c`）**：在 `wsi_common_x11.c` 中以 `x11_image::needs_fence_wait` 跟踪被替换帧，将 `WaitForFences` 从 `x11_queue_present` 移至 `x11_acquire_next_image`（及 `x11_swapchain_destroy` 兜底排空），恢复 2–3 帧 GPU 流水线深度，`MAILBOX` `pres`/`acq` p50 均降至 **1 µs**，同时维持零竞态与有界 CSG 队列深度。
2. **消除图形帧冗余全量缓存刷洗（`de85a1c`）**：
   - 在 `flush_sync_points()` 之前记录各子队列真实工作掩码 `cmdbuf->state.work_subqueues`，使图形帧中仅同步 `progress_seqno` 寄存器的空 `COMPUTE` 流跳过 `finish_cs` 及 `kbase_csf_encode` 的两次全量 L2+LSC `FLUSH_CACHES` 停顿。
   - 单命令缓冲波次共享一次 `flush_id`；主图形命令缓冲在 `FRAGMENT` 活跃、非 suspended 且未启用 `vertexPipelineStoresAndAtomics` 时，跳过 `VERTEX_TILER` 在片元渲染期间重复执行的 `finish_cs` 无条件 `L2+LSC CLEAN`。
   - **实测收益与门禁**：X11 `MAILBOX` 13 场景 `vkmark`（800×600）从 **`13,915` 提升至 `15,556`（+11.8%）**（`shading cel` +62%、`texture aniso=16` +40%）；全量严格一致性门禁通过。
3. **opt-in `vertexPipelineStoresAndAtomics` 堆预分配（`78fdeb6`）**：当显式开启该 opt-in 特性时将 tiler heap 初始分块提升至 `32`（64 MiB，默认配置保持 `1` 块 / 零额外内存开销），大幅压低中途 `TILER_OOM` 引发的顶点批重试。

---

## 2. 全量实测验收数据（候选 `adf672c6…` / `-O0` `8dc168e7…`）

| 验收维度 | 实测结果 | 备注 |
|---|---|---|
| Meson 单元测试（`-O0` 清洗环境） | 全量 **132 / 132 OK**（含 `pan-kmod-host` **87 / 87 OK**） | 0 Fail / 0 Skip |
| 4 档版本回退（`-O3` & `-O0` 双构建） | **全部 PASS**（1.4 / 1.3 / 1.2 / 1.1 / 1.0） | `inheritedQueries` 1.4=`true`，≤1.3=`false` |
| 双队列时间戳 / Cached BO Oracle | **64 / 64 Pass**，`RANGE_RESULT 0/7`；Cached BO **0 mismatches** | `submit_us_p50=13.00` |
| A–E GPU 像素读回回归 | **1,600 / 1,600（100.0%）Pass** | 0 LAG1 / 0 MIXED / 0 hangs |
| 43 组 Khronos CTS 矩阵 | **10,378 Pass / 0 Fail / 10,329 NSUP** | 含 `oq-all` 434/0、`oq-inherit-cb` 5/0、`oq-concurrent` 2/0；`conformanceVersion=0.0.0.0` |
| 原生 X11 DRI3 缩放 + `oldSwapchain` | `DRI3=raw` **20/20**，`DRI3=std` **20/20** | Termux:X11 `DISPLAY=:1`，5 档动态缩放，GPU/窗口/根窗口像素一致 |
| **600 秒原生 X11 DRI3 长测** | **17,965 帧 GPU 读回 / 18,074 窗口采样全匹配** | `unmatched=0`，`draw_missing=0`，零黑帧 |
| `vkmark` 800×600（Termux:X11 & Headless） | XCB mailbox 7 场景 **18,355**（`cube` 26,527 / `clear` 26,741）、default 13 场景 **17,717**、immediate 7 场景 **1,633**；Headless 7 场景 **17,527** | 安装态默认 ICD 单场景 `cube` 28,660 FPS |
| Mesa Zink（OpenGL 3.3 / GLES 3.1 on Vulkan） | 桌面 OpenGL **3.3（Core + Compat，GLSL 3.30）** & **OpenGL ES 3.1（GLSL ES 3.10）**；窗口化 `glmark2`（640×480）**Score 1,003**（`build` 1,332 FPS），`glmark2-es2` **Score 654**；GL 3.3 Core XFB 与 `glPolygonMode(GL_LINE/GL_POINT)` 读回验证 **PASS** | 安装态默认 ICD 开箱即用，**零 Zink 基础要求缺失告警** |

完整原始日志归档于开发机的
`$WORKSPACE/mesa-port-backups/release/current/logs/acceptance/`，不在本仓库中。

---

## 3. Vulkan 1.1–1.4 能力覆盖矩阵

- **API 版本**：Vulkan **1.4.0**（`53cd67d` / `20261202-13` 安装态实测暴露 **17** 个实例扩展与 **187** 个设备扩展，不构成官方一致性认证）。
- **Vulkan 1.1–1.4 直接提升扩展**：**85 / 86（98.8%）**
  - 实例扩展：**5 / 5**
  - 设备扩展：**80 / 81**（仅缺 `VK_EXT_pipeline_protected_access`［需 TEE 受保护内存，Linux chroot 不可用］）。
- **核心 Feature 默认为 `false` 的 21 项分类**（较上版再减少 3 项：`tessellationShader`、`extendedDynamicState2PatchControlPoints` 与 `extendedDynamicState3TessellationDomainOrigin` 已转正，路线 A 全部收尾）：

| 类别 | 数量 | 项与依据 |
|---|---:|---|
| 硅片硬件确实缺失 | 2 | `textureCompressionBC`（`RAW_TEXTURE_FEATURES_0` BC 位 7–16 全零）、`shaderFloat64`（Valhall 指令表无原生 FP64 算术）。 |
| chroot / 单 GPU 环境不适用 | 3 | `protectedMemory`、`pipelineProtectedAccess`（需 TEE/受保护提交路径）、`bufferDeviceAddressMultiDevice`（单物理 GPU）。 |
| 已知硬件执行行为限制（opt-in） | 1 | `vertexPipelineStoresAndAtomics`（详见 §4）。 |
| 硬件/协议可推进（未实现或未验证） | 15 | `bufferDeviceAddressCaptureReplay`（1，实测当前内核 kbase 1.30 拒绝 `SAME_VA` `mmap(MAP_FIXED_NOREPLACE)`，待查核 `FIXED_VA` 区）、稀疏绑定与驻留（10）、其余光栅项（4：`smoothLines`、`stippled*Lines`×3）。 |

---

## 4. 已知缺口

1. **`vertexPipelineStoresAndAtomics`（已定位硬件根因并优化 opt-in，仍保持默认关闭）**：
   - 真机定位确认主要重复执行根因为渲染中途 `TILER_OOM` 触发 CSF 固件挂起并重试顶点批；在显式开启该 opt-in 特性时预分配 `initial_chunks=32`（64 MiB）后，全量 `dEQP-VK.glsl.atomic_operations.*vert*` 达到 **66/66 Pass（0 Fail）**，全量 `dEQP-VK.memory_model.*.vert*` 从历史 ~100 Fail 提升至 **637/640 Pass（99.5%）**。
   - 进一步将初始分块拉到 `64`（128 MiB）复测 4 轮（288 例）后，仍在 `atomic_atomic.atomicrmw.*.vert` 观察到 1 例 **256 连续顶点**失败（287/288 = 99.65%），说明 Mali-G925 硬件仍存在极低概率的 256 顶点组抢占/重试边界，无法通过纯软件堆预分配做到 100% 保证。与闭源 r49p1、上游 PanVK 保持一致：**默认关闭，保留 `PANVK_KBASE_EXPERIMENT=vertexPipelineStoresAndAtomics` opt-in**。
2. **Zink OpenGL/GLES 版本达成**：当前 Zink 在默认安装态已完整解锁 **OpenGL 4.6（Core + Compatibility，GLSL 4.60）与 OpenGL ES 3.2（GLSL ES 3.20）**，基础 Zink 要求零缺失告警，路线 A（`geometryShader` + `tessellationShader`）全部收尾。
3. **其余追踪项与持久化顺序待办**：Stage B 历史记录的 `helperInvocation` 边缘问题、SPIR-V 巨常量编译耗时、ASTC 3D 原生块（硬件位可见但 Vulkan 3D 块用例当前仍 NSUP），以及 **Anland 真机 APK 端到端实测、后续 1→6 顺序推进与 Mesa 上游增量对比清单**，均持久化登记于 [ROADMAP.md](ROADMAP.md)（跨会话不得遗忘）。
