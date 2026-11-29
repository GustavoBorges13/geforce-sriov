// SPDX-License-Identifier: MIT
#include <assert.h>
#include <errno.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "gs_lifecycle.h"

/* The commands that change the host refuse without root before they read anything; these tests check the parse, as root would. */
static uid_t as_root(void) { return 0; }
#define geteuid as_root
int gs_cli_main(int argc, char **argv);
#define main gs_cli_main
#include "../src/main.c"
#undef main
#undef geteuid

/* CHECK evaluates its condition in every build, unlike assert under -DNDEBUG. */
static int failures;
#define CHECK(cond)                                                                    \
	do {                                                                           \
		if (!(cond)) {                                                         \
			failures++;                                                    \
			fprintf(stderr, "%s:%d: FAIL: %s\n", __FILE__, __LINE__, #cond); \
		}                                                                      \
	} while (0)

static struct gs_install_opts captured_install;
static struct gs_activate_opts captured_activate;
static struct gs_livepatch_opts captured_livepatch;
int gs_cmd_devices(void) { return 0; }
int gs_hostcheck(const struct gs_diag_opts *o, enum gs_hostcheck_mode m) { (void)o; (void)m; return 0; }
int gs_cmd_status(const struct gs_diag_opts *o) { (void)o; return 0; }
static struct gs_report_opts captured_report;
int gs_cmd_report(const struct gs_report_opts *o) { captured_report = *o; return 0; }
int gs_cmd_install(const struct gs_install_opts *o) { captured_install = *o; return 0; }
int gs_cmd_setup(const struct gs_install_opts *o, enum gs_prompt p)
{
	(void)p;
	captured_install = *o;
	return 0;
}
int gs_cmd_activate(const struct gs_activate_opts *o) { captured_activate = *o; return 0; }
int gs_cmd_repair_vf(const char *vf) { (void)vf; return 7; }
int gs_cmd_retype(void) { return 0; }
int gs_cmd_check(const struct gs_activate_opts *o) { captured_activate = *o; return 0; }
int gs_cmd_livepatch(const struct gs_livepatch_opts *o) { captured_livepatch = *o; return 0; }
int gs_cmd_uninstall(int unload, int stop_dm) { (void)unload; (void)stop_dm; return 0; }
static const char *captured_release;
static int rebuilds;
int gs_cmd_rebuild(const char *release) { captured_release = release; rebuilds++; return 0; }
static struct gs_vm_opts captured_vm;
static char captured_vm_sub[16];
int gs_cmd_vm(const char *sub, const struct gs_vm_opts *o) { snprintf(captured_vm_sub, sizeof(captured_vm_sub), "%s", sub); captured_vm = *o; return 0; }

/* The vm command line: each subcommand reaches gs_cmd_vm with its options, and each wrong form is a usage error. Detects an option lost or a command that writes without its VM. */
static void test_vm_options(void)
{
	char *attach[] = { "gs", "vm", "attach", "203", "--device", "0000:03:00.0", "--print" };
	char *attach_type[] = { "gs", "vm", "attach", "203", "--type", "1519" };
	char *check[] = { "gs", "vm", "check", "win" };
	char *check_gone[] = { "gs", "vm", "check", "win", "--verbose" };
	char *list[] = { "gs", "vm", "list" };
	char *detach[] = { "gs", "vm", "detach", "203", "--vf", "0000:03:00.4" };
	char *bad_sub[] = { "gs", "vm", "start", "203" };
	char *bad_card[] = { "gs", "vm", "attach", "203", "--device", "nonsense" };
	char *list_ref[] = { "gs", "vm", "list", "203" };
	char *two_refs[] = { "gs", "vm", "check", "203", "204" };
	char *two_cards[] = { "gs", "vm", "attach", "203", "--device", "0000:03:00.0", "--device", "0000:04:00.0" };

	assert(gs_cli_main(7, attach) == 0 && !strcmp(captured_vm_sub, "attach") && !strcmp(captured_vm.ref, "203") && !strcmp(captured_vm.card, "0000:03:00.0") &&
	       captured_vm.print);
	assert(gs_cli_main(6, attach_type) == GS_EXIT_USAGE);
	assert(gs_cli_main(4, check) == 0 && !strcmp(captured_vm_sub, "check") && !strcmp(captured_vm.ref, "win"));
	assert(gs_cli_main(5, check_gone) == GS_EXIT_USAGE);
	assert(gs_cli_main(3, list) == 0 && !strcmp(captured_vm_sub, "list") && !captured_vm.ref);
	assert(gs_cli_main(6, detach) == 0 && !strcmp(captured_vm.vf, "0000:03:00.4"));
	assert(gs_cli_main(4, bad_sub) == GS_EXIT_USAGE && gs_cli_main(6, bad_card) == GS_EXIT_USAGE && gs_cli_main(4, list_ref) == GS_EXIT_USAGE &&
	       gs_cli_main(5, two_refs) == GS_EXIT_USAGE);
	/* vm keeps one card: a second --device is a usage error, never a write past the one-entry list. */
	CHECK(gs_cli_main(8, two_cards) == GS_EXIT_USAGE);
}

/*
 * The options setup adds (per-card counts and types, scheduler, downloads): each reaches install_opts as the
 * plan and the steps read it, and each bad form is a usage error. Detects a per-card value lost or taken for the global one, and a
 * range not enforced.
 */
static void test_setup_options(void)
{
	char *per_card[] = { "gs", "setup", "--vfs", "0000:03:00.0=2", "--vfs=0000:04:00.0=3", "--type", "0000:03:00.0=1519" };
	char *global_and_card[] = { "gs", "install", "--vfs", "4", "--vfs", "0000:03:00.0=2" };
	char *bad_func[] = { "gs", "setup", "--vfs", "0000:03:00.1=2" };
	char *bad_count[] = { "gs", "setup", "--vfs", "0000:03:00.0=99" };
	char *twice[] = { "gs", "setup", "--vfs", "0000:03:00.0=2", "--vfs", "0000:03:00.0=3" };
	char *all_type[] = { "gs", "setup", "--type", "942" };
	char *sched[] = { "gs", "setup", "--scheduler", "equal-share" };
	char *sched_tune[] = { "gs", "setup", "--scheduler", "equal-share", "--scheduler-freq-hz", "120" };
	char *sched_bad[] = { "gs", "setup", "--scheduler", "fixed" };
	char *download[] = { "gs", "setup", "--download=off" };
	char *download_install[] = { "gs", "install", "--download=on" };

	assert(gs_cli_main(7, per_card) == 0 && captured_install.ncard == 2 && captured_install.card[0].vfs == 2 && captured_install.card[0].type == 1519 &&
	       captured_install.card[1].vfs == 3 && !strcmp(captured_install.card[1].pf.str, "0000:04:00.0") && !captured_install.vfs);
	assert(gs_cli_main(6, global_and_card) == 0 && captured_install.vfs == 4 && captured_install.ncard == 1 && captured_install.card[0].vfs == 2);
	assert(gs_cli_main(4, bad_func) == GS_EXIT_USAGE && gs_cli_main(4, bad_count) == GS_EXIT_USAGE && gs_cli_main(6, twice) == GS_EXIT_USAGE);
	assert(gs_cli_main(4, all_type) == 0 && captured_install.type == 942 && !captured_install.ncard);
	assert(gs_cli_main(4, sched) == 0 && captured_install.sched_set && captured_install.sched.policy == GS_SCHED_EQUAL_SHARE);
	/* The scheduler takes NVIDIA's own frequency and averaging factor (D174): the tuning options are unknown. */
	assert(gs_cli_main(6, sched_tune) == GS_EXIT_USAGE && gs_cli_main(4, sched_bad) == GS_EXIT_USAGE);
	/*
	 * The per-card form (D168): --scheduler ADDRESS=POLICY beside the host's, ADDRESS=default. Detects a card's policy taken for the
	 * host's, fixed share refused, or a repeated card accepted.
	 */
	{
		char *mixed[] = { "gs", "setup", "--scheduler", "best-effort", "--scheduler", "0000:05:00.0=equal-share",
				  "--scheduler=0000:03:00.0=fixed-share" };
		char *dflt[] = { "gs", "setup", "--scheduler", "0000:05:00.0=default" };
		char *twice_card[] = { "gs", "setup", "--scheduler", "0000:05:00.0=equal-share", "--scheduler", "0000:05:00.0=fixed-share" };
		char *bad_policy[] = { "gs", "setup", "--scheduler", "0000:05:00.0=round-robin" };

		assert(gs_cli_main(7, mixed) == 0 && captured_install.sched_set && captured_install.sched.policy == GS_SCHED_BEST_EFFORT &&
		       captured_install.ncard == 2 && !strcmp(captured_install.card[0].pf.str, "0000:05:00.0") && captured_install.card[0].sched_set == 1 &&
		       captured_install.card[0].sched.policy == GS_SCHED_EQUAL_SHARE && captured_install.card[1].sched.policy == GS_SCHED_FIXED_SHARE);
		assert(gs_cli_main(4, dflt) == 0 && captured_install.ncard == 1 && captured_install.card[0].sched_set == -1 && !captured_install.sched_set);
		assert(gs_cli_main(6, twice_card) == GS_EXIT_USAGE && gs_cli_main(4, bad_policy) == GS_EXIT_USAGE);
	}
	assert(gs_cli_main(3, download) == 0 && captured_install.download_set && !captured_install.download && gs_cli_main(3, download_install) == GS_EXIT_USAGE);
	/* --type-table-size (D171) and --type-table (D174: every GPU gets the filtered table) are gone: refused as unknown options. */
	{
		char *size[] = { "gs", "setup", "--type-table-size=largest" };
		char *nvidia[] = { "gs", "setup", "--type-table=nvidia" };
		char *nvidia_install[] = { "gs", "install", "--type-table", "nvidia" };

		assert(gs_cli_main(3, size) == GS_EXIT_USAGE && gs_cli_main(3, nvidia) == GS_EXIT_USAGE && gs_cli_main(4, nvidia_install) == GS_EXIT_USAGE);
	}
	/* --vf-types: one type per VF in order, at least two, "none" clears, once per card. Detects a list cut, reordered or taken for one type. */
	{
		char *vf_list[] = { "gs", "setup", "--vf-types", "0000:05:00.0=1519,1519,1521,1521" };
		char *vf_none[] = { "gs", "setup", "--vf-types", "0000:05:00.0=none" };
		char *vf_one[] = { "gs", "setup", "--vf-types", "0000:05:00.0=1519" };
		char *vf_bad[] = { "gs", "setup", "--vf-types", "0000:05:00.0=1519,,1521" };
		char *vf_trailing[] = { "gs", "setup", "--vf-types", "0000:05:00.0=1519,1521," };
		char *vf_twice[] = { "gs", "setup", "--vf-types", "0000:05:00.0=1519,1521", "--vf-types", "0000:05:00.0=none" };
		char *vf_no_addr[] = { "gs", "setup", "--vf-types", "1519,1521" };

		assert(gs_cli_main(4, vf_list) == 0 && captured_install.ncard == 1 && captured_install.card[0].nvf_types == 4 &&
		       captured_install.card[0].vf_types[0] == 1519 && captured_install.card[0].vf_types[2] == 1521 && captured_install.card[0].vf_types[3] == 1521 &&
		       !captured_install.card[0].clear_vf_types && !captured_install.card[0].vfs);
		assert(gs_cli_main(4, vf_none) == 0 && captured_install.card[0].clear_vf_types && captured_install.card[0].nvf_types == 0);
		assert(gs_cli_main(4, vf_one) == GS_EXIT_USAGE && gs_cli_main(4, vf_bad) == GS_EXIT_USAGE && gs_cli_main(4, vf_trailing) == GS_EXIT_USAGE &&
		       gs_cli_main(6, vf_twice) == GS_EXIT_USAGE && gs_cli_main(4, vf_no_addr) == GS_EXIT_USAGE);
	}
	/*
	 * --type ADDRESS=default (the card's default type again): only the per-card form, once per card, and the writer gives it back.
	 * Detects the word taken for a type number, a global --type default accepted, a card given a type and default both, and a
	 * printed command that loses the removal.
	 */
	{
		char *type_dflt[] = { "gs", "setup", "--type", "0000:05:00.0=default" };
		char *type_dflt_all[] = { "gs", "setup", "--type", "default" };
		char *type_dflt_twice[] = { "gs", "setup", "--type", "0000:05:00.0=942", "--type", "0000:05:00.0=default" };
		struct gs_opts_argv a;
		int found = 0;

		assert(gs_cli_main(4, type_dflt) == 0 && captured_install.ncard == 1 && captured_install.card[0].clear_type &&
		       !captured_install.card[0].type && !captured_install.type);
		gs_install_opts_argv(&captured_install, GS_OPTS_SETUP, &a);
		for (unsigned int i = 0; i + 1 < a.n; i++)
			found |= !strcmp(a.v[i], "--type") && !strcmp(a.v[i + 1], "0000:05:00.0=default");
		assert(found);
		assert(gs_cli_main(4, type_dflt_all) == GS_EXIT_USAGE && gs_cli_main(6, type_dflt_twice) == GS_EXIT_USAGE);
	}
}

static void test_cli(void)
{
	char *setup[] = { "gs", "setup", "--display=boot-gpu", "--host-cuda=on", "--vgpu-bundle",
			  "/", "--nvkms-source", "/nvkms" };
	char *setup_linux[] = { "gs", "setup", "--linux-driver", "/" };
	char *activate[] = { "gs", "activate", "--clear-lock" };
	char *activate_both[] = { "gs", "activate", "--clear-lock", "--dry-run" };
	char *check[] = { "gs", "check", "--daemon-ready" };
	char *conflict[] = { "gs", "setup", "--display=boot-gpu", "--display=off" };
	char *display_on[] = { "gs", "setup", "--display=on" };
	char *display_auto[] = { "gs", "setup", "--display=auto" };
	char *desktop_auto[] = { "gs", "setup", "--host-desktop=auto" };
	char *livepatch[] = { "gs", "livepatch", "--config", "/cfg" };
	char *livepatch_driver[] = { "gs", "livepatch", "--load-driver", "--config", "/cfg" };
	char *livepatch_boot[] = { "gs", "livepatch", "--boot" };
	char *from_setup[] = { "gs", "install", "--from-setup" };
	char *plain_install[] = { "gs", "install" };
	char *rebuild[] = { "gs", "rebuild" };
	char *rebuild_kernel[] = { "gs", "rebuild", "--kernel", "6.8.12-4-pve" };
	char *rebuild_path[] = { "gs", "rebuild", "--kernel", "../6.8" };
	char *rebuild_input[] = { "gs", "rebuild", "--linux-driver", "/x" };
	char *dry[] = { "gs", "install", "--dry-run", "--device", "0000:03:00.0", "--disable-d3cold" };
	char *dry_vfs[] = { "gs", "install", "--dry-run", "--vfs", "4" };
	char *dry_dest[] = { "gs", "install", "--dry-run", "--destdir", "/x" };
	char *doctor[] = { "gs", "doctor" };
	char *report[] = { "gs", "report" };
	char *report_out[] = { "gs", "report", "--out", "/tmp/r.txt" };
	char *report_root[] = { "gs", "report", "--sysfs-root", "/", "--config", "/cfg" };
	char *report_vfs[] = { "gs", "report", "--vfs", "4" };
	char *report_noout[] = { "gs", "report", "--out" };
	assert(gs_cli_main(8, setup) == 0);
	assert(captured_install.display_set && captured_install.display == GS_DISPLAY_BOOT_GPU);
	assert(captured_install.host_cuda_set && captured_install.host_cuda);
	assert(!strcmp(captured_install.bundle, "/"));
	assert(!strcmp(captured_install.nvkms_source, "/nvkms"));
	/* Detects: setup taking a driver file of its own beside NVIDIA's download (install takes it from setup only). */
	assert(gs_cli_main(4, setup_linux) == GS_EXIT_USAGE);
	/* D179: --display takes boot-gpu or off; on and the old auto are usage errors, as is --host-desktop=auto. */
	assert(gs_cli_main(3, display_on) == GS_EXIT_USAGE && gs_cli_main(3, display_auto) == GS_EXIT_USAGE &&
	       gs_cli_main(3, desktop_auto) == GS_EXIT_USAGE);
	/*
	 * setup --help says by the display option that off is the default (NVIDIA's headless vGPU host, D147) and that NVIDIA does not
	 * officially support a host display, host CUDA or a host desktop on a vGPU card, and that --host-desktop=on needs
	 * --display=boot-gpu. Detects help that still offers auto or on, or the old "less stable" wording.
	 */
	CHECK(strstr(pages[0].text, "--display=boot-gpu|off") && strstr(pages[0].text, "off (default") &&
	      !strstr(pages[0].text, "--display=auto") && !strstr(pages[0].text, "boot GPU only (default)") &&
	      strstr(pages[0].text, "NVIDIA does not officially support a host display on a vGPU card") &&
	      strstr(pages[0].text, "NVIDIA does not officially\n                            support host CUDA on a vGPU card") &&
	      strstr(pages[0].advanced, "NVIDIA does not officially support a host desktop on a vGPU card") &&
	      !strstr(pages[0].text, "less stable") && !strstr(pages[0].advanced, "less stable"));
	CHECK(strstr(pages[0].advanced, "--host-desktop=on|off") &&
	      strstr(pages[0].advanced, "on needs\n                            --display=boot-gpu") && !strstr(pages[0].advanced, "--host-desktop=auto"));
	/* D180: the --ari and --msix help says they change Ampere and Ada cards, not Blackwell. */
	CHECK(strstr(pages[0].advanced, "--ari=on|off, --msix=on|off  ARI and MSI-X for Ampere and Ada cards") &&
	      strstr(pages[0].advanced, "a Blackwell\n                            card shows both itself, so they do not change it"));
	assert(gs_cli_main(3, activate) == 0 && captured_activate.clear_guard);
	assert(gs_cli_main(4, activate_both) == GS_EXIT_USAGE);
	assert(gs_cli_main(3, check) == 0 && captured_activate.daemon_ready);
	assert(gs_cli_main(4, conflict) == GS_EXIT_USAGE);
	assert(gs_cli_main(4, livepatch) == 0 && !strcmp(captured_livepatch.config_path, "/cfg"));
	assert(!captured_livepatch.load_driver);
	assert(gs_cli_main(5, livepatch_driver) == 0 && captured_livepatch.load_driver &&
	       !strcmp(captured_livepatch.config_path, "/cfg"));
	assert(gs_cli_main(3, livepatch_boot) == GS_EXIT_USAGE);
	/* retype: no argument is the frame-rate cap keeper; one VF address is the repair of that VF (repair-vf is gone). */
	{
		char *retype_vf[] = { "gs", "retype", "0000:03:00.4" };
		char *retype_two[] = { "gs", "retype", "0000:03:00.4", "0000:03:00.5" };
		char *repair[] = { "gs", "repair-vf", "0000:03:00.4" };

		assert(gs_cli_main(3, retype_vf) == 7 && gs_cli_main(4, retype_two) == GS_EXIT_USAGE && gs_cli_main(3, repair) == GS_EXIT_USAGE);
	}
	/* install --dry-run: the checks before install take install's selection and package options and nothing else. */
	assert(gs_cli_main(6, dry) == 0 && captured_install.dry_run && captured_install.disable_d3cold && captured_install.ndevices == 1);
	assert(gs_cli_main(5, dry_vfs) == GS_EXIT_USAGE && gs_cli_main(5, dry_dest) == GS_EXIT_USAGE);
	assert(gs_cli_main(2, doctor) == GS_EXIT_USAGE);
	/* report: no option but the output file (and status's diagnostic root and config). */
	assert(gs_cli_main(2, report) == 0 && !captured_report.out_path && !captured_report.sysroot);
	assert(gs_cli_main(4, report_out) == 0 && !strcmp(captured_report.out_path, "/tmp/r.txt"));
	assert(gs_cli_main(6, report_root) == 0 && !strcmp(captured_report.sysroot, "/") && !strcmp(captured_report.config_path, "/cfg"));
	assert(gs_cli_main(4, report_vfs) == GS_EXIT_USAGE && gs_cli_main(3, report_noout) == GS_EXIT_USAGE);
	/* setup's mark on the install it runs. */
	assert(gs_cli_main(3, from_setup) == 0 && captured_install.from_setup);
	assert(gs_cli_main(2, plain_install) == 0 && !captured_install.from_setup);
	/* rebuild takes no input: the running kernel, or the one named. */
	assert(gs_cli_main(2, rebuild) == 0 && rebuilds == 1 && !captured_release);
	assert(gs_cli_main(4, rebuild_kernel) == 0 && rebuilds == 2 && !strcmp(captured_release, "6.8.12-4-pve"));
	assert(gs_cli_main(4, rebuild_path) == GS_EXIT_USAGE && gs_cli_main(4, rebuild_input) == GS_EXIT_USAGE && rebuilds == 2);
	test_setup_options();
}

/* PACKAGE_VERSION of a dkms.conf under the source tree equals GS_VERSION: the version is kept in three places and one of them is this file. */
static void check_dkms_version(const char *conf, const char *package)
{
	const char *src = getenv("GS_SRC");
	char path[512], line[256], want[128];
	int found = 0, named = 0;
	FILE *f;

	snprintf(path, sizeof(path), "%s/%s", src && *src ? src : ".", conf);
	snprintf(want, sizeof(want), "PACKAGE_VERSION=\"%s\"", GS_VERSION);
	f = fopen(path, "r");
	if (!f) {
		fprintf(stderr, "%s: %s\n", path, strerror(errno));
		abort();
	}
	while (fgets(line, sizeof(line), f)) {
		if (strncmp(line, "PACKAGE_VERSION=", 16) == 0) {
			found++;
			if (strncmp(line, want, strlen(want)) != 0 || line[strlen(want)] != '\n') {
				fprintf(stderr, "%s: %sexpected %s\n", path, line, want);
				abort();
			}
		}
		if (strncmp(line, "PACKAGE_NAME=", 13) == 0) {
			char name[160];

			snprintf(name, sizeof(name), "PACKAGE_NAME=\"%s\"\n", package);
			named += strcmp(line, name) == 0;
		}
	}
	fclose(f);
	assert(found == 1 && named == 1);
}

/* The setting keys: an absent key, every value, a refusal naming the line. */
static int parses(const char *text, struct gs_config *c, char *err, size_t errlen)
{
	return gs_config_parse(text, strlen(text), c, err, errlen);
}

static void test_setting_keys(void)
{
	struct gs_config c, back;
	char err[256], text[8192];

	gs_config_defaults(&c);
	/* gr_caps_patch is gone (D174: every build carries plugin-gr-caps): an unknown key. */
	assert(parses("gr_caps_patch=on\n", &c, err, sizeof(err)) != 0 && strstr(err, "unknown key"));
	/*
	 * guest_tools and guest_tools_storage: the defaults (on, "local") are not written, a value that differs is written and read back, and a
	 * storage name that cannot be a Proxmox storage ID is refused. Detects: the config writing a default key (a diff on every install), a
	 * storage name with a space, a slash or a leading digit reaching `pvesm path`.
	 */
	assert(parses("guest_tools=on\nguest_tools_storage=local\n", &c, err, sizeof(err)) == 0 && !c.guest_tools_off && !c.guest_tools_storage[0] &&
	       gs_config_render(&c, text, sizeof(text)) > 0 && !strstr(text, "guest_tools"));
	assert(parses("guest_tools=off\nguest_tools_storage=iso-fast.1\n", &c, err, sizeof(err)) == 0 && c.guest_tools_off && !strcmp(c.guest_tools_storage, "iso-fast.1") &&
	       gs_config_render(&c, text, sizeof(text)) > 0 && strstr(text, "guest_tools=off\n") && strstr(text, "guest_tools_storage=iso-fast.1\n") &&
	       parses(text, &back, err, sizeof(err)) == 0 && back.guest_tools_off && !strcmp(back.guest_tools_storage, "iso-fast.1"));
	assert(parses("guest_tools=maybe\n", &c, err, sizeof(err)) < 0 && strstr(err, "line 1: guest_tools must be on or off"));
	assert(parses("guest_tools_storage=1fast\n", &c, err, sizeof(err)) < 0 && strstr(err, "guest_tools_storage must be a Proxmox storage ID"));
	assert(parses("guest_tools_storage=a/b\n", &c, err, sizeof(err)) < 0);
}

int gs_validate_abs_path(const char *p) { return !p || p[0] != '/'; }
int gs_parse_vgpu_type(const char *value, unsigned int *out)
{
	unsigned long v = 0;

	if (!value[0] || value[0] == '0' || strlen(value) > 6)
		return -1;
	for (size_t i = 0; value[i]; i++) {
		if (value[i] < '0' || value[i] > '9')
			return -1;
		v = v * 10 + (unsigned long)(value[i] - '0');
	}
	*out = (unsigned int)v;
	return 0;
}

int main(void)
{
	struct gs_config c, roundtrip;
	char err[1024], text[8192];
	const char *input = "display=off\nhost_cuda=on\n";
	gs_config_defaults(&c);
	test_cli();
	test_vm_options();
	check_dkms_version("kernel/dkms.conf", GS_DKMS_NAME);
	test_setting_keys();
	/*
	 * D147: a fresh config has the host display off and writes display=off; display=boot-gpu reads back as boot-gpu. Detects a
	 * default that draws a console on a vGPU card, and a value that does not survive a render.
	 */
	assert(c.display == GS_DISPLAY_OFF && c.host_cuda == GS_SW_OFF && c.host_desktop == GS_DESKTOP_OFF);
	assert(gs_config_render(&c, text, sizeof(text)) > 0 && strstr(text, "\ndisplay=off\n") && strstr(text, "\nhost_desktop=off\n"));
	input = "display=boot-gpu\nhost_desktop=on\n";
	assert(gs_config_parse(input, strlen(input), &c, err, sizeof(err)) == 0 && c.display == GS_DISPLAY_BOOT_GPU &&
	       c.host_desktop == GS_DESKTOP_ON && gs_config_render(&c, text, sizeof(text)) > 0 && strstr(text, "\ndisplay=boot-gpu\n") &&
	       strstr(text, "\nhost_desktop=on\n") && gs_config_parse(text, strlen(text), &roundtrip, err, sizeof(err)) == 0 &&
	       roundtrip.display == GS_DISPLAY_BOOT_GPU && roundtrip.host_desktop == GS_DESKTOP_ON);
	/* D179: on and the old auto are unknown values, with no alias; host_desktop has no auto either. */
	input = "display=on\n";
	assert(gs_config_parse(input, strlen(input), &c, err, sizeof(err)) < 0 && strstr(err, "line 1: display must be boot-gpu or off"));
	input = "display=auto\n";
	assert(gs_config_parse(input, strlen(input), &c, err, sizeof(err)) < 0 && strstr(err, "line 1: display must be boot-gpu or off"));
	input = "host_desktop=auto\n";
	assert(gs_config_parse(input, strlen(input), &c, err, sizeof(err)) < 0 && strstr(err, "line 1: host_desktop must be on or off"));
	/* host_desktop=on needs display=boot-gpu; an absent display key is off. */
	input = "host_desktop=on\n";
	assert(gs_config_parse(input, strlen(input), &c, err, sizeof(err)) < 0 &&
	       strstr(err, "host_desktop=on needs display=boot-gpu") && strstr(err, "Set display=boot-gpu, or host_desktop=off"));
	input = "display=off\nhost_cuda=on\n";
	assert(gs_config_parse(input, strlen(input), &c, err, sizeof(err)) == 0);
	assert(c.display == GS_DISPLAY_OFF && c.host_cuda == GS_SW_ON);
	assert(gs_config_render(&c, text, sizeof(text)) > 0);
	assert(gs_config_parse(text, strlen(text), &roundtrip, err, sizeof(err)) == 0);
	assert(roundtrip.display == c.display && roundtrip.host_cuda == c.host_cuda);
	input = "display=boot-gpu\ndisplay=off\n";
	assert(gs_config_parse(input, strlen(input), &c, err, sizeof(err)) < 0 && strstr(err, "line 2: duplicate"));
	input = "host_cuda=auto\n";
	assert(gs_config_parse(input, strlen(input), &c, err, sizeof(err)) < 0 && strstr(err, "host_cuda must be on or off"));
	input = "display=no\n";
	assert(gs_config_parse(input, strlen(input), &c, err, sizeof(err)) < 0 && strstr(err, "display must be"));
	/* No type key: no type from the config (the card's default applies, gs_card_default_type()), and the canonical text has no type line. */
	gs_config_defaults(&c);
	assert(gs_config_vgpu_type_for(&c, NULL) == 0);
	assert(gs_config_render(&c, text, sizeof(text)) > 0 && !strstr(text, "\ntype."));
	/* The per-generation type keys are gone: refused as unknown keys. */
	input = "type_blackwell=1521\n";
	assert(gs_config_parse(input, strlen(input), &c, err, sizeof(err)) < 0 && strstr(err, "unknown key 'type_blackwell'"));
	/* type_table_size is gone (D171): never written, and refused as an unknown key. */
	gs_config_defaults(&c);
	assert(gs_config_render(&c, text, sizeof(text)) > 0 && !strstr(text, "type_table_size"));
	input = "type_table_size=largest\n";
	assert(gs_config_parse(input, strlen(input), &c, err, sizeof(err)) < 0 && strstr(err, "unknown key 'type_table_size'"));
	if (failures)
		return 1;
	puts("contract tests passed");
	return 0;
}
