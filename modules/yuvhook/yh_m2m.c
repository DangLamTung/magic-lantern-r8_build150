/** yh_m2m — minimal Engine::MemoryToMemoryEsub1 driver with selectable channels.
 *
 * The in-shutter grade has to move 48 MB from DRAM Ch3 into RAM and back, and the
 * body gives only two ways to do that:
 *   - MEMIF dynamic window: the CPU copies through device memory, measured at a
 *     few tens of MB/s, so a full frame takes seconds and starves Canon's
 *     LiveView pipeline (DistortMgrState / SensorDriverState asserts).
 *   - EDMAC: hardware copies at 1.75-2.06 GB/s in transfer mode 2 (measured by ML
 *     on this body), i.e. tens of milliseconds per frame.
 *
 * ML's own edmac-memcpy-dx.c drives the same engine, but it hard-codes the channel
 * pair rd 66 -> wr 6, and rd 66 is exactly what Canon's Prima::MemoryToMemory path 0
 * uses (rd 66 -> wr 9, see 0xE0D9C224 and the header of edmac-memcpy-dx.c). Setting
 * up Esub1 on a channel Canon is using replaces its completion callback, so Canon's
 * memory-to-memory state machine never completes and the camera asserts a few
 * seconds later - the crash pattern in analysis/YUVHOOK_CRASH_REVIEW.md.
 *
 * This file exposes the same transfer with the channel pair and transfer mode
 * passed in at call time, so a channel pair Canon does not use can be tried
 * without rebuilding the core: Esub1 accepts read 55..67 and write 1..18, and the
 * ROM's channel table (EDMAC_DX_CHANNEL_TABLE) says which modes each one supports.
 */
#include <dryos.h>
#include <stdio.h>
#include <stdint.h>

#include "yh_m2m.h"

/* Engine::MemoryToMemoryEsub1.c */
extern void MemToMemE1_SetupEDMAC(const uint32_t channels[2]);
extern void MemToMemE1_RegisterCBR(void (*cbr)(void *), void *arg);
extern void MemToMemE1_ResetCBR(void);
extern void MemToMemE1_SetAddress(const struct yh_m2m_addr *addr);
extern void MemToMemE1_SetSize(const struct yh_m2m_size *size);
extern void MemToMemE1_Start(void);
extern void MemToMemE1_Stop(void);
extern void MemToMemE1_Term(void);

/* Engine::PwrMng.c - sub-chip list, terminated by any value >= 11 */
extern void PwrMng_WakeSubChips(const int32_t *list);
extern void PwrMng_SuspendSubChips(const int32_t *list);

/* EDMAC channel table: 0x14 bytes per channel {base, base2, slot, pid, flags} */
#define YH_EDMAC_TABLE   0xE1C038D8u
#define YH_EDMAC_COUNT   0x6Fu

static uint32_t yh_edmac_word(uint32_t ch, uint32_t off)
{
    if (ch >= YH_EDMAC_COUNT) return 0;
    return *(volatile uint32_t *)(uintptr_t)(YH_EDMAC_TABLE + ch * 0x14u + off);
}

/* flags bit 10/9/8 = transfer mode 1/2/3 supported; mode 0 always */
static int yh_m2m_mode_ok(uint32_t ch, uint32_t mode)
{
    if (mode == 0) return 1;
    if (mode > 3) return 0;
    return (int)((yh_edmac_word(ch, 0x10u) >> (11u - mode)) & 1u);
}

static int yh_m2m_pid(uint32_t ch)
{
    return (int)yh_edmac_word(ch, 0x0Cu);
}

/* MemiArbiter allow table: 253 bytes per DRAM channel, byte[pid] == 1 = allowed.
 * Returns 1 allowed, 0 refused, -1 unknown (table not filled). */
static int yh_m2m_arb_ok(int pid, uint32_t dram_ch)
{
    const uint8_t *table = (const uint8_t *)(uintptr_t)0x6288u;
    if (pid < 0 || pid > 252 || dram_ch < 1u || dram_ch > 3u) return -1;
    if (table[0] == 0xFFu) return -1;
    return table[(dram_ch - 1u) * 253u + (uint32_t)pid] == 1u ? 1 : 0;
}

static const int32_t yh_m2m_subchips[] = { 1, 9, -1 };

static struct semaphore *yh_m2m_mutex;
static struct semaphore *yh_m2m_done;
static volatile int      yh_m2m_finished;
static int               yh_m2m_power_refs;

int yh_m2m_init(void)
{
    if (!yh_m2m_mutex)
    {
        yh_m2m_mutex = create_named_semaphore("yh_m2m_mutex", SEM_CREATE_UNLOCKED);
        yh_m2m_done  = create_named_semaphore("yh_m2m_done", SEM_CREATE_LOCKED);
    }
    return yh_m2m_mutex && yh_m2m_done ? 0 : -1;
}

/* Interrupt context (hardware combiner completed both channels). */
static void yh_m2m_cbr(void *arg)
{
    yh_m2m_finished = 1;
    give_semaphore(yh_m2m_done);
}

int yh_m2m_can_use(int rd_ch, int wr_ch, int mode, uint32_t src_dram, uint32_t dst_dram)
{
    if (rd_ch < 55 || rd_ch > 67 || wr_ch < 1 || wr_ch > 18) return -2;
    if (!yh_m2m_mode_ok((uint32_t)rd_ch, (uint32_t)mode) ||
        !yh_m2m_mode_ok((uint32_t)wr_ch, (uint32_t)mode))
        return -3;
    if (yh_m2m_arb_ok(yh_m2m_pid((uint32_t)rd_ch), src_dram) == 0) return -4;
    if (yh_m2m_arb_ok(yh_m2m_pid((uint32_t)wr_ch), dst_dram) == 0) return -4;
    return 0;
}

int yh_m2m_copy(uint64_t src_ibus, uint64_t dst_ibus, uint32_t bytes,
                int rd_ch, int wr_ch, int mode)
{
    uint32_t channels[2];
    struct yh_m2m_addr addr;
    struct yh_edmac_info si, di;
    struct yh_m2m_size size;
    uint32_t line;
    uint32_t rows;
    int timeout;

    if (yh_m2m_init() != 0) return -1;
    if (bytes == 0 || (bytes & 0x1Fu)) return -1;
    if (rd_ch < 55 || rd_ch > 67 || wr_ch < 1 || wr_ch > 18) return -2;
    if (!yh_m2m_mode_ok((uint32_t)rd_ch, (uint32_t)mode) ||
        !yh_m2m_mode_ok((uint32_t)wr_ch, (uint32_t)mode))
    {
        return -3;
    }
    /* Refuse anything the ROM would assert on. */
    if (yh_m2m_arb_ok(yh_m2m_pid((uint32_t)rd_ch), (uint32_t)(src_ibus >> 32)) == 0) return -4;
    if (yh_m2m_arb_ok(yh_m2m_pid((uint32_t)wr_ch), (uint32_t)(dst_ibus >> 32)) == 0) return -4;

    /* One transfer = one row of `line` bytes, `rows` of them. Both pitches equal,
     * so the engine walks the buffer as a plain contiguous block. */
    line = 0x8000u;
    while (line > 32u && ((bytes % line) || (bytes / line) > 65535u)) line >>= 1;
    if ((bytes % line) || (bytes / line) > 65535u) return -1;
    rows = bytes / line;

    take_semaphore(yh_m2m_mutex, 0);
    if (yh_m2m_power_refs++ == 0)
    {
        PwrMng_WakeSubChips(yh_m2m_subchips);
    }

    __builtin_memset(&si, 0, sizeof si);
    __builtin_memset(&di, 0, sizeof di);
    si.xb = line;  si.yb = rows - 1u;
    di.xb = line;  di.yb = rows - 1u;

    addr.src = src_ibus;
    addr.dst = dst_ibus;
    size.src = &si;
    size.dst = &di;
    size.mode = (uint32_t)mode;
    channels[0] = (uint32_t)rd_ch;
    channels[1] = (uint32_t)wr_ch;

    yh_m2m_finished = 0;

    MemToMemE1_SetupEDMAC(channels);
    MemToMemE1_RegisterCBR(yh_m2m_cbr, NULL);
    MemToMemE1_SetAddress(&addr);
    MemToMemE1_SetSize(&size);
    MemToMemE1_Start();

    timeout = take_semaphore(yh_m2m_done, 200 + (bytes >> 18));

    MemToMemE1_Stop();
    MemToMemE1_ResetCBR();
    MemToMemE1_Term();

    if (timeout && yh_m2m_finished)
    {
        take_semaphore(yh_m2m_done, 10);   /* completion raced the timeout */
    }
    if (--yh_m2m_power_refs == 0)
    {
        PwrMng_SuspendSubChips(yh_m2m_subchips);
    }
    give_semaphore(yh_m2m_mutex);

    return (timeout || !yh_m2m_finished) ? -5 : 0;
}
