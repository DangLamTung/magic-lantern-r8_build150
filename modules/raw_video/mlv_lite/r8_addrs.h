/* Centralized Canon EOS R8 1.5.0 ROM/RAM/MMIO addresses for mlv_lite extensions. */
#ifndef _MLV_LITE_R8_ADDRS_H_
#define _MLV_LITE_R8_ADDRS_H_

/* RawPro / DMA channel 3 (used by f4k.c) */
#define R8_RAWPRO_CONFIG_ADDR   0xD241C000u
#define R8_DMA_CH3_ADDR         0xD241C200u

/* RawPipeline state (used by mlv_lite.c CRX sync) */
#define R8_RAWP_STATE_ADDR      0x00016078u

/* algsmgr / CRX encoder (used by craw_crx.c) */
#define R8_ALG_MGR_GLOBAL       0x000083F0u

/* Audio control (used by r8_audio.c) */
#define R8_ACTRL_CTX_ADDR       0x0000C4E8u

#endif /* _MLV_LITE_R8_ADDRS_H_ */
