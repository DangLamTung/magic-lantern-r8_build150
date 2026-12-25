/* C-Log 3 1D tone table locator & delayed CBR scan (read-only). */
#include "ogprobe_internal.h"

/* ============ C-Log 3 1D tone table locator (read-only) =====================
 *
 * analysis/CLOG3_LUT_APPLY.md (Round 4 §4, Round 11 §1) found a second LUT layer
 * next to the 25^3 colour cube: `0xE0840C5C(1, ptr, channel)` loops **512 times**,
 * each iteration calling `0xE08405AC(ptr + i*4)`.
 *
 * 0xE08405AC is now disassembled and it is just a packer:
 *      ldrb r2,[r0,#1]; ldrb r1,[r0,#0]; ldrb r3,[r0,#2]; ldrb r0,[r0,#3]
 *      orr  r1,r1,r2<<8; orr r1,r1,r3<<16; orr r0,r1,r0<<24
 * i.e. 4 consecutive BYTES -> one 32-bit register word. With 512 iterations that
 * is 512 x 4 = **2048 bytes = 2048 one-byte LUT entries**, streamed into the
 * hardware tone register (3 calls = one per channel, same table).
 *
 * So the thing to look for is a 2048-byte monotonic 8-bit ramp, not a 512 x 4
 * table. Read-only: only reads ROM/RAM, yields between windows.
 */
#define TONE_BYTES  2048

static int tone_table_like(uint32_t addr)
{
    uint32_t i;
    int prev = -1, lo = 255, hi = 0, steps = 0;

    /* Fast reject BEFORE the 2048-byte walk. Most of RAM is zero, and an
     * all-zero window is "monotonic", so without this every offset costs a full
     * 2048-byte scan and the probe takes forever. */
    {
        uint8_t f = *(volatile uint8_t *)(uintptr_t)addr;
        uint8_t l = *(volatile uint8_t *)(uintptr_t)(addr + TONE_BYTES - 1);
        if (f > 4 || l < 250) return 0;
    }

    for (i = 0; i < TONE_BYTES; i++)
    {
        uint8_t v = *(volatile uint8_t *)(uintptr_t)(addr + i);
        if (v < prev) return 0;
        if (prev >= 0 && v - prev > 2) return 0;   /* smooth: <=2 per step */
        if (prev >= 0 && v != prev) steps++;
        prev = v;
        if (v < lo) lo = v;
        if (v > hi) hi = v;
    }
    if (lo > 2 || hi < 250) return 0;
    /* an 8-bit ramp has at most 255 steps; a table that jumps by 2 all the way
     * would have ~125 */
    return steps >= 200;
}

void ogp_clog_tone_scan_run(void *priv, int delta)
{
    struct { uint32_t lo, hi; const char *name; } win[] = {
        { 0xE0000000u, 0xE1200000u, "ROM code/tables A" },
        { 0xE1200000u, 0xE1C00000u, "ROM tables B" },
        { 0xE1C00000u, 0xE2400000u, "ROM tables C" },
        { 0x00010000u, 0x00200000u, "low RAM"      },
        /* Canon keeps its DDL/heap objects in these regions; the port already
         * touches them (exmem/DRAM windows), so they are mapped on real bodies. */
        { 0x01000000u, 0x02000000u, "DDL RAM 0x01" },
        { 0x26000000u, 0x27000000u, "DDL RAM 0x26" },
        { 0x44000000u, 0x45000000u, "DRAM RAM 0x44" },
    };
    char b[200];
    int found = 0;
    unsigned w;

    (void)priv; (void)delta;
    ogp_log("==== CLog 1D tone table scan  t=%d ms ====", (int)get_ms_clock());
    ogp_log("looking for a %d-byte monotonic 8-bit ramp (4 entries per 32-bit word)", TONE_BYTES);

    for (w = 0; w < COUNT(win); w++)
    {
        uint32_t a;
        int hits = 0;
        ogp_log("window %s: 0x%08X..0x%08X", win[w].name,
           (unsigned)win[w].lo, (unsigned)win[w].hi);
        for (a = win[w].lo; a + TONE_BYTES < win[w].hi; a += 1)
        {
            if (tone_table_like(a))
            {
                snprintf(b, sizeof(b), "  HIT 0x%08X first8=%02X%02X%02X%02X%02X%02X%02X%02X last4=%02X%02X%02X%02X",
                         (unsigned)a,
                         (unsigned)*(volatile uint8_t *)(uintptr_t)(a + 0),
                         (unsigned)*(volatile uint8_t *)(uintptr_t)(a + 1),
                         (unsigned)*(volatile uint8_t *)(uintptr_t)(a + 2),
                         (unsigned)*(volatile uint8_t *)(uintptr_t)(a + 3),
                         (unsigned)*(volatile uint8_t *)(uintptr_t)(a + 4),
                         (unsigned)*(volatile uint8_t *)(uintptr_t)(a + 5),
                         (unsigned)*(volatile uint8_t *)(uintptr_t)(a + 6),
                         (unsigned)*(volatile uint8_t *)(uintptr_t)(a + 7),
                         (unsigned)*(volatile uint8_t *)(uintptr_t)(a + TONE_BYTES - 4),
                         (unsigned)*(volatile uint8_t *)(uintptr_t)(a + TONE_BYTES - 3),
                         (unsigned)*(volatile uint8_t *)(uintptr_t)(a + TONE_BYTES - 2),
                         (unsigned)*(volatile uint8_t *)(uintptr_t)(a + TONE_BYTES - 1));
                ogp_log(b);
                found++;
                if (++hits >= 6) { ogp_log("  (stopping this window at 6 hits)"); break; }
            }
        }
        ogp_log("  %s: %d hit(s)", win[w].name, hits);
        msleep(20);
    }

    ogp_log("RESULT: %d candidate table(s)", found);
    ogp_log("==== end tone scan ====");
    ogp_flush();
    NotifyBox(5000, "CLog tone scan: %d candidate(s)\nML/LOGS/OGPROBE.LOG", found);
}

/* --- delayed tone scan ---------------------------------------------------
 *
 * The .RUN hook fires from MODULE_INIT, i.e. long before Canon's develop path
 * has built its per-session LUTs - that is why scanning there found nothing in
 * RAM (see analysis/CLOG2_ON_R8.md section 13). This handler fires the scan once
 * the GUI has been running for a while instead, so the tables exist by then.
 *
 * No task_create() in MODULE_INIT (port rule): a property handler is used.
 */
static int tone_scan_armed = 0;
static int tone_scan_wait = 0;
static int tone_scan_done = 0;

static void ogp_clog_tone_scan_arm(void)
{
    tone_scan_armed = 1;
    tone_scan_wait = 12;      /* seconds after arming */
    tone_scan_done = 0;
    ogp_log("tone scan armed; will run ~12 s from now");
    ogp_flush();
}

/* Seconds-clock callback (ogate uses the same CBR_SECONDS_CLOCK pattern).
 * A PROP_HANDLER was tried first but GUI_STATE stops firing once the camera
 * settles, so the trigger never came. */
unsigned int ogp_tone_scan_cbr(unsigned int ctx)
{
    (void)ctx;
    /* Never run 86 MB scan / FIO inside CBR_SECONDS_CLOCK; trigger from menu only. */
    return 0;
}

