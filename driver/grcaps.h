/* SPDX-License-Identifier: MIT */
/*
 * The locator of the plugin row plugin-gr-caps (ada.c): NVIDIA's vGPU plugin without the guest OpenGL frame holds.
 *
 * A VF's guest RM copies the 23-byte GR caps table out of the VGPU_STATIC_DATA blob the host plugin sends; the guest GL driver turns
 * bit 2 of byte 1 into the gate of its DELAY emitter, which holds a frame for 311 ms. The row clears that bit in the host's copy of
 * the table: one call (or store) redirected to a trampoline in the zero padding after the code segment, which the segment then
 * takes in up to its page end.
 */
#ifndef GS_GRCAPS_H
#define GS_GRCAPS_H
#include <stddef.h>
#include <stdint.h>

/* The site of the row in one plugin image, and what the row writes there. */
struct gs_grcaps_site {
	int state;                   /* 0 = stock, 1 = already patched */
	size_t site;                 /* file offset of the redirected call (5 bytes) or store (7 bytes) */
	unsigned width;              /* 5 or 7 */
	unsigned char old_bytes[7];  /* the bytes at site now */
	unsigned char new_bytes[7];  /* the bytes the row writes at site (equal to old_bytes when patched) */
	size_t cave;                 /* state 0: file offset of the trampoline */
	unsigned cave_len;           /* 12 (call) or 19 (vector) */
	unsigned char cave_bytes[19];
	size_t phdr;                 /* state 0: file offset of the code segment's program header */
	uint64_t filesz;             /* state 0: its new p_filesz and p_memsz */
};

/*
 * Finds the one site in img, or returns -1 with the reason in why (not-elf-x86_64, sig-absent, sig-ambiguous, sig-mislocated,
 * rx-segment-shape, call-target, cave-size, cave-not-empty). No digest, size or address of a build is assumed: the site, its
 * segment and the padding are found in the image.
 */
int gs_grcaps_locate(const unsigned char *img, size_t len, struct gs_grcaps_site *s, char *why, size_t wlen);
/* Writes a located state-0 site into img: the trampoline, the redirect and the two segment sizes. */
void gs_grcaps_write(unsigned char *img, const struct gs_grcaps_site *s);

/* The byte window that ends in the opcode of the call the row redirects, for tests that build an image. */
const unsigned char *gs_grcaps_signature(size_t *len);
#endif
