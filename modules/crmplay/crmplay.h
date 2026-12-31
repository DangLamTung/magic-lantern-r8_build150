#ifndef _crmplay_h_
#define _crmplay_h_

#include <stdint.h>

#define CMP1_BYTES 64

struct crm_clip
{
    void *file;             /* FILE * */
    uint8_t *moov;
    const uint8_t *sizes;   /* CRM: big-endian 32-bit table */
    const uint8_t *offsets; /* CRM: big-endian 64-bit table */
    uint64_t *blocks;       /* MLV: offsets of the VIDF blocks found so far */
    uint32_t blocks_found;
    uint64_t next_block;
    int is_mlv;
    uint8_t cmp1[CMP1_BYTES];
    uint32_t frames;
    uint32_t max_frame_bytes;
    uint32_t width;
    uint32_t height;
    uint32_t bits;
    uint32_t timescale;
    uint32_t ticks_per_frame;
    uint32_t wb_red, wb_blue;   /* gains of the first frame, green is 1024; 0: unknown */
};

static inline uint32_t be16(const uint8_t *p) { return p[0] << 8 | p[1]; }
static inline uint32_t le16(const uint8_t *p) { return p[0] | p[1] << 8; }
static inline uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t) p[3] << 24; }
static inline uint32_t be32(const uint8_t *p) { return (uint32_t) p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

struct crm_frame
{
    const uint8_t *sample;
    uint32_t bytes;
};

/* All of these return 0 or a short error text */
const char *clip_open(struct crm_clip *clip, const char *path);
/* The buffer needs max_frame_bytes and has to be aligned to 64 bytes */
const char *clip_read(struct crm_clip *clip, uint32_t frame, uint8_t *buffer, struct crm_frame *result);
void clip_close(struct crm_clip *clip);

int decoder_init(void);
int decoder_free(void);              /* nobody uses the video block */
const char *decoder_open(const struct crm_clip *clip);
const char *decoder_frame(struct crm_clip *clip, uint32_t frame);
void decoder_close(void);
extern uint8_t *decoder_pixels;     /* little-endian packed Bayer, RGGB, width * bits / 8 bytes per row, uncached */
extern uint32_t decoder_read_us, decoder_decode_us;

#define SCREEN_W 900
#define SCREEN_H 600
#define COLOR_BACK  0xFF000000u
#define COLOR_TEXT  0xFFE8E8E8u
#define COLOR_DIM   0xFF9A9A9Au
#define COLOR_MARK  0xFFFF9A1Fu

struct area { int x, y, w, h; };

/* A picture goes to the whole screen (area = 0) or to a part of the canvas, a hidden page that canvas_show copies to the screen */
const char *screen_open(const struct crm_clip *clip, const struct area *area);
void screen_draw(const uint8_t *pixels, int whole, uint32_t done, uint32_t total); /* whole = 0: every second line, alternating */
void screen_close(void);
void screen_clear(void);
void screen_keep(void);             /* cancels a redraw that would replace the picture with Magic Lantern's own page */
int screen_lost(void);              /* Magic Lantern has cleared the screen */
int canvas_open(void);
void canvas_close(void);
void canvas_show(void);
void canvas_fill(struct area area, uint32_t color);
void draw_text(int on_canvas, int x, int y, uint32_t color, const char *text);

#endif
