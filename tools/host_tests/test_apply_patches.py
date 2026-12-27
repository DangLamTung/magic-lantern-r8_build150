#!/usr/bin/env python3
"""Host test for apply_patches() / unpatch_memory() on MMU cameras.

Compiles the real functions from src/patch.c and src/patch_mmu.c. ROM is plain
memory here, and the remap is imitated by copying the RAM pages over it where
the camera would sync caches. This checks the bookkeeping, not caches or CPU1,
with 64 kB pages; test_mmu_remap.py checks the tables and the 4 kB pages.
Runs on macOS and Linux, needs a compiler that can build x86-64:

    python3 tools/host_tests/test_apply_patches.py [ML source tree]
"""
import os, platform, re, subprocess, sys, tempfile

ROOT = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(os.path.abspath(__file__)), "../..")
rd = lambda f: open(f"{ROOT}/src/{f}", encoding="latin-1").read()
PATCH_C, MMU_C, MMU_H = rd("patch.c"), rd("patch_mmu.c"), rd("patch_mmu.h")


def func(src, name):
    m = re.search(r"^(?:static )?[\w ]+\*?\s*\*?" + name + r"\([^;{]*\)\n\{.*?^\}\n", src, re.S | re.M)
    return m.group(0) if m else sys.exit(f"{name}() not found")


def struct(src, name):
    return re.search(r"^struct " + name + r"\n\{.*?^\};\n", src, re.S | re.M).group(0)


patch_h = rd("patch.h")
errs = "".join(re.findall(r"^#define E_(?:UN)?PATCH_.*\n", patch_h, re.M))
C = "#include <stdint.h>\n#include <stdio.h>\n#include <stdlib.h>\n#include <string.h>\n#include <sys/mman.h>\n" + errs
C += struct(patch_h, "patch") + struct(MMU_H, "mmu_L2_page_info") + struct(MMU_H, "mmu_config") + r"""
#define CONFIG_DIGIC_678X
#define MAX_PATCHES 96
#define COUNT(x) (sizeof(x) / sizeof((x)[0]))
#define MMU_PAGE_SIZE 0x10000
#define MMU_BACKING_SIZE MMU_PAGE_SIZE
#define MMU_BACKING_PER_64K 1
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MMU_L2_TABLE_SIZE 0x400
#define MMU_RUNTIME_PAGES_MAX 0
#define MMU_RUNTIME_L2_TABLES 0
#define IS_ROM_PTR(v) ((uintptr_t)(v) >= 0xE0000000u)
#define qprintf(...)
#define dbg_printf(...)
#define cli() 0
#define sei(x) (void)(x)
#define get_cpu_id() 0
#define dcache_clean(a, b)
#define dcache_clean_multicore(a, b)
#define dcache_clean_invalidate_va(a, b)
#define l2_invalidate_pa(a, b)
#define icache_invalidate(a, b)
#define memcpy_dryos memcpy
#define error_msg(e) ""
#define puts(x)
static int live_mallocs, fail_map;
static void *t_malloc(size_t n) { live_mallocs++; return malloc(n); }
static void t_free(void *p) { live_mallocs -= p != NULL; free(p); }
static char last_error[70]; int num_patches; struct patch patches_global[MAX_PATCHES];
static struct mmu_config global_mmu_conf; static uint32_t backing_page_index, mmu_globals_initialised = 1;
static struct mmu_L2_page_info L2[8];
static void _sync_caches(void)
{
    for (int i = 0; i < 8; i++) for (int j = 0; L2[i].in_use && j < 16; j++)
        if (L2[i].phys_mem[j]) memcpy((void *)(uintptr_t)(L2[i].virt_page_mapped + j * 0x10000), L2[i].phys_mem[j], 0x10000);
}
static uint32_t read_value(uint8_t *a, int i) { return *(uint32_t *)a; }
int _unpatch_memory(uint32_t a);
int unpatch_memory(uintptr_t a) { return _unpatch_memory(a); }
static uint8_t *find_phys_mem(uint32_t);
"""
body = "".join(func(MMU_C, f) for f in ("take_backing_page", "backing_of", "L2_for_section", "L2_for_new_page",
                                         "find_phys_mem", "write_through", "is_remapped"))
# patch_memory_rom(): keep the checks and the fast path, imitate the MMU part
rom = func(MMU_C, "patch_memory_rom")
rom = rom[:rom.index("    uint32_t old_int = cli();\n    uint64_t t_cli")] + r"""
    uint32_t page = (uint32_t)(uintptr_t)patch->addr & 0xffff0000;
    struct mmu_L2_page_info *t = fail_map ? NULL : L2_for_new_page(page);
    uint8_t *ram = t ? take_backing_page() : NULL;
    if (ram == NULL) return E_PATCH_BAD_MMU_PAGE;
    memcpy(ram, (void *)(uintptr_t)page, 0x10000);
    t->phys_mem[(page >> 16) & 0xf] = ram; t->virt_page_mapped = page & 0xfff00000; t->in_use = 1;
    write_through((uint32_t)(uintptr_t)patch->addr, patch->size > 4 ? patch->new_values : (uint8_t *)&patch->new_value, patch->size);
    _sync_caches();
    return 0;
}
"""
body += rom + "int apply_patch(struct patch *p) { return patch_memory_rom(p); }\n"
body += func(PATCH_C, "is_patch_still_applied") + func(PATCH_C, "apply_patches") + func(MMU_C, "_unpatch_memory")
body = re.sub(r"\bmalloc\(", "t_malloc(", re.sub(r"\bfree\(", "t_free(", body))
MAIN = r"""
static int fails;
#define CHECK(c, ...) do { int ok_ = (c); printf(ok_ ? "[ ok ] " : "[FAIL] "); printf(__VA_ARGS__); printf("\n"); fails += !ok_; } while (0)
#define W(a) (*(uint32_t *)(uintptr_t)(a))
static struct patch P(uint32_t a, uint32_t o, uint32_t n) { struct patch p = {0}; p.addr = (void *)(uintptr_t)a; p.old_value = o; p.new_value = n; p.size = 4; return p; }
static uint8_t zeros[16], news[16] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
static struct patch L(uint32_t a, int size) { struct patch p = {0}; p.addr = (void *)(uintptr_t)a; p.old_values = zeros; p.new_values = news; p.size = size; return p; }
static void reset(void)
{
    memset(L2, 0, sizeof L2); memset((void *)0xE0000000u, 0, 0x400000); memset((void *)0x40000000u, 0, 0x200000);
    memset(&global_mmu_conf, 0, sizeof global_mmu_conf); num_patches = backing_page_index = live_mallocs = fail_map = 0;
    global_mmu_conf.L2_tables = L2; global_mmu_conf.max_L2_tables = 8; global_mmu_conf.max_64k_pages_remapped = 16;
    global_mmu_conf.phys_mem_pages = (void *)0x40000000u;
}
int main(void)
{
    if (mmap((void *)0x40000000u, 0x200000, 3, MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0) == MAP_FAILED ||
        mmap((void *)0xE0000000u, 0x400000, 3, MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0) == MAP_FAILED) { perror("mmap"); return 2; }
    int r;

    reset(); struct patch a[1] = { P(0xE0012344, 0, 0xAAAA) }; r = apply_patches(a, 1);
    CHECK(r == 0 && W(0xE0012344) == 0xAAAA, "module A hooks an address");
    struct patch b[3] = { P(0xE0020000, 0, 0xB1), P(0xE0012344, 0xAAAA, 0xB2), P(0xE0030000, 0, 0xB3) };
    r = apply_patches(b, 3);
    CHECK(r == E_PATCH_ALREADY_PATCHED && W(0xE0012344) == 0xAAAA && num_patches == 1, "module B is refused there: rc=0x%x, A's hook reads 0x%x, %d patch(es)", r, W(0xE0012344), num_patches);
    CHECK(W(0xE0020000) == 0, "  B's earlier patch is rolled back");
    struct patch b2[2] = { P(0xE0020000, 0x1234, 0xB1), P(0xE0012344, 0xAAAA, 0xB2) };
    r = apply_patches(b2, 2);
    CHECK(r == E_PATCH_OLD_VALUE_MISMATCH && W(0xE0012344) == 0xAAAA && num_patches == 1, "B fails before it gets to A's address: rc=0x%x, A's hook reads 0x%x", r, W(0xE0012344));

    /* the next page's RAM copy sits right behind this one's, as in a runtime block */
    reset(); struct patch m[2] = { P(0xE0010000, 0, 1), P(0xE0020010, 0, 1) }; apply_patches(m, 2);
    uint8_t *next = L2[0].phys_mem[2];
    struct patch x[1] = { L(0xE001FFFC, 8) }; r = apply_patches(x, 1);
    CHECK(r == E_PATCH_BAD_MMU_PAGE && next == L2[0].phys_mem[1] + 0x10000 && W(next) == 0, "8 bytes across a 64K boundary, page already mapped: rc=0x%x, next page %s", r, W(next) == 0 ? "intact" : "OVERWRITTEN");
    x[0] = L(0xE003FFFC, 8); r = apply_patches(x, 1);
    CHECK(r == E_PATCH_BAD_MMU_PAGE, "  same on an unmapped page: rc=0x%x", r);
    x[0] = L(0xE001FFF8, 8); r = apply_patches(x, 1);
    CHECK(r == 0, "  the last 8 bytes of a page are still fine: rc=0x%x", r);

    reset(); fail_map = 1; x[0] = L(0xE0010000, 8); r = apply_patches(x, 1);
    CHECK(r != 0 && live_mallocs == 0, "long patch that can't be mapped leaks no buffer (%d)", live_mallocs);

    reset(); x[0] = L(0xE0010000, 16); apply_patches(x, 1);
    CHECK(is_patch_still_applied(&patches_global[0]), "16-byte patch is seen as applied");
    W(0xE001000C) ^= 1;
    CHECK(!is_patch_still_applied(&patches_global[0]), "  a change in its last word is noticed");
    W(0xE001000C) ^= 1; r = unpatch_memory(0xE0010000);
    CHECK(r == 0 && num_patches == 0 && live_mallocs == 0 && W(0xE001000C) == 0, "  and it can be removed");
    printf(fails ? "RESULT FAIL (%d)\n" : "RESULT PASS\n", fails);
    return fails != 0;
}
"""
flags = ["-arch", "x86_64", "-Wl,-pagezero_size,0x10000"] if platform.system() == "Darwin" else ["-m64", "-no-pie"]
with tempfile.TemporaryDirectory() as d:
    open(f"{d}/t.c", "w").write(C + body + MAIN)
    subprocess.run(["cc", "-std=gnu99", "-w", *flags, "-o", f"{d}/t", f"{d}/t.c"], check=True)
    sys.exit(subprocess.run([f"{d}/t"]).returncode)
