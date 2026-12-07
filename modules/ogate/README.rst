Open Gate prototype (single 4-byte patch)
=========================================

Rewrites the 4096 "vertical size" constant in Prima::ShootVsizeSetting
(0xE0C9C110, the mode 2 / subarg 6 branch) to a user value, through the
multi-page MMU pool. One instruction, revertible, and it logs what the ROM
lookup returns before and after so the effect is measurable.

:Author: qemu-r8 project
:License: GPL
:Summary: Open Gate prototype: patch the vertical-size constant
