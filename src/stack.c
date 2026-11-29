// SPDX-License-Identifier: MIT
/*
 * NVIDIA's kernel module type as a diagnostic, and what the livepatch is loaded with: the PFs whose hidden capability it
 * presents and the Blackwell PFs whose VF count it raises. Pure functions of the config, the cards and the build record;
 * nothing here names a device ID.
 */
#include <stdio.h>
#include <string.h>

#include "gs_lifecycle.h"
#include "gs_internal.h"
#include "gs_window.h"

const char *gs_nv_module_name(enum gs_nv_module m)
{
	return m == GS_NV_MODULE_OPEN ? "open" : m == GS_NV_MODULE_PROPRIETARY ? "proprietary" : "unknown";
}

enum gs_nv_module gs_nv_module_of_license(const char *license)
{
	char line[64];

	gs_copy(line, sizeof(line), license);
	line[strcspn(line, "\n")] = '\0';
	if (!line[0])
		return GS_NV_MODULE_NONE;
	return strcmp(line, "Dual MIT/GPL") == 0 ? GS_NV_MODULE_OPEN : GS_NV_MODULE_PROPRIETARY;
}

enum gs_nv_module gs_nv_module_installed(const char *release, int (*capture)(const char *const argv[], char *out, size_t len))
{
	const char *const license[] = { "modinfo", "-k", release, "-F", "license", "nvidia", NULL };
	char out[512];

	if (!capture || capture(license, out, sizeof(out)) != 0)
		return GS_NV_MODULE_NONE;
	return gs_nv_module_of_license(out);
}

enum gs_nv_module gs_nv_module_loaded(int (*capture)(const char *const argv[], char *out, size_t len))
{
	const char *const version[] = { "cat", "/proc/driver/nvidia/version", NULL };
	char out[512];

	if (!capture || capture(version, out, sizeof(out)) != 0 || !strstr(out, "NVRM"))
		return GS_NV_MODULE_NONE;
	return strstr(out, "Open Kernel Module") ? GS_NV_MODULE_OPEN : GS_NV_MODULE_PROPRIETARY;
}

int gs_open_module_gate(enum gs_nv_module loaded, int display, const char *dm_unit, char *buf, size_t len)
{
	size_t off;

	if (loaded != GS_NV_MODULE_OPEN)
		return 0;
	off = (size_t)snprintf(buf, len,
			       "geforce-sriov: refused, nothing changed: NVIDIA's open kernel modules are loaded on this host, and this package uses\n"
			       "NVIDIA's proprietary module. NVIDIA's installer cannot replace loaded modules (it stops with \"Pre-unload hook script\n"
			       "failed\"). Stop what uses them, or remove NVIDIA's open driver and reboot, then run install again.\n");
	if (display && off < len)
		off += (size_t)snprintf(buf + off, len - off,
					"The display modules are built from NVIDIA's public kernel module source: give --nvkms-source PATH.\n");
	if (dm_unit && dm_unit[0] && off < len)
		snprintf(buf + off, len - off,
			 "%s is running, and NVIDIA's installer does not run beside a graphical session on an NVIDIA GPU: give --stop-display-manager.\n", dm_unit);
	return 1;
}

void gs_generation_list(unsigned int mask, char *buf, size_t len)
{
	unsigned int count = 0, seen = 0;
	size_t off = 0;

	for (unsigned int g = 0; g < GS_GENERATION_COUNT; g++)
		count += (mask >> g) & 1u;
	buf[0] = '\0';
	for (unsigned int g = 0; g < GS_GENERATION_COUNT && off < len; g++) {
		if (!((mask >> g) & 1u))
			continue;
		off += (size_t)snprintf(buf + off, len - off, "%s%s", seen == 0 ? "" : seen + 1 == count ? " and " : ", ",
					gs_generation_name(g));
		seen++;
	}
}

int gs_host_has_blackwell(const char *sysroot)
{
	struct gs_unselected u[GS_UNSELECTED_MAX];
	unsigned int n = gs_unselected_scan(sysroot, NULL, 0, u, GS_UNSELECTED_MAX);

	for (unsigned int i = 0; i < n; i++)
		if (u[i].entry && u[i].entry->generation == GS_BLACKWELL)
			return 1;
	return 0;
}

unsigned int gs_livepatch_pfs(const char *sys, const struct gs_config *cfg, const struct gs_build *b, struct gs_addr *pfs,
			      unsigned int *counts)
{
	unsigned int n = 0;

	for (unsigned int i = 0; i < cfg->nbdfs; i++) {
		struct gs_card c;

		gs_card_inspect(sys, &cfg->bdfs[i], &c);
		if (!c.entry || !gs_generation_hidden_caps(c.entry->generation))
			continue;
		gs_card_types_kept(b, &c);
		counts[n] = gs_card_wanted_vfs(cfg, &c);
		/* Never a count the bridge window above the card cannot hold (include/gs_window.h): the module is loaded with the largest that fits. */
		counts[n] = gs_win_limit_count(sys, &cfg->bdfs[i], counts[n]);
		pfs[n++] = cfg->bdfs[i];
	}
	return n;
}

/* The one count of a list when every PF has it, else the largest; none for an empty list. */
static unsigned int list_vfs(const unsigned int *counts, unsigned int n, unsigned int none)
{
	unsigned int most = n ? counts[0] : none;

	for (unsigned int i = 1; i < n; i++)
		most = counts[i] > most ? counts[i] : most;
	return most;
}

static int list_uniform(const unsigned int *counts, unsigned int n)
{
	for (unsigned int i = 1; i < n; i++)
		if (counts[i] != counts[0])
			return 0;
	return 1;
}

/* Bytes as whole MiB, rounded up. */
static unsigned long long mib(unsigned long long bytes)
{
	return (bytes + (1ull << 20) - 1) >> 20;
}

/* The VFs the loaded livepatch module raises pf to (its pf_vfs entry, else blackwell_vfs) when pf is in its blackwell_bdfs; 0 otherwise or when it is not loaded. */
static unsigned int loaded_bw_count(const char *sys, const char *pf)
{
	struct gs_module_state m;
	unsigned int v, k;
	size_t pl = strlen(pf);
	const char *s;

	gs_read_module_state(sys, &m);
	if (!m.loaded || !strstr(m.bw_bdfs, pf))
		return 0;
	for (s = m.pf_vfs; *s; s++) {
		if ((s == m.pf_vfs || s[-1] == ',') && strncmp(s, pf, pl) == 0 && s[pl] == '=') {
			char num[16];

			for (k = 0; s[pl + 1 + k] && s[pl + 1 + k] != ',' && k + 1 < sizeof(num); k++)
				num[k] = s[pl + 1 + k];
			num[k] = '\0';
			return gs_parse_vfs(num, &v) ? 0 : v;
		}
	}
	return gs_module_bw_vfs(&m);
}

/*
 * The count of a Blackwell card: the configured vfs, else the count the module presents this boot (a loaded module keeps its count
 * for the rest of the boot), else the default count the card's type fits (gs_card_wanted_vfs(), as on every generation). The one place
 * that derives it: gs_blackwell_raise() (activate, check, status detail) and gs_card_planned_vfs() (status table, setup page).
 */
unsigned int gs_bw_default_vfs(const struct gs_host *h, const struct gs_config *cfg, const struct gs_card *c)
{
	unsigned int loaded;

	if (gs_config_vfs_is_set(cfg, c->pf.str) || !h || !h->sys || !(loaded = loaded_bw_count(h->sys, c->pf.str)))
		return gs_card_wanted_vfs(cfg, c);
	return loaded;
}

/* What the settings make the card present: gs_card_vfs(), with a Blackwell card's unset count taken from gs_bw_default_vfs() as activation sees it. */
unsigned int gs_card_planned_vfs(const struct gs_host *h, const struct gs_config *cfg, const struct gs_card *c, char *why, size_t len)
{
	struct gs_config probe;

	if (c->present && c->entry && gs_generation_host_totalvfs_patch(c->entry->generation) && !gs_config_vfs_is_set(cfg, c->pf.str)) {
		gs_config_with_card_vfs(cfg, c->pf.str, gs_bw_default_vfs(h, cfg, c), &probe);
		cfg = &probe;
	}
	return gs_card_vfs(cfg, c, why, len);
}

void gs_blackwell_raise(const struct gs_host *h, const struct gs_config *cfg, const struct gs_build *b, const struct gs_card *c,
			struct gs_bw_raise *r)
{
	unsigned int occupied, top, n;
	struct gs_resource_fit fit;
	enum gs_vf_geometry g;

	memset(r, 0, sizeof(*r));
	r->state = GS_BW_NONE;
	r->driver_vfs = b ? b->bw_vfcount : -1;
	if (!c->present || !c->entry || !gs_generation_host_totalvfs_patch(c->entry->generation))
		return;
	r->hw = c->hw_totalvfs;
	/* The count asked for: vfs, else what a loaded module presents for the rest of this boot, else the default the card's type fits
	 * (its table as read this boot, else as the last boot kept it for b). */
	if (c->ntypes) {
		r->want = gs_bw_default_vfs(h, cfg, c);
	} else {
		struct gs_card k = *c;

		gs_card_types_kept(b, &k);
		r->want = gs_bw_default_vfs(h, cfg, &k);
	}
	r->set = gs_config_vfs_is_set(cfg, c->pf.str);
	r->state = GS_BW_UNKNOWN;
	if (!r->hw) {
		snprintf(r->why, sizeof(r->why), "the card's own TotalVFs could not be read (it needs a read of the card's config space as root)");
		return;
	}
	if (r->want <= r->hw) {
		r->state = GS_BW_OFF_CONFIG;
		return;
	}
	if (!c->sriov_offset) {
		snprintf(r->why, sizeof(r->why), "the kernel shows no VF offset for the card, so where its VFs would land is not known");
		return;
	}
	if (!c->pf_res_ok) {
		snprintf(r->why, sizeof(r->why), "the card's own BARs could not be read, so the address space for its VFs cannot be judged");
		return;
	}
	occupied = gs_card_geom_mask(c);
	/* The cap: the largest count up to the generation's ceiling that lands on free functions of the slot and fits the address space
	 * (or the window the rescan step of activation will grow), whatever count is asked for. */
	r->cap = r->hw;
	for (n = gs_generation_vf_ceiling(c->entry->generation); n > r->hw; n--) {
		if (gs_card_vf_geometry(c, n) != GS_GEOM_OK)
			continue;
		if (gs_resource_fit_assess(h, c, n, &fit) == 0 && (fit.state == GS_RESOURCE_FIT_OK || gs_window_rescan_grows(c, &fit))) {
			r->cap = n;
			break;
		}
	}
	r->cap = gs_card_window_cap(c, r->cap, NULL, 0);
	if (r->cap < r->hw)
		r->cap = r->hw;
	top = r->want < gs_generation_vf_ceiling(c->entry->generation) ? r->want : gs_generation_vf_ceiling(c->entry->generation);
	if (top <= r->hw) {
		r->state = GS_BW_OFF_CONFIG;
		return;
	}
	/* From the asked count down: the first count whose VFs land on free functions of the slot and fit the address space. */
	for (n = top; n > r->hw; n--) {
		g = gs_card_vf_geometry(c, n);
		if (g != GS_GEOM_OK) {
			r->state = GS_BW_NO_ROOM;
			snprintf(r->why, sizeof(r->why), "%u VFs would not fit the card's slot (VF offset %u, stride %u, functions in use %#04x): %s",
				 n, c->sriov_offset, c->sriov_stride, occupied, gs_vf_geometry_text(g));
			continue;
		}
		if (gs_resource_fit_assess(h, c, n, &fit)) {
			r->state = GS_BW_UNKNOWN;
			snprintf(r->why, sizeof(r->why), "the address space for %u VFs could not be assessed", n);
			continue;
		}
		/* Where the room above a root port cannot be read the rescan of the window step decides, and is judged after it (activation refuses before enabling a VF). */
		if (fit.state == GS_RESOURCE_FIT_OK || gs_window_rescan_grows(c, &fit)) {
			char wwhy[160];
			unsigned int m = gs_card_window_cap(c, n, wwhy, sizeof(wwhy));

			/* A count an earlier rescan measured as the most the window holds (include/gs_window.h) is a bound on the raise: the counts below it fit too. */
			if (m <= r->hw) {
				r->state = GS_BW_NO_ROOM;
				snprintf(r->why, sizeof(r->why), "%s", wwhy);
				return;
			}
			if (m < n)
				snprintf(r->why, sizeof(r->why), "%s", wwhy);
			n = m;
			r->count = n;
			r->state = GS_BW_RAISE;
			if (n == top)
				r->why[0] = '\0';
			return;
		}
		r->state = fit.state == GS_RESOURCE_FIT_UNKNOWN ? GS_BW_UNKNOWN : GS_BW_NO_ROOM;
		snprintf(r->why, sizeof(r->why), "%u VFs need %llu MiB of prefetchable address space (the card's own BARs take %llu MiB) and the bridge window above the card holds %llu MiB: %s",
			 n, mib(fit.prefetch_need), mib(fit.prefetch_own), mib(fit.prefetch_window), fit.source ? fit.source : "unknown");
	}
	/* Nothing above the card's own count fits: the reason of the smallest raise stands, as set in the loop. */
}

/* "vfs=4" for a count the config sets, "the default VF count of 4" for one it does not. */
static void want_text(const struct gs_bw_raise *r, char *buf, size_t len)
{
	if (r->set)
		snprintf(buf, len, "vfs=%u", r->want);
	else
		snprintf(buf, len, "the default VF count of %u", r->want);
}

/* 1 when the count is raised and the installed build's driver accepts fewer VFs per Blackwell card: the VFs past it get no type, and only a new driver build (install) changes that. */
int gs_bw_driver_short(const struct gs_bw_raise *r)
{
	return r->state == GS_BW_RAISE && r->driver_vfs >= 0 && (unsigned int)r->driver_vfs < r->count;
}

int gs_bw_raise_line(const struct gs_bw_raise *r, char *buf, size_t len)
{
	char w[64];

	buf[0] = '\0';
	want_text(r, w, sizeof(w));
	switch (r->state) {
	case GS_BW_NONE:
	case GS_BW_OFF_CONFIG:
		return 0;
	case GS_BW_UNKNOWN:
		/* Without root the register cannot be read: a default count then says nothing rather than a warning on every host. */
		if (!r->set && !r->hw)
			return 0;
		snprintf(buf, len, "%s asks for more VFs than the card's own TotalVFs, and a raise cannot be judged: %s; geforce-sriov presents the card's own count",
			 w, r->why);
		return 1;
	case GS_BW_NO_ROOM:
		snprintf(buf, len, "%s is above the card's own TotalVFs of %u, and the card has no room for more: %s; geforce-sriov presents %u",
			 w, r->hw, r->why, r->hw);
		return 1;
	case GS_BW_RAISE:
		if (gs_bw_driver_short(r)) {
			/* The livepatch only changes the kernel's view: the driver keeps the count its build was patched for (the card's own without the sites). */
			char built[96];

			if (r->driver_vfs)
				snprintf(built, sizeof(built), "this driver build accepts %d VFs per Blackwell card", r->driver_vfs);
			else
				snprintf(built, sizeof(built), "this driver build lacks the Blackwell VF-count patch and keeps the card's own TotalVFs of %u", r->hw);
			snprintf(buf, len, "geforce-sriov presents %u VFs to the kernel (%s), but %s, so the VFs past it get no vGPU type. Run `sudo geforce-sriov rebuild` to build the driver for %u%s%s",
				 r->count, w, built, r->count, r->why[0] ? "; " : "", r->why);
		} else if (r->why[0]) {
			snprintf(buf, len, "geforce-sriov raises the card's own TotalVFs of %u to %u through the livepatch; %s asks for more, and %s",
				 r->hw, r->count, w, r->why);
		} else {
			snprintf(buf, len, "geforce-sriov raises the card's own TotalVFs of %u to %u through the livepatch (%s)", r->hw, r->count, w);
		}
		return 1;
	}
	return 0;
}

const struct gs_build *gs_build_judged(const struct gs_build_src *src, int live, struct gs_build *store)
{
	return gs_build_identity(src, live, store) ? store : NULL;
}

int gs_livepatch_needed_src(const char *sys, const struct gs_config *cfg, const struct gs_build_src *src, int live)
{
	struct gs_build b;

	return gs_livepatch_needed(sys, cfg, gs_build_judged(src, live, &b));
}

unsigned int gs_livepatch_blackwell(const char *sys, const struct gs_config *cfg, const struct gs_build *b, struct gs_addr *pfs,
				    unsigned int *counts)
{
	struct gs_host h = { .sys = sys };
	unsigned int n = 0;

	for (unsigned int i = 0; i < cfg->nbdfs; i++) {
		struct gs_bw_raise r;
		struct gs_card c;

		gs_card_inspect(sys, &cfg->bdfs[i], &c);
		gs_blackwell_raise(&h, cfg, b, &c, &r);
		if (r.state != GS_BW_RAISE)
			continue;
		/* The count the bridge window holds, where an earlier rescan measured it or the sizes can be read (include/gs_window.h): never a raise above it. */
		counts[n] = gs_win_limit_count(sys, &cfg->bdfs[i], r.count);
		if (counts[n] <= r.hw)
			continue;
		pfs[n++] = cfg->bdfs[i];
	}
	return n;
}

/* The module's pf_vfs= text for the PFs of a list whose counts differ: "address=N" entries after the ones already in map. */
static void plan_map_list(char *map, size_t len, const struct gs_addr *pfs, const unsigned int *counts, unsigned int n)
{
	size_t off = strlen(map);

	if (list_uniform(counts, n))
		return;
	for (unsigned int i = 0; i < n && off < len; i++) {
		int k = snprintf(map + off, len - off, "%s%s=%u", off ? "," : "", pfs[i].str, counts[i]);

		if (k < 0 || (size_t)k >= len - off)
			break;
		off += (size_t)k;
	}
}

void gs_livepatch_plan(const char *sys, const struct gs_config *cfg, const struct gs_build *b, struct gs_livepatch_plan *p)
{
	p->npfs = gs_livepatch_pfs(sys, cfg, b, p->pfs, p->pf_vfs);
	p->nbw = gs_livepatch_blackwell(sys, cfg, b, p->bw_pfs, p->bw_pf_vfs);
	/* The module's own count for a list: the one every PF has, else the largest (the map names each PF's own). With no PF of the first list it is the config's own as it always was, when that list could take it (a Blackwell count above 4 cannot). */
	p->vfs = p->npfs ? list_vfs(p->pf_vfs, p->npfs, GS_DEFAULT_VFS) : cfg->vfs && cfg->vfs <= GS_VFS_CEILING_HIDDEN ? cfg->vfs : GS_DEFAULT_VFS;
	p->bw_vfs = list_vfs(p->bw_pf_vfs, p->nbw, 0);
	/* The module is named a count when the config sets one or the default (4) is lowered to what the type fits. */
	p->vfs_set = p->vfs != GS_DEFAULT_VFS;
	for (unsigned int i = 0; i < p->npfs; i++)
		p->vfs_set |= gs_config_vfs_is_set(cfg, p->pfs[i].str);
	p->pf_map[0] = '\0';
	plan_map_list(p->pf_map, sizeof(p->pf_map), p->pfs, p->pf_vfs, p->npfs);
	plan_map_list(p->pf_map, sizeof(p->pf_map), p->bw_pfs, p->bw_pf_vfs, p->nbw);
	gs_addr_list_str(p->pfs, p->npfs, p->bdfs, sizeof(p->bdfs));
	gs_addr_list_str(p->bw_pfs, p->nbw, p->bw_bdfs, sizeof(p->bw_bdfs));
	p->needed = p->npfs > 0 || p->nbw > 0;
}

int gs_livepatch_needed(const char *sys, const struct gs_config *cfg, const struct gs_build *b)
{
	struct gs_livepatch_plan p;

	gs_livepatch_plan(sys, cfg, b, &p);
	return p.needed;
}

void gs_diag_selection(const struct gs_diag_opts *o, const struct gs_config *cfg, struct gs_config *sel)
{
	*sel = *cfg;
	if (o->ndevices)
		gs_config_select(sel, o->devices, o->ndevices);
}

void gs_card_vfs_describe(const struct gs_card *c, const struct gs_config *cfg, char *buf, size_t len)
{
	if (!c->entry->totalvfs && c->has_sriov && c->totalvfs) {
		unsigned int eff = gs_effective_vfs(c->entry, cfg, c->pf.str, c->totalvfs);
		const char *how = gs_config_vfs_is_set(cfg, c->pf.str) ? "vfs set in the config" : "default";

		snprintf(buf, len, "hardware default %u, geforce-sriov presents %u (%s)", c->hw_totalvfs ? c->hw_totalvfs : c->totalvfs, eff, how);
	} else {
		gs_vfs_describe(c->entry, cfg, c->pf.str, buf, len);
	}
}
