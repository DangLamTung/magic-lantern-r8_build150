#ifndef _r8_audio_ring_h_
#define _r8_audio_ring_h_

/** Bookkeeping for MLV sound: Canon's DMA ring -> AUDF blocks.
 *
 * Canon's audio task announces about half a second of PCM at a time, as one or two pieces
 * of its ring buffer (two when it wraps). The callback only notes where they are; the
 * writer task copies them out later. The ring holds about 10 seconds, so the writer may
 * be late, but not without limit.
 *
 * The rule for everything that goes wrong here: the length of the sound must stay right.
 * What was overwritten or not noted becomes the same amount of silence, because MLV
 * programs join the AUDF blocks and only look at the time of the first one.
 *
 * No camera calls in here.
 */

#include <stdint.h>
#include <string.h>

#define AUD_RATE            48000
#define AUD_CHANNELS        2
#define AUD_BITS            16
#define AUD_FRAME           4           /* bytes per stereo sample */
#define AUD_BYTES_PER_MS    192

#define AUD_QUEUE           32          /* entries, one is always free: 15 s */
#define AUD_MARGIN          96000       /* stay half a second away from the DMA */

/* One AUDF block: 24 bytes of header, frameSpace, samples. All blocks have the same size:
 * mlv_dump puts block n at n * size in the WAV file, so a shorter last block would
 * overwrite the middle. A multiple of 512 keeps the video writes after it aligned. */
#define AUD_HDR             24          /* sizeof(mlv_audf_hdr_t) */
#define AUD_DATA            96000       /* half a second */
#define AUD_BLOCK           96256
#define AUD_SPACE           (AUD_BLOCK - AUD_HDR - AUD_DATA)

/* a full memory barrier: the callback and the writer may be on different CPUs */
#ifndef AUD_BARRIER
#define AUD_BARRIER()       __sync_synchronize()
#endif

struct aud_chunk
{
    uint32_t addr[2];
    uint32_t size[2];
    uint32_t silence;       /* bytes lost before this chunk */
    uint32_t time_us;       /* when it was announced; wraps, differences are fine */
};

struct aud_ring
{
    uint32_t base, size;                    /* Canon's ring */

    /* written by the callback only */
    struct aud_chunk q[AUD_QUEUE];
    volatile uint32_t tail;
    uint32_t next_addr;                     /* where the next chunk should start */
    uint32_t first_addr;
    uint32_t lost;                          /* bytes not noted yet (queue full) */
    uint32_t chunks, bad, queue_full, jumps;
    uint64_t bytes;                         /* announced */
    uint32_t first_us, last_us;             /* time of first / last regular chunk */
    uint64_t first_bytes, last_bytes;       /* total announced at that time */

    /* written by the writer only */
    volatile uint32_t head;
    uint32_t pos;                           /* bytes of q[head] already copied */
    uint32_t fill;                          /* bytes of samples in the block being filled */
    uint32_t blocks, late;
    uint64_t taken, silence;                /* bytes copied; of these, silence for lost sound */

    /* what the samples look like, for the log */
    int32_t  peak[2];
    uint64_t rough_le, rough_be;            /* sum of steps between samples */
};

static void aud_init(struct aud_ring *r, uint32_t base, uint32_t size)
{
    memset(r, 0, sizeof(*r));
    r->base = base;
    r->size = size;
}

static int aud_piece_ok(const struct aud_ring *r, uint32_t addr, uint32_t size)
{
    return size <= r->size && size % AUD_FRAME == 0 && addr % AUD_FRAME == 0 &&
           addr >= r->base && addr - r->base <= r->size - size;
}

/* Callback side. total: Canon's own sum. When the rest after a stop wraps, Canon rounds the
 * second piece up to 8 bytes, so the pieces can be longer than the sound.
 * last: this is that rest; it is not used to measure the rate. */
static void aud_push(struct aud_ring *r, uint32_t a1, uint32_t s1, uint32_t a2, uint32_t s2,
                     uint32_t total, uint32_t now_us, int last)
{
    total &= ~(AUD_FRAME - 1u);
    if (s1 > total)
        s1 = total;
    if (s2 > total - s1)
        s2 = total - s1;
    if (!s1 && !s2)
        return;

    /* a size that makes no sense says nothing about how much is missing */
    if (!s1 || !aud_piece_ok(r, a1, s1) || (s2 && !aud_piece_ok(r, a2, s2)) || s1 + s2 > r->size)
    {
        r->bad++;
        return;
    }

    if (!r->chunks)
        r->first_addr = a1;
    else if (a1 != r->next_addr)
        r->jumps++;
    r->next_addr = s2 ? a2 + s2 : a1 + s1;
    if (r->next_addr == r->base + r->size)
        r->next_addr = r->base;

    uint32_t t = r->tail;
    uint32_t next = (t + 1) % AUD_QUEUE;
    if (next == r->head)
    {
        r->chunks++;
        r->bytes += s1 + s2;
        if (!r->first_bytes)
        {
            r->first_us = now_us;
            r->first_bytes = r->bytes;
        }
        r->queue_full++;
        r->lost += s1 + s2;
        return;
    }
    struct aud_chunk *c = &r->q[t];
    c->addr[0] = a1;
    c->size[0] = s1;
    c->addr[1] = a2;
    c->size[1] = s2;
    c->silence = r->lost;
    c->time_us = now_us;
    r->lost = 0;

    r->chunks++;
    r->bytes += s1 + s2;
    if (!r->first_bytes)        /* also the rest, if the clip is shorter than one chunk */
    {
        r->first_us = now_us;
        r->first_bytes = r->bytes;
    }
    if (!last)
    {
        r->last_us = now_us;
        r->last_bytes = r->bytes;
    }
    AUD_BARRIER();
    r->tail = next;
}

/* is everything in this chunk still in the ring? */
static int aud_intact(const struct aud_ring *r, const struct aud_chunk *c, uint32_t now_us)
{
    uint64_t behind = (uint64_t)(uint32_t)(now_us - c->time_us) * AUD_BYTES_PER_MS / 1000;
    return behind + c->size[0] + c->size[1] + AUD_MARGIN <= r->size;
}

static int aud_abs(int x) { return x < 0 ? -x : x; }

/* p is aligned and probably uncached: one read per stereo sample */
static void aud_look(struct aud_ring *r, const uint8_t *p, uint32_t size)
{
    const uint32_t *w = (const uint32_t *) p;
    int le0 = 0, be0 = 0;
    uint32_t le_sum = 0, be_sum = 0;            /* 24000 samples * 65535 fit */
    int peak_l = r->peak[0], peak_r = r->peak[1];
    for (uint32_t i = 0; i < size / AUD_FRAME; i++)
    {
        uint32_t v = w[i];
        int le = (int16_t) v;
        int right = (int16_t)(v >> 16);
        int be = (int16_t)(v << 8 | (v >> 8 & 0xFF));
        if (aud_abs(le) > peak_l) peak_l = aud_abs(le);
        if (aud_abs(right) > peak_r) peak_r = aud_abs(right);
        if (i)
        {
            le_sum += aud_abs(le - le0);
            be_sum += aud_abs(be - be0);
        }
        le0 = le;
        be0 = be;
    }
    r->peak[0] = peak_l;
    r->peak[1] = peak_r;
    r->rough_le += le_sum;
    r->rough_be += be_sum;
}

/* Canon's samples are big-endian (measured on the first two clips with sound), MLV and
 * the rest of this module use little-endian. */
static void aud_copy_samples(uint8_t *out, const uint8_t *in, uint32_t size)
{
    uint32_t *o = (uint32_t *) out;
    const uint32_t *w = (const uint32_t *) in;
    for (uint32_t i = 0; i < size / AUD_FRAME; i++)
    {
        uint32_t v = w[i];
        o[i] = (v & 0x00FF00FF) << 8 | (v >> 8 & 0x00FF00FF);
    }
}

/* Copy from the oldest chunk into the block, as much as fits. */
static void aud_copy(struct aud_ring *r, uint8_t *out,
                     const uint8_t *(*map)(uint32_t), uint32_t (*now)(void))
{
    uint32_t h = r->head;
    AUD_BARRIER();
    struct aud_chunk c = r->q[h];

    uint32_t total = c.silence + c.size[0] + c.size[1];
    uint32_t data = total - r->pos;
    if (data > AUD_DATA - r->fill)
        data = AUD_DATA - r->fill;
    out += r->fill;

    /* the chunk is silence, piece 0, piece 1; copy bytes pos ... pos + data of that */
    uint32_t real = 0;
    uint32_t done = 0;
    uint32_t from = 0;
    int ok = aud_intact(r, &c, now());
    for (int i = -1; i < 2; i++)
    {
        uint32_t len = i < 0 ? c.silence : c.size[i];
        uint32_t skip = r->pos + done - from;
        if (skip < len && done < data)
        {
            uint32_t n = len - skip < data - done ? len - skip : data - done;
            if (i < 0 || !ok)
            {
                memset(out + done, 0, n);
            }
            else
            {
                aud_copy_samples(out + done, map(c.addr[i] + skip), n);
                real += n;
            }
            done += n;
        }
        from += len;
    }

    /* overwritten while we copied? */
    if (ok && !aud_intact(r, &c, now()))
    {
        ok = 0;
        real = 0;
        memset(out, 0, data);
    }
    if (!ok)
        r->late++;
    if (real)
        aud_look(r, out, data);

    r->taken += data;
    r->silence += data - real;
    r->fill += data;
    r->pos += data;
    if (r->pos == total)
    {
        r->pos = 0;
        AUD_BARRIER();
        r->head = (h + 1) % AUD_QUEUE;
    }
}

/** Writer side: collect sound in buf (AUD_BLOCK bytes, the same buffer every time).
 * Returns 1 when it holds a complete AUDF block. flush: also an incomplete one, filled up
 * with silence, after the last chunk of the clip.
 * Type, timestamp and frame number are left to the caller; *start is the position of the
 * first sample, in bytes from the start of the clip's sound.
 * map: ring address -> CPU address; now: the clock used for aud_push. */
static int aud_block(struct aud_ring *r, uint8_t *buf, int flush, uint64_t *start,
                     const uint8_t *(*map)(uint32_t), uint32_t (*now)(void))
{
    uint8_t *out = buf + AUD_BLOCK - AUD_DATA;

    while (r->fill < AUD_DATA && r->head != r->tail)
        aud_copy(r, out, map, now);

    if (r->fill < AUD_DATA)
    {
        if (!flush || !r->fill)
            return 0;
        memset(out + r->fill, 0, AUD_DATA - r->fill);
    }

    uint32_t size = AUD_BLOCK, space = AUD_SPACE;
    memset(buf, 0, AUD_BLOCK - AUD_DATA);
    memcpy(buf + 4, &size, 4);
    memcpy(buf + 20, &space, 4);
    *start = (uint64_t) r->blocks * AUD_DATA;
    r->blocks++;
    r->fill = 0;
    return 1;
}

/** When was the first sample recorded? (same clock as now_us)
 *
 * offset is where the DMA is writing at now_us. It has passed all bytes since the first
 * chunk's start. The estimate must agree with the callbacks: they can only come after the
 * sound they announce, and not long after it. Returns 1 if it does; if not, *t0 is
 * derived from the first callback, which is late by its own delay. */
static int aud_first_sample(const struct aud_ring *r, uint32_t offset, uint32_t now_us, uint32_t *t0)
{
    uint32_t by_callback = r->first_us - (uint32_t)(r->first_bytes * 1000 / AUD_BYTES_PER_MS);
    *t0 = by_callback;
    if (offset >= r->size)
        return 0;

    uint32_t passed = (offset + r->size - (r->first_addr - r->base)) % r->size;
    uint32_t by_dma = now_us - (uint32_t)((uint64_t)passed * 1000 / AUD_BYTES_PER_MS);
    int32_t callback_delay = by_callback - by_dma;
    if (callback_delay < -2000 || callback_delay > 100000)
        return 0;
    *t0 = by_dma;
    return 1;
}

/* measured sample rate in 0.01 Hz, from the first to the last regular chunk; 0 = unknown */
static uint32_t aud_rate_x100(const struct aud_ring *r)
{
    uint32_t us = r->last_us - r->first_us;
    if (r->last_bytes <= r->first_bytes || us < 1000000)
        return 0;
    return (r->last_bytes - r->first_bytes) / AUD_FRAME * 100000000ull / us;
}

#endif
