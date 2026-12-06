`Mesa <https://mesa3d.org>`_ — PanVK ``mali_kbase`` CSF Fork
=============================================================

This repository (`Alhkxsj/mesa <https://github.com/Alhkxsj/mesa>`_) is a Mesa
``26.3.0-devel`` fork adding a standalone ``mali_kbase`` CSF backend
(``/dev/mali0``, UAPI ``1.18``–``1.30``) to PanVK, so Linux arm64 userspace
can run Vulkan 1.4 and OpenGL 4.6 / GLES 3.2 (via Zink) without kernel
DRM/``panthor``.

Primary testing hardware is **Mali-G925-Immortalis MC12** (Dimensity 9400+,
kbase r49p1), with runtime support for **Mali-G720-Immortalis MC12**
(Dimensity 9300+, kbase r44).

See `README.md <README.md>`__ for the English overview or
`docs/panvk-kbase/README.zh-CN.md <docs/panvk-kbase/README.zh-CN.md>`__ for
the Chinese overview.

Documentation
-------------

- `Overview (English) <README.md>`__ /
  `Docs Index <docs/panvk-kbase/README.md>`__ /
  `中文说明 <docs/panvk-kbase/README.zh-CN.md>`__
- `Branches (中文) <docs/panvk-kbase/BRANCHES.md>`__
- `Architecture & Env Vars (中文) <docs/panvk-kbase/ARCHITECTURE.md>`__
- `Development, CI & Packaging (中文) <docs/panvk-kbase/DEVELOPMENT.md>`__
- `Status & Benchmarks (中文) <docs/panvk-kbase/STATUS.md>`__
- `Changelog (中文) <docs/panvk-kbase/CHANGELOG.md>`__
- `Roadmap & Upstream Diff (中文) <docs/panvk-kbase/ROADMAP.md>`__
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
