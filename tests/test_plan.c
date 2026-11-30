// SPDX-License-Identifier: MIT
/*
 * The setup plan (src/plan.c): fixed cases, and the invariants over every host combination.
 *
 * It reuses test_lifecycle.c whole (its fixture hosts), renaming that file's main(), as test_verify.c does. Two parts:
 *
 *   cases     the plan of chosen hosts and flags: the common path, the per-card flags, the scheduler, the
 *             refusals, the probe-gated settings, what a change costs. Each case names the failure it detects.
 *   property  every host of: the cards on the bus (any subset of an Ampere, an Ada and a Blackwell card, any one of them the
 *             boot display), what is installed (nothing, 0.4.x, 0.5.0), the inputs on hand, a person or
 *             nobody to ask, and the flags (none, every --device subset). The invariants of the setup plan
 *             hold for each: every selected card is admitted, the VF bounds, the common path, no question without a terminal, the
 *             printed command reproduces the plan, a settled host is none, the upgrade rules, the config always parses.
 */
#include <stdio.h>

#pragma GCC diagnostic ignored "-Wformat-overflow"
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
#define main lifecycle_main
#include "test_lifecycle.c"
#undef main

#include "gs_plan.h"

enum { A = 1 << GS_AMPERE, D = 1 << GS_ADA, B = 1 << GS_BLACKWELL };

static const struct fx_fn *const pf_fns[3] = { gpu_ampere, gpu_ada04, gpu_bw05 };
static const struct fx_topo *const pf_topo[3] = { &topo_default, &topo_display, &topo_third };
static const char *const pf_bdf[3] = { "0000:03:00.0", "0000:04:00.0", "0000:05:00.0" };
static const char *const pf_sriov[3] = { NULL, NULL, "0/1" };

static struct gs_plan_facts *F;

/* A host with the cards of gens (bit 1 << generation), the boot display being generation boot (-1: none). */
static void make_host(const char *name, unsigned int gens, int boot, char *root, size_t len)
{
	snprintf(root, len, "%s/%s", tmp, name);
	for (int g = 0; g < 3; g++)
		if (gens & (1u << g))
			make_card(root, pf_topo[g], pf_fns[g], g == boot, pf_sriov[g]);
	gs_mkdir_p(root, 0755);
	sim_reset(root);
}

/* The facts of the host at root, as setup reads them; nobody to ask unless tty. */
static void read_facts(const char *root, int tty)
{
	struct gs_host h;
	struct gs_setup_host s;
	struct gs_install_opts none;

	memset(&h, 0, sizeof(h));
	h.sys = root;
	h.proc = root;
	h.state_dir = root;
	h.run_dir = root;
	h.root = root;
	memset(&s, 0, sizeof(s));
	s.h = &h;
	s.in = tty ? 0 : -1;
	memset(&none, 0, sizeof(none));
	unsetenv("DESTDIR");
	gs_plan_facts_read(&s, &none, F);
}

static void no_flags(struct gs_install_opts *o)
{
	memset(o, 0, sizeof(*o));
	o->ov.ari = o->ov.msix = GS_SW_UNSET;
}

static void host_name(char *buf, size_t len, unsigned int gens, int boot, int kind, int tty, unsigned int in, const char *flags)
{
	snprintf(buf, len, "cards=%c%c%c boot=%d installed=%d tty=%d inputs=%x flags=[%s]", gens & A ? 'A' : '-', gens & D ? 'D' : '-',
		 gens & B ? 'B' : '-', boot, kind, tty, in, flags);
}

/* ---- fixed cases --------------------------------------------------------------------------------------------------- */

static int plan(const struct gs_install_opts *o, struct gs_plan *p)
{
	return gs_plan_build(F, o, p);
}

static void test_cases(void)
{
	char root[GS_PATH_MAX], flags[GS_PLAN_FLAGS_MAX], cfgtext[8192];
	struct gs_install_opts o;
	struct gs_plan p;
	struct gs_config cfg;
	int rc;

	/* The common path: one Ada card, the driver on the host, a person to ask. Detects a plan that asks more than the one question. */
	make_host("c-ada", D, -1, root, sizeof(root));
	read_facts(root, 1);
	F->driver_present = 1;
	no_flags(&o);
	rc = plan(&o, &p);
	CHECK(rc == 0 && p.kind == GS_PLAN_FIRST && p.ncards == 1 && p.prompts_needed == 1,
	      "common path: rc=%d kind=%d prompts=%u", rc, p.kind, p.prompts_needed);
	/* setup reads no memory here (no driver answers): the default type is not known yet, and the label says when it is. */
	CHECK(p.card[0].vfs == 4 && p.card[0].vfs <= p.card[0].vfs_max && p.card[0].type == 0 && contains(p.card[0].type_label, "known once"),
	      "common path: vfs %u of at most %u, type %u '%s'", p.card[0].vfs, p.card[0].vfs_max, p.card[0].type, p.card[0].type_label);
	read_facts(root, 0);
	F->driver_present = 1;
	rc = plan(&o, &p);
	CHECK(rc == 0 && p.prompts_needed == 0 && !p.refused, "no terminal: no question, runs: rc=%d prompts=%u", rc, p.prompts_needed);
	gs_plan_flags(&p, &o, flags, sizeof(flags));
	CHECK(strcmp(flags, "geforce-sriov setup --no-prompt --device 0000:04:00.0") == 0, "the common path repeats with its GPU and no other flag: %s", flags);

	/* Per-card flags on two Ada cards map to vfs.<bdf> and type.<bdf>. Detects a per-card value lost between flag, plan, config and command. */
	make_host("c-ada2", D, -1, root, sizeof(root));
	make_card(root, &topo_third, gpu_ada05, 0, NULL);
	read_facts(root, 0);
	F->driver_present = 1;
	no_flags(&o);
	gs_addr_parse("0000:04:00.0", &o.devices[0]);
	gs_addr_parse("0000:05:00.0", &o.devices[1]);
	o.ndevices = 2;
	o.ncard = 2;
	gs_addr_parse("0000:05:00.0", &o.card[0].pf);
	o.card[0].vfs = 2;
	gs_addr_parse("0000:04:00.0", &o.card[1].pf);
	o.card[1].type = 1519;
	rc = plan(&o, &p);
	CHECK(rc == 0 && p.ncards == 2 && p.card[0].vfs == 4 && p.card[1].vfs == 2 && p.card[0].type == 1519, "per-card values: rc=%d %u/%u type %u: %s", rc,
	      p.card[0].vfs, p.card[1].vfs, p.card[0].type, p.refusal);
	gs_plan_flags(&p, &o, flags, sizeof(flags));
	CHECK(contains(flags, "--vfs 0000:05:00.0=2") && contains(flags, "--type 0000:04:00.0=1519") && !contains(flags, "--vfs 0000:04:00.0"),
	      "per-card command: %s", flags);
	gs_config_defaults(&cfg);
	gs_plan_to_config(&p, &cfg);
	gs_config_render(&cfg, cfgtext, sizeof(cfgtext));
	CHECK(contains(cfgtext, "vfs.0000:05:00.0=2\n") && contains(cfgtext, "type.0000:04:00.0=1519\n") && !contains(cfgtext, "vfs.0000:04:00.0"),
	      "per-card config:\n%s", cfgtext);
	/* More VFs than the card can present is refused with the card's own limit named. */
	o.card[0].vfs = 9;
	rc = plan(&o, &p);
	CHECK(rc != 0 && contains(p.refusal, "presents at most"), "a count above the limit is refused: rc=%d %s", rc, p.refusal);
	/* A per-card option for a card that is not selected is refused. */
	o.card[0].vfs = 2;
	o.ndevices = 1;
	rc = plan(&o, &p);
	CHECK(rc != 0 && contains(p.refusal, "is not a selected GPU"), "an option for an unselected card: rc=%d %s", rc, p.refusal);

	/*
	 * One cap for setup, status and activate. A Blackwell board whose own TotalVFs is 1 presents what the package raises it to
	 * (the 16 of ARI), cut by the vGPU type's placements: DC-3Q places 4 on the 16 GiB card.
	 * Detects setup reading the board's TotalVFs (1: "presents at most 1 VFs") where status says 16; a count above the placements
	 * accepted; a refusal that does not name the binding limit; and setup, status and activate disagreeing about the cap.
	 */
	{
		char t[8192], why[300];
		struct gs_card *bc;
		struct gs_config bcfg;

		make_host("c-bw", B, -1, root, sizeof(root));
		read_facts(root, 0);
		F->driver_present = 1;
		bc = &F->cards[0].card;
		bc->has_sriov = 1;
		bc->totalvfs = bc->hw_totalvfs = 1;
		cp_table(t, sizeof(t), "0 3 7 10");
		bc->ntypes = gs_vtypes_parse(t, bc->types, GS_VTYPES_MAX, &bc->placeable_mib);
		no_flags(&o);
		gs_addr_parse("0000:05:00.0", &o.devices[0]);
		o.ndevices = 1;
		o.ncard = 1;
		gs_addr_parse("0000:05:00.0", &o.card[0].pf);
		o.card[0].vfs = 5;
		rc = plan(&o, &p);
		CHECK(rc != 0 && contains(p.refusal, "type 1519 (3 GiB) holds 4 VFs in this card's memory, fewer than the 5 VFs chosen") &&
		      contains(p.refusal, "set vfs.0000:05:00.0=4"),
		      "Blackwell TotalVFs 1, raise 16, --vfs 5 with DC-3Q: refused by the capacity rule naming 4: rc=%d %s", rc, p.refusal);
		o.card[0].vfs = 4;
		rc = plan(&o, &p);
		CHECK(rc == 0 && !p.refused && p.card[0].vfs == 4 && p.card[0].vfs_max == 4, "--vfs 4 is accepted: rc=%d vfs %u max %u: %s", rc,
		      p.card[0].vfs, p.card[0].vfs_max, p.refusal);
		/* Setup's cap is status's and activation's: the same function over the same card. */
		gs_config_defaults(&bcfg);
		CHECK(gs_plan_card_vfs_max(&bcfg, bc, why, sizeof(why)) == p.card[0].vfs_max, "setup and status give the same cap: %u and %u",
		      gs_plan_card_vfs_max(&bcfg, bc, why, sizeof(why)), p.card[0].vfs_max);
		gs_plan_to_config(&p, &bcfg);
		{
			struct gs_host ah = { .sys = root };

			CHECK(gs_card_planned_vfs(&ah, &bcfg, bc, why, sizeof(why)) == 4, "activate plans the 4 setup accepted");
		}
		/* Without the placements nothing below the Blackwell bound limits this fixture (it shows no VF offset): 8 is accepted. */
		bc->ntypes = 0;
		o.card[0].vfs = 8;
		rc = plan(&o, &p);
		CHECK(rc == 0 && p.card[0].vfs_max == GS_VFS_MAX && p.card[0].vfs == 8, "no placements known: 8 of at most %u: rc=%d %s",
		      p.card[0].vfs_max, rc, p.refusal);
	}

	/*
	 * The host desktop on a boot display lowers no count (the open driver keeps the desktop's channel IDs itself, see
	 * kvgpumgrChannelBoundMaxInstance). Each CHECK names the failure it catches: setup's default lowered by a constant of one card (the
	 * 16 GiB card holds 4 DC-3Q and the 8 GiB card 2: the default is each card's own count); --vfs refused or cut for the desktop; the
	 * same on an Ada boot display (12 GiB and 16 GiB boards).
	 */
	for (unsigned int size = 0; size < 2; size++) {
		char t[8192];
		struct gs_card *bc;
		/* The default count is what the default type holds (DC-3Q: 4, or 2); the most is the most any count's default type holds (D167: with
		 * 3 VFs asked the 8 GiB fixture's default is DC-4Q, whose 3 placements hold them). */
		unsigned int inst = size ? 2 : 4, max = size ? 3 : 4;

		make_host("c-bwdesk", B, GS_BLACKWELL, root, sizeof(root));
		read_facts(root, 0);
		F->driver_present = 1;
		bc = &F->cards[0].card;
		bc->has_sriov = 1;
		bc->totalvfs = bc->hw_totalvfs = 1;
		cp_table(t, sizeof(t), size ? "0 3" : "0 3 7 10");
		bc->ntypes = gs_vtypes_parse(t, bc->types, GS_VTYPES_MAX, &bc->placeable_mib);
		no_flags(&o);
		F->in[GS_PIN_COMPANION].kept = F->in[GS_PIN_NVKMS].kept = 1; /* the display build's inputs are kept: these cases are about the VF count, not the downloads */
		gs_addr_parse("0000:05:00.0", &o.devices[0]);
		o.ndevices = 1;
		rc = plan(&o, &p);
		CHECK(rc == 0 && bc->boot_vga == 1 && p.card[0].vfs == inst && p.card[0].vfs_max == max && !contains(p.card[0].vfs_limit, "desktop"),
		      "Blackwell holding %u, boot display, desktop on: setup's default is %u of at most %u: rc=%d vfs %u max %u limit '%s'",
		      inst, inst, max, rc, p.card[0].vfs, p.card[0].vfs_max, p.card[0].vfs_limit);
		o.ncard = 1;
		gs_addr_parse("0000:05:00.0", &o.card[0].pf);
		o.card[0].vfs = inst;
		rc = plan(&o, &p);
		CHECK(rc == 0 && !p.refused && p.card[0].vfs == inst, "--vfs %u beside the desktop is accepted: rc=%d vfs %u %s", inst, rc, p.card[0].vfs, p.refusal);
		o.card[0].vfs = max + 1;
		rc = plan(&o, &p);
		CHECK(rc != 0 && contains(p.refusal, "in this card's memory, fewer than the") && !contains(p.refusal, "desktop"),
		      "--vfs %u is refused at the type's %u, the desktop is not named: rc=%d %s", max + 1, inst, rc, p.refusal);
		o.card[0].vfs = inst;
		o.host_desktop_set = 1;
		o.host_desktop = GS_DESKTOP_OFF;
		rc = plan(&o, &p);
		CHECK(rc == 0 && !p.refused && p.card[0].vfs == inst, "the desktop off: the same count: rc=%d vfs %u %s", rc, p.card[0].vfs, p.refusal);
	}
	{
		static const char *const boards[] = { "c-adadesk", "c-adadesk16" };

		for (unsigned int i = 0; i < 2; i++) {
			make_host(boards[i], D, GS_ADA, root, sizeof(root));
			read_facts(root, 0);
			F->driver_present = 1;
			if (i)
				F->cards[0].card.entry = gs_device_lookup(0x2805);
			no_flags(&o);
			F->in[GS_PIN_COMPANION].kept = F->in[GS_PIN_NVKMS].kept = 1;
			rc = plan(&o, &p);
			CHECK(rc == 0 && F->cards[0].card.boot_vga == 1 && p.card[0].vfs == 4 && !contains(p.card[0].vfs_limit, "desktop"),
			      "Ada boot display %s, desktop on: 4 VMs: rc=%d vfs %u limit '%s'", i ? "16 GiB" : "12 GiB", rc, p.card[0].vfs,
			      p.card[0].vfs_limit);
		}
	}

	/* The scheduler reaches the plan, the command and the config. */
	make_host("c-open", D, -1, root, sizeof(root));
	read_facts(root, 0);
	F->driver_present = 1;
	no_flags(&o);
	o.sched_set = 1;
	o.sched.policy = GS_SCHED_EQUAL_SHARE;
	rc = plan(&o, &p);
	CHECK(rc == 0 && p.sched.policy == GS_SCHED_EQUAL_SHARE, "scheduler: rc=%d %s", rc, p.refusal);
	gs_plan_flags(&p, &o, flags, sizeof(flags));
	CHECK(contains(flags, "--scheduler equal-share"), "command: %s", flags);
	gs_config_defaults(&cfg);
	gs_plan_to_config(&p, &cfg);
	gs_config_render(&cfg, cfgtext, sizeof(cfgtext));
	CHECK(contains(cfgtext, "scheduler=equal-share\n"), "config:\n%s", cfgtext);

	/*
	 * Per card (D168): an Ada card on best effort (the host's) beside a Blackwell card with its own equal share. Detects the card's
	 * policy lost in the plan, the command or the config, the host's policy taken for the card's, a registry entry for the best effort
	 * card, and the cap rule judged by the host's scheduler instead of each card's own.
	 */
	make_host("c-sched-mixed", D | B, -1, root, sizeof(root));
	read_facts(root, 0);
	F->driver_present = 1;
	no_flags(&o);
	o.ndevices = 2;
	gs_addr_parse("0000:04:00.0", &o.devices[0]);
	gs_addr_parse("0000:05:00.0", &o.devices[1]);
	o.ncard = 2;
	gs_addr_parse("0000:05:00.0", &o.card[0].pf);
	o.card[0].sched_set = 1;
	o.card[0].sched.policy = GS_SCHED_EQUAL_SHARE;
	gs_addr_parse("0000:04:00.0", &o.card[1].pf);
	o.card[1].frl.mode = GS_FRL_OFF;
	rc = plan(&o, &p);
	CHECK(rc == 0 && !p.refused && p.ncards == 2 && p.sched.policy == GS_SCHED_BEST_EFFORT, "mixed schedulers: rc=%d %s", rc, p.refusal);
	for (unsigned int i = 0; i < p.ncards; i++)
		CHECK(strcmp(p.card[i].pf.str, "0000:05:00.0") == 0 ? p.card[i].sched_own && p.card[i].sched.policy == GS_SCHED_EQUAL_SHARE :
								    !p.card[i].sched_own && p.card[i].sched.policy == GS_SCHED_BEST_EFFORT,
		      "card %s: own %d policy %u", p.card[i].pf.str, p.card[i].sched_own, p.card[i].sched.policy);
	gs_plan_flags(&p, &o, flags, sizeof(flags));
	CHECK(contains(flags, "--scheduler 0000:05:00.0=equal-share") && !contains(flags, "--scheduler equal-share") &&
	      contains(flags, "--frame-rate-cap 0000:04:00.0=off"), "command: %s", flags);
	gs_config_defaults(&cfg);
	gs_plan_to_config(&p, &cfg);
	gs_config_render(&cfg, cfgtext, sizeof(cfgtext));
	CHECK(contains(cfgtext, "scheduler.0000:05:00.0=equal-share\n") && !contains(cfgtext, "\nscheduler=") &&
	      contains(cfgtext, "frame_rate_cap.0000:04:00.0=off\n"), "config:\n%s", cfgtext);
	{
		char line[512];

		CHECK(gs_sched_registry_option(&cfg, line, sizeof(line)) > 0 &&
		      strcmp(line, "options nvidia NVreg_RegistryDwordsPerDevice=\"pci=0000:05:00.0;RmPVMRL=0x00000001\"\n") == 0,
		      "only the equal share card has an entry: %s", line);
	}
	/* The cap "off" on the equal share card is refused (as install applies the flags), naming that card; on the best effort card above it was taken. */
	no_flags(&o);
	o.ncard = 1;
	gs_addr_parse("0000:05:00.0", &o.card[0].pf);
	o.card[0].frl.mode = GS_FRL_OFF;
	CHECK(gs_plan_apply_opts(&cfg, &o, flags, sizeof(flags)) < 0 &&
	      contains(flags, "--frame-rate-cap 0000:05:00.0=off needs the best effort scheduler on that card"), "cap off on an equal share card: %s", flags);
	/*
	 * The command names each card's own settings: a cap set back to default on one card (nothing to repeat) beside another card the
	 * command names. Detects: that card given the first card's cap (--frame-rate-cap 0000:05:00.0=default).
	 */
	make_host("c-frl-default-slot", D | B, -1, root, sizeof(root));
	read_facts(root, 0);
	F->driver_present = 1;
	no_flags(&o);
	o.ndevices = 2;
	gs_addr_parse("0000:04:00.0", &o.devices[0]);
	gs_addr_parse("0000:05:00.0", &o.devices[1]);
	o.ncard = 2;
	gs_addr_parse("0000:04:00.0", &o.card[0].pf);
	o.card[0].frl.mode = GS_FRL_DEFAULT;
	gs_addr_parse("0000:05:00.0", &o.card[1].pf);
	o.card[1].vfs = 2;
	rc = plan(&o, &p);
	gs_plan_flags(&p, &o, flags, sizeof(flags));
	CHECK(rc == 0 && !p.refused && contains(flags, "--vfs 0000:05:00.0=2") && !contains(flags, "--frame-rate-cap"),
	      "a cap back to default is not given to another card: rc=%d %s", rc, flags);

	/*
	 * D177: equal or fixed share and the host display on one GPU. The Blackwell card at 05:00.0 is the boot display. Detects the
	 * combination planned (the display server then gets no GPU time), a refusal that does not name both ways out, a refusal of a
	 * GPU that does not show the host display, and one that stays once the host display is off for the GPU.
	 */
	make_host("c-sched-display", D | B, GS_BLACKWELL, root, sizeof(root));
	read_facts(root, 0);
	F->driver_present = 1;
	F->in[GS_PIN_COMPANION].kept = F->in[GS_PIN_NVKMS].kept = 1;
	for (int k = 0; k < 3; k++) {
		no_flags(&o);
		o.ndevices = 2;
		gs_addr_parse("0000:04:00.0", &o.devices[0]);
		gs_addr_parse("0000:05:00.0", &o.devices[1]);
		o.display_set = 1;
		o.display = k == 2 ? GS_DISPLAY_OFF : GS_DISPLAY_BOOT_GPU;
		o.ncard = 1;
		gs_addr_parse(k == 1 ? "0000:04:00.0" : "0000:05:00.0", &o.card[0].pf);
		o.card[0].sched_set = 1;
		o.card[0].sched.policy = GS_SCHED_EQUAL_SHARE;
		rc = plan(&o, &p);
		if (k == 0)
			CHECK(rc != 0 && contains(p.refusal, "0000:05:00.0 shows the host display (console or desktop), and equal share on the same GPU") &&
			      contains(p.refusal, "(--scheduler 0000:05:00.0=best-effort)") && contains(p.refusal, "(--display=off)"),
			      "equal share on the boot display GPU: rc=%d %s", rc, p.refusal);
		else
			CHECK(rc == 0 && !p.refused, "%s: rc=%d %s", k == 1 ? "equal share on the GPU without the host display" : "equal share with the host display off", rc,
			      p.refusal);
	}

	/* Nobody to ask and several cards: refused with the old words and the flag that answers. Detects a silent choice among cards. */
	make_host("c-two", D | B, -1, root, sizeof(root));
	read_facts(root, 0);
	F->driver_present = 1;
	no_flags(&o);
	rc = plan(&o, &p);
	CHECK(rc != 0 && contains(p.refusal, "2 supported GPUs: ") && contains(p.refusal, "Add --device ADDRESS for each one") && contains(p.needs, "--device ADDRESS"), "two cards, no terminal: %s | %s", p.refusal, p.needs);

	/* The license and the missing host package are named as flags without a terminal. */
	make_host("c-lic", D, -1, root, sizeof(root));
	read_facts(root, 0);
	no_flags(&o);
	rc = plan(&o, &p);
	CHECK(rc != 0 && contains(p.needs, "--vgpu-bundle PATH"), "no driver, no terminal: %s", p.needs);
	gs_copy(F->bundle, sizeof(F->bundle), "/x/NVIDIA-GRID-Linux-KVM-580.159.01-580.159.03-582.53.zip");
	rc = plan(&o, &p);
	CHECK(rc != 0 && p.license_ask && contains(p.needs, "--accept-nvidia-license"), "a download without the license flag: %s", p.needs);
	o.accept_nvidia_license = 1;
	rc = plan(&o, &p);
	CHECK(rc == 0 && !p.license_ask, "the license flag answers it");

	/*
	 * Ampere with Blackwell selected together is a plan like any other. Detects a pair refused or a card dropped because one driver
	 * once could not serve both generations.
	 */
	make_host("c-ab", A | B, -1, root, sizeof(root));
	read_facts(root, 0);
	F->driver_present = 1;
	no_flags(&o);
	gs_addr_parse(pf_bdf[GS_AMPERE], &o.devices[0]);
	gs_addr_parse(pf_bdf[GS_BLACKWELL], &o.devices[1]);
	o.ndevices = 2;
	rc = plan(&o, &p);
	CHECK(rc == 0 && !p.refused && p.ncards == 2 && p.card[1].vfs <= 4, "Ampere and Blackwell together: rc=%d cards=%u %s", rc, p.ncards, p.refusal);
}

/*
 * Per-VF types (--vf-types, vf_types.<address>) through the plan: mixed sizes follow the entry-acceptance row. Detects: a card that
 * takes a list in a build without the row, a refusal without the fix, a card that refuses a list in a build with the row, and a
 * count that contradicts the list accepted.
 */
static void test_mixed_plan(void)
{
	char root[GS_PATH_MAX];
	struct gs_install_opts o;
	struct gs_plan p, q;
	int rc;

	snprintf(root, sizeof(root), "%s/m-bw", tmp);
	make_card(root, &topo_third, gpu_bw05, 0, "0/6");
	gs_mkdir_p(root, 0755);
	sim_reset(root);
	read_facts(root, 0);
	F->driver_present = 1;
	F->installed_kind = GS_INSTALLED_050;
	config_of(&F->cfg, "bdfs=0000:05:00.0\n");
	F->cfg.present = 1;
	no_flags(&o);
	o.ncard = 1;
	gs_addr_parse("0000:05:00.0", &o.card[0].pf);
	o.card[0].nvf_types = 4;
	o.card[0].vf_types[0] = o.card[0].vf_types[1] = 1519;
	o.card[0].vf_types[2] = o.card[0].vf_types[3] = 1521;
	rc = plan(&o, &p);
	CHECK(rc == 0 && !p.refused && p.card[0].nvf_types == 4, "a Blackwell card takes the list: rc=%d %s", rc, p.refusal);
	/*
	 * A list the config already holds meets host use turned on by this run (no --vf-types given): refused in the plan, as activation
	 * would refuse it for every GPU of the host. Detects the check run only for cards given --vf-types in this run, and a list
	 * refused without host use.
	 */
	for (int cuda = 0; cuda < 2; cuda++) {
		config_of(&F->cfg, "bdfs=0000:05:00.0\nvf_types.0000:05:00.0=1519,1519,1521,1521\n");
		F->cfg.present = 1;
		F->in[GS_PIN_HOST_RUN].kept = 1;
		no_flags(&o);
		o.host_cuda_set = 1;
		o.host_cuda = cuda;
		rc = plan(&o, &q);
		if (cuda)
			CHECK(rc != 0 && contains(q.refusal, "vf_types.0000:05:00.0 mixes sizes on a card the host uses (host_cuda=on)") &&
			      contains(q.refusal, "--vf-types 0000:05:00.0=none"),
			      "--host-cuda=on with a mixed list in the config is refused: rc=%d %s", rc, q.refusal);
		else
			CHECK(rc == 0 && !q.refused, "--host-cuda=off keeps the mixed list: rc=%d %s", rc, q.refusal);
	}
	/* A count that contradicts the list is refused. */
	config_of(&F->cfg, "bdfs=0000:05:00.0\n");
	F->cfg.present = 1;
	no_flags(&o);
	o.ncard = 1;
	gs_addr_parse("0000:05:00.0", &o.card[0].pf);
	o.card[0].nvf_types = 4;
	o.card[0].vf_types[0] = o.card[0].vf_types[1] = o.card[0].vf_types[2] = o.card[0].vf_types[3] = 1519;
	o.card[0].vfs = 3;
	rc = plan(&o, &q);
	CHECK(rc != 0 && contains(q.refusal, "make them equal"), "a count that contradicts the list is refused: rc=%d %s", rc, q.refusal);
	/* Ada: the list is taken as on Blackwell. */
	make_host("m-ada", D, -1, root, sizeof(root));
	read_facts(root, 0);
	F->driver_present = 1;
	F->installed_kind = GS_INSTALLED_050;
	config_of(&F->cfg, "bdfs=0000:04:00.0\n");
	F->cfg.present = 1;
	no_flags(&o);
	o.ncard = 1;
	gs_addr_parse("0000:04:00.0", &o.card[0].pf);
	o.card[0].nvf_types = 2;
	o.card[0].vf_types[0] = o.card[0].vf_types[1] = 942;
	rc = plan(&o, &q);
	CHECK(rc == 0 && !q.refused && q.card[0].nvf_types == 2, "an Ada card takes the list: rc=%d %s", rc, q.refusal);
	/*
	 * --vf-types ADDRESS=none removes a vf_types key written by hand, although the card takes no list: the options setup passes to
	 * install clear it, so the config the install writes has no key left. Detects a key that stays because the plan card, which
	 * carries no list on a card without mixed sizes, shows no change.
	 */
	{
		struct gs_install_opts a;
		struct gs_config cfg;
		char text[GS_CONFIG_MAX_BYTES / 2];
		int cleared = 0;

		config_of(&F->cfg, "bdfs=0000:04:00.0\nvf_types.0000:04:00.0=942,942\n");
		F->cfg.present = 1;
		no_flags(&o);
		o.ncard = 1;
		gs_addr_parse("0000:04:00.0", &o.card[0].pf);
		o.card[0].clear_vf_types = 1;
		rc = plan(&o, &q);
		gs_plan_to_opts(&q, &o, &a);
		for (unsigned int k = 0; k < a.ncard; k++)
			cleared |= !strcmp(a.card[k].pf.str, "0000:04:00.0") && a.card[k].clear_vf_types;
		cfg = F->cfg;
		gs_plan_to_config(&q, &cfg);
		gs_config_render(&cfg, text, sizeof(text));
		CHECK(rc == 0 && !q.refused && q.kind == GS_PLAN_CHANGE && cleared && !contains(text, "vf_types"),
		      "--vf-types ADDRESS=none removes a hand-written key: rc=%d kind=%d cleared=%d %s\n%s", rc, (int)q.kind, cleared, q.refusal, text);
	}
}

/*
 * Which inputs the plan needs. Detects an installed host that asks for NVIDIA's download again, an input a change builds with and the
 * plan never asks for, and a display input asked for while the host display is off.
 */
static void test_needed(void)
{
	char root[GS_PATH_MAX];
	struct gs_install_opts o;
	struct gs_plan p;
	int rc;

	/* A host set up by this version, no flags: nothing is needed, whether the driver is on the host or not. */
	make_host("w-installed", D, 1, root, sizeof(root));
	for (int present = 0; present < 2; present++) {
		read_facts(root, 1);
		F->driver_present = present;
		F->installed_kind = GS_INSTALLED_050;
		config_of(&F->cfg, "bdfs=0000:04:00.0\n");
		F->cfg.present = 1;
		no_flags(&o);
		rc = plan(&o, &p);
		CHECK(rc == 0 && !p.in[GS_PIN_HOST_RUN].needed && !p.in[GS_PIN_COMPANION].needed && !p.in[GS_PIN_NVKMS].needed,
		      "an installed host with no flag needs no input (driver present %d): %d %d %d", present, p.in[GS_PIN_HOST_RUN].needed,
		      p.in[GS_PIN_COMPANION].needed, p.in[GS_PIN_NVKMS].needed);
	}
	/* A change flag on it needs what the change builds with: --display=boot-gpu needs the Linux driver package and the source. */
	read_facts(root, 1);
	F->driver_present = 1;
	F->installed_kind = GS_INSTALLED_050;
	config_of(&F->cfg, "bdfs=0000:04:00.0\ndisplay=off\n");
	F->cfg.present = 1;
	F->in[GS_PIN_COMPANION].kept = 1;
	no_flags(&o);
	o.display_set = 1;
	o.display = GS_DISPLAY_BOOT_GPU;
	rc = plan(&o, &p);
	CHECK(rc == 0 && p.in[GS_PIN_COMPANION].needed && p.in[GS_PIN_NVKMS].needed && !p.in[GS_PIN_HOST_RUN].needed,
	      "--display on an installed host needs the display inputs: %d %d %d", p.in[GS_PIN_HOST_RUN].needed, p.in[GS_PIN_COMPANION].needed,
	      p.in[GS_PIN_NVKMS].needed);

	/* A fresh host without the driver needs NVIDIA's download; nobody to ask: the command names --vgpu-bundle once. */
	make_host("w-fresh", D, 1, root, sizeof(root));
	read_facts(root, 0);
	F->driver_present = 0;
	no_flags(&o);
	o.host_cuda_set = o.host_cuda = 1;
	rc = plan(&o, &p);
	CHECK(rc != 0 && p.in[GS_PIN_HOST_RUN].how == GS_HOW_ASK && p.in[GS_PIN_COMPANION].how == GS_HOW_ASK && contains(p.needs, "--vgpu-bundle PATH") &&
	      !contains(strstr(p.needs, "--vgpu-bundle PATH") + 1, "--vgpu-bundle PATH") && !contains(p.needs, "--host-driver") &&
	      !contains(p.needs, "--linux-driver"), "a fresh host without NVIDIA's driver needs the download: rc=%d %s", rc, p.needs);

	/*
	 * A fresh host whose boot display card could take the display build: the host display is off by default (D147), so no display
	 * input is needed; --display=boot-gpu needs both. Detects a fresh plan that still downloads the display inputs, or a flag that misses them.
	 */
	read_facts(root, 1);
	F->driver_present = 1;
	F->in[GS_PIN_COMPANION].kept = 1;
	no_flags(&o);
	rc = plan(&o, &p);
	CHECK(rc == 0 && !p.display_on && !p.in[GS_PIN_COMPANION].needed && !p.in[GS_PIN_NVKMS].needed && !p.in[GS_PIN_HOST_RUN].needed,
	      "a fresh boot display card needs no display input by default: rc=%d on %d, %d %d %d", rc, p.display_on, p.in[GS_PIN_HOST_RUN].needed,
	      p.in[GS_PIN_COMPANION].needed, p.in[GS_PIN_NVKMS].needed);
	o.display_set = 1;
	o.display = GS_DISPLAY_BOOT_GPU;
	o.nvkms_source = "/in/nvkms.tar.gz";
	rc = plan(&o, &p);
	CHECK(p.display_on && p.in[GS_PIN_COMPANION].needed && p.in[GS_PIN_NVKMS].how == GS_HOW_FLAG && !p.in[GS_PIN_HOST_RUN].needed,
	      "a fresh boot display card with --display=boot-gpu needs the display inputs: rc=%d %d %d %d", rc, p.in[GS_PIN_HOST_RUN].needed,
	      p.in[GS_PIN_COMPANION].needed, p.in[GS_PIN_NVKMS].how);

	/* Host CUDA is off by default, even with the Linux driver package kept; --host-cuda turns it on. */
	read_facts(root, 1);
	F->driver_present = 1;
	F->in[GS_PIN_COMPANION].kept = 1;
	no_flags(&o);
	rc = plan(&o, &p);
	CHECK(rc == 0 && !p.host_cuda, "a kept Linux driver package: host CUDA stays off by default (%d)", p.host_cuda);
	o.host_cuda_set = 1;
	o.host_cuda = 1;
	rc = plan(&o, &p);
	CHECK(rc == 0 && p.host_cuda && p.in[GS_PIN_COMPANION].needed, "--host-cuda turns it on (%d)", p.host_cuda);

	/* Host display is off by default, and display=boot-gpu is on only for the boot display GPU: a card that is not, with both display inputs kept, stays off. */
	make_host("w-notboot", D, 0, root, sizeof(root));
	read_facts(root, 1);
	F->driver_present = 1;
	F->in[GS_PIN_COMPANION].kept = 1;
	F->in[GS_PIN_NVKMS].kept = 1;
	no_flags(&o);
	rc = plan(&o, &p);
	CHECK(rc == 0 && !p.display_on, "a GPU that is not the boot display: no host display by default (%d)", p.display_on);
}

/*
 * NVIDIA's vGPU software download in the plan. Detects: a download that does not supply the host driver and the Linux driver package,
 * guest drivers planned with the guest tools off, the printed command naming the temporary files instead of the download, the steps
 * getting --vgpu-bundle (setup unpacks it itself).
 */
static void test_bundle_plan(void)
{
	static const char zip[] = "/x/NVIDIA-GRID-Linux-KVM-580.159.01-580.159.03-582.53.zip";
	char root[GS_PATH_MAX], flags[GS_PLAN_FLAGS_MAX];
	struct gs_install_opts o, a;
	struct gs_plan p;
	int rc;

	make_host("b-fresh", D, 1, root, sizeof(root));
	read_facts(root, 1);
	F->driver_present = 0;
	gs_copy(F->bundle, sizeof(F->bundle), zip);
	gs_copy(F->bundle_ver[0], sizeof(F->bundle_ver[0]), "580.159.01");
	gs_copy(F->bundle_ver[1], sizeof(F->bundle_ver[1]), "580.159.03");
	gs_copy(F->bundle_ver[2], sizeof(F->bundle_ver[2]), "582.53");
	no_flags(&o);
	o.host_cuda_set = o.host_cuda = 1;
	rc = plan(&o, &p);
	CHECK(rc == 0 && p.in[GS_PIN_HOST_RUN].how == GS_HOW_BUNDLE && !p.in[GS_PIN_HOST_RUN].path[0] && p.in[GS_PIN_COMPANION].how == GS_HOW_BUNDLE,
	      "the download supplies the host driver and the Linux driver package: %d %d", p.in[GS_PIN_HOST_RUN].how, p.in[GS_PIN_COMPANION].how);
	CHECK(p.guest_lin.how == GS_HOW_BUNDLE && !strcmp(p.guest_lin.version, "580.159.03") && p.guest_win.how == GS_HOW_BUNDLE &&
	      !strcmp(p.guest_win.version, "582.53") && !strcmp(p.bundle, zip), "and both guest drivers: %s %s", p.guest_lin.version, p.guest_win.version);
	gs_plan_flags(&p, &o, flags, sizeof(flags));
	CHECK(contains(flags, "--vgpu-bundle /x/NVIDIA-GRID-Linux-KVM-") && !contains(flags, "--host-driver") && !contains(flags, "--linux-driver"),
	      "the command names the download: %s", flags);
	gs_plan_to_opts(&p, &o, &a);
	CHECK(!a.bundle && !a.driver_file && !a.windows_driver, "the steps get the files setup unpacks, not the download");

	/* Guest tools off: no guest driver is planned, and the download still gives the host driver. */
	no_flags(&o);
	o.guest_set = o.guest_off = 1;
	rc = plan(&o, &p);
	CHECK(rc == 0 && !p.guest_lin.how && !p.guest_win.how && p.in[GS_PIN_HOST_RUN].how == GS_HOW_BUNDLE, "guest tools off: no guest drivers");
}

/*
 * D147: the host display is off by default on every GPU, including the boot display GPU, and setup warns before confirmation when
 * the boot display GPU is selected with the display off. Each case names the failure it detects.
 */
static void test_host_display_default(void)
{
	char root[GS_PATH_MAX], flags[GS_PLAN_FLAGS_MAX], cfgtext[8192], nocfg[GS_PATH_MAX], cfg[GS_PATH_MAX], pm[GS_PATH_MAX], *out;
	struct gs_install_opts o, emitted;
	struct gs_plan p;
	struct gs_config c;
	int rc;

	make_host("hd-boot", D, GS_ADA, root, sizeof(root));
	gs_pathf(nocfg, sizeof(nocfg), "%s/no-config", root);
	gs_pathf(cfg, sizeof(cfg), "%s/config", root);

	/* A fresh plan: console off, the command has no --display, the config written says display=off. Detects a default that draws on a vGPU card. */
	read_facts(root, 0);
	F->driver_present = 1;
	no_flags(&o);
	rc = plan(&o, &p);
	gs_plan_flags(&p, &o, flags, sizeof(flags));
	gs_config_defaults(&c);
	gs_plan_to_config(&p, &c);
	gs_config_render(&c, cfgtext, sizeof(cfgtext));
	CHECK(rc == 0 && p.display == GS_DISPLAY_OFF && !p.display_on && !p.desktop_on && !contains(flags, "--display") &&
	      contains(cfgtext, "\ndisplay=off\n"), "fresh boot display GPU: host display off: rc=%d display %d on %d [%s]\n%s", rc, p.display, p.display_on,
	      flags, cfgtext);

	/* --display=boot-gpu reaches the command, the options and the config. Detects the value dropped as "the default" (it is not). */
	o.display_set = 1;
	o.display = GS_DISPLAY_BOOT_GPU;
	F->in[GS_PIN_COMPANION].kept = 1; /* the display build's inputs are kept: this case is about the setting, not the downloads */
	o.nvkms_source = root;
	rc = plan(&o, &p);
	gs_plan_flags(&p, &o, flags, sizeof(flags));
	gs_plan_to_opts(&p, NULL, &emitted);
	gs_config_defaults(&c);
	gs_plan_to_config(&p, &c);
	gs_config_render(&c, cfgtext, sizeof(cfgtext));
	CHECK(rc == 0 && p.display_on && contains(flags, "--display=boot-gpu") && emitted.display_set && emitted.display == GS_DISPLAY_BOOT_GPU &&
	      contains(cfgtext, "\ndisplay=boot-gpu\n"), "--display=boot-gpu is carried: rc=%d on %d [%s] set %d display %d\n%s", rc, p.display_on, flags,
	      emitted.display_set, emitted.display, cfgtext);

	/* An installed host whose config says display=boot-gpu keeps its console and has nothing to change. Detects an upgrade that turns it off. */
	read_facts(root, 0);
	F->driver_present = 1;
	F->installed_kind = GS_INSTALLED_050;
	config_of(&F->cfg, "bdfs=0000:04:00.0\ndisplay=boot-gpu\nhost_desktop=on\n");
	F->cfg.present = 1;
	no_flags(&o);
	rc = plan(&o, &p);
	CHECK(rc == 0 && p.display == GS_DISPLAY_BOOT_GPU && p.display_on && p.desktop_on && p.kind == GS_PLAN_NONE && !p.delta.display,
	      "installed display=boot-gpu keeps the console, no change: rc=%d display %d on %d kind %d delta %d", rc, p.display, p.display_on, p.kind,
	      p.delta.display);
	/*
	 * host_desktop=on needs display=boot-gpu: --display=off alone is refused and names both ways out; with --host-desktop=off it is
	 * accepted. Detects a config written with the desktop on and the console off, which the next command refuses to read.
	 */
	o.display_set = 1;
	o.display = GS_DISPLAY_OFF;
	rc = plan(&o, &p);
	CHECK(rc != 0 && p.refused && contains(p.refusal, "--host-desktop=on needs --display=boot-gpu") &&
	      contains(p.refusal, "Add --display=boot-gpu, or give --host-desktop=off. Nothing changed."),
	      "--display=off beside host_desktop=on is refused: rc=%d %s", rc, p.refusal);
	o.host_desktop_set = 1;
	o.host_desktop = GS_DESKTOP_OFF;
	rc = plan(&o, &p);
	CHECK(rc == 0 && !p.refused && !p.display_on && !p.desktop_on, "--display=off --host-desktop=off is accepted: rc=%d %s", rc, p.refusal);

	/*
	 * setup's plan on a fresh host: "Host console off" and the "Host screen" warning before confirmation, with the way in over SSH, the
	 * command naming the running file (geforce-sriov is not on PATH yet), and without the host display notice. Detects a boot display
	 * GPU going dark with no word to the user.
	 */
	setup_write_config = NULL;
	setup_opts(&o, NULL);
	gs_addr_parse("0000:04:00.0", &o.devices[0]);
	run_setup(root, "\nnone\n", &o, 1, nocfg, NULL, &out);
	CHECK(contains(out, "  Host console     off ") &&
	      contains(out, "  Host screen      0000:04:00.0 shows the host's screen, and the host display is off for it") &&
	      contains(out, "Reach this host over SSH.\n") &&
	      contains(out, " setup --display=boot-gpu. NVIDIA does not officially support a host display on a vGPU card. " GS_HOST_DISPLAY_MEMORY "\n") &&
	      !contains(out, "less stable") && !contains(out, "sudo geforce-sriov setup --display=boot-gpu") &&
	      !contains(out, GS_HOST_DISPLAY_NOTICE "\n                   " GS_HOST_DISPLAY_MEMORY) && strstr(out, "Host screen") < strstr(out, "Proceed"),
	      "setup plan, fresh boot display GPU: console off and the warning before confirmation: %s", out);
	free(out);

	/* On Proxmox VE the warning names the web interface. Detects a Proxmox user told only about SSH. */
	gs_pathf(pm, sizeof(pm), "%s/usr/share/perl5/PVE", root);
	gs_mkdir_p(pm, 0755);
	gs_pathf(pm, sizeof(pm), "%s/usr/share/perl5/PVE/QemuServer.pm", root);
	writef(pm, "1;\n");
	run_setup(root, "\nnone\n", &o, 1, nocfg, NULL, &out);
	CHECK(contains(out, "Reach this host over SSH or the Proxmox VE web interface (https://<this host's address>:8006).\n"),
	      "setup plan on Proxmox VE: the web interface is named: %s", out);
	free(out);

	/*
	 * With --display=boot-gpu: no warning, and the host display notice with the video memory sentence next to it. Detects a warning for a
	 * screen that stays on, and a host display turned on without saying it takes video memory the largest vGPU types need.
	 */
	o.display_set = 1;
	o.display = GS_DISPLAY_BOOT_GPU;
	run_setup(root, "\nnone\n", &o, 1, nocfg, NULL, &out);
	CHECK(!contains(out, "Host screen") && contains(out, GS_HOST_DISPLAY_NOTICE "\n                   " GS_HOST_DISPLAY_MEMORY "\n"),
	      "setup plan with --display=boot-gpu: the notice and the memory sentence, no warning: %s", out);
	free(out);

	/* The plan with nobody to ask (D118) prints the warning too. Detects a warning shown only on a terminal. */
	writef(cfg, "bdfs=0000:04:00.0\ndisplay=off\n");
	stamp_installed(root);
	setup_opts(&o, NULL);
	gs_addr_parse("0000:04:00.0", &o.devices[0]);
	o.ncard = 1;
	o.card[0].pf = o.devices[0];
	o.card[0].vfs = 2;
	{
		struct gs_host h;
		struct gs_setup_host s;
		int pipefd[2];
		pid_t pid;

		memset(&h, 0, sizeof(h));
		h.sys = h.proc = h.state_dir = h.run_dir = h.root = root;
		h.run = setup_runner;
		h.capture = setup_capture;
		memset(&s, 0, sizeof(s));
		s.h = &h;
		s.in = -1;
		s.driver_present = 1;
		s.config = cfg;
		s.plan_only = 1;
		if (pipe(pipefd))
			die("pipe");
		pid = fork();
		if (pid < 0)
			die("fork");
		if (pid == 0) {
			int r;

			dup2(pipefd[1], 1);
			dup2(pipefd[1], 2);
			close(pipefd[0]);
			unsetenv("DESTDIR");
			r = gs_setup(&s, &o);
			fflush(stdout);
			fflush(stderr);
			_exit(r);
		}
		close(pipefd[1]);
		rc = collect(pipefd[0], pid, &out);
	}
	CHECK(rc == GS_EXIT_REFUSED && contains(out, "  Host screen      0000:04:00.0 shows the host's screen") && contains(out, "Nothing changed."),
	      "setup plan with nobody to ask: the warning is printed: rc=%d %s", rc, out);
	free(out);
}

/* What a change costs: one setting changed at a time, and the power cycles the table of the design says. Detects a cost that does not match the steps. */
static void test_costs(void)
{
	char root[GS_PATH_MAX];
	struct gs_install_opts o;
	struct gs_plan before, after;
	struct gs_plan_change rows[16];
	struct { const char *what; unsigned cycles; int install, activate; } want[] = {
		{ "vfs", 1, 1, 1 }, { "type", 0, 0, 1 },
		/* The scheduler: NVIDIA's RmPVMRL is read when its module loads, so a reboot; with no VF typed (sched_now), nvidia-smi sets it now. */
		{ "sched", 1, 1, 0 }, { "sched-now", 0, 1, 1 },
	};

	make_host("k-ada", D, -1, root, sizeof(root));
	read_facts(root, 0);
	F->driver_present = 1;
	for (size_t i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
		unsigned int n, cycles;
		int install = 0, activate = 0;

		no_flags(&o);
		plan(&o, &before);
		if (strcmp(want[i].what, "vfs") == 0) {
			o.ncard = 1;
			gs_addr_parse("0000:04:00.0", &o.card[0].pf);
			o.card[0].vfs = 2;
		} else if (strcmp(want[i].what, "type") == 0) {
			o.ncard = 1;
			gs_addr_parse("0000:04:00.0", &o.card[0].pf);
			o.card[0].type = 1519;
		} else {
			o.sched_set = 1;
			o.sched.policy = GS_SCHED_EQUAL_SHARE;
			F->cards[0].sched_now = strcmp(want[i].what, "sched-now") == 0;
		}
		plan(&o, &after);
		F->cards[0].sched_now = 0;
		n = gs_plan_changes(&before, &after, rows, 16);
		cycles = gs_plan_cycles(rows, n);
		for (unsigned k = 0; k < n; k++) {
			install |= rows[k].step_install;
			activate |= rows[k].step_activate;
		}
		CHECK(n == 1 && cycles == want[i].cycles && install == want[i].install && activate == want[i].activate,
		      "cost of %s: %u rows, %u cycles, steps install=%d activate=%d", want[i].what, n, cycles, install, activate);
	}
	no_flags(&o);
	plan(&o, &before);
	CHECK(gs_plan_changes(&before, &before, rows, 16) == 0, "no change costs nothing");
}

/*
 * D183: host CUDA turned on gives an Ada card host use, which the build's ada-placement row follows: one change row for the card,
 * a rebuild and a reboot, and the row back when it goes off. A Blackwell-only host gets no such row. Detects host CUDA flipped on an
 * Ada host without the rebuild (the loaded driver keeps the old placement), or the row shown for a card that has no Ada rows.
 */
static void test_ada_host_change(void)
{
	static const char on_row[] = "Ada memory placement of 0000:04:00.0: each VM takes free memory, because the host uses this card; "
				     "NVIDIA's driver is built again, then a reboot";
	static const char off_row[] = "Ada memory placement of 0000:04:00.0: NVIDIA's fixed slot for each VM, because the host no longer uses "
				      "this card; NVIDIA's driver is built again, then a reboot";
	char root[GS_PATH_MAX];
	struct gs_install_opts o;
	struct gs_plan off, on;
	struct gs_plan_change rows[16];

	for (int bw = 0; bw < 2; bw++) {
		unsigned n, cycles = 0;
		int found = 0, other = 0;

		make_host(bw ? "k-bw-cuda" : "k-ada-cuda", bw ? B : D, -1, root, sizeof(root));
		read_facts(root, 0);
		F->driver_present = 1;
		F->in[GS_PIN_COMPANION].kept = 1;
		no_flags(&o);
		CHECK(plan(&o, &off) == 0 && !off.host_cuda, "%s: host CUDA off: %s", bw ? "Blackwell" : "Ada", off.refusal);
		o.host_cuda_set = 1;
		o.host_cuda = 1;
		CHECK(plan(&o, &on) == 0 && on.host_cuda, "%s: host CUDA on: %s", bw ? "Blackwell" : "Ada", on.refusal);
		n = gs_plan_changes(&off, &on, rows, 16);
		for (unsigned k = 0; k < n; k++) {
			found += strcmp(rows[k].what, on_row) == 0;
			other += !!contains(rows[k].what, "Ada memory placement");
			if (strcmp(rows[k].what, on_row) == 0)
				cycles = rows[k].cycles;
		}
		CHECK(found == !bw && other == !bw && (bw || cycles == 1), "%s, host CUDA turned on: %d placement rows (%d exact), cycles %u",
		      bw ? "Blackwell only: no placement row" : "Ada: one placement row with a rebuild and a reboot", other, found, cycles);
		n = gs_plan_changes(&on, &off, rows, 16);
		found = other = 0;
		for (unsigned k = 0; k < n; k++) {
			found += strcmp(rows[k].what, off_row) == 0;
			other += !!contains(rows[k].what, "Ada memory placement");
		}
		CHECK(found == !bw && other == !bw, "%s, host CUDA turned off: %d placement rows (%d exact)",
		      bw ? "Blackwell only: no placement row" : "Ada: the row back to NVIDIA's fixed slots", other, found);
	}
}

/*
 * A type change on a host whose VFs carry the old type: setup prices it as one row, applied by `activate` with the VMs stopped, and
 * no power cycle (the activation zeroes the stopped VFs itself). Detects a typed host that is priced as a power cycle or a VF count change.
 */
static void test_type_change_typed(void)
{
	char root[GS_PATH_MAX], rel[128];
	struct gs_install_opts o;
	struct gs_plan before, after;
	struct gs_plan_change rows[16];
	unsigned n;

	make_host("k-typed", D, -1, root, sizeof(root));
	sim_enable_vfs("0000:04:00.0");
	for (unsigned i = 4; i <= 7; i++) {
		snprintf(rel, sizeof(rel), "bus/pci/devices/0000:04:00.%u/nvidia/current_vgpu_type", i);
		sim_writef(rel, "942\n");
	}
	read_facts(root, 0);
	F->driver_present = 1;
	F->installed_kind = GS_INSTALLED_050;
	config_of(&F->cfg, "bdfs=0000:04:00.0\ntype.0000:04:00.0=942\n");
	F->cfg.present = 1;
	no_flags(&o);
	plan(&o, &before);
	o.ncard = 1;
	gs_addr_parse("0000:04:00.0", &o.card[0].pf);
	o.card[0].type = 941;
	plan(&o, &after);
	n = gs_plan_changes(&before, &after, rows, 16);
	CHECK(n == 1 && contains(rows[0].what, "vGPU type of 0000:04:00.0 (942 to 941): stop its VMs; activate applies it, no reboot") &&
	      rows[0].cycles == 0 && rows[0].stop_vms && rows[0].step_activate && !rows[0].step_install && gs_plan_cycles(rows, n) == 0,
	      "a type change on a typed host: %u rows, '%s', cycles %u", n, n ? rows[0].what : "", n ? rows[0].cycles : 0);
	/*
	 * --type ADDRESS=default: the key goes and the card's default type (D167) applies again. Detects the removal lost between the
	 * flag, the options of the install step and the config, or a type key left behind.
	 */
	o.card[0].type = 0;
	o.card[0].clear_type = 1;
	plan(&o, &after);
	CHECK(!after.refused && after.ncards == 1 && !after.card[0].type_set, "back to the default type: %s", after.refusal);
	{
		struct gs_install_opts step;
		struct gs_config cfg = F->cfg;
		char text[4096];

		gs_plan_to_opts(&after, &o, &step);
		CHECK(step.ncard == 1 && step.card[0].clear_type && !step.card[0].type, "the install step takes --type 0000:04:00.0=default: %u cards",
		      step.ncard);
		gs_plan_to_config(&after, &cfg);
		gs_config_render(&cfg, text, sizeof(text));
		CHECK(!contains(text, "type.0000:04:00.0"), "the config keeps no type key:\n%s", text);
	}
}

/* ---- the invariants over every host --------------------------------------------------------------------------------- */

static unsigned long hosts_checked, plans_checked, roundtrips, settled, installed_runs;

static const char *subset_flags(unsigned int gens, unsigned int mask, char *buf, size_t len)
{
	buf[0] = '\0';
	for (int g = 0; g < 3; g++)
		if ((gens & (1u << g)) && (mask & (1u << g)))
			snprintf(buf + strlen(buf), len - strlen(buf), "--device %s ", pf_bdf[g]);
	return buf;
}

static void check_plan(const char *name, int kind, int tty, const struct gs_install_opts *flags)
{
	struct gs_plan p, p2;
	struct gs_config cfg;
	char text[16384], why[128];
	int rc = plan(flags, &p);
	unsigned int ask_inputs = 0;

	plans_checked++;
	for (int k = 0; k < GS_PIN_COUNT; k++)
		ask_inputs += p.in[k].needed && p.in[k].how == GS_HOW_ASK;

	/* 2. Validity: every card the flags name is selected, whatever its generation; every refusal says what to do. */
	CHECK(p.refused || p.ncards == flags->ndevices || !flags->ndevices, "[%s] %u cards selected of the %u named", name, p.ncards, flags->ndevices);
	CHECK(!p.refused || p.refusal[0] || p.needs[0], "[%s] a refusal with no words", name);
	CHECK((rc != 0) == (p.refused != 0), "[%s] the return value and the refusal agree", name);

	/* 6. No question without a terminal. */
	if (!tty) {
		CHECK(p.prompts_needed == 0, "[%s] no terminal, %u questions", name, p.prompts_needed);
		CHECK(!p.needs[0] || p.refused, "[%s] flags are named but the plan is not refused", name);
	}

	/* 3. The VF bounds, from the one resolver. */
	for (unsigned int i = 0; i < p.ncards; i++) {
		const struct gs_plan_card *c = &p.card[i];

		if (!c->entry)
			continue;
		CHECK(c->vfs >= 1 && c->vfs <= c->vfs_max && c->vfs_max <= gs_generation_vf_ceiling(c->entry->generation), "[%s] %s: vfs %u, max %u, ceiling %u", name,
		      c->pf.str, c->vfs, c->vfs_max, gs_generation_vf_ceiling(c->entry->generation));
		if (kind == GS_INSTALLED_NONE && !flags->ncard && !flags->vfs)
			CHECK(c->vfs == (GS_DEFAULT_VFS < c->vfs_max ? GS_DEFAULT_VFS : c->vfs_max),
			      "[%s] %s: the default is the table's or the most the card presents", name, c->pf.str);
		{
			const struct gs_card *fc = NULL;

			for (unsigned int k = 0; k < F->ncards; k++)
				if (strcmp(F->cards[k].card.pf.str, c->pf.str) == 0)
					fc = &F->cards[k].card;
			/* A card whose table is not known has no default type yet (D167), unless a type is chosen. */
			CHECK(c->type >= 1 || (fc && !fc->ntypes), "[%s] %s has no vGPU type though its table is known", name, c->pf.str);
		}
	}

	/* 5. The common path: one question with a terminal, none without. */
	if (kind == GS_INSTALLED_NONE && !p.refused && !ask_inputs && !p.d3cold_ask && !p.license_ask)
		CHECK(p.prompts_needed == (tty ? 1u : 0u), "[%s] the common path asks %u", name, p.prompts_needed);

	/* 11. The config of a plan parses, and parses to the plan's cards. */
	if (!p.refused && p.ncards) {
		struct gs_config back;
		char err[200], again[16384];
		int n1, n2;

		gs_config_defaults(&cfg);
		if (kind != GS_INSTALLED_NONE)
			cfg = F->cfg;
		gs_plan_to_config(&p, &cfg);
		n1 = gs_config_render(&cfg, text, sizeof(text));
		CHECK(n1 > 0 && gs_config_parse(text, (size_t)n1, &back, err, sizeof(err)) == 0, "[%s] the plan's config does not parse: %s\n%s", name, err, text);
		n2 = n1 > 0 ? gs_config_render(&back, again, sizeof(again)) : -1;
		CHECK(n1 == n2 && memcmp(text, again, (size_t)n1) == 0, "[%s] the plan's config does not render the same after a parse", name);
		CHECK(back.nbdfs == p.ncards, "[%s] the config has %u cards, the plan %u", name, back.nbdfs, p.ncards);
	}

	/* 7. Round trip on a fresh host: the printed command builds the same plan. */
	if (kind == GS_INSTALLED_NONE && !p.refused && p.ncards) {
		struct gs_install_opts e;
		int was_tty = F->tty;

		gs_plan_emit_opts(&p, flags, &e);
		F->tty = 0;
		rc = plan(&e, &p2);
		F->tty = was_tty;
		roundtrips++;
		CHECK(rc == 0 || p.license_ask || p.d3cold_ask || ask_inputs, "[%s] the printed command is refused: %s | %s", name, p2.refusal, p2.needs);
		if (rc == 0 && !ask_inputs)
			CHECK(gs_plan_same(&p, &p2, why, sizeof(why)), "[%s] the printed command builds another plan: %s differs", name, why);
	}

	/* 8. A settled host: what the plan implies, installed, plans as none. */
	if (kind == GS_INSTALLED_050 && !p.refused && p.ncards) {
		struct gs_config now = F->cfg;
		struct gs_config saved = F->cfg;
		struct gs_install_opts none;

		gs_plan_to_config(&p, &now);
		F->cfg = now;
		no_flags(&none);
		rc = plan(&none, &p2);
		F->cfg = saved;
		settled++;
		CHECK(rc == 0 && p2.kind == GS_PLAN_NONE, "[%s] the plan applied, setup again: kind %d rc %d %s", name, p2.kind, rc, p2.refusal);

		/*
		 * The printed command, run on the host it set up: what setup then passes to install is taken by the installed copy.
		 * Detects a printed option the installed copy refuses although its value is the one installed.
		 */
		{
			struct gs_install_opts e, d;
			char bad[256], inert[256];
			int was_tty = F->tty;

			gs_plan_emit_opts(&p, flags, &e);
			F->cfg = now;
			F->tty = 0;
			rc = plan(&e, &p2);
			F->tty = was_tty;
			F->cfg = saved;
			if (rc == 0) {
				gs_plan_to_opts(&p2, &e, &d);
				installed_runs++;
				gs_installed_copy_takes(&d, &now, bad, sizeof(bad), inert, sizeof(inert));
				CHECK(!bad[0], "[%s] the printed command on the installed host: the installed copy refuses %s", name, bad);
			}
		}
	}
}

static void test_property(void)
{
	for (unsigned int gens = 0; gens < 8; gens++) {
		for (int boot = -1; boot < 3; boot++) {
			char root[GS_PATH_MAX], nm[48];

			if (boot >= 0 && !(gens & (1u << boot)))
				continue;
			snprintf(nm, sizeof(nm), "p-%u-%d", gens, boot);
			make_host(nm, gens, boot, root, sizeof(root));
			for (int tty = 0; tty < 2; tty++) {
				read_facts(root, tty);
				for (int kind = GS_INSTALLED_NONE; kind <= GS_INSTALLED_050; kind++) {
					struct gs_config base_cfg;
					char cfgtext[256] = "";

					F->installed_kind = (enum gs_installed_kind)kind;
					gs_config_defaults(&base_cfg);
					if (kind != GS_INSTALLED_NONE) {
						/* Every card on the bus is the installed selection. */
						unsigned int n = 0;

						snprintf(cfgtext, sizeof(cfgtext), "bdfs=");
						for (int g = 0; g < 3; g++)
							if (gens & (1u << g))
								snprintf(cfgtext + strlen(cfgtext), sizeof(cfgtext) - strlen(cfgtext), "%s%s", n++ ? "," : "", pf_bdf[g]);
						if (!n)
							continue;
						snprintf(cfgtext + strlen(cfgtext), sizeof(cfgtext) - strlen(cfgtext), "\n");
						config_of(&base_cfg, cfgtext);
						base_cfg.present = 1;
					}
					F->cfg = base_cfg;
					for (unsigned int inputs = 0; inputs < 8; inputs++) {
						F->driver_present = inputs & 1;
						F->in[GS_PIN_COMPANION].kept = (inputs >> 1) & 1;
						F->in[GS_PIN_NVKMS].kept = (inputs >> 1) & 1;
						F->in[GS_PIN_COMPANION].fetchable = F->in[GS_PIN_NVKMS].fetchable = (inputs >> 2) & 1;
						gs_copy(F->bundle, sizeof(F->bundle), F->driver_present ? "" : "/x/NVIDIA-GRID-Linux-KVM-580.159.01-580.159.03-582.53.zip");
						/* --device subsets: none, then every non-empty subset of the cards. */
						for (unsigned int sub = 0; sub < (gens ? (1u << 3) : 1u); sub++) {
							struct gs_install_opts o;
							char host[320], fl[200];

							no_flags(&o);
							o.accept_nvidia_license = 1;
							if (sub) {
								unsigned int sel = sub & gens;

								if (!sel)
									continue;
								for (int g = 0; g < 3; g++)
									if (sel & (1u << g))
										gs_addr_parse(pf_bdf[g], &o.devices[o.ndevices++]);
							}
							fl[0] = '\0';
							subset_flags(gens, sub, fl, sizeof(fl));
							host_name(host, sizeof(host), gens, boot, kind, tty, inputs, fl);
							check_plan(host, kind, tty, &o);
						}
						hosts_checked++;
					}
				}
			}
		}
	}
	CHECK(plans_checked > 1500 && roundtrips > 150 && settled > 50 && installed_runs > 50,
	      "the sweep reached what it checks: %lu plans, %lu round trips, %lu settled hosts, %lu installed-host runs", plans_checked,
	      roundtrips, settled, installed_runs);
}

/* ---- what a person sees: the VF count, the type labels, what counts as installed ------------------------------------------- */

/* A Blackwell card that reads TotalVFs 1 is offered the 4 VFs the package presents: the plan shows 4 and allows up to 4. */
static void test_blackwell_offered_four(void)
{
	char root[GS_PATH_MAX];
	struct gs_install_opts o;
	struct gs_plan p;
	struct gs_card *bc;

	make_host("c-bwfour", B, -1, root, sizeof(root));
	read_facts(root, 0);
	F->driver_present = 1;
	bc = &F->cards[0].card;
	bc->has_sriov = 1;
	bc->totalvfs = bc->hw_totalvfs = 1;
	no_flags(&o);
	plan(&o, &p);
	CHECK(p.card[0].vfs == 4 && p.card[0].vfs_max == GS_VFS_MAX, "Blackwell reading TotalVFs 1: the plan offers the default 4: vfs %u of at most %u", p.card[0].vfs,
	      p.card[0].vfs_max);
}

/* The plan names a type by its size, and the card's table decides which IDs Customise accepts. */
static void test_type_labels(void)
{
	char root[GS_PATH_MAX], list[256], label[64];
	struct gs_install_opts o;
	struct gs_plan p;
	struct gs_card *c;

	make_host("c-labels", D, -1, root, sizeof(root));
	read_facts(root, 0);
	F->driver_present = 1;
	c = &F->cards[0].card;
	CHECK(gs_card_type_offered(c, 1, 0) && gs_card_type_list(c, 0, list, sizeof(list)) == 0,
	      "without a type table every ID is accepted and no list is made");
	c->ntypes = 2;
	c->placeable_mib = 12288;
	c->types[0] = (struct gs_vtype){ 942, 3072, 4, 1, 0 };
	c->types[1] = (struct gs_vtype){ 943, 6144, 2, 1, 0 };
	no_flags(&o);
	plan(&o, &p);
	gs_card_type_label(c, 942, label, sizeof(label));
	CHECK(strcmp(p.card[0].type_label, label) == 0 && contains(label, "942") && contains(label, "3 GiB"), "the plan shows the type by size: '%s'",
	      p.card[0].type_label);
	CHECK(gs_card_type_list(c, 0, list, sizeof(list)) == 2 && contains(list, "type 943 (6 GiB)") && gs_card_type_offered(c, 943, 0) &&
	      !gs_card_type_offered(c, 1, 0), "the types the card fits are listed and others are not accepted: '%s'", list);
	/* With a VF count the user chose, only the types that hold that many are listed and accepted (the plan refuses the others). */
	CHECK(gs_card_type_list(c, 3, list, sizeof(list)) == 1 && contains(list, "type 942") && !contains(list, "943") && gs_card_type_offered(c, 942, 3) &&
	      !gs_card_type_offered(c, 943, 3) && gs_card_type_offered(c, 943, 2), "a type holding 2 VFs is not offered for 3: '%s'", list);
	c->types[1].fb_mib = 24576;
	CHECK(gs_card_type_list(c, 0, list, sizeof(list)) == 1 && !gs_card_type_offered(c, 943, 0), "a type bigger than the card's memory is not offered: '%s'",
	      list);
}

/*
 * The size question lists only the types the card's own memory holds (memory.total), on every generation, also when the
 * table lists a larger card's grid and no placeable memory (a 16 GiB Blackwell card was offered up to 96 GiB).
 */
static void test_type_list_fits_memory(void)
{
	static const unsigned gens[] = { GS_AMPERE, GS_ADA, GS_BLACKWELL };

	for (size_t g = 0; g < sizeof(gens) / sizeof(gens[0]); g++) {
		struct gs_card c;
		char list[512];

		memset(&c, 0, sizeof(c));
		for (size_t i = 0; i < GS_DEVICE_COUNT && !c.entry; i++)
			if (gs_devices[i].generation == gens[g])
				c.entry = &gs_devices[i];
		c.ntypes = 3;
		c.types[0] = (struct gs_vtype){ 101, 2048, 8, 1, 0 };
		c.types[1] = (struct gs_vtype){ 102, 20480, 1, 1, 0 };
		c.types[2] = (struct gs_vtype){ 103, 98304, 1, 1, 0 };
		c.fb_total_mib = 16303;
		CHECK(c.entry && gs_card_type_list(&c, 0, list, sizeof(list)) == 1 && contains(list, "type 101 (2 GiB)") && gs_card_type_offered(&c, 101, 0) &&
		      !gs_card_type_offered(&c, 102, 0) && !gs_card_type_offered(&c, 103, 0),
		      "[%s] a card of 16303 MiB lists only the sizes it holds: '%s'", gs_generation_name(gens[g]), list);
		c.fb_total_mib = 0;
		CHECK(gs_card_type_list(&c, 0, list, sizeof(list)) == 3, "[%s] with its memory unknown every type is listed: '%s'", gs_generation_name(gens[g]), list);
	}
}

/*
 * The VF count times the type's size against the card's memory (memory.total in whole GiB), on every generation. Measured (BENCH-ADA
 * finding 1): the 12 GiB Ada (memory.total 12282 MiB, its table the 48 GiB RTX 6000 Ada's: 8Q holds 6) with 4 VFs took the 8 GiB 8Q,
 * and each VM got 2688 MiB; the 16 GiB Blackwell (16311 MiB) with 2 VFs gave each VM the whole 8 GiB DC-8Q.
 * Detects: the Ada's 4 VFs of 8Q accepted at a count the user set, or the refusal not naming the count that fits and the reboot it needs;
 * the default count not lowered to the 1 VF 8Q fits; and the Blackwell's 2 VFs of DC-8Q refused (memory.total over 8192 is 1).
 */
static void test_count_times_size(void)
{
	char root[GS_PATH_MAX];
	struct gs_install_opts o;
	struct gs_plan p;
	struct gs_card *c;
	int rc;

	CHECK(gs_card_mem_mib(12282) == 12288 && gs_card_mem_mib(16311) == 16384 && gs_card_mem_mib(8192) == 8192 && gs_card_mem_mib(0) == 0,
	      "memory.total in whole GiB: %u %u", gs_card_mem_mib(12282), gs_card_mem_mib(16311));
	make_host("c-ada12", D, -1, root, sizeof(root));
	read_facts(root, 0);
	F->driver_present = 1;
	F->installed_kind = GS_INSTALLED_050;
	config_of(&F->cfg, "bdfs=0000:04:00.0\nvfs.0000:04:00.0=4\n");
	F->cfg.present = 1;
	c = &F->cards[0].card;
	c->ntypes = 2;
	c->types[0] = (struct gs_vtype){ 942, 2048, 24, 1, 0 };
	c->types[1] = (struct gs_vtype){ 946, 8192, 6, 1, 0 };
	c->fb_total_mib = 12282;
	no_flags(&o);
	o.ncard = 1;
	gs_addr_parse("0000:04:00.0", &o.card[0].pf);
	o.card[0].type = 946;
	rc = plan(&o, &p);
	CHECK(rc != 0 && contains(p.refusal, "0000:04:00.0: type 946 (8 GiB) holds 1 VF in this card's memory, fewer than the 4 VFs chosen: "
					    "set vfs.0000:04:00.0=1, which takes effect at the next reboot, or choose a smaller type"),
	      "Ada 12 GiB, vfs set to 4, --type 946: refused naming 1 VF and the reboot: rc=%d %s", rc, p.refusal);
	o.card[0].type = 942;
	rc = plan(&o, &p);
	CHECK(rc == 0 && !p.refused && p.card[0].vfs == 4, "Ada 12 GiB, 4 VFs of the 2 GiB 942 fit: rc=%d vfs %u %s", rc, p.card[0].vfs, p.refusal);
	config_of(&F->cfg, "bdfs=0000:04:00.0\n");
	o.card[0].type = 946;
	rc = plan(&o, &p);
	CHECK(rc == 0 && !p.refused && p.card[0].vfs == 1, "Ada 12 GiB, the default count with --type 946: lowered to 1: rc=%d vfs %u %s", rc,
	      p.card[0].vfs, p.refusal);

	make_host("c-bw16", B, -1, root, sizeof(root));
	read_facts(root, 0);
	F->driver_present = 1;
	F->installed_kind = GS_INSTALLED_050;
	config_of(&F->cfg, "bdfs=0000:05:00.0\nvfs.0000:05:00.0=2\n");
	F->cfg.present = 1;
	c = &F->cards[0].card;
	c->has_sriov = 1;
	c->totalvfs = c->hw_totalvfs = 1;
	c->ntypes = 1;
	c->types[0] = (struct gs_vtype){ 1525, 8192, 12, 1, 0 };
	c->fb_total_mib = 16311;
	no_flags(&o);
	o.ncard = 1;
	gs_addr_parse("0000:05:00.0", &o.card[0].pf);
	o.card[0].type = 1525;
	rc = plan(&o, &p);
	CHECK(rc == 0 && !p.refused && p.card[0].vfs == 2, "Blackwell 16 GiB, 2 VFs of the 8 GiB 1525: accepted: rc=%d vfs %u %s", rc, p.card[0].vfs,
	      p.refusal);
	config_of(&F->cfg, "bdfs=0000:05:00.0\nvfs.0000:05:00.0=3\n");
	rc = plan(&o, &p);
	CHECK(rc != 0 && contains(p.refusal, "holds 2 VFs in this card's memory, fewer than the 3 VFs chosen: set vfs.0000:05:00.0=2"),
	      "Blackwell 16 GiB, 3 VFs of 1525: refused naming 2: rc=%d %s", rc, p.refusal);
}

/* What `journalctl -u nvidia-vgpu-mgr -b -o short -r` printed on the test host (newest first): two starts of 03:00.5 with 946, one of 04:00.3. */
static int mgr_capture(const char *const argv[], char *out, size_t len)
{
	if (strcmp(argv[0], "journalctl") != 0)
		return 1;
	gs_copy(out, len,
		"Nov 27 14:59:00 pve nvidia-vgpu-mgr[1196495]: notice: vmiop_log: (0x0): Framebuffer: 0xa8000000\n"
		"Nov 27 14:59:00 pve nvidia-vgpu-mgr[1196495]: notice: vmiop_log: (0x0): detected a VF at 0:3:0.5\n"
		"Nov 27 14:59:00 pve nvidia-vgpu-mgr[1196495]: notice: vmiop_env_log: (0x0): Received start call from nvidia-vgpu-vfio module: mdev uuid "
		"30303030-303a-3a33-3030-2e3500000000 GPU PCI id 00:03:00.5 config params vgpu_type_id=946,\n"
		"Nov 27 13:54:40 pve nvidia-vgpu-mgr[407849]: notice: vmiop_log: (0x0): Framebuffer: 0x1e8000000\n"
		"Nov 27 13:54:40 pve nvidia-vgpu-mgr[407849]: notice: vmiop_env_log: (0x0): Received start call from nvidia-vgpu-vfio module: mdev uuid "
		"30303030-303a-3a34-3030-2e3300000000 GPU PCI id 00:04:00.3 config params vgpu_type_id=1525,\n"
		"Nov 27 12:31:31 pve nvidia-vgpu-mgr[100000]: notice: vmiop_log: (0x0): Framebuffer: 0x1e8000000\n"
		"Nov 27 12:31:31 pve nvidia-vgpu-mgr[100000]: notice: vmiop_env_log: (0x0): Received start call from nvidia-vgpu-vfio module: mdev uuid "
		"30303030-303a-3a33-3030-2e3500000000 GPU PCI id 00:03:00.5 config params vgpu_type_id=946,\n");
	return 0;
}

/*
 * The frame buffer each VF delivered, read back from the vGPU manager's log, against the type's own (vgpuConfig.xml <framebuffer>).
 * Detects: a short VF taken for a full one (the Ada's 2688 MiB of 8Q's 7808), an older start read over the newest, a full VF reported
 * (the Blackwell's 7808 of DC-8Q), and advice that is not the size the VF delivers (a VF count does not size an Ada VM by itself).
 */
static void test_delivered_framebuffer(void)
{
	static const char xml[] = "<vgpuTypes><vgpuType id=\"946\" name=\"NVIDIA RTX6000-Ada-8Q\"><profileSize>0x200000000</profileSize>"
				  "<framebuffer>0x1e8000000</framebuffer></vgpuType><vgpuType id=\"1525\" name=\"NVIDIA RTX Pro 6000 Blackwell DC-8Q\">"
				  "<profileSize>0x200000000</profileSize><framebuffer>0x1E8000000</framebuffer></vgpuType></vgpuTypes>";
	struct gs_host h;
	struct gs_vf_fb fb[8];
	struct gs_addr ada, ada5, bw, bw3;
	char line[768];
	unsigned int n;

	memset(&h, 0, sizeof(h));
	h.capture = mgr_capture;
	gs_addr_parse("0000:03:00.0", &ada);
	gs_addr_parse("0000:03:00.5", &ada5);
	gs_addr_parse("0000:04:00.0", &bw);
	gs_addr_parse("0000:04:00.3", &bw3);
	n = gs_mgr_framebuffers(&h, fb, 8);
	CHECK(n == 2 && !strcmp(fb[0].vf.str, "0000:03:00.5") && fb[0].type == 946 && fb[0].mib == 2688 && !strcmp(fb[1].vf.str, "0000:04:00.3") &&
	      fb[1].mib == 7808, "the newest start of each VF: %u: %s %u %u MiB", n, n ? fb[0].vf.str : "", n ? fb[0].type : 0, n ? fb[0].mib : 0);
	CHECK(gs_vf_fb_line(fb, n, xml, &ada, &ada5, 946, line, sizeof(line)) &&
	      contains(line, "0000:03:00.5 (VF of 0000:03:00.0): its VM got 2688 MiB of video memory at its last start, less than the 7808 MiB of vGPU type 946") &&
	      contains(line, "Choose a type whose frame buffer is at most 2688 MiB with type.0000:03:00.0=ID") && !contains(line, "vfs."),
	      "the Ada VF is short, and the advice is a type of at most what it got: '%s'", line);
	CHECK(!gs_vf_fb_line(fb, n, xml, &bw, &bw3, 1525, line, sizeof(line)), "the Blackwell VF got the whole DC-8Q: no line");
	CHECK(!gs_vf_fb_line(fb, n, xml, &ada, &ada5, 942, line, sizeof(line)), "a start with another type than the VF's now: no line");
}

/* nvidia-smi as on BENCH-ADA's host, whose libnvidia-ml.so.1 was another version than the loaded module's. */
static int nvml_mismatch_capture(const char *const argv[], char *out, size_t len)
{
	(void)argv;
	gs_copy(out, len, "Failed to initialize NVML: Driver/library version mismatch\nNVML library version: 595.91\n");
	return 18;
}

/*
 * Detects: a host whose nvidia-smi cannot read the GPU's memory planned with no word, so the type sizes were never checked (BENCH-ADA:
 * an 8 GiB type on the 12 GiB Ada with 4 VFs went through), or the reason lost. The plan says it once, with nvidia-smi's own reason.
 */
static void test_setup_memory_unread(void)
{
	char root[GS_PATH_MAX];
	struct gs_host h;
	struct gs_setup_host s;
	struct gs_install_opts o;
	struct gs_plan p;
	struct gs_card c;
	char line[256];

	make_host("c-nvml", D, -1, root, sizeof(root));
	stamp_installed(root);
	memset(&h, 0, sizeof(h));
	h.sys = h.proc = h.state_dir = h.run_dir = h.root = root;
	h.capture = nvml_mismatch_capture;
	memset(&s, 0, sizeof(s));
	s.h = &h;
	s.in = -1;
	no_flags(&o);
	unsetenv("DESTDIR");
	gs_plan_facts_read(&s, &o, F);
	F->driver_present = 1;
	CHECK(!strcmp(F->cards[0].card.driver, "nvidia") && !F->cards[0].card.fb_total_mib &&
	      !strcmp(F->cards[0].card.mem_unread, "Failed to initialize NVML: Driver/library version mismatch"),
	      "setup keeps nvidia-smi's reason: driver %s, %u MiB, '%s'", F->cards[0].card.driver, F->cards[0].card.fb_total_mib, F->cards[0].card.mem_unread);
	plan(&o, &p);
	CHECK(!p.refused, "an unread memory refuses nothing: %s", p.refusal);
	/* Activation's read keeps the reason in this boot's record, and check and status (which never run nvidia-smi) load it. */
	c = F->cards[0].card;
	CHECK(gs_card_types_read(&h, &c) == 0, "no table from a failing nvidia-smi");
	memset(c.mem_unread, 0, sizeof(c.mem_unread));
	gs_card_types_load(&h, &c);
	CHECK(!strcmp(c.mem_unread, "Failed to initialize NVML: Driver/library version mismatch"), "the record keeps the reason: '%s'", c.mem_unread);
	/* check and status say one sentence. */
	memset(&c, 0, sizeof(c));
	snprintf(c.mem_unread, sizeof(c.mem_unread), "Failed to initialize NVML: Driver/library version mismatch");
	CHECK(gs_card_unread_line(&c, line, sizeof(line)) &&
	      !strcmp(line, "could not read the GPU's memory with nvidia-smi: Failed to initialize NVML: Driver/library version mismatch; type sizes were not checked"),
	      "the one sentence: '%s'", line);
	c.ntypes = 1;
	c.fb_total_mib = 12282;
	CHECK(!gs_card_unread_line(&c, line, sizeof(line)), "table and memory known: no sentence");
}

/* A config file alone is no install; the install stamp of this version makes the host an installed one. */
static void test_installed_needs_stamp(void)
{
	char root[GS_PATH_MAX], cfg[GS_PATH_MAX];

	make_host("c-stamp", D, -1, root, sizeof(root));
	gs_pathf(cfg, sizeof(cfg), "%s/config", root);
	writef(cfg, "bdfs=0000:04:00.0\nvfs=3\n");
	setenv(GS_CONFIG_ENV, cfg, 1);
	read_facts(root, 0);
	CHECK(F->installed_kind == GS_INSTALLED_NONE, "a config alone, as an uninstall of another version leaves it: not installed (%d)", F->installed_kind);
	stamp_installed(root);
	read_facts(root, 0);
	CHECK(F->installed_kind == GS_INSTALLED_050 && F->cfg.vfs == 3, "the config and this version's stamp: installed (%d)", F->installed_kind);
	/* Detects: NVIDIA's download named on a settled host planned as nothing to do, so the setup command the host CUDA and
	 * desktop lines print would not install the libraries. */
	{
		struct gs_install_opts o;
		struct gs_plan p;

		F->driver_present = 1;
		no_flags(&o);
		plan(&o, &p);
		CHECK(p.kind == GS_PLAN_NONE, "settled host without flags: nothing to do (%d)", p.kind);
		o.bundle = "/x/NVIDIA-GRID-Linux-KVM-580.159.01-580.159.03-582.53.zip";
		gs_copy(F->bundle, sizeof(F->bundle), o.bundle);
		plan(&o, &p);
		CHECK(p.kind == GS_PLAN_CHANGE, "settled host with --vgpu-bundle: a run that installs from it (%d)", p.kind);
	}
	unsetenv(GS_CONFIG_ENV);
}

/* nvidia-smi as the fit read asks it: memory.total of the card, 8151 MiB (an 8 GiB card). */
static int fit_capture(const char *const argv[], char *out, size_t len)
{
	for (unsigned i = 0; argv[i]; i++)
		if (strcmp(argv[i], "--query-gpu=memory.total") == 0)
			return gs_copy(out, len, "8151\n"), 0;
	return 1;
}

/* The 2bb5/204e section of a vgpuConfig.xml that offers DC-3Q (NVIDIA's count 32): the identity's rows setup reads. */
#define BW_PGPU_1519 "<pgpu><devId vendorId=\"0x10de\" deviceId=\"0x2BB5\" subsystemVendorId=\"0x10de\" subsystemId=\"0x204E\"/>" \
		     "<supportedVgpu vgpuId=\"1519\"><maxVgpus>32</maxVgpus></supportedVgpu></pgpu>"

/*
 * The fitted default count at setup. Detects: a first install whose memory and type size are known left at 4 VFs (the first boot would leave
 * VFs without a type), the fitted count shown but not written as the card's own count, a count the user chose above what fits
 * accepted, and a count written when the memory is not known (no driver bound): then the plan says the first boot makes 4.
 */
static void test_setup_fit(void)
{
	char root[GS_PATH_MAX], xml[GS_PATH_MAX], flags[GS_PLAN_FLAGS_MAX];
	struct gs_host h;
	struct gs_setup_host s;
	struct gs_install_opts o;
	struct gs_plan p;
	struct gs_config cfg;

	make_host("c-fit", B, -1, root, sizeof(root));
	gs_pathf(xml, sizeof(xml), "%s/usr/share/nvidia/vgpu", root);
	gs_mkdir_p(xml, 0755);
	gs_pathf(xml, sizeof(xml), "%s/usr/share/nvidia/vgpu/vgpuConfig.xml", root);
	writef(xml, "<vgpuTypes><vgpuType id=\"1519\" name=\"NVIDIA RTX Pro 6000 Blackwell DC-3Q\" class=\"Quadro\">"
		    "<profileSize>0xc0000000</profileSize></vgpuType>" BW_PGPU_1519 "</vgpuTypes>\n");
	memset(&h, 0, sizeof(h));
	h.sys = h.proc = h.state_dir = h.run_dir = h.root = root;
	h.capture = fit_capture;
	memset(&s, 0, sizeof(s));
	s.h = &h;
	s.in = -1;
	no_flags(&o);
	unsetenv("DESTDIR");
	gs_plan_facts_read(&s, &o, F);
	F->driver_present = 1;
	CHECK(strcmp(F->cards[0].card.driver, "nvidia") == 0 && F->cards[0].card.fb_total_mib == 8151 &&
	      gs_card_type_instances(&F->cards[0].card, 1519) == 2, "the fit read: memory 8151 MiB, DC-3Q holds 2 (driver %s, %u MiB)",
	      F->cards[0].card.driver, F->cards[0].card.fb_total_mib);
	plan(&o, &p);
	gs_plan_flags(&p, NULL, flags, sizeof(flags));
	gs_config_defaults(&cfg);
	gs_plan_to_config(&p, &cfg);
	CHECK(!p.refused && p.card[0].vfs == 2 && p.card[0].vfs_fitted && contains(p.card[0].vfs_note, "fits 2 VMs") &&
	      contains(flags, "--vfs 0000:05:00.0=2") && gs_config_vfs_is_set(&cfg, "0000:05:00.0") && gs_config_vfs_for(&cfg, "0000:05:00.0") == 2,
	      "memory known: the plan shows 2 and writes vfs.0000:05:00.0=2 (vfs %u, note '%s', command '%s')", p.card[0].vfs, p.card[0].vfs_note, flags);
	o.vfs = 4;
	CHECK(plan(&o, &p) == -1 && contains(p.refusal, "set vfs.0000:05:00.0=2"), "a count of 4 the user chose is refused naming 2: '%s'", p.refusal);

	/* No driver bound: the memory is not known, so no count is written and the plan says the first boot makes 4. */
	h.capture = NULL;
	no_flags(&o);
	gs_plan_facts_read(&s, &o, F);
	F->driver_present = 1;
	plan(&o, &p);
	gs_config_defaults(&cfg);
	gs_plan_to_config(&p, &cfg);
	CHECK(!p.refused && p.card[0].vfs == 4 && !p.card[0].vfs_fitted && contains(p.card[0].vfs_note, "4 on the first boot") &&
	      !gs_config_vfs_is_set(&cfg, "0000:05:00.0"), "memory not known: 4, the one line, no count written ('%s')", p.card[0].vfs_note);

	/*
	 * No installed vgpuConfig.xml: the plan reads no package before confirmation, so the count stays the first boot's. Detects a
	 * NVIDIA download unpacked to read type sizes.
	 */
	{
		unlink(xml);
		h.capture = fit_capture;
		no_flags(&o);
		o.bundle = root;
		gs_plan_facts_read(&s, &o, F);
		F->driver_present = 1;
		plan(&o, &p);
		CHECK(!p.card[0].vfs_fitted && contains(p.card[0].vfs_note, "4 on the first boot"),
		      "no installed table: no sizes read from a download (vfs %u, '%s')", p.card[0].vfs, p.card[0].vfs_note);
	}
}

/* Setup --type N over two generations. Detects: --type N over two generations planned (one type ID cannot serve both), or the per-GPU form refused with it. */
static void test_type_mix(void)
{
	char root[GS_PATH_MAX];
	struct gs_install_opts o;
	struct gs_plan p;

	make_host("c-typemix", D | B, -1, root, sizeof(root));
	read_facts(root, 0);
	F->driver_present = 1;
	no_flags(&o);
	o.ndevices = 2;
	gs_addr_parse("0000:04:00.0", &o.devices[0]);
	gs_addr_parse("0000:05:00.0", &o.devices[1]);
	o.type = 942;
	CHECK(plan(&o, &p) == -1 && contains(p.refusal, "--type 942 would set one vGPU type on Ada (0000:04:00.0) and Blackwell (0000:05:00.0)") &&
	      contains(p.refusal, "--type ADDRESS=N"), "setup --type over Ada and Blackwell is refused: '%s'", p.refusal);
	o.type = 0;
	o.ncard = 1;
	gs_addr_parse("0000:04:00.0", &o.card[0].pf);
	o.card[0].type = 942;
	CHECK(plan(&o, &p) == 0 || !contains(p.refusal, "would set one vGPU type"), "--type 0000:04:00.0=942 is the per-GPU form: '%s'", p.refusal);
}

/* nvidia-smi as setup and the display memory check ask it: a 16 GB Blackwell (16039 MiB) whose host uses 9 MiB, no VM running. */
static int desk_capture(const char *const argv[], char *out, size_t len)
{
	for (unsigned i = 0; argv[i]; i++) {
		if (strcmp(argv[i], "--query-gpu=memory.total") == 0)
			return gs_copy(out, len, "16039\n"), 0;
		if (strcmp(argv[i], "--query-gpu=memory.total,memory.used") == 0)
			return gs_copy(out, len, "16039, 9\n"), 0;
	}
	return 1;
}

/* NVIDIA's vGPU software download as an unpacked folder under root, its path in out. */
static void bundle_dir(const char *root, char *out, size_t len)
{
	static const char *const files[] = { "Host_Drivers/NVIDIA-Linux-x86_64-580.1.1-vgpu-kvm.run",
					     "Guest_Drivers/NVIDIA-Linux-x86_64-580.1.2-grid.run",
					     "Guest_Drivers/581.10_grid_win10_win11_server2022_dch_64bit_international.exe" };
	char p[GS_PATH_MAX];

	gs_pathf(out, len, "%s/NVIDIA-GRID-Linux-KVM-580.1.1-580.1.2-581.10", root);
	for (unsigned i = 0; i < 3; i++) {
		gs_pathf(p, sizeof(p), "%s/%s", out, i ? "Guest_Drivers" : "Host_Drivers");
		gs_mkdir_p(p, 0755);
		gs_pathf(p, sizeof(p), "%s/%s", out, files[i]);
		writef(p, "x");
	}
}

/*
 * D172: setup's plan counts the host display's memory against the planned VMs. The measured case: two DC-8Q (7808 MiB frame buffer and
 * 320 MiB reserved each) on a 16 GB Blackwell that draws the host display; Xorg then found 414 MiB and did not start. Detects a plan that
 * shows the host display on and two DC-8Q VMs without the warning, a warning that refuses the plan, and a warning for one DC-8Q.
 */
static void test_setup_desk_memory(void)
{
	char root[GS_PATH_MAX], xml[GS_PATH_MAX], nocfg[GS_PATH_MAX], bundle[GS_PATH_MAX], *out;
	struct gs_install_opts o;
	struct gs_host h;
	struct gs_setup_host s;
	int rc;

	make_host("c-desk", B, GS_BLACKWELL, root, sizeof(root));
	gs_pathf(xml, sizeof(xml), "%s/usr/share/nvidia/vgpu", root);
	gs_mkdir_p(xml, 0755);
	gs_pathf(xml, sizeof(xml), "%s/usr/share/nvidia/vgpu/vgpuConfig.xml", root);
	writef(xml, "<vgpuTypes><vgpuType id=\"1525\" name=\"NVIDIA RTX Pro 6000 Blackwell DC-8Q\" class=\"Quadro\">"
		    "<profileSize>0x200000000</profileSize><framebuffer>0x1E8000000</framebuffer><fbReservation>0x14000000</fbReservation>"
		    "</vgpuType><pgpu><devId vendorId=\"0x10de\" deviceId=\"0x2BB5\" subsystemVendorId=\"0x10de\" subsystemId=\"0x204E\"/>"
		    "<supportedVgpu vgpuId=\"1525\"><maxVgpus>12</maxVgpus></supportedVgpu></pgpu></vgpuTypes>\n");
	memset(&h, 0, sizeof(h));
	h.sys = h.proc = h.state_dir = h.run_dir = h.root = root;
	h.run = setup_runner;
	h.capture = desk_capture;
	memset(&s, 0, sizeof(s));
	s.h = &h;
	s.in = -1;
	s.driver_present = 1;
	gs_pathf(nocfg, sizeof(nocfg), "%s/no-config", root);
	s.config = nocfg;
	s.plan_only = 1;
	bundle_dir(root, bundle, sizeof(bundle));
	for (unsigned vfs = 2; vfs >= 1; vfs--) {
		int pipefd[2];
		pid_t pid;

		setup_opts(&o, NULL);
		gs_addr_parse("0000:05:00.0", &o.devices[0]);
		o.display_set = 1;
		o.display = GS_DISPLAY_BOOT_GPU;
		o.bundle = bundle; /* the display build's inputs are given: this case is about the memory */
		o.nvkms_source = root;
		o.ncard = 1;
		o.card[0].pf = o.devices[0];
		o.card[0].vfs = vfs;
		o.card[0].type = 1525;
		if (pipe(pipefd))
			die("pipe");
		pid = fork();
		if (pid < 0)
			die("fork");
		if (pid == 0) {
			dup2(pipefd[1], 1);
			dup2(pipefd[1], 2);
			close(pipefd[0]);
			unsetenv("DESTDIR");
			_exit(gs_setup(&s, &o));
		}
		close(pipefd[1]);
		rc = collect(pipefd[0], pid, &out);
		if (vfs == 2)
			CHECK(rc == GS_EXIT_REFUSED && contains(out, "  Warning          0000:05:00.0: the host ") &&
			      contains(out, "2 VMs of vGPU type 1525 (8128 MiB each, frame buffer plus reserved memory) take 16256 MiB of the card's 16039 MiB, "
					    "which leaves it nothing") && contains(out, "Nothing changed.") && !contains(out, "refused"),
			      "two DC-8Q next to the host display: the plan warns and is not refused: rc=%d %s", rc, out);
		else
			CHECK(rc == GS_EXIT_REFUSED && contains(out, "Host console     on") && !contains(out, "  Warning  "),
			      "one DC-8Q leaves the host display room: no warning: rc=%d %s", rc, out);
		free(out);
	}
}

/*
 * D182: host CUDA runs on a GPU only under best effort. An Ada card at 04:00.0 and a Blackwell card at 05:00.0, no host display.
 * Detects host_cuda=on planned with every selected GPU under a share (host CUDA could then run nowhere), a refusal that does not name
 * the cards and both ways out, a refusal of one share beside a best effort GPU or with host CUDA off, setup's plan without the
 * warning for the share GPU or with one for the best effort GPU, and the config file accepting what setup refuses.
 */
static void test_host_cuda_sched(void)
{
	char root[GS_PATH_MAX], nocfg[GS_PATH_MAX], err[512], *out;
	struct gs_install_opts o;
	struct gs_plan p;
	struct gs_config c;
	int rc;

	make_host("hc-sched", D | B, -1, root, sizeof(root));
	gs_pathf(nocfg, sizeof(nocfg), "%s/no-config", root);
	read_facts(root, 0);
	F->driver_present = 1;
	F->in[GS_PIN_COMPANION].kept = 1;
	for (int k = 0; k < 4; k++) {
		/* k 0: equal share on both; 1: fixed share on 04, equal on 05; 2: equal share on 05 only; 3: equal on both, host CUDA off. */
		no_flags(&o);
		o.ndevices = 2;
		gs_addr_parse("0000:04:00.0", &o.devices[0]);
		gs_addr_parse("0000:05:00.0", &o.devices[1]);
		o.host_cuda_set = 1;
		o.host_cuda = k != 3;
		o.ncard = 2;
		gs_addr_parse("0000:04:00.0", &o.card[0].pf);
		gs_addr_parse("0000:05:00.0", &o.card[1].pf);
		o.card[0].sched_set = o.card[1].sched_set = 1;
		o.card[0].sched.policy = k == 1 ? GS_SCHED_FIXED_SHARE : k == 2 ? GS_SCHED_BEST_EFFORT : GS_SCHED_EQUAL_SHARE;
		o.card[1].sched.policy = GS_SCHED_EQUAL_SHARE;
		rc = plan(&o, &p);
		if (k < 2)
			CHECK(rc != 0 && contains(p.refusal, "--host-cuda=on, and every selected GPU (0000:04:00.0, 0000:05:00.0) uses equal or fixed share") &&
			      contains(p.refusal, "(for example --scheduler 0000:04:00.0=best-effort)") && contains(p.refusal, "(--host-cuda=off). Nothing changed."),
			      "host CUDA with a share on every GPU (%d): rc=%d %s", k, rc, p.refusal);
		else
			CHECK(rc == 0 && !p.refused, "%s: rc=%d %s", k == 2 ? "host CUDA with one best effort GPU" : "a share on every GPU, host CUDA off", rc,
			      p.refusal);
	}

	/* The config file: the same rule with the config keys. */
	gs_config_defaults(&c);
	{
		const char *all = "bdfs=0000:04:00.0\nhost_cuda=on\nscheduler=fixed-share\n";
		const char *one = "bdfs=0000:04:00.0,0000:05:00.0\nhost_cuda=on\nscheduler.0000:05:00.0=equal-share\n";
		const char *off = "bdfs=0000:04:00.0\nhost_cuda=off\nscheduler=equal-share\n";

		CHECK(gs_config_parse(all, strlen(all), &c, err, sizeof(err)) < 0 &&
		      contains(err, "host_cuda=on, and the selected GPU (0000:04:00.0) uses equal or fixed share") &&
		      contains(err, "Choose best effort for it (scheduler.0000:04:00.0=best-effort), or turn host CUDA off (host_cuda=off)"),
		      "config: host CUDA with fixed share on the only GPU: %s", err);
		CHECK(gs_config_parse(one, strlen(one), &c, err, sizeof(err)) == 0, "config: one share beside best effort: %s", err);
		CHECK(gs_config_parse(off, strlen(off), &c, err, sizeof(err)) == 0, "config: a share with host CUDA off: %s", err);
	}

	/* setup's plan warns for the share GPU only, and not with host CUDA off. */
	setup_write_config = NULL;
	for (int cuda = 1; cuda >= 0; cuda--) {
		setup_opts(&o, NULL);
		o.ndevices = 2;
		gs_addr_parse("0000:04:00.0", &o.devices[0]);
		gs_addr_parse("0000:05:00.0", &o.devices[1]);
		o.host_cuda_set = 1;
		o.host_cuda = cuda;
		o.ncard = 1;
		gs_addr_parse("0000:05:00.0", &o.card[0].pf);
		o.card[0].sched_set = 1;
		o.card[0].sched.policy = GS_SCHED_EQUAL_SHARE;
		run_setup(root, "\nnone\n", &o, 1, nocfg, NULL, &out);
		if (cuda)
			CHECK(contains(out, "  Warning          0000:05:00.0 uses equal share, and host CUDA is on: host CUDA does not run on this GPU while it uses "
					    "equal share (NVIDIA's scheduler then serves only the VMs). Host CUDA keeps working on the GPUs that use best effort\n") &&
			      !contains(out, "0000:04:00.0 uses ") && strstr(out, "Warning") < strstr(out, "Proceed"),
			      "setup plan: host CUDA warning for the equal share GPU only: %s", out);
		else
			CHECK(!contains(out, "host CUDA does not run"), "setup plan with host CUDA off: no warning: %s", out);
		free(out);
	}
}

int main(void)
{
	cli = getenv("GS_CLI");
	srcdir = getenv("GS_SRC");
	if (!cli || !srcdir) {
		fprintf(stderr, "set GS_CLI and GS_SRC (make check does)\n");
		return 2;
	}
	if (geteuid() == 0 && !getenv("GS_TEST_ALLOW_ROOT")) {
		fprintf(stderr, "test_plan: refusing to run as root\n");
		return 2;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	signal(SIGALRM, watchdog);
	alarm(300);
	gs_test_template(tmp, sizeof(tmp), "gs-plan-test.XXXXXX");
	if (!mkdtemp(tmp))
		die("mkdtemp");
	F = calloc(1, sizeof(*F));
	if (!F)
		die("calloc");
	set_section("cases");
	test_cases();
	set_section("mixed");
	test_mixed_plan();
	set_section("costs");
	test_costs();
	set_section("ada_host_change");
	test_ada_host_change();
	set_section("typed");
	test_type_change_typed();
	set_section("inputs");
	test_needed();
	test_bundle_plan();
	set_section("host display");
	test_host_display_default();
	set_section("host CUDA and the scheduler");
	test_host_cuda_sched();
	set_section("property");
	test_property();
	set_section("what a person sees");
	test_blackwell_offered_four();
	test_type_labels();
	test_type_list_fits_memory();
	test_count_times_size();
	test_delivered_framebuffer();
	test_setup_memory_unread();
	test_installed_needs_stamp();
	test_setup_fit();
	test_setup_desk_memory();
	test_type_mix();
	printf("test_plan: %d checks, %d failures, %d skipped\n", checks, failures, skips);
	if (!failures && !getenv("GS_TEST_KEEP"))
		rm_rf(tmp);
	return failures ? 1 : 0;
}
