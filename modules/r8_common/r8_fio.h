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

/* Find latest file matching extension (case-insensitive) in dir.
 * Uses modification timestamp first, then DCF 4-digit number to handle rollover.
 */
__attribute__((unused))
static int r8_find_latest_dcim_file(const char *dir, const char *ext,
                                    char *out_name, int out_cap)
{
    if (!dir || !ext || !out_name || out_cap < 16) return 0;
    struct fio_file *file = alloc_fio_file();
    if (!file) return 0;
    struct fio_dirent *de = FIO_FindFirstEx(dir, file);
    if (IS_ERROR(de)) {
        free(file);
        return 0;
    }

    uint32_t best_ts = 0;
    int best_dcf = -1;
    char best_name[64];
    best_name[0] = '\0';

    do {
        struct file_info fi = convert_fio_file_info(file);
        if (fi.mode & ATTR_DIRECTORY) continue;
        if (fi.name[0] == '.') continue;
        if (!r8_has_ext_ci(fi.name, ext)) continue;
        int dcf = r8_dcf_number(fi.name);
        if (dcf < 0) continue;
        uint32_t ts = fi.timestamp;
        int better = 0;
        if (!best_name[0]) {
            better = 1;
        } else if (ts != 0 && best_ts != 0 && ts != best_ts) {
            better = (ts > best_ts);
        } else if (dcf != best_dcf) {
            better = (dcf > best_dcf);
        }
        if (better) {
            best_ts = ts;
            best_dcf = dcf;
            snprintf(best_name, sizeof(best_name), "%s", fi.name);
        }
    } while (FIO_FindNextEx(de, file) == 0);
    FIO_FindClose(de);
    free(file);

    if (!best_name[0]) return 0;
    snprintf(out_name, (size_t)out_cap, "%s", best_name);
    return 1;
}

#endif /* !R8_HOST_TEST */
#endif /* _R8_COMMON_FIO_H_ */
