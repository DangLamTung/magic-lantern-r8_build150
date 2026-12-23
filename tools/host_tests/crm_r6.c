/* The unchanged header writer of the R6 port, for test_crm.c. */
#include R6_ORIGINAL
int r6_header(uint8_t *out, uint32_t n, const uint32_t *sizes, const uint32_t *snd, const void *cfg,
              uint32_t scale, uint32_t delta, uint32_t fps, uint32_t qt, uint32_t iso, const char *d,
              const void *shot, uint64_t file_bytes)
{
    struct crm_movie mv = { 1920, 1080, cfg, { scale, delta, fps }, qt, iso, d, 0, shot };
    return crm_header(out, n, sizes, snd, &mv, file_bytes);
}
