#ifndef _r8_card_h_
#define _r8_card_h_

/** R8 1.5.0: video files the way Canon writes them, and the state of the SD card. See r8_card.c. */

#include "dryos.h"

/* Create a video file in the card's speed class mode, for writing only. Returns 0 on error. */
FILE * r8_card_create(const char * filename);

/* Close a file created with r8_card_create() and leave speed class mode. */
void r8_card_close(FILE * f);

/* All frames are written: leave speed class mode, and open the file again so that its header
 * can be written. The new file is closed with FIO_CloseFile. Returns 0 on error. */
FILE * r8_card_end_of_data(FILE * f, const char * filename);

/* "card: UHS-I, 195.0 MHz; ..." from Canon's variables; nothing is sent to the card. */
int r8_card_text(char * buf, int size);

#endif
