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

/* cache maintenance for the tone-table write (mmu_utils.h is not pulled in here) */
extern void dcache_clean_multicore(uint32_t addr, uint32_t size);
#include "cube_conv.h"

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
#define LUT_FILE_CVT    "ML/LUT/cube.lut"    /* output of "Convert .cube -> .lut" */
#define LUT_LOG         "ML/LOGS/LVLUT.LOG"

/* Which .lut to apply (see scripts/clog2_make.py for the CLog2 one):
 *   0 = ML/LUT/look.lut   (creative look on top of Canon's cube)
 *   1 = ML/LUT/clog2.lut  (re-encode CLog3 to CLog2; record then grade as CLog2)
 * The R8 firmware has no Canon Log 2 at all - the whole ROM only contains
 * "CLog3" (0xE04FA6BB) - so CLog2 here is a transform of the CLog3 stream. */
static CONFIG_INT("lvlut.file", lut_file_sel, 0);

static const char *lut_file_path(void)
{
    if (lut_file_sel == 2) return LUT_FILE_CVT;
    return lut_file_sel == 1 ? LUT_FILE_CLOG2 : LUT_FILE_LOOK;
}

/* Text .cube the camera converts itself (no PC step): pick with "Log curve". */
static const char *lut_cube_path(void)
{
    return lut_file_sel == 1 ? "ML/LUT/clog2.cube" : "ML/LUT/look.cube";
}

/* 1 = apply the selected .lut to LUT_CUBE automatically at module start. */
static CONFIG_INT("lvlut.enable", lut_enable, 0);
/* Which stock cube to replace (0..2 - the LUT area holds exactly three). */
static CONFIG_INT("lvlut.cube", lut_cube, 0);
/* .cube sources write all three stock cubes (1) or only lvlut.cube (0). */
static CONFIG_INT("lvlut.cubes", lut_cubes_all, 1);
/* Set while an action takes its LUT from the .cube instead of a .lut file. */
static int lut_src_cube;
/* Append an action log to ML/LOGS/LVLUT.LOG. */
static CONFIG_INT("lvlut.log", lut_log_on, 1);

/* The MMU patch layer refuses a patch that spans a 64 kB page boundary, so the
 * payload is walked in page-aligned chunks.  Supported payloads:
 *   62 500 bytes  -> one cube  (lvlut.cube selects which)
 *  187 500 bytes  -> all three cubes (robust when the active index is unknown)
 */
#define LUT_CHUNK_MAX   0x10000u
#define LUT_MAX_CHUNKS  4

static uint8_t *tone_backup;
static uint8_t *lut_new;          /* payload read from the card          */
static uint8_t *lut_old;          /* backup of the bytes we are replacing */
static int      lut_applied;
static uint32_t lut_payload_size;

static uint32_t lut_chunk_addr[LUT_MAX_CHUNKS];
static uint32_t lut_chunk_size[LUT_MAX_CHUNKS];
static int      lut_chunk_count;

#include "../r8_common/r8_mem.h"
#include "../r8_common/r8_strbuf.h"
#include "../r8_common/r8_fio.h"

/* ML's vsnprintf does not understand %u, and reopening the same FIO file twice
 * in a row fails, so messages are accumulated and flushed once per action. */
static char lut_logbuf[1024];
static struct r8_strbuf lut_sb = { lut_logbuf, (int)sizeof(lut_logbuf), 0, 0 };

static void lut_log(const char *fmt, ...)
{
    va_list ap;
    if (!lut_log_on) return;
    va_start(ap, fmt);
    r8_sb_vprintf(&lut_sb, fmt, ap);
    va_end(ap);
}

static void lut_log_flush(void)
{
    FILE *f;
    if (!lut_log_on) return;
    if (lut_sb.len <= 0) return;
    f = FIO_CreateFileOrAppend(LUT_LOG);
    if (f)
    {
        FIO_WriteFile(f, lut_sb.buf, lut_sb.len);
        FIO_CloseFile(f);
    }
    r8_sb_init(&lut_sb, lut_logbuf, (int)sizeof(lut_logbuf));
}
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
    /* Accepting any 0xE0..0xEF word meant a garbage pointer could aim the write
     * at an unrelated ROM page (review L8). The real base on 1.5.0 is 0xE146966C;
     * allow a small window around it and nothing else. */
    if (base < 0xE1400000u || base > 0xE1500000u) return 0;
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

/* .lut container: legacy files are the raw payload; files written by
 * scripts/lut_make.py now carry a 24-byte header so the module knows which stock
 * cube the payload was baked against (review L3/L4) and can checksum it.
 *
 *   0..3   magic "LLUT"        4..5  version = 1
 *   6..7   kind (0 one cube, 1 all three)
 *   8..11  payload bytes       12..15 slot mask (bit k = stock cube k)
 *   16..19 checksum (sum of payload u32 words, mod 2^32)
 *   20..23 reserved, 0
 */
#define LUT_HDR_MAGIC  0x54554C4Cu
#define LUT_HDR_BYTES  24u

typedef struct
{
    uint32_t payload;
    uint32_t slot_mask;
    uint32_t kind;
    uint32_t has_hdr;
    uint32_t checksum;
} lut_file_t;

static uint32_t lut_rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t lut_sum(const uint8_t *p, uint32_t size)
{
    uint32_t i, s = 0;
    for (i = 0; i < size / 4u; i++) s += lut_rd32(p + i * 4u);
    return s;
}

/* Parse the header of an open file (reads 24 bytes when present). Returns 0 on
 * success; on legacy files leaves the stream at offset 0. */
static int lut_file_open_parse(FILE *f, uint32_t file_size, lut_file_t *out)
{
    uint8_t h[LUT_HDR_BYTES];
    uint32_t payload = 0;

    memset(out, 0, sizeof *out);
    if (file_size == LUT_CUBE_BYTES * LUT_CUBES) payload = LUT_CUBE_BYTES * LUT_CUBES;
    else if (file_size == LUT_CUBE_BYTES) payload = LUT_CUBE_BYTES;
    if (payload)                       /* legacy: no header */
    {
        out->payload = payload;
        out->has_hdr = 0;
        return 0;
    }
    if (file_size != LUT_HDR_BYTES + LUT_CUBE_BYTES &&
        file_size != LUT_HDR_BYTES + LUT_CUBE_BYTES * LUT_CUBES) return -1;
    if (FIO_ReadFile(f, h, LUT_HDR_BYTES) != (int)LUT_HDR_BYTES) return -1;
    if (lut_rd32(h) != LUT_HDR_MAGIC) return -1;
    if ((h[4] | (h[5] << 8)) != 1) return -1;
    out->kind = (uint32_t)(h[6] | (h[7] << 8));
    out->payload = lut_rd32(h + 8);
    out->slot_mask = lut_rd32(h + 12);
    out->checksum = lut_rd32(h + 16);
    if (file_size - LUT_HDR_BYTES != out->payload) return -1;
    if (out->payload == LUT_CUBE_BYTES * LUT_CUBES)
    {
        if (out->kind != 1 || out->slot_mask != 7u) return -1;
    }
    else if (out->payload == LUT_CUBE_BYTES)
    {
        if (out->kind != 0 || out->slot_mask == 0 ||
            (out->slot_mask & ~7u)) return -1;
    }
    else return -1;
    out->has_hdr = 1;
    return 0;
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

/* Reject a payload that cannot be a Lucky cube word stream: every node has bits
 * 31:30 clear (Y[29:20]). This catches a truncated/foreign file before it is
 * written over Canon's cube (review L3). */
static int lut_payload_sane(const uint8_t *p, uint32_t size)
{
    uint32_t i;
    for (i = 0; i < size / 4u; i++)
    {
        uint32_t w;
        memcpy(&w, p + i * 4u, 4);
        if (w >> 30) return 0;
    }
    return 1;
}

/* Stat + parse the header of the selected .lut. */
static int lut_probe_file(lut_file_t *fi)
{
    FILE *f;
    uint32_t size = 0;

    if (FIO_GetFileSize(lut_file_path(), &size) != 0)
    {
        lut_log("lvlut: cannot stat %s\n", lut_file_path());
        return -1;
    }
    f = FIO_OpenFile(lut_file_path(), O_RDONLY);
    if (!f) { lut_log("lvlut: cannot open %s\n", lut_file_path()); return -1; }
    if (lut_file_open_parse(f, size, fi) != 0)
    {
        FIO_CloseFile(f);
        lut_log("lvlut: %s header/format bad (%d B)\n", lut_file_path(), (int)size);
        return -1;
    }
    FIO_CloseFile(f);
    lut_log("lvlut: %s size=%d payload=%d hdr=%d kind=%d mask=0x%X\n",
            lut_file_path(), (int)size, (int)fi->payload, (int)fi->has_hdr,
            (int)fi->kind, (unsigned)fi->slot_mask);
    return 0;
}

/* Read the payload (skipping the header) and check its checksum. */
static int lut_load_file(const lut_file_t *fi)
{
    FILE *f;
    uint8_t hdr[LUT_HDR_BYTES];

    f = FIO_OpenFile(lut_file_path(), O_RDONLY);
    if (!f) { lut_log("lvlut: cannot open %s\n", lut_file_path()); return -1; }
    if (fi->has_hdr && FIO_ReadFile(f, hdr, LUT_HDR_BYTES) != (int)LUT_HDR_BYTES)
    {
        FIO_CloseFile(f);
        lut_log("lvlut: short read on header\n");
        return -1;
    }
    if (r8_fio_read_chunked(f, lut_new, fi->payload) != (int)fi->payload)
    {
        FIO_CloseFile(f);
        lut_log("lvlut: short read on payload\n");
        return -1;
    }
    FIO_CloseFile(f);
    if (fi->has_hdr && lut_sum(lut_new, fi->payload) != fi->checksum)
    {
        lut_log("lvlut: checksum mismatch (got 0x%08X want 0x%08X)\n",
                (unsigned)lut_sum(lut_new, fi->payload), (unsigned)fi->checksum);
        return -1;
    }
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

/* ==== .cube -> Lucky cube, on the camera ====================================
 *
 * cube_conv.h does the work (integer only; host-tested against lut_make.py).
 * Flow: stream ML/LUT/look.cube (or clog2.cube) through the parser in 2 kB reads,
 * compose it onto each stock cube already in ROM, leave the result in lut_new.
 * Peak memory = parsed table (<= 215 kB for 33^3) + lut_new, then the table is
 * freed before lut_old is allocated. */
static int lut_build_from_cube(uint32_t payload, uint32_t start)
{
    cc_t c;
    cc_stats_t st;
    FILE *f;
    char *buf;
    int n, i, ncubes = (int)(payload / LUT_CUBE_BYTES), rc;
    uint32_t sz = 0;

    memset(&st, 0, sizeof(st));
    cc_init(&c);
    if (FIO_GetFileSize(lut_cube_path(), &sz) != 0)
    {
        lut_log("lvlut: cannot stat %s\n", lut_cube_path());
        return -1;
    }
    f = FIO_OpenFile(lut_cube_path(), O_RDONLY);
    buf = malloc(2048);
    if (!f || !buf)
    {
        if (f) FIO_CloseFile(f);
        free(buf);
        lut_log("lvlut: cannot open %s\n", lut_cube_path());
        return -1;
    }
    while ((n = FIO_ReadFile(f, buf, 2048)) > 0)
        if (cc_feed(&c, buf, (uint32_t)n)) break;
    FIO_CloseFile(f);
    free(buf);
    rc = cc_finish(&c);
    if (rc)
    {
        lut_log("lvlut: %s: %s (entries %d of %d)\n", lut_cube_path(), cc_err_str(rc),
                (int)c.count, (int)c.expect);
        cc_free(&c);
        NotifyBox(4500, "cube: %s", cc_err_str(rc));
        return -1;
    }
    lut_log("lvlut: %s %dD n=%d stored=%d stride=%d bytes=%d clamped=%d\n", lut_cube_path(),
            c.kind, c.n, c.ne, c.stride, (int)sz, (int)c.clamped);

    free(lut_new); free(lut_old);
    lut_new = lut_old = NULL;
    lut_new = malloc(payload);
    if (!lut_new)
    {
        lut_log("lvlut: out of memory (need %d bytes)\n", (int)payload);
        cc_free(&c);
        return -1;
    }
    for (i = 0; i < ncubes; i++)
        cc_compose((const uint32_t *)(uintptr_t)(start + (uint32_t)i * LUT_CUBE_BYTES),
                   (uint32_t *)(lut_new + (uint32_t)i * LUT_CUBE_BYTES), LUT_WORDS, &c, &st);
    cc_free(&c);
    lut_log("lvlut: converted %d cube(s): in_clamped=%d y_sat=%d uv_sat=%d\n", ncubes,
            (int)st.in_clamped, (int)st.y_sat, (int)st.uv_sat);
    lut_old = malloc(payload);
    if (!lut_old)
    {
        lut_log("lvlut: out of memory for the backup (%d bytes)\n", (int)payload);
        free(lut_new);
        lut_new = NULL;
        return -1;
    }
    return 0;
}

static void lut_apply_priv(void *priv, int delta)
{
    if (tone_backup)
    {
        NotifyBox(4500, "Tone curve is applied: revert it first (double transform)");
        return;
    }

    struct patch p[LUT_MAX_CHUNKS];
    uint32_t payload, start, done;
    lut_file_t fi;
    memset(&fi, 0, sizeof fi);
    int rc = E_PATCH_OK, rc_res = 0, n = 0;

    (void)priv;
    (void)delta;

    if (lut_applied)
    {
        NotifyBox(2500, "LUT already applied");
        return;
    }
    if (lut_src_cube)
    {
        /* size of the produced cube set, not of the text file */
        payload = lut_cubes_all ? LUT_CUBE_BYTES * LUT_CUBES : LUT_CUBE_BYTES;
    }
    else
    {
        if (lut_probe_file(&fi) != 0)
        {
            NotifyBox(3500, "LUT file bad (see LVLUT.LOG)");
            lut_log_flush();
            return;
        }
        payload = fi.payload;
    }
    if (payload == LUT_CUBE_BYTES && !lut_cube_ok())
    {
        NotifyBox(3500, "lvlut.cube must be 0..2");
        lut_log_flush();
        return;
    }
    /* A single-cube file baked for another stock cube silently recolours the
     * wrong one (review L4): refuse when the header says so. */
    if (!lut_src_cube && payload == LUT_CUBE_BYTES && fi.has_hdr &&
        fi.slot_mask != (1u << (unsigned)lut_cube))
    {
        lut_log("lvlut: file baked for mask 0x%X, lvlut.cube=%d - refused\n",
                (unsigned)fi.slot_mask, (int)lut_cube);
        NotifyBox(4000, "LUT was baked for another cube\n(mask 0x%X, cube %d)",
                  (unsigned)fi.slot_mask, (int)lut_cube);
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
    if (lut_src_cube ? lut_build_from_cube(payload, start) != 0
                     : (lut_alloc(payload) != 0 || lut_load_file(&fi) != 0))
    {
        NotifyBox(3500, "LUT load failed");
        lut_log_flush();
        return;
    }
    if (!lut_payload_sane(lut_new, payload))
    {
        /* a foreign or truncated file: never write it over Canon's cube */
        NotifyBox(4500, "LUT payload rejected (not a cube)");
        lut_log("lvlut: payload rejected by sanity scan\n");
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
        /* Verify the WHOLE payload, not three probes: a patch that only half
         * landed used to be reported as "applied" and the user kept shooting
         * (review L1). memcmp over 187 kB is cheap next to the SD read. */
        int bad = (memcmp((const void *)(uintptr_t)start, lut_new, payload) != 0);
        lut_log("lvlut: verify full size=%d %s [0]=0x%08X [mid]=0x%08X [last]=0x%08X\n",
                (int)payload, bad ? "MISMATCH" : "ok", (unsigned)now[0],
                (unsigned)now[words / 2u], (unsigned)now[words - 1u]);
        if (bad)
        {
            int k;
            for (k = lut_chunk_count - 1; k >= 0; k--)
                unpatch_memory((uintptr_t)lut_chunk_addr[k]);
            lut_chunk_count = 0;
            NotifyBox(5000, "LUT apply FAILED verification - reverted");
        }
        else
        {
            lut_applied = 1;
            lut_payload_size = payload;
            /* The patch layer copied old/new values into its own buffers, so our
             * two payload-sized buffers are dead weight from here on (review L2). */
            free(lut_new); free(lut_old);
            lut_new = lut_old = NULL;
            NotifyBox(4000, "LUT applied (%d cubes, verified)", (int)(payload / LUT_CUBE_BYTES));
        }
    }
    else
    {
        NotifyBox(4000, "LUT apply failed rc=%d", rc);
    }
    lut_log_flush();
}

static void lut_apply_cube_priv(void *priv, int delta)
{
    if (tone_backup)
    {
        NotifyBox(4500, "Tone curve is applied: revert it first (double transform)");
        return;
    }

    (void)priv; (void)delta;
    lut_src_cube = 1;
    lut_apply_priv(0, 0);
    lut_src_cube = 0;
}

/* Convert the .cube to a .lut file on the card without touching the engine, so
 * the result can be reused (and shared) later via "Apply selected .lut". */
static void lut_convert_priv(void *priv, int delta)
{
    if (tone_backup)
    {
        NotifyBox(4500, "Tone curve is applied: revert it first (double transform)");
        return;
    }

    uint32_t area = lut_area_runtime();
    uint32_t payload = lut_cubes_all ? LUT_CUBE_BYTES * LUT_CUBES : LUT_CUBE_BYTES;
    uint32_t start;
    FILE *f;
    int i, ok;

    (void)priv; (void)delta;
    if (lut_applied) { NotifyBox(3500, "LUT: revert first"); return; }
    if (RECORDING)   { NotifyBox(3000, "LUT: stop recording first"); return; }
    if (!area || (!lut_cubes_all && !lut_cube_ok()))
    {
        NotifyBox(3500, "LUT: bad area/cube");
        lut_log("lvlut: convert refused (area=0x%08X)\n", (unsigned)area);
        lut_log_flush();
        return;
    }
    start = lut_cubes_all ? area : area + (uint32_t)lut_cube * LUT_CUBE_BYTES;
    for (i = 0; i < (int)(payload / LUT_CUBE_BYTES); i++)
        if (!lut_stock_ok(start + (uint32_t)i * LUT_CUBE_BYTES))
        {
            NotifyBox(3500, "LUT: cube %d not stock", i);
            lut_log("lvlut: convert refused, cube %d not stock\n", i);
            lut_log_flush();
            return;
        }
    if (lut_build_from_cube(payload, start) != 0)
    {
        NotifyBox(3500, "Convert failed (see LVLUT.LOG)");
        lut_log_flush();
        return;
    }
    f = FIO_CreateFile(LUT_FILE_CVT);
    ok = f && r8_fio_write_chunked(f, lut_new, payload) == (int)payload;
    if (f) FIO_CloseFile(f);
    free(lut_new); free(lut_old);
    lut_new = lut_old = NULL;
    lut_log("lvlut: wrote %s %d bytes ok=%d\n", LUT_FILE_CVT, (int)payload, ok);
    NotifyBox(4000, ok ? "Wrote " LUT_FILE_CVT : "Write failed: " LUT_FILE_CVT);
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
    if (RECORDING)
    {
        NotifyBox(3000, "LUT: stop recording first");
        return;
    }
    {
        int failed = 0;
        for (i = lut_chunk_count - 1; i >= 0; i--)
            if (unpatch_memory((uintptr_t)lut_chunk_addr[i]) != E_PATCH_OK)
                failed++;
        lut_log("lvlut: revert chunks=%d size=%d failed=%d\n", lut_chunk_count,
                (int)lut_payload_size, failed);
        if (failed)
        {
            /* Some patch was overwritten: keep the bookkeeping so a retry is
             * possible, and stop claiming success (review L6). */
            NotifyBox(4000, "LUT revert: %d chunk(s) failed", failed);
        }
        else
        {
            lut_applied = 0;
            lut_chunk_count = 0;
            NotifyBox(3000, "LUT reverted");
        }
    }
    lut_log_flush();
}

static void lut_status_priv(void *priv, int delta)
{
    uint32_t sz = 0, csz = 0;
    int have = (FIO_GetFileSize(lut_file_path(), &sz) == 0);
    int hcub = (FIO_GetFileSize(lut_cube_path(), &csz) == 0);

    (void)priv;
    (void)delta;
    NotifyBox(5000, "LUT %s cube=%d lut=%s(%d) .cube=%s(%d)",
              lut_applied ? "ON" : "off", lut_cube,
              have ? "ok" : "missing", (int)sz, hcub ? "ok" : "missing", (int)csz);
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
/* The 1D tone table's real format is not proven (review T1/T3/T5) and writing a
 * stale runtime address was a way to corrupt RAM (T1). Until a hardware dump
 * settles it, the tone path is opt-in and refuses to run next to a cube LUT. */
static CONFIG_INT("lvlut.tone.expert", lut_tone_expert, 0);
static uint32_t tone_addr_live;

static int tone_addr_ok(void)
{
    uint32_t a = (uint32_t)lut_tone_addr;

    /* Only normal RAM windows (0x0000_0000-0x3FFF_FFFF, cached or uncached alias).
     * The previous test allowed everything below 0xF0000000, i.e. ROM (0xE...),
     * MMIO (0xD...) and the 0xC... alias - writing a tone LUT there corrupts
     * firmware or hardware registers, and a negative value in the .cfg slipped
     * through the old cast unchecked. */
    if (lut_tone_addr < 0) return 0;
    return a >= 0x00010000u && a < 0x40000000u && (a & 3u) == 0;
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

    if (!lut_tone_expert)
    {
        NotifyBox(5000, "Tone curve is EXPERIMENTAL\nset lvlut.tone.expert = 1");
        return;
    }
    if (tone_backup)
    {
        NotifyBox(3000, "Tone curve already applied");
        return;
    }
    if (lut_applied)
    {
        /* both paths carry the same CLog3->CLog2 transform: applying both
         * double-grades the footage (review T4) */
        NotifyBox(4500, "Revert the 3D LUT first (double transform)");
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
    /* the table may be read through another window / by the other core: make the
     * write visible instead of leaving it in D-cache (review L9) */
    dcache_clean_multicore((uint32_t)lut_tone_addr, TONE_BYTES);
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
    if (RECORDING)
    {
        NotifyBox(3000, "Tone curve: stop recording first");
        return;
    }
    if (memcmp((const void *)(uintptr_t)tone_addr_live, lut_tone_table, TONE_BYTES) != 0)
    {
        /* firmware rebuilt the table (mode/Picture Style change): restoring our
         * backup over whatever lives there now would corrupt an unknown object */
        free(tone_backup);
        tone_backup = NULL;
        lut_log("lvlut: tone revert: memory no longer ours at 0x%08X, skipped\n",
                (unsigned)tone_addr_live);
        lut_log_flush();
        NotifyBox(4000, "Tone curve was replaced by the camera - not reverted");
        return;
    }
    memcpy((void *)(uintptr_t)tone_addr_live, tone_backup, TONE_BYTES);
    dcache_clean_multicore(tone_addr_live, TONE_BYTES);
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
                .max     = 2,
                .choices = (const char *[]) { "CLog3 (look.*)", "CLog2 (clog2.*)", "Converted (cube.lut)" },
                .help    = "Which .lut / .cube the Apply actions use.",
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
                .name   = "Apply .cube (convert here)",
                .select = lut_apply_cube_priv,
                .help   = "Read ML/LUT/look.cube (or clog2.cube) and apply it, no PC step.",
                .help2  = "1D or 3D .cube, 3D up to 33^3 (65^3/129^3 are decimated). The "
                          "camera composes it onto Canons own cube, like lut_make.py. "
                          "Bad size, short file or syntax error: refused, nothing written.",
            },
            {
                .name   = "Convert .cube -> cube.lut",
                .select = lut_convert_priv,
                .help   = "Convert the .cube to ML/LUT/cube.lut without applying it.",
            },
            {
                .name    = "Cubes written",
                .priv    = &lut_cubes_all,
                .max     = 1,
                .choices = (const char *[]) { "Selected only", "All 3 (safe)" },
                .help    = "For .cube sources: write all three stock cubes or only lvlut.cube.",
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
    if (FIO_GetFileSize("ML/SETTINGS/LVLUT_CUBE.RUN", &sz) == 0)
    {
        lut_apply_cube_priv(0, 0);      /* same, but from ML/LUT/look.cube */
    }
    else if (FIO_GetFileSize("ML/SETTINGS/LVLUT.RUN", &sz) == 0)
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
    uint32_t sz = 0;

    /* Register menus only - no malloc, no task_create here. */
    menu_add("Movie", log2_menu, COUNT(log2_menu));
    menu_add("Movie", lut_menu, COUNT(lut_menu));
    lut_boot_work_pending = 1;
    lut_boot_ticks = 0;

#ifdef LVLUT_QEMU_TEST
    if (FIO_GetFileSize("ML/SETTINGS/LVLUT_CUBE.RUN", &sz) == 0)
    {
        lut_apply_cube_priv(0, 0);
        lut_boot_work_pending = 0;
    }
    else if (FIO_GetFileSize("ML/SETTINGS/LVLUT.RUN", &sz) == 0)
    {
        lut_apply_priv(0, 0);
        lut_boot_work_pending = 0;
    }
#else
    (void)sz;
#endif
    return 0;
}

static void lut_tone_revert_priv(void *priv, int delta);

static unsigned int lut_deinit(void)
{
    if (!RECORDING)
    {
        if (lut_applied) lut_revert_priv(0, 0);
        if (tone_backup) lut_tone_revert_priv(0, 0);
    }
    if (lut_new) { free(lut_new); lut_new = NULL; }
    if (lut_old) { free(lut_old); lut_old = NULL; }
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
    MODULE_CONFIG(lut_cubes_all)
    MODULE_CONFIG(lut_file_sel)
    MODULE_CONFIG(lut_tone_addr)
    MODULE_CONFIG(lut_tone_expert)
    MODULE_CONFIG(lut_log_on)
MODULE_CONFIGS_END()
