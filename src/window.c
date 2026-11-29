// SPDX-License-Identifier: MIT
/*
 * The bridge-window rule (include/gs_window.h): how much address space the bus below a card's bridge asks for, and how many
 * VFs fit the window the bridge has. Everything is read from the card and its bridge at run time.
 *
 * The need follows Linux v6.18, drivers/pci/setup-bus.c pbus_size_mem() with a realloc list (pci=realloc, or a bridge the
 * kernel reallocates): every BAR of the bus is sized by its alignment, the SR-IOV BARs and the expansion ROMs are "optional"
 * (pci_resource_is_optional) and are added after the alignment of the fixed BARs is settled (size1 = ALIGN(size +
 * children_add_size, add_align)). An SR-IOV BAR is aligned to its per-VF size (drivers/pci/iov.c pci_sriov_resource_alignment)
 * and is sized per-VF size times the VFs it is told to carry (iov.c sriov_init: resource_size * total). The kernel sizes a
 * bridge window to a multiple of 1 MiB at least. The relaxed-alignment fallback of v6.18 (pbus_upstream_space_available) is
 * not modeled: it can only make the kernel ask for less.
 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "gs_lifecycle.h"
#include "gs_window.h"

unsigned long long gs_win_align_up(unsigned long long x, unsigned long long a)
{
	unsigned long long r;

	if (!a)
		return x;
	r = x % a;
	return r ? x + (a - r) : x;
}

static unsigned long long umax(unsigned long long a, unsigned long long b)
{
	return a > b ? a : b;
}

/* calculate_mem_align(): the alignment of the window, given how much of each power-of-two alignment the bus holds. */
static unsigned long long mem_align(const unsigned long long *aligns, int max_order)
{
	unsigned long long align = 0, min_align = 0;

	for (int order = 0; order <= max_order; order++) {
		unsigned long long align1 = 1ull << (order + 20);

		if (!align)
			min_align = align1;
		else if (gs_win_align_up(align + min_align, min_align) < align1)
			min_align = align1 >> 1;
		align += aligns[order];
	}
	return min_align;
}

unsigned long long gs_win_need(const struct gs_win_bus *b, unsigned int count, int prefetch)
{
	unsigned long long aligns[28] = { 0 }, size = 0, add = 0, add_align = 0, min_align, size0;
	int max_order = 0, any = 0;

	prefetch = prefetch ? 1 : 0;
	for (unsigned int i = 0; i < b->nfixed; i++) {
		const struct gs_win_res *r = &b->fixed[i];
		unsigned long long align = r->align ? r->align : r->size;
		int order;

		if ((r->prefetch ? 1 : 0) != prefetch || !r->size)
			continue;
		order = __builtin_ctzll(align) - 20;
		if (order < 0)
			order = 0;
		if (order >= 28)
			continue; /* the kernel disables a BAR with such an alignment */
		size += umax(r->size, align);
		if (r->size <= align)
			aligns[order] += align;
		if (order > max_order)
			max_order = order;
		any = 1;
	}
	for (unsigned int i = 0; i < b->nopt; i++) {
		const struct gs_win_res *r = &b->optional[i];

		if ((r->prefetch ? 1 : 0) != prefetch || !r->size)
			continue;
		add += r->size;
		add_align = umax(add_align, r->align ? r->align : r->size);
	}
	for (unsigned int j = 0; j < GS_WIN_VF_BARS; j++) {
		const struct gs_win_vfbar *v = &b->vf[j];

		if (!v->present || (v->prefetch ? 1 : 0) != prefetch || !v->size || !count)
			continue;
		add += v->size * count;
		add_align = umax(add_align, v->size);
	}
	if (!any && !add)
		return 0;
	min_align = umax(mem_align(aligns, max_order), GS_WIN_MIB);
	size0 = gs_win_align_up(size, min_align);
	if (!add)
		return size0;
	return gs_win_align_up(size + add, umax(min_align, add_align));
}

/* The resources of one window kind of a bus, as the kernel places them: a BAR by its size, an SR-IOV BAR (count VFs) by its per-VF size. */
struct item {
	unsigned long long size, align;
};
#define ITEMS_MAX (2 * GS_WIN_FIXED_MAX + GS_WIN_VF_BARS)

static unsigned int items_of(const struct gs_win_bus *b, unsigned int count, int prefetch, struct item *it)
{
	unsigned int n = 0;

	prefetch = prefetch ? 1 : 0;
	for (unsigned int i = 0; i < b->nfixed; i++)
		if ((b->fixed[i].prefetch ? 1 : 0) == prefetch && b->fixed[i].size) {
			it[n].size = b->fixed[i].size;
			it[n++].align = b->fixed[i].align ? b->fixed[i].align : b->fixed[i].size;
		}
	for (unsigned int i = 0; i < b->nopt; i++)
		if ((b->optional[i].prefetch ? 1 : 0) == prefetch && b->optional[i].size) {
			it[n].size = b->optional[i].size;
			it[n++].align = b->optional[i].align ? b->optional[i].align : b->optional[i].size;
		}
	for (unsigned int j = 0; j < GS_WIN_VF_BARS; j++)
		if (b->vf[j].present && (b->vf[j].prefetch ? 1 : 0) == prefetch && b->vf[j].size && count) {
			it[n].size = b->vf[j].size * count;
			it[n++].align = b->vf[j].size;
		}
	return n;
}

/*
 * Largest alignment first, each at the lowest address of the window that is aligned for it and free (the order in which
 * __assign_resources_sorted() hands resources to pci_bus_alloc_resource(), which searches the window from the bottom): 1 when
 * all of them are placed in [start, limit) (limit 0: no end), *top the end of the highest.
 */
static int place_items(struct item *it, unsigned int n, unsigned long long start, unsigned long long limit, unsigned long long *top)
{
	struct { unsigned long long lo, hi; } placed[ITEMS_MAX];
	unsigned int np = 0;

	*top = start;
	for (unsigned int i = 1; i < n; i++) { /* insertion sort, largest alignment (then size) first */
		struct item x = it[i];
		unsigned int j = i;

		while (j > 0 && (it[j - 1].align < x.align || (it[j - 1].align == x.align && it[j - 1].size < x.size))) {
			it[j] = it[j - 1];
			j--;
		}
		it[j] = x;
	}
	for (unsigned int i = 0; i < n; i++) {
		unsigned long long a = gs_win_align_up(start, it[i].align);
		int moved;

		do {
			moved = 0;
			for (unsigned int p = 0; p < np; p++)
				if (a < placed[p].hi && a + it[i].size > placed[p].lo) {
					a = gs_win_align_up(placed[p].hi, it[i].align);
					moved = 1;
				}
		} while (moved);
		if (limit && (a + it[i].size > limit || a + it[i].size < a))
			return 0;
		placed[np].lo = a;
		placed[np++].hi = a + it[i].size;
		if (a + it[i].size > *top)
			*top = a + it[i].size;
	}
	return 1;
}

unsigned long long gs_win_extent(const struct gs_win_bus *bus, unsigned int count, int prefetch)
{
	struct item it[ITEMS_MAX];
	unsigned int n = items_of(bus, count, prefetch, it);
	unsigned long long top;

	if (!n)
		return 0;
	place_items(it, n, 0, 0, &top);
	return gs_win_align_up(top, GS_WIN_MIB);
}

int gs_win_place(const struct gs_win_bus *bus, unsigned int count, int prefetch, unsigned long long start, unsigned long long size)
{
	struct item it[ITEMS_MAX];
	unsigned int n = items_of(bus, count, prefetch, it);
	unsigned long long top;

	return !n || (size && place_items(it, n, start, start + size, &top));
}

enum gs_win_verdict gs_win_verdict(const struct gs_win_bus *bus, unsigned int count, const struct gs_win_have *have, int may_grow)
{
	const unsigned long long size[2] = { have->np, have->pref }, start[2] = { have->np_start, have->pref_start },
				 room[2] = { have->room_np, have->room_pref };
	const int ok[2] = { have->np_ok, have->pref_ok }, room_ok[2] = { have->room_np_ok, have->room_pref_ok };
	unsigned long long ext[2];
	int placed = 1, unknown = 0;

	for (int k = 0; k < 2; k++) {
		ext[k] = gs_win_extent(bus, count, k);
		if (ext[k] && !ok[k])
			return GS_WIN_NO_WINDOW;
		placed &= gs_win_place(bus, count, k, start[k], size[k]);
	}
	if (placed)
		return GS_WIN_FITS;
	if (!may_grow)
		return GS_WIN_SHORT;
	for (int k = 0; k < 2; k++) {
		/* The window is made again on a rescan of an emptied bus, so a window that is large enough but misplaced costs no room. */
		unsigned long long gap = ext[k] > size[k] ? ext[k] - size[k] : 0;

		if (!gap || gs_win_place(bus, count, k, start[k], size[k]))
			continue;
		if (!room_ok[k])
			unknown = 1;
		else if (gap > room[k])
			return GS_WIN_SHORT;
	}
	return unknown ? GS_WIN_GROW_UNKNOWN : GS_WIN_GROWS;
}

unsigned int gs_win_max_vfs(const struct gs_win_bus *bus, const struct gs_win_have *have, unsigned int ceiling, int may_grow,
			    int *certain)
{
	*certain = 1;
	if (bus->vf_unknown) {
		*certain = 0;
		return ceiling;
	}
	for (unsigned int n = ceiling; n > 0; n--) {
		enum gs_win_verdict v = gs_win_verdict(bus, n, have, may_grow);

		if (v == GS_WIN_FITS || v == GS_WIN_GROWS)
			return n;
		if (v == GS_WIN_GROW_UNKNOWN) {
			*certain = 0;
			return n;
		}
		if (v == GS_WIN_NO_WINDOW) {
			*certain = 0;
			return ceiling;
		}
	}
	return 0;
}

/* ---- config space ----------------------------------------------------------- */

static unsigned int le16(const unsigned char *p)
{
	return (unsigned int)p[0] | (unsigned int)p[1] << 8;
}

static unsigned int le32(const unsigned char *p)
{
	return le16(p) | le16(p + 2) << 16;
}

void gs_win_parse_config(const unsigned char *cfg, size_t n, unsigned int hidden, struct gs_win_sriov *out)
{
	unsigned int pos = 0x100, guard = 0;

	memset(out, 0, sizeof(*out));
	while (n > 0 && guard++ < 96 && pos >= 0x100 && pos + 4 <= n) {
		unsigned int hdr = le32(cfg + pos);

		if (hdr == 0 || hdr == 0xffffffffu)
			break;
		if ((hdr & 0xffff) == 0x10 && pos + 0x38 <= n) { /* SR-IOV */
			out->found = 1;
			out->pos = pos;
			out->ctrl = le16(cfg + pos + 0x08);
			out->total_vfs = le16(cfg + pos + 0x0e);
			for (unsigned int i = 0; i < GS_WIN_VF_BARS && pos + 0x24 + 4 * i + 4 <= n; i++)
				out->bar_reg[i] = le32(cfg + pos + 0x24 + 4 * i);
		} else if ((hdr & 0xffff) == 0x24 && pos + 12 <= n) { /* VF Resizable BAR */
			unsigned int nbars = (le32(cfg + pos + 8) >> 5) & 7;

			for (unsigned int i = 0; i < nbars && i < GS_WIN_VF_BARS && pos + 12 + 8 * i <= n; i++) {
				unsigned int ctl = le32(cfg + pos + 8 + 8 * i), idx = ctl & 7, sz = (ctl >> 8) & 0x3f;

				if (idx < GS_WIN_VF_BARS && sz + 20 < 63) {
					out->rebar_has[idx] = 1;
					out->rebar_size[idx] = 1ull << (sz + 20);
				}
			}
		}
		pos = (hdr >> 20) & 0xffc;
	}
	/*
	 * Ada and Ampere cards unlink their SR-IOV capability from the chain until the livepatch shows it: the capability is still there,
	 * at the offset the device table gives. The header must say SR-IOV; the sizes in it are the card's own.
	 */
	if (!out->found && hidden >= 0x100 && hidden + 0x38 <= n && (le32(cfg + hidden) & 0xffff) == 0x10) {
		out->found = 1;
		out->pos = hidden;
		out->ctrl = le16(cfg + hidden + 0x08);
		out->total_vfs = le16(cfg + hidden + 0x0e);
		for (unsigned int i = 0; i < GS_WIN_VF_BARS; i++)
			out->bar_reg[i] = le32(cfg + hidden + 0x24 + 4 * i);
	}
}

unsigned long long gs_win_size_from_mask(unsigned int lo, unsigned int hi, int *is64, int *prefetch)
{
	unsigned long long m;

	*is64 = *prefetch = 0;
	if (lo & 1) /* an I/O BAR: a VF has none */
		return 0;
	*is64 = ((lo >> 1) & 3) == 2;
	*prefetch = (lo >> 3) & 1;
	m = (unsigned long long)(lo & ~0xfu);
	if (*is64)
		m |= (unsigned long long)hi << 32;
	/* pci_size(): the lowest set bit of the bits the BAR holds */
	return m & (~m + 1);
}

int gs_win_probe_vf_bar(const char *config, unsigned int reg, struct gs_vf_bar_probe *out)
{
	unsigned int orig_lo, orig_hi = 0, lo, hi = 0, check;
	int fd, rc = 0, is64;

	memset(out, 0, sizeof(*out));
	fd = open(config, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	if (pread(fd, &orig_lo, 4, reg) != 4) {
		rc = -EIO;
		goto out;
	}
	is64 = (orig_lo & 1) == 0 && ((orig_lo >> 1) & 3) == 2;
	if (is64 && pread(fd, &orig_hi, 4, reg + 4) != 4) {
		rc = -EIO;
		goto out;
	}
	check = 0xffffffffu;
	if (pwrite(fd, &check, 4, reg) != 4 || (is64 && pwrite(fd, &check, 4, reg + 4) != 4)) {
		rc = -errno ? -errno : -EIO;
		/* a half-done write: put back what was read */
		(void)!pwrite(fd, &orig_lo, 4, reg);
		goto out;
	}
	if (pread(fd, &lo, 4, reg) != 4 || (is64 && pread(fd, &hi, 4, reg + 4) != 4))
		rc = -EIO;
	/* Always put the registers back, then check that they read as they did. */
	if (pwrite(fd, &orig_lo, 4, reg) != 4 || (is64 && pwrite(fd, &orig_hi, 4, reg + 4) != 4))
		rc = -EIO;
	if (!rc && (pread(fd, &check, 4, reg) != 4 || check != orig_lo))
		rc = -EIO;
	if (!rc && is64 && (pread(fd, &check, 4, reg + 4) != 4 || check != orig_hi))
		rc = -EIO;
	if (!rc)
		out->size = gs_win_size_from_mask(lo, hi, &out->is64, &out->prefetch);
out:
	close(fd);
	return rc;
}

/* ---- the card's bus --------------------------------------------------------- */

struct row {
	unsigned long long start, end, flags;
};

/* The rows of <dir>/resource (at most max): how many were read. */
static unsigned int read_rows(const char *dir, struct row *rows, unsigned int max)
{
	char p[GS_PATH_MAX], *data, *line, *save = NULL;
	size_t len;
	unsigned int n = 0;

	if (gs_pathf(p, sizeof(p), "%s/resource", dir) || gs_read_whole(p, &data, &len, 1 << 14))
		return 0;
	for (line = strtok_r(data, "\n", &save); line && n < max; line = strtok_r(NULL, "\n", &save)) {
		if (sscanf(line, "%llx %llx %llx", &rows[n].start, &rows[n].end, &rows[n].flags) != 3)
			break;
		n++;
	}
	free(data);
	return n;
}

static int row_used(const struct row *r)
{
	return (r->start || r->end) && r->end >= r->start && r->flags;
}

static void add_fixed(struct gs_win_bus *b, unsigned long long size, int prefetch, unsigned long long align)
{
	if (b->nfixed < GS_WIN_FIXED_MAX && size) {
		b->fixed[b->nfixed].size = size;
		b->fixed[b->nfixed].align = align;
		b->fixed[b->nfixed].prefetch = prefetch;
		b->nfixed++;
	}
}

/* One function of the card's bus: its BARs (rows 0-5) and its ROM (row 6); a bridge: its two memory windows. */
static void add_function(const char *sys, const struct gs_fn *fn, struct gs_win_bus *b)
{
	char dir[GS_PATH_MAX];
	struct row rows[13];
	unsigned int n;

	if (fn->is_vf || gs_pathf(dir, sizeof(dir), "%s/bus/pci/devices/%s", sys, fn->bdf.str))
		return;
	if ((fn->class_code >> 8) == 0x0604) {
		unsigned long long io, mem, pref;
		int hm, hp;

		if (gs_bridge_windows(dir, &io, &mem, &pref, &hm, &hp) == 0) {
			add_fixed(b, mem, 0, GS_WIN_MIB);
			add_fixed(b, pref, 1, GS_WIN_MIB);
		}
		return;
	}
	n = read_rows(dir, rows, 13);
	for (unsigned int i = 0; i < n && i <= 6; i++) {
		unsigned long long size;

		if (!row_used(&rows[i]) || !(rows[i].flags & 0x200ull))
			continue;
		size = rows[i].end - rows[i].start + 1;
		if (i == 6 && b->nopt < GS_WIN_FIXED_MAX) {
			b->optional[b->nopt].size = size;
			b->optional[b->nopt].align = size;
			b->optional[b->nopt].prefetch = (rows[i].flags & 0x2000ull) != 0;
			b->nopt++;
		} else if (i < 6) {
			add_fixed(b, size, (rows[i].flags & 0x2000ull) != 0, size);
		}
	}
}

static int pow2(unsigned long long v)
{
	return v && !(v & (v - 1));
}

static int g_probe_allowed;
static int (*g_probe_hook)(const char *, unsigned int, struct gs_vf_bar_probe *);

void gs_win_probe_allow(int allow)
{
	g_probe_allowed = allow;
}

void gs_win_probe_hook(int (*hook)(const char *, unsigned int, struct gs_vf_bar_probe *))
{
	g_probe_hook = hook;
}

/* Where the bridge's two memory windows begin: the first used row of <dir>/resource of each kind. */
static void window_starts(const char *dir, struct gs_win_have *have)
{
	struct row rows[16];
	unsigned int n = read_rows(dir, rows, 16);
	int got_np = 0, got_pref = 0;

	for (unsigned int i = 0; i < n; i++) {
		if (!row_used(&rows[i]) || (rows[i].flags & 0x100ull) || !(rows[i].flags & 0x200ull))
			continue;
		if (rows[i].flags & 0x2000ull) {
			if (!got_pref)
				have->pref_start = rows[i].start;
			got_pref = 1;
		} else {
			if (!got_np)
				have->np_start = rows[i].start;
			got_np = 1;
		}
	}
}

void gs_win_read(const char *sys, const struct gs_card *c, int probe, struct gs_win_read *r)
{
	char dir[GS_PATH_MAX], cfgpath[GS_PATH_MAX];
	unsigned char cfg[4096];
	struct gs_win_sriov sr;
	struct row rows[13];
	unsigned int nrows = 0, skip_next = 0;
	unsigned long long io, mem, pref;
	int hm, hp, can_probe;
	ssize_t n = 0;
	int fd;

	memset(r, 0, sizeof(*r));
	if (!c->present)
		return;
	if (gs_pathf(dir, sizeof(dir), "%s/bus/pci/devices/%s", sys, c->pf.str) || gs_pathf(cfgpath, sizeof(cfgpath), "%s/config", dir))
		return;
	/* the bus: the PF, then the other functions, VFs excluded */
	{
		struct gs_fn pf;

		memset(&pf, 0, sizeof(pf));
		pf.bdf = c->pf;
		pf.class_code = c->class_code;
		add_function(sys, &pf, &r->bus);
		for (unsigned int i = 0; i < c->nfns; i++)
			add_function(sys, &c->fns[i], &r->bus);
		for (unsigned int i = 0; i < c->nothers; i++)
			add_function(sys, &c->others[i], &r->bus);
	}
	/* the window above: the bridge's own windows, and the room above them */
	if (c->bridge_dir[0] && c->bridge_is_pci && gs_bridge_windows(c->bridge_dir, &io, &mem, &pref, &hm, &hp) == 0) {
		unsigned long long room;

		r->have.read_ok = 1;
		r->have.np = hm ? mem : 0;
		r->have.pref = hp ? pref : 0;
		window_starts(c->bridge_dir, &r->have);
		r->have.np_ok = hm;
		r->have.pref_ok = hp;
		if (gs_growth_room(sys, c->bridge_dir, 0, &room) == 0) {
			r->have.room_np = room;
			r->have.room_np_ok = 1;
		}
		if (gs_growth_room(sys, c->bridge_dir, 1, &room) == 0) {
			r->have.room_pref = room;
			r->have.room_pref_ok = 1;
		}
	}
	/* the SR-IOV capability */
	fd = open(cfgpath, O_RDONLY | O_CLOEXEC);
	if (fd >= 0) {
		n = pread(fd, cfg, sizeof(cfg), 0);
		close(fd);
	}
	gs_win_parse_config(cfg, n > 0 ? (size_t)n : 0, c->entry ? c->entry->sriov_pos : 0, &sr);
	r->config_ok = sr.found;
	r->hw_total = sr.found ? sr.total_vfs : 0;
	r->vf_enabled = sr.found && (sr.ctrl & 1);
	nrows = read_rows(dir, rows, 13);
	can_probe = probe && g_probe_allowed && sr.found && !r->vf_enabled && c->numvfs == 0;

	for (unsigned int i = 0; i < GS_WIN_VF_BARS; i++) {
		struct gs_win_vfbar *v = &r->bus.vf[i];
		const struct row *row = nrows > 7 + i ? &rows[7 + i] : NULL;
		int assigned = row && row_used(row);

		if (skip_next) { /* the upper half of the 64-bit BAR before it */
			skip_next = 0;
			continue;
		}
		if (sr.found && sr.rebar_has[i]) {
			v->present = 1;
			v->size = sr.rebar_size[i];
			v->prefetch = (sr.bar_reg[i] >> 3) & 1;
			v->is64 = ((sr.bar_reg[i] >> 1) & 3) == 2;
			v->source = "the VF Resizable BAR capability";
		} else if (assigned && r->hw_total) {
			unsigned long long len = row->end - row->start + 1;

			if (len % r->hw_total || !pow2(len / r->hw_total)) {
				r->bus.vf_unknown++;
				r->why = "an assigned VF BAR does not divide into the VFs of the TotalVFs register";
				continue;
			}
			v->present = 1;
			v->size = len / r->hw_total;
			v->prefetch = (row->flags & 0x2000ull) != 0;
			v->is64 = (row->flags & 0x100000ull) != 0;
			v->source = "the assigned VF BAR row of the resource file, divided by TotalVFs";
		} else if (assigned) {
			r->bus.vf_unknown++;
			r->why = "the card's config space was not readable (it needs a read as root), so the VF BAR sizes are not known";
			continue;
		} else if (can_probe) {
			struct gs_vf_bar_probe pr;
			int rc = g_probe_hook ? g_probe_hook(cfgpath, sr.pos + 0x24 + 4 * i, &pr) :
						   gs_win_probe_vf_bar(cfgpath, sr.pos + 0x24 + 4 * i, &pr);

			if (rc) {
				r->bus.vf_unknown++;
				r->why = "the VF BAR sizing read failed";
				continue;
			}
			if (!pr.size)
				continue; /* not implemented */
			v->present = 1;
			v->size = pr.size;
			v->prefetch = pr.prefetch;
			v->is64 = pr.is64;
			v->source = "the BAR sizing read";
			r->probed = 1;
		} else {
			/* Which VF BARs exist is not known; one unknown is enough to say so. */
			if (!r->bus.vf_unknown)
				r->why = !sr.found ? "the card's config space was not readable (it needs a read as root), so the VF BAR sizes are not known" :
				         r->vf_enabled ? "VFs are enabled, so the VF BARs cannot be sized" :
				         "the VF BARs are not assigned and the card has no VF Resizable BAR capability, so their size is read only by activation";
			r->bus.vf_unknown = 1;
			break;
		}
		if (v->is64)
			skip_next = 1;
	}
}

/* ---- the card's cap ----------------------------------------------------------- */

static void fmt_size(char *buf, size_t len, unsigned long long bytes)
{
	if (bytes >= GS_WIN_MIB)
		snprintf(buf, len, "%llu MiB", (bytes + GS_WIN_MIB - 1) / GS_WIN_MIB);
	else
		snprintf(buf, len, "%llu KiB", (bytes + 1023) / 1024);
}

/*
 * The count a rescan measured. When the room above a card's bridge is unreadable (a root port) the cap cannot be known before the
 * rescan; after a rescan that came up short the activation keeps what it measured, keyed by the card and the windows the bridge had
 * before it (the firmware's, which a reboot brings back). A later plan on the same windows takes it as a cap; other windows (a BIOS
 * change, pci=realloc) make the line stale and it is ignored.
 */
static int fit_path(const char *sys, char *out, size_t len)
{
	if (!sys || !sys[0] || strcmp(sys, "/sys") == 0)
		return gs_pathf(out, len, "%s/" GS_WINDOW_FIT_NAME, GS_STATE_DIR);
	return gs_pathf(out, len, "%s/state/" GS_WINDOW_FIT_NAME, sys);
}

void gs_win_remember_fit(const char *sys, const struct gs_addr *pf, unsigned long long np, unsigned long long pref, unsigned int fits)
{
	char p[GS_PATH_MAX], *old = NULL, *text, *line, *save = NULL, dir[GS_PATH_MAX], *slash;
	size_t olen = 0, off = 0, cap;

	if (fit_path(sys, p, sizeof(p)))
		return;
	gs_copy(dir, sizeof(dir), p);
	slash = strrchr(dir, '/');
	if (slash)
		*slash = '\0';
	if (gs_mkdir_p(dir, 0755))
		return;
	if (gs_read_whole(p, &old, &olen, 1 << 16))
		old = NULL;
	cap = olen + 128;
	text = malloc(cap);
	if (!text) {
		free(old);
		return;
	}
	text[0] = '\0';
	for (line = old ? strtok_r(old, "\n", &save) : NULL; line; line = strtok_r(NULL, "\n", &save))
		if (strncmp(line, pf->str, strlen(pf->str)) != 0 || line[strlen(pf->str)] != ' ')
			off += (size_t)snprintf(text + off, cap - off, "%s\n", line);
	off += (size_t)snprintf(text + off, cap - off, "%s %llu %llu %u\n", pf->str, np, pref, fits);
	gs_write_file_atomic(p, text, off, 0644);
	free(text);
	free(old);
}

/* The remembered count of pf when the bridge's windows are the ones it was measured on; -1 when there is none. */
static int recall_fit(const char *sys, const struct gs_addr *pf, unsigned long long np, unsigned long long pref)
{
	char p[GS_PATH_MAX], *data, *line, *save = NULL;
	size_t len;
	int found = -1;

	if (fit_path(sys, p, sizeof(p)) || gs_read_whole(p, &data, &len, 1 << 16))
		return -1;
	for (line = strtok_r(data, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
		char bdf[GS_BDF_STR_SIZE];
		unsigned long long n, r;
		unsigned int fits;

		if (sscanf(line, "%16s %llu %llu %u", bdf, &n, &r, &fits) == 4 && strcmp(bdf, pf->str) == 0 && n == np && r == pref)
			found = (int)fits;
	}
	free(data);
	return found;
}

void gs_win_card_cap(const char *sys, struct gs_card *c, int probe)
{
	struct gs_win_read r;
	unsigned int ceiling, cap;
	int certain, saved;

	c->window_cap_known = 0;
	c->window_vfs_cap = 0;
	c->window_cap_why[0] = '\0';
	if (!c->present || !c->entry || !c->bridge_is_pci)
		return;
	gs_win_read(sys, c, probe, &r);
	if (!r.have.np_ok && !r.have.pref_ok)
		return;
	ceiling = gs_generation_vf_ceiling(c->entry->generation);
	saved = recall_fit(sys, &c->pf, r.have.np, r.have.pref);
	if (r.bus.vf_unknown) {
		if (saved < 0)
			return;
		cap = (unsigned int)saved;
		certain = 0;
	} else {
		cap = gs_win_max_vfs(&r.bus, &r.have, ceiling, c->rescan_present, &certain);
	}
	/* A rescan that came up short measured the window the room above could not tell: its count stands while the windows are the same. */
	if (!certain && saved >= 0 && (unsigned int)saved < cap)
		cap = (unsigned int)saved;
	/* VFs already placed (their BARs assigned for TotalVFs) need no window of their own. */
	if (c->vf_bars_assigned == 1 && c->totalvfs > cap)
		cap = c->totalvfs < ceiling ? c->totalvfs : ceiling;
	c->window_cap_known = 1;
	c->window_vfs_cap = cap;
	if (cap < ceiling && r.bus.vf_unknown) {
		snprintf(c->window_cap_why, sizeof(c->window_cap_why),
			 "an earlier rescan of the card's bus, on the same bridge windows, held %u VFs and no more", cap);
	} else if (cap < ceiling) {
		char pf[32], nn[32], np_have[32], pf_have[32];

		fmt_size(pf, sizeof(pf), gs_win_extent(&r.bus, cap + 1, 1));
		fmt_size(nn, sizeof(nn), gs_win_extent(&r.bus, cap + 1, 0));
		fmt_size(pf_have, sizeof(pf_have), r.have.pref);
		fmt_size(np_have, sizeof(np_have), r.have.np);
		snprintf(c->window_cap_why, sizeof(c->window_cap_why),
			 "the bridge window above the card holds %s of prefetchable and %s of non-prefetchable address space, and %u VFs would need %s and %s",
			 pf_have, np_have, cap + 1, pf, nn);
	}
}

unsigned int gs_win_limit_count(const char *sys, const struct gs_addr *pf, unsigned int count)
{
	struct gs_card c;

	gs_card_inspect(sys, pf, &c);
	if (!c.window_cap_known)
		gs_win_card_cap(sys, &c, 1);
	return c.window_cap_known && c.window_vfs_cap && count > c.window_vfs_cap ? c.window_vfs_cap : count;
}

size_t gs_win_explain(const struct gs_win_read *r, unsigned int count, unsigned int fits, char *buf, size_t len)
{
	char np[32], pf[32], hnp[32], hpf[32], limit[96];
	int n;

	fmt_size(np, sizeof(np), gs_win_extent(&r->bus, count, 0));
	fmt_size(pf, sizeof(pf), gs_win_extent(&r->bus, count, 1));
	fmt_size(hnp, sizeof(hnp), r->have.np);
	fmt_size(hpf, sizeof(hpf), r->have.pref);
	if (fits)
		snprintf(limit, sizeof(limit), "The largest count that fits is %u", fits);
	else
		snprintf(limit, sizeof(limit), "Not even one VF fits");
	n = snprintf(buf, len,
		     "%u VFs need %s of prefetchable and %s of non-prefetchable address space (the card's own BARs and the other functions on its bus included), "
		     "and the bridge window above the card holds %s and %s. %s. The firmware gave the bridge less address space than the card asks for. "
		     "Fixes, in the order of cost: turn on Above 4G Decoding (also called large MMIO or 64-bit MMIO) in the BIOS setup; "
		     "add the kernel parameter pci=realloc, which lets Linux size the bridge windows itself; "
		     "add pci=hpmmioprefsize=<size> as well only when the card sits behind a hotplug port "
		     "(Documentation/admin-guide/kernel-parameters.txt, under pci=). "
		     "Restart the host after a change.",
		     count, pf, np, hpf, hnp, limit);
	if (n < 0)
		return 0;
	if ((size_t)n >= len)
		return len ? len - 1 : 0;
	if (fits) {
		int m = snprintf(buf + n, len - (size_t)n, " Or set the VF count to %u or less.", fits);

		if (m > 0)
			n = (size_t)n + (size_t)m < len ? n + m : (int)len - 1;
	}
	return (size_t)n;
}
