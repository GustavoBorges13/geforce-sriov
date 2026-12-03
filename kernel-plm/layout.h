/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Framebuffer WPR2 / FRTS reservation layout calculator for GA10x/AD10x.
 * Adapted from Zagitta/gpu-unlock (GPL-2.0-only).
 */
#ifndef GS_PLM_LAYOUT_H
#define GS_PLM_LAYOUT_H

#include <linux/types.h>

struct plm_layout_in {
	u64 usable_fb;
	u64 vga_base;
	bool mmu_lock_valid;
	u64 mmu_lock_low;
	u64 frts_size;
	u64 boot_size;
	u64 image_size;
	u64 nonwpr_size;
	u64 heap_request;
};

struct plm_layout_out {
	u64 reserved_top;
	u64 wpr_end;
	u64 frts_offset;
	u64 boot_offset;
	u64 gsp_offset;
	u64 heap_offset;
	u64 heap_size;
	u64 wpr_start;
	u64 nonwpr_start;
};

int plm_layout_calc(const struct plm_layout_in *in, struct plm_layout_out *out);

#endif
