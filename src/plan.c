// SPDX-License-Identifier: MIT
/*
 * The setup plan (include/gs_plan.h): the facts of a host and the user's flags in, one plan out, as pure functions.
 *
 * The rules that belong to other parts are called, never copied: the VF count and the vGPU type of a card (gs_card_vfs(),
 * gs_card_type()), the host console (gs_display_console()).
 * The plan adds the choices around them.
 */
#include <stdarg.h>
#include <dirent.h>
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "gs_bundle.h"
#include "gs_inputs.h"
#include "gs_plan.h"
#include "gs_typetable.h"

/* ---- reading the host --------------------------------------------------------------------------------------------- */

static int pick_cmp(const void *x, const void *y)
{
	return strcmp(((const struct gs_plan_card_fact *)x)->card.pf.str, ((const struct gs_plan_card_fact *)y)->card.pf.str);
}

/*
 * The NVIDIA physical functions below sys that install accepts, by address, the first GS_CFG_MAX_BDFS; *more counts the
 * eligible ones left out. A boot display card is selectable: activation handles its console in its own transaction.
 */
static unsigned eligible_cards(const char *sys, struct gs_plan_card_fact *list, unsigned *more)
{
	char p[GS_PATH_MAX], why[256];
	unsigned n = 0, cap = 0, vendor;
	struct gs_plan_card_fact *all = NULL;
	struct dirent *de;
	DIR *d;

	*more = 0;
	if (gs_pathf(p, sizeof(p), "%s/bus/pci/devices", sys) || !(d = opendir(p)))
		return 0;
	while ((de = readdir(d))) {
		struct gs_addr a;
		struct gs_card c;

		if (gs_addr_parse(de->d_name, &a) || a.func != 0 ||
		    gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/vendor", sys, a.str) || gs_read_hex(p, &vendor) ||
		    vendor != GS_VENDOR_NVIDIA)
			continue;
		gs_card_inspect(sys, &a, &c);
		if (gs_check_selectable(&c, why, sizeof(why)))
			continue;
		if (n == cap) {
			struct gs_plan_card_fact *grown = realloc(all, (cap ? 2 * cap : 16) * sizeof(*all));

			if (!grown)
				break;
			all = grown;
			cap = cap ? 2 * cap : 16;
		}
		all[n].card = c;
		all[n].boot = c.boot_vga == 1;
		all[n].laptop = c.entry && c.entry->laptop;
		n++;
	}
	closedir(d);
	if (n)
		qsort(all, n, sizeof(all[0]), pick_cmp);
	if (n > GS_CFG_MAX_BDFS) {
		*more = n - GS_CFG_MAX_BDFS;
		n = GS_CFG_MAX_BDFS;
	}
	if (n)
		memcpy(list, all, n * sizeof(list[0]));
	free(all);
	return n;
}

static int live_host(const struct gs_setup_host *s)
{
	return strcmp(s->h->sys, GS_LIVE_SYSFS) == 0;
}

/* 1 when the install stamp of the host names this version: a config file alone (one a removed version left) is not an install. */
static int this_version_installed(const struct gs_host *h)
{
	char p[GS_PATH_MAX], *data;
	size_t len;
	int same;

	if (gs_pathf(p, sizeof(p), "%s%s", h->root ? h->root : "", GS_FORMAT_PATH) || gs_read_whole(p, &data, &len, 63))
		return 0;
	data[strcspn(data, "\n")] = '\0';
	same = strcmp(data, GS_VERSION) == 0;
	free(data);
	return same;
}

/* Adds the row of type to c from vgpuConfig.xml text: its size, and the instances mem MiB holds of it (gs_type_table_fit_count()). */
static void fit_row(struct gs_card *c, const char *xml, unsigned type, unsigned mem)
{
	unsigned long long mib;
	char name[96];

	for (unsigned i = 0; i < c->ntypes; i++)
		if (c->types[i].id == type)
			return;
	if (!type || c->ntypes == GS_VTYPES_MAX || !(mib = gs_vgpu_profile_mib(xml, type)))
		return;
	c->types[c->ntypes++] = (struct gs_vtype){ type, (unsigned)mib, gs_type_table_fit_count(xml, type, mem),
						   !gs_vgpu_type_name(xml, type, name, sizeof(name)) && gs_vgpu_name_q(name), 0 };
}

/*
 * memory.total of c in MiB: the one its table recorded, else nvidia-smi's while NVIDIA's driver is bound to it; 0 when not known, with
 * c->mem_unread saying why when nvidia-smi failed (setup says it once: no type size is checked then).
 */
static unsigned fit_memory(const struct gs_setup_host *s, struct gs_card *c)
{
	char id[32], text[256];
	const char *smi[] = { "nvidia-smi", "-i", id, "--query-gpu=memory.total", "--format=csv,noheader,nounits", NULL };
	int rc;

	if (c->fb_total_mib)
		return c->fb_total_mib;
	if (!c->entry || strcmp(c->driver, "nvidia") != 0 || !s->h->capture)
		return 0;
	snprintf(id, sizeof(id), "%08x:%02x:%02x.%x", c->pf.domain, c->pf.bus, c->pf.slot, c->pf.func);
	if ((rc = s->h->capture(smi, text, sizeof(text))) == 0)
		return (unsigned)strtoul(text, NULL, 10);
	text[strcspn(text, "\n")] = '\0';
	snprintf(c->mem_unread, sizeof(c->mem_unread), "%.150s", text[0] ? text : rc < 0 ? "it did not run" : "it exited with an error and printed nothing");
	return 0;
}

/* The host driver's vgpuConfig.xml text, as installed. NULL when it cannot be read. */
static char *fit_xml(const struct gs_setup_host *s)
{
	char p[GS_PATH_MAX], *xml = NULL;
	size_t len;

	if (!gs_pathf(p, sizeof(p), "%s%s", s->h->root ? s->h->root : "", GS_VGPU_CONFIG) && !gs_read_whole(p, &xml, &len, 64u << 20))
		return xml;
	return NULL;
}

/*
 * Every card's memory, where it can be read: it bounds the sizes the type question lists (gs_card_type_list()), on every
 * generation, whatever card's grid the table lists.
 * A card with no type table of an earlier boot gets its identity's section of the installed vgpuConfig.xml (fit_xml()) as its
 * table, with NVIDIA's counts (fill_card() scales them as the table written at boot will), so that the plan knows the card's default
 * type (gs_card_default_type()) and the count it fits before the first boot; and the size of each type this run names outside it.
 * Either one unknown: nothing is added, the default type is not known yet, and the first boot makes the default count.
 */
static void fit_facts(const struct gs_setup_host *s, const struct gs_install_opts *flags, struct gs_plan_facts *f)
{
	unsigned any = 0;
	char *xml;

	for (unsigned i = 0; i < f->ncards; i++) {
		struct gs_card *c = &f->cards[i].card;

		f->cards[i].mem_mib = fit_memory(s, c);
		if (c->ntypes)
			c->fb_total_mib = f->cards[i].mem_mib;
		else
			any |= f->cards[i].mem_mib;
	}
	if (!any || !(xml = fit_xml(s)))
		return;
	for (unsigned i = 0; i < f->ncards; i++) {
		struct gs_card *c = &f->cards[i].card;
		unsigned mem = f->cards[i].mem_mib;
		const struct gs_target *t;

		if (!mem || c->ntypes || !c->entry || c->entry->generation >= GS_GENERATION_COUNT)
			continue;
		t = &gs_targets[c->entry->generation];
		c->ntypes = gs_type_table_rows(xml, strlen(xml), t->device, t->subsystem, c->types, GS_VTYPES_MAX);
		/* Each count as the table counts it (gs_type_table_fit_count()). */
		for (unsigned k = 0; k < c->ntypes; k++)
			c->types[k].instances = gs_type_table_fit_count(xml, c->types[k].id, mem);
		fit_row(c, xml, gs_config_vgpu_type_for(&f->cfg, c->pf.str), mem);
		fit_row(c, xml, flags->type, mem);
		for (unsigned k = 0; k < flags->ncard; k++)
			if (strcmp(flags->card[k].pf.str, c->pf.str) == 0)
				fit_row(c, xml, flags->card[k].type, mem);
		if (c->ntypes)
			c->fb_total_mib = mem;
	}
	free(xml);
}

/* NVIDIA's vGPU software download: the one --vgpu-bundle names (a refusal when it is not one), else on the live host the newest the scan finds. */
static void bundle_facts(const struct gs_setup_host *s, const struct gs_install_opts *flags, struct gs_plan_facts *f)
{
	struct gs_bundle b;
	char why[1024];

	if (flags->bundle) {
		if (gs_bundle_open(flags->bundle, &b, why, sizeof(why))) {
			snprintf(f->host_refusal, sizeof(f->host_refusal), "setup: refused, nothing changed: --vgpu-bundle: %s\n", why);
			return;
		}
	} else {
		char dirs[16][GS_PATH_MAX];
		const char *dp[16];
		struct gs_input_hit hit[4];
		unsigned nd, n, i;

		if (!live_host(s))
			return;
		nd = gs_inputs_default_dirs(dirs, 16);
		for (i = 0; i < nd; i++)
			dp[i] = dirs[i];
		n = gs_inputs_scan(dp, nd, hit, 4);
		for (i = 0; i < n; i++) {
			if (hit[i].state == GS_INPUT_FOUND && !gs_bundle_open(hit[i].path, &b, why, sizeof(why)))
				break;
			if (f->bundle_skipped[0])
				continue;
			if (hit[i].state == GS_INPUT_FOUND)
				snprintf(f->bundle_skipped, sizeof(f->bundle_skipped), "%s", why);
			else
				snprintf(f->bundle_skipped, sizeof(f->bundle_skipped), "%.2048s is NVIDIA's vGPU software for another Linux distribution "
					 "(its host driver is a .deb or .rpm package); setup needs the download for Linux KVM", hit[i].path);
		}
		if (i == n)
			return;
	}
	gs_copy(f->bundle, sizeof(f->bundle), b.path);
	for (int p = 0; p < 3; p++)
		gs_copy(f->bundle_ver[p], sizeof(f->bundle_ver[p]), b.version[p]);
}

void gs_plan_facts_read(const struct gs_setup_host *s, const struct gs_install_opts *flags, struct gs_plan_facts *f)
{
	const char *path = s->config ? s->config : gs_config_path();
	char err[512];
	const char *tool = gs_inputs_fetch_tool();

	memset(f, 0, sizeof(*f));
	gs_config_defaults(&f->cfg);
	f->tty = s->in >= 0;
	f->driver_present = s->driver_present;
	f->ncards = eligible_cards(s->h->sys, f->cards, &f->more);
	for (unsigned i = 0; i < f->ncards; i++) {
		gs_card_types_load(s->h, &f->cards[i].card);
		f->cards[i].sched_now = gs_sched_idle(s->h, &f->cards[i].card.pf);
	}
	if (gs_exists(path) && this_version_installed(s->h)) {
		f->installed_kind = GS_INSTALLED_050;
		if (gs_config_load(path, &f->cfg, err, sizeof(err))) {
			gs_config_defaults(&f->cfg);
			f->cfg.present = 0;
		}
	}
	if (live_host(s)) {
		f->in[GS_PIN_COMPANION].kept = gs_kept_input(GS_INPUTS_DIR, "companion");
		f->in[GS_PIN_NVKMS].kept = gs_kept_input(GS_INPUTS_DIR, "nvkms");
		f->in[GS_PIN_NVKMS].fetchable = tool != NULL;
	}
	f->host_refusal[0] = '\0';
	bundle_facts(s, flags, f);
	fit_facts(s, flags, f);
}

/* ---- building the plan -------------------------------------------------------------------------------------------- */

/* How the plan reads the host: the facts, and the three things a baseline run changes (nobody to ask, nothing installed, no flags). */
struct view {
	const struct gs_plan_facts *f;
	int tty;
	enum gs_installed_kind kind;
	const struct gs_config *cfg;   /* the settings the run starts from */
	int fit;                       /* a card without a count gets the count its type fits as its own (at most 4); not in a baseline */
};

static const struct gs_plan_card_fact *fact_for(const struct gs_plan_facts *f, const struct gs_addr *pf)
{
	for (unsigned i = 0; i < f->ncards; i++)
		if (strcmp(f->cards[i].card.pf.str, pf->str) == 0)
			return &f->cards[i];
	return NULL;
}

static int in_list(const struct gs_addr *list, unsigned n, const struct gs_addr *a)
{
	for (unsigned i = 0; i < n; i++)
		if (strcmp(list[i].str, a->str) == 0)
			return 1;
	return 0;
}

/* The settings of the run's starting point with every flag applied, as install applies them. */
static void apply_flags(struct gs_config *w, const struct gs_install_opts *o, const struct gs_addr *sel, unsigned nsel)
{
	char why[200];

	if (nsel) {
		gs_config_select(w, sel, nsel);
	}
	if (o->display_set)
		w->display = o->display;
	if (o->host_cuda_set)
		w->host_cuda = o->host_cuda ? GS_SW_ON : GS_SW_OFF;
	if (o->host_desktop_set)
		w->host_desktop = o->host_desktop;
	if (o->ov.ari != GS_SW_UNSET)
		w->ari = o->ov.ari;
	if (o->ov.msix != GS_SW_UNSET)
		w->msix = o->ov.msix;
	if (o->vfs)
		gs_config_set_vfs_all(w, o->vfs);
	if (o->disable_d3cold)
		w->d3cold_off = 1;
	gs_plan_apply_opts(w, o, why, sizeof(why));
}

/* The per-card choices of pf in cfg, added when it has none: NULL (why said) when pf is not selected or the table is full. */
static struct gs_card_choice *card_choice(struct gs_config *cfg, const struct gs_addr *pf, char *why, size_t len)
{
	int selected = 0;
	struct gs_card_choice *c;

	for (unsigned k = 0; k < cfg->nbdfs; k++)
		selected |= strcmp(cfg->bdfs[k].str, pf->str) == 0;
	if (!selected) {
		snprintf(why, len, "%s is not a selected GPU, so it has no options of its own", pf->str);
		return NULL;
	}
	for (unsigned k = 0; k < cfg->ncard; k++)
		if (strcmp(cfg->card[k].pf, pf->str) == 0)
			return &cfg->card[k];
	if (cfg->ncard == GS_CFG_MAX_BDFS) {
		snprintf(why, len, "more than %u GPUs have options of their own", GS_CFG_MAX_BDFS);
		return NULL;
	}
	c = &cfg->card[cfg->ncard++];
	memset(c, 0, sizeof(*c));
	gs_copy(c->pf, sizeof(c->pf), pf->str);
	return c;
}

int gs_plan_apply_opts(struct gs_config *cfg, const struct gs_install_opts *o, char *why, size_t len)
{
	int changed = 0;

	if (why && len)
		why[0] = '\0';
	/* --type N: the type of every selected GPU; a GPU's own --type ADDRESS=N below wins. */
	for (unsigned k = 0; o->type && k < cfg->nbdfs; k++) {
		struct gs_addr pf = cfg->bdfs[k];
		struct gs_card_choice *c = card_choice(cfg, &pf, why, len);

		if (!c)
			return -1;
		if (c->type != o->type)
			c->type = o->type, changed = 1;
	}
	for (unsigned i = 0; i < o->ncard; i++) {
		struct gs_card_choice *c = card_choice(cfg, &o->card[i].pf, why, len);

		if (!c)
			return -1;
		if (o->card[i].vfs && c->vfs != o->card[i].vfs)
			c->vfs = o->card[i].vfs, changed = 1;
		/* --type ADDRESS=default drops the card's key: its default type (gs_card_default_type()) then follows its count. */
		if (o->card[i].clear_type && c->type)
			c->type = 0, changed = 1;
		else if (o->card[i].type && c->type != o->card[i].type)
			c->type = o->card[i].type, changed = 1;
		if (o->card[i].nvf_types) {
			const struct gs_card_opt *oc = &o->card[i];

			if (oc->vfs && oc->vfs != oc->nvf_types) {
				snprintf(why, len, "%s: --vf-types lists %u types and --vfs says %u VFs: make them equal", oc->pf.str, oc->nvf_types, oc->vfs);
				return -1;
			}
			if (c->nvf_types != oc->nvf_types || memcmp(c->vf_types, oc->vf_types, sizeof(oc->vf_types[0]) * oc->nvf_types) != 0)
				changed = 1;
			memset(c->vf_types, 0, sizeof(c->vf_types));
			memcpy(c->vf_types, oc->vf_types, sizeof(oc->vf_types[0]) * oc->nvf_types);
			c->nvf_types = oc->nvf_types;
			/* The count follows the list: presented = created = the number of sizes. */
			if (c->vfs != oc->nvf_types)
				c->vfs = oc->nvf_types, changed = 1;
		} else if (o->card[i].clear_vf_types && c->nvf_types) {
			memset(c->vf_types, 0, sizeof(c->vf_types));
			c->nvf_types = 0;
			changed = 1;
		}
		if (o->card[i].frl.mode) {
			unsigned char want = o->card[i].frl.mode == GS_FRL_DEFAULT ? GS_FRL_UNSET : o->card[i].frl.mode;

			if (c->frl.mode != want)
				c->frl.mode = want, changed = 1;
		}
		/* --scheduler ADDRESS=POLICY gives the card its own scheduler; ADDRESS=default drops it. */
		if (o->card[i].sched_set < 0 && c->sched_set) {
			c->sched_set = 0;
			c->sched.policy = GS_SCHED_BEST_EFFORT;
			changed = 1;
		} else if (o->card[i].sched_set > 0 && (!c->sched_set || c->sched.policy != o->card[i].sched.policy)) {
			c->sched_set = 1;
			c->sched.policy = o->card[i].sched.policy;
			changed = 1;
		}
	}
	if (o->sched_set && cfg->sched.policy != o->sched.policy) {
		cfg->sched.policy = o->sched.policy;
		changed = 1;
	}
	/* Equal and fixed share turn NVIDIA's frame-rate limiter off by themselves (D165). */
	if (gs_sched_check(cfg, 1, why, len))
		return -1;
	if (o->guest_set && cfg->guest_tools_off != o->guest_off)
		cfg->guest_tools_off = o->guest_off, changed = 1;
	return changed;
}

static void add_need(struct gs_plan *p, const char *flag)
{
	size_t n = strlen(p->needs);

	if (n + strlen(flag) + 2 < sizeof(p->needs))
		snprintf(p->needs + n, sizeof(p->needs) - n, "%s%s", n ? " " : "", flag);
}

static void refuse(struct gs_plan *p, const char *text)
{
	if (!p->refused)
		gs_copy(p->refusal, sizeof(p->refusal), text);
	p->refused = 1;
}

/*
 * The most a card can present under the settings w: ask for each count from the largest down and keep the most the resolver leaves, as
 * the card's default type (gs_card_default_type()) follows the count asked for. why: the one clause that limits it.
 */
unsigned gs_plan_card_vfs_max(const struct gs_config *w, const struct gs_card *c, char *why, size_t len)
{
	struct gs_config probe;
	struct gs_install_opts ask;
	char ignore[200], one[256];
	unsigned best = 0;

	memset(&ask, 0, sizeof(ask));
	ask.ncard = 1;
	ask.card[0].pf = c->pf;
	ask.card[0].clear_vf_types = 1; /* the most the card can present, not the length of the list it has now */
	if (why && len)
		why[0] = '\0';
	for (unsigned n = GS_VFS_MAX; n > best; n--) {
		unsigned got;

		probe = *w;
		ask.card[0].vfs = n;
		gs_plan_apply_opts(&probe, &ask, ignore, sizeof(ignore));
		one[0] = '\0';
		if ((got = gs_card_vfs(&probe, c, one, sizeof(one))) > best) {
			best = got;
			if (why && len)
				gs_copy(why, len, one);
		}
	}
	return best;
}

/* The plan card for pf, with the values the resolver gives for the settings w on card (NULL: not an eligible card). */
static void fill_card(struct gs_plan_card *pc, const struct gs_plan_card_fact *fact, const struct gs_card *card, const struct gs_addr *pf,
		      const struct gs_config *w)
{
	char why[sizeof(pc->vfs_limit)];

	memset(pc, 0, sizeof(*pc));
	pc->pf = *pf;
	if (!fact || !card->entry)
		return;
	pc->entry = card->entry;
	pc->boot = fact->boot;
	pc->ada_host = gs_card_ada_host_use(w, card);
	pc->laptop = fact->laptop;
	why[0] = '\0';
	pc->vfs = gs_card_vfs(w, card, why, sizeof(why));
	gs_copy(pc->vfs_cut, sizeof(pc->vfs_cut), why);
	pc->type = gs_card_type(w, card, 0);
	pc->type_set = gs_config_vgpu_type_for(w, pf->str) != 0;
	gs_card_type_label(card, pc->type, pc->type_label, sizeof(pc->type_label));
	{
		const struct gs_card_choice *ch = gs_config_card(w, pf->str);

		if (ch && ch->nvf_types) {
			pc->nvf_types = ch->nvf_types;
			memcpy(pc->vf_types, ch->vf_types, sizeof(pc->vf_types));
		}
	}
	{
		const struct gs_card_choice *ch = gs_config_card(w, pf->str);

		/* "on" is NVIDIA's default, the same as no key. */
		if (ch && ch->frl.mode != GS_FRL_DEFAULT)
			pc->frl = ch->frl;
		pc->sched_own = ch && ch->sched_set;
		pc->sched = gs_config_sched_for(w, pf->str);
		pc->sched_now = fact->sched_now;
	}
	gs_card_fit_line(w, card, pc->fit, sizeof(pc->fit));
	pc->vfs_max = gs_plan_card_vfs_max(w, card, why, sizeof(why));
	gs_copy(pc->vfs_limit, sizeof(pc->vfs_limit), why);
}

/* 1 when the display build is on for this selection: the setting is not off and a selected card is the boot display. */
static int display_effective(const struct gs_plan_facts *f, const struct gs_config *w)
{
	for (unsigned i = 0; i < w->nbdfs; i++) {
		const struct gs_plan_card_fact *c = fact_for(f, &w->bdfs[i]);

		if (c && c->card.present && gs_display_console(w, &c->card))
			return 1;
	}
	return 0;
}

/*
 * Where an input comes from. The host driver and the Linux driver package come from NVIDIA's vGPU software download; a kept copy of
 * the Linux driver package comes first unless --vgpu-bundle names the download. NVIDIA's public kernel module source comes from its
 * flag, a kept copy or a download. Else a question.
 */
static enum gs_plan_how resolve_input(const struct gs_plan_facts *f, const struct gs_install_opts *flags, int k, int download)
{
	if (k == GS_PIN_NVKMS && flags->nvkms_source)
		return GS_HOW_FLAG;
	if (k != GS_PIN_NVKMS && flags->bundle && f->bundle[0])
		return GS_HOW_BUNDLE;
	if (f->in[k].kept)
		return GS_HOW_KEPT;
	if (k != GS_PIN_NVKMS)
		return f->bundle[0] ? GS_HOW_BUNDLE : GS_HOW_ASK;
	return f->in[k].fetchable && download ? GS_HOW_FETCH : GS_HOW_ASK;
}

static void set_input(struct gs_plan *p, const struct gs_plan_facts *f, const struct gs_install_opts *flags, int k, int needed)
{
	struct gs_plan_input_row *r = &p->in[k];

	memset(r, 0, sizeof(*r));
	r->needed = needed;
	if (!needed) {
		r->how = GS_HOW_NONE;
		return;
	}
	r->how = resolve_input(f, flags, k, p->download);
	if (r->how == GS_HOW_FLAG)
		gs_copy(r->path, sizeof(r->path), flags->nvkms_source);
}

/* The option that gives what the run would ask for: the host driver and the Linux driver package are both in NVIDIA's download. */
static const char *const how_flag[GS_PIN_COUNT] = { "--vgpu-bundle PATH", "--vgpu-bundle PATH", "--nvkms-source PATH" };

static int build(const struct view *v, const struct gs_install_opts *flags, struct gs_plan *p);

/* The plan of a fresh host with nothing asked and no flags, from the same facts: what the printed command is measured against. */
static void baseline(const struct view *v, struct gs_plan *b)
{
	struct view bv = *v;
	struct gs_install_opts none;
	struct gs_config fresh;

	memset(&none, 0, sizeof(none));
	none.ov.ari = none.ov.msix = GS_SW_UNSET;
	bv.tty = 0;
	bv.kind = GS_INSTALLED_NONE;
	bv.fit = 0;
	gs_config_defaults(&fresh);
	bv.cfg = &fresh;
	build(&bv, &none, b);
}

/*
 * Does pc differ from the baseline's card of that address in its VF count (what 0), type (1) or per-VF types (2)? A type is carried only
 * when a key chose it: the default type follows the count (gs_card_default_type()), so a chosen type equal to some default still counts,
 * and a key the baseline has and pc does not is carried as ADDRESS=default.
 */
static int emit_card(const struct gs_plan *b, const struct gs_plan_card *pc, int what)
{
	for (unsigned i = 0; i < b->ncards; i++)
		if (strcmp(b->card[i].pf.str, pc->pf.str) == 0) {
			if (what == 4)
				return pc->sched_own != b->card[i].sched_own || (pc->sched_own && pc->sched.policy != b->card[i].sched.policy);
			if (what == 3)
				return pc->frl.mode != b->card[i].frl.mode;
			if (what == 2)
				return pc->nvf_types != b->card[i].nvf_types ||
				       memcmp(pc->vf_types, b->card[i].vf_types, sizeof(pc->vf_types[0]) * pc->nvf_types) != 0;
			if (what == 1)
				return pc->type_set ? !b->card[i].type_set || b->card[i].type != pc->type : b->card[i].type_set;
			return b->card[i].vfs != pc->vfs || (pc->vfs_fitted && !b->card[i].vfs_fitted);
		}
	if (what == 4)
		return pc->sched_own;
	if (what == 3)
		return pc->frl.mode != GS_FRL_UNSET;
	return what == 2 ? pc->nvf_types != 0 : what == 1 ? pc->type_set : 1;
}

static void compute_emit(const struct gs_plan *p, const struct gs_plan *b, struct gs_plan_emit *e)
{
	memset(e, 0, sizeof(*e));
	e->devices = b->ncards != p->ncards;
	for (unsigned i = 0; i < p->ncards && !e->devices; i++)
		e->devices = strcmp(p->card[i].pf.str, b->card[i].pf.str) != 0;
	if (b->refused && b->needs[0] && strstr(b->needs, "--device"))
		e->devices = 1;
	for (unsigned i = 0; i < p->ncards; i++) {
		e->vfs[i] = emit_card(b, &p->card[i], 0);
		e->type[i] = emit_card(b, &p->card[i], 1);
		e->vf_types[i] = emit_card(b, &p->card[i], 2);
		e->frl[i] = emit_card(b, &p->card[i], 3);
		e->sched[i] = emit_card(b, &p->card[i], 4);
	}
	e->display = p->display != b->display;
	e->host_cuda = p->host_cuda != b->host_cuda;
	e->host_desktop = p->desktop != b->desktop;
	e->guest = p->guest_tools_off != b->guest_tools_off;
	e->scheduler = p->sched.policy != b->sched.policy;
	e->ari = p->ari != b->ari;
	e->msix = p->msix != b->msix;
	e->d3cold = p->d3cold != b->d3cold;
}

static int build(const struct view *v, const struct gs_install_opts *flags, struct gs_plan *p)
{
	const struct gs_plan_facts *f = v->f;
	struct gs_config w;
	struct gs_addr sel[GS_CFG_MAX_BDFS];
	unsigned nsel = 0;
	int defaulted = 0;
	char buf[GS_PLAN_TEXT];

	memset(p, 0, sizeof(*p));
	p->kind = v->kind == GS_INSTALLED_NONE ? GS_PLAN_FIRST : GS_PLAN_CHANGE;

	/* The cards. A flag names them; else an installed host keeps its own; else every eligible card, which a run with nobody to ask refuses when there are several. */
	if (flags->ndevices) {
		for (unsigned i = 0; i < flags->ndevices; i++)
			sel[nsel++] = flags->devices[i];
	} else if (v->kind != GS_INSTALLED_NONE && v->cfg->nbdfs) {
		for (unsigned i = 0; i < v->cfg->nbdfs; i++)
			sel[nsel++] = v->cfg->bdfs[i];
	} else {
		for (unsigned i = 0; i < f->ncards; i++)
			sel[nsel++] = f->cards[i].card.pf;
		defaulted = 1;
		p->sel_ambiguous = f->ncards > 1;
	}

	/* The settings of this run: the starting point with every flag applied, as install applies them. */
	w = *v->cfg;
	apply_flags(&w, flags, nsel ? sel : NULL, nsel);
	/* Host CUDA is off unless asked for (--host-cuda, host_cuda=on): it needs the Linux driver package, and most hosts only run VMs. */
	if (!nsel && v->kind == GS_INSTALLED_NONE) {
		w.nbdfs = 0;
	}

	/* The cards of the plan. */
	w.nbdfs = 0;
	gs_config_select(&w, nsel ? sel : NULL, nsel);
	for (unsigned i = 0; i < nsel && i < GS_CFG_MAX_BDFS; i++) {
		const struct gs_plan_card_fact *fact = fact_for(f, &sel[i]);
		const struct gs_card_choice *own = gs_config_card(&w, sel[i].str);
		int chosen = gs_config_vfs_is_set(&w, sel[i].str) || (own && own->nvf_types);
		struct gs_plan_card *pc = &p->card[p->ncards];
		struct gs_card_choice *ch;
		struct gs_card card;
		unsigned want = 0;

		if (fact)
			card = fact->card;
		/*
		 * Without a count of the user's, a card whose memory and type size are known gets the count its type fits (at most 4) as
		 * its own count (vfs.ADDRESS), so the first boot already makes it; the plan shows it and the install step writes it.
		 */
		if (v->fit && fact && card.entry && !chosen && (want = gs_card_wanted_vfs(&w, &card)) != gs_config_vfs_for(&w, sel[i].str) &&
		    (ch = card_choice(&w, &sel[i], buf, sizeof(buf))))
			ch->vfs = want;
		else
			want = 0;
		fill_card(pc, fact, &card, &sel[i], &w);
		{
			/* A list written by hand on a card without mixed sizes: the plan card carries none, so only this says the flag removes it. */
			const struct gs_card_choice *before = gs_config_card(v->cfg, sel[i].str);

			pc->vf_types_drop = before && before->nvf_types && !(own && own->nvf_types) && !pc->nvf_types;
		}
		if (want) {
			pc->vfs_fitted = 1;
			snprintf(pc->vfs_note, sizeof(pc->vfs_note), "its vGPU type fits %u VM%s in this GPU's memory", want, want == 1 ? "" : "s");
		} else if (fact && fact->card.entry && !chosen && !fact->card.ntypes) {
			snprintf(pc->vfs_note, sizeof(pc->vfs_note), "%u on the first boot: this GPU's memory is known once NVIDIA's vGPU host driver runs on it, "
				 "and from the next boot it gets as many as its vGPU type fits", pc->vfs);
		}
		p->ncards++;
	}
	/*
	 * One --type N cannot serve two generations: the type IDs of one generation's professional counterpart are not creatable on
	 * another's. --type ADDRESS=N can.
	 */
	for (unsigned i = 1; flags->type && i < p->ncards; i++) {
		const struct gs_device *a = p->card[0].entry, *b = p->card[i].entry;

		if (!a || !b || a->generation == b->generation)
			continue;
		snprintf(buf, sizeof(buf), "--type %u would set one vGPU type on %s (%s) and %s (%s) GPUs, and no\n"
			 "type fits both: NVIDIA's vGPU software sees each generation as its own professional card, with its own type IDs. "
			 "Give each GPU its own type with --type ADDRESS=N, or omit\n--type to use each GPU's own default type. Nothing changed.\n",
			 flags->type, gs_generation_name(a->generation), p->card[0].pf.str, gs_generation_name(b->generation), p->card[i].pf.str);
		refuse(p, buf);
		break;
	}
	/* The capacity rule of every generation: a type (chosen or default) that holds fewer VFs than the card is given is refused up front. */
	for (unsigned i = 0; i < p->ncards; i++) {
		const struct gs_plan_card_fact *fact = fact_for(f, &p->card[i].pf);
		struct gs_card card;

		if (!fact)
			continue;
		card = fact->card;
		if (gs_card_type_refusal(&w, &card, buf, sizeof(buf)))
			refuse(p, buf);
	}
	/* D177: equal and fixed share do not share a card with the host display. */
	for (unsigned i = 0; i < p->ncards; i++) {
		const struct gs_plan_card_fact *fact = fact_for(f, &p->card[i].pf);
		char why[600];

		if (fact && gs_sched_display_refusal(&w, &fact->card, 1, why, sizeof(why))) {
			snprintf(buf, sizeof(buf), "%s. Nothing changed.\n", why);
			refuse(p, buf);
		}
	}
	/* Mixed sizes on every selected card: a host use this run turns on meets a list the config already holds (D184). */
	for (unsigned i = 0; i < p->ncards; i++) {
		const struct gs_plan_card_fact *fact = fact_for(f, &p->card[i].pf);
		char why[768];

		if (fact && gs_card_mixed(&w, &fact->card, why, sizeof(why)) < 0)
			refuse(p, why);
	}
	/* D182: host CUDA needs a best effort card; equal and fixed share serve only the VMs. */
	if (gs_sched_host_cuda_check(&w, 1, buf, sizeof(buf))) {
		snprintf(buf + strlen(buf), sizeof(buf) - strlen(buf), ". Nothing changed.\n");
		refuse(p, buf);
	}
	/* host_desktop=on needs display=boot-gpu. */
	if (gs_desktop_check(&w, 1, buf, sizeof(buf))) {
		snprintf(buf + strlen(buf), sizeof(buf) - strlen(buf), ". Nothing changed.\n");
		refuse(p, buf);
	}
	/* Names a flag gives to a card it asks for more than it can present: refused, as install refuses a count above the ceiling. */
	for (unsigned i = 0; i < flags->ncard; i++) {
		for (unsigned k = 0; k < p->ncards; k++) {
			if (strcmp(p->card[k].pf.str, flags->card[i].pf.str) != 0)
				continue;
			if (flags->card[i].vfs && p->card[k].vfs_max && flags->card[i].vfs > p->card[k].vfs_max) {
				snprintf(buf, sizeof(buf), "--vfs %s=%u: this card presents at most %u VFs (%s)", p->card[k].pf.str,
					 flags->card[i].vfs, p->card[k].vfs_max, p->card[k].vfs_limit[0] ? p->card[k].vfs_limit : "its limit");
				refuse(p, buf);
			}
			if (flags->card[i].nvf_types && flags->card[i].vfs && flags->card[i].vfs != flags->card[i].nvf_types) {
				snprintf(buf, sizeof(buf), "--vf-types %s lists %u types and --vfs says %u VFs: make them equal", p->card[k].pf.str,
					 flags->card[i].nvf_types, flags->card[i].vfs);
				refuse(p, buf);
			}
			if (flags->card[i].nvf_types && p->card[k].entry && p->card[k].vfs < flags->card[i].nvf_types) {
				/* The resolver cuts a list the ceiling, TotalVFs, the window or the sizes do not hold (not the default type's instances). */
				snprintf(buf, sizeof(buf), "--vf-types %s lists %u types, and this card presents %u VFs (%s)", p->card[k].pf.str,
					 flags->card[i].nvf_types, p->card[k].vfs, p->card[k].vfs_cut[0] ? p->card[k].vfs_cut : "its limit");
				refuse(p, buf);
			}
		}
		if (!in_list(sel, nsel, &flags->card[i].pf)) {
			snprintf(buf, sizeof(buf), "%s is not a selected GPU, so it has no options of its own", flags->card[i].pf.str);
			refuse(p, buf);
		}
	}
	/* The eligible cards that are not selected. */
	for (unsigned i = 0; i < f->ncards; i++) {
		const struct gs_plan_card_fact *c = &f->cards[i];

		if (in_list(sel, nsel, &c->card.pf))
			continue;
		if (p->left_out < GS_CFG_MAX_BDFS) {
			p->left_out_pf[p->left_out] = c->card.pf;
			p->left_out++;
		}
	}
	if (defaulted && p->sel_ambiguous && !v->tty) {
		char list[GS_CFG_MAX_BDFS * (GS_BDF_STR_SIZE + 2)] = "";

		for (unsigned i = 0; i < f->ncards; i++)
			snprintf(list + strlen(list), sizeof(list) - strlen(list), "%s%s", i ? ", " : "", f->cards[i].card.pf.str);
		snprintf(buf, sizeof(buf), "setup: %u supported GPUs: %s%s. Add --device ADDRESS for each one to use\n"
			 "(or run setup on a terminal to choose). Nothing changed.\n", f->ncards + f->more, list, f->more ? ", ..." : "");
		refuse(p, buf);
		add_need(p, "--device ADDRESS");
	} else if (defaulted && f->more && !v->tty) {
		add_need(p, "--device ADDRESS");
		refuse(p, "setup: more GPUs are supported than setup lists. Name each one to use with --device ADDRESS. Nothing changed.");
	}

	/* Host features. */
	p->display = w.display;
	p->desktop = w.host_desktop;
	p->host_cuda = w.host_cuda == GS_SW_ON;
	p->ari = w.ari;
	p->msix = w.msix;
	p->download = flags->download_set ? flags->download : v->tty;

	/* The inputs. The display build needs the Linux driver package and NVIDIA's public source. */
	{
		int host_needed = !flags->skip_driver && !f->driver_present && v->kind != GS_INSTALLED_050;
		int cuda;

		set_input(p, f, flags, GS_PIN_HOST_RUN, host_needed);
		p->display_on = !flags->skip_driver && display_effective(f, &w);
		p->desktop_on = p->display_on && w.host_desktop != GS_DESKTOP_OFF;
		cuda = !flags->skip_driver && p->host_cuda;
		/* An installed host built its features already: only a flag that changes them, or the download named again, needs the inputs again. */
		{
			int again = v->kind != GS_INSTALLED_050 || flags->display_set || flags->host_cuda_set || flags->bundle;

			set_input(p, f, flags, GS_PIN_COMPANION, again && (p->display_on || cuda));
			set_input(p, f, flags, GS_PIN_NVKMS, again && p->display_on);
		}
	}

	/* The license: NVIDIA's installer runs from a .run package, and only the user's own yes accepts its license. */
	p->accept_license = flags->accept_nvidia_license;
	p->license_ask = p->in[GS_PIN_HOST_RUN].needed && !p->accept_license && p->in[GS_PIN_HOST_RUN].how != GS_HOW_NONE;

	/* Laptop GPUs need the D3cold consent. */
	p->d3cold = w.d3cold_off;
	for (unsigned i = 0; i < p->ncards; i++)
		if (p->card[i].laptop && !p->d3cold)
			p->d3cold_ask = 1;

	/* An explicit host input the install gate refuses is refused here, with its reason. */
	if (f->host_refusal[0])
		refuse(p, f->host_refusal);

	/* The scheduler and the other host settings. */
	p->guest_tools_off = w.guest_tools_off;
	/* NVIDIA's guest drivers for the guest tools ISO: the download's. */
	memset(&p->guest_lin, 0, sizeof(p->guest_lin));
	memset(&p->guest_win, 0, sizeof(p->guest_win));
	if (!p->guest_tools_off && f->bundle[0]) {
		p->guest_lin.how = p->guest_win.how = GS_HOW_BUNDLE;
		gs_copy(p->guest_lin.version, sizeof(p->guest_lin.version), f->bundle_ver[GS_BUNDLE_LINUX]);
		gs_copy(p->guest_win.version, sizeof(p->guest_win.version), f->bundle_ver[GS_BUNDLE_WINDOWS]);
	}
	p->bundle[0] = '\0';
	if (p->in[GS_PIN_HOST_RUN].how == GS_HOW_BUNDLE || p->in[GS_PIN_COMPANION].how == GS_HOW_BUNDLE || p->guest_lin.how == GS_HOW_BUNDLE ||
	    p->guest_win.how == GS_HOW_BUNDLE)
		gs_copy(p->bundle, sizeof(p->bundle), f->bundle);
	p->sched = w.sched;

	/* What nobody can be asked: the flags that would let the run go on. */
	if (!v->tty) {
		for (int k = 0; k < GS_PIN_COUNT; k++)
			if (p->in[k].needed && p->in[k].how == GS_HOW_ASK && !(k == GS_PIN_COMPANION && p->in[GS_PIN_HOST_RUN].how == GS_HOW_ASK))
				add_need(p, how_flag[k]);
		if (p->license_ask)
			add_need(p, "--accept-nvidia-license");
		if (p->d3cold_ask)
			add_need(p, "--disable-d3cold");
		if (p->needs[0] && !p->refused)
		{
			refuse(p, "setup needs answers it cannot ask without a terminal.");
			p->needs_only = 1;
		}
	}
	/* The questions of a run with somebody to ask. */
	if (v->tty) {
		p->prompts_needed = 1;
		for (int k = 0; k < GS_PIN_COUNT; k++)
			p->prompts_needed += p->in[k].needed && p->in[k].how == GS_HOW_ASK &&
					     !(k == GS_PIN_COMPANION && p->in[GS_PIN_HOST_RUN].how == GS_HOW_ASK);
		p->prompts_needed += p->d3cold_ask;
	}
	/* kind: a re-run that changes nothing is none. */
	if (v->kind == GS_INSTALLED_050 && p->kind == GS_PLAN_CHANGE) {
		struct gs_config now;

		now = *v->cfg;
		gs_plan_to_config(p, &now);
		{
			char a[GS_CONFIG_MAX_BYTES / 2], b[GS_CONFIG_MAX_BYTES / 2];
			int na = gs_config_render(&now, a, sizeof(a)), nb = gs_config_render(v->cfg, b, sizeof(b));

			if (na > 0 && na == nb && memcmp(a, b, (size_t)na) == 0 && !flags->display_set && !flags->host_cuda_set && !flags->bundle)
				p->kind = GS_PLAN_NONE;
		}
	}
	return p->refused ? -1 : 0;
}

int gs_plan_build(const struct gs_plan_facts *f, const struct gs_install_opts *flags, struct gs_plan *out)
{
	struct view v = { f, f->tty, f->installed_kind, &f->cfg, 1 };
	struct gs_plan *b = calloc(1, sizeof(*b));
	int rc;

	rc = build(&v, flags, out);
	if (b) {
		struct gs_install_opts none;

		/* The printed command is measured against a fresh host: it reproduces the plan on one. */
		baseline(&v, b);
		compute_emit(out, b, &out->emit);
		out->delta = out->emit;
		if (v.kind == GS_INSTALLED_050) {
			/* What the steps pass is measured against the settings now installed: only what changes. */
			struct view cv = v;

			memset(&none, 0, sizeof(none));
			none.ov.ari = none.ov.msix = GS_SW_UNSET;
			cv.tty = 0;
			build(&cv, &none, b);
			compute_emit(out, b, &out->delta);
		}
		free(b);
	}
	return rc;
}

/* ---- the plan as settings, options and a command -------------------------------------------------------------------- */

/* The options for the settings the plan carries; always: the cards when always is set, else only what emit names. */
static void fill_opts(const struct gs_plan *p, const struct gs_install_opts *base, struct gs_install_opts *o, int always,
		      const struct gs_plan_emit *emit)
{
	const struct gs_plan_emit *e = emit;

	if (base)
		*o = *base;
	else
		memset(o, 0, sizeof(*o));
	/* What the plan models is replaced: nothing the base said about it is kept. */
	o->ndevices = 0;
	o->ncard = 0;
	o->display_set = o->host_cuda_set = o->host_desktop_set = 0;
	o->vfs = o->type = 0;
	o->ov.ari = o->ov.msix = GS_SW_UNSET;
	o->sched_set = 0;
	memset(&o->sched, 0, sizeof(o->sched));
	o->guest_set = 0;
	o->disable_d3cold = 0;
	o->accept_nvidia_license = p->accept_license;
	o->download_set = 0;

	if (always || e->devices)
		for (unsigned i = 0; i < p->ncards; i++)
			o->devices[o->ndevices++] = p->card[i].pf;
	for (unsigned i = 0; i < p->ncards; i++) {
		if (!e->vfs[i] && !e->type[i] && !e->vf_types[i] && !e->frl[i] && !e->sched[i] && !p->card[i].vf_types_drop)
			continue;
		/* The slot starts empty: base's card at this index may be another GPU's, and none of its settings carry over. */
		memset(&o->card[o->ncard], 0, sizeof(o->card[0]));
		o->card[o->ncard].pf = p->card[i].pf;
		o->card[o->ncard].vfs = e->vfs[i] ? p->card[i].vfs : 0;
		o->card[o->ncard].type = e->type[i] && p->card[i].type_set ? p->card[i].type : 0;
		o->card[o->ncard].clear_type = e->type[i] && !p->card[i].type_set;
		if (e->vf_types[i] && p->card[i].nvf_types) {
			o->card[o->ncard].nvf_types = p->card[i].nvf_types;
			memcpy(o->card[o->ncard].vf_types, p->card[i].vf_types, sizeof(p->card[i].vf_types));
		} else if (e->vf_types[i] || p->card[i].vf_types_drop) {
			o->card[o->ncard].clear_vf_types = 1;
		}
		if (e->frl[i]) {
			o->card[o->ncard].frl = p->card[i].frl;
			if (!o->card[o->ncard].frl.mode)
				o->card[o->ncard].frl.mode = GS_FRL_DEFAULT; /* back to NVIDIA's default */
		}
		if (e->sched[i]) {
			/* The card's own scheduler, or ADDRESS=default when it follows the host's again. */
			o->card[o->ncard].sched_set = p->card[i].sched_own ? 1 : -1;
			if (p->card[i].sched_own)
				o->card[o->ncard].sched = p->card[i].sched;
		}
		o->ncard++;
	}
	if (e->display) {
		o->display_set = 1;
		o->display = p->display;
	}
	if (e->host_cuda) {
		o->host_cuda_set = 1;
		o->host_cuda = p->host_cuda;
	}
	if (e->host_desktop) {
		o->host_desktop_set = 1;
		o->host_desktop = p->desktop;
	}
	if (e->guest) {
		o->guest_set = 1;
		o->guest_off = p->guest_tools_off;
	}
	if (e->scheduler) {
		o->sched_set = 1;
		o->sched = p->sched;
	}
	if (e->ari)
		o->ov.ari = p->ari;
	if (e->msix)
		o->ov.msix = p->msix;
	o->disable_d3cold = e->d3cold ? p->d3cold : 0;
	/* The inputs: the files setup takes from the download are set where it takes them; a download is consent given once. */
	o->driver_file = base ? base->driver_file : NULL;
	o->companion_file = base ? base->companion_file : NULL;
	o->nvkms_source = base ? base->nvkms_source : NULL;
	for (int k = 0; k < GS_PIN_COUNT; k++)
		if (p->in[k].how == GS_HOW_FETCH) {
			o->download_set = 1;
			o->download = 1;
		}
}

/* Setup takes the download's files itself and passes their paths on, and builds the ISO with the guest drivers after the install step. */
void gs_plan_to_opts(const struct gs_plan *p, const struct gs_install_opts *base, struct gs_install_opts *o)
{
	fill_opts(p, base, o, p->kind == GS_PLAN_FIRST, &p->delta);
	o->download_set = 0; /* setup fetches the files itself and passes their paths on */
	o->bundle = NULL;
	o->windows_driver = NULL;
}

/* Every selected GPU is named: the command repeats the plan on a fresh host, where nothing is selected yet. */
void gs_plan_emit_opts(const struct gs_plan *p, const struct gs_install_opts *base, struct gs_install_opts *o)
{
	fill_opts(p, base, o, 1, &p->emit);
	o->bundle = p->bundle[0] ? p->bundle : NULL;
}

void gs_plan_flags(const struct gs_plan *p, const struct gs_install_opts *base, char *buf, size_t len)
{
	struct gs_install_opts o;
	struct gs_opts_argv a;

	gs_plan_emit_opts(p, base, &o);
	gs_install_opts_argv(&o, GS_OPTS_SETUP, &a);
	gs_copy(buf, len, "geforce-sriov setup --no-prompt");
	for (unsigned i = 0; i < a.n; i++)
		gs_flag_add(buf, len, a.v[i]);
}

void gs_plan_to_config(const struct gs_plan *p, struct gs_config *cfg)
{
	struct gs_install_opts o;
	struct gs_addr sel[GS_CFG_MAX_BDFS];

	/* The cards always: the config is the whole selection. */
	gs_plan_to_opts(p, NULL, &o);
	for (unsigned i = 0; i < p->ncards; i++)
		sel[i] = p->card[i].pf;
	apply_flags(cfg, &o, sel, p->ncards);
	cfg->d3cold_off = p->d3cold;
}

/* ---- what a change costs ----------------------------------------------------------------------------------------- */

static const struct gs_plan_card *card_of(const struct gs_plan *p, const struct gs_addr *pf)
{
	for (unsigned i = 0; i < p->ncards; i++)
		if (strcmp(p->card[i].pf.str, pf->str) == 0)
			return &p->card[i];
	return NULL;
}

static void change_row(struct gs_plan_change *out, unsigned *n, unsigned max, unsigned cycles, int stop_vms, int install,
		       int activate, const char *fmt, ...) __attribute__((format(printf, 8, 9)));

static void change_row(struct gs_plan_change *out, unsigned *n, unsigned max, unsigned cycles, int stop_vms, int install,
		       int activate, const char *fmt, ...)
{
	va_list ap;

	if (*n >= max)
		return;
	out[*n].cycles = cycles;
	out[*n].stop_vms = stop_vms;
	out[*n].step_install = install;
	out[*n].step_activate = activate;
	out[*n].why = NULL;
	va_start(ap, fmt);
	vsnprintf(out[*n].what, sizeof(out[*n].what), fmt, ap);
	va_end(ap);
	(*n)++;
}

/* The reason a row waits for a reboot, set on the row change_row wrote since entry k (nothing when the table was full). */
static void set_why(struct gs_plan_change *out, unsigned k, unsigned n, const char *why)
{
	if (n > k)
		out[n - 1].why = why;
}

unsigned gs_plan_changes(const struct gs_plan *before, const struct gs_plan *after, struct gs_plan_change *out, unsigned max)
{
	unsigned n = 0;

	for (unsigned i = 0; i < after->ncards; i++)
		if (!card_of(before, &after->card[i].pf)) {
			unsigned k = n;

			change_row(out, &n, max, 1, 0, 1, 1, "GPU %s joins the selection: a reboot", after->card[i].pf.str);
			set_why(out, k, n, "the livepatch module reads its list of GPUs once, when it loads");
		}
	for (unsigned i = 0; i < before->ncards; i++)
		if (!card_of(after, &before->card[i].pf)) {
			unsigned k = n;

			change_row(out, &n, max, 1, 1, 1, 1, "GPU %s leaves the selection: stop its VMs, then a reboot", before->card[i].pf.str);
			set_why(out, k, n, "the livepatch module reads its list of GPUs once, when it loads");
		}
	for (unsigned i = 0; i < after->ncards; i++) {
		const struct gs_plan_card *a = &after->card[i], *b = card_of(before, &a->pf);

		if (!b)
			continue;
		if (a->vfs != b->vfs) {
			if (a->boot && after->display_on)
				change_row(out, &n, max, 1, 1, 1, 1,
					   "VF count of %s (%u to %u): the host console holds this boot GPU, so its VFs cannot be disabled while the host runs; the new count needs a reboot",
					   a->pf.str, b->vfs, a->vfs);
			else {
				unsigned k = n;

				change_row(out, &n, max, 1, 1, 1, 1, "VF count of %s (%u to %u): a reboot", a->pf.str, b->vfs, a->vfs);
				set_why(out, k, n, "the livepatch module takes the count from its load and from a write that only activate makes");
			}
		}
		if (a->type != b->type)
			change_row(out, &n, max, 0, 1, 0, 1, "vGPU type of %s (%u to %u): stop its VMs; activate applies it, no reboot",
				   a->pf.str, b->type, a->type);
		if (!a->nvf_types != !b->nvf_types) {
			unsigned k = n;

			/* Mixed-size mode on or off; activation keeps the card's mode while its VFs exist (only the boot activation switches it). */
			change_row(out, &n, max, 1, 1, 1, 1, "per-VF vGPU types of %s (mixed sizes %s): stop its VMs, then a reboot", a->pf.str,
				   a->nvf_types ? "on" : "off");
			set_why(out, k, n, "the card switches mixed-size mode only at boot, before its VFs get a type");
		} else if (a->nvf_types != b->nvf_types || memcmp(a->vf_types, b->vf_types, sizeof(a->vf_types[0]) * a->nvf_types) != 0) {
			change_row(out, &n, max, 0, 1, 0, 1, "per-VF vGPU types of %s: stop its VMs; activate applies them, no reboot", a->pf.str);
		}
		if (a->frl.mode != b->frl.mode)
			change_row(out, &n, max, 0, 1, 0, 1, "frame-rate cap of %s: stop its VMs; activate writes it to each VF, no reboot", a->pf.str);
		if (a->sched.policy != b->sched.policy) {
			char what[160];

			gs_sched_describe(&a->sched, what, sizeof(what));
			if (a->sched_now) {
				change_row(out, &n, max, 0, 0, 1, 1, "scheduler of %s: %s, %s; activate sets it now with nvidia-smi (no VF of the GPU has a vGPU type) "
					   "and says whether NVIDIA took it; kept for later boots",
					   a->pf.str, what, a->sched.policy == GS_SCHED_BEST_EFFORT ? "with NVIDIA's frame-rate cap" : "no frame-rate cap, as NVIDIA does");
			} else {
				unsigned k = n;

				change_row(out, &n, max, 1, 0, 1, 0, "scheduler of %s: %s, %s; takes effect at the next boot", a->pf.str, what,
					   a->sched.policy == GS_SCHED_BEST_EFFORT ? "with NVIDIA's frame-rate cap" : "no frame-rate cap, as NVIDIA does");
				set_why(out, k, n, "NVIDIA's driver reads its scheduler setting (RmPVMRL) when its module loads, and nvidia-smi changes it now only while no VF of the GPU has a vGPU type");
			}
		}
	}
	if (before->ari != after->ari || before->msix != after->msix) {
		unsigned k = n;

		change_row(out, &n, max, 1, 0, 1, 1, "ARI or MSI-X switch: a reboot");
		set_why(out, k, n, "the livepatch module reads its switches once, when it loads");
	}
	if (before->display_on != after->display_on || before->host_cuda != after->host_cuda) {
		int boot_display = 0, idx39 = 0;

		/* The console of the boot GPU keeps the power cycle. */
		for (unsigned i = 0; before->display_on != after->display_on && i < after->ncards; i++) {
			boot_display |= after->card[i].boot;
			idx39 |= after->card[i].boot && after->card[i].entry && gs_generation_display_idx39(after->card[i].entry->generation);
		}
		if (boot_display) {
			unsigned k = n;

			change_row(out, &n, max, 1, 0, 1, 1, "host console or host CUDA: NVIDIA's modules are built again, then power the machine off and on (not a reboot)");
			if (idx39)
				set_why(out, k, n, "the host display of an Ada or Ampere card is part of NVIDIA's driver build (the display-idx39 change)");
		} else {
			unsigned k = n;

			change_row(out, &n, max, 1, 0, 1, 1, "host console or host CUDA: NVIDIA's modules are built again, then a reboot");
			set_why(out, k, n, "NVIDIA's modules are built again and the loaded ones are the old build");
		}
	}
	/* The ada-placement row is compiled into NVIDIA's module (D183): an Ada card that gains or loses host use is a rebuild. */
	for (unsigned i = 0; i < after->ncards; i++) {
		const struct gs_plan_card *a = &after->card[i], *b = NULL;
		unsigned k = n;

		for (unsigned j = 0; j < before->ncards; j++)
			if (!strcmp(before->card[j].pf.str, a->pf.str))
				b = &before->card[j];
		if (!b || a->ada_host == b->ada_host)
			continue;
		change_row(out, &n, max, 1, 0, 1, 1, "Ada memory placement of %s: %s; NVIDIA's driver is built again, then a reboot", a->pf.str,
			   a->ada_host ? "each VM takes free memory, because the host uses this card" : "NVIDIA's fixed slot for each VM, because the host no longer uses this card");
		set_why(out, k, n, "the placement change is part of NVIDIA's driver build, and the loaded driver is the old build");
	}
	if (before->desktop_on != after->desktop_on)
		change_row(out, &n, max, 0, 0, 1, 0, "host desktop: no reboot, restart the display server");
	if (before->guest_tools_off != after->guest_tools_off)
		change_row(out, &n, max, 0, 0, 1, 0, "guest tools ISO: %s; no reboot", after->guest_tools_off ? "no longer placed on the host or put into VMs" : "placed on the host at the next install");
	if (before->d3cold != after->d3cold)
		change_row(out, &n, max, 0, 0, 1, 0, "D3cold consent: saved in the config, no reboot");
	return n;
}

unsigned gs_plan_cycles(const struct gs_plan_change *rows, unsigned n)
{
	unsigned c = 0;

	for (unsigned i = 0; i < n; i++)
		if (rows[i].cycles > c)
			c = rows[i].cycles;
	return c;
}

static int how_avail(enum gs_plan_how h)
{
	return h == GS_HOW_KEPT || h == GS_HOW_FLAG || h == GS_HOW_FETCH ? 1 : h == GS_HOW_ASK ? 2 : 0;
}

int gs_plan_same(const struct gs_plan *a, const struct gs_plan *b, char *what, size_t len)
{
#define DIFF(cond, name) do { if (cond) { if (what) snprintf(what, len, "%s", name); return 0; } } while (0)
	DIFF(a->ncards != b->ncards, "number of cards");
	for (unsigned i = 0; i < a->ncards; i++) {
		DIFF(strcmp(a->card[i].pf.str, b->card[i].pf.str) != 0, "card address");
		DIFF(a->card[i].vfs != b->card[i].vfs, "vfs");
		DIFF(a->card[i].type != b->card[i].type, "type");
		DIFF(a->card[i].nvf_types != b->card[i].nvf_types || memcmp(a->card[i].vf_types, b->card[i].vf_types, sizeof(a->card[i].vf_types)) != 0, "per-VF types");
		DIFF(a->card[i].frl.mode != b->card[i].frl.mode, "frame-rate cap");
		DIFF(a->card[i].sched_own != b->card[i].sched_own || a->card[i].sched.policy != b->card[i].sched.policy, "card scheduler");
	}
	DIFF(a->display != b->display || a->display_on != b->display_on, "display");
	DIFF(a->desktop != b->desktop || a->desktop_on != b->desktop_on, "host desktop");
	DIFF(a->host_cuda != b->host_cuda, "host cuda");
	DIFF(a->guest_tools_off != b->guest_tools_off, "guest tools");
	DIFF(a->sched.policy != b->sched.policy, "scheduler");
	DIFF(a->ari != b->ari || a->msix != b->msix, "ari/msix");
	DIFF(a->d3cold != b->d3cold, "d3cold");
	DIFF(a->accept_license != b->accept_license, "license");
	for (int k = 0; k < GS_PIN_COUNT; k++) {
		DIFF(a->in[k].needed != b->in[k].needed, "input needed");
		DIFF(how_avail(a->in[k].how) != how_avail(b->in[k].how), "input how");
		DIFF(a->in[k].path[0] && strcmp(a->in[k].path, b->in[k].path) != 0, "input path");
	}
#undef DIFF
	return 1;
}
