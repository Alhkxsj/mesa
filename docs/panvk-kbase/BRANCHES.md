[English](README.md) | [简体中文](README.zh-CN.md) | [分支拓扑](BRANCHES.md) | [架构与参数](ARCHITECTURE.md) | [开发与CI](DEVELOPMENT.md) | [状态与数据](STATUS.md) | [路线图](ROADMAP.md) | [许可证](LICENSING.md)

# 分支与发布标签拓扑（Branch & Tag Topology）

本仓库（`Alhkxsj/mesa`）面向多种 Arm Mali `mali_kbase` 运行环境（Debian/glibc chroot、Android Termux 原生 Bionic、天玑 9400+ / 9300+）。**不同分支对应不同的目标系统、C 库与验证范围**，切出源码或打补丁前请先按本表确认。

---

## 1. 活跃分支总览

| 分支 | 维护者 | 状态 | 目标平台 / C 库 | 主目标硬件（及兼容范围） | 核心差异与定位 |
|---|---|---|---|---|---|
| **`main`** | **@Alhkxsj**（合入 **@fengyun-shaohua** 平台优化） | **主线（推荐）** | **Linux arm64 glibc**（Debian 13 Trixie chroot / 桌面容器） | **主目标：Immortalis-G925 MC12（天玑 9400+，r49p1 / UAPI 1.30）**；运行时兼容 Immortalis-G720 MC12（天玑 9300+，r44 / UAPI ≥ 1.18） | **最全、最新特性主干**：以 G925 为主开发与验收平台，并已合入 `dimensity-9300` 核心平台优化；内置 **KRAID** Rust 编译器与 arm64 CI；含 BC1–BC7 GPU 软解、Batch 1–2（ASTC 3D / 原生 VRS / 4 流 GS / Multiview GS·TES）、**Batch 3 纯 GPU 光追（195 扩展）** 与 MTK GED/DCS/LPDDR5X DVFS。 |
| **`dimensity-9300`** | **@fengyun-shaohua** | **平台适配 / 协维分支** | Linux arm64 glibc（Debian / Anland 容器） | **Immortalis-G720 MC12（天玑 9300+ / MT6989，kbase r44 / UAPI 1.21）** | 天玑 9300+ 真机调试与提频适配分支（引入 G720 ID、r44 WSI KCPU fence opt-in、MTK GED/DDR 提频、`cntvct_el0 + 4×ISB` 自旋、X11 `IMMEDIATE` 6 缓冲、Valhall 64-bit split 去重）。上述核心提交均已合入 `main`；仅保留 `PANVK_FORCE_BC` 兼容开关等少量 9300 专属实验提交。 |
| **`termux`** | **@Alhkxsj** | **Termux 原生（Bionic）分支** | **Android Termux 原生（Bionic libc，非 chroot）** | **主目标：Immortalis-G925 MC12**（Valhall `mali_kbase` CSF） | 在 `20261203-5`（`ccb8bdf`）基线上叠加 **Termux/Bionic 原生适配层**（`6ef838e`：Bionic 头文件/符号兼容、无 glibc 依赖、适配 Termux 与 `adpkg` 打包体系）。尚未同步 `main` 后续的 KRAID、Batch 1–3 与光追提交；需在 Termux 原生环境运行时选用。 |

---

## 2. 里程碑标签（Tags）说明

| Tag | 指向提交 | 对应分支 | 适用场景 |
|---|---|---|---|
| **`debian-13-26.3.0-devel`** | `ccb8bdf` | `main` 历史快照（`20261203-5`） | Debian 13 arm64 稳定基线（含 BC1–BC7 GPU 解码、Valhall 延迟隐藏、CSF CPU 热路径优化、Slab 缓存；引入 KRAID 与 Batch 1–3 前的纯 C/Bifrost 快照）。 |
| **`termux-26.3.0-devel`** | `6ef838e` | `termux` | Termux 原生（Bionic）可构建快照（基于 `debian-13-26.3.0-devel` + Bionic 兼容层）。 |
| **`g925-adpkg-26.3.0-devel`** | `6ef838e` | `termux` | 面向 Mali-G925 的 `adpkg` 分发打包快照（与 `termux-26.3.0-devel` 指向同一源码树）。 |

---

## 3. 快速选型决策树（Which Branch Should I Use?）

```text
你的运行环境是什么？
├── Debian / Ubuntu arm64 (glibc chroot / Linux 容器 / Anland)
│   ├── 天玑 9400 / 9400+ (Mali-G925)  ──────────────────▶ 使用 main（完整 195 扩展 + KRAID + 光追）
│   └── 天玑 9300 / 9300+ (Mali-G720)
│       ├── 需要最新特性 / KRAID / ASTC 3D / VRS / 光追 ─▶ 使用 main（已兼容 G720 + r44 + DVFS）
│       └── 仅复现 9300 历史调优或需 PANVK_FORCE_BC ─────▶ 参考 dimensity-9300
└── Android Termux 原生环境（Bionic libc，非 chroot） ───▶ 使用 termux（或 rebase 6ef838e 到 main）
```

---

## 4. 分支治理与同步策略

1. **上游 Mesa 分叉基线**：
   - 分叉起点：上游 Mesa `e54b94fd`（2026-10-14，`26.3.0-devel`）。
   - 精选回迁：已将上游至 `be9c2e25`（2026-12-02）期间全部高收益性能/正确性补丁（含 `max_threads` 修复、CSE 前置向量化、`fpow` 展开、`VK_EXT_descriptor_buffer`、宽 FP16 Cooperative Matrix、硬件 YUV422、Tiler OOM FBD 保护、WSI 稳定性与 KRAID 编译器）回迁至 `main`（详见 [ROADMAP.md](ROADMAP.md)）。
2. **`dimensity-9300` → `main` 合入原则**：
   - 凡经真机验证对 Valhall/MTK kbase 通用的优化（DVFS、自旋等待、WSI 合并、编译器优化）统一合入 `main`，避免双线漂移；
   - `main` 通过 `prod_id`（`PAN_PROD_ID(12, 8, 0)` G720 / `PAN_PROD_ID(13, 8, 0)` G920·G925）与 kbase UAPI 版本（`>= 1.18`）运行时自动适配两代芯片。
3. **`termux` 分支维护原则**：
   - `termux` 与 `main` 的核心差异集中在 Bionic 兼容补丁（`6ef838e`）；后续将 Termux 原生版升级到 `main`（含 KRAID 与 Batch 1–3）时，建议在独立分支上将 `6ef838e` cherry-pick / rebase 至最新 `main` 并验证 Bionic 交叉编译。
4. **配套仓库关联**：
   - **独立真机验证与基准套件**：[Alhkxsj/panvk-kbase-validation](https://github.com/Alhkxsj/panvk-kbase-validation)（跨分支通用，支持自动探测系统 ICD、Pin 候选库与外部 CTS）。
   - **Wayland 零拷贝显示桥接**：[Alhkxsj/anland (`feat/mtk-mali-kbase`)](https://github.com/Alhkxsj/anland)（天玑 Mali-kbase 零拷贝显示链路）。
