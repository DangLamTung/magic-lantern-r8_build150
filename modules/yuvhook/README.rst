yuvhook
=======

In-shutter YUV hook probe for grain/halation on Canon EOS R8 1.5.0 (Phase 0/1).

:Author: tungdl
:License: GPL
:Summary: Hooks SetJpegEncodePath read-only and captures the YUV param_struct

Why
---

`fspost` has to decode and re-encode a 24 MP JPEG in software on the Cortex-A9.
That takes minutes and stalls the SD card (Canon asserts INT-10h). The photo is
already a full-resolution YUV frame in RAM right before the hardware JPEG
encoder, so the film look belongs there: no decode, no encode, no extra SD I/O.

This module is the first step: it installs a trampoline hook on Canon's
`SetJpegEncodePath` (`0xE017280C`) and records the `param_struct` the function
receives, so the YUV buffer pointer / width / height / pitch / format can be
identified from one card cycle. **It does not modify image data.**

Hook mechanics
--------------

The first 8 bytes of `SetJpegEncodePath` are replaced (through ML's MMU patch
API) with `ldr.w pc, [pc, #0]` + the address of `yh_entry`. The handler records
its arguments, then replays the stolen 8 bytes from a 16-byte RAM trampoline and
continues at `0xE0172814`. `ldr.w pc` touches neither the argument registers nor
the flags, so the `bne.n` at `0xE0172814` still depends on `movs r5, r1` exactly
as before.

Nothing is re-patched from inside the handler (that would suspend CPU1 and
rewrite the MMU tables mid-shot) and nothing is written to the card from the
handler (that is what caused the INT-10h asserts); captures only go to a static
RAM buffer.

Usage
-----

1. `Debug > yuvhook > Arm hook (read-only)`.
2. Take one JPEG photo at full size and one at a smaller size.
3. `Debug > yuvhook > Dump capture -> SD` and read `ML/LOGS/YUVHOOK.LOG`:
   `param[00..39]` before and after Canon ran, the first 8 words at every pointer-looking word, and
   24 words from each of the five RAM tables that matter at encode time (stage table, per-plane
   descriptors, develop context, StlPostDevelop request, engine dispatch).
   Comparing the two photos identifies which offsets are the buffer, width,
   height, pitch and format.
4. Run `scripts/analyze_yuvhook.py ML/LOGS/YUVHOOK.LOG` on the computer: it scores every captured
   pointer with the camera's own picture test, lists the param words that changed between the L and M
   photos, and prints a ready-to-paste `yuvhook.fmt/yaddr/stride/width/height` block.
5. `Disarm hook` when done (or just power off; the patch is RAM-only).

Phase 3 - grading the frame in place
------------------------------------

`yh_uyvy.h` holds the film look itself (grain + halation + aspect bars) written against packed UYVY,
the layout Canon hands to its hardware JPEG encoder. The menu exposes it as
`Grade frame (Phase 3)` plus grain/halation/bars controls and a read-only `Picture test`.

Three guards stand between the menu and a written byte:

1. `yuvhook.apply` must be ON (default OFF);
2. a buffer address (or a pointer offset inside the `param_struct`) must be configured, and the
   geometry must either be given or be detectable from the picture;
3. `yh_uyvy_is_picture()` must accept the buffer, and any frame is refused while recording.

The kernel is host-tested in `tools/yuvhook_host_test` (same header): grain sigma matches the baked
fspost engine (0.91 / 2.75 / 4.48 DN at levels 10 / 18 / 30), halation stays zero on flat
backgrounds, and a full 24 MP look costs ~26 ms on a desktop.

Layouts
-------

The 6D port confirmed packed UYVY (U0 Y0 V0 Y1, stride 2*width, signed chroma). DIGIC X has not been
confirmed, so the engine also grades NV12 and NV16 (Y plane plus interleaved UV at half or full
height); `yuvhook.fmt` selects one. The read-only `Picture test` reports both interpretations so the
layout can be decided from the card, and every planar access is clamped to the byte budget the caller
declares, so a wrong guess cannot read past the frame.

Measured on a real 24 MP frame: the planar reader rejects packed data (luma detail 56 against a
threshold of 25), while packed-reads-planar is indistinguishable by statistics - hence the probe
prints both and the log records `fmt=`.

Build split
-----------

The module keeps ML's ARMv5TE default, but the pixel kernels live in `yh_kernel.c` and are built
with `-mcpu=cortex-a9 -O3` (the body reports MIDR part 0xC09 = Cortex-A9), which lets GCC use USAT
for the clamp and ARMv7 addressing. The wrappers keep the ARMv5TE caller ABI-clean and the loader
still sees a single module.

The boot self-test (only with `yuvhook.selftest = 1`) runs that kernel on a synthetic frame and logs
`kernel=<mean|delta|*16>`; in QEMU it reports 64 (4.0 DN), which is what the host measures too.
