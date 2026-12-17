# RAW & C-RAW (CRX encoder) on the EOS R8

Everything in this file is about the **`raw_video/mlv_lite`** module (with `craw_crx.c`).
It covers two different recording paths that share the same MLV container:

1. **RAW** — uncompressed 14-bit (or 12/10-bit) sensor data written straight to `.MLV`.
2. **C-RAW** — each RAW frame is compressed by **Canon's own CRX / CR3 lossless encoder**
   (the engine used for in-camera C-RAW and `.CR3` stills) and written as a `CRXV` record
   inside a normal `.MLV`.

> The encoder is never reimplemented: `craw_crx.c` calls Canon's algsmgr
> (`ALGSMGR_StartEncode @ 0xE0A2D0EC`, `GetMainHeader @ 0xE0A2D656`,
> `GetRingList @ 0xE0A2D59C`, `FreeEncBuffer @ 0xE0A2D6A2`) with a **22-word (0x58) descriptor**
> describing the frame, waits for the completion callback, then streams the CMP1 main header
> and the ring-list chunks to the card. The only ROM state it touches is the per-encoder
> "already initialised" flag (`MEM(0x12938)+0x1A8+4*id`, saved and restored on stop); it is
> not a flash/ROM patch.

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

### C-RAW maximum per readout

| Readout | Max C-RAW window | Tested? |
|---|---|---|
| 3×6 | 2008×664 (3:2 anamorphic) / 2008×560 (16:9) | 1920×540 tested before the crop-origin fix (M11-0959, 131 frames) |
| 3×3 | **2008×1136** (3:2, `raw.max_area=1`) / 2008×1128 (16:9) / 1920×1080 | 1920×1080 tested; 3×3 binned window not yet re-tested after the crop fix |
| 1:1 | 6016×3400 (up to the 6192×3496 tap) | 1920×1080, 2560×1440 and 6016×3400 tested |

## 2. RAW menu: resolutions & aspect ratios

`Movie ▸ RAW video` (`mlv_lite`):

- **Resolution**: presets `640, 960, 1280, 1600, 1920, 2240, 2560, 2880, 3072, 3520, 4096, 5796,
  6200`, plus **3840** and **6016** appended as C-RAW test widths; `raw.res_x` selects the preset
  and `raw.res_x_fine` adds a 16-px step. The menu's tested widths are **1920 and 2560**
  (`raw.tested_only` guards experiments; it defaults to `0` here because the camera rewrites
  `mlv_lite.cfg` and drops unknown keys). Recorded C-RAW widths: **1920, 2560, 6016** (plus
  1920×540 early); **3840** is selectable but not in the measured clips.
- **Aspect ratio**: 18 presets in the menu —
  `5:1, 4:1, 3:1, 2.67:1, 2.50:1, 2.39:1, 2.35:1, 2.20:1, 2:1, 1.85:1, 16:9, 5:3, 3:2, 4:3,
  1.2:1, 1.175:1, 1:1, 1:2`.
  Only **16:9** and **3:2** have been fully recorded on the body; 5:3 and 8:5 are accepted for
  the 10-bit 50p height sweep. Anything else is snapped back to 16:9 by `aspect_ratio_update()`
  ("Only 16:9 and 3:2 are tested on R8").
- **Data format** (`raw.output_format`):

  | Value | Menu | Notes |
  |---|---|---|
  | 0 | RAW 14-bit native | Uncompressed MLV |
  | 1 | RAW 12-bit | Uncompressed, container BPP 12 |
  | 2 | RAW 10-bit | Uncompressed, container BPP 10 |
  | 3–5 | Lossless-JPEG (LJ92) | **Dead on DIGIC X** — refused at runtime, falls back to 14-bit |
  | 6 | **C-RAW / CRX** (`OUTPUT_10BIT_CRX`) | Canon's lossless CRX profile; descriptor always declares the native **14-bit** source |
  | 7 | C-RAW 12-bit request (`OUTPUT_12BIT_CRX`) | Requested profile only; the CRX profile asserts if `bpp != 14` |
  | 8 | CRX 12-bit experimental (`OUTPUT_12BIT_CRX_EXP`) | 12-bit sensor tap + plain lossless profile; **unverified** |

- `raw.video.enabled` is not persisted across reboots on R8: enable `RAW video` from the ML
  `Movie` menu each session (`RAW video ON`).
- `raw.standby_low_res` mirrors Canon's "Standby: Low res."; it selects 3×6 (ON) vs 3×3/1:1 (OFF).
- C-RAW knobs: `craw.direct` (encode straight from Canon's RAW-LV surface instead of a DRAM3
  slot; default direct in practice), `craw.enc_bpp` (14/12/10 request), `craw.gain12` (divide the
  14-bit stream by 4 before the encoder; "12-bit"), `craw.skip_x/skip_y` (legacy crop fallback),
  `craw.desc_type`, `craw.desc_word4/8/9`, `craw.ndesc`, `craw.desc_w/h`,
  `craw.release_ms`, `craw.free_wait`.

## 3. CRX / C-RAW encoder path in detail

- **Source**: `craw.direct=1` hands the encoder the **Canon RAW-LV surface** address from
  `RAW_LV_IMGC_STATE (0x16078) + 0x88` (a complete 64-bit IBus address, e.g. `2:10700000`); the
  surface width at `+0x58` is cross-checked against the container width. `craw.direct=0` falls back
  to the DRAM3 MLV slot (useful for debugging). The direct path avoids a copy and encodes the
  exact frame Canon captured.
- **Descriptor**: 22 words (0x58); `desc[5]` = source depth (must stay **14**), `desc[7]` = line
  stride in pixels (14-bit container), `desc[0x14]` = 14 for the C-RAW profile. The C-RAW
  profile is Canon profile `0x13` (CR3 lossless); `GetMainHeader` returns the CMP1 main header,
  `GetRingList` returns `n ≤ 16` entries (the R8 returns 9 entries for 1920×540: an offset table
  + chunks; empty slots are skipped, a max of 16 chunks is kept).
- **Lifecycle**: per-id encoder-init flag (mgr+0x1A8+4*id) is cleared on start so Canon
  re-initialises from our descriptor, and restored on stop; `FreeEncBuffer` is asynchronous
  (event 4) and the handle is freed **after** the payload has been written to the card.
  Releasing waits for the free callback + the handle's node leaving the manager's list
  (`mgr+0x120`), with bounded timeouts (`craw.free_wait=1`, `craw.release_ms`).
- **MLV / CRXV**: each VIDF payload is a `CRXV` record — fixed 192-byte header
  (`CRXV`, version 1, `n`, `hs`, sizes at +32), then the CMP1 main header at +192, then the
  bitstream chunks; every part is padded to 64 bytes. The MLV file header sets
  `videoClass = RAW | CRX = 0x1001` (`MLV_VIDEO_CLASS_FLAG_CRX = 0x1000` in `mlv_rec/mlv.h`,
  matching the EOS R fork's `crx2mlv.py`). 14-bit lossless frames decode with the LibRaw-based
  `crxdec` tool; PC post-LUTs are not needed to decode (the stream is linear sensor data —
  apply a C-Log/look LUT in post only if you want one).
- **No ROM/flash modification**: only the one encoder-init word is touched at runtime.

## 4. Measured results (real EOS R8 1.5.0)

| Configuration | Frames / duration | Bytes/frame | bpp | Notes |
|---|---|---|---|---|
| 1920×540 14-bit (3×6 anamorphic) | 131 / 5.2 s | 737,865 B | 5.69 | early clip, before crop-origin fix |
| **1920×1080 14-bit** (1:1) | **149 / 6 s** | **~1.37 MB** | ~5.3 | decoded |
| **2560×1440 14-bit** (1:1) | **285 / 11.4 s** | **3.16 MB** | **6.85** | decoded 285/285 (`M16-0006.MLV`); stopped by DRAM3 buffer-full, not by encoder; drained ~55 s after stop |
| **6016×3400 14-bit** (1:1) | **11** | ~14.5–17.5 MB (model) | — | decoded 11/11; encoder 20–59 ms/frame |
| 12-bit (`craw.gain12`) | — | ~0.65× of 14-bit | ~3.7 (model) | **experimental**: `raw_digital_gain_ok()` blocks digital gain when readout width > 2080, so 1440p stayed 14-bit; 3×3/3×6 not yet verified |

The encoder itself is not the limit: average encode is ~15 ms against a 40 ms/frame budget at
25p (1–2.9 ms/Mpx), and Canon still captures 25 fps (285 frames in 11.4 s). **The current
bottleneck is the writer**:

- `raw.write.speed` is measured by `mlv_lite` during a clip (`0.01 MiB/s` units) as
  `written_total / writing_time`, and `writing_time` includes **encode + release + FIO**,
  because `crx_write_vidf()` does all three serially in the writer task.
- Measured on this card: **1153 = 11.5 MB/s** after the 1440p run (an earlier run: 760 = 7.6 MB/s).
  The same card records Canon's in-camera 4K50 Open Gate 10-bit HEVC at 323 Mbit/s (~40 MB/s)
  for 102 s, so the **card is ≥ ~40 MB/s**; the ML path is the limit.
- Why: each frame is written as ~13 small FIO calls (VIDF 64 B + CRXV 192 B + CMP1 header +
  pads + ~5 ring chunks, all only 64-byte padded), plus serial encode waiting, `craw_crx_release()`
  (`msleep(10)` in this tree) and per-frame CRXALIVE/FIO bookkeeping. At 40 MB/s a 3.16 MB 1440p
  payload needs only ~79 ms, while the drain measured ~228 ms/frame ⇒ **~150 ms/frame overhead**.
  See `CRAW_WRITE_NOTES.md` / the companion research documents
  (`CRAW_WRITE_SPEED_ANALYSIS.md`, `CRAW_EOSR_WRITER_REFERENCE.md` in the research branch).
- **What the numbers mean for 25p**: 1440p 14-bit needs **79 MB/s**; 1080p 14-bit needs **34 MB/s**;
  1440p 12-bit ~**42 MB/s**; 4K ~**147 MB/s**. The DRAM3 capture buffer absorbs the difference:
  at 1440p it held **241 slots** and filled in **11.4 s** (then the 241 buffered frames drained
  in ~55 s). Slot capacity depends on the frame size; the 1080p 149-frame clip fit without
  filling it. MLV `frameNumber`/`timestamp` are only correct for the ~46 frames written during
  capture; frames written later copy the global VIDF template at write time (known metadata bug).
- **Optimisation direction** (companion research): coalesce each CRX frame (headers + chunks +
  pads) into **one 512B/4KiB-aligned write**, remove the per-frame `msleep(10)`, flush the
  CRXALIVE heartbeat once per second instead of per frame, and pipeline encode vs write
  (EOS R's `rectest_r.c` lossless recorder uses 16 MB staging buffers, HPCopy/EDMAC copies and
  4 KiB-aligned whole-buffer writes; it reaches the card limit ~170–180 MiB/s on a V90).
  Phase-1 (combined 320-byte header write, no `msleep(10)`, RAM heartbeat, per-phase timings in
  `CRAW_TEST.LOG`) and the phase-2 plan are in the companion research branch; **this tree still
  has the serial writer**, which is why 1440p is buffer-limited at ~4 fps.

### Practical ceilings with the current writer

| Configuration | 25p needs | Writer ~11.5 MB/s | Card ≥40 MB/s (writer fixed) |
|---|---|---|---|
| 1080p 14-bit | 34 MB/s | buffer-limited (~7–8 fps) | ✅ 25p |
| 1440p 14-bit | 79 MB/s | ~4 fps, buffer 11.4 s | ❌ (~12–13 fps) |
| 1440p 12-bit | ~42 MB/s | buffer-limited | borderline (~25p) |
| 4K 14-bit | 147 MB/s | no | ❌ |
| 6016×3400 14-bit | 363–437 MB/s | no | ❌ |

50/60p RAW/C-RAW is refused: Canon's `SensorDriverState` asserts at 50p when the raw path is
live (`CRASH01.LOG`, row 6 = 4K 50/60p family). Use 24/25/30p for RAW/C-RAW.

## 5. Post-processing & decode

- **Decode**: `MLV` + `CRXV` frames decode with the LibRaw-based `crxdec` tool in the companion
  research tree (`analysis/craw_hw/M13-2346_dng/`); `tools/crx_pack.py` can inspect/repack the
  container. `crx2mlv.py` from the EOS R fork accepts the same CRXV layout and the `0x1000`
  CRX flag; current R8 clips set `videoClass = 0x1001`.
- **C-RAW is linear**: no C-Log or picture style is baked into the CRX stream. For graded output
  or C-Log2/CLog3 in post use `tools/lut/post/*.cube` in the companion repo
  (`linear_to_clog3.cube`, `linear_to_clog2.cube`, `clog3_to_clog2.cube`).
- Crop origin: since the 12-14 fix `mlv_lite` centres the window in the readout's active area
  (`sx = left_margin + (max_res_x − res_x)/2`, `sy = top_margin + (max_res_y − res_y)/2`) and
  aligns `sx` to 8 px and `sy` to even rows; `craw.skip_x/skip_y` are fallbacks only.
  Before that fix the direct source encoded from the top-left (OB strip: 154 columns/96 rows at
  6K); the old 1080p sample in `docs/img/` shows that. Binned 3×3/3×6 re-test after the fix is
  still on the list.

## 6. Open items

- Replace the serial writer with a coalesced 512B/4KiB-aligned single write + pipeline; then
  re-measure 1080p 14-bit 25p, 1440p, binned 3×3 2008×1136.
- Verify `craw.gain12` on 3×3 / 3×6 (width ≤ 2080 passes the guard; does the gain reach the
  RAW-LV surface used by `craw.direct=1`?).
- Test binned C-RAW (3×3 2008×1136, 3×6 1920×540) after the crop-origin fix; check
  `surface width != container` warnings.
- 12-bit C-RAW and 50/60p remain unsupported/experimental.

## 7. Sources in the tree

- [`modules/raw_video/mlv_lite/mlv_lite.c`](../modules/raw_video/mlv_lite/mlv_lite.c) — readout,
  cropping, slots, writer.
- [`modules/raw_video/mlv_lite/craw_crx.c`](../modules/raw_video/mlv_lite/craw_crx.c) —
  CRX encoder stage (start/encode/release).
- [`modules/raw_video/mlv_lite/craw_crx.h`](../modules/raw_video/mlv_lite/craw_crx.h) — CRXV layout.
- Companion research: `qemu-canon-r8` → `analysis/R8_CRX_LOSSLESS_RE.md`,
  `CRAW_CRX_CODE_REVIEW.md`, `CRAW_TEST_PROTOCOL.md`, `R8_CRAW_RE_MAP.md`, plus the
  write-speed/writer-reference notes.
