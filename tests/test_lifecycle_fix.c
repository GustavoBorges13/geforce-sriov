// SPDX-License-Identifier: MIT
/*
 * The install, uninstall and setup lifecycle fixes of 0.5.0 (backups, exit classes, rollback, repeat commands, interrupted
 * display-manager stop, defaults). It reuses test_lifecycle.c whole (its simulated host and fixtures), renaming that file's
 * main(); a section is written like one there.
 */
#include <stdio.h>

#pragma GCC diagnostic ignored "-Wunused-function"
#define main lifecycle_main
int main(int argc, char **argv); /* lifecycle_main's prototype */
#include "test_lifecycle.c"
#undef main

/* A selection change from the installed copy leaves no previous copy behind, and uninstall removes one a killed run left. */
static void test_fix_prev_copies(void)
{
	static const char cfg[] = "bdfs=0000:03:00.0\n";
	const char *to[] = { "0000:04:00.0", "0000:03:00.0" };
	char *out, p[GS_PATH_MAX], dir[GS_PATH_MAX], file[GS_PATH_MAX], manifest[GS_PATH_MAX], sha[65];

	select_fixture("fix-select-prev", 0, -1, cfg);
	for (int k = 0; k < 2; k++) {
		sel_opts.devices[0] = (struct gs_addr){ 0 };
		gs_addr_parse(to[k], &sel_opts.devices[0]);
		sel_opts.ndevices = 1;
		CHECK(run_host(select_host, &out) == GS_EXIT_OK && contains(out, "installed "), "change %d: %s", k, out);
		free(out);
		gs_pathf(p, sizeof(p), "%s%s.gs-prev", sel_dest, GS_CONFIG_PATH);
		CHECK(!gs_exists(p), "change %d: no previous copy of the config", k);
		gs_pathf(p, sizeof(p), "%s%s.gs-prev", sel_dest, GS_SELECTION);
		CHECK(!gs_exists(p), "change %d: no previous copy of the record", k);
	}

	gs_pathf(dir, sizeof(dir), "%s/fix-uninstall-prev", tmp);
	gs_pathf(p, sizeof(p), "%s/state", dir);
	gs_mkdir_p(p, 0755);
	gs_pathf(file, sizeof(file), "%s/installed-file", dir);
	writef(file, "content\n");
	gs_pathf(p, sizeof(p), "%s.gs-prev", file);
	writef(p, "older\n");
	if (gs_sha256_file(file, sha))
		die(file);
	gs_pathf(manifest, sizeof(manifest), "%s/state/" GS_MANIFEST_NAME, dir);
	writef(manifest, "f %s %s\n", sha, file);
	gs_pathf(p, sizeof(p), "%s/modprobe.d", dir);
	gs_mkdir_p(p, 0755);
	un_manifest = manifest;
	un_modprobe = p;
	CHECK(run_host(uninstall_files_host, &out) == GS_EXIT_OK, "uninstall: %s", out);
	free(out);
	gs_pathf(p, sizeof(p), "%s.gs-prev", file);
	CHECK(!gs_exists(file) && !gs_exists(p), "uninstall removes the file and the previous copy a killed run left");
}

/* A signal while NVIDIA's installer runs waits until the display manager is started again, then takes effect. */
static void test_fix_dm_signal(void)
{
	char p[GS_PATH_MAX], ran[GS_PATH_MAX], state[GS_PATH_MAX], active[GS_PATH_MAX], *out, *text;
	static const char body[] = "#!/bin/sh\n[ \"$1\" != --extract-only ] || { mkdir -p \"$3/kernel\"; exit 0; }\n"
				   "kill -TERM $PPID\nexit 0\n";
	int rc;

	gs_pathf(p, sizeof(p), "%s/fixsig/given", tmp);
	gs_mkdir_p(p, 0755);
	gs_pathf(state, sizeof(state), "%s/fixsig/state", tmp);
	gs_pathf(pkg_base, sizeof(pkg_base), "%s/nvidia", state);
	gs_pathf(pkg_root, sizeof(pkg_root), "%s/fixsig/root", tmp);
	gs_pathf(ran, sizeof(ran), "%s/fixsig/ran", tmp);
	gs_pathf(pkg_calls, sizeof(pkg_calls), "%s/fixsig/calls", tmp);
	gs_pathf(active, sizeof(active), "%s/dm-active", pkg_root);
	/* An X server on the NVIDIA card's DRM node: the session that install stops the display manager for. */
	gs_pathf(p, sizeof(p), "%s/sys", pkg_root);
	desk_dev(p, "drm", "card1", "0000:03:00.0", "0x10de", "nvidia");
	gs_pathf(p, sizeof(p), "%s/proc/42", pkg_root);
	rm_rf(p);
	gs_pathf(p, sizeof(p), "%s/proc", pkg_root);
	desk_proc(p, "42", "Xorg", "/dev/dri/card1");
	writef(active, "%s", "1\n");
	gs_pathf(pkg_file, sizeof(pkg_file), "%s/fixsig/given/NVIDIA-Linux-x86_64-999.0.3-vgpu-kvm.run", tmp);
	writef(pkg_file, body);
	pkg_accept = 1;
	pkg_stop = 1;
	rc = run_host(package_host, &out);
	CHECK(rc != GS_EXIT_OK, "the signal ends the run (exit %d): %s", rc, out);
	free(out);
	text = slurp(pkg_calls);
	CHECK(text && pos_of(text, "systemctl start") > pos_of(text, "systemctl stop") && gs_exists(active),
	      "the display manager was started again before the run ended: %s", text ? text : "(no calls)");
	free(text);
	pkg_stop = 0;
	pkg_accept = 0;
}

/* install --device keeps every other key of the config: the D3cold consent stays. */
static void test_fix_device_keeps_d3cold(void)
{
	static const char cfg[] = "bdfs=0000:03:00.0\nd3cold=off\n";
	char *out, *text;

	select_fixture("fix-select-d3cold", 0, -1, cfg);
	sel_opts.devices[0] = (struct gs_addr){ 0 };
	gs_addr_parse("0000:04:00.0", &sel_opts.devices[0]);
	sel_opts.ndevices = 1;
	CHECK(run_host(select_host, &out) == GS_EXIT_OK && !contains(out, "consent"), "device change: %s", out);
	free(out);
	text = sel_file(GS_CONFIG_PATH);
	CHECK(contains(text, "bdfs=0000:04:00.0") && contains(text, "d3cold=off\n"), "the consent is still in the config: %s", text);
	free(text);
}

/* setup says which file the boot units read when GEFORCE_SRIOV_CONFIG names another, and that nothing changed. */
static void test_fix_setup_config_env(void)
{
	char root[GS_PATH_MAX], pkg[GS_PATH_MAX], cfg[GS_PATH_MAX], stamp[GS_PATH_MAX], *out;
	struct gs_install_opts o;

	snprintf(root, sizeof(root), "%s/fix-config-env", tmp);
	make_card(root, &topo_default, gpu_ada, 1, NULL);
	sim_reset(root);
	gs_pathf(pkg, sizeof(pkg), "%s/NVIDIA-Linux-x86_64-580.159.01-vgpu-kvm.run", root);
	writef(pkg, RUN_HEADER("580.159.01"));
	gs_pathf(cfg, sizeof(cfg), "%s/other-config", root);
	writef(cfg, "bdfs=0000:03:00.0\n");
	gs_pathf(stamp, sizeof(stamp), "%s%s", root, GS_FORMAT_PATH);
	gs_mkdir_p(strrchr(stamp, '/') ? (gs_pathf(pkg, sizeof(pkg), "%.*s", (int)(strrchr(stamp, '/') - stamp), stamp), pkg) : pkg, 0755);
	writef(stamp, GS_VERSION "\n");
	setup_opts(&o, pkg);
	setenv(GS_CONFIG_ENV, cfg, 1);
	CHECK(run_setup(root, NULL, &o, 0, NULL, NULL, &out) == GS_EXIT_REFUSED && contains(out, "boot units read only " GS_CONFIG_PATH) &&
	      contains(out, "Nothing changed") && contains(out, "unset " GS_CONFIG_ENV), "the refusal names the fixed path: %s", out);
	unsetenv(GS_CONFIG_ENV);
	free(out);
}

/* A key the parser accepts is not refused; one it refuses is told with the characters it accepts. */
static void test_fix_key_text(void)
{
	struct gs_config c;
	char err[256];

	CHECK(gs_config_parse("bdfs=0000:03:00.0\nvfs.0000:03:00.0=1\n", 36, &c, err, sizeof(err)) == 0, "a key with . and : parses: %s", err);
	CHECK(gs_config_parse("bdfs=0000:03:00.0\nbad-key=1\n", 28, &c, err, sizeof(err)) != 0 && contains(err, "key must match [a-z0-9_.:]+"),
	      "the error names the accepted characters: %s", err);
}

/* The first-run repeat command names the file that was run, not a program that is not on PATH yet. */
static void test_fix_repeat_program(void)
{
	char root[GS_PATH_MAX], pkg[GS_PATH_MAX], cfg[GS_PATH_MAX], *out;
	struct gs_install_opts o;

	consent_host("fix-repeat", "/dev/dri/card1", root, pkg, cfg, &o);
	CHECK(run_setup(root, "\nn\nn\nn\nn\nn\n", &o, 0, cfg, NULL, &out) == GS_EXIT_REFUSED && contains(out, "sudo /") &&
	      contains(out, " setup --no-prompt") && !contains(out, "sudo geforce-sriov setup"), "a no: the command names the running file: %s", out);
	free(out);
	sim.manager_active = 0;
}

/* A next-command text on an installed host says rebuild where only the build differs. */
static void test_fix_rebuild_text(void)
{
	char line[512], sys[GS_PATH_MAX], p[GS_PATH_MAX];
	struct gs_addr pf;

	snprintf(sys, sizeof(sys), "%s/fix-rebuild-text", tmp);
	/* one VF whose placement id is a number on a card the host uses: the loaded nvidia.ko lacks the Ada placement change */
	gs_addr_parse("0000:02:00.0", &pf);
	gs_pathf(p, sizeof(p), "%s/bus/pci/devices/0000:02:00.4/nvidia", sys);
	gs_mkdir_p(p, 0755);
	gs_pathf(p, sizeof(p), "%s/bus/pci/devices/0000:02:00.0", sys);
	gs_mkdir_p(p, 0755);
	gs_pathf(p, sizeof(p), "%s/bus/pci/devices/0000:02:00.4/nvidia/placement_id", sys);
	writef(p, "0\n");
	gs_pathf(p, sizeof(p), "%s/bus/pci/devices/0000:02:00.4/physfn", sys);
	link_to("../0000:02:00.0", p);
	gs_pathf(p, sizeof(p), "%s/bus/pci/devices/0000:02:00.0/virtfn0", sys);
	link_to("../0000:02:00.4", p);
	CHECK(gs_ada_placement_line(sys, &pf, 1, 1, line, sizeof(line)) == 0 && contains(line, "Run: sudo geforce-sriov rebuild, then reboot") &&
	      !contains(line, "geforce-sriov install"), "the placement line names rebuild: %s", line);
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
		fprintf(stderr, "test_lifecycle_fix: refusing to run as root\n");
		return 2;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	signal(SIGALRM, watchdog);
	alarm(120);
	gs_test_template(tmp, sizeof(tmp), "gs-lcfix-test.XXXXXX");
	if (!mkdtemp(tmp))
		die("mkdtemp");
	set_section("fix-prev-copies");
	test_fix_prev_copies();
	set_section("fix-dm-signal");
	test_fix_dm_signal();
	set_section("fix-device-keeps-d3cold");
	test_fix_device_keeps_d3cold();
	set_section("fix-setup-config-env");
	test_fix_setup_config_env();
	set_section("fix-key-text");
	test_fix_key_text();
	set_section("fix-repeat-program");
	test_fix_repeat_program();
	set_section("fix-rebuild-text");
	test_fix_rebuild_text();
	printf("test_lifecycle_fix: %d checks, %d failures, %d skipped\n", checks, failures, skips);
	if (!failures && !getenv("GS_TEST_KEEP"))
		rm_rf(tmp);
	return failures ? 1 : 0;
}
