[English](README.md) | [简体中文](README.zh-CN.md) | **Termux**

# Termux

在 Termux（bionic）上构建并运行 kbase 后端，无需 chroot。

已验证：Mali-G925-Immortalis MC12，Vulkan 1.4.0，OpenGL 4.6（经 Zink）。

## 依赖

```sh
pkg install git meson ninja clang python-mako python-pyyaml \
  libdrm xorgproto libx11 libxcb libxshmfence xcb-util-keysyms \
  libdisplay-info libandroid-shmem zlib zstd libc++ libexpat \
  vulkan-loader vulkan-tools
```

## 构建

```sh
meson setup build . \
  -Dprefix=$PREFIX -Dlibdir=lib -Dplatforms=x11 \
  -Dvulkan-drivers=panfrost -Dpanfrost-kmds=kbase -Dgallium-drivers= \
  -Dopengl=false -Dgles1=disabled -Dgles2=disabled -Degl=disabled \
  -Dglx=disabled -Dllvm=disabled -Dpanfrost-disassemble=false \
  -Dc_args="-U__ANDROID__ -DMESA_DETECT_OS_NO_ANDROID -D__ANDROID_UNAVAILABLE_SYMBOLS_ARE_WEAK__" \
  -Dcpp_args="-U__ANDROID__ -DMESA_DETECT_OS_NO_ANDROID -D__ANDROID_UNAVAILABLE_SYMBOLS_ARE_WEAK__" \
  -Dc_link_args="-landroid-shmem" -Dcpp_link_args="-landroid-shmem"

ninja -C build -j2 src/panfrost/vulkan/libvulkan_panfrost.so
```

## 安装

```sh
install -m 755 build/src/panfrost/vulkan/libvulkan_panfrost.so $PREFIX/lib/
mkdir -p $PREFIX/share/vulkan/icd.d
```

`$PREFIX/share/vulkan/icd.d/panfrost_kbase_icd.aarch64.json`：

```json
{
  "file_format_version": "1.0.1",
  "ICD": {
    "library_path": "/data/data/com.termux/files/usr/lib/libvulkan_panfrost.so",
    "api_version": "1.4.0"
  }
}
```

## 环境变量

| 变量 | 值 |
| --- | --- |
| `PANVK_KBASE_DEVICE` | `/dev/mali0` |
| `PAN_KMOD_RESTRICT_TO_BACKENDS` | `kbase` |
| `PANVK_KBASE_WSI_NATIVE` | `1` |
| `PANVK_KBASE_DRI3` | `raw` |
| `VK_ICD_FILENAMES` | `$PREFIX/share/vulkan/icd.d/panfrost_kbase_icd.aarch64.json` |

系统安装有其他 Vulkan ICD 时，`VK_ICD_FILENAMES` 用于指定本驱动。

## 验证

```sh
vulkaninfo --summary
```

预期设备名包含 `Mali-G925-Immortalis MC12`（`deviceType` 为 `INTEGRATED_GPU`）。

## OpenGL / OpenGL ES

使用 Termux `mesa` 包自带的 Zink，无需构建 Gallium：

```sh
GALLIUM_DRIVER=zink glmark2-es2 -s 640x360
```

## 说明

- 构建须同时传 `-U__ANDROID__` 与 `-DMESA_DETECT_OS_NO_ANDROID`，仅前者不足。
- `-j6` 在高内存压力下可能被 OOM 终止，建议 `-j2`。
- 修改 `c_args` 触发全量重编，仅修改 `c_link_args` 只重链。
