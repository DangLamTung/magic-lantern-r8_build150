#ifndef _r8_audio_swap_h_
#define _r8_audio_swap_h_

#include <stdint.h>
#include <string.h>

/* Swaps the bytes of each sample. One side is uncached memory: while the encoder runs, each access there
 * takes up to 2 us, so it is only touched in bursts (word by word, half a second of sound took 0.2 s). */
static inline void aud_swap_samples(void *out, const void *in, uint32_t size)
{
    uint32_t part[128];
    for (uint32_t done = 0; done < size; done += sizeof(part))
    {
        uint32_t n = size - done < sizeof(part) ? size - done : sizeof(part);
        memcpy(part, (const uint8_t *) in + done, n);
        for (uint32_t i = 0; i < n / 4; i++)
            part[i] = (part[i] & 0x00FF00FF) << 8 | (part[i] >> 8 & 0x00FF00FF);
        memcpy((uint8_t *) out + done, part, n);
    }
}

#endif
