Gyroflow Sync Recorder
=======================

Records Canon EOS R8 1.5.0 IMU telemetry and writes Gyroflow .GCSV files.
Auto-REC arms RAM ring buffers in Movie LiveView (zero SD I/O while recording)
and writes MVI_xxxx.GCSV after the MP4 closes. If the clip cannot be aligned
(only 25p can), it writes MVI_xxxx_RAW.GCSV and the reason in ML/LOGS.

:Author: R8 Port Team
:License: GPL
:Summary: Auto-REC IMU logger for Gyroflow (.GCSV)
