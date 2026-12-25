#ifndef OGPROBE_INTERNAL_H
#define OGPROBE_INTERNAL_H

#include <module.h>
#include <dryos.h>
#include <menu.h>
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <fio-ml.h>
#include <mem.h>
#include <propvalues.h>
#include <config.h>
#include <lens.h>
#include <property.h>

extern int prop_write_available(void);
extern int GetMemoryInformation(int *total, int *free);

#define FP_LOG "ML/LOGS/OGPROBE.LOG"
#define RD32(a) (*(volatile uint32_t *)(a))
#define RD16(a) (*(volatile uint16_t *)(a))
#define RD8(a)  (*(volatile uint8_t *)(a))

#define DI_PROBE_ISO_TABLE_B   0x0010D0F8u
#define DI_PROBE_ROM_A         0xE103B820u
#define DI_PROBE_ROM_B         0xE1036320u
#define DI_PROBE_RAM_A         0x14D00000u
#define DI_PROBE_RAM_B         0x14F00000u

int ogp_runs_get(void);
void ogp_runs_inc(void);

/* ogprobe.c shared buffer & helpers */
extern char ogp_buf[49152];
extern int  ogp_truncated;
void ogp_flush(void);
void ogp_log(const char *fmt, ...);
int  ogp_plausible_ptr(uint32_t v);
int  ogp_rom_ptr(uint32_t v);
void ogp_ascii(uint32_t addr, char *out, int cap);
void ogp_tag(uint32_t obj, const char *what);
int  ogp_prop_get(uint32_t prop, void **ptr, uint32_t *len);
void ogp_dump_block(uint32_t base, int words, const char *title);
void ogp_probe(void);

/* ogprobe_ram.c */
void ogp_dump_props(void);
void ogp_dump_lvcap_state(void);
void ogp_dump_ogate_globals(void);
void ogp_dump_candidates(void);
void ogp_scan_cmd_words(uint32_t base, int words, const char *what);
void ogp_dump_dram_bufs(uint32_t ctx0);
void ogp_dump_dual_iso_run(void *priv, int delta);
void ogp_dump_prop_write_test_run(void *priv, int delta);
void ogp_dump_prop_lengths_run(void *priv, int delta);
void ogp_dump_prop_dryrun_run(void *priv, int delta);
void ogp_dump_lvae_run(void *priv, int delta);
void ogp_dump_og10_ram_run(void *priv, int delta);
void ogp_dump_hfr_ram_run(void *priv, int delta);

/* ogprobe_crx.c */
void ogp_dump_crx(void);
void ogp_craw_mmio_dump(void);
void ogp_crx_dry_run(void);
void ogp_crx_mlv_selftest(void);
void ogp_crx_mlv_selftest_run(void *priv, int delta);
void ogp_crx_ctx_snapshot(void);
void ogp_crx_ctx_snapshot_run(void *priv, int delta);
void ogp_crx_dry_run_run(void *priv, int delta);
void ogp_dump_crx_run(void *priv, int delta);
void ogp_dump_raw_path(void);
void ogp_dump_raw_path_run(void *priv, int delta);
void ogp_crx_algsmgr_probe_run(void *priv, int delta);

/* ogprobe_tone.c */
void ogp_clog_tone_scan_run(void *priv, int delta);
void ogp_clog_tone_scan_arm(void);
unsigned int ogp_tone_scan_cbr(unsigned int ctx);

#endif
