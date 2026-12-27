/* MLV trailing-block repair (standalone R8 helper). */
#include <dryos.h>
#include <fio-ml.h>
#include <stdio.h>
#include <string.h>
#include "mlv_r8_internal.h"

/* --- MLV tail repair -----------------------------------------------------
 * A clip that loses power mid-write leaves a trailing VIDF whose blockSize runs past
 * EOF (M14-1241.MLV: last VIDF claims 1,288,256 B with less than that left in the file),
 * and every decoder then reports a broken last frame. At clip start we record the file
 * name, and remove it again when the clip was closed properly. If it is still there at the
 * next REC start, we look at that file and, if the last block overruns,
 * retype it to "NULL" with the size that is actually present so decoders skip it.
 * Only the 8-byte block header is rewritten, never the payload. */
static void repair_last_clip(void)
{
    char path[64];
    char name[64];
    uint32_t fsz = 0;
    FILE *lf, *f;
    int n;

    lf = FIO_OpenFile("ML/LOGS/LAST_MLV.TXT", O_RDONLY);
    if (!lf) return;
    n = FIO_ReadFile(lf, name, sizeof(name) - 1);
    FIO_CloseFile(lf);
    if (n <= 0) return;
    name[n] = '\0';
    for (n = 0; n < (int)sizeof(name) && name[n]; n++)
        if (name[n] == '\r' || name[n] == '\n') { name[n] = '\0'; break; }
    if (name[0] && name[1] == ':' && name[2] == '/')
        snprintf(path, sizeof(path), "%s", name);
    else if (strncmp(name, "DCIM/", 5) == 0)
        snprintf(path, sizeof(path), "%s", name);
    else
        snprintf(path, sizeof(path), "DCIM/100CANON/%s", name);
    if (FIO_GetFileSize(path, &fsz) != 0 || fsz < 60u) return;

    f = FIO_OpenFile(path, O_RDWR);
    if (!f) return;
    uint8_t *hdr = fio_malloc(64);
    if (!hdr) { FIO_CloseFile(f); return; }
    {
        uint64_t pos = 52u, last = 0;
        int overrun = 0;
        for (int guard = 0; guard < 100000; guard++)
        {
            uint32_t sz;
            if (pos + 8u > fsz) break;
            if (FIO_SeekSkipFile(f, (int64_t)pos, SEEK_SET) < 0) break;
            if (FIO_ReadFile(f, hdr, 8) != 8) break;
            sz = (uint32_t)hdr[4] | ((uint32_t)hdr[5] << 8) | ((uint32_t)hdr[6] << 16) |
                 ((uint32_t)hdr[7] << 24);
            if (sz < 8u) break;
            if (pos + sz > fsz) { overrun = 1; last = pos; break; }
            last = pos;
            pos += sz;
        }
        free(hdr);
        if (overrun)
        {
            uint8_t fix[8];
            uint32_t remain = (uint32_t)(fsz - last);
            char msg[96];
            memcpy(fix, "NULL", 4);
            memcpy(fix + 4, &remain, 4);
            if (FIO_SeekSkipFile(f, (int64_t)last, SEEK_SET) >= 0)
                FIO_WriteFile(f, fix, 8);
            snprintf(msg, sizeof(msg), "REPAIR: %s last block trimmed to %d B (was past EOF)\n",
                     name, (int)remain);
            {
                FILE *rf = FIO_CreateFile("ML/LOGS/MLV_REPAIR.LOG");
                if (rf) { FIO_WriteFile(rf, msg, strlen(msg)); FIO_CloseFile(rf); }
            }
        }
    }
    FIO_CloseFile(f);
}

void mlv_r8_tail_repair(void)
{
    uint32_t size;
    if (FIO_GetFileSize("ML/LOGS/LAST_MLV.TXT", &size) != 0) return;
    repair_last_clip();
    FIO_RemoveFile("ML/LOGS/LAST_MLV.TXT");
}
