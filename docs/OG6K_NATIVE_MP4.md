# og6k: 5952x2176 10-bit MP4 with Canon's encoder

EOS R8, firmware 1.5.0. Module `modules/og6k`, separate from `ogate`.

**Status: 5952x2176 does not work yet.** First camera run, 2026-12-23: every patch
and RAM word went on, LiveView restarted, and the screen stayed black. No crash log
and no recording. The most likely cause is the width limit of the Orca stage,
described below. The menu now also offers two narrower sizes that show which stage
fails; they have not run on a camera. QEMU has no image pipeline, so it only shows
that the module loads and that all edits go on and come off again.

Labels: **[V]** checked in the ROM, **[I]** inferred, **[U]** unknown.

## What it does

Canon's uncropped 4K 16:9 reads 6000x3374 pixels and scales them to 3840x2160.
The module keeps that readout and changes the stages after it:

| Stage | Canon 4K | og6k |
|---|---|---|
| Sensor readout | 6000x3374 | same |
| Develop | scales to 3840x2160 | 1:1, 6000x3374 |
| PostDevelop | 3840x2160 | crops 5952x2176 at x=24, y=598 |
| Encoder (H.265 10-bit 4:2:2, IPB) | level 5.1, 170 Mbit/s | level 6.1, 240 Mbit/s |

### Why the screen is probably black: Orca

Orca takes the PostDevelop picture and makes the LCD, EVF and encoder pictures.

- Its split routine (`0xE09A23AA`, run from the ROM in Unicorn) cuts a wide picture
  into two halves, one per pipe: 1920 pixels each for 4K, 2976 for 5952. [V]
- One pipe is used up to 2304 pixels (`0xE09A2498`). In Canon's multi-part path,
  pictures wider than 4608 = 2 x 2304 pixels are cut into four (`0xE09A292C`). [V]
- That path is not usable on the R8: in its resize modes 2 and 3 the wrapper's
  set-up functions (`0xE0A1D916`, `0xE0A1D952`, `0xE0A1D98E`) return without doing
  anything. [V]
- So 2304 pixels per pipe is probably the hardware limit, and 5952 exceeds it. [I]

If the test below confirms this, 4608 is the widest picture this route can deliver,
to the screen and to the encoder alike.

### Test sizes

| Menu choice | Tests | If the screen is black |
|---|---|---|
| 3840x2160 | develop 1:1, two develop slots, PostDevelop input 3000 per pipe | the fault is before Orca |
| 4608x2176 | PostDevelop output and Orca at 2304 per pipe, two YUV slots | the limit is below 4608 |
| 5952x2176 | 2976 per pipe | expected, if Orca is the limit |

All three crop the 1:1 picture, so narrower sizes show a tighter view.

Orca keeps a flag word per frame (table `0x144CF8`, flags at +0x414: 2 = handed to
Orca, 4 = finished) [V]. The module logs both for the first 5 seconds of LiveView,
once for Canon's LiveView as a reference. If no picture gets through, it logs
"stops before Orca" or "stops in Orca", saves Canon's messages with `dumpf`, and
leaves the mode through Canon's menu by itself.

### Reasons for 5952x2176

It is 2.735:1, 24/25p.

- **Width 5952** is the largest multiple of 64 inside the 6000 columns.
- **Height 2176** stays below 2207 rows, where the encoder switches to 64-row QP
  units, the setup linked to the 10-bit stripes (`OGATE_10BIT_QP_RANGE.md`).
- **Develop at 1:1** uses the scaler block Canon ships at `0xE22D4800`
  (6000x3374 in and out) [V]. Canon's records for small ratios set an extra mode
  whose meaning is [U], so scaling is avoided.

240 Mbit/s is 30 MB/s; the current card was measured at 48-50 MB/s in the camera.
ALL-I stays at 470 Mbit/s (59 MB/s), too fast for that card.

### Why not 8-bit

8-bit movies on the R8 are H.264, and the H.264 table (`0xE22291FC`, 75 rows) has
no row above 4K [V]. The HEVC table does have 8K rows [V]. 10-bit HEVC is
therefore the shorter route, and the module refuses to record in 8-bit.

## What is patched

`gen_tables.py ROM1.BIN > og6k_tables.h` generates every value and stops if a
stock word differs from the ROM. The result for the two wide sizes: 76 ROM words in
25 patches on 15 of the 32 available MMU pages, five copied record tables, and a few
RAM words. 3840x2160 needs only the six words that select the copied tables.

- **Playback:** size checks and `MVP_GetMovieSizeIndex` accept 5952 pixels.
- **Encoder:** size class, size getters, work buffers, level and bit rate.
- **CodecMgr:** 5 pictures of 5952x2176; pools total 122.6 MiB in Canon's 166 MiB
  layout of heap 5, the one 4K50 10-bit Open Gate already uses.
- **LiveView memory:** develop slots 3 x 42.4 -> 2 x 49.7 MiB, YUV slots
  3 x 12.75 -> 2 x 19.1 MiB; both stay inside their regions [V].
- **Tables:** develop, MultDirect, DevPath, PostDevelop, crop.

### Two faults of the earlier 6K branch, fixed here

1. **Encoder buffers too small.** Canon checks B1/B2/B3 at `0xE087A8BC`.
   For 5952x2176 10-bit that check, run from the ROM in Unicorn, needs
   34 / 25.5 / 8.5 MiB. The old branch provided B2 = 21 and B3 = 5.25 MiB for an
   even taller picture, so it would have asserted (`VCodecEnc.c`) on REC.
2. **Opening a 6K clip asserts** (`MovPlayer.c`, line 0x1483), because
   5952 is not a known width.

## Safety

- Always OFF after power on. A battery pull restores Canon's code.
- Switches only while LiveView is off and nothing is recording. It opens Canon's
  menu for that and closes it again.
- All or nothing: one stock word that differs, for example because `ogate` is
  active, cancels the whole change and restores what was already written.
- Choosing another movie mode in Canon's menu turns it off while the menu is
  still open. After a move to photo mode the module opens Canon's menu itself to
  get there, a second or so later; turning it off by hand first is cleaner.
- REC is refused, with a message, in 8-bit, in a wrong mode, if the buffers are
  not in place, or if the option is on but the switch has not happened yet.

**Do not open a 6K clip in the camera while the module is OFF.** Canon's player
asserts on it (item 2 above). Copy the clips to a computer.

## Not known until it runs on a camera

- Whether Orca is what stops 5952, see above. [I]
- Can the encoder hardware take 5952-wide pictures at 24/25p? [U] The ROM has 8K
  HEVC rows, but this model does not offer them.
- PostDevelop line width: 2976 pixels per pipe; Canon's largest is 2742 in and
  1920 out. [U]
- Encoder mode mix. Motion estimation follows the width and runs in its 8K mode
  (16 x 8 reduction; the buffers match it [V]), while QP control follows the
  height and stays in 4K mode, with one tile. Canon's parameter check accepts
  this (`0xE08E92E2`: width up to 8192, one tile below 4320 rows) [V], but no
  Canon movie mode uses it. The Open Gate stripes came from the opposite mix.
- Develop speed: 20.2 Mpixel per frame; Canon's largest output is 16.9. [U]
- How LiveView looks and whether AF keeps working. [U]
- Per-record values in table `0xE22CEE00`, left at their 4K setting. [U]

A freeze is possible at the first LiveView or the first REC.

## First test

Use a card without important files, and load no other test module. Turn Open Gate
and RAW video off.

1. Canon: movie mode, 4K 25p, IPB, no crop, movie standby in high resolution,
   Digital IS off, Canon Log or HDR PQ on, and all lens aberration correction off
   (it made PostDevelop take 18.5 ms instead of 4 ms at 3840x2560).
2. After power on, leave LiveView alone for 15 seconds (reference for the log).
3. Choose *3840x2160 test* in *Movie > 6K 10-bit MP4* and close the ML menu. The
   module opens and closes Canon's menu by itself. Wait 10 seconds. If the screen is
   black, the module should leave the mode by itself within about 10 seconds; if it
   does not, pull the battery and stop there.
4. The same with *4608x2176 test*, if step 3 showed a picture.
5. If 4608 shows a picture, record 3 seconds, stop, and press MENU.
6. Turn the option off, wait for LiveView, and check that normal 4K still records.
7. Keep `ML/LOGS/OG6K.LOG`, `LOGnnn.LOG`, any crash log, and the clip.

After a battery pull ML skips the modules on the next start. Switch the camera off
normally and start it again.

On the computer, `ffprobe` must report the chosen size, `yuv422p10le`, 25 fps. Step
through the frames to look for torn lines, wrong colours or stripes. Only then
try 30 seconds, and after that a full-length clip.
