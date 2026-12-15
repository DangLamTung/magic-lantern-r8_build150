/** fshook — read-only RAM/ROM dumper for Canon EOS R8 1.5.0.
 *
 * Strictly read-only, menu-triggered only (Debug -> fshook -> Dump now):
 *  - ZERO SD I/O in MODULE_INIT or any CBR (prevents SensorDriverState INT-10h).
 *  - ZERO ROM patching (broken naked hook stub removed).
 *  - Built-in 6-region table in code (ML's config.c parses CONFIG_INT with
 *    decimal atoi(), so hex 0x... values in .cfg always became 0).
 *  - Streams each line directly to ML/LOGS/FSHOOK.LOG (no 3 KB static buffer
 *    truncation when follow=1 dumps 6 regions).
 */
#include <module.h>
#include <dryos.h>
#include <property.h>
#include <menu.h>
#include <config.h>
#include <string.h>
#include <stdio.h>

static CONFIG_INT("fshook.words",  fs_words,  64);
static CONFIG_INT("fshook.follow", fs_follow, 1);

#define FS_MAX_WORDS 256

struct fs_region {
    uint32_t addr;
    const char *label;
};

static const struct fs_region fs_regions[] = {
    { 0x00007528u, "stage table (RAM)" },
    { 0x0003AF80u, "engine dispatch (RAM)" },
    { 0x0016BAF8u, "StlPostDevelop request (RAM)" },
    { 0x0016BB78u, "develop context (RAM)" },
    { 0x0002A530u, "per-plane descriptor (RAM)" },
    { 0xE0145D16u, "JPEG encode setup (ROM)" },
};

/* Canon's ROM may sit in a region where a 32-bit load with bit1 set is not
 * allowed to complete (alignment fault). Read halfwords and assemble instead:
 * two 16-bit loads at even addresses are always legal. */
static uint32_t fs_rd32(uint32_t a)
{
    if ((a & 3u) == 0u) return MEM(a);
    return (uint32_t)(uint16_t)MEM(a) | ((uint32_t)(uint16_t)MEM(a + 2u) << 16);
}

static int fs_is_ptr(uint32_t v)
{
    return ((v >= 0x00010000u && v < 0x80000000u) ||
            (v >= 0xE0000000u && v < 0xE2000000u)) && (v & 3u) == 0u;
}

static int fs_writef(FILE *f, const char *fmt, ...)
{
    char line[256];
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);

    if (n <= 0) return 0;
    if (n >= (int)sizeof(line)) n = (int)sizeof(line) - 1;
    return (FIO_WriteFile(f, line, n) == n) ? n : -1;
}

static int fs_dump_region(FILE *f, uint32_t addr, const char *label, int words, int follow)
{
    int i, k, total = 0, w;
    if (!addr) return 0;
    if (words < 1) words = 1;
    if (words > FS_MAX_WORDS) words = FS_MAX_WORDS;

    w = fs_writef(f, "-- dump addr=%08X words=%d follow=%d (%s)\n",
                  (unsigned)addr, words, follow, label ? label : "");
    if (w < 0) return -1;
    total += w;

    for (i = 0; i < words; i += 8)
    {
        char line[128];
        int off = snprintf(line, sizeof(line), "%08X:", (unsigned)(addr + (uint32_t)i * 4u));
        for (k = 0; k < 8 && i + k < words && off < (int)sizeof(line) - 12; k++)
            off += snprintf(line + off, sizeof(line) - off, " %08X",
                            (unsigned)fs_rd32(addr + (uint32_t)(i + k) * 4u));
        if (off < (int)sizeof(line) - 2) { line[off++] = '\n'; line[off] = '\0'; }
        if (FIO_WriteFile(f, line, off) != off) return -1;
        total += off;
    }

    if (!follow) return total;

    for (i = 0; i < words && i < 64; i++)
    {
        uint32_t v = fs_rd32(addr + (uint32_t)i * 4u);
        char line[128];
        int off;
        if (!fs_is_ptr(v)) continue;
        off = snprintf(line, sizeof(line), "follow [%d] -> %08X:", i, (unsigned)v);
        for (k = 0; k < 8 && off < (int)sizeof(line) - 12; k++)
            off += snprintf(line + off, sizeof(line) - off, " %08X",
                            (unsigned)fs_rd32(v + (uint32_t)k * 4u));
        if (off < (int)sizeof(line) - 2) { line[off++] = '\n'; line[off] = '\0'; }
        if (FIO_WriteFile(f, line, off) != off) return -1;
        total += off;
    }
    return total;
}

static MENU_SELECT_FUNC(fs_dump_now)
{
    FILE *f;
    int total = 0;
    unsigned i;

    f = FIO_CreateFile("ML/LOGS/FSHOOK.LOG");
    if (!f)
    {
        NotifyBox(3000, "fshook: cannot create FSHOOK.LOG");
        return;
    }

    for (i = 0; i < COUNT(fs_regions); i++)
    {
        int n = fs_dump_region(f, fs_regions[i].addr, fs_regions[i].label,
                               fs_words, fs_follow);
        if (n < 0)
        {
            FIO_CloseFile(f);
            NotifyBox(4000, "fshook: write error at region %d", (int)i);
            return;
        }
        total += n;
    }

    FIO_CloseFile(f);
    NotifyBox(4000, "fshook: %d bytes -> FSHOOK.LOG", total);
}

static MENU_SELECT_FUNC(fs_dry_run)
{
    uint32_t a = 0xE0145D16u;
    const volatile uint16_t *p = (const volatile uint16_t *)(uintptr_t)a;
    NotifyBox(6000, "%08X: %04X %04X %04X %04X",
              (unsigned)a, (unsigned)p[0], (unsigned)p[1],
              (unsigned)p[2], (unsigned)p[3]);
}

static struct menu_entry fs_sub_menu[] =
{
    {
        .name = "Dump now (6 regions)",
        .select = fs_dump_now,
        .help = "Read-only dump of the 6 still-pipeline RAM/ROM regions -> ML/LOGS/FSHOOK.LOG.",
    },
    {
        .name = "Dry run (0xE0145D16)",
        .select = fs_dry_run,
        .help = "Show the first 4 Thumb halfwords at JPEG encode setup (no file write).",
    },
    {
        .name = "Words per region",
        .priv = &fs_words,
        .min = 8,
        .max = FS_MAX_WORDS,
    },
    {
        .name = "Follow pointers",
        .priv = &fs_follow,
        .min = 0,
        .max = 1,
        .help = "Also dump 8 words at each pointer-like word.",
    },
    MENU_EOL,
};

static struct menu_entry fs_menu[] =
{
    {
        .name = "fshook",
        .select = menu_open_submenu,
        .help = "Read-only still-pipeline RAM/ROM dumper.",
        .children = fs_sub_menu,
    },
};

static unsigned int fs_init(void)
{
    /* ZERO SD I/O, ZERO malloc, ZERO task_create in MODULE_INIT. */
    menu_add("Debug", fs_menu, COUNT(fs_menu));
    return 0;
}

MODULE_INFO_START()
    MODULE_INIT(fs_init)
MODULE_INFO_END()

MODULE_CONFIGS_START()
    MODULE_CONFIG(fs_words)
    MODULE_CONFIG(fs_follow)
MODULE_CONFIGS_END()
