// SPDX-License-Identifier: MIT
/*
 * install and uninstall.
 *
 * install copies the built tree into DESTDIR+prefix (staging: nothing else),
 * or into the live system, where it also registers the module source with
 * DKMS, enables the boot units when a device is selected, and runs the driver
 * step (geforce-sriov-driver) unless --driver=skip is given; that step is the
 * only place NVIDIA's own files are rebuilt or replaced, and it keeps its own
 * backup. install never starts a unit or touches a device. Every file it writes
 * is recorded with its SHA-256 in GS_MANIFEST; uninstall removes only recorded
 * files whose hash still matches.
 */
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

#include "gs_bundle.h"
#include "gs_guesttools.h"
#include "gs_lifecycle.h"
#include "gs_plan.h"
#include "gs_internal.h"
#include "gs_typetable.h"

#define DKMS_SRC "/usr/src/" GS_DKMS_NAME "-" GS_VERSION
#define VGPUD_DROPIN_DIR UNIT_DIR "/nvidia-vgpud.service.d"
#define VGPUD_DROPIN VGPUD_DROPIN_DIR "/" GS_VGPUD_DROPIN_NAME

struct entry *gs_manifest_find(struct manifest *m, char type, const char *path)
{
	for (unsigned int i = 0; i < m->n; i++)
		if (m->e[i].type == type && strcmp(m->e[i].path, path) == 0)
			return &m->e[i];
	return NULL;
}

int gs_manifest_add(struct manifest *m, char type, const char *sha, const char *path)
{
	struct entry *e = gs_manifest_find(m, type, path);

	if (!e) {
		if (m->n == MAX_ENTRIES)
			return -ENOSPC;
		e = &m->e[m->n++];
	}
	e->type = type;
	snprintf(e->sha, sizeof(e->sha), "%s", sha);
	snprintf(e->path, sizeof(e->path), "%s", path);
	return 0;
}

void gs_manifest_drop(struct manifest *m, struct entry *e)
{
	memmove(e, e + 1, (size_t)(&m->e[m->n] - (e + 1)) * sizeof(*e));
	m->n--;
}

/*
 * Lines "f <sha256> <path>", "d - <path>" and "l <target> <path>", and for NVIDIA's libraries "v <package> <path>", "b <digest> <path>"
 * and "s <sets> <path>" (src/nvlibs.c). A missing file is an empty manifest.
 */
int gs_manifest_load(const char *file, struct manifest *m)
{
	char *data, *line, *save = NULL;
	size_t len;
	int r = gs_read_whole(file, &data, &len, 1 << 20);

	m->n = 0;
	if (r == -ENOENT)
		return 0;
	if (r)
		return r;
	for (line = strtok_r(data, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
		char type, sha[GS_LINK_MAX], path[GS_PATH_MAX];

		if (sscanf(line, "%c %255s %4095s", &type, sha, path) != 3 || !type || !strchr("fdlvbs", type) || gs_validate_abs_path(path) ||
		    gs_manifest_add(m, type, sha, path)) {
			free(data);
			return -EINVAL;
		}
	}
	free(data);
	return 0;
}

int gs_manifest_save(const char *file, const struct manifest *m)
{
	size_t cap = (size_t)m->n * (GS_PATH_MAX + GS_LINK_MAX + 8) + 1, off = 0;
	char *buf = malloc(cap);
	int r;

	if (!buf)
		return -ENOMEM;
	for (unsigned int i = 0; i < m->n; i++) {
		int n = snprintf(buf + off, cap - off, "%c %s %s\n", m->e[i].type, m->e[i].sha, m->e[i].path);

		if (n < 0 || (size_t)n >= cap - off) {
			free(buf);
			return -EOVERFLOW;
		}
		off += (size_t)n;
	}
	r = gs_write_file_atomic(file, buf, off, 0644);
	free(buf);
	return r;
}

enum owned gs_manifest_owns(const char *path, const char *want)
{
	char sha[65];

	if (gs_sha256_file(path, sha))
		return gs_exists(path) ? OWN_UNREADABLE : OWN_ABSENT;
	return strcmp(sha, want) == 0 ? OWN_YES : OWN_CHANGED;
}

/* ---- install ------------------------------------------------------------ */

/* Only characters that systemd passes through literally in ExecStart=/Environment=. */
static int unit_safe(const char *s)
{
	for (; *s; s++) {
		char c = *s;

		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
		      c == '/' || c == '.' || c == '_' || c == '+' || c == '-'))
			return 0;
	}
	return 1;
}

/* 1 and the offending prefix in out when an existing component of path is a symlink. */
static int symlink_component(const char *path, char *out, size_t len)
{
	char buf[GS_PATH_MAX];
	struct stat st;
	size_t i, n;

	if (gs_pathf(buf, sizeof(buf), "%s", path))
		return 0;
	n = strlen(buf);
	for (i = 1; i <= n; i++) {
		if (buf[i] != '/' && buf[i] != '\0')
			continue;
		buf[i] = '\0';
		if (lstat(buf, &st) == 0 && S_ISLNK(st.st_mode)) {
			gs_copy(out, len, buf);
			return 1;
		}
		if (i < n)
			buf[i] = '/';
	}
	return 0;
}

/* mkdir -p below destdir, recording every directory this run creates. */
static int make_dirs(struct ctx *x, const char *target_dir)
{
	char buf[GS_PATH_MAX], full[GS_PATH_MAX];
	size_t i, len;

	if (gs_pathf(buf, sizeof(buf), "%s", target_dir))
		return -ENAMETOOLONG;
	len = strlen(buf);
	for (i = 1; i <= len; i++) {
		if (buf[i] != '/' && buf[i] != '\0')
			continue;
		buf[i] = '\0';
		if (gs_pathf(full, sizeof(full), "%s%s", x->destdir, buf))
			return -ENAMETOOLONG;
		if (mkdir(full, 0755) == 0) {
			x->written = 1;
			if (gs_manifest_add(&x->m, 'd', "-", buf))
				return -ENOSPC;
		} else if (errno != EEXIST) {
			return -errno;
		}
		/* Staging never follows a link out of DESTDIR (e.g. etc -> /etc). */
		if (x->destdir[0]) {
			struct stat st;

			if (lstat(full, &st) < 0)
				return -errno;
			if (!S_ISDIR(st.st_mode)) {
				fprintf(stderr, "geforce-sriov: %s is not a directory (symbolic links are not followed when staging)\n",
					full);
				return -ELOOP;
			}
		}
		if (i < len)
			buf[i] = '/';
	}
	return 0;
}

/*
 * An existing file at target that no earlier install recorded is never taken over, whatever it holds:
 * uninstall would remove it. -EEXIST with the reason printed, or 0.
 */
static int unowned(struct ctx *x, const char *target)
{
	char full[GS_PATH_MAX];

	if (gs_pathf(full, sizeof(full), "%s%s", x->destdir, target))
		return -ENAMETOOLONG;
	if (!gs_exists(full) || gs_manifest_find(&x->m, 'f', target))
		return 0;
	fprintf(stderr, "geforce-sriov: %s exists and was not installed by geforce-sriov; move it away first\n", full);
	return -EEXIST;
}

int gs_install_dirs(struct ctx *x, const char *dir)
{
	return make_dirs(x, dir);
}

static int put(struct ctx *x, const char *target, const void *data, size_t len, mode_t mode)
{
	char full[GS_PATH_MAX], dir[GS_PATH_MAX], sha[65];
	char *slash;
	int r;

	if (gs_pathf(dir, sizeof(dir), "%s", target))
		return -ENAMETOOLONG;
	slash = strrchr(dir, '/');
	if (slash && slash != dir) {
		*slash = '\0';
		if ((r = make_dirs(x, dir)))
			return r;
	}
	if (gs_pathf(full, sizeof(full), "%s%s", x->destdir, target))
		return -ENAMETOOLONG;
	if ((r = unowned(x, target)))
		return r;
	gs_sha256_buf(data, len, sha);
	if (gs_exists(full)) {
		struct stat st;
		char have[65];

		/* Already in place with the same content, mode and owner: leave it alone. */
		if (gs_sha256_file(full, have) == 0 && strcmp(have, sha) == 0 && lstat(full, &st) == 0 &&
		    S_ISREG(st.st_mode) && (st.st_mode & 07777) == mode && st.st_uid == geteuid()) {
			printf("unchanged %s%s\n", x->destdir, target);
			return gs_manifest_add(&x->m, 'f', sha, target);
		}
	}
	/*
	 * The copy this replaces stays reachable as <target>.gs-prev (a hard link to the old inode, which the atomic write leaves alone) until the
	 * run is past the point where it can roll back: a failed run puts it back (gs_install_state_rollback), a finished one drops it.
	 */
	if (gs_exists(full)) {
		char prev[GS_PATH_MAX];

		if (!gs_pathf(prev, sizeof(prev), "%s" GS_PREV_SUFFIX, full)) {
			unlink(prev);
			(void)!link(full, prev);
		}
	}
	if ((r = gs_write_file_atomic(full, data, len, mode)))
		return r;
	x->written = x->files = 1;
	printf("installed %s%s\n", x->destdir, target);
	return gs_manifest_add(&x->m, 'f', sha, target);
}

int gs_install_put(struct ctx *x, const char *target, const void *data, size_t len, mode_t mode)
{
	return put(x, target, data, len, mode);
}

int gs_install_link(struct ctx *x, const char *target, const char *to)
{
	char full[GS_PATH_MAX], have[GS_LINK_MAX];
	struct entry *e = gs_manifest_find(&x->m, 'l', target);
	ssize_t n;

	if (strlen(to) >= sizeof(have) || strchr(to, ' ') || gs_pathf(full, sizeof(full), "%s%s", x->destdir, target))
		return -ENAMETOOLONG;
	n = readlink(full, have, sizeof(have) - 1);
	if (n > 0) {
		have[n] = '\0';
		if (strcmp(have, to) == 0)
			return gs_manifest_add(&x->m, 'l', to, target);
	}
	if (gs_exists(full)) {
		/* Only the link this package made, still as it made it, is replaced. */
		if (!e || n <= 0 || strcmp(have, e->sha) != 0) {
			fprintf(stderr, "geforce-sriov: %s exists and was not installed by geforce-sriov; move it away first\n", full);
			return -EEXIST;
		}
		if (unlink(full))
			return -errno;
	}
	if (symlink(to, full))
		return -errno;
	x->written = x->files = 1;
	printf("linked %s -> %s\n", full, to);
	return gs_manifest_add(&x->m, 'l', to, target);
}

int gs_install_copy(struct ctx *x, const char *src, const char *target, mode_t mode)
{
	char *data;
	size_t len;
	int r = gs_read_whole(src, &data, &len, 256u << 20);

	if (r)
		return r;
	r = put(x, target, data, len, mode);
	free(data);
	return r;
}

/* Copy a template, replacing every @NAME@ from the table. */
static int put_template(struct ctx *x, const char *src, const char *target, const char *const *subst, mode_t mode)
{
	char *data, *out;
	size_t len, cap, off = 0;
	int r = gs_read_whole(src, &data, &len, 1 << 20);

	if (r)
		return r;
	cap = len + 8 * GS_PATH_MAX;
	out = malloc(cap);
	if (!out) {
		free(data);
		return -ENOMEM;
	}
	for (size_t i = 0; i < len;) {
		size_t k;

		for (k = 0; subst[k]; k += 2) {
			size_t n = strlen(subst[k]);

			if (len - i >= n && memcmp(data + i, subst[k], n) == 0)
				break;
		}
		if (subst[k]) {
			size_t vn = strlen(subst[k + 1]);

			if (off + vn >= cap)
				goto overflow;
			memcpy(out + off, subst[k + 1], vn);
			off += vn;
			i += strlen(subst[k]);
		} else {
			if (off + 1 >= cap)
				goto overflow;
			out[off++] = data[i++];
		}
	}
	free(data);
	/* An unreplaced @NAME@ placeholder would ship a broken unit. */
	for (size_t i = 0; i + 1 < off; i++) {
		if (out[i] == '@' && out[i + 1] >= 'A' && out[i + 1] <= 'Z') {
			free(out);
			return -EINVAL;
		}
	}
	r = put(x, target, out, off, mode);
	free(out);
	return r;
overflow:
	free(data);
	free(out);
	return -EOVERFLOW;
}

static int migrate_file(struct ctx *x, const char *target, int *kept, const char *why);
static int put_identities(struct ctx *x, const char *sys, const struct gs_config *cfg, int refresh, int *changed);
static int install_select_live(const struct gs_install_opts *o, const char *bindir);

/* The registry dwords, as the modprobe option of NVreg_RegistryDwords carries them: 1 when the value names GS_REGISTRY_ITEM. */
static int registry_value_has(const char *value)
{
	char v[512], *save = NULL;

	gs_copy(v, sizeof(v), value);
	for (char *k = strtok_r(v, "\"; \t", &save); k; k = strtok_r(NULL, "\"; \t", &save))
		if (strcmp(k, GS_REGISTRY_ITEM) == 0)
			return 1;
	return 0;
}

/*
 * What the `options nvidia` lines of the file at path say about NVreg_RegistryDwords: 1 when one names the key, -1 when one sets it
 * without, else 0. *per_device is 1 when one sets NVreg_RegistryDwordsPerDevice.
 */
static int registry_file(const char *path, int *per_device)
{
	char *data, *line, *save = NULL;
	size_t len;
	int found = 0;

	*per_device = 0;
	if (gs_read_whole(path, &data, &len, 1 << 20))
		return 0;
	for (line = strtok_r(data, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
		char *rest = NULL, *t = strtok_r(line, " \t\r", &rest);

		if (!t || strcmp(t, "options") != 0 || !(t = strtok_r(NULL, " \t\r", &rest)) || strcmp(t, "nvidia") != 0)
			continue;
		while ((t = strtok_r(NULL, " \t\r", &rest))) {
			if (strncmp(t, "NVreg_RegistryDwords=", 21) == 0) {
				if (registry_value_has(t + 21))
					found = 1;
				else if (!found)
					found = -1;
			} else if (strncmp(t, "NVreg_RegistryDwordsPerDevice=", 30) == 0) {
				*per_device = 1;
			}
		}
	}
	free(data);
	return found;
}

/*
 * What the registry file holds: the Blackwell dword when a Blackwell card is selected or present on the bus and no other modprobe.d
 * file already carries it (covered names that file), and the scheduler line of the config (src/scheduler.c; "" for NVIDIA's default).
 */
struct registry_plan {
	int want;
	char covered[GS_PATH_MAX];
	char sched[GS_CFG_MAX_BDFS * (GS_BDF_STR_SIZE + 32) + 64];
};

/*
 * The registry plan of a host, before anything is written (sys NULL: no bus to read, so no Blackwell dword). NVIDIA's module
 * attaches no Blackwell card without the key, selected or not. A modprobe.d file that sets NVreg_RegistryDwords without the key
 * would override ours (the last option wins), so it refuses with GS_EXIT_REFUSED; so does a file that sets
 * NVreg_RegistryDwordsPerDevice while the config asks for a scheduler, a file of our name that is not ours, and equal or fixed
 * share on a GPU that shows the host display (gs_sched_display_refusal()).
 */
static int registry_plan(struct ctx *x, const char *sys, const struct gs_config *cfg, struct registry_plan *reg)
{
	char dir[GS_PATH_MAX], p[GS_PATH_MAX], bad[GS_PATH_MAX] = "", per_device[GS_PATH_MAX] = "";
	struct dirent **names;
	int n, r, pd;

	reg->want = sys && gs_host_has_blackwell(sys);
	reg->covered[0] = '\0';
	/* D177: equal or fixed share on a GPU that shows the host display is refused before any RmPVMRL is written. */
	for (unsigned int i = 0; sys && i < cfg->nbdfs; i++) {
		struct gs_card c;
		char why[600];

		gs_card_inspect(sys, &cfg->bdfs[i], &c);
		if (gs_sched_display_refusal(cfg, &c, 0, why, sizeof(why))) {
			fprintf(stderr, "geforce-sriov: refused, nothing changed: %s\n", why);
			return GS_EXIT_REFUSED;
		}
	}
	if (gs_sched_registry_option(cfg, reg->sched, sizeof(reg->sched)) < 0) {
		fprintf(stderr, "geforce-sriov: refused, nothing changed: the scheduler option of %u cards does not fit its buffer\n", cfg->nbdfs);
		return GS_EXIT_REFUSED;
	}
	if (!reg->want && !reg->sched[0])
		return 0;
	if (gs_pathf(dir, sizeof(dir), "%s" GS_MODPROBE_DIR, x->destdir))
		return GS_EXIT_FAIL;
	n = scandir(dir, &names, NULL, alphasort);
	for (int i = 0; i < n; i++) {
		size_t len = strlen(names[i]->d_name);

		if (len > 5 && strcmp(names[i]->d_name + len - 5, ".conf") == 0 &&
		    strcmp(names[i]->d_name, GS_REGISTRY_OPTION_NAME) != 0 && !gs_pathf(p, sizeof(p), "%s/%s", dir, names[i]->d_name)) {
			r = registry_file(p, &pd);
			if (r > 0 && !reg->covered[0])
				gs_copy(reg->covered, sizeof(reg->covered), p);
			else if (r < 0 && !bad[0])
				gs_copy(bad, sizeof(bad), p);
			if (pd && !per_device[0])
				gs_copy(per_device, sizeof(per_device), p);
		}
		free(names[i]);
	}
	if (n >= 0)
		free(names);
	if (bad[0] && reg->want) {
		fprintf(stderr, "geforce-sriov: refused, nothing changed: %s sets NVreg_RegistryDwords without %s, which a Blackwell card\n"
			"needs on the host. Add it to that line, separated from the other keys by a semicolon\n"
			"(NVreg_RegistryDwords=\"<your keys>;%s\"), then run install again.\n", bad, GS_REGISTRY_ITEM, GS_REGISTRY_ITEM);
		return GS_EXIT_REFUSED;
	}
	if (per_device[0] && reg->sched[0]) {
		fprintf(stderr, "geforce-sriov: refused, nothing changed: %s sets NVreg_RegistryDwordsPerDevice, which would replace the\n"
			"scheduler setting this package writes (NVIDIA's driver takes one value of the option). Remove that option, or\n"
			"keep NVIDIA's default scheduler (--scheduler best-effort), then run install again.\n", per_device);
		return GS_EXIT_REFUSED;
	}
	if ((reg->sched[0] || !reg->covered[0]) && (r = unowned(x, GS_REGISTRY_OPTION_PATH))) {
		if (r != -EEXIST)
			fprintf(stderr, "geforce-sriov: %s%s: %s\n", x->destdir, GS_REGISTRY_OPTION_PATH, strerror(-r));
		return GS_EXIT_REFUSED;
	}
	return 0;
}

/*
 * GS_REGISTRY_OPTION_PATH: the Blackwell host dword (while the host has a Blackwell card and no other file carries it) and the
 * scheduler's RmPVMRL of each selected card (while the config asks for equal share), removed again when it holds neither (an
 * edited copy stays). The module reads it when it loads: a change waits for its next load, the next boot.
 */
static int put_registry(struct ctx *x, const struct registry_plan *reg)
{
	char text[sizeof(reg->sched) + 64];
	int r, n = 0;

	if (reg->want && !reg->covered[0])
		n = snprintf(text, sizeof(text), "options nvidia NVreg_RegistryDwords=\"" GS_REGISTRY_ITEM "\"\n");
	n += snprintf(text + n, sizeof(text) - (size_t)n, "%s", reg->sched);
	if (n) {
		int was = x->written, changed;

		x->written = 0;
		r = put(x, GS_REGISTRY_OPTION_PATH, text, (size_t)n, 0644);
		changed = x->written;
		x->written = was || changed;
		if (r) {
			fprintf(stderr, "geforce-sriov: installing %s failed: %s\n", GS_REGISTRY_OPTION_PATH, strerror(-r));
			return r;
		}
		if (changed)
			printf("%s changed: the nvidia module reads it when it loads, so it takes effect at the next boot\n", GS_REGISTRY_OPTION_PATH);
		if (reg->want && reg->covered[0])
			printf("kept %s: it already sets %s\n", reg->covered, GS_REGISTRY_ITEM);
		return 0;
	}
	if (reg->want)
		printf("kept %s: it already sets %s\n", reg->covered, GS_REGISTRY_ITEM);
	if (gs_manifest_find(&x->m, 'f', GS_REGISTRY_OPTION_PATH)) {
		int kept = 0;

		if ((r = migrate_file(x, GS_REGISTRY_OPTION_PATH, &kept, reg->want ? "another modprobe.d file sets its key" : "no Blackwell card is present and the scheduler is NVIDIA's default"))) {
			fprintf(stderr, "geforce-sriov: removing %s failed: %s\n", GS_REGISTRY_OPTION_PATH, strerror(-r));
			return r;
		}
		if (kept)
			printf("%s was changed since install; kept\n", GS_REGISTRY_OPTION_PATH);
	}
	return 0;
}

/*
 * The vGPU type table nvidia-vgpud reads (src/typetable.c), written or removed as the config asks. On the live host only: elsewhere
 * (a destdir) there is no GPU to read, and the boot's activation writes it. A GPU whose memory cannot be read yet (no NVIDIA driver
 * serves it) defers it to the first boot; any other cause it cannot be generated for stops the run (said). The module keeps the types
 * it registered first, so a change takes effect at the next boot (said when the table changes). 0, or the apply's -errno.
 */
static int put_type_table(const char *destdir, const char *sys, const struct gs_config *cfg)
{
	struct gs_host h;

	if (destdir[0] || !gs_is_live_root(sys))
		return 0;
	memset(&h, 0, sizeof(h));
	h.sys = sys;
	h.state_dir = GS_STATE_DIR;
	h.run_dir = GS_RUN_DIR;
	h.build = &gs_build_live;
	h.capture = gs_run_capture;
	return gs_type_table_apply(&h, cfg, GS_VGPU_CONFIG, 0, 1);
}

/* Install the daemon drop-in and the selected configuration after the driver step. */
static int put_selection(struct ctx *x, const char *src, const char *const *subst, const struct gs_config *cfg,
			 int config_changed, const char *cfgfile, const struct registry_plan *reg)
{
	char p[GS_PATH_MAX], text[GS_PATH_MAX + 1024];
	int n, r;

	gs_pathf(p, sizeof(p), "%s/systemd/nvidia-vgpud.service.d/geforce-sriov.conf.in", src);
	if ((r = put_template(x, p, VGPUD_DROPIN, subst, 0644))) {
		fprintf(stderr, "geforce-sriov: installing %s failed: %s\n", VGPUD_DROPIN, strerror(-r));
		return r;
	}
	if (!config_changed) {
		printf("kept %s (unchanged)\n", cfgfile);
	} else {
		n = gs_config_render(cfg, text, sizeof(text));
		r = n < 0 ? -EOVERFLOW : put(x, GS_CONFIG_PATH, text, (size_t)n, 0644);
		if (r) {
			fprintf(stderr, "geforce-sriov: installing %s failed: %s\n", GS_CONFIG_PATH, strerror(-r));
			return r;
		}
	}
	/*
	 * udev resolves nvidia_drm from its PCI class alias and inserts it as soon as a selected GPU
	 * appears. A display module that holds the GPU makes NVIDIA's driver deny unbindLock, and the
	 * VF enable then fails. Mapping the three aliases away keeps udev from loading anything for
	 * them; nvidia, nvidia_drm and nvidia_vgpu_vfio all carry them. The activate unit's first step
	 * loads nvidia (--load-driver) and activation loads the other two, so the file is written only while a GPU
	 * is selected, which is when those units are enabled. Without a selection nothing would load
	 * NVIDIA's driver at boot, so an unchanged copy from an earlier install is removed.
	 */
	if (cfg->nbdfs > 0) {
		static const char autoload[] =
			"alias pci:v000010DEd*sv*sd*bc06sc80i00* off\n"
			"alias pci:v000010DEd*sv*sd*bc03sc02i00* off\n"
			"alias pci:v000010DEd*sv*sd*bc03sc00i00* off\n";

		if ((r = put(x, GS_AUTOLOAD_PATH, autoload, sizeof(autoload) - 1, 0644))) {
			fprintf(stderr, "geforce-sriov: installing %s failed: %s\n", GS_AUTOLOAD_PATH, strerror(-r));
			return r;
		}
	} else if (gs_manifest_find(&x->m, 'f', GS_AUTOLOAD_PATH)) {
		int kept = 0;

		if ((r = migrate_file(x, GS_AUTOLOAD_PATH, &kept, "it is not needed while no GPU is selected"))) {
			fprintf(stderr, "geforce-sriov: removing %s failed: %s\n", GS_AUTOLOAD_PATH, strerror(-r));
			return r;
		}
		if (kept)
			printf("%s was changed since install; kept\n", GS_AUTOLOAD_PATH);
	}
	return put_registry(x, reg);
}
/* Removes target while it is the unchanged installed copy; why says the reason, NULL means a file this version no longer uses. */
static int migrate_file(struct ctx *x, const char *target, int *kept, const char *why)
{
	char full[GS_PATH_MAX];
	struct entry *e = gs_manifest_find(&x->m, 'f', target);
	enum owned state;

	if (gs_pathf(full, sizeof(full), "%s%s", x->destdir, target))
		return -ENAMETOOLONG;
	if (!gs_exists(full))
		return 0;
	state = e ? gs_manifest_owns(full, e->sha) : OWN_CHANGED;
	if (state != OWN_YES) {
		if (kept)
			*kept = 1;
		fprintf(stderr, "geforce-sriov: kept %s: it was edited or was not installed by this package; "
			"remove it before the next boot\n", full);
		return 0;
	}
	if (unlink(full)) {
		int err = errno;

		fprintf(stderr, "geforce-sriov: removing %s failed: %s\n", full, strerror(err));
		return -err;
	}
	x->written = 1;
	memmove(e, e + 1, (size_t)(&x->m.e[x->m.n] - (e + 1)) * sizeof(*e));
	x->m.n--;
	if (why)
		printf("removed %s: %s\n", full, why);
	else
		printf("removed obsolete %s\n", full);
	return 0;
}

static int self_dir(char *out, size_t len)
{
	char exe[PATH_MAX];
	ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
	char *slash;

	if (n <= 0)
		return -errno;
	exe[n] = '\0';
	slash = strrchr(exe, '/');
	if (!slash)
		return -EINVAL;
	*slash = '\0';
	return gs_pathf(out, len, "%s", exe[0] ? exe : "/");
}

int gs_kept_input(const char *dir, const char *name)
{
	char path[GS_PATH_MAX], *data, *line, *save = NULL;
	size_t len, n = strlen(name);
	int found = 0;

	if (gs_pathf(path, sizeof(path), "%s/index", dir) || gs_read_whole(path, &data, &len, 65536))
		return 0;
	for (line = strtok_r(data, "\n", &save); line && !found; line = strtok_r(NULL, "\n", &save))
		found = strncmp(line, name, n) == 0 && line[n] == '=' && line[n + 1];
	free(data);
	return found;
}

/* display and host_cuda are the effective values the config holds, so the printed command builds what was chosen. */
static void print_live_steps(const char *bindir, int enable_unit, const struct gs_install_opts *o, int display,
			     int host_cuda)
{
	if (enable_unit)
		printf("  %s/geforce-sriov install --dry-run   (checks the selected GPUs on this host; staging did not)\n", bindir);
	printf("  dkms add -m %s -v %s && dkms build -m %s -v %s && dkms install -m %s -v %s\n", GS_DKMS_NAME,
	       GS_VERSION, GS_DKMS_NAME, GS_VERSION, GS_DKMS_NAME, GS_VERSION);
	if (o->skip_driver)
		printf("  NVIDIA's module and plugin were skipped (--skip-driver): install them by hand\n"
		       "  (" GS_DOCS_URL "driver-patch.md), or rerun `%s/geforce-sriov install` without it\n", bindir);
	else {
		printf("  %s/geforce-sriov-driver --source %s%s%s", bindir, gs_nvidia_source_default(), display ? " --display" : "",
		       host_cuda ? " --host-cuda" : "");
		if (o->companion_file)
			printf(" --companion-file %s", o->companion_file);
		if (o->nvkms_source)
			printf(" --nvkms-source %s", o->nvkms_source);
		printf("   (NVIDIA's module and plugin)\n");
	}
	printf("  systemctl daemon-reload\n");
	if (enable_unit)
		printf("  systemctl enable %s %s   (they run at the next boot)\n", GS_UNIT_LIVEPATCH, GS_UNIT_ACTIVATE);
	else
		printf("  then select the GPUs: " GS_NEXT_SETUP " (it also enables %s and %s)\n", GS_UNIT_LIVEPATCH, GS_UNIT_ACTIVATE);
}

#define NOTICE_RULE "========================================================================\n"

int gs_color(FILE *f)
{
	const char *no_color = getenv("NO_COLOR"), *term = getenv("TERM");

	return isatty(fileno(f)) && !(no_color && *no_color) && !(term && strcmp(term, "dumb") == 0);
}

void gs_d3cold_notice_color(FILE *f, int color)
{
	if (color)
		fputs("\033[31m", f);
	fputs(NOTICE_RULE
	      "IMPORTANT: This laptop GPU can power off when idle (D3cold). It then restarts,\n"
	      "losing its VFs and stopping every running vGPU.\n"
	      "geforce-sriov keeps the GPU and its bridge powered while it uses them (shorter battery\n"
	      "life, a warmer laptop). activate applies this at every start; a reboot does not keep it.\n"
	      "You must also do two things yourself:\n"
	      "  - Block suspend, including on lid close and when idle.\n"
	      "  - Turn off NVIDIA's runtime power management. Run as root:\n"
	      "      echo 'options nvidia NVreg_DynamicPowerManagement=0' > /etc/modprobe.d/nvidia-power.conf\n"
	      "To revert: sudo geforce-sriov uninstall, then undo your own sleep and modprobe changes.\n"
	      "More: " GS_DOCS_URL "laptops.md#d3cold\n"
	      NOTICE_RULE, f);
	if (color)
		fputs("\033[0m", f);
}

void gs_d3cold_notice(FILE *f)
{
	gs_d3cold_notice_color(f, gs_color(f));
}

/*
 * The closing lines of an install that found everything in place. This run put nothing in place
 * that a boot would pick up, so it asks for no reboot of its own. An earlier install may still
 * wait for one: when the running nvidia module is not the installed build, that is said. DKMS
 * builds the livepatch module on every install; with unchanged sources that is the same module again.
 */
static void install_unchanged(void)
{
	printf("\nNothing changed.\n");
	printf("geforce-sriov's files, NVIDIA's module and plugin, the config and the boot units were already as this\n"
	       "install leaves them. DKMS built the livepatch module again from the same source.\n");
	if (gs_loaded_not_installed(GS_LIVE_SYSFS, NULL))
		printf("The nvidia module that is running is not the installed build: an earlier install still waits for its\n"
		       "reboot. Reboot the machine; the boot units then bring the GPUs up.\n");
	else
		printf("This run needs no reboot. One that an earlier install asked for still applies.\n");
}

/* 1 when a selected card present in sys is the boot display and display is not off: the one card that has a console to switch. */
static int install_switches_console(const struct gs_config *cfg, const char *sys)
{
	if (!sys || cfg->display == GS_DISPLAY_OFF)
		return 0;
	for (unsigned int i = 0; i < cfg->nbdfs; i++) {
		struct gs_card c;

		if (gs_card_inspect(sys, &cfg->bdfs[i], &c) == 0 && c.present && gs_display_console(cfg, &c))
			return 1;
	}
	return 0;
}

void gs_install_next(const struct gs_config *cfg, int from_setup, const char *sys)
{
	printf("\n%s and %s are enabled for the next boot, not started.\n", GS_UNIT_LIVEPATCH, GS_UNIT_ACTIVATE);
	printf("To skip geforce-sriov for one boot, add geforce_sriov.skip to the kernel command line. That boot loads no\n"
	       "NVIDIA driver for any NVIDIA GPU; `modprobe nvidia` loads it by hand, without vGPU\n"
	       "(" GS_DOCS_URL "recovery.md#turn-features-off).\n");
	/* Under setup the instructions are setup's: one closing block, not two that differ. */
	if (!from_setup)
		printf("\nNext: reboot. The GPUs start their VFs at boot; then run: sudo geforce-sriov check\n");
	if (install_switches_console(cfg, sys))
		printf("With the host console on, the first boot may briefly switch the console to the selected\n"
		       "GPU; activation restarts the display manager it stopped.\n");
	if (!from_setup)
		printf("A compatibility report helps other users. After the reboot and a first VM, run `sudo geforce-sriov report`.\n");
}

/* The supported VM autostart units this package orders after activation; unrelated ones stay untouched. */
const char *const gs_vm_autostart_units[] = { "libvirt-guests.service", "pve-guests.service", NULL };

/*
 * Where the distribution runs its kernel hooks: after a kernel image is installed (postinst.d) and
 * after its headers are (header_postinst.d, which Debian's linux-headers packages run; the headers
 * can arrive after the image, and NVIDIA's module is built only against them). One name in both.
 */
#define GS_KERNEL_HOOK_NAME "geforce-sriov"
static const char *const gs_kernel_hook_dirs[] = { "/etc/kernel/postinst.d", "/etc/kernel/header_postinst.d", NULL };
/* apt runs this after every dpkg run: the hook looks for a kernel whose headers came after its image. */
#define GS_APT_CONF_DIR "/etc/apt/apt.conf.d"
#define GS_APT_CONF_NAME "99geforce-sriov"
/* systemd's kernel-install runs the plugins of these directories (/etc first) with the command and the kernel release; pacman reads hooks from here. */
#define GS_KERNEL_INSTALL_ETC "/etc/kernel/install.d"
#define GS_KERNEL_INSTALL_LIB "/usr/lib/kernel/install.d"
#define GS_KERNEL_INSTALL_NAME "90-geforce-sriov.install"
#define GS_PACMAN_DIR "/etc/pacman.d"
#define GS_PACMAN_HOOK_NAME "90-geforce-sriov.hook"

/* 1 when name states a dotted numeric version (580.159.01, 580.159.03) and nothing else. */
static int version_name(const char *name)
{
	unsigned int dots = 0, digits = 0;

	for (; *name; name++) {
		if (*name >= '0' && *name <= '9') {
			digits++;
			continue;
		}
		if (*name == '.' && digits) {
			dots++;
			digits = 0;
			continue;
		}
		return 0;
	}
	return dots >= 2 && digits > 0;
}

/*
 * The NVIDIA host version of the selected input. The host driver package (--host-driver) is named by the version it declares
 * (gs_host_input_version: the package header, the same reading as the install gate), and one that declares none names nothing.
 * The default tree is named by its directory, nvidia-<version>, for the notice only.
 */
int gs_install_version_named(const struct gs_install_opts *o, char *out, size_t len)
{
	const char *path = gs_nvidia_source_default();
	const char *name;

	if (o->driver_file) {
		char why[GS_PATH_MAX + 1024];

		gs_host_input_version(o->driver_file, out, len, why, sizeof(why));
		return out[0] ? 0 : -1;
	}
	name = strrchr(path, '/');
	name = name ? name + 1 : path;
	if (strncmp(name, "nvidia-", 7) == 0)
		name += 7;
	if (!version_name(name))
		return -1;
	gs_copy(out, len, name);
	return 0;
}

/*
 * A live install that uses NVIDIA's driver is first held to the version its input declares (gs_host_input_gate): another
 * major, or no single declared version, is refused here, before the lock, the unload of NVIDIA's open modules, the stamp and
 * NVIDIA's installer.
 */
static int version_gate(const struct gs_install_opts *o, int live)
{
	char version[64];

	return live && !o->skip_driver ? gs_host_input_gate(o, version, sizeof(version)) : GS_EXIT_OK;
}

/* The argument of the VF count option --blackwell-vfs for a count of 1 to GS_VFS_MAX (the parser's range): a string that lives as long as the program. */
static const char *vfs_arg(unsigned int n)
{
	static char text[GS_VFS_MAX + 1][4];

	n = n > GS_VFS_MAX ? GS_VFS_MAX : n;
	snprintf(text[n], sizeof(text[n]), "%u", n);
	return text[n];
}

/*
 * The VF count of every selected card, the existing selection included, judged before anything is written, the same on every
 * generation: the count the generation refuses (gs_vfs_check(): Ampere and Ada above 4, no ARI decoding), a count above the instances
 * the card's memory holds of its vGPU type (gs_card_type_refusal(), from the kept table), and a set count above what the card
 * presents as derived now (gs_card_vfs(): its TotalVFs, its slot or bus with ARI, the bridge window). h names the host (its build for
 * the kept table). 0, or GS_EXIT_REFUSED with the reason printed.
 */
static int vfs_judge(const struct gs_host *h, const struct gs_config *cfg)
{
	for (unsigned int i = 0; i < cfg->nbdfs; i++) {
		struct gs_card c;
		char vfs[128], err[512];
		unsigned int want, n;

		gs_card_inspect(h->sys, &cfg->bdfs[i], &c);
		if (!c.present || !c.entry)
			continue;
		gs_card_vfs_describe(&c, cfg, vfs, sizeof(vfs));
		printf("%s: VFs: %s\n", c.pf.str, vfs);
		if (gs_vfs_check(c.entry, cfg, c.pf.str, err, sizeof(err)))
			return fprintf(stderr, "geforce-sriov: refused --vfs: %s: %s\n", c.pf.str, err), GS_EXIT_REFUSED;
		gs_card_types_load(h, &c);
		if (gs_card_type_refusal(cfg, &c, err, sizeof(err)))
			return fprintf(stderr, "geforce-sriov: refused: %s. Nothing changed\n", err), GS_EXIT_REFUSED;
		if (!gs_config_vfs_is_set(cfg, c.pf.str))
			continue;
		want = gs_config_vfs_for(cfg, c.pf.str);
		if ((n = gs_card_vfs(cfg, &c, err, sizeof(err))) < want)
			return fprintf(stderr, "geforce-sriov: refused --vfs: %s: %u VFs asked for, and this card presents at most %u: %s. Nothing changed; "
				       "choose %u or fewer (--vfs %s=%u)\n", c.pf.str, want, n, err[0] ? err : "its limit", n, c.pf.str, n), GS_EXIT_REFUSED;
	}
	return 0;
}

/*
 * 1 when the effective build needs display, with the line that says why; 0 otherwise. Off by default, on for a selected GPU that
 * is the host's boot display (gs_display_console()).
 */
int gs_display_effective(const char *sys, const struct gs_config *cfg, char *why, size_t len)
{
	for (unsigned int i = 0; sys && i < cfg->nbdfs; i++) {
		struct gs_card c;

		gs_card_inspect(sys, &cfg->bdfs[i], &c);
		if (c.present && gs_display_console(cfg, &c)) {
			snprintf(why, len, "Display: on for the selected boot-display GPU %s (display=boot-gpu).", cfg->bdfs[i].str);
			return 1;
		}
	}
	gs_copy(why, len, "Display: not enabled.");
	return 0;
}

/* The host console line of a build and whether it is on: what gs_display_effective() says. */
static int host_console(const char *sys, const struct gs_config *cfg)
{
	char why[256];
	int on;

	on = gs_display_effective(sys, cfg, why, sizeof(why));
	printf("%s\n", why);
	return on;
}

/*
 * One run of the driver step, whoever starts it: install names NVIDIA's kernel source (--source), install --device and
 * rebuild a kernel release (--kernel); every other input is the one an earlier install kept (--retained).
 */
struct driver_args {
	const char *driver, *input_flag, *input;
	int display, host_cuda;
	int ada;              /* an Ada card is selected: the build carries ada-slot */
	int ada_host;         /* a selected Ada card has host use (gs_fb_ada_host_use()): the build also carries ada-placement */
	int idx39;            /* the host display GPU is an Ada or Ampere card (gs_fb_display_idx39()): the build carries display-idx39 */
	unsigned int bw_vfs; /* the Blackwell VF count the build carries (1 to GS_VFS_MAX); 0: no Blackwell card selected */
	const struct gs_install_opts *o; /* install: the companion inputs it was given; NULL: none */
	int cuda_stage, desktop_stage;
};
#define DRIVER_ARGV_MAX 32

/* The fields of a driver step that follow the selection in cfg on sys. */
static void driver_selection(struct driver_args *a, const char *sys, const struct gs_config *cfg)
{
	a->ada = gs_fb_ada_selected(sys, cfg->bdfs, cfg->nbdfs);
	a->ada_host = a->ada && gs_fb_ada_host_use(sys, cfg);
	a->idx39 = gs_fb_display_idx39(sys, cfg);
	a->bw_vfs = gs_fb_blackwell_vfs(sys, cfg);
}

/*
 * 1 when the build record holds other choices than a build of a's selection records: ada_placement, ada_slot, display_idx39,
 * blackwell_vfcount, gr_caps (always 1: every build carries plugin-gr-caps) and the type table's rows. A key the record does not
 * hold differs.
 */
static int build_choices_differ(const char *record, const struct driver_args *a)
{
	static const char *const keys[] = { "ada_placement", "ada_slot", "display_idx39", "blackwell_vfcount", "gr_caps" };
	char want[5][16], have[16];

	snprintf(want[0], sizeof(want[0]), "%d", a->ada_host);
	snprintf(want[1], sizeof(want[1]), "%d", a->ada);
	snprintf(want[2], sizeof(want[2]), "%d", a->idx39);
	snprintf(want[3], sizeof(want[3]), "%u", a->bw_vfs);
	snprintf(want[4], sizeof(want[4]), "1");
	for (size_t k = 0; k < sizeof(keys) / sizeof(keys[0]); k++)
		if (!gs_record_value(record, keys[k], have, sizeof(have)) || strcmp(have, want[k]))
			return 1;
	return !gs_type_table_record_has_row(record);
}

/* The selection's arguments of the driver step (driver_selection()), at argv[*n]: the preflight and the build take the same. */
static void selection_argv(const char **argv, unsigned int *n, const struct driver_args *a)
{
	if (a->ada)
		argv[(*n)++] = "--ada-selected";
	if (a->ada_host)
		argv[(*n)++] = "--ada-host-use";
	if (a->idx39)
		argv[(*n)++] = "--display-idx39";
	if (a->bw_vfs)
		argv[(*n)++] = "--blackwell-vfs", argv[(*n)++] = vfs_arg(a->bw_vfs);
	/* The rows every build adds for the scaled type table (gs_type_table_build_rows()). */
	for (const char *const *row = gs_type_table_build_rows(); *row; row++)
		argv[(*n)++] = "--type-table-row", argv[(*n)++] = *row;
	argv[(*n)++] = "--gr-caps";
}

static void driver_argv(const char **argv, const struct driver_args *a)
{
	unsigned int n = 0;

	argv[n++] = a->driver;
	argv[n++] = "--retained";
	argv[n++] = a->input_flag;
	argv[n++] = a->input;
	argv[n++] = a->display ? "--display" : "--no-display";
	argv[n++] = a->host_cuda ? "--host-cuda" : "--no-host-cuda";
	selection_argv(argv, &n, a);
	/* The Linux driver package: the display and host CUDA modules, the libraries and the version nvidia.ko accepts. */
	if (a->o && a->o->companion_file)
		argv[n++] = "--companion-file", argv[n++] = a->o->companion_file;
	if (a->o && a->o->nvkms_source)
		argv[n++] = "--nvkms-source", argv[n++] = a->o->nvkms_source;
	if (a->cuda_stage)
		argv[n++] = "--cuda-stage", argv[n++] = GS_CUDA_STAGE;
	if (a->desktop_stage)
		argv[n++] = "--desktop-stage", argv[n++] = GS_GL_STAGE;
	argv[n] = NULL;
}

/* The first words of a failed driver step: dr < 0 it could not run, else its exit status. The caller finishes the sentence. */
static void driver_failed(const char *driver, int dr)
{
	if (dr < 0)
		fprintf(stderr, "geforce-sriov: %s could not run", driver);
	else
		fprintf(stderr, "geforce-sriov: %s exited with %d", driver, dr);
}

/* 1 when a VM autostart unit name exists, below destdir ("" for a live host) in any system unit directory. */
static int vm_unit_present(const char *destdir, const char *name)
{
	static const char *const dirs[] = {
		"/etc/systemd/system", "/run/systemd/system", "/usr/local/lib/systemd/system",
		"/usr/lib/systemd/system", "/lib/systemd/system",
	};
	char p[GS_PATH_MAX];

	for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++)
		if (!gs_pathf(p, sizeof(p), "%s%s/%s", destdir, dirs[i], name) && gs_exists(p))
			return 1;
	return 0;
}

/*
 * The frame-rate cap keeper's two units (D165): placed only on a Proxmox host (pve-guests.service present) whose selection has a card
 * with its frame-rate cap off (gs_frl_keeper()); otherwise they go while they are the unchanged copies the manifest names, and a live host
 * stops them first. Their text is made here rather than from a template, because a cap change from the installed copy
 * (gs_install_select) adds or removes them and that copy has no templates. bindir: where the program is.
 */
static int put_keeper_units(struct ctx *x, const struct gs_config *cfg, const char *bindir)
{
	static const char path_unit[] =
		"# SPDX-License-Identifier: MIT\n"
		"# geforce-sriov %s: the frame-rate cap keeper's watch. Runs " GS_UNIT_RETYPE " when Proxmox starts or stops a VM.\n"
		"# Proxmox keeps a VM's files (pid, monitor sockets, the cleanup flag) in /run/qemu-server and removes its PCI reservation and the\n"
		"# cleanup flag last, after it has written type 0 to the VM's VFs. systemd watches the directory with inotify, so this costs nothing\n"
		"# while no VM starts or stops. Installed only while a selected GPU has its frame-rate cap off (frame_rate_cap.ADDRESS=off);\n"
		"# activation starts it.\n"
		"[Unit]\n"
		"Description=geforce-sriov: keep the frame-rate cap of Proxmox VMs\n"
		"After=" GS_UNIT_ACTIVATE_FINISH "\n"
		"ConditionPathExists=/usr/share/perl5/PVE/QemuServer.pm\n"
		"\n"
		"[Path]\n"
		"PathChanged=/run/qemu-server\n"
		"Unit=" GS_UNIT_RETYPE "\n";
	static const char service_unit[] =
		"# SPDX-License-Identifier: MIT\n"
		"# geforce-sriov %s: the frame-rate cap keeper. After Proxmox stops a VM on a GPU whose frame-rate cap is off, it sets the VF's\n"
		"# vGPU type again and turns the cap off, so the VM's next start keeps it off (Proxmox writes nothing when the type is already set).\n"
		"# Started by " GS_UNIT_RETYPE_PATH ". It changes nothing on a GPU with NVIDIA's cap, while a VM holds the VF, while Proxmox has\n"
		"# reserved it, while an activation runs or while nvidia-vgpu-mgr is stopped. A run that finds nothing to do prints nothing.\n"
		"[Unit]\n"
		"Description=geforce-sriov: set the vGPU type and frame-rate cap again on VFs whose VM stopped\n"
		"ConditionPathExists=" GS_CONFIG_PATH "\n"
		"ConditionKernelCommandLine=!geforce_sriov.skip\n"
		"# Every VM start and stop changes several files, so a start-rate limit would fail this unit and, through it, the path unit.\n"
		"StartLimitIntervalSec=0\n"
		"\n"
		"[Service]\n"
		"Type=oneshot\n"
		"ExecStart=%s/geforce-sriov retype\n"
		"StandardOutput=journal\n"
		"StandardError=journal\n";
	char text[2048], full[GS_PATH_MAX], prog[GS_PATH_MAX];
	int n, r;

	if (!gs_frl_any_keeper(cfg) || !vm_unit_present(x->destdir, "pve-guests.service")) {
		static const char *const why = "no selected GPU has its frame-rate cap off";

		if (!x->destdir[0] && !gs_pathf(full, sizeof(full), UNIT_DIR "/" GS_UNIT_RETYPE_PATH) && gs_exists(full) &&
		    !gs_find_program("systemctl", prog, sizeof(prog))) {
			const char *argv[] = { "systemctl", "stop", GS_UNIT_RETYPE_PATH, GS_UNIT_RETYPE, NULL };

			gs_run(argv);
		}
		if ((r = migrate_file(x, UNIT_DIR "/" GS_UNIT_RETYPE_PATH, NULL, why)))
			return r;
		return migrate_file(x, UNIT_DIR "/" GS_UNIT_RETYPE, NULL, why);
	}
	n = snprintf(text, sizeof(text), path_unit, GS_VERSION);
	if (n < 0 || (size_t)n >= sizeof(text))
		return -EOVERFLOW;
	if ((r = put(x, UNIT_DIR "/" GS_UNIT_RETYPE_PATH, text, (size_t)n, 0644)))
		return r;
	n = snprintf(text, sizeof(text), service_unit, GS_VERSION, bindir);
	if (n < 0 || (size_t)n >= sizeof(text))
		return -EOVERFLOW;
	return put(x, UNIT_DIR "/" GS_UNIT_RETYPE, text, (size_t)n, 0644);
}

/* How many regular files below src/sub start with prefix and end with suffix (prefix may be NULL). */
static unsigned int count_entries(const char *src, const char *sub, const char *prefix, const char *suffix)
{
	char p[GS_PATH_MAX];
	unsigned int n = 0;
	struct dirent *de;
	struct stat st;
	DIR *d;

	if (gs_pathf(p, sizeof(p), "%s/%s", src, sub) || !(d = opendir(p)))
		return 0;
	while ((de = readdir(d))) {
		size_t len = strlen(de->d_name), slen = strlen(suffix);

		if (prefix && strncmp(de->d_name, prefix, strlen(prefix)) != 0)
			continue;
		if (len < slen || strcmp(de->d_name + len - slen, suffix) != 0)
			continue;
		if (gs_pathf(p, sizeof(p), "%s/%s/%s", src, sub, de->d_name) || stat(p, &st) || !S_ISREG(st.st_mode))
			continue;
		n++;
	}
	closedir(d);
	return n;
}

/* The regular files of a directory in name order, not the directory's own order (it differs by filesystem, and the staged copy is then compared line by line). */
#define COPY_NAMES_MAX 64
struct file_names {
	unsigned int n;
	char name[COPY_NAMES_MAX][NAME_MAX + 1];
};

static int name_cmp(const void *a, const void *b)
{
	return strcmp(a, b);
}

static int sorted_files(const char *dp, struct file_names *f)
{
	char fp[GS_PATH_MAX];
	struct dirent *de;
	struct stat st;
	DIR *d;

	f->n = 0;
	if (!(d = opendir(dp)))
		return -errno;
	while ((de = readdir(d))) {
		if (gs_pathf(fp, sizeof(fp), "%s/%s", dp, de->d_name) || stat(fp, &st) || !S_ISREG(st.st_mode))
			continue;
		if (f->n == COPY_NAMES_MAX) {
			closedir(d);
			return -E2BIG;
		}
		snprintf(f->name[f->n++], sizeof(f->name[0]), "%s", de->d_name);
	}
	closedir(d);
	qsort(f->name, f->n, sizeof(f->name[0]), name_cmp);
	return 0;
}

/* One package file and the place install puts it; a walk stops at the first nonzero return and returns it. */
typedef int (*package_visit)(void *arg, const char *from, const char *to, mode_t mode);

/* Each regular file below src/sub that starts with prefix and ends with suffix, as target_dir/name, in name order. */
static int visit_entries(const char *src, const char *sub, const char *target_dir, const char *prefix, const char *suffix,
			 mode_t mode, package_visit fn, void *arg)
{
	char dp[GS_PATH_MAX], fp[GS_PATH_MAX], q[GS_PATH_MAX];
	struct file_names f;
	int r;

	if (gs_pathf(dp, sizeof(dp), "%s/%s", src, sub))
		return -ENAMETOOLONG;
	if ((r = sorted_files(dp, &f)))
		return r;
	for (unsigned int i = 0; i < f.n; i++) {
		size_t len = strlen(f.name[i]), slen = strlen(suffix);

		if (prefix && strncmp(f.name[i], prefix, strlen(prefix)) != 0)
			continue;
		if (len < slen || strcmp(f.name[i] + len - slen, suffix) != 0)
			continue;
		if (gs_pathf(fp, sizeof(fp), "%s/%s", dp, f.name[i]) || gs_pathf(q, sizeof(q), "%s/%s", target_dir, f.name[i]))
			return -ENAMETOOLONG;
		if ((r = fn(arg, fp, q, mode)))
			return r;
	}
	return 0;
}

/*
 * The package files install copies as they are, in the order it copies them: the programs, the driver step's libraries and
 * patches (it sources and applies them from beside itself), the hook and config.example.
 */
static int package_files(const char *src, const char *bindir, const char *libdir, const char *sharedir, package_visit fn, void *arg)
{
	const char *const dirs[] = { bindir, libdir, sharedir };
	static const struct { const char *from; unsigned int dir; const char *to; mode_t mode; } one[] = {
		{ "geforce-sriov", 0, "geforce-sriov", 0755 },
		{ "driver/geforce-sriov-patch", 0, "geforce-sriov-patch", 0755 },
		{ "scripts/geforce-sriov-driver.sh", 0, "geforce-sriov-driver", 0755 },
		{ "hook/libgeforce_sriov.so", 1, "libgeforce_sriov.so", 0755 },
		{ "config/config.example", 2, "config.example", 0644 },
	};
	char p[GS_PATH_MAX], q[GS_PATH_MAX];
	int r;

	for (size_t k = 0; k < sizeof(one) / sizeof(one[0]); k++) {
		/* The directories go between the programs and the hook. */
		if (k == 3) {
			if ((r = visit_entries(src, "scripts", bindir, "gs-driver-", ".sh", 0755, fn, arg)))
				return r;
			if (gs_pathf(q, sizeof(q), "%s/driver-patches", bindir))
				return -ENAMETOOLONG;
			if ((r = visit_entries(src, "driver-patches", q, NULL, ".patch", 0644, fn, arg)))
				return r;
		}
		if (gs_pathf(p, sizeof(p), "%s/%s", src, one[k].from) || gs_pathf(q, sizeof(q), "%s/%s", dirs[one[k].dir], one[k].to))
			return -ENAMETOOLONG;
		if ((r = fn(arg, p, q, one[k].mode)))
			return r;
	}
	return 0;
}

struct install_visit {
	struct ctx *x;
	int said; /* the failure is on standard error */
};

static int install_one(void *arg, const char *from, const char *to, mode_t mode)
{
	struct install_visit *v = arg;
	int r = gs_install_copy(v->x, from, to, mode);

	if (r) {
		fprintf(stderr, "geforce-sriov: installing %s failed: %s\n", to, strerror(-r));
		v->said = 1;
	}
	return r;
}

struct differs_visit {
	struct manifest *m;
	char *what;
	size_t len;
};

/* 1 when the install recorded no copy of from at to, or another one; a file the package lacks is not compared (install refuses it). */
static int differs_one(void *arg, const char *from, const char *to, mode_t mode)
{
	struct differs_visit *d = arg;
	struct entry *e = gs_manifest_find(d->m, 'f', to);
	char sha[65];

	(void)mode;
	if (gs_sha256_file(from, sha) || (e && strcmp(e->sha, sha) == 0))
		return 0;
	gs_copy(d->what, d->len, to);
	return 1;
}

int gs_package_differs(const char *root, const char *src, const char *prefix, char *what, size_t len)
{
	char manifest[GS_PATH_MAX], bindir[GS_PATH_MAX], libdir[GS_PATH_MAX], sharedir[GS_PATH_MAX], prog[GS_PATH_MAX];
	char from[GS_PATH_MAX], to[GS_PATH_MAX];
	const char *pre = strcmp(prefix, "/") ? prefix : "";
	struct differs_visit d = { calloc(1, sizeof(struct manifest)), what, len };
	int r = 0;

	what[0] = '\0';
	if (!d.m)
		return 0;
	gs_pathf(bindir, sizeof(bindir), "%s/bin", pre);
	gs_pathf(libdir, sizeof(libdir), "%s/lib/geforce-sriov", pre);
	gs_pathf(sharedir, sizeof(sharedir), "%s/share/geforce-sriov", pre);
	/* Only an install that recorded its program is compared. */
	if (!gs_pathf(manifest, sizeof(manifest), "%s%s", root, GS_MANIFEST) && !gs_manifest_load(manifest, d.m) &&
	    !gs_pathf(prog, sizeof(prog), "%s/geforce-sriov", bindir) && gs_manifest_find(d.m, 'f', prog)) {
		r = package_files(src, bindir, libdir, sharedir, differs_one, &d) == 1;
		/* The guest tools ISO only where the install placed one: guest_tools=off places none. */
		if (!r && !gs_pathf(from, sizeof(from), "%s/" GS_GT_NAME, src) && !gs_pathf(to, sizeof(to), "%s/" GS_GT_NAME, sharedir) &&
		    gs_manifest_find(d.m, 'f', to))
			r = differs_one(&d, from, to, 0644);
	}
	free(d.m);
	return r;
}

/*
 * An optional DKMS module of the project (the livepatch module): the manifest tree it installs and the words the cleanup
 * uses. drop removes its source tree from the disk and the manifest.
 */
struct optional_module {
	const struct gs_dkms_pkg *pkg;
	const char *src;      /* its source tree in the manifest */
	const char *intro;    /* the sentence that says it is removed, with its line breaks */
	const char *label;    /* "the livepatch module" */
	void (*drop)(struct ctx *x, const char *root);
};

/* The livepatch module's source tree leaves the manifest: the entries below src, last first, files while unchanged, then directories while empty. */
static void livepatch_tree_drop(struct ctx *x, const char *root)
{
	const size_t n = strlen(DKMS_SRC);
	char full[GS_PATH_MAX];

	for (unsigned int i = x->m.n; i-- > 0;) {
		struct entry *e = &x->m.e[i];
		int kept = 0;

		if (strncmp(e->path, DKMS_SRC, n) != 0 || (e->path[n] != '/' && e->path[n]))
			continue;
		if (gs_pathf(full, sizeof(full), "%s%s", root, e->path))
			continue;
		if (e->type == 'f') {
			if (!gs_exists(full))
				gs_manifest_drop(&x->m, e);
			else
				migrate_file(x, e->path, &kept, "the livepatch module is not needed");
		} else if (e->type == 'd' && (rmdir(full) == 0 || errno == ENOENT)) {
			printf("removed %s/\n", full);
			gs_manifest_drop(&x->m, e);
			x->written = 1;
		}
	}
}

static const struct optional_module livepatch_module = {
	.pkg = &gs_dkms_livepatch, .src = DKMS_SRC, .label = "the livepatch module", .drop = livepatch_tree_drop,
	.intro = "The livepatch module " GS_MODULE_NAME " is not needed on this host now (no selected GPU has hidden capabilities). An earlier\n"
		 "install left it, and it is removed:\n",
};

/*
 * The module is not needed (see intro) and an earlier install of this version may have left it: its DKMS registration is
 * removed, and its source leaves the manifest and the disk while it is the unchanged copy. A failing `dkms remove` is the
 * exit status, and the next install finds the registration again.
 */
static int optional_cleanup(const struct gs_install_tail *t, const struct optional_module *m, int *changed)
{
	struct ctx *x = calloc(1, sizeof(*x));
	char manifest[GS_PATH_MAX], dkms[GS_PATH_MAX];
	const size_t n = strlen(m->src);
	int tree = 0, registered, rc = GS_EXIT_OK;

	if (!x)
		return GS_EXIT_FAIL;
	x->destdir = t->root;
	if (gs_pathf(manifest, sizeof(manifest), "%s%s", t->root, GS_MANIFEST) ||
	    gs_pathf(dkms, sizeof(dkms), "%s/var/lib/dkms/%s", t->root, m->pkg->name) || gs_manifest_load(manifest, &x->m)) {
		free(x);
		return GS_EXIT_OK;
	}
	for (unsigned int i = 0; i < x->m.n; i++)
		tree += strncmp(x->m.e[i].path, m->src, n) == 0 && (x->m.e[i].path[n] == '/' || !x->m.e[i].path[n]);
	registered = gs_exists(dkms);
	if (!tree && !registered) {
		free(x);
		return GS_EXIT_OK;
	}
	printf("\n%s", m->intro);
	fflush(stdout);
	if (registered) {
		if (gs_dkms_remove(m->pkg, t->run) != GS_EXIT_OK) {
			/* The tree stays: a registration without its source would fail every new kernel's autoinstall. */
			fprintf(stderr, "geforce-sriov: the DKMS registration of %s is still there, so its source is kept;\n"
				"run install again.\n", m->label);
			free(x);
			return GS_EXIT_FAIL;
		}
		*changed = 1;
	}
	m->drop(x, t->root);
	if (x->written)
		*changed = 1;
	if ((x->written || tree) && gs_manifest_save(manifest, &x->m)) {
		fprintf(stderr, "geforce-sriov: writing %s failed\n", manifest);
		rc = GS_EXIT_FAIL;
	}
	free(x);
	return rc;
}

int gs_install_tail(const struct gs_install_tail *t, const struct gs_config *cfg)
{
	const char *reload_argv[] = { "systemctl", "daemon-reload", NULL };
	const char *enable_argv[] = { "systemctl", "enable", GS_UNIT_LIVEPATCH, NULL };
	char state[GS_PATH_MAX], lp_dkms[GS_PATH_MAX];
	int changed_files = t->changed_files, r;

	if (gs_pathf(state, sizeof(state), "%s%s", t->root, GS_STATE_DIR) ||
	    gs_pathf(lp_dkms, sizeof(lp_dkms), "%s/var/lib/dkms/" GS_DKMS_NAME "/" GS_VERSION, t->root))
		return GS_EXIT_FAIL;
	/* The livepatch module only when a selected card needs it (a Blackwell-only host with no raise has none). */
	{
		char record[GS_PATH_MAX];
		/* The record of the build the host has now: a later driver step may change it, and the next install or rebuild follows. */
		const struct gs_build_src rsrc = { .record = record, .release = t->release };
		int needed;

		if (gs_pathf(record, sizeof(record), "%s%s", t->root, GS_DRIVER_BUILD))
			return GS_EXIT_FAIL;
		needed = !cfg->nbdfs || gs_livepatch_needed_src(t->sys, cfg, &rsrc, 0);

		if (needed) {
			if ((r = gs_dkms_step(&gs_dkms_livepatch, t->run, gs_exists(lp_dkms), t->scratch)))
				return r;
			/* That step built for the running kernel alone; the other kernels with a build of NVIDIA's module follow. */
			gs_dkms_other_kernels(&gs_dkms_livepatch, t->run, t->root, state);
		} else if ((r = optional_cleanup(t, &livepatch_module, &changed_files))) {
			return r;
		}
	}
	if (t->run(reload_argv) != 0) {
		fprintf(stderr, "geforce-sriov: systemctl daemon-reload failed\n");
		return GS_EXIT_FAIL;
	}
	if (cfg->nbdfs) {
		const char *enable_act[] = { "systemctl", "enable", GS_UNIT_ACTIVATE, NULL };
		const char *enabled_lp[] = { "systemctl", "is-enabled", "--quiet", GS_UNIT_LIVEPATCH, NULL };
		const char *enabled_act[] = { "systemctl", "is-enabled", "--quiet", GS_UNIT_ACTIVATE, NULL };
		/* Asked before the units are enabled: enabling them is a change the next boot picks up. */
		int were_enabled = t->run(enabled_lp) == 0 && t->run(enabled_act) == 0;

		if (t->run(enable_argv) != 0) {
			fprintf(stderr, "geforce-sriov: systemctl enable %s failed\n", GS_UNIT_LIVEPATCH);
			return GS_EXIT_FAIL;
		}
		if (t->run(enable_act) != 0) {
			fprintf(stderr, "geforce-sriov: systemctl enable %s failed\n", GS_UNIT_ACTIVATE);
			return GS_EXIT_FAIL;
		}
		if (!changed_files && were_enabled && t->desktop_written)
			printf("\nOnly NVIDIA's libraries for the host desktop%s changed. This run needs no reboot; one that an earlier\n"
			       "install asked for still applies. The desktop uses them after its next start (log out and in, or\n"
			       "`systemctl restart display-manager`).\n", t->cuda_written ? " and host CUDA" : "");
		else if (!changed_files && were_enabled && t->cuda_written)
			printf("\nOnly NVIDIA's CUDA libraries for host CUDA changed. This run needs no reboot; one that an earlier\n"
			       "install asked for still applies.\n");
		else if (!changed_files && were_enabled)
			install_unchanged();
		else
			gs_install_next(cfg, t->from_setup, t->sys);
	} else {
		const char *disable_lp[] = { "systemctl", "disable", GS_UNIT_LIVEPATCH, NULL };
		const char *disable_act[] = { "systemctl", "disable", GS_UNIT_ACTIVATE, NULL };
		int dp = t->run(disable_lp), da = t->run(disable_act);

		if (dp || da) {
			fprintf(stderr, "geforce-sriov: no GPU is selected, but `systemctl disable` failed, so %s or %s may\n"
				"still be enabled from an earlier install. Run `systemctl disable %s %s`.\n",
				GS_UNIT_LIVEPATCH, GS_UNIT_ACTIVATE, GS_UNIT_LIVEPATCH, GS_UNIT_ACTIVATE);
			return GS_EXIT_FAIL;
		}
		printf("\nNo GPU is selected yet: %s and %s are installed but not enabled. Run: " GS_NEXT_SETUP "\n",
		       GS_UNIT_LIVEPATCH, GS_UNIT_ACTIVATE);
	}
	return GS_EXIT_OK;
}

/*
 * install --dry-run: what install would meet on this host, as the checks before install print it (the lines the
 * old doctor printed). Nothing is written, locked or run; a FAIL is exit 3, as install refuses.
 */
static int install_dry_run(const struct gs_install_opts *o)
{
	struct gs_diag_opts d;
	struct gs_config cfg;
	char err[512], text[1024];
	int r;

	memset(&d, 0, sizeof(d));
	d.display_set = o->display_set;
	d.display = o->display;
	d.host_cuda_set = o->host_cuda_set;
	d.host_cuda = o->host_cuda;
	d.host_desktop_set = o->host_desktop_set;
	d.host_desktop = o->host_desktop;
	d.skip_driver = o->skip_driver;
	d.companion_file = o->companion_file;
	d.nvkms_source = o->nvkms_source;
	d.driver_file = o->driver_file;
	d.disable_d3cold = o->disable_d3cold;
	d.ndevices = o->ndevices;
	memcpy(d.devices, o->devices, sizeof(d.devices));
	r = gs_hostcheck(&d, GS_HOSTCHECK_PRE);
	/* A selected boot-display GPU with the host display off: the screen it shows is released, said before anything is installed. */
	if (gs_config_load(gs_config_path(), &cfg, err, sizeof(err)))
		gs_config_defaults(&cfg);
	if (o->ndevices)
		gs_config_select(&cfg, o->devices, o->ndevices);
	if (o->display_set)
		cfg.display = o->display;
	for (unsigned int i = 0; i < cfg.nbdfs; i++) {
		struct gs_card c;

		gs_card_inspect(GS_LIVE_SYSFS, &cfg.bdfs[i], &c);
		if (c.present && gs_boot_display_off_text(cfg.display, &c, gs_proxmox_host(""), NULL, text, sizeof(text)))
			printf("\n%s\n", text);
	}
	return r;
}

/* Drops the previous copies put() kept: the run is past the point where it can roll back. */
void gs_install_prev_drop(struct ctx *x)
{
	char full[GS_PATH_MAX];

	for (unsigned int i = 0; i < x->m.n; i++)
		if (x->m.e[i].type == 'f' && !gs_pathf(full, sizeof(full), "%s%s" GS_PREV_SUFFIX, x->destdir, x->m.e[i].path))
			unlink(full);
}

/*
 * What a failed install laid down this run: the manifest entries added since state_from (files and links still as recorded, empty
 * directories), last first, and the version stamp when there was none. A previous install's files this run replaced come back as they
 * were, with their recorded digest; its other entries and files stay.
 */
void gs_install_state_rollback(struct ctx *x, unsigned int state_from, int stamp_new, const char *stamp)
{
	char full[GS_PATH_MAX], prev[GS_PATH_MAX];

	/* What this run laid down, last first: its files and links while they are still the ones recorded, then its empty directories. */
	for (unsigned int i = x->m.n; i-- > state_from;) {
		const struct entry *e = &x->m.e[i];

		if (gs_pathf(full, sizeof(full), "%s%s", x->destdir, e->path))
			continue;
		if (e->type == 'f')
			gs_uninstall_file(full, e->sha);
		else if (e->type == 'l')
			unlink(full);
		else if (e->type == 'd')
			rmdir(full);
	}
	for (unsigned int i = 0; i < state_from && i < x->m.n; i++) {
		struct entry *e = &x->m.e[i];

		if (e->type == 'f' && !gs_pathf(full, sizeof(full), "%s%s", x->destdir, e->path) &&
		    !gs_pathf(prev, sizeof(prev), "%s" GS_PREV_SUFFIX, full) && gs_exists(prev) && rename(prev, full) == 0)
			gs_sha256_file(full, e->sha);
	}
	if (stamp_new)
		unlink(stamp);
}

/*
 * The display manager's drop-in when no selected card drives the desktop: removed while it is the unchanged copy the manifest names.
 * It goes after the driver step, or at the end of a staging, so that a run that fails before it has removed nothing and its rollback
 * has nothing to bring back.
 */
static int drop_dm_dropin(struct ctx *x, int dropin)
{
	char q[GS_PATH_MAX];

	if (dropin)
		return 0;
	gs_pathf(q, sizeof(q), UNIT_DIR "/display-manager.service.d/" GS_VM_DROPIN_NAME);
	return migrate_file(x, q, NULL, "no selected card drives the host desktop");
}

static int install_run(const struct gs_install_opts *o, const struct gs_gt_drivers *gt_drv)
{
	const char *prefix = o->prefix ? o->prefix : GS_DEFAULT_PREFIX;
	const char *destdir = o->destdir ? o->destdir : "";
	int live = destdir[0] == '\0';
	char src[GS_PATH_MAX], p[GS_PATH_MAX], q[GS_PATH_MAX], bindir[GS_PATH_MAX], libdir[GS_PATH_MAX];
	char hook[GS_PATH_MAX], sharedir[GS_PATH_MAX], cfgfile[GS_PATH_MAX], manifest[GS_PATH_MAX];
	char err[512], stamp[GS_PATH_MAX], prog[GS_PATH_MAX], pkgdir[GS_PATH_MAX], pkgkernel[GS_PATH_MAX] = "";
	char fixes[1024];
	struct gs_config cfg;
	int config_changed = 0, cfg_exists, r, display;
	int feature_change = 0, changed_files, cuda_written = 0, cuda_stage = 0, desktop_written = 0, desktop_stage = 0, want_desktop, drives_desktop;
	int kernel_hook = 0, kernel_hook_postinst = 0, apt_snippet = 0, kernel_install_hook = 0, pacman_hook = 0;
	char nvdir[GS_PATH_MAX];
	const struct gs_nvlibs_io nv_io = { gs_run, gs_run_capture };
	enum gs_driver_result drv = GS_DRIVER_UNCHANGED;
	int past_driver = 0, external = 0, dropin = 0;
	struct ctx *x;
	struct registry_plan reg = { 0 };
	static const char *const artifacts[] = {
		"geforce-sriov", "driver/geforce-sriov-patch", "hook/libgeforce_sriov.so",
		"include/gs_devices.h", "systemd/geforce-sriov-livepatch.service.in",
		"systemd/geforce-sriov-activate.service.in", "systemd/geforce-sriov-activate-finish.service.in",
		"systemd/nvidia-vgpud.service.d/geforce-sriov.conf.in",
		"systemd/geforce-sriov-vm-autostart.conf.in", "systemd/geforce-sriov-display-manager.conf.in",
		"scripts/geforce-sriov-driver.sh", "scripts/gs-driver-limits.sh", "config/config.example",
		"scripts/geforce-sriov-kernel-hook.sh", "scripts/geforce-sriov-apt.conf", "scripts/geforce-sriov-kernel-install.install",
		"scripts/geforce-sriov-pacman.hook", NULL,
	};

	if (o->dry_run)
		return install_dry_run(o);
	if (gs_validate_abs_path(prefix) || !unit_safe(prefix)) {
		fprintf(stderr, "geforce-sriov: --prefix must be a normalized absolute path of letters, digits and / . _ + - only (it is written into systemd units)\n");
		return GS_EXIT_USAGE;
	}
	if (!live && (gs_validate_abs_path(destdir) || strcmp(destdir, "/") == 0)) {
		fprintf(stderr, "geforce-sriov: DESTDIR must be a normalized absolute path other than / (omit it for a live install)\n");
		return GS_EXIT_USAGE;
	}
	if (!live && symlink_component(destdir, p, sizeof(p))) {
		fprintf(stderr, "geforce-sriov: DESTDIR component %s is a symbolic link; staging does not follow links\n", p);
		return GS_EXIT_REFUSED;
	}
	if (!live && o->driver_file) {
		fprintf(stderr, "geforce-sriov: --host-driver with a .run file acts on the live system; omit it when staging and\n"
			"pass it to the live install on the target host\n");
		return GS_EXIT_USAGE;
	}
	if (!live && o->guest_iso) {
		fprintf(stderr, "geforce-sriov: --guest-tools-iso acts on the live system; omit it when staging and\n"
			"pass it to the live install on the target host\n");
		return GS_EXIT_USAGE;
	}
	if ((r = gs_guesttools_check_opts(o)))
		return r;
	if (o->source)
		r = gs_pathf(src, sizeof(src), "%s", o->source);
	else
		r = self_dir(src, sizeof(src));
	if (r) {
		fprintf(stderr, "geforce-sriov: cannot locate the built tree\n");
		return GS_EXIT_FAIL;
	}
	/*
	 * The installed copy sits beside the driver step, not in a build tree. It copies no files, so it cannot install itself again:
	 * it takes what setup passes it (--from-setup), and from a person only the commands it prints itself: the moved-GPU recovery
	 * of the selection refusals (gs_selection_command(), gs_display_forms()) and the guest tools ISO (gs_guesttools_install()).
	 * A person changes settings with setup, and after a kernel update runs rebuild.
	 */
	if (!o->source && !gs_pathf(p, sizeof(p), "%s/geforce-sriov-driver", src) && gs_exists(p)) {
		struct gs_config icfg;
		char bad[256];

		if (gs_config_load(gs_config_path(), &icfg, err, sizeof(err)))
			gs_config_defaults(&icfg);
		if (live && (o->from_setup ? gs_installed_copy_takes(o, &icfg, bad, sizeof(bad), NULL, 0) : gs_installed_copy_person(o, &icfg, bad, sizeof(bad))))
			return install_select_live(o, src);
		fprintf(stderr, "geforce-sriov: refused, nothing changed: install is the step setup runs%s%s. To change settings, run: "
			GS_NEXT_SETUP "\nAfter a kernel update, run: sudo geforce-sriov rebuild\n", bad[0] ? ", and here it does not take " : "", bad);
		return GS_EXIT_REFUSED;
	}
	for (size_t i = 0; artifacts[i]; i++) {
		if (gs_pathf(p, sizeof(p), "%s/%s", src, artifacts[i]) || !gs_exists(p)) {
			fprintf(stderr, "geforce-sriov: %s/%s is missing; run make first\n", src, artifacts[i]);
			return GS_EXIT_REFUSED;
		}
	}
	if ((r = gs_guesttools_check_package(src)))
		return r;
	for (size_t i = 0; kernel_required[i]; i++) {
		if (gs_pathf(p, sizeof(p), "%s/kernel/%s", src, kernel_required[i]) || !gs_exists(p)) {
			fprintf(stderr, "geforce-sriov: %s is missing from the source tree\n", p);
			return GS_EXIT_REFUSED;
		}
	}
	/* The driver step sources its libraries and applies the source patches beside itself. */
	if (!count_entries(src, "scripts", "gs-driver-", ".sh")) {
		fprintf(stderr, "geforce-sriov: %s/scripts/gs-driver-*.sh is missing from the source tree\n", src);
		return GS_EXIT_REFUSED;
	}
	if (!count_entries(src, "driver-patches", NULL, ".patch")) {
		fprintf(stderr, "geforce-sriov: %s/driver-patches/*.patch is missing from the source tree\n", src);
		return GS_EXIT_REFUSED;
	}
	/* An install of another version cannot be taken over: stop before anything is written, the lock included. */
	gs_pathf(bindir, sizeof(bindir), "%s/bin", strcmp(prefix, "/") ? prefix : "");
	if (gs_other_install(destdir, bindir, err, sizeof(err), fixes, sizeof(fixes))) {
		gs_other_install_refusal(err, fixes);
		return GS_EXIT_REFUSED;
	}
	/* On a live install with NVIDIA's driver the host version gate. */
	if ((r = version_gate(o, live)))
		return r;
	if (live) {
		if ((r = gs_lock()))
			return r;
		/* Another NVIDIA driver stops the run first, before the prerequisites are checked and before any write. */
		if (o->driver_file && (r = gs_package_conflict(o->driver_file, "", o->accept_nvidia_license)))
			return r;
		if ((r = gs_deps_step()))
			return r;
		if (gs_find_program("dkms", prog, sizeof(prog)) || gs_find_program("systemctl", prog, sizeof(prog))) {
			fprintf(stderr, "geforce-sriov: a live install needs dkms and systemctl\n");
			return GS_EXIT_REFUSED;
		}
		if (!gs_guard_clear_stale(&gs_host_live) && gs_exists(GS_ATTEMPT_MARKER))
			printf("warning: activation lock %s is set by an unfinished activation of this boot. Activation refuses to run until you power the machine off and on (not a reboot) and run: sudo geforce-sriov activate --clear-lock\n",
			       GS_ATTEMPT_MARKER);
	}

	if (!live && (r = gs_mkdir_p(destdir, 0755))) {
		fprintf(stderr, "geforce-sriov: cannot create DESTDIR %s: %s\n", destdir, strerror(-r));
		return GS_EXIT_FAIL;
	}

	gs_pathf(bindir, sizeof(bindir), "%s/bin", strcmp(prefix, "/") ? prefix : "");
	gs_pathf(libdir, sizeof(libdir), "%s/lib/geforce-sriov", strcmp(prefix, "/") ? prefix : "");
	gs_pathf(sharedir, sizeof(sharedir), "%s/share/geforce-sriov", strcmp(prefix, "/") ? prefix : "");
	gs_pathf(hook, sizeof(hook), "%s/libgeforce_sriov.so", libdir);
	gs_pathf(cfgfile, sizeof(cfgfile), "%s%s", destdir, GS_CONFIG_PATH);
	gs_pathf(manifest, sizeof(manifest), "%s%s", destdir, GS_MANIFEST);
	gs_pathf(stamp, sizeof(stamp), "%s%s", destdir, GS_FORMAT_PATH);

	x = calloc(1, sizeof(*x));
	if (!x)
		return GS_EXIT_FAIL;
	x->destdir = destdir;
	if ((r = gs_manifest_load(manifest, &x->m))) {
		fprintf(stderr, "geforce-sriov: %s is unreadable or corrupt (%s)\n", manifest, strerror(-r));
		free(x);
		return GS_EXIT_FAIL;
	}

	/* Configuration: keep the existing file unless the command line changes it. */
	cfg_exists = gs_exists(cfgfile);
	r = gs_config_load(cfgfile, &cfg, err, sizeof(err));
	if (r) {
		fprintf(stderr, "geforce-sriov: existing config is invalid, fix or remove it: %s\n", err);
		free(x);
		return GS_EXIT_REFUSED;
	}
	if (o->ndevices) {
		gs_config_select(&cfg, o->devices, o->ndevices);
		config_changed = 1;
	}
	/* Feature selection: the config keeps it, the driver step builds it. */
	feature_change = (o->display_set && o->display != cfg.display) ||
			 (o->host_cuda_set && (cfg.host_cuda == GS_SW_ON) != o->host_cuda);
	if (o->display_set && o->display != cfg.display)
		cfg.display = o->display, config_changed = 1;
	if (o->host_cuda_set && (cfg.host_cuda == GS_SW_ON) != o->host_cuda)
		cfg.host_cuda = o->host_cuda ? GS_SW_ON : GS_SW_OFF, config_changed = 1;
	if (o->host_desktop_set && o->host_desktop != cfg.host_desktop)
		cfg.host_desktop = o->host_desktop, config_changed = 1;
	if (o->disable_d3cold && !cfg.d3cold_off)
		cfg.d3cold_off = 1, config_changed = 1;
	if (o->ov.ari != GS_SW_UNSET && o->ov.ari != cfg.ari)
		cfg.ari = o->ov.ari, config_changed = 1;
	if (o->ov.msix != GS_SW_UNSET && o->ov.msix != cfg.msix)
		cfg.msix = o->ov.msix, config_changed = 1;
	if (o->vfs && gs_config_set_vfs_all(&cfg, o->vfs))
		config_changed = 1;
	{
		char aw[512];
		int ar = gs_plan_apply_opts(&cfg, o, aw, sizeof(aw));

		if (ar < 0) {
			fprintf(stderr, "geforce-sriov: refused, nothing changed: %s\n", aw);
			free(x);
			return GS_EXIT_REFUSED;
		}
		config_changed |= ar > 0;
	}
	if (gs_desktop_check(&cfg, 1, err, sizeof(err))) {
		fprintf(stderr, "geforce-sriov: refused, nothing changed: %s\n", err);
		free(x);
		return GS_EXIT_REFUSED;
	}
	if (!cfg_exists)
		config_changed = 1;
	/* The consent needs a laptop GPU in the selection; staging reads no card, so it records the flag unchecked. */
	if (o->disable_d3cold && live) {
		struct gs_addr laptops[GS_CFG_MAX_BDFS];

		if (!gs_laptop_gpus(GS_LIVE_SYSFS, cfg.bdfs, cfg.nbdfs, laptops)) {
			free(x);
			return gs_d3cold_usage();
		}
	}
	/* Never take over a config this tool did not write. */
	if (cfg_exists && config_changed && !gs_manifest_find(&x->m, 'f', GS_CONFIG_PATH)) {
		fprintf(stderr, "geforce-sriov: %s exists and was not written by geforce-sriov; edit it yourself (see config.example) or remove it, then rerun\n",
			cfgfile);
		free(x);
		return GS_EXIT_REFUSED;
	}
	/* The vgpud drop-in is written after NVIDIA's files: one that is not this tool's refuses now, before any change. */
	if ((r = unowned(x, VGPUD_DROPIN))) {
		if (r != -EEXIST)
			fprintf(stderr, "geforce-sriov: %s%s: %s\n", destdir, VGPUD_DROPIN, strerror(-r));
		free(x);
		return GS_EXIT_REFUSED;
	}
	/* The tools in the program directory come first in the run; one that is not this tool's refuses now as well. */
	for (size_t k = 0; k < 3; k++) {
		static const char *const tools[] = { "geforce-sriov", "geforce-sriov-patch", "geforce-sriov-driver" };

		if (gs_pathf(q, sizeof(q), "%s/%s", bindir, tools[k]))
			continue;
		if ((r = unowned(x, q))) {
			free(x);
			return GS_EXIT_REFUSED;
		}
	}
	if ((r = registry_plan(x, live ? GS_LIVE_SYSFS : NULL, &cfg, &reg))) {
		free(x);
		return r;
	}

	if (o->ndevices && live) {
		for (unsigned int i = 0; i < o->ndevices; i++) {
			struct gs_card c;

			gs_card_inspect(GS_LIVE_SYSFS, &o->devices[i], &c);
			/* A boot display card is selectable; activation handles its console as part of the transaction. */
			if (gs_check_selectable(&c, err, sizeof(err))) {
				fprintf(stderr, "geforce-sriov: refused --device: %s\n", err);
				free(x);
				return GS_EXIT_REFUSED;
			}
		}
	} else if (o->ndevices) {
		printf("staging: the --device addresses are recorded unchecked; run `geforce-sriov install --dry-run` on the\n"
		       "target host before enabling the boot unit\n");
	}
	/* The VF count against every selected card, the existing selection included. */
	if (live && (r = vfs_judge(&gs_host_live, &cfg))) {
		free(x);
		return r;
	}
	if (o->vfs)
		printf("vfs=%u takes effect when the livepatch module geforce_sriov loads at the next boot: reboot the machine%s\n", o->vfs,
		       live ? "" : ". Staging checks no card: run `geforce-sriov install --dry-run` on the target host");
	display = host_console(live ? GS_LIVE_SYSFS : NULL, &cfg);
	/* NVIDIA's open modules loaded: unloaded while idle (the boot after an uninstall loads NVIDIA's own again), else NVIDIA's installer cannot replace them and it is refused here, before anything is written. */
	if (live && !o->skip_driver) {
		char unit[GS_PATH_MAX], dm_why[GS_PATH_MAX + 64], text[1024], who[96];
		int dm_active = 0;
		enum gs_nv_module loaded = gs_nv_module_loaded(gs_run_capture);

		if (gs_unload_open_modules(&gs_host_live, loaded))
			loaded = GS_NV_MODULE_NONE;
		unit[0] = '\0';
		/* --stop-display-manager is named only for a session that the package step would refuse (display_gate in src/nvpackage.c). */
		if (loaded == GS_NV_MODULE_OPEN && gs_desktop_session(gs_host_live.sys, gs_host_live.proc, NULL, who, sizeof(who)))
			gs_display_manager(&gs_host_live, unit, sizeof(unit), &dm_active, dm_why, sizeof(dm_why));
		if (gs_open_module_gate(loaded, display, dm_active ? unit : NULL, text, sizeof(text))) {
			fputs(text, stderr);
			free(x);
			return GS_EXIT_REFUSED;
		}
	}
	printf("Host CUDA: %s.\n", cfg.host_cuda == GS_SW_ON ? "enabled" : "disabled");
	/* The graphics libraries are for the console and the desktop of the display build; without it there is nothing for them to draw on. */
	drives_desktop = !live || gs_selected_drives_desktop(GS_LIVE_SYSFS, &cfg);
	want_desktop = cfg.host_desktop != GS_DESKTOP_OFF && display && drives_desktop;
	if (cfg.host_desktop == GS_DESKTOP_OFF)
		printf("Host desktop: disabled (host_desktop=off).\n");
	else if (want_desktop)
		printf("Host desktop: enabled (host_desktop=on); NVIDIA's graphics libraries and programs come from the Linux driver package and go where NVIDIA's installer puts them.\n");
	else if (display && !drives_desktop)
		printf("Host desktop: not installed (host_desktop=on): no selected GPU is the boot display, so the host keeps its own display path.\n");
	else
		printf("Host desktop: not installed (host_desktop=on): it needs the host console, which is off here.\n");
	if (o->skip_driver && feature_change)
		printf("--skip-driver: the config records the feature selection, but NVIDIA's files are not rebuilt for it\n");
	if (!live && cfg.display == GS_DISPLAY_BOOT_GPU)
		printf("staging: display=boot-gpu is judged on the target host; install there builds the host console when a\n"
		       "selected GPU takes it\n");

	char start_timeout[16];

	snprintf(start_timeout, sizeof(start_timeout), "%u", gs_activate_start_timeout_s(cfg.nbdfs, gs_config_vfs_largest(&cfg)));
	const char *const subst[] = { "@BINDIR@", bindir, "@HOOK@", hook, "@VERSION@", GS_VERSION,
				      "@STATE@", GS_STATE_DIR, "@START_TIMEOUT@", start_timeout, NULL };

	unsigned int state_from = x->m.n;
	int stamp_new = !gs_exists(stamp);
	/* The first write: the stamp that names the version this host is installed by. */
	if ((r = make_dirs(x, GS_STATE_DIR)) ||
	    (r = gs_write_file_atomic(stamp, GS_VERSION "\n", sizeof(GS_VERSION), 0644))) {
		fprintf(stderr, "geforce-sriov: writing %s failed: %s\n", stamp, strerror(-r));
		free(x);
		return GS_EXIT_FAIL;
	}
	x->written = 0; /* the stamp is undone by a failed run, so it is not a change */
	if (live && o->driver_file) {
		/* The patch sites are checked on the extraction before NVIDIA's installer runs: the tools are the ones of this tree. */
		char script[GS_PATH_MAX], patcher[GS_PATH_MAX];
		const char *preflight[DRIVER_ARGV_MAX] = { "sh", script, "--preflight-only", "--patcher", patcher };
		unsigned int np = 5;
		struct driver_args sel = { 0 };

		driver_selection(&sel, GS_LIVE_SYSFS, &cfg);
		gs_pathf(script, sizeof(script), "%s/scripts/geforce-sriov-driver.sh", src);
		gs_pathf(patcher, sizeof(patcher), "%s/driver/geforce-sriov-patch", src);
		if (display)
			preflight[np++] = "--display";
		selection_argv(preflight, &np, &sel);
		preflight[np] = NULL;
		/* NVIDIA's installer, for the proprietary module type. */
		r = gs_nvidia_files(x, o, &cfg, preflight, pkgdir, sizeof(pkgdir));
		if (r) {
			int ms = 0;

			/*
			 * Nothing of ours was installed: the state files this run made go again, and only those, so the next install
			 * finds the host as it was. What was written is kept in the manifest, so uninstall can remove it.
			 */
			if (x->files)
				ms = gs_manifest_save(manifest, &x->m);
			else
				gs_install_state_rollback(x, state_from, stamp_new, stamp);
			if (ms)
				fprintf(stderr, "geforce-sriov: writing %s failed: %s\n", manifest, strerror(-ms));
			free(x);
			return r;
		}
		/* The driver step builds from the package's kernel/ tree. */
		gs_pathf(pkgkernel, sizeof(pkgkernel), "%s/kernel", pkgdir);
	}
	/* What the package step changed on the host: a later refusal of the driver step is a failure, not a refusal, when it is set. */
	external = x->written;
	{
#define TRY(expr, what) do { \
		if ((r = (expr))) { \
			fprintf(stderr, "geforce-sriov: installing %s failed: %s\n", (what), strerror(-r)); \
			goto fail; \
		} \
	} while (0)
		{
			struct install_visit iv = { x, 0 };

			if ((r = package_files(src, bindir, libdir, sharedir, install_one, &iv))) {
				if (!iv.said)
					fprintf(stderr, "geforce-sriov: reading the package files in %s failed: %s\n", src, strerror(-r));
				goto fail;
			}
		}
		/* The guest tools ISO of the release tarball goes along (checked against the pin above); the guest tools step places it on the host from here.
		 * Beside it the files of the guest tools, which the step builds the ISO from when NVIDIA's guest drivers are given. */
		gs_pathf(p, sizeof(p), "%s/" GS_GT_NAME, src);
		gs_pathf(q, sizeof(q), "%s/" GS_GT_NAME, sharedir);
		if (!cfg.guest_tools_off && gs_exists(p))
			TRY(gs_install_copy(x, p, q, 0644), q);
		if (!cfg.guest_tools_off) {
			size_t ntree;
			const struct gs_gt_file *tree = gs_guesttools_tree(&ntree);

			for (size_t i = 0; i < ntree; i++) {
				gs_pathf(p, sizeof(p), "%s/" GS_GT_TREE "/%s", src, tree[i].name);
				gs_pathf(q, sizeof(q), "%s/" GS_GT_TREE "/%s", sharedir, tree[i].name);
				TRY(gs_install_copy(x, p, q, 0644), q);
			}
		}

		/*
		 * The livepatch module's DKMS source: only when a selected card hides its capabilities or has its VF count raised. The
		 * driver step has not run yet, so no build record is judged.
		 */
		if (!live || !cfg.nbdfs || gs_livepatch_needed(GS_LIVE_SYSFS, &cfg, NULL)) {
			struct file_names kf;

			gs_pathf(p, sizeof(p), "%s/kernel", src);
			if ((r = sorted_files(p, &kf))) {
				fprintf(stderr, "geforce-sriov: cannot read %s: %s\n", p, strerror(-r));
				goto fail;
			}
			for (unsigned int k = 0; k < kf.n; k++) {
				char sp[GS_PATH_MAX], tp[GS_PATH_MAX];

				if (!gs_is_kernel_source(kf.name[k]) ||
				    gs_pathf(sp, sizeof(sp), "%s/kernel/%s", src, kf.name[k]) ||
				    gs_pathf(tp, sizeof(tp), "%s/%s", DKMS_SRC, kf.name[k]))
					continue;
				if ((r = gs_install_copy(x, sp, tp, 0644))) {
					fprintf(stderr, "geforce-sriov: installing %s failed: %s\n", tp, strerror(-r));
					goto fail;
				}
			}
			gs_pathf(p, sizeof(p), "%s/include/gs_devices.h", src);
			TRY(gs_install_copy(x, p, DKMS_SRC "/include/gs_devices.h", 0644), "gs_devices.h");
		}

		/* The activate units first: a stop between the writes then leaves a host that still loads nvidia (the old early unit, or the new first step). */
		gs_pathf(p, sizeof(p), "%s/systemd/geforce-sriov-activate.service.in", src);
		TRY(put_template(x, p, UNIT_DIR "/" GS_UNIT_ACTIVATE, subst, 0644), GS_UNIT_ACTIVATE);
		gs_pathf(p, sizeof(p), "%s/systemd/geforce-sriov-activate-finish.service.in", src);
		TRY(put_template(x, p, UNIT_DIR "/" GS_UNIT_ACTIVATE_FINISH, subst, 0644), GS_UNIT_ACTIVATE_FINISH);
		gs_pathf(p, sizeof(p), "%s/systemd/geforce-sriov-livepatch.service.in", src);
		TRY(put_template(x, p, UNIT_DIR "/" GS_UNIT_LIVEPATCH, subst, 0644), GS_UNIT_LIVEPATCH);
		/* Order a VM autostart unit this host has after activation; unrelated hypervisors are not touched. */
		for (size_t u = 0; gs_vm_autostart_units[u]; u++) {
			char target[GS_PATH_MAX];

			if (!vm_unit_present(destdir, gs_vm_autostart_units[u]))
				continue;
			gs_pathf(p, sizeof(p), "%s/systemd/geforce-sriov-vm-autostart.conf.in", src);
			gs_pathf(target, sizeof(target), UNIT_DIR "/%s.d/" GS_VM_DROPIN_NAME, gs_vm_autostart_units[u]);
			TRY(put_template(x, p, target, subst, 0644), target);
		}
		/* The display manager waits for activation when a selected card drives the host desktop (the predicate dm_resume uses); otherwise the file goes (drop_dm_dropin). */
		dropin = display && cfg.host_desktop != GS_DESKTOP_OFF && drives_desktop;
		if (dropin) {
			char target[GS_PATH_MAX];

			gs_pathf(target, sizeof(target), UNIT_DIR "/display-manager.service.d/" GS_VM_DROPIN_NAME);
			gs_pathf(p, sizeof(p), "%s/systemd/geforce-sriov-display-manager.conf.in", src);
			TRY(put_template(x, p, target, subst, 0644), target);
		}
		/* The frame-rate cap keeper's units: only on a Proxmox host with a card that has a cap of its own; otherwise they go. */
		TRY(put_keeper_units(x, &cfg, bindir), GS_UNIT_RETYPE_PATH);
		/*
		 * After a kernel update the new kernel needs NVIDIA's module built again. The hook is the one
		 * `rebuild --kernel` runs, placed where the distribution runs its kernel hooks (the one DKMS
		 * itself uses); a host that has no such directory gets nothing and is told.
		 */
		for (size_t h = 0; gs_kernel_hook_dirs[h]; h++) {
			char dir[GS_PATH_MAX], target[GS_PATH_MAX];

			if (gs_pathf(dir, sizeof(dir), "%s%s", destdir, gs_kernel_hook_dirs[h]) || !gs_exists(dir))
				continue;
			gs_pathf(p, sizeof(p), "%s/scripts/geforce-sriov-kernel-hook.sh", src);
			gs_pathf(target, sizeof(target), "%s/" GS_KERNEL_HOOK_NAME, gs_kernel_hook_dirs[h]);
			TRY(put_template(x, p, target, subst, 0755), target);
			kernel_hook = 1;
			if (h == 0)
				kernel_hook_postinst = 1;
		}
		/*
		 * The headers package can come after the image, and Proxmox's headers do not run header_postinst.d. dpkg is
		 * run by apt, so apt's own Post-Invoke asks the hook to build for any kernel with headers and no build yet.
		 */
		if (kernel_hook_postinst) {
			char dir[GS_PATH_MAX];

			if (!gs_pathf(dir, sizeof(dir), "%s" GS_APT_CONF_DIR, destdir) && gs_exists(dir)) {
				gs_pathf(p, sizeof(p), "%s/scripts/geforce-sriov-apt.conf", src);
				TRY(gs_install_copy(x, p, GS_APT_CONF_DIR "/" GS_APT_CONF_NAME, 0644), GS_APT_CONF_NAME);
				apt_snippet = 1;
			}
		}
		/*
		 * Hosts whose kernel packages run no postinst.d hook: systemd's kernel-install runs a plugin for a new kernel (the way
		 * DKMS's 40-dkms.install does for its modules), and pacman runs a hook after a transaction (as DKMS's 70-dkms-install.hook).
		 * Both call the hook script, which is installed beside the program for that.
		 */
		{
			char dir[GS_PATH_MAX], target[GS_PATH_MAX];

			if (!kernel_hook_postinst &&
			    ((!gs_pathf(dir, sizeof(dir), "%s" GS_KERNEL_INSTALL_ETC, destdir) && gs_exists(dir)) ||
			     (!gs_pathf(dir, sizeof(dir), "%s" GS_KERNEL_INSTALL_LIB, destdir) && gs_exists(dir))))
				kernel_install_hook = 1;
			if (!gs_pathf(dir, sizeof(dir), "%s" GS_PACMAN_DIR, destdir) && gs_exists(dir))
				pacman_hook = 1;
			if (kernel_install_hook || pacman_hook) {
				gs_pathf(p, sizeof(p), "%s/scripts/geforce-sriov-kernel-hook.sh", src);
				gs_pathf(target, sizeof(target), "%s/geforce-sriov-kernel-hook", bindir);
				TRY(put_template(x, p, target, subst, 0755), target);
			}
			if (kernel_install_hook) {
				gs_pathf(p, sizeof(p), "%s/scripts/geforce-sriov-kernel-install.install", src);
				TRY(put_template(x, p, GS_KERNEL_INSTALL_ETC "/" GS_KERNEL_INSTALL_NAME, subst, 0755), GS_KERNEL_INSTALL_NAME);
			}
			if (pacman_hook) {
				gs_pathf(p, sizeof(p), "%s/scripts/geforce-sriov-pacman.hook", src);
				TRY(put_template(x, p, GS_PACMAN_DIR "/hooks/" GS_PACMAN_HOOK_NAME, subst, 0644), GS_PACMAN_HOOK_NAME);
			}
		}
		if (kernel_install_hook || pacman_hook || kernel_hook) {
			if (o->skip_driver)
				printf("kernel hook: --skip-driver leaves no build record, so the hook does nothing: on the manual path NVIDIA's module\n"
				       "must be rebuilt by hand for each new kernel (" GS_DOCS_URL "driver-patch.md)\n");
			else if (kernel_hook)
				printf("kernel hook: a kernel update builds NVIDIA's module for the new kernel itself (the hook is "
				       GS_KERNEL_HOOK_NAME " in /etc/kernel/postinst.d; its logs are in " GS_KERNEL_HOOK_LOGS ")\n");
			if (!o->skip_driver && kernel_install_hook)
				printf("kernel hook: a kernel update builds NVIDIA's module for the new kernel itself (kernel-install plugin "
				       GS_KERNEL_INSTALL_ETC "/" GS_KERNEL_INSTALL_NAME "; its logs are in " GS_KERNEL_HOOK_LOGS ")\n");
			if (!o->skip_driver && pacman_hook)
				printf("kernel hook: pacman builds NVIDIA's module for every installed kernel that has headers and no build yet (" GS_PACMAN_DIR "/hooks/"
				       GS_PACMAN_HOOK_NAME ")\n");
		} else {
			printf("kernel hook: this host has no /etc/kernel/postinst.d, so after a kernel update run "
			       "`sudo geforce-sriov rebuild` for the new kernel\n");
		}
		if (apt_snippet && !o->skip_driver)
			printf("kernel hook: headers that apt installs after their kernel make the missing build too (" GS_APT_CONF_DIR "/" GS_APT_CONF_NAME ")\n");
		TRY(make_dirs(x, GS_STATE_DIR), GS_STATE_DIR);
#undef TRY
		/* Staging has no driver step: the drop-in and the config follow the copies. */
		if (!live && ((r = put_selection(x, src, subst, &cfg, config_changed, cfgfile, &reg)) ||
			      (r = drop_dm_dropin(x, dropin))))
			goto fail;
	}
	if ((r = gs_manifest_save(manifest, &x->m))) {
		gs_install_prev_drop(x);
		fprintf(stderr, "geforce-sriov: writing %s failed: %s\n", manifest, strerror(-r));
		free(x);
		return GS_EXIT_FAIL;
	}

	if (!live) {
		gs_install_prev_drop(x);
		free(x);
		printf("\nstaged below %s; nothing outside it changed. On the target host, as root:\n", destdir);
		print_live_steps(bindir, cfg.nbdfs > 0, o, display, cfg.host_cuda == GS_SW_ON);
		return GS_EXIT_OK;
	}

	/*
	 * NVIDIA's files next. The step refuses before it writes anything and rolls its own changes back
	 * when it fails, so a failure here leaves NVIDIA's module and plugin as they were. The vgpud
	 * drop-in and the config, which make nvidia-vgpud load the hook, are written only after it.
	 */
	if (!o->skip_driver) {
		char driver[GS_PATH_MAX];
		const char *source = pkgkernel[0] ? pkgkernel : gs_nvidia_source_default();
		const char *argv[DRIVER_ARGV_MAX];
		char why[1024];
		struct utsname u;
		int dr;
		char have_dir[GS_PATH_MAX], have_version[32];

		/*
		 * NVIDIA's CUDA libraries are asked of the driver step when host CUDA is on and they are not
		 * all in place where NVIDIA's installer puts them, or when a Linux driver package is named,
		 * which may be another version.
		 */
		if (gs_nvlibs_libdir(gs_run_capture, nvdir, sizeof(nvdir)))
			nvdir[0] = '\0';
		cuda_stage = cfg.host_cuda == GS_SW_ON &&
			     (o->companion_file ||
			      gs_nvlibs_state(&gs_nvset_cuda, manifest, have_dir, sizeof(have_dir), have_version, sizeof(have_version), why, sizeof(why)) != 1 ||
			     strcmp(have_dir, nvdir) != 0);
		/* The same for NVIDIA's graphics libraries, which also need a Linux driver package of the version the NVKMS core was stamped with. */
		desktop_stage = want_desktop &&
				(o->companion_file ||
				 gs_nvlibs_state(&gs_nvset_desktop, manifest, have_dir, sizeof(have_dir), have_version, sizeof(have_version), why, sizeof(why)) != 1 ||
				 strcmp(have_dir, nvdir) != 0);

		gs_pathf(driver, sizeof(driver), "%s/geforce-sriov-driver", bindir);
		{
			struct driver_args da = { .driver = driver, .input_flag = "--source", .input = source, .display = display,
						  .host_cuda = cfg.host_cuda == GS_SW_ON, .o = o, .cuda_stage = cuda_stage,
						  .desktop_stage = desktop_stage };

			driver_selection(&da, GS_LIVE_SYSFS, &cfg);
			driver_argv(argv, &da);
		}
		printf("\n== NVIDIA's files: %s --source %s", driver, source);
		if (display)
			printf(" --display");
		if (cfg.host_cuda == GS_SW_ON)
			printf(" --host-cuda");
		printf("\n");
		printf("This may build NVIDIA's module for %s, which can take a few minutes; progress is in %s\n",
		       uname(&u) == 0 ? u.release : "the running kernel", GS_DRIVER_LOG);
		fflush(stdout);
		dr = gs_driver_step(argv, GS_DRIVER_LOG, why, sizeof(why), &drv);
		if (dr != 0) {
			driver_failed(driver, dr);
			/* A refusal comes before the first change; a failure is rolled back. Either way nothing of NVIDIA's moved. */
			fprintf(stderr, ": NVIDIA's module and plugin are as they were%s.\n",
				o->driver_file ? "; what NVIDIA's installer installed stays" : "");
			/* The log's last lines, printed by gs_driver_step, already end with the cause. */
			/* Nothing of this run stays: the next install starts as this one did. A previous install's files come back as they were. */
			gs_install_state_rollback(x, state_from, stamp_new, stamp);
			gs_install_prev_drop(x);
			x->m.n = state_from;
			if (state_from ? gs_manifest_save(manifest, &x->m) : unlink(manifest) && errno != ENOENT)
				fprintf(stderr, "geforce-sriov: updating %s failed\n", manifest);
			fprintf(stderr, "geforce-sriov's own files laid down by this run are removed; %s and\n"
				"%s are not written.\n"
				"The lines above give the reason. Fix it, then run the same command again.\n",
				VGPUD_DROPIN, GS_CONFIG_PATH);
			if (display || cfg.host_cuda == GS_SW_ON)
				fprintf(stderr, "The host console needs NVIDIA's download (--vgpu-bundle) and --nvkms-source, and host CUDA needs\n"
					"NVIDIA's download. --display=off and --host-cuda=off leave those modules out.\n");
			else
				fprintf(stderr, "To install geforce-sriov without building NVIDIA's module, use --skip-driver\n"
					"(manual path: " GS_DOCS_URL "driver-patch.md).\n");
			r = external || dr != GS_EXIT_REFUSED ? GS_EXIT_FAIL : GS_EXIT_REFUSED;
			free(x);
			return r;
		}
		/*
		 * Unless the step found its build already installed, it replaced NVIDIA's module or plugin: a
		 * later refusal no longer changed nothing.
		 */
		if (drv == GS_DRIVER_CHANGED)
			x->written = 1;
	}
	/* Past the driver step nothing rolls back: the copies of the files this run replaced are no longer needed. */
	past_driver = 1;
	gs_install_prev_drop(x);
	if ((r = drop_dm_dropin(x, dropin)))
		goto fail;
	/*
	 * Host CUDA: NVIDIA's CUDA libraries, which the driver step took from the Linux driver package, or
	 * their removal. They change nothing that a boot picks up, so they do not count as a change
	 * that asks for a power cycle; they are in the manifest all the same.
	 */
	{
		int written = x->written;
		const struct gs_nvdest cuda_dest = { GS_CUDA_STAGE, NULL };
		struct gs_nvdest gl_dest = { GS_GL_STAGE, NULL };
		char accept[128] = "";
		struct utsname un;
		struct gs_build bld;

		/* The graphics libraries are only installed in the version that the installed nvidia.ko accepts. */
		if (uname(&un) == 0 && gs_driver_build_read(GS_DRIVER_BUILD, un.release, NULL, &bld) != GS_BUILD_ABSENT)
			gs_copy(accept, sizeof(accept), bld.client_accept[0] ? bld.client_accept : bld.driver_version);
		if (accept[0])
			gl_dest.accept = accept;

		cuda_written = gs_nvlibs_sync(x, &gs_nvset_cuda, &cuda_dest, cfg.host_cuda == GS_SW_ON, live ? &nv_io : NULL);
		/* Host desktop likewise: the libraries and the small files that point to them, or their removal. */
		desktop_written = gs_nvlibs_sync(x, &gs_nvset_desktop, &gl_dest,
						 want_desktop ? GS_NVLIBS_ON : 0,
						 live ? &nv_io : NULL);
		x->written = written;
	}
	if ((r = put_selection(x, src, subst, &cfg, config_changed, cfgfile, &reg)))
		goto fail;
	if (live && (r = put_identities(x, GS_LIVE_SYSFS, &cfg, o->ndevices > 0, &(int){ 0 })))
		goto fail;
	if (live && (r = put_type_table("", GS_LIVE_SYSFS, &cfg)))
		goto fail;
	/* The selection and identities came after the drop above, and nothing after them rolls back: no previous copy outlives the run. */
	gs_install_prev_drop(x);
	if ((r = gs_manifest_save(manifest, &x->m))) {
		fprintf(stderr, "geforce-sriov: writing %s failed: %s\n", manifest, strerror(-r));
		free(x);
		return GS_EXIT_FAIL;
	}
	/* No file was installed, replaced or removed, and the driver step built nothing. */
	changed_files = x->written;
	if (live) {
		char iso[GS_PATH_MAX];

		gs_pathf(iso, sizeof(iso), "%s/" GS_GT_NAME, sharedir);
		gs_guesttools_live(o, iso, gt_drv);
	}
	free(x);

	{
		struct utsname tu;
		struct gs_install_tail tail = { gs_run, gs_run_capture, "", GS_LIVE_SYSFS, "/tmp", "", o->from_setup, changed_files,
						cuda_written, desktop_written };

		tail.release = uname(&tu) == 0 ? tu.release : "";
		return gs_install_tail(&tail, &cfg);
	}
fail:
	if (!past_driver) {
		/* Nothing of this run stays: the next install starts as this one did. A previous install's files come back as they were. */
		gs_install_state_rollback(x, state_from, stamp_new, stamp);
		gs_install_prev_drop(x);
		x->m.n = state_from;
		if (state_from ? gs_manifest_save(manifest, &x->m) : unlink(manifest) && errno != ENOENT)
			fprintf(stderr, "geforce-sriov: updating %s failed\n", manifest);
		fprintf(stderr, "geforce-sriov's own files laid down by this run are removed, and %s and %s are not written.\n"
			"Fix the cause named above, then run the same command again.%s\n", VGPUD_DROPIN, GS_CONFIG_PATH,
			o->driver_file ? " What NVIDIA's installer installed stays." : "");
		r = o->driver_file || r != -EEXIST ? GS_EXIT_FAIL : GS_EXIT_REFUSED;
		free(x);
		return r;
	}
	gs_install_prev_drop(x);
	x->written |= cuda_written | desktop_written;
	fprintf(stderr, "This run was past the point where it can roll back, so geforce-sriov's files stay as written%s.\n"
		"Fix the cause named above, then run the same command again, or remove it all with `sudo geforce-sriov uninstall`.\n",
		drv == GS_DRIVER_CHANGED ? ", and NVIDIA's module and plugin stay replaced by the build this run made (uninstall puts NVIDIA's back)" : "");
	/* Keep a manifest of what was written so uninstall can remove it; its directory may not be made yet. */
	if ((r = make_dirs(x, GS_STATE_DIR)) || (r = gs_manifest_save(manifest, &x->m)))
		fprintf(stderr, "geforce-sriov: writing %s failed: %s\n", manifest, strerror(-r));
	free(x);
	return GS_EXIT_FAIL;
}

/*
 * The identity of each selected card, recorded next to its address in GS_SELECTION. With refresh (the
 * command named the cards) every card is read now; without it the lines already recorded stay, so a plain
 * install never records over a card that is not the one that was selected. Returns 0, or -errno.
 */
static int put_identities(struct ctx *x, const char *sys, const struct gs_config *cfg, int refresh, int *changed)
{
	struct gs_ident old[GS_CFG_MAX_BDFS], now[GS_CFG_MAX_BDFS];
	char dir[GS_PATH_MAX], text[4096];
	unsigned int nold = 0, n;
	int len, written = x->written, r;

	if (gs_pathf(dir, sizeof(dir), "%s%s", x->destdir, GS_STATE_DIR))
		return -ENAMETOOLONG;
	if (gs_selection_read(dir, old, &nold))
		nold = 0;
	n = gs_selection_collect(sys, cfg->bdfs, cfg->nbdfs, old, nold, refresh, now);
	if ((len = gs_selection_render(now, n, text, sizeof(text))) < 0)
		return -EOVERFLOW;
	for (unsigned int i = 0; i < n; i++) {
		unsigned int j;

		for (j = 0; j < nold; j++)
			if (strcmp(old[j].pf.str, now[i].pf.str) == 0 && old[j].device == now[i].device &&
			    old[j].subvendor == now[i].subvendor && old[j].subdevice == now[i].subdevice)
				break;
		if (j == nold)
			printf("recorded the card at %s: %04x:%04x (subsystem %04x:%04x); a card that is not this one is not\n"
			       "activated there\n", now[i].pf.str, now[i].vendor, now[i].device, now[i].subvendor,
			       now[i].subdevice);
	}
	x->written = 0;
	r = put(x, GS_SELECTION, text, (size_t)len, 0644);
	*changed = x->written;
	x->written = written;
	return r;
}

/* ", " between names, for the lists of flags in the refusal. */
static void gs_flag_add_name(char *buf, size_t len, const char *name)
{
	size_t n = strlen(buf);

	snprintf(buf + n, len - n, "%s%s", n ? ", " : "", name);
}

/*
 * What the installed copy takes from install: a change of the selection (--device, --disable-d3cold, --display=...,
 * --type and the per-card --vfs ADDRESS=N, --type ADDRESS=N, --vf-types and --frame-rate-cap, the scheduler options), and any
 * setting whose value is the one installed (the command setup prints names them all, so it must run on the host it set up). Host
 * CUDA, host desktop, --ari, --msix or --vfs N is a change of the installation: it goes through the source folder (R3). The files
 * of the install (NVIDIA's download and the files setup unpacked from it, --nvkms-source, the license consent) copy nothing
 * here and are named in inert. Returns 1 when o is taken; else 0, and bad lists the flags it does not take (empty for an
 * install with no option at all).
 */
int gs_installed_copy_takes(const struct gs_install_opts *o, const struct gs_config *cfg, char *bad, size_t blen, char *inert, size_t ilen)
{
	int given = o->ndevices || o->disable_d3cold || o->display_set || o->type || o->ncard || o->sched_set ||
		    o->guest_set || o->guest_iso;

	bad[0] = 0;
	if (inert)
		inert[0] = 0;
#define NAME(cond, text) do { if (cond) { gs_flag_add_name(bad, blen, text); } } while (0)
#define INERT(cond, text) do { if ((cond) && inert) { gs_flag_add_name(inert, ilen, text); } } while (0)
	NAME(o->prefix, "--prefix");
	NAME(o->destdir && o->destdir[0], "--destdir");
	NAME(o->source, "--source");
	NAME(o->skip_driver, "--skip-driver");
	NAME(o->host_cuda_set && (cfg->host_cuda == GS_SW_ON) != !!o->host_cuda, o->host_cuda ? "--host-cuda=on" : "--host-cuda=off");
	NAME(o->host_desktop_set && o->host_desktop != cfg->host_desktop,
	     o->host_desktop == GS_DESKTOP_ON ? "--host-desktop=on" : "--host-desktop=off");
	NAME(o->ov.ari != GS_SW_UNSET && o->ov.ari != cfg->ari, "--ari");
	NAME(o->ov.msix != GS_SW_UNSET && o->ov.msix != cfg->msix, "--msix");
	NAME(o->vfs && o->vfs != cfg->vfs, "--vfs N");
	INERT(o->bundle, "--vgpu-bundle");
	INERT(o->driver_file, "--host-driver");
	INERT(o->accept_nvidia_license, "--accept-nvidia-license");
	INERT(o->companion_file, "--linux-driver");
	INERT(o->nvkms_source, "--nvkms-source");
#undef NAME
#undef INERT
	given = given || o->host_cuda_set || o->host_desktop_set || o->ov.ari != GS_SW_UNSET ||
		o->ov.msix != GS_SW_UNSET || o->vfs;
	return given && !bad[0];
}

/*
 * What the installed copy takes from a person: the commands it prints itself, the moved-GPU recovery of the selection
 * refusals (--device ADDRESS..., with --disable-d3cold or --display=off) or the guest tools ISO (--guest-tools-iso FILE alone).
 * Every other change is setup's. Returns 1 when o is one of them; else 0 with bad naming what is not taken.
 */
int gs_installed_copy_person(const struct gs_install_opts *o, const struct gs_config *cfg, char *bad, size_t blen)
{
	struct gs_install_opts rest = *o;
	char inert[160];

	if (!gs_installed_copy_takes(o, cfg, bad, blen, inert, sizeof(inert)))
		return 0;
	rest.ndevices = 0;
	rest.disable_d3cold = 0;
	rest.guest_iso = NULL;
	if (o->ndevices && rest.display_set && rest.display == GS_DISPLAY_OFF)
		rest.display_set = 0;
	if (!(o->ndevices ? !o->guest_iso : o->guest_iso && !o->disable_d3cold && !o->display_set) ||
	    gs_installed_copy_takes(&rest, cfg, bad, blen, NULL, 0) || inert[0]) {
		snprintf(bad, blen, "a change of settings (from you it takes only the --device form a refusal prints, or --guest-tools-iso FILE)");
		return 0;
	}
	return 1;
}


/*
 * The activate units' TimeoutStartSec follows the number of selected cards, so a selection change from
 * the installed copy (which has no unit template) rewrites that one line of each unit it installed. A unit
 * that is not the installed copy any more is kept, and the command says so.
 */
static int unit_start_timeout(struct ctx *x, const char *target, const char *num)
{
	static const char key[] = "\nTimeoutStartSec=";
	char full[GS_PATH_MAX], *data, *at, *end, *out;
	struct entry *e = gs_manifest_find(&x->m, 'f', target);
	size_t len, off;
	int r;

	if (!e)
		return 0;
	if (gs_pathf(full, sizeof(full), "%s%s", x->destdir, target))
		return -ENAMETOOLONG;
	if (!gs_exists(full))
		return 0;
	if (gs_manifest_owns(full, e->sha) != OWN_YES) {
		printf("kept %s: it was edited since install; its TimeoutStartSec is as it was\n", full);
		return 0;
	}
	if ((r = gs_read_whole(full, &data, &len, 1 << 20)))
		return r;
	if (!(at = strstr(data, key)) || !(end = strchr(at + 1, '\n'))) {
		free(data);
		return 0;
	}
	off = (size_t)(at - data) + sizeof(key) - 1;
	if (!(out = malloc(len + strlen(num) + 1))) {
		free(data);
		return -ENOMEM;
	}
	memcpy(out, data, off);
	memcpy(out + off, num, strlen(num));
	memcpy(out + off + strlen(num), end, len - (size_t)(end - data));
	r = put(x, target, out, off + strlen(num) + (len - (size_t)(end - data)), 0644);
	free(out);
	free(data);
	return r;
}

static int select_start_timeout(struct ctx *x, const struct gs_config *cfg)
{
	char num[16];
	int r;

	snprintf(num, sizeof(num), "%u", gs_activate_start_timeout_s(cfg->nbdfs, gs_config_vfs_largest(cfg)));
	if ((r = unit_start_timeout(x, UNIT_DIR "/" GS_UNIT_ACTIVATE, num)))
		return r;
	return unit_start_timeout(x, UNIT_DIR "/" GS_UNIT_ACTIVATE_FINISH, num);
}

/* What a changed config costs: nothing waits, activation applies it with no reload, or the next boot does. */
enum config_cost { CFG_COST_NONE, CFG_COST_ACTIVATE, CFG_COST_REBOOT };

/* The value of key in a rendered config (a line "key=value"), or NULL. *len is its length. */
static const char *cfg_value(const char *text, const char *key, size_t *len)
{
	size_t kl = strlen(key);

	for (const char *l = text; *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : l + strlen(l)) {
		const char *nl = strchr(l, '\n');

		if (l[0] != '#' && strncmp(l, key, kl) == 0 && l[kl] == '=') {
			*len = nl ? (size_t)(nl - (l + kl + 1)) : strlen(l + kl + 1);
			return l + kl + 1;
		}
	}
	return NULL;
}

/*
 * The cost of every key of a that is not in b with the same value, or is in b only (when b_only is set). Keys are the ones
 * gs_config_render writes. Activation applies the vGPU types and the frame-rate caps itself; the guest tools ISO and the
 * patched plugin copy change nothing that is loaded or running. Every other key (ari, msix, vfs, display, host_cuda, the
 * scheduler, which NVIDIA's driver reads when its module loads, ... and any key a later version adds) waits for the boot.
 */
static enum config_cost keys_cost(const char *a, const char *b, int b_only)
{
	static const struct {
		const char *key;
		enum config_cost cost;
		int prefix; /* the key starts with it (vfs.<address>) */
	} cheap[] = {
		{ "type.", CFG_COST_ACTIVATE, 1 }, { "vf_types.", CFG_COST_ACTIVATE, 1 }, { "frame_rate_cap.", CFG_COST_ACTIVATE, 1 },
		{ "guest_tools", CFG_COST_NONE, 1 },
	};
	enum config_cost cost = CFG_COST_NONE;

	for (const char *l = a; *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : l + strlen(l)) {
		const char *eq = strchr(l, '='), *nl = strchr(l, '\n'), *v;
		char key[96];
		size_t kl, vl, vl2 = 0;
		enum config_cost c = CFG_COST_REBOOT;

		if (l[0] == '#' || !eq || (nl && eq > nl))
			continue;
		kl = (size_t)(eq - l);
		if (kl >= sizeof(key))
			kl = sizeof(key) - 1;
		memcpy(key, l, kl);
		key[kl] = '\0';
		if (strcmp(key, "bdfs") == 0)
			continue; /* the selection is judged by its addresses */
		vl = nl ? (size_t)(nl - (eq + 1)) : strlen(eq + 1);
		v = cfg_value(b, key, &vl2);
		if (v && vl == vl2 && memcmp(v, eq + 1, vl) == 0)
			continue;
		if (b_only && v)
			continue;
		for (size_t i = 0; i < sizeof(cheap) / sizeof(cheap[0]); i++)
			if (cheap[i].prefix ? strncmp(key, cheap[i].key, strlen(cheap[i].key)) == 0 : strcmp(key, cheap[i].key) == 0) {
				c = cheap[i].cost;
				break;
			}
		if (c > cost)
			cost = c;
	}
	return cost;
}

static enum config_cost config_change_cost(const struct gs_config *old, const struct gs_config *now)
{
	char a[16384], b[16384];
	enum config_cost cost, other;

	if (gs_config_render(old, a, sizeof(a)) < 0 || gs_config_render(now, b, sizeof(b)) < 0)
		return CFG_COST_REBOOT;
	cost = keys_cost(a, b, 0);
	other = keys_cost(b, a, 1);
	if (other > cost)
		cost = other;
	for (unsigned int i = 0; i < now->nbdfs; i++)
		if (!gs_addr_listed(old->bdfs, old->nbdfs, now->bdfs[i].str))
			return CFG_COST_REBOOT;
	for (unsigned int i = 0; i < old->nbdfs; i++)
		if (!gs_addr_listed(now->bdfs, now->nbdfs, old->bdfs[i].str))
			return CFG_COST_REBOOT;
	return cost;
}

/* The manifest of what a selection change put, with no previous copy left beside it: uninstall removes the manifest's files and nothing else. */
static int select_save(struct ctx *x, const char *manifest)
{
	gs_install_prev_drop(x);
	return gs_manifest_save(manifest, &x->m);
}

int gs_install_select(const struct gs_install_opts *o, const struct gs_select_env *env)
{
	char cfgfile[GS_PATH_MAX], manifest[GS_PATH_MAX], statedir[GS_PATH_MAX], err[512], why[1024], text[GS_PATH_MAX + 1024];
	struct gs_config cfg, old;
	struct gs_host h;
	struct gs_build b;
	char built_modules[96] = "", built_release[128] = "";
	enum gs_driver_result drv = GS_DRIVER_UNCHANGED;
	struct ctx *x;
	int r, need, cfg_changed, rec_changed, n, have_b;
	struct driver_args sel = { 0 };
	struct registry_plan reg;

	if (gs_pathf(cfgfile, sizeof(cfgfile), "%s%s", env->destdir, GS_CONFIG_PATH) ||
	    gs_pathf(manifest, sizeof(manifest), "%s%s", env->destdir, GS_MANIFEST) ||
	    gs_pathf(statedir, sizeof(statedir), "%s%s", env->destdir, GS_STATE_DIR))
		return GS_EXIT_FAIL;
	if (gs_config_load(cfgfile, &cfg, err, sizeof(err))) {
		fprintf(stderr, "geforce-sriov: existing config is invalid, fix or remove it: %s\n", err);
		return GS_EXIT_REFUSED;
	}
	if (!cfg.present || cfg.nbdfs == 0) {
		fprintf(stderr, "geforce-sriov: refused, nothing changed: no GPU is selected yet, and selecting the first one also\n"
			"enables the boot units, which only the source folder installs. In the folder geforce-sriov was built in,\n"
			"run: sudo ./geforce-sriov setup\n");
		return GS_EXIT_REFUSED;
	}
	old = cfg;
	if (!(x = calloc(1, sizeof(*x))))
		return GS_EXIT_FAIL;
	x->destdir = env->destdir;
	if ((r = gs_manifest_load(manifest, &x->m))) {
		fprintf(stderr, "geforce-sriov: %s is unreadable or corrupt (%s)\n", manifest, strerror(-r));
		free(x);
		return GS_EXIT_FAIL;
	}
	if (!gs_manifest_find(&x->m, 'f', GS_CONFIG_PATH)) {
		fprintf(stderr, "geforce-sriov: %s exists and was not written by geforce-sriov; edit it yourself (see config.example) or remove it, then rerun\n",
			cfgfile);
		free(x);
		return GS_EXIT_REFUSED;
	}
	/* The cards named are checked as install checks them, before anything is written. */
	for (unsigned int i = 0; i < o->ndevices; i++) {
		struct gs_card c;

		gs_card_inspect(env->sys, &o->devices[i], &c);
		if (gs_check_selectable(&c, err, sizeof(err))) {
			fprintf(stderr, "geforce-sriov: refused --device: %s\n", err);
			free(x);
			return GS_EXIT_REFUSED;
		}
	}
	if (o->ndevices)
		gs_config_select(&cfg, o->devices, o->ndevices);
	if (o->display_set)
		cfg.display = o->display;
	{
		char aw[512];

		if (gs_plan_apply_opts(&cfg, o, aw, sizeof(aw)) < 0) {
			fprintf(stderr, "geforce-sriov: refused, nothing changed: %s\n", aw);
			free(x);
			return GS_EXIT_REFUSED;
		}
	}
	if (gs_desktop_check(&cfg, 1, err, sizeof(err))) {
		fprintf(stderr, "geforce-sriov: refused, nothing changed: %s\n", err);
		free(x);
		return GS_EXIT_REFUSED;
	}
	if (o->disable_d3cold) {
		struct gs_addr laptops[GS_CFG_MAX_BDFS];

		if (!gs_laptop_gpus(env->sys, cfg.bdfs, cfg.nbdfs, laptops)) {
			free(x);
			return gs_d3cold_usage();
		}
		cfg.d3cold_off = 1;
	}
	/* The registry file the new selection needs, and the refusals before anything is written. */
	if ((r = registry_plan(x, env->sys, &cfg, &reg))) {
		free(x);
		return r;
	}
	{
		struct gs_host jh = { .sys = env->sys, .build = env->build };

		if ((r = vfs_judge(&jh, &cfg))) {
			free(x);
			return r;
		}
	}
	need = host_console(env->sys, &cfg);

	memset(&h, 0, sizeof(h));
	h.sys = env->sys;
	h.state_dir = statedir;
	h.build = env->build;
	/*
	 * The driver step runs when the installed build has the other display setting, or was built with other choices than the new
	 * selection needs (build_choices_differ(): the Ada rows, the Blackwell VF count, gr-caps, the type table's rows).
	 */
	have_b = gs_build_identity(env->build, gs_is_live_root(env->sys), &b);
	driver_selection(&sel, env->sys, &cfg);
	if (have_b && b.record_read &&
	    strcmp(b.rec_kernel, b.release) == 0 &&
	    ((b.display >= 0 && b.display != need) || build_choices_differ(b.record, &sel))) {
		char args[GS_SEL_CMD_MAX], forms[GS_SEL_FORMS_MAX];
		const char *argv[DRIVER_ARGV_MAX];

		struct utsname u;
		const char *release = env->release;
		int dr;

		if (need) {
			gs_selection_command(cfg.bdfs, cfg.nbdfs, cfg.d3cold_off, NULL, args, sizeof(args));
			if (gs_display_forms(&h, args + strlen("sudo geforce-sriov install "), forms, sizeof(forms))) {
				fprintf(stderr, "geforce-sriov: refused, nothing changed: this selection has the boot display GPU, and the\n"
					"installed build has no display modules. Building them needs the Linux driver package and NVIDIA's public kernel\n"
					"source, and no earlier install kept them. Run one of:\n%s", forms);
				free(x);
				return GS_EXIT_REFUSED;
			}
		}
		if (!release && uname(&u) == 0)
			release = u.release;
		if (!release) {
			fprintf(stderr, "geforce-sriov: cannot read the release of the running kernel\n");
			free(x);
			return GS_EXIT_FAIL;
		}
		if (env->before_driver && gs_livepatch_needed(env->sys, &cfg, NULL) &&
		    (r = env->before_driver(release))) {
			free(x);
			return r;
		}

		snprintf(built_release, sizeof(built_release), "%s", release);
		snprintf(built_modules, sizeof(built_modules), "nvidia%s%s", need ? ", nvidia-modeset, nvidia-drm" : "",
			 cfg.host_cuda == GS_SW_ON ? ", nvidia-uvm" : "");
		sel.driver = env->driver, sel.input_flag = "--kernel", sel.input = release, sel.display = need;
		sel.host_cuda = cfg.host_cuda == GS_SW_ON;
		driver_argv(argv, &sel);
		printf("\n== NVIDIA's files: %s --retained --kernel %s %s\n", env->driver, release, need ? "--display" : "--no-display");
		printf("This may build NVIDIA's module for %s, which can take a few minutes; progress is in %s\n", release, env->driver_log);
		fflush(stdout);
		dr = gs_driver_step(argv, env->driver_log, why, sizeof(why), &drv);
		if (dr != 0) {
			driver_failed(env->driver, dr);
			fprintf(stderr, ": NVIDIA's module and plugin are as they were, and the config is not written.\n"
				"The lines above give the reason. Fix it, then run the same command again.\n");
			free(x);
			return dr == GS_EXIT_REFUSED ? GS_EXIT_REFUSED : GS_EXIT_FAIL;
		}
	}
	n = gs_config_render(&cfg, text, sizeof(text));
	x->written = 0;
	r = n < 0 ? -EOVERFLOW : put(x, GS_CONFIG_PATH, text, (size_t)n, 0644);
	cfg_changed = x->written;
	if (r) {
		fprintf(stderr, "geforce-sriov: installing %s failed: %s\n", GS_CONFIG_PATH, strerror(-r));
		gs_install_prev_drop(x);
		free(x);
		return GS_EXIT_FAIL;
	}
	if ((r = select_start_timeout(x, &cfg))) {
		fprintf(stderr, "geforce-sriov: installing %s failed: %s\n", GS_UNIT_ACTIVATE, strerror(-r));
		select_save(x, manifest);
		free(x);
		return GS_EXIT_FAIL;
	}
	/* put_registry says what failed. */
	if ((r = put_registry(x, &reg))) {
		select_save(x, manifest);
		free(x);
		return GS_EXIT_FAIL;
	}
	/* The keeper's units follow the cap: a first card with a cap of its own places them, the last one removed takes them away. */
	{
		char bindir[GS_PATH_MAX], *slash;

		/* The driver step sits beside the program (package_files). */
		gs_copy(bindir, sizeof(bindir), env->driver);
		if ((slash = strrchr(bindir, '/')))
			*slash = '\0';
		if ((r = put_keeper_units(x, &cfg, bindir))) {
			fprintf(stderr, "geforce-sriov: installing %s failed: %s\n", GS_UNIT_RETYPE_PATH, strerror(-r));
			select_save(x, manifest);
			free(x);
			return GS_EXIT_FAIL;
		}
	}
	if ((r = put_identities(x, env->sys, &cfg, o->ndevices > 0, &rec_changed))) {
		fprintf(stderr, "geforce-sriov: installing %s failed: %s\n", GS_SELECTION, strerror(-r));
		/* The config is in place; keep the manifest of it. */
		select_save(x, manifest);
		free(x);
		return GS_EXIT_FAIL;
	}
	if ((r = select_save(x, manifest))) {
		fprintf(stderr, "geforce-sriov: writing %s failed: %s\n", manifest, strerror(-r));
		free(x);
		return GS_EXIT_FAIL;
	}
	free(x);
	if (put_type_table(env->destdir, env->sys, &cfg)) {
		fprintf(stderr, "geforce-sriov: the selection is saved. Fix the cause named above, then run: sudo geforce-sriov activate\n");
		return GS_EXIT_FAIL;
	}
	/* Under setup the instructions are setup's: it activates or names the reboot itself, so one closing block, not two. */
	if (o->from_setup) {
		if (drv == GS_DRIVER_CHANGED)
			printf("\nThe selection is saved, and NVIDIA's modules for %s were rebuilt and installed (%s), because the new selection\n"
			       "needs another build.\nVMs that name VFs of a GPU that moved must name its new VFs.\n", built_release, built_modules);
		else if (cfg_changed)
			printf("\nThe selection is saved, and no file was copied.\nVMs that name VFs of a GPU that moved must name its new VFs.\n");
		else if (rec_changed)
			printf("\nThe selection is as it was; only the record of the cards changed.\n");
		else
			printf("\nNothing changed: the selection and the record of the cards were already as given.\n");
	} else if (drv == GS_DRIVER_CHANGED)
		printf("\nThe selection is saved, and NVIDIA's modules for %s were rebuilt and installed (%s), because the new selection\n"
		       "needs another build. The reboot loads them: reboot the machine.\n"
		       "VMs that name VFs of a GPU that moved must name its new VFs.\n", built_release, built_modules);
	else if (cfg_changed) {
		switch (config_change_cost(&old, &cfg)) {
		case CFG_COST_NONE:
			/* The file was written in its canonical form with the same settings: nothing waits. */
			printf("\nThe config was written again with the same settings, and no file was copied. Nothing waits for a\n"
			       "reboot or an activation because of it.\n");
			break;
		case CFG_COST_ACTIVATE:
			printf("\nThe settings are saved, and no file was copied. Activation applies them: stop the VMs that use the card,\n"
			       "then run: sudo geforce-sriov activate\n");
			break;
		default:
			printf("\nThe selection is saved, and no file was copied. It takes effect at the next boot: reboot the machine.\n"
			       "VMs that name VFs of a GPU that moved must name its new VFs.\n");
		}
	}
	else if (rec_changed)
		printf("\nThe selection is as it was; only the record of the cards changed. That needs no reboot by itself;\n"
		       "reboot the machine if an earlier change still waits for it.\n");
	else
		printf("\nNothing changed: the selection and the record of the cards were already as given. Reboot the machine\n"
		       "only if an earlier change still waits for it.\n");
	return GS_EXIT_OK;
}

/* 1 when DKMS is installed and holds pkg at this version: the condition for making sure it is installed for another kernel. */
static int dkms_managed(const struct gs_dkms_pkg *pkg)
{
	char prog[GS_PATH_MAX], tree[GS_PATH_MAX];

	return gs_find_program("dkms", prog, sizeof(prog)) == 0 &&
	       !gs_pathf(tree, sizeof(tree), "/var/lib/dkms/%s/" GS_VERSION, pkg->name) && gs_exists(tree);
}

/* pkg installed for release on the live host (named: the kernel the user named, for the advice after a failure). */
static int dkms_ensure_live(const struct gs_dkms_pkg *pkg, const char *release, const char *named)
{
	return gs_dkms_ensure(pkg, gs_run, gs_run_capture, dkms_managed(pkg), release, named);
}

static int select_dkms(const char *release)
{
	return dkms_ensure_live(&gs_dkms_livepatch, release, NULL);
}

/* install from the installed copy, with only selection options: the live host, as root, under the lock. */
static int install_select_live(const struct gs_install_opts *o, const char *bindir)
{
	char driver[GS_PATH_MAX];
	struct gs_select_env env = { GS_LIVE_SYSFS, "", &gs_build_live, driver, GS_DRIVER_LOG, NULL, select_dkms };
	int r;

	if (gs_pathf(driver, sizeof(driver), "%s/geforce-sriov-driver", bindir))
		return GS_EXIT_FAIL;
	if ((r = gs_lock()))
		return r;
	r = gs_install_select(o, &env);
	if (r == GS_EXIT_OK && (o->guest_set || o->guest_iso)) {
		char iso[GS_PATH_MAX];

		/* The installed copy sits in <prefix>/bin; the ISO beside it in <prefix>/share/geforce-sriov. */
		gs_pathf(iso, sizeof(iso), "%s/../share/geforce-sriov/" GS_GT_NAME, bindir);
		gs_guesttools_live(o, iso, NULL);
	}
	return r;
}

static void remove_dir(const char *dir)
{
	struct dirent *de;
	DIR *d = opendir(dir);
	char p[GS_PATH_MAX];

	while (d && (de = readdir(d)))
		if (de->d_name[0] != '.' && !gs_pathf(p, sizeof(p), "%s/%s", dir, de->d_name))
			unlink(p);
	if (d)
		closedir(d);
	rmdir(dir);
}

/*
 * install: NVIDIA's vGPU software download (--vgpu-bundle) gives each driver file the options do not name, unpacked into a folder that
 * is removed when the install ends (nothing of it is kept: a later run reads the download again). The guest drivers for the ISO are read
 * and checked before anything changes. --dry-run lists the download's three files with their SHA-256 and writes nothing.
 */
int gs_cmd_install(const struct gs_install_opts *given)
{
	struct gs_install_opts o = *given;
	struct gs_gt_drivers drv;
	char dir[] = "/var/tmp/geforce-sriov-bundle.XXXXXX", paths[GS_BUNDLE_PARTS][GS_PATH_MAX], p[GS_PATH_MAX];
	int r, made = 0;

	if (o.dry_run) {
		if (o.bundle && (r = gs_bundle_list(o.bundle)))
			return r;
		return install_dry_run(&o);
	}
	if (o.bundle) {
		if (o.destdir && o.destdir[0]) {
			fprintf(stderr, "geforce-sriov: --vgpu-bundle acts on the live system; omit it when staging and\n"
				"pass it to the live install on the target host\n");
			return GS_EXIT_USAGE;
		}
		if (!o.source && !self_dir(p, sizeof(p)) && strlen(p) + sizeof("/geforce-sriov-driver") <= sizeof(p) &&
		    (strcat(p, "/geforce-sriov-driver"), gs_exists(p))) {
			fprintf(stderr, "geforce-sriov: refused, nothing changed: the installed program takes NVIDIA's files through setup. Run: "
				"sudo geforce-sriov setup --vgpu-bundle %s\n", o.bundle);
			return GS_EXIT_REFUSED;
		}
	}
	if (o.bundle) {
		if (!mkdtemp(dir)) {
			fprintf(stderr, "geforce-sriov: cannot make a folder to unpack %s into: %s\n", o.bundle, strerror(errno));
			return GS_EXIT_FAIL;
		}
		made = 1;
		if ((r = gs_bundle_fill(&o, dir, paths)))
			goto out;
	}
	/* Setup builds the ISO with the drivers itself, after its install step: the install it runs places the ISO as it is. */
	memset(&drv, 0, sizeof(drv));
	if (!o.from_setup && (r = gs_guesttools_drivers(o.companion_file, o.windows_driver, &drv)))
		goto out;
	r = install_run(&o, &drv);
out:
	if (made)
		remove_dir(dir);
	return r;
}

/*
 * What `rebuild` says after it made the build for a kernel. The running kernel gets the reboot that loads the new module; a kernel
 * that is not running has its build ready, and it is used when the machine boots that kernel.
 */
void gs_rebuild_done_text(const char *release, const char *running, char *out, size_t len)
{
	if (strcmp(release, running) == 0)
		snprintf(out, len, "NVIDIA's module and plugin for %s are now the build geforce-sriov makes.\n%s", release,
			 "Next: reboot. The GPUs start their VFs at boot; then run: sudo geforce-sriov check\n");
	else
		snprintf(out, len, "NVIDIA's module and plugin for %s are now the build geforce-sriov makes.\n"
				   "The build is ready; it is used when the machine boots that kernel. The running kernel (%s) is not changed.\n",
			 release, running[0] ? running : "unknown");
}

int gs_cmd_rebuild(const char *release)
{
	/* The kernel the user named: the advice after a refusal repeats it, or the next run would be for another kernel. */
	const char *named = release;
	char bindir[GS_PATH_MAX], driver[GS_PATH_MAX], err[512], why[1024];
	enum gs_driver_result drv = GS_DRIVER_CHANGED;
	const char *argv[DRIVER_ARGV_MAX];
	struct gs_config cfg;
	struct utsname u;
	int r, display, dr;
	struct driver_args sel = { 0 };

	if (self_dir(bindir, sizeof(bindir)) || gs_pathf(driver, sizeof(driver), "%s/geforce-sriov-driver", bindir) ||
	    !gs_exists(driver)) {
		fprintf(stderr, "geforce-sriov: refused, nothing changed: rebuild works only on an installed geforce-sriov.\n"
			"Run: sudo geforce-sriov rebuild (the installed command, without ./)\n");
		return GS_EXIT_REFUSED;
	}
	if ((r = gs_lock()))
		return r;
	if (gs_config_load(gs_config_path(), &cfg, err, sizeof(err))) {
		fprintf(stderr, "geforce-sriov: refused, nothing changed: the config is invalid, so the features to build are not\n"
			"known: %s\n", err);
		return GS_EXIT_REFUSED;
	}
	if (!release && uname(&u) == 0)
		release = u.release;
	if (!release) {
		fprintf(stderr, "geforce-sriov: cannot read the release of the running kernel\n");
		return GS_EXIT_FAIL;
	}
	/*
	 * This package builds NVIDIA's proprietary module only: a kernel whose installed nvidia module is NVIDIA's open one is refused
	 * here, before the livepatch module or NVIDIA's files change; its open modules are never rebuilt as proprietary ones.
	 */
	if (gs_nv_module_installed(release, gs_run_capture) == GS_NV_MODULE_OPEN) {
		fprintf(stderr, "geforce-sriov: refused, nothing changed: the nvidia module installed for %s is NVIDIA's open one (its license says so), and this\n"
			"package builds NVIDIA's proprietary module only. Run NVIDIA's installer with --kernel-module-type=proprietary\n"
			"(`sudo ./geforce-sriov setup --vgpu-bundle PATH` in the source folder runs it), then run rebuild again.\n", release);
		return GS_EXIT_REFUSED;
	}
	/* First the livepatch module for that kernel: without it NVIDIA's module there is of no use. It is needed only for a card that hides its capabilities. */
	if (gs_livepatch_needed_src(GS_LIVE_SYSFS, &cfg, NULL, 1) && (r = dkms_ensure_live(&gs_dkms_livepatch, release, named)))
		return r;
	display = host_console(GS_LIVE_SYSFS, &cfg);
	printf("Host CUDA: %s.\n", cfg.host_cuda == GS_SW_ON ? "enabled" : "disabled");
	sel.driver = driver, sel.input_flag = "--kernel", sel.input = release, sel.display = display;
	sel.host_cuda = cfg.host_cuda == GS_SW_ON;
	driver_selection(&sel, GS_LIVE_SYSFS, &cfg);
	driver_argv(argv, &sel);
	printf("\n== NVIDIA's files: %s --retained --kernel %s%s%s%s%s%s\n", driver, release, display ? " --display" : "",
	       cfg.host_cuda == GS_SW_ON ? " --host-cuda" : "", sel.ada ? " --ada-selected" : "", sel.ada_host ? " --ada-host-use" : "",
	       sel.idx39 ? " --display-idx39" : "");
	printf("This may build NVIDIA's module for %s, which can take a few minutes; progress is in %s\n", release,
	       GS_DRIVER_LOG);
	fflush(stdout);
	dr = gs_driver_step(argv, GS_DRIVER_LOG, why, sizeof(why), &drv);
	if (dr != 0) {
		driver_failed(driver, dr);
		/* The log's last lines, printed by gs_driver_step, already end with the cause and the next step. */
		fprintf(stderr, ": NVIDIA's module and plugin for %s are as they were.\n"
			"The lines above give the reason. Fix it, then run `sudo geforce-sriov rebuild%s%s` again.\n", release,
			named ? " --kernel " : "", named ? named : "");
		return dr == GS_EXIT_REFUSED ? GS_EXIT_REFUSED : GS_EXIT_FAIL;
	}
	if (drv == GS_DRIVER_UNCHANGED) {
		printf("\nNothing changed: NVIDIA's module and plugin for %s already are the build geforce-sriov makes.\n", release);
	} else {
		struct utsname run;
		char text[512];

		gs_rebuild_done_text(release, uname(&run) == 0 ? run.release : "", text, sizeof(text));
		printf("\n%s", text);
	}
	/* A failure the kernel hook reported for this kernel is over once the whole rebuild is. */
	if (!strchr(release, '/')) {
		char mark[GS_PATH_MAX];

		if (!gs_pathf(mark, sizeof(mark), GS_KERNEL_HOOK_FAILED "/%s", release))
			unlink(mark);
	}
	return GS_EXIT_OK;
}
