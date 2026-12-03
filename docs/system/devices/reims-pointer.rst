.. SPDX-License-Identifier: GPL-2.0-or-later

Reims pointer edges
===================

The downstream ``reims-graphics-pci`` device accepts an optional property:

``tablet-right-edge-head=N``
  Preserve the tablet's maximum X endpoint on head N. Other heads keep their
  last-pixel endpoint, preventing macOS from wrapping a drag to the next head.
  Set N to the outermost right head in the guest's display arrangement. The
  default disables this adjustment.

For example, for two heads arranged left to right with head 1 at the right::

  -device reims-graphics-pci,displays=2,tablet-right-edge-head=1
  -device usb-tablet

The property does not change the guest's display arrangement or enable mesh
shading. Existing command lines keep their pointer behavior.
