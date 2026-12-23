6K movie (experimental)
=======================

HEVC 10-bit MP4 wider than 4K with Canon's own encoder (5952x2176: black LiveView so far)

:Author: qemu-r8 project
:License: GPL
:Summary: EXPERIMENT: 5952x2176 24/25p 10-bit MP4 on the EOS R8 (1.5.0)

Independent of the ``ogate`` module; the two cannot be active together.
Always starts OFF. OFF or a power cycle gives back Canon's code.

See ``docs/OG6K_NATIVE_MP4.md`` for how it works, what is not proven yet and
the test procedure. ``gen_tables.py`` generates ``og6k_tables.h`` from a ROM
dump and checks every stock value.
