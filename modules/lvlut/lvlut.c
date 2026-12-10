/** Realtime 3D LUT for Canon EOS R8 1.5.0 - "lvlut"
 *
 * The C-Log 3 "Lucky" 3D cube lives in the develop path and therefore feeds both
 * LiveView AND the recorded movie (see analysis/CLOG3_LUT_APPLY.md).
 *
 *   LUT area = *(0x0001845C) + 0xE214  = 0xE1477880 on R8 1.5.0
 *   3 cubes, 25x25x25 = 15 625 entries x 4 bytes = 62 500 bytes per cube
 *   entry: bits 20-29 = Y (unsigned 10-bit)
 *          bits 10-19 = U (SIGNED 10-bit two's complement)
 *          bits  0-9  = V (SIGNED 10-bit two's complement)
 *   (100% round-trip verified over all 46 875 stock entries - see lut_make.py)
 *
 * The engine streams those words into a hardware FIFO, so replacing the bytes in
 * place is enough: no pointer patching, no RAM address to know in advance.
 *
 * Generate the .lut on the host with:
 *   python3 scripts/lut_make.py --index 0 --cube mylook.cube --out ML/LUT/look.lut
 * lut_make.py composes the look on top of Canon's own cube (keeps Canon's tone
 * and geometry) and has a 100% round-trip selftest.
 */

#include <module.h>
#include <dryos.h>
#include <menu.h>
#include <config.h>
#include <patch.h>
#include <stdio.h>
#include <string.h>
#include <fio-ml.h>
#include <propvalues.h>
#include "clog2_profile.h"

/* Reserve MMU pages for the ROM patch (R8 boots with 0 runtime pages; features
 * take them on demand).  Same pattern ogate/mmutest use. */
extern int mmu_reserve_pages_for_patches(const struct patch *patches, uint32_t count);

/* Expected area for R8 1.5.0.  The REAL address is computed at runtime from
 * *(0x0001845C) + 0xE214 (ogprobe proves base = 0xE146966C in QEMU and on the
 * ROM constants), so the hardcoded value is only a sanity reference. */
#define LUT_AREA        0xE1477880u
#define LUT_BASE_PTR    0x0001845Cu
#define LUT_AREA_OFS    0xE214u
#define LUT_CUBE_BYTES  62500u
#define LUT_WORDS       (LUT_CUBE_BYTES / 4u)
#define LUT_CUBES       3u
/* Factory signature of one stock Lucky cube: black at [0], white at [last]. */
#define LUT_STOCK_BLACK 0x00000000u
#define LUT_STOCK_WHITE 0x3FF00000u
#define LUT_FILE_LOOK   "ML/LUT/look.lut"    /* creative look, CLog3 pipeline */
#define LUT_FILE_CLOG2  "ML/LUT/clog2.lut"   /* CLog3 -> CLog2 tone transform  */
#define LUT_LOG         "ML/LOGS/LVLUT.LOG"

/* Which .lut to apply (see scripts/clog2_make.py for the CLog2 one):
 *   0 = ML/LUT/look.lut   (creative look on top of Canon's cube)
 *   1 = ML/LUT/clog2.lut  (re-encode CLog3 to CLog2; record then grade as CLog2)
 * The R8 firmware has no Canon Log 2 at all - the whole ROM only contains
 * "CLog3" (0xE04FA6BB) - so CLog2 here is a transform of the CLog3 stream. */
static CONFIG_INT("lvlut.file", lut_file_sel, 0);

static const char *lut_file_path(void)
{
    return lut_file_sel == 1 ? LUT_FILE_CLOG2 : LUT_FILE_LOOK;
}

/* 1 = apply the selected .lut to LUT_CUBE automatically at module start. */
static CONFIG_INT("lvlut.enable", lut_enable, 0);
/* Which stock cube to replace (0..2 - the LUT area holds exactly three). */
static CONFIG_INT("lvlut.cube", lut_cube, 0);
/* Append an action log to ML/LOGS/LVLUT.LOG. */
static CONFIG_INT("lvlut.log", lut_log_on, 1);

/* The MMU patch layer refuses a patch that spans a 64 kB page boundary, so the
 * payload is walked in page-aligned chunks.  Supported payloads:
 *   62 500 bytes  -> one cube  (lvlut.cube selects which)
 *  187 500 bytes  -> all three cubes (robust when the active index is unknown)
 */
#define LUT_CHUNK_MAX   0x10000u
#define LUT_MAX_CHUNKS  4

static uint8_t *lut_new;          /* payload read from the card          */
static uint8_t *lut_old;          /* backup of the bytes we are replacing */
static int      lut_applied;
static uint32_t lut_payload_size;

static uint32_t lut_chunk_addr[LUT_MAX_CHUNKS];
static uint32_t lut_chunk_size[LUT_MAX_CHUNKS];
static int      lut_chunk_count;

/* ML's vsnprintf does not understand %u, and reopening the same FIO file twice
 * in a row fails, so messages are accumulated and flushed once per action. */
static char lut_logbuf[1024];

static void lut_log(const char *fmt, ...)
{
    va_list ap;
    int used, room;

    if (!lut_log_on) return;
    used = (int)strlen(lut_logbuf);
    room = (int)sizeof(lut_logbuf) - used - 1;
    if (room <= 0) return;
    va_start(ap, fmt);
    vsnprintf(lut_logbuf + used, room, fmt, ap);
    va_end(ap);
}

static void lut_log_flush(void)
{
    FILE *f;
    if (!lut_log_on) return;
    if (!lut_logbuf[0]) return;
    f = FIO_OpenFile(LUT_LOG, O_WRONLY | O_APPEND | O_CREAT);
    if (!f) f = FIO_CreateFile(LUT_LOG);
    if (f)
    {
        FIO_WriteFile(f, lut_logbuf, (uint32_t)strlen(lut_logbuf));
        FIO_CloseFile(f);
    }
    lut_logbuf[0] = '\0';
}

/* Truth of the LUT area: *(0x0001845C) is the ROM base the develop worker adds
 * 0xE214 to.  Returns 0 when the word does not look like a ROM pointer. */
static uint32_t lut_area_runtime(void)
{
    uint32_t base = *(volatile uint32_t *)(uintptr_t)LUT_BASE_PTR;
    if (base < 0xE0000000u || base > 0xEFFFFFFFu) return 0;
    return base + LUT_AREA_OFS;
}

/* Refuse to write unless the cube still carries Canon's factory signature.
 * This catches a wrong base address AND a leftover LUT from a previous session
 * (which must be reverted first, otherwise the backup would be a modified cube). */
static int lut_stock_ok(uint32_t addr)
{
    const uint32_t *w = (const uint32_t *)(uintptr_t)addr;
    return w[0] == LUT_STOCK_BLACK && w[LUT_WORDS - 1u] == LUT_STOCK_WHITE;
}

static int lut_cube_ok(void)
{
    return lut_cube >= 0 && (unsigned)lut_cube < LUT_CUBES;
}

static uint32_t lut_cube_addr(void)
{
    return LUT_AREA + (uint32_t)lut_cube * LUT_CUBE_BYTES;
}

/* How many bytes a .lut may contain: 62500 (one cube, which lvlut.cube picks)
 * or 187500 (all three cubes). This does NOT depend on lut_file_sel - either
 * file may be written in either size, which is deliberate (clog2.lut ships as
 * all three so the unknown runtime cube index is covered). */
static uint32_t lut_expected_size(uint32_t file_size)
{
    if (file_size == LUT_CUBE_BYTES * LUT_CUBES) return LUT_CUBE_BYTES * LUT_CUBES;
    if (file_size == LUT_CUBE_BYTES) return LUT_CUBE_BYTES;
    return 0;
}

static int lut_load_file(uint32_t size)
{
    FILE *f;
    f = FIO_OpenFile(lut_file_path(), O_RDONLY);
    if (!f)
    {
        lut_log("lvlut: cannot open %s\n", lut_file_path());
        return -1;
    }
    if (FIO_ReadFile(f, lut_new, (int)size) != (int)size)
    {
        FIO_CloseFile(f);
        lut_log("lvlut: short read on %s\n", lut_file_path());
        return -1;
    }
    FIO_CloseFile(f);
    return 0;
}

static int lut_alloc(uint32_t size)
{
    free(lut_new); free(lut_old);
    lut_new = malloc(size);
    lut_old = malloc(size);
    if (!lut_new || !lut_old)
    {
        lut_log("lvlut: out of memory (need 2 x %d bytes)\n", (int)size);
        free(lut_new); free(lut_old);
        lut_new = lut_old = NULL;
        return -1;
    }
    return 0;
}

static void lut_apply_priv(void *priv, int delta)
{
    struct patch p[LUT_MAX_CHUNKS];
    uint32_t file_size = 0, payload, start, done;
    int rc = E_PATCH_OK, rc_res = 0, n = 0;

    (void)priv;
    (void)delta;

    if (lut_applied)
    {
        NotifyBox(2500, "LUT already applied");
        return;
    }
    if (FIO_GetFileSize(lut_file_path(), &file_size) != 0)
    {
        lut_log("lvlut: cannot stat %s\n", lut_file_path());
        NotifyBox(3000, "LUT file missing");
        lut_log_flush();
        return;
    }
    payload = lut_expected_size(file_size);
    if (!payload)
    {
        lut_log("lvlut: %s is %d bytes, expected %d or %d\n", lut_file_path(),
                (int)file_size, (int)LUT_CUBE_BYTES,
                (int)(LUT_CUBE_BYTES * LUT_CUBES));
        NotifyBox(3500, "LUT size bad (%d)", (int)file_size);
        lut_log_flush();
        return;
    }
    if (payload == LUT_CUBE_BYTES && !lut_cube_ok())
    {
        NotifyBox(3500, "lvlut.cube must be 0..2");
        lut_log_flush();
        return;
    }

    {
        uint32_t area = lut_area_runtime();
        int i, ncubes = (int)(payload / LUT_CUBE_BYTES);

        if (!area)
        {
            lut_log("lvlut: *(0x%06X)=0x%08X is not a ROM pointer - refused\n",
                    (unsigned)LUT_BASE_PTR,
                    (unsigned)*(volatile uint32_t *)(uintptr_t)LUT_BASE_PTR);
            NotifyBox(3500, "LUT: bad area pointer");
            lut_log_flush();
            return;
        }
        if (area != LUT_AREA)
            lut_log("lvlut: WARNING runtime area 0x%08X != expected 0x%08X\n",
                    (unsigned)area, (unsigned)LUT_AREA);
        start = (payload == LUT_CUBE_BYTES * LUT_CUBES) ? area
                                                       : area + (uint32_t)lut_cube * LUT_CUBE_BYTES;
        for (i = 0; i < ncubes; i++)
        {
            uint32_t a = start + (uint32_t)i * LUT_CUBE_BYTES;
            if (!lut_stock_ok(a))
            {
                const uint32_t *w = (const uint32_t *)(uintptr_t)a;
                lut_log("lvlut: cube %d @0x%08X not stock ([0]=0x%08X [last]=0x%08X) - refused\n",
                        i, (unsigned)a, (unsigned)w[0], (unsigned)w[LUT_WORDS - 1u]);
                NotifyBox(4000, "LUT: cube %d not stock", i);
                lut_log_flush();
                return;
            }
        }
    }
    /* Refuse while Canon is recording: the develop engine is streaming the cube
     * and a mid-take rewrite can show a frame or two with a mixed look. */
    if (RECORDING)
    {
        NotifyBox(3000, "LUT: stop recording first");
        lut_log("lvlut: refused, recording in progress\n");
        lut_log_flush();
        return;
    }
    if (lut_alloc(payload) != 0 || lut_load_file(payload) != 0)
    {
        NotifyBox(3500, "LUT load failed");
        lut_log_flush();
        return;
    }

    memset(p, 0, sizeof(p));
    lut_chunk_count = 0;
    done = 0;
    while (done < payload && n < LUT_MAX_CHUNKS)
    {
        uint32_t addr = start + done;
        uint32_t page_end = (addr & 0xFFFF0000u) + LUT_CHUNK_MAX;
        uint32_t span = page_end - addr;
        if (span > payload - done) span = payload - done;

        memcpy(lut_old + done, (const void *)(uintptr_t)addr, span);

        p[n].addr             = (uint8_t *)(uintptr_t)addr;
        p[n].old_values       = lut_old + done;
        p[n].new_values       = lut_new + done;
        p[n].size             = span;
        p[n].description      = "lvlut realtime 3D LUT";
        p[n].is_instruction   = 0;
        p[n].keep_rom_memtype = 1;

        lut_chunk_addr[n] = addr;
        lut_chunk_size[n] = span;
        n++;
        done += span;
    }

    if (done != payload)
    {
        lut_log("lvlut: payload needs more than %d chunks\n", LUT_MAX_CHUNKS);
        NotifyBox(3500, "LUT too fragmented");
        lut_log_flush();
        return;
    }

    rc_res = mmu_reserve_pages_for_patches(p, (uint32_t)n);
    rc = apply_patches(p, (uint32_t)n);
    lut_log("lvlut: apply base=0x%08X area=0x%08X start=0x%08X size=%d chunks=%d rc_res=%d rc=%d\n",
            (unsigned)*(volatile uint32_t *)(uintptr_t)LUT_BASE_PTR,
            (unsigned)lut_area_runtime(), (unsigned)start, (int)payload, n, rc_res, rc);

    if (rc == E_PATCH_OK)
    {
        /* Record how many chunks are live BEFORE anything else can fail:
         * lut_revert_priv() walks this array, so leaving it at 0 meant "Revert"
         * un-patched nothing while still reporting success, and a following apply
         * could free lut_old/lut_new that the active patches still reference. */
        lut_chunk_count = (int)n;
        const uint32_t *now = (const uint32_t *)(uintptr_t)start;
        uint32_t words = payload / 4u;
        int ok = 0, bad = 0, i;
        const uint32_t *src = (const uint32_t *)lut_new;
        uint32_t probes[3];
        probes[0] = 0; probes[1] = words / 2u; probes[2] = words - 1u;
        for (i = 0; i < 3; i++)
        {
            if (now[probes[i]] == src[probes[i]]) ok++; else bad++;
        }
        lut_log("lvlut: verify ok=%d bad=%d [0]=0x%08X [mid]=0x%08X [last]=0x%08X\n",
                ok, bad, (unsigned)now[0], (unsigned)now[words / 2u],
                (unsigned)now[words - 1u]);
        lut_applied = 1;
        lut_payload_size = payload;
        NotifyBox(4000, "LUT applied (%d cubes)", (int)(payload / LUT_CUBE_BYTES));
    }
    else
    {
        NotifyBox(4000, "LUT apply failed rc=%d", rc);
    }
    lut_log_flush();
}

static void lut_revert_priv(void *priv, int delta)
{
    int i;
    (void)priv;
    (void)delta;

    if (!lut_applied)
    {
        NotifyBox(2500, "LUT not applied");
        return;
    }
    for (i = lut_chunk_count - 1; i >= 0; i--)
        unpatch_memory((uintptr_t)lut_chunk_addr[i]);
    lut_log("lvlut: revert chunks=%d size=%d\n", lut_chunk_count,
            (int)lut_payload_size);
    lut_applied = 0;
    lut_chunk_count = 0;
    NotifyBox(3000, "LUT reverted");
    lut_log_flush();
}

static void lut_status_priv(void *priv, int delta)
{
    uint32_t sz = 0;
    int have = (FIO_GetFileSize(lut_file_path(), &sz) == 0);

    (void)priv;
    (void)delta;
    NotifyBox(5000, "LUT %s cube=%d file=%s(%d)",
              lut_applied ? "ON" : "off", lut_cube,
              have ? "ok" : "missing", (int)sz);
}

/* ==== CLog2 at the 1D TONE layer ==========================================
 *
 * analysis/CLOG2_ON_R8.md section 9/12: the develop path has TWO LUT layers, and
 * a log curve belongs in the 1D tone layer, not in the 25^3 colour cube.
 * The tone table is 512 x 4 bytes = 2048 one-byte entries, streamed by
 * 0xE0840C5C (disassembly of the packer 0xE08405AC proves the byte layout), and
 * its runtime address is *(*(param+24)+8) - a value only the camera knows.
 *
 * So the address is configuration, not a constant: run ogprobe's
 * "CLog 1D tone table scan" on the body, then put the address in
 * lvlut.tone.addr and press "Apply CLog2 tone curve". The curve itself is
 * ML/LUT/clog2_tone.bin (2048 bytes, generated by scripts/clog2_make.py).
 */
#define TONE_FILE       "ML/LUT/clog2.prof"   /* SD override (optional) */
#define TONE_BYTES      2048u
#define PROF_HDR        16u
#define PROF_MAGIC0     'C'
#define PROF_MAGIC1     'L'
#define PROF_MAGIC2     'G'
#define PROF_MAGIC3     '2'

static CONFIG_INT("lvlut.tone.addr", lut_tone_addr, 0);
static uint8_t *tone_backup;
static uint32_t tone_addr_live;

static int tone_addr_ok(void)
{
    uint32_t a = (uint32_t)lut_tone_addr;
    /* 4-byte aligned, not in ROM, not the low vector area, sane range */
    return a >= 0x00010000u && a < 0xF0000000u && (a & 3u) == 0;
}

static uint8_t lut_tone_table[TONE_BYTES];
static const char *lut_tone_source = "none";

static uint32_t prof_crc32(const uint8_t *p, uint32_t n)
{
    uint32_t crc = 0xFFFFFFFFu;
    uint32_t i, k;
    for (i = 0; i < n; i++)
    {
        crc ^= p[i];
        for (k = 0; k < 8; k++)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1u)));
    }
    return crc ^ 0xFFFFFFFFu;
}

/* Validate a 16-byte header + 2048-byte table and copy the table out. */
static int prof_parse(const uint8_t *blob, uint32_t len, uint8_t *out)
{
    uint32_t size, crc;
    if (len != PROF_HDR + TONE_BYTES) return -1;
    if (blob[0] != PROF_MAGIC0 || blob[1] != PROF_MAGIC1 ||
        blob[2] != PROF_MAGIC2 || blob[3] != PROF_MAGIC3) return -2;
    if (blob[4] != 1 || blob[5] != 0) return -3;              /* version */
    size = (uint32_t)blob[8] | ((uint32_t)blob[9] << 8) |
           ((uint32_t)blob[10] << 16) | ((uint32_t)blob[11] << 24);
    crc  = (uint32_t)blob[12] | ((uint32_t)blob[13] << 8) |
           ((uint32_t)blob[14] << 16) | ((uint32_t)blob[15] << 24);
    if (size != TONE_BYTES) return -4;
    if (prof_crc32(blob + PROF_HDR, TONE_BYTES) != crc) return -5;
    memcpy(out, blob + PROF_HDR, TONE_BYTES);
    return 0;
}

static int lut_tone_load_profile(void)
{
    uint32_t sz = 0;
    int rc;

    rc = prof_parse(clog2_profile, CLOG2_PROFILE_LEN, lut_tone_table);
    if (rc != 0)
    {
        lut_log("lvlut: embedded profile invalid rc=%d\n", rc);
        lut_tone_source = "invalid";
        return 0;
    }
    lut_tone_source = "embedded";

    if (FIO_GetFileSize(TONE_FILE, &sz) == 0 && sz > 0 && sz <= 4096)
    {
        uint8_t *buf = malloc(sz);
        FILE *f = FIO_OpenFile(TONE_FILE, O_RDONLY);
        if (buf && f && FIO_ReadFile(f, buf, (int)sz) == (int)sz)
        {
            if (prof_parse(buf, sz, lut_tone_table) == 0) lut_tone_source = "sd";
            else lut_log("lvlut: %s invalid, using embedded\n", TONE_FILE);
        }
        if (f) FIO_CloseFile(f);
        if (buf) free(buf);
    }
    return 1;
}

static void lut_tone_apply_priv(void *priv, int delta)
{
    (void)priv; (void)delta;

    if (tone_backup)
    {
        NotifyBox(3000, "Tone curve already applied");
        return;
    }
    if (!tone_addr_ok())
    {
        NotifyBox(5000, "Set lvlut.tone.addr first\n(run ogprobe tone scan)");
        return;
    }
    if (RECORDING)
    {
        NotifyBox(3000, "Tone curve: stop recording first");
        return;
    }
    /* Profile source: SD override if present and valid, otherwise the copy
     * embedded in the module binary (the only "ROM" a module can ship data in -
     * Canon's flash is read-only at runtime). */
    if (!lut_tone_load_profile())
    {
        NotifyBox(4000, "Tone curve: bad profile");
        return;
    }

    tone_backup = malloc(TONE_BYTES);
    if (!tone_backup)
    {
        NotifyBox(3000, "Tone curve: out of memory");
        return;
    }
    memcpy(tone_backup, (const void *)(uintptr_t)lut_tone_addr, TONE_BYTES);

    memcpy((void *)(uintptr_t)lut_tone_addr, lut_tone_table, TONE_BYTES);
    {
        uint8_t got = *(volatile uint8_t *)(uintptr_t)(lut_tone_addr + TONE_BYTES - 1u);
        lut_log("lvlut: tone profile (%s) written to 0x%08X (last byte %d)\n",
                lut_tone_source, (unsigned)lut_tone_addr, (int)got);
    }

    tone_addr_live = (uint32_t)lut_tone_addr;
    lut_log_flush();
    NotifyBox(4000, "CLog2 tone curve applied @0x%08X", (unsigned)lut_tone_addr);
}

static void lut_tone_revert_priv(void *priv, int delta)
{
    (void)priv; (void)delta;
    if (!tone_backup)
    {
        NotifyBox(2500, "Tone curve not applied");
        return;
    }
    memcpy((void *)(uintptr_t)tone_addr_live, tone_backup, TONE_BYTES);
    free(tone_backup);
    tone_backup = NULL;
    lut_log("lvlut: tone curve reverted at 0x%08X\n", (unsigned)tone_addr_live);
    lut_log_flush();
    NotifyBox(3000, "Tone curve reverted");
}

static void lut_tone_status_priv(void *priv, int delta)
{
    (void)priv; (void)delta;
    if (!lut_tone_load_profile())
    {
        NotifyBox(4000, "CLog2 profile: invalid");
        return;
    }
    NotifyBox(6000, "CLog2 profile: %s\naddr=0x%08X %s\nlast byte=%d",
              lut_tone_source,
              (unsigned)lut_tone_addr,
              tone_backup ? "APPLIED" : "not applied",
              (int)lut_tone_table[TONE_BYTES - 1u]);
}

static struct menu_entry log2_menu[] = {
    {
        .name   = "CLog2 profile",
        .select = menu_open_submenu,
        .submenu_width = 700,
        .help   = "Canon Log 2 for the R8, where Canons firmware has none.",
        .children = (struct menu_entry[]) {
            {
                .name   = "Status",
                .select = lut_tone_status_priv,
                .help   = "Profile source (embedded / SD), target address, applied or not.",
            },
            {
                .name   = "Apply profile",
                .select = lut_tone_apply_priv,
                .help   = "Write the 2048-byte CLog2 tone table to lvlut.tone.addr.",
                .help2  = "Uses ML/LUT/clog2.prof if valid, else the copy embedded in "
                          "this module. Correct layer for a log curve (1D tone), not the "
                          "25^3 colour cube.",
            },
            {
                .name   = "Revert profile",
                .select = lut_tone_revert_priv,
                .help   = "Restore the 2048 bytes saved by the previous apply.",
            },
            {
                .name   = "Target address",
                .priv   = &lut_tone_addr,
                .min    = 0,
                .max    = 0x7FFFFFFF,
                .help   = "RAM address of Canons 1D tone table (lvlut.tone.addr).",
                .help2  = "Run ogprobe 'CLog 1D tone table scan' on the body and paste "
                          "the HIT address here.",
            },
            MENU_EOL,
        },
    },
    /* NO top-level MENU_EOL here: menu_add() only strips the terminator while
     * the target menu is still empty (menu.c checks `if (!head) count--`), so a
     * second registration into an already-populated tab would assert on it.
     * Same convention as every other module in this tree. */
};

static struct menu_entry lut_menu[] = {
    {
        .name   = "Realtime 3D LUT",
        .select = menu_open_submenu,
        .submenu_width = 700,
        .help   = "Replace Canons 25^3 Lucky colour cube (colour layer).",
        .children = (struct menu_entry[]) {
            {
                .name    = "Log curve",
                .priv    = &lut_file_sel,
                .min     = 0,
                .max     = 1,
                .choices = (const char *[]) { "CLog3 (look.lut)", "CLog2 (clog2.lut)" },
                .help    = "Which .lut the Apply action writes.",
                .help2   = "CLog2 = CLog3 stream re-encoded to Canon Log 2 "
                           "(the R8 firmware has no CLog2 of its own); "
                           "generate it with scripts/clog2_make.py.",
            },
            {
                .name   = "Apply selected .lut",
                .select = lut_apply_priv,
                .help   = "Write the generated cube over the selected stock cube.",
                .help2  = "File is ML/LUT/look.lut or ML/LUT/clog2.lut (see Log curve).",
            },
            {
                .name   = "Revert to stock cube",
                .select = lut_revert_priv,
                .help   = "Restore the backup taken when the LUT was applied.",
            },
            {
                .name   = "Status",
                .select = lut_status_priv,
                .help   = "Show whether a LUT is applied and whether the file exists.",
            },
            MENU_EOL,
        },
    },
    /* No top-level MENU_EOL - see the note on log2_menu above. */
};

/* Deferred work: MODULE_INIT must not touch the SD card or do heavy work, or
 * module_load_all() stalls inside Canon's LiveView sensor-init window and trips
 * "ASSERT: nullptr at Prima::SensorDriverState.c:2858, INT-10h" (the crash seen
 * on the card, CRASH00.LOG). Do it a few seconds later from a CBR instead. */
static int lut_boot_work_pending = 1;
static int lut_boot_ticks;

static unsigned int lut_boot_cbr(unsigned int ctx)
{
    uint32_t sz = 0;
    (void)ctx;
    if (!lut_boot_work_pending) return 0;
    if (++lut_boot_ticks < 4) return 0;          /* ~4 s after boot */
    lut_boot_work_pending = 0;

    /* Test hook: ML/SETTINGS/LVLUT.RUN applies the LUT at start, so the QEMU
     * regression can drive it without menu input. */
    if (FIO_GetFileSize("ML/SETTINGS/LVLUT.RUN", &sz) == 0)
    {
        lut_apply_priv(0, 0);
    }
    else if (lut_enable && lut_cube_ok())
    {
        lut_apply_priv(0, 0);
    }
    return 0;
}

static unsigned int lut_init(void)
{
    /* Register menus only - no FIO, no malloc, no task_create here. */
    menu_add("Movie", log2_menu, COUNT(log2_menu));
    menu_add("Movie", lut_menu, COUNT(lut_menu));
    lut_boot_work_pending = 1;
    lut_boot_ticks = 0;
    return 0;
}

static unsigned int lut_deinit(void)
{
    if (lut_applied) lut_revert_priv(0, 0);
    return 0;
}

MODULE_CBRS_START()
    MODULE_CBR(CBR_SECONDS_CLOCK, lut_boot_cbr, 0)
MODULE_CBRS_END()

MODULE_INFO_START()
    MODULE_INIT(lut_init)
    MODULE_DEINIT(lut_deinit)
MODULE_INFO_END()

MODULE_CONFIGS_START()
    MODULE_CONFIG(lut_enable)
    MODULE_CONFIG(lut_cube)
    MODULE_CONFIG(lut_file_sel)
    MODULE_CONFIG(lut_tone_addr)
    MODULE_CONFIG(lut_log_on)
MODULE_CONFIGS_END()
