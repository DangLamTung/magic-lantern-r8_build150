/** Movie-mode test hook for Canon EOS R8 (QEMU harness aid only).
 *
 * The R8 has a physical Photo/Movie switch. QEMU has no hook for it, so nothing
 * has ever driven Canon's movie state machine (CodecMgr / DevPath /
 * EncDrvWrapper / MovieRecorder) in the emulator.
 *
 * ML can switch movie mode by writing PROP_LV_MOVIE_SELECT (0x8004001C):
 *   0 = DisableMovie, 2 = EnableMovie   (see src/movtweaks.c)
 *
 * This module writes that property once at init when ML/SETTINGS/MVTEST.RUN
 * exists, so a headless run can reach Movie mode. It writes nothing else.
 * Config `mvtest.value` selects 0 (off) or 2 (on); default 2.
 */

#include <module.h>
#include <dryos.h>
#include <config.h>
#include <property.h>
#include <stdio.h>
#include <string.h>
#include <fio-ml.h>

#define PROPV_LV_MOVIE_SELECT 0x8004001Cu

static CONFIG_INT("mvtest.value", mv_value, 2);

/* ML caches the property through its handler, so reading this back after a few
 * seconds tells us whether Canon actually accepted the switch (rather than just
 * whether our request was queued). */
extern int lv_movie_select;
static int mv_enabled;
static int mv_ticks;
static int mv_done;

static void mvlog(const char *s)
{
    FILE *f = FIO_CreateFileOrAppend("ML/LOGS/MVTEST.LOG");
    if (!f) return;
    FIO_WriteFile(f, (void *)s, (uint32_t)strlen(s));
    FIO_CloseFile(f);
}

static unsigned int mv_init(void)
{
    /* ZERO FIO in MODULE_INIT. */
    mv_done = 0;
    mv_enabled = 0;
    return 0;
}

static unsigned int mv_cbr(unsigned int ctx)
{
    char b[128];

    (void)ctx;
    if (mv_done || RECORDING) return 0;
    if (++mv_ticks < 3) return 0;
    if (!mv_enabled)
    {
        uint32_t sz = 0;
        if (FIO_GetFileSize("ML/SETTINGS/MVTEST.RUN", &sz) != 0)
        {
            mv_done = 1;
            return 0;
        }
        int v = mv_value;
        prop_request_change(PROPV_LV_MOVIE_SELECT, &v, sizeof(v));
        snprintf(b, sizeof(b), "mvtest: PROP_LV_MOVIE_SELECT <- %d\n", v);
        mvlog(b);
        mv_enabled = 1;
        return 0;
    }
    if (mv_ticks >= 6)
    {
        mv_done = 1;
        snprintf(b, sizeof(b),
                 "mvtest: t=%d lv_movie_select=%d (requested %d)\n",
                 mv_ticks, lv_movie_select, mv_value);
        mvlog(b);
    }
    return 0;
}

MODULE_INFO_START()
    MODULE_INIT(mv_init)
MODULE_INFO_END()

MODULE_CBRS_START()
    MODULE_CBR(CBR_SECONDS_CLOCK, mv_cbr, 0)
MODULE_CBRS_END()

MODULE_CONFIGS_START()
    MODULE_CONFIG(mv_value)
MODULE_CONFIGS_END()
