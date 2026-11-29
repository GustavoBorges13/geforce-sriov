// SPDX-License-Identifier: MIT
/*
 * `geforce-sriov vm list | check | attach | detach` (VM-UX-0.5.0.md 4.6, 4.7): one command over the VMs of every manager.
 *
 * The readers and the lint are shared (src/vm.c, src/vmlint.c). The two writers touch a VM definition only on explicit request, only
 * for a stopped VM, only the devices of ours, and only after a backup whose restore command is printed: Proxmox through one `qm set`
 * that carries the configuration digest (the VF as Proxmox's own PCI device line, `hostpciN: <VF>,mdev=nvidia-<type>,pcie=1`, which
 * replaces any other form of a VF of ours the VM has), libvirt through `virsh define` of the changed inactive XML (libvirt validates
 * it). A plain QEMU process has no definition: its lines are printed.
 */
#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "gs_internal.h"
#include "gs_guesttools.h"
#include "gs_vm.h"

#define QM_MS 60000u
/* How long the VF's type may take to be offered: the manager published the list at activation, so only a list in change is waited for. */
#define ATTACH_TYPE_WAIT_MS 5000u
/* NVIDIA's limit of vGPUs in one VM (multi-vGPU, Q-series of one board). Measured on Blackwell: two DC-8Q VFs of one card in one VM (D151). */
#define VM_VGPU_MAX 16u

enum { VM_OK = 0, VM_FAIL = 1, VM_USAGE = 2, VM_REFUSED = 3 };

struct vmctx {
	const struct gs_host *h;
	const struct gs_config *cfg;
	const char *root;
	struct gs_vm_card cards[GS_CFG_MAX_BDFS];
	unsigned int ncards;
	struct gs_vm *vms;
	unsigned int nvm;
	struct gs_mapping *maps;
	unsigned int nmap;
	char unreadable[GS_PATH_MAX];
	int kept; /* attach found the VM's VF of the card and changed nothing */
};

static int ctx_load(struct vmctx *x, const struct gs_host *h, const struct gs_config *cfg)
{
	char why[GS_PATH_MAX];

	memset(x, 0, sizeof(*x));
	x->h = h;
	x->cfg = cfg;
	x->root = h->root ? h->root : "";
	x->ncards = gs_vm_cards(h, cfg, x->cards, GS_CFG_MAX_BDFS);
	gs_vm_list(x->root, &x->vms, &x->nvm, x->unreadable, sizeof(x->unreadable));
	if (gs_mappings_read(x->root, &x->maps, &x->nmap, why, sizeof(why)) && !x->unreadable[0])
		gs_copy(x->unreadable, sizeof(x->unreadable), why);
	return 0;
}

static void ctx_free(struct vmctx *x)
{
	free(x->vms);
	gs_mappings_free(x->maps, x->nmap);
}

static const struct gs_vm *find_vm(const struct vmctx *x, const char *ref)
{
	for (unsigned int i = 0; i < x->nvm; i++)
		if (!strcmp(x->vms[i].ref, ref))
			return &x->vms[i];
	for (unsigned int i = 0; i < x->nvm; i++)
		if (x->vms[i].name[0] && !strcmp(x->vms[i].name, ref))
			return &x->vms[i];
	return NULL;
}

static int card_index_of_vf(const struct vmctx *x, const char *vf)
{
	for (unsigned int i = 0; i < x->ncards; i++)
		for (unsigned int j = 0; j < x->cards[i].nvf; j++)
			if (!strcmp(x->cards[i].vf[j].str, vf))
				return (int)i;
	return -1;
}

/* The card a mapping belongs to: the one whose VFs it lists. */
static int card_index_of_mapping(const struct vmctx *x, const char *name)
{
	for (unsigned int m = 0; m < x->nmap; m++)
		if (!strcmp(x->maps[m].name, name))
			for (unsigned int e = 0; e < x->maps[m].nmap; e++) {
				int c = card_index_of_vf(x, x->maps[m].map[e].path);

				if (c >= 0)
					return c;
			}
	return -1;
}

/* The card an attachment belongs to: its VF's, or the one whose VFs its mapping lists; -1 when it is none of ours. */
static int attach_card(const struct vmctx *x, const struct gs_vm_attach *a)
{
	return a->mapping[0] ? card_index_of_mapping(x, a->mapping) : card_index_of_vf(x, a->vf);
}

/* How many attachments of the VM are of card ci, of any card of ours when ci is -1. */
static unsigned int vfs_of(const struct vmctx *x, const struct gs_vm *vm, int ci)
{
	unsigned int n = 0;

	for (unsigned int j = 0; j < vm->nat; j++) {
		int c = attach_card(x, &vm->at[j]);

		n += c >= 0 && (ci < 0 || c == ci);
	}
	return n;
}

static int vm_has_ours(const struct vmctx *x, const struct gs_vm *vm)
{
	for (unsigned int j = 0; j < vm->nat; j++)
		if (attach_card(x, &vm->at[j]) >= 0)
			return 1;
	return 0;
}

static const char *state_word(const struct gs_vm *vm)
{
	return vm->running ? "running" : !strcmp(vm->manager, "libvirt") ? "shut off" : "stopped";
}

static void attached_as(const struct gs_vm_attach *a, char *buf, size_t len)
{
	switch (a->form) {
	case GS_VF_MDEV:
		snprintf(buf, len, "hostpci mdev=nvidia-%u", a->type);
		break;
	case GS_VF_MAPPING:
		snprintf(buf, len, "mapping %s%s", a->mapping, a->type ? "" : " (no mdev=)");
		break;
	case GS_VF_PLAIN:
		snprintf(buf, len, "hostpci, no mdev=");
		break;
	case GS_VF_KEEP:
		snprintf(buf, len, "hostpci driver=keep");
		break;
	case GS_VF_ARGS:
		snprintf(buf, len, "args vfio-pci");
		break;
	case GS_VF_HOSTDEV_UNMANAGED:
		snprintf(buf, len, "hostdev managed=no");
		break;
	case GS_VF_HOSTDEV_MANAGED:
		snprintf(buf, len, "hostdev managed=yes");
		break;
	default:
		snprintf(buf, len, "-device vfio-pci");
	}
}

static const char *worst(const struct gs_vm_finding *f, unsigned int n, enum gs_vm_level *lvl)
{
	*lvl = GS_VL_OK;
	for (unsigned int i = 0; i < n; i++)
		if (f[i].level > *lvl)
			*lvl = f[i].level;
	return *lvl == GS_VL_OK ? "ok" : gs_vm_level_name(*lvl);
}

/* The VF a mapping or direct attachment holds, for the list; mapping names its candidates. */
static void vf_cell(const struct gs_vm_attach *a, char *buf, size_t len)
{
	if (a->mapping[0])
		snprintf(buf, len, "%s", a->held[0] ? a->held : "(any, mapping)");
	else
		snprintf(buf, len, "%s", a->vf);
}

/* ---- list --------------------------------------------------------------------------------------------------------------------- */

/* The type activation plans for VF vf of card c, the one `vm attach` gives it; 0 when vf is not a VF of c. */
static unsigned int planned_type(const struct gs_vm_card *c, const char *vf)
{
	for (unsigned int j = 0; j < c->nvf; j++)
		if (!strcmp(c->vf[j].str, vf))
			return c->vf_type[j];
	return 0;
}

/*
 * Whether VF j of card c can be given to a VM: bound to nvidia, one of the VFs the card's type leaves room for, and without a type,
 * or with its planned one (attach sets it; a VF that carries another type was typed by hand and is left alone). why gets the reason
 * when it cannot.
 */
static int vf_unusable(const struct vmctx *x, const struct gs_vm_card *c, unsigned int j, char *why, size_t len)
{
	char drv[64];
	unsigned int have;

	gs_dev_driver(x->h->sys, c->vf[j].str, drv, sizeof(drv));
	if (strcmp(drv, "nvidia"))
		return snprintf(why, len, "is bound to %s, not nvidia", drv[0] ? drv : "nothing"), 1;
	if (j >= c->usable)
		return snprintf(why, len, "gets no vGPU type: %.120s", c->cap_why[0] ? c->cap_why : "the card holds no more VFs of its type"), 1;
	have = gs_vm_vf_type(x->h->sys, c->vf[j].str);
	if (have && have != c->vf_type[j])
		return snprintf(why, len, "has vGPU type %u, set outside geforce-sriov, not its type %u", have, c->vf_type[j]), 1;
	return 0;
}

static unsigned int free_vfs(const struct vmctx *x, int ci, struct gs_addr *out, unsigned int max)
{
	unsigned int n = 0;
	const struct gs_vm_card *c = &x->cards[ci];

	for (unsigned int j = 0; j < c->nvf && n < max; j++) {
		int taken = 0;
		char why[256];

		if (vf_unusable(x, c, j, why, sizeof(why)))
			continue;
		for (unsigned int i = 0; i < x->nvm && !taken; i++)
			for (unsigned int k = 0; k < x->vms[i].nat; k++)
				if (!strcmp(x->vms[i].at[k].vf, c->vf[j].str) || !strcmp(x->vms[i].at[k].held, c->vf[j].str))
					taken = 1;
		if (!taken)
			out[n++] = c->vf[j];
	}
	return n;
}

static int detected(const struct vmctx *x)
{
	char p[GS_PATH_MAX];

	if (x->nvm)
		return 1;
	if (!gs_pathf(p, sizeof(p), "%s/etc/pve/qemu-server", x->root) && gs_exists(p))
		return 1;
	if (!gs_pathf(p, sizeof(p), "%s/etc/libvirt/qemu", x->root) && gs_exists(p))
		return 1;
	return 0;
}

static int do_list(struct vmctx *x)
{
	unsigned int rows = 0;

	if (!x->ncards) {
		printf("No selected GPU has VFs yet. Run: sudo geforce-sriov activate\n");
		return VM_OK;
	}
	if (!detected(x)) {
		printf("No VM manager found (looked for qm, virsh, running qemu). Run `sudo geforce-sriov vm attach --print` to get the QEMU lines.\n");
		return VM_OK;
	}
	if (x->unreadable[0])
		printf("unknown (cannot read %s)\n", x->unreadable);
	printf("%-8s %-14s %-9s %-13s %-15s %-26s %s\n", "Manager", "VM", "State", "GPU", "VF", "Attached as", "Findings");
	for (unsigned int i = 0; i < x->nvm; i++) {
		const struct gs_vm *vm = &x->vms[i];
		struct gs_vm_finding f[GS_VM_FINDINGS];
		unsigned int nf;
		enum gs_vm_level lvl;
		const char *w;

		if (!vm_has_ours(x, vm))
			continue;
		nf = gs_vm_lint(x->h, vm, x->vms, x->nvm, x->cards, x->ncards, x->maps, x->nmap, f, GS_VM_FINDINGS);
		w = worst(f, nf, &lvl);
		for (unsigned int j = 0; j < vm->nat; j++) {
			const struct gs_vm_attach *a = &vm->at[j];
			int ci = attach_card(x, a);
			char how[160], vfc[GS_MAP_NAME_MAX + 8], disp[160];

			if (ci < 0)
				continue;
			attached_as(a, how, sizeof(how));
			vf_cell(a, vfc, sizeof(vfc));
			snprintf(disp, sizeof(disp), "%s%s%s", vm->ref, vm->name[0] && strcmp(vm->name, vm->ref) ? " " : "",
				 strcmp(vm->name, vm->ref) ? vm->name : "");
			printf("%-8s %-14.14s %-9s %-13s %-15s %-26s %s\n", vm->manager, disp, state_word(vm), x->cards[ci].pf.str, vfc,
			       how, w);
			rows++;
		}
	}
	if (!rows)
		printf("No VM uses a VF yet. Next: sudo geforce-sriov vm attach VM\n");
	for (unsigned int c = 0; c < x->ncards; c++) {
		struct gs_addr fv[GS_VFS_MAX];
		unsigned int nf = free_vfs(x, (int)c, fv, GS_VFS_MAX);

		printf("%s free VFs:", x->cards[c].pf.str);
		for (unsigned int j = 0; j < nf; j++)
			printf(" %s", fv[j].str);
		if (!nf)
			printf(" none");
		printf("\n");
	}
	return VM_OK;
}

/* ---- check -------------------------------------------------------------------------------------------------------------------- */

/* The attachment signature: what a Windows guest sees of its device. A change since the last check is told once (Code 43, VM-UX 4.3). */
static void seen_check(struct vmctx *x, const struct gs_vm *vm)
{
	char path[GS_PATH_MAX], sig[512] = "", *data = NULL, key[96], old[512] = "";
	size_t len;
	const char *dir = x->h->state_dir ? x->h->state_dir : GS_STATE_DIR;
	int found = 0;
	FILE *f;

	for (unsigned int j = 0; j < vm->nat; j++) {
		const struct gs_vm_attach *a = &vm->at[j];

		if (attach_card(x, a) < 0)
			continue;
		snprintf(sig + strlen(sig), sizeof(sig) - strlen(sig), "%s:%d:%s:%u:%d;", a->mapping[0] ? a->mapping : a->vf, (int)a->form, a->slot,
			 a->type, a->root_port);
	}
	if (!sig[0] || gs_pathf(path, sizeof(path), "%s/" GS_VM_SEEN_NAME, dir))
		return;
	snprintf(key, sizeof(key), "%s:%s ", vm->manager, vm->ref);
	if (!gs_read_whole(path, &data, &len, 1 << 20)) {
		for (char *l = data, *nl; l && *l; l = nl ? nl + 1 : NULL) {
			nl = strchr(l, '\n');
			if (!strncmp(l, key, strlen(key))) {
				found = 1;
				snprintf(old, sizeof(old), "%.*s", nl ? (int)(nl - l - (long)strlen(key)) : (int)strlen(l + strlen(key)), l + strlen(key));
			}
		}
	}
	if (found && !strcmp(old, sig)) {
		free(data);
		return;
	}
	if (found)
		printf("NOTE: the attachment of %s %s changed since the last check. If its Windows guest shows Code 43 after the start, the guest setting "
		       "RMSetVgpuGspPluginOffloadMode=0 is usually missing in one of its two registry keys (the guest tools set it). If it is set, remove the display "
		       "adapter in Device Manager (Uninstall device) and scan for hardware changes.\n", !strcmp(vm->manager, "proxmox") ? "VM" : "the VM", vm->ref);
	/* Rewrite the record: every other line stays. */
	gs_mkdir_p(dir, 0755);
	f = fopen(path, "w");
	if (f) {
		for (char *l = data, *nl; l && *l; l = nl ? nl + 1 : NULL) {
			nl = strchr(l, '\n');
			if (strncmp(l, key, strlen(key)))
				fprintf(f, "%.*s\n", nl ? (int)(nl - l) : (int)strlen(l), l);
		}
		fprintf(f, "%s%s\n", key, sig);
		fclose(f);
	}
	free(data);
}

static int do_check(struct vmctx *x, const struct gs_vm_opts *o)
{
	const struct gs_vm *vm;
	struct gs_vm_finding f[GS_VM_FINDINGS];
	unsigned int nf;
	int rc = VM_OK;

	if (x->unreadable[0]) {
		printf("unknown (cannot read %s)\n", x->unreadable);
		return VM_FAIL;
	}
	if (!(vm = find_vm(x, o->ref))) {
		fprintf(stderr, "geforce-sriov: no VM '%s' (`sudo geforce-sriov vm list` shows the VMs)\n", o->ref);
		return VM_REFUSED;
	}
	nf = gs_vm_lint(x->h, vm, x->vms, x->nvm, x->cards, x->ncards, x->maps, x->nmap, f, GS_VM_FINDINGS);
	for (unsigned int i = 0; i < nf; i++) {
		printf("%s %s\n", gs_vm_level_name(f[i].level), f[i].text);
		if (f[i].level == GS_VL_ERROR)
			rc = VM_FAIL;
	}
	if (!nf && vm_has_ours(x, vm))
		printf("OK VM %s (%s): no problem found on the host side. Next: sudo geforce-sriov check, then start the VM.\n", vm->ref, state_word(vm));
	else if (!nf)
		printf("VM %s has no VF or mapping of a selected GPU\n", vm->ref);
	seen_check(x, vm);
	return rc;
}

/* ---- the writers: backup, then the manager's own tool ------------------------------------------------------------------------- */

int gs_vm_backup(const struct gs_host *h, const char *manager, const char *ref, const char *src, const char *ext, char *out, size_t len)
{
	const char *dir = h->state_dir ? h->state_dir : GS_STATE_DIR;
	char bdir[GS_PATH_MAX], *data;
	size_t dl;
	time_t t = time(NULL);
	struct tm tm;
	char stamp[32], safe[96];
	int r;

	gmtime_r(&t, &tm);
	strftime(stamp, sizeof(stamp), "%Y%m%dT%H%M%SZ", &tm);
	snprintf(safe, sizeof(safe), "%s", ref);
	for (char *p = safe; *p; p++)
		if (!isalnum((unsigned char)*p) && *p != '-' && *p != '_' && *p != '.')
			*p = '_';
	if (gs_pathf(bdir, sizeof(bdir), "%s/" GS_VM_BACKUPS_NAME, dir) || gs_pathf(out, len, "%s/%s-%s-%s.%s", bdir, manager, safe, stamp, ext))
		return -ENAMETOOLONG;
	if ((r = gs_mkdir_p(bdir, 0700)))
		return r;
	/* A backup is never replaced: the first one of a second keeps the definition as it was before the first change. */
	for (unsigned int k = 2; gs_exists(out) && k < 1000; k++)
		if (gs_pathf(out, len, "%s/%s-%s-%s-%u.%s", bdir, manager, safe, stamp, k, ext))
			return -ENAMETOOLONG;
	if (gs_exists(out))
		return -EEXIST;
	if ((r = gs_read_whole(src, &data, &dl, 4 << 20)))
		return r;
	r = gs_write_file_atomic(out, data, dl, 0600);
	free(data);
	return r;
}

static const char *refusal_for(const struct gs_vm *vm)
{
	if (!strcmp(vm->manager, "qemu"))
		return "a plain QEMU process has no definition to change; use --print";
	if (vm->owner[0])
		return "managed by another platform; change it there";
	if (vm->running)
		return "the VM is running; stop it first";
	if (vm->is_template)
		return "it is a template; clone it and attach the clone";
	if (vm->pending)
		return "it has changes that are not applied yet (`qm pending` lists them); apply or revert them first";
	return NULL;
}

/* Another VM that names vf or holds it now; NULL when none does. */
static const struct gs_vm *holder_of(const struct vmctx *x, const struct gs_vm *self, const char *vf)
{
	for (unsigned int i = 0; i < x->nvm; i++) {
		if (!strcmp(x->vms[i].manager, self->manager) && !strcmp(x->vms[i].ref, self->ref))
			continue;
		for (unsigned int k = 0; k < x->vms[i].nat; k++)
			if (!strcmp(x->vms[i].at[k].vf, vf) || !strcmp(x->vms[i].at[k].held, vf))
				return &x->vms[i];
	}
	return NULL;
}

/*
 * Every other VM that names vf or holds it, and how each lets it go, as one text in out: `vm detach` for a line this package writes
 * (after a stop when the VM runs), the user's args: line by hand.
 */
static void claimants_text(const struct vmctx *x, const struct gs_vm *self, const char *vf, char *out, size_t len)
{
	char fix[1024] = "";
	size_t off = 0, fo = 0;
	unsigned int n = 0;

	out[0] = '\0';
	for (unsigned int i = 0; i < x->nvm; i++) {
		const struct gs_vm *m = &x->vms[i];
		const char *who = !strcmp(m->manager, "proxmox") ? "VM" : m->manager;
		unsigned int k;

		if (!strcmp(m->manager, self->manager) && !strcmp(m->ref, self->ref))
			continue;
		for (k = 0; k < m->nat && strcmp(m->at[k].vf, vf) && strcmp(m->at[k].held, vf); k++)
			;
		if (k == m->nat)
			continue;
		off += (size_t)snprintf(out + off, len - off, "%s%s %s (%s%s)", n ? ", " : "", who, m->ref, state_word(m),
					m->at[k].form == GS_VF_ARGS ? ", through its args: line" : "");
		if (m->at[k].form == GS_VF_ARGS)
			fo += (size_t)snprintf(fix + fo, sizeof(fix) - fo, "%sremove it from the args: line of %s %s", n ? "; " : "", who, m->ref);
		else if (!strcmp(m->manager, "qemu"))
			fo += (size_t)snprintf(fix + fo, sizeof(fix) - fo, "%sstop QEMU process %s", n ? "; " : "", m->ref);
		else if (m->running)
			fo += (size_t)snprintf(fix + fo, sizeof(fix) - fo, "%sstop %s %s, then run `sudo geforce-sriov vm detach %s --vf %s`", n ? "; " : "",
					       who, m->ref, m->ref, vf);
		else
			fo += (size_t)snprintf(fix + fo, sizeof(fix) - fo, "%s`sudo geforce-sriov vm detach %s --vf %s`", n ? "; " : "", m->ref, vf);
		off = off < len ? off : len - 1;
		fo = fo < sizeof(fix) ? fo : sizeof(fix) - 1;
		n++;
	}
	if (n)
		snprintf(out + off, len - off, ". Two VMs that name one VF cannot both run. Free it first: %s", fix);
}

/* Another VM that names a mapping listing vf: Proxmox may give vf to that VM at its start, and then the VM that names vf itself cannot start. */
static const struct gs_vm *mapping_user_of(const struct vmctx *x, const struct gs_vm *self, const char *vf, const char **mapping)
{
	for (unsigned int i = 0; i < x->nvm; i++) {
		if (!strcmp(x->vms[i].manager, self->manager) && !strcmp(x->vms[i].ref, self->ref))
			continue;
		for (unsigned int k = 0; k < x->vms[i].nat; k++) {
			const struct gs_vm_attach *a = &x->vms[i].at[k];

			for (unsigned int m = 0; a->mapping[0] && m < x->nmap; m++) {
				if (strcmp(x->maps[m].name, a->mapping))
					continue;
				for (unsigned int e = 0; e < x->maps[m].nmap; e++)
					if (!strcmp(x->maps[m].map[e].path, vf)) {
						*mapping = x->maps[m].name;
						return &x->vms[i];
					}
			}
		}
	}
	return NULL;
}

/*
 * Which VMs hold each VF of card ci, stopped VMs included, and the VFs that do not stay on nvidia, as one text in out. Returns the ref
 * of the first holding VM and sets *vf to its VF (the detach command names both), NULL when no VM holds one.
 */
static const char *holders_text(const struct vmctx *x, int ci, const struct gs_vm *self, char *out, size_t len, const char **vf)
{
	const struct gs_vm_card *c = &x->cards[ci];
	const char *first = NULL;
	size_t off = 0;

	out[0] = '\0';
	for (unsigned int j = 0; j < c->nvf && off + 1 < len; j++) {
		char bad[256];
		int named = 0;

		for (unsigned int i = 0; i < x->nvm; i++) {
			const struct gs_vm *m = &x->vms[i];

			if (!strcmp(m->manager, self->manager) && !strcmp(m->ref, self->ref))
				continue;
			for (unsigned int k = 0; k < m->nat && !named; k++)
				if (!strcmp(m->at[k].vf, c->vf[j].str) || !strcmp(m->at[k].held, c->vf[j].str)) {
					off += (size_t)snprintf(out + off, len - off, "%s%s is held by %s %s%s%s%s (%s%s)", off ? "; " : "", c->vf[j].str,
								!strcmp(m->manager, "proxmox") ? "VM" : m->manager, m->ref, m->name[0] && strcmp(m->name, m->ref) ? " (" : "",
								m->name[0] && strcmp(m->name, m->ref) ? m->name : "", m->name[0] && strcmp(m->name, m->ref) ? ")" : "",
								state_word(m), m->at[k].form == GS_VF_ARGS ? ", through its args: line" : "");
					/* `vm detach` does not edit an args: line: the command names a VF it frees. */
					if (!first && m->at[k].form != GS_VF_ARGS) {
						first = m->ref;
						*vf = c->vf[j].str;
					}
					named = 1;
				}
			if (named)
				break;
		}
		if (!named && vf_unusable(x, c, j, bad, sizeof(bad)) && off + 1 < len)
			off += (size_t)snprintf(out + off, len - off, "%s%s %s", off ? "; " : "", c->vf[j].str, bad);
		if (off >= len)
			off = len - 1;
	}
	return first;
}

/*
 * The VF for a new attachment of card ci to self: --vf, else the first free VF of the card; it gets the card's planned type. A VF
 * another VM names or holds is refused, and so is one that a mapping another VM names lists (Proxmox may hand it to that VM at its
 * start).
 */
static int choose_vf(struct vmctx *x, int ci, const struct gs_vm *self, const char *want, char *out, size_t len, char *why, size_t wl)
{
	const struct gs_vm_card *c = &x->cards[ci];
	const struct gs_vm *other = NULL;
	const char *mapping = NULL;
	struct gs_addr fv[GS_VFS_MAX];
	char bad[256];
	unsigned int n;

	if (!c->nvf) {
		snprintf(why, wl, "%s has no VFs yet. Run `sudo geforce-sriov activate`, then `sudo geforce-sriov vm attach %s`", c->pf.str, self->ref);
		return -1;
	}
	if (!c->usable) {
		snprintf(why, wl, "no VF of %s can get a vGPU type: %s. Run `sudo geforce-sriov check` to see the state of the VFs", c->pf.str,
			 c->cap_why[0] ? c->cap_why : "the card holds none of the chosen types");
		return -1;
	}
	if (want) {
		if (card_index_of_vf(x, want) != ci) {
			snprintf(why, wl, "%s is not a VF of %s", want, c->pf.str);
			return -1;
		}
		for (unsigned int j = 0; j < c->nvf; j++)
			if (!strcmp(c->vf[j].str, want) && vf_unusable(x, c, j, bad, sizeof(bad))) {
				snprintf(why, wl, "%s %s. Run `sudo geforce-sriov check` to see the state of the VFs", want, bad);
				return -1;
			}
		if (holder_of(x, self, want)) {
			char who[640];

			claimants_text(x, self, want, who, sizeof(who));
			snprintf(why, wl, "%s is already given to %s", want, who);
			return -1;
		}
		if ((other = mapping_user_of(x, self, want, &mapping))) {
			snprintf(why, wl,
				 "%s is in the Proxmox resource mapping %s (Datacenter > Resource Mappings), which VM %s uses, and Proxmox may give it to that VM at its "
				 "start. Run `sudo geforce-sriov vm detach %s`, then `sudo geforce-sriov vm attach %s` first",
				 want, mapping, other->ref, other->ref, other->ref);
			return -1;
		}
		gs_copy(out, len, want);
		return 0;
	}
	n = free_vfs(x, ci, fv, GS_VFS_MAX);
	for (unsigned int k = 0; k < n; k++) {
		const struct gs_vm *m;

		if ((m = mapping_user_of(x, self, fv[k].str, &mapping))) {
			other = m;
			continue;
		}
		gs_copy(out, len, fv[k].str);
		return 0;
	}
	if (mapping && other)
		snprintf(why, wl,
			 "every free VF of %s is in the Proxmox resource mapping %s (Datacenter > Resource Mappings), which VM %s uses, and Proxmox may give them to "
			 "that VM at its start. Run `sudo geforce-sriov vm detach %s`, then `sudo geforce-sriov vm attach %s` first",
			 c->pf.str, mapping, other->ref, other->ref, other->ref);
	else {
		char who[400];
		const char *fvf = NULL, *first = holders_text(x, ci, self, who, sizeof(who), &fvf);

		if (first)
			snprintf(why, wl, "every VF of %s is used by a VM or not ready for one: %s. Free one with `sudo geforce-sriov vm detach %s --vf %s`",
				 c->pf.str, who, first, fvf);
		else if (strstr(who, "through its args: line"))
			snprintf(why, wl, "every VF of %s is used by a VM or not ready for one: %s. Free one by removing it from that VM's args: line",
				 c->pf.str, who);
		else
			snprintf(why, wl, "every VF of %s is used by a VM or not ready for one%s%s. Run `sudo geforce-sriov check` to see the state of the VFs",
				 c->pf.str, who[0] ? ": " : "", who);
	}
	return -1;
}

/* The index of the selected card with this PF address; -1 when none. */
static int card_named(const struct vmctx *x, const char *pf)
{
	for (unsigned int i = 0; i < x->ncards; i++)
		if (!strcmp(x->cards[i].pf.str, pf))
			return (int)i;
	return -1;
}

static int pick_card(struct vmctx *x, const struct gs_vm *vm, const struct gs_vm_opts *o, char *why, size_t wl)
{
	int found = -1;

	if (o->card) {
		int c = card_named(x, o->card);

		if (c < 0)
			snprintf(why, wl, "%s is not a selected GPU with VFs. Run `sudo geforce-sriov status`", o->card);
		return c;
	}
	if (x->ncards == 1)
		return 0;
	if (!x->ncards) {
		snprintf(why, wl, "no selected GPU has VFs yet. Run: sudo geforce-sriov activate");
		return -1;
	}
	/* --vf ADDRESS names one VF, and with it its card. */
	if (o->vf) {
		int c = card_index_of_vf(x, o->vf);

		if (c < 0)
			snprintf(why, wl, "%s is not a VF of a selected GPU. Run `sudo geforce-sriov vm list` to see the VFs", o->vf);
		return c;
	}
	/* Neither --device nor --vf: the GPU the VM already has a VF of, else the first selected GPU with a free VF. */
	for (unsigned int j = 0; vm && j < vm->nat; j++)
		if ((found = card_index_of_vf(x, vm->at[j].vf)) >= 0)
			return found;
	for (unsigned int i = 0; i < x->ncards; i++) {
		struct gs_addr fv[1];
		char vf[GS_BDF_STR_SIZE], skip[640];

		if (vm ? choose_vf(x, (int)i, vm, NULL, vf, sizeof(vf), skip, sizeof(skip)) : !free_vfs(x, (int)i, fv, 1))
			continue;
		fprintf(o->print ? stderr : stdout, "Using %s, the first selected GPU with a free VF. To pick another, add --device ADDRESS.\n",
			x->cards[i].pf.str);
		return (int)i;
	}
	snprintf(why, wl, "no selected GPU has a free VF. Run `sudo geforce-sriov vm list` to see which VMs hold them, or name a GPU with --device ADDRESS (%s, ...)",
		 x->cards[0].pf.str);
	return -1;
}

void gs_vm_print_restore(const char *manager, const char *ref, const char *backup)
{
	if (!strcmp(manager, "proxmox"))
		printf("backup: %s\nrestore: cp %s /etc/pve/qemu-server/%s.conf\n", backup, backup, ref);
	else
		printf("backup: %s\nrestore: virsh define %s\n", backup, backup);
}

/* Printed when attach changed an existing attachment: Windows keeps the old device instance and shows Code 43 (recovery.md). */
#define STALE_DEVICE_NOTE \
	"A Windows guest may show Code 43: first check that RMSetVgpuGspPluginOffloadMode=0 is set in both registry keys (the guest tools set it). If it is, the guest may keep the old device: remove it in Device Manager (show hidden devices) or with `pnputil /remove-device`, then restart the guest."

/* ---- Proxmox ------------------------------------------------------------------------------------------------------------------ */

/*
 * A write to a Proxmox VM changes its hostpci lines in one `qm set` that carries the digest Proxmox keeps for the
 * configuration (qemu-server: the SHA-1 of the config file, returned by the config API, and checked by `qm set --digest` under the VM's
 * config lock). The configuration is read between two reads of that digest; when they differ the command stops, and when the file
 * changes after the second one Proxmox refuses the write. So the write is made against exactly the configuration that was read.
 */
struct pve_snap {
	struct gs_vm vm;
	char digest[41];
};

#define PVE_JSON_MAX (1u << 18)

static int pve_digest(const struct vmctx *x, const char *vmid, char out[41])
{
	char path[96], *buf, *p;
	const char *argv[] = { "pvesh", "get", path, "--output-format", "json", NULL };
	int r = -1;

	out[0] = '\0';
	if (!x->h->capture || snprintf(path, sizeof(path), "/nodes/localhost/qemu/%s/config", vmid) >= (int)sizeof(path) || !(buf = malloc(PVE_JSON_MAX)))
		return -1;
	if (x->h->capture(argv, buf, PVE_JSON_MAX) == 0 && (p = strstr(buf, "\"digest\""))) {
		p += strlen("\"digest\"");
		p += strspn(p, " \t\r\n");
		if (*p == ':') {
			p++;
			p += strspn(p, " \t\r\n");
			if (*p == '"' && strspn(p + 1, "0123456789abcdef") == 40 && p[41] == '"') {
				memcpy(out, p + 1, 40);
				out[40] = '\0';
				r = 0;
			}
		}
	}
	free(buf);
	return r;
}

static int pve_snapshot(struct vmctx *x, const char *vmid, struct pve_snap *s)
{
	char again[41];

	memset(s, 0, sizeof(*s));
	if (pve_digest(x, vmid, s->digest)) {
		fprintf(stderr, "geforce-sriov: refused, nothing changed: Proxmox did not give the digest of VM %s's configuration "
			"(`pvesh get /nodes/localhost/qemu/%s/config`), and without it a concurrent change could be overwritten\n", vmid, vmid);
		return -1;
	}
	if (gs_vm_proxmox_read(x->root, vmid, &s->vm)) {
		fprintf(stderr, "geforce-sriov: cannot read the configuration of VM %s; nothing changed\n", vmid);
		return -1;
	}
	if (pve_digest(x, vmid, again) || strcmp(again, s->digest)) {
		fprintf(stderr, "geforce-sriov: refused, nothing changed: the configuration of VM %s changed while it was read; run the command again\n", vmid);
		return -1;
	}
	return 0;
}

static int pve_conf_path(struct vmctx *x, const char *ref, char *p, size_t len)
{
	return gs_pathf(p, len, "%s/etc/pve/qemu-server/%s.conf", x->root, ref);
}

/* One hostpci line of a write: hostpciN and its value. */
struct pve_line {
	char slot[16];
	char value[GS_BDF_STR_SIZE + 48];
};

/* lines: hostpci lines to set; utc: also set the guest clock to UTC (`--localtime 0`), all in the same write. */
static int pve_write(struct vmctx *x, const struct gs_vm *vm, const char *digest, const char *del, const struct pve_line *lines,
		     unsigned int nl, int utc, const struct gs_gt_change *gt, const char *backup)
{
	const char *argv[16 + 2 * GS_GT_SLOTS + 2 * GS_PVE_HOSTPCI_MAX];
	char opt[GS_GT_SLOTS][24], hopt[GS_PVE_HOSTPCI_MAX][24];
	unsigned int k = 0;

	argv[k++] = "qm";
	argv[k++] = "set";
	argv[k++] = vm->ref;
	for (unsigned int i = 0; i < nl && i < GS_PVE_HOSTPCI_MAX; i++) {
		snprintf(hopt[i], sizeof(hopt[i]), "--%s", lines[i].slot);
		argv[k++] = hopt[i];
		argv[k++] = lines[i].value;
	}
	if (del && del[0]) {
		argv[k++] = "--delete";
		argv[k++] = del;
	}
	if (utc) {
		argv[k++] = "--localtime";
		argv[k++] = "0";
	}
	for (unsigned int i = 0; gt && i < gt->n; i++) {
		snprintf(opt[i], sizeof(opt[i]), "--%s", gt->slot[i]);
		argv[k++] = opt[i];
		argv[k++] = gt->value[i];
	}
	argv[k++] = "--digest";
	argv[k++] = digest;
	argv[k] = NULL;
	if (gs_host_run(x->h, argv, QM_MS)) {
		fprintf(stderr, "geforce-sriov: `qm set %s` failed, so Proxmox kept the VM definition as it was (when the configuration changed after it was "
			"read, Proxmox refuses the write: run the command again). The unused backup is kept at %s\n", vm->ref, backup);
		return VM_FAIL;
	}
	return VM_OK;
}

/*
 * Proxmox appends a CD drive that `qm set` sets to an explicit boot: order= that lacks it (qemu-server API2/Qemu.pm, and the options of one
 * call are handled in no fixed order), so the original value goes back in a second write against the digest of the first one's result.
 */
static void pve_restore_boot(struct vmctx *x, const struct gs_vm *vm, const struct gs_gt_change *gt)
{
	char digest[41];
	const char *argv[] = { "qm", "set", vm->ref, "--boot", gt->boot, "--digest", digest, NULL };

	if (!gt->n || !gt->boot[0])
		return;
	if (pve_digest(x, vm->ref, digest) || gs_host_run(x->h, argv, QM_MS))
		fprintf(stderr, "geforce-sriov: note: Proxmox listed the CD drive last in the boot order of VM %s. Put the order back with `qm set %s --boot '%s'`\n",
			vm->ref, vm->ref, gt->boot);
}

/* The attachment names a card the command may change: the card --device names (all selected cards when ci is -1), and the VF --vf names. */
static int detach_selected(const struct vmctx *x, const struct gs_vm_attach *a, int ci, const struct gs_vm_opts *o)
{
	int c = attach_card(x, a);

	return c >= 0 && (ci < 0 || c == ci) && (!o->vf || !strcmp(a->vf, o->vf));
}

/* The attachment of vm that names VF vf, or -1. */
static int attach_of_vf(const struct gs_vm *vm, const char *vf)
{
	for (unsigned int j = 0; j < vm->nat; j++)
		if (!strcmp(vm->at[j].vf, vf))
			return (int)j;
	return -1;
}

/* After vf was added to vm (read before the change): how many VFs of the card the VM has now; several work, as NVIDIA's multi-vGPU (D151). */
static void print_added(const struct vmctx *x, const struct gs_vm *vm, int ci, const char *vf)
{
	unsigned int n = vfs_of(x, vm, ci) + 1;

	printf("%s %s now has VF %s. It has %u VF%s of %s.\n", !strcmp(vm->manager, "proxmox") ? "VM" : "domain", vm->ref, vf, n, n == 1 ? "" : "s",
	       x->cards[ci].pf.str);
}

/*
 * Before attach adds a VF, after the refusals of the VM's manager. Without --vf, a VM that has a VF of card ci in the form attach writes
 * keeps it and nothing changes, so a second run changes nothing (setup and scripts run attach again); the line names that VF and the
 * command that adds another one (D151). A VM with VM_VGPU_MAX vGPUs gets no more. -1 when attach goes on, else its result.
 */
static int attach_stops(struct vmctx *x, const struct gs_vm *vm, int ci, const struct gs_vm_opts *o)
{
	const char *pf = x->cards[ci].pf.str, *word = !strcmp(vm->manager, "proxmox") ? "VM" : "domain", *has;
	char next[GS_BDF_STR_SIZE], why[640];
	unsigned int j;

	for (j = 0; !o->vf && j < vm->nat; j++) {
		const struct gs_vm_attach *a = &vm->at[j];

		if ((a->form == GS_VF_MDEV || (a->form == GS_VF_MAPPING && a->type) || a->form == GS_VF_HOSTDEV_UNMANAGED) && attach_card(x, a) == ci)
			break;
	}
	if (!o->vf && j < vm->nat) {
		has = vm->at[j].mapping[0] ? vm->at[j].mapping : vm->at[j].vf;
		if (!choose_vf(x, ci, vm, NULL, next, sizeof(next), why, sizeof(why)))
			printf("%s %s already has %s%s of %s; nothing changed. To add another VF of %s, run: sudo geforce-sriov vm attach %s --vf %s\n", word,
			       vm->ref, vm->at[j].mapping[0] ? "the mapping " : "VF ", has, pf, pf, vm->ref, next);
		else
			printf("%s %s already has %s%s of %s; nothing changed. No other VF of %s is free now (`sudo geforce-sriov vm list` shows the free VFs)\n",
			       word, vm->ref, vm->at[j].mapping[0] ? "the mapping " : "VF ", has, pf, pf);
		x->kept = 1;
		return VM_OK;
	}
	if (vfs_of(x, vm, -1) >= VM_VGPU_MAX && !(o->vf && attach_of_vf(vm, o->vf) >= 0)) {
		fprintf(stderr, "geforce-sriov: refused, nothing changed: %s %s already has %u vGPUs, the most that NVIDIA's vGPU software gives one VM. "
			"Remove one with `sudo geforce-sriov vm detach %s --vf ADDRESS` first\n", word, vm->ref, VM_VGPU_MAX, vm->ref);
		return VM_REFUSED;
	}
	return -1;
}

/*
 * What `check` tells of the card a VF was typed on: its memory not judged against the type (the table or the memory was not read this
 * boot), or a VM of the type that got less frame buffer than the type at its last start (the card's memory, divided among its VFs, holds fewer).
 */
static void type_fit_warnings(const struct vmctx *x, const struct gs_vm_card *c, unsigned int type)
{
	struct gs_vf_fb fb[64];
	char p[GS_PATH_MAX], line[768], *xml;
	unsigned int n;
	size_t len;

	if (c->fit_unread[0])
		fprintf(stderr, "geforce-sriov: warning: %s: %s\n", c->pf.str, c->fit_unread);
	if (gs_pathf(p, sizeof(p), "%s%s", x->h->root ? x->h->root : "", GS_VGPU_CONFIG) || gs_read_whole(p, &xml, &len, 64u << 20))
		return;
	n = gs_vgpu_framebuffer_mib(xml, type) ? gs_mgr_framebuffers(x->h, fb, sizeof(fb) / sizeof(fb[0])) : 0;
	for (unsigned int j = 0; j < c->nvf; j++)
		if (c->vf_type[j] == type && gs_vf_fb_line(fb, n, xml, &c->pf, &c->vf[j], type, line, sizeof(line))) {
			fprintf(stderr, "geforce-sriov: warning: %s\n", line);
			break;
		}
	free(xml);
}

/*
 * VM_OK when card ci can give vf its planned type now: a card in equal-size mode offers only the size its typed VFs have, so a VF typed by
 * hand (or by a running VM) with another size is named, and VM_REFUSED after the message; nothing is written either way.
 */
static int type_free(const struct vmctx *x, int ci, const char *vf)
{
	const struct gs_vm_card *c = &x->cards[ci];
	unsigned int type = planned_type(c, vf);

	for (unsigned int j = 0; !c->mixed && j < c->nvf; j++) {
		unsigned int t = gs_vm_vf_type(x->h->sys, c->vf[j].str);

		if (t && t != type) {
			fprintf(stderr, "geforce-sriov: refused, nothing changed: %s has vGPU type %u, and %s runs one vGPU size at a time, so it does not offer "
				"type %u for %s now. Stop the VM that uses %s, or write 0 to its nvidia/current_vgpu_type, then attach again\n",
				c->vf[j].str, t, c->pf.str, type, vf, c->vf[j].str);
			return VM_REFUSED;
		}
	}
	return VM_OK;
}

/*
 * The VF's vGPU type, set before a VM definition names it: libvirt and QEMU keep a type once it is set, and NVIDIA's default gives a VF a
 * type only when a VM is attached; on Proxmox only a keeper card's VF (gs_frl_keeper()). set gets 1 when this call wrote the type (the
 * caller undoes it when the definition write fails). VM_OK, or VM_REFUSED after the message; nothing is written then.
 */
static int type_vf(struct vmctx *x, int ci, const char *vf, int *set)
{
	const struct gs_vm_card *c = &x->cards[ci];
	unsigned int type = planned_type(c, vf);
	struct gs_addr a;
	int r;

	*set = 0;
	if (gs_vm_vf_type(x->h->sys, vf) == type)
		return VM_OK;
	if ((r = type_free(x, ci, vf)) != VM_OK)
		return r;
	if (gs_addr_parse(vf, &a) || gs_vf_bring_up(x->h, x->cfg, &c->pf, &a, type, ATTACH_TYPE_WAIT_MS)) {
		fprintf(stderr, "geforce-sriov: refused: %s did not take vGPU type %u (the line above says why), so the VM definition was not changed\n", vf, type);
		return VM_REFUSED;
	}
	*set = 1;
	type_fit_warnings(x, c, type);
	return VM_OK;
}

/* Type 0 again on a VF that type_vf() typed, after the definition write failed: the memory goes back to the card. */
static void untype_vf(struct vmctx *x, int ci, const char *vf)
{
	struct gs_addr a;
	char had[16];

	snprintf(had, sizeof(had), "%u", planned_type(&x->cards[ci], vf));
	if (!gs_addr_parse(vf, &a))
		gs_vf_type_zero(x->h, &x->cards[ci].pf, &a, had);
}

/* The lowest hostpci slot not in *used, marked used now; -1 when every one is taken. */
static int free_slot(unsigned int *used)
{
	for (unsigned int s = 0; s < GS_PVE_HOSTPCI_MAX; s++)
		if (!(*used & 1u << s)) {
			*used |= 1u << s;
			return (int)s;
		}
	return -1;
}

/* The Proxmox VFs of card c the VM has after a write of lines: those in Proxmox's own form it keeps, and the lines. */
static unsigned int vfs_after(const struct vmctx *x, const struct gs_vm *vm, int c, const int *lci, unsigned int nl)
{
	unsigned int n = 0;

	for (unsigned int j = 0; j < vm->nat; j++)
		n += (vm->at[j].form == GS_VF_MDEV || (vm->at[j].form == GS_VF_MAPPING && vm->at[j].type)) && attach_card(x, &vm->at[j]) == c;
	for (unsigned int k = 0; k < nl; k++)
		n += lci[k] == c;
	return n;
}

/*
 * Proxmox: a VF is Proxmox's own PCI device line, hostpciN: <VF>,mdev=nvidia-<type>,pcie=1 (D165; D32 measured it). Proxmox sets the type
 * at each start and writes 0 at each stop (qemu-server PCI/Mdev.pm), so the VF is typed here only on a keeper card, whose cap needs the
 * type in place before the start. Every other hostpci form of a VF of ours the VM has is replaced in the same write: a hostpci line without
 * mdev= (plain or driver=keep) gets mdev= on the same slot, and a mapping without mdev= goes for a VF of its card. A VF in the args: line
 * is the user's: attach refuses until it is removed. Without --vf a VM that has a VF of card ci in Proxmox's form keeps it; --vf adds that
 * VF (several per VM, D151). A slot is never set and deleted in one write: Proxmox refuses that.
 */
static int attach_proxmox(struct vmctx *x, const struct gs_vm *listed, int ci, const struct gs_vm_opts *o, int *tools)
{
	struct pve_snap s;
	const struct gs_vm *vm = &s.vm;
	struct gs_gt_change gt;
	struct pve_line line[GS_PVE_HOSTPCI_MAX];
	char lvf[GS_PVE_HOSTPCI_MAX][GS_BDF_STR_SIZE], was[GS_PVE_HOSTPCI_MAX][GS_BDF_STR_SIZE + 48], gone[GS_VM_AT_MAX][GS_MAP_NAME_MAX + 32];
	char del[GS_VM_AT_MAX * 16 + 8] = "", vf[GS_BDF_STR_SIZE], why[640], conf[GS_PATH_MAX], backup[GS_PATH_MAX];
	int lci[GS_PVE_HOSTPCI_MAX], typed[GS_PVE_HOSTPCI_MAX] = { 0 }, need[GS_CFG_MAX_BDFS] = { 0 };
	unsigned int nl = 0, nconv, ngone = 0, used, have = 0, total = 0;
	const char *bad;
	int rc = VM_REFUSED, r, utc, again = 0, want = !x->cfg->guest_tools_off && !o->no_guest_tools, planned = -1;

	memset(&gt, 0, sizeof(gt));
	if (pve_snapshot(x, listed->ref, &s))
		return VM_REFUSED;
	if ((bad = refusal_for(vm))) {
		fprintf(stderr, "geforce-sriov: refused, nothing changed: proxmox %s: %s\n", vm->ref, bad);
		goto out;
	}
	if (!vm->q35) {
		fprintf(stderr, "geforce-sriov: refused, nothing changed: VM %s is not a q35 machine, and a PCI-Express device needs q35. Run `qm set %s --machine q35` first "
			"(use OVMF firmware for a Windows guest)\n", vm->ref, vm->ref);
		goto out;
	}
	/* What the VM has of ours: Proxmox's own form stays, every other form is replaced by it. */
	used = vm->hostpci_used;
	for (unsigned int j = 0; j < vm->nat; j++) {
		const struct gs_vm_attach *a = &vm->at[j];
		int c = attach_card(x, a);

		if (c < 0)
			continue;
		if (a->form == GS_VF_MDEV || (a->form == GS_VF_MAPPING && a->type)) {
			have += c == ci;
			total++;
			continue;
		}
		if (a->form == GS_VF_MAPPING) {
			snprintf(del + strlen(del), sizeof(del) - strlen(del), "%s%s", del[0] ? "," : "", a->slot);
			snprintf(gone[ngone++], sizeof(gone[0]), "%s (the mapping %.*s without mdev=)", a->slot, (int)GS_MAP_NAME_MAX - 1, a->mapping);
			need[c] = 1;
			continue;
		}
		if (a->form == GS_VF_ARGS) {
			fprintf(stderr, "geforce-sriov: refused, nothing changed: VM %s gives VF %s through its args: line, which this command does not edit. "
				"Remove that device from the args: line, then attach again\n", vm->ref, a->vf);
			goto out;
		}
		gs_copy(line[nl].slot, sizeof(line[nl].slot), a->slot);
		snprintf(was[nl], sizeof(was[nl]), "%s (VF %s without mdev=)", a->slot, a->vf);
		gs_copy(lvf[nl], sizeof(lvf[nl]), a->vf);
		lci[nl++] = c;
		have += c == ci;
		total++;
	}
	nconv = nl;
	/* Nothing to replace: a VM that has a VF of the card keeps it (attach_stops()). */
	if (!nconv && !ngone && (r = attach_stops(x, vm, ci, o)) >= 0) {
		rc = r;
		goto out;
	}
	/* The VFs to add: --vf when the VM does not have it, else one of card ci when the VM has none, and one of each card whose mapping goes. */
	if (o->vf) {
		int ex = attach_of_vf(vm, o->vf);

		need[ci] = ex < 0;
		again = ex >= 0 && (vm->at[ex].form == GS_VF_MDEV || vm->at[ex].form == GS_VF_MAPPING);
	} else if (!have) {
		need[ci] = 1;
	}
	for (unsigned int c = 0; c < x->ncards; c++) {
		int slot;

		if (!need[c])
			continue;
		if (choose_vf(x, (int)c, vm, (int)c == ci ? o->vf : NULL, vf, sizeof(vf), why, sizeof(why))) {
			fprintf(stderr, "geforce-sriov: refused, nothing changed: %s\n", why);
			goto out;
		}
		if (total >= VM_VGPU_MAX) {
			fprintf(stderr, "geforce-sriov: refused, nothing changed: VM %s already has %u vGPUs, the most that NVIDIA's vGPU software gives one VM. "
				"Remove one with `sudo geforce-sriov vm detach %s --vf ADDRESS` first\n", vm->ref, VM_VGPU_MAX, vm->ref);
			goto out;
		}
		if ((slot = free_slot(&used)) < 0)
			goto full;
		snprintf(line[nl].slot, sizeof(line[nl].slot), "hostpci%d", slot);
		gs_copy(lvf[nl], sizeof(lvf[nl]), vf);
		lci[nl++] = (int)c;
		total++;
	}
	for (unsigned int k = 0; k < nl; k++)
		snprintf(line[k].value, sizeof(line[k].value), "%.*s,mdev=nvidia-%u,pcie=1", (int)GS_BDF_STR_SIZE - 1, lvf[k],
			 planned_type(&x->cards[lci[k]], lvf[k]));
	if (again) {
		/* --vf names a VF the VM has in Proxmox's form: only a keeper card's VF gets its type (and cap) again. */
		int set = 0;

		if (x->cards[ci].keeper && (rc = type_vf(x, ci, o->vf, &set)) != VM_OK)
			goto out;
		if (set)
			printf("VM %s already has VF %s of %s; its vGPU type %u and the frame-rate cap are set again\n", vm->ref, o->vf, x->cards[ci].pf.str,
			       planned_type(&x->cards[ci], o->vf));
		else
			printf("VM %s already has VF %s of %s; nothing changed\n", vm->ref, o->vf, x->cards[ci].pf.str);
	}
	utc = nl && vm->win && !vm->clock_utc;
	/* The guest tools ISO goes in with the VF: one backup, one `qm set` under the digest. */
	if (want)
		planned = gs_guesttools_plan(x->h, x->cfg, vm, 0, &gt);
	if (nl || del[0] || (!planned && gt.n)) {
		if (pve_conf_path(x, vm->ref, conf, sizeof(conf)) || gs_vm_backup(x->h, "proxmox", vm->ref, conf, "conf", backup, sizeof(backup))) {
			fprintf(stderr, "geforce-sriov: cannot write a backup of VM %s; nothing changed\n", vm->ref);
			rc = VM_FAIL;
			goto out;
		}
		for (unsigned int k = 0; k < ngone; k++)
			printf("VM %s: removing %s\n", vm->ref, gone[k]);
		for (unsigned int k = 0; k < nl; k++)
			printf("VM %s: %s%s%s VF %s (vGPU type %u): %s: %s\n", vm->ref, k < nconv ? "replacing " : "adding", k < nconv ? was[k] : "",
			       k < nconv ? " with" : "", lvf[k], planned_type(&x->cards[lci[k]], lvf[k]), line[k].slot, line[k].value);
		if (utc)
			printf("VM %s: setting localtime: 0 (a Windows guest's clock in UTC)\n", vm->ref);
		/* A keeper card's VF gets its type and cap before the start; on any other card Proxmox sets the type at the start. */
		for (unsigned int k = 0; k < nl; k++) {
			r = x->cards[lci[k]].keeper ? type_vf(x, lci[k], lvf[k], &typed[k]) : type_free(x, lci[k], lvf[k]);
			if (r != VM_OK) {
				rc = r;
				goto untype;
			}
		}
		if ((rc = pve_write(x, vm, s.digest, del, line, nl, utc, planned ? NULL : &gt, backup)) != VM_OK)
			goto untype;
		gs_vm_print_restore("proxmox", vm->ref, backup);
		for (unsigned int k = nconv; k < nl; k++) {
			unsigned int n = vfs_after(x, vm, lci[k], lci, nl);

			printf("VM %s now has VF %s. It has %u VF%s of %s.\n", vm->ref, lvf[k], n, n == 1 ? "" : "s", x->cards[lci[k]].pf.str);
		}
		if (!planned)
			pve_restore_boot(x, vm, &gt);
	}
	rc = VM_OK;
	if (!want)
		goto out;
	if (planned) {
		fputs(gt.why, stderr);
	} else {
		gs_guesttools_said(vm, &gt, 0);
		*tools = 1;
	}
	goto out;
full:
	fprintf(stderr, "geforce-sriov: refused, nothing changed: VM %s uses every PCI device line Proxmox has (hostpci0 to hostpci%u). Remove one, then attach again\n",
		vm->ref, GS_PVE_HOSTPCI_MAX - 1);
	goto out;
untype:
	for (unsigned int k = 0; k < nl; k++)
		if (typed[k])
			untype_vf(x, lci[k], lvf[k]);
out:
	return rc;
}

/*
 * After a detach: type 0 on each VF the change took from vm that no other VM names and no QEMU process holds. NVIDIA's default: the
 * memory of the type goes back to the card, as Proxmox's own mdev flow does at a VM stop. A write that fails is told by
 * gs_vf_type_zero(); the detach itself is done.
 */
static void release_vfs(struct vmctx *x, const struct gs_vm *vm, const struct gs_vm_opts *o, int ci)
{
	for (unsigned int j = 0; j < vm->nat; j++) {
		const struct gs_vm_attach *a = &vm->at[j];
		int c = a->vf[0] ? card_index_of_vf(x, a->vf) : -1;
		unsigned int t;
		struct gs_addr addr;
		char had[16];

		if (c < 0 || !detach_selected(x, a, ci, o) || holder_of(x, vm, a->vf) || !(t = gs_vm_vf_type(x->h->sys, a->vf)) ||
		    gs_addr_parse(a->vf, &addr))
			continue;
		snprintf(had, sizeof(had), "%u", t);
		gs_vf_type_zero(x->h, &x->cards[c].pf, &addr, had);
	}
}

static int detach_proxmox(struct vmctx *x, const struct gs_vm *listed, const struct gs_vm_opts *o, int ci)
{
	struct pve_snap s;
	const struct gs_vm *vm = &s.vm;
	struct gs_gt_change gt;
	char del[GS_VM_AT_MAX * 16 + 8] = "", conf[GS_PATH_MAX], backup[GS_PATH_MAX];
	const char *bad, *removed[GS_VM_AT_MAX];
	unsigned int nr = 0, remaining = 0;
	int rc = VM_REFUSED;

	memset(&gt, 0, sizeof(gt));
	if (pve_snapshot(x, listed->ref, &s))
		return VM_REFUSED;
	if ((bad = refusal_for(vm))) {
		fprintf(stderr, "geforce-sriov: refused, nothing changed: proxmox %s: %s\n", vm->ref, bad);
		goto out;
	}
	for (unsigned int j = 0; j < vm->nat; j++) {
		const struct gs_vm_attach *a = &vm->at[j];

		if (!detach_selected(x, a, ci, o))
			continue;
		if (a->form == GS_VF_ARGS) {
			fprintf(stderr, "geforce-sriov: refused, nothing changed: VM %s gives VF %s through its args: line, which this command does not edit. "
				"Remove that device from the args: line by hand\n", vm->ref, a->vf);
			goto out;
		}
		if (!a->slot[0])
			continue;
		snprintf(del + strlen(del), sizeof(del) - strlen(del), "%s%s", del[0] ? "," : "", a->slot);
		removed[nr++] = a->slot;
	}
	if (!nr) {
		printf("VM %s holds no device of a selected GPU%s; nothing changed\n", vm->ref, o->vf ? " at that address" : "");
		rc = VM_OK;
		goto out;
	}
	/* The guest tools ISO goes with the last package VF the VM holds, in the same write. */
	for (unsigned int j = 0; j < vm->nat; j++)
		remaining += attach_card(x, &vm->at[j]) >= 0 && !detach_selected(x, &vm->at[j], ci, o);
	if (!remaining && gs_guesttools_plan(x->h, x->cfg, vm, 1, &gt))
		memset(&gt, 0, sizeof(gt));
	if (pve_conf_path(x, vm->ref, conf, sizeof(conf)) || gs_vm_backup(x->h, "proxmox", vm->ref, conf, "conf", backup, sizeof(backup))) {
		fprintf(stderr, "geforce-sriov: cannot write a backup of VM %s; nothing changed\n", vm->ref);
		rc = VM_FAIL;
		goto out;
	}
	for (unsigned int k = 0; k < nr; k++)
		printf("VM %s: removing %s\n", vm->ref, removed[k]);
	if ((rc = pve_write(x, vm, s.digest, del, NULL, 0, 0, &gt, backup)) == VM_OK) {
		gs_vm_print_restore("proxmox", vm->ref, backup);
		pve_restore_boot(x, vm, &gt);
		gs_guesttools_said(vm, &gt, 1);
		release_vfs(x, vm, o, ci);
	}
out:
	return rc;
}

/* ---- libvirt ------------------------------------------------------------------------------------------------------------------ */

static char *xml_dup_insert(const char *text, size_t at, const char *ins)
{
	size_t tl = strlen(text), il = strlen(ins);
	char *out = malloc(tl + il + 1);

	if (!out)
		return NULL;
	memcpy(out, text, at);
	memcpy(out + at, ins, il);
	memcpy(out + at + il, text + at, tl - at + 1);
	return out;
}

static void alias_of(const char *vf, char *out, size_t len)
{
	unsigned int d, b, s, f;

	sscanf(vf, "%x:%x:%x.%x", &d, &b, &s, &f);
	snprintf(out, len, "ua-gs-%04x-%02x-%02x-%x", d, b, s, f);
}

/* The hostdev block of VF vf: [start, end) in text, from the line's indent to the end of </hostdev>; 0 when there is none. */
static int find_hostdev(const char *text, const char *vf, const char **s, const char **e)
{
	unsigned int d, b, s_, f;
	char want[96];

	sscanf(vf, "%x:%x:%x.%x", &d, &b, &s_, &f);
	snprintf(want, sizeof(want), "function='0x%x'", f);
	for (const char *p = text; (p = strstr(p, "<hostdev"));) {
		const char *end = strstr(p, "</hostdev>");
		char bus[32], slot[32], dom[32];
		const char *src;

		if (!end)
			return 0;
		src = strstr(p, "<address");
		if (src && src < end) {
			const char *ae = strchr(src, '>');

			if (ae && strstr(src, "domain='") && strstr(src, want) && strstr(src, want) < ae) {
				snprintf(dom, sizeof(dom), "domain='0x%04x'", d);
				snprintf(bus, sizeof(bus), "bus='0x%02x'", b);
				snprintf(slot, sizeof(slot), "slot='0x%02x'", s_);
				if (strstr(src, dom) && strstr(src, dom) < ae && strstr(src, bus) && strstr(src, bus) < ae && strstr(src, slot) &&
				    strstr(src, slot) < ae) {
					const char *st = p;

					while (st > text && (st[-1] == ' ' || st[-1] == '\t'))
						st--;
					*s = st;
					*e = end + strlen("</hostdev>");
					if (**e == '\n')
						(*e)++;
					return 1;
				}
			}
		}
		p = end + 1;
	}
	return 0;
}

/* The start of the line that holds p: an insertion there keeps the indent of the closing tag. */
static size_t line_start(const char *text, const char *p)
{
	while (p > text && (p[-1] == ' ' || p[-1] == '\t'))
		p--;
	return (size_t)(p - text);
}

static char *libvirt_attach_text(const char *xml, const char *vf)
{
	char alias[48], block[1024];
	unsigned int d, bus, s, f;
	const char *dev = strstr(xml, "</devices>");

	if (!dev)
		return NULL;
	alias_of(vf, alias, sizeof(alias));
	sscanf(vf, "%x:%x:%x.%x", &d, &bus, &s, &f);
	snprintf(block, sizeof(block),
		 "    <hostdev mode='subsystem' type='pci' managed='no'>\n      <source>\n        <address domain='0x%04x' bus='0x%02x' slot='0x%02x' function='0x%x'/>\n"
		 "      </source>\n      <alias name='%s'/>\n    </hostdev>\n", d, bus, s, f, alias);
	return xml_dup_insert(xml, line_start(xml, dev), block);
}

/* The XML without the hostdev of vf; NULL when there is no such hostdev. */
static char *libvirt_detach_text(const char *xml, const char *vf)
{
	const char *s, *e;
	char *out;

	if (!find_hostdev(xml, vf, &s, &e))
		return NULL;
	out = malloc(strlen(xml) + 1);
	if (!out)
		return NULL;
	memcpy(out, xml, (size_t)(s - xml));
	strcpy(out + (s - xml), e);
	return out;
}

static int libvirt_define(struct vmctx *x, const struct gs_vm *vm, const char *text, const char *backup)
{
	const char *dir = x->h->state_dir ? x->h->state_dir : GS_STATE_DIR;
	char path[GS_PATH_MAX];
	const char *argv[4];

	if (gs_pathf(path, sizeof(path), "%s/" GS_VM_BACKUPS_NAME "/libvirt-%s.new.xml", dir, vm->ref) || gs_write_file_atomic(path, text, strlen(text), 0600)) {
		fprintf(stderr, "geforce-sriov: cannot write the new definition; nothing changed\n");
		return VM_FAIL;
	}
	argv[0] = "virsh";
	argv[1] = "define";
	argv[2] = path;
	argv[3] = NULL;
	if (gs_host_run(x->h, argv, QM_MS)) {
		fprintf(stderr, "geforce-sriov: `virsh define` refused the new definition; the domain is as it was. The unused backup is kept at %s\n", backup);
		unlink(path);
		return VM_FAIL;
	}
	unlink(path);
	return VM_OK;
}

static int libvirt_xml_path(struct vmctx *x, const char *name, char *p, size_t len)
{
	return gs_pathf(p, len, "%s/etc/libvirt/qemu/%s.xml", x->root, name);
}

static int attach_libvirt(struct vmctx *x, const struct gs_vm *vm, int ci, const struct gs_vm_opts *o)
{
	char vf[GS_BDF_STR_SIZE] = "", why[640], file[GS_PATH_MAX], backup[GS_PATH_MAX], *xml, *neu = NULL;
	const char *want = o->vf;
	size_t xl;
	int ex, typed, r;

	if (!vm->q35) {
		fprintf(stderr, "geforce-sriov: refused, nothing changed: domain %s is not a q35 machine, and a PCI-Express device needs q35. Run `virsh edit %s` and "
			"change <type machine='...'> to a q35 type (use OVMF firmware for a Windows guest), then attach again\n", vm->ref, vm->ref);
		return VM_REFUSED;
	}
	if ((r = attach_stops(x, vm, ci, o)) >= 0)
		return r;
	/* Without --vf, a hostdev of the card with managed='yes' is the one to correct. */
	for (unsigned int j = 0; !want && j < vm->nat; j++)
		if (vm->at[j].form == GS_VF_HOSTDEV_MANAGED && card_index_of_vf(x, vm->at[j].vf) == ci)
			want = vm->at[j].vf;
	if (choose_vf(x, ci, vm, want, vf, sizeof(vf), why, sizeof(why))) {
		fprintf(stderr, "geforce-sriov: refused, nothing changed: %s\n", why);
		return VM_REFUSED;
	}
	ex = attach_of_vf(vm, vf);
	if (ex >= 0 && vm->at[ex].form == GS_VF_HOSTDEV_UNMANAGED) {
		if ((r = type_vf(x, ci, vf, &typed)) != VM_OK)
			return r;
		printf("domain %s already has VF %s as an unmanaged hostdev; %s\n", vm->ref, vf, typed ? "its vGPU type is set again" : "nothing changed");
		return VM_OK;
	}
	if (libvirt_xml_path(x, vm->ref, file, sizeof(file)) || gs_read_whole(file, &xml, &xl, 4 << 20)) {
		fprintf(stderr, "geforce-sriov: cannot read the definition of domain %s; nothing changed\n", vm->ref);
		return VM_FAIL;
	}
	if (ex >= 0 && vm->at[ex].form == GS_VF_HOSTDEV_MANAGED) {
		/* the one change: managed='yes' to managed='no' in the hostdev of this VF */
		const char *s, *e;

		if (find_hostdev(xml, vf, &s, &e)) {
			const char *m = strstr(s, "managed='yes'"), *m2 = strstr(s, "managed=\"yes\"");

			if (m2 && m2 < e && (!m || m2 < m))
				m = m2;
			if (m && m < e) {
				neu = malloc(xl + 1);
				if (neu) {
					memcpy(neu, xml, (size_t)(m - xml));
					memcpy(neu + (m - xml), "managed='no'", strlen("managed='no'"));
					strcpy(neu + (m - xml) + strlen("managed='no'"), m + strlen("managed='yes'"));
				}
			}
		}
	} else {
		neu = libvirt_attach_text(xml, vf);
	}
	free(xml);
	if (!neu) {
		fprintf(stderr, "geforce-sriov: cannot place the device in the definition of domain %s (no <devices> section?); nothing changed\n", vm->ref);
		return VM_FAIL;
	}
	if (gs_vm_backup(x->h, "libvirt", vm->ref, file, "xml", backup, sizeof(backup))) {
		free(neu);
		fprintf(stderr, "geforce-sriov: cannot write a backup of domain %s; nothing changed\n", vm->ref);
		return VM_FAIL;
	}
	printf("domain %s: %s VF %s as an unmanaged hostdev\n", vm->ref, ex >= 0 ? "correcting" : "adding", vf);
	if ((r = type_vf(x, ci, vf, &typed)) != VM_OK) {
		free(neu);
		return r;
	}
	if (libvirt_define(x, vm, neu, backup)) {
		if (typed)
			untype_vf(x, ci, vf);
		free(neu);
		return VM_FAIL;
	}
	free(neu);
	gs_vm_print_restore("libvirt", vm->ref, backup);
	if (vm->win && !vm->clock_utc)
		printf("A Windows guest also needs its clock in UTC: add <clock offset='utc'/> to the domain (`virsh edit %s`).\n", vm->ref);
	if (ex >= 0)
		puts(STALE_DEVICE_NOTE);
	else
		print_added(x, vm, ci, vf);
	return VM_OK;
}

static int detach_libvirt(struct vmctx *x, const struct gs_vm *vm, const struct gs_vm_opts *o, int ci)
{
	char file[GS_PATH_MAX], backup[GS_PATH_MAX], *xml, *cur;
	size_t xl;
	unsigned int removed = 0;

	if (libvirt_xml_path(x, vm->ref, file, sizeof(file)) || gs_read_whole(file, &xml, &xl, 4 << 20)) {
		fprintf(stderr, "geforce-sriov: cannot read the definition of domain %s; nothing changed\n", vm->ref);
		return VM_FAIL;
	}
	cur = xml;
	for (unsigned int j = 0; j < vm->nat; j++) {
		const struct gs_vm_attach *a = &vm->at[j];
		char *next;

		if (!detach_selected(x, a, ci, o))
			continue;
		next = libvirt_detach_text(cur, a->vf);
		if (next) {
			if (cur != xml)
				free(cur);
			cur = next;
			removed++;
		}
	}
	if (!removed) {
		printf("domain %s holds no device of a selected GPU%s; nothing changed\n", vm->ref, o->vf ? " at that address" : "");
		free(xml);
		return VM_OK;
	}
	if (gs_vm_backup(x->h, "libvirt", vm->ref, file, "xml", backup, sizeof(backup))) {
		fprintf(stderr, "geforce-sriov: cannot write a backup of domain %s; nothing changed\n", vm->ref);
		if (cur != xml)
			free(cur);
		free(xml);
		return VM_FAIL;
	}
	printf("domain %s: removing %u hostdev%s\n", vm->ref, removed, removed == 1 ? "" : "s");
	if (libvirt_define(x, vm, cur, backup)) {
		free(cur);
		free(xml);
		return VM_FAIL;
	}
	gs_vm_print_restore("libvirt", vm->ref, backup);
	release_vfs(x, vm, o, ci);
	if (cur != xml)
		free(cur);
	free(xml);
	return VM_OK;
}

/* ---- attach, detach ------------------------------------------------------------------------------------------------------------ */

/* The lines name --vf, else the VF an attach would take (the first free one), else the card's first VF. The plain QEMU root port is the
 * VM's next one: its number is the count of VFs the VM has. */
static void print_lines(struct vmctx *x, int ci, const struct gs_vm_opts *o, const struct gs_vm *vm)
{
	char text[4096], pick[GS_BDF_STR_SIZE], why[640];
	const struct gs_vm_card *c = &x->cards[ci];
	const char *vf = o->vf;
	struct gs_addr fv[1];

	if (!vf && vm && !choose_vf(x, ci, vm, NULL, pick, sizeof(pick), why, sizeof(why)))
		vf = pick;
	else if (!vf && !vm && free_vfs(x, ci, fv, 1))
		vf = fv[0].str;
	if (vm && !strcmp(vm->manager, "libvirt")) {
		gs_vm_attach_text(GS_HV_LIBVIRT, c, vf, vm->nat, text, sizeof(text));
		fputs(text, stdout);
	} else if (vm && !strcmp(vm->manager, "proxmox")) {
		gs_vm_attach_text(GS_HV_PROXMOX, c, vf, vm->nat, text, sizeof(text));
		fputs(text, stdout);
	} else if (vm) {
		gs_vm_attach_text(GS_HV_QEMU, c, vf, vm->nat, text, sizeof(text));
		fputs(text, stdout);
	} else {
		/* no VM named: the text of every manager that is here, and always the plain QEMU lines */
		char p[GS_PATH_MAX];

		if (!gs_pathf(p, sizeof(p), "%s/etc/pve/qemu-server", x->root) && gs_exists(p)) {
			gs_vm_attach_text(GS_HV_PROXMOX, c, vf, 0, text, sizeof(text));
			fputs(text, stdout);
		}
		if (!gs_pathf(p, sizeof(p), "%s/etc/libvirt/qemu", x->root) && gs_exists(p)) {
			gs_vm_attach_text(GS_HV_LIBVIRT, c, vf, 0, text, sizeof(text));
			fputs(text, stdout);
		}
		gs_vm_attach_text(GS_HV_QEMU, c, vf, 0, text, sizeof(text));
		fputs(text, stdout);
	}
}

/* A change needs every VM definition and the mapping file: when one cannot be read, which VFs the other VMs hold is not known. */
static int refuse_unreadable(const struct vmctx *x, const char *sub, const char *ref)
{
	if (!x->unreadable[0])
		return 0;
	fprintf(stderr, "geforce-sriov: refused, nothing changed: cannot read %s, so which VFs the VMs hold is not known. Make it readable (run as root), "
		"then run `sudo geforce-sriov vm %s %s` again\n", x->unreadable, sub, ref);
	return 1;
}

/* The one-line verdict of `check` on the GPU an attach used: check's own reading, with its first NOT READY line as the reason. */
static void print_check_verdict(const struct vmctx *x, int ci)
{
	const char *pf = x->cards[ci].pf.str;
	struct gs_activate_opts o;
	char line[512], why[512] = "";
	FILE *f = tmpfile();
	int out = dup(STDOUT_FILENO), err = dup(STDERR_FILENO), rc;

	if (!f || out < 0 || err < 0) {
		if (f)
			fclose(f);
		close(out);
		close(err);
		return;
	}
	memset(&o, 0, sizeof(o));
	o.devices[0] = x->cards[ci].pf;
	o.ndevices = 1;
	fflush(stdout);
	fflush(stderr);
	dup2(fileno(f), STDOUT_FILENO);
	dup2(fileno(f), STDERR_FILENO);
	rc = gs_check_vfs(x->h, x->cfg, &o);
	fflush(stdout);
	fflush(stderr);
	dup2(out, STDOUT_FILENO);
	dup2(err, STDERR_FILENO);
	close(out);
	close(err);
	rewind(f);
	while (!why[0] && fgets(line, sizeof(line), f))
		if (!strncmp(line, "NOT READY", 9))
			gs_copy(why, sizeof(why), line + 9 + strspn(line + 9, " :"));
	fclose(f);
	why[strcspn(why, "\n")] = '\0';
	if (rc == GS_EXIT_OK)
		printf("Check: every VF of %s is ready.\n", pf);
	else
		printf("Check: %s is not ready: %s\n", pf, why[0] ? why : "sudo geforce-sriov check says why");
}

static int do_attach(struct vmctx *x, const struct gs_vm_opts *o)
{
	const struct gs_vm *vm = NULL;
	const char *bad;
	char why[256];
	int ci, rc;

	if (o->ref && !o->print && refuse_unreadable(x, "attach", o->ref))
		return VM_REFUSED;
	if (o->ref && !(vm = find_vm(x, o->ref))) {
		fprintf(stderr, "geforce-sriov: refused, nothing changed: no VM '%s' (`sudo geforce-sriov vm list` shows the VMs)\n", o->ref);
		return VM_REFUSED;
	}
	if ((ci = pick_card(x, vm, o, why, sizeof(why))) < 0) {
		fprintf(stderr, "geforce-sriov: refused, nothing changed: %s\n", why);
		return VM_REFUSED;
	}
	if (o->print) {
		print_lines(x, ci, o, vm);
		return VM_OK;
	}
	if ((bad = refusal_for(vm))) {
		fprintf(stderr, "geforce-sriov: refused, nothing changed: %s %s: %s\n", vm->manager, vm->ref, bad);
		if (!strcmp(vm->manager, "qemu"))
			print_lines(x, ci, o, vm);
		return VM_REFUSED;
	}
	int tools = 0;

	if (!strcmp(vm->manager, "proxmox"))
		rc = attach_proxmox(x, vm, ci, o, &tools);
	else
		rc = attach_libvirt(x, vm, ci, o);
	if (rc != VM_OK || x->kept)
		return rc;
	/* The VM gets the guest tools with its vGPU; a missing ISO is told and does not undo the attachment. A libvirt domain is told the commands. */
	if (strcmp(vm->manager, "proxmox"))
		tools = !x->cfg->guest_tools_off && !o->no_guest_tools && gs_guesttools_vm(x->h, x->cfg, vm, 0) == GS_EXIT_OK;

	/* The host display's memory against the card's VMs, this one now among them (D172): told, never judged. */
	gs_desk_mem_print(x->h, x->cfg, &x->cards[ci].pf, stderr, "geforce-sriov: warning: ");
	print_check_verdict(x, ci);
	printf("Next: sudo geforce-sriov check && %s %s\n", strcmp(vm->manager, "proxmox") ? "virsh start" : "qm start", vm->ref);
	if (tools)
		printf("In the VM, run the guest tools from the CD drive: they offer NVIDIA's guest driver installer.\n");
	else
		printf("In the VM, install NVIDIA's vGPU guest driver, then set up its license as NVIDIA's licensing guide describes, and run the\n"
		       "guest tools (sudo geforce-sriov vm guest-tools %s inserts their ISO): the guest needs their driver setting and files.\n",
		       vm->ref);
	return rc;
}

static int do_detach(struct vmctx *x, const struct gs_vm_opts *o)
{
	const struct gs_vm *vm;
	const char *bad;
	int ci = -1;

	if (refuse_unreadable(x, "detach", o->ref))
		return VM_REFUSED;
	if (!(vm = find_vm(x, o->ref))) {
		fprintf(stderr, "geforce-sriov: refused, nothing changed: no VM '%s' (`sudo geforce-sriov vm list` shows the VMs)\n", o->ref);
		return VM_REFUSED;
	}
	if ((bad = refusal_for(vm))) {
		fprintf(stderr, "geforce-sriov: refused, nothing changed: %s %s: %s\n", vm->manager, vm->ref, bad);
		return VM_REFUSED;
	}
	if (o->card && (ci = card_named(x, o->card)) < 0) {
		fprintf(stderr, "geforce-sriov: refused, nothing changed: %s is not a selected GPU with VFs\n", o->card);
		return VM_REFUSED;
	}
	/* The guest tools ISO that attach put in a CD drive goes with the last vGPU of the VM, in the same write. */
	return strcmp(vm->manager, "proxmox") ? detach_libvirt(x, vm, o, ci) : detach_proxmox(x, vm, o, ci);
}

static int do_guest_tools(struct vmctx *x, const struct gs_vm_opts *o)
{
	const struct gs_vm *vm;

	if (x->unreadable[0]) {
		fprintf(stderr, "geforce-sriov: refused, nothing changed: cannot read %s\n", x->unreadable);
		return VM_REFUSED;
	}
	if (!(vm = find_vm(x, o->ref))) {
		fprintf(stderr, "geforce-sriov: refused, nothing changed: no VM '%s' (`sudo geforce-sriov vm list` shows the VMs)\n", o->ref);
		return VM_REFUSED;
	}
	if (vm->owner[0]) {
		fprintf(stderr, "geforce-sriov: refused, nothing changed: %s %s: %s\n", vm->manager, vm->ref, refusal_for(vm));
		return VM_REFUSED;
	}
	return gs_guesttools_vm(x->h, x->cfg, vm, o->detach);
}

int gs_vm_command(const struct gs_host *h, const struct gs_config *cfg, const char *sub, const struct gs_vm_opts *o)
{
	struct vmctx x;
	int rc;

	ctx_load(&x, h, cfg);
	if (!strcmp(sub, "list"))
		rc = do_list(&x);
	else if (!strcmp(sub, "check"))
		rc = do_check(&x, o);
	else if (!strcmp(sub, "attach"))
		rc = do_attach(&x, o);
	else if (!strcmp(sub, "detach"))
		rc = do_detach(&x, o);
	else if (!strcmp(sub, "guest-tools"))
		rc = do_guest_tools(&x, o);
	else
		rc = VM_USAGE;
	ctx_free(&x);
	return rc;
}

unsigned int gs_vm_problems(const struct gs_host *h, const struct gs_config *cfg, const char *indent)
{
	struct vmctx x;
	unsigned int bad = 0;

	if (!cfg->nbdfs)
		return 0;
	ctx_load(&x, h, cfg);
	for (unsigned int i = 0; i < x.nvm && x.ncards; i++) {
		struct gs_vm_finding f[GS_VM_FINDINGS];
		unsigned int nf;

		if (!vm_has_ours(&x, &x.vms[i]))
			continue;
		nf = gs_vm_lint(h, &x.vms[i], x.vms, x.nvm, x.cards, x.ncards, x.maps, x.nmap, f, GS_VM_FINDINGS);
		for (unsigned int k = 0; k < nf; k++) {
			if (f[k].level < GS_VL_WARN)
				continue;
			if (!bad)
				printf("%sProblems with VMs:\n", indent);
			printf("%s  %s %s\n", indent, gs_vm_level_name(f[k].level), f[k].text);
			bad++;
		}
	}
	ctx_free(&x);
	return bad;
}

int gs_cmd_vm(const char *sub, const struct gs_vm_opts *o)
{
	const char *path = gs_config_path();
	struct gs_config cfg;
	char err[512];
	int guest = strcmp(sub, "guest-tools") == 0, writes = (strcmp(sub, "attach") == 0 || strcmp(sub, "detach") == 0) && !o->print, r;

	if (gs_config_load(path, &cfg, err, sizeof(err))) {
		fprintf(stderr, "geforce-sriov: config: %s: %s\n", path, err);
		return GS_EXIT_REFUSED;
	}
	if (cfg.nbdfs == 0 && !guest) {
		fprintf(stderr, "geforce-sriov: no GPU is set up for VMs yet. Run: sudo geforce-sriov setup\n");
		return GS_EXIT_REFUSED;
	}
	/* One writer at a time: two attaches must not both choose the same free VF. The lock is the one install and activate hold. */
	if (writes && (r = gs_lock()))
		return r;
	return gs_vm_command(&gs_host_live, &cfg, sub, o);
}
