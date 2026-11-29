// SPDX-License-Identifier: MIT
/*
 * The guest tools ISO on the host (include/gs_guesttools.h).
 *
 * Where the file lives: on a Proxmox host in the storage the config names (`pvesm path STORAGE:iso/NAME` says where; the storage
 * must hold ISO images), elsewhere in <state>/guest-tools/. The record <state>/guest-tools.rec says what was placed
 * ("volume<TAB>path"), so uninstall removes exactly that and nothing else.
 *
 * A Proxmox VM refers to the file by its volume ID in a drive line (`ide2: local:iso/NAME,media=cdrom`). Every change of a drive goes
 * through `qm set`, after the same backup of the VM definition that `vm attach` makes. No VM definition is ever left naming a file
 * that is gone: uninstall empties the drives first, and keeps the file when one cannot be emptied.
 */
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "gs_bundle.h"
#include "gs_guesttools.h"
#include "gs_internal.h"

#ifndef GS_GUEST_TOOLS_SHA256
#error "build with -DGS_GUEST_TOOLS_SHA256=\"<the line of guest-tools/iso.sha256>\" (the Makefile does)"
#endif

const char *gs_guesttools_pin = GS_GUEST_TOOLS_SHA256;

/* The files of guest-tools/ with their SHA-256, as the Makefile lists them (src/gs_guest_tree.inc). */
static const struct gs_gt_file tree_files[] = {
#include "gs_guest_tree.inc"
};

const struct gs_gt_file *gs_guesttools_tree(size_t *count)
{
	*count = sizeof(tree_files) / sizeof(tree_files[0]);
	return tree_files;
}

#define QM_MS 60000u
#define VOLID_MAX (GS_STORAGE_ID_MAX + 80)

static const char *R(const struct gs_host *h)
{
	return h->root ? h->root : "";
}

static const char *state_dir(const struct gs_host *h)
{
	return h->state_dir ? h->state_dir : GS_STATE_DIR;
}

/* ---- where the file is ------------------------------------------------------------------------------------------------------------- */

struct iso {
	int pve;
	char volid[VOLID_MAX];   /* "local:iso/NAME" on Proxmox, "" elsewhere */
	char path[GS_PATH_MAX];
	char dir[GS_PATH_MAX];
};

static int is_pve(const struct gs_host *h)
{
	char p[GS_PATH_MAX];

	if (gs_pathf(p, sizeof(p), "%s/etc/pve", R(h)) || !gs_exists(p))
		return 0;
	return (!gs_pathf(p, sizeof(p), "%s/usr/sbin/pvesm", R(h)) && gs_exists(p)) ||
	       (!gs_pathf(p, sizeof(p), "%s/usr/bin/pvesm", R(h)) && gs_exists(p));
}

static const char *storage_of(const struct gs_config *cfg)
{
	return cfg->guest_tools_storage[0] ? cfg->guest_tools_storage : GS_GUEST_TOOLS_STORAGE;
}

static int capture(const struct gs_host *h, const char *const argv[], char *out, size_t len)
{
	out[0] = '\0';
	return h->capture ? h->capture(argv, out, len) : -ENOSYS;
}

/* The ISO's place on this host; -1 with the reason (it names the storage) in why. */
static int locate(const struct gs_host *h, const struct gs_config *cfg, struct iso *i, char *why, size_t wl)
{
	char out[GS_PATH_MAX + 64], *nl;
	size_t sl;

	memset(i, 0, sizeof(*i));
	i->pve = is_pve(h);
	if (!i->pve) {
		if (gs_pathf(i->dir, sizeof(i->dir), "%s/" GS_GT_RECORD, state_dir(h)) || gs_pathf(i->path, sizeof(i->path), "%s/" GS_GT_NAME, i->dir)) {
			snprintf(why, wl, "the state directory name is too long");
			return -1;
		}
		return 0;
	}
	{
		const char *storage = storage_of(cfg);
		const char *status[] = { "pvesm", "status", "--content", "iso", "--storage", storage, NULL };
		const char *path[] = { "pvesm", "path", i->volid, NULL };
		int rc;

		snprintf(i->volid, sizeof(i->volid), "%s:iso/" GS_GT_NAME, storage);
		sl = strlen(storage);
		rc = capture(h, status, out, sizeof(out));
		if (rc != 0) {
			snprintf(why, wl, "Proxmox storage %s is not defined (or `pvesm` cannot be run)", storage);
			return -1;
		}
		/* The rows follow the header; the first word of a row is the storage ID. */
		nl = strchr(out, '\n');
		if (!nl || strncmp(nl + 1, storage, sl) != 0 || nl[1 + sl] != ' ') {
			snprintf(why, wl, "Proxmox storage %s does not hold ISO images", storage);
			return -1;
		}
		rc = capture(h, path, out, sizeof(out));
		if ((nl = strchr(out, '\n')))
			*nl = '\0';
		if (rc != 0 || out[0] != '/' || gs_pathf(i->path, sizeof(i->path), "%s", out)) {
			snprintf(why, wl, "`pvesm path %s` gave no path", i->volid);
			return -1;
		}
	}
	gs_copy(i->dir, sizeof(i->dir), i->path);
	if ((nl = strrchr(i->dir, '/')))
		*nl = '\0';
	return 0;
}

/* The ISO is the file of this version: its SHA-256 is the pin. */
static int is_pinned(const char *path)
{
	char have[65];

	return gs_sha256_file(path, have) == 0 && strcmp(have, gs_guesttools_pin) == 0;
}

/* ---- the record ---------------------------------------------------------------------------------------------------------------------- */

/* The record is a file beside the guest-tools folder (off Proxmox) that holds the ISO. */
static int record_file(const struct gs_host *h, char *p, size_t len)
{
	return gs_pathf(p, len, "%s/" GS_GT_RECORD ".rec", state_dir(h));
}

static int record_read(const struct gs_host *h, char *volid, size_t vl, char *path, size_t pl)
{
	char file[GS_PATH_MAX], *data, *tab, *nl;
	size_t len;

	if (record_file(h, file, sizeof(file)) || gs_read_whole(file, &data, &len, 8192))
		return -1;
	if ((nl = strchr(data, '\n')))
		*nl = '\0';
	tab = strchr(data, '\t');
	if (!tab || tab[1] != '/') {
		free(data);
		return -1;
	}
	*tab = '\0';
	gs_copy(volid, vl, data);
	gs_copy(path, pl, tab + 1);
	free(data);
	return 0;
}

/* The record's built line: 0 with its values, or -1 when the record has none (the placed ISO is the pinned one). */
struct built {
	char iso[65], tools[65], lin[65], win[65], lin_zip[40], win_zip[40];
};

static int record_built(const struct gs_host *h, struct built *b)
{
	char file[GS_PATH_MAX], *data, *line, *tok, *save = NULL;
	size_t len;

	memset(b, 0, sizeof(*b));
	if (record_file(h, file, sizeof(file)) || gs_read_whole(file, &data, &len, 8192))
		return -1;
	line = strstr(data, "\nbuilt\t");
	if (!line) {
		free(data);
		return -1;
	}
	line[strcspn(line + 1, "\n") + 1] = '\0';
	for (tok = strtok_r(line + 7, "\t", &save); tok; tok = strtok_r(NULL, "\t", &save)) {
		if (!b->iso[0] && !strchr(tok, '='))
			gs_copy(b->iso, sizeof(b->iso), tok);
		else if (!strncmp(tok, "tools=", 6))
			gs_copy(b->tools, sizeof(b->tools), tok + 6);
		else if (!strncmp(tok, "linux=", 6))
			gs_copy(b->lin, sizeof(b->lin), strcmp(tok + 6, "-") ? tok + 6 : "");
		else if (!strncmp(tok, "windows=", 8))
			gs_copy(b->win, sizeof(b->win), strcmp(tok + 8, "-") ? tok + 8 : "");
		else if (!strncmp(tok, "linux_zip=", 10))
			gs_copy(b->lin_zip, sizeof(b->lin_zip), tok + 10);
		else if (!strncmp(tok, "windows_zip=", 12))
			gs_copy(b->win_zip, sizeof(b->win_zip), tok + 12);
	}
	free(data);
	return b->iso[0] && b->tools[0] ? 0 : -1;
}

/* Write the record of the placed ISO, with built (no newline) as its second line when not NULL: 0, or -1 when it cannot be written (the file name is in file). */
static int record_write(const struct gs_host *h, const struct iso *i, const char *built, char *file, size_t fl)
{
	char text[GS_PATH_MAX + VOLID_MAX + 512];
	int n;

	if (record_file(h, file, fl))
		return -1;
	n = snprintf(text, sizeof(text), "%s\t%s\n%s%s", i->volid, i->path, built ? built : "", built ? "\n" : "");
	if (n <= 0 || (size_t)n >= sizeof(text) || gs_mkdir_p(state_dir(h), 0755) || gs_write_file_atomic(file, text, (size_t)n, 0644))
		return -1;
	return 0;
}

/* ---- the Proxmox drives ---------------------------------------------------------------------------------------------------------- */

struct drive {
	char slot[16];
	char value[512];
};
#define DRIVES_MAX 64

/* ide0, sata3, scsi12, virtio0: a disk or CD slot of a Proxmox VM. */
static int drive_key(const char *k, size_t n)
{
	static const char *const bus[] = { "ide", "sata", "scsi", "virtio" };

	for (size_t b = 0; b < sizeof(bus) / sizeof(bus[0]); b++) {
		size_t bl = strlen(bus[b]);

		if (n > bl && !strncmp(k, bus[b], bl)) {
			for (size_t c = bl; c < n; c++)
				if (!isdigit((unsigned char)k[c]))
					return 0;
			return 1;
		}
	}
	return 0;
}

/* The drives of the VM's own section (a snapshot or pending section starts at its [name] line and is not the VM). */
static unsigned int parse_drives(const char *text, struct drive *out, unsigned int max)
{
	unsigned int n = 0;

	for (const char *l = text; *l && n < max; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : l + strlen(l)) {
		const char *colon = strchr(l, ':'), *nl = strchr(l, '\n');
		size_t kl;

		if (*l == '[')
			break;
		if (*l == '#' || !colon || (nl && colon > nl))
			continue;
		kl = (size_t)(colon - l);
		if (!drive_key(l, kl) || kl >= sizeof(out[0].slot))
			continue;
		memcpy(out[n].slot, l, kl);
		out[n].slot[kl] = '\0';
		colon++;
		while (*colon == ' ')
			colon++;
		snprintf(out[n].value, sizeof(out[n].value), "%.*s", nl ? (int)(nl - colon) : (int)strlen(colon), colon);
		n++;
	}
	return n;
}

static int is_cdrom(const struct drive *d)
{
	return strstr(d->value, "media=cdrom") != NULL;
}

/* The drive holds an ISO of this package (any storage, any version): "STORAGE:iso/geforce-sriov-guest-tools-*.iso" as its volume. */
static int holds_tools(const struct drive *d, char *volid, size_t len)
{
	size_t n = strcspn(d->value, ",");
	const char *iso = strstr(d->value, ":iso/" GS_GT_NAME_PREFIX);

	if (!iso || iso - d->value >= (long)n || n < 4 || strncmp(d->value + n - 4, ".iso", 4) != 0)
		return 0;
	snprintf(volid, len, "%.*s", (int)n, d->value);
	return 1;
}

static int is_empty_cd(const struct drive *d)
{
	return is_cdrom(d) && !strncmp(d->value, "none", 4) && (d->value[4] == ',' || d->value[4] == '\0');
}

static int conf_path(const struct gs_host *h, const char *vmid, char *p, size_t len)
{
	return gs_pathf(p, len, "%s/etc/pve/qemu-server/%s.conf", R(h), vmid);
}

/* qm set VMID --SLOT VALUE, said. 0 or the exit status of qm. */
static int qm_set(const struct gs_host *h, const char *vmid, const char *slot, const char *value)
{
	char opt[24];
	const char *argv[] = { "qm", "set", vmid, opt, value, NULL };
	int rc;

	snprintf(opt, sizeof(opt), "--%s", slot);
	rc = gs_host_run(h, argv, QM_MS);
	if (rc)
		fprintf(stderr, "geforce-sriov: `qm set %s %s %s` failed (exit %d); this setting is as it was\n", vmid, opt, value, rc);
	return rc;
}

/* The backup every change of a VM definition starts with. 0, or -1 after saying why nothing was changed. */
static int backup(const struct gs_host *h, const char *vmid)
{
	char conf[GS_PATH_MAX], bak[GS_PATH_MAX];

	if (conf_path(h, vmid, conf, sizeof(conf)) || gs_vm_backup(h, "proxmox", vmid, conf, "conf", bak, sizeof(bak))) {
		fprintf(stderr, "geforce-sriov: cannot write a backup of VM %s; nothing changed\n", vmid);
		return -1;
	}
	gs_vm_print_restore("proxmox", vmid, bak);
	return 0;
}

static void vm_key(const char *text, const char *key, char *out, size_t len);
static int boot_would_grow(const char *boot, const char *slot);

/* Every drive of every VM that holds an ISO of this package is emptied. Returns how many drives could not be changed. */
static unsigned int eject_all(const struct gs_host *h)
{
	char dir[GS_PATH_MAX];
	struct dirent **names;
	unsigned int failed = 0;
	int n;

	if (gs_pathf(dir, sizeof(dir), "%s/etc/pve/qemu-server", R(h)))
		return 0;
	n = scandir(dir, &names, NULL, alphasort);
	for (int k = 0; k < n; k++) {
		char vmid[32], conf[GS_PATH_MAX], *text;
		struct drive d[DRIVES_MAX];
		size_t len, nl = strlen(names[k]->d_name);
		unsigned int nd, changed = 0, grew = 0;
		char boot[512];

		if (nl < 6 || nl - 5 >= sizeof(vmid) || strcmp(names[k]->d_name + nl - 5, ".conf") != 0) {
			free(names[k]);
			continue;
		}
		snprintf(vmid, sizeof(vmid), "%.*s", (int)(nl - 5), names[k]->d_name);
		free(names[k]);
		if (conf_path(h, vmid, conf, sizeof(conf)) || gs_read_whole(conf, &text, &len, 4 << 20))
			continue;
		nd = parse_drives(text, d, DRIVES_MAX);
		vm_key(text, "boot", boot, sizeof(boot));
		free(text);
		for (unsigned int j = 0; j < nd; j++) {
			char vol[VOLID_MAX];

			if (!holds_tools(&d[j], vol, sizeof(vol)))
				continue;
			if (!changed++ && backup(h, vmid)) {
				failed++;
				break;
			}
			if (qm_set(h, vmid, d[j].slot, "none,media=cdrom")) {
				failed++;
				continue;
			}
			grew |= boot_would_grow(boot, d[j].slot);
			printf("VM %s: ejected the guest tools ISO from %s\n", vmid, d[j].slot);
		}
		/* Proxmox lists a CD drive it sets last in an explicit boot order; the order stays as it was */
		if (grew && qm_set(h, vmid, "boot", boot))
			failed++;
	}
	if (n >= 0)
		free(names);
	return failed;
}

/* ---- install ------------------------------------------------------------------------------------------------------------------------- */

/* 0 when path is the pinned file; else GS_EXIT_REFUSED with the reason, what names the file. */
static int refuse_unless_pinned(const char *what, const char *path)
{
	char have[65];

	if (gs_sha256_file(path, have)) {
		fprintf(stderr, "geforce-sriov: refused, nothing changed: %s %s cannot be read\n", what, path);
		return GS_EXIT_REFUSED;
	}
	if (strcmp(have, gs_guesttools_pin) != 0) {
		fprintf(stderr, "geforce-sriov: refused, nothing changed: %s %s is not the guest tools ISO of this version.\n"
			"Its SHA-256 is %s, and this version expects %s.\n"
			"The release tarball carries the file of this version as " GS_GT_NAME ".\n", what, path, have, gs_guesttools_pin);
		return GS_EXIT_REFUSED;
	}
	return 0;
}

int gs_guesttools_check_opts(const struct gs_install_opts *o)
{
	return o->guest_iso ? refuse_unless_pinned("--guest-tools-iso", o->guest_iso) : 0;
}

int gs_guesttools_check_package(const char *src_dir)
{
	char path[GS_PATH_MAX];

	if (gs_pathf(path, sizeof(path), "%s/" GS_GT_NAME, src_dir) || !gs_exists(path))
		return 0;
	return refuse_unless_pinned("the package's", path);
}

/* src to dest through dest.part; the copy is checked against the pin before it takes its name. 0, or -1 with the reason. */
static int place_file(const char *src, const char *dest, char *why, size_t wl)
{
	char part[GS_PATH_MAX], buf[1 << 16];
	int in, out;
	ssize_t r;

	if (gs_pathf(part, sizeof(part), "%s.part", dest)) {
		snprintf(why, wl, "the folder name is too long");
		return -1;
	}
	in = open(src, O_RDONLY | O_CLOEXEC);
	if (in < 0) {
		snprintf(why, wl, "%.1000s cannot be read (%s)", src, strerror(errno));
		return -1;
	}
	unlink(part);
	out = open(part, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
	if (out < 0) {
		snprintf(why, wl, "%.1000s cannot be written (%s)", part, strerror(errno));
		close(in);
		return -1;
	}
	while ((r = read(in, buf, sizeof(buf))) > 0) {
		for (ssize_t off = 0; off < r;) {
			ssize_t w = write(out, buf + off, (size_t)(r - off));

			if (w < 0 && errno == EINTR)
				continue;
			if (w <= 0) {
				snprintf(why, wl, "%.1000s cannot be written (%s)", part, strerror(w < 0 ? errno : ENOSPC));
				close(in);
				close(out);
				unlink(part);
				return -1;
			}
			off += w;
		}
	}
	close(in);
	if (close(out) || r < 0 || !is_pinned(part) || rename(part, dest)) {
		snprintf(why, wl, "the copy to %.1000s failed or did not match the SHA-256 of this version", dest);
		unlink(part);
		return -1;
	}
	return 0;
}

/* ---- NVIDIA's guest drivers ------------------------------------------------------------------------------------------------------------- */

static int refuse_driver(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static int refuse_driver(const char *fmt, ...)
{
	va_list ap;

	fputs("geforce-sriov: refused, nothing changed: ", stderr);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	return GS_EXIT_REFUSED;
}

static const char *base_name(const char *path)
{
	const char *slash = strrchr(path, '/');

	return slash ? slash + 1 : path;
}

int gs_guesttools_drivers(const char *companion_file, const char *windows_driver, struct gs_gt_drivers *drv)
{
	size_t count;
	const struct gs_confirmed_version *rows = gs_confirmed_versions(&count);
	char real[GS_PATH_MAX];

	memset(drv, 0, sizeof(*drv));
	if (companion_file) {
		struct gs_gt_driver *d = &drv->lin;
		int grid = gs_grid_run_name(base_name(companion_file), d->version, sizeof(d->version));

		/* A file that cannot be read is not put on the ISO; the install's own checks of the Linux driver package say why. */
		if (gs_sha256_file_resolved(companion_file, d->sha, real))
			grid = 0, d->sha[0] = '\0';
		/* A renamed file is NVIDIA's -grid.run when its digest is the one the table records for it. */
		for (size_t i = 0; !grid && i < count; i++)
			if (rows[i].second && rows[i].second_grid && !strcmp(rows[i].second_grid, d->sha)) {
				gs_copy(d->version, sizeof(d->version), rows[i].second);
				grid = 1;
			}
		if (grid) {
			if (strtoul(d->version, NULL, 10) != GS_HOST_MAJOR)
				return refuse_driver("%s is NVIDIA's Linux guest driver %s; the host's release is %d, and a guest driver "
						     "of another release does not work with it", companion_file, d->version, GS_HOST_MAJOR);
			for (size_t i = 0; i < count; i++)
				if (rows[i].second && rows[i].second_grid && !strcmp(rows[i].second, d->version) && strcmp(rows[i].second_grid, d->sha))
					return refuse_driver("%s has the SHA-256 %s, and NVIDIA's Linux guest driver %s has %s", companion_file,
							     d->sha, d->version, rows[i].second_grid);
			d->path = companion_file;
		}
	}
	if (windows_driver) {
		struct gs_gt_driver *d = &drv->win;

		if (!gs_windows_driver_name(base_name(windows_driver), d->version, sizeof(d->version)))
			return refuse_driver("%s is not named as NVIDIA names its Windows guest driver "
					     "(<version>_grid_win<...>_64bit_international.exe)", windows_driver);
		if (!gs_windows_version_ok(d->version))
			return refuse_driver("%s is NVIDIA's Windows guest driver %s; with the host's release %d, the Windows "
					     "guest driver is %d.x to %d.x", windows_driver, d->version, GS_HOST_MAJOR, GS_HOST_MAJOR, GS_HOST_MAJOR + 2);
		if (gs_sha256_file_resolved(windows_driver, d->sha, real))
			return refuse_driver("%s cannot be read", windows_driver);
		for (size_t i = 0; i < count; i++)
			if (rows[i].windows && rows[i].windows_sha256 && !strcmp(rows[i].windows, d->version) && strcmp(rows[i].windows_sha256, d->sha))
				return refuse_driver("%s has the SHA-256 %s, and NVIDIA's Windows guest driver %s has %s", windows_driver,
						     d->sha, d->version, rows[i].windows_sha256);
		d->path = windows_driver;
	}
	return 0;
}

static int same_driver(const struct gs_gt_driver *d, const char *sha, const char *zip)
{
	if (!d->path)
		return !sha[0];
	return (d->sha[0] && !strcmp(d->sha, sha)) || (d->zip_id[0] && !strcmp(d->zip_id, zip));
}

/* The placed file is the ISO the record's built line names, with the guest tools of this version. */
static int built_in_place(const struct iso *loc, const struct built *b)
{
	char have[65];

	return !strcmp(b->tools, gs_guesttools_pin) && gs_exists(loc->path) && !gs_sha256_file(loc->path, have) && !strcmp(have, b->iso);
}

int gs_guesttools_current(const struct gs_host *h, const struct gs_config *cfg, const struct gs_gt_drivers *drv)
{
	struct iso loc;
	struct built b;
	char why[512];

	return !locate(h, cfg, &loc, why, sizeof(why)) && !record_built(h, &b) && same_driver(&drv->lin, b.lin, b.lin_zip) &&
	       same_driver(&drv->win, b.win, b.win_zip) && built_in_place(&loc, &b);
}

/* genisoimage (every Proxmox host has it: qemu-server depends on it), else xorriso; NULL when neither is installed. */
static const char *iso_tool(const struct gs_host *h)
{
	static const char *const tools[] = { "genisoimage", "xorriso" }, *const dirs[] = { "/usr/bin", "/bin", "/usr/local/bin" };
	char p[GS_PATH_MAX];

	for (size_t t = 0; t < 2; t++)
		for (size_t d = 0; d < 3; d++)
			if (!gs_pathf(p, sizeof(p), "%s%s/%s", R(h), dirs[d], tools[t]) && access(p, X_OK) == 0)
				return tools[t];
	return NULL;
}

/* The name of a driver on the disc: the Linux guest driver as NVIDIA names it for its version, the Windows driver as given. */
static void disc_name(const struct gs_gt_driver *d, int lin, char *out, size_t len)
{
	if (lin)
		snprintf(out, len, "NVIDIA-Linux-x86_64-%s-grid.run", d->version);
	else
		gs_copy(out, len, base_name(d->path));
}

/* Build the ISO from tree and drv into loc->path (through .part); its SHA-256 in sha. 0, or -1 with the reason in why. */
static int build_iso(const struct gs_host *h, const struct iso *loc, const char *tree, const struct gs_gt_drivers *drv, const char *tool,
		     char sha[65], char *why, size_t wl)
{
	size_t ntree;
	const struct gs_gt_file *files = gs_guesttools_tree(&ntree);
	size_t nargs = 0, ngraft = 0, cap = ntree + 3;
	const char **argv = calloc(ntree + 32, sizeof(*argv));
	char (*graft)[2 * GS_PATH_MAX] = calloc(cap, sizeof(*graft));
	char part[GS_PATH_MAX], manifest[GS_PATH_MAX] = "", text[512], name[256];
	int rc = -1, n = 0;

	if (!argv || !graft) {
		snprintf(why, wl, "out of memory");
		goto out;
	}
	/* Every file of the guest tools is this version's, as the Makefile listed it. */
	for (size_t i = 0; i < ntree; i++) {
		char p[GS_PATH_MAX], have[65];

		if (gs_pathf(p, sizeof(p), "%s/%s", tree, files[i].name) || gs_sha256_file(p, have) || strcmp(have, files[i].sha)) {
			snprintf(why, wl, "%.1000s is missing or is not the file of this version; install the package again", p);
			goto out;
		}
		snprintf(graft[ngraft++], sizeof(graft[0]), "%s=%s", files[i].name, p);
	}
	for (int k = 0; k < 2; k++) {
		const struct gs_gt_driver *d = k ? &drv->win : &drv->lin;

		if (!d->path)
			continue;
		disc_name(d, !k, name, sizeof(name));
		n += snprintf(text + n, sizeof(text) - (size_t)n, "%s\t%s\t%s\n", k ? "windows" : "linux", d->version, d->sha);
		snprintf(graft[ngraft++], sizeof(graft[0]), "nvidia/%s/%s=%s", k ? "windows" : "linux", name, d->path);
	}
	if (gs_pathf(manifest, sizeof(manifest), "%s/" GS_GT_RECORD "-MANIFEST.tmp", state_dir(h)) || gs_mkdir_p(state_dir(h), 0755) ||
	    gs_write_file_atomic(manifest, text, (size_t)n, 0644)) {
		snprintf(why, wl, "cannot write %.1000s", manifest);
		goto out;
	}
	snprintf(graft[ngraft++], sizeof(graft[0]), "nvidia/MANIFEST=%s", manifest);
	if (gs_pathf(part, sizeof(part), "%s.part", loc->path)) {
		snprintf(why, wl, "the folder name is too long");
		goto out;
	}
	argv[nargs++] = tool;
	if (!strcmp(tool, "xorriso"))
		argv[nargs++] = "-as", argv[nargs++] = "mkisofs";
	{
		static const char *const opts[] = { "-quiet", "-volid", "GSRIOV_TOOLS", "-appid", "GEFORCE-SRIOV", "-publisher", "GEFORCE-SRIOV",
						    "-preparer", "GEFORCE-SRIOV", "-iso-level", "3", "-r", "-J", "-joliet-long", "-graft-points", "-o" };

		for (size_t i = 0; i < sizeof(opts) / sizeof(opts[0]); i++)
			argv[nargs++] = opts[i];
	}
	argv[nargs++] = part;
	for (size_t i = 0; i < ngraft; i++)
		argv[nargs++] = graft[i];
	argv[nargs] = NULL;
	unlink(part);
	printf("guest tools: building the ISO with NVIDIA's guest drivers (%s)\n", tool);
	fflush(stdout);
	n = gs_host_run(h, argv, 30u * 60u * 1000u);
	if (n || gs_sha256_file(part, sha)) {
		snprintf(why, wl, "%s failed (exit %d)", tool, n);
		unlink(part);
		goto out;
	}
	if (rename(part, loc->path)) {
		snprintf(why, wl, "%.1000s cannot be written (%s)", loc->path, strerror(errno));
		unlink(part);
		goto out;
	}
	rc = 0;
out:
	if (manifest[0])
		unlink(manifest);
	free(argv);
	free(graft);
	return rc;
}

/* Proxmox VMs whose definition names the file: a running one keeps the disc it read until it restarts or the disc goes in again. */
static void vms_with_iso(const struct gs_host *h)
{
	char dir[GS_PATH_MAX];
	struct dirent **names;
	int n;

	if (gs_pathf(dir, sizeof(dir), "%s/etc/pve/qemu-server", R(h)))
		return;
	n = scandir(dir, &names, NULL, alphasort);
	for (int k = 0; k < n; k++) {
		size_t l = strlen(names[k]->d_name), len;
		char file[GS_PATH_MAX], *text;

		if (l > 5 && !strcmp(names[k]->d_name + l - 5, ".conf") && !gs_pathf(file, sizeof(file), "%s/%s", dir, names[k]->d_name) &&
		    !gs_read_whole(file, &text, &len, 4 << 20)) {
			if (strstr(text, "iso/" GS_GT_NAME))
				printf("guest tools: VM %.*s has the ISO in a CD drive. It sees the new disc after its next start, or run now: "
				       "sudo geforce-sriov vm guest-tools %.*s\n", (int)(l - 5), names[k]->d_name, (int)(l - 5), names[k]->d_name);
			free(text);
		}
		free(names[k]);
	}
	if (n >= 0)
		free(names);
}

/* The ISO with the drivers: 1 when it is in place (built now or before), 0 when the pinned ISO goes in its place. */
static int place_built(const struct gs_host *h, const struct iso *loc, const char *tree, const struct gs_gt_drivers *drv)
{
	const char *tool = iso_tool(h);
	char why[2048], sha[65], built[512], rec[GS_PATH_MAX];
	int r, replaced;

	if (!tool) {
		printf("guest tools: NVIDIA's guest drivers were not put on the ISO: that needs genisoimage or xorriso, and neither is installed.\n"
		       "  Install one (apt install genisoimage), then run setup again.\n");
		return 0;
	}
	if ((r = gs_mkdir_p(loc->dir, 0755))) {
		printf("guest tools: cannot make %s (%s). The host install itself is not affected.\n", loc->dir, strerror(-r));
		return 0;
	}
	replaced = gs_exists(loc->path);
	if (build_iso(h, loc, tree, drv, tool, sha, why, sizeof(why))) {
		printf("guest tools: the ISO with NVIDIA's guest drivers was not built: %s.\n", why);
		return 0;
	}
	snprintf(built, sizeof(built), "built\t%s\ttools=%s\tlinux=%s\twindows=%s%s%s%s%s", sha, gs_guesttools_pin,
		 drv->lin.path ? drv->lin.sha : "-", drv->win.path ? drv->win.sha : "-", drv->lin.zip_id[0] ? "\tlinux_zip=" : "",
		 drv->lin.zip_id, drv->win.zip_id[0] ? "\twindows_zip=" : "", drv->win.zip_id);
	if (record_write(h, loc, built, rec, sizeof(rec))) {
		printf("guest tools: cannot write the record %s, so `uninstall` could not find the ISO. %sThe host install itself is not affected.\n"
		       "  Fix the directory, then run setup again.\n", rec, unlink(loc->path) == 0 ? "The ISO built now was removed again. " : "");
		return 1;
	}
	printf("guest tools: the ISO is in place with NVIDIA's guest drivers");
	if (drv->lin.path)
		printf(", Linux %s", drv->lin.version);
	if (drv->win.path)
		printf(", Windows %s", drv->win.version);
	printf(": %s\n", loc->path);
	if (replaced && loc->pve)
		vms_with_iso(h);
	return 1;
}

void gs_guesttools_install(const struct gs_host *h, const struct gs_config *cfg, const char *iso_file, const char *package_iso, const char *tree,
			   const struct gs_gt_drivers *drv)
{
	struct iso loc;
	struct built b;
	const char *from = iso_file ? iso_file : package_iso;
	char why[2048], rec[GS_PATH_MAX] = "";
	int r, placed = 0;

	if (locate(h, cfg, &loc, why, sizeof(why))) {
		printf("guest tools: the ISO was not placed: %s. Give that storage the content type ISO image (Datacenter > Storage in the web interface),\n"
		       "or name another storage with guest_tools_storage=ID in %s, then run: sudo geforce-sriov install --guest-tools-iso %s\n"
		       "The host install itself is not affected.\n", why, GS_CONFIG_PATH, from ? from : "FILE");
		return;
	}
	if (drv && (drv->lin.path || drv->win.path) && !iso_file) {
		if (gs_guesttools_current(h, cfg, drv)) {
			printf("guest tools: the ISO with NVIDIA's guest drivers is already in place: %s\n", loc.path);
			placed = -1;
		} else if (place_built(h, &loc, tree, drv)) {
			placed = -1;
		}
	}
	if (placed < 0) {
		/* The record was written with the build. */
	} else if (gs_exists(loc.path) && is_pinned(loc.path)) {
		printf("guest tools: the ISO is already in place: %s\n", loc.path);
	} else if (!iso_file && !record_built(h, &b) && built_in_place(&loc, &b)) {
		/* An ISO built here with NVIDIA's drivers holds the guest tools of this version too: it stays, with its record. */
		printf("guest tools: the ISO with NVIDIA's guest drivers is already in place: %s\n", loc.path);
		placed = -1;
	} else {
		if (!from || !gs_exists(from)) {
			printf("guest tools: the ISO was not placed: this install has no copy of " GS_GT_NAME ". The host install itself is not affected.\n"
			       "  Run `sudo make install` or `sudo ./geforce-sriov install` in the unpacked release tarball, which carries it, or give the file with\n"
			       "  `sudo geforce-sriov install --guest-tools-iso FILE`. `--guest-tools=off` turns this off.\n");
			return;
		}
		if ((r = gs_mkdir_p(loc.dir, 0755))) {
			printf("guest tools: cannot make %s (%s). The host install itself is not affected.\n", loc.dir, strerror(-r));
			return;
		}
		if (place_file(from, loc.path, why, sizeof(why))) {
			printf("guest tools: the ISO was not placed: %s.\n", why);
			return;
		}
		printf("guest tools: the ISO is in place: %s\n", loc.path);
		placed = 1;
	}
	if (placed >= 0 && record_write(h, &loc, NULL, rec, sizeof(rec))) {
		printf("guest tools: cannot write the record %s, so `uninstall` could not find the ISO. %sThe host install itself is not affected.\n"
		       "  Fix the directory, then run: sudo geforce-sriov install --guest-tools-iso %s\n", rec,
		       placed && unlink(loc.path) == 0 ? "The ISO placed now was removed again. " : "", from ? from : loc.path);
		return;
	}
	if (loc.pve)
		printf("guest tools: `sudo geforce-sriov vm attach VM` inserts it into the VM's CD drive (`sudo geforce-sriov vm guest-tools VM` for a VM that has a VF already).\n");
}

void gs_guesttools_live(const struct gs_install_opts *o, const char *package_iso, const struct gs_gt_drivers *drv)
{
	struct gs_config cfg;
	char err[512], tree[GS_PATH_MAX], *slash;

	if (gs_config_load(gs_config_path(), &cfg, err, sizeof(err))) {
		fprintf(stderr, "geforce-sriov: guest tools: not placed, the config cannot be read (%s). Fix it, then run: sudo geforce-sriov install --guest-tools-iso %s\n",
			err, o->guest_iso ? o->guest_iso : package_iso);
		return;
	}
	if (!o->guest_iso && cfg.guest_tools_off) {
		printf("Guest tools: not installed (guest_tools=off).\n");
		return;
	}
	gs_copy(tree, sizeof(tree), package_iso);
	if ((slash = strrchr(tree, '/')))
		*slash = '\0';
	if (strlen(tree) + sizeof("/" GS_GT_TREE) <= sizeof(tree))
		strcat(tree, "/" GS_GT_TREE);
	gs_guesttools_install(&gs_host_live, &cfg, o->guest_iso, package_iso, tree, drv);
}

/* ---- uninstall ------------------------------------------------------------------------------------------------------------------------ */

/* Libvirt domains whose definition names the file: said with the command that empties the drive. */
static void libvirt_users(const struct gs_host *h, const char *path)
{
	char dir[GS_PATH_MAX];
	struct dirent **names;
	int n;

	if (gs_pathf(dir, sizeof(dir), "%s/etc/libvirt/qemu", R(h)))
		return;
	n = scandir(dir, &names, NULL, alphasort);
	for (int k = 0; k < n; k++) {
		size_t l = strlen(names[k]->d_name);
		char file[GS_PATH_MAX], *text;
		size_t len;

		if (l > 4 && !strcmp(names[k]->d_name + l - 4, ".xml") && !gs_pathf(file, sizeof(file), "%s/%s", dir, names[k]->d_name) &&
		    !gs_read_whole(file, &text, &len, 4 << 20)) {
			if (strstr(text, path))
				printf("guest tools: libvirt domain %.*s still names the ISO as a drive. Empty it with `virsh change-media %.*s %s --eject --config`.\n",
				       (int)(l - 4), names[k]->d_name, (int)(l - 4), names[k]->d_name, path);
			free(text);
		}
		free(names[k]);
	}
	if (n >= 0)
		free(names);
}

void gs_guesttools_uninstall(const struct gs_host *h)
{
	char volid[VOLID_MAX], path[GS_PATH_MAX], rec[GS_PATH_MAX], dir[GS_PATH_MAX], *slash;
	unsigned int failed;

	if (record_read(h, volid, sizeof(volid), path, sizeof(path)) || record_file(h, rec, sizeof(rec)))
		return;
	if (volid[0] && is_pve(h)) {
		if ((failed = eject_all(h))) {
			printf("guest tools: kept %s: %u VM drive%s still hold%s it. Empty %s (`qm set VMID --ideN none,media=cdrom`) and run `sudo geforce-sriov uninstall` again.\n",
			       path, failed, failed == 1 ? "" : "s", failed == 1 ? "s" : "", failed == 1 ? "it" : "them");
			return;
		}
	} else {
		libvirt_users(h, path);
	}
	if (unlink(path) == 0)
		printf("removed %s\n", path);
	unlink(rec);
	/* Off Proxmox the file sits in a folder of ours; a storage's folder is not ours. */
	if (!volid[0]) {
		gs_copy(dir, sizeof(dir), path);
		if ((slash = strrchr(dir, '/'))) {
			*slash = '\0';
			rmdir(dir);
		}
	}
}

/* ---- one VM ------------------------------------------------------------------------------------------------------------------------- */

enum bus { BUS_SCSI, BUS_SATA, BUS_IDE };

/* A key of the VM's own section ("scsihw", "ostype"): its value in out, "" when absent. */
static void vm_key(const char *text, const char *key, char *out, size_t len)
{
	size_t kl = strlen(key);

	out[0] = '\0';
	for (const char *l = text; *l && *l != '['; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : l + strlen(l))
		if (!strncmp(l, key, kl) && l[kl] == ':') {
			const char *v = l + kl + 1, *nl = strchr(v, '\n');

			while (*v == ' ')
				v++;
			snprintf(out, len, "%.*s", nl ? (int)(nl - v) : (int)strlen(v), v);
			return;
		}
}

/*
 * The bus a guest sees by default. Linux: scsi when the VM has a virtio-scsi controller (a cloud kernel has no ahci driver, so a CD on
 * sata or on q35's ide is invisible), else sata when the VM already uses sata, else the Proxmox default CD slot ide2. Windows sees ide
 * and sata without a driver but needs the virtio driver for scsi, so it keeps ide or sata.
 */
static enum bus pick_bus(const char *text, const struct drive *d, unsigned int nd)
{
	char hw[32], os[32];

	vm_key(text, "scsihw", hw, sizeof(hw));
	vm_key(text, "ostype", os, sizeof(os));
	if (strncmp(os, "win", 3) && !strncmp(hw, "virtio-scsi", 11))
		return BUS_SCSI;
	for (unsigned int j = 0; j < nd; j++)
		if (!strncmp(d[j].slot, "sata", 4) && strncmp(os, "win", 3))
			return BUS_SATA;
	return BUS_IDE;
}

static const char *const ide_slots[] = { "ide2", "ide0", "ide1", "ide3" };
static const char *const sata_slots[] = { "sata0", "sata1", "sata2", "sata3", "sata4", "sata5" };

static int slot_free(const struct drive *d, unsigned int nd, const char *slot)
{
	for (unsigned int j = 0; j < nd; j++)
		if (!strcmp(d[j].slot, slot))
			return 0;
	return 1;
}

/* The first free slot of a bus into slot: 0, or -1. */
static int free_slot(const struct drive *d, unsigned int nd, enum bus b, char *slot, size_t len)
{
	char s[16];

	if (b == BUS_SCSI) {
		for (unsigned int i = 0; i <= 30; i++) {
			snprintf(s, sizeof(s), "scsi%u", i);
			if (slot_free(d, nd, s)) {
				gs_copy(slot, len, s);
				return 0;
			}
		}
		return -1;
	}
	for (size_t i = 0; i < (b == BUS_IDE ? sizeof(ide_slots) / sizeof(ide_slots[0]) : sizeof(sata_slots) / sizeof(sata_slots[0])); i++) {
		const char *c = b == BUS_IDE ? ide_slots[i] : sata_slots[i];

		if (slot_free(d, nd, c)) {
			gs_copy(slot, len, c);
			return 0;
		}
	}
	return -1;
}

static int on_bus(const struct drive *d, enum bus b)
{
	return !strncmp(d->slot, b == BUS_SCSI ? "scsi" : b == BUS_SATA ? "sata" : "ide", b == BUS_IDE ? 3 : 4);
}

/*
 * The slot for the ISO: a drive that holds a guest tools ISO, else an empty CD drive on the preferred bus, else a free slot on it,
 * else any empty CD drive, else a free ide or sata slot (*added set). -1 when none.
 */
static int pick_slot(const struct drive *d, unsigned int nd, enum bus pref, char *slot, size_t len, int *added)
{
	*added = 0;
	for (unsigned int j = 0; j < nd; j++) {
		char vol[VOLID_MAX];

		if (holds_tools(&d[j], vol, sizeof(vol))) {
			gs_copy(slot, len, d[j].slot);
			return 0;
		}
	}
	for (unsigned int j = 0; j < nd; j++)
		if (is_empty_cd(&d[j]) && on_bus(&d[j], pref)) {
			gs_copy(slot, len, d[j].slot);
			return 0;
		}
	*added = 1;
	if (!free_slot(d, nd, pref, slot, len))
		return 0;
	*added = 0;
	for (unsigned int j = 0; j < nd; j++)
		if (is_empty_cd(&d[j])) {
			gs_copy(slot, len, d[j].slot);
			return 0;
		}
	*added = 1;
	if (!free_slot(d, nd, BUS_IDE, slot, len) || !free_slot(d, nd, BUS_SATA, slot, len))
		return 0;
	return -1;
}

/* 0 when the file is there; else GS_EXIT_REFUSED with the reason (the text after "no guest tools ISO inserted: ") in why. */
static int need_iso(const struct gs_host *h, const struct gs_config *cfg, struct iso *loc, char *why, size_t wl)
{
	if (locate(h, cfg, loc, why, wl))
		return GS_EXIT_REFUSED;
	if (!gs_exists(loc->path)) {
		snprintf(why, wl, "it is not on this host. Place it with `sudo geforce-sriov install --guest-tools-iso FILE`, FILE being "
			 GS_GT_NAME " from the release tarball.");
		return GS_EXIT_REFUSED;
	}
	return 0;
}

/* 1 when boot: has an explicit order= that lacks slot: Proxmox then appends a CD drive set in that slot to it. */
static int boot_would_grow(const char *boot, const char *slot)
{
	const char *o = strstr(boot, "order=");
	size_t sl = strlen(slot), n;

	if (!o)
		return 0;
	o += 6;
	n = strcspn(o, ",");
	for (const char *p = o; p < o + n;) {
		size_t w = strcspn(p, ";");

		if (w > (size_t)(o + n - p))
			w = (size_t)(o + n - p);
		if (w == sl && !strncmp(p, slot, sl))
			return 0;
		p += w + 1;
	}
	return 1;
}

int gs_guesttools_plan(const struct gs_host *h, const struct gs_config *cfg, const struct gs_vm *vm, int detach, struct gs_gt_change *ch)
{
	struct drive d[DRIVES_MAX];
	char conf[GS_PATH_MAX], *text, vol[VOLID_MAX], why[GS_PATH_MAX - 128], slot[16];
	struct iso loc;
	size_t len;
	unsigned int nd;
	int r, added;
	enum bus bus;

	memset(ch, 0, sizeof(*ch));
	if (conf_path(h, vm->ref, conf, sizeof(conf)) || gs_read_whole(conf, &text, &len, 4 << 20)) {
		snprintf(ch->why, sizeof(ch->why), "geforce-sriov: cannot read the definition of VM %s; nothing changed\n", vm->ref);
		return GS_EXIT_FAIL;
	}
	nd = parse_drives(text, d, DRIVES_MAX);
	bus = pick_bus(text, d, nd);
	vm_key(text, "boot", ch->boot, sizeof(ch->boot));
	free(text);
	if (detach) {
		for (unsigned int j = 0; j < nd && ch->n < GS_GT_SLOTS; j++)
			if (holds_tools(&d[j], vol, sizeof(vol))) {
				gs_copy(ch->slot[ch->n], sizeof(ch->slot[0]), d[j].slot);
				gs_copy(ch->value[ch->n++], sizeof(ch->value[0]), "none,media=cdrom");
			}
	} else {
		if ((r = need_iso(h, cfg, &loc, why, sizeof(why)))) {
			snprintf(ch->why, sizeof(ch->why), "geforce-sriov: no guest tools ISO inserted: %s\n", why);
			return r;
		}
		if (pick_slot(d, nd, bus, slot, sizeof(slot), &added)) {
			snprintf(ch->why, sizeof(ch->why),
				 "geforce-sriov: no guest tools ISO inserted: VM %s has no CD drive to use and every slot ide0 to ide3 and sata0 to sata5 is taken. "
				 "Free one, or empty a CD drive with `qm set %s --ideN none,media=cdrom`.\n", vm->ref, vm->ref);
			return GS_EXIT_REFUSED;
		}
		gs_copy(ch->slot[0], sizeof(ch->slot[0]), slot);
		for (unsigned int j = 0; j < nd; j++)
			if (!strcmp(d[j].slot, slot) && holds_tools(&d[j], vol, sizeof(vol)) && !strcmp(vol, loc.volid))
				ch->already = 1;
		if (!ch->already) {
			ch->n = 1;
			ch->added = added;
			snprintf(ch->value[0], sizeof(ch->value[0]), "%s,media=cdrom", loc.volid);
		}
	}
	/* the order stays as it was: only a slot the order lacks makes Proxmox grow it */
	r = 0;
	for (unsigned int i = 0; i < ch->n; i++)
		r |= boot_would_grow(ch->boot, ch->slot[i]);
	if (!r)
		ch->boot[0] = '\0';
	return 0;
}

void gs_guesttools_said(const struct gs_vm *vm, const struct gs_gt_change *ch, int detach)
{
	if (ch->already) {
		printf("VM %s already holds the guest tools ISO in %s; nothing changed\n", vm->ref, ch->slot[0]);
		return;
	}
	for (unsigned int i = 0; i < ch->n; i++) {
		if (detach)
			printf("VM %s: ejected the guest tools ISO from %s\n", vm->ref, ch->slot[i]);
		else
			printf("VM %s: %s %s holds the guest tools ISO. In the guest, open that CD drive and read README.txt.\n", vm->ref,
			       ch->added ? "the new drive" : "the drive", ch->slot[i]);
	}
	if (!detach && ch->added && vm->running)
		printf("VM %s is running: the new CD drive appears when the VM is stopped and started again (a restart inside the guest is not enough).\n", vm->ref);
}

static int pve_vm(const struct gs_host *h, const struct gs_config *cfg, const struct gs_vm *vm, int detach)
{
	struct gs_gt_change ch;
	int r;

	if ((r = gs_guesttools_plan(h, cfg, vm, detach, &ch))) {
		fputs(ch.why, stderr);
		return r;
	}
	if (!ch.n && !ch.already) {
		printf("VM %s holds no guest tools ISO; nothing changed\n", vm->ref);
		return GS_EXIT_OK;
	}
	if (ch.n) {
		if (backup(h, vm->ref))
			return GS_EXIT_FAIL;
		for (unsigned int i = 0; i < ch.n; i++)
			if (qm_set(h, vm->ref, ch.slot[i], ch.value[i]))
				return GS_EXIT_FAIL;
		if (ch.boot[0] && qm_set(h, vm->ref, "boot", ch.boot))
			return GS_EXIT_FAIL;
	}
	gs_guesttools_said(vm, &ch, detach);
	return GS_EXIT_OK;
}

int gs_guesttools_vm(const struct gs_host *h, const struct gs_config *cfg, const struct gs_vm *vm, int detach)
{
	struct iso loc;
	char why[GS_PATH_MAX];
	int r;

	if (!strcmp(vm->manager, "proxmox"))
		return pve_vm(h, cfg, vm, detach);
	if (detach) {
		fprintf(stderr, "geforce-sriov: %s %s: geforce-sriov does not edit this definition. ", vm->manager, vm->ref);
		if (!strcmp(vm->manager, "libvirt"))
			fprintf(stderr, "Empty the drive with `virsh change-media %s PATH --eject --config`, where PATH is the ISO.\n", vm->ref);
		else
			fprintf(stderr, "Remove the -drive line of the ISO from the QEMU command line.\n");
		return GS_EXIT_REFUSED;
	}
	if ((r = need_iso(h, cfg, &loc, why, sizeof(why)))) {
		fprintf(stderr, "geforce-sriov: no guest tools ISO inserted: %s\n", why);
		return r;
	}
	printf("The guest tools ISO is %s\n", loc.path);
	if (!strcmp(vm->manager, "libvirt"))
		printf("Attach it to domain %s (read-only CD drive, applied at the next start):\n"
		       "  virsh attach-disk %s %s sdz --type cdrom --mode readonly --config\n"
		       "or, when the domain already has an empty CD drive (TARGET is its name, for example sda):\n"
		       "  virsh change-media %s TARGET %s --insert --config\n", vm->ref, vm->ref, loc.path, vm->ref, loc.path);
	else
		printf("Add it to the QEMU command line of %s:\n  -drive file=%s,media=cdrom,readonly=on\n", vm->ref, loc.path);
	return GS_EXIT_OK;
}
