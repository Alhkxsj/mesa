`Mesa <https://mesa3d.org>`_ - The 3D Graphics Library
======================================================

PanVK kbase fork
----------------

This tree is a fork of Mesa that adds a PanVK backend for Arm's
``mali_kbase`` CSF kernel driver (``/dev/mali0``). It targets
Mali-G925-Immortalis MC12 hardware and is tested on Debian arm64 in a
chroot. It is not part of upstream Mesa.

Build with ``./build.sh`` from the top of the tree. The build profiles,
package layout, runtime variables, architecture, and current test
results are documented in
`docs/panvk-kbase/README.md <docs/panvk-kbase/README.md>`__.

The fork's new code is MIT. Mesa-derived files keep their original
copyright and SPDX headers. See
`docs/panvk-kbase/LICENSING.md <docs/panvk-kbase/LICENSING.md>`__.

Source
------

This repository lives at https://gitlab.freedesktop.org/mesa/mesa.
Other repositories are likely forks, and code found there is not supported.


Build & install
---------------

You can find more information in our documentation (`docs/install.rst
<https://docs.mesa3d.org/install.html>`_), but the recommended way is to use
Meson (`docs/meson.rst <https://docs.mesa3d.org/meson.html>`_):

.. code-block:: sh

  $ meson setup build
  $ ninja -C build/
  $ sudo ninja -C build/ install

Support
-------

Many Mesa devs hang on IRC; if you're not sure which channel is
appropriate, you should ask your question on `OFTC's #dri-devel
<irc://irc.oftc.net/dri-devel>`_, someone will redirect you if
necessary.
Remember that not everyone is in the same timezone as you, so it might
take a while before someone qualified sees your question.
To figure out who you're talking to, or which nick to ping for your
question, check out `Who's Who on IRC
<https://dri.freedesktop.org/wiki/WhosWho/>`_.

The next best option is to ask your question in an email to the
mailing lists: `mesa-dev\@lists.freedesktop.org
<https://lists.freedesktop.org/mailman/listinfo/mesa-dev>`_


Bug reports
-----------

If you think something isn't working properly, please file a bug report
(`docs/bugs.rst <https://docs.mesa3d.org/bugs.html>`_).


Contributing
------------

Contributions are welcome, and step-by-step instructions can be found in our
documentation (`docs/submittingpatches.rst
<https://docs.mesa3d.org/submittingpatches.html>`_).

Note that Mesa uses gitlab for patches submission, review and discussions.
