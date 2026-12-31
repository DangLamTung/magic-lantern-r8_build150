/* Gives a .CRM file its header back, when the camera stopped before it was written.
 *
 *   gcc -O2 -Wall -o crm_repair tools/crm_repair.c       (in the top folder of the repository)
 *   crm_repair BROKEN.CRM NEW.CRM WIDTHxHEIGHT [frames per second, default 25]
 *
 * The recorder (modules/raw_video/mlv_lite/crm_rec.c) writes the frames after an empty
 * 16 MiB region. This finds them by their fixed start and their C-RAW headers, checks the
 * sizes, and lets the recorder's own code write the header into a copy. An incomplete last
 * frame is left out. Not restored: sound, and in the file header ISO, shutter, aperture and
 * lens (every frame still has the camera's metadata record).
 */
#define _FILE_OFFSET_BITS 64
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#define CRM_HOST_TEST
#define CRM_DATA_DIR "modules/raw_video/mlv_lite/crm/"
#define CRM_BARRIER()
#define MIN(a,b) ((a) < (b) ? (a) : (b))
#define MAX(a,b) ((a) > (b) ? (a) : (b))
#define ABS(a) ((a) > 0 ? (a) : -(a))
#define COERCE(x,lo,hi) MAX(MIN(x, hi), lo)
static int FIO_WriteFile(FILE *f, const void *p, size_t n) { return fwrite(p, 1, n, f); }
static int FIO_ReadFile(FILE *f, void *p, size_t n) { return fread(p, 1, n, f); }
static int64_t FIO_SeekSkipFile(FILE *f, int64_t pos, int whence) { return fseeko(f, pos, whence) ? -1 : ftello(f); }
#include "../modules/raw_video/mlv_lite/crm_rec.c"

/* the first bytes of a lossy C-RAW tile: FF11, 16 bytes; then its size */
static int crx_size(const uint8_t *p)
{
    uint32_t sub = 0;
    if (p[0] != 0xFF || p[1] != 0x11 || p[2] || p[3] != 0x10) return 0;
    /* tile header and the FF12 / FF13 headers up to the data, each with its length */
    while (sub < 4096 && p[sub] == 0xFF && p[sub + 1] >= 0x11 && p[sub + 1] <= 0x13)
        sub += 4 + (p[sub + 2] << 8 | p[sub + 3]);
    return ((sub + 7) & ~7) + crm_rd_be32(p + 4);
}

/* width and height are only in the lost header, so they have to be given */
int main(int argc, char **argv)
{
    int w = 0, h = 0;
    if (argc < 4 || sscanf(argv[3], "%dx%d", &w, &h) != 2 || w < 64 || h < 64 || (w | h) & 1)
    {
        fprintf(stderr, "usage: %s BROKEN.CRM NEW.CRM WIDTHxHEIGHT [fps]\n", argv[0]);
        return 2;
    }
    double fps = argc > 4 ? atof(argv[4]) : 25;

    FILE *in = fopen(argv[1], "rb");
    if (!in) { perror(argv[1]); return 1; }
    static uint8_t buf[CRM_FRAME_CRX + 8192];
    uint8_t first[4];
    if (fread(first, 1, 4, in) != 4 || memcmp(first, "\0\0\0\0", 4))
    {
        fprintf(stderr, "%s: the header is not empty, nothing to repair\n", argv[1]);
        return 1;
    }
    fseeko(in, 0, SEEK_END);
    int64_t end = ftello(in), pos = CRM_REGION;

    FILE *out = fopen(argv[2], "wbx");
    if (!out) { perror(argv[2]); return 1; }

    /* date and time of the clip from the first frame */
    int64_t at = pos;
    do
    {
        fseeko(in, at, SEEK_SET);
        if (fread(buf, 1, sizeof(buf), in) != sizeof(buf)) { fprintf(stderr, "no frames\n"); return 1; }
        at += 512;
    }
    while (!memcmp(buf, "NULL", 4));
    const uint8_t *t = buf + 8 + CRM_CTMD_TIME_AT;
    struct crm_rec_info info = { .width = w, .height = h, .fps_x1000 = fps * 1000 + 0.5,
        .year = t[2] | t[3] << 8, .month = t[4], .day = t[5], .hour = t[6], .min = t[7], .sec = t[8] };
    const char *why = crm_rec_init(malloc(CRM_REC_MEM), &info);
    if (why) { fprintf(stderr, "%s\n", why); return 1; }

    /* the encoder's main header: the same for every clip of the R8 except for the size */
    uint8_t cmp1[CRM_CMP1_SIZE] = { 0xFF, 0x10, 0, 0x3C, 0x02 };
    static const uint8_t rest[40] = {
        0x0C, 0x40, 0x33, 0, 0, 0, 0x03, 0x68, 0x80, 0, 0, 0, 1, 1, 0, 0, 1, 1, 0, 0,
        1, 1, 0, 0, 1, 1, 0, 0, 0, 0, 0, 8, 0x40, 0, 0, 0, 0x0E, 0, 0, 0 };
    crm_be32(cmp1 + 8, w);  crm_be32(cmp1 + 12, h);
    crm_be32(cmp1 + 16, w); crm_be32(cmp1 + 20, h);
    memcpy(cmp1 + 24, rest, sizeof(rest));
    uint32_t words[CRM_CMP1_SIZE / 4];
    memcpy(words, cmp1, sizeof(words));
    if (!crm_rec_set_cmp1(words, sizeof(cmp1)) || !crm_rec_open(out)) { fprintf(stderr, "write error\n"); return 1; }

    int n = 0, last = -1;
    while (pos + (int64_t) sizeof(buf) <= end)
    {
        fseeko(in, pos, SEEK_SET);
        if (fread(buf, 1, sizeof(buf), in) != sizeof(buf)) break;
        int number = crm_rd_be32(buf);
        int size = crx_size(buf + CRM_FRAME_CRX);
        /* mlv_lite adds a check word before it rounds up */
        int64_t next = pos + ((CRM_FRAME_CRX + (int64_t) size + 4 + 511) & ~511ll);
        if (!memcmp(buf, "NULL", 4))
        {
            /* one sector in place of a lost frame */
            if (fwrite(buf, 1, 512, out) != 512) { perror("copy"); return 1; }
            pos += 512;
            continue;
        }
        if (!size || number <= last || number > last + 1000 || next > end)
        {
            printf("stopped at byte %lld: %s\n", (long long) pos,
                   next > end ? "incomplete frame" : size ? "frame number" : "not a frame");
            break;
        }
        uint8_t *frame = malloc(next - pos);
        fseeko(in, pos, SEEK_SET);
        if (fread(frame, 1, next - pos, in) != (size_t)(next - pos) ||
            fwrite(frame, 1, next - pos, out) != (size_t)(next - pos)) { perror("copy"); return 1; }
        free(frame);
        crm_rec_add_frame(number, pos, size);
        last = number;
        pos = next;
        n++;
    }
    if (!crm_rec_finish(out, pos) || fclose(out)) { fprintf(stderr, "header not written: %s\n", crm_rec_error()); return 1; }

    char text[600];
    crm_rec_report(text, sizeof(text));
    printf("%d frames, %lld of %lld bytes used\n%s", n, (long long) pos, (long long) end, text);
    return 0;
}
