[English](README.md) | [简体中文](README.zh-CN.md) | [Termux](TERMUX.md)

# 开发规范、测试与发布流程

## 1. 开发约束

1. **真实 Mali GPU 原生执行**：禁止用 CPU 模拟、软件回退、伪造成功返回值、削弱同步/缓存一致性或规避测试来冒充通过。CPU/mock 仅限隔离宿主单元测试。
2. **闭源真机成功即按硬件原生能力处理**：对闭源 r49p1 在同机已跑通的特性，缺口归因于未复现私有协议或未接线，不随意归咎硬件缺失；尚未有原生性能方案前，特性保持默认关闭（opt-in）。
3. **真实证据分级（E1–E5）**：
   - **E1**：GPU 数值/像素精确读回（如双队列时间戳 `64/64`、Cached BO `mismatches=0`）。
   - **E2**：长稳/帧级证据（A–E 1,600 轮像素回归 + 600 秒原生 X11 逐帧窗采与 GPU 读回零黑帧）。
   - **E3**：Khronos Vulkan-CTS（`deqp-vk`）逐用例结果（`Fail=0`，NSUP 不可算 Pass；不宣称官方一致性认证，`conformanceVersion=0.0.0.0`）。
   - **E4**：涉及私有 kbase ioctl / 固件语义时，须附内核 UAPI 或厂商实测字段级对照。
   - **E5**：双构建（`-O0` 与 `-O3`）同步构建、版本回退校验与 SHA-256 绑定。
4. **串行 GPU 测试与保护冻结件**：所有 GPU 测试严格串行执行并保留原始输出。首代冻结件（`$WORKSPACE/mesa-port-backups/release/frozen/libvulkan_panfrost.so`，SHA-256 `f111a22a…`）只存在于开发机，不应覆盖或删除；重新构建后不要用 `ALLOW_SO_CHANGE=1` 绕过 Pin 核验。
5. **版本控制纪律**：在未获明确指示前，不对源码仓库执行破坏性 git 操作（`git stash` / `git checkout` / `git push`）。

---

## 2. 日常开发与测试流程

### 2.1 编译与宿主单元测试

> Termux 原生构建见 [TERMUX.md](TERMUX.md)。

```bash
# 编译双构建并跑 132 项宿主单元测试（自动清洗环境，不受 /etc/profile.d 影响）
./build.sh --profile both --test
```

> **为什么需要清洗环境？** `/etc/profile.d/panvk-kbase.sh` 会在登录 shell 中自动导出 `PANVK_KBASE_WSI_NATIVE=1` 等变量；而 `panvk_kbase_device` / `panvk_kbase_physical_device` 宿主单测验证默认无 WSI 扩展表。`./build.sh --test` 已内置 `env -u PANVK_KBASE_*`。

### 2.2 真机验收（可选）

仓库不包含验收脚本。开发机上如果保留了 `mesa-port-backups`
（`$WORKSPACE` 指放置它的目录），可以在替换发布候选后做端到端复验：

```bash
# 仅核对哈希与资产完整性（不触碰 GPU）
"$WORKSPACE/mesa-port-backups/validation/run-acceptance.sh" --check

# 完整验收（需 /dev/mali0 及具备 DRI3/Present 的 DISPLAY=:1）
"$WORKSPACE/mesa-port-backups/validation/run-acceptance.sh" \
    "/tmp/acceptance-$(date +%Y%m%d-%H%M%S)"
```

这些脚本和资产不在本仓库中，公开构建不需要它们。

### 2.3 打包、安装与 APT 锁包

```bash
# 1. 打出本地 .deb（默认落盘到 ./build/packages/，或指定输出目录）
./build.sh --deb /path/to/output

# 2. 安装并锁包，防止 apt upgrade 用上游 mesa-vulkan-drivers 覆盖
sudo dpkg -i /path/to/output/mesa-panvk-kbase_*_arm64.deb
sudo apt-mark hold mesa-panvk-kbase
```

APT 优先级锁定文件位于 `/etc/apt/preferences.d/99-pin-panvk-kbase`：
- `mesa-panvk-kbase`: `Pin-Priority: 1001`
- `mesa-vulkan-drivers`: `Pin-Priority: -1`

---

## 3. 常见环境问题排查

| 现象 | 根因 | 处理方式 |
|---|---|---|
| 无窗口 CTS `dEQP-VK.info.device_extension_dependencies` 失败 | Debian Trixie `libvulkan1` 为 `1.4.309`，早于 `VK_KHR_surface_maintenance1`（`1.4.326`），开启 `PANVK_KBASE_WSI_NATIVE=1` 时 loader 会裁剪该扩展。 | 跑无窗口 CTS 时取消 `PANVK_KBASE_WSI_NATIVE` 和 `PANVK_KBASE_DRI3`（`run-acceptance.sh` 已处理）。 |
| `meson test` 有 2 项扩展表断言失败 | 登录 shell 继承了 `/etc/profile.d/panvk-kbase.sh` 导出的 `PANVK_KBASE_WSI_NATIVE=1`。 | 直接使用 `./build.sh --test`，或手动 `env -u PANVK_KBASE_WSI_NATIVE ...`。 |
| `eglinfo` / `glmark2-es2` 段错误（SIGSEGV） | 残留未受包管理的 `/usr/share/glvnd/egl_vendor.d/99_libhybris.json`。 | 备份并移除 `99_libhybris.json`，仅保留 `50_mesa.json`。 |
| `vulkaninfo` 报 `VK_ERROR_INCOMPATIBLE_DRIVER` 或崩溃 | `/usr/share/vulkan/icd.d/` 或 `implicit_layer.d/` 残留第三方 `wrapper_icd` / `VkLayer_window_system_integration`。 | 确保 `/usr/share/vulkan/icd.d/` 下仅保留 `panfrost_kbase_icd.aarch64.json`。 |
| `DISPLAY=:1` 找不到 X11 socket | Termux:X11 未启动，或重启后未挂载 `/tmp/.X11-unix`。 | 拉起 `termux-x11 :1`，确认 `/tmp/.X11-unix/X1` 存在且 `DISPLAY=:1 xdpyinfo -queryExtensions` 包含 `DRI3` 与 `Present`。 |
