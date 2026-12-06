[English](README.md) | [简体中文](README.zh-CN.md) | [分支拓扑](BRANCHES.md) | [架构与参数](ARCHITECTURE.md) | [开发与CI](DEVELOPMENT.md) | [状态与数据](STATUS.md) | [路线图](ROADMAP.md) | [许可证](LICENSING.md)

# PanVK kbase 持久化顺序路线图与上游对比清单（2026-12-06）

> **交接硬规则**：本项目按严格顺序推进，**任何跨会话交接都不得遗漏本文件内未标 `[DONE]` 的事项**；每完成一项须在此更新状态与实测数据，并同步到 [STATUS.md](STATUS.md)。

---

## 一、严格顺序路线图（继承自会话 `8b9ba5c9` 并持续更新）

| 顺序 | 事项 | 当前状态 | 已完成部分 | 尚未完成 / 必须补齐的残留项 |
|---:|---|---|---|---|
| **1** | **Anland 真机接入 + Wayland 零拷贝闭环** | **真机端到端零拷贝已点亮（用户决定暂缓桌面合成器，先全力打磨 X11 与驱动性能）** | ① 驱动侧 `VK_KHR_wayland_surface` + `VK_EXT_image_drm_format_modifier` + DRM-less EGL `kopper` 零拷贝 + KCPU `sync_file` 已全绿；② 在 `Alhkxsj/anland@feat/mtk-mali-kbase`（`f18ba72`）落地零高通侵入的天玑/Mali-kbase 支持，GitHub Actions 编出 `anland-v5.apk`、`display_daemon` 及 DRM-less KWin 6.3.6 `.deb` 归档；③ 真机点亮 122.1 FPS 零拷贝链路 | **后续按需收尾**：① 将 `Alhkxsj/anland@feat/mtk-mali-kbase` 提交 PR 合入 Anland 主线；② 后续重启 Anland 桌面时再接回 KWin 合成器与缩放/旋转重连验证 |
| **2** | **Zink + PanVK / Compute 帧率与带宽压榨** | **里程碑突破（`20261205-2` KRAID + `dimensity-9300` 3 笔新优化 + Zink 惰性重排已全部落地）** | 上游 58 笔 + `20261203-5` + `20261205-1` + **`20261205-2` + Zink `88d41428…`**：① 合入 `dimensity-9300` 最新 3 笔（`cntvct_el0` + `4× ISB`、X11 WSI `IMMEDIATE` 合并与 6 缓冲、Valhall 64-bit split 块内去重）；② 正式内置 **KRAID** Rust Valhall 编译器（云端 arm64 CI `-O3`/`-O0` 双档全绿，`effect2d:edge/blur +8.4% ~ +9.9%`）；③ 修复 `panvk_kbase_dvfs` 进程退出析构恢复；④ 根治 Zink 非 renderpass 场景多余 `reordered_cmdbuf` 全局排空重屏障（VVL 0 错）。实机 10×/5× 纪录：**X11 `vkmark xcb` 6 场景中位 `22,643.5`（峰值 `22,829`）/ 全 11 场景中位 `20,787.0`（峰值 `21,099`）**、**X11 Zink `glmark2` 中位 `13,864.0`（峰值 `13,942`，+40.4%）**、**X11 Zink `glmark2-es2` 中位 `14,029.0`（峰值 `14,059`）** | **后续按需推进**：① 结合冷机 Geekbench 6 复测结果评估 Compute 进一步优化；② 若需继续冲刺 X11/游戏帧率，针对具体重负载（DXVK/Wine/模拟器）做针对性剖析 |
| **3** | **真实重负载兼容与性能（DXVK / Wine / 模拟器 / 桌面 GL）+ BC1–BC7 透明软解** | **BC1–BC7 GPU 软解已完成 `[DONE]`（待实测 DXVK / Wine 等应用负载）** | ① Vulkan 1.4（85/86 提升扩展）+ OpenGL 4.6 / GLES 3.2 已就绪；② **`20261203-4` 落地纯 GPU Compute 双平面 BC1–BC7（S3TC / RGTC / BPTC）透明解码**：正式开启 `textureCompressionBC = true` 并解锁 Zink OpenGL 4.6 `GL_EXT_texture_compression_s3tc` / `GL_ARB_texture_compression_rgtc` / `GL_ARB_texture_compression_bptc`，`-O3`/`-O0` 双构建 **898/898 项 Khronos CTS BC 用例 0 Fail**（1D/2D/3D、POT/NPOT、mip1、`image_view`、`texel_view_compatible`、`copy_and_blit`、`blit_image`）+ 实机 Zink BC 上传采样回读 4/4 PASS | **后续**：按需实测 DXVK / Box64+Wine / 模拟器 / Blender 等真实桌面与 PC 游戏重负载 |
| **4** | **光栅化剩余 4 项核心特性** | **跳过（硬件不支持）** | 非实心多边形、`rectangularLines`、`bresenhamLines`、`shaderClipDistance`、`shaderCullDistance`、`multiViewport`、`geometryShader`、`tessellationShader` 已全绿 | 经核查 `src/panfrost/genxml/v13.xml`，Mali-G925（Valhall v13）硬件无 `stipple` 点画寄存器，也无原生平滑线光栅器（`DCD Flags 0` 仅含 `Aligned line-ends` 供 Bresenham/Rectangular 使用；Gallium `GL_LINE_SMOOTH` 系 `16× MSAA` + 着色器覆盖率模拟），按“仅做硬件支持”原则跳过 `smoothLines` 与 `stippled*Lines`×3 |
| **5** | **`bufferDeviceAddressCaptureReplay` / `descriptorBufferCaptureReplay` / `EXT_map_memory_placed`** | **跳过（内核不支持）** | — | 实机探针直调 MTK kbase 1.30 `KBASE_IOCTL_MEM_ALLOC_EX`：flags bit `22..31`（含 `BASE_MEM_FIXED` / `BASE_MEM_FIXABLE`）全部返回 `EINVAL`/`ENOMEM`，内核不开放固定 GPU VA 区间，按硬件/内核边界跳过 |
| **6** | **Sparse Binding / Residency（10 项核心特性 + 3 项稀疏原子）** | **跳过（内核不支持）** | — | 实机探针直调 MTK kbase 1.30：`KBASE_IOCTL_MEM_ALIAS` 拒绝 0-handle 稀疏空洞（`ENOMEM`），`MEM_COMMIT` 仅支持连续线性页扩缩（`4→16→0`），内核不开放 64 KiB 离散页表重映射，按内核边界跳过 |
| **7** | **硬件原生补齐 Batch 1（Multiview GS/TES + PatchList Restart + EDS3 Neg1to1 + DeviceClock + PresentTiming）** | **已完成 `[DONE]`（`20261205-3`）** | ① `multiviewGeometryShader` + `multiviewTessellationShader`（Vulkan 1.1 核心，单视图经 `VARYING_SLOT_LAYER = view_idx` 硬件路由）：`-O0`/`-O3`/`KRAID-all` CTS **72/72 + 24/24** 0 Fail；② `primitiveTopologyPatchListRestart`（`tess_helper.cl` GPU 索引压实）：**17/17** 0 Fail；③ `extendedDynamicState3DepthClipNegativeOneToOne`：`depth_clip_control` **60/60** + `extended_dynamic_state.*negative_one_to_one*` **23/23** 0 Fail；④ `shaderDeviceClock`（`props->timestamp_device_coherent`）：**12/12** 0 Fail；⑤ `VK_EXT_present_timing`（rev 3）+ `VK_EXT_hdr_metadata`（rev 3）；已通过云端 KRAID CI（Run `47487215449`）并装机锁定 `20261205-3`（`76878b2b…`，`Device Extensions = 189`） | 无（已全部收尾并同步 [STATUS.md](STATUS.md)） |
| **8** | **硬件原生补齐 Batch 2（ASTC 3D + 原生 VRS + 健壮性/多流）** | **已完成 `[DONE]`（`20261205-4`）** | ① **原生 ASTC 3D（`VK_EXT_texture_compression_astc_3d`）**：补齐全部 30 种 LDR/sRGB/HDR `3x3x3..6x6x6` 格式与 3D 块布局/拷贝，`-O0`/`-O3`/`KRAID-all` CTS `blit_image` **280/280**、`sampler` **186/186**、`sampling` **57/57**、`image_view` **27/27** 0 Fail；② **原生硬件 VRS（`VK_KHR_fragment_shading_rate`）**：修复 `v11..v14.xml` `VRS Image Plane shr(5)`、打通 `FRAMEBUFFER.PARAMETERS` / `PRIMITIVE_FLAGS_2` / `DCD_FLAGS_0` 与 Bifrost + KRAID `R58[11:8]` 读取及 `gl_FragCoord` 中心偏移，暴露 Mali-G925 实机 7 档原生速率（`maxFragmentSizeAspectRatio=2`、`4x2`/`2x4`/`4x4` 限 1× MSAA、U-interleaved `R8_UINT` 附件），`-O0`/`-O3`/`KRAID-all` 438+ 用例 0 Fail；③ **`robustImageAccess2` + `cooperativeMatrixRobustBufferAccess`**：`image_robustness` **3,464/3,464** + `robustness2` **1,080+/1,080+** 0 Fail；④ **`geometryStreams`（4 流 GS/XFB + 索引查询）+ `extendedDynamicState3RasterizationStream`**：`simple_optimized_gpl.*stream*` **592/592**、`fuzz` **830/830**、`EDS3 rasterization_stream` **61/61** 0 Fail；云端 KRAID CI（Run `47507994482`）并装机锁定 `20261205-4`（`09e70191…`，`Device Extensions = 191`） | 无（已全部收尾并同步 [STATUS.md](STATUS.md)） |
| **9** | **硬件原生补齐 Batch 3（纯 GPU 光线追踪：`AS` + `ray_query` + `position_fetch`）** | **已完成 `[DONE]`（`20261205-5`）** | ① **100% GPU Compute BVH + GPU Shader 光线追踪**（零 CPU 回退，同时兼容 Bifrost 与 KRAID）：正式启用 `VK_KHR_deferred_host_operations`（rev 4）、`VK_KHR_acceleration_structure`（rev 13）、`VK_KHR_ray_query`（rev 1）、`VK_KHR_ray_tracing_position_fetch`（rev 1），`Device Extensions` 增至 **`195`**；② 接入 Mesa `vk_acceleration_structure` GPU LBVH 管线与 PanVK GPU `encode`/`copy` 着色器（`COPY`/`COMPACT`/`SERIALIZE`/`DESERIALIZE` + CSF 属性查询 + `unaligned_invocations_x` 非对齐计算派发下沉），并修复上游 `morton_sort.comp` `merge_shared_kv_list()` 越界读 `shared_kvs[512]` 导致的 Mali WLS Level-3 MMU 缺页；③ 纯 GPU NIR `ray_query` 下沉（32 槽环形短栈 + `parent` 指针下溢重启 + 水密 Woop 三角形求交 + 位置提取）与全链路 AS 描述符支持（常规/Push/UAB/模板/拷贝/`descriptor_buffer`/非均匀数组）；④ 本地 `-O0` 全断言 **678/678** + 装机态 **`PAN_USE_KRAID=all` 730/730**（16s）+ 默认 Bifrost **102/102** Khronos Vulkan RT/AS/描述符缓冲 CTS 全部 0 Fail，云端 KRAID CI（Run `47525409789`）并装机锁定 `20261205-5`（`2c734df4…`，`5d79d9b`） | 无（已全部收尾并同步 [STATUS.md](STATUS.md)；若后续需 `VK_KHR_ray_tracing_pipeline` 或 Valhall 原生 RTU 指令加速可单开后续专项） |

### 伴随追踪的已知缺口（与 [STATUS.md §4](STATUS.md) 同步）

- [x] `helperInvocation` 边缘问题：`763ae2af` / `4be8828e` 已于 `1415459` 回迁，`dEQP-VK.draw.renderpass.shader_invocation.*` **3/3 Pass**（如遇新边缘用例再复查）
- [x] SPIR-V 巨常量编译耗时：已在 `20261203-5` 于 `panvk_preprocess_nir()` 中 `copy_prop_vars` 之前增加 `nir_lower_var_copies` + `nir_opt_large_constants(256B)` 解决
- [x] ASTC 3D 原生块（已于 `20261205-4` 全部 30 种 LDR/sRGB/HDR 3D 格式硬件原生打通，`blit_image` 280/280 + `sampler` 186/186 0 Fail）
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
