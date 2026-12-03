# PanVK kbase 持久化顺序路线图与上游对比清单（2026-12-03）

> **交接硬规则**：本项目按严格顺序推进，**任何跨会话交接都不得遗漏本文件内未标 `[DONE]` 的事项**；每完成一项须在此更新状态与实测数据，并同步到 [STATUS.md](STATUS.md)。

---

## 一、严格顺序路线图（继承自会话 `8b9ba5c9` 并持续更新）

| 顺序 | 事项 | 当前状态 | 已完成部分 | 尚未完成 / 必须补齐的残留项 |
|---:|---|---|---|---|
| **1** | **Anland 真机接入 + Wayland 零拷贝闭环** | **真机端到端零拷贝已点亮（待按需补全完整桌面合成器 & 合入上游 PR）** | ① 驱动侧 `VK_KHR_wayland_surface` + `VK_EXT_image_drm_format_modifier` + DRM-less EGL `kopper` 零拷贝 + KCPU `sync_file` 已全绿；② 在 `Alhkxsj/anland@feat/mtk-mali-kbase`（`f18ba72`）落地零高通侵入的天玑/Mali-kbase 支持（单 fd 高通零 `readlink` 直通 + 多 fd `st_size` 甄别跳过 `gralloc_extra` + 120 FPS `pixel_fd_slot` 缓存 + 去 `GSK_RENDERER=cairo` 软渲染的 `mali.sh` + 40 项单测），GitHub Actions Run `46990968338` 一次编出 `anland-v5.apk`（`f9763173…`）与 `display_daemon`（`ad1e4d85…`）；③ **天玑 9400 / Mali-G925 真机实测点亮**：`numFds=3` 5×`1272×2800`（`14,336,000` B）dma-buf 全命中 `cached pixel_fd_slot=1`，全部导入 PanVK/Zink `SURFACELESS_MESA` FBO 并每帧导出 `EGL_ANDROID_native_fence_sync`（`449/449`），GPU 读回 `RGBA=(242,229,38,255)` 精确匹配，Android `SurfaceView`/`FramebufferSurface` 稳锁 **122.1 FPS**（`queue_fail=0`、`completion_to_queue_us avg=493 µs`） | **后续可选收尾**：① 将 `Alhkxsj/anland@feat/mtk-mali-kbase` 提交 PR 合入 Anland 主线；② 按需构建安装带 Anland 后端的完整桌面合成器（KWin/Mutter）实测全桌面 + 窗口缩放/旋转重连 |
| **2** | **Zink + PanVK / Compute 帧率与带宽压榨** | **进行中（上游 58 笔 + `20261203-5` 9 项深度优化已落地）** | Wayland 零拷贝 `8,737–12,635 FPS`；Termux:X11 Zink `glmark2` **778 → 8,025**、`glmark2-es2` **575 → 7,613**；修复 G925 `num_registers_per_core` + 天玑 9400 SLC (`group 6`, 命中率 `28 → 5,397`) + 驱动内部 ACE-Lite + 上游 P0/P1/3A/3B 全套（58 笔）+ **`20261203-5` 性能包**（Valhall 输入消息延迟隐藏、CSF 分阶段描述符与 VB dirty 精简、无 FS 免重发、描述符池 O(1) hint、Preload 免排空、LogicOp FPK、巨常量提前下沉、设备级命令缓冲 Slab 缓存；`cache-submit-bench` 提交延迟 **5.31 → 2.38 µs**、`vkmark headless` `texture` **22,669** / `phong` **11,012** / `blur` **10,358** / `cube` **29,280**、`-O0` CTS 10,681/10,681 0 Fail）；Geekbench 6 Vulkan Compute **13,364 → 15,195** | **必须补齐**：① 若需继续逼近闭源 25,913，深入分析 Valhall `ls` 周期瓶颈、cmdbuf WLS 复用与 shader ISA 调优；② 在真机 Anland 跑通后复测真实桌面与 Zink `glmark2` 满载分数 |
| **3** | **真实重负载兼容与性能（DXVK / Wine / 模拟器 / 桌面 GL）+ BC1–BC7 透明软解** | **BC1–BC7 GPU 软解已完成 `[DONE]`（待实测 DXVK / Wine 等应用负载）** | ① Vulkan 1.4（85/86 提升扩展）+ OpenGL 4.6 / GLES 3.2 已就绪；② **`20261203-4` 落地纯 GPU Compute 双平面 BC1–BC7（S3TC / RGTC / BPTC）透明解码**：正式开启 `textureCompressionBC = true` 并解锁 Zink OpenGL 4.6 `GL_EXT_texture_compression_s3tc` / `GL_ARB_texture_compression_rgtc` / `GL_ARB_texture_compression_bptc`，`-O3`/`-O0` 双构建 **898/898 项 Khronos CTS BC 用例 0 Fail**（1D/2D/3D、POT/NPOT、mip1、`image_view`、`texel_view_compatible`、`copy_and_blit`、`blit_image`）+ 实机 Zink BC 上传采样回读 4/4 PASS | **后续**：按需实测 DXVK / Box64+Wine / 模拟器 / Blender 等真实桌面与 PC 游戏重负载 |
| **4** | **光栅化剩余 4 项核心特性** | **待启动** | 非实心多边形、`shaderClipDistance`、`shaderCullDistance`、`multiViewport`、`geometryShader`、`tessellationShader` 已全绿 | 补齐 `smoothLines` 与 `stippled*Lines`×3（当前剩余 15 项可推进核心特性中最易收口部分） |
| **5** | **`bufferDeviceAddressCaptureReplay`** | **待启动** | 已确认 MTK kbase 1.30 拒绝 `SAME_VA` `mmap(MAP_FIXED_NOREPLACE)` | 查核 MTK kbase 1.30 `FIXED_VA` 区间是否放行；若内核支持则实现固定 GPU VA 复现（服务 RenderDoc 等抓帧回放） |
| **6** | **Sparse Binding / Residency（10 项核心特性）** | **待启动（低优先级）** | — | 先调研 MTK kbase 1.30 是否开放稀疏页表/局部绑定 ioctl，仅在内核具备真实硬件页表能力时推进 |

### 伴随追踪的已知缺口（与 [STATUS.md §4](STATUS.md) 同步）

- [x] `helperInvocation` 边缘问题：`763ae2af` / `4be8828e` 已于 `1415459` 回迁，`dEQP-VK.draw.renderpass.shader_invocation.*` **3/3 Pass**（如遇新边缘用例再复查）
- [x] SPIR-V 巨常量编译耗时：已在 `20261203-5` 于 `panvk_preprocess_nir()` 中 `copy_prop_vars` 之前增加 `nir_lower_var_copies` + `nir_opt_large_constants(256B)` 解决
- [ ] ASTC 3D 原生块（硬件位可见，Vulkan 3D 块用例当前 NSUP）
- [ ] `vertexPipelineStoresAndAtomics`（确认 Mali-G925 256 连续顶点组硬件重试边界，与闭源及上游保持默认关闭 + opt-in）

---

## 二、Mesa 上游增量对比与借鉴清单（2026-10-14 → 2026-12-02）

- **我们的上游分叉基线**：`e54b94fd`（2026-10-14，Mesa `26.3.0-devel`）
- **上游最新快照**：`be9c2e25`（2026-12-02，约 1.5 个月增量：`src/panfrost/` 237 笔、Zink ~45 笔、WSI/EGL ~45 笔）

### A. 我们已领先上游的能力（无需照搬，注意合并冲突）

1. **`mali_kbase` CSF 完整用户态后端 + 天玑 9400 SLC (`group 6`) + 驱动内部 ACE-Lite**（上游仅支持 DRM `panthor`）。
2. **默认开启的完整 `geometryShader` + `tessellationShader` + GS/TES XFB + `multiViewport` + `shaderCullDistance` + `fillModeNonSolid`**（上游于 11-17 刚合入 `abb197d7`，GS 仍隐藏在 driconf 后面，尚未落地我们这套已通过 534/534 CTS 的 Tessellation）。
3. **DRM-less Wayland / X11 EGL `kopper` 零拷贝与 X11 `kopper` 几何查询缓存**（解决无 DRM render node 环境下的 Zink 零拷贝与 Termux:X11 吞吐）。

### B. 极高收益 — 已全部回迁并验收通过 `[DONE]`（`20261203-3`：`a9de461` + `1415459`）

| 优先级 | 上游提交 | 日期 | 内容与实测/预期收益 | 改动规模 |
|---:|---|---|---|---|
| **P0** | `a0d59380` `pan: Remove workgroup limits from the max_threads computation` | 2026-12-01 | 去掉 `pan_compute_max_thread_count()` 中错误的 `max_threads_per_wg`（1024）截断，恢复 Valhall 真实核级线程占用率（2048），**上游实测 Compute 吞吐直接暴涨 +32% ~ +46.6%**（`fp16-vec4` +46.58%、`fp32-vec4` +43.42%、`int8-dotprod` +38.02%），直击 Geekbench 6 Compute 差距 | 极小（6 文件，+17/-12 行） |
| **P0** | `1fe05a79` `pan/bi: Run CSE before load_store_vectorize` | 2026-11-17 | 在 `opt_load_store_vectorize` 前跑 CSE，把被拆散的 16 个标量 `@load_ubo` 合并回 4 条 `32x4` 向量化加载，直击 Geekbench 6 Compute 的 **`ls` 周期瓶颈** | 极小（1 文件，+6 行） |
| **P0** | `aa0c6515` `pan/bi: Rewrite small-constants and power-of-two fpows into fmul chains` | 2026-11-17 | 将小常量/2的幂次 `fpow` 展开为 `fmul` 链，shader-db 实测 SFU -28.05%、CVT -19.22%、0 hurt | 极小（1 文件，+22 行） |
| **P1** | `44989e5a` + `b26645ea` `zink: enable subgroups even if shaderFloat64 is not exposed` | 2026-10-31 | Mali-G925 无原生 FP64，之前 Zink 因此屏蔽了 OpenGL subgroups；引入后可解锁 `GL_KHR_shader_subgroup`（并修复 shuffle 操作数符号） | 极小 |
| **P1** | `608a6321` + `23f2d102` + `0e9e1086` + `c1997d08` + `c2179435`（Zink 热路径与 kopper 修复） | 2026-10-30 ~ 11-18 | 合并 flush 内存屏障为单次调用、修复 suballocated BO 按整块 slab 计入 batch 压力导致的提前 flush、修复 `kopper` 交换链尺寸/过期索引与单采样无效 resolve | 小 |
| **P1** | `763ae2af` + `4be8828e` `bi_helper_invocations.c` OOB 修复 | 2026-11-30 | 修复 `bi_helper_invocations.c` 非 SSA 源/目的越界读写 bitset，直接呼应我们 Stage B 遗留的 `helperInvocation` 追踪项 | 极小（+8/-5 行） |
| **P1** | `141f953e` + `0a65740a` + `75217eab` + `c1584b1b` + `d1f8f92f`（CSF Tiler OOM FBD 保护） | 2026-11-10 ~ 11-27 | 修复 Tiler OOM 覆写普通 FBD 导致非 simultaneous cmdbuf 重提交 GPU 缺页，补齐 `copy_fbd` 后缺失 flush 与 VRS/multiview 复制 | 中小（~60 行） |
| **P1** | `681b4df9` `panfrost: round up AFBC superblock payload sizes to 128 bytes` | 2026-11-29 | 修复 10-bit YUV 等格式 AFBC superblock payload 未按 128 字节对齐问题（利好 Anland/媒体解码零拷贝） | 小 |
| **P1** | `76419839` `panvk: Increase maxUniformBufferRange for v9+` | 2026-11-05 | Valhall v9+ `maxUniformBufferRange` 从 1 MiB 提升至 **2 GiB**（显著改善 DXVK / 大 UBO 应用兼容） | 极小（+8/-3 行） |
| **P1** | `9c988b2d` + `e3b2cefc` + `ea40598a` + `555d65ac` + `bf472102` + `13ebbc00` | 2026-11-02 ~ 11-27 | 一组小而精的编译器/正确性补丁：FP16 `write_imageh`、8-bit extract、Valhall swizzle 越界读、可变工作组 `load_num_subgroups`、屏障去 helper、空 texel buffer 除零 | 极小 |

### C. 第 3 梯队高价值特性 — 除 `kraid` 外已全部回迁并验收通过 `[DONE]`（`20261203-3`：`482a343` + `04f1d8c` + `0420d14`）

| 上游系列 | 日期 | 价值评估 |
|---|---|---|
| `e233d9a0` + `19494292` + `dd2a0b5b` 等：**`VK_EXT_descriptor_buffer` + 紧密 CombinedImageSampler / IUB 打包** | 2026-11-24 ~ 11-27 | 对未来 **Zink / DXVK / VKD3D** 降低描述符更新 CPU 开销非常有用（但涉及描述符布局重构，需整组同步） |
| `4be9918e..4bc43557`：**宽 FP16 Cooperative Matrix (`MMUL.v2f16`)** | 2026-12-02 | 对 Vulkan 矩阵/AI 推理负载（llama.cpp Vulkan 等）有显著加成 |
| `8a971b01` + `ce1d8992`：**v9–v13 硬件打包 YUV422 采样** | 2026-10-23 | 利好视频播放器/Anland 硬件视频零拷贝 |
| `3b4bc36e` + `c5b7cb79` + `cce5fbbd` + `2016921b` + `f2f42046`：**WSI X11/Wayland 稳定性与内存泄漏修复** | 2026-10-20 ~ 11-09 | `wsi_common_x11` 空指针保护、独立 Present 事件连接、复用 pixmap IdleNotify、Wayland dmabuf feedback 泄漏、surfaceless 无效 fd 保护 |
| **`kraid`（Rust 版新一代 Valhall 编译器）** | 持续演进 | 上游正加速迭代（11 月仍在大量修 RA/FAU/legalize/function，尚非默认替代 Bifrost）；保持观望，暂不急于切入 |
