// SPDX-License-Identifier: MIT
/*
 * The host of the scripted terminal session (tests/setup-tty/): gs_setup() on a fixture host, with a real terminal as its
 * standard input and output, so the terminal paths (isatty(), the prompts as a person sees them) run. The steps setup runs are
 * recorded in ROOT/setup.log instead of being run. It is test_lifecycle.c's simulated host with a main of its own.
 *
 *   test_setup_tty_host --fixture NAME --root DIR [--vm ID:VF:RUNNING]... [--vm-unreadable] [setup's options]
 *   test_setup_tty_host --parse-setup [setup's options]
 *
 * Every argument the host does not take is one of setup's options, read by setup's own parser (gs_install_opts_parse()).
 * --parse-setup only parses them: exit 0 when setup takes them (the check of every command setup prints, tests/setup-tty).
 *
 * Fixtures: ada (one Ada card, the driver on the host), ada-two (two Ada cards), ampere-blackwell (an Ampere and a Blackwell
 * card), installed-ada (an Ada card set up with 4 VFs, as an earlier setup left it), installed-settings (the same with every
 * setting Customize asks about away from its fresh default), installed-build and installed-same-build (installed-ada run
 * from a package folder whose program differs from, or is, the one the install recorded), installed-broken (the same with a
 * config the parser refuses: an unknown key), other-version (an Ada card and the files of another version of geforce-sriov),
 * installed-two and installed-blackwell (two Ada cards, one Blackwell
 * card, set up with their VFs), installed-blackwell-table (installed-blackwell with this boot's type table of a 12288 MiB card:
 * 1518 holds 6 VFs, 1519 holds 4, 1521 holds 3, 1523 holds 2).
 */
#include <stdio.h>

#pragma GCC diagnostic ignored "-Wformat-overflow"
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
#define main lifecycle_main
#include "test_lifecycle.c"
#undef main

int main(int argc, char **argv)
{
	const char *name = NULL, *root = NULL;
	char cfg[GS_PATH_MAX], self[GS_PATH_MAX] = "";
	struct gs_build_src src;
	struct gs_host h;
	struct gs_setup_host s;
	struct gs_install_opts o;
	int driver_present = 1, rc;

	const char *vms[8], *sargv[64];
	int nvm = 0, sargc = 0, vm_unreadable = 0, parse_only = 0, with_vfs = 0;
	enum gs_prompt prompt;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--parse-setup") == 0) {
			parse_only = 1;
		} else if (strcmp(argv[i], "--vm-unreadable") == 0) {
			vm_unreadable = 1;
		} else if (i + 1 < argc && strcmp(argv[i], "--fixture") == 0) {
			name = argv[++i];
		} else if (i + 1 < argc && strcmp(argv[i], "--root") == 0) {
			root = argv[++i];
		} else if (i + 1 < argc && strcmp(argv[i], "--vm") == 0 && nvm < 8) {
			vms[nvm++] = argv[++i];
		} else if (sargc < 64) {
			sargv[sargc++] = argv[i];
		}
	}
	if (gs_install_opts_parse(sargc, (char **)sargv, 0, GS_OPTS_SETUP, &o, &prompt))
		return 2;
	if (parse_only)
		return 0;
	if (!name || !root) {
		fprintf(stderr, "usage: test_setup_tty_host --fixture NAME --root DIR\n");
		return 2;
	}
	if (geteuid() == 0 && !getenv("GS_TEST_ALLOW_ROOT")) {
		fprintf(stderr, "test_setup_tty_host: refusing to run as root\n");
		return 2;
	}
	unsetenv("DESTDIR");
	gs_mkdir_p(root, 0755);
	gs_pathf(cfg, sizeof(cfg), "%s/config", root);
	gs_pathf(setup_log, sizeof(setup_log), "%s/setup.log", root);
	memset(&src, 0, sizeof(src));

	if (strcmp(name, "ada") == 0) {
		make_card(root, &topo_display, gpu_ada04, 0, NULL);
	} else if (strcmp(name, "ada-two") == 0) {
		make_card(root, &topo_display, gpu_ada04, 0, NULL);
		make_card(root, &topo_third, gpu_ada05, 0, NULL);
	} else if (strcmp(name, "ada-boot") == 0) {
		/* The Ada card is the boot display: with --display=boot-gpu the host console stays on it (D177). */
		make_card(root, &topo_display, gpu_ada04, 1, NULL);
	} else if (strcmp(name, "ampere-blackwell") == 0) {
		make_card(root, &topo_default, gpu_ampere, 0, NULL);
		make_card(root, &topo_third, gpu_bw05, 0, "0/1");
	} else if (strcmp(name, "installed-ada") == 0) {
		make_card(root, &topo_display, gpu_ada04, 0, NULL);
		writef(cfg, "bdfs=0000:04:00.0\n");
		/* A record and module that match, with the features the config asks for: Keep has nothing to install. */
		build_for(&src, root, 0);
		writef(src.record, "kernel=6.8.0\nmodule_build_id=deadbeef01020304\ndisplay=0\nhost_cuda=0\n");
	} else if (strcmp(name, "installed-settings") == 0) {
		make_card(root, &topo_display, gpu_ada04, 0, NULL);
		writef(cfg, "bdfs=0000:04:00.0\ndisplay=off\nhost_cuda=on\nguest_tools=off\nvfs.0000:04:00.0=2\nframe_rate_cap.0000:04:00.0=off\n");
		/* The build has the features the config asks for: with no answer changed there is nothing to install. */
		build_for(&src, root, 0);
		writef(src.record, "kernel=6.8.0\nmodule_build_id=deadbeef01020304\ndisplay=0\nhost_cuda=1\n");
	} else if (strcmp(name, "installed-build") == 0 || strcmp(name, "installed-same-build") == 0) {
		char p[GS_PATH_MAX], sha[65];

		make_card(root, &topo_display, gpu_ada04, 0, NULL);
		writef(cfg, "bdfs=0000:04:00.0\n");
		build_for(&src, root, 0);
		writef(src.record, "kernel=6.8.0\nmodule_build_id=deadbeef01020304\ndisplay=0\nhost_cuda=0\n");
		/* The package folder setup runs from, and the install's record of the program it copied: this build's, or another's. */
		gs_pathf(p, sizeof(p), "%s/pkg", root);
		gs_mkdir_p(p, 0755);
		gs_pathf(self, sizeof(self), "%s/pkg/geforce-sriov", root);
		writef(self, "#!/bin/sh\n# this build\nexit 0\n");
		gs_pathf(p, sizeof(p), "%s/other-build", root);
		writef(p, "#!/bin/sh\n# the installed build\nexit 0\n");
		if (gs_sha256_file(strcmp(name, "installed-build") == 0 ? p : self, sha))
			die(p);
		gs_pathf(p, sizeof(p), "%s" GS_STATE_DIR, root);
		gs_mkdir_p(p, 0755);
		gs_pathf(p, sizeof(p), "%s" GS_MANIFEST, root);
		writef(p, "f %s " GS_DEFAULT_PREFIX "/bin/geforce-sriov\n", sha);
	} else if (strcmp(name, "installed-two") == 0 || strcmp(name, "installed-blackwell") == 0 || strcmp(name, "installed-blackwell-table") == 0 ||
		   strcmp(name, "installed-blackwell-typed") == 0) {
		int bw = strcmp(name, "installed-two") != 0;

		if (bw) {
			make_card(root, &topo_third, gpu_bw05, 0, "0/6");
			writef(cfg, strcmp(name, "installed-blackwell-typed") == 0 ? "bdfs=0000:05:00.0\ntype.0000:05:00.0=1519\n" : "bdfs=0000:05:00.0\n");
		} else {
			make_card(root, &topo_display, gpu_ada04, 0, "0/4");
			make_card(root, &topo_third, gpu_ada05, 0, "0/4");
			writef(cfg, "bdfs=0000:04:00.0,0000:05:00.0\n");
		}
		with_vfs = 1;
		build_for(&src, root, 0);
		writef(src.record, "kernel=6.8.0\nmodule_build_id=deadbeef01020304\ndisplay=0\nhost_cuda=0\n");
	} else if (strcmp(name, "installed-broken") == 0) {
		make_card(root, &topo_display, gpu_ada04, 0, NULL);
		writef(cfg, "bdfs=0000:04:00.0\nbogus=1\n");
	} else if (strcmp(name, "other-version") == 0) {
		make_card(root, &topo_display, gpu_ada04, 0, NULL);
		writef(cfg, "bdfs=0000:04:00.0\nvfs=3\n");
		/* The files of another version: its stamp, its program (listed in its manifest, unchanged) and an enabled unit. */
		{
			char p[GS_PATH_MAX], sha[65];

			gs_pathf(p, sizeof(p), "%s" GS_FORMAT_PATH, root);
			gs_mkdir_p(root, 0755);
			{
				char dir[GS_PATH_MAX];

				gs_pathf(dir, sizeof(dir), "%s" GS_STATE_DIR, root);
				gs_mkdir_p(dir, 0755);
			}
			writef(p, "0.4.3\n");
			gs_pathf(p, sizeof(p), "%s" GS_DEFAULT_PREFIX "/bin", root);
			gs_mkdir_p(p, 0755);
			gs_pathf(p, sizeof(p), "%s" GS_DEFAULT_PREFIX "/bin/geforce-sriov", root);
			writef(p, "#!/bin/sh\nexit 0\n");
			if (gs_sha256_file(p, sha))
				die(p);
			{
				char mf[GS_PATH_MAX];

				gs_pathf(mf, sizeof(mf), "%s" GS_MANIFEST, root);
				writef(mf, "f %s " GS_DEFAULT_PREFIX "/bin/geforce-sriov\n", sha);
			}
		}
	} else {
		fprintf(stderr, "test_setup_tty_host: no fixture named %s\n", name);
		return 2;
	}
	sim_reset(root);
	if (strncmp(name, "installed-", 10) == 0)
		stamp_installed(root);
	if (with_vfs) {
		sim_enable_vfs("0000:05:00.0");
		if (strcmp(name, "installed-two") == 0)
			sim_enable_vfs("0000:04:00.0");
	}
	if (strcmp(name, "installed-blackwell-table") == 0 || strcmp(name, "installed-blackwell-typed") == 0) {
		char p[GS_PATH_MAX];

		/* The record activation keeps for this boot (GS_TYPEPLAN_NAME in the run directory): memory.total, then id, MiB, instances, compute, end. */
		gs_pathf(p, sizeof(p), "%s/" GS_TYPEPLAN_NAME, root);
		writef(p, "0000:05:00.0 fbtotal 12288\n0000:05:00.0 placeable 12288\n0000:05:00.0 1518 2048 32 0 0\n"
			  "0000:05:00.0 1519 3072 32 1 0\n0000:05:00.0 1521 4096 32 1 0\n0000:05:00.0 1523 6144 32 1 0\n");
	}
	/* The VMs of the node: ID:VF:running, a config with the VF by address and mdev, and for a running VM a pid file and its command line. */
	for (int k = 0; k < nvm; k++) {
		char id[32], vf[32], p[GS_PATH_MAX], run[8];

		/* The VF address holds colons: the id is up to the first colon, the flag after the last one. */
		{
			const char *c1 = strchr(vms[k], ':'), *c2 = strrchr(vms[k], ':');

			if (!c1 || c1 == c2)
				die("--vm ID:VF:0|1");
			snprintf(id, sizeof(id), "%.*s", (int)(c1 - vms[k]), vms[k]);
			snprintf(vf, sizeof(vf), "%.*s", (int)(c2 - c1 - 1), c1 + 1);
			snprintf(run, sizeof(run), "%s", c2 + 1);
		}
		gs_pathf(p, sizeof(p), "%s/etc/pve/qemu-server/%s.conf", root, id);
		writef(p, "name: vm%s\nhostpci0: %s,mdev=nvidia-1519,pcie=1\n", id, vf);
		if (run[0] == '1') {
			char dir[GS_PATH_MAX + 32];
			FILE *f;
			char cp[GS_PATH_MAX + 64];

			gs_pathf(p, sizeof(p), "%s/var/run/qemu-server/%s.pid", root, id);
			writef(p, "%d\n", (int)getpid());
			snprintf(dir, sizeof(dir), "%s/proc/%d", root, (int)getpid());
			gs_mkdir_p(dir, 0755);
			snprintf(cp, sizeof(cp), "%s/cmdline", dir);
			if ((f = fopen(cp, "w"))) {
				fwrite("qemu-system-x86_64\0-id\0", 1, 23, f);
				fwrite(id, 1, strlen(id) + 1, f);
				fclose(f);
			}
		}
	}
	if (vm_unreadable) {
		char qdir[GS_PATH_MAX + 32];

		snprintf(qdir, sizeof(qdir), "%s/etc/pve/qemu-server", root);
		gs_mkdir_p(qdir, 0755);
		if (chmod(qdir, 0000))
			die(qdir);
	}
	setup_build = src.record ? &src : NULL;

	memset(&h, 0, sizeof(h));
	h.sys = root;
	h.proc = root;
	h.state_dir = root;
	h.run_dir = root;
	h.root = root;
	h.run = setup_run;
	memset(&s, 0, sizeof(s));
	s.h = &h;
	gs_setup_prompt(&s, prompt, isatty(STDIN_FILENO) && isatty(STDOUT_FILENO));
	s.driver_present = driver_present;
	s.config = gs_exists(cfg) ? cfg : NULL;
	if (!s.config) {
		/* A first install writes the config through the step: the log records it, and the fixture's config path stays empty. */
		s.config = cfg;
	}
	s.build = setup_build;
	if (self[0])
		s.self = self;
	rc = gs_setup(&s, &o);
	if (vm_unreadable) {
		char qdir[GS_PATH_MAX + 32];

		snprintf(qdir, sizeof(qdir), "%s/etc/pve/qemu-server", root);
		chmod(qdir, 0755);
	}
	fflush(stdout);
	return rc;
}
