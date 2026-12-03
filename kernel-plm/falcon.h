/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Falcon HS DMA and engine reset transport for GA10x/AD10x.
 * Adapted from Zagitta/gpu-unlock (GPL-2.0-only).
 */
#ifndef GS_PLM_FALCON_H
#define GS_PLM_FALCON_H

#include <linux/types.h>

struct device;

struct plm_falcon_io {
	struct device *dev;
	void *context;
	int (*read)(void *context, u32 offset, u32 *value);
	void (*write)(void *context, u32 offset, u32 value);
};

struct plm_falcon_engine {
	u32 base;
	u32 fbif;
	u32 falcon2;
};

struct plm_falcon_evidence {
	bool reset_asserted;
	bool reset_released;
	bool reloaded;
	bool started;
	bool halted;
};

struct plm_falcon_hs_image {
	dma_addr_t dma;
	u32 code_off, code_size, code_va, code_pa;
	u32 os_code_off, os_code_size;
	u32 data_off, data_size, data_pa;
	u32 sig_dmem, engine_mask, ucode_id;
	u32 mailbox0, mailbox1;
	bool stale_halt_ok;
};

int plm_falcon_poll(const struct plm_falcon_io *io, u32 offset, u32 mask, u32 expect,
		    unsigned int budget_us, bool timeout_is_failure, u32 *last);
int plm_falcon_dma(const struct plm_falcon_io *io, u32 base, u32 dest, u32 mem_off,
		   dma_addr_t src, u32 size, u32 cmd);
int plm_falcon_engine_reset(const struct plm_falcon_io *io, u32 base,
			    const char *phase, u32 *hwcfg_out,
			    struct plm_falcon_evidence *evidence);
int plm_falcon_reset(const struct plm_falcon_io *io, const struct plm_falcon_engine *eng,
		     struct plm_falcon_evidence *evidence);
int plm_falcon_hs(const struct plm_falcon_io *io, const struct plm_falcon_engine *eng,
		  const struct plm_falcon_hs_image *image,
		  struct plm_falcon_evidence *evidence);

#endif
