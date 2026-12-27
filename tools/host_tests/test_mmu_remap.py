#!/usr/bin/env python3
"""Host test for the ROM remapping of src/patch_mmu.c and src/mmu_utils.c.

Compiles the real functions, gives them translation tables and a ROM of random
bytes, and reads every word of the patched ROM back the way the MMU would: by
walking the tables. Checks that only the patched bytes differ, that pages
without a patch keep Canon's attributes, and that unpatching restores the ROM.
Runs with 4 kB and with 64 kB pages. No camera, no QEMU:

    python3 tools/host_tests/test_mmu_remap.py [ML source tree]
"""
import os, re, subprocess, sys, tempfile

ROOT = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(os.path.abspath(__file__)), "../..")
SRC = open(f"{ROOT}/src/patch_mmu.c", encoding="latin-1").read()
HDR = open(f"{ROOT}/src/patch_mmu.h", encoding="latin-1").read()
UTILS = open(f"{ROOT}/src/mmu_utils.c", encoding="latin-1").read()
UTILS_H = open(f"{ROOT}/src/mmu_utils.h", encoding="latin-1").read()


def func(name):
    m = re.search(r"^(?:static )?[\w ]+\*?\s*\*?" + name + r"\([^;{]*\)\n\{.*?^\}\n", SRC, re.S | re.M)
    if not m:
        sys.exit(f"{name}() not found in patch_mmu.c")
    return m.group(0)


def struct(name):
    return re.search(r"^struct " + name + r"\n\{.*?^\};\n", HDR, re.S | re.M).group(0)


HEAD = r"""
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#define CONFIG_MMU
#define ROM 0xE0000000u
#define ROM_SIZE 0x4000000u
#define MAIN_FIRMWARE_ADDR 0xE0100000u
static uint32_t canon_table;
#define CANON_ORIG_MMU_TABLE_ADDR canon_table
#define IS_ROM_PTR(v) ((uint32_t)(v) >= 0xE0000000u)
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define MMU_RUNTIME_PAGES_MAX 48
#define MMU_RUNTIME_L2_TABLES 8
#define qprintf(...)
enum { E_PATCH_OK, E_PATCH_TOO_SMALL = 0x10, E_PATCH_BAD_MMU_PAGE = 0x20 };
struct patch
{
    uint8_t *addr;
    union { uint32_t old_value; uint8_t *old_values; };
    union { uint32_t new_value; uint8_t *new_values; };
    uint32_t size;
    uint32_t keep_rom_memtype;
};
static void *memcpy_dryos(void *d, const void *s, uint32_t n) { return memcpy(d, s, n); }
static void dcache_clean_invalidate_va(uint32_t a, uint32_t n) {}
static uint32_t backing_page_index;
"""
MAIN = r"""
void dcache_clean(uint32_t a, uint32_t n) {}
void dcache_clean_multicore(uint32_t a, uint32_t n) {}
void icache_invalidate(uint32_t a, uint32_t n) {}

#define L2_TABLES (1 + MMU_RUNTIME_L2_TABLES)
static struct mmu_L2_page_info info[L2_TABLES];
static uint8_t *pages[MMU_RUNTIME_PAGES_MAX];
static uint8_t *want;       /* what the CPU should read from ROM */
static uint8_t *touched;    /* one flag per page: has a patch */
static uint32_t rom_flags, ram_flags;
static int fails;
#define CHECK(c, ...) do { int ok_ = (c); printf(ok_ ? "[ ok ] " : "[FAIL] "); printf(__VA_ARGS__); puts(""); fails += !ok_; } while (0)

static uint8_t *map(uint32_t at, uint32_t size)
{
    void *p = mmap((void *)(uintptr_t)at, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (p != (void *)(uintptr_t)at) { perror("mmap"); exit(2); }
    return p;
}

/* ARMv7 short descriptor walk. flags: in large page format */
static uint32_t walk(uint32_t va, uint32_t *flags)
{
    uint32_t d = ((uint32_t *)global_mmu_conf.L1_table)[va >> 20];
    if ((d & 3) == 2)
    {
        *flags = (d & 0x38000) >> 6 | (d & 0x7000) | (d & 0x10) << 11 | (d & 0xc) | (d & 0xc00) >> 6;
        return d & 0x40000 ? (d & 0xff000000) | (va & 0xffffff) : (d & 0xfff00000) | (va & 0xfffff);
    }
    if ((d & 3) != 1) return 0;
    uint32_t e = ((uint32_t *)(uintptr_t)(d & 0xfffffc00))[(va >> 12) & 0xff];
    if (e & 2)
    {
        *flags = (e & 0xe3c) | (e & 0x1c0) << 6 | (e & 1) << 15;
        return (e & 0xfffff000) | (va & 0xfff);
    }
    if ((e & 3) != 1) return 0;
    *flags = e & 0xfe3c;
    return (e & 0xffff0000) | (va & 0xffff);
}

static int wrong_bytes, wrong_flags, ram_pages;
static int verify(void)
{
    wrong_bytes = wrong_flags = ram_pages = 0;
    for (uint32_t va = ROM; va < ROM + ROM_SIZE; va += 0x1000)
    {
        uint32_t f = 0, pa = walk(va, &f);
        if (!pa || memcmp((void *)(uintptr_t)pa, want + (va - ROM), 0x1000)) wrong_bytes++;
        ram_pages += pa != va;
#ifdef CONFIG_MMU_SMALL_PAGES
        if (f != (touched[(va - ROM) >> 12] == 2 ? ram_flags : rom_flags)) wrong_flags++;
#endif
    }
    return wrong_bytes == 0 && wrong_flags == 0;
}

static int put(uint32_t addr, const void *bytes, uint32_t size, int keep)
{
    struct patch p = { .addr = (uint8_t *)(uintptr_t)addr, .size = size, .keep_rom_memtype = keep };
    if (size > 4) p.new_values = (uint8_t *)bytes; else memcpy(&p.new_value, bytes, 4);
    if (is_remapped(addr, size)) write_through(addr, bytes, size);
    else
    {
        int err = apply_data_patch(&global_mmu_conf, &p);
        if (err) return err;
    }
    memcpy(want + (addr - ROM), bytes, size);
    for (uint32_t a = addr & ~0xfffu; a < addr + size; a += 0x1000)
        if (!touched[(a - ROM) >> 12]) touched[(a - ROM) >> 12] = keep ? 1 : 2;
    return 0;
}

int main(void)
{
    uint8_t *rom = map(ROM, ROM_SIZE), *ram = map(0x10000000, 0x1000000);
    srand(1);
    for (uint32_t i = 0; i < ROM_SIZE / 4; i++) ((uint32_t *)rom)[i] = rand() * 2u ^ rand();
    want = malloc(ROM_SIZE); memcpy(want, rom, ROM_SIZE);
    touched = calloc(ROM_SIZE >> 12, 1);

    /* Canon's table: 16 MB supersections, identity; RAM and ROM differ in type */
    canon_table = 0x10000000;
    uint32_t *t = (uint32_t *)(uintptr_t)canon_table;
    for (uint32_t i = 0; i < 4096; i++)
        t[i] = (i & 0xff0) << 20 | 0x40002 | (i < 0xe00 ? 0x11c0c : 0x05c08);
    rom_flags = get_l2_largepage_flags_from_l1_section(ROM, canon_table);
    ram_flags = get_l2_largepage_flags_from_l1_section(0x10000000, canon_table);
    ram_flags = (rom_flags & ~L2_LARGEPAGE_MEMTYPE_MASK) | (ram_flags & L2_LARGEPAGE_MEMTYPE_MASK);

    memcpy(ram + 0x8000, t, 0x4000);
    global_mmu_conf = (struct mmu_config){ .L1_table = ram + 0x8000, .max_L2_tables = L2_TABLES, .L2_tables = info,
        .max_64k_pages_remapped = 1, .phys_mem_pages = ram + 0x20000, .runtime_pages = pages, .runtime_page_count = MMU_RUNTIME_PAGES_MAX };
    for (int i = 0; i < L2_TABLES; i++) info[i].L2_table = ram + 0x10000 + i * 0x400;
    for (int i = 0; i < MMU_RUNTIME_PAGES_MAX; i++) pages[i] = ram + 0x100000 + i * MMU_BACKING_SIZE;
    CHECK(verify() && ram_pages == 0, "ROM reads as itself before any patch");

    uint32_t v = 0x11223344;
    CHECK(put(0xE0BE2ED8, &v, 4, 1) == 0 && verify(), "one word: bytes wrong=%d flags wrong=%d", wrong_bytes, wrong_flags);
    CHECK(ram_pages == (int)(MMU_BACKING_SIZE >> 12), "  %d kB of ROM in RAM", ram_pages * 4);
    CHECK(put(0xE0BE2100, &v, 4, 1) == 0 && verify() && ram_pages == (int)(MMU_BACKING_SIZE >> 12), "second word in the same page takes no RAM");
    v = 0x55667788;
    CHECK(put(0xE0BEFFFC, &v, 4, 1) == 0 && verify(), "last word of a 64 kB page");
    CHECK(put(0xE0BF0000, &v, 4, 1) == 0 && verify(), "first word of the next one");
    CHECK(put(0xE0BFFFFC, &v, 4, 1) == 0 && put(0xE0C00000, &v, 4, 1) == 0 && verify(), "last and first word of two 1 MB sections");
    CHECK(put(0xE2243C90, &v, 4, 0) == 0 && verify(), "a page with RAM's attributes: flags wrong=%d", wrong_flags);

    static uint8_t big[0x3000];
    for (int i = 0; i < (int)sizeof big; i++) big[i] = rand();
    CHECK(put(0xE1F80804, big, sizeof big, 1) == 0 && verify(), "12 kB patch inside a 64 kB page");
    int r = put(0xE12FFFFC, big, 8, 1);
#ifdef CONFIG_MMU_SMALL_PAGES
    CHECK(r == 0 && verify(), "8 bytes across two sections: rc=%d", r);
    int before = ram_pages;
    CHECK(put(0xE1300FF8, big + 100, 0x1010, 1) == 0 && verify() && ram_pages == before + 2, "patch over a remapped page and two new ones: +%d pages", ram_pages - before);
#else
    CHECK(r == E_PATCH_BAD_MMU_PAGE && verify(), "8 bytes across two sections are refused: rc=%d", r);
#endif

    /* the unpatch path: write the ROM bytes back into the copies */
    for (uint32_t a = 0; a < ROM_SIZE; a += 0x1000)
        if (memcmp(want + a, rom + a, 0x1000)) { write_through(ROM + a, rom + a, 0x1000); memcpy(want + a, rom + a, 0x1000); }
    CHECK(verify() && memcmp(want, rom, ROM_SIZE) == 0, "unpatched: the CPU reads the ROM again");

    /* run out of pages: refused, and everything still reads right */
    int n = 0;
    for (r = 0; r == 0 && n < 200; n++) r = put(0xE3000010 + n * MMU_BACKING_SIZE, &v, 4, 1);
    CHECK(r == E_PATCH_BAD_MMU_PAGE && verify(), "pool empty after %d more pages: rc=%d, bytes wrong=%d", n - 1, r, wrong_bytes);
#ifdef CONFIG_MMU_SMALL_PAGES
    backing_page_index--;       /* one page left for a patch over two */
    ram_pages = memcmp(pages[MMU_RUNTIME_PAGES_MAX - 1], &want[0xE3000010 - ROM + (n - 2) * 0x1000 - 0x10], 0x1000);
    r = put(0xE3800FF8, big, 16, 1);
    CHECK(ram_pages == 0 && r == E_PATCH_BAD_MMU_PAGE && !memcmp((void *)(uintptr_t)walk(0xE3800000, &v), want + 0x3800000, 0x1000), "pool empty in the middle of a patch: rc=%d, first page still reads as ROM", r);
#endif
    backing_page_index = 0;     /* pages again, but too many sections (reuses the copies: don't read back) */
    for (r = 0, n = 0; r == 0 && n < 16; n++) r = put(0xE0000010 + n * 0x100000, &v, 4, 1);
    CHECK(r == E_PATCH_BAD_MMU_PAGE, "too many sections: rc=%d", r);

    printf(fails ? "RESULT FAIL (%d)\n" : "RESULT PASS\n", fails);
    return fails != 0;
}
"""
code = HEAD + re.sub(r"^#include.*\n|^extern .*\n", "", UTILS_H, flags=re.M)
code += "void dcache_clean(uint32_t, uint32_t); void dcache_clean_multicore(uint32_t, uint32_t); void icache_invalidate(uint32_t, uint32_t);\n"
code += re.sub(r"^#include.*\n|^extern .*\n", "", UTILS, flags=re.M)
code += """
#ifdef CONFIG_MMU_SMALL_PAGES
#define MMU_BACKING_SIZE 0x1000u
#else
#define MMU_BACKING_SIZE 0x10000u
#endif
#define MMU_BACKING_PER_64K (0x10000u / MMU_BACKING_SIZE)
"""
code += struct("mmu_L2_page_info") + struct("mmu_config") + "static struct mmu_config global_mmu_conf;\nstatic uint8_t *find_phys_mem(uint32_t);\n"
for f in ("l2_invalidate_pa take_backing_page backing_of L2_for_section L2_for_new_page write_through "
          "apply_data_patch find_phys_mem is_remapped").split():
    code += func(f)
code += MAIN
bad = 0
with tempfile.TemporaryDirectory() as d:
    open(f"{d}/t.c", "w").write(code)
    for name, flag in (("4 kB pages", ["-DCONFIG_MMU_SMALL_PAGES"]), ("64 kB pages", [])):
        print(f"--- {name}", flush=True)
        # addresses are 32 bits in the source: keep the program below 4 GB
        subprocess.run(["cc", "-std=gnu99", "-w", "-g", "-O1", "-fno-pie", "-no-pie", "-fsanitize=undefined", *flag, "-o", f"{d}/t", f"{d}/t.c"], check=True)
        bad |= subprocess.run([f"{d}/t"]).returncode
sys.exit(bad)
