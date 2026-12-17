# C-RAW writer notes — why 1440p is slow, and the path to card speed

This is the short version of the CRX writer investigation; the long measurements and the
EOS R reference are in the companion research tree (`CRAW_WRITE_SPEED_ANALYSIS.md`,
`CRAW_EOSR_WRITER_REFERENCE.md`).

## Measured

| Item | Value |
|---|---|
| 2560×1440 14-bit frame | 3.16 MB (6.85 bpp) → 79 MB/s at 25 fps |
| Clip `M16-0006.MLV` | 285 frames / 11.4 s captured, 241-slot DRAM3 buffer fills → stops; drained ~55 s after stop |
| Writer during capture | `raw.write.speed = 1153` = **11.5 MB/s effective** (earlier run: 760 = 7.6 MB/s) |
| Writer during drain | 241 frames / 55 s ≈ **4.4 fps ≈ 228 ms/frame** |
| Card | **≥ ~40 MB/s**: in-camera 4K50 Open Gate 10-bit HEVC 323 Mbit/s (~40 MB/s) for 102.72 s; 16 MB-buffer bench 42.9 MiB/s (`raw.write.speed=4286`) |
| Encoder | avg ~15 ms/frame (1–2.9 ms/Mpx); Canon still captures 25 fps |

`raw.write.speed` = `written_total*100/1024/writing_time` (`show_recording_status()`,
`mlv_lite.c`), and `writing_time` is the whole `write_frames()` call. For CRX that includes
**encode + release + FIO** because `crx_write_vidf()` runs them serially in the writer task.

## Where the ~150 ms/frame overhead comes from

At 40 MB/s the 3.16 MB payload is only ~79 ms; 228 ms/frame means ~150 ms/frame is spent in the
ML CRX write path:

1. **Serial encode → write → release** in one task (`craw_crx_encode()` waits for the result,
   then FIO writes, then `craw_crx_release()`).
2. **~13 small FIO writes per frame**: VIDF 64 B + CRXV 192 B + CMP1 header + pads + ~5 ring
   chunks (64-byte padded, not 512-byte aligned; `CRX_AL64`). `mlv_lite.c` itself notes that
   frame sizes should be multiples of 512 B or the card writes slower.
3. **`msleep(10)` at the end of `craw_crx_release()`** (inherited from the EOS R fork's
   `crxtest_r.c`: "Free, then wait until mgr+0x108 is 0, plus a 10 ms gap"; R8 now waits for
   the free callback + node list, so the 10 ms is no longer needed).
4. **Per-frame SD bookkeeping**: `craw_crx_heartbeat()` is called from every encode (re-creates
   `ML/LOGS/CRXALIVE.LOG` until the 24-line buffer is full), `craw_crx_breadcrumb()` every 100
   frames; FIO create/close on exFAT is expensive.
5. **CRX is forced to 1 frame per group** (`if (OUTPUT_CRX && num_frames > 1) num_frames = 1;`),
   so it loses the large contiguous writes (up to 32 MB) that make uncompressed MLV fast.

## Fixes

**Phase 1 (implemented in the companion research branch; not in this tree):**
- combine VIDF + CRXV + CMP1 header into one 320-byte `FIO_WriteFile` (was 4 calls);
- remove `msleep(10)` (`craw.release_sleep=0`; opt-in knob for A/B);
- CRXALIVE heartbeat in RAM, flushed by the 1 s CBR / clip stop;
- per-frame `wr_ms` timings + chunk CPU-alias in `CRAW_TEST.LOG` to choose the next step.

**Phase 2 (plan):**
- coalesce each CRX frame (headers + pads + chunks) into **one 512B/4KiB-aligned buffer** and
  write it with **one FIO call**; pipeline encode vs write (separate encoder/staging ring and
  writer task); avoid extra log FIO in the write path.
- Reference: the EOS R port (`rizmarino/magiclantern-eosr`, `src/rectest_r.c`) already records
  lossless CRX at the **card limit** (~170–180 MiB/s on a V90) using 16 MB staging buffers,
  HPCopy/EDMAC copies, 64-byte-aligned frame records closed with a **NULL block to 4 KiB**, and
  one `FIO_WriteFile` per staging buffer. Its `10 ms` gap was also dropped once a free callback
  existed.
- Expected: writer ≈ card limit (~35–40 MB/s here) → 1080p 14-bit 25p becomes sustainable;
  1440p 14-bit stays card-limited (~12–13 fps); 1440p 12-bit (~42 MB/s) is borderline.

## Timing model (25p, 14-bit, current 11.5 MB/s writer)

The capture buffer holds a fixed number of slots that depends on the frame size. At 2560×1440
14-bit it held **241 slots** and filled at `t = 241 / (25 − writer_fps)` with writer_fps =
11.5/F ≈ 3.6 fps (F = 3.16 MB) ⇒ **11.4 s measured**; the 241 buffered frames then drained in
~55 s. The 1080p clip (149 frames / 6 s, F = 1.37 MB) fit in its buffer and never filled it.

Sustained 25p on the current writer needs `F ≤ 11.5/25 = 0.46 MB/frame` ⇒ about **0.65 Mpx at
5.69 bpp 14-bit** or **0.9–1.0 Mpx at ~3.7 bpp 12-bit** — i.e. only small frames. With the writer
at card speed (~40 MB/s): 1080p 14-bit (34 MB/s) fits, 1440p 14-bit (79 MB/s) does not.
