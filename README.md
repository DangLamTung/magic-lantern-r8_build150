# Magic Lantern — Canon EOS R8 (`1.5.0`) Build Tree (`magic-lantern-r8_build150`)

Magic Lantern source tree (`digic-x-is-happening` base) ported and verified for the **Canon EOS R8 (firmware `1.5.0`, internal `5.7.9 0022(0b)`)**, including the **`fsgui`** in-camera Film Shelf / Colour Creator / White Balance Shift module.

Companion emulator & regression suite: [`DangLamTung/qemu-canon-r8`](https://github.com/DangLamTung/qemu-canon-r8).

> **Legal / GPLv2:** Open-source Magic Lantern code only (GNU GPL v2). Contains **no** Canon firmware ROMs, **no** Canon proprietary binaries, and **no** commercial third-party LUTs.

---

## Verified on Real Canon EOS R8 (`1.5.0`) Hardware + QEMU (`PASS=7 FAIL=0`)

- **Core boot & LiveView:** `platform/R8.150/` (`RESTARTSTART = 0x1905d0`, `MAIN_FIRMWARE_ADDR = 0xE0100000`, `FIRMWARE_ID = 0x80000487`).
- **Dedicated RGBA Compositor Layer:** `XCM[2]` (`900×600` ARGB32 via `XCM_V2` / `XimrExe`).
- **Global Draw + XPan `2.71:1` Cropmarks:** Toggled cleanly via Canon's `INFO` button (`LV_OVERLAYS_MODE == 3`).
- **`modules/fsgui/`:**
  - Scans `ML/FILM/*.BIN` and injects Picture Style blobs to `PROP_PC_FLAVOR1_PARAM (0x04010001)` via `prop_request_change_unfiltered()` (**writes ONLY on `SET`**).
  - Live White Balance Shift grid writing `PROP_WBS_BA (0x80000011)` and `PROP_WBS_GM (0x80000010)` (**writes ONLY on `SET`**) with live PropMgr readback.
  - Read-only `Dump User Def 1 -> SD` (`ML/LOGS/FLAVOR1.BIN`).
- **Real-hardware R8 `1.5.0` bring-up fixes included:**
  1. `Prima::SensorDriverState.c:2858 / 2841` boot race fixed (`SENSOR_DRIVER_STATE`, `CONFIG_RAW_LIVEVIEW`, `CONFIG_MMU_REMAP`, `CONFIG_SGI_HANDLERS` disabled during bring-up; waits on `0x16038`/`0x1603C` + `msleep(40)` task pacing).
  2. ML Menu 1-second auto-close fixed (`menu_ensure_canon_dialog()` bypass on `CONFIG_R8` + gentle `XCM[2]` keepalive).
  3. LiveView FPS/freeze fixed (`livev_hiprio_task` priority `0x1d`, `5 Hz` cadence).

---

## Building (ARM GNU Toolchain 13.3)

> Use **ARM GNU Toolchain 13.3** (`arm-none-eabi-gcc`); newer bare Homebrew toolchains without newlib headers will fail.

```bash
# 1. Build core (autoexec.bin + R8_150.sym)
make -C platform/R8.150 CROSS_COMPILE=arm-none-eabi- autoexec.bin

# 2. Build modules (synchronized with R8_150.sym)
make -C modules/fsgui CROSS_COMPILE=arm-none-eabi-
make -C modules/bench CROSS_COMPILE=arm-none-eabi-
make -C modules/crop_rec CROSS_COMPILE=arm-none-eabi-
make -C modules/file_man CROSS_COMPILE=arm-none-eabi-
make -C modules/mlv_lite CROSS_COMPILE=arm-none-eabi-
make -C modules/silent CROSS_COMPILE=arm-none-eabi-
```

## Installing onto an ExFAT SD Card

1. Copy `platform/R8.150/build/autoexec.bin` to the SD root, `R8_150.sym` and `*.mo` (including `fsgui.mo`) to `ML/MODULES/`, fonts to `ML/FONTS/`, and `XPAN271.BMP` to `ML/CROPMKS/`.

---

## New since 2026-12-10 (verified on real EOS R8 `1.5.0`)

### Open Gate 4K 3:2 (`3840×2560`) — including 4K50 10-bit HEVC + C-Log3

`modules/ogate/` opens the sensor window to 3:2 at 2560 lines on the stock R8 mode tables
(row 6 → slot 0, timing T2/T6, hivshd, aegrid 4000, postdev 2560, MNAV, encoder size rows, level 61,
ring 7 / CME 10). Three presets: `Enable Open Gate (24-30p)`, `Enable Open Gate 50/60p` (8-bit) and
`Enable OG 50/60p 10-bit` — the 10-bit preset is separate so the proven 8-bit layout is never touched.

| Mode | Card file | Result |
|---|---|---|
| 4K50 Open Gate 8-bit H.264, `3840×2560` | `MVI_7686..7691` | 6.08 s … 13.68 s, up to 222 Mbit/s |
| 4K25 Open Gate 10-bit HEVC 4:2:2 (C-Log3) | `MVI_7696` | 5.56 s, 194 Mbit/s |
| **4K50 Open Gate 10-bit HEVC 4:2:2 (C-Log3)** | `MVI_7699/7700/7701` | **102.72 s** (5136 frames, 323 Mbit/s, 4.15 GB each); `MVI_7702` 28.52 s |

Stock 4K50 10-bit (`3840×2160`, `MVI_7703`) vs Open Gate 10-bit 50p (`3840×2560`, `MVI_7699`):

![Stock 4K50 10-bit](docs/img/og_stock_4k50_10bit_16x9.jpg) | ![Open Gate 4K50 10-bit](docs/img/og_4k50_10bit_frame.jpg)
:---:|:---:

6 s of the 10-bit 50p Open Gate clip (`MVI_7699`, 323 Mbit/s) — [MP4](docs/og_4k50_10bit_6s.mp4):

![4K50 10-bit Open Gate preview](docs/og_4k50_10bit_6s.gif)

**Key heap finding.** 10-bit 50p aborts at record setup when M2..M4 (13.00 / 6.75 / 0.10 MiB) are
allocated from Heap 11 (Suite B); 8-bit is fine with Heap 11. With Ring=7 and M1 105.50 MiB the set
is `105.50 + 13.00 + 6.75 + 0.10 = 124.85 MiB`, which needs the **166.08 MiB Suite A** (`0x80`
template, `sA=0xe0f3fb28`, `h5s=0xa615400`, `h5u=0x7d5b000`). 10-bit then keeps M2..M4 in Heap 5,
exactly like the working 10-bit 25p layout. Use the 10-bit preset right after a cold boot (Suite A
is redirected only when freshly opened).

Details, logs, hashes and the remaining open issue (a line artifact "vạch" reported in 10-bit 50p
clips, not reproduced in sampled frames yet): [`docs/R8_OGATE_4K50_10BIT_STATUS.md`](docs/R8_OGATE_4K50_10BIT_STATUS.md),
[`docs/EVIDENCE.md`](docs/EVIDENCE.md).

### C-RAW (CRX) movie recording — `mlv_lite`

`mlv_lite` records Canon C-RAW (CRX) 14-bit movies through the direct CRX encoder path (descriptor
`0x58`, direct source latch, MemifWindow conversion, per-id init/free lifecycle) and writes a
standard `.MLV`. 12-bit C-RAW is experimental (digital-gain ÷4 path, `craw.gain12`). C-RAW is
card-bandwidth limited: 1080p 14-bit ≈ 25 fps (measured, 149 frames), 1440p 14-bit ≈ 16 fps,
6K full sensor ≈ 3 fps (11-frame clip).

1080p C-RAW frame decoded — left **154 columns** are the optical-black strip | after `craw.skip_x = 154`
:---:|:---:
![C-RAW 1080p OB strip](docs/img/craw_1080p_ob_strip.jpg) | ![C-RAW 1080p cropped](docs/img/craw_1080p_cropped.jpg)

![C-RAW 1080p preview](docs/craw_1080p_6s.gif) — [MP4](docs/craw_1080p_6s.mp4)

### Other modules

- **`modules/yuvhook/`** — grain + halation film-look kernel on the YUV stream (UYVY / NV12 / NV16, opt-in NEON, budget/predictive-skip/seconds-CBR).
- **`modules/fshook/` + `modules/fspost/`** — post-develop probe (ROM/RAM stage-table dump) and film bake hook.
- **`modules/fsgui/`** — Film Shelf redesign: ColorChecker, GRAIN/HALATION/STRENGTH, vector scope, native film labels (`ML/FILMSIM/SHELF.DAT`), Colour Creator wheel, WB Shift.
- **`modules/audiose/`** — sound menu rework (on-card WAV list, MAMBO.WAV); **`modules/lvlut/`** — CLog2 LUT converter; **`modules/xpan_mmu/`** — XPan MMU fix.
