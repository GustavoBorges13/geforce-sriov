// SPDX-License-Identifier: MIT
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

#include "gs_lifecycle.h"
#include "gs_guesttools.h"
#include "gs_internal.h"
#include "gs_vm.h"
#include "gs_typetable.h"

/* ---- uninstall ------------------------------------------------------------ */

/*
 * The cards --unload acts on: the config's, and the GPUs in the loaded livepatch module's bdfs parameter, which is the authority for
 * what the module acts on. When that parameter cannot be read or parsed, safety cannot be proven: -1 with why, and the caller refuses.
 * Other SR-IOV devices (network cards) never count.
 */
static int unload_cards(const struct gs_host *h, struct gs_config *cfg, char *why, size_t len)
{
	struct gs_addr list[2 * GS_CFG_MAX_BDFS];
	unsigned int n = 0, k, j;
	char param[GS_BDF_LIST_STR_SIZE], err[512], p[GS_PATH_MAX];

	if (gs_config_load(gs_config_path(), cfg, err, sizeof(err)))
		gs_config_defaults(cfg);
	if (gs_pathf(p, sizeof(p), "%s/module/" GS_MODULE_NAME "/parameters/bdfs", h->sys) || gs_read_attr(p, param, sizeof(param)) ||
	    gs_parse_addr_list("bdfs", param, list, &n, err, sizeof(err))) {
		snprintf(why, len, "the loaded livepatch module's bdfs parameter cannot be read or parsed, so active VFs on its GPUs cannot be ruled out");
		return -1;
	}
	for (k = 0; k < n; k++) {
		for (j = 0; j < cfg->nbdfs && strcmp(cfg->bdfs[j].str, list[k].str) != 0; j++)
			;
		if (j < cfg->nbdfs)
			continue;
		if (cfg->nbdfs == GS_CFG_MAX_BDFS) {
			snprintf(why, len, "the config and the livepatch module name more GPUs than geforce-sriov handles, so active VFs cannot be ruled out");
			return -1;
		}
		cfg->bdfs[cfg->nbdfs++] = list[k];
	}
	return 0;
}

/* How many of the cards have VFs now. */
static unsigned int cards_with_vfs(const struct gs_host *h, const struct gs_config *cfg)
{
	unsigned int n = 0;

	for (unsigned int k = 0; k < cfg->nbdfs; k++) {
		struct gs_card c;

		gs_card_inspect(h->sys, &cfg->bdfs[k], &c);
		n += c.present && c.numvfs;
	}
	return n;
}

/* activation writes this before its first change and removes it only when every VF reads back ready. */
static int interrupted_activation(void)
{
	return gs_exists(GS_RUN_DIR "/" GS_ACTIVATING_NAME);
}

/* The display manager `--unload` stopped, for gs_cmd_uninstall to start again. */
static char dm_stopped[128];

/*
 * What --unload checks and does first, before anything is stopped, for the loaded livepatch module: an interrupted activation refuses,
 * and so does a running VM that holds a VF (stop it). The VFs of its cards then go through activate's own path (sriov-manage -d):
 * the livepatch hides sriov_numvfs, so writing 0 to it by hand cannot work. 0, or the exit status with the reason on standard error.
 */
int gs_uninstall_unload_prepare(const struct gs_host *h, int stop_dm)
{
	struct gs_config cfg;
	char why[512], mod[GS_PATH_MAX];
	unsigned int vfs = 0;
	int r;

	gs_config_defaults(&cfg);
	if (!gs_pathf(mod, sizeof(mod), "%s/module/" GS_MODULE_NAME, h->sys) && gs_exists(mod)) {
		if (interrupted_activation()) {
			fprintf(stderr, "geforce-sriov: refused --unload: an activation was interrupted, so the card state is unknown; power the machine off and on (not a reboot) instead\n");
			return GS_EXIT_REFUSED;
		}
		if (unload_cards(h, &cfg, why, sizeof(why))) {
			fprintf(stderr, "geforce-sriov: refused --unload: %s\n", why);
			return GS_EXIT_REFUSED;
		}
		vfs = cards_with_vfs(h, &cfg);
	}
	if (vfs && (r = gs_uninstall_modules_check(h)))
		return r;
	/* The order of activation's run-time path: what holds the GPU stops and the client modules unload, then the VFs go (with the clients loaded unbindLock cannot be taken). */
	/* The holder check comes before the first stop: a refusal leaves the daemons as they were. */
	if (vfs && (gs_gpu_quiesce_precheck(h, stop_dm, why, sizeof(why)) ||
	    gs_gpu_quiesce(h, &cfg, stop_dm, 1, 1, dm_stopped, sizeof(dm_stopped), why, sizeof(why)))) {
		fprintf(stderr, "geforce-sriov: refused --unload: %s. Stop what holds the GPU (a display manager: run again with\n"
			"--stop-display-manager), then run `sudo geforce-sriov uninstall --unload` again. Nothing is removed.\n", why);
		return GS_EXIT_FAIL;
	}
	if (vfs && gs_vfs_disable(h, &cfg, why, sizeof(why))) {
		fprintf(stderr, "geforce-sriov: refused --unload: the VFs could not be disabled: %s. Stop what uses them, then run\n"
			"`sudo geforce-sriov uninstall --unload` again. Nothing is removed.\n", why);
		return GS_EXIT_FAIL;
	}
	return 0;
}

static int livepatch_unload(void)
{
	char p[GS_PATH_MAX];
	/* rmmod needs no modules index, so it works whatever state DKMS is in. */
	const char *argv[] = { "rmmod", GS_MODULE_NAME, NULL };

	if (!gs_exists(GS_LIVE_SYSFS "/module/" GS_MODULE_NAME)) {
		printf("%s is not loaded\n", GS_MODULE_NAME);
		return 0;
	}
	gs_pathf(p, sizeof(p), GS_LIVE_SYSFS "/kernel/livepatch/%s/enabled", GS_MODULE_NAME);
	if (gs_exists(p) && gs_write_attr(p, "0")) {
		fprintf(stderr, "geforce-sriov: disabling livepatch %s failed\n", GS_MODULE_NAME);
		return GS_EXIT_FAIL;
	}
	gs_pathf(p, sizeof(p), GS_LIVE_SYSFS "/kernel/livepatch/%s", GS_MODULE_NAME);
	for (unsigned int ms = 0; gs_exists(p); ms += 100) {
		char tp[GS_PATH_MAX];
		unsigned int t = 1, e = 1;

		gs_pathf(tp, sizeof(tp), "%s/transition", p);
		if (gs_read_uint(tp, &t) == 0 && t == 0) {
			gs_pathf(tp, sizeof(tp), "%s/enabled", p);
			if (gs_read_uint(tp, &e) == 0 && e == 0)
				break;
		}
		if (ms >= 15000) {
			fprintf(stderr, "geforce-sriov: livepatch %s did not finish unpatching; module left loaded\n",
				GS_MODULE_NAME);
			return GS_EXIT_FAIL;
		}
		gs_sleep_ms(100);
	}
	if (gs_run(argv) != 0) {
		fprintf(stderr, "geforce-sriov: rmmod %s failed\n", GS_MODULE_NAME);
		return GS_EXIT_FAIL;
	}
	printf("%s unloaded\n", GS_MODULE_NAME);
	return 0;
}

/*
 * Uninstall's removal of one manifest file: removed only while install still owns it (gs_manifest_owns()),
 * so a link put in its place is kept even when it points at identical content. 1 removed; 0 kept
 * (saying why) or absent; -errno when the unlink failed.
 */
int gs_uninstall_file(const char *path, const char *want)
{
	switch (gs_manifest_owns(path, want)) {
	case OWN_ABSENT:
		return 0;
	case OWN_UNREADABLE:
		printf("kept %s (unreadable)\n", path);
		return 0;
	case OWN_CHANGED:
		printf("kept %s (changed since install)\n", path);
		return 0;
	case OWN_YES:
		break;
	}
	if (unlink(path) < 0) {
		int e = errno;

		fprintf(stderr, "geforce-sriov: removing %s failed: %s\n", path, strerror(e));
		return -e;
	}
	printf("removed %s\n", path);
	return 1;
}

/* driver --restore: 0, or its exit status with in why its reason, or its exit status when it gave none. */
static int run_restore(const char *driver, char *why, size_t len)
{
	const char *const argv[] = { driver, "--restore", NULL };
	int rc = gs_driver_step(argv, NULL, why, len, NULL);

	if (rc < 0)
		snprintf(why, len, "%.900s --restore could not run", driver);
	else if (rc && !why[0])
		snprintf(why, len, "%.900s --restore exited with %d", driver, rc);
	return rc;
}

/* The nvidia.ko the driver step restores for kernel release: modinfo's, else the DKMS path. */
static void restore_target(const char *release, char *module, size_t len)
{
	if (gs_nvidia_module_path(release, module, len))
		gs_pathf(module, len, "/lib/modules/%s/updates/dkms/nvidia.ko", release);
}

/*
 * After a restore: what is left under state/stock. A backup of nvidia.ko that is still there was not
 * put back, for another kernel or because the installed module was not this package's; the command
 * that puts it back is printed. A directory without it holds backups of other modules that were kept,
 * which the restore named when it kept them. A restore that put everything back leaves nothing here.
 */
static void other_kernels(const char *state)
{
	char stock[GS_PATH_MAX], p[GS_PATH_MAX], module[GS_PATH_MAX], core[GS_PATH_MAX];
	struct dirent **names;
	struct stat st;
	int n, i, any = 0;

	if (gs_pathf(stock, sizeof(stock), "%s/stock", state))
		return;
	n = scandir(stock, &names, NULL, alphasort);
	for (i = 0; i < n; i++) {
		const char *k = names[i]->d_name;

		if (k[0] != '.' && !gs_pathf(p, sizeof(p), "%s/%s", stock, k) && stat(p, &st) == 0 && S_ISDIR(st.st_mode)) {
			if (gs_pathf(core, sizeof(core), "%s/nvidia.ko", p) || !gs_exists(core)) {
				printf("kept %s: it holds the backups of modules that were not put back (see the lines above)\n", p);
				free(names[i]);
				continue;
			}
			if (!any++)
				printf("A backup of NVIDIA's module was not put back for these kernels; to put one back, as root:\n");
			restore_target(k, module, sizeof(module));
			printf("restore %s: cp %s %s && depmod -a %s\n", k, core, module, k);
		}
		free(names[i]);
	}
	if (n >= 0)
		free(names);
}

/*
 * The hold of nvidia in modprobe_dir, which is the user's file and stays. A hold file install wrote and
 * uninstall kept (changed since install) is still listed in m, and its "kept" line already names it.
 */
static void hold_left(const char *modprobe_dir, struct manifest *m)
{
	char files[2 * GS_PATH_MAX + 8];

	if (!gs_nvidia_hold(modprobe_dir, files, sizeof(files)) && !gs_manifest_find(m, 'f', files))
		printf("%s still holds nvidia back at boot; remove it if nothing else needs it\n", files);
}

/*
 * What stays in the state directory because the user may still want it, each said with how to delete it: NVIDIA's package as
 * install extracted it (state/nvidia: a reinstall uses it again, and NVIDIA's own installation came from it), and the copies
 * of VM definitions the vm commands saved before an edit (state/vm-backups: the way back for a VM that still has a GPU attached).
 */
static void package_left(const char *state)
{
	char nv[GS_PATH_MAX], vb[GS_PATH_MAX], in[GS_PATH_MAX];
	struct dirent **names;
	int n, others = 0, have_nv, have_vb;

	have_nv = !gs_pathf(nv, sizeof(nv), "%s/nvidia", state) && gs_exists(nv);
	have_vb = !gs_pathf(vb, sizeof(vb), "%s/" GS_VM_BACKUPS_NAME, state) && gs_exists(vb);
	if (!gs_pathf(in, sizeof(in), "%s/" GS_INPUTS_NAME, state) && gs_exists(in))
		printf("kept %s/: the files install took for the host console and host CUDA. The next install uses them without\n"
		       "--vgpu-bundle or --nvkms-source; delete them with `sudo rm -r %s` when you do not need them.\n", in, in);
	if (!have_nv && !have_vb)
		return;
	n = scandir(state, &names, NULL, alphasort);
	for (int i = 0; i < n; i++) {
		others += names[i]->d_name[0] != '.' && strcmp(names[i]->d_name, "nvidia") != 0 &&
			  strcmp(names[i]->d_name, GS_VM_BACKUPS_NAME) != 0 && strcmp(names[i]->d_name, GS_FORMAT_NAME) != 0;
		free(names[i]);
	}
	if (n >= 0)
		free(names);
	if (have_nv && !have_vb && !others)
		printf("kept %s/: NVIDIA's host driver package as install extracted it, and the only thing left in %s.\n"
		       "geforce-sriov no longer uses it; `sudo rm -r %s` removes both when you do not need it.\n", nv, state, state);
	else if (have_nv)
		printf("kept %s/: NVIDIA's host driver package as install extracted it. geforce-sriov no longer uses it;\n"
		       "delete it with `sudo rm -r %s` when you do not need it.\n", nv, nv);
	if (have_vb)
		printf("kept %s/: the copies of VM definitions that `vm attach` and `vm detach` saved before editing a VM, each with its\n"
		       "`restore:` command. geforce-sriov no longer uses them; delete them with `sudo rm -r %s` when you do not need them.\n", vb, vb);
	if (have_nv && have_vb && !others)
		printf("They are all that is left in %s; `sudo rm -r %s` removes it.\n", state, state);
}

int gs_uninstall_files(const char *path, const char *modprobe_dir, const char *const keep[])
{
	static const char suffix[] = "/geforce-sriov-driver";
	struct manifest *m = calloc(1, sizeof(*m));
	const char *slash = strrchr(path, '/');
	char driver[GS_PATH_MAX] = "", driver_sha[65] = "", why[1024] = "", dir[GS_PATH_MAX] = "";
	unsigned int i, kept = 0, files = 0;
	int r, rc = GS_EXIT_OK, restored = 1, changed = 0;

	if (!m)
		return GS_EXIT_FAIL;
	if ((r = gs_manifest_load(path, m))) {
		fprintf(stderr, "geforce-sriov: %s is corrupt (%s); nothing removed\n", path, strerror(-r));
		free(m);
		return GS_EXIT_FAIL;
	}
	/*
	 * The driver step keeps NVIDIA's backup and its own record outside the install manifest, so ask it
	 * to put the stock module back. It restores only while the installed module is still the one it
	 * installed, and reports when there is nothing to do. The path comes from the manifest, because
	 * --prefix can put it anywhere, and the script runs as root only while it is still the file install
	 * wrote (gs_manifest_owns()). When it fails or is not run, it stays, so the user can run it again.
	 */
	for (i = 0; i < m->n && !driver[0]; i++) {
		size_t len = strlen(m->e[i].path);

		if (m->e[i].type == 'f' && len > sizeof(suffix) - 1 &&
		    strcmp(m->e[i].path + len - (sizeof(suffix) - 1), suffix) == 0) {
			gs_copy(driver, sizeof(driver), m->e[i].path);
			gs_copy(driver_sha, sizeof(driver_sha), m->e[i].sha);
		}
	}
	if (driver[0] && !gs_exists(driver)) {
		printf("kept NVIDIA's files: %s is already gone\n", driver);
	} else if (driver[0] && gs_manifest_owns(driver, driver_sha) != OWN_YES) {
		snprintf(why, sizeof(why), "%.900s changed since install, not run", driver);
		restored = 0;
		changed = 1;
	} else if (driver[0] && run_restore(driver, why, sizeof(why)) != 0) {
		restored = 0;
	}
	/* The links first: each is this package's while it still names the file it was made for. */
	for (i = 0; i < m->n; i++) {
		char to[sizeof(m->e[i].sha)];
		ssize_t n;

		if (m->e[i].type != 'l' || !gs_exists(m->e[i].path))
			continue;
		n = readlink(m->e[i].path, to, sizeof(to) - 1);
		if (n <= 0 || (to[n] = '\0', strcmp(to, m->e[i].sha) != 0))
			printf("kept %s (changed since install)\n", m->e[i].path);
		else if (unlink(m->e[i].path) == 0)
			printf("removed %s\n", m->e[i].path);
		else
			rc = GS_EXIT_FAIL;
	}
	/*
	 * The EGL vendor and platform files of the desktop set (the GBM link went above) before the others, and its
	 * output-class file last: NVIDIA's EGL is never reachable while X is not on NVIDIA's driver.
	 */
	for (int pass = 0; pass < 3; pass++) {
		for (i = 0; i < m->n; i++) {
			size_t k = 0;

			if (m->e[i].type != 'f' || (!restored && strcmp(m->e[i].path, driver) == 0) || gs_nvlibs_pass('f', m->e[i].path) != pass)
				continue;
			while (keep && keep[k] && strcmp(keep[k], m->e[i].path) != 0)
				k++;
			if ((!keep || !keep[k]) && gs_uninstall_file(m->e[i].path, m->e[i].sha) < 0)
				rc = GS_EXIT_FAIL;
		}
	}
	/* A previous copy install kept for a rollback and a killed run never dropped is this package's too: nothing is left behind. */
	for (i = 0; i < m->n; i++) {
		char prev[GS_PATH_MAX];

		if (m->e[i].type == 'f' && !gs_pathf(prev, sizeof(prev), "%s" GS_PREV_SUFFIX, m->e[i].path))
			unlink(prev);
	}
	/*
	 * The package's library directory holds only its own libraries: every libgeforce_sriov.so* file there is this package's,
	 * so it goes and the directory can go with it. The directory comes from any entry in it: the record lists it only when this
	 * install created it.
	 */
	{
		static const char libdir[] = "/lib/geforce-sriov";
		char lib_dir[GS_PATH_MAX] = "";
		struct dirent *de;
		DIR *d;

		for (i = 0; i < m->n && !lib_dir[0]; i++) {
			const char *p = m->e[i].path, *end = m->e[i].type == 'd' ? p + strlen(p) : strrchr(p, '/');

			if (end && end - p >= (ptrdiff_t)sizeof(libdir) - 1 && strncmp(end - (sizeof(libdir) - 1), libdir, sizeof(libdir) - 1) == 0)
				gs_pathf(lib_dir, sizeof(lib_dir), "%.*s", (int)(end - p), p);
		}
		if (lib_dir[0] && (d = opendir(lib_dir))) {
			while ((de = readdir(d))) {
				char lib[GS_PATH_MAX];
				struct stat st;

				if (strncmp(de->d_name, "libgeforce_sriov.so", 19) != 0 ||
				    gs_pathf(lib, sizeof(lib), "%s/%s", lib_dir, de->d_name) || lstat(lib, &st) || !S_ISREG(st.st_mode))
					continue;
				if (unlink(lib) == 0)
					printf("removed %s\n", lib);
				else
					rc = GS_EXIT_FAIL;
			}
			closedir(d);
			if (rmdir(lib_dir) == 0)
				printf("removed %s/\n", lib_dir);
		}
	}
	/*
	 * What is still there stays in the manifest, so a later install takes it over and a later uninstall removes it. A file set aside
	 * for NVIDIA's libraries goes back where the file of the set is gone (it stays listed when it is not put back), and the
	 * directories go once empty after that.
	 */
	for (i = 0; i < m->n; i++) {
		if (!strchr("dvb", m->e[i].type) && !gs_exists(m->e[i].path))
			continue;
		m->e[kept++] = m->e[i];
	}
	m->n = kept;
	{
		const struct gs_nvlibs_io io = { gs_run, gs_run_capture };

		gs_nvlibs_restore(m, "", &io);
	}
	kept = 0;
	for (i = m->n; i-- > 0;)
		if (m->e[i].type == 'd' && rmdir(m->e[i].path) == 0)
			printf("removed %s/\n", m->e[i].path);
	for (i = 0; i < m->n; i++) {
		if (m->e[i].type == 'd' && !gs_exists(m->e[i].path))
			continue;
		files += m->e[i].type != 'd' && m->e[i].type != 's';
		m->e[kept++] = m->e[i];
	}
	m->n = kept;
	if (slash && slash != path)
		gs_pathf(dir, sizeof(dir), "%.*s", (int)(slash - path), path);
	/*
	 * The inputs the driver step kept (NVIDIA's public source and the Linux driver package's files, public downloads) stay: the install
	 * that follows an uninstall needs no flag for them. package_left() names them. A restore still owed keeps
	 * the other records.
	 */
	if (dir[0]) {
		/* What an install --driver-file that was killed left behind: the copy of the package it ran. */
		char left[GS_PATH_MAX];
		const char *rm_left[] = { "rm", "-rf", "--", left, NULL };

		if (!gs_pathf(left, sizeof(left), "%s/" GS_PACKAGE_COPY_NAME, dir) && gs_exists(left) && gs_run(rm_left) == 0)
			printf("removed %s/ (left by an install that did not finish)\n", left);
	}
	if (restored && dir[0]) {
		char inputs[GS_PATH_MAX];

		/* The table of the card's vGPU types that activation kept for the boot's default count: a record, not an installed file. */
		if (!gs_pathf(inputs, sizeof(inputs), "%s/" GS_TYPEPLAN_NAME, dir) && unlink(inputs) < 0 && errno != ENOENT) {
			fprintf(stderr, "geforce-sriov: removing %s failed\n", inputs);
			rc = GS_EXIT_FAIL;
		}
		/* The attachment signatures `vm check` kept to tell a change once: a record too. The VM backups beside it are the user's and stay. */
		if (!gs_pathf(inputs, sizeof(inputs), "%s/" GS_VM_SEEN_NAME, dir) && unlink(inputs) < 0 && errno != ENOENT) {
			fprintf(stderr, "geforce-sriov: removing %s failed\n", inputs);
			rc = GS_EXIT_FAIL;
		}
		/* The window fit activation kept: a record too. */
		if (!gs_pathf(inputs, sizeof(inputs), "%s/" GS_WINDOW_FIT_NAME, dir) && unlink(inputs) < 0 && errno != ENOENT) {
			fprintf(stderr, "geforce-sriov: removing %s failed\n", inputs);
			rc = GS_EXIT_FAIL;
		}
		/* The vGPU type table setup and activation wrote, its record, and the environment file the vgpud drop-in read. */
		if (gs_type_table_remove(dir))
			rc = GS_EXIT_FAIL;
	}
	if (restored) {
		if (files) {
			if ((r = gs_manifest_save(path, m))) {
				fprintf(stderr, "geforce-sriov: writing %s failed: %s\n", path, strerror(-r));
				rc = GS_EXIT_FAIL;
			} else {
				printf("kept %s: it lists the files kept above, so a later install or uninstall still owns them\n",
				       path);
			}
		} else if (unlink(path) < 0 && errno != ENOENT) {
			rc = GS_EXIT_FAIL;
		} else if (dir[0] && rmdir(dir) == 0) {
			/* The manifest's directory (GS_STATE_DIR) goes too once nothing else is in it. */
			printf("removed %s/\n", dir);
		}
		if (dir[0]) {
			other_kernels(dir);
			package_left(dir);
		}
		printf("NVIDIA's own host driver (the nvidia DKMS module, the nvidia-* tools and libraries) stays installed: uninstall removes only\n"
		       "what this package added. `sudo nvidia-uninstall` removes NVIDIA's driver too. Run it only with no VM running and no VFs:\n"
		       "after the reboot that follows this uninstall, or right after `uninstall --unload`. NVIDIA's uninstaller unloads\n"
		       "nvidia_vgpu_vfio and disables SR-IOV itself, which can crash the host while VFs exist.\n");
		hold_left(modprobe_dir, m);
		free(m);
		return rc;
	}
	if ((r = gs_manifest_save(path, m)))
		fprintf(stderr, "geforce-sriov: writing %s failed: %s\n", path, strerror(-r));
	{
		struct utsname u;
		char module[GS_PATH_MAX] = "";
		const char *release = uname(&u) == 0 ? u.release : "<kernel>";

		restore_target(release, module, sizeof(module));
		/* A script changed since install is not to be run as root: point at the reinstall instead. */
		if (changed)
			fprintf(stderr, "NVIDIA's module was not restored: %s. Check that file, or put the installed copy back "
				"with `sudo ./geforce-sriov install` in the source folder, then run `sudo geforce-sriov uninstall` again; or run: sudo cp ", why);
		else
			fprintf(stderr, "NVIDIA's module was not restored: %s. Fix that, then run `sudo %s --restore`, or run: sudo cp ",
				why, driver);
		fprintf(stderr, GS_STATE_DIR "/stock/%s/nvidia.ko %s && sudo depmod -a %s. For the plugin link and the modprobe "
			"file, see " GS_DOCS_URL "driver-patch.md#reverting\n", release, module, release);
	}
	hold_left(modprobe_dir, m);
	free(m);
	return GS_EXIT_FAIL;
}

/* dkms remove of this version of pkg, every kernel: GS_EXIT_OK, or GS_EXIT_FAIL with the failure said. */
static int dkms_remove(const struct gs_dkms_pkg *pkg)
{
	return gs_dkms_remove(pkg, gs_run);
}

/*
 * The version stamp in state_dir goes only with an uninstall that finished (rc is GS_EXIT_OK): while anything is
 * left that a run again would remove (a restore, a unit, the DKMS registration), the stamp stays, so that the
 * install of the same version is not refused over it. The state directory goes with it when it is empty.
 */
void gs_format_release(const char *state_dir, int rc)
{
	char p[GS_PATH_MAX];

	if (rc != GS_EXIT_OK || gs_pathf(p, sizeof(p), "%s/" GS_FORMAT_NAME, state_dir))
		return;
	if ((unlink(p) == 0 || errno == ENOENT) && rmdir(state_dir) == 0)
		printf("removed %s/\n", state_dir);
}

/*
 * Uninstall's last step for the two directories it names: each goes only when it is empty at the end, by rmdir, so a
 * directory that still holds a kept file (an edited config, the activation lock) stays with it. Never recursive.
 * A directory that install found already there is not in the manifest, so this is the only place that removes it.
 */
void gs_uninstall_empty_dirs(const char *config_dir, const char *state_dir)
{
	const char *const dirs[] = { config_dir, state_dir };

	for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++)
		if (rmdir(dirs[i]) == 0)
			printf("removed %s/\n", dirs[i]);
}

/*
 * `uninstall --unload` takes the VFs down and, with P8, unloads NVIDIA's modules: both only while no running VM holds a VF
 * (src/vfuse.c). A vGPU type on a VF is not use. 0, or GS_EXIT_REFUSED with the reason and the way out on standard error.
 */
int gs_uninstall_modules_check(const struct gs_host *h)
{
	char why[320];
	int r = gs_vm_holds_vf(h, why, sizeof(why));

	if (r < 0)
		fprintf(stderr, "geforce-sriov: refused --unload: %s\n", why);
	else if (r > 0)
		fprintf(stderr, "geforce-sriov: refused --unload: a running VM holds a VF (%s). --unload disables the VFs only while no VM uses\n"
			"one: stop the VMs that use a vGPU, then run `sudo geforce-sriov uninstall --unload` again\n", why);
	return r ? GS_EXIT_REFUSED : 0;
}

/* nvidia_vgpu_vfio, then nvidia: what is left once the clients are gone and no VF exists (gs_module_unload refuses both otherwise). 0, or -1 with why. */
static int unload_stack(const struct gs_host *h, char *why, size_t len)
{
	int r;

	if ((r = gs_module_unload(h, "nvidia_vgpu_vfio", why, len)))
		return r;
	return gs_module_unload(h, "nvidia", why, len);
}

/* The modules in the order they unload (the livepatch module is gone by now): what holds them stops (gs_gpu_quiesce), then vfio and nvidia. 0, or -1 with why. */
int gs_modules_unload(const struct gs_host *h, char *why, size_t len)
{
	struct gs_config none;
	char unit[8];
	int r;

	/* A VF refuses before anything stops: the clients are not unloaded for a vfio that cannot follow. */
	if (gs_unload_blocked_by_vfs(h, "nvidia", why, len))
		return -1;
	gs_config_defaults(&none);
	if ((r = gs_gpu_quiesce(h, &none, 0, 1, 1, unit, sizeof(unit), why, len)))
		return r;
	return unload_stack(h, why, len);
}

/*
 * NVIDIA's open modules, which the boot after an uninstall loads again, are unloaded while nothing uses them: no
 * geforce-sriov module, no VM that holds a VF, no VF, no client. 1 when they were unloaded (said); 0 when none are loaded or
 * something uses them, which the caller's refusal then names.
 */
int gs_unload_open_modules(const struct gs_host *h, enum gs_nv_module loaded)
{
	char why[512];

	if (loaded != GS_NV_MODULE_OPEN || gs_module_loaded(h, GS_MODULE_NAME) ||
	    gs_vm_holds_vf(h, why, sizeof(why)) != 0 || gs_modules_unload(h, why, sizeof(why)))
		return 0;
	printf("NVIDIA's open modules were loaded and nothing used them: unloaded, so that NVIDIA's installer can replace them.\n");
	return 1;
}

/*
 * The last lines of uninstall: what stays loaded and the reboot.
 */
void gs_uninstall_closing(const struct gs_host *h, int unload)
{
	if (!unload && gs_module_loaded(h, GS_MODULE_NAME))
		printf("%s stays loaded until the next boot.\n", GS_MODULE_NAME);
	if (gs_module_loaded(h, "nvidia") || gs_module_loaded(h, GS_MODULE_NAME))
		printf("Next: reboot. The loaded modules and the GPUs keep their current state until then.\n"
		       "After the reboot, NVIDIA's own vGPU driver is back and does not drive GeForce cards; install a GeForce driver if you need one.\n");
}

static int uninstall_run(int unload, int stop_dm)
{
	static const char *const units[] = { GS_UNIT_LIVEPATCH, GS_UNIT_ACTIVATE };
	static const char *const files[] = { UNIT_DIR "/" GS_UNIT_LIVEPATCH, UNIT_DIR "/" GS_UNIT_ACTIVATE };
	const char *keep[3] = { NULL, NULL, NULL };
	unsigned int nkeep = 0;
	struct manifest *m;
	char prog[GS_PATH_MAX];
	int r, rc = GS_EXIT_OK, cuda, desktop;

	/* Another version's installation is removed by that version's own uninstall, never through its manifest by this one. */
	{
		char why[512], fixes[1024];

		if (gs_other_install("", GS_DEFAULT_PREFIX "/bin", why, sizeof(why), fixes, sizeof(fixes))) {
			gs_other_install_refusal(why, fixes);
			return GS_EXIT_REFUSED;
		}
	}
	if ((r = gs_lock()))
		return r;
	/*
	 * Unload first: after `dkms remove` the module is gone from the modprobe index and
	 * `modprobe -r` can no longer find it. The refusals (an interrupted activation, a VM that holds a VF) come before anything is
	 * stopped; then the VFs go, which the livepatch's rmmod needs.
	 */
	if (unload && ((r = gs_uninstall_unload_prepare(&gs_host_live, stop_dm)) || (r = livepatch_unload()))) {
		fprintf(stderr, "geforce-sriov: nothing removed, for the reason above\n");
		return r;
	}
	m = calloc(1, sizeof(*m));
	if (!m)
		return GS_EXIT_FAIL;
	if ((r = gs_manifest_load(GS_MANIFEST, m))) {
		fprintf(stderr, "geforce-sriov: %s is corrupt (%s); nothing removed\n", GS_MANIFEST, strerror(-r));
		free(m);
		return GS_EXIT_FAIL;
	}
	r = m->n;
	free(m);
	/* NVIDIA's libraries of the two sets: the loader's cache is made again below once they are gone. */
	{
		char d[GS_PATH_MAX], v[32], b[GS_PATH_MAX];

		cuda = gs_nvlibs_state(&gs_nvset_cuda, GS_MANIFEST, d, sizeof(d), v, sizeof(v), b, sizeof(b)) != 0;
		desktop = gs_nvlibs_state(&gs_nvset_desktop, GS_MANIFEST, d, sizeof(d), v, sizeof(v), b, sizeof(b)) != 0;
	}
	/* The guest tools ISO leaves every VM drive before its file goes, while the record of it is still there. */
	gs_guesttools_uninstall(&gs_host_live);
	if (r == 0) {
		/* An uninstall that failed at DKMS left no manifest: the registrations are still removed here, and the stamp stays until they are. */
		const int lp = gs_exists("/var/lib/dkms/" GS_DKMS_NAME);

		if (lp && dkms_remove(&gs_dkms_livepatch) != GS_EXIT_OK)
			rc = GS_EXIT_FAIL;
		if (!lp)
			printf("geforce-sriov is not installed on this host (%s is absent).\n", GS_MANIFEST);
		gs_format_release(GS_STATE_DIR, rc);
		gs_uninstall_empty_dirs(GS_CONFIG_DIR, GS_STATE_DIR);
		return rc;
	}

	/* The cap keeper's watch (Proxmox hosts) may be running, started by activation; its files go with the manifest, so it is stopped first. */
	if (gs_exists(UNIT_DIR "/" GS_UNIT_RETYPE_PATH) && !gs_find_program("systemctl", prog, sizeof(prog))) {
		const char *argv[] = { "systemctl", "stop", GS_UNIT_RETYPE_PATH, GS_UNIT_RETYPE, NULL };

		gs_run(argv);
	}
	/* A unit whose disable failed keeps its file, so that uninstall run again still finds it to disable. */
	for (size_t u = 0; u < sizeof(units) / sizeof(units[0]); u++) {
		const char *argv[] = { "systemctl", "disable", units[u], NULL };

		if (gs_find_program("systemctl", prog, sizeof(prog)) || !gs_exists(files[u]) || gs_run(argv) == 0)
			continue;
		fprintf(stderr, "geforce-sriov: systemctl disable %s failed; kept %s so that uninstall run again\n"
			"disables and removes it\n", units[u], files[u]);
		keep[nkeep++] = files[u];
		rc = GS_EXIT_FAIL;
	}
	/* Only our DKMS registration goes. `dkms status` still lists nvidia/<version>: that is NVIDIA's own entry from its installer (--dkms), the stock driver the restore put back. */
	if (gs_exists("/var/lib/dkms/" GS_DKMS_NAME) && dkms_remove(&gs_dkms_livepatch) != GS_EXIT_OK)
		rc = GS_EXIT_FAIL;
	/* NVIDIA's CUDA and graphics libraries that a driver step left for an install that did not finish. */
	for (size_t s = 0; s < 2; s++) {
		const char *stage = s ? GS_GL_STAGE : GS_CUDA_STAGE;
		const char *argv[] = { "rm", "-rf", "--", stage, NULL };

		if (gs_exists(stage) && gs_run(argv) == 0)
			printf("removed %s/\n", stage);
	}
	/* The driver step's log is not an installed file; it goes with the rest. */
	if (unlink(GS_DRIVER_LOG) == 0)
		printf("removed %s\n", GS_DRIVER_LOG);
	/* The kernel hook itself is an installed file; what it left (its log and its failure reports) goes here. */
	if (gs_exists(GS_KERNEL_HOOK_LOGS)) {
		const char *argv[] = { "rm", "-rf", "--", GS_KERNEL_HOOK_LOGS, NULL };

		if (gs_run(argv) == 0)
			printf("removed %s/\n", GS_KERNEL_HOOK_LOGS);
	}
	if (gs_exists(GS_KERNEL_HOOK_FAILED)) {
		const char *argv[] = { "rm", "-rf", "--", GS_KERNEL_HOOK_FAILED, NULL };

		if (gs_run(argv) == 0)
			printf("removed %s/\n", GS_KERNEL_HOOK_FAILED);
	}
	if (gs_uninstall_files(GS_MANIFEST, "/etc/modprobe.d", keep) != GS_EXIT_OK)
		rc = GS_EXIT_FAIL;
	if (cuda || desktop) {
		const char *argv[] = { "ldconfig", NULL };

		if (gs_run(argv) != 0)
			fprintf(stderr, "geforce-sriov: warning: ldconfig failed. Run `sudo ldconfig`, so that the loader forgets NVIDIA's %s\n"
				"libraries, which are removed.\n", desktop && !cuda ? "graphics" : desktop ? "CUDA and graphics" : "CUDA");
	}
	gs_format_release(GS_STATE_DIR, rc);
	gs_uninstall_empty_dirs(GS_CONFIG_DIR, GS_STATE_DIR);
	/* The preparation guard is not an installed file: a reinstall must still see it. */
	if (gs_exists(GS_ATTEMPT_MARKER))
		printf("kept activation lock %s: an activation did not finish, so power the machine off and on (not a reboot).\n"
		       "The lock blocks activation after a reinstall until `sudo geforce-sriov activate --clear-lock` clears it;\n"
		       "without a reinstall, delete it after the power-off: sudo rm %s\n", GS_ATTEMPT_MARKER, GS_ATTEMPT_MARKER);
	if (gs_find_program("systemctl", prog, sizeof(prog)) == 0) {
		const char *argv[] = { "systemctl", "daemon-reload", NULL };

		gs_run(argv);
	}
	gs_uninstall_closing(&gs_host_live, unload);
	return rc;
}

/* The display manager that `--unload` stopped is started again whatever the run did: a refusal leaves the desktop as it found it. */
int gs_cmd_uninstall(int unload, int stop_dm)
{
	int rc;

	/* --stop-display-manager stops it for the run: a signal waits until it is started again. */
	if (unload && stop_dm)
		gs_signals_hold();
	rc = uninstall_run(unload, stop_dm);
	if (dm_stopped[0]) {
		const char *argv[] = { "systemctl", "start", dm_stopped, NULL };

		printf("systemctl start %s\n", dm_stopped);
		if (gs_run(argv))
			fprintf(stderr, "geforce-sriov: systemctl start %s failed; start the display manager by hand\n", dm_stopped);
		dm_stopped[0] = '\0';
	}
	if (unload && stop_dm)
		gs_signals_release();
	return rc;
}
