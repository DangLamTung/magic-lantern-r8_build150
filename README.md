<div align="center">

# Magic Lantern for Canon EOS R8 (Unofficial)

**Firmware `1.5.0` · DIGIC X / Prima · native multi-aspect & XPan · film simulation · 4K Open Gate · 6K / 4K RAW video · gyro log · realtime LUT & CLog2 research**

[![Camera](https://img.shields.io/badge/camera-Canon%20EOS%20R8-1f1f1f?style=flat-square)](#)
[![Firmware](https://img.shields.io/badge/firmware-1.5.0-2f6fdb?style=flat-square)](#)
[![Platform](https://img.shields.io/badge/platform-DIGIC%20X%20%2F%20Prima-ff7a1a?style=flat-square)](#)
[![License](https://img.shields.io/badge/license-GPL--2.0-2ea44f?style=flat-square)](https://www.gnu.org/licenses/old-licenses/gpl-2.0.html)
[![Hardware](https://img.shields.io/badge/verified-on%20real%20EOS%20R8-brightgreen?style=flat-square)](#evidence)
[![Companion](https://img.shields.io/badge/companion-qemu--canon--r8-6f42c1?style=flat-square)](https://github.com/DangLamTung/qemu-canon-r8)

**Native XPan / multi-aspect** · **Film Simulation (Film Shelf + PF3)** · **Open Gate 3:2 & cinema aspects** · **6K / 4K 12-bit RAW video** · **Realtime 3D LUT & CLog2 R&D**

[Features](#feature-matrix) · [Quick start](#quick-start) · [6K RAW](#6k-and-4k-raw-video-on-the-card) · [XPan](#native-xpan--multi-aspect) · [Film Sim](#film-simulation) · [Open Gate](#open-gate-4k--aspect-ratios) · [Gyro](#gyro-log-for-gyroflow) · [Menu](#canon-style-menu) · [RAW & CRX](#raw--c-raw--canon-crx-encoder) · [LUT / CLog2](#realtime-lut--clog2-research) · [Evidence](#evidence) · [Demo videos (YouTube)](https://www.youtube.com/@lamtungang8749/videos) · [Companion QEMU](https://github.com/DangLamTung/qemu-canon-r8)

</div>

> **Unofficial Build Notice:** This repository is an **unofficial personal/community fork and build** for the Canon EOS R8 (`1.5.0`), maintained by **DangLamTung** ([`DangLamTung/magic-lantern-r8_build150`](https://github.com/DangLamTung/magic-lantern-r8_build150)). It is **not an official Magic Lantern release** and is not affiliated with or endorsed by the official Magic Lantern team or Canon Inc.
>
> **Bug reports & crashes:** Please report all issues, bugs, and crash logs **only** at [github.com/DangLamTung/magic-lantern-r8_build150/issues](https://github.com/DangLamTung/magic-lantern-r8_build150/issues) — **do not report problems from this build to the official Magic Lantern forum or trackers.**

---

## Feature matrix

| Feature | Module(s) | Status | Where |
|---|---|---|---|
| Core ML port: boot, menu, tasks, modules, FIO, `XCM[2]` compositor, Global Draw, **XPan 2.71:1 cropmark** | core, `platform/R8.150` | ✅ real R8 | [§ Core](#core--global-draw) |
| **Canon-style menu** — the ML menu laid out like the R8's own: colour tabs, numbered pages, touch. Also Sidebar, Touch and Classic | core (`src/menu_sidebar_r.c`) | 🟡 Canon style in use on a real R8; Canon's own letters and icons need a file made from your ROM | [§ Menu](#canon-style-menu) |
| **Native XPan / Multi-Aspect** — native still JPEG + native LiveView letterbox | `xpan_mmu` | ✅ stills 65:24, 2.39:1, 2.35:1 verified on R8; 2.00/1.85/3:1 presets | [§ XPan](#native-xpan--multi-aspect) |
| **Film Simulation** — Film Shelf, PF3/User Def 1, Colour Creator, WB Shift, grain/halation | `fsgui`, `fspost`, `fshook` | ✅ PF3 → LiveView switching on R8; Film Shelf/creator QEMU-verified; `fspost`/`yuvhook` optional/experimental | [§ Film Sim](#film-simulation) |
| **Open Gate 4K** — 3:2 `3840×2560`, 4K50 10-bit HEVC, cinema aspect presets | `ogate` | ✅ 8-bit 50p, 10-bit 25p, 10-bit 50p (continuous, card-limited) on R8; 1.90/2.00/2.39/2.70 presets. Known issue: autofocus is slower than stock and hunts | [§ Open Gate](#open-gate-4k--aspect-ratios) |
| **Open Gate 10-bit stripe reduction** — narrower encoder QP range | `ogqpmax` | 🟡 range 12-20 at 25p and 50p: no visible stripes in the frames checked, not a full repair; OFF at every boot | [§ Open Gate](#open-gate-4k--aspect-ratios) |
| **Gyro log for Gyroflow** — runs in parallel with REC, also with Open Gate | `gyro_probe` | 🟡 logging works on R8; aligned files at 25p, 4K and Open Gate, written by the camera and checked against the picture | [§ Gyro](#gyro-log-for-gyroflow) |
| **Lossless** — uncompressed 14-bit RAW in an `.MLV`, readout/aspect/resolution control | `mlv_lite` | ✅ | [§ RAW & CRX](#raw--c-raw--canon-crx-encoder) |
| **CRX** — Canon CR3 encoder, lossless, 14/12/10-bit, in an `.MLV` | `mlv_lite`, `craw_crx` | 🟡 1440p 12-bit 62 s and 6016×2516 10-bit 16.7 s, all frames decoded | [§ RAW & CRX](#raw--c-raw--canon-crx-encoder) |
| **CRM** — 12-bit lossy Cinema RAW Light, up to 6016×3400, 4K without a crop | `mlv_lite`, `craw_crx` | 🟡 25p: 4016×2256 full width 142 s, 6016×3400 42.8 s, none lost by the encoder; fixed bitrate (Movie CRM) 5 min at 6016×3400; 50p experimental; opens in our MLV App fork only | [§ RAW & CRX](#raw--c-raw--canon-crx-encoder) |
| **Realtime 3D LUT** — replace Canon's C-Log 3 Lucky cube | `lvlut` | ✅ apply + verify + revert on R8; C-Log 3 video/LV only | [§ LUT/CLog2](#realtime-lut--clog2-research) |
| **CLog 2** — CLog3→CLog2 transform / real 1D tone table | `lvlut`, `ogprobe` | 🧪 research: approximate via cube works; **native 1D tone table not yet** | [§ LUT/CLog2](#realtime-lut--clog2-research) |
| Custom shutter / startup / half-shutter sounds | `audiose` | 🟡 on-card WAV, optional | [§ Other modules](#other-modules) |
| Post-shot film grain + halation + aspect crop | `fspost` | 🧪 optional, safe default (no processing while LV streams) | [§ Film Sim](#film-simulation) |
| CRX / tone / state probes | `ogprobe`, `fshook` | 🧪 developer tools | [§ Other modules](#other-modules) |

Legend: ✅ verified on a real EOS R8 with logs/clips · 🟡 works with caveats · 🧪 experimental / research.

<table>
<tr>
<td width="50%" align="center"><img src="docs/img/crm_6k_tree.jpg" alt="One whole 6K CRM frame"><br><sub><b>12-bit RAW — one whole 6016×3400 <code>.CRM</code> frame, 25p, 1/45, f/2.8, EF40mm f/2.8 STM (<a href="docs/img/crm_6k_tree_6016.jpg">full size</a>, pushed +4 EV and denoised in post, faces blurred)</b></sub></td>
<td width="50%" align="center"><img src="docs/img/site_r8_film_shelf.jpg" alt="EOS R8 showing the Film Shelf"><br><sub><b>Film Shelf on the R8 — Film Simulation / User Def 1 recipes</b></sub></td>
</tr>
<tr>
<td width="50%" align="center"><img src="docs/img/site_r8_xpan.jpg" alt="EOS R8 with LiveView at 65:24"><br><sub><b>65:24 XPan LiveView on the R8 (<code>xpan_mmu</code>)</b></sub></td>
<td width="50%" align="center"><img src="docs/img/film_r8_four_stocks.jpg" alt="One scene, four stocks"><br><sub><b>One scene, four film stocks — camera JPEGs straight from the R8</b></sub></td>
</tr>
</table>

---

## What is this?

A Magic Lantern source tree (`digic-x-is-happening` base) **ported, extended and verified for the Canon EOS R8 on firmware `1.5.0`** (internal `5.7.9 0022(0b)`). It is not only a bring-up port: it adds camera features that the stock R8 does not expose.

- **`xpan_mmu`** — native multi-aspect: stills at 6000×2208 (65:24 XPan), 2.39:1, 2.35:1, 2.00:1, 1.85:1, 3:1 and a native letterboxed LiveView (no overlay, no ISR).
- **`fsgui`** — in-camera Film Shelf: 26 film recipes (PF3 → Canon User Def 1), ColorChecker, vector scope, canister labels, 12-wedge Colour Creator, WB Shift, grain/halation.
- **`ogate`** — Open Gate 4K: 3:2 `3840×2560` and cinema aspect presets, 8-bit up to 50p, 10-bit 25/30p and **10-bit 50p HEVC 4:2:2 C-Log3 (continuous, card-limited)**. `ogqpmax` reduces the stripes in 10-bit clips.
- **`gyro_probe`** — logs the camera's gyro and accelerometer while Canon records, for Gyroflow. Works together with Open Gate; at 25p it writes a file aligned to the video.
- **`mlv_lite` + `craw_crx`** — RAW video in three modes: **Lossless** (14-bit, uncompressed), **CRX** (Canon's CR3 encoder, lossless, 14/12/10-bit) and **CRM** (lossy, Cinema RAW Light), up to 6016×3400.
- **`lvlut`** — realtime 3D LUT: replace Canon's C-Log 3 "Lucky" 25³ cube in RAM (no flash), with `.lut`/`.cube` conversion and a C-Log 3 → C-Log 2 transform; **CLog2 research** (the real 1D tone table) is tracked in [REALTIME_LUT_CLOG2.md](docs/REALTIME_LUT_CLOG2.md).

> **No Canon firmware is distributed in this repository.** Magic Lantern is GPLv2; you need a `gang100.bin` dump of firmware `1.5.0` for the QEMU companion, and you supply your own film recipes / LUTs. See [Legal](#legal--credits).

Companion emulator, QEMU regression suite and ROM research notes: **[DangLamTung/qemu-canon-r8](https://github.com/DangLamTung/qemu-canon-r8)**.

---

## 6K and 4K RAW video on the card

The stock R8 records 4K UHD as H.264 or HEVC, and [its specifications](https://www.canon-europe.com/cameras/eos-r8/specifications/) list no RAW video. With `mlv_lite` it records
**12-bit RAW up to 6016×3400 to the SD card**, compressed by Canon's own CRX encoder.

![6K RAW frame with its recording data](docs/img/crm_6k_lantern.jpg)

*One frame of a 6K `.CRM` clip, brightened by 3 stops and denoised in post. The recording data comes from the file and its log.*

There are four modes:

- **Lossless** (`.MLV`): 14 bits, no compression.
- **CRX** (`.MLV`): Canon's encoder, 14, 12 or 10 bits. Smaller, and decoding gives back every value.
- **CRM** (`.CRM`, Cinema RAW Light): the same encoder in its lossy mode, 12 bits.
- **Movie CRM** (`.CRM`): Canon's movie encoder, lossy, 12 bits, with a fixed bitrate of 172 to 420 Mbit/s.

Data rate at 25p, and the SD card for a take that goes on:

| Size | Field of view | Lossless | CRX, 12-bit | CRM |
|---|---|---|---|---|
| **6K 16:9** 6016×3400 | full width | 895 MB/s<br>7,160 Mbit/s<br>over UHS-II | 325–412 MB/s<br>2,600–3,300 Mbit/s<br>over UHS-II | 67–143 MB/s<br>536–1,140 Mbit/s<br>V90 |
| **6K 2.39:1** 6016×2516 | full width | 662 MB/s<br>5,300 Mbit/s<br>over UHS-II | 240–305 MB/s<br>1,920–2,440 Mbit/s<br>over V90 | 50 MB/s<br>400 Mbit/s<br>V60 |
| **4K full width** 4016×2256 | full width | — | 144–182 MB/s<br>1,150–1,460 Mbit/s<br>over V90 | 24 MB/s<br>192 Mbit/s<br>V30 |
| **4K 3:2** 3840×2560 | 1.57× crop | 430 MB/s<br>3,440 Mbit/s<br>over UHS-II | 156–198 MB/s<br>1,250–1,580 Mbit/s<br>over V90 | 38 MB/s<br>304 Mbit/s<br>V60 |
| **4K UHD** 3840×2160 | 1.57× crop | 363 MB/s<br>2,900 Mbit/s<br>over UHS-II | 132–167 MB/s<br>1,060–1,340 Mbit/s<br>over V90 | 32 MB/s<br>256 Mbit/s<br>V60 |
| **1440p** 2560×1440 | 2.34× crop | 161 MB/s<br>1,290 Mbit/s<br>over V90 | 59–74 MB/s<br>472–592 Mbit/s<br>V90 | 10–26* MB/s<br>80–208* Mbit/s<br>V30 |
| **1080p** 1920×1080 | 3.13× crop | 91 MB/s<br>728 Mbit/s<br>over V90 | 33–42 MB/s<br>264–336 Mbit/s<br>V60 | 11 MB/s<br>88 Mbit/s<br>V30 |

- MB/s is megabytes per second, the unit printed on cards; 1 MB/s = 8 Mbit/s.
- V30, V60 and V90 cards guarantee 30, 60 and 90 MB/s. *Over V90*: no speed class covers it, expect short takes. *Over UHS-II*: more than the [312 MB/s of the bus](https://www.sdcard.org/developers/sd-standard-overview/bus-speed-default-speed-high-speed-uhs-sd-express/).
- CRM: average of real clips, one scene each, except * (calculated). A bright or noisy scene can double it; then take the next class.
- CRX: calculated from 5.1 to 6.4 bits per pixel in real clips. 10-bit CRX needs about half.
- Tested with one UHS-II card, which writes 44 to 52 MB/s in the camera. Faster cards are not tested yet.

Experimental: sound has to be turned on, and only [our MLV App fork](#opening-the-clips) opens the `.CRM` files. All clips and lengths: [docs/RAW_CRAW_CRX.md](docs/RAW_CRAW_CRX.md#3-what-has-been-recorded).

---

## Native XPan & Multi-Aspect

The R8's stock aspect menu has only 3:2 / 4:3 / 16:9 / 1:1. **`xpan_mmu` makes other ratios native** in two independent, opt-in ways — and unlike a cropmark they change the actual pixels:

1. **Still pipeline (18 ROM words, 2 MMU pages)** — the Resizer/Cropper `y0`/`H`, the L/M1/S1/S2 JPEG heights and the H2SO → JPEG handoff. Canon's own JPEG encoder then writes **6000×h** directly (e.g. **6000×2208** for 65:24 XPan).
2. **LiveView window (18 RAM words in Canon's frame-row table at `0x00022AC4`)** — native letterbox, no overlay, no CBR/ISR. Rows for LCD + both EVF windows.

| Preset (`Film ▸ Aspect Ratio ▸ Native Aspect (MMU)`) | Ratio | Still JPEG | Verified on R8 |
|---|---|---|---|
| `OFF (16:9 Stock)` | 16:9 | 6000×3368 | ✅ stock after OFF |
| **`65:24 XPan`** | **2.71:1** | **6000×2208** | ✅ `IMG_7315..7318`, photos of 2026-12-31 |
| `2.39:1 Scope` | 2.39:1 | 6000×2512 | ✅ |
| `2.35:1 Cinema` | 2.35:1 | 6000×2560 | ✅ |
| `2.00:1 Univisium` | 2.00:1 | 6000×3008 | preset |
| `1.85:1 Flat` | 1.85:1 | 6000×3248 | preset |
| `3:1 Pano (6x17)` | 3:1 | 6000×2000 | preset |

<table>
<tr>
<td width="50%" align="center"><img src="docs/img/xpan_sea_headland.jpg" alt="A headland and ships, 65:24 photo"><br><sub>A headland and ships <br><b>Velvia Vivid</b> · <code>IMG_8194</code></sub></td>
<td width="50%" align="center"><img src="docs/img/xpan_sea_boat_glitter.jpg" alt="A fishing boat in the glitter, 65:24 photo"><br><sub>A fishing boat in the glitter <br><b>Velvia 100</b> · <code>IMG_8213</code></sub></td>
</tr>
<tr>
<td width="50%" align="center"><img src="docs/img/xpan_sea_turquoise.jpg" alt="A boat off the rocks, 65:24 photo"><br><sub>A boat off the rocks <br><b>Classic Chrome</b> · <code>IMG_8192</code></sub></td>
<td width="50%" align="center"><img src="docs/img/xpan_sea_coast.jpg" alt="The coast from above, 65:24 photo"><br><sub>The coast from above <br><b>X-Trans III Velvia</b> · <code>IMG_8205</code></sub></td>
</tr>
<tr>
<td width="50%" align="center"><img src="docs/img/xpan_dunes.jpg" alt="Sand dunes by the sea, 65:24 photo"><br><sub>Sand dunes by the sea <br><b>Ektar 100</b> · <code>IMG_8218</code></sub></td>
<td width="50%" align="center"><img src="docs/img/xpan_mountain.jpg" alt="A rocky hill, 65:24 photo"><br><sub>A rocky hill <br><b>X-Trans III Velvia</b> · <code>IMG_8200</code></sub></td>
</tr>
<tr>
<td width="50%" align="center"><img src="docs/img/xpan_coast_road.jpg" alt="The coast road, 65:24 photo"><br><sub>The coast road <br><b>Ektar 100</b> · <code>IMG_8171</code></sub></td>
<td width="50%" align="center"><img src="docs/img/xpan_tree.jpg" alt="A tree against the light, 65:24 photo"><br><sub>A tree against the light <br><b>Classic Chrome</b> · <code>IMG_8193</code></sub></td>
</tr>
</table>

*65:24 JPEGs from the R8, 6000×2208 in the camera, taken on 2026-12-31 and only scaled down to 2000 pixels for this page. The colours are film looks from the [Film Shelf](#film-simulation), applied by the camera; the name under each photo is the one the camera wrote into the file.*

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

![One scene, four stocks](docs/img/film_r8_four_stocks.jpg)

*Straight from the R8: the same scene on Portra 400, Gold 200, Classic Neg and Velvia 100. Camera JPEGs, only made smaller; 1/160, f/2.8, EF40mm, Auto ISO. The camera writes the film's name into each file.*

**One view, six films**, camera JPEGs of 2026-12-31, scaled down and not edited. The film names come from the files. The photos were taken within a minute or two of each other, so the framing moves a little; white balance and exposure can differ too.

![The coast road with six film looks](docs/img/film_r8_coast_road_six.jpg)

![The bay with six film looks](docs/img/film_r8_bay_six.jpg)

![A hill on the left and the coast on the right, with three film looks each](docs/img/film_r8_hill_coast.jpg)

*Two more views, three films each: the hill on the left, the coast on the right.*

![Film Shelf on the R8](docs/img/site_r8_film_shelf.jpg)

*Photo of the camera: Portra 160 VC as the active look. Emulator screenshots of the Colour Creator and the White Balance Shift are in [docs/FILM_SIMULATION.md](docs/FILM_SIMULATION.md).*

### Grain, halation & post-shot (`fspost`)

- **`fspost`** (`Film ▸ Film Post`) — *post-shot* pass on `DCIM/100CANON/IMG_xxxx.JPG`: optional 65:24 / 2.39 / 2.00 / 16:9 / 4:3 / 6:7 / 1:1 crop, film grain, CineStill-style halation, quality; writes `XP_*.JPG`, preserves the original `.JPG` and `.CR3`. Full or half resolution; `fspost.lvrun=0` by default (never decodes multi-MB JPEGs while LiveView streams).
- **`fshook`** (`Debug ▸ fshook`) — read-only post-develop stage probe.
- **`yuvhook`** — in-shutter grain + halation on the YUV plane (experimental, not in this repository; without it `Film ▸ Grain + Halation` does nothing).

**Status:** PF3/User Def 1 upload and LiveView switching (`VELVIA → TREX_BW → CCHROME/PORTRA4`) are verified on a real R8 (`FSGUI.LOG: ACTIVE: FJ_CLNEG rc=0`); the Film Shelf runs on the R8 (photo above); the Colour Creator is verified in QEMU only (`tools/shelf_art/screens/` in the companion tree); `fspost`/`yuvhook` are optional experimental paths. **Picture Styles affect JPEG + LiveView + non-log video — not RAW/CRX** (for RAW use the post-LUTs or grade in post).

Full details: **[docs/FILM_SIMULATION.md](docs/FILM_SIMULATION.md)**.

---

## Open Gate 4K & aspect ratios

![Open Gate 3:2 frame with its recording data](docs/img/og_4k50_3x2.jpg)

*Frame from a 3840×2560 50p clip made with `Enable Open Gate 50/60p` (8-bit H.264, 13.16 s), scaled to 2400 px, colours as recorded. [6 s preview, 960×640](docs/img/og_4k50_preview.mp4).*

`ogate` (`Movie ▸ Open Gate`) opens the sensor window to 3:2 at 2560 lines on the stock R8 mode tables: row 6 → slot 0, timing T2/T6, hivshd, aegrid 4000, post-dev 2560, MNAV, encoder size/level rows, ring 7 / CME 10, HEVC UHD rows. Presets:

| Preset | Mode | Card result (real R8) |
|---|---|---|
| `Enable Open Gate (24-30p)` | 4K 24–30p, 8-bit H.264 (`3840×2560`) | clips up to 13.68 s, 117–222 Mbit/s (`MVI_7686..7691`) |
| `Enable Open Gate (24-30p)` + 10-bit HEVC / C-Log3 | 4K 25p, 10-bit HEVC 4:2:2 (`3840×2560`) | `MVI_7696` 5.56 s, 194 Mbit/s |
| `Enable Open Gate 50/60p` | 4K 50/60p, 8-bit H.264 (`3840×2560`) | 6.08–13.68 s, up to 222 Mbit/s |
| **`Enable OG 50/60p 10-bit`** | **4K 50p, 10-bit HEVC 4:2:2 C-Log3 (`3840×2560`)** | **continuous (card-limited)**, 323 Mbit/s (sample clips `MVI_7700/7701` 4.15 GB each in `docs/EVIDENCE.md`) |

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

Clip data (`ffprobe`, hashes) for stock 4K50 10-bit, Open Gate 10-bit 50p and the 8-bit clip above: [docs/EVIDENCE.md](docs/EVIDENCE.md).

### Key points & limits

- **10-bit 50p needs a cold boot**: Suite A `0x80` (Heap 5 = 166.08 MiB; `sA=0xe0f3fb28`, `h5s=0xa615400`, `h5u=0x7d5b000`), Ring=7, CME=10, M1 105.50 MiB, M2..M4 = 13.00 / 6.75 / 0.10 MiB **in Heap 5**. With M2..M4 in Heap 11 (Suite B) the record setup aborts silently. Use this preset right after a cold boot, before the first clip. Switching between the other presets re-applies the layout by itself, and presets are refused while recording (both tested in the emulator only).
- **Bitrate**: Canon IPB 323 Mbit/s (~40 MB/s, ~12 GB / 5 min); use IPB Light (~161 Mbit/s) or a V60+ card for longer takes.
- **Playback of 3840×any**: the playback-size index and encoder size-class patches let 3840×2560/2024/1608/1424 pass as UHD; `Live View 3:2 full` expands the LCD/EVF window to 3:2.
- **Stripes in 10-bit**: at 2560 rows the HEVC encoder controls quality in 64-row units, and the lower 32 rows of each unit get almost no data. Turn on `Movie ▸ OG 10-bit QP range ▸ 12-20` (`ogqpmax`) before REC; it starts OFF at every boot. At 25p and 50p this removed the visible stripes in the frames checked, but at 25p 2 of 8 measured windows were still uneven. 8-bit has no stripes. Results: [docs/OGATE_10BIT_QP_RANGE.md](docs/OGATE_10BIT_QP_RANGE.md).
- **Slow autofocus and hunting**: Open Gate has to use another AF mode, which averages 1 AF frame per measurement instead of 3 and reads fewer sensor rows. This is the likely cause, not yet proven on the camera, and there is no fix in this repository. Use manual focus or lock focus before REC when it matters.
- **Not compatible with `xpan_mmu`** (sensor window/height conflict). `ogate` patches are RAM/MMU only; `Disable / Revert all` + reboot restores stock.
- **With RAW video**: turn Open Gate on first, then RAW video, and RAW video off before any change of Open Gate. At 24-30p use `Enable Open Gate (24-30p)`, at 50/60p `OG 50p RAW-only TEST` (6192×4120 sensor readout, Canon's own picture stays 16:9). Experimental, see [docs/RAW_CRAW_CRX.md](docs/RAW_CRAW_CRX.md#6016x4000-open-gate).
- Evidence: clip hashes, `ffprobe` fields and verbatim `OGATE.LOG` excerpt in **[docs/EVIDENCE.md](docs/EVIDENCE.md)**; configuration and known issues in **[docs/OPEN_GATE.md](docs/OPEN_GATE.md)**.

---

## Gyro log for Gyroflow

`gyro_probe` (menu `Gyro`) records the camera's own gyro (2 kHz) and accelerometer (about 330 Hz) while Canon records video.

![Open Gate clip before and after stabilisation with the gyro log](docs/img/gyroflow_og25p.webp)

*Left: original, full frame. Right: stabilised with the gyro log (zoomed in to hide the moving edges). Handheld, Open Gate 3840×2560 25p 10-bit, 1/50, EF 40mm. The correction comes from Gyroflow's own core; the gyro file was made on a computer by the module's code from the camera's log. [MP4, 4.5 s](docs/img/gyroflow_og25p.mp4)*

| Recording | File next to the clip | Aligned to the video? |
|---|---|---|
| **Open Gate** `3840×2560` 25p, 8 or 10-bit, Digital IS OFF, fixed shutter | `MVI_xxxx.GCSV` | Yes, checked against the picture at 1/50 |
| 4K `3840×2160` 25p, same conditions | `MVI_xxxx.GCSV` | Yes, checked against the picture (H.264) |
| 24/30/50/60p, anything else | `MVI_xxxx_RAW.GCSV` | **No** |

- **With Open Gate**: from the logs of two real clips (`MVI_7799` 8-bit, `MVI_7839` 10-bit) the module code makes an aligned file. In Gyroflow's own core, `MVI_7839` goes from 5.5 px of shake to 0.5 px (at 960 px width). On 2026-12-27 the camera wrote aligned files itself: 6 H.264 25p clips (2 Open Gate, 4 in 4K) match the movement in the picture within ±0.5 ms. 4 other 4K clips of that evening got no gyro file; the reason is not known.
- **RAW video**: MLV and CRM clips get a gyro file too, aligned for 1:1 CRX/CRM sizes such as 6016×3400. Checked on a computer, not yet on the camera ([details](docs/GYRO.md#raw-video-mlv-and-crm)).
- **Use**: `Gyro log: start`, REC, stop REC, `Gyro log: stop (save GCSV)`. Keep it under about 60 s and record one clip per log.
- Do not load `eislog.mo` together with `gyroprb.mo`.

Full details: **[docs/GYRO.md](docs/GYRO.md)**.

---

## RAW & C-RAW / Canon CRX encoder

`raw_video/mlv_lite` records sensor data at 24, 25 or 30p, and as an experiment at 50/60p. CRX is Canon's own encoder, the one behind `.CR3`.

Sizes, data rates and cards: [6K and 4K RAW video](#6k-and-4k-raw-video-on-the-card). There is one more crop: `3520x1980`.

### Lossless, CRX or CRM

| | Lossless | CRX | CRM |
|---|---|---|---|
| **File** | `.MLV` | `.MLV` | `.CRM` (Cinema RAW Light) |
| **Data format in the menu** | `14-bit` | `14-`, `12-` or `10-bit CRX lossless` | `12-bit CRM (lossy)` |
| **What is lost** | nothing | nothing: decoding gives the same numbers | fine detail is rounded, coarse detail is kept exactly |
| **How** | no compression | prediction and short codes | 3-level wavelet, then rounding |
| **Bits per pixel** | 14 | 5.0-7.1 at 14 bits, 5.1-6.4 at 12, 2.3-2.9 at 10 | 0.85-2.2 |
| **One 4K UHD frame** | 14.5 MB | 5.3-6.7 MB at 12 bits | about 1.3 MB |
| **Good for** | tests | short takes, highest quality | long takes |

- What Canon calls **C-RAW** in photos is lossy like CRM. CRX is lossless, like RAW `.CR3` photos.
- CRX and CRM have no fixed bitrate: noise, fine detail and light make the files bigger.
- 12 and 10 bits drop the 2 or 4 lowest bits in the sensor DMA, before CRX.

### Good to know

- **Movie CRM** (`12-bit Movie CRM (CBR)`, with *CRM bitrate*) uses Canon's movie encoder with a fixed bitrate. CRM has *CRM quality* instead.
- **Sound** is off by default: *RAW setting > Sound in MLV*. A 40 s Movie CRM clip has it without a gap.
- After 4 GB a `.CRM` goes on in a new file. A Movie CRM clip of 5 min went over three files without losing a frame.
- Sizes above 1080p need Canon 4K and *Standby low res* OFF. 50/60p needs 12- or 10-bit CRX, CRM or Movie CRM, not `4016x2256 full width`, and is experimental.
- **The picture looks dark with Canon Log on**: the camera then exposes about 4 stops lower, and RAW has no log curve. Raise the exposure in the
  RAW program.

### Opening the clips

**[Our MLV App fork, branch `claude/crx-r8`](https://github.com/DangLamTung/MLV-App/tree/claude/crx-r8)** opens lossless `.MLV` and lossy `.CRM` clips of the R8
(picture only for `.CRM`) and exports DNG. It has to be built from source. The main MLV App cannot read them, Canon Cinema RAW
Development refuses the `.CRM` files, and Resolve and Premiere were not tried.

Menus, readouts, all measured clips, logs and open points: **[docs/RAW_CRAW_CRX.md](docs/RAW_CRAW_CRX.md)** · how the encoder works and what the lossy mode
throws away: **[docs/CRX_RESEARCH.md](docs/CRX_RESEARCH.md)**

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

## Canon-style menu

The ML menu can look and work like the R8's own menu: `Prefs ▸ Menu style ▸ Canon`. A new install starts in `Sidebar`. The entries and settings are the same in every style.

<table>
<tr>
<td width="50%" align="center"><img src="docs/img/menu_canon_overlay.png" alt="Canon style, Overlay tab"><br><sub><b>Canon</b>: the Overlay tab</sub></td>
<td width="50%" align="center"><img src="docs/img/menu_canon_choices.png" alt="Canon style, list of choices"><br><sub><b>Canon</b>: choosing a value</sub></td>
</tr>
<tr>
<td width="50%" align="center"><img src="docs/img/menu_sidebar.png" alt="Sidebar style"><br><sub><b>Sidebar</b>: tab names on the left, help at the bottom</sub></td>
<td width="50%" align="center"><img src="docs/img/menu_touch.png" alt="Touch style"><br><sub><b>Touch</b>: bigger rows, switches and buttons</sub></td>
</tr>
</table>

*Emulator screenshots with ML's own font and icons.*

- **Tabs:** icons along the top, in the colours of Canon's menu: red for shooting, movie and RAW, magenta for focus and overlay, blue for film and display, gold for settings, orange for modules, green for the rest.
- **Pages:** seven rows per page, with the page numbers under the tabs.
- **Values:** entries with several choices show them all on one screen. Numbers are changed in the row, with − and + buttons.
- **Warnings:** entries that can't be used now are grey, and a line at the bottom says why. `INFO` opens the help text.

| To do | Buttons | Touch (Canon style) |
|---|---|---|
| Change the tab | ◄ ► or top dial | tap the icon |
| Change the row | ▲ ▼ or rear dial | tap the row |
| Change the page | go past the last row | tap the number, or swipe left or right |
| Change the value | `SET` | tap the row |
| Open the submenu (small arrow in the row) | `PLAY` | tap the arrow |
| Go back | `MENU` | tap `Back` or `Done` |

While the ML menu is open, Canon doesn't get the touches, so they can't focus or take a picture. `Prefs ▸ Touch in menu` turns touch off. `Prefs ▸ Menu colours` is for Sidebar and Touch; in the Canon style only `Night red` has an effect.

**Canon's letters and icons** are optional and not in this repository, because they are Canon's. `tools/make_canon_menu_font.py` makes the file from your own ROM dump, see [Prepare the SD card](#2-prepare-the-sd-card). Without it the menu looks as in the pictures.

---

## Core & Global Draw

- **Boot chain on real R8 `1.5.0`**: `EnableBootDisk` → ExFAT VBR → ML; ML core (menu, tasks, modules, FIO, config) runs in LiveView.
- **Dedicated compositor layer `XCM[2]`** — 900×600 ARGB32 via `XCM_V2` / `XimrExe`; ML menu, Global Draw, cropmarks, Film Shelf and overlays are composited there.
- **Global Draw + cropmarks**: `XPan 2.71:1` (`ML/CROPMKS/XPAN271.BMP`) with `INFO` toggling Canon HUD / clean LiveView (`LV_OVERLAYS_MODE == 3`).
- **R8 `1.5.0` bring-up fixes** included: `SensorDriverState.c:2858/2841` boot race (sensor-driver state waits, `msleep(40)` task pacing, disabled risky features during bring-up), ML menu 1 s auto-close on `XCM[2]`, LiveView FPS/freeze (`livev_hiprio_task` priority `0x1d`, 5 Hz cadence).
- **Web GUI** and QEMU tests are in the companion repo (`scripts/r8_gui.py`, `scripts/test_r8_suite.sh`, `PASS=7 FAIL=0`).

---

## Other modules

The modules of the [feature matrix](#feature-matrix) are described in their own sections. The rest:

| Module | Menu | What it does | Status |
|---|---|---|---|
| `fshook` | `Debug` | Read-only post-develop stage-table / RAM probe → `ML/LOGS/FSHOOK.LOG` | 🧪 probe |
| `eislog` | `Debug` | Logs Canon's EIS timers; do not load with `gyroprb` | 🧪 probe |
| `batt_v` | `Overlay` | Battery percentage on the LiveView screen | ✅ |
| `audiose` | `Audio` | Custom on-card WAV for startup / shutter / half-shutter (`ML/SOUNDS/*.WAV`) | 🟡 optional |
| `ogprobe` | `Debug` | CRX/algsmgr probes, state dumps, CLog tone-table scan | 🧪 developer |
| `usbctl` | none | Files, menu settings, restart and temperature from a PC over USB, see [USB_CONTROL.md](docs/USB_CONTROL.md) | 🧪 developer |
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
for m in fsgui looks fspost dev_tools/fshook lvlut ogate ogqpmax xpan_mmu dev_tools/ogprobe audiose gyro_probe batt_v raw_video/mlv_lite; do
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
    ├── FONTS/                       ← data/fonts/* (optional: CANON40.RBF, see below)
    ├── CROPMKS/                     ← data/cropmks/* (e.g. XPAN271.BMP)
    ├── SETTINGS/                    ← module .cfg files and <module>.en enable files
    ├── LOGS/                        ← logs written by modules
    ├── FILM/                        ← your film recipes: <NAME>.BIN + <NAME>.REC (not bundled)
    ├── LOOKS/                       ← .cube LUTs and Lightroom .xmp presets, for the module looks
    ├── FILMSIM/                     ← SHELF.DAT (Film Shelf art; optional)
    ├── LUT/                         ← look.lut / clog2.lut / cube.lut / *.cube (your LUTs)
    ├── SOUNDS/                      ← audiose WAV files (optional)
    └── DATA/                        ← FILMCAN.DAT (optional canister labels)
```

- Enable a module by creating an empty `ML/SETTINGS/<module>.en` file (or via the ML Modules menu). On R8, `raw.video.enabled` is **not** persisted: turn `RAW video` on in the `Movie` menu each session.
- Canon letters and icons for the `Canon` menu style are not bundled, because they are Canon's. Make the file from your own ROM dump with `python3 tools/make_canon_menu_font.py --rom gang100.bin --out CANON40.RBF` (needs Pillow) and copy it to `ML/FONTS/`. Don't share or commit it. Without it the menu uses ML's own font.
- Remove `ML/MODULES/LOADING.LCK` if a previous boot was interrupted.
- Never copy `*.RUN` test markers from QEMU/CI to a real card; delete stale `CRASH*.LOG`/`ASSERT*.LOG` before a run.
- **Assets not bundled**: firmware (`gang100.bin`), film recipes (`ML/FILM/*.BIN`, labels, `SHELF.DAT`), LUT `.lut`/`.cube` files, sound WAVs. Build them with the companion tools: `tools/shelf_art/make_shelf_dat.py`, `scripts/r8_film_loader.py`, `scripts/make_test_luts.py`, `scripts/clog2_make.py`; film/LUT tests are in `sd_card/ML/...` of the companion repo.

### 3. On the camera

- **XPan / native aspect**: Open Gate OFF + reboot → Canon stills 16:9 → `Film ▸ Aspect Ratio ▸ Native Aspect (MMU)` → choose ratio → (optional) `LiveView Native`.
- **Film Sim**: put `.BIN`/`.REC` in `ML/FILM/` → `Film ▸ Film Sim` → `SET` to apply; `Backup User Def 1 -> SD` first if you want to restore your own style.
- **Open Gate**: Movie 4K 50p, HEVC 10-bit + C-Log3 → cold boot → `Open Gate ▸ Enable OG 50/60p 10-bit` → REC. For 25p use `Enable Open Gate (24-30p)`, and for 10-bit also `OG 10-bit QP range ▸ 12-20`.
- **Gyro**: `Gyro ▸ Gyro log: start` → REC → stop REC → `Gyro log: stop (save GCSV)`.
- **6K / 4K `.CRM`**: Canon movie 4K 25p → `Movie ▸ Format ▸ Data format = 12-bit CRM`, `CRX size`, *Standby low res* OFF → `RAW video ON` → REC. For `4016x2256 full width` restart the camera once after selecting it.
- **LUT**: put `ML/LUT/look.lut` etc → `Movie ▸ Realtime 3D LUT` → `Apply selected .lut` (C-Log 3 ON for video/LV).
- A reboot always restores ROM/MMU-patched state (Open Gate, LUT, XPan, tone hook). Config files, User Def 1 and film recipes persist on the card/camera.

---

## Evidence

All media and card logs are camera media and **not committed**; hashes and log excerpts are kept in **[docs/EVIDENCE.md](docs/EVIDENCE.md)**.

| Result | Evidence |
|---|---|
| Open Gate 4K50 10-bit HEVC 4:2:2, 3840×2560 @ 50 fps, 323 Mbit/s (continuous recording; sample clips 102.72 s / 5136 frames / 4.15 GB each) | `MVI_7700/7701` (hashes + `ffprobe` in `docs/EVIDENCE.md`); `MVI_7702` 28.52 s; `OGATE.LOG` excerpt in `docs/evidence/` |
| Open Gate 4K25 10-bit, 3840×2560, 5.56 s, 194 Mbit/s | `MVI_7696` |
| Open Gate 4K50 8-bit H.264, 3840×2560, 6.08–13.68 s, 117–222 Mbit/s | `MVI_7686..7691` |
| Open Gate 25p 8-bit with the gyro log running: 267 frames, 109,551 samples, none lost | `MVI_7799` |
| Open Gate 25p 10-bit with `ogqpmax` 12-20: QP gap 32-38 → 7.7-8.0 | three-clip test in [docs/OGATE_10BIT_QP_RANGE.md](docs/OGATE_10BIT_QP_RANGE.md) |
| Stock 4K50 10-bit 3840×2160 reference | `MVI_7703` |
| Native XPan / multi-aspect stills 6000×2208 / 2512 / 2560 and stock 6000×3368 | `IMG_7315..7318` |
| Film Sim: PF3/User Def 1 LiveView switching `VELVIA → TREX_BW → CCHROME/PORTRA4` | `FSGUI.LOG: ACTIVE: FJ_CLNEG rc=0`; Film Shelf screenshots `tools/shelf_art/screens/` |
| Realtime LUT apply + verify + revert, 187,500 B, CLog2 `clog2.lut` | `LVLUT.LOG` (`apply … rc=0`, `verify full … ok [0]/[mid]/[last]`, `revert … failed=0`) |
| CRX, 7 clips, 14/12/10-bit, 1080p to 6016×2516, all frames decoded | `M23-1128..1136.MLV`, `M23-1409.MLV`, `M23-1443.MLV`, [table](docs/RAW_CRAW_CRX.md#crx) |
| CRM, 4016×2256 full width 3,542 frames, 6016×3400 1,070 frames, and others | `M24-1623.CRM`, `M24-1723.CRM`, [table](docs/RAW_CRAW_CRX.md#crm) |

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
- [docs/RAW_CRAW_CRX.md](docs/RAW_CRAW_CRX.md) — RAW, CRX and `.CRM` recording: menus, sizes, measured clips, logs
- [docs/CRX_RESEARCH.md](docs/CRX_RESEARCH.md) — how the encoder works, lossless and lossy, stream format, ROM addresses
- [docs/REALTIME_LUT_CLOG2.md](docs/REALTIME_LUT_CLOG2.md) — Lucky cube, `lvlut`, CLog2 1D-tone research

**Companion repository** [`qemu-canon-r8`](https://github.com/DangLamTung/qemu-canon-r8): QEMU `-M canon-r8` machine, regression suite (`PASS=7 FAIL=0`), ROM research notes, card-prep scripts, `tools/lut/post/*.cube`, `crx_pack.py`, shelf-art generator and research-branch write-speed analyses.

---

## Legal & credits

- **Unofficial community build.** This repository is an unofficial fork maintained by **DangLamTung** — it is **not an official Magic Lantern release**. Report bugs and crash logs **only** at [github.com/DangLamTung/magic-lantern-r8_build150/issues](https://github.com/DangLamTung/magic-lantern-r8_build150/issues), not on official Magic Lantern channels.
- **No Canon firmware, Canon binaries/fonts/icons, or third-party commercial film LUTs are included.** You need a `gang100.bin` dump of firmware `1.5.0` from a camera you own for the QEMU companion; build/use of the modules is at your own risk. Magic Lantern is licensed under **GNU GPL v2** (see the upstream ML sources); QEMU is GPLv2.
- "Canon", "EOS", "Picture Style" are trademarks of Canon Inc. This project is not affiliated with or endorsed by Canon Inc.
- Built on the Magic Lantern community work (`g3gg0`, `a1ex`, `dmilligan`, and many others), the DIGIC X / R8 base port by **Bilal Fakhouri** (`magiclantern_simplified`, `digic-x-is-happening`), the **EOS R** port by **rizmarino** (`magiclantern-eosr`; CRX/CR3 encoder reference and `crx2mlv.py`), the **XPan-Digital-6D** fsg/film drawing layer and **canon-r5-mod** frame-row reference. C-RAW/CRX, Open Gate, native multi-aspect, realtime LUT and film-shelf work in this tree were done for the R8 `1.5.0` port; details, addresses and evidence are in the docs listed above.
