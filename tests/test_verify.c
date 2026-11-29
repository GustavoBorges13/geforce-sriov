// SPDX-License-Identifier: MIT
/*
 * The host matrix and the properties behind `make verify` (tests/verify.sh).
 *
 * It reuses test_lifecycle.c whole (its simulated host, fixtures and runners), renaming that file's main():
 * a section here is written like one there. Two parts:
 *
 *   matrix  every host combination of cards (Ada, Blackwell, Ampere, and the pairs) with every
 *           selection the table lists: setup and status on a fixture root. One row is one line of `rows[]`.
 *   fit     the Blackwell VF count the livepatch presents never exceeds the count asked for or what the
 *           bridge window holds.
 */
#include <stdio.h>

#pragma GCC diagnostic ignored "-Wformat-overflow"
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
#define main lifecycle_main
#include "test_lifecycle.c"
#include "gs_vm.h"
#undef main

enum kind { NO, ADA, AMP, BW };

static const struct fx_fn *const fns03[] = { NULL, gpu_ada, gpu_ampere, gpu_bw_03 };
static const struct fx_fn *const fns04[] = { NULL, gpu_ada04, gpu_display, gpu_bw_04 };
static const char *const kind_name[] = { "-", "Ada", "Ampere", "Blackwell" };

/*
 * One host: the card in slot 03:00.0 and the one in slot 04:00.0, and the cards the config selects (bit 0: 03, bit 1: 04).
 * One driver serves every generation, so every combination is admitted, a selected Blackwell card beside an Ampere card included.
 */
struct row {
	enum kind c03, c04;
	unsigned int sel;
};

static const struct row rows[] = {
	{ ADA, NO, 1 },
	{ AMP, NO, 1 },
	{ BW, NO, 1 },
	{ ADA, BW, 3 },
	{ ADA, AMP, 3 },
	/* Detects: a Blackwell card beside an Ampere card refused (the old two-stack host could run one stack only). */
	{ AMP, BW, 3 },
	/* A card that is present but not selected does not take part. */
	{ AMP, BW, 2 },
};

static char *cfg_text(unsigned int sel)
{
	static char text[256];
	size_t n = 0;

	n += (size_t)snprintf(text + n, sizeof(text) - n, "bdfs=");
	for (unsigned int s = 0; s < 2; s++)
		if (sel & (1u << s))
			n += (size_t)snprintf(text + n, sizeof(text) - n, "%s0000:0%u:00.0", n > 5 ? "," : "", 3 + s);
	snprintf(text + n, sizeof(text) - n, "\n");
	return text;
}

/* A host of the row: the first card as one_card_host builds it, the second beside it. */
static void row_host(const char *name, const struct row *r, const char *config)
{
	const struct fx_fn *first = r->c03 ? fns03[r->c03] : fns04[r->c04];

	wka_host(name, first, config);
	if (r->c03 && r->c04)
		make_card(wka_root, &topo_display, fns04[r->c04], 0, "0/4");
}

static void row_name(const struct row *r, char *buf, size_t len)
{
	snprintf(buf, len, "%s+%s sel=%u", kind_name[r->c03], kind_name[r->c04], r->sel);
}

/* setup without a terminal on the row's host, with the devices the row selects; the steps it ran are in the setup log. */
static int row_setup(const struct row *r, const char *config, char **out)
{
	char pkg[GS_PATH_MAX], cfgp[GS_PATH_MAX];
	int rc;
	struct gs_install_opts o;

	gs_pathf(pkg, sizeof(pkg), "%s/NVIDIA-Linux-x86_64-580.159.01-vgpu-kvm.run", wka_root);
	writef(pkg, RUN_HEADER("580.159.01"));
	gs_pathf(cfgp, sizeof(cfgp), "%s/setup-config", wka_root);
	writef(cfgp, "%s", config);
	gs_pathf(setup_log, sizeof(setup_log), "%s/setup.log", wka_root);
	unlink(setup_log);
	setup_write_config = NULL;
	setup_opts(&o, pkg);
	o.ndevices = 0;
	for (unsigned int s = 0; s < 2; s++) {
		char bdf[16];

		if (!(r->sel & (1u << s)))
			continue;
		snprintf(bdf, sizeof(bdf), "0000:0%u:00.0", 3 + s);
		gs_addr_parse(bdf, &o.devices[o.ndevices++]);
	}
	setup_host_build = &wka_src;
	rc = run_setup(wka_root, NULL, &o, 0, cfgp, NULL, out);
	setup_host_build = NULL;
	return rc;
}

static void test_matrix(void)
{
	for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
		const struct row *r = &rows[i];
		const char *config = cfg_text(r->sel);
		char name[96], fx[GS_PATH_MAX], *out, *steps;
		int rc;

		row_name(r, name, sizeof(name));
		snprintf(fx, sizeof(fx), "vm-%zu", i);
		row_host(fx, r, config);
		/* Setup runs check, a dry run, install, activate and the check after it; it names the guest drivers, the same for every card. */
		rc = row_setup(r, config, &out);
		steps = slurp(setup_log);
		CHECK(rc == GS_EXIT_OK && steps && contains(steps, " check") && contains(steps, " install --dry-run") && contains(steps, " install ") &&
		      contains(steps, " activate"), "[%s] setup steps (exit %d): %s %s", name, rc, out, steps ? steps : "(no log)");
		free(steps);
		CHECK(contains(out, "Guest drivers (every GPU):\n  Linux ") &&
		      contains(out, "  These are the versions this release supports. Any guest driver from the same vGPU software release as the host driver works.\n"),
		      "[%s] setup names the one guest-driver list and the release rule:%s", name, out);
		free(out);
		/* Status on the installed host: no refusal of the selection. */
		rc = wks_status(wka_root, config, &wka_src, &out);
		CHECK(!contains(out, "the host needs") && !contains(out, "selection is refused"), "[%s] status (exit %d): %s", name, rc, out);
		free(out);
	}
}


/*
 * The Blackwell raise over generated inputs: the card's own TotalVFs hw, the count asked for, the prefetchable window the
 * bridge shows. Whatever the numbers, the count the livepatch presents is never above the count asked for, never a
 * lowering of the card's own count, fits the window (gs_resource_fit_assess() agrees), takes one VF more only when that
 * one does not fit, and never falls as the window grows.
 */
static void test_fit(void)
{
	static const unsigned int hws[] = { 1, 2, 4 };
	unsigned int raised[3] = { 0, 0, 0 };

	for (size_t h = 0; h < sizeof(hws) / sizeof(hws[0]); h++) {
		for (unsigned int want = 1; want <= GS_VFS_MAX; want++) {
			unsigned int prev = 0;

			for (unsigned int win = 16000; win <= 19200; win += 79) {
				char cfg[64];
				struct gs_bw_raise r;
				struct gs_host host = { .sys = NULL };
				struct gs_resource_fit fit;
				struct gs_card c;
				struct gs_addr pf;
				unsigned int count;

				snprintf(cfg, sizeof(cfg), "bdfs=0000:03:00.0\nvfs=%u\n", want);
				bwr_host("fit", cfg, hws[h], 2, 16416, win);
				bwr_eval(cfg, &r);
				count = r.state == GS_BW_RAISE ? r.count : hws[h];
				CHECK(count <= (want > hws[h] ? (want < gs_generation_vf_ceiling(GS_BLACKWELL) ? want : gs_generation_vf_ceiling(GS_BLACKWELL)) : hws[h]) && count >= hws[h] && count >= prev,
				      "hw=%u vfs=%u window=%u MiB: presents %u (previous window %u), state %d: %s", hws[h], want, win, count, prev, (int)r.state, r.why);
				prev = count;
				raised[h] += r.state == GS_BW_RAISE;
				if (r.state != GS_BW_RAISE)
					continue;
				host.sys = wka_root;
				gs_addr_parse("0000:03:00.0", &pf);
				gs_card_inspect(wka_root, &pf, &c);
				CHECK(gs_resource_fit_assess(&host, &c, r.count, &fit) == 0 && fit.state == GS_RESOURCE_FIT_OK,
				      "hw=%u vfs=%u window=%u MiB: %u VFs do not fit: %s", hws[h], want, win, r.count, fit.source);
				/* One VF more is refused for the address space unless the card's slot has no function left for it. */
				if (r.count < (want < gs_generation_vf_ceiling(GS_BLACKWELL) ? want : gs_generation_vf_ceiling(GS_BLACKWELL)) &&
				    gs_vf_geometry_check(r.count + 1, c.sriov_offset, c.sriov_stride, gs_card_slot_mask(&c)) == GS_GEOM_OK)
					CHECK(gs_resource_fit_assess(&host, &c, r.count + 1, &fit) == 0 && fit.state != GS_RESOURCE_FIT_OK,
					      "hw=%u vfs=%u window=%u MiB: %u VFs were refused but %u fit", hws[h], want, win, r.count, r.count + 1);
			}
		}
	}
	/* The sweep reaches the raise: a property that held because nothing was ever raised would prove nothing. */
	CHECK(raised[0] > 0, "the sweep raised no card (hw=1)");
}

/* Everything under root with its type, mode, link target and the digest of each file: two equal strings are two equal trees. */
static char *snapshot(const char *root)
{
	char cmd[GS_PATH_MAX + 256], *text = calloc(1, 1 << 20);
	size_t n = 0;
	FILE *p;

	snprintf(cmd, sizeof(cmd), "cd '%s' && { find . -printf '%%p %%y %%m %%l\\n' | LC_ALL=C sort; find . -type f -exec sha256sum {} + | LC_ALL=C sort -k2; }", root);
	p = popen(cmd, "r");
	if (!text || !p)
		die("snapshot");
	while (n < (1u << 20) - 1 && (n += fread(text + n, 1, (1u << 20) - 1 - n, p)) > 0 && !feof(p))
		;
	if (pclose(p))
		die("snapshot");
	return text;
}

/* The tree before and after, as `diff` shows it. */
static void snapshot_diff(const char *a, const char *b, char *out, size_t len)
{
	char pa[GS_PATH_MAX], pb[GS_PATH_MAX], cmd[2 * GS_PATH_MAX + 32], *text;
	FILE *p;
	size_t n;

	gs_pathf(pa, sizeof(pa), "%s/snap-a", tmp);
	gs_pathf(pb, sizeof(pb), "%s/snap-b", tmp);
	writef(pa, "%s", a);
	writef(pb, "%s", b);
	snprintf(cmd, sizeof(cmd), "diff '%s' '%s' | head -n 12", pa, pb);
	p = popen(cmd, "r");
	text = out;
	n = p ? fread(text, 1, len - 1, p) : 0;
	text[n] = '\0';
	if (p)
		pclose(p);
}
/* The manifest of a staged install with the root in front of each path: what uninstall reads on a host whose root is root. */
static void manifest_in_root(const char *root)
{
	char p[GS_PATH_MAX], line[2 * GS_PATH_MAX + 160], *old, *out, *save = NULL;
	size_t n = 0;

	gs_pathf(p, sizeof(p), "%s" GS_MANIFEST, root);
	old = slurp(p);
	out = calloc(1, 1 << 20);
	if (!old || !out)
		die(p);
	for (char *l = strtok_r(old, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
		char type, sha[130], path[GS_PATH_MAX];

		if (sscanf(l, "%c %129s %4095s", &type, sha, path) != 3)
			die(l);
		/*
		 * uninstall runs the driver step's script with --restore, as root, against the live host's state. Here the script is a
		 * stub that exits 0 (its digest is the manifest's), so no run touches this host; the restore itself is a live step.
		 */
		if (type == 'f' && strlen(path) > 21 && strcmp(path + strlen(path) - 21, "/geforce-sriov-driver") == 0) {
			char full[GS_PATH_MAX];

			gs_pathf(full, sizeof(full), "%s%s", root, path);
			writef(full, "%s", "#!/bin/sh\nexit 0\n");
			chmod(full, 0755);
			if (gs_sha256_file(full, sha))
				die(full);
		}
		snprintf(line, sizeof(line), "%c %s %s%s\n", type, sha, root, path);
		n += (size_t)snprintf(out + n, (1u << 20) - n, "%s", line);
	}
	writef(p, "%s", out);
	free(old);
	free(out);
}

/*
 * The package on a root of its own, with files beside it that are not the package's (a unit, a binary, a state directory):
 * install, install again (the same version), the installed copy refused, uninstall. The tree is the same after the
 * install and after the reinstall, and after the uninstall it is the tree before the install, file for file. The
 * uninstall is gs_uninstall_files() and the two directory steps of gs_cmd_uninstall(), on the manifest the install wrote;
 * the live steps (the driver step's --restore, systemctl, DKMS, the lock in /run, unloading) are not run: --restore is a stub.
 */
static void stage_cycle(const char *name, const char *config)
{
	char root[GS_PATH_MAX], p[GS_PATH_MAX], cfgdir[GS_PATH_MAX], state[GS_PATH_MAX], *before, *installed, *again, *after, *out, diff[2048];
	const char *installed_cli[] = { "install", NULL };
	const char *saved = cli;
	int rc;

	gs_pathf(root, sizeof(root), "%s/%s", tmp, name);
	/* A list of strings, not one literal with NULs inside: stepping by strlen() + 1 past the last one read a byte beyond the literal. */
	static const char *const dirs[] = { "etc/systemd/system", "usr/bin", "var/lib/other" };

	for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
		gs_pathf(p, sizeof(p), "%s/%s", root, dirs[i]);
		gs_mkdir_p(p, 0755);
	}
	gs_pathf(p, sizeof(p), "%s/etc/systemd/system/other.service", root);
	writef(p, "[Unit]\n");
	gs_pathf(p, sizeof(p), "%s/usr/bin/other", root);
	writef(p, "#!/bin/sh\n");
	gs_pathf(p, sizeof(p), "%s/var/lib/other/state", root);
	writef(p, "kept\n");
	if (config[0]) {
		gs_pathf(p, sizeof(p), "%s" GS_CONFIG_PATH, root);
		writef(p, "%s", config);
	}
	sim_reset(root);
	before = snapshot(root);

	stage_install(&out, root);
	free(out);
	installed = snapshot(root);
	CHECK(strcmp(before, installed) != 0, "[%s] the install put files on the root", name);
	stage_install(&out, root);
	free(out);
	again = snapshot(root);
	snapshot_diff(installed, again, diff, sizeof(diff));
	CHECK(strcmp(installed, again) == 0, "[%s] the same version installed again changes the tree:\n%s", name, diff);

	/* The installed copy run by a user: refused before anything is read or written. */
	gs_pathf(p, sizeof(p), "%s/usr/bin/geforce-sriov", root);
	cli = p;
	rc = run_cli(&out, NULL, installed_cli);
	cli = saved;
	CHECK(rc == GS_EXIT_REFUSED && contains(out, "install needs root"), "[%s] the installed copy as a user (exit %d): %s", name, rc, out);
	free(out);
	after = snapshot(root);
	CHECK(strcmp(again, after) == 0, "[%s] the refused install changed the tree", name);

	manifest_in_root(root);
	gs_pathf(p, sizeof(p), "%s" GS_MANIFEST, root);
	gs_pathf(state, sizeof(state), "%s" GS_STATE_DIR, root);
	gs_pathf(cfgdir, sizeof(cfgdir), "%s" GS_CONFIG_DIR, root);
	un_manifest = p;
	gs_pathf(diff, sizeof(diff), "%s/etc/modprobe.d", root);
	un_modprobe = diff;
	/* What the vm commands and --driver-file left in the state directory after the install. */
	{
		char kp[GS_PATH_MAX], bk[GS_PATH_MAX], nvd[GS_PATH_MAX], want[GS_PATH_MAX + 32];
		const char *rm_kept[] = { "rm", "-r", "--", bk, nvd, NULL };

		gs_pathf(kp, sizeof(kp), "%s/" GS_VM_SEEN_NAME, state);
		writef(kp, "proxmox:100 0000:03:00.4:1:0;\n");
		gs_pathf(bk, sizeof(bk), "%s/" GS_VM_BACKUPS_NAME, state);
		gs_mkdir_p(bk, 0700);
		gs_pathf(kp, sizeof(kp), "%s/proxmox-100-20261110.conf", bk);
		writef(kp, "hostpci0: 0000:03:00.4,mdev=nvidia-525\n");
		gs_pathf(nvd, sizeof(nvd), "%s/nvidia/580.159.01/nvidia-installer", state);
		gs_mkdir_p(nvd, 0755);
		gs_pathf(nvd, sizeof(nvd), "%s/nvidia", state);
		rc = run_host(uninstall_files_host, &out);
		CHECK(rc == GS_EXIT_OK, "[%s] uninstall (exit %d): %s", name, rc, out);
		gs_format_release(state, rc);
		gs_uninstall_empty_dirs(cfgdir, state);
		/* vm-seen is a record and goes; the two kept directories are named, with how to delete them, and are all that is left. */
		gs_pathf(kp, sizeof(kp), "%s/" GS_VM_SEEN_NAME, state);
		CHECK(!gs_exists(kp), "[%s] uninstall removes the vm-seen record", name);
		snprintf(want, sizeof(want), "kept %s/" GS_VM_BACKUPS_NAME "/", state);
		CHECK(contains(out, want) && contains(out, "`sudo rm -r ") && contains(out, "vm attach"), "[%s] uninstall names the VM backups it keeps: %s", name, out);
		snprintf(want, sizeof(want), "kept %s/nvidia/", state);
		CHECK(contains(out, want), "[%s] uninstall names the extraction it keeps: %s", name, out);
		CHECK(contains(out, "They are all that is left in"), "[%s] uninstall says nothing else is left: %s", name, out);
		free(out);
		gs_pathf(kp, sizeof(kp), "%s/proxmox-100-20261110.conf", bk);
		CHECK(gs_exists(kp), "[%s] the VM backup stays", name);
		CHECK(gs_run(rm_kept) == 0, "[%s] the printed rm -r removes the kept directories", name);
		CHECK(rmdir(state) == 0, "[%s] nothing else was left in the state directory", name);
	}
	free(after);
	after = snapshot(root);
	snapshot_diff(before, after, diff, sizeof(diff));
	CHECK(strcmp(before, after) == 0, "[%s] uninstall left the tree other than it was:\n%s", name, diff);

	/*
	 * Uninstall and install again: uninstall, reboot (the files on disk are all that a reboot keeps), install again with the flags the install of
	 * the first time had. Designed to detect: an uninstall that leaves the CLI or any installed file missing from the next install, an
	 * install that needs a flag the first one did not, and a second install that does not end in the tree the first one made.
	 */
	stage_install(&out, root);
	free(out);
	free(after);
	after = snapshot(root);
	gs_pathf(p, sizeof(p), "%s/usr/bin/geforce-sriov", root);
	CHECK(gs_exists(p), "[%s] the install after the uninstall puts the CLI back", name);
	snapshot_diff(installed, after, diff, sizeof(diff));
	CHECK(strcmp(installed, after) == 0, "[%s] the install after the uninstall does not end in the tree of the first install:\n%s", name, diff);
	free(before);
	free(installed);
	free(again);
	free(after);
}

static void test_stage(void)
{
	stage_cycle("stage", "");
	/* Detects: a key (scheduler, per-card count) that an install writes and the uninstall leaves behind, or a reinstall that changes. */
	stage_cycle("stage-keys", "bdfs=0000:03:00.0\nscheduler=equal-share\nvfs.0000:03:00.0=2\n");
}

int main(void)
{
	cli = getenv("GS_CLI");
	srcdir = getenv("GS_SRC");
	if (!cli || !srcdir) {
		fprintf(stderr, "set GS_CLI and GS_SRC (make verify does)\n");
		return 2;
	}
	if (geteuid() == 0 && !getenv("GS_TEST_ALLOW_ROOT")) {
		fprintf(stderr, "test_verify: refusing to run as root\n");
		return 2;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	signal(SIGALRM, watchdog);
	alarm(60);
	gs_test_template(tmp, sizeof(tmp), "gs-verify-test.XXXXXX");
	if (!mkdtemp(tmp))
		die("mkdtemp");
	set_section("matrix");
	test_matrix();
	set_section("fit");
	test_fit();
	set_section("stage");
	test_stage();
	printf("test_verify: %d checks, %d failures, %d skipped\n", checks, failures, skips);
	if (!failures && !getenv("GS_TEST_KEEP"))
		rm_rf(tmp);
	return failures ? 1 : 0;
}
