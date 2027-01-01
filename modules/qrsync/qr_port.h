/* Included before every quirc file: quirc v1.2 is unmodified. */
#ifndef QR_PORT_H
#define QR_PORT_H
#ifdef MODULE
#include <stdlib.h>
#include <string.h>
#include <dryos.h>
#undef calloc
#define calloc(n, size) qr_calloc((n) * (size))
void *qr_calloc(unsigned int size);
float rintf(float x);
#endif
#endif
