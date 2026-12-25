# Gyro logging for Gyroflow

Module `gyro_probe` (`gyroprb.mo`), EOS R8 firmware 1.5.0. It logs the camera's own gyro and accelerometer
while Canon records video.

Labels: **[V]** verified on the camera, in clips or in the ROM; **[I]** inferred; **[U]** unknown.

## What you get

| Recording | File in `DCIM/100CANON/` | Aligned to the video? |
|---|---|---|
| 4K 25p, 3840x2160, H.264 8-bit, all conditions below met | `MVI_xxxx.GCSV`, 1 kHz | Written as aligned, but the accuracy is **not proven** |
| Open Gate 3840x2560 | `MVI_xxxx_RAW.GCSV`, up to 8 kHz | **No** |
| HEVC 10-bit, 24/30/50/60p, or any condition not met | `MVI_xxxx_RAW.GCSV` | **No** |

Every clip also gets `ML/LOGS/MVI_xxxx.SYNC`. When a clip stays RAW, the reason is on its `# RAWREASON`
line.

Verified on the camera:

- [V] Stock 4K25 (`MVI_7798`): every one of the 133 video frames has its timecode event.
- [V] Open Gate 25p 8-bit (`MVI_7799`): recorded together with `ogate`, 267 frames, 109,551 gyro samples
  every 125 us, none lost, no crash. It stayed RAW, as intended.

Not verified: an aligned file written by the camera and checked against the picture.

## How to record

1. Set *Movie Digital IS* to OFF. Use M and a fixed shutter; 25p, H.264 8-bit if you want the aligned file.
2. *Gyro > Gyro log: start (GCSV)*.
3. REC, then stop. One clip per log, and keep it short: at 8 kHz the buffer holds about 16 s, including
   the time until you stop the log.
4. *Gyro > Gyro log: stop (save GCSV)*.

*Calibrate: gyro bias (still 10s)* measures the bias with the camera on a table. It is lost at power-off,
so repeat it in each session. *Calibrate: accel pose (2s)* saves data for a fit on the computer.

`gyro_probe.auto_rec = 1` in `ML/SETTINGS/gyroprb.cfg` starts and stops the log with REC. It can miss
frame 0, so its files are always RAW.

Do not load `eislog.mo` together with `gyroprb.mo`: both hook the same Canon timers.

## Conditions for the aligned file

25.000 fps with a non-drop-frame timecode, 3840x2160, H.264, Digital IS OFF, fixed shutter, one manual
REC, consecutive timecodes, plausible readout events and gyro samples over the whole clip.

Limits: clips must be in `DCIM/100CANON`; repeated REC in one log is not split.

## How the alignment works

`t = 0` is the middle of the exposure of the middle row of frame 0:

`start of frame 0 + readout / 2 - exposure / 2`

- Frame 0 is found from the timecode Canon writes for each frame (`MP4W_AppendTimeCode`) and the
  real-time timecode callback, which also gives the frame counter.
- Exposure comes from the EXIF data in the MP4.
- Readout comes from two sensor timer events, 14.0 ms apart in 4K25.

What is not settled:

- **Readout and anchor.** The file uses 14 ms and an anchor of 10.53 ms at 1/50 s. The ROM suggests about
  17.25 ms and 8.63 ms. The camera has to be measured, for example with a strobing LED.
- **Frame shift.** `anchor_shift = -1` rests on one clip. One frame is 40 ms, much more than the readout
  error.
- **Open Gate.** The same two events are 27.16 ms apart. That is a timer interval, not the readout; the
  best estimate is 18.27 ms [I]. This is why Open Gate stays RAW.

## Data

- Gyro scale 10.0 mdps per count (nominal). Not checked with a known rotation.
- The accelerometer register changes about 330 times a second; the values repeat in between.
- Each 1 kHz row averages the millisecond before it, so it is about 0.5 ms late.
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

1. 4K25 at 1/50 with a few sharp shakes; confirm that the camera writes the aligned file.
2. LED strobe in 4K25 and Open Gate, to measure the readout.
3. A pan or roll, to confirm direction, axes and the frame shift.
4. Then a separate Open Gate profile with the measured values.
