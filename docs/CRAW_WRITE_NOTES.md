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

## First test on the body

23 December, 25p, build *before* the sensor wait and the copy retry [M]. All frames decoded:

| Size | Bits | Frames | Bits/pixel | Data rate | Lost frames |
|---|---|---|---|---|---|
| 1920×1080 | 14 | 404 | 7.12 | 46.2 MB/s | 0 |
| 1920×1080 | 12 | 328 | 5.08 | 32.9 MB/s | 0 |
| 1920×1080 | 10 | 278 | 2.91 | 18.8 MB/s | 0 |
| 2560×1440 | 12 | 332 | 5.08 | 58.5 MB/s | 0 |
| 3520×1980 | 12 | 533 | 5.45 | 118.8 MB/s | 6 |

- Writer: 47.2 MiB/s (49.5 MB/s), 26 MB per write on average. The 3520 clip ended with the memory full, as
  expected at 2.4 times the card speed.
- **Torn frames** at 1080p 10-bit and 1440p 12-bit: below sensor row 2000–2250 the picture was two frames
  old. This is what the sensor wait is for.
- **Six frames lost** in the 3520 clip: one mem2mem copy did not complete within 200 ms. Why is not known [U].

The fixes for both have not been recorded on the body yet [U].

## What to expect

Needed at 25 fps, using 6.85 bits/pixel measured at 14-bit; 12- and 10-bit are scaled with typical EOS R results (−2 bits each):

| Size | 14-bit | 12-bit | 10-bit |
|---|---|---|---|
| 1920×1080 | 44 MB/s | 31 MB/s | 18 MB/s |
| 2560×1440 | 79 MB/s | 56 MB/s | 33 MB/s |
| 3840×2160 | 178 MB/s | 126 MB/s | 74 MB/s |

These are estimates: the size depends on the scene and ISO (the 1080p clip measured 34 MB/s). On a
card that takes ~43 MB/s, 1080p is continuous at 12 and 10 bits and borderline at 14; everything above the
card speed records until the memory is full. The card itself is the limit then: use fewer bits, a smaller size, or a faster (UHS-II) card.

6016×3400: encoding took 20–59 ms per frame [M] and the copy adds about 10 ms, so expect dropped frames at 24/25 fps.

## Logs

Written after REC stops, always appended, so nothing of an earlier clip is lost:

- `ML/LOGS/<clip>.LOG`, for example `M23-1136.LOG` for `M23-1136.MLV`:
  - why the clip ended, number of writes, average KB per write, write speed;
  - dropped frames (`bad`, `too big`, `late`), number and reason of the first eight lost ones;
  - sensor wait: frames checked, time from vsync to the last row, timeouts, frames without mark;
  - copy errors, how many the second copy repaired, EDMAC registers at the first one;
  - bytes per frame, encode and copy times.
- `ML/LOGS/RAWREC.LOG`: the first line of each of these, plus clips that did not start.

`CRAW_TEST.LOG` is no longer written. Units: MB/s = 10^6 bytes/s, MiB/s = 2^20 bytes/s; `RAWREC` prints both.
The speeds on the screen and in the menu are labelled MB/s but are MiB/s. Before this change the
logged value was in units of 1000 KiB/s (48.35 in the log was 47.2 MiB/s).

## Test status

The compiled ARM code of `mlv_lite` + `craw_crx` was run in Unicorn with a model of the encoder, EDMAC,
card and LiveView. Clips at 640 to 6016 pixels wide, 14/12/10 bits, were read back and matched the
encoder output byte for byte [S]. Also covered: late, rejected and oversized frames, an encoder that stops
answering, a slow card, a full buffer, pre-recording, no DRAM Ch3. That run was made before the sensor wait and
the copy retry were added.

The sensor wait is tested in `tools/host_tests/test_crx_tail.c` with a simulated DMA and vsync [S]: no torn frame
with one or two buffers, late and skipped frames; without the wait every frame is torn.
