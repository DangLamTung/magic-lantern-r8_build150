/* Safe FIO and dynamic DCIM discovery helpers for Canon EOS R8 1.5.0 modules. */
#ifndef _R8_COMMON_FIO_H_
#define _R8_COMMON_FIO_H_

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define R8_FIO_CHUNK_SIZE 8192

/* Pure helper: compare filename suffix case-insensitively (e.g. ".JPG", ".MP4"). */
static inline int r8_has_ext_ci(const char *name, const char *ext)
{
    if (!name || !ext) return 0;
    size_t nl = strlen(name);
    size_t el = strlen(ext);
    if (nl < el) return 0;
    const char *p = name + nl - el;
    for (size_t i = 0; i < el; i++) {
        unsigned char a = (unsigned char)p[i];
        unsigned char b = (unsigned char)ext[i];
        if (a >= 'a' && a <= 'z') a = (unsigned char)(a - 32);
        if (b >= 'a' && b <= 'z') b = (unsigned char)(b - 32);
        if (a != b) return 0;
    }
    return 1;
}

/* Pure helper: compare filename prefix case-insensitively (e.g. "XP_"). */
static inline int r8_has_prefix_ci(const char *name, const char *prefix)
{
    if (!name || !prefix || !prefix[0]) return 0;
    for (size_t i = 0; prefix[i] != '\0'; i++) {
        unsigned char a = (unsigned char)name[i];
        unsigned char b = (unsigned char)prefix[i];
        if (!a) return 0;
        if (a >= 'a' && a <= 'z') a = (unsigned char)(a - 32);
        if (b >= 'a' && b <= 'z') b = (unsigned char)(b - 32);
        if (a != b) return 0;
    }
    return 1;
}

/* Pure helper: extract numeric DCF index (0001..9999) from any valid DCF name
 * like "IMG_1234.JPG", "_MG_1234.JPG", "MVI_0042.MP4", "ABCD9999.CR3".
 */
static inline int r8_dcf_number(const char *name)
{
    if (!name) return -1;
    const char *dot = strrchr(name, '.');
    if (!dot || dot - name < 4) return -1;
    const char *d = dot - 4;
    int val = 0;
    for (int i = 0; i < 4; i++) {
        if (d[i] < '0' || d[i] > '9') return -1;
        val = val * 10 + (d[i] - '0');
    }
    return val;
}

struct r8_dcim_best {
    uint32_t ts;
    int dcf;
    char name[64];
};

static inline void r8_dcim_best_init(struct r8_dcim_best *b)
{
    if (!b) return;
    b->ts = 0;
    b->dcf = -1;
    b->name[0] = '\0';
}

/* Pure helper: feed one directory entry into DCIM newest-file selection.
 * Uses modification timestamp first, then DCF 4-digit number to handle rollover.
 * Returns 1 if this entry became the new best candidate.
 */
static inline int r8_dcim_best_consider(struct r8_dcim_best *b,
                                        const char *name, uint32_t ts,
                                        int is_dir, const char *ext,
                                        const char *skip_prefix)
{
    if (!b || !name || !ext) return 0;
    if (is_dir) return 0;
    if (name[0] == '.') return 0;
    if (skip_prefix && skip_prefix[0] && r8_has_prefix_ci(name, skip_prefix)) return 0;
    if (!r8_has_ext_ci(name, ext)) return 0;
    int dcf = r8_dcf_number(name);
    if (dcf < 0) return 0;

    int better = 0;
    if (!b->name[0]) {
        better = 1;
    } else if (ts != 0 && b->ts != 0 && ts != b->ts) {
        better = (ts > b->ts);
    } else if (dcf != b->dcf) {
        better = (dcf > b->dcf);
    }
    if (better) {
        b->ts = ts;
        b->dcf = dcf;
        size_t n = strlen(name);
        if (n >= sizeof(b->name)) n = sizeof(b->name) - 1;
        memcpy(b->name, name, n);
        b->name[n] = '\0';
    }
    return better;
}

/* Pure helper: decide whether `latest` is a newly written DCIM file relative to
 * `last_seen`. Handles custom prefixes and 9999 -> 0001 rollover by comparing
 * name inequality and timestamp rather than lexicographic strcmp().
 */
static inline int r8_dcim_is_newer(const char *latest, uint32_t latest_ts,
                                   const char *last_seen, uint32_t last_seen_ts)
{
    if (!latest || !latest[0]) return 0;
    if (!last_seen || !last_seen[0]) return 1;
    if (strcmp(latest, last_seen) == 0) return 0;
    if (latest_ts != 0 && last_seen_ts != 0 && latest_ts < last_seen_ts) return 0;
    return 1;
}

#ifndef R8_HOST_TEST
#include <dryos.h>
#include <fio-ml.h>

__attribute__((unused))
static int r8_fio_read_chunked(FILE *f, void *dst, uint32_t len)
{
    if (!f || (!dst && len > 0)) return -1;
    if (len == 0) return 0;
    uint8_t *out = (uint8_t *)dst;
    uint32_t chunk = (len < R8_FIO_CHUNK_SIZE) ? len : R8_FIO_CHUNK_SIZE;
    void *bounce = fio_malloc(chunk);
    if (!bounce) return -1;

    uint32_t done = 0;
    while (done < len) {
        uint32_t want = len - done;
        if (want > chunk) want = chunk;
        int got = FIO_ReadFile(f, bounce, (int)want);
        if (got <= 0) {
            fio_free(bounce);
            return -1;
        }
        memcpy(out + done, bounce, (size_t)got);
        done += (uint32_t)got;
        if ((uint32_t)got < want) break;
    }
    fio_free(bounce);
    return (int)done;
}

__attribute__((unused))
static int r8_fio_write_chunked(FILE *f, const void *src, uint32_t len)
{
    if (!f || (!src && len > 0)) return -1;
    if (len == 0) return 0;
    const uint8_t *in = (const uint8_t *)src;
    uint32_t chunk = (len < R8_FIO_CHUNK_SIZE) ? len : R8_FIO_CHUNK_SIZE;
    void *bounce = fio_malloc(chunk);
    if (!bounce) return -1;

    uint32_t done = 0;
    while (done < len) {
        uint32_t want = len - done;
        if (want > chunk) want = chunk;
        memcpy(bounce, in + done, want);
        int put = FIO_WriteFile(f, bounce, (int)want);
        if (put != (int)want) {
            fio_free(bounce);
            return -1;
        }
        done += (uint32_t)put;
    }
    fio_free(bounce);
    return (int)done;
}

/* Resolve the latest DCIM directory on B:/ (falling back to A:/).
 * Handles empty get_dcim_dir_suffix() and rolls past 100CANON (101CANON..999CANON).
 */
__attribute__((unused))
static int r8_dcim_latest_dir(char *out, int cap)
{
    if (!out || cap < 20) return -1;
    static const char *const roots[] = { "B:/DCIM", "A:/DCIM" };
    int best_num = -1;
    char best_path[64];
    best_path[0] = '\0';

    struct fio_file *file = alloc_fio_file();
    if (file) {
        for (int r = 0; r < 2; r++) {
            struct fio_dirent *de = FIO_FindFirstEx(roots[r], file);
            if (IS_ERROR(de)) continue;
            do {
                struct file_info fi = convert_fio_file_info(file);
                if ((fi.mode & ATTR_DIRECTORY) &&
                    fi.name[0] >= '1' && fi.name[0] <= '9' &&
                    fi.name[1] >= '0' && fi.name[1] <= '9' &&
                    fi.name[2] >= '0' && fi.name[2] <= '9') {
                    int num = (fi.name[0] - '0') * 100 +
                              (fi.name[1] - '0') * 10 +
                              (fi.name[2] - '0');
                    if (num > best_num) {
                        best_num = num;
                        snprintf(best_path, sizeof(best_path), "%s/%s", roots[r], fi.name);
                    }
                }
            } while (FIO_FindNextEx(de, file) == 0);
            FIO_FindClose(de);
            if (best_num >= 0) break;
        }
        free(file);
    }

    if (best_num >= 0 && best_path[0]) {
        snprintf(out, (size_t)cap, "%s", best_path);
        return best_num;
    }

    struct card_info *card = get_shooting_card();
    const char *suf = get_dcim_dir_suffix();
    int dnum = (card && card->folder_number >= 100 && card->folder_number <= 999)
                   ? card->folder_number : 100;
    const char *drv = (card && card->drive_letter[0]) ? card->drive_letter : "B";
    const char *use_suf = (suf && suf[0]) ? suf : "CANON";
    snprintf(out, (size_t)cap, "%s:/DCIM/%03d%s", drv, dnum, use_suf);
    return dnum;
}

/* Find latest file matching extension (case-insensitive) in dir, optionally
 * skipping names with `skip_prefix` (case-insensitive, e.g. "XP_").
 * Uses modification timestamp first, then DCF 4-digit number to handle rollover.
 */
__attribute__((unused))
static int r8_find_latest_dcim_file(const char *dir, const char *ext,
                                    const char *skip_prefix,
                                    char *out_name, int out_cap,
                                    uint32_t *out_ts)
{
    if (!dir || !ext || !out_name || out_cap < 16) return 0;
    struct fio_file *file = alloc_fio_file();
    if (!file) return 0;
    struct fio_dirent *de = FIO_FindFirstEx(dir, file);
    if (IS_ERROR(de)) {
        free(file);
        return 0;
    }

    struct r8_dcim_best best;
    r8_dcim_best_init(&best);

    do {
        struct file_info fi = convert_fio_file_info(file);
        r8_dcim_best_consider(&best, fi.name, fi.timestamp,
                              (fi.mode & ATTR_DIRECTORY) != 0,
                              ext, skip_prefix);
    } while (FIO_FindNextEx(de, file) == 0);
    FIO_FindClose(de);
    free(file);

    if (!best.name[0]) return 0;
    snprintf(out_name, (size_t)out_cap, "%s", best.name);
    if (out_ts) *out_ts = best.ts;
    return 1;
}

#endif /* !R8_HOST_TEST */
#endif /* _R8_COMMON_FIO_H_ */
