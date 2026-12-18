Gyro/Accel probe & Canon GyroRec trigger
========================================

R8 1.5.0 LSM6DSR gyro/accelerometer probe (read-only):
dumps the 0xD9005000 IS block, polls accel (+0xAE/B0/B2) and gyro
(+0x44/48/4C) with clean timestamps for a change-rate analysis, and can
trigger Canon's hidden StartGyroCardRec CSV logger (B:/GyroRec_<n>.csv).

:Author: qemu-r8 project
:License: GPL
:Summary: LSM6DSR probe + Canon GyroRec CSV trigger
