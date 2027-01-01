# USB control and temperature (EOS R8 1.5.0), developer tool

For development and tests only. The module is not in the default build and not in the R8 zip. While it is loaded, any program on the PC
that is connected can write files below `ML/`, copy short CRM clips, change ML settings and restart the camera. Build it with `make` in `modules/usbctl`.

`usbctl.mo` adds one vendor command (0x9C01) to Canon's USB (PTP) command list. The PC side is in `tools/usbctl`
(close Canon's EOS Utility, and on macOS close Photos / Image Capture if open):

macOS / Linux (uses `libusb-1.0` via `ctypes`, no extra Python packages; install with `brew install libusb` or `apt install libusb-1.0-0`):

```
python3 tools/usbctl/r8usb.py info
python3 tools/usbctl/r8usb.py status
python3 tools/usbctl/r8usb.py ls ML/LOGS
python3 tools/usbctl/r8usb.py get ML/LOGS/RAWHFR.LOG out.log
python3 tools/usbctl/r8usb.py put mlv_lite.mo ML/MODULES/mlv_lite.mo
python3 tools/usbctl/r8usb.py peek 0xEC328 72
python3 tools/usbctl/r8usb.py menu Movie "RAW video" 1
python3 tools/usbctl/r8usb.py restart
python3 tools/usbctl/temp.py 60
python3 tools/usbctl/setmode.py 4k 25
python3 tools/usbctl/ntsc.py ntsc
python3 tools/usbctl/clog.py off
python3 tools/usbctl/isomin.py 100 100
python3 tools/usbctl/isoset.py 100
python3 tools/usbctl/crmcopy.py M30-2338.CRM MVI_5605.CRM
```

On macOS, `r8usb.py` runs `killall PTPCamera ptpcamerad` and retries once if claiming the USB interface returns access denied (`-3`). Set `LIBUSB_PATH` to override the `libusb-1.0` shared library path.

Windows (WPD vendor commands; set `R8USB_BACKEND=libusb` to use `libusb-1.0` instead), run in `tools/usbctl`:

```
uv run --with comtypes python r8usb.py status
uv run --with comtypes python r8usb.py put mlv_lite.mo ML/MODULES/mlv_lite.mo
uv run --with comtypes python r8usb.py menu Movie "RAW video" 1
uv run --with comtypes python r8usb.py restart
uv run --with comtypes python temp.py 60
uv run --with comtypes python setmode.py 4k 25
uv run --with comtypes python ntsc.py ntsc
uv run --with comtypes python clog.py off
uv run --with comtypes python isomin.py 100 100
uv run --with comtypes python isoset.py 100
uv run --with comtypes python crmcopy.py M30-2338.CRM MVI_5605.CRM
```

- Files from the PC can only be written below `ML/`, are checked with a CRC-32, and the previous file is kept as `.BAK`.
- Memory can only be read, and only in the ranges listed in `usbctl.c`.
- `restart` is Canon's own restart, about 8 s, also after a crash as long as USB answers.
- Wait until the module has loaded before sending 0x9C01. Two unknown commands before that crashed Canon's USB task
  (`OperTrns.c:778`). `r8usb.py` checks the command list first.

## Movie mode and video system

`setmode.py` sets Canon's property 0xD20D, as EOS Utility does, and only values that the camera offers. The video system (PAL or NTSC) is property
`0x02040001`, 0 = NTSC and 1 = PAL: Canon's parameter 0x231 (table `0xE1173960`, used at `0xE0A9A304`). ML's `PROP_VIDEO_SYSTEM`, `0x02040003`, reads 2 on a
camera set to PAL, so `video_system_pal` is not reliable on the R8. After `ntsc.py`, restart: only then does the camera offer the other frame rates.

## Canon Log and ISO

`clog.py`, `isomin.py` and `isoset.py` without arguments only show the setting. Changes work without a restart and stay on the camera, so note the
old values first. usbctl refuses to change Canon Log or the ISO range while recording or while the RAW stream is on.

| Setting | Where | Values |
| --- | --- | --- |
| Canon Log | property `0x8004004D`, 4 bytes (Canon's setter `0xE06FDB30`) | 0 off, 3 Canon Log 3 |
| Movie ISO range | property `0x80040033`, 22 bytes, signed 16-bit (setters `0xE0703214` to `0xE07032EE`) | byte 6 FHD max, 8 FHD min, 10 4K max, 12 4K min |
| ISO | PTP property `0xD103` | only values that the camera offers |

The unit of the ISO range is `0x300` for a stop, ISO 100 = `0xF00`. If ISO 100 to 640 is not offered with Canon Log off, the lower limit of the ISO range
is the reason: set it with `isomin.py`. The camera sends its list of ISO values once per connection. `setmode.py` and `isoset.py` leave live view on,
which heats the camera.

Tried on the camera: Canon Log 3 off and on, lower limit 800 to 100 and back, ISO 800 to 100 and back. HDR PQ was not tried.

## Copy a CRM clip

Canon lists only names of its own form, `MVI_1234`, not Magic Lantern's `M31-0123`. `crmcopy.py` copies a clip of at most 300 MB on the card, in
the same folder. It never writes over a file and refuses while live view or RAW is on, and while recording. The original stays.

**Do not open such a copy in Canon's playback.** One try to play a CRM clip with Canon's player on firmware 1.5.0 crashed the camera. The copy is only for tests of
Canon's player.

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
