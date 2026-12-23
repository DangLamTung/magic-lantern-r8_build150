/** og6k - wide 10-bit MP4 with Canon's own movie path (EOS R8, FW 1.5.0)
 *
 * EXPERIMENT. Full description, evidence and test plan: docs/OG6K_NATIVE_MP4.md
 *
 * Canon reads 6000x3374 pixels for 16:9 4K and scales them to 3840x2160 in the
 * develop stage. This module keeps that sensor readout and changes what follows:
 *
 *     develop 6000x3374 (1:1) -> PostDevelop crop W x H -> HEVC -> MP4
 *
 * W x H is 5952x2176, or a narrower size that shows which stage fails.
 *
 * All values live in og6k_tables.h, generated from the ROM by gen_tables.py.
 * This file only applies and removes them, all or nothing:
 *
 *   ROM words    one apply_patches() call, which checks every stock word
 *   ROM records  copied to RAM, edited there, and selected by six literals
 *   RAM words    written through ram_set(), which remembers the old value
 *
 * Everything happens in the og6k task, and only while LiveView is off (Canon
 * MENU or playback) and nothing is recording. The setting is not saved.
 */

#include <module.h>
#include <dryos.h>
#include <menu.h>
#include <bmp.h>
#include <config.h>
#include <patch.h>
#include <property.h>
#include <propvalues.h>
#include <stdio.h>
#include <string.h>
#include <fio-ml.h>

extern int mmu_reserve_pages_for_patches(const struct patch *patches, uint32_t count);
extern void dcache_clean(uint32_t addr, uint32_t size);
extern void dcache_clean_multicore(uint32_t addr, uint32_t size);
extern int raw_lv_is_enabled(void);
extern void fake_simple_button(int bgmt_code);
extern int gui_menu_shown(void);

struct og6k_word { uint32_t addr, stock, val; };
struct og6k_lit { uint32_t addr, stock; int table; uint32_t offset; };
enum { OG6K_DEV, OG6K_MD, OG6K_PATH, OG6K_POST, OG6K_CROP, OG6K_TABLES };

#define WORDS(t) t, COUNT(t)
struct og6k_size {
    uint32_t w, h;
    uint32_t e01_size, e01_count;           /* YUV slots */
    uint32_t post_ofs;                      /* first row << 16 | first column of the crop */
    const struct og6k_word *rom;    int roms;
    const struct og6k_word *path;   int paths;
    const struct og6k_word *post;   int posts;
    const struct og6k_word *crop;   int crops;
    const struct og6k_word *win;    int wins;
};

#include "og6k_tables.h"

static int want;                            /* menu: 0 = off, else og6k_sizes[want - 1] */
static int active;                          /* same, for what is in place */
static const struct og6k_size *sz = &og6k_sizes[0];

/* ---------------------------------------------------------------- log */

static char logbuf[4096];
static int loglen;
static int log_lost;

/* RAM only; log_flush() writes it. */
#define LOG(fmt, ...) do { \
    if ((int)sizeof(logbuf) - loglen > 200) \
        loglen += snprintf(logbuf + loglen, 200, "%d ms: " fmt "\n", \
                           (int)get_ms_clock(), ## __VA_ARGS__); \
    else \
        log_lost++; \
} while (0)

static int safe_point(void)
{
#ifdef OG6K_SELFTEST
    return 1;       /* the QEMU boot reports LiveView as on */
#endif
    return !RECORDING && !lv;
}

static void log_flush(void)
{
    FILE *f;

    if (!loglen || RECORDING)
        return;
    if (log_lost)
        loglen += snprintf(logbuf + loglen, 60, "(%d lines lost)\n", log_lost);
    f = FIO_CreateFileOrAppend("ML/LOGS/OG6K.LOG");
    if (f)
    {
        FIO_WriteFile(f, logbuf, loglen);
        FIO_CloseFile(f);
    }
    loglen = 0;
    log_lost = 0;
}

/* ---------------------------------------------------------------- RAM words */

static uint32_t rd32(uint32_t a) { return *(volatile uint32_t *)a; }

static int is_ram(uint32_t p)
{
    return p >= 0x10000 && p < 0x20000000 && !(p & 3);
}

static void clean(uint32_t addr, uint32_t size)
{
    dcache_clean(addr, size);
    dcache_clean_multicore(addr, size);
}

static struct og6k_word ram[96];    /* every RAM word that was changed */
static int ram_n;

static int ram_set(uint32_t addr, uint32_t stock, uint32_t val)
{
    int i;

    if (rd32(addr) == val)
        return 0;
    if (rd32(addr) != stock)
        return -1;
    for (i = 0; i < ram_n && ram[i].addr != addr; i++);
    if (i == COUNT(ram))
        return -1;
    if (i == ram_n)
        ram[ram_n++] = (struct og6k_word) { addr, stock, val };
    *(volatile uint32_t *)addr = val;
    clean(addr, 4);
    return 0;
}

static void ram_restore(void)
{
    while (ram_n > 0)
    {
        struct og6k_word *w = &ram[--ram_n];
        if (rd32(w->addr) != w->val)
            continue;               /* Canon has rebuilt it meanwhile */
        *(volatile uint32_t *)w->addr = w->stock;
        clean(w->addr, 4);
    }
}

/* ---------------------------------------------------------------- LiveView RAM */

/* MemoryNavigator: ten maps, 16-byte entries {region, offset, size, count}.
 * Entry 0 is the develop output, entry 1 the YUV picture. The 4K movie map is
 * m7. Fewer, larger slots replace three stock ones; both regions stay in bounds
 * (checked in gen_tables.py), and no other entry has to move. */
#define MNAV_PTR    0x000088BC
#define MNAV_MOVIE  6
static const uint16_t mnav_map[] = {
    0x02A8, 0x0578, 0x0848, 0x0B18, 0x0DE8, 0x10B8, 0x1388, 0x1658, 0x1928, 0x1BF8,
};

static int entry_is(uint32_t e, uint32_t region, uint32_t ofs, uint32_t size, uint32_t count)
{
    return rd32(e) == region && rd32(e + 4) == ofs && rd32(e + 8) == size && rd32(e + 12) == count;
}

/* 1 if the 4K movie map has the new slot sizes. */
static int mnav_ready(void)
{
    uint32_t m = rd32(MNAV_PTR), e = m + mnav_map[MNAV_MOVIE];
    return is_ram(m) && entry_is(e, 3, 0, OG6K_E00_SIZE, 2) && entry_is(e + 16, 4, 0, sz->e01_size, sz->e01_count);
}

/* Changes every map with the stock layout. 0 if that includes the 4K movie map. */
static int mnav_apply(void)
{
    uint32_t m = rd32(MNAV_PTR);
    int i;

    if (!is_ram(m))
        return -1;
    for (i = 0; i < COUNT(mnav_map); i++)
    {
        uint32_t e0 = m + mnav_map[i], e1 = e0 + 16, e12 = e0 + 0x120;

        if (entry_is(e0, 3, 0, 0x02A70000, 3) && entry_is(e1, 4, 0, 0x00CC0000, 3)
            && entry_is(e12, 4, 0x02640000, 0x0138A980, 2))
        {
            if (ram_set(e0 + 8, 0x02A70000, OG6K_E00_SIZE) || ram_set(e0 + 12, 3, 2)
                || ram_set(e1 + 8, 0x00CC0000, sz->e01_size) || ram_set(e1 + 12, 3, sz->e01_count))
                return -1;
        }
    }
    return mnav_ready() ? 0 : -1;
}

/* Canon rewrites these {width, height} pairs whenever a movie mode is set up. */
static const uint32_t live_size[] = { 0x23604, 0x23634, 0x2363C, 0x23644, 0x2364C };

static int live_apply(void)
{
    int i, bad = 0;

    for (i = 0; i < COUNT(live_size); i++)
    {
        uint32_t a = live_size[i];
        if (rd32(a) == 3840 && rd32(a + 4) == 2160)
            bad |= ram_set(a, 3840, sz->w) | ram_set(a + 4, 2160, sz->h);
        else if (rd32(a) != sz->w || rd32(a + 4) != sz->h)
            bad = -1;
    }
    return bad;
}

/* ---------------------------------------------------------------- ROM records */

static const struct { uint32_t src, len; } table[OG6K_TABLES] = {
    [OG6K_DEV]  = { 0xE22C3E80, 32 * 0x57C },
    [OG6K_MD]   = { 0xE22D9D30, 0x1428 },
    [OG6K_PATH] = { 0xE1042D58, 85 * 0x190 },
    [OG6K_POST] = { 0xE22658C4, 0x110 },
    [OG6K_CROP] = { 0xE2263444, 0xA0 },
};
static uint32_t copy[OG6K_TABLES];
static uint32_t post_ofs[3] = { 0x00010000, 0, 0 };     /* zoom 1.0, y:x */

/* PostDevelop record pointers used while Digital IS is off. */
static const struct { uint32_t addr, stock; } post_ptr[] = {
    { 0x3D1C4, 0xE22636C4 }, { 0x3D1C8, 0xE22637D4 }, { 0x3D1CC, 0xE22638E4 }, { 0x3D1D4, 0xE22656A4 },
};

static int copy_tables(void)
{
    const struct { uint32_t at; const struct og6k_word *w; int n; } edit[OG6K_TABLES] = {
        [OG6K_DEV]  = { 19 * 0x57C, WORDS(og6k_dev) },
        [OG6K_MD]   = { 0x30, WORDS(og6k_md) },
        [OG6K_PATH] = { 0, sz->path, sz->paths },
        [OG6K_POST] = { 0, sz->post, sz->posts },
        [OG6K_CROP] = { 0, sz->crop, sz->crops },
    };
    int t, i;

    for (t = 0; t < OG6K_TABLES; t++)
    {
        /* Kept after OFF: Canon may still hold a pointer into it. */
        if (!copy[t])
            copy[t] = (uint32_t)malloc(table[t].len);
        if (!copy[t])
        {
            LOG("no memory for table %d (%d bytes)", t, table[t].len);
            return -1;
        }
        memcpy((void *)copy[t], (void *)table[t].src, table[t].len);
        for (i = 0; i < edit[t].n; i++)
        {
            uint32_t *w = (uint32_t *)(copy[t] + edit[t].at + edit[t].w[i].addr);
            if (*w != edit[t].w[i].stock)
            {
                LOG("table %d +%x: %x is not stock", t, edit[t].w[i].addr, *w);
                return -1;
            }
            *w = edit[t].w[i].val;
        }
    }
    post_ofs[1] = sz->post_ofs;
    ((uint32_t *)copy[OG6K_POST])[0xB0 / 4] = copy[OG6K_CROP];
    ((uint32_t *)copy[OG6K_POST])[0xB4 / 4] = (uint32_t)post_ofs;
    ((uint32_t *)copy[OG6K_POST])[0xB8 / 4] = (uint32_t)post_ofs;
    for (t = 0; t < OG6K_TABLES; t++)
        clean(copy[t], table[t].len);
    clean((uint32_t)post_ofs, sizeof(post_ofs));
    return 0;
}

/* ---------------------------------------------------------------- ROM words */

#define ROM_WORDS (sz->roms + COUNT(og6k_lits))
#define MERGE_GAP 0x100         /* words this close, in one page, share a patch */

static uint32_t rom_addr[32];   /* patches in place, for removal */
static int rom_n;

/* The two tables are sorted by address; visit them as one sorted list. */
static struct og6k_word next_word(int *a, int *b)
{
    if (*b == COUNT(og6k_lits)
        || (*a < sz->roms && sz->rom[*a].addr < og6k_lits[*b].addr))
        return sz->rom[(*a)++];

    const struct og6k_lit *l = &og6k_lits[(*b)++];
    return (struct og6k_word) { l->addr, l->stock, copy[l->table] + l->offset };
}

static int rom_apply(void)
{
    struct patch *p = malloc(COUNT(rom_addr) * sizeof(*p));
    uint8_t *bytes = malloc(8192), *end = bytes;    /* old + new bytes of merged patches */
    int a = 0, b = 0, n = 0, i, err = -1;

    if (!p || !bytes)
        goto out;
    memset(p, 0, COUNT(rom_addr) * sizeof(*p));

    for (i = 0; i < ROM_WORDS; i++)
    {
        struct og6k_word w = next_word(&a, &b);
        struct patch *q = n ? &p[n - 1] : NULL;
        uint32_t ofs = q ? w.addr - (uint32_t)q->addr : 0;

        if (rd32(w.addr) != w.stock)
        {
            LOG("ROM %x is %x, not stock (other module active?)", w.addr, rd32(w.addr));
            goto out;
        }
        if (!q || ofs - q->size >= MERGE_GAP || (w.addr ^ (uint32_t)q->addr) >> 16)
        {
            if (n == COUNT(rom_addr))
                goto out;
            q = &p[n++];
            q->addr = (uint8_t *)w.addr;
            q->keep_rom_memtype = 1;
            q->description = "og6k";
            ofs = 0;
        }
        q->size = ofs + 4;
    }

    a = b = 0;
    for (i = 0; i < n; i++)
    {
        uint32_t base = (uint32_t)p[i].addr;
        uint8_t *old = end, *new = end + p[i].size;

        end = new + p[i].size;
        if (end > bytes + 8192)
            goto out;
        memcpy(old, p[i].addr, p[i].size);
        memcpy(new, p[i].addr, p[i].size);
        while (a + b < ROM_WORDS)
        {
            int a0 = a, b0 = b;
            struct og6k_word w = next_word(&a, &b);
            if (w.addr >= base + p[i].size)
            {
                a = a0;
                b = b0;
                break;
            }
            memcpy(new + (w.addr - base), &w.val, 4);
        }
        if (p[i].size == 4)
        {
            memcpy(&p[i].old_value, old, 4);
            memcpy(&p[i].new_value, new, 4);
        }
        else
        {
            p[i].old_values = old;
            p[i].new_values = new;
        }
    }

    err = mmu_reserve_pages_for_patches(p, n);
    if (err)
        LOG("no MMU pages: %d", err);
    else if ((err = apply_patches(p, n)))
        LOG("apply_patches: %d", err);
    else
        for (rom_n = 0; rom_n < n; rom_n++)
            rom_addr[rom_n] = (uint32_t)p[rom_n].addr;
out:
    free(bytes);
    free(p);
    return err;
}

/* Returns the number of patches that could not be removed. */
static int rom_restore(void)
{
    int i, left = 0;

    for (i = 0; i < rom_n; i++)
    {
        int rc = unpatch_memory(rom_addr[i]);
        if (rc == E_UNPATCH_OK)
            continue;
        LOG("unpatch %x failed: %d", rom_addr[i], rc);
        rom_addr[left++] = rom_addr[i];
    }
    rom_n = left;
    return left;
}

/* ---------------------------------------------------------------- on / off */

enum { ST_OFF, ST_ON, ST_FAILED, ST_STUCK };
static volatile int state = ST_OFF;
static const char *why = "";    /* reason of the last refusal */

/* Movie settings block, item 61 of ImgFrameBinder: +0xE is the bit depth. */
static const uint8_t *movie_param(void)
{
    uint32_t p = rd32(0x12A90);
    return is_ram(p) ? (const uint8_t *)(p + 0x1CC) : NULL;
}

/* What is wrong with the current movie mode, or NULL. */
static const char *mode_problem(void)
{
#ifdef OG6K_SELFTEST
    return NULL;    /* QEMU load test: apply and remove without a movie mode */
#endif
    if (!is_movie_mode() || video_mode_crop || !video_mode_uhd
        || video_mode_fps < 23 || video_mode_fps > 25)
        return "needs movie mode, 4K 24/25p, no crop";
    /* LiveView would run another readout and switch to 4K only on REC. */
    if (video_mode_standby_low_res)
        return "set movie standby to high resolution";
    return NULL;
}

static void log_state(const char *when)
{
    uint32_t m = rd32(MNAV_PTR);
    const uint8_t *mp = movie_param();
    int i;

    LOG("%s: movie=%d lv=%d crop=%d uhd=%d fps=%d patches=%d ram=%d", when, is_movie_mode(), lv,
        video_mode_crop, video_mode_uhd, video_mode_fps, rom_n, ram_n);
    if (mp)
        LOG("  movie param %x %x %x %x", rd32((uint32_t)mp), rd32((uint32_t)mp + 4),
            rd32((uint32_t)mp + 8), rd32((uint32_t)mp + 12));
    if (is_ram(m))
        for (i = 0; i < 3; i++)
        {
            uint32_t e = m + mnav_map[MNAV_MOVIE] + (i == 2 ? 0x120 : i * 16);
            LOG("  m7[%x] %x %x %x %x", i == 2 ? 18 : i, rd32(e), rd32(e + 4), rd32(e + 8), rd32(e + 12));
        }
    for (i = 0; i < COUNT(live_size); i++)
        LOG("  size @%x %dx%d", live_size[i], rd32(live_size[i]), rd32(live_size[i] + 4));
}

static void turn_off(void)
{
    ram_restore();
    state = rom_restore() ? ST_STUCK : ST_OFF;
    log_state("off");
}

static int apply_all(void)
{
    int i;

    why = "RAW video is on";
    if (raw_lv_is_enabled())
        return -1;
    why = "record tables";
    if (copy_tables())
        return -1;
    why = "ROM patches (ogate active?)";
    if (rom_apply())
        return -1;
    why = "LiveView memory map not stock";
    if (mnav_apply())
        return -1;
    why = "LiveView tables not stock";
    for (i = 0; i < COUNT(post_ptr); i++)
        if (ram_set(post_ptr[i].addr, post_ptr[i].stock, copy[OG6K_POST]))
            return -1;
    for (i = 0; i < sz->wins; i++)
        if (ram_set(sz->win[i].addr, sz->win[i].stock, sz->win[i].val))
            return -1;
    live_apply();       /* Canon fills these later, see og6k_tick */
    why = "";
    return 0;
}

static void turn_on(void)
{
    active = want;
    sz = &og6k_sizes[active - 1];
    log_state("before");
    if (apply_all())
    {
        LOG("refused: %s", why);
        turn_off();
        if (state == ST_OFF)
            state = ST_FAILED;
        NotifyBox(4000, "6K not enabled: %s", why);
        return;
    }
    state = ST_ON;
    log_state("on");
    NotifyBox(3000, "6K ready: %dx%d", sz->w, sz->h);
}

#define TICK_MS     100
#define SAFE_TICKS  10      /* LiveView has been off for a second */
#define BGMT_REC    0x2D
#define BGMT_MENU   0x0C

/* A switch needs LiveView off. Open Canon's menu for the user, once per change
 * of the setting, and close it again afterwards. */
static void cycle_menu(int pending)
{
    static int last_want, armed, opened, ticks, idle;

    if (want != last_want)
    {
        const char *problem = mode_problem();
        last_want = want;
        armed = 1;
        ticks = 0;
        LOG("setting %d, %s", want, problem ? problem : "mode ok");
    }
    ticks++;
    if (opened)
    {
        idle = pending ? 0 : idle + 1;
        if (idle >= 5)              /* done or refused: back to LiveView */
        {
            opened = 0;
            if (!lv)
                fake_simple_button(BGMT_MENU);
        }
        else if (pending && ticks >= 50)
        {
            opened = 0;
            NotifyBox(4000, "6K: press Canon MENU, wait 2 s");
        }
        return;
    }
    if (!pending || gui_menu_shown() || RECORDING || !lv)
    {
        ticks = 0;
        return;
    }
    if (armed && ticks >= 5)
    {
        armed = 0;
        opened = 1;
        ticks = idle = 0;
        NotifyBox(2000, "6K: switching %s...", want ? "on" : "off");
        fake_simple_button(BGMT_MENU);
    }
}

/* Which stage stops? Canon keeps a table of the frames in flight; each has a flag
 * word: 2 = handed to Orca (the stage that feeds screen and encoder), 4 = Orca is
 * done with it. Logs that for the first seconds of LiveView, once for the stock
 * one as a reference, and leaves 6K if no picture gets through. */
#define ORCA_FRAMES     0x00144CF8
#define WATCH_TICKS     50

static void watch_liveview(void)
{
    static int ticks;
    static uint32_t first, last, sent, done;
    static int table_ok;            /* the stock LiveView was seen in the table */
    int i;

    if (!lv || RECORDING || gui_menu_shown() || !is_movie_mode()
        || (state != ST_ON && table_ok))
    {
        ticks = 0;
        return;
    }
    if (ticks > WATCH_TICKS)
        return;
    if (!ticks++)
        first = last = sent = done = 0;
    for (i = 0; i < 8; i++)
    {
        uint32_t f = rd32(ORCA_FRAMES + i * 4), n, flags;
        if (!is_ram(f))
            continue;
        n = rd32(f + 8);
        flags = rd32(f + 0x414);
        first = first ? MIN(first, n) : n;
        last = MAX(last, n);
        if (flags & 2)
            sent = MAX(sent, n);
        if (flags & 4)
            done = MAX(done, n);
    }
    if (ticks % 10 == 0)
        LOG("LiveView %d.%d s, size %d: frames %d..%d, to Orca %d, Orca done %d",
            ticks / 10, ticks % 10, state == ST_ON ? sz->w : 0, first, last, sent, done);
    if (ticks == WATCH_TICKS)
    {
        /* 25 fps: a healthy LiveView has finished about 100 frames by now. */
        if (state != ST_ON)
            table_ok = done >= first + 20;
        else if (table_ok && done < first + 20)
        {
            LOG("no picture, stops %s", sent < first + 20 ? "before Orca" : "in Orca");
            log_flush();
            call("dumpf");          /* Canon's own messages, LOGnnn.LOG */
            want = 0;               /* cycle_menu() now leaves LiveView and undoes it */
        }
        log_flush();
    }
}

static void og6k_tick(void)
{
    static int safe_ticks, was_rec;
    const char *problem = mode_problem();

    if (RECORDING != was_rec)
    {
        was_rec = RECORDING;
        if (state == ST_ON)
            log_state(was_rec ? "REC start" : "REC stop");
    }
    safe_ticks = safe_point() ? safe_ticks + 1 : 0;

    /* No other mode may run on the changed 4K path. A new movie mode is chosen in
     * Canon's menu, where LiveView is off: undo everything there at once, before
     * the user can leave the menu. */
    if (state == ST_ON && problem)
    {
        if (want)
            NotifyBox(3000, "6K off: %s", problem);
        want = 0;
        if (safe_ticks >= 2)
            turn_off();
    }

    if (safe_ticks >= SAFE_TICKS)
    {
        if (want && state == ST_OFF && !problem)
            turn_on();
        else if (want != active && state == ST_FAILED)
            state = ST_OFF;
        else if (want != active && state == ST_ON)
            turn_off();
        else if (state == ST_ON)
            mnav_apply();           /* Canon may have rebuilt the maps */
        log_flush();
    }
    if (state == ST_ON && !RECORDING)
        live_apply();

    watch_liveview();
    cycle_menu((want && state == ST_OFF && !problem) || (want != active && state == ST_ON));
}

/* Own task, not CBR_SECONDS_CLOCK: that callback never fires in QEMU, so the
 * module could not be load-tested. */
static volatile int stop, running;

static void og6k_task(void *unused)
{
    (void)unused;
    msleep(5000);       /* leave Canon's boot alone */
#ifdef OG6K_SELFTEST
    int i, s;
    for (s = COUNT(og6k_sizes); s >= 0; s--)    /* each size, straight to the next, then off */
    {
        const struct og6k_size *old = sz;
        int bad = 0;

        for (want = s, i = 0; i < 2 * SAFE_TICKS + 2; i++)
            og6k_tick();
        for (i = 0; i < old->roms && (!s || old->rom != sz->rom); i++)
            if (!sz->roms || !s)
                bad += rd32(old->rom[i].addr) != old->rom[i].stock;
        for (i = 0; s && i < sz->roms; i++)
            bad += rd32(sz->rom[i].addr) != sz->rom[i].val;
        for (i = 0; i < COUNT(og6k_lits); i++)
            bad += (rd32(og6k_lits[i].addr) != og6k_lits[i].stock) != !!s;
        LOG("SELFTEST want %d: state %d, active %d, %d wrong words", s, state, active, bad);
        log_flush();
    }
#endif
    while (!stop)
    {
        og6k_tick();
        msleep(TICK_MS);
    }
    running = 0;
}

/* REC while 6K is wanted but not ready would record plain 4K, or hang if the setup
 * is unsuitable: drop the key press and say why. Stopping always passes. */
static unsigned int og6k_keypress(unsigned int ctx)
{
    struct event *ev = (struct event *)ctx;
    const uint8_t *mp = movie_param();
    const char *no;

    if (!ev || ev->param != BGMT_REC || RECORDING)
        return 1;
    if (!want && state != ST_ON && state != ST_STUCK)
        return 1;
    no = mode_problem();
    if (state == ST_STUCK)
        no = "restart the camera first";
    else if (no)
        ;
    else if (state == ST_FAILED)
        no = "refused, turn it off in the ML menu";
    else if (state == ST_OFF || want != active)
        no = "not switched yet, press MENU, wait 2 s";
    else if (mp && mp[0xE] == 8)
        no = "set Canon Log or HDR PQ (10-bit)";
    else if (!mnav_ready() || live_apply())
        no = "press MENU, wait 2 s, go back";
    if (!no)
        return 1;
    LOG("REC refused: %s", no);
    log_state("REC refused");
    NotifyBox(4000, "6K: %s", no);
    return 0;
}

static MENU_UPDATE_FUNC(og6k_update)
{
    if (state == ST_STUCK)
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Could not be removed, restart the camera.");
    else if (state == ST_FAILED)
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Refused: %s. See OG6K.LOG.", why);
    else if (want && mode_problem())
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "6K %s.", mode_problem());
    else if (state == ST_ON ? want != active : want)
        MENU_SET_WARNING(MENU_WARN_INFO, "Close this menu, it switches by itself in 3 s.");
}

static struct menu_entry og6k_menu[] = {
    {
        .name   = "6K 10-bit MP4",
        .priv   = &want,
        .update = og6k_update,
        .max    = COUNT(og6k_sizes),
        .choices = CHOICES("OFF", "3840x2160 test", "4608x2176 test", "5952x2176"),
        .help   = "EXPERIMENT: HEVC 24/25p, 1:1 pixels. Always OFF after power on.",
        .help2  = "Canon Log/HDR PQ on, IPB. Digital IS, lens correction, Open Gate off.",
    },
};

static unsigned int og6k_init(void)
{
    menu_add("Movie", og6k_menu, COUNT(og6k_menu));
    running = 1;
    task_create("og6k", 0x1c, 0x2000, og6k_task, 0);
    return 0;
}

static unsigned int og6k_deinit(void)
{
    int i;

    stop = 1;
    for (i = 0; i < 15 && running; i++)
        msleep(100);
    if (!running && state != ST_OFF && safe_point())
        turn_off();
    return 0;
}

MODULE_INFO_START()
    MODULE_INIT(og6k_init)
    MODULE_DEINIT(og6k_deinit)
MODULE_INFO_END()

MODULE_CBRS_START()
    MODULE_CBR(CBR_KEYPRESS_RAW, og6k_keypress, 0)
MODULE_CBRS_END()
