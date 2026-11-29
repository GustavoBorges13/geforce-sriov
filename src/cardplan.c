// SPDX-License-Identifier: MIT
/*
 * The per-card choices in one place: the VF count and the vGPU type of each VF of a card, from the config, the device table
 * and the card's own type table. activate, check and status take the types and the type cap from gs_card_type() and
 * gs_card_vfs_cap(); the presented count (what the kernel shows, the window above the card) stays with stack.c and activate.c.
 *
 * The type table is what `nvidia-smi vgpu -c -v -i <address>` prints for the card, with the card's memory (memory.total) beside
 * it. On Ada and Ampere the table is the workstation card's they are presented as, and on Blackwell its counts can be a larger
 * card's, so the card's own memory bounds what any table says, on every generation alike.
 * Activation reads it through nvidia-smi and keeps it in the run directory; check and status, which must never wait on
 * nvidia-smi, read that record.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gs_internal.h"
#include "gs_lifecycle.h"
#include "gs_typetable.h"

static const struct gs_vtype *vtype_of(const struct gs_card *c, unsigned int id)
{
	for (unsigned int i = 0; i < c->ntypes; i++)
		if (c->types[i].id == id)
			return &c->types[i];
	return NULL;
}

static unsigned int generation_of(const struct gs_card *c)
{
	return c->entry ? c->entry->generation : GS_AMPERE;
}

unsigned int gs_card_mem_mib(unsigned int fb_total_mib)
{
	return (fb_total_mib + 1023u) / 1024u * 1024u;
}

int gs_vgpu_name_q(const char *name)
{
	const char *last = strrchr(name, '-'), *prev;
	size_t l = strlen(name);

	if (l < 2 || name[l - 1] != 'Q' || name[l - 2] < '0' || name[l - 2] > '9')
		return 0;
	if (!last || last == name)
		return 1;
	/* "DC-1-2Q": the segment before the size is a GPU-instance size, a MIG type. */
	for (prev = last - 1; prev > name && prev[-1] != '-'; prev--)
		;
	for (const char *p = prev; p < last; p++)
		if (*p < '0' || *p > '9')
			return 1;
	return 0;
}

/*
 * The instances of t this card holds: the table's count, never more than the card's memory (gs_card_mem_mib() of fb_total_mib,
 * nvidia-smi memory.total) holds of the type's size, so that the VF count times the type's size fits the memory. 0 when the type
 * does not fit the card at all.
 */
static unsigned int holds(const struct gs_card *c, const struct gs_vtype *t)
{
	unsigned int mem = gs_card_mem_mib(c->fb_total_mib);

	if (mem && t->fb_mib && mem / t->fb_mib < t->instances)
		return mem / t->fb_mib;
	return t->instances;
}

unsigned int gs_card_type_instances(const struct gs_card *c, unsigned int type)
{
	const struct gs_vtype *t = vtype_of(c, type);

	return t ? holds(c, t) : 0;
}

unsigned int gs_card_wanted_vfs(const struct gs_config *cfg, const struct gs_card *c)
{
	const struct gs_card_choice *ch = gs_config_card(cfg, c->pf.str);
	unsigned int inst;

	if (ch && ch->nvf_types && c->entry)
		return ch->nvf_types;
	if (gs_config_vfs_is_set(cfg, c->pf.str) || !(inst = gs_card_type_instances(c, gs_card_type(cfg, c, 0))))
		return gs_config_vfs_for(cfg, c->pf.str);
	return inst < GS_DEFAULT_VFS ? inst : GS_DEFAULT_VFS;
}

int gs_card_mixed(const struct gs_config *cfg, const struct gs_card *c, char *why, size_t len)
{
	const struct gs_card_choice *ch = gs_config_card(cfg, c->pf.str);
	unsigned int sum = 0;

	why[0] = '\0';
	if (!ch || !ch->nvf_types)
		return 0;
	if (gs_config_vfs_is_set(cfg, c->pf.str) && gs_config_vfs_for(cfg, c->pf.str) != ch->nvf_types) {
		snprintf(why, len, "vf_types.%s lists %u types, and vfs says %u VFs: make them equal (vfs.%s=%u)", c->pf.str,
			 ch->nvf_types, gs_config_vfs_for(cfg, c->pf.str), c->pf.str, ch->nvf_types);
		return -1;
	}
	/*
	 * In mixed-size mode NVIDIA reserves each VM's GPU channels at a fixed range counted from channel 0, where the host's own
	 * clients take theirs, so with host use every VM start fails ("Failed to reserve channel using placementID", 0x51).
	 */
	for (unsigned int i = 1; i < ch->nvf_types && gs_card_host_use(cfg, c); i++) {
		int disp = gs_display_console(cfg, c), cuda = cfg->host_cuda == GS_SW_ON;

		if (ch->vf_types[i] == ch->vf_types[0])
			continue;
		snprintf(why, len, "vf_types.%s mixes sizes on a card the host uses (%s%s%s): mixed sizes reserve GPU channels in a fixed range "
			 "that the host's own programs (the desktop, CUDA) also use on this card, so VMs could not start. Use one type for the card: "
			 "remove the list (setup --vf-types %s=none removes vf_types.%s) and give the card one type (--type %s=ID, type.%s=ID), "
			 "or turn host use off (%s%s%s)", c->pf.str,
			 disp ? "host display" : "", disp && cuda ? ", " : "", cuda ? "host_cuda=on" : "", c->pf.str, c->pf.str, c->pf.str,
			 c->pf.str, disp ? "display=off" : "", disp && cuda ? "; " : "",
			 cuda ? "host_cuda=off, which turns host CUDA off on every GPU" : "");
		return -1;
	}
	if (c->ntypes && c->placeable_mib) {
		for (unsigned int i = 0; i < ch->nvf_types; i++) {
			const struct gs_vtype *t = vtype_of(c, ch->vf_types[i]);

			if (!t) {
				snprintf(why, len, "vf_types.%s names type %u, which the card's own list does not have", c->pf.str,
					 ch->vf_types[i]);
				return -1;
			}
			sum += t->fb_mib;
		}
		if (sum > c->placeable_mib) {
			snprintf(why, len, "the sizes in vf_types.%s add up to %u MiB, and the card places %u MiB: shorten the list or choose smaller types",
				 c->pf.str, sum, c->placeable_mib);
			return -1;
		}
	}
	return 1;
}

int gs_card_fits_mib(const struct gs_card *c, unsigned int mib)
{
	return (!c->placeable_mib || mib <= c->placeable_mib) && (!c->fb_total_mib || mib <= gs_card_mem_mib(c->fb_total_mib));
}

/* A type of the card's table that the card has room for (gs_card_fits_mib()). */
static int type_fits(const struct gs_card *c, const struct gs_vtype *t)
{
	return gs_card_fits_mib(c, t->fb_mib);
}

unsigned int gs_card_type(const struct gs_config *cfg, const struct gs_card *c, unsigned int vf)
{
	const struct gs_card_choice *ch = gs_config_card(cfg, c->pf.str);
	unsigned int set;

	if (ch && ch->nvf_types && c->entry && vf < ch->nvf_types)
		return ch->vf_types[vf];
	/* The card's type key, else its default. */
	set = gs_config_vgpu_type_for(cfg, c->pf.str);
	return set ? set : gs_card_default_type(cfg, c);
}

unsigned int gs_card_default_type(const struct gs_config *cfg, const struct gs_card *c)
{
	unsigned int want = gs_config_vfs_for(cfg, c->pf.str), ceiling = gs_generation_vf_ceiling(generation_of(c));
	const struct gs_vtype *all = NULL, *once = NULL;

	if (want > ceiling)
		want = ceiling;
	for (unsigned int i = 0; i < c->ntypes; i++) {
		const struct gs_vtype *t = &c->types[i];
		unsigned int n;

		if (!t->compute || !t->fb_mib || !type_fits(c, t) || !(n = holds(c, t)))
			continue;
		/* The largest type whose instances let every VF run at once; the first of equal sizes. */
		if (n >= want && (!all || t->fb_mib > all->fb_mib))
			all = t;
		if (!once || t->fb_mib < once->fb_mib)
			once = t;
	}
	return all ? all->id : once ? once->id : 0;
}

/*
 * The one capacity rule, on every generation: a count or a type the user chose never asks for more VFs than the instances the
 * card's memory holds of the type. With neither chosen the default count stays and the VFs past what the type holds get no type
 * (gs_card_vfs_cap(); status and activation name the count that fits).
 */
int gs_card_type_refusal(const struct gs_config *cfg, const struct gs_card *c, char *buf, size_t len)
{
	const struct gs_card_choice *ch = gs_config_card(cfg, c->pf.str);
	const struct gs_vtype *t;
	unsigned int want, ceiling, type, inst;
	char name[64];

	if (len)
		buf[0] = '\0';
	if (!c->entry || !len || (ch && ch->nvf_types) ||
	    (!gs_config_vfs_is_set(cfg, c->pf.str) && !gs_config_vgpu_type_for(cfg, c->pf.str)))
		return 0;
	ceiling = gs_generation_vf_ceiling(generation_of(c));
	want = gs_card_wanted_vfs(cfg, c);
	want = want < ceiling ? want : ceiling;
	type = gs_card_type(cfg, c, 0);
	if (!(t = vtype_of(c, type)) || (inst = holds(c, t)) >= want)
		return 0;
	gs_card_type_label(c, type, name, sizeof(name));
	if (inst)
		snprintf(buf, len, "%s: %s holds %u VF%s in this card's memory, fewer than the %u VFs chosen: set vfs.%s=%u, which takes effect at "
			 "the next reboot, or choose a smaller type with type.%s=ID", c->pf.str, name, inst, inst == 1 ? "" : "s", want, c->pf.str, inst,
			 c->pf.str);
	else
		snprintf(buf, len, "%s: %s (%u MiB) is larger than this card's %u MiB: choose a type of this card's table with type.%s=ID",
			 c->pf.str, name, t->fb_mib, gs_card_mem_mib(c->fb_total_mib), c->pf.str);
	return 1;
}

/* Mixed sizes: the longest prefix of the list whose sizes sum to what the card places. */
static unsigned int mixed_prefix(const struct gs_card *c, const struct gs_card_choice *ch, unsigned int n)
{
	unsigned int sum = 0, k;

	if (!c->ntypes || !c->placeable_mib)
		return n;
	for (k = 0; k < n; k++) {
		const struct gs_vtype *t = vtype_of(c, ch->vf_types[k]);

		if (!t || sum + t->fb_mib > c->placeable_mib)
			break;
		sum += t->fb_mib;
	}
	return k;
}

static unsigned int type_vfs_cap(const struct gs_config *cfg, const struct gs_card *c, unsigned int base, char *why, size_t len)
{
	const struct gs_card_choice *ch = gs_config_card(cfg, c->pf.str);
	unsigned int n = base, type, inst;

	if (why && len)
		why[0] = '\0';
	if (!c->entry)
		return n;
	if (ch && ch->nvf_types) {
		unsigned int lim = n < ch->nvf_types ? n : ch->nvf_types, k = mixed_prefix(c, ch, lim);

		if (k < lim && why && len)
			snprintf(why, len, "the sizes in vf_types.%s fit %u VFs in the %u MiB the card places", c->pf.str, k, c->placeable_mib);
		return k;
	}
	type = gs_card_type(cfg, c, 0);
	inst = gs_card_type_instances(c, type);
	if (inst && n > inst) {
		if (why && len)
			snprintf(why, len, "vGPU type %u has room for %u instances on this card's frame buffer", type, inst);
		n = inst;
	}
	return n;
}

/* The bridge window above the card (include/gs_window.h): the VFs the window cannot hold are never asked of the card. */
unsigned int gs_card_window_cap(const struct gs_card *c, unsigned int n, char *why, size_t len)
{
	if (c->window_cap_known && n > c->window_vfs_cap) {
		if (why && len)
			snprintf(why, len, "%s", c->window_cap_why[0] ? c->window_cap_why : "the bridge window above the card holds no more");
		return c->window_vfs_cap;
	}
	return n;
}

/*
 * The functions the card's VFs land on (gs_card_vf_geometry(): the PF's slot, or with ARI on the card or the port above it the
 * whole bus): the largest count up to n whose VFs all land on free functions. Only a generation that decodes ARI function numbers
 * (Blackwell) is held to it here; the others never present more than their slot holds. Unchanged while the kernel shows no VF offset.
 */
static unsigned int slot_cap(const struct gs_card *c, unsigned int n, char *why, size_t len)
{
	unsigned int k = n;

	if (!c->entry || !gs_generation_ari_decoding(c->entry->generation) || !c->sriov_offset)
		return n;
	while (k > 1 && gs_card_vf_geometry(c, k) != GS_GEOM_OK)
		k--;
	if (k < n && why && len)
		snprintf(why, len, "%u VFs do not land on free functions of the card's %s (VF offset %u, stride %u): %s", k + 1,
			 gs_card_geom_fns(c) == GS_ARI_FNS ? "bus" : "slot (neither the card nor the port above it has ARI on)", c->sriov_offset,
			 c->sriov_stride, gs_vf_geometry_text(gs_card_vf_geometry(c, k + 1)));
	return k;
}

unsigned int gs_card_vfs_cap(const struct gs_config *cfg, const struct gs_card *c, unsigned int base, char *why, size_t len)
{
	return slot_cap(c, gs_card_window_cap(c, type_vfs_cap(cfg, c, base, why, len), why, len), why, len);
}

unsigned int gs_card_vfs(const struct gs_config *cfg, const struct gs_card *c, char *why, size_t len)
{
	unsigned int gen, want, raw, n, ceiling;
	char tail[160];

	if (why && len)
		why[0] = '\0';
	if (!c->entry)
		return 0;
	gen = c->entry->generation;
	ceiling = gs_generation_vf_ceiling(gen);
	want = gs_card_wanted_vfs(cfg, c);
	/* The card's own count; a card whose TotalVFs the livepatch raises (Blackwell) is offered up to the generation ceiling. */
	raw = c->has_sriov && c->totalvfs ? c->totalvfs : c->entry->totalvfs;
	if (gs_generation_host_totalvfs_patch(gen))
		raw = gs_vf_raise(raw, ceiling);
	n = gs_vf_limit(c->entry, raw, want);
	if (n < want && why && len) {
		if (want > ceiling && !gs_generation_ari_decoding(gen))
			snprintf(why, len, "a %s card presents at most %u VFs: its VFs sit on functions 4 to 7 of the slot, as ARI decoding in the GPU does not work",
				 gs_generation_name(gen), ceiling);
		else if (want > ceiling)
			snprintf(why, len, "a %s card presents at most %u VFs", gs_generation_name(gen), ceiling);
		else
			snprintf(why, len, "the card's own TotalVFs is %u", raw);
	}
	{
		unsigned int m = gs_card_vfs_cap(cfg, c, n, tail, sizeof(tail));

		if (m < n && why && len)
			snprintf(why, len, "%s", tail);
		n = m;
	}
	return n;
}

/* "type N (3 GiB)" with the size the card's table gives, the same on every generation. */
void gs_card_type_label(const struct gs_card *c, unsigned int id, char *buf, size_t len)
{
	const struct gs_vtype *t = vtype_of(c, id);

	if (!id)
		snprintf(buf, len, "the default type (known once the GPU's memory is read)");
	else if (t && t->fb_mib % 1024 == 0)
		snprintf(buf, len, "type %u (%u GiB)", id, t->fb_mib / 1024);
	else if (t)
		snprintf(buf, len, "type %u (%u MiB)", id, t->fb_mib);
	else
		snprintf(buf, len, "type %u", id);
}

/* A type the card has room for (type_fits()) that also holds need VFs in its memory; need 0 bounds nothing. */
static int type_holds(const struct gs_card *c, const struct gs_vtype *t, unsigned int need)
{
	return type_fits(c, t) && (!need || holds(c, t) >= need);
}

int gs_card_type_offered(const struct gs_card *c, unsigned int id, unsigned int need)
{
	const struct gs_vtype *t = vtype_of(c, id);

	return !c->ntypes || (t && type_holds(c, t, need));
}

unsigned int gs_card_type_list(const struct gs_card *c, unsigned int need, char *buf, size_t len)
{
	size_t off = 0;
	unsigned int n = 0;

	if (len)
		buf[0] = '\0';
	for (unsigned int i = 0; i < c->ntypes && off + 1 < len; i++) {
		char one[64];
		int k;

		if (!type_holds(c, &c->types[i], need))
			continue;
		gs_card_type_label(c, c->types[i].id, one, sizeof(one));
		k = snprintf(buf + off, len - off, "%s%s", n ? ", " : "", one);
		if (k < 0 || (size_t)k >= len - off)
			break;
		off += (size_t)k;
		n++;
	}
	return n;
}

int gs_card_fit_line(const struct gs_config *cfg, const struct gs_card *c, char *buf, size_t len)
{
	const struct gs_vtype *chosen, *alt = NULL;
	unsigned int want, type, inst, ceiling;
	char name[64], more[240], desk[200] = "";

	if (len)
		buf[0] = '\0';
	if (!c->entry || !len)
		return 0;
	ceiling = gs_generation_vf_ceiling(generation_of(c));
	want = gs_card_wanted_vfs(cfg, c);
	want = want < ceiling ? want : ceiling;
	type = gs_card_type(cfg, c, 0);
	inst = gs_card_type_instances(c, type);
	if (!inst || inst >= want)
		return 0;
	chosen = vtype_of(c, type);
	/* The smaller type without CUDA that fits the most VMs; the larger of two that fit as many. */
	for (unsigned int i = 0; i < c->ntypes; i++) {
		const struct gs_vtype *t = &c->types[i];

		if (t->compute || t->fb_mib >= chosen->fb_mib || holds(c, t) <= inst)
			continue;
		if (!alt || holds(c, t) > holds(c, alt) || (holds(c, t) == holds(c, alt) && t->fb_mib > alt->fb_mib))
			alt = t;
	}
	gs_card_type_label(c, type, name, sizeof(name));
	if (alt) {
		char altname[64];

		gs_card_type_label(c, alt->id, altname, sizeof(altname));
		snprintf(more, sizeof(more), "To run more VMs, choose a smaller type without CUDA: set type.%s=%u for %s, which fits %u", c->pf.str,
			 alt->id, altname, holds(c, alt) < ceiling ? holds(c, alt) : ceiling);
	} else {
		snprintf(more, sizeof(more), "This card has no smaller type that fits more VMs");
	}
	/* Next to the host desktop the first VM past what memory holds fails at its channel IDs (RM status 0x51), not at its memory: the desktop's
	 * share of the channel IDs is sized for the VMs that fit (kvgpumgrChannelBoundMaxInstance), so name it with the way out. */
	if (gs_card_drives_desktop(cfg, c))
		snprintf(desk, sizeof(desk), " This card draws the host desktop, so a VM past that fails to start with channel error 0x51 (Failed to reserve channel IDs).");
	snprintf(buf, len, "This card's memory fits %u VMs of %s, fewer than the %u VFs asked for: set vfs.%s=%u. %s.%s", inst, name, want,
		 c->pf.str, inst, more, desk);
	return 1;
}

/*
 * The card the host draws its desktop on: the boot display with the desktop not switched off. The vGPU manager's channel-ID rule
 * (kvgpumgrChannelBoundMaxInstance) follows it.
 */
int gs_card_drives_desktop(const struct gs_config *cfg, const struct gs_card *c)
{
	return c->entry && gs_display_console(cfg, c) && cfg->host_desktop != GS_DESKTOP_OFF;
}

int gs_selected_drives_desktop(const char *sys, const struct gs_config *cfg)
{
	for (unsigned int i = 0; i < cfg->nbdfs; i++) {
		struct gs_card c;

		gs_card_inspect(sys, &cfg->bdfs[i], &c);
		if (c.present && gs_card_drives_desktop(cfg, &c))
			return 1;
	}
	return 0;
}

int gs_desktop_libs_wanted(const char *sys, const struct gs_config *cfg, int want_display)
{
	return cfg->host_desktop != GS_DESKTOP_OFF && want_display && gs_selected_drives_desktop(sys, cfg);
}

int gs_card_table_lacks(const struct gs_card *c, unsigned int type)
{
	return c->ntypes && !vtype_of(c, type);
}

void gs_config_with_card_vfs(const struct gs_config *cfg, const char *pf, unsigned int vfs, struct gs_config *out)
{
	struct gs_card_choice *ch = NULL;

	*out = *cfg;
	for (unsigned int i = 0; i < out->ncard; i++)
		if (strcmp(out->card[i].pf, pf) == 0)
			ch = &out->card[i];
	if (!ch && out->ncard < GS_CFG_MAX_BDFS) {
		ch = &out->card[out->ncard++];
		memset(ch, 0, sizeof(*ch));
		snprintf(ch->pf, sizeof(ch->pf), "%s", pf);
	}
	if (ch)
		ch->vfs = vfs;
}

void gs_vgpu_card_types(const struct gs_config *cfg, const struct gs_card *c, struct gs_vgpu_card *k)
{
	const struct gs_card_choice *ch;

	for (unsigned int j = 0; j < GS_VFS_MAX; j++)
		k->vf_type[j] = gs_card_type(cfg, c, j);
	k->type = k->vf_type[0];
	k->mixed = 0;
	ch = gs_config_card(cfg, c->pf.str);
	for (unsigned int j = 1; ch && ch->nvf_types && c->entry && j < ch->nvf_types; j++)
		k->mixed |= k->vf_type[j] != k->vf_type[0];
	k->cap = gs_card_vfs_cap(cfg, c, GS_VFS_MAX, k->cap_why, sizeof(k->cap_why));
	/* The card's default type comes from its table: until one is read, no VF gets a type, and the reason names the way out. */
	if (!k->type) {
		k->cap = 0;
		snprintf(k->cap_why, sizeof(k->cap_why), "its default vGPU type is not known until nvidia-smi reads its type table; set type.%s=ID",
			 c->pf.str);
	}
	if (!gs_card_unread_line(c, k->fit_unread, sizeof(k->fit_unread)))
		k->fit_unread[0] = '\0';
	/* What the driver offered this boot, with this many VFs enabled: a type that holds fewer instances than the table (or no table) says. */
	if (!k->mixed && c->held && c->held_nvf == c->numvfs && c->held_type == k->type && c->held < k->cap) {
		k->cap = c->held;
		snprintf(k->cap_why, sizeof(k->cap_why), "vGPU type %u holds %u VF%s on this card", k->type, c->held, c->held == 1 ? "" : "s");
	}
}

unsigned int gs_vgpu_card_usable(const struct gs_vgpu_card *k, unsigned int nvf)
{
	return nvf < k->cap ? nvf : k->cap;
}

int gs_vgpu_cards_plan(const struct gs_host *h, const struct gs_config *cfg, const struct gs_activate_opts *o,
		       struct gs_vgpu_card *cards, unsigned int n, int live, char *why, size_t len)
{
	why[0] = '\0';
	for (unsigned int i = 0; i < n; i++) {
		struct gs_vgpu_card *k = &cards[i];
		struct gs_card c;
		gs_card_inspect(h->sys, &k->pf, &c);
		if (!c.present || !c.entry)
			continue;
		/* The card's table and memory, read the same way on every generation; the run record also carries what the driver offered of a type (gs_card_held_store). */
		if (live)
			gs_card_types_read(h, &c);
		else
			gs_card_types_load(h, &c);
		if (gs_card_mixed(cfg, &c, why, len) < 0)
			return GS_EXIT_REFUSED;
		gs_vgpu_card_types(cfg, &c, k);
		/*
		 * Measured on Ada: switching mixed-size mode on a card whose VFs exist made every later type write fail with EIO until
		 * the mode went back, so only the boot activation switches it, before any VF has a type. Otherwise the card keeps its mode,
		 * and what activation writes and check expects follow it; the sizes of a new vf_types wait for the next boot.
		 */
		k->mode_kept = 0;
		/* A card in mixed-size mode without a list takes one type for every VF as it is, so only a card with a list is asked. */
		if (!o->boot && c.entry && k->mixed && gs_card_mixed_mode(h, &k->pf) == 0) {
			struct gs_config *eq = malloc(sizeof(*eq));

			if (!eq)
				return GS_EXIT_FAIL;
			*eq = *cfg;
			for (unsigned int j = 0; j < GS_CFG_MAX_BDFS; j++)
				if (strcmp(eq->card[j].pf, k->pf.str) == 0)
					eq->card[j].nvf_types = 0;
			gs_vgpu_card_types(eq, &c, k);
			free(eq);
			k->mode_kept = 1;
		}
	}
	return 0;
}

int gs_card_mixed_mode(const struct gs_host *h, const struct gs_addr *pf)
{
	char id[64], out[1 << 16], *line, *save = NULL;
	const char *q[] = { "nvidia-smi", "-q", "-i", id, NULL };

	snprintf(id, sizeof(id), "%08x:%02x:%02x.%x", pf->domain, pf->bus, pf->slot, pf->func);
	if (!h->capture || h->capture(q, out, sizeof(out)) != 0)
		return -1;
	for (line = strtok_r(out, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
		const char *colon;

		if (!strstr(line, "vGPU Heterogeneous Mode") || !(colon = strchr(line, ':')))
			continue;
		return strstr(colon, "Enabled") != NULL;
	}
	return 0;
}

void gs_card_sizes_text(const struct gs_config *cfg, const struct gs_card *c, unsigned int n, char *buf, size_t len)
{
	size_t off = 0;

	if (!len)
		return;
	buf[0] = '\0';
	for (unsigned int i = 0; i < n && off + 1 < len; i++) {
		unsigned int id = gs_card_type(cfg, c, i);
		const struct gs_vtype *t = vtype_of(c, id);
		char one[48];
		int k;

		if (t && t->fb_mib % 1024 == 0)
			snprintf(one, sizeof(one), "%u GiB", t->fb_mib / 1024);
		else if (t)
			snprintf(one, sizeof(one), "%u MiB", t->fb_mib);
		else
			snprintf(one, sizeof(one), "type %u", id);
		k = snprintf(buf + off, len - off, "%s%s", i ? ", " : "", one);
		if (k < 0 || (size_t)k >= len - off)
			break;
		off += (size_t)k;
	}
}

/* ---- the type table ---------------------------------------------------------------------------------------------------- */

static char *trim(char *s)
{
	size_t n;

	while (*s == ' ' || *s == '\t')
		s++;
	n = strlen(s);
	while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r'))
		s[--n] = '\0';
	return s;
}

static unsigned int count_ids(const char *s)
{
	unsigned int n = 0;

	for (;;) {
		char *e;

		while (*s == ' ')
			s++;
		if (*s < '0' || *s > '9')
			return n;
		strtoul(s, &e, 10);
		n++;
		s = e;
	}
}

static unsigned int last_id(const char *s)
{
	unsigned int v = 0;

	for (;;) {
		char *e;

		while (*s == ' ')
			s++;
		if (*s < '0' || *s > '9')
			return v;
		v = (unsigned int)strtoul(s, &e, 10);
		s = e;
	}
}

unsigned int gs_vtypes_parse(const char *text, struct gs_vtype *out, unsigned int max, unsigned int *placeable_mib)
{
	char *copy = strdup(text), *line, *save = NULL;
	unsigned int n = 0, size = 0, homo = 0, plain = 0, last_homo = 0, last_plain = 0, have_homo = 0, placeable = 0, max_inst = 0;
	struct gs_vtype *cur = NULL;

	if (placeable_mib)
		*placeable_mib = 0;
	if (!copy)
		return 0;
#define FINISH() do { \
		if (cur) { \
			unsigned int ids = have_homo ? homo : plain, last = have_homo ? last_homo : last_plain; \
			cur->instances = ids ? ids : max_inst; /* a card without placement IDs gives its count as "Max Instances" */ \
			if (ids && size && cur->fb_mib) { \
				unsigned int unit = cur->fb_mib / size; \
				cur->end_mib = (last + size) * unit; \
				if (cur->end_mib > placeable) \
					placeable = cur->end_mib; \
			} \
		} \
	} while (0)
	for (line = strtok_r(copy, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
		char *colon = strchr(line, ':'), *key, *val;

		if (!colon)
			continue;
		*colon = '\0';
		key = trim(line);
		val = trim(colon + 1);
		if (strcmp(key, "vGPU Type ID") == 0) {
			FINISH();
			cur = NULL;
			size = homo = plain = last_homo = last_plain = have_homo = max_inst = 0;
			if (n < max) {
				cur = &out[n++];
				memset(cur, 0, sizeof(*cur));
				cur->id = (unsigned int)strtoul(val, NULL, 0);
			}
		} else if (!cur) {
			continue;
		} else if (strcmp(key, "Name") == 0) {
			cur->compute = gs_vgpu_name_q(val);
		} else if (strcmp(key, "FB Memory") == 0) {
			cur->fb_mib = (unsigned int)strtoul(val, NULL, 10);
		} else if (strcmp(key, "Max Instances") == 0) {
			max_inst = (unsigned int)strtoul(val, NULL, 10);
		} else if (strcmp(key, "Placement Size") == 0) {
			size = (unsigned int)strtoul(val, NULL, 10);
		} else if (strcmp(key, "Placement IDs") == 0) {
			plain = count_ids(val);
			last_plain = last_id(val);
		} else if (strcmp(key, "Homogeneous Placement IDs") == 0) {
			have_homo = 1;
			homo = count_ids(val);
			last_homo = last_id(val);
		}
	}
	FINISH();
#undef FINISH
	free(copy);
	if (placeable_mib)
		*placeable_mib = placeable;
	return n;
}

static int record_path(const struct gs_host *h, char *p, size_t len)
{
	return h->run_dir ? gs_pathf(p, len, "%s/" GS_TYPEPLAN_NAME, h->run_dir) : -1;
}

/*
 * The kept copy of the table: beside the driver step's build record (GS_STATE_DIR in production), so it survives the reboot that
 * wipes /run: setup, install, check and status judge a card's type and count against it before this boot's activation has read
 * the table. It is valid only for the card and driver it was read for: the key line names the PF, device and subsystem IDs, the driver
 * version. Another driver or another card in that slot reads no table.
 */
static int kept_path(const struct gs_build *b, char *p, size_t len)
{
	const char *slash;

	if (!b || !b->record[0] || !(slash = strrchr(b->record, '/')))
		return -1;
	return gs_pathf(p, len, "%.*s/" GS_TYPEPLAN_NAME, (int)(slash - b->record), b->record);
}

static int kept_key(const struct gs_build *b, const struct gs_card *c, char *key, size_t len)
{
	if (!b || !b->driver_version[0] || !c->present || !c->entry)
		return -1;
	return snprintf(key, len, "%s key %04x %04x %s", c->pf.str, c->device, c->subdevice, b->driver_version) >= (int)len ? -1 : 0;
}

/*
 * Every line "address id fb_mib instances compute end_mib", one per type; a line "address placeable mib" and one "address fbtotal mib" are the
 * card's; "address unread REASON" is why nvidia-smi could not read the table or the memory (the run record only); key: the kept copy's key line.
 */
static void record_store(const char *path, const char *dir, const struct gs_card *c, const char *key)
{
	char *old = NULL, *text, *line, *save = NULL;
	size_t olen = 0, off = 0, cap;

	if (gs_read_whole(path, &old, &olen, 1 << 20))
		old = NULL;
	cap = olen + 256 + (size_t)c->ntypes * 80;
	text = malloc(cap);
	if (!text) {
		free(old);
		return;
	}
	text[0] = '\0';
	/* The lines of the other cards stay. */
	for (line = old ? strtok_r(old, "\n", &save) : NULL; line; line = strtok_r(NULL, "\n", &save))
		if (strncmp(line, c->pf.str, strlen(c->pf.str)) != 0 || line[strlen(c->pf.str)] != ' ')
			off += (size_t)snprintf(text + off, cap - off, "%s\n", line);
	if (c->ntypes) {
		if (key)
			off += (size_t)snprintf(text + off, cap - off, "%s\n", key);
		off += (size_t)snprintf(text + off, cap - off, "%s placeable %u\n", c->pf.str, c->placeable_mib);
		off += (size_t)snprintf(text + off, cap - off, "%s fbtotal %u\n", c->pf.str, c->fb_total_mib);
		for (unsigned int i = 0; i < c->ntypes; i++)
			off += (size_t)snprintf(text + off, cap - off, "%s %u %u %u %d %u\n", c->pf.str, c->types[i].id,
						c->types[i].fb_mib, c->types[i].instances, c->types[i].compute, c->types[i].end_mib);
	}
	if (c->mem_unread[0] && !key)
		off += (size_t)snprintf(text + off, cap - off, "%s unread %s\n", c->pf.str, c->mem_unread);
	if (gs_mkdir_p(dir, 0755) == 0)
		gs_write_file_atomic(path, text, off, 0644);
	free(text);
	free(old);
}

static void record_write(const struct gs_host *h, const struct gs_card *c)
{
	char p[GS_PATH_MAX], key[160];
	struct gs_build bb;
	const struct gs_build *b;

	if (!record_path(h, p, sizeof(p)))
		record_store(p, h->run_dir, c, NULL);
	b = gs_build_judged(h->build, gs_is_live_root(h->sys), &bb);
	if (kept_path(b, p, sizeof(p)) == 0 && kept_key(b, c, key, sizeof(key)) == 0) {
		char dir[GS_PATH_MAX];

		snprintf(dir, sizeof(dir), "%.*s", (int)(strrchr(p, '/') - p), p);
		record_store(p, dir, c, key);
	}
}

void gs_card_unread_reason(struct gs_card *c, const char *out, int rc)
{
	size_t n = strcspn(out, "\n");

	if (n)
		snprintf(c->mem_unread, sizeof(c->mem_unread), "%.*s", (int)(n < sizeof(c->mem_unread) - 1 ? n : sizeof(c->mem_unread) - 1), out);
	else
		snprintf(c->mem_unread, sizeof(c->mem_unread), "it %s", rc < 0 ? "did not run" : "exited with an error and printed nothing");
}

unsigned int gs_card_types_read(const struct gs_host *h, struct gs_card *c)
{
	char out[1 << 17], id[64], p[GS_PATH_MAX], cur[32];
	const char *argv[] = { "nvidia-smi", "vgpu", "-c", "-v", "-i", id, NULL };
	int rc;

	/* With a typed VF the live list is partial (only what is still creatable): keep what an earlier read of this boot recorded. */
	if (gs_vf_typed(h->sys, &c->pf, 0, cur, sizeof(cur)) >= 0)
		return gs_card_types_load(h, c);
	c->ntypes = 0;
	c->placeable_mib = 0;
	c->mem_unread[0] = '\0';
	if (!h->capture)
		return 0;
	snprintf(id, sizeof(id), "%08x:%02x:%02x.%x", c->pf.domain, c->pf.bus, c->pf.slot, c->pf.func);
	if ((rc = h->capture(argv, out, sizeof(out))) != 0) {
		/* Kept for this boot, so that check, status and setup say why no type size was checked. */
		gs_card_unread_reason(c, out, rc);
		if (!record_path(h, p, sizeof(p)))
			record_store(p, h->run_dir, c, NULL);
		return gs_card_types_load(h, c);
	}
	c->ntypes = gs_vtypes_parse(out, c->types, GS_VTYPES_MAX, &c->placeable_mib);
	c->fb_total_mib = 0;
	{
		const char *mem[] = { "nvidia-smi", "-i", id, "--query-gpu=memory.total", "--format=csv,noheader,nounits", NULL };
		char text[256];

		if ((rc = h->capture(mem, text, sizeof(text))) == 0)
			c->fb_total_mib = (unsigned int)strtoul(text, NULL, 10);
		else
			gs_card_unread_reason(c, text, rc);
	}
	/* The card places no more than its own memory, whatever card's grid the table lists (on Ada and Ampere the workstation card's). */
	if (c->fb_total_mib && (!c->placeable_mib || c->placeable_mib > c->fb_total_mib))
		c->placeable_mib = c->fb_total_mib;
	if (!c->ntypes)
		return gs_card_types_load(h, c);
	record_write(h, c);
	return c->ntypes;
}

/* The table of c in the file at p. With key, only a file that holds that exact key line counts: the kept copy of another card or driver reads nothing. */
static unsigned int table_parse_file(const char *p, struct gs_card *c, const char *key)
{
	char *data, *line, *save = NULL;
	size_t len, pl = strlen(c->pf.str);
	int keyed = key == NULL;

	c->ntypes = 0;
	c->placeable_mib = 0;
	c->fb_total_mib = 0;
	c->mem_unread[0] = '\0';
	if (gs_read_whole(p, &data, &len, 1 << 20))
		return 0;
	for (line = strtok_r(data, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
		unsigned int id, fb, inst, end;
		int comp;

		if (strncmp(line, c->pf.str, pl) != 0 || line[pl] != ' ')
			continue;
		if (key && strcmp(line, key) == 0)
			keyed = 1;
		else if (sscanf(line + pl + 1, "held %u %u %u", &c->held_type, &c->held, &c->held_nvf) == 3)
			;
		else if (sscanf(line + pl + 1, "placeable %u", &id) == 1)
			c->placeable_mib = id;
		else if (sscanf(line + pl + 1, "fbtotal %u", &id) == 1)
			c->fb_total_mib = id;
		else if (!key && strncmp(line + pl + 1, "unread ", 7) == 0)
			snprintf(c->mem_unread, sizeof(c->mem_unread), "%s", line + pl + 8);
		else if (sscanf(line + pl + 1, "%u %u %u %d %u", &id, &fb, &inst, &comp, &end) == 5 && c->ntypes < GS_VTYPES_MAX)
			c->types[c->ntypes++] = (struct gs_vtype){ id, fb, inst, comp, end };
	}
	free(data);
	if (!keyed) {
		c->ntypes = 0;
		c->placeable_mib = 0;
		c->fb_total_mib = 0;
	}
	return c->ntypes;
}

unsigned int gs_card_types_kept(const struct gs_build *b, struct gs_card *c)
{
	char p[GS_PATH_MAX], key[160];

	c->ntypes = 0;
	c->placeable_mib = 0;
	if (kept_path(b, p, sizeof(p)) || kept_key(b, c, key, sizeof(key)))
		return 0;
	return table_parse_file(p, c, key);
}

unsigned int gs_card_types_load(const struct gs_host *h, struct gs_card *c)
{
	char p[GS_PATH_MAX], unread[sizeof(c->mem_unread)] = "";
	struct gs_build bb;

	if (!record_path(h, p, sizeof(p)) && table_parse_file(p, c, NULL))
		return c->ntypes;
	memcpy(unread, c->mem_unread, sizeof(unread));
	/* This boot has no table (activation has not run, or nvidia-smi failed): the table of the last boot for this card and driver. */
	gs_card_types_kept(gs_build_judged(h->build, gs_is_live_root(h->sys), &bb), c);
	memcpy(c->mem_unread, unread, sizeof(unread));
	return c->ntypes;
}

int gs_card_unread_line(const struct gs_card *c, char *buf, size_t len)
{
	if (c->ntypes && c->fb_total_mib)
		return 0;
	if (c->mem_unread[0])
		snprintf(buf, len, "could not read the GPU's memory with nvidia-smi: %s; type sizes were not checked", c->mem_unread);
	else
		snprintf(buf, len, "the GPU's memory was not read this boot (activation reads it with nvidia-smi); type sizes were not checked");
	return 1;
}

void gs_card_held_store(const struct gs_host *h, const struct gs_card *c, unsigned int type, unsigned int held)
{
	char p[GS_PATH_MAX], *old = NULL, *text, *line, *save = NULL;
	size_t olen = 0, off = 0, pl = strlen(c->pf.str);

	if (record_path(h, p, sizeof(p)))
		return;
	if (gs_read_whole(p, &old, &olen, 1 << 20))
		old = NULL;
	if (!(text = malloc(olen + 128))) {
		free(old);
		return;
	}
	text[0] = '\0';
	for (line = old ? strtok_r(old, "\n", &save) : NULL; line; line = strtok_r(NULL, "\n", &save))
		if (strncmp(line, c->pf.str, pl) != 0 || strncmp(line + pl, " held ", 6) != 0)
			off += (size_t)snprintf(text + off, olen + 128 - off, "%s\n", line);
	off += (size_t)snprintf(text + off, olen + 128 - off, "%s held %u %u %u\n", c->pf.str, type, held, c->numvfs);
	if (gs_mkdir_p(h->run_dir, 0755) == 0)
		gs_write_file_atomic(p, text, off, 0644);
	free(text);
	free(old);
}
