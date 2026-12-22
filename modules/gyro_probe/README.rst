Gyro/accel probe + 4K25 Gyroflow GCSV export
============================================

R8 1.5.0 LSM6DSR gyro/accelerometer logger.

- Reads gyro raw from the Canon IS block (+0x44/48/4C) and processed accel
  (+0xAE/B0/B2) at 8 kHz; writes a 1 kHz synced GCSV (8 columns,
  ``t,gx,gy,gz,ax,ay,az,frame``) and a per-clip ``MVI_xxxx.SYNC``.
- Only 4K25 H.264, Digital IS OFF, fixed shutter, one manual REC; otherwise
  ``MVI_xxxx_RAW.GCSV`` plus ``# RAWREASON``. Readout 14 ms and anchor
  10.53 ms are the legacy timer-gap model; ROM/image values are disputed and
  not yet body-verified. Sync is **unproven**.
- Menu ``Gyro``: log start, log stop/save, gyro bias cal, accel pose cal.
- Do not load ``eislog.mo`` together with ``gyroprb.mo`` (EIS hook conflict).

:Author: qemu-r8 project
:License: GPL
:Summary: 4K25 Gyroflow GCSV research module
