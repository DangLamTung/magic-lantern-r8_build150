/* Safe bounded string builder for Canon EOS R8 1.5.0 modules.
 *
 * Defends against ALL three Canon/ML stdio hazards:
 *   1. src/stdio.c snprintf(buf, max_len, ...) computes max_len - 1 without
 *      checking max_len == 0 -> passing 0 wraps size_t to 0xFFFFFFFF!
 *   2. Canon ROM vsnprintf(buf, max_len, ...) writes NUL at buf[max_len]
 *      (max_len + 1 bytes total) -> always pass rem - 1.
 *   3. Silent drop on buffer overflow (lint R1): marks truncated=1 and
 *      stamps "[TRUNC]\n" at the end of the buffer once.
 */
#ifndef _R8_COMMON_STRBUF_H_
#define _R8_COMMON_STRBUF_H_

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

struct r8_strbuf
{
    char *buf;
    int cap;
    int len;
    int truncated;
};

static inline void r8_sb_init(struct r8_strbuf *sb, char *buf, int cap)
{
    sb->buf = buf;
    sb->cap = (cap > 0) ? cap : 0;
    sb->len = 0;
    sb->truncated = 0;
    if (sb->buf && sb->cap > 0) {
        sb->buf[0] = '\0';
    }
}

static inline void r8_sb_mark_truncated(struct r8_strbuf *sb)
{
    if (sb->truncated || !sb->buf || sb->cap <= 1) {
        sb->truncated = 1;
        return;
    }
    sb->truncated = 1;
    static const char marker[] = "\n[TRUNC]\n";
    int mlen = (int)(sizeof(marker) - 1);
    if (sb->cap > mlen) {
        int pos = sb->len;
        if (pos > sb->cap - 1 - mlen) {
            pos = sb->cap - 1 - mlen;
        }
        memcpy(sb->buf + pos, marker, (size_t)mlen);
        sb->len = pos + mlen;
        sb->buf[sb->len] = '\0';
    }
}

static inline int r8_sb_vprintf(struct r8_strbuf *sb, const char *fmt, va_list ap)
{
    if (!sb->buf || sb->cap <= 1 || sb->truncated) {
        r8_sb_mark_truncated(sb);
        return 0;
    }
    int rem = sb->cap - sb->len;
    if (rem <= 1) {
        r8_sb_mark_truncated(sb);
        return 0;
    }
    /* Pass rem - 1 so even raw Canon vsnprintf (writes NUL at [n]) stays strictly inside cap. */
    int n = vsnprintf(sb->buf + sb->len, (size_t)(rem - 1), fmt, ap);
    if (n < 0) {
        sb->buf[sb->len] = '\0';
        return 0;
    }
    if (n >= rem - 1) {
        sb->len = sb->cap - 1;
        sb->buf[sb->len] = '\0';
        r8_sb_mark_truncated(sb);
        return rem - 1;
    }
    sb->len += n;
    sb->buf[sb->len] = '\0';
    return n;
}

__attribute__((unused))
static int r8_sb_printf(struct r8_strbuf *sb, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = r8_sb_vprintf(sb, fmt, ap);
    va_end(ap);
    return n;
}

static inline int r8_sb_append_str(struct r8_strbuf *sb, const char *s)
{
    if (!s || !sb->buf || sb->cap <= 1 || sb->truncated) {
        return 0;
    }
    int rem = sb->cap - sb->len - 1;
    if (rem <= 0) {
        r8_sb_mark_truncated(sb);
        return 0;
    }
    int slen = (int)strlen(s);
    if (slen > rem) {
        memcpy(sb->buf + sb->len, s, (size_t)rem);
        sb->len += rem;
        sb->buf[sb->len] = '\0';
        r8_sb_mark_truncated(sb);
        return rem;
    }
    memcpy(sb->buf + sb->len, s, (size_t)slen);
    sb->len += slen;
    sb->buf[sb->len] = '\0';
    return slen;
}

/* Safe wrapper around snprintf that prevents max_len <= 1 underflow in ML's stdio.c. */
__attribute__((unused))
static int r8_safe_snprintf(char *buf, int cap, const char *fmt, ...)
{
    if (!buf || cap <= 0) return 0;
    if (cap == 1) {
        buf[0] = '\0';
        return 0;
    }
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, (size_t)(cap - 1), fmt, ap);
    va_end(ap);
    if (n < 0) {
        buf[0] = '\0';
        return 0;
    }
    if (n >= cap - 1) {
        buf[cap - 1] = '\0';
        return cap - 1;
    }
    buf[n] = '\0';
    return n;
}

#endif /* _R8_COMMON_STRBUF_H_ */
