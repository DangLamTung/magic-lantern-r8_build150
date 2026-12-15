# Evidence & how to verify

Everything below was produced on a real **Canon EOS R8**, firmware **`1.5.0`** (ROM `gang100.bin`),
with the Magic Lantern port in this repository (`ml_build_r8_150/`, `ogate` + `mlv_lite`). Raw
recordings and card logs are camera media and are **not committed**; hashes and the relevant log
lines are kept here so anyone with the media/logs can verify the derived files in `docs/`.

## 1. Build identity

| Item | Value |
|---|---|
| ML source | `ogate.c` at commit `5414605` (the 10-bit 50p preset); repo HEAD `2621700` when this file was written |
| `ML/MODULES/ogate.mo` (card) | size 92348 B · `sha256 561af6ad070b823fa524eda8eb4fd08631cb751f68ef1ccc5dea06a8bcfffc62` |
| `autoexec.bin` (card) | `sha256 0e057eda9f5a977d9379801c1671a9c21fe07dd566d255e3bcf81bad09a3b947` |
| `ML/MODULES/R8_150.sym` (card) | `sha256 dd91f81574bfab8870b0e8306b52e4a1db71fe29e12168373c70a5f57af2ebc0` |
| Firmware | Canon EOS R8 `1.5.0` (`gang100.bin`, not distributed here) |

The files in `docs/` (images/GIF/MP4) were generated from the recordings in §2 with the commands in
§5; they are small previews, not the originals.

## 2. Source recordings on the card (`DCIM/100CANON/`)

All are **HEVC 10-bit 4:2:2** (`codec_name=hevc`, `profile=Rext`, `pix_fmt=yuv422p10le`), 50 fps.

| File | Mode | Video | Frames / duration | Bitrate | Size (bytes) | mtime (2026-12-14) | SHA-256 |
|---|---|---|---|---|---|---|---|
| `MVI_7696.MP4` | **Open Gate 4K 10-bit 25p** (C-Log3) | 3840×2560 | 139 / 5.56 s | 193.7 Mbit/s | 135 371 380 | 22:37 | `a97d3330ce70e9726b479961de82b6e129d620364a7ab843aafa2786703f3d4b` |
| `MVI_7699.MP4` | **Open Gate 4K 10-bit 50p** | 3840×2560 | 5136 / 102.72 s | 323.5 Mbit/s | 4 158 242 092 | 23:31 | `c8f2d4bba5e0a968c3513b3dc3fbb728cca7cd2ccbe15b20b8d6309bbfe1c53f` |
| `MVI_7700.MP4` | Open Gate 4K 10-bit 50p | 3840×2560 | 5136 / 102.72 s | 323.4 Mbit/s | 4 156 513 332 | 23:33 | `86564f9e98f047cade35a52311931c858e83b5ad0abfb39104678152e10e0ef1` |
| `MVI_7701.MP4` | Open Gate 4K 10-bit 50p | 3840×2560 | 5136 / 102.72 s | 323.4 Mbit/s | 4 156 601 412 | 23:35 | `9c9773c5c84433db7922410deba103a8021bc4aa4c13874bc17e9eda06df90c9` |
| `MVI_7702.MP4` | Open Gate 4K 10-bit 50p | 3840×2560 | 1426 / 28.52 s | 323.6 Mbit/s | 1 155 322 656 | 23:35 | `8e4e58a0b690cf5cc6688f219dff2c8946317f615e24b87cb8467434bc725de1` |
| `MVI_7703.MP4` | **stock** Canon 4K 50p 10-bit (no Open Gate) | 3840×2160 | 400 / 8.00 s | 324.8 Mbit/s | 325 644 200 | 23:46 | `1be943397c580c6d42fec7e637877721663c8bf045b18b6ce25bb64e8934254f` |

Commands used to read the metadata:

```bash
ffprobe -v error -select_streams v:0 \
  -show_entries stream=codec_name,profile,width,height,r_frame_rate,pix_fmt,nb_frames,duration,bit_rate \
  -of default=nw=1 MVI_7699.MP4
shasum -a 256 MVI_7699.MP4
```

`MVI_7700/7701` are two consecutive 102.72 s takes of the 10-bit 50p preset in the same LiveView
session; the card was a 58 GB exFAT card (40 GB free at the start), which is why each is ~4.15 GB.

## 3. Log evidence (card `ML/LOGS/OGATE.PRV`)

Verbatim excerpt (full lines): [`docs/evidence/ogate_10bit_50p_log_excerpt.txt`](evidence/ogate_10bit_50p_log_excerpt.txt).

```
preset: Open Gate 50/60p 10-bit (ring7/cme10, SuiteA 0x80 heap5=166M, M2..M4 heap5)
encpool: R2=0xF8C42107 C2=0x220AFAA6 M1=0x06980000 h11=0x9814348C B1=0x900370C8
         sl=0x1ADBC8C0 cvrm=0x6F34F5B6 hevc=61  stock
         (ring=7 (R2), cme=10 (C2), M1 105.50 MiB, Pool11 -8; the heap-id cell stays stock
          0x9814348C, i.e. M2..M4 are NOT moved; `stock` is the stale verify label)
HEAP RS0 r=1 ... sA=e0f3fb28 ... b5sz=a615400  h5u=7d5b000 h5s=a615400  h11u=1dfc88c0 h11s=1e261000
RSTART beat r=1 t=24406 fps=50
REC stop after 86s (fps=50 lv=1)
HEAP ST1 r=1 ... refA=1 refB=0 sA=e0f3fb28 sB=0 ... h5u=7d5b000 h11=FREED
HEAP RS0 r=2 ... sA=e0f3fb28 ... h5u=7d5b000 h5s=a615400
RSTART beat r=2 t=125688 fps=50
HEAP ST1 r=2 ... refA=1 refB=0 sA=e0f3fb28 sB=0 ... h11=FREED
```

Reading it: `sA=e0f3fb28` is the `0x80` Suite-A template (instead of `e0f3f7c8`), `h5s=a615400`
= **166.08 MiB** Heap 5 (instead of `6a93c00` = 106.58 MiB), `h5u=7d5b000` = 125.35 MiB =
M1 105.00 + M2 13.00 + M3 6.75 + M4 0.10 MiB all in Heap 5; `h11=FREED` and `refB=0` show Suite B
closed on each stop.
(The `encpool` verify line prints `stock` and the apply line prints `ring=5/cme=10` for this preset:
both are stale labels in `ogate.c`, not the actual values — see `analysis/R8_OGATE_4K50_10BIT_STATUS.md` §5.)

Decoder data (R8 readout/encoder tables): `analysis/R8_OGATE_4K50_10BIT_STATUS.md`,
`analysis/CLAUDE_REVIEW_SA80.md`.

## 4. Derived media committed in `docs/`

| File | Derived from | What it is | SHA-256 |
|---|---|---|---|
| `img/og_stock_4k50_10bit_16x9.jpg` | `MVI_7703` @ t=2 s | stock 4K50 10-bit 3840×2160 frame, scaled 1600 px | `f995591a0c5ccd99026acd9dd6a5a7bfc70dd2064d47795324448d0b8e4827ec` |
| `img/og_4k50_10bit_frame.jpg` | `MVI_7699` @ t=10 s | Open Gate 4K50 10-bit 3840×2560 frame, scaled 1600 px | `7b9445237e21e84ad5bb5d3922ed54ada6c3a40ac48f1e97ce210b618074e84f` |
| `og_4k50_10bit_6s.mp4` | `MVI_7699` t=8..14 s | 960×640 H.264, 50 fps, 300 frames | `c2d150e45a29fbac61f58c3e960d02493022f70c1bfc15264c2772627cc1241d` |
| `og_4k50_10bit_6s.gif` | same clip, fps=6, 360 px | inline preview | `68bf6590a55c5821f4d7d1182bd7a9beda712614627e36cef154fc83eb09e38c` |
| `img/craw_1080p_ob_strip.jpg` | `M13-2346.MLV` frame 2 (decoded, 1920×1080) | shows the left optical-black strip (154 columns) | `f2a9d30b1e0df33c70b1a72d895c819acd22272234d68b37754cee750de02e39` |
| `img/craw_1080p_cropped.jpg` | same frame, columns 154..1920 | after `craw.skip_x = 154` | `eba9c8bdc0cbf8e1fbc7c866f64bc57276021f1ddde39b552f668767a34267a5` |
| `craw_1080p_6s.mp4` | C-RAW 1080p 149-frame preview (decoded `.MLV`) | 960×540 H.264, 25 fps, 149 frames | `8862bf128950c4350a84d53c7157d0b8996ac8760a41af8b22f2778c81656b23` |
| `craw_1080p_6s.gif` | same, fps=6, 360 px | inline preview | `1e5c2072739c829dc7d369ba5fa2fc47bc2d3b6c6ef9299ba06417ff4bec1baf` |

The 1080p C-RAW clip is `M13-2346.MLV` on the card (1920×1080, CRXV, 14-bit, 149 frames); the
6K C-RAW clip used in the status doc is `M13-2344.MLV` (6016×3400, 11 frames,
`sha256 69ec9c1bf48ab1aad88d3d51824fc1c9378a29e4e52e28656fb110b6c517991e`).

## 5. Reproduce

```bash
# frame stills
ffmpeg -ss 10 -i MVI_7699.MP4 -frames:v 1 -vf scale=1600:-1 -q:v 3 og_4k50_10bit_frame.jpg
ffmpeg -ss 2  -i MVI_7703.MP4 -frames:v 1 -vf scale=1600:-1 -q:v 3 og_stock_4k50_10bit_16x9.jpg

# 6 s clip (MP4 + GIF) from the 102.72 s Open Gate 10-bit take
ffmpeg -ss 8 -t 6 -i MVI_7699.MP4 -vf scale=960:640 -c:v libx264 -preset slow -crf 27 \
       -pix_fmt yuv420p -movflags +faststart -an og_4k50_10bit_6s.mp4
ffmpeg -ss 8 -t 6 -i MVI_7699.MP4 \
       -vf "fps=6,scale=360:-1,split[s0][s1];[s0]palettegen=max_colors=96[p];[s1][p]paletteuse=dither=bayer:bayer_scale=4" \
       og_4k50_10bit_6s.gif

# C-RAW frame + OB crop (decode the MLV with analysis/craw_hw/M13-2346_dng/crxdec.cpp first)
ffmpeg -ss 2 -i M13-2346_preview.mp4 -frames:v 1 -pix_fmt rgb24 craw_full.png
python3 - <<'PY'
from PIL import Image
im = Image.open("craw_full.png"); w, h = im.size
im.crop((154, 0, w, h)).save("craw_1080p_cropped.jpg", quality=88)
PY
```

On the camera: `Open Gate ▸ Enable OG 50/60p 10-bit` (cold boot first), 4K 50p, HEVC 10-bit +
C-Log3, REC; `Open Gate ▸ Enable Open Gate 50/60p` for 8-bit H.264.
