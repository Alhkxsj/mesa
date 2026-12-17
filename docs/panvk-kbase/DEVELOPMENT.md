[English](DEVELOPMENT.md) | [简体中文](DEVELOPMENT.zh-CN.md) | [Index](README.md) | [Branches](BRANCHES.md) | [Architecture](ARCHITECTURE.md) | [Development](DEVELOPMENT.md) | [Status](STATUS.md) | [Changelog](CHANGELOG.md) | [Roadmap](ROADMAP.md) | [Termux](TERMUX.md) | [Licensing](LICENSING.md)

# Development, builds, testing and packaging

Practical guide for building, debugging, testing, and packaging this fork locally or in CI.

## 1. Codebase Map

| Path | Responsibility |
|---|---|
| `src/panfrost/lib/kmod/kbase_{kmod,csf}.{c,h}` | `/dev/mali0` ioctl backend, 14-bucket BO cache, SLC `group 6`, CSF queues & waits |
| `src/panfrost/vulkan/panvk_kbase_*.{c,h}` | kbase physical device props, feature gating, timeline sync, `dvfs` client & `powerd` protocol |
| `src/panfrost/vulkan/panvk_kbase_powerd.c` | Single power/thermal arbiter (52-OPP Energy Model, 40 Hz telemetry, IPA PID, guardian) |
| `src/panfrost/vulkan/csf/panvk_kbase_compute_queue.inc` | CSF submit batching, tiler heap, timeline signal fusion |
| `src/panfrost/vulkan/csf/panvk_vX_cmd_{draw,dispatch,buffer}.c` | Draw/dispatch CSF streams, DVS, FAU Push-UBO, dynamic indirect dispatch barriers |
| `src/panfrost/vulkan/bvh/` & `panvk_nir_ray_tracing.{h,c}` | BVH4 node layout, CSF collapse/refit/copy compute shaders, NIR ray query traversal |
| `src/panfrost/vulkan/panvk_bc_decode.comp` & `panvk_vX_meta_bc_decode.c` | Dual-plane GPU compute BC1–BC7 decode |
| `src/panfrost/vulkan/panvk_perf_knobs.h` & `panvk_instance.c` | 13 runtime perf knobs and `PANVK_DEBUG` parsing |
| `src/panfrost/compiler/kraid/` | KRAID Rust Valhall compiler (`nir.rs`, `spill.rs`, scoreboard) |
| `src/vulkan/wsi/wsi_common_x11.c` & `src/panfrost/vulkan/panvk_wsi.c` | X11 DRI3 `raw`/`std`, scoped `IMMEDIATE`, Wayland KCPU `sync_file` |
| `src/gallium/drivers/zink/` & `src/egl/drivers/dri2/` | Zink Sector A/B optimizations, DRM-less `kopper` zero-copy |
| `build.sh` & `.github/workflows/build-panvk-kraid.yml` | Local build/packaging script and arm64 KRAID CI |

## 2. Local builds (Debian 13 arm64)

```bash
./build.sh --check-deps

# Release (-O3) driver + panvk-kbase-powerd (reuses ../mesa-port-builds if present, else ./build)
./build.sh

# Debug (-O0, assertions on) + host unit tests
./build.sh --profile debug --test

# Both profiles + local .deb
./build.sh --profile both --deb

# Full stack with KRAID; creates both .deb packages
./build.sh --deb-full

# Package an existing build directory into .deb without rebuilding
./build.sh --build-dir build/kraid-release --deb-only build/packages
```

`--profile full` and `--deb-full` build with KRAID. With KRAID compiled in, it is the default compiler for CSF Valhall (arch >= 10); set `PAN_USE_KRAID=0` to use Bifrost. The release and debug profiles build Bifrost only unless `--kraid` is passed.

For the Termux aarch64 package, use the Termux workflow (`.github/workflows/build-panvk-termux.yml` on the `termux` branch). It cross-compiles with the Android NDK and a Termux sysroot; see [TERMUX.md](TERMUX.md).

## 3. Local KRAID Rust build (offline-capable)

Requires `rustc`, `cargo`, `bindgen`, `glslang-tools`, and `spirv-tools` (exact Debian Trixie package list is in [`.github/workflows/build-panvk-kraid.yml`](../../.github/workflows/build-panvk-kraid.yml)).

With Rust subprojects already cached under `subprojects/`:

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

Cloud arm64 builds can be dispatched through `.github/workflows/build-panvk-kraid.yml`. The `o3` job outputs `mesa-panvk-kbase_*_arm64.deb`, `libvulkan_panfrost-kraid-o3.so` and `panvk-kbase-powerd`; `o0` outputs the debug `.so` and `panvk-kbase-powerd`; `full-o3` outputs both `.deb` packages and the GL stack. The Termux workflow is separate (see [TERMUX.md](TERMUX.md)).

## 4. Building Zink / EGL / GLX

`build.sh` builds only the Vulkan ICD by default. When modifying `src/gallium/drivers/zink/`, `kopper.c`, or `src/egl/drivers/dri2/`:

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

Test uninstalled binaries via `LD_LIBRARY_PATH` and `LIBGL_DRIVERS_PATH` before installing into `/usr/lib/aarch64-linux-gnu/`.

## 5. Unit Tests & On-Device Verification

### Host & Compiler Tests (No GPU Needed)

```bash
meson test -C build/kraid-release --suite pan-kmod-host
meson test -C build/kraid-release cs_builder_tests bifrost_tests valhall_tests
./build/kraid-release/src/panfrost/compiler/kraid/kraid_test --skip hw_tests

# Symbol and BVH compat UUID check
nm -D build/kraid-release/src/panfrost/vulkan/libvulkan_panfrost.so | grep -q vk_icdGetInstanceProcAddr
strings build/kraid-release/src/panfrost/vulkan/libvulkan_panfrost.so | grep -q panvk-bvh-v2
```

### Testing an Uninstalled ICD (`VK_DRIVER_FILES`)

Always unset `DISPLAY` and `WAYLAND_DISPLAY` for headless runs:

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

### On-Device Acceptance Suite

Use [Alhkxsj/panvk-kbase-validation](https://github.com/Alhkxsj/panvk-kbase-validation):

```bash
git clone https://github.com/Alhkxsj/panvk-kbase-validation.git
cd panvk-kbase-validation && make
./scripts/run-acceptance.sh --fast /tmp/panvk-accept-fast
./scripts/run-acceptance.sh /tmp/panvk-accept-full
```

## 6. `panvk-kbase-powerd` Operations

The driver spawns `panvk-kbase-powerd` automatically. To inspect scaling behavior in the foreground:

```bash
pkill -x panvk-kbase-powerd || true
/usr/lib/aarch64-linux-gnu/panvk-kbase-powerd --foreground --verbose
```

- **Sysfs permissions**: Needs write access to `/sys/kernel/ged/hal/custom_boost_gpu_freq`, `/sys/kernel/ged/hal/dcs_mode`, and `/sys/class/devfreq/mtk-dvfsrc-devfreq/userspace/set_freq`. Without write permissions it logs a warning and falls back to kernel DVFS without breaking Vulkan.
- **Fixed-clock A/B benchmarking**: Pin `PANVK_KBASE_MTK_PROFILE=max` to remove governor variance, then re-test under default `auto`.
- **`SIGKILL` recovery check**: Run `panvk-kbase-validation/scripts/dvfs_ddr_probe.sh`.

## 7. Pre-Commit Checklist

1. Verify GPU/memory/sync/compiler/WSI changes on `/dev/mali0` with both `-O0` (assertions on) and `-O3`, plus `VK_LAYER_KHRONOS_validation` (0 errors).
2. Run GPU benchmarks serially (no concurrent GPU jobs).
3. Clean temporary files from `/tmp` after testing.
4. Keep `apt-mark hold mesa-panvk-kbase mesa-panfrost-gl-kbase` active, and keep a known-good copy of `libvulkan_panfrost_kbase.so` and `panvk-kbase-powerd` outside the APT-managed directories so you can roll back after a regression.
