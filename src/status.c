// SPDX-License-Identifier: MIT
#include <dirent.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "gs_hook.h"
#include "gs_cardview.h"
#include "gs_lifecycle.h"
#include "gs_internal.h"
#include "gs_vm.h"
#include "gs_typetable.h"

/* ---- status ------------------------------------------------------------- */

/* Where the VM definitions are read from: the host's own files, or the diagnostic fixture root. */
static const char *live_vmroot(const char *sysroot)
{
	return gs_is_live_root(sysroot) ? "" : sysroot;
}

/* One row name onto text, after a ", " when it holds one already. */
static void row_add(char *text, size_t len, const char *name)
{
	size_t at = strlen(text);

	snprintf(text + at, len - at, "%s%s", at ? ", " : "", name);
}

int gs_build_provenance(const char *record, char *buf, size_t len)
{
	char set[80], v[160], rows[640] = "", one[200], *save = NULL;
	unsigned int n;

	buf[0] = '\0';
	if (!record || !gs_record_value(record, "kernel", v, sizeof(v)))
		return 0;
	if (!gs_record_value(record, "patchset_sha256", set, sizeof(set)) || !set[0])
		gs_copy(set, sizeof(set), "not recorded");
	if (gs_record_value(record, "ada_placement", v, sizeof(v)) && strcmp(v, "1") == 0)
		row_add(rows, sizeof(rows), "ada-placement");
	if (gs_record_value(record, "ada_slot", v, sizeof(v)) && strcmp(v, "1") == 0)
		row_add(rows, sizeof(rows), "ada-slot");
	if (gs_record_value(record, "blackwell_vfcount", v, sizeof(v)) && (n = (unsigned int)strtoul(v, NULL, 10))) {
		snprintf(one, sizeof(one), "blackwell-vf-count-1, blackwell-vf-count-2 (%u VFs)", n);
		row_add(rows, sizeof(rows), one);
	}
	if (gs_record_value(record, GS_TYPE_TABLE_ROWS_KEY, v, sizeof(v)))
		for (char *w = strtok_r(v, " ", &save); w; w = strtok_r(NULL, " ", &save))
			row_add(rows, sizeof(rows), w);
	if (gs_record_value(record, "display_idx39", v, sizeof(v)) && strcmp(v, "1") == 0)
		row_add(rows, sizeof(rows), "display-idx39");
	if (gs_record_value(record, "client_accept", v, sizeof(v)) && v[0]) {
		snprintf(one, sizeof(one), "client-accept (%s)", v);
		row_add(rows, sizeof(rows), one);
	}
	if (gs_record_value(record, "gr_caps", v, sizeof(v)) && strcmp(v, "1") == 0)
		row_add(rows, sizeof(rows), "plugin-gr-caps");
	snprintf(buf, len, "patch set %s; rows the record names: %s", set, rows[0] ? rows : "none");
	return 1;
}

/*
 * The VFs of the card by check's rule (gs_vf_ready): one line for each that is not ready, is not used, or is ready with type 0
 * (and why that is fine); returns how many are ready, and inuse gets how many of them a VM names. A VF the card cannot hold at its
 * type has none, by design, and counts as ready.
 */
static unsigned int print_vfs(const char *sysroot, const struct gs_card *c, const struct gs_vgpu_card *k, unsigned int *inuse)
{
	struct gs_addr vfs[GS_VFS_MAX];
	char why[512];
	unsigned int i, ready = 0, n, usable = gs_vgpu_card_usable(k, c->numvfs);

	*inuse = 0;
	if (gs_vf_list(sysroot, &c->pf, c->numvfs, vfs, why, sizeof(why))) {
		printf("  VFs: %s\n", why);
		return 0;
	}
	n = c->numvfs < GS_VFS_MAX ? c->numvfs : GS_VFS_MAX;
	for (i = 0; i < n; i++) {
		char drv[64], fix[1024], text[512];
		int r;

		if (i >= usable) {
			printf("  VF %s is not used: it has no vGPU type: %s\n", vfs[i].str, k->cap_why);
			ready++;
			continue;
		}
		r = gs_vf_ready(sysroot, live_vmroot(sysroot), &vfs[i], k->vf_type[i], c->entry && c->entry->laptop, text, sizeof(text));
		if (r == 2) {
			ready++;
			printf("  VF %s is not in use: %s\n", vfs[i].str, text);
		} else if (r) {
			ready++;
			(*inuse)++;
			if (text[0])
				printf("  VF %s is ready: %s\n", vfs[i].str, text);
		} else {
			printf("  VF %s is not ready: %s\n", vfs[i].str, text);
		}
		gs_dev_driver(sysroot, vfs[i].str, drv, sizeof(drv));
		if (gs_vf_driver_fix(vfs[i].str, drv, fix, sizeof(fix)))
			printf("  %s\n", fix);
	}
	return ready;
}

/* A GPU that does not show SR-IOV: why, and what turns it on. */
static void status_next(const struct gs_card *c, const struct gs_config *cfg, const char *cfg_path,
			const struct gs_module_state *m, int live)
{
	if (!c->entry) {
		printf("  geforce-sriov does not support this GPU (it is not in the device table)\n");
		return;
	}
	if (!cfg_path || !gs_addr_listed(cfg->bdfs, cfg->nbdfs, c->pf.str)) {
		printf("  not selected. To use it for VMs, run: " GS_NEXT_SETUP "\n");
		return;
	}
	if (!live) {
		printf("  activation turns SR-IOV on, on the live host; a fixture root shows the recorded files only\n");
		return;
	}
	printf("  activation turns SR-IOV on: %s and %s at boot, or sudo geforce-sriov activate\n", GS_UNIT_ACTIVATE,
	       GS_UNIT_ACTIVATE_FINISH);
	if (gs_module_selects(m, &c->pf) && !m->lp_ok)
		printf("  note: the geforce-sriov kernel module is loaded but not active; see journalctl -b -u %s -u %s\n", GS_UNIT_ACTIVATE,
		       GS_UNIT_ACTIVATE_FINISH);
}

/*
 * The kernels whose automatic build, run by the kernel hook after the kernel was installed, failed:
 * one line each with the command that fixes it. Returns how many (a kernel that is gone from
 * /lib/modules, on the live host, is not counted, and neither is one whose module is the recorded build:
 * a later install or rebuild made it, whatever the report says).
 */
static unsigned int status_hook_failures(const char *dir, int live, const struct gs_build_src *base)
{
	struct dirent *de;
	unsigned int n = 0;
	DIR *d = dir ? opendir(dir) : NULL;

	while (d && (de = readdir(d))) {
		char p[GS_PATH_MAX], why[256] = "";
		FILE *f;

		if (de->d_name[0] == '.' || gs_pathf(p, sizeof(p), "%s/%s", dir, de->d_name))
			continue;
		if (live && (gs_pathf(why, sizeof(why), "/lib/modules/%s", de->d_name) || !gs_exists(why)))
			continue;
		why[0] = '\0';
		{
			struct gs_build_src src = { base ? base->record : NULL, de->d_name, base ? base->module : NULL };
			struct gs_build b;

			if ((base || live) && gs_build_identity(&src, live, &b) && b.state == GS_BUILD_MATCHES)
				continue;
		}
		if ((f = fopen(p, "r"))) {
			if (fgets(why, sizeof(why), f))
				why[strcspn(why, "\n")] = '\0';
			fclose(f);
		}
		printf("kernel hook: the automatic build for kernel %.100s failed (%s). Run: sudo geforce-sriov rebuild --kernel %.100s\n",
		       de->d_name, why[0] ? why : "no reason recorded", de->d_name);
		n++;
	}
	if (d)
		closedir(d);
	return n;
}

/*
 * The NVIDIA GPUs the configuration does not list, with the driver each has and what that means.
 * Printed only when the host has one; it changes no exit status. check lists selected cards only.
 */
static void status_unselected(const char *sysroot, const struct gs_addr *sel, unsigned int nsel)
{
	struct gs_unselected u[GS_UNSELECTED_MAX];
	unsigned int n = gs_unselected_scan(sysroot, sel, nsel, u, GS_UNSELECTED_MAX);

	if (n == 0)
		return;
	printf("\nNVIDIA GPUs that are not selected:\n");
	for (unsigned int i = 0; i < n; i++)
		gs_unselected_print(&u[i], 0);
}

/*
 * The changes that wait for a reboot, one line each: a running module that is not the installed build, and a livepatch module
 * loaded with other parameters than the config (what it reads once, when it loads).
 */
static void status_pending(const struct gs_module_state *m, const struct gs_config *cfg, const struct gs_build *b,
			   const char *sysroot, int stale)
{
	static const char *const why_list = "the geforce-sriov kernel module reads its list of GPUs once, when it loads";
	struct gs_livepatch_plan plan;
	unsigned int d = 0;

	if (stale)
		printf("waiting for a reboot: the running NVIDIA module is not the installed build\n");
	if (!m->loaded)
		return;
	gs_livepatch_plan(sysroot, cfg, b, &plan);
	if (plan.needed)
		d = gs_lp_differences(m, cfg->ari == GS_SW_OFF ? "N" : "Y", cfg->msix == GS_SW_OFF ? "N" : "Y", &plan);
	if (d == GS_LPD_LEAVES) {
		/* A shorter list alone: the module keeps the longer one until the next boot. */
		printf("waiting for a reboot: a GPU leaves the selection (%s)\n", why_list);
		return;
	}
	if (d & GS_LPD_COUNT)
		printf("waiting for a reboot: a VF count change (the geforce-sriov kernel module takes the count when it loads and from a write that only activate makes)\n");
	if (d & GS_LPD_MODE)
		printf("waiting for a reboot: an ARI or MSI-X change (the geforce-sriov kernel module reads them once, when it loads)\n");
	if (d & GS_LPD_JOINS)
		printf("waiting for a reboot: a GPU joins the selection (%s)\n", why_list);
}

int gs_cmd_status(const struct gs_diag_opts *o)
{
	const char *sysroot = o->sysroot ? o->sysroot : GS_LIVE_SYSFS;
	int live = gs_is_live_root(sysroot), all_ok = 1, stale = 0, build_bad = 0, mismatch = 0, bw_short = 0;
	unsigned int ready = 0;
	struct gs_addr devs[GS_CFG_MAX_BDFS];
	struct gs_module_state m;
	struct gs_config cfg;
	const char *cfg_path, *source;
	char err[512], act[GS_PATH_MAX], ver[64] = "";
	unsigned int n, i;
	struct gs_build b;
	int have_b, livepatch_needed;

	if (gs_diag_config(o, &cfg, &cfg_path, err, sizeof(err))) {
		fprintf(stderr, "geforce-sriov: config: %s\n", err);
		gs_config_defaults(&cfg);
		all_ok = 0;
	}
	/* Root reads the config space past 64 bytes and the bridges' ARI support: said once, before anything else. */
	if (live && getuid() != 0)
		printf("[INFO] some checks need root: run sudo geforce-sriov status\n");
	have_b = gs_build_identity(o->build, live, &b);
	if (live)
		gs_nvidia_version(GS_LIVE_PROC, ver, sizeof(ver));
	/* The driver: the running version, then the installed build and its features. */
	if (ver[0]) {
		printf("driver: NVIDIA %s\n", ver);
	} else if (live) {
		printf("driver: NVIDIA's driver is not loaded\n");
	}
	if (live && gs_nv_module_loaded(gs_run_capture) == GS_NV_MODULE_OPEN) {
		printf("driver: NVIDIA's open kernel modules are loaded; this package uses NVIDIA's proprietary module, and install refuses while they are loaded\n");
		all_ok = 0;
	}
	if (have_b) {
		char loaded[256];

		if (b.state == GS_BUILD_MATCHES)
			printf("driver build: rebuilt by geforce-sriov for kernel %.100s\n", b.release);
		else if (b.state == GS_BUILD_PRESENT)
			printf("driver build: NVIDIA's module for kernel %.100s is not the one geforce-sriov built (build-id %s, recorded %s). "
			       "Run: sudo geforce-sriov rebuild\n", b.release, b.found_id[0] ? b.found_id : "unreadable",
			       b.rec_id[0] ? b.rec_id : "none");
		else
			printf("driver build: not yet rebuilt for kernel %.100s. Run: sudo geforce-sriov rebuild\n", b.release);
		if (gs_loaded_line(sysroot, &b, loaded, sizeof(loaded))) {
			printf("driver build: %s\n", loaded);
			stale = 1;
			all_ok = 0;
		}
		if (b.display >= 0 || b.host_cuda >= 0) {
			char dl[GS_PATH_MAX], dv[32], db[GS_PATH_MAX];

			printf("driver build: host console %s, host CUDA %s",
			       b.display < 0 ? "not recorded" : b.display ? "on" : "off",
			       b.host_cuda < 0 ? "not recorded" : b.host_cuda ? "on" : "off");
			/* The graphics libraries are not part of the build: the manifest says whether they are installed. */
			if (live)
				printf(", host desktop %s", gs_nvlibs_state(&gs_nvset_desktop, GS_MANIFEST, dl, sizeof(dl), dv, sizeof(dv), db, sizeof(db)) ? "on" : "off");
			printf("\n");
		}
		if (b.driver_version[0]) {
			if (ver[0] && strcmp(ver, b.driver_version))
				printf("driver build: made for NVIDIA %s, but NVIDIA %s is running\n", b.driver_version, ver);
		}
		/* Provenance, as the build record holds it: the patch-set identity and the rows it names. */
		if (b.record_read) {
			char prov[1024];

			if (gs_build_provenance(b.record, prov, sizeof(prov)))
				printf("driver build: %s\n", prov);
		}
	}
	if (status_hook_failures(o->kernel_hook_dir ? o->kernel_hook_dir : live ? GS_KERNEL_HOOK_FAILED : NULL, live,
				o->build))
		all_ok = 0;
	gs_read_module_state(sysroot, &m);
	livepatch_needed = gs_livepatch_needed(sysroot, &cfg, have_b ? &b : NULL);
	if (!livepatch_needed && !m.loaded) {
		/* The livepatch loads only for a selected card it serves: hidden capabilities, or a Blackwell card it raises. */
		printf("geforce-sriov kernel module: not needed (no selected GPU needs it)\n");
	} else if (!m.loaded) {
		printf("geforce-sriov kernel module: not loaded (activate loads it)\n");
	} else {
		printf("geforce-sriov kernel module: %s (ARI %s and MSI-X %s for Ampere and Ada; a Blackwell card shows both itself; %s VFs for %s",
		       !m.lp_present ? "loaded, but its livepatch directory is missing" :
		       m.lp_ok ? "loaded and active" : "loaded, not active yet", strcmp(m.ari, "Y") == 0 ? "on" : "off",
		       strcmp(m.msix, "Y") == 0 ? "on" : "off", m.vfs[0] ? m.vfs : "no", m.bdfs[0] ? m.bdfs : "no GPU");
		if (m.bw_bdfs[0])
			printf("; Blackwell: %s VFs for %s", m.bw_vfs[0] ? m.bw_vfs : "no", m.bw_bdfs);
		printf(")\n");
	}
	status_pending(&m, &cfg, have_b ? &b : NULL, sysroot, stale);
	if (live) {
		printf("activation lock: %s\n", gs_exists(GS_ATTEMPT_MARKER) ?
		       "set (an earlier activation did not finish; see the host checks below)" : "clear");
		if (gs_exists(GS_ATTEMPT_MARKER))
			all_ok = 0;
	}
	/*
	 * The loaded module lacks what the installed build has: the reboot is the next step.
	 */
	if (stale)
		all_ok = 0;
	if (gs_activating_left(o, live, act, sizeof(act))) {
		printf("activation: running, or it did not finish (%s exists)\n", act);
		all_ok = 0;
	}
	/* Whether each selected address still holds the card that was selected, from the record install wrote. */
	if (live && cfg.nbdfs) {
		char line[GS_SEL_LINE_MAX], msg[GS_SEL_MSG_MAX];

		if (gs_selection_verdict(&gs_host_live, &cfg, NULL, msg, sizeof(msg))) {
			printf("selection: %s", msg);
			mismatch = 1;
			all_ok = 0;
		} else if (gs_selection_unrecorded(GS_STATE_DIR, &cfg, line, sizeof(line))) {
			printf("selection: %s\n", line);
		}
	}
	n = gs_selected_devices(o, &cfg, sysroot, devs, &source);
	if (n == 0) {
		printf("No GPU is set up for VMs yet, and this host has no NVIDIA GPU. geforce-sriov devices lists the GPUs it supports.\n");
		return GS_EXIT_FAIL;
	}
	/* The display and host-CUDA requests against what the installed build provides. */
	{
		int boot_display = 0, want_display, console = 0;
		char boot_bdf[GS_BDF_STR_SIZE] = "";

		for (i = 0; i < n; i++) {
			struct gs_card c;

			gs_card_inspect(sysroot, &devs[i], &c);
			if (c.present && c.boot_vga == 1) {
				boot_display = 1;
				if (!boot_bdf[0])
					gs_copy(boot_bdf, sizeof(boot_bdf), devs[i].str);
			}
			console |= c.present && gs_display_console(&cfg, &c);
		}
		/* want_display is what the build must provide; console is what activation sets up. */
		want_display = cfg.display != GS_DISPLAY_OFF && boot_display;
		printf("host console: %s\n", console ? "on (the boot GPU)" : "off");
		/* A selected boot GPU with the display off: what its monitor shows, and how to turn the display on (first and last line of the warning). */
		for (i = 0; i < n && cfg_path; i++) {
			struct gs_card c;
			char text[1024], *nl, *last;

			gs_card_inspect(sysroot, &devs[i], &c);
			if (!gs_addr_listed(cfg.bdfs, cfg.nbdfs, c.pf.str) ||
			    !gs_boot_display_off_text(cfg.display, &c, gs_proxmox_host(live ? "" : sysroot), NULL, text, sizeof(text)))
				continue;
			last = strrchr(text, '\n');
			if ((nl = strchr(text, '\n')))
				*nl = '\0';
			printf("  %s\n%s%s%s", text, last ? "  " : "", last ? last + 1 : "", last ? "\n" : "");
		}
		printf("host CUDA: %s%s\n", gs_sw_name(cfg.host_cuda), have_b && b.host_cuda < 0 ? " (the installed build does not record it)" : "");
		/* Host CUDA needs NVIDIA's CUDA library too. It has no part in whether the VFs are ready. */
		if (live) {
			char cuda[2 * GS_PATH_MAX];

			if (gs_nvlibs_line(&gs_nvset_cuda, GS_MANIFEST, cfg.host_cuda == GS_SW_ON, NULL, cuda, sizeof(cuda)))
				printf("host CUDA libraries: %s\n", cuda);
		}
		/* The host desktop: NVIDIA's graphics libraries for the display build, and whether the driver accepts them. */
		{
			int want_desktop = gs_desktop_libs_wanted(sysroot, &cfg, want_display);

			if (!live) {
				printf("host desktop: %s\n", gs_host_desktop_name(cfg.host_desktop));
			} else {
				char dir[GS_PATH_MAX], version[32], bad[GS_PATH_MAX], dline[2 * GS_PATH_MAX], server[512];
				int dstate = gs_nvlibs_state(&gs_nvset_desktop, GS_MANIFEST, dir, sizeof(dir), version, sizeof(version), bad, sizeof(bad));
				int dret = gs_nvlibs_line(&gs_nvset_desktop, GS_MANIFEST, want_desktop, NULL, dline, sizeof(dline));

				if (cfg.host_desktop == GS_DESKTOP_OFF)
					printf("host desktop: off\n");
				else if (!want_display || !want_desktop)
					printf("host desktop: off (%s)\n", cfg.display == GS_DISPLAY_OFF ? "the host console is off" :
					       "no selected GPU is the boot GPU");
				else if (dstate == 1)
					printf("host desktop: on (the boot GPU %s)\n", boot_bdf);
				else if (dstate < 0)
					printf("host desktop: broken (see the line below)\n");
				else
					printf("host desktop: off (NVIDIA's graphics libraries are not installed)\n");
				if (dret)
					printf("host desktop libraries: %s\n", dline);
				if (dret == -1 && dstate < 0)
					all_ok = 0;
				if (dstate && have_b && b.client_accept[0])
					printf("host desktop: NVIDIA's driver accepts programs of version %s (this build)\n", b.client_accept);
				if (dstate && have_b && b.driver_version[0] &&
				    strcmp(b.client_accept[0] ? b.client_accept : b.driver_version, version) != 0) {
					printf("host desktop: the libraries are %s and the installed driver build accepts %s, so the driver refuses programs. "
					       "Run: " GS_NEXT_SETUP " --vgpu-bundle PATH with NVIDIA's vGPU software download of the Linux driver %s\n",
					       version, b.client_accept[0] ? b.client_accept : b.driver_version,
					       b.client_accept[0] ? b.client_accept : b.driver_version);
					all_ok = 0;
				}
				if (dstate) {
					int srv = gs_desktop_servers(sysroot, GS_LIVE_PROC, server, sizeof(server));

					if (srv == -1)
						printf("host desktop: no display server runs on an NVIDIA GPU\n");
					else if (srv == -2)
						printf("host desktop: %s is running; whether it draws with NVIDIA's driver cannot be checked without root\n", server);
					else if (srv == 1)
						printf("host desktop: %s draws with NVIDIA's driver\n", server);
					else
						printf("host desktop: %s draws in software; see the host checks below\n", server);
				}
			}
		}
		if (have_b && b.display >= 0 && want_display != b.display) {
			printf("  %s\n", want_display ? "host console: on, but the installed build lacks it" :
			       "host console: off, but the installed build has it");
			all_ok = 0;
			build_bad = 1;
		}
		if (have_b && b.display < 0 && want_display) {
			printf("  host console: unknown whether its modules are installed. Run: sudo geforce-sriov rebuild\n");
			all_ok = 0;
			build_bad = 1;
		}
		if (have_b && b.host_cuda >= 0 && cfg.host_cuda != b.host_cuda) {
			printf("  %s\n", cfg.host_cuda ? "host CUDA: on, but the installed build lacks it (nvidia-uvm)" :
			       "host CUDA: off, but the installed build has it (nvidia-uvm)");
			all_ok = 0;
			build_bad = 1;
		}
		if (!have_b && (want_display || cfg.host_cuda)) {
			printf("  geforce-sriov has no record of the installed driver build, so these settings cannot be confirmed. "
			       "Run: sudo geforce-sriov rebuild\n");
			all_ok = 0;
			build_bad = 1;
		}
	}
	/* The vGPU type table NVIDIA's daemon reads, and whether the driver registered it at this boot. */
	if (live) {
		gs_type_table_status(&cfg, NULL, o->run_dir, NULL);
		if (gs_type_table_presented_check(sysroot, &cfg, NULL, stdout, "  FAIL "))
			all_ok = 0;
	}
	gs_status_card_table(o, &cfg, sysroot, live, devs, n);
	for (i = 0; i < n; i++) {
		struct gs_card c;
		char p[GS_PATH_MAX], first[256];
		unsigned int nothers, type = 0, vfready = 0, inuse = 0;
		struct gs_vgpu_card kc;
		int with_bridge;

		gs_card_inspect(sysroot, &devs[i], &c);
		printf("\n%s", devs[i].str);
		if (!c.present) {
			printf(": not found at this address. `lspci -D -d 10de:` lists the NVIDIA GPUs, and " GS_NEXT_SETUP " selects them again\n");
			all_ok = 0;
			continue;
		}
		printf(": 10de:%04x %s driver %s\n", c.device, c.entry ? c.entry->name : "(not supported)",
		       c.driver[0] ? c.driver : "none");
		memset(&kc, 0, sizeof(kc));
		kc.cap = GS_VFS_MAX;
		if (c.entry) {
			char vfs[128], capwhy[200], mixwhy[768];
			struct gs_host th = { .sys = sysroot, .run_dir = o->run_dir ? o->run_dir : live ? GS_RUN_DIR : NULL };
			unsigned int want, capped;
			int mixed;

			/* The type table is what activation saw this boot; status never runs nvidia-smi. */
			gs_card_types_load(&th, &c);
			gs_vgpu_card_types(&cfg, &c, &kc);
			type = kc.type;
			gs_card_vfs_describe(&c, &cfg, vfs, sizeof(vfs));
			printf("  VFs configured: %s\n", vfs);
			/* NVIDIA's driver runs on the card, so activation has read, or failed to read, its memory: a failure is said, as no type size is checked. */
			if (strcmp(c.driver, "nvidia") == 0) {
				char unread[256];

				if (gs_card_unread_line(&c, unread, sizeof(unread)))
					printf("  GPU memory: %s\n", unread);
			}
			want = gs_config_vfs_for(&cfg, c.pf.str);
			if (want > gs_generation_vf_ceiling(c.entry->generation))
				want = gs_generation_vf_ceiling(c.entry->generation);
			capped = gs_card_vfs_cap(&cfg, &c, want, capwhy, sizeof(capwhy));
			/* The default count (4) is lowered to the VFs that get the type: a count the user set may hold more. */
			if (capped < want && gs_config_vfs_is_set(&cfg, c.pf.str)) {
				char fit[512];

				printf("  VF count: only %u of the %u VFs you set get a vGPU type: %s\n", capped, want, capwhy);
				if (gs_card_fit_line(&cfg, &c, fit, sizeof(fit)))
					printf("  %s\n", fit);
				printf("  Next: " GS_NEXT_SETUP " (choose \"Change the VFs and vGPU types of one card\")\n");
			} else {
				want = capped;
			}
			if ((mixed = gs_card_mixed(&cfg, &c, mixwhy, sizeof(mixwhy))) < 0) {
				printf("  per-VF vGPU types: %s\n", mixwhy);
				all_ok = 0;
			} else if (mixed > 0 && kc.mixed) {
				char sizes[256];

				gs_card_sizes_text(&cfg, &c, c.numvfs ? c.numvfs : want, sizes, sizeof(sizes));
				printf("  mixed sizes: %s\n", sizes);
			}
			{
				struct gs_host sh = { .sys = sysroot, .capture = o->unit_capture ? o->unit_capture : live ? gs_run_capture : NULL };
				char sched[512];

				if (gs_sched_status_line(&sh, &cfg, &c.pf, sched, sizeof(sched)))
					printf("  %s\n", sched);
			}
			if (gs_config_frl_for(&cfg, c.pf.str).mode == GS_FRL_OFF)
				printf("  frame-rate cap: off (activate sets it on each VF; on Proxmox the cap keeper sets it again after each VM stop)\n");
			else
				printf("  frame-rate cap: NVIDIA's default (60 FPS under best effort; equal share has none); " GS_NEXT_SETUP " can turn it off\n");
			/* A Blackwell card: what the livepatch does with an explicit vfs above the card's own count, said only when vfs is set. */
			if (gs_generation_host_totalvfs_patch(c.entry->generation)) {
				struct gs_host bh = { .sys = sysroot };
				struct gs_bw_raise raise;
				char line[640];

				gs_blackwell_raise(&bh, &cfg, have_b ? &b : NULL, &c, &raise);
				if (gs_bw_raise_line(&raise, line, sizeof(line)))
					printf("  VF count: %s\n", line);
				if (gs_bw_driver_short(&raise))
					all_ok = 0, bw_short = 1;
				if (raise.cap > raise.hw)
					printf("  VF limit: this GPU can have up to %u VFs (a %s GPU at most %u, fewer when its slot or the address space above it "
					       "holds fewer; activation may grow that space). " GS_NEXT_SETUP " sets how many\n",
					       raise.cap, gs_generation_name(c.entry->generation), gs_generation_vf_ceiling(c.entry->generation));
			}
		}
		printf("  boot GPU: %s; NVIDIA's display module (nvidia_drm) is %s\n",
		       c.boot_vga == 1 ? "yes" : c.boot_vga == 0 ? "no" : "unknown",
		       !gs_pathf(p, sizeof(p), "%s/module/nvidia_drm", sysroot) && gs_exists(p) ? "loaded" : "not loaded");
		if (gs_iommu_peers(sysroot, &c, &with_bridge, first, sizeof(first), &nothers) == 0 && nothers)
			printf("  warning: its IOMMU group %s also holds %u other device%s (first %s), which its VMs may share; see the host checks below\n",
			       c.iommu_group, nothers, nothers == 1 ? "" : "s", first);
		if (!c.has_sriov) {
			printf("  SR-IOV: off\n");
			status_next(&c, &cfg, cfg_path, &m, live);
			all_ok = 0;
			continue;
		}
		if (gs_check_presented(&c, gs_config_vfs_for(&cfg, c.pf.str), err, sizeof(err))) {
			printf("  SR-IOV: %s\n", err);
			all_ok = 0;
			continue;
		}
		printf("  SR-IOV: on, up to %u VFs, ARI %s\n", c.totalvfs, c.ari_enabled > 0 ? "on" : c.ari_enabled == 0 ? "off" : "unknown");
		if (c.vf_bars_assigned < 0)
			printf("  VF address space: unknown (the GPU's resource file cannot be read)\n");
		if (c.vf_bars_assigned == 0 || c.bar0_assigned == 0) {
			printf("  %s See " GS_DOCS_URL "recovery.md#activation-cards-and-boot\n",
			       c.bar0_assigned == 0 ? "The system did not reserve the GPU's address space (BAR0), so the GPU cannot be used this boot." :
			       "The system did not reserve address space for the VFs, so they cannot be created.");
			all_ok = 0;
		}
		if (c.numvfs == 0) {
			all_ok = 0;
			printf("  VFs: none yet; activation makes them\n");
			continue;
		}
		vfready = print_vfs(sysroot, &c, &kc, &inuse);
		if (kc.mixed)
			printf("  VFs: %u of %u ready, %u in use (mixed vGPU types)\n", vfready, c.numvfs, inuse);
		else
			printf("  VFs: %u of %u ready, %u in use (vGPU type %u)\n", vfready, c.numvfs, inuse, type);
		/* Ada: where the video memory of a VM comes from, against what the card's host use asks for (D183). Told, never judged. */
		if (live && c.entry && c.entry->generation == GS_ADA) {
			char line[768];

			gs_ada_placement_line(sysroot, &c.pf, c.numvfs, gs_card_ada_host_use(&cfg, &c), line, sizeof(line));
			printf("  %s\n", line);
		}
		if (vfready < c.numvfs)
			all_ok = 0;
		else
			ready++;
	}
	/* What the VMs hold of the selected cards: WARN and ERROR findings only, and no change to the exit status. */
	if (cfg_path && n > 0) {
		struct gs_host vh = { .sys = sysroot, .root = live ? "" : sysroot, .capture = o->unit_capture ? o->unit_capture : live ? gs_run_capture : NULL };

		gs_vm_problems(&vh, &cfg, "");
		gs_pve_sriov_print(&vh, &cfg, "", "WARN ", "");
	}
	status_unselected(sysroot, devs, n);
	/* The rest of the host checks (what the old doctor judged after install): FAIL sets the exit code, the others print. */
	if (gs_hostcheck(o, GS_HOSTCHECK_POST) == GS_EXIT_REFUSED)
		all_ok = 0;
	printf("\n");
	if (cfg.nbdfs == 0)
		printf("No GPU is set up for VMs yet.\n");
	else
		printf("%u of %u GPUs ready.\n", ready, n);
	if (mismatch)
		printf("Next: run the command above, then reboot\n");
	else if (stale)
		printf("Next: reboot (the running NVIDIA module is not the installed one)\n");
	else if (live && gs_exists(GS_ATTEMPT_MARKER))
		printf("Next: power the machine off and on (not a reboot), then run: sudo geforce-sriov activate --clear-lock && sudo geforce-sriov activate\n");
	else if (gs_activating_left(o, live, act, sizeof(act)))
		printf("Next: stop every VM that uses a vGPU, then run: sudo geforce-sriov activate\n");
	else if (cfg.nbdfs == 0)
		printf("Next: " GS_NEXT_SETUP "\n");
	else if (bw_short)
		printf("Next: sudo geforce-sriov rebuild (it builds the driver for the VF count above), then reboot\n");
	else if (ready < n)
		printf("Next: sudo geforce-sriov activate\n");
	else if (build_bad)
		printf("Next: sudo geforce-sriov rebuild, then reboot (the installed build does not match the settings above)\n");
	else if (!all_ok)
		printf("Every selected VF is ready, but a line above reports a problem.\n");
	return all_ok ? GS_EXIT_OK : GS_EXIT_FAIL;
}
