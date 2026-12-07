OG probe (read only)
====================

Dumps the R8 1.5.0 Prima::SensorDriverState state to ML/LOGS/OGPROBE.LOG:
the 0x16030 global block, the three state-transition trace rings, the 0x28
entry pointer, and the ImgSche state words. It never writes Canon memory.

:Author: qemu-r8 project
:License: GPL
:Summary: Read-only SensorDriverState / Open Gate probe
