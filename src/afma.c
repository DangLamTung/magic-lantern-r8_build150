/** 
 * AF microadjustment functions: get_afma, set_afma
 */

#include "dryos.h"
#include "property.h"
#include "menu.h"
#include "bmp.h"
#include "lens.h"
#include "afma.h" // camera-specific, in platform dir

#ifdef CONFIG_AFMA_EXTENDED
#define AFMA_MAX 100
#else
#define AFMA_MAX 20
#endif

// we have to wait until the AFMA change is operated into Canon firmware
static int afma_ack = 0;

static void afma_wait_ack()
{
    for (int i = 0; i < 50; i++)
    {
        msleep(10);
        if (afma_ack) break;
    }
}

#if defined(CONFIG_R8)
/* R8: read the 17-byte block straight out of Canon's context. No PROP_HANDLER
 * is registered at all, so property_list[] stays identical to stock and the
 * boot-time property table is untouched. */
/* Always read Canon's live 17-byte block before touching it.
 *
 * This used to be a one-shot cache (afma_loaded) which meant: read Canon once,
 * then every later set_afma() modified one byte of a STALE mirror and pushed all
 * 17 bytes back - wiping anything the user had changed in Canon's own AFMA menu
 * (or another lens' per-lens values). A 17-byte memcpy is far cheaper than
 * silent data loss.
 *
 * R8_GUI_GetAfMicroAdjustment copies from ctx+0x98 where
 * ctx = *(u32*)(*(u32*)0x15130 + 4); skip the call if Canon has not built the
 * context yet (e.g. very early boot) instead of dereferencing a null pointer. */
static void afma_sync_from_canon()
{
    uint32_t ctx = *(volatile uint32_t *)(*(volatile uint32_t *)0x00015130);
    if (!ctx) return;
    ctx = *(volatile uint32_t *)(uintptr_t)(ctx + 4);
    if (!ctx) return;
    R8_GUI_GetAfMicroAdjustment(afma_buf);
}

/* Push our 17-byte mirror back to Canon through its own setter. Canon copies
 * the block and raises its pending flag; no property write involved. */
static void afma_push_to_canon()
{
    R8_GUI_SetAFMicroAdjustment(afma_buf);
    afma_ack = 1;
}
#else
PROP_HANDLER(PROP_AFMA)
{
    if (len != sizeof(afma_buf)) return;
    memcpy(afma_buf, buf, sizeof(afma_buf));
    afma_ack = 1;
}
#endif

int get_afma(int mode)
{
    #if defined(CONFIG_R8)
    afma_sync_from_canon();
    #endif
    if (mode == AFMA_MODE_AUTODETECT) mode = AFMA_MODE;
    
#ifdef CONFIG_AFMA_WIDE_TELE
    if (mode == AFMA_MODE_PER_LENS)
        return (AFMA_PER_LENS_WIDE + AFMA_PER_LENS_TELE) / 2;

    else if (mode == AFMA_MODE_PER_LENS_WIDE)
        return AFMA_PER_LENS_WIDE;

    else if (mode == AFMA_MODE_PER_LENS_TELE)
        return AFMA_PER_LENS_TELE;
#else
    if (mode == AFMA_MODE_PER_LENS)
        return AFMA_PER_LENS;
#endif

    else if (mode == AFMA_MODE_ALL_LENSES)
        return AFMA_ALL_LENSES;

    return 0;
}

void set_afma(int value, int mode)
{
    if (ml_shutdown_requested) return;

    #if defined(CONFIG_R8)
    afma_sync_from_canon();
    #endif

    value = COERCE(value, -AFMA_MAX, AFMA_MAX);

    if (mode == AFMA_MODE_AUTODETECT) mode = AFMA_MODE;

    if (mode == AFMA_MODE_DISABLED)
        {} // do nothing

#ifdef CONFIG_AFMA_WIDE_TELE
    else if (mode == AFMA_MODE_PER_LENS)
        AFMA_PER_LENS_WIDE = AFMA_PER_LENS_TELE = value;
    else if (mode == AFMA_MODE_PER_LENS_WIDE)
        AFMA_PER_LENS_WIDE = value;
    else if (mode == AFMA_MODE_PER_LENS_TELE)
        AFMA_PER_LENS_TELE = value;
#else
    else if (mode == AFMA_MODE_PER_LENS)
        AFMA_PER_LENS = value;
#endif
    
    else if (mode == AFMA_MODE_ALL_LENSES)
        AFMA_ALL_LENSES = value;
    
    else return; // bad arguments
    
    AFMA_MODE = mode & 0xFF;
    
    afma_ack = 0;
    #if defined(CONFIG_R8)
    afma_push_to_canon();
    #else
    prop_request_change(PROP_AFMA, afma_buf, sizeof(afma_buf));
    #endif
    afma_wait_ack();
}

void set_afma_mode(int mode)
{
    #if defined(CONFIG_R8)
    afma_sync_from_canon();
    #endif
    AFMA_MODE = COERCE(mode, 0, 2);

    afma_ack = 0;
    #if defined(CONFIG_R8)
    afma_push_to_canon();
    #else
    prop_request_change(PROP_AFMA, afma_buf, sizeof(afma_buf));
    #endif
    afma_wait_ack();
}

int get_afma_mode()
{
    #if defined(CONFIG_R8)
    afma_sync_from_canon();
    #endif
    return AFMA_MODE;
}

int get_afma_max()
{
    return AFMA_MAX;
}

int get_config_afma_wide_tele()
{
    #ifdef CONFIG_AFMA_WIDE_TELE
    return 1;
    #else
    return 0;
    #endif
}
