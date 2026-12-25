Gyro log for Gyroflow
=====================

Logs the EOS R8 gyro and accelerometer while Canon records video

:Author: qemu-r8 project
:License: GPL
:Summary: Auto-armed gyro log next to the video clip, as a Gyroflow GCSV file (EOS R8 1.5.0)

Menu ``Gyro``: ``Auto log on REC`` (ON by default) arms the RAM ring buffers
in Movie LiveView with zero SD card writes during standby or recording, then
writes ``MVI_xxxx.GCSV`` automatically after Canon closes the MP4.

4K and Open Gate clips at 25p with a fixed shutter get ``MVI_xxxx.GCSV``,
aligned to the video. All other modes get ``MVI_xxxx_RAW.GCSV`` plus
``ML/LOGS/MVI_xxxx.SYNC`` explaining why. ``Save .SYNC debug log`` can be set
to ``Always`` to also write diagnostics for synced clips.

Manual ``Gyro log: start`` / ``stop`` overrides Auto log for one clip.
Gyro bias calibration is persisted across reboots.

Do not load ``eislog.mo`` at the same time.

See ``docs/GYRO.md``.
