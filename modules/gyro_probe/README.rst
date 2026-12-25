Gyro log for Gyroflow
=====================

Logs the EOS R8 gyro and accelerometer while Canon records video

:Author: qemu-r8 project
:License: GPL
:Summary: Gyro log next to the video clip, as a Gyroflow GCSV file (EOS R8 1.5.0)

Menu ``Gyro``: start the log, stop and save, two calibrations.

4K25 H.264 clips can get an aligned ``MVI_xxxx.GCSV``; its accuracy is not
proven. Open Gate, 10-bit and all other modes get ``MVI_xxxx_RAW.GCSV``, which
is not aligned to the video. The reason is in ``ML/LOGS/MVI_xxxx.SYNC``.

Do not load ``eislog.mo`` at the same time.

See ``docs/GYRO.md``.
