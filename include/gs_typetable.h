/* SPDX-License-Identifier: MIT */
/*
 * The vGPU type table nvidia-vgpud reads (src/typetable.c, D150).
 *
 * NVIDIA's vgpuConfig.xml offers, for each presented identity (one <pgpu> section: RTX A6000 2230/0 for Ampere, RTX 6000 Ada
 * 26b1/0 for Ada, RTX PRO 6000 Blackwell 2bb5/204e for Blackwell; gs_targets[]), the types of that 48 or 96 GB board. Every
 * <supportedVgpu> entry carries its own signature, and the daemon refuses an entry whose bytes were changed, but an entry
 * left out is simply not offered (measured, BW-TESTS T14).
 *
 * One section per card memory class (D171): each selected GPU is presented to nvidia-vgpud with the subsystem
 * gs_presented_subsystem() of its own memory (0x1000 + whole GiB), and the generated table replaces the identity's section of
 * NVIDIA's file with one copy per distinct (identity, presented subsystem) among the selected GPUs: the same bytes with that
 * subsystemId, without the <supportedVgpu> entries whose type does not fit that memory (gs_card_fits_mib()). Identical cards share
 * a section; a card with other memory (a modded one, or another model of the generation) gets its own. The sections of the other
 * identities are never touched. The presented subsystems go into the environment file of the vgpud drop-in (GS_HOOK_ENV_SUBSYSTEM
 * variables, one per GPU), written in the same step and from the same memory as the table, and only the identity hook in
 * nvidia-vgpud presents them; nvidia-smi, CUDA and the X driver read the real card.
 *
 * Each kept entry's <maxVgpus> becomes the count of the section's memory (D158/D160, gs_type_table_derive_counts()). The daemon
 * refuses an entry whose bytes changed (error 25, BW-TESTS T14) unless NVIDIA's driver carries the entry-acceptance row
 * (GS_TYPE_TABLE_ACCEPT_ROW), so the table is written only for an installed build that records that row
 * (gs_type_table_record_has_row()). Every build carries it.
 *
 * Fail loud, no fallback (owner, 2026-11-28): a table that cannot be generated as designed (a GPU's memory not readable, NVIDIA's
 * file unreadable or without the GPU's section, a section that cannot be scaled, a build without the row, a write failure) is never
 * replaced by NVIDIA's section or counts. No table is written, the cause and its fix are said and recorded, activation stops before
 * nvidia-vgpud, `check --daemon-ready` keeps nvidia-vgpud from starting, and `check` reports NOT READY.
 *
 * NVIDIA's driver keeps the types it registered first after its module loaded: a new table takes effect at the next boot (or at
 * a reload of the module with no VFs and no VMs), not at a daemon restart.
 */
#ifndef GS_TYPETABLE_H
#define GS_TYPETABLE_H

#include <stddef.h>
#include <stdio.h>

#include "gs_lifecycle.h"

/* In the state directory: the table, the record of what it leaves out and why, and the environment file of the vgpud drop-in. */
#define GS_TYPE_TABLE_NAME "vgpuConfig.xml"
#define GS_TYPE_TABLE_RECORD_NAME "type-table"
#define GS_TYPE_TABLE_ENV_NAME "vgpud-type-table.env"
/* In the run directory (this boot): what nvidia-vgpud read when it first registered the types after the module loaded. */
#define GS_TYPE_TABLE_BOOT_NAME "type-table-boot"

/* One section of the generated table: an identity of the selected GPUs at one memory class. */
struct gs_tt_section {
	unsigned int device;            /* the presented identity (gs_targets[]) */
	unsigned int source;            /* the subsystemId of NVIDIA's section of that identity (gs_targets[]), the one copied */
	unsigned int subsystem;         /* the section's subsystemId: gs_presented_subsystem() of limit_mib */
	int found;                      /* NVIDIA's table has the <pgpu> section source */
	unsigned int limit_mib;         /* the memory.total of its first GPU (by) */
	char by[GS_BDF_STR_SIZE];       /* the first GPU of the section */
	unsigned int by_card;           /* the index of that GPU in the cards given */
	unsigned int kept, dropped;     /* its <supportedVgpu> entries */
};

struct gs_tt_result {
	char *xml;                      /* the generated table (malloc); len bytes */
	size_t len;
	char *record;                   /* "section", "card" and "drop" lines (malloc), see gs_type_table_filter() */
	size_t rlen;
	struct gs_tt_section sec[GS_CFG_MAX_BDFS];
	unsigned int nsec;
};

/* The subsystem a GPU of fb_total_mib MiB memory.total is presented with (D171): 0x1000 + gs_card_mem_mib() in GiB; 0 when not known. */
unsigned int gs_presented_subsystem(unsigned int fb_total_mib);

/*
 * The generated table of NVIDIA's xml (len bytes, NUL-terminated) for the n GPUs cards (each with its device row and fb_total_mib).
 * Pure. Each identity section of the cards is replaced by its copies, one per section of out (in the order of the cards), each
 * NVIDIA's bytes with its subsystemId and without the <supportedVgpu> entries that do not fit, with the indentation and line end
 * that hold them. The record has one line per section ("section 0x2BB5/0x1010 limit 16303 by 0000:04:00.0 kept 30 dropped 24"),
 * per card ("card ADDRESS 0x2BB5/0x1010 memory 16303 kept 30 dropped 24 limit 16303 by ADDRESS") and per entry left out ("drop
 * 0x2BB5/0x1010 1530 16384 MiB: NAME"). 0; -2 with why when a card's memory is 0 (not known), the xml has no section of a card's
 * identity, or an entry's type has no readable <profileSize>; -1 when the xml has a <pgpu> or <supportedVgpu> without its end, or a
 * section to copy without its subsystemId; -ENOMEM. out holds a table only on 0.
 */
int gs_type_table_filter(const char *xml, size_t len, const struct gs_card *cards, unsigned int n, struct gs_tt_result *out, char *why,
			 size_t why_len);
void gs_type_table_free(struct gs_tt_result *r);
/*
 * The scaled counts of the section device/subsystem: one rule on every generation, each count becomes gs_type_table_fit_count() of
 * memory_total_mib, and an entry whose count is 0 or whose profile is larger than usable_mib goes (card, for the messages). Every
 * other byte of each entry stays NVIDIA's. The assertion (D158): the largest kept type has count 1, the placement anchor NVIDIA's own
 * boards have. Publication order is not judged: NVIDIA publishes its series (B, Q, A and each MIG partition) one after another, each
 * in ascending size, so count-1 entries follow the anchor in NVIDIA's own tables. Pure. 0 with *out (malloc) and *out_len; -2 refused
 * with why (no such section, an entry without <maxVgpus> or a readable profile size, no type fits, the anchor is not 1); -1 an
 * unclosed element; -ENOMEM.
 */
int gs_type_table_derive_counts(const char *xml, size_t len, unsigned int device, unsigned int subsystem, unsigned int memory_total_mib,
				unsigned int usable_mib, const char *card, char **out, size_t *out_len, char *why, size_t why_len);
/*
 * The types of the section device/subsystem of NVIDIA's xml as a card's table rows, before any boot has read the card's own: each
 * <supportedVgpu> entry in order with its profile size, NVIDIA's <maxVgpus> as instances and the Q flag (gs_vgpu_name_q()), at
 * most max. The number of rows; 0 when the section is absent or unreadable.
 */
unsigned int gs_type_table_rows(const char *xml, size_t len, unsigned int device, unsigned int subsystem, struct gs_vtype *out, unsigned int max);
/*
 * The VMs of type a card of memory_total_mib MiB (memory.total) holds: the card as sold (gs_card_mem_mib()) divided by the larger of
 * the type's profileSize and its framebuffer + fbReservation + gspHeapSize. The one rule of the table and of setup's plan; 0 when the
 * type has no readable profile size.
 */
unsigned int gs_type_table_fit_count(const char *xml, unsigned int type, unsigned int memory_total_mib);

/* The host-object row that relaxes NVIDIA's per-entry check of the type table (D155/D160), and the build record key that lists the type table's rows. */
#define GS_TYPE_TABLE_ACCEPT_ROW "type-table-accept"
#define GS_TYPE_TABLE_ROWS_KEY "type_table_rows"
/*
 * The hook: the extra module rows every driver build carries, NULL-terminated. The one place that says what the build made now
 * carries; install and rebuild pass each to the driver step (--type-table-row), which applies and records them. The list carries
 * GS_TYPE_TABLE_ACCEPT_ROW.
 */
const char *const *gs_type_table_build_rows(void);
/* 1 when the build record (a path; NULL: none) lists GS_TYPE_TABLE_ACCEPT_ROW in GS_TYPE_TABLE_ROWS_KEY: the only build a table is written for. */
int gs_type_table_record_has_row(const char *record);

/*
 * The table as cfg asks for it, in h->state_dir (GS_STATE_DIR when NULL). With a selected GPU: the table from
 * source (NVIDIA's vgpuConfig.xml), one section per memory class with its counts scaled; the record, and the environment file that
 * points nvidia-vgpud at the table and names each GPU's presented subsystem (GS_HOOK_ENV_SUBSYSTEM), each written atomically.
 * No selected GPU: the three files are removed, so the daemon reads NVIDIA's own file and the hook presents the
 * identity's own subsystem. The GPUs' memory is memory.total, read now with one nvidia-smi through h->capture (no earlier reading
 * stands in for it). A table that cannot be generated: no table, the three files removed, the cause and its fix on stderr and in the
 * record ("refused" line, gs_type_table_refused()), -ECANCELED. at_setup: a GPU whose memory cannot be read yet (no NVIDIA driver
 * serves it) is no refusal: no table is written and the first boot's activation writes it, said on stdout. fresh: NVIDIA's module
 * was loaded by this run and has registered no types yet, so a change takes effect now; else a change is said to take effect at the
 * next boot. Prints what changed. 0; -ECANCELED; -errno.
 */
int gs_type_table_apply(const struct gs_host *h, const struct gs_config *cfg, const char *source, int fresh, int at_setup);
/* The cause the record keeps of a table that could not be generated (its "refused" line) into why: 1, or 0 when there is none. */
int gs_type_table_refused(const char *state_dir, char *why, size_t len);
/* After nvidia-vgpud's first start since the module loaded: records in h->run_dir which table it read ("filtered SHA256" or "nvidia"). */
void gs_type_table_mark_boot(const struct gs_host *h);
/*
 * status: which table nvidia-vgpud reads and whether the driver registered it at this boot (from the run record; without one, the
 * time the table was written against the boot), and how many types each selected GPU has left out. state_dir, run_dir, proc: NULL
 * for the live host's.
 */
void gs_type_table_status(const struct gs_config *cfg, const char *state_dir, const char *run_dir, const char *proc);
/* uninstall: the table, its record and the environment file go. 0, or -1 when one could not be removed (said). */
int gs_type_table_remove(const char *state_dir);
/*
 * check: the table activation writes now (gs_type_table_apply() from the NVIDIA file the record names, the selected GPUs and their
 * memory from smi, gs_smi_memory()'s text, "" when it failed) against the one on disk. One NOT READY line on stdout naming the cause
 * and its fix when it cannot be generated, is not written, or keeps NVIDIA's counts (1); otherwise 0, with one WARNING line when the
 * table or its record on disk is not the one activation writes now, naming the fix. No record (no activation since install): nothing, 0.
 */
int gs_type_table_check(const struct gs_host *h, const struct gs_config *cfg, const char *smi);
/*
 * check and status (D171): for each selected GPU under sys, the subsystem the environment file has the hook present to nvidia-vgpud
 * (its GS_HOOK_ENV_SUBSYSTEM variable, else the identity's own) against the sections of the generated table in state_dir (NULL: the
 * live one). A GPU whose presented identity has no section, or an unreadable variable, is one line on f after prefix: nvidia-vgpud
 * offers it no vGPU type. The number of such GPUs; 0 when no generated table is in place.
 */
unsigned int gs_type_table_presented_check(const char *sys, const struct gs_config *cfg, const char *state_dir, FILE *f, const char *prefix);
/*
 * check and the end of activation: for each selected GPU, the types `nvidia-smi vgpu -s -v` reports against the entries of its section in
 * the generated table NVIDIA's driver registered at this boot (gs_type_table_mark_boot()). Fewer is one line on f after prefix: the
 * refused entries named from nvidia-vgpud's journal (gs_vgpud_refusals()), and whether the installed build record lists the
 * type-table-accept row, with the fix. Nothing for a table not registered at this boot, or a GPU nvidia-smi cannot read.
 */
void gs_type_table_published(const struct gs_host *h, const struct gs_config *cfg, FILE *f, const char *prefix);

/* memory.total of pf in MiB from `nvidia-smi --query-gpu=pci.bus_id,memory.total --format=csv,noheader,nounits` text; 0 when absent. */
unsigned int gs_smi_card_mib(const char *smi, const struct gs_addr *pf);
/* That nvidia-smi command through h->capture, its text into out (what it printed, the failure's reason included): its exit status, -1 when it did not run. */
int gs_smi_memory(const struct gs_host *h, char *out, size_t len);

#endif
