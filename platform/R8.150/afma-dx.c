/** AFMA mirror buffer for Canon EOS R8 1.5.0 (see platform/R8.150/afma.h)
 *
 * src/afma.c reads/writes this 17-byte array through the AFMA_MODE /
 * AFMA_PER_LENS_* / AFMA_ALL_LENSES macros, and pushes it to Canon with
 * prop_request_change(PROP_AFMA). PROP_HANDLER(PROP_AFMA) copies the camera's
 * reply back in, so the reserved bytes stay in sync with Canon.
 */

#include "dryos.h"
#include "afma.h"

uint8_t afma_buf[17];
