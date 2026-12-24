# CRX writer: how frames get to the card

Labels: **[M]** measured on an R8 1.5.0 body, **[S]** result of the simulated recording
described at the end, **[U]** not known until it is recorded on the body.

## Why the old writer was slow

2560×1440 14-bit, clip `M16-0006.MLV` [M]: 3.16 MB per frame, 285 frames in 11.4 s, then ~55 s to
save the remaining 241 slots. Writer speed 11.5 MB/s, about 228 ms per frame; the same card takes
42.9 MiB/s in large blocks (`raw.write.speed = 4286`). The encoder needs only 1–3 ms per megapixel [M].

| Cause | Now |
|---|---|
| Encode, wait, write and release in one task, one frame at a time | `compress_task` encodes each frame when it is captured; the writer only writes |
| About 13 small writes per frame, not aligned to 512 bytes | the frame is one record in memory, padded to 512 bytes |
| CRX limited to one frame per write | all consecutive frames in memory go out in one write, up to 32 MB |
| Slots held *uncompressed* frames until they were written | slots shrink to the compressed size, so the same memory holds ~2× more frames |
| `msleep(10)` after each release, log files written while recording | the next encode waits for Canon's callback; logs are written after the clip |

Problems that also affected other formats, fixed as well:

- The "save fewer frames when the buffer is nearly full" limit overflowed 32-bit integers with the
  DRAM Ch3 buffer or a fast card, and then picked arbitrary small writes. It now uses floats.
- After REC stops, the remaining frames were written one slot at a time. They are now grouped too.
- Compression ran at a lower priority than the writer (0x1C against 0x19). It is 0x18 on DIGIC X.
- Blocks from other modules were counted over the whole group even if only part of it was written, so
  the frame count in the MLV header could be wrong.
- Reused slots could keep the "not a video frame" flag of an earlier clip.

## How it works

```
sensor DMA (14/12/10-bit) -> full-size buffer A / B (double buffering)
  -> wait until the sensor has written the last row of the crop window
  -> Canon encoder reads the crop window from that buffer
  -> EDMAC copies the result into the next free slot (CPU memory or DRAM Ch3)
  -> slot shrinks to the compressed size, following slots move up
  -> writer: one FIO call for all consecutive finished frames
```

- If a frame is still being encoded when the next one arrives, the new one is dropped. Its number is
  missing in the MLV, so the gap is visible, and the buffer being read is not overwritten.
- A frame that does not fit in its slot, or that the encoder rejects, becomes an empty 512-byte `NULL` block.
- At vsync the sensor DMA is still writing the lower part of the frame. The last word of the crop
  window is marked before each capture and the encoder starts when the mark is gone, at most 15 ms after
  vsync. If it is still there, the frame becomes a `NULL` block; five in a row end the clip. After a
  dropped or skipped frame the mark proves nothing, so that frame waits for the longest time seen in
  the clip plus 3 ms ("without mark" in the log). See `crx_tail.h`.
- A copy that fails (EDMAC timeout, or first/last word of a chunk wrong) is repeated once before the frame
  is given up. The EDMAC timeout is 30 ms + 1 ms per 256 KB (it was 200 ms, five frames at 25 fps).
- If the encoder does not answer within 1 s, the clip ends and everything captured before is saved.
- Before the file is created, one frame is encoded and copied. If the size, bit depth or data are not
  as expected, the clip is refused and the reason is shown.

## Card file mode (new, not recorded yet)

Clip `M24-1115.CRM` was written at 23.84 MiB/s, the clips the day before at 47.4 and 47.6 [M]. The writes were the
same: 26 MB each, no waiting between them (17 ms in 103 s). So the time was spent below `FIO_WriteFile`.
Two things in Canon's ROM can make that difference; which one it was, or something else, is not known [U].

1. **Bus clock** (`0xE01A27D0`). Canon starts an SDR104 card at 195 MHz and, if the tuning fails, goes down to
   156, 130 or 111 MHz; SDR50 runs at 97.5, then 65 MHz. At 4 bits per clock 65 MHz is 32.5 MB/s at most. The
   choice is made when the card is started, so it can differ from one power-on to the next.
2. **Where the file goes.** Canon creates its own MP4 and CRM files with `CreateSC` (`0xE08528D8`), ML with `Create`
   (`0xE08526B0`). `CreateSC` turns on the speed class mode of the card: clusters come from allocation units that are
   completely free. A plain file can end up in units that hold other files, where the card has to move data first.

*Movie > RAW video > Memory > Card file mode*: **Normal** (default) or **Canon movie** (`CreateSC`; before the header is
written the file is closed with `CloseSC` and opened again, as Canon does). See `r8_card.c`.
If the camera stops during a *Canon movie* clip, it is not known how much of the file can be recovered [U].

Bus mode, clock, speed class and allocation unit are on the LCD during a CRX clip, and in the clip log at the start
and the end.

## Tests on the body

23 December, 25p. All frames of all clips decoded [M]. The first five were made *before* the sensor wait and the
copy retry, the last two with them:

| Clip | Size | Bits | Frames | Bits/pixel | Lost | Torn |
|---|---|---|---|---|---|---|
| M23-1128 | 1920×1080 | 14 | 404 | 7.12 | 0 | 0 |
| M23-1133 | 1920×1080 | 12 | 328 | 5.08 | 0 | 0 |
| M23-1134 | 1920×1080 | 10 | 278 | 2.91 | 0 | **145** |
| M23-1135 | 2560×1440 | 12 | 332 | 5.08 | 0 | **98** |
| M23-1136 | 3520×1980 | 12 | 533 | 5.45 | 6 | 1 |
| **M23-1409** | **6016×2516** | **10** | **418** | 2.27 | 1 | **0** |
| **M23-1443** | **2560×1440** | **12** | **1552** | 6.44 | 0 | **0** |

- Writer: 47–50 MB/s. The 3520, 6016 and second 1440p clips ended with the memory full: they need more than that. The 1440p
  one lasted 62 s at 74 MB/s.
- **Torn frames**: below sensor row 2000–2250 the picture was old. In M23-1409, 405 of 416 marked frames had to
  wait for the sensor, 5.1 ms after vsync on average and 7.4 ms at most (the limit is 15 ms); in M23-1443 369 of 1551, 4.1 ms at most.
  A row counts as torn if it is bit for bit the same as in one of the four frames before.
- **Lost frames**: in the 3520 clip one mem2mem copy did not complete within 200 ms. Why is not known [U]; it did not
  happen again in the last two clips. In M23-1409, frame 3 was dropped because frame 2 was handled 39 ms late.
- **Not recorded with the fixes [U]:** 1080p (10-bit was torn), 3520×1980, anything longer than 62 s.

## What to expect

Needed at 25 fps, using 6.85 bits/pixel measured at 14-bit; 12- and 10-bit are scaled with typical EOS R results (−2 bits each):

| Size | 14-bit | 12-bit | 10-bit |
|---|---|---|---|
| 1920×1080 | 44 MB/s | 31 MB/s | 18 MB/s |
| 2560×1440 | 79 MB/s | 56 MB/s | 33 MB/s |
| 3520×1980 | 149 MB/s | 106 MB/s | 62 MB/s |
| 6016×2516 | 324 MB/s | 230 MB/s | 134 MB/s |
| 6016×3400 | 438 MB/s | 310 MB/s | 182 MB/s |

These are estimates: the size depends on the scene and ISO (the 1080p clip measured 34 MB/s). On a
card that takes ~43 MB/s, 1080p is continuous at 12 and 10 bits and borderline at 14; everything above the
card speed records until the memory is full. The card itself is the limit then: use fewer bits, a smaller size, or a faster (UHS-II) card.

**6K records short bursts only.** 6016×2516 10-bit filled the memory in 16.7 s [M], in a dark scene that compressed well
(2.27 bits/pixel); a bright, detailed one is shorter. Saving the rest took about 19 s more. Encode and copy took 7–12 ms of
the 40 ms per frame. Scaled from the 3520×1980 clip [U]: 6016×2516 about 7 s at 12 bits and 5 s at 14; 6016×3400 about
11 / 5 / 3.5 s at 10 / 12 / 14 bits.

## Logs

Written after REC stops, always appended, so nothing of an earlier clip is lost:

- `ML/LOGS/RAWREC.LOG`: one line per clip, also for clips that did not start: why it ended, frames, writes, write speed.
- `ML/LOGS/<clip>.LOG`, for example `M23-1136.LOG` for `M23-1136.MLV`: the same line, and for CRX:
  - `bad`, `too big`, `late`: lost frames, with number and reason of the first bad one (late frames are gaps in the numbering);
  - `sensor wait`: time from vsync to the last row; `timeouts` must be 0;
  - `copy errors`: failed copies and how many the second attempt repaired, with the EDMAC state at the first one;
  - `ms`: `vsync to done` must stay below the frame time;
  - `write speed`: per 5 s, and separately for normal memory and DRAM Ch3;
  - `file mode`, `card`: see *Card file mode*. `bus` 1 = UHS-I, 2 = UHS-II; `mode` 4 = SDR50, 5 = SDR104.

Speeds are MiB/s (2^20 bytes/s), also where the screen and the menu say MB/s.

## Test status

The compiled ARM code of `mlv_lite` + `craw_crx` was run in Unicorn with a model of the encoder, EDMAC,
card and LiveView. Clips at 640 to 6016 pixels wide, 14/12/10 bits, were read back and matched the
encoder output byte for byte [S]. Also covered: late, rejected and oversized frames, an encoder that stops
answering, a slow card, a full buffer, pre-recording, no DRAM Ch3. That run was made before the sensor wait and
the copy retry were added.

The CRX sizes are tested in `tools/host_tests/test_crx_size.c`: every size in every readout, for alignment at 14/12/10
bits, position inside the active area, and refusal when it does not fit [S].

The sensor wait is tested in `tools/host_tests/test_crx_tail.c` with a simulated DMA and vsync [S]: no torn frame
with one or two buffers, late and skipped frames; without the wait every frame is torn.
