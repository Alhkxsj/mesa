[English](TERMUX.md) | [简体中文](TERMUX.zh-CN.md) | [首页](README.zh-CN.md) | [分支](BRANCHES.zh-CN.md) | [架构与参数](ARCHITECTURE.zh-CN.md) | [开发与CI](DEVELOPMENT.zh-CN.md) | [状态与数据](STATUS.zh-CN.md) | [更新日志](CHANGELOG.zh-CN.md) | [路线图](ROADMAP.zh-CN.md) | [Termux](TERMUX.zh-CN.md) | [许可证](LICENSING.md)

# Termux（Bionic）

`termux` 分支在 Android 上为 Termux 构建驱动，不需要 chroot。构建使用 Bionic libc 和 Termux sysroot。发布包为 `panvk-vulkan-termux-aarch64.deb`（当前版本 `termux20261218.7`，由 CI 从 `termux` 分支构建），包含 PanVK Vulkan ICD、KRAID 和 `panvk-kbase-powerd`。

Termux 驱动已在 Mali-G925 MC12 上验证；具体安装包和测试覆盖见 [STATUS.zh-CN.md](STATUS.zh-CN.md)。

## 安装

安装 Vulkan loader、工具以及安装包所需的共享库：

```sh
pkg install libandroid-shmem libdrm libx11 libxcb libxshmfence xcb-util-keysyms libdisplay-info libexpat zlib zstd libc++ vulkan-loader-generic vulkan-tools
```

从[发布页](https://github.com/Alhkxsj/mesa/releases/tag/kbase-20261208)下载 `panvk-vulkan-termux-aarch64.deb`，安装后加载 profile：

```sh
dpkg -i panvk-vulkan-termux-aarch64.deb
source $PREFIX/etc/profile.d/panvk-kbase.sh
vulkaninfo --summary
```

profile 会设置 `PANVK_KBASE_DEVICE`、`PAN_KMOD_RESTRICT_TO_BACKENDS`、`PANVK_KBASE_WSI_NATIVE`、`PANVK_KBASE_DRI3`、`VK_ICD_FILENAMES` 和 `VK_DRIVER_FILES`；当包内仲裁器可执行时，还会导出 `PANVK_KBASE_POWERD=$PREFIX/bin/panvk-kbase-powerd`。它不设置 `PAN_USE_KRAID`（KRAID 是驱动默认值）。安装包将仲裁器放在 `$PREFIX/bin/panvk-kbase-powerd`，驱动按需拉起。若要把 GPU/DDR 调频交回内核，请在加载 profile 后执行 `unset PANVK_KBASE_POWERD`，或在加载前将其设为空值。若需使用 Bifrost，请在启动应用前设置 `PAN_USE_KRAID=0`。如果希望新会话也采用这些设置，请把 `source` 命令加入 shell 启动文件。

## OpenGL 与 GLES

安装包不包含 Gallium 驱动。OpenGL 4.6 和 GLES 3.2 使用 Termux `mesa` 包中的 Zink：

```sh
GALLIUM_DRIVER=zink glmark2-es2 -s 640x360
```

## 构建

受支持的构建入口是 `termux` 分支上的 `.github/workflows/build-panvk-termux.yml`。该工作流使用 Android NDK 和 Termux aarch64 sysroot 交叉编译，构建宿主预编译工具和 KRAID，并生成 `.deb`。推送到 `termux` 会触发构建；产物保留 14 天，发布页上的副本为手动同步。

本地复现或修改构建时，请以该工作流中的 Meson 选项和工具链参数为准。本页旧版本中的原生手写构建步骤早于 KRAID 和当前打包方式，已不再维护。

## 当前限制

- 硬件验证在 Mali-G925 MC12 上进行。G720 和其他 SoC 路径尚未在 Termux 上验证。
- 安装包不包含 Gallium 或 Zink；OpenGL 和 GLES 依赖 Termux 的 `mesa` 包。
- 如果应用所在的 shell 没有加载 profile，至少设置 `PANVK_KBASE_DEVICE=/dev/mali0`、`PAN_KMOD_RESTRICT_TO_BACKENDS=kbase` 和 `VK_DRIVER_FILES=$PREFIX/share/vulkan/icd.d/panfrost_kbase_icd.aarch64.json`；如还需使用仲裁器，设置 `PANVK_KBASE_POWERD=$PREFIX/bin/panvk-kbase-powerd`。
