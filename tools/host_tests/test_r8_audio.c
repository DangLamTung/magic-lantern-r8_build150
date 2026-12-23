/* Host test for modules/raw_video/mlv_lite/r8_audio.c and r8_audio_ring.h
 *
 *   cc -Wall -Wextra -o /tmp/t tools/host_tests/test_r8_audio.c && /tmp/t [out.mlv]
 *
 * A model of Canon's DMA ring writes numbered samples and announces them the way the R8 ROM
 * does (chunks of 96000 bytes, two pieces when the ring wraps, the rest after the stop with
 * a second piece rounded up to 8 bytes). The writer is slow, sometimes much too slow. The
 * sound in the AUDF blocks must have the exact length and every sample must be at its place
 * or silent. With a file name, one run is also written as an MLV, for mlv_dump / MLV App.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../modules/raw_video/mlv_lite/r8_audio_ring.h"

#define RING  1922048u          /* as on the R8 */
#define BASE  0x10203040u
#define CHUNK 96000u

static uint8_t mem[RING];
static struct aud_ring r;
static uint64_t us;             /* clock */
static uint64_t dma;            /* bytes written since the DMA start */
static uint64_t dma_start_us;
static uint32_t first;          /* where the clip starts in the ring */
static uint64_t announced;
static uint32_t copy_us;        /* time that one look at the clock takes */
static int checks;

#define CHECK(c) do { checks++; if (!(c)) { \
    printf("FAILED line %d: %s\n", __LINE__, #c); exit(1); } } while (0)

/* sample n: left = low bits, right = high bits; never 0 on the right */
static uint32_t sample(uint64_t n) { return (uint32_t)((n & 0xFFFF) | (((n >> 16) + 1) << 16)); }

static void announce(uint32_t size, int last)
{
    uint32_t start = (first + announced) % RING;
    uint32_t s1 = size, a2 = 0, s2 = 0;
    if (start + size > RING || (last && start + size == RING))
    {
        s1 = RING - start;
        a2 = BASE;
        s2 = size - s1;
        if (last) s2 = (s2 + 8) & ~7u;
    }
    aud_push(&r, BASE + start, s1, a2, s2, size, (uint32_t) us, last);
    announced += size;
}

static void run_to(uint64_t t)
{
    while (us < t)
    {
        us += 1000;
        uint64_t end = (us - dma_start_us) * 192 / 1000 & ~3ull;
        for (; dma < end; dma += 4)
        {
            uint32_t s = sample(dma / 4);
            memcpy(mem + (first + dma) % RING, &s, 4);
        }
        if (dma - announced >= CHUNK + 1000) announce(CHUNK, 0);   /* 5 ms late */
    }
}

static const uint8_t *map(uint32_t a) { return mem + (a - BASE); }
static uint32_t now(void) { if (copy_us) run_to(us + copy_us); return (uint32_t) us; }

static uint64_t total, silent, wrong, lost;     /* bytes; wrong: samples */
static uint64_t next_start;

static int writer(FILE *f, int64_t t0, int flush)
{
    static uint8_t buf[AUD_BLOCK] __attribute__((aligned(8)));
    uint64_t start;
    if (!aud_block(&r, buf, flush, &start, map, now)) return 0;

    uint32_t block, space;
    memcpy(&block, buf + 4, 4);
    memcpy(&space, buf + 20, 4);
    CHECK(block == AUD_BLOCK && block % 512 == 0 && AUD_HDR + space + AUD_DATA == block);
    CHECK(start == next_start);
    for (uint32_t i = 0; i < AUD_DATA; i += 4)
    {
        uint32_t s;
        memcpy(&s, buf + AUD_HDR + space + i, 4);
        if (!s) silent += 4;
        else if (s != sample((start + i) / 4)) wrong++;
    }
    total += AUD_DATA;
    next_start = start + AUD_DATA;
    if (f)
    {
        uint64_t ts = t0 + start * 1000 / 192;
        uint32_t number = start / AUD_DATA;
        memcpy(buf, "AUDF", 4);
        memcpy(buf + 8, &ts, 8);
        memcpy(buf + 16, &number, 4);
        fwrite(buf, AUD_BLOCK, 1, f);
    }
    return 1;
}

static void begin(uint32_t at, uint64_t clock)
{
    memset(mem, 0xEE, sizeof(mem));
    aud_init(&r, BASE, RING);
    us = dma_start_us = clock;
    dma = announced = 0;
    first = at;
    total = silent = wrong = next_start = 0;
    copy_us = 0;
}

static void finish(FILE *f, int64_t t0)
{
    copy_us = 0;                /* the DMA has stopped */
    announce((uint32_t)(dma - announced), 1);
    while (writer(f, t0, 0)) {}
    while (writer(f, t0, 1)) {}
    CHECK(r.taken == dma && total >= dma && total - dma < AUD_DATA);
    CHECK(wrong == 0);
    CHECK(silent == r.silence + (total - dma));
    lost = r.silence;
    CHECK(r.bytes == r.taken && r.bad == 0 && r.jumps == 0);
}

int main(int argc, char **argv)
{
    /* normal clip: 65 s, clock wraps at 32 bits on the way, writer every 40 ms */
    begin(1234560, 0xFFFFFFFFull - 20000000);
    int timed = 0;
    for (int i = 0; i < 1625; i++)
    {
        run_to(us + 40000);
        if (r.chunks && !timed)
        {
            uint32_t t0;
            uint32_t offset = (first + dma) % RING;
            CHECK(aud_first_sample(&r, offset, (uint32_t) us, &t0) == 1);
            CHECK(abs((int32_t)(t0 - (uint32_t) dma_start_us)) <= 30);
            /* a write position that makes no sense: use the callback, a few ms late */
            CHECK(aud_first_sample(&r, (offset + RING / 2) % RING, (uint32_t) us, &t0) == 0);
            int32_t late = t0 - (uint32_t) dma_start_us;
            CHECK(late >= 0 && late < 10000);
            CHECK(aud_first_sample(&r, RING, (uint32_t) us, &t0) == 0);
            timed = 1;
        }
        writer(0, 0, 0);
    }
    CHECK(timed);
    finish(0, 0);
    CHECK(lost == 0 && r.late == 0 && r.queue_full == 0);
    uint32_t rate = aud_rate_x100(&r);
    CHECK(rate > 4799000 && rate < 4801000);
    CHECK(r.rough_le < r.rough_be);
    printf("normal: %.3f s, %u blocks, %u.%02u Hz\n", total / 192000.0, r.blocks, rate / 100, rate % 100);

    /* writer stalls for 0.5 ... 30 s; the length stays right, nothing wrong is written */
    int late = 0, full = 0;
    for (int stall = 500; stall <= 30000; stall += 250)
    {
        begin((stall * 7919u * 32) % RING & ~31u, 5000000);
        copy_us = 3000;
        run_to(us + 2000000);
        while (writer(0, 0, 0)) {}
        run_to(us + stall * 1000ull);
        for (int i = 0; i < 100; i++) { writer(0, 0, 0); run_to(us + 20000); }
        finish(0, 0);
        if (stall <= 8000) CHECK(lost == 0);
        if (stall >= 11000) CHECK(r.late > 0);
        late += r.late > 0;
        full += r.queue_full > 0;
    }
    CHECK(full > 0);
    printf("stalls: %d of 119 with silence, %d with a full queue, no wrong sample\n", late, full);

    /* the clip stops at any place of the ring, also right at its end */
    for (uint32_t cut = 0; cut <= 64; cut += 4)
    {
        begin(RING - 38400 - 32 + (cut & ~31u), 1000);
        run_to(us + 200000);
        dma = 38400 + (cut & 31);
        for (uint64_t d = 0; d < dma; d += 4)
        {
            uint32_t s = sample(d / 4);
            memcpy(mem + (first + d) % RING, &s, 4);
        }
        finish(0, 0);
        CHECK(lost == 0);
    }

    /* nonsense from the callback is refused */
    begin(0, 0);
    aud_push(&r, BASE - 4, 400, 0, 0, 400, 0, 0);
    aud_push(&r, BASE + RING - 4, 400, 0, 0, 400, 0, 0);
    aud_push(&r, BASE + 2, 400, 0, 0, 400, 0, 0);
    aud_push(&r, BASE, 0xFFFFFFF0u, 0, 0, 0xFFFFFFF0u, 0, 0);
    aud_push(&r, 0, 0, BASE, 400, 400, 0, 0);
    aud_push(&r, 0, 0, 0, 0, 0, 0, 0);
    CHECK(r.bad == 5 && r.chunks == 0 && writer(0, 0, 0) == 0);

    /* big-endian samples are noticed */
    begin(0, 0);
    for (uint32_t i = 0; i < CHUNK; i += 4)
    {
        int v = (int)(i % 4000) - 2000;
        mem[i] = v >> 8; mem[i + 1] = v; mem[i + 2] = v >> 8; mem[i + 3] = v;
    }
    aud_push(&r, BASE, CHUNK, 0, 0, CHUNK, 0, 0);
    static uint8_t buf[AUD_BLOCK] __attribute__((aligned(8)));
    uint64_t start;
    CHECK(aud_block(&r, buf, 0, &start, map, now) && r.rough_be < r.rough_le);

    if (argc > 1)
    {
        /* 3.3 s of sound that starts 100 ms into the clip; MLVI + WAVI + AUDF */
        FILE *f = fopen(argv[1], "wb");
        CHECK(f);
        uint8_t h[512] = { 0 };
        uint32_t v;
        memcpy(h, "MLVI", 4); v = 52; memcpy(h + 4, &v, 4); memcpy(h + 8, "v2.0", 4);
        h[34] = 1;                                              /* audioClass */
        v = 25000; memcpy(h + 44, &v, 4); v = 1000; memcpy(h + 48, &v, 4);
        memcpy(h + 52, "WAVI", 4); v = 32; memcpy(h + 56, &v, 4); h[60] = 1;
        h[68] = 1; h[70] = 2; v = 48000; memcpy(h + 72, &v, 4);
        v = 192000; memcpy(h + 76, &v, 4); h[80] = 4; h[82] = 16;
        memcpy(h + 84, "NULL", 4); v = 512 - 84; memcpy(h + 88, &v, 4);
        fwrite(h, sizeof(h), 1, f);
        begin(1900000 & ~31u, 1000);
        for (int i = 0; i < 83; i++) { run_to(us + 40000); writer(f, 100000, 0); }
        finish(f, 100000);
        fclose(f);
        printf("%s: %llu bytes of sound\n", argv[1], (unsigned long long) dma);
    }

    printf("OK, %d checks\n", checks);
    return 0;
}
