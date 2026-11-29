// SPDX-License-Identifier: MIT
/*
 * The vGPU type table nvidia-vgpud reads (src/typetable.c): the filter on a small table of NVIDIA's
 * vgpuConfig.xml shape (NVIDIA's own file is not in the tree), its rule for several GPUs of one generation and of several
 * generations, the files activation and install write and uninstall removes, the option, and status. It reuses test_lifecycle.c
 * whole (its simulated host), renaming that file's main(). Each CHECK names the failure it catches.
 */
#include <stdio.h>

#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
#define main lifecycle_main
#include "test_lifecycle.c"
#undef main

#include "gs_plan.h"
#include "gs_typetable.h"

/*
 * The table: one fragment per line group, in NVIDIA's shape (a type's own devId, profileSize and framebuffer; per identity one
 * <pgpu> whose entries carry maxVgpus and a signature). Ampere 2230/0: 525 (2 GiB). Ada 26b1/0: 942 (2 GiB), 946 (8 GiB), 950
 * (24 GiB). Blackwell 2bb5/204e: 1519 (3 GiB), 1525 (8 GiB), 1530 (16 GiB), 1543 (48 GiB).
 */
enum {
	F_HEAD, F_TYPES,
	F_AMPERE_OPEN, F_525, F_AMPERE_CLOSE,
	F_ADA_OPEN, F_942, F_946, F_950, F_ADA_CLOSE,
	F_BW_OPEN, F_1519, F_1525, F_1530, F_1543, F_BW_CLOSE,
	F_TAIL, F_COUNT
};

/* A type with NVIDIA's 32 MiB GSP heap (the small types of Ada and Blackwell). */
#define TYPE_RES(id, name, dev, sub, profile, fb, res) \
	"  <vgpuType id=\"" #id "\" name=\"" name "\" class=\"Quadro\">\n" \
	"    <devId vendorId=\"0x10de\" deviceId=\"" dev "\" subsystemVendorId=\"0x10de\" subsystemId=\"" sub "\"/>\n" \
	"    <profileSize>" profile "</profileSize>\n" \
	"    <framebuffer>" fb "</framebuffer>\n" \
	"    <gspHeapSize>0x2000000</gspHeapSize>\n" \
	"    <fbReservation>" res "</fbReservation>\n" \
	"    <license>QVDWS;VWS;VWSExt</license>\n" \
	"  </vgpuType>\n"
/* A type whose framebuffer is less than its profile: NVIDIA reserves the rest (96 MiB here). */
#define TYPE(id, name, dev, sub, profile, fb) TYPE_RES(id, name, dev, sub, profile, fb, "0x6000000")
#define ENTRY(id, max, sig) \
	"    <supportedVgpu vgpuId=\"" #id "\">\n" \
	"      <maxVgpus>" #max "</maxVgpus>\n" \
	"      <digest type=\"signature\">" sig "</digest>\n" \
	"    </supportedVgpu>\n"
#define PGPU(dev, sub) \
	"  <pgpu fractionalMultiVgpu=\"1\" hostVgpuMode=\"sriov\">\n" \
	"    <devId vendorId=\"0x10de\" deviceId=\"" dev "\" subsystemVendorId=\"0x10de\" subsystemId=\"" sub "\"/>\n"

static const char *const frag[F_COUNT] = {
	[F_HEAD] = "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<vgpuconfig>\n  <version>1.0</version>\n",
	[F_TYPES] = TYPE(525, "NVIDIA RTXA6000-2Q", "0x2230", "0x14FA", "0x80000000", "0x74000000")
		    TYPE(942, "NVIDIA RTX6000-Ada-2Q", "0x26B1", "0x1739", "0x80000000", "0x74000000")
		    TYPE(946, "NVIDIA RTX6000-Ada-8Q", "0x26B1", "0x173D", "0x200000000", "0x1E8000000")
		    TYPE(950, "NVIDIA RTX6000-Ada-24Q", "0x26B1", "0x1741", "0x600000000", "0x5E0000000")
		    TYPE(1519, "NVIDIA RTX Pro 6000 Blackwell DC-3Q", "0x2BB5", "0x218B", "0xc0000000", "0xB8000000")
		    TYPE(1525, "NVIDIA RTX Pro 6000 Blackwell DC-8Q", "0x2BB5", "0x2191", "0x200000000", "0x1F0000000")
		    TYPE(1530, "NVIDIA RTX Pro 6000 Blackwell DC-16Q", "0x2BB5", "0x2196", "0x400000000", "0x3E0000000")
		    TYPE(1543, "NVIDIA RTX Pro 6000 Blackwell DC-48Q", "0x2BB5", "0x21A3", "0xC00000000", "0xBE0000000"),
	[F_AMPERE_OPEN] = PGPU("0x2230", "0x0"),
	[F_525] = ENTRY(525, 24, "a525"),
	[F_AMPERE_CLOSE] = "  </pgpu>\n",
	[F_ADA_OPEN] = PGPU("0x26B1", "0x0"),
	[F_942] = ENTRY(942, 24, "a942"),
	[F_946] = ENTRY(946, 6, "a946"),
	[F_950] = ENTRY(950, 2, "a950"),
	[F_ADA_CLOSE] = "  </pgpu>\n",
	[F_BW_OPEN] = PGPU("0x2BB5", "0x204E"),
	[F_1519] = ENTRY(1519, 32, "b1519"),
	[F_1525] = ENTRY(1525, 12, "b1525"),
	[F_1530] = ENTRY(1530, 6, "b1530"),
	[F_1543] = ENTRY(1543, 2, "b1543"),
	[F_BW_CLOSE] = "  </pgpu>\n",
	[F_TAIL] = "</vgpuconfig>\n",
};

/* The table with the fragments of skip (a bit per fragment) left out. */
static void table_without(unsigned int skip, char *buf, size_t len)
{
	size_t off = 0;

	buf[0] = '\0';
	for (unsigned int k = 0; k < F_COUNT; k++)
		if (!(skip & (1u << k)))
			off += (size_t)snprintf(buf + off, len - off, "%s", frag[k]);
}

#define BIT(f) (1u << (f))
#define AMPERE 0x2206u    /* RTX 3080, 10 GiB (20 GiB modded) */
#define ADA 0x2783u       /* RTX 4070, 12 GiB */
#define BLACKWELL 0x2d04u /* RTX 5060 Ti, 16 GiB or 8 GiB */
#define PGPU_FMT PGPU("%s", "%s")

static void card_of(struct gs_card *c, unsigned int device, const char *pf, unsigned int mib)
{
	memset(c, 0, sizeof(*c));
	gs_addr_parse(pf, &c->pf);
	c->present = 1;
	c->device = device;
	c->entry = gs_device_lookup(device);
	c->fb_total_mib = mib;
}

static char xml[16384], want[16384], why[1024];

/* One copy of an identity section in the expected table: NVIDIA's section at open (an F_*_OPEN fragment) with subsystemId sub, without the entries drop. */
struct copy {
	unsigned int open;
	const char *sub;
	unsigned int drop;
};

/* NVIDIA's table with each identity section that copies name replaced by those copies, in their order. */
static void table_with(const struct copy *copies, unsigned int n, char *buf, size_t len)
{
	size_t off = 0;

	buf[0] = '\0';
	for (unsigned int k = 0; k < F_COUNT; k++) {
		int replaced = 0;

		for (unsigned int c = 0; c < n; c++) {
			if (copies[c].open != k)
				continue;
			replaced = 1;
			off += (size_t)snprintf(buf + off, len - off, PGPU_FMT, k == F_AMPERE_OPEN ? "0x2230" : k == F_ADA_OPEN ? "0x26B1" : "0x2BB5",
						copies[c].sub);
			for (unsigned int e = k + 1; strcmp(frag[e], "  </pgpu>\n") != 0; e++)
				if (!(copies[c].drop & BIT(e)))
					off += (size_t)snprintf(buf + off, len - off, "%s", frag[e]);
			off += (size_t)snprintf(buf + off, len - off, "  </pgpu>\n");
		}
		if (replaced) {
			while (strcmp(frag[k], "  </pgpu>\n") != 0)
				k++;
			continue;
		}
		off += (size_t)snprintf(buf + off, len - off, "%s", frag[k]);
	}
}

/* The table for the cards, compared with NVIDIA's whose identity sections are the copies; the record is left in out. */
static int filter_is(const struct gs_card *cards, unsigned int n, const struct copy *copies, unsigned int ncopies, struct gs_tt_result *out)
{
	table_without(0, xml, sizeof(xml));
	table_with(copies, ncopies, want, sizeof(want));
	return gs_type_table_filter(xml, strlen(xml), cards, n, out, why, sizeof(why)) == 0 && out->len == strlen(want) &&
	       memcmp(out->xml, want, out->len) == 0;
}

/*
 * Detects: a kept entry changed, reordered or renumbered (the daemon refuses an entry whose bytes differ, status 0x25), an oversized
 * entry offered, a type definition dropped, a section of a GPU that is not selected touched, a section key that is not the card's
 * memory (0x1000 + GiB), NVIDIA's section left beside the copy, and a table made when the GPU's memory is not known or NVIDIA's file
 * has no section for it (fail loud: refused, nothing written).
 */
static void test_filter_one_card(void)
{
	struct gs_card c;
	struct gs_tt_result r;

	/* The 16 GiB Blackwell (memory.total 16303 MiB): its section is 0x1010 (16 GiB); only DC-48Q goes, DC-16Q holds in 16 GiB. */
	card_of(&c, BLACKWELL, "0000:04:00.0", 16303);
	CHECK(gs_presented_subsystem(16303) == 0x1010 && gs_presented_subsystem(12282) == 0x100C && gs_presented_subsystem(0) == 0,
	      "the presented subsystem is 0x1000 + the memory rounded up to whole GiB: %x", gs_presented_subsystem(16303));
	CHECK(filter_is(&c, 1, (const struct copy[]){ { F_BW_OPEN, "0x1010", BIT(F_1543) } }, 1, &r),
	      "NVIDIA's section becomes the card's: subsystemId 0x1010, byte for byte without the DC-48Q entry: %s", r.xml ? r.xml : "(none)");
	CHECK(contains(r.xml, frag[F_1519]) && contains(r.xml, frag[F_1525]) && contains(r.xml, frag[F_1530]),
	      "each kept entry is NVIDIA's byte for byte, signature included");
	CHECK(!contains(r.xml, "vgpuId=\"1543\"") && !contains(r.xml, "subsystemId=\"0x204E\"/>\n    <supportedVgpu"),
	      "the oversized entry is not offered, and NVIDIA's own section is gone");
	CHECK(contains(r.xml, frag[F_TYPES]), "every <vgpuType> definition stays, also the dropped entry's and every kept entry's");
	CHECK(contains(r.xml, frag[F_ADA_OPEN]) && contains(r.xml, frag[F_950]) && contains(r.xml, frag[F_525]),
	      "the Ada and Ampere sections (no such GPU selected) are unchanged, their 24 GiB type included");
	CHECK(r.nsec == 1 && r.sec[0].found && r.sec[0].kept == 3 && r.sec[0].dropped == 1 && r.sec[0].limit_mib == 16303 &&
	      r.sec[0].subsystem == 0x1010 && r.sec[0].source == 0x204E,
	      "one section, 3 kept and 1 dropped: %u %u %u", r.nsec, r.sec[0].kept, r.sec[0].dropped);
	CHECK(contains(r.record, "section 0x2BB5/0x1010 limit 16303 by 0000:04:00.0 kept 3 dropped 1\n") &&
	      contains(r.record, "card 0000:04:00.0 0x2BB5/0x1010 memory 16303 kept 3 dropped 1 limit 16303 by 0000:04:00.0\n") &&
	      contains(r.record, "drop 0x2BB5/0x1010 1543 49152 MiB: NVIDIA RTX Pro 6000 Blackwell DC-48Q\n"),
	      "the record says what was left out and why: %s", r.record);
	gs_type_table_free(&r);

	/* The memory is not known: refused, naming the GPU, and no table. */
	card_of(&c, BLACKWELL, "0000:04:00.0", 0);
	CHECK(gs_type_table_filter(xml, strlen(xml), &c, 1, &r, why, sizeof(why)) == -2 && !r.xml &&
	      strcmp(why, "the memory of 0000:04:00.0 cannot be read") == 0, "unknown memory is refused, never NVIDIA's section: %s", why);

	/* NVIDIA's file has no section of the GPU's identity: refused, naming it. */
	card_of(&c, BLACKWELL, "0000:04:00.0", 16303);
	table_without(BIT(F_BW_OPEN) | BIT(F_1519) | BIT(F_1525) | BIT(F_1530) | BIT(F_1543) | BIT(F_BW_CLOSE), want, sizeof(want));
	CHECK(gs_type_table_filter(want, strlen(want), &c, 1, &r, why, sizeof(why)) == -2 && !r.xml &&
	      contains(why, "it has no section 0x2BB5/0x204E, the identity 0000:04:00.0 presents"), "no section: refused: %s", why);

	/* An unclosed entry: nothing is written. */
	{
		static const char bad[] = PGPU("0x2BB5", "0x204E") "    <supportedVgpu vgpuId=\"1519\">\n  </pgpu>\n";

		CHECK(gs_type_table_filter(bad, strlen(bad), &c, 1, &r, why, sizeof(why)) == -1 && !r.xml, "an unclosed <supportedVgpu> is refused, not cut");
	}
}

/* The <maxVgpus> of entry id in the section device/subsystem of text; -1 when absent. */
static int count_at(const char *text, const char *section, unsigned int id)
{
	char tag[48];
	const char *s = text ? strstr(text, section) : NULL, *end, *e;

	snprintf(tag, sizeof(tag), "vgpuId=\"%u\">", id);
	if (!s || !(end = strstr(s, "</pgpu>")) || !(e = strstr(s, tag)) || e > end || !(e = strstr(e, "<maxVgpus>")))
		return -1;
	return atoi(e + strlen("<maxVgpus>"));
}

/*
 * One section per card memory class (D171). Detects: cards of one generation sharing one section when their memory differs (the
 * smaller one offered types it cannot hold, or the larger one held back), identical cards given a section each, a section's counts
 * taken from another card, and one minimum across generations.
 */
static void test_filter_sections(void)
{
	struct gs_card c[2];
	struct gs_tt_result r;

	/* A modded pair of one generation, 20 GB and 10 GB (RTX 3080): a section each. */
	card_of(&c[0], AMPERE, "0000:03:00.0", 20480);
	card_of(&c[1], AMPERE, "0000:04:00.0", 10240);
	CHECK(filter_is(c, 2, (const struct copy[]){ { F_AMPERE_OPEN, "0x1014", 0 }, { F_AMPERE_OPEN, "0x100A", 0 } }, 2, &r) && r.nsec == 2,
	      "20 GB and 10 GB: two sections, 0x1014 and 0x100A, in the cards' order: %s", r.xml ? r.xml : "(none)");
	CHECK(contains(r.record, "card 0000:03:00.0 0x2230/0x1014 memory 20480 kept 1 dropped 0 limit 20480 by 0000:03:00.0\n") &&
	      contains(r.record, "card 0000:04:00.0 0x2230/0x100A memory 10240 kept 1 dropped 0 limit 10240 by 0000:04:00.0\n"),
	      "each card names its own section and memory: %s", r.record);
	gs_type_table_free(&r);

	/* Two Blackwell GPUs, 16 GiB and 8 GiB: each loses only what it cannot hold. The other order gives the other order of sections. */
	card_of(&c[0], BLACKWELL, "0000:04:00.0", 16303);
	card_of(&c[1], BLACKWELL, "0000:05:00.0", 8151);
	CHECK(filter_is(c, 2, (const struct copy[]){ { F_BW_OPEN, "0x1010", BIT(F_1543) }, { F_BW_OPEN, "0x1008", BIT(F_1530) | BIT(F_1543) } }, 2,
			&r), "16 GiB and 8 GiB: a section each, each trimmed by its own memory: %s", r.record);
	{
		char *a = NULL, *b = NULL;
		size_t na = 0, nb = 0;

		/* Each section scaled to its own memory, as activation scales them (DC-3Q: 16 GiB / 3 = 5, 8 GiB / 3 = 2). */
		CHECK(gs_type_table_derive_counts(r.xml, r.len, 0x2BB5, 0x1010, 16303, gs_card_mem_mib(16303), "0000:04:00.0", &a, &na, why,
						  sizeof(why)) == 0 &&
		      gs_type_table_derive_counts(a, na, 0x2BB5, 0x1008, 8151, gs_card_mem_mib(8151), "0000:05:00.0", &b, &nb, why, sizeof(why)) == 0,
		      "both sections scale: %s", why);
		CHECK(count_at(b, "subsystemId=\"0x1010\"", 1519) == 5 && count_at(b, "subsystemId=\"0x1010\"", 1530) == 1 &&
		      count_at(b, "subsystemId=\"0x1008\"", 1519) == 2 && count_at(b, "subsystemId=\"0x1008\"", 1525) == 1,
		      "own counts: DC-3Q 5 on the 16 GB card and 2 on the 8 GB card: %d %d", count_at(b, "subsystemId=\"0x1010\"", 1519),
		      count_at(b, "subsystemId=\"0x1008\"", 1519));
		free(a);
		free(b);
	}
	gs_type_table_free(&r);
	card_of(&c[0], BLACKWELL, "0000:05:00.0", 8151);
	card_of(&c[1], BLACKWELL, "0000:04:00.0", 16303);
	CHECK(filter_is(c, 2, (const struct copy[]){ { F_BW_OPEN, "0x1008", BIT(F_1530) | BIT(F_1543) }, { F_BW_OPEN, "0x1010", BIT(F_1543) } }, 2,
			&r), "the sections follow the cards' order: %s", r.record);
	gs_type_table_free(&r);

	/* An identical pair: one section, both cards on it. */
	card_of(&c[0], BLACKWELL, "0000:04:00.0", 16303);
	card_of(&c[1], BLACKWELL, "0000:05:00.0", 16303);
	CHECK(filter_is(c, 2, (const struct copy[]){ { F_BW_OPEN, "0x1010", BIT(F_1543) } }, 1, &r) && r.nsec == 1 &&
	      contains(r.record, "card 0000:05:00.0 0x2BB5/0x1010 memory 16303 kept 3 dropped 1 limit 16303 by 0000:04:00.0\n"),
	      "identical cards share one section: %s", r.record);
	gs_type_table_free(&r);

	/* One of them with no known memory: refused, never NVIDIA's section. */
	card_of(&c[1], BLACKWELL, "0000:05:00.0", 0);
	CHECK(gs_type_table_filter(xml, strlen(xml), c, 2, &r, why, sizeof(why)) == -2 && !r.xml &&
	      contains(why, "the memory of 0000:05:00.0 cannot be read"), "a GPU of unknown memory is refused: %s", why);

	/* A 12 GiB Ada and a 16 GiB Blackwell: each section by its own GPU. Ada loses 24Q only; Blackwell keeps DC-16Q (16 GiB > 12 GiB). */
	card_of(&c[0], ADA, "0000:03:00.0", 12282);
	card_of(&c[1], BLACKWELL, "0000:04:00.0", 16303);
	CHECK(filter_is(c, 2, (const struct copy[]){ { F_ADA_OPEN, "0x100C", BIT(F_950) }, { F_BW_OPEN, "0x1010", BIT(F_1543) } }, 2, &r) &&
	      r.nsec == 2 && contains(r.xml, frag[F_1530]) && contains(r.xml, frag[F_946]) && contains(r.xml, frag[F_AMPERE_OPEN]),
	      "each section is trimmed by its own GPU, never by one minimum across generations: %s", r.record);
	CHECK(contains(r.record, "section 0x26B1/0x100C limit 12282 by 0000:03:00.0 kept 2 dropped 1\n") &&
	      contains(r.record, "section 0x2BB5/0x1010 limit 16303 by 0000:04:00.0 kept 3 dropped 1\n"), "two sections in the record: %s", r.record);
	gs_type_table_free(&r);
}

/* Detects: the filtered table and the package disagreeing on what fits (two rules): every kept type is one the package offers, and no dropped one. */
static void test_one_fit_rule(void)
{
	static const struct {
		unsigned int id, mib;
	} bw[] = { { 1519, 3072 }, { 1525, 8192 }, { 1530, 16384 }, { 1543, 49152 } };
	struct gs_card c;
	struct gs_tt_result r;

	card_of(&c, BLACKWELL, "0000:04:00.0", 16303);
	table_without(0, xml, sizeof(xml));
	CHECK(gs_type_table_filter(xml, strlen(xml), &c, 1, &r, why, sizeof(why)) == 0, "the filter runs");
	for (size_t i = 0; i < sizeof(bw) / sizeof(bw[0]); i++) {
		char tag[48];

		snprintf(tag, sizeof(tag), "vgpuId=\"%u\"", bw[i].id);
		CHECK(!!contains(r.xml, tag) == gs_card_fits_mib(&c, bw[i].mib), "type %u: the table and gs_card_fits_mib() agree", bw[i].id);
	}
	gs_type_table_free(&r);
}

/* A host with the table in it: one Blackwell card, NVIDIA's xml at root/vgpuConfig.xml, memory.total from nvidia-smi. */
static const struct fx_fn gpu_bw[] = {
	{ "0000:03:00.0", "2d04", "030000", "nvidia" },
	{ "0000:03:00.1", "22eb", "040300", "snd_hda_intel" },
	{ NULL, NULL, NULL, NULL },
};

static char tt_record[GS_PATH_MAX];
static struct gs_build_src tt_src = { .record = tt_record };

/* tt_record: the build record of the simulated host's installed build, carrying the entry-acceptance row (as every filtered build does). */
static void row_installed(void)
{
	build_for(&tt_src, sim.state, 0);
	gs_copy(tt_record, sizeof(tt_record), tt_src.record);
	tt_src.record = tt_record;
	writef(tt_record, "kernel=6.8.0\nmodule_build_id=deadbeef01020304\ndisplay=0\nhost_cuda=0\n"
			  "type_table_rows=" GS_TYPE_TABLE_ACCEPT_ROW "\n");
}

/* gs_type_table_apply() as activation calls it, with the build record tt_record. */
static int apply_host_built(void)
{
	struct gs_host h = sim_host();
	char p[GS_PATH_MAX];

	h.build = &tt_src;
	gs_pathf(p, sizeof(p), "%s/vgpuConfig.xml", sim.root);
	return gs_type_table_apply(&h, &act_cfg, p, 0, 0);
}

/* The same for an installed build that carries the row. */
static int apply_host(void)
{
	row_installed();
	return apply_host_built();
}

/*
 * Detects: a filtered table without the environment file, an uninstall that leaves the table or the setting, and a change not
 * said to wait for the boot.
 */
static void test_apply_and_remove(void)
{
	char root[GS_PATH_MAX], p[GS_PATH_MAX], *out, *env;

	act_host("tt-apply", &topo_default, gpu_bw, 0, "0/4", root, sizeof(root));
	table_without(0, xml, sizeof(xml));
	sim_writef("vgpuConfig.xml", xml);
	sim_writef("nvidia-smi.out", "00000000:03:00.0, 16303\n");
	CHECK(run_host(apply_host, &out) == 0 && contains(out, "vGPU type table: wrote ") &&
	      contains(out, "Blackwell GPUs with 16 GiB (subsystem 0x1010 for nvidia-vgpud): 1 of 4 types left out, larger than the 16384 MiB of "
			    "0000:03:00.0") &&
	      contains(out, "It takes effect at the next boot"), "filtered: the table is written and the boot named: %s", out);
	free(out);
	env = sim_text("state/" GS_TYPE_TABLE_ENV_NAME);
	gs_pathf(p, sizeof(p), "NV_VGPU_CFG_FILE=%s/" GS_TYPE_TABLE_NAME "\nGEFORCE_SRIOV_SUBSYSTEM_0000_03_00_0=0x1010\n", sim.state);
	CHECK(env && strcmp(env, p) == 0, "the environment file points nvidia-vgpud at the table and names the subsystem the hook presents: %s",
	      env ? env : "(missing)");
	free(env);
	CHECK(sim_exists("state/" GS_TYPE_TABLE_NAME) && sim_exists("state/" GS_TYPE_TABLE_RECORD_NAME), "the table and its record are written");
	/* Again with nothing changed: the table is not announced again. */
	CHECK(run_host(apply_host, &out) == 0 && !contains(out, "vGPU type table: wrote") && !contains(out, "count scaled"),
	      "an unchanged table is not announced again: %s", out);
	free(out);

	/* No GPU selected: no variable either. */
	CHECK(run_host(apply_host, &out) == 0 && sim_exists("state/" GS_TYPE_TABLE_ENV_NAME), "filtered again: %s", out);
	free(out);
	act_cfg.nbdfs = 0;
	CHECK(run_host(apply_host, &out) == 0 && !sim_exists("state/" GS_TYPE_TABLE_ENV_NAME), "no GPU selected: no variable: %s", out);
	free(out);
	act_cfg.nbdfs = 1;

	/* uninstall: the table, its record and the environment file go with the install's other records. */
	CHECK(run_host(apply_host, &out) == 0 && sim_exists("state/" GS_TYPE_TABLE_ENV_NAME), "filtered for the uninstall: %s", out);
	free(out);
	gs_pathf(p, sizeof(p), "%s/installed-files", sim.state);
	writef(p, "%s", "");
	{
		char mp[GS_PATH_MAX];

		gs_pathf(mp, sizeof(mp), "%s/modprobe.d", root);
		gs_mkdir_p(mp, 0755);
		fflush(stdout);
		CHECK(gs_uninstall_files(p, mp, NULL) == GS_EXIT_OK && !sim_exists("state/" GS_TYPE_TABLE_ENV_NAME) &&
		      !sim_exists("state/" GS_TYPE_TABLE_NAME) && !sim_exists("state/" GS_TYPE_TABLE_RECORD_NAME),
		      "uninstall removes the table, its record and the setting");
	}
}

/*
 * Detects: activation that never writes the table before nvidia-vgpud starts, a dry run that does not name the step, and an
 * activation that goes on to nvidia-vgpud (which would read NVIDIA's counts) when the table cannot be generated.
 */
static void test_activation(void)
{
	char root[GS_PATH_MAX], p[GS_PATH_MAX], *out;

	act_host("tt-activate", &topo_default, gpu_bw, 0, "0/4", root, sizeof(root));
	set_vf_bars(root, &topo_default, "0000:03:00.0", 1);
	table_without(0, xml, sizeof(xml));
	sim_writef("vgpuConfig.xml", xml);
	sim_writef("nvidia-smi.out", "00000000:03:00.0, 16303\n");
	row_installed();
	gs_pathf(p, sizeof(p), "%s/vgpuConfig.xml", root);
	act_opts.vgpu_config = p;
	act_opts.build = &tt_src;
	act_opts.dry_run = 1;
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK && contains(out, "  write the vGPU type table nvidia-vgpud reads") &&
	      contains(out, "stop here when it cannot be generated") && !sim_exists("state/" GS_TYPE_TABLE_NAME),
	      "the dry run names the step and writes nothing: %s", out);
	free(out);
	act_opts.dry_run = 0;
	run_host(activate_host, &out);
	CHECK(sim_exists("state/" GS_TYPE_TABLE_ENV_NAME) && contains(out, "Blackwell GPUs with 16 GiB (subsystem 0x1010 for nvidia-vgpud): 1 of 4 types left out"),
	      "activation writes the table before nvidia-vgpud's restart: %s", out);
	CHECK(contains(out, "It takes effect at the next boot"), "NVIDIA's module was loaded before this run: the change waits for the boot: %s", out);
	free(out);

	/* The GPU's memory cannot be read: activation stops before nvidia-vgpud, no table stays, and the cause is said and kept. */
	act_host("tt-activate-stop", &topo_default, gpu_bw, 0, "0/4", root, sizeof(root));
	set_vf_bars(root, &topo_default, "0000:03:00.0", 1);
	sim_writef("vgpuConfig.xml", xml);
	row_installed();
	gs_pathf(p, sizeof(p), "%s/vgpuConfig.xml", root);
	act_opts.vgpu_config = p;
	act_opts.build = &tt_src;
	sim_writef("state/" GS_TYPE_TABLE_NAME, "an old table\n");
	sim_writef("state/" GS_TYPE_TABLE_ENV_NAME, "NV_VGPU_CFG_FILE=old\n");
	sim_writef("nvidia-smi.out", "00000000:04:00.0, 16303\n");
	CHECK(run_host(activate_host, &out) == GS_EXIT_FAIL &&
	      contains(out, "geforce-sriov: the vGPU type table cannot be generated, so none is written and nvidia-vgpud will not start until it is: "
			    "the memory of 0000:03:00.0 cannot be read") && contains(out, "then run: sudo geforce-sriov activate"),
	      "unreadable memory stops activation, loud: %s", out);
	free(out);
	{
		char *log = sim_text("sim.log");

		CHECK(!log || !contains(log, "nvidia-vgpud"), "nvidia-vgpud is not restarted: %s", log ? log : "");
		free(log);
	}
	CHECK(!sim_exists("state/" GS_TYPE_TABLE_ENV_NAME) && !sim_exists("state/" GS_TYPE_TABLE_NAME),
	      "no table and no NV_VGPU_CFG_FILE stay, the old table neither");
	{
		char cause[1024];

		CHECK(gs_type_table_refused(sim.state, cause, sizeof(cause)) && contains(cause, "the memory of 0000:03:00.0 cannot be read"),
		      "the record keeps the cause: %s", cause);
	}
	check_cfg = act_cfg;
	memset(&check_opts, 0, sizeof(check_opts));
	CHECK(run_host(daemon_host, &out) == GS_EXIT_REFUSED &&
	      contains(out, "geforce-sriov: not ready: the vGPU type table could not be generated: the memory of 0000:03:00.0 cannot be read"),
	      "check --daemon-ready keeps nvidia-vgpud from starting with NVIDIA's counts: %s", out);
	free(out);
	sim_writef("nvidia-smi.out", "00000000:03:00.0, 16303\n");
	act_opts.vgpu_config = NULL;
	act_opts.build = NULL;
}

static struct gs_config status_cfg;

static int status_host(void)
{
	gs_type_table_status(&status_cfg, sim.state, sim.run, sim.proc);
	return 0;
}

/* status's lines for c, from a child on the simulated host. */
static char *status_text(const struct gs_config *c)
{
	char *out = NULL;

	status_cfg = *c;
	run_host(status_host, &out);
	return out;
}

/* Detects: status that calls a generated table in use when the driver registered another one, or the other way round. */
static void test_status(void)
{
	struct gs_host h;
	struct gs_config c;
	char root[GS_PATH_MAX], *out;

	act_host("tt-status", &topo_default, gpu_bw, 0, "0/4", root, sizeof(root));
	table_without(0, xml, sizeof(xml));
	sim_writef("vgpuConfig.xml", xml);
	sim_writef("nvidia-smi.out", "00000000:03:00.0, 16303\n");
	CHECK(run_host(apply_host, &out) == 0, "the table is written: %s", out);
	free(out);
	h = sim_host();
	c = act_cfg;
	/* nvidia-vgpud's first start after the module load read this table. */
	gs_type_table_mark_boot(&h);
	{
		char *text = status_text(&c);

		CHECK(contains(text, "vGPU type table: filtered, in use: NVIDIA's driver registered it at this boot") && !contains(text, "type_table=") &&
		      contains(text, "  0000:03:00.0: section 0x2BB5/0x1010, 1 of 4 vGPU types left out, larger than its 16384 MiB"), "in use: %s", text);
		free(text);
	}
	/* The table changes after the boot (a smaller memory read): generated, waiting for the boot. */
	sim_writef("nvidia-smi.out", "00000000:03:00.0, 8151\n");
	CHECK(run_host(apply_host, &out) == 0, "the table changes: %s", out);
	free(out);
	{
		char *text = status_text(&c);

		CHECK(contains(text, "generated, takes effect at the next boot") && contains(text, "with no VFs and no VMs"),
		      "a table newer than the boot's: %s", text);
		free(text);
	}
	/* No run record (the module was loaded outside activation): the time of the table against the boot. */
	sim_remove("run/" GS_TYPE_TABLE_BOOT_NAME);
	sim_writef("proc/stat", "cpu  1 2 3\nbtime 1\n");
	{
		char *text = status_text(&c);

		CHECK(contains(text, "written after this boot started: it takes effect at the next boot"), "no run record: %s", text);
		free(text);
	}
	/* A table that cannot be generated (NVIDIA's file has no section of the GPU): status names the cause and its fix. */
	table_without(BIT(F_BW_OPEN) | BIT(F_1519) | BIT(F_1525) | BIT(F_1530) | BIT(F_1543) | BIT(F_BW_CLOSE), want, sizeof(want));
	sim_writef("vgpuConfig.xml", want);
	CHECK(run_host(apply_host, &out) != 0 && contains(out, "it has no section 0x2BB5/0x204E, the identity 0000:03:00.0 presents") &&
	      contains(out, "sudo geforce-sriov setup") && !sim_exists("state/" GS_TYPE_TABLE_NAME), "no section: refused, no table: %s", out);
	free(out);
	{
		char *text = status_text(&c);

		CHECK(contains(text, "vGPU type table: NOT GENERATED, so nvidia-vgpud does not start: ") &&
		      contains(text, "it has no section 0x2BB5/0x204E") && contains(text, "sudo geforce-sriov setup"), "refused: %s", text);
		free(text);
	}
	sim_writef("vgpuConfig.xml", xml);
}

/*
 * D174: the type-table mode is gone. type_table in the config is an unknown key and --type-table an unknown option. Detects the
 * removed mode coming back as a switch that hands nvidia-vgpud NVIDIA's own counts.
 */
static void test_option(void)
{
	struct gs_config c;
	struct gs_install_opts o;
	char text[16384], err[256];
	char *argv[] = { "setup", "--type-table=nvidia", NULL };
	char *split[] = { "setup", "--type-table", "nvidia", NULL };

	gs_config_defaults(&c);
	CHECK(gs_config_render(&c, text, sizeof(text)) > 0 && !contains(text, "type_table"), "the rendered config has no type_table line: %s", text);
	CHECK(gs_config_parse("type_table=nvidia\n", 18, &c, err, sizeof(err)) < 0 && strcmp(err, "line 1: unknown key 'type_table'") == 0,
	      "type_table=nvidia is an unknown key: %s", err);
	CHECK(gs_config_parse("type_table=filtered\n", 20, &c, err, sizeof(err)) < 0 && strcmp(err, "line 1: unknown key 'type_table'") == 0,
	      "type_table=filtered is an unknown key too: %s", err);
	CHECK(gs_install_opts_parse(2, argv, 1, GS_OPTS_SETUP, &o, NULL) != 0, "--type-table=nvidia is an unknown option");
	CHECK(gs_install_opts_parse(3, split, 1, GS_OPTS_SETUP, &o, NULL) != 0, "--type-table nvidia is an unknown option");
}

/* The <maxVgpus> of entry id in text; -1 when the entry is absent. */
static int count_in(const char *text, unsigned int id)
{
	char tag[48];
	const char *e;

	snprintf(tag, sizeof(tag), "vgpuId=\"%u\">", id);
	if (!text || !(e = strstr(text, tag)) || !(e = strstr(e, "<maxVgpus>")))
		return -1;
	return atoi(e + strlen("<maxVgpus>"));
}

/* The table with a DC-12Q (1528, 12 GiB, stock count 4) between DC-8Q and DC-16Q, as in NVIDIA's publication order. */
static void table_with_12q(char *buf, size_t len)
{
	char *at;

	table_without(0, buf, len);
	at = strstr(buf, frag[F_1530]);
	memmove(at + strlen(ENTRY(1528, 4, "b1528")), at, strlen(at) + 1);
	memcpy(at, ENTRY(1528, 4, "b1528"), strlen(ENTRY(1528, 4, "b1528")));
	at = strstr(buf, "  <pgpu");
	{
		static const char t12[] = TYPE(1528, "NVIDIA RTX Pro 6000 Blackwell DC-12Q", "0x2BB5", "0x2194", "0x300000000", "0x2E0000000");

		memmove(at + strlen(t12), at, strlen(at) + 1);
		memcpy(at, t12, strlen(t12));
	}
}

/*
 * The scaled counts (D158/D160): the card as sold (memory.total rounded up to whole GiB, gs_card_mem_mib()) divided by the larger of
 * the profile and framebuffer + fbReservation + gspHeapSize. Detects: a count from another number, an entry of count 0 or larger
 * than the usable memory kept, another section touched, a largest kept type whose count is not 1 (the anchor) not refused,
 * NVIDIA's own publication order (a count 1 after the largest type) refused, and a lower count than the lab measured.
 */
static void test_derive_counts(void)
{
	char *out = NULL;
	size_t n = 0;

	table_with_12q(xml, sizeof(xml));
	/* The 16 GiB Blackwell (memory.total 16311, the card 16384, usable 15000): 3Q 5, 8Q 2, 12Q 1; 16Q is larger than usable, 48Q holds 0. */
	CHECK(gs_type_table_derive_counts(xml, strlen(xml), 0x2bb5, 0x204e, 16311, 15000, "0000:04:00.0", &out, &n, why, sizeof(why)) == 0 &&
	      out && strlen(out) == n, "Blackwell: derived: %s", why);
	CHECK(count_in(out, 1519) == 5 && count_in(out, 1525) == 2 && count_in(out, 1528) == 1 && count_in(out, 1530) == -1 &&
	      count_in(out, 1543) == -1, "Blackwell: the card (16311 MiB up to 16384) / profile, 8Q 2, the largest kept type at 1, the others out");
	CHECK(count_in(out, 1525) >= 2 && count_in(out, 1519) >= 5, "lab no-regression: Blackwell 8Q >= 2 and 3Q >= 5");
	CHECK(out && contains(out, "vgpuId=\"1528\">\n      <maxVgpus>1</maxVgpus>\n      <digest type=\"signature\">b1528</digest>") &&
	      contains(out, frag[F_ADA_OPEN]) && contains(out, frag[F_950]) && contains(out, frag[F_525]),
	      "only the count values change, and the other sections stay NVIDIA's");
	CHECK(gs_card_mem_mib(16311) == 16384 && gs_card_mem_mib(16311) / 8192 == 2 && gs_card_mem_mib(12282) == 12288,
	      "the card size rounds memory.total up to whole GiB: 16311 MiB is 16384, which holds 2 of 8192");
	free(out);

	/* The 12 GiB Ada (memory.total 12282, the card 12288, usable 11264): 2Q 6, 8Q 1, 24Q holds 0. The same rule as on Blackwell. */
	CHECK(gs_type_table_derive_counts(xml, strlen(xml), 0x26b1, 0x0, 12282, 11264, "0000:03:00.0", &out, &n, why, sizeof(why)) == 0,
	      "Ada: derived: %s", why);
	CHECK(count_in(out, 942) == 6 && count_in(out, 946) == 1 && count_in(out, 950) == -1, "Ada: 2Q 6, 8Q 1, 24Q out");
	CHECK(count_in(out, 942) >= 4, "lab no-regression: Ada 2Q >= 4");
	CHECK(count_in(out, 1519) == 32 && count_in(out, 1543) == 2, "the Blackwell section is not touched");
	free(out);

	/* NVIDIA's publication order: its series follow one another, so a count 1 may follow the largest kept type. Not refused. */
	{
		static const char order[] = TYPE(1525, "DC-8Q", "0x2BB5", "0x2191", "0x200000000", "0x1F0000000")
			TYPE(1528, "DC-12Q", "0x2BB5", "0x2194", "0x300000000", "0x2E0000000")
			PGPU("0x2BB5", "0x204E") ENTRY(1528, 4, "b1528") ENTRY(1525, 6, "b1525") "  </pgpu>\n";

		CHECK(gs_type_table_derive_counts(order, strlen(order), 0x2bb5, 0x204e, 12288, 12288, "0000:04:00.0", &out, &n, why, sizeof(why)) == 0 &&
		      count_in(out, 1528) == 1 && count_in(out, 1525) == 1, "a count 1 after the largest kept type is NVIDIA's order, not a fault: %s", why);
		free(out);
	}
	/* The anchor: the largest type the card holds must get 1. A section without a type above half the card is refused, named. */
	{
		static const char gap[] = TYPE(1519, "DC-3Q", "0x2BB5", "0x218B", "0xc0000000", "0xB8000000")
			TYPE(1543, "DC-48Q", "0x2BB5", "0x21A3", "0xC00000000", "0xBE0000000")
			PGPU("0x2BB5", "0x204E") ENTRY(1519, 32, "b1519") ENTRY(1543, 2, "b1543") "  </pgpu>\n";

		CHECK(gs_type_table_derive_counts(gap, strlen(gap), 0x2bb5, 0x204e, 16303, 16384, "0000:04:00.0", &out, &n, why, sizeof(why)) == -2 &&
		      !out && strcmp(why, "0000:04:00.0: the largest type of section 0x2BB5/0x204E that fits its 16384 MiB, type 1519 (3072 MiB), "
					  "gets count 5, not 1") == 0, "a largest kept type above count 1 is refused: %s", why);
	}

	/* The package's own call: usable is the card size (the one fit rule). 16 GiB Blackwell: 3Q 5, 8Q 2, 12Q 1, 16Q 1, 48Q out. */
	table_with_12q(xml, sizeof(xml));
	CHECK(gs_type_table_derive_counts(xml, strlen(xml), 0x2bb5, 0x204e, 16303, gs_card_mem_mib(16303), "0000:04:00.0", &out, &n, why, sizeof(why)) == 0 &&
	      count_in(out, 1519) == 5 && count_in(out, 1525) == 2 && count_in(out, 1528) == 1 && count_in(out, 1530) == 1 && count_in(out, 1543) == -1,
	      "16 GiB card: DC-3Q 5, DC-8Q 2, DC-12Q 1, DC-16Q 1, DC-48Q out: %s", why);
	free(out);
	/* 12 GiB Ada with a 12Q (948) between 8Q and 24Q: 2Q 6, 8Q 1, 12Q 1, 24Q out. */
	{
		static const char t12[] = TYPE(948, "NVIDIA RTX6000-Ada-12Q", "0x26B1", "0x173F", "0x300000000", "0x2E0000000");
		char *at;

		table_without(0, xml, sizeof(xml));
		at = strstr(xml, frag[F_950]);
		memmove(at + strlen(ENTRY(948, 4, "a948")), at, strlen(at) + 1);
		memcpy(at, ENTRY(948, 4, "a948"), strlen(ENTRY(948, 4, "a948")));
		at = strstr(xml, "  <pgpu");
		memmove(at + strlen(t12), at, strlen(at) + 1);
		memcpy(at, t12, strlen(t12));
		CHECK(gs_type_table_derive_counts(xml, strlen(xml), 0x26b1, 0x0, 12282, gs_card_mem_mib(12282), "0000:03:00.0", &out, &n, why, sizeof(why)) == 0 &&
		      count_in(out, 942) == 6 && count_in(out, 946) == 1 && count_in(out, 948) == 1 && count_in(out, 950) == -1,
		      "12 GiB card: 2Q 6, 8Q 1, 12Q 1, 24Q out: %s", why);
		free(out);
	}

	/*
	 * A VM takes the larger of its profile and its framebuffer + reservation + GSP heap: a 1 GiB type (1024 + 0 + 32, or 928 + 96 +
	 * 32) takes 1056 MiB, so 7 fit on an 8 GB card and 11 on a 12 GB card, not 8 and 12. Detects the last VM of a 1 GiB type that
	 * the driver cannot place.
	 */
	{
		static const char res[] = TYPE_RES(941, "NVIDIA RTX6000-Ada-1Q", "0x26B1", "0x1736", "0x40000000", "0x40000000", "0x0")
			TYPE(939, "NVIDIA RTX6000-Ada-1B", "0x26B1", "0x1734", "0x40000000", "0x3A000000")
			TYPE(946, "NVIDIA RTX6000-Ada-8Q", "0x26B1", "0x173D", "0x200000000", "0x1E8000000")
			PGPU("0x26B1", "0x0") ENTRY(941, 32, "a941") ENTRY(939, 32, "a939") ENTRY(946, 6, "a946") "  </pgpu>\n";

		CHECK(gs_type_table_derive_counts(res, strlen(res), 0x26b1, 0x0, 8188, gs_card_mem_mib(8188), "0000:03:00.0", &out, &n, why, sizeof(why)) == 0 &&
		      count_in(out, 941) == 7 && count_in(out, 939) == 7 && count_in(out, 946) == 1,
		      "8 GB card (8188 MiB): 1Q 7, 1B 7, 8Q 1: %d %d %d %s", count_in(out, 941), count_in(out, 939), count_in(out, 946), why);
		free(out);
		CHECK(gs_type_table_derive_counts(res, strlen(res), 0x26b1, 0x0, 12282, gs_card_mem_mib(12282), "0000:03:00.0", &out, &n, why, sizeof(why)) == 0 &&
		      count_in(out, 941) == 11 && count_in(out, 939) == 11 && count_in(out, 946) == 1,
		      "12 GB card (12282 MiB): 1Q 11, 1B 11, 8Q 1: %d %d %d %s", count_in(out, 941), count_in(out, 939), count_in(out, 946), why);
		free(out);
		CHECK(gs_type_table_fit_count(res, 941, 8188) == 7 && gs_type_table_fit_count(res, 941, 12282) == 11 &&
		      gs_type_table_fit_count(res, 941, 12288) == 11 && gs_type_table_fit_count(res, 941, 16311) == 15 &&
		      gs_type_table_fit_count(res, 941, 24564) == 23 && gs_type_table_fit_count(res, 1234, 12282) == 0,
		      "1 GiB: 7 on 8188, 11 on 12282 and on exactly 12288, 15 on 16311, 23 on 24564, an unknown type 0");
	}
}

/* The entry of id in the table with its <maxVgpus> set to count, everything else as ENTRY() writes it. */
static void set_count(char *buf, unsigned int id, unsigned int stock, unsigned int count, const char *sig)
{
	char from[256], to[256], *at;

	snprintf(from, sizeof(from), "<supportedVgpu vgpuId=\"%u\">\n      <maxVgpus>%u</maxVgpus>\n      <digest type=\"signature\">%s</digest>", id, stock, sig);
	snprintf(to, sizeof(to), "<supportedVgpu vgpuId=\"%u\">\n      <maxVgpus>%u</maxVgpus>\n      <digest type=\"signature\">%s</digest>", id, count, sig);
	if ((at = strstr(buf, from))) {
		memmove(at + strlen(to), at + strlen(from), strlen(at + strlen(from)) + 1);
		memcpy(at, to, strlen(to));
	}
}

/*
 * The guard (D160): the table is written only for an installed build that records the entry-acceptance row. Detects: a table written
 * for a build that lacks the row (nvidia-vgpud then refuses every scaled entry, error 25, or with NVIDIA's counts serves VMs the build no
 * longer sizes), an old table left in place then, the rebuild not named, and a field other than <maxVgpus> changed.
 */
static void test_scaled_apply(void)
{
	char root[GS_PATH_MAX], *out, *table, *rec, *text;
	struct gs_card c;
	struct gs_tt_result r;

	act_host("tt-scaled", &topo_default, gpu_bw, 0, "0/4", root, sizeof(root));
	table_with_12q(xml, sizeof(xml));
	sim_writef("vgpuConfig.xml", xml);
	sim_writef("nvidia-smi.out", "00000000:03:00.0, 16303\n");
	card_of(&c, BLACKWELL, "0000:03:00.0", 16303);
	row_installed();
	CHECK(gs_type_table_filter(xml, strlen(xml), &c, 1, &r, why, sizeof(why)) == 0, "the drop-only table");
	CHECK(run_host(apply_host, &out) == 0 && sim_exists("state/" GS_TYPE_TABLE_NAME), "a table is in place: %s", out);
	free(out);

	/* The installed build lacks the row: refused with the rebuild named, and the table in place goes too. */
	writef(tt_record, "kernel=6.8.0\ntype_table_rows=\n");
	CHECK(run_host(apply_host_built, &out) != 0 && contains(out, "does not carry the " GS_TYPE_TABLE_ACCEPT_ROW " row") &&
	      contains(out, "Run: sudo geforce-sriov rebuild, then reboot"), "row not installed: refused: %s", out);
	free(out);
	CHECK(!sim_exists("state/" GS_TYPE_TABLE_NAME) && !sim_exists("state/" GS_TYPE_TABLE_ENV_NAME),
	      "row not installed: no table, and no NVIDIA's counts with the plugin rows retired");

	/* The installed build carries the row: each kept count is the card's, every other byte NVIDIA's. */
	writef(tt_record, "kernel=6.8.0\ntype_table_rows=" GS_TYPE_TABLE_ACCEPT_ROW "\n");
	CHECK(run_host(apply_host_built, &out) == 0 && contains(out, "each count scaled to the memory") && !contains(out, "rebuild"),
	      "row installed: %s", out);
	free(out);
	memcpy(want, r.xml, r.len);
	want[r.len] = '\0';
	set_count(want, 1519, 32, 5, "b1519");
	set_count(want, 1525, 12, 2, "b1525");
	set_count(want, 1528, 4, 1, "b1528");
	set_count(want, 1530, 6, 1, "b1530");
	table = sim_text("state/" GS_TYPE_TABLE_NAME);
	CHECK(table && strcmp(table, want) == 0 && count_in(table, 1543) == -1 && count_in(table, 942) == 24,
	      "row installed: DC-3Q 5, DC-8Q 2, DC-12Q 1, DC-16Q 1, the rest NVIDIA's bytes: %s", table ? table : "(none)");
	free(table);
	rec = sim_text("state/" GS_TYPE_TABLE_RECORD_NAME);
	CHECK(rec && contains(rec, "counts 0x2BB5/0x1010 scaled to 16384 MiB by 0000:03:00.0") && !contains(rec, "refused"),
	      "the record names the scaled section: %s", rec ? rec : "");
	free(rec);
	text = status_text(&act_cfg);
	CHECK(contains(text, "0x2BB5/0x1010: instance counts scaled to the 16384 MiB of 0000:03:00.0"), "status: %s", text);
	free(text);
	CHECK(gs_type_table_record_has_row(tt_record) && !gs_type_table_record_has_row(NULL), "the record's row is read");
	gs_type_table_free(&r);
}

/* The `check` command on the simulated host, with the build record tt_record; its exit status in check_rc. */
static int check_built, check_rc;

static int check_cmd_host(void)
{
	struct gs_host h = sim_host();

	h.build = &tt_src;
	return gs_check_command(&h, &check_cfg, &check_opts);
}

/* check's output for the config c. */
static char *check_text(const struct gs_config *c)
{
	char *out = NULL;

	check_cfg = *c;
	memset(&check_opts, 0, sizeof(check_opts));
	check_rc = run_host(check_cmd_host, &out);
	return out;
}

/*
 * check: the table activation writes now against the one on disk. Detects: a table written for another card size or another NVIDIA
 * file that check calls fine, a line without the fix, a line when nothing changed, and a table that cannot be generated (no row in
 * the build, NVIDIA's file gone, a memory not readable) or that keeps NVIDIA's counts told as anything but NOT READY with a failing
 * exit.
 */
static void test_check_table(void)
{
	char root[GS_PATH_MAX], *out, *text;

	act_host("tt-check", &topo_default, gpu_bw, 0, "0/4", root, sizeof(root));
	table_without(0, xml, sizeof(xml));
	sim_writef("vgpuConfig.xml", xml);
	sim_writef("nvidia-smi.out", "00000000:03:00.0, 16303\n");
	row_installed();
	CHECK(run_host(apply_host, &out) == 0, "the table is written: %s", out);
	free(out);
	text = check_text(&act_cfg);
	CHECK(!contains(text, "type table"), "the table activation would write now: no line: %s", text);
	free(text);

	/* Another card in the slot (its memory changed): one line with the fix. */
	sim_writef("nvidia-smi.out", "00000000:03:00.0, 8151\n");
	text = check_text(&act_cfg);
	CHECK(count_of(text, "WARNING vGPU type table: the generated table is not the one activation writes now") == 1 &&
	      contains(text, "the next boot writes it again before NVIDIA's daemon reads it"),
	      "card changed: %s", text);
	free(text);
	sim_writef("nvidia-smi.out", "00000000:03:00.0, 16303\n");

	/* NVIDIA's file changed (another host driver build): the same line. */
	table_without(BIT(F_1525), want, sizeof(want));
	sim_writef("vgpuConfig.xml", want);
	text = check_text(&act_cfg);
	CHECK(count_of(text, "WARNING vGPU type table: the generated table is not the one activation writes now") == 1 &&
	      contains(text, "sudo geforce-sriov activate writes it now"), "NVIDIA's file changed: %s", text);
	free(text);
	sim_writef("vgpuConfig.xml", xml);

	/* The installed build lacks the acceptance row: NOT READY, the rebuild named. */
	writef(tt_record, "kernel=6.8.0\ntype_table_rows=\n");
	text = check_text(&act_cfg);
	CHECK(check_rc == GS_EXIT_FAIL && contains(text, "NOT READY vGPU type table: it cannot be generated: the installed NVIDIA driver build does not "
							   "carry the " GS_TYPE_TABLE_ACCEPT_ROW " row") &&
	      contains(text, "Run: sudo geforce-sriov rebuild, then reboot"), "build without the row: %s", text);
	free(text);
	row_installed();

	/* The GPU's memory cannot be read now: NOT READY, never a table that keeps NVIDIA's section. */
	sim_writef("nvidia-smi.out", "00000000:04:00.0, 16303\n");
	text = check_text(&act_cfg);
	CHECK(check_rc == GS_EXIT_FAIL && contains(text, "NOT READY vGPU type table: it cannot be generated: the memory of 0000:03:00.0 cannot be read"),
	      "memory not readable: %s", text);
	free(text);
	sim_writef("nvidia-smi.out", "00000000:03:00.0, 16303\n");

	/* NVIDIA's file is gone: the table cannot be made again. */
	sim_remove("vgpuConfig.xml");
	text = check_text(&act_cfg);
	CHECK(check_rc == GS_EXIT_FAIL && contains(text, "NOT READY vGPU type table: it cannot be generated: NVIDIA's vgpuConfig.xml ") &&
	      contains(text, "cannot be read. Install NVIDIA's vGPU host driver: sudo geforce-sriov setup"), "file gone: %s", text);
	free(text);
	sim_writef("vgpuConfig.xml", xml);
}

static int published_host(void)
{
	struct gs_host h = sim_host();
	struct gs_build_src src = { .record = tt_record };

	if (check_built)
		h.build = &src;
	gs_type_table_published(&h, &act_cfg, stdout, "geforce-sriov: warning: ");
	return 0;
}

/* What `nvidia-smi vgpu -s -v` prints for the types ids. */
static void supported(const unsigned int *ids, unsigned int n)
{
	char text[2048];
	size_t off = 0;

	text[0] = '\0';
	for (unsigned int i = 0; i < n; i++)
		off += (size_t)snprintf(text + off, sizeof(text) - off, "GPU 00000000:03:00.0\n    vGPU Type ID                      : 0x%x\n"
					"        Name                          : type %u\n", ids[i], ids[i]);
	sim_writef("sim.supported", text);
}

/* text put into buf right before the first at. */
static void splice_before(char *buf, size_t len, const char *at, const char *text)
{
	char *p = strstr(buf, at);
	size_t n = strlen(text);

	if (!p || strlen(buf) + n >= len)
		die("splice_before");
	memmove(p + n, p, strlen(p) + 1);
	memcpy(p, text, n);
}

/*
 * Entry acceptance: the types NVIDIA's daemon published against the generated table it registered at this boot. Detects: a partial
 * refusal (a shorter list) not seen, the refused count or the card not named, the journal line not used as the cause, the build record's
 * acceptance row not named, a line for a table the daemon did not register, a line when every type is there, and a MIG-backed
 * time-sliced type (DC-1-2Q: gpuInstanceSize 1, maxInstancePerGI 12), which the daemon never publishes without MIG mode, counted as
 * missing (B1-b).
 */
static void test_published(void)
{
	static const unsigned int all[] = { 1519, 1525, 1530 }, two[] = { 1519, 1525 };
	char root[GS_PATH_MAX], *out, *text;
	struct gs_host h;

	act_host("tt-published", &topo_default, gpu_bw, 0, "0/4", root, sizeof(root));
	table_without(0, xml, sizeof(xml));
	splice_before(xml, sizeof(xml), frag[F_AMPERE_OPEN],
		      "  <vgpuType id=\"1546\" name=\"NVIDIA RTX Pro 6000 Blackwell DC-1-2Q\" class=\"Quadro\">\n"
		      "    <devId vendorId=\"0x10de\" deviceId=\"0x2BB5\" subsystemVendorId=\"0x10de\" subsystemId=\"0x2160\"/>\n"
		      "    <profileSize>0x80000000</profileSize>\n"
		      "    <framebuffer>0x78000000</framebuffer>\n"
		      "    <gpuInstanceSize>1</gpuInstanceSize>\n"
		      "    <license>QVDWS;VWS;VWSExt</license>\n"
		      "    <maxInstancePerGI>12</maxInstancePerGI>\n"
		      "  </vgpuType>\n");
	splice_before(xml, sizeof(xml), frag[F_1543], ENTRY(1546, 12, "b1546"));
	sim_writef("vgpuConfig.xml", xml);
	sim_writef("nvidia-smi.out", "00000000:03:00.0, 16303\n");
	CHECK(run_host(apply_host, &out) == 0, "the table is written: %s", out);
	free(out);
	check_built = 0;
	/* Not registered at this boot: nothing is counted. */
	supported(two, 2);
	CHECK(run_host(published_host, &out) == 0 && !contains(out, "NVIDIA's daemon"), "not registered: silent: %s", out);
	free(out);
	h = sim_host();
	gs_type_table_mark_boot(&h);

	supported(all, 3);
	CHECK(run_host(published_host, &out) == 0 && !contains(out, "NVIDIA's daemon"), "every type published: silent: %s", out);
	free(out);

	/* One entry refused (T14: error 25, the type drops out): named from the journal, with the record's row. */
	supported(two, 2);
	sim.vgpud_journal = "nvidia-vgpud[812]: error: failed to set vGPU config information: 25";
	CHECK(run_host(published_host, &out) == 0 &&
	      contains(out, "geforce-sriov: warning: NVIDIA's daemon refused 1 type entry for 0000:03:00.0: its journal of this boot logs "
			    "\"failed to set vGPU config information\", and it publishes 2 of the 3 vGPU types the generated table holds for this GPU") &&
	      contains(out, "geforce-sriov has no record of the installed driver build"), "refused, no record: %s", out);
	free(out);
	gs_pathf(tt_record, sizeof(tt_record), "%s/driver-build", sim.state);
	writef(tt_record, "kernel=6.8.0\ntype_table_rows=\n");
	check_built = 1;
	CHECK(run_host(published_host, &out) == 0 &&
	      contains(out, "does not list the type-table-accept row, which lets the daemon accept the generated entries. Run: sudo geforce-sriov rebuild"),
	      "refused, no row: %s", out);
	free(out);
	writef(tt_record, "kernel=6.8.0\ntype_table_rows=" GS_TYPE_TABLE_ACCEPT_ROW "\n");
	CHECK(run_host(published_host, &out) == 0 && contains(out, "lists the type-table-accept row. Run: sudo geforce-sriov report"),
	      "refused, with the row: %s", out);
	free(out);

	/* Fewer types and no refusal in the journal: the count, never a generic failure. No type at all is the same count. */
	sim.vgpud_journal = NULL;
	supported(two, 0);
	CHECK(run_host(published_host, &out) == 0 &&
	      contains(out, "NVIDIA's daemon publishes 0 of the 3 vGPU types the generated table holds for 0000:03:00.0; its journal of this boot "
			    "names no refused entry"), "none published: %s", out);
	free(out);

	/* check says it with its own prefix. */
	supported(two, 2);
	text = check_text(&act_cfg);
	CHECK(contains(text, "WARNING NVIDIA's daemon publishes 2 of the 3 vGPU types"), "check: %s", text);
	free(text);
	check_built = 0;
	sim_remove("sim.supported");
}

/*
 * The management-library preflight. Detects: a GPU nvidia-smi cannot read not said, the Proxmox consequence or the library path not
 * named, the plain memory line not reused, and a line when nvidia-smi reads the GPU.
 */
static void test_nvml(void)
{
	char root[GS_PATH_MAX], p[GS_PATH_MAX], *text;

	act_host("tt-nvml", &topo_default, gpu_bw, 0, "0/4", root, sizeof(root));
	sim_writef("nvidia-smi.out", "00000000:03:00.0, 16303\n");
	text = check_text(&act_cfg);
	CHECK(!contains(text, "Proxmox VM starts fail"), "nvidia-smi reads the GPU: no line: %s", text);
	free(text);

	sim_writef("sim.nvml_fail", "Failed to initialize NVML: Driver/library version mismatch\nNVML library version: 580.95\n");
	text = check_text(&act_cfg);
	CHECK(contains(text, "WARNING 0000:03:00.0: could not read the GPU's memory with nvidia-smi: Failed to initialize NVML: Driver/library "
			     "version mismatch; type sizes were not checked. Proxmox VM starts fail for the same reason") &&
	      contains(text, "libnvidia-ml.so.1, which is in none of"), "NVML fails, no library: %s", text);
	free(text);
	gs_pathf(p, sizeof(p), "%s/usr/lib/x86_64-linux-gnu", root);
	gs_mkdir_p(p, 0755);
	gs_pathf(p, sizeof(p), "%s/usr/lib/x86_64-linux-gnu/libnvidia-ml.so.1", root);
	CHECK(symlink("libnvidia-ml.so.580.95.05", p) == 0, "the library link is made");
	text = check_text(&act_cfg);
	CHECK(contains(text, "the one nvidia-smi loads (/usr/lib/x86_64-linux-gnu/libnvidia-ml.so.1, which links to libnvidia-ml.so.580.95.05)"),
	      "NVML fails, the library named: %s", text);
	free(text);
	sim_remove("sim.nvml_fail");

	sim_writef("nvidia-smi.out", "00000000:04:00.0, 16303\n");
	text = check_text(&act_cfg);
	CHECK(contains(text, "WARNING 0000:03:00.0: could not read the GPU's memory with nvidia-smi: it does not list this GPU"), "GPU not listed: %s", text);
	free(text);
}

/*
 * status provenance. Detects: a row the build record names left out, a row it does not name made up, the patch-set identity not shown,
 * a line for a record that cannot be read, and a size choice still said (each GPU has the section of its own memory, D171).
 */
static void test_provenance(void)
{
	char root[GS_PATH_MAX], rec[GS_PATH_MAX], line[1024], *out, *text;

	act_host("tt-provenance", &topo_default, gpu_bw, 0, "0/4", root, sizeof(root));
	gs_pathf(rec, sizeof(rec), "%s/driver-build", sim.state);
	writef(rec, "kernel=6.8.0\nada_placement=1\nada_slot=1\ngr_caps=1\ntype_table_rows=" GS_TYPE_TABLE_ACCEPT_ROW "\n"
		    "blackwell_vfcount=4\npatchset_sha256=5d1f\n");
	CHECK(gs_build_provenance(rec, line, sizeof(line)) == 1 &&
	      strcmp(line, "patch set 5d1f; rows the record names: ada-placement, ada-slot, blackwell-vf-count-1, blackwell-vf-count-2 (4 VFs), "
			   GS_TYPE_TABLE_ACCEPT_ROW ", plugin-gr-caps") == 0, "every recorded row by name: %s", line);
	/* An Ada build without host use: ada-slot alone. Detects ada-placement named for a build that has only the slot row. */
	writef(rec, "kernel=6.8.0\nada_placement=0\nada_slot=1\ngr_caps=1\ntype_table_rows=" GS_TYPE_TABLE_ACCEPT_ROW "\npatchset_sha256=5d1f\n");
	CHECK(gs_build_provenance(rec, line, sizeof(line)) == 1 &&
	      strcmp(line, "patch set 5d1f; rows the record names: ada-slot, " GS_TYPE_TABLE_ACCEPT_ROW ", plugin-gr-caps") == 0,
	      "an Ada build without host use: %s", line);
	/* An Ada host display build: display-idx39 after the type-table row, display_idx39=0 names nothing. Detects the row left out of
	 * status, or named for a build that does not carry it. */
	writef(rec, "kernel=6.8.0\nada_placement=1\nada_slot=1\ndisplay_idx39=1\ngr_caps=1\ntype_table_rows=" GS_TYPE_TABLE_ACCEPT_ROW
		    "\npatchset_sha256=5d1f\n");
	CHECK(gs_build_provenance(rec, line, sizeof(line)) == 1 &&
	      strcmp(line, "patch set 5d1f; rows the record names: ada-placement, ada-slot, " GS_TYPE_TABLE_ACCEPT_ROW ", display-idx39, "
			   "plugin-gr-caps") == 0, "an Ada host display build: %s", line);
	writef(rec, "kernel=6.8.0\nada_slot=1\ndisplay_idx39=0\ngr_caps=1\npatchset_sha256=5d1f\n");
	CHECK(gs_build_provenance(rec, line, sizeof(line)) == 1 &&
	      strcmp(line, "patch set 5d1f; rows the record names: ada-slot, plugin-gr-caps") == 0, "display_idx39=0: %s", line);
	/* An older record's plugin_divisor and type_table keys name no row of this release. */
	writef(rec, "kernel=6.8.0\nada_placement=0\nplugin_divisor=4\ngr_caps=0\ntype_table=nvidia\ntype_table_rows=\nblackwell_vfcount=0\n");
	CHECK(gs_build_provenance(rec, line, sizeof(line)) == 1 &&
	      strcmp(line, "patch set not recorded; rows the record names: none") == 0, "an older record: %s", line);
	CHECK(gs_build_provenance(NULL, line, sizeof(line)) == 0 && !line[0], "no record: nothing");

	table_without(0, xml, sizeof(xml));
	sim_writef("vgpuConfig.xml", xml);
	sim_writef("nvidia-smi.out", "00000000:03:00.0, 16303\n");
	CHECK(run_host(apply_host, &out) == 0, "the table is written: %s", out);
	free(out);
	text = status_text(&act_cfg);
	CHECK(!contains(text, "size choice") && !contains(text, "type_table_size"), "no size choice is said: %s", text);
	free(text);
}

/* A Blackwell card at 0000:04:00.0, beside gpu_ada at 0000:03:00.0. */
static const struct fx_fn gpu_bw04[] = {
	{ "0000:04:00.0", "2d04", "030000", "nvidia" },
	{ "0000:04:00.1", "22eb", "040300", "snd_hda_intel" },
	{ NULL, NULL, NULL, NULL },
};

/* gs_type_table_presented_check() on the simulated host: its count is the run's exit status. */
static int presented_host(void)
{
	struct gs_host h = sim_host();

	return (int)gs_type_table_presented_check(h.sys, &act_cfg, sim.state, stdout, "FAIL ");
}

/* The file of the state directory name with its first from replaced by to. */
static void state_replace(const char *name, const char *from, const char *to)
{
	char rel[GS_PATH_MAX], p[GS_PATH_MAX], *text, *at;

	snprintf(rel, sizeof(rel), "state/%s", name);
	gs_pathf(p, sizeof(p), "%s/%s", sim.state, name);
	if (!(text = sim_text(rel)) || !(at = strstr(text, from))) {
		free(text);
		return;
	}
	*at = '\0';
	writef(p, "%s%s%s", text, to, at + strlen(from));
	free(text);
}

#define ADA_12 "deviceId=\"0x26B1\" subsystemVendorId=\"0x10de\" subsystemId=\"0x100C\""
#define BW_16 "deviceId=\"0x2BB5\" subsystemVendorId=\"0x10de\" subsystemId=\"0x1010\""

/*
 * The presented subsystem (D171) on a host with a 12 GiB Ada and a 16 GiB Blackwell, the build carrying the acceptance row. Detects:
 * the environment file and the table written from different memory, a GPU whose section is not the one the hook presents it with
 * passing check or status quietly (the hardware arm's control: a section key changed), and a value the hook refuses not said.
 */
static void test_presented(void)
{
	char root[GS_PATH_MAX], *out, *env, *table, *text;

	act_host("tt-presented", &topo_default, gpu_ada, 0, "0/4", root, sizeof(root));
	make_card(root, &topo_display, gpu_bw04, 0, "0/4");
	act_cfg.nbdfs = 2;
	gs_addr_parse("0000:04:00.0", &act_cfg.bdfs[1]);
	table_without(0, xml, sizeof(xml));
	sim_writef("vgpuConfig.xml", xml);
	sim_writef("nvidia-smi.out", "00000000:03:00.0, 12282\n00000000:04:00.0, 16303\n");
	gs_pathf(tt_record, sizeof(tt_record), "%s/driver-build", sim.state);
	writef(tt_record, "kernel=6.8.0\ntype_table_rows=" GS_TYPE_TABLE_ACCEPT_ROW "\n");
	CHECK(run_host(apply_host_built, &out) == 0 && contains(out, "Ada GPUs with 12 GiB (subsystem 0x100C for nvidia-vgpud): 1 of 3 types left out") &&
	      contains(out, "Blackwell GPUs with 16 GiB (subsystem 0x1010 for nvidia-vgpud): 1 of 4 types left out"), "two sections: %s", out);
	free(out);
	env = sim_text("state/" GS_TYPE_TABLE_ENV_NAME);
	CHECK(env && contains(env, "\nGEFORCE_SRIOV_SUBSYSTEM_0000_03_00_0=0x100C\nGEFORCE_SRIOV_SUBSYSTEM_0000_04_00_0=0x1010\n"),
	      "the environment file names each GPU's subsystem, from the memory the table was made for: %s", env ? env : "(missing)");
	free(env);
	table = sim_text("state/" GS_TYPE_TABLE_NAME);
	CHECK(count_at(table, ADA_12, 942) == 6 && count_at(table, ADA_12, 946) == 1 && count_at(table, ADA_12, 950) == -1,
	      "Ada 12 GiB section: 2Q 6, 8Q 1, 24Q out");
	CHECK(count_at(table, BW_16, 1519) == 5 && count_at(table, BW_16, 1525) == 2 && count_at(table, BW_16, 1530) == 1 &&
	      count_at(table, BW_16, 1543) == -1, "Blackwell 16 GiB section: DC-3Q 5, DC-8Q 2, DC-16Q 1, DC-48Q out");
	CHECK(count_in(table, 525) == 24 && contains(table, frag[F_AMPERE_OPEN]), "the Ampere section (no such GPU) is NVIDIA's");
	free(table);
	CHECK(run_host(presented_host, &out) == 0 && !contains(out, "FAIL"), "the hook and the table agree: %s", out);
	free(out);
	text = check_text(&act_cfg);
	CHECK(!contains(text, "FAIL 0000:0"), "check: no presented-subsystem line when they agree: %s", text);
	free(text);
	text = status_text(&act_cfg);
	CHECK(contains(text, "  0000:03:00.0: section 0x26B1/0x100C, 1 of 3 vGPU types left out, larger than its 12288 MiB") &&
	      contains(text, "  0000:04:00.0: section 0x2BB5/0x1010, 1 of 4 vGPU types left out, larger than its 16384 MiB"), "status: %s", text);
	free(text);

	/* The control of the hardware arm: the Ada section's key changed so that it no longer matches what the hook presents. */
	state_replace(GS_TYPE_TABLE_NAME, "subsystemId=\"0x100C\"", "subsystemId=\"0x10FF\"");
	CHECK(run_host(presented_host, &out) == 1 &&
	      contains(out, "FAIL 0000:03:00.0: the identity hook presents it to nvidia-vgpud as 10de:26b1 subsystem 0x100C (from the environment "
			    "file), and the vGPU type table ") &&
	      contains(out, "has no section 0x26B1/0x100C, so nvidia-vgpud offers it no vGPU type; the next boot writes it again") &&
	      !contains(out, "0000:04:00.0"), "a section key that no longer matches fails, for that GPU only: %s", out);
	free(out);
	text = check_text(&act_cfg);
	CHECK(contains(text, "FAIL 0000:03:00.0: the identity hook presents it to nvidia-vgpud as 10de:26b1 subsystem 0x100C"), "check: %s", text);
	free(text);
	state_replace(GS_TYPE_TABLE_NAME, "subsystemId=\"0x10FF\"", "subsystemId=\"0x100C\"");

	/* A value the hook refuses (it skips that GPU). */
	state_replace(GS_TYPE_TABLE_ENV_NAME, "=0x1010\n", "=0x10000\n");
	CHECK(run_host(presented_host, &out) == 1 &&
	      contains(out, "FAIL 0000:04:00.0: the environment file ") && contains(out, "gives the identity hook a subsystem it refuses"),
	      "a refused value: %s", out);
	free(out);
	/* No value for a GPU: the identity's own subsystem, whose section the table replaced. */
	state_replace(GS_TYPE_TABLE_ENV_NAME, "GEFORCE_SRIOV_SUBSYSTEM_0000_04_00_0=0x10000\n", "");
	CHECK(run_host(presented_host, &out) == 1 &&
	      contains(out, "FAIL 0000:04:00.0: the identity hook presents it to nvidia-vgpud as 10de:2bb5 subsystem 0x204E (the identity's own)"),
	      "no value: %s", out);
	free(out);
}

/*
 * NVIDIA's 580.159.01 vgpuConfig.xml (sha256 1130aab8…6b70), its two sections the lab cards present, in NVIDIA's publication order:
 * each type's id, name, <profileSize>, <framebuffer> and stock <maxVgpus>, and the count the scaled table must give it on the lab
 * cards (RTX 4070 12282 MiB, the card 12288; RTX 5060 Ti 16311 MiB, the card 16384; -1: left out): the card divided by the larger
 * of the profile and framebuffer + reservation + GSP heap, so a 1 GiB type gets 11 on the 4070. The signatures are not NVIDIA's.
 */
struct real_entry {
	unsigned int id;
	const char *name, *profile, *fb;
	int stock, want;
};

static const struct real_entry real_ada[] = {
	{ 939, "NVIDIA RTX6000-Ada-1B", "0x40000000", "0x40000000", 32, 11 },
	{ 940, "NVIDIA RTX6000-Ada-2B", "0x80000000", "0x78000000", 24, 6 },
	{ 941, "NVIDIA RTX6000-Ada-1Q", "0x40000000", "0x40000000", 32, 11 },
	{ 942, "NVIDIA RTX6000-Ada-2Q", "0x80000000", "0x78000000", 24, 6 },
	{ 943, "NVIDIA RTX6000-Ada-3Q", "0xc0000000", "0xb8000000", 16, 4 },
	{ 944, "NVIDIA RTX6000-Ada-4Q", "0x100000000", "0xf0000000", 12, 3 },
	{ 945, "NVIDIA RTX6000-Ada-6Q", "0x180000000", "0x170000000", 8, 2 },
	{ 946, "NVIDIA RTX6000-Ada-8Q", "0x200000000", "0x1e8000000", 6, 1 },
	{ 947, "NVIDIA RTX6000-Ada-12Q", "0x300000000", "0x2e0000000", 4, 1 },
	{ 948, "NVIDIA RTX6000-Ada-16Q", "0x400000000", "0x3d8000000", 3, -1 },
	{ 949, "NVIDIA RTX6000-Ada-24Q", "0x600000000", "0x5c0000000", 2, -1 },
	{ 950, "NVIDIA RTX6000-Ada-48Q", "0xc00000000", "0xb80000000", 1, -1 },
	{ 951, "NVIDIA RTX6000-Ada-1A", "0x40000000", "0x40000000", 32, 11 },
	{ 952, "NVIDIA RTX6000-Ada-2A", "0x80000000", "0x78000000", 24, 6 },
	{ 953, "NVIDIA RTX6000-Ada-3A", "0xc0000000", "0xb8000000", 16, 4 },
	{ 954, "NVIDIA RTX6000-Ada-4A", "0x100000000", "0xf0000000", 12, 3 },
	{ 955, "NVIDIA RTX6000-Ada-6A", "0x180000000", "0x170000000", 8, 2 },
	{ 956, "NVIDIA RTX6000-Ada-8A", "0x200000000", "0x1e8000000", 6, 1 },
	{ 957, "NVIDIA RTX6000-Ada-12A", "0x300000000", "0x2e0000000", 4, 1 },
	{ 958, "NVIDIA RTX6000-Ada-16A", "0x400000000", "0x3d8000000", 3, -1 },
	{ 959, "NVIDIA RTX6000-Ada-24A", "0x600000000", "0x5c0000000", 2, -1 },
	{ 960, "NVIDIA RTX6000-Ada-48A", "0xc00000000", "0xb80000000", 1, -1 },
	{ 2161, "NVIDIA RTX6000-Ada-3B", "0xc0000000", "0xb8000000", 16, 4 },
};
static const struct real_entry real_bw[] = {
	{ 1546, "NVIDIA RTX Pro 6000 Blackwell DC-1-2Q", "0x80000000", "0x78000000", 48, 8 },
	{ 1547, "NVIDIA RTX Pro 6000 Blackwell DC-1-2A", "0x80000000", "0x78000000", 48, 8 },
	{ 1548, "NVIDIA RTX Pro 6000 Blackwell DC-1-2B", "0x80000000", "0x78000000", 48, 8 },
	{ 1549, "NVIDIA RTX Pro 6000 Blackwell DC-1-3Q", "0xc0000000", "0xB0000000", 32, 5 },
	{ 1550, "NVIDIA RTX Pro 6000 Blackwell DC-1-3A", "0xc0000000", "0xB0000000", 32, 5 },
	{ 1551, "NVIDIA RTX Pro 6000 Blackwell DC-1-4Q", "0x100000000", "0xF0000000", 24, 4 },
	{ 1552, "NVIDIA RTX Pro 6000 Blackwell DC-1-4A", "0x100000000", "0xF0000000", 24, 4 },
	{ 1553, "NVIDIA RTX Pro 6000 Blackwell DC-1-6Q", "0x180000000", "0x168000000", 16, 2 },
	{ 1554, "NVIDIA RTX Pro 6000 Blackwell DC-1-6A", "0x180000000", "0x168000000", 16, 2 },
	{ 1555, "NVIDIA RTX Pro 6000 Blackwell DC-1-8Q", "0x200000000", "0x1E0000000", 12, 2 },
	{ 1556, "NVIDIA RTX Pro 6000 Blackwell DC-1-8A", "0x200000000", "0x1E0000000", 12, 2 },
	{ 1558, "NVIDIA RTX Pro 6000 Blackwell DC-1-12Q", "0x300000000", "0x2D0000000", 8, 1 },
	{ 1559, "NVIDIA RTX Pro 6000 Blackwell DC-1-12A", "0x300000000", "0x2D0000000", 8, 1 },
	{ 1561, "NVIDIA RTX Pro 6000 Blackwell DC-1-24Q", "0x600000000", "0x5B8000000", 4, -1 },
	{ 1562, "NVIDIA RTX Pro 6000 Blackwell DC-1-24A", "0x600000000", "0x5B8000000", 4, -1 },
	{ 1564, "NVIDIA RTX Pro 6000 Blackwell DC-2-12Q", "0x300000000", "0x2D8000000", 8, 1 },
	{ 1565, "NVIDIA RTX Pro 6000 Blackwell DC-2-12A", "0x300000000", "0x2D8000000", 8, 1 },
	{ 1567, "NVIDIA RTX Pro 6000 Blackwell DC-2-16Q", "0x400000000", "0x3D0000000", 6, 1 },
	{ 1568, "NVIDIA RTX Pro 6000 Blackwell DC-2-16A", "0x400000000", "0x3D0000000", 6, 1 },
	{ 1570, "NVIDIA RTX Pro 6000 Blackwell DC-2-24Q", "0x600000000", "0x5B8000000", 4, -1 },
	{ 1571, "NVIDIA RTX Pro 6000 Blackwell DC-2-24A", "0x600000000", "0x5B8000000", 4, -1 },
	{ 1573, "NVIDIA RTX Pro 6000 Blackwell DC-2-48Q", "0xc00000000", "0xB80000000", 2, -1 },
	{ 1574, "NVIDIA RTX Pro 6000 Blackwell DC-2-48A", "0xc00000000", "0xB80000000", 2, -1 },
	{ 1576, "NVIDIA RTX Pro 6000 Blackwell DC-4-24Q", "0x600000000", "0x5C0000000", 4, -1 },
	{ 1577, "NVIDIA RTX Pro 6000 Blackwell DC-4-24A", "0x600000000", "0x5C0000000", 4, -1 },
	{ 1579, "NVIDIA RTX Pro 6000 Blackwell DC-4-32Q", "0x800000000", "0x7A8000000", 3, -1 },
	{ 1580, "NVIDIA RTX Pro 6000 Blackwell DC-4-32A", "0x800000000", "0x7A8000000", 3, -1 },
	{ 1582, "NVIDIA RTX Pro 6000 Blackwell DC-4-48Q", "0xc00000000", "0xB80000000", 2, -1 },
	{ 1583, "NVIDIA RTX Pro 6000 Blackwell DC-4-48A", "0xc00000000", "0xB80000000", 2, -1 },
	{ 1585, "NVIDIA RTX Pro 6000 Blackwell DC-4-96Q", "0x1800000000", "0x1710000000", 1, -1 },
	{ 1586, "NVIDIA RTX Pro 6000 Blackwell DC-4-96A", "0x1800000000", "0x1710000000", 1, -1 },
	{ 1518, "NVIDIA RTX Pro 6000 Blackwell DC-2B", "0x80000000", "0x78000000", 32, 8 },
	{ 1519, "NVIDIA RTX Pro 6000 Blackwell DC-3Q", "0xc0000000", "0xB8000000", 32, 5 },
	{ 1520, "NVIDIA RTX Pro 6000 Blackwell DC-3A", "0xc0000000", "0xB8000000", 32, 5 },
	{ 1521, "NVIDIA RTX Pro 6000 Blackwell DC-4Q", "0x100000000", "0xF0000000", 24, 4 },
	{ 1522, "NVIDIA RTX Pro 6000 Blackwell DC-4A", "0x100000000", "0xF0000000", 24, 4 },
	{ 1523, "NVIDIA RTX Pro 6000 Blackwell DC-6Q", "0x180000000", "0x170000000", 16, 2 },
	{ 1524, "NVIDIA RTX Pro 6000 Blackwell DC-6A", "0x180000000", "0x170000000", 16, 2 },
	{ 1525, "NVIDIA RTX Pro 6000 Blackwell DC-8Q", "0x200000000", "0x1E8000000", 12, 2 },
	{ 1526, "NVIDIA RTX Pro 6000 Blackwell DC-8A", "0x200000000", "0x1E8000000", 12, 2 },
	{ 1528, "NVIDIA RTX Pro 6000 Blackwell DC-12Q", "0x300000000", "0x2E0000000", 8, 1 },
	{ 1529, "NVIDIA RTX Pro 6000 Blackwell DC-12A", "0x300000000", "0x2E0000000", 8, 1 },
	{ 1531, "NVIDIA RTX Pro 6000 Blackwell DC-16Q", "0x400000000", "0x3D8000000", 6, 1 },
	{ 1532, "NVIDIA RTX Pro 6000 Blackwell DC-16A", "0x400000000", "0x3D8000000", 6, 1 },
	{ 1534, "NVIDIA RTX Pro 6000 Blackwell DC-24Q", "0x600000000", "0x5C0000000", 4, -1 },
	{ 1535, "NVIDIA RTX Pro 6000 Blackwell DC-24A", "0x600000000", "0x5C0000000", 4, -1 },
	{ 1537, "NVIDIA RTX Pro 6000 Blackwell DC-32Q", "0x800000000", "0x7B0000000", 3, -1 },
	{ 1538, "NVIDIA RTX Pro 6000 Blackwell DC-32A", "0x800000000", "0x7B0000000", 3, -1 },
	{ 1540, "NVIDIA RTX Pro 6000 Blackwell DC-48Q", "0xc00000000", "0xB88000000", 2, -1 },
	{ 1541, "NVIDIA RTX Pro 6000 Blackwell DC-48A", "0xc00000000", "0xB88000000", 2, -1 },
	{ 1543, "NVIDIA RTX Pro 6000 Blackwell DC-96Q", "0x1800000000", "0x1730000000", 1, -1 },
	{ 1544, "NVIDIA RTX Pro 6000 Blackwell DC-96A", "0x1800000000", "0x1730000000", 1, -1 },
	{ 2158, "NVIDIA RTX Pro 6000 Blackwell DC-1-3B", "0xc0000000", "0xB0000000", 32, 5 },
	{ 2159, "NVIDIA RTX Pro 6000 Blackwell DC-3B", "0xc0000000", "0xB8000000", 32, 5 },
};

/*
 * The 580.159.01 shape of both sections into buf: every <vgpuType> first, then the two <pgpu> sections in NVIDIA's order. A type whose
 * framebuffer is its whole profile (1B, 1Q, 1A) has <fbReservation>0x0</fbReservation>, as in NVIDIA's file; every other one a reservation.
 */
static void real_table(char *buf, size_t len)
{
	static const struct {
		const struct real_entry *e;
		size_t n;
		const char *dev, *sub;
	} sec[] = { { real_ada, sizeof(real_ada) / sizeof(real_ada[0]), "0x26B1", "0x0" },
		    { real_bw, sizeof(real_bw) / sizeof(real_bw[0]), "0x2BB5", "0x204E" } };
	size_t off = (size_t)snprintf(buf, len, "%s", frag[F_HEAD]);

	for (size_t s = 0; s < 2; s++)
		for (size_t i = 0; i < sec[s].n; i++)
			off += (size_t)snprintf(buf + off, len - off,
						"  <vgpuType id=\"%u\" name=\"%s\" class=\"Quadro\">\n"
						"    <devId vendorId=\"0x10de\" deviceId=\"%s\" subsystemVendorId=\"0x10de\" subsystemId=\"0x0\"/>\n"
						"    <profileSize>%s</profileSize>\n    <framebuffer>%s</framebuffer>\n    <gspHeapSize>0x2000000</gspHeapSize>\n"
						"    <fbReservation>%s</fbReservation>\n  </vgpuType>\n",
						sec[s].e[i].id, sec[s].e[i].name, sec[s].dev, sec[s].e[i].profile, sec[s].e[i].fb,
						strcmp(sec[s].e[i].profile, sec[s].e[i].fb) ? "0x6000000" : "0x0");
	for (size_t s = 0; s < 2; s++) {
		off += (size_t)snprintf(buf + off, len - off,
					"  <pgpu fractionalMultiVgpu=\"1\" hostVgpuMode=\"sriov\">\n"
					"    <devId vendorId=\"0x10de\" deviceId=\"%s\" subsystemVendorId=\"0x10de\" subsystemId=\"%s\"/>\n", sec[s].dev, sec[s].sub);
		for (size_t i = 0; i < sec[s].n; i++)
			off += (size_t)snprintf(buf + off, len - off,
						"    <supportedVgpu vgpuId=\"%u\">\n      <maxVgpus>%d</maxVgpus>\n"
						"      <digest type=\"signature\">s%u</digest>\n    </supportedVgpu>\n", sec[s].e[i].id, sec[s].e[i].stock, sec[s].e[i].id);
		off += (size_t)snprintf(buf + off, len - off, "  </pgpu>\n");
	}
	if (off + strlen(frag[F_TAIL]) >= len)
		die("real_table");
	snprintf(buf + off, len - off, "%s", frag[F_TAIL]);
}

/* How many entries of e (n) text holds at their wanted count (or leaves out); the first that differs into bad. */
static size_t real_matches(const char *text, const struct real_entry *e, size_t n, char *bad, size_t len)
{
	size_t ok = 0;

	bad[0] = '\0';
	for (size_t i = 0; i < n; i++) {
		if (count_in(text, e[i].id) == e[i].want)
			ok++;
		else if (!bad[0])
			snprintf(bad, len, "type %u (%s): %d, want %d", e[i].id, e[i].name, count_in(text, e[i].id), e[i].want);
	}
	return ok;
}

static char real[1 << 16];

/*
 * The real 580.159.01 table on the lab's cards (boot 574fdbaf: the generator refused both sections with "type 956 has count 1 after
 * the largest kept type 947" and "type 1568 has count 1 after the largest kept type 1567" and kept NVIDIA's counts, so Ada 2Q VMs got
 * 384 MiB). Detects: a section of NVIDIA's own table refused for its publication order (B, Q, A and the MIG partitions follow one
 * another), any count other than the card / the larger of profile and framebuffer + reservation + GSP heap, a type kept that the
 * card cannot hold, NVIDIA's counts left anywhere, and NVIDIA's own boards (48 GiB, 96 GiB) failing the anchor rule.
 */
static void test_real_580(void)
{
	static const size_t nada = sizeof(real_ada) / sizeof(real_ada[0]), nbw = sizeof(real_bw) / sizeof(real_bw[0]);
	char root[GS_PATH_MAX], bad[160], *out = NULL, *table, *rec;
	struct gs_addr bw;
	size_t n = 0;

	real_table(real, sizeof(real));
	CHECK(gs_type_table_derive_counts(real, strlen(real), 0x26b1, 0x0, 12282, gs_card_mem_mib(12282), "0000:03:00.0", &out, &n, why, sizeof(why)) == 0 &&
	      real_matches(out, real_ada, nada, bad, sizeof(bad)) == nada, "Ada 12 GiB on 580.159.01: every count by the rule: %s %s", why, bad);
	CHECK(count_in(out, 942) == 6 && count_in(out, 943) == 4 && count_in(out, 947) == 1 && count_in(out, 956) == 1 && count_in(out, 957) == 1 &&
	      count_in(out, 948) == -1, "Ada: 2Q 6, 3Q 4, 12Q 1 (the anchor), 8A 1 and 12A 1 after it, 16Q out");
	free(out);
	CHECK(gs_type_table_derive_counts(real, strlen(real), 0x2bb5, 0x204e, 16311, gs_card_mem_mib(16311), "0000:04:00.0", &out, &n, why, sizeof(why)) == 0 &&
	      real_matches(out, real_bw, nbw, bad, sizeof(bad)) == nbw, "Blackwell 16 GiB on 580.159.01: every count by the rule: %s %s", why, bad);
	CHECK(count_in(out, 1519) == 5 && count_in(out, 1521) == 4 && count_in(out, 1525) == 2 && count_in(out, 1567) == 1 && count_in(out, 1568) == 1 &&
	      count_in(out, 1531) == 1 && count_in(out, 1534) == -1, "Blackwell: DC-3Q 5, DC-4Q 4, DC-8Q 2, DC-2-16Q/A and DC-16Q 1, DC-24Q out");
	free(out);
	/* NVIDIA's own boards: the same rule gives NVIDIA's stock counts (2Q 24 on 48 GiB) and each largest type count 1. */
	CHECK(gs_type_table_derive_counts(real, strlen(real), 0x26b1, 0x0, 49152, 49152, "48 GiB", &out, &n, why, sizeof(why)) == 0 &&
	      count_in(out, 942) == 24 && count_in(out, 950) == 1 && count_in(out, 960) == 1, "NVIDIA's 48 GiB board: 2Q 24, the anchor rule: %s", why);
	free(out);
	/* Other Ada sizes (1Q 1024 + 0 + 32, the others their profile): 8188, 12282, 16311 and 24564 MiB. */
	CHECK(gs_type_table_fit_count(real, 941, 8188) == 7 && gs_type_table_fit_count(real, 941, 12282) == 11 &&
	      gs_type_table_fit_count(real, 941, 16311) == 15 && gs_type_table_fit_count(real, 941, 24564) == 23 &&
	      gs_type_table_fit_count(real, 942, 8188) == 4 && gs_type_table_fit_count(real, 942, 12282) == 6 &&
	      gs_type_table_fit_count(real, 942, 16311) == 8 && gs_type_table_fit_count(real, 942, 24564) == 12 &&
	      gs_type_table_fit_count(real, 943, 12282) == 4 && gs_type_table_fit_count(real, 944, 12282) == 3 &&
	      gs_type_table_fit_count(real, 944, 8188) == 2 && gs_type_table_fit_count(real, 946, 8188) == 1,
	      "1Q 7/11/15/23, 2Q 4/6/8/12 on 8188/12282/16311/24564 MiB, 3Q 4 and 4Q 3 on 12282, 4Q 2 and 8Q 1 on 8188: "
	      "%u %u %u %u %u %u %u %u %u %u %u %u",
	      gs_type_table_fit_count(real, 941, 8188), gs_type_table_fit_count(real, 941, 12282), gs_type_table_fit_count(real, 941, 16311),
	      gs_type_table_fit_count(real, 941, 24564), gs_type_table_fit_count(real, 942, 8188), gs_type_table_fit_count(real, 942, 12282),
	      gs_type_table_fit_count(real, 942, 16311), gs_type_table_fit_count(real, 942, 24564), gs_type_table_fit_count(real, 943, 12282),
	      gs_type_table_fit_count(real, 944, 12282), gs_type_table_fit_count(real, 944, 8188), gs_type_table_fit_count(real, 946, 8188));
	CHECK(gs_type_table_derive_counts(real, strlen(real), 0x2bb5, 0x204e, 98304, 98304, "96 GiB", &out, &n, why, sizeof(why)) == 0 &&
	      count_in(out, 1585) == 1 && count_in(out, 1543) == 1 && count_in(out, 1544) == 1, "NVIDIA's 96 GiB board passes the anchor rule: %s", why);
	free(out);

	/* The lab host as activation sees it: both cards, the whole table written, both sections scaled. */
	act_host("tt-real", &topo_default, gpu_ada, 0, "0/4", root, sizeof(root));
	make_card(root, &topo_display, gpu_bw04, 0, "0/4");
	gs_addr_parse("0000:04:00.0", &bw);
	act_cfg.nbdfs = 2;
	act_cfg.bdfs[1] = bw;
	sim_writef("vgpuConfig.xml", real);
	sim_writef("nvidia-smi.out", "00000000:03:00.0, 12282\n00000000:04:00.0, 16311\n");
	row_installed();
	CHECK(run_host(apply_host_built, &out) == 0 && !contains(out, "cannot be generated"), "the lab table is written: %s", out);
	free(out);
	table = sim_text("state/" GS_TYPE_TABLE_NAME);
	CHECK(table && real_matches(table, real_ada, nada, bad, sizeof(bad)) == nada && real_matches(table, real_bw, nbw, bad, sizeof(bad)) == nbw,
	      "the written table: every count of both sections scaled: %s", bad);
	free(table);
	rec = sim_text("state/" GS_TYPE_TABLE_RECORD_NAME);
	CHECK(rec && contains(rec, "section 0x26B1/0x100C limit 12282 by 0000:03:00.0 kept 17 dropped 6\n") &&
	      contains(rec, "section 0x2BB5/0x1010 limit 16311 by 0000:04:00.0 kept 32 dropped 22\n") &&
	      contains(rec, "counts 0x26B1/0x100C scaled to 12288 MiB by 0000:03:00.0\n") && contains(rec, "counts 0x2BB5/0x1010 scaled to 16384 MiB by 0000:04:00.0\n") &&
	      !contains(rec, "NVIDIA's:"), "the record: both sections scaled, none NVIDIA's: %s", rec ? rec : "");
	free(rec);
	act_cfg.nbdfs = 1;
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
		fprintf(stderr, "test_typetable: refusing to run as root\n");
		return 2;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	signal(SIGALRM, watchdog);
	alarm(60);
	gs_test_template(tmp, sizeof(tmp), "gs-typetable-test.XXXXXX");
	if (!mkdtemp(tmp))
		die("mkdtemp");
	set_section("filter_one_card");
	test_filter_one_card();
	set_section("filter_sections");
	test_filter_sections();
	set_section("one_fit_rule");
	test_one_fit_rule();
	set_section("apply_and_remove");
	test_apply_and_remove();
	set_section("activation");
	test_activation();
	set_section("status");
	test_status();
	set_section("derive_counts");
	test_derive_counts();
	set_section("scaled_apply");
	test_scaled_apply();
	set_section("option");
	test_option();
	set_section("check_table");
	test_check_table();
	set_section("published");
	test_published();
	set_section("nvml");
	test_nvml();
	set_section("provenance");
	test_provenance();
	set_section("presented");
	test_presented();
	set_section("real_580");
	test_real_580();
	printf("test_typetable: %d checks, %d failures, %d skipped\n", checks, failures, skips);
	if (!failures && !getenv("GS_TEST_KEEP"))
		rm_rf(tmp);
	return failures ? 1 : 0;
}
