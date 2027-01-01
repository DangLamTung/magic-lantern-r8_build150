# Open Gate: configuration, results and known issues

Module `ogate`, EOS R8 firmware 1.5.0. Clip hashes and log lines are in [EVIDENCE.md](EVIDENCE.md).

Labels: **[V]** verified on the camera, in clips or in the ROM; **[I]** inferred; **[U]** unknown.

## Status

| Mode (3840x2560) | Result |
|---|---|
| 24-30p, 8-bit H.264 | [V] records, no stripes. Recommended for important footage |
| 24-30p, 10-bit HEVC | [V] records; 64-row stripes, reduced by `ogqpmax` (below) |
| 50p, 8-bit H.264 | [V] records, clips up to 13.68 s |
| 50p, 10-bit HEVC | [V] continuous recording (card-limited); `ogqpmax` not tested at 50p |
| Gyro log at the same time | [V] 25p 8-bit; the file is not synced (below) |
| Autofocus | Slower than stock, hunts; no fix yet (below) |

## Using it

- Pick the Canon movie mode first, then the preset under *Movie > Open Gate*.
- Since PR #18 a change of preset applies the new layout by itself, and presets and *Disable* are
  refused while recording. [U] Those two changes passed the emulator only. With an older build,
  use *Disable / Revert all* before you change the preset.
- The 10-bit 50p preset takes effect only if Canon has not opened its encoder memory yet. Enable it
  right after a cold boot, before the first clip.
- Do not combine it with `xpan_mmu`.
- Presets check the movie mode first: 4K, no crop, and not a 24-30p preset at 50/60p. [U] Not tried on the camera.
- *OG 50p 10-bit 3-buf TEST* is the 10-bit 50p preset with Canon's three buffers at `m7[0x00]` instead of two. With two,
  the right half of a frame can show a later frame. [V] No tearing found in clips of 40 s and 32 s.
- Everything is in RAM. A reboot restores Canon's settings.

## Stripes in 10-bit

[V] In 10-bit HEVC at 2560 rows, the top 32 rows of every 64 keep detail and the bottom 32 turn into
flat blocks, mostly in motion. The bottom half gets QP 38-46 and only 0.4-2 % of the data. Stock 4K
10-bit and Open Gate 8-bit are even.

[V] For pictures taller than 2207 rows the encoder firmware controls quality in 64-row units instead of
32-row units. [I] The first half of each unit uses up the budget.

**Mitigation:** module `ogqpmax`, *Movie > OG 10-bit QP range*, range **12-20**. [V] At 25p the QP gap
fell from 32-38 to about 8, and no stripes were visible in the frames checked at 100 %. It is not a full
repair: 2 of 8 measured windows were still uneven. The setting is OFF after every boot. 50p, long clips
and high ISO are untested, and HEIF photos should not be taken while it is on.
Details: [OGATE_10BIT_QP_RANGE.md](OGATE_10BIT_QP_RANGE.md).

## Slow autofocus and hunting

Reported on the camera: AF in Open Gate is slower than in stock 4K and hunts more often.

What the ROM shows. The 3:2 sensor mode has no data for the AF mode stock 4K uses, so `ogate` has to
select another one:

| | Stock 4K 24-30p | Open Gate |
|---|---|---|
| AF frames averaged per measurement [V] | 3 | 1 |
| Sensor rows per AF row [V] | 3 | 5 |
| Row samples in a standard AF window [V] | 432 | 88 |

[I] Each AF measurement is therefore about 2.2 times noisier, which would show as hunting in low light or
on low-contrast subjects. This link is not proven on the camera. Bit depth is not an input to these
tables, so 8-bit should behave the same.

There is no fix in this repository. A test module that averages 2 or 3 frames exists but has not been
run on the camera. Until then use manual focus, or lock focus before REC, when it matters.

## Gyro

[V] `gyroprb` logs the gyro while Open Gate records. `MVI_7799`, 25p 8-bit H.264: 267 frames,
109,551 gyro samples every 125 us, none lost, no frame gaps, no crash.

The result is always `MVI_xxxx_RAW.GCSV`: **not aligned to the video**, because the sensor readout time in
Open Gate has not been measured. 10-bit clips stay RAW too. See [GYRO.md](GYRO.md).

## 10-bit 50p memory layout

- Suite A request `0x80`: redirect at `0xE0770BCC`, Heap 5 becomes 166.08 MiB. The redirect works only
  while Suite A is closed, hence the cold boot.
- 7 ring buffers, CME 10 (stock).
- M1 105.50 + M2 13.00 + M3 6.75 + M4 0.10 = 125.35 MiB, all in Heap 5. With M2-M4 in Heap 11 the
  recording stops during setup without an error.
- Pool 11 reduced by 8 MiB.
- Shared with the other presets: slot 0 row 6, 2560-row develop output, 4000-row AE grid, sensor
  timing T2/T6, encoder size and level 61, HEVC UHD rows.

Earlier attempts: 7 buffers with M2-M4 in Heap 11 stopped in under 40 ms; 5 buffers with M2-M4 in Heap 5
encoded 3 frames and stopped.

## Playback in the camera

- Canon's player checks the size of a clip. Two patches let 3840x2560 pass and move the decoder's pictures up by 0x608000
  bytes, because in 10-bit the third display buffer would end inside the first one.
- *Play Open Gate clips*, `Always` by default, applies them after every start, also without a preset. `Only with a preset`
  is the old behaviour: after a restart the clips do not play.
- [V] A 3840x2560 50p 10-bit clip played to its end after a restart without a preset. [U] Nobody has checked the picture for
  block errors yet.

## Good to know

- If the 50p sensor timing patch fails, Open Gate is refused and everything is undone. The reason is in
  `ML/LOGS/OGATE.LOG`.
- With RAW video: turn Open Gate (24-30p) on first, then RAW video; RAW video off before any change of Open Gate.
  [U] Not tried on the camera yet, see [RAW_CRAW_CRX.md](RAW_CRAW_CRX.md).
- If the video mode is changed in LiveView (Q menu) while Open Gate is on, press Canon MENU once before
  REC, so that the patches can be taken out.

## Still open

- Widescreen presets 1.90, 2.00, 2.39 and 2.70 are not all verified on the camera.
- Repeated REC/stop and mode changes in one session have had little testing.
