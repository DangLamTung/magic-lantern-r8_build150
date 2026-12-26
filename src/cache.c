#include "compiler.h"

#ifdef CONFIG_R8
#include "dryos.h"
#include "timer.h"
/* Longest sync_caches() so far. It runs with interrupts off; the crash box shows this value. */
uint32_t sync_caches_max_us = 0;
#endif

/* used only if patch manager is not included */
void __attribute__((weak)) sync_caches()
{
#ifdef CONFIG_R8
    uint32_t t0 = GET_DIGIC_TIMER();
    _sync_caches();
    uint32_t us = (GET_DIGIC_TIMER() - t0) & 0xFFFFF;     /* 20-bit timer */
    if (us > sync_caches_max_us) sync_caches_max_us = us;
#else
    _sync_caches();
#endif
}
