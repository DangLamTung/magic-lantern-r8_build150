# Evidence & how to verify

Everything below was produced on a real **Canon EOS R8**, firmware **`1.5.0`** (ROM `gang100.bin`),
with the Magic Lantern port in this repository (`ogate` + `mlv_lite`). Raw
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

The clips in this table are **HEVC 10-bit 4:2:2** (`codec_name=hevc`, `profile=Rext`, `pix_fmt=yuv422p10le`), 50 fps except `MVI_7696`.

| File | Mode | Video | Frames / duration | Bitrate | Size (bytes) | mtime (2026-12-14) | SHA-256 |
|---|---|---|---|---|---|---|---|
| `MVI_7696.MP4` | **Open Gate 4K 10-bit 25p** (C-Log3) | 3840×2560 | 139 / 5.56 s | 193.7 Mbit/s | 135 371 380 | 22:37 | `a97d3330ce70e9726b479961de82b6e129d620364a7ab843aafa2786703f3d4b` |
| `MVI_7699.MP4` | **Open Gate 4K 10-bit 50p** | 3840×2560 | 5136 / 102.72 s | 323.5 Mbit/s | 4 158 242 092 | 23:31 | `c8f2d4bba5e0a968c3513b3dc3fbb728cca7cd2ccbe15b20b8d6309bbfe1c53f` |
| `MVI_7700.MP4` | Open Gate 4K 10-bit 50p | 3840×2560 | 5136 / 102.72 s | 323.4 Mbit/s | 4 156 513 332 | 23:33 | `86564f9e98f047cade35a52311931c858e83b5ad0abfb39104678152e10e0ef1` |
| `MVI_7701.MP4` | Open Gate 4K 10-bit 50p | 3840×2560 | 5136 / 102.72 s | 323.4 Mbit/s | 4 156 601 412 | 23:35 | `9c9773c5c84433db7922410deba103a8021bc4aa4c13874bc17e9eda06df90c9` |
| `MVI_7702.MP4` | Open Gate 4K 10-bit 50p | 3840×2560 | 1426 / 28.52 s | 323.6 Mbit/s | 1 155 322 656 | 23:35 | `8e4e58a0b690cf5cc6688f219dff2c8946317f615e24b87cb8467434bc725de1` |
| `MVI_7703.MP4` | **stock** Canon 4K 50p 10-bit (no Open Gate) | 3840×2160 | 400 / 8.00 s | 324.8 Mbit/s | 325 644 200 | 23:46 | `1be943397c580c6d42fec7e637877721663c8bf045b18b6ce25bb64e8934254f` |

The 8-bit Open Gate clip shown in the README is `MVI_7734.MP4` (2026-12-15): H.264 High, `yuvj420p`, 3840×2560,
50 fps, 658 frames / 13.16 s, 221.7 Mbit/s, 365 744 560 bytes,
SHA-256 `d5a4e299feaa252a9477254c3891cf7f16e1f838b8f647cfe9dfdb441f77b67a`.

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
M1 105.50 + M2 13.00 + M3 6.75 + M4 0.10 MiB all in Heap 5; `h11=FREED` and `refB=0` show Suite B
closed on each stop.
(The `encpool` verify line prints `stock` and the apply line prints `ring=5/cme=10` for this preset:
both were wrong labels in that build of `ogate.c`, corrected since; the values above are the real ones.)

Memory layout and known issues: [OPEN_GATE.md](OPEN_GATE.md).

## 4. Derived media committed in `docs/`

| File | Derived from | What it is | SHA-256 |
|---|---|---|---|
| `img/crm_6k_lantern.jpg` | `M24-1750.CRM` frame 129 | 6016×3400, +3 EV, denoised, scaled to 2400 px, recording data added below | `293e712d4d4dcbc338ec32fbebb88efd63685bc8a9fb6e25775e6324a0235975` |
| `img/crm_6k_tree.jpg` | `M24-1752.CRM` frame 0 | whole frame, +3.6 EV, denoised, faces blurred, scaled to 2400 px | `4a07ba4c803769a12607fd8403672d0d29963b8a34b6733720c090c7b3323797` |
| `img/crm_6k_tree_6016.jpg` | `M24-1752.CRM` frame 0 | the same at 6016×3400, not scaled | `5b59384bf00427c7ea94a7c9e1573d78c1968dba3371fca45ad1cf5ee26eee40` |
| `img/crm_6k_crop_map.jpg` | `M24-1752.CRM` frame 0, `M24-1750.CRM` frame 129 | the two whole frames in the 3:2 sensor area, crop boxes, a 2376×900 detail at 100% | `bac4a3b7b7b7dd86011fd7e7831e970fd71a96974fdf6c5cb9af9a58e7f40007` |
| `img/og_4k50_3x2.jpg` | `MVI_7734.MP4` at 8.0 s | 3840×2560 scaled to 2400 px, recording data added below | `426d50ae75459de68ea60526ca23afd3d5b375a19eaa330d8ab5ee0708056037` |
| `img/og_4k50_preview.mp4` | `MVI_7734.MP4`, 7-13 s | 960×640, 50p, H.264, no sound | `79d8f7bae7aabbe4585b4e55bd3e696703b42cd5f95817618c7a07266341d156` |
| `img/gyroflow_og25p.mp4` | `MVI_7839.MP4`, frames 0-111 | full frame, faces blurred, contrast raised, original left and stabilised right, 1920×684, 25p, H.264, no sound | `18661dd53559043d9ddb2141bba11afe34aac7d183f599b1cebe6acc7e521f2e` |
| `img/gyroflow_og25p.webp` | `MVI_7839.MP4`, frames 0-111 | full frame, faces blurred, contrast raised, original left and stabilised right, 1200×428, 12.5p, no sound | `4852f23d4deae705febff7c68b8a9fb17f0231d79bb3193c4349ef26eeab4cd2` |
| `img/site_hero.jpg` | `M24-1750.CRM` frame 129, from `crm_6k_lantern.jpg` | web page: cropped to 2.39:1 | `5fbf7b49cf929849487efeab271e68f8210ccedbcef9ac062d78fbf1a03996e4` |
| `img/site_tree_0ev.jpg` | `M24-1752.CRM` frame 0 | web page: whole frame, not brightened, not denoised, faces blurred, 2400 px | `8f674a787203fa11fcaea3f29024956072043d29d1fb35052b109a40c0382dc4` |
| `img/site_tree_3ev.jpg` | `M24-1752.CRM` frame 0 | web page: same file as `crm_6k_tree.jpg` | `4a07ba4c803769a12607fd8403672d0d29963b8a34b6733720c090c7b3323797` |
| `img/site_lantern_0ev.jpg` | `M24-1750.CRM` frame 129 | web page: whole frame, not brightened, not denoised, 2400 px | `f7909a351b66172083b8e625d0c4b050505ec1c21def337b0704389604699219` |
| `img/site_lantern_3ev.jpg` | `M24-1750.CRM` frame 129 | web page: whole frame, +3 EV, denoised, 2400 px | `defc36aa10a64a2e275db148aafda5a04fb8b4ce11847ea7ce89d163f9c12fbf` |
| `img/site_open_gate.jpg` | `MVI_7734.MP4` at 8.0 s, from `og_4k50_3x2.jpg` | web page: without the recording data, 1800×1200 | `4e1d23656993174f039a8f7fcf6c605dc79d026d3b393d88054b514723f4b3b2` |
| `img/site_gyro_poster.jpg` | `gyroflow_og25p.mp4` | web page: still of the video | `8c82d38a2a1635160c86174f01f9da3dbbfb64f3de1fb12821c3296e2410f4fe` |
| `img/film_ektar100.jpg` | EOS 6D, `samples/dalat/07-yellow-flowers.jpg` in the XPan-Digital-Canon-6D repository | web page: preview computed with the 17³ colour table made for the R8 recipe (Ektar 100), not an R8 photo | `2945a7e82d7a426cf092c4da422d01c97c04b9c0c23579686a04224325ad9144` |
| `img/film_velvia100.jpg` | EOS 6D, `samples/dalat/01-pine-grove-morning.jpg` in the XPan-Digital-Canon-6D repository | web page: preview computed with the 17³ colour table made for the R8 recipe (Velvia 100), not an R8 photo | `555ac6dc3c539fa2a08e2e1fc2b1f083d8a03de8ab7d7e5e259413164d29dfb9` |
| `img/film_gold200.jpg` | EOS 6D, `samples/dalat/02-hillside-pines.jpg` in the XPan-Digital-Canon-6D repository | web page: preview computed with the 17³ colour table made for the R8 recipe (Gold 200), not an R8 photo | `c4262c4f47f0cc790b5bed0b434d0d6e0ea804edf3cbc4b98a5e292751cea7a3` |
| `img/film_hp5.jpg` | EOS 6D, `samples/dalat/10-lake-and-tower.jpg` in the XPan-Digital-Canon-6D repository | web page: preview computed with the 17³ colour table made for the R8 recipe (HP5), not an R8 photo | `04acb30410c7bba4b7cf2081f50e7486ecd249a82071c263225d2ce29c454d82` |
| `img/film_r8_four_stocks.jpg` | EOS R8, `IMG_7853.JPG`, `IMG_7855.JPG`, `IMG_7856.JPG`, `IMG_7857.JPG` | camera JPEGs scaled to 1000 px, labels added. The film names are those in the files' Canon MakerNote | `067c4b9f300db04ba4e5dcf373613e0fb41c0953b3f29709d654d842a7cd3e17` |

The 1080p C-RAW clip is `M13-2346.MLV` on the card (1920×1080, CRXV, 14-bit, 149 frames); the
6K C-RAW clip used in the status doc is `M13-2344.MLV` (6016×3400, 11 frames,
`sha256 69ec9c1bf48ab1aad88d3d51824fc1c9378a29e4e52e28656fb110b6c517991e`).

## 5. Reproduce

On the camera: `Open Gate ▸ Enable OG 50/60p 10-bit` (cold boot first), 4K 50p, HEVC 10-bit +
C-Log3, REC; `Open Gate ▸ Enable Open Gate 50/60p` for 8-bit H.264.
