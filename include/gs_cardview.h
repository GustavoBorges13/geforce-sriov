/* SPDX-License-Identifier: MIT */
/*
 * The per-card management view (src/cardview.c): one card's configuration, the VMs that use its VFs and its problems,
 * as `status` prints them in its table and as setup's card page shows them. Read-only: nothing here writes to the host.
 *
 * "Which VM uses this VF" is gs_vf_users() of gs_vm.h (src/vm.c); this file only asks it once per run and sorts the answer
 * by card.
 */
#ifndef GS_CARDVIEW_H
#define GS_CARDVIEW_H

#include "gs_lifecycle.h"
#include "gs_vm.h"

#define GS_VM_USERS_MAX 128
#define GS_VIEW_PROBLEMS 12
#define GS_VIEW_PROBLEM_LEN 512

/* Every VF a VM uses on this host: gs_vf_users() once. read 0: the VM files were not read (a fixture root without a VM tree). */
struct gs_vm_users {
	int read;
	char root[GS_PATH_MAX];       /* the root the VM files were read under */
	struct gs_vf_user u[GS_VM_USERS_MAX];
	unsigned n;
	char unreadable[GS_PATH_MAX]; /* the file that could not be read; "" when all could */
};

/* root: where the VM configs and pid files are ("" is the live host); NULL: do not read them. */
void gs_vm_users_read(const char *root, struct gs_vm_users *v);

struct gs_card_view {
	struct gs_addr pf;
	const struct gs_device *entry;
	unsigned set;                /* the VFs the settings make the card present (gs_card_vfs()) */
	unsigned made;               /* the VFs that exist now (sriov_numvfs) */
	unsigned max;                /* the most it can present (gs_plan_card_vfs_max()) */
	char limit[256];             /* what limits max, one clause; "" when none */
	unsigned type;               /* the vGPU type of VF 0, the card's type */
	int mixed;                   /* the VFs take different sizes (vf_types) */
	char sizes[256];             /* the sizes when mixed, as status says them */
	struct gs_vf_user user[GS_VM_USERS_MAX]; /* the VMs of this card's VFs, one row per VF a VM holds or is set to hold */
	unsigned nuser;
	unsigned running;            /* how many of those rows belong to a running VM */
	int users_unknown;           /* the VM files could not be read: "Used by" is not known */
	char unreadable[GS_PATH_MAX];
	char problem[GS_VIEW_PROBLEMS][GS_VIEW_PROBLEM_LEN];
	unsigned nproblem;
};

/*
 * The view of card c (inspected, noted with the build, its type table loaded) under the settings cfg. vm: gs_vm_users_read() or NULL.
 * The VFs of the card are those its sysfs node lists (virtfn*).
 */
void gs_card_view_read(const struct gs_host *h, const struct gs_config *cfg, const struct gs_card *c,
		       const struct gs_vm_users *vm, struct gs_card_view *v);

/* The table of n cards: one row each (address, model, VFs set / made / max, type), then its VMs and problems. */
void gs_card_view_table(const struct gs_card_view *v, unsigned n, int vm_read);

/* One card as setup's card page opens: the same facts in sentences. */
void gs_card_view_page(const struct gs_card_view *v);

/*
 * The VMs running on the card: how many (distinct VMs), and who lists them as "<vmid> (VF <address>), <vmid> (VF ...)".
 * -1 when the VM files could not be read, so nobody can say that no VM runs.
 */
int gs_card_view_running(const struct gs_card_view *v, char *who, size_t len);

/*
 * One VF against check's readiness rule (src/check.c), which check, status and the card table all use: bound to nvidia,
 * power/control on, runtime active, the expected vGPU type, and on a laptop GPU (laptop 1) a VF that answers. A VF no VM names
 * (vmroot: the VM files; NULL: never known) is ready with any type, type 0 included: `vm attach` types it (NVIDIA's default). Type 0
 * also counts as ready on a stopped VM's VF that Proxmox types at its start (gs_vf_type_zero_normal under vmroot). 2 when ready and no
 * VM uses it, text then its type in words, or, at type 0 under a stopped Proxmox VM whose line sets no type, the `vm attach` that fixes
 * that VM; 1 when ready, text then "" or why type 0 is fine; 0 when not, text then what is wrong in words, as clauses separated by "; ".
 */
int gs_vf_ready(const char *sys, const char *vmroot, const struct gs_addr *vf, unsigned int expect, int laptop, char *text, size_t len);

/* status: the table of the selected cards, above their blocks. */
void gs_status_card_table(const struct gs_diag_opts *o, const struct gs_config *cfg, const char *sysroot, int live,
			  const struct gs_addr *devs, unsigned n);

#endif
