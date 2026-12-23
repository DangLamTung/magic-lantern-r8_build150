/* Small helpers shared by the module and the PC tests (tests/). No camera calls. */
#ifndef CRM_UTIL_H
#define CRM_UTIL_H

#include <stdint.h>

/* 64-bit by 32-bit unsigned division. ML exports no 64-bit division helper to modules
 * (__aeabi_uldivmod), so every 64-bit division in the module goes through this. */
static inline uint64_t crm_udiv64(uint64_t n, uint32_t d)
{
    if (!d) return 0;
    if (!(n >> 32)) return (uint32_t)n / d;
    uint64_t q = 0, r = 0;
    for (int i = 63; i >= 0; i--)
    {
        r = (r << 1) | ((n >> i) & 1u);
        if (r >= d) { r -= d; q |= 1ull << i; }
    }
    return q;
}

static inline void crm_be16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static inline void crm_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static inline void crm_be64(uint8_t *p, uint64_t v) { crm_be32(p, (uint32_t)(v >> 32)); crm_be32(p + 4, (uint32_t)v); }
static inline void crm_le16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void crm_le32(uint8_t *p, uint32_t v) { crm_le16(p, v); crm_le16(p + 2, v >> 16); }
static inline uint32_t crm_rd_be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static inline uint32_t crm_rd_le32(const uint8_t *p)
{
    return (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0];
}

/* CRC-32 (IEEE), bitwise: used once per frame on a 64-byte block. */
static inline uint32_t crm_crc32(const uint8_t *p, uint32_t n)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < n; i++)
    {
        crc ^= p[i];
        for (int b = 0; b < 8; b++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

#endif
