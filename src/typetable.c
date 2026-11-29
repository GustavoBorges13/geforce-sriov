// SPDX-License-Identifier: MIT
/*
 * The vGPU type table nvidia-vgpud reads (include/gs_typetable.h): NVIDIA's vgpuConfig.xml with each identity section of the
 * selected GPUs copied once per memory class, without the <supportedVgpu> entries whose type does not fit that memory, and each kept
 * entry's count scaled to it. Written under the state directory with a record of what changed and why, and pointed at by the
 * environment file of the package's vgpud drop-in.
 */
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "gs_internal.h"
#include "gs_hook.h"
#include "gs_lifecycle.h"
#include "gs_typetable.h"

#define TAKES_EFFECT "It takes effect at the next boot: NVIDIA's driver keeps the vGPU types it registered when its module loaded (a reload " \
	"of the module with no VFs and no VMs also applies it). Until then the driver offers the list it registered."

/* ---- a growing text ------------------------------------------------------------------------------------------------- */

struct text {
	char *p;
	size_t n, cap;
	int bad;
};

static void put(struct text *t, const char *s, size_t n)
{
	if (t->bad)
		return;
	if (t->n + n + 1 > t->cap) {
		size_t cap = (t->n + n + 1) * 2;
		char *q = realloc(t->p, cap);

		if (!q) {
			t->bad = 1;
			return;
		}
		t->p = q;
		t->cap = cap;
	}
	memcpy(t->p + t->n, s, n);
	t->n += n;
	t->p[t->n] = '\0';
}

static void putf(struct text *t, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void putf(struct text *t, const char *fmt, ...)
{
	char line[512];
	va_list ap;
	int k;

	va_start(ap, fmt);
	k = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (k < 0)
		t->bad = 1;
	else
		put(t, line, (size_t)k < sizeof(line) ? (size_t)k : sizeof(line) - 1);
}

/* ---- reading NVIDIA's xml --------------------------------------------------------------------------------------------- */

/* The first s in [p, end), or NULL. */
static const char *find(const char *p, const char *end, const char *s)
{
	size_t n = strlen(s);

	for (; p && p + n <= end; p++) {
		p = memchr(p, s[0], (size_t)(end - p));
		if (!p || p + n > end)
			return NULL;
		if (memcmp(p, s, n) == 0)
			return p;
	}
	return NULL;
}

/* The element <name at p: followed by a blank or the tag's end. */
static int opens(const char *p, const char *end, const char *name)
{
	size_t n = strlen(name);

	return p + n < end && (p[n] == ' ' || p[n] == '>' || p[n] == '\t' || p[n] == '\n' || p[n] == '/');
}

/* The value of attribute name="..." in the tag [tag, tag_end), read as a number of base; 0 or -1. */
static int attr_num(const char *tag, const char *tag_end, const char *name, int base, unsigned int *v)
{
	char key[32];
	const char *a;
	char *e;
	unsigned long x;

	snprintf(key, sizeof(key), " %s=\"", name);
	if (!(a = find(tag, tag_end, key)))
		return -1;
	a += strlen(key);
	errno = 0;
	x = strtoul(a, &e, base);
	if (errno || e == a || *e != '"' || x > 0xffffffffUL)
		return -1;
	*v = (unsigned int)x;
	return 0;
}

static int section_of(const struct gs_tt_result *r, unsigned int device, unsigned int subsystem)
{
	for (unsigned int s = 0; s < r->nsec; s++)
		if (r->sec[s].device == device && r->sec[s].subsystem == subsystem)
			return (int)s;
	return -1;
}

static const struct gs_target *target_of(const struct gs_card *c)
{
	return c->entry && c->entry->generation < GS_GENERATION_COUNT ? &gs_targets[c->entry->generation] : NULL;
}

unsigned int gs_presented_subsystem(unsigned int fb_total_mib)
{
	return fb_total_mib ? GS_PRESENTED_SUBSYSTEM_BASE + gs_card_mem_mib(fb_total_mib) / 1024 : 0;
}

/* The section of r card c presents: its memory class, or the identity's own when its memory is not known; -1 when it has none. */
static int card_section(const struct gs_tt_result *r, const struct gs_card *c)
{
	const struct gs_target *t = target_of(c);

	return t ? section_of(r, t->device, c->fb_total_mib ? gs_presented_subsystem(c->fb_total_mib) : t->subsystem) : -1;
}

/* One <supportedVgpu> entry: its type and profile size (0: not known), and the bytes it holds alone ([from, upto): with its indentation and line end). */
struct tt_entry {
	const char *q, *entry_end, *from, *upto;
	unsigned int id;
	unsigned long long mib;
};

/*
 * The bytes [q, to) hold alone within [lo, hi): with the indentation before them and the line end after them when nothing else shares
 * those lines, else exactly [q, to).
 */
static void whole_lines(const char *q, const char *to, const char *lo, const char *hi, const char **from, const char **upto)
{
	const char *after = to < hi && to[0] == '\r' ? to + 1 : to;

	*from = q;
	while (*from > lo && ((*from)[-1] == ' ' || (*from)[-1] == '\t'))
		(*from)--;
	if (*from > lo && (*from)[-1] == '\n' && after < hi && after[0] == '\n') {
		*upto = after + 1;
	} else {
		*from = q;
		*upto = to;
	}
}

/*
 * The next <pgpu> section at or after *p: 1 with [*open, *close) and its identity (~0u when its devId is unreadable), *p past it; 0 when
 * there is none; -1 when it has no end.
 */
static int next_section(const char **p, const char *end, const char **open, const char **close, unsigned int *device,
			unsigned int *subsystem)
{
	const char *dev, *dev_end;

	while ((*p = find(*p, end, "<pgpu")) && !opens(*p, end, "<pgpu"))
		*p += strlen("<pgpu");
	if (!*p)
		return 0;
	*open = *p;
	if (!(*close = find(*open, end, "</pgpu>")))
		return -1;
	*p = *close;
	if (!(dev = find(*open, *close, "<devId")) || !(dev_end = memchr(dev, '>', (size_t)(*close - dev))) ||
	    attr_num(dev, dev_end, "deviceId", 16, device) || attr_num(dev, dev_end, "subsystemId", 16, subsystem))
		*device = *subsystem = ~0u;
	return 1;
}

/* The next <supportedVgpu> entry of the section [open, close) at or after *q: 1 with e, *q past it; 0 when there is none; -1 unclosed. */
static int next_entry(const char *xml, const char *open, const char *close, const char **q, struct tt_entry *e)
{
	const char *tag_end, *to;

	while ((*q = find(*q, close, "<supportedVgpu")) && !opens(*q, close, "<supportedVgpu"))
		*q += strlen("<supportedVgpu");
	if (!*q)
		return 0;
	e->q = *q;
	if (!(tag_end = memchr(e->q, '>', (size_t)(close - e->q))) || !(e->entry_end = find(e->q, close, "</supportedVgpu>")))
		return -1;
	to = e->entry_end + strlen("</supportedVgpu>");
	*q = to;
	e->id = 0;
	e->mib = attr_num(e->q, tag_end, "vgpuId", 10, &e->id) ? 0 : gs_vgpu_profile_mib(xml, e->id);
	whole_lines(e->q, to, open, close, &e->from, &e->upto);
	return 1;
}

/* The value of the subsystemId attribute of the section [open, close)'s <devId>, before its first entry: [*vs, *ve); 0, or -1. */
static int subsystem_value(const char *open, const char *close, const char **vs, const char **ve)
{
	const char *first = find(open, close, "<supportedVgpu"), *dev, *dev_end, *a;
	const char *key = " subsystemId=\"";

	if (!first)
		first = close;
	if (!(dev = find(open, first, "<devId")) || !(dev_end = memchr(dev, '>', (size_t)(first - dev))) || !(a = find(dev, dev_end, key)))
		return -1;
	*vs = a + strlen(key);
	return (*ve = memchr(*vs, '"', (size_t)(dev_end - *vs))) ? 0 : -1;
}

/*
 * One copy of NVIDIA's section [open, close) (its bytes [from, upto)) for sec onto o: its subsystemId sec's, and without the entries
 * that do not fit the section's GPU (cards[sec->by_card]), each named on drops. 0; -2 with why when an entry's type has no readable
 * <profileSize>; -1 when the section is malformed.
 */
static int copy_section(struct text *o, struct text *drops, const char *xml, const char *from, const char *upto, const char *open,
			const char *close, struct gs_tt_section *sec, const struct gs_card *cards, char *why, size_t why_len)
{
	const char *cur = from, *q = open, *vs, *ve;
	struct tt_entry e;
	int step;

	if (sec->subsystem != sec->source) {
		if (subsystem_value(open, close, &vs, &ve))
			return -1;
		put(o, cur, (size_t)(vs - cur));
		putf(o, "0x%04X", sec->subsystem);
		cur = ve;
	}
	while ((step = next_entry(xml, open, close, &q, &e)) > 0) {
		char name[128];

		if (!e.mib) {
			snprintf(why, why_len, "the entry of type %u in section 0x%04X/0x%X has no type with a readable <profileSize>", e.id,
				 sec->device, sec->source);
			return -2;
		}
		if (gs_card_fits_mib(&cards[sec->by_card], (unsigned int)e.mib)) {
			sec->kept++;
			continue;
		}
		put(o, cur, (size_t)(e.from - cur));
		cur = e.upto;
		sec->dropped++;
		if (gs_vgpu_type_name(xml, e.id, name, sizeof(name)))
			gs_copy(name, sizeof(name), "(no name)");
		putf(drops, "drop 0x%04X/0x%X %u %llu MiB: %s\n", sec->device, sec->subsystem, e.id, e.mib, name);
	}
	if (step < 0)
		return -1;
	put(o, cur, (size_t)(upto - cur));
	return 0;
}

void gs_type_table_free(struct gs_tt_result *r)
{
	free(r->xml);
	free(r->record);
	r->xml = r->record = NULL;
	r->len = r->rlen = 0;
}

int gs_type_table_filter(const char *xml, size_t len, const struct gs_card *cards, unsigned int n, struct gs_tt_result *out, char *why,
			 size_t why_len)
{
	const char *end = xml + len, *cur = xml, *p = xml, *open, *close;
	struct text o = { 0 }, rec = { 0 }, drops = { 0 };
	unsigned int device, subsystem;
	int step = 0, rc = -1;

	memset(out, 0, sizeof(*out));
	why[0] = '\0';
	/* One section per identity and memory class of the selected GPUs (D171), in generation order and then the cards' order. */
	for (unsigned int g = 0; g < GS_GENERATION_COUNT; g++)
		for (unsigned int k = 0; k < n; k++) {
			const struct gs_target *t = &gs_targets[g];
			unsigned int mib = cards[k].fb_total_mib, sub;
			struct gs_tt_section *sec = &out->sec[out->nsec];

			if (!cards[k].entry || cards[k].entry->generation != g)
				continue;
			if (!mib) {
				snprintf(why, why_len, "the memory of %s cannot be read", cards[k].pf.str);
				return -2;
			}
			sub = gs_presented_subsystem(mib);
			if (section_of(out, t->device, sub) >= 0 || out->nsec == GS_CFG_MAX_BDFS)
				continue;
			sec->device = t->device;
			sec->source = t->subsystem;
			sec->subsystem = sub;
			sec->limit_mib = mib;
			sec->by_card = k;
			gs_copy(sec->by, sizeof(sec->by), cards[k].pf.str);
			out->nsec++;
		}
	put(&o, "", 0);
	while ((step = next_section(&p, end, &open, &close, &device, &subsystem)) > 0) {
		const char *from, *upto;
		int any = 0;

		for (unsigned int s = 0; s < out->nsec; s++)
			any |= out->sec[s].device == device && out->sec[s].source == subsystem;
		if (!any)
			continue;
		/* NVIDIA's section goes; its copies, one per section of this identity, take its place. */
		whole_lines(open, close + strlen("</pgpu>"), xml, end, &from, &upto);
		put(&o, cur, (size_t)(from - cur));
		cur = upto;
		for (unsigned int s = 0; s < out->nsec; s++) {
			struct gs_tt_section *sec = &out->sec[s];
			int c;

			if (sec->device != device || sec->source != subsystem)
				continue;
			sec->found = 1;
			if ((c = copy_section(&o, &drops, xml, from, upto, open, close, sec, cards, why, why_len))) {
				rc = c;
				goto out;
			}
		}
	}
	if (step < 0)
		goto out;
	put(&o, cur, (size_t)(end - cur));
	for (unsigned int s = 0; s < out->nsec; s++) {
		const struct gs_tt_section *sec = &out->sec[s];

		if (!sec->found) {
			snprintf(why, why_len, "it has no section 0x%04X/0x%X, the identity %s presents", sec->device, sec->source, sec->by);
			rc = -2;
			goto out;
		}
		putf(&rec, "section 0x%04X/0x%X limit %u by %s kept %u dropped %u\n", sec->device, sec->subsystem, sec->limit_mib, sec->by,
		     sec->kept, sec->dropped);
	}
	for (unsigned int k = 0; k < n; k++) {
		int s = card_section(out, &cards[k]);
		const struct gs_tt_section *sec = s >= 0 ? &out->sec[s] : NULL;

		if (sec)
			putf(&rec, "card %s 0x%04X/0x%X memory %u kept %u dropped %u limit %u by %s\n", cards[k].pf.str, sec->device, sec->subsystem,
			     cards[k].fb_total_mib, sec->kept, sec->dropped, sec->limit_mib, sec->by);
	}
	put(&rec, drops.p ? drops.p : "", drops.n);
	if (o.bad || rec.bad || drops.bad) {
		rc = -ENOMEM;
		goto out;
	}
	out->xml = o.p;
	out->len = o.n;
	out->record = rec.p;
	out->rlen = rec.n;
	o.p = rec.p = NULL;
	rc = 0;
out:
	free(o.p);
	free(rec.p);
	free(drops.p);
	return rc;
}

unsigned int gs_type_table_fit_count(const char *xml, unsigned int type, unsigned int memory_total_mib)
{
	/*
	 * NVIDIA's own count scaled to the card as sold (gs_card_mem_mib()), with each VM taking its profile, or its frame buffer,
	 * reservation and GSP heap where those exceed it (the 1 GiB types of Ada: 1024 + 0 + 32), so a 12 GB card holds 11 of them.
	 * A guard for the Ada slot formula of the ada-slot row, under which a 1 GiB type at the old count would not start. NVIDIA's
	 * placement rounds each slot down to the VMMU segment; every type of the identities we publish (0x26B1, 0x2BB5, 0x2230) is a
	 * multiple of the segment at 32 and 64 MiB, the sizes NVIDIA's own type list allows for these boards (our 12 GB Ada measures 32),
	 * so the rounding changes no slot. A card with a larger segment would show NVIDIA's own "placement_fb_length ... is not equal to
	 * allocation_size" refusal at VM start.
	 */
	unsigned long long profile = gs_vgpu_profile_mib(xml, type),
			   slot = gs_vgpu_framebuffer_mib(xml, type) + gs_vgpu_reservation_mib(xml, type) + gs_vgpu_gsp_heap_mib(xml, type);

	if (slot < profile)
		slot = profile;
	return slot ? (unsigned int)(gs_card_mem_mib(memory_total_mib) / slot) : 0;
}

/* One entry of the section gs_type_table_derive_counts() scales: the entry, its count (NVIDIA's, then gs_type_table_fit_count()) and the value's bytes. */
struct dc_entry {
	struct tt_entry e;
	unsigned int count;  /* the stock <maxVgpus>, then gs_type_table_fit_count() */
	int stock_count, drop;
	const char *mo, *mc; /* the value between <maxVgpus> and </maxVgpus> */
};

int gs_type_table_derive_counts(const char *xml, size_t len, unsigned int device, unsigned int subsystem, unsigned int memory_total_mib,
				unsigned int usable_mib, const char *card, char **out, size_t *out_len, char *why, size_t why_len)
{
	const char *end = xml + len, *cur = xml, *p = xml, *open = NULL, *close = NULL, *q;
	struct dc_entry *v = NULL;
	struct text o = { 0 };
	unsigned int d, s, n = 0, cap = 0, t = ~0u, card_mib = gs_card_mem_mib(memory_total_mib);
	int step, rc = -1;

	*out = NULL;
	*out_len = 0;
	why[0] = '\0';
	while ((step = next_section(&p, end, &open, &close, &d, &s)) > 0 && (d != device || s != subsystem))
		;
	if (step < 0)
		return -1;
	if (step == 0) {
		snprintf(why, why_len, "the table has no section 0x%04X/0x%X", device, subsystem);
		return -2;
	}
	q = open;
	for (struct tt_entry e; (step = next_entry(xml, open, close, &q, &e)) > 0;) {
		struct dc_entry *x;
		char *num;

		if (n == cap) {
			struct dc_entry *grown = realloc(v, (cap ? 2 * cap : 64) * sizeof(*v));

			if (!grown) {
				rc = -ENOMEM;
				goto done;
			}
			v = grown;
			cap = cap ? 2 * cap : 64;
		}
		x = &v[n];
		memset(x, 0, sizeof(*x));
		x->e = e;
		rc = -2;
		if (!(x->mo = find(x->e.q, x->e.entry_end, "<maxVgpus>")) || !(x->mc = find(x->mo, x->e.entry_end, "</maxVgpus>"))) {
			snprintf(why, why_len, "the entry of type %u in section 0x%04X/0x%X has no <maxVgpus>", x->e.id, device, subsystem);
			goto done;
		}
		if (!x->e.mib) {
			snprintf(why, why_len, "the entry of type %u in section 0x%04X/0x%X has no type with a readable <profileSize>", x->e.id,
				 device, subsystem);
			goto done;
		}
		rc = -1;
		x->mo += strlen("<maxVgpus>");
		x->stock_count = (int)strtoul(x->mo, &num, 10);
		/* One rule on every generation (gs_type_table_fit_count()); 0, or larger than usable, goes. */
		x->count = gs_type_table_fit_count(xml, x->e.id, memory_total_mib);
		x->drop = !x->count || x->e.mib > usable_mib;
		/* The largest surviving type, the first of equals. */
		if (!x->drop && (t == ~0u || x->e.mib > v[t].e.mib))
			t = n;
		n++;
	}
	if (step < 0)
		goto done;
	rc = -2;
	if (t == ~0u) {
		snprintf(why, why_len, "%s: no type of section 0x%04X/0x%X fits its %u MiB", card, device, subsystem, usable_mib);
		goto done;
	}
	/*
	 * The placement anchor (D156/D158), as on NVIDIA's own board: the largest type the card holds fills more than half of it, so its
	 * count is 1. Each of NVIDIA's series (Q, A, B, each MIG partition) is published in ascending size and the series follow one
	 * another, so a count 1 after the anchor in publication order is NVIDIA's own layout (its stock 48A follows 48Q) and is no fault.
	 */
	if (v[t].count != 1) {
		snprintf(why, why_len, "%s: the largest type of section 0x%04X/0x%X that fits its %u MiB, type %u (%llu MiB), gets count %u, "
			 "not 1", card, device, subsystem, card_mib, v[t].e.id, v[t].e.mib, v[t].count);
		goto done;
	}
	put(&o, "", 0);
	for (unsigned int i = 0; i < n; i++) {
		if (v[i].drop) {
			put(&o, cur, (size_t)(v[i].e.from - cur));
			cur = v[i].e.upto;
		} else if ((int)v[i].count != v[i].stock_count) {
			put(&o, cur, (size_t)(v[i].mo - cur));
			putf(&o, "%u", v[i].count);
			cur = v[i].mc;
		}
	}
	put(&o, cur, (size_t)(end - cur));
	if (o.bad) {
		rc = -ENOMEM;
		goto done;
	}
	*out = o.p;
	*out_len = o.n;
	o.p = NULL;
	rc = 0;
done:
	free(o.p);
	free(v);
	return rc;
}

unsigned int gs_type_table_rows(const char *xml, size_t len, unsigned int device, unsigned int subsystem, struct gs_vtype *out, unsigned int max)
{
	const char *end = xml + len, *p = xml, *open = NULL, *close = NULL, *q;
	unsigned int d, s, n = 0;
	struct tt_entry e;
	int step;

	while ((step = next_section(&p, end, &open, &close, &d, &s)) > 0 && (d != device || s != subsystem))
		;
	if (step <= 0)
		return 0;
	for (q = open; n < max && next_entry(xml, open, close, &q, &e) > 0;) {
		const char *mo = find(e.q, e.entry_end, "<maxVgpus>");
		char name[128];

		if (!e.mib || !mo)
			continue;
		out[n] = (struct gs_vtype){ .id = e.id, .fb_mib = (unsigned int)e.mib,
					    .instances = (unsigned int)strtoul(mo + strlen("<maxVgpus>"), NULL, 10),
					    .compute = !gs_vgpu_type_name(xml, e.id, name, sizeof(name)) && gs_vgpu_name_q(name) };
		n++;
	}
	return n;
}

/* ---- the scaled table and the build that serves it -------------------------------------------------------------------- */

/*
 * The hook (D160): the module rows every driver build adds for the scaled table, NULL-terminated. The single place that says what
 * the build carries: the driver step gets each as --type-table-row and records them (GS_TYPE_TABLE_ROWS_KEY).
 */
const char *const *gs_type_table_build_rows(void)
{
	static const char *const rows[] = { GS_TYPE_TABLE_ACCEPT_ROW, NULL };

	return rows;
}

int gs_type_table_record_has_row(const char *record)
{
	char rows[256];
	size_t n = strlen(GS_TYPE_TABLE_ACCEPT_ROW);

	if (!record || !gs_record_value(record, GS_TYPE_TABLE_ROWS_KEY, rows, sizeof(rows)))
		return 0;
	for (const char *p = rows; (p = strstr(p, GS_TYPE_TABLE_ACCEPT_ROW)); p += n)
		if ((p == rows || p[-1] == ' ') && (p[n] == '\0' || p[n] == ' '))
			return 1;
	return 0;
}


/*
 * The filtered table r scaled section by section (gs_type_table_derive_counts(), with the section's GPU, its card size
 * as the usable memory, the package's one fit rule); rec gets one "counts" line per section. 0; -2 with why when a section cannot be
 * scaled (no table is written then); -ENOMEM.
 */
static int scale_counts(struct gs_tt_result *r, struct text *rec, char *why, size_t why_len)
{
	for (unsigned int s = 0; s < r->nsec; s++) {
		const struct gs_tt_section *sec = &r->sec[s];
		unsigned int card = gs_card_mem_mib(sec->limit_mib);
		char *out = NULL;
		size_t len = 0;
		int rc = gs_type_table_derive_counts(r->xml, r->len, sec->device, sec->subsystem, sec->limit_mib, card, sec->by, &out, &len, why,
						     why_len);

		if (rc == -1)
			snprintf(why, why_len, "the section 0x%04X/0x%X has an unclosed element", sec->device, sec->subsystem);
		if (rc)
			return rc == -ENOMEM ? rc : -2;
		free(r->xml);
		r->xml = out;
		r->len = len;
		putf(rec, "counts 0x%04X/0x%X scaled to %u MiB by %s\n", sec->device, sec->subsystem, card, sec->by);
	}
	return rec->bad ? -ENOMEM : 0;
}

/* The build record h judges: its own, the live one, or none (NULL). */
static const char *build_record(const struct gs_host *h)
{
	return !h->build ? NULL : h->build->record ? h->build->record : GS_DRIVER_BUILD;
}

/* ---- the host --------------------------------------------------------------------------------------------------------- */

unsigned int gs_smi_card_mib(const char *smi, const struct gs_addr *pf)
{
	for (const char *line = smi; line && *line; line = strchr(line, '\n') ? strchr(line, '\n') + 1 : NULL) {
		unsigned int d, b, s, f, mib;
		int end = 0;

		/* The whole line and nothing after the number on it (several GPUs give several lines). */
		if (sscanf(line, "%x:%x:%x.%x, %u%n", &d, &b, &s, &f, &mib, &end) == 5 && strspn(line + end, " \t\r") == strcspn(line + end, "\n") &&
		    d == pf->domain && b == pf->bus && s == pf->slot && f == pf->func)
			return mib;
	}
	return 0;
}

struct paths {
	char table[GS_PATH_MAX], record[GS_PATH_MAX], env[GS_PATH_MAX];
};

static int paths_of(const char *state_dir, struct paths *p)
{
	const char *dir = state_dir ? state_dir : GS_STATE_DIR;

	return gs_pathf(p->table, sizeof(p->table), "%s/" GS_TYPE_TABLE_NAME, dir) ||
	       gs_pathf(p->record, sizeof(p->record), "%s/" GS_TYPE_TABLE_RECORD_NAME, dir) ||
	       gs_pathf(p->env, sizeof(p->env), "%s/" GS_TYPE_TABLE_ENV_NAME, dir) ? -1 : 0;
}

/* The three files go, the environment file first, so that the daemon never points at a table that is gone. 1 when one was there. */
static int remove_all(const struct paths *p, int *failed)
{
	const char *const f[] = { p->env, p->table, p->record };
	int had = 0;

	for (size_t i = 0; i < sizeof(f) / sizeof(f[0]); i++) {
		if (unlink(f[i]) == 0)
			had = 1;
		else if (errno != ENOENT) {
			fprintf(stderr, "geforce-sriov: removing %s failed: %s\n", f[i], strerror(errno));
			*failed = 1;
		}
	}
	return had;
}

int gs_smi_memory(const struct gs_host *h, char *out, size_t len)
{
	static const char *const smi[] = { "nvidia-smi", "--query-gpu=pci.bus_id,memory.total", "--format=csv,noheader,nounits", NULL };

	out[0] = '\0';
	return h->capture ? h->capture(smi, out, len) : -1;
}

/* The memory.total of each card, read now: from smi (gs_smi_memory()'s text, "" when it failed); 0 when it does not list the card. */
static void read_memory(const char *smi, struct gs_card *cards, unsigned int n)
{
	for (unsigned int k = 0; k < n; k++) {
		/* The table follows the card's own memory; its placements are known only once NVIDIA's daemon runs with the table. */
		cards[k].ntypes = 0;
		cards[k].placeable_mib = 0;
		cards[k].fb_total_mib = gs_smi_card_mib(smi, &cards[k].pf);
	}
}

/* What gs_type_table_apply() writes for a config now: the table, its record and the selected GPUs it is made for. */
struct made {
	struct gs_tt_result r;
	struct text rec;
	struct gs_card *cards;
	unsigned int n;
	char unread[GS_BDF_STR_SIZE]; /* refused because the memory of this GPU cannot be read now */
};

static void made_free(struct made *m)
{
	gs_type_table_free(&m->r);
	free(m->rec.p);
	free(m->cards);
}

#define TT_REPORT "Run: sudo geforce-sriov report and paste the report into " GS_REPORT_FORM_URL

/*
 * m for cfg from NVIDIA's xml (len bytes, read from source) and the memory text smi (gs_smi_memory(); "" when it failed). 0; -ECANCELED
 * with why (the cause and its fix) when the table cannot be generated as designed, and m->unread names the GPU when that is because
 * its memory cannot be read; -ENOMEM. m is freed with made_free() in every case.
 */
static int make(const struct gs_host *h, const struct gs_config *cfg, const char *source, const char *xml, size_t len, const char *smi,
		struct made *m, char *why, size_t why_len)
{
	struct text counts = { 0 };
	char sha[65], cause[512];
	int rc;

	memset(m, 0, sizeof(*m));
	if (!(m->cards = calloc(cfg->nbdfs ? cfg->nbdfs : 1, sizeof(*m->cards))))
		return -ENOMEM;
	for (unsigned int i = 0; i < cfg->nbdfs; i++) {
		gs_card_inspect(h->sys, &cfg->bdfs[i], &m->cards[m->n]);
		if (!m->cards[m->n].present || !m->cards[m->n].entry) {
			snprintf(why, why_len, "the selected GPU %s is %s. Run: sudo geforce-sriov check", cfg->bdfs[i].str,
				 m->cards[m->n].present ? "not a GPU geforce-sriov supports" : "missing");
			return -ECANCELED;
		}
		m->n++;
	}
	read_memory(smi, m->cards, m->n);
	for (unsigned int k = 0; k < m->n; k++)
		if (!m->cards[k].fb_total_mib) {
			gs_copy(m->unread, sizeof(m->unread), m->cards[k].pf.str);
			snprintf(why, why_len, "the memory of %s cannot be read: nvidia-smi --query-gpu=memory.total does not list it. Make NVIDIA's "
				 "driver serve the GPU (sudo geforce-sriov check names what is wrong), then run: sudo geforce-sriov activate", m->unread);
			return -ECANCELED;
		}
	rc = gs_type_table_filter(xml, len, m->cards, m->n, &m->r, cause, sizeof(cause));
	if (rc == -1)
		snprintf(why, why_len, "%s has an unclosed <pgpu> or <supportedVgpu>, or a section without its subsystemId. Install NVIDIA's "
			 "vGPU host driver again: sudo geforce-sriov setup", source);
	else if (rc == -2)
		snprintf(why, why_len, "%s: %s. Install the NVIDIA vGPU host driver release geforce-sriov supports (sudo geforce-sriov setup); if it "
			 "is that release, report it. " TT_REPORT, source, cause);
	if (rc)
		return rc == -ENOMEM ? rc : -ECANCELED;
	/* NVIDIA's daemon accepts the scaled entries only from a build that carries the row (error 25 otherwise, BW-TESTS T14). */
	if (!gs_type_table_record_has_row(build_record(h))) {
		snprintf(why, why_len, "the installed NVIDIA driver build does not carry the " GS_TYPE_TABLE_ACCEPT_ROW " row, which lets nvidia-vgpud "
			 "accept instance counts scaled to the GPU. Run: sudo geforce-sriov rebuild, then reboot");
		return -ECANCELED;
	}
	if ((rc = scale_counts(&m->r, &counts, cause, sizeof(cause)))) {
		free(counts.p);
		if (rc == -ENOMEM)
			return rc;
		snprintf(why, why_len, "%s cannot be scaled: %s. " TT_REPORT, source, cause);
		return -ECANCELED;
	}
	gs_sha256_buf(xml, len, sha);
	putf(&m->rec, "# geforce-sriov: the vGPU type table nvidia-vgpud reads: NVIDIA's vgpuConfig.xml with each\n"
		      "# identity section of the selected GPUs copied once per memory class (its subsystemId the one the GPUs of that memory are\n"
		      "# presented with), without the <supportedVgpu> entries whose type does not fit that memory, and the <maxVgpus> of each kept\n"
		      "# entry scaled to it (\"counts\" lines). Every other byte is NVIDIA's.\n");
	putf(&m->rec, "source %s sha256 %s\n", source, sha);
	put(&m->rec, m->r.record, m->r.rlen);
	put(&m->rec, counts.p ? counts.p : "", counts.n);
	free(counts.p);
	return m->rec.bad ? -ENOMEM : 0;
}

/*
 * The environment file of the vgpud drop-in for m's table at table onto env: the table's path, and for each GPU the subsystem the
 * identity hook presents it with, the one of its memory's section (D171). The hook reads nothing else of it.
 */
static void env_text(const struct made *m, const char *table, struct text *env)
{
	putf(env, "NV_VGPU_CFG_FILE=%s\n", table);
	for (unsigned int k = 0; k < m->n; k++) {
		const struct gs_addr *pf = &m->cards[k].pf;
		int s = card_section(&m->r, &m->cards[k]);
		char var[GS_HOOK_ENV_SUBSYSTEM_SIZE];

		if (s < 0)
			continue;
		gs_hook_subsystem_var(var, sizeof(var), pf->domain, pf->bus, pf->slot, pf->func);
		putf(env, "%s=0x%04X\n", var, m->r.sec[s].subsystem);
	}
}

static void summary(const struct gs_tt_result *r, const char *table, int fresh)
{
	printf("vGPU type table: wrote %s, one list per GPU memory size: NVIDIA's list without the types that do not fit, each count scaled "
	       "to the memory:\n", table);
	for (unsigned int s = 0; s < r->nsec; s++) {
		const struct gs_tt_section *sec = &r->sec[s];
		const char *gen = "";

		for (unsigned int g = 0; g < GS_GENERATION_COUNT; g++)
			if (gs_targets[g].device == sec->device && gs_targets[g].subsystem == sec->source)
				gen = gs_generation_name(g);
		printf("  %s GPUs with %u GiB (subsystem 0x%04X for nvidia-vgpud): %u of %u types left out, larger than the %u MiB of %s\n", gen,
		       gs_card_mem_mib(sec->limit_mib) / 1024, sec->subsystem, sec->dropped, sec->kept + sec->dropped,
		       gs_card_mem_mib(sec->limit_mib), sec->by);
	}
	if (!fresh)
		printf("  %s\n", TAKES_EFFECT);
}

/*
 * No table: the three files go (so nvidia-vgpud never reads a table made for something else), the cause is said, and the record keeps
 * only the source and the cause ("refused" line) for status, check and `check --daemon-ready`. -ECANCELED.
 */
static int refuse(const struct paths *p, const char *dir, const char *source, const char *why)
{
	struct text rec = { 0 };
	int failed = 0;

	remove_all(p, &failed);
	fprintf(stderr, "geforce-sriov: the vGPU type table cannot be generated, so none is written and nvidia-vgpud will not start until it is: "
		"%s\n", why);
	putf(&rec, "# geforce-sriov: no vGPU type table: it cannot be generated, so nvidia-vgpud is not admitted.\n"
		   "source %s\n", source ? source : "");
	put(&rec, "refused ", 8);
	put(&rec, why, strlen(why));
	put(&rec, "\n", 1);
	if (rec.bad || gs_mkdir_p(dir, 0755) || gs_write_file_atomic(p->record, rec.p, rec.n, 0644))
		fprintf(stderr, "geforce-sriov: writing %s failed, so status cannot name the cause later\n", p->record);
	free(rec.p);
	return -ECANCELED;
}

int gs_type_table_apply(const struct gs_host *h, const struct gs_config *cfg, const char *source, int fresh, int at_setup)
{
	const char *dir = h->state_dir ? h->state_dir : GS_STATE_DIR;
	struct paths p;
	struct made m;
	char *xml = NULL, *old = NULL, smi[4096], why[1024];
	struct text env = { 0 };
	size_t len = 0, olen = 0;
	int failed = 0, changed, rc;

	if (paths_of(dir, &p))
		return -ENAMETOOLONG;
	if (!cfg->nbdfs) {
		if (remove_all(&p, &failed))
			printf("vGPU type table: nvidia-vgpud reads NVIDIA's own list again (no GPU is selected).%s%s\n", fresh ? "" : " ",
			       fresh ? "" : TAKES_EFFECT);
		return failed ? -EIO : 0;
	}
	memset(&m, 0, sizeof(m));
	if (!source || gs_read_whole(source, &xml, &len, 64u << 20)) {
		snprintf(why, sizeof(why), "NVIDIA's vgpuConfig.xml %s cannot be read. Install NVIDIA's vGPU host driver: sudo geforce-sriov setup",
			 source ? source : "");
		return refuse(&p, dir, source, why);
	}
	if (gs_smi_memory(h, smi, sizeof(smi)))
		smi[0] = '\0';
	rc = make(h, cfg, source, xml, len, smi, &m, why, sizeof(why));
	/* Setup on a host where no NVIDIA driver serves the GPU yet: the boot's activation writes the table, or stops before nvidia-vgpud. */
	if (rc == -ECANCELED && m.unread[0] && at_setup) {
		remove_all(&p, &failed);
		printf("vGPU type table: written at the first boot, from each card's memory (the memory of %s cannot be read now)\n", m.unread);
		rc = failed ? -EIO : 0;
		goto out;
	}
	if (rc == -ECANCELED) {
		rc = refuse(&p, dir, source, why);
		goto out;
	}
	if (rc)
		goto out;
	env_text(&m, p.table, &env);
	if (env.bad) {
		rc = -ENOMEM;
		goto out;
	}
	changed = gs_read_whole(p.table, &old, &olen, 64u << 20) || olen != m.r.len || memcmp(old, m.r.xml, m.r.len) != 0;
	free(old);
	old = NULL;
	changed |= gs_read_whole(p.env, &old, &olen, 1 << 20) || olen != env.n || memcmp(old, env.p, env.n) != 0;
	free(old);
	/* The table first and the environment file last, each atomically: the daemon is pointed at a table only with its presented
	 * subsystems, both from the same memory (D171). */
	if ((rc = gs_mkdir_p(dir, 0755)) || (rc = gs_write_file_atomic(p.table, m.r.xml, m.r.len, 0644)) ||
	    (rc = gs_write_file_atomic(p.record, m.rec.p, m.rec.n, 0644)) || (rc = gs_write_file_atomic(p.env, env.p, env.n, 0644))) {
		snprintf(why, sizeof(why), "writing it in %s failed: %s. Fix the cause, then run: sudo geforce-sriov activate", dir, strerror(-rc));
		rc = refuse(&p, dir, source, why);
	} else if (changed) {
		summary(&m.r, p.table, fresh);
	}
out:
	made_free(&m);
	free(env.p);
	free(xml);
	return rc;
}

void gs_type_table_mark_boot(const struct gs_host *h)
{
	struct paths p;
	char path[GS_PATH_MAX], sha[65], line[96];

	if (!h->run_dir || paths_of(h->state_dir, &p) || gs_pathf(path, sizeof(path), "%s/" GS_TYPE_TABLE_BOOT_NAME, h->run_dir))
		return;
	if (gs_exists(p.env) && gs_sha256_file(p.table, sha) == 0)
		snprintf(line, sizeof(line), "filtered %s\n", sha);
	else
		snprintf(line, sizeof(line), "nvidia\n");
	if (gs_mkdir_p(h->run_dir, 0755) == 0)
		gs_write_file_atomic(path, line, strlen(line), 0644);
}

/* The boot time from proc/stat (btime); 0 when not known. */
static long long boot_time(const char *proc)
{
	char p[GS_PATH_MAX], *text, *b;
	size_t len;
	long long t = 0;

	if (gs_pathf(p, sizeof(p), "%s/stat", proc) || gs_read_whole(p, &text, &len, 1 << 20))
		return 0;
	if ((b = strstr(text, "\nbtime ")))
		t = strtoll(b + 7, NULL, 10);
	free(text);
	return t;
}

int gs_type_table_refused(const char *state_dir, char *why, size_t len)
{
	struct paths p;
	char *rec = NULL, *line;
	size_t n;
	int found = 0;

	why[0] = '\0';
	if (paths_of(state_dir, &p) || gs_read_whole(p.record, &rec, &n, 1 << 20))
		return 0;
	if ((line = strstr(rec, "\nrefused "))) {
		line += strlen("\nrefused ");
		snprintf(why, len, "%.*s", (int)strcspn(line, "\n"), line);
		found = 1;
	}
	free(rec);
	return found;
}

void gs_type_table_status(const struct gs_config *cfg, const char *state_dir, const char *run_dir, const char *proc)
{
	struct paths p;
	char boot[GS_PATH_MAX], *rec = NULL, *line, *save = NULL, sha[65] = "", kind[16] = "";
	size_t len;
	struct stat st, se;

	if (paths_of(state_dir, &p) || !cfg->nbdfs)
		return;
	if (!gs_pathf(boot, sizeof(boot), "%s/" GS_TYPE_TABLE_BOOT_NAME, run_dir ? run_dir : GS_RUN_DIR) && !gs_read_whole(boot, &rec, &len, 4096)) {
		if (sscanf(rec, "%15s %64s", kind, sha) < 1)
			kind[0] = '\0';
		free(rec);
		rec = NULL;
	}
	if (!gs_exists(p.env) || stat(p.table, &st) != 0) {
		char why[1024];

		if (gs_type_table_refused(state_dir, why, sizeof(why)))
			printf("vGPU type table: NOT GENERATED, so nvidia-vgpud does not start: %s\n", why);
		else
			printf("vGPU type table: filtered, not written yet: setup and activation write it, and it takes effect at the next boot\n");
		return;
	}
	{
		char now[65];

		if (gs_sha256_file(p.table, now))
			now[0] = '\0';
		if (strcmp(kind, "filtered") == 0 && now[0] && strcmp(sha, now) == 0) {
			printf("vGPU type table: filtered, in use: NVIDIA's driver registered it at this boot\n");
		} else if (kind[0]) {
			printf("vGPU type table: filtered, generated, takes effect at the next boot. NVIDIA's driver keeps the list it "
			       "registered when its module loaded (a reload of the module with no VFs and no VMs also applies it); until then it offers that list\n");
		} else {
			long long bt = boot_time(proc ? proc : "/proc");
			long long written = (long long)st.st_mtime;

			if (stat(p.env, &se) == 0 && (long long)se.st_mtime > written)
				written = (long long)se.st_mtime;
			if (!bt)
				printf("vGPU type table: filtered, %s; when this boot started is not known, so whether NVIDIA's driver "
				       "registered it is not known\n", p.table);
			else if (written < bt)
				printf("vGPU type table: filtered, written before this boot started, so in use since the boot\n");
			else
				printf("vGPU type table: filtered, written after this boot started: it takes effect at the next boot. "
				       "Until then NVIDIA's driver offers the list it registered when its module loaded\n");
		}
	}
	if (gs_read_whole(p.record, &rec, &len, 1 << 20))
		return;
	for (line = strtok_r(rec, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
		char pf[GS_BDF_STR_SIZE + 8], id[32], by[GS_BDF_STR_SIZE + 8];
		unsigned int mem, kept, dropped, limit;

		if (strncmp(line, "counts ", 7) == 0) {
			unsigned int mib;

			if (sscanf(line, "counts %31s scaled to %u MiB by %24s", id, &mib, by) == 3)
				printf("  %s: instance counts scaled to the %u MiB of %s\n", id, mib, by);
			continue;
		}
		/* Each GPU has the section of its own memory (D171): its sizes are its own. */
		if (sscanf(line, "card %24s %31s memory %u kept %u dropped %u limit %u by %24s", pf, id, &mem, &kept, &dropped, &limit, by) == 7)
			printf("  %s: section %s, %u of %u vGPU types left out, larger than its %u MiB\n", pf, id, dropped, kept + dropped,
			       gs_card_mem_mib(limit));
	}
	free(rec);
}

/* ---- check: the table on disk against the one activation writes now, and the types NVIDIA's daemon published from it ------------ */

#define TT_FIX "the next boot writes it again before NVIDIA's daemon reads it (sudo geforce-sriov activate writes it now; NVIDIA's driver reads it at the next boot)"

/* The first line of text that starts with prefix, whole, into buf: 1, or 0 when there is none. */
static int line_of(const char *text, const char *prefix, char *buf, size_t len)
{
	size_t k = strlen(prefix);

	for (const char *l = text; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL)
		if (strncmp(l, prefix, k) == 0) {
			snprintf(buf, len, "%.*s", (int)strcspn(l, "\n"), l);
			return 1;
		}
	buf[0] = '\0';
	return 0;
}

int gs_type_table_check(const struct gs_host *h, const struct gs_config *cfg, const char *smi)
{
	struct paths p;
	struct made m;
	char *rec = NULL, *table = NULL, *xml = NULL, src[GS_PATH_MAX + 80], why[1024], *at;
	size_t rlen, tlen = 0, xlen;
	int bad = 1, rc;

	if (paths_of(h->state_dir, &p))
		return 0;
	/* The record names the NVIDIA file activation reads. No record: no activation wrote one since install (its VFs say NOT READY then). */
	if (!cfg->nbdfs || gs_read_whole(p.record, &rec, &rlen, 1 << 20))
		return 0;
	memset(&m, 0, sizeof(m));
	if (!line_of(rec, "source ", src, sizeof(src)) || !src[7]) {
		printf("NOT READY vGPU type table: its record %s names no NVIDIA file. Run: sudo geforce-sriov activate\n", p.record);
		goto out;
	}
	if ((at = strstr(src, " sha256 ")))
		*at = '\0';
	if (gs_read_whole(src + 7, &xml, &xlen, 64u << 20)) {
		printf("NOT READY vGPU type table: it cannot be generated: NVIDIA's vgpuConfig.xml %s cannot be read. Install NVIDIA's vGPU host "
		       "driver: sudo geforce-sriov setup\n", src + 7);
		goto out;
	}
	if ((rc = make(h, cfg, src + 7, xml, xlen, smi, &m, why, sizeof(why)))) {
		if (rc == -ECANCELED)
			printf("NOT READY vGPU type table: it cannot be generated: %s\n", why);
		goto out;
	}
	if (!gs_exists(p.env) || gs_read_whole(p.table, &table, &tlen, 64u << 20)) {
		printf("NOT READY vGPU type table: it is not written (%s). Run: sudo geforce-sriov activate\n",
		       gs_type_table_refused(h->state_dir, why, sizeof(why)) ? "the last activation could not generate it" : "its files are missing");
		goto out;
	}
	bad = 0;
	if (tlen != m.r.len || memcmp(table, m.r.xml, tlen) != 0 || rlen != m.rec.n || memcmp(rec, m.rec.p, rlen) != 0)
		printf("WARNING vGPU type table: the generated table is not the one activation writes now (a GPU or the selection changed, or "
		       "NVIDIA's vgpuConfig.xml or the driver build changed); " TT_FIX "\n");
out:
	made_free(&m);
	free(xml);
	free(rec);
	free(table);
	return bad;
}

/*
 * A MIG-backed time-sliced type: <gpuInstanceSize> with <maxInstancePerGI> above 1 in its <vgpuType>. NVIDIA's daemon offers such a
 * type only in MIG mode, which a GeForce card does not have, so it publishes none of them from NVIDIA's table or ours.
 */
static int mig_time_sliced(const char *xml, unsigned int id)
{
	const char *p = xml, *end, *gi, *max;
	char open[40];
	size_t n = (size_t)snprintf(open, sizeof(open), "<vgpuType id=\"%u\"", id);

	while ((p = strstr(p, open)) && p[n] != ' ' && p[n] != '>')
		p += n;
	if (!p || !(end = strstr(p, "</vgpuType>")) || !(gi = strstr(p, "<gpuInstanceSize>")) || gi > end ||
	    !(max = strstr(p, "<maxInstancePerGI>")) || max > end)
		return 0;
	return strtoul(max + strlen("<maxInstancePerGI>"), NULL, 10) > 1;
}

/*
 * The <supportedVgpu> entries of the section device/subsystem of xml that NVIDIA's daemon can publish (no MIG-backed time-sliced type);
 * -1 when xml has no such section.
 */
static int section_entries(const char *xml, size_t len, unsigned int device, unsigned int subsystem)
{
	const char *end = xml + len, *p = xml, *open = NULL, *close = NULL, *q;
	unsigned int d, s;
	struct tt_entry e;
	int step, n = 0;

	while ((step = next_section(&p, end, &open, &close, &d, &s)) > 0 && (d != device || s != subsystem))
		;
	if (step <= 0)
		return -1;
	for (q = open; e.id = 0, next_entry(xml, open, close, &q, &e) > 0;)
		n += !mig_time_sliced(xml, e.id);
	return n;
}

/*
 * The subsystem the environment file's text env has the identity hook present pf with (its GS_HOOK_ENV_SUBSYSTEM variable, read as the
 * hook reads it: "0x" and 1 to 4 hex digits, not zero): 1 with *sub; 0 when env names none; -1 when its value is one the hook refuses.
 */
static int env_subsystem(const char *env, const struct gs_addr *pf, unsigned int *sub)
{
	char var[GS_HOOK_ENV_SUBSYSTEM_SIZE + 1];
	size_t k;

	gs_hook_subsystem_var(var, sizeof(var) - 1, pf->domain, pf->bus, pf->slot, pf->func);
	k = strlen(var);
	var[k++] = '=';
	var[k] = '\0';
	for (const char *l = env; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL) {
		size_t n = strcspn(l, "\n"), digits;

		if (n <= k || strncmp(l, var, k) != 0)
			continue;
		l += k;
		n -= k;
		if (n == 0)
			return 0;
		digits = n - 2;
		if (n < 3 || l[0] != '0' || (l[1] != 'x' && l[1] != 'X') || digits > 4 || strspn(l + 2, "0123456789abcdefABCDEF") < digits)
			return -1;
		*sub = (unsigned int)strtoul(l + 2, NULL, 16);
		return *sub ? 1 : -1;
	}
	return 0;
}

unsigned int gs_type_table_presented_check(const char *sys, const struct gs_config *cfg, const char *state_dir, FILE *f, const char *prefix)
{
	struct paths p;
	char *env = NULL, *xml = NULL;
	size_t len;
	unsigned int bad = 0;

	if (paths_of(state_dir, &p) || gs_read_whole(p.env, &env, &len, 1 << 20))
		return 0;
	if (gs_read_whole(p.table, &xml, &len, 64u << 20)) {
		fprintf(f, "%sthe environment file %s points nvidia-vgpud at the vGPU type table %s, which cannot be read, so nvidia-vgpud offers "
			"no vGPU type; " TT_FIX "\n", prefix, p.env, p.table);
		free(env);
		return 1;
	}
	for (unsigned int i = 0; i < cfg->nbdfs; i++) {
		const struct gs_target *t;
		struct gs_card c;
		unsigned int sub = 0;
		int named;

		gs_card_inspect(sys, &cfg->bdfs[i], &c);
		if (!c.present || !(t = target_of(&c)))
			continue;
		if ((named = env_subsystem(env, &c.pf, &sub)) < 0) {
			fprintf(f, "%s%s: the environment file %s gives the identity hook a subsystem it refuses, so nvidia-vgpud sees this GPU as it is "
				"and offers it no vGPU type; " TT_FIX "\n", prefix, c.pf.str, p.env), bad++;
			continue;
		}
		if (!named)
			sub = t->subsystem;
		if (section_entries(xml, len, t->device, sub) < 0)
			fprintf(f, "%s%s: the identity hook presents it to nvidia-vgpud as 10de:%04x subsystem 0x%04X (%s), and the vGPU type table %s "
				"has no section 0x%04X/0x%X, so nvidia-vgpud offers it no vGPU type; " TT_FIX "\n", prefix, c.pf.str, t->device, sub,
				named ? "from the environment file" : "the identity's own", p.table, t->device, sub), bad++;
	}
	free(env);
	free(xml);
	return bad;
}

void gs_type_table_published(const struct gs_host *h, const struct gs_config *cfg, FILE *f, const char *prefix)
{
	struct paths p;
	char boot[GS_PATH_MAX], kind[16] = "", sha[65] = "", now[65], *text = NULL, *xml = NULL, *env = NULL, *out;
	const char *record = build_record(h);
	size_t len, elen;
	unsigned int refused = 0;
	int journal = 0;

	/* Only a generated table NVIDIA's driver registered at this boot is the list the daemon published from. */
	if (!cfg->nbdfs || !h->capture || paths_of(h->state_dir, &p) ||
	    gs_pathf(boot, sizeof(boot), "%s/" GS_TYPE_TABLE_BOOT_NAME, h->run_dir ? h->run_dir : GS_RUN_DIR) || gs_read_whole(boot, &text, &len, 4096))
		return;
	if (sscanf(text, "%15s %64s", kind, sha) != 2 || strcmp(kind, "filtered") != 0 || gs_sha256_file(p.table, now) || strcmp(now, sha) != 0 ||
	    gs_read_whole(p.table, &xml, &len, 64u << 20) || gs_read_whole(p.env, &env, &elen, 1 << 20) || !(out = malloc(1 << 17))) {
		free(text);
		free(xml);
		free(env);
		return;
	}
	free(text);
	for (unsigned int i = 0; i < cfg->nbdfs; i++) {
		const char *argv[] = { "nvidia-smi", "vgpu", "-s", "-v", "-i", NULL, NULL };
		char id[32];
		const struct gs_target *t;
		struct gs_card c;
		unsigned int sub = 0, want, got = 0;
		int n;

		gs_card_inspect(h->sys, &cfg->bdfs[i], &c);
		if (!c.present || !(t = target_of(&c)) || strcmp(c.driver, "nvidia") != 0 || env_subsystem(env, &c.pf, &sub) < 0)
			continue;
		/* The section of the subsystem the hook presents the GPU with (D171); gs_type_table_presented_check() says a missing one. */
		if ((n = section_entries(xml, len, t->device, sub ? sub : t->subsystem)) <= 0)
			continue;
		want = (unsigned int)n;
		snprintf(id, sizeof(id), "%08x:%02x:%02x.%x", c.pf.domain, c.pf.bus, c.pf.slot, c.pf.func);
		argv[5] = id;
		/* nvidia-smi that cannot read the GPU is the management-library line's; nothing is counted then. */
		if (h->capture(argv, out, 1 << 17) != 0)
			continue;
		for (const char *q = out; (q = strstr(q, "vGPU Type ID")); q++)
			got++;
		if (got >= want)
			continue;
		if (!journal++)
			refused = gs_vgpud_refusals(h);
		if (refused)
			fprintf(f, "%sNVIDIA's daemon refused %u type entr%s for %s: its journal of this boot logs \"failed to set vGPU config "
				"information\", and it publishes %u of the %u vGPU types the generated table holds for this GPU. ", prefix, want - got,
				want - got == 1 ? "y" : "ies", c.pf.str, got, want);
		else
			fprintf(f, "%sNVIDIA's daemon publishes %u of the %u vGPU types the generated table holds for %s; its journal of this boot names no "
				"refused entry. ", prefix, got, want, c.pf.str);
		if (!record || !gs_exists(record))
			fprintf(f, "geforce-sriov has no record of the installed driver build, so whether it carries the type-table-accept row (which lets "
				"the daemon accept the generated entries) is not known. Run: sudo geforce-sriov rebuild, then reboot\n");
		else if (!gs_type_table_record_has_row(record))
			fprintf(f, "The build record of the installed driver does not list the type-table-accept row, which lets the daemon accept the "
				"generated entries. Run: sudo geforce-sriov rebuild, then reboot\n");
		else
			fprintf(f, "The build record of the installed driver lists the type-table-accept row. Run: sudo geforce-sriov report and paste the "
				"report into " GS_REPORT_FORM_URL "\n");
	}
	free(out);
	free(xml);
	free(env);
}

int gs_type_table_remove(const char *state_dir)
{
	struct paths p;
	int failed = 0;

	if (paths_of(state_dir, &p))
		return -1;
	if (remove_all(&p, &failed))
		printf("removed the vGPU type table %s, its record and the environment file of nvidia-vgpud\n", p.table);
	return failed ? -1 : 0;
}
