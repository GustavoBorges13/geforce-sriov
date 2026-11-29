/* SPDX-License-Identifier: MIT */
#ifndef GS_ADA_H
#define GS_ADA_H
#include <stddef.h>

#include "../include/gs_devices.h"
/* One byte revision of 1 to 16 bytes at its site in a NVIDIA host object or plugin (plugin-gr-caps also writes a
 * trampoline and a segment size, grcaps.h). The row names it; the site and the bytes are found in the file in
 * hand by the row's locator (ada.c). */
struct gs_ada_revision {
	const char *name;     /* short stable identifier, e.g. "module-gate" */
	const char *artifact; /* what the row does, and to which kind of file */
};

size_t gs_ada_revision_count(void);
/* Returns NULL when index is out of range. */
const struct gs_ada_revision *gs_ada_revision_at(size_t index);

/* Lookup direction for gs_ada_admit. Consecutive rows may chain: one row's output is the next
 * row's input, so the direction decides which row is selected. */
enum { GS_ADA_ANY = 0, GS_ADA_FORWARD = 1 };

/* One admitted edit: the table row plus the located site and byte pair. */
struct gs_ada_found {
	const struct gs_ada_revision *row;
	int state;         /* 0 = the file is at the row's input, 1 = at its output */
	size_t site;       /* file offset of the first changed byte */
	unsigned width;    /* bytes written at site, 1 to 16 */
	unsigned char old_bytes[16]; /* read only up to width */
	unsigned char new_bytes[16]; /* read only up to width */
	const char *function;        /* containing symbol, NULL when unknown */
	size_t function_offset;      /* site relative to that symbol */
	unsigned vf_count;           /* blackwell-vf-count-N: VF count the site loads (written, or found when patched), else 0 */
};

/* The Blackwell VF-count rows are not part of the chain: gs_ada_admit never selects them. They are
 * admitted by name with gs_ada_admit_row, and only a build for a selected Blackwell card applies them. */
/* The VF count a Blackwell row may write: 1 to GS_BW_VF_MAX, the CLI's GS_VFS_MAX (the count is derived per card below it);
 * GS_BW_VF_DEFAULT, the CLI's GS_DEFAULT_VFS, when none is given. One limit: include/gs_devices.h. */
#define GS_BW_VF_MAX ((int)GS_VFS_MAX)
#define GS_BW_VF_DEFAULT GS_DEFAULT_VFS
int gs_ada_admit_row(const char *name, const unsigned char *, size_t, int, struct gs_ada_found *, char *, size_t);
/* Sets the VF count a state-0 Blackwell row writes (1 to GS_BW_VF_MAX; default GS_BW_VF_DEFAULT). */
int gs_ada_set_vf_count(struct gs_ada_found *, unsigned, char *, size_t);

/* Admits one edit for this file. Every row's locator is tried; the first row in table order in
 * the requested state is used (the table is an ordered chain). ANY reports the first row at its
 * input, else the last row at its output. A row whose code is not found exactly once refuses
 * with "anchor ada.<revision>: <what was not found>". */
int gs_ada_admit(const unsigned char *, size_t, int, struct gs_ada_found *, char *, size_t);
/* Same rules over a caller-supplied table, so refusals can be exercised synthetically. */
int gs_ada_admit_in(const struct gs_ada_revision *, size_t, const unsigned char *, size_t, int,
		    struct gs_ada_found *, char *, size_t);

/* Applies an admitted edit in place (state 0 only) and updates the admitted state. */
int gs_ada_edit(struct gs_ada_found *, unsigned char *, size_t, char *, size_t);
#endif
