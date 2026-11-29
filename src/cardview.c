// SPDX-License-Identifier: MIT
/*
 * The per-card management view: what `status` prints as its table and what setup's card page opens with.
 * Read-only. The facts come from the resolvers status and the plan already use (gs_card_vfs, gs_plan_card_vfs_max,
 * gs_vgpu_card_types, gs_card_mixed, gs_card_fit_line, gs_vf_driver_fix); the VMs come from gs_vf_users() (src/vm.c).
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gs_cardview.h"
#include "gs_internal.h"
#include "gs_plan.h"

void gs_vm_users_read(const char *root, struct gs_vm_users *v)
{
	memset(v, 0, sizeof(*v));
	if (!root)
		return;
	v->read = 1;
	gs_copy(v->root, sizeof(v->root), root);
	v->n = (unsigned)gs_vf_users(root, v->u, GS_VM_USERS_MAX, v->unreadable, sizeof(v->unreadable));
}

static void problem(struct gs_card_view *v, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

static void problem(struct gs_card_view *v, const char *fmt, ...)
{
	va_list ap;

	if (v->nproblem >= GS_VIEW_PROBLEMS)
		return;
	va_start(ap, fmt);
	vsnprintf(v->problem[v->nproblem], GS_VIEW_PROBLEM_LEN, fmt, ap);
	va_end(ap);
	v->nproblem++;
}

void gs_card_view_read(const struct gs_host *h, const struct gs_config *cfg, const struct gs_card *c,
		       const struct gs_vm_users *vm, struct gs_card_view *v)
{
	struct gs_addr vfs[GS_VFS_MAX];
	struct gs_vgpu_card kc;
	char why[512], mixwhy[768];
	unsigned nvf = 0, want, capped;
	int mixed;

	memset(v, 0, sizeof(*v));
	v->pf = c->pf;
	v->entry = c->entry;
	v->made = c->numvfs;
	if (!c->present || !c->entry)
		return;
	/* The count activation plans: the same function, so a Blackwell card's default is the count the module presents this boot. */
	v->set = gs_card_planned_vfs(h, cfg, c, why, sizeof(why));
	v->max = gs_plan_card_vfs_max(cfg, c, v->limit, sizeof(v->limit));
	memset(&kc, 0, sizeof(kc));
	kc.cap = GS_VFS_MAX;
	gs_vgpu_card_types(cfg, c, &kc);
	v->type = kc.type;
	if ((mixed = gs_card_mixed(cfg, c, mixwhy, sizeof(mixwhy))) < 0) {
		problem(v, "per-VF vGPU types: %s", mixwhy);
	} else if (mixed > 0 && kc.mixed) {
		v->mixed = 1;
		gs_card_sizes_text(cfg, c, c->numvfs ? c->numvfs : v->set, v->sizes, sizeof(v->sizes));
	}

	/* A count the user set that the type cannot fill (the default count, 4, is lowered to the VFs that get the type). */
	want = gs_config_vfs_for(cfg, c->pf.str);
	if (want > gs_generation_vf_ceiling(c->entry->generation))
		want = gs_generation_vf_ceiling(c->entry->generation);
	capped = gs_card_vfs_cap(cfg, c, want, why, sizeof(why));
	if (capped < want && gs_config_vfs_is_set(cfg, c->pf.str)) {
		char fit[512];

		problem(v, "only %u of the %u VFs you set get a vGPU type: %s", capped, want, why);
		if (gs_card_fit_line(cfg, c, fit, sizeof(fit)))
			problem(v, "%s", fit);
	}
	if (!c->has_sriov)
		problem(v, "SR-IOV is not on for this GPU");
	else if (c->numvfs == 0)
		problem(v, "it has no VFs yet");
	else if (v->set && c->numvfs != v->set)
		problem(v, "%u VFs are on, the settings ask for %u. Reboot to apply.", c->numvfs, v->set);
	/* The same words as the card block: no address space to enable VFs with. */
	if (c->has_sriov && (c->vf_bars_assigned == 0 || c->bar0_assigned == 0))
		problem(v, "%s See " GS_DOCS_URL "recovery.md#activation-cards-and-boot",
			c->bar0_assigned == 0 ? "the system did not reserve the GPU's address space (BAR0), so the GPU cannot be used this boot." :
			"the system did not reserve address space for the VFs, so they cannot be created.");

	/* The VFs: foreign drivers, readiness by check's rule (gs_vf_ready), and the VMs that hold them. */
	if (c->numvfs && gs_vf_list(h->sys, &c->pf, c->numvfs, vfs, why, sizeof(why)) == 0)
		nvf = c->numvfs < GS_VFS_MAX ? c->numvfs : GS_VFS_MAX;
	for (unsigned i = 0; i < nvf; i++) {
		char drv[64], fix[1024], got[32], text[512];
		const struct gs_vf_user *holder = NULL;

		gs_dev_driver(h->sys, vfs[i].str, drv, sizeof(drv));
		gs_read_dev_attr(h->sys, vfs[i].str, "nvidia/current_vgpu_type", got, sizeof(got));
		if (vm)
			for (unsigned k = 0; k < vm->n; k++)
				if (strcmp(vm->u[k].vf, vfs[i].str) == 0 && vm->u[k].running && vm->u[k].holds)
					holder = &vm->u[k];
		if (gs_vf_driver_fix(vfs[i].str, drv, fix, sizeof(fix)))
			problem(v, "%s", fix);
		else if (i >= gs_vgpu_card_usable(&kc, nvf))
			continue;
		else if (holder && strtoul(got, NULL, 10) == 0)
			problem(v, "VF %s has no vGPU type while VM %s runs on it (it should have %u)", vfs[i].str, holder->vmid,
				kc.vf_type[i]);
		else if (!gs_vf_ready(h->sys, vm ? vm->root : NULL, &vfs[i], kc.vf_type[i], c->entry->laptop, text, sizeof(text)))
			problem(v, "VF %s is not ready: %s", vfs[i].str, text);
	}
	/*
	 * The VMs of the card: a VM names a VF the card may not have enabled yet (before activation, or with fewer VFs now), so a row
	 * belongs to the card when its address is one of the enumerated VFs or one of the card's VF routing IDs (PF + offset + n x stride).
	 */
	for (unsigned k = 0; vm && k < vm->n && v->nuser < GS_VM_USERS_MAX; k++) {
		struct gs_addr a;
		int mine = 0;

		for (unsigned i = 0; i < nvf && !mine; i++)
			mine = strcmp(vm->u[k].vf, vfs[i].str) == 0;
		if (!mine && c->sriov_stride && gs_addr_parse(vm->u[k].vf, &a) == 0 && a.domain == c->pf.domain) {
			unsigned long pf_rid = ((unsigned long)c->pf.bus << 8) | ((unsigned long)c->pf.slot << 3) | c->pf.func;
			unsigned long rid = ((unsigned long)a.bus << 8) | ((unsigned long)a.slot << 3) | a.func;
			unsigned long first = pf_rid + c->sriov_offset, vfs_possible = c->totalvfs > GS_VFS_MAX ? c->totalvfs : GS_VFS_MAX;

			mine = rid >= first && (rid - first) % c->sriov_stride == 0 && (rid - first) / c->sriov_stride < vfs_possible;
		}
		if (mine) {
			v->user[v->nuser++] = vm->u[k];
			v->running += vm->u[k].running != 0;
		}
	}
	if (vm && vm->unreadable[0]) {
		v->users_unknown = 1;
		gs_copy(v->unreadable, sizeof(v->unreadable), vm->unreadable);
	}
}

int gs_card_view_running(const struct gs_card_view *v, char *who, size_t len)
{
	unsigned vms = 0;
	size_t at = 0;

	if (who && len)
		who[0] = '\0';
	if (v->users_unknown)
		return -1;
	for (unsigned i = 0; i < v->nuser; i++) {
		int seen = 0;

		if (!v->user[i].running)
			continue;
		for (unsigned k = 0; k < i; k++)
			seen |= v->user[k].running && strcmp(v->user[k].vmid, v->user[i].vmid) == 0;
		if (seen)
			continue;
		vms++;
		if (who && at + 1 < len) {
			if (v->user[i].mapping[0] && !v->user[i].holds)
				at += (size_t)snprintf(who + at, len - at, "%s%s (mapping %s)", at ? ", " : "", v->user[i].vmid, v->user[i].mapping);
			else
				at += (size_t)snprintf(who + at, len - at, "%s%s (VF %s)", at ? ", " : "", v->user[i].vmid, v->user[i].vf);
		}
	}
	return (int)vms;
}

/* A mapping lists every VF it holds: one row of it per VM and mapping is shown. */
static int mapping_dup(const struct gs_card_view *v, unsigned k)
{
	if (!v->user[k].mapping[0] || v->user[k].holds)
		return 0;
	for (unsigned j = 0; j < k; j++)
		if (strcmp(v->user[j].vmid, v->user[k].vmid) == 0 && strcmp(v->user[j].mapping, v->user[k].mapping) == 0)
			return 1;
	return 0;
}

static void user_text(const struct gs_vf_user *u, char *buf, size_t len)
{
	/* A long mapping name is cut at the end of the line; the table never needs more. */
	if (snprintf(buf, len, "VM %s (%s%s%s)", u->vmid, u->running ? "running" : "stopped", u->mapping[0] ? ", via mapping " : "",
		     u->mapping) >= (int)len && len > 4)
		memcpy(buf + len - 4, "..)", 4);
}

static void type_text(const struct gs_card_view *v, char *buf, size_t len)
{
	if (v->mixed)
		snprintf(buf, len, "mixed: %s", v->sizes);
	else if (v->type)
		snprintf(buf, len, "%u on every VF", v->type);
	else
		snprintf(buf, len, "-");
}

void gs_card_view_table(const struct gs_card_view *v, unsigned n, int vm_read)
{
	if (!n)
		return;
	printf("Your GPUs\n");
	printf("  %-12s  %-34s  %-21s  %s\n", "GPU", "model", "VFs (set / now / max)", "vGPU type");
	for (unsigned i = 0; i < n; i++) {
		const struct gs_card_view *c = &v[i];
		char model[64], counts[40], type[320];

		snprintf(model, sizeof(model), "%s%s%s%s", c->entry ? c->entry->name : "(not supported)", c->entry ? " (" : "",
			 c->entry ? gs_generation_name(c->entry->generation) : "", c->entry ? ")" : "");
		snprintf(counts, sizeof(counts), "%u / %u / %u", c->set, c->made, c->max);
		type_text(c, type, sizeof(type));
		printf("  %-12s  %-34.34s  %-21s  %s\n", c->pf.str, model, c->entry ? counts : "-", c->entry ? type : "-");
		if (vm_read && c->users_unknown)
			printf("      used by: unknown (cannot read %s)\n", c->unreadable);
		else if (vm_read && !c->nuser && c->made)
			printf("      used by: no VM\n");
		for (unsigned k = 0; k < c->nuser; k++) {
			char who[128];

			if (mapping_dup(c, k))
				continue;
			user_text(&c->user[k], who, sizeof(who));
			if (c->user[k].mapping[0] && !c->user[k].holds)
				printf("      %s\n", who);
			else
				printf("      VF %s  %s\n", c->user[k].vf, who);
		}
		for (unsigned k = 0; k < c->nproblem; k++)
			printf("      problem: %s\n", c->problem[k]);
	}
}

void gs_card_view_page(const struct gs_card_view *v)
{
	char type[320];

	printf("\nGPU %s  %s (%s)\n", v->pf.str, v->entry ? v->entry->name : "unknown",
	       v->entry ? gs_generation_name(v->entry->generation) : "?");
	printf("  VFs: %u set, %u now, at most %u%s%s%s\n", v->set, v->made, v->max, v->limit[0] ? " (" : "", v->limit,
	       v->limit[0] ? ")" : "");
	type_text(v, type, sizeof(type));
	printf("  Type: %s\n", type);
	if (v->users_unknown)
		printf("  Used by: unknown (cannot read %s)\n", v->unreadable);
	for (unsigned k = 0; k < v->nuser; k++) {
		char who[128];

		if (mapping_dup(v, k))
			continue;
		user_text(&v->user[k], who, sizeof(who));
		if (v->user[k].mapping[0] && !v->user[k].holds)
			printf("  Used by: %s\n", who);
		else
			printf("  Used by: %s on VF %s\n", who, v->user[k].vf);
	}
	for (unsigned k = 0; k < v->nproblem; k++)
		printf("  Problem: %s\n", v->problem[k]);
}

void gs_status_card_table(const struct gs_diag_opts *o, const struct gs_config *cfg, const char *sysroot, int live,
			  const struct gs_addr *devs, unsigned n)
{
	struct gs_host h = { .sys = sysroot, .build = o->build, .run_dir = o->run_dir ? o->run_dir : live ? GS_RUN_DIR : NULL };
	struct gs_vm_users *vm = calloc(1, sizeof(*vm));
	struct gs_card_view *views = calloc(n ? n : 1, sizeof(*views));
	unsigned shown = 0;

	if (!vm || !views)
		goto out;
	gs_vm_users_read(o->vm_root ? o->vm_root : live ? "" : NULL, vm);
	for (unsigned i = 0; i < n; i++) {
		struct gs_card c;

		gs_card_inspect(sysroot, &devs[i], &c);
		if (!c.present)
			continue;
		if (c.entry)
			gs_card_types_load(&h, &c);
		gs_card_view_read(&h, cfg, &c, vm->read ? vm : NULL, &views[shown++]);
	}
	gs_card_view_table(views, shown, vm->read);
out:
	free(views);
	free(vm);
}
