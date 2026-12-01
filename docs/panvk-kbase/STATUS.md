# PanVK kbase 当前状态、验收数据与能力矩阵（2026-12-01）

## 1. 当前交付身份

| 项目 | 当前值 |
|---|---|
| 系统安装包 | `mesa-panvk-kbase 26.3.0~devel+kbase20261201-4`（`arm64`，`Maintainer: Alhkxsj`，`Status: hold ok installed`） |
| APT 防覆盖锁定 | `apt-mark hold mesa-panvk-kbase` + `/etc/apt/preferences.d/99-pin-panvk-kbase`（本包 `1001`，上游 `mesa-vulkan-drivers` `-1`） |
| 当前 Pin（`-O3` 性能版） | `ec4c1374b8b787b4d4a22da764735d3b897d70481767084810e9d2a6ecf34f14`（20,690,768 bytes，对应本地提交 `78fdeb6`） |
| 同期调试版（`-O0`） | `1c2c36e387f276a594d3d7212cae14614bd01c45da63432c1cfcf231da9abd4e` |
| 首代冻结件（永不覆盖） | `f111a22abf1886749ddfa12c807df958e72dbf41553c2711d105ab41499a0895`（`../mesa-port-backups/release/frozen/`） |
| 替换链 | `f111a22a…` → `43fc363c…` → `53fb2930…` → `cb34e2ea…` → `4f983d2f…` → `adf672c6…` → `8c092512…` → `142f870f…` → **`ec4c1374…`（现行）** |
| 系统运行库 / ICD | `/usr/lib/aarch64-linux-gnu/libvulkan_panfrost_kbase.so` · `/usr/share/vulkan/icd.d/panfrost_kbase_icd.aarch64.json` |

### 相对上一版（`8c092512…` / `-2`）的核心增量

1. **X11 `MAILBOX` 延迟 fence 等待（`de85a1c`）**：在 `wsi_common_x11.c` 中以 `x11_image::needs_fence_wait` 跟踪被替换帧，将 `WaitForFences` 从 `x11_queue_present` 移至 `x11_acquire_next_image`（及 `x11_swapchain_destroy` 兜底排空），恢复 2–3 帧 GPU 流水线深度，`MAILBOX` `pres`/`acq` p50 均降至 **1 µs**，同时维持零竞态与有界 CSG 队列深度。
2. **消除图形帧冗余全量缓存刷洗（`de85a1c`）**：
   - 在 `flush_sync_points()` 之前记录各子队列真实工作掩码 `cmdbuf->state.work_subqueues`，使图形帧中仅同步 `progress_seqno` 寄存器的空 `COMPUTE` 流跳过 `finish_cs` 及 `kbase_csf_encode` 的两次全量 L2+LSC `FLUSH_CACHES` 停顿。
   - 单命令缓冲波次共享一次 `flush_id`；主图形命令缓冲在 `FRAGMENT` 活跃、非 suspended 且未启用 `vertexPipelineStoresAndAtomics` 时，跳过 `VERTEX_TILER` 在片元渲染期间重复执行的 `finish_cs` 无条件 `L2+LSC CLEAN`。
   - **实测收益与门禁**：X11 `MAILBOX` 13 场景 `vkmark`（800×600）从 **`13,915` 提升至 `15,556`（+11.8%）**（`shading cel` +62%、`texture aniso=16` +40%）；全量严格一致性门禁通过（双队列时间戳 `64/64`、Cached BO Oracle `mismatches=0`、A–E 像素回读 `1,600/1,600` 0 LAG1、CTS `vmm-dev`/`event`/`timestamp`/`oq-*` 0 Fail、`device-leak`/`swapchain-leak` 0 泄漏、`-O0` 0 断言、VVL `0 errors / 0 warnings`、30s 原生 X11 DRI3 `905/905 matched`）。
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
| Mesa Zink（OpenGL ES 2.0 on Vulkan） | 窗口化 `glmark2-es2`（640×360，Termux:X11）**Score 672**（默认安装态 `build` 780 FPS）；离屏 640×480 **Score 543** | 已清理残留 `99_libhybris.json`，`eglinfo`/`glmark2-es2` 开箱无崩 |

完整原始日志归档于 `../mesa-port-backups/release/current/logs/acceptance/`。

---

## 3. Vulkan 1.1–1.4 能力覆盖矩阵

- **API 版本**：Vulkan **1.4.0**（原生 WSI 模式暴露 **184** 个设备扩展；不构成官方一致性认证）。
- **Vulkan 1.1–1.4 直接提升扩展**：**84 / 86（97.7%）**
  - 实例扩展：**5 / 5**
  - 设备扩展：**79 / 81**（仅缺 `VK_EXT_shader_viewport_index_layer`［硬件具备，待接多视口索引］与 `VK_EXT_pipeline_protected_access`［需 TEE 受保护内存，Linux chroot 不可用］）。
- **核心 Feature 默认为 `false` 的 36 项分类**（较上版减少 1 项：`inheritedQueries` 已转正）：

| 类别 | 数量 | 项与依据 |
|---|---:|---|
| 硅片硬件确实缺失 | 2 | `textureCompressionBC`（`RAW_TEXTURE_FEATURES_0` BC 位 7–16 全零）、`shaderFloat64`（Valhall 指令表无原生 FP64 算术）。 |
| chroot / 单 GPU 环境不适用 | 3 | `protectedMemory`、`pipelineProtectedAccess`（需 TEE/受保护提交路径）、`bufferDeviceAddressMultiDevice`（单物理 GPU）。 |
| 已知硬件执行行为限制（opt-in） | 1 | `vertexPipelineStoresAndAtomics`（详见 §4）。 |
| 硬件/协议可推进（未实现或未验证） | 30 | 含 `geometryShader` / `tessellationShader` 及 3 项关联特性（5）、`shaderOutputViewportIndex` / `multiViewport`（2）、`bufferDeviceAddressCaptureReplay`（1，缺 `BASE_MEM_FIXED` 固定 VA 接线）、稀疏绑定与驻留（10）、其余光栅/着色项（12：`fillModeNonSolid`、`depthBounds`、`pipelineStatisticsQuery`、`shaderStorageImageMultisample`、`shaderClipDistance`、`shaderCullDistance`、`shaderResourceMinLod`、`variableMultisampleRate`、`smoothLines`、`stippled*Lines`×3）。 |

---

## 4. 已知缺口与诚实说明

1. **`vertexPipelineStoresAndAtomics`（已定位硬件根因并优化 opt-in，仍保持默认关闭）**：
   - 真机定位确认主要重复执行根因为渲染中途 `TILER_OOM` 触发 CSF 固件挂起并重试顶点批；在显式开启该 opt-in 特性时预分配 `initial_chunks=32`（64 MiB）后，全量 `dEQP-VK.glsl.atomic_operations.*vert*` 达到 **66/66 Pass（0 Fail）**，全量 `dEQP-VK.memory_model.*.vert*` 从历史 ~100 Fail 提升至 **637/640 Pass（99.5%）**。
   - 进一步将初始分块拉到 `64`（128 MiB）复测 4 轮（288 例）后，仍在 `atomic_atomic.atomicrmw.*.vert` 观察到 1 例 **256 连续顶点**失败（287/288 = 99.65%），说明 Mali-G925 硬件仍存在极低概率的 256 顶点组抢占/重试边界，无法通过纯软件堆预分配做到 100% 保证。与闭源 r49p1、上游 PanVK 保持一致：**默认关闭，保留 `PANVK_KBASE_EXPERIMENT=vertexPipelineStoresAndAtomics` opt-in**。
2. **Zink OpenGL/GLES 版本上限**：当前 Zink 在 PanVK 上暴露 GLES 2.0 / GL 2.1（可稳定运行 `glmark2-es2`），若未来需要提升至 GL 3.0 / GLES 3.0，首要门控扩展为 `VK_EXT_transform_feedback`；更高版本另需 `geometryShader`、`tessellationShader`、`fillModeNonSolid`、`shaderClipDistance`、`multiViewport`。
3. **其余追踪项**：Stage B 历史记录的 `helperInvocation` 边缘问题、SPIR-V 巨常量编译耗时，以及 ASTC 3D 原生块（硬件位可见但 Vulkan 3D 块用例当前仍 NSUP）。
