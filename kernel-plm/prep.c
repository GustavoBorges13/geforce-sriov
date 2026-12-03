// SPDX-License-Identifier: GPL-2.0-only
/*
 * Firmware parsing, radix tree planning, and WprMeta packing for GA10x/AD10x.
 * Adapted from Zagitta/gpu-unlock (GPL-2.0-only).
 */
#include <linux/errno.h>
#include <linux/string.h>

#include "diagnostic.h"
#include "prep.h"

u32 plm_fuse_version(u32 raw)
{
	u32 index = 0;
	u32 value = raw & 0xffffu;

	if (!value)
		return 0;
	while (value > 1) {
		value >>= 1;
		index++;
	}
	return index + 1;
}

int plm_booter_patch(u8 *image, u32 image_size,
		     const struct plm_booter_hdr *hdr,
		     const u8 *signatures, u32 sig_bytes, u32 fuse_ver)
{
	u32 index, sig_size;

	if (!image || !hdr || !signatures)
		return PLM_DIAG(-EINVAL);
	if (hdr->num_apps != 1 || !hdr->num_sigs)
		return PLM_DIAG(-EINVAL);
	if (sig_bytes != hdr->sig_bytes || sig_bytes % hdr->num_sigs)
		return PLM_DIAG(-EINVAL);
	sig_size = sig_bytes / hdr->num_sigs;
	if (!sig_size || image_size < hdr->patch_loc ||
	    image_size - hdr->patch_loc < sig_size)
		return PLM_DIAG(-EINVAL);
	if (hdr->num_sigs > 1) {
		if (fuse_ver >= hdr->num_sigs)
			return PLM_DIAG(-ERANGE);
		index = hdr->num_sigs - 1 - fuse_ver;
	} else {
		index = 0;
	}
	memcpy(image + hdr->patch_loc, signatures + (size_t)index * sig_size,
	       sig_size);
	return 0;
}

static u16 rd16(const u8 *p)
{
	return (u16)p[0] | ((u16)p[1] << 8);
}

static u32 rd32(const u8 *p)
{
	return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static u64 rd64(const u8 *p)
{
	return (u64)rd32(p) | ((u64)rd32(p + 4) << 32);
}

int plm_elf_section(const u8 *elf, size_t length, const char *name,
		    struct plm_span *span)
{
	u64 shoff;
	u16 shentsize, shnum, shstrndx, i;
	u32 name_off;
	const u8 *shstr;
	u64 shstr_off, shstr_size;
	bool found = false;

	if (!elf || !name || !span || length < 64)
		return PLM_DIAG(-EINVAL);
	if (elf[0] != 0x7f || elf[1] != 'E' || elf[2] != 'L' || elf[3] != 'F')
		return PLM_DIAG(-EINVAL);
	if (elf[4] != 2 || elf[5] != 1 || elf[6] != 1 ||
	    rd32(elf + 20) != 1 || rd16(elf + 52) != 64)
		return PLM_DIAG(-EINVAL);
	shoff = rd64(elf + 40);
	shentsize = rd16(elf + 58);
	shnum = rd16(elf + 60);
	shstrndx = rd16(elf + 62);
	if (shentsize != 64 || !shnum || shstrndx >= shnum)
		return PLM_DIAG(-EINVAL);
	if (shoff > length || (u64)shnum * shentsize > length - shoff)
		return PLM_DIAG(-EINVAL);
	shstr_off = rd64(elf + shoff + (u64)shstrndx * shentsize + 24);
	shstr_size = rd64(elf + shoff + (u64)shstrndx * shentsize + 32);
	if (shstr_off > length || shstr_size > length - shstr_off)
		return PLM_DIAG(-EINVAL);
	shstr = elf + shstr_off;
	for (i = 0; i < shnum; i++) {
		const u8 *sh = elf + shoff + (u64)i * shentsize;
		u64 off = rd64(sh + 24);
		u64 size = rd64(sh + 32);
		size_t namelen = strlen(name);

		name_off = rd32(sh);
		if ((u64)name_off >= shstr_size)
			return PLM_DIAG(-EINVAL);
		if (!memchr(shstr + name_off, 0, shstr_size - name_off))
			return PLM_DIAG(-EINVAL);
		if (namelen >= shstr_size - name_off ||
		    memcmp(shstr + name_off, name, namelen) ||
		    shstr[name_off + namelen] != '\0')
			continue;
		if (found || off > length || size > length - off)
			return PLM_DIAG(-EINVAL);
		span->offset = off;
		span->size = size;
		found = true;
	}
	return PLM_DIAG(found ? 0 : -ENOENT);
}

int plm_radix_plan_calc(u64 size, struct plm_radix_plan *plan)
{
	u64 pages[4];
	unsigned int level;
	u64 tables = 0;

	if (!plan || !size)
		return PLM_DIAG(-EINVAL);
	if (size > ~(u64)0 - (PLM_RADIX_PAGE - 1))
		return PLM_DIAG(-EOVERFLOW);
	memset(plan, 0, sizeof(*plan));
	pages[3] = (size + PLM_RADIX_PAGE - 1) >> 12;
	for (level = 3; level > 0; level--)
		pages[level - 1] = ((pages[level] - 1) >> 9) + 1;
	if (pages[0] != 1)
		return PLM_DIAG(-ERANGE);
	for (level = 0; level < 3; level++)
		tables += pages[level];
	plan->pages[0] = pages[0];
	plan->pages[1] = pages[1];
	plan->pages[2] = pages[2];
	plan->pages[3] = pages[3];
	plan->table_pages = tables;
	plan->table_bytes = tables << 12;
	plan->data_bytes = pages[3] << 12;
	return 0;
}

static void wr64(u8 *p, u64 value)
{
	unsigned int i;

	for (i = 0; i < 8; i++)
		p[i] = (u8)(value >> (8 * i));
}

int plm_boot_desc_parse(const u8 *data, size_t size, u32 image_size,
			struct plm_boot_desc *out)
{
	static const unsigned int ranges[] = { 1, 3, 8, 10, 12 };
	unsigned int i;

	if (!data || !out || size != 84 || !image_size ||
	    rd32(data) != 5 || rd32(data + 56) != 1 ||
	    rd32(data + 76) != image_size || rd32(data + 80))
		return PLM_DIAG(-EINVAL);
	for (i = 0; i < ARRAY_SIZE(ranges); i++) {
		u32 off = rd32(data + ranges[i] * 4);
		u32 len = rd32(data + (ranges[i] + 1) * 4);

		if (!len || off > image_size || len > image_size - off)
			return PLM_DIAG(-ERANGE);
	}
	for (i = 5; i <= 7; i++)
		if (rd32(data + i * 4))
			return PLM_DIAG(-EOPNOTSUPP);
	for (i = 15; i <= 18; i++)
		if (rd32(data + i * 4))
			return PLM_DIAG(-EOPNOTSUPP);
	out->manifest_offset = rd32(data + 32);
	out->data_offset = rd32(data + 40);
	out->code_offset = rd32(data + 48);
	out->image_size = image_size;
	return 0;
}

int plm_radix_page(u8 out[PLM_RADIX_PAGE], const u64 *children, size_t count)
{
	size_t i;

	if (!out || !children || !count || count > PLM_RADIX_PAGE / 8)
		return PLM_DIAG(-EINVAL);
	for (i = 0; i < count; i++)
		if (children[i] & (PLM_RADIX_PAGE - 1))
			return PLM_DIAG(-EINVAL);
	memset(out, 0, PLM_RADIX_PAGE);
	for (i = 0; i < count; i++)
		wr64(out + i * 8, children[i]);
	return 0;
}

int plm_wpr_meta_pack(u8 out[PLM_WPR_META_SIZE],
		      const struct plm_layout_out *layout,
		      const struct plm_wpr_args *a)
{
	if (!out || !layout || !a || !a->signature_size || !a->image_size ||
	    !a->boot.image_size || !a->fb_size || !a->frts_size ||
	    a->vga_offset >= a->fb_size ||
	    a->boot.code_offset >= a->boot.image_size ||
	    a->boot.data_offset >= a->boot.image_size ||
	    a->boot.manifest_offset >= a->boot.image_size ||
	    (a->radix_dma & 4095) || (a->boot_dma & 4095) ||
	    layout->nonwpr_start >= layout->wpr_start ||
	    layout->wpr_start >= layout->heap_offset ||
	    layout->heap_offset >= layout->gsp_offset ||
	    layout->heap_size > layout->gsp_offset - layout->heap_offset ||
	    layout->gsp_offset >= layout->boot_offset ||
	    a->image_size > layout->boot_offset - layout->gsp_offset ||
	    layout->boot_offset >= layout->frts_offset ||
	    a->boot.image_size > layout->frts_offset - layout->boot_offset ||
	    layout->frts_offset >= layout->wpr_end ||
	    a->frts_size != layout->wpr_end - layout->frts_offset ||
	    layout->wpr_end > a->vga_offset)
		return PLM_DIAG(-EINVAL);
	memset(out, 0, PLM_WPR_META_SIZE);
	wr64(out + 0, PLM_WPR_META_MAGIC);
	wr64(out + 8, 1);
	wr64(out + 16, a->radix_dma);
	wr64(out + 24, a->image_size);
	wr64(out + 32, a->boot_dma);
	wr64(out + 40, a->boot.image_size);
	wr64(out + 48, a->boot.code_offset);
	wr64(out + 56, a->boot.data_offset);
	wr64(out + 64, a->boot.manifest_offset);
	wr64(out + 72, a->signature_dma);
	wr64(out + 80, a->signature_size);
	wr64(out + 88, layout->nonwpr_start);
	wr64(out + 96, layout->nonwpr_start);
	wr64(out + 104, layout->wpr_start - layout->nonwpr_start);
	wr64(out + 112, layout->wpr_start);
	wr64(out + 120, layout->heap_offset);
	wr64(out + 128, layout->heap_size);
	wr64(out + 136, layout->gsp_offset);
	wr64(out + 144, layout->boot_offset);
	wr64(out + 152, layout->frts_offset);
	wr64(out + 160, a->frts_size);
	wr64(out + 168, layout->wpr_end);
	wr64(out + 176, a->fb_size);
	wr64(out + 184, a->vga_offset);
	wr64(out + 192, a->fb_size - a->vga_offset);
	return 0;
}

u32 plm_dma_cmd(bool imem, bool secure)
{
	u32 cmd = 6u << 8;

	if (imem)
		cmd |= (1u << 4) | (secure ? (1u << 2) : 0);
	return cmd;
}
