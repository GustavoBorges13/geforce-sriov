// SPDX-License-Identifier: MIT
/*
 * Tests of include/gs_devices.h: the reviewed device table and the pure
 * decisions the kernel module, the CLI and the hook share (lookup, VF limit,
 * capability header check, VF layout check, BDF parsing). Exit status 0 = all
 * passed.
 */
#include <stdio.h>
#include <string.h>

#include "gs_devices.h"

static int failures;
static int checks;

#define CHECK(cond)                                                          \
	do {                                                                 \
		checks++;                                                    \
		if (!(cond)) {                                               \
			failures++;                                          \
			fprintf(stderr, "%s:%d: FAIL: %s\n", __FILE__,       \
				__LINE__, #cond);                            \
		}                                                            \
	} while (0)

#define CHECK_DEV(d, cond)                                                   \
	do {                                                                 \
		checks++;                                                    \
		if (!(cond)) {                                               \
			failures++;                                          \
			fprintf(stderr, "%s:%d: FAIL 10de:%04x: %s\n",       \
				__FILE__, __LINE__, (d)->device, #cond);     \
		}                                                            \
	} while (0)

/*
 * Every row of the table, written out independently of it: ID, generation,
 * die, hardware TotalVFs and the laptop flag. A wrong, missing or extra row fails.
 */
static const struct row {
	unsigned short id;
	unsigned char gen;	/* enum gs_generation */
	const char *die;
	unsigned short totalvfs;
	unsigned char laptop;	/* a laptop row */
} rows[] = {
	{ 0x2203, GS_AMPERE, "GA102", 16, 0 }, { 0x2204, GS_AMPERE, "GA102", 16, 0 },
	{ 0x2206, GS_AMPERE, "GA102", 16, 0 }, { 0x2208, GS_AMPERE, "GA102", 16, 0 },
	{ 0x220a, GS_AMPERE, "GA102", 16, 0 }, { 0x2216, GS_AMPERE, "GA102", 16, 0 },
	{ 0x2482, GS_AMPERE, "GA104", 16, 0 }, { 0x2484, GS_AMPERE, "GA104", 16, 0 },
	{ 0x2486, GS_AMPERE, "GA104", 16, 0 }, { 0x2487, GS_AMPERE, "GA104", 16, 0 },
	{ 0x2488, GS_AMPERE, "GA104", 16, 0 }, { 0x2489, GS_AMPERE, "GA104", 16, 0 },
	{ 0x249c, GS_AMPERE, "GA104", 16, 1 }, { 0x249d, GS_AMPERE, "GA104", 16, 1 },
	{ 0x24a0, GS_AMPERE, "GA104", 16, 1 }, { 0x24b0, GS_AMPERE, "GA104", 16, 0 },
	{ 0x24b6, GS_AMPERE, "GA104", 16, 1 }, { 0x24dc, GS_AMPERE, "GA104", 16, 1 },
	{ 0x24dd, GS_AMPERE, "GA104", 16, 1 }, { 0x24e0, GS_AMPERE, "GA104", 16, 1 },
	{ 0x2503, GS_AMPERE, "GA106", 16, 0 }, { 0x2504, GS_AMPERE, "GA106", 16, 0 },
	{ 0x2507, GS_AMPERE, "GA106", 16, 0 }, { 0x2520, GS_AMPERE, "GA106", 16, 1 },
	{ 0x2523, GS_AMPERE, "GA106", 16, 1 }, { 0x2544, GS_AMPERE, "GA106", 16, 0 },
	{ 0x2560, GS_AMPERE, "GA106", 16, 1 }, { 0x2571, GS_AMPERE, "GA106", 16, 0 },
	{ 0x2582, GS_AMPERE, "GA107", 16, 0 }, { 0x2584, GS_AMPERE, "GA107", 16, 0 },
	{ 0x25a0, GS_AMPERE, "GA107", 16, 1 }, { 0x25a2, GS_AMPERE, "GA107", 16, 1 },
	{ 0x25b9, GS_AMPERE, "GA107", 16, 1 }, { 0x25ba, GS_AMPERE, "GA107", 16, 1 },
	{ 0x25ec, GS_AMPERE, "GA107", 16, 1 },
	{ 0x2684, GS_ADA, "AD102", 1, 0 }, { 0x2685, GS_ADA, "AD102", 1, 0 },
	{ 0x2689, GS_ADA, "AD102", 1, 0 },
	{ 0x2702, GS_ADA, "AD103", 1, 0 }, { 0x2704, GS_ADA, "AD103", 1, 0 },
	{ 0x2705, GS_ADA, "AD103", 1, 0 }, { 0x2709, GS_ADA, "AD103", 1, 0 },
	{ 0x2717, GS_ADA, "AD103", 1, 1 }, { 0x2757, GS_ADA, "AD103", 1, 1 },
	{ 0x2782, GS_ADA, "AD104", 1, 0 }, { 0x2783, GS_ADA, "AD104", 1, 0 },
	{ 0x2786, GS_ADA, "AD104", 1, 0 }, { 0x2788, GS_ADA, "AD104", 1, 0 },
	{ 0x27b1, GS_ADA, "AD104", 1, 0 }, { 0x27b2, GS_ADA, "AD104", 1, 0 },
	{ 0x27e0, GS_ADA, "AD104", 1, 1 },
	{ 0x2803, GS_ADA, "AD106", 1, 0 }, { 0x2805, GS_ADA, "AD106", 1, 0 },
	{ 0x2820, GS_ADA, "AD106", 1, 1 }, { 0x2860, GS_ADA, "AD106", 1, 1 },
	{ 0x2882, GS_ADA, "AD107", 1, 0 }, { 0x28a0, GS_ADA, "AD107", 1, 1 },
	{ 0x28a1, GS_ADA, "AD107", 1, 1 }, { 0x28b0, GS_ADA, "AD107", 16, 0 },
	{ 0x28b8, GS_ADA, "AD107", 1, 1 }, { 0x28e0, GS_ADA, "AD107", 1, 1 },
	{ 0x28e1, GS_ADA, "AD107", 1, 1 },
	/* laptop and embedded IDs without a dump */
	{ 0x24b7, GS_AMPERE, "GA104", 16, 1 },
	{ 0x24b8, GS_AMPERE, "GA104", 16, 1 },
	{ 0x24b9, GS_AMPERE, "GA104", 16, 1 },
	{ 0x24ba, GS_AMPERE, "GA104", 16, 1 },
	{ 0x24bb, GS_AMPERE, "GA104", 16, 1 },
	{ 0x2563, GS_AMPERE, "GA106", 16, 1 },
	{ 0x25a5, GS_AMPERE, "GA107", 16, 1 },
	{ 0x25a6, GS_AMPERE, "GA107", 16, 1 },
	{ 0x25a7, GS_AMPERE, "GA107", 16, 1 },
	{ 0x25a9, GS_AMPERE, "GA107", 16, 1 },
	{ 0x25ab, GS_AMPERE, "GA107", 16, 1 },
	{ 0x25ac, GS_AMPERE, "GA107", 16, 1 },
	{ 0x25ad, GS_AMPERE, "GA107", 16, 1 },
	{ 0x25b8, GS_AMPERE, "GA107", 16, 1 },
	{ 0x25bb, GS_AMPERE, "GA107", 16, 1 },
	{ 0x25bc, GS_AMPERE, "GA107", 16, 1 },
	{ 0x25bd, GS_AMPERE, "GA107", 16, 1 },
	{ 0x25e0, GS_AMPERE, "GA107", 16, 1 },
	{ 0x25e2, GS_AMPERE, "GA107", 16, 1 },
	{ 0x25e5, GS_AMPERE, "GA107", 16, 1 },
	{ 0x25ed, GS_AMPERE, "GA107", 16, 1 },
	{ 0x25f9, GS_AMPERE, "GA107", 16, 1 },
	{ 0x25fa, GS_AMPERE, "GA107", 16, 1 },
	{ 0x25fb, GS_AMPERE, "GA107", 16, 1 },
	{ 0x2730, GS_ADA, "AD103", 1, 1 },
	{ 0x2770, GS_ADA, "AD103", 1, 1 },
	{ 0x27a0, GS_ADA, "AD104", 1, 1 },
	{ 0x27ba, GS_ADA, "AD104", 1, 1 },
	{ 0x27bb, GS_ADA, "AD104", 1, 1 },
	{ 0x27fb, GS_ADA, "AD104", 1, 1 },
	{ 0x2838, GS_ADA, "AD106", 1, 1 },
	{ 0x28b9, GS_ADA, "AD107", 1, 1 },
	{ 0x28ba, GS_ADA, "AD107", 1, 1 },
	{ 0x28bb, GS_ADA, "AD107", 1, 1 },
	{ 0x28e3, GS_ADA, "AD107", 1, 1 },
	/* Blackwell: TotalVFs is read from the card, so the table holds 0. */
	{ 0x2b85, GS_BLACKWELL, "GB202", 0, 0 },
	{ 0x2b87, GS_BLACKWELL, "GB202", 0, 0 },
	{ 0x2b8c, GS_BLACKWELL, "GB202", 0, 0 },
	{ 0x2bb1, GS_BLACKWELL, "GB202GL", 0, 0 },
	{ 0x2bb4, GS_BLACKWELL, "GB202GL", 0, 0 },
	{ 0x2c02, GS_BLACKWELL, "GB203", 0, 0 },
	{ 0x2c05, GS_BLACKWELL, "GB203", 0, 0 },
	{ 0x2c18, GS_BLACKWELL, "GB203M", 0, 1 },
	{ 0x2c19, GS_BLACKWELL, "GB203M", 0, 1 },
	{ 0x2c31, GS_BLACKWELL, "GB203GL", 0, 0 },
	{ 0x2c33, GS_BLACKWELL, "GB203GL", 0, 0 },
	{ 0x2c34, GS_BLACKWELL, "GB203GL", 0, 0 },
	{ 0x2c38, GS_BLACKWELL, "GB203GLM", 0, 1 },
	{ 0x2c39, GS_BLACKWELL, "GB203GLM", 0, 1 },
	{ 0x2c58, GS_BLACKWELL, "GB203M", 0, 1 },
	{ 0x2c59, GS_BLACKWELL, "GB203M", 0, 1 },
	{ 0x2c77, GS_BLACKWELL, "GB203GLM", 0, 1 },
	{ 0x2c79, GS_BLACKWELL, "GB203GLM", 0, 1 },
	{ 0x2d04, GS_BLACKWELL, "GB206", 0, 0 },
	{ 0x2d05, GS_BLACKWELL, "GB206", 0, 0 },
	{ 0x2d18, GS_BLACKWELL, "GB206M", 0, 1 },
	{ 0x2d19, GS_BLACKWELL, "GB206M", 0, 1 },
	{ 0x2d30, GS_BLACKWELL, "GB206GL", 0, 0 },
	{ 0x2d39, GS_BLACKWELL, "GB206GLM", 0, 1 },
	{ 0x2d58, GS_BLACKWELL, "GB206M", 0, 1 },
	{ 0x2d59, GS_BLACKWELL, "GB206M", 0, 1 },
	{ 0x2d79, GS_BLACKWELL, "GB206GLM", 0, 1 },
	{ 0x2d83, GS_BLACKWELL, "GB207", 0, 0 },
	{ 0x2d98, GS_BLACKWELL, "GB207M", 0, 1 },
	{ 0x2db8, GS_BLACKWELL, "GB207GLM", 0, 1 },
	{ 0x2db9, GS_BLACKWELL, "GB207GLM", 0, 1 },
	{ 0x2dd8, GS_BLACKWELL, "GB207M", 0, 1 },
	{ 0x2df9, GS_BLACKWELL, "GB207GLM", 0, 1 },
	{ 0x2f04, GS_BLACKWELL, "GB205", 0, 0 },
	{ 0x2f18, GS_BLACKWELL, "GB205M", 0, 1 },
	{ 0x2f38, GS_BLACKWELL, "GB205GLM", 0, 1 },
	{ 0x2f58, GS_BLACKWELL, "GB205M", 0, 1 },
};
#define NROWS (sizeof(rows) / sizeof(rows[0]))

/*
 * The workstation rows, the laptop ones (24b6, 25b9, 25ba, 28b8) included: the same hidden SR-IOV
 * block as the GeForce cards of their generation.
 */
static const unsigned short workstation[] = { 0x27b1, 0x27b2, 0x28b0, 0x24b0, 0x2571,
					      0x24b6, 0x25b9, 0x25ba, 0x28b8,
					      0x24b7, 0x24b8, 0x24b9, 0x24ba, 0x24bb, 0x25b8, 0x25bb, 0x25bc, 0x25bd, 0x25f9, 0x25fa, 0x25fb, 0x2730, 0x2770, 0x27ba, 0x27bb, 0x27fb, 0x2838, 0x28b9, 0x28ba, 0x28bb };

/* The 25 laptop rows and their names. */
static const struct laptop_row {
	unsigned short id;
	const char *name;
} laptop[] = {
	{ 0x249c, "GeForce RTX 3080 Laptop GPU" },	{ 0x249d, "GeForce RTX 3070 Laptop GPU" },
	{ 0x24a0, "GeForce RTX 3070 Ti Laptop GPU" },	{ 0x24b6, "RTX A5000 Laptop GPU" },
	{ 0x24dc, "GeForce RTX 3080 Laptop GPU" },	{ 0x24dd, "GeForce RTX 3070 Laptop GPU" },
	{ 0x24e0, "GeForce RTX 3070 Ti Laptop GPU" },	{ 0x2520, "GeForce RTX 3060 Laptop GPU" },
	{ 0x2523, "GeForce RTX 3050 Ti Laptop GPU" },	{ 0x2560, "GeForce RTX 3060 Laptop GPU" },
	{ 0x25a0, "GeForce RTX 3050 Ti Laptop GPU" },	{ 0x25a2, "GeForce RTX 3050 Laptop GPU" },
	{ 0x25b9, "RTX A1000 Laptop GPU" },		{ 0x25ba, "RTX A2000 8GB Laptop GPU" },
	{ 0x25ec, "GeForce RTX 3050 6GB Laptop GPU" },	{ 0x2717, "GeForce RTX 4090 Laptop GPU" },
	{ 0x2757, "GeForce RTX 4090 Laptop GPU" },	{ 0x27e0, "GeForce RTX 4080 Laptop GPU" },
	{ 0x2820, "GeForce RTX 4070 Laptop GPU" },	{ 0x2860, "GeForce RTX 4070 Laptop GPU" },
	{ 0x28a0, "GeForce RTX 4060 Laptop GPU" },	{ 0x28a1, "GeForce RTX 4050 Laptop GPU" },
	{ 0x28b8, "RTX 2000 Ada Laptop GPU" },		{ 0x28e0, "GeForce RTX 4060 Laptop GPU" },
	{ 0x28e1, "GeForce RTX 4050 Laptop GPU" },
};

static void test_constants(void)
{
	CHECK(GS_DEFAULT_VFS == 4);
	CHECK(GS_VFS_MAX == 16);
	CHECK(strcmp(GS_VERSION, "0.5.1") == 0);
	CHECK(GS_MAX_PFS == 32);
	CHECK(GS_VENDOR_NVIDIA == 0x10de);
	CHECK(GS_MSIX_HIDE_BIT == 29);
	CHECK(GS_SLOT_FNS == 8);
	CHECK(GS_PCI_DOMAIN_MAX == 0x7fffffffu);
	/* Sizes hold the longest canonical text plus its NUL. */
	CHECK(GS_BDF_STR_SIZE == sizeof("7fffffff:ff:1f.7"));
	CHECK(GS_BUS_STR_SIZE == sizeof("7fffffff:ff"));
	/* GS_MAX_PFS addresses, GS_MAX_PFS - 1 commas, one NUL. */
	CHECK(GS_BDF_LIST_STR_SIZE ==
	      GS_MAX_PFS * (GS_BDF_STR_SIZE - 1) + (GS_MAX_PFS - 1) + 1);
	CHECK(GS_GENERATION_COUNT == 3);
	CHECK(strcmp(gs_generation_name(GS_AMPERE), "Ampere") == 0);
	CHECK(strcmp(gs_generation_name(GS_ADA), "Ada") == 0);
	CHECK(strcmp(gs_generation_name(GS_BLACKWELL), "Blackwell") == 0);
	CHECK(strcmp(gs_generation_name(7), "unknown") == 0);
}

/* The vGPU target is one per generation, as the stock vgpuConfig.xml <pgpu> names it. */
static void test_targets(void)
{
	unsigned int i;

	CHECK(gs_targets[GS_AMPERE].device == 0x2230);
	CHECK(strcmp(gs_targets[GS_AMPERE].name, "RTX A6000") == 0);
	CHECK(gs_targets[GS_ADA].device == 0x26b1);
	CHECK(strcmp(gs_targets[GS_ADA].name, "RTX 6000 Ada") == 0);
	CHECK(gs_targets[GS_BLACKWELL].device == 0x2bb5);
	CHECK(strcmp(gs_targets[GS_BLACKWELL].name, "RTX PRO 6000 Blackwell Server Edition") == 0);
	/* Ampere and Ada keep the board's own subsystem (0); Blackwell presents 204e. */
	CHECK(gs_targets[GS_AMPERE].subsystem == 0 && gs_targets[GS_ADA].subsystem == 0);
	CHECK(gs_targets[GS_BLACKWELL].subsystem == 0x204e);
	/* A target ID is never itself a table key. */
	for (i = 0; i < GS_GENERATION_COUNT; i++)
		CHECK(gs_device_lookup(gs_targets[i].device) == NULL);
	for (i = 0; i < GS_DEVICE_COUNT; i++)
		CHECK_DEV(&gs_devices[i], gs_target_of(&gs_devices[i]) == &gs_targets[gs_devices[i].generation]);
}

/* The per-generation traits, for every generation and for a value that is no generation. Hidden capabilities: Ampere and Ada. */
static void test_generation_traits(void)
{
	static const struct trait {
		unsigned int gen;
		int hidden;
	} t[] = {
		{ GS_AMPERE, 1 },
		{ GS_ADA, 1 },
		{ GS_BLACKWELL, 0 },
		{ 7, 0 },
	};
	unsigned int i;

	for (i = 0; i < sizeof(t) / sizeof(t[0]); i++)
		CHECK(gs_generation_hidden_caps(t[i].gen) == t[i].hidden);
	/* The traits follow the generation of every row, never the ID. */
	for (i = 0; i < NROWS; i++) {
		const struct gs_device *d = gs_device_lookup(rows[i].id);

		CHECK(d && gs_generation_hidden_caps(d->generation) == (rows[i].gen != GS_BLACKWELL ? 1 : 0));
	}
}

static void test_table_entries(void)
{
	unsigned int i, j, ampere = 0, ada = 0, blackwell = 0;

	/* The independent list and the table hold the same rows: same count, each list row found. */
	CHECK(GS_DEVICE_COUNT == NROWS);
	CHECK(GS_DEVICE_COUNT == 134);
	for (i = 0; i < NROWS; i++) {
		const struct gs_device *d = gs_device_lookup(rows[i].id);

		checks++;
		if (!d || d->generation != rows[i].gen || strcmp(d->die, rows[i].die) != 0 ||
		    d->totalvfs != rows[i].totalvfs || d->laptop != rows[i].laptop) {
			failures++;
			fprintf(stderr, "FAIL: 10de:%04x is missing or not %s %s with TotalVFs %u, laptop %u\n", rows[i].id,
				gs_generation_name(rows[i].gen), rows[i].die, rows[i].totalvfs, rows[i].laptop);
		}
	}
	for (i = 0; i < GS_DEVICE_COUNT; i++) {
		const struct gs_device *d = &gs_devices[i];

		for (j = i + 1; j < GS_DEVICE_COUNT; j++)
			CHECK_DEV(d, gs_devices[j].device != d->device);

		CHECK_DEV(d, d->die && d->die[0]);
		CHECK_DEV(d, d->name && (strncmp(d->name, "GeForce RTX ", 12) == 0 || strncmp(d->name, "GeForce MX", 10) == 0 ||
					 strncmp(d->name, "RTX ", 4) == 0));
		/* The configurable range covers every card's hardware default; Blackwell rows read it from the card (0). */
		CHECK_DEV(d, d->generation == GS_BLACKWELL ? d->totalvfs == 0 : d->totalvfs >= 1 && d->totalvfs <= GS_VFS_MAX);
		/* The kernel module has no path for a row without these positions; Blackwell shows the capabilities and has none. */
		if (d->generation == GS_BLACKWELL)
			CHECK_DEV(d, !d->sriov_pos && !d->ari_pos && !d->msix_pos && !d->msix_hide_pos);
		else
			CHECK_DEV(d, d->sriov_pos && d->ari_pos && d->msix_pos && d->msix_hide_pos);

		switch (d->generation) {
		case GS_AMPERE:
			ampere++;
			CHECK_DEV(d, d->die[0] == 'G' && d->die[1] == 'A');
			CHECK_DEV(d, d->sriov_pos == 0xbcc && d->ari_pos == 0xc14);
			CHECK_DEV(d, d->totalvfs == 16);
			CHECK_DEV(d, d->msix_pos == 0xc8 && d->msix_hide_pos == 0x41c);
			break;
		case GS_ADA:
			ada++;
			CHECK_DEV(d, d->die[0] == 'A' && d->die[1] == 'D');
			CHECK_DEV(d, d->sriov_pos == 0xbcc && d->ari_pos == 0xc14);
			CHECK_DEV(d, d->totalvfs == 1 || d->totalvfs == 16);
			/* Same hide register as Ampere: the module clears 0x41C bit 29. */
			CHECK_DEV(d, d->msix_pos == 0xc8 && d->msix_hide_pos == 0x41c);
			break;
		case GS_BLACKWELL:
			blackwell++;
			CHECK_DEV(d, d->die[0] == 'G' && d->die[1] == 'B' && d->die[2] == '2');
			break;
		default:
			CHECK_DEV(d, !"generation out of range");
		}
	}
	CHECK(ampere == 59 && ada == 38 && blackwell == 37);
}

static void test_lookup(void)
{
	static const unsigned short absent[] = {
		/* Turing GeForce and pro */
		0x1e04, 0x1e07, 0x1e87, 0x1f02, 0x2182, 0x21c4, 0x1e30, 0x1eb8,
		/* the targets and other professional / datacenter IDs */
		0x2230, 0x2231, 0x2235, 0x25b6, 0x26b1, 0x26ba, 0x27b8, 0x2bb5,
		0x2c3a, 0x2330,
		/* next to the workstation rows */
		0x27b0, 0x27b3, 0x28b1, 0x24b1, 0x2570, 0x2572,
		/* Blackwell boards that carry their own vGPU identity or are not listed for the package */
		0x2bb3, 0x2bb9, 0x2c09,
		/* laptop IDs without a reviewed dump, and other IDs without reviewed evidence */
		0x2808, 0x2414, 0x24c9, 0x2901, 0x2941, 0x2e12, 0x3182,
		0x2f19, 0x2d97,
		/* audio functions and nonsense */
		0x228b, 0x0000, 0xffff, 0x10de,
	};
	const struct gs_device *d;
	unsigned int i;

	d = gs_device_lookup(0x2206);
	CHECK(d && d->generation == GS_AMPERE && strcmp(d->die, "GA102") == 0);
	CHECK(d && gs_target_of(d)->device == 0x2230);
	d = gs_device_lookup(0x2684);
	CHECK(d && d->generation == GS_ADA && strcmp(d->die, "AD102") == 0);
	CHECK(d && gs_target_of(d)->device == 0x26b1);
	d = gs_device_lookup(0x2786);
	CHECK(d && d->generation == GS_ADA && gs_target_of(d)->device == 0x26b1);

	/* The workstation rows, with the generation and die of their chip. */
	d = gs_device_lookup(0x27b1);
	CHECK(d && d->generation == GS_ADA && strcmp(d->die, "AD104") == 0 &&
	      strcmp(d->name, "RTX 4500 Ada Generation") == 0);
	d = gs_device_lookup(0x27b2);
	CHECK(d && d->generation == GS_ADA && strcmp(d->die, "AD104") == 0 &&
	      strcmp(d->name, "RTX 4000 Ada Generation") == 0);
	d = gs_device_lookup(0x28b0);
	CHECK(d && d->generation == GS_ADA && strcmp(d->die, "AD107") == 0 &&
	      strcmp(d->name, "RTX 2000 / 2000E Ada Generation") == 0);
	d = gs_device_lookup(0x24b0);
	CHECK(d && d->generation == GS_AMPERE && strcmp(d->die, "GA104") == 0 &&
	      strcmp(d->name, "RTX A4000") == 0);
	d = gs_device_lookup(0x2571);
	CHECK(d && d->generation == GS_AMPERE && strcmp(d->die, "GA106") == 0 &&
	      strcmp(d->name, "RTX A2000 12GB") == 0);

	/* The laptop rows, each with the name of its row and the laptop flag; no other row has the flag. */
	CHECK(sizeof(laptop) / sizeof(laptop[0]) == 25);
	for (i = 0; i < sizeof(laptop) / sizeof(laptop[0]); i++) {
		d = gs_device_lookup(laptop[i].id);
		checks++;
		if (!d || strcmp(d->name, laptop[i].name) != 0 || d->laptop != 1) {
			failures++;
			fprintf(stderr, "FAIL: 10de:%04x is missing, not named %s or not flagged laptop\n", laptop[i].id,
				laptop[i].name);
		}
	}
	{
		unsigned int flagged = 0;

		for (i = 0; i < GS_DEVICE_COUNT; i++)
			flagged += gs_devices[i].laptop;
		CHECK(flagged == 82);
	}

	for (i = 0; i < sizeof(absent) / sizeof(absent[0]); i++) {
		checks++;
		if (gs_device_lookup(absent[i])) {
			failures++;
			fprintf(stderr, "FAIL: 10de:%04x must not be in the table\n",
				absent[i]);
		}
	}
	/* Values wider than 16 bits never alias a table ID. */
	CHECK(gs_device_lookup(0x12206) == NULL);
}

static void test_vf_limit(void)
{
	const struct gs_device *amp = gs_device_lookup(0x2206);
	const struct gs_device *ada = gs_device_lookup(0x2783);
	unsigned int i, raw, vfs;

	CHECK(amp && ada);
	if (!amp || !ada)
		return;

	/* The default is 4; the ceiling is 4 without ARI decoding (Ampere, Ada) and GS_VFS_MAX on Blackwell, whose count is derived per card. */
	for (i = 0; i < GS_GENERATION_COUNT; i++)
		CHECK(gs_generation_vf_ceiling(i) == (gs_generation_ari_decoding(i) ? GS_VFS_MAX : 4u));
	/* The 10de:2206 row: hardware 16, default count 4. */
	CHECK(amp->totalvfs == 16);
	CHECK(gs_vf_limit(amp, amp->totalvfs, GS_DEFAULT_VFS) == 4);

	/* Ampere, default count: clamp only, never raised. */
	CHECK(gs_vf_limit(amp, 16, GS_DEFAULT_VFS) == 4);
	CHECK(gs_vf_limit(amp, 4, GS_DEFAULT_VFS) == 4);
	CHECK(gs_vf_limit(amp, 3, GS_DEFAULT_VFS) == 3);
	CHECK(gs_vf_limit(amp, 1, GS_DEFAULT_VFS) == 1);
	CHECK(gs_vf_limit(amp, 0, GS_DEFAULT_VFS) == 0);

	/* A configured count is presented, never above the hardware value nor the generation's ceiling of 4. */
	CHECK(gs_vf_limit(amp, 16, 2) == 2);
	CHECK(gs_vf_limit(amp, 16, 1) == 1);
	CHECK(gs_vf_limit(amp, 16, 8) == 4);
	CHECK(gs_vf_limit(amp, 16, 16) == 4);
	CHECK(gs_vf_limit(amp, 3, 16) == 3);
	CHECK(gs_vf_limit(amp, 0, 16) == 0);

	/* Ada: exactly 1 counts as 4; 0 stays 0; other values are only capped by the count. */
	CHECK(gs_vf_limit(ada, 1, GS_DEFAULT_VFS) == 4);
	CHECK(gs_vf_limit(ada, 0, GS_DEFAULT_VFS) == 0);
	CHECK(gs_vf_limit(ada, 2, GS_DEFAULT_VFS) == 2);
	CHECK(gs_vf_limit(ada, 16, GS_DEFAULT_VFS) == 4);
	CHECK(gs_vf_limit(ada, 32, GS_DEFAULT_VFS) == 4);
	/* The raise follows a lower count but never exceeds 4. */
	CHECK(gs_vf_limit(ada, 1, 2) == 2);
	CHECK(gs_vf_limit(ada, 1, 16) == 4);
	CHECK(gs_vf_limit(ada, 16, 16) == 4);

	/*
	 * No entry, raw value or count ever gives more than the count, nor more
	 * than the raw value except a raw 1 raised to at most 4.
	 */
	for (i = 0; i < GS_DEVICE_COUNT; i++)
		for (vfs = 1; vfs <= GS_VFS_MAX; vfs++)
			for (raw = 0; raw <= 0xffff; raw++) {
				unsigned int v = gs_vf_limit(&gs_devices[i], raw, vfs);

				if (v > vfs || (raw != 1 && v > raw) || (raw == 1 && v > GS_DEFAULT_VFS)) {
					checks++;
					failures++;
					fprintf(stderr, "FAIL: 10de:%04x raw %u vfs %u -> %u\n",
						gs_devices[i].device, raw, vfs, v);
					return;
				}
			}
	checks++;
}

/*
 * The module's load-time check with each configurable count on the GA102 layout (hardware TotalVFs 16, first VF offset 4,
 * stride 1, PF and audio at functions 0-1): the count presented is held to the generation's ceiling of 4, which is the
 * count that fits; every count above 4 asked of the layout itself is refused at load, and again when the kernel would set up
 * that many VFs. That is why the ceiling is one table value.
 */
static void test_vf_count_guard(void)
{
	const struct gs_device *amp = gs_device_lookup(0x2206);
	unsigned int vfs, limit;

	CHECK(amp != NULL);
	if (!amp)
		return;
	for (vfs = 1; vfs <= GS_VFS_MAX; vfs++) {
		limit = gs_vf_limit(amp, amp->totalvfs, vfs);
		CHECK(limit == (vfs < GS_VFS_CEILING_HIDDEN ? vfs : GS_VFS_CEILING_HIDDEN));
		CHECK(gs_vf_geometry_check(limit, 4, 1, 0x03) == GS_GEOM_OK);
		CHECK(gs_vf_setup_check(limit, limit, 4, 1, 0x03) == GS_GEOM_OK);
		if (vfs > GS_VFS_CEILING_HIDDEN) {
			CHECK(gs_vf_geometry_check(vfs, 4, 1, 0x03) == GS_GEOM_BEYOND_SLOT);
			CHECK(gs_vf_setup_check(vfs, vfs, 4, 1, 0x03) == GS_GEOM_BEYOND_SLOT);
		}
	}
}

/*
 * The module's pf_vfs parameter, parsed by the header function the module uses: a PF named gets its own count, a PF not named
 * gets the list's. Each case names the failure it detects: a count applied to the wrong PF, a PF that is not listed accepted,
 * and a malformed text taken as a partial map.
 */
static void test_pf_vfs(void)
{
	struct gs_bdf sel[2], bw[1];
	unsigned int s[2], b[1];

	CHECK(gs_parse_pf_bdf_list("0000:03:00.0,0000:04:00.0", sel, 2) == 2 && gs_parse_pf_bdf_list("0000:05:00.0", bw, 1) == 1);
	CHECK(gs_parse_pf_vfs("", sel, 2, bw, 1, s, b, 4, 6) == GS_PF_VFS_OK && s[0] == 4 && s[1] == 4 && b[0] == 6);
	CHECK(gs_parse_pf_vfs("0000:04:00.0=2", sel, 2, bw, 1, s, b, 4, 6) == GS_PF_VFS_OK && s[0] == 4 && s[1] == 2 && b[0] == 6);
	CHECK(gs_parse_pf_vfs("0000:03:00.0=1,0000:04:00.0=3,0000:05:00.0=2", sel, 2, bw, 1, s, b, 4, 4) == GS_PF_VFS_OK && s[0] == 1 &&
	      s[1] == 3 && b[0] == 2);
	CHECK(gs_parse_pf_vfs("0000:05:00.0=4", sel, 2, bw, 1, s, b, 4, 4) == GS_PF_VFS_OK && b[0] == 4);
	CHECK(gs_parse_pf_vfs("0000:05:00.0=16", sel, 2, bw, 1, s, b, 4, 4) == GS_PF_VFS_OK && b[0] == 16);
	CHECK(gs_parse_pf_vfs("0000:05:00.0=17", sel, 2, bw, 1, s, b, 4, 4) == GS_PF_VFS_SYNTAX);
	CHECK(gs_parse_pf_vfs("0000:03:00.0=5", sel, 2, bw, 1, s, b, 4, 4) == GS_PF_VFS_SYNTAX); /* a PF of bdfs (no ARI decoding) takes at most 4 */
	CHECK(gs_parse_pf_vfs("0000:06:00.0=2", sel, 2, bw, 1, s, b, 4, 6) == GS_PF_VFS_NOT_LISTED);
	CHECK(gs_parse_pf_vfs("0000:03:00.0=2,0000:03:00.0=3", sel, 2, bw, 1, s, b, 4, 6) == GS_PF_VFS_TWICE);
	CHECK(gs_parse_pf_vfs("0000:03:00.0=0", sel, 2, bw, 1, s, b, 4, 6) == GS_PF_VFS_SYNTAX);
	CHECK(gs_parse_pf_vfs("0000:03:00.0=17", sel, 2, bw, 1, s, b, 4, 6) == GS_PF_VFS_SYNTAX);
	CHECK(gs_parse_pf_vfs("0000:03:00.0=02", sel, 2, bw, 1, s, b, 4, 6) == GS_PF_VFS_SYNTAX);
	CHECK(gs_parse_pf_vfs("0000:03:00.0=1000", sel, 2, bw, 1, s, b, 4, 6) == GS_PF_VFS_SYNTAX);
	CHECK(gs_parse_pf_vfs("0000:03:00.0=", sel, 2, bw, 1, s, b, 4, 6) == GS_PF_VFS_SYNTAX);
	CHECK(gs_parse_pf_vfs("0000:03:00.0=2,", sel, 2, bw, 1, s, b, 4, 6) == GS_PF_VFS_SYNTAX);
	CHECK(gs_parse_pf_vfs("0000:03:00.0=2;0000:04:00.0=2", sel, 2, bw, 1, s, b, 4, 6) == GS_PF_VFS_SYNTAX);
	CHECK(gs_parse_pf_vfs("0000:03:00.1=2", sel, 2, bw, 1, s, b, 4, 6) == GS_PF_VFS_SYNTAX);
	CHECK(gs_parse_pf_vfs("0000:03:00.0", sel, 2, bw, 1, s, b, 4, 6) == GS_PF_VFS_SYNTAX);
}

static void test_ext_cap_hdr(void)
{
	CHECK(gs_ext_cap_hdr_is(0xc1410010u, GS_EXT_CAP_ID_SRIOV, 1)); /* GA10x/AD10x 0xBCC */
	CHECK(gs_ext_cap_hdr_is(0xc1c1000eu, GS_EXT_CAP_ID_ARI, 1));   /* hidden ARI 0xC14 */
	CHECK(!gs_ext_cap_hdr_is(0xc1c10015u, GS_EXT_CAP_ID_SRIOV, 1)); /* ReBAR */
	CHECK(!gs_ext_cap_hdr_is(0xc1420010u, GS_EXT_CAP_ID_SRIOV, 1)); /* version 2 */
	CHECK(!gs_ext_cap_hdr_is(0x00000000u, GS_EXT_CAP_ID_SRIOV, 1));
	CHECK(!gs_ext_cap_hdr_is(0xffffffffu, GS_EXT_CAP_ID_SRIOV, 1)); /* absent device */
	CHECK(!gs_ext_cap_hdr_is(0xc1c1000eu, GS_EXT_CAP_ID_SRIOV, 1));
}

static void test_bdf(void)
{
	static const char *const bad[] = {
		"0000:0a:00.1",	/* not function 0 */
		"0000:0A:00.0",	/* uppercase */
		"0000:03:20.0",	/* slot > 0x1f */
		"000:03:00.0",	/* short domain */
		"03:00.0",	/* no domain */
		"0000:03:00.0\n", "0000:03:00.0 ", " 0000:03:00.0",
		"0000:03:00", "0000-03:00.0", "0000:03:00.00", "",
		"010000:03:00.0",	/* extra leading zero */
		"00010000:03:00.0",	/* extra leading zeros */
		"80000000:03:00.0",	/* above INT_MAX: never a Linux domain */
		"ffffffff:03:00.0",
		"100000000:03:00.0",	/* 9 digits */
		"1000A:03:00.0",	/* uppercase in a wide domain */
		"10000:03:00.8",	/* function > 7 */
	};
	static const char *const canonical[] = {
		"0000:00:00.0", "0000:03:00.1", "000a:ff:1f.7", "ffff:01:00.0",
		"10000:00:00.0", "10001:e1:00.3", "7fffffff:ff:1f.7",
		"abcdef0:12:0a.0",
	};
	char text[GS_BDF_STR_SIZE], big[GS_BDF_LIST_STR_SIZE];
	struct gs_bdf b, list[GS_MAX_PFS + 1];
	unsigned int i;

	CHECK(gs_parse_pf_bdf("0000:03:00.0", &b));
	CHECK(b.domain == 0 && b.bus == 3 && b.devfn == 0);
	CHECK(gs_parse_pf_bdf("10de:ff:1f.0", &b));
	CHECK(b.domain == 0x10de && b.bus == 0xff && b.devfn == 0xf8);
	CHECK(!gs_parse_pf_bdf(NULL, &b));
	/* Intel VMD domains start at 10000; Linux prints them with 5+ digits. */
	CHECK(gs_parse_pf_bdf("10000:e1:00.0", &b));
	CHECK(b.domain == 0x10000 && b.bus == 0xe1 && b.devfn == 0);
	CHECK(gs_parse_pf_bdf("7fffffff:00:01.0", &b));
	CHECK(b.domain == 0x7fffffffu && b.devfn == 8);
	/* Any function for gs_parse_bdf(), function 0 only for the PF parser. */
	CHECK(gs_parse_bdf("0000:03:00.7", &b) && b.devfn == 7);
	CHECK(gs_parse_bdf("10000:03:1f.1", &b) && b.devfn == 0xf9);
	CHECK(!gs_parse_bdf(NULL, &b));
	CHECK(!gs_parse_bdf("0000:03:00.8", &b));
	CHECK(!gs_parse_pf_bdf("10000:03:00.1", &b));
	/* A failed parse leaves the cursor where it was. */
	{
		const char *s = "0000:03:00.1", *p = s;

		CHECK(!gs_parse_pf_bdf_at(&p, &b) && p == s);
	}
	/* Parsing and printing as Linux does gives back the same text. */
	for (i = 0; i < sizeof(canonical) / sizeof(canonical[0]); i++) {
		int len;

		CHECK(gs_parse_bdf(canonical[i], &b));
		len = snprintf(text, sizeof(text), "%04x:%02x:%02x.%x",
			       b.domain, b.bus, b.devfn >> 3, b.devfn & 7);
		CHECK(len > 0 && (unsigned int)len < sizeof(text));
		CHECK(strcmp(text, canonical[i]) == 0);
	}
	for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		checks++;
		if (gs_parse_pf_bdf(bad[i], &b)) {
			failures++;
			fprintf(stderr, "FAIL: accepted BDF \"%s\"\n", bad[i]);
		}
	}

	CHECK(gs_parse_pf_bdf_list("", list, GS_MAX_PFS) == 0);
	CHECK(gs_parse_pf_bdf_list(NULL, list, GS_MAX_PFS) == -1);
	CHECK(gs_parse_pf_bdf_list("0000:03:00.0", list, GS_MAX_PFS) == 1);
	CHECK(gs_parse_pf_bdf_list("0000:03:00.0,0000:04:00.0", list,
				   GS_MAX_PFS) == 2);
	CHECK(list[0].bus == 3 && list[1].bus == 4);
	CHECK(gs_parse_pf_bdf_list("0000:03:00.0,0000:03:00.0", list,
				   GS_MAX_PFS) == -1);
	CHECK(gs_parse_pf_bdf_list("0000:03:00.0,", list, GS_MAX_PFS) == -1);
	CHECK(gs_parse_pf_bdf_list(",0000:03:00.0", list, GS_MAX_PFS) == -1);
	CHECK(gs_parse_pf_bdf_list("0000:03:00.0,,0000:04:00.0", list,
				   GS_MAX_PFS) == -1);
	CHECK(gs_parse_pf_bdf_list("0000:03:00.0, 0000:04:00.0", list,
				   GS_MAX_PFS) == -1);
	CHECK(gs_parse_pf_bdf_list("0000:03:00.0,0000:03:00.4", list,
				   GS_MAX_PFS) == -1);
	/* GS_MAX_PFS short addresses are accepted, one more is not. */
	big[0] = '\0';
	for (i = 0; i < GS_MAX_PFS + 1; i++) {
		snprintf(text, sizeof(text), "0000:%02x:00.0", i + 1);
		if (i)
			strcat(big, ",");
		strcat(big, text);
		if (i + 1 == GS_MAX_PFS)
			CHECK(gs_parse_pf_bdf_list(big, list, GS_MAX_PFS) == (int)GS_MAX_PFS);
	}
	CHECK(gs_parse_pf_bdf_list(big, list, GS_MAX_PFS) == -1);
	/* GS_MAX_PFS longest addresses fit in GS_BDF_LIST_STR_SIZE. */
	big[0] = '\0';
	for (i = 0; i < GS_MAX_PFS; i++) {
		snprintf(text, sizeof(text), "7ffff0%02x:ff:1f.0", i);
		if (i)
			strcat(big, ",");
		strcat(big, text);
	}
	CHECK(strlen(big) + 1 == GS_BDF_LIST_STR_SIZE);
	CHECK(gs_parse_pf_bdf_list(big, list, GS_MAX_PFS) == (int)GS_MAX_PFS);
	CHECK(list[GS_MAX_PFS - 1].domain == 0x7ffff000u + GS_MAX_PFS - 1 && list[GS_MAX_PFS - 1].devfn == 0xf8);
}

/*
 * Reference layout check in 64-bit arithmetic, written independently of
 * gs_vf_geometry_check(): place every VF and look at where it lands.
 */
static enum gs_vf_geometry ref_geometry(unsigned long long numvfs,
					unsigned long long offset,
					unsigned long long stride,
					unsigned int occupied)
{
	unsigned long long i, fn;

	if (numvfs == 0)
		return GS_GEOM_OK;
	if (offset == 0)
		return GS_GEOM_OFFSET_ZERO;
	if (numvfs > 1 && stride == 0)
		return GS_GEOM_STRIDE_ZERO;
	if (offset + stride * (numvfs - 1) > 7)
		return GS_GEOM_BEYOND_SLOT;
	for (i = 0; i < numvfs; i++) {
		fn = offset + stride * i;
		if (occupied & (1u << fn))
			return GS_GEOM_COLLISION;
	}
	return GS_GEOM_OK;
}

static void test_vf_geometry(void)
{
	static const unsigned int masks[] = { 0x01, 0x03, 0x11, 0x81, 0xff, 0x00 };
	unsigned int n, off, str, m, mism = 0;

	/* NumVFs 0 places nothing, whatever offset and stride read. */
	CHECK(gs_vf_geometry_check(0, 0, 0, 0xff) == GS_GEOM_OK);
	CHECK(gs_vf_geometry_check(0, 0xffff, 0xffff, 0xff) == GS_GEOM_OK);
	/* One VF: offset 0 is the PF; stride does not matter. */
	CHECK(gs_vf_geometry_check(1, 0, 1, 0x01) == GS_GEOM_OFFSET_ZERO);
	CHECK(gs_vf_geometry_check(1, 4, 0, 0x03) == GS_GEOM_OK);
	CHECK(gs_vf_geometry_check(1, 7, 0, 0x03) == GS_GEOM_OK);
	CHECK(gs_vf_geometry_check(1, 8, 0, 0x03) == GS_GEOM_BEYOND_SLOT);
	/* Several VFs with stride 0 share one function. */
	CHECK(gs_vf_geometry_check(2, 4, 0, 0x03) == GS_GEOM_STRIDE_ZERO);
	CHECK(gs_vf_geometry_check(4, 0, 0, 0x03) == GS_GEOM_OFFSET_ZERO);
	/* Offset 4 / stride 1, as the public config-space dumps show at NumVFs 0; PF + audio at 0-1. */
	for (n = 1; n <= GS_DEFAULT_VFS; n++)
		CHECK(gs_vf_geometry_check(n, 4, 1, 0x03) == GS_GEOM_OK);
	/* Any configured count above 4 is refused there, up to the hardware's 16. */
	for (n = GS_DEFAULT_VFS + 1; n <= GS_VFS_MAX; n++)
		CHECK(gs_vf_geometry_check(n, 4, 1, 0x03) == GS_GEOM_BEYOND_SLOT);
	/* Collision with an existing function, first VF or a later one. */
	CHECK(gs_vf_geometry_check(4, 1, 1, 0x03) == GS_GEOM_COLLISION);
	CHECK(gs_vf_geometry_check(4, 4, 1, 0x83) == GS_GEOM_COLLISION);
	CHECK(gs_vf_geometry_check(3, 4, 1, 0x83) == GS_GEOM_OK);
	CHECK(gs_vf_geometry_check(7, 1, 1, 0x01) == GS_GEOM_OK);
	CHECK(gs_vf_geometry_check(8, 1, 1, 0x01) == GS_GEOM_BEYOND_SLOT);
	/* Stride 2: functions 1, 3, 5, 7. */
	CHECK(gs_vf_geometry_check(4, 1, 2, 0x01) == GS_GEOM_OK);
	CHECK(gs_vf_geometry_check(4, 1, 2, 0x05) == GS_GEOM_OK);
	CHECK(gs_vf_geometry_check(4, 1, 2, 0x09) == GS_GEOM_COLLISION);
	CHECK(gs_vf_geometry_check(5, 1, 2, 0x01) == GS_GEOM_BEYOND_SLOT);
	/* Overflow: products far beyond 32 bits never wrap to "inside". */
	CHECK(gs_vf_geometry_check(0xffff, 0xffff, 0xffff, 0) == GS_GEOM_BEYOND_SLOT);
	CHECK(gs_vf_geometry_check(2, 1, 0xffff, 0) == GS_GEOM_BEYOND_SLOT);
	CHECK(gs_vf_geometry_check(0xffffffffu, 1, 1, 0) == GS_GEOM_BEYOND_SLOT);
	CHECK(gs_vf_geometry_check(0x80000001u, 1, 0x80000000u, 0) ==
	      GS_GEOM_BEYOND_SLOT);
	CHECK(gs_vf_geometry_check(1, 0xffffffffu, 0, 0) == GS_GEOM_BEYOND_SLOT);
	CHECK(gs_vf_geometry_text(GS_GEOM_OK)[0] != '\0');
	CHECK(strcmp(gs_vf_geometry_text((enum gs_vf_geometry)99), "unknown") == 0);

	/* Exhaustive against the 64-bit reference on a small cube. */
	for (n = 0; n <= 9; n++)
		for (off = 0; off <= 10; off++)
			for (str = 0; str <= 10; str++)
				for (m = 0; m < sizeof(masks) / sizeof(masks[0]); m++)
					if (gs_vf_geometry_check(n, off, str, masks[m]) !=
					    ref_geometry(n, off, str, masks[m]))
						mism++;
	CHECK(mism == 0);
}

/*
 * Pure-logic model of what the kernel does with the guard, NOT a hardware
 * claim. A fixture gives the First VF Offset / VF Stride a device reports
 * for each NumVFs, separately with the ARI Capable Hierarchy bit clear and
 * set (the only inputs the SR-IOV spec lets them depend on), and optionally
 * what NumVFs reads back after each write (NULL: the value written).
 * sriov_init_keeps() mirrors compute_max_vf_buses() in Linux
 * drivers/pci/iov.c (writes NumVFs from TotalVFs down to 1, -EIO on offset 0
 * or on stride 0 with more than one VF) reading through the guard, which
 * checks the requested count with gs_vf_setup_check() and turns a refusal
 * into offset and stride 0.
 */
struct geometry_fixture {
	const char *name;
	unsigned short offset[2][GS_DEFAULT_VFS + 1];	/* [ari][numvfs] */
	unsigned short stride[2][GS_DEFAULT_VFS + 1];
	const unsigned short *numvfs_reads;		/* [numvfs written] */
};

static int sriov_init_keeps(const struct geometry_fixture *f, int ari,
			    unsigned int total, unsigned int occupied)
{
	unsigned int nr, off, str, rb;

	for (nr = total; nr; nr--) {
		rb = f->numvfs_reads ? f->numvfs_reads[nr] : nr;
		off = f->offset[ari][nr];
		str = f->stride[ari][nr];
		if (gs_vf_setup_check(nr, rb, off, str, occupied) != GS_GEOM_OK)
			off = str = 0;
		if (!off || (nr > 1 && !str))
			return 0;
	}
	return 1;
}

static void test_vf_setup_check(void)
{
	/* Requested 0 (the final reset) is never refused. */
	CHECK(gs_vf_setup_check(0, 0, 0, 0, 0xff) == GS_GEOM_OK);
	CHECK(gs_vf_setup_check(0, 4, 0, 0, 0xff) == GS_GEOM_OK);
	/* A clamped or ignored write is refused, even with a good layout. */
	CHECK(gs_vf_setup_check(4, 1, 4, 1, 0x03) == GS_GEOM_NUMVFS_MISMATCH);
	CHECK(gs_vf_setup_check(4, 0, 4, 1, 0x03) == GS_GEOM_NUMVFS_MISMATCH);
	CHECK(gs_vf_setup_check(1, 0, 4, 1, 0x03) == GS_GEOM_NUMVFS_MISMATCH);
	CHECK(gs_vf_setup_check(2, 0xffff, 4, 1, 0x03) == GS_GEOM_NUMVFS_MISMATCH);
	/* A matching read-back checks the layout of the requested count. */
	CHECK(gs_vf_setup_check(4, 4, 4, 1, 0x03) == GS_GEOM_OK);
	CHECK(gs_vf_setup_check(4, 4, 0, 1, 0x03) == GS_GEOM_OFFSET_ZERO);
	CHECK(gs_vf_setup_check(4, 4, 4, 0, 0x03) == GS_GEOM_STRIDE_ZERO);
	CHECK(gs_vf_setup_check(4, 4, 5, 1, 0x03) == GS_GEOM_BEYOND_SLOT);
	CHECK(gs_vf_setup_check(4, 4, 4, 1, 0x83) == GS_GEOM_COLLISION);
	CHECK(strcmp(gs_vf_geometry_text(GS_GEOM_NUMVFS_MISMATCH), "unknown") != 0);
}

static void test_vf_geometry_states(void)
{
	/*
	 * All fixtures below are made up. "constant" repeats the 4/1 the public
	 * config-space dumps show at NumVFs 0 for every NumVFs and both ARI states.
	 */
	static const struct geometry_fixture constant = {
		"constant 4/1",
		{ { 4, 4, 4, 4, 4 }, { 4, 4, 4, 4, 4 } },
		{ { 1, 1, 1, 1, 1 }, { 1, 1, 1, 1, 1 } },
		NULL,
	};
	/* Fine at NumVFs 0 and without ARI, beyond the slot once ARI is set. */
	static const struct geometry_fixture ari_moves = {
		"ARI moves VFs to 8+",
		{ { 4, 4, 4, 4, 4 }, { 4, 8, 8, 8, 8 } },
		{ { 1, 1, 1, 1, 1 }, { 1, 1, 1, 1, 1 } },
		NULL,
	};
	/* Fine at NumVFs 0 and 1, stride grows with NumVFs. */
	static const struct geometry_fixture numvfs_moves = {
		"stride grows with NumVFs",
		{ { 4, 4, 4, 4, 4 }, { 4, 4, 4, 4, 4 } },
		{ { 1, 1, 1, 1, 2 }, { 1, 1, 1, 1, 2 } },
		NULL,
	};
	/* Offset reads 0 only at NumVFs 4. */
	static const struct geometry_fixture zero_at_4 = {
		"offset 0 at NumVFs 4",
		{ { 4, 4, 4, 4, 0 }, { 4, 4, 4, 4, 0 } },
		{ { 1, 1, 1, 1, 1 }, { 1, 1, 1, 1, 1 } },
		NULL,
	};
	/* Starts on the audio function at NumVFs 1 only. */
	static const struct geometry_fixture audio_at_1 = {
		"VF0 on function 1 at NumVFs 1",
		{ { 4, 1, 4, 4, 4 }, { 4, 1, 4, 4, 4 } },
		{ { 1, 1, 1, 1, 1 }, { 1, 1, 1, 1, 1 } },
		NULL,
	};
	/* Clamps NumVFs to 1, as a card with hardware TotalVFs 1 might (unknown). */
	static const unsigned short reads_clamp_1[GS_DEFAULT_VFS + 1] = { 0, 1, 1, 1, 1 };
	static const struct geometry_fixture clamp_1 = {
		"NumVFs clamped to 1",
		{ { 4, 4, 4, 4, 4 }, { 4, 4, 4, 4, 4 } },
		{ { 1, 1, 1, 1, 1 }, { 1, 1, 1, 1, 1 } },
		reads_clamp_1,
	};
	/* Ignores every NumVFs write. */
	static const unsigned short reads_ignored[GS_DEFAULT_VFS + 1] = { 0, 0, 0, 0, 0 };
	static const struct geometry_fixture ignored = {
		"NumVFs writes ignored",
		{ { 4, 4, 4, 4, 4 }, { 4, 4, 4, 4, 4 } },
		{ { 1, 1, 1, 1, 1 }, { 1, 1, 1, 1, 1 } },
		reads_ignored,
	};

	CHECK(sriov_init_keeps(&constant, 0, 4, 0x03));
	CHECK(sriov_init_keeps(&constant, 1, 4, 0x03));
	CHECK(!sriov_init_keeps(&constant, 1, 4, 0x13));	/* fn 4 in use */
	CHECK(sriov_init_keeps(&ari_moves, 0, 4, 0x03));
	CHECK(!sriov_init_keeps(&ari_moves, 1, 4, 0x03));
	CHECK(!sriov_init_keeps(&ari_moves, 1, 1, 0x03));
	CHECK(sriov_init_keeps(&numvfs_moves, 1, 3, 0x03));
	CHECK(!sriov_init_keeps(&numvfs_moves, 1, 4, 0x03));
	CHECK(!sriov_init_keeps(&zero_at_4, 0, 4, 0x03));
	CHECK(sriov_init_keeps(&zero_at_4, 0, 3, 0x03));
	CHECK(!sriov_init_keeps(&audio_at_1, 0, 4, 0x03));
	CHECK(sriov_init_keeps(&audio_at_1, 0, 4, 0x01));
	/* Read-back differs: refused whenever more VFs are asked than kept. */
	CHECK(!sriov_init_keeps(&clamp_1, 0, 4, 0x03));
	CHECK(!sriov_init_keeps(&clamp_1, 1, 2, 0x03));
	CHECK(sriov_init_keeps(&clamp_1, 1, 1, 0x03));
	CHECK(!sriov_init_keeps(&ignored, 0, 4, 0x03));
	CHECK(!sriov_init_keeps(&ignored, 1, 1, 0x03));
	/* The NumVFs 0 values (index 0) never decide anything. */
	CHECK(sriov_init_keeps(&ari_moves, 0, 4, 0x03) ==
	      sriov_init_keeps(&constant, 0, 4, 0x03));
}

/*
 * Ada presents 4 from a hardware 1 (at most vfs); every other hardware count, on Ada and on Ampere, is capped by vfs and by
 * the generation's ceiling (Ampere 4, Ada 4, Blackwell 6: one table value each).
 */
static void test_default_vf_count(void)
{
	unsigned int i, vfs;

	for (i = 0; i < GS_DEVICE_COUNT; i++) {
		const struct gs_device *d = &gs_devices[i];

		if (d->generation == GS_BLACKWELL) {
			/* The count is read from the card; a raw 1 stays 1 (the Ada rule does not apply); a larger one is held to the Blackwell bound. */
			for (vfs = 1; vfs <= GS_VFS_MAX; vfs++) {
				CHECK_DEV(d, gs_vf_limit(d, 1, vfs) == 1);
				CHECK_DEV(d, gs_vf_limit(d, 8, vfs) == (vfs < 8 ? vfs : 8));
				CHECK_DEV(d, gs_vf_limit(d, 40, vfs) == vfs);
			}
			continue;
		}
		for (vfs = 1; vfs <= GS_VFS_MAX; vfs++) {
			unsigned int hw = d->generation == GS_ADA && d->totalvfs == 1 ? GS_DEFAULT_VFS : d->totalvfs;
			unsigned int cap = hw < GS_VFS_CEILING_HIDDEN ? hw : GS_VFS_CEILING_HIDDEN;
			unsigned int want = vfs < cap ? vfs : cap;

			CHECK_DEV(d, gs_vf_limit(d, d->totalvfs, vfs) == want);
		}
		/* With the default count every other row presents 4. */
		CHECK_DEV(d, gs_vf_limit(d, d->totalvfs, GS_DEFAULT_VFS) == GS_DEFAULT_VFS);
	}

	/* Blackwell decodes ARI function numbers. */
	CHECK(gs_generation_ari_decoding(GS_BLACKWELL) && !gs_generation_ari_decoding(GS_ADA) && !gs_generation_ari_decoding(GS_AMPERE));
	/* ARI geometry: the measured layout (offset 2, stride 1, PF and audio on 0 and 1) holds 8 VFs on functions 2-9 and 16 on 2-17;
	 * without ARI the same 8 do not fit; an occupied function 8 is a collision; no layout leaves the 32-function mask. */
	CHECK(gs_vf_geometry_check_fns(8, 2, 1, 0x03, GS_ARI_FNS) == GS_GEOM_OK);
	CHECK(gs_vf_geometry_check_fns(16, 2, 1, 0x03, GS_ARI_FNS) == GS_GEOM_OK);
	CHECK(gs_vf_geometry_check(8, 2, 1, 0x03) == GS_GEOM_BEYOND_SLOT);
	CHECK(gs_vf_geometry_check(6, 2, 1, 0x03) == GS_GEOM_OK);
	CHECK(gs_vf_geometry_check_fns(8, 2, 1, 0x103, GS_ARI_FNS) == GS_GEOM_COLLISION);
	CHECK(gs_vf_geometry_check_fns(31, 2, 1, 0x03, GS_ARI_FNS) == GS_GEOM_BEYOND_SLOT);
	CHECK(gs_vf_geometry_check_fns(30, 2, 1, 0x03, GS_ARI_FNS) == GS_GEOM_OK);

	/* The ceiling behind it: a raw 1 on Ada only. */
	CHECK(gs_vf_ceiling(gs_device_lookup(0x2684), 1) == GS_DEFAULT_VFS);
	CHECK(gs_vf_ceiling(gs_device_lookup(0x2684), 0) == 0);
	CHECK(gs_vf_ceiling(gs_device_lookup(0x2684), 2) == 2);
	CHECK(gs_vf_ceiling(gs_device_lookup(0x2206), 16) == GS_VFS_CEILING_HIDDEN);
	CHECK(gs_vf_ceiling(gs_device_lookup(0x2206), 1) == 1);
	/* The rule is the same on the open stack (the series patch totalvfs): a raw 1 on Ada counts as the default, any other row keeps its value. */
	CHECK(gs_vf_limit(gs_device_lookup(0x2783), 1, GS_DEFAULT_VFS) == GS_DEFAULT_VFS);
	CHECK(gs_vf_limit(gs_device_lookup(0x2783), 1, 2) == 2);
	CHECK(gs_vf_limit(gs_device_lookup(0x2783), 16, GS_DEFAULT_VFS) == GS_DEFAULT_VFS);
	CHECK(gs_vf_limit(gs_device_lookup(0x2d04), 1, GS_DEFAULT_VFS) == 1);
	CHECK(gs_vf_limit(gs_device_lookup(0x2d04), 4, 2) == 2);
	/* The patch 6-blackwell-host-totalvfs serves the Blackwell chips only. */
	CHECK(gs_generation_host_totalvfs_patch(GS_BLACKWELL) && !gs_generation_host_totalvfs_patch(GS_ADA) &&
	      !gs_generation_host_totalvfs_patch(GS_AMPERE));
	/* The raised word a Blackwell PF shows the kernel: only above the card's own value, never from 0, never lowered. */
	CHECK(gs_vf_raise(1, 4) == 4 && gs_vf_raise(1, 2) == 2 && gs_vf_raise(4, 4) == 4 && gs_vf_raise(4, 2) == 4);
	CHECK(gs_vf_raise(0, 4) == 0 && gs_vf_raise(1, 1) == 1 && gs_vf_raise(1, 0) == 1);
	/* A layout of offset 2, stride 1 beside the audio function (functions 0 and 1 in use): six VFs fit functions 2-7, a seventh does not. */
	CHECK(gs_vf_geometry_check(6, 2, 1, 0x03) == GS_GEOM_OK && gs_vf_geometry_check(7, 2, 1, 0x03) == GS_GEOM_BEYOND_SLOT);
	/* Ada's raw 0 stays 0. */
	CHECK(gs_vf_limit(gs_device_lookup(0x2783), 0, GS_DEFAULT_VFS) == 0);
}

/*
 * The workstation rows: 27b1, 27b2 and the laptop 28b8 report TotalVFs 1;
 * 28b0, 24b0, 2571 and the laptop 24b6, 25b9 and 25ba report 16. With the
 * default count each presents 4 VFs, on functions 4-7 of the GA102/AD104
 * layout (first VF offset 4, stride 1).
 */
static void test_workstation_vfs(void)
{
	unsigned int i, limit;

	for (i = 0; i < sizeof(workstation) / sizeof(workstation[0]); i++) {
		const struct gs_device *d = gs_device_lookup(workstation[i]);

		CHECK(d != NULL);
		if (!d)
			continue;
		CHECK_DEV(d, d->totalvfs == (d->generation == GS_ADA && d->device != 0x28b0 ? 1 : 16));
		CHECK_DEV(d, d->sriov_pos == 0xbcc && d->ari_pos == 0xc14 && d->msix_pos == 0xc8);
		limit = gs_vf_limit(d, d->totalvfs, GS_DEFAULT_VFS);
		CHECK_DEV(d, limit == GS_DEFAULT_VFS);
		CHECK_DEV(d, gs_vf_geometry_check(limit, 4, 1, 0x03) == GS_GEOM_OK);
	}
}

/*
 * The AD104 row (10de:2783): the public config-space dumps show 0xBCC =
 * c1410010 (hidden SR-IOV v1), InitialVFs/TotalVFs 1/1, first VF offset 4,
 * stride 1; 0xC14 = c1c1000e (hidden ARI v1, next function 1); PF and audio
 * at functions 0-1, so VFs start at function 4. The row presents the RTX
 * 6000 Ada (10de:26b1) with the board subsystem. The table must keep
 * reproducing that layout with the default options, which present four VFs
 * (functions 4-7).
 */
static void test_ada_config(void)
{
	const struct gs_device *d = gs_device_lookup(0x2783);
	unsigned int limit;

	CHECK(d != NULL);
	if (!d)
		return;
	/* Identity: the generation's target; the board subsystem is kept (wildcard <pgpu>). */
	CHECK(d->generation == GS_ADA);
	CHECK(gs_target_of(d)->device == 0x26b1);
	/* Capabilities at the table offsets, MSI-X hide bit as on Ampere. */
	CHECK(d->sriov_pos == 0xbcc);
	CHECK(gs_ext_cap_hdr_is(0xc1410010u, GS_EXT_CAP_ID_SRIOV, 1));
	CHECK(d->ari_pos == 0xc14 && gs_ext_cap_hdr_is(0xc1c1000eu, GS_EXT_CAP_ID_ARI, 1));
	CHECK(d->msix_hide_pos == 0x41c);
	/* Default options (vfs 4): four VFs, at functions 4-7. */
	limit = gs_vf_limit(d, 1, GS_DEFAULT_VFS);
	CHECK(limit == GS_DEFAULT_VFS);
	CHECK(gs_vf_geometry_check(limit, 4, 1, 0x03) == GS_GEOM_OK);
	CHECK(gs_vf_setup_check(limit, limit, 4, 1, 0x03) == GS_GEOM_OK);
}

int main(void)
{
	test_constants();
	test_targets();
	test_generation_traits();
	test_table_entries();
	test_lookup();
	test_vf_limit();
	test_vf_count_guard();
	test_pf_vfs();
	test_ext_cap_hdr();
	test_bdf();
	test_vf_geometry();
	test_vf_setup_check();
	test_vf_geometry_states();
	test_default_vf_count();
	test_workstation_vfs();
	test_ada_config();

	if (failures) {
		fprintf(stderr, "test_devices: %d of %d checks failed\n",
			failures, checks);
		return 1;
	}
	printf("test_devices: %d checks passed\n", checks);
	return 0;
}
