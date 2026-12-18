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

## Outputs

- `gyroprb`: `ML/LOGS/GYRO_PROBE.CSV`, `GYRO_PROBE.LOG`, `ISBLK.BIN`; `Sync` → `GYRO_SYNC.CSV`
  + `SYNC.LOG` (`SENS`/`VSYNC`/`REC` rows; EIS rows only if `gyro_probe.sync_eis=1`).
- `eislog`: `ML/LOGS/EISLOG.CSV` (`us,timer,phase,slice,last_expiry,gx,gy,gz`),
  `EISLOG.LOG`, `EISSTATE.CSV` (`ms,gate_51d8,eisctrl_527c,phase_50a0`).

Recommended body test for EIS/gate: `EIS log: start` → toggle Movie Digital IS Off / On /
each mode for a few seconds → `EIS log: stop & dump`; send `EISLOG.CSV` + `EISSTATE.CSV`.
