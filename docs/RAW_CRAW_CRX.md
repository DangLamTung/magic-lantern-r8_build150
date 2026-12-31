# RAW, CRX and .CRM recording on the EOS R8

The module **`raw_video/mlv_lite`** records sensor data in four ways, all at 24, 25 or 30p:

| | Compression | File |
|---|---|---|
| **Lossless** | lossless, no compression, 14 bits (12 and 10 through the config file) | `.MLV` |
| **CRX** | lossless, compressed, 14, 12 or 10 bits | `.MLV` |
| **CRM** | lossy, 12 bits, the scene decides the size | `.CRM` (Cinema RAW Light) |
| **Movie CRM** | lossy, 12 bits, fixed bitrate | `.CRM` |

CRX and CRM use Canon's own encoder, the one behind `.CR3`; Movie CRM uses Canon's movie encoder. How it works: [CRX_RESEARCH.md](CRX_RESEARCH.md).

## 1. Recording a clip

1. Canon menu: movie, 4K, 24/25/30p, no crop. *Sound recording* as you like.
2. ML *Movie* menu: *RAW video* ON (again after each power-on).
3. *RAW video > Format*: *Data format*, and *CRX size* for CRX and CRM.
4. If the size line says it does not fit: *Standby low res* OFF.

`4016x2256 full width`, `6016x3400` and `6016x2516` show the full width of the sensor, the other sizes are crops.

### Data format (`raw.output_format`)

| Value | Menu | Notes |
|---|---|---|
| 0 | 14-bit | uncompressed; 1 and 2 (12 and 10 bits) work from the config file |
| 6, 7, 8 | 14-, 12-, 10-bit CRX lossless | the sensor DMA packs 14, 12 or 10 bits, CRX keeps all of them |
| 9 | 12-bit CRM (lossy) | the still picture encoder, codec 13 |
| 10 | 12-bit Movie CRM (CBR) | the movie encoder, codec 16; *CRM bitrate* sets 172 to 420 Mbps, 287 is the default |

3 to 5 are lossless JPEG, which DIGIC X does not have.

### CRX size (`raw.crx_size`)

| Value | Menu | Ratio | Crop |
|---|---|---|---|
| 0 | `1920x1080` | 16:9 | 3.13× |
| 1 | `2560x1440` | 16:9 | 2.34× |
| 2 | `3520x1980` | 16:9 | 1.70× |
| 3 | `6016x3400 16:9` | 1.769:1 | 1.00× |
| 4 | `6016x2516 2.39:1` | 2.391:1 | 1.00× |
| 5 (default) | `4016x2256 full width` | 16:9 | about 1.03× |
| 6 | `3840x2560 3:2 crop` | 3:2 | 1.57×, not the whole 3:2 sensor |
| 7 | `3840x2160 crop` | 16:9 | 1.57× |
| 8 | `6016x4000 Open Gate` | 3:2, the whole sensor | 1.00×, with the `ogate` module |
| 9 | `5120x2880 crop` | 16:9 | 1.18× |
| 10 | `6016x3172 1.90:1` | 1.897:1 | 1.00× |
| 11 | `4512x3384 4:3` | 4:3 | 1.33×, for anamorphic lenses |
| 12 | `3392x3392 1:1` | 1:1 | 1.77× |
| 13 | `4096x2160 crop` | 1.896:1 | 1.47× |

9 (`M31-0125`) and 11 (`M31-0123`) are tested at 50p, 10, 12 and 13 not yet.

**CRM quality** (`raw.crm_quality`), not for Movie CRM, which has a fixed bitrate: `Best` is Canon's default. `High`, `Medium` and `Low` round the fine detail 2, 4 and 8 times as much, for
smaller files. See [CRX_RESEARCH.md](CRX_RESEARCH.md#no-bitrate-control-in-this-mode).
Tested in a dark scene at 50p: `High` needs 39 % of the data of `Best` (`M31-0115`, `M31-0117`), and 6016x3400 at 50p recorded
665 frames without losing one, with the card keeping up (`M31-0121`). Not tested: bright, detailed scenes and long clips.

- Sizes above 1920×1080 need the 1:1 readout (section 2). If a size does not fit, REC is refused with the reason.
- 6016 is the widest crop: the active area is columns 154 to 6180, and a crop starts and ends at multiples of 32.
- 2516 rows and not 2517: the encoder needs an even number.
- For uncompressed RAW, *Resolution* (640 to 6200) and *Aspect ratio* (18 presets, 5:1 to 1:2) set the size instead.

### `4016x2256 full width`

In 4K the camera crops the readout to 6024×3388 and shrinks it in hardware, still as Bayer data, to 4016×2256.
`f4k.c` makes it write that picture to our buffers. 12-bit formats only, Canon 4K 24/25/30p without crop.

- It patches six words of Canon's code and tables in RAM (MMU) when the module loads, and only if this size and a CRX or CRM
  format are already selected. **After selecting it, restart the camera once.**
- Canon reads the patched setting when it sets up LiveView, at power-on before the module loads. So the module
  switches *Standby low res* on and off once when RAW video is turned on. If that is not enough, the menu asks for another
  movie size and back to 4K.
- Without a clip the patches change nothing in Canon's frames.

### `6016x4000 Open Gate`

**Not tried on the camera yet.** Order: Canon 4K 24/25/30p, *RAW video* off, *Movie > Open Gate > Enable Open Gate (24-30p)*,
then *RAW video* on. To leave Open Gate, turn RAW video off first: the readout must not change under the RAW stream.

- Canon's RAW stream takes its size from the same table that `ogate` patches (`0xE1F64724`), so it writes 6192×4120.
  Checked by running that part of the ROM (`0xE03900AC`, `0xE0366DDE`) on a computer; the encoder set-up for 6016×4000 also.
- One 12-bit frame takes 36.5 MiB. If the largest memory block has no room for the `.CRM` header after it, the header goes
  to another block. Without memory for a second frame, REC is refused.
- With *Movie CRM* the data rate is the same as at 6016×3400, so each pixel gets 15 % less.
- The other crop sizes also work from this readout, `4016x2256 full width` does not. Gyro files are not aligned.

## 2. Sensor readouts

The camera has four readouts for RAW, chosen by the Canon movie mode and by *Standby low res*. None of them bins 2×2.

| Readout | Size | Pixels | Selected by |
|---|---|---|---|
| 3×6 | 2064×688 | squeezed 2×, stretch in post (`RAWC` has the factor) | *Standby low res* ON |
| 3×3 | 2064×1168 | square | FHD, *Standby low res* OFF |
| **1:1** | 6192×3496 | square, no binning | 4K or FHD crop, *Standby low res* OFF |
| 1:1, 3:2 | 6192×4120 | square, no binning | LiveView zoom 5× or 10×, or Open Gate 24-30p |

50/60p is experimental. FHD 50p works (`M30-2129`, 1920x1080 CRM, 960 frames, none lost). Full width at 4K 50p needs the
RAW stream on DRAM Ch1: in Canon's own buffer on Ch2 the sensor's buffer overflows and the camera crashes. With four frame buffers on Ch1,
12-bit CRM recorded 6016x3400 (`M30-2325`, 707 frames, 1 repeated); 6016x2516 was recorded with three (`M30-2257` and `M30-2322`, 611 and 636
frames, 1 repeated each). With three buffers 6016x3400 lost 173 of 569 frames, because the encoder and the copy take about 19 of 20 ms.
The larger size needs about 160 MB/s and the card wrote 80 to 90 MiB/s, so clips end when the memory is full. The camera reacts slowly meanwhile. The encoder of CRX and CRM must not get addresses on Ch3, nor lose
its own areas 0xC5..0xC7: both end in an assert. Not
`4016x2256 full width`, no gyro log. `ML/LOGS/RAWHFR.LOG` gets a line just before the stream starts.
60p was tried only with the CRM quality change.

**24/25/30p with the 1:1 readout** uses the same buffers on DRAM Ch1 for 12- and 10-bit CRX and CRM. With Canon's buffer on Ch2, 6016x3400 CRM ended in
"BUFFER FULL" at REC on one R8, 4 of 4, also when the stream had 12 bits from the start; with Ch1 it recorded at 24, 25 and 30p without a
lost frame (`M31-0159`, `M31-0150`, `M31-0158`), and 10-bit CRX at 25p 363 frames (`M31-0152`). 14 bits and `4016x2256 full width` still use Canon's
buffer. The buffer has room for the 4120 rows of the LiveView zoom, which was not tried.

RAW video switches itself off when the frame rate is changed. At 50/60p, Movie CRM and Open Gate RAW use the stream on Ch1 too: Movie CRM takes
the area 0xDB instead of 0xDD, and Open Gate needs one of its 50p presets.

At 24/25/30p, Movie CRM and Open Gate RAW keep Canon's buffer on Ch2. Neither was tried on the R8 where the other formats crashed with Canon's buffer.

## 3. What has been recorded

All on an EOS R8 at 25p. "Lost" means missing in the file. The test card (64 GB, UHS-II) writes 42 to 50 MiB/s.

### CRM

The bitrate is not fixed, the scene decides: noise, fine detail and light make the files bigger.

| Size | Clip | Frames / length | Per frame | Bits/pixel | How it ended |
|---|---|---|---|---|---|
| **6016×3400** | `M24-1723` | **1,070 / 42.8 s** | 2.69 MB | 1.05 | card too slow, buffer full |
| 6016×3400 | `M24-1748` | 702 / 28 s | 3.02 MB | 1.18 | REC |
| 6016×3400 | `M24-1750`, `1751`, `1752` | 216, 132, 341 | 3.05 to 3.54 MB | 1.19 to 1.38 | REC |
| 6016×3400 | `M24-1753` | 95 / 3.8 s | 5.71 MB | 2.23 | REC |
| 6016×3400, city in full daylight | `M26-1449` | 183 / 7.3 s | 8.15 MB | 3.18 | card too slow, buffer full |
| **6016×2516** | `M24-1341` | **2,100 / 84 s** | 2.00 MB | 1.06 | 4 GB, see below |
| **4016×2256** full width | `M24-1623` | **3,542 / 142 s** | 0.95 MB | 0.85 | REC |
| **3840×2560** crop | `M24-1216` | **2,777 / 111 s** | 1.51 MB | 1.23 | 4 GB, see below |
| **3840×2160** crop | `M24-1338` | **2,944 / 118 s** | 1.30 MB | 1.25 | REC |
| 3520×1980 | `M24-1115` | 1,906 / 76 s | 1.31 MB | 1.54 | card, only 24 MiB/s that time |
| 3520×1980, ISO 4500 | `M26-1601` | 380 / 15 s | 3.42 MB | 3.92 | REC |

- The encoder lost no frame in these clips. It needs 4 to 12 ms per frame.
- In a dim room 4K sizes fit on this card with room to spare, and 6016×3400 runs 43 s until the memory is full. Daylight
  with fine detail, or high ISO, makes the frames about three times as large: 6016×3400 at 25p then needs 204 MB/s and
  stopped after 7 s. With as many bits per pixel, 4016×2256 would need about 90 MB/s, also more than this card writes.
- At 4 GB the clip goes on in a new file; the two clips above were made before that.
- Every frame decoded, none damaged: `M24-1048` (1920×1080, 134 frames), `M24-1115` (3520×1980, 1,906) and `M24-1118` and
  `M24-1119` (6016×2516, 143 and 6).
- Samples only so far for the other clips; for 6016×3400 that is 6 to 11 frames from the start to the end of each clip.

![6016x3400 CRM frame](img/crm_6k_lantern.jpg)

One frame of `M24-1750.CRM` (6016×3400, 3.1 MB), brightened by 3 stops, denoised on a computer and scaled to 2400 pixels.

### Movie CRM

| Size | Bitrate | Clip | Frames / length | Per frame | Bits/pixel | Lost |
|---|---|---|---|---|---|---|
| **6016×3400** | 287 Mbps | `M30-2247`, `2249`, `2251` (one clip, three files) | **7,551 / 5 min** | 1.38 to 1.51 MB | 0.57 | 0 |

- 26 frames of this clip were decoded, none damaged. The encoder needs 7 ms per frame, 11 at most.
- It needs 36.3 MB/s; the test card was busy 280 of 287 s with it. The other bitrates and sizes and 24/30p have not been tried.
- In the darkest parts of a night scene fine grain is smoothed away, and next to clipped lamps there are pixels below
  black. The two encoders have not been compared on one scene yet.

### CRX

| Size | Bits | Clip | Frames | Bits/pixel | Lost | Torn |
|---|---|---|---|---|---|---|
| 1920×1080 | 14 | `M23-1128` | 404 | 7.12 | 0 | 0 |
| 1920×1080 | 12 | `M23-1133` | 328 | 5.08 | 0 | 0 |
| 1920×1080 | 10 | `M23-1134` | 278 | 2.91 | 0 | 145, before the fix |
| 2560×1440 | 12 | `M23-1135` | 332 | 5.08 | 0 | 98, before the fix |
| **2560×1440** | **12** | **`M23-1443`** | **1,552 / 62 s** | 6.44 | 0 | 0 |
| 3520×1980 | 12 | `M23-1136` | 533 | 5.45 | 6 | 1, before the fix |
| **6016×2516** | **10** | **`M23-1409`** | **418 / 16.7 s** | 2.27 | 1 | 0 |

All frames were decoded. A torn frame has old picture data at the bottom, because the encoder started before the sensor was
done. Now only complete frames are used (section 6).

Above the speed of the card a clip runs until the memory is full: seconds at 6K, about a minute at 1440p with 12 bits.

## 4. The picture is dark

`.CRM` and `.MLV` hold linear sensor data, without a curve. With **Canon Log on, the camera exposes about 4 stops darker**
to protect the highlights and brings the picture up with the log curve; that curve is only in Canon's MP4. The RAW picture has
the same highlights, but no curve. Raise the exposure by 3 to 4 stops in the RAW program. Compared on one scene (`M24-1753` against
Canon's MP4 of the same minute). Whether RAW gets brighter with Canon Log off has not been tried.

## 5. `.CRM` files

- **The header is written when the clip ends.** After a crash or a pulled battery, `tools/crm_repair.c` writes it on a
  computer, for the first file of a CRM clip. It does not know Movie CRM yet.
- **Lost frames** are replaced by the previous one, so picture and sound keep the same length. The message after REC and the
  clip log give the number.
- **Slow shutter**: at 1/13 s the sensor delivers 12.5 frames per second. Each frame is then shown for as long as it lasted.
- **Files after the first one**: sound is written as it comes, but frames wait in memory. The sound that is ahead at
  the end of a file is copied into the next one.
- **Refused**: a squeezed readout, frame rates other than 23.976, 24, 25 and 29.97, card spanning, pre-record, rec trigger.
- **Metadata**: size, rate, date, shutter, aperture, focal length and lens are the clip's. Camera model and colour matrices
  are those of the R6 template. ISO, shutter, aperture and white balance are stored for every frame; the file header has the exposure
  of its first frame. The white balance gains are those of live view, also with auto white balance. The temperature is the one set in
  Canon's menu in Kelvin mode, otherwise worked out from the gains.
- **Sound** (*Sound in MLV*): see [R8_MLV_AUDIO.md](R8_MLV_AUDIO.md).
- The camera cannot play the files.

Layout: 16 MiB for the header, then frames on 512-byte sectors. A frame is its number (4 bytes, big-endian), 4 zero bytes, 34,836
bytes of Canon metadata, and the CRX data at +34,848. The main header of the encoder is stored once, in the file header.

### Opening the clips

| Program | CRX `.MLV` | `.CRM` |
|---|---|---|
| **[Our MLV App fork](https://github.com/DangLamTung/MLV-App/tree/claude/crx-r8)**, branch `claude/crx-r8`, build from source | yes | yes, picture only |
| MLV App (main project) | no | no |
| LibRaw | with a small tool around it | with a fix, see [CRX_RESEARCH.md](CRX_RESEARCH.md#4-the-stream-of-the-lossy-frames) |
| Canon Cinema RAW Development 2.15.10 | — | refuses the files, cause not known |
| DaVinci Resolve, Premiere | — | not tried |

## 6. How the recorder works

```
sensor DMA -> two full-size buffers -> Canon's encoder reads the crop window
  -> EDMAC copies the result into a frame slot -> slots shrink to the compressed size
  -> writer: all finished frames in one write, up to 32 MB
```

- **A task for the encoder and one for the card.** Frames are compressed as they are captured, so the memory holds compressed frames
  only and the card is the limit. The first version did both in turn and wrote 11.5 MB/s; now it is 47 to 50 MB/s.
- **Which frame is complete**: ML's vsync on the R8 is a timer that does not follow the sensor, and Canon programs the RAW DMA again
  for every frame. The recorder therefore uses the interrupt at the end of each RAW frame (`0xE0366D24` calls the function at
  `0x16078 + 0x70`), changes the address there, and takes complete frames only (`crx_sync.h`). If that does not work at the start of a
  clip, the clip is refused with the reason. It worked in every clip since the change.
- **Start check**: one LiveView frame is encoded and copied before the file is created. If size, depth or data are wrong, the clip is
  refused with the reason.
- **If something fails**: a copy that fails is repeated once. A frame that cannot be saved is counted. If no frame comes for
  2.5 s, or the encoder does not answer within 1 s, the clip ends and what is in memory is saved.
- **Power**: the module asks Canon to keep the camera on during a clip. In two clips before that (103 and 111 s) autofocus
  stopped after some time, and after one of them the camera did not respond. The clips since then were fine up to 142 s.
- **Written to Canon's memory**: the init flag and header size of the encoder, the fill level of its workspace, and the
  address and callback of the RAW DMA. No flash is written.

### Logs

- `ML/LOGS/RAWREC.LOG`: one line per clip, also for clips that did not start: why it ended, frames, write speed.
- `ML/LOGS/<clip>.LOG`: the same line; write speed per 5 s; lost and bad frames; copy errors; times for encoder and copy.
- *RAW debug > CRX status on LCD* (off by default) shows during the clip what both tasks are doing. If the camera
  freezes, a photo of it says where.

Speeds are in MiB/s (2^20 bytes), also where the menu says MB/s.

## 7. Open

- On the camera: sound at the change to the next file, slow shutter and ISO per frame (all tested on a computer only); `4016x2256 full width` against a Canon 4K clip (field of view, brightness), and Canon's
  own 4K MP4 while the patches are in place.
- Three early CRM clips stopped at or soon after the start (`M24-1118`, `M24-1119`, `M24-1215`). Cause not known, not seen since.
- 1920×1080 CRM without lost frames, 1920×1080 10-bit CRX since the fix, the binned readouts, 24p and 30p.
- Which programs besides our MLV App fork open the `.CRM` files.

## 8. Sources

- `modules/raw_video/mlv_lite/`: `mlv_lite.c` (menu, slots, writer), `craw_crx.c` and `movie_crm.c` (encoder), `crx_size.h` (sizes), `crx_sync.h`
  (complete frames), `f4k.c` and `f4k_sync.h` (full-width 4K), `crm_rec.c` and `crm/` (`.CRM`), `crx_status.h` (status, watchdog, speed log).
- `crm/` is from `modules/crmraw` of [simoneluconi/magiclantern-eosr](https://github.com/simoneluconi/magiclantern-eosr) (d0727d5), a port of
  Lucian Paraian's EOS R6 CRM recorder (GPL). `crm_writer.h` is changed, and the tables are files now.
- The encoder calls follow the EOS R port by riz ([magiclantern-eosr](https://github.com/rizmarino/magiclantern-eosr), `src/crxtest_r.c`). The
  R8 addresses and the descriptor were read from the R8 ROM.
- Tests on a computer: `tools/host_tests/test_crx_size.c`, `test_f4k_sync.c`, `test_crm_cmp1.c`, `test_crm_sound.c`, `test_crm_wb.c`.
