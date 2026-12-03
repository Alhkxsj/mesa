[English](README.md) | [简体中文](README.zh-CN.md) | [Termux](TERMUX.md)

# PanVK kbase

本目录记录这个 Mesa fork 中的 PanVK kbase 后端。后端通过 `/dev/mali0`
访问 Arm `mali_kbase` CSF 内核接口，不使用上游 PanVK 的 DRM/panthor
路径。该后端不在上游 Mesa 中。

开发和验证平台是 Mali-G925-Immortalis MC12（Dimensity 9400+），
Debian arm64 chroot。这个实现不构成 Khronos 一致性认证。

## 目标环境

| 项目 | 值 |
| --- | --- |
| GPU | Mali-G925-Immortalis MC12 |
| SoC | MT6991 / Dimensity 9400+ |
| 内核接口 | `mali_kbase` CSF，`/dev/mali0`，UAPI 1.30 |
| 用户态 | Debian arm64 chroot 或 Termux 原生（bionic） |
| 显示 | X11 / Termux:X11 DRI3 |
| 不在范围 | Android AHB / Gralloc / SurfaceFlinger |

## 依赖

- 带 kbase CSF 内核驱动和 `/dev/mali0` 的 Mali GPU
- Linux arm64 用户态；已在 Debian chroot 和 **Termux 原生（bionic）** 验证，后者见 [TERMUX.md](TERMUX.md)
- C 编译器、`meson`、`ninja`、`python3`、`pkg-config`
- Python 模块 `mako` 和 `yaml`
- 默认 `x11` 平台需要的 X11 开发头文件
- 构建 `.deb` 时需要 `dpkg-deb`

脚本的完整检查项用 `./build.sh --check-deps` 查看。

## 构建

在源码根目录执行：

```sh
./build.sh
```

默认构建 release（`-O3`）版 `libvulkan_panfrost.so`。其他常用命令：

```sh
# 调试版（-O0，断言开启）并运行 pan-kmod-host 单元测试
./build.sh --profile debug --test

# release 和 debug 双构建
./build.sh --profile both

# 构建并打出本地 Debian 包
./build.sh --deb

# 只检查依赖
./build.sh --check-deps

# 查看全部参数
./build.sh --help
```

脚本默认使用 `-Dplatforms=x11`、`kbase,panthor` 两个 panfrost KMD 和
`panfrost` Vulkan 驱动。额外的 Meson 参数用 `--meson-arg` 传入。

如果同级存在 `../mesa-port-builds/`，脚本会复用它；否则写入
`./build/`。可以用 `--build-root` 或 `PANVK_BUILD_ROOT` 覆盖。

## Termux

无需 chroot，可在 Termux（bionic）上构建运行。见 [TERMUX.md](TERMUX.md)。

## 安装

```sh
sudo dpkg -i build/packages/mesa-panvk-kbase_*_arm64.deb
sudo apt-mark hold mesa-panvk-kbase
```

安装包会写入 ICD、`/dev/mali0` 的 profile 脚本，以及本目录下的文档。
`apt-mark hold` 用来防止 `mesa-vulkan-drivers` 覆盖这个库。

## 运行

```sh
vulkaninfo --summary
vkmark --winsys xcb -p mailbox -s 800x600
```

profile 脚本会设置：

```sh
PANVK_KBASE_DEVICE=/dev/mali0
PAN_KMOD_RESTRICT_TO_BACKENDS=kbase
PANVK_KBASE_WSI_NATIVE=1
PANVK_KBASE_DRI3=raw
```

通过 Zink 运行 OpenGL / OpenGL ES：

```sh
MESA_LOADER_DRIVER_OVERRIDE=zink GALLIUM_DRIVER=zink glmark2-es2 -s 640x360
```

运行时变量和回退开关见 [ARCHITECTURE.md](ARCHITECTURE.md)。

## 状态

[STATUS.md](STATUS.md) 记录源码版本、安装包哈希、CTS 结果和已知缺口。
当前源码已在 CSF 上实现 `multiViewport` 和
`VK_EXT_shader_viewport_index_layer`；最后一个安装包可能早于该提交。
这份文件是带日期的快照，不是一致性声明。

## 文档

- [STATUS.md](STATUS.md)：测试版本、结果和已知缺口
- [ARCHITECTURE.md](ARCHITECTURE.md)：kbase 后端结构和环境变量
- [DEVELOPMENT.md](DEVELOPMENT.md)：构建、测试、打包和常见问题
- [LICENSING.md](LICENSING.md)：MIT 条款和文件头规则
- [README.md](README.md)：英文入口
- [TERMUX.md](TERMUX.md)：Termux 原生（bionic）构建，无需 chroot

## 许可证

这个 fork 的新代码使用 MIT。来自 Mesa 的文件保留原来的版权和 SPDX
头。详见 [LICENSING.md](LICENSING.md) 和 `licenses/MIT`。

本项目不是上游 Mesa，与 Arm、Khronos 没有隶属关系。
