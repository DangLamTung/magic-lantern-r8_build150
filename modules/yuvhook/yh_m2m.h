#ifndef _yh_m2m_h_
#define _yh_m2m_h_

#include <stdint.h>

/* Exact 15-word CONFIG_DIGIC_8X layout from src/edmac.h (Engine::MemoryToMemoryEsub1.c). */
struct yh_edmac_info
{
    unsigned int off1s;
    unsigned int off1a;
    unsigned int off1b;
    unsigned int off2s;
    unsigned int off2a;
    unsigned int off2b;
    unsigned int off3;
    unsigned int xs;
    unsigned int xa;
    unsigned int xb;
    unsigned int ys;
    unsigned int ya;
    unsigned int yb;
    unsigned int xn;
    unsigned int yn;
};

struct yh_m2m_addr { uint64_t src; uint64_t dst; };
struct yh_m2m_size { struct yh_edmac_info *src; struct yh_edmac_info *dst; uint32_t mode; };

int yh_m2m_init(void);
int yh_m2m_can_use(int rd_ch, int wr_ch, int mode, uint32_t src_dram, uint32_t dst_dram);

/* Blocking copy on 64-bit IBus addresses. `rd_ch` 55..67 (source), `wr_ch` 1..18
 * (destination), `mode` 0..3. Returns 0 on success, negative on refusal:
 *  -1 bad size, -2 channel out of range, -3 mode not supported by that channel,
 *  -4 MemiArbiter would refuse, -5 timeout. */
int yh_m2m_copy(uint64_t src_ibus, uint64_t dst_ibus, uint32_t bytes,
                int rd_ch, int wr_ch, int mode);

#endif
