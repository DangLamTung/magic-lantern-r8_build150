Open Gate 4K
============

Records the full 3:2 sensor area at 3840x2560

:Author: qemu-r8 project
:License: GPL
:Summary: Open Gate 3:2 and widescreen movie presets, 8-bit and 10-bit (EOS R8 1.5.0)

Menu ``Movie > Open Gate``. Select the Canon movie mode first, then the preset.
Presets are refused while recording. A reboot restores Canon's settings.

Known issues: 10-bit clips show 64-row stripes (see ``ogqpmax``), and
autofocus is slower than stock and hunts. Do not use together with
``xpan_mmu``. With RAW video turn Open Gate on first, then RAW video.

See ``docs/OPEN_GATE.md``.
