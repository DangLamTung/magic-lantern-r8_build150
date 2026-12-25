/* Read-only MP4 box & Canon EXIF TIFF exposure parser for gyroprb. */
#include <dryos.h>
#include <fio-ml.h>
#include <string.h>
#include "mp4_meta.h"

uint32_t gp_bswap32(uint32_t w)
{
    return ((w >> 24) & 0xFFu) | ((w >> 8) & 0xFF00u) |
           ((w << 8) & 0xFF0000u) | ((w << 24) & 0xFF000000u);
}

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static uint32_t le32(const uint8_t *p)
{
    return ((uint32_t)p[3] << 24) | ((uint32_t)p[2] << 16) | ((uint32_t)p[1] << 8) | p[0];
}

static uint32_t le16(const uint8_t *p)
{
    return ((uint32_t)p[1] << 8) | p[0];
}

/* ExposureTime (0x829A) of one little-endian TIFF block, us; 0 = none. */
static uint32_t tiff_exposure_us(const uint8_t *t, uint32_t len)
{
    uint32_t ifd = 8;
    for (int depth = 0; depth < 2; depth++)
    {
        if (ifd > len || len - ifd < 2u) return 0;
        uint32_t n = le16(t + ifd);
        uint32_t exif = 0;
        if (n > 512u || (len - ifd - 2u) / 12u < n) return 0;
        for (uint32_t i = 0; i < n; i++)
        {
            const uint8_t *e = t + ifd + 2u + i * 12u;
            uint32_t tag = le16(e), type = le16(e + 2), cnt = le32(e + 4), val = le32(e + 8);
            if (tag == 0x829Au && type == 5u && cnt == 1u)
            {
                if (val > len || len - val < 8u) return 0;
                uint32_t num = le32(t + val), den = le32(t + val + 4u);
                if (!num || !den) return 0;
                uint64_t us = ((uint64_t)num * 1000000u + den / 2u) / den;
                return us > 60000000u ? 0 : (uint32_t)us;
            }
            if (tag == 0x8769u) exif = val;
        }
        if (!exif) return 0;
        ifd = exif;
    }
    return 0;
}

/* Canon stores its EXIF as plain TIFF blocks near the start of the MP4.  Use
 * the value only if every block that has one agrees. */
static uint32_t mp4_exif_exposure_us(const uint8_t *b, uint32_t len)
{
    static const uint8_t magic[8] = { 'I', 'I', 0x2A, 0, 8, 0, 0, 0 };
    uint32_t found = 0;
    for (uint32_t i = 0; i + 16u <= len; i++)
    {
        if (b[i] != 'I' || memcmp(b + i, magic, sizeof(magic)) != 0) continue;
        uint32_t us = tiff_exposure_us(b + i, len - i);
        if (!us) continue;
        if (found && found != us) return 0;
        found = us;
    }
    return found;
}

static int mp4_read(FILE *f, uint8_t *buf, uint64_t off, uint32_t len)
{
    if (FIO_SeekSkipFile(f, (int64_t)off, SEEK_SET) != (int64_t)off) return 0;
    return FIO_ReadFile(f, buf, len) == (int)len;
}

/* Find the first `type` box in [pos,end); returns its payload range. */
static int mp4_find(FILE *f, uint8_t *buf, uint64_t pos, uint64_t end, const char *type,
                    uint64_t *data, uint64_t *data_end)
{
    for (int i = 0; i < 64 && pos + 8u <= end; i++)
    {
        uint32_t hdr = 8;
        if (!mp4_read(f, buf, pos, 8)) return 0;
        uint64_t size = be32(buf);
        int match = memcmp(buf + 4, type, 4) == 0;
        if (size == 1u)
        {
            hdr = 16;
            if (pos + 16u > end || !mp4_read(f, buf, pos + 8u, 8)) return 0;
            size = ((uint64_t)be32(buf) << 32) | be32(buf + 4);
        }
        else if (size == 0u) size = end - pos;
        if (size < hdr || size > end - pos) return 0;
        if (match)
        {
            *data = pos + hdr;
            *data_end = pos + size;
            return 1;
        }
        pos += size;
    }
    return 0;
}

static int mp4_parse_video(FILE *f, uint8_t *buf, uint64_t fsize, struct gp_mp4_info *mi)
{
    uint64_t moov, moov_e, trak, trak_e, mdia, mdia_e, d, e, stbl, stbl_e;
    if (!mp4_find(f, buf, 0, fsize, "moov", &moov, &moov_e)) return 0;
    for (int i = 0; ; i++)
    {
        if (i >= 8 || !mp4_find(f, buf, moov, moov_e, "trak", &trak, &trak_e)) return 0;
        moov = trak_e;
        if (mp4_find(f, buf, trak, trak_e, "mdia", &mdia, &mdia_e) &&
            mp4_find(f, buf, mdia, mdia_e, "hdlr", &d, &e) && e - d >= 12u &&
            mp4_read(f, buf, d, 12) && memcmp(buf + 8, "vide", 4) == 0)
            break;
    }
    if (!mp4_find(f, buf, mdia, mdia_e, "mdhd", &d, &e) || e - d < 24u ||
        !mp4_read(f, buf, d, 24)) return 0;
    mi->timescale = be32(buf + (buf[0] == 1 ? 20 : 12));

    if (!mp4_find(f, buf, mdia, mdia_e, "minf", &d, &e) ||
        !mp4_find(f, buf, d, e, "stbl", &stbl, &stbl_e)) return 0;

    if (!mp4_find(f, buf, stbl, stbl_e, "stsd", &d, &e) || e - d < 44u ||
        !mp4_read(f, buf, d, 44)) return 0;
    mi->codec  = be32(buf + 12);
    mi->width  = ((uint32_t)buf[40] << 8) | buf[41];
    mi->height = ((uint32_t)buf[42] << 8) | buf[43];

    if (!mp4_find(f, buf, stbl, stbl_e, "stsz", &d, &e) || e - d < 12u ||
        !mp4_read(f, buf, d, 12)) return 0;
    mi->frames = be32(buf + 8);

    if (!mp4_find(f, buf, stbl, stbl_e, "stts", &d, &e) || e - d < 8u ||
        !mp4_read(f, buf, d, 8)) return 0;
    uint32_t n = be32(buf + 4), sum = 0;
    if (!n || n > GP_MP4_BUF_SIZE / 8u || (e - d - 8u) < (uint64_t)n * 8u ||
        !mp4_read(f, buf, d + 8u, n * 8u)) return 0;
    mi->cfr25 = mi->timescale != 0;
    for (uint32_t i = 0; i < n; i++)
    {
        sum += be32(buf + i * 8u);
        if ((uint64_t)be32(buf + i * 8u + 4u) * GP_GATE_FPS != mi->timescale) mi->cfr25 = 0;
    }
    return sum == mi->frames;
}

/* Read-only look at the finished clip: frame count, rate, size, EXIF exposure. */
void gp_mp4_probe_path(const char *path, struct gp_mp4_info *mi)
{
    memset(mi, 0, sizeof(*mi));
    if (!path || !path[0]) return;
    uint8_t *buf = fio_malloc(GP_MP4_BUF_SIZE); /* FIO_ReadFile asserts on >8K cached reads */
    if (!buf) return;
    for (int attempt = 0; attempt < 5 && !mi->moov_ok; attempt++)
    {
        if (attempt) msleep(300);               /* Canon may still be finalizing */
        memset(mi, 0, sizeof(*mi));
        FILE *f = FIO_OpenFile(path, O_RDONLY | O_SYNC);
        if (!f) continue;
        int64_t fsize = FIO_SeekSkipFile(f, 0, SEEK_END);
        if (fsize > 0)
        {
            mi->moov_ok = mp4_parse_video(f, buf, (uint64_t)fsize, mi);
            uint32_t head = fsize < (int64_t)GP_MP4_BUF_SIZE ? (uint32_t)fsize : GP_MP4_BUF_SIZE;
            if (mp4_read(f, buf, 0, head))
                mi->exif_exposure_us = mp4_exif_exposure_us(buf, head);
        }
        FIO_CloseFile(f);
    }
    free(buf);
}
