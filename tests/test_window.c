// SPDX-License-Identifier: MIT
/*
 * The bridge-window rule (include/gs_window.h, src/window.c). Each check names the failure it exists to catch.
 *
 * KNOWN: the kernel's sizing is Linux v6.18 drivers/pci/setup-bus.c pbus_size_mem() with a realloc list; the hand-computed
 * cases below are worked out from calculate_mem_align() and calculate_memsize() of that file, and kernel_size() is a second,
 * line-for-line transliteration written with the kernel's own idioms (mask ALIGN, __ffs, the aligns[] array), so that a
 * mistake in the shared reading shows up in the hand cases and a mistake in the code shows up against the transliteration.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "gs_lifecycle.h"
#include "gs_window.h"
#include "tmpdir.h"

static int failed, passed;
#define CHECK(c, ...) do { if (c) passed++; else { failed++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

#define MIB (1ull << 20)
#define KIB (1ull << 10)
#define GIB (1ull << 30)

/* ---- the kernel's algorithm, transliterated ---------------------------------- */

#define K_ALIGN(x, a) (((x) + (a) - 1) & ~((a) - 1))

struct kres {
	unsigned long long size, align;
	int optional; /* pci_resource_is_optional(): an SR-IOV BAR (size already times the VFs) or an expansion ROM */
};

static unsigned long long k_mem_align(const unsigned long long *aligns, int max_order)
{
	unsigned long long align = 0, min_align = 0;
	int order;

	for (order = 0; order <= max_order; order++) {
		unsigned long long align1 = 1;

		align1 <<= order + __builtin_ctzll(MIB);
		if (!align)
			min_align = align1;
		else if (K_ALIGN(align + min_align, min_align) < align1)
			min_align = align1 >> 1;
		align += aligns[order];
	}
	return min_align;
}

/* pbus_size_mem(bus, type, min_size 0, add_size 0, realloc_head non-NULL): the size1 it asks for, or size0 without optional resources. */
static unsigned long long kernel_size(const struct kres *res, int n)
{
	unsigned long long aligns[28], size = 0, children_add_size = 0, add_align = 0, min_align, size0, size1 = 0;
	int order, max_order = 0, have_opt = 0;

	memset(aligns, 0, sizeof(aligns));
	for (int i = 0; i < n; i++) {
		unsigned long long r_size = res[i].size, align = res[i].align;

		if (res[i].optional) {
			if (align > add_align)
				add_align = align;
			children_add_size += r_size;
			have_opt = 1;
			continue;
		}
		order = __builtin_ctzll(align) - __builtin_ctzll(MIB);
		if (order < 0)
			order = 0;
		size += r_size > align ? r_size : align;
		if (r_size <= align)
			aligns[order] += align;
		if (order > max_order)
			max_order = order;
	}
	min_align = k_mem_align(aligns, max_order);
	if (min_align < MIB)
		min_align = MIB;
	size0 = K_ALIGN(size, min_align);
	if (have_opt) {
		if (min_align > add_align)
			add_align = min_align;
		size1 = K_ALIGN(size + children_add_size, add_align);
	}
	return size1 > size0 ? size1 : size0;
}

static unsigned long long rng_state = 0x9e3779b97f4a7c15ull;

static unsigned long long rnd(void)
{
	rng_state ^= rng_state << 13;
	rng_state ^= rng_state >> 7;
	rng_state ^= rng_state << 17;
	return rng_state;
}

static unsigned long long rnd_to(unsigned long long n)
{
	return rnd() % n;
}

/* A power of two from 2^lo to 2^hi. */
static unsigned long long rnd_pow2(unsigned int lo, unsigned int hi)
{
	return 1ull << (lo + rnd_to(hi - lo + 1));
}

/* ---- hand-computed cases: the kernel's numbers worked out on paper ------------ */

static void fixed(struct gs_win_bus *b, unsigned long long size, int prefetch)
{
	b->fixed[b->nfixed].size = size;
	b->fixed[b->nfixed].align = size;
	b->fixed[b->nfixed].prefetch = prefetch;
	b->nfixed++;
}

static void vfbar(struct gs_win_bus *b, unsigned int idx, unsigned long long size, int prefetch)
{
	b->vf[idx].present = 1;
	b->vf[idx].size = size;
	b->vf[idx].prefetch = prefetch;
}

static void test_hand_cases(void)
{
	struct gs_win_bus b;

	/* One 16 MiB BAR: order 4, nothing smaller, min_align walks 1M..16M, size 16M. Catches a window rounded to the wrong grain. */
	memset(&b, 0, sizeof(b));
	fixed(&b, 16 * MIB, 0);
	CHECK(gs_win_need(&b, 0, 0) == 16 * MIB, "one 16 MiB BAR needs %llu", gs_win_need(&b, 0, 0));
	CHECK(gs_win_need(&b, 0, 1) == 0, "nothing in the prefetchable window needs no window: %llu", gs_win_need(&b, 0, 1));

	/*
	 * A 16 MiB BAR and a 4 KiB BAR: aligns[0] = 4K, aligns[4] = 16M. calculate_mem_align: order 0 min=1M; order 1 ALIGN(4K+1M,1M)=2M
	 * is not below 2M; order 2 ALIGN(4K+1M,1M)=2M < 4M so min=2M; order 3 ALIGN(4K+2M,2M)=4M < 8M so min=4M; order 4
	 * ALIGN(4K+4M,4M)=8M < 16M so min=8M. size = ALIGN(16M+4K, 8M) = 24 MiB. Catches the sum being rounded to 1 MiB only (17 MiB).
	 */
	memset(&b, 0, sizeof(b));
	fixed(&b, 16 * MIB, 0);
	fixed(&b, 4 * KIB, 0);
	CHECK(gs_win_need(&b, 0, 0) == 24 * MIB, "16 MiB + 4 KiB needs %llu, not 24 MiB", gs_win_need(&b, 0, 0));

	/* 4M + 2M + 1M: a sum that is not a power of two (7 MiB) and keeps min_align at 1M (ALIGN(1M+1M,1M)=2M is not below 2M, and so on). */
	memset(&b, 0, sizeof(b));
	fixed(&b, 4 * MIB, 0);
	fixed(&b, 2 * MIB, 0);
	fixed(&b, 1 * MIB, 0);
	CHECK(gs_win_need(&b, 0, 0) == 7 * MIB, "4+2+1 MiB needs %llu, not 7 MiB", gs_win_need(&b, 0, 0));

	/*
	 * 16 MiB PF BAR0 and a 4 KiB function, plus 4 VFs of one 256 KiB BAR: optional = 1 MiB, add_align = 256K; min_align from the fixed
	 * BARs is 8M (above); size1 = ALIGN(16M+4K+1M, max(8M, 256K)) = ALIGN(17M+4K, 8M) = 24 MiB. Catches the VF BARs being rounded
	 * on their own, or added to the alignment sums (which would give 32 MiB).
	 */
	memset(&b, 0, sizeof(b));
	fixed(&b, 16 * MIB, 0);
	fixed(&b, 4 * KIB, 0);
	vfbar(&b, 0, 256 * KIB, 0);
	CHECK(gs_win_need(&b, 4, 0) == 24 * MIB, "16M+4K and 4 x 256K needs %llu, not 24 MiB", gs_win_need(&b, 4, 0));
	CHECK(gs_win_need(&b, 0, 0) == 24 * MIB, "no VFs: the fixed BARs alone, %llu", gs_win_need(&b, 0, 0));
	/* 32 VFs: 8 MiB more; ALIGN(16M+4K+8M, 8M) = 32 MiB */
	CHECK(gs_win_need(&b, 32, 0) == 32 * MIB, "32 x 256K needs %llu, not 32 MiB", gs_win_need(&b, 32, 0));

	/*
	 * A card of the shape the lab hosts show: BAR0 16 MiB (non-prefetch), BAR1 256 MiB (prefetch); VF BAR0 256 KiB (non-prefetch),
	 * VF BAR2 256 MiB and VF BAR4 32 MiB (prefetch). Six VFs. Non-prefetch window: fixed 16M (min_align 16M), optional 1.5M, size1 =
	 * ALIGN(17.5M, 16M) = 32 MiB. Prefetch window: fixed 256M (min_align 256M), optional 6*(256M+32M) = 1728M, add_align 256M,
	 * size1 = ALIGN(1984M, 256M) = 2048 MiB.
	 */
	memset(&b, 0, sizeof(b));
	fixed(&b, 16 * MIB, 0);
	fixed(&b, 256 * MIB, 1);
	vfbar(&b, 0, 256 * KIB, 0);
	vfbar(&b, 2, 256 * MIB, 1);
	vfbar(&b, 4, 32 * MIB, 1);
	CHECK(gs_win_need(&b, 6, 0) == 32 * MIB, "six VFs, non-prefetch window: %llu", gs_win_need(&b, 6, 0));
	CHECK(gs_win_need(&b, 6, 1) == 2048 * MIB, "six VFs, prefetchable window: %llu", gs_win_need(&b, 6, 1));
	/* One VF: 256M + 288M = 544M, ALIGN(544M, 256M) = 768 MiB: the rounding is to the largest VF BAR, not to 1 MiB. */
	CHECK(gs_win_need(&b, 1, 1) == 768 * MIB, "one VF, prefetchable window: %llu", gs_win_need(&b, 1, 1));

	/* An expansion ROM is optional like an SR-IOV BAR: 16M BAR + 1M ROM: ALIGN(17M, 16M) = 32 MiB (not 16M). */
	memset(&b, 0, sizeof(b));
	fixed(&b, 16 * MIB, 0);
	b.optional[0].size = MIB;
	b.optional[0].align = MIB;
	b.nopt = 1;
	CHECK(gs_win_need(&b, 0, 0) == 32 * MIB, "16M BAR and a 1M ROM: %llu", gs_win_need(&b, 0, 0));

	/* A window nothing uses is 0, whatever the count: VF BARs of the other kind do not make a window. */
	memset(&b, 0, sizeof(b));
	vfbar(&b, 0, 256 * KIB, 0);
	CHECK(gs_win_need(&b, 8, 1) == 0 && gs_win_need(&b, 8, 0) == 2 * MIB, "VF BARs only: np %llu pf %llu", gs_win_need(&b, 8, 0),
	      gs_win_need(&b, 8, 1));
}

/* ---- the code against the transliteration over generated buses -------------- */

static void test_differential(void)
{
	unsigned int bad = 0;

	for (unsigned int round = 0; round < 20000; round++) {
		struct kres res[16];
		struct gs_win_bus b;
		unsigned int nres = 0, nfix = 1 + (unsigned int)rnd_to(5), nvf = (unsigned int)rnd_to(4), count = 1 + (unsigned int)rnd_to(32);
		unsigned long long want, got;

		for (unsigned int i = 0; i < nfix; i++) {
			unsigned long long s = rnd_pow2(12, 34);

			res[nres].size = s;
			res[nres].align = s;
			res[nres++].optional = 0;
		}
		for (unsigned int i = 0; i < nvf; i++) {
			unsigned long long s = rnd_pow2(12, 30);

			res[nres].size = s * count; /* the kernel's resource: per-VF size times the VFs */
			res[nres].align = s;
			res[nres++].optional = 1;
		}
		memset(&b, 0, sizeof(b));
		for (unsigned int i = 0; i < nres; i++) {
			if (res[i].optional) {
				b.vf[b.vf[0].present ? (b.vf[1].present ? 2 : 1) : 0].present = 1;
				for (unsigned int j = 0; j < 3; j++)
					if (!b.vf[j].size) {
						b.vf[j].size = res[i].align;
						b.vf[j].present = 1;
						break;
					}
			} else {
				b.fixed[b.nfixed].size = res[i].size;
				b.fixed[b.nfixed].align = res[i].align;
				b.nfixed++;
			}
		}
		want = kernel_size(res, (int)nres);
		got = gs_win_need(&b, count, 0);
		if (want != got && bad++ < 5)
			CHECK(0, "round %u: %u fixed, %u VF BARs, %u VFs: the kernel sizes %llu, the code %llu", round, nfix, nvf, count, want, got);
	}
	CHECK(bad == 0, "%u buses disagree with the kernel's sizing", bad);
}

/* ---- the placement against an independent first-fit, and the property over generated buses ---- */

struct oitem {
	unsigned long long size, align;
};

static int oitem_cmp(const void *a, const void *b)
{
	const struct oitem *x = a, *y = b;

	if (x->align != y->align)
		return x->align < y->align ? 1 : -1;
	return x->size < y->size ? 1 : x->size > y->size ? -1 : 0;
}

/*
 * First fit by free intervals (the code scans placed ranges instead): the largest alignment first, each at the lowest aligned
 * address of the first free interval that holds it. 1 when all are placed in [start, start+size); *top the end of the highest.
 */
static int oracle_place(const struct gs_win_bus *b, unsigned int count, int prefetch, unsigned long long start, unsigned long long size,
			unsigned long long *top)
{
	struct oitem it[64];
	unsigned long long lo[64], hi[64];
	unsigned int n = 0, nfree = 1;

	for (unsigned int i = 0; i < b->nfixed; i++)
		if (b->fixed[i].prefetch == prefetch) {
			it[n].size = b->fixed[i].size;
			it[n++].align = b->fixed[i].align;
		}
	for (unsigned int j = 0; j < GS_WIN_VF_BARS; j++)
		if (b->vf[j].present && b->vf[j].prefetch == prefetch) {
			it[n].size = b->vf[j].size * count;
			it[n++].align = b->vf[j].size;
		}
	qsort(it, n, sizeof(it[0]), oitem_cmp);
	lo[0] = start;
	hi[0] = size ? start + size : ~0ull;
	*top = start;
	for (unsigned int i = 0; i < n; i++) {
		unsigned int f;

		for (f = 0; f < nfree; f++) {
			unsigned long long a = (lo[f] + it[i].align - 1) / it[i].align * it[i].align;

			if (a + it[i].size <= hi[f]) {
				/* split the interval around [a, a+size) */
				if (a + it[i].size < hi[f]) {
					lo[nfree] = a + it[i].size;
					hi[nfree++] = hi[f];
				}
				hi[f] = a;
				if (a + it[i].size > *top)
					*top = a + it[i].size;
				/* keep the intervals in address order */
				for (unsigned int x = nfree - 1; x > f + 1 && nfree > 1; x--)
					if (lo[x] < lo[x - 1]) {
						unsigned long long t = lo[x]; lo[x] = lo[x - 1]; lo[x - 1] = t;
						t = hi[x]; hi[x] = hi[x - 1]; hi[x - 1] = t;
					}
				break;
			}
		}
		if (f == nfree)
			return 0;
	}
	return 1;
}

static unsigned long long oracle_extent(const struct gs_win_bus *b, unsigned int count, int prefetch)
{
	unsigned long long top;

	oracle_place(b, count, prefetch, 0, 0, &top);
	return (top + MIB - 1) / MIB * MIB;
}

/* The verdict, from the oracle's placement. */
static enum gs_win_verdict oracle_verdict(const struct gs_win_bus *b, unsigned int n, const struct gs_win_have *h, int may_grow)
{
	unsigned long long top, ext[2], sz[2] = { h->np, h->pref }, st[2] = { h->np_start, h->pref_start }, room[2] = { h->room_np, h->room_pref };
	int ok[2] = { h->np_ok, h->pref_ok }, rok[2] = { h->room_np_ok, h->room_pref_ok }, fits[2], unknown = 0;

	for (int k = 0; k < 2; k++) {
		ext[k] = oracle_extent(b, n, k);
		if (ext[k] && !ok[k])
			return GS_WIN_NO_WINDOW;
		fits[k] = !ext[k] || oracle_place(b, n, k, st[k], sz[k], &top);
	}
	if (fits[0] && fits[1])
		return GS_WIN_FITS;
	if (!may_grow)
		return GS_WIN_SHORT;
	for (int k = 0; k < 2; k++) {
		unsigned long long gap = ext[k] > sz[k] ? ext[k] - sz[k] : 0;

		if (!gap || fits[k])
			continue;
		if (!rok[k])
			unknown = 1;
		else if (gap > room[k])
			return GS_WIN_SHORT;
	}
	return unknown ? GS_WIN_GROW_UNKNOWN : GS_WIN_GROWS;
}

static void test_property(void)
{
	unsigned int rounds = 0, limited = 0, unlimited = 0, zero = 0, unknown = 0, bad = 0, nonmono = 0, misplaced = 0;

	for (unsigned int round = 0; round < 30000; round++) {
		struct gs_win_bus b;
		struct gs_win_have h;
		unsigned int ceiling = 1 + (unsigned int)rnd_to(32), n, best = 0, got;
		int may_grow = (int)rnd_to(2), certain, any_unknown = 0;

		memset(&b, 0, sizeof(b));
		memset(&h, 0, sizeof(h));
		/* the card's own BARs and a neighbor's: non-power-of-two sums arise from several sizes */
		for (unsigned int i = 0, k = 1 + (unsigned int)rnd_to(4); i < k; i++)
			fixed(&b, rnd_pow2(12, 33), (int)rnd_to(2));
		for (unsigned int i = 0, k = 1 + (unsigned int)rnd_to(3); i < k; i++)
			vfbar(&b, i * 2, rnd_pow2(12, 29), (int)rnd_to(2));
		h.read_ok = h.np_ok = h.pref_ok = 1;
		h.np = (1 + rnd_to(64)) * MIB;
		h.pref = (1 + rnd_to(8192)) * MIB;
		/* the window need not start at an aligned address: only MiB aligned, as a bridge window is */
		h.np_start = (0x100 + rnd_to(0x1000)) * MIB;
		h.pref_start = (0x1000 + rnd_to(0x100000)) * MIB;
		if (rnd_to(4)) {
			h.room_np_ok = h.room_pref_ok = 1;
			h.room_np = rnd_to(64) * MIB;
			h.room_pref = rnd_to(16384) * MIB;
		} else if (rnd_to(2)) {
			h.room_np_ok = 1; /* only one of the two rooms is known */
			h.room_np = rnd_to(64) * MIB;
		}
		got = gs_win_max_vfs(&b, &h, ceiling, may_grow, &certain);
		rounds++;
		for (n = 1; n <= ceiling; n++) {
			enum gs_win_verdict v = gs_win_verdict(&b, n, &h, may_grow), o = oracle_verdict(&b, n, &h, may_grow);

			if (v != o) {
				misplaced++;
				CHECK(0, "round %u count %u: the code says verdict %d, the independent placement %d (np %llu@%llx pref %llu@%llx)", round, n,
				      (int)v, (int)o, h.np, h.np_start, h.pref, h.pref_start);
			}
			if (o == GS_WIN_FITS || o == GS_WIN_GROWS || (o == GS_WIN_GROW_UNKNOWN && may_grow)) {
				best = n;
				any_unknown |= o == GS_WIN_GROW_UNKNOWN;
			}
		}
		/* a count that fits keeps every smaller count fitting, or the maximum is no bound on the counts below it */
		for (n = 1; n < best; n++) {
			enum gs_win_verdict o = oracle_verdict(&b, n, &h, may_grow);

			if (!(o == GS_WIN_FITS || o == GS_WIN_GROWS || o == GS_WIN_GROW_UNKNOWN)) {
				nonmono++;
				CHECK(0, "round %u: %u fits but %u does not (verdict %d)", round, best, n, (int)o);
				break;
			}
		}
		if (got != best) {
			bad++;
			CHECK(0, "round %u: gs_win_max_vfs says %u, the largest fitting count is %u (ceiling %u, may_grow %d)", round, got, best, ceiling,
			      may_grow);
			continue;
		}
		if (got) {
			enum gs_win_verdict o = oracle_verdict(&b, got, &h, may_grow);

			if (!(o == GS_WIN_FITS || o == GS_WIN_GROWS || (o == GS_WIN_GROW_UNKNOWN && may_grow))) {
				bad++;
				CHECK(0, "round %u: the chosen count %u does not fit (verdict %d)", round, got, (int)o);
			}
			if (got < ceiling && oracle_verdict(&b, got + 1, &h, may_grow) != GS_WIN_SHORT &&
			    oracle_verdict(&b, got + 1, &h, may_grow) != GS_WIN_NO_WINDOW) {
				bad++;
				CHECK(0, "round %u: %u is chosen and %u is not refused", round, got, got + 1);
			}
		} else {
			zero++;
		}
		if (certain && any_unknown) {
			bad++;
			CHECK(0, "round %u: the answer rests on an unreadable room but says certain", round);
		}
		limited += got < ceiling;
		unlimited += got == ceiling;
		unknown += !certain;
	}
	CHECK(bad == 0 && nonmono == 0 && misplaced == 0, "%u max-count errors, %u non-monotone buses, %u verdict differences", bad, nonmono, misplaced);
	/* The generator reaches every branch: a property that held because it never limited, or never fit, would prove nothing. */
	CHECK(limited > rounds / 10 && unlimited > rounds / 10 && zero > 50 && unknown > 50,
	      "the generator covers the cases: %u limited, %u unlimited, %u none fit, %u uncertain of %u", limited, unlimited, zero, unknown, rounds);
}

/*
 * A card as measured: the prefetchable window grew from 16705 to 18146 MiB and holds the 16 GiB BAR1, a
 * 32 MiB BAR, and six VFs of 256 MiB + 32 MiB. A fit rule that asked the kernel's request (pbus_size_mem rounds that sum up to 24 GiB)
 * would give this card no VF at all; the placement gives one VF in 16705 MiB and six in 18146 MiB.
 */
static void test_bw25(void)
{
	struct gs_win_bus b;
	struct gs_win_have h;
	int certain;

	memset(&b, 0, sizeof(b));
	memset(&h, 0, sizeof(h));
	fixed(&b, 16 * MIB, 0);
	fixed(&b, 16384 * MIB, 1);
	fixed(&b, 32 * MIB, 1);
	vfbar(&b, 0, 256 * KIB, 0);
	vfbar(&b, 2, 256 * MIB, 1);
	vfbar(&b, 4, 32 * MIB, 1);
	h.read_ok = h.np_ok = h.pref_ok = 1;
	h.np = 18 * MIB;
	h.np_start = 0x90000000ull;
	h.pref_start = 0x3800000000ull;
	h.pref = 16705 * MIB;
	CHECK(gs_win_max_vfs(&b, &h, 32, 0, &certain) == 1 && certain, "16705 MiB holds %u VFs, not one more", gs_win_max_vfs(&b, &h, 32, 0, &certain));
	h.pref = 18146 * MIB;
	CHECK(gs_win_max_vfs(&b, &h, 32, 0, &certain) == 6, "18146 MiB holds %u VFs, six", gs_win_max_vfs(&b, &h, 32, 0, &certain));
	/* The kernel's own request for the same bus is the larger number: that is why it is not the fit bound. */
	CHECK(gs_win_need(&b, 6, 1) > 18146 * MIB, "the kernel's request %llu MiB is above the window the card works with",
	      gs_win_need(&b, 6, 1) / MIB);
	/* The 18 MiB non-prefetchable window holds the 16 MiB BAR0 and the VFs' 256 KiB BARs (no 24 MiB request is needed). */
	CHECK(gs_win_place(&b, 6, 0, h.np_start, h.np), "16 MiB + 6 x 256 KiB in 18 MiB");
	CHECK(gs_win_place(&b, 8, 0, h.np_start, h.np), "eight VFs also fit: 16 + 2 = 18 MiB");
	CHECK(!gs_win_place(&b, 9, 0, h.np_start, h.np), "nine VFs do not: 16 + 2.25 MiB is above 18 MiB");
	/* A window that starts only 1 MiB aligned loses the room below the largest alignment. */
	h.pref_start = 0x3800000000ull + MIB;
	h.pref = 18146 * MIB;
	CHECK(gs_win_max_vfs(&b, &h, 32, 0, &certain) < 6, "a window start that is not aligned costs the room below the 16 GiB BAR");
}

/* ---- sizes from the device ------------------------------------------------------ */

static void test_mask(void)
{
	int is64, pref;

	/* A 32-bit non-prefetchable BAR of 256 KiB reads fffc0000 after the all-ones write. */
	CHECK(gs_win_size_from_mask(0xfffc0000u, 0, &is64, &pref) == 256 * KIB && !is64 && !pref, "256 KiB BAR");
	/* A 64-bit prefetchable BAR of 256 MiB: low 0xf000000c, high 0xffffffff. */
	CHECK(gs_win_size_from_mask(0xf000000cu, 0xffffffffu, &is64, &pref) == 256 * MIB && is64 && pref, "256 MiB 64-bit BAR");
	/* A 64-bit BAR of 64 GiB: nothing in the low half, the lowest set bit is in the high half (the pci_size() rule, not ~mask+1). */
	CHECK(gs_win_size_from_mask(0x0000000cu, 0xfffffff0u, &is64, &pref) == 64 * GIB && is64 && pref, "64 GiB BAR sized from the high half");
	/* A high half that decodes fewer address bits (0xff) still gives the lowest set bit. */
	CHECK(gs_win_size_from_mask(0xc000000cu, 0x000000ffu, &is64, &pref) == 1 * GIB && is64, "a high half with 8 address bits");
	/* A BAR that is not implemented reads zero; an I/O BAR is no VF BAR. */
	CHECK(gs_win_size_from_mask(0, 0, &is64, &pref) == 0, "not implemented");
	CHECK(gs_win_size_from_mask(0xffffff01u, 0, &is64, &pref) == 0, "I/O BAR");
}

static void put32(unsigned char *p, unsigned int v)
{
	p[0] = (unsigned char)v;
	p[1] = (unsigned char)(v >> 8);
	p[2] = (unsigned char)(v >> 16);
	p[3] = (unsigned char)(v >> 24);
}

static void test_parse_config(void)
{
	unsigned char cfg[4096];
	struct gs_win_sriov sr;

	/* SR-IOV at 0x160 (TotalVFs 6, three 64-bit prefetchable BARs), the VF Resizable BAR capability at 0x200 for BARs 2 and 4. */
	memset(cfg, 0, sizeof(cfg));
	put32(cfg + 0x100, 0x0001000bu | (0x160u << 20)); /* some other capability first, the walk must follow the chain */
	put32(cfg + 0x160, 0x10u | (1u << 16) | (0x200u << 20));
	cfg[0x160 + 0x08] = 0;           /* VF Enable clear */
	cfg[0x160 + 0x0e] = 6;           /* TotalVFs */
	put32(cfg + 0x160 + 0x24, 0xc);
	put32(cfg + 0x160 + 0x2c, 0xc);
	put32(cfg + 0x160 + 0x34, 0xc);
	put32(cfg + 0x200, 0x24u | (1u << 16));
	put32(cfg + 0x200 + 0x08, 2u << 5 | 2u | (8u << 8));  /* BAR index 2, size field 8: 256 MiB; two entries */
	put32(cfg + 0x200 + 0x10, 4u | (5u << 8));            /* BAR index 4, size field 5: 32 MiB */
	gs_win_parse_config(cfg, sizeof(cfg), 0, &sr);
	CHECK(sr.found && sr.pos == 0x160 && sr.total_vfs == 6 && !(sr.ctrl & 1), "SR-IOV capability found through the chain: pos %#x total %u",
	      sr.pos, sr.total_vfs);
	CHECK(sr.bar_reg[0] == 0xc && sr.bar_reg[2] == 0xc && sr.bar_reg[4] == 0xc && sr.bar_reg[1] == 0, "the VF BAR registers are read");
	CHECK(sr.rebar_has[2] && sr.rebar_size[2] == 256 * MIB && sr.rebar_has[4] && sr.rebar_size[4] == 32 * MIB && !sr.rebar_has[0],
	      "VF Resizable BAR sizes: 2 -> %llu, 4 -> %llu", sr.rebar_size[2], sr.rebar_size[4]);

	/* An unprivileged read stops at 256 bytes: nothing is found, and nothing is guessed. */
	gs_win_parse_config(cfg, 256, 0, &sr);
	CHECK(!sr.found, "a 256 byte config space shows no SR-IOV capability");
	/* A card that unlinks its capability (Ada, Ampere) is found at the offset of the device table, when the header there says SR-IOV. */
	memset(cfg, 0, sizeof(cfg));
	put32(cfg + 0x134, 0x10u | (1u << 16));
	cfg[0x134 + 0x0e] = 4;
	gs_win_parse_config(cfg, sizeof(cfg), 0x134, &sr);
	CHECK(sr.found && sr.pos == 0x134 && sr.total_vfs == 4, "a capability outside the chain is found at its table offset");
	gs_win_parse_config(cfg, sizeof(cfg), 0x138, &sr);
	CHECK(!sr.found, "an offset whose header is not SR-IOV finds nothing");
	gs_win_parse_config(cfg, sizeof(cfg), 0, &sr);
	CHECK(!sr.found, "without an offset the unlinked capability is not found");
	/* A loop in the chain ends. */
	memset(cfg, 0, sizeof(cfg));
	put32(cfg + 0x200, 0x24u | (1u << 16));
	put32(cfg + 0x200, 0x24u | (1u << 16) | (0x100u << 20));
	put32(cfg + 0x100, 0x0001000bu | (0x200u << 20));
	gs_win_parse_config(cfg, sizeof(cfg), 0, &sr);
	CHECK(!sr.found, "a looping capability chain ends");
}

/* ---- a card on a fixture root -------------------------------------------------- */

static char root[GS_PATH_MAX];
static int probe_calls;

static void wr(const char *rel, const void *data, size_t n)
{
	char p[GS_PATH_MAX], dir[GS_PATH_MAX], *slash;
	FILE *f;

	gs_pathf(p, sizeof(p), "%s/%s", root, rel);
	gs_copy(dir, sizeof(dir), p);
	slash = strrchr(dir, '/');
	*slash = '\0';
	gs_mkdir_p(dir, 0755);
	f = fopen(p, "w");
	if (!f || fwrite(data, 1, n, f) != n) {
		perror(p);
		exit(2);
	}
	fclose(f);
}

static void wrs(const char *rel, const char *text)
{
	wr(rel, text, strlen(text));
}

#define BR "devices/pci0000:00/0000:00:01.0"
#define PF BR "/0000:01:00.0"

/* One PF behind one bridge; the bridge shows np and pref MiB windows, the root above it room_np and room_pref (0: no resource file). */
static void make_host(const char *name, const char *device, unsigned int np_mib, unsigned int pref_mib, unsigned int room_np_mib,
		      unsigned int room_pref_mib)
{
	char text[512], link[GS_PATH_MAX];

	gs_pathf(root, sizeof(root), "%s/%s", getenv("GS_TEST_TMP"), name);
	wrs(BR "/vendor", "0x8086\n");
	wrs(BR "/device", "0x1901\n");
	wrs(BR "/class", "0x060400\n");
	wrs(BR "/power/control", "auto\n");
	wrs(BR "/power/runtime_status", "active\n");
	wrs(BR "/pci_bus/0000:01/rescan", "");
	snprintf(text, sizeof(text), "0x0000000000001000 0x0000000000001fff 0x0000000000000101\n"
				     "0x0000000090000000 0x%016llx 0x0000000000000200\n"
				     "0x0000000380000000 0x%016llx 0x0000000000002200\n",
		 0x90000000ull + np_mib * MIB - 1, 0x380000000ull + pref_mib * MIB - 1);
	wrs(BR "/resource", text);
	if (room_np_mib || room_pref_mib) {
		/* the host bridge's windows: this bridge's own window is part of what is used */
		snprintf(text, sizeof(text), "0x0000000000000000 0x0000000000000fff 0x0000000000000101\n"
					     "0x0000000090000000 0x%016llx 0x0000000000000200\n"
					     "0x0000000380000000 0x%016llx 0x0000000000002200\n",
			 0x90000000ull + (np_mib + room_np_mib) * MIB - 1, 0x380000000ull + (pref_mib + room_pref_mib) * MIB - 1);
		wrs("devices/pci0000:00/resource", text);
	}
	snprintf(text, sizeof(text), "0x%s\n", device);
	wrs(PF "/vendor", "0x10de\n");
	wrs(PF "/device", text);
	wrs(PF "/class", "0x030000\n");
	wrs(PF "/sriov_totalvfs", "4\n");
	wrs(PF "/sriov_numvfs", "0\n");
	wrs(PF "/resource", "0x0000000038000000 0x0000000038ffffff 0x0000000000040200\n"
			    "0x0000003800000000 0x000000380fffffff 0x000000000014220c\n"
			    "0 0 0\n0 0 0\n0 0 0\n0 0 0\n0 0 0\n"
			    "0 0 0\n0 0 0\n0 0 0\n0 0 0\n0 0 0\n0 0 0\n");
	wrs(PF "/power/control", "on\n");
	gs_pathf(link, sizeof(link), "%s/bus/pci/devices", root);
	gs_mkdir_p(link, 0755);
	gs_pathf(link, sizeof(link), "%s/bus/pci/devices/0000:01:00.0", root);
	if (symlink("../../../" PF, link))
		perror(link);
	gs_pathf(link, sizeof(link), "%s/bus/pci/devices/0000:00:01.0", root);
	if (symlink("../../../" BR, link))
		perror(link);
}

/* The PF's config space: SR-IOV at 0x160 with total TotalVFs, three 64-bit prefetchable VF BARs (0, 2, 4), VF Resizable BAR for 2 and 4. */
static void put_config(unsigned int total, int rebar, unsigned int bar2_log, unsigned int bar4_log)
{
	unsigned char cfg[4096];

	memset(cfg, 0, sizeof(cfg));
	put32(cfg + 0x100, 0x0001000bu | (0x160u << 20));
	put32(cfg + 0x160, 0x10u | (1u << 16) | ((rebar ? 0x200u : 0u) << 20));
	cfg[0x160 + 0x0e] = (unsigned char)total;
	put32(cfg + 0x160 + 0x24, 0x4); /* VF BAR0: 64-bit, not prefetchable */
	put32(cfg + 0x160 + 0x2c, 0xc);
	put32(cfg + 0x160 + 0x34, 0xc);
	if (rebar) {
		put32(cfg + 0x200, 0x24u | (1u << 16));
		put32(cfg + 0x200 + 0x08, 2u << 5 | 2u | (bar2_log << 8));
		put32(cfg + 0x200 + 0x10, 4u | (bar4_log << 8));
	}
	wr(PF "/config", cfg, sizeof(cfg));
}

/* VF BAR rows of the PF's resource file (BAR0 not prefetchable, 2 and 4 prefetchable): sizes are the aggregate over the TotalVFs register (rows 7, 9, 11). */
static void put_vf_rows(unsigned long long total0, unsigned long long total2, unsigned long long total4)
{
	char t[1024];

	snprintf(t, sizeof(t), "0x0000000038000000 0x0000000038ffffff 0x0000000000040200\n"
			       "0x0000003800000000 0x000000380fffffff 0x000000000014220c\n"
			       "0 0 0\n0 0 0\n0 0 0\n0 0 0\n0 0 0\n"
			       "0x0000003900000000 0x%016llx 0x0000000000100200\n0 0 0\n"
			       "0x0000003a00000000 0x%016llx 0x000000000014220c\n0 0 0\n"
			       "0x0000003b00000000 0x%016llx 0x000000000014220c\n0 0 0\n",
		 0x3900000000ull + total0 - 1, 0x3a00000000ull + total2 - 1, 0x3b00000000ull + total4 - 1);
	wrs(PF "/resource", t);
}

static int emulated_probe(const char *config, unsigned int reg, struct gs_vf_bar_probe *out)
{
	(void)config;
	probe_calls++;
	memset(out, 0, sizeof(*out));
	/* the card's VF BARs 0, 2 and 4: 256 KiB 64-bit prefetchable, 256 MiB and 32 MiB; the upper halves and the rest read zero */
	switch ((reg - 0x160 - 0x24) / 4) {
	case 0:
		out->size = 256 * KIB;
		out->is64 = 1;
		return 0;
	case 2:
		out->size = 256 * MIB;
		break;
	case 4:
		out->size = 32 * MIB;
		break;
	default:
		return 0;
	}
	out->prefetch = out->is64 = 1;
	return 0;
}

static void inspect(struct gs_card *c)
{
	struct gs_addr pf;

	gs_addr_parse("0000:01:00.0", &pf);
	gs_card_inspect(root, &pf, c);
}

static void test_read(void)
{
	struct gs_win_read r;
	struct gs_card c;
	struct gs_resource_fit fit;
	struct gs_host h;

	memset(&h, 0, sizeof(h));

	/* Ada (2783), a rebar-less card with assigned VF rows: TotalVFs 4, rows give 4 x 256K, 4 x 256M, 4 x 32M. */
	make_host("assigned", "2783", 64, 4096, 0, 0);
	put_config(4, 0, 0, 0);
	put_vf_rows(4 * 256 * KIB, 4 * 256 * MIB, 4 * 32 * MIB);
	inspect(&c);
	gs_win_read(root, &c, 0, &r);
	CHECK(!r.bus.vf_unknown && r.hw_total == 4 && r.bus.vf[0].present && r.bus.vf[0].size == 256 * KIB && r.bus.vf[2].size == 256 * MIB &&
	      r.bus.vf[4].size == 32 * MIB && !r.bus.vf[1].present && !r.bus.vf[3].present && r.bus.vf[2].prefetch && r.bus.vf[2].is64,
	      "assigned rows divided by the TotalVFs register: unknown %u, sizes %llu %llu %llu", r.bus.vf_unknown, r.bus.vf[0].size,
	      r.bus.vf[2].size, r.bus.vf[4].size);
	CHECK(r.have.np == 64 * MIB && r.have.pref == 4096 * MIB && r.bus.nfixed == 2, "the windows and the PF's two BARs: np %llu pref %llu fixed %u",
	      r.have.np, r.have.pref, r.bus.nfixed);

	/* Already placed: a count up to TotalVFs fits whatever the window, and one more is judged. */
	gs_win_read(root, &c, 0, &r);
	CHECK(gs_resource_fit_assess(&(struct gs_host){ .sys = root }, &c, 4, &fit) == 0 && fit.state == GS_RESOURCE_FIT_OK &&
	      strstr(fit.source, "assigned on this bus"), "four VFs, assigned for four: %s", fit.source);

	/* A card whose VF BARs are not assigned and which cannot be sized without writing: read-only says so, and no cap is invented. */
	make_host("unassigned", "2783", 64, 4096, 0, 0);
	put_config(4, 0, 0, 0);
	inspect(&c);
	gs_win_probe_hook(emulated_probe);
	gs_win_probe_allow(1);
	probe_calls = 0;
	gs_win_read(root, &c, 0, &r);
	CHECK(r.bus.vf_unknown && probe_calls == 0 && r.why && strstr(r.why, "read only by activation"),
	      "a read-only read never sizes a BAR by writing: unknown %u, probes %d, why %s", r.bus.vf_unknown, probe_calls, r.why ? r.why : "(none)");
	CHECK(!c.window_cap_known, "no cap is known for sizes that are not readable");
	/* Activation sizes them as the kernel does. */
	gs_win_probe_allow(0);
	gs_win_read(root, &c, 1, &r);
	CHECK(r.bus.vf_unknown && probe_calls == 0, "a probe not allowed is not made, even when asked for: probes %d", probe_calls);
	gs_win_probe_allow(1);
	gs_win_read(root, &c, 1, &r);
	CHECK(!r.bus.vf_unknown && r.probed && probe_calls == 3 && r.bus.vf[0].size == 256 * KIB && r.bus.vf[2].size == 256 * MIB &&
	      r.bus.vf[4].size == 32 * MIB && !r.bus.vf[1].present,
	      "sizing by activation: unknown %u, probes %d, 256K %llu 256M %llu 32M %llu", r.bus.vf_unknown, probe_calls, r.bus.vf[0].size,
	      r.bus.vf[2].size, r.bus.vf[4].size);
	/* The VF BAR registers of a 64-bit BAR are one BAR: the upper half is not probed on its own. */
	CHECK(probe_calls == 3, "the 64-bit BARs' upper halves are skipped (%d probes)", probe_calls);

	/* VFs enabled: no sizing (the registers decode); the read says so. */
	{
		unsigned char cfg[4096];

		memset(cfg, 0, sizeof(cfg));
		put32(cfg + 0x100, 0x0001000bu | (0x160u << 20));
		put32(cfg + 0x160, 0x10u | (1u << 16));
		cfg[0x160 + 0x08] = 1; /* VF Enable */
		cfg[0x160 + 0x0e] = 4;
		wr(PF "/config", cfg, sizeof(cfg));
		probe_calls = 0;
		gs_win_read(root, &c, 1, &r);
		CHECK(r.vf_enabled && r.bus.vf_unknown && probe_calls == 0 && strstr(r.why, "VFs are enabled"), "VF Enable set: no sizing, %s", r.why);
	}

	/* VF Resizable BAR: BARs 2 and 4 come from the capability (read only), BAR 0 (not resizable) from the assigned row. */
	make_host("rebar", "2d04", 64, 4096, 0, 0);
	put_config(4, 1, 8, 5);
	put_vf_rows(4 * 256 * KIB, 4 * 256 * MIB, 4 * 32 * MIB);
	inspect(&c);
	probe_calls = 0;
	gs_win_read(root, &c, 0, &r);
	CHECK(!r.bus.vf_unknown && r.bus.vf[2].size == 256 * MIB && r.bus.vf[4].size == 32 * MIB && r.bus.vf[0].size == 256 * KIB &&
	      !strcmp(r.bus.vf[2].source, "the VF Resizable BAR capability") && probe_calls == 0,
	      "rebar sizes for BARs 2 and 4, the row for BAR 0: %llu %llu %llu", r.bus.vf[0].size, r.bus.vf[2].size, r.bus.vf[4].size);
	/* The same card with BAR 0 unassigned and no probe: BAR 0 is unknown, so the whole need is (never a partial need). */
	put_vf_rows(0, 0, 0);
	inspect(&c);
	gs_win_read(root, &c, 0, &r);
	CHECK(r.bus.vf_unknown, "a VF BAR of unknown size makes the need unknown, not smaller");
	gs_win_probe_allow(0);
	gs_win_probe_hook(NULL);
}

/* The default sizing writes all ones and puts every register back, whatever it read: a regular file stands in for the config space. */
static void test_probe_restores(void)
{
	char path[GS_PATH_MAX];
	unsigned char before[4096], after[4096];
	struct gs_vf_bar_probe pr;
	FILE *f;
	int rc;

	make_host("probe", "2783", 64, 1024, 0, 0);
	memset(before, 0, sizeof(before));
	put32(before + 0x160 + 0x24, 0x38000004u); /* a 64-bit BAR with an address */
	put32(before + 0x160 + 0x28, 0x00000039u);
	wr(PF "/config", before, sizeof(before));
	gs_pathf(path, sizeof(path), "%s/" PF "/config", root);
	rc = gs_win_probe_vf_bar(path, 0x160 + 0x24, &pr);
	f = fopen(path, "r");
	CHECK(f && fread(after, 1, sizeof(after), f) == sizeof(after), "config read back");
	if (f)
		fclose(f);
	CHECK(rc == 0 && memcmp(before, after, sizeof(before)) == 0, "the BAR registers read as they did before the sizing: rc %d", rc);
	gs_pathf(path, sizeof(path), "%s/%s", root, "no/such/config");
	CHECK(gs_win_probe_vf_bar(path, 0x184, &pr) == -ENOENT, "a config space that cannot be opened is an error, not a size");
}

static void test_cap(void)
{
	struct gs_card c;
	struct gs_win_read r;
	struct gs_config cfg;
	char why[400], err[128];
	unsigned int cap;
	int certain;

	/*
	 * An Ada-shaped card, rows assigned for 4 VFs, a 1024 MiB prefetchable window: placed, 256 MiB (BAR1) + n x (256 + 32) MiB holds n = 2
	 * (832 MiB) and not 3 (1120 MiB). The non-prefetchable window of 64 MiB holds the 16 MiB BAR0 and every n x 256 KiB.
	 */
	make_host("cap", "2783", 64, 1024, 0, 0);
	put_config(4, 0, 0, 0);
	put_vf_rows(4 * 256 * KIB, 4 * 256 * MIB, 4 * 32 * MIB);
	inspect(&c);
	gs_win_read(root, &c, 0, &r);
	CHECK(gs_win_extent(&r.bus, 2, 1) == 832 * MIB && gs_win_extent(&r.bus, 3, 1) == 1120 * MIB, "extent(2) %llu extent(3) %llu",
	      gs_win_extent(&r.bus, 2, 1), gs_win_extent(&r.bus, 3, 1));
	cap = gs_win_max_vfs(&r.bus, &r.have, gs_generation_vf_ceiling(GS_ADA), 0, &certain);
	CHECK(cap == 2 && certain, "the largest count of the window: %u", cap);
	/* The VFs already placed (rows assigned for TotalVFs 4) need no window of their own: the card's cap keeps them. */
	CHECK(c.window_cap_known && c.window_vfs_cap == 4, "the card's cap keeps the placed VFs: known %d cap %u", c.window_cap_known, c.window_vfs_cap);

	/* The count resolver takes the cap, on a card whose VF BARs are not yet placed (no rows, VF Resizable BAR for two of them). */
	make_host("cap2", "2d04", 64, 1024, 1, 1); /* 1 MiB of room above the bridge: the window cannot grow to hold a third VF */
	put_config(2, 1, 8, 5);
	put_vf_rows(0, 0, 0);
	{
		/* BAR 0 is not resizable: its assigned row is the only read-only size, so the cap is not known until activation sizes it. */
		inspect(&c);
		CHECK(!c.window_cap_known, "a VF BAR of unknown size gives no cap");
	}
	put_vf_rows(2 * 256 * KIB, 2 * 256 * MIB, 2 * 32 * MIB);
	wrs(PF "/sriov_numvfs", "0\n");
	inspect(&c);
	c.vf_bars_assigned = 0; /* as if the kernel had not placed them: the window decides */
	gs_win_card_cap(root, &c, 0);
	gs_config_defaults(&cfg);
	CHECK(gs_config_parse("bdfs=0000:01:00.0\nvfs=4\n", 24, &cfg, err, sizeof(err)) == 0, "config parses: %s", err);
	CHECK(c.window_cap_known && c.window_vfs_cap == 2, "Blackwell-shaped card, 1024 MiB prefetchable: cap %u, why %s", c.window_vfs_cap, c.window_cap_why);
	CHECK(gs_card_vfs_cap(&cfg, &c, 4, why, sizeof(why)) == 2 && strstr(why, "1024 MiB") && strstr(why, "3 VFs would need 1120 MiB"),
	      "gs_card_vfs_cap lowers 4 to the window's 2 and says why: %s", why);
	CHECK(gs_card_vfs_cap(&cfg, &c, 2, why, sizeof(why)) == 2, "a count the window holds is not lowered");
	/* The livepatch is loaded with the same lowered count (the card here is inspected afresh: placed rows keep 2 VFs). */
	CHECK(gs_win_limit_count(root, &c.pf, 2) == 2, "a count the window holds is kept");
}

/*
 * Step (3) where the room above the port is unreadable (a root port under the host bridge, as on the lab host): the first rescan comes up
 * short and measures N; the next livepatch plan on the same firmware windows loads the module with N, and a BIOS change that moves the
 * windows makes the measurement stale.
 */
static void test_persist(void)
{
	struct gs_addr pfs[GS_CFG_MAX_BDFS], pf;
	unsigned int counts[GS_CFG_MAX_BDFS];
	struct gs_config cfg;
	char err[128];
	struct gs_card c;

	make_host("persist", "2783", 64, 1024, 0, 0); /* no resource file above the bridge: the room is not known */
	put_config(4, 0, 0, 0);
	gs_win_probe_hook(emulated_probe);
	gs_win_probe_allow(1);
	gs_config_defaults(&cfg);
	CHECK(gs_config_parse("bdfs=0000:01:00.0\nvfs=4\n", 24, &cfg, err, sizeof(err)) == 0, "config: %s", err);
	CHECK(gs_livepatch_pfs(root, &cfg, NULL, pfs, counts) == 1 && counts[0] == 4,
	      "room unknown, nothing measured: the module is loaded with the asked count (%u)", counts[0]);
	gs_addr_parse("0000:01:00.0", &pf);
	gs_win_remember_fit(root, &pf, 64 * MIB, 1024 * MIB, 2);
	CHECK(gs_livepatch_pfs(root, &cfg, NULL, pfs, counts) == 1 && counts[0] == 2,
	      "after a short rescan that held 2, the next plan loads 2 (%u)", counts[0]);
	inspect(&c);
	CHECK(c.window_cap_known && c.window_vfs_cap == 2 && strstr(c.window_cap_why, "earlier rescan"),
	      "and the card's cap says so: known %d cap %u: %s", c.window_cap_known, c.window_vfs_cap, c.window_cap_why);
	/* The BIOS now gives the bridge a bigger window: the measurement does not apply. */
	make_host("persist2", "2783", 64, 2048, 0, 0);
	gs_win_remember_fit(root, &pf, 64 * MIB, 1024 * MIB, 2);
	put_config(4, 0, 0, 0);
	CHECK(gs_livepatch_pfs(root, &cfg, NULL, pfs, counts) == 1 && counts[0] == 4,
	      "other windows: the old measurement is ignored (%u)", counts[0]);
	gs_win_probe_allow(0);
	gs_win_probe_hook(NULL);
}

static void test_explain(void)
{
	struct gs_win_read r;
	struct gs_card c;
	char text[2048];

	make_host("explain", "2783", 64, 1024, 0, 0);
	put_config(4, 0, 0, 0);
	put_vf_rows(4 * 256 * KIB, 4 * 256 * MIB, 4 * 32 * MIB);
	inspect(&c);
	gs_win_read(root, &c, 0, &r);
	gs_win_explain(&r, 8, 2, text, sizeof(text));
	CHECK(strstr(text, "8 VFs need") && strstr(text, "The largest count that fits is 2") && strstr(text, "Above 4G Decoding") &&
	      strstr(text, "pci=realloc") && strstr(text, "pci=hpmmioprefsize=<size> as well only when the card sits behind a hotplug port") &&
	      strstr(text, "Documentation/admin-guide/kernel-parameters.txt") && strstr(text, "Or set the VF count to 2 or less"),
	      "the sentence names the need, the count, the cause and the three fixes: %s", text);
	gs_win_explain(&r, 8, 0, text, sizeof(text));
	CHECK(strstr(text, "Not even one VF fits") && !strstr(text, "Or set the VF count"), "none fits: %s", text);
	/* writing standard: no contractions, no em dash */
	CHECK(!strstr(text, "n't") && !strstr(text, "\xe2\x80\x94") && !strstr(text, "'s fits"), "plain words");
}

int main(void)
{
	char tmpl[GS_PATH_MAX];

	gs_test_template(tmpl, sizeof(tmpl), "gs-window-test.XXXXXX");
	if (!mkdtemp(tmpl))
		return 2;
	setenv("GS_TEST_TMP", tmpl, 1);
	test_hand_cases();
	test_differential();
	test_property();
	test_bw25();
	test_mask();
	test_parse_config();
	test_read();
	test_probe_restores();
	test_cap();
	test_persist();
	test_explain();
	{
		char cmd[GS_PATH_MAX + 16];

		snprintf(cmd, sizeof(cmd), "rm -rf '%s'", tmpl);
		if (system(cmd))
			perror("rm");
	}
	printf("test_window: %d checks, %d failures, 0 skipped\n", passed + failed, failed);
	return failed ? 1 : 0;
}
