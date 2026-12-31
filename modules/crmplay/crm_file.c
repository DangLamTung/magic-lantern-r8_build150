/* Finds the frames in a CRM file (MP4 boxes, video track first) or in an MLV file with CRX frames */

#include <dryos.h>
#include <string.h>
#include <mem.h>
#include <fio-ml.h>
#include "crmplay.h"

#define MAX_MOOV_BYTES   (8 * 1024 * 1024)
#define MAX_FRAME_BYTES  (24 * 1024 * 1024)
#define MAX_BLOCKS       20000
#define MAX_METADATA_BYTES 0x40000

/* VIDF payload of a CRX frame, from mlv_lite: 192 bytes "CRXV", version, pieces, CMP1 size, .., piece sizes from 32; then CMP1 and
 * the pieces, each filled up to 64 bytes. Piece 0 is the frame header. */
#define VIDF_HEADER      64
#define CRXV_BYTES       192
#define CRXV_SIZES       32
#define FILL(size)       (((size) + 63) & ~63)
#define VIDEO_CLASS_CRX  0x1000

struct box { const uint8_t *data; uint32_t size; };

static struct box child(struct box parent, const char *type)
{
    struct box none = { 0, 0 };
    uint32_t at = 0;
    while (parent.data && parent.size - at >= 8)
    {
        uint32_t size = be32(parent.data + at);
        if (size < 8 || size > parent.size - at) break;
        if (memcmp(parent.data + at + 4, type, 4) == 0)
        {
            struct box found = { parent.data + at + 8, size - 8 };
            return found;
        }
        at += size;
    }
    return none;
}

static int read_at(FILE *file, uint64_t offset, void *buffer, uint32_t size)
{
    return FIO_SeekSkipFile(file, offset, SEEK_SET) == (int64_t) offset && FIO_ReadFile(file, buffer, size) == (int) size;
}

static void put_be32(uint8_t *p, uint32_t value)
{
    p[0] = value >> 24;
    p[1] = value >> 16;
    p[2] = value >> 8;
    p[3] = value;
}

/* Walks along the blocks of an MLV until the wanted frame is known. mlv_lite writes no index. */
static int find_block(struct crm_clip *clip, uint32_t frame, uint8_t *head)
{
    while (clip->blocks_found <= frame)
    {
        if (clip->blocks_found >= MAX_BLOCKS || !read_at(clip->file, clip->next_block, head, 64)) return 0;
        uint32_t size = le32(head + 4);
        if (size < 16) return 0;
        if (memcmp(head, "VIDF", 4) == 0) clip->blocks[clip->blocks_found++] = clip->next_block;
        clip->next_block += size;
    }
    return 1;
}

static const char *open_mlv(struct crm_clip *clip, uint8_t *head)
{
    if (!(le32(head + 32) & VIDEO_CLASS_CRX)) return "only CRX MLV";
    clip->is_mlv = 1;
    clip->frames = le32(head + 36);
    clip->timescale = le32(head + 44);
    clip->ticks_per_frame = le32(head + 48);
    clip->next_block = le32(head + 4);
    if (!clip->timescale || !clip->ticks_per_frame) return "no frame rate";
    clip->blocks = malloc(MAX_BLOCKS * sizeof(clip->blocks[0]));
    if (!clip->blocks) return "no memory";
    if (!find_block(clip, 0, head)) return "no frames";
    if (!clip->frames || clip->frames > MAX_BLOCKS) clip->frames = MAX_BLOCKS;

    if (!read_at(clip->file, clip->blocks[0] + VIDF_HEADER, head, CRXV_BYTES + CMP1_BYTES)) return "read error";
    uint32_t cmp1_bytes = le32(head + 12);
    if (memcmp(head, "CRXV", 4) || cmp1_bytes < 28 || cmp1_bytes > CMP1_BYTES) return "no video";
    memcpy(clip->cmp1, head + CRXV_BYTES, cmp1_bytes);
    clip->width = be32(clip->cmp1 + 8);
    clip->height = be32(clip->cmp1 + 12);
    clip->bits = clip->cmp1[24];
    if (clip->width > 8192 || clip->height > 8192 || clip->bits > 14) return "format not supported";
    /* Lossless frames are about half the size of the packed picture */
    clip->max_frame_bytes = MIN(clip->width * clip->height / 8 * clip->bits / 8 * 5 + 0x10000, MAX_FRAME_BYTES);
    return 0;
}

/* The decoder wants the pieces without gaps. Moving them is slow in uncached memory, so the gaps become part of the pieces: the
 * decoder stops at the last pixel of a plane and jumps to the next one by the size in the header. */
static const char *read_mlv_frame(struct crm_clip *clip, uint32_t frame, uint8_t *buffer, struct crm_frame *result)
{
    if (!find_block(clip, frame, buffer)) return "end";
    if (!read_at(clip->file, clip->blocks[frame], buffer, VIDF_HEADER)) return "read error";
    uint32_t block = le32(buffer + 4);
    if (block < VIDF_HEADER + CRXV_BYTES + 256 || block > clip->max_frame_bytes) return "frame too big";
    if (FIO_ReadFile(clip->file, buffer, block - VIDF_HEADER) != (int)(block - VIDF_HEADER)) return "read error";

    uint32_t pieces = le32(buffer + 8), cmp1_bytes = le32(buffer + 12);
    if (memcmp(buffer, "CRXV", 4) || pieces != 5 || cmp1_bytes < 28 || cmp1_bytes > CMP1_BYTES
        || memcmp(buffer + CRXV_BYTES, clip->cmp1, cmp1_bytes)) return "damaged frame";
    uint32_t header_bytes = le32(buffer + CRXV_SIZES);
    if (header_bytes != 112 || be32(clip->cmp1 + 28) != header_bytes) return "damaged frame";
    uint8_t *header = buffer + CRXV_BYTES + FILL(cmp1_bytes), *data = header + FILL(header_bytes), *sample = data - header_bytes;
    uint8_t copy[112];
    memcpy(copy, header, header_bytes);
    uint32_t total = 0;
    for (int i = 0; i < 4; i++)
    {
        uint8_t *plane = copy + 12 + i * 24, *band = plane + 12;
        uint32_t size = le32(buffer + CRXV_SIZES + 4 + 4 * i);
        if (size > block || be32(plane) != 0xFF020008 || be32(band) != 0xFF030008 || be32(plane + 4) != size || be32(band + 4) != size)
            return "damaged frame";
        put_be32(plane + 4, FILL(size));
        put_be32(band + 4, FILL(size));
        total += FILL(size);
    }
    if (data + total > buffer + block - VIDF_HEADER) return "damaged frame";
    put_be32(copy + 4, total);
    memcpy(sample, copy, header_bytes);
    result->sample = sample;
    result->bytes = header_bytes + total;
    return 0;
}

static const char *read_moov(struct crm_clip *clip, struct box *moov)
{
    uint8_t *head = fio_malloc(512);
    if (!head) return "no memory";
    const char *error = "no CRM file";
    uint32_t at = 0, size = 0;
    if (read_at(clip->file, 0, head, 512) && memcmp(head + 4, "ftypcrx ", 8) == 0)
    {
        at = be32(head);
        if (at <= 256 && memcmp(head + at + 4, "moov", 4) == 0) size = be32(head + at);
    }
    fio_free(head);
    if (size < 1024 || size > MAX_MOOV_BYTES) return error;

    clip->moov = fio_malloc(size);
    if (!clip->moov) return "no memory";
    if (!read_at(clip->file, at, clip->moov, size)) return "read error";
    moov->data = clip->moov + 8;
    moov->size = size - 8;
    return 0;
}

static const char *read_tables(struct crm_clip *clip, struct box moov)
{
    struct box mdia = child(child(moov, "trak"), "mdia");
    struct box mdhd = child(mdia, "mdhd");
    struct box stbl = child(child(mdia, "minf"), "stbl");
    struct box stsd = child(stbl, "stsd"), stts = child(stbl, "stts"), stsz = child(stbl, "stsz"), co64 = child(stbl, "co64");
    if (mdhd.size < 24 || stts.size < 16 || stsz.size < 16 || co64.size < 16) return "no video";

    const uint8_t *cmp1 = 0;
    for (uint32_t i = 0; i + 4 + CMP1_BYTES <= stsd.size && !cmp1; i++)
        if (memcmp(stsd.data + i, "CMP1", 4) == 0) cmp1 = stsd.data + i + 4;
    if (!cmp1) return "no video";
    memcpy(clip->cmp1, cmp1, CMP1_BYTES);
    clip->width = be32(cmp1 + 8);
    clip->height = be32(cmp1 + 12);
    clip->bits = cmp1[24];
    clip->timescale = be32(mdhd.data + 12);
    clip->ticks_per_frame = be32(stts.data + 12);

    clip->frames = be32(stsz.data + 8);
    clip->sizes = stsz.data + 12;
    clip->offsets = co64.data + 8;
    if (!clip->frames || be32(stsz.data + 4) || clip->frames > (stsz.size - 12) / 4 || clip->frames > (co64.size - 8) / 8) return "no frames";
    if (!clip->timescale || !clip->ticks_per_frame) return "no frame rate";
    for (uint32_t i = 0; i < clip->frames; i++) clip->max_frame_bytes = MAX(clip->max_frame_bytes, be32(clip->sizes + 4 * i));
    return clip->max_frame_bytes > MAX_FRAME_BYTES ? "frame too big" : 0;
}

/* White balance in a Canon maker note: ColorData version 33 has the gains R, G, G, B and the temperature from index 0x55 */
static void read_maker_note(struct crm_clip *clip, const uint8_t *tiff, uint32_t size)
{
    if (size < 16 || memcmp(tiff, "II*\0", 4)) return;
    uint32_t ifd = le32(tiff + 4);
    if (ifd > size - 2) return;
    uint32_t entries = le16(tiff + ifd);
    if (entries > (size - ifd - 2) / 12) return;
    for (const uint8_t *entry = tiff + ifd + 2; entries--; entry += 12)
    {
        if (le16(entry) != 0x4001 || le16(entry + 2) != 3 || le32(entry + 4) < 0x5A) continue;
        uint32_t at = le32(entry + 8);
        if (at > size || size - at < 2 * 0x5A || le16(tiff + at) != 33) return;
        const uint8_t *gains = tiff + at + 2 * 0x55;
        uint32_t red = le16(gains), green = le16(gains + 2), blue = le16(gains + 6);
        if (red == 1664 && blue == 1945) return;    /* fixed values in clips from before Magic Lantern stored the real ones */
        if (green != 1024 || red < 256 || red > 8192 || blue < 256 || blue > 8192) return;
        clip->wb_red = red;
        clip->wb_blue = blue;
        return;
    }
}

/* Metadata track: records of u32 size, u16 type, 6 bytes. Type 7 to 9 hold blocks of u32 size, u32 tag, TIFF. */
static void read_white_balance(struct crm_clip *clip, struct box moov)
{
    struct box stbl = { 0, 0 };
    for (;;)
    {
        struct box trak = child(moov, "trak");
        if (!trak.data) return;
        stbl = child(child(child(trak, "mdia"), "minf"), "stbl");
        struct box stsd = child(stbl, "stsd");
        if (stsd.size >= 16 && memcmp(stsd.data + 12, "CTMD", 4) == 0) break;
        moov.size -= trak.data + trak.size - moov.data;
        moov.data = trak.data + trak.size;
    }
    struct box stsz = child(stbl, "stsz"), co64 = child(stbl, "co64");
    if (stsz.size < 12 || co64.size < 16) return;
    uint32_t size = be32(stsz.data + 4) ? be32(stsz.data + 4) : stsz.size < 16 ? 0 : be32(stsz.data + 12);
    if (size < 12 || size > MAX_METADATA_BYTES) return;
    uint8_t *data = fio_malloc(size);
    if (!data) return;
    if (read_at(clip->file, (uint64_t) be32(co64.data + 8) << 32 | be32(co64.data + 12), data, size))
    {
        for (uint32_t at = 0, bytes; size - at >= 12; at += bytes)
        {
            bytes = le32(data + at);
            if (bytes < 12 || bytes > size - at) break;
            uint32_t type = le16(data + at + 4);
            if (type < 7 || type > 9) continue;
            for (uint32_t block = 12, length; bytes - block >= 8; block += length)
            {
                length = le32(data + at + block);
                if (length < 8 || length > bytes - block) break;
                if (le32(data + at + block + 4) == 0x927C) read_maker_note(clip, data + at + block + 8, length - 8);
            }
        }
    }
    fio_free(data);
}

const char *clip_open(struct crm_clip *clip, const char *path)
{
    struct box moov = { 0, 0 };
    memset(clip, 0, sizeof(*clip));
    clip->file = FIO_OpenFile(path, O_RDONLY | O_SYNC);
    uint8_t *head = fio_malloc(512);
    const char *error = !clip->file ? "no file" : !head ? "no memory" : 0;
    if (!error && read_at(clip->file, 0, head, 64) && memcmp(head, "MLVI", 4) == 0) error = open_mlv(clip, head);
    else if (!error)
    {
        error = read_moov(clip, &moov);
        if (!error) error = read_tables(clip, moov);
        if (!error) read_white_balance(clip, moov);
    }
    if (head) fio_free(head);
    if (error) clip_close(clip);
    return error;
}

const char *clip_read(struct crm_clip *clip, uint32_t frame, uint8_t *buffer, struct crm_frame *result)
{
    if (clip->is_mlv) return read_mlv_frame(clip, frame, buffer, result);
    const uint8_t *offset = clip->offsets + 8 * frame;
    uint64_t at = (uint64_t) be32(offset) << 32 | be32(offset + 4);
    result->sample = buffer;
    result->bytes = be32(clip->sizes + 4 * frame);
    return read_at(clip->file, at, buffer, result->bytes) ? 0 : "read error";
}

void clip_close(struct crm_clip *clip)
{
    if (clip->file) FIO_CloseFile(clip->file);
    if (clip->moov) fio_free(clip->moov);
    if (clip->blocks) free(clip->blocks);
    clip->file = 0;
    clip->blocks = 0;
    clip->moov = 0;
}
