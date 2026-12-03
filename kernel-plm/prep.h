/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Firmware parsing, radix tree planning, and WprMeta packing for GA10x/AD10x.
 * Adapted from Zagitta/gpu-unlock (GPL-2.0-only).
 */
#ifndef GS_PLM_PREP_H
#define GS_PLM_PREP_H

#include <linux/types.h>

#include "layout.h"

#define PLM_WPR_META_SIZE  256u
#define PLM_WPR_META_MAGIC 0xdc3aae21371a60b3ull
#define PLM_RADIX_PAGE     4096u

struct plm_booter_hdr {
	u32 os_code_off;
	u32 os_code_size;
	u32 os_data_off;
	u32 os_data_size;
	u32 num_apps;
	u32 app_code_off;
	u32 app_code_size;
	u32 app_data_off;
	u32 app_data_size;
	u32 patch_loc;
	u32 ucode_id;
	u32 engine_id;
	u32 num_sigs;
	u32 sig_bytes;
};

struct plm_span {
	u64 offset;
	u64 size;
};

struct plm_radix_plan {
	u64 pages[4];
	u64 table_pages;
	u64 table_bytes;
	u64 data_bytes;
};

/* Version-5 production boot descriptor, decoded from the pinned wire format. */
struct plm_boot_desc {
	u32 code_offset;
	u32 data_offset;
	u32 manifest_offset;
	u32 image_size;
};

struct plm_wpr_args {
	u64 fb_size, vga_offset, frts_size;
	u64 signature_dma, signature_size;
	u64 radix_dma, image_size;
	u64 boot_dma;
	struct plm_boot_desc boot;
};

int plm_boot_desc_parse(const u8 *data, size_t size, u32 image_size,
			struct plm_boot_desc *out);
int plm_radix_page(u8 out[PLM_RADIX_PAGE], const u64 *children, size_t count);
u32 plm_fuse_version(u32 raw);
int plm_booter_patch(u8 *image, u32 image_size,
		     const struct plm_booter_hdr *hdr,
		     const u8 *signatures, u32 sig_bytes, u32 fuse_ver);
int plm_elf_section(const u8 *elf, size_t length, const char *name,
		    struct plm_span *span);
int plm_radix_plan_calc(u64 size, struct plm_radix_plan *plan);
int plm_wpr_meta_pack(u8 out[PLM_WPR_META_SIZE],
		      const struct plm_layout_out *layout,
		      const struct plm_wpr_args *args);
u32 plm_dma_cmd(bool imem, bool secure);

#endif
