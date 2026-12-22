# Canon EOS R8 (FW 1.5.0) — experimental 4K25 Gyroflow GCSV export (research, sync unproven)

This document describes the experimental 4K25 Gyroflow GCSV writer. Sync is unproven; readout/anchor are disputed; see the status block. The host helper (3k lines) and the legacy `eislog` debug module changes were removed from this PR; keep `eislog.mo` off the card when `gyroprb.mo` is loaded.

> **Status (research-only, PR #12 draft):** synced GCSV is 1 kHz evenly spaced from the 8 kHz ring, time-weighted over (t−1 ms, t], end-stamped (~0.5 ms averaging lag). 8 columns `t,gx,gy,gz,ax,ay,az,frame`; frame column is ignored by current Gyroflow parser (safe below 10 columns). Header has `frame_period_us`, `readout_source=legacy_timer_gap`, optional measured `eis_phases_us`; EISX stays in SYNC. **Readout is 14 ms in the file (legacy timer gap); ROM says ~17.25 ms, image ~15.5 ms; anchor is 10.53 ms (legacy) vs ROM ~8.63 ms / image ~10.1 ms — disputed, body measurement required.** `anchor_shift=-1` rests on one clip. No body run; Open Gate/other modes stay RAW. Do not load `eislog.mo`.

---

## 1. Hardware sync architecture

Instead of the REC property (up to ~0.87 s late) or the software `VSYNC` tick (~11 ms jitter), the sync chain follows Canon's hardware frame events on the same microsecond clock (`sync_now_us`):

```
VtimerSig1 (0xE0C1D950, NOT VtimerMain) -> EIS sync invoker 0xE0A3A1A4    t = 0 ms
  ├─ +0.416 ms  EISSyncTimer0/1 phase 0      [runs even with Movie Digital IS = OFF]
  ├─ +3.21 ms   MVR_TimeCodeCountCBR         [real-time HH:MM:SS:FF; stop row fires ~0.26 ms before next CALLER]
  ├─ +13.52 ms  SensorDriverState (5,9) timer T1 [legacy model called this VD; disputed]
  └─ +27.55 ms  SensorDriverState (5,10) timer T2 [T2−T1 = 14.0 ms legacy "readout"; disputed]
        └─ +53..130 ms later (B-frame reorder) MP4W_AppendTimeCode 0xE06CA5A8 writes 4-byte `tmcd`
```
*Correction from the timing review:* `0xE0C1D950` is **VtimerSig1**; `VtimerMain` is `0xE0C1D96F`. `[0x92D0+0x14]` is an image-scheduler counter (`ischeEvfAccStart` setter `0xE0A3A09C`), not a VtimerMain counter. The 4K25 arithmetic is unaffected; other modes are untested. The MP4TC lag is 53–130 ms (median ~103 ms), not always 130 ms.

### Frame-0 anchor formula (no image matching, no flash)
- `MP4W_AppendTimeCode` writes every MP4 frame (100% matched on `MVI_7798`: 133/133, `tmcd` `384378..384510`), giving the exact `tmcd0` of frame 0 **provided capture starts before frame 0** (manual start before REC is required; auto-start can miss frame 0 — see §7 and review P1-b).
- `MVR_TimeCodeCountCBR` runs in real time (not delayed by the B-frame buffer) and provides `(HH:MM:SS:FF, VtimerSig1)` pairs whose `fc - vtimer` offset was constant for all 6/6 rows of `MVI_7798` (`384113`).
- Therefore:
  ```
  vt_frame0 = MVRTC.vtimer - (MVRTC.fc - MP4TC[0].tmcd) - 1    (anchor_shift=-1, provisional)
  anchor_us = legacy timer T2 model (10.53 ms after CALLER); disputed
  ```
- `.GCSV` timestamps are `t = t_imu - anchor_us`, with a row at exactly `t=0`. The current writer uses the legacy `(5,9)/(5,10)` timer-gap model (14 ms readout, 10.53 ms anchor); this is **not** settled (ROM ~17.25/8.63 ms, image ~15.5/10.1 ms). Body measurement is required.

---

## 2. Confirmed ROM address map (`gang100.bin`, base `0xE0000000`)

| Component | ROM address | Alignment | Role |
|---|---:|---|---|
| IMU shmem | `0xD9005000` | — | Raw gyro Pitch/Yaw/Roll `+0x44/48/4C`; HPFIN `+0x1C/20/24`; offset `+0x50/52/54`; accel `+0xAE/B0/B2`; accel raw `+0xB4/B6/B8` |
| `EISSyncTimer0CBR` | `0xE0A0E2F6` | 2 mod 4 | EIS timer callback, even frames (phase `+0x74`) |
| `EISSyncTimer1CBR` | `0xE0A0E4B8` | 0 mod 4 | EIS timer callback, odd frames (phase `+0x70`) |
| EIS sync invoker | `0xE0A3A1A4` | 0 mod 4 | Calls EIS start callback; invoked by `VtimerSig1` (`0xE0C1D950`) every frame; frame counter at `[0x92D0+0x14]` |
| `MP4W_AppendTimeCode` | `0xE06CA5A8` | 0 mod 4 | Writes 4-byte big-endian `tmcd` per MP4 frame; called from `0xE0564952` (case 1). Open Gate/HEVC behavior still to be verified on body |
| `MVR_TimeCodeCountCBR` | `0xE040A418` | 0 mod 4 | Real-time timecode callback `HH:MM:SS:FF` |
| `SensorDriverState` | RAM object | — | Read-only spy for `(5,9)`/`(5,10)` timer events; legacy model treats them as readout start/end (disputed) |

---

## 3. Modes

Only **4K25 H.264**, 25p non-DF, Digital IS OFF, fixed shutter, one manual REC and real timer/readout events are allowed. HEVC, Open Gate (3840x2560), 24/30/50/60p, HFR, drop-frame, auto-shutter and Digital IS ON stay `_RAW.GCSV`. Readout is 14 ms in the file (legacy timer gap); ROM ~17.25 ms and image ~15.5 ms are unverified. Open Gate is unsupported.

---

## 4. On-camera usage (`gyroprb.mo`)

The **Gyro** menu has four entries:
1. **`Gyro log: start (GCSV)`** — start IMU logging + sync capture.
2. **`Gyro log: stop (save GCSV)`** — writes the synced `DCIM/100CANON/MVI_xxxx.GCSV` (`t=0` at frame 0, `videofilename` and `frame_readout_time` filled) and a per-clip `ML/LOGS/MVI_xxxx.SYNC` (no overwrite).
   - If **(stop − anchor)** fits the RAM ring (~16 s at 7.2 kHz, ~120 s at 1 kHz, including post-REC menu delay): the module writes the synced `.GCSV` directly on-camera and shows `Gyro GCSV written (sync unproven): MVI_xxxx.GCSV`.
   - Otherwise the full raw stream is kept as `MVI_xxxx_RAW.GCSV` (clearly marked raw, not auto-synced) and `# RAWREASON` is written to `MVI_xxxx.SYNC`.
3. **`Calibrate: gyro bias (still 10s)`** — static gyro bias calibration.
4. **`Calibrate: accel pose (2s)`** — capture 6-face accelerometer calibration data for host fitting.

Recommended `ML/SETTINGS/gyroprb.cfg`:
```ini
gyro_probe.sync_sensor = 1
gyro_probe.sync_eis = 1
gyro_probe.sync_us = 125
gyro_probe.auto_rec = 0
```
Set **Movie Digital IS = OFF** on the camera. The EIS timer still runs; image is not cropped or shifted.

---

## 5. Host helper (not in this PR)

`scripts/gyro_to_mp4.py` (3,051 lines) was removed from this PR: it was a host-side re-anchor/MP4-embedding/validation tool with a large mode table and legacy parsers, mostly redundant once the camera writes the synced `MVI_xxxx.GCSV` itself. A copy is kept in the companion `qemu-r8` repo (`analysis/gyro_to_mp4_removed_from_pr.py`); it is not required by this PR.

Current camera-only workflow:
- `MVI_xxxx.GCSV` = synced GCSV (`t=0` at frame 0, `videofilename`, `frame_readout_time`).
- `MVI_xxxx.SYNC` = timing/debug sidecar (keep until body tests pass; GCSV-only is the final target).

---

## 6. Test evidence

- **QEMU:** current build loads cleanly (`gyroprb.mo ok`, `loaded=1 err=0`, menu opens, no assert) with both EIS and MP4TC/MVRTC hooks.
- **Body (`MVI_7798`, 4K25, Digital IS OFF `527C=0`):**
  - `MP4TC` matched 133/133 frames (`384378..384510`), `mp4tc_lost=0`.
  - `MVRTC` matched 6/6 timecode marks (`fc - vtimer == 384113`).
  - Legacy timer gap: `14.023 ms` (disputed as readout).
  - EIS–PTS residual: mean `+0.001 ms`, RMS `0.006 ms`, jitter `0.020 ms`.
  - MP4 metadata embed: **ALL CHECKS PASSED** (structural MP4/metadata validation; this does not by itself prove IMU-to-image alignment — a Gyroflow auto-sync run is still required).

---

## 7. Review status and caveats

### Verified
- Host sync + MP4 metadata embed on `MVI_7798` (4K25).
- QEMU load/menu; card installed same build.
- Menu cleanup (4 entries) and SD-card install.

### Not yet verified on body (test before release/push claims)
1. **On-camera synced `.GCSV` writer** (`gcs_write_synced`): code + QEMU only. The card's latest `MVI_7798.GCSV` is still the old raw stream (`videofilename,UNKNOWN`, `frame_readout_time,0.000000`). A fresh clip is needed to confirm header, `t=0`, and frame count.
2. **Open Gate / HEVC / 24, 30, 50, 60p:** only 4K25 H.264 is allowed; HEVC (`hvc1`), Open Gate (3840x2560), 24/30/50/60 and Digital IS ON now stay RAW. `0x5928` timecode-object read and the shutter/auto-shutter properties remain unverified on the body; if wrong, clips stay RAW.
3. **Auto mode (`auto_rec=1`):** can start capture after frame 0 (MP4TC lags VD ~130 ms); the on-camera writer is disabled for auto mode and falls back to `_RAW.GCSV`. Use manual `Gyro log: start` before REC for synced output.
4. **Multiple REC cycles in one session:** not segmented; first `MP4TC[0]` would be used. Start a new logging session per clip.
5. **Raw fallback naming:** raw stream is `MVI_xxxx_RAW.GCSV` (not `MVI_xxxx.GCSV`) so Gyroflow does not auto-load an unsynced file.

### Code review items (still open)
- Raw `ML/LOGS/GYRO_SYNC.GCSV` remains after a successful synced write (duplicate storage).
- `GYRO_CAL.CFG` is not auto-loaded after reboot; GCSV stays raw unless calibrated in the same session.
- Readout/anchor truth (14/10.53 vs ROM 17.25/8.63 vs image 15.5/10.1) still needs body measurement.
- 1 kHz window is end-stamped (~0.5 ms old); frame column tail says frame N on the readout tail (documented).

### Accelerometer: why still ~300–333 Hz?
- GCSV writes the **processed** accelerometer at `+0xAE/B0/B2`, not raw `+0xB4/B6/B8`. That register only changes ~300–333 times/s (~3 ms), while gyro changes ~6,000–7,000 times/s.
- With a 7.1–8 kHz poll loop, each accel value is repeated ~24 times; effective accel ~333 Hz, gyro ~7–8 kHz. This is not a logging bug or dropped samples; it is Canon's accel register update rate.
- `EISX` (100 Hz) shows raw `+0xB4` changes more often than processed `+0xAE` and differs significantly in value (raw is unscaled/uncalibrated). Raw may update faster, but it has not been measured at 8 kHz and has no trusted scale/offset, so it is not used in GCSV.
- For Gyroflow this is sufficient (accel is used only for gravity/horizon). If >333 Hz is required for analysis, log raw `+0xB4` at 8 kHz or change the LSM6DSR ODR (not implemented).


---

## 8. Verification plan

1. **Anchor shift:** `anchor_shift=-1` is **provisional, 4K25 only**; MVI_7798 supports a ~−43 ms relative lag (not calibrated angles, not replicated). Use MVI_7798 only as a software regression (pass at −1, fail at 0/−2), not as evidence; the two new roll clips are the holdout.
2. **Exposure/readout correction — implemented on camera:** `anchor = VD(-1) + readout/2 − exposure/2`; exposure from MP4 EXIF, or `gyro_probe.exposure_us` test override; `# RAWREASON` if missing/contradictory. Still needs body verification.
3. **Refuse unsupported — implemented:** only 4K25/25p non-DF with real VD+readout, consecutive MP4TC, ≥2 MVRTC rows, fixed shutter, one manual REC, IMU cover; otherwise `_RAW.GCSV` + `# RAWREASON`. 24/30/50/60/HFR/DF/no-VD stay RAW.
4. **Evidence:** two new roll clips (one at 1/50, one at 1/1000) + logged LED flash; 360° turn per axis for scale/sign; a calibrated profile only if pitch/yaw angles are claimed. MVI_7798 is development only, not holdout. Do **not** use Gyroflow auto-sync as proof.
5. **One short body session** (4K25, Digital IS OFF, lens IS OFF, textured scene, logs <14 s):
   - 2 clips hand-roll at 1/50 s; 1 clip at 1/1000 s; error vs `readout/2−exposure/2` within ±3 ms.
   - 1 clip per axis: known 360° turn → trim scale (10.0 nominal; 360° ±2%) and sign.
6. Scale is 10.0 mdps/count (ROM + modulo-7 data); use 360° as a trim check. Exposure is read from MP4 EXIF; fixed shutter required. Keep SYNC for verification; GCSV-only is a later target after readout/anchor are settled.
7. **Drop:** CTRL dump (`0xD9005042` flag has no reader), Gyroflow-offset tests, `MVR_StartEncode`/`MVR_StartExposure` hooks, type-6 writer hook. **Still open:** body run of this build; if it stays RAW, read `# RAWREASON`/`# GATE`/`# MP4` in SYNC; verify `0x5928` and shutter prop; two roll clips + LED; 360°; GCSV-only later.