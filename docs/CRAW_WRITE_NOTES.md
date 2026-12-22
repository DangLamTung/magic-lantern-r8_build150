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
  -> Canon encoder reads the crop window from that buffer
  -> EDMAC copies the result into the next free slot (CPU memory or DRAM Ch3)
  -> slot shrinks to the compressed size, following slots move up
  -> writer: one FIO call for all consecutive finished frames
```

- If a frame is still being encoded when the next one arrives, the new one is dropped. Its number is
  missing in the MLV, so the gap is visible, and the buffer being read is not overwritten.
- A frame that does not fit in its slot, or that the encoder rejects, becomes an empty 512-byte `NULL` block.
- If the encoder does not answer within 1 s, the clip ends and everything captured before is saved.
- Before the file is created, one frame is encoded and copied. If the size, bit depth or data are not
  as expected, the clip is refused and the reason is shown.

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

- `ML/LOGS/RAWREC.LOG`: why the clip ended, number of writes, average KB per write, write speed.
- `ML/LOGS/CRAW_TEST.LOG`: dropped frames (`bad`, `too big`, `late`), bytes per frame, encode and copy times.

## Test status

The compiled ARM code of `mlv_lite` + `craw_crx` was run in Unicorn with a model of the encoder, EDMAC,
card and LiveView. Clips at 640 to 6016 pixels wide, 14/12/10 bits, were read back and matched the
encoder output byte for byte [S]. Also covered: late, rejected and oversized frames, an encoder that stops
answering, a slow card, a full buffer, pre-recording, no DRAM Ch3. It says nothing about the speed of the real card,
or about how the real encoder handles 12- and 10-bit data [U].
