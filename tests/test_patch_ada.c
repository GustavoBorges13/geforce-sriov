/* SPDX-License-Identifier: MIT */
#define _POSIX_C_SOURCE 200809L
#include "ada.h"
#include "tmpdir.h"
#include "elf_reader.h"
#include "patch.h"
#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
/* The patcher records no version, digest or offset of any build: every site is found by its code
 * in the file in hand. This test therefore builds its own files and checks the locators and the
 * edit, never a recorded value of a vendor file.
 *   table_shape        the rows: count, order, unique non-empty names and artifacts.
 *   object_locators    synthetic ET_REL host objects: module-gate and vf-count, both states, the
 *                      containing symbol, a shifted .text, and each refusal.
 *   placement_synthetic the ada-placement code window (masked: the first operand's displacement,
 *                      the register of the load and the store, the jump) in both builds' shapes,
 *                      both states, a store register that differs from the loaded one, two windows,
 *                      no window, and the chain order against the earlier rows.
 *   slot_synthetic     the ada-slot window (masked: the branch and call displacements, the register r14 or r15) in
 *                      both registers and both states with the displacement rewritten to the same target; two
 *                      registers, two windows, no window, a branch out of .text or not to the GSP block, and a
 *                      GSP formula missing or repeated are refused; the chain never selects the row.
 *   edit_exact         for each row, the located site applied by gs_ada_edit changes exactly width
 *                      bytes, and a second forward admission says already at output state.
 *   vendor_builds      when real builds are present (GS_VENDOR_BUILDS, one directory per version
 *                      with nv-kernel.o_binary), the three chain rows run forward in order on the stock object
 *                      and ada-slot by name after them; every one is admitted and every output differs from
 *                      its input in exactly the reported site bytes. Unset: it says skipped.
 *   cli                the built driver/geforce-sriov-patch: usage exit 2, refusal exit 3 with its
 *                      anchor message and no output file, I/O exit 1, and the report keys. */
static int failures, checks;
/* Always evaluated, unlike assert(), so the checks also run under -DNDEBUG. */
#define CHECK(cond, ...) do { \
		checks++; \
		if (!(cond)) { \
			failures++; \
			fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
			fprintf(stderr, __VA_ARGS__); \
			fputc('\n', stderr); \
		} \
	} while (0)
static char err[256];

/* Clears the message buffer before a call so a stale message cannot pass. */
static char *fresh(void)
{
	err[0] = '\0';
	return err;
}

/* Refused, and the message names the expected reason. */
static int refused(int rc, const char *why)
{
	return rc < 0 && strstr(err, why) != NULL;
}

static const struct gs_ada_revision *row(const char *name)
{
	size_t i;

	for (i = 0; i < gs_ada_revision_count(); i++)
		if (!strcmp(gs_ada_revision_at(i)->name, name))
			return gs_ada_revision_at(i);
	return NULL;
}

/* Admission over the whole table. */
static int admit(const unsigned char *data, size_t size, int mode, struct gs_ada_found *f)
{
	memset(f, 0, sizeof(*f));
	return gs_ada_admit(data, size, mode, f, fresh(), sizeof(err));
}

/* Admission over a table of this one row, so only its locator runs. */
static int admit1(const struct gs_ada_revision *r, const unsigned char *data, size_t size, int mode,
		  struct gs_ada_found *f)
{
	memset(f, 0, sizeof(*f));
	return gs_ada_admit_in(r, 1, data, size, mode, f, fresh(), sizeof(err));
}

/* Bytes that break "the edit changed exactly [site, site+width) from old to new". */
static size_t diff_violations(const unsigned char *orig, const unsigned char *work, size_t n,
			      const struct gs_ada_found *f)
{
	size_t i, bad = 0;

	for (i = 0; i < n; i++) {
		if (i >= f->site && i < f->site + f->width) {
			if (work[i] != f->new_bytes[i - f->site] || orig[i] != f->old_bytes[i - f->site])
				bad++;
		} else if (work[i] != orig[i]) {
			bad++;
		}
	}
	return bad;
}

/* The row's located site, applied by gs_ada_edit: exactly width bytes change to the reported
 * bytes, the admitted state moves to 1, another edit is refused, and a second forward admission
 * of the edited file says already at output state. */
static void edit_exact(const struct gs_ada_revision *r, const unsigned char *data, size_t size)
{
	struct gs_ada_found f;
	unsigned char *work = malloc(size);

	CHECK(work != NULL, "allocation failed");
	if (!work)
		return;
	memcpy(work, data, size);
	CHECK(admit1(r, work, size, GS_ADA_FORWARD, &f) == 0 && f.row == r && f.state == 0,
	      "%s: forward admission of the stock file failed: %s", r->name, err);
	CHECK(gs_ada_edit(&f, work, size, fresh(), sizeof(err)) == 0 && f.state == 1, "%s: edit failed: %s", r->name, err);
	CHECK(diff_violations(data, work, size, &f) == 0, "%s: the edit did not change exactly the %u reported bytes", r->name,
	      f.width);
	CHECK(gs_ada_edit(&f, work, size, fresh(), sizeof(err)) < 0, "%s: a second edit was accepted", r->name);
	CHECK(refused(admit1(r, work, size, GS_ADA_FORWARD, &f), "already at output state"),
	      "%s: a second forward admission was not refused as already at output state: %s", r->name, err);
	free(work);
}

static void table_shape(void)
{
	static const char *const names[] = { "module-gate", "vf-count", "ada-placement", "ada-slot", "blackwell-vf-count-1",
					     "blackwell-vf-count-2", "type-table-accept", "display-idx39", "plugin-gr-caps" };
	size_t i, j, n = gs_ada_revision_count();

	CHECK(n == 9, "the table has %zu rows, want 9", n);
	for (i = 0; i < n; i++) {
		const struct gs_ada_revision *r = gs_ada_revision_at(i);

		CHECK(r && r->name && *r->name && r->artifact && *r->artifact, "row %zu has no name or artifact", i);
		if (!r)
			continue;
		CHECK(i >= 9 || !strcmp(r->name, names[i]), "row %zu is %s, want %s", i, r->name, i < 9 ? names[i] : "?");
		for (j = 0; j < i; j++)
			CHECK(strcmp(r->name, gs_ada_revision_at(j)->name) && strcmp(r->artifact, gs_ada_revision_at(j)->artifact),
			      "rows %zu and %zu repeat a name or an artifact", j, i);
	}
	CHECK(gs_ada_revision_at(n) == NULL && gs_ada_revision_at((size_t)-1) == NULL, "a row past the end is not NULL");
}

static void put32le(unsigned char *p, uint32_t v)
{
	p[0] = (unsigned char)v;
	p[1] = (unsigned char)(v >> 8);
	p[2] = (unsigned char)(v >> 16);
	p[3] = (unsigned char)(v >> 24);
}

/* ------------------------------------------------------------- object fixtures */

enum { OBJ_IMG = 0x2000, OBJ_TEXT = 0x400, OBJ_TEXT_OFF = 0x200 };
/* Text offsets of the Blackwell windows' first instruction (the window spans 30 bytes before it to 70 after). */
enum { BW_A = 0xf0, BW_B = 0x160, BW_C = 0x3a0 };
/* Text offsets of the display-idx39 windows (20 bytes each, inside the function at 0x40), the call at +11. */
enum { IX_AT = 0x100, IX_DUP = 0x130, IX_CALL = 11 };

/* Synthetic ET_REL RM object: .text, .rela.text, .rodata, .symtab/.strtab. It
 * carries only the instruction shapes documented in RE-GATE-VF-LOCATORS.md. */
struct obj_fixture {
	size_t text_off;
	size_t shift;
	int patched_gate, patched_vf;
	int no_string, dup_gate, bad_hdr, bad_store, bad_load, no_thunk, bad_branch, rename_scope;
	/* Blackwell windows: text offsets of up to three (0 = none), the count each is patched with (0 = stock), a broken second read */
	size_t bw[3];
	unsigned bw_vfs[3];
	int bw_bad;
	/* display-idx39 windows: 0 none, 1 stock call, 2 patched bytes; the call's relocation of the other state (PC32 under
	 * patched bytes, NONE under a stock call), an addend change (0: -4), a second window. */
	int idx39, idx39_flip, idx39_dup, idx39_addend;
};
static struct obj_fixture of;
static unsigned char objimg[OBJ_IMG];
static size_t obj_len, obj_gate_site, obj_vf_site, obj_text_off;

static void obj_defaults(void)
{
	memset(&of, 0, sizeof(of));
	of.text_off = OBJ_TEXT_OFF;
}

/* Plants one Blackwell VF-count window with its site at w (text offset `at`): config offset `a` read first, the site (stock,
 * or patched with of.bw_vfs[i]), the second read at a+8 (a+9 when of.bw_bad), the store and call, the second word and its
 * store; three calls carry a relocation. */
static void plant_bw(unsigned char *w, size_t at, size_t i, unsigned a, Elf64_Rela *re, size_t *nrel)
{
	static const unsigned char tail[17] = { 0x0f, 0xb7, 0x45, 0x04, 0x31, 0xf6, 0x48, 0x8d, 0x4d, 0x03,
						0x48, 0x8d, 0x55, 0x08, 0x48, 0x89, 0xdf };
	static const size_t calls[3] = { (size_t)-12, 30, 66 };
	unsigned b = a + (of.bw_bad ? 9 : 8);
	size_t k;

	w[-30] = 0xbe;
	put32le(w - 29, a);
	w[-13] = 0xe8;
	memcpy(w - 8, "\x85\xc0\x0f\x85", 4);
	if (of.bw_vfs[i]) {
		memcpy(w, "\x31\xc0\xb0\x00", 4);
		w[3] = (unsigned char)of.bw_vfs[i];
	} else {
		memcpy(w, "\x0f\xb7\x45\x06", 4);
	}
	memcpy(w + 4, "\x48\x8d\x55\x04\xbe", 5);
	put32le(w + 9, b);
	memcpy(w + 13, "\x48\x89\xdf\x89\x83", 5);
	put32le(w + 18, 0x4160);
	memcpy(w + 22, "\x48\x8b\x83\x48\x02\x00\x00", 7);
	w[29] = 0xe8;
	memcpy(w + 34, "\x85\xc0\x0f\x85", 4);
	memcpy(w + 42, tail, sizeof(tail));
	memcpy(w + 59, "\x89\x83", 2);
	put32le(w + 61, 0x4164);
	w[65] = 0xe8;
	for (k = 0; k < 3; k++) {
		re[*nrel].r_offset = at + calls[k];
		re[*nrel].r_info = ELF64_R_INFO(7, R_X86_64_PC32);
		re[*nrel].r_addend = -4;
		(*nrel)++;
	}
}

static void build_obj(void)
{
	static const char shnames[] = "\0.text\0.rela.text\0.rodata\0.symtab\0.strtab\0.shstrtab\0";
	static const char strtab_tmpl[] = "\0.text\0.rodata\0os_is_vgx_hyper\0_nv000001rm\0rm_is_supported_device\0"
					  "_nv039075rm\0_nv000002rm\0";
	static const char sentence[] = "NVRM: installed in this vGPU host system is not supported by proprietary nvidia.ko.";
	static const unsigned char bars[5][5] = {
		{ 0xbe, 0xf0, 0x0b, 0x00, 0x00 }, { 0xbe, 0xf4, 0x0b, 0x00, 0x00 }, { 0xbe, 0xf8, 0x0b, 0x00, 0x00 },
		{ 0xbe, 0xfc, 0x0b, 0x00, 0x00 }, { 0xbe, 0x00, 0x0c, 0x00, 0x00 },
	};
	Elf64_Ehdr eh = { 0 };
	Elf64_Shdr sh[7] = { { 0 } };
	Elf64_Sym sy[8] = { { 0 } };
	Elf64_Rela re[24] = { { 0 } };
	char strtab[sizeof(strtab_tmpl)];
	const size_t sym_off = 0xb00, str_off = 0xc00, ro_off = 0xa00, rela_off = 0x800, sh_off = 0xe00;
	const size_t S = of.shift;
	unsigned char *t = objimg + of.text_off;
	size_t nrel = 0, i;

	memset(objimg, 0, sizeof(objimg));
	memcpy(strtab, strtab_tmpl, sizeof(strtab));
	if (of.rename_scope) {
		char *p = memmem(strtab, sizeof(strtab), "rm_is_supported_device", 22);

		if (p)
			p[strlen("rm_is_supported_device") - 1] = 'X';
	}

	memcpy(eh.e_ident, ELFMAG, SELFMAG);
	eh.e_ident[EI_CLASS] = ELFCLASS64;
	eh.e_ident[EI_DATA] = ELFDATA2LSB;
	eh.e_ident[EI_VERSION] = EV_CURRENT;
	eh.e_type = ET_REL;
	eh.e_machine = EM_X86_64;
	eh.e_version = EV_CURRENT;
	eh.e_ehsize = sizeof(eh);
	eh.e_shoff = sh_off;
	eh.e_shentsize = sizeof(sh[0]);
	eh.e_shnum = 7;
	eh.e_shstrndx = 6;

	sh[1].sh_name = 1;
	sh[1].sh_type = SHT_PROGBITS;
	sh[1].sh_flags = SHF_ALLOC | SHF_EXECINSTR;
	sh[1].sh_offset = of.text_off;
	sh[1].sh_size = OBJ_TEXT;
	sh[1].sh_addralign = 16;
	sh[2].sh_name = 7;
	sh[2].sh_type = SHT_RELA;
	sh[2].sh_offset = rela_off;
	sh[2].sh_entsize = sizeof(Elf64_Rela);
	sh[2].sh_link = 4;
	sh[2].sh_info = 1;
	sh[2].sh_addralign = 8;
	sh[3].sh_name = 18;
	sh[3].sh_type = SHT_PROGBITS;
	sh[3].sh_flags = SHF_ALLOC;
	sh[3].sh_offset = ro_off;
	sh[3].sh_size = 0x100;
	sh[3].sh_addralign = 1;
	sh[4].sh_name = 26;
	sh[4].sh_type = SHT_SYMTAB;
	sh[4].sh_offset = sym_off;
	sh[4].sh_size = sizeof(sy);
	sh[4].sh_entsize = sizeof(sy[0]);
	sh[4].sh_link = 5;
	sh[4].sh_info = 1;
	sh[4].sh_addralign = 8;
	sh[5].sh_name = 34;
	sh[5].sh_type = SHT_STRTAB;
	sh[5].sh_offset = str_off;
	sh[5].sh_size = sizeof(strtab);
	sh[5].sh_addralign = 1;
	sh[6].sh_name = 42;
	sh[6].sh_type = SHT_STRTAB;
	sh[6].sh_offset = 0xd00;
	sh[6].sh_size = sizeof(shnames);
	sh[6].sh_addralign = 1;

	sy[1].st_name = 1;
	sy[1].st_info = ELF64_ST_INFO(STB_LOCAL, STT_SECTION);
	sy[1].st_shndx = 1;
	sy[2].st_name = 7;
	sy[2].st_info = ELF64_ST_INFO(STB_LOCAL, STT_SECTION);
	sy[2].st_shndx = 3;
	sy[3].st_name = 15;
	sy[3].st_info = ELF64_ST_INFO(STB_GLOBAL, STT_FUNC);
	sy[3].st_shndx = 1;
	sy[3].st_value = 0x300 + S;
	sy[3].st_size = 0x10;
	sy[4].st_name = 31;
	sy[4].st_info = ELF64_ST_INFO(STB_GLOBAL, STT_FUNC);
	sy[4].st_shndx = 1;
	sy[4].st_value = 0x320 + S;
	sy[4].st_size = 9;
	sy[5].st_name = 43;
	sy[5].st_info = ELF64_ST_INFO(STB_GLOBAL, STT_FUNC);
	sy[5].st_shndx = 1;
	sy[5].st_value = 0x40 + S;
	sy[5].st_size = 0x120;
	sy[6].st_name = 66;
	sy[6].st_info = ELF64_ST_INFO(STB_GLOBAL, STT_FUNC);
	sy[6].st_shndx = 1;
	sy[6].st_value = 0x200 + S;
	sy[6].st_size = 0x100;
	sy[7].st_name = 78;
	sy[7].st_info = ELF64_ST_INFO(STB_GLOBAL, STT_FUNC);
	sy[7].st_shndx = 1;
	sy[7].st_value = 0x380 + S;
	sy[7].st_size = 0x10;

	/* Probe gate: call the thunk, test al,al, branch into the refusal block. */
	t[0x40 + S] = 0xe8;
	if (of.patched_gate) {
		t[0x47 + S] = 0x90;
		t[0x48 + S] = 0x90;
	} else {
		t[0x47 + S] = of.bad_branch ? 0x74 : 0x75;
		t[0x48 + S] = 0x7f;
	}
	t[0x45 + S] = 0x84;
	t[0x46 + S] = 0xc0;
	t[0xc8 + S] = 0x44;
	t[0xc9 + S] = 0x89;
	t[0xca + S] = 0xff;
	t[0xcb + S] = 0x48;
	t[0xcc + S] = 0x8d;
	t[0xcd + S] = 0x05;
	if (of.dup_gate) {
		t[0x80 + S] = 0xe8;
		t[0x85 + S] = 0x84;
		t[0x86 + S] = 0xc0;
		t[0x87 + S] = 0x75;
		t[0x88 + S] = 0x3f;
	}

	/* VF count: HDR3 read, call, TotalVFs load, HDR5 read, store, BAR reads. */
	memcpy(t + 0x200 + S, "\xbe\xd8\x0b\x00\x00", 5);
	t[0x205 + S] = 0xe8;
	if (of.bad_load)
		memcpy(t + 0x20a + S, "\x0f\xb7\x45\x04", 4);
	else if (of.patched_vf)
		memcpy(t + 0x20a + S, "\x31\xc0\xb0\x04", 4);
	else
		memcpy(t + 0x20a + S, "\x0f\xb7\x45\x06", 4);
	memcpy(t + 0x20e + S, "\xbe\xe0\x0b\x00\x00", 5);
	if (of.bad_store)
		memcpy(t + 0x213 + S, "\x89\xc3\x90\x90\x90\x90", 6);
	else
		memcpy(t + 0x213 + S, "\x89\x83\x60\x41\x00\x00", 6);
	for (i = 0; i < 5; i++) {
		memcpy(t + 0x230 + S + i * 0x10, bars[i], 5);
		if (of.bad_hdr && i == 3)
			memcpy(t + 0x230 + S + i * 0x10, bars[2], 5);
		t[0x235 + S + i * 0x10] = 0xe8;
	}

	t[0x300 + S] = 0xc3;
	t[0x320 + S] = 0xf3;
	t[0x321 + S] = 0x0f;
	t[0x322 + S] = 0x1e;
	t[0x323 + S] = 0xfa;
	t[0x324 + S] = 0xe9;
	t[0x380 + S] = 0xc3;

	if (!of.no_string)
		memcpy(objimg + ro_off, sentence, sizeof(sentence));

	/* relocations */
	if (!of.no_thunk) {
		re[nrel].r_offset = 0x41 + S;
		re[nrel].r_info = ELF64_R_INFO(4, R_X86_64_PC32);
		re[nrel].r_addend = -4;
		nrel++;
		re[nrel].r_offset = 0x325 + S;
		re[nrel].r_info = ELF64_R_INFO(3, R_X86_64_PC32);
		re[nrel].r_addend = -4;
		nrel++;
	}
	re[nrel].r_offset = 0x206 + S;
	re[nrel].r_info = ELF64_R_INFO(7, R_X86_64_PC32);
	re[nrel].r_addend = -4;
	nrel++;
	for (i = 0; i < 5; i++) {
		re[nrel].r_offset = 0x236 + S + i * 0x10;
		re[nrel].r_info = ELF64_R_INFO(7, R_X86_64_PC32);
		re[nrel].r_addend = -4;
		nrel++;
	}
	if (of.dup_gate) {
		re[nrel].r_offset = 0x81 + S;
		re[nrel].r_info = ELF64_R_INFO(4, R_X86_64_PC32);
		re[nrel].r_addend = -4;
		nrel++;
	}
	re[nrel].r_offset = 0xce + S;
	re[nrel].r_info = ELF64_R_INFO(2, R_X86_64_32S);
	re[nrel].r_addend = 0;
	nrel++;
	for (i = 0; i < 3; i++)
		if (of.bw[i])
			plant_bw(t + of.bw[i], of.bw[i], i, 0x25c + 0x50 * (unsigned)i, re, &nrel);
	if (of.idx39) {
		static const size_t at[2] = { IX_AT, IX_DUP };
		unsigned rtype = (of.idx39 == 1) != !!of.idx39_flip ? R_X86_64_PC32 : R_X86_64_NONE;

		for (i = 0; i < (of.idx39_dup ? 2u : 1u); i++) {
			unsigned char *w = t + at[i] + S;

			memcpy(w, "\x41\x89\xc5\x85\xc0\x0f\x85\x20\x00\x00\x00", 11);
			memcpy(w + 11, of.idx39 == 1 ? "\xe8\x00\x00\x00\x00" : "\x31\xc0\x90\x90\x90", 5);
			memcpy(w + 16, "\x84\xc0\x74\x18", 4);
			re[nrel].r_offset = at[i] + S + 12;
			re[nrel].r_info = ELF64_R_INFO(3, rtype);
			re[nrel].r_addend = -4 + of.idx39_addend;
			nrel++;
		}
	}
	sh[2].sh_size = nrel * sizeof(Elf64_Rela);

	memcpy(objimg, &eh, sizeof(eh));
	memcpy(objimg + sh_off, sh, sizeof(sh));
	memcpy(objimg + sym_off, sy, sizeof(sy));
	memcpy(objimg + str_off, strtab, sizeof(strtab));
	memcpy(objimg + 0xd00, shnames, sizeof(shnames));
	memcpy(objimg + rela_off, re, nrel * sizeof(re[0]));
	obj_len = 0x1000;
	obj_text_off = of.text_off;
	obj_gate_site = of.text_off + 0x47 + S;
	obj_vf_site = of.text_off + 0x20a + S;
}

static void object_locators(void)
{
	const struct gs_ada_revision *gate = row("module-gate"), *vf = row("vf-count");
	struct gs_ada_found f;
	unsigned char copy[OBJ_IMG];

	/* Stock object: the gate is the first pending revision. */
	obj_defaults();
	build_obj();
	CHECK(admit(objimg, obj_len, GS_ADA_FORWARD, &f) == 0, "stock object not admitted: %s", err);
	CHECK(f.row == gate && f.state == 0 && f.site == obj_gate_site && f.width == 2,
	      "stock object admission is not the gate row at the located site");
	CHECK(f.function && !strcmp(f.function, "rm_is_supported_device") && f.function_offset == 0x7,
	      "gate admission did not report the containing function and offset");
	CHECK(!memcmp(f.old_bytes, "\x75\x7f", 2) && !memcmp(f.new_bytes, "\x90\x90", 2),
	      "located gate bytes are not 'jne +0x7f' and two NOPs");
	edit_exact(gate, objimg, obj_len);
	edit_exact(vf, objimg, obj_len);

	/* The gated object is vf-count's input. */
	memcpy(copy, objimg, obj_len);
	CHECK(admit(copy, obj_len, GS_ADA_FORWARD, &f) == 0 && gs_ada_edit(&f, copy, obj_len, fresh(), sizeof(err)) == 0 &&
	      !memcmp(copy + obj_gate_site, "\x90\x90", 2), "gate step failed: %s", err);
	CHECK(admit(copy, obj_len, GS_ADA_FORWARD, &f) == 0, "gated object not admitted: %s", err);
	CHECK(f.row == vf && f.state == 0 && f.site == obj_vf_site && f.width == 4,
	      "gated object admission is not the vf row at the located site");
	CHECK(f.function && !strcmp(f.function, "_nv039075rm") && f.function_offset == 0xa,
	      "vf admission did not report the containing function and offset");
	CHECK(!memcmp(f.old_bytes, "\x0f\xb7\x45\x06", 4) && !memcmp(f.new_bytes, "\x31\xc0\xb0\x04", 4),
	      "located vf bytes are not the TotalVFs load and 'xor eax,eax; mov al,4'");
	CHECK(gs_ada_edit(&f, copy, obj_len, fresh(), sizeof(err)) == 0 && !memcmp(copy + obj_vf_site, "\x31\xc0\xb0\x04", 4),
	      "vf step failed: %s", err);

	/* Both revisions applied: the placement row has no window, and inspect reports the last row. */
	CHECK(refused(admit(copy, obj_len, GS_ADA_FORWARD, &f), "anchor ada.ada-placement: window:"),
	      "patched object without a placement window not refused: %s", err);
	CHECK(admit(copy, obj_len, GS_ADA_ANY, &f) == 0 && f.row == vf && f.state == 1,
	      "patched object inspect did not report vf-count at output state: %s", err);

	/* Already-patched recognition for each row on its own. */
	obj_defaults();
	of.patched_gate = 1;
	build_obj();
	CHECK(admit1(gate, objimg, obj_len, GS_ADA_ANY, &f) == 0 && f.state == 1, "patched gate not recognized: %s", err);
	CHECK(refused(admit1(gate, objimg, obj_len, GS_ADA_FORWARD, &f), "already at output state"),
	      "patched gate not refused for apply: %s", err);
	obj_defaults();
	of.patched_vf = 1;
	build_obj();
	CHECK(admit1(vf, objimg, obj_len, GS_ADA_ANY, &f) == 0 && f.state == 1, "patched vf not recognized: %s", err);

	/* Shifted .text file offset and shifted code inside .text. */
	obj_defaults();
	of.text_off = 0x300;
	of.shift = 0x80;
	build_obj();
	CHECK(admit(objimg, obj_len, GS_ADA_FORWARD, &f) == 0 && f.site == obj_gate_site && f.site == 0x3c7 &&
	      f.function_offset == 0x7, "shifted object not found at its file offset: %s", err);

	/* The name-independent fallback: renaming the scope symbol still finds one site. */
	obj_defaults();
	of.rename_scope = 1;
	build_obj();
	CHECK(admit(objimg, obj_len, GS_ADA_FORWARD, &f) == 0 && f.site == obj_gate_site && f.function &&
	      !strcmp(f.function, "rm_is_supported_devicX"), "text-scan fallback did not find the gate: %s", err);

	/* Refusals, each naming the row and the stage. */
	obj_defaults();
	of.dup_gate = 1;
	build_obj();
	CHECK(refused(admit(objimg, obj_len, GS_ADA_FORWARD, &f), "anchor ada.module-gate: unique: 2 gate candidates"),
	      "duplicate gate not refused: %s", err);
	obj_defaults();
	of.no_string = 1;
	build_obj();
	CHECK(refused(admit(objimg, obj_len, GS_ADA_FORWARD, &f), "anchor ada.module-gate: reject-block:"),
	      "missing reject string not refused: %s", err);
	obj_defaults();
	of.no_thunk = 1;
	build_obj();
	CHECK(refused(admit(objimg, obj_len, GS_ADA_FORWARD, &f), "anchor ada.module-gate: vgx-thunk:"),
	      "missing vgx target not refused: %s", err);
	obj_defaults();
	of.bad_branch = 1;
	build_obj();
	CHECK(refused(admit(objimg, obj_len, GS_ADA_FORWARD, &f), "anchor ada.module-gate: branch:"),
	      "changed branch not refused: %s", err);
	obj_defaults();
	of.bad_hdr = 1;
	build_obj();
	CHECK(refused(admit(objimg, obj_len, GS_ADA_FORWARD, &f), "anchor ada.vf-count: bar-window:"),
	      "changed HDR sequence not refused: %s", err);
	obj_defaults();
	of.bad_store = 1;
	build_obj();
	CHECK(refused(admit(objimg, obj_len, GS_ADA_FORWARD, &f), "anchor ada.vf-count: store:"),
	      "changed store shape not refused: %s", err);
	obj_defaults();
	of.bad_load = 1;
	build_obj();
	CHECK(refused(admit(objimg, obj_len, GS_ADA_FORWARD, &f), "anchor ada.vf-count: totalvfs-load:"),
	      "wrong TotalVFs load not refused: %s", err);

	/* An object is not the plugin row's input: that row is absent, and nothing else is found. */
	obj_defaults();
	build_obj();
	CHECK(refused(admit1(row("plugin-gr-caps"), objimg, obj_len, GS_ADA_ANY, &f),
		      "anchor ada.unknown: this file is neither a NVIDIA host object nor a vGPU plugin"),
	      "an object was treated as a plugin: %s", err);
	{
		unsigned char junk[64];
		size_t i;

		for (i = 0; i < sizeof(junk); i++)
			junk[i] = (unsigned char)(i * 37u + 0x5au);
		CHECK(refused(admit(junk, sizeof(junk), GS_ADA_FORWARD, &f),
			      "anchor ada.unknown: this file is neither a NVIDIA host object nor a vGPU plugin"),
		      "a file of neither kind was not refused as unknown: %s", err);
	}
}

/* ------------------------------------------------------------ ada-placement */

enum { PL_IMG = 0x1000, PL_LEN = 25, PL_IMM = 19 };
static unsigned char plvf[PL_IMG], plwork[PL_IMG];

/* Plants the window at `at`: imul $0x134f58,<disp>(%rbp),%rax; mov 0x0(%rbp),%<load>;
 * movb $imm,0x134c3a(%<store>,%rax,1); jmp <rel>. Registers are numbered as encoded (6 rsi, 7 rdi). */
static void plant(unsigned char *buf, size_t at, unsigned disp, unsigned load, unsigned store, unsigned imm, uint32_t rel)
{
	unsigned char *w = buf + at;

	memcpy(w, "\x48\x69\x45\x00\x58\x4f\x13\x00\x48\x8b\x00\x00\xc6\x84\x00\x3a\x4c\x13\x00\x00\xe9", 21);
	w[3] = (unsigned char)disp;
	w[10] = (unsigned char)(0x45 | load << 3);
	w[14] = (unsigned char)store;
	w[PL_IMM] = (unsigned char)imm;
	put32le(w + 21, rel);
}

/* A fresh stock object image with a window at `at`. */
static void window_image(unsigned char *dst, size_t at, unsigned disp, unsigned load, unsigned store, unsigned imm,
			 uint32_t rel)
{
	memcpy(dst, objimg, obj_len);
	plant(dst, at, disp, load, store, imm, rel);
}

/* The row on synthetic objects: the window of each build's shape, in both states; a store register that
 * differs from the loaded one, two windows and no window are refused; and the row never jumps the chain. */
static void placement_synthetic(void)
{
	const struct gs_ada_revision *r = row("ada-placement"), *vf = row("vf-count");
	struct gs_ada_found f;
	size_t at, dup;

	obj_defaults();
	build_obj();
	at = obj_text_off + 0x300;
	dup = obj_text_off + 0x360;

	/* One window of the early shape (disp 0x08, rsi): located at the changed byte, stock, then patched. */
	window_image(plvf, at, 0x08, 6, 6, 1, 0xfffff8d1);
	CHECK(admit1(r, plvf, obj_len, GS_ADA_FORWARD, &f) == 0 && f.state == 0 && f.site == at + PL_IMM && f.width == 1 &&
	      f.old_bytes[0] == 0x01 && f.new_bytes[0] == 0x00, "window of ada-placement not located at the changed byte: %s", err);
	edit_exact(r, plvf, obj_len);
	window_image(plwork, at, 0x08, 6, 6, 0, 0xfffff8d1);
	CHECK(admit1(r, plwork, obj_len, GS_ADA_ANY, &f) == 0 && f.state == 1 && f.site == at + PL_IMM,
	      "patched window not located in state 1: %s", err);
	CHECK(refused(admit1(r, plwork, obj_len, GS_ADA_FORWARD, &f), "already at output state"),
	      "a second apply was not refused: %s", err);

	/* The later shape (disp 0x10, rdi, another jump) is located in both states. */
	window_image(plvf, at, 0x10, 7, 7, 1, 0x00001234);
	CHECK(admit1(r, plvf, obj_len, GS_ADA_FORWARD, &f) == 0 && f.state == 0 && f.site == at + PL_IMM,
	      "window with displacement 0x10 and rdi not located: %s", err);
	edit_exact(r, plvf, obj_len);
	window_image(plwork, at, 0x10, 7, 7, 0, 0x00001234);
	CHECK(admit1(r, plwork, obj_len, GS_ADA_ANY, &f) == 0 && f.state == 1 && f.site == at + PL_IMM,
	      "patched window with displacement 0x10 and rdi not located in state 1: %s", err);

	/* The register of the store differs from the register that was loaded: refused with the reason. */
	window_image(plwork, at, 0x10, 6, 7, 1, 0x00001234);
	CHECK(refused(admit1(r, plwork, obj_len, GS_ADA_FORWARD, &f), "does not use the register that was loaded"),
	      "a store through another register than the loaded one was not refused: %s", err);

	/* Two windows (two stock ones; one stock and one patched): refused. */
	window_image(plwork, at, 0x08, 6, 6, 1, 0xfffff8d1);
	plant(plwork, dup, 0x08, 6, 6, 1, 0xfffff8d1);
	CHECK(refused(admit1(r, plwork, obj_len, GS_ADA_FORWARD, &f), "unique: 2 windows"),
	      "two stock windows were not refused: %s", err);
	plwork[dup + PL_IMM] = 0x00;
	CHECK(refused(admit1(r, plwork, obj_len, GS_ADA_FORWARD, &f), "unique: 2 windows"),
	      "a stock and a patched window were not refused: %s", err);

	/* No window: not found. A changed fixed byte inside the window is no window. */
	memcpy(plwork, objimg, obj_len);
	CHECK(refused(admit1(r, plwork, obj_len, GS_ADA_FORWARD, &f), "not found"),
	      "a missing window was not reported as not found: %s", err);
	window_image(plwork, at, 0x08, 6, 6, 1, 0xfffff8d1);
	plwork[at + 4] ^= 0x10;
	CHECK(refused(admit1(r, plwork, obj_len, GS_ADA_FORWARD, &f), "not found"),
	      "a window with a changed fixed byte was not reported as not found: %s", err);

	/* The full table: the placement window does not let the row jump the chain. An object that carries
	 * the window and still has an earlier row to apply is taken by the earlier row, and an earlier row
	 * whose locator is refused blocks the chain. */
	window_image(plwork, at, 0x08, 6, 6, 1, 0xfffff8d1);
	CHECK(admit(plwork, obj_len, GS_ADA_FORWARD, &f) == 0 && f.row == row("module-gate"),
	      "a stock object with the placement window was not taken by the gate row first: %s", err);
	obj_defaults();
	of.patched_gate = 1;
	build_obj();
	window_image(plwork, at, 0x08, 6, 6, 1, 0xfffff8d1);
	CHECK(admit(plwork, obj_len, GS_ADA_FORWARD, &f) == 0 && f.row == vf && f.state == 0,
	      "a gated object with the placement window was not taken by vf-count first: %s", err);
	obj_defaults();
	of.patched_gate = 1;
	of.bad_load = 1;
	build_obj();
	window_image(plwork, at, 0x08, 6, 6, 1, 0xfffff8d1);
	CHECK(refused(admit(plwork, obj_len, GS_ADA_FORWARD, &f), "anchor ada.vf-count: totalvfs-load:"),
	      "a refused vf-count locator did not block the chain before ada-placement: %s", err);
	obj_defaults();
	of.patched_gate = 1;
	of.patched_vf = 1;
	build_obj();
	window_image(plwork, at, 0x08, 6, 6, 1, 0xfffff8d1);
	CHECK(admit(plwork, obj_len, GS_ADA_FORWARD, &f) == 0 && f.row == r && f.state == 0,
	      "the gated and counted object with the placement window was not taken by ada-placement: %s", err);
}

/* ------------------------------------------------------------------ ada-slot */

/* Text offsets in the synthetic object's free space: the window, the GSP block it branches to; the formula pair is at
 * SL_ARM from the GSP block, and SL_EXTRA takes a second copy. */
enum { SL_AT = 0x100, SL_GSP = 0x290, SL_ARM = 0x9f, SL_EXTRA = 0x3a0, SL_LEN = 57, SL_PAIR = 14, SL_HEAP = 7 };
static unsigned char slwork[PL_IMG];

/* Plants the window at text offset `at` with the pGpu register `reg` (0xf7 r14, 0xff r15), stock (jne) or patched
 * (jmp; nop), branching to text offset `target`. */
static void plant_slot(unsigned char *buf, size_t at, unsigned char reg, int patched, size_t target)
{
	static const unsigned char code[SL_LEN] = {
		0x0f, 0x85, 0x00, 0x00, 0x00, 0x00, 0x8b, 0x13, 0x4c, 0x89, 0xe6, 0x4c, 0x89, 0xf7, 0x49, 0x8b,
		0x84, 0x24, 0x00, 0x02, 0x00, 0x00, 0xe8, 0x00, 0x00, 0x00, 0x00, 0x4c, 0x89, 0xf7, 0x49, 0x89,
		0xc5, 0xe8, 0x00, 0x00, 0x00, 0x00, 0x31, 0xd2, 0x48, 0x8b, 0x4d, 0x18, 0x4c, 0x8b, 0x55, 0x20,
		0x8b, 0xbb, 0x10, 0x03, 0x00, 0x00, 0x4c, 0x01, 0xe8
	};
	unsigned char *w = buf + obj_text_off + at;

	memcpy(w, code, SL_LEN);
	w[13] = w[29] = reg;
	if (patched) {
		memcpy(w, "\xe9\x00\x00\x00\x00\x90", 6);
		put32le(w + 1, (uint32_t)(target - (at + 5)));
	} else {
		put32le(w + 2, (uint32_t)(target - (at + 6)));
	}
}

/* The GSP block at text offset `at`, moving from `reg`. */
static void plant_gsp(unsigned char *buf, size_t at, unsigned char reg)
{
	unsigned char *w = buf + obj_text_off + at;

	memcpy(w, "\x4c\x89\xf7\xe8\x00\x00\x00\x00\x48\x8b\x4d\x18\x4c\x8b\x55\x20\x84\xc0\x74\x50", 20);
	w[2] = reg;
}

/* The formula pair at text offset `at`, its heap term stock or patched (seven NOPs). */
static void plant_formula(unsigned char *buf, size_t at, int patched)
{
	unsigned char *w = buf + obj_text_off + at;

	memcpy(w, "\x48\x2b\x83\x58\x03\x00\x00\x48\x2b\x83\x60\x03\x00\x00", SL_PAIR);
	if (patched)
		memset(w, 0x90, SL_HEAP);
}

/* A fresh object image with one window, its GSP block and the formula pair, both sites in one state. */
static void slot_image(unsigned char *dst, unsigned char reg, int patched)
{
	memcpy(dst, objimg, obj_len);
	plant_slot(dst, SL_AT, reg, patched, SL_GSP);
	plant_gsp(dst, SL_GSP, reg);
	plant_formula(dst, SL_GSP + SL_ARM, patched);
}

/* The edit of ada-slot changed the branch at f->site to the reported bytes and the seven bytes at file offset `heap`
 * from the heap term to NOPs, and nothing else. */
static int slot_edit_exact(const unsigned char *orig, const unsigned char *work, size_t n, const struct gs_ada_found *f,
			   size_t heap)
{
	size_t i;

	if (memcmp(orig + heap, "\x48\x2b\x83\x58\x03\x00\x00", SL_HEAP))
		return 0;
	for (i = 0; i < n; i++) {
		if (i >= f->site && i < f->site + f->width) {
			if (work[i] != f->new_bytes[i - f->site] || orig[i] != f->old_bytes[i - f->site])
				return 0;
		} else if (i >= heap && i < heap + SL_HEAP) {
			if (work[i] != 0x90)
				return 0;
		} else if (work[i] != orig[i]) {
			return 0;
		}
	}
	return 1;
}

/* Applies the admitted stock row to a copy of data: both sites change, the state moves to 1, and a second edit and a
 * second forward admission are refused. */
static void slot_apply(const struct gs_ada_revision *r, const unsigned char *data, size_t size, size_t heap)
{
	struct gs_ada_found f;
	unsigned char *work = malloc(size);

	CHECK(work != NULL, "allocation failed");
	if (!work)
		return;
	memcpy(work, data, size);
	CHECK(admit1(r, work, size, GS_ADA_FORWARD, &f) == 0 && f.state == 0, "ada-slot: forward admission failed: %s", err);
	CHECK(gs_ada_edit(&f, work, size, fresh(), sizeof(err)) == 0 && f.state == 1, "ada-slot: edit failed: %s", err);
	CHECK(slot_edit_exact(data, work, size, &f, heap), "ada-slot: the edit did not change exactly the branch and the heap term");
	CHECK(gs_ada_edit(&f, work, size, fresh(), sizeof(err)) < 0, "ada-slot: a second edit was accepted");
	CHECK(refused(admit1(r, work, size, GS_ADA_FORWARD, &f), "already at output state"),
	      "ada-slot: a second forward admission was not refused as already at output state: %s", err);
	free(work);
}

/* The row on synthetic objects: both registers, both sites in both states with the displacement one larger for the
 * shorter jmp, and each refusal; by name it is admitted, and the chain never takes it. */
static void slot_synthetic(void)
{
	const struct gs_ada_revision *r = row("ada-slot");
	static const unsigned char regs[2] = { 0xf7, 0xff };
	struct gs_ada_found f;
	size_t k, site, heap;

	obj_defaults();
	build_obj();
	site = obj_text_off + SL_AT;
	heap = obj_text_off + SL_GSP + SL_ARM;
	for (k = 0; k < 2; k++) {
		slot_image(plvf, regs[k], 0);
		CHECK(admit1(r, plvf, obj_len, GS_ADA_FORWARD, &f) == 0 && f.state == 0 && f.site == site && f.width == 6 &&
		      !memcmp(f.old_bytes, "\x0f\x85\x8a\x01\x00\x00", 6) && !memcmp(f.new_bytes, "\xe9\x8b\x01\x00\x00\x90", 6),
		      "ada-slot (register 0x%x) not located with jne +0x18a becoming jmp +0x18b; nop: %s", regs[k], err);
		slot_apply(r, plvf, obj_len, heap);
		slot_image(slwork, regs[k], 1);
		CHECK(admit1(r, slwork, obj_len, GS_ADA_ANY, &f) == 0 && f.state == 1 && f.site == site &&
		      !memcmp(f.old_bytes, "\x0f\x85\x8a\x01\x00\x00", 6) && !memcmp(f.new_bytes, "\xe9\x8b\x01\x00\x00\x90", 6),
		      "patched ada-slot (register 0x%x) not located in state 1 with the stock bytes derived: %s", regs[k], err);
		CHECK(refused(admit1(r, slwork, obj_len, GS_ADA_FORWARD, &f), "already at output state"),
		      "a second apply of ada-slot was not refused: %s", err);
	}
	/* A backward branch is rewritten too: the GSP block before the window. */
	memcpy(slwork, objimg, obj_len);
	plant_slot(slwork, SL_GSP, 0xf7, 0, SL_AT);
	plant_gsp(slwork, SL_AT, 0xf7);
	plant_formula(slwork, SL_AT + SL_ARM, 0);
	{
		unsigned char want[4];

		put32le(want, (uint32_t)(SL_AT - (SL_GSP + 5)));
		CHECK(admit1(r, slwork, obj_len, GS_ADA_FORWARD, &f) == 0 && f.new_bytes[0] == 0xe9 && !memcmp(f.new_bytes + 1, want, 4),
		      "a backward ada-slot branch was not rewritten to the same target: %s", err);
	}

	/* The two moves to %rdi use different registers. */
	slot_image(slwork, 0xf7, 0);
	slwork[site + 29] = 0xff;
	CHECK(refused(admit1(r, slwork, obj_len, GS_ADA_FORWARD, &f), "do not use one register"),
	      "an ada-slot window with two registers was not refused: %s", err);
	/* Two windows (stock and patched). */
	slot_image(slwork, 0xf7, 0);
	plant_slot(slwork, SL_AT + 0x60, 0xf7, 1, SL_GSP);
	CHECK(refused(admit1(r, slwork, obj_len, GS_ADA_FORWARD, &f), "unique: 2 windows of ada-slot"),
	      "two ada-slot windows were not refused: %s", err);
	/* No window; a changed fixed byte is no window. */
	CHECK(refused(admit1(r, objimg, obj_len, GS_ADA_FORWARD, &f), "window: the code window of ada-slot was not found"),
	      "a missing ada-slot window was not reported as not found: %s", err);
	slot_image(slwork, 0xf7, 0);
	slwork[site + 52] ^= 0x01;
	CHECK(refused(admit1(r, slwork, obj_len, GS_ADA_FORWARD, &f), "was not found"),
	      "an ada-slot window with a changed fixed byte was found: %s", err);
	/* The branch leaves .text, or does not reach the GSP block (another byte, another register). */
	memcpy(slwork, objimg, obj_len);
	plant_slot(slwork, SL_AT, 0xf7, 0, OBJ_TEXT + 0x10);
	plant_formula(slwork, SL_GSP + SL_ARM, 0);
	CHECK(refused(admit1(r, slwork, obj_len, GS_ADA_FORWARD, &f), "leaves .text"),
	      "an ada-slot branch out of .text was not refused: %s", err);
	slot_image(slwork, 0xf7, 0);
	slwork[obj_text_off + SL_GSP + 19] = 0x51;
	CHECK(refused(admit1(r, slwork, obj_len, GS_ADA_FORWARD, &f), "does not lead to the GSP block"),
	      "an ada-slot branch to other code was not refused: %s", err);
	slot_image(slwork, 0xf7, 0);
	plant_gsp(slwork, SL_GSP, 0xff);
	CHECK(refused(admit1(r, slwork, obj_len, GS_ADA_FORWARD, &f), "does not lead to the GSP block"),
	      "an ada-slot branch to a GSP block of another register was not refused: %s", err);
	/* The formula pair missing, twice (stock and patched), or not at the Ada arm of the GSP block. */
	slot_image(slwork, 0xf7, 0);
	memset(slwork + heap, 0, SL_PAIR);
	CHECK(refused(admit1(r, slwork, obj_len, GS_ADA_FORWARD, &f), "formula: 0 GSP guest framebuffer formulas"),
	      "an object without the GSP formula was not refused: %s", err);
	slot_image(slwork, 0xf7, 0);
	plant_formula(slwork, SL_EXTRA, 1);
	CHECK(refused(admit1(r, slwork, obj_len, GS_ADA_FORWARD, &f), "formula: 2 GSP guest framebuffer formulas"),
	      "an object with two GSP formulas was not refused: %s", err);
	slot_image(slwork, 0xf7, 0);
	memset(slwork + heap, 0, SL_PAIR);
	plant_formula(slwork, SL_GSP + SL_ARM + 1, 0);
	CHECK(refused(admit1(r, slwork, obj_len, GS_ADA_FORWARD, &f), "is not at the GSP block + 0x9f"),
	      "a GSP formula away from the Ada arm was not refused: %s", err);
	/* One site patched and the other stock: refused in both directions. */
	for (k = 0; k < 2; k++) {
		slot_image(slwork, 0xf7, (int)k);
		plant_formula(slwork, SL_GSP + SL_ARM, !k);
		CHECK(refused(admit1(r, slwork, obj_len, GS_ADA_ANY, &f), "the file is partly edited"),
		      "a partly edited ada-slot (branch %s) was not refused: %s", k ? "patched" : "stock", err);
	}

	/* By name it is admitted; the chain takes the gate first and never names the row. */
	slot_image(slwork, 0xf7, 0);
	memset(&f, 0, sizeof(f));
	CHECK(gs_ada_admit_row("ada-slot", slwork, obj_len, GS_ADA_FORWARD, &f, fresh(), sizeof(err)) == 0 && f.row == r &&
	      f.site == site, "ada-slot was not admitted by name: %s", err);
	CHECK(admit(slwork, obj_len, GS_ADA_FORWARD, &f) == 0 && f.row == row("module-gate"),
	      "the chain did not take the gate first on an object with the ada-slot window: %s", err);
}

/* ---------------------------------------------------------------- display-idx39 */

/* The edit of display-idx39 changed the call at f->site to the reported bytes and, besides, exactly one byte: the type of
 * the call's relocation, R_X86_64_PC32 (2) to R_X86_64_NONE (0). */
static int idx39_edit_exact(const unsigned char *orig, const unsigned char *work, size_t n, const struct gs_ada_found *f)
{
	size_t i, other = 0;

	for (i = 0; i < n; i++) {
		if (i >= f->site && i < f->site + f->width) {
			if (work[i] != f->new_bytes[i - f->site] || orig[i] != f->old_bytes[i - f->site])
				return 0;
		} else if (work[i] != orig[i]) {
			if (orig[i] != R_X86_64_PC32 || work[i] != R_X86_64_NONE)
				return 0;
			other++;
		}
	}
	return other == 1;
}

/* The row on synthetic objects: both states, the edit of the call and its relocation, and each refusal; by name it is
 * admitted, and the chain never takes it. */
static void idx39_synthetic(void)
{
	const struct gs_ada_revision *r = row("display-idx39");
	struct gs_ada_found f;
	unsigned char *work;
	size_t site;

	obj_defaults();
	of.idx39 = 1;
	build_obj();
	site = obj_text_off + IX_AT + IX_CALL;
	CHECK(admit1(r, objimg, obj_len, GS_ADA_FORWARD, &f) == 0 && f.state == 0 && f.site == site && f.width == 5 &&
	      !memcmp(f.old_bytes, "\xe8\x00\x00\x00\x00", 5) && !memcmp(f.new_bytes, "\x31\xc0\x90\x90\x90", 5) &&
	      f.function && !strcmp(f.function, "rm_is_supported_device") && f.function_offset == IX_AT + IX_CALL - 0x40,
	      "display-idx39 not located at the call of its window in its function: %s", err);
	work = malloc(obj_len);
	CHECK(work != NULL, "allocation failed");
	if (work) {
		memcpy(work, objimg, obj_len);
		CHECK(admit1(r, work, obj_len, GS_ADA_FORWARD, &f) == 0 && gs_ada_edit(&f, work, obj_len, fresh(), sizeof(err)) == 0 &&
		      f.state == 1, "display-idx39: edit failed: %s", err);
		CHECK(idx39_edit_exact(objimg, work, obj_len, &f),
		      "display-idx39: the edit did not change exactly the call and the type of its relocation");
		CHECK(admit1(r, work, obj_len, GS_ADA_ANY, &f) == 0 && f.state == 1 && f.site == site,
		      "the edited display-idx39 is not located in state 1: %s", err);
		CHECK(gs_ada_edit(&f, work, obj_len, fresh(), sizeof(err)) < 0, "display-idx39: a second edit was accepted");
		CHECK(refused(admit1(r, work, obj_len, GS_ADA_FORWARD, &f), "already at output state"),
		      "a second apply of display-idx39 was not refused: %s", err);
		free(work);
	}
	/* The patched form as built: patched bytes and NONE. */
	obj_defaults();
	of.idx39 = 2;
	build_obj();
	CHECK(admit1(r, objimg, obj_len, GS_ADA_ANY, &f) == 0 && f.state == 1 && f.site == site,
	      "a patched display-idx39 was not located in state 1: %s", err);
	/* Bytes and relocation in different states: refused in both directions. */
	of.idx39_flip = 1;
	build_obj();
	CHECK(refused(admit1(r, objimg, obj_len, GS_ADA_ANY, &f), "the file is partly edited"),
	      "patched display-idx39 bytes under a PC32 relocation were not refused: %s", err);
	of.idx39 = 1;
	build_obj();
	CHECK(refused(admit1(r, objimg, obj_len, GS_ADA_ANY, &f), "0 relocations overlap the call"),
	      "a stock display-idx39 call under a NONE relocation was not refused: %s", err);
	/* Another addend, two windows, no window. */
	obj_defaults();
	of.idx39 = 1;
	of.idx39_addend = -1;
	build_obj();
	CHECK(refused(admit1(r, objimg, obj_len, GS_ADA_FORWARD, &f), "relocation is not the R_X86_64_PC32 one"),
	      "a display-idx39 call with addend -5 was not refused: %s", err);
	obj_defaults();
	of.idx39 = 1;
	of.idx39_dup = 1;
	build_obj();
	CHECK(refused(admit1(r, objimg, obj_len, GS_ADA_FORWARD, &f), "unique: 2 windows of display-idx39"),
	      "two display-idx39 windows were not refused: %s", err);
	obj_defaults();
	build_obj();
	CHECK(refused(admit1(r, objimg, obj_len, GS_ADA_FORWARD, &f), "window: the code window of display-idx39 was not found"),
	      "a missing display-idx39 window was not reported as not found: %s", err);
	/* By name it is admitted; the chain takes the gate first and never names the row. */
	of.idx39 = 1;
	build_obj();
	memset(&f, 0, sizeof(f));
	CHECK(gs_ada_admit_row("display-idx39", objimg, obj_len, GS_ADA_FORWARD, &f, fresh(), sizeof(err)) == 0 && f.row == r &&
	      f.site == site, "display-idx39 was not admitted by name: %s", err);
	CHECK(admit(objimg, obj_len, GS_ADA_FORWARD, &f) == 0 && f.row == row("module-gate"),
	      "the chain did not take the gate first on an object with the display-idx39 window: %s", err);
}

/* ------------------------------------------------------- Blackwell VF-count rows */

/* Admission of one Blackwell row, stock or patched, by name. */
static int admit_bw(const char *name, const unsigned char *data, size_t size, int mode, struct gs_ada_found *f)
{
	memset(f, 0, sizeof(*f));
	return gs_ada_admit_row(name, data, size, mode, f, fresh(), sizeof(err));
}

static void blackwell_synthetic(void)
{
	const struct gs_ada_revision *r1 = row("blackwell-vf-count-1"), *r2 = row("blackwell-vf-count-2");
	struct gs_ada_found f;
	unsigned char work[OBJ_IMG];
	size_t s1, s2;

	CHECK(r1 && r2 && gs_ada_revision_at(4) == r1 && gs_ada_revision_at(5) == r2, "the Blackwell rows are not rows 5 and 6");

	/* Found and applied: two windows, taken in .text order, stock, the default count 4 written as xor eax,eax; mov $4,%al. */
	obj_defaults();
	of.bw[0] = BW_A;
	of.bw[1] = BW_B;
	build_obj();
	s1 = obj_text_off + BW_A;
	s2 = obj_text_off + BW_B;
	CHECK(admit_bw("blackwell-vf-count-1", objimg, obj_len, GS_ADA_FORWARD, &f) == 0 && f.row == r1 && f.state == 0 &&
	      f.site == s1 && f.width == 4 && f.vf_count == 4 && !memcmp(f.old_bytes, "\x0f\xb7\x45\x06", 4) &&
	      !memcmp(f.new_bytes, "\x31\xc0\xb0\x04", 4), "the first Blackwell window was not located and set to 4: %s", err);
	CHECK(admit_bw("blackwell-vf-count-2", objimg, obj_len, GS_ADA_FORWARD, &f) == 0 && f.row == r2 && f.state == 0 && f.site == s2,
	      "the second Blackwell window was not located: %s", err);
	edit_exact(r1, objimg, obj_len);
	edit_exact(r2, objimg, obj_len);

	/* The value is the configured count, not a constant: 3 is written, then found as 3 once patched; a count of 0 or 5 and
	 * a second count on a patched site are refused. */
	memcpy(work, objimg, obj_len);
	CHECK(admit_bw("blackwell-vf-count-1", work, obj_len, GS_ADA_FORWARD, &f) == 0 && gs_ada_set_vf_count(&f, 3, fresh(), sizeof(err)) == 0 &&
	      f.vf_count == 3 && f.new_bytes[3] == 3 && gs_ada_edit(&f, work, obj_len, fresh(), sizeof(err)) == 0 &&
	      !memcmp(work + s1, "\x31\xc0\xb0\x03", 4), "a configured count of 3 was not written: %s", err);
	CHECK(admit_bw("blackwell-vf-count-1", work, obj_len, GS_ADA_ANY, &f) == 0 && f.state == 1 && f.vf_count == 3 &&
	      gs_ada_set_vf_count(&f, 2, fresh(), sizeof(err)) < 0, "a patched site did not report its count or took another one");
	CHECK(admit_bw("blackwell-vf-count-2", work, obj_len, GS_ADA_FORWARD, &f) == 0 && f.state == 0 &&
	      gs_ada_set_vf_count(&f, 0, fresh(), sizeof(err)) < 0 && gs_ada_set_vf_count(&f, GS_BW_VF_MAX + 1, fresh(), sizeof(err)) < 0,
	      "a count outside 1 to 16 was accepted");
	CHECK(gs_ada_set_vf_count(&f, 8, fresh(), sizeof(err)) == 0, "a count of 8 (above the default of 4) was refused");
	CHECK(gs_ada_set_vf_count(&f, 2, fresh(), sizeof(err)) == 0, "a count of 2 was refused");

	/* Not applied without a Blackwell card: the chain never selects them, whatever the object carries. */
	obj_defaults();
	of.patched_gate = of.patched_vf = 1;
	of.bw[0] = BW_A;
	of.bw[1] = BW_B;
	build_obj();
	CHECK(admit(objimg, obj_len, GS_ADA_FORWARD, &f) < 0 && strstr(err, "blackwell") == NULL,
	      "the chain selected or named a Blackwell row: %s", err);
	CHECK(admit(objimg, obj_len, GS_ADA_ANY, &f) == 0 && f.row != r1 && f.row != r2, "ANY lookup over the chain returned a Blackwell row");

	/* Not found exactly twice: one window, three windows, none (the Ada reader has another continuation), a broken window. */
	obj_defaults();
	of.bw[0] = BW_A;
	build_obj();
	CHECK(refused(admit_bw("blackwell-vf-count-1", objimg, obj_len, GS_ADA_FORWARD, &f), "unique: 1 Blackwell VF-count windows in .text (want 2)"),
	      "one window was not refused as not unique: %s", err);
	obj_defaults();
	of.bw[0] = BW_A;
	of.bw[1] = BW_B;
	of.bw[2] = BW_C;
	build_obj();
	CHECK(refused(admit_bw("blackwell-vf-count-2", objimg, obj_len, GS_ADA_FORWARD, &f), "unique: 3 Blackwell VF-count windows in .text (want 2)"),
	      "three windows were not refused as not unique: %s", err);
	obj_defaults();
	build_obj();
	CHECK(refused(admit_bw("blackwell-vf-count-1", objimg, obj_len, GS_ADA_FORWARD, &f), "window: the Blackwell VF-count window"),
	      "an object without the window was not refused with the reason: %s", err);
	obj_defaults();
	of.bw[0] = BW_A;
	of.bw[1] = BW_B;
	of.bw_bad = 1;
	build_obj();
	CHECK(refused(admit_bw("blackwell-vf-count-1", objimg, obj_len, GS_ADA_FORWARD, &f), "window: the Blackwell VF-count window"),
	      "windows whose second read is not 8 bytes after the first were counted: %s", err);

	/* Patched with different counts is still two windows; a value outside 1 to 4 is not a patched window. */
	obj_defaults();
	of.bw[0] = BW_A;
	of.bw[1] = BW_B;
	of.bw_vfs[0] = 4;
	of.bw_vfs[1] = 2;
	build_obj();
	CHECK(admit_bw("blackwell-vf-count-1", objimg, obj_len, GS_ADA_ANY, &f) == 0 && f.state == 1 && f.vf_count == 4 &&
	      admit_bw("blackwell-vf-count-2", objimg, obj_len, GS_ADA_ANY, &f) == 0 && f.state == 1 && f.vf_count == 2,
	      "patched windows with counts 4 and 2 were not both located: %s", err);
	CHECK(refused(admit_bw("blackwell-vf-count-2", objimg, obj_len, GS_ADA_FORWARD, &f), "already at output state"),
	      "a patched window was applied again: %s", err);
	of.bw_vfs[1] = 17;
	build_obj();
	CHECK(refused(admit_bw("blackwell-vf-count-1", objimg, obj_len, GS_ADA_FORWARD, &f), "unique: 1 "), "a count of 17 was taken as a patched window: %s", err);
}

/* ------------------------------------------------------------ real builds */

static int slurp(const char *path, unsigned char **buf, size_t *len)
{
	FILE *fp = fopen(path, "rb");
	long end;

	*buf = NULL;
	if (!fp)
		return -1;
	if (fseek(fp, 0, SEEK_END) != 0 || (end = ftell(fp)) <= 0 || fseek(fp, 0, SEEK_SET) != 0) {
		fclose(fp);
		return -1;
	}
	*buf = malloc((size_t)end);
	if (!*buf || fread(*buf, 1, (size_t)end, fp) != (size_t)end) {
		free(*buf);
		*buf = NULL;
		fclose(fp);
		return -1;
	}
	fclose(fp);
	*len = (size_t)end;
	return 0;
}

/* Runs the named rows forward on `buf` in place: each is the row admitted, its stock bytes are the
 * file's, and the edit changes exactly the reported site bytes, at least one of them. */
static void vendor_steps(const char *ver, const char *what, unsigned char *buf, size_t size, const char *const *steps,
			 size_t nsteps)
{
	unsigned char *orig = malloc(size);
	size_t k, i;

	CHECK(orig != NULL, "allocation failed");
	if (!orig)
		return;
	for (k = 0; k < nsteps; k++) {
		struct gs_ada_found f;
		size_t changed = 0;

		memcpy(orig, buf, size);
		CHECK(admit(buf, size, GS_ADA_FORWARD, &f) == 0 && f.row && !strcmp(f.row->name, steps[k]) && f.state == 0,
		      "%s %s: %s not admitted forward: %s", ver, what, steps[k], err);
		if (!f.row || strcmp(f.row->name, steps[k]) || f.state != 0)
			break;
		CHECK(gs_ada_edit(&f, buf, size, fresh(), sizeof(err)) == 0, "%s %s: %s edit failed: %s", ver, what, steps[k], err);
		CHECK(diff_violations(orig, buf, size, &f) == 0, "%s %s: %s changed bytes other than its site", ver, what, steps[k]);
		for (i = 0; i < f.width; i++)
			changed += orig[f.site + i] != buf[f.site + i];
		CHECK(changed > 0, "%s %s: %s changed no byte", ver, what, steps[k]);
	}
	free(orig);
}

/* Runs the named rows outside the chain forward on `buf` in place, each admitted by name, as vendor_steps does; ada-slot
 * also changes its heap term, which must be the one formula pair in the file. A second admission of each says already at
 * output state. */
static void vendor_named(const char *ver, const char *what, unsigned char *buf, size_t size, const char *const *rows,
			 size_t nrows)
{
	unsigned char *orig = malloc(size);
	size_t k;

	CHECK(orig != NULL, "allocation failed");
	if (!orig)
		return;
	for (k = 0; k < nrows; k++) {
		struct gs_ada_found f;

		memcpy(orig, buf, size);
		memset(&f, 0, sizeof(f));
		CHECK(gs_ada_admit_row(rows[k], buf, size, GS_ADA_FORWARD, &f, fresh(), sizeof(err)) == 0 && f.state == 0,
		      "%s %s: %s not admitted by name: %s", ver, what, rows[k], err);
		if (f.state != 0 || !f.row)
			continue;
		CHECK(gs_ada_edit(&f, buf, size, fresh(), sizeof(err)) == 0, "%s %s: %s edit failed: %s", ver, what, rows[k], err);
		if (!strcmp(rows[k], "ada-slot")) {
			static const char pair[] = "\x48\x2b\x83\x58\x03\x00\x00\x48\x2b\x83\x60\x03\x00\x00";
			const unsigned char *p = orig, *hit = NULL;
			size_t pairs = 0;

			while ((p = memmem(p, size - (size_t)(p - orig), pair, SL_PAIR)) != NULL) {
				hit = hit ? hit : p;
				pairs++;
				p++;
			}
			CHECK(pairs == 1, "%s %s: %zu formula pairs (want 1)", ver, what, pairs);
			CHECK(hit && slot_edit_exact(orig, buf, size, &f, (size_t)(hit - orig)),
			      "%s %s: ada-slot did not change exactly its branch and its heap term", ver, what);
		} else if (!strcmp(rows[k], "display-idx39")) {
			CHECK(idx39_edit_exact(orig, buf, size, &f),
			      "%s %s: display-idx39 did not change exactly its call and the type of its relocation", ver, what);
		} else {
			CHECK(diff_violations(orig, buf, size, &f) == 0 && memcmp(orig + f.site, buf + f.site, f.width),
			      "%s %s: %s did not change exactly its site bytes", ver, what, rows[k]);
		}
		memset(&f, 0, sizeof(f));
		CHECK(gs_ada_admit_row(rows[k], buf, size, GS_ADA_FORWARD, &f, fresh(), sizeof(err)) < 0 &&
		      strstr(err, "already at output state"), "%s %s: %s applied twice: %s", ver, what, rows[k], err);
	}
	free(orig);
}

static int by_name(const void *a, const void *b)
{
	return strcmp(*(char *const *)a, *(char *const *)b);
}

/* Real builds, when GS_VENDOR_BUILDS names a directory holding one directory per version; without it the check says it was skipped. */
static void vendor_builds(void)
{
	static const char *const on_object[] = { "module-gate", "vf-count", "ada-placement" };
	static const char *const named_rows[] = { "ada-slot", "display-idx39" };
	const char *dir = getenv("GS_VENDOR_BUILDS");
	char *vers[64], path[1024], summary[1024] = "";
	size_t nvers = 0, i;
	struct dirent *de;
	DIR *d;

	if (!dir || !*dir) {
		printf("test_patch_ada: vendor builds skipped: GS_VENDOR_BUILDS is not set\n");
		return;
	}
	d = opendir(dir);
	if (!d) {
		printf("test_patch_ada: vendor builds skipped: cannot open %s\n", dir);
		return;
	}
	while ((de = readdir(d)) != NULL && nvers < sizeof(vers) / sizeof(vers[0]))
		if (de->d_name[0] != '.' && (vers[nvers] = strdup(de->d_name)))
			nvers++;
	closedir(d);
	qsort(vers, nvers, sizeof(vers[0]), by_name);
	for (i = 0; i < nvers; i++) {
		unsigned char *obj;
		size_t osize;

		snprintf(path, sizeof(path), "%s/%s/nv-kernel.o_binary", dir, vers[i]);
		if (slurp(path, &obj, &osize) == 0) {
			size_t used = strlen(summary);

			vendor_steps(vers[i], "object", obj, osize, on_object, 3);
			vendor_named(vers[i], "object", obj, osize, named_rows, 2);
			snprintf(summary + used, sizeof(summary) - used, " %s", vers[i]);
			free(obj);
		}
		free(vers[i]);
	}
	if (*summary)
		printf("test_patch_ada: vendor builds checked:%s\n", summary);
}

/* ------------------------------------------------------------------- the CLI */

/* Runs cmd through a shell and returns its exit status, with combined output in out. */
static int run(const char *cmd, char *out, size_t outlen)
{
	FILE *p;
	size_t n = 0;
	int status;

	out[0] = '\0';
	p = popen(cmd, "r");
	if (!p)
		return -1;
	while (n + 1 < outlen && fgets(out + n, (int)(outlen - n), p) != NULL)
		n += strlen(out + n);
	status = pclose(p);
	return status < 0 || !WIFEXITED(status) ? -1 : WEXITSTATUS(status);
}

/* The value of the report line `key=` (at the start of a line), copied into dst; "" when absent. */
static const char *report(const char *out, const char *key, char *dst, size_t n)
{
	const char *p = out;
	size_t klen = strlen(key);

	dst[0] = '\0';
	while ((p = strstr(p, key)) != NULL) {
		if ((p == out || p[-1] == '\n') && p[klen] == '=') {
			size_t len = strcspn(p + klen + 1, "\n");

			snprintf(dst, n, "%.*s", (int)len, p + klen + 1);
			return dst;
		}
		p += klen;
	}
	return dst;
}

static int writes(const char *path, const unsigned char *data, size_t n)
{
	FILE *fp = fopen(path, "wb");
	int ok;

	if (!fp)
		return -1;
	ok = fwrite(data, 1, n, fp) == n;
	return fclose(fp) == 0 && ok ? 0 : -1;
}

/* The patcher binary is exercised only when it exists; make check builds it first. */
/* The Blackwell rows through the CLI: named only, the VF count given, the report keys. */
static void cli_blackwell(const char *bin, const char *dir)
{
	char in[300], o1[300], o2[300], cmd[1400], out[4096], v[256];
	size_t k;

	snprintf(in, sizeof(in), "%s/bwin", dir);
	snprintf(o1, sizeof(o1), "%s/bw1", dir);
	snprintf(o2, sizeof(o2), "%s/bw2", dir);
	obj_defaults();
	of.patched_gate = of.patched_vf = 1;
	of.bw[0] = BW_A;
	of.bw[1] = BW_B;
	build_obj();
	CHECK(writes(in, objimg, obj_len) == 0, "writing the Blackwell object failed");
	snprintf(cmd, sizeof(cmd), "%s ada apply %s %s --row blackwell-vf-count-1 --vf-count 3 2>&1", bin, in, o1);
	CHECK(run(cmd, out, sizeof(out)) == 0 && !strcmp(report(out, "revision", v, sizeof(v)), "blackwell-vf-count-1") &&
	      !strcmp(report(out, "patched", v, sizeof(v)), "1") && !strcmp(report(out, "vf_count", v, sizeof(v)), "3") &&
	      !strcmp(report(out, "file_offset", v, sizeof(v)), "0x2f0"),
	      "ada apply --row blackwell-vf-count-1 --vf-count 3 did not report the row patched with 3 at 0x2f0: %s", out);
	snprintf(cmd, sizeof(cmd), "%s ada apply %s %s --row blackwell-vf-count-2 --vf-count 3 2>&1", bin, o1, o2);
	CHECK(run(cmd, out, sizeof(out)) == 0 && !strcmp(report(out, "revision", v, sizeof(v)), "blackwell-vf-count-2"),
	      "the second row did not apply: %s", out);
	snprintf(cmd, sizeof(cmd), "%s ada inspect %s --row blackwell-vf-count-2 2>&1", bin, o2);
	CHECK(run(cmd, out, sizeof(out)) == 0 && !strcmp(report(out, "vf_count", v, sizeof(v)), "3") &&
	      !strcmp(report(out, "patched", v, sizeof(v)), "1"), "inspect did not report the written count: %s", out);
	/* The chain never selects them: with the gate and vf-count done, an unnamed apply finds nothing to apply. */
	snprintf(cmd, sizeof(cmd), "%s ada apply %s %s.x 2>&1", bin, in, o1);
	k = (size_t)run(cmd, out, sizeof(out));
	CHECK(k == 3 && strstr(out, "blackwell") == NULL, "an unnamed apply touched or named a Blackwell row: %s", out);
	snprintf(cmd, sizeof(cmd), "%s ada apply %s %s.y --row blackwell-vf-count-1 --vf-count 17 2>&1", bin, in, o1);
	CHECK(run(cmd, out, sizeof(out)) == 2, "a VF count of 17 did not exit 2: %s", out);
	snprintf(cmd, sizeof(cmd), "%s ada apply %s %s.y --vf-count 2 2>&1", bin, in, o1);
	CHECK(run(cmd, out, sizeof(out)) == 2, "--vf-count without --row did not exit 2: %s", out);
	snprintf(cmd, sizeof(cmd), "%s ada apply %s %s.y --row nosuch 2>&1", bin, in, o1);
	CHECK(run(cmd, out, sizeof(out)) == 3 && strstr(out, "no revision named nosuch") != NULL,
	      "an unknown row was not refused: %s", out);
}

static void cli(void)
{
	const char *bin = getenv("GS_PATCH_BIN");
	char dir[256], in[300], o1[300], o2[300], cmd[1400], out[4096], v[256], w[256];
	unsigned char data[64], *got;
	size_t i, gotlen, lines;
	const char *p;

	if (!bin || !*bin)
		bin = "driver/geforce-sriov-patch";
	if (access(bin, X_OK) != 0) {
		printf("test_patch_ada: CLI checks skipped: %s is not built\n", bin);
		return;
	}
	gs_test_template(dir, sizeof(dir), "gs-ada-cli-XXXXXX");
	if (!mkdtemp(dir)) {
		CHECK(0, "mkdtemp failed");
		return;
	}
	snprintf(in, sizeof(in), "%s/in", dir);
	snprintf(o1, sizeof(o1), "%s/o1", dir);
	snprintf(o2, sizeof(o2), "%s/o2", dir);

	/* Usage: exit 2. The revert and list verbs of the removed digest layer are not verbs. */
	snprintf(cmd, sizeof(cmd), "%s ada 2>&1", bin);
	CHECK(run(cmd, out, sizeof(out)) == 2, "ada without a subcommand did not exit 2: %s", out);
	snprintf(cmd, sizeof(cmd), "%s ada revert %s %s 2>&1", bin, in, o1);
	CHECK(run(cmd, out, sizeof(out)) == 2, "ada revert did not exit 2: %s", out);
	snprintf(cmd, sizeof(cmd), "%s display list 2>&1", bin);
	CHECK(run(cmd, out, sizeof(out)) == 2, "display list did not exit 2: %s", out);

	/* ada list: one `<name>: <artifact>` line per row, in table order, and no digest. */
	snprintf(cmd, sizeof(cmd), "%s ada list 2>&1", bin);
	CHECK(run(cmd, out, sizeof(out)) == 0, "ada list did not exit 0: %s", out);
	for (i = 0, lines = 0, p = out; i < gs_ada_revision_count(); i++) {
		const struct gs_ada_revision *r = gs_ada_revision_at(i);
		size_t len = strlen(r->name) + 2 + strlen(r->artifact);

		lines += !strncmp(p, r->name, strlen(r->name)) && !strncmp(p + strlen(r->name), ": ", 2) &&
			 !strncmp(p + strlen(r->name) + 2, r->artifact, strlen(r->artifact)) && p[len] == '\n';
		p += len + 1;
	}
	CHECK(lines == gs_ada_revision_count() && *p == '\0', "ada list is not '<name>: <artifact>' per row: %s", out);

	/* A file that is neither kind: exit 3 with the anchor message, no report and no output file. */
	for (i = 0; i < sizeof(data); i++)
		data[i] = (unsigned char)(i * 37u + 0x5au);
	CHECK(writes(in, data, sizeof(data)) == 0, "writing the synthetic input failed");
	snprintf(cmd, sizeof(cmd), "%s ada inspect %s 2>&1", bin, in);
	CHECK(run(cmd, out, sizeof(out)) == 3, "ada inspect of a foreign file did not exit 3: %s", out);
	CHECK(strstr(out, "geforce-sriov-patch: anchor ada.unknown: this file is neither a NVIDIA host object nor a vGPU plugin") != NULL,
	      "ada inspect did not name the anchor: %s", out);
	CHECK(strstr(out, "revision=") == NULL, "ada inspect printed a report for a refused input: %s", out);
	snprintf(cmd, sizeof(cmd), "%s ada apply %s %s 2>&1", bin, in, o1);
	CHECK(run(cmd, out, sizeof(out)) == 3, "ada apply of a foreign file did not exit 3: %s", out);
	CHECK(access(o1, F_OK) != 0, "ada apply created an output file for a refused input");
	snprintf(cmd, sizeof(cmd), "%s ada inspect %s.missing 2>&1", bin, in);
	CHECK(run(cmd, out, sizeof(out)) == 1, "ada inspect of a missing file did not exit 1: %s", out);

	/* A host object goes through the locators end to end: inspect with the containing function, apply, then the next row. */
	obj_defaults();
	build_obj();
	CHECK(writes(in, objimg, obj_len) == 0, "writing the synthetic object failed");
	snprintf(cmd, sizeof(cmd), "%s ada inspect %s 2>&1", bin, in);
	CHECK(run(cmd, out, sizeof(out)) == 0, "ada inspect of a synthetic object did not exit 0: %s", out);
	CHECK(!strcmp(report(out, "revision", v, sizeof(v)), "module-gate") && !strcmp(report(out, "patched", v, sizeof(v)), "0") &&
	      !strcmp(report(out, "file_offset", v, sizeof(v)), "0x247"), "inspect did not report module-gate, unpatched, at 0x247: %s", out);
	CHECK(!strcmp(report(out, "function", v, sizeof(v)), "rm_is_supported_device") &&
	      !strcmp(report(out, "function_offset", v, sizeof(v)), "0x7"), "inspect did not report the containing function: %s", out);
	CHECK(report(out, "input_sha256", v, sizeof(v))[0] && !strcmp(v, report(out, "output_sha256", w, sizeof(w))),
	      "inspect did not report equal input and output digests: %s", out);
	CHECK(strstr(out, "admission=") == NULL && strstr(out, "state=") == NULL && strstr(out, "divisor=") == NULL,
	      "inspect printed a removed or unset key: %s", out);
	snprintf(cmd, sizeof(cmd), "%s ada apply %s %s 2>&1", bin, in, o1);
	CHECK(run(cmd, out, sizeof(out)) == 0 && !strcmp(report(out, "revision", v, sizeof(v)), "module-gate") &&
	      !strcmp(report(out, "patched", v, sizeof(v)), "1"), "ada apply of a synthetic object did not report module-gate patched: %s", out);
	report(out, "input_sha256", v, sizeof(v));
	CHECK(v[0] && strcmp(v, report(out, "output_sha256", w, sizeof(w))), "apply reported equal input and output digests: %s", out);
	CHECK(slurp(o1, &got, &gotlen) == 0 && gotlen == obj_len, "the output file is missing or has another size");
	if (got) {
		char hex[65];

		gs_sha256(got, gotlen, SIZE_MAX, hex);
		CHECK(!strcmp(hex, w), "output_sha256 is not the digest of the output file");
		CHECK(got[0x247] == 0x90 && got[0x248] == 0x90, "the output file does not carry the rewrite at the reported offset");
		free(got);
	}
	snprintf(cmd, sizeof(cmd), "%s ada apply %s %s 2>&1", bin, o1, o2);
	CHECK(run(cmd, out, sizeof(out)) == 0 && !strcmp(report(out, "revision", v, sizeof(v)), "vf-count"),
	      "the gated object was not taken by vf-count: %s", out);

	/* The retired plugin rows and their option are gone: --row plugin-div4 names no row (exit 3, no output file), and
	 * --divisor is not an option (usage, exit 2). */
	snprintf(cmd, sizeof(cmd), "rm -f %s; %s ada apply %s %s --row plugin-div4 2>&1", o2, bin, in, o2);
	CHECK(run(cmd, out, sizeof(out)) == 3 && strstr(out, "no revision named plugin-div4") != NULL && access(o2, F_OK) != 0,
	      "--row plugin-div4 was not refused as an unknown row: %s", out);
	snprintf(cmd, sizeof(cmd), "%s ada apply %s %s --row plugin-mixed 2>&1", bin, in, o2);
	CHECK(run(cmd, out, sizeof(out)) == 3 && strstr(out, "no revision named plugin-mixed") != NULL,
	      "--row plugin-mixed was not refused as an unknown row: %s", out);
	snprintf(cmd, sizeof(cmd), "%s ada apply %s %s --row ada-slot --divisor 4 2>&1", bin, in, o2);
	CHECK(run(cmd, out, sizeof(out)) == 2 && access(o2, F_OK) != 0, "--divisor was not a usage error: %s", out);

	cli_blackwell(bin, dir);
	snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
	CHECK(run(cmd, out, sizeof(out)) == 0, "removing the temporary directory failed");
}

int main(void)
{
	table_shape();
	if (failures) {
		printf("test_patch_ada: %d checks, %d failures\n", checks, failures);
		return 1;
	}
	object_locators();
	placement_synthetic();
	slot_synthetic();
	idx39_synthetic();
	blackwell_synthetic();
	vendor_builds();
	cli();
	printf("test_patch_ada: %d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
