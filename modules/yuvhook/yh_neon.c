/** yh_neon.c — gated NEON film-look kernels for the yuvhook module (R8 / A9).
 *
 * WHY THIS FILE EXISTS
 * --------------------
 * The R8 boots with CPACR = 0xC0000000, i.e. CP10/CP11 disabled, and with
 * FPEXC.EN clear. Executing any VFP/NEON instruction outside a window that
 * this file opens would UNDEF-crash the camera, and DryOS on DIGIC X is not
 * known to save/restore the VFP context across a task switch. The whole file
 * is therefore built around five rules:
 *
 *   R1. Integer-only C. No float, no double, no NEON intrinsics, no
 *       arm_neon.h. The translation unit is compiled with -fno-tree-vectorize
 *       so GCC cannot auto-vectorise the scalar loops either. objdump of the
 *       result shows no v* instruction outside the windows below.
 *   R2. d/q/s registers are NEVER named in an asm clobber list. If they were,
 *       GCC would emit vpush/vpop {d8-d15} in the function prologue — before
 *       the grant — and that is exactly the crash this design avoids. Each
 *       asm block saves and restores d0-d15 itself, so from GCC's point of
 *       view the vector state is unchanged across the statement. The only
 *       clobbers are "cc" and "memory".
 *   R3. Every NEON-using asm statement is ONE asm volatile block containing
 *       ENTER, the pixel loop and LEAVE. Nothing compiler-generated runs
 *       between the CPACR/FPEXC grant and the restore.
 *   R4. Only d0-d15 (q0-q7) are used. d16-d31 are never touched.
 *   R5. Vector code only runs when the file-static flag yhn_ok is 1, and only
 *       yh_neon_probe() can set it to 1 (yh_neon_disable() clears it). When
 *       the flag is 0 every public kernel runs its scalar C fallback, which
 *       is bit-identical to the vector path; that property is what
 *       yh_neon_selftest() checks.
 *
 * WHY A PER-SECTION cli() IS ENOUGH
 * ---------------------------------
 * Each vector section is wrapped in its own cli() ... sei() pair, which masks
 * both IRQ and FIQ. The asm block additionally borrows CPACR/FPEXC only for
 * its own duration. Because no interrupt or FIQ can run in that window,
 * nothing on this core can observe the borrowed VFP state, and nothing can
 * clobber d0-d15 between the vstmia and the vldmia. The code never depends on
 * DryOS saving VFP context, and it does not leave CPACR/FPEXC changed.
 *
 * The worst-case cli duration is one section: 1024 pixels. For grain that is
 * 128 iterations of about 27 instructions; for halation it is up to 64 blocks
 * of about 60 instructions. Either way it is roughly 4-8k cycles, i.e. about
 * 5-15 us at the A9 clock (the clock is unverified — measure on hardware),
 * plus ~2x the cost of one ISB and the 16-register vstm/vldm.
 *
 * The probe is deliberately weaker: it executes NO vector data instruction.
 * It only grants CP10/CP11, confirms the grant stuck by reading CPACR back,
 * and then does VMRS of MVFR0/MVFR1 (system registers), restoring CPACR.
 */

#include <dryos.h>
#include "yh_neon.h"

/* Own copies of the two geometry constants we need. Deliberately NOT
 * including yh_uyvy.h: this TU must stay a standalone, auditable unit. */
#define YHN_TILE        256     /* noise tile side, bytes (64 KiB)          */
#define YHN_BLOCK       16      /* halation block side, pixels              */
#define YHN_GRAIN_SEG   128     /* grain chunks per cli section (1024 px)   */
#define YHN_HAL_SEG     64      /* halation blocks per cli section (1024 px)*/

/* d[] must be first: the asm addresses the saved vector registers at
 * offsets 0..127, then CPACR at 128, FPEXC at 132 and FPSCR at 136.
 * uint64_t makes the struct (and therefore the local) 8-byte aligned. */
typedef struct
{
    uint64_t d[16];
    uint32_t cpacr, fpexc, fpscr, pad;
} yhn_ctx;

/* R5 gate: written only by yh_neon_probe()/yh_neon_disable(). */
static volatile int yhn_ok = 0;

/* ENTER and LEAVE are string macros so they can be pasted into one single
 * asm volatile block together with the pixel loop (R3). Operands:
 *   %[ctx]  pointer to yhn_ctx, %[t0]/%[t1] scratch core registers.
 * The save is complete by the time the first vector instruction runs, and
 * the restore happens before CPACR/FPEXC are put back. */
#define YHN_ENTER                                                             \
    "mrc p15, 0, %[t0], c1, c0, 2\n\t"                                        \
    "str %[t0], [%[ctx], #128]\n\t"                                           \
    "orr %[t1], %[t0], #0x00F00000\n\t"     /* grant CP10/CP11 full access */ \
    "bic %[t1], %[t1], #0xC0000000\n\t"     /* clear ASEDIS/D32DIS */         \
    "mcr p15, 0, %[t1], c1, c0, 2\n\t"                                        \
    "isb\n\t"                                                                 \
    "vmrs %[t0], fpexc\n\t"                                                   \
    "str %[t0], [%[ctx], #132]\n\t"                                           \
    "orr %[t1], %[t0], #0x40000000\n\t"     /* FPEXC.EN */                    \
    "vmsr fpexc, %[t1]\n\t"                                                   \
    "isb\n\t"                                                                 \
    "vmrs %[t0], fpscr\n\t"                                                   \
    "str %[t0], [%[ctx], #136]\n\t"                                           \
    "vstmia %[ctx], {d0-d15}\n\t"

#define YHN_LEAVE                                                             \
    "vldmia %[ctx], {d0-d15}\n\t"                                             \
    "ldr %[t0], [%[ctx], #136]\n\t"                                           \
    "vmsr fpscr, %[t0]\n\t"                                                   \
    "ldr %[t0], [%[ctx], #132]\n\t"                                           \
    "vmsr fpexc, %[t0]\n\t"                                                   \
    "isb\n\t"                                                                 \
    "ldr %[t0], [%[ctx], #128]\n\t"                                           \
    "mcr p15, 0, %[t0], c1, c0, 2\n\t"                                        \
    "isb\n\t"

/* ---------------------------------------------------------------------- */
/* probe                                                                  */
/* ---------------------------------------------------------------------- */

int yh_neon_probe(uint32_t out[4])
{
    uint32_t cpacr0, cpacr, back, mvfr0 = 0, mvfr1 = 0;
    uint32_t irq;
    int usable;

    if (!out) return -1;

    irq = cli();                 /* CPACR is per-core: never preempt mid-probe */
    __asm__ volatile("mrc p15, 0, %0, c1, c0, 2" : "=r"(cpacr0));
    cpacr = (cpacr0 | (0xFu << 20)) & ~(3u << 30);
    __asm__ volatile("mcr p15, 0, %0, c1, c0, 2" :: "r"(cpacr) : "memory");
    __asm__ volatile("isb" ::: "memory");
    __asm__ volatile("mrc p15, 0, %0, c1, c0, 2" : "=r"(back));
    if (((back >> 20) & 0xFu) == 0xFu)
    {
        /* No vector data instruction: MVFR0/1 are VFP system registers. */
        __asm__ volatile("vmrs %0, mvfr0" : "=r"(mvfr0));
        __asm__ volatile("vmrs %0, mvfr1" : "=r"(mvfr1));
    }
    __asm__ volatile("mcr p15, 0, %0, c1, c0, 2" :: "r"(cpacr0) : "memory");
    __asm__ volatile("isb" ::: "memory");
    sei(irq);

    out[0] = back;
    out[1] = cpacr0;
    out[2] = mvfr0;
    out[3] = mvfr1;

    usable = (((back >> 20) & 0xFu) == 0xFu)    /* CP10/CP11 granted       */
          && ((mvfr0 & 0xFu) >= 1)              /* A_SIMD: >= 16 d regs    */
          && (((mvfr1 >> 8) & 0xFu) != 0)       /* A_LDST                  */
          && (((mvfr1 >> 12) & 0xFu) != 0);     /* A_INT                   */
    yhn_ok = usable ? 1 : 0;
    return usable ? 1 : 0;
}

int yh_neon_ready(void)
{
    return yhn_ok;
}

void yh_neon_disable(void)
{
    yhn_ok = 0;
}

/* ---------------------------------------------------------------------- */
/* grain                                                                  */
/* ---------------------------------------------------------------------- */

/* wv(v) from yh_uyvy_weights(), with amp already reduced by the yuvhook
 * gain: (int16_t)((amp * ((4*v*(256-v))>>8)) >> 8). Range 0..255. */
static uint32_t yhn_grain_word(uint32_t px, int n, unsigned amp)
{
    int y0v = (int)((px >> 8) & 0xFFu);
    int y1v = (int)(px >> 24);
    int w0 = (int)(int16_t)(((int)amp * ((4 * y0v * (256 - y0v)) >> 8)) >> 8);
    int w1 = (int)(int16_t)(((int)amp * ((4 * y1v * (256 - y1v)) >> 8)) >> 8);

    y0v += (n * w0 + 128) >> 8;
    y1v += (n * w1 + 128) >> 8;
    if (y0v < 0) y0v = 0; else if (y0v > 255) y0v = 255;
    if (y1v < 0) y1v = 0; else if (y1v > 255) y1v = 255;
    return (px & 0x00FF00FFu) | ((uint32_t)y0v << 8) | ((uint32_t)y1v << 24);
}

/* noinline+noclone: keep the borrow window a real symbol so objdump can
 * attribute every d16-d31-free v* instruction to this function (and so the C
 * caller's cli/sei pair is visibly wrapped around exactly one asm block). */
static void __attribute__((noinline, noclone))
yhn_grain_seg(uint8_t *p, const uint8_t *rot, unsigned off, int cnt,
              unsigned amp, yhn_ctx *ctx)
{
    uint32_t t0, t1;

    __asm__ volatile(
        YHN_ENTER
        "vdup.16 q7, %[amp]\n\t"
        "1: add %[t1], %[rot], %[off]\n\t"
        "vld1.8 {d4}, [%[t1]]\n\t"
        "add %[off], %[off], #8\n\t"
        "and %[off], %[off], #255\n\t"
        "vld4.8 {d0, d1, d2, d3}, [%[p]]\n\t"      /* d0=U d1=Y0 d2=V d3=Y1 */
        "vmovl.s8 q3, d4\n\t"                      /* n as s16             */
        "vmvn d5, d1\n\t"                          /* 255-Y0               */
        "vmull.u8 q4, d1, d5\n\t"                  /* Y0*(255-Y0)          */
        "vaddw.u8 q4, q4, d1\n\t"                  /* Y0*(256-Y0), <=16384 */
        "vshr.u16 q4, q4, #6\n\t"                  /* k = (4v(256-v))>>8   */
        "vmul.i16 q4, q4, q7\n\t"                  /* amp*k, <=65280       */
        "vshr.u16 q4, q4, #8\n\t"                  /* w                    */
        "vmul.i16 q4, q4, q3\n\t"                  /* n*w, |.| <= 32640    */
        "vrshr.s16 q4, q4, #8\n\t"                 /* (n*w+128)>>8         */
        "vaddw.u8 q4, q4, d1\n\t"                  /* + Y0                 */
        "vqmovun.s16 d1, q4\n\t"                   /* clamp 0..255         */
        "vmvn d5, d3\n\t"
        "vmull.u8 q5, d3, d5\n\t"
        "vaddw.u8 q5, q5, d3\n\t"
        "vshr.u16 q5, q5, #6\n\t"
        "vmul.i16 q5, q5, q7\n\t"
        "vshr.u16 q5, q5, #8\n\t"
        "vmul.i16 q5, q5, q3\n\t"
        "vrshr.s16 q5, q5, #8\n\t"
        "vaddw.u8 q5, q5, d3\n\t"
        "vqmovun.s16 d3, q5\n\t"
        "vst4.8 {d0, d1, d2, d3}, [%[p]]!\n\t"
        "subs %[cnt], %[cnt], #1\n\t"
        "bne 1b\n\t"
        YHN_LEAVE
        : [p] "+r"(p), [cnt] "+r"(cnt), [off] "+r"(off),
          [t0] "=&r"(t0), [t1] "=&r"(t1)
        : [rot] "r"(rot), [amp] "r"(amp), [ctx] "r"(ctx)
        : "cc", "memory");
}

static void yhn_grain_run(uint8_t *strip, int stride, int w, int sh, int y0,
                          const uint8_t *tile, int amp, unsigned seed,
                          int use_neon)
{
    int ox = (int)(seed & 0xFFu);
    int oy = (int)((seed >> 8) & 0xFFu);
    int pairs = w >> 1;
    yhn_ctx ctx;
    int y;

    for (y = 0; y < sh; y++)
    {
        const int8_t *trow = (const int8_t *)(tile +
            (size_t)(((((y0 + y) >> 1) + oy) & (YHN_TILE - 1)) * YHN_TILE));
        uint8_t *row = strip + (size_t)y * (size_t)stride;
        uint32_t *row32 = (uint32_t *)(void *)row;
        int cx;

        if (use_neon)
        {
            /* rot[i] = trow[(i+ox)&255]. Noise for pair cx is rot[cx&255],
             * and a chunk of 8 pairs starting at a multiple of 8 never
             * wraps (off stays a multiple of 8 in 0..248). */
            uint8_t rot[YHN_TILE] __attribute__((aligned(8)));
            int nchunks = pairs >> 3;
            int c0, i;

            for (i = 0; i < YHN_TILE; i++)
                rot[i] = (uint8_t)trow[(i + ox) & (YHN_TILE - 1)];

            for (c0 = 0; c0 < nchunks; c0 += YHN_GRAIN_SEG)
            {
                int n = nchunks - c0;
                uint32_t irq;
                if (n > YHN_GRAIN_SEG) n = YHN_GRAIN_SEG;
                irq = cli();
                yhn_grain_seg(row + (size_t)c0 * 32u, rot,
                              (unsigned)((c0 * 8) & 0xFF), n,
                              (unsigned)amp, &ctx);
                sei(irq);
            }
            /* tail pairs: same scalar rule, n from the rotated tile */
            for (cx = nchunks * 8; cx < pairs; cx++)
            {
                int n = (int)(int8_t)rot[cx & (YHN_TILE - 1)];
                row32[cx] = yhn_grain_word(row32[cx], n, (unsigned)amp);
            }
        }
        else
        {
            for (cx = 0; cx < pairs; cx++)
            {
                int n = (int)trow[(cx + ox) & (YHN_TILE - 1)];
                row32[cx] = yhn_grain_word(row32[cx], n, (unsigned)amp);
            }
        }
    }
}

void yh_neon_grain_cell2(uint8_t *strip, int stride, int w, int sh, int y0,
                         const uint8_t *tile, int amp, unsigned seed)
{
    int use_neon;

    if (!strip || !tile || w < 2 || sh <= 0 || amp == 0) return;
    use_neon = yhn_ok && amp > 0 && amp <= 255;
    yhn_grain_run(strip, stride, w, sh, y0, tile, amp, seed, use_neon);
}

/* ---------------------------------------------------------------------- */
/* halation                                                               */
/* ---------------------------------------------------------------------- */

static void yhn_hal_scalar_block(uint8_t *row, int x0, int x1, int top,
                                 int bot, int H, int tintY, int tintU,
                                 int tintV)
{
    int x;

    for (x = x0; x < x1; x++)
    {
        uint8_t *px = row + (size_t)x * 2u;
        int fx = x & (YHN_BLOCK - 1);
        int g = (top * (YHN_BLOCK - fx) + bot * fx) >> 8;
        int v, room, a;
        if (!g) continue;
        v = px[1];
        room = 255 - v;
        a = (((g * H) / 100) * room * room) >> 16;   /* hal_tab[g] inline */
        if (a <= 0) continue;
        v += (tintY * a) >> 8;
        if (v > 255) v = 255;
        px[1] = (uint8_t)v;
        if ((x & 1) == 0)
        {
            int u = (int)(int8_t)px[0] + ((tintU * a) >> 8);
            int vv = (int)(int8_t)px[2] + ((tintV * a) >> 8);
            if (u < -128) u = -128; else if (u > 127) u = 127;
            if (vv < -128) vv = -128; else if (vv > 127) vv = 127;
            px[0] = (uint8_t)(int8_t)u;
            px[2] = (uint8_t)(int8_t)vv;
        }
    }
}

/* Blk word = 0 for an all-zero 2x2 corner neighbourhood, otherwise
 * (top*16) | ((bot-top mod 2^16) << 16). One word per 16-pixel block. */
static uint32_t yhn_hal_word(const uint8_t *glow, int gw, int gh, int by,
                             int bx, int fy)
{
    int c00 = glow[(size_t)by * (size_t)gw + (size_t)bx];
    int c10 = (bx + 1 < gw) ? glow[(size_t)by * (size_t)gw + (size_t)bx + 1] : c00;
    int c01 = (by + 1 < gh) ? glow[(size_t)(by + 1) * (size_t)gw + (size_t)bx] : c00;
    int c11 = (by + 1 < gh && bx + 1 < gw)
                  ? glow[(size_t)(by + 1) * (size_t)gw + (size_t)bx + 1]
                  : c00;
    int top, bot;

    if ((c00 | c10 | c01 | c11) == 0) return 0u;
    top = c00 * (YHN_BLOCK - fy) + c01 * fy;
    bot = c10 * (YHN_BLOCK - fy) + c11 * fy;
    return (uint32_t)(top * YHN_BLOCK)
         | ((uint32_t)((bot - top) & 0xFFFF) << 16);
}

/* fx: even-pixel and odd-pixel positions inside one 16-pixel block. */
static const uint16_t yhn_fx[16] __attribute__((aligned(16))) =
{
    0, 2, 4, 6, 8, 10, 12, 14, 1, 3, 5, 7, 9, 11, 13, 15
};

/* noinline+noclone for the same attribution reason as yhn_grain_seg. */
static void __attribute__((noinline, noclone))
yhn_hal_seg(uint8_t *p, const uint32_t *blk, int cnt, const uint16_t *sc,
            yhn_ctx *ctx)
{
    uint32_t t0, t1;

    __asm__ volatile(
        YHN_ENTER
        "vld1.16 {d4, d5}, [%[sc]]\n\t"         /* d4=[H,5243,tintY,tintU] */
        "1: ldr %[t0], [%[blk]], #4\n\t"
        "cmp %[t0], #0\n\t"
        "beq 2f\n\t"
        "uxth %[t1], %[t0]\n\t"
        "lsr %[t0], %[t0], #16\n\t"
        "vdup.16 q6, %[t1]\n\t"                 /* top*16                 */
        "vdup.16 q7, %[t0]\n\t"                 /* (bot-top) mod 2^16     */
        "vld1.16 {d8, d9, d10, d11}, [%[fx]]\n\t" /* q4=fx even, q5=fx odd */
        "vld4.8 {d0, d1, d2, d3}, [%[p]]\n\t"
        "vmul.i16 q4, q4, q7\n\t"
        "vadd.i16 q4, q4, q6\n\t"
        "vshr.u16 q4, q4, #8\n\t"               /* g even                 */
        "vmul.i16 q5, q5, q7\n\t"
        "vadd.i16 q5, q5, q6\n\t"
        "vshr.u16 q5, q5, #8\n\t"               /* g odd                  */
        /* even: a_e */
        "vmul.i16 q4, q4, d4[0]\n\t"            /* g*H, <=25500           */
        "vmull.u16 q6, d8, d4[1]\n\t"
        "vmull.u16 q7, d9, d4[1]\n\t"
        "vshrn.i32 d8, q6, #16\n\t"
        "vshrn.i32 d9, q7, #16\n\t"
        "vshr.u16 q4, q4, #3\n\t"               /* hal_tab=(g*H*5243)>>19 */
        "vmvn d12, d1\n\t"                      /* room = 255-Y0          */
        "vmull.u8 q7, d12, d12\n\t"             /* room^2                 */
        "vmull.u16 q6, d8, d14\n\t"
        "vshrn.i32 d8, q6, #16\n\t"
        "vmull.u16 q6, d9, d15\n\t"
        "vshrn.i32 d9, q6, #16\n\t"             /* q4 = a_e (0..252)      */
        /* odd: a_o (same with q5/d10/d11/d3) */
        "vmul.i16 q5, q5, d4[0]\n\t"
        "vmull.u16 q6, d10, d4[1]\n\t"
        "vmull.u16 q7, d11, d4[1]\n\t"
        "vshrn.i32 d10, q6, #16\n\t"
        "vshrn.i32 d11, q7, #16\n\t"
        "vshr.u16 q5, q5, #3\n\t"
        "vmvn d12, d3\n\t"
        "vmull.u8 q7, d12, d12\n\t"
        "vmull.u16 q6, d10, d14\n\t"
        "vshrn.i32 d10, q6, #16\n\t"
        "vmull.u16 q6, d11, d15\n\t"
        "vshrn.i32 d11, q6, #16\n\t"            /* q5 = a_o               */
        /* luma */
        "vmul.i16 q6, q4, d4[2]\n\t"
        "vshr.u16 q6, q6, #8\n\t"
        "vaddw.u8 q6, q6, d1\n\t"
        "vqmovn.u16 d1, q6\n\t"
        "vmul.i16 q6, q5, d4[2]\n\t"
        "vshr.u16 q6, q6, #8\n\t"
        "vaddw.u8 q6, q6, d3\n\t"
        "vqmovn.u16 d3, q6\n\t"
        /* chroma from the even pixel's a */
        "vmul.i16 q6, q4, d4[3]\n\t"
        "vshr.s16 q6, q6, #8\n\t"
        "vaddw.s8 q6, q6, d0\n\t"
        "vqmovn.s16 d0, q6\n\t"
        "vmul.i16 q6, q4, d5[0]\n\t"
        "vshr.s16 q6, q6, #8\n\t"
        "vaddw.s8 q6, q6, d2\n\t"
        "vqmovn.s16 d2, q6\n\t"
        "vst4.8 {d0, d1, d2, d3}, [%[p]]\n\t"
        "2: add %[p], %[p], #32\n\t"
        "subs %[cnt], %[cnt], #1\n\t"
        "bne 1b\n\t"
        YHN_LEAVE
        : [p] "+r"(p), [blk] "+r"(blk), [cnt] "+r"(cnt),
          [t0] "=&r"(t0), [t1] "=&r"(t1)
        : [sc] "r"(sc), [fx] "r"(yhn_fx), [ctx] "r"(ctx)
        : "cc", "memory");
}

static void yhn_hal_run(uint8_t *strip, int stride, int w, int sh, int y0,
                        const uint8_t *glow, int gw, int gh, int hal_amount,
                        int tintY, int tintU, int tintV, int use_neon)
{
    uint16_t sc[8] __attribute__((aligned(8))) =
    {
        (uint16_t)hal_amount, 5243u, (uint16_t)tintY, (uint16_t)tintU,
        (uint16_t)tintV, 0, 0, 0
    };
    int nfull = use_neon ? ((w >> 4) < gw ? (w >> 4) : gw) : 0;
    yhn_ctx ctx;
    int y;

    for (y = 0; y < sh; y++)
    {
        int sy = y0 + y;
        int by = sy >> 4;
        int fy = sy & (YHN_BLOCK - 1);
        uint8_t *row;
        int bx;

        if (by >= gh) continue;
        row = strip + (size_t)y * (size_t)stride;

        /* Full 16-pixel blocks: fill one word per block, then run the
         * non-zero words in cli sections of up to YHN_HAL_SEG blocks. */
        for (bx = 0; bx < nfull; bx += YHN_HAL_SEG)
        {
            uint32_t blk[YHN_HAL_SEG] __attribute__((aligned(8)));
            int n = nfull - bx;
            int i, any = 0;

            if (n > YHN_HAL_SEG) n = YHN_HAL_SEG;
            for (i = 0; i < n; i++)
            {
                uint32_t word = yhn_hal_word(glow, gw, gh, by, bx + i, fy);
                blk[i] = word;
                if (word) any = 1;
            }
            if (any)
            {
                uint32_t irq = cli();
                yhn_hal_seg(row + (size_t)bx * 32u, blk, n, sc, &ctx);
                sei(irq);
            }
        }

        /* Tail blocks (non-multiple-of-16 width, or scalar fallback). */
        for (bx = nfull; bx < gw; bx++)
        {
            int x0 = bx * YHN_BLOCK;
            int x1;
            int c00, c10, c01, c11, top, bot;

            if (x0 >= w) break;
            x1 = x0 + YHN_BLOCK;
            if (x1 > w) x1 = w;
            c00 = glow[(size_t)by * (size_t)gw + (size_t)bx];
            c10 = (bx + 1 < gw) ? glow[(size_t)by * (size_t)gw + (size_t)bx + 1] : c00;
            c01 = (by + 1 < gh) ? glow[(size_t)(by + 1) * (size_t)gw + (size_t)bx] : c00;
            c11 = (by + 1 < gh && bx + 1 < gw)
                      ? glow[(size_t)(by + 1) * (size_t)gw + (size_t)bx + 1]
                      : c00;
            if ((c00 | c10 | c01 | c11) == 0) continue;
            top = c00 * (YHN_BLOCK - fy) + c01 * fy;
            bot = c10 * (YHN_BLOCK - fy) + c11 * fy;
            yhn_hal_scalar_block(row, x0, x1, top, bot, hal_amount,
                                 tintY, tintU, tintV);
        }
    }
}

void yh_neon_halation_tint(uint8_t *strip, int stride, int w, int sh, int y0,
                           const uint8_t *glow, int gw, int gh, int hal_amount,
                           int tintY, int tintU, int tintV)
{
    int use_neon;

    if (!strip || !glow || hal_amount <= 0 || w <= 0 || sh <= 0 ||
        gw <= 0 || gh <= 0)
        return;
    use_neon = yhn_ok && hal_amount <= 100
            && tintY >= 0 && tintY <= 64
            && tintU >= -128 && tintU <= 128
            && tintV >= -128 && tintV <= 128;
    yhn_hal_run(strip, stride, w, sh, y0, glow, gw, gh, hal_amount,
                tintY, tintU, tintV, use_neon);
}

/* ---------------------------------------------------------------------- */
/* self-test                                                              */
/* ---------------------------------------------------------------------- */

static uint32_t yhn_rand(uint32_t *s)
{
    uint32_t x = *s;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *s = x;
    return x;
}

int yh_neon_selftest(uint8_t *work, uint32_t work_sz)
{
    enum { W = 128, H = 64, STRIDE = 256, BYTES = W * H * 2 };
    uint8_t *tile, *A, *B, *glow;
    uint32_t s = 0x12345678u;
    uint32_t i;
    int diff = 0;

    if (!work || work_sz < YH_NEON_SELFTEST_BYTES) return -1;
    if (!yhn_ok) return -2;

    tile = work;
    A = work + 65536;
    B = A + BYTES;
    glow = B + BYTES;

    for (i = 0; i < 65536u; i++)
        tile[i] = (uint8_t)yhn_rand(&s);
    for (i = 0; i < (uint32_t)BYTES; i++)
        A[i] = (uint8_t)yhn_rand(&s);
    for (i = 0; i < 32u; i++)
    {
        uint32_t r = yhn_rand(&s);
        glow[i] = (uint8_t)(((r & 3u) == 0) ? 0u : (r >> 24));
    }
    for (i = 0; i < (uint32_t)BYTES; i++)
        B[i] = A[i];

    /* scalar reference on A */
    yhn_grain_run(A, STRIDE, W, H, 0, tile, 73, 0xBEEFu, 0);
    yhn_hal_run(A, STRIDE, W, H, 0, glow, 8, 4, 48, 64, -61, 96, 0);

    /* public (vector when yhn_ok) path on the identical B copy */
    yh_neon_grain_cell2(B, STRIDE, W, H, 0, tile, 73, 0xBEEFu);
    yh_neon_halation_tint(B, STRIDE, W, H, 0, glow, 8, 4, 48, 64, -61, 96);

    for (i = 0; i < (uint32_t)BYTES; i++)
        if (A[i] != B[i]) diff++;

    return diff;
}
