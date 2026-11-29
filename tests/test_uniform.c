// SPDX-License-Identifier: MIT
/*
 * Every generation behaves the same: the default vGPU type, the capacity rule (the VF count never exceeds
 * the instances the chosen type holds in the card's own memory), mixed sizes by the entry-acceptance row (on in a build with it,
 * off on every generation without it), and the CLI
 * fixes of the same round. It reuses test_lifecycle.c whole (its simulated host and fixtures), renaming that file's main(); a
 * section is written like one there. Each CHECK names the failure it catches.
 */
#include <stdio.h>

#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
#define main lifecycle_main
#include "test_lifecycle.c"
#undef main
#include "gs_plan.h"

/* The three generations by one listed device each: Ampere RTX 3080, Ada RTX 4070, Blackwell RTX 5060 Ti. */
static const struct {
	unsigned int device, type, fb, bigger;
	const char *name;
} gens[] = {
	{ 0x2206, 525, 2048, 529, "Ampere" },
	{ 0x2783, 942, 2048, 946, "Ada" },
	{ 0x2d04, 1519, 3072, 1521, "Blackwell" },
};

/* A table of the generation's own type and one larger CUDA type, each with Max Instances 32 (the larger card's count) and no placements. */
static void gen_table(char *t, size_t len, unsigned int g)
{
	snprintf(t, len, "GPU 00000000:03:00.0\n");
	cp_type(t, len, gens[g].type, "NVIDIA own-2Q", gens[g].fb, gens[g].fb / 1024, "N/A");
	cp_type(t, len, gens[g].bigger, "NVIDIA big-4Q", 4096, 4, "N/A");
}

/*
 * Detects: a default type that is not the one rule of every generation (D167): the largest Q type that lets all of the card's VFs run
 * at once (98304 MiB holds 24 of the 4 GiB type: it wins over the smaller one), else the smallest Q type that fits once (8192 MiB holds
 * fewer than 4 of either: the smaller one), and a count of the user's that the larger type cannot hold keeps the smaller one.
 */
static void test_default_type(void)
{
	char t[4096], err[256];
	struct gs_config c;
	struct gs_card card;

	for (unsigned int g = 0; g < sizeof(gens) / sizeof(gens[0]); g++) {
		gen_table(t, sizeof(t), g);
		cp_card(&card, gens[g].device, t);
		card.fb_total_mib = 98304;
		CHECK(config_ok(&c, "bdfs=0000:03:00.0\n", err) && gs_card_type(&c, &card, 0) == gens[g].bigger,
		      "%s: room for 4 of the larger type: %u, got %u", gens[g].name, gens[g].bigger, gs_card_type(&c, &card, 0));
		card.fb_total_mib = 8192;
		CHECK(gs_card_type(&c, &card, 0) == gens[g].type, "%s: neither holds 4: the smaller %u, got %u", gens[g].name, gens[g].type,
		      gs_card_type(&c, &card, 0));
		card.fb_total_mib = 16384;
		CHECK(config_ok(&c, "bdfs=0000:03:00.0\nvfs=1\n", err) && gs_card_type(&c, &card, 0) == gens[g].bigger,
		      "%s: one VF: the larger type, got %u", gens[g].name, gs_card_type(&c, &card, 0));
	}
}

/*
 * Detects: the capacity rule applied to one generation only. On every card the type's instances are the card's memory (memory.total
 * in whole GiB: 6141 MiB is 6 GiB) over the type's size (Max Instances 32 is a larger card's): the default count stays and only that
 * many VFs take the type, a chosen count above it is refused up front naming the count that fits, and with no memory known nothing is
 * capped or refused.
 */
static void test_capacity_rule(void)
{
	char t[4096], err[256], why[400], label[64];
	struct gs_config c;
	struct gs_card card;

	for (unsigned int g = 0; g < sizeof(gens) / sizeof(gens[0]); g++) {
		unsigned int fit = 6144 / gens[g].fb;

		gen_table(t, sizeof(t), g);
		cp_card(&card, gens[g].device, t);
		card.totalvfs = card.entry->totalvfs ? card.entry->totalvfs : 1; /* the card's own register: 16 Ampere, 1 Ada and Blackwell */
		card.fb_total_mib = 6141;
		snprintf(label, sizeof(label), "set vfs.0000:03:00.0=%u", fit);
		CHECK(config_ok(&c, "bdfs=0000:03:00.0\n", err) && gs_card_type_instances(&card, gens[g].type) == fit &&
		      gs_card_vfs(&c, &card, why, sizeof(why)) == fit && !gs_card_type_refusal(&c, &card, why, sizeof(why)),
		      "%s: 6141 MiB holds %u of type %u; the default count is capped, not refused", gens[g].name, fit, gens[g].type);
		CHECK(config_ok(&c, "bdfs=0000:03:00.0\nvfs=4\n", err) && gs_card_type_refusal(&c, &card, why, sizeof(why)) == 1 &&
		      contains(why, label) && contains(why, "fewer than the 4 VFs chosen"), "%s: vfs=4 is refused naming %u: '%s'", gens[g].name, fit, why);
		snprintf(why, sizeof(why), "bdfs=0000:03:00.0\nvfs.0000:03:00.0=%u\n", fit);
		CHECK(config_ok(&c, why, err) && !gs_card_type_refusal(&c, &card, why, sizeof(why)), "%s: %u VFs are accepted", gens[g].name, fit);
		card.fb_total_mib = 0;
		CHECK(config_ok(&c, "bdfs=0000:03:00.0\nvfs=4\n", err) && !gs_card_type_refusal(&c, &card, why, sizeof(why)) &&
		      gs_card_vfs(&c, &card, why, sizeof(why)) == 4, "%s: memory not known: Max Instances 32 holds 4, nothing refused", gens[g].name);
	}
}

/*
 * Detects: a default count the card's type cannot fill. Without a count of the user's the card is asked for 4 lowered to what
 * its memory holds of the type, on every generation, so no VF of the default count is left untyped and no "set vfs" hint is printed;
 * with room for 4 or more it stays 4; a count the user set above what fits is still refused.
 */
static void test_default_count_fits(void)
{
	char t[4096], err[256], why[400];
	struct gs_config c;
	struct gs_card card;

	for (unsigned int g = 0; g < sizeof(gens) / sizeof(gens[0]); g++) {
		unsigned int fit;

		gen_table(t, sizeof(t), g);
		cp_card(&card, gens[g].device, t);
		card.fb_total_mib = 4096;
		fit = 4096 / gens[g].fb;
		CHECK(config_ok(&c, "bdfs=0000:03:00.0\n", err) && gs_card_wanted_vfs(&c, &card) == fit &&
		      !gs_card_fit_line(&c, &card, why, sizeof(why)) && !gs_card_type_refusal(&c, &card, why, sizeof(why)),
		      "%s: 4096 MiB holds %u of type %u: the default asks for %u, got %u", gens[g].name, fit, gens[g].type, fit,
		      gs_card_wanted_vfs(&c, &card));
		CHECK(config_ok(&c, "bdfs=0000:03:00.0\nvfs=4\n", err) && gs_card_wanted_vfs(&c, &card) == 4 &&
		      gs_card_type_refusal(&c, &card, why, sizeof(why)) == 1, "%s: vfs=4 set by the user is refused, not lowered", gens[g].name);
		card.fb_total_mib = 98304;
		CHECK(config_ok(&c, "bdfs=0000:03:00.0\n", err) && gs_card_wanted_vfs(&c, &card) == GS_DEFAULT_VFS,
		      "%s: a card with room for more keeps the default 4", gens[g].name);
	}
}

/*
 * Detects: the mixed-size rule not applied as one rule. Every generation accepts vf_types and plans the mode with each VF's own type
 * (every build carries the entry-acceptance row).
 */
static void test_mixed_every_generation(void)
{
	char t[4096], err[256], why[400];
	struct gs_config c;
	struct gs_card card;
	struct gs_vgpu_card k;

	for (unsigned int g = 0; g < sizeof(gens) / sizeof(gens[0]); g++) {
		char text[160];

		snprintf(text, sizeof(text), "bdfs=0000:03:00.0\nvf_types.0000:03:00.0=%u,%u,%u,%u\n", gens[g].type, gens[g].type, gens[g].bigger,
			 gens[g].bigger);
		gen_table(t, sizeof(t), g);
		cp_card(&card, gens[g].device, t);
		card.fb_total_mib = 16384;
		card.placeable_mib = 16384;
		CHECK(config_ok(&c, text, err), "%s: the key parses on every generation: %s", gens[g].name, err);

		why[0] = '\0';
		CHECK(gs_card_mixed(&c, &card, why, sizeof(why)) == 1 && gs_card_type(&c, &card, 3) == gens[g].bigger,
		      "%s: vf_types accepted, each VF takes its own type: '%s'", gens[g].name, why);
		memset(&k, 0, sizeof(k));
		gs_vgpu_card_types(&c, &card, &k);
		CHECK(k.mixed && k.vf_type[0] == gens[g].type && k.vf_type[2] == gens[g].bigger,
		      "%s: the mixed-size mode planned: mixed %d", gens[g].name, k.mixed);
	}
}

/* What the driver prints for a Blackwell card on an 8 GiB board: a table whose placements reach a larger card's memory, and the card's own memory. */
static int bw_capture(const char *const argv[], char *out, size_t len)
{
	if (!strcmp(argv[1], "vgpu")) {
		char t[4096];

		snprintf(t, sizeof(t), "GPU 00000000:03:00.0\n");
		cp_type(t, sizeof(t), 1519, "NVIDIA RTX Pro 6000 Blackwell DC-3Q", 3072, 3, "0 3 6 9 12 15 18 21 24 27 30 33 36 39 42 45");
		cp_type(t, sizeof(t), 1521, "NVIDIA RTX Pro 6000 Blackwell DC-4Q", 4096, 4, "0 4 8 12 16 20 24 28 32 36 40 44");
		gs_copy(out, len, t);
	} else {
		gs_copy(out, len, "8188\n");
	}
	return 0;
}

/* Detects: mixed sizes judged against the grid the table lists (48 GiB) instead of the card's own memory (on a row with the bit on). */
static void test_placeable_bound(void)
{
	char run[GS_PATH_MAX], err[256], why[400];
	struct gs_host h;
	struct gs_card card;
	struct gs_config c;

	gs_pathf(run, sizeof(run), "%s/uniform-run", tmp);
	gs_mkdir_p(run, 0755);
	memset(&h, 0, sizeof(h));
	h.sys = tmp;
	h.run_dir = run;
	h.capture = bw_capture;
	cp_card(&card, 0x2d04, NULL);
	CHECK(gs_card_types_read(&h, &card) == 2 && card.fb_total_mib == 8188 && card.placeable_mib == 8188,
	      "the card places its own 8188 MiB: %u types, memory %u, placeable %u", card.ntypes, card.fb_total_mib, card.placeable_mib);
	CHECK(config_ok(&c, "bdfs=0000:03:00.0\nvf_types.0000:03:00.0=1521,1521\n", err) && gs_card_mixed(&c, &card, why, sizeof(why)) == -1 &&
	      contains(why, "add up to 8192 MiB, and the card places 8188 MiB"), "two 4 GiB VFs do not fit 8188 MiB: '%s'", why);
	CHECK(config_ok(&c, "bdfs=0000:03:00.0\nvf_types.0000:03:00.0=1519,1521\n", err) && gs_card_mixed(&c, &card, why, sizeof(why)) == 1,
	      "3 + 4 GiB fit: '%s'", why);
}

/* Detects: the global vfs above 4 accepted on Ampere (a warning) while Ada refuses it. */
static void test_global_vfs_rule(void)
{
	struct gs_config cfg;
	char why[512];

	gs_config_defaults(&cfg);
	cfg.vfs = 5;
	CHECK(gs_vfs_check(gs_device_lookup(0x2206), &cfg, NULL, why, sizeof(why)) == -1 &&
	      gs_vfs_check(gs_device_lookup(0x2783), &cfg, NULL, why, sizeof(why)) == -1, "vfs=5 is refused on Ampere and on Ada");
}

/* Detects: setup refusing the --ari/--msix its own repeat command prints, a vm command without a VM reported as a selection problem, and a --dry-run refusal that names one of the options it refuses. */
static void test_cli_fixes(void)
{
	char *out;
	int rc;

	rc = run_cli(&out, NULL, (const char *const[]){ "setup", "--ari=off", "--msix=on", "--no-such-option", NULL });
	CHECK(rc == GS_EXIT_USAGE && contains(out, "--no-such-option") && !contains(out, "'--ari=off'"), "setup takes --ari and --msix: %s", out);
	free(out);
	rc = run_cli(&out, NULL, (const char *const[]){ "vm", "attach", NULL });
	CHECK(rc == GS_EXIT_USAGE && contains(out, "vm attach needs a VM") && !contains(out, "no device selected"), "vm attach without a VM: %s", out);
	free(out);
	rc = run_cli(&out, NULL, (const char *const[]){ "install", "--dry-run", "--vf-types", "0000:03:00.0=942,942", NULL });
	CHECK(rc == GS_EXIT_USAGE && contains(out, "--vf-types") && contains(out, "--frame-rate-cap"), "the --dry-run refusal names every option it refuses: %s", out);
	free(out);
}

/* NVIDIA's 580.159.01 Q types (and a B and a MIG type) of each identity: id, name, profile MiB, NVIDIA's <maxVgpus>. */
static const struct { unsigned int gen, id, mib, count; const char *name; } real[] = {
	{ GS_AMPERE, 524, 1024, 32, "NVIDIA RTXA6000-1Q" }, { GS_AMPERE, 525, 2048, 24, "NVIDIA RTXA6000-2Q" },
	{ GS_AMPERE, 526, 3072, 16, "NVIDIA RTXA6000-3Q" }, { GS_AMPERE, 527, 4096, 12, "NVIDIA RTXA6000-4Q" },
	{ GS_AMPERE, 528, 6144, 8, "NVIDIA RTXA6000-6Q" }, { GS_AMPERE, 529, 8192, 6, "NVIDIA RTXA6000-8Q" },
	{ GS_ADA, 941, 1024, 32, "NVIDIA RTX6000-Ada-1Q" }, { GS_ADA, 942, 2048, 24, "NVIDIA RTX6000-Ada-2Q" },
	{ GS_ADA, 943, 3072, 16, "NVIDIA RTX6000-Ada-3Q" }, { GS_ADA, 944, 4096, 12, "NVIDIA RTX6000-Ada-4Q" },
	{ GS_ADA, 945, 6144, 8, "NVIDIA RTX6000-Ada-6Q" }, { GS_ADA, 946, 8192, 6, "NVIDIA RTX6000-Ada-8Q" },
	{ GS_BLACKWELL, 1546, 2048, 48, "NVIDIA RTX Pro 6000 Blackwell DC-1-2Q" }, { GS_BLACKWELL, 1518, 2048, 48, "NVIDIA RTX Pro 6000 Blackwell DC-2B" },
	{ GS_BLACKWELL, 1519, 3072, 32, "NVIDIA RTX Pro 6000 Blackwell DC-3Q" }, { GS_BLACKWELL, 1521, 4096, 24, "NVIDIA RTX Pro 6000 Blackwell DC-4Q" },
	{ GS_BLACKWELL, 1523, 6144, 16, "NVIDIA RTX Pro 6000 Blackwell DC-6Q" }, { GS_BLACKWELL, 1525, 8192, 12, "NVIDIA RTX Pro 6000 Blackwell DC-8Q" },
	{ GS_BLACKWELL, 1528, 12288, 8, "NVIDIA RTX Pro 6000 Blackwell DC-12Q" }, { GS_BLACKWELL, 1531, 16384, 6, "NVIDIA RTX Pro 6000 Blackwell DC-16Q" },
};

/* A card of device with memory.total mib whose table is the identity's rows of real[], each count the scaled table's for table_mib (0: NVIDIA's). */
static void real_card(struct gs_card *c, unsigned int device, unsigned int mib, unsigned int table_mib)
{
	cp_card(c, device, NULL);
	for (size_t i = 0; i < sizeof(real) / sizeof(real[0]); i++)
		if (real[i].gen == c->entry->generation && c->ntypes < GS_VTYPES_MAX)
			c->types[c->ntypes++] = (struct gs_vtype){ real[i].id, real[i].mib,
								   table_mib ? gs_card_mem_mib(table_mib) / real[i].mib : real[i].count,
								   gs_vgpu_name_q(real[i].name), 0 };
	c->fb_total_mib = mib;
}

/*
 * D167 on NVIDIA's values. Detects: a default type that is not the largest Q type letting all of the card's VFs run (12 GB Ada 943, 16 GB
 * Blackwell 1521, 20 GB Ampere 527, 10 GB Ampere 525), a fallback other than the smallest Q type (8 GB Blackwell 1519), a MIG or B type
 * taken as the default, and (D171) a 16 GB and an 8 GB Blackwell sharing one section instead of each getting its own.
 */
static void test_d167(void)
{
	struct gs_card c, two[2];
	struct gs_config cfg;
	struct gs_tt_result r;
	char err[256], why[256], xml[16384];
	size_t off = 0;
	unsigned int n;

	CHECK(config_ok(&cfg, "bdfs=0000:03:00.0\n", err), "config");
	real_card(&c, 0x2783, 12282, 12282);
	CHECK(gs_card_type(&cfg, &c, 0) == 943, "12 GB Ada: 943 (3Q), got %u", gs_card_type(&cfg, &c, 0));
	real_card(&c, 0x2d04, 16303, 16303);
	CHECK(gs_card_type(&cfg, &c, 0) == 1521, "16 GB Blackwell: 1521 (DC-4Q), got %u", gs_card_type(&cfg, &c, 0));
	real_card(&c, 0x2d04, 8151, 8151);
	CHECK(gs_card_type(&cfg, &c, 0) == 1519 && gs_card_vfs(&cfg, &c, err, sizeof(err)) == 2,
	      "8 GB Blackwell: no Q type holds 4, the smallest Q type 1519 with 2 VFs (not DC-1-2Q or DC-2B), got %u", gs_card_type(&cfg, &c, 0));
	real_card(&c, 0x2206, 20480, 20480);
	CHECK(gs_card_type(&cfg, &c, 0) == 527, "20 GB Ampere: 527 (4Q), got %u", gs_card_type(&cfg, &c, 0));
	real_card(&c, 0x2206, 10240, 10240);
	CHECK(gs_card_type(&cfg, &c, 0) == 525, "10 GB Ampere: 525 (2Q), got %u", gs_card_type(&cfg, &c, 0));
	real_card(&c, 0x2206, 10240, 0);
	CHECK(gs_card_type(&cfg, &c, 0) == 525, "NVIDIA's counts, bounded by the card's memory: the same 525, got %u", gs_card_type(&cfg, &c, 0));
	CHECK(config_ok(&cfg, "bdfs=0000:03:00.0\ntype.0000:03:00.0=529\n", err) && gs_card_type(&cfg, &c, 0) == 529, "an explicit type.ADDRESS stays");

	/* 16 GB and 8 GB Blackwell (D171): each its own section and counts, so the 16 GB card keeps 1521 with 4 VFs. */
	CHECK(config_ok(&cfg, "bdfs=0000:03:00.0\n", err), "config");
	off += (size_t)snprintf(xml + off, sizeof(xml) - off, "<vgpuconfig>\n");
	for (size_t i = 0; i < sizeof(real) / sizeof(real[0]); i++)
		if (real[i].gen == GS_BLACKWELL)
			off += (size_t)snprintf(xml + off, sizeof(xml) - off, "<vgpuType id=\"%u\" name=\"%s\"><profileSize>0x%llx</profileSize></vgpuType>\n",
						real[i].id, real[i].name, (unsigned long long)real[i].mib << 20);
	off += (size_t)snprintf(xml + off, sizeof(xml) - off,
				"<pgpu>\n<devId vendorId=\"0x10de\" deviceId=\"0x2BB5\" subsystemVendorId=\"0x10de\" subsystemId=\"0x204E\"/>\n");
	for (size_t i = 0; i < sizeof(real) / sizeof(real[0]); i++)
		if (real[i].gen == GS_BLACKWELL)
			off += (size_t)snprintf(xml + off, sizeof(xml) - off, "<supportedVgpu vgpuId=\"%u\">\n<maxVgpus>%u</maxVgpus>\n</supportedVgpu>\n",
						real[i].id, real[i].count);
	snprintf(xml + off, sizeof(xml) - off, "</pgpu>\n</vgpuconfig>\n");
	real_card(&two[0], 0x2d04, 16303, 0);
	real_card(&two[1], 0x2d04, 8151, 0);
	gs_addr_parse("0000:04:00.0", &two[1].pf);
	CHECK(gs_type_table_filter(xml, strlen(xml), two, 2, &r, why, sizeof(why)) == 0 && r.nsec == 2 && r.sec[0].subsystem == 0x1010 &&
	      r.sec[1].subsystem == 0x1008 && contains(r.record, "drop 0x2BB5/0x1008 1531 16384 MiB") && !contains(r.record, "drop 0x2BB5/0x1010 1531") &&
	      !contains(r.record, "size "), "a section each: the 8 GB card loses DC-16Q, the 16 GB card keeps it: %s", r.record ? r.record : "");
	gs_type_table_free(&r);
	real_card(&c, 0x2d04, 16303, 16303);
	CHECK(gs_card_type(&cfg, &c, 0) == 1521 && gs_card_vfs(&cfg, &c, err, sizeof(err)) == 4,
	      "16 GB Blackwell beside an 8 GB one: its own counts, 1521 with 4 VFs, got %u", gs_card_type(&cfg, &c, 0));
	n = gs_type_table_rows(xml, strlen(xml), 0x2bb5, 0x204e, c.types, GS_VTYPES_MAX);
	CHECK(n == 8 && c.types[0].id == 1546 && !c.types[0].compute && !c.types[1].compute && c.types[2].compute && c.types[2].instances == 32,
	      "the identity's rows: NVIDIA's counts, MIG and B types are not Q: %u rows", n);
}

int main(void)
{
	cli = getenv("GS_CLI");
	srcdir = getenv("GS_SRC");
	if (!cli || !srcdir) {
		fprintf(stderr, "set GS_CLI and GS_SRC (make test does)\n");
		return 2;
	}
	if (geteuid() == 0 && !getenv("GS_TEST_ALLOW_ROOT")) {
		fprintf(stderr, "test_uniform: refusing to run as root\n");
		return 2;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	signal(SIGALRM, watchdog);
	alarm(60);
	gs_test_template(tmp, sizeof(tmp), "gs-uniform-test.XXXXXX");
	if (!mkdtemp(tmp))
		die("mkdtemp");
	set_section("default_type");
	test_default_type();
	set_section("capacity_rule");
	test_capacity_rule();
	set_section("default_count_fits");
	test_default_count_fits();
	set_section("mixed_every_generation");
	test_mixed_every_generation();
	set_section("placeable_bound");
	test_placeable_bound();
	set_section("global_vfs_rule");
	test_global_vfs_rule();
	set_section("cli_fixes");
	test_cli_fixes();
	set_section("d167");
	test_d167();
	printf("test_uniform: %d checks, %d failures, %d skipped\n", checks, failures, skips);
	if (!failures && !getenv("GS_TEST_KEEP"))
		rm_rf(tmp);
	return failures ? 1 : 0;
}
