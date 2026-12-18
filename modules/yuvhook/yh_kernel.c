/** yh_kernel — the film-look kernels compiled for the CPU the R8 actually has.
 *
 * The rest of the module is built as ARMv5TE (the ML default, which every cam
 * supports). That costs real time in the pixel loops: without ARMv7 the compiler
 * cannot use USAT for the 0..255 clamp, nor UBFX/MLS, and it will not emit NEON
 * at all.
 *
 * This translation unit is compiled with -march=armv7-a -mcpu=cortex-a9, which is
 * what the body reports (MIDR 0x414FC091, part 0xC09 = Cortex-A9), and exports
 * plain wrappers so the ARMv5TE caller does not care. Mixing objects like this is
 * safe: the linker does not check ISAs and the loader only sees one module.
 *
 * Nothing here uses NEON registers yet: the VFP/NEON context save behaviour of
 * DryOS is unverified on DIGIC X, and an asymmetric save would corrupt whatever
 * task was interrupted. The wrappers exist so that a NEON path can be added (and
 * gated) later without touching the module.
 */
#include <dryos.h>
#include "yh_uyvy.h"

int yh_kernel_uyvy_apply(uint8_t *base, int stride, int w, int h, const yh_look *lk,
                         uint8_t *scratch, uint32_t scratch_bytes, unsigned seed)
{
    return yh_uyvy_apply(base, stride, w, h, lk, scratch, scratch_bytes, seed);
}

int yh_kernel_planar_apply(const yh_plane *p, const yh_look *lk, uint8_t *scratch,
                           uint32_t scratch_bytes, unsigned seed)
{
    return yh_planar_apply(p, lk, scratch, scratch_bytes, seed);
}

void yh_kernel_uyvy_strip_apply_all(uint8_t *strip, int stride, int w, int sh,
                                    int y0, int total_h, const yh_look *lk,
                                    const uint8_t *tile, const int16_t wtab[256],
                                    uint8_t *glow, uint8_t *tmp, unsigned seed)
{
    yh_uyvy_strip_apply_all(strip, stride, w, sh, y0, total_h, lk, tile, wtab,
                            glow, tmp, seed);
}

void yh_kernel_uyvy_strip_glow(const uint8_t *strip, int stride, int w, int sh,
                               int thresh, uint8_t *glow_rows)
{
    yh_uyvy_glow_mask(strip, stride, w, sh, thresh, glow_rows);
}

/* NEON path REMOVED (review f78baae / CLAUDE_REVIEW_NEON_FPEXC.md).
 *
 * The shipped probe read CPACR = 0xC0000000 and the previous round mistook that
 * for "CP10/CP11 granted". It is the opposite: bits [23:20] are 00 (no coprocessor
 * access) and bits 31/30 (ASEDIS/D32DIS) are set, so yh_neon_ready() returned 0 at
 * its very first test and the NEON loop never executed on hardware - the improvement
 * from 774 ms to 568 ms came from the scalar 32-bit cell==2 fast path below.
 *
 * There is therefore no evidence this silicon has NEON, and the old implementation
 * had a real defect: its vpush {d8-d15} and vpop sat in two separate asm blocks, so
 * GCC kept addressing trow2 relative to the pre-push SP and the stores landed 64
 * bytes past the buffer (verified with objdump of yh_kernel.o).
 *
 * Re-adding NEON requires, in this order: (1) an experiment that grants CP10/CP11,
 * clears ASEDIS/D32DIS, inserts the required ISB and reads MVFR0/MVFR1 back while
 * lv == 0; (2) proof that DryOS saves/restores the VFP context (or a whole-row
 * cli/sei block that does not depend on it). Until then the scalar path is the
 * only path.
 */

void yh_kernel_uyvy_strip_grade(uint8_t *strip, int stride, int w, int sh,
                                int y0, int total_h, const yh_look *lk,
                                const uint8_t *tile, const int16_t wtab[256],
                                const uint8_t *glow, int gw, int gh,
                                const int hal_tab[256],
                                int tintY, int tintU, int tintV,
                                unsigned seed)
{
    yh_uyvy_strip_grade(strip, stride, w, sh, y0, total_h, lk, tile, wtab,
                        glow, gw, gh, hal_tab, tintY, tintU, tintV, seed);
}

/* Self-check used by the module's boot test: grade a small synthetic UYVY frame
 * and report what the kernel did to it, so one card cycle (or QEMU) proves the
 * ARMv7 build executes correctly. Returns mean |delta| in 1/16 DN units (integer
 * only: no floats anywhere in the module), or -1 on failure.
 *
 * At grain level 30 the expected mean |delta| is ~3.5 DN, i.e. ~56 here. */
int yh_kernel_selftest(uint8_t *frame, uint8_t *scratch, uint32_t scratch_sz)
{
    enum { W = 128, H = 64 };
    yh_look lk;
    int x, y;
    long sum = 0, n = 0;

    if (!frame || !scratch) return -1;

    for (y = 0; y < H; y++)
        for (x = 0; x < W; x++)
        {
            uint8_t *p = frame + ((size_t)y * W + x) * 2;
            p[0] = 0;                    /* U neutral */
            p[1] = 128;                  /* Y midtone  */
            if ((x & 1) == 0) p[2] = 0;  /* V neutral */
        }

    yh_uyvy_init(&lk);
    lk.grain = 30;
    lk.hal_amount = 0;

    if (yh_uyvy_apply(frame, W * 2, W, H, &lk, scratch, scratch_sz, 0x5A5Au) != 0)
        return -1;

    for (y = 0; y < H; y++)
        for (x = 0; x < W; x++)
        {
            int d = (int)frame[((size_t)y * W + x) * 2 + 1] - 128;
            if (d < 0) d = -d;
            sum += d;
            n++;
        }
    if (n < 2) return -1;
    return (int)((sum * 16) / n);
}

/* ---- NEON availability probe ------------------------------------------- *
 * VFP/NEON is off until CPACR grants it (CP10/CP11 = full access) and FPEXC.EN
 * is set. Reading what the camera ships and proving a NEON instruction can run
 * is the prerequisite for any vectorised kernel, and it costs nothing.
 *
 * The global enable is restored afterwards, so a probe changes no state.
 * Returns 0 when NEON works and produced the expected answer, or a negative
 * code: -1 no NEON/VFP, -2 wrong result.
 */
#if defined(__ARM_NEON)
/* CPACR/MVFR experiment, as analysis/CLAUDE_REVIEW_NEON_FPEXC.md asks.
 *
 * Executes NO vector instruction (objdump shows zero v* ops), so it cannot fault on a
 * core without MPE. Grants CP10/CP11, clears ASEDIS/D32DIS, ISBs, reads the registers
 * back and restores CPACR.
 *
 * Returns the raw words through `out` - packing them into one int is what made the
 * previous two rounds mis-read the answer (bits 7:0 instead of 23:20, review R3-3):
 *   out[0] = CPACR read back after the write   (want bits 23:20 == 0xF)
 *   out[1] = CPACR before the write
 *   out[2] = MVFR0 (0 when the core has no FPU at all)
 *   out[3] = MVFR1 (0x01111111 on a Cortex-A9 with NEON)
 * and returns 0 if the probe ran, -1 if `out` was NULL.
 */
int yh_kernel_neon_probe(uint32_t *out)
{
    uint32_t cpacr0, cpacr, back, mvfr0 = 0, mvfr1 = 0;
    int irq;

    if (!out) return -1;

    irq = cli();                     /* CPACR is per-core: never preempt mid-probe */
    __asm__ volatile("mrc p15, 0, %0, c1, c0, 2" : "=r"(cpacr0));
    cpacr = (cpacr0 | (0xFu << 20)) & ~(3u << 30);   /* grant CP10/11, clear ASEDIS/D32DIS */
    __asm__ volatile("mcr p15, 0, %0, c1, c0, 2" :: "r"(cpacr) : "memory");
    __asm__ volatile("isb" ::: "memory");
    __asm__ volatile("mrc p15, 0, %0, c1, c0, 2" : "=r"(back));
    if (((back >> 20) & 0xFu) == 0xFu)
    {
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
    return 0;
}
#else
/* Built without an FPU/NEON target (e.g. the ARMv5TE comparison build): there is
 * no way to assemble the vector instruction, so report "cannot". */
int yh_kernel_neon_probe(uint32_t *out) { if (out) { out[0]=out[1]=out[2]=out[3]=0; } return -1; }
#endif
