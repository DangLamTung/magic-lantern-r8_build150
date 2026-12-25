Gyro log for Gyroflow
=====================

Logs the EOS R8 gyro and accelerometer while Canon records video

:Author: qemu-r8 project
:License: GPL
:Summary: Gyro log next to the video clip, as a Gyroflow GCSV file (EOS R8 1.5.0)

Menu ``Gyro``: start the log, stop and save, two calibrations.

4K and Open Gate clips at 25p with a fixed shutter get ``MVI_xxxx.GCSV``,
aligned to the video. All other modes get ``MVI_xxxx_RAW.GCSV``, which is not. The reason is in ``ML/LOGS/MVI_xxxx.SYNC``.

Do not load ``eislog.mo`` at the same time.

See ``docs/GYRO.md``.
