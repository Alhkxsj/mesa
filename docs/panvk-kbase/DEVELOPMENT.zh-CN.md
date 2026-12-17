[English](DEVELOPMENT.md) | [简体中文](DEVELOPMENT.zh-CN.md) | [首页](README.zh-CN.md) | [分支](BRANCHES.zh-CN.md) | [架构与参数](ARCHITECTURE.zh-CN.md) | [开发与CI](DEVELOPMENT.zh-CN.md) | [状态与数据](STATUS.zh-CN.md) | [更新日志](CHANGELOG.zh-CN.md) | [路线图](ROADMAP.zh-CN.md) | [Termux](TERMUX.zh-CN.md) | [许可证](LICENSING.md)

# 开发、构建、测试与打包指南

本文面向在本地或 CI 中编译、调试、测试与打包本 fork 的开发者。

## 1. 代码目录导航

修改集中在以下目录：

| 路径 | 职责 |
|---|---|
| `src/panfrost/lib/kmod/kbase_{kmod,csf}.{c,h}` | `mali_kbase` `/dev/mali0` ioctl 封装、14 桶 BO 缓存、SLC `group 6`、CSF 队列/等待 |
| `src/panfrost/vulkan/panvk_kbase_*.{c,h}` | kbase 物理设备属性、特性门控、timeline 同步、`dvfs` 客户端与 `powerd` 协议 |
| `src/panfrost/vulkan/panvk_kbase_powerd.c` | 独立单点功耗/温控仲裁器（52 档能量模型、40 Hz 遥测、IPA PID、guardian） |
| `src/panfrost/vulkan/csf/panvk_kbase_compute_queue.inc` | kbase CSF 提交批处理、Tiler Heap、timeline signal 融合 |
| `src/panfrost/vulkan/csf/panvk_vX_cmd_{draw,dispatch,buffer}.c` | 绘制/计算 CSF 指令流、DVS、FAU Push-UBO、动态间接派发屏障 |
| `src/panfrost/vulkan/bvh/` & `panvk_nir_ray_tracing.{h,c}` | BVH4 节点定义、CSF 折叠/Refit/拷贝计算着色器、NIR ray query 遍历 |
| `src/panfrost/vulkan/panvk_bc_decode.comp` & `panvk_vX_meta_bc_decode.c` | 双平面 GPU Compute BC1–BC7 解码 |
| `src/panfrost/vulkan/panvk_perf_knobs.h` & `panvk_instance.c` | 13 项运行时性能旋钮与 `PANVK_DEBUG` 解析 |
| `src/panfrost/compiler/kraid/` | KRAID Rust Valhall 编译器（含 `nir.rs`、`spill.rs`、scoreboard） |
| `src/vulkan/wsi/wsi_common_x11.c` & `src/panfrost/vulkan/panvk_wsi.c` | X11 DRI3 `raw`/`std`、scoped `IMMEDIATE`、Wayland KCPU `sync_file` |
| `src/gallium/drivers/zink/` & `src/egl/drivers/dri2/` | Zink 板块 A/B 优化、DRM-less `kopper` 零拷贝 |
| `build.sh` & `.github/workflows/build-panvk-kraid.yml` | 本地构建/打包脚本与 arm64 KRAID CI |

## 2. 依赖检查与常规本地构建（Debian 13 arm64）

在 Debian 13 arm64 环境下先检查依赖：

```bash
./build.sh --check-deps
```

常规构建命令（若存在兄弟目录 `../mesa-port-builds`，`build.sh` 会优先复用它；否则输出到 `./build/`）：

```bash
# Release (-O3) 构建（libvulkan_panfrost_kbase.so + panvk-kbase-powerd）
./build.sh

# Debug (-O0，全断言) + 宿主单元测试
./build.sh --profile debug --test

# 同时构建 -O3/-O0 并生成本地 .deb
./build.sh --profile both --deb

# 构建完整栈（含 KRAID）并生成两个 .deb 包
./build.sh --deb-full
```

`--profile full` 和 `--deb-full` 会编入 KRAID。编入 KRAID 后，它成为 CSF Valhall（arch >= 10）的默认编译器；设置 `PAN_USE_KRAID=0` 可使用 Bifrost。release 和 debug 配置默认不编入 KRAID，只使用 Bifrost；可通过 `--kraid` 启用 KRAID。

Termux aarch64 安装包使用 `termux` 分支上的 `.github/workflows/build-panvk-termux.yml` 构建；该工作流使用 Android NDK 和 Termux sysroot 交叉编译，详见 [TERMUX.zh-CN.md](TERMUX.zh-CN.md)。

## 3. 本地 KRAID Rust 构建（可离线）

本地构建 KRAID 需要 `rustc`、`cargo`、`bindgen`、`glslang-tools`、`spirv-tools`（准确包列表见 [`.github/workflows/build-panvk-kraid.yml`](../../.github/workflows/build-panvk-kraid.yml)）。

如果 `subprojects/` 中已缓存好 Rust crate 源码包，可以直接离线配置：

```bash
meson setup build/kraid-release \
  --buildtype=release -Dc_args=-O3 -Dcpp_args=-O3 \
  -Dplatforms=x11,wayland \
  -Dgallium-drivers= \
  -Dvulkan-drivers=panfrost \
  -Dpanfrost-kmds=kbase \
  -Dpanfrost-rust=true \
  -Dglx=disabled -Degl=disabled -Dgles1=disabled -Dgles2=disabled -Dopengl=false \
  -Dllvm=disabled -Dvalgrind=disabled -Dlibunwind=disabled \
  -Dbuild-tests=true \
  -Dwrap_mode=nodownload

ninja -C build/kraid-release \
  src/panfrost/vulkan/libvulkan_panfrost.so \
  src/panfrost/vulkan/panvk-kbase-powerd \
  src/panfrost/lib/kmod/kbase_kmod_test \
  src/panfrost/lib/kmod/kbase_csf_test \
  src/panfrost/compiler/kraid/kraid_test
```

云端构建可通过 GitHub Actions 手动触发 `build-panvk-kraid.yml`。`o3` 产出 `mesa-panvk-kbase_*_arm64.deb`、`libvulkan_panfrost-kraid-o3.so` 和 `panvk-kbase-powerd`；`o0` 产出 Debug 版 `.so` 和 `panvk-kbase-powerd`；`full-o3` 产出两个 `.deb` 包和 GL 栈。Termux 构建使用独立工作流，见 [TERMUX.zh-CN.md](TERMUX.zh-CN.md)。

## 4. 构建与部署 Zink / EGL / GLX

`build.sh` 默认只编 Vulkan ICD 以缩短迭代时间。修改了 `src/gallium/drivers/zink/`、`src/gallium/frontends/dri/kopper.c` 或 `src/egl/drivers/dri2/` 时，需要单独编 Gallium Zink 目标：

```bash
meson setup build/zink-release \
  --buildtype=release -Dc_args=-O3 -Dcpp_args=-O3 \
  -Dplatforms=x11,wayland \
  -Dgallium-drivers=zink \
  -Dvulkan-drivers= \
  -Dglx=dri -Degl=enabled -Dgles1=disabled -Dgles2=enabled -Dopengl=true \
  -Dglvnd=enabled -Dllvm=disabled

ninja -C build/zink-release \
  src/gallium/targets/dri/libgallium-26.3.0-devel.so \
  src/gallium/targets/dril/libdril_dri.so \
  src/egl/libEGL_mesa.so.0.0.0 \
  src/glx/libGLX_mesa.so.0.0.0
```

本地无侵入验证时可通过 `LD_LIBRARY_PATH` + `LIBGL_DRIVERS_PATH` 指向 `build/zink-release` 下的对应目录，确认无回归后再部署到系统 `/usr/lib/aarch64-linux-gnu/`。

## 5. 单元测试与真机验证

### 5.1 宿主与编译器单测（无需 GPU）

```bash
# kbase 宿主单测
meson test -C build/kraid-release --suite pan-kmod-host

# 编译器与命令流单测
meson test -C build/kraid-release cs_builder_tests bifrost_tests valhall_tests

# KRAID Rust 单测（跳过需要 /dev/dri/panthor 的 hw_tests）
./build/kraid-release/src/panfrost/compiler/kraid/kraid_test --skip hw_tests

# 符号与 BVH 兼容 UUID 检查
nm -D build/kraid-release/src/panfrost/vulkan/libvulkan_panfrost.so | grep -q vk_icdGetInstanceProcAddr
strings build/kraid-release/src/panfrost/vulkan/libvulkan_panfrost.so | grep -q panvk-bvh-v2
```

### 5.2 驱动未安装时的本地冒烟（通过 `VK_DRIVER_FILES`）

无头测试务必清除 `DISPLAY` 与 `WAYLAND_DISPLAY`，避免 WSI 抢占显示服务：

```bash
cat > /tmp/panvk-dev-icd.json <<'EOF'
{
  "file_format_version": "1.0.1",
  "ICD": {
    "api_version": "1.4.352",
    "library_arch": "64",
    "library_path": "/ABS/PATH/TO/build/kraid-release/src/panfrost/vulkan/libvulkan_panfrost.so"
  }
}
EOF

env -u DISPLAY -u WAYLAND_DISPLAY \
  VK_DRIVER_FILES=/tmp/panvk-dev-icd.json \
  PANVK_KBASE_DEVICE=/dev/mali0 PAN_KMOD_RESTRICT_TO_BACKENDS=kbase \
  vulkaninfo --summary
```

### 5.3 真机验收套件

端到端验收、1280×720 光追像素/性能比对、`panvk-kbase-powerd` 6 阶段探针、严格 VVL 和 Khronos CTS 统一维护在 [Alhkxsj/panvk-kbase-validation](https://github.com/Alhkxsj/panvk-kbase-validation)：

```bash
git clone https://github.com/Alhkxsj/panvk-kbase-validation.git
cd panvk-kbase-validation && make

# 快速验收（约 1 分钟）
./scripts/run-acceptance.sh --fast /tmp/panvk-accept-fast

# 完整长稳验收（含 1,600 轮 A-E、全量 CTS 与 600s X11 窗采）
./scripts/run-acceptance.sh /tmp/panvk-accept-full
```

## 6. `panvk-kbase-powerd` 运维与排障

正常情况下驱动会自动在后台拉起 `panvk-kbase-powerd`，不需要手动启动。需要现场观察调频行为或排查权限问题时可以前台运行：

```bash
# 先停掉现有实例，再以前台详细日志模式运行
pkill -x panvk-kbase-powerd || true
/usr/lib/aarch64-linux-gnu/panvk-kbase-powerd --foreground --verbose
```

常见检查点：
- **sysfs 写权限**：仲裁器需要可写 `/sys/kernel/ged/hal/custom_boost_gpu_freq`、`/sys/kernel/ged/hal/dcs_mode` 与 `/sys/class/devfreq/mtk-dvfsrc-devfreq/userspace/set_freq`；缺少写权限时会打日志告警并退回系统默认调频，不会影响驱动正常运行。
- **验证 `SIGKILL` 恢复**：运行 `panvk-kbase-validation/scripts/dvfs_ddr_probe.sh`，确认客户端强杀与仲裁器强杀后 GPU OPP 与 DDR `set_freq` 均回到基线。
- **隔离排查性能回归**：固定 `PANVK_KBASE_MTK_PROFILE=max` 做 A/B 对比，排除动态频率波动干扰；再切回默认 `auto` 验证实际体验。

## 7. 提交前检查清单

1. **真机实测**：改动涉及 GPU 执行、内存、同步、编译器或 WSI 时，必须在 `/dev/mali0` 上通过 `-O0`（断言全开）与 `-O3` 双档验证，并在相关路径通过 `VK_LAYER_KHRONOS_validation`（0 errors）。
2. **串行执行 GPU 基准**：避免多个 GPU 进程并发跑分或争抢显示服务导致数据失真。
3. **测试完清理临时文件**：不要把 `/tmp` 下的临时 ICD、着色器或导出图像留到下次测试中。
4. **打包与回滚**：本地 `.deb` 安装后保持 `apt-mark hold mesa-panvk-kbase mesa-panfrost-gl-kbase`；在 APT 管理目录之外保留一份已知可用的 `libvulkan_panfrost_kbase.so` 和 `panvk-kbase-powerd`，以便出现回归时回滚。
