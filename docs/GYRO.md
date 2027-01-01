# Gyro logging for Gyroflow

Module `gyro_probe` (`gyroprb.mo`), EOS R8 firmware 1.5.0. It logs the camera's own gyro and accelerometer
while Canon records video.

Labels: **[V]** verified on the camera, in clips or in the ROM; **[I]** inferred; **[U]** unknown.

## What you get

| Recording | File in `DCIM/100CANON/` | Aligned to the video? |
|---|---|---|
| Open Gate 3840x2560 25p, 8 or 10-bit, all conditions below met | `MVI_xxxx.GCSV`, 1 kHz | Yes, checked against the picture at 1/50 s |
| 4K 25p, 3840x2160, all conditions below met | `MVI_xxxx.GCSV`, 1 kHz | Written as aligned, but the accuracy is **not proven** |
| 24/30/50/60p, or any condition not met | `MVI_xxxx_RAW.GCSV`, up to 2 kHz, from 1 s before REC; time 0 is the start of REC to about 50 ms | **No**; Gyroflow cannot use it as it is, because its rows are not evenly spaced |

Every RAW fallback clip also gets `ML/LOGS/MVI_xxxx.SYNC` explaining why on its `# RAWREASON`
line. Its times are those of the log: add `rec_start_us` from the RAW file's header to the RAW times to compare
them. Synced clips skip `.SYNC` by default for faster saving; set *Save .SYNC debug log* to
*Always* to keep diagnostics for synced clips too.

Verified on the camera:

- [V] Stock 4K25 (`MVI_7798`): every one of the 133 video frames has its timecode event.
- [V] Open Gate 25p 8-bit (`MVI_7799`): recorded together with `ogate`, 267 frames, 109,551 gyro samples
  every 125 us, none lost, no crash.
- [V] Open Gate 25p 10-bit (`MVI_7839`): recorded with `ogate` and film simulation, 378 frames.
- [V] Aligned files written by the camera itself (2026-12-27, H.264 25p, 1/40 and 1/60 s): 2 Open Gate and 4 4K clips,
  0 ±0.5 ms from the movement in the picture, no drift over 67 s.

Verified on a computer: the module code, run on the logs of `MVI_7839`, writes an aligned file. In
Gyroflow's own core that file takes the shake from 5.54 px to 0.52 px (picture scaled to 960x640). The RAW
file made it worse (8.62 px).

Not verified: other frame rates and shutter speeds. 4 other 4K 25p clips of that evening got no gyro file; the reason is
not known.

## How to record

Switch **Auto log on REC** to ON first (it is OFF by default; the setting is saved). It takes about
3.9 MB of memory while the camera is in Movie LiveView. It also covers RAW video, see below.

1. Set *Movie Digital IS* to OFF. Use M (or Tv) and a fixed shutter; 25p if you want the aligned file.
2. Stay in Movie LiveView for ~1 s so the RAM ring buffers arm (zero SD card writes in standby or REC).
3. Press REC, film (buffer holds ~90 s at 2 kHz / 500 us), then stop REC.
4. About 1.5 s after stop, `MVI_xxxx.GCSV` is written next to the MP4 in the active `DCIM/xxxCANON/` folder.
   Wait for the message before the next REC. If REC starts during the save, the save stops, because the
   card must be free for the video, and that clip gets no gyro file.

*Calibrate: gyro bias (still 10s)* measures the bias with the camera on a table and persists it in
`ML/SETTINGS/gyroprb.cfg` (mirrored to `ML/LOGS/GYRO_CAL.CFG`). *Calibrate: accel pose (2s)* saves
data for a fit on the computer.

*Gyro log: start (GCSV)* / *stop (save GCSV)* still work as a manual override for one clip. They and the
calibration are refused while the camera records.

Do not load `eislog.mo` together with `gyroprb.mo`: both hook the same Canon timers.

*Note:* The always-armed Auto-REC lifecycle, 90 s RAM ring buffers, seqlock clock read and active
DCIM folder lookup are verified with host unit tests (ASan/UBSan) and ARM build, not yet run on the camera.

## RAW video (MLV and CRM)

With **Auto log on REC** ON, `mlv_lite` clips get a gyro file with the name of the clip, for example `M27-2330.GCSV`
next to `M27-2330.CRM`. A clip that continues in a second .CRM file gets one gyro file for each. The code was checked
on a computer only; **it has not run on the camera yet [U]**.

- Memory: 4 MB, only while a clip records: a part that is too small for a frame, or else a frame slot. That is enough
  for 4 minutes at 1 kHz; a longer clip keeps its first 4 minutes. Pre-record, Rec trigger, the H.264 proxy, Card
  Spanning and 50/60p have no gyro log.
- The file is written after the clip is closed, about one second for a minute of video [I].
- `M27-2330.GCSV`: every check passed. `M27-2330_RAW.GCSV`: evenly spaced too, but the start is a guess; the reason is
  on the LCD, in the `sync` line of the file and in `ML/LOGS/<clip>.LOG`.

How the first frame is found: the RAW DMA interrupt marks the moment a sensor frame is complete in memory. The frame is
the one whose readout (sensor event 5,9) started last before that and could be complete by then [I]. From there it is
the same calculation as for 4K25 MP4, because RAW taps the same 1:1 readout before it is scaled: middle row half of the
timer gap after the event, minus half of the exposure, moved for a crop that is not centred. Readout: 16 ms for 3388
rows, measured in the picture of 4K25 clips; less for a smaller crop.

| Source | Aligned? |
|---|---|
| CRX and CRM in 1:1 sizes, such as 6016x3400, 24/25/30p | Yes, if the checks pass; to be confirmed with a clip |
| 4K full width (4016x2256) | No: Canon announces a frame some frames before it is in memory, and how many was not measured |
| Uncompressed MLV | No: ML's software vsync has no fixed relation to the sensor |

Checks: M or Tv with a fixed shutter, one sensor event for each RAW frame, constant delay between the two, sensor timer
gap of about 14 ms, gyro samples over the whole clip. `ML/LOGS/<clip>.SYNC` has all sensor and RAW events.
`gyro_probe.raw_shift` in `ML/SETTINGS/gyroprb.cfg` moves the match by whole frames, if a clip shows that it is needed.

Gyroflow doesn't open MLV or CRM: export the clip with its own frame rate and without cuts, then load the gyro file.

## Conditions for the aligned file

25.000 fps with a non-drop-frame timecode, 3840x2160 or 3840x2560, Digital IS OFF, fixed shutter, one manual
REC, consecutive timecodes, the expected sensor events and gyro samples over the whole clip.

Limits: repeated REC in one manual log is not split (Auto log handles consecutive clips automatically).

## How the alignment works

`t = 0` is the middle of the exposure of the middle row of frame 0:

`sensor event (5,9) of frame 0 + time to the middle of the readout - exposure / 2`

- Frame 0 is found from the timecode Canon writes for each frame (`MP4W_AppendTimeCode`) and the
  real-time timecode callback, which also gives the frame counter.
- Exposure comes from the EXIF data in the MP4.
- 4K25: the readout is the distance between two sensor timer events, 14.0 ms; its middle is half of that.
- Open Gate: the same events are 27.16 ms apart, which is a timer interval, not the readout. The module uses
  measured values: readout 17.6 ms, middle 7.2 ms after the event.

The Open Gate values come from matching the gyro with the motion in the picture:

| Clip | Middle of frame 0, after the frame event at `0xE0A3A1A4` | Readout |
|---|---|---|
| `MVI_7799`, 8-bit, 1/50 | 10.91 ms | 17.7 ms |
| `MVI_7839`, 10-bit, 1/50 | 10.47 to 10.56 ms | 17.2 to 17.7 ms |
| module | 10.72 ms | 17.6 ms |

What is not settled:

- **Other shutter speeds.** Both clips are 1/50 s. That the start moves by half the exposure is [I].
- **4K25 readout and anchor.** The file uses 14 ms and an anchor of 10.53 ms at 1/50 s. The ROM suggests about
  17.25 ms and 8.63 ms. The camera has to be measured, for example with a strobing LED.

`anchor_shift = -1` (frame counter) is confirmed by the picture in both Open Gate clips.

## Data

- Gyro scale 10.0 mdps per count; it matches the picture within a few percent [V].
- Axes: x right, y down, z forward, so the header says `orientation,yxz` [V]. Files from older builds say
  `XYZ`, which is wrong; change that line by hand.
- The accelerometer register changes about 330 times a second; the values repeat in between.
- Each 1 kHz row averages the millisecond around its time.
- The eighth column, `frame`, is ignored by Gyroflow. Rows after the last frame carry the next number.

## ROM addresses

| Item | Address |
|---|---|
| IMU block | `0xD9005000`: gyro `+0x44/48/4C`, accelerometer `+0xAE/B0/B2` |
| EIS timer callbacks | `0xE0A0E2F6`, `0xE0A0E4B8` |
| EIS start, once per frame | `0xE0A3A1A4`, called from VtimerSig1 `0xE0C1D950` |
| `MP4W_AppendTimeCode` | `0xE06CA5A8` |
| `MVR_TimeCodeCountCBR` | `0xE040A418` |

## Next steps

1. Open Gate 25p at 1/50 and at 1/200, handheld, about 10 s each; load the files the camera writes in Gyroflow.
2. 4K25 at 1/50 with clear movement, to measure its readout and start in the same way.
