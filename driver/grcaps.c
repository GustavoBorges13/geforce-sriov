/* SPDX-License-Identifier: MIT */
/*
 * The locator of plugin-gr-caps (grcaps.h). The rule is that of the measured host tool (v050/patches/gr-caps-bit/grcaps.py, variant
 * origin), made independent of the build: nothing is mapped by digest, size or address. The site is the one 5-byte call at the end
 * of an exact byte signature (the head of the function that fills pVSI->grCapsBits), which must match exactly once. The executable
 * PT_LOAD that holds it, the copy helper the call reaches and the zero padding after the segment's file bytes (room for the 12-byte
 * trampoline inside the segment's last page) are read from the program headers. Any other shape is refused with its reason.
 */
#include "grcaps.h"
#include <stdio.h>
#include <string.h>

#define PT_LOAD 1u
#define PF_X 1u
#define PF_W 2u
#define PAGE 0x1000u

/* The head of the function that fills pVSI->grCapsBits, up to and including the opcode of its last call (the 23-byte copy). */
static const unsigned char origin_sig[] = {
	0x55, 0xb9, 0x17, 0x00, 0x00, 0x00, 0xbe, 0x17, 0x00, 0x00, 0x00, 0x48,
	0x8d, 0x97, 0x6a, 0x0d, 0x00, 0x00, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41,
	0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x89, 0xfb, 0x48, 0x81, 0xc7,
	0x6c, 0x02, 0x01, 0x00, 0x48, 0x81, 0xec, 0xa8, 0x01, 0x00, 0x00, 0x64,
	0x48, 0x8b, 0x04, 0x25, 0x28, 0x00, 0x00, 0x00, 0x48, 0x89, 0x45, 0xc8,
	0x8b, 0x87, 0x2c, 0x0b, 0xff, 0xff, 0xc7, 0x87, 0x50, 0xbf, 0x01, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x89, 0x87, 0x5c, 0xbf, 0x01, 0x00, 0x89, 0x87,
	0x60, 0xbf, 0x01, 0x00, 0x48, 0x8b, 0x87, 0x34, 0x0b, 0xff, 0xff, 0x48,
	0x89, 0x87, 0x54, 0xbf, 0x01, 0x00, 0x48, 0x8b, 0x87, 0x24, 0x0b, 0xff,
	0xff, 0x48, 0x89, 0x87, 0x94, 0xa9, 0x01, 0x00, 0xe8,
};

/* What follows the push rdi and the call of the trampoline: pop rdi ; andb $0xfb,1(%rdi) ; ret */
static const unsigned char tramp_tail[] = { 0x5f, 0x80, 0x67, 0x01, 0xfb, 0xc3 };
#define CALL_TRAMP_LEN 12u

/*
 * The vector shape: movdqu xmm0,[rdi+load] (the cache), later movups [rdi+store],xmm0 (caps bytes 0..15; byte 1 is store+1), and the
 * clear of its bit 2. The two displacement pairs are the ones the builds that inline the copy use.
 */
struct vec_shape {
	uint32_t load, store;
};
static const struct vec_shape vec_shapes[] = { { 0xd68, 0x10264 }, { 0xd6a, 0x1026c } };

#define VEC_TRAMP_LEN 19u
#define VEC_WINDOW 0x100u

const unsigned char *gs_grcaps_signature(size_t *len)
{
	*len = sizeof(origin_sig);
	return origin_sig;
}

static uint64_t get_le(const unsigned char *p, int bytes)
{
	uint64_t v = 0;

	for (int i = bytes - 1; i >= 0; i--)
		v = v << 8 | p[i];
	return v;
}

static void put_le(unsigned char *p, uint64_t v, int bytes)
{
	for (int i = 0; i < bytes; i++)
		p[i] = (unsigned char)(v >> (8 * i));
}

static void vec_bytes(const struct vec_shape *s, unsigned char load[8], unsigned char store[7], unsigned char clear[7])
{
	static const unsigned char l[] = { 0xf3, 0x0f, 0x6f, 0x87 }, st[] = { 0x0f, 0x11, 0x87 }, cl[] = { 0x80, 0xa7 };

	memcpy(load, l, 4);
	put_le(load + 4, s->load, 4);
	memcpy(store, st, 3);
	put_le(store + 3, s->store, 4);
	memcpy(clear, cl, 2);
	put_le(clear + 2, s->store + 1, 4);
	clear[6] = 0xfb;
}

/* One program header: where the PT_LOAD's bytes are in the file and in memory. */
struct seg {
	uint32_t type, flags;
	uint64_t off, vaddr, filesz, memsz;
	size_t at; /* the header's own offset in the file */
};

static void seg_read(const unsigned char *img, size_t at, struct seg *s)
{
	s->type = (uint32_t)get_le(img + at, 4);
	s->flags = (uint32_t)get_le(img + at + 4, 4);
	s->off = get_le(img + at + 8, 8);
	s->vaddr = get_le(img + at + 0x10, 8);
	s->filesz = get_le(img + at + 0x20, 8);
	s->memsz = get_le(img + at + 0x28, 8);
	s->at = at;
}

#define REFUSE(...) do { snprintf(why, wlen, __VA_ARGS__); return -1; } while (0)

/* Every offset where pat matches, overlapping ones included; the first max of them in at. */
static size_t find_all(const unsigned char *img, size_t len, const unsigned char *pat, size_t n, size_t *at, size_t max)
{
	size_t hits = 0;

	for (size_t i = 0; i + n <= len; i++) {
		const unsigned char *q = memchr(img + i, pat[0], len - n - i + 1);

		if (!q)
			break;
		i = (size_t)(q - img);
		if (memcmp(q, pat, n) == 0) {
			if (hits < max)
				at[hits] = i;
			hits++;
		}
	}
	return hits;
}

static int ambiguous(const char *what, size_t hits, const size_t *at, size_t max, char *why, size_t wlen)
{
	char list[96] = "";
	size_t k = 0;

	for (size_t i = 0; i < hits && i < max; i++)
		k += (size_t)snprintf(list + k, sizeof(list) - k, "%s%#zx", i ? "," : "", at[i]);
	snprintf(why, wlen, "sig-ambiguous:%s (%zu hits at %s)", what, hits, list);
	return -1;
}

/*
 * The trampoline of one form, in the padding after segment x: aligned to align, need bytes long. The patch takes the padding into
 * the segment up to its page end. cave_va and new_filesz on return; 0 or -1 with the reason.
 */
static int place(const unsigned char *img, size_t len, const struct seg *x, size_t phoff, size_t phent, size_t phnum, unsigned align,
		 unsigned need, uint64_t *cave_va, uint64_t *new_filesz, char *why, size_t wlen)
{
	uint64_t end_va = x->vaddr + x->filesz, page_va = (end_va + PAGE - 1) & ~(uint64_t)(PAGE - 1), start = (end_va + align - 1) / align * align;
	size_t cave = (size_t)(x->off + (start - x->vaddr)), page_off = (size_t)(x->off + (page_va - x->vaddr));
	struct seg p;

	if (x->memsz != x->filesz || (x->off - x->vaddr) % PAGE)
		REFUSE("rx-segment-shape:memsz %#llx, filesz %#llx, offset %#llx, vaddr %#llx", (unsigned long long)x->memsz,
		       (unsigned long long)x->filesz, (unsigned long long)x->off, (unsigned long long)x->vaddr);
	if (start + need > page_va || page_off > len)
		REFUSE("cave-size:%llu bytes of padding in the segment's last page, %u needed",
		       (unsigned long long)(page_va > start ? page_va - start : 0), need);
	for (unsigned i = 0; i < need; i++)
		if (img[cave + i])
			REFUSE("cave-not-empty");
	for (size_t i = 0; i < phnum; i++) {
		seg_read(img, phoff + i * phent, &p);
		if (p.type == PT_LOAD && p.at != x->at &&
		    ((p.vaddr < page_va && p.vaddr + p.memsz > end_va) || (p.off < page_off && p.off + p.filesz > x->off + x->filesz)))
			REFUSE("rx-segment-shape:another PT_LOAD starts inside the page the segment would take");
	}
	*cave_va = start;
	*new_filesz = page_va - x->vaddr;
	return 0;
}

/* A site found already patched: its bytes are both old and new. */
static int patched(const unsigned char *img, size_t site, unsigned width, struct gs_grcaps_site *s)
{
	s->state = 1;
	s->site = site;
	s->width = width;
	memcpy(s->old_bytes, img + site, width);
	memcpy(s->new_bytes, img + site, width);
	return 0;
}

int gs_grcaps_locate(const unsigned char *img, size_t len, struct gs_grcaps_site *s, char *why, size_t wlen)
{
	size_t at[6], lat[6], hits = 0, lhits = 0, site, size, phoff, phent, phnum;
	unsigned char vload[8], vstore[7], vclear[7];
	struct seg x = { 0 }, p;
	uint64_t site_va, target = 0, cave_va, new_filesz;
	int found = 0, vec;

	memset(s, 0, sizeof(*s));
	if (len < 0x40 || memcmp(img, "\x7f" "ELF", 4) != 0 || img[4] != 2 || img[5] != 1 || get_le(img + 0x12, 2) != 0x3e)
		REFUSE("not-elf-x86_64");
	phoff = (size_t)get_le(img + 0x20, 8);
	phent = (size_t)get_le(img + 0x36, 2);
	phnum = (size_t)get_le(img + 0x38, 2);
	if (phent < 0x38 || phoff > len || phnum > (len - phoff) / phent)
		REFUSE("rx-segment-shape:no usable program header table");

	/*
	 * Two code shapes of the one write, chosen by what the file holds. The call shape: the function head, exactly once, ends in the
	 * call of the 23-byte copy. The vector shape: the copy is inlined, and the one 16-byte store that carries caps byte 1 follows the
	 * load of the cache, exactly once each (the displacements are those of the builds known to inline it). An unrelated loop in the
	 * call-shape builds holds the displacement of the call shape's destination; neither shape looks at it.
	 */
	hits = find_all(img, len, origin_sig, sizeof(origin_sig), at, 6);
	vec = hits == 0;
	if (vec) {
		for (size_t k = 0; k < sizeof(vec_shapes) / sizeof(vec_shapes[0]) && !lhits; k++) {
			vec_bytes(&vec_shapes[k], vload, vstore, vclear);
			lhits = find_all(img, len, vload, sizeof(vload), lat, 6);
		}
		if (lhits)
			hits = find_all(img, len, vstore, sizeof(vstore), at, 6);
		if (lhits == 1) {
			/* Patched already: a jump and a nop near the load, to a trampoline that starts with the store (which now matches there too). */
			for (size_t i = lat[0]; i + 7 <= len && i < lat[0] + VEC_WINDOW; i++)
				if (img[i] == 0xe9 && img[i + 5] == 0x66 && img[i + 6] == 0x90) {
					size_t t = i + 5 + (size_t)(int64_t)(int32_t)get_le(img + i + 1, 4);

					if (t + sizeof(vstore) <= len && memcmp(img + t, vstore, sizeof(vstore)) == 0)
						return patched(img, i, 7, s);
				}
		}
	}
	if (hits == 0)
		REFUSE("sig-absent:origin");
	if (hits > 1)
		return ambiguous(vec ? "origin-vector" : "origin", hits, at, 6, why, wlen);
	if (vec) {
		if (lhits != 1 || lat[0] >= at[0] || at[0] - lat[0] > VEC_WINDOW)
			REFUSE("sig-mislocated:origin-vector (%zu loads, none once just before the store)", lhits);
		site = at[0];
		size = sizeof(vstore);
	} else {
		site = at[0] + sizeof(origin_sig) - 1;
		size = 5;
	}

	/* The executable segment that holds the site. */
	for (size_t i = 0; i < phnum; i++) {
		seg_read(img, phoff + i * phent, &p);
		if (p.type == PT_LOAD && p.off <= site && site + size <= p.off + p.filesz && p.filesz <= len - p.off) {
			x = p;
			found = 1;
		}
	}
	if (!found || !(x.flags & PF_X) || (x.flags & PF_W))
		REFUSE("rx-segment-shape:the site is not in an executable, read-only PT_LOAD");
	site_va = x.vaddr + (site - x.off);
	s->site = site;
	s->width = (unsigned)size;
	s->phdr = x.at;
	memcpy(s->old_bytes, img + site, size);

	if (!vec) {
		int32_t rel = (int32_t)get_le(img + site + 1, 4);

		target = site_va + 5 + (uint64_t)(int64_t)rel;
		if (target < x.vaddr || target + CALL_TRAMP_LEN > x.vaddr + x.filesz)
			REFUSE("call-target:%#llx is outside the segment", (unsigned long long)target);
		{
			const unsigned char *t = img + x.off + (target - x.vaddr);

			if (t[0] == 0x57 && t[1] == 0xe8 && memcmp(t + 6, tramp_tail, sizeof(tramp_tail)) == 0)
				return patched(img, site, 5, s);
		}
		if (place(img, len, &x, phoff, phent, phnum, 1, CALL_TRAMP_LEN, &cave_va, &new_filesz, why, wlen))
			return -1;
		/* push rdi ; call helper ; pop rdi ; andb $0xfb,1(%rdi) ; ret, reached by a call where the helper's was */
		s->cave_len = CALL_TRAMP_LEN;
		s->cave_bytes[0] = 0x57;
		s->cave_bytes[1] = 0xe8;
		put_le(s->cave_bytes + 2, (uint32_t)(target - (cave_va + 6)), 4);
		memcpy(s->cave_bytes + 6, tramp_tail, sizeof(tramp_tail));
		s->new_bytes[0] = 0xe8;
		put_le(s->new_bytes + 1, (uint32_t)(cave_va - (site_va + 5)), 4);
	} else {
		if (place(img, len, &x, phoff, phent, phnum, 16, VEC_TRAMP_LEN, &cave_va, &new_filesz, why, wlen))
			return -1;
		/* the store ; andb $0xfb,disp+1(%rdi) (caps byte 1, bit 2) ; jmp back, reached by a jump and a nop where the store was */
		s->cave_len = VEC_TRAMP_LEN;
		memcpy(s->cave_bytes, vstore, sizeof(vstore));
		memcpy(s->cave_bytes + sizeof(vstore), vclear, sizeof(vclear));
		s->cave_bytes[14] = 0xe9;
		put_le(s->cave_bytes + 15, (uint32_t)(site_va + 7 - (cave_va + 19)), 4);
		s->new_bytes[0] = 0xe9;
		put_le(s->new_bytes + 1, (uint32_t)(cave_va - (site_va + 5)), 4);
		s->new_bytes[5] = 0x66;
		s->new_bytes[6] = 0x90;
	}
	s->cave = (size_t)(x.off + (cave_va - x.vaddr));
	s->filesz = new_filesz;
	return 0;
}

void gs_grcaps_write(unsigned char *img, const struct gs_grcaps_site *s)
{
	memcpy(img + s->cave, s->cave_bytes, s->cave_len);
	memcpy(img + s->site, s->new_bytes, s->width);
	put_le(img + s->phdr + 0x20, s->filesz, 8); /* p_filesz */
	put_le(img + s->phdr + 0x28, s->filesz, 8); /* p_memsz */
}
