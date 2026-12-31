#ifndef OGATE_TABLES_H
#define OGATE_TABLES_H

#include <stdint.h>

/* ROM address constants & patch record structs for Canon EOS R8 1.5.0 Open Gate. */
#define OG_INSN_ADDR 0xE0C9C110u /* mov.w r4, #4096 */
#define OG_INSN_OLD  0x5480F44Fu /* little-endian u32 of "4F F4 80 54" */
#define OG_LOOKUP    0xE0C9C0EAu /* int vsize(int mode, int subarg) */

#define OG_FN_LV_SET_MULTI_ASPECT 0xE07231ECu
#define OG_PROP_IMAGE_ASPECT 0x80040054u
#define OG_FN_PROP_GET 0xE085B5FAu /* (prop, &ptr, &len) -> rc */
#define OG_PB_SIZEIDX_ADDR 0xE0B195DCu
#define OG_PB_SIZEIDX_OLD                                                      \
  0xD1076F07u /* cmp.w low half + bne.n +7 (skip the accept) */
#define OG_PB_SIZEIDX_NEW 0xBF006F07u /* cmp.w low half + nop */
#define OG_PB_COMPATI_OK_ADDR 0xE0B15C98u
#define OG_PB_COMPATI_OK_OLD 0xD00607C0u /* lsls r0,r0,#31; beq.n +6 */
#define OG_PB_COMPATI_OK_NEW 0xE00607C0u /* lsls r0,r0,#31; b.n   +6 */
#define OG_PB_SZIDX2_ADDR 0xE0B19EB6u
#define OG_PB_SZIDX2_OLD 0xD0074291u /* cmp r1,r2; beq.n +7 */
#define OG_PB_SZIDX2_NEW 0xE0074291u /* cmp r1,r2; b.n   +7 */
/* mvpAllocateResourceMemory: movw r1,#0x7FFF @0xE063FA0E -> mov.w r1,#0x608000 */
#define OG_PB_IMGBASE_LO_ADDR 0xE063FA0Cu
#define OG_PB_IMGBASE_LO_OLD 0xF64760E7u
#define OG_PB_IMGBASE_LO_NEW 0xF44F60E7u
#define OG_PB_IMGBASE_HI_ADDR 0xE063FA10u
#define OG_PB_IMGBASE_HI_OLD 0xC80571FFu
#define OG_PB_IMGBASE_HI_NEW 0xC80501C1u
#define OG_ENC_CLASS_ADDR 0xE05ADABCu
#define OG_ENC_CLASS_OLD 0xD10E428Eu /* cmp r6,r1 ; bne (reject) */
#define OG_ENC_CLASS_NEW                                                       \
  0xBF00428Eu /* cmp r6,r1 ; nop  (accept any height)                          \
               */
#define OG_IMGH_COL6_ADDR 0xE1F64788u
#define OG_IMGH_COL13_ADDR 0xE1F647F8u
#define OG_IMGH_STOCK 3496u
#define OG_IMGH_FULL 4120u
#define OG_SENWIN_W1_ADDR 0xE10349D0u
#define OG_SENWIN_W2_ADDR 0xE10349D4u
#define OG_SENWIN_W1_OLD 0x0D2816C8u /* {5832,3368} */
#define OG_SENWIN_W1_NEW 0x0FA016C8u /* {5832,4000} */
#define OG_SENWIN_W2_OLD 0x0D281518u /* {5400,3368} */
#define OG_SENWIN_W2_NEW 0x0FA01518u /* {5400,4000} */
#define OG_SCALER_R0 0xE22CAB9Cu
#define OG_SCALER_R1 0xE22CAC0Cu
#define OG_SCALER_R2 0xE22DA668u
#define OG_SCALER_R3 0xE22DA738u
struct og_ae_cell {
  uint32_t addr, stock, val;
};
#define OG_TBL_BASE 0xE1F80BACu
#define OG_TBL_STRIDE 20u
#define OG_TBL_FIRST 7 /* first 3840x2160 record */
#define OG_TBL_COUNT 7 /* 7 of them */
#define OG_ENC_TBL 0xE2229208u
#define OG_ENC_REC 48u
#define OG_ENC_N 37u
#define OG_ENC_LEVEL_OFS 20u
#define OG_ENC_MAXKBPS_OFS 28u
#define OG_ENC_KBPS_4K 120000u
#define OG_DEV_BASE 0xE22C3E80u
#define OG_DEV_STRIDE 0x57Cu
#define OG_DEV_COUNT 32u
#define OG_DEV_SIZE (OG_DEV_COUNT * OG_DEV_STRIDE)
#define OG_DEV_REC_IDX 19u
#define OG_DEV_LIT 0xE021370Cu
#define OG_MD_COPY_BASE 0xE22D9D30u
#define OG_MD_LIT_STOCK 0xE22D9D50u
#define OG_MD_LIT_OFF 0x20u
#define OG_MD_REC0_OFF 0x30u
#define OG_MD_SIZE 0x1428u
#define OG_MD_LIT 0xE02138A8u
#define OG_ENCSZ_TBB 0xE05CF0ACu
#define OG_ENCSZ_TBB_OLD 0x10230D23u /* idx2=23 idx3=0D idx4=23 idx5=10 */
#define OG_ENCSZ_TBB_NEW                                                       \
  0x0D230D23u /* idx5 10 -> 0D : UHD joins the 0C4 body */
#define OG_ENCSZ_S2 0xE05CF0C4u
#define OG_ENCSZ_S2_OLD 0x5080F44Fu /* mov.w r0,#4096 */
#define OG_ENCSZ_S4 0xE05CF0C8u
#define OG_ENCSZ_S4_OLD 0xF44FE001u
#define OG_ENCSZ_S5 0xE05CF0CCu
#define OG_ENCSZ_S5_OLD 0x60086070u
#define OG_ENCSZ_S6 0xE05CF0D0u
#define OG_ENCSZ_S6_OLD 0xBD706014u
#define OG_ENCSZ_S6_NEW 0xBD70BD70u
#define OG_LIVE_LO 0x0033E000u
#define OG_LIVE_HI 0x0033F000u
#define OG_LIVE_W1_OLD 0x0D2816C8u /* 5832 x 3368 */
#define OG_LIVE_W1_NEW 0x0FA016C8u /* 5832 x 4000 */
#define OG_LIVE_W2_OLD 0x0D281518u /* 5400 x 3368 */
#define OG_LIVE_W2_NEW 0x0FA01518u /* 5400 x 4000 */
#define OG_ENC_LIVE_LO 0x00023200u
#define OG_ENC_LIVE_HI 0x00024000u
#define OG_ENC_LIVE_W 3840u
#define OG_ENC_LIVE_H 2160u
#define OG_BGMT_MENU 0x0Cu
#define OG_MRR_CTX_PTR  0x00015D64u
#define OG_H5_MAGIC     0x63764931u /* literal 0xE076FB40 */
#define OG_H11_MAGIC    0x72654932u /* literal 0xE076FFEC (0x72654931) + 1 */
#define OG_DM_OBJ_PTR 0x00004D80u
#define OG_BGMT_REC 0x2Du
#define OG_ORCAP_H 0xE017E888u
#define OG_ORCAP_H_OLD 0x6107F44Fu /* mov.w r1,#2160 */
#define OG_ORCAC_TBB 0xE09D1C08u
#define OG_ORCAC_TBB_OLD 0x17241224u
#define OG_ORCAC_TBB_NEW 0x17240F24u
#define OG_ORCAC_C20 0xE09D1C20u
#define OG_ORCAC_C20_OLD 0xF44FBD70u
#define OG_ORCAC_C24 0xE09D1C24u
#define OG_ORCAC_C24_OLD 0xE0015080u
#define OG_ORCAC_C28 0xE09D1C28u
#define OG_ORCAC_C28_OLD 0x6070F44Fu
#define OG_ORCAC_C2C 0xE09D1C2Cu
#define OG_ORCAC_C2C_OLD 0x60136008u
#define OG_ORCAC_C2C_NEW 0xBD706010u
#define OG_MOVREC1_H 0xE07BCDE0u
#define OG_MOVREC1_H_OLD 0x6207F44Fu
#define OG_MOVREC2_LO 0xE07BD134u
#define OG_MOVREC2_LO_OLD 0xF44F5A87u
#define OG_MOVREC2_HI 0xE07BD138u
#define OG_MOVREC2_HI_OLD 0xF44F6207u
#define OG_DEVIO_H 0xE0B84F24u
#define OG_DEVIO_H_OLD 0x6407F44Fu
#define OG_ORCADISP_1_ADDR                                                     \
  0xE09E7A88u /* word aligned cmp.w r1, #2160                 */
#define OG_ORCADISP_2_ADDR                                                     \
  0xE09E8154u /* aligned word spanning hi16(cmp) + bne.n ..160 */
#define OG_ORCADISP_1_OLD                                                      \
  0x6F07F5B1u /* cmp.w r1, #2160                              */
#define OG_ORCADISP_2_OLD                                                      \
  0xD1036F07u /* u32 @0xE09E8154 = [..154]=6F07 [..156]=D103  */
#define OG_ORCADISP_2_HI                                                       \
  0xD1030000u /* preserve bne.n 0xE09E8160 at 0xE09E8156      */
#define OG_R8_CMOS_PTR 0x00009384u
#define OG_R8_DIGIC_PTR 0x00009388u
struct og_digic_cell {
  uint32_t off, reg, stock, val;
};
#define OG_R8_CMOS_ROWS_OFF 0x43B0u
#define OG_R8_CMOS_ROWS_OLD 0x03690001u
#define OG_R8_CMOS_ROWS_NEW 0x04050001u
struct og_cmos_cell {
  uint32_t off, stock, val;
};
#define OG_CELL_MERGE_GAP 0x100u
#define OG_POST_SLOTS_N 5
#define OG_POST_REC_LEN 0x110u
#define OG_CROP_LEN 0xA0u
struct og_lv_win_row {
  uint32_t addr;
  uint16_t win_w, area_h, y_pad;
  uint32_t stk_h, stk_y;
};
#define OG_HIVSHD_BYPASS_RAM 0x00021F3Cu
#define OG_ORBIT_RAM_REG0 0x0002269Cu /* 0xD24148C8 */
#define OG_ORBIT_RAM_VAL0 0x000226A0u /* 0x0DA7182F -> 0x1017182F */
#define OG_ORBIT_RAM_REG1 0x000226ACu /* 0xD24148D0 */
#define OG_ORBIT_RAM_VAL1 0x000226B0u /* 0x0DA7182F -> 0x1017182F */
#define OG_ORBIT_STOCK_SZ 0x0DA7182Fu /* 3495 x 6191 */
#define OG_ORBIT_FULL_SZ 0x1017182Fu  /* 4119 x 6191 */
#define OG_MVRAW_LO 0xE22434E0u
#define OG_MVRAW_HI 0xE2246300u
#define OG_MVRAW_LEN (OG_MVRAW_HI - OG_MVRAW_LO)
#define OG_MVRAW_LIT 0xE0C0BA50u
#define OG_SAPIO_TBL 0xE1F6C6C8u
#define OG_SAPIO1_TBL 0xE1F6CAC4u
#define OG_SAPIO_CNT 50u
#define OG_SAPIO_LEN (OG_SAPIO_CNT * 12u)
#define OG_SAPIO_LIT 0xE0BE26D0u
#define OG_SAPIO1_LIT 0xE0BE26D4u
#define OG_OBI_TBL 0xE222C83Cu
#define OG_OBI_CNT 86u
#define OG_OBI_LEN (OG_OBI_CNT * 8u)
#define OG_OBI_LIT 0xE0CB40C4u
#define OG_SHDITG_BASE 0xE22AB9B0u
#define OG_SHDITG_LEN 1432u
#define OG_SHDITG_LIT 0xE0CC3138u
#define OG_MNAV_PTR 0x000088BCu
#define OG_MNAV_M7_OFS 0x1388u
#define OG_MNAV_E00_OFS (OG_MNAV_M7_OFS + 0x00u * 16u)
#define OG_MNAV_E01_OFS (OG_MNAV_M7_OFS + 0x01u * 16u)
#define OG_MNAV_E12_OFS (OG_MNAV_M7_OFS + 0x12u * 16u)
#define OG_MNAV_E00_SZ_OLD 0x02A70000u
#define OG_MNAV_E00_SZ_NEW 0x02800000u /* 40.00M x 2 = 80.00M in reg 3 */
#define OG_MNAV_E00_CNT_OLD 3u
#define OG_MNAV_E00_CNT_NEW 2u
#define OG_MNAV_E01_SZ_OLD 0x00CC0000u
#define OG_MNAV_E01_SZ_NEW 0x00F00000u
#define OG_MNAV_E01_CNT_OLD 3u
#define OG_MNAV_E01_CNT_NEW 2u
#define OG_MNAV_E01_R3_OFS 0x05000000u /* 15.00M x 3 = 45.00M in reg 3 (end 0x07D00000 <= 0x07F50000) */
#define OG_MNAV_E12_OFS_OLD 0x02640000u
#define OG_MNAV_E12_OFS_NEW 0x01E00000u
#define OG_MNAV_E12_R4_OFS 0x00000000u /* 23.625M x 3 = 70.875M in reg 4 (end 0x046E0000 <= 0x04D55300) */
#define OG_MNAV_E12_R4_CNT 3u
#define OG_MNAV_E12_SZ_OLD 0x0138A980u
#define OG_MNAV_E12_SZ_NEW 0x017A0000u
#define OG_DEVPATH_BASE 0xE1042D58u
#define OG_DEVPATH_PROD_BASE 0xE104B228u
#define OG_DEVPATH_CNT 85u
#define OG_DEVPATH_STRIDE 0x190u
#define OG_DEVPATH_LEN (OG_DEVPATH_CNT * OG_DEVPATH_STRIDE)
#define OG_DEVPATH_LIT0 0xE074D6D8u
#define OG_DEVPATH_LIT1 0xE074DAD4u
#define OG_DEVPATH_LIT2 0xE0173154u
#define OG_DEVPATH_LIT3 0xE01733A8u
#define OG_SLOT_ROW6_ADDR 0xE1393CB4u
#define OG_SLOT_ROW6_OLD 6u
#define OG_SLOT_ROW6_NEW 0u
#define OG_SLOT_ROW13_ADDR 0xE1393CD0u
#define OG_SLOT_ROW13_OLD 6u
#define OG_SLOT_ROW13_NEW 0u
#define OG_DAFMODE_W0_ADDR 0xE0C2277Cu
#define OG_DAFMODE_W0_OLD 0xD03B2833u
#define OG_DAFMODE_W0_NEW 0xD0392833u
#define OG_DAFMODE_W1_ADDR 0xE0C227A4u
#define OG_DAFMODE_W1_OLD 0x3F35373Fu
#define OG_DAFMODE_W1_NEW 0x3F35353Fu
#define OG_DAFCAP_MAIN_BASE 0xE1397E48u
#define OG_DAFCAP_MAIN_CNT 85u
#define OG_DAFCAP_FACT_BASE 0xE1398244u
#define OG_DAFCAP_FACT_CNT 93u
#define OG_DAFCAP_MAIN_LIT 0xE0731A14u
#define OG_DAFCAP_FACT_LIT 0xE07318B0u
#define OG_HUD_NROWS 14
#define OG_HUD_COLS 86

#endif
