[English](README.md) | [简体中文](README.zh-CN.md) | [分支拓扑](BRANCHES.md) | [架构与参数](ARCHITECTURE.md) | [开发与CI](DEVELOPMENT.md) | [状态与数据](STATUS.md) | [路线图](ROADMAP.md) | [许可证](LICENSING.md)

# 开发规范、CI 构建、真机验收与排障手册

---

## 1. 核心工程纪律与证据分级（E1–E5）

1. **真实 Mali GPU 原生执行（零虚假回退）**：严禁使用 CPU 模拟、软件绕过、伪造成功返回值或削弱同步/缓存一致性冒充通过；CPU/mock 仅限隔离宿主单元测试。
2. **闭源同机实证原则**：凡闭源 r49p1 在同机已验证成功的硬件能力均按原生能力攻关；经寄存器或内核 ioctl 探针证实硬件/内核不支持的能力（见 [ARCHITECTURE.md §4](ARCHITECTURE.md)）显式记录并跳过。
3. **五级真实证据标准（E1–E5）**：
   - **E1（GPU 精确预言机）**：数值/像素逐 bit 读回校验（双队列时间戳 `64/64`、Cached BO `mismatches=0`、1280×720 GPU 光追 6 项语义像素 + Bifrost/KRAID 0 差异比对）。
   - **E2（长稳与生命周期）**：A–E 1,600 轮像素回归、600s 原生 X11 DRI3 逐帧捕获零黑帧、`VkDevice`/Swapchain 零 FD 泄漏。
   - **E3（Khronos Vulkan CTS）**：`deqp-vk` 逐用例实测，`Fail = 0` 且每套 `Passed > 0`（`NotSupported` 不可计为 Pass；不宣称官方认证）。
   - **E4（内核与硬件遥测）**：私有 kbase ioctl 对照内核源码，DVFS/DDR 频率通过实机 sysfs（`mtk-dvfsrc-devfreq/cur_freq`、`ged/hal/current_freqency`、`dcs_mode`）抓样验证。
   - **E5（双档构建 + 严格 VVL + 哈希锁定）**：`-O0`（全断言）与 `-O3` 同步构建（均含 KRAID）、`VK_LAYER_KHRONOS_validation` `0 Errors`、4 档 API 版本回退及 SHA-256 Pin 校验。
4. **串行 GPU 执行与冻结件保护**：所有真机 GPU 测试严格串行运行；开发机上的首代冻结件（`mesa-port-backups/release/frozen/libvulkan_panfrost.so`，SHA-256 `f111a22a…`）永不覆盖或删除，禁止用 `ALLOW_SO_CHANGE=1` 绕过 Pin 核验。
5. **分支与 Git 纪律**：修改前先核对 [BRANCHES.md](BRANCHES.md) 确认目标分支；未获明确指令不执行破坏性 git 操作。

---

## 2. 构建与单元测试

### 2.1 本地构建与宿主单测（`./build.sh`）

```bash
# 依赖自检
./build.sh --check-deps

# 编译 -O3 / -O0 双档并执行 87 项 pan-kmod-host 宿主单测（自动清洗 PANVK_KBASE_* 环境）
./build.sh --profile both --test

# 追加编译器单测（Bifrost + Valhall）
meson test -C ../mesa-port-builds/drivers-kbase --print-errorlogs bifrost_tests valhall_tests
```

> **为何需要清洗环境？** `/etc/profile.d/panvk-kbase.sh` 在登录 shell 中导出了 `PANVK_KBASE_WSI_NATIVE=1`，而 `panvk_kbase_device` 单测校验的是默认无 WSI 扩展表。`./build.sh --test` 已自动 `env -u PANVK_KBASE_*`。

### 2.2 云端 arm64 KRAID CI（GitHub Actions）

工作流 [`.github/workflows/build-panvk-kraid.yml`](../../.github/workflows/build-panvk-kraid.yml) 在 `ubuntu-24.04-arm` + `debian:trixie` 容器中并行构建 **`o3`**（`-Doptimization=3 -Db_ndebug=true`）与 **`o0`**（`-Doptimization=0 -Ddebug=true`）两档 KRAID（`-Dpanfrost-rust=true` + `-DPANVK_HAS_RT=1`）产物，并自动执行 `pan-kmod-host`（87/87）、`bifrost_tests`、`valhall_tests` 与 `kraid_test`：

```bash
# 触发云端 KRAID 双档构建
gh workflow run build-panvk-kraid.yml --ref main

# 监控并下载双档产物
gh run list --workflow=build-panvk-kraid.yml --limit 3
gh run download <RUN_ID> -D /tmp/ci-kraid
```

下载后建议核验 RT 与 KRAID 符号已正确编入：
```bash
strings /tmp/ci-kraid/panvk-kbase-kraid-o3-arm64/libvulkan_panfrost-kraid-o3.so | grep -c panvk-bvh-v1
strings /tmp/ci-kraid/panvk-kbase-kraid-o3-arm64/libvulkan_panfrost-kraid-o3.so | grep -c PAN_USE_KRAID
```

---

## 3. 真机验证（配套独立验证仓库）

端到端验收与诊断脚本维护在独立开源仓库 **[Alhkxsj/panvk-kbase-validation](https://github.com/Alhkxsj/panvk-kbase-validation)**：

```bash
git clone https://github.com/Alhkxsj/panvk-kbase-validation.git
cd panvk-kbase-validation && make

# 1. 预检（哈希、探针、sysfs 写权限与外部 CTS 发现，不触碰 GPU）
./scripts/run-acceptance.sh --check

# 2. 快速全链路验收（约 1 分钟：195 扩展 + DVFS/DDR + 1280×720 光追 Bifrost/KRAID/VVL + Batch 1–3 CTS + vkmark + 15s X11 DRI3）
./scripts/run-acceptance.sh --fast /tmp/accept-fast

# 3. 完整发布长稳验收（约 15 分钟：含 1,600 轮 A–E 回归、10,000+ CTS 与 600s X11 DRI3 窗采）
./scripts/run-acceptance.sh /tmp/accept-full

# 4. 8 阶段深度诊断（含 -O0 KRAID 断言、VVL 双路径门禁、真实 GPU/DDR 频率采样与 strace 剖析）
./scripts/diagnose-driver.sh
```

> 如需运行 Khronos CTS 阶段，将 `PANVK_CTS_DIR` 指向本地 `deqp-vk` 目录（如 `export PANVK_CTS_DIR=/path/to/cts`）即可自动启用。

---

## 4. 打包、Pin 轮换与 APT 锁包

```bash
# 1. 打出本地 .deb（或基于 CI KRAID -O3 产物打包）
./build.sh --deb /path/to/packages

# 2. 安装并锁包，防止 apt upgrade 被 Debian 上游 mesa-vulkan-drivers 覆盖
sudo dpkg -i /path/to/packages/mesa-panvk-kbase_*_arm64.deb
sudo apt-mark hold mesa-panvk-kbase
```

APT Pin 配置位于 `/etc/apt/preferences.d/99-pin-panvk-kbase`：
- `mesa-panvk-kbase`：`Pin-Priority: 1001`
- `mesa-vulkan-drivers`：`Pin-Priority: -1`

每次发布新包时按顺序更新：`prev-expected-so.sha256` ← 原 `expected-so.sha256` ← 新 `-O3` KRAID SHA-256，同步归档 `-O3` / `-O0` 并更新 [STATUS.md](STATUS.md) 与 [ROADMAP.md](ROADMAP.md)。

---

## 5. 常见故障排障手册

| 现象 | 根因 | 解决方案 |
|---|---|---|
| 无窗口 CTS `device_extension_dependencies` 失败 | Debian Trixie `libvulkan1` 为 `1.4.309`，早于 `VK_KHR_surface_maintenance1`（`1.4.326`），开启 `PANVK_KBASE_WSI_NATIVE=1` 时 loader 会裁剪扩展。 | 跑无窗口 CTS 时取消 `PANVK_KBASE_WSI_NATIVE` 与 `PANVK_KBASE_DRI3`（`run-acceptance.sh` 已自动处理）。 |
| `meson test` 报 2 项扩展表断言失败 | Shell 继承了 `/etc/profile.d/panvk-kbase.sh` 导出的 `PANVK_KBASE_WSI_NATIVE=1`。 | 使用 `./build.sh --test` 或手动 `env -u PANVK_KBASE_WSI_NATIVE`。 |
| 运行期 DDR 未拉到 `9,594 MHz` 且日志出现 `mesa_logw` | `/sys/class/devfreq/mtk-dvfsrc-devfreq/userspace/set_freq` 权限不可写，或进程名在桌面壳低功耗名单内。 | 运行 `./scripts/dvfs_ddr_probe.sh` 检查节点权限；必要时加 `PANVK_KBASE_MTK_BOOST=1` 强制提频。 |
| `eglinfo` / `glmark2-es2` 段错误（SIGSEGV） | 存在残留未受管 `/usr/share/glvnd/egl_vendor.d/99_libhybris.json`。 | 备份并移除 `99_libhybris.json`，仅保留 `50_mesa.json`。 |
| `vulkaninfo` 报 `VK_ERROR_INCOMPATIBLE_DRIVER` 或崩溃 | `/usr/share/vulkan/icd.d/` 或 `implicit_layer.d/` 残留第三方 `wrapper_icd` 或旧 WSI layer。 | 确保 `icd.d/` 下仅保留 `panfrost_kbase_icd.aarch64.json`。 |
| `DISPLAY=:1` 无法连接或无 DRI3 | Termux:X11 未启动，或未绑定 `/tmp/.X11-unix`。 | 拉起 `termux-x11 :1`，执行 `DISPLAY=:1 xdpyinfo -queryExtensions \| grep -E 'DRI3\|Present'` 确认。 |
