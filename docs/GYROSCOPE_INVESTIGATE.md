# Gyroscope / Gyroflow research (R8 1.5.0)

Current module: [`gyro_probe`](../modules/gyro_probe/) (`gyroprb.mo`).

## Menu (top-level **Gyro**)

1. `Gyro log: start`
2. `Gyro log: stop (save GCSV)`
3. `Calibrate: gyro bias (still 10s)`
4. `Calibrate: accel pose`

## What it writes

- `DCIM/100CANON/MVI_xxxx.GCSV` — synced 1 kHz, 8 columns
  `t,gx,gy,gz,ax,ay,az,frame`; header timing metadata; only when gates pass.
- `DCIM/100CANON/MVI_xxxx_RAW.GCSV` — raw 8 kHz fallback, otherwise.
- `ML/LOGS/MVI_xxxx.SYNC` — per-clip events (CALLER, MP4TC, MVRTC, SENS,
  EIS/EISX), `# ANCHOR`, `# RAWREASON`, `# GATE`, `# MP4`, `# STATE`.

## Gates / status

Only 4K25 H.264, 25p non-DF, Digital IS OFF, fixed shutter, one manual REC,
real VD/readout, consecutive MP4TC and IMU coverage get a synced GCSV.
Readout/anchor use the legacy model (14 ms / 10.53 ms) and are disputed;
sync is **unproven**, no body run; Open Gate and other modes stay RAW.
Do not load `eislog.mo` with `gyroprb.mo`.

See [`R8_GYROFLOW_SYNC_GUIDE.md`](R8_GYROFLOW_SYNC_GUIDE.md) for the full guide.
