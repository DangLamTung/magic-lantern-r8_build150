/* Draws a Bayer frame into Magic Lantern's own screen layer: one RGGB cell per screen pixel */

#include <dryos.h>
#include <bmp.h>
#include <string.h>
#include <mem.h>
#include "crmplay.h"

#pragma GCC optimize ("O2")

#define CANON_LAYER_W   2048    /* Canon's layer, used when Magic Lantern has none; the screen starts at 190,37 */
#define CANON_LAYER_AT  (37 * CANON_LAYER_W + 190)
#define XCM_PTR         0x145950u
#define BLACK           512     /* of 12 bits; 10 and 14-bit pictures are scaled */
#define WHITE           4095
#define THUMB_GREEN     400     /* average a dark thumbnail is brightened to, at most 16 times */
#define TEXT_H          26
#define TEXT_W          720
#define PROGRESS_H      4

/* Same start as struct MARV in src/vram.h for DIGIC X */
struct layer { uint32_t signature; uint32_t *pixels; uint32_t opacity, unused, bus[2], flags, width, height; };
extern struct layer *rgb_vram_info;
extern struct semaphore *winsys_sem;
extern int XimrExe(void *);

struct tables
{
    uint8_t red[WHITE + 1], green[WHITE + 1], blue[WHITE + 1];
    uint16_t cell[SCREEN_W];
    uint32_t line[SCREEN_W];
    uint32_t rows[2][(6016 * 14 / 8 + 40) / 4];
};

static struct tables *t = 0;
static int field, out_w, out_h, src_h, bits, row_bytes, tables_ready, wb_red, wb_blue;
static struct area area;
static int to_canvas;
static uint32_t *canvas = 0;

static uint32_t square_root(uint32_t v)
{
    uint32_t r = 0;
    for (uint32_t bit = 1 << 15; bit; bit >>= 1)
        if ((r + bit) * (r + bit) <= v) r += bit;
    return r;
}

/* Gamma 2.0, gain in 1/256 */
static uint8_t level(int value, int range, int gain)
{
    if (value <= 0) return 0;
    uint32_t linear = (uint32_t) value * gain / range;      /* 256 = white */
    return linear >= 256 ? 255 : square_root((uint32_t) value * gain / 256 * 65025 / range);
}

/* Two neighbours of a row, the first one in the low bits. x is even, so they start at a byte or in the middle of one. */
static inline uint32_t two_pixels(const uint8_t *row, uint32_t x)
{
    uint32_t bit = x * bits;
    const uint8_t *p = row + bit / 8;
    return (p[0] | p[1] << 8 | p[2] << 16 | (uint32_t) p[3] << 24) >> (bit & 7);
}

static inline uint32_t to_12_bits(uint32_t value)
{
    value &= (1 << bits) - 1;
    return bits > 12 ? value >> (bits - 12) : value << (12 - bits);
}

/* White balance of the clip. Clips from older versions do not have it, they get grey world. */
static void make_tables(const uint8_t *pixels)
{
    uint32_t red = 0, green = 0, blue = 0, count = 0;
    for (int y = 0; y < src_h; y += (src_h / 32) & ~1)
        for (int i = 0; i < 48; i++)
        {
            uint32_t x = (row_bytes * 8 / bits * i / 48) & ~1;
            uint32_t upper = two_pixels(pixels + y * row_bytes, x), lower = two_pixels(pixels + (y + 1) * row_bytes, x);
            red += to_12_bits(upper);
            green += to_12_bits(upper >> bits);
            blue += to_12_bits(lower >> bits);
            count++;
        }
    int r = (int)(red / count) - BLACK, g = (int)(green / count) - BLACK, b = (int)(blue / count) - BLACK;
    int red_gain = wb_red ? wb_red / 4 : r >= 8 && g >= 8 ? COERCE(g * 256 / r, 256, 1024) : 512;
    int blue_gain = wb_blue ? wb_blue / 4 : b >= 8 && g >= 8 ? COERCE(g * 256 / b, 256, 1024) : 400;
    int exposure = to_canvas ? COERCE(THUMB_GREEN * 16 / MAX(g, 1), 16, 256) : 16;      /* 16 = as recorded */
    for (int i = 0; i <= WHITE; i++)
    {
        t->red[i] = level(i - BLACK, WHITE - BLACK, red_gain * exposure / 16);
        t->green[i] = level(i - BLACK, WHITE - BLACK, 256 * exposure / 16);
        t->blue[i] = level(i - BLACK, WHITE - BLACK, blue_gain * exposure / 16);
    }
    tables_ready = 1;
}

/* Uncached memory is slow to read (34 MB/s with memcpy), so read 32 bytes at a time. May copy up to 31 bytes more. */
static void copy_uncached(uint32_t *to, const uint8_t *from, int bytes)
{
#ifdef __arm__
    asm volatile(
        "1: ldmia %1!, {r3-r8, r10, r12}\n"
        "   stmia %0!, {r3-r8, r10, r12}\n"
        "   subs %2, %2, #32\n"
        "   bgt 1b\n"
        : "+r"(to), "+r"(from), "+r"(bytes) : : "r3", "r4", "r5", "r6", "r7", "r8", "r10", "r12", "cc", "memory");
#else
    memcpy(to, from, bytes);
#endif
}

const char *screen_open(const struct crm_clip *clip, const struct area *part)
{
    area = part ? *part : (struct area) { 0, 0, SCREEN_W, SCREEN_H };
    to_canvas = !!part;
    t = malloc(sizeof(*t));
    if (!t) return "no memory";
    src_h = clip->height;
    bits = clip->bits;
    wb_red = clip->wb_red;
    wb_blue = clip->wb_blue;
    row_bytes = clip->width * bits / 8;
    out_w = area.w;
    out_h = area.w * clip->height / clip->width;
    if (out_h > area.h)
    {
        out_h = area.h;
        out_w = area.h * clip->width / clip->height;
    }
    for (int x = 0; x < out_w; x++)
    {
        uint32_t pair = (uint32_t) x * (clip->width / 2) / out_w;
        t->cell[x] = bits == 12 ? pair * 3 : pair * 2;      /* byte in the row, or pixel */
    }
    tables_ready = 0;
    return 0;
}

static uint32_t *screen_start(int on_canvas, uint32_t *pitch)
{
    if (on_canvas)
    {
        *pitch = SCREEN_W;
        return canvas;
    }
    struct layer *layer = rgb_vram_info;
    if (!layer || !layer->pixels || layer->width < SCREEN_W || layer->height < SCREEN_H) return 0;
    *pitch = layer->width;
    return layer->pixels + (layer->width == CANON_LAYER_W ? CANON_LAYER_AT : 0);
}

static void show(void)
{
    take_semaphore(winsys_sem, 0);
    XimrExe((void *)(*(uint32_t *) XCM_PTR + 0x10));
    give_semaphore(winsys_sem);
}

void screen_draw(const uint8_t *pixels, int whole, uint32_t done, uint32_t total)
{
    uint32_t pitch;
    uint32_t *screen = screen_start(to_canvas, &pitch);
    if (!screen || !t) return;
    AcquireRecursiveLock(bmp_lock, 0);
    int first = !tables_ready;
    if (first) make_tables(pixels);

    int left = area.x + (area.w - out_w) / 2, top = area.y + (area.h - out_h) / 2;
    if (first)
    {
        for (int x = 0; x < area.w; x++) t->line[x] = COLOR_BACK;
        for (int y = 0; y < area.h; y++) memcpy(screen + (area.y + y) * pitch + area.x, t->line, area.w * 4);
    }
    whole |= first;
    field ^= 1;
    for (int y = whole ? 0 : field; y < out_h; y += whole ? 1 : 2)
    {
        const uint8_t *row = pixels + (uint32_t) y * (src_h / 2) / out_h * 2 * row_bytes;
        copy_uncached(t->rows[0], row, row_bytes);
        copy_uncached(t->rows[1], row + row_bytes, row_bytes);
        const uint8_t *upper = (const uint8_t *) t->rows[0], *lower = (const uint8_t *) t->rows[1];
        const uint16_t *cell = t->cell;
        uint32_t *to = t->line, *end = to + out_w;
        for (; bits != 12 && to < end; to++)
        {
            uint32_t x = *cell++, above = two_pixels(upper, x), below = two_pixels(lower, x);
            *to = 0xFF000000 | t->red[to_12_bits(above)] << 16 | t->green[to_12_bits(above >> bits)] << 8
                | t->blue[to_12_bits(below >> bits)];
        }
        for (; to < end; to++)
        {
            uint32_t at = *cell++;
            const uint8_t *a = upper + at, *b = lower + at;
            uint32_t middle = a[1];
            uint32_t red = a[0] | (middle & 15) << 8, green = middle >> 4 | a[2] << 4, blue = b[1] >> 4 | b[2] << 4;
            *to = 0xFF000000 | t->red[red] << 16 | t->green[green] << 8 | t->blue[blue];
        }
        memcpy(screen + (top + y) * pitch + left, t->line, out_w * 4);
    }
    if (total)
    {
        int end = (uint64_t) SCREEN_W * done / total;
        for (int x = 0; x < SCREEN_W; x++) t->line[x] = x < end ? COLOR_MARK : 0xFF303030;
        for (int y = SCREEN_H - PROGRESS_H; y < SCREEN_H; y++) memcpy(screen + y * pitch, t->line, SCREEN_W * 4);
    }
    if (!to_canvas) ml_refresh_display_needed = 0;
    ReleaseRecursiveLock(bmp_lock);
    if (!to_canvas && display_is_on()) show();
}

void screen_close(void)
{
    if (t) free(t);
    t = 0;
}

void screen_clear(void)
{
    clrscr();
    ml_refresh_display_needed = 1;
}

void screen_keep(void)
{
    ml_refresh_display_needed = 0;
}

int screen_lost(void)
{
    uint32_t pitch;
    uint32_t *screen = screen_start(0, &pitch);
    return screen && *(volatile uint32_t *) screen >> 24 != 0xFF;
}

int canvas_open(void)
{
    if (!canvas) canvas = malloc(SCREEN_W * SCREEN_H * 4);
    return canvas != 0;
}

void canvas_close(void)
{
    if (canvas) free(canvas);
    canvas = 0;
}

void canvas_show(void)
{
    uint32_t pitch;
    uint32_t *screen = screen_start(0, &pitch);
    if (!screen || !canvas) return;
    AcquireRecursiveLock(bmp_lock, 0);
    for (int y = 0; y < SCREEN_H; y++) memcpy(screen + y * pitch, canvas + y * SCREEN_W, SCREEN_W * 4);
    ml_refresh_display_needed = 0;
    ReleaseRecursiveLock(bmp_lock);
    if (display_is_on()) show();
}

void canvas_fill(struct area part, uint32_t color)
{
    if (!canvas) return;
    for (int y = part.y; y < part.y + part.h; y++)
        for (int x = part.x; x < part.x + part.w; x++) canvas[y * SCREEN_W + x] = color;
}

/* Magic Lantern writes the text into its own page of 720x480 color numbers, from there it is copied pixel by pixel. That keeps it
 * sharp, Magic Lantern itself scales that page to the screen. */
void draw_text(int on_canvas, int x, int y, uint32_t color, const char *text)
{
    uint32_t pitch;
    uint32_t *screen = screen_start(on_canvas, &pitch);
    if (!screen) return;
    AcquireRecursiveLock(bmp_lock, 0);
    bmp_fill(COLOR_BLACK, 0, 0, TEXT_W, TEXT_H);
    bmp_printf(FONT(FONT_MED, COLOR_WHITE, COLOR_BLACK), 0, 0, "%s", text);
    const uint8_t *page = bmp_vram();
    for (int row = 0; row < TEXT_H && y + row < SCREEN_H; row++)
        for (int column = 0; column < TEXT_W && x + column < SCREEN_W; column++)
            if (page[row * BMPPITCH + column] == COLOR_WHITE) screen[(y + row) * pitch + x + column] = color;
    bmp_fill(COLOR_EMPTY, 0, 0, TEXT_W, TEXT_H);
    ml_refresh_display_needed = 0;
    ReleaseRecursiveLock(bmp_lock);
}
