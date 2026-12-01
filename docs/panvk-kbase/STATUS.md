# PanVK kbase 当前状态、验收数据与能力矩阵（2026-12-01）

## 1. 当前交付身份

| 项目 | 当前值 |
|---|---|
| 系统安装包 | `mesa-panvk-kbase 26.3.0~devel+kbase20261201-2`（`arm64`，`Maintainer: Alhkxsj`，`Status: hold ok installed`） |
| APT 防覆盖锁定 | `apt-mark hold mesa-panvk-kbase` + `/etc/apt/preferences.d/99-pin-panvk-kbase`（本包 `1001`，上游 `mesa-vulkan-drivers` `-1`） |
| 当前 Pin（`-O3` 性能版） | `8c09251239409b337ed02a5d58d668b31643f6a348f991547817f24b085a8e10`（20,624,608 bytes，对应本地提交 `148dba6`） |
| 同期调试版（`-O0`） | `d805ec80c1ef1031b6e6aeb78f5b06c42f2e49e1a0da25789fd535935a483c1a`（127,533,984 bytes） |
| 首代冻结件（永不覆盖） | `f111a22abf1886749ddfa12c807df958e72dbf41553c2711d105ab41499a0895`（`../mesa-port-backups/release/frozen/`） |
| 替换链 | `f111a22a…` → `43fc363c…` → `53fb2930…` → `cb34e2ea…` → `4f983d2f…` → `adf672c6…` → **`8c092512…`（现行，含 mailbox fence 修复）** |
| 系统运行库 / ICD | `/usr/lib/aarch64-linux-gnu/libvulkan_panfrost_kbase.so` · `/usr/share/vulkan/icd.d/panfrost_kbase_icd.aarch64.json` |

### 相对上一版（`4f983d2f…`）的核心增量

1. **原生启用 `inheritedQueries`**：CSF 二级命令缓冲遮挡查询原生硬件继承（`IDVS.OQ` + `dummy_oq` 重定向），`apiVersion=1.4` 开启，回退 ≤1.3 自动关闭。
2. **原生修复 X11 DRI3 Swapchain 缓存一致性与 MAILBOX fence 竞争**：在 `wsi_common_x11.c` 呈现路径加入零拷贝 `DMA_BUF_IOCTL_SYNC`（消除陈旧帧/黑帧）；在 `MAILBOX` 替换旧帧时等待 `fences[replaced]` 后再归还 `acquire_queue`（消除未信号化 fence 复用竞争与 GPU CSG 队列无节制拥塞）。
3. **修复 DVS 物理核缓冲越界**：`panvk_kbase_compute_queue.inc` 改为按 `util_last_bit64(shader_present)`（24 槽位 / 145 页）分配 `dvs_buf`，修复高编号核心（Core 19）触发 `TRANSLATION_FAULT` / `CS_BUS_FAULT`。
4. **修复 Arch 12+ 顶点 IDVS 编译器缺陷**：`bifrost_nir.c` 修复控制流后的 `load_shader_output_pan` 漏遍历，及带内存写顶点着色器被误克隆 3 份的问题（公开 `vertex_stores` 探针从 80/176 升至 176/176）。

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

1. **`vertexPipelineStoresAndAtomics`（无原生性能完整解法，保持 opt-in）**：
   - 虽然已修复 2 项编译器 IDVS 缺陷与 DVS 缓冲尺寸 bug，但真机执行序号探针证实 Mali-G925 硬件 `RUN_IDVS2` 仍会对部分顶点执行第二次；非幂等 WAR 顶点着色器在原始 4 例 CTS 上间歇失败（114 Pass / 18 Fail；同机 Manet 对照 0/80；Deferred IDVS 0/64）。
   - 公开参考的 compute pre-raster 会引入额外派发与中间缓冲读写，不符合原生性能要求。本驱动与闭源 r49p1、上游 Mesa 保持一致：**默认关闭，保留 `PANVK_KBASE_EXPERIMENT=vertexPipelineStoresAndAtomics` opt-in**。
2. **Zink OpenGL/GLES 版本上限**：当前 Zink 在 PanVK 上暴露 GLES 2.0 / GL 2.1（可稳定运行 `glmark2-es2`），若未来需要更高版本 OpenGL，需要补齐 `shaderClipDistance`、`fillModeNonSolid`、`multiViewport` 等能力。
3. **其余追踪项**：Stage B 历史记录的 `helperInvocation` 边缘问题、SPIR-V 巨常量编译耗时，以及 ASTC 3D 原生块（硬件位可见但 Vulkan 3D 块用例当前仍 NSUP）。
