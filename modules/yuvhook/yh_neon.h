/** yh_neon.h — opt-in NEON kernels for the yuvhook film look (R8 / Cortex-A9).
 *
 * The camera boots with CPACR = 0xC0000000: CP10/CP11 have no access and
 * FPEXC.EN is clear, so *any* VFP/NEON instruction executed outside the small
 * windows opened here would UNDEF-crash. Everything in this interface is
 * therefore explicitly gated:
 *
 *   R1. Integer-only C. No float/double, no NEON intrinsics, no arm_neon.h;
 *       the translation unit is compiled with -fno-tree-vectorize so the
 *       compiler never emits VFP/NEON on its own.
 *   R2. No d/q/s register ever appears in an asm clobber list. Listing them
 *       would make GCC emit vpush/vpop {d8-d15} in the function prologue,
 *       i.e. outside the enabled window. Each asm block saves/restores
 *       d0-d15 itself, so from GCC's point of view they are unchanged.
 *   R3. Every NEON-using asm statement is one single block containing
 *       ENTER, the loop, and LEAVE. Nothing compiler-generated can run
 *       between the grant and the restore.
 *   R4. Only d0-d15 (q0-q7) are used. d16-d31 are never touched.
 *   R5. Vector code only runs when the static flag yhn_ok is 1, and only
 *       yh_neon_probe() can set it to 1. Otherwise every public kernel uses
 *       its scalar C fallback, which is bit-identical.
 *
 * The callers run each vector call inside cli()/sei() (IRQ and FIQ masked),
 * so nothing on this core can observe or clobber the borrowed VFP state, and
 * the code never relies on DryOS saving the VFP context. Measured by
 * construction, a cli section covers at most 1024 pixels (grain: 128
 * iterations of ~27 instructions; halation: up to 64 blocks of ~60
 * instructions) plus the 16-register vstm/vldm and two ISBs on either side,
 * i.e. roughly 4-8k cycles, ~5-15 us at the A9 clock (clock unverified;
 * measure on hardware).
 */
#ifndef YH_NEON_H
#define YH_NEON_H

#include <dryos.h>

/** Probe the VFP/NEON implementation without executing a vector data
 *  instruction.
 *
 *  Borrows CP10/CP11 by setting CPACR[23:20] = 0xF, clearing ASEDIS/D32DIS,
 *  ISB, reading CPACR back and (only if the grant stuck) VMRS of MVFR0/MVFR1;
 *  the original CPACR is restored before returning. No vector register is
 *  read or written, so this cannot fault on a core without MPE.
 *
 *  out must point to 4 words (return -1 otherwise):
 *    out[0] = CPACR read back after the write  (bits 23:20 == 0xF means OK)
 *    out[1] = CPACR before the write
 *    out[2] = MVFR0 (0 when the core has no FPU/NEON)
 *    out[3] = MVFR1 (0x01111111 on a NEON Cortex-A9)
 *
 *  Returns 1 and sets the internal ready flag when the core is usable:
 *  CP10/CP11 granted, MVFR0[3:0] >= 1 (at least 16 double registers),
 *  MVFR1[11:8] != 0 (load/store) and MVFR1[15:12] != 0 (integer). Returns 0
 *  otherwise, and -1 for a NULL out. The cli() window is a few tens of
 *  cycles (no pixel work).
 */
int  yh_neon_probe(uint32_t out[4]);

/** 1 iff the last yh_neon_probe() returned 1 and yh_neon_disable() has not
 *  been called since; 0 means every public kernel takes its scalar fallback. */
int  yh_neon_ready(void);

/** Force the scalar fallback from now on (until a new successful probe).
 *  Does not touch CPACR/FPEXC; it only clears the software gate. */
void yh_neon_disable(void);

/** Grain, cell == 2 fast path, on one strip of UYVY (2 bytes/pixel) pixels.
 *
 *  strip: first byte of row 0, word-addressable; stride in bytes; w pixels
 *  per row (w >= 2), sh rows (sh > 0); y0 is the strip's first row in the
 *  full frame (used for the noise tile row: ((y0+y)>>1)+oy). tile is the
 *  64 KiB (256x256) int8 noise tile; amp is the grain amplitude after the
 *  yuvhook gain, 1..255 for the vector path; seed selects the tile offsets
 *  ox = seed & 0xFF and oy = (seed >> 8) & 0xFF.
 *
 *  Per pair the scalar rule (bit-identical) is
 *      wv(v) = (int16_t)((amp * ((4*v*(256-v))>>8)) >> 8)
 *      Y0 += (n*wv(Y0)+128)>>8;  Y1 += (n*wv(Y1)+128)>>8;
 *  with Y clamped to 0..255 and n = tile row byte at (pair + ox) & 255.
 *  U/V are left untouched.
 *
 *  The vector path processes 8 pairs (32 bytes, 16 pixels) per iteration in
 *  cli() sections of up to YHN_GRAIN_SEG = 128 iterations, i.e. at most 1024
 *  pixels per section (~27 instructions per iteration, ~4-8k cycles).
 *  Returns early if strip/tile is NULL, w < 2, sh <= 0 or amp == 0; the
 *  vector path is used only when yh_neon_ready() and 0 < amp <= 255.
 */
void yh_neon_grain_cell2(uint8_t *strip, int stride, int w, int sh, int y0,
                         const uint8_t *tile, int amp, unsigned seed);

/** Halation tint composite on one strip of UYVY pixels, 16x16 block bilinear.
 *
 *  strip: first byte of row 0; stride in bytes; w pixels per row (w > 0),
 *  sh rows (sh > 0); y0 is the strip's first row in the full frame. glow is
 *  the gw x gh (gw > 0, gh > 0) block-max glow mask, one byte per 16x16
 *  block. hal_amount is the halation strength in percent (vector path only
 *  when 1..100); tintY/tintU/tintV are the tint offsets (vector path only
 *  for 0 <= tintY <= 64 and -128 <= tintU,tintV <= 128).
 *
 *  Per pixel (bit-identical scalar rule):
 *      g   = (top*(16-fx) + bot*fx) >> 8
 *      top = c00*(16-fy) + c01*fy,  bot = c10*(16-fy) + c11*fy
 *      room = 255 - Y;  a = ((g*hal_amount/100) * room * room) >> 16
 *      Y += (tintY*a)>>8;  clamp 0..255
 *      at even x only:  U += (tintU*a)>>8, V += (tintV*a)>>8,
 *                       both clamped to -128..127 and stored as int8.
 *  Corners c00 = glow[by][bx], c10 = glow[by][bx+1] (or c00 at the right
 *  edge), c01 = glow[by+1][bx] (or c00 at the bottom), c11 = the diagonal
 *  (or c00 when either edge is past the mask).
 *
 *  The vector path handles full 16-pixel blocks in cli() sections of up to
 *  YHN_HAL_SEG = 64 blocks, i.e. at most 1024 pixels per section (up to ~60
 *  instructions per block, ~4-8k cycles); the tail and the non-vector case
 *  use the scalar helper. Returns early if strip/glow is NULL or any of
 *  hal_amount, w, sh, gw, gh is <= 0.
 */
void yh_neon_halation_tint(uint8_t *strip, int stride, int w, int sh, int y0,
                           const uint8_t *glow, int gw, int gh, int hal_amount,
                           int tintY, int tintU, int tintV);

/** Bytes needed by yh_neon_selftest(): 64 KiB noise tile + two 128x64 UYVY
 *  buffers (16384 bytes each) + a 32-byte 8x4 glow mask + 64 bytes slack. */
#define YH_NEON_SELFTEST_BYTES (65536u + 2u * 2u * 128u * 64u + 64u)

/** Run the scalar reference and the public (possibly NEON) kernels on
 *  identical synthetic data and count differing output bytes.
 *
 *  work must be at least YH_NEON_SELFTEST_BYTES and is laid out as:
 *    tile = work (65536), A = work+65536 (128x64 UYVY, stride 256),
 *    B = A+16384, glow = B+16384 (gw=8, gh=4).
 *  tile, A and glow are filled from a deterministic xorshift32 stream
 *  (seed 0x12345678; glow bytes are 0 for one value in four), then B = A.
 *  A is graded with the scalar kernels and B with yh_neon_grain_cell2 /
 *  yh_neon_halation_tint (grain amp 73, seed 0xBEEF; halation H=48,
 *  tintY=64, tintU=-61, tintV=96), then the 16384 bytes of A and B are
 *  compared.
 *
 *  Returns -1 for a NULL buffer or work_sz < YH_NEON_SELFTEST_BYTES, -2 when
 *  NEON is not ready (call yh_neon_probe() first), else the number of
 *  differing bytes (0 = pass).
 */
int  yh_neon_selftest(uint8_t *work, uint32_t work_sz);

#endif /* YH_NEON_H */
