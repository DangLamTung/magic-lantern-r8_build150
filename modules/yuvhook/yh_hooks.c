/* Cache ops, capture, DRAM Ch3 window, trampolines & arm/disarm for yuvhook. */
#include "yh_internal.h"

/* ------------------------------------------------------------------ */
/* small helpers                                                       */
/* ------------------------------------------------------------------ */

#include "r8_mem.h"
#include "r8_strbuf.h"

uint32_t yh_rd32(uint32_t a)
{
    return r8_rd32((uintptr_t)a);
}

uint32_t yh_cp15_cpacr(void)
{
    uint32_t v = 0;
    __asm__ volatile("mrc p15, 0, %0, c1, c0, 2" : "=r"(v));
    return v;
}

/* Peeking at a pointer that is not really a pointer is how a probe faults in the
 * middle of a shot, so only the DRAM windows this body actually uses are allowed:
 * the low DRAM/heap range and the uncached alias above 0x40000000. Everything
 * else (ROM, MMIO, stray values) is skipped. */
int yh_is_ptr(uint32_t v)
{
    uint32_t a;
    /* Reject ROM/MMIO (bit 31 set) and DryOS uninitialised stack sentinel. */
    if (v >= 0x80000000u || v == 0x19980218u) return 0;
    a = v & ~0x40000000u;
    if ((a & 3u) != 0u) return 0;
    if (a < 0x00008000u || a >= 0x40000000u) return 0;
    return 1;
}

/* ------------------------------------------------------------------ */
/* capture (runs in Canon's develop task - RAM only, no I/O)           */
/* ------------------------------------------------------------------ */

/* ---- cache maintenance the right way round -------------------------------
 *
 * dcache_clean_multicore() only pokes the PL310 L2 ("Clean Line by PA"); the
 * disassembly of Canon 0xE01537BC shows no MCR at all. The L1 clean is a
 * separate function (dcache_clean, 0xE08693C8: DCCMVAC loop). yuvhook used to
 * call only the L2 half, so freshly built trampolines stayed dirty in L1 and
 * the I-fetch read the old zeros -- that is what killed the camera at
 * "pre selftest". These helpers do L1 (by VA), then L2, then DSB/ISB.
 */
void yh_dsb(void)
{
    uint32_t zero = 0;
    __asm__ volatile("mcr p15, 0, %0, c7, c10, 4" :: "r"(zero) : "memory");
}

void yh_isb(void)
{
    uint32_t zero = 0;
    __asm__ volatile("mcr p15, 0, %0, c7, c5, 4" :: "r"(zero) : "memory");
}

/* Clean L1 (DCCMVAC) + L2 (PL310) for a range. */
void yh_cache_clean(uint32_t addr, uint32_t size)
{
    uint32_t a = addr & ~31u;
    uint32_t end = (addr + size + 31u) & ~31u;
    for (; a < end; a += 32u)
        __asm__ volatile("mcr p15, 0, %0, c7, c10, 1" :: "r"(a) : "memory");
    yh_dsb();
    dcache_clean_multicore(addr, size);
    yh_dsb();
}

/* Invalidate L2 (PL310 0xC1100770, exact sequence from ROM 0xE01537DA) then L1
 * (DCIMVAC), so CPU reads fresh DMA data through the fast cached mapping. */
void yh_cache_invalidate_dma(uint32_t addr, uint32_t size)
{
    uint32_t a = addr & ~31u;
    uint32_t end = (addr + size + 31u) & ~31u;
    uint32_t p;

    for (p = a; p < end; p += 32u)
        *(volatile uint32_t *)0xC1100770u = p;
    *(volatile uint32_t *)0xC1100730u = 0u;
    yh_dsb();
    for (p = a; p < end; p += 32u)
        __asm__ volatile("mcr p15, 0, %0, c7, c6, 1" :: "r"(p) : "memory");
    yh_dsb();
}

/* Clean+invalidate L1 (DCCIMVAC) + clean L2, for a buffer DMA may have written. */
void yh_cache_clean_invalidate(uint32_t addr, uint32_t size)
{
    uint32_t a = addr & ~31u;
    uint32_t end = (addr + size + 31u) & ~31u;
    for (; a < end; a += 32u)
        __asm__ volatile("mcr p15, 0, %0, c7, c14, 1" :: "r"(a) : "memory");
    yh_dsb();
    dcache_clean_multicore(addr, size);
    yh_dsb();
}

void yh_probe_candidate(struct yh_cap *c, uint16_t idx, uint32_t v)
{
    uint32_t a = v & ~0x40000000u;
    uint32_t ua = a | 0x40000000u;     /* uncached alias: read fresh DMA data, do not pollute L1/L2 */
    int k, mc = 0, md = 0, sp = 0;
    uint32_t st = 0, pst = 0;

    if (c->nptr >= YH_PTR_MAX) return;
    if (!yh_is_ptr(v)) return;
    if (a + 1024u > 0x40000000u) return;

    c->ptr[c->nptr].idx = idx;
    c->ptr[c->nptr].target = a;
    for (k = 0; k < YH_PTR_WORDS; k++)
        c->ptr[c->nptr].v[k] = yh_rd32(ua + (uint32_t)k * 4u);

    /* Only run the 384 KB stride detector on high-DRAM image-sized buffers
     * (>= 0x08000000). Low-RAM heap objects get a safe 1 KB stats peek only. */
    if (a >= 0x08000000u && a + 393216u <= 0x40000000u)
    {
        yh_uyvy_stats((const void *)(uintptr_t)ua, 16384u, &mc, &md, &sp);
        st  = yh_uyvy_detect_stride((const void *)(uintptr_t)ua, 393216u, 393216u);
        pst = yh_planar_detect_stride((const uint8_t *)(uintptr_t)ua, 393216u, 393216u);
    }
    else
    {
        yh_uyvy_stats((const void *)(uintptr_t)ua, 1024u, &mc, &md, &sp);
    }
    c->ptr[c->nptr].mc = (uint32_t)mc;
    c->ptr[c->nptr].md = (uint32_t)md;
    c->ptr[c->nptr].sp = (uint32_t)sp;
    c->ptr[c->nptr].stride = st;
    c->ptr[c->nptr].pstride = pst;
    c->ptr[c->nptr].pic = ((st != 0u || pst != 0u) || (mc > 4 && md < 900 && sp > 20)) ? 1u : 0u;
    c->nptr++;
}

void yh_capture(uint32_t path_id, const uint32_t *param, uint32_t tag)
{
    int slot = yh_ncap;
    struct yh_cap *c;
    int i;

    if (slot < 0 || slot >= YH_CAP_MAX) return;
    yh_ncap = slot + 1;
    c = &yh_caps[slot];

    c->seq     = (uint32_t)slot + 1u;
    c->path_id = path_id;
    c->param   = (uint32_t)(uintptr_t)param;
    c->tag     = tag;
    c->cpacr   = yh_cpacr;
    c->ms      = get_ms_clock();
    c->nptr    = 0;

    for (i = 0; i < YH_PARAM_WORDS; i++)
        c->w[i] = yh_rd32((uint32_t)(uintptr_t)&param[i]);

    for (i = 0; i < YH_GL_N; i++)
    {
        int k;
        for (k = 0; k < YH_GL_WORDS; k++)
            c->gl[i][k] = yh_rd32(yh_globals[i].addr + (uint32_t)k * 4u);
    }

    /* Canon passes its buffers as 64-bit IBus addresses. Record those pairs;
     * the generic CPU-pointer scan below must not treat the lo half as a CPU
     * address (that is what made the first dump read the wrong DRAM bank). */
    c->nib = 0;
    {
        static const uint8_t pair_words[] = { 8, 14 };
        unsigned q;
        for (q = 0; q < sizeof pair_words / sizeof pair_words[0]; q++)
        {
            uint8_t w = pair_words[q];
            if (c->w[w] == 0 && c->w[w + 1] == 0) continue;
            if (c->nib >= 4) break;
            c->ib[c->nib].word = w;
            c->ib[c->nib].lo   = c->w[w];
            c->ib[c->nib].hi   = c->w[w + 1];
            c->ib[c->nib].size = 0;
            c->nib++;
        }
    }

    /* param[11] is a CPU pointer to a 16-byte descriptor {buf_lo, buf_hi, size,
     * flags} built by 0xE01A6BF6; read it here (CPU memory, safe) and keep the
     * buffer pair for the menu-side probe. */
    memset(c->p11_desc, 0, sizeof(c->p11_desc));
    if (yh_is_ptr(c->w[11]))
    {
        uint32_t d = (c->w[11] & ~0x40000000u) | 0x40000000u;
        int k;
        for (k = 0; k < 4; k++)
            c->p11_desc[k] = yh_rd32(d + (uint32_t)k * 4u);
        if (c->nib < 4)
        {
            c->ib[c->nib].word = 11;
            c->ib[c->nib].lo   = c->p11_desc[0];
            c->ib[c->nib].hi   = c->p11_desc[1];
            c->ib[c->nib].size = c->p11_desc[2];
            c->nib++;
        }
    }

    /* 0xE01A6E12 only populates param[0..22] (92 bytes); words >= 23 are caller
     * stack frame. Scan only the real struct words, and skip the halves of the
     * 64-bit pairs (8/9, 14/15, 11). */
    for (i = 0; i < 23 && i < YH_PARAM_WORDS && c->nptr < YH_PTR_MAX; i++)
    {
        if (i == 8 || i == 9 || i == 11 || i == 14 || i == 15) continue;
        yh_probe_candidate(c, (uint16_t)i, c->w[i]);
    }

}

/* ------------------------------------------------------------------ */
/* in-place grading (phase 3)                                          */
/* ------------------------------------------------------------------ */

/* Grade the hardware-proven DRAM Ch3 UYVY plane (param[8..9]) in 32-row strips
 * via EDMAC. Uses uncached alias (yh_strip | 0x40000000) for strip access so
 * EDMAC transfers are 100% immune to stale L1/L2 cache lines; noise tile and
 * glow map stay in cached yh_scratch. Returns 0 when graded. */
#include "yh_m2m.h"
extern uint64_t exmem_cpu_to_ibus(const void *cpu);
extern void edmac_memcpy_res_lock(void);
extern void edmac_memcpy_res_unlock(void);
extern uint64_t exmem_cpu_to_ibus(const void *cpu);
extern void yh_kernel_uyvy_strip_glow(const uint8_t *strip, int stride, int w, int sh,
                                      int thresh, uint8_t *glow_rows);
extern void yh_kernel_uyvy_strip_grade(uint8_t *strip, int stride, int w, int sh,
                                       int y0, int total_h, const yh_look *lk,
                                       const uint8_t *tile, const int16_t wtab[256],
                                       const uint8_t *glow, int gw, int gh,
                                       const int hal_tab[256],
                                       int tintY, int tintU, int tintV,
                                       unsigned seed);

/* Direct CPU access to DRAM Ch3 via a parked MEMIF dynamic window (windows
 * 12..15 at 0xD20440B0, verified in platform/R8.150/consts.h and src/exmem.c).
 * Avoids MemToMemE1 / EDMAC completely so LiveViewDrive::DistortMgrState
 * (INT-87h) is never disturbed. */
#define YH_DYNWIN_REGS 0xD20440B0u


/* What does the MMU say about the window range? A cacheable (write-back) mapping
 * would mean our graded bytes sit in cache while Canon's encoder reads DRAM, so
 * the picture would look ungraded at best and memory could be corrupted at
 * worst. Log it once per grade instead of assuming. */
static uint32_t yh_mmu_section_attr(uint32_t va)
{
    uint32_t ttbr = 0, desc = 0;
    __asm__ volatile("mrc p15, 0, %0, c2, c0, 0" : "=r"(ttbr));
    {
        uint32_t base = ttbr & 0xFFFFC000u;
        volatile uint32_t *l1 = (volatile uint32_t *)(uintptr_t)base;
        desc = l1[va >> 20];
    }
    return desc;
}

static volatile uint32_t *yh_dw_reg(uint32_t win, uint32_t idx)
{
    return (volatile uint32_t *)(uintptr_t)(YH_DYNWIN_REGS + 8u * (win - 12u) + 4u * idx);
}

/* MemiArbiter keeps a per-channel allow table (see src/ibus.h): pointing a
 * window at DRAM Ch3 without being registered is exactly what Canon asserts on
 * ("pid is not registered in DRAM-Ch%d"), and an assert inside the shot path is
 * how ERR70 happens. Returns 1 allowed, 0 refused, -1 unknown. */
static int yh_dw_allowed_ch3(void)
{
    /* Only the table itself is consulted: the "arbiter enabled" flag lives at
     * 0x620C on 1.4.0 but the 1.5.0 dynamic-window driver reads 0x621C, so
     * trusting either address is guesswork. If the table has not been filled
     * (first byte 0xFF) the answer is unknown, not a refusal. */
    const uint8_t *table = (const uint8_t *)(uintptr_t)0x6288u;
    if (table[0] == 0xFFu) return -1;
    return table[2u * 253u + 0x15u] == 1u ? 1 : 0;   /* DRAM Ch3, window pid */
}

static int yh_dw_take(uint32_t *win_out, uint32_t *saved_out,
                      uint32_t *base_out, uint32_t *size_out)
{
    uint32_t win;
    uint32_t irq = cli();

    if (yh_dw_allowed_ch3() == 0)
    {
        sei(irq);
        return -2;                                  /* arbiter would assert */
    }
    for (win = 15u; win >= 12u; win--)
    {
        uint32_t target;
        if (win == 13u) continue;      /* Canon's DWindow lives here */
        target = *yh_dw_reg(win, 0u);
        if ((target & 7u) == 1u && (target & 0xFFF00000u) >= 0xC0000000u)
        {
            uint32_t range = *yh_dw_reg(win, 1u);
            uint32_t base = range & 0xFFFF0000u;
            uint32_t sz = ((range & 0xFFFFu) << 16) + 0x10000u - base;
            if (!base || sz < 0x100000u) continue;
            *win_out = win;
            *saved_out = target;
            *base_out = base;
            *size_out = sz;
            sei(irq);
            return 0;
        }
    }
    sei(irq);
    return -1;
}

/* Copy between RAM and DRAM Ch3 through a MEMIF dynamic window.
 *
 * Canon's own code (sensor driver, IBus peek/poke) uses these same windows, so a
 * window left pointing at Ch3 for even a few milliseconds makes Canon read the
 * wrong memory: that is exactly the Prima::SensorDriverState.c:2858 assert that
 * turned into ERR70 (CRASH19/20). Every chunk therefore runs with interrupts
 * off - reprogram, copy, restore the parked target, then re-enable - which is
 * the pattern src/exmem.c uses. Chunks are capped at 32 KB so the longest
 * interrupt-off window is a few hundred microseconds. */
/* 4 KB per chunk keeps the interrupt-off window at a few tens of microseconds
 * even at slow device-memory rates, and 32-byte LDM/STM bursts cut the number of
 * bus transactions per byte by 8 compared with single-word ldr/str. */
#define YH_DW_CHUNK  4096u

/* Copy 32 bytes with one load-multiple / store-multiple pair. Both pointers are
 * word aligned and every chunk is a multiple of 32 except possibly the last. */
static void yh_copy32(uint32_t *dst, const uint32_t *src)
{
    register uint32_t a0 __asm__("r0") = (uint32_t)(uintptr_t)src;
    register uint32_t a1 __asm__("r1") = (uint32_t)(uintptr_t)dst;
    __asm__ volatile(
        "ldmia %0!, {r2-r9}\n\t"
        "stmia %1!, {r2-r9}\n\t"
        : "+r"(a0), "+r"(a1)
        :
        : "r2", "r3", "r4", "r5", "r6", "r7", "r8", "r9", "memory");
}

static void yh_dw_copy(uint32_t win, uint32_t win_base, uint32_t win_size,
                       uint32_t saved, uint8_t *ram, uint32_t ch3_lo,
                       uint32_t bytes, int to_ch3)
{
    while (bytes > 0u)
    {
        uint32_t bus = ch3_lo & ~0xFFFFFu;
        uint32_t off = ch3_lo & 0xFFFFFu;
        uint32_t chunk = win_size - off;
        uint32_t irq;
        uint8_t *wptr;
        uint32_t n32, i;

        if (chunk > YH_DW_CHUNK) chunk = YH_DW_CHUNK;
        if (chunk > bytes) chunk = bytes;
        chunk &= ~31u;                       /* whole 32-byte bursts */
        if (!chunk)
        {
            /* Fewer than 32 bytes fit before the end of this window: skip to the
             * next 1 MB boundary instead of copying past the mapped range with
             * interrupts off (the old code could write outside the window). */
            uint32_t skip = win_size - off;
            if (skip == 0u || skip > bytes) break;
            ram += skip;
            ch3_lo += skip;
            bytes -= skip;
            continue;
        }

        n32 = chunk >> 5;                    /* number of 32-byte bursts */
        irq = cli();
        *yh_dw_reg(win, 0u) = bus | 3u;      /* point the window at DRAM Ch3 */
        yh_dsb();
        wptr = (uint8_t *)(uintptr_t)(win_base + off);
        if (to_ch3)
        {
            for (i = 0; i < n32; i++)
                yh_copy32((uint32_t *)(wptr + i * 32u), (const uint32_t *)(ram + i * 32u));
            yh_dsb();
        }
        else
        {
            for (i = 0; i < n32; i++)
                yh_copy32((uint32_t *)(ram + i * 32u), (const uint32_t *)(wptr + i * 32u));
        }
        *yh_dw_reg(win, 0u) = saved;         /* hand the window back before IRQs */
        yh_dsb();
        sei(irq);

        ram += chunk;
        ch3_lo += chunk;
        bytes -= chunk;
    }
}

/* Move one strip between DRAM Ch3 and the RAM staging buffer, whichever engine
 * the configuration selects. Returns 0 on success. */
volatile int yh_m2m_last_err;

static int yh_strip_move(uint32_t lo, uint32_t off, uint32_t bytes, int to_ch3,
                         uint32_t dw_win, uint32_t dw_saved, uint32_t dw_base,
                         uint32_t dw_size, uint8_t *ram)
{
    if (yh_copy_m2m)
    {
        uint64_t ch3 = ((uint64_t)3u << 32) | (uint64_t)(lo + off);
        uint64_t ram_ibus = exmem_cpu_to_ibus(ram);
        int rd = yh_rdch, wr = yh_wrch, md = yh_m2m_mode;
        int rc;
        if (!ram_ibus) { yh_m2m_last_err = -99; return -1; }
        /* If configured rd/wr is rejected by MemiArbiter on DRAM Ch3, fall back
         * to wr=6 (known Ch3-allowed) or rd=66 (known Ch3-allowed) rather than
         * silently skipping the whole frame. */
        if (yh_m2m_can_use(rd, wr, md, to_ch3 ? (uint32_t)(ram_ibus >> 32) : 3u,
                           to_ch3 ? 3u : (uint32_t)(ram_ibus >> 32)) != 0)
        {
            if (yh_m2m_can_use(rd, 6, md, to_ch3 ? (uint32_t)(ram_ibus >> 32) : 3u,
                               to_ch3 ? 3u : (uint32_t)(ram_ibus >> 32)) == 0)
                wr = 6;
            else if (yh_m2m_can_use(66, 6, 2, to_ch3 ? (uint32_t)(ram_ibus >> 32) : 3u,
                                    to_ch3 ? 3u : (uint32_t)(ram_ibus >> 32)) == 0)
            { rd = 66; wr = 6; md = 2; }
        }
        if (to_ch3)
        {
            yh_cache_clean((uint32_t)(uintptr_t)ram, bytes);
            rc = yh_m2m_copy(ram_ibus, ch3, bytes, rd, wr, md);
            yh_m2m_last_err = rc;
            return rc;
        }
        rc = yh_m2m_copy(ch3, ram_ibus, bytes, rd, wr, md);
        yh_m2m_last_err = rc;
        if (rc == 0)
            yh_cache_invalidate_dma((uint32_t)(uintptr_t)ram, bytes);
        return rc;
    }
    yh_dw_copy(dw_win, dw_base, dw_size, dw_saved, ram, lo + off, bytes, to_ch3);
    return 0;
}

/* 48 rows = 576 KB: 32 rows left the EDMAC round trip dominating (read_ms 595 on a
 * 2.4 s grade) but 64 rows doubled the RAM held to ~1 MB and the OOM in CRASH65/66
 * appeared right after that change, so this is the compromise. */
#define YH_CH3_STRIP_H 48

/* Every exit after yh_busy is raised must go through YH_OUT: a plain `return`
 * left the flag stuck at 1, which disabled the OFF switch, kept 637 KB allocated in
 * Movie mode and froze the BUSY banner (review round 2, N1). yh_dsb() first, so the
 * buffer accesses are complete before the other core may free them. */
#define YH_OUT(code) do { yh_dsb(); yh_busy = 0; return (code); } while (0)

static int yh_grade_ch3(const uint32_t *param)
{
    uint32_t lo, hi, now, t0;
    uint32_t dw_win = 0, dw_saved = 0, dw_base = 0, dw_size = 0;
    uint8_t *strip_buf, *tile, *glow, *tmp;
    uint8_t *loc_scratch = 0, *loc_strip = 0;
    uint32_t loc_scratch_sz = 0, loc_strip_sz = 0;
    int w, h, stride, gw, gh, y;
    int do_grain, do_hal, tintY = 0, tintU = 0, tintV = 0;
    int16_t wtab[256];
    int hal_tab[256];
    yh_look lk;
    unsigned seed;

    if (!yh_apply_on || !param) return -1;
    if (RECORDING) { yh_apply_rc = -7; return -7; }
    if (!yh_win_on && !yh_copy_m2m) { yh_apply_rc = -9; return -9; }

    /* Publish "in use" BEFORE touching yh_scratch/yh_strip: the shoot task and the
     * film-look path run on the other core and are allowed to disarm+free once it
     * sees !yh_busy, which would hand the hook a freed buffer (review c-1). */
    yh_busy = 1;
    yh_dsb();
    /* Snapshot everything the body needs into locals, once, through the barrier:
     * yh_free_buffers() detaches the globals (sets them to NULL) before waiting for
     * yh_busy, so re-reading yh_scratch/yh_strip later in the body could hand this
     * function NULL and make it write at address 0 (review round 3, R3-1). */
    {
        uint8_t *snap_scratch = yh_scratch;
        uint8_t *snap_strip = yh_strip;
        uint32_t snap_scratch_sz = yh_scratch_sz;
        uint32_t snap_strip_sz = yh_strip_sz;
        if (!snap_scratch || !snap_strip) YH_OUT(-1);
        if (!yh_armed) YH_OUT(-1);
        loc_scratch = snap_scratch;
        loc_strip = snap_strip;
        loc_scratch_sz = snap_scratch_sz;
        loc_strip_sz = snap_strip_sz;
    }

    lo = yh_rd32((uint32_t)(uintptr_t)&param[8]);
    hi = yh_rd32((uint32_t)(uintptr_t)&param[9]);
    if (hi != 0x3u || lo == 0u) { yh_apply_rc = -2; YH_OUT(-2); }

    /* Canon calls SetJpegEncodePath twice per shot (main JPEG + embedded/preview)
     * with the SAME Ch3 buffer ~150 ms apart. Never double-grade the same frame. */
    now = get_ms_clock();
    /* Two SetJpegEncodePath calls per shot arrive ~150 ms apart with the same
     * buffer; a second shot can reuse the same address too, so the window must
     * stay short enough not to swallow it. */
    if (lo == yh_last_ch3_lo && (now - yh_last_ch3_ms) < 400u) YH_OUT(0);

    /* Never blindly assume 6000x4000 (48 MB) on smaller/cropped stills:
     * require explicit verified geometry from config until dynamic param[] decoding lands. */
    if (yh_width < 64 || yh_height < 64) { yh_apply_rc = -3; YH_OUT(-3); }
    w = yh_width;
    h = yh_height;
    stride = (yh_stride >= w * 2) ? yh_stride : (w * 2);
    if ((uint32_t)stride * YH_CH3_STRIP_H > loc_strip_sz) { yh_apply_rc = -5; YH_OUT(-5); }
    if (loc_scratch_sz < yh_uyvy_scratch_size(w, h)) { yh_apply_rc = -5; YH_OUT(-5); }

    yh_uyvy_init(&lk);
    lk.grain = yh_grain;
    lk.hal_amount = yh_hal;
    lk.hal_radius = yh_hal_radius;
    lk.bars = (yh_bars_num > 0 && yh_bars_den > 0) ? 1 : 0;
    lk.bars_num = yh_bars_num;
    lk.bars_den = yh_bars_den;

    do_grain = (lk.grain > 0);
    do_hal = (lk.hal_amount > 0);
    /* Decide BEFORE touching the frame whether halation fits, using the two costs that
     * were measured separately (base = read+write+grain, extra = halation surcharge).
     * The previous version compared the whole previous frame against 3/4 budget, which
     * could lock halation off forever: once a grain-only frame is itself close to the
     * budget, every later frame is skipped too (review c). A probe every few skips keeps
     * the door open, and an estimate is only trusted once both numbers exist. */
    if (do_hal && yh_budget_ms > 0)
    {
        int predicted = (yh_base_ms > 0 && yh_hal_extra_ms > 0)
                            ? yh_base_ms + yh_hal_extra_ms
                            : yh_last_total_ms;
        if (yh_hal_skips_in_row >= YH_HAL_PROBE_AFTER)
        {
            /* probe: let halation through even though the estimate is bad */
            yh_hal_skips_in_row = 0;
        }
        else if (predicted > yh_budget_ms)
        {
            lk.hal_amount = 0;
            do_hal = 0;
            yh_hal_skipped++;
            yh_hal_skips_in_row++;
            yh_arm_log("hal skipped: predict slow", predicted);
        }
    }
    if (!do_grain && !do_hal && !lk.bars) YH_OUT(0);

    if (!yh_copy_m2m)
    {
        if (yh_dw_take(&dw_win, &dw_saved, &dw_base, &dw_size) != 0)
        { yh_apply_rc = -8; YH_OUT(-8); }
    }

    t0 = get_ms_clock();
    yh_ms_read = yh_ms_kernel = yh_ms_write = 0;
    yh_sleeps = 0; yh_sleep_ms = 0;
    if (!yh_copy_m2m)
    {
        yh_win_base = dw_base;
        yh_win_desc = yh_mmu_section_attr(dw_base);
        /* Section descriptor bit[3] = C. If the window is mapped cacheable (normal
         * memory) our stores would sit in L1/L2 while the encoder reads DRAM - the
         * saved JPG would be ungraded and restoring the window could strand dirty
         * lines over someone else's memory. Refuse instead of guessing. */
        if (yh_win_desc & 0x8u)
        {
            yh_apply_rc = -10;
            YH_OUT(-10);
        }
    }
    strip_buf = loc_strip;
    seed = 0x9E37u + yh_applied * 2654435761u;

    tile = loc_scratch;
    gw = (w + YH_BLOCK - 1) / YH_BLOCK;
    gh = (h + YH_BLOCK - 1) / YH_BLOCK;
    glow = tile + (size_t)YH_NOISE_TILE * YH_NOISE_TILE;
    tmp  = glow + (size_t)gw * (size_t)gh;

    if (do_grain)
    {
        /* The tile is seed-independent noise: baking it per frame cost 65536 texels x
         * 5 hashes inside the stills task for nothing. Bake once, then only ox/oy move. */
        if (!yh_tile_baked)
        {
            yh_uyvy_bake_noise(tile, 0x5A5Au);
            yh_tile_baked = 1;
        }
        yh_uyvy_weights(&lk, wtab);
    }

    if (do_hal)
    {
        int i, rad = lk.hal_radius / YH_BLOCK;
        int r = lk.hal_tint[0], g = lk.hal_tint[1], b = lk.hal_tint[2];
        if (rad < 1) rad = 1;
        if (rad > 8) rad = 8;
        tintY = (r * 77 + g * 150 + b * 29) >> 8;
        tintU = ((b - tintY) * 128) / 255;
        tintV = ((r - tintY) * 128) / 255;
        if (tintY < 0) tintY = 0;
        if (tintY > 64) tintY = 64;
        for (i = 0; i < 256; i++) hal_tab[i] = (i * lk.hal_amount) / 100;

        /* Pass 1: build full-frame 1/16 glow map (seamless across strips).
         * Skipped entirely in 1-pass mode: apply_all() builds a local map per strip. */
        uint32_t hal_t0 = get_ms_clock();
        if (do_hal && yh_hal1pass)
        {
            do_hal = 2;                 /* keep halation, but locally in pass 2 */
            yh_hal_pass_ms = 0;
        }
        else
        {
            int limit1 = (yh_strips_max > 0) ? yh_strips_max : 0x7FFFFFFF;
            int idx1 = 0;
            for (y = 0; y < h && idx1 < limit1; y += YH_CH3_STRIP_H, idx1++)
            {
                int sh = (y + YH_CH3_STRIP_H <= h) ? YH_CH3_STRIP_H : (h - y);
                uint32_t sb = (uint32_t)sh * (uint32_t)stride;
                uint32_t tc = get_ms_clock();
                if (yh_strip_move(lo, (uint32_t)y * (uint32_t)stride, sb, 0,
                                  dw_win, dw_saved, dw_base, dw_size, strip_buf) != 0)
                { yh_apply_rc = -11; YH_OUT(-11); }
                yh_ms_read += get_ms_clock() - tc;
                yh_kernel_uyvy_strip_glow(strip_buf, stride, w, sh, lk.hal_thresh,
                                          glow + (size_t)(y >> YH_GLOW_SHIFT) * (size_t)gw);
                if ((idx1 & 7) == 7) msleep(1);   /* let Canon's LV tasks drain */
            }
            yh_uyvy_glow_blur(glow, gw, gh, rad, tmp);
            msleep(1);

            /* Pass 1 costs one full read of the frame. If that alone already ate a large
             * part of the budget, drop halation for this frame instead of adding a second
             * read plus the grade on top of it. */
            {
                uint32_t hal_ms = get_ms_clock() - hal_t0;
                yh_hal_pass_ms = hal_ms;
                if (yh_budget_ms > 0 && hal_ms * 2u > (uint32_t)yh_budget_ms)
                {
                    lk.hal_amount = 0;
                    do_hal = 0;
                    yh_hal_skipped++;
                    yh_arm_log("hal skipped: pass1 slow", (int)hal_ms);
                }
            }
        }
    }

    {
        int strip_idx = 0;
        int limit = (yh_strips_max > 0) ? yh_strips_max : 0x7FFFFFFF;

        for (y = 0; y < h && strip_idx < limit; y += YH_CH3_STRIP_H, strip_idx++)
        {
            int sh = (y + YH_CH3_STRIP_H <= h) ? YH_CH3_STRIP_H : (h - y);
            uint32_t sb = (uint32_t)sh * (uint32_t)stride;
            uint32_t row_lo = lo + (uint32_t)y * (uint32_t)stride;
            uint32_t tc = get_ms_clock();

            if (yh_strip_move(lo, (uint32_t)y * (uint32_t)stride, sb, 0,
                              dw_win, dw_saved, dw_base, dw_size, strip_buf) != 0)
            { yh_apply_rc = -12; YH_OUT(-12); }
            yh_ms_read += get_ms_clock() - tc;

            tc = get_ms_clock();
            if (yh_neon_use && !do_hal && lk.grain > 0 && lk.grain_cell == 2)
            {
                /* Opt-in NEON grain (luma only, bit-identical rule). Halation stays
                 * scalar for now so the two paths cannot disagree inside one frame. */
                {
                    /* Same amplitude formula as yh_uyvy_weights(): amp = ((g*62/100)*2/7)*13/3 */
                    int a = (lk.grain * 62) / 100;
                    a = (a * 2) / 7;
                    a = (a * 13) / 3;
                    yh_neon_grain_cell2(strip_buf, stride, w, sh, y, tile, a, seed);
                }
            }
            else if (do_hal == 2)
            {
                /* One-pass: local glow per strip, no full-frame map or second read. */
                yh_kernel_uyvy_strip_apply_all(strip_buf, stride, w, sh, y, h, &lk,
                                               tile, wtab, glow, tmp, seed);
            }
            else
            {
                yh_kernel_uyvy_strip_grade(strip_buf, stride, w, sh, y, h, &lk,
                                           tile, wtab, do_hal ? glow : NULL, gw, gh,
                                           hal_tab, tintY, tintU, tintV, seed);
            }
            yh_ms_kernel += get_ms_clock() - tc;

            tc = get_ms_clock();
            if (yh_strip_move(lo, (uint32_t)y * (uint32_t)stride, sb, 1,
                              dw_win, dw_saved, dw_base, dw_size, strip_buf) != 0)
            { yh_apply_rc = -13; YH_OUT(-13); }
            (void)row_lo;
            yh_ms_write += get_ms_clock() - tc;
            /* Yield often enough for LiveView to drain, but not so often that the
             * tick rounding eats the budget: every 4 strips for a 1 ms tick, every 8
             * when one msleep(1) already costs >= 5 ms. */
            {
                int every = (yh_sleep_tick_ms >= 5) ? 8 : 4;
                if ((strip_idx & (every - 1)) == (every - 1))
                {
                    uint32_t ts = get_ms_clock();
                    msleep(1);
                    yh_sleep_ms += get_ms_clock() - ts;
                    yh_sleeps++;
                }
            }
            if (yh_budget_ms > 0 && (int)(get_ms_clock() - t0) > yh_budget_ms)
            {
                yh_budget_hits++;
                yh_arm_log("grade budget exceeded", (int)(get_ms_clock() - t0));
                break;
            }
        }
    }

    if (!yh_copy_m2m)
    {
        *yh_dw_reg(dw_win, 0u) = dw_saved;
        yh_dsb();
    }

    yh_dsb();
    yh_busy = 0;
    yh_apply_ms = get_ms_clock() - t0;
    yh_last_total_ms = (int)yh_apply_ms;
    /* Separate the two costs so the next frame can decide properly: a grain-only frame
     * gives the base, a halation frame gives base + surcharge. */
    if (do_hal == 2 || (do_hal && lk.hal_amount > 0))
    {
        if (yh_base_ms > 0 && yh_last_total_ms > yh_base_ms)
            yh_hal_extra_ms = yh_last_total_ms - yh_base_ms;
        yh_hal_skips_in_row = 0;
    }
    else
    {
        yh_base_ms = yh_last_total_ms;
        if (yh_hal_extra_ms > 0 && yh_hal_extra_ms < yh_base_ms / 4)
            yh_hal_extra_ms = 0;          /* stale/absurd estimate: require a new probe */
    }
    yh_apply_rc = 0;
    yh_apply_addr = lo;
    yh_applied++;
    yh_last_ch3_lo = lo;
    yh_last_ch3_ms = get_ms_clock();
    return 0;
}

/* Grade the YUV plane in place. Runs in Canon's develop task, so it must not
 * allocate, must not do file I/O, and must never write past the geometry the
 * caller configured. Returns 0 when the frame was graded. */
int yh_try_apply(const uint32_t *param)
{
    yh_look lk;
    uint32_t addr;
    int stride, w, h;
    uint32_t bytes;
    unsigned seed;

    if (!yh_apply_on || !yh_scratch || !param) return -1;
    /* Default R8 path: if no explicit CPU address/offset is set and param[9]==3,
     * grade the proven DRAM Ch3 UYVY plane via striped EDMAC. */
    if (yh_ptr_ofs < 0 && yh_yaddr == 0 && yh_rd32((uint32_t)(uintptr_t)&param[9]) == 0x3u)
    {
        yh_apply_seen++;
        return yh_grade_ch3(param);
    }
    /* grading a pointer that was auto-guessed from the param block is the one
     * way to paint the wrong buffer; require an explicit opt-in (review F9) */
    if (yh_ptr_ofs == -2 && !yh_apply_auto_on) { yh_apply_rc = -3; return -3; }

    yh_apply_seen++;

    if (yh_ptr_ofs == 110)
    {
        uint32_t p11 = yh_rd32((uint32_t)(uintptr_t)&param[11]);
        addr = yh_is_ptr(p11) ? (yh_rd32((p11 & ~0x40000000u) | 0x40000000u) & ~0x40000000u) : 0u;
    }
    else if (yh_ptr_ofs >= 0)
        addr = yh_rd32((uint32_t)(uintptr_t)&param[yh_ptr_ofs / 4]) & ~0x40000000u;
    else
        addr = (uint32_t)yh_yaddr;
    if (!addr || !yh_is_ptr(addr)) { yh_apply_rc = -2; return -2; }

    if (RECORDING) { yh_apply_rc = -7; return -7; }   /* never mid-video */

    w = yh_width;
    h = yh_height;
    stride = yh_stride;
    if (w < 64 || h < 64 || stride <= 0)
    {
        /* Geometry not configured: detect the stride from the content, then take
         * the frame height from the known still sizes for that stride. A bounded
         * probe of a 48 MB frame cannot tell us the height, and guessing it from
         * the probe is how the end of the frame gets overrun. */
        const uint32_t probe = 8u << 20;

        if (yh_fmt == YH_FMT_UYVY)
        {
            uint32_t st = yh_uyvy_detect_stride((const void *)(uintptr_t)addr, probe, probe);
            if (!st) { yh_apply_rc = -3; return -3; }
            stride = (int)st;
            w = stride / 2;
            if (h < 64)
            {
                h = yh_uyvy_plane_height(st);
                if (h < 64) { yh_apply_rc = -3; return -3; }
            }
        }
        else
        {
            uint32_t st = yh_planar_detect_stride((const uint8_t *)(uintptr_t)addr, probe, probe);
            if (!st) { yh_apply_rc = -3; return -3; }
            w = (int)st;
            stride = (int)st;                       /* planar: stride == width */
            if (h < 64)
            {
                h = yh_planar_plane_height(st);
                if (h < 64) { yh_apply_rc = -3; return -3; }
            }
        }
        if (w < 64 || h < 64) { yh_apply_rc = -3; return -3; }
    }
    /* A configured stride of 0 means "derive it": packed needs 2*width, planar
     * one byte per pixel. */
    if (stride <= 0) stride = (yh_fmt == YH_FMT_UYVY) ? w * 2 : w;
    /* Geometry was given but contradicts itself: refuse rather than silently
     * overriding what the operator configured. Packed UYVY needs two bytes per
     * pixel, a planar luma plane one. */
    if (stride < (yh_fmt == YH_FMT_UYVY ? w * 2 : w)) { yh_apply_rc = -4; return -4; }

    bytes = (uint32_t)stride * (uint32_t)h;
    if (yh_scratch_sz < yh_uyvy_scratch_size(w, h)) { yh_apply_rc = -5; return -5; }

    yh_uyvy_init(&lk);
    lk.grain = yh_grain;
    lk.hal_amount = yh_hal;
    lk.hal_radius = yh_hal_radius;
    lk.bars = (yh_bars_num > 0 && yh_bars_den > 0) ? 1 : 0;
    lk.bars_num = yh_bars_num;
    lk.bars_den = yh_bars_den;

    seed = 0x9E37u + yh_applied * 2654435761u;

    {
        uint32_t t0 = get_ms_clock();
        int rc;

        /* The ISP wrote this frame through DMA; drop any stale clean lines so
         * the grade works on the new picture, not on last shot's copy. */
        yh_cache_clean_invalidate(addr, bytes);

        if (yh_fmt == YH_FMT_UYVY)
        {
            /* Refuse to touch anything that does not look like a picture: this is
             * what stops a wrong pointer from being painted. */
            if (!yh_uyvy_is_picture((const void *)(uintptr_t)addr, bytes))
            { yh_apply_rc = -6; return -6; }
            rc = yh_kernel_uyvy_apply((uint8_t *)(uintptr_t)addr, stride, w, h, &lk,
                                      yh_scratch, yh_scratch_sz, seed);
        }
        else
        {
            yh_plane pl;
            int ch = (yh_fmt == YH_FMT_NV12) ? (h >> 1) : h;

            memset(&pl, 0, sizeof pl);
            pl.fmt = yh_fmt;
            pl.y = (uint8_t *)(uintptr_t)addr;
            pl.y_stride = stride;
            pl.uv = pl.y + (size_t)stride * (size_t)h;
            pl.uv_stride = stride;
            pl.w = w;
            pl.h = h;
            pl.bytes = (uint32_t)((size_t)stride * (size_t)h +
                                  (size_t)stride * (size_t)ch);

            if (!yh_planar_is_picture(&pl, pl.bytes)) { yh_apply_rc = -6; return -6; }
            rc = yh_kernel_planar_apply(&pl, &lk, yh_scratch, yh_scratch_sz, seed);
            bytes = pl.bytes;
        }

        yh_apply_ms = get_ms_clock() - t0;
        yh_apply_rc = rc;
        if (rc == 0)
        {
            yh_applied++;
            yh_apply_addr = addr;
            /* The hardware encoder reads through its own mapping; make sure the
             * CPU writes are visible to it. */
            yh_cache_clean(addr, bytes);      /* L1 + L2 (see note above) */
        }
        return rc;
    }
}

/* ------------------------------------------------------------------ */
/* hook handler                                                        */
/* ------------------------------------------------------------------ */

/* Entered through the patch: r0/r1/r2 and the caller's LR are intact, so this
 * behaves exactly like the original function with a wrapper around it. */

/* ------------------------------------------------------------------ */
/* test pattern (proves which buffer reaches the saved JPEG)           */
/* ------------------------------------------------------------------ */

#define YH_TP_X      64
#define YH_TP_Y      64
#define YH_TP_SIZE   128

void yh_paint_test_pattern(void)
{
    uint32_t base, stride;
    int x, y;

    if (!yh_tp_on || !yh_tp_addr) return;
    if (RECORDING) return;

    base = (uint32_t)yh_tp_addr;
    if (base < 0x00008000u || base >= 0x40000000u) return;
    if ((base & 1u) != 0u) return;

    stride = (yh_stride > 0) ? (uint32_t)yh_stride : 12000u;
    if (stride < 2u || stride > 16384u) return;
    if ((uint64_t)stride * (YH_TP_Y + YH_TP_SIZE) > 0x03000000u) return;

    /* uncached alias: the encoder's DMA must see these bytes immediately */
    {
        volatile uint8_t *p = (volatile uint8_t *)(uintptr_t)(base | 0x40000000u);
        for (y = YH_TP_Y; y < YH_TP_Y + YH_TP_SIZE; y++)
        {
            volatile uint8_t *row = p + (size_t)y * stride;
            int top = (y < YH_TP_Y + YH_TP_SIZE / 2);
            for (x = YH_TP_X; x < YH_TP_X + YH_TP_SIZE; x += 2)
            {
                volatile uint8_t *px = row + (size_t)x * 2u;
                px[0] = top ? 128 : 90;                    /* U */
                px[1] = top ? 235 : 120;                   /* Y0 */
                px[2] = top ? 128 : 170;                   /* V */
                px[3] = top ? 235 : 120;                   /* Y1 */
            }
        }
        yh_dsb();
    }
}


int yh_entry(uint32_t path_id, const uint32_t *param, const char *tag)
{
    int slot = -1;
    int rc;

    yh_calls++;
    yh_seen_pid = path_id;
    yh_seen_tag = (uint32_t)(uintptr_t)tag;

    if (!yh_paused && param != NULL && path_id == 0u &&
        (uint32_t)(uintptr_t)tag == YH_TAG_SET)
    {
        int before = yh_ncap;
        yh_capture(path_id, param, (uint32_t)(uintptr_t)tag);
        if (yh_ncap == before + 1) slot = before;
    }

    if (!yh_paused && param != NULL && path_id == 0u &&
        (uint32_t)(uintptr_t)tag == YH_TAG_SET)
    {
        (void)yh_try_apply(param);
    }

    if (!yh_paused && param != NULL && path_id == 0u &&
        (uint32_t)(uintptr_t)tag == YH_TAG_SET)
    {
        yh_paint_test_pattern();
    }

    /* Replay the stolen 8 bytes from RAM, then continue at 0xE0172814. r0-r3
     * and the flags are untouched by the trampoline, so the `bne.n` there sees
     * the flags of `movs r5, r1` exactly as it would without the hook. */
    rc = ((yh_set_jpeg_fn)(uintptr_t)(void *)((uintptr_t)yh_cur_tramp | 1u))(path_id, param, tag);

    /* Canon fills some of these fields itself inside SetJpegEncodePath; keeping
     * the post-call values in the same record makes that visible without a
     * second capture slot (this is what identifies the buffer pointer). */
    if (slot >= 0 && slot < YH_CAP_MAX)
    {
        int i;
        for (i = 0; i < YH_PARAM_WORDS; i++)
            yh_caps[slot].w_after[i] = yh_rd32((uint32_t)(uintptr_t)&param[i]);
    }
    return rc;
}



/* ------------------------------------------------------------------ */
/* arm / disarm                                                        */
/* ------------------------------------------------------------------ */

void yh_build_tramp(void)
{
    uint16_t *h = (uint16_t *)(void *)yh_tramp;

    h[0] = 0xB5F8;      /* push {r3, r4, r5, r6, r7, lr}   */
    h[1] = 0x000D;      /* movs r5, r1                     */
    h[2] = 0x4616;      /* mov  r6, r2                     */
    h[3] = 0x4604;      /* mov  r4, r0                     */
    h[4] = 0xF8DF;      /* ldr.w pc, [pc, #0]              */
    h[5] = 0xF000;
    yh_tramp[3] = (uint32_t)YH_RESUME | 1u;   /* resume in Thumb state */

    yh_cache_clean((uint32_t)(uintptr_t)yh_tramp, sizeof(yh_tramp));
    icache_invalidate((uint32_t)(uintptr_t)yh_tramp, sizeof(yh_tramp));
    yh_isb();
}

int yh_tramp_ok(void)
{
    uint16_t *h = (uint16_t *)(void *)yh_tramp;
    return h[0] == 0xB5F8 && h[1] == 0x000D && h[2] == 0x4616 && h[3] == 0x4604 &&
           h[4] == 0xF8DF && h[5] == 0xF000 && yh_tramp[3] == ((uint32_t)YH_RESUME | 1u);
}

/* ------------------------------------------------------------------ */
/* trampoline self-test (safe: never reaches Canon's function body)    */
/* ------------------------------------------------------------------ */

/* The real trampoline continues at 0xE0172814, i.e. inside Canon. To prove the
 * mechanics (Thumb entry, the four replayed instructions, the PC-relative
 * literal, the stack balance and the flags left by `movs r5, r1`) without ever
 * running Canon's body, a second trampoline resumes at this 4-instruction stub:
 *
 *   0xD001  beq.n  +2         ; Z==1 (arg1 == 0) -> skip to the r0=1 store
 *   0x2002  movs   r0, #2     ; arg1 != 0  (Z==0 path)
 *   0xE000  b.n    +0         ; skip the r0=1 store
 *   0x2001  movs   r0, #1     ; arg1 == 0  (Z==1 path)
 *   0xBDF8  pop    {r3,r4,r5,r6,r7,pc}   ; undo the stolen push, return
 *
 * So the stub returns 1 when the stolen `movs r5, r1` saw 0 and 2 when it saw
 * non-zero. Getting both answers proves the flags survived the trampoline, which
 * is exactly what the `bne.n` at 0xE0172814 depends on. */
static uint32_t yh_test_tramp[4] __attribute__((aligned(8)));
static uint32_t yh_test_resume[4] __attribute__((aligned(8)));

static inline uint32_t yh_sp(void)
{
    uint32_t v;
    __asm__ volatile("mov %0, sp" : "=r"(v));
    return v;
}

void yh_build_test_tramp(void)
{
    uint16_t *h = (uint16_t *)(void *)yh_test_tramp;
    uint16_t *s = (uint16_t *)(void *)yh_test_resume;

    h[0] = 0xB5F8; h[1] = 0x000D; h[2] = 0x4616; h[3] = 0x4604;   /* stolen bytes */
    h[4] = 0xF8DF; h[5] = 0xF000;                                 /* ldr.w pc,[pc,#0] */
    yh_test_tramp[3] = (uint32_t)(uintptr_t)yh_test_resume | 1u;

    /* Offsets are from the address of each instruction + 4 (Thumb PC bias) and
     * counted in halfwords, which is why the beq needs imm8=1 to reach s[3]. */
    s[0] = 0xD001;   /* beq.n -> s[3] */
    s[1] = 0x2002;   /* movs r0,#2   */
    s[2] = 0xE000;   /* b.n   -> s[4] */
    s[3] = 0x2001;   /* movs r0,#1   */
    s[4] = 0xBDF8;   /* pop {r3,r4,r5,r6,r7,pc} */


    yh_cache_clean((uint32_t)(uintptr_t)yh_test_tramp, sizeof(yh_test_tramp));
    icache_invalidate((uint32_t)(uintptr_t)yh_test_tramp, sizeof(yh_test_tramp));
    yh_cache_clean((uint32_t)(uintptr_t)yh_test_resume, sizeof(yh_test_resume));
    icache_invalidate((uint32_t)(uintptr_t)yh_test_resume, sizeof(yh_test_resume));
    yh_isb();
}

int yh_test_call(uint32_t path_id, uint32_t second, uint32_t third)
{
    return ((yh_set_jpeg_fn)(uintptr_t)(void *)((uintptr_t)yh_test_tramp | 1u))
           (path_id, (const uint32_t *)(uintptr_t)second, (const char *)(uintptr_t)third);
}

/* Returns 0 when the mechanics are correct, or a negative error code. */
int yh_selftest(void)
{
    uint32_t sp0, sp1;
    int with_zero, with_nonzero;

    yh_build_test_tramp();

    sp0 = yh_sp();
    with_zero = yh_test_call(0xAAAA0001u, 0u, 0xCCCC0003u);
    sp1 = yh_sp();

    if (sp0 != sp1)          return -10;   /* stack imbalance: cannot be safe */
    if (with_zero != 1)      return -11;   /* flags from `movs r5, r1` lost    */

    with_nonzero = yh_test_call(0xAAAA0001u, 1u, 0xCCCC0003u);
    if (with_nonzero != 2)   return -12;   /* not even the Z==0 path works    */
    if (yh_sp() != sp0)      return -13;

    return 0;
}


void yh_testhook_build(void)
{
    uint16_t *h = (uint16_t *)(void *)yh_ttramp;

    h[0] = 0xB40F;            /* push {r0, r1, r2, r3}                       */
    h[1] = 0xE92D;            /* stmdb sp!, {r4-r9, sl, fp, lr}  (32-bit)    */
    h[2] = 0x4FF0;
    h[3] = 0x468A;            /* mov sl, r1                                  */
    h[4] = 0xF8DF;            /* ldr.w pc, [pc, #0]                          */
    h[5] = 0xF000;
    yh_ttramp[3] = (uint32_t)YH_TEST_RESUME | 1u;

    yh_cache_clean((uint32_t)(uintptr_t)yh_ttramp, sizeof(yh_ttramp));
    icache_invalidate((uint32_t)(uintptr_t)yh_ttramp, sizeof(yh_ttramp));
    yh_isb();
}

/* Patch the logging site, call it three times through the hook, unpatch, and
 * report. This is the only test that runs Canon's real body through the
 * trampoline; if it returns, the mechanism works end to end. */
int yh_testhook_run(int *ret0, int *ret1, int *ret2, int *cap_ok)
{
    struct function_hook_patch fp;
    struct patch pt;
    static uint8_t mem[16];
    int rc, rc_res, rc_unpatch;
    unsigned calls_before = yh_calls;
    typedef int (*yh_log_fn)(int, int, const char *);
    yh_log_fn fn;

    *ret0 = *ret1 = *ret2 = 0;
    *cap_ok = 0;

    if (memcmp((const void *)YH_TEST_ADDR, yh_test_orig, sizeof(yh_test_orig)) != 0)
    {
        return -1;
    }

    yh_testhook_build();
    yh_cur_tramp = yh_ttramp;

    memset(&fp, 0, sizeof(fp));
    memset(&pt, 0, sizeof(pt));
    memset(mem, 0, sizeof(mem));
    fp.patch_addr = (uint32_t)YH_TEST_ADDR;
    memcpy(fp.orig_content, yh_test_orig, sizeof(yh_test_orig));
    fp.target_function_addr = (uint32_t)(uintptr_t)&yh_entry;
    fp.description = "yuvhook live-fire logging site";

    if (convert_f_patch_to_patch(&fp, &pt, mem) != 0)
    {
        yh_cur_tramp = yh_tramp;
        return -2;
    }
    (void)0;
    pt.keep_rom_memtype = 1;

    rc_res = mmu_reserve_pages_for_patches(&pt, 1u);
    rc = apply_patches(&pt, 1u);
    if (rc_res < 0) rc = rc ? rc : rc_res;   /* report the reservation failure too */
    if (rc != E_PATCH_OK)
    {
        yh_cur_tramp = yh_tramp;
        return -3;
    }

    /* Call Canon's function *through the patch*: r0 = 0x93 (the tag Canon uses),
     * r1 = 1, r2 = a literal message. The handler sees path_id 0x93, so it only
     * counts the call and replays the prologue. */
    fn = (yh_log_fn)(uintptr_t)(YH_TEST_ADDR | 1u);
    *ret0 = fn(0x93, 1, "yuvhook live test 1");
    *ret1 = fn(0x93, 1, "yuvhook live test 2");
    *ret2 = fn(0x93, 1, "yuvhook live test 3");

    /* One call with the shape of the real JPEG site: r0 = 0 (path id), r1 = a
     * param struct, r2 = the tag Canon passes. The handler then takes the capture
     * branch (40 words, pointer peeks, RAM tables) *inside a hooked Canon call*,
     * which is as close to the real situation as it gets without a frame. */
    {
        static uint32_t cap_param[YH_PARAM_WORDS];
        int ci;
        int before = yh_ncap;
        for (ci = 0; ci < YH_PARAM_WORDS; ci++) cap_param[ci] = 0xC0DE0000u + (uint32_t)ci;
        cap_param[4] = (uint32_t)(uintptr_t)yh_st_frame;
        fn(0, (int)(uintptr_t)cap_param, (const char *)(uintptr_t)YH_TAG_SET);
        *cap_ok = (yh_ncap == before + 1);
    }

    rc_unpatch = unpatch_memory((uintptr_t)YH_TEST_ADDR);
    yh_cur_tramp = yh_tramp;

    /* success = four calls went through the handler (three log calls plus the
     * real-shape one), the capture happened, and the bytes came back */
    if (rc_unpatch != E_PATCH_OK) return -4;
    if (yh_calls != calls_before + 4u) return -5;
    if (memcmp((const void *)YH_TEST_ADDR, yh_test_orig, sizeof(yh_test_orig)) != 0) return -6;
    return 0;
}

MENU_SELECT_FUNC(yh_sel_testhook)
{
    int r0 = 0, r1 = 0, r2 = 0, r3 = 0, rc;
    FILE *f;
    (void)priv; (void)delta;

    rc = yh_testhook_run(&r0, &r1, &r2, &r3);

    f = FIO_CreateFile("ML/LOGS/YUVHOOK_TESTHOOK.LOG");
    if (f)
    {
        char b[200];
        int n = snprintf(b, sizeof(b),
                         "yuvhook: live-fire testhook rc=%d calls=%d ret=%d,%d,%d capture=%s "
                         "restored=%08X %08X (orig 0FB42DE9 4F468A46)\n",
                         rc, (int)yh_calls, r0, r1, r2, r3 ? "ok" : "MISSING",
                         (unsigned)yh_rd32(YH_TEST_ADDR), (unsigned)yh_rd32(YH_TEST_ADDR + 4u));
        FIO_WriteFile(f, b, n);
        FIO_CloseFile(f);
    }
    NotifyBox(5000, "testhook rc=%d calls=%d ret=%d,%d,%d", rc, (int)yh_calls, r0, r1, r2);
}

/* Arm-stage breadcrumbs.
 *
 * The first hardware attempt crashed during arming and left no trace at all,
 * because arm() only wrote a file when the boot self-test was on. Every stage
 * now rewrites ML/LOGS/YUVHOOK_ARM.LOG, so whatever the last line says is where
 * the camera died. Also refuses to patch while LiveView is streaming: that is
 * the state the crash happened in, and nothing about the stills hook needs it.
 */
/* Pending-free / movie-release state owned by hooks. */
uint8_t *yh_pending_scratch;
uint8_t *yh_pending_strip;
volatile int yh_movie_release_req;


void yh_release_pending(void)
{
    uint8_t *s = 0, *t = 0;
    uint32_t fl;
    /* Take and clear under cli(): this runs from the shoot task and from the menu
     * task, and "check, free, then clear" let the second caller free the same block
     * (review round 5, a.1). */
    fl = cli();
    if (!yh_busy)
    {
        s = yh_pending_scratch; t = yh_pending_strip;
        yh_pending_scratch = 0; yh_pending_strip = 0;
    }
    sei(fl);
    if (s) free(s);
    if (t) free(t);
}

void yh_free_buffers(void)
{
    uint8_t *scratch, *strip_alloc;
    uint32_t fl;
    int i;

    /* Anything parked by a previous timeout can be released now if the hook is idle. */
    yh_release_pending();

    /* Detach atomically under cli(), then wait: the hook snapshots globals under
     * barrier and bails out if NULL, while callers disarm before calling us so we
     * must not clear yh_armed here and hide an unpatched hook from yh_disarm(). */
    fl = cli();
    scratch = yh_scratch;
    strip_alloc = yh_strip_alloc;
    yh_scratch = 0; yh_scratch_sz = 0;
    yh_strip = 0; yh_strip_alloc = 0; yh_strip_sz = 0;
    sei(fl);
    yh_dsb();

    if (!scratch && !strip_alloc) return;

    for (i = 0; i < 200 && yh_busy; i++) msleep(1);
    if (yh_busy)
    {
        int leak_s = 0, leak_t = 0;
        /* Park the pointers instead of dropping them: dropping them meant the next
         * arm malloc'd another 637 KB and Photo<->Movie cycles walked straight back
         * into the CRASH41/42 OOM (review round 3, R3-2). */
        yh_arm_log("free parked: busy", (int)yh_busy);
        /* Never drop an older park on the floor: if one is still there and the hook is
         * busy, the new buffers are logged and leaked rather than losing both. */
        fl = cli();
        if (scratch)
        {
            if (!yh_pending_scratch) yh_pending_scratch = scratch;
            else leak_s = 1;
        }
        if (strip_alloc)
        {
            if (!yh_pending_strip) yh_pending_strip = strip_alloc;
            else leak_t = 1;
        }
        sei(fl);
        if (leak_s) yh_arm_log("park full: scratch leaked", 0);
        if (leak_t) yh_arm_log("park full: strip leaked", 0);
        return;
    }
    if (scratch) free(scratch);
    if (strip_alloc) free(strip_alloc);
}

int yh_disarm(void);


unsigned int yh_seconds_cbr(unsigned int ctx)
{
    (void)ctx;
    /* Defer unpatch/free out of CBR_SECONDS_CLOCK into yh_shoot_cbr (shoot_task). */
    if (is_movie_mode() && !RECORDING)
        yh_movie_release_req = 1;
    return 0;
}

unsigned int yh_shoot_cbr(unsigned int ctx)
{
    static int boot_armed = 0;
    static int busy_drawn = 0;
    static int ticks = 0;
    (void)ctx;
    if (yh_movie_release_req && !yh_busy && !RECORDING)
    {
        yh_movie_release_req = 0;
        yh_release_pending();
        if (is_movie_mode() && (yh_armed || yh_scratch || yh_strip_alloc))
        {
            if (yh_armed) yh_disarm();
            yh_free_buffers();
        }
    }

    /* Auto-arm safely after boot (in shoot_task, never inside MODULE_INIT).
     * Never hold 637 KB of stills scratch/strip buffers in Movie mode (caused
     * System::Memory.c:278 OOM in CRASH41/42 when ogate allocated MMU/RAM). */
    yh_release_pending();

    if (is_movie_mode())
    {
        /* Buffer state, not yh_armed: a disarm that came from the menu or from the
         * selftest leaves armed=0 with 637 KB still allocated, which is exactly the
         * CRASH41/42 OOM (review round 5, a.2). */
        if ((yh_armed || yh_scratch || yh_strip_alloc || yh_pending_scratch ||
             yh_pending_strip) && !yh_busy)
        {
            if (yh_armed) yh_disarm();
            yh_free_buffers();
            boot_armed = 0;
        }
        return 0;
    }
    if (!boot_armed && yh_autoarm && yh_apply_on && !yh_armed && !RECORDING &&
        get_ms_clock() > 5000 && *(volatile uint32_t *)(uintptr_t)0x00016D1Cu != 9u)
    {
        boot_armed = 1;
        yh_arm("arm(boot)");
    }

    if (yh_busy && !busy_drawn)
    {
        bmp_printf(FONT_LARGE, 60, 40, "GRAIN + HALATION...");
        busy_drawn = 1;
    }
    else if (!yh_busy && busy_drawn)
    {
        bmp_printf(FONT_LARGE, 60, 40, "                    ");
        busy_drawn = 0;
    }

    if (++ticks < 20) return 0;              /* ~2 s poll: the bridge file is tiny,
                                              * and 500 ms FIO in LV is needless churn */
    ticks = 0;

    yh_arm_log_flush();
    yh_read_film_look();
    if (yh_armed && !RECORDING)
        yh_auto_flush();
    return 0;
}

int yh_arm(const char *why)
{
    int rc, rc_res;

    /* Refuse while a parked buffer still exists (the hook may be finishing a grade):
     * allocating a second 637 KB set is what made the peak 2x and could park again
     * with nowhere to store the pointers (review round 5, a.3). The shoot CBR retries. */
    if (yh_pending_scratch || yh_pending_strip)
    {
        if (yh_busy) { yh_arm_log("arm deferred: pending busy", 0); return -7; }
        yh_release_pending();
    }
    if (is_movie_mode())
    {
        yh_arm_log("arm refused: movie mode", -8);
        return -8;
    }
    char b[128];

    if (yh_armed) return 0;
    yh_arm_log_reset();
    yh_arm_log("enter", 0);

    /* The hook is only for the stills JPEG path. Patching while LiveView is
     * streaming is exactly what crashed the first hardware attempt, and arming
     * with the preview running has no benefit. */
    if (lv && !yh_arm_lv)
    {
        yh_arm_log("refused: liveview on (set yuvhook.armlv=1 to force)", -5);
        NotifyBox(5000, "yuvhook: LiveView is on\nplayback (>) or set armlv=1");
        return -5;
    }
    if (lv) yh_arm_log("arming with liveview on (armlv=1)", 0);
    if (RECORDING)
    {
        yh_arm_log("refused: recording", -6);
        NotifyBox(4000, "yuvhook: stop recording first");
        return -6;
    }
    yh_cpacr = yh_cp15_cpacr();

    /* Refuse unless the bytes are exactly the function we analysed. A different
     * firmware or an earlier patch would otherwise be executed as garbage. */
    if (memcmp((const void *)YH_HOOK_ADDR, yh_orig, sizeof(yh_orig)) != 0)
    {
        snprintf(b, sizeof(b), "yuvhook: bytes @%08X are %08X %08X, expected F8B50D00 16460446",
                 (unsigned)YH_HOOK_ADDR, (unsigned)yh_rd32(YH_HOOK_ADDR),
                 (unsigned)yh_rd32(YH_HOOK_ADDR + 4u));
        NotifyBox(5000, "%s", b);
        yh_arm_log("refused: hook bytes differ", -1);
        return -1;
    }
    yh_arm_log("bytes ok", 0);

    /* The execution self-test is what crashed the body (it swaps SP and runs
     * built Thumb code inside a task); it is opt-in now. The trampoline bytes
     * are still checked below, and the live-fire menu action is the hardware
     * proof of the mechanism. */
    yh_selftest_rc = 0;
    if (yh_arm_test)
    {
        yh_arm_log("pre selftest", 0);
        yh_selftest_rc = yh_arm_test ? yh_selftest() : 0;
        if (yh_selftest_rc != 0)
        {
            NotifyBox(5000, "yuvhook: selftest failed rc=%d - NOT arming", (int)yh_selftest_rc);
            yh_arm_log("selftest failed", (int)yh_selftest_rc);
            return -2;
        }
        yh_arm_log("selftest ok", 0);
    }
    else
    {
        yh_arm_log("selftest skipped (armtest=0)", 0);
    }

    yh_build_tramp();
    if (!yh_tramp_ok())
    {
        NotifyBox(4000, "yuvhook: trampoline build failed");
        yh_arm_log("trampoline build failed", -3);
        return -3;
    }
    yh_arm_log("trampoline ok", 0);

    memset(&yh_fpatch, 0, sizeof(yh_fpatch));
    memset(&yh_patch, 0, sizeof(yh_patch));
    memset(yh_hook_mem, 0, sizeof(yh_hook_mem));

    yh_fpatch.patch_addr = (uint32_t)YH_HOOK_ADDR;
    memcpy(yh_fpatch.orig_content, yh_orig, sizeof(yh_orig));
    yh_fpatch.target_function_addr = (uint32_t)(uintptr_t)&yh_entry;
    yh_fpatch.description = "yuvhook SetJpegEncodePath";

    if (convert_f_patch_to_patch(&yh_fpatch, &yh_patch, yh_hook_mem) != 0)
    {
        NotifyBox(4000, "yuvhook: convert_f_patch_to_patch failed");
        yh_arm_log("convert failed", -3);
        return -3;
    }
    yh_arm_log("convert ok", 0);
    yh_patch.keep_rom_memtype = 1;   /* ROM page: keep the flash attributes */

    /* Allocate buffers BEFORE patching ROM so Canon can never enter yh_entry
     * with NULL buffers or partially-armed state. */
    yh_release_pending();
    if (!yh_scratch)
    {
        uint32_t need = yh_uyvy_scratch_size(6000, 4000);
        yh_scratch = malloc(need);
        yh_scratch_sz = yh_scratch ? need : 0;
    }
    if (!yh_strip)
    {
        uint32_t need = 12000u * YH_CH3_STRIP_H;
        yh_strip_alloc = malloc(need + 64u);
        yh_strip = yh_strip_alloc
            ? (uint8_t *)(((uintptr_t)yh_strip_alloc + 31u) & ~(uintptr_t)31u) : 0;
        yh_strip_sz = yh_strip ? need : 0;
        if (yh_strip) yh_cache_clean_invalidate((uint32_t)(uintptr_t)yh_strip, need);
    }
    if (!yh_scratch || !yh_strip)
    {
        yh_arm_log("arm failed: oom", -9);
        yh_free_buffers();
        return -9;
    }

    yh_arm_log("pre mmu_reserve", 0);
    rc_res = mmu_reserve_pages_for_patches(&yh_patch, 1u);
    yh_arm_log("post mmu_reserve", rc_res);
    if (rc_res < 0)
    {
        yh_log_mem("mmu_reserve failed", rc_res, -4);
        yh_arm_log("mmu_reserve failed", rc_res);
        yh_free_buffers();
        return -4;
    }
    yh_arm_log("pre apply_patches", 0);
    rc = apply_patches(&yh_patch, 1u);
    yh_arm_log("post apply_patches", rc);

    if (rc != E_PATCH_OK)
    {
        yh_log_mem(why, rc_res, rc);
        yh_free_buffers();
        return -4;
    }

    yh_arm_log("m2m_init", yh_m2m_init());
    yh_arm_log("m2m_67_7_m0", yh_m2m_can_use(67, 7, 0, 3u, 1u));
    yh_arm_log("m2m_67_6_m0", yh_m2m_can_use(67, 6, 0, 3u, 1u));
    yh_arm_log("m2m_66_6_m2", yh_m2m_can_use(66, 6, 2, 3u, 1u));

    /* NEON is opt-in and must be proven usable before a single vector instruction runs. */
    yh_neon_use = 0;
    if (yh_neon_on)
    {
        uint32_t np[4] = { 0, 0, 0, 0 };
        int prc = yh_neon_probe(np);
        yh_neon_use = (prc == 1 && yh_neon_ready()) ? 1 : 0;
        {
            char nb[96];
            snprintf(nb, sizeof(nb), "neon probe rc=%d cpacr=%08X mvfr0=%08X mvfr1=%08X use=%d",
                     prc, (unsigned)np[0], (unsigned)np[2], (unsigned)np[3], (int)yh_neon_use);
            yh_arm_log(nb, prc);
        }
    }
    else
    {
        yh_neon_disable();
    }

    /* Measure what one msleep(1) really costs before deciding the yield interval. */
    {
        uint32_t ts = get_ms_clock();
        msleep(1);
        yh_sleep_tick_ms = (int)(get_ms_clock() - ts);
        if (yh_sleep_tick_ms < 1) yh_sleep_tick_ms = 1;
        yh_arm_log("msleep(1) tick ms", yh_sleep_tick_ms);
    }

    yh_armed = 1;
    yh_tile_baked = 0;               /* scratch may be new memory */
    yh_base_ms = 0; yh_hal_extra_ms = 0; yh_hal_skips_in_row = 0; yh_last_total_ms = 0;
    yh_arm_log("ARMED", 0);
    yh_ncap = 0;
    yh_calls = 0;
    yh_log_mem(why, rc_res, rc);
    return 0;
}

int yh_disarm(void)
{
    int rc;
    if (!yh_armed) return 0;
    rc = unpatch_memory((uintptr_t)YH_HOOK_ADDR);
    yh_armed = 0;
    NotifyBox(4000, "yuvhook: disarm rc=%d bytes=%08X %08X", rc,
              (unsigned)yh_rd32(YH_HOOK_ADDR), (unsigned)yh_rd32(YH_HOOK_ADDR + 4u));
    return rc;
}


/* ------------------------------------------------------------------ */
/* menu-side buffer probe                                              */
/* ------------------------------------------------------------------ */

/* IBus (lo,hi) -> CPU address for this body's memory map, or 0 when the
 * channel has no CPU window (DRAM Ch3).  See CRX_OUTPUT_ADDR_R8.md:
 *   ch1:  bus 0x0..0x3FFFFFFF  == CPU 0x0..0x3FFFFFFF
 *   ch2:  bus 0x0..0x1FFFFFFF  == CPU 0x20000000..0x3FFFFFFF
 *   ch3:  IBus only, reachable through exmem_dram3_read32()
 */
uint32_t yh_ibus_cpu(uint32_t lo, uint32_t hi)
{
    if (hi == 0x1u) return (lo < 0x40000000u) ? lo : 0u;
    if (hi == 0x2u) return (lo < 0x20000000u) ? (lo + 0x20000000u) : 0u;
    return 0u;                                  /* ch3 and anything else */
}


extern uint32_t exmem_dram3_read32(uint64_t ibus);

/* Read `words` 32-bit words from an IBus address into buf using the only access
 * path that exists for that channel. Returns 0 on success. */
int yh_ibus_read(uint32_t lo, uint32_t hi, uint32_t *buf, int words)
{
    uint32_t cpu = yh_ibus_cpu(lo, hi);
    int k;

    if (cpu)
    {
        uint32_t ua = cpu | 0x40000000u;
        for (k = 0; k < words; k++) buf[k] = yh_rd32(ua + (uint32_t)k * 4u);
        return 0;
    }
    if (hi == 0x3u)
    {
        /* Deliberately NOT via exmem_dram3_alloc(): that asks RscMgr to hand the
         * DRAM3 areas over to us, and when Canon's LiveView pipeline needs one of
         * them back the lens-distortion stage dies (DistortMgrState.c:765,
         * INT-87h). Ch3 sampling is no longer needed - the encoder input buffer
         * is already identified - so report it as unreadable instead. */
        return -1;
    }
    return -1;
}

