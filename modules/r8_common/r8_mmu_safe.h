/* Safe MMU patch reserve + apply helper for Canon EOS R8 1.5.0 modules. */
#ifndef _R8_COMMON_MMU_SAFE_H_
#define _R8_COMMON_MMU_SAFE_H_

#include <dryos.h>
#include <patch.h>

static inline int r8_apply_patches_checked(struct patch *p, uint32_t count, int pace_ms)
{
    if (!p || count == 0) return E_PATCH_OK;
#if defined(CONFIG_MMU_REMAP)
    int rc_res = mmu_reserve_pages_for_patches(p, count);
    if (rc_res != 0) {
        return E_PATCH_UNKNOWN_ERROR;
    }
#endif
    if (pace_ms <= 0 || count == 1) {
        return apply_patches(p, count);
    }
    /* Apply one-by-one with pacing while tracking applied addresses for exact rollback. */
    uint32_t done = 0;
    int rc = E_PATCH_OK;
    for (uint32_t i = 0; i < count; i++) {
        rc = apply_patches(&p[i], 1);
        if (rc != E_PATCH_OK) {
            while (done > 0) {
                done--;
                unpatch_memory((uintptr_t)p[done].addr);
            }
            return rc;
        }
        done++;
        if (i + 1 < count) msleep(pace_ms);
    }
    return E_PATCH_OK;
}

#endif /* _R8_COMMON_MMU_SAFE_H_ */
