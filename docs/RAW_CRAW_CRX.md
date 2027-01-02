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
| 11 | 10-bit CRM (lossy) | codec 13 with 10-bit sensor data: less precise in the shadows, but fast enough for 6016x3400 at 60p |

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

9 to 13 recorded at 25p and at 50p on the camera, in short clips. Long clips, 24, 30 and 60p are not tested.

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
`f4k.c` makes it write that picture to our buffers. 12-bit formats only, Canon 4K 24 to 60p without crop.

- It patches six words of Canon's code and tables in RAM (MMU) when the module loads, and only if this size and a CRX or CRM
  format are already selected. **After selecting it, restart the camera once.**
- Canon reads the patched setting when it sets up LiveView, at power-on before the module loads. So the module
  switches *Standby low res* on and off once when RAW video is turned on. If that is not enough, the menu asks for another
  movie size and back to 4K.
- Without a clip the patches change nothing in Canon's frames.
- **During a clip Canon's RAW stream of the whole sensor is paused.** It only serves the preview here, and takes 1.6 GB/s at 50p. With it, or with the
  buffers on DRAM Ch2, the sensor lost its data at REC (`SensorDriverState.c:2858`, `SensorDriverCommon.c:862`). The module clears the flag of
  `imgc_save_raw` (`0x160A0`), and Canon keeps that DMA off from the next frame on (`0xE0366F4E`).
- The frames go to eight buffers on DRAM Ch1, three in each of the areas 0xD9, 0xDA and 0xDD. With Movie CRM it is 0xDB instead of 0xDD.
- When the encoder is done with a frame, the next complete one starts at once. Before, it waited for the next LiveView frame, and at 60p that cost
  161 of 713 frames at 4.2 MB per frame.
- Recorded on one R8 with CRM Best at ISO 25600 (4.1 MB per frame), no frame lost: 25p 300, 50p 599, 60p 608 frames. 12-bit CRX lossless at 60p 722
  frames, Movie CRM at 60p 548. Encoder and copy take about 10.5 ms at 50p and 12.4 ms at 60p. The card is the limit: at 4.1 MB per frame the memory is full
  after about 15 s at 50p and 10 s at 60p. 24 and 30p were not tried.

### `6016x4000 Open Gate`

At 50p see section 2. **At 25p it does not work yet:** LiveView stayed off after the preset (4 of 4), and a recording after
a restart of LiveView crashed (`SensorDriverCommon.c:862`, `SensorDriverState.c:2858`). 24 and 30p were not tried. Order: Canon 4K 24/25/30p, *RAW video* off, *Movie > Open Gate > Enable Open Gate (24-30p)*,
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
its own areas 0xC5..0xC7: both end in an assert. No
gyro log. `ML/LOGS/RAWHFR.LOG` gets a line just before the stream starts.
60p has 16.7 ms per frame. At 6016x3400 the 12-bit encoder needs 17 to 18 ms and loses every fourth to eighth frame or more, in all qualities and with Movie CRM.
With 10-bit data it needs 14 ms, plus 2.3 to 2.9 ms for the copy: `M31-2013` 935 of 936 frames new, `M31-2018` 539 of 540, both in quality Best.
The data is linear, black 128 and white 1023, so a very dark picture gets visible steps. With Canon Log 3 the sensor runs three stops below the ISO
shown, and ISO 800 indoors used only 15 levels; ISO 6400 in the same light had no visible steps.
12 bits work at 60p with fewer pixels. Medium: 6016x2516 843 of 844 frames new (`M31-2056`), 5120x2880 697 of 698 (`M31-2057`). High repeated 5 of 720 and 3 of 703,
Best 14 % and 11 %, because the bigger frames take longer to copy. A higher memory priority for the encoder is no way out: at 3400 rows it only came down
from 18 to 16 ms, and the sensor lost its data (`SensorDriverCommon.c:862`, crash).

At 50p, 6016x3400 with 12 bits in Medium is stable: `M31-2218` 1998 frames and `M31-2219` (ISO 6400) 1273 frames, none repeated. The module pauses Global Draw during
these clips, and always starts to encode the next frame while the last result is copied. Without that, encoding and copying together take longer
than the 20 ms of a frame at 6016x4000, and about 10 % of the frames are repeated.

**Open Gate, 6016x4000 with 12 bits in Medium at 50p.** The encoder is fast enough at every ISO that the camera offers in this mode, 800 to 25600. Measured on one R8, encoder
hardware only, before and after points 6 and 7 below, same scene:

| ISO, shutter | Before: KB per frame, ms average / longest | After | Repeated after |
|---|---|---|---|
| 800, 1/50 | 466, 16.8 / 19.9 (`M01-1600`) | 467, 11.3 / 16.5 (`M01-1559`) | 0 of 980 |
| 6400, 1/50 | 841, 17.6 / 19.3 (`M01-1605`) | 890, 11.5 / 16.2 (`M01-1602`) | 0 of 987 |
| 12800, 1/100 | 1190, 18.0 / 19.9 (`M01-1609`) | 1247, 11.5 / 16.3 (`M01-1607`) | 0 of 990 |
| 25600, 1/125 | 2156, 18.3 / 19.8 (`M01-1613`) | 2411, 11.5 / 16.3 (`M01-1611`) | 0 of 981 |
| 25600, 1/50 | not recorded in this light | 3156, 11.6 / 16.3 (`M01-1615`) | 0 of 920 |

What ends a clip is the card or the heat. In the last test, ISO 800 recorded 23715 frames in 474 s (`M01-1912`), ISO 6400 with 1315 KB per frame 11881 in 238 s (`M01-2005`), and a dark picture at ISO 25600
with 1377 KB 10265 in 205 s (`M01-2013`), none repeated, until the test script stopped at 68 C on the main sensor, with the heat limit raised by 10 C. The test card writes about 91 MiB/s, which is enough for about 1.9 MB per frame. Noisy pictures need more: a bright one at ISO 25600 has
7.2 MB per frame, and the memory is full after 5 s (`M01-1717`, 243 frames, none repeated). High and Best were not tested for long clips, and Best at ISO 25600 is too much for the
encoder (13.5 MB per frame, 43 of 170 frames repeated, `M01-1648`).

These things make 12 bits in Open Gate possible at 50p:

1. **Canon's DMA flags are not safe for two CPU cores.** Each DMA transfer with several channels takes one of 64 flag words (`0xE085126C`, `Engine::OperaFlags.c`,
   table at `0x16AE80`) to wait for its end. Canon switches the interrupts off while it looks for a free word, which only stops the same core. LiveView runs on core 0,
   the copies of this module on core 1. Now and then both take the same word, neither sees its own end, and LiveView waits for a picture that never
   comes: `LvJob.c:387` or `ImgScheStateShootNormal.c:1350`, then `SensorDriverState.c:2858`, and the camera restarts. `dma_flags.c` replaces the search by one with an
   exclusive store while RAW video is on. The clip log counts how often both cores met ("both at once"): 73 times in 287 s at 50p, once in 11 s at 25p.
   Every EDMAC copy outside core 0 has this problem, in other modules too.
2. **The same mistake in this module.** The table of frame slots, the list of RAW buffers and the encoder's callbacks were only protected with `cli()`. Two tasks on two cores
   could take the same slot or lose a buffer, until the clip ended with "no free slot". `core_lock.h` is a lock for both cores.
   The same message had a second cause: when a slot shrank and no next slot could take the rest, those bytes were never given back. They now stay with the
   slot (`unused`) until it is freed, and there are more spare slots for big frames. Frames written together are also freed together, because one merge of a
   thousand slots takes 1 ms.
3. **The encoder needs memory time that LiveView uses.** With about 1 MB per frame it took 19.5 ms on average and up to 32 ms (before point 6). LiveView has a switch per stage
   (`0xAC30`, "devpath_setthrough" in the ROM): a stage whose bit is set only reports that it is done. Without stage 0x10 the encoder takes 17.6 ms, 24 ms at most.
   The camera's own screen still gets new pictures (read from its buffer during a clip) and one-shot autofocus still moves the lens. HDMI was not tried. The module sets
   the bit only during CRX and CRM clips with more than 3400 rows at 50/60p, and the clip log says so.
   In the ROM two stages ask for bit 0x10 (`0xE0172C6E`): the post-development of the second LiveView picture (`LvDevMvSubPostDevPath.c`, from `0xE0182222`) and
   the step after the lens distortion correction (`LvDevMvPostDistPath.c`, from `0xE0184200`). With the bit they pass the picture on as it is. What they
   change in the picture was not compared. The RAW file should not be affected, because its data leaves the sensor path before LiveView is developed.
4. **The next frame starts at once.** A small task with high priority (`crx_start`) gives the next frame to the encoder when Canon reports the last one
   as done. A start inside Canon's own callback does not work: the encoder still counts as busy, and the job waits in Canon's list.
5. **A fifth frame buffer, taken from memory that Canon's encoder holds but does not use.** The encoder runs in step with the sensor, so with four
   buffers a single encode that is about 13 ms late costs a frame, with five about 33 ms. Canon gives the encoder 2 × 42.6 MB (areas 0xDB and 0xDC) for its results and
   divides them into 40 parts of a few fixed sizes. At 6016x4000 four small parts are full after nine frames, while 80 % of the memory is never used. Then
   the encoder waits about 4 ms for a new set-up. `craw_crx.c` divides the first half again by the sizes that were measured, and the second half becomes the fifth
   buffer. Canon also keeps room free for the next frame, 190 % of the raw size with one result buffer; the module asks for 40 % in Medium and Low and for 60 %
   in High and Best, at three places (`0xE0882C00`, `0xE0883680`, `0xE0A2D3F8`, in RAM, for the clip only). The parts are filled as a ring. A single piece that is larger than this room stops the
   encoder until the camera is restarted ("encoder timeout", seen with 25 % at 6.8 MB per frame, `M01-1637`). The heaviest clips so far used 68 % of it in Medium and 82 % in Best. Used only for CRM at
   47 fps and above with more than 3400 rows, not with Movie CRM. The clip log says how often the memory was set up.
6. **The encoder and the sensor use different DRAM channels.** Each needs about 2 GB/s. When the encoder read a frame from Ch1 while the sensor wrote the next one to Ch1, it took 18.2 ms,
   from Ch2 12.3 ms. So the frame buffers alternate between Ch1 and Ch2. On Ch2 Canon's list of priorities (`0xE0DE5D28`) has three LiveView streams (0xA2, 0xE0, 0xC4) before the
   sensor (0x62), and the sensor loses its data (`SensorDriverCommon.c:862`). During a clip the sensor is moved before them. Canon loads the lists again when its mode changes, so
   the module points Canon to its own copy in RAM (one word, `0xE05B7458`). The list in the ROM page must not be changed for each clip: only core 0 writes there and core 1 probably still sees old lines (not measured), and an entry
   that is in the list twice stops the camera (`MemifPriority.c:63`).
7. **The result is copied as one chain.** It has 41 pieces. One transfer for each took 3.4 ms to set up and 9.7 ms of waiting to be woken. Now everything is set up once, and the
   interrupt of one piece starts the next: about 3 ms for 0.5 to 2.8 MB.
8. **At least 16 MB per card write.** With light frames the module wrote almost every frame alone. A small write takes about as long as one of 3 MB, so only 28 to 30 MiB/s
   came out and the memory was full after 103 s (`M01-1312`). With 16 MB it is 82 to 86 MiB/s (`M01-1544`, 177 s, 8854 frames, none repeated), and the card is busy a third of the time.

Sound is collected in cached memory and written every 2 s. Smaller writes in between cost the card about 0.1 s each.

If all frame buffers are in use, the newest frame is saved when the encoder frees a buffer before Canon reads the next address, 5 to 7 ms after the end of a frame.
A higher memory priority for the encoder (13 ms) again made the sensor lose its data, and leaving out LiveView pictures stops LiveView.
The module must not allocate the area 0xDC for itself: Canon's encoder then waits for it forever, and the camera leaves USB.

**24/25/30p with the 1:1 readout** uses the same buffers on DRAM Ch1 for 12- and 10-bit CRX and CRM. With Canon's buffer on Ch2, 6016x3400 CRM ended in
"BUFFER FULL" at REC on one R8, 4 of 4, also when the stream had 12 bits from the start; with Ch1 it recorded at 24, 25 and 30p without a
lost frame (`M31-0159`, `M31-0150`, `M31-0158`), and 10-bit CRX at 25p 363 frames (`M31-0152`). 14 bits still use Canon's
buffer. `4016x2256 full width` has its own, see section 1. The buffer has room for the 4120 rows of the LiveView zoom, which was not tried.

RAW video switches itself off when the frame rate is changed. At 50/60p, Movie CRM and Open Gate RAW use the stream on Ch1 too: Movie CRM takes
the area 0xDB instead of 0xDD, and Open Gate needs one of its 50p presets.

At 24/25/30p, Movie CRM (except at `4016x2256 full width`) and Open Gate RAW keep Canon's buffer on Ch2. On the R8 where the other formats crashed with it,
Open Gate RAW crashes at 25p too (`SensorDriverCommon.c:862`, `SensorDriverState.c:2858`). Movie CRM was not tried there at 25p.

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
- **Refused**: a squeezed readout, frame rates other than 23.976, 24, 25, 29.97, 50 and 59.94, card spanning, pre-record, rec trigger.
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
