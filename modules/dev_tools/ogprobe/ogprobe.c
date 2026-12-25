/* Read-only Open Gate probe for Canon EOS R8 1.5.0 (core log, menu, lifecycle). */
#include "ogprobe_internal.h"

static CONFIG_INT("ogprobe.runs", og_runs, 0);
int ogp_runs_get(void) { return og_runs; }
void ogp_runs_inc(void) { og_runs = og_runs + 1; }

char ogp_buf[49152];
int ogp_truncated;

void ogp_flush(void)
{
    FILE *f = FIO_CreateFile(FP_LOG);
    if (!f) return;
    FIO_WriteFile(f, ogp_buf, (int)strlen(ogp_buf));
    FIO_CloseFile(f);
}

void ogp_log(const char *fmt, ...)
{
    va_list ap;
    int room = (int)sizeof(ogp_buf) - (int)strlen(ogp_buf) - 2;
    if (room <= 0)
    {
        /* Never lose lines without a trace: leave one visible marker, then stop.
         * (The buffer is flushed by rewriting the file, so appending is the only
         * option and the earlier content is worth more than later lines.) */
        if (!ogp_truncated)
        {
            static const char mark[] = "*** LOG TRUNCATED: probe buffer full, later lines lost ***\n";
            size_t m = sizeof(mark) - 1;
            if (m + 1 < sizeof(ogp_buf))
            {
                memcpy(ogp_buf + sizeof(ogp_buf) - m - 1, mark, m);
                ogp_buf[sizeof(ogp_buf) - 1] = '\0';
            }
            ogp_truncated = 1;
        }
        return;
    }
    va_start(ap, fmt);
    vsnprintf(ogp_buf + strlen(ogp_buf), room, fmt, ap);
    va_end(ap);
    {
        size_t n = strlen(ogp_buf);
        if (n + 1 < sizeof(ogp_buf)) { ogp_buf[n] = '\n'; ogp_buf[n + 1] = '\0'; }
    }
}

#define RD32(a) (*(volatile uint32_t *)(a))
#define RD16(a) (*(volatile uint16_t *)(a))
#define RD8(a)  (*(volatile uint8_t *)(a))

int ogp_plausible_ptr(uint32_t v)
{
    /* DIGIC X uncached DRAM pointers carry bit 0x40000000 (e.g. 0x41522F20 for
     * the live SensorDriver CMOS/DIGIC register buffers). Accept cached
     * (0x00001000..0x1FFFFFFF) and uncached (0x40001000..0x5FFFFFFF) DRAM. */
    uint32_t p = v & ~0x40000000u;
    return p >= 0x00001000u && p < 0x20000000u;
}

/* ROM addresses are outside plausible_ptr()'s range; the descriptor bank lives
 * in ROM, so it needs its own check. */
int ogp_rom_ptr(uint32_t v)
{
    return v >= 0xE0000000u && v < 0xE4000000u && (v & 1u) == 0;
}

/* Canon objects start with a pointer to an ASCII type name in ROM
 * (e.g. 0xE22EB35C -> "StateObject", 0xE22F1EF0 -> "ImageSchedulerState").
 * Printing it makes every hardware log self-naming. */
/* Decode up to 24 chars of a ROM ASCII string. */
void ogp_ascii(uint32_t addr, char *out, int cap)
{
    int i;
    if (cap < 2) { out[0] = 0; return; }
    for (i = 0; i < cap - 1; i++)
    {
        char c = (char)RD8(addr + (uint32_t)i);
        out[i] = c;
        if (c == 0) break;
    }
    out[i] = 0;
}

void ogp_tag(uint32_t obj, const char *what)
{
    uint32_t tp = RD32(obj);
    char buf[25];
    int i;
    if (!ogp_rom_ptr(tp))
    {
        ogp_log("   %s type: (0x%08X not a ROM pointer)", what, (unsigned)tp);
        return;
    }
    for (i = 0; i < 24; i++)
    {
        char c = (char)RD8(tp + (uint32_t)i);
        buf[i] = c;
        if (c == 0) break;
    }
    if (i == 24) buf[24] = 0;
    ogp_log("   %s type: \"%s\" (0x%08X)", what, buf, (unsigned)tp);
    /* A StateObject header carries its class name in the next word. */
    if (strcmp(buf, "StateObject") == 0)
    {
        uint32_t cls = RD32(obj + 0x04);
        if (ogp_rom_ptr(cls))
        {
            char cb[25];
            ogp_ascii(cls, cb, sizeof(cb));
            ogp_log("     class: \"%s\" (0x%08X)", cb, (unsigned)cls);
        }
    }
}


int ogp_prop_get(uint32_t prop, void **ptr, uint32_t *len)
{
    typedef int (*t)(uint32_t, void **, uint32_t *);
    return ((t)(0xE085B5FAu | 1u))(prop, ptr, len);
}

void ogp_dump_block(uint32_t base, int words, const char *title)
{
    int i;
    ogp_log("  -- %s @0x%08X --", title, (unsigned)base);
    for (i = 0; i < words; i += 4)
    {
        ogp_log("   +0x%02X: %08X %08X %08X %08X",
           (unsigned)(i * 4),
           (unsigned)RD32(base + i * 4 + 0),
           (unsigned)RD32(base + i * 4 + 4),
           (unsigned)RD32(base + i * 4 + 8),
           (unsigned)RD32(base + i * 4 + 12));
    }
}

void ogp_probe(void)
{
    int total = 0, freem = 0;
    uint32_t blk = 0x00016030u;
    uint32_t obj = RD32(blk + 0x00);
    uint32_t a   = RD32(blk + 0x14);
    uint32_t b   = RD32(blk + 0x18);
    uint32_t c   = RD32(blk + 0x1C);

    ogp_buf[0] = '\0';
    ogp_truncated = 0;
    og_runs = og_runs + 1;
    ogp_log("==== OGPROBE run #%d  t=%d ms ====", og_runs, (int)get_ms_clock());
    GetMemoryInformation(&total, &freem);
    ogp_log("mem total=%d free=%d", total, freem);
    ogp_log("mode: movie=%d shooting_mode=%d custom=%d", is_movie_mode() ? 1 : 0,
       shooting_mode, shooting_mode_custom);
    ogp_log("video: res=%d fps=%d crop=%d lv_movie_select=%d",
       video_mode_resolution, video_mode_fps, video_mode_crop, lv_movie_select);
    ogp_log("lv: dispsize=%d disp_mode=%d mirror_down=%d hdmi=%d",
       lv_dispsize, lv_disp_mode, mirror_down, hdmi_code);

    ogp_dump_block(blk, 20, "SensorDriverState global block 0x16030");

    ogp_log("  *(0x16030)=0x%08X  *(0x16054)=0x%08X  *(0x16068)=%d",
       (unsigned)obj, (unsigned)RD32(blk + 0x24), (int)RD32(blk + 0x38));

    if (ogp_plausible_ptr(obj))
    {
        ogp_log("  -- registry object fields --");
        ogp_log("   +0x14 inputs=%d  +0x18 states=%d  +0x1C live=%d",
           (int)RD32(obj + 0x14), (int)RD32(obj + 0x18), (int)RD32(obj + 0x1C));
    }
    else
    {
        ogp_log("  registry object is NULL / not a pointer (0x%08X)", (unsigned)obj);
    }

    if (ogp_plausible_ptr(a)) ogp_dump_block(a, 16, "trace ring A (block+0x14)");
    if (ogp_plausible_ptr(b)) ogp_dump_block(b, 16, "trace ring B (block+0x18)");
    if (ogp_plausible_ptr(c)) ogp_dump_block(c, 16, "trace ring C (block+0x1C)");
    ogp_flush();

    ogp_log("  -- ImgSche state --");
    ogp_log("   *(0x00017908)=%d (0x%08X)", (int)RD32(0x00017908u), (unsigned)RD32(0x00017908u));
    ogp_log("   *(0x00017934)=%d", (int)RD32(0x00017934u));

    /* Call the three ShootVsizeSetting lookups directly: they are pure
     * (mode, subarg) -> constant with no side effects, so this confirms the
     * static decode on the real camera without writing anything. Modes 1 and 4
     * are invalid (assert), so only the valid ones are probed. */
    {
        static const int modes[6] = { 0, 2, 3, 5, 6, 7 };
        int mi, si;
        int (*vsize)(int, int) = (int (*)(int, int))0xE0C9C0EB;
        int (*lb)(int, int)    = (int (*)(int, int))0xE0C9BDA5;
        int (*lc)(int, int)    = (int (*)(int, int))0xE0C9BDE9;
        ogp_log("  -- ShootVsizeSetting live results (mode, subarg -> A/B/C) --");
        for (mi = 0; mi < 6; mi++)
        {
            for (si = 0; si < 8; si++)
            {
                ogp_log("   m=%d s=%d -> %d %d %d", modes[mi], si,
                   vsize(modes[mi], si), lb(modes[mi], si), lc(modes[mi], si));
            }
        }
    }
    ogp_flush();

    /* Prima::SensorDriver API table (see the plan, Round 34): a 24-slot
     * (handler, context) table. Read-only. */
    {
        uint32_t drv = 0x0000869Cu;
        uint32_t obj = RD32(drv + 0x00);
        int i;
        ogp_log("  -- Prima::SensorDriver block 0x869C --");
        ogp_log("   object=0x%08X", (unsigned)obj);
        if (ogp_plausible_ptr(obj)) ogp_tag(obj, "SensorDriver object");
        for (i = 0; i < 6; i++)
        {
            ogp_log("   fn[%d]=0x%08X ctx[%d]=0x%08X", i,
               (unsigned)RD32(drv + 0x04 + 4 * i), i,
               (unsigned)RD32(drv + 0x6C + 4 * i));
        }
        if (ogp_plausible_ptr(obj))
        {
            /* Cover +0x00..+0x9F: the +0x80 field is the round-49 lead
             * (two wrappers store 23/24 there), so it must appear in logs. */
            ogp_dump_block(obj, 40, "SensorDriver object");
            ogp_log("   object+0x80 = %d (0x%08X)", (int)RD32(obj + 0x80),
               (unsigned)RD32(obj + 0x80));
        }
        {
            uint32_t ctx0 = RD32(drv + 0x6C);
            /* Emitted unconditionally: on a build/mode where the context is not
             * readable the log still shows the section and the reason, so the
             * presence of the marker is a testable contract. */
            ogp_dump_dram_bufs(ctx0);
            if (ogp_plausible_ptr(ctx0))
            {
                uint32_t sub_a = RD32(ctx0 + 0x00);
                uint32_t sub_b = RD32(ctx0 + 0x04);
                ogp_tag(ctx0, "ctx[0]");
                ogp_dump_block(ctx0, 40, "ctx[0] object (shared by all handlers)");
                if (ogp_plausible_ptr(sub_a))
                {
                    ogp_tag(sub_a, "sub-object A");
                    ogp_dump_block(sub_a, 64, "ctx sub-object A (ctx+0x00)");
                    ogp_scan_cmd_words(sub_a, 128, "sub-object A");
                }
                if (ogp_plausible_ptr(sub_b))
                {
                    uint32_t desc = RD32(sub_b + 0x10);
                    ogp_tag(sub_b, "sub-object B");
                    ogp_dump_block(sub_b, 32, "ctx sub-object B (ctx+0x04, ImgSche-linked)");
                    if (ogp_rom_ptr(desc))
                        ogp_dump_block(desc, 16, "ImgSche shoot-init descriptor (sub_b+0x10)");
                    else
                        ogp_log("   (sub_b+0x10 = 0x%08X not a ROM pointer)", (unsigned)desc);
                }
            }
        }
    }
    ogp_flush();

    /* Movie recording-size table: 41 records, 20 bytes each (see the plan,
     * Round 2.16). Dumped so the camera log can be correlated with the size
     * Canon actually records. Read-only. */
    {
        uint32_t tbl = 0xE1F80BACu;
        int i;
        ogp_log("  -- movie size table @0xE1F80BAC (41 x 20 bytes) --");
        for (i = 0; i < 41; i++)
        {
            uint32_t r = tbl + (uint32_t)i * 20;
            ogp_log("   [%d] %d x %d  code=%d idx=%d/%d", i,
               (int)RD32(r + 0), (int)RD32(r + 4), (int)RD32(r + 8),
               (int)RD32(r + 12), (int)RD32(r + 16));
        }
    }
    ogp_flush();

    ogp_dump_lvcap_state();
    ogp_dump_props();
    ogp_dump_ogate_globals();
    ogp_flush();
    ogp_dump_candidates();

    ogp_log("  -- 0xE138A330 entry pair --");
    ogp_log("   0xE138A330=0x%08X  0xE138A334=0x%08X",
       (unsigned)RD32(0xE138A330u), (unsigned)RD32(0xE138A334u));

    ogp_log("==== end ====\n");
    ogp_flush();
}

/* Dual ISO feasibility probe (READ ONLY).
 *
 * Static analysis (analysis/R8_DUAL_ISO_FEASIBILITY.md) found the DIGIC X
 * equivalent of the old ADTG path: ISO/gain reaches the sensor as a list of
 * {addr, 20-bit value} pairs, and the builder at 0xE0B71B60..0xE0B71C40 reads
 * two ROM tables (0xE10362D8+0x48, 0xE103B820) plus per-mode pointer tables in
 * RAM at 0x0010D0F8 (+/- 0x28/0x50/0x78).
 *
 * Which entry actually carries ISO is not knowable statically - it depends on
 * what Canon rewrites per frame. So: dump the same blocks at two ISO settings
 * and diff the logs. Any entry that changes with ISO is a dual ISO candidate.
 */
#define DI_PROBE_ISO_TABLE_B   0x0010D0F8u  /* per-sensor-mode gain pointer table */
#define DI_PROBE_ROM_A         0xE103B820u
#define DI_PROBE_ROM_B         0xE1036320u
#define DI_PROBE_RAM_A         0x14D00000u
#define DI_PROBE_RAM_B         0x14F00000u

static void og_menu_run(void *priv, int delta)
{
    (void)priv;
    (void)delta;
    ogp_probe();
    NotifyBox(3000, "OG probe written to\nML/LOGS/OGPROBE.LOG");
}

static struct menu_entry og_menu[] = {
    {
        .name   = "CLog 1D tone table scan",
        .select = ogp_clog_tone_scan_run,
        .help   = "Read-only: find the 512-entry 1D tone LUT the develop path uses.",
        .help2  = "A log curve belongs in this 1D layer, not in the 25^3 colour cube "
                  "(see analysis/CLOG2_ON_R8.md section 9).",
    },
    {
        .name   = "CRX algsmgr probe (Phase 0)",
        .select = ogp_crx_algsmgr_probe_run,
        .help   = "Read manager, clear encoder-init flag, encode 1 lossless frame.",
        .help2  = "Refused while recording; 8 s timeout. See analysis/R8_CRAW_INTO_MLVLITE_PLAN.md.",
    },
    {
        .name   = "OG probe dump (read only)",
        .select = og_menu_run,
        .help   = "Dump SensorDriverState state to ML/LOGS/OGPROBE.LOG. Writes nothing.",
    },
    {
        .name   = "Prop dry run (mode 3)",
        .select = ogp_dump_prop_dryrun_run,
        .help   = "List properties ML would write while prop.mode = 3 (nothing is written).",
    },
    {
        .name   = "Prop length table (read only)",
        .select = ogp_dump_prop_lengths_run,
        .help   = "Dump Canon length + value for every property ML wants to write.",
    },
    {
        .name   = "Prop write test (all)",
        .select = ogp_dump_prop_write_test_run,
        .help   = "Write PROP_MOVIE_POWER_SAVE_STANDBY_SETTING, read it back, restore.",
        .help2  = "Proves whether CONFIG_PROP_REQUEST_CHANGE actually reaches Canon.",
    },
    {
        .name   = "LVAE / AE probe (ETTR)",
        .select = ogp_dump_lvae_run,
        .help   = "Dump LVAE_STRUCT (0x117C00). Run at EV 0/ISO 100, then EV+1/ISO 400.",
    },
    {
        .name   = "CRX MLV writer selftest",
        .select = ogp_crx_mlv_selftest_run,
        .help   = "Write a real MLV with CRX-class frames; verify with tools/crx_pack.py dump.",
    },
    {
        .name   = "CRX ctx snapshot",
        .select = ogp_crx_ctx_snapshot_run,
        .help   = "3-point test: movie LV / after 1 still photo / back in movie LV.",
    },
    {
        .name   = "CRX encode dry-run",
        .select = ogp_crx_dry_run_run,
        .help   = "Resolve + validate the one-frame CRX encode path; calls nothing.",
    },
    {
        .name   = "CRX probe",
        .select = ogp_dump_crx_run,
        .help   = "Read-only: which CRX ids are usable (mode 1/2) and their geometry.",
        .help2  = "EncSet @0xE088F66C takes the frame address at params+0x18.",
    },
    {
        .name   = "RAW path probe",
        .select = ogp_dump_raw_path_run,
        .help   = "Read-only dump: IMAGER Mem1, Mem1 desc, enc cfg, 8/10-bit flags.",
        .help2  = "Mem1 addr = where Canon DMAs RAW frames (0xE02F8D3E).",
    },
    {
        .name   = "OG 10-bit RAM probe",
        .select = ogp_dump_og10_ram_run,
        .help   = "Dump Region 3/4 table & MemoryNavigator RAM (8-bit vs 10-bit HDR PQ).",
    },
    {
        .name   = "4K 50/60p RAM probe",
        .select = ogp_dump_hfr_ram_run,
        .help   = "Read-only dump of live 4K 50/60p row, slot, CMOS/DIGIC blobs & timing.",
    },
    {
        .name   = "Dual ISO probe (read only)",
        .select = ogp_dump_dual_iso_run,
        .help   = "Dump CMOS gain tables. Run at ISO 100, then ISO 1600, and diff the log.",
    },
};

static unsigned int og_init(void)
{
    uint32_t sz = 0;
    /* ZERO task_create() and ZERO FIO in MODULE_INIT by default. */
    menu_add("Debug", og_menu, COUNT(og_menu));
#ifdef OGPROBE_BOOT_RUN
    if (lv && !RECORDING)
    {
        if (FIO_GetFileSize("ML/SETTINGS/OGPROBE.RUN", &sz) == 0)
            ogp_probe();
        if (FIO_GetFileSize("ML/SETTINGS/DUALISO_PROBE.RUN", &sz) == 0)
            ogp_dump_dual_iso_run(0, 0);
        if (FIO_GetFileSize("ML/SETTINGS/OGPROBE_CRX.RUN", &sz) == 0)
            ogp_dump_crx_run(0, 0);
        if (FIO_GetFileSize("ML/SETTINGS/CRAWCTX.RUN", &sz) == 0)
            ogp_crx_ctx_snapshot_run(0, 0);
        if (FIO_GetFileSize("ML/SETTINGS/OGPROBE_CRXDRY.RUN", &sz) == 0)
            ogp_crx_dry_run_run(0, 0);
        if (FIO_GetFileSize("ML/SETTINGS/OGPROBE_MLV.RUN", &sz) == 0)
            ogp_crx_mlv_selftest_run(0, 0);
    }
#else
    (void)sz;
#endif
    return 0;
}

static unsigned int og_deinit(void)
{
    return 0;
}

MODULE_CBRS_START()
    MODULE_CBR(CBR_SECONDS_CLOCK, ogp_tone_scan_cbr, 0)
MODULE_CBRS_END()

MODULE_INFO_START()
    MODULE_INIT(og_init)
    MODULE_DEINIT(og_deinit)
MODULE_INFO_END()

MODULE_CONFIGS_START()
    MODULE_CONFIG(og_runs)
MODULE_CONFIGS_END()
