# CRX on the EOS R8: lossless and lossy

How Canon's CRX encoder (the one behind `.CR3` and Cinema RAW Light) behaves on the R8, read from the ROM (firmware 1.5.0)
and from clips recorded with `mlv_lite`. How to record, the clips, and the programs that open them: [RAW_CRAW_CRX.md](RAW_CRAW_CRX.md).

**[V]** verified in the ROM or in real clips · **[I]** inferred · **[U]** unknown

## 1. In short

| | CRX lossless | CRX lossy |
|---|---|---|
| Encoder mode (descriptor type) | 0 | 13 |
| Wavelet levels | 0 | 3 |
| Decoded values | the numbers that went in | close to them, not the same |
| Sensor data | 14, 12 or 10 bits | 12 bits |
| Bits per pixel, clip averages | 5.0-7.1 at 14 bits, 5.1-6.4 at 12, 2.2-2.9 at 10 | 0.85-2.23 |
| Fixed bitrate | no, the scene decides | no, the scene decides |
| File | `.MLV` | `.CRM` |

CRX is the compression; `.MLV`, `.CRM` and `.CR3` are containers around it. The scenes differ, so the bits per pixel show
the order of size, not an exact comparison.

## 2. Lossless (mode 0)

Each pixel is predicted from its neighbours and only the difference is stored in a short code:

    pixels   5000   5003   5001   5004      4 x 14 = 56 bits
    stored   5000     +3     -2     +3      about 26 bits

- The stream headers of all 15 lossless clips say 0 wavelet levels and 0 rounded bits in all four colour planes, at 14, 12
  and 10 bits. [V] Not done: a comparison with an uncompressed frame of the same moment.
- 12 and 10 bits lose the 2 or 4 lowest bits in the sensor DMA, before CRX. CRX keeps the rest.
- Noise and fine detail make the differences larger, so the file grows with ISO and detail.

## 3. Lossy (mode 13)

### The steps

1. **Colour transform.** The four Bayer planes (R, G1, G2, B) become a brightness plane, two colour planes and the
   difference between the two greens. With `P0` to `P3` as the stored planes, LibRaw's decoder does [V]:

       R  = P0 + 1.474 * P3
       B  = P0 + 1.881 * P1
       G1 = P0 - 0.164 * P1 - 0.571 * P3 + P2/2
       G2 = P0 - 0.164 * P1 - 0.571 * P3 - P2/2

2. **Wavelet**, 3 levels, integer 5/3 filter. It splits each plane into a small coarse picture and nine bands of detail. The
   wavelet itself can be reversed exactly.
3. **Rounding** of the bands. This is the only step that loses data on purpose.
4. **Short codes**, as in lossless mode.

### How strong the rounding is

Read from 142 frames of two clips (3840×2160 and 6016×2516, 25p); all of them carry the same table. The step is in units of the decoded 14-bit
values; one step of the 12-bit sensor data is 4 of them. Step 1 means no rounding. [V]

| Bands | Brightness and colour planes, dark / bright | Green difference, dark / bright |
|---|---|---|
| Coarse picture and level 3 | 1 / 1 | 12-13 / 16-17 |
| Level 2 | brightness 4-8 / 5-11, colour 1-3 / 1-6 | 25 / 34 |
| Level 1 (finest detail) | 8, diagonal 16 / 11, diagonal 22 | 44 / 60 |

- **The coarse picture is kept exactly**, only fine detail is rounded, and the finest most.
- **The rounding follows the brightness.** Every block of 16×4 sensor pixels has its own quantiser value (QP, counted as LibRaw does). In the frame
  examined block by block it is 22 where green is less than about 250 above black, and 25 where it is brighter; the few
  blocks with 24 lie in between. The noise of light itself is larger in bright areas, so rounding shows less there. [V] for
  the values, [I] for the reason.
- **The difference between the greens is rounded hardest.** It carries almost no picture, and takes 6.5 % of the data; the
  brightness plane takes 26 %, the two colour planes 32 % and 34 %, the QP map 1.6 %.

### No bitrate control in this mode

- QP stays between 22 and 25 in all 142 frames, and the band weights are the same in every one, while the frame size
  goes from 0.86 to 3.30 MB. So this mode has **constant quality and a free size**. [V] for these frames, [I] in general.
- In the ROM only the movie setup (`0xE0882946`, modes 0x10 to 0x16) calls the function that takes a bitrate
  (`0xE0881D5E`). The setup used by modes 0 to 13 (`0xE088280C`) never reads one. [V]
- Canon's movie modes accept 56 fixed rates; any other value asserts (`AlgsMgrExec.c`, line 0x47D). [V] *Movie CRM*
  (mode 16) uses six of them, 172 to 420.
- The base QP is `max(18, s * 4 / 3 - 24)` (`0xE089C392`, `0xE089C3EC`). `s` is bits 15:8 of descriptor word 16, handed over with
  every frame (`0xE08822C6`, `0xE0890708`, `0xE089D336`); 0 gives 18. A table (`0xE2269B18`) adds 4 below the brightness 2252 and 7 above:
  22 and 25. Canon's code, run in an emulator, gives base 24, 30 and 36 for `s` = 36, 41 and 45. [V] The camera recorded
  clips with all three, and they decode (`M31-0117`, `M31-0123`, `M31-0125`). [V]
- 18 is the lowest base, so this value can only make files smaller, not better. [V]

### Data rate

| Clip | Size | Bits per pixel | Average | Highest second |
|---|---|---|---|---|
| `M24-1048` | 1920×1080 | 1.69 | 10.2 MiB/s at 25p | not measured |
| `M24-1115` | 3520×1980 | 1.54 | 31 MiB/s | not measured |
| `M24-1338` | 3840×2160 | 1.25 | 30.9 MiB/s | 37.6 MiB/s |
| `M24-1216` | 3840×2560 | 1.23 | 35.9 MiB/s | 51.2 MiB/s |
| `M24-1341` | 6016×2516 | 1.06 | 47.6 MiB/s | 119.4 MiB/s |
| `M24-1723` | 6016×3400 | 1.05 | 64 MiB/s | not measured |
| `M24-1753` | 6016×3400 | 2.23 | 136 MiB/s | not measured |

Lossless 12-bit at 3520×1980 needed 118 MB/s in an earlier clip; lossy needs about a quarter of that, in another scene.
A dark room gives small files. A bright and detailed scene needs more.

## 4. The stream of the lossy frames

- The tile, plane and band headers have the newer signatures `FF11`, `FF12`, `FF13` (lossless: `FF01`, `FF02`, `FF03`), and the
  CMP1 main header has version 0x200. Decoders from before this version, like LibRaw 0.20, refuse the frames. [V]
- The QP map lies in front of the planes, one value per 8×2 pixels of a plane.
- CMP1 is 64 bytes long. It names 12 bits for the input, and at byte 60 the depth of the decoded values, 14. LibRaw looks for
  that depth at byte 84, which only the longer form has; without a fix the picture comes out as zero. [V]
- Black is 2048 and clipped highlights reach 16383 in the decoded values. [V]

## 5. The encoder in the ROM

| Mode | Use | Encoder id | Colour transform |
|---|---|---|---|
| 0 | lossless RAW | 0 | 0 (none), read from `M13-2346` |
| 2 | Canon's C-RAW photos | 2 | 0 (none) |
| 13 | our `.CRM`; no Canon caller found on the R8 | 22 | 3 |
| 0x10 and up | Canon's movie recorder | — | not examined |

All of this was read from the disassembly, and the recorder depends on it. [V]

- **Calls**: `ALGSMGR_StartEncode 0xE0A2D0EC`, `GetMainHeader 0xE0A2D656`, `GetRingList 0xE0A2D59C`,
  `FreeEncBuffer 0xE0A2D6A2`.
- **Descriptor**, 22 words: `[0]` mode, `[1]`/`[2]` width and height, `[5]` bit depth of the source data, `[6]`/`[7]` its IBus
  address, `[8]` pitch in pixels. The read pitch is pitch × depth / 8. Modes 0 and 13 take any depth from 8 on
  (`0xE088F556`); only the movie modes 0x12 and 0x13 insist on 14 (`0xE088F596`).
- **Mode 13** is set up at `0xE088263A` (encoder id 22 of 30, profile 5, 3 wavelet levels) and `0xE08828DA` (colour transform 3).
- **Output buffer**: 4 parts for lossless, 40 for lossy; the ROM cuts a free buffer again if the mode changes (`0xE0881424`).
- **Result list**: the "Sub" header and two entries for each part (`0xE0882FC6`), the second for data that wraps around to the start
  of the part. A lossy frame has at least 41 pieces with data and up to 83. The `CRXV` record in an MLV holds 40, so lossy frames
  can only go into a `.CRM`.
- **Main header**: Canon keeps one per encoder id (`+0x2C0 + 8*id` address, `+0x2C4 + 8*id` size) and builds a new one only while the
  size is 0 (`0xE0881514`). The recorder clears the size before and after each clip; otherwise a clip gets the frame size
  of the clip before it.
- **Workspace**: every encoder init takes a piece of one 128 KB block and never checks its end (`0xE088F1E6`): 2,880 bytes
  lossless, 12,416 lossy. The recorder gives its piece back after the clip, and refuses a clip if less than 36 KB is left.
- **12 and 10 bits** are made in the pack unit of the sensor DMA: `0xE0848504` writes `0x01` / `0x11` / `0x21` for 10 / 12 / 14
  bits. Canon's CRM recorder (`0xE0C083C4`) and the 12-bit branch of LiveView RAW (`0xE0366D36`) both end there. The recorder writes
  the same values and refuses the clip if they do not read back.
- For 12 and 10 bits Canon's CRM recorder also sets a field at `0xD24310B4` (`0xE08481C8`). LiveView RAW does not, and
  neither do we. Its meaning is unknown. [U]

**The `CRXV` record** in an MLV frame: 192 bytes of header (`CRXV`, version 1, `n`, `hs`, sizes from +32), the CMP1 main header at +192, then the
pieces, each padded to 64 bytes. The MLV has `videoClass = 0x1001` (`RAW`, and `0x1000` for CRX, as in `crx2mlv.py` of the EOS R fork).

## 6. Open

- The brightness rule for QP was read from one 4K frame; other scenes were not checked block by block.
- The visible loss: no lossless and lossy recording of the same still scene has been compared yet. Such a pair (tripod, fixed
  exposure) would give the error in numbers.
- The meaning of profile 5, and whether another profile works with mode 13.
