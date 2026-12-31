# USB control and temperature (EOS R8 1.5.0), developer tool

For development and tests only. The module is not in the default build and not in the R8 zip. While it is loaded, any program on the PC
that is connected can write files below `ML/`, change ML settings and restart the camera. Build it with `make` in `modules/usbctl`.

`usbctl.mo` adds one vendor command (0x9C01) to Canon's USB (PTP) command list. The PC side is in `tools/usbctl`
(Windows, Canon's EOS Utility closed):

```
uv run --with comtypes python r8usb.py status
uv run --with comtypes python r8usb.py put mlv_lite.mo ML/MODULES/mlv_lite.mo
uv run --with comtypes python r8usb.py menu Movie "RAW video" 1
uv run --with comtypes python r8usb.py restart
uv run --with comtypes python temp.py 60
uv run --with comtypes python setmode.py 4k 25
uv run --with comtypes python ntsc.py ntsc
```

- Files can only be written below `ML/`, are checked with a CRC-32, and the previous file is kept as `.BAK`.
- Memory can only be read, and only in the ranges listed in `usbctl.c`.
- `restart` is Canon's own restart, about 8 s, also after a crash as long as USB answers.
- Wait until the module has loaded before sending 0x9C01. Two unknown commands before that crashed Canon's USB task
  (`OperTrns.c:778`). `r8usb.py` checks the command list first.

## Movie mode and video system

`setmode.py` sets Canon's property 0xD20D, as EOS Utility does, and only values that the camera offers. The video system (PAL or NTSC) is property
`0x02040001`, 0 = NTSC and 1 = PAL: Canon's parameter 0x231 (table `0xE1173960`, used at `0xE0A9A304`). ML's `PROP_VIDEO_SYSTEM`, `0x02040003`, reads 2 on a
camera set to PAL, so `video_system_pal` is not reliable on the R8. After `ntsc.py`, restart: only then does the camera offer the other frame rates.

## Temperature

ML's `efic_temp` stays 0 on the R8. `temp.py` reads the values of Canon's TemperatureSvc:

| Address | Content |
| --- | --- |
| `0xEC328` | six channels, 12 bytes each, signed 16-bit temperature at offset 4 in 1/16 °C, 0x7FFF without a reading (ROM `0xE02F7BA4`) |
| `*(0x61D4) + 0x0C` | status: 3 at 0 degrees left, 1 below the warning limit, 5 when channel 3 reaches its limit (ROM `0xE02FDF72`) |
| `+ 0x10`, `+ 0x12` | limits of channel 3, both 66 °C |
| `+ 0x14` | warning limit, 1.5 degrees left |
| `+ 0x18`, `+ 0x1A` | degrees left before the cut-out, temperature of channel 3 |

Read on the camera after 20 minutes with several 4K 50p RAW clips: 14.4 degrees left, hottest channel 49.1 °C. What the status codes mean
comes from the ROM code; no limit was reached on the camera. Which part of the camera each channel belongs to is not known.
