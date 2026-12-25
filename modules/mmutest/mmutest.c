/** Phase-1 verification for the dynamic multi-page MMU pool on R8 1.5.0.
 *
 * Exercises mmu_reserve_pages_for_patches() + mmu_remap_rom_page() across
 * THREE distinct 1 MB ROM sections (three 64 kB pages) with old == new, i.e.
 * the page is remapped to a RAM copy holding identical bytes, so no Canon
 * data changes. Then verifies each address still reads its stock value, then
 * unpatch_memory() puts the stock bytes back and verifies again.
 *
 * This is the exact gate the old one-page generic_mmu_space could never pass.
 * Runs on demand from the menu (never in MODULE_INIT), writes
 * ML/LOGS/MMUTEST.LOG.
 */

#include <module.h>
#include <dryos.h>
#include <menu.h>
#include <patch.h>
#include <propvalues.h>
#include <stdio.h>
#include <string.h>
#include <fio-ml.h>

/* src/patch_mmu.h is only pulled in by patch.h when CONFIG_MMU_REMAP is defined
 * for the core build, which is not the case for module builds, so declare the
 * runtime MMU pool API here. */
extern int mmu_reserve_pages_for_patches(const struct patch *patches, uint32_t count);
extern uint32_t mmu_patch_max_irqoff_us;

/* three different 1 MB sections, three different 64 kB pages.
 * All are plain data tables of the still-image pipeline, unread while the ML
 * menu is open (LiveView suspended). old == new, so content never changes. */
#define MMUTEST_ADDRS 3
static const uint32_t mmutest_addr[MMUTEST_ADDRS] =
{
    0xE1F8F500,  /* StlJpegEncMain1 L height, section 0xE1F00000, page 0xE1F80000 */
    0xE22DBA74,  /* Engine::H2SO[0] height,  section 0xE2200000, page 0xE22D0000 */
    0xE233E404,  /* resizer pointer table,   section 0xE2300000, page 0xE2330000 */
};

#define RD32(a) (*(volatile uint32_t *)(a))

/* Append-style log: FIO has no real O_APPEND on this platform, so the buffer is
 * kept in RAM and the whole file is rewritten each time. */
/* 8 KB and roll-over on overflow: the 4 KB version returned silently, so a long
 * run lost every line after the fill point (same bug fixed in ogate/xpan). */
static char mmutest_buf[8192];

static void mmutest_log(const char *s)
{
    size_t used = strlen(mmutest_buf);
    FILE *lf;
    if (used + strlen(s) + 1 >= sizeof(mmutest_buf))
    {
        static const char mark[] = "log truncated, continuing\n";
        size_t m = sizeof(mark) - 1;
        memcpy(mmutest_buf, mark, m);
        mmutest_buf[m] = '\0';
        used = m;
    }
    memcpy(mmutest_buf + used, s, strlen(s) + 1);
    lf = FIO_CreateFile("ML/LOGS/MMUTEST.LOG");
    if (!lf) return;
    FIO_WriteFile(lf, mmutest_buf, (int)strlen(mmutest_buf));
    FIO_CloseFile(lf);
}

/* ------------------------------------------------------------------ *
 * Capacity sweep: how many distinct 64 kB ROM pages can the runtime pool
 * remap before it refuses? Open Gate needs several pages at once, so a
 * graceful refusal matters more than a large number: a hang or a corrupt
 * page would be fatal on the camera.
 * One word per page, old == new (content never changes).
 * ------------------------------------------------------------------ */
#define MMUCAP_MAX 20
static const uint32_t mmucap_addr[MMUCAP_MAX] =
{
    0xE1F8F500, 0xE22DBA74, 0xE233E404, 0xE1F80BAC, 0xE1EE18AC,
    0xE1F6521C, 0xE1F65784, 0xE1F7F480, 0xE1CA7D58, 0xE1CA7B00,
    0xE1F374DC, 0xE0F3AA58, 0xE138C840, 0xE1164DBC, 0xE0FEEF00,
    0xE1F48360, 0xE22EB35C, 0xE0C9C188, 0xE0BC34F0, 0xE0A2AB8C,
};

static void mmu_capacity_test(void)
{
    struct patch p[MMUCAP_MAX];
    uint32_t stock[MMUCAP_MAX];
    char b[256];
    int i, done = 0, rc_res = 0, rc_apply = 0, bad = 0;

    memset(p, 0, sizeof(p));
    for (i = 0; i < MMUCAP_MAX; i++)
    {
        stock[i] = RD32(mmucap_addr[i]);
        p[i].addr        = (uint8_t *)(uintptr_t)mmucap_addr[i];
        p[i].old_value   = stock[i];
        p[i].new_value   = stock[i];
        p[i].size        = 4;
        p[i].keep_rom_memtype = 1;
        p[i].description = "mmutest capacity";
    }

    /* ask for all at once: the pool either fits them or reports why not */
    rc_res   = mmu_reserve_pages_for_patches(p, MMUCAP_MAX);
    rc_apply = apply_patches(p, MMUCAP_MAX);

    snprintf(b, sizeof(b), "capacity: reserve=%d apply=0x%x for %d pages\n",
             rc_res, (unsigned)rc_apply, MMUCAP_MAX);
    mmutest_log(b);

    /* verify whichever ones did apply still read their stock value */
    for (i = 0; i < MMUCAP_MAX; i++)
    {
        if (RD32(mmucap_addr[i]) != stock[i])
        {
            bad++;
            snprintf(b, sizeof(b), "  capacity page %d @0x%08X CHANGED\n", i,
                     (unsigned)mmucap_addr[i]);
            mmutest_log(b);
        }
        else
        {
            done++;
        }
    }
    snprintf(b, sizeof(b), "capacity: verified=%d bad=%d\n", done, bad);
    mmutest_log(b);

    /* Leave the ROM as we found it. Only after a successful apply: on a refusal the
     * patches at these addresses, if any, belong to another module. */
    for (i = 0; rc_apply == E_PATCH_OK && i < MMUCAP_MAX; i++)
        unpatch_memory((uintptr_t)mmucap_addr[i]);
    snprintf(b, sizeof(b), "capacity: unpatch done\n");
    mmutest_log(b);
}

static char mmutest_last[64] = "not run";

/* Every test remaps ROM pages, which must not happen under a recording. */
static int mmutest_blocked(void)
{
    if (!RECORDING) return 0;
    NotifyBox(2000, "MMU test: stop recording first");
    return 1;
}

static void mmu_test_do(int quiet)
{
    struct patch p[MMUTEST_ADDRS];
    uint32_t stock[MMUTEST_ADDRS];
    char b[256];
    int n = 0, i, bad = 0;
    FILE *f;
    int rc_res, rc_apply;

    memset(p, 0, sizeof(p));
    for (i = 0; i < MMUTEST_ADDRS; i++)
    {
        stock[i] = RD32(mmutest_addr[i]);
        p[i].addr        = (uint8_t *)(uintptr_t)mmutest_addr[i];
        p[i].old_value   = stock[i];
        p[i].new_value   = stock[i];      /* identical: remap only */
        p[i].size        = 4;
        p[i].keep_rom_memtype = 1;
        p[i].description = "mmutest remap";
    }

    rc_res   = mmu_reserve_pages_for_patches(p, MMUTEST_ADDRS);
    rc_apply = apply_patches(p, MMUTEST_ADDRS);

    for (i = 0; i < MMUTEST_ADDRS; i++)
        if (RD32(mmutest_addr[i]) != stock[i]) bad++;

    for (i = 0; rc_apply == E_PATCH_OK && i < MMUTEST_ADDRS; i++)
        unpatch_memory((uintptr_t)mmutest_addr[i]);

    {
        int bad2 = 0;
        for (i = 0; i < MMUTEST_ADDRS; i++)
            if (RD32(mmutest_addr[i]) != stock[i]) bad2++;

        n = snprintf(b, sizeof(b),
                     "reserve=%d apply=%d irqoff_us=%d bad_after_apply=%d bad_after_unpatch=%d\n"
                     "  [0] 0x%08x stock=0x%08x\n"
                     "  [1] 0x%08x stock=0x%08x\n"
                     "  [2] 0x%08x stock=0x%08x\n",
                     rc_res, rc_apply, (int)mmu_patch_max_irqoff_us, bad, bad2,
                     (unsigned)mmutest_addr[0], (unsigned)stock[0],
                     (unsigned)mmutest_addr[1], (unsigned)stock[1],
                     (unsigned)mmutest_addr[2], (unsigned)stock[2]);

        f = FIO_CreateFile("ML/LOGS/MMUTEST.LOG");
        if (f) { FIO_WriteFile(f, b, n); FIO_CloseFile(f); }

        if (rc_res == 0 && rc_apply == 0 && bad == 0 && bad2 == 0)
            snprintf(mmutest_last, sizeof(mmutest_last), "PASS irqoff=%dus",
                     (int)mmu_patch_max_irqoff_us);
        else
            snprintf(mmutest_last, sizeof(mmutest_last), "FAIL res=%d app=%d",
                     rc_res, rc_apply);
    }

    if (!quiet)
        NotifyBox(4000, "MMU pool test: %s", mmutest_last);
}

static void mmu_test_run(void *priv, int delta)
{
    (void)priv;
    (void)delta;
    if (mmutest_blocked()) return;
    mmu_test_do(0);
}

static MENU_UPDATE_FUNC(mmutest_upd)
{
    MENU_SET_VALUE("%s", mmutest_last);
}

/* Ask for far more pages than the pool can hold and make sure it REFUSES
 * cleanly. A hang here would be fatal on the camera, so this is the property
 * that actually matters for Open Gate.
 * Addresses are spread over a quiet ROM bank; old == new so nothing changes. */
#define MMUOVER_MAX 64

static void mmu_overload_test(void)
{
    static struct patch p[MMUOVER_MAX];
    uint32_t stock[MMUOVER_MAX];
    char b[256];
    int i, rc_res = 0, rc_apply = 0, bad = 0;

    memset(p, 0, sizeof(p));
    for (i = 0; i < MMUOVER_MAX; i++)
    {
        uint32_t a = 0xE3000000u + (uint32_t)i * 0x10000u;   /* one page each */
        stock[i] = RD32(a);
        p[i].addr        = (uint8_t *)(uintptr_t)a;
        p[i].old_value   = stock[i];
        p[i].new_value   = stock[i];
        p[i].size        = 4;
        p[i].keep_rom_memtype = 1;
        p[i].description = "mmutest overload";
    }

    rc_res   = mmu_reserve_pages_for_patches(p, MMUOVER_MAX);
    rc_apply = apply_patches(p, MMUOVER_MAX);

    snprintf(b, sizeof(b), "overload: reserve=%d apply=0x%x for %d pages (refusal expected)\n",
             rc_res, (unsigned)rc_apply, MMUOVER_MAX);
    mmutest_log(b);

    for (i = 0; i < MMUOVER_MAX; i++)
        if (RD32(0xE3000000u + (uint32_t)i * 0x10000u) != stock[i]) bad++;
    snprintf(b, sizeof(b), "overload: content_changed=%d (must be 0)\n", bad);
    mmutest_log(b);

    for (i = 0; rc_apply == E_PATCH_OK && i < MMUOVER_MAX; i++)
        unpatch_memory((uintptr_t)(0xE3000000u + (uint32_t)i * 0x10000u));
    snprintf(b, sizeof(b), "overload: unpatch done\n");
    mmutest_log(b);
}

static void mmu_overload_run(void *priv, int delta)
{
    (void)priv;
    (void)delta;
    if (mmutest_blocked()) return;
    mmu_overload_test();
}

static void mmu_capacity_run(void *priv, int delta)
{
    (void)priv;
    (void)delta;
    if (mmutest_blocked()) return;
    mmu_capacity_test();
}

static struct menu_entry mmutest_menu[] = {
    {
        .name   = "MMU pool overload (64 pages)",
        .select = mmu_overload_run,
        .help   = "Ask for 64 pages; the pool must refuse cleanly, not hang.",
    },
    {
        .name   = "MMU pool capacity (20 pages)",
        .select = mmu_capacity_run,
        .help   = "Ask the runtime pool for 20 distinct pages; verify graceful limit.",
    },
    {
        .name   = "MMU pool test (3 pages)",
        .select = mmu_test_run,
        .update = mmutest_upd,
        .help   = "Remap 3 ROM pages in 3 sections via AllocateMemory, then restore.",
    },
};

static unsigned int mmutest_init(void)
{
    /* ZERO task_create() in MODULE_INIT. */
    uint32_t sz = 0;
    { FILE *lf = FIO_CreateFile("ML/LOGS/MMUTEST.LOG"); if (lf) { FIO_WriteFile(lf, "init reached\n", 13); FIO_CloseFile(lf); } }
    menu_add("Debug", mmutest_menu, COUNT(mmutest_menu));

    /* QEMU/CI hook: run the pool test at load time only when the marker file
     * exists, so a normal card boot never touches the MMU pool. */
    if (FIO_GetFileSize("ML/SETTINGS/MMUTEST.RUN", &sz) == 0)
        mmu_test_do(1);
    if (FIO_GetFileSize("ML/SETTINGS/MMUCAP.RUN", &sz) == 0)
        mmu_capacity_test();
    if (FIO_GetFileSize("ML/SETTINGS/MMUOVER.RUN", &sz) == 0)
        mmu_overload_test();

    return 0;
}

static unsigned int mmutest_deinit(void)
{
    return 0;
}

MODULE_INFO_START()
    MODULE_INIT(mmutest_init)
    MODULE_DEINIT(mmutest_deinit)
MODULE_INFO_END()

MODULE_CONFIGS_START()
MODULE_CONFIGS_END()
