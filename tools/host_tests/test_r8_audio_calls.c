/* Host test for modules/raw_video/mlv_lite/r8_audio.c: the order of the calls into Canon
 *
 *   cc -Wall -Wextra -Wno-unused-parameter -o /tmp/t tools/host_tests/test_r8_audio_calls.c && /tmp/t
 *
 * A small model of Canon's audio device state machine (table at 0xE13C1234 in the R8 1.5.0
 * ROM). Canon asserts on a call in the wrong state, so does the model. It shows that our
 * order is right for that table, not that the table was understood correctly.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int line;
#define CHECK(c) do { if (!(c)) { printf("FAILED line %d (case %d): %s\n", __LINE__, line, #c); exit(1); } } while (0)
#define MAX(a,b) ((a) > (b) ? (a) : (b))
#define MIN(a,b) ((a) < (b) ? (a) : (b))

/* camera memory */
#define CTX   0x5000u
#define OBJ   0x5800u
#define ASTRM 0x6000u
#define AOBJ  0x6800u
#define APROC 0x7000u
#define RING_ADDR 0x10000000u
#define RING_LEN  1922048u
static uint32_t low[0x10000];
static uint8_t ring_mem[RING_LEN];
static uint32_t *cell(uint32_t a) { CHECK(a % 4 == 0 && a / 4 < 0x10000); return &low[a / 4]; }
#define RD32(a) (*cell(a))

static uint64_t clock_us;
static uint64_t get_us_clock(void) { return clock_us; }
static int get_ms_clock(void) { return clock_us / 1000; }
#define UNCACHEABLE(a) (ring_mem + ((a) - RING_ADDR))

static int allocated, no_memory;
static void *fio_malloc(uint32_t n) { if (no_memory) return 0; allocated++; return malloc(n); }
static void test_free(void *p) { if (p) allocated--; free(p); }
#define free test_free

/* Canon */
struct canon_stream { uint32_t w[8]; void *ctx;
    int (*start)(void *, int); int (*data)(void *, const uint32_t *);
    int (*stop)(void *, const uint32_t *); void (*full)(void *, int); };
struct canon_param { uint32_t w[10]; struct canon_stream s[2]; };

static struct canon_param cp;
static int ready, delivering, start_cbr_ms, start_result, stop_cbr_ms, refuse_param;
static uint64_t dma, sent, dma_from;
static const uint32_t origin = RING_LEN - 38400;    /* the first chunk wraps */
static char calls[64];
static void called(char c) { size_t n = strlen(calls); CHECK(n < 63); calls[n] = c; calls[n + 1] = 0; }
static uint32_t *st(void) { return cell(OBJ + 0x1C); }

static void info(int (*cb)(void *, const uint32_t *), uint32_t size)
{
    uint32_t i[0xE4 / 4] = { 1, size };
    uint32_t at = (origin + sent) % RING_LEN;
    i[0xD4 / 4] = RING_ADDR + at;
    i[0xD8 / 4] = size;
    if (at + size > RING_LEN)
    {
        i[0xD8 / 4] = RING_LEN - at;
        i[0xDC / 4] = RING_ADDR;
        i[0xE0 / 4] = size - (RING_LEN - at);
    }
    sent += size;
    cb(cp.s[0].ctx, i);
}

static int pending_start, pending_stop;
static void msleep(int ms)
{
    clock_us += ms * 1000;
    if (pending_start && (start_cbr_ms -= ms) <= 0) { pending_start = 0; cp.s[0].start(cp.s[0].ctx, start_result); }
    if (pending_stop && (stop_cbr_ms -= ms) <= 0) { pending_stop = 0; info(cp.s[0].stop, dma - sent); }
    if (!delivering) return;
    dma = (clock_us - dma_from) * 192 / 1000 & ~31ull;
    while (dma - sent >= 96000) info(cp.s[0].data, 96000);
}

static int SND_AudioInit(int id, int hdmi, int sync, int format)
{
    CHECK(id == 1 && hdmi == 0 && sync >= 0 && sync < 8 && format >= 0 && format < 4);
    CHECK(*st() == 1 || *st() == 4 || *st() == 5);
    called('i');
    if (*st() == 1) *st() = 4;
    *cell(CTX + 0xF8) |= 1;
    return 0;
}
static int SND_RecParam(void *p)
{
    memcpy(&cp, p, sizeof(cp));
    called('p');
    CHECK(cp.w[2] < 8 && cp.w[5] < 2);
    CHECK(cp.s[0].w[0] == 1 && cp.s[0].w[1] == 48000 && cp.s[0].w[2] == 16 && cp.s[0].w[3] == 2);
    CHECK(cp.s[0].w[4] == 0 && cp.s[0].w[6] == 1 && cp.s[1].w[6] == 4);
    ready = 1;
    return refuse_param ? 3 : 0;
}
static int SND_MovieStart(int id)
{
    CHECK(id == 2 && ready && *st() == 4 && *cell(AOBJ + 0x1C) == 0);
    called('s');
    *st() = 5;
    *cell(AOBJ + 0x1C) = 2;
    pending_start = 1;
    return 0;
}
static int SND_InStart(void)
{
    CHECK(*st() == 5 && !delivering);
    called('d');
    delivering = 1;
    dma = sent = 0;
    dma_from = clock_us;
    return 0;
}
static int SND_MovieStop(int id)
{
    CHECK(id == 3 && *st() == 5);
    called('S');
    clock_us += 50000;
    delivering = 0;
    pending_stop = 1;
    pending_start = 0;
    *st() = 4;
    *cell(AOBJ + 0x1C) = 0;
    return 0;
}
static int SND_AudioEnd(int id)
{
    CHECK(id == 4 && *st() == 4);
    called('e');
    *cell(CTX + 0xF8) &= ~1u;
    if (!*cell(CTX + 0xF8)) *st() = 1;
    memset(ring_mem, 0x55, sizeof(ring_mem));
    return 0;
}
static uint32_t APROC_WriteOffset(void) { return (origin + dma) % RING_LEN; }

#define AUD_BARRIER()
#include "../../modules/raw_video/mlv_lite/r8_audio_ring.h"
#define R8_AUDIO_HOST_TEST
#include "../../modules/raw_video/mlv_lite/r8_audio.c"

static void camera(int n)
{
    line = n;
    CHECK(sizeof(struct canon_stream) == 0x20 + 5 * sizeof(void *));
    memset(low, 0, sizeof(low));
    for (uint32_t i = 0; i < RING_LEN; i++) ring_mem[i] = 1 + i % 7;
    *cell(0xFC70) = CTX;   *cell(CTX + 4) = OBJ;    *st() = 4;
    *cell(CTX + 0xF8) = 0x10;                       /* level meter */
    *cell(CTX + 0x64) = 2;
    *cell(0xFC80) = ASTRM; *cell(ASTRM + 4) = AOBJ;
    *cell(0xFBC8 + 0x38) = APROC;
    *cell(APROC + 0x0C) = RING_ADDR;
    *cell(APROC + 0x34) = RING_LEN;
    calls[0] = 0;
    ready = delivering = pending_start = pending_stop = refuse_param = start_result = no_memory = 0;
    start_cbr_ms = 20;
    stop_cbr_ms = 0;
}

static uint64_t drain(uint64_t *last_ts)
{
    uint64_t sound = 0;
    int size;
    uint8_t *b;
    while ((b = r8_audio_block(&size)))
    {
        uint32_t len, space;
        uint64_t ts;
        memcpy(&len, b + 4, 4);
        memcpy(&ts, b + 8, 8);
        memcpy(&space, b + 20, 4);
        CHECK(!memcmp(b, "AUDF", 4) && (int) len == size && size % 512 == 0);
        CHECK(ts > *last_ts && size == AUD_BLOCK);
        *last_ts = ts;
        sound += len - 24 - space;
    }
    return sound;
}

static void refused(int n, const char *text)
{
    const char *why = r8_audio_start(clock_us);
    CHECK(why && strstr(why, text));
    int size;
    char report[1024];
    CHECK(!r8_audio_block(&size) && !r8_audio_report(report, sizeof(report), 0));
    r8_audio_stop();
    r8_audio_end();
    (void) n;
}

int main(void)
{
    /* a clip */
    camera(1);
    clock_us = 0xFFFFFFFFull - 700000;      /* 32-bit wrap during the clip */
    uint64_t zero = clock_us, ts = 0, sound = 0;
    CHECK(r8_audio_start(zero) == 0 && !strcmp(calls, "ipsd"));
    CHECK(cp.w[2] == 2);                    /* Canon's own movie sync */
    uint64_t t0 = clock_us - zero;
    for (int i = 0; i < 200; i++) { msleep(25); sound += drain(&ts); }
    r8_audio_stop();
    sound += drain(&ts);
    r8_audio_end();
    r8_audio_end();
    CHECK(!strcmp(calls, "ipsdSe"));
    CHECK(ring.taken == dma && dma / 192 >= 4999 && sound == 960000);
    CHECK(time_ok && first_us - (int64_t) t0 >= -1 && first_us - (int64_t) t0 <= 200);
    CHECK(*st() == 4 && *cell(CTX + 0xF8) == 0x10 && allocated == 0);
    static char report[1024];
    int n = r8_audio_report(report, sizeof(report), 123456);
    CHECK(n > 0 && n == (int) strlen(report));
    CHECK(r8_audio_report(report, sizeof(report), 0) == 0);
    printf("%s", report);

    /* start and stop at once; stopped before the first chunk */
    camera(2);
    ts = 0;
    CHECK(r8_audio_start(clock_us) == 0);
    msleep(100);
    r8_audio_end();                         /* clip did not start: thrown away */
    CHECK(!strcmp(calls, "ipsdSe") && allocated == 0);
    camera(3);
    zero = clock_us;
    CHECK(r8_audio_start(zero) == 0);
    t0 = clock_us - zero;
    msleep(100);
    r8_audio_stop();
    CHECK(drain(&ts) == 96000 && ring.taken == dma && dma > 0);
    CHECK(!time_ok && first_us >= (int64_t) t0 && first_us - (int64_t) t0 < 100000);
    r8_audio_end();
    CHECK(aud_rate_x100(&ring) == 0);

    /* no start callback, no stop callback */
    camera(4);
    start_cbr_ms = 100000;
    CHECK(r8_audio_start(clock_us) == 0 && !strcmp(calls, "ipsd"));
    stop_cbr_ms = 100000;
    r8_audio_end();
    CHECK(!strcmp(calls, "ipsdSe") && allocated == 0);

    /* Canon reports an error at the start / refuses the parameters */
    camera(5);
    start_result = 1;
    refused(5, "could not start");
    CHECK(!strcmp(calls, "ipsSe") && allocated == 0 && *cell(CTX + 0xF8) == 0x10);
    camera(6);
    refuse_param = 1;
    refused(6, "SetRecParam");
    CHECK(!strcmp(calls, "ipe") && allocated == 0);

    /* everything else is refused without one call */
    static const struct { uint32_t addr, value; const char *why; } cases[] = {
        { 0xFC70, 0, "not running" }, { CTX + 4, 0, "not running" },
        { OBJ + 0x1C, 0, "busy" }, { OBJ + 0x1C, 1, "Sound recording" },
        { OBJ + 0x1C, 2, "busy" }, { OBJ + 0x1C, 3, "busy" }, { OBJ + 0x1C, 5, "busy" },
        { CTX + 0xF8, 0x11, "in use" }, { CTX + 0xF8, 0x1010, "in use" }, { CTX + 0xF8, 0x100010, "in use" },
        { CTX + 0xFC, 6, "streaming" }, { AOBJ + 0x1C, 1, "stream busy" }, { AOBJ + 0x1C, 2, "stream busy" },
        { 0xFBC8 + 0x38, 0, "no audio buffer" }, { APROC + 0x0C, 0, "unknown" }, { APROC + 0x34, 4096, "unknown" },
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        camera(100 + i);
        *cell(cases[i].addr) = cases[i].value;
        refused(100 + i, cases[i].why);
        CHECK(!calls[0]);
    }
    camera(7);
    no_memory = 1;
    refused(7, "no memory");
    CHECK(!calls[0]);

    printf("OK\n");
    return 0;
}
