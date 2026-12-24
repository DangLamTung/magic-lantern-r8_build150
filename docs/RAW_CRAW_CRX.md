# RAW & C-RAW (CRX encoder) on the EOS R8

Everything in this file is about the **`raw_video/mlv_lite`** module (with `craw_crx.c`).
It covers three recording paths. The first two write `.MLV`, the third `.CRM`:

1. **RAW** — uncompressed 14-bit (or 12/10-bit) sensor data written straight to `.MLV`.
2. **C-RAW** — each RAW frame is compressed by **Canon's own CRX / CR3 lossless encoder**
   (the engine used for in-camera C-RAW and `.CR3` stills) and written as a `CRXV` record
   inside a normal `.MLV`.
3. **CRM** — each RAW frame is compressed by the same encoder in its lossy mode and written to a `.CRM` file
   (Cinema RAW Light). The longest clips so far: 3840×2160 for 118 s and 6016×2516 for 87 s, see section 5.

> The encoder is Canon's: `craw_crx.c` calls the algsmgr functions of the ROM
> (`ALGSMGR_StartEncode 0xE0A2D0EC`, `GetMainHeader 0xE0A2D656`, `GetRingList 0xE0A2D59C`,
> `FreeEncBuffer 0xE0A2D6A2`). It writes these Canon words: the per-encoder "already initialised" flag
> (`MEM(0x12938)+0x1A8+4*id`) and header size (`+0x2C4+8*id`), when the clip ends the fill level of the encoder
> workspace (`MEM(0x2BEC4)+0x14`), and during a clip the address and callback of the RAW DMA (`0x16078+0x80`,
> `+0x70`), see section 3. No flash or ROM patch.

## 1. Sensor readouts (which tap the RAW path can use)

The R8 exposes exactly four readouts to the RAW path; **there is no 2×2 binning readout on R8**
(same as upstream/Bilal's `digic-x-is-happening` port — 1×1, 3×3 and 3×6 only):

| Readout | Tap | Binning / skipping | Squeeze | Selected by |
|---|---|---|---|---|
| **3×6** | 2064×688 | 3× horizontal, 6× vertical | **2× anamorphic** | `Standby: Low res. = ON` (default) / movie 4K + photo LV |
| **3×3** | 2064×1168 | 3× horizontal, 3× vertical | 1× (square pixels) | FHD + `raw.standby_low_res = 0` |
| **1:1** | 6192×3496 | none | 1× | 4K UHD / 4K crop / FHD crop + `raw.standby_low_res = 0` |
| **1:1 zoom** | 6192×4120 | none | 1× | zoom x5 / x10 |

- The readout is a whole-sensor mode chosen by the Canon movie mode + the Canon
  "Standby: Low res." setting (mirrored by `raw.standby_low_res`); ML cannot program an
  arbitrary binning.
- Records from the 3×6 readout are **anamorphic**: the `.MLV` records the squeeze factor in
  `RAWC`, so the post tool must stretch vertically ×2.
- 2:1 / 3:1 row binning only exists on the **Open Gate movie** path, not on the RAW tap.

### CRX sizes per readout

| Readout | CRX sizes that fit | Tested? |
|---|---|---|
| 3×6 | 1920×1080, recorded as 1920×540 and stretched 2× in post | 1920×540 tested before the crop-origin fix (M11-0959, 131 frames) |
| 3×3 | 1920×1080 | not yet re-tested after the crop fix |
| 1:1 | all (up to 6016×3400) | all recorded; 6016×3400 only 11 frames, lossless, with the old writer |

## 2. RAW menu: resolutions & aspect ratios

`Movie ▸ RAW video` (`mlv_lite`):

- **CRX size** (`raw.crx_size`, in *Format*, shown when the data format is CRX): one choice sets width and
  height. *Resolution*, *Max area* and *Aspect ratio* are hidden and not used for CRX.

  | Value | Menu | Ratio | Crop (1:1 readout) |
  |---|---|---|---|
  | 0 | `1920x1080` | 16:9 | 3.13× |
  | 1 | `2560x1440` | 16:9 | 2.34× |
  | 2 | `3520x1980` | 16:9 | 1.70× |
  | 3 | `6016x3400 16:9` | 1.769:1, the whole 1:1 readout | 1.00× |
  | 4 | `6016x2516 2.39:1` | 2.391:1 | 1.00× |
  | 5 (default) | `4016x2256 full width` | 16:9 | about 1.03×, see below |
  | 6 | `3840x2560 3:2 crop` | 3:2 | 1.57×. Center crop of the stock 4K readout: works without the `ogate` module, not the whole 3:2 sensor |
  | 7 | `3840x2160 crop` | 16:9 | 1.57× |

  - **`4016x2256 full width`** is not a crop. In stock 4K the camera crops the readout to 6024×3388 and shrinks it, still
    as Bayer data, to 4016×2256; `f4k.c` makes it write that picture to our buffers. 12-bit formats only, Canon 4K
    24/25/30p without crop. The clip shows what Canon's 4K LiveView shows.
    Status: the picture itself is verified on the body with a test module (8 frames, one decoded).
    Recorded on the body: `M24-1623.CRM`, 142 s without a lost frame, see section 5.
    - It patches six words of Canon's code and tables in RAM (MMU) when the module loads, and only if this size and a
      CRX format are already selected. After selecting it, restart the camera once.
    - Canon reads the patched setting when it sets up LiveView, which at power-on is over before the module loads. So
      when RAW video is turned on, the module switches *Standby low res* on and off once. If that is not enough, the
      menu asks for another movie size and back to 4K.
    - Without a clip the patches change nothing in Canon's frames: a frame that gets no buffer address is not written.
  - Why not 6016×2517: that is exactly 2.39:1, but Bayer rows come in pairs. The encoder splits the frame into
    four planes of half the height, and LibRaw rejects such frames if the width or height is odd. 2516 is one row
    less.
  - 6016 is also the widest possible: the active area of the 6192-pixel readout is columns 154 to 6180, and the
    crop starts and ends at multiples of 32 (160 to 6176).
  - Sizes above 1920×1080 need the 1:1 readout: Canon 4K, or movie crop, with *Standby low res* OFF. If the size does
    not fit, the menu says so and REC is refused (`CRX refused: 6016x2516, sensor gives 1984x1136`).
  - Unknown values and older config files, where the CRX size came from `raw.res_x`, give 1920×1080.
- **Resolution** (not CRX): presets `640, 960, 1280, 1600, 1920, 2240, 2560, 2880, 3072, 3520, 4096, 5796,
  6200, 3840, 6016`, limited to the current readout; fine-tuning in steps of 16 px.
  In the 1:1 readout a smaller size is a tighter crop of the 6000×4000 sensor: 6000 / width, so 3520 is
  1.70×, 2560 is 2.34× and 1920 is 3.13×.
- **Aspect ratio** (not CRX): 18 presets from `5:1` to `1:2`, all selectable. Recorded so far: 16:9 and 3:2.
- **Data format** (`raw.output_format`). On the R8 the menu offers three kinds: 14-bit uncompressed (0), CRX lossless
  at 14, 12 or 10 bits (6 to 8), and `.CRM` (10). Values 1, 2 and 9 still work when set in the config file:

  | Value | Menu | Notes |
  |---|---|---|
  | 0, 1, 2 | 14-bit, 12-bit, 10-bit | uncompressed |
  | 3–5 | lossless JPEG (LJ92) | not available on DIGIC X, skipped in the menu |
  | 6 | 14-bit CRX lossless | recorded and decoded on the body (with the old writer) |
  | 7 | 12-bit CRX lossless | 12-bit sensor stream, lossless CRX; recorded and decoded at 1080p, 1440p and 3520×1980 |
  | 8 | 10-bit CRX lossless | 10-bit sensor stream, lossless CRX; recorded and decoded at 1080p |
  | 9 | 12-bit C-RAW MLV | 12-bit sensor stream, Canon's lossy CRX (codec 13, encoder id 22), the one the R6 port uses for `.CRM`; refused at the start of the clip, because a frame has more pieces than the MLV record holds (section 3). Use 10 |
  | 10 | 12-bit CRM (lossy) | the same frames in a `.CRM` file, see section 4; recorded and decoded at 1920×1080, 3520×1980, 3840×2160, 3840×2560 and 6016×2516 |

- `raw.video.enabled` is not persisted across reboots on R8: enable `RAW video` from the ML
  `Movie` menu each session (`RAW video ON`).
- `raw.standby_low_res` mirrors Canon's "Standby: Low res."; it selects 3×6 (ON) vs 3×3/1:1 (OFF).

## 3. CRX encoder path in detail

- **Source**: the full-size frame written by the sensor DMA (EDMAC channel 8), double-buffered. The
  crop window is applied through the start address; the pitch is the full readout width.
  For `4016x2256 full width`: the second output of Canon's RawPro engine (channel 3), three or four buffers taken from separate
  blocks of memory (no free block of the camera holds three of them and the header).
- **Descriptor**: 22 words. `[0]` type 0 (lossless), `[1]`/`[2]` width and height, `[5]` bit depth of the
  **source data**, `[6]`/`[7]` IBus address, `[8]` pitch in pixels. The encoder computes its read pitch as
  pitch × depth / 8. Types 0 and 13 accept any depth ≥ 8 (`0xE088F556`); only the movie types 0x12 and
  0x13 insist on 14 (`0xE088F596`).
- **Codec 13 in the ROM**: same start function and output buffers as type 0, encoder id 22 of
  30 (`0xE088263A`), profile 5, 3 wavelet levels, colour transform 3 (`0xE08828DA`, accepted at `0xE088F120`).
  Canon's own C-RAW photos use type 2, which differs only in the encoder id (2) and the colour transform (0). No Canon
  caller of codec 13 was found on the R8: photos use types 0 to 12, the movie recorder 0x10 and up. If the free output
  buffer has the lossless layout (4 parts), algsmgr re-cuts it into the lossy one (40 parts, `0xE0881424`).
- **Codec 13 on the camera**: in the first test (1920×1080, 2026-12-24) the encoder answered with a main header and a
  result list. The module then refused the clip ("too much data") because it accepted 40 pieces at most. The list has
  the "Sub" header and two entries for each part of the output buffer (`0xE0882FC6`), the second one for data that wraps
  around to the start of the part. A lossy frame therefore has at least 41 pieces with data, and up to 83; the R6 port
  uses the same limit. In the second test the list had 83 entries, 42 of them with data, and all 134 recorded frames decode.
- **The main header is kept by Canon**: algsmgr stores one per encoder id (`+0x2C0 + 8*id` address, `+0x2C4 + 8*id`
  size) and builds a new one only while the size is 0 (`0xE0881514`). Only a change of the encoder mode clears it, not
  the init flag. The module therefore clears the size before and after each clip. Without that, a clip with another
  frame size gets the header of the clip before it (3520×1980 and 6016×3400 were refused for this reason).
- **Which frame is complete**: ML's vsync on the R8 is a software timer with an arbitrary phase to the sensor, and
  Canon programs the RAW DMA again for every frame from its own state (`0x16078 + 0x80`, in the VD interrupt). In the
  second test the redirection to our buffer failed and every second frame was lost. CRX and CRM clips now use the
  interrupt at the end of each RAW frame (`0xE0366D24` calls the function at `0x16078 + 0x70`): it changes Canon's
  address, so Canon programs our buffers itself, and it hands over complete frames only (`crx_sync.h`). A third
  buffer comes from the unused rest of Canon's own RAW memory, if there is room. If the interrupt or the buffers do
  not work at the start of a clip, the old method is used, and the log says why. On the body (`M24-1115.CRM`, 3520×1980):
  1906 frames in 76 s, none lost. Canon sets the address before the end of the previous frame, so a new address counts
  one frame later; Canon's RAW memory (57.7 MB) has no room for a third 12-bit buffer, two were enough.
- **Status on the LCD**: during a CRX or CRM clip two lines show, five times per second, the RAW frames, the encoded
  and written ones, and the step of both tasks: `E` encoder, `C0`…`C82` copy of that piece, `R` release, `S` slot, and
  `WRITE` with size and time. If the picture freezes, a photo of them tells where. If no frame comes out for 2.5 s the
  clip is ended, with a header for the frames already in memory. The clip log has the write speed per 5 s.
  `RAW debug > CRX status on LCD` turns the drawing off.
- **Autofocus stopped in two long clips (2026-12-24)**: in `M24-1216` (3840x2560, 111 s) and `M24-1219` (3840x2160,
  103 s) no frame was lost, but the focus did not move any more after 32-79 s and 18-67 s, and after the second one the camera
  did not respond. The next build sends the request against auto power off itself, because `powersave_prohibit()` does
  nothing on the R8 (the property is not in the write list): `0x80030024` = 2, after the clip 1, the values of Canon's GUI at
  `0xE08272AC`. With it, and with `CRX status on LCD` off, the lens still moved at 117 s of 118 (`M24-1338`,
  3840x2160) and at 78 s of 87 (`M24-1341`, 6016x2516), and the camera stayed usable. Which of the two changes
  made the difference is not known.
- **6016x2516, 25p, on the body** (`M24-1341`): 2,186 frames in 87 s, none lost by the encoder. The rate follows the scene:
  40-48 MiB/s for a dark table, 82 MiB/s for 10 s of a screen full of text; the card took 47 MiB/s. The clip ended
  at 4 GB because of an error in the module, not because of the card.
- **Lossless means lossless**: in all 15 CRX clips recorded so far the headers say codec profile without wavelet
  (0 levels) and without rounding (0 bits in all four planes), at 14, 12 and 10 bits. The decoder then gives back exactly
  the numbers that went in. What 12 and 10 bits drop (2 and 4 low bits) is dropped by the sensor DMA, before CRX.
- **Encoder workspace**: every encoder init takes a piece of one 128 KB block and never checks its end
  (`0xE088F1E6`): 2,880 bytes lossless, 12,416 lossy. Only a change of the encoder mode empties it. The module gives
  its piece back after the clip; if less than 36 KB is left it refuses the clip and asks for a restart. Before
  this fix, about 40 lossless or 9 lossy clips without power-off filled the block.
- **How 12 and 10 bits are set.** Canon selects the depth in the pack unit of the sensor DMA:
  `0xE0848504` writes `0x01` / `0x11` / `0x21` for 10 / 12 / 14 bits. The CRM recorder (`0xE0C083C4`)
  and the 12-bit branch of the RAW LiveView writer (`0xE0366D36`) both end there. ML writes the same values
  (`raw_lv_request_bpp()`), sets the DMA pitch to width × depth / 8, and puts the same depth in the
  descriptor. The clip is refused if the registers do not read back as requested.
- For 12 and 10 bits the CRM recorder also sets a field in a second register (`0xE08481C8`: mask `0x3F24`,
  value `0x304` at 12 bits, `0x1704` at 10; `0xD24310B4` on channel 8). The 12-bit LiveView branch does not,
  and neither does ML. Its meaning is unknown.
- **Result**: the CMP1 main header (52 bytes) and a ring list (9 entries at 1920×540). They are copied
  into a frame slot by EDMAC; the encoder buffer is released right after the copy. See
  [CRAW_WRITE_NOTES.md](CRAW_WRITE_NOTES.md).
- **MLV / CRXV**: each VIDF payload is a `CRXV` record — fixed 192-byte header
  (`CRXV`, version 1, `n`, `hs`, sizes at +32), then the CMP1 main header at +192, then the
  bitstream chunks; every part is padded to 64 bytes. The header has room for 40 sizes, so lossy frames can only be
  recorded as `.CRM`. The MLV file header sets
  `videoClass = RAW | CRX = 0x1001` (`MLV_VIDEO_CLASS_FLAG_CRX = 0x1000` in `mlv_rec/mlv.h`,
  matching the EOS R fork's `crx2mlv.py`). 14-bit lossless frames decode with the LibRaw-based
  `crxdec` tool; PC post-LUTs are not needed to decode (the stream is linear sensor data —
  apply a C-Log/look LUT in post only if you want one).
- **No ROM/flash modification** (`4016x2256 full width` maps patched copies over Canon's code, see section 2): only words in RAM are written at runtime: the init flag and header size of the encoder, its
  workspace cursor, and the address and callback of the RAW DMA.

## 4. `.CRM` files (Cinema RAW Light)

With data format 10 the clip is a `.CRM` instead of an MLV. The container comes from the EOS R6 port; the
frames are 12-bit, compressed with codec 13.

- **Layout**: 16 MiB header region (metadata, preview, tables), then frames and sound on 512-byte sectors. A
  frame is its number (4 bytes, big-endian), 4 zero bytes, 34,836 bytes of Canon metadata (CTMD), and the CRX
  data at +34,848. The CMP1 main header is stored once, in the file header.
- **The header is written when the clip ends.** Until then the region is empty: after a crash or a pulled
  battery the file cannot be opened. `tools/crm_repair.c` writes the header afterwards, on a computer.
- **Copying**: the encoder's chunks must follow each other without gaps, so EDMAC copies to addresses that are only
  multiples of 8 (all chunks of a 14-bit R8 clip were). That is tested with a full compare on one LiveView frame
  before each clip; if it fails, the CPU copies the frames and the log says so.
- **Lost frames** are replaced by showing the previous one again, so picture and sound keep the same length. The
  message after REC and the log give the number.
- **Sound** (*Sound in MLV* ON): 48 kHz, 16 bit, big-endian, aligned to the first frame in steps of 1/8 ms.
- **4 GB limit** and 100,000 frames: the clip continues in a new file, started before the limit is reached. Canon's write
  also stops at 4,294,967,295 bytes on the 64 GB test card. (Before, the clip ended there: `M24-1216`, `M24-1341`.) With sound, the new file can
  start with silence, for as long as the sound was ahead of the picture.
- **Refused**: a squeezed readout (3×6, *Standby low res* ON), codec 13 not giving a 64-byte `FF10` header, frame rates other than 23.976, 24, 25 and 29.97, card
  spanning, pre-record, rec trigger.
- **Metadata**: size, rate, date, ISO, shutter, aperture, focal length and lens are the clip's. Camera model, colour
  matrices and white balance are still those of the R6/R5 template. With Auto ISO on a core without
  `lens_get_live_iso`, the ISO is the template's too.
- The camera cannot play these files.

Tested on a computer: files with lost frames, early and late sound and a split, read back through their own
tables. The header is byte-identical to the one of the unchanged R6 writer for the same frames.

**Opening the files on a computer**

- The frames decode with LibRaw's CRX decoder if the median bits are read from byte 60 of the 64-byte header (14 on
  the R8; LibRaw takes them from a place that this header does not have, and the picture is then all zero).
- **Canon Cinema RAW Development 2.15.10 (Mac) does not open the files**, also not after every camera name and id in the
  header was changed to the EOS R5, a model it knows. The cause is not known.
- **[Our MLV App fork](https://github.com/DangLamTung/MLV-App/tree/claude/crx-r8)** opens them (picture only, no sound).
- DaVinci Resolve and Premiere: not tried.

## 5. Measured results (real EOS R8 1.5.0)

| Configuration | Frames / duration | Bytes/frame | bpp | Notes |
|---|---|---|---|---|
| 1920×540 14-bit (3×6 anamorphic) | 131 / 5.2 s | 737,865 B | 5.69 | early clip, before crop-origin fix |
| **1920×1080 14-bit** (1:1) | **149 / 6 s** | **~1.37 MB** | ~5.3 | decoded |
| **2560×1440 14-bit** (1:1) | **285 / 11.4 s** | **3.16 MB** | **6.85** | decoded 285/285 (`M16-0006.MLV`); stopped by DRAM3 buffer-full, not by encoder; drained ~55 s after stop |
| **1920×1080 12-bit CRM** (1:1) | **134 / 11 s** | **427 KB** | **1.69** | decoded 134/134 (`M24-1048.CRM`), dark scene; every second frame lost, see section 3; encoder 3 ms/frame |
| **3520×1980 12-bit CRM** (1:1) | **1906 / 76 s** | **1.31 MB** | **1.54** | none lost (`M24-1115.CRM`), 2 frames decoded; encoder 4 ms/frame; stopped by the card, which wrote only 23.8 MiB/s (47 in earlier clips) |
| **3840×2560 12-bit CRM** (1:1) | **2,777 / 111 s** | **1.51 MB** | **1.23** | none lost by the encoder (`M24-1216.CRM`); ended at 4 GB, which cut the last frames; card 36.9 MiB/s; focus stopped, see section 3 |
| **3840×2160 12-bit CRM** (1:1) | **2,569 / 103 s** | **1.24 MB** | **1.20** | none lost (`M24-1219.CRM`); card 33.6 MiB/s; focus stopped, see section 3 |
| **3840×2160 12-bit CRM** (1:1) | **2,944 / 118 s** | **1.30 MB** | **1.25** | none lost (`M24-1338.CRM`), ended with REC; no gap in the frame numbers; 209 consecutive frames decoded; encoder 4 ms/frame; focus still moved at 117 s |
| **4016×2256 12-bit CRM** (full width) | **3,542 / 142 s** | **0.95 MB** | **0.85** | none lost (`M24-1623.CRM`), ended with REC; no gap in the frame numbers; 25 frames from the start to the end decoded; rate 17-41 MiB/s, depends on the scene; encoder 6 ms/frame |
| **6016×2516 12-bit CRM** (1:1) | **2,100 / 84 s** | **2.00 MB** | **1.06** | `M24-1341.CRM`: 2,186 frames encoded in 87 s, the last 86 cut at 4 GB; 210 consecutive frames decoded; card 47.0 MiB/s; encoder 6 ms/frame |
| **6016×2516 12-bit CRM** (1:1), before | **143 and 6**, then the clip stopped | **3.16 MB** | **1.71** | `M24-1118.CRM`, `M24-1119.CRM`; 5 frames decoded, header by `crm_repair`; needs 81 MB/s at 25p |
| **6016×3400 14-bit** (1:1) | **11** | ~14.5–17.5 MB (model) | — | decoded 11/11; encoder 20–59 ms/frame |

All at 25p. The 14-bit clips were made with the old serial writer. Lossless clips made with the new one, including
6016×2516, and what to expect: [CRAW_WRITE_NOTES.md](CRAW_WRITE_NOTES.md).

**Data rate of the CRM clips** (picture data only, per second of recording). There is no fixed bitrate: the size follows
the scene. For short peaks the memory buffer holds what the card cannot take.

| Clip | Size | Lowest | Average | Highest |
|---|---|---|---|---|
| `M24-1219` | 3840×2160 | 25.7 MiB/s | 29.6 MiB/s | 43.9 MiB/s |
| `M24-1338` | 3840×2160 | 23.0 MiB/s | 30.9 MiB/s | 37.6 MiB/s |
| `M24-1216` | 3840×2560 | 29.0 MiB/s | 35.9 MiB/s | 51.2 MiB/s |
| `M24-1341` | 6016×2516 | 37.2 MiB/s | 47.6 MiB/s | 119.4 MiB/s (a screen full of text) |

The card (64 GB, UHS-II, video speed class) took at most 47-49 MiB/s. So 3840×2160 fits with room to spare, and 6016×2516
is at the limit: a detailed scene fills the buffer.

50/60p RAW/C-RAW is refused: Canon's `SensorDriverState` asserts at 50p when the raw path is
live (`CRASH01.LOG`, row 6 = 4K 50/60p family). Use 24/25/30p for RAW/C-RAW.

## 6. Post-processing & decode

- **MLV App**: [our fork](https://github.com/DangLamTung/MLV-App/tree/claude/crx-r8) (branch `claude/crx-r8`) opens CRX lossless `.MLV` and lossy `.CRM`
  clips and exports DNG. It has to be built from source.
- **Decode**: `MLV` + `CRXV` frames decode with the LibRaw-based `crxdec` tool in the companion
  research tree (`analysis/craw_hw/M13-2346_dng/`); `tools/crx_pack.py` can inspect/repack the
  container. `crx2mlv.py` from the EOS R fork accepts the same CRXV layout and the `0x1000`
  CRX flag; current R8 clips set `videoClass = 0x1001`.
- **C-RAW is linear**: no C-Log or picture style is baked into the CRX stream. For graded output
  or C-Log2/CLog3 in post use `tools/lut/post/*.cube` in the companion repo
  (`linear_to_clog3.cube`, `linear_to_clog2.cube`, `clog3_to_clog2.cube`).
- The crop window is centred in the readout's active area.

## 7. Open items

- `4016x2256 full width`: the automatic LiveView restart, field of view and linearity against a Canon 4K clip,
  and Canon's own 4K MP4 while the patches are in place.
- `.CRM`: three clips stopped at or soon after the start, without header or log: `M24-1118` and
  `M24-1119` (6016×2516), `M24-1215` (3840×2560, no frame written; the camera hung). The cause is not known.
- `.CRM` longer than 4 GB: the change to the next file is tested on a computer only, not on the body.
- `.CRM` in Canon Cinema RAW Development: refused, cause not known.
- In `M24-1115.CRM` 2 of about 80,000 EDMAC copies never started (repeated, no data lost), and the card was half as fast
  as before. Cause of both not known.
- `.CRM` at 1920×1080 without lost frames, 6016×3400, then with sound; Resolve and Premiere.
- 1920×1080 10-bit, panning over vertical lines: torn before the sensor wait, not recorded since.
- 1920×1080 12-bit for 3 minutes; 24p and 30p.
- In the 14-bit clip, all values below about 3800 were multiples of 4: compare 14 and 12 bits on one scene.
- 6016×2516 12-bit, 6016×3400 with the new writer.
- 1920×1080 in the binned readouts (3×3, 3×6).

## 8. Sources in the tree

- [`modules/raw_video/mlv_lite/mlv_lite.c`](../modules/raw_video/mlv_lite/mlv_lite.c) — readout,
  cropping, slots, writer.
- [`modules/raw_video/mlv_lite/craw_crx.c`](../modules/raw_video/mlv_lite/craw_crx.c) —
  CRX encoder stage (start/encode/release).
- [`modules/raw_video/mlv_lite/crx_size.h`](../modules/raw_video/mlv_lite/crx_size.h) — the fixed CRX sizes.
- [`modules/raw_video/mlv_lite/f4k.c`](../modules/raw_video/mlv_lite/f4k.c), [`f4k_sync.h`](../modules/raw_video/mlv_lite/f4k_sync.h) — full-width 4K source and its buffers.
- [`modules/raw_video/mlv_lite/crm_rec.c`](../modules/raw_video/mlv_lite/crm_rec.c) — `.CRM` recording. The files
  in `crm/` are from `modules/crmraw` of
  [simoneluconi/magiclantern-eosr](https://github.com/simoneluconi/magiclantern-eosr) (d0727d5), a port of Lucian
  Paraian's EOS R6 CRM recorder (GPL); `crm_writer.h` is changed, and
  the data tables are now files (`*.dat`, `crm_preview.jpg`) that the compiler includes.
- [`modules/raw_video/mlv_lite/crx_sync.h`](../modules/raw_video/mlv_lite/crx_sync.h) — RAW buffers from the DMA
  interrupt; [`crx_status.h`](../modules/raw_video/mlv_lite/crx_status.h) — status, watchdog, write speed log.
- [`tools/crm_repair.c`](../tools/crm_repair.c) — header for a `.CRM` without one.
- [`modules/raw_video/mlv_lite/craw_crx.h`](../modules/raw_video/mlv_lite/craw_crx.h) — CRXV layout.
- The encoder calls follow the EOS R port by riz
  ([magiclantern-eosr](https://github.com/rizmarino/magiclantern-eosr), `src/crxtest_r.c`); the R8
  addresses and the 22-word descriptor were read from the R8 ROM.
- [CRX_RESEARCH.md](CRX_RESEARCH.md) — what the lossless and lossy modes do to the picture, rounding, data rate.
- Companion research: `qemu-canon-r8` → `analysis/R8_CRX_LOSSLESS_RE.md`,
  `CRAW_CRX_CODE_REVIEW.md`, `CRAW_TEST_PROTOCOL.md`, `R8_CRAW_RE_MAP.md`, plus the
  write-speed/writer-reference notes.
