/* Header region of a .CRM take, built from the template in crm_template.h.
 *
 * File layout: the header region (CRM_REGION bytes: ftyp, moov, free, then the mdat box header
 * in its last 16 bytes), then frames and sound, each starting on a 512-byte sector. A frame is
 * its timecode sample at +0, CTMD at +8 and the CRX sample at +CRM_CRX_AT. Sound is 16-bit
 * stereo, big-endian as Canon's 'twos'. A take without sound has no sound track.
 *
 * From modules/crmraw of simoneluconi/magiclantern-eosr (EOS R6), itself a port of Lucian
 * Paraian's r6_crm_writer.h (GPL). Changed here: frames and sound can be anywhere in the file
 * (struct crm_tables), only the used part of the header region is built, 24.000p and 29.97p.
 * crm_util.h, crm_template.h and crm_preview.h are unchanged. Pure C, no camera calls:
 * tools/host_tests/test_crm.c compares it with the original. */
#ifndef CRM_WRITER_H
#define CRM_WRITER_H

#include <stdint.h>
#include <string.h>
#include "crm_util.h"
#include "crm_template.h"

/* Camera model ids in the template's Canon makernotes: CMT2 carries the R6's, CMT3 the R5's.
 * DaVinci Resolve needs the R5 id in CMT3 to decode the file (original recorder's finding),
 * so it is kept. It is written here, in one place, so a playback test on the camera can
 * switch it (CRM_CMT3_MODEL_ID = CRM_MODEL_R6) without touching the template. */
#define CRM_MODEL_R5            0x80000421u
#define CRM_MODEL_R6            0x80000453u
#define CRM_CMT2_MODEL_AT       2019u       /* template offset, little-endian u32 */
#define CRM_CMT3_MODEL_AT       2438u
#ifndef CRM_CMT3_MODEL_ID
#define CRM_CMT3_MODEL_ID       CRM_MODEL_R5
#endif

#define CRM_CFG_BYTES           64u         /* CRX configuration (codec 13 main header) */
#define CRM_SND_MAX_PER_FRAME   1048576u    /* sanity limit on one frame's sound samples */


/* Where the samples are. sector: file offset / 512. */
struct crm_frame { uint32_t bytes, sector; };       /* CRX bytes; start of the frame (timecode) */
struct crm_sound { uint32_t samples, sector; };     /* one chunk */
struct crm_tables
{
    const struct crm_frame *frame;
    const struct crm_sound *sound;
    uint32_t frames, sounds;
};

/* Canon makernote ShotInfo BaseISO code: 32 * log2(iso * 32 / 100), rounded (exiftool Canon.pm),
 * in integers: x = iso * 32 / 100 with 31 fraction bits; k whole stops, then the fraction of a
 * stop is the number of 2^(k + (j + 0.5) / 32) steps x passes. ISO 100 gives 160, ISO 400 224. */
static int crm_base_iso(uint32_t iso)
{
    static const uint32_t half[32] = {
        2170868212u, 2218404036u, 2266980759u, 2316621173u, 2367348571u, 2419186755u,
        2472160047u, 2526293303u, 2581611923u, 2638141863u, 2695909648u, 2754942382u,
        2815267765u, 2876914102u, 2939910317u, 3004285971u, 3070071267u, 3137297074u,
        3205994934u, 3276197082u, 3347936457u, 3421246719u, 3496162267u, 3572718252u,
        3650950594u, 3730896002u, 3812591987u, 3896076880u, 3981389855u, 4068570940u,
        4157661043u, 4248701965u
    };
    const uint64_t one = 1ull << 31;
    if (!iso || iso > 409600u) return 0;
    const uint64_t x = crm_udiv64((uint64_t)iso * (32ull << 31), 100u);
    int k = 0, f = 0;
    if (x >= one)
    {
        while (x >= one << (k + 1)) k++;
        while (f < 32 && x >= (uint64_t)half[f] << k) f++;
    }
    else
    {
        while (x << -k < one) k--;
        while (f < 32 && x << -k >= half[f]) f++;
    }
    return 32 * k + f;
}

/* Movie time base for a frame period: 0 if the period is not one the recorder knows. */
struct crm_rate { uint32_t scale, delta, fps; };
static int crm_rate_for_period(uint32_t period_us, struct crm_rate *r)
{
    static const struct { uint32_t period_us; struct crm_rate rate; } rates[] = {
        { 41708u, { 24000u, 1001u, 24u } },     /* 23.976p */
        { 41667u, { 24000u, 1000u, 24u } },
        { 40000u, { 25000u, 1000u, 25u } },
        { 33367u, { 30000u, 1001u, 30u } },     /* 29.97p */
        { 20000u, { 50000u, 1000u, 50u } },
        { 16683u, { 60000u, 1001u, 60u } },     /* 59.94p */
    };
    for (uint32_t i = 0; i < sizeof(rates) / sizeof(rates[0]); i++)
        if (rates[i].period_us == period_us) { *r = rates[i].rate; return 1; }
    return 0;
}

/* Exposure and lens of the take, for the Exif (CMT2) and makernote (CMT3) tags the template
 * already has; a field at 0 leaves the template's value. */
struct crm_shot
{
    uint32_t exp_num, exp_den;      /* exposure time in seconds, as Canon shows it (1/60) */
    int32_t tv8, av8;               /* APEX Tv and Av in 1/8 EV (ML's raw - 56, raw - 8); av8 0 = unknown */
    uint32_t fnumber10;             /* f-number x 10 */
    uint32_t av_open8, av_close8;   /* the lens's widest and closest Av in 1/8 EV; 0 = unknown */
    uint32_t fopen10;               /* the widest f-number x 10 */
    uint32_t focal, focal_min, focal_max;   /* mm */
    uint32_t lens_type;             /* Canon's lens id (makernote LensType) */
    const char *lens;               /* lens name */
    int tz_known;                   /* Canon's time zone setting read: the three below */
    int tz_offset;                  /* the zone's offset from UTC in minutes, without daylight saving */
    int tz_dst;                     /* daylight saving on (+60 minutes) */
    int tz_zone;                    /* Canon's zone index (makernote TimeZoneCity) */
};

/* What the header describes besides the frame tables. */
struct crm_movie
{
    uint32_t width, height;
    const uint8_t *cfg;             /* CRM_CFG_BYTES */
    struct crm_rate rate;
    uint32_t qt_time;               /* seconds since 1904-01-01, 0 = unknown */
    uint32_t iso;                   /* 0 = unknown: the template's value stays */
    const char *date19;             /* "YYYY:MM:DD HH:MM:SS" or NULL */
    uint32_t cluster_bytes;         /* the card's cluster size, 0 = unknown */
    const struct crm_shot *shot;    /* NULL: the template's exposure and lens stay */
};

/* bytes of one value of a TIFF type (0: unknown type) */
static uint32_t crm_tiff_size(uint32_t type)
{
    static const uint8_t s[14] = { 0, 1, 1, 2, 4, 8, 1, 1, 2, 4, 8, 4, 8, 4 };
    return type < 14u ? s[type] : 0u;
}

/* The value of a tag of the first IFD of a little-endian TIFF at t (len bytes), when it has the
 * type and at least count values, all inside the TIFF; else NULL. */
static uint8_t *crm_tiff_tag(uint8_t *t, uint32_t len, uint32_t tag, uint32_t type, uint32_t count)
{
    if (len < 8u || memcmp(t, "II*\0", 4)) return 0;
    const uint32_t ifd = crm_rd_le32(t + 4);
    if (ifd > len - 2u) return 0;
    const uint32_t n = t[ifd] | (uint32_t)t[ifd + 1] << 8;
    if (n > (len - ifd - 2u) / 12u) return 0;
    for (uint32_t i = 0; i < n; i++)
    {
        uint8_t *e = t + ifd + 2u + 12u * i;
        if ((e[0] | (uint32_t)e[1] << 8) != tag) continue;
        const uint32_t ty = e[2] | (uint32_t)e[3] << 8, cnt = crm_rd_le32(e + 4), bytes = crm_tiff_size(ty) * cnt;
        if (ty != type || cnt < count || !crm_tiff_size(ty) || cnt > 0x100000u) return 0;
        if (bytes <= 4u) return e + 8;
        const uint32_t at = crm_rd_le32(e + 8);
        return at <= len && bytes <= len - at ? t + at : 0;
    }
    return 0;
}

/* the TIFF in the box named type (CMT2, CMT3) inside the moov's first uuid; NULL if none */
static uint8_t *crm_cmt_tiff(uint8_t *out, uint32_t o, const char *type, uint32_t *len)
{
    const uint32_t u = CRM_MOOV_AT + 8u;
    if (u + 24u > o || memcmp(out + u + 4, "uuid", 4)) return 0;
    const uint32_t end = u + crm_rd_be32(out + u);
    if (end > o) return 0;
    for (uint32_t c = u + 24u; c + 8u <= end && crm_rd_be32(out + c) >= 8u; c += crm_rd_be32(out + c))
        if (!memcmp(out + c + 4, type, 4) && c + crm_rd_be32(out + c) <= end) { *len = crm_rd_be32(out + c) - 8u; return out + c + 8; }
    return 0;
}

static void crm_le_rat(uint8_t *p, uint32_t num, uint32_t den) { crm_le32(p, num); crm_le32(p + 4, den); }

/* an ASCII value: the text, cut to fit, then NULs */
static void crm_tiff_text(uint8_t *p, uint32_t count, const char *s)
{
    uint32_t i = 0;
    for (; s && s[i] && i + 1u < count; i++) p[i] = (uint8_t)s[i];
    for (; i < count; i++) p[i] = 0;
}

/* the count of an ASCII tag (its value was found by crm_tiff_tag) */
static uint32_t crm_tiff_count(uint8_t *t, uint32_t tag)
{
    const uint32_t ifd = crm_rd_le32(t + 4), n = t[ifd] | (uint32_t)t[ifd + 1] << 8;
    for (uint32_t i = 0; i < n; i++)
    {
        const uint8_t *e = t + ifd + 2u + 12u * i;
        if ((e[0] | (uint32_t)e[1] << 8) == tag) return crm_rd_le32(e + 4);
    }
    return 0;
}

/* An ASCII tag of the TIFF in the box named type (CMT2, CMT3) of the moov's first uuid set to
 * s. In place when it fits on a word boundary; else (longer, or the template's value at an odd
 * offset) the text goes to the end of the TIFF (the box, the uuid and the moov grow, the header
 * after them moves on: nothing in the header points into it). Returns the bytes the header grew
 * by; o is the header's end. */
static uint32_t crm_set_text(uint8_t *out, uint32_t o, const char *type, uint32_t tag, const char *s)
{
    const uint32_t u = CRM_MOOV_AT + 8u;
    uint32_t len;
    uint8_t *t = crm_cmt_tiff(out, o, type, &len), *p;
    if (!t || !s || !(p = crm_tiff_tag(t, len, tag, 2, 1))) return 0;
    const uint32_t count = crm_tiff_count(t, tag), need = (uint32_t)strlen(s) + 1u;
    const int odd = count > 4u && ((p - t) & 1);
    if ((need <= count && !odd) || need > 255u) { crm_tiff_text(p, count, s); return 0; }
    /* TIFF values start on a word boundary */
    const uint32_t pad = len & 1u, add = pad + ((need + 1u) & ~1u), c = (uint32_t)(t - out) - 8u, end = c + 8u + len;
    if (CRM_REGION - 16u - o < add + 1024u) { crm_tiff_text(p, count, s); return 0; }
    memset(p, 0, count > 4u ? count : 0u);      /* the old text: unused */
    const uint32_t ifd = crm_rd_le32(t + 4), n = t[ifd] | (uint32_t)t[ifd + 1] << 8;
    for (uint32_t i = 0; i < n; i++)
    {
        uint8_t *e = t + ifd + 2u + 12u * i;
        if ((e[0] | (uint32_t)e[1] << 8) != tag) continue;
        crm_le32(e + 4, need);
        crm_le32(e + 8, len + pad);
        break;
    }
    memmove(out + end + add, out + end, o - end);
    memset(out + end, 0, add);
    memcpy(out + end + pad, s, need);
    crm_be32(out + c, crm_rd_be32(out + c) + add);
    crm_be32(out + u, crm_rd_be32(out + u) + add);
    crm_be32(out + CRM_MOOV_AT, crm_rd_be32(out + CRM_MOOV_AT) + add);
    return add;
}

/* Exposure and lens into a Canon makernote TIFF (t, len bytes), in place; a lens name longer
 * than the field is cut. Canon codes exposure in 1/32 EV (ShotInfo), ML in 1/8 EV: x 4. */
static void crm_shot_makernote(uint8_t *t, uint32_t len, const struct crm_shot *s)
{
    uint8_t *p;
    if (s->lens && (p = crm_tiff_tag(t, len, 0x0095, 2, 1))) crm_tiff_text(p, crm_tiff_count(t, 0x0095), s->lens);
    if ((p = crm_tiff_tag(t, len, 0x0001, 3, 28)))      /* CameraSettings */
    {
        if (s->lens_type) crm_le16(p + 2 * 22, s->lens_type);
        if (s->focal_min && s->focal_max) { crm_le16(p + 2 * 23, s->focal_max); crm_le16(p + 2 * 24, s->focal_min); crm_le16(p + 2 * 25, 1); }
        if (s->av_open8 && s->av_close8) { crm_le16(p + 2 * 26, s->av_open8 * 4); crm_le16(p + 2 * 27, s->av_close8 * 4); }
    }
    if (s->focal && (p = crm_tiff_tag(t, len, 0x0002, 3, 2))) crm_le16(p + 2, s->focal);   /* FocalLength */
    if ((p = crm_tiff_tag(t, len, 0x0004, 3, 23)))      /* ShotInfo */
    {
        if (s->av8) { crm_le16(p + 2 * 4, (uint32_t)(s->av8 * 4)); crm_le16(p + 2 * 21, (uint32_t)(s->av8 * 4)); }
        if (s->exp_den) { crm_le16(p + 2 * 5, (uint32_t)(s->tv8 * 4)); crm_le16(p + 2 * 22, (uint32_t)(s->tv8 * 4)); }
    }
    if ((p = crm_tiff_tag(t, len, 0x0093, 3, 62))) crm_le16(p + 2 * 61, 0);   /* FileInfo RFLensType: not the template's RF lens */
    /* TimeInfo: {size, TimeZone (minutes), TimeZoneCity, DaylightSavings (0 / 60)} */
    if (s->tz_known && (p = crm_tiff_tag(t, len, 0x0035, 4, 4)))     /* LONG, the offset two's complement */
    {
        crm_le32(p + 4, (uint32_t)s->tz_offset);
        crm_le32(p + 8, (uint32_t)s->tz_zone);
        crm_le32(p + 12, s->tz_dst ? 60u : 0u);
    }
}

/* Exif's "+HH:MM" of the local time: the zone and daylight saving */
static void crm_offset_text(char out[7], int minutes)
{
    const int a = minutes < 0 ? -minutes : minutes;
    out[0] = minutes < 0 ? '-' : '+';
    out[1] = (char)('0' + a / 600); out[2] = (char)('0' + a / 60 % 10); out[3] = ':';
    out[4] = (char)('0' + a % 60 / 10); out[5] = (char)('0' + a % 10); out[6] = 0;
}

/* Exposure and lens into the template's Exif (CMT2) and Canon makernote (CMT3) tags. Canon's
 * makernote codes exposure in 1/32 EV (ShotInfo), ML in 1/8 EV: x 4. Returns the bytes the
 * header grew by (a lens name longer than the template's field). */
static uint32_t crm_set_shot(uint8_t *out, uint32_t o, const struct crm_shot *s)
{
    uint32_t len, grew = 0;
    uint8_t *t, *p;
    if (s->lens)
    {
        grew += crm_set_text(out, o + grew, "CMT2", 0xA434, s->lens);
        grew += crm_set_text(out, o + grew, "CMT3", 0x0095, s->lens);
    }
    /* OffsetTime, OffsetTimeOriginal, OffsetTimeDigitized: Canon's zone and daylight saving, or
     * blank (Exif's "unknown") when the setting could not be read (not the template's London) */
    char off[7] = "   :  ";
    if (s->tz_known) crm_offset_text(off, s->tz_offset + (s->tz_dst ? 60 : 0));
    for (uint32_t tag = 0x9010; tag <= 0x9012; tag++) grew += crm_set_text(out, o + grew, "CMT2", tag, off);
    o += grew;
    if ((t = crm_cmt_tiff(out, o, "CMT2", &len)))
    {
        if (s->exp_num && s->exp_den && (p = crm_tiff_tag(t, len, 0x829A, 5, 1))) crm_le_rat(p, s->exp_num, s->exp_den);
        if (s->fnumber10 && (p = crm_tiff_tag(t, len, 0x829D, 5, 1))) crm_le_rat(p, s->fnumber10, 10);
        if (s->exp_den && (p = crm_tiff_tag(t, len, 0x9201, 10, 1))) crm_le_rat(p, (uint32_t)s->tv8, 8);
        if (s->av8 && (p = crm_tiff_tag(t, len, 0x9202, 5, 1))) crm_le_rat(p, (uint32_t)s->av8, 8);
        if (s->focal && (p = crm_tiff_tag(t, len, 0x920A, 5, 1))) crm_le_rat(p, s->focal, 1);
        if (s->focal_min && s->focal_max && (p = crm_tiff_tag(t, len, 0xA432, 5, 4)))
        {
            crm_le_rat(p, s->focal_min, 1); crm_le_rat(p + 8, s->focal_max, 1);
            /* the widest f-number at both ends (ML knows one, at the zoom of the take); 0/0 unknown */
            crm_le_rat(p + 16, s->fopen10, s->fopen10 ? 10u : 0u); crm_le_rat(p + 24, s->fopen10, s->fopen10 ? 10u : 0u);
        }
        /* SubSecTime*: the RTC has whole seconds */
        for (uint32_t tag = 0x9290; tag <= 0x9292; tag++)
            if ((p = crm_tiff_tag(t, len, tag, 2, 3))) crm_tiff_text(p, crm_tiff_count(t, tag), "00");
    }
    if ((t = crm_cmt_tiff(out, o, "CMT3", &len))) crm_shot_makernote(t, len, s);
    return grew;
}

/* The take's exposure and lens into the per-frame CTMD record (bytes long, the template's
 * layout): records of {u32 size, u16 type, 6 bytes, data}; type 4 the focal length (u16 / u16),
 * type 5 FNumber and ExposureTime (u16 / u16 each, then the ISO), types 7 to 9 blocks of
 * {u32 size, u32 tag, TIFF}, the 0x927C ones Canon makernotes (exiftool's Canon CTMD). */
static void crm_ctmd_shot(uint8_t *c, uint32_t bytes, const struct crm_shot *s)
{
    for (uint32_t o = 0; o + 12u <= bytes; )
    {
        const uint32_t sz = crm_rd_le32(c + o), type = c[o + 4] | (uint32_t)c[o + 5] << 8;
        if (sz < 12u || sz > bytes - o) return;
        uint8_t *d = c + o + 12u;
        if (type == 4u && sz >= 16u && s->focal) { crm_le16(d, s->focal); crm_le16(d + 2, 1); }
        if (type == 5u && sz >= 20u)
        {
            if (s->fnumber10) { crm_le16(d, s->fnumber10); crm_le16(d + 2, 10); }
            if (s->exp_num && s->exp_den && s->exp_num < 0x10000u && s->exp_den < 0x10000u) { crm_le16(d + 4, s->exp_num); crm_le16(d + 6, s->exp_den); }
        }
        if (type >= 7u && type <= 9u)
            for (uint32_t b = 0; b + 16u <= sz - 12u; )
            {
                const uint32_t bs = crm_rd_le32(d + b);
                if (bs < 8u || bs > sz - 12u - b) break;
                if (crm_rd_le32(d + b + 4) == 0x927Cu) crm_shot_makernote(d + b + 8, bs - 8u, s);
                b += bs;
            }
        o += sz;
    }
}

#ifndef CRM_NO_PLAYBACK_BOXES
#include "crm_preview.h"
/* The XMP and preview boxes of Canon's own CR3/CRM files, after the moov: Canon's CRM reader
 * (CrmPrvw E0440C2E, CrmBody E0440DE8 on the R6 1.9.0) finds them through CTBO entries 1 and
 * 2 and refuses the file without them (seen on the camera: "CrmBody: Unknown Version Error",
 * the prolog size taken as entry 1 minus the moov offset). PRVW as CrmBody reads it: 0x38
 * bytes, +0x18 and +0x28 zero, +0x34 the JPEG size (big-endian), then the JPEG. */
static const uint8_t crm_uuid_xmp[16] =  { 0xbe, 0x7a, 0xcf, 0xcb, 0x97, 0xa9, 0x42, 0xe8, 0x9c, 0x71, 0x99, 0x94, 0x91, 0xe3, 0xaf, 0xac };
static const uint8_t crm_uuid_prvw[16] = { 0xea, 0xf4, 0x2b, 0x5e, 0x1c, 0x98, 0x4b, 0x88, 0xb9, 0xfb, 0xb7, 0xdc, 0x40, 0x6e, 0x4d, 0x16 };
#define CRM_XMP_BOX     (24u + (uint32_t)sizeof(crm_xmp))
#define CRM_PRVW_BOX    (0x38u + (uint32_t)sizeof(crm_preview_jpeg))

/* Canon makernote tag 0x0034 (MovieDescEx), LONG x 47, as the R6's own movies carry it. Canon's
 * playback compares the file size in it (+0x70, or the u64 at +0xA0 when that is 0) with the
 * real size (fmGetThumbnailInfo E032B140) and marks the file broken ("Cannot play back movie")
 * without it. Layout from an R6 MP4 and the readers E030E7D8 / E03E31CA. */
#define CRM_MDE_TAG     0x0034u
#define CRM_MDE_BYTES   188u
static void crm_movie_desc(uint8_t d[CRM_MDE_BYTES], const struct crm_movie *mv, uint32_t n, int sound, uint64_t file_bytes)
{
    static const uint32_t slots[6] = { 0x01000000u, 0x09000020u, 0x0A000000u, 0x03000000u, 0x04000000u, 0x05000000u };
    const uint32_t scale = mv->rate.scale, delta = mv->rate.delta;
    const uint64_t ms = scale ? crm_udiv64((uint64_t)n * delta * 1000u, scale) : 0u;
    memset(d, 0, CRM_MDE_BYTES);
    crm_le32(d + 0x00, CRM_MDE_BYTES);
    crm_le32(d + 0x04, 6);
    for (uint32_t i = 0; i < 6; i++) crm_le32(d + 0x08 + 4 * i, slots[i]);
    crm_le32(d + 0x44, scale); crm_le32(d + 0x48, delta);      /* rate class (meta catalogue) */
    crm_le32(d + 0x4C, scale); crm_le32(d + 0x50, delta);      /* fps */
    crm_le32(d + 0x54, 500);
    crm_le32(d + 0x64, mv->qt_time > 2082844800u ? mv->qt_time - 2082844800u : 0u);   /* first frame, seconds since 1970 */
    crm_le32(d + 0x70, file_bytes < 0x100000000ull ? (uint32_t)file_bytes : 0u);       /* compared with the file */
    crm_le32(d + 0x74, 12); crm_le32(d + 0x78, 12); crm_le32(d + 0x7C, 1);
    crm_le32(d + 0x80, ms < 0xFFFFFFFFull ? (uint32_t)ms : 0xFFFFFFFFu);               /* duration, ms */
    if (sound)
    {
        crm_le32(d + 0x84, CRM_SND_RATE * 32u);                 /* 16-bit stereo, bits per second */
        crm_le32(d + 0x88, CRM_SND_RATE); crm_le32(d + 0x8C, 2); crm_le32(d + 0x90, 1);
    }
    crm_le32(d + 0x94, 0x43524157u);                            /* 'CRAW' */
    crm_le32(d + 0x98, ms ? (uint32_t)crm_udiv64(file_bytes * 8u * 1000u, (uint32_t)(ms < 0xFFFFFFFFull ? ms : 0xFFFFFFFFu)) : 0u);
    crm_le32(d + 0x9C, 0xFFFFFFFFu);
    if (file_bytes >= 0x100000000ull) { crm_le32(d + 0xA0, (uint32_t)file_bytes); crm_le32(d + 0xA4, (uint32_t)(file_bytes >> 32)); }
    crm_le32(d + 0xB8, mv->cluster_bytes);
}

/* inserts tag 0x0034 into the CMT3 makernote box at c (header of 8 bytes, then a little-endian
 * TIFF with one IFD); out has o bytes of boxes. Returns the bytes added (0: left as it was). */
static uint32_t crm_cmt3_add_mde(uint8_t *out, uint32_t c, uint32_t o, const uint8_t d[CRM_MDE_BYTES])
{
    uint8_t *t = out + c + 8;
    const uint32_t box = crm_rd_be32(out + c), tiff = box - 8u, add = 12u + CRM_MDE_BYTES;
    if (box < 16u || c + box > o || memcmp(t, "II*\0", 4) || ((tiff + 12u) & 1u)) return 0;
    const uint32_t ifd = crm_rd_le32(t + 4);
    if (ifd + 2u > tiff) return 0;
    const uint32_t n = t[ifd] | (uint32_t)t[ifd + 1] << 8, entries = ifd + 2u, after = entries + 12u * n;
    if (after + 4u > tiff) return 0;
    uint32_t at = n;
    for (uint32_t i = 0; i < n; i++)
    {
        uint32_t tag = t[entries + 12 * i] | (uint32_t)t[entries + 12 * i + 1] << 8;
        if (tag == CRM_MDE_TAG) return 0;
        if (tag > CRM_MDE_TAG && at == n) at = i;
    }
    /* out-of-line values past the entries move by the new entry's 12 bytes */
    for (uint32_t i = 0; i < n; i++)
    {
        uint8_t *e = t + entries + 12 * i;
        uint32_t sz = crm_tiff_size(e[2] | (uint32_t)e[3] << 8), cnt = crm_rd_le32(e + 4), v = crm_rd_le32(e + 8);
        if (!sz) return 0;
        if ((uint64_t)sz * cnt > 4u && v >= after) crm_le32(e + 8, v + 12u);
    }
    uint32_t next = crm_rd_le32(t + after);
    if (next >= after) crm_le32(t + after, next + 12u);
    /* the entry, then the data at the end of the TIFF */
    const uint32_t ins = c + 8u + entries + 12u * at;
    memmove(out + ins + 12u, out + ins, o - ins);
    o += 12u;
    uint8_t *e = out + ins;
    e[0] = (uint8_t)CRM_MDE_TAG; e[1] = 0; e[2] = 4; e[3] = 0;
    crm_le32(e + 4, CRM_MDE_BYTES / 4u);
    crm_le32(e + 8, tiff + 12u);
    t[ifd] = (uint8_t)(n + 1u); t[ifd + 1] = (uint8_t)((n + 1u) >> 8);
    const uint32_t end = c + box + 12u;
    memmove(out + end + CRM_MDE_BYTES, out + end, o - end);
    memcpy(out + end, d, CRM_MDE_BYTES);
    crm_be32(out + c, box + add);
    return add;
}
#endif

/* Bytes one table entry adds, and the count of entries (cnt[0] frames, cnt[1] sound chunks,
 * cnt[2] sound stsc runs). */
static uint32_t crm_ins_bytes(uint32_t kind) { return kind == CRMI_VSIZE ? 4u : kind == CRMI_SSC ? 12u : 8u; }
static uint32_t crm_ins_count(uint32_t kind, const uint32_t cnt[3])
{
    return kind == CRMI_SCO ? cnt[1] : kind == CRMI_SSC ? cnt[2] : cnt[0];
}
/* Template offset a lies in the sound track, which a take without sound leaves out. */
static int crm_cut(uint32_t a, const uint32_t cnt[3]) { return !cnt[1] && a >= CRM_SOUN_AT && a < CRM_SOUN_END; }
/* Output position of template offset a: tables inserted at or before a move it, a left-out
 * sound track moves it back. */
static uint32_t crm_moved(uint32_t a, const uint32_t cnt[3])
{
    uint32_t s = a;
    for (uint32_t k = 0; k < sizeof(crm_ins) / sizeof(crm_ins[0]); k++)
        if (crm_ins[k][0] <= a) s += crm_ins_bytes(crm_ins[k][1]) * crm_ins_count(crm_ins[k][1], cnt);
    if (!cnt[1] && a >= CRM_SOUN_END) s -= CRM_SOUN_END - CRM_SOUN_AT;
    return s;
}
/* Copies template bytes a..b to out + o, around a left-out sound track; returns the new o. */
static uint32_t crm_copy(uint8_t *out, uint32_t o, uint32_t a, uint32_t b, const uint32_t cnt[3])
{
    if (!cnt[1] && a < CRM_SOUN_END && b > CRM_SOUN_AT)
    {
        if (a < CRM_SOUN_AT) { memcpy(out + o, crm_head + a, CRM_SOUN_AT - a); o += CRM_SOUN_AT - a; }
        if (b > CRM_SOUN_END) { memcpy(out + o, crm_head + CRM_SOUN_END, b - CRM_SOUN_END); o += b - CRM_SOUN_END; }
        return o;
    }
    memcpy(out + o, crm_head + a, b - a);
    return o + (b - a);
}

/* Extra room for what the header grows by besides the tables: texts, CNOP, XMP, preview. */
#define CRM_HEADER_EXTRA    32768u

/* Writes the start of the header region to out (cap bytes), up to and including the header of
 * the 'free' box that fills the rest of the region; crm_mdat() has the last 16 bytes.
 * file_bytes: the file length; everything after the region is inside mdat.
 * Returns the bytes written, or 0 if the tables do not fit or a value is out of range. */
static __attribute__((noinline)) uint32_t crm_header(uint8_t *out, uint32_t cap, const struct crm_tables *t,
                                                     const struct crm_movie *mv, uint64_t file_bytes)
{
    if (!t || !t->frames || !mv || !mv->cfg || !mv->rate.scale || cap > CRM_REGION) return 0;
    const uint32_t n = t->frames;
    uint64_t samples = 0;
    uint32_t cnt[3] = { n, t->sounds, 0 }, prev = 0;
    for (uint32_t i = 0; i < n; i++)
        if (t->frame[i].sector * 512ull < CRM_REGION
            || t->frame[i].sector * 512ull + CRM_CRX_AT + t->frame[i].bytes > file_bytes) return 0;
    for (uint32_t i = 0; i < t->sounds; i++)
    {
        const uint32_t a = t->sound[i].samples;
        if (!a || a > CRM_SND_MAX_PER_FRAME || t->sound[i].sector * 512ull < CRM_REGION
            || t->sound[i].sector * 512ull + a * 4ull > file_bytes) return 0;
        samples += a;
        if (a != prev) cnt[2]++;
        prev = a;
    }
    if (samples > 0xFFFFFFFFu) return 0;
    if ((uint64_t)sizeof(crm_head) + (uint64_t)CRM_PER_FRAME * n + 8ull * cnt[1] + 12ull * cnt[2] + CRM_HEADER_EXTRA > cap) return 0;

    /* template pieces with the tables inserted between them */
    uint32_t o = 0, last = 0;
    for (uint32_t k = 0; k < sizeof(crm_ins) / sizeof(crm_ins[0]); k++)
    {
        const uint32_t at = crm_ins[k][0], kind = crm_ins[k][1];
        o = crm_copy(out, o, last, at, cnt);
        last = at;
        prev = 0;
        for (uint32_t i = 0; i < t->sounds && kind == CRMI_SCO; i++, o += 8) crm_be64(out + o, t->sound[i].sector * 512ull);
        for (uint32_t i = 0; i < t->sounds && kind == CRMI_SSC; i++)
        {
            const uint32_t a = t->sound[i].samples;
            if (a == prev) continue;
            crm_be32(out + o, i + 1u); crm_be32(out + o + 4, a); crm_be32(out + o + 8, 1);
            o += 12; prev = a;
        }
        if (kind == CRMI_SCO || kind == CRMI_SSC) continue;
        for (uint32_t i = 0; i < n; i++)
        {
            if (kind == CRMI_VSIZE) { crm_be32(out + o, t->frame[i].bytes); o += 4; continue; }
            /* chunk offsets of the video (CRX), timecode and CTMD tracks */
            crm_be64(out + o, t->frame[i].sector * 512ull + (kind == CRMI_VCO ? CRM_CRX_AT : kind == CRMI_MCO ? 8u : 0u));
            o += 8;
        }
    }
    o = crm_copy(out, o, last, sizeof(crm_head), cnt);

    /* box sizes that grow with the tables */
    for (uint32_t k = 0; k < sizeof(crm_grow) / sizeof(crm_grow[0]); k++)
    {
        if (crm_cut(crm_grow[k][0], cnt)) continue;
        uint8_t *p = out + crm_moved(crm_grow[k][0], cnt);
        crm_be32(p, crm_rd_be32(p) + crm_grow[k][1] * cnt[crm_grow[k][2]]);
    }
    if (!cnt[1])
    {
        uint8_t *p = out + crm_moved(CRM_MOOV_AT, cnt);
        crm_be32(p, crm_rd_be32(p) - (CRM_SOUN_END - CRM_SOUN_AT));
    }

    /* per-take values */
    const uint32_t w = mv->width, h = mv->height, scale = mv->rate.scale, delta = mv->rate.delta, iso = mv->iso;
    for (uint32_t k = 0; k < sizeof(crm_patch) / sizeof(crm_patch[0]); k++)
    {
        if (crm_cut(crm_patch[k][0], cnt)) continue;
        uint8_t *p = out + crm_moved(crm_patch[k][0], cnt);
        switch (crm_patch[k][1])
        {
            case CRMK_N:         crm_be32(p, n); break;
            case CRMK_DUR:       crm_be32(p, n * delta); break;
            case CRMK_QT:        crm_be32(p, mv->qt_time); break;
            case CRMK_SCALE:     crm_be32(p, scale); break;
            case CRMK_DELTA:     crm_be32(p, delta); break;
            case CRMK_W16:       crm_be16(p, w); break;
            case CRMK_H16:       crm_be16(p, h); break;
            case CRMK_WM1:       crm_be16(p, w - 1); break;
            case CRMK_HM1:       crm_be16(p, h - 1); break;
            case CRMK_W1616:     crm_be32(p, w << 16); break;
            case CRMK_H1616:     crm_be32(p, h << 16); break;
            case CRMK_FPS8:      p[0] = (uint8_t)mv->rate.fps; break;
            case CRMK_CTBO_OFF:  crm_be64(p, CRM_REGION - 16u); break;
            case CRMK_CTBO_SIZE: crm_be64(p, file_bytes - (CRM_REGION - 16u)); break;
            case CRMK_CFG:       memcpy(p, mv->cfg, CRM_CFG_BYTES); break;
            /* Exif ISO / RecommendedExposureIndex, dates: the template's when not known */
            case CRMK_ISO16:     if (iso) crm_le16(p, iso < 65535u ? iso : 65535u); break;
            case CRMK_ISO32:     if (iso) crm_le32(p, iso); break;
            case CRMK_DATE19:    if (mv->date19) memcpy(p, mv->date19, 19); break;
            case CRMK_BASEISO16: if (iso) crm_le16(p, (uint32_t)crm_base_iso(iso)); break;
            /* sound: samples, track duration in the movie time scale, chunks, stsc runs */
            case CRMK_SN:        crm_be32(p, (uint32_t)samples); break;
            case CRMK_SDUR:      crm_be32(p, (uint32_t)crm_udiv64(samples * scale + CRM_SND_RATE / 2u, CRM_SND_RATE)); break;
            case CRMK_SCO_N:     crm_be32(p, cnt[1]); break;
            case CRMK_SSC_N:     crm_be32(p, cnt[2]); break;
            default:             return 0;
        }
    }

    /* the makernote model id (see CRM_CMT3_MODEL_ID) */
    crm_le32(out + crm_moved(CRM_CMT3_MODEL_AT, cnt), CRM_CMT3_MODEL_ID);
    /* the take's exposure and lens */
    if (mv->shot) o += crm_set_shot(out, o, mv->shot);

#ifndef CRM_NO_PLAYBACK_BOXES
    /* CNOP {CNMI: model id} at the end of the moov's Canon uuid (85c0b687, where CNCV and THMB
     * are): Canon's CRM reader takes the model id from it (GetCnopAtomInfo E0441558) and the
     * player plays a CRM only with the camera's own id (E04EC30A). CMT3 keeps the R5 id, which
     * Resolve reads. The boxes after the uuid move 20 bytes on: nothing in the header points
     * into the header (sample offsets point past the region, CTBO's XMP and PRVW follow). */
    static const uint8_t canon_uuid[16] = { 0x85, 0xc0, 0xb6, 0x87, 0x82, 0x0f, 0x11, 0xe0, 0x81, 0x11, 0xf4, 0xce, 0x46, 0x2b, 0x6a, 0x48 };
    const uint32_t u = CRM_MOOV_AT + 8u, cnop = 20u;
    /* MovieDescEx (tag 0x0034) in the uuid's CMT3 makernote. With it Canon's browse checks
     * pass and the player decodes the first frame, which on the R6 1.9.0 asserts
     * (RscMgrWorkMem.c 720, AllocWork 0x82; camera 2026-12-09): off until that is solved, so a
     * take is listed with "Cannot play back movie" and nothing worse. */
#ifndef CRM_PLAY_DECODE
#define CRM_PLAY_DECODE 0
#endif
    if (CRM_PLAY_DECODE && !memcmp(out + CRM_MOOV_AT + 4, "moov", 4) && !memcmp(out + u + 4, "uuid", 4) && !memcmp(out + u + 8, canon_uuid, 16)
        && u + crm_rd_be32(out + u) <= o && CRM_REGION - 16u - o >= 12u + CRM_MDE_BYTES + cnop + 8u)
    {
        uint32_t c = u + 24u, end = u + crm_rd_be32(out + u);
        while (c + 8u <= end && crm_rd_be32(out + c) >= 8u && memcmp(out + c + 4, "CMT3", 4)) c += crm_rd_be32(out + c);
        if (c + 8u <= end && !memcmp(out + c + 4, "CMT3", 4))
        {
            uint8_t d[CRM_MDE_BYTES];
            crm_movie_desc(d, mv, n, cnt[1] != 0u, file_bytes);
            uint32_t add = crm_cmt3_add_mde(out, c, o, d);
            if (add)
            {
                crm_be32(out + u, crm_rd_be32(out + u) + add);
                crm_be32(out + CRM_MOOV_AT, crm_rd_be32(out + CRM_MOOV_AT) + add);
                o += add;
            }
        }
    }
    if (!memcmp(out + CRM_MOOV_AT + 4, "moov", 4) && !memcmp(out + u + 4, "uuid", 4) && !memcmp(out + u + 8, canon_uuid, 16)
        && u + crm_rd_be32(out + u) <= o && CRM_REGION - 16u - o >= cnop + 8u)
    {
        uint32_t end = u + crm_rd_be32(out + u);
        memmove(out + end + cnop, out + end, o - end);
        uint8_t *c = out + end;
        crm_be32(c, cnop); memcpy(c + 4, "CNOP", 4);
        crm_be32(c + 8, 12); memcpy(c + 12, "CNMI", 4);
        crm_be32(c + 16, CRM_MODEL_R6);
        crm_be32(out + u, crm_rd_be32(out + u) + cnop);
        crm_be32(out + CRM_MOOV_AT, crm_rd_be32(out + CRM_MOOV_AT) + cnop);
        o += cnop;
    }

    /* XMP and preview after the moov; CTBO (in the moov's first uuid, before the tables that
     * grow) entries 1 and 2 point at them: {index, offset, size}, big-endian, 20 bytes each */
    uint8_t *ctbo = 0;
    for (uint32_t i = CRM_MOOV_AT; i + 4u <= 0x200u; i++)
        if (!memcmp(out + i, "CTBO", 4)) { ctbo = out + i + 4; break; }
    if (ctbo && crm_rd_be32(ctbo) >= 2u && crm_rd_be32(ctbo + 4) == 1u && crm_rd_be32(ctbo + 24) == 2u
        && CRM_REGION - 16u - o >= CRM_XMP_BOX + CRM_PRVW_BOX + 8u)
    {
        uint8_t *x = out + o;
        crm_be32(x, CRM_XMP_BOX); memcpy(x + 4, "uuid", 4); memcpy(x + 8, crm_uuid_xmp, 16);
        memcpy(x + 24, crm_xmp, sizeof(crm_xmp));
        crm_be64(ctbo + 8, o); crm_be64(ctbo + 16, CRM_XMP_BOX);
        o += CRM_XMP_BOX;
        uint8_t *p = out + o;
        memset(p, 0, 0x38);
        crm_be32(p, CRM_PRVW_BOX); memcpy(p + 4, "uuid", 4); memcpy(p + 8, crm_uuid_prvw, 16);
        crm_be32(p + 0x1C, 1);
        crm_be32(p + 0x20, CRM_PRVW_BOX - 0x20u); memcpy(p + 0x24, "PRVW", 4);
        crm_be16(p + 0x2C, 1); crm_be16(p + 0x2E, CRM_PREVIEW_W);
        crm_be16(p + 0x30, CRM_PREVIEW_H); crm_be16(p + 0x32, 1);
        crm_be32(p + 0x34, (uint32_t)sizeof(crm_preview_jpeg));
        memcpy(p + 0x38, crm_preview_jpeg, sizeof(crm_preview_jpeg));
        crm_be64(ctbo + 28, o); crm_be64(ctbo + 36, CRM_PRVW_BOX);
        o += CRM_PRVW_BOX;
    }
#endif

    /* free box up to the mdat header in the last 16 bytes of the region; its content stays 0 */
    crm_be32(out + o, CRM_REGION - 16u - o); memcpy(out + o + 4, "free", 4);
    return o + 8u;
}

/* The last 16 bytes of the header region. */
static void crm_mdat(uint8_t m[16], uint64_t file_bytes)
{
    crm_be32(m, 1); memcpy(m + 4, "mdat", 4); crm_be64(m + 8, file_bytes - (CRM_REGION - 16u));
}

#endif
