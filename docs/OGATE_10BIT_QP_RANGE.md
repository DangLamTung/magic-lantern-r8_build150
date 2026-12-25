# Open Gate 10-bit stripes and the `ogqpmax` module

Experimental, EOS R8 firmware 1.5.0 only. The module narrows the range of
quality levels (QP) the video encoder may use. Lower QP means better quality
and more data.

## The problem

3840x2560 10-bit HEVC clips show horizontal stripes. In every 64 rows, the top
32 keep detail and the bottom 32 turn into flat blocks, mostly in motion.
Measured in the clips:

- The top half gets QP -6 to 8, the bottom half 38 to 46.
- The bottom half gets 0.4 to 2 % of the data.
- Stock 4K 10-bit, and Open Gate 8-bit H.264, have even QP.

In the encoder firmware, pictures taller than 2207 rows switch QP control from
32-row to 64-row units. Stock 4K (2160) stays below that. The likely mechanism
is that the first half of each unit uses up the budget; the exact step that
splits it has not been found. Going back to 32-row units does not fit: 2560 rows
need 40 entries per core and the tables have 34.

## What the module does

Canon copies the encoder firmware from ROM to RAM at boot. The module changes
18 bytes of that copy, in two argument checks that only print when a pointer is
NULL. The new code sets the lowest and highest QP. It acts only on HEVC with
64-row units; everything else keeps Canon's limits.

This limits the damage. It does not repair how the budget is split, so the two
halves can still differ by about the width of the range.

Safety rules in the code:

- ROM and flash are never written, and no MMU pages are used.
- Nothing is written unless image length, header and surrounding code match
  1.5.0, in ROM and in RAM.
- Nothing is written unless the encoder is stopped and not recording, on two
  checks one second apart. It is checked again with interrupts off.
- The range is in RAM only while Open Gate 24-30p is on. The module checks the
  sensor slot words `0xE1393CD0` (24-30p) and `0xE1393CB4` (50-60p), so it stays
  off during untested 50/60p HFR Open Gate. Disabling Open Gate, choosing OFF or
  a power cycle gives Canon's code back.
- The module writes RAM directly, so it is not listed under *Memory patches*.

## Default

The module starts with **12-20**, the range tested below, and the menu setting is
saved. The range goes in 2 to 3 seconds after Open Gate is switched on, as soon
as the encoder is stopped. A clip started before that uses Canon's limits.

## Camera result: OFF, 12-20, OFF

25p, one session, each clip measured over its whole length:

| Clip | Range | QP gap, bottom - top | Data in bottom rows | Detail, bottom / top |
|---|---|---|---|---|
| A | OFF | 32 to 38 | 1.0 - 2.1 % | 0.37 - 0.72 |
| **B** | **12-20** | **7.7 to 8.0** | **13 - 22 %** | **0.77 - 0.86** |
| C | OFF | 30 to 36 | 1.0 - 1.4 % | 0.33 - 0.83 |

B and C show the same scene and can be compared. A shows a different one. In the
frames checked at 100 %, C breaks into bands and B shows no stripes. The camera
did not hang or stop during these clips (up to about 12 s).

B is a clear improvement but **not clean**: 2 of 8 windows were `UNEVEN QP` and
6 were `WEAK`. I-frames are the weakest point, so dark or noisy areas may
flicker slightly.

## Not known

- Hard scenes (leaves, high ISO), long clips and 50p. A tight range can push the
  data rate up until the camera stops recording.
- Whether a narrower range (14-18, 14-16) is clean. Those are not in the menu yet.
- Effect on HEIF photos, which can also be taller than 2207 rows. Don't shoot
  HEIF while Open Gate is on.
- The automatic switching has run in QEMU only, not on the camera.

For important footage, use 8-bit Open Gate.

## Testing it

1. Movie, 4K 25p, 10-bit, manual exposure and focus, tripod. Pick a detailed
   real scene, not a screen.
2. *Movie > Open Gate > Enable Open Gate (24-30p)*, then check *Movie > OG
   10-bit QP range*.
3. Before each REC the bottom line must say `active from the next clip: QP ...`,
   or `stock limit` for OFF. If it says `refused` or `write failed`, don't record.
4. Record OFF, a range, OFF again, with the same pan each time. Wait about 10 s
   after each clip so the log gets written.
5. If a clip stops by itself, use a wider range: 10-24, then 8-28.

`ML/LOGS/OGQPMAX.LOG` has one line per clip with the file number and range.

Measure the clips on a computer (needs ffmpeg, cmake and a C++ compiler; the
first build downloads libde265):

```
tools/qp_tool/build.sh
python3 tools/qp_tool/judge_clip.py CLIP.MP4 4 12 20
python3 tools/qp_tool/judge_clip.py --abc A.MP4 B.MP4 C.MP4 4 12 20
```

`4` is a second inside the pan; `12 20` is the range used.
