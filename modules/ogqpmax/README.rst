OG 10-bit QP range
==================

Narrows the encoder's QP range for tall 10-bit Open Gate clips

:Author: qemu-r8 project
:License: GPL
:Summary: EXPERIMENT for the 64-row stripes in Open Gate 3840x2560 HEVC 10-bit (EOS R8 1.5.0)

Changes 18 bytes in the RAM copy of the video encoder firmware. ROM and flash
are never written. The new limits act only on HEVC pictures taller than 2207
rows. Always starts OFF; OFF or a power cycle gives back Canon's code.

See ``docs/OGATE_10BIT_QP_RANGE.md`` for results, limits and the test procedure.
