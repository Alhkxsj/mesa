Mesa — PanVK and Panfrost on ``mali_kbase``
===========================================

This repository (`Alhkxsj/mesa <https://github.com/Alhkxsj/mesa>`_) is an
independent Mesa ``26.3.0-devel`` fork that adds a ``mali_kbase`` CSF backend
(``/dev/mali0``, UAPI ``1.12``–``1.38``) to PanVK, Zink and the native
Gallium Panfrost driver. It runs on Arm's vendor kernel driver without
DRM/``panthor``, on Debian 13 arm64 (chroot or container) and Termux
(Bionic).

The current release is `kbase-20261208 <https://github.com/Alhkxsj/mesa/releases/tag/kbase-20261208>`_ (updated 2026-12-18). The Debian package is ``20261218-2``, built from the ``kbase-20261208`` tag;
the Termux package is ``termux20261218.7``, built by CI from the ``termux``
branch. The release page contains the packages, checksums, exact source
commits and the full GPU/UAPI support table. The ``kbase-20261208`` tag points
to the Debian package source commit.

Primary testing hardware is Mali-G925-Immortalis MC12 (Dimensity 9400+,
kbase r49p1, UAPI 1.30), with runtime support for Mali-G720-Immortalis MC12
(Dimensity 9300+, kbase r44, UAPI 1.21). UAPI 1.18–1.30 has hardware
validation on these GPUs. UAPI 1.12–1.17 (Pixel 7, Mali-G710) and 1.35–1.38
(Mali-G1, Pixel 9 Mali-G715) are implemented from vendor kernel headers and
covered by host-mock tests only.

KRAID Rust is the default shader compiler for CSF Valhall when it is built
in; the Debian package profile sets ``PAN_USE_KRAID=all``. OpenGL 4.6 /
GLES 3.2 is provided by Zink, and native Gallium Panfrost is available on
the Debian packages as an option.

See `README.md <README.md>`__ for the English overview or
`docs/panvk-kbase/README.zh-CN.md <docs/panvk-kbase/README.zh-CN.md>`__ for
the Chinese overview.

Documentation
-------------

- `Overview (English) <README.md>`__ /
  `Docs Index <docs/panvk-kbase/README.md>`__ /
  `中文说明 <docs/panvk-kbase/README.zh-CN.md>`__
- `Branches <docs/panvk-kbase/BRANCHES.md>`__
- `Architecture & Env Vars <docs/panvk-kbase/ARCHITECTURE.md>`__
- `Development, CI & Packaging <docs/panvk-kbase/DEVELOPMENT.md>`__
- `Status & Benchmarks <docs/panvk-kbase/STATUS.md>`__
- `Changelog <docs/panvk-kbase/CHANGELOG.md>`__
- `Roadmap & Upstream Diff <docs/panvk-kbase/ROADMAP.md>`__
- `Termux <docs/panvk-kbase/TERMUX.md>`__
- `Licensing <docs/panvk-kbase/LICENSING.md>`__
- Companion validation suite:
  `Alhkxsj/panvk-kbase-validation <https://github.com/Alhkxsj/panvk-kbase-validation>`__

Notice
------

This fork is not affiliated with upstream Mesa, Arm, MediaTek, or Khronos
(``conformanceVersion = 0.0.0.0``). New code is MIT-licensed and inherited
Mesa files keep their original copyright and SPDX headers; see
`docs/panvk-kbase/LICENSING.md <docs/panvk-kbase/LICENSING.md>`__.

Upstream Mesa lives at https://gitlab.freedesktop.org/mesa/mesa. Do not report
issues from this fork to upstream Mesa.
