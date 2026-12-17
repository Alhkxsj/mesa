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

Documentation
-------------

Full documentation (English and 中文) is in
`docs/panvk-kbase/README.md <docs/panvk-kbase/README.md>`__:

- `Branches and tags <docs/panvk-kbase/BRANCHES.md>`__ — branch roles, release tags and sync rules
- `Architecture and environment variables <docs/panvk-kbase/ARCHITECTURE.md>`__ — backend design, ``powerd``, ray tracing and runtime switches
- `Development and packaging <docs/panvk-kbase/DEVELOPMENT.md>`__ — code map, builds, tests, CI and ``.deb`` packaging
- `Status <docs/panvk-kbase/STATUS.md>`__ — current release, validation results and open gaps
- `Changelog <docs/panvk-kbase/CHANGELOG.md>`__ — release history and driver hash chain
- `Roadmap <docs/panvk-kbase/ROADMAP.md>`__ — open work and differences from upstream Mesa
- `Termux <docs/panvk-kbase/TERMUX.md>`__ — Termux installation, OpenGL and build notes
- `Licensing <docs/panvk-kbase/LICENSING.md>`__ — MIT licensing, SPDX headers and third-party dependencies
- Related repo: `Alhkxsj/panvk-kbase-validation <https://github.com/Alhkxsj/panvk-kbase-validation>`__ — on-device acceptance, ray-tracing, DVFS and VVL tests

Notice
------

This fork is not affiliated with upstream Mesa, Arm, MediaTek, or Khronos
(``conformanceVersion = 0.0.0.0``). New code is MIT-licensed and inherited
Mesa files keep their original copyright and SPDX headers; see
`docs/panvk-kbase/LICENSING.md <docs/panvk-kbase/LICENSING.md>`__.

Upstream Mesa lives at https://gitlab.freedesktop.org/mesa/mesa. Do not report
issues from this fork to upstream Mesa.
