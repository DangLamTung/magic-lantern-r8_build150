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

1. Enable camera bootflag once (Canon EOS R8 `1.5.0`, USB/PTP).
2. Set `BOOTDISK` + `EOS_DEVELOP` on the SD card's ExFAT Main & Backup VBR.
3. Copy `platform/R8.150/build/autoexec.bin` to the SD root, `R8_150.sym` and `*.mo` (including `fsgui.mo`) to `ML/MODULES/`, fonts to `ML/FONTS/`, and `XPAN271.BMP` to `ML/CROPMKS/`.
