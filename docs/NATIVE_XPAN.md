# Native XPan / Multi-Aspect (`xpan_mmu`)

R8's own aspect menu only offers 3:2, 4:3, 16:9 and 1:1, and video modes are 16:9. This module
makes **other aspect ratios native**: the still JPEG is produced by Canon's own resizer /
JPEG encoder at the chosen height (no post crop), and the LiveView window is letterboxed by
Canon's frame-row table (no XCM overlay, no ISR/CBR).

It is **not** the old `XPan 2.71:1` Global Draw cropmark (that is only a translucent guide on
top of the LiveView; see §5). Both can be used, but they are different mechanisms.

## 1. What is patched

| Layer | What is changed | Where |
|---|---|---|
| **Still pipeline** (18 ROM words, 2 MMU pages) | Resizer/Cropper `y0` + `H` (3 mirrors) and `StlJpegEncMain1` heights for L / M1 / S1 / S2 (`6000×h` JPEG straight from Canon's encoder); `Engine::H2SO Develop → JPEG` handoff (8 records `H`) | page `0xE1F80000` and `0xE22D0000` |
| **LiveView window** (18 RAM words in Canon's `.data` frame-row table at `0x00022AC4`, reached via `0xE0946C50` = `base + index*48`) | window height + the two y values of the row; stock rows keep AREA full and shrink WINDOW | rows for LCD (normal 1, reduced 6), EVF1 (11, 16), EVF2 (21, 26); alternate set 4/14/24 |

Every write checks the stock value first and refuses on mismatch (so another firmware simply
does nothing). There is **no CBR and no interrupt hook** — an earlier CBR_VSYNC overlay crashed
in `AutoExposure::AEWBState.c:765` and was removed.

## 2. Aspect presets

`Film ▸ Aspect Ratio ▸ Native Aspect (MMU)` (`xpan.lv` is the separate LiveView switch):
the JPEG width stays **6000**, the height follows the preset. Taller-than-16:9 ratios need
Canon's cropping slot (section 4).

| Preset | Ratio | Still JPEG | Hardware-verified |
|---|---|---|---|
| `OFF (16:9 Stock)` | 16:9 | 6000×3368 | ✅ (stock after OFF) |
| **`65:24 XPan`** | **2.71:1** | **6000×2208** | ✅ `IMG_7315..7318`, photos of 2026-12-31 |
| `2.39:1 Scope` | 2.39:1 | 6000×2512 | ✅ |
| `2.35:1 Cinema` | 2.35:1 | 6000×2560 | ✅ |
| `2.00:1 Univisium` | 2.00:1 | 6000×3008 | preset (same mechanism) |
| `1.85:1 Flat` | 1.85:1 | 6000×3248 | preset (same mechanism) |
| `3:1 Pano (6x17)` | 3:1 | 6000×2000 | preset (same mechanism) |

`y0 = 316 + (3368 − h)/2`; `h` is a multiple of 16 (JPEG MCU); `M1/S1/S2 = round16(stock * h /
3368)`. The hardware check `IMG_7315..7318` produced 6000×2208 / 2512 / 2560 and stock
6000×3368 after OFF, directly from Canon's encoder.

### Photos

<table>
<tr>
<td width="50%" align="center"><img src="img/xpan_sea_headland.jpg" alt="A headland and ships, 65:24 photo"><br><sub>A headland and ships <br><b>Velvia Vivid</b> · <code>IMG_8194</code></sub></td>
<td width="50%" align="center"><img src="img/xpan_sea_boat_glitter.jpg" alt="A fishing boat in the glitter, 65:24 photo"><br><sub>A fishing boat in the glitter <br><b>Velvia 100</b> · <code>IMG_8213</code></sub></td>
</tr>
<tr>
<td width="50%" align="center"><img src="img/xpan_sea_turquoise.jpg" alt="A boat off the rocks, 65:24 photo"><br><sub>A boat off the rocks <br><b>Classic Chrome</b> · <code>IMG_8192</code></sub></td>
<td width="50%" align="center"><img src="img/xpan_sea_coast.jpg" alt="The coast from above, 65:24 photo"><br><sub>The coast from above <br><b>X-Trans III Velvia</b> · <code>IMG_8205</code></sub></td>
</tr>
<tr>
<td width="50%" align="center"><img src="img/xpan_dunes.jpg" alt="Sand dunes by the sea, 65:24 photo"><br><sub>Sand dunes by the sea <br><b>Ektar 100</b> · <code>IMG_8218</code></sub></td>
<td width="50%" align="center"><img src="img/xpan_mountain.jpg" alt="A rocky hill, 65:24 photo"><br><sub>A rocky hill <br><b>X-Trans III Velvia</b> · <code>IMG_8200</code></sub></td>
</tr>
<tr>
<td width="50%" align="center"><img src="img/xpan_coast_road.jpg" alt="The coast road, 65:24 photo"><br><sub>The coast road <br><b>Ektar 100</b> · <code>IMG_8171</code></sub></td>
<td width="50%" align="center"><img src="img/xpan_tree.jpg" alt="A tree against the light, 65:24 photo"><br><sub>A tree against the light <br><b>Classic Chrome</b> · <code>IMG_8193</code></sub></td>
</tr>
</table>

*65:24 JPEGs from the R8, 6000×2208 in the camera, taken on 2026-12-31 on a trip to **Ninh Thuận, Vietnam**, and only scaled down to 2000 pixels for this page. The colours are film looks from the [Film Shelf](FILM_SIMULATION.md), applied by the camera; the name under each photo is the one the camera wrote into the file.*

Two more from the same trip in the stock 16:9 (6000×3368), for comparison:

<table>
<tr>
<td width="50%" align="center"><img src="img/photo_sunrise.jpg" alt="Sunrise, 16:9 photo"><br><sub>Sunrise <br><b>CineStill 50D</b> · <code>IMG_8125</code></sub></td>
<td width="50%" align="center"><img src="img/photo_bougainvillea.jpg" alt="Bougainvillea, 16:9 photo held upright"><br><sub>Bougainvillea <br><b>X-Trans III Velvia</b> · <code>IMG_8133</code></sub></td>
</tr>
</table>

## 3. Native LiveView (`xpan.lv`)

![65:24 LiveView on the R8](img/site_r8_xpan.jpg)

*Photo of the camera with LiveView at 65:24.*

`Film ▸ Aspect Ratio ▸ LiveView Native`:

- `0 = OFF` — stock LiveView.
- `1 = Main rows` — patches rows 1/6 (LCD), 11/16 (EVF1), 21/26 (EVF2).
- `2 = Alt rows` — patches rows 4/14/24 (kept as an alternative because it is not yet known
  which set stills LiveView uses).

The window is letterboxed natively (solid bars are Canon's own window, not an overlay).
If a row does not match the stock value the module refuses and reports `lv: set N not stock,
auto set M ok`.

## 4. Canon cropping slot (taller ratios)

Ratios that are **narrower** than 16:9 (4:3, 1:1) cannot be produced by shrinking the stock
16:9 row; the module records the choice and asks you to set Canon's
`Shooting ▸ Cropping/aspect ratio` menu to that slot:

`Film ▸ Aspect Ratio ▸ Canon cropping slot` → `3:2 Full Frame`, `XPan 2.71:1` (needs the ROM
ratio patch; recorded only), `16:9 Cinema`, `4:3 Medium`, `1:1 Square`.

## 5. Other "XPan" tools — pick the right one

| Tool | What it does | Where |
|---|---|---|
| **Global Draw cropmark `XPan 2.71:1`** | translucent 2.71:1 guide over LiveView; does not change the recorded image | `ML/CROPMKS/XPAN271.BMP`; `INFO` toggles Canon HUD / clean LV |
| **`xpan_mmu` · Native Aspect (MMU)** | **native still JPEG at 6000×2208 (65:24) + cinema ratios; native LiveView window** | this module, `Film` menu |
| **`ogate` · XPan Video 2.70:1** | native **movie** 3840×1424 (plus 3:2, 1.90, 2.00, 2.39 presets) | `Movie ▸ Open Gate ▸ Options ▸ Widescreen presets` |
| **`fspost` · Post Aspect (JPG)** | post-shot crop of the finished JPEG into `XP_*.JPG` (65:24, 2.39, 2.00, 16:9, 4:3, 6:7, 1:1), optional grain/halation | `Film ▸ Film Post` |

## 6. Compatibility & limits

- **Open Gate must be OFF** (and the camera rebooted after reverting it): `ogate` changes the
  sensor window (3368 → 4000) and image height (3496 → 4120); xpan checks both are stock
  (`0xE10349D0 = 0x0D2816C8`, `0xE1F64788 = 3496`) and refuses otherwise. Applying a crop on
  top of Open Gate previously produced a wrong, off-centre band.
- Only ratios **wider than 16:9** fit the stock window; taller ones need Canon's
  own 4:3/1:1 slots.
- Only the hardware-verified presets above are proven on the body; the other presets follow
  the same code path but are untested.
- The module modifies the still pipeline and RAM frame-row table; a **reboot restores stock**
  (no flash writes). `OFF`/module unload restores the saved values.
- There is no CBR, no ISR hook, no overlay; it does not conflict with `fspost` (post-shot) but
  should not be combined with `ogate` (sensor-window conflict).

## 7. Usage

1. Turn **Open Gate OFF / revert to stock** and reboot (if it was ever applied).
2. Set Canon stills to **16:9** (the stock row the module expects); choose the file quality /
   JPEG size you want.
3. `Film ▸ Aspect Ratio ▸ Native Aspect (MMU)` → pick `65:24 XPan` or a cinema ratio; optionally
   `LiveView Native` → `Main rows` (or `Alt rows`).
4. Shoot. JPEGs come out at `6000×h` (e.g. **6000×2208** for 65:24); the LiveView is
   letterboxed natively.
5. `OFF (16:9 Stock)` / `LiveView Native OFF` restores stock.

## 8. Verification

- Still JPEG on real R8: `IMG_7315..7318` → 6000×2512 / 2560 / 2208; stock 6000×3368 after OFF.
- The research notes (`R8_NATIVE_XPAN_RESEARCH.md`, `R8_XPAN_MAP.md`, `R8_NATIVE_XPAN_AND_PF3_PLAN.md`
  in `qemu-canon-r8/analysis`) record the ROM addresses and the "wider than 16:9" constraint.
- QEMU proof of the native 2.71:1 LiveView bars (no ML, `R8_XPAN_NATIVE=1`): the bars are drawn
  below Canon's `XCM[0]` HUD; see `NATIVE_ASPECT_AND_PF3_SIM_REPORT.md` in the companion tree.
