`Mesa <https://mesa3d.org>`_ — PanVK ``mali_kbase`` CSF Fork
=============================================================

Overview
--------

This repository (`Alhkxsj/mesa <https://github.com/Alhkxsj/mesa>`_) is a
production-tested Mesa ``26.3.0-devel`` fork implementing a standalone
**PanVK Vulkan 1.4** backend for Arm's vendor ``mali_kbase`` CSF kernel
driver (``/dev/mali0``, UAPI ``1.18``–``1.30``), without requiring kernel
DRM/``panthor``.

Key highlights on **main** (primary target & full on-device verification on
**Immortalis-G925 MC12** / Dimensity 9400+, with runtime support for
**Immortalis-G720 MC12** / Dimensity 9300+):

- **Vulkan 1.4 · 195 Device Extensions** + OpenGL 4.6 / GLES 3.2 via Zink.
- **Dual Valhall Compilers**: Bifrost (default) + **KRAID** Rust compiler
  (runtime selectable via ``PAN_USE_KRAID=all|cs|vs,fs``), built in arm64
  GitHub Actions CI (``.github/workflows/build-panvk-kraid.yml``).
- **100% GPU Compute Ray Tracing**: ``VK_KHR_acceleration_structure``,
  ``VK_KHR_ray_query``, ``VK_KHR_ray_tracing_position_fetch``, and
  ``VK_KHR_deferred_host_operations`` (zero CPU fallback; 730/730 KRAID CTS
  PASS; 212.9 FPS / 472.3 MRays/s on 1280×720 multi-bounce ray tracing).
- **Hardware-Native Valhall Features**: Native ASTC 3D (30 formats), Native HW
  VRS (``VK_KHR_fragment_shading_rate``), 4-stream GS/XFB, Multiview GS/TES,
  PatchList Restart, GPU Compute BC1–BC7 decoding, and MediaTek GED/DCS/LPDDR5X
  dynamic DVFS + SLC (``group 6``).

Branch Selection
----------------

Different branches target distinct runtime environments and SoCs. See
`docs/panvk-kbase/BRANCHES.md <docs/panvk-kbase/BRANCHES.md>`__ for the full
branch & tag matrix:

- ``main`` — **Primary development & release branch** (Debian/glibc arm64
  chroot; primary target **Immortalis-G925 MC12**, runtime-compatible with
  Immortalis-G720 MC12; KRAID, Batch 1–3 incl. GPU Ray Tracing).
- ``dimensity-9300`` — **Dimensity 9300+ (Immortalis-G720 MC12, kbase r44)
  bring-up & tuning branch** (core platform patches consolidated into ``main``).
- ``termux`` — **Android Termux native (Bionic libc) branch** (primary target
  **Immortalis-G925 MC12**; ``termux`` / ``adpkg`` packaging layer; snapshot
  tagged ``termux-26.3.0-devel``).

Documentation
-------------

- `English Entry Point <docs/panvk-kbase/README.md>`__ |
  `简体中文入口 <docs/panvk-kbase/README.zh-CN.md>`__
- `Branch & Tag Topology <docs/panvk-kbase/BRANCHES.md>`__
- `Architecture & Runtime Reference <docs/panvk-kbase/ARCHITECTURE.md>`__
- `Development, CI & Packaging <docs/panvk-kbase/DEVELOPMENT.md>`__
- `Release Status & Benchmarks <docs/panvk-kbase/STATUS.md>`__
- `Roadmap & Upstream Diff <docs/panvk-kbase/ROADMAP.md>`__
- `Licensing Policy <docs/panvk-kbase/LICENSING.md>`__
- Companion Validation Suite:
  `Alhkxsj/panvk-kbase-validation <https://github.com/Alhkxsj/panvk-kbase-validation>`__

Notice & Upstream Mesa
----------------------

This project is an independent fork and is **not** affiliated with upstream
Mesa, Arm, MediaTek, or Khronos (``conformanceVersion = 0.0.0.0``). New fork
code is MIT-licensed; inherited Mesa files retain their original copyright and
SPDX headers (`docs/panvk-kbase/LICENSING.md <docs/panvk-kbase/LICENSING.md>`__).

Upstream Mesa lives at https://gitlab.freedesktop.org/mesa/mesa. Please do not
report fork-specific issues to upstream Mesa.
