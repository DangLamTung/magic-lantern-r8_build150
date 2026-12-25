/* Stage logs, film-look bridge reader, capture dump & IBus probe for yuvhook. */
#include "yh_internal.h"

static char yh_arm_logbuf[1024];
static int  yh_arm_log_n;

void yh_log_mem(const char *tag, int rc_res, int rc)
{
    /* Printed by the menu path, not from the handler. */
    char b[160];
    snprintf(b, sizeof(b),
             "%s rc_res=%d rc=%d irqoff_us=%d hook@%08X=%08X %08X",
             tag, rc_res, rc, (int)mmu_patch_max_irqoff_us,
             (unsigned)YH_HOOK_ADDR, (unsigned)yh_rd32(YH_HOOK_ADDR),
             (unsigned)yh_rd32(YH_HOOK_ADDR + 4u));
    NotifyBox(4000, "%s", b);
}

/* Build the replay stub for the logging site. Layout: push(2) | stmdb(4) |
 * mov sl,r1(2) | ldr.w pc(4) | literal(4) = 16 bytes. */

void yh_arm_log_reset(void)
{
    yh_arm_log_n = 0;
    yh_arm_logbuf[0] = 0;
}

/* Breadcrumbs are buffered in RAM and only written when LiveView is off.
 * yh_arm() runs ~5 s after boot (auto-arm), i.e. while the body is already
 * streaming at 50 fps; a synchronous FAT32 write there is the documented cause of
 * Prima::SensorDriverState.c:2858 (INT-10h) - it is exactly what CRASH39/40 show,
 * with the crash timestamp equal to the arm timestamp. */
static volatile int yh_arm_log_dirty;

void yh_arm_log_flush(void)
{
    FILE *f;
    uint32_t fl;
    int dirty, len;

    if (lv) return;
    fl = cli();
    dirty = yh_arm_log_dirty;
    len = yh_arm_log_n;
    yh_arm_log_dirty = 0;
    sei(fl);
    if (!dirty) return;

    f = FIO_CreateFile("ML/LOGS/YUVHOOK_ARM.LOG");
    if (!f)
    {
        yh_arm_log_dirty = 1;
        return;
    }
    FIO_WriteFile(f, yh_arm_logbuf, len);
    FIO_CloseFile(f);
}

void yh_arm_log(const char *stage, int rc)
{
    int n;
    /* Two tasks call this (the hook-side arm and the shoot CBR), so serialise the
     * append: unlocked snprintf into the same buffer produced the truncated
     * "m2m_67_7_m0 r" line seen in YUVHOOK_ARM.LOG (review H6). */
    uint32_t flags = cli();
    n = snprintf(yh_arm_logbuf + yh_arm_log_n,
                     sizeof(yh_arm_logbuf) - (size_t)yh_arm_log_n,
                     "%s rc=%d lv=%d rec=%d armed=%d\n",
                     stage, rc, (int)lv, (int)RECORDING, (int)yh_armed);
    if (n > 0 && yh_arm_log_n + n < (int)sizeof(yh_arm_logbuf)) yh_arm_log_n += n;
    yh_arm_log_dirty = 1;
    sei(flags);
    /* Never perform SD card FIO from inside Canon's develop hook or while recording. */
    if (!yh_busy && !RECORDING)
        yh_arm_log_flush();
}

void yh_auto_flush(void);


/* Film-sim bridge: ML/SETTINGS/yuvhook.fs is written by fsgui whenever a .fs
 * recipe is saved or loaded, and carries the recipe's own GRAIN / HALATION.
 * Applying it here (in the log task, never in Canon's hook) makes grain and
 * halation part of the film simulation instead of two unrelated settings. */
#include <bmp.h>

static MENU_SELECT_FUNC(yh_sel_disarm);
int yh_arm(const char *why);

/* Free the per-shot buffers only when the hook is not inside them. The hook runs
 * in Canon's task on the other core, so the caller must hand off the CPU after
 * clearing yh_armed and wait for yh_busy to fall (review c-1). */

/* Release parked buffers as soon as the hook is idle. This must NOT depend on yh_armed:
 * a park happens after disarm, so waiting for the next disarm meant buffers sat in RAM for
 * as long as the body stayed in Movie mode - the CRASH41/42 situation (review R3-2). */

void yh_read_film_look(void)
{
    static char seen[96];
    char buf[96];
    FILE *f;
    int n;
    unsigned i;

    if (RECORDING || yh_busy) return;
    f = FIO_OpenFile("ML/SETTINGS/yuvhook.fs", O_RDONLY);
    if (!f) return;
    n = FIO_ReadFile(f, buf, (int)sizeof buf - 1);
    FIO_CloseFile(f);
    if (n <= 0) return;
    buf[n] = 0;
    if (n == (int)strlen(seen) && memcmp(buf, seen, (size_t)n) == 0) return;
    memcpy(seen, buf, (size_t)n);            /* same recipe: nothing to do */
    seen[n] = 0;

    for (i = 0; i + 4u < (unsigned)n; )
    {
        int *dst = NULL;
        int val = 0;
        if (!strncmp(buf + i, "grain=", 6))         dst = (int *)&yh_grain;
        else if (!strncmp(buf + i, "hal=", 4))      dst = (int *)&yh_hal;
        else if (!strncmp(buf + i, "hal_radius=", 11)) dst = (int *)&yh_hal_radius;
        else if (!strncmp(buf + i, "apply=", 6))    dst = (int *)&yh_apply_on;
        if (dst)
        {
            unsigned j = i;
            while (j < (unsigned)n && buf[j] != '=') j++;
            j++;
            while (j < (unsigned)n && buf[j] >= '0' && buf[j] <= '9')
                val = val * 10 + (buf[j++] - '0');
            *dst = val;
            i = j;
        }
        else
        {
            while (i < (unsigned)n && buf[i] != '\n') i++;
            i++;
        }
    }
    /* The film-sim switch is the hook switch: ON installs the patch, OFF removes
     * it, so nothing of ours is left inside Canon's JPEG path when it is off. */
    if (!RECORDING && !yh_busy)
    {
        if (yh_apply_on && !yh_armed)
        {
            yh_arm_log("film-look: arming", 0);
            yh_arm("film-look");
        }
        else if (!yh_apply_on && yh_armed)
        {
            yh_arm_log("film-look: disarming", 0);
            yh_disarm();
            yh_free_buffers();
        }
    }
}

/* Every second: give the stills buffers back as soon as the body is in Movie mode.
 * CRASH65/66 were System::Memory.c:278 out-of-memory with pch=65..70/96, i.e. ogate's
 * patch pages could not be allocated because yuvhook was still holding ~1 MB of stills
 * scratch + strip. Relying on the shoot CBR alone is not enough - it does not run while
 * the camera sits in Movie mode idle. */


const char *yh_tag_name(uint32_t t)
{
    if (t == YH_TAG_SET) return "SetJpegEncodePath";
    return "?";
}

/* Write the whole capture to `f`. Shared by the menu action and by the boot
 * self-test, so the exact bytes the analyser sees are produced by the same code
 * either way. */
void yh_dump_capture(FILE *f)
{
    char line[256];
    int i, k, n = 0;

    n = snprintf(line, sizeof(line),
                  "yuvhook: armed=%d calls=%d caps=%d selftest=%d cpacr=%08X hook=%08X %08X "
                  "irqoff_us=%d\n",
                  (int)yh_armed, (int)yh_calls, (int)yh_ncap, (int)yh_selftest_rc,
                  (unsigned)yh_cpacr, (unsigned)yh_rd32(YH_HOOK_ADDR),
                  (unsigned)yh_rd32(YH_HOOK_ADDR + 4u), (int)mmu_patch_max_irqoff_us);
    FIO_WriteFile(f, line, n);
    n = snprintf(line, sizeof(line),
                 "yuvhook apply: on=%d fmt=%d graded=%d seen=%d last_rc=%d last_ms=%d addr=%08X "
                 "geom=%dx%d stride=%d grain=%d hal=%d scr=%dKB "
                 "read_ms=%d kernel_ms=%d write_ms=%d win=%08X l1=%08X m2m=%d "
                 "budget=%d hal_ms=%d hal_skip=%d cut=%d sleeps=%d sleep_ms=%d tick=%d\n",
                 (int)yh_apply_on, (int)yh_fmt, (int)yh_applied, (int)yh_apply_seen,
                 (int)yh_apply_rc, (int)yh_apply_ms, (unsigned)yh_apply_addr,
                 (int)yh_width, (int)yh_height, (int)yh_stride,
                 (int)yh_grain, (int)yh_hal, (int)(yh_scratch_sz / 1024u),
                 (int)yh_ms_read, (int)yh_ms_kernel, (int)yh_ms_write,
                 (unsigned)yh_win_base, (unsigned)yh_win_desc, (int)yh_m2m_last_err,
                 (int)yh_budget_ms, (int)yh_hal_pass_ms, (int)yh_hal_skipped,
                 (int)yh_budget_hits, (int)yh_sleeps, (int)yh_sleep_ms,
                 (int)yh_sleep_tick_ms);
    FIO_WriteFile(f, line, n);

    for (i = 0; i < yh_ncap && i < YH_CAP_MAX; i++)
    {
        struct yh_cap *c = &yh_caps[i];
        n = snprintf(line, sizeof(line),
                     "-- cap#%d param=%08X path=%d tag=%08X (%s) ms=%d cpacr=%08X\n",
                     (int)c->seq, (unsigned)c->param, (int)c->path_id,
                     (unsigned)c->tag, yh_tag_name(c->tag), (int)c->ms,
                     (unsigned)c->cpacr);
        FIO_WriteFile(f, line, n);

        for (k = 0; k < YH_PARAM_WORDS; k += 4)
        {
            int off = snprintf(line, sizeof(line), "   [%02d]", k);
            int j;
            for (j = 0; j < 4 && k + j < YH_PARAM_WORDS; j++)
                off += snprintf(line + off, sizeof(line) - off, " %08X",
                                (unsigned)c->w[k + j]);
            off += snprintf(line + off, sizeof(line) - off, "\n");
            FIO_WriteFile(f, line, off);
        }
        /* Only the words that Canon changed are interesting; print them compactly. */
        {
            int off = 0, shown = 0;
            off += snprintf(line + off, sizeof(line) - off, "   after:");
            for (k = 0; k < YH_PARAM_WORDS; k++)
            {
                if (c->w_after[k] == c->w[k]) continue;
                if (shown >= 6) break;
                off += snprintf(line + off, sizeof(line) - off, " [%02d]=%08X->%08X",
                                k, (unsigned)c->w[k], (unsigned)c->w_after[k]);
                shown++;
            }
            if (!shown) off += snprintf(line + off, sizeof(line) - off, " (unchanged)");
            off += snprintf(line + off, sizeof(line) - off, "\n");
            FIO_WriteFile(f, line, off);
        }
        for (k = 0; k < YH_GL_N; k++)
        {
            int off = snprintf(line, sizeof(line), "   glob [%d] %s:", k, yh_globals[k].name);
            int j;
            for (j = 0; j < YH_GL_WORDS && off < (int)sizeof(line) - 12; j++)
                off += snprintf(line + off, sizeof(line) - off, " %08X",
                                (unsigned)c->gl[k][j]);
            off += snprintf(line + off, sizeof(line) - off, "\n");
            FIO_WriteFile(f, line, off);
        }
        {
            int off = snprintf(line, sizeof(line),
                               "   p11_desc: %08X %08X %08X %08X\n",
                               (unsigned)c->p11_desc[0], (unsigned)c->p11_desc[1],
                               (unsigned)c->p11_desc[2], (unsigned)c->p11_desc[3]);
            FIO_WriteFile(f, line, off);
        }
        for (k = 0; k < (int)c->nptr && k < YH_PTR_MAX; k++)
        {
            int off = snprintf(line, sizeof(line),
                               "   ptr[%d] -> %08X c=%d d=%d s=%d st=%d pst=%d pic=%d:",
                               (int)c->ptr[k].idx, (unsigned)c->ptr[k].target,
                               (int)c->ptr[k].mc, (int)c->ptr[k].md,
                               (int)c->ptr[k].sp, (int)c->ptr[k].stride,
                               (int)c->ptr[k].pstride, (int)c->ptr[k].pic);
            int j;
            for (j = 0; j < YH_PTR_WORDS; j++)
                off += snprintf(line + off, sizeof(line) - off, " %08X",
                                (unsigned)c->ptr[k].v[j]);
            off += snprintf(line + off, sizeof(line) - off, "\n");
            FIO_WriteFile(f, line, off);
        }
    }

}



MENU_SELECT_FUNC(yh_sel_probe_ibus)
{
    static uint32_t buf[256];
    FILE *f;
    int i, k;
    (void)priv; (void)delta;

    f = FIO_CreateFile("ML/LOGS/YUVHOOK_PROBE.LOG");
    if (!f) { NotifyBox(3000, "yuvhook: cannot create PROBE.LOG"); return; }

    yh_paused = 1;
    for (i = 0; i < yh_ncap && i < YH_CAP_MAX; i++)
    {
        struct yh_cap *c = &yh_caps[i];
        int q;
        char line[220];
        for (q = 0; q < c->nib; q++)
        {
            uint32_t lo = c->ib[q].lo, hi = c->ib[q].hi;
            uint32_t cpu = yh_ibus_cpu(lo, hi);
            int mc = 0, md = 0, sp = 0;
            uint32_t st = 0, pst = 0;
            int n;

            n = snprintf(line, sizeof(line),
                         "cap#%d word[%d] ibus=%08X:%08X size=%d cpu=%08X ",
                         (int)c->seq, (int)c->ib[q].word, (unsigned)hi,
                         (unsigned)lo, (int)c->ib[q].size, (unsigned)cpu);
            FIO_WriteFile(f, line, n);
            if (yh_ibus_read(lo, hi, buf, 8) != 0) { n = snprintf(line, sizeof(line), "unreadable\n"); FIO_WriteFile(f, line, n); continue; }
            n = snprintf(line, sizeof(line), "w:");
            for (k = 0; k < 8; k++)
                n += snprintf(line + n, sizeof(line) - n, " %08X", (unsigned)buf[k]);
            n += snprintf(line + n, sizeof(line) - n, "\n");
            FIO_WriteFile(f, line, n);

            if (cpu)
            {
                /* CPU-reachable: full 384 KB stride detection through the
                 * uncached alias so DMA data is read fresh. */
                const void *p = (const void *)(uintptr_t)(cpu | 0x40000000u);
                yh_uyvy_stats(p, 16384u, &mc, &md, &sp);
                st  = yh_uyvy_detect_stride(p, 393216u, 393216u);
                pst = yh_planar_detect_stride((const uint8_t *)p, 393216u, 393216u);
            }
            else
            {
                /* IBus-only channel: sample 1 KB through the dynamic window and
                 * judge from that; the full-frame stride probe is not possible
                 * without an EDMAC copy. */
                yh_ibus_read(lo, hi, buf, 256);
                {
                    static uint8_t bytes[1024];
                    for (k = 0; k < 256; k++)
                    {
                        bytes[k * 4 + 0] = (uint8_t)(buf[k] >> 24);
                        bytes[k * 4 + 1] = (uint8_t)(buf[k] >> 16);
                        bytes[k * 4 + 2] = (uint8_t)(buf[k] >> 8);
                        bytes[k * 4 + 3] = (uint8_t)(buf[k]);
                    }
                    yh_uyvy_stats(bytes, 1024u, &mc, &md, &sp);
                }
            }
            n = snprintf(line, sizeof(line),
                         "   stats c=%d d=%d s=%d st=%d pst=%d\n",
                         mc, md, sp, (int)st, (int)pst);
            FIO_WriteFile(f, line, n);
        }
    }
    yh_paused = 0;
    FIO_CloseFile(f);
    NotifyBox(4000, "yuvhook: buffer probe -> YUVHOOK_PROBE.LOG");
}


void yh_auto_flush(void)
{
    FILE *f;
    uint32_t now_applied = yh_applied;
    uint32_t now_seen = yh_apply_seen;

    /* Flush on a successful grade *and* on a failed attempt: when the copy engine
     * refuses (bad channel, arbiter, timeout) nothing is graded, and without this
     * the reason code would never reach the card. */
    if (now_applied == yh_flushed_applied && now_seen == yh_flushed_seen) return;
    if (yh_paused) return;

    f = FIO_CreateFile("ML/LOGS/YUVHOOK.LOG");
    if (!f) return;
    yh_paused = 1;
    yh_dump_capture(f);
    yh_paused = 0;
    FIO_CloseFile(f);
    yh_flushed_applied = now_applied;
    yh_flushed_seen = now_seen;
}

