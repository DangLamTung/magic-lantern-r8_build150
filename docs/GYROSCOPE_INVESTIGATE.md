# Gyroscope investigate (R8 ML menu)

Top-level ML menu **Gyroscope investigate** — added by the two modules below. Both add
their entries to the same top-level menu, so enable both or either:

| Module | ``.mo`` name | Entries |
|---|---|---|
| [`gyro_probe`](../modules/gyro_probe/) | `gyroprb.mo` | `Sync: start (IMU+sensor+REC)`, `Sync: stop & dump`, `IMU snapshot (IS block + regs)`, `IMU sample now (busy poll)`, `Canon GyroRec: gyro CSV (exp)`, `Canon GyroRec: accel CSV (exp)` |
| [`eislog`](../modules/eislog/) | `eislog.mo` | `EIS log: start`, `EIS log: stop & dump` |

Build both with the R8 toolchain:

```bash
export PATH="/path/to/arm-gnu-toolchain-13.3.../bin:$PATH"
make -C modules/gyro_probe CROSS_COMPILE=arm-none-eabi-
make -C modules/eislog   CROSS_COMPILE=arm-none-eabi-
```

Copy `modules/gyro_probe/build/gyroprb.mo` and `modules/eislog/build/eislog.mo` to
`ML/MODULES/`; enable with empty `ML/SETTINGS/gyroprb.en` / `eislog.en` (or ML Modules tab).
`eislog` samples gate/EISCtrl/phase; no config needed for defaults.

## Safety / what is real

- **`gyroprb` is read-only by default**: IMU snapshot/sample reads `0xD9005000`; `Sync`
  only reads and logs; Canon `StartGyroCardRec` entries are experimental and may block.
  The EIS timer hook inside `gyroprb` is **off by default** (`gyro_probe.sync_eis=0`) so it
  does not fight `eislog` for the same ROM patch; EIS capture is `eislog`'s job.
- **`eislog` hooks Canon `EISSyncTimer0CBR`/`1CBR`** (`0xE0A0E2F6`/`0xE0A0E4B8`) at module
  init (LV off) to log phase/slice + gyro; it does **not** enable Digital IS. If Canon does
  not run the EIS timers (Digital IS off / gate), `EISLOG.CSV` will be empty; `EISSTATE.CSV`
  still records `gate 0x51D8`, `EISCtrl 0x527C`, `phase 0x50A0` changes once per second.
- **`eislog.force` (default 0)** is experimental: sets gate `0x51D8=0` and calls EIS start
  callback `0xE0A0E933(0)`; it has **not** been verified on body and may affect output/crop
  — do not enable unless testing.
- **No frame-unchanged proof yet**: QEMU has no EIS/IMU model; the remaining EIS work
  (gate writer, callback invoker, EISCtrl→ISJob, output/crop, EIS phase→frame, sidecar)
  requires a body run. See the companion repo's `analysis/DIGITAL_IS_PATH.md` /
  `EIS_TIMER_HOOK.md` for the ROM trace and open items.

## EIS timer sync (sync from Digital IS, no Digital IS output)

This is the path when you want the **EIS timer sync** (not `SensorDriverState`):

1. **One EIS hook owner**: disable `eislog` (`ML/SETTINGS/eislog.en` off / empty) when
   `gyro_probe.sync_eis=1`; both install the same `EISSyncTimer0/1` patch, only the first wins.
2. Set `gyro_probe` config: `gyro_probe.sync_eis=1`, `gyro_probe.force_eis=1`,
   `gyro_probe.sync_sensor=0` (no SensorDriverState spy). `force_eis` clears gate
   `0x51D8=0` and calls EIS start `0xE0A0E933(0,0)` at `Sync: start`.
3. `Gyroscope investigate ▸ Sync: start` → record (Open Gate / Digital IS **Off**) →
   `Sync: stop & dump` → `SYNC.LOG` has `EIS` rows (4 phases/frame, b=1/6/7/11) + `REC`.
4. Host: `python3 scripts/gyro_to_mp4.py --video OG.mp4 --sync SYNC.LOG --sync-mode eis
   --sync-imu phase --gyro-scale <scale> --out OG_gyro.mp4 --sidecar`.
   EIS mode derives `readout=(t11-t1)*11/10` and `start=t1-readout/11` from the EIS
   phase rows; no SENS. `EISLOG.CSV` works too with `--sync-first-frame 0`.
5. EIS rings: `SYNC_EIS_MAX=32768` (gyro_probe), `EISLOG_MAX=32768`; fits 102 s @50p.
6. **Not yet body-verified**: actual phase/slice row order, forced-EIS output/crop
   neutrality (frames unchanged), Open Gate EIS readout vs T6, EIS start args. Test first.

## Open Gate / no Digital IS via SensorDriverState (older path; not EIS sync)

- **Do not enable Digital IS**; `gyro_probe` (`Sync: start`) installs the `SensorDriverState`
  spy and logs **4 hardware readout events/frame** `(5,9),(5,13),(5,14),(5,10)` with a gyro
  snapshot and timestamp at each: `SENS,t_us,old,input,new,gx,gy,gz`.
- `SENS` ring is **32768 rows** = 8192 frames (163 s @50p; Open Gate 4K50 10-bit 102.72 s =
  5136 frames fits). `gyro_probe.sync_eis=0` by default so `eislog` owns the EIS timers; no
  EIS timer is needed for this path.
- In the companion repo, `python3 scripts/gyro_to_mp4.py --video OG.mp4 --sync SYNC.LOG
  --sync-imu phase --gyro-scale <scale> --out OG_gyro.mp4` builds the IMU from those 4
  phase snapshots/frame (`--gyro` not needed; `--sync-imu stream` remains for continuous
  8 kHz IMU). Frame start/end and readout come from `(5,9)/(5,10)`; no LED/camera-clock
  anchor; no EIS timer. Readout is measured per mode (Open Gate 3:2 25p 18.281 ms,
  50p 10-bit 13.000 ms; override with `--readout-ms` if the measured Δ differs from T6).
- Synthetic verification (no body yet): OG 3:2 25p and 50p HEVC 10-bit 4:2:2 3840×2560,
  4 samples/frame, readout measured, all `gyro_to_mp4.py` checks passed. On body still
  verify: `(5,13)/(5,14)` fractions vs EIS b=1/6/7/11, SensorDriverState readout Δ vs T6,
  and Gyroflow result at 100/200 Hz phase sampling.

## Outputs

- `gyroprb`: `ML/LOGS/GYRO_PROBE.CSV`, `GYRO_PROBE.LOG`, `ISBLK.BIN`; `Sync` → `GYRO_SYNC.CSV`
  + `SYNC.LOG` (`SENS`/`VSYNC`/`REC` rows; EIS rows only if `gyro_probe.sync_eis=1`).
- `eislog`: `ML/LOGS/EISLOG.CSV` (`us,timer,phase,slice,last_expiry,gx,gy,gz`),
  `EISLOG.LOG`, `EISSTATE.CSV` (`ms,gate_51d8,eisctrl_527c,phase_50a0`).

Recommended body test for EIS/gate: `EIS log: start` → toggle Movie Digital IS Off / On /
each mode for a few seconds → `EIS log: stop & dump`; send `EISLOG.CSV` + `EISSTATE.CSV`.
