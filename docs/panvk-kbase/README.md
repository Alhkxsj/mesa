# PanVK kbase (Mali-G925 / CSF) 源码文档总览

本目录是 **Mesa PanVK + 自研 `pan_kmod` kbase CSF 后端**的唯一权威项目文档（Single Source of Truth）。

## 目标硬件与运行场景

| 项目 | 规格 / 状态 |
|---|---|
| 目标设备 | OnePlus PLC110 / MT6991（Dimensity 9400+） / **Mali-G925-Immortalis MC12** |
| 内核接口 | 厂商 `mali_kbase` CSF（`/dev/mali0`，UAPI 1.30，Linux 6.6.89，非 DRM） |
| 实测硬件寄存器 | `RAW_GPU_ID=0xd8300015`（Arch 13.8.0 / 5th Gen）、`shader_present=0xee0077`（12 核，最高物理核号 23）、`GPU_FEATURES=0xf`（含 RTU）、4×512 KB = 2 MB L2、48-bit GPU VA / 40-bit PA |
| 目标环境 | Debian arm64 chroot 容器图形加速（原生 Vulkan 1.4 + Termux:X11 DRI3/Present + Mesa Zink OpenGL/GLES） |
| 不在交付范围 | Android 原生 AHB / Gralloc / SurfaceFlinger、游戏兼容性专项、无控第三方基准对照 |

## 一键构建与打包（`./build.sh`）

在源码根目录执行：

```bash
# 1. 默认一键编译性能版（-O3, b_ndebug=true）libvulkan_panfrost.so
./build.sh

# 2. 编译调试版（-O0, assertions 启用）并运行 87 项 pan-kmod-host 宿主单元测试
./build.sh --profile debug --test

# 3. 同时编译 release (-O3) 和 debug (-O0) 双构建
./build.sh --profile both

# 4. 一键构建 release 并打出本地 Debian 锁包（.deb）
./build.sh --deb

# 5. 检查构建依赖 / 查看全部可扩展参数（如 Wayland、Gallium、额外 Meson 参数）
./build.sh --check-deps
./build.sh --help
```

> `./build.sh` 会自动兼容现有同级 `../mesa-port-builds/` 目录（增量秒编）；在独立克隆的新仓库中则自动落盘到 `./build/<profile>`。

## 运行环境与容器应用（Vulkan / X11 / Zink）

安装 `mesa-panvk-kbase` `.deb` 后，`/etc/profile.d/panvk-kbase.sh` 在检测到 `/dev/mali0` 时会自动设置：

```bash
export PANVK_KBASE_DEVICE=/dev/mali0
export PAN_KMOD_RESTRICT_TO_BACKENDS=kbase
export PANVK_KBASE_WSI_NATIVE=1
export PANVK_KBASE_DRI3=raw
```

- **原生 Vulkan 验证**：直接运行 `vulkaninfo --summary` 或 `vkmark --winsys xcb -p mailbox -s 800x600`。
- **容器 OpenGL / OpenGL ES 应用（via Mesa Zink）**：Zink 是 Mesa 官方的 OpenGL-on-Vulkan 翻译层（`OpenGL/GLES → Zink → PanVK → Mali-G925`）。在 chroot 中启用方式：
  ```bash
  MESA_LOADER_DRIVER_OVERRIDE=zink GALLIUM_DRIVER=zink glmark2-es2 -s 640x360
  ```

## 文档索引

- [STATUS.md](STATUS.md) — 当前发布版本、SHA-256、CTS/长测/性能实测数据、Vulkan 1.1–1.4 能力矩阵与已知缺口。
- [ARCHITECTURE.md](ARCHITECTURE.md) — kbase CSF 后端架构、同步/内存/WSI/继承查询机制、环境变量全表与外部参考索引。
- [DEVELOPMENT.md](DEVELOPMENT.md) — 工程铁律、E1–E5 提升门禁、测试与锁包流程、常见环境坑位排查。
