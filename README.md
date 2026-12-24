<div align="center">

# Magic Lantern for Canon EOS R8

**Firmware `1.5.0` · DIGIC X / Prima · native multi-aspect & XPan · film simulation · 4K Open Gate · gyro log · C-RAW (Canon CRX) · realtime LUT & CLog2 research**

[![Camera](https://img.shields.io/badge/camera-Canon%20EOS%20R8-1f1f1f?style=flat-square)](#)
[![Firmware](https://img.shields.io/badge/firmware-1.5.0-2f6fdb?style=flat-square)](#)
[![Platform](https://img.shields.io/badge/platform-DIGIC%20X%20%2F%20Prima-ff7a1a?style=flat-square)](#)
[![License](https://img.shields.io/badge/license-GPL--2.0-2ea44f?style=flat-square)](https://www.gnu.org/licenses/old-licenses/gpl-2.0.html)
[![Hardware](https://img.shields.io/badge/verified-on%20real%20EOS%20R8-brightgreen?style=flat-square)](#evidence)
[![Companion](https://img.shields.io/badge/companion-qemu--canon--r8-6f42c1?style=flat-square)](https://github.com/DangLamTung/qemu-canon-r8)

**Native XPan / multi-aspect** · **Film Simulation (Film Shelf + PF3)** · **Open Gate 3:2 & cinema aspects** · **RAW + C-RAW / CRX encoder** · **Realtime 3D LUT & CLog2 R&D**

[Quick start](#quick-start) · [Features](#feature-matrix) · [XPan](#native-xpan--multi-aspect) · [Film Sim](#film-simulation) · [Open Gate](#open-gate-4k--aspect-ratios) · [Gyro](#gyro-log-for-gyroflow) · [RAW & CRX](#raw--c-raw--canon-crx-encoder) · [LUT / CLog2](#realtime-lut--clog2-research) · [Evidence](#evidence) · [Companion QEMU](https://github.com/DangLamTung/qemu-canon-r8)

</div>

---

## What is this?

A Magic Lantern source tree (`digic-x-is-happening` base) **ported, extended and verified for the Canon EOS R8 on firmware `1.5.0`** (internal `5.7.9 0022(0b)`). It is not only a bring-up port: it adds camera features that the stock R8 does not expose.

- **`xpan_mmu`** — native multi-aspect: stills at 6000×2208 (65:24 XPan), 2.39:1, 2.35:1, 2.00:1, 1.85:1, 3:1 and a native letterboxed LiveView (no overlay, no ISR).
- **`fsgui`** — in-camera Film Shelf: 26 film recipes (PF3 → Canon User Def 1), ColorChecker, vector scope, canister labels, 12-wedge Colour Creator, WB Shift, grain/halation.
- **`ogate`** — Open Gate 4K: 3:2 `3840×2560` and cinema aspect presets, 8-bit up to 50p, 10-bit 25/30p and **10-bit 50p HEVC 4:2:2 C-Log3 up to 102.72 s**. `ogqpmax` reduces the stripes in 10-bit clips.
- **`gyro_probe`** — logs the camera's gyro and accelerometer while Canon records, for Gyroflow. Works together with Open Gate; those files are not aligned to the video yet.
- **`mlv_lite` + `craw_crx`** — RAW and **C-RAW**: Canon's own CRX / CR3 lossless encoder driven directly, 14-bit C-RAW in a standard `.MLV`; 1080p, 1440p and 6K recorded and decoded. Also lossy **`.CRM`** (Cinema RAW Light): 4K 3840×2160 for 118 s and 6016×2516 for 87 s.
- **`lvlut`** — realtime 3D LUT: replace Canon's C-Log 3 "Lucky" 25³ cube in RAM (no flash), with `.lut`/`.cube` conversion and a C-Log 3 → C-Log 2 transform; **CLog2 research** (the real 1D tone table) is tracked in [REALTIME_LUT_CLOG2.md](docs/REALTIME_LUT_CLOG2.md).

> **No Canon firmware is distributed in this repository.** Magic Lantern is GPLv2; you need a `gang100.bin` dump of firmware `1.5.0` for the QEMU companion, and you supply your own film recipes / LUTs. See [Legal](#legal--credits).

Companion emulator, QEMU regression suite and ROM research notes: **[DangLamTung/qemu-canon-r8](https://github.com/DangLamTung/qemu-canon-r8)**.

---

## Feature matrix

| Feature | Module(s) | Status | Where |
|---|---|---|---|
| Core ML port: boot, menu, tasks, modules, FIO, `XCM[2]` compositor, Global Draw, **XPan 2.71:1 cropmark** | core, `platform/R8.150` | ✅ real R8 | [§ Core](#core--global-draw) |
| **Native XPan / Multi-Aspect** — native still JPEG + native LiveView letterbox | `xpan_mmu` | ✅ stills 65:24, 2.39:1, 2.35:1 verified on R8; 2.00/1.85/3:1 presets | [§ XPan](#native-xpan--multi-aspect) |
| **Film Simulation** — Film Shelf, PF3/User Def 1, Colour Creator, WB Shift, grain/halation | `fsgui`, `fspost`, `fshook` | ✅ PF3 → LiveView switching on R8; Film Shelf/creator QEMU-verified; `fspost`/`yuvhook` optional/experimental | [§ Film Sim](#film-simulation) |
| **Open Gate 4K** — 3:2 `3840×2560`, 4K50 10-bit HEVC, cinema aspect presets | `ogate` | ✅ 8-bit and 10-bit, 25p and 50p on R8; 1.90/2.00/2.39/2.70 presets. **Known issue: autofocus is slower than stock and hunts** | [§ Open Gate](#open-gate-4k--aspect-ratios) |
| **Open Gate 10-bit stripe reduction** — narrower encoder QP range | `ogqpmax` | 🟡 range 12-20 at 25p: no visible stripes in the frames checked, not a full repair; 50p untested; OFF at every boot | [§ Open Gate](#open-gate-4k--aspect-ratios) |
| **Gyro log for Gyroflow** — runs in parallel with REC, also with Open Gate | `gyro_probe` | 🟡 logging works on R8 (4K25 and Open Gate 25p); alignment to the video unproven, Open Gate and 10-bit files are not aligned | [§ Gyro](#gyro-log-for-gyroflow) |
| **RAW** — uncompressed 14-bit MLV, readout/aspect/resolution control | `mlv_lite` | ✅ | [§ RAW & CRX](#raw--c-raw--canon-crx-encoder) |
| **C-RAW / CRX encoder** — Canon CR3 lossless from the RAW-LV surface | `mlv_lite`, `craw_crx` | 🟡 14/12/10-bit clips recorded and decoded; with the fix for torn frames 1440p 12-bit (1,552 frames) and 6016×2516 10-bit (418) have none; 1080p 10-bit not re-tested | [§ RAW & CRX](#raw--c-raw--canon-crx-encoder) |
| **CRM** — 12-bit lossy Cinema RAW Light from the RAW-LV surface | `mlv_lite`, `craw_crx` | 🟡 25p: 3840×2160 118 s and 6016×2516 87 s without a frame lost by the encoder; three clips stopped at or soon after the start, cause unknown; Canon Cinema RAW Development does not open the files | [§ RAW & CRX](#raw--c-raw--canon-crx-encoder) |
| **Realtime 3D LUT** — replace Canon's C-Log 3 Lucky cube | `lvlut` | ✅ apply + verify + revert on R8; C-Log 3 video/LV only | [§ LUT/CLog2](#realtime-lut--clog2-research) |
| **CLog 2** — CLog3→CLog2 transform / real 1D tone table | `lvlut`, `ogprobe` | 🧪 research: approximate via cube works; **native 1D tone table not yet** | [§ LUT/CLog2](#realtime-lut--clog2-research) |
| Custom shutter / startup / half-shutter sounds | `audiose` | 🟡 on-card WAV, optional | [§ Other modules](#other-modules) |
| Post-shot film grain + halation + aspect crop | `fspost` | 🧪 optional, safe default (no processing while LV streams) | [§ Film Sim](#film-simulation) |
| CRX / tone / state probes | `ogprobe`, `fshook`, `craw_rec` | 🧪 developer tools | [§ Other modules](#other-modules) |

Legend: ✅ verified on a real EOS R8 with logs/clips · 🟡 works with caveats · 🧪 experimental / research.

<table>
<tr>
<td width="50%" align="center"><img src="docs/img/og_4k50_10bit_frame.jpg" alt="Open Gate 4K50 10-bit"><br><sub><b>Open Gate 4K50 10-bit HEVC 4:2:2 · 3840×2560 · 323 Mbit/s</b></sub></td>
<td width="50%" align="center"><img src="docs/img/film_shelf.png" alt="Film Shelf"><br><sub><b>Film Shelf — Film Simulation / User Def 1 recipes</b></sub></td>
</tr>
<tr>
<td width="50%" align="center"><img src="docs/img/xpan271.png" alt="XPan 2.71:1"><br><sub><b>XPan 2.71:1 — Global Draw guide; <code>xpan_mmu</code> makes it native</b></sub></td>
<td width="50%" align="center"><img src="docs/img/craw_1080p_cropped.jpg" alt="C-RAW 1080p"><br><sub><b>C-RAW 14-bit — decoded from the <code>.MLV</code></b></sub></td>
</tr>
</table>

---

## Native XPan & Multi-Aspect

The R8's stock aspect menu has only 3:2 / 4:3 / 16:9 / 1:1. **`xpan_mmu` makes other ratios native** in two independent, opt-in ways — and unlike a cropmark they change the actual pixels:

1. **Still pipeline (18 ROM words, 2 MMU pages)** — the Resizer/Cropper `y0`/`H`, the L/M1/S1/S2 JPEG heights and the H2SO → JPEG handoff. Canon's own JPEG encoder then writes **6000×h** directly (e.g. **6000×2208** for 65:24 XPan).
2. **LiveView window (18 RAM words in Canon's frame-row table at `0x00022AC4`)** — native letterbox, no overlay, no CBR/ISR. Rows for LCD + both EVF windows.

| Preset (`Film ▸ Aspect Ratio ▸ Native Aspect (MMU)`) | Ratio | Still JPEG | Verified on R8 |
|---|---|---|---|
| `OFF (16:9 Stock)` | 16:9 | 6000×3368 | ✅ stock after OFF |
| **`65:24 XPan`** | **2.71:1** | **6000×2208** | ✅ `IMG_7315..7318` |
| `2.39:1 Scope` | 2.39:1 | 6000×2512 | ✅ |
| `2.35:1 Cinema` | 2.35:1 | 6000×2560 | ✅ |
| `2.00:1 Univisium` | 2.00:1 | 6000×3008 | preset |
| `1.85:1 Flat` | 1.85:1 | 6000×3248 | preset |
| `3:1 Pano (6x17)` | 3:1 | 6000×2000 | preset |

- `LiveView Native`: `OFF` / `Main rows` (LCD 1/6, EVF 11/16, 21/26) / `Alt rows` (4/14/24).
- Taller ratios (4:3, 1:1) need Canon's own cropping slot (`Film ▸ Aspect Ratio ▸ Canon cropping slot`), because only ratios wider than 16:9 fit the stock window.
- **Open Gate must be OFF** (and rebooted): `xpan_mmu` requires the stock sensor window/image height and refuses otherwise. There is no CBR/ISR; every write checks the stock value first; a reboot restores stock.
- Also available: the **Global Draw `XPan 2.71:1` guide** (`ML/CROPMKS/XPAN271.BMP`, `INFO` toggles Canon HUD/clean LV), **`ogate` XPan Video 2.70:1** (3840×1424 movie), **`fspost`** post-shot 65:24 crop, and the Film Shelf XPan guide.

Full details: **[docs/NATIVE_XPAN.md](docs/NATIVE_XPAN.md)**.

---

## Film Simulation

Film looks are applied by **Canon's own DSP** through **User Def 1** (`PROP_PC_FLAVOR1_PARAM 0x04010001`): an **83,036-byte** Custom Picture Style blob (4 × 17³ YCbCr LUTs + 4 KiB tail) loaded from an SD file. No ROM patch is involved, and the main look is not software-processed.

### Film Shelf (`fsgui`)

`Film ▸ Film Sim` opens the full-screen **Film Shelf** — browse with the wheel / ◄ ►, **`SET` applies**, `MENU`/`Q` exits. Scrolling never writes anything; only an explicit `SET` touches the Picture Style property.

- Per-film: brand colour, ISO, format/process, **24-patch ColorChecker** (top = scene, bottom = film), **GRAIN / HALATION / STRENGTH**, recipe box (WB / GM / EV), **vector scope**, canister label — from `ML/FILMSIM/SHELF.DAT`.
- **Colour Creator** (`Film ▸ Colour Wheel`): 12-wedge wheel — saturation / luminance / hue per wedge; `INFO` changes the panel (wheel, tone, FX, 10 slots), `PLAY` saves the `.fs` recipe; bake to `BAKED.BIN` on the camera.
- **White Balance Shift**: `PROP_WBS_BA` / `PROP_WBS_GM`, write on `SET` only, live readback.
- **Grain + Halation**: the shelf's values feed `ML/SETTINGS/yuvhook.fs` (bridge to the experimental in-shutter `yuvhook` module; companion build).
- **Look / tools**: LiveView film badge, XPan 65:24 guide, reload `ML/FILM/`, backup User Def 1, load/save `.fs`, bake.
- Film packs are **not bundled** (third-party recipes are your choice); the test card held 26 `.BIN` + `.REC` recipes. `ML/FILM/<STEM>.BIN` is the 83,036-byte recipe; `<STEM>.REC` carries `NAME`, `BRAND`, `WB_BA`, `WB_GM`, `ASPECT`.

| Film Shelf — Portra 800 + halation | Film Shelf — E100 |
|---|---|
| ![Film Shelf](docs/img/film_shelf.png) | ![Film Shelf E100](docs/img/film_shelf_e100.png) |

| Colour Creator (12 wedges) | White Balance Shift |
|---|---|
| ![Colour Creator](docs/img/colour_creator.png) | ![White Balance](docs/img/white_balance.png) |

### Grain, halation & post-shot (`fspost`)

- **`fspost`** (`Film ▸ Film Post`) — *post-shot* pass on `DCIM/100CANON/IMG_xxxx.JPG`: optional 65:24 / 2.39 / 2.00 / 16:9 / 4:3 / 6:7 / 1:1 crop, film grain, CineStill-style halation, quality; writes `XP_*.JPG`, preserves the original `.JPG` and `.CR3`. Full or half resolution; `fspost.lvrun=0` by default (never decodes multi-MB JPEGs while LiveView streams).
- **`fshook`** (`Debug ▸ fshook`) — read-only post-develop stage probe.
- **`yuvhook`** — in-shutter grain + halation on the YUV plane (experimental, not in this repository; without it `Film ▸ Grain + Halation` does nothing).

**Status:** PF3/User Def 1 upload and LiveView switching (`VELVIA → TREX_BW → CCHROME/PORTRA4`) are verified on a real R8 (`FSGUI.LOG: ACTIVE: FJ_CLNEG rc=0`); the Film Shelf UI/Colour Creator are verified in QEMU (`tools/shelf_art/screens/` in the companion tree); `fspost`/`yuvhook` are optional experimental paths. **Picture Styles affect JPEG + LiveView + non-log video — not RAW/CRX** (for RAW use the post-LUTs or grade in post).

Full details: **[docs/FILM_SIMULATION.md](docs/FILM_SIMULATION.md)**.

---

## Open Gate 4K & aspect ratios

`ogate` (`Movie ▸ Open Gate`) opens the sensor window to 3:2 at 2560 lines on the stock R8 mode tables: row 6 → slot 0, timing T2/T6, hivshd, aegrid 4000, post-dev 2560, MNAV, encoder size/level rows, ring 7 / CME 10, HEVC UHD rows. Presets:

| Preset | Mode | Card result (real R8) |
|---|---|---|
| `Enable Open Gate (24-30p)` | 4K 24–30p, 8-bit H.264 (`3840×2560`) | clips up to 13.68 s, 117–222 Mbit/s (`MVI_7686..7691`) |
| `Enable Open Gate (24-30p)` + 10-bit HEVC / C-Log3 | 4K 25p, 10-bit HEVC 4:2:2 (`3840×2560`) | `MVI_7696` 5.56 s, 194 Mbit/s; `MVI_7699` 6 s sample |
| `Enable Open Gate 50/60p` | 4K 50/60p, 8-bit H.264 (`3840×2560`) | 6.08–13.68 s, up to 222 Mbit/s |
| **`Enable OG 50/60p 10-bit`** | **4K 50p, 10-bit HEVC 4:2:2 C-Log3 (`3840×2560`)** | **102.72 s / 5136 frames / 323 Mbit/s / 4.15 GB** (`MVI_7700/7701`), 28.52 s (`MVI_7702`) |

### Video aspect ratios (Open Gate)

`Open Gate ▸ Options ▸ Widescreen presets` (and `ogate.video_ar`) — all 3840 wide:

| Preset | Resolution | Ratio |
|---|---|---|
| **3:2 Open Gate** (default) | **3840×2560** | 3:2 — the hardware-verified mode |
| `DCI Cinema 1.90:1` | 3840×2024 | 1.90:1 |
| `Univisium 2.00:1` | 3840×1920 | 2.00:1 |
| `CinemaScope 2.39:1` | 3840×1608 | 2.39:1 |
| `XPan Video 2.70:1` | 3840×1424 | 2.70:1 |
| `4K50 Tall (exp)` | 3840×2384 | experimental 50p tall variant |

The 3:2 preset is the verified one in `docs/EVIDENCE.md`; the cinema widescreen presets are one-click variants of the same encoder/playback path (not all individually hardware-verified — test per mode).

Stock 4K50 10-bit (`3840×2160`) vs Open Gate 10-bit 50p (`3840×2560`):

| Stock `MVI_7703` | Open Gate 10-bit 50p `MVI_7699` |
|---|---|
| ![Stock 4K50 10-bit](docs/img/og_stock_4k50_10bit_16x9.jpg) | ![Open Gate 4K50 10-bit](docs/img/og_4k50_10bit_frame.jpg) |

6 s of the 10-bit 50p Open Gate clip: [`docs/og_4k50_10bit_6s.mp4`](docs/og_4k50_10bit_6s.mp4)

![Open Gate 10-bit 50p preview](docs/og_4k50_10bit_6s.gif)

### Key points & limits

- **10-bit 50p needs a cold boot**: Suite A `0x80` (Heap 5 = 166.08 MiB; `sA=0xe0f3fb28`, `h5s=0xa615400`, `h5u=0x7d5b000`), Ring=7, CME=10, M1 105.50 MiB, M2..M4 = 13.00 / 6.75 / 0.10 MiB **in Heap 5**. With M2..M4 in Heap 11 (Suite B) the record setup aborts silently. Use this preset right after a cold boot, before the first clip. Switching between the other presets re-applies the layout by itself, and presets are refused while recording (both tested in the emulator only).
- **Bitrate**: Canon IPB 323 Mbit/s (~40 MB/s, ~12 GB / 5 min); use IPB Light (~161 Mbit/s) or a V60+ card for longer takes.
- **Playback of 3840×any**: the playback-size index and encoder size-class patches let 3840×2560/2024/1608/1424 pass as UHD; `Live View 3:2 full` expands the LCD/EVF window to 3:2.
- **Stripes in 10-bit**: at 2560 rows the HEVC encoder controls quality in 64-row units, and the lower 32 rows of each unit get almost no data. Turn on `Movie ▸ OG 10-bit QP range ▸ 12-20` (`ogqpmax`) before REC; it starts OFF at every boot. At 25p this removed the visible stripes in the frames checked, but 2 of 8 measured windows were still uneven. 8-bit has no stripes. Results: [docs/OGATE_10BIT_QP_RANGE.md](docs/OGATE_10BIT_QP_RANGE.md).
- **Slow autofocus and hunting**: Open Gate has to use another AF mode, which averages 1 AF frame per measurement instead of 3 and reads fewer sensor rows. This is the likely cause, not yet proven on the camera, and there is no fix in this repository. Use manual focus or lock focus before REC when it matters.
- **Not compatible with `xpan_mmu`** (sensor window/height conflict). `ogate` patches are RAM/MMU only; `Disable / Revert all` + reboot restores stock. Do not combine with RAW/C-RAW recording.
- Evidence: clip hashes, `ffprobe` fields and verbatim `OGATE.LOG` excerpt in **[docs/EVIDENCE.md](docs/EVIDENCE.md)**; configuration and known issues in **[docs/OPEN_GATE.md](docs/OPEN_GATE.md)**.

---

## Gyro log for Gyroflow

`gyro_probe` (menu `Gyro`) records the camera's own gyro (up to 8 kHz) and accelerometer (about 330 Hz) while Canon records video.

| Recording | File next to the clip | Aligned to the video? |
|---|---|---|
| 4K 25p `3840×2160`, H.264 8-bit, Digital IS OFF, fixed shutter | `MVI_xxxx.GCSV` | Written as aligned; accuracy **not proven** |
| **Open Gate** `3840×2560` | `MVI_xxxx_RAW.GCSV` | **No** |
| 10-bit HEVC, 24/30/50/60p, anything else | `MVI_xxxx_RAW.GCSV` | **No** |

- **With Open Gate**: tested on the R8 at 25p 8-bit (`MVI_7799`): 267 frames, 109,551 gyro samples, none lost. The file stays RAW because the Open Gate sensor readout time has not been measured.
- **Use**: `Gyro log: start`, REC, stop REC, `Gyro log: stop (save GCSV)`. Keep it under about 16 s and record one clip per log.
- Do not load `eislog.mo` together with `gyroprb.mo`.

Full details: **[docs/GYRO.md](docs/GYRO.md)**.

---

## RAW & C-RAW / Canon CRX encoder

`raw_video/mlv_lite` (with `craw_crx.c`) records both uncompressed RAW and **C-RAW**, where every frame is compressed by **Canon's own CRX lossless encoder** — the same engine used for in-camera C-RAW / `.CR3` stills — and written as a `CRXV` record inside a standard `.MLV`.

### Readouts, resolutions & RAW aspect ratios

| Readout | Tap | Binning / skipping | Squeeze | Selected by |
|---|---|---|---|---|
| **3×6** | 2064×688 | 3× horizontal, 6× vertical | **2× anamorphic** | `Standby: Low res. ON` (default) |
| **3×3** | 2064×1168 | 3× horizontal, 3× vertical | 1× | FHD + `Standby: Low res. OFF` |
| **1:1** | 6192×3496 | none | 1× | 4K UHD / FHD crop + `Standby: Low res. OFF` |
| **1:1 zoom** | 6192×4120 | none | 1× | zoom x5 / x10 |

- **There is no 2×2 binning readout on R8** (1×1, 3×3, 3×6 only; 2:1/3:1 row binning belongs to the Open Gate movie path, not the RAW tap). Binning is a whole-sensor mode chosen by the Canon movie mode + "Standby: Low res." (`raw.standby_low_res`); ML cannot set an arbitrary binning.
- **CRX size** (`raw.crx_size`): one choice for width and height — `1920x1080`, `2560x1440`, `3520x1980`, `6016x3400 16:9`, `6016x2516 2.39:1`, `4016x2256 full width` (not a crop; 142 s recorded as `.CRM` without a lost frame), `3840x2560 3:2 crop`, `3840x2160 crop`. Resolution, Max area and Aspect ratio are hidden for CRX. Everything above 1080p needs the 1:1 readout (otherwise REC is refused); lossless 6K records short bursts: 16.7 s at 6016×2516 10-bit in the one clip made so far; as `.CRM` the same size ran 87 s. It is not 2517 because frame heights must be even.
- In the binned readouts CRX records 1920×1080 (3×3) or 1920×540 to be stretched 2× (3×6). 3×6 was tested before the crop-origin fix; 3×3 still needs a re-test.
- **Resolution presets** (not CRX): 640 to 6200, plus **3840** and **6016** (`raw.res_x`, fine-tune with `raw.res_x_fine`), limited to what the readout offers. In the 1:1 readout 3520×1980 is a 1.70× crop of the full sensor width.
- **RAW aspect ratios** (`raw.aspect.ratio`, not CRX): all 18 presets from `5:1` to `1:2` can be selected. Recorded so far: 16:9 and 3:2.
- `raw.output_format`: `0` RAW 14-bit, `1` 12-bit, `2` 10-bit, `6` CRX 14-bit, `7` CRX 12-bit, `8` CRX 10-bit, `10` CRM 12-bit (`3–5` LJ92 does not exist on DIGIC X and is skipped in the menu). 12- and 10-bit CRX record a real 12/10-bit sensor stream; clips of both decode correctly.
- The window is centred in the readout's active area. 3×6 is anamorphic: `RAWC` records the squeeze for post.
- **50/60p RAW/C-RAW is refused** (Canon `SensorDriverState` assert at 50p when the raw path is live); use 24/25/30p.

### CRX encoder — how it works

- **Canon's CRX encoder via algsmgr**: `ALGSMGR_StartEncode 0xE0A2D0EC`, `GetMainHeader 0xE0A2D656`, `GetRingList 0xE0A2D59C`, `FreeEncBuffer 0xE0A2D6A2`. The 22-word descriptor holds the size, the bit depth the sensor data is packed with (14, 12 or 10), its IBus address and its pitch in pixels.
- **Source**: the full-size frame written by the sensor DMA (double buffering), with the crop window applied. The encoder starts when the last row of the window has arrived. One frame is encoded while the next one is captured.
- **Storage**: the result is copied into a frame slot that shrinks to the compressed size; the writer saves all consecutive frames with one large write. Details: [`docs/CRAW_WRITE_NOTES.md`](docs/CRAW_WRITE_NOTES.md).
- **Container**: each VIDF payload is a `CRXV` record — 192-byte header (`CRXV`, ver 1, `n`, `hs`, sizes at +32), CMP1 main header at +192, bitstream chunks, everything 64-byte padded. MLV `videoClass = 0x1001` (`RAW | CRX`, flag `0x1000`, matching the EOS R `crx2mlv.py` convention). Decode with the LibRaw-based `crxdec`; C-RAW is linear — use `tools/lut/post/*.cube` in post if you want C-Log/look. No ROM/flash patch: only the encoder-init word is touched and restored.

### Measured C-RAW clips (real EOS R8)

| Configuration | Frames / duration | Frame size | bpp | notes |
|---|---|---|---|---|
| 1920×540 14-bit (3×6 anamorphic) | 131 / 5.2 s | 737,865 B | 5.69 | early clip, before crop fix |
| **1920×1080 14-bit** (1:1) | **149 / 6 s** | **~1.37 MB** | ~5.3 | decoded |
| **2560×1440 14-bit** (1:1) | **285 / 11.4 s** | **3.16 MB** | **6.85** | decoded 285/285 (`M16-0006.MLV`); buffer-full, not encoder; drained ~55 s |
| **6016×3400 14-bit** (1:1) | **11** | ~14.5–17.5 MB (model) | — | decoded 11/11; encode 20–59 ms/frame |
| **2560×1440 12-bit** (1:1), new writer | **1,552 / 62 s** | **2.97 MB** | **6.44** | decoded 1552/1552, none torn, none missing (`M23-1443.MLV`); buffer full |
| **6016×2516 10-bit** (1:1), new writer | **418 / 16.7 s** | **4.3 MB** | **2.27** | decoded 418/418, none torn, 1 frame missing at the start (`M23-1409.MLV`); buffer full |

### Measured CRM clips (12-bit, lossy, 25p, 1:1 readout)

| Size | Crop | Frames / duration | Frame size | bpp | Average rate | notes |
|---|---|---|---|---|---|---|
| **3840×2160** | 1.57× | **2,944 / 118 s** | **1.30 MB** | 1.25 | 30.9 MiB/s | none lost, stopped with REC (`M24-1338.CRM`) |
| **3840×2560** | 1.57× | **2,777 / 111 s** | **1.51 MB** | 1.23 | 35.9 MiB/s | none lost by the encoder, ended at 4 GB (`M24-1216.CRM`) |
| **6016×2516** | 1.00× | **2,100 / 84 s** | **2.00 MB** | 1.06 | 47.6 MiB/s | 2,186 encoded in 87 s, the last 86 cut at 4 GB (`M24-1341.CRM`) |
| **3520×1980** | 1.70× | **1,906 / 76 s** | **1.31 MB** | 1.54 | 31 MiB/s | none lost (`M24-1115.CRM`) |

There is no fixed bitrate, the size follows the scene: 6016×2516 needed 37 MiB/s for a dark room and up to 119 MiB/s for a
screen full of text, and the test card writes 47-49 MiB/s. Clips should now go on in a new file after 4 GB; that is not tested on the
body yet. Canon Cinema RAW Development refuses the files; Resolve and Premiere were not tried.
Details: [docs/RAW_CRAW_CRX.md](docs/RAW_CRAW_CRX.md), sections 4, 5 and 7.

### Lossless and lossy CRX

| | Lossless (`.MLV`) | Lossy (`.CRM`) |
|---|---|---|
| Method | prediction and short codes, nothing is lost | 3-level wavelet, then rounding of fine detail |
| Bits per pixel | 5.0-7.1 at 14 bits, 5.1-6.4 at 12, 2.2-2.9 at 10 | 1.06-1.71 (12-bit sensor data) |
| Size control | none, the scene decides | none: constant quality, the scene decides |

In the lossy mode the coarse picture is kept exactly and only fine detail is rounded, a little more in bright areas than in dark ones.
Numbers, stream format and open questions: **[docs/CRX_RESEARCH.md](docs/CRX_RESEARCH.md)**.

### Opening the clips: our MLV App fork

**[DangLamTung/MLV-App, branch `claude/crx-r8`](https://github.com/DangLamTung/MLV-App/tree/claude/crx-r8)** opens CRX lossless `.MLV` and lossy `.CRM` clips of the R8 (picture
only for `.CRM`) and exports DNG. The main MLV App project cannot read them. Build it from the branch, there is no ready-made download.

C-RAW frame decoded from the `.MLV` (old 1080p clip; left 154 columns are the pre-fix optical-black strip, right is the centred crop):

| With OB strip (pre-fix) | Crop-origin fix |
|---|---|
| ![C-RAW OB strip](docs/img/craw_1080p_ob_strip.jpg) | ![C-RAW cropped](docs/img/craw_1080p_cropped.jpg) |

C-RAW 1080p preview — [`docs/craw_1080p_6s.mp4`](docs/craw_1080p_6s.mp4) · 1440p sample — [`docs/craw_1440p_12s.mp4`](docs/craw_1440p_12s.mp4) · [frame 0](docs/img/craw_1440p_frame0.jpg)

### Write speed

- Old writer, measured on the body: 11.5 MB/s, on a card that takes 42.9 MiB/s in large blocks. 1440p 14-bit filled the memory in 11.4 s and needed another ~55 s to save it.
- New writer: frames are compressed when they are captured and saved in blocks of up to 32 MB, so the card is the limit: **47.2 MiB/s (49.5 MB/s)** measured on the body. Each clip gets its own log, `ML/LOGS/<clip>.LOG`.
- At 25 fps, 1080p needs about 44 / 31 / 18 MB/s at 14 / 12 / 10 bits, 1440p about 79 / 56 / 33 MB/s (estimates, depending on the scene).

Full details, readout/aspect tables and ceilings: **[docs/RAW_CRAW_CRX.md](docs/RAW_CRAW_CRX.md)** · writer notes: **[docs/CRAW_WRITE_NOTES.md](docs/CRAW_WRITE_NOTES.md)**.

---

## Realtime LUT & CLog2 research

### What the R8 has: C-Log 3 only

- R8 `1.5.0` has **no CLog2** (no CLog2 strings; only `CLog3`, `0xE04FA6BB`). `GetCLog3LuckyParam @ 0xE04FA58E` returns Canon's **"Lucky" 25³ cube** only when `Clog == 3`.
- The cube is **3 × 25³ × 4 B = 187,500 B at `0xE1477880`** (`*(0x0001845C) + 0xE214`); entry: Y[29:20], U[19:10], V[9:0] (10-bit each). It is in the **develop path**: it affects **C-Log 3 LiveView and H.264/HEVC video**, not stills, non-CLog3 video, or RAW/CRX.

### `lvlut` — realtime 3D LUT

`Movie ▸ Realtime 3D LUT` replaces the Lucky cube **in RAM** through an MMU shadow page (`apply_patches`); **no flash write**, `Revert` restores, reboot always restores stock.

- `Log curve`: `CLog3 (look.*)` / `CLog2 (clog2.*)` / `Converted (cube.lut)` → `look.lut` / `clog2.lut` / `cube.lut`.
- `Apply selected .lut`, `Apply .cube (convert here)` (1D/3D up to 33³, decimated above), `Convert .cube -> cube.lut`, `Cubes written`, `Revert to stock cube`, `Status`.
- Files: 24-byte `LLUT` header (version 1, kind 0 = one cube 62,500 B / 1 = three cubes 187,500 B, slot mask, payload size, sum32 checksum) or legacy raw; verification prints `[0]/[mid]/[last]` into `ML/LOGS/LVLUT.LOG`.
- 9-LUT test battery (identity, invert, mono, chswap, warm, cool, CLog2 ±1 EV, single-cube) in the companion tree; verified on R8: `apply base=0xE146966C area=0xE1477880 size=187500 chunks=4 rc=0`, `verify full … ok [0]=0x00000000 [mid]=0x21100000 [last]=0x36900000`, revert ok; the `FIO_ReadFile` >8192 assert was fixed.
- **C-Log 3 video/LV only**; for stills use Film Simulation, for RAW/CRX use post LUTs (`tools/lut/post/` in the companion repo).

### CLog2 research

CLog2 is the correct layer for a real Canon Log 2: R8's develop path has a **512-entry 1D tone table** loaded by `0xE0840C5C(unit, tbl, ch)` (3 channels), separate from the 25³ colour cube. A 25³ cube transform (`CLog2_encode(CLog3_decode(y))`) is an approximation.

- Implemented: `clog2.lut` / `clog2.cube` (CLog3→CLog2 transform; apply+verify works and changes CLog3 video), ±1 EV test LUTs; `clog2.prof` (2064 B: `CLG2`, version/flags, 2048-byte tone, CRC32) + `lvlut.tone.addr` / `lvlut.tone.expert`. `ogprobe` has a read-only scan for the live table. The hook that captures it at `0xE0840C5C` is in the research tree, not here.
- **Not yet native CLog2**: the runtime 1D tone-table address is not found (config), the captured table's packing/range must be decoded, and a true CLog2 tone table generated and verified. Until then "CLog2" is the approximate CLog3→CLog2 look; the tone-table hook is research [CLOG2_ON_R8.md](https://github.com/DangLamTung/qemu-canon-r8/blob/main/analysis/CLOG2_ON_R8.md) §8–§9.

```mermaid
flowchart LR
    SD["SD: .lut / .cube<br/>ML/LUT/*"] -->|convert/parse| LVLUT["lvlut<br/>25³ cube in MMU shadow"]
    LVLUT -->|apply_patches| CUBE["Canon Lucky cube<br/>0xE1477880 (RAM)"]
    CUBE --> DEV["Develop path<br/>CLog3 only"]
    DEV --> LV["LiveView<br/>(CLog3)"]
    DEV --> VID["H.264 / HEVC video<br/>(CLog3)"]
    TONE["CLog2 research<br/>1D tone table 512 entries<br/>0xE0840C5C"] -.->|not yet native| DEV
    RAW["RAW / MLV / CRX"] -->|post| POST["tools/lut/post/*.cube"]
```

Full details: **[docs/REALTIME_LUT_CLOG2.md](docs/REALTIME_LUT_CLOG2.md)** · companion research: [CLOG2_ON_R8.md](https://github.com/DangLamTung/qemu-canon-r8/blob/main/analysis/CLOG2_ON_R8.md), [R8_CRX_LOSSLESS_RE.md](https://github.com/DangLamTung/qemu-canon-r8/blob/main/analysis/R8_CRX_LOSSLESS_RE.md) — plus the `analysis/LUT_TEST_SET.md`, `PF3_RE_AND_LOAD_COMPARE.md` notes in the research tree.

---

## Core & Global Draw

- **Boot chain on real R8 `1.5.0`**: `EnableBootDisk` → ExFAT VBR → ML; ML core (menu, tasks, modules, FIO, config) runs in LiveView.
- **Dedicated compositor layer `XCM[2]`** — 900×600 ARGB32 via `XCM_V2` / `XimrExe`; ML menu, Global Draw, cropmarks, Film Shelf and overlays are composited there.
- **Global Draw + cropmarks**: `XPan 2.71:1` (`ML/CROPMKS/XPAN271.BMP`) with `INFO` toggling Canon HUD / clean LiveView (`LV_OVERLAYS_MODE == 3`).
- **R8 `1.5.0` bring-up fixes** included: `SensorDriverState.c:2858/2841` boot race (sensor-driver state waits, `msleep(40)` task pacing, disabled risky features during bring-up), ML menu 1 s auto-close on `XCM[2]`, LiveView FPS/freeze (`livev_hiprio_task` priority `0x1d`, 5 Hz cadence).
- **Web GUI** and QEMU tests are in the companion repo (`scripts/r8_gui.py`, `scripts/test_r8_suite.sh`, `PASS=7 FAIL=0`).

---

## Other modules

| Module | Menu | What it does | Status |
|---|---|---|---|
| `fsgui` | `Film` | Film Shelf, Colour Creator, WB Shift, grain/halation bridge, Look tools | ✅ PF3 on R8; UI QEMU-verified |
| `fspost` | `Film` | Post-shot JPEG crop (7 ratios) + film grain + halation (`XP_*.JPG`); preserves originals | 🧪 optional, safe default (`lvrun=0`) |
| `fshook` | `Debug` | Read-only post-develop stage-table / RAM probe → `ML/LOGS/FSHOOK.LOG` | 🧪 probe |
| `gyro_probe` (`gyroprb`) | `Gyro` | Gyro log for Gyroflow, also with Open Gate | 🟡 (see above) |
| `eislog` | `Debug` | Logs Canon's EIS timers; do not load with `gyroprb` | 🧪 probe |
| `xpan_mmu` | `Film` | Native multi-aspect stills + native LiveView letterbox | ✅ 65:24, 2.39, 2.35 on R8 |
| `ogate` | `Movie` | Open Gate 4K 3:2 + widescreen presets, 8-bit/10-bit, playback fixes | ✅ (see above) |
| `ogqpmax` | `Movie` | Reduces the Open Gate 10-bit stripes; always OFF at boot ([details](docs/OGATE_10BIT_QP_RANGE.md)) | 🟡 (see above) |
| `batt_v` | `Overlay` | Battery percentage on the LiveView screen | ✅ |
| `lvlut` | `Movie` | Realtime 3D LUT (Lucky cube), `.cube` conversion, CLog2 tone/profile path | ✅ LUT apply; 🧪 CLog2 |
| `mlv_lite` (`raw_video/`) | `Movie` | RAW / **C-RAW (CRX)** recorder, MLV writer, readouts/aspects | ✅ RAW; 🟡 C-RAW writer |
| `audiose` | `Audio` | Custom on-card WAV for startup / shutter / half-shutter (`ML/SOUNDS/*.WAV`) | 🟡 optional |
| `ogprobe` | `Debug` | CRX/algsmgr probes, state dumps, CLog tone-table scan | 🧪 developer |
| `craw_rec` | — | Early C-RAW container/encoder prototype (superseded by `mlv_lite` + `craw_crx`) | 🧪 legacy |
| `mvtest`, `mmutest`, `bench` | — | Emulator, MMU and speed tests | 🧪 dev |

> **Do not enable these on the R8:** `crop_rec`, `adtglog2`, `edmac`, `edmaclog`, `raw_twk`, `mlv_snd`, `selftest`, `yolo`. They need functions this port does not have, and one module that cannot be linked stops **all** modules from loading.

---

## Quick start

### 1. Build

Use **ARM GNU Toolchain 13.3** (`arm-none-eabi-gcc` 16.x/Homebrew builds without newlib headers fail).

```bash
export PATH="/path/to/arm-gnu-toolchain-13.3.../bin:$PATH"

# core (autoexec.bin + R8_150.sym)
make -C platform/R8.150 CROSS_COMPILE=arm-none-eabi- build/autoexec.bin build/R8_150.sym

# modules (each links against R8_150.sym; build the ones you need)
for m in fsgui fspost fshook lvlut ogate ogqpmax xpan_mmu ogprobe audiose gyro_probe batt_v raw_video/mlv_lite; do
  make -C modules/$m CROSS_COMPILE=arm-none-eabi- || break
done

# check the module sources for mistakes that crash at load
python3 tools/lint_modules.py modules
```

The QEMU companion's `scripts/build_r8_ml.sh` builds the core + modules in one synchronised pass and copies `autoexec.bin`, `R8_150.sym` and `.mo` files to the card tree.

### 2. Prepare the SD card

```
<SD>/
├── autoexec.bin                     ← platform/R8.150/build/autoexec.bin
└── ML/
    ├── MODULES/                     ← R8_150.sym + modules/*.mo (+ raw_video/mlv_lite/mlv_lite.mo)
    ├── FONTS/                       ← data/fonts/*
    ├── CROPMKS/                     ← data/cropmks/* (e.g. XPAN271.BMP)
    ├── SETTINGS/                    ← module .cfg files and <module>.en enable files
    ├── LOGS/                        ← logs written by modules
    ├── FILM/                        ← your film recipes: <NAME>.BIN + <NAME>.REC (not bundled)
    ├── FILMSIM/                     ← SHELF.DAT (Film Shelf art; optional)
    ├── LUT/                         ← look.lut / clog2.lut / cube.lut / *.cube (your LUTs)
    ├── SOUNDS/                      ← audiose WAV files (optional)
    └── DATA/                        ← FILMCAN.DAT (optional canister labels)
```

- Enable a module by creating an empty `ML/SETTINGS/<module>.en` file (or via the ML Modules menu). On R8, `raw.video.enabled` is **not** persisted: turn `RAW video` on in the `Movie` menu each session.
- Remove `ML/MODULES/LOADING.LCK` if a previous boot was interrupted.
- Never copy `*.RUN` test markers from QEMU/CI to a real card; delete stale `CRASH*.LOG`/`ASSERT*.LOG` before a run.
- **Assets not bundled**: firmware (`gang100.bin`), film recipes (`ML/FILM/*.BIN`, labels, `SHELF.DAT`), LUT `.lut`/`.cube` files, sound WAVs. Build them with the companion tools: `tools/shelf_art/make_shelf_dat.py`, `scripts/r8_film_loader.py`, `scripts/make_test_luts.py`, `scripts/clog2_make.py`; film/LUT tests are in `sd_card/ML/...` of the companion repo.

### 3. On the camera

- **XPan / native aspect**: Open Gate OFF + reboot → Canon stills 16:9 → `Film ▸ Aspect Ratio ▸ Native Aspect (MMU)` → choose ratio → (optional) `LiveView Native`.
- **Film Sim**: put `.BIN`/`.REC` in `ML/FILM/` → `Film ▸ Film Sim` → `SET` to apply; `Backup User Def 1 -> SD` first if you want to restore your own style.
- **Open Gate**: Movie 4K 50p, HEVC 10-bit + C-Log3 → cold boot → `Open Gate ▸ Enable OG 50/60p 10-bit` → REC. For 25p use `Enable Open Gate (24-30p)`, and for 10-bit also `OG 10-bit QP range ▸ 12-20`.
- **Gyro**: `Gyro ▸ Gyro log: start` → REC → stop REC → `Gyro log: stop (save GCSV)`.
- **C-RAW**: Movie 4K 25p → `Raw Video ▸ Data format = C-RAW`, resolution 1920/2560/6016, `Standby: Low res.` per readout → `RAW video ON` → REC.
- **LUT**: put `ML/LUT/look.lut` etc → `Movie ▸ Realtime 3D LUT` → `Apply selected .lut` (C-Log 3 ON for video/LV).
- A reboot always restores ROM/MMU-patched state (Open Gate, LUT, XPan, tone hook). Config files, User Def 1 and film recipes persist on the card/camera.

---

## Evidence

All media and card logs are camera media and **not committed**; hashes and log excerpts are kept in **[docs/EVIDENCE.md](docs/EVIDENCE.md)**.

| Result | Evidence |
|---|---|
| Open Gate 4K50 10-bit HEVC 4:2:2, 3840×2560 @ 50 fps, **102.72 s / 5136 frames / 323 Mbit/s / 4.15 GB** | `MVI_7700/7701` (hashes + `ffprobe` in `docs/EVIDENCE.md`); `MVI_7702` 28.52 s; `OGATE.LOG` excerpt in `docs/evidence/` |
| Open Gate 4K25 10-bit, 3840×2560, 5.56 s, 194 Mbit/s | `MVI_7696` |
| Open Gate 4K50 8-bit H.264, 3840×2560, 6.08–13.68 s, 117–222 Mbit/s | `MVI_7686..7691` |
| Open Gate 25p 8-bit with the gyro log running: 267 frames, 109,551 samples, none lost | `MVI_7799` |
| Open Gate 25p 10-bit with `ogqpmax` 12-20: QP gap 32-38 → 7.7-8.0 | three-clip test in [docs/OGATE_10BIT_QP_RANGE.md](docs/OGATE_10BIT_QP_RANGE.md) |
| Stock 4K50 10-bit 3840×2160 reference | `MVI_7703` |
| Native XPan / multi-aspect stills 6000×2208 / 2512 / 2560 and stock 6000×3368 | `IMG_7315..7318` |
| Film Sim: PF3/User Def 1 LiveView switching `VELVIA → TREX_BW → CCHROME/PORTRA4` | `FSGUI.LOG: ACTIVE: FJ_CLNEG rc=0`; Film Shelf screenshots `tools/shelf_art/screens/` |
| Realtime LUT apply + verify + revert, 187,500 B, CLog2 `clog2.lut` | `LVLUT.LOG` (`apply … rc=0`, `verify full … ok [0]/[mid]/[last]`, `revert … failed=0`) |
| C-RAW 14-bit: 1080p 149 f; 1440p **285 f / 11.4 s**; 6K 11 f; decoded | `M16-0006.MLV`, `CRAW_TEST.LOG`, `crxdec`; samples in `docs/` |
| C-RAW, new writer: 5 clips, 1,875 frames, 14/12/10-bit, 1080p to 3520×1980, all decoded; 47.2 MiB/s; torn frames found | `M23-1128..1136.MLV`, [notes](docs/CRAW_WRITE_NOTES.md#tests-on-the-body) |
| C-RAW with the sensor wait: 6016×2516 10-bit 418 frames, 1440p 12-bit 1,552 frames; all decoded, none torn, no copy error | `M23-1409.MLV`, `M23-1443.MLV`, [notes](docs/CRAW_WRITE_NOTES.md#tests-on-the-body) |
| C-RAW, old writer: effective 11.5 MB/s; card ≥40 MB/s; buffer full 11.4 s; drain ~55 s | `raw.write.speed=1153`, `CRAW_TEST.LOG`, in-camera 323 Mbit/s clip |

---

## Repository layout

```
platform/R8.150/      ML core for R8 firmware 1.5.0 (autoexec.bin + R8_150.sym)
modules/              ML modules (fsgui, ogate, xpan_mmu, lvlut, raw_video/mlv_lite, fspost,
                      fshook, ogprobe, audiose, gyro_probe, ogqpmax, …)
src/                  Magic Lantern core sources
features/             core feature flags
data/                 fonts, cropmarks, VRAM assets (no film recipes / LUTs / WAVs)
docs/                 README media, EVIDENCE.md, one document per feature
tools/                ML host tools (font/patch helpers; shelf art lives in the companion repo)
```

**Documents in this repo**

- [docs/EVIDENCE.md](docs/EVIDENCE.md) — clip hashes, logs, how to reproduce
- [docs/OPEN_GATE.md](docs/OPEN_GATE.md) — Open Gate: use, stripes, autofocus, memory layout
- [docs/OGATE_10BIT_QP_RANGE.md](docs/OGATE_10BIT_QP_RANGE.md) — `ogqpmax`: 10-bit stripes, camera result, test procedure
- [docs/GYRO.md](docs/GYRO.md) — gyro log, alignment, limits
- [docs/NATIVE_XPAN.md](docs/NATIVE_XPAN.md) — native multi-aspect/XPan: presets, LiveView rows, limits
- [docs/FILM_SIMULATION.md](docs/FILM_SIMULATION.md) — Film Shelf, PF3 format/injection, fspost, grain/halation
- [docs/RAW_CRAW_CRX.md](docs/RAW_CRAW_CRX.md) — readouts, RAW aspects, CRX encoder, measured clips, ceilings
- [docs/CRX_RESEARCH.md](docs/CRX_RESEARCH.md) — CRX lossless and lossy: rounding, data rate, stream format, programs that open the clips
- [docs/CRAW_WRITE_NOTES.md](docs/CRAW_WRITE_NOTES.md) — writer bottleneck, phase-1/phase-2 plan, EOS R reference
- [docs/REALTIME_LUT_CLOG2.md](docs/REALTIME_LUT_CLOG2.md) — Lucky cube, `lvlut`, CLog2 1D-tone research

**Companion repository** [`qemu-canon-r8`](https://github.com/DangLamTung/qemu-canon-r8): QEMU `-M canon-r8` machine, regression suite (`PASS=7 FAIL=0`), ROM research notes, card-prep scripts, `tools/lut/post/*.cube`, `crx_pack.py`, shelf-art generator and research-branch write-speed analyses.

---

## Legal & credits

- **No Canon firmware, Canon binaries/fonts/icons, or third-party commercial film LUTs are included.** You need a `gang100.bin` dump of firmware `1.5.0` from a camera you own for the QEMU companion; build/use of the modules is at your own risk. Magic Lantern is licensed under **GNU GPL v2** (see the upstream ML sources); QEMU is GPLv2.
- "Canon", "EOS", "Picture Style" are trademarks of Canon Inc. This project is not affiliated with or endorsed by Canon Inc.
- Built on the Magic Lantern community work (`g3gg0`, `a1ex`, `dmilligan`, and many others), the DIGIC X / R8 base port by **Bilal Fakhouri** (`magiclantern_simplified`, `digic-x-is-happening`), the **EOS R** port by **rizmarino** (`magiclantern-eosr`; CRX/CR3 encoder reference and `crx2mlv.py`), the **XPan-Digital-6D** fsg/film drawing layer and **canon-r5-mod** frame-row reference. C-RAW/CRX, Open Gate, native multi-aspect, realtime LUT and film-shelf work in this tree were done for the R8 `1.5.0` port; details, addresses and evidence are in the docs listed above.
