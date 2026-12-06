[English](STATUS.md) | [简体中文](STATUS.zh-CN.md) | [首页](README.zh-CN.md) | [分支](BRANCHES.zh-CN.md) | [架构与参数](ARCHITECTURE.zh-CN.md) | [开发与CI](DEVELOPMENT.zh-CN.md) | [状态与数据](STATUS.zh-CN.md) | [更新日志](CHANGELOG.zh-CN.md) | [路线图](ROADMAP.zh-CN.md) | [许可证](LICENSING.md)

# 当前状态、实测数据与特性覆盖

历史版本的详细改动日志与完整 SHA-256 替换链已移至 [CHANGELOG.md](CHANGELOG.zh-CN.md)。本页只保留当前装机版本、`main` HEAD 增量、关键实测指标与 Vulkan 1.4 能力矩阵。

---

## 1. 当前版本状态

### 1.1 系统已安装版本（`20261207-1`）

| 项目 | 当前值 |
|---|---|
| Debian 安装包 | `mesa-panvk-kbase 26.3.0~devel+kbase20261207-1`（`arm64`，`hold ok installed`，CI Run `47692964589`） |
| APT 防覆盖锁定 | `apt-mark hold mesa-panvk-kbase` + `/etc/apt/preferences.d/99-pin-panvk-kbase` |
| 性能版驱动（`-O3` + KRAID） | `25ff13ae7ecddcbe7f2b5fa5e0d2b4cb87fb130c4f5d1c9d2a530dfeab5bc173`（39,096,968 B） |
| 调试版驱动（`-O0` + KRAID） | `58b92fc896d4be8b74acae151032c1c19c30116c7cf8c530a4a34a4911ace071`（182,895,968 B） |
| 功耗仲裁器（`panvk-kbase-powerd`） | `0a36c3bed00a0f4f5b2e2aac17bf23f02167070c85144d76320bf6193e94279f`（89,368 B，仅依赖 `libc.so.6`） |
| 同期 Zink / EGL / GLX（`-O3`） | `libgallium-26.3.0-devel.so`（`e60d2430…`，含板块 A UMA BO shadowing 与板块 B EDS3/GPL/optimal_keys）、`libEGL_mesa.so.0.0.0`（`57e5182c…`）、`libGLX_mesa.so.0.0.0`（`3427bc13…`）、`dri/libdril_dri.so`（`44efc5a9…`） |
| 首代冻结件（不覆盖） | `f111a22abf1886749ddfa12c807df958e72dbf41553c2711d105ab41499a0895`（`$WORKSPACE/mesa-port-backups/release/frozen/`） |

### 1.2 相对 `20261206-9` 的新增内容（已随 `20261207-1` 发布）

在 `20261206-9` 之后，`main` 新增了 3 组已通过真机与 CTS 验收的提交：

1. **Draw / Dispatch 热路径与 Compute WLS 复用（`6a49367`）**：`CmdPushConstants2KHR` 字节比较早退、重复管线/描述符绑定跳过、Compute WLS 小尺寸复用。
2. **KRAID Valhall 编译器优化（`2b229dd`）**：补齐 Valhall NIR 优化、全局 CFG scoreboard（`assign_sb`）、32-reg 重算与 helper discard。
3. **纯 GPU 光追升级至 BVH4 + HPLOC + 64-bit Morton + BLAS Refit（`050ab38`，`panvk-bvh-v2`）**：
   - 128B 4 叉 AoS BVH4、CSF 逐层无锁 SAH 折叠（额外 build scratch 为 0）、`hploc_internal.comp` 越界与共享内存屏障修复、`>4096` 叶子/非快建 TLAS 启用 64-bit Morton；
   - 无锁自底向上 BLAS Refit（`VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR`，`has_update = true`）；
   - 配对 128-bit AoS 流式遍历 + 6-CAS 稳定排序 + 16 槽短栈 + cull flags / `inv_cull_mask` 剪枝 + 单 `rcp_det` Woop 求交；
   - 修复 `kraid/spill.rs` 中溢出 `PhiDst` 边拷贝缺少 `edge_temp_bytes` 余量导致的寄存器上限 panic。

---

## 2. 真机实测摘要（Mali-G925 MC12，天玑 9400+）

> 注：所有对比均标注了功耗策略（`auto` / `balanced` / `max`）；不同策略的频率天花板不同，跨策略分数不可直接混比。

### 2.1 `20261207-1` 装机态验收（`run-acceptance.sh --fast`，默认 `auto` 策略）

| 检查项 | 实测结果 | 备注 |
|---|---|---|
| Vulkan 能力面与回退 | Vulkan 1.4 · 195 项设备扩展，4 档回退（`1.4 → 1.0`）PASS | `conformanceVersion = 0.0.0.0` |
| 宿主与编译器单元测试 | `pan-kmod-host` 87/87、`bifrost_tests`、`valhall_tests`、`cs_builder_tests`、`panvk symbols check` 4/4、`kraid_test --skip hw_tests` 36/36 PASS | 0 Fail |
| 双队列时间戳 / Cached BO | 64/64 PASS（`failures=0/7`），Cached BO `mismatches=0` | `submit_us_p50 = 10.46 µs` |
| `dvfs_ddr_probe.sh`（6 阶段） | PASS（含客户端 `SIGKILL` 撤票与仲裁器 `SIGKILL` 守护恢复） | 探针固定 `max` 验证满频与恢复；冷机首跑出现过 1 次防覆盖时序抖动，随后 3 次全部 PASS |
| Khronos Fast CTS | **411 / 411 PASS**（`Fail=0`，每组 `pa > 0`） | 覆盖 BC1–7、Batch 1–3、KRAID |
| Headless `vkmark`（7 场景） | **23,252**（5 次中位：23,025 / 23,140 / 23,761 / 23,252 / 23,441；`20261206-9` 为 23,324） | 800×600 |
| GPU 光追（`rt_scene_probe`，1280×720×30） | Bifrost **155.64 FPS / 345.35 MRays/s**、KRAID **152.65 FPS / 338.71 MRays/s**，逐像素 `max_abs_diff=0`，VVL 0 错误 | `auto` 档（`max` 档数据见 §2.2） |
| X11 生命周期与 15s 窗采 | `DEVICE_LEAK fd_delta=0`、`SWAPCHAIN_LEAK fd_delta=0`、`RESIZE 0/20` | 484 帧 / 450 捕获，0 丢帧 |
| Zink `glmark2`（33 场景，1280×720） | 总分 **12,468**（`build:use-vbo=true` 20,113、`shadow` 6,365、`buffer:map` 1,988、`buffer:subdata` 1,629） | `DISPLAY=:1`，`libgallium` `e60d2430…`；Zink 自 `20261206-9` 未改动，本次未重跑 |
| Godot 4.7 Forward+ TPS Demo（1080p） | **27.81 FPS** / CPU `3.40 ms` / 显存 `1,287.4 MB`（`20261206-5/6` 基线，较 `20261206-2` `24.52 FPS / 4.50 ms / 1,340.5 MB`） | `balanced` 档（1,170 MHz 拐点）；本次未重跑 |

### 2.2 `20261207-1` 光追专项（BVH4 + HPLOC + BLAS Refit，`max` 档）

| 检查项 | 实测结果 | 备注 |
|---|---|---|
| Khronos RT CTS（`dEQP-VK.ray_query.*`） | **882 / 882 supported PASS（0 Fail）** | KRAID **549/549** + Bifrost C **333/333**（含 `watertightness` 6/6、`misc` 52/52、`instance_triangle_culling` 48/48、`position_fetch` 20/20） |
| `rt_scene_probe`（1280×720×60，`max` 档） | **212.71 FPS / 471.98 MRays/s**，VVL 0 错误，压缩后 BLAS `53,312 B` | 与 BVH2 及 Bifrost/KRAID 逐字节 0 差异 |
| 32,768 三角形动态网格 BLAS Refit | `updateScratchSize`：`4.38 MiB → 85.4 KiB`（**52.5×**）；Refit：`2.50 ms → 0.44–0.48 ms`（**5.2×–5.7×**）；光线追踪：`114.78 → 119.58 MRays/s`（**+4.2%**） | `max` 档，VVL 0 错误，与 BVH2 命中结果完全一致 |

### 2.3 历史长稳基线（在 `adf672c6` / `20261202-13` 等版本完成，后续每次发布跑 `--fast` 回归）

- 全量 43 组 Khronos CTS：10,378 Pass / 0 Fail；
- A–E 像素读回回归：1,600 / 1,600 Pass；
- 600 秒 X11 DRI3 窗采：17,965 帧 GPU 读回 / 18,074 窗口采样全匹配（0 丢帧、0 黑帧）。

完整原始验收日志保存在开发机 `$WORKSPACE/mesa-port-backups/release/current/logs/acceptance/`，不随代码库提交。

---

## 3. Vulkan 1.4 与 OpenGL 能力覆盖

- **Vulkan API**：**Vulkan 1.4.0**，当前 `main` 暴露 **17** 项实例扩展与 **195** 项设备扩展（不代表官方一致性认证）。
- **OpenGL / GLES（经 Zink）**：桌面 **OpenGL 4.6**（Core + Compatibility，GLSL 4.60）与 **OpenGL ES 3.2**（GLSL ES 3.20），含 `GL_EXT_texture_compression_s3tc`、`GL_ARB_texture_compression_rgtc`、`GL_ARB_texture_compression_bptc`、`GL_KHR_shader_subgroup`、`GL_EXT_depth_bounds_test`、完整 EDS3 + GPL fast-linking，无 Zink 基础要求缺失告警。
- **Vulkan 1.1–1.4 提升扩展**：85 / 86（仅缺需 TEE 的 `VK_EXT_pipeline_protected_access`）。
- **核心 Feature 默认关闭项分类**（共 16 项，`textureCompressionBC` / `textureCompressionASTC_3D` / `multiviewGeometryShader` / `multiviewTessellationShader` / `geometryStreams` / `robustImageAccess2` / `shaderDeviceClock` 等均已启用）：

| 类别 | 数量 | 具体项与原因 |
|---|---:|---|
| 硬件本身缺失 | 5 | `shaderFloat64`、`smoothLines`、`stippledRectangularLines`、`stippledBresenhamLines`、`stippledSmoothLines` |
| 内核（MTK kbase 1.30）不支持 | 11 | Sparse Binding & Residency（10 项核心）、`bufferDeviceAddressCaptureReplay`（1 项；`descriptorBufferCaptureReplay` 与 `EXT_map_memory_placed` 同因） |
| chroot / 单 GPU 不适用 | 3 | `protectedMemory`、`pipelineProtectedAccess`、`bufferDeviceAddressMultiDevice` |
| 硬件重试边界（默认关，opt-in） | 1 | `vertexPipelineStoresAndAtomics`（详见 [ARCHITECTURE.md §4](ARCHITECTURE.zh-CN.md)） |

*(注：上表按硬件/内核原因分组统计，其中 `pipelineProtectedAccess` 为 1.4 核心特性。)*

---

## 4. 已知缺口与待办

1. **`vertexPipelineStoresAndAtomics`**：Mali-G925 在 `TILER_OOM` 时存在约 0.35% 的 256 连续顶点组重试边界，保持默认关闭，可通过 `PANVK_KBASE_EXPERIMENT=vertexPipelineStoresAndAtomics` 开启。
2. **Mali-G720（天玑 9300+ / r44）实测覆盖**：`main` 运行时兼容 G720 与 r44 UAPI，但 Batch 1–3、BVH4 光追与 `panvk-kbase-powerd` 尚未在 G720 真机上跑完完整记分卡。
3. **`termux` 分支同步**：当前 `termux` 分支停留在 `20261203-5` + Bionic 兼容补丁（`6ef838e`），尚未 rebase 到 `main` HEAD。
4. **后续事项**：见 [ROADMAP.md](ROADMAP.zh-CN.md)。
