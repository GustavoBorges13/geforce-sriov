// SPDX-License-Identifier: GPL-2.0-only
/*
 * VBIOS PROM parser for production FWSEC-FRTS (v3) on GA10x/AD10x.
 * Adapted from Zagitta/gpu-unlock (GPL-2.0-only).
 */
#include <linux/errno.h>
#include <linux/string.h>

#include "diagnostic.h"
#include "vbios.h"

#define PLM_FWSEC_APP 0x85

static u16 r16(const u8 *p)
{
	return (u16)p[0] | ((u16)p[1] << 8);
}

static u32 r32(const u8 *p)
{
	return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static void w32(u8 *p, u32 value)
{
	p[0] = (u8)value;
	p[1] = (u8)(value >> 8);
	p[2] = (u8)(value >> 16);
	p[3] = (u8)(value >> 24);
}

static int range_check(size_t length, u64 off, u64 bytes)
{
	return off > length || bytes > length - off ? -EINVAL : 0;
}

static int rom_signature(u16 sig)
{
	return sig == 0xaa55 || sig == 0x4e56 || sig == 0xbb77;
}

static int data_signature(u32 sig)
{
	return sig == 0x52494350 || sig == 0x5344504e || sig == 0x53494752;
}

static int expansion(const u8 *rom, size_t length, u32 *adjust)
{
	u32 pos = 0, base = 0, ext = 0;
	unsigned int images = 0;

	if (range_check(length, 0, 2) || !rom_signature(r16(rom)))
		return PLM_DIAG(-EINVAL);
	for (;;) {
		u64 pcir, npde;
		u32 bytes, last, sig;
		u16 ext_rev, ext_len;

		if (++images > 8 || range_check(length, pos, 0x1a) ||
		    !rom_signature(r16(rom + pos)))
			return PLM_DIAG(-EINVAL);
		pcir = (u64)pos + r16(rom + pos + 0x18);
		if (range_check(length, pcir, 0x16))
			return PLM_DIAG(-EINVAL);
		sig = r32(rom + pcir);
		if (!data_signature(sig))
			return PLM_DIAG(-EINVAL);
		bytes = (u32)r16(rom + pcir + 0x10) * 512;
		last = rom[pcir + 0x15] & 0x80;
		npde = (pcir + r16(rom + pcir + 0x0a) + 15) & ~(u64)15;
		if (!range_check(length, npde, 4) && r32(rom + npde) == 0x4544504e) {
			if (range_check(length, npde, 10))
				return PLM_DIAG(-EINVAL);
			ext_rev = r16(rom + npde + 4);
			ext_len = r16(rom + npde + 6);
			if (ext_rev == 0x100 || ext_rev == 0x101) {
				u32 sub = (u32)r16(rom + npde + 8) * 512;

				if (ext_len < 10 || range_check(length, npde, ext_len))
					return PLM_DIAG(-EINVAL);
				if (ext_len > 10)
					last = rom[npde + 10] & 0x80;
				else if (sub < bytes)
					last = 0;
				bytes = sub;
			}
		}
		if (!bytes || range_check(length, pos, bytes))
			return PLM_DIAG(-EINVAL);
		if (!base && rom[pcir + 0x14] == 0)
			base = bytes;
		if (!ext && rom[pcir + 0x14] == 0xe0)
			ext = pos;
		if (last)
			break;
		pos += bytes;
	}
	if (ext && base && ext < base)
		return PLM_DIAG(-EINVAL);
	*adjust = ext && base ? ext - base : 0;
	return 0;
}

static int descriptor(const u8 *rom, size_t length, u64 off, struct plm_fwsec *out)
{
	struct plm_fwsec fw = { 0 };
	u32 hdr, size, stored, bits, count = 0;

	if (range_check(length, off, 44))
		return PLM_DIAG(-EINVAL);
	hdr = r32(rom + off);
	size = hdr >> 16;
	fw.version = (hdr >> 8) & 0xff;
	/* GA10x and AD10x use v3 PKC FWSEC descriptors. */
	if (!(hdr & 1) || fw.version != 3 || size < 44)
		return PLM_DIAG(-EOPNOTSUPP);
	if (range_check(length, off, size))
		return PLM_DIAG(-EINVAL);
	stored = r32(rom + off + 4);
	if (!stored || stored > ~(u32)0 - 255)
		return PLM_DIAG(-EINVAL);
	fw.image_size = (stored + 255) & ~255u;
	if (range_check(length, off + size, fw.image_size))
		return PLM_DIAG(-EINVAL);
	fw.image_off = off + size;
	fw.pkc_off = r32(rom + off + 8);
	fw.interface_off = r32(rom + off + 12);
	fw.imem_pa = r32(rom + off + 16);
	fw.imem_size = r32(rom + off + 20);
	fw.imem_va = r32(rom + off + 24);
	fw.dmem_pa = r32(rom + off + 28);
	fw.dmem_size = r32(rom + off + 32);
	fw.data_off = fw.imem_size;
	fw.engine_mask = r16(rom + off + 36);
	fw.ucode_id = rom[off + 38];
	fw.sig_count = rom[off + 39];
	fw.sig_versions = r16(rom + off + 40);
	fw.sig_off = off + 44;
	fw.sig_bytes = size - 44;
	bits = fw.sig_versions;
	while (bits) {
		count += bits & 1;
		bits >>= 1;
	}
	if (!fw.ucode_id || fw.ucode_id > 16 || !fw.engine_mask || !count ||
	    count != fw.sig_count || fw.sig_bytes != count * 384 ||
	    !fw.imem_size || !fw.dmem_size ||
	    range_check(fw.image_size, fw.data_off, fw.dmem_size) ||
	    range_check(fw.image_size, fw.data_off, ((u64)fw.dmem_size + 255) & ~255ull) ||
	    range_check(fw.dmem_size, fw.pkc_off, 384) ||
	    range_check(fw.dmem_size, fw.interface_off, 4))
		return PLM_DIAG(-EINVAL);
	*out = fw;
	return 0;
}

int plm_vbios_fwsec(const u8 *rom, size_t length, struct plm_fwsec *out)
{
	u32 bit, adjust, image = 0;
	int ret;

	if (!rom || !out || length > 1024 * 1024)
		return PLM_DIAG(-EINVAL);
	memset(out, 0, sizeof(*out));

	/* Walk NVGI v3 IFR container if present. */
	if (length >= 12 && r32(rom) == 0x4947564eu) {
		u32 version = (r32(rom + 4) >> 8) & 0xffu;
		u32 total, flash, dir;

		if (version != 3)
			return PLM_DIAG(-EOPNOTSUPP);
		total = r32(rom + 8) & 0xfffffu;
		if (range_check(length, total, 4))
			return PLM_DIAG(-EINVAL);
		flash = r32(rom + total);
		dir = flash + 0x1000u;
		if (range_check(length, dir, 12) || r32(rom + dir) != 0x44524652u)
			return PLM_DIAG(-EINVAL);
		image = r32(rom + dir + 8);
		if (!image || (image & 3u) || range_check(length, image, 2) ||
		    r16(rom + image) != 0xaa55u)
			return PLM_DIAG(-EINVAL);
		rom += image;
		length -= image;
	}

	ret = expansion(rom, length, &adjust);
	if (ret)
		return PLM_DIAG(ret);
	for (bit = 0; bit + 12 <= length; bit++) {
		u32 size, stride, tokens, sum = 0, i;

		if (r16(rom + bit) != 0xb8ff || r32(rom + bit + 2) != 0x00544942)
			continue;
		size = rom[bit + 8];
		stride = rom[bit + 9];
		tokens = rom[bit + 10];
		if (size < 12 || stride < 6 || range_check(length, bit, size))
			return PLM_DIAG(-EINVAL);
		for (i = 0; i < size; i++)
			sum += rom[bit + i];
		if (sum & 0xff)
			continue;
		if (range_check(length, (u64)bit + size, (u64)tokens * stride))
			return PLM_DIAG(-EINVAL);
		for (i = 0; i < tokens; i++) {
			const u8 *token = rom + bit + size + i * stride;
			u32 ptr, j;
			u64 table;

			if (token[0] != 0x70 || token[1] != 2 || r16(token + 2) < 4)
				continue;
			ptr = stride >= 8 ? r32(token + 4) : r16(token + 4);
			if (range_check(length, ptr, r16(token + 2)))
				return PLM_DIAG(-EINVAL);
			table = (u64)adjust + r32(rom + ptr);
			if (range_check(length, table, 6))
				return PLM_DIAG(-EINVAL);
			if (rom[table] != 1 || rom[table + 1] < 6 || rom[table + 2] < 6)
				return PLM_DIAG(-EOPNOTSUPP);
			if (range_check(length, table + rom[table + 1],
					(u64)rom[table + 2] * rom[table + 3]))
				return PLM_DIAG(-EINVAL);
			for (j = 0; j < rom[table + 3]; j++) {
				const u8 *entry = rom + table + rom[table + 1] + j * rom[table + 2];

				if (entry[0] == PLM_FWSEC_APP) {
					ret = descriptor(rom, length,
							 (u64)adjust + r32(entry + 2), out);
					if (!ret) {
						out->image_off += image;
						if (out->sig_off)
							out->sig_off += image;
					}
					return PLM_DIAG(ret);
				}
			}
		}
	}
	return PLM_DIAG(-ENOENT);
}

int plm_fwsec_sig_offset(u32 versions, u32 fuse_version, u32 sig_size, u32 *offset)
{
	u32 mask, n = 0;

	if (!offset || !sig_size || fuse_version >= 16 || versions > 0xffff)
		return PLM_DIAG(-EINVAL);
	if (!(versions & (1u << fuse_version)))
		return PLM_DIAG(-ERANGE);
	mask = versions & ((1u << fuse_version) - 1);
	while (mask) {
		n += mask & 1;
		mask >>= 1;
	}
	if (n && sig_size > ~(u32)0 / n)
		return PLM_DIAG(-EOVERFLOW);
	*offset = n * sig_size;
	return 0;
}

int plm_fwsec_patch_frts(u8 *image, const struct plm_fwsec *fw, u64 frts_offset)
{
	u8 *dmem, *mapper = NULL;
	u32 entries, i, cmd_off, cmd_size;
	u64 off;
	u8 cmd[44] = { 0 };

	if (!image || !fw || !frts_offset || (frts_offset & 0xfff) ||
	    (frts_offset >> 12) > ~(u32)0 ||
	    range_check(fw->image_size, fw->data_off, fw->dmem_size) ||
	    range_check(fw->dmem_size, fw->interface_off, 4))
		return PLM_DIAG(-EINVAL);
	dmem = image + fw->data_off;
	if (dmem[fw->interface_off] != 1 || dmem[fw->interface_off + 1] != 4 ||
	    dmem[fw->interface_off + 2] != 8)
		return PLM_DIAG(-EOPNOTSUPP);
	entries = dmem[fw->interface_off + 3];
	off = (u64)fw->interface_off + 4;
	if (entries < 2 || range_check(fw->dmem_size, off, (u64)entries * 8))
		return PLM_DIAG(-EINVAL);
	for (i = 0; i < entries; i++, off += 8) {
		u32 dest = r32(dmem + off + 4);

		if (r32(dmem + off) == 4) {
			if (mapper || range_check(fw->dmem_size, dest, 64))
				return PLM_DIAG(-EINVAL);
			mapper = dmem + dest;
		}
	}
	if (!mapper)
		return PLM_DIAG(-ENOENT);
	if (r16(mapper + 4) != 3 || r16(mapper + 6) < 64)
		return PLM_DIAG(-EOPNOTSUPP);
	cmd_off = r32(mapper + 8);
	cmd_size = r32(mapper + 12);
	if (cmd_size < sizeof(cmd) || range_check(fw->dmem_size, cmd_off, cmd_size))
		return PLM_DIAG(-EINVAL);
	w32(cmd, 1);
	w32(cmd + 4, 24);
	w32(cmd + 20, 2);
	w32(cmd + 24, 1);
	w32(cmd + 28, 20);
	w32(cmd + 32, frts_offset >> 12);
	w32(cmd + 36, 0x100);
	w32(cmd + 40, 2);
	memcpy(dmem + cmd_off, cmd, sizeof(cmd));
	w32(mapper + 44, 0x15);
	return 0;
}
