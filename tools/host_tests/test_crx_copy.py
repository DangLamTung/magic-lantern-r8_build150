#!/usr/bin/env python3
"""Host test for crx_copy() of modules/raw_video/mlv_lite.

usage: test_crx_copy.py [FILE.c]      (default: modules/raw_video/mlv_lite/mlv_r8_crx.c)

Takes the real crx_copy() out of FILE.c and runs it with a slot on DRAM Ch3 and one in
normal memory. EDMAC is a memcpy. The Ch3 slot's `ptr` is a bus address, so it points to
an unmapped page here: a CPU access through it ends the test with a segmentation fault,
which is reported as FAIL. This checks address logic only, not the camera's hardware.
"""
import re, subprocess, sys, tempfile, os

default_target = os.path.join(
    os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))),
    "modules", "raw_video", "mlv_lite", "mlv_r8_crx.c",
)
target = sys.argv[1] if len(sys.argv) > 1 else default_target

src = open(target).read()
m = re.search(r'(?:static )?int crx_copy\(int slot_index.*?\n}\n', src, re.S)
if not m:
    sys.exit("crx_copy() not found")
body = m.group(0)

pre = r'''
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/mman.h>
#define CRX_AL64(x) (((x)+63)&~63)
#define CRX_COPY_LINE 4096
#define SIZE (1<<20)
#define ENC_BUS 0x100000000ull
#define RAM_BUS 0x200000000ull
static uint8_t *ENC, *MEM, *BAD;      /* encoder buffer, slot memory, unmapped page */
static int crx_cpu_copy;
static struct { uint8_t *ptr; int dram_ch; } slots[1];
static uint8_t *bus(uint64_t b)
{
    if (slots[0].dram_ch) return MEM + (b - (((uint64_t)3 << 40)));
    return MEM + (b - RAM_BUS);
}
static uint64_t slot_ibus(int i, int o) { return ((uint64_t)3 << 40) + o; }
static uint64_t exmem_cpu_to_ibus(const void *p) { return RAM_BUS + ((uint8_t *)p - MEM); }
static const void *craw_crx_cpu(uint64_t b) { return ENC + (b - ENC_BUS); }
static void slot_write32(int i, int o, uint32_t v) { memcpy(MEM + o, &v, 4); }
static int edmac_copy_rectangle_ibus(uint64_t d, uint64_t s, int sp, int sx, int sy,
                                     int dp, int dx, int dy, int w, int h)
{ memcpy(bus(d), ENC + (s - ENC_BUS), w * h); return 0; }
'''
post = r'''
int main(void)
{
    static const int sizes[] = {8, 112, 4096, 4104, 64000, 338072, 351704, 351864, 339008};
    static const int slack[] = {4096, 64, 8, 0};      /* free bytes after the piece */
    int bad = 0;
    ENC = malloc(SIZE); MEM = malloc(SIZE);
    BAD = mmap(0, SIZE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    for (int i = 0; i < SIZE; i++) ENC[i] = rand();
    for (int ch = 0; ch <= 3; ch += 3)
        for (int off = 872; off <= 880; off += 8)
            for (unsigned k = 0; k < sizeof(sizes) / 4; k++)
                for (int s = 0; s < 4; s++)
                {
                    int n = sizes[k], limit = off + n + slack[s];
                    slots[0].dram_ch = ch;
                    slots[0].ptr = ch ? BAD : MEM;
                    memset(MEM, 0xA5, SIZE);
                    printf("ch %d offset %d size %d room %d: ", ch, off, n, slack[s]); fflush(stdout);
                    int rc = crx_copy(0, off, limit, ENC_BUS, n), over = 0;
                    for (int i = limit; i < limit + 8192; i++) over |= MEM[i] != 0xA5;
                    int ok = !rc && !memcmp(MEM + off, ENC, n) && !over;
                    printf("%s\n", ok ? "ok" : rc ? "FAIL (refused)" : over ? "FAIL (past limit)" : "FAIL (wrong data)");
                    bad += !ok;
                }
    printf("%d failed\n", bad);
    return bad != 0;
}
'''
d = tempfile.mkdtemp()
c, exe = os.path.join(d, "t.c"), os.path.join(d, "t")
open(c, "w").write(pre + body + post)
subprocess.check_call(["gcc", "-w", "-O1", "-o", exe, c])
r = subprocess.run([exe], capture_output=True, text=True)
lines = r.stdout.splitlines()
print("\n".join(l for l in lines if "FAIL" in l) or "no failed case")
if r.returncode < 0:
    print("last case:", lines[-1] if lines else "none", "-> FAIL (CPU access through the bus address)")
print("RESULT", "PASS" if r.returncode == 0 else "FAIL")
sys.exit(r.returncode != 0)
