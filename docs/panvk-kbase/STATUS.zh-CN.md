[English](STATUS.md) | [简体中文](STATUS.zh-CN.md) | [首页](README.zh-CN.md) | [分支](BRANCHES.zh-CN.md) | [架构与参数](ARCHITECTURE.zh-CN.md) | [开发与CI](DEVELOPMENT.zh-CN.md) | [状态与数据](STATUS.zh-CN.md) | [更新日志](CHANGELOG.zh-CN.md) | [路线图](ROADMAP.zh-CN.md) | [Termux](TERMUX.zh-CN.md) | [许可证](LICENSING.md)

# 当前状态

最后更新：2026-12-18。当前发布为 [kbase-20261208](https://github.com/Alhkxsj/mesa/releases/tag/kbase-20261208)。发布历史、驱动哈希链和更早的实测数据见 [CHANGELOG.zh-CN.md](CHANGELOG.zh-CN.md)。

## 发布

| 项目 | 值 |
|---|---|
| 发布 | `kbase-20261208`（远端标签当前指向 `bc25abe`），发布文件更新于 2026-12-18 |
| Debian 13 arm64 | 安装包 `20261218-1`，源码 `main@3574de8` |
| Termux aarch64 | 安装包 `termux20261217.6`，源码 `termux@3119e5c`，由 GitHub Actions 构建 |
| 内核 UAPI | 1.12–1.38；1.18–1.30 已在 Mali-G925 和 Mali-G720 实机验证；1.12–1.17 和 1.35–1.38 仅有源码与主机侧模拟测试 |
| Vulkan / OpenGL | Vulkan 1.4.0，196 项设备扩展；Zink OpenGL 4.6 / GLES 3.2；原生 Panfrost OpenGL 3.3 / GLES 3.1 |

发布页提供安装包和 `SHA256SUMS.txt`：

| 文件 | SHA-256 |
|---|---|
| `panvk-vulkan-debian13-arm64.deb` | `5a0b5f7df7dce17ae10474780101cf047829243369aef210e853f38277956e05` |
| `panfrost-zink-gl-debian13-arm64.deb` | `f7ad60c8fa391dd05a142145bfbeb1401c94576604e16fec38f6b2d95a806218` |
| `panvk-vulkan-termux-aarch64.deb` | `302c8a327dc2c0c55388495d96249d0768a8eeb8cabbf5acb474621fe9cf8c8e` |

## 当前版本验证

- 宿主单元测试：`pan-kmod-host` 87/87，`panfrost` 12/12，通过。
- Mali-G925 MC12（UAPI 1.30）：使用 Debian 安装包并启用 KRAID 时，`vkcube` 和 `rt_scene_probe` 通过。驱动报告的 `driverInfo` 为 `Mesa 26.3.0-devel (git-3574de86bd)`。
- 当前安装包未重新运行 `vkmark`。测试主机上的 `vkmark` 在创建 Vulkan 实例时报 `ErrorExtensionNotPresent`，使用此前已安装的 ICD 也会复现，因此没有记录受控的 A/B 数据。
- Termux：`termux@3119e5c` 的 CI 构建完成。前一个 Bionic 安装包（`termux20261217.5`）曾在 Mali-G925 上通过 7 场景 `vkmark` 和宿主测试；合并后的 `termux20261217.6` 安装包未单独进行硬件复测。
- UAPI 1.12–1.17（Pixel 7，Mali-G710）和 1.35–1.38（Mali-G1、Pixel 9 Mali-G715）目前只有主机侧模拟测试，尚未在真机上运行。
- Mali-G720 在 `main` 上可以运行（UAPI 1.21），但尚未完成完整 CTS、光线追踪和 `panvk-kbase-powerd` 测试矩阵。

## 历史实测

以下数据来自较早的构建，仅供参考，未在 2026-12-18 的安装包上重新运行。

- `20261207-1`：Fast CTS 411/411；7 场景 headless `vkmark`（800×600，`auto`）五次中位 23,252；`rt_scene_probe`（1280×720×30）在 `auto` 下 155.64 FPS / 345.35 MRays/s，在 `max` 下 212.71 FPS / 471.98 MRays/s；Zink `glmark2`（33 场景，1280×720）12,468；Godot 4.7 TPS Demo 27.81 FPS。
- `20261208-1`：13 场景 headless `vkmark`（800×600，`auto`）Bifrost 19,399、KRAID 21,177；`rt_scene_probe`（1280×720×30）Bifrost 177.68 FPS、KRAID 193.72 FPS；KRAID 与 Bifrost 对照 CTS 657/657。
- 完整 43 组 CTS（10,378 项通过）、1,600 轮像素回归和 600 秒 X11 DRI3 测试在更早的基线上完成；对应发布记录见 [CHANGELOG.zh-CN.md](CHANGELOG.zh-CN.md)。

## 未完成项

1. 在 Mali-G720 上运行完整的 CTS、光线追踪和 `panvk-kbase-powerd` 测试矩阵。
2. 在真机上验证 UAPI 1.12–1.17 和 1.35–1.38（Pixel 7 Mali-G710、Mali-G1、Pixel 9 Mali-G715），以及 1.18–1.21 上的 Mali-G610/G615 路径。
3. 对合并后的 Termux 安装包进行硬件验证；待测试主机的 Vulkan 实例问题解决后补测当前版本的 `vkmark` A/B。
4. 按需将 `panfrost-9300` 和 `dimensity-9300` 同步到 `main`。
5. 功能开发项见 [ROADMAP.zh-CN.md](ROADMAP.zh-CN.md)。

## 已知限制

- 硬件光线追踪不可用；光线追踪基于计算着色器实现。
- MediaTek `mali_kbase` 1.30 不支持 sparse binding、residency 和固定 GPU VA 分配。
- `smoothLines`、`stippled*Lines`、`shaderFloat64` 和 `protectedMemory` 在硬件上不受支持，或在非 TEE 的 Linux chroot 中不可用。
- 受 Mali-G925 的 `TILER_OOM` 重试行为影响，`vertexPipelineStoresAndAtomics` 保持默认关闭。
