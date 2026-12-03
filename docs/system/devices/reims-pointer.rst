.. SPDX-License-Identifier: GPL-2.0-or-later

Reims pointer edges
===================

The downstream ``reims-graphics-pci`` device accepts two optional properties:

``tablet-right-edge-head=N``
  Preserve the tablet's maximum X endpoint on head N. Other heads keep their
  last-pixel endpoint, preventing macOS from wrapping a drag to the next head.
  Set N to the outermost right head in the guest's display arrangement. The
  default disables this adjustment.

``dock-pressure=on``
  At a bottom edge away from corners, send bounded relative downward motion
  to let macOS reveal its hidden Dock. This requires an additional
  ``usb-mouse,motion-only=on`` alongside the tablet. The mouse accepts relative
  motion without receiving buttons, which stay with the tablet. Pressure stops
  on button input or leaving the edge, and after 32 pulses at 80 ms intervals.
  Disabled by default.

For example, for two heads arranged left to right with head 1 at the right::

  -device reims-graphics-pci,displays=2,tablet-right-edge-head=1,dock-pressure=on
  -device usb-tablet
  -device usb-mouse,motion-only=on

These properties do not change the guest's display arrangement or enable mesh
shading. Existing command lines retain their pointer behavior.
