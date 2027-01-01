#ifndef _dma_flags_h_
#define _dma_flags_h_

/** Canon's completion flags for DMA transfers (Engine::OperaFlags.c), EOS R8 1.5.0.
 *
 * A transfer with several DMA channels takes one of 64 flag words (0xE085126C) to collect the channels that
 * are done. Canon looks for a free word with the interrupts off, which only stops the same CPU core.
 * Our copy tasks can run on the other core: then two transfers get the same word, neither sees its own end,
 * live view waits for a stage that never finishes, and the camera crashes (LvJob.c:387,
 * ImgScheStateShootNormal.c:1350). The patch takes the word with an exclusive store instead.
 */

int  dma_flags_patch(int on);       /* returns 0 if it is in place / gone */
void dma_flags_count(void);         /* start counting for a clip */
int  dma_flags_report(char *buf, int size);

#endif
