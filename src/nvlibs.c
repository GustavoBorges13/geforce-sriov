// SPDX-License-Identifier: MIT
/*
 * NVIDIA's libraries and programs from the Linux driver package: for host CUDA and for the host desktop.
 *
 * NVIDIA's vGPU host package has no CUDA or graphics libraries; the Linux driver package, which nvidia-uvm and the
 * display modules are built from, has them. The driver step copies a set from that package into a staging directory
 * with an index (stage_set in scripts/geforce-sriov-driver.sh). It takes what NVIDIA's installer installs by default for
 * the set's modules, by the package's .manifest, and leaves out what the vGPU host package installs itself (NVML,
 * nvidia-smi, nvidia-debugdump, nvidia-modprobe, nvidia-bug-report.sh), the distribution's loaders (libglvnd,
 * libOpenCL), GSP firmware, the kernel modules, the guest licensing files and NGX's Wine DLLs. Install puts each file
 * where NVIDIA's installer puts it. A class of the index names the place:
 *
 *   lib           the 64-bit library directory: the first of /usr/lib/x86_64-linux-gnu, /usr/lib64 and /usr/lib that
 *                 `ldconfig -p` lists, else the first that exists. NVIDIA's VDPAU driver goes in vdpau/, the GBM backend
 *                 link in gbm/.
 *   lib32         the 32-bit one, by the same rule: /usr/lib/i386-linux-gnu, else /usr/lib32, never /usr/lib (it holds
 *                 the 64-bit one). With neither, no 32-bit file is installed and install says so, as NVIDIA's installer
 *                 does. Neither directory is made.
 *   bin, man      /usr/bin, /usr/share/man
 *   xorg, xconf   /usr/lib/xorg/modules, /usr/share/X11/xorg.conf.d
 *   egl_vendor, egl_platform  /usr/share/glvnd/egl_vendor.d, /usr/share/egl/egl_external_platform.d
 *   vulkan_icd, vulkan_layer, vulkansc_icd  /etc/vulkan/icd.d, /etc/vulkan/implicit_layer.d, /etc/vulkansc/icd.d
 *   opencl_icd, share_nvidia  /etc/OpenCL/vendors, /usr/share/nvidia
 *   applications, icons       /usr/share/applications, /usr/share/icons/hicolor
 *
 * A file in the way that this package did not install is set aside first, as NVIDIA's installer keeps a backup in
 * /var/lib/nvidia. A file of a Debian package is diverted (dpkg-divert --rename) to gs_nvgl.divert, so that an upgrade of
 * that package writes there and not over this one: manifest line "v <package> <path>". Any other file is moved to
 * gs_nvgl.backup: "b <digest> <path>" (a link: "b link:<target> <path>"). Turning a set off and uninstall put each
 * one back once its place is free (gs_nvlibs_restore()). A file that the vGPU host package's own nvidia-installer
 * installed (its log, gs_nvgl.nvidia_log) is never written.
 * The two sets share directories, and one library: each file and link of a set has a line "s <sets> <path>" beside
 * its f or l line, and goes only when no set has it any more.
 *
 * The order is the one that is safe for the X server: X was measured to die when it draws through NVIDIA's EGL and GBM
 * without being on NVIDIA's X driver. So the X modules and the output-class file go in before the EGL vendor file, the
 * platform files and the GBM link, and come out after them: at every point either both halves of X's side are there,
 * or NVIDIA's EGL is not reachable.
 *
 * Nothing here fails an install: a set that cannot be installed is one warning.
 */
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "gs_internal.h"

#define ITEM_MAX 512
#define GONE_MAX 32

#define GBM_NAME "nvidia-drm_gbm.so"
#define XCONF_NAME "nvidia-drm-outputclass.conf"
#define PROFILE_PREFIX "nvidia-application-profiles-"

struct gs_nvset {
	const char *name;       /* in the s lines of the manifest */
	unsigned int bit;       /* in sets_of() */
	const char *anchor;     /* the first library of the set: its file name starts with this */
	const char *loader[2];  /* what `ldconfig -p` lists for the set; the first 64-bit entry is the one programs get */
	int desktop;            /* the set has the X modules and the EGL files */
	const char *names;      /* every library the set has (space-separated, without .so.): one that is not installed makes it incomplete */
};

const struct gs_nvset gs_nvset_cuda = { "cuda", 1, "libcuda.so.", { "libcuda.so.1 (", NULL }, 0, GS_CUDA_LIBS };
const struct gs_nvset gs_nvset_desktop = { "desktop", 2, "libEGL_nvidia.so.",
					   { "libEGL_nvidia.so.0 (", "libGLX_nvidia.so.0 (" }, 1, GS_DESKTOP_EXTRA_LIBS };

struct gs_nvgl_paths gs_nvgl = {
	.lib = { "/usr/lib/x86_64-linux-gnu", "/usr/lib64", "/usr/lib" },
	.lib32 = { "/usr/lib/i386-linux-gnu", "/usr/lib32" },
	.bin = "/usr/bin",
	.man = "/usr/share/man",
	.xorg = "/usr/lib/xorg/modules",
	.xconf = "/usr/share/X11/xorg.conf.d",
	.egl_vendor = "/usr/share/glvnd/egl_vendor.d",
	.egl_platform = "/usr/share/egl/egl_external_platform.d",
	.vulkan_icd = "/etc/vulkan/icd.d",
	.vulkan_layer = "/etc/vulkan/implicit_layer.d",
	.vulkansc_icd = "/etc/vulkansc/icd.d",
	.opencl_icd = "/etc/OpenCL/vendors",
	.share_nvidia = "/usr/share/nvidia",
	.applications = "/usr/share/applications",
	.icons = "/usr/share/icons/hicolor",
	.divert = GS_STATE_DIR "/diverted",
	.backup = GS_STATE_DIR "/backup",
	.nvidia_log = "/var/lib/nvidia/log",
};

/* The classes of the index: where each goes, whether it takes a folder (lib/vdpau), and its phase of the write order. */
static const struct nv_class {
	const char *name;
	const char *dir; /* NULL: the library directory picked at run time */
	int sub, phase;
} nv_classes[] = {
	{ "lib", NULL, 1, 0 },
	{ "lib32", NULL, 1, 0 },
	{ "bin", gs_nvgl.bin, 0, 0 },
	{ "man", gs_nvgl.man, 1, 0 },
	{ "xorg", gs_nvgl.xorg, 1, 0 },
	{ "xconf", gs_nvgl.xconf, 0, 1 },
	{ "egl_vendor", gs_nvgl.egl_vendor, 0, 2 },
	{ "egl_platform", gs_nvgl.egl_platform, 0, 2 },
	{ "vulkan_icd", gs_nvgl.vulkan_icd, 0, 0 },
	{ "vulkan_layer", gs_nvgl.vulkan_layer, 0, 0 },
	{ "vulkansc_icd", gs_nvgl.vulkansc_icd, 0, 0 },
	{ "opencl_icd", gs_nvgl.opencl_icd, 0, 0 },
	{ "share_nvidia", gs_nvgl.share_nvidia, 0, 0 },
	{ "applications", gs_nvgl.applications, 0, 0 },
	{ "icons", gs_nvgl.icons, 1, 0 },
};
#define NV_CLASSES (sizeof(nv_classes) / sizeof(nv_classes[0]))

/* What one run writes: the destination of every file and link of the set, in the order of the index. */
struct item {
	char kind;   /* 'F' a copy of src from the staging directory, 'L' a link to `to`, 'X' the output-class file */
	int phase;   /* 0 libraries, programs and X modules, 1 the output-class file, 2 what makes NVIDIA's EGL reachable */
	int soft;    /* an item that cannot be written is one warning; the set is installed without it */
	mode_t mode;
	char src[128];
	char to[GS_LINK_MAX];
	char path[GS_PATH_MAX];
};

struct plan {
	struct item *i;
	unsigned int n, skipped32;
	char version[32];
};

/* The directories of the files a run removed: the ones this package made go once they are empty. */
struct gone {
	char dir[GONE_MAX][GS_PATH_MAX];
	unsigned int n;
};

#define NAME_CHARS "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._+-"

/* A file name as it may appear in an index: no directory, no blank, nothing a path could hide in. */
static int name_ok(const char *s)
{
	size_t n = strlen(s);

	return n > 0 && n < 96 && s[0] != '.' && strspn(s, NAME_CHARS) == n;
}

/* A relative path of at most depth names; "..": allowed as a name when up is set (a link target). */
static int rel_ok(const char *s, unsigned int depth, int up)
{
	char copy[GS_PATH_MAX], *part, *save = NULL;
	unsigned int n = 0;

	if (!s[0] || s[0] == '/' || strlen(s) >= sizeof(copy) || strstr(s, "//") || s[strlen(s) - 1] == '/')
		return 0;
	gs_copy(copy, sizeof(copy), s);
	for (part = strtok_r(copy, "/", &save); part; part = strtok_r(NULL, "/", &save))
		if (++n > depth || !(name_ok(part) || (up && strcmp(part, "..") == 0)))
			return 0;
	return 1;
}

static int under(const char *path, const char *dir)
{
	size_t n = strlen(dir);

	return n && strncmp(path, dir, n) == 0 && path[n] == '/' && !strchr(path + n + 1, '/');
}

static const char *base_of(const char *path)
{
	const char *s = strrchr(path, '/');

	return s ? s + 1 : path;
}

static int lexists(const char *path)
{
	struct stat st;

	return lstat(path, &st) == 0;
}

/* Do the two directories name the same one (/lib/x86_64-linux-gnu and /usr/lib/x86_64-linux-gnu under the merged /usr)? */
static int same_dir(const char *a, const char *b)
{
	char ra[PATH_MAX], rb[PATH_MAX];

	return strcmp(a, b) == 0 || (realpath(a, ra) && realpath(b, rb) && strcmp(ra, rb) == 0);
}

/* The sets the s line of path names, as bits of gs_nvset.bit. */
static unsigned int sets_of(struct manifest *m, const char *path)
{
	struct entry *e = gs_manifest_find(m, 's', path);
	unsigned int b = 0;

	if (e) {
		b |= strstr(e->sha, gs_nvset_cuda.name) ? gs_nvset_cuda.bit : 0;
		b |= strstr(e->sha, gs_nvset_desktop.name) ? gs_nvset_desktop.bit : 0;
	}
	return b;
}

/* Writes the s line of path for the sets in bits; none drops it. */
static int sets_put(struct manifest *m, const char *path, unsigned int bits)
{
	static const char *const names[] = { NULL, "cuda", "desktop", "cuda,desktop" };
	struct entry *e = gs_manifest_find(m, 's', path);

	if (!(bits & 3)) {
		if (e)
			gs_manifest_drop(m, e);
		return 0;
	}
	return gs_manifest_add(m, 's', names[bits & 3], path);
}

int gs_nvlibs_pass(char type, const char *path)
{
	const char *base = base_of(path);

	if (type == 'f' && under(path, gs_nvgl.xconf) && strcmp(base, XCONF_NAME) == 0)
		return 2;
	if ((type == 'f' && (under(path, gs_nvgl.egl_vendor) || under(path, gs_nvgl.egl_platform))) ||
	    (type == 'l' && strcmp(base, GBM_NAME) == 0))
		return 0;
	return 1;
}

static int entry_intact(const struct entry *e, const char *full)
{
	char to[GS_LINK_MAX];
	ssize_t n;

	if (e->type == 'f')
		return gs_manifest_owns(full, e->sha) == OWN_YES;
	n = readlink(full, to, sizeof(to) - 1);
	return n > 0 && (to[n] = '\0', strcmp(to, e->sha) == 0);
}

/* The directory of path in out. */
static void dir_of(const char *path, char *out, size_t len)
{
	const char *slash = strrchr(path, '/');

	gs_pathf(out, len, "%.*s", slash ? (int)(slash - path) : 0, path);
}

/* Is dir one of the 64-bit library directories? */
static int anchor_dir(const char *dir)
{
	for (unsigned int k = 0; k < 3; k++)
		if (gs_nvgl.lib[k][0] && strcmp(dir, gs_nvgl.lib[k]) == 0)
			return 1;
	return 0;
}

/* The sets a file or link of the manifest belongs to. */
static unsigned int sets_at(struct manifest *m, const struct entry *e)
{
	return e->type == 'f' || e->type == 'l' ? sets_of(m, e->path) : 0;
}

/*
 * What the manifest m lists of the set: the directory and the version of its anchor library in dir and version, and
 * whether every listed file and link is still as it was installed, every file it set aside is still kept, and every library
 * of the set's list is there (an install of an earlier package lacks the ones a later list adds).
 * 1 complete, 0 nothing is listed, -1 something is missing or was changed (its path in bad).
 */
static int nv_state(struct manifest *m, const struct gs_nvset *set, const char *destdir, char *dir, size_t dlen,
		    char *version, size_t vlen, char *bad, size_t blen)
{
	char full[GS_PATH_MAX], d[GS_PATH_MAX], vdpau[GS_PATH_MAX];
	size_t alen = strlen(set->anchor);
	int complete = 1, have_x = !set->desktop, have_vendor = !set->desktop;

	dir[0] = version[0] = bad[0] = '\0';
	for (unsigned int i = 0; i < m->n && !dir[0]; i++) {
		const struct entry *e = &m->e[i];

		dir_of(e->path, d, sizeof(d));
		if (e->type == 'f' && (sets_at(m, e) & set->bit) && strncmp(base_of(e->path), set->anchor, alen) == 0 && anchor_dir(d)) {
			gs_copy(dir, dlen, d);
			gs_copy(version, vlen, base_of(e->path) + alen);
		}
	}
	if (!dir[0])
		return 0;
	for (unsigned int i = 0; i < m->n; i++) {
		const struct entry *e = &m->e[i];
		int ok = 1;

		if ((e->type == 'b' || e->type == 'v') && (sets_of(m, e->path) & set->bit)) {
			/* A file that was set aside is kept for uninstall: a diversion in dpkg's records (gs_nvlibs_line asks dpkg), a backup here. */
			if (e->type == 'b' && !gs_pathf(full, sizeof(full), "%s%s%s", destdir, gs_nvgl.backup, e->path) && !lexists(full))
				ok = 0;
		} else if (sets_at(m, e) & set->bit) {
			ok = !gs_pathf(full, sizeof(full), "%s%s", destdir, e->path) && entry_intact(e, full);
			have_x |= e->type == 'f' && gs_nvlibs_pass('f', e->path) == 2;
			have_vendor |= e->type == 'f' && under(e->path, gs_nvgl.egl_vendor);
		}
		if (!ok && complete) {
			complete = 0;
			gs_copy(bad, blen, full);
		}
	}
	/* Each library of the list, by its file in the set's directory (NVIDIA's VDPAU driver: its folder): <name>.so.<its version>. */
	gs_pathf(vdpau, sizeof(vdpau), "%s/vdpau", dir);
	for (const char *n = set->names; n && *n && complete;) {
		size_t nl = strcspn(n, " ");
		int found = 0;

		for (unsigned int i = 0; i < m->n && !found; i++) {
			const struct entry *e = &m->e[i];
			const char *base = base_of(e->path);

			found = e->type == 'f' && strncmp(base, n, nl) == 0 && strncmp(base + nl, ".so.", 4) == 0 && (sets_at(m, e) & set->bit) &&
				(under(e->path, dir) || under(e->path, vdpau));
		}
		if (!found) {
			complete = 0;
			gs_pathf(bad, blen, "%s%s/%.*s.so.%s", destdir, strncmp(n, "libvdpau_", 9) == 0 ? vdpau : dir, (int)nl, n, version);
		}
		n += nl;
		n += strspn(n, " ");
	}
	/* The desktop set is complete only with the output-class file and an EGL vendor file: a set that stopped half-way is not one. */
	if (complete && !have_x)
		gs_pathf(bad, blen, "%s%s/%s", destdir, gs_nvgl.xconf, XCONF_NAME);
	else if (complete && !have_vendor)
		gs_pathf(bad, blen, "%s%s/10_nvidia.json", destdir, gs_nvgl.egl_vendor);
	complete = complete && have_x && have_vendor;
	return complete ? 1 : -1;
}

int gs_nvlibs_state(const struct gs_nvset *set, const char *manifest, char *dir, size_t dlen, char *version, size_t vlen,
		    char *bad, size_t blen)
{
	struct manifest *m = calloc(1, sizeof(*m));
	int r;

	dir[0] = version[0] = bad[0] = '\0';
	if (!m)
		return 0;
	r = gs_manifest_load(manifest, m) ? 0 : nv_state(m, set, "", dir, dlen, version, vlen, bad, blen);
	free(m);
	return r;
}

static char *ldconfig_list(int (*capture)(const char *const argv[], char *out, size_t len))
{
	const char *const argv[] = { "ldconfig", "-p", NULL };
	char *out;

	if (!capture || !(out = malloc(1 << 20)))
		return NULL;
	out[0] = '\0';
	if (capture(argv, out, 1 << 20) != 0) {
		free(out);
		return NULL;
	}
	return out;
}

/* The first 64-bit entry of `ldconfig -p` that starts with name: its path in found. 1 when there is one. */
static int ldconfig_entry(const char *list, const char *name, char *found, size_t len)
{
	char *copy = strdup(list), *line, *save = NULL;
	int r = 0;

	if (!copy)
		return 0;
	for (line = strtok_r(copy, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
		const char *at = line + strspn(line, " \t"), *to = strstr(line, "=> ");

		/* The first entry of this machine's own kind is the one the loader takes. */
		if (strncmp(at, name, strlen(name)) != 0 || !to || !strstr(at, "x86-64"))
			continue;
		gs_copy(found, len, to + 3);
		r = 1;
		break;
	}
	free(copy);
	return r;
}

/* Does `ldconfig -p` (list) name a library in dir? */
static int ldconfig_lists(const char *list, const char *dir)
{
	char *copy = strdup(list), *line, *save = NULL, d[GS_PATH_MAX], prev[GS_PATH_MAX] = "";
	int r = 0;

	if (!copy)
		return 0;
	for (line = strtok_r(copy, "\n", &save); line && !r; line = strtok_r(NULL, "\n", &save)) {
		const char *to = strstr(line, "=> ");

		if (!to)
			continue;
		dir_of(to + 3, d, sizeof(d));
		if (strcmp(d, prev) == 0)
			continue;
		gs_copy(prev, sizeof(prev), d);
		r = same_dir(d, dir);
	}
	free(copy);
	return r;
}

/* The directory of n candidates that NVIDIA's installer takes: the first that `ldconfig -p` (list, may be NULL) names, else the first that exists. */
static void libdir_pick(char (*cand)[GS_PATH_MAX], unsigned int n, const char *list, char *out, size_t len)
{
	struct stat st;

	out[0] = '\0';
	for (unsigned int k = 0; list && k < n && cand[k][0]; k++)
		if (stat(cand[k], &st) == 0 && S_ISDIR(st.st_mode) && ldconfig_lists(list, cand[k])) {
			gs_copy(out, len, cand[k]);
			return;
		}
	for (unsigned int k = 0; k < n && cand[k][0]; k++)
		if (stat(cand[k], &st) == 0 && S_ISDIR(st.st_mode)) {
			gs_copy(out, len, cand[k]);
			return;
		}
}

/* The 64-bit and the 32-bit library directories; "" when there is none. */
static void libdirs(int (*capture)(const char *const argv[], char *out, size_t len), char *lib, char *lib32, size_t len)
{
	char *list = ldconfig_list(capture);

	libdir_pick(gs_nvgl.lib, 3, list, lib, len);
	if (lib32)
		libdir_pick(gs_nvgl.lib32, 2, list, lib32, len);
	free(list);
}

int gs_nvlibs_libdir(int (*capture)(const char *const argv[], char *out, size_t len), char *out, size_t len)
{
	libdirs(capture, out, NULL, len);
	return out[0] ? 0 : -1;
}

int gs_nvlibs_loader(const struct gs_nvset *set, int (*capture)(const char *const argv[], char *out, size_t len), const char *dir,
		     char *found, size_t len)
{
	char *out = ldconfig_list(capture), one[GS_PATH_MAX], d[GS_PATH_MAX];
	int r = -1;

	found[0] = '\0';
	if (!out)
		return -1;
	for (unsigned int i = 0; i < 2 && set->loader[i]; i++) {
		if (!ldconfig_entry(out, set->loader[i], one, sizeof(one)))
			continue;
		dir_of(one, d, sizeof(d));
		if (!same_dir(d, dir)) {
			gs_copy(found, len, one);
			r = 0;
			break;
		}
		r = 1;
	}
	free(out);
	return r;
}

/* The directory of a class in out: 0, 1 for a 32-bit class on a host without a 32-bit library directory, -EINVAL for one that is not known. */
static int class_dir(const char *class, const char *lib, const char *lib32, char *out, size_t len, int *phase)
{
	const char *slash = strchr(class, '/');
	size_t n = slash ? (size_t)(slash - class) : strlen(class);

	for (unsigned int k = 0; k < NV_CLASSES; k++) {
		const struct nv_class *c = &nv_classes[k];
		const char *dir = c->dir ? c->dir : strcmp(c->name, "lib") == 0 ? lib : lib32;

		if (strlen(c->name) != n || strncmp(c->name, class, n) != 0)
			continue;
		if (slash && (!c->sub || !rel_ok(slash + 1, 2, 0)))
			return -EINVAL;
		if (!dir[0])
			return 1;
		*phase = c->phase;
		/* The GBM backend link makes NVIDIA's EGL reachable for GBM. */
		if (!c->dir && slash && strcmp(slash + 1, "gbm") == 0)
			*phase = 2;
		return gs_pathf(out, len, "%s%s", dir, slash ? slash : "") ? -EINVAL : 0;
	}
	return -EINVAL;
}

static struct item *plan_add(struct plan *p)
{
	if (p->n == ITEM_MAX)
		return NULL;
	memset(&p->i[p->n], 0, sizeof(p->i[p->n]));
	return &p->i[p->n++];
}

static int in_plan(const struct plan *p, const char *path)
{
	for (unsigned int i = 0; p && i < p->n; i++)
		if (strcmp(p->i[i].path, path) == 0)
			return 1;
	return 0;
}

/*
 * The index the driver step wrote into stage, as the items to write: 0, -ENOENT without one, -EINVAL for one that is not
 * usable. A 32-bit file on a host without a 32-bit library directory is counted in p->skipped32 and left out.
 */
static int stage_read(const struct gs_nvset *set, const char *stage, const char *lib, const char *lib32, struct plan *p)
{
	char path[GS_PATH_MAX], have[65], dir[GS_PATH_MAX], *data, *line, *save = NULL;
	size_t len, alen = strlen(set->anchor);
	int r, anchor = 0, xconf = 0;

	p->n = p->skipped32 = 0;
	p->version[0] = '\0';
	if (gs_pathf(path, sizeof(path), "%s/index", stage))
		return -ENAMETOOLONG;
	if ((r = gs_read_whole(path, &data, &len, 1 << 18)))
		return r == -ENOENT ? -ENOENT : -EINVAL;
	r = 0;
	for (line = strtok_r(data, "\n", &save); line && !r; line = strtok_r(NULL, "\n", &save)) {
		char class[64], src[128], mode[8], sha[65], name[96], to[GS_LINK_MAX], *end;
		struct item *it;
		int phase = 0, c;

		if (strncmp(line, "version=", 8) == 0) {
			gs_copy(p->version, sizeof(p->version), line + 8);
			continue;
		}
		if (strncmp(line, "file=", 5) == 0) {
			unsigned long m;

			if (sscanf(line + 5, "%63s %127s %7s %64s %95s", class, src, mode, sha, name) != 5 || !rel_ok(src, 2, 0) ||
			    !name_ok(name) || strlen(sha) != 64 || (m = strtoul(mode, &end, 8), *end) || m > 0777 ||
			    gs_pathf(path, sizeof(path), "%s/%s", stage, src) || gs_sha256_file(path, have) || strcmp(have, sha) != 0) {
				r = -EINVAL;
				break;
			}
			if ((c = class_dir(class, lib, lib32, dir, sizeof(dir), &phase)) < 0) {
				r = -EINVAL;
				break;
			}
			if (c == 1) {
				p->skipped32++;
				continue;
			}
			if (!(it = plan_add(p))) {
				r = -EINVAL;
				break;
			}
			it->kind = strcmp(class, "xconf") == 0 ? 'X' : 'F';
			it->mode = (mode_t)m;
			gs_copy(it->src, sizeof(it->src), src);
			/* The libraries read the profiles only in /usr/share/nvidia, and draw without them: they may fail. */
			it->soft = strcmp(class, "share_nvidia") == 0 && strncmp(name, PROFILE_PREFIX, strlen(PROFILE_PREFIX)) == 0;
			anchor |= strcmp(class, "lib") == 0 && strncmp(name, set->anchor, alen) == 0 && strcmp(name + alen, p->version) == 0;
			xconf |= it->kind == 'X';
		} else if (strncmp(line, "link=", 5) == 0) {
			if (sscanf(line + 5, "%63s %95s %255s", class, name, to) != 3 || !name_ok(name) || !rel_ok(to, 3, 1)) {
				r = -EINVAL;
				break;
			}
			if ((c = class_dir(class, lib, lib32, dir, sizeof(dir), &phase)) < 0) {
				r = -EINVAL;
				break;
			}
			if (c == 1) {
				p->skipped32++;
				continue;
			}
			if (!(it = plan_add(p))) {
				r = -EINVAL;
				break;
			}
			it->kind = 'L';
			gs_copy(it->to, sizeof(it->to), to);
		} else {
			continue;
		}
		it->phase = phase;
		if (gs_pathf(it->path, sizeof(it->path), "%s/%s", dir, name)) {
			r = -EINVAL;
			break;
		}
		/* One item per place. */
		for (unsigned int k = 0; k + 1 < p->n && !r; k++)
			if (strcmp(p->i[k].path, it->path) == 0)
				r = -EINVAL;
	}
	free(data);
	if (!r && (!anchor || !p->version[0] || strspn(p->version, "0123456789.") != strlen(p->version) || (set->desktop && !xconf)))
		r = -EINVAL;
	return r;
}

/* Notes the directory of path, once, for nv_prune(). */
static void gone_add(struct gone *g, const char *path)
{
	char d[GS_PATH_MAX];

	dir_of(path, d, sizeof(d));
	for (unsigned int k = 0; k < g->n; k++)
		if (strcmp(g->dir[k], d) == 0)
			return;
	if (g->n < GONE_MAX)
		gs_copy(g->dir[g->n++], sizeof(g->dir[0]), d);
}

/*
 * Takes one entry of the set's out of place while it is unchanged: the file or link of type at path, and its s line. A file that
 * the other set has too stays, for that set. 1 when the manifest no longer lists it for this set, 0 when it is kept.
 */
static int nv_drop(struct ctx *x, const struct gs_nvset *set, char type, const char *path, const char *why, struct gone *g)
{
	struct entry *e = gs_manifest_find(&x->m, type, path);
	char full[GS_PATH_MAX];
	unsigned int sets;

	if (!e || gs_pathf(full, sizeof(full), "%s%s", x->destdir, path))
		return 0;
	sets = sets_at(&x->m, e);
	if (sets & ~set->bit) {
		sets_put(&x->m, path, sets & ~set->bit);
		return 1;
	}
	if (lexists(full)) {
		if (!entry_intact(e, full)) {
			printf("kept %s (changed since install)\n", full);
			return 0;
		}
		if (unlink(full)) {
			fprintf(stderr, "geforce-sriov: removing %s failed: %s\n", full, strerror(errno));
			return 0;
		}
		printf("removed %s: %s\n", full, why);
		x->written = 1;
		if (g)
			gone_add(g, path);
	}
	gs_manifest_drop(&x->m, e);
	sets_put(&x->m, path, 0);
	return 1;
}

/*
 * The directories this package made that held what a run removed go once they are empty, deepest first (the gbm/ folder), and
 * the folders of the backup and of the diversions, which only ever hold what was set aside.
 */
static void nv_prune(struct ctx *x, const struct gone *g)
{
	char full[GS_PATH_MAX];

	for (unsigned int i = x->m.n; i-- > 0;) {
		struct entry *e = &x->m.e[i];
		size_t n = strlen(e->path);
		int related;

		if (e->type != 'd')
			continue;
		related = strncmp(e->path, gs_nvgl.backup, strlen(gs_nvgl.backup)) == 0 || strncmp(e->path, gs_nvgl.divert, strlen(gs_nvgl.divert)) == 0;
		for (unsigned int k = 0; k < g->n && !related; k++)
			related = strncmp(g->dir[k], e->path, n) == 0 && (g->dir[k][n] == '\0' || g->dir[k][n] == '/');
		if (!related || gs_pathf(full, sizeof(full), "%s%s", x->destdir, e->path) || rmdir(full) != 0)
			continue;
		printf("removed %s/\n", full);
		gs_manifest_drop(&x->m, e);
	}
}

/* Moves from to to, also across file systems: 0 or -errno. */
static int move_file(const char *from, const char *to)
{
	char target[GS_LINK_MAX], *data;
	struct stat st;
	size_t len;
	ssize_t n;
	int r;

	if (rename(from, to) == 0)
		return 0;
	if (errno != EXDEV || lstat(from, &st))
		return -errno;
	if (S_ISLNK(st.st_mode)) {
		if ((n = readlink(from, target, sizeof(target) - 1)) <= 0)
			return -EINVAL;
		target[n] = '\0';
		if (symlink(target, to))
			return -errno;
	} else {
		if ((r = gs_read_whole(from, &data, &len, 1u << 30)))
			return r;
		r = gs_write_file_atomic(to, data, len, st.st_mode & 07777);
		free(data);
		if (r)
			return r;
	}
	return unlink(from) ? -errno : 0;
}

/* What a file set aside is recorded by: the digest of a file, link:<target> for a link. 0, or -EINVAL for anything else. */
static int aside_tag(const char *full, char *tag, size_t len)
{
	char target[GS_LINK_MAX];
	struct stat st;
	ssize_t n;

	if (lstat(full, &st))
		return -errno;
	if (S_ISLNK(st.st_mode)) {
		n = readlink(full, target, sizeof(target) - 1);
		if (n <= 0 || (size_t)n + 5 >= len)
			return -EINVAL;
		target[n] = '\0';
		if (strchr(target, ' ') || strchr(target, '\n'))
			return -EINVAL;
		memcpy(tag, "link:", 5);
		memcpy(tag + 5, target, (size_t)n + 1);
		return 0;
	}
	if (!S_ISREG(st.st_mode) || len < 65)
		return -EINVAL;
	return gs_sha256_file(full, tag) ? -EINVAL : 0;
}

/*
 * The name dpkg knows path by, when that is another name of the same file: under the merged /usr, /lib/x86_64-linux-gnu is
 * /usr/lib/x86_64-linux-gnu, and a package lists its files by the name it ships them under. 1 with the name in out.
 */
static int usr_alias(const char *path, char *out, size_t len)
{
	char a[GS_PATH_MAX], b[GS_PATH_MAX];

	if (strncmp(path, "/usr/", 5) == 0 ? gs_pathf(out, len, "%s", path + 4) : gs_pathf(out, len, "/usr%s", path))
		return 0;
	dir_of(path, a, sizeof(a));
	dir_of(out, b, sizeof(b));
	return strcmp(a, b) != 0 && same_dir(a, b);
}

/* The Debian package that owns path, by `dpkg-query -S` (exit 1: none; no dpkg: none): 1 with its name in owner. */
static int dpkg_owner(int (*capture)(const char *const argv[], char *out, size_t len), const char *path, char *owner, size_t len)
{
	const char *const argv[] = { "dpkg-query", "-S", path, NULL };
	char out[8192], *line, *save = NULL, *sep;

	out[0] = '\0';
	if (capture(argv, out, sizeof(out)) != 0)
		return 0;
	/* "<package>[:<arch>][, <package>...]: <path>"; a diversion is a line of its own. */
	for (line = strtok_r(out, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
		if (strncmp(line, "diversion by ", 13) == 0 || !(sep = strstr(line, ": ")) || strcmp(sep + 2, path) != 0)
			continue;
		*sep = '\0';
		line[strcspn(line, ", ")] = '\0';
		gs_copy(owner, len, line);
		return owner[0] != '\0';
	}
	return 0;
}

/* The v or b line of a file that was set aside at path (or at its other name under the merged /usr), or NULL. */
static struct entry *aside_at(struct manifest *m, const char *path)
{
	char alias[GS_PATH_MAX];
	struct entry *e = gs_manifest_find(m, 'v', path);

	if (!e)
		e = gs_manifest_find(m, 'b', path);
	if (!e && usr_alias(path, alias, sizeof(alias)) && !(e = gs_manifest_find(m, 'v', alias)))
		e = gs_manifest_find(m, 'b', alias);
	return e;
}

/*
 * Sets aside what is at path and is not this package's, before the set's file goes there: a file of a Debian package is diverted
 * to gs_nvgl.divert, any other one is moved to gs_nvgl.backup. 0, or a negative errno with the reason said.
 */
static int aside(struct ctx *x, const char *path, const struct gs_nvlibs_io *io)
{
	char full[GS_PATH_MAX], to[GS_PATH_MAX], dir[GS_PATH_MAX], owner[128], dpath[GS_PATH_MAX], tag[GS_LINK_MAX];
	struct entry *e = aside_at(&x->m, path);
	int r, owned = 0;

	if (gs_pathf(full, sizeof(full), "%s%s", x->destdir, path))
		return -ENAMETOOLONG;
	if (e) {
		fprintf(stderr, "geforce-sriov: %s exists and was not installed by geforce-sriov, and the file that was there before is set aside\n"
			"already. Move it away, then run the same install command again.\n", full);
		return -EEXIST;
	}
	if (!x->destdir[0] && io && io->capture) {
		gs_copy(dpath, sizeof(dpath), path);
		owned = dpkg_owner(io->capture, path, owner, sizeof(owner)) ||
			(usr_alias(path, dpath, sizeof(dpath)) && dpkg_owner(io->capture, dpath, owner, sizeof(owner)));
	}
	if (owned) {
		const char *argv[] = { "dpkg-divert", "--package", "geforce-sriov", "--rename", "--divert", to, dpath, NULL };

		if (gs_pathf(to, sizeof(to), "%s%s", gs_nvgl.divert, dpath))
			return -ENAMETOOLONG;
		dir_of(to, dir, sizeof(dir));
		if ((r = gs_install_dirs(x, dir)))
			return r;
		if (!io->run || io->run(argv) != 0 || lexists(full)) {
			fprintf(stderr, "geforce-sriov: %s belongs to the package %s, and `dpkg-divert --package geforce-sriov --rename --divert %s %s`\n"
				"failed, so it is not replaced.\n", full, owner, to, dpath);
			return -EIO;
		}
		printf("set aside %s: the file of the package %s is diverted to %s; uninstall puts it back\n", full, owner, to);
		return gs_manifest_add(&x->m, 'v', owner, dpath);
	}
	if (gs_pathf(to, sizeof(to), "%s%s%s", x->destdir, gs_nvgl.backup, path) || gs_pathf(dpath, sizeof(dpath), "%s%s", gs_nvgl.backup, path))
		return -ENAMETOOLONG;
	if ((r = aside_tag(full, tag, sizeof(tag)))) {
		fprintf(stderr, "geforce-sriov: %s exists, was not installed by geforce-sriov, and is neither a file nor a link, so it is not\n"
			"replaced. Move it away, then run the same install command again.\n", full);
		return r;
	}
	dir_of(dpath, dir, sizeof(dir));
	if ((r = gs_install_dirs(x, dir)) || (r = move_file(full, to))) {
		fprintf(stderr, "geforce-sriov: %s could not be moved to %s: %s, so it is not replaced.\n", full, to, strerror(-r));
		return r;
	}
	printf("set aside %s: it belongs to no package and is moved to %s; uninstall puts it back\n", full, to);
	return gs_manifest_add(&x->m, 'b', tag, path);
}

int gs_nvlibs_restore(struct manifest *m, const char *destdir, const struct gs_nvlibs_io *io)
{
	char full[GS_PATH_MAX], from[GS_PATH_MAX], tag[GS_LINK_MAX];
	int back = 0;

	for (unsigned int i = 0; i < m->n;) {
		struct entry *e = &m->e[i];
		int done = 0;

		/* Only once its place is free: a file of the set that was changed since install is kept there, and so is the one set aside. */
		if ((e->type != 'v' && e->type != 'b') || gs_pathf(full, sizeof(full), "%s%s", destdir, e->path) || lexists(full)) {
			i++;
			continue;
		}
		if (e->type == 'v') {
			const char *argv[] = { "dpkg-divert", "--package", "geforce-sriov", "--rename", "--remove", e->path, NULL };

			if (!destdir[0] && io && io->run && io->run(argv) == 0) {
				printf("put back %s, the file of the package %s\n", full, e->sha);
				done = 1;
			} else {
				fprintf(stderr, "geforce-sriov: warning: the file of the package %s at %s is not put back. Run: sudo dpkg-divert\n"
					"--package geforce-sriov --rename --remove %s\n", e->sha, full, e->path);
			}
		} else if (gs_pathf(from, sizeof(from), "%s%s%s", destdir, gs_nvgl.backup, e->path) == 0) {
			if (!lexists(from)) {
				fprintf(stderr, "geforce-sriov: warning: %s, the file install set aside from %s, is gone; nothing is put back there.\n", from, full);
				done = 1;
			} else if (aside_tag(from, tag, sizeof(tag)) || strcmp(tag, e->sha) != 0) {
				fprintf(stderr, "geforce-sriov: warning: %s, the file install set aside from %s, was changed since, and is kept there.\n",
					from, full);
			} else if (move_file(from, full) == 0) {
				printf("put back %s from %s\n", full, from);
				done = 1;
			} else {
				fprintf(stderr, "geforce-sriov: warning: %s could not be put back from %s: %s\n", full, from, strerror(errno));
			}
		}
		if (!done) {
			i++;
			continue;
		}
		back++;
		gs_manifest_drop(m, e);
	}
	return back;
}

/*
 * Every entry of the set that keep does not name goes (the files of another NVIDIA version, or the whole set);
 * the EGL files and the GBM link first, the output-class file last. Then what was set aside comes back where its place is free,
 * and the directories that held them go once empty. 1 when a file was removed or put back, so the loader's cache is made again.
 */
static int nv_sweep(struct ctx *x, const struct gs_nvset *set, const struct plan *keep, const char *why, const struct gs_nvlibs_io *io)
{
	struct cand {
		char type;
		char path[GS_PATH_MAX];
	} *c = malloc((x->m.n + 1) * sizeof(*c));
	struct gone *g = calloc(1, sizeof(*g));
	int before = x->written, changed;
	unsigned int n = 0;

	if (!c || !g) {
		free(c);
		free(g);
		return 0;
	}
	for (int pass = 0; pass < 3; pass++)
		for (unsigned int i = 0; i < x->m.n; i++) {
			const struct entry *e = &x->m.e[i];

			if ((sets_at(&x->m, e) & set->bit) && !in_plan(keep, e->path) && gs_nvlibs_pass(e->type, e->path) == pass) {
				c[n].type = e->type;
				gs_copy(c[n++].path, sizeof(c[0].path), e->path);
			}
		}
	x->written = 0;
	for (unsigned int k = 0; k < n; k++)
		nv_drop(x, set, c[k].type, c[k].path, why, g);
	changed = x->written | (gs_nvlibs_restore(&x->m, x->destdir, io) > 0);
	x->written = before | changed;
	nv_prune(x, g);
	free(c);
	free(g);
	return changed;
}

/*
 * The output-class file: NVIDIA's own, with ProbeAllGpus=false: NVIDIA's X driver otherwise probes every NVIDIA GPU, also the ones
 * reserved for VMs, and allocates about 1 MiB on each (measured 2026-11-12). NVIDIA documents the option for the Screen and Device
 * sections; xorg.conf(5) applies an OutputClass's Option entries to every matching device, so it is written here, where no BusID is
 * pinned. Made before anything is written, so that a file that cannot be used refuses the whole set (-EINVAL).
 * The keyword that ends the section is found with leading blanks and a carriage return allowed.
 */
static int xconf_render(const char *stage, const struct item *it, char **outp, size_t *lenp)
{
	char p[GS_PATH_MAX], *data, *out, *line, *rest;
	static const char head[] = "# NVIDIA's nvidia-drm-outputclass.conf, with one option that geforce-sriov adds.\n";
	size_t len, cap, off;
	int r, found = 0;

	if (gs_pathf(p, sizeof(p), "%s/%s", stage, it->src))
		return -ENAMETOOLONG;
	if ((r = gs_read_whole(p, &data, &len, 1 << 16)))
		return r;
	cap = len + sizeof(head) + 1024;
	if (!(out = malloc(cap))) {
		free(data);
		return -ENOMEM;
	}
	off = (size_t)snprintf(out, cap, "%s", head);
	rest = data;
	for (line = strsep(&rest, "\n"); line; line = strsep(&rest, "\n")) {
		const char *word = line + strspn(line, " \t");

		if (strncmp(word, "EndSection", 10) == 0 && word[10 + strspn(word + 10, " \t\r")] == '\0' && !found) {
			off += (size_t)snprintf(out + off, cap - off,
						"    # geforce-sriov: X probes only the boot display card, not the other NVIDIA cards; Xorg and the window manager can still keep their device nodes open.\n"
						"    # To run X on another NVIDIA GPU too, edit or remove this file (install writes it again), or run: sudo geforce-sriov setup --host-desktop=off\n"
						"    Option         \"ProbeAllGpus\" \"false\"\n");
			found = 1;
		}
		/* A last empty piece is only the end of the final newline. */
		if (!rest && !*line)
			break;
		off += (size_t)snprintf(out + off, cap - off, "%s\n", line);
	}
	free(data);
	if (!found) {
		free(out);
		return -EINVAL;
	}
	*outp = out;
	*lenp = off;
	return 0;
}

static void run_ldconfig(const struct gs_nvset *set, const struct gs_nvlibs_io *io)
{
	const char *const argv[] = { "ldconfig", NULL };

	if (io && io->run && io->run(argv) != 0)
		fprintf(stderr, "geforce-sriov: warning: ldconfig failed. Run `sudo ldconfig`, so that programs find NVIDIA's %s libraries.\n",
			set->desktop ? "graphics" : "CUDA");
}

/* The reason a set is removed. */
static const char *off_why(const struct gs_nvset *set)
{
	return set->desktop ? "host desktop is off" : "host CUDA is off";
}

/* Is the entry at path this package's, of the item's kind: a file for a file, a link for a link? */
static int item_ours(struct manifest *m, const struct item *it)
{
	return gs_manifest_find(m, it->kind == 'L' ? 'l' : 'f', it->path) != NULL;
}

/* Writes one item of the set: what is in its place and is not this package's is set aside first. */
static int item_write(struct ctx *x, const struct gs_nvset *set, const char *stage, const struct item *it, const char *xbuf, size_t xlen,
		      const struct gs_nvlibs_io *io, struct gone *g)
{
	char full[GS_PATH_MAX], src[GS_PATH_MAX];
	int r = 0;

	if (gs_pathf(full, sizeof(full), "%s%s", x->destdir, it->path))
		return -ENAMETOOLONG;
	/* Another NVIDIA version's link where a file now goes, or the other way round: this package's own, which goes first. */
	if (!item_ours(&x->m, it) && gs_manifest_find(&x->m, it->kind == 'L' ? 'f' : 'l', it->path) &&
	    !nv_drop(x, set, it->kind == 'L' ? 'f' : 'l', it->path, "it is replaced by the new version", g))
		return -EEXIST;
	if (!item_ours(&x->m, it) && lexists(full) && (r = aside(x, it->path, io)))
		return r;
	if (it->kind == 'F' && !gs_pathf(src, sizeof(src), "%s/%s", stage, it->src))
		r = gs_install_copy(x, src, it->path, it->mode);
	else if (it->kind == 'L')
		r = gs_install_link(x, it->path, it->to);
	else if (it->kind == 'X')
		r = gs_install_put(x, it->path, xbuf, xlen, it->mode);
	return r ? r : sets_put(&x->m, it->path, sets_of(&x->m, it->path) | set->bit);
}

int gs_nvlibs_sync(struct ctx *x, const struct gs_nvset *set, const struct gs_nvdest *d, int want, const struct gs_nvlibs_io *io)
{
	char have_dir[GS_PATH_MAX], version[32], bad[GS_PATH_MAX], lib[GS_PATH_MAX], lib32[GS_PATH_MAX];
	const char *const rm_stage[] = { "rm", "-rf", "--", d->stage, NULL };
	const char *what = set->desktop ? "NVIDIA's graphics libraries" : "NVIDIA's CUDA libraries";
	const char *label = set->desktop ? "host desktop" : "host CUDA";
	struct plan p = { NULL, 0, 0, "" };
	struct gone *g = calloc(1, sizeof(*g));
	char *xbuf = NULL;
	size_t xlen = 0;
	int before = x->written, r = 0, state, staged;

	x->written = 0;
	if (!g)
		return -ENOMEM;
	if (!want) {
		if (nv_sweep(x, set, NULL, off_why(set), io))
			run_ldconfig(set, io);
		if (gs_exists(d->stage) && io && io->run)
			io->run(rm_stage);
		goto out;
	}
	libdirs(io ? io->capture : NULL, lib, lib32, sizeof(lib));
	p.i = calloc(ITEM_MAX, sizeof(*p.i));
	if (!p.i) {
		free(g);
		return -ENOMEM;
	}
	staged = lib[0] ? stage_read(set, d->stage, lib, lib32, &p) : -ENOENT;
	if (!lib[0] && gs_exists(d->stage))
		fprintf(stderr, "geforce-sriov: warning: %s are not installed: this host has none of the library directories %s, %s and %s.\n",
			what, gs_nvgl.lib[0], gs_nvgl.lib[1], gs_nvgl.lib[2]);
	if (staged == -EINVAL)
		fprintf(stderr, "geforce-sriov: warning: %s does not hold what the driver step recorded there; %s\n"
			"are not installed from it.\n", d->stage, what);
	if (staged == 0 && set->desktop && d->accept && d->accept[0] && strcmp(p.version, d->accept) != 0) {
		fprintf(stderr, "geforce-sriov: warning: NVIDIA's graphics libraries are not installed: the staged ones are version %s and the installed\n"
			"nvidia.ko accepts version %s. Run `sudo ./geforce-sriov setup --vgpu-bundle PATH` with NVIDIA's vGPU software download of\n"
			"the version the driver was built for.\n", p.version, d->accept);
		staged = -ECANCELED;
	}
	if (staged == 0) {
		/* What the vGPU host package's own installer installed stays its own. */
		for (unsigned int i = 0; i < p.n;) {
			if (!gs_nvidia_installer_lists(gs_nvgl.nvidia_log, p.i[i].path)) {
				i++;
				continue;
			}
			printf("%s: %s%s is not installed: NVIDIA's vGPU host package installed it (%s)\n", label, x->destdir, p.i[i].path,
			       gs_nvgl.nvidia_log);
			memmove(&p.i[i], &p.i[i + 1], (p.n - i - 1) * sizeof(p.i[0]));
			p.n--;
		}
		if (p.skipped32)
			printf("%s: the 32-bit files are not installed: this host has no 32-bit library directory (%s or %s), and NVIDIA's\n"
			       "installer leaves them out then too.\n", label, gs_nvgl.lib32[0], gs_nvgl.lib32[1]);
		/* NVIDIA's output-class file has to be usable before the first file is written. */
		for (unsigned int i = 0; i < p.n && staged == 0; i++)
			if (p.i[i].kind == 'X' && xconf_render(d->stage, &p.i[i], &xbuf, &xlen)) {
				fprintf(stderr, "geforce-sriov: warning: NVIDIA's graphics libraries are not installed: %s/%s has no `EndSection` line\n"
					"that geforce-sriov can add its option before. Nothing was written.\n", d->stage, p.i[i].src);
				staged = -ECANCELED;
			}
	}
	if (staged == 0) {
		/*
		 * Phase 0: the libraries, programs and X modules, then the loader's cache; phase 1: the output-class file; then the files of
		 * another version or release go, and the cache is made again; phase 2: what makes NVIDIA's EGL reachable.
		 */
		for (int phase = 0; phase < 3 && !r; phase++) {
			if (phase == 1 && x->written)
				run_ldconfig(set, io);
			if (phase == 2 && nv_sweep(x, set, &p, set->desktop ? "it belongs to another version of NVIDIA's graphics libraries" :
						   "it belongs to another version of NVIDIA's CUDA libraries", io))
				run_ldconfig(set, io);
			for (unsigned int i = 0; i < p.n && !r; i++) {
				const struct item *it = &p.i[i];
				int w;

				if (it->phase != phase)
					continue;
				w = item_write(x, set, d->stage, it, xbuf, xlen, io, g);
				if (w && it->soft) {
					fprintf(stderr, "geforce-sriov: warning: %s%s could not be written: %s. The set is installed without it.\n",
						x->destdir, it->path, strerror(-w));
					w = 0;
				}
				r = w;
			}
		}
		if (r && set->desktop) {
			/* Not a set that stopped half-way: what this run wrote is taken out again, NVIDIA's EGL first and the output-class file last. */
			if (nv_sweep(x, set, NULL, "the install of NVIDIA's graphics libraries failed", io))
				run_ldconfig(set, io);
			fprintf(stderr, "geforce-sriov: warning: NVIDIA's graphics libraries could not be installed: %s. What this run wrote was taken\n"
				"out again, and what it set aside was put back; the desktop is as it was without them. Fix the cause, then run the same\n"
				"install command again.\n", strerror(-r));
			staged = -ECANCELED;
		} else if (r) {
			fprintf(stderr, "geforce-sriov: warning: NVIDIA's CUDA libraries could not be installed: %s. CUDA programs on the host may\n"
				"not start. Fix the cause, then run the same install command again.\n", strerror(-r));
		} else {
			if (io && io->run)
				io->run(rm_stage);
			if (x->written)
				printf("%s: %s and programs %s are installed where NVIDIA's installer puts them (libraries in %s%s)\n", label, what,
				       p.version, x->destdir, lib);
		}
		nv_prune(x, g);
	}
	free(xbuf);
	state = nv_state(&x->m, set, x->destdir, have_dir, sizeof(have_dir), version, sizeof(version), bad, sizeof(bad));
	if (x->destdir[0]) {
		if (state != 1)
			printf("%s: %s are not part of a staged install. On the target host,\n"
			       "`sudo ./geforce-sriov setup --%s=on --vgpu-bundle PATH` in the source folder installs them.\n",
			       label, what, set->desktop ? "host-desktop" : "host-cuda");
	} else if (state == 0 && staged != -ECANCELED) {
		if (!set->desktop)
			fprintf(stderr, "geforce-sriov: warning: host CUDA is on, but NVIDIA's CUDA library (libcuda) is not installed, so CUDA\n"
				"programs on the host cannot start. It comes from the Linux driver package of NVIDIA's download, and this run did\n"
				"not get it from there (%s has the reason when that package was read).\n"
				"Run `sudo ./geforce-sriov setup --host-cuda=on --vgpu-bundle PATH` in the source folder with that download.\n",
				GS_DRIVER_LOG);
		else
			fprintf(stderr, "geforce-sriov: warning: host_desktop=on, but NVIDIA's graphics libraries are not installed, so the desktop\n"
				"is drawn by the CPU. They come from the Linux driver package of NVIDIA's download, and this run did not get\n"
				"them from there (%s has the reason when that package was read).\n"
				"Run `sudo ./geforce-sriov setup --host-desktop=on --vgpu-bundle PATH` in the source folder with that download.\n",
				GS_DRIVER_LOG);
	} else if (state < 0) {
		fprintf(stderr, "geforce-sriov: warning: %s are incomplete: %s is missing or was changed since\n"
			"install. Run `sudo ./geforce-sriov setup --%s=on --vgpu-bundle PATH` in the source folder to install\n"
			"them again.\n", what, bad, set->desktop ? "host-desktop" : "host-cuda");
	} else if (state == 1 && io && io->capture && gs_nvlibs_loader(set, io->capture, have_dir, bad, sizeof(bad)) == 0) {
		fprintf(stderr, "geforce-sriov: warning: programs on this host load another %s library first: %s. geforce-sriov did\n"
			"not install it and leaves it as it is. It works only if it has the version of the loaded NVIDIA driver;\n"
			"otherwise remove it or move it away, then run `ldconfig`. The libraries of this install are in %s.\n",
			set->desktop ? "NVIDIA graphics" : "CUDA", bad, have_dir);
	}
out:
	free(p.i);
	free(g);
	r = x->written;
	x->written |= before;
	return r;
}

int gs_nvlibs_apply(const struct gs_nvset *set, const char *manifest, const struct gs_nvdest *d, int want, const struct gs_nvlibs_io *io)
{
	struct ctx *x = calloc(1, sizeof(*x));
	int r;

	if (!x)
		return -ENOMEM;
	x->destdir = "";
	if ((r = gs_manifest_load(manifest, &x->m)) == 0) {
		gs_nvlibs_sync(x, set, d, want, io);
		/* No rollback follows: the previous copies of the replaced files go. */
		gs_install_prev_drop(x);
		r = gs_manifest_save(manifest, &x->m);
	}
	free(x);
	return r;
}

/* A library of the installed set that cannot load: the first soname `ldd` cannot find, "" when none. */
static void unresolved(int (*capture)(const char *const argv[], char *out, size_t len), const char *dir, const char *version, char *out,
		       size_t len)
{
	static const char *const names[] = { "libEGL_nvidia.so.", "libGLX_nvidia.so." };
	char path[GS_PATH_MAX], *text = malloc(1 << 16), *at;

	out[0] = '\0';
	if (!text)
		return;
	for (unsigned int i = 0; i < 2 && !out[0]; i++) {
		const char *argv[] = { "ldd", path, NULL };

		if (gs_pathf(path, sizeof(path), "%s/%s%s", dir, names[i], version))
			continue;
		text[0] = '\0';
		if (capture(argv, text, 1 << 16) != 0 || !(at = strstr(text, "=> not found")))
			continue;
		while (at > text && at[-1] != '\n')
			at--;
		at += strspn(at, " \t");
		gs_copy(out, len, at);
		if ((at = strchr(out, ' ')))
			*at = '\0';
		if (out[0])
			snprintf(out + strlen(out), len - strlen(out), " (of %s%s)", names[i], version);
	}
	free(text);
}

/* A file of another package that the set replaced and that dpkg no longer diverts for geforce-sriov: its path in out, 1. */
static int diversion_lost(const struct gs_nvset *set, const char *manifest, int (*capture)(const char *const argv[], char *out, size_t len),
			  char *out, size_t len)
{
	struct manifest *m = calloc(1, sizeof(*m));
	int lost = 0;

	out[0] = '\0';
	if (!m || gs_manifest_load(manifest, m)) {
		free(m);
		return 0;
	}
	for (unsigned int i = 0; i < m->n && !lost; i++) {
		const struct entry *e = &m->e[i];
		const char *argv[] = { "dpkg-divert", "--listpackage", e->path, NULL };
		char who[256] = "";

		if (e->type != 'v' || !(sets_of(m, e->path) & set->bit))
			continue;
		if (capture(argv, who, sizeof(who)) == 0 && (who[strcspn(who, "\n")] = '\0', strcmp(who, "geforce-sriov") == 0))
			continue;
		snprintf(out, len, "%s, the file of the package %s", e->path, e->sha);
		lost = 1;
	}
	free(m);
	return lost;
}

int gs_nvlibs_line(const struct gs_nvset *set, const char *manifest, int want,
		   int (*capture)(const char *const argv[], char *out, size_t len), char *line, size_t len)
{
	char dir[GS_PATH_MAX], version[32], bad[GS_PATH_MAX];
	int state = gs_nvlibs_state(set, manifest, dir, sizeof(dir), version, sizeof(version), bad, sizeof(bad));
	const char *flag = set->desktop ? "host-desktop" : "host-cuda";

	line[0] = '\0';
	if (!want) {
		if (!state)
			return 0;
		if (set->desktop)
			snprintf(line, len, "NVIDIA's graphics libraries %s are installed in %s although host_desktop=off; the next install from "
				 "the source folder (`sudo ./geforce-sriov install` there) removes them", version, dir);
		else
			snprintf(line, len, "libcuda %s is installed in %s although host_cuda=off; the next install from the source folder "
				 "(`sudo ./geforce-sriov install` there) removes it", version, dir);
		return 2;
	}
	if (!state) {
		if (set->desktop)
			snprintf(line, len, "not installed, so the desktop is drawn by the CPU; run `sudo ./geforce-sriov setup "
				 "--host-desktop=on --vgpu-bundle PATH` in the source folder with NVIDIA's vGPU software download");
		else
			snprintf(line, len, "not installed, so CUDA programs on the host cannot start; run `sudo ./geforce-sriov setup "
				 "--host-cuda=on --vgpu-bundle PATH` in the source folder with NVIDIA's vGPU software download");
		return -1;
	}
	if (state < 0) {
		snprintf(line, len, "incomplete: %s is missing or was changed since install; run `sudo ./geforce-sriov setup "
			 "--%s=on --vgpu-bundle PATH` in the source folder to install them again", bad, flag);
		return -1;
	}
	if (capture && diversion_lost(set, manifest, capture, bad, sizeof(bad))) {
		snprintf(line, len, "dpkg no longer diverts %s for geforce-sriov, so an upgrade of that package can replace the file "
			 "installed there; run `sudo ./geforce-sriov setup --%s=on --vgpu-bundle PATH` in the source folder", bad, flag);
		return -1;
	}
	if (capture && gs_nvlibs_loader(set, capture, dir, bad, sizeof(bad)) == 0) {
		if (set->desktop)
			snprintf(line, len, "NVIDIA's graphics libraries %s are installed in %s, but programs load another one first: %s, "
				 "which geforce-sriov did not install. Remove it or move it away, then run `sudo ldconfig`", version, dir, bad);
		else
			snprintf(line, len, "libcuda %s is installed in %s, but programs load another one first: %s, which geforce-sriov did "
				 "not install. Remove it or move it away, then run `sudo ldconfig`", version, dir, bad);
		return -1;
	}
	if (set->desktop && capture) {
		unresolved(capture, dir, version, bad, sizeof(bad));
		if (bad[0]) {
			snprintf(line, len, "NVIDIA's graphics libraries %s are installed in %s, but a library cannot load: %s is not found; "
				 "install the distribution package that has it", version, dir, bad);
			return -1;
		}
	}
	if (set->desktop)
		snprintf(line, len, "NVIDIA's graphics libraries %s are installed in %s", version, dir);
	else
		snprintf(line, len, "libcuda %s is installed in %s", version, dir);
	return 1;
}

const char *gs_host_desktop_name(enum gs_host_desktop m)
{
	return m == GS_DESKTOP_ON ? "on" : "off";
}

/* Does the process's memory map name one of NVIDIA's graphics libraries (or X driver)? 1, 0, or -2 when the map cannot be read (another user's process). */
static int maps_have_nvidia(const char *path)
{
	FILE *f = fopen(path, "r");
	char line[GS_PATH_MAX + 128];
	int r = 0;

	if (!f)
		return -2;
	while (!r && fgets(line, sizeof(line), f))
		r = strstr(line, "/nvidia_drv.so") || strstr(line, "/libnvidia-glcore.so") || strstr(line, "/libnvidia-eglcore.so") ||
		    strstr(line, "/libEGL_nvidia.so");
	fclose(f);
	return r;
}

/* 1 draws with NVIDIA, 0 does not, -2 cannot be told, -1 nothing: the better answer wins. */
static int server_rank(int v)
{
	return v == 1 ? 3 : v == 0 ? 2 : v == -2 ? 1 : 0;
}

/* The display servers by command (/proc/PID/comm) and the name messages give them: the one list of X servers and Wayland compositors. */
static const struct {
	const char *comm, *label;
} desktop_known[] = {
	{ "Xorg", "the X server" }, { "Xwayland", "Xwayland" }, { "kwin_wayland", "kwin_wayland" },
	{ "gnome-shell", "gnome-shell" }, { "mutter", "mutter" }, { "sway", "sway" }, { "weston", "weston" },
	{ "Hyprland", "Hyprland" }, { "labwc", "labwc" }, { "wayfire", "wayfire" }, { "river", "river" }, { "niri", "niri" },
	{ "cosmic-comp", "cosmic-comp" }, { "gamescope", "gamescope" },
};

/* The command of process pid below proc into comm ("" when it cannot be read); its label when it is a display server on the list, else NULL. */
static const char *desktop_comm(const char *proc, const char *pid, char *comm, size_t len)
{
	char p[GS_PATH_MAX];

	comm[0] = '\0';
	if (pid[0] < '0' || pid[0] > '9' || gs_pathf(p, sizeof(p), "%s/%s/comm", proc, pid) || gs_read_attr(p, comm, len))
		return NULL;
	for (size_t k = 0; k < sizeof(desktop_known) / sizeof(desktop_known[0]); k++)
		if (strcmp(comm, desktop_known[k].comm) == 0)
			return desktop_known[k].label;
	return NULL;
}

/* What one process holds (gs_pid_nodes): a node of an NVIDIA GPU (a DRM card or framebuffer, gs_node_nvidia, or /dev/nvidia*), and a card or framebuffer of another GPU. */
struct held {
	const char *sys;
	int nvidia, other;
};

static void note_held(void *ctx, const char *proc, const char *pid, const char *node)
{
	struct held *w = ctx;

	(void)proc;
	(void)pid;
	if (strncmp(node, "/dev/nvidia", 11) == 0 || gs_node_nvidia(w->sys, node))
		w->nvidia = 1;
	else if (strncmp(node, "/dev/dri/card", 13) == 0 || strncmp(node, "/dev/fb", 7) == 0)
		w->other = 1;
}

int gs_desktop_servers(const char *sys, const char *proc, char *line, size_t len)
{
	DIR *d = opendir(proc);
	struct dirent *de;
	int found = -1;

	line[0] = '\0';
	if (!d)
		return -1;
	while ((de = readdir(d))) {
		char p[GS_PATH_MAX], comm[64];
		const char *label = desktop_comm(proc, de->d_name, comm, sizeof(comm));
		struct held w = { sys, 0, 0 };

		if (!label || gs_pathf(p, sizeof(p), "%s/%s/maps", proc, de->d_name))
			continue;
		/* A server seen drawing on another GPU only is no business of NVIDIA's driver: its renderer says nothing about the host desktop. */
		gs_pid_nodes(proc, de->d_name, note_held, &w);
		if (w.other && !w.nvidia)
			continue;
		/* A server that draws with NVIDIA's driver wins over one that does not. */
		{
			int nv = maps_have_nvidia(p);

			if (server_rank(nv) > server_rank(found)) {
				snprintf(line, len, "%s (pid %s)", label, de->d_name);
				found = nv;
			}
		}
	}
	closedir(d);
	return found;
}

struct desktop_find {
	const char *sys;
	const struct gs_addr *pf; /* NULL: any NVIDIA GPU */
	long minor;               /* pf's Device Minor, -1 when it has none */
	char *who;
	size_t len;
	int found; /* 0 none, 1 a process off the list, 2 a display server on the list */
};

/* 1 when node belongs to s->pf: a card or framebuffer whose device is pf, or /dev/nvidiaN with pf's minor. */
static int node_on_pf(const struct desktop_find *s, const char *node)
{
	struct gs_addr a;
	char *end;
	long m;

	if (strncmp(node, "/dev/nvidia", 11) == 0) {
		m = strtol(node + 11, &end, 10);
		return end != node + 11 && !*end && m == s->minor;
	}
	if (strncmp(node, "/dev/dri/card", 13) == 0)
		return !gs_class_device_bdf(s->sys, "drm", node + 9, &a) && strcmp(a.str, s->pf->str) == 0;
	return strncmp(node, "/dev/fb", 7) == 0 && !gs_class_device_bdf(s->sys, "graphics", node + 5, &a) && strcmp(a.str, s->pf->str) == 0;
}

/*
 * gs_node_holders' callback: a holder of a DRM card node or a framebuffer of an NVIDIA GPU, or a display server on the list that holds
 * an NVIDIA device node (NVIDIA's X driver without KMS opens only those). NVIDIA's daemons, CUDA programs and transcoders hold
 * /dev/nvidia* or render nodes, and QEMU holds VFIO nodes: none of them draws a session. logind and seatd hold card nodes for a
 * session, which holds them too; plymouth is the boot splash.
 */
static void desktop_holder(void *ctx, const char *proc, const char *pid, const char *node)
{
	struct desktop_find *s = ctx;
	char comm[64];
	const char *label;

	if (s->found == 2)
		return;
	label = desktop_comm(proc, pid, comm, sizeof(comm));
	if (strncmp(node, "/dev/nvidia", 11) == 0 ? !label : !gs_node_nvidia(s->sys, node))
		return;
	if (s->pf && !node_on_pf(s, node))
		return;
	if (strcmp(comm, "systemd-logind") == 0 || strcmp(comm, "seatd") == 0 || strcmp(comm, "plymouthd") == 0 || (!label && s->found))
		return;
	if (comm[0])
		snprintf(s->who, s->len, "process %s (%s)", pid, comm);
	else
		snprintf(s->who, s->len, "process %s", pid);
	s->found = label ? 2 : 1;
}

int gs_desktop_session(const char *sys, const char *proc, const struct gs_addr *pf, char *who, size_t len)
{
	struct desktop_find s = { sys, pf, -1, who, len, 0 };
	char p[GS_PATH_MAX];

	who[0] = '\0';
	if (pf && !gs_pathf(p, sizeof(p), "%s/driver/nvidia/gpus/%s/information", proc, pf->str))
		s.minor = gs_proc_field(p, "Device Minor");
	gs_node_holders(proc, desktop_holder, &s);
	return s.found != 0;
}

/*
 * The host desktop sentence of the host checks when it is wanted: sv is gs_desktop_servers' answer for the display
 * server named in server, stale is 1 when the running nvidia module is not the installed build (loaded is the
 * sentence that says so). "Draws in software" is said only when the live renderer is seen to be software; a
 * display server that draws with NVIDIA's driver, or none that can be told, gets the power-cycle sentence.
 */
int gs_desktop_draw_line(int sv, const char *server, int stale, const char *loaded, char *line, size_t len)
{
	line[0] = '\0';
	if (stale && sv == 0) {
		snprintf(line, len, "%s draws in software, and the running nvidia module is not the installed build; the host "
			 "desktop stays in software until the next reboot loads it (%s)", server, loaded);
		return 3;
	}
	if (stale) {
		if (sv == 1)
			snprintf(line, len, "%s draws with NVIDIA's driver; the rebuilt module is used after the next reboot (%s)",
				 server, loaded);
		else
			snprintf(line, len, "the running nvidia module is not the installed build; the rebuilt module is used after "
				 "the next reboot (%s)", loaded);
		return 1;
	}
	if (sv == 0) {
		snprintf(line, len, "%s runs without NVIDIA's graphics libraries although host_desktop is on; the desktop draws in "
			 "software. The X log (/var/log/Xorg.0.log) and `journalctl -k | grep 'API mismatch'` say why", server);
		return 2;
	}
	if (sv == -2) {
		snprintf(line, len, "%s is running; whether it draws with NVIDIA's driver cannot be checked without root", server);
		return 1;
	}
	return 0;
}
