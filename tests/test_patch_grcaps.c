/* SPDX-License-Identifier: MIT */
#define _POSIX_C_SOURCE 200809L
#include "ada.h"
#include "grcaps.h"
#include "tmpdir.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
/* The plugin row plugin-gr-caps (driver/grcaps.c, admitted by name in driver/ada.c) on synthetic plugins: a small ET_DYN image with
 * three PT_LOAD headers, the byte signature in the executable one, a helper to call and zero padding after it. No NVIDIA file.
 *   call_shape    the call is redirected to a 12-byte trampoline at the end of the code segment, which takes the padding in;
 *                 nothing else changes; a second forward admission says already at output state, and ANY reports patched.
 *   vector_shape  the inlined copy: the store becomes a jump and a nop to a 16-aligned trampoline that has it, clears the bit and
 *                 jumps back; a decoy elsewhere is not a site.
 *   refusals      no site, two sites, a writable segment, too little padding: refused with the row name and the reason, and a
 *                 file that is not a shared object is not this row's input.
 *   cli           the built driver/geforce-sriov-patch: ada apply and inspect --row plugin-gr-caps. */
static int failures, checks;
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

#define ROW "plugin-gr-caps"
#define IMG_LEN 0x4000u
#define SIG_AT 0x1100u
#define HELPER 0x1800u

static char *fresh(void)
{
	err[0] = '\0';
	return err;
}

static int refused(int rc, const char *why)
{
	return rc < 0 && strstr(err, why) != NULL;
}

static int admit(const unsigned char *data, int mode, struct gs_ada_found *f)
{
	memset(f, 0, sizeof(*f));
	return gs_ada_admit_row(ROW, data, IMG_LEN, mode, f, fresh(), sizeof(err));
}

static void put(unsigned char *p, uint64_t v, int n)
{
	for (int i = 0; i < n; i++)
		p[i] = (unsigned char)(v >> (8 * i));
}

static void phdr(unsigned char *img, int i, uint32_t flags, uint64_t off, uint64_t filesz, uint64_t memsz)
{
	unsigned char *h = img + 0x40 + 0x38 * i;

	put(h, 1, 4);
	put(h + 4, flags, 4);
	put(h + 8, off, 8);
	put(h + 0x10, off, 8); /* vaddr == offset */
	put(h + 0x20, filesz, 8);
	put(h + 0x28, memsz, 8);
}

/* The code segment holds filesz bytes from 0x1000, so the padding is what is left of its page; the signature is there when sig is set. */
static unsigned char *image(int sig, unsigned filesz)
{
	unsigned char *img = calloc(1, IMG_LEN);
	size_t n;
	const unsigned char *s = gs_grcaps_signature(&n);

	if (!img)
		exit(2);
	memcpy(img, "\x7f" "ELF\2\1\1", 7);
	put(img + 0x10, 3, 2);    /* ET_DYN */
	put(img + 0x12, 0x3e, 2);
	put(img + 0x20, 0x40, 8); /* e_phoff */
	put(img + 0x36, 0x38, 2); /* e_phentsize */
	put(img + 0x38, 3, 2);    /* e_phnum */
	phdr(img, 0, 4, 0, 0x1000, 0x1000);
	phdr(img, 1, 5, 0x1000, filesz, filesz);
	phdr(img, 2, 6, IMG_LEN, 0, 0x100);
	if (sig) {
		memcpy(img + SIG_AT, s, n);
		put(img + SIG_AT + n, HELPER - (SIG_AT + n + 4), 4); /* the call's rel32 */
	}
	return img;
}

/* Admitted forward and edited; the edit changed the site to the reported bytes, the trampoline and the segment sizes, nothing else. */
static void call_shape(void)
{
	unsigned char *img = image(1, 0x2800), *work = image(1, 0x2800);
	struct gs_ada_found f;
	size_t n, diff = 0, outside = 0;

	gs_grcaps_signature(&n);
	CHECK(admit(work, GS_ADA_FORWARD, &f) == 0 && f.state == 0 && f.site == SIG_AT + n - 1 && f.width == 5 &&
	      f.old_bytes[0] == 0xe8 && f.new_bytes[0] == 0xe8, "call: admitted: %s", err);
	CHECK(gs_ada_edit(&f, work, IMG_LEN, fresh(), sizeof(err)) == 0 && f.state == 1, "call: edit: %s", err);
	for (size_t i = 0; i < IMG_LEN; i++) {
		int in = (i >= f.site && i < f.site + f.width) || (i >= 0x3800 && i < 0x380c) || (i >= 0x78 + 0x20 && i < 0x78 + 0x30);

		diff += img[i] != work[i];
		outside += !in && img[i] != work[i];
	}
	CHECK(outside == 0 && diff > 0 && diff <= 4 + 12 + 4, "call: %zu bytes differ, %zu outside the site, trampoline and sizes", diff, outside);
	CHECK(memcmp(work + f.site, f.new_bytes, f.width) == 0 && work[0x3800] == 0x57 && work[0x3801] == 0xe8 &&
	      work[0x40 + 0x38 + 0x20 + 1] == 0x30 && work[0x40 + 0x38 + 0x28 + 1] == 0x30, "call: the trampoline is not at the end of the segment");
	CHECK(gs_ada_edit(&f, work, IMG_LEN, fresh(), sizeof(err)) < 0, "call: a second edit was accepted");
	CHECK(refused(admit(work, GS_ADA_FORWARD, &f), "anchor ada." ROW ": already at output state"), "call: second forward: %s", err);
	CHECK(admit(work, GS_ADA_ANY, &f) == 0 && f.state == 1 && f.site == SIG_AT + n - 1, "call: patched not recognized: %s", err);
	/* An admission of another file is not applied to this one. */
	memcpy(work, img, IMG_LEN);
	CHECK(admit(work, GS_ADA_FORWARD, &f) == 0, "call: admitted again: %s", err);
	f.site++;
	CHECK(refused(gs_ada_edit(&f, work, IMG_LEN, fresh(), sizeof(err)), "not the one its site was found in") &&
	      memcmp(work, img, IMG_LEN) == 0, "call: a stale admission was applied: %s", err);
	free(img);
	free(work);
}

static void vector_shape(void)
{
	static const unsigned char load_[] = { 0xf3, 0x0f, 0x6f, 0x87, 0x68, 0x0d, 0x00, 0x00 }, store[] = { 0x0f, 0x11, 0x87, 0x64, 0x02, 0x01, 0x00 },
				   decoy[] = { 0x48, 0x81, 0xc7, 0x6c, 0x02, 0x01, 0x00 };
	unsigned char *img = image(0, 0x2800);
	struct gs_ada_found f;

	memcpy(img + 0x1100, load_, sizeof(load_));
	memcpy(img + 0x1140, store, sizeof(store));
	memcpy(img + 0x1200, decoy, sizeof(decoy));
	CHECK(admit(img, GS_ADA_FORWARD, &f) == 0 && f.site == 0x1140 && f.width == 7, "vector: %s", err);
	CHECK(gs_ada_edit(&f, img, IMG_LEN, fresh(), sizeof(err)) == 0, "vector: edit: %s", err);
	CHECK(img[0x1140] == 0xe9 && img[0x1145] == 0x66 && img[0x1146] == 0x90 && memcmp(img + 0x3800, store, sizeof(store)) == 0 &&
	      img[0x3807] == 0x80 && img[0x3808] == 0xa7 && img[0x380d] == 0xfb && img[0x380e] == 0xe9,
	      "vector: the trampoline is not at the 16-aligned end of the segment");
	CHECK(memcmp(img + 0x1200, decoy, sizeof(decoy)) == 0, "vector: the decoy was touched");
	CHECK(refused(admit(img, GS_ADA_FORWARD, &f), "already at output state"), "vector twice: %s", err);
	CHECK(admit(img, GS_ADA_ANY, &f) == 0 && f.state == 1 && f.site == 0x1140, "vector: patched not recognized: %s", err);
	free(img);
}

static void refusals(void)
{
	unsigned char *img = image(0, 0x2800);
	struct gs_ada_found f;
	size_t n;
	const unsigned char *s = gs_grcaps_signature(&n);

	CHECK(refused(admit(img, GS_ADA_FORWARD, &f), "anchor ada." ROW ": sig-absent:origin"), "no site: %s", err);
	free(img);
	img = image(1, 0x2800);
	memcpy(img + 0x1300, s, n);
	CHECK(refused(admit(img, GS_ADA_FORWARD, &f), "sig-ambiguous:origin (2 hits"), "two sites: %s", err);
	free(img);
	img = image(1, 0x2ff8);
	CHECK(refused(admit(img, GS_ADA_FORWARD, &f), "cave-size:8 bytes"), "little padding: %s", err);
	free(img);
	img = image(1, 0x2800);
	put(img + 0x40 + 0x38 + 4, 7, 4); /* the code segment is writable */
	CHECK(refused(admit(img, GS_ADA_FORWARD, &f), "rx-segment-shape"), "writable segment: %s", err);
	put(img + 0x40 + 0x38 + 4, 5, 4);
	put(img + 0x10, 1, 2); /* ET_REL: not a plugin */
	CHECK(refused(admit(img, GS_ADA_FORWARD, &f), "anchor ada.unknown"), "not a shared object: %s", err);
	free(img);
}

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

static void cli(void)
{
	const char *bin = getenv("GS_PATCH_BIN");
	char dir[256], in[300], o1[300], cmd[1400], out[4096];
	unsigned char *img = image(1, 0x2800);
	FILE *f;

	if (!bin || !*bin)
		bin = "driver/geforce-sriov-patch";
	if (access(bin, X_OK) != 0) {
		printf("test_patch_grcaps: CLI checks skipped: %s is not built\n", bin);
		free(img);
		return;
	}
	gs_test_template(dir, sizeof(dir), "gs-grcaps-cli-XXXXXX");
	if (!mkdtemp(dir)) {
		CHECK(0, "mkdtemp failed");
		free(img);
		return;
	}
	snprintf(in, sizeof(in), "%s/plugin", dir);
	snprintf(o1, sizeof(o1), "%s/patched", dir);
	f = fopen(in, "wb");
	CHECK(f && fwrite(img, 1, IMG_LEN, f) == IMG_LEN && fclose(f) == 0, "cli: input written");
	snprintf(cmd, sizeof(cmd), "'%s' ada inspect '%s' --row " ROW " 2>&1", bin, in);
	CHECK(run(cmd, out, sizeof(out)) == 0 && strstr(out, "revision=" ROW "\npatched=0\n"), "cli: inspect stock: %s", out);
	snprintf(cmd, sizeof(cmd), "'%s' ada apply '%s' '%s' --row " ROW " 2>&1", bin, in, o1);
	CHECK(run(cmd, out, sizeof(out)) == 0 && strstr(out, "revision=" ROW "\npatched=1\n") && access(o1, F_OK) == 0, "cli: apply: %s", out);
	snprintf(cmd, sizeof(cmd), "'%s' ada inspect '%s' --row " ROW " 2>&1", bin, o1);
	CHECK(run(cmd, out, sizeof(out)) == 0 && strstr(out, "patched=1\n"), "cli: inspect patched: %s", out);
	snprintf(cmd, sizeof(cmd), "'%s' ada apply '%s' '%s.again' --row " ROW " 2>&1", bin, o1, o1);
	CHECK(run(cmd, out, sizeof(out)) == 3 && strstr(out, "already at output state"), "cli: apply twice: %s", out);
	snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
	CHECK(system(cmd) == 0, "cli: cleanup");
	free(img);
}

int main(void)
{
	call_shape();
	vector_shape();
	refusals();
	cli();
	if (failures) {
		fprintf(stderr, "test_patch_grcaps: %d of %d checks failed\n", failures, checks);
		return 1;
	}
	printf("test_patch_grcaps: %d checks passed\n", checks);
	return 0;
}
