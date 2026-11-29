/* SPDX-License-Identifier: MIT */
/* The byte revisions of the NVIDIA host object and plugin. Every site is found by its code in the
 * file in hand (the locators below); no version, digest or offset of a build is recorded. */
#include "ada.h"
#include "elf_reader.h"
#include "grcaps.h"
#include "insn_find.h"
#include "patch.h"
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static const struct gs_ada_revision revisions[] = {
	{"module-gate", "nvidia host kernel object (proprietary, CPU-side mode); the probe gate refuses a host the driver does not support: the branch after its test is replaced by two NOPs"},
	{"vf-count", "nvidia host kernel object; the SR-IOV total VF count the driver reads from the device is replaced by 4"},
	{"ada-placement", "nvidia host kernel object; homogeneousPlacementSupported is stored as 0 instead of 1, so an Ada VM takes one contiguous free piece of video memory when it starts; applied only when a selected Ada card has host use (host display or host CUDA)"},
	/* Not in the chain (CHAIN_COUNT): admitted by name, for a selected Ada card. */
	{"ada-slot", "nvidia host kernel object; the branch that takes a GSP host to the GSP guest framebuffer formula becomes a jump, and the heap term of that formula (gspHeapSize) becomes seven NOPs, so a CPU-side host sizes each Ada VM's slot as its share of the framebuffer less the host reservation, at most the type's framebuffer; both sites are written together; applied only when an Ada card is selected"},
	/* Not in the chain: admitted by name, for a selected Blackwell card. */
	{"blackwell-vf-count-1", "nvidia host kernel object; the first of two Blackwell functions that cache the SR-IOV total VF count has its read replaced by the configured VF count (16 at most); applied only when a Blackwell card is selected"},
	{"blackwell-vf-count-2", "nvidia host kernel object; the second of two Blackwell functions that cache the SR-IOV total VF count has its read replaced by the configured VF count (16 at most); applied only when a Blackwell card is selected"},
	/* Not in the chain: admitted by name, for the scaled type table. */
	{"type-table-accept", "nvidia host kernel object; the test of the status returned by the type-table check becomes xor %eax,%eax, so nvidia-vgpud accepts the scaled VF counts; applied on every build"},
	/* Not in the chain: admitted by name, for a host display GPU that is an Ada or Ampere card. */
	{"display-idx39", "nvidia host kernel object; on a vGPU host NVIDIA's driver sets one display-engine register bit that a host without vGPU clears, and with it set an Ada card's display never starts: the call to the vGPU-host check in that routine becomes xor %eax,%eax (and its relocation R_X86_64_NONE), so the bit keeps the state of a host without vGPU; applied only when the host display GPU is an Ada or Ampere card"},
	/* Not in the chain: admitted by name; the driver step applies it on every plugin copy. */
	{"plugin-gr-caps", "NVIDIA vGPU plugin shared library; bit 2 of byte 1 of the GR caps table the plugin sends a VF's guest is cleared, so guest OpenGL programs no longer pause for about 300 ms at a time: one call (or store) is redirected to a 12-byte (or 19-byte) trampoline in the zero padding after the code segment, which then takes that padding in; the only plugin row"}
};
#define CHAIN_COUNT 3
#define REVISION_COUNT (sizeof(revisions) / sizeof(revisions[0]))

static int fail(char *e, size_t n, const char *fmt, ...) __attribute__((format(printf, 3, 4)));

static int fail(char *e, size_t n, const char *fmt, ...)
{
	va_list ap;

	if (e && n) {
		va_start(ap, fmt);
		vsnprintf(e, n, fmt, ap);
		va_end(ap);
	}
	return -1;
}

size_t gs_ada_revision_count(void)
{
	return REVISION_COUNT;
}

const struct gs_ada_revision *gs_ada_revision_at(size_t index)
{
	return index < REVISION_COUNT ? &revisions[index] : NULL;
}

/* ------------------------------------------------------------------ row sites
 *
 * Each locator follows the measured shapes of its row. They use file bytes only, and the
 * reported site is always a file offset. Each locator must find exactly one site and re-derive
 * its operands from the matched code, or refuse. */

struct plugin_site {
	size_t site;              /* file offset of the first changed byte */
	int state;                /* 0 = stock, 1 = already patched */
	unsigned width;           /* bytes the edit writes */
	const char *function;     /* containing symbol, NULL when the row has no symbol anchor */
	size_t function_offset;   /* site relative to that symbol */
	unsigned char old_bytes[16];
	unsigned char new_bytes[16];
	unsigned vf_count;        /* blackwell-vf-count-N: the VF count loaded (found when patched) */
	size_t site2;             /* ada-slot: file offset of its second site, the heap term (SLOT_HEAP_WIDTH bytes) */
	size_t rela_entry;        /* display-idx39: file offset of the Elf64_Rela of its call */
};

/* ABSENT: the row has no locator for this input. NOTFOUND: the row's window is not in .text. It
 * refuses a forward step when no row is located or a later row is; it never refuses the rows
 * before it in the chain, since another build may hold other code there. */
enum { GS_ADA_ABSENT = 1, GS_ADA_NOTFOUND = 2 };

static int32_t get_i32(const unsigned char *p)
{
	uint32_t v = (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;

	return (int32_t)v;
}

static void put_i32(unsigned char *p, int32_t v)
{
	uint32_t u = (uint32_t)v;

	p[0] = (unsigned char)u;
	p[1] = (unsigned char)(u >> 8);
	p[2] = (unsigned char)(u >> 16);
	p[3] = (unsigned char)(u >> 24);
}

/* ----------------------------------------------------------- object locators
 *
 * Structural locators for the two host-object rows, following the measured shapes
 * in RE-GATE-VF-LOCATORS.md. Both need the relocatable object's symbol table and
 * .rela.text: the gate's call target is a relocation name, and the VF reader's
 * capability reads must be shown to be real calls. All sites are reported as file
 * offsets; .text addresses are sh_addr + index (0 in an ET_REL object). */

#define GATE_STRING "vGPU host system is not supported by"

struct obj_ctx {
	const struct gs_elf *e;
	const unsigned char *text;
	size_t tn;
	size_t toff;
	size_t text_index;
};

/* Innermost STT_FUNC in .text containing off: 1 found, 0 none, -1 malformed. */
static int containing(const struct obj_ctx *c, uint64_t off, struct gs_elf_sym *out)
{
	struct gs_elf_sym s, best;
	size_t i;
	int found = 0;

	for (i = 1; i < c->e->nsyms; i++) {
		if (gs_elf_symbol(c->e, i, &s, NULL, 0))
			return -1;
		if (s.type != STT_FUNC || s.shndx != c->text_index || s.size == 0)
			continue;
		if (s.value <= off && off < s.value + s.size && (!found || s.value > best.value)) {
			best = s;
			found = 1;
		}
	}
	if (found)
		*out = best;
	return found;
}

static int find_named(const struct obj_ctx *c, const char *name, struct gs_elf_sym *out)
{
	struct gs_elf_sym s;
	size_t i;

	for (i = 1; i < c->e->nsyms; i++) {
		if (gs_elf_symbol(c->e, i, &s, NULL, 0))
			return -1;
		if (s.type == STT_FUNC && s.shndx == c->text_index && !strcmp(s.name, name)) {
			*out = s;
			return 1;
		}
	}
	return 0;
}

static int64_t sign8(unsigned char b)
{
	return b > 0x7f ? (int64_t)b - 0x100 : (int64_t)b;
}

/* True when the relocation names a string in .rodata that contains needle. */
static int reloc_string_is(const struct obj_ctx *c, const struct gs_elf_rela *rel, const char *needle)
{
	Elf64_Shdr ro;
	struct gs_elf_sym s;
	size_t ro_index, i;
	uint64_t off;
	const unsigned char *p;

	if (gs_elf_section_by_name(c->e, ".rodata", &ro_index, &ro, NULL, 0) || ro.sh_type != SHT_PROGBITS)
		return 0;
	if (rel->sym == 0 || gs_elf_symbol(c->e, rel->sym, &s, NULL, 0) || s.shndx != ro_index)
		return 0;
	off = (uint64_t)((int64_t)(s.type == STT_SECTION ? 0 : s.value) + rel->addend);
	if (off >= ro.sh_size)
		return 0;
	p = c->e->data + ro.sh_offset + off;
	for (i = 0; off + i < ro.sh_size; i++)
		if (p[i] == 0)
			break;
	if (off + i >= ro.sh_size)
		return 0;
	return strstr((const char *)p, needle) != NULL;
}

/* PC32 relocation offsets in [lo, hi): 0 ok, -1 malformed or more than cap. */
static int reloc_offsets(const struct obj_ctx *c, uint64_t lo, uint64_t hi, uint64_t *out, size_t cap, size_t *count)
{
	struct gs_elf_rela_iter it;
	struct gs_elf_rela rel;
	size_t n = 0;
	int rc;

	gs_elf_rela_begin(&it, c->text_index);
	while ((rc = gs_elf_rela_next(c->e, &it, &rel, NULL, 0)) > 0) {
		if (rel.type != R_X86_64_PC32 || rel.offset < lo || rel.offset >= hi)
			continue;
		if (n >= cap)
			return -1;
		out[n++] = rel.offset;
	}
	if (rc < 0)
		return -1;
	*count = n;
	return 0;
}

/* First `e8 rel32` whose displacement carries a PC32 relocation in [pos, pos+limit). */
static size_t call_after(const struct obj_ctx *c, size_t pos, size_t limit)
{
	uint64_t offsets[0x40];
	size_t n = 0, i, k;
	uint64_t hi = pos + limit;

	if (hi > c->tn)
		hi = c->tn;
	if (reloc_offsets(c, pos + 1, hi + 1, offsets, sizeof(offsets) / sizeof(offsets[0]), &n))
		return SIZE_MAX;
	for (i = pos; i < hi && i + 5 <= c->tn; i++)
		if (c->text[i] == 0xe8)
			for (k = 0; k < n; k++)
				if (offsets[k] == i + 1)
					return i;
	return SIZE_MAX;
}

/* First occurrence of needle in [from, to). */
static size_t find_in(const struct obj_ctx *c, size_t from, size_t to, const unsigned char *needle, size_t len)
{
	size_t i;

	if (to > c->tn)
		to = c->tn;
	for (i = from; i + len <= to; i++)
		if (!memcmp(c->text + i, needle, len))
			return i;
	return SIZE_MAX;
}

static int obj_open(const unsigned char *data, size_t size, struct gs_elf *e, struct obj_ctx *c, char *err, size_t errlen)
{
	Elf64_Shdr sh;
	size_t index;

	if (gs_elf_open(data, size, e, err, errlen))
		return -1;
	if (gs_elf_section_by_name(e, ".text", &index, &sh, NULL, 0) || sh.sh_type != SHT_PROGBITS ||
	    !(sh.sh_flags & SHF_EXECINSTR) || sh.sh_size < 0x20)
		return fail(err, errlen, "text: .text section missing or not executable");
	c->e = e;
	c->text = e->data + sh.sh_offset;
	c->tn = sh.sh_size;
	c->toff = sh.sh_offset;
	c->text_index = index;
	if (!e->symtab)
		return fail(err, errlen, "symtab: .symtab/.strtab missing; the locator needs symbol and relocation names");
	if (gs_elf_section_by_name(e, ".rela.text", NULL, NULL, NULL, 0))
		return fail(err, errlen, "relocations: .rela.text missing or empty; instruction relocations are required");
	return 0;
}

static int target_seen(const char **targets, size_t n, const char *name)
{
	size_t i;

	for (i = 0; i < n; i++)
		if (!strcmp(targets[i], name))
			return 1;
	return 0;
}

static int locate_gate(const struct obj_ctx *c, struct plugin_site *out, char *err, size_t errlen)
{
	struct gs_elf_sym scope, owner;
	struct gs_elf_rela_iter it;
	struct gs_elf_rela rel;
	const char *targets[64];
	size_t ntargets = 0, calls[256], nscoped = 0, all_calls = 0, refs[64], nrefs = 0;
	size_t i, k, at, site = 0, nsites = 0;
	uint64_t lo = 0, hi = c->tn;
	int rc, scoped = find_named(c, "rm_is_supported_device", &scope), state = 0;

	if (scoped < 0)
		return fail(err, errlen, "symtab: malformed symbol table");
	if (scoped) {
		lo = scope.value;
		hi = scope.value + scope.size;
	}

	/* Every relocation that reaches os_is_vgx_hyper: the direct symbol and the
	 * 9-byte `endbr64; jmp` thunks that are called instead of it. */
	gs_elf_rela_begin(&it, c->text_index);
	while ((rc = gs_elf_rela_next(c->e, &it, &rel, NULL, 0)) > 0) {
		if (rel.type != R_X86_64_PC32 || strcmp(rel.sym_name, "os_is_vgx_hyper") != 0 || rel.offset == 0)
			continue;
		if (!target_seen(targets, ntargets, "os_is_vgx_hyper")) {
			if (ntargets >= sizeof(targets) / sizeof(targets[0]))
				return fail(err, errlen, "vgx-thunk: too many distinct call targets");
			targets[ntargets++] = "os_is_vgx_hyper";
		}
		if (containing(c, rel.offset - 1, &owner) != 1)
			continue;
		if (owner.size != 9 || rel.offset != owner.value + 5 ||
		    memcmp(c->text + owner.value, "\xf3\x0f\x1e\xfa\xe9", 5) != 0)
			continue;
		if (!target_seen(targets, ntargets, owner.name)) {
			if (ntargets >= sizeof(targets) / sizeof(targets[0]))
				return fail(err, errlen, "vgx-thunk: too many distinct call targets");
			targets[ntargets++] = owner.name;
		}
	}
	if (rc < 0)
		return fail(err, errlen, "relocations: malformed relocation table");
	if (ntargets == 0)
		return fail(err, errlen, "vgx-thunk: no function reaches os_is_vgx_hyper (neither a 9-byte "
					 "endbr64;jmp thunk nor a direct call)");

	/* Call sites of those targets inside the scope. */
	gs_elf_rela_begin(&it, c->text_index);
	while ((rc = gs_elf_rela_next(c->e, &it, &rel, NULL, 0)) > 0) {
		if (rel.type != R_X86_64_PC32 || rel.offset == 0)
			continue;
		for (k = 0; k < ntargets; k++)
			if (!strcmp(targets[k], rel.sym_name))
				break;
		if (k == ntargets)
			continue;
		at = (size_t)rel.offset - 1;
		if (at + 9 > c->tn || c->text[at] != 0xe8)
			continue;
		all_calls++;
		if (at < lo || at >= hi)
			continue;
		if (nscoped >= sizeof(calls) / sizeof(calls[0]))
			return fail(err, errlen, "vgx-call: too many call sites in scope");
		calls[nscoped++] = at;
	}
	if (rc < 0)
		return fail(err, errlen, "relocations: malformed relocation table");
	if (nscoped == 0)
		return fail(err, errlen, "vgx-call: %s does not call os_is_vgx_hyper (%zu call sites exist "
					 "elsewhere in .text)", scoped ? scope.name : ".text", all_calls);

	for (i = 0; i < nscoped; i++)
		if (calls[i] + 9 <= c->tn && c->text[calls[i] + 5] == 0x84 && c->text[calls[i] + 6] == 0xc0)
			break;
	if (i == nscoped)
		return fail(err, errlen, "test-al: the call to os_is_vgx_hyper at .text 0x%zx is not followed "
					 "by `84 c0` (test al,al)", calls[0] + 5);
	for (i = 0; i < nscoped; i++)
		if (calls[i] + 9 <= c->tn && c->text[calls[i] + 5] == 0x84 && c->text[calls[i] + 6] == 0xc0 &&
		    (c->text[calls[i] + 7] == 0x75 ||
		     (c->text[calls[i] + 7] == 0x90 && c->text[calls[i] + 8] == 0x90)))
			break;
	if (i == nscoped)
		return fail(err, errlen, "branch: after `test al,al` expected `75 xx` (jne rel8) or its 2-byte "
					 "NOP form");

	/* The refusal block: R_X86_64_32S references to the rodata sentence. */
	gs_elf_rela_begin(&it, c->text_index);
	while ((rc = gs_elf_rela_next(c->e, &it, &rel, NULL, 0)) > 0) {
		if (rel.type != R_X86_64_32S || !reloc_string_is(c, &rel, GATE_STRING))
			continue;
		if (nrefs >= sizeof(refs) / sizeof(refs[0]))
			return fail(err, errlen, "reject-block: too many references to the rejection string");
		refs[nrefs++] = (size_t)rel.offset;
	}
	if (rc < 0)
		return fail(err, errlen, "relocations: malformed relocation table");

	for (i = 0; i < nscoped; i++) {
		int ok = 0;

		if (calls[i] + 9 > c->tn || c->text[calls[i] + 5] != 0x84 || c->text[calls[i] + 6] != 0xc0)
			continue;
		if (c->text[calls[i] + 7] == 0x75) {
			int64_t tgt = (int64_t)calls[i] + 9 + sign8(c->text[calls[i] + 8]);

			if (tgt <= (int64_t)(calls[i] + 9) || tgt > (int64_t)hi)
				continue;
			for (k = 0; k < nrefs; k++)
				if ((int64_t)refs[k] >= tgt && (int64_t)refs[k] <= tgt + 0x60)
					ok = 1;
		} else if (c->text[calls[i] + 8] == 0x90) {
			/* The branch is NOPed: the refusal block must still be the only
			 * reference to the sentence in the scope, and lie after the site. */
			size_t in_scope = 0, only = SIZE_MAX;

			for (k = 0; k < nrefs; k++)
				if (refs[k] >= lo && refs[k] < hi) {
					in_scope++;
					only = refs[k];
				}
			ok = in_scope == 1 && only > calls[i];
		}
		if (!ok)
			continue;
		if (nsites == 0) {
			site = calls[i];
			state = c->text[site + 7] == 0x75 ? 0 : 1;
		}
		nsites++;
	}
	if (nsites == 0)
		return fail(err, errlen, "reject-block: the branch at .text 0x%zx does not reach an "
					 "R_X86_64_32S reference to the rodata string '%s' within 0x60 bytes",
			    calls[0] + 7, GATE_STRING);
	if (nsites > 1)
		return fail(err, errlen, "unique: %zu gate candidates in %s (want 1)", nsites,
			    scoped ? scope.name : ".text");

	out->site = c->toff + site + 7;
	out->state = state;
	out->width = 2;
	memcpy(out->old_bytes, c->text + site + 7, 2);
	memcpy(out->new_bytes, "\x90\x90", 2);
	if (containing(c, site, &owner) == 1) {
		out->function = owner.name;
		out->function_offset = site + 7 - owner.value;
	} else if (scoped) {
		out->function = scope.name;
		out->function_offset = site + 7 - scope.value;
	} else {
		out->function = NULL;
		out->function_offset = 0;
	}
	return 0;
}

static int locate_vf(const struct obj_ctx *c, struct plugin_site *out, char *err, size_t errlen)
{
	static const unsigned char hdr3[5] = { 0xbe, 0xd8, 0x0b, 0x00, 0x00 };
	static const unsigned char hdr5[5] = { 0xbe, 0xe0, 0x0b, 0x00, 0x00 };
	static const unsigned char bars[5][5] = {
		{ 0xbe, 0xf0, 0x0b, 0x00, 0x00 }, { 0xbe, 0xf4, 0x0b, 0x00, 0x00 }, { 0xbe, 0xf8, 0x0b, 0x00, 0x00 },
		{ 0xbe, 0xfc, 0x0b, 0x00, 0x00 }, { 0xbe, 0x00, 0x0c, 0x00, 0x00 },
	};
	static const unsigned char stock[4] = { 0x0f, 0xb7, 0x45, 0x06 };
	static const unsigned char patched[4] = { 0x31, 0xc0, 0xb0, 0x04 };
	struct gs_elf_sym owner;
	size_t p, stage_call = 0, stage_load = 0, stage_hdr5 = 0, stage_store = 0;
	size_t nsites = 0, site = 0;
	int state = 0;

	for (p = 0; p + 5 <= c->tn; p++) {
		size_t call, i, at = SIZE_MAX, p5, store, q, pos;
		int load_state = 0, bar_ok = 1;

		if (memcmp(c->text + p, hdr3, 5) != 0)
			continue;
		call = call_after(c, p + 5, 0x30);
		if (call == SIZE_MAX)
			continue;
		stage_call++;
		for (i = call + 5; i + 4 <= call + 5 + 0x20 && i + 4 <= c->tn; i++)
			if (memcmp(c->text + i, stock, 4) == 0 || memcmp(c->text + i, patched, 4) == 0) {
				at = i;
				load_state = memcmp(c->text + i, stock, 4) != 0;
				break;
			}
		if (at == SIZE_MAX)
			continue;
		stage_load++;
		p5 = find_in(c, at, at + 0x11, hdr5, 5);
		if (p5 == SIZE_MAX)
			continue;
		stage_hdr5++;
		store = SIZE_MAX;
		for (i = at + 4; i < at + 4 + 0x14 && i + 6 <= c->tn; i++)
			if (c->text[i] == 0x89 && (c->text[i + 1] & 0xc0) == 0x80 && (c->text[i + 1] & 0x38) == 0 &&
			    (c->text[i + 1] & 0x07) != 4) {
				store = i;
				break;
			}
		if (store == SIZE_MAX || store < at + 4 || store > p5 + 0x18)
			continue;
		stage_store++;
		pos = p5;
		for (i = 0; i < sizeof(bars) / sizeof(bars[0]); i++) {
			q = find_in(c, pos, at + 0x181, bars[i], 5);
			if (q == SIZE_MAX || call_after(c, q + 5, 0x30) == SIZE_MAX) {
				bar_ok = 0;
				break;
			}
			pos = q;
		}
		if (!bar_ok)
			continue;
		if (nsites == 0) {
			site = at;
			state = load_state;
		}
		nsites++;
	}
	if (nsites == 0) {
		if (stage_call == 0)
			return fail(err, errlen, "hdr3-call: no call within 0x30 bytes after a `mov $0xbd8,%%esi` "
						 "HDR3 read");
		if (stage_load == 0)
			return fail(err, errlen, "totalvfs-load: no TotalVFs load `0f b7 45 06` (movzwl 0x6(%%rbp),"
						 "%%eax) or its 4-byte patched form between the HDR3 read and the "
						 "HDR5 0xbe0 read");
		if (stage_hdr5 == 0)
			return fail(err, errlen, "hdr5-read: no `mov $0xbe0,%%esi` HDR5 read within 0x10 bytes after "
						 "the TotalVFs load");
		if (stage_store == 0)
			return fail(err, errlen, "store: no 32-bit store of eax (`89 /0` with mod=10) between the "
						 "TotalVFs load and 0x18 bytes after the HDR5 read");
		return fail(err, errlen, "bar-window: the HDR9..HDR13 VF BAR read sequence was not found in order "
					 "within 0x180 bytes of the load");
	}
	if (nsites > 1)
		return fail(err, errlen, "unique: %zu VF-count candidates in .text (want 1)", nsites);

	out->site = c->toff + site;
	out->state = state;
	out->width = 4;
	memcpy(out->old_bytes, c->text + site, 4);
	memcpy(out->new_bytes, "\x31\xc0\xb0\x04", 4);
	if (containing(c, site, &owner) == 1) {
		out->function = owner.name;
		out->function_offset = site - owner.value;
	} else {
		out->function = NULL;
		out->function_offset = 0;
	}
	return 0;
}

/* The code window of the ada-placement row, searched in all of .text in its stock form (imm 1) and its
 * patched form (imm 0):
 *   imul $0x134f58,<disp8>(%rbp),%rax; mov 0x0(%rbp),%R; movb $imm,0x134c3a(%R,%rax,1); jmp <rel32>
 * The two struct constants are the layout of the placement table. What a build moves is masked: the
 * displacement of the first operand, the register R (it must be the one that was loaded) and the jump. */
#define PLACEMENT_IMM 19
#define PLACEMENT_LEN 25
static const unsigned char placement_code[PLACEMENT_LEN] = {
	0x48, 0x69, 0x45, 0x00, 0x58, 0x4f, 0x13, 0x00, 0x48, 0x8b, 0x45, 0x00, 0xc6, 0x84, 0x00, 0x3a,
	0x4c, 0x13, 0x00, 0x00, 0xe9, 0x00, 0x00, 0x00, 0x00
};
static const unsigned char placement_mask[PLACEMENT_LEN] = {
	0xff, 0xff, 0xff, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xc7, 0xff, 0xff, 0xff, 0xf8, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00
};

/* 0 located, -1 refused, GS_ADA_NOTFOUND when the window is not in .text. The whole .text is
 * searched, so the build's function names do not matter; the containing function, when a symbol
 * holds the match, is reported as information. */
static int locate_placement(const struct gs_ada_revision *r, const struct obj_ctx *c,
			    struct plugin_site *out, char *err, size_t errlen)
{
	struct gs_insn_scope scope = { GS_INSN_SCOPE_TEXT, NULL };
	struct gs_insn_match m[2];
	unsigned char pat[2][PLACEMENT_LEN];
	size_t k;
	int rc[2];

	for (k = 0; k < 2; k++) {
		memcpy(pat[k], placement_code, PLACEMENT_LEN);
		pat[k][PLACEMENT_IMM] = k == 0 ? 1 : 0;
		rc[k] = gs_insn_find_unique(c->e, pat[k], placement_mask, PLACEMENT_LEN, &scope, &m[k], err, errlen);
		if (rc[k] == GS_INSN_ERR)
			return -1;
	}
	if (rc[0] == GS_INSN_MULTIPLE || rc[1] == GS_INSN_MULTIPLE || (rc[0] == GS_INSN_FOUND && rc[1] == GS_INSN_FOUND))
		return fail(err, errlen, "unique: %zu windows of %s in .text (want 1)", m[0].count + m[1].count,
			    r->name);
	if (rc[0] == GS_INSN_NONE && rc[1] == GS_INSN_NONE) {
		fail(err, errlen, "window: the code window of %s was not found in .text", r->name);
		return GS_ADA_NOTFOUND;
	}
	k = rc[0] == GS_INSN_FOUND ? 0 : 1;
	{
		const unsigned char *at = c->e->data + m[k].file_offset;

		/* The register the store addresses through is the one that was loaded: rsi/rdi in both (reg field vs base). */
		if (((at[10] >> 3) & 7) != (at[14] & 7))
			return fail(err, errlen, "window: the store of %s does not use the register that was loaded", r->name);
	}
	out->site = m[k].file_offset + PLACEMENT_IMM;
	out->state = (int)k;
	out->width = 1;
	out->old_bytes[0] = 1;
	out->new_bytes[0] = 0;
	out->function = m[k].func_name;
	out->function_offset = m[k].func_name ? m[k].match_offset + PLACEMENT_IMM : 0;
	return 0;
}

/* The code window of the type-table-accept row, searched in all of .text in its stock form (test %eax,%eax)
 * and its patched form (xor %eax,%eax):
 *   mov 0x28(%rbp),%rdi; mov $0x20,%edx; lea 0x30(%rbp),%rsi; call <reloc>; test %eax,%eax; jne <rel32>;
 *   mov 0x28(%rbp),%rdi; call <reloc>
 * The jump target is what a build moves and is masked. */
#define ACCEPT_SITE 18
#define ACCEPT_LEN 35
static const unsigned char accept_code[ACCEPT_LEN] = {
	0x48, 0x8b, 0x7d, 0x28, 0xba, 0x20, 0x00, 0x00, 0x00, 0x48, 0x8d, 0x75, 0x30, 0xe8, 0x00, 0x00,
	0x00, 0x00, 0x85, 0xc0, 0x0f, 0x85, 0x00, 0x00, 0x00, 0x00, 0x48, 0x8b, 0x7d, 0x28, 0xe8, 0x00,
	0x00, 0x00, 0x00
};
static const unsigned char accept_mask[ACCEPT_LEN] = {
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff
};
static const unsigned char accept_old[2] = { 0x85, 0xc0 }, accept_new[2] = { 0x31, 0xc0 };

/* 0 located, -1 refused, GS_ADA_NOTFOUND when the window is not in .text. */
static int locate_accept(const struct gs_ada_revision *r, const struct obj_ctx *c,
			 struct plugin_site *out, char *err, size_t errlen)
{
	struct gs_insn_scope scope = { GS_INSN_SCOPE_TEXT, NULL };
	struct gs_insn_match m[2];
	unsigned char pat[2][ACCEPT_LEN];
	size_t k;
	int rc[2];

	for (k = 0; k < 2; k++) {
		memcpy(pat[k], accept_code, ACCEPT_LEN);
		memcpy(pat[k] + ACCEPT_SITE, k == 0 ? accept_old : accept_new, sizeof(accept_old));
		rc[k] = gs_insn_find_unique(c->e, pat[k], accept_mask, ACCEPT_LEN, &scope, &m[k], err, errlen);
		if (rc[k] == GS_INSN_ERR)
			return -1;
	}
	if (rc[0] == GS_INSN_MULTIPLE || rc[1] == GS_INSN_MULTIPLE || (rc[0] == GS_INSN_FOUND && rc[1] == GS_INSN_FOUND))
		return fail(err, errlen, "unique: %zu windows of %s in .text (want 1)", m[0].count + m[1].count,
			    r->name);
	if (rc[0] == GS_INSN_NONE && rc[1] == GS_INSN_NONE) {
		fail(err, errlen, "window: the code window of %s was not found in .text", r->name);
		return GS_ADA_NOTFOUND;
	}
	k = rc[0] == GS_INSN_FOUND ? 0 : 1;
	out->site = m[k].file_offset + ACCEPT_SITE;
	out->state = (int)k;
	out->width = sizeof(accept_old);
	memcpy(out->old_bytes, accept_old, sizeof(accept_old));
	memcpy(out->new_bytes, accept_new, sizeof(accept_new));
	out->function = m[k].func_name;
	out->function_offset = m[k].func_name ? m[k].match_offset + ACCEPT_SITE : 0;
	return 0;
}

/* The ada-slot row has two sites, written together. The first is the branch that selects the guest framebuffer formula; its
 * code window is searched in all of .text in its stock form (jne <rel32>) and its patched form (jmp <rel32 + 1>; nop, the
 * same target), up to the per-instance reservation of the CPU-side formula:
 *   jne <rel32>; mov (%rbx),%edx; mov %r12,%rsi; mov %R,%rdi; mov 0x200(%r12),%rax; call <rel32>; mov %R,%rdi;
 *   mov %rax,%r13; call <rel32>; xor %edx,%edx; mov 0x18(%rbp),%rcx; mov 0x20(%rbp),%r10; mov 0x310(%rbx),%edi;
 *   add %r13,%rax
 * What a build moves is masked: the branch and call displacements and the register R (r14 or r15, the same in both
 * moves). The branch must lead to the GSP block (mov %R,%rdi; call; mov 0x18(%rbp),%rcx; mov 0x20(%rbp),%r10;
 * test %al,%al; je +0x50). The second site is the heap term of the GSP formula, sub 0x358(%rbx),%rax (gspHeapSize),
 * replaced by seven NOPs; it is located by the pair with the reservation term that follows it,
 * sub 0x358(%rbx),%rax; sub 0x360(%rbx),%rax (the first instruction alone is also in the GB100 builder), which must be
 * in .text exactly once in either state, at SLOT_ARM bytes from the start of the GSP block, and in the same state as
 * the branch. */
#define SLOT_WIDTH 6
#define SLOT_LEN 57
#define SLOT_REG1 13
#define SLOT_REG2 29
static const unsigned char slot_code[SLOT_LEN] = {
	0x0f, 0x85, 0x00, 0x00, 0x00, 0x00, 0x8b, 0x13, 0x4c, 0x89, 0xe6, 0x4c, 0x89, 0xf7, 0x49, 0x8b,
	0x84, 0x24, 0x00, 0x02, 0x00, 0x00, 0xe8, 0x00, 0x00, 0x00, 0x00, 0x4c, 0x89, 0xf7, 0x49, 0x89,
	0xc5, 0xe8, 0x00, 0x00, 0x00, 0x00, 0x31, 0xd2, 0x48, 0x8b, 0x4d, 0x18, 0x4c, 0x8b, 0x55, 0x20,
	0x8b, 0xbb, 0x10, 0x03, 0x00, 0x00, 0x4c, 0x01, 0xe8
};
static const unsigned char slot_mask[SLOT_LEN] = {
	0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xf7, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0xf7, 0xff, 0xff,
	0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff
};
#define SLOT_GSP_LEN 20
static const unsigned char slot_gsp[SLOT_GSP_LEN] = {
	0x4c, 0x89, 0xf7, 0xe8, 0x00, 0x00, 0x00, 0x00, 0x48, 0x8b, 0x4d, 0x18, 0x4c, 0x8b, 0x55, 0x20, 0x84, 0xc0, 0x74, 0x50
};
static const unsigned char slot_gsp_mask[SLOT_GSP_LEN] = {
	0xff, 0xff, 0xf7, 0xff, 0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff
};
#define SLOT_FORMULA_LEN 14
#define SLOT_HEAP_WIDTH 7
#define SLOT_ARM 0x9f
static const unsigned char slot_formula[2][SLOT_FORMULA_LEN] = {
	{ 0x48, 0x2b, 0x83, 0x58, 0x03, 0x00, 0x00, 0x48, 0x2b, 0x83, 0x60, 0x03, 0x00, 0x00 },
	{ 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x48, 0x2b, 0x83, 0x60, 0x03, 0x00, 0x00 }
};
static const unsigned char slot_formula_mask[SLOT_FORMULA_LEN] = {
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff
};

/* 0 located, -1 refused, GS_ADA_NOTFOUND when the window is not in .text. */
static int locate_slot(const struct gs_ada_revision *r, const struct obj_ctx *c, struct plugin_site *out,
		       char *err, size_t errlen)
{
	struct gs_insn_scope scope = { GS_INSN_SCOPE_TEXT, NULL };
	struct gs_insn_match m[2], fm[2];
	unsigned char pat[2][SLOT_LEN], mask[2][SLOT_LEN];
	const unsigned char *at;
	int64_t target;
	int32_t rel;
	size_t k, i;
	int rc[2];

	for (k = 0; k < 2; k++) {
		memcpy(pat[k], slot_code, SLOT_LEN);
		memcpy(mask[k], slot_mask, SLOT_LEN);
		if (k == 1) {
			/* jmp rel32; nop: the opcode, the masked displacement, the nop. */
			memcpy(pat[k], "\xe9\x00\x00\x00\x00\x90", SLOT_WIDTH);
			memcpy(mask[k], "\xff\x00\x00\x00\x00\xff", SLOT_WIDTH);
		}
		rc[k] = gs_insn_find_unique(c->e, pat[k], mask[k], SLOT_LEN, &scope, &m[k], err, errlen);
		if (rc[k] == GS_INSN_ERR)
			return -1;
	}
	if (rc[0] == GS_INSN_MULTIPLE || rc[1] == GS_INSN_MULTIPLE || (rc[0] == GS_INSN_FOUND && rc[1] == GS_INSN_FOUND))
		return fail(err, errlen, "unique: %zu windows of %s in .text (want 1)", m[0].count + m[1].count,
			    r->name);
	if (rc[0] == GS_INSN_NONE && rc[1] == GS_INSN_NONE) {
		fail(err, errlen, "window: the code window of %s was not found in .text", r->name);
		return GS_ADA_NOTFOUND;
	}
	k = rc[0] == GS_INSN_FOUND ? 0 : 1;
	at = c->e->data + m[k].file_offset;
	if (at[SLOT_REG1] != at[SLOT_REG2])
		return fail(err, errlen, "window: the two moves to %%rdi of %s do not use one register", r->name);
	/* Both forms reach the same target: jne at +6, jmp at +5 with the displacement one larger. */
	rel = get_i32(at + (k == 0 ? 2 : 1));
	if ((k == 0 && rel == INT32_MAX) || (k == 1 && rel == INT32_MIN))
		return fail(err, errlen, "branch: the displacement of %s cannot be rewritten", r->name);
	target = (int64_t)(m[k].file_offset - c->toff) + (k == 0 ? 6 : 5) + rel;
	if (target < 0 || (uint64_t)target > c->tn - SLOT_GSP_LEN)
		return fail(err, errlen, "branch: the branch of %s leaves .text", r->name);
	for (i = 0; i < SLOT_GSP_LEN; i++)
		if ((c->text[target + (int64_t)i] & slot_gsp_mask[i]) != (slot_gsp[i] & slot_gsp_mask[i]))
			break;
	if (i < SLOT_GSP_LEN || c->text[target + 2] != at[SLOT_REG1])
		return fail(err, errlen, "branch: the branch of %s does not lead to the GSP block", r->name);
	for (i = 0; i < 2; i++) {
		rc[i] = gs_insn_find_unique(c->e, slot_formula[i], slot_formula_mask, SLOT_FORMULA_LEN, &scope, &fm[i], err,
					    errlen);
		if (rc[i] == GS_INSN_ERR)
			return -1;
	}
	if (fm[0].count + fm[1].count != 1)
		return fail(err, errlen, "formula: %zu GSP guest framebuffer formulas for %s in .text (want 1)",
			    fm[0].count + fm[1].count, r->name);
	i = rc[0] == GS_INSN_FOUND ? 0 : 1;
	if (i != k)
		return fail(err, errlen, "state: the branch of %s is %s and its heap term is %s; the file is partly edited",
			    r->name, k ? "patched" : "stock", i ? "patched" : "stock");
	if (fm[i].file_offset - c->toff != (uint64_t)target + SLOT_ARM)
		return fail(err, errlen, "formula: the GSP guest framebuffer formula of %s is not at the GSP block + 0x%x",
			    r->name, SLOT_ARM);
	out->site2 = fm[i].file_offset;
	out->site = m[k].file_offset;
	out->state = (int)k;
	out->width = SLOT_WIDTH;
	if (k == 0) {
		memcpy(out->old_bytes, at, SLOT_WIDTH);
		memcpy(out->new_bytes, "\xe9\x00\x00\x00\x00\x90", SLOT_WIDTH);
		put_i32(out->new_bytes + 1, rel + 1);
	} else {
		memcpy(out->new_bytes, at, SLOT_WIDTH);
		memcpy(out->old_bytes, "\x0f\x85\x00\x00\x00\x00", SLOT_WIDTH);
		put_i32(out->old_bytes + 2, rel - 1);
	}
	out->function = m[k].func_name;
	out->function_offset = m[k].func_name ? m[k].match_offset : 0;
	return 0;
}

/* The display-idx39 row: the call to the vGPU-host check in one display-engine routine, searched in all of .text in its stock
 * form (call <reloc>) and its patched form (xor %eax,%eax; nop; nop; nop):
 *   mov %eax,%r13d; test %eax,%eax; jne <rel32 below 0x100>; call <reloc>; test %al,%al; je +0x18
 * The low byte of the branch displacement is what a build moves and is masked. The call's one relocation must be at the
 * displacement with addend -4, name a function in .text other than the caller, and be R_X86_64_PC32 in the stock form and
 * R_X86_64_NONE in the patched one (so the loader does not write over the patched bytes). A file with the bytes in one
 * state and the relocation in the other is refused. */
#define IDX39_CALL 11
#define IDX39_WIDTH 5
#define IDX39_LEN 20
static const unsigned char idx39_code[IDX39_LEN] = {
	0x41, 0x89, 0xc5, 0x85, 0xc0, 0x0f, 0x85, 0x00, 0x00, 0x00, 0x00, 0xe8, 0x00, 0x00, 0x00, 0x00, 0x84, 0xc0, 0x74, 0x18
};
static const unsigned char idx39_mask[IDX39_LEN] = {
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff
};
static const unsigned char idx39_old[IDX39_WIDTH] = { 0xe8, 0x00, 0x00, 0x00, 0x00 };
static const unsigned char idx39_new[IDX39_WIDTH] = { 0x31, 0xc0, 0x90, 0x90, 0x90 };

/* Bytes a relocation of this type writes; one unknown to this reader counts as 16, so that it overlaps. */
static unsigned reloc_width(uint32_t type)
{
	switch (type) {
	case R_X86_64_NONE:
		return 0;
	case R_X86_64_8:
	case R_X86_64_PC8:
		return 1;
	case R_X86_64_16:
	case R_X86_64_PC16:
		return 2;
	case R_X86_64_PC32:
	case R_X86_64_32:
	case R_X86_64_32S:
	case R_X86_64_PLT32:
	case R_X86_64_GOTPCREL:
		return 4;
	case R_X86_64_64:
	case R_X86_64_PC64:
		return 8;
	default:
		return 16;
	}
}

/* 0 located, -1 refused, GS_ADA_NOTFOUND when the window is not in .text. */
static int locate_idx39(const struct gs_ada_revision *r, const struct obj_ctx *c, struct plugin_site *out,
			char *err, size_t errlen)
{
	struct gs_insn_scope scope = { GS_INSN_SCOPE_TEXT, NULL };
	struct gs_insn_match m[2];
	struct gs_elf_rela_iter it;
	struct gs_elf_rela rel, chosen = { 0 };
	struct gs_elf_sym caller, stub;
	unsigned char pat[2][IDX39_LEN];
	Elf64_Shdr sh;
	uint64_t call;
	size_t k, overlaps = 0;
	int rc[2], more;

	for (k = 0; k < 2; k++) {
		memcpy(pat[k], idx39_code, IDX39_LEN);
		memcpy(pat[k] + IDX39_CALL, k == 0 ? idx39_old : idx39_new, IDX39_WIDTH);
		rc[k] = gs_insn_find_unique(c->e, pat[k], idx39_mask, IDX39_LEN, &scope, &m[k], err, errlen);
		if (rc[k] == GS_INSN_ERR)
			return -1;
	}
	if (rc[0] == GS_INSN_MULTIPLE || rc[1] == GS_INSN_MULTIPLE || (rc[0] == GS_INSN_FOUND && rc[1] == GS_INSN_FOUND))
		return fail(err, errlen, "unique: %zu windows of %s in .text (want 1)", m[0].count + m[1].count, r->name);
	if (rc[0] == GS_INSN_NONE && rc[1] == GS_INSN_NONE) {
		fail(err, errlen, "window: the code window of %s was not found in .text", r->name);
		return GS_ADA_NOTFOUND;
	}
	k = rc[0] == GS_INSN_FOUND ? 0 : 1;
	call = m[k].file_offset - c->toff + IDX39_CALL;
	if (containing(c, call, &caller) != 1)
		return fail(err, errlen, "caller: the call of %s is not inside a function", r->name);
	gs_elf_rela_begin(&it, c->text_index);
	while ((more = gs_elf_rela_next(c->e, &it, &rel, NULL, 0)) > 0) {
		unsigned w = reloc_width(rel.type);

		/* NONE counts only as the call's own relocation in the patched form. */
		if (!w && k == 1 && rel.offset == call + 1 && rel.addend == -4)
			w = 4;
		if (w && rel.offset < call + IDX39_WIDTH && (rel.offset >= call || call - rel.offset < w)) {
			chosen = rel;
			overlaps++;
		}
	}
	if (more < 0)
		return fail(err, errlen, "relocations: the relocation table of .text is malformed");
	if (overlaps != 1)
		return fail(err, errlen, "relocation: %zu relocations overlap the call of %s (want 1)", overlaps, r->name);
	if (chosen.offset != call + 1 || chosen.addend != -4 || chosen.type != (k == 0 ? R_X86_64_PC32 : R_X86_64_NONE))
		return fail(err, errlen, "state: the call of %s is %s and its relocation is not the %s one; the file is partly edited or "
			    "not this code", r->name, k ? "patched" : "stock", k ? "R_X86_64_NONE" : "R_X86_64_PC32");
	if (gs_elf_symbol(c->e, chosen.sym, &stub, NULL, 0) || stub.type != STT_FUNC || stub.shndx != c->text_index ||
	    stub.index == caller.index)
		return fail(err, errlen, "relocation: the call of %s does not name another function in .text", r->name);
	if (gs_elf_section(c->e, chosen.section, &sh, NULL, NULL, 0))
		return fail(err, errlen, "relocation: the relocation section of %s cannot be read", r->name);
	out->site = m[k].file_offset + IDX39_CALL;
	out->state = (int)k;
	out->width = IDX39_WIDTH;
	memcpy(out->old_bytes, idx39_old, IDX39_WIDTH);
	memcpy(out->new_bytes, idx39_new, IDX39_WIDTH);
	out->rela_entry = (size_t)sh.sh_offset + chosen.index * sizeof(Elf64_Rela);
	out->function = caller.name;
	out->function_offset = (size_t)(call - caller.value);
	return 0;
}

/* plugin-gr-caps: the locator of grcaps.c, which also finds the trampoline and the segment size the edit writes. */
static int locate_grcaps(const unsigned char *data, size_t size, struct plugin_site *out, char *err, size_t errlen)
{
	struct gs_grcaps_site g;

	if (gs_grcaps_locate(data, size, &g, err, errlen))
		return -1;
	memset(out, 0, sizeof(*out));
	out->site = g.site;
	out->state = g.state;
	out->width = g.width;
	memcpy(out->old_bytes, g.old_bytes, g.width);
	memcpy(out->new_bytes, g.new_bytes, g.width);
	return 0;
}

static int locate_bw(const struct gs_ada_revision *r, const struct obj_ctx *c, struct plugin_site *out,
		     char *err, size_t errlen);

/* One row's structural locator, when one has been established for it. */
static int locate(const struct gs_ada_revision *r, const unsigned char *data, size_t size,
		  struct plugin_site *out, char *err, size_t errlen)
{
	struct gs_elf e;
	Elf64_Ehdr h;

	if (strcmp(r->name, "module-gate") == 0 || strcmp(r->name, "vf-count") == 0 ||
	    strcmp(r->name, "ada-placement") == 0 || strncmp(r->name, "blackwell-vf-count-", 19) == 0 ||
	    strcmp(r->name, "type-table-accept") == 0 || strcmp(r->name, "ada-slot") == 0 ||
	    strcmp(r->name, "display-idx39") == 0) {
		struct obj_ctx ctx;

		/* Only a relocatable object can carry these sites. */
		if (size < sizeof(h))
			return GS_ADA_ABSENT;
		memcpy(&h, data, sizeof(h));
		if (memcmp(h.e_ident, ELFMAG, SELFMAG) != 0 || h.e_ident[EI_CLASS] != ELFCLASS64 ||
		    h.e_ident[EI_DATA] != ELFDATA2LSB || h.e_type != ET_REL)
			return GS_ADA_ABSENT;
		if (obj_open(data, size, &e, &ctx, err, errlen))
			return -1;
		if (strcmp(r->name, "module-gate") == 0)
			return locate_gate(&ctx, out, err, errlen);
		if (strcmp(r->name, "vf-count") == 0)
			return locate_vf(&ctx, out, err, errlen);
		if (strncmp(r->name, "blackwell-vf-count-", 19) == 0)
			return locate_bw(r, &ctx, out, err, errlen);
		if (strcmp(r->name, "type-table-accept") == 0)
			return locate_accept(r, &ctx, out, err, errlen);
		if (strcmp(r->name, "ada-slot") == 0)
			return locate_slot(r, &ctx, out, err, errlen);
		if (strcmp(r->name, "display-idx39") == 0)
			return locate_idx39(r, &ctx, out, err, errlen);
		return locate_placement(r, &ctx, out, err, errlen);
	}
	if (strcmp(r->name, "plugin-gr-caps") != 0)
		return GS_ADA_ABSENT;
	/* Only a shared object can carry this site; another container is not this row's input. */
	if (size < sizeof(h))
		return GS_ADA_ABSENT;
	memcpy(&h, data, sizeof(h));
	if (memcmp(h.e_ident, ELFMAG, SELFMAG) != 0 || h.e_ident[EI_CLASS] != ELFCLASS64 ||
	    h.e_ident[EI_DATA] != ELFDATA2LSB || h.e_type != ET_DYN)
		return GS_ADA_ABSENT;
	return locate_grcaps(data, size, out, err, errlen);
}

int gs_ada_admit_in(const struct gs_ada_revision *rows, size_t count, const unsigned char *data, size_t size,
		    int mode, struct gs_ada_found *out, char *err, size_t errlen)
{
	struct plugin_site site = { 0 };
	const struct gs_ada_revision *located = NULL, *refused = NULL, *other = NULL, *missing = NULL;
	char missing_reason[256] = { 0 }, reason[256] = { 0 }, first_reason[256] = { 0 };
	size_t i;
	int rc;

	if (!out || (!data && size) || (!rows && count))
		return fail(err, errlen, "missing data, table or result pointers");
	if (mode != GS_ADA_ANY && mode != GS_ADA_FORWARD)
		return fail(err, errlen, "unknown lookup direction");

	/* Every row's locator must be complete, and the first row in table order that is in the
	 * requested state is the one applied (the table is an ordered chain). */
	for (i = 0; i < count; i++) {
		struct plugin_site s = { 0 };

		rc = locate(&rows[i], data, size, &s, reason, sizeof(reason));
		if (rc == GS_ADA_ABSENT)
			continue;
		if (rc == GS_ADA_NOTFOUND) {
			if (!missing) {
				missing = &rows[i];
				snprintf(missing_reason, sizeof(missing_reason), "%s", reason);
			}
			continue;
		}
		if (rc) {
			if (!refused) {
				refused = &rows[i];
				snprintf(first_reason, sizeof(first_reason), "%s", reason);
			}
			continue;
		}
		if (mode == GS_ADA_ANY || s.state == 0) {
			/* ANY prefers an input-state row; among rows in the same state the first
			 * input-state row and the last output-state row are reported, which is the
			 * chain position. */
			if (!located || s.state < site.state || (s.state == 1 && site.state == 1)) {
				located = &rows[i];
				site = s;
			}
		} else if (!other) {
			other = &rows[i];
		}
	}
	if (refused)
		return fail(err, errlen, "anchor ada.%s: %s", refused->name, first_reason);
	/* A window that is missing refuses a forward step when no row is located or when the located
	 * row comes after it in the chain: the chain cannot be followed past a missing step. */
	if (missing && mode == GS_ADA_FORWARD && (!located || missing < located))
		return fail(err, errlen, "anchor ada.%s: %s", missing->name, missing_reason);
	if (located) {
		out->row = located;
		out->state = site.state;
		out->site = site.site;
		out->width = site.width;
		out->function = site.function;
		out->function_offset = site.function_offset;
		out->vf_count = site.vf_count;
		memcpy(out->old_bytes, site.old_bytes, sizeof(out->old_bytes));
		memcpy(out->new_bytes, site.new_bytes, sizeof(out->new_bytes));
		return 0;
	}
	if (other)
		return fail(err, errlen, "anchor ada.%s: already at output state", other->name);
	if (missing)
		return fail(err, errlen, "anchor ada.%s: %s", missing->name, missing_reason);
	return fail(err, errlen, "anchor ada.unknown: this file is neither a NVIDIA host object nor a vGPU plugin");
}

int gs_ada_admit(const unsigned char *data, size_t size, int mode, struct gs_ada_found *out, char *err,
		 size_t errlen)
{
	return gs_ada_admit_in(revisions, CHAIN_COUNT, data, size, mode, out, err, errlen);
}

int gs_ada_edit(struct gs_ada_found *f, unsigned char *data, size_t size, char *err, size_t errlen)
{
	if (!f || (!data && size))
		return fail(err, errlen, "missing edit or data");
	if (f->width == 0 || f->width > sizeof(f->old_bytes))
		return fail(err, errlen, "patch width is outside 1 to 16 bytes");
	if (f->site > size || size - f->site < f->width)
		return fail(err, errlen, "file is smaller than the patch site");
	if (f->state != 0)
		return fail(err, errlen, "apply requires the unpatched input; this file is already patched");
	/* plugin-gr-caps writes a trampoline and the segment size besides its site: the locator finds them again in this file. */
	if (f->row && strcmp(f->row->name, "plugin-gr-caps") == 0) {
		struct gs_grcaps_site g;

		if (gs_grcaps_locate(data, size, &g, err, errlen))
			return -1;
		if (g.state != 0 || g.site != f->site)
			return fail(err, errlen, "plugin-gr-caps: the file is not the one its site was found in");
		gs_grcaps_write(data, &g);
		f->state = 1;
		return 0;
	}
	/* ada-slot also writes its second site, the heap term: the locator finds it again in this file. */
	if (f->row && strcmp(f->row->name, "ada-slot") == 0) {
		struct plugin_site s = { 0 };

		if (locate(f->row, data, size, &s, err, errlen))
			return -1;
		if (s.state != 0 || s.site != f->site)
			return fail(err, errlen, "ada-slot: the file is not the one its site was found in");
		memset(data + s.site2, 0x90, SLOT_HEAP_WIDTH);
	}
	/* display-idx39 also turns its call's relocation into R_X86_64_NONE: the locator finds the entry again in this file. */
	if (f->row && strcmp(f->row->name, "display-idx39") == 0) {
		struct plugin_site s = { 0 };
		Elf64_Rela rela;

		if (locate(f->row, data, size, &s, err, errlen))
			return -1;
		if (s.state != 0 || s.site != f->site)
			return fail(err, errlen, "display-idx39: the file is not the one its site was found in");
		memcpy(&rela, data + s.rela_entry, sizeof(rela));
		rela.r_info = ELF64_R_INFO(ELF64_R_SYM(rela.r_info), R_X86_64_NONE);
		memcpy(data + s.rela_entry, &rela, sizeof(rela));
	}
	memcpy(data + f->site, f->new_bytes, f->width);
	f->state = 1;
	return 0;
}

/* ------------------------------------------------------- Blackwell VF-count rows
 *
 * One Blackwell function (two, one per SR-IOV capability layout, with the same code) reads the
 * capability's total-VF word and stores it as the RM's cached VF count:
 *   mov $A,%esi; call *; test %eax,%eax; jne
 *   SITE: movzwl 0x6(%rbp),%eax            <- replaced by: xor %eax,%eax; mov $N,%al
 *   lea 0x4(%rbp),%rdx; mov $A+8,%esi; mov %rbx,%rdi; mov %eax,D(%rbx); mov X(%rbx),%rax; call *;
 *   test %eax,%eax; jne; movzwl 0x4(%rbp),%eax; xor %esi,%esi; lea 3(%rbp),%rcx; lea 8(%rbp),%rdx;
 *   mov %rbx,%rdi; mov %eax,D+4(%rbx); call <reloc>
 * A is the capability's config offset and is whatever the build has, tied to the second read by
 * A+8; D and X are masked (D+4 must follow D). Nothing else is a constant of a build. The Ada VF
 * reader has the same first instruction but another continuation, and does not match. The window is
 * searched in all of .text in its stock and patched (N = 1..GS_BW_VF_MAX) forms; exactly two are
 * required and the two rows take them in ascending .text order. */
#define BW_VF_SITES 2

static int bw_match(const struct obj_ctx *c, size_t s, int *state, unsigned *vfs)
{
	static const unsigned char stock[4] = { 0x0f, 0xb7, 0x45, 0x06 };
	static const unsigned char mid[5] = { 0x48, 0x8d, 0x55, 0x04, 0xbe };
	static const unsigned char tail[17] = { 0x0f, 0xb7, 0x45, 0x04, 0x31, 0xf6, 0x48, 0x8d, 0x4d, 0x03,
						0x48, 0x8d, 0x55, 0x08, 0x48, 0x89, 0xdf };
	const unsigned char *t = c->text;
	unsigned char needle[5] = { 0xbe };
	uint32_t a, b;

	if (s < 0x30 || s + 70 > c->tn)
		return 0;
	if (memcmp(t + s, stock, 4) == 0) {
		*state = 0;
		*vfs = 0;
	} else if (t[s] == 0x31 && t[s + 1] == 0xc0 && t[s + 2] == 0xb0 && t[s + 3] >= 1 && t[s + 3] <= GS_BW_VF_MAX) {
		*state = 1;
		*vfs = t[s + 3];
	} else {
		return 0;
	}
	if (memcmp(t + s + 4, mid, 5) != 0 || memcmp(t + s + 13, "\x48\x89\xdf\x89\x83", 5) != 0 ||
	    memcmp(t + s + 22, "\x48\x8b\x83", 3) != 0 || memcmp(t + s + 34, "\x85\xc0\x0f\x85", 4) != 0 ||
	    memcmp(t + s + 42, tail, sizeof(tail)) != 0 || memcmp(t + s + 59, "\x89\x83", 2) != 0 ||
	    memcmp(t + s - 8, "\x85\xc0\x0f\x85", 4) != 0)
		return 0;
	if ((int32_t)get_i32(t + s + 61) != (int32_t)get_i32(t + s + 18) + 4)
		return 0;
	b = (uint32_t)get_i32(t + s + 9);
	a = b - 8;
	needle[1] = a & 0xff;
	needle[2] = (a >> 8) & 0xff;
	needle[3] = (a >> 16) & 0xff;
	needle[4] = (a >> 24) & 0xff;
	if (call_after(c, s - 13, 1) != s - 13 || call_after(c, s + 29, 1) != s + 29 ||
	    call_after(c, s + 65, 1) != s + 65 || find_in(c, s - 0x30, s - 13, needle, 5) == SIZE_MAX)
		return 0;
	return 1;
}

static int locate_bw(const struct gs_ada_revision *r, const struct obj_ctx *c, struct plugin_site *out,
		     char *err, size_t errlen)
{
	size_t p, n = 0, sites[BW_VF_SITES + 1], want = (size_t)(r->name[strlen(r->name) - 1] - '0'), site;
	struct gs_elf_sym owner;
	int state;
	unsigned vfs;

	for (p = 0x30; p + 70 <= c->tn; p++) {
		if (!bw_match(c, p, &state, &vfs))
			continue;
		if (n < BW_VF_SITES + 1)
			sites[n] = p;
		n++;
	}
	if (n == 0) {
		fail(err, errlen, "window: the Blackwell VF-count window (`movzwl 0x6(%%rbp),%%eax` between two "
				  "config reads 8 bytes apart, then the second read's store and call) was not found "
				  "in .text");
		return GS_ADA_NOTFOUND;
	}
	if (n != BW_VF_SITES)
		return fail(err, errlen, "unique: %zu Blackwell VF-count windows in .text (want %d)", n, BW_VF_SITES);
	site = sites[want - 1];
	(void)bw_match(c, site, &state, &vfs);
	out->site = c->toff + site;
	out->state = state;
	out->width = 4;
	out->vf_count = state ? vfs : GS_BW_VF_DEFAULT;
	memcpy(out->old_bytes, c->text + site, 4);
	memcpy(out->new_bytes, "\x31\xc0\xb0", 3);
	out->new_bytes[3] = (unsigned char)out->vf_count;
	if (state)
		memcpy(out->new_bytes, out->old_bytes, 4);
	if (containing(c, site, &owner) == 1) {
		out->function = owner.name;
		out->function_offset = site - owner.value;
	} else {
		out->function = NULL;
		out->function_offset = 0;
	}
	return 0;
}

int gs_ada_admit_row(const char *name, const unsigned char *data, size_t size, int mode, struct gs_ada_found *out,
		     char *err, size_t errlen)
{
	size_t i;

	for (i = 0; i < REVISION_COUNT; i++)
		if (name && strcmp(revisions[i].name, name) == 0)
			return gs_ada_admit_in(&revisions[i], 1, data, size, mode, out, err, errlen);
	return fail(err, errlen, "no revision named %s", name ? name : "(null)");
}

int gs_ada_set_vf_count(struct gs_ada_found *f, unsigned n, char *err, size_t errlen)
{
	if (!f || !f->row || strncmp(f->row->name, "blackwell-vf-count-", 19) != 0)
		return fail(err, errlen, "a VF count applies only to a blackwell-vf-count row");
	if (n < 1 || n > GS_BW_VF_MAX)
		return fail(err, errlen, "the VF count must be 1 to %d", GS_BW_VF_MAX);
	if (f->state != 0)
		return fail(err, errlen, "the file is already patched with a VF count of %u", f->vf_count);
	f->vf_count = n;
	f->new_bytes[3] = (unsigned char)n;
	return 0;
}
