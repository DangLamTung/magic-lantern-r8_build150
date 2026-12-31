/* Canon's hardware CRX decoder. The camera stops or resets when it gets a wrong header or runs without power, so every frame and
 * the state of the hardware are checked before a call. */

#include <dryos.h>
#include <module.h>
#include <string.h>
#include <mem.h>
#include <timer.h>
#include <propvalues.h>
#include "crmplay.h"

#define DEC_MANAGER_PTR  0x12938u
#define DEC_BUSY         0x19Cu     /* current request, 0 = idle */
#define DEC_WIDTHS       0x64u      /* sizes with their own decoder id, 0x64..0xCC; those paths can stop the camera */
#define DEC_WIDTHS_END   0xD0u
#define MEMIF_ON_PTR     0x621Cu
#define VIDEO_USERS_PTR  0x4F20u    /* counted by video_on and video_off */
#define DEC_TIMEOUT_MS   2000       /* Canon's own timer reports an error after 1000 ms */
#define BUFFER_ALIGN     64

/* CPU address to bus address: one register per 256 MB, bits 31..28 = bus address, bits 2..0 = DRAM channel (src/ibus.h) */
#define MEMIF_WINDOWS    0xD2044080u

/* StartDecodeForInner: sample, bytes, output bus address, DRAM channel, pitch in pixels (0 = width), x, y, CMP1, bytes, callback,
 * context, 0, 0 */
static int (*const start_decode)(const void *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
    const void *, uint32_t, void (*)(uint32_t, uint32_t, uint32_t), uint32_t, uint32_t, uint32_t) = (void *) 0xE0A2D4CD;
/* Canon's player calls this pair around every movie. It counts users and powers the video block at 0xD2710000 and the decoder
 * memory. Without it the decoder's register writes reset the camera. */
static void (*const video_on)(int decoder, int encoder, int no_alloc) = (void *) 0xE05B7609;
static void (*const video_off)(int no_free) = (void *) 0xE05B77B1;

/* Fills the table of widths once */
static void (*const fill_widths)(uint32_t manager) = (void *) 0xE088237D;

static const uint8_t fill_widths_code[8] = { 0x3E, 0xB5, 0x00, 0x25, 0x04, 0x46, 0x00, 0x95 };
static const uint8_t start_decode_code[8] = { 0x2D, 0xE9, 0xFF, 0x5F, 0x07, 0x46, 0xC4, 0x4C };
static const uint8_t video_on_code[8] = { 0x2D, 0xE9, 0xF0, 0x47, 0x0E, 0x46, 0x96, 0xB0 };
static const uint8_t video_off_code[4] = { 0x70, 0xB5, 0x06, 0x46 };

uint8_t *decoder_pixels = 0;
uint32_t decoder_read_us = 0, decoder_decode_us = 0;

static struct semaphore *done_sem = 0;
static volatile uint32_t done_result, done_bytes;
static int broken = 0;      /* after a timeout the hardware may still use the buffers */
static int powered = 0;
static uint8_t *input = 0, *output = 0;

static uint8_t *align(uint8_t *p)
{
    return (uint8_t *)(((uint32_t) p + BUFFER_ALIGN - 1) & ~(BUFFER_ALIGN - 1));
}

static uint32_t bus_window(const void *cpu)
{
    uint32_t window = (uint32_t) cpu >> 28;
    return window < 12 ? *(volatile uint32_t *)(MEMIF_WINDOWS + 4 * window) : 0;
}

/* Runs in Canon's decoder task */
static void decode_done(uint32_t context, uint32_t output_or_error, uint32_t bytes)
{
    done_result = output_or_error;
    done_bytes = bytes;
    give_semaphore(done_sem);
}

static int decoder_idle(void)
{
    uint32_t manager = *(volatile uint32_t *) DEC_MANAGER_PTR;
    return manager > 0x1000 && manager < 0x40000000 && *(volatile uint32_t *)(manager + DEC_BUSY) == 0
        && *(volatile uint32_t *) MEMIF_ON_PTR == 1;
}

static int width_ok(uint32_t width)
{
    uint32_t manager = *(volatile uint32_t *) DEC_MANAGER_PTR;
    for (uint32_t i = DEC_WIDTHS; i < DEC_WIDTHS_END; i += 4)
        if (*(volatile uint32_t *)(manager + i) == width) return 0;
    return width != 1624 && width != 3936 && width != 6188 && width != 6192;
}

static int lossless(const struct crm_clip *clip)
{
    return clip->cmp1[1] == 0;
}

/* One tile, 12 bit lossy with 3 levels or 10 to 14 bit lossless: what mlv_lite records */
static int format_ok(const struct crm_clip *clip)
{
    const uint8_t *h = clip->cmp1;
    int known = lossless(clip) ? be32(h) == 0xFF000030 && (h[24] == 10 || h[24] == 12 || h[24] == 14) && (h[26] & 15) == 0
        : be32(h) == 0xFF10003C && h[24] == 12 && (h[26] & 15) == 3;
    return known && h[25] == 0x40 && be32(h + 16) == clip->width
        && be32(h + 20) == clip->height && clip->width >= 640 && clip->width <= 6016 && clip->height >= 256 && clip->height <= 5464
        && !(clip->width & 7) && !(clip->height & 1);
}

/* The chain of headers in front of the data: tile FF11, four planes FF12, their bands FF13 (lossless FF01, FF02, FF03). All sizes
 * have to add up. */
static int frame_ok(const uint8_t *sample, uint32_t bytes, uint32_t header_bytes, uint32_t codec)
{
    if (header_bytes < 32 || header_bytes > 0x1000 || bytes <= header_bytes) return 0;
    if (be16(sample) != codec + 1 || be32(sample + 4) != bytes - header_bytes) return 0;
    uint32_t planes = 0, plane_sum = 0, band_sum = 0, plane_bytes = 0;
    uint32_t end = header_bytes - (be32(sample + header_bytes - 4) == 0 ? 4 : 0);   /* padding to 8 bytes */
    for (uint32_t i = 4 + be16(sample + 2); i < end; )
    {
        uint32_t code = be16(sample + i), size = 4 + be16(sample + i + 2);
        if (size < 12 || i + size > end) return 0;
        if (code == codec + 2)
        {
            if (planes && band_sum != plane_bytes) return 0;
            plane_bytes = be32(sample + i + 4);
            plane_sum += plane_bytes;
            band_sum = 0;
            planes++;
        }
        else if (code == codec + 3 && planes) band_sum += be32(sample + i + 4);
        else return 0;
        i += size;
    }
    uint32_t table_bytes = be16(sample + 2) > 8 ? (be32(sample + 12) + 7) & ~7 : 0;
    return planes == 4 && band_sum == plane_bytes && plane_sum + table_bytes == bytes - header_bytes;
}

int decoder_init(void)
{
    if (!is_camera("R8", "1.5.0")
        || memcmp((void *) 0xE0A2D4CC, start_decode_code, sizeof(start_decode_code))
        || memcmp((void *) 0xE088237C, fill_widths_code, sizeof(fill_widths_code))
        || memcmp((void *) 0xE05B7608, video_on_code, sizeof(video_on_code))
        || memcmp((void *) 0xE05B77B0, video_off_code, sizeof(video_off_code))) return 0;
    done_sem = create_named_semaphore("crm_done", SEM_CREATE_LOCKED);
    return done_sem != 0;
}

int decoder_free(void)
{
    return *(volatile uint32_t *) VIDEO_USERS_PTR == 0 && decoder_idle();
}

const char *decoder_open(const struct crm_clip *clip)
{
    if (broken) return "restart the camera";
    if (lv || RECORDING || !decoder_free()) return "camera is busy";
    uint32_t manager = *(volatile uint32_t *) DEC_MANAGER_PTR;
    fill_widths(manager);
    if (!format_ok(clip) || !width_ok(clip->width)) return "format not supported";
    /* Canon's photo decoder resets the camera when it is started from here, see docs/CRM_PLAYBACK.md */
    if (lossless(clip)) return "lossless: not yet";
    input = fio_malloc(CMP1_BYTES + clip->max_frame_bytes + BUFFER_ALIGN);
    output = fio_malloc(clip->width * clip->height / 8 * clip->bits + 2 * BUFFER_ALIGN);
    if (!input || !output || !bus_window(input) || !(bus_window(output) & 7))
    {
        decoder_close();
        return "no memory";
    }
    decoder_pixels = align(output);
    memcpy(align(input), clip->cmp1, CMP1_BYTES);
    video_on(1, 0, 0);
    powered = 1;
    return 0;
}

const char *decoder_frame(struct crm_clip *clip, uint32_t frame)
{
    uint8_t *header = align(input);
    struct crm_frame data;
    uint32_t start_us = (uint32_t) get_us_clock();
    const char *error = clip_read(clip, frame, header + CMP1_BYTES, &data);
    if (error) return error;
    uint32_t read_us = (uint32_t) get_us_clock();
    decoder_read_us += read_us - start_us;
    if (!frame_ok(data.sample, data.bytes, be32(header + 28), be16(header))) return "damaged frame";
    if (lv || RECORDING || !decoder_idle()) return "camera is busy";

    uint32_t window = bus_window(decoder_pixels);
    uint32_t bus = (window & 0xF0000000) | ((uint32_t) decoder_pixels & 0x0FFFFFFF);
    while (take_semaphore_now(done_sem) == 0);
    done_result = done_bytes = 0;
    if (start_decode(data.sample, data.bytes, bus, window & 7, 0, 0, 0, header, 4 + be16(header + 2), decode_done, 0, 0, 0)) return "decoder refused";
    if (take_semaphore(done_sem, DEC_TIMEOUT_MS))
    {
        broken = 1;
        return "decoder timeout";
    }
    decoder_decode_us += (uint32_t) get_us_clock() - read_us;
    return done_result == 1 || !done_bytes ? "decoder error" : 0;
}

void decoder_close(void)
{
    if (!broken)
    {
        if (powered) video_off(0);
        if (input) fio_free(input);
        if (output) fio_free(output);
    }
    powered = 0;
    input = output = decoder_pixels = 0;
}
