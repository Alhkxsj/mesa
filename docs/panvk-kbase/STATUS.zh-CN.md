[English](STATUS.md) | [简体中文](STATUS.zh-CN.md) | [首页](README.zh-CN.md) | [分支](BRANCHES.zh-CN.md) | [架构与参数](ARCHITECTURE.zh-CN.md) | [开发与CI](DEVELOPMENT.zh-CN.md) | [状态与数据](STATUS.zh-CN.md) | [更新日志](CHANGELOG.zh-CN.md) | [路线图](ROADMAP.zh-CN.md) | [许可证](LICENSING.md)

# 当前状态、实测数据与特性覆盖

历史版本的详细改动日志与完整 SHA-256 替换链已移至 [CHANGELOG.md](CHANGELOG.zh-CN.md)。本页只保留当前装机版本、`main` HEAD 增量、关键实测指标与 Vulkan 1.4 能力矩阵。

---

## 1. 当前版本状态

### 1.1 系统已安装版本（`20261208-1`）

| 项目 | 当前值 |
|---|---|
| Debian 安装包 | `mesa-panvk-kbase 26.3.0~devel+kbase20261208-1` + `mesa-panfrost-gl-kbase 26.3.0~devel+kbase20261208-1`（`arm64`，均已 `hold ok installed`，由 `./build.sh --deb-full-only` 基于 `18bb4a0` 打包） |
| APT 防覆盖锁定 | `apt-mark hold mesa-panvk-kbase mesa-panfrost-gl-kbase` + `/etc/apt/preferences.d/99-pin-panvk-kbase` |
| 性能版驱动（`-O3` + KRAID，stripped） | `857c8d7bbb3f47c471f5e75092406403e761647a83b8804fa38c2125ba11f9d7`（27,696,704 B） |
| 功耗仲裁器（`panvk-kbase-powerd`） | `8862053af80fb20d150f594518b0ee52a6bdc9ce2025cf3db022644adebd3ce1`（89,208 B） |
| 同期 Gallium Panfrost + Zink / EGL / GLX / GBM（`-O3` + KRAID，stripped） | `libgallium-26.3.0-devel.so`（`c8c2a199…`，33,777,792 B）、`dri/libdril_dri.so`（`161f66ba…`，`panfrost_dri.so` 与 `zink_dri.so` 均已软链）、`libEGL_mesa.so.0.0.0`（`6026760c…`）、`libGLX_mesa.so.0.0.0`（`a6fcf20c…`）、`libgbm.so.1.0.0`（`269c53df…`） |
| 首代冻结件（不覆盖） | `f111a22abf1886749ddfa12c807df958e72dbf41553c2711d105ab41499a0895`（`$WORKSPACE/mesa-port-backups/release/frozen/`） |

### 1.2 相对 `20261207-1` 的新增内容（已随 `20261208-1` 发布）

1. **`panfrost-g925-gl` 全栈合并回 `main`**：在保留 PanVK Vulkan 1.4 与默认 Zink OpenGL 4.6 / GLES 3.2 的同时，把按需启用的原生 Gallium Panfrost OpenGL/GLES（`MESA_LOADER_DRIVER_OVERRIDE=panfrost`、`PAN_MESA_DEBUG=gl3`）、KRAID `force_half_regs`、`./build.sh --profile full` 与 CI `full-o3` 打包统一收口到 `main`。
2. **6 项 CTS 驱动与编译器修复（`eb1a07b..18bb4a0`）**：`gs_compact` 越界加载保护（`geometry_shader.*` 133/133）、`fn_set_fbds_provoking_vertex` 归属 FRAGMENT 子队列（`blend_equation_advanced.*` 88/88）、KRAID `legalize_message()` FAU 合法化（`texture_view.view_sampling`）、`rasterizerDiscardEnable` 下 TES 计算写全局内存（`loadStoreTES`）、`VT -> COMPUTE` 跨子队列屏障与 TCS/TES/GS stage 映射（`gpu_shader5.*` 22/22、`texture_view.*` 7/7）、Zink 16K 纹理上限钳制（`direct_state_access.framebuffers_texture_layer_attachment`）。
3. **系统安装态直跑验证（无 `LD_LIBRARY_PATH` / ICD 覆盖）**：`pan-kmod-host` + `panfrost` 单元测试 99/99 PASS；`vulkaninfo` 命中 Mali-G925 Vulkan 1.4（`f97d263`，64-bit timeline `device_host` 331/331 PASS）；`eglinfo` 命中 Zink GL 4.6 / GLES 3.2 与原生 Panfrost GL 3.3（205 项扩展含全部 GL 4.2/4.4 能力，仅因未实现 compute GS/Tess 停在 GL 3.3/GLES 3.1）/ GLES 3.1；完整 13 场景 headless `vkmark`（800×600，`auto`）：Bifrost **19,399** / KRAID **21,177**（+9.2%，`cube` 32,003 FPS，`effect2d blur` +19.6%）；`rt_scene_probe`（1280×720×30）：Bifrost **177.68 FPS / 394.24 MRays/s** vs KRAID **193.72 FPS / 429.84 MRays/s**（+9.0%，BLAS 构建快 2.17×，逐像素一致）；全栈 KRAID vs Bifrost 对照 CTS **657/657 PASS、0 差异、0 硬件故障**——已在 `/etc/profile.d/panvk-kbase.sh` 默认启用 `PAN_USE_KRAID=all`（可随时 `PAN_USE_KRAID=none` 回退）。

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
