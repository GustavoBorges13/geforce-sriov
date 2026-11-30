// SPDX-License-Identifier: MIT
/*
 * geforce-sriov activation: the runtime command (`geforce-sriov activate`, which the boot unit runs).
 *
 * It brings the selected GPUs up from a cold, NVIDIA-bound or already-enabled state, and
 * the former preparation duties are part of it. It runs in phases A-E (SPEC section 5,
 * P0-FLOW-DESIGN sections 2-4):
 *
 *   A read-only preflight: guard, selection, identity, build, clients, display plan,
 *     resource fit. `--dry-run` stops here and prints the conditional plan.
 *   B quiesce: stop the display manager only with consent, write the guard and the
 *     `activating` marker.
 *   C power and reveal: wake the cards, reuse or load the livepatch, hand the firmware
 *     framebuffer over, load nvidia and (display path) nvidia_modeset then nvidia_drm, both with gpu_allow.
 *   D empty-bus resize, per card needing it: bridge power/control=on with read-back,
 *     bounded remove of companions then PF, empty-bus verification, ONE bridge-scoped
 *     rescan, identity/SR-IOV/VF BAR/MSI-X/ARI verification.
 *   E enable and finish: unload nvidia_drm then nvidia_modeset only with zero VFs,
 *     sriov-manage -e once per card, nvidia_vgpu_vfio, vgpud, manager,
 *     display reload, VF type and power readback, optional nvidia_uvm, display manager
 *     restart.
 *
 * At boot the two units split E where NVIDIA's daemons start (enum gs_act_stage): geforce-sriov-activate.service runs up to the type
 * table and is ordered before nvidia-vgpud and nvidia-vgpu-mgr, so systemd starts them once, after the VFs;
 * geforce-sriov-activate-finish.service, ordered after them, runs the rest.
 *
 * Every write and process step goes through the struct gs_host callbacks, so the whole
 * transaction can be driven by the simulated host in tests/test_lifecycle.c.
 */
#include <ctype.h>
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
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <sys/utsname.h>

#include "gs_lifecycle.h"
#include "gs_window.h"
#include "gs_internal.h"
#include "gs_vm.h"
#include "gs_typetable.h"


static int wait_exists(const char *path, int want, unsigned int ms);
static int node_holder(const struct gs_host *h, int gpu, char *line, size_t len);
static int wait_attr_eq(const char *path, const char *want, unsigned int ms);

/* The loops below end on elapsed time, so the cost of one iteration (a read, a `systemctl`) does not extend them. */
static unsigned long long mono_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (unsigned long long)ts.tv_sec * 1000u + (unsigned long long)ts.tv_nsec / 1000000u;
}
#define POLL_ELAPSED(t0) ((unsigned int)(mono_ms() - (t0)))

/* One host write through the deadline callback, or the synchronous one when there is none. */
static int sysfs_write(const struct gs_host *h, const char *path, const char *value, unsigned int ms)
{
	gs_notify_extend(ms);
	if (h->write_attr_deadline)
		return h->write_attr_deadline(h, path, value, ms);
	return h->write_attr ? h->write_attr(path, value) : -ENOSYS;
}

/* ---- configuration -------------------------------------------------------- */

/* Every parent directory of path must be a root-owned directory nobody else can write. */
static int parents_safe(const char *path, char *why, size_t len)
{
	char dir[GS_PATH_MAX], *slash;
	struct stat st;

	gs_copy(dir, sizeof(dir), path);
	while ((slash = strrchr(dir, '/')) != NULL) {
		*slash = '\0';
		if (!dir[0])
			break;
		if (stat(dir, &st) < 0)
			return snprintf(why, len, "%.300s: %s", dir, strerror(errno)), -1;
		if (!S_ISDIR(st.st_mode) || st.st_uid != 0 || (st.st_mode & 022))
			return snprintf(why, len, "%.300s is not a root-owned directory others cannot write", dir), -1;
	}
	return 0;
}

/*
 * Root's configuration: opened once without following links, checked through the same
 * descriptor (owner, mode, type, parents) and parsed from it, so no check/use gap exists.
 * The same rules the old live loader used, now owned by the one runtime command.
 */
static int load_live_config(const char *path, struct gs_config *cfg)
{
	char err[512] = "cannot stat the open file", *buf;
	struct stat st;
	size_t off = 0;
	int fd, r;

	cfg->present = 0;
	if (path[0] != '/') {
		fprintf(stderr, "geforce-sriov: refusing config %s: $%s must be an absolute path\n", path, GS_CONFIG_ENV);
		return GS_EXIT_REFUSED;
	}
	fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0) {
		if (errno == ENOENT) {
			fprintf(stderr, "geforce-sriov: no GPU is set up for VMs yet (%s does not exist). Run: sudo geforce-sriov setup\n",
				path);
			return GS_EXIT_REFUSED;
		}
		fprintf(stderr, "geforce-sriov: refusing config %s: %s\n", path, strerror(errno));
		return GS_EXIT_REFUSED;
	}
	if (fstat(fd, &st) < 0) {
		fprintf(stderr, "geforce-sriov: refusing config %s: %s\n", path, strerror(errno));
		close(fd);
		return GS_EXIT_REFUSED;
	}
	if (!S_ISREG(st.st_mode))
		snprintf(err, sizeof(err), "%.300s is not a regular file", path);
	else if (st.st_uid != 0)
		snprintf(err, sizeof(err), "%.300s is not owned by root", path);
	else if (st.st_mode & 022)
		snprintf(err, sizeof(err), "%.300s is group- or world-writable", path);
	else if (parents_safe(path, err, sizeof(err)))
		;
	else
		err[0] = '\0';
	if (err[0]) {
		fprintf(stderr, "geforce-sriov: refusing config: %s\n", err);
		close(fd);
		return GS_EXIT_REFUSED;
	}
	buf = malloc(GS_CONFIG_MAX_BYTES + 2);
	if (!buf) {
		close(fd);
		return GS_EXIT_FAIL;
	}
	for (;;) {
		ssize_t n = read(fd, buf + off, GS_CONFIG_MAX_BYTES + 1 - off);

		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0) {
			fprintf(stderr, "geforce-sriov: refusing config %s: read failed: %s\n", path, strerror(errno));
			free(buf);
			close(fd);
			return GS_EXIT_REFUSED;
		}
		if (n == 0)
			break;
		off += (size_t)n;
		if (off > GS_CONFIG_MAX_BYTES)
			break;
	}
	close(fd);
	buf[off] = '\0';
	r = gs_config_parse(buf, off, cfg, err, sizeof(err));
	free(buf);
	if (r) {
		fprintf(stderr, "geforce-sriov: config: %s: %s\n", path, err);
		return GS_EXIT_REFUSED;
	}
	if (cfg->nbdfs == 0) {
		fprintf(stderr, "geforce-sriov: no GPU is set up for VMs yet. Run: sudo geforce-sriov setup\n");
		return GS_EXIT_REFUSED;
	}
	return 0;
}

/* ---- markers: the recovery guard and the activating record ---------------- */

static int boot_uuid(const char *s)
{
	if (strlen(s) != 36)
		return 0;
	for (size_t i = 0; i < 36; i++) {
		if (i == 8 || i == 13 || i == 18 || i == 23) {
			if (s[i] != '-')
				return 0;
		} else if (!isxdigit((unsigned char)s[i])) {
			return 0;
		}
	}
	return 1;
}

/* 1 when the guard at path names exactly one valid boot ID and it is not this boot's. The early livepatch then loads and keeps
 * the guard; the boot activation and install remove it with one line (gs_guard_clear_stale()), so a hung activation of an
 * earlier boot never blocks this one in silence. Unknown, malformed and duplicate IDs fail closed: the guard stays and
 * activation refuses with exit 5. */
static int guard_from_previous_boot(const struct gs_host *h, const char *path)
{
	char current[64], procpath[GS_PATH_MAX], *data, *line, *save = NULL;
	size_t len;
	int seen = 0, different = 0;

	if (gs_pathf(procpath, sizeof(procpath), "%s/sys/kernel/random/boot_id", h->proc) ||
	    gs_read_attr(procpath, current, sizeof(current)) || !boot_uuid(current) ||
	    gs_read_whole(path, &data, &len, 4096))
		return 0;
	for (line = strtok_r(data, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
		if (strncmp(line, "boot_id=", 8) != 0)
			continue;
		seen++;
		different = boot_uuid(line + 8) && strcasecmp(line + 8, current) != 0;
	}
	free(data);
	return seen == 1 && different;
}

static int write_marker(const struct gs_host *h, const char *bdfs, const char *step)
{
	char boot[64] = "unknown", buf[1024], path[GS_PATH_MAX];
	int n, r;

	if (gs_pathf(path, sizeof(path), "%s/sys/kernel/random/boot_id", h->proc) ||
	    gs_read_attr(path, boot, sizeof(boot)))
		gs_copy(boot, sizeof(boot), "unknown");
	n = snprintf(buf, sizeof(buf), "boot_id=%s\ntime=%lld\nbdfs=%s\nstep=%s\n", boot, (long long)time(NULL), bdfs,
		     step);
	if (n < 0 || (size_t)n >= sizeof(buf))
		return -EOVERFLOW;
	if (gs_pathf(path, sizeof(path), "%s/" GS_ATTEMPT_NAME, h->state_dir))
		return -ENAMETOOLONG;
	r = gs_mkdir_p(h->state_dir, 0755);
	if (r)
		return r;
	return gs_write_file_atomic(path, buf, (size_t)n, 0644);
}

static int clear_marker(const struct gs_host *h)
{
	char path[GS_PATH_MAX];

	if (gs_pathf(path, sizeof(path), "%s/" GS_ATTEMPT_NAME, h->state_dir))
		return -ENAMETOOLONG;
	if (unlink(path) < 0 && errno != ENOENT)
		return -errno;
	return gs_fsync_dir(h->state_dir);
}

int gs_guard_clear_stale(const struct gs_host *h)
{
	char path[GS_PATH_MAX];

	if (gs_pathf(path, sizeof(path), "%s/" GS_ATTEMPT_NAME, h->state_dir) || !gs_exists(path) || !guard_from_previous_boot(h, path))
		return 0;
	if (clear_marker(h)) {
		fprintf(stderr, "geforce-sriov: the activation lock %s is from a previous boot but cannot be removed\n", path);
		return 0;
	}
	printf("activation lock %s was left by a previous boot (its boot_id is not this boot's); removed\n", path);
	return 1;
}

static int write_activating(const struct gs_host *h, const char *pf_list)
{
	char boot[64] = "unknown", buf[1024], path[GS_PATH_MAX];
	int n, r;

	if (gs_pathf(path, sizeof(path), "%s/sys/kernel/random/boot_id", h->proc) ||
	    gs_read_attr(path, boot, sizeof(boot)))
		gs_copy(boot, sizeof(boot), "unknown");
	n = snprintf(buf, sizeof(buf), "boot_id=%s\npfs=%s\n", boot, pf_list);
	if (n < 0 || (size_t)n >= sizeof(buf))
		return -EOVERFLOW;
	if (gs_pathf(path, sizeof(path), "%s/" GS_ACTIVATING_NAME, h->run_dir))
		return -ENAMETOOLONG;
	r = gs_mkdir_p(h->run_dir, 0755);
	if (r)
		return r;
	return gs_write_file_atomic(path, buf, (size_t)n, 0644);
}

static int clear_activating(const struct gs_host *h)
{
	char path[GS_PATH_MAX];

	if (gs_pathf(path, sizeof(path), "%s/" GS_ACTIVATING_NAME, h->run_dir))
		return -ENAMETOOLONG;
	if (unlink(path) < 0 && errno != ENOENT)
		return -errno;
	return gs_fsync_dir(h->run_dir);
}

/* ---- driver and build identity ------------------------------------------- */

/* ---- selected cards ------------------------------------------------------- */

/* How many VFs with a vGPU the refusal lists, one per line; the command after it names them all. */
#define HOST_VGPU_SHOWN 8

struct host_vgpus {
	char first[160];
	char lines[1024];
	char bdfs[GS_MAX_PFS * GS_VFS_MAX * GS_BDF_STR_SIZE]; /* a vGPU on every VF of every card */
};

/* VFs with a vGPU on the host: current_vgpu_type not 0, or unreadable. Their count, 0, or -1. */
static int host_vgpu(const char *sys, struct host_vgpus *v)
{
	char p[GS_PATH_MAX], type[32], line[160];
	struct dirent **names;
	size_t lo = 0, bo = 0;
	unsigned int vendor;
	int found = 0, n, i, r;

	v->first[0] = v->lines[0] = v->bdfs[0] = '\0';
	if (gs_pathf(p, sizeof(p), "%s/bus/pci/devices", sys) || (n = scandir(p, &names, NULL, alphasort)) < 0)
		return snprintf(v->first, sizeof(v->first), "%.100s/bus/pci/devices is unreadable", sys), -1;
	for (i = 0; i < n; i++) {
		const char *d = names[i]->d_name;

		line[0] = '\0';
		if (d[0] != '.' && !gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/physfn", sys, d) && gs_exists(p) &&
		    !gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/vendor", sys, d) && !gs_read_hex(p, &vendor) &&
		    vendor == 0x10de) {
			r = gs_read_dev_attr(sys, d, "nvidia/current_vgpu_type", type, sizeof(type));
			if (r == 0 && strcmp(type, "0") != 0)
				snprintf(line, sizeof(line), "VF %.32s has vGPU type %.31s", d, type);
			else if (r && r != -ENOENT)
				snprintf(line, sizeof(line), "VF %.32s: nvidia/current_vgpu_type is unreadable (%.64s)", d,
					 strerror(-r));
		}
		if (line[0]) {
			if (!found++)
				gs_copy(v->first, sizeof(v->first), line);
			if (found <= HOST_VGPU_SHOWN && lo < sizeof(v->lines))
				lo += (size_t)snprintf(v->lines + lo, sizeof(v->lines) - lo, "  %s\n", line);
			if (bo < sizeof(v->bdfs))
				bo += (size_t)snprintf(v->bdfs + bo, sizeof(v->bdfs) - bo, "%s%.32s", bo ? " " : "", d);
		}
		free(names[i]);
	}
	free(names);
	if (found > HOST_VGPU_SHOWN && lo < sizeof(v->lines))
		snprintf(v->lines + lo, sizeof(v->lines) - lo, "  and %d more\n", found - HOST_VGPU_SHOWN);
	return found;
}

/* An NVIDIA VF on the host whose PF is not one of cards: 1 with which, 0 none, -1 unreadable. */
static int foreign_vf(const char *sys, const struct gs_vgpu_card *cards, unsigned int n, char *which, size_t len)
{
	char p[GS_PATH_MAX], real[PATH_MAX];
	const char *base;
	struct dirent *de;
	unsigned int vendor, i;
	int found = 0;
	DIR *d;

	if (gs_pathf(p, sizeof(p), "%s/bus/pci/devices", sys) || !(d = opendir(p)))
		return snprintf(which, len, "%s/bus/pci/devices is unreadable", sys), -1;
	while (!found && (de = readdir(d))) {
		if (de->d_name[0] == '.')
			continue;
		if (gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/physfn", sys, de->d_name) || !realpath(p, real))
			continue;
		base = strrchr(real, '/');
		base = base ? base + 1 : real;
		if (gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/vendor", sys, de->d_name) || gs_read_hex(p, &vendor) ||
		    vendor != 0x10de)
			continue;
		for (i = 0; i < n && strcmp(cards[i].pf.str, base) != 0; i++)
			;
		if (i < n)
			continue;
		snprintf(which, len, "VF %.32s of %.32s", de->d_name, base);
		found = 1;
	}
	closedir(d);
	return found;
}

/* ---- livepatch and NVIDIA module loading --------------------------------- */

static int wait_livepatch(const struct gs_host *h)
{
	char en[GS_PATH_MAX], tr[GS_PATH_MAX];
	unsigned int e, t;

	gs_pathf(en, sizeof(en), "%s/kernel/livepatch/%s/enabled", h->sys, GS_MODULE_NAME);
	gs_pathf(tr, sizeof(tr), "%s/kernel/livepatch/%s/transition", h->sys, GS_MODULE_NAME);
	gs_notify_extend(LIVEPATCH_WAIT_MS);
	unsigned long long t0 = mono_ms();
	for (unsigned int ms = 0;; ms = POLL_ELAPSED(t0)) {
		if (gs_read_uint(en, &e) == 0 && gs_read_uint(tr, &t) == 0 && e == 1 && t == 0)
			return 0;
		if (ms >= LIVEPATCH_WAIT_MS)
			return -1;
		gs_sleep_ms(POLL_MS);
	}
}

static const char *sw_yn(int v)
{
	return v == GS_SW_OFF ? "N" : "Y";
}

/*
 * " blackwell_vfs=N blackwell_bdfs=LIST" for a module that raises a Blackwell count, or for a request for one; "" when neither
 * has one, so the text of every host without a Blackwell raise stays as it was.
 */
static void bw_params_text(const char *bdfs, unsigned int vfs, char *buf, size_t len)
{
	if (bdfs[0] || vfs)
		snprintf(buf, len, " blackwell_vfs=%u blackwell_bdfs=%s", vfs, bdfs[0] ? bdfs : "(none)");
	else
		buf[0] = '\0';
}

/* 1 when the loaded module's parameters are not the ones the plan asks for (ari and msix as the Y/N the module shows). */
static int lp_differs(const struct gs_module_state *m, const char *ari, const char *msix, const struct gs_livepatch_plan *p)
{
	/* The module's own vfs counts only for the PFs of bdfs: a Blackwell-only host has none, and the count of its cards is blackwell_vfs and pf_vfs. */
	return strcmp(m->ari, ari) || strcmp(m->msix, msix) || ((m->bdfs[0] || p->bdfs[0]) && gs_module_vfs(m) != p->vfs) || strcmp(m->bdfs, p->bdfs) ||
	       strcmp(m->bw_bdfs, p->bw_bdfs) || gs_module_bw_vfs(m) != p->bw_vfs || strcmp(m->pf_vfs, p->pf_map);
}

/* " blackwell_vfs=N blackwell_bdfs=LIST pf_vfs=MAP" of what the module has and of what the plan wants: the parts that exist. */
static void lp_extra_texts(const struct gs_module_state *m, const struct gs_livepatch_plan *p, char *have, size_t hl, char *want,
			   size_t wl)
{
	size_t hn, wn;

	bw_params_text(m->bw_bdfs, gs_module_bw_vfs(m), have, hl);
	bw_params_text(p->bw_bdfs, p->bw_vfs, want, wl);
	hn = strlen(have);
	wn = strlen(want);
	if (m->pf_vfs[0])
		snprintf(have + hn, hl - hn, " pf_vfs=%s", m->pf_vfs);
	if (p->pf_map[0])
		snprintf(want + wn, wl - wn, " pf_vfs=%s", p->pf_map);
}

/*
 * Load the livepatch with the plan's BDFs, the config's switches and count, or reuse the loaded one when
 * its parameters are exactly those. It is normally already loaded by the early boot unit; the
 * load here covers a by-hand run after install. The plan's Blackwell PFs and count are the ones the module raises
 * (none: the module gets no such parameter). 0, GS_EXIT_REFUSED (already loaded with other
 * parameters, or the module refused an already-bound PF) or GS_EXIT_FAIL (it did not transition).
 */
static int ensure_livepatch(const struct gs_host *h, const struct gs_config *cfg, const struct gs_livepatch_plan *p)
{
	struct gs_module_state m;
	char a[16], x[16], v[16], b[sizeof("bdfs=") - 1 + GS_BDF_LIST_STR_SIZE];
	char bw[sizeof("blackwell_bdfs=") - 1 + GS_BDF_LIST_STR_SIZE], bv[sizeof("blackwell_vfs=") + 16];
	char map[sizeof("pf_vfs=") + GS_PF_VFS_STR_SIZE];
	char have_bw[GS_BDF_LIST_STR_SIZE + GS_PF_VFS_STR_SIZE + 80], want_bw[GS_BDF_LIST_STR_SIZE + GS_PF_VFS_STR_SIZE + 80];
	int r;

	gs_read_module_state(h->sys, &m);
	if (m.loaded) {
		if (lp_differs(&m, sw_yn(cfg->ari), sw_yn(cfg->msix), p)) {
			lp_extra_texts(&m, p, have_bw, sizeof(have_bw), want_bw, sizeof(want_bw));
			fprintf(stderr, "geforce-sriov: refused, nothing changed: %s was loaded with other settings. Reboot to apply the new ones (loaded: ari=%s msix=%s vfs=%u bdfs=%s%s; configured: ari=%s msix=%s vfs=%u bdfs=%s%s)\n",
				GS_MODULE_NAME, m.ari, m.msix, gs_module_vfs(&m), m.bdfs, have_bw, sw_yn(cfg->ari), sw_yn(cfg->msix),
				p->vfs, p->bdfs, want_bw);
			return GS_EXIT_REFUSED;
		}
		printf("%s already loaded with the requested parameters\n", GS_MODULE_NAME);
	} else {
		const char *argv[11];
		size_t n = 0;

		snprintf(a, sizeof(a), "ari=%d", cfg->ari == GS_SW_OFF ? 0 : 1);
		snprintf(x, sizeof(x), "msix=%d", cfg->msix == GS_SW_OFF ? 0 : 1);
		snprintf(v, sizeof(v), "vfs=%u", p->vfs);
		snprintf(bv, sizeof(bv), "blackwell_vfs=%u", p->bw_vfs);
		if (gs_pathf(b, sizeof(b), "bdfs=%s", p->bdfs) || gs_pathf(bw, sizeof(bw), "blackwell_bdfs=%s", p->bw_bdfs) ||
		    gs_pathf(map, sizeof(map), "pf_vfs=%s", p->pf_map))
			return GS_EXIT_FAIL;
		argv[n++] = "modprobe";
		argv[n++] = GS_MODULE_NAME;
		argv[n++] = a;
		argv[n++] = x;
		/* The module's own count is the default of a generation that hides its capabilities: it is named only when the config sets one. */
		if (p->vfs_set)
			argv[n++] = v;
		/* A Blackwell-only host lists no PF with hidden capabilities: the module then takes no bdfs. */
		if (p->bdfs[0])
			argv[n++] = b;
		if (p->bw_bdfs[0]) {
			argv[n++] = bw;
			argv[n++] = bv;
		}
		/* PFs of one list with different counts: each one's own. */
		if (p->pf_map[0])
			argv[n++] = map;
		argv[n] = NULL;
		printf("modprobe");
		for (size_t k = 1; argv[k]; k++)
			printf(" %s", argv[k]);
		putchar('\n');
		r = gs_host_run(h, argv, GS_MODULE_DEADLINE_MS);
		if (r == -ETIMEDOUT) {
			fprintf(stderr, "geforce-sriov: modprobe %s did not finish within %u ms; whether it loaded is unknown.\n%s\n",
				GS_MODULE_NAME, GS_MODULE_DEADLINE_MS, gs_recovery_msg);
			return GS_EXIT_COLD_CYCLE;
		}
		if (r != 0) {
			char ver[32];

			gs_nvidia_version(h->proc, ver, sizeof(ver));
			if (ver[0]) {
				fprintf(stderr, "geforce-sriov: refused, nothing changed: modprobe %s exited with %d while NVIDIA's\n"
					"driver %s was already bound. The livepatch reveals hidden MSI-X only when it loads before nvidia\n"
					"binds a selected PF, so %s, then activation runs with the livepatch in\n"
					"place (`journalctl -k -b` names the refused GPU).\n",
					GS_MODULE_NAME, r, ver, "reboot the machine");
			} else {
				fprintf(stderr, "geforce-sriov: refused, nothing changed: modprobe %s exited with %d; nothing was removed.\n"
					"`journalctl -k -b` names the refused GPU and the reason\n", GS_MODULE_NAME, r);
			}
			return GS_EXIT_REFUSED;
		}
	}
	if (wait_livepatch(h)) {
		fprintf(stderr, "geforce-sriov: livepatch %s did not reach enabled=1 transition=0 within %u ms; nothing was removed\n",
			GS_MODULE_NAME, LIVEPATCH_WAIT_MS);
		return GS_EXIT_FAIL;
	}
	printf("livepatch %s enabled, transition complete\n", GS_MODULE_NAME);
	return 0;
}

/* ---- display selection and the display plan ------------------------------ */

/* 1 when a is one of the selected PFs (their VFs are found by their own address too when listed). */
static int affected_bdf(const struct gs_addr *a, const struct gs_addr *sel, unsigned int nsel)
{
	for (unsigned int i = 0; i < nsel; i++)
		if (strcmp(sel[i].str, a->str) == 0)
			return 1;
	return 0;
}

int gs_class_device_bdf(const char *sys, const char *cls, const char *name, struct gs_addr *out)
{
	char p[GS_PATH_MAX], real[PATH_MAX];
	const char *base;

	if (gs_pathf(p, sizeof(p), "%s/class/%s/%s/device", sys, cls, name) || !realpath(p, real))
		return -1;
	base = strrchr(real, '/');
	return base ? gs_addr_parse(base + 1, out) : -1;
}

int gs_node_nvidia(const char *sys, const char *node)
{
	char drv[64], vendor[16];
	const char *cls, *name;
	struct gs_addr a;

	if (strncmp(node, "/dev/dri/card", 13) == 0) {
		cls = "drm";
		name = node + 9;
	} else if (strncmp(node, "/dev/fb", 7) == 0) {
		cls = "graphics";
		name = node + 5;
	} else {
		return 0;
	}
	/*
	 * A node whose device is not a PCI function cannot be NVIDIA's: simpledrm, efifb and vesafb are platform devices. One
	 * whose device link cannot be resolved at all is ignored the same way rather than refused: no GPU is known to stand behind it.
	 */
	if (gs_class_device_bdf(sys, cls, name, &a))
		return 0;
	gs_dev_driver(sys, a.str, drv, sizeof(drv));
	if (strcmp(drv, "nvidia") == 0)
		return 1;
	return gs_read_dev_attr(sys, a.str, "vendor", vendor, sizeof(vendor)) == 0 && strtoul(vendor, NULL, 16) == GS_VENDOR_NVIDIA;
}

/* Compose one "  ..." line onto reason without overflowing it. */
static void plan_note(char *reason, size_t len, const char *fmt, ...) __attribute__((format(printf, 3, 4)));

static void plan_note(char *reason, size_t len, const char *fmt, ...)
{
	size_t used = strlen(reason);
	va_list ap;

	if (used + 3 >= len)
		return;
	reason[used++] = '\n';
	reason[used++] = ' ';
	reason[used++] = ' ';
	reason[used] = '\0';
	va_start(ap, fmt);
	vsnprintf(reason + used, len - used, fmt, ap);
	va_end(ap);
}

/*
 * The unit display-manager.service points at (the default name when the link does not exist) and whether it is active.
 * A link that cannot be read is -1 with the reason in why: the answer is then unknown, never "not running".
 */
int gs_display_manager(const struct gs_host *h, char *unit, size_t len, int *active, char *why, size_t wlen)
{
	char link[GS_PATH_MAX], target[PATH_MAX];
	int r = 0;
	ssize_t n;

	*active = 0;
	why[0] = '\0';
	gs_copy(unit, len, "display-manager.service");
	if (!gs_pathf(link, sizeof(link), "%s/etc/systemd/system/display-manager.service", h->root ? h->root : "")) {
		n = readlink(link, target, sizeof(target) - 1);
		if (n > 0) {
			const char *base;

			target[n] = '\0';
			base = strrchr(target, '/');
			gs_copy(unit, len, base ? base + 1 : target);
		} else if (errno != ENOENT) {
			r = -1;
			snprintf(why, wlen, "cannot read %s: %s", link, strerror(errno));
		}
	}
	if (h->run) {
		const char *argv[] = { "systemctl", "is-active", "--quiet", unit, NULL };

		*active = gs_host_run(h, argv, DM_ACTIVE_WAIT_MS) == 0;
	}
	return r;
}

/* "process PID (comm) holds NODE": the command of a holder, read from /proc/PID/comm when it can be read. */
static void plan_note_holder(void *ctx, const char *proc, const char *pidstr, const char *node)
{
	struct gs_display_plan *plan = ctx;
	char p[GS_PATH_MAX], comm[32] = "";

	if (!gs_pathf(p, sizeof(p), "%s/%s/comm", proc, pidstr))
		gs_read_attr(p, comm, sizeof(comm));
	if (comm[0])
		plan_note(plan->reason, sizeof(plan->reason), "process %s (%s) holds %s", pidstr, comm, node);
	else
		plan_note(plan->reason, sizeof(plan->reason), "process %s holds %s", pidstr, node);
}

int gs_pid_nodes(const char *proc, const char *pid, void (*fn)(void *ctx, const char *proc, const char *pid, const char *node), void *ctx)
{
	char fdp[GS_PATH_MAX], fdlink[GS_PATH_MAX];
	struct dirent *fde;
	DIR *fd;

	if (gs_pathf(fdp, sizeof(fdp), "%s/%s/fd", proc, pid) || !(fd = opendir(fdp)))
		return -1;
	while ((fde = readdir(fd))) {
		ssize_t m = readlinkat(dirfd(fd), fde->d_name, fdlink, sizeof(fdlink) - 1);

		if (m <= 0)
			continue;
		fdlink[m] = '\0';
		if (strncmp(fdlink, "/dev/nvidia", 11) == 0 || strncmp(fdlink, "/dev/dri/", 9) == 0 || strncmp(fdlink, "/dev/fb", 7) == 0)
			fn(ctx, proc, pid, fdlink);
	}
	closedir(fd);
	return 0;
}

int gs_node_holders(const char *proc, void (*fn)(void *ctx, const char *proc, const char *pid, const char *node), void *ctx)
{
	struct dirent *de;
	DIR *d = opendir(proc);

	if (!d)
		return -1;
	while ((de = readdir(d))) {
		unsigned long pid;
		char *end;

		if (de->d_name[0] < '0' || de->d_name[0] > '9')
			continue;
		pid = strtoul(de->d_name, &end, 10);
		if (*end || pid == 0 || pid == (unsigned long)getpid())
			continue;
		gs_pid_nodes(proc, de->d_name, fn, ctx);
	}
	closedir(d);
	return 0;
}

/*
 * Everything that would be interrupted by stopping, unloading or removing a display GPU:
 * the display manager unit (resolved link), the display modules' holders, the DRM and
 * framebuffer nodes of the selected PFs, the processes holding NVIDIA/DRM/fb nodes, and the
 * logged-in sessions. An unreadable source sets inspection_unknown: it is never treated as
 * "no clients".
 */
int gs_display_plan_build(const struct gs_host *h, const struct gs_config *cfg, struct gs_display_plan *plan)
{
	static const char *const mods[] = { "nvidia_drm", "nvidia_modeset", "nvidia" };
	struct gs_addr sel[GS_CFG_MAX_BDFS];
	unsigned int nsel = 0;
	char target[PATH_MAX];
	struct dirent *de;
	DIR *d;

	memset(plan, 0, sizeof(*plan));
	gs_copy(plan->manager_unit, sizeof(plan->manager_unit), "display-manager.service");
	for (unsigned int i = 0; i < cfg->nbdfs; i++) {
		struct gs_card c;

		gs_card_inspect(h->sys, &cfg->bdfs[i], &c);
		if (c.present && gs_display_console(cfg, &c))
			sel[nsel++] = cfg->bdfs[i];
	}
	if (nsel == 0)
		return 0;

	/* The unit display-manager.service points at, when the link is readable. */
	{
		char why[GS_PATH_MAX + 64];

		if (gs_display_manager(h, plan->manager_unit, sizeof(plan->manager_unit), &plan->manager_active, why, sizeof(why))) {
			plan->inspection_unknown = 1;
			plan_note(plan->reason, sizeof(plan->reason), "%s", why);
		}
	}

	/* Holders and reference counts of the display modules. */
	for (size_t k = 0; k < sizeof(mods) / sizeof(mods[0]); k++) {
		char p[GS_PATH_MAX], ref[32] = "";
		struct dirent *hd;

		if (gs_pathf(p, sizeof(p), "%s/module/%s", h->sys, mods[k]) || !gs_exists(p))
			continue;
		if (!gs_pathf(p, sizeof(p), "%s/module/%s/refcnt", h->sys, mods[k]))
			gs_read_attr(p, ref, sizeof(ref));
		if (gs_pathf(p, sizeof(p), "%s/module/%s/holders", h->sys, mods[k]) || !(d = opendir(p))) {
			plan->inspection_unknown = 1;
			plan_note(plan->reason, sizeof(plan->reason), "cannot list the holders of %s", mods[k]);
			continue;
		}
		while ((hd = readdir(d))) {
			if (hd->d_name[0] == '.')
				continue;
			plan_note(plan->reason, sizeof(plan->reason), "module %s is held by %s", mods[k], hd->d_name);
		}
		closedir(d);
		if (ref[0] && strcmp(ref, "0") != 0 && strcmp(ref, "1") != 0)
			plan_note(plan->reason, sizeof(plan->reason), "%s has refcnt %s", mods[k], ref);
	}

	/* DRM nodes of the selected PFs and their VFs. */
	if (!gs_pathf(target, sizeof(target), "%s/class/drm", h->sys) && (d = opendir(target))) {
		while ((de = readdir(d))) {
			struct gs_addr a;

			if (strncmp(de->d_name, "card", 4) != 0 || !isdigit((unsigned char)de->d_name[4]))
				continue;
			if (gs_class_device_bdf(h->sys, "drm", de->d_name, &a) == 0 && affected_bdf(&a, sel, nsel))
				plan_note(plan->reason, sizeof(plan->reason), "%s belongs to %s", de->d_name, a.str);
		}
		closedir(d);
	} else {
		plan->inspection_unknown = 1;
		plan_note(plan->reason, sizeof(plan->reason), "cannot list %s/class/drm", h->sys);
	}

	/* Processes holding an NVIDIA, DRM or framebuffer node. Unreadable /proc is unknown. */
	if (gs_node_holders(h->proc, plan_note_holder, plan)) {
		plan->inspection_unknown = 1;
		plan_note(plan->reason, sizeof(plan->reason), "cannot list %s: %s", h->proc, strerror(errno));
	}

	/* Login sessions: supplementary attribution; a session without a seat is not graphical. */
	if (!gs_pathf(target, sizeof(target), "%s/run/systemd/sessions", h->root ? h->root : "") && (d = opendir(target))) {
		while ((de = readdir(d))) {
			char *data, *seat, sess[GS_PATH_MAX];
			size_t len;

			if (de->d_name[0] == '.')
				continue;
			if (gs_pathf(sess, sizeof(sess), "%s/%s", target, de->d_name) || gs_read_whole(sess, &data, &len, 4096))
				continue;
			seat = strstr(data, "\nSEAT=");
			if (seat)
				seat++;
			else if (strncmp(data, "SEAT=", 5) == 0)
				seat = data;
			if (seat && seat[5] && seat[5] != '\n') {
				plan_note(plan->reason, sizeof(plan->reason), "session %s is active on a seat", de->d_name);
				plan->manager_active = 1; /* a seated session holds a display node */
			}
			free(data);
		}
		closedir(d);
	}
	return 0;
}

/* ---- DRM allowlist -------------------------------------------------------- */

/*
 * The RM GPU ID that gpu_allow matches (gpu_info.gpu_id in nvidia-drm, gpuId in nvidia-modeset): NVIDIA's gpuGenerate32BitId(), the low 16 bits of the PCI
 * domain above the bus (15:8) and the slot (7:0) of the card's address. The driver's /proc files do not print it.
 */
static unsigned int rm_gpu_id(const struct gs_addr *pf)
{
	return (pf->domain & 0xffffu) << 16 | pf->bus << 8 | pf->slot;
}

/*
 * The RM GPU ID of the display-selected card for the gpu_allow parameter of nvidia_modeset and nvidia_drm: the
 * boot display GPU (gs_display_console()). Never empty in the
 * load path; an empty gpu_allow would mean every GPU, so display_load() refuses to load with it.
 */
static void display_allowlist(const struct gs_host *h, const struct gs_config *cfg, const struct gs_vgpu_card *cards,
			      unsigned int n, char *out, size_t len)
{
	size_t off = 0;

	out[0] = '\0';
	for (unsigned int i = 0; i < n; i++) {
		struct gs_card c;
		int n2;

		gs_card_inspect(h->sys, &cards[i].pf, &c);
		if (!gs_display_console(cfg, &c))
			continue;
		n2 = snprintf(out + off, len - off, "%s0x%x", off ? "," : "", rm_gpu_id(&cards[i].pf));
		if (n2 < 0 || (size_t)n2 >= len - off)
			break;
		off += (size_t)n2;
	}
}

/* ---- power, bridge hold and the firmware framebuffer ---------------------- */

/* What a wake wrote, so that an abort before any removal can give it back. */
struct woken {
	struct gs_addr pf;
	int laptop;
	int wrote_control, wrote_d3cold, wrote_bridge;
	char dir[GS_PATH_MAX];
	char control[16];
	char d3cold[8];
	char bridge_dir[GS_PATH_MAX];
	char bridge_control[16];
};

/* Puts one setting back. 0, or -ETIMEDOUT when the write did not finish and the setting is unknown. */
static int give_back(const struct gs_host *h, const char *path, const char *old, const char *who, const char *what)
{
	int r;

	if (!old[0])
		return 0;
	r = sysfs_write(h, path, old, SYSFS_DEADLINE_MS);
	if (r == -ETIMEDOUT)
		fprintf(stderr, "geforce-sriov: %s: restoring %s=%s did not finish within %u ms; its value is unknown\n", who,
			what, old, SYSFS_DEADLINE_MS);
	else if (r)
		fprintf(stderr, "geforce-sriov: %s: restoring %s=%s failed\n", who, what, old);
	else
		printf("%s: %s restored to %s\n", who, what, old);
	return r == -ETIMEDOUT ? r : 0;
}

/*
 * Gives back what a wake wrote. Each setting is tried once: what was tried is forgotten, so a
 * second call does not write again. 1 when a write did not finish, which is uncertain state.
 */
static int unwake(const struct gs_host *h, struct woken *w)
{
	char p[GS_PATH_MAX];
	const char *slash = strrchr(w->bridge_dir, '/');
	int timed = 0;

	if (w->wrote_d3cold && !gs_pathf(p, sizeof(p), "%s/d3cold_allowed", w->dir))
		timed |= give_back(h, p, w->d3cold, w->pf.str, "d3cold_allowed") != 0;
	if (w->wrote_control && !gs_pathf(p, sizeof(p), "%s/power/control", w->dir))
		timed |= give_back(h, p, w->control, w->pf.str, "power/control") != 0;
	if (w->wrote_bridge && strcmp(w->bridge_control, "on") != 0 && slash &&
	    !gs_pathf(p, sizeof(p), "%s/power/control", w->bridge_dir))
		timed |= give_back(h, p, w->bridge_control, slash + 1, "bridge power/control") != 0;
	w->wrote_d3cold = w->wrote_control = w->wrote_bridge = 0;
	return timed;
}

/*
 * The mandatory bridge gate: power/control=on with the value read back as exactly "on", then
 * up to BRIDGE_WAKE_MS for runtime_status to be active (or unsupported, which means runtime PM
 * is off for it and it cannot be suspended). 0 done, -1 refused. A write timeout is uncertain
 * device state. Nothing is removed before this passes.
 */
static int bridge_hold(const struct gs_host *h, const struct gs_card *c, int *uncertain, char *why, size_t len)
{
	char p[GS_PATH_MAX], v[16] = "", st[32] = "";
	unsigned int t;
	int r;

	if (!c->bridge_is_pci || !c->bridge_dir[0])
		return snprintf(why, len, "%s: no PCI bridge above the card to hold awake", c->pf.str), -1;
	if (gs_pathf(p, sizeof(p), "%s/power/control", c->bridge_dir))
		return snprintf(why, len, "%s: the bridge's power/control path is too long", c->pf.str), -1;
	r = sysfs_write(h, p, "on", SYSFS_DEADLINE_MS);
	if (r == -ETIMEDOUT) {
		*uncertain = 1;
		return snprintf(why, len, "%s: writing on to bridge %s power/control did not finish within %u ms; whether the bridge is awake is unknown",
				c->pf.str, c->bridge.str, SYSFS_DEADLINE_MS), -1;
	}
	if (r)
		return snprintf(why, len, "%s: writing on to bridge %s power/control failed: %s", c->pf.str, c->bridge.str,
				strerror(-r)), -1;
	if (gs_read_attr(p, v, sizeof(v)) || strcmp(v, "on") != 0)
		return snprintf(why, len, "%s: bridge %s power/control reads '%s' after writing on; nothing was removed",
				c->pf.str, c->bridge.str, v[0] ? v : "unreadable"), -1;
	gs_notify_extend(BRIDGE_WAKE_MS);
	unsigned long long t0 = mono_ms();
	for (t = 0;; t = POLL_ELAPSED(t0)) {
		if (gs_pathf(p, sizeof(p), "%s/power/runtime_status", c->bridge_dir) ||
		    gs_read_attr(p, st, sizeof(st)))
			st[0] = '\0';
		if (strcmp(st, "active") == 0 || strcmp(st, "unsupported") == 0)
			break;
		if (t >= BRIDGE_WAKE_MS)
			return snprintf(why, len, "%s: bridge %s power/control is on but runtime_status is '%s' after %u ms",
					c->pf.str, c->bridge.str, st[0] ? st : "unreadable", BRIDGE_WAKE_MS), -1;
		gs_sleep_ms(POLL_MS);
	}
	printf("%s: bridge %s power/control=%s runtime_status=%s (held awake)\n", c->pf.str, c->bridge.str, v, st);
	return 0;
}

/* 1 when a runtime_status value means the device is suspended. */
static int runtime_suspended(const char *status)
{
	return strcmp(status, "suspended") == 0 || strcmp(status, "suspending") == 0;
}

/*
 * Before the first write to a card: the bridge gate, the PF's power/control=on and, on a laptop
 * row, d3cold_allowed=0 so it cannot drop to D3cold in the middle of the transaction. 1 done,
 * 0 nothing to do, -1 failed (everything written is given back) or uncertain.
 */
static int wake_card(const struct gs_host *h, const struct gs_card *c, struct woken *w, int *uncertain, char *why,
		     size_t len)
{
	char p[GS_PATH_MAX], was[32] = "", now[32] = "";
	unsigned int t;
	int r;

	memset(w, 0, sizeof(*w));
	w->pf = c->pf;
	w->laptop = c->entry && c->entry->laptop;
	if (gs_pathf(w->dir, sizeof(w->dir), "%s/bus/pci/devices/%s", h->sys, c->pf.str))
		return -1;
	if (gs_pathf(p, sizeof(p), "%s/power/runtime_status", w->dir) || gs_read_attr(p, was, sizeof(was)))
		was[0] = '\0';
	if (!runtime_suspended(was) && !w->laptop)
		return 0;
	gs_copy(w->bridge_dir, sizeof(w->bridge_dir), c->bridge_dir);
	if (c->bridge_dir[0] && !gs_pathf(p, sizeof(p), "%s/power/control", c->bridge_dir))
		gs_read_attr(p, w->bridge_control, sizeof(w->bridge_control));
	if (bridge_hold(h, c, uncertain, why, len))
		return -1;
	w->wrote_bridge = 1;
	if (gs_pathf(p, sizeof(p), "%s/power/control", w->dir) || gs_read_attr(p, w->control, sizeof(w->control)))
		w->control[0] = '\0';
	if (strcmp(w->control, "on") != 0) {
		r = sysfs_write(h, p, "on", SYSFS_DEADLINE_MS);
		if (r == -ETIMEDOUT) {
			*uncertain = 1;
			*uncertain |= unwake(h, w);
			return snprintf(why, len, "%s: writing on to its power/control did not finish within %u ms; whether it is awake is unknown",
					c->pf.str, SYSFS_DEADLINE_MS), -1;
		}
		if (r) {
			*uncertain |= unwake(h, w);
			return snprintf(why, len, "%s: writing on to its power/control failed: %s", c->pf.str, strerror(-r)), -1;
		}
		w->wrote_control = 1;
	}
	if (w->laptop) {
		if (gs_pathf(p, sizeof(p), "%s/d3cold_allowed", w->dir) || gs_read_attr(p, w->d3cold, sizeof(w->d3cold)))
			w->d3cold[0] = '\0';
		if (strcmp(w->d3cold, "0") != 0) {
			r = sysfs_write(h, p, "0", SYSFS_DEADLINE_MS);
			if (r == -ETIMEDOUT) {
				*uncertain = 1;
				*uncertain |= unwake(h, w);
				return snprintf(why, len, "%s: writing 0 to its d3cold_allowed did not finish within %u ms; whether the GPU can still power off is unknown",
						c->pf.str, SYSFS_DEADLINE_MS), -1;
			}
			if (r) {
				*uncertain |= unwake(h, w);
				return snprintf(why, len, "%s: writing 0 to its d3cold_allowed failed: %s", c->pf.str,
						strerror(-r)), -1;
			}
			w->wrote_d3cold = 1;
		}
	}
	gs_notify_extend(PF_WAKE_MS);
	unsigned long long t0 = mono_ms();
	for (t = 0;; t = POLL_ELAPSED(t0)) {
		gs_pathf(p, sizeof(p), "%s/power/runtime_status", w->dir);
		if (gs_read_attr(p, now, sizeof(now)))
			now[0] = '\0';
		if (!runtime_suspended(now) && now[0])
			break;
		if (t >= PF_WAKE_MS) {
			*uncertain |= unwake(h, w);
			return snprintf(why, len, "%s is powered down (runtime_status was %s) and did not come back within %u ms of power/control=on (now '%s')",
					c->pf.str, was[0] ? was : "unreadable", PF_WAKE_MS, now[0] ? now : "unreadable"), -1;
		}
		gs_sleep_ms(POLL_MS);
	}
	printf("%s: was runtime_status=%s: power/control on, d3cold_allowed %s\n", c->pf.str, was[0] ? was : "?",
	       w->laptop ? "0" : "unchanged");
	return 1;
}

/*
 * The last text on the screen of a boot GPU whose firmware framebuffer is released with the display off: the screen keeps what it
 * shows then until the next boot. The words are the setup warning's (gs_boot_display_off_text): how to reach the host, how to turn
 * the display on. Written to /dev/tty0, the console the screen shows while the firmware framebuffer still scans out. Best effort: a
 * failed write is said in the journal and changes nothing else.
 */
static void screen_note(const struct gs_host *h, const struct gs_card *c)
{
	char text[1024], note[1200], p[GS_PATH_MAX];
	const char *reach, *on;
	struct gs_display d;
	int r;

	gs_display_inspect(h->sys, NULL, c, &d);
	if (gs_display_fw_state(&d) != GS_FW_BOUND)
		return;

	if (!gs_boot_display_off_text(GS_DISPLAY_OFF, c, gs_proxmox_host(h->root), NULL, text, sizeof(text)) ||
	    !(reach = strchr(text, '\n')) || !(reach = strchr(reach + 1, '\n')) || !(on = strchr(reach + 1, '\n')))
		return;
	snprintf(note, sizeof(note), "\n\ngeforce-sriov: this GPU now runs virtual machines, so the host display is off.\n%.*s\n%s\n",
		 (int)(on - reach - 1), reach + 1, on + 1);
	if (gs_pathf(p, sizeof(p), "%s/dev/tty0", h->root ? h->root : ""))
		return;
	if ((r = sysfs_write(h, p, note, SYSFS_DEADLINE_MS)))
		fprintf(stderr, "geforce-sriov: note: %s: the message for the screen was not written to /dev/tty0 (%s); the activation goes on\n", c->pf.str,
			strerror(-r));
}

/*
 * Hand the firmware framebuffer of a display-selected card to the KMS path before the removal:
 * unbind its platform driver and verify that only this card's framebuffer was released and that
 * nothing else refuses. A release is never given back after the removal was attempted.
 */
static int handoff_fb(const struct gs_host *h, const struct gs_card *c, char *fw, size_t fwlen, char *why, size_t len)
{
	struct gs_display d;
	char p[GS_PATH_MAX];
	unsigned int t;
	int r;

	fw[0] = '\0';
	/*
	 * When nvidia-drm already drives the console (a second activation in the same boot, or a
	 * host whose display stack loaded before activation), there is no firmware framebuffer to
	 * release and the inspect below would refuse because fb0 is on the card itself.
	 */
	{
		char name[64] = "";

		if (!gs_pathf(p, sizeof(p), "%s/class/graphics/fb0/name", h->sys))
			gs_read_attr(p, name, sizeof(name));
		if (!strncmp(name, "nvidia-drmdrmfb", 15))
			return 0;
	}
	gs_display_inspect(h->sys, h->proc, c, &d);
	/*
	 * Only the card that owns the firmware framebuffer has one to release. A card without its own
	 * has nothing to hand off, and the inspect refuses it precisely because the framebuffer belongs
	 * to another card.
	 */
	if (gs_display_fw_state(&d) == GS_FW_NONE)
		return 0;
	if (d.refuse[0])
		return snprintf(why, len, "%s: its console is in use: %s", c->pf.str, d.refuse), -1;
	if (gs_display_fw_state(&d) != GS_FW_BOUND)
		return 0;
	if (gs_pathf(p, sizeof(p), "%s/bus/platform/devices/%s/driver/unbind", h->sys, d.fw))
		return snprintf(why, len, "%s: the firmware framebuffer path is too long", c->pf.str), -1;
	r = sysfs_write(h, p, d.fw, SYSFS_DEADLINE_MS);
	if (r == -ETIMEDOUT) {
		gs_copy(why, len, "the firmware framebuffer unbind did not finish; its state is unknown");
		return -ETIMEDOUT;
	}
	if (r)
		return snprintf(why, len, "%s: unbinding its firmware framebuffer %s from %s failed: %s", c->pf.str, d.fw,
				d.fw_driver, strerror(-r)), -1;
	gs_copy(fw, fwlen, d.fw);
	gs_notify_extend(RELEASE_WAIT_MS);
	unsigned long long t0 = mono_ms();
	for (t = 0;; t = POLL_ELAPSED(t0)) {
		struct gs_card now;

		gs_card_inspect(h->sys, &c->pf, &now);
		gs_display_inspect(h->sys, h->proc, &now, &d);
		if (strcmp(d.fw, fw) == 0 && gs_display_fw_state(&d) == GS_FW_RELEASED && !d.refuse[0])
			break;
		if (t >= RELEASE_WAIT_MS)
			return snprintf(why, len, "%s: the console is not released: %s", c->pf.str,
					d.refuse[0] ? d.refuse : "its firmware framebuffer is still bound"), -1;
		gs_sleep_ms(POLL_MS);
	}
	printf("%s: firmware framebuffer %s released\n", c->pf.str, fw);
	return 0;
}

/* ---- empty-bus remove and resize ----------------------------------------- */

/* 1 when a device with the same domain and bus is still listed; 0 none; -1 unreadable. */
static int bus_not_empty(const struct gs_host *h, const struct gs_addr *pf, char *which, size_t len)
{
	char p[GS_PATH_MAX];
	struct dirent *de;
	DIR *d;

	if (gs_pathf(p, sizeof(p), "%s/bus/pci/devices", h->sys) || !(d = opendir(p)))
		return snprintf(which, len, "%s/bus/pci/devices is unreadable", h->sys), -1;
	while ((de = readdir(d))) {
		struct gs_addr a;

		if (de->d_name[0] == '.' || gs_addr_parse(de->d_name, &a))
			continue;
		if (a.domain == pf->domain && a.bus == pf->bus) {
			snprintf(which, len, "%s is still on bus %04x:%02x", de->d_name, pf->domain, pf->bus);
			closedir(d);
			return 1;
		}
	}
	closedir(d);
	return 0;
}

/* The card's own functions other than the PF, companions first in descending function order. */
static int removal_plan(const struct gs_card *c, struct gs_addr *unbind, unsigned int *nunbind, char *why,
			size_t len)
{
	*nunbind = 0;
	if (!c->present)
		return snprintf(why, len, "%s: no such PCI function", c->pf.str), -1;
	if (c->pf.func != 0 || c->is_vf)
		return snprintf(why, len, "%s: not a physical function .0", c->pf.str), -1;
	if (!c->entry)
		return snprintf(why, len, "%s (%04x:%04x) is not in the device table (see `sudo geforce-sriov devices`)",
				c->pf.str, c->vendor, c->device), -1;
	if (c->driver[0] && strcmp(c->driver, "nvidia") != 0)
		return snprintf(why, len, "%s is bound to driver '%s', not nvidia; activation removes only an NVIDIA-bound card",
				c->pf.str, c->driver), -1;
	if (c->has_sriov && c->numvfs > 0)
		return snprintf(why, len, "%s: %u virtual functions are active; activation never disables VFs",
				c->pf.str, c->numvfs), -1;
	if (c->nvfs_on_bus > 0)
		return snprintf(why, len, "%s: %u virtual functions exist on bus %04x:%02x", c->pf.str, c->nvfs_on_bus,
				c->pf.domain, c->pf.bus), -1;
	if (c->nothers > 0)
		return snprintf(why, len, "%s: bus %04x:%02x is shared with %s (%04x:%04x); removing the bus would touch an unrelated device",
				c->pf.str, c->pf.domain, c->pf.bus, c->others[0].bdf.str, c->others[0].vendor,
				c->others[0].device), -1;
	for (unsigned int i = 0; i < c->nfns; i++) {
		const struct gs_fn *fn = &c->fns[i];

		if (!fn->driver[0])
			continue;
		if ((fn->class_code >> 8) == 0x0403 && fn->vendor == GS_VENDOR_NVIDIA &&
		    strcmp(fn->driver, "snd_hda_intel") == 0 && *nunbind < GS_PLAN_MAX_UNBIND) {
			unbind[(*nunbind)++] = fn->bdf;
			continue;
		}
		return snprintf(why, len, "%s: function %s is bound to '%s'; only the card's HDMI audio (snd_hda_intel) is unbound automatically",
				c->pf.str, fn->bdf.str, fn->driver), -1;
	}
	if (!c->bridge_is_pci)
		return snprintf(why, len, "%s sits on a root bus without a PCI bridge, so the bridge-scoped rescan is not possible",
				c->pf.str), -1;
	if (!c->rescan_present)
		return snprintf(why, len, "%s: bridge %s has no pci_bus/%04x:%02x/rescan", c->pf.str, c->bridge.str,
				c->pf.domain, c->pf.bus), -1;
	if (c->bar0_assigned == 0)
		return snprintf(why, len, "%s: BAR0 is not assigned; a rescan cannot place it", c->pf.str), -1;
	return 0;
}

/*
 * Give unbound audio functions back to their driver while they are still present and unbound: the kernel's generic probe
 * (bus/pci/drivers_probe) offers each to the drivers, and snd_hda_intel claims a card's HDMI audio. Used when a refused removal
 * leaves the function it unbound, and after sriov-manage -e left it without a driver (audio_after_enable()).
 */
static void rebind_audio(const struct gs_host *h, const struct gs_addr *bdf, unsigned int n)
{
	char p[GS_PATH_MAX];

	if (gs_pathf(p, sizeof(p), "%s/bus/pci/drivers_probe", h->sys))
		return;
	for (unsigned int i = 0; i < n; i++) {
		struct gs_card now;
		int r;

		gs_card_inspect(h->sys, &bdf[i], &now);
		if (!now.present || now.driver[0] || now.vendor != GS_VENDOR_NVIDIA) {
			fprintf(stderr, "geforce-sriov: residual state: audio function %s was unbound and is now %s; it was not rebound\n",
				bdf[i].str, !now.present ? "missing" : now.driver[0] ? "bound elsewhere" : "a different device");
			continue;
		}
		r = sysfs_write(h, p, bdf[i].str, SYSFS_DEADLINE_MS);
		gs_card_inspect(h->sys, &bdf[i], &now);
		if (r || !now.driver[0])
			fprintf(stderr, "geforce-sriov: residual state: audio function %s has no driver after the kernel's probe%s%s\n",
				bdf[i].str, r ? ": " : "", r ? strerror(-r) : "");
		else
			printf("%s: audio function bound to %s again\n", bdf[i].str, now.driver);
	}
}

/*
 * sriov-manage -e offers every other function on the card's bus to nvidia (its setup_kernel_driver_bindings): it unbinds the card's HDMI
 * audio and nvidia refuses it ("line 148: echo: write error: No such device"), so the audio is left without a driver. Each NVIDIA audio
 * function of before (the card as inspected before the enable) that had a driver then and has none now is given back (rebind_audio()).
 */
static void audio_after_enable(const struct gs_host *h, const struct gs_card *before)
{
	struct gs_addr lost[GS_PLAN_MAX_UNBIND];
	unsigned int n = 0;

	for (unsigned int i = 0; i < before->nfns && n < GS_PLAN_MAX_UNBIND; i++) {
		const struct gs_fn *fn = &before->fns[i];
		struct gs_card now;

		if (!fn->driver[0] || (fn->class_code >> 8) != 0x0403 || fn->vendor != GS_VENDOR_NVIDIA)
			continue;
		gs_card_inspect(h->sys, &fn->bdf, &now);
		if (now.present && !now.driver[0])
			lost[n++] = fn->bdf;
	}
	rebind_audio(h, lost, n);
}

/*
 * NVIDIA's driver waits without limit inside its remove callback while a client holds the GPU, and
 * that wait blocks every later PCI removal and rescan on the host. unbindLock is the driver's own
 * answer to whether the GPU is free: it is granted only while no client holds it, and it keeps new
 * clients out. A PF bound to nvidia is therefore removed only with the lock granted. 0 granted;
 * GS_EXIT_REFUSED with why when it is not (the lock is given back); GS_EXIT_COLD_CYCLE on a timeout.
 */
static int remove_lock(const struct gs_host *h, const struct gs_card *c, int *uncertain, char *why, size_t len)
{
	char lock[GS_PATH_MAX], val[16] = "", holder[200] = "";
	int r;

	if (gs_pathf(lock, sizeof(lock), "%s/driver/nvidia/gpus/%s/unbindLock", h->proc, c->pf.str))
		return snprintf(why, len, "the unbindLock path is too long"), GS_EXIT_REFUSED;
	r = sysfs_write(h, lock, "1", SYSFS_DEADLINE_MS);
	if (r == -ETIMEDOUT) {
		*uncertain = 1;
		return snprintf(why, len, "asking NVIDIA's driver for unbindLock did not finish within %u ms; nothing was removed",
				SYSFS_DEADLINE_MS), GS_EXIT_COLD_CYCLE;
	}
	if (!r && !gs_read_attr(lock, val, sizeof(val)) && strcmp(val, "1") == 0) {
		printf("%s: unbindLock granted, so no program holds the GPU\n", c->pf.str);
		return 0;
	}
	sysfs_write(h, lock, "0", SYSFS_DEADLINE_MS);
	node_holder(h, 1, holder, sizeof(holder));
	return snprintf(why, len, "NVIDIA's driver did not grant unbindLock (it reads '%s'%s%s), so a program still uses the GPU and it was not removed.%s%s\n"
			"Stop the program that uses it, such as nvidia-smi, nvidia-persistenced, a CUDA program or a desktop session on this GPU, then run: sudo geforce-sriov activate",
			val, r ? "; the write failed: " : "", r ? strerror(-r) : "", holder[0] ? " Found: " : "", holder), GS_EXIT_REFUSED;
}

/*
 * The window step's refusal: one rescan of the emptied bus left the card without VF BARs. Says how far the window grew, what the
 * VFs need against it and the largest count that fits (src/window.c, for every generation), with the cause and the fixes. No
 * root-port command, and no root port is removed.
 */
static size_t window_refusal(const struct gs_host *h, const struct gs_card *after, unsigned int count, unsigned long long before,
			     unsigned long long before_np, char *why, size_t len)
{
	struct gs_win_read r;
	struct gs_rp_guard rp;
	char text[768] = "", ex[1536];
	unsigned int fits = 0;
	int certain, patch = after->entry && gs_generation_host_totalvfs_patch(after->entry->generation);
	const char *rps = "";

	gs_win_read(h->sys, after, 1, &r);
	if (!r.bus.vf_unknown && r.have.read_ok)
		fits = gs_win_max_vfs(&r.bus, &r.have, after->entry ? gs_generation_vf_ceiling(after->entry->generation) : GS_VFS_MAX, 0, &certain);
	if (r.bus.vf_unknown || !r.have.read_ok || (fits >= count && !patch))
		return snprintf(why, len, "%s: no VF BAR was assigned after the rescan, so enabling VFs would fail with \"not enough MMIO resources for SR-IOV\"; %s",
				after->pf.str, BAR_REMEDY);
	if (patch) {
		gs_root_port_guard(h->sys, after, &rp);
		gs_root_port_text(&rp, text, sizeof(text));
		rps = text;
	}
	if (fits >= count) /* the window holds them by size and the kernel placed none: the cause is not the window's size */
		return snprintf(why, len, "%s: the VF BARs are still unassigned after one rescan of the card's emptied bus, so enabling VFs would fail with \"not enough MMIO resources for SR-IOV\". "
				"The prefetchable window above the card went from %llu MiB to %llu MiB, and %u VFs need %llu MiB by size (the card's own BARs included). %s",
				after->pf.str, before >> 20, r.have.pref >> 20, count, gs_win_extent(&r.bus, count, 1) >> 20, rps);
	gs_win_explain(&r, count, fits, ex, sizeof(ex));
	/* The next plan on the same windows (the firmware's, after a reboot) loads the module with what fits: the room above a root port is not readable, this is the measurement. */
	gs_win_remember_fit(h->sys, &after->pf, before_np, before, fits);
	if (fits && strlen(ex) + 120 < sizeof(ex))
		snprintf(ex + strlen(ex), sizeof(ex) - strlen(ex), " The next activation loads the livepatch with %u VFs while the bridge windows stay as they are.", fits);
	rps = strstr(text, "geforce-sriov does not remove");
	return snprintf(why, len, "%s: the VF BARs are still unassigned after one rescan of the card's emptied bus, so enabling VFs would fail with \"not enough MMIO resources for SR-IOV\". "
			"The prefetchable window above the card went from %llu MiB to %llu MiB. %s%s%s",
			after->pf.str, before >> 20, r.have.pref >> 20, ex, patch && rps ? " " : "", patch && rps ? rps : "");
}

/* " <what the need is, the largest count that fits, the cause and the fixes>" appended to a refusal; nothing when the sizes are not known. */
static void window_advice(const struct gs_host *h, const struct gs_card *c, unsigned int count, char *buf, size_t len)
{
	struct gs_win_read r;
	char ex[1536];
	int certain;
	unsigned int fits;

	gs_win_read(h->sys, c, 1, &r);
	if (r.bus.vf_unknown || !r.have.read_ok)
		return;
	fits = gs_win_max_vfs(&r.bus, &r.have, c->entry ? gs_generation_vf_ceiling(c->entry->generation) : GS_VFS_MAX, 1, &certain);
	gs_win_explain(&r, count, fits, ex, sizeof(ex));
	snprintf(buf, len, ". %s", ex);
}

/*
 * One card's empty-bus resize. Every write is bounded; a timeout is uncertain device state and
 * stops here. The rescan is issued once and never retried, and only after the bus was verified
 * empty and the bridge read back on. 0 done, GS_EXIT_* otherwise; *uncertain says exit 5.
 */
static int remove_card(const struct gs_host *h, struct gs_vgpu_card *k, const struct gs_config *cfg, const char *bdfs,
		       unsigned int expect_vfs, int display, int *uncertain, int *touched, char *why, size_t len)
{
	struct gs_card c, after;
	struct gs_addr audio[GS_PLAN_MAX_UNBIND], scratch[GS_PLAN_MAX_UNBIND];
	char p[GS_PATH_MAX], pfdir[GS_PATH_MAX], step[64];
	unsigned int naudio = 0, nscratch = 0, i, vendor = 0, device = 0;
	sigset_t block, saved;
	unsigned long long pref_before = 0, np_before = 0;
	int r, window;

	gs_card_inspect(h->sys, &k->pf, &c);
	if (removal_plan(&c, audio, &naudio, why, len))
		return GS_EXIT_REFUSED;
	/* The window step, for every generation: the prefetchable window as it is before the rescan, to say what the rescan did. */
	window = c.entry && gs_generation_host_totalvfs_patch(c.entry->generation);
	{
		struct gs_resource_fit f0;

		if (gs_resource_fit_assess(h, &c, expect_vfs ? expect_vfs : k->vfs, &f0) == 0)
			pref_before = f0.prefetch_window, np_before = f0.nonprefetch_window;
	}
	if (bridge_hold(h, &c, uncertain, why, len))
		return *uncertain ? GS_EXIT_COLD_CYCLE : GS_EXIT_REFUSED;

	/* Only the selected card's own HDMI audio is unbound, before anything else. */
	for (i = 0; i < naudio; i++) {
		if (gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/driver/unbind", h->sys, audio[i].str)) {
			snprintf(why, len, "the audio function's unbind path is too long");
			rebind_audio(h, audio, i);
			return GS_EXIT_REFUSED;
		}
		r = sysfs_write(h, p, audio[i].str, SYSFS_DEADLINE_MS);
		if (r == -ETIMEDOUT) {
			*uncertain = 1;
			rebind_audio(h, audio, i);
			snprintf(why, len, "unbinding audio function %s did not finish within %u ms; its state is unknown",
				 audio[i].str, SYSFS_DEADLINE_MS);
			return GS_EXIT_COLD_CYCLE;
		}
		if (r) {
			rebind_audio(h, audio, i);
			snprintf(why, len, "unbinding audio function %s failed: %s", audio[i].str, strerror(-r));
			return GS_EXIT_REFUSED;
		}
		printf("%s: unbound audio function %s\n", k->pf.str, audio[i].str);
	}

	/* Fresh look right before removal: nothing bound, nothing shared, no VFs. */
	gs_card_inspect(h->sys, &k->pf, &c);
	if (removal_plan(&c, scratch, &nscratch, why, len) || nscratch) {
		if (!why[0])
			snprintf(why, len, "%s: a card function is still bound", k->pf.str);
		rebind_audio(h, audio, naudio);
		return GS_EXIT_REFUSED;
	}
	vendor = c.vendor;
	device = c.device;
	/*
	 * A KMS card is the exception: activation has just loaded nvidia_drm on it, and that
	 * module is a client of the GPU, so the lock would be refused because of activation's own
	 * step. Its other users were listed and refused by the display plan in the preflight.
	 *
	 * The guard is updated first. NVIDIA's lock is the last thing taken before the removal, so that
	 * no exit lies between a granted lock and the removal: a lock that is granted and never used
	 * would keep every program off the GPU.
	 */
	snprintf(step, sizeof(step), "remove-rescan:%s", k->pf.str);
	if ((r = write_marker(h, bdfs, step))) {
		snprintf(why, len, "cannot update the activation lock: %s; nothing removed", strerror(-r));
		rebind_audio(h, audio, naudio);
		return GS_EXIT_FAIL;
	}
	if (!display && strcmp(c.driver, "nvidia") == 0 && (r = remove_lock(h, &c, uncertain, why, len))) {
		rebind_audio(h, audio, naudio);
		return r;
	}

	/* A signal must not leave an emptied bus behind. */
	sigemptyset(&block);
	sigaddset(&block, SIGINT);
	sigaddset(&block, SIGTERM);
	sigaddset(&block, SIGHUP);
	sigaddset(&block, SIGQUIT);
	sigprocmask(SIG_BLOCK, &block, &saved);

	/* From here on the card's BARs may move. */
	*touched = 1;
	for (i = c.nfns; i-- > 0;) {
		if (gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/remove", h->sys, c.fns[i].bdf.str)) {
			sigprocmask(SIG_SETMASK, &saved, NULL);
			snprintf(why, len, "the remove path of %s is too long", c.fns[i].bdf.str);
			return GS_EXIT_FAIL;
		}
		r = sysfs_write(h, p, "1", SYSFS_DEADLINE_MS);
		if (r == -ETIMEDOUT) {
			sigprocmask(SIG_SETMASK, &saved, NULL);
			*uncertain = 1;
			return snprintf(why, len, "the remove write for %s did not finish within %u ms; the bus state is uncertain",
					c.fns[i].bdf.str, SYSFS_DEADLINE_MS), GS_EXIT_COLD_CYCLE;
		}
		if (r)
			printf("%s: remove %s failed: %s\n", k->pf.str, c.fns[i].bdf.str, strerror(-r));
		else
			printf("%s: remove %s\n", k->pf.str, c.fns[i].bdf.str);
		gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s", h->sys, c.fns[i].bdf.str);
		if (wait_exists(p, 0, REMOVE_WAIT_MS)) {
			sigprocmask(SIG_SETMASK, &saved, NULL);
			*uncertain = 1;
			return snprintf(why, len, "%s is still listed %u ms after its remove; do not rescan",
					c.fns[i].bdf.str, REMOVE_WAIT_MS), GS_EXIT_COLD_CYCLE;
		}
	}

	if (!gs_pathf(pfdir, sizeof(pfdir), "%s/bus/pci/devices/%s", h->sys, k->pf.str)) {
		gs_pathf(p, sizeof(p), "%s/remove", pfdir);
		r = sysfs_write(h, p, "1", SYSFS_DEADLINE_MS);
		if (r == -ETIMEDOUT) {
			sigprocmask(SIG_SETMASK, &saved, NULL);
			*uncertain = 1;
			return snprintf(why, len, "the remove write for %s did not finish within %u ms; the bus state is uncertain",
					k->pf.str, SYSFS_DEADLINE_MS), GS_EXIT_COLD_CYCLE;
		}
		if (r)
			printf("%s: remove failed: %s\n", k->pf.str, strerror(-r));
		else
			printf("%s: remove %s\n", k->pf.str, k->pf.str);
		if (wait_exists(pfdir, 0, REMOVE_WAIT_MS)) {
			sigprocmask(SIG_SETMASK, &saved, NULL);
			*uncertain = 1;
			return snprintf(why, len, "%s is still listed %u ms after its remove; do not rescan", k->pf.str,
					REMOVE_WAIT_MS), GS_EXIT_COLD_CYCLE;
		}
	}

	/* The bus must be actually empty before the one rescan. */
	r = bus_not_empty(h, &k->pf, why, len);
	if (r) {
		sigprocmask(SIG_SETMASK, &saved, NULL);
		*uncertain = 1;
		if (r < 0)
			return GS_EXIT_COLD_CYCLE;
		return GS_EXIT_COLD_CYCLE;
	}
	if (bridge_hold(h, &c, uncertain, why, len)) {
		sigprocmask(SIG_SETMASK, &saved, NULL);
		return *uncertain ? GS_EXIT_COLD_CYCLE : GS_EXIT_FAIL;
	}

	printf("%s: rescan %s\n", k->pf.str, c.rescan_path);
	r = sysfs_write(h, c.rescan_path, "1", SYSFS_DEADLINE_MS);
	if (r == -ETIMEDOUT) {
		sigprocmask(SIG_SETMASK, &saved, NULL);
		*uncertain = 1;
		return snprintf(why, len, "the rescan of bridge %s did not finish within %u ms; it is not retried",
				c.bridge.str, SYSFS_DEADLINE_MS), GS_EXIT_COLD_CYCLE;
	}
	if (r)
		printf("%s: rescan exited %d; judging only the device state\n", k->pf.str, r);

	if (wait_exists(pfdir, 1, RETURN_WAIT_MS)) {
		sigprocmask(SIG_SETMASK, &saved, NULL);
		*uncertain = 1;
		if (window)
			return snprintf(why, len, "%s did not come back after the rescan; no VF is enabled and the rescan is not retried. %s",
					k->pf.str, gs_recovery_msg), GS_EXIT_COLD_CYCLE;
		return snprintf(why, len, "%s did not come back after the rescan (bridge %s power/control stays on); %s",
				k->pf.str, c.bridge.str, gs_recovery_msg), GS_EXIT_COLD_CYCLE;
	}
	gs_pathf(p, sizeof(p), "%s/sriov_totalvfs", pfdir);
	wait_exists(p, 1, SRIOV_ATTR_WAIT_MS);
	for (i = 0; i < c.nfns; i++) {
		gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s", h->sys, c.fns[i].bdf.str);
		if (wait_exists(p, 1, FN_RETURN_WAIT_MS))
			printf("%s: warning: function %s did not come back\n", k->pf.str, c.fns[i].bdf.str);
	}
	sigprocmask(SIG_SETMASK, &saved, NULL);

	gs_card_inspect(h->sys, &k->pf, &after);
	if (after.vendor != vendor || after.device != device) {
		*uncertain = 1;
		return snprintf(why, len, "%s came back as %04x:%04x, not %04x:%04x; %s", k->pf.str, after.vendor,
				after.device, vendor, device, gs_recovery_msg), GS_EXIT_COLD_CYCLE;
	}
	if (after.entry && after.entry->laptop) {
		gs_pathf(p, sizeof(p), "%s/d3cold_allowed", pfdir);
		r = sysfs_write(h, p, "0", SYSFS_DEADLINE_MS);
		if (r == -ETIMEDOUT) {
			*uncertain = 1;
			return snprintf(why, len, "%s: writing 0 to the d3cold_allowed of the rescanned PF did not finish within %u ms; whether the GPU can still power off is unknown",
					k->pf.str, SYSFS_DEADLINE_MS), GS_EXIT_COLD_CYCLE;
		}
		if (r) {
			return snprintf(why, len, "%s: writing 0 to the d3cold_allowed of the rescanned PF failed; a laptop GPU that can power off must not get VFs",
					k->pf.str), GS_EXIT_FAIL;
		}
		printf("%s: D3cold disabled (d3cold_allowed=0)\n", k->pf.str);
	}
	if (after.bar0_assigned == 0)
		return snprintf(why, len, "%s came back without BAR0: the card is unusable this boot. Do not rescan again; %s",
				k->pf.str, BAR_REMEDY), GS_EXIT_FAIL;
	if (!after.has_sriov)
		return snprintf(why, len, "%s came back without sriov_totalvfs, so SR-IOV is not presented; see `journalctl -k -b`",
				k->pf.str), GS_EXIT_FAIL;
	if (gs_check_presented(&after, k->vfs, why, len))
		return GS_EXIT_FAIL;
	/*
	 * MSI-X after the rescan: a hidden capability stops the transaction before any VF is
	 * enabled. It is not retried, and the livepatch is not reloaded.
	 */
	if (cfg->msix != GS_SW_OFF && after.msix_linked == 0)
		return snprintf(why, len, "%s came back with MSI-X hidden after the rescan; no VF is enabled and the rescan is not retried. Power the machine off and on (the livepatch reveals MSI-X only at load)",
				k->pf.str), GS_EXIT_FAIL;
	if (after.msix_linked < 0)
		printf("%s: warning: its MSI-X state is unreadable; the VFs are enabled anyway\n", k->pf.str);
	if (after.vf_bars_assigned == 0)
		return window_refusal(h, &after, expect_vfs ? expect_vfs : k->vfs, pref_before, np_before, why, len), GS_EXIT_FAIL;
	{
		struct gs_resource_fit fa;

		if (gs_resource_fit_assess(h, &after, expect_vfs ? expect_vfs : k->vfs, &fa) == 0 && fa.prefetch_window)
			printf("%s: the prefetchable window above the card: %llu MiB before the rescan, %llu MiB after; the VF BARs are assigned\n",
			       k->pf.str, pref_before >> 20, fa.prefetch_window >> 20);
	}
	/* A raised Blackwell count: the kernel must show what the livepatch presents, and the VFs must land where the module checked at load. */
	if (expect_vfs) {
		unsigned int occupied = gs_card_geom_mask(&after);
		enum gs_vf_geometry g;

		if (after.totalvfs != expect_vfs)
			return snprintf(why, len, "%s came back with sriov_totalvfs=%u, not the %u the livepatch presents (blackwell_vfs); no VF is enabled and the rescan is not retried. `journalctl -k -b` has the geforce_sriov lines",
					k->pf.str, after.totalvfs, expect_vfs), GS_EXIT_FAIL;
		g = gs_card_vf_geometry(&after, expect_vfs);
		if (g != GS_GEOM_OK)
			return snprintf(why, len, "%s: %u VFs would not fit the card's slot after the rescan (VF offset %u, stride %u, functions in use %#04x): %s; no VF is enabled",
					k->pf.str, expect_vfs, after.sriov_offset, after.sriov_stride, occupied, gs_vf_geometry_text(g)), GS_EXIT_FAIL;
	}
	printf("%s: sriov_totalvfs=%u ari_enabled=%d msix_linked=%d, VF BARs assigned\n", k->pf.str, after.totalvfs,
	       after.ari_enabled, after.msix_linked);
	if (cfg->ari != GS_SW_OFF && after.ari_enabled != 1)
		printf("%s: ARI is not enabled: the livepatch module geforce_sriov presents ARI only when the card's hidden ARI capability names a next\n"
		       "function and the bridge supports ARI forwarding (kernel log: \"ARI stays off for this card\")\n",
		       k->pf.str);
	k->enable = 1;
	return GS_EXIT_OK;
}

/* ---- VF enable, type and power ------------------------------------------- */

static int sriov_manage_safe(const char *path, char *why, size_t len)
{
	struct stat st;

	if (stat(path, &st) < 0)
		return snprintf(why, len, "%.300s: %s (install NVIDIA's vGPU host driver)", path, strerror(errno)), -1;
	if (!S_ISREG(st.st_mode) || !(st.st_mode & S_IXUSR))
		return snprintf(why, len, "%.300s is not an executable file", path), -1;
	if (st.st_uid != 0 || (st.st_mode & 022))
		return snprintf(why, len, "%.300s is not root-owned or is group/world-writable", path), -1;
	return 0;
}

/*
 * sriov-manage is a root-owned executable, and lspci and setpci are there for it. This is the real
 * system's gs_host.enable_prereq: it vets the programs gs_run will execute as root.
 */
int gs_enable_prereq(const struct gs_config *cfg, char *why, size_t len)
{
	static const char *const deps[] = { "lspci", "setpci" };
	char p[GS_PATH_MAX];

	if (sriov_manage_safe(cfg->sriov_manage, why, len))
		return -1;
	for (size_t k = 0; k < sizeof(deps) / sizeof(deps[0]); k++)
		if (gs_find_program(deps[k], p, sizeof(p)))
			return snprintf(why, len, "%.200s needs %s (pciutils), not found in /usr/sbin:/usr/bin:/sbin:/bin",
					cfg->sriov_manage, deps[k]), -1;
	return 0;
}

static int vfs_bound(const char *sys, const struct gs_card *c, unsigned int want, char *bad, size_t len)
{
	char p[GS_PATH_MAX], target[GS_PATH_MAX];
	unsigned int i;

	for (i = 0; i < want; i++) {
		struct gs_addr a;
		struct gs_card vf;
		ssize_t n;
		const char *base;

		gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/virtfn%u", sys, c->pf.str, i);
		n = readlink(p, target, sizeof(target) - 1);
		if (n <= 0)
			return snprintf(bad, len, "virtfn%u missing", i), -1;
		target[n] = '\0';
		base = strrchr(target, '/');
		if (gs_addr_parse(base ? base + 1 : target, &a))
			return snprintf(bad, len, "virtfn%u unparsable", i), -1;
		gs_card_inspect(sys, &a, &vf);
		if (strcmp(vf.driver, "nvidia") != 0)
			return snprintf(bad, len, "VF %s bound to %s", a.str, vf.driver[0] ? vf.driver : "nothing"), -1;
	}
	return 0;
}

#define SRIOV_MANAGE_NOTE \
	"note: sriov-manage briefly stops nvidia-xid-logd, moves each GPU to pci-pf-stub to set sriov_numvfs,\n" \
	"binds it and the other functions on its bus to nvidia and runs `nvidia-smi -pm 1`; the result is\n" \
	"judged from sysfs, not from its exit status\n"

/*
 * sriov-manage -e on a PF, judged by state alone. A program that polls the GPU (nvidia-smi, an exporter) holds it for a moment, and
 * sriov-manage then fails on unbindLock before it changes anything. A run that failed and left the PF as it found it (on nvidia, no VF)
 * is run again after ENABLE_PAUSE_MS, for as long as retry_ms lasts; any other state is judged as it is. 0, GS_EXIT_REFUSED or GS_EXIT_FAIL.
 */
static int enable_pf(const struct gs_host *h, const struct gs_config *cfg, const struct gs_addr *pf, unsigned int vfs,
		     struct gs_card *c, unsigned int retry_ms, int *uncertain, char *why, size_t len)
{
	const char *argv[] = { cfg->sriov_manage, "-e", pf->str, NULL };
	char bad[256];
	unsigned long long first = mono_ms();
	unsigned int tries = 0;
	int r;

	if (strcmp(c->driver, "nvidia") != 0)
		return snprintf(why, len, "%s is bound to %s, not nvidia (load NVIDIA's vGPU host driver first)", pf->str,
				c->driver[0] ? c->driver : "nothing"), GS_EXIT_REFUSED;
	gs_notify_extend(retry_ms);
	for (;; gs_sleep_ms(ENABLE_PAUSE_MS)) {
		tries++;
		printf("%s -e %s\n", cfg->sriov_manage, pf->str);
		r = gs_host_run(h, argv, GS_MODULE_DEADLINE_MS);
		if (r == -ETIMEDOUT) {
			*uncertain = 1;
			return snprintf(why, len, "%.300s -e %s did not finish within %u ms; whether VFs were enabled is unknown",
					cfg->sriov_manage, pf->str, GS_MODULE_DEADLINE_MS), GS_EXIT_COLD_CYCLE;
		}
		if (r != 0 && tries == 1)
			printf("%s exited with %d; judging only the device state, and running it again while no VF exists and the GPU is still on nvidia\n",
			       cfg->sriov_manage, r);
		gs_card_inspect(h->sys, pf, c);
		if (r == 0 || c->numvfs != 0 || strcmp(c->driver, "nvidia") != 0)
			break;
		if (POLL_ELAPSED(first) >= retry_ms) {
			return snprintf(why, len, "%s: enable did not complete: sriov_numvfs=0 of %u; no VF was enabled in %u attempts over %u ms",
					pf->str, c->totalvfs, tries, POLL_ELAPSED(first)), GS_EXIT_FAIL;
		}
	}
	gs_notify_extend(VF_BIND_WAIT_MS);
	unsigned long long t0 = mono_ms();
	for (unsigned int t = 0;; t = POLL_ELAPSED(t0)) {
		gs_card_inspect(h->sys, pf, c);
		if (c->numvfs == c->totalvfs && c->numvfs >= 1 && c->numvfs <= vfs &&
		    vfs_bound(h->sys, c, c->numvfs, bad, sizeof(bad)) == 0 && strcmp(c->driver, "nvidia") == 0)
			break;
		if (t >= VF_BIND_WAIT_MS) {
			if (c->numvfs == 0)
				snprintf(bad, sizeof(bad), "no VF was enabled");
			else if (c->numvfs != c->totalvfs || c->numvfs > vfs)
				snprintf(bad, sizeof(bad), "VF count is not the presented 1..%u", vfs);
			else if (strcmp(c->driver, "nvidia") != 0)
				snprintf(bad, sizeof(bad), "PF bound to %s%s", c->driver[0] ? c->driver : "nothing",
					 strcmp(c->driver, "pci-pf-stub") == 0 ?
					 " (sriov-manage stopped mid-way; its driver_override may still name pci-pf-stub)" : "");
			else
				vfs_bound(h->sys, c, c->numvfs, bad, sizeof(bad));
			return snprintf(why, len, "%s: enable did not complete: sriov_numvfs=%u of %u; %s", pf->str,
					c->numvfs, c->totalvfs, bad), GS_EXIT_FAIL;
		}
		gs_sleep_ms(POLL_MS);
	}
	printf("%s: %u VFs enabled and bound to nvidia\n", pf->str, c->numvfs);
	return GS_EXIT_OK;
}

/* The card's VFs, all of them, each on nvidia with a power/control: k->vf and k->nvf set. */
static int vfs_ready(const struct gs_host *h, struct gs_vgpu_card *k, const struct gs_card *c, char *why, size_t len)
{
	char p[GS_PATH_MAX], drv[64];
	unsigned int j;

	if (c->numvfs < 1 || c->numvfs != c->totalvfs)
		return snprintf(why, len, "%s has %u of %u VFs enabled, an unexpected state", k->pf.str, c->numvfs,
				c->totalvfs), -1;
	if (gs_vf_list(h->sys, &k->pf, c->numvfs, k->vf, why, len))
		return -1;
	k->nvf = c->numvfs;
	for (j = 0; j < k->nvf; j++) {
		gs_dev_driver(h->sys, k->vf[j].str, drv, sizeof(drv));
		if (strcmp(drv, "nvidia") != 0)
			return snprintf(why, len, "VF %s of %s is bound to %s, not nvidia", k->vf[j].str, k->pf.str,
					drv[0] ? drv : "nothing"), -1;
		if (gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/power/control", h->sys, k->vf[j].str) || !gs_exists(p))
			return snprintf(why, len, "VF %s has no power/control", k->vf[j].str), -1;
	}
	return 0;
}

/* 1 when the VF's nvidia/creatable_vgpu_types lists type (lines like "942 : NVIDIA RTX6000-Ada-2Q"); name, when not NULL, gets its name. */
static int type_creatable(const char *sys, const char *vf, unsigned int type, char *name, size_t nlen)
{
	char p[GS_PATH_MAX], *data, *line, *save = NULL;
	size_t dlen;
	int found = 0;

	if (gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/nvidia/creatable_vgpu_types", sys, vf) ||
	    gs_read_whole(p, &data, &dlen, 1 << 16))
		return 0;
	for (line = strtok_r(data, "\n", &save); line && !found; line = strtok_r(NULL, "\n", &save)) {
		unsigned long v;
		char *end;

		while (*line == ' ' || *line == '\t')
			line++;
		if (*line < '0' || *line > '9')
			continue;
		v = strtoul(line, &end, 10);
		while (*end == ' ' || *end == '\t')
			end++;
		found = v == type && *end == ':';
		if (found && name) {
			end++;
			while (*end == ' ' || *end == '\t')
				end++;
			gs_copy(name, nlen, end);
			while (name[0] && (name[strlen(name) - 1] == ' ' || name[strlen(name) - 1] == '\r'))
				name[strlen(name) - 1] = '\0';
		}
	}
	free(data);
	return found;
}

/* The sentence for a type that nvidia/creatable_vgpu_types does not list. */
static void type_not_creatable_text(char *out, size_t len, const char *vf, unsigned int type)
{
	snprintf(out, len, "%s: this GPU does not offer vGPU type %u now; nothing written. `sudo geforce-sriov setup` lists the\n"
		 "types it offers. The driver keeps the types it registered first after a boot, so a list that should change\n"
		 "needs a reboot", vf, type);
}

/*
 * Before any write to a card whose VFs all have type 0 (the list of a VF with a type is partial, and a card in mixed-size mode lists by
 * its own rule, so both are left to the type write): every type the configuration gives its VFs must be in the list. 0 when it is, or
 * when it cannot be judged; -1 with the sentence in why.
 */
static int types_not_creatable(const struct gs_host *h, const struct gs_vgpu_card *k, char *why, size_t len)
{
	char p[GS_PATH_MAX], cur[32];
	unsigned int usable = gs_vgpu_card_usable(k, k->nvf);

	if (k->mixed || !k->nvf)
		return 0;
	for (unsigned int j = 0; j < k->nvf; j++)
		if (gs_read_dev_attr(h->sys, k->vf[j].str, "nvidia/current_vgpu_type", cur, sizeof(cur)) || strcmp(cur, "0") != 0)
			return 0;
	if (gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/nvidia/creatable_vgpu_types", h->sys, k->vf[0].str) || !gs_exists(p))
		return 0;
	for (unsigned int j = 0; j < usable; j++)
		if (!type_creatable(h->sys, k->vf[0].str, k->vf_type[j], NULL, 0)) {
			type_not_creatable_text(why, len, k->vf[0].str, k->vf_type[j]);
			return -1;
		}
	return 0;
}

/* The card's vGPU type on one VF: current_vgpu_type must be 0 or type, and type listed as creatable. */
static int set_type_vf(const struct gs_host *h, const struct gs_addr *vf, unsigned int type, unsigned int wait)
{
	char p[GS_PATH_MAX], cur[32], want[16];
	int r;

	snprintf(want, sizeof(want), "%u", type);
	if ((r = gs_read_dev_attr(h->sys, vf->str, "nvidia/current_vgpu_type", cur, sizeof(cur)))) {
		fprintf(stderr, "geforce-sriov: %s: nvidia/current_vgpu_type is unreadable: %s\n", vf->str, strerror(-r));
		return GS_EXIT_FAIL;
	}
	if (strcmp(cur, want) == 0) {
		printf("%s: vGPU type already %s\n", vf->str, want);
		return 0;
	}
	if (strcmp(cur, "0") != 0) {
		fprintf(stderr, "geforce-sriov: %s has vGPU type %s, not 0 or %s; nothing written\n", vf->str, cur, want);
		return GS_EXIT_FAIL;
	}
	gs_notify_extend(wait);
	unsigned long long t0 = mono_ms();
	for (unsigned int t = 0; !type_creatable(h->sys, vf->str, type, NULL, 0); t = POLL_ELAPSED(t0)) {
		if (t >= wait) {
			char text[512];

			type_not_creatable_text(text, sizeof(text), vf->str, type);
			fprintf(stderr, "geforce-sriov: %s\n", text);
			return GS_EXIT_FAIL;
		}
		gs_sleep_ms(POLL_MS);
	}
	gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/nvidia/current_vgpu_type", h->sys, vf->str);
	printf("%s: echo %s > nvidia/current_vgpu_type\n", vf->str, want);
	if ((r = sysfs_write(h, p, want, SYSFS_DEADLINE_MS)) == -ETIMEDOUT) {
		fprintf(stderr, "geforce-sriov: %s: writing the vGPU type did not finish within %u ms; whether it is set is unknown\n",
			vf->str, SYSFS_DEADLINE_MS);
		return GS_EXIT_COLD_CYCLE;
	}
	if (r) {
		fprintf(stderr, "geforce-sriov: %s: writing the vGPU type failed: %s\n", vf->str, strerror(-r));
		return GS_EXIT_FAIL;
	}
	if (gs_read_dev_attr(h->sys, vf->str, "nvidia/current_vgpu_type", cur, sizeof(cur)) || strcmp(cur, want) != 0) {
		fprintf(stderr, "geforce-sriov: %s: current_vgpu_type reads '%s' after writing %s\n", vf->str, cur, want);
		return GS_EXIT_FAIL;
	}
	return 0;
}

/* 1 when VF j of k has a type to release: one other than the type it is about to get (any type, with all set); cur gets the type read. */
static int type_to_release(const struct gs_host *h, const struct gs_vgpu_card *k, unsigned int usable, unsigned int j, int all, char *cur,
			   size_t len)
{
	unsigned int keep = j < usable ? k->vf_type[j] : 0;

	if (gs_read_dev_attr(h->sys, k->vf[j].str, "nvidia/current_vgpu_type", cur, len) || strcmp(cur, "0") == 0)
		return 0;
	return all || strtoul(cur, NULL, 10) != keep;
}

/* 1 when a row of users (gs_vf_users()) names vf: a VM definition gives it by address, or through a mapping that lists it. */
static int users_name(const struct gs_vf_user *users, int nu, const char *vf)
{
	for (int u = 0; u < nu; u++)
		if (strcmp(users[u].vf, vf) == 0)
			return 1;
	return 0;
}

/*
 * Which VFs of k activation gives their vGPU type (named[j]). NVIDIA's default leaves a VF without a type until a VM uses it, and
 * Proxmox sets the type from mdev= at each VM start and clears it at the stop, so only the VFs a libvirt domain or a QEMU process names
 * get one here (no hypervisor sets theirs). On a Proxmox host a keeper card (gs_frl_keeper()) has every VF typed, so that a VM's start
 * finds the type in place and keeps the card's frame-rate cap. The Proxmox VM files are not read: a boot does not wait for pmxcfs.
 * When the other VM files cannot be read, every VF counts as named and unread gets the file, so that no VM starts without its type.
 * 0, or -1 with unread set.
 */
static int vfs_named(const struct gs_host *h, const struct gs_config *cfg, const struct gs_vgpu_card *k, int named[GS_VFS_MAX], char *unread,
		     size_t ulen)
{
	static struct gs_vf_user users[GS_MAX_PFS * GS_VFS_MAX];
	int all = gs_frl_keeper(cfg, k->pf.str) && gs_proxmox_host(h->root), nu = 0;

	unread[0] = '\0';
	if (!all)
		nu = gs_vf_users_libvirt_qemu(h->root, users, GS_MAX_PFS * GS_VFS_MAX, unread, ulen);
	for (unsigned int j = 0; j < k->nvf && j < GS_VFS_MAX; j++)
		named[j] = all || unread[0] || users_name(users, nu, k->vf[j].str);
	return unread[0] ? -1 : 0;
}

/* Type 0 on one VF (gs_vm.h). */
int gs_vf_type_zero(const struct gs_host *h, const struct gs_addr *pf, const struct gs_addr *vf, const char *had)
{
	char p[GS_PATH_MAX], cur[32];
	int r;

	gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/nvidia/current_vgpu_type", h->sys, vf->str);
	printf("%s: echo 0 > nvidia/current_vgpu_type (it had type %s)\n", vf->str, had);
	r = sysfs_write(h, p, "0", SYSFS_DEADLINE_MS);
	if (r == -ETIMEDOUT) {
		fprintf(stderr, "geforce-sriov: %s: resetting the vGPU type did not finish within %u ms; whether it is reset is unknown\n",
			vf->str, SYSFS_DEADLINE_MS);
		return GS_EXIT_COLD_CYCLE;
	}
	if (r || gs_read_dev_attr(h->sys, vf->str, "nvidia/current_vgpu_type", cur, sizeof(cur)) || strcmp(cur, "0") != 0) {
		fprintf(stderr, "geforce-sriov: %s: its vGPU type could not be reset to 0%s%s (a VM may still use it). Stop every VM that uses a vGPU of %s, then run: sudo geforce-sriov activate\n",
			vf->str, r ? ": " : "", r ? strerror(-r) : "", pf->str);
		return GS_EXIT_FAIL;
	}
	return 0;
}

/*
 * Back to type 0 on the VFs of a card that carry another type than the one they are about to get (all of them with all set): NVIDIA's
 * heterogeneous mode (`-shm 1`) is refused with "In use by another client" while any VF carries a type, a changed vf_types list
 * needs the old types gone before the new ones are written, and so does a changed type. Callers that cannot be sure no VM runs on
 * the card ask stale_types_held() first. named: the VFs to look at (vfs_named()); NULL for every VF. 0, GS_EXIT_FAIL, or
 * GS_EXIT_COLD_CYCLE when a write did not finish.
 */
static int clear_vf_types(const struct gs_host *h, const struct gs_vgpu_card *k, unsigned int usable, int all, const int *named)
{
	char cur[32];
	int r;

	for (unsigned int j = 0; j < k->nvf; j++) {
		if ((named && !named[j]) || !type_to_release(h, k, usable, j, all, cur, sizeof(cur)))
			continue;
		if ((r = gs_vf_type_zero(h, &k->pf, &k->vf[j], cur)))
			return r;
	}
	return 0;
}

/*
 * Before any VF of the cards vc is written: a VF whose type is about to change (type_to_release) that a running VM holds is not
 * touched, and the activation is refused with the VM named (the reader is gs_vf_users). A VF no running VM
 * holds is set to 0 by finish_card first: Proxmox clears the type when its VM stops, so a type on a stopped VM's VF is only ours. A VF
 * no VM names is never written, so it is not judged. When the VM files cannot be read, no VF is known to be free, so that refuses
 * too. 0, or GS_EXIT_REFUSED with the sentence in why.
 */
static int stale_types_held(const struct gs_host *h, const struct gs_vgpu_card *vc, unsigned int n, char *why, size_t len)
{
	static struct gs_vf_user users[GS_MAX_PFS * GS_VFS_MAX];
	char cur[32], bad[GS_PATH_MAX];
	int nu = -1;

	for (unsigned int i = 0; i < n; i++) {
		const struct gs_vgpu_card *k = &vc[i];
		unsigned int usable = gs_vgpu_card_usable(k, k->nvf);

		for (unsigned int j = 0; j < k->nvf; j++) {
			if (!type_to_release(h, k, usable, j, 0, cur, sizeof(cur)))
				continue;
			if (nu < 0)
				nu = gs_vf_users(h->root, users, GS_MAX_PFS * GS_VFS_MAX, bad, sizeof(bad));
			if (bad[0])
				return snprintf(why, len, "%.150s is unreadable, so it is not known whether a VM uses %s, which has vGPU type %s and is "
						"to get another. Make the VM files readable, or stop every VM that uses a vGPU of %s, then run: sudo geforce-sriov activate\n",
						bad, k->vf[j].str, cur, k->pf.str), GS_EXIT_REFUSED;
			if (!users_name(users, nu, k->vf[j].str))
				continue;
			for (int u = 0; u < nu; u++)
				if (users[u].holds && users[u].running && strcmp(users[u].vf, k->vf[j].str) == 0)
					return snprintf(why, len, "VM %.40s (%.12s) holds %s, which has vGPU type %s and is to get type %u. Stop it, then run "
							"activate again; a VF no VM holds is set to 0 and then to its new type\n", users[u].vmid, users[u].manager,
							k->vf[j].str, cur, j < usable ? k->vf_type[j] : 0u), GS_EXIT_REFUSED;
		}
	}
	return 0;
}

/* power/control=on on one VF, then the gate: on and active read back after the write. */
static int power_on_vf(const struct gs_host *h, const struct gs_addr *vf)
{
	char ctl[GS_PATH_MAX], st[GS_PATH_MAX], c[32] = "", s[32] = "";
	int r;

	if (gs_pathf(ctl, sizeof(ctl), "%s/bus/pci/devices/%s/power/control", h->sys, vf->str) ||
	    gs_pathf(st, sizeof(st), "%s/bus/pci/devices/%s/power/runtime_status", h->sys, vf->str))
		return GS_EXIT_FAIL;
	if (gs_read_attr(ctl, c, sizeof(c)) == 0 && strcmp(c, "on") == 0) {
		printf("%s: power/control already on\n", vf->str);
	} else if ((r = sysfs_write(h, ctl, "on", SYSFS_DEADLINE_MS)) == -ETIMEDOUT) {
		fprintf(stderr, "geforce-sriov: %s: writing on to power/control did not finish within %u ms; whether it is on is unknown.\n"
			"Do not start a VM on it\n", vf->str, SYSFS_DEADLINE_MS);
		return GS_EXIT_COLD_CYCLE;
	} else if (r) {
		fprintf(stderr, "geforce-sriov: %s: writing on to power/control failed: %s; do not start a VM on it\n", vf->str,
			strerror(-r));
		return GS_EXIT_FAIL;
	} else {
		printf("%s: echo on > power/control\n", vf->str);
	}
	wait_attr_eq(st, "active", VF_ACTIVE_WAIT_MS);
	c[0] = s[0] = '\0';
	gs_read_attr(ctl, c, sizeof(c));
	gs_read_attr(st, s, sizeof(s));
	printf("%s: gate: power/control=%s runtime_status=%s\n", vf->str, c, s);
	if (strcmp(c, "on") != 0 || strcmp(s, "active") != 0) {
		fprintf(stderr, "geforce-sriov: %s is not on/active after the write; do not start a VM on it\n", vf->str);
		return GS_EXIT_FAIL;
	}
	return 0;
}

/*
 * Mixed-size mode (`nvidia-smi vgpu -i <pci> -shm 1`, NVIDIA's vGPU user guide, "Putting a GPU into Mixed-Size Mode on a Linux with
 * KVM Hypervisor"): the GPU takes vGPUs of different frame buffer sizes. It needs no vGPU on the card, and on KVM it reverts to
 * equal-size mode at a host reboot, a manager reload or a GPU reset, so every boot activation sets it again. The read-back is
 * gs_card_mixed_mode().
 */

/*
 * GS_EXIT_REFUSED with the VM named when a running VM holds a VF of k (mixed-size mode off resets every type), else 0. Only the boot
 * activation switches the mode, and no Proxmox VM runs then (pve-guests starts after activation), so the Proxmox VM files are not read.
 */
static int mixed_off_held(const struct gs_host *h, const struct gs_vgpu_card *k)
{
	static struct gs_vf_user users[GS_MAX_PFS * GS_VFS_MAX];
	char bad[GS_PATH_MAX];
	int nu = gs_vf_users_libvirt_qemu(h->root, users, GS_MAX_PFS * GS_VFS_MAX, bad, sizeof(bad));

	if (bad[0]) {
		fprintf(stderr, "geforce-sriov: %s: mixed-size mode is on and vf_types is not set, but %.150s is unreadable, so it is not known whether a VM uses a vGPU "
			"of the card. Stop every VM that uses one, then run: sudo geforce-sriov activate\n", k->pf.str, bad);
		return GS_EXIT_REFUSED;
	}
	for (int u = 0; u < nu; u++)
		for (unsigned int j = 0; j < k->nvf; j++)
			if (users[u].holds && users[u].running && strcmp(users[u].vf, k->vf[j].str) == 0) {
				fprintf(stderr, "geforce-sriov: %s: mixed-size mode is on and vf_types is not set, and VM %.40s (%.12s) holds %s. Turning the mode off resets "
					"every VF's type. Stop it, then run: sudo geforce-sriov activate\n", k->pf.str, users[u].vmid, users[u].manager, k->vf[j].str);
				return GS_EXIT_REFUSED;
			}
	return 0;
}

/*
 * Mixed-size mode on (the sizes of vf_types are set) or off (vf_types is not set, and the card still has the mode from an earlier
 * run): both need no vGPU on the card. 0, GS_EXIT_FAIL, or GS_EXIT_COLD_CYCLE.
 */
static int mixed_mode_set(const struct gs_host *h, const struct gs_vgpu_card *k, unsigned int usable, int on)
{
	const struct gs_addr *pf = &k->pf;
	char id[64], out[1024] = "";
	const char *set[] = { "nvidia-smi", "vgpu", "-i", id, "-shm", on ? "1" : "0", NULL };
	int r, now;

	snprintf(id, sizeof(id), "%08x:%02x:%02x.%x", pf->domain, pf->bus, pf->slot, pf->func);
	now = gs_card_mixed_mode(h, pf);
	if (now == on || (!on && now != 1)) {
		if (on)
			printf("%s: mixed-size mode already on\n", pf->str);
		return 0;
	}
	/* Off clears every VF's type: a running VM must not hold one (an unknown state is not "off"). */
	if (!on && (r = mixed_off_held(h, k)))
		return r;
	/* As measured: the mode is refused while any VF carries a type, so every VF goes to type 0 first. */
	if ((r = clear_vf_types(h, k, usable, 1, NULL)))
		return r;
	printf("nvidia-smi vgpu -i %s -shm %d\n", id, on);
	r = h->capture ? h->capture(set, out, sizeof(out)) : -1;
	if (r != 0) {
		if (r == -ETIMEDOUT)
			fprintf(stderr, "geforce-sriov: %s: nvidia-smi did not answer within %u s, so the card was not put into %s-size mode\n",
				pf->str, GS_CAPTURE_TIMEOUT_MS / 1000, on ? "mixed" : "equal");
		else
			fprintf(stderr, "geforce-sriov: %s: nvidia-smi did not put the card into %s-size mode%s%.200s\n", pf->str,
				on ? "mixed" : "equal", out[0] ? ": " : "", out);
		fprintf(stderr, "It needs no vGPU on the card; stop every VM that uses one, then run: sudo geforce-sriov activate\n");
		return GS_EXIT_FAIL;
	}
	if (gs_card_mixed_mode(h, pf) != on) {
		if (on)
			fprintf(stderr, "geforce-sriov: %s: `nvidia-smi -q` does not show 'vGPU Heterogeneous Mode : Enabled' after -shm 1, so the sizes in\n"
				"vf_types were not applied. Nothing more was written to this card\n", pf->str);
		else
			fprintf(stderr, "geforce-sriov: %s: `nvidia-smi -q` still shows 'vGPU Heterogeneous Mode : Enabled' after -shm 0. Nothing more was written to this card\n",
				pf->str);
		return GS_EXIT_FAIL;
	}
	return 0;
}

/* One frame-rate cap value written to one VF: a failed write is a warning, a write that did not finish is GS_EXIT_COLD_CYCLE. */
static int frl_set(const struct gs_host *h, const struct gs_frl *f, const struct gs_addr *vf)
{
	char param[32], why[256];
	int r;

	gs_frl_param(f, param, sizeof(param));
	printf("%s: echo %s > nvidia/vgpu_params\n", vf->str, param);
	r = gs_frl_write_vf(h, f, vf->str, why, sizeof(why));
	if (r == -ETIMEDOUT) {
		fprintf(stderr, "geforce-sriov: %s: writing the frame-rate cap did not finish within %u ms; whether it is set is unknown\n", vf->str,
			SYSFS_DEADLINE_MS);
		return GS_EXIT_COLD_CYCLE;
	}
	if (r)
		fprintf(stderr, "geforce-sriov: warning: %s: the frame-rate cap was not set (%s); VMs on this VF keep NVIDIA's frame-rate limit\n", vf->str, why);
	return 0;
}

/*
 * The card's frame-rate cap on one VF, right after the VF's type and before any VM starts (a type reset clears it; the attribute is
 * not writable while a VM holds the VF). Nothing is written without a cap. 0, or GS_EXIT_COLD_CYCLE when the write did not finish.
 */
static int cap_vf(const struct gs_host *h, const struct gs_config *cfg, const struct gs_addr *pf, const struct gs_addr *vf)
{
	struct gs_frl f = gs_config_frl_for(cfg, pf->str);
	char param[32];

	if (!gs_frl_param(&f, param, sizeof(param)))
		return 0;
	return frl_set(h, &f, vf);
}

int gs_vf_bring_up(const struct gs_host *h, const struct gs_config *cfg, const struct gs_addr *pf, const struct gs_addr *vf, unsigned int type,
		   unsigned int wait_ms)
{
	int r;

	if ((r = set_type_vf(h, vf, type, wait_ms)) || (r = cap_vf(h, cfg, pf, vf)))
		return r;
	return power_on_vf(h, vf);
}

/* Until the VF is bound to nvidia and nvidia-vgpu-mgr has published its nvidia/creatable_vgpu_types. 0, or GS_EXIT_FAIL with the reason. */
static int wait_types_file(const struct gs_host *h, const struct gs_addr *pf, const struct gs_addr *vf, unsigned int wait)
{
	char p[GS_PATH_MAX], drv[64], why[512];

	gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/nvidia/creatable_vgpu_types", h->sys, vf->str);
	gs_notify_extend(wait);
	unsigned long long t0 = mono_ms();
	for (unsigned int t = 0, next_poll = 0;; t = POLL_ELAPSED(t0)) {
		gs_dev_driver(h->sys, vf->str, drv, sizeof(drv));
		if (strcmp(drv, "nvidia") == 0 && gs_exists(p))
			return 0;
		/* A card the manager refuses is named at once, not after the whole wait; the journal is read about once a second. */
		if (t >= next_poll && (next_poll += 1000) && gs_vgpud_unsupported(h, pf, why, sizeof(why))) {
			fprintf(stderr, "geforce-sriov: %s\n", why);
			return GS_EXIT_FAIL;
		}
		if (t >= wait) {
			fprintf(stderr, "geforce-sriov: %s: no nvidia/creatable_vgpu_types %u ms after nvidia-vgpu-mgr started (bound to %s);\n"
				"nvidia-vgpu-mgr publishes it (`journalctl -u nvidia-vgpu-mgr -b`). Do not start a VM on it\n",
				vf->str, wait, drv[0] ? drv : "nothing");
			return GS_EXIT_FAIL;
		}
		gs_sleep_ms(POLL_MS);
	}
}

/*
 * 1 when the VF's list offers type within wait ms (a list changes as the VFs before it get their types), else 0. A VF whose list is
 * there but cannot be read (the manager answers EIO for a VF its card has no room to type: "Failed to get instances") never lists
 * anything, so it is not waited for.
 */
static int type_listed_within(const struct gs_host *h, const struct gs_addr *vf, unsigned int type, unsigned int wait)
{
	char p[GS_PATH_MAX], *data;
	size_t dlen;

	gs_notify_extend(wait);
	unsigned long long t0 = mono_ms();

	for (unsigned int t = 0;; t = POLL_ELAPSED(t0)) {
		int r = gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/nvidia/creatable_vgpu_types", h->sys, vf->str);

		if (!r && (r = gs_read_whole(p, &data, &dlen, 1 << 16)) < 0 && r != -ENOENT)
			return 0;
		if (!r) {
			free(data);
			if (type_creatable(h->sys, vf->str, type, NULL, 0))
				return 1;
		}
		if (t >= wait)
			return 0;
		gs_sleep_ms(POLL_MS);
	}
}

/*
 * After the daemons started: the same VFs again, then the type of each VF a VM names and the power of every VF. The types come from the
 * resolver (src/cardplan.c) with the type table read now, so that a VF the card cannot hold at its type stays without one (it is named,
 * not hidden). 0; GS_EXIT_REFUSED when a configured type is not in the driver's list (nothing on the card was written); GS_EXIT_FAIL; or
 * GS_EXIT_COLD_CYCLE when a write did not finish, after which no further VF is written.
 */
static int finish_card(const struct gs_host *h, const struct gs_config *cfg, const struct gs_activate_opts *o,
		       const struct gs_vgpu_card *k0, unsigned int wait)
{
	struct gs_vgpu_card plan = *k0;
	const struct gs_vgpu_card *k = &plan;
	struct gs_addr now[GS_VFS_MAX];
	char why[512], unread[GS_PATH_MAX];
	struct gs_card c;
	unsigned int j, usable, typed = 0;
	int named[GS_VFS_MAX], r;

	gs_card_inspect(h->sys, &k->pf, &c);
	if (c.numvfs != k->nvf || gs_vf_list(h->sys, &k->pf, c.numvfs, now, why, sizeof(why))) {
		fprintf(stderr, "geforce-sriov: %s: after the daemons started it has %u VFs, not the %u it had%s%s\n", k->pf.str,
			c.numvfs, k->nvf, c.numvfs == k->nvf ? ": " : "", c.numvfs == k->nvf ? why : "");
		return GS_EXIT_FAIL;
	}
	for (j = 0; j < k->nvf; j++) {
		if (strcmp(now[j].str, k->vf[j].str) != 0) {
			fprintf(stderr, "geforce-sriov: %s: virtfn%u is %s after the daemons started, not %s\n", k->pf.str, j,
				now[j].str, k->vf[j].str);
			return GS_EXIT_FAIL;
		}
	}
	if (gs_vgpu_cards_plan(h, cfg, o, &plan, 1, 1, why, sizeof(why))) {
		fprintf(stderr, "geforce-sriov: %s: %s\n", k->pf.str, why);
		return GS_EXIT_FAIL;
	}
	usable = gs_vgpu_card_usable(k, k->nvf);
	if (!usable) {
		fprintf(stderr, "geforce-sriov: %s: %s, so no VF can take its type. To choose another vGPU type, run: sudo geforce-sriov setup "
			"(choose \"Change the VFs and vGPU types of one card\")\n", k->pf.str, k->cap_why[0] ? k->cap_why : "the card holds none of the chosen types");
		return GS_EXIT_FAIL;
	}
	if (usable < k->nvf)
		printf("%s: %u of %u VFs can get a vGPU type: %s. The other VFs stay without one. To change the VF count, run: sudo geforce-sriov setup "
		       "(choose \"Change the VFs and vGPU types of one card\"), then reboot\n", k->pf.str, usable, k->nvf, k->cap_why);
	/* NVIDIA's default: a VF gets its type when a VM uses it. So only the VFs activation types for a VM (vfs_named()) get one here. */
	if (vfs_named(h, cfg, k, named, unread, sizeof(unread)))
		fprintf(stderr, "geforce-sriov: warning: %s: %.150s cannot be read, so it is not known which VFs the VMs use. Every VF gets its vGPU type, "
			"so that no VM starts without one\n", k->pf.str, unread);
	/* The configured types must be offered before anything on the card is written; a type the driver does not list refuses here. */
	if ((r = wait_types_file(h, &k->pf, &k->vf[0], wait)))
		return r;
	if (types_not_creatable(h, k, why, sizeof(why))) {
		fprintf(stderr, "geforce-sriov: %s\n", why);
		return GS_EXIT_REFUSED;
	}
	/*
	 * Mixed-size mode follows vf_types (on for different sizes, off again when the list is gone), but only the boot activation switches
	 * it, before any VF has a type (gs_vgpu_cards_plan()): at run time the plan keeps the card's mode, and says so.
	 */
	if (k->mode_kept)
		printf("%s: the sizes in vf_types take effect at the next boot: the card's mixed-size mode changes only at boot, before\n"
		       "the VFs get a type. Until then every VF gets the card's vGPU type.\n", k->pf.str);
	else if (o->boot && c.entry && (r = mixed_mode_set(h, k, usable, k->mixed)))
		return r;
	/* A VF with another type than the one it is about to get goes to 0 first (finish_existing refused every VF a running VM holds). */
	if ((r = clear_vf_types(h, k, usable, 0, named)))
		return r;
	for (j = 0; j < usable; j++) {
		const struct gs_addr *vf = &k->vf[j];

		/* A VF no VM names stays without a type, but is powered on like every VF, so that `vm attach` can type it at any time. */
		if (!named[j]) {
			if ((r = power_on_vf(h, vf)))
				return r;
			continue;
		}
		if ((r = wait_types_file(h, &k->pf, vf, wait)))
			return r;
		/*
		 * The list of a card that has typed VFs shrinks with each type: a type that holds fewer instances than the VFs a VM names ends
		 * the typed VFs here, as the table's instance count would have (the table can be higher than what the driver offers).
		 */
		if (typed > 0 && !k->mixed && !type_listed_within(h, vf, k->vf_type[j], wait)) {
			struct gs_card tc = c;
			unsigned int inst = gs_card_types_load(h, &tc) ? gs_card_type_instances(&tc, k->vf_type[j]) : 0;

			/* The card's own table holds more: the driver, not the type, stops here (a build for fewer VFs, `geforce-sriov status`), and no count is inferred from it. */
			if (inst > typed) {
				printf("%s: %s does not offer type %u, which the card's type table holds %u of, so %u of %u VFs get a vGPU type and the others stay without one.\n"
				       "The driver limits the VFs; `sudo geforce-sriov status` names why, and `sudo geforce-sriov report` collects the details\n",
				       k->pf.str, vf->str, k->vf_type[j], inst, typed, k->nvf);
				break;
			}
			printf("%s: type %u holds %u VF%s on this GPU, so %u of %u VFs get a vGPU type. The other VFs stay without one. To change the VF count, run: "
			       "sudo geforce-sriov setup (choose \"Change the VFs and vGPU types of one card\"), then reboot\n",
			       k->pf.str, k->vf_type[j], typed, typed == 1 ? "" : "s", typed, k->nvf);
			gs_card_held_store(h, &c, k->vf_type[j], typed);
			break;
		}
		if ((r = gs_vf_bring_up(h, cfg, &k->pf, vf, k->vf_type[j], wait)))
			return r;
		typed++;
	}
	return 0;
}

/* ---- retype VF: a VF whose guest cannot attach ----------------------------------------------------------------- */

/*
 * A VF whose guest fails with "Cannot attach gpu" or RmInitAdapter 0x22:0x65 is put right by writing vGPU type 0 and then its type
 * again while nvidia-vgpu-mgr runs, with the VM stopped (measured on a Blackwell card, 40 s: nvidia-smi and CUDA
 * in the guest worked afterwards; not tried on Ada). The VF is judged as activation judges it: no activation runs (no guard, no
 * activating record), the card must be selected, a running VM must not hold the VF, the manager must run, and the VF must be one the card's type table gives a type to. 0, or GS_EXIT_REFUSED
 * (nothing written), GS_EXIT_FAIL, GS_EXIT_COLD_CYCLE (a write did not finish).
 */
int gs_repair_vf(const struct gs_host *h, const struct gs_config *cfg, const char *vf_str)
{
	static struct gs_vf_user users[GS_MAX_PFS * GS_VFS_MAX];
	const char *active[] = { "systemctl", "is-active", "--quiet", "nvidia-vgpu-mgr.service", NULL };
	struct gs_addr vf, pf, vfs[GS_VFS_MAX];
	struct gs_activate_opts none;
	struct gs_vgpu_card k;
	struct gs_card c;
	char p[GS_PATH_MAX], target[GS_PATH_MAX], cur[32], why[512], bad[GS_PATH_MAX];
	unsigned int j, usable, type;
	ssize_t n;
	int r;

	if (gs_addr_parse(vf_str, &vf))
		return fprintf(stderr, "geforce-sriov: '%s' is not a PCI address\n", vf_str), GS_EXIT_USAGE;
	/* An activation changes the VFs' types itself, and its guard or activating record means the card state is not settled: nothing is written then. */
	if (!gs_pathf(p, sizeof(p), "%s/" GS_ACTIVATING_NAME, h->run_dir) && gs_exists(p))
		return fprintf(stderr, "geforce-sriov: refused, nothing changed: an activation is running or was interrupted (%s is set). Wait for it to finish, or see `sudo geforce-sriov status`\n",
			       p), GS_EXIT_REFUSED;
	if (!gs_pathf(p, sizeof(p), "%s/" GS_ATTEMPT_NAME, h->state_dir) && gs_exists(p))
		return fprintf(stderr, "geforce-sriov: refused, nothing changed: the activation lock %s is set (an activation is running or did not finish)\n%s\n",
			       p, gs_recovery_msg), GS_EXIT_REFUSED;
	if (gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/physfn", h->sys, vf.str) || (n = readlink(p, target, sizeof(target) - 1)) <= 0)
		return fprintf(stderr, "geforce-sriov: refused, nothing changed: %s is not a VF of a GPU on this host\n", vf.str), GS_EXIT_REFUSED;
	target[n] = '\0';
	if (gs_addr_parse(strrchr(target, '/') ? strrchr(target, '/') + 1 : target, &pf) || !gs_addr_listed(cfg->bdfs, cfg->nbdfs, pf.str))
		return fprintf(stderr, "geforce-sriov: refused, nothing changed: %s is not a VF of a selected GPU (`sudo geforce-sriov status` lists them)\n",
			       vf.str), GS_EXIT_REFUSED;
	gs_card_inspect(h->sys, &pf, &c);
	if (!c.present || !c.entry || !c.numvfs || gs_vf_list(h->sys, &pf, c.numvfs < GS_VFS_MAX ? c.numvfs : GS_VFS_MAX, vfs, why, sizeof(why)))
		return fprintf(stderr, "geforce-sriov: refused, nothing changed: the VFs of %s cannot be listed%s%s\n", pf.str, c.numvfs ? ": " : " (it has none)",
			       c.numvfs ? why : ""), GS_EXIT_REFUSED;
	for (j = 0; j < c.numvfs && j < GS_VFS_MAX && strcmp(vfs[j].str, vf.str) != 0; j++)
		;
	if (j >= c.numvfs || j >= GS_VFS_MAX)
		return fprintf(stderr, "geforce-sriov: refused, nothing changed: %s is not among the VFs of %s\n", vf.str, pf.str), GS_EXIT_REFUSED;
	/* The VM must be stopped: a running VM that holds this VF would lose it. */
	r = gs_vf_users(h->root, users, GS_MAX_PFS * GS_VFS_MAX, bad, sizeof(bad));
	if (bad[0])
		return fprintf(stderr, "geforce-sriov: refused, nothing changed: %.150s is unreadable, so it is not known whether a VM uses %s\n", bad, vf.str),
		       GS_EXIT_REFUSED;
	for (int i = 0; i < r; i++)
		if (users[i].holds && users[i].running && strcmp(users[i].vf, vf.str) == 0)
			return fprintf(stderr, "geforce-sriov: refused, nothing changed: VM %.40s (%.12s) holds %s. Stop it, then run: sudo geforce-sriov retype %s\n",
				       users[i].vmid, users[i].manager, vf.str, vf.str), GS_EXIT_REFUSED;
	if (gs_host_run(h, active, GS_CAPTURE_TIMEOUT_MS) != 0)
		return fprintf(stderr, "geforce-sriov: refused, nothing changed: nvidia-vgpu-mgr is not running, and a vGPU type is never written while it is stopped\n"),
		       GS_EXIT_REFUSED;
	memset(&none, 0, sizeof(none));
	memset(&k, 0, sizeof(k));
	k.pf = pf;
	if ((r = gs_vgpu_cards_plan(h, cfg, &none, &k, 1, 0, why, sizeof(why))))
		return fprintf(stderr, "geforce-sriov: refused, nothing changed: %s\n", why), r;
	usable = gs_vgpu_card_usable(&k, c.numvfs);
	if (j >= usable)
		return fprintf(stderr, "geforce-sriov: refused, nothing changed: %s has no vGPU type: %s\n", vf.str,
			       k.cap_why[0] ? k.cap_why : "the card holds no more instances of its type"), GS_EXIT_REFUSED;
	type = k.vf_type[j];
	if (gs_read_dev_attr(h->sys, vf.str, "nvidia/current_vgpu_type", cur, sizeof(cur)))
		return fprintf(stderr, "geforce-sriov: refused, nothing changed: %s/nvidia/current_vgpu_type is unreadable (is nvidia bound to the VF?)\n", vf.str),
		       GS_EXIT_REFUSED;
	gs_notify_extend(2u * SYSFS_DEADLINE_MS + VF_TYPES_WAIT_MS);
	if (strcmp(cur, "0") != 0) {
		gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/nvidia/current_vgpu_type", h->sys, vf.str);
		printf("%s: echo 0 > nvidia/current_vgpu_type (it had type %s)\n", vf.str, cur);
		r = sysfs_write(h, p, "0", SYSFS_DEADLINE_MS);
		if (r == -ETIMEDOUT)
			return fprintf(stderr, "geforce-sriov: %s: resetting the vGPU type did not finish within %u ms; whether it is reset is unknown. Run `sudo geforce-sriov status` before anything else\n",
				       vf.str, SYSFS_DEADLINE_MS), GS_EXIT_FAIL;
		if (r || gs_read_dev_attr(h->sys, vf.str, "nvidia/current_vgpu_type", cur, sizeof(cur)) || strcmp(cur, "0") != 0)
			return fprintf(stderr, "geforce-sriov: %s: its vGPU type could not be reset to 0%s%s\n", vf.str, r ? ": " : "", r ? strerror(-r) : ""), GS_EXIT_FAIL;
	}
	if (gs_vf_bring_up(h, cfg, &pf, &vf, type, VF_TYPES_WAIT_MS))
		return GS_EXIT_FAIL; /* the message above names the write; no activation lock is involved here */
	printf("%s: vGPU type %u was set to 0 and then to %u again, and read back. Start the VM again. "
	       "If the VM still fails, sudo geforce-sriov status shows what else is wrong.\n", vf.str, type, type);
	return GS_EXIT_OK;
}

/* ---- the cap keeper: the type and the frame-rate cap back on a VF whose Proxmox VM stopped --------------------------------------- */

/* How long a type may take to be creatable before the VF is left for the next trigger (activation waits far longer: it has nothing else to do). */
#define RETYPE_WAIT_MS 2000u

/* 1 when Proxmox has reserved the VF for a VM that is starting, running or still being cleaned up (its pci-id-reservations file). */
static int pve_reserved(const struct gs_host *h, const char *vf)
{
	char p[GS_PATH_MAX], *data, *line, *save = NULL;
	size_t dlen;
	int found = 0;

	if (gs_pathf(p, sizeof(p), "%s/var/run/qemu-server/pci-id-reservations", h->root ? h->root : "") ||
	    gs_read_whole(p, &data, &dlen, 1 << 16))
		return 0;
	for (line = strtok_r(data, "\n", &save); line && !found; line = strtok_r(NULL, "\n", &save))
		found = strncmp(line, vf, strlen(vf)) == 0 && line[strlen(vf)] == ' ';
	free(data);
	return found;
}

/*
 * `geforce-sriov retype`, the keeper of a card's frame-rate cap on a Proxmox host. A type write clears a VF's vgpu_params, where the cap
 * lives (src/frl.c). Proxmox writes type 0 to the VF of every VM it stops and sets the type from mdev= at the next start, and that start
 * writes nothing when the VF already has the type (qemu-server PCI/Mdev.pm, create_nvidia_device). So on a keeper card (gs_frl_keeper())
 * this sets the type that a stopped Proxmox VM's mdev= names, then the card's cap, on every VF of the card that reads 0; the VM's next
 * start then keeps the cap. Nothing is written on a card without a cap of the config (NVIDIA's default), on a VF a running VM holds or
 * Proxmox has reserved for a VM (its start sets the type itself, and a write in between would fail its own), while the manager is
 * stopped, or while an activation runs or did not finish. geforce-sriov-retype.path runs it after each change of /run/qemu-server, and
 * activation starts that watch only while a keeper card exists (keeper_watch()). Prints one line per VF it changes and nothing else.
 * 0 (also when it skipped something), or GS_EXIT_FAIL / GS_EXIT_COLD_CYCLE after a failed write.
 */
int gs_retype(const struct gs_host *h, const struct gs_config *cfg)
{
	static struct gs_vf_user users[GS_MAX_PFS * GS_VFS_MAX];
	const char *active[] = { "systemctl", "is-active", "--quiet", "nvidia-vgpu-mgr.service", NULL };
	struct gs_activate_opts none;
	struct gs_vgpu_card *cards;
	unsigned int n = 0, i, j;
	char p[GS_PATH_MAX], why[512], bad[GS_PATH_MAX];
	int r, nu, rc = GS_EXIT_OK;

	if (!gs_frl_any_keeper(cfg))
		return GS_EXIT_OK; /* NVIDIA's default on every card: Proxmox sets and clears the types itself */
	if ((!gs_pathf(p, sizeof(p), "%s/" GS_ACTIVATING_NAME, h->run_dir) && gs_exists(p)) ||
	    (!gs_pathf(p, sizeof(p), "%s/" GS_ATTEMPT_NAME, h->state_dir) && gs_exists(p)))
		return GS_EXIT_OK; /* an activation sets every type itself, and an unfinished one is not judged here */
	if (gs_host_run(h, active, GS_CAPTURE_TIMEOUT_MS) != 0)
		return GS_EXIT_OK; /* a type is never written while the manager is stopped; the next activation sets it */
	memset(&none, 0, sizeof(none));
	cards = calloc(GS_CFG_MAX_BDFS, sizeof(*cards));
	if (!cards)
		return GS_EXIT_FAIL;
	if (gs_select_cards(h->sys, cfg, &none, cards, &n) ||
	    gs_vgpu_cards_plan(h, cfg, &none, cards, n, 0, why, sizeof(why))) {
		free(cards);
		return GS_EXIT_OK; /* not a state this command judges: status and check say what is wrong */
	}
	nu = gs_vf_users(h->root, users, GS_MAX_PFS * GS_VFS_MAX, bad, sizeof(bad));
	if (bad[0]) {
		fprintf(stderr, "geforce-sriov: retype: %.150s is unreadable, so it is not known which VFs a VM holds; nothing changed\n", bad);
		free(cards);
		return GS_EXIT_OK;
	}
	for (i = 0; i < n && rc == GS_EXIT_OK; i++) {
		struct gs_vgpu_card *k = &cards[i];
		struct gs_card c;
		unsigned int usable;

		if (!gs_frl_keeper(cfg, k->pf.str))
			continue;
		gs_card_inspect(h->sys, &k->pf, &c);
		if (!c.present || !c.entry || c.numvfs < 1 || strcmp(c.driver, "nvidia") != 0 ||
		    gs_vf_list(h->sys, &k->pf, c.numvfs < GS_VFS_MAX ? c.numvfs : GS_VFS_MAX, k->vf, why, sizeof(why)))
			continue;
		usable = gs_vgpu_card_usable(k, c.numvfs);
		for (j = 0; j < usable && j < GS_VFS_MAX && rc == GS_EXIT_OK; j++) {
			const struct gs_addr *vf = &k->vf[j];
			char cur[32], had[32];
			const char *vm = NULL;
			unsigned int type = 0;
			int held = 0, other;

			if (gs_read_dev_attr(h->sys, vf->str, "nvidia/current_vgpu_type", cur, sizeof(cur)) || strcmp(cur, "0") != 0)
				continue;
			for (int u = 0; u < nu; u++) {
				if (strcmp(users[u].vf, vf->str) != 0)
					continue;
				held |= users[u].holds && users[u].running;
				if (!strcmp(users[u].manager, "proxmox") && users[u].type)
					vm = users[u].vmid, type = users[u].type;
			}
			if (!vm || held || pve_reserved(h, vf->str))
				continue;
			/*
			 * In equal-size mode the card offers only the size its typed VFs have: a VF typed by hand with another size makes this type
			 * unavailable until it goes. Said once per VF and run, and no write: the unit that runs this must not fail on it again and again.
			 */
			if (!k->mixed && (other = gs_vf_typed(h->sys, &k->pf, type, had, sizeof(had))) >= 0) {
				fprintf(stderr, "geforce-sriov: retype: %s: not set to vGPU type %u for VM %s. %s has vGPU type %s, and this GPU runs one vGPU size "
					"at a time, so it does not offer type %u now. Nothing written. Write 0 to %s's nvidia/current_vgpu_type, or stop the VM "
					"that uses it, then start VM %s\n", vf->str, type, vm, k->vf[other].str, had, type, k->vf[other].str, vm);
				continue;
			}
			printf("%s: type 0, and VM %s names it with mdev=nvidia-%u; setting the type and the frame-rate cap\n", vf->str, vm, type);
			if ((r = gs_vf_bring_up(h, cfg, &k->pf, vf, type, RETYPE_WAIT_MS)))
				rc = r;
		}
	}
	free(cards);
	return rc;
}

/*
 * The cap keeper's watch (geforce-sriov-retype.path, which install places only on a Proxmox host with a card that has a cap of its
 * own): started while a selected card is a keeper card, stopped otherwise. --no-block: at boot the path unit is ordered after this
 * activation.
 */
static void keeper_watch(const struct gs_host *h, const struct gs_config *cfg)
{
	const char *argv[] = { "systemctl", gs_frl_any_keeper(cfg) ? "start" : "stop", "--no-block", GS_UNIT_RETYPE_PATH, NULL };
	char p[GS_PATH_MAX];

	if (h->run && !gs_pathf(p, sizeof(p), "%s" UNIT_DIR "/" GS_UNIT_RETYPE_PATH, h->root ? h->root : "") && gs_exists(p))
		gs_host_run(h, argv, GS_CAPTURE_TIMEOUT_MS);
}

/* ---- bounded waits -------------------------------------------------------- */

/* Wait for path to appear (want 1) or disappear: 0 reached, -1 after ms. */
static int wait_exists(const char *path, int want, unsigned int ms)
{
	gs_notify_extend(ms);
	unsigned long long t0 = mono_ms();
	for (unsigned int t = 0;; t = POLL_ELAPSED(t0)) {
		if (gs_exists(path) == want)
			return 0;
		if (t >= ms)
			return -1;
		gs_sleep_ms(POLL_MS);
	}
}

/* Wait for path to read want: 0 reached, -1 after ms. */
static int wait_attr_eq(const char *path, const char *want, unsigned int ms)
{
	char buf[64];

	gs_notify_extend(ms);
	unsigned long long t0 = mono_ms();
	for (unsigned int t = 0;; t = POLL_ELAPSED(t0)) {
		if (gs_read_attr(path, buf, sizeof(buf)) == 0 && strcmp(buf, want) == 0)
			return 0;
		if (t >= ms)
			return -1;
		gs_sleep_ms(POLL_MS);
	}
}

/* ---- display modules and host-wide VF presence ---------------------------- */

/*
 * A block in /run/modprobe.d stops loads of nvidia_drm and nvidia_uvm by name (modprobe,
 * nvidia-modprobe) during the VF enable window: a module that holds a PF loses NVIDIA's
 * unbindLock. udev's alias loads are a separate path and are stopped by the alias overrides that
 * install writes. The file is rewritten inert once the display stack is loaded. /run is cleared
 * at reboot; a block left by a killed run keeps nvidia_uvm from loading until then.
 */
static int enable_block_path(const struct gs_host *h, char *buf, size_t len)
{
	return gs_pathf(buf, len, "%s/../modprobe.d/zz-geforce-sriov-enable.conf", h->run_dir);
}

static int enable_block_set(const struct gs_host *h, const char *content, char *why, size_t len)
{
	char p[GS_PATH_MAX], dir[GS_PATH_MAX];
	int r;

	if (enable_block_path(h, p, sizeof(p)) || gs_pathf(dir, sizeof(dir), "%s/../modprobe.d", h->run_dir))
		return snprintf(why, len, "the module block path is too long"), -1;
	/*
	 * A new file in a directory that may not exist yet. The host's attribute writer only writes
	 * existing attributes, so this is a plain file write, on the live host and on a fixture alike.
	 */
	if (gs_mkdir_p(dir, 0755))
		return snprintf(why, len, "cannot create %.200s: %s", dir, strerror(errno)), -1;
	if ((r = gs_write_file_atomic(p, content, strlen(content), 0644)))
		return snprintf(why, len, "writing %.200s failed: %s", p, strerror(-r)), -1;
	return 0;
}

/*
 * The live value of one parameter of an NVIDIA display module; 0 when read, -1 otherwise.
 */
static int display_param(const struct gs_host *h, const char *module, const char *name, char *out, size_t n)
{
	char p[GS_PATH_MAX];

	out[0] = '\0';
	if (gs_pathf(p, sizeof(p), "%s/module/%s/parameters/%s", h->sys, module, name))
		return -1;
	return gs_read_attr(p, out, n);
}

/* 1 when nvidia_drm carries modeset, fbdev and exactly this gpu_allow; what was read goes to pm, pb and pa. */
static int drm_configured(const struct gs_host *h, const char *allow, char pm[16], char pb[16], char pa[256])
{
	int unread = display_param(h, "nvidia_drm", "modeset", pm, 16) | display_param(h, "nvidia_drm", "fbdev", pb, 16) |
		     display_param(h, "nvidia_drm", "gpu_allow", pa, 256);

	return !unread && gs_param_bool(pm) && gs_param_bool(pb) && !strcmp(pa, allow);
}

/* 1 when nvidia_modeset carries exactly this gpu_allow; what was read goes to pa. */
static int modeset_configured(const struct gs_host *h, const char *allow, char pa[256])
{
	return !display_param(h, "nvidia_modeset", "gpu_allow", pa, 256) && !strcmp(pa, allow);
}

/*
 * nvidia_modeset with gpu_allow=allow (gopt): kept when it already carries it, else loaded, or
 * reloaded together with nvidia_drm (which holds it) while no VF exists. Every NVKMS client, X
 * included, opens a GPU through nvidia_modeset, so only the display-selected cards are reachable.
 * 0, or nonzero with why.
 */
static int modeset_load(const struct gs_host *h, const char *allow, const char *gopt, char *why, size_t len)
{
	const char *opts[] = { gopt };
	char pa[256] = "";
	int r;

	if (gs_module_loaded(h, "nvidia_modeset")) {
		char which[256] = "";

		if (modeset_configured(h, allow, pa)) {
			printf("nvidia_modeset is loaded with gpu_allow=%s\n", allow);
			return 0;
		}
		if (gs_any_vfs(h, which, sizeof(which)) != 0)
			return snprintf(why, len,
					"nvidia_modeset is loaded with gpu_allow=%s, not gpu_allow=%s, and %s; it is not unloaded while VFs exist, so reboot the machine",
					pa, allow, which[0] ? which : "a VF state cannot be read"), -1;
		if ((r = gs_module_unload(h, "nvidia_drm", why, len)) || (r = gs_module_unload(h, "nvidia_modeset", why, len)))
			return r;
	}
	if ((r = gs_module_load(h, 0, "nvidia_modeset", opts, 1, why, len)))
		return r;
	if (!modeset_configured(h, allow, pa))
		return snprintf(why, len, "nvidia_modeset is loaded with gpu_allow=%s, not gpu_allow=%s; the display stack is not loaded",
				pa, allow), -1;
	return 0;
}

/*
 * The display stack for the display-selected cards: nvidia_modeset with gpu_allow naming only
 * those cards, then nvidia_drm with modeset=1 fbdev=1 and the same gpu_allow. 0 or -1 with why.
 */
static int display_load(const struct gs_host *h, const struct gs_config *cfg, const struct gs_vgpu_card *cards,
			unsigned int n, char *why, size_t len)
{
	char allow[256], gopt[300], drm_devs[16] = "";
	int r;

	/*
	 * An empty gpu_allow means every GPU to the module, which would put KMS on a card that is
	 * serving VFs. Never reach modprobe with it: with no card that has KMS there is
	 * no display stack to load.
	 */
	display_allowlist(h, cfg, cards, n, allow, sizeof(allow));
	if (!allow[0])
		return 0;
	printf("display allowlist gpu_allow=%s\n", allow);
	snprintf(gopt, sizeof(gopt), "gpu_allow=%s", allow);
	if ((r = modeset_load(h, allow, gopt, why, len)))
		return r;
	{
		const char *opts[] = { "modeset=1", "fbdev=1", gopt };
		char pm[16] = "", pb[16] = "", pa[256] = "";
		int loaded = gs_module_loaded(h, "nvidia_drm");
		int correct = loaded && drm_configured(h, allow, pm, pb, pa);

		/*
		 * udev autoloads nvidia_drm without parameters as soon as the PF is back on the bus, so a
		 * plain "already loaded" would accept modeset=N and lose the console. A stack that
		 * already carries the right options is kept; anything else is reloaded only while no VF
		 * exists, because unloading the display stack under a live vGPU is not allowed.
		 */
		if (correct) {
			printf("nvidia_drm is loaded with modeset=1 fbdev=1 gpu_allow=%s\n", allow);
		} else {
			if (loaded) {
				char which[256] = "";

				if (gs_any_vfs(h, which, sizeof(which)) != 0) {
					snprintf(why, len,
						 "nvidia_drm is loaded with modeset=%s fbdev=%s gpu_allow=%s, not modeset=1 fbdev=1 gpu_allow=%s, and %s; it is not unloaded while VFs exist, so %s",
						 pm, pb, pa, allow, which[0] ? which : "a VF state cannot be read", "reboot the machine");
					return -1;
				}
				if ((r = gs_module_unload(h, "nvidia_drm", why, len)))
					return r;
			}
			for (unsigned int attempt = 0;; attempt++) {
				if ((r = gs_module_load(h, 1, "nvidia_drm", opts, 3, why, len)))
					return r;
				if (drm_configured(h, allow, pm, pb, pa))
					break;
				if (attempt == 1 || gs_any_vfs(h, NULL, 0) != 0) {
					snprintf(why, len,
						 "nvidia_drm is loaded without modeset=1, fbdev=1 and gpu_allow=%s (a plain autoload); the console cannot come back",
						 allow);
					return -1;
				}
				printf("nvidia_drm loaded without its options (udev autoload); reloading it\n");
				if ((r = gs_module_unload(h, "nvidia_drm", why, len)))
					return r;
			}
		}
	}
	/* The expected DRM devices: at least one card of a display-selected PF. */
	{
		char p[GS_PATH_MAX];
		struct dirent *de;
		DIR *d;

		if (gs_pathf(p, sizeof(p), "%s/class/drm", h->sys) || !(d = opendir(p))) {
			snprintf(why, len, "cannot list %s/class/drm after loading nvidia_drm", h->sys);
			return -1;
		}
		while ((de = readdir(d))) {
			struct gs_addr a;

			if (strncmp(de->d_name, "card", 4) != 0 || !isdigit((unsigned char)de->d_name[4]))
				continue;
			if (gs_class_device_bdf(h->sys, "drm", de->d_name, &a) == 0) {
				for (unsigned int i = 0; i < n; i++) {
					struct gs_card c;

					gs_card_inspect(h->sys, &cards[i].pf, &c);
					if (gs_display_console(cfg, &c) && strcmp(cards[i].pf.str, a.str) == 0 && !drm_devs[0])
						gs_copy(drm_devs, sizeof(drm_devs), de->d_name);
				}
			}
		}
		closedir(d);
		if (!drm_devs[0]) {
			snprintf(why, len, "nvidia_drm loaded but registered no DRM device for a display-selected GPU; check that the gpu_allow value names its GPU ID (`dmesg | grep nvidia-drm`)");
			return -1;
		}
		printf("nvidia_drm: %s registered\n", drm_devs);
	}
	return 0;
}

/* NVIDIA's driver loaded with NVreg_EnableGpuFirmware=0 (GSP off): 0, or -1 with why. */
static int check_gsp_off(const char *procroot, char *why, size_t len)
{
	char p[GS_PATH_MAX], *data, *line, *save = NULL;
	const char *v;
	size_t dlen;
	int r = -1;

	if (gs_pathf(p, sizeof(p), "%s/driver/nvidia/params", procroot) || gs_read_whole(p, &data, &dlen, 1 << 20))
		return snprintf(why, len, "%.300s is unreadable: NVIDIA's driver is not loaded", p), -1;
	snprintf(why, len, "%.300s has no EnableGpuFirmware line; Ampere, Ada and Blackwell need NVreg_EnableGpuFirmware=0", p);
	for (line = strtok_r(data, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
		if (strncmp(line, "EnableGpuFirmware:", 18) != 0)
			continue;
		for (v = line + 18; *v == ' ' || *v == '\t'; v++)
			;
		if (strcmp(v, "0") == 0)
			r = 0;
		else
			snprintf(why, len, "NVIDIA's driver is loaded with EnableGpuFirmware: %.32s; Ampere, Ada and Blackwell need NVreg_EnableGpuFirmware=0 (GSP off, CPU-RM)",
				 v);
		break;
	}
	free(data);
	return r;
}

/*
 * The plugin nvidia-vgpu-mgr loads must be the patched plugin copy the build record names (gs_plugin_verdict()): 0, or -1
 * with why. The path is documented as a link to the versioned copy, so it is hashed through the link.
 */
static int check_plugin(const char *record, const char *path, char *why, size_t len)
{
	char sha[65], real[GS_PATH_MAX];
	int r = gs_sha256_file_resolved(path, sha, real);

	if (r)
		return snprintf(why, len, "cannot read the vGPU plugin %.300s (from NVIDIA's host package): %s", path,
				strerror(-r)), -1;
	if (gs_plugin_verdict(record, path, real, sha, why, len))
		return -1;
	printf("vGPU plugin %s -> %s: %s\n", path, real, gs_plugin_kind());
	return 0;
}

/*
 * 1 with the first process that holds one of NVIDIA's device nodes in line; 0 none. gpu 0: the UVM
 * node, which a CUDA client holds. gpu 1: a GPU node, /dev/nvidia0 and up. /dev/nvidiactl is not
 * counted, because NVIDIA's own daemons keep it open without holding a GPU.
 */
static int node_holder(const struct gs_host *h, int gpu, char *line, size_t len)
{
	char p[GS_PATH_MAX];
	struct dirent *de;
	DIR *d;

	line[0] = '\0';
	if (gs_pathf(p, sizeof(p), "%s", h->proc) || !(d = opendir(p)))
		return 0;
	while ((de = readdir(d))) {
		char fdp[GS_PATH_MAX], fdlink[GS_PATH_MAX];
		struct dirent *fde;
		DIR *fd;

		if (de->d_name[0] < '0' || de->d_name[0] > '9')
			continue;
		if (gs_pathf(fdp, sizeof(fdp), "%s/%s/fd", h->proc, de->d_name) || !(fd = opendir(fdp)))
			continue;
		while ((fde = readdir(fd))) {
			ssize_t m = readlinkat(dirfd(fd), fde->d_name, fdlink, sizeof(fdlink) - 1);

			if (m <= 0)
				continue;
			fdlink[m] = '\0';
			if (gpu ? strncmp(fdlink, "/dev/nvidia", 11) == 0 && isdigit((unsigned char)fdlink[11]) :
				  strncmp(fdlink, "/dev/nvidia-uvm", 15) == 0) {
				snprintf(line, len, "process %.16s holds %.120s", de->d_name, fdlink);
				closedir(fd);
				closedir(d);
				return 1;
			}
		}
		closedir(fd);
	}
	closedir(d);
	return 0;
}

/* 1 with the first process holding an NVIDIA UVM node in line; 0 none. */
static int cuda_client(const struct gs_host *h, char *line, size_t len)
{
	return node_holder(h, 0, line, len);
}

/* ---- daemons -------------------------------------------------------------- */

/* systemctl restart unit; 0 or -1 with why (a vgpud oneshot may be inactive after a success). */
static int daemon_restart(const struct gs_host *h, const char *unit, int *uncertain, char *why, size_t len)
{
	const char *argv[] = { "systemctl", "restart", unit, NULL };
	int r;

	printf("systemctl restart %s\n", unit);
	r = gs_host_run(h, argv, GS_MODULE_DEADLINE_MS);
	if (r == -ETIMEDOUT) {
		*uncertain = 1;
		return snprintf(why, len, "systemctl restart %s did not finish within %u ms; whether it restarted is unknown",
				unit, GS_MODULE_DEADLINE_MS), -1;
	}
	if (r)
		return snprintf(why, len, "systemctl restart %s exited with %d (`journalctl -u %s -b` says why)", unit, r,
				unit), -1;
	return 0;
}

/* systemctl restart unit, then up to wait ms for is-active --quiet: 0 or -1 with why. */
static int daemon_start(const struct gs_host *h, const char *unit, unsigned int wait, int *uncertain, char *why,
			size_t len)
{
	const char *active[] = { "systemctl", "is-active", "--quiet", unit, NULL };
	int r;

	if ((r = daemon_restart(h, unit, uncertain, why, len)))
		return r;
	gs_notify_extend(wait + GS_CAPTURE_TIMEOUT_MS);
	unsigned long long t0 = mono_ms();
	for (unsigned int t = 0;; t = POLL_ELAPSED(t0)) {
		if (gs_host_run(h, active, GS_CAPTURE_TIMEOUT_MS) == 0)
			return 0;
		if (t >= wait)
			return snprintf(why, len, "%s is not active %u ms after its restart (`journalctl -u %s -b` says why)",
					unit, wait, unit), -1;
		gs_sleep_ms(POLL_MS);
	}
}

/*
 * The hexadecimal byte count of <tag> (with its "<" and ">") inside <vgpuType id="type"> of vgpuConfig.xml text, in MiB; 0 when absent,
 * unreadable or not above min_mib MiB.
 */
static unsigned long long vgpu_type_mib(const char *xml, unsigned int type, const char *tag, unsigned long long min_mib)
{
	const char *p = xml, *end, *size;
	unsigned long long v;
	char open[40], *e;
	size_t n;

	n = (size_t)snprintf(open, sizeof(open), "<vgpuType id=\"%u\"", type);
	while ((p = strstr(p, open)) && p[n] != ' ' && p[n] != '>')
		p += n;
	if (!p || !(end = strstr(p, "</vgpuType>")) || !(size = strstr(p, tag)) || size > end)
		return 0;
	size += strlen(tag);
	if (size[0] != '0' || (size[1] != 'x' && size[1] != 'X'))
		return 0;
	errno = 0;
	v = strtoull(size, &e, 16);
	if (errno || e == size + 2 || *e != '<' || (v >> 20) <= min_mib)
		return 0;
	return v >> 20;
}

unsigned long long gs_vgpu_profile_mib(const char *xml, unsigned int type)
{
	return vgpu_type_mib(xml, type, "<profileSize>", 32);
}

unsigned long long gs_vgpu_framebuffer_mib(const char *xml, unsigned int type)
{
	return vgpu_type_mib(xml, type, "<framebuffer>", 32);
}

unsigned long long gs_vgpu_reservation_mib(const char *xml, unsigned int type)
{
	return vgpu_type_mib(xml, type, "<fbReservation>", 0);
}

unsigned long long gs_vgpu_gsp_heap_mib(const char *xml, unsigned int type)
{
	return vgpu_type_mib(xml, type, "<gspHeapSize>", 0);
}

int gs_vgpu_type_name(const char *xml, unsigned int type, char *buf, size_t len)
{
	const char *p = xml, *close, *nm, *q;
	char tag[40];
	size_t n;

	n = (size_t)snprintf(tag, sizeof(tag), "<vgpuType id=\"%u\"", type);
	while ((p = strstr(p, tag)) && p[n] != ' ' && p[n] != '>')
		p += n;
	if (!p || !(close = strchr(p, '>')) || !(nm = strstr(p, " name=\"")) || nm > close)
		return -1;
	nm += strlen(" name=\"");
	if (!(q = memchr(nm, '"', (size_t)(close - nm))) || (size_t)(q - nm) >= len)
		return -1;
	memcpy(buf, nm, (size_t)(q - nm));
	buf[q - nm] = '\0';
	return 0;
}

/*
 * Host CUDA, last: nvidia_uvm is loaded after every VF is configured, with NVIDIA's own defaults.
 * A process holding /dev/nvidia-uvm (nvidia-smi, nvtop, a CUDA job) is no reason to stop: an open
 * node keeps the module loaded, so this step then has nothing to load. 0, or the exit code;
 * *uncertain is set when a load timed out.
 */
static int host_cuda_load(const struct gs_host *h, const struct gs_config *cfg, int *changed, int *uncertain)
{
	char why[1024];
	int r;

	if (cfg->host_cuda && !gs_module_loaded(h, "nvidia_uvm")) {
		if ((r = gs_module_load(h, 0, "nvidia_uvm", NULL, 0, why, sizeof(why)))) {
			if (r == -ETIMEDOUT)
				*uncertain = 1;
			fprintf(stderr, "geforce-sriov: %s; the VFs and the core stay as they are\n", why);
			return *uncertain ? GS_EXIT_COLD_CYCLE : GS_EXIT_FAIL;
		}
		*changed = 1;
	}
	return 0;
}

/*
 * The device nodes of the modules that are loaded. No udev rule makes them: NVIDIA's programs run
 * nvidia-modprobe on their first use, and the kernel modules that activation loads do not. A host
 * where no such program has run since the boot has the modules without all of their nodes, and a
 * container that is given a node starts after this unit and fails on the one that is missing. So
 * activation runs NVIDIA's own nvidia-modprobe for exactly the nodes that are missing; every module
 * it names is loaded already, so it loads nothing. This never fails an activation: a node that
 * still does not exist is a warning with the commands.
 */
static void device_nodes(const struct gs_host *h)
{
	struct gs_dev_nodes n, after;
	char list[GS_DEV_NODES_MAX * 50], how[256] = "";
	int r;

	gs_dev_nodes_scan(h, &n);
	if (!n.nmissing)
		return;
	for (unsigned int i = 0; i < 2; i++) {
		const char *cmd = i ? n.uvm : n.core;

		if (!cmd[0])
			continue;
		printf("%s\n", cmd);
		r = gs_host_run(h, i ? n.uvm_argv : n.core_argv, GS_MODULE_DEADLINE_MS);
		if (r == -ENOENT)
			snprintf(how, sizeof(how), "nvidia-modprobe, the program of NVIDIA's host driver package that creates them, was not found.");
		else if (r == -ETIMEDOUT)
			snprintf(how, sizeof(how), "`%.120s` did not finish within %u ms.", cmd, GS_MODULE_DEADLINE_MS);
		else if (r)
			snprintf(how, sizeof(how), "`%.120s` exited with %d.", cmd, r);
	}
	gs_dev_nodes_scan(h, &after);
	if (!after.nmissing)
		return;
	gs_dev_nodes_list(&after, list, sizeof(list));
	fprintf(stderr, "geforce-sriov: warning: these device nodes of NVIDIA's loaded modules do not exist: %s.\n"
		"The GPUs and their VFs are not affected. A container or a program that is given one of these nodes does\n"
		"not start. %s%sTo create them, run as root:\n", list, how, how[0] ? " " : "");
	if (after.core[0])
		fprintf(stderr, "  %s\n", after.core);
	if (after.uvm[0])
		fprintf(stderr, "  %s\n", after.uvm);
}

/* ---- the activation transaction ------------------------------------------ */

struct act_card {
	struct gs_vgpu_card v;
	struct gs_card c;
	struct woken woke;
	int display;
	int fb_release; /* the boot GPU is removed and rescanned: its firmware framebuffer is released first, whatever the display setting */
	int needs_removal;
	int needs_enable;
	int removed; /* a remove/rescan was attempted */
	unsigned int vfs; /* the VF count this card gets: lpvfs (hidden capabilities), bwvfs (Blackwell raise), else gs_effective_vfs() */
};

/* The helpers take a plain vgpu_card array; act_card is larger, so the array is copied out
 * instead of casting it (a cast would stride by the wrong size from the second card on). */
static void collect_vcards(const struct act_card *cards, unsigned int n, struct gs_vgpu_card *out)
{
	for (unsigned int i = 0; i < n; i++)
		out[i] = cards[i].v;
}

/* One card's read-only preflight: classification, removal plan, resource fit. 0 or GS_EXIT_REFUSED. */
static int preflight_card(const struct gs_host *h, const struct gs_config *cfg, unsigned int lpvfs,
			  unsigned int bwvfs, struct act_card *a, char *why, size_t len)
{
	struct gs_addr unbind[GS_PLAN_MAX_UNBIND];
	struct gs_resource_fit fit;
	unsigned int nunbind = 0;
	char drv[64];
	int r;

	gs_card_inspect(h->sys, &a->v.pf, &a->c);
	a->display = gs_display_console(cfg, &a->c);
	if (!a->c.present)
		return snprintf(why, len, "%s is missing", a->v.pf.str), GS_EXIT_REFUSED;
	if (!a->c.entry)
		return snprintf(why, len, "%s (%04x:%04x) is not in the device table", a->v.pf.str, a->c.vendor,
				a->c.device), GS_EXIT_REFUSED;
	/*
	 * A card that hides its capabilities shows what the livepatch gives it, the count the module is loaded with for this PF
	 * (lpvfs); the table's TotalVFs is the hardware value before it does. A Blackwell card the livepatch raises shows its raise
	 * count (bwvfs). Any other card is capped by what it reads.
	 */
	if (gs_generation_hidden_caps(a->c.entry->generation))
		a->vfs = lpvfs;
	else if (bwvfs)
		a->vfs = bwvfs;
	else
		a->vfs = gs_effective_vfs(a->c.entry, cfg, a->v.pf.str,
					  a->c.has_sriov && a->c.totalvfs ? a->c.totalvfs : a->c.entry->totalvfs);
	a->v.vfs = a->vfs;
	if (!gs_generation_hidden_caps(a->c.entry->generation) && (!a->c.has_sriov || a->c.totalvfs < 1))
		return snprintf(why, len, "%s: this card shows no SR-IOV capability. Run `sudo geforce-sriov report` for the full report.",
				a->v.pf.str), GS_EXIT_REFUSED;
	if (a->c.driver[0] && strcmp(a->c.driver, "nvidia") != 0) {
		if (strcmp(a->c.driver, "pci-pf-stub") == 0)
			return snprintf(why, len, "%s is bound to pci-pf-stub: an earlier sriov-manage stopped mid-way. Its driver_override may still name pci-pf-stub; clear it with `echo > /sys/bus/pci/devices/%s/driver_override`, power the machine off and on (not a reboot), then run: sudo geforce-sriov activate",
					a->v.pf.str, a->v.pf.str), GS_EXIT_REFUSED;
		return snprintf(why, len, "%s is bound to %s, not nvidia", a->v.pf.str, a->c.driver), GS_EXIT_REFUSED;
	}
	if (gs_read_dev_attr(h->sys, a->v.pf.str, "driver_override", drv, sizeof(drv)) == 0 && drv[0] &&
	    strcmp(drv, "(null)") != 0 && strcmp(drv, "nvidia") != 0)
		return snprintf(why, len, "%s has driver_override=%s, so NVIDIA's driver would not bind it again after the rescan. Clear it first:\n`echo > /sys/bus/pci/devices/%s/driver_override`",
				a->v.pf.str, drv, a->v.pf.str), GS_EXIT_REFUSED;
	if (a->c.has_sriov && a->c.numvfs > 0 && (a->c.numvfs > a->c.totalvfs || a->c.numvfs > a->vfs)) {
		if (a->c.boot_vga == 1 && a->display)
			return snprintf(why, len, "%s has %u VFs of %u, more than the configured %u, and the host console uses this GPU, so its VFs cannot be turned off while the host runs. The new count needs a reboot; the boot activation applies it",
					a->v.pf.str, a->c.numvfs, a->c.totalvfs, a->vfs), GS_EXIT_REFUSED;
		return snprintf(why, len, "%s has %u VFs of %u, more than the configured %u. To apply the new count: %s",
				a->v.pf.str, a->c.numvfs, a->c.totalvfs, a->vfs,
				"reboot the machine; the boot activation applies it (`sriov-manage -d` fails while the client modules nvidia_drm, nvidia_modeset or nvidia_uvm are loaded)"), GS_EXIT_REFUSED;
	}
	if (a->c.has_sriov && gs_generation_hidden_caps(a->c.entry->generation) && (r = gs_check_presented(&a->c, a->vfs, why, len)))
		return GS_EXIT_REFUSED;
	if (a->c.vf_bars_assigned < 0)
		return snprintf(why, len, "%s: its VF BAR state is unreadable, so neither a removal nor an enable can be judged",
				a->v.pf.str), GS_EXIT_REFUSED;
	if (a->c.bar0_assigned == 0)
		return snprintf(why, len, "%s: BAR0 is not assigned, so the card is unusable this boot; %s", a->v.pf.str,
				BAR_REMEDY), GS_EXIT_REFUSED;
	/* A raised count is seen by the kernel only after the card is removed and rescanned with the livepatch in place. */
	a->needs_removal = !a->c.has_sriov || a->c.vf_bars_assigned == 0 || (bwvfs && a->c.totalvfs < bwvfs);
	/*
	 * A rescan can move the BARs, and efifb or simpledrm would then write to the old address (docs/host.md). With the display on, the
	 * console handoff releases it; with the display off it is released all the same, and nothing takes the screen over.
	 */
	a->fb_release = a->c.boot_vga == 1 && a->needs_removal;
	if (a->needs_removal) {
		if (a->c.numvfs > 0)
			return snprintf(why, len, "%s: %u virtual functions are active; activation never disables VFs. To apply a changed VF count: %s",
					a->v.pf.str, a->c.numvfs, "stop the VMs of the card, then reboot the machine"), GS_EXIT_REFUSED;
		if (removal_plan(&a->c, unbind, &nunbind, why, len))
			return GS_EXIT_REFUSED;
		if (gs_resource_fit_assess(h, &a->c, a->vfs, &fit))
			return snprintf(why, len, "%s: the resource assessment failed", a->v.pf.str), GS_EXIT_REFUSED;
		/* The raised count was chosen because it fit, or because the window step grows the window: anything else now means the host changed, and the removal is not risked. */
		if (bwvfs && fit.state != GS_RESOURCE_FIT_OK && !gs_window_rescan_grows(&a->c, &fit)) {
			size_t n = snprintf(why, len, "%s: the %u VFs the livepatch presents do not fit the address space above the card any more: source=%s prefetch need=%llu (the card's own BARs %llu) window=%llu",
					    a->v.pf.str, bwvfs, fit.source ? fit.source : "unknown", fit.prefetch_need, fit.prefetch_own,
					    fit.prefetch_window);

			if (n < len)
				window_advice(h, &a->c, bwvfs, why + n, len - n);
			return GS_EXIT_REFUSED;
		}
		if (fit.state == GS_RESOURCE_FIT_INSUFFICIENT) {
			size_t n = snprintf(why, len, "%s: the VF need does not fit: source=%s count=%u nonprefetch need=%llu window=%llu, prefetch need=%llu window=%llu",
					    a->v.pf.str, fit.source ? fit.source : "unknown", fit.vfs, fit.nonprefetch_need,
					    fit.nonprefetch_window, fit.prefetch_need, fit.prefetch_window);

			if (n < len)
				window_advice(h, &a->c, fit.vfs, why + n, len - n);
			return GS_EXIT_REFUSED;
		}
		if (fit.state == GS_RESOURCE_FIT_UNKNOWN && !fit.room_unknown && !fit.sizes_unknown)
			return snprintf(why, len, "%s: the resource need cannot be assessed before the removal: %s", a->v.pf.str,
					fit.source ? fit.source : "unknown"), GS_EXIT_REFUSED;
		if (gs_window_rescan_grows(&a->c, &fit))
			printf("%s: the prefetchable window above the card holds %llu MiB and %u VFs need %llu MiB: the window step wakes %s and rescans the card's emptied bus once, which grows it; it is judged after the rescan\n",
			       a->v.pf.str, fit.prefetch_window >> 20, fit.vfs, (fit.prefetch_need + (1ull << 20) - 1) >> 20, a->c.bridge.str);
		else if (fit.state == GS_RESOURCE_FIT_UNKNOWN)
			printf("%s: warning: %s; proceeding without a resource check\n", a->v.pf.str,
			       fit.source ? fit.source : "no VF BAR size entry for this card");
		printf("%s: VF resources source=%s count=%u nonprefetch need=%llu window=%llu prefetch need=%llu window=%llu\n",
		       a->v.pf.str, fit.source ? fit.source : "unknown", fit.vfs, fit.nonprefetch_need,
		       fit.nonprefetch_window, fit.prefetch_need, fit.prefetch_window);
	} else {
		a->needs_enable = a->c.numvfs == 0;
		if (!a->needs_enable) {
			if (vfs_ready(h, &a->v, &a->c, why, len)) {
				/* Existing VFs that another driver holds: the fix line (the VFs a run has just created are not judged this way). */
				for (unsigned int j = 0; j < a->v.nvf; j++) {
					char vdrv[64], fix[1024];
					size_t n = strlen(why);

					gs_dev_driver(h->sys, a->v.vf[j].str, vdrv, sizeof(vdrv));
					if (gs_vf_driver_fix(a->v.vf[j].str, vdrv, fix, sizeof(fix))) {
						snprintf(why + n, len - n, ". %s", fix);
						break;
					}
				}
				return GS_EXIT_REFUSED;
			}
			a->v.nvf = a->c.numvfs;
		}
	}
	return 0;
}

/* 1 when the display plan lists a process holding an NVIDIA/DRM/fb node. */
static int plan_process_client(const struct gs_display_plan *plan)
{
	return strstr(plan->reason, "process ") != NULL;
}

/* The commands that bring the GPUs up after the user frees the display by hand. */
static void print_display_commands(const struct gs_display_plan *plan)
{
	fprintf(stderr, "save your work, then run:\n  sudo systemctl stop %s\n  sudo geforce-sriov activate\n  sudo systemctl start %s\n",
		plan->manager_unit, plan->manager_unit);
}

/*
 * How far a selected card already is: 0 when it still needs a removal, an enable or the daemons;
 * 1 when its VFs are enabled and NVIDIA's daemons have registered them (each has
 * nvidia/creatable_vgpu_types), also when a VF carries another vGPU type than the one it is about to
 * get (finish_card sets that VF to 0 first, and finish_existing refuses while a running VM holds it);
 * 2 when every VF a VM names also has its type, and every VF that can get one is powered on and active, as `check` requires.
 */
static int vcard_progress(const struct gs_host *h, const struct gs_config *cfg, const struct gs_vgpu_card *v)
{
	char p[GS_PATH_MAX], cur[32], want[16], ctl[32], st[32], unread[GS_PATH_MAX];
	unsigned int usable = gs_vgpu_card_usable(v, v->nvf);
	int ready = 1, named[GS_VFS_MAX];

	if (!v->nvf)
		return 0;
	vfs_named(h, cfg, v, named, unread, sizeof(unread));
	for (unsigned int j = 0; j < v->nvf; j++) {
		const char *vf = v->vf[j].str;

		snprintf(want, sizeof(want), "%u", j < usable ? v->vf_type[j] : 0u);
		if (gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/nvidia/creatable_vgpu_types", h->sys, vf) || !gs_exists(p) ||
		    gs_read_dev_attr(h->sys, vf, "nvidia/current_vgpu_type", cur, sizeof(cur)))
			return 0;
		if (j >= usable) {
			if (named[j] && strcmp(cur, "0") != 0)
				ready = 0;
			continue;
		}
		if ((named[j] && strcmp(cur, want) != 0) || gs_read_dev_attr(h->sys, vf, "power/control", ctl, sizeof(ctl)) ||
		    strcmp(ctl, "on") != 0 || gs_read_dev_attr(h->sys, vf, "power/runtime_status", st, sizeof(st)) ||
		    strcmp(st, "active") != 0)
			ready = 0;
	}
	return ready ? 2 : 1;
}

static int card_progress(const struct gs_host *h, const struct gs_config *cfg, const struct act_card *a)
{
	if (a->needs_removal || a->needs_enable)
		return 0;
	return vcard_progress(h, cfg, &a->v);
}

/* 1 when an earlier run left its activating record (or its path cannot be made): only the full path is known to finish such a card. */
static int activating_left(const struct gs_host *h)
{
	char p[GS_PATH_MAX];

	return gs_pathf(p, sizeof(p), "%s/" GS_ACTIVATING_NAME, h->run_dir) || gs_exists(p);
}

/* gs_activate_settled(); no_load: also gs_activate_in_place()'s test that every module the short path would load is loaded as planned. */
static int short_path(const struct gs_host *h, const struct gs_config *cfg, int no_load)
{
	struct gs_activate_opts none;
	struct gs_vgpu_card *vc;
	struct gs_card c;
	char why[1024];
	unsigned int n = 0, i;
	int settled;

	if (activating_left(h) || !(vc = calloc(GS_CFG_MAX_BDFS, sizeof(*vc))))
		return 0;
	memset(&none, 0, sizeof(none));
	settled = !gs_select_cards(h->sys, cfg, &none, vc, &n) && !gs_vgpu_cards_plan(h, cfg, &none, vc, n, 0, why, sizeof(why));
	for (i = 0; settled && i < n; i++) {
		gs_card_inspect(h->sys, &vc[i].pf, &c);
		/* What act_preflight judges: no removal and no enable left (vfs_ready, as preflight_card), then card_progress. */
		settled = c.present && c.has_sriov && c.vf_bars_assigned > 0 && !vfs_ready(h, &vc[i], &c, why, sizeof(why)) &&
			  vcard_progress(h, cfg, &vc[i]) > 0;
	}
	if (settled && no_load) {
		/* The display stack and nvidia_uvm as finish_existing() judges them, and the livepatch as act_preflight does. */
		char allow[256], pm[16], pb[16], pa[256];
		struct gs_livepatch_plan lp;
		struct gs_module_state m;
		struct gs_build bb;

		display_allowlist(h, cfg, vc, n, allow, sizeof(allow));
		gs_livepatch_plan(h->sys, cfg, gs_build_judged(h->build, 0, &bb), &lp);
		gs_read_module_state(h->sys, &m);
		settled = (!allow[0] || (gs_module_loaded(h, "nvidia_drm") && drm_configured(h, allow, pm, pb, pa) && modeset_configured(h, allow, pa))) &&
			  (!cfg->host_cuda || gs_module_loaded(h, "nvidia_uvm")) &&
			  (!lp.needed || (m.lp_present && !lp_differs(&m, sw_yn(cfg->ari), sw_yn(cfg->msix), &lp)));
	}
	free(vc);
	return settled;
}

int gs_activate_settled(const struct gs_host *h, const struct gs_config *cfg)
{
	return short_path(h, cfg, 0);
}

int gs_activate_in_place(const struct gs_host *h, const struct gs_config *cfg)
{
	return short_path(h, cfg, 1);
}

/*
 * A Proxmox card that is not a keeper card (gs_frl_keeper()) follows NVIDIA's default: a VF has a type only while a VM uses it, as
 * Proxmox sets it at the start and clears it at the stop. A type on a VF that no running VM holds, that Proxmox has not reserved for a
 * starting VM, and that no libvirt domain or QEMU process names (vfs_named()) is left by the cap keeper of an earlier config (or by
 * hand): it goes back to 0 here, so that the card's memory is free and a scheduler change applies now (gs_sched_apply_now()). A VF a
 * running VM holds keeps its type (Proxmox clears it at the stop); nothing is written when the VM files cannot be read, which is
 * said. 0, GS_EXIT_FAIL, or GS_EXIT_COLD_CYCLE after a write that did not finish.
 */
static int release_unkept_types(const struct gs_host *h, const struct gs_config *cfg, const struct gs_activate_opts *o,
				const struct gs_vgpu_card *vc, unsigned int n, unsigned int *released)
{
	static struct gs_vf_user users[GS_MAX_PFS * GS_VFS_MAX];
	char cur[32], bad[GS_PATH_MAX], unread[GS_PATH_MAX];
	int nu = -1, named[GS_VFS_MAX], r;

	if (!gs_proxmox_host(h->root))
		return 0;
	for (unsigned int i = 0; i < n; i++) {
		const struct gs_vgpu_card *k = &vc[i];

		if (gs_frl_keeper(cfg, k->pf.str) || vfs_named(h, cfg, k, named, unread, sizeof(unread)))
			continue;
		for (unsigned int j = 0; j < k->nvf && j < GS_VFS_MAX; j++) {
			const struct gs_addr *vf = &k->vf[j];
			const char *vm = NULL;

			if (named[j] || gs_read_dev_attr(h->sys, vf->str, "nvidia/current_vgpu_type", cur, sizeof(cur)) || strcmp(cur, "0") == 0 ||
			    pve_reserved(h, vf->str))
				continue;
			if (nu < 0)
				nu = gs_vf_users(h->root, users, GS_MAX_PFS * GS_VFS_MAX, bad, sizeof(bad));
			if (bad[0]) {
				printf("%s: keeps vGPU type %s: %.150s is unreadable, so it is not known whether a VM uses it. NVIDIA's default leaves "
				       "a free VF without a type; stop the VMs, then run: sudo geforce-sriov activate\n", vf->str, cur, bad);
				continue;
			}
			for (int u = 0; u < nu; u++)
				if (users[u].holds && users[u].running && strcmp(users[u].vf, vf->str) == 0)
					vm = users[u].vmid;
			if (vm)
				continue;
			if (o->dry_run) {
				(*released)++;
				printf("  %s: echo 0 > nvidia/current_vgpu_type (it has type %s, no running VM holds it, and %s has no frame-rate cap "
				       "of its own, so NVIDIA's default leaves it without a type)\n", vf->str, cur, k->pf.str);
				continue;
			}
			(*released)++;
			if ((r = gs_vf_type_zero(h, &k->pf, vf, cur)))
				return r;
		}
	}
	return 0;
}

/*
 * A VF whose cap was removed goes back to NVIDIA's default for its type by a retype: a type write clears the VF's vgpu_params, and
 * what remains is the type's own frlConfig, so no value is named here. The VF's type is written to 0, then back; the VF is idle
 * (frl_apply_card checked), and its power state is set again as after any type write. 0, GS_EXIT_FAIL, or GS_EXIT_COLD_CYCLE.
 */
static int retype_vf(const struct gs_host *h, const struct gs_addr *pf, const struct gs_addr *vf, unsigned int type)
{
	char had[16];
	int r;

	snprintf(had, sizeof(had), "%u", type);
	if ((r = gs_vf_type_zero(h, pf, vf, had)))
		return r;
	if ((r = set_type_vf(h, vf, type, RETYPE_WAIT_MS)))
		return r;
	return power_on_vf(h, vf);
}

/*
 * A VF that already has its type keeps the cap it was given: a changed frame_rate_cap.<address> is written here, on every VF of the card
 * that reads another value. A cap that was removed (unset, or `default`, NVIDIA's) retypes a VF that still reads a cap of ours (retype_vf,
 * gs_frl_written); a VF that reads none keeps the default already. The attribute is not writable while a VM holds the
 * VF, so such a VF is named and left, and activate runs again after the VM stops. A VF with no readable value (no type yet) is for
 * finish_card. Returns 0, or GS_EXIT_COLD_CYCLE after a write that did not finish; *changed counts the VFs written (or, in a dry run,
 * that would be) and *held the VFs a running VM holds.
 */
static int frl_apply_card(const struct gs_host *h, const struct gs_config *cfg, const struct gs_activate_opts *o, const struct gs_vgpu_card *k,
			  unsigned int *changed, unsigned int *held)
{
	static struct gs_vf_user users[GS_MAX_PFS * GS_VFS_MAX];
	struct gs_frl f = gs_config_frl_for(cfg, k->pf.str);
	unsigned int usable = gs_vgpu_card_usable(k, k->nvf);
	char param[32], got[128], bad[GS_PATH_MAX];
	int nu = -1, reset = !gs_frl_param(&f, param, sizeof(param));

	if (reset)
		snprintf(param, sizeof(param), "NVIDIA's default");
	for (unsigned int j = 0; j < usable && j < GS_VFS_MAX; j++) {
		const struct gs_addr *vf = &k->vf[j];
		const char *vm = NULL, *mgr = "";
		int r;

		if (gs_frl_read_vf(h, vf->str, got, sizeof(got)) || (!reset && strcmp(got, param) == 0) ||
		    (reset && !gs_frl_written(got)))
			continue;
		if (nu < 0)
			nu = gs_vf_users(h->root, users, GS_MAX_PFS * GS_VFS_MAX, bad, sizeof(bad));
		for (int u = 0; u < nu; u++)
			if (users[u].holds && users[u].running && strcmp(users[u].vf, vf->str) == 0)
				vm = users[u].vmid, mgr = users[u].manager;
		if (bad[0] || vm) {
			if (vm)
				fprintf(stderr, "geforce-sriov: %s: the frame-rate cap is '%s', the config says %s, and VM %.40s (%.12s) holds the VF. "
					"Stop it, then run: sudo geforce-sriov activate\n", vf->str, got, param, vm, mgr);
			else
				fprintf(stderr, "geforce-sriov: %s: the frame-rate cap is '%s', the config says %s, and %.150s is unreadable, so it is not "
					"known whether a VM holds the VF. Stop the VMs, then run: sudo geforce-sriov activate\n", vf->str, got, param, bad);
			(*held)++;
			continue;
		}
		(*changed)++;
		if (o->dry_run) {
			printf("  %s: %s (it reads '%s'; no running VM holds it)\n", vf->str,
			       reset ? "retype: echo 0 > nvidia/current_vgpu_type, then the type again" : "echo the cap > nvidia/vgpu_params", got);
			continue;
		}
		if (reset) {
			char cur[32];
			unsigned int type;

			if (gs_read_dev_attr(h->sys, vf->str, "nvidia/current_vgpu_type", cur, sizeof(cur)) ||
			    !(type = (unsigned int)strtoul(cur, NULL, 10)))
				continue;
			r = retype_vf(h, &k->pf, vf, type);
		} else
			r = frl_set(h, &f, vf);
		if (r)
			return r;
	}
	return 0;
}

/* --dry-run: a card whose vf_types waits for the next boot (gs_vgpu_cards_plan()) is said, as the real run says it. */
static void plan_mode_kept(const struct gs_vgpu_card *k)
{
	if (k->mode_kept)
		printf("  %s: keep the card's size mode: the sizes in vf_types take effect at the next boot; until then every VF gets the card's vGPU type\n",
		       k->pf.str);
}

/*
 * Activation on a host that is already active. Every selected card has its VFs enabled and
 * registered, so nothing structural is left to do: with ready set and the display and CUDA modules
 * in place this changes nothing, and otherwise it finishes what is missing (the vGPU types, the VF
 * power state, a display or CUDA module that is not loaded). NVIDIA's daemons are not restarted,
 * so a running VM is not disturbed. The activating record covers the short
 * time the types are being written and is removed either way: nothing here leaves the cards in a
 * state that `check` cannot read for itself.
 */
static int finish_existing(const struct gs_host *h, const struct gs_config *cfg, const struct gs_activate_opts *o,
			   const struct gs_vgpu_card *vc, unsigned int n, const char *bdfs, int need_display, int ready, int *held_only)
{
	char why[1024], allow[256] = "", pm[16], pb[16], pa[256];
	int changed = 0, uncertain = 0, display_ok = 1, uvm_ok = 1, rc = GS_EXIT_FAIL, r;
	int verdict;
	struct gs_addr pfs[GS_CFG_MAX_BDFS];

	for (unsigned int i = 0; i < n && i < GS_CFG_MAX_BDFS; i++)
		pfs[i] = vc[i].pf;

	if (need_display) {
		display_allowlist(h, cfg, vc, n, allow, sizeof(allow));
		display_ok = !allow[0] || (gs_module_loaded(h, "nvidia_drm") && drm_configured(h, allow, pm, pb, pa) &&
					   modeset_configured(h, allow, pa));
	}
	if (cfg->host_cuda)
		uvm_ok = gs_module_loaded(h, "nvidia_uvm");
	if (ready && display_ok && uvm_ok) {
		/* A node that is missing is made first, so that the line below is true when it is printed. */
		unsigned int wrote = 0, held = 0, released = 0;

		if (!o->dry_run)
			device_nodes(h);
		/* Types left on the free VFs of a card that is no longer a keeper card go first: a scheduler change then applies now. */
		if ((r = release_unkept_types(h, cfg, o, vc, n, &released))) {
			rc = r;
			uncertain = r == GS_EXIT_COLD_CYCLE;
			goto fail;
		}
		/* A scheduler change since NVIDIA last reported it: set now on a card whose VFs have no vGPU type, else at the next boot. */
		if (!o->dry_run)
			gs_sched_apply_now(h, cfg, pfs, n);
		/* A cap changed in the config since the last activation is written on the idle VFs; it needs no other change. */
		for (unsigned int i = 0; i < n; i++)
			if ((r = frl_apply_card(h, cfg, o, &vc[i], &wrote, &held))) {
				rc = r;
				uncertain = 1;
				goto fail;
			}
		if (!wrote && !held && !released)
			printf("Every selected VF is already configured, so there is nothing to do.\n");
		else if (wrote && !o->dry_run)
			printf("The frame-rate cap was written on %u VF%s. Everything else is already configured.\n", wrote, wrote == 1 ? "" : "s");
		if (o->dry_run) {
			for (unsigned int i = 0; i < n; i++)
				plan_mode_kept(&vc[i]);
			return GS_EXIT_OK;
		}
		verdict = gs_check_vfs(h, cfg, o);
		/* A VF a running VM holds still has the old cap: that is not a finished activation. */
		*held_only = held && verdict == GS_EXIT_OK;
		return *held_only ? GS_EXIT_REFUSED : verdict;
	}
	/* A card whose VFs already hold the planned types and are on and active has nothing to write: it is left alone, so that a
	 * change on one card never touches the VFs of another, which may carry running VMs. Judged once, before any write. */
	int settled[GS_CFG_MAX_BDFS] = { 0 };

	for (unsigned int i = 0; i < n && i < GS_CFG_MAX_BDFS; i++)
		settled[i] = vcard_progress(h, cfg, &vc[i]) == 2;
	if ((r = stale_types_held(h, vc, n, why, sizeof(why)))) {
		fprintf(stderr, "geforce-sriov: refused, nothing changed: %s", why);
		return r;
	}
	printf("The VFs of every selected GPU already exist and NVIDIA's vGPU daemons already serve them.\n"
	       "Activation only finishes what is missing. The daemons are not restarted.\n");
	if (o->dry_run) {
		printf("dry run: every check passed; activation would run, in this order:\n");
		if (!display_ok)
			printf("  load nvidia_modeset gpu_allow=%s, then nvidia_drm modeset=1 fbdev=1 gpu_allow=%s\n", allow, allow);
		for (unsigned int i = 0; i < n; i++) {
			unsigned int usable = gs_vgpu_card_usable(&vc[i], vc[i].nvf);
			char cur[32], unread[GS_PATH_MAX];
			int named[GS_VFS_MAX];

			plan_mode_kept(&vc[i]);
			if (settled[i])
				continue;
			if (vfs_named(h, cfg, &vc[i], named, unread, sizeof(unread)))
				printf("  %s: %.150s cannot be read, so every VF gets its vGPU type\n", vc[i].pf.str, unread);
			for (unsigned int j = 0; j < vc[i].nvf; j++)
				if (named[j] && type_to_release(h, &vc[i], usable, j, 0, cur, sizeof(cur)))
					printf("  %s: VF %u: echo 0 > nvidia/current_vgpu_type (it has type %s; no running VM holds it)\n", vc[i].pf.str, j, cur);
			for (unsigned int j = 0; j < usable; j++)
				if (named[j])
					printf("  %s: VF %u: echo %u > nvidia/current_vgpu_type, echo on > power/control, read back on and active\n",
					       vc[i].pf.str, j, vc[i].vf_type[j]);
				else
					printf("  %s: VF %u: echo on > power/control, read back on and active (no VM names it, so it gets no vGPU type)\n",
					       vc[i].pf.str, j);
		}
		{
			unsigned int released = 0;

			release_unkept_types(h, cfg, o, vc, n, &released);
		}
		if (!uvm_ok)
			printf("  modprobe nvidia_uvm (after every VF is configured)\n");
		printf("  nvidia-modprobe, for each device node of a loaded NVIDIA module that does not exist\n");
		return GS_EXIT_OK;
	}
	if ((r = write_activating(h, bdfs))) {
		fprintf(stderr, "geforce-sriov: cannot write %s/" GS_ACTIVATING_NAME ": %s. Nothing was changed.\n", h->run_dir,
			strerror(-r));
		return GS_EXIT_FAIL;
	}
	if ((r = display_load(h, cfg, vc, n, why, sizeof(why)))) {
		if (r == -ETIMEDOUT)
			uncertain = 1;
		fprintf(stderr, "geforce-sriov: display stack: %s\n", why);
		goto fail;
	}
	{
		unsigned int released = 0;

		if ((r = release_unkept_types(h, cfg, o, vc, n, &released))) {
			uncertain = r == GS_EXIT_COLD_CYCLE;
			rc = r;
			goto fail;
		}
	}
	gs_sched_apply_now(h, cfg, pfs, n);
	for (unsigned int i = 0; i < n; i++) {
		if (settled[i]) {
			/* Nothing to write: types, power and activity already match the plan. */
			{
				unsigned int wrote = 0, held = 0;

				if ((r = frl_apply_card(h, cfg, o, &vc[i], &wrote, &held))) {
					rc = r;
					uncertain = 1;
					goto fail;
				}
			}
			continue;
		}
		if ((r = finish_card(h, cfg, o, &vc[i], o->types_wait_ms ? o->types_wait_ms : VF_TYPES_WAIT_MS))) {
			if (r == GS_EXIT_COLD_CYCLE)
				uncertain = 1;
			goto fail;
		}
	}
	if (gs_module_loaded(h, "nvidia_vgpu_vfio"))
		device_nodes(h);
	if ((r = host_cuda_load(h, cfg, &changed, &uncertain))) {
		rc = r;
		goto fail;
	}
	if ((r = clear_activating(h))) {
		fprintf(stderr, "geforce-sriov: cannot remove %s/" GS_ACTIVATING_NAME ": %s\n", h->run_dir, strerror(-r));
		return GS_EXIT_FAIL;
	}
	device_nodes(h);
	printf("activation finished\n");
	verdict = gs_check_vfs(h, cfg, o);
	return verdict;
fail:
	/* A module load or a VF write that timed out is uncertain state: exit 5, and exit 5 always leaves the guard set. */
	if (uncertain || rc == GS_EXIT_COLD_CYCLE) {
		if ((r = write_marker(h, bdfs, "finish")))
			fprintf(stderr, "geforce-sriov: cannot write the activation lock: %s\n", strerror(-r));
		fprintf(stderr, "geforce-sriov: an operation did not finish in time, so the state of the VFs or of NVIDIA's modules is\n"
			"uncertain. The activation lock is set.\n%s\n", gs_recovery_msg);
		return GS_EXIT_COLD_CYCLE;
	}
	clear_activating(h);
	fprintf(stderr, "geforce-sriov: activation stopped before every VF was configured. NVIDIA's daemons were not restarted.\n"
		"Fix the problem named above, then run: sudo geforce-sriov activate\n");
	return rc;
}

/*
 * One activation: what gs_activate() was given, the selected cards, and what has happened so far.
 * The phases below share it. rc is the exit status; the flags say what the stop path has to undo
 * or keep.
 */
struct activation {
	const struct gs_host *h;
	const struct gs_config *cfg;
	const struct gs_activate_opts *o;
	struct act_card *cards;
	struct gs_vgpu_card vc[GS_CFG_MAX_BDFS];
	unsigned int n;
	struct gs_display_plan plan;
	struct host_vgpus vgpus;
	char why[GS_SEL_FORMS_MAX + 1024], p[GS_PATH_MAX], bdfs[GS_BDF_LIST_STR_SIZE], ver[32], allow[256];
	int rc;
	int changed;       /* something on the host was changed */
	int destructive;   /* a module was unloaded or a GPU removed: the guard stays */
	int uncertain;     /* an operation did not finish: exit 5 */
	int recoverable;   /* a daemon step failed with the state of every GPU known: the lock is not needed, a new activate finishes the run */
	int guard, activating; /* the guard and the activating record are written */
	int dm_stopped;    /* the display manager was stopped and has to be started again */
	int held_only;     /* finish_existing() stopped only because a running VM holds a VF with the old cap */
	int stop_dm;       /* the display manager may be stopped: --stop-display-manager or a typed yes */
	int need_display, display_work, uvm_unload, ari_eff;
	int enable_blocked; /* the enable-window module block is in place */
	int nvidia_loaded;  /* this run loaded NVIDIA's module: nvidia-vgpud's next start is the first that registers vGPU types */
	struct gs_livepatch_plan lp;          /* what the livepatch is loaded with */
};

/* The count the livepatch gives pf in the list the plan names (hidden-capability PFs, or the Blackwell PFs it raises); 0 when pf is not in it. */
static unsigned int plan_count_for(const struct gs_addr *pfs, const unsigned int *counts, unsigned int n, const struct gs_addr *pf)
{
	for (unsigned int i = 0; i < n; i++)
		if (strcmp(pfs[i].str, pf->str) == 0)
			return counts[i];
	return 0;
}

static unsigned int bw_count_for(const struct activation *a, const struct gs_addr *pf)
{
	return plan_count_for(a->lp.bw_pfs, a->lp.bw_pf_vfs, a->lp.nbw, pf);
}

static unsigned int lp_count_for(const struct activation *a, const struct gs_addr *pf)
{
	return plan_count_for(a->lp.pfs, a->lp.pf_vfs, a->lp.npfs, pf);
}

/* What a phase tells the runner: go on, take the stop path, or return rc as it is. */
enum act_next { ACT_GO, ACT_STOP, ACT_DONE };

static enum act_next act_done(struct activation *a, int rc)
{
	a->rc = rc;
	return ACT_DONE;
}

/* Before the checks: the skip token, the guard of an earlier run, the selection, the laptop consent, the boot wait. */
static enum act_next act_begin(struct activation *a)
{
	const struct gs_host *h = a->h;
	const struct gs_config *cfg = a->cfg;
	const struct gs_activate_opts *o = a->o;
	unsigned int i;
	int r;

	if (o->boot && gs_cmdline_skip(h->proc)) {
		printf("geforce_sriov.skip is on the kernel command line: activation changes nothing this boot\n");
		return act_done(a, GS_EXIT_OK);
	}
	if (o->boot)
		gs_guard_clear_stale(h);
	if (gs_pathf(a->p, sizeof(a->p), "%s/" GS_ATTEMPT_NAME, h->state_dir) || gs_exists(a->p)) {
		fprintf(stderr, "geforce-sriov: activation lock %s is set; nothing done.\n%s\n", a->p, gs_recovery_msg);
		return act_done(a, GS_EXIT_COLD_CYCLE);
	}
	a->cards = calloc(GS_CFG_MAX_BDFS, sizeof(*a->cards));
	if (!a->cards)
		return act_done(a, GS_EXIT_FAIL);
	if ((r = gs_selection_verify(h, cfg, o))) {
		a->rc = r;
		return ACT_DONE;
	}
	if ((r = gs_select_cards(h->sys, cfg, o, a->vc, &a->n))) {
		a->rc = r;
		return ACT_DONE;
	}
	/* The per-card types from the record of an earlier read this boot (nothing is run before the preflight); vf_types a card refuses stops here, before anything changes. */
	if ((r = gs_vgpu_cards_plan(h, cfg, o, a->vc, a->n, 0, a->why, sizeof(a->why)))) {
		fprintf(stderr, "geforce-sriov: refused, nothing changed: %s\n", a->why);
		a->rc = r;
		return ACT_DONE;
	}
	for (i = 0; i < a->n; i++)
		a->cards[i].v = a->vc[i];
	gs_addr_list_str(cfg->bdfs, cfg->nbdfs, a->bdfs, sizeof(a->bdfs));
	{
		struct gs_build bb;

		gs_livepatch_plan(h->sys, cfg, gs_build_judged(o->build ? o->build : h->build, 0, &bb), &a->lp);
	}

	/*
	 * A laptop GPU is kept powered while it is managed (d3cold_allowed=0, power/control=on), and that
	 * costs battery life. It needs the user's consent, which is d3cold=off in the config: `install
	 * --disable-d3cold` or setup's question writes it. Without it no laptop GPU is touched.
	 */
	if (!cfg->d3cold_off) {
		struct gs_addr laptops[GS_CFG_MAX_BDFS];
		unsigned int nlap = gs_laptop_gpus(h->sys, cfg->bdfs, cfg->nbdfs, laptops);

		if (nlap) {
			char d3[GS_D3COLD_WHY_SIZE];

			gs_d3cold_why(d3, sizeof(d3), laptops, nlap, cfg->bdfs, cfg->nbdfs, "");
			fprintf(stderr, "geforce-sriov: refused, nothing changed: %s\n", d3);
			a->rc = GS_EXIT_REFUSED;
			return ACT_DONE;
		}
	}

	/* --boot waits for the version file and each selected PF to bind, as the old unit did. */
	if (o->boot && !o->dry_run) {
		unsigned int budget = o->boot_wait_ms ? o->boot_wait_ms : GS_BOOT_BIND_WAIT_MS;

		for (i = 0; i < a->n; i++) {
			struct gs_card c;
			unsigned int waited = 0;

			gs_card_inspect(h->sys, &a->cards[i].v.pf, &c);
			gs_notify_extend(budget);
			unsigned long long t0 = mono_ms();
			while ((waited = POLL_ELAPSED(t0)) < budget) {
				gs_nvidia_version(h->proc, a->ver, sizeof(a->ver));
				if (a->ver[0] && strcmp(c.driver, "nvidia") == 0)
					break;
				gs_sleep_ms(POLL_MS);
				gs_card_inspect(h->sys, &a->cards[i].v.pf, &c);
			}
			if (strcmp(c.driver, "nvidia") != 0)
				printf("%s: still bound to %s after %u ms\n", a->cards[i].v.pf.str,
				       c.driver[0] ? c.driver : "nothing", budget);
		}
	}
	return ACT_GO;
}

/*
 * The refusal for a boot display card whose build has no display modules, and the commands that fix it: the
 * build again with them when the inputs for them were kept, else the two forms that work without that.
 */
static void display_missing_msg(const struct gs_host *h, const char *pf, char *out, size_t len)
{
	char forms[GS_SEL_FORMS_MAX];
	int n = snprintf(out, len, "%s is the boot display GPU, and the installed build of NVIDIA's module has no display\n"
			 "modules, so releasing the console to it would leave the host with none. ", pf);

	if (n < 0 || (size_t)n >= len)
		return;
	if (gs_display_forms(h, "", forms, sizeof(forms)))
		snprintf(out + n, len - (size_t)n, "Run one of:\n%sthen power the machine off and on.\n", forms);
	else
		snprintf(out + n, len - (size_t)n, "To build them, run:\n  sudo geforce-sriov rebuild\n"
			 "then power the machine off and on.\n");
}

/* sriov-manage -d on one PF, judged by state alone: sriov_numvfs reads 0. 0, or -1 with why (-ETIMEDOUT when it did not finish). */
static int disable_pf(const struct gs_host *h, const struct gs_config *cfg, const struct gs_addr *pf, char *why, size_t len)
{
	const char *argv[] = { cfg->sriov_manage, "-d", pf->str, NULL };
	struct gs_card c;
	int r;

	printf("%s -d %s\n", cfg->sriov_manage, pf->str);
	r = gs_host_run(h, argv, GS_MODULE_DEADLINE_MS);
	if (r == -ETIMEDOUT)
		return snprintf(why, len, "%.300s -d %s did not finish within %u ms; whether the VFs are disabled is unknown",
				cfg->sriov_manage, pf->str, GS_MODULE_DEADLINE_MS), -ETIMEDOUT;
	gs_notify_extend(VF_BIND_WAIT_MS);
	unsigned long long t0 = mono_ms();
	for (unsigned int t = 0;; t = POLL_ELAPSED(t0)) {
		gs_card_inspect(h->sys, pf, &c);
		if (c.numvfs == 0)
			return 0;
		if (t >= VF_BIND_WAIT_MS)
			return snprintf(why, len, "%s still has %u VFs after %.300s -d (exit %d)", pf->str, c.numvfs, cfg->sriov_manage, r), -1;
		gs_sleep_ms(POLL_MS);
	}
}

/* sriov-manage -d on every card of cfg that has VFs (uninstall --unload): 0, or -1 with why. */
int gs_vfs_disable(const struct gs_host *h, const struct gs_config *cfg, char *why, size_t len)
{
	for (unsigned int i = 0; i < cfg->nbdfs; i++) {
		struct gs_card c;

		gs_card_inspect(h->sys, &cfg->bdfs[i], &c);
		if (!c.present || !c.numvfs)
			continue;
		if (h->enable_prereq && h->enable_prereq(cfg, why, len))
			return -1;
		if (disable_pf(h, cfg, &cfg->bdfs[i], why, len))
			return -1;
	}
	return 0;
}

/* One systemctl stop; a unit that is not there is no failure. */
static void stop_unit(const struct gs_host *h, const char *unit)
{
	const char *argv[] = { "systemctl", "stop", unit, NULL };

	printf("systemctl stop %s\n", unit);
	gs_host_run(h, argv, GS_MODULE_DEADLINE_MS);
}

/* 1 with the first process that has an NVIDIA or DRM device node open, named by its comm, in line; 0 none or /proc unreadable. */
static int gpu_holder(const struct gs_host *h, char *line, size_t len)
{
	struct dirent *de;
	DIR *d;

	if (!(d = opendir(h->proc)))
		return 0;
	while ((de = readdir(d))) {
		char fdp[GS_PATH_MAX], fdlink[GS_PATH_MAX], cp[GS_PATH_MAX], comm[32] = "";
		struct dirent *fde;
		DIR *fd;

		if (de->d_name[0] < '0' || de->d_name[0] > '9' || gs_pathf(fdp, sizeof(fdp), "%s/%s/fd", h->proc, de->d_name) || !(fd = opendir(fdp)))
			continue;
		while ((fde = readdir(fd))) {
			ssize_t m = readlinkat(dirfd(fd), fde->d_name, fdlink, sizeof(fdlink) - 1);

			if (m <= 0)
				continue;
			fdlink[m] = '\0';
			if (strncmp(fdlink, "/dev/nvidia", 11) && strncmp(fdlink, "/dev/dri/", 9))
				continue;
			if (!gs_pathf(cp, sizeof(cp), "%s/%s/comm", h->proc, de->d_name))
				gs_read_attr(cp, comm, sizeof(comm));
			snprintf(line, len, "process %s (pid %.16s) holds %.120s", comm[0] ? comm : "?", de->d_name, fdlink);
			closedir(fd);
			closedir(d);
			return 1;
		}
		closedir(fd);
	}
	closedir(d);
	return 0;
}

/*
 * The refusal gs_gpu_quiesce would reach only after it stopped the vGPU daemons, said before anything changes: a display
 * manager that is running (and not to be stopped) with a process holding an NVIDIA or DRM node, while a client module is loaded.
 * 0 when nothing blocks, else -1 with why in the words the quiesce's refusal uses.
 */
int gs_gpu_quiesce_precheck(const struct gs_host *h, int stop_dm, char *why, size_t len)
{
	char held[256], unit[128], note[64];
	int active, loaded = 0;

	for (unsigned int k = 0; k < GS_NVIDIA_CLIENT_MODULES; k++)
		loaded |= gs_module_loaded(h, gs_nvidia_clients[k]);
	if (stop_dm || !loaded || !gpu_holder(h, held, sizeof(held)) || gs_display_manager(h, unit, sizeof(unit), &active, note, sizeof(note)) || !active)
		return 0;
	return snprintf(why, len, "%s; %s is running", held, unit), -1;
}

/*
 * What holds the GPU before NVIDIA's modules can go, one pass for `uninstall --unload`:
 * with daemons nvidia-vgpu-mgr and nvidia-vgpud stop; with stop_dm the display manager that holds a selected GPU stops (its unit in
 * dm_unit, which the caller starts again; an active one without stop_dm is named, not stopped); with clients nvidia_drm, nvidia_modeset
 * and nvidia_uvm unload, because with them loaded unbindLock cannot be taken (sriov-manage -d fails). 0, or -1 with why (-ETIMEDOUT:
 * an unload did not finish); a refusal names the module and the processes that hold the GPU.
 */
int gs_gpu_quiesce(const struct gs_host *h, const struct gs_config *cfg, int stop_dm, int daemons, int clients, char *dm_unit, size_t dmlen,
		   char *why, size_t len)
{
	struct gs_display_plan plan;
	int r;

	dm_unit[0] = '\0';
	gs_notify_extend(8u * GS_MODULE_DEADLINE_MS);
	if (daemons) {
		stop_unit(h, "nvidia-vgpu-mgr.service");
		stop_unit(h, "nvidia-vgpud.service");
	}
	if (stop_dm && !gs_display_plan_build(h, cfg, &plan) && plan.manager_active) {
		const char *argv[] = { "systemctl", "stop", plan.manager_unit, NULL };

		printf("systemctl stop %s\n", plan.manager_unit);
		if (gs_host_run(h, argv, GS_MODULE_DEADLINE_MS))
			return snprintf(why, len, "systemctl stop %s failed", plan.manager_unit), -1;
		gs_copy(dm_unit, dmlen, plan.manager_unit);
	}
	for (unsigned int k = 0; clients && k < GS_NVIDIA_CLIENT_MODULES; k++) {
		if (!gs_module_loaded(h, gs_nvidia_clients[k]))
			continue;
		if ((r = gs_module_unload(h, gs_nvidia_clients[k], why, len))) {
			char held[256], unit[128], note[64];
			int active;
			size_t n = strlen(why);

			/* What holds the GPU: the first process on an NVIDIA or DRM node (its comm), and a display manager that was not stopped. */
			if (gpu_holder(h, held, sizeof(held)))
				n += (size_t)snprintf(why + n, len - n, "; %s", held);
			if (!dm_unit[0] && !gs_display_manager(h, unit, sizeof(unit), &active, note, sizeof(note)) && active)
				snprintf(why + n, len - n, "; %s is running", unit);
			return r;
		}
	}
	return 0;
}

/* The refusal of a check: nothing was changed before it. */
static enum act_next refuse(struct activation *a, int rc, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static enum act_next refuse(struct activation *a, int rc, const char *fmt, ...)
{
	va_list ap;

	fputs("geforce-sriov: refused, nothing changed: ", stderr);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	a->rc = rc;
	return ACT_DONE;
}

/*
 * Start the display manager this run stopped. It starts again before activate exits, whatever way the run ends. The unit's
 * start is skipped by its own condition while the activation lock is set (systemd/geforce-sriov-display-manager.conf.in),
 * which a skipped start reports as success: say so, because the console then stays dark. 0, or -1 when the start failed.
 */
static int dm_start(struct activation *a)
{
	const char *argv[] = { "systemctl", "start", a->plan.manager_unit, NULL };
	char unit[128], why[160];
	int active;

	a->dm_stopped = 0; /* a second exit path does not try again */
	printf("systemctl start %s\n", a->plan.manager_unit);
	if (gs_host_run(a->h, argv, GS_MODULE_DEADLINE_MS)) {
		fprintf(stderr, "geforce-sriov: systemctl start %s failed; `journalctl -u %s -b` says why, then `sudo systemctl start %s`\n",
			a->plan.manager_unit, a->plan.manager_unit, a->plan.manager_unit);
		return -1;
	}
	if (a->guard && !gs_display_manager(a->h, unit, sizeof(unit), &active, why, sizeof(why)) && !active)
		fprintf(stderr, "geforce-sriov: %s did not start: its unit skips the start while the activation lock is set. The host console\n"
			"stays dark until the lock is cleared. Power the machine off and on (not a reboot), then run:\n"
			"  sudo geforce-sriov activate --clear-lock && sudo systemctl start %s\n",
			a->plan.manager_unit, a->plan.manager_unit);
	return 0;
}

/* A terminal asks: the display manager holds a selected GPU, and stopping it ends graphical sessions. 1 only for a typed yes. */
static int dm_consent(const struct activation *a)
{
	const struct gs_activate_opts *o = a->o;
	char ans[16];
	size_t n = 0;

	if (!o->interactive || o->boot || o->dry_run)
		return 0;
	printf("%s holds a selected GPU, and activation has to stop it, which ends graphical sessions. Save your work first.\n"
	       "Stop %s for the activation and start it again afterwards? [y/N] ", a->plan.manager_unit, a->plan.manager_unit);
	fflush(stdout);
	while (n < sizeof(ans) - 1) {
		char c;
		ssize_t r = read(o->in_fd, &c, 1);

		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0 || c == '\n')
			break;
		ans[n++] = c;
	}
	ans[n] = '\0';
	if (strcmp(ans, "y") == 0 || strcmp(ans, "Y") == 0 || strcasecmp(ans, "yes") == 0) {
		printf("  = --stop-display-manager\n");
		return 1;
	}
	return 0;
}

/* The firmware framebuffer device fw (simple-framebuffer.0) and the first process that holds a node of it, as gs_node_holders() reports. */
struct fw_holder {
	const char *sys, *fw;
	char *who;
	size_t len;
};

static void fw_holder_note(void *ctx, const char *proc, const char *pid, const char *node)
{
	struct fw_holder *f = ctx;
	char p[GS_PATH_MAX], real[PATH_MAX], comm[32] = "";
	const char *cls, *name, *base;

	if (f->who[0])
		return;
	if (strncmp(node, "/dev/dri/card", 13) == 0)
		cls = "drm", name = node + 9;
	else if (strncmp(node, "/dev/fb", 7) == 0)
		cls = "graphics", name = node + 5;
	else
		return; /* /dev/nvidia*, render nodes: NVIDIA's services, CUDA jobs and VMs draw nothing on the screen */
	if (gs_pathf(p, sizeof(p), "%s/class/%s/%s/device", f->sys, cls, name) || !realpath(p, real) || !(base = strrchr(real, '/')) ||
	    strcmp(base + 1, f->fw) != 0)
		return;
	if (!gs_pathf(p, sizeof(p), "%s/%s/comm", proc, pid))
		gs_read_attr(p, comm, sizeof(comm));
	snprintf(f->who, f->len, "process %s%s%s%s holds %s", pid, comm[0] ? " (" : "", comm, comm[0] ? ")" : "", node);
}

/*
 * A boot GPU whose firmware framebuffer is released with the display off (fb_release): 1 when a process draws on that framebuffer
 * (holds its DRM card or fb node: a desktop on simpledrm or efifb), with who naming it. The rule of the host checks: only a graphical
 * session on the screen counts, never a holder of /dev/nvidia* or a render node.
 */
static int fw_in_use(const struct activation *a, char *who, size_t len)
{
	who[0] = '\0';
	for (unsigned int i = 0; i < a->n && !who[0]; i++) {
		struct gs_display d;
		struct fw_holder f = { a->h->sys, d.fw, who, len };

		if (!a->cards[i].fb_release || a->cards[i].display)
			continue;
		gs_display_inspect(a->h->sys, NULL, &a->cards[i].c, &d);
		if (gs_display_fw_state(&d) == GS_FW_BOUND)
			gs_node_holders(a->h->proc, fw_holder_note, &f);
	}
	return who[0] != '\0';
}

/* A: read-only preflight. */
static enum act_next act_preflight(struct activation *a)
{
	const struct gs_host *h = a->h;
	const struct gs_config *cfg = a->cfg;
	int build_display = -1; /* the installed build's display flag; -1 when no record of it applies */
	const struct gs_activate_opts *o = a->o;
	unsigned int i;
	int r;

	gs_nvidia_version(h->proc, a->ver, sizeof(a->ver));
	if (a->ver[0] && check_gsp_off(h->proc, a->why, sizeof(a->why))) {
		fprintf(stderr, "geforce-sriov: refused, nothing changed: %s\n", a->why);
		a->rc = GS_EXIT_REFUSED;
		return ACT_DONE;
	}
	if (o->plugin) {
		const struct gs_build_src *bs = o->build ? o->build : h->build;

		if (check_plugin(bs && bs->record ? bs->record : GS_DRIVER_BUILD, o->plugin, a->why, sizeof(a->why))) {
			fprintf(stderr, "geforce-sriov: refused, nothing changed: %s\n", a->why);
			a->rc = GS_EXIT_REFUSED;
			return ACT_DONE;
		}
	}
	/*
	 * After a kernel update DKMS puts its stock nvidia.ko back, so activation would bring up a
	 * module without the driver step's changes. Whenever the driver step's record exists, the
	 * module must be the recorded build; a host without any record is warned and goes on.
	 */
	{
		struct gs_build b;
		char line[3 * GS_PATH_MAX];

		if (gs_build_identity(o->build ? o->build : h->build, 0, &b)) {
			build_display = b.state == GS_BUILD_MATCHES ? b.display : -1;
			if (gs_build_line(&b, line, sizeof(line))) {
				if (b.record_read) {
					fprintf(stderr, "geforce-sriov: refused, nothing changed: %.800s\n", line);
					a->rc = GS_EXIT_REFUSED;
					return ACT_DONE;
				}
				fprintf(stderr, "geforce-sriov: warning: %s\n", line);
			} else if (gs_loaded_line(h->sys, &b, line, sizeof(line))) {
				fprintf(stderr, "geforce-sriov: warning: %s\n", line);
			}
		}
		if (gs_build_choices_stale(o->build ? o->build : h->build, h->sys, cfg, a->why, sizeof(a->why)))
			return refuse(a, GS_EXIT_REFUSED, "%s\n", a->why);
	}
	for (i = 0; i < a->n; i++) {
		if ((r = preflight_card(h, cfg, lp_count_for(a, &a->cards[i].v.pf), bw_count_for(a, &a->cards[i].v.pf), &a->cards[i], a->why, sizeof(a->why))))
			return refuse(a, r, "%s\n", a->why);
		/* D177: equal or fixed share on a GPU that shows the host display, refused before nvidia-smi sets any scheduler. */
		if (gs_sched_display_refusal(cfg, &a->cards[i].c, 0, a->why, sizeof(a->why)))
			return refuse(a, GS_EXIT_REFUSED, "%s\n", a->why);
		a->need_display |= a->cards[i].display;
		a->display_work |= a->cards[i].display && (a->cards[i].needs_removal || a->cards[i].needs_enable);
		/*
		 * The firmware framebuffer is released for the display modules to take over; a build without them
		 * would fail at nvidia_modeset after the release and leave no console, so it stops here.
		 */
		if (a->cards[i].display && build_display == 0) {
			display_missing_msg(h, a->cards[i].v.pf.str, a->why, sizeof(a->why));
			return refuse(a, GS_EXIT_REFUSED, "%s", a->why);
		}
	}
	/*
	 * The console handoff of a display card that needs a removal unloads NVIDIA's display modules,
	 * and nvidia itself when nothing uses it. That is allowed only while no GPU on the host has
	 * VFs: another selected card may already have its VFs up, and its preflight accepts them.
	 */
	for (i = 0; i < a->n; i++) {
		if (!(a->cards[i].display || a->cards[i].fb_release) || !a->cards[i].needs_removal)
			continue;
		if (gs_any_vfs(h, a->p, sizeof(a->p)) != 0) {
			return refuse(a, GS_EXIT_REFUSED, "%s. %s carries the host console and has to be removed and\n"
				      "rescanned, which unloads NVIDIA's display modules, and they are unloaded only while no GPU on the\n"
				      "host has VFs. Power the machine off and on (not a reboot), then run `sudo geforce-sriov activate`, so that every\n"
				      "selected GPU is brought up in one run.\n", a->p, a->cards[i].v.pf.str);
		}
		break;
	}
	/*
	 * The livepatch must already be in place: the early boot unit loads it before udev. Loading it
	 * now works only while NVIDIA's driver is not bound to any selected PF (there is no path that
	 * unbinds the driver before the livepatch loads), so a mismatch or a late run refuses here,
	 * before the guard or any write, with the one reboot that fixes it.
	 */
	{
		struct gs_module_state m;
		int ari = cfg->ari;

		if (ari != GS_SW_OFF && gs_cmdline_noari(h->proc)) {
			printf("kernel command line has pci=noari: the livepatch runs with ari=0\n");
			ari = GS_SW_OFF;
		}
		a->ari_eff = ari;
		gs_read_module_state(h->sys, &m);
		if (!a->lp.needed) {
			/* No selected GPU hides its capabilities or has its count raised: nothing loads the livepatch, and none is judged. */
		} else if (m.lp_present) {
			if (lp_differs(&m, sw_yn(ari), sw_yn(cfg->msix), &a->lp) && !(m.loaded && gs_lp_differences(&m, sw_yn(ari), sw_yn(cfg->msix), &a->lp) == 0)) {
				char have_bw[GS_BDF_LIST_STR_SIZE + GS_PF_VFS_STR_SIZE + 80], want_bw[GS_BDF_LIST_STR_SIZE + GS_PF_VFS_STR_SIZE + 80];

				lp_extra_texts(&m, &a->lp, have_bw, sizeof(have_bw), want_bw, sizeof(want_bw));
				return refuse(a, GS_EXIT_REFUSED, "%s was loaded with other settings. Reboot to apply the new ones (loaded: ari=%s msix=%s vfs=%u bdfs=%s%s; configured: ari=%s msix=%s vfs=%u bdfs=%s%s)\n",
					      GS_MODULE_NAME, m.ari, m.msix, gs_module_vfs(&m), m.bdfs, have_bw, sw_yn(ari), sw_yn(cfg->msix),
					      a->lp.vfs, a->lp.bdfs, want_bw);
			}
		} else {
			if (gs_pathf(a->p, sizeof(a->p), "%s/kernel/livepatch", h->sys) || !gs_exists(a->p))
				return refuse(a, GS_EXIT_REFUSED, "the kernel has no livepatch support (CONFIG_LIVEPATCH)\n");
			if (gs_module_loaded(h, "nvidia") && gs_cmdline_skip(h->proc)) {
				return refuse(a, GS_EXIT_REFUSED, "geforce_sriov.skip is on the kernel command line, so the\n"
					      "livepatch %s was not loaded at boot, and NVIDIA's driver is loaded now. Remove geforce_sriov.skip,\n"
					      "then reboot the machine; activation runs at that boot\n", GS_MODULE_NAME);
			}
			if (gs_module_loaded(h, "nvidia"))
				return refuse(a, GS_EXIT_REFUSED, "the livepatch %s is not loaded and NVIDIA's driver is\n"
					      "already loaded. The early boot unit loads the livepatch before udev lets nvidia bind a selected PF;\n"
					      "%s, and activation then runs with it in place\n", GS_MODULE_NAME,
					      "reboot the machine");
		}
	}
	for (i = 0; i < a->n; i++)
		if ((a->cards[i].needs_enable || a->cards[i].needs_removal) && h->enable_prereq &&
		    (r = h->enable_prereq(cfg, a->why, sizeof(a->why))))
			return refuse(a, GS_EXIT_REFUSED, "%s\n", a->why);
	/* A configured type the driver does not offer is refused before any rescan or write, where the VFs already exist to ask (a fresh enable asks in finish_card). */
	for (i = 0; i < a->n; i++)
		if (types_not_creatable(h, &a->cards[i].v, a->why, sizeof(a->why)))
			return refuse(a, GS_EXIT_REFUSED, "%s\n", a->why);
	/*
	 * The same over every card, from the card's type table (this boot's record or the kept one), before the first write on any card:
	 * VFs that already carry a type list only what is still creatable, so the check above cannot judge them, and the type write of an
	 * earlier card would otherwise run before a later card refuses (a type.ADDRESS the later card does not offer).
	 */
	for (i = 0; i < a->n; i++) {
		const struct gs_vgpu_card *k = &a->cards[i].v;
		struct gs_card c;
		unsigned int usable = k->nvf ? gs_vgpu_card_usable(k, k->nvf) : 1;

		gs_card_inspect(h->sys, &k->pf, &c);
		if (!c.present || k->mixed || !gs_card_types_load(h, &c))
			continue;
		for (unsigned int j = 0; j < usable; j++)
			if (gs_card_table_lacks(&c, k->vf_type[j]))
				return refuse(a, GS_EXIT_REFUSED, "%s: type %u is not one of the types this card offers (its type table lists %u types); nothing written. "
					      "To choose another vGPU type, run: sudo geforce-sriov setup (choose \"Change the VFs and vGPU types of one card\")\n", k->pf.str, k->vf_type[j], c.ntypes);
	}
	/*
	 * A host that is already active takes none of the steps below. The short path applies when
	 * every selected card is that far and no earlier run left its record: a run that stopped
	 * half-way may have restarted the daemons without the steps that follow, and only the
	 * full path below is known to bring such a card up.
	 */
	{
		int progress = 2;

		for (i = 0; i < a->n; i++) {
			int c = card_progress(h, cfg, &a->cards[i]);

			if (c < progress)
				progress = c;
		}
		if (progress && activating_left(h))
			progress = 0;
		if (progress) {
			collect_vcards(a->cards, a->n, a->vc);
			a->rc = finish_existing(h, cfg, o, a->vc, a->n, a->bdfs, a->need_display, progress == 2, &a->held_only);
			return ACT_DONE;
		}
	}
	/* The daemons serve every GPU on the host: a restart would end any vGPU there. */
	if ((r = host_vgpu(h->sys, &a->vgpus)) < 0)
		return refuse(a, GS_EXIT_REFUSED, "%s\n", a->vgpus.first);
	if (r)
		return refuse(a, GS_EXIT_REFUSED, "each VF below has a vGPU type set, and restarting "
			      "NVIDIA's vGPU daemons would clear it and end any VM that uses it:\n%s"
			      "Stop the VMs that use them, then write 0 to each nvidia/current_vgpu_type, for example:\n"
			      "  for f in %s; do echo 0 > /sys/bus/pci/devices/$f/nvidia/current_vgpu_type; done\n",
			      a->vgpus.lines, a->vgpus.bdfs);
	collect_vcards(a->cards, a->n, a->vc);
	if ((r = foreign_vf(h->sys, a->vc, a->n, a->why, sizeof(a->why))))
		return refuse(a, GS_EXIT_REFUSED, "%s%s\n", a->why,
			      r < 0 ? "" : ": that GPU is not selected, and the restart of NVIDIA's vGPU daemons would re-register it too. Disable its VFs first");
	/* Host CUDA: only a transaction that unloads modules needs to be free of CUDA clients, and a
	 * removal is allowed only with zero VFs, so UVM is never unloaded under a live vGPU. */
	if (gs_module_loaded(h, "nvidia_uvm")) {
		for (i = 0; i < a->n; i++)
			if (a->cards[i].needs_removal)
				a->uvm_unload = 1;
		if (a->uvm_unload && cuda_client(h, a->p, sizeof(a->p)))
			return refuse(a, GS_EXIT_REFUSED, "%s. Stop it, then run: sudo geforce-sriov activate\n"
				      "(`nvidia-smi --query-compute-apps=pid,process_name,used_memory` lists CUDA programs)\n", a->p);
		if (a->uvm_unload && gs_any_vfs(h, a->p, sizeof(a->p)) != 0)
			return refuse(a, GS_EXIT_REFUSED, "nvidia_uvm is loaded and %s; UVM is unloaded only while no VF exists and no user holds it\n", a->p);
	}
	/* Display: only the manager that is actually running is stopped, and only with consent, and
	 * only when this transaction will unload or reload the display stack. A host that is already
	 * active never gets here: finish_existing() above has handled it. */
	if (a->need_display && a->display_work) {
		gs_display_plan_build(h, cfg, &a->plan);
		if (a->plan.inspection_unknown)
			return refuse(a, GS_EXIT_REFUSED, "the display clients cannot all be inspected:%s\n", a->plan.reason);
		if (a->plan.manager_active && !a->stop_dm && dm_consent(a))
			a->stop_dm = 1;
		if (a->plan.manager_active && !a->stop_dm) {
			enum act_next n = refuse(a, GS_EXIT_REFUSED, "%s holds a selected GPU. %s does not stop graphical sessions.%s\n"
						 "Run `sudo geforce-sriov activate --stop-display-manager` to have activate stop it and start it again afterwards.\n",
						 a->plan.manager_unit, o->boot ? "The boot unit" : "Activation",
						 o->boot ? " Boot never prompts and never stops one." : "");

			print_display_commands(&a->plan);
			return n;
		}
		/* At boot a host service that polls the GPUs early holds a node for a moment: wait for it, then judge again. */
		if (o->boot && !o->dry_run && plan_process_client(&a->plan) && !a->plan.manager_active) {
			unsigned int budget = o->holder_wait_ms ? o->holder_wait_ms : GS_HOLDER_WAIT_MS;
			unsigned long long t0 = mono_ms();

			gs_notify_extend(budget);
			while (POLL_ELAPSED(t0) < budget && plan_process_client(&a->plan)) {
				gs_sleep_ms(POLL_MS);
				gs_display_plan_build(h, cfg, &a->plan);
				if (a->plan.inspection_unknown)
					return refuse(a, GS_EXIT_REFUSED, "the display clients cannot all be inspected:%s\n", a->plan.reason);
			}
		}
		if (plan_process_client(&a->plan) && !a->plan.manager_active)
			return refuse(a, GS_EXIT_REFUSED, "a process holds a selected GPU's device node:%s\nStop it, then run: sudo geforce-sriov activate\n",
				      a->plan.reason);
	}
	/* The boot GPU with the display off: only a desktop on its firmware framebuffer stands in the way of the release. */
	if (fw_in_use(a, a->p, sizeof(a->p)))
		return refuse(a, GS_EXIT_REFUSED, "%s, the firmware framebuffer of the boot GPU. Activation releases it before the GPU is removed, and the host "
			      "display is off. Stop that program (a desktop: stop its display manager), then run: sudo geforce-sriov activate\n", a->p);
	return ACT_GO;
}

/* B: quiesce only what the transaction needs. */
static enum act_next act_quiesce(struct activation *a)
{
	const struct gs_host *h = a->h;
	int r;

	if (a->need_display && a->stop_dm) {
		gs_display_plan_build(h, a->cfg, &a->plan);
		if (a->plan.manager_active) {
			const char *argv[] = { "systemctl", "stop", a->plan.manager_unit, NULL };

			printf("systemctl stop %s\n", a->plan.manager_unit);
			r = gs_host_run(h, argv, GS_MODULE_DEADLINE_MS);
			if (r) {
				fprintf(stderr, "geforce-sriov: systemctl stop %s exited with %d; nothing changed\n",
					a->plan.manager_unit, r);
				a->rc = GS_EXIT_REFUSED;
				return ACT_DONE;
			}
			a->dm_stopped = 1;
			a->changed = 1;
			gs_display_plan_build(h, a->cfg, &a->plan);
			if (plan_process_client(&a->plan)) {
				fprintf(stderr, "geforce-sriov: %s was stopped, but a process still holds a selected GPU's device node:%s\n"
					"Nothing else changed, and %s is started again. Stop that process, then run `sudo geforce-sriov activate --stop-display-manager` again\n",
					a->plan.manager_unit, a->plan.reason, a->plan.manager_unit);
				a->rc = GS_EXIT_FAIL;
				return ACT_STOP;
			}
		}
	}
	if ((r = write_marker(h, a->bdfs, "activate"))) {
		fprintf(stderr, "geforce-sriov: cannot write the activation lock: %s; the transaction stops here\n", strerror(-r));
		a->rc = GS_EXIT_FAIL;
		/* The display manager may be stopped by now: the stop path starts it again. */
		return ACT_STOP;
	}
	a->guard = 1;
	if ((r = write_activating(h, a->bdfs))) {
		fprintf(stderr, "geforce-sriov: cannot write %s/" GS_ACTIVATING_NAME "; the transaction stops here\n", h->run_dir);
		a->rc = GS_EXIT_FAIL;
		return ACT_STOP;
	}
	a->activating = 1;
	return ACT_GO;
}

/* Power: every selected card is woken (the wake is given back when the run stops before any removal). */
static enum act_next step_wake(struct activation *a)
{
	const struct gs_host *h = a->h;
	unsigned int i;
	int r;

	for (i = 0; i < a->n; i++) {
		if ((r = wake_card(h, &a->cards[i].c, &a->cards[i].woke, &a->uncertain, a->why, sizeof(a->why))) < 0) {
			fprintf(stderr, "geforce-sriov: stopped before any removal: %s\n", a->why);
			a->rc = a->uncertain ? GS_EXIT_COLD_CYCLE : GS_EXIT_FAIL;
			return ACT_STOP;
		}
	}
	return ACT_GO;
}

/* Reuse or load the livepatch, for the PFs that hide their capabilities and the Blackwell PFs it raises, with the planned counts. */
static enum act_next step_livepatch(struct activation *a)
{
	const struct gs_host *h = a->h;
	struct gs_module_state m;
	struct gs_config lpcfg = *a->cfg;
	int r;

	if (!a->lp.needed) {
		printf("no selected GPU needs the livepatch\n");
		return ACT_GO;
	}
	lpcfg.ari = a->ari_eff;
	gs_read_module_state(h->sys, &m);
	if (!m.lp_present) {
		if ((r = ensure_livepatch(h, &lpcfg, &a->lp))) {
			a->rc = r;
			return ACT_STOP;
		}
		a->changed = 1;
	} else {
		printf("livepatch %s already loaded\n", GS_MODULE_NAME);
	}
	return ACT_GO;
}

/*
 * The firmware framebuffer is released before the driver binds the card: once nvidia or its
 * display modules own it, the firmware framebuffer is no longer the only user and the handoff
 * is refused. This is the order the old console release used.
 *
 * udev autoloads nvidia_drm at boot (no parameters), and its DRM nodes make the inspect
 * below refuse the card itself. Nothing else uses it at this point (zero VFs, checked in
 * preflight), and display_load reloads it with its options afterwards.
 */
static enum act_next step_handoff(struct activation *a)
{
	const struct gs_host *h = a->h;
	unsigned int i;
	int need_handoff = 0, r;

	for (i = 0; i < a->n; i++)
		need_handoff |= (a->cards[i].display || a->cards[i].fb_release) && a->cards[i].needs_removal;
	if (need_handoff) {
		char ref[16] = "", dm[128];
		unsigned int budget = a->o->boot ? (a->o->holder_wait_ms ? a->o->holder_wait_ms : GS_HOLDER_WAIT_MS) : 0;
		unsigned long long t0;

		/* Checked in the preflight; checked again here because VFs may have appeared since. */
		if (gs_any_vfs(h, a->p, sizeof(a->p)) != 0) {
			fprintf(stderr, "geforce-sriov: %s appeared after the checks, so NVIDIA's display modules are not unloaded.\n"
				"No GPU was removed.\n", a->p);
			a->rc = GS_EXIT_FAIL;
			return ACT_STOP;
		}
		/*
		 * udev autoloads nvidia_drm (no parameters) and nvidia at boot, and a host service that polls the GPUs early (an NVML
		 * exporter, nvidia-smi in a loop) initializes them before this runs. Their DRM nodes and BAR claims make the inspect below
		 * refuse the card itself, so the stack goes first, through the teardown that `uninstall --unload` uses (the daemons,
		 * then the client modules); nvidia is reloaded after the handoff. The boot's first unit is ordered before the daemons,
		 * which have not started: a stop there would only cancel their start.
		 */
		if ((r = gs_gpu_quiesce(h, a->cfg, 0, a->o->stage != GS_STAGE_ENABLE, 1, dm, sizeof(dm), a->why, sizeof(a->why)))) {
			fprintf(stderr, "geforce-sriov: %s.\nNo GPU was removed. Stop every VM that uses a vGPU and what holds the GPU, then run `sudo geforce-sriov activate` again.\n", a->why);
			a->rc = r == -ETIMEDOUT ? GS_EXIT_COLD_CYCLE : GS_EXIT_FAIL;
			return ACT_STOP;
		}
		/*
		 * nvidia goes when nothing uses it. A poller that holds a node for a moment is waited for, as the preflight waits at boot;
		 * the client modules are unloaded again on each pass because a poller that opens its node loads nvidia_uvm anew.
		 */
		gs_notify_extend(budget);
		t0 = mono_ms();
		for (;;) {
			int last = POLL_ELAPSED(t0) >= budget;

			for (unsigned int k = 0; k < GS_NVIDIA_CLIENT_MODULES; k++) {
				if (!gs_module_loaded(h, gs_nvidia_clients[k]))
					continue;
				printf("%s is loaded (a boot autoload); unloading it so the firmware framebuffer can be released\n", gs_nvidia_clients[k]);
				if ((r = gs_module_unload(h, gs_nvidia_clients[k], a->why, sizeof(a->why))) && (last || r == -ETIMEDOUT)) {
					fprintf(stderr, "geforce-sriov: %s\n", a->why);
					a->rc = r == -ETIMEDOUT ? GS_EXIT_COLD_CYCLE : GS_EXIT_FAIL;
					return ACT_STOP;
				}
			}
			if (!gs_module_loaded(h, "nvidia"))
				break;
			ref[0] = '\0';
			if (!gs_pathf(a->p, sizeof(a->p), "%s/module/nvidia/refcnt", h->sys))
				gs_read_attr(a->p, ref, sizeof(ref));
			/* Only a reference count that reads exactly 0 shows that nothing uses the driver. */
			if (!strcmp(ref, "0")) {
				printf("nvidia is loaded (a boot autoload); unloading it so the firmware framebuffer can be released\n");
				if (!(r = gs_module_unload(h, "nvidia", a->why, sizeof(a->why))))
					break;
				if (last || r == -ETIMEDOUT) {
					fprintf(stderr, "geforce-sriov: %s\n", a->why);
					a->rc = r == -ETIMEDOUT ? GS_EXIT_COLD_CYCLE : GS_EXIT_FAIL;
					return ACT_STOP;
				}
			} else if (last) {
				break; /* still in use: the console check below refuses, and names the holder */
			}
			gs_sleep_ms(POLL_MS);
		}
	}
	for (i = 0; i < a->n; i++) {
		if (!(a->cards[i].display || a->cards[i].fb_release) || !a->cards[i].needs_removal)
			continue;
		if (a->cards[i].fb_release && !a->cards[i].display)
			screen_note(h, &a->cards[i].c);
		r = handoff_fb(h, &a->cards[i].c, a->p, sizeof(a->p), a->why, sizeof(a->why));
		if (r) {
			if (r == -ETIMEDOUT)
				a->uncertain = 1;
			fprintf(stderr, "geforce-sriov: %s\n", a->why);
			/* nvidia could not be unloaded: say who holds it, so that the next step is to stop that program. */
			if (gs_module_loaded(h, "nvidia")) {
				char held[256];

				if (!gpu_holder(h, held, sizeof(held)))
					held[0] = '\0';
				fprintf(stderr, "geforce-sriov: nvidia is loaded and in use%s%s, so it was not unloaded. Stop what uses the GPU, then run: sudo geforce-sriov activate\n",
					held[0] ? ": " : "", held);
			}
			a->rc = a->uncertain ? GS_EXIT_COLD_CYCLE : GS_EXIT_FAIL;
			return ACT_STOP;
		}
	}
	return ACT_GO;
}

/* UVM must go before a PF removal; only with no VFs and no clients, as checked above. */
static enum act_next step_uvm_unload(struct activation *a)
{
	int r;

	if (a->uvm_unload) {
		if ((r = gs_module_unload(a->h, "nvidia_uvm", a->why, sizeof(a->why)))) {
			if (r == -ETIMEDOUT)
				a->uncertain = 1;
			fprintf(stderr, "geforce-sriov: stopped before any removal: %s\n", a->why);
			a->rc = a->uncertain ? GS_EXIT_COLD_CYCLE : GS_EXIT_FAIL;
			return ACT_STOP;
		}
		a->changed = 1;
	}
	return ACT_GO;
}

/* One load of nvidia binds every card. */
static enum act_next step_load_nvidia(struct activation *a)
{
	int r;

	if (!gs_module_loaded(a->h, "nvidia")) {
		if ((r = gs_module_load(a->h, 0, "nvidia", NULL, 0, a->why, sizeof(a->why)))) {
			if (r == -ETIMEDOUT)
				a->uncertain = 1;
			fprintf(stderr, "geforce-sriov: %s\n", a->why);
			a->rc = a->uncertain ? GS_EXIT_COLD_CYCLE : GS_EXIT_FAIL;
			return ACT_STOP;
		}
		a->changed = 1;
		a->nvidia_loaded = 1;
	}
	return ACT_GO;
}

/*
 * An unselected GPU that nvidia just bound and cannot start is tested and released here: nvidia is
 * loaded for the last time in this run (the handoff above is its only unload), nvidia_vgpu_vfio is not
 * loaded yet, and no VF exists. The failed open leaves one object in NVIDIA's driver that is only
 * reported when nvidia is unloaded later, so nothing unloads nvidia after this point.
 */
static enum act_next step_release_unselected(struct activation *a)
{
	gs_unselected_release(a->h, a->cfg->bdfs, a->cfg->nbdfs);
	return ACT_GO;
}

/* The display modules, before the VF enable. */
static enum act_next step_display_load(struct activation *a)
{
	int r;

	collect_vcards(a->cards, a->n, a->vc);
	if ((r = display_load(a->h, a->cfg, a->vc, a->n, a->why, sizeof(a->why)))) {
		/* A module load that did not finish leaves the display modules in an unknown state. */
		if (r == -ETIMEDOUT)
			a->uncertain = 1;
		fprintf(stderr, "geforce-sriov: display stack: %s\n", a->why);
		a->rc = a->uncertain ? GS_EXIT_COLD_CYCLE : GS_EXIT_FAIL;
		return ACT_STOP;
	}
	return ACT_GO;
}

static int window_card(const struct act_card *c)
{
	return c->c.entry && gs_generation_host_totalvfs_patch(c->c.entry->generation);
}

/*
 * After the window step's rescan: the PF is a new device and its power/control is what the kernel gave it. Writes on when it is not,
 * once. 0 done or nothing to do; -1 when the write did not finish (uncertain state); a failed write is a warning.
 */
static int window_pf_on(const struct gs_host *h, const struct gs_addr *pf, char *why, size_t len)
{
	char p[GS_PATH_MAX], v[16] = "";
	int r;

	if (gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/power/control", h->sys, pf->str) || (!gs_read_attr(p, v, sizeof(v)) && strcmp(v, "on") == 0))
		return 0;
	r = sysfs_write(h, p, "on", SYSFS_DEADLINE_MS);
	if (r == -ETIMEDOUT)
		return snprintf(why, len, "%s: writing on to the rescanned card's power/control did not finish within %u ms; its state is unknown",
				pf->str, SYSFS_DEADLINE_MS), -1;
	if (r)
		fprintf(stderr, "geforce-sriov: warning: %s: writing on to the rescanned card's power/control failed: %s\n", pf->str, strerror(-r));
	else
		printf("%s: power/control on (the rescanned card came back with '%s')\n", pf->str, v[0] ? v : "?");
	return 0;
}

/* The end of the run, any end: the window step gives each Blackwell card's root port its earlier power/control back, once. 1 when a write did not finish. */
static int window_release(const struct gs_host *h, struct activation *a)
{
	int timed = 0;

	for (unsigned int i = 0; i < a->n; i++) {
		struct woken *w = &a->cards[i].woke;
		char p[GS_PATH_MAX];

		if (!window_card(&a->cards[i]) || !w->wrote_bridge)
			continue;
		w->wrote_bridge = 0;
		if (strcmp(w->bridge_control, "on") != 0 && !gs_pathf(p, sizeof(p), "%s/power/control", w->bridge_dir))
			timed |= give_back(h, p, w->bridge_control, a->cards[i].c.bridge.str, "bridge power/control") != 0;
	}
	return timed;
}

/* D: empty-bus resize, per card that needs it. */
static enum act_next act_resize(struct activation *a)
{
	const struct gs_host *h = a->h;
	const struct gs_config *cfg = a->cfg;
	unsigned int i;

	for (i = 0; i < a->n; i++) {
		char bridge_was[16] = "";
		int touched = 0;

		if (!a->cards[i].needs_removal)
			continue;
		/* remove_card() holds the bridge awake; a refusal before the removal gives its setting back. */
		if (a->cards[i].c.bridge_dir[0] && !gs_pathf(a->p, sizeof(a->p), "%s/power/control", a->cards[i].c.bridge_dir))
			gs_read_attr(a->p, bridge_was, sizeof(bridge_was));
		if (window_card(&a->cards[i])) {
			/* The window step gives the port's setting back at the end of the run (window_release), whatever stops the run. */
			struct woken *w = &a->cards[i].woke;

			if (!w->wrote_bridge && bridge_was[0] && strcmp(bridge_was, "on") != 0) {
				w->pf = a->cards[i].v.pf;
				gs_copy(w->bridge_dir, sizeof(w->bridge_dir), a->cards[i].c.bridge_dir);
				gs_copy(w->bridge_control, sizeof(w->bridge_control), bridge_was);
				w->wrote_bridge = 1;
			}
		}
		a->rc = remove_card(h, &a->cards[i].v, cfg, a->bdfs, bw_count_for(a, &a->cards[i].v.pf), a->cards[i].display, &a->uncertain, &touched, a->why, sizeof(a->why));
		if (window_card(&a->cards[i])) {
			/* The rescanned PF is a new device: it is held on while VFs are enabled, whatever it came back with. */
			if (a->rc == GS_EXIT_OK && window_pf_on(h, &a->cards[i].v.pf, a->why, sizeof(a->why))) {
				a->uncertain = 1;
				a->rc = GS_EXIT_COLD_CYCLE;
			}
		} else if (a->rc != GS_EXIT_OK && !touched && !a->uncertain && bridge_was[0] && strcmp(bridge_was, "on") != 0 &&
			   !gs_pathf(a->p, sizeof(a->p), "%s/power/control", a->cards[i].c.bridge_dir) &&
			   give_back(h, a->p, bridge_was, a->cards[i].c.bridge.str, "bridge power/control")) {
			a->uncertain = 1;
		}
		if (touched) {
			a->cards[i].removed = 1;
			a->destructive = 1;
			a->changed = 1;
		}
		if (a->rc != GS_EXIT_OK) {
			fprintf(stderr, "geforce-sriov: %s: %s\n", a->cards[i].v.pf.str, a->why);
			a->rc = a->uncertain ? GS_EXIT_COLD_CYCLE : a->changed ? GS_EXIT_FAIL : GS_EXIT_REFUSED;
			return ACT_STOP;
		}
		a->cards[i].needs_enable = 1;
	}
	return ACT_GO;
}

/* E: unload the display stack only when a VF has to be enabled, and never with any VF present. */
static enum act_next act_unload_enable(struct activation *a)
{
	const struct gs_host *h = a->h;
	const struct gs_config *cfg = a->cfg;
	unsigned int i;
	int r;

	if (gs_module_loaded(h, "nvidia_drm") || gs_module_loaded(h, "nvidia_modeset")) {
		const char *const *mods = gs_nvidia_clients;
		int enable_needed = 0;

		for (i = 0; i < a->n; i++)
			enable_needed |= a->cards[i].needs_enable;
		if (enable_needed && (r = gs_any_vfs(h, a->p, sizeof(a->p))) != 0) {
			fprintf(stderr, "geforce-sriov: %s; NVIDIA's display modules are unloaded only while no affected GPU has VFs.\n"
				"This command never disables VFs itself, and `sriov-manage -d` fails while the client modules are loaded. To apply\n"
				"the change: %s. The activating record stays, so check reports NOT READY meanwhile\n", a->p,
				"stop the VMs that use the card, then reboot the machine");
			a->rc = GS_EXIT_FAIL;
			return ACT_STOP;
		}
		for (size_t k = 0; enable_needed && k < GS_NVIDIA_DISPLAY_MODULES; k++) {
			if ((r = gs_any_vfs(h, a->p, sizeof(a->p))) != 0) {
				fprintf(stderr, "geforce-sriov: %s appeared during the unload; stopping\n", a->p);
				a->rc = GS_EXIT_FAIL;
				return ACT_STOP;
			}
			a->destructive = 1;
			if ((r = gs_module_unload(h, mods[k], a->why, sizeof(a->why)))) {
				if (r == -ETIMEDOUT)
					a->uncertain = 1;
				fprintf(stderr, "geforce-sriov: %s\n", a->why);
				a->rc = a->uncertain ? GS_EXIT_COLD_CYCLE : GS_EXIT_FAIL;
				return ACT_STOP;
			}
		}
		if (enable_needed)
			a->changed = 1;
	}
	for (i = 0; i < a->n; i++) {
		if (!a->cards[i].needs_enable)
			continue;
		printf(SRIOV_MANAGE_NOTE);
		break;
	}
	{
		int any_enable = 0;

		for (i = 0; i < a->n; i++)
			any_enable |= a->cards[i].needs_enable;
		if (any_enable && (a->need_display || cfg->host_cuda)) {
			if ((r = enable_block_set(h, "install nvidia_drm /bin/false\n"
						     "install nvidia_uvm /bin/false\n", a->why, sizeof(a->why))) == 0) {
				a->enable_blocked = 1;
				printf("nvidia_drm and nvidia_uvm autoloading is blocked while the VFs are enabled\n");
			} else {
				fprintf(stderr, "geforce-sriov: warning: cannot block module autoloading: %s\n", a->why);
			}
		}
	}
	for (i = 0; i < a->n; i++) {
		struct gs_card c, before;

		if (!a->cards[i].needs_enable)
			continue;
		gs_card_inspect(h->sys, &a->cards[i].v.pf, &c);
		before = c;
		a->rc = enable_pf(h, cfg, &a->cards[i].v.pf, a->cards[i].v.vfs, &c, a->o->enable_retry_ms ? a->o->enable_retry_ms : ENABLE_RETRY_MS,
				  &a->uncertain, a->why, sizeof(a->why));
		if (a->rc != GS_EXIT_OK) {
			char held[256];

			fprintf(stderr, "geforce-sriov: %s\n", a->why);
			a->rc = a->uncertain ? GS_EXIT_COLD_CYCLE : GS_EXIT_FAIL;
			/*
			 * sriov-manage that failed with the PF still on nvidia and no VF made nothing: the card is in the state the removal and
			 * rescan left it, which is known (a program holding the GPU makes it fail on unbindLock). The lock goes, a new activate
			 * finishes the run and no power cycle is asked for (rule 24b); a failure with another card state keeps it.
			 */
			gs_card_inspect(h->sys, &a->cards[i].v.pf, &c);
			if (!a->uncertain && c.present && strcmp(c.driver, "nvidia") == 0 && c.numvfs == 0) {
				if (!gpu_holder(h, held, sizeof(held)))
					held[0] = '\0';
				fprintf(stderr, "geforce-sriov: %s still has nvidia bound and no VF, so sriov-manage changed nothing%s%s. "
					"Stop what uses the GPU, then run: sudo geforce-sriov activate (no power-off is needed)\n", a->cards[i].v.pf.str,
					held[0] ? ": " : "", held);
				a->recoverable = 1;
			}
			return ACT_STOP;
		}
		a->changed = 1;
		a->cards[i].v.enable = 0;
		audio_after_enable(h, &before);
	}
	for (i = 0; i < a->n; i++) {
		struct gs_card c;

		gs_card_inspect(h->sys, &a->cards[i].v.pf, &c);
		if (vfs_ready(h, &a->cards[i].v, &c, a->why, sizeof(a->why))) {
			fprintf(stderr, "geforce-sriov: %s\nnvidia-vgpud and nvidia-vgpu-mgr were not restarted\n", a->why);
			a->rc = GS_EXIT_FAIL;
			return ACT_STOP;
		}
	}
	return ACT_GO;
}

/* The vfio module, which the daemons and the VFs need. */
static enum act_next step_vfio(struct activation *a)
{
	int r;

	if (!gs_module_loaded(a->h, "nvidia_vgpu_vfio")) {
		if ((r = gs_module_load(a->h, 0, "nvidia_vgpu_vfio", NULL, 0, a->why, sizeof(a->why)))) {
			if (r == -ETIMEDOUT)
				a->uncertain = 1;
			fprintf(stderr, "geforce-sriov: %s; nvidia-vgpud and nvidia-vgpu-mgr were not restarted%s.\n"
				"Install NVIDIA's vGPU host package so that `modprobe nvidia_vgpu_vfio` works, then\n"
				"run: sudo geforce-sriov activate\n", a->why, a->changed ? "; the changes made so far stay" : "");
			a->rc = a->uncertain ? GS_EXIT_COLD_CYCLE : a->changed ? GS_EXIT_FAIL : GS_EXIT_REFUSED;
			return ACT_STOP;
		}
		a->changed = 1;
	}
	return ACT_GO;
}

/*
 * The vGPU type table nvidia-vgpud reads at its restart below (src/typetable.c). One that cannot be generated stops the activation
 * before the daemons, with the cause said: nvidia-vgpud never serves NVIDIA's counts instead (`check --daemon-ready` refuses it too).
 * The VFs are enabled and nothing is half done, so the lock goes and an activate after the fix finishes the run.
 */
static enum act_next step_type_table(struct activation *a)
{
	if (!a->o->vgpu_config || !gs_type_table_apply(a->h, a->cfg, a->o->vgpu_config, a->nvidia_loaded, 0))
		return ACT_GO;
	a->recoverable = 1;
	a->rc = GS_EXIT_FAIL;
	return ACT_STOP;
}

/* NVIDIA's vGPU daemon registers the vGPU types. */
static enum act_next step_vgpud(struct activation *a)
{
	const struct gs_host *h = a->h;
	int r;

	/*
	 * The finish unit is ordered after NVIDIA's own units, which systemd started once, after the VFs (the finish unit wants them): nothing
	 * here starts them again. A manager that did not come up shows as VFs without vGPU types (finish_card names its journal), and a
	 * whole `activate` run then starts both daemons.
	 */
	if (a->o->stage == GS_STAGE_FINISH) {
		printf("nvidia-vgpud and nvidia-vgpu-mgr are started by their own units, after the VFs\n");
		return ACT_GO;
	}
	if ((r = daemon_restart(h, "nvidia-vgpud.service", &a->uncertain, a->why, sizeof(a->why)))) {
		if (r == -ETIMEDOUT)
			a->uncertain = 1;
		fprintf(stderr, "geforce-sriov: %s; nvidia-vgpu-mgr was not restarted\n", a->why);
		a->recoverable = 1;
		a->rc = a->uncertain ? GS_EXIT_COLD_CYCLE : GS_EXIT_FAIL;
		return ACT_STOP;
	}
	a->changed = 1;
	/* The first start since this run loaded the module: the types it registers stay until the module is loaded again. */
	if (a->nvidia_loaded)
		gs_type_table_mark_boot(h);
	/* A VM may have started since the preflight: vgpud restarted, nothing else changed yet. */
	if ((r = host_vgpu(h->sys, &a->vgpus))) {
		fprintf(stderr, "geforce-sriov: %s since the checks; nvidia-vgpud was restarted and nvidia-vgpu-mgr was not\n",
			r > 0 ? a->vgpus.first : "the VF list is unreadable");
		a->recoverable = 1;
		a->rc = GS_EXIT_FAIL;
		return ACT_STOP;
	}
	return ACT_GO;
}

/* NVIDIA's manager serves the VFs: started, and waited for until it is active. */
static enum act_next step_mgr(struct activation *a)
{
	int r;

	if (a->o->stage == GS_STAGE_FINISH)
		return ACT_GO;
	if ((r = daemon_start(a->h, "nvidia-vgpu-mgr.service", MGR_ACTIVE_WAIT_MS, &a->uncertain, a->why, sizeof(a->why)))) {
		if (r == -ETIMEDOUT)
			a->uncertain = 1;
		fprintf(stderr, "geforce-sriov: %s; no VF has its vGPU type yet\n", a->why);
		a->recoverable = 1;
		a->rc = a->uncertain ? GS_EXIT_COLD_CYCLE : GS_EXIT_FAIL;
		return ACT_STOP;
	}
	a->changed = 1;
	return ACT_GO;
}

/* The enable-window module block a run before this one left in place (the boot's first unit leaves it for the finish unit): 1 when it blocks. */
static int enable_block_held(const struct gs_host *h)
{
	char p[GS_PATH_MAX], *data;
	size_t len;
	int held;

	if (enable_block_path(h, p, sizeof(p)) || gs_read_whole(p, &data, &len, 4096))
		return 0;
	held = strncmp(data, "install ", 8) == 0;
	free(data);
	return held;
}
/* The module block of the enable window ends. */
static enum act_next step_release_enable_block(struct activation *a)
{
	int r;

	if (a->enable_blocked) {
		if ((r = enable_block_set(a->h, "# released by geforce-sriov after the enable window\n", a->why,
					  sizeof(a->why)))) {
			fprintf(stderr, "geforce-sriov: %s\nreleasing the module block failed\n", a->why);
			a->rc = GS_EXIT_FAIL;
			return ACT_STOP;
		}
		a->enable_blocked = 0;
	}
	return ACT_GO;
}

/* Each VF gets its type and its power state; then the device nodes and, last, host CUDA. */
static enum act_next step_finish_cards(struct activation *a)
{
	const struct gs_host *h = a->h;
	const struct gs_activate_opts *o = a->o;
	unsigned int i;
	int r;

	for (i = 0; i < a->n; i++) {
		if ((r = finish_card(h, a->cfg, o, &a->cards[i].v, o->types_wait_ms ? o->types_wait_ms : VF_TYPES_WAIT_MS))) {
			a->rc = r == GS_EXIT_COLD_CYCLE ? GS_EXIT_COLD_CYCLE : GS_EXIT_FAIL;
			/* A refusal wrote nothing: every GPU's state is known, so the lock is not needed and a new activate finishes the run. */
			a->recoverable |= r == GS_EXIT_REFUSED;
			return ACT_STOP;
		}
	}
	collect_vcards(a->cards, a->n, a->vc);
	/* NVIDIA's daemon has published its types now: a generated table it published fewer of is said once, as a warning that changes nothing. */
	gs_type_table_published(h, a->cfg, stderr, "geforce-sriov: warning: ");
	/* The core nodes exist before UVM is loaded, so that a failed host CUDA step still leaves them. */
	if (gs_module_loaded(h, "nvidia_vgpu_vfio"))
		device_nodes(h);
	/* Host CUDA last: UVM is loaded after every VF is configured. */
	if ((a->rc = host_cuda_load(h, a->cfg, &a->changed, &a->uncertain)))
		return ACT_STOP;
	return ACT_GO;
}

/*
 * The end of the boot's first unit (GS_STAGE_ENABLE), ordered before NVIDIA's daemons, which systemd starts next: the VFs are enabled,
 * nvidia_vgpu_vfio is loaded and the type table nvidia-vgpud reads is written, so every GPU's state is known and the lock goes. The
 * activating record stays until the finish unit ends the activation, so check reports NOT READY until then.
 */
static enum act_next act_enabled(struct activation *a)
{
	const struct gs_host *h = a->h;
	int r;

	if (window_release(h, a)) {
		a->uncertain = 1;
		return ACT_STOP;
	}
	/* The table just written is the one nvidia-vgpud's first start reads: nothing runs between this unit and the daemons. */
	if (a->nvidia_loaded)
		gs_type_table_mark_boot(h);
	if ((r = clear_marker(h))) {
		fprintf(stderr, "geforce-sriov: cannot remove the activation lock: %s\n", strerror(-r));
		a->rc = GS_EXIT_FAIL;
		return ACT_STOP;
	}
	a->guard = 0;
	printf("VFs enabled; NVIDIA's vGPU daemons start next, then %s finishes the activation\n", GS_UNIT_ACTIVATE_FINISH);
	a->rc = GS_EXIT_OK;
	return ACT_DONE;
}

/* Complete success: the activating record and the guard go, then the display returns. */
static enum act_next act_success(struct activation *a)
{
	const struct gs_host *h = a->h;
	const struct gs_config *cfg = a->cfg;
	const struct gs_activate_opts *o = a->o;
	int r;

	/*
	 * The VFs are up: the window step gives the root port's setting back (the PF, kept on, holds it awake). A write that did not finish
	 * leaves the port's setting unknown: uncertain state, exit 5, the guard stays, as on a stop.
	 */
	if (window_release(h, a)) {
		a->uncertain = 1;
		return ACT_STOP;
	}

	if ((r = clear_activating(h))) {
		fprintf(stderr, "geforce-sriov: cannot remove %s/" GS_ACTIVATING_NAME ": %s\n", h->run_dir, strerror(-r));
		a->rc = GS_EXIT_FAIL;
		return ACT_STOP;
	}
	a->activating = 0;
	if ((r = clear_marker(h))) {
		fprintf(stderr, "geforce-sriov: cannot remove the activation lock: %s\n", strerror(-r));
		a->rc = GS_EXIT_FAIL;
		return ACT_STOP;
	}
	a->guard = 0;
	/* Before the display manager returns and before the units ordered after this one start. */
	device_nodes(h);
	if (a->dm_stopped && dm_start(a))
		a->rc = GS_EXIT_FAIL;
	printf("activation finished\n");
	{
		int verdict = gs_check_vfs(h, cfg, o);

		if (a->rc == GS_EXIT_OK)
			a->rc = verdict;
	}
	return ACT_DONE;
}

/*
 * The stop path: release what a failed run still holds, give back what can be given back, and settle
 * the exit status and whether the guard stays.
 */
static void act_stop(struct activation *a)
{
	const struct gs_host *h = a->h;
	unsigned int i;

	/* Exit 5 means the guard is set. Whatever reported it, the guard is kept below. */
	if (a->rc == GS_EXIT_COLD_CYCLE)
		a->uncertain = 1;
	/* The window step's port setting goes back on every stop, a removal or rescan that was started included. */
	if (window_release(h, a))
		a->uncertain = 1;
	if (a->enable_blocked) {
		char w[256];

		if (enable_block_set(h, "# released by geforce-sriov after the enable window\n", w, sizeof(w)))
			fprintf(stderr, "geforce-sriov: warning: releasing the module block failed: %s\n", w);
		a->enable_blocked = 0;
	}
	/* An abort before any removal/unload/rescan gives the wake back and clears the guard. */
	if (!a->destructive) {
		for (i = 0; i < a->n; i++)
			if (a->cards[i].woke.pf.str[0])
				a->uncertain |= unwake(h, &a->cards[i].woke);
		if (a->guard && !a->uncertain && !clear_marker(h))
			a->guard = 0;
		/* Nothing destructive ran and the state is known: the record that marks a run in progress has nothing left to say. */
		if (!a->guard && !a->uncertain && a->activating && !clear_activating(h))
			a->activating = 0;
	}
	/*
	 * A daemon step that failed with every GPU's state known (no operation timed out): the VFs are enabled and nothing is half
	 * done, so the lock protects nothing. It goes, and a new activate finishes the run: no power cycle is asked for (rule 24b).
	 */
	if (a->destructive && a->recoverable && a->guard && !a->uncertain && !clear_marker(h))
		a->guard = 0;
	/* A write of the rollback that did not finish is uncertain state too: exit 5, with the guard set. */
	if (a->uncertain && !a->guard && !write_marker(h, a->bdfs, "stop"))
		a->guard = 1;
	if (a->dm_stopped)
		dm_start(a);
	if (a->destructive && !a->guard && !a->uncertain) {
		/* A refused unbindLock: nothing was unbound, so the guard was removed above. */
		fprintf(stderr, "geforce-sriov: activation stopped before it finished. The state of the GPUs is known, so the activation\n"
			"lock was removed. Fix the problem named above, then run: sudo geforce-sriov activate\n");
	} else if (a->destructive) {
		fprintf(stderr, "geforce-sriov: activation stopped after it had started to change the GPUs or NVIDIA's modules. %s\n%s\n",
			a->uncertain ? "An operation did not finish in time, so the state of the GPUs is uncertain. The activation lock stays set." :
				    "The activation lock stays set.", gs_recovery_msg);
	} else if (a->guard) {
		fprintf(stderr, "geforce-sriov: activation stopped; the activation lock stays set.\n%s\n", gs_recovery_msg);
	}
	if (a->activating)
		fprintf(stderr, "geforce-sriov: %s/" GS_ACTIVATING_NAME " stays, so `sudo geforce-sriov check` reports NOT READY until\n"
			"an activation finishes or the host reboots\n", h->run_dir);
	if (a->rc == GS_EXIT_OK)
		a->rc = a->uncertain ? GS_EXIT_COLD_CYCLE : GS_EXIT_FAIL;
	else if (a->changed && a->rc == GS_EXIT_REFUSED)
		a->rc = a->uncertain ? GS_EXIT_COLD_CYCLE : GS_EXIT_FAIL;
	if (a->uncertain)
		a->rc = GS_EXIT_COLD_CYCLE;
}

/* ---- the step list and the dry-run plan ----------------------------------- */

/*
 * One step of an activation between the quiesce and the success: its work, and what it adds to the dry-run plan (NULL:
 * nothing). A run executes the steps of act_order, and --dry-run prints the plan of the same steps in the same order.
 */
struct act_step {
	enum act_next (*run)(struct activation *);
	void (*plan)(const struct activation *);
};

static void plan_resize(const struct activation *a)
{
	for (unsigned int i = 0; i < a->n; i++) {
		const struct act_card *c = &a->cards[i];
		const char *what = c->needs_removal ? "remove and rescan the empty bus (bridge held awake, one rescan)" :
				   c->needs_enable ? "enable its VFs" : "keep its VFs";

		printf("  %s: %s; %s\n", c->v.pf.str, what, c->display ? "display selected" : "no display");
	}
}

static void plan_display_load(const struct activation *a)
{
	if (a->need_display)
		printf("  load nvidia_modeset gpu_allow=%s, then nvidia_drm modeset=1 fbdev=1 gpu_allow=%s\n", a->allow, a->allow);
}

static void plan_unload_enable(const struct activation *a)
{
	if (gs_module_loaded(a->h, "nvidia_drm") || gs_module_loaded(a->h, "nvidia_modeset"))
		printf("  unload nvidia_drm, then nvidia_modeset (only while no affected GPU has VFs)\n");
	else
		plan_display_load(a);
	for (unsigned int i = 0; i < a->n; i++)
		if (a->cards[i].needs_removal || a->cards[i].needs_enable)
			printf("  %s: %s -e %s\n", a->cards[i].v.pf.str, a->cfg->sriov_manage, a->cards[i].v.pf.str);
}

static void plan_vfio(const struct activation *a)
{
	if (!gs_module_loaded(a->h, "nvidia_vgpu_vfio"))
		printf("  modprobe nvidia_vgpu_vfio\n");
}

static void plan_type_table(const struct activation *a)
{
	if (!a->o->vgpu_config)
		return;
	printf("  write the vGPU type table nvidia-vgpud reads: NVIDIA's list without the types larger than the GPUs' memory, each count "
	       "scaled to the GPU; stop here when it cannot be generated\n");
}

static void plan_vgpud(const struct activation *a)
{
	(void)a;
	printf("  systemctl restart nvidia-vgpud.service\n");
}

static void plan_mgr(const struct activation *a)
{
	(void)a;
	printf("  systemctl restart nvidia-vgpu-mgr.service, then wait until it is active\n");
}

static void plan_finish_cards(const struct activation *a)
{
	for (unsigned int i = 0; i < a->n; i++) {
		const struct gs_vgpu_card *k = &a->cards[i].v;

		plan_mode_kept(k);
		/* The boot activation sets mixed-size mode before any type (mixed_mode_set()): every VF to type 0, the mode, the read-back. */
		if (a->o->boot && k->mixed)
			printf("  %s: every VF to type 0, then nvidia-smi vgpu -shm 1, then read back 'vGPU Heterogeneous Mode : Enabled'\n", k->pf.str);
		for (unsigned int j = 0, lim = gs_vgpu_card_usable(k, k->nvf ? k->nvf : a->cards[i].vfs); j < lim; j++)
			printf("  %s: VF %u: echo %u > nvidia/current_vgpu_type when a VM names the VF, echo on > power/control, read back on and active\n",
			       k->pf.str, j, k->vf_type[j]);
	}
	if (a->cfg->host_cuda)
		printf("  modprobe nvidia_uvm (after every VF is configured)\n");
	printf("  nvidia-modprobe, for each device node of a loaded NVIDIA module that does not exist\n");
}

/* The boot GPU's firmware framebuffer with the display off: released before the removal, and nothing takes the screen over. */
static void plan_handoff(const struct activation *a)
{
	for (unsigned int i = 0; i < a->n; i++)
		if (a->cards[i].fb_release && !a->cards[i].display)
			printf("  %s: write a note to the screen (/dev/tty0), then unbind its firmware framebuffer before the removal (the host display is off, "
			       "so the screen keeps the note until the next boot)\n", a->cards[i].v.pf.str);
}

static const struct act_step act_steps[GS_STEP_COUNT] = {
	[GS_STEP_WAKE] = { step_wake, NULL },
	[GS_STEP_LIVEPATCH] = { step_livepatch, NULL },
	[GS_STEP_HANDOFF] = { step_handoff, plan_handoff },
	[GS_STEP_UVM_UNLOAD] = { step_uvm_unload, NULL },
	[GS_STEP_LOAD_NVIDIA] = { step_load_nvidia, NULL },
	[GS_STEP_RELEASE_UNSELECTED] = { step_release_unselected, NULL },
	[GS_STEP_DISPLAY_LOAD] = { step_display_load, NULL },
	[GS_STEP_RESIZE] = { act_resize, plan_resize },
	[GS_STEP_UNLOAD_ENABLE] = { act_unload_enable, plan_unload_enable },
	[GS_STEP_VFIO] = { step_vfio, plan_vfio },
	[GS_STEP_TYPE_TABLE] = { step_type_table, plan_type_table },
	[GS_STEP_VGPUD] = { step_vgpud, plan_vgpud },
	[GS_STEP_MGR] = { step_mgr, plan_mgr },
	[GS_STEP_DISPLAY_RELOAD] = { step_display_load, plan_display_load },
	[GS_STEP_RELEASE_ENABLE_BLOCK] = { step_release_enable_block, NULL },
	[GS_STEP_FINISH_CARDS] = { step_finish_cards, plan_finish_cards },
};

/* The order a run executes the steps in: nvidia loads before the empty-bus removal, the daemons start after the VF enable. */
static const enum gs_act_step act_order[] = {
	GS_STEP_WAKE, GS_STEP_LIVEPATCH, GS_STEP_HANDOFF, GS_STEP_UVM_UNLOAD, GS_STEP_LOAD_NVIDIA, GS_STEP_RELEASE_UNSELECTED,
	GS_STEP_DISPLAY_LOAD, GS_STEP_RESIZE, GS_STEP_UNLOAD_ENABLE, GS_STEP_VFIO, GS_STEP_TYPE_TABLE, GS_STEP_VGPUD, GS_STEP_MGR,
	GS_STEP_DISPLAY_RELOAD, GS_STEP_RELEASE_ENABLE_BLOCK, GS_STEP_FINISH_CARDS, GS_STEP_END
};
/* The first step that needs NVIDIA's daemons, where the boot units split act_order (enum gs_act_stage); the type table is written before it. */
#define ACT_DAEMONS_STEP GS_STEP_VGPUD

/* --dry-run: every check passed; print the plan of the steps, in their order, and stop. */
static enum act_next act_dry_run(struct activation *a)
{
	if (!a->o->dry_run)
		return ACT_GO;
	if (a->need_display)
		display_allowlist(a->h, a->cfg, a->vc, a->n, a->allow, sizeof(a->allow));
	printf("dry run: every check passed; activation would run, in this order:\n");
	for (const enum gs_act_step *s = act_order; *s != GS_STEP_END; s++)
		if (act_steps[*s].plan)
			act_steps[*s].plan(a);
	if (a->need_display && a->stop_dm)
		printf("  systemctl stop, then start %s\n", a->plan.manager_unit);
	a->rc = GS_EXIT_OK;
	return ACT_DONE;
}

/*
 * A display manager that is not running after a successful manual activation is started: it may have failed at boot while the GPUs
 * were down (systemd stops retrying), or have been left stopped by a failed dependency. Not at boot: the manager is ordered after
 * the boot unit, which would wait for itself. Only for a host where a selected card draws the desktop (gs_card_drives_desktop()).
 */
static void dm_resume(const struct gs_host *h, const struct gs_config *cfg)
{
	char unit[128], why[160];
	int active;

	if (!gs_selected_drives_desktop(h->sys, cfg) || !h->run ||
	    gs_display_manager(h, unit, sizeof(unit), &active, why, sizeof(why)) || active)
		return;
	{
		const char *cat[] = { "systemctl", "cat", unit, NULL };
		const char *reset[] = { "systemctl", "reset-failed", unit, NULL };
		const char *start[] = { "systemctl", "start", unit, NULL };

		if (gs_host_run(h, cat, GS_CAPTURE_TIMEOUT_MS))
			return;
		gs_host_run(h, reset, GS_CAPTURE_TIMEOUT_MS);
		printf("%s was not running; systemctl start %s\n", unit, unit);
		if (gs_host_run(h, start, GS_MODULE_DEADLINE_MS))
			fprintf(stderr, "geforce-sriov: systemctl start %s failed; the GPUs are up, start the display manager by hand\n", unit);
	}
}

int gs_activate(const struct gs_host *h, const struct gs_config *cfg, const struct gs_activate_opts *o)
{
	/* The phases before the steps and the one after; the steps between are act_order. Each goes on only when the one before it said so. */
	static enum act_next (*const head[])(struct activation *) = { act_begin, act_preflight, act_dry_run, act_quiesce };
	struct activation *a = calloc(1, sizeof(*a));
	struct gs_host hl;
	enum act_next next = ACT_GO;
	int rc;

	if (!a)
		return GS_EXIT_FAIL;
	/* No VF is enabled while activation plans: the window rule may size the VF BARs as the kernel does (include/gs_window.h). A dry run writes nothing. */
	gs_win_probe_allow(!o->dry_run);
	/* The build record activation judges: the one the options name, else the host's. */
	hl = *h;
	if (o->build)
		hl.build = o->build;
	a->h = &hl;
	a->cfg = cfg;
	a->o = o;
	a->ari_eff = cfg->ari;
	a->stop_dm = o->stop_display_manager;
	for (size_t k = 0; next == ACT_GO && k < sizeof(head) / sizeof(head[0]); k++)
		next = head[k](a);
	/* The finish stage takes over the enable window's module block the first unit left. */
	if (next == ACT_GO && o->stage == GS_STAGE_FINISH)
		a->enable_blocked = enable_block_held(&hl);
	/* The boot units split act_order where NVIDIA's daemons are needed: the first runs the steps before ACT_DAEMONS_STEP, the finish unit the rest. */
	{
		const enum gs_act_step *split = act_order, *s;

		while (*split != ACT_DAEMONS_STEP)
			split++;
		for (s = o->stage == GS_STAGE_FINISH ? split : act_order;
		     next == ACT_GO && *s != GS_STEP_END && !(o->stage == GS_STAGE_ENABLE && s == split); s++)
			next = act_steps[*s].run(a);
	}
	if (next == ACT_GO)
		next = o->stage == GS_STAGE_ENABLE ? act_enabled(a) : act_success(a);
	if (next == ACT_STOP)
		act_stop(a);
	if (a->dm_stopped)
		dm_start(a); /* any other way out that left it stopped */
	rc = a->rc;
	gs_win_probe_allow(0);
	/* A VF a running VM holds gets the new cap from the keeper after that VM stops, so the keeper starts then too. */
	if ((rc == GS_EXIT_OK || a->held_only) && !o->dry_run && o->stage != GS_STAGE_ENABLE)
		keeper_watch(&hl, cfg);
	if (rc == GS_EXIT_OK && !o->dry_run && !o->boot) {
		/* A boot unit that failed earlier stays failed after the run that recovered the GPUs (the lock, not that flag, gates the display manager). */
		const char *reset[] = { "systemctl", "reset-failed", GS_UNIT_ACTIVATE, GS_UNIT_ACTIVATE_FINISH, NULL };

		if (hl.run && a->changed)
			gs_host_run(&hl, reset, GS_CAPTURE_TIMEOUT_MS);
		dm_resume(&hl, cfg);
	}
	free(a->cards);
	free(a);
	return rc;
}

/* ---- check --daemon-ready and the commands -------------------------------- */

/* `retype VF` on the live host: the lock, the config, then gs_repair_vf(). */
int gs_cmd_repair_vf(const char *vf)
{
	struct gs_config cfg;
	int r;

	if ((r = gs_lock()))
		return r;
	if ((r = load_live_config(gs_config_path(), &cfg)))
		return r;
	return gs_repair_vf(&gs_host_live, &cfg, vf);
}

/* `retype` on the live host: the lock (a busy lock means an activation or another command is changing the VFs: nothing to do), the config. */
int gs_cmd_retype(void)
{
	struct gs_config cfg;
	int r;

	if ((r = gs_lock()))
		return r == GS_EXIT_LOCKED ? GS_EXIT_OK : r;
	if ((r = load_live_config(gs_config_path(), &cfg)))
		return r;
	return cfg.nbdfs ? gs_retype(&gs_host_live, &cfg) : GS_EXIT_OK;
}

int gs_cmd_activate(const struct gs_activate_opts *in)
{
	struct gs_activate_opts o = *in;
	struct gs_config cfg;
	char prog[GS_PATH_MAX];
	int r;

	if ((r = gs_lock()))
		return r;
	if (o.clear_guard) {
		char path[GS_PATH_MAX], *data, boot[64] = "", *line, *save = NULL;
		size_t len;

		if (gs_pathf(path, sizeof(path), "%s/" GS_ATTEMPT_NAME, GS_STATE_DIR)) {
			fprintf(stderr, "geforce-sriov: the activation lock path is too long\n");
			return GS_EXIT_FAIL;
		}
		if (gs_read_whole(path, &data, &len, 4096)) {
			printf("activation lock %s is not set\n", path);
			return GS_EXIT_OK;
		}
		printf("activation lock %s:\n%s", path, data);
		/* Without this boot's ID the attempt cannot be shown to be from an earlier boot: the guard stays. */
		if (gs_boot_id(boot, sizeof(boot)) || !boot[0]) {
			free(data);
			fprintf(stderr, "geforce-sriov: the ID of this boot cannot be read, so the unfinished attempt cannot be shown to be\n"
				"from an earlier boot. The activation lock stays.\n%s\n", gs_recovery_msg);
			return GS_EXIT_COLD_CYCLE;
		}
		for (line = strtok_r(data, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
			if (strncmp(line, "boot_id=", 8) == 0 && strcasecmp(line + 8, boot) == 0) {
				free(data);
				fprintf(stderr, "geforce-sriov: the unfinished attempt is from this boot, so the activation lock stays.\n%s\n",
					gs_recovery_msg);
				return GS_EXIT_COLD_CYCLE;
			}
		}
		free(data);
		if (clear_marker(&gs_host_live)) {
			fprintf(stderr, "geforce-sriov: cannot remove %s\n", path);
			return GS_EXIT_FAIL;
		}
		printf("Activation lock cleared. Make sure the machine was powered off and on since the failure, then run: sudo geforce-sriov activate\n");
		return GS_EXIT_OK;
	}
	if ((r = load_live_config(gs_config_path(), &cfg)))
		return r;
	if (gs_find_program("systemctl", prog, sizeof(prog))) {
		fprintf(stderr, "geforce-sriov: refused, nothing changed: systemctl not found in /usr/sbin:/usr/bin:/sbin:/bin\n");
		return GS_EXIT_REFUSED;
	}
	o.interactive = isatty(STDIN_FILENO) && isatty(STDOUT_FILENO);
	o.in_fd = STDIN_FILENO;
	o.plugin = gs_plugin_link();
	o.vgpu_config = GS_VGPU_CONFIG;
	return gs_activate(&gs_host_live, &cfg, &o);
}

/* A module load of the early unit that timed out: exit 5, with the guard set as exit 5 promises. */
static void livepatch_guard(const struct gs_host *h, const char *bdfs)
{
	int r = write_marker(h, bdfs, "livepatch");

	if (r)
		fprintf(stderr, "geforce-sriov: cannot write the activation lock: %s\n", strerror(-r));
	else
		fprintf(stderr, "geforce-sriov: the activation lock is set, so activation does not run until it is cleared.\n%s\n", gs_recovery_msg);
}

/*
 * The boot step: load the livepatch before udev lets nvidia bind. No removal, no rescan,
 * no deferral. With load_driver (the first step of the activate unit, after udev's coldplug) it
 * waits for udev's queue, then modprobes nvidia once the livepatch is verified enabled with its
 * transition complete: a driver the user gave a card (bound, or a driver_override) is already in
 * place by then, and the autoload alias override still keeps nvidia_drm from probing a selected
 * PF before activation. Idempotent when the livepatch is already loaded with the requested
 * parameters; `geforce_sriov.skip` skips it. The release of an unselected GPU that NVIDIA's driver
 * cannot start is a step of activation (act_power_load), after its last load of nvidia.
 */
int gs_cmd_livepatch(const struct gs_livepatch_opts *o)
{
	struct gs_livepatch_plan lp;
	struct gs_addr both[2 * GS_CFG_MAX_BDFS];
	struct gs_build bb;
	char allbdfs[GS_BDF_LIST_STR_SIZE];
	struct gs_host fixture;
	const struct gs_host *h = o->host ? o->host : &gs_host_live;
	struct gs_config cfg;
	char p[GS_PATH_MAX], why[512];
	int r;

	if (h->system && (r = gs_lock()))
		return r;
	if (o->sysroot) {
		fixture = *h;
		fixture.sys = o->sysroot;
		/* Another sysfs tree is not the real system: its config is read as given. */
		fixture.system = 0;
		h = &fixture;
	}
	if (h->system) {
		if ((r = load_live_config(o->config_path ? o->config_path : gs_config_path(), &cfg)))
			return r;
	} else {
		char err[512];

		if (gs_config_load(o->config_path ? o->config_path : gs_config_path(), &cfg, err, sizeof(err))) {
			fprintf(stderr, "geforce-sriov: config: %s\n", err);
			return GS_EXIT_REFUSED;
		}
		if (cfg.nbdfs == 0) {
			fprintf(stderr, "geforce-sriov: no GPU is set up for VMs yet. Run: sudo geforce-sriov setup\n");
			return GS_EXIT_REFUSED;
		}
	}
	if (gs_cmdline_skip(h->proc)) {
		printf("geforce_sriov.skip is on the kernel command line: the livepatch and nvidia are not loaded\n"
		       "and nothing changes. This boot has no NVIDIA driver; run `modprobe nvidia` if it is needed\n");
		return GS_EXIT_OK;
	}
	if (gs_pathf(p, sizeof(p), "%s/" GS_ATTEMPT_NAME, h->state_dir)) {
		fprintf(stderr, "geforce-sriov: the activation lock path is too long\n");
		return GS_EXIT_COLD_CYCLE;
	}
	if (gs_exists(p)) {
		if (!guard_from_previous_boot(h, p)) {
			fprintf(stderr, "geforce-sriov: activation lock %s is set: an earlier activation did not finish. Nothing done.\n%s\n", p,
				gs_recovery_msg);
			return GS_EXIT_COLD_CYCLE;
		}
		printf("activation lock %s is from a previous boot; loading %s, the lock remains set\n", p,
		       o->load_driver ? "the livepatch and nvidia" : "the livepatch only");
	}
	if (cfg.ari != GS_SW_OFF && gs_cmdline_noari(h->proc)) {
		printf("kernel command line has pci=noari: loading %s with ari=0\n", GS_MODULE_NAME);
		cfg.ari = GS_SW_OFF;
	}
	gs_livepatch_plan(h->sys, &cfg, gs_build_judged(h->build, 0, &bb), &lp);
	if (lp.needed && (gs_pathf(p, sizeof(p), "%s/kernel/livepatch", h->sys) || !gs_exists(p))) {
		fprintf(stderr, "geforce-sriov: refused, nothing changed: the kernel has no livepatch support (CONFIG_LIVEPATCH)\n");
		return GS_EXIT_REFUSED;
	}
	/*
	 * The module's first act is a config write to every listed card, so a card that is not the one that was
	 * selected is found out before it loads: nothing is written to it, and the module is not loaded.
	 */
	if ((r = gs_selection_verify(h, &cfg, NULL)))
		return r;
	memcpy(both, lp.pfs, lp.npfs * sizeof(lp.pfs[0]));
	memcpy(both + lp.npfs, lp.bw_pfs, lp.nbw * sizeof(lp.bw_pfs[0]));
	gs_addr_list_str(both, lp.npfs + lp.nbw, allbdfs, sizeof(allbdfs));
	if (lp.needed) {
		struct gs_config lpcfg = cfg;

		r = ensure_livepatch(h, &lpcfg, &lp);
		if (r == GS_EXIT_COLD_CYCLE)
			livepatch_guard(h, allbdfs);
		if (r)
			return r;
	} else {
		printf("no selected GPU needs the livepatch\n");
	}
	if (o->load_driver) {
		struct gs_module_state m;

		gs_read_module_state(h->sys, &m);
		if (lp.needed && (!m.lp_present || m.lp_enabled != 1 || m.lp_transition != 0)) {
			fprintf(stderr, "geforce-sriov: refused, nvidia was not loaded: livepatch %s is %s (enabled=%u transition=%u), not present and enabled\n",
				GS_MODULE_NAME, m.lp_present ? "present but not ready" : "not present", m.lp_enabled,
				m.lp_transition);
			return GS_EXIT_REFUSED;
		}
		if (!gs_module_loaded(h, "nvidia"))
			gs_udev_settle(h);
		if (gs_module_loaded(h, "nvidia")) {
			printf("nvidia is already loaded; not loading it again\n");
		} else if ((r = gs_module_load(h, 0, "nvidia", NULL, 0, why, sizeof(why)))) {
			fprintf(stderr, "geforce-sriov: nvidia: %s\n", why);
			if (r == -ETIMEDOUT)
				livepatch_guard(h, allbdfs);
			return r == -ETIMEDOUT ? GS_EXIT_COLD_CYCLE : GS_EXIT_FAIL;
		} else {
			printf("nvidia loaded after the livepatch\n");
			/* What the load itself raised in udev (rules on NVIDIA's module or devices) ends before activation starts. */
			gs_udev_settle(h);
		}
	}
	if (lp.needed)
		printf("livepatch %s loaded for %s%s%s; activation does the rest\n", GS_MODULE_NAME, lp.bdfs,
		       lp.bdfs[0] && lp.bw_bdfs[0] ? ", " : "", lp.bw_bdfs);
	return GS_EXIT_OK;
}
