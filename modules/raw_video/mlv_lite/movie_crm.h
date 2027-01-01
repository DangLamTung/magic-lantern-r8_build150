#ifndef _movie_crm_h_
#define _movie_crm_h_

/** Canon's movie CRM encoder (codec 16), EOS R8 1.5.0: puts algsmgr into movie mode and gives it an
 * output buffer. The frames go through craw_crx.c, like those of the other codecs. */

/* Returns 0, or the reason why it can't be used; then nothing is left on. */
const char *movie_crm_on(void);

/* idle: all frames came back and all their buffers are free. If not, everything stays as it is, see
 * movie_crm_stuck(). Safe to call twice. */
void movie_crm_off(int idle);

/* 1: Canon's encoder hangs in movie mode. No CRX of any kind until the battery was removed. */
int movie_crm_stuck(void);

#endif
