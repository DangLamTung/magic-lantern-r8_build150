#!/usr/bin/env python3
"""Host test for mmu_reserve_pages_for_patches() (src/patch_mmu.c).

Compiles the real functions from the source with a fake Canon heap and checks
that a reserve is all or nothing. No camera, no QEMU:

    python3 tools/host_tests/test_mmu_reserve.py [ML source tree]
"""
import os, re, subprocess, sys, tempfile

ROOT = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(os.path.abspath(__file__)), "../..")
SRC = open(f"{ROOT}/src/patch_mmu.c", encoding="latin-1").read()
HDR = open(f"{ROOT}/src/patch_mmu.h", encoding="latin-1").read()
CFG = open(f"{ROOT}/platform/R8.150/internals.h", encoding="latin-1").read()


def func(name, optional=False):
    m = re.search(r"^(?:static )?[\w ]+\*?\s*\*?" + name + r"\([^;{]*\)\n\{.*?^\}\n", SRC, re.S | re.M)
    if not m and not optional:
        sys.exit(f"{name}() not found in patch_mmu.c")
    return m.group(0) if m else ""


def struct(name):
    return re.search(r"^struct " + name + r"\n\{.*?^\};\n", HDR, re.S | re.M).group(0)


def cfg(name, default=0):
    m = re.search(r"^#define " + name + r"\s+(.+)$", CFG, re.M)
    return m.group(1) if m else default


C = r"""
#include <stdint.h>
#include <stdio.h>
#include <string.h>
struct patch { uint8_t *addr; uint32_t size; };
#define MMU_PAGE_SIZE 0x10000
#define MMU_L2_TABLE_SIZE 0x400
#define ROUND_UP(x, s) ((((x) + (s) - 1) / (s)) * (s))
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define CACHEABLE(x) ((uintptr_t)(x))
#define IS_ROM_PTR(v) ((uint32_t)(v) >= 0xE0000000u)
#define qprintf(...)
#define cli() 0
#define sei(x) (void)(x)
#define get_cpu_id() 0
static uint8_t *runtime_pages[MMU_RUNTIME_PAGES_MAX + 8];
static struct mmu_config global_mmu_conf;
static uint32_t backing_page_index, mmu_globals_initialised = 1;

/* fake heap: blocks from a bump pointer, sizes tracked by index */
static int heap_free, max_region, low_water, n_live, asserts;
static struct { uint32_t addr, size; } live[64];
static uint32_t bump;
static int GetMemoryInformation(int *t, int *f) { *t = 0; *f = heap_free; return 0; }
static int GetSizeOfMaxRegion(int *r) { *r = MIN(heap_free, max_region); return 0; }
static void *_AllocateMemory(size_t n)
{
    if ((int)n > heap_free || (int)n > max_region) { asserts++; return NULL; }  /* Memory.c:278 */
    live[n_live].addr = bump + 0x30; live[n_live++].size = n;
    bump += n + 0x40; heap_free -= n;
    if (heap_free < low_water) low_water = heap_free;
    return (void *)(uintptr_t)live[n_live - 1].addr;
}
static void _FreeMemory(void *p)
{
    for (int i = 0; i < n_live; i++)
        if (live[i].addr == (uint32_t)(uintptr_t)p) { heap_free += live[i].size; live[i] = live[--n_live]; return; }
    puts("FAIL: free of an unknown block"); asserts++;
}
#define free free_
"""
MAIN = r"""
static struct mmu_L2_page_info L2[64];
#define BOOT MMU_BACKING_PER_64K       /* pages in the boot space */
#define PG MMU_BACKING_SIZE
static int fails;
#define CHECK(c, ...) do { int ok_ = (c); printf(ok_ ? "[ ok ] " : "[FAIL] "); printf(__VA_ARGS__); puts(""); fails += !ok_; } while (0)
static void reset(int kb, int region_kb)
{
    memset(L2, 0, sizeof L2); memset(&global_mmu_conf, 0, sizeof global_mmu_conf); memset(runtime_pages, 0, sizeof runtime_pages);
    global_mmu_conf.L2_tables = L2; global_mmu_conf.max_L2_tables = 1 + MMU_RUNTIME_L2_TABLES;
    global_mmu_conf.max_64k_pages_remapped = 1; L2[0].L2_table = (uint8_t *)(uintptr_t)0x1000;
    backing_page_index = n_live = asserts = 0; bump = 0x1000000;
    heap_free = low_water = kb * 1024; max_region = region_kb * 1024;
}
static int tables(void) { int n = 0; for (int i = 1; i < 1 + MMU_RUNTIME_L2_TABLES; i++) n += L2[i].L2_table != NULL; return n; }
static int pages_ok(int n)   /* aligned, distinct, inside a live block */
{
    for (int i = 0; i < n; i++) {
        uint32_t a = (uint32_t)(uintptr_t)runtime_pages[i]; int in = 0;
        for (int k = 0; k < n_live; k++) in |= a >= live[k].addr && a + PG <= live[k].addr + live[k].size;
        if (!in || (a & (PG - 1))) return 0;
        for (int k = 0; k < i; k++) if (runtime_pages[k] == runtime_pages[i]) return 0;
    }
    for (int i = 1; i < 1 + MMU_RUNTIME_L2_TABLES; i++) {
        uint32_t a = (uint32_t)(uintptr_t)L2[i].L2_table; int in = 0;
        if (!a) continue;
        for (int k = 0; k < n_live; k++) in |= a >= live[k].addr && a + 0x400 <= live[k].addr + live[k].size;
        for (int k = 0; k < n; k++) { uint32_t p = (uint32_t)(uintptr_t)runtime_pages[k]; if (a + 0x400 > p && a < p + PG) return 0; }
        if (!in || (a & 0x3ff)) return 0;
    }
    return 1;
}
int main(void)
{
    static struct patch p[MMU_RUNTIME_PAGES_MAX + BOOT + 2]; int r, n;
    const int all = MMU_RUNTIME_PAGES_MAX + BOOT;
    /* a page each, many of them in one 1 MB section */
    for (int i = 0; i < all + 2; i++) { p[i].addr = (uint8_t *)(uintptr_t)(0xE0100000u + i * (0x20000u + PG)); p[i].size = 4; }

    reset(8192, 8192); r = mmu_reserve_pages_for_patches(p, BOOT + 20);
    CHECK(r == 0 && global_mmu_conf.runtime_page_count == 20 && pages_ok(20), "20 pages more than at boot, plenty of heap: rc=%d runtime=%d tables=%d", r, (int)global_mmu_conf.runtime_page_count, tables());
    n = n_live; r = mmu_reserve_pages_for_patches(p, BOOT + 20);
    CHECK(r == 0 && n_live == n, "same request again takes no more heap");

    reset(8192, 8192); r = mmu_reserve_pages_for_patches(p, all);
    CHECK(r == 0 && pages_ok(MMU_RUNTIME_PAGES_MAX), "exactly at the cap: rc=%d", r);
    reset(8192, 8192); r = mmu_reserve_pages_for_patches(p, all + 1);
    CHECK(r == -5 && n_live == 0, "one over the cap: rc=%d, blocks held=%d", r, n_live);

    int blk = MMU_RUNTIME_PAGES_PER_BLOCK, short_kb = HEAP_RESERVE / 1024 + (blk + 1) * PG / 1024 + 20;
    reset(short_kb, short_kb); r = mmu_reserve_pages_for_patches(p, BOOT + 2 * blk);
    CHECK(r == -4 && n_live == 0 && heap_free == short_kb * 1024, "heap runs out half way: rc=%d, heap %dK of %dK back", r, heap_free / 1024, short_kb);
    CHECK(global_mmu_conf.runtime_page_count == 0 && tables() == 0, "  and nothing stays registered (pages=%d tables=%d)", (int)global_mmu_conf.runtime_page_count, tables());
    CHECK(low_water >= HEAP_RESERVE && low_water < short_kb * 1024, "  Canon's margin was never touched (lowest %dK)", low_water / 1024);
    heap_free = max_region = 8192 * 1024; r = mmu_reserve_pages_for_patches(p, BOOT + 2 * blk);
    CHECK(r == 0 && pages_ok(2 * blk), "  the same request works once there is heap: rc=%d", r);

    reset(4096, PG * blk / 1024 / 2); r = mmu_reserve_pages_for_patches(p, BOOT + blk);
    CHECK(r == -4 && asserts == 0 && n_live == 0, "fragmented heap: rc=%d, Canon asserts=%d", r, asserts);

    /* the patches Open Gate reserves first (26 ROM places), with what the camera's log
     * showed free on 2026-12-26 when this was refused */
    static const uint32_t og[] = { OG_PAGES };
    n = sizeof og / sizeof og[0];
    for (int i = 0; i < n; i++) p[i].addr = (uint8_t *)(uintptr_t)og[i];
    reset(2831, 2831); r = mmu_reserve_pages_for_patches(p, n);
    CHECK(r == 0, "Open Gate's %d places with 2831K free: rc=%d, takes %dK", n, r, 2831 - heap_free / 1024);

    /* one patch over several pages, and one inside a page that is already counted */
    reset(8192, 8192);
    p[0].addr = (uint8_t *)(uintptr_t)(0xE01FF000u - 4); p[0].size = 0x2000 + 8;   /* E01FE..E0201 */
    p[1].addr = (uint8_t *)(uintptr_t)0xE0200100u; p[1].size = 4;
    backing_page_index = BOOT;      /* boot space all used */
    r = mmu_reserve_pages_for_patches(p, 2);
    n = 0; for (uint32_t a = 0xE01FE000u; a <= 0xE0201000u; a += 0x1000) n += a == 0xE01FE000u || (a & ~(PG - 1)) != ((a - 0x1000) & ~(PG - 1));
    CHECK(r == 0 && global_mmu_conf.runtime_page_count == n && tables() == 1, "patch across pages and sections: rc=%d pages=%d tables=%d", r, (int)global_mmu_conf.runtime_page_count, tables());
    printf(fails ? "RESULT FAIL (%d)\n" : "RESULT PASS\n", fails);
    return fails != 0;
}
"""
og = open(f"{ROOT}/modules/ogate/ogate_revert.c", encoding="latin-1").read()
og = re.search(r"^static int ogate_pre_reserve_mmu\(.*?^\}\n", og, re.S | re.M).group(0)
og = [x for a in re.findall(r"_pages\[\d+\] = \{(.*?)\};", og, re.S) for x in re.findall(r"0xE[0-9A-F]{7}u", a)]
og.append("0xE021370Cu")  # scaler literals, with og_th >= 2160
small = re.search(r"^#define CONFIG_MMU_SMALL_PAGES", CFG, re.M)
defs = "#define CONFIG_MMU_SMALL_PAGES\n" if small else ""
defs += "".join(f"#define {k} ({v})\n" for k, v in {
    "MMU_RUNTIME_PAGES_MAX": cfg("CONFIG_MMU_RUNTIME_PAGES_MAX"),
    "MMU_RUNTIME_L2_TABLES": cfg("CONFIG_MMU_RUNTIME_L2_TABLES"),
    "MMU_RUNTIME_PAGES_PER_BLOCK": cfg("CONFIG_MMU_RUNTIME_PAGES_PER_BLOCK"),
    "MMU_BACKING_SIZE": "0x1000u" if small else "0x10000u",
    "MMU_BACKING_PER_64K": "(0x10000 / MMU_BACKING_SIZE)",
    "HEAP_RESERVE": cfg("CONFIG_MMU_RUNTIME_HEAP_RESERVE", 512 * 1024),
    "MMU_RUNTIME_HEAP_RESERVE": "HEAP_RESERVE",
    "MMU_RUNTIME_BLOCKS_MAX": "((MMU_RUNTIME_PAGES_MAX + MMU_RUNTIME_PAGES_PER_BLOCK - 1) / MMU_RUNTIME_PAGES_PER_BLOCK)",
}.items())
defs += f"#define OG_PAGES {', '.join(og)}\n"
code = defs + C.replace("static uint8_t *runtime_pages", struct("mmu_L2_page_info") + struct("mmu_config") + "static uint8_t *runtime_pages")
code += func("free_runtime_L2_tables") + func("alloc_runtime_block", optional=True) + func("mmu_add_runtime_pages")
utils = open(f"{ROOT}/src/mmu_utils.c", encoding="latin-1").read()
code += re.search(r"^uint32_t small_page_target\(.*?^\}\n", utils, re.S | re.M).group(0)
code += func("backing_of") + func("L2_for_section") + func("patches_touch") + func("mmu_reserve_pages_for_patches") + MAIN
with tempfile.TemporaryDirectory() as d:
    open(f"{d}/t.c", "w").write(code)
    subprocess.run(["cc", "-std=gnu99", "-w", "-g", "-fsanitize=undefined,address", "-o", f"{d}/t", f"{d}/t.c"], check=True)
    sys.exit(subprocess.run([f"{d}/t"]).returncode)
