// SPDX-License-Identifier: MIT
#include <dirent.h>
#include <time.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

#include "gs_lifecycle.h"
#include "gs_internal.h"
#include "gs_hook.h"

_Static_assert(GS_HOOK_DRIVER_MAJOR == GS_HOST_MAJOR, "the hook and the CLI admit the same driver major");

/* ---- prerequisites and NVIDIA's package --------------------------------- */

int gs_dep_present(enum gs_dep dep, const char *release)
{
	char p[GS_PATH_MAX];

	switch (dep) {
	case GS_DEP_HEADERS:
		return release && release[0] && !gs_pathf(p, sizeof(p), "/lib/modules/%s/build/Makefile", release) &&
		       gs_exists(p);
	case GS_DEP_DKMS:
		return gs_find_program("dkms", p, sizeof(p)) == 0;
	case GS_DEP_PCIUTILS:
		return gs_find_program("lspci", p, sizeof(p)) == 0 && gs_find_program("setpci", p, sizeof(p)) == 0;
	default:
		return gs_find_program("cc", p, sizeof(p)) == 0 && gs_find_program("make", p, sizeof(p)) == 0;
	}
}

/* Live install, before anything is written: a missing prerequisite refuses. */
int gs_deps_step(void)
{
	char rel[128] = "";

	gs_read_attr(GS_LIVE_PROC "/sys/kernel/osrelease", rel, sizeof(rel));
	for (unsigned int d = 0; d < GS_DEP_COUNT; d++) {
		if (gs_dep_present((enum gs_dep)d, rel))
			continue;
		fprintf(stderr, "geforce-sriov: refused, nothing changed: a prerequisite is missing; `sudo geforce-sriov install --dry-run`\n"
			"names it. " GS_PREREQ_MSG "\n");
		return GS_EXIT_REFUSED;
	}
	return GS_EXIT_OK;
}

/* ---- kernel GPU drivers that take an NVIDIA GPU before nvidia does ------- */

/* 1 when a *.conf file in one of root's modprobe.d directories has a `blacklist name` line. */
static int module_blocked(const char *root, const char *name)
{
	static const char *const dirs[] = { "/etc/modprobe.d", "/run/modprobe.d", "/usr/lib/modprobe.d", "/lib/modprobe.d" };
	int found = 0;

	for (unsigned int i = 0; i < sizeof(dirs) / sizeof(dirs[0]) && !found; i++) {
		char dir[GS_PATH_MAX], p[GS_PATH_MAX];
		struct dirent *de;
		DIR *d;

		if (gs_pathf(dir, sizeof(dir), "%s%s", root, dirs[i]) || !(d = opendir(dir)))
			continue;
		while (!found && (de = readdir(d))) {
			size_t n = strlen(de->d_name);
			char *data, *line, *save = NULL;
			size_t len;

			if (n <= 5 || strcmp(de->d_name + n - 5, ".conf") || gs_pathf(p, sizeof(p), "%s/%s", dir, de->d_name) ||
			    gs_read_whole(p, &data, &len, GS_CONFIG_MAX_BYTES))
				continue;
			for (line = strtok_r(data, "\n", &save); line && !found; line = strtok_r(NULL, "\n", &save)) {
				char *rest = NULL, *w = strtok_r(line, " \t\r", &rest), *m = w ? strtok_r(NULL, " \t\r", &rest) : NULL;

				found = w && m && strcmp(w, "blacklist") == 0 && strcmp(m, name) == 0;
			}
			free(data);
		}
		closedir(d);
	}
	return found;
}

/* 1 when root's modules.dep of kernel release names the loadable module name (name.ko, compressed or not). */
static int module_available(const char *root, const char *release, const char *name)
{
	char p[GS_PATH_MAX], line[512];
	size_t n = strlen(name);
	int found = 0;
	FILE *f;

	if (!release[0] || gs_pathf(p, sizeof(p), "%s/lib/modules/%s/modules.dep", root, release) || !(f = fopen(p, "r")))
		return 0;
	while (!found && fgets(line, sizeof(line), f)) {
		char *colon = strchr(line, ':'), *base;

		if (!colon)
			continue;
		*colon = '\0';
		base = strrchr(line, '/') ? strrchr(line, '/') + 1 : line;
		found = strncmp(base, name, n) == 0 && strncmp(base + n, ".ko", 3) == 0;
	}
	fclose(f);
	return found;
}

int gs_gpu_driver_conflict(const char *root, const char *release, const char *indent, char *msg, size_t len)
{
	static const char *const names[] = { "nouveau", "nova_core", "nova" };
	char p[GS_PATH_MAX];
	const char *name = NULL;
	int kind = 0;

	for (unsigned int i = 0; i < sizeof(names) / sizeof(names[0]) && !kind; i++)
		if (!gs_pathf(p, sizeof(p), "%s/sys/module/%s", root, names[i]) && gs_exists(p))
			kind = GS_GPU_DRIVER_LOADED, name = names[i];
	/* nouveau counts only while loaded, as before; nova and nova_core also when the kernel has them and nothing blocks them. */
	for (unsigned int i = 1; i < sizeof(names) / sizeof(names[0]) && !kind; i++)
		if (module_available(root, release, names[i]) && !module_blocked(root, names[i]))
			kind = GS_GPU_DRIVER_UNBLOCKED, name = names[i];
	if (!kind)
		return 0;
	if (kind == GS_GPU_DRIVER_UNBLOCKED)
		snprintf(msg, len, "%s is a module of kernel %s and no modprobe.d file blocks it: at the next boot\n"
			 "%sit can take the GPU before NVIDIA's driver does\n", name, release, indent);
	else if (strcmp(name, "nouveau") == 0)
		snprintf(msg, len, "nouveau is loaded, and NVIDIA's installer cannot run while it is\n");
	else
		snprintf(msg, len, "%s is loaded, and it can take the GPU before NVIDIA's driver does\n", name);
	snprintf(msg + strlen(msg), len - strlen(msg),
		 "%sPut `blacklist nouveau`, `options nouveau modeset=0`, `blacklist nova` and `blacklist nova_core` in\n"
		 "%s/etc/modprobe.d/block-nouveau.conf (on Proxmox VE, `pve-nvidia-vgpu-helper setup` writes the blacklist lines),\n"
		 "%srebuild the initramfs (`update-initramfs -u`, or `dracut -f`)%s",
		 indent, indent, indent, kind == GS_GPU_DRIVER_LOADED ? " and reboot the machine" : "");
	return kind;
}

/* ---- the host driver version an input declares, read before anything runs ---- */

/* 1 when s[0..n) is one driver version: digit groups joined by dots, three or more (580.159.01), as the driver step reads them. */
static int version_word(const char *s, size_t n)
{
	unsigned int groups = 1, digits = 0;

	for (size_t i = 0; i < n; i++) {
		if (s[i] >= '0' && s[i] <= '9')
			digits++;
		else if (s[i] == '.' && digits)
			groups++, digits = 0;
		else
			return 0;
	}
	return digits && groups >= 3;
}

/* The first version in line (quotes and backslashes skipped), as the driver step's version reader takes it. 0 with it in ver, else -1. */
static int first_version(const char *line, char *ver, size_t len)
{
	char clean[512];
	size_t n = 0;

	for (const char *s = line; *s && *s != '\n' && n + 1 < sizeof(clean); s++)
		if (*s != '"' && *s != '\\')
			clean[n++] = *s;
	clean[n] = '\0';
	for (size_t i = 0; i < n; i++) {
		size_t k = i;

		if (clean[i] < '0' || clean[i] > '9')
			continue;
		while (k < n && ((clean[k] >= '0' && clean[k] <= '9') || clean[k] == '.'))
			k++;
		while (k > i && clean[k - 1] == '.')
			k--;
		if (version_word(clean + i, k - i) && k - i < len) {
			memcpy(ver, clean + i, k - i);
			ver[k - i] = '\0';
			return 0;
		}
		i = k;
	}
	return -1;
}

/*
 * The version NVIDIA's .run package declares in its self-extractor header, read without running it: the lines up to the first
 * empty line of its first 4 KiB, starting with `#! /bin/sh`, hold `version_string=<version>` and the label
 * `label="NVIDIA Accelerated Graphics Driver for Linux-x86_64 <version>"` (the Makeself 1.6.0-nv9 header of
 * 580.159.01-vgpu-kvm and 620.70.06-grid). The file name is not read. 0 with the version, or -1 with why.
 */
static int package_declared_version(const char *file, char *ver, size_t len, char *why, size_t wlen)
{
	static const char label_head[] = "label=\"NVIDIA Accelerated Graphics Driver for Linux-x86_64 ";
	char head[4097], label[64] = "";
	unsigned int versions = 0;
	ssize_t got;
	int fd = open(file, O_RDONLY | O_CLOEXEC);

	if (fd < 0)
		return snprintf(why, wlen, "%s cannot be read: %s", file, strerror(errno)), -1;
	got = read(fd, head, sizeof(head) - 1);
	close(fd);
	if (got <= 0 || strncmp(head, "#! /bin/sh\n", 11) != 0)
		return snprintf(why, wlen, "%s does not start like NVIDIA's .run package (#! /bin/sh)", file), -1;
	head[got] = '\0';
	for (char *line = head, *nl; (nl = strchr(line, '\n')) && nl != line; line = nl + 1) {
		*nl = '\0';
		if (strncmp(line, "version_string=", 15) == 0) {
			versions++;
			if (!version_word(line + 15, strlen(line + 15)) || strlen(line + 15) >= len)
				return snprintf(why, wlen, "%s declares a malformed version_string: %.64s", file, line + 15), -1;
			gs_copy(ver, len, line + 15);
		} else if (strncmp(line, label_head, sizeof(label_head) - 1) == 0) {
			gs_copy(label, sizeof(label), line + sizeof(label_head) - 1);
			label[strcspn(label, "\"")] = '\0';
		}
	}
	if (versions != 1)
		return snprintf(why, wlen, "%s declares %s version_string in its package header", file, versions ? "more than one" : "no"), -1;
	if (label[0] && strcmp(label, ver) != 0)
		return snprintf(why, wlen, "%s declares version_string %s and the label %s", file, ver, label), -1;
	return 0;
}

/* A version definition line of version.mk or Kbuild, as the driver step's reader matches it. */
static int version_definition(const char *line)
{
	const char *s = line + strspn(line, " \t");

	if (strstr(line, "-DNV_VERSION_STRING="))
		return 1;
	if (strncmp(s, "NVIDIA_VERSION", 14) == 0)
		s += 14;
	else if (strncmp(s, "NVIDIA_NVID_VERSION", 19) == 0)
		s += 19;
	else
		return 0;
	s += strspn(s, " \t");
	if (*s == ':' || *s == '?' || *s == '+')
		s++;
	return *s == '=';
}

/* Counts version among the distinct versions in seen (*n of them; the first two are kept). */
static void seen_add(char seen[2][64], unsigned int *n, const char *version)
{
	for (unsigned int i = 0; i < *n && i < 2; i++)
		if (strcmp(seen[i], version) == 0)
			return;
	if (*n < 2)
		gs_copy(seen[*n], sizeof(seen[0]), version);
	(*n)++;
}

/*
 * The version a source tree declares, read as the driver step reads it: line 2 of the package root's .manifest, NVIDIA_VERSION of
 * version.mk, and the version definitions of the kernel tree's Kbuild (the tree's kernel/ when it has one). Exactly one distinct
 * version, else -1 with why.
 */
static int tree_declared_version(const char *dir, char *ver, size_t len, char *why, size_t wlen)
{
	char p[GS_PATH_MAX], kernel[GS_PATH_MAX], line[512], seen[2][64], found[64];
	unsigned int n = 0;
	struct stat st;
	FILE *f;

	if (stat(dir, &st) || !S_ISDIR(st.st_mode))
		return snprintf(why, wlen, "%s is not a source directory", dir), -1;
	if (gs_pathf(kernel, sizeof(kernel), "%s/kernel", dir) || stat(kernel, &st) || !S_ISDIR(st.st_mode))
		gs_copy(kernel, sizeof(kernel), dir);
	if (!gs_pathf(p, sizeof(p), "%s/.manifest", dir) && gs_exists(p)) {
		unsigned int no = 0;
		int ok = 0;

		if (!(f = fopen(p, "r")))
			return snprintf(why, wlen, "%s cannot be read", p), -1;
		while (fgets(line, sizeof(line), f) && ++no < 2)
			;
		fclose(f);
		if (no == 2) {
			char *s = line + strspn(line, " \t");
			size_t k = strcspn(s, " \t\r\n");

			ok = !s[k + strspn(s + k, " \t\r\n")] && version_word(s, k) && k < sizeof(found);
			if (ok) {
				memcpy(found, s, k);
				found[k] = '\0';
				seen_add(seen, &n, found);
			}
		}
		if (!ok)
			return snprintf(why, wlen, "%s has no valid version on its second line", p), -1;
	}
	for (int which = 0; which < 2; which++) {
		if (gs_pathf(p, sizeof(p), which ? "%s/Kbuild" : "%s/version.mk", which ? kernel : dir) || !gs_exists(p))
			continue;
		if (!(f = fopen(p, "r")))
			return snprintf(why, wlen, "%s cannot be read", p), -1;
		while (fgets(line, sizeof(line), f)) {
			if (!version_definition(line))
				continue;
			if (first_version(line, found, sizeof(found))) {
				fclose(f);
				return snprintf(why, wlen, "%s has a version definition without a version", p), -1;
			}
			seen_add(seen, &n, found);
		}
		fclose(f);
	}
	if (n != 1)
		return snprintf(why, wlen, "%s declares %s version", dir, n ? "more than one" : "no"), -1;
	gs_copy(ver, len, seen[0]);
	return 0;
}

int gs_host_input_version(const char *driver_file, char *ver, size_t len, char *why, size_t wlen)
{
	const char *input = driver_file ? driver_file : gs_nvidia_source_default();
	char reason[GS_PATH_MAX + 128], list[GS_PATH_MAX];
	unsigned int found = driver_file ? 1 : gs_nvidia_source_candidates(list, sizeof(list));
	unsigned long family;
	int declared;

	/* No input named: the one /usr/src/nvidia-<major>.* tree, as the driver step takes it; none or several are refused by name. */
	if (found != 1) {
		ver[0] = '\0';
		if (found)
			snprintf(why, wlen, "more than one /usr/src/nvidia-%d.* source tree is there (%s), so the NVIDIA host driver's version is not known.\n"
				 "Give setup NVIDIA's vGPU software download with --vgpu-bundle PATH.", GS_HOST_MAJOR, list);
		else
			snprintf(why, wlen, "there is no /usr/src/nvidia-%d.* source tree, so the NVIDIA host driver's version is not known.\n"
				 "Give setup NVIDIA's vGPU software download with --vgpu-bundle PATH, so that it installs NVIDIA's vGPU host driver.",
				 GS_HOST_MAJOR);
		return GS_EXIT_REFUSED;
	}
	declared = driver_file ? package_declared_version(input, ver, len, reason, sizeof(reason))
				   : tree_declared_version(input, ver, len, reason, sizeof(reason));

	if (declared) {
		ver[0] = '\0';
		snprintf(why, wlen, "the NVIDIA host driver's version cannot be told before it runs: %s.\n"
			 "Give setup NVIDIA's vGPU software download with --vgpu-bundle PATH.", reason);
		return GS_EXIT_REFUSED;
	}
	family = strtoul(ver, NULL, 10);
	if (family == GS_HOST_MAJOR)
		return GS_EXIT_OK;
	snprintf(why, wlen, "%s declares the host driver %s, of the R%lu family, and this release\n"
		 "builds for the R%d family only. Give a vGPU host driver of that family.",
		 input, ver, family, GS_HOST_MAJOR);
	return GS_EXIT_REFUSED;
}

int gs_host_input_gate(const struct gs_install_opts *o, char *ver, size_t len)
{
	char why[GS_PATH_MAX + 1024];
	int r = gs_host_input_version(o->driver_file, ver, len, why, sizeof(why));

	if (r)
		fprintf(stderr, "geforce-sriov: refused, nothing changed: %s\n", why);
	return r;
}

int gs_nvidia_package_version(const char *name, char *out, size_t len)
{
	const char *base = strrchr(name, '/'), *s;

	for (s = base ? base + 1 : name; *s; s++) {
		const char *p = s + 1;
		unsigned int parts = 0;
		size_t n;

		if (*s != '-')
			continue;
		for (;;) {
			const char *digits = p;

			while (*p >= '0' && *p <= '9')
				p++;
			if (p == digits)
				break;
			parts++;
			if (*p != '.' || !(p[1] >= '0' && p[1] <= '9'))
				break;
			p++;
		}
		if (parts < 2 || !(*p == '-' || *p == '.' || *p == '\0'))
			continue;
		n = (size_t)(p - (s + 1));
		if (n >= len)
			return -1;
		memcpy(out, s + 1, n);
		out[n] = '\0';
		return 0;
	}
	return -1;
}

#define PKG_MARKER ".geforce-sriov-sha256"

static int userspace_installed(const char *root, const char *ver);

/* The version a package that names none is taken to be: a block's version whose userspace is on root, else the first. */
static const char *assumed_version(const char *root)
{
	size_t count;
	const struct gs_confirmed_version *rows = gs_confirmed_versions(&count);

	for (size_t i = 0; i < count; i++)
		if (userspace_installed(root, rows[i].host))
			return rows[i].host;
	return gs_default_host_version();
}

/* NVIDIA's vGPU userspace of version ver below root: libnvidia-vgpu.so.<ver> where the driver step looks for it. */
static int userspace_installed(const char *root, const char *ver)
{
	static const char *const dirs[] = { "/usr/lib/x86_64-linux-gnu", "/usr/lib64", "/usr/lib" };
	char p[GS_PATH_MAX];
	struct stat st;

	for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++)
		if (!gs_pathf(p, sizeof(p), "%s%s/libnvidia-vgpu.so.%s", root, dirs[i], ver) && lstat(p, &st) == 0 &&
		    S_ISREG(st.st_mode))
			return 1;
	return 0;
}

/*
 * nvidia-installer's log (backup.c): the version and the description, then one entry per path, "<type>: <path>" followed by lines of
 * its own. Type 0 is a link it made and 1 a file it installed; the other types are copies it set aside.
 */
int gs_nvidia_installer_lists(const char *log, const char *path)
{
	char *data, *line, *save = NULL;
	size_t len;
	int found = 0;

	if (gs_read_whole(log, &data, &len, 1 << 22))
		return 0;
	for (line = strtok_r(data, "\n", &save); line && !found; line = strtok_r(NULL, "\n", &save))
		found = (line[0] == '0' || line[0] == '1') && line[1] == ':' && line[2] == ' ' && strcmp(line + 3, path) == 0;
	free(data);
	return found;
}

static const char *const lib_dirs[] = { "/usr/lib/x86_64-linux-gnu", "/usr/lib64", "/usr/lib" };

/*
 * argv[0] from root's system directories (live: ""), run with a fixed environment: its exit status,
 * or -1 when it is not there or cannot run. out receives the first len - 1 bytes it printed.
 */
static int root_capture(const char *root, const char *const argv[], char *out, size_t len)
{
	static const char *const dirs[] = { "/usr/sbin", "/usr/bin", "/sbin", "/bin" };
	static char *const envp[] = { "PATH=/usr/sbin:/usr/bin:/sbin:/bin", "LC_ALL=C", NULL };
	char prog[GS_PATH_MAX], rest[512];
	size_t off = 0, i;
	int fd[2], status;
	ssize_t n;
	pid_t pid;

	out[0] = '\0';
	for (i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++)
		if (!gs_pathf(prog, sizeof(prog), "%s%s/%s", root, dirs[i], argv[0]) && access(prog, X_OK) == 0)
			break;
	if (i == sizeof(dirs) / sizeof(dirs[0]) || pipe(fd))
		return -1;
	fflush(NULL);
	pid = fork();
	if (pid < 0) {
		close(fd[0]);
		close(fd[1]);
		return -1;
	}
	if (pid == 0) {
		int null = open("/dev/null", O_WRONLY);

		dup2(fd[1], 1);
		if (null >= 0)
			dup2(null, 2);
		close(fd[0]);
		close(fd[1]);
		execve(prog, (char *const *)argv, envp);
		_exit(127);
	}
	close(fd[1]);
	/* Read to the end, so a long listing never blocks the child; what does not fit is dropped. */
	for (;;) {
		if (off + 1 < len)
			n = read(fd[0], out + off, len - 1 - off);
		else
			n = read(fd[0], rest, sizeof(rest));
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		if (off + 1 < len)
			off += (size_t)n;
	}
	close(fd[0]);
	out[off] = '\0';
	while (waitpid(pid, &status, 0) < 0)
		if (errno != EINTR)
			return -1;
	return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

/*
 * The type of the nvidia module on root for the running kernel, from the license `modinfo -F license nvidia` prints
 * (gs_nv_module_of_license()). GS_NV_MODULE_NONE when there is no module or no way to ask.
 */
static enum gs_nv_module module_type(const char *root)
{
	const char *const modinfo[] = { "modinfo", "-F", "license", "nvidia", NULL };
	char out[256];

	if (root_capture(root, modinfo, out, sizeof(out)) != 0)
		return GS_NV_MODULE_NONE;
	return gs_nv_module_of_license(out);
}

/* Any libnvidia-vgpu.so* in root's library directories. */
static int vgpu_library_present(const char *root)
{
	char p[GS_PATH_MAX];
	struct dirent *de;
	int found = 0;
	DIR *d;

	for (size_t i = 0; !found && i < sizeof(lib_dirs) / sizeof(lib_dirs[0]); i++) {
		if (gs_pathf(p, sizeof(p), "%s%s", root, lib_dirs[i]) || !(d = opendir(p)))
			continue;
		while (!found && (de = readdir(d)))
			found = strncmp(de->d_name, "libnvidia-vgpu.so", strlen("libnvidia-vgpu.so")) == 0;
		closedir(d);
	}
	return found;
}

/* Appends name to the ", "-separated list; *count counts every name, listed or not. */
static void name_add(char *list, size_t len, const char *name, unsigned int *count)
{
	size_t n = strlen(list);

	if (*count < 3)
		snprintf(list + n, len - n, "%s%s", n ? ", " : "", name);
	(*count)++;
}

/*
 * Another NVIDIA driver on root, which NVIDIA's vGPU installer would collide with: the nvidia module
 * answers `modinfo -F version nvidia` while no libnvidia-vgpu.so* exists, or while distribution
 * packages own the driver. GS_EXIT_REFUSED with what was found and the command that removes it.
 */
static int foreign_driver(const char *root)
{
	const char *const modinfo[] = { "modinfo", "-F", "version", "nvidia", NULL };
	const char *const dpkg[] = { "dpkg-query", "-W", "-f=${Package} ${Status}\\n", "nvidia*", NULL };
	const char *const rpm[] = { "rpm", "-qa", "nvidia*", NULL };
	static const char owned[] = " ok installed";
	char ver[64], out[8192], pkgs[256] = "", why[512], *line, *save = NULL;
	const char *remove = NULL;
	unsigned int npkgs = 0;
	int lib;

	if (root_capture(root, modinfo, ver, sizeof(ver)) != 0)
		return 0;
	ver[strcspn(ver, "\n")] = '\0';
	if (!ver[0])
		return 0;
	/* dpkg-query exits 1 when nothing matches; its lines are "<package> <want> ok <state>". */
	if (root_capture(root, dpkg, out, sizeof(out)) >= 0)
		for (line = strtok_r(out, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
			size_t n = strlen(line);
			char *sp = strchr(line, ' ');

			if (!sp || n < sizeof(owned) - 1 || strcmp(line + n - (sizeof(owned) - 1), owned) != 0)
				continue;
			*sp = '\0';
			name_add(pkgs, sizeof(pkgs), line, &npkgs);
			remove = "apt-get remove --purge 'nvidia-*'";
		}
	if (!remove && root_capture(root, rpm, out, sizeof(out)) == 0)
		for (save = NULL, line = strtok_r(out, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
			name_add(pkgs, sizeof(pkgs), line, &npkgs);
			remove = "dnf remove 'nvidia*'";
		}
	lib = vgpu_library_present(root);
	if (lib && !remove)
		return 0;
	why[0] = '\0';
	if (!lib)
		snprintf(why, sizeof(why), "no libnvidia-vgpu.so* is in %s, %s or %s", lib_dirs[0], lib_dirs[1], lib_dirs[2]);
	if (remove) {
		size_t n = strlen(why);
		char more[32] = "";

		if (npkgs > 3)
			snprintf(more, sizeof(more), " and %u more", npkgs - 3);
		snprintf(why + n, sizeof(why) - n, "%sdistribution packages own it (%s%s)", n ? "; " : "", pkgs, more);
	}
	fprintf(stderr, "geforce-sriov: refused, nothing changed: NVIDIA's driver %s is installed (modinfo -F version nvidia)\n"
		"and is not the vGPU host driver: %s. NVIDIA's vGPU installer would overwrite its module and\n"
		"libraries%s.\n"
		"Remove it with `%s`%s, then rerun.\n",
		ver, why, remove ? ", and the package manager would put them back" : "",
		remove ? remove : "nvidia-uninstall",
		remove ? "" : " if NVIDIA's .run installer put it there, or with the package manager that installed it");
	return GS_EXIT_REFUSED;
}

/* When NVIDIA's installer is still needed for the package file, no other NVIDIA driver may be on root. */
int gs_package_conflict(const char *file, const char *root, int accept_license)
{
	char ver[80];
	int have_ver = gs_nvidia_package_version(file, ver, sizeof(ver)) == 0;

	if (userspace_installed(root, have_ver ? ver : assumed_version(root)) && (have_ver || !accept_license))
		return 0;
	return foreign_driver(root);
}

/*
 * A copy of the regular file at path that only root can change: the file is opened once, without
 * following a link, and what that descriptor reads is written to the new file dst. 0 or -errno.
 */
static int private_copy(const char *path, const char *dst)
{
	static char buf[1 << 16];
	struct stat st;
	int in = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC), out, r = 0;
	ssize_t n;

	if (in < 0)
		return -errno;
	if (fstat(in, &st) || !S_ISREG(st.st_mode)) {
		close(in);
		return -EINVAL;
	}
	out = open(dst, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (out < 0) {
		r = -errno;
		close(in);
		return r;
	}
	while (!r && (n = read(in, buf, sizeof(buf))) != 0) {
		if (n < 0) {
			if (errno != EINTR)
				r = -errno;
			continue;
		}
		for (ssize_t off = 0, w; off < n; off += w)
			if ((w = write(out, buf + off, (size_t)(n - off))) < 0) {
				if (errno == EINTR) {
					w = 0;
					continue;
				}
				r = -errno;
				break;
			}
	}
	close(in);
	if (close(out) && !r)
		r = -errno;
	return r;
}

static int package_steps(const char *real, const char *run, const char *sha, const char *base, const struct gs_host *h,
			 int accept_license, int stop_display, const char *const preflight[], char *dir, size_t len, int *changed);

/*
 * The package is a shell script that root runs, so the file that is checked must be the file that
 * is run. It is copied once into a directory only root can enter; the copy is hashed, and only the
 * copy is run. Whoever owns the file or its directory cannot change it in between.
 */
int gs_nvidia_package(const char *file, const char *base, const struct gs_host *h, int accept_license, int stop_display,
		      const char *const preflight[], char *dir, size_t len, int *changed)
{
	char real[PATH_MAX], sha[65], parent[GS_PATH_MAX], scratch[GS_PATH_MAX], copy[GS_PATH_MAX];
	const char *rm_argv[] = { "rm", "-rf", "--", scratch, NULL };
	const char *slash = strrchr(base, '/'), *name;
	struct statvfs vfs;
	struct stat st;
	int r, made;

	*changed = 0;
	if (!realpath(file, real) || stat(real, &st) || !S_ISREG(st.st_mode)) {
		fprintf(stderr, "geforce-sriov: refused, nothing changed: --host-driver %s is not a regular file\n", file);
		return GS_EXIT_REFUSED;
	}
	name = strrchr(real, '/') + 1;
	/* Beside the place of the extraction, on the same file system: a package is hundreds of megabytes. */
	if (!slash || slash == base || gs_pathf(parent, sizeof(parent), "%.*s", (int)(slash - base), base) ||
	    gs_pathf(scratch, sizeof(scratch), "%s/" GS_PACKAGE_COPY_NAME, parent)) {
		fprintf(stderr, "geforce-sriov: %s: not a usable directory for NVIDIA's package\n", base);
		return GS_EXIT_FAIL;
	}
	made = !gs_exists(parent);
	if ((r = gs_mkdir_p(parent, 0755))) {
		fprintf(stderr, "geforce-sriov: cannot create %s: %s\n", parent, strerror(-r));
		return GS_EXIT_FAIL;
	}
	/*
	 * The directory has one name, in a directory only root can write to. A run that was killed leaves
	 * it behind; the next run starts by removing it, and so does uninstall.
	 */
	if (gs_exists(scratch) && gs_run(rm_argv) != 0) {
		fprintf(stderr, "geforce-sriov: cannot remove %s, which an earlier run left behind\n", scratch);
		return GS_EXIT_FAIL;
	}
	/* Room for the copy is checked before anything is written; the extraction needs more, and says so itself. */
	if (statvfs(parent, &vfs) == 0 &&
	    (unsigned long long)vfs.f_bavail * vfs.f_frsize < (unsigned long long)st.st_size) {
		fprintf(stderr, "geforce-sriov: refused, nothing changed: not enough space in %s: %llu MB needed for a copy of\n"
			"%s, %llu MB free. Free some space, then run the same command again.\n", parent,
			((unsigned long long)st.st_size + (1 << 20) - 1) >> 20, real,
			((unsigned long long)vfs.f_bavail * vfs.f_frsize) >> 20);
		if (made)
			rmdir(parent);
		return GS_EXIT_REFUSED;
	}
	if (mkdir(scratch, 0700)) {
		fprintf(stderr, "geforce-sriov: cannot create %s for a copy of %s: %s\n", scratch, real, strerror(errno));
		if (made)
			rmdir(parent);
		return GS_EXIT_FAIL;
	}
	if (gs_pathf(copy, sizeof(copy), "%s/%s", scratch, name))
		r = -ENAMETOOLONG;
	else if (!(r = private_copy(real, copy)))
		r = gs_sha256_file(copy, sha);
	if (r) {
		fprintf(stderr, "geforce-sriov: refused, nothing changed: cannot copy %s to %s: %s\n", real, scratch,
			strerror(-r));
		r = GS_EXIT_REFUSED;
	} else {
		r = package_steps(real, copy, sha, base, h, accept_license, stop_display, preflight, dir, len, changed);
	}
	unlink(copy);
	rmdir(scratch);
	/* A run that wrote nothing leaves no directory behind. */
	if (made)
		rmdir(parent);
	return r;
}

/*
 * NVIDIA's installer must not run beside a graphical session that uses an NVIDIA GPU (gs_desktop_session). Without consent that is
 * refused here, before anything is written, with the command that gives it. With consent (stop_display) and an active display manager
 * unit, the unit is named in unit for the caller to stop; a session that no unit owns (a Wayland compositor or startx run from a
 * console) cannot be stopped from here and is refused either way, with the process named. A desktop on another GPU, and a display
 * manager with no session on an NVIDIA GPU (its greeter has exited, or it runs on an iGPU or a BMC), change nothing: install goes on
 * and stops nothing. 0 to go on, else GS_EXIT_REFUSED.
 */
static int display_gate(const struct gs_host *h, int stop_display, char *unit, size_t len)
{
	char why[GS_PATH_MAX + 64], who[96];
	int active;

	unit[0] = '\0';
	if (!gs_desktop_session(h->sys, h->proc, NULL, who, sizeof(who)))
		return 0;
	gs_display_manager(h, unit, len, &active, why, sizeof(why));
	if (!active) {
		unit[0] = '\0';
		fprintf(stderr, "geforce-sriov: refused, nothing changed: a graphical session on an NVIDIA GPU is running: %s.\n"
			"NVIDIA's installer does not run beside one. No display manager unit owns it, so install cannot stop it.\n"
			"Log out of that session or end that process, then run the same command again.\n", who);
		return GS_EXIT_REFUSED;
	}
	if (stop_display)
		return 0;
	fprintf(stderr, "geforce-sriov: refused, nothing changed: %s is running, and NVIDIA's installer does not run beside a graphical\n"
		"session on an NVIDIA GPU. The graphical session runs as %s.\n", unit, who);
	fprintf(stderr, "Save your work, then run the same command again with --stop-display-manager: install stops %s for NVIDIA's installer and\n"
		"starts it again afterwards. To do it yourself, run `systemctl stop %s`, run the command, then `systemctl start %s`.\n",
		unit, unit, unit);
	unit[0] = '\0';
	return GS_EXIT_REFUSED;
}

/* The last ERROR line of NVIDIA's installer log below root, when the log was written since began: the reason the installer gives. */
static void installer_reason(const char *root, time_t began, char *out, size_t len)
{
	char path[GS_PATH_MAX], line[1024];
	struct stat st;
	FILE *f;

	out[0] = '\0';
	if (gs_pathf(path, sizeof(path), "%s/var/log/nvidia-installer.log", root) || stat(path, &st) || st.st_mtime < began ||
	    !(f = fopen(path, "r")))
		return;
	while (fgets(line, sizeof(line), f))
		if (strncmp(line, "ERROR:", 6) == 0) {
			line[strcspn(line, "\n")] = '\0';
			gs_copy(out, len, line);
		}
	fclose(f);
}

/*
 * NVIDIA's installer writes its DKMS source /usr/src/nvidia-<version> with the modes of its .manifest, which give pahole.sh no
 * execute bit, while NVIDIA's kernel Makefile runs it as a program in the module BTF step. A kernel whose headers build module BTF
 * then fails every DKMS build of the module ("pahole.sh: Permission denied"), and each copy of the tree keeps the mode. The bit is
 * set when the file is there without it; a fixed NVIDIA release leaves nothing to do.
 */
static int source_pahole_mode(const char *root, const char *version)
{
	char p[GS_PATH_MAX];
	struct stat st;

	if (!version || gs_pathf(p, sizeof(p), "%s/usr/src/nvidia-%s/pahole.sh", root, version) || lstat(p, &st) != 0 ||
	    !S_ISREG(st.st_mode) || (st.st_mode & 0111) == 0111)
		return GS_EXIT_OK;
	if (chmod(p, (st.st_mode & 07777) | 0111) != 0) {
		fprintf(stderr, "geforce-sriov: cannot make %s executable: %s. NVIDIA's installer leaves it without its execute bit;\n"
			"a kernel whose headers build module BTF then fails NVIDIA's DKMS build. Run: chmod +x %s\n", p, strerror(errno), p);
		return GS_EXIT_FAIL;
	}
	printf("made %s executable: NVIDIA's installer leaves it without its execute bit, and kernels whose headers build module BTF\n"
	       "run it when they build NVIDIA's module\n", p);
	return GS_EXIT_OK;
}

/* real is the file the user named, for the messages; run is the private copy, with the digest sha. */
static int package_steps(const char *real, const char *run, const char *sha, const char *base, const struct gs_host *h,
			 int accept_license, int stop_display, const char *const preflight[], char *dir, size_t len, int *changed)
{
	char tag[80], ver[80], tmp[GS_PATH_MAX], p[GS_PATH_MAX], line[80];
	const char *want;
	struct stat st;
	int r, have_ver, installed, extracted = 0, mismatch;
	enum gs_nv_module have_module;
	const char *root = h->root ? h->root : "";
	char unit[256] = ""; /* the display manager unit to stop for NVIDIA's installer, "" when none */

	have_ver = gs_nvidia_package_version(real, ver, sizeof(ver)) == 0;
	if (have_ver)
		gs_copy(tag, sizeof(tag), ver);
	else
		snprintf(tag, sizeof(tag), "%.16s", sha);
	if (gs_pathf(dir, len, "%s/%s", base, tag) || gs_pathf(tmp, sizeof(tmp), "%s.partial", dir)) {
		fprintf(stderr, "geforce-sriov: %s/%s: path too long\n", base, tag);
		return GS_EXIT_FAIL;
	}
	printf("\n== NVIDIA's package %s (SHA-256 %s)\n"
	       "What is run below is a copy of that file that only root can change: %s\n", real, sha, run);
	/* The package is a shell script: extracting it runs it as root. NVIDIA's host packages have no recorded digest. */
	printf("Notice: this package is a shell script and is run to extract it, so use only a package you trust.\n");
	/* Before anything is written. */
	if ((r = gs_package_conflict(real, root, accept_license)))
		return r;
	/* The driver step needs the userspace of the version it patches; an unnamed package is taken to be that one. */
	want = have_ver ? ver : assumed_version(root);
	installed = userspace_installed(root, want);
	/*
	 * NVIDIA's installer also runs over an installed userspace when the nvidia module for the running kernel is NVIDIA's open
	 * one: geforce-sriov builds the proprietary module, and that is how a host moves from the open module type to it.
	 */
	have_module = module_type(root);
	mismatch = have_module == GS_NV_MODULE_OPEN;
	/* Its installer must not run beside a graphical session on an NVIDIA GPU: said before the extraction writes anything. */
	if (accept_license && !(installed && !mismatch && have_ver) && (r = display_gate(h, stop_display, unit, sizeof(unit))))
		return r;
	if (gs_exists(dir)) {
		char *have = NULL;
		size_t hlen;
		int same = !gs_pathf(p, sizeof(p), "%s/" PKG_MARKER, dir) && gs_read_whole(p, &have, &hlen, 128) == 0 &&
			   strncmp(have, sha, 64) == 0;

		free(have);
		if (!same) {
			fprintf(stderr, "geforce-sriov: refused, nothing changed: %s holds another extraction; remove it, then rerun\n",
				dir);
			return GS_EXIT_REFUSED;
		}
		printf("reusing %s, extracted from this file earlier\n", dir);
	} else {
		const char *rm_argv[] = { "rm", "-rf", "--", tmp, NULL };
		const char *ex_argv[] = { "sh", run, "--extract-only", "--target", tmp, NULL };

		if ((r = gs_mkdir_p(base, 0755))) {
			fprintf(stderr, "geforce-sriov: cannot create %s: %s\n", base, strerror(-r));
			return GS_EXIT_FAIL;
		}
		if (gs_exists(tmp) && gs_run(rm_argv) != 0) {
			fprintf(stderr, "geforce-sriov: cannot remove the unfinished extraction %s\n", tmp);
			return GS_EXIT_FAIL;
		}
		printf("sh %s --extract-only --target %s\n", run, tmp);
		fflush(stdout);
		r = gs_run(ex_argv);
		if (r != 0) {
			fprintf(stderr, "geforce-sriov: extracting %s failed (exit %d); give NVIDIA's vGPU host .run package\n",
				real, r);
			return GS_EXIT_FAIL;
		}
		if (gs_pathf(p, sizeof(p), "%s/kernel", tmp) || stat(p, &st) || !S_ISDIR(st.st_mode)) {
			fprintf(stderr, "geforce-sriov: refused: %s has no kernel/ directory, so it is not NVIDIA's Linux driver package\n",
				real);
			return GS_EXIT_FAIL; /* the extraction below base was written */
		}
		snprintf(line, sizeof(line), "%s\n", sha);
		if (gs_pathf(p, sizeof(p), "%s/" PKG_MARKER, tmp) ||
		    (r = gs_write_file_atomic(p, line, strlen(line), 0644)) || rename(tmp, dir)) {
			fprintf(stderr, "geforce-sriov: cannot finish the extraction in %s\n", dir);
			return GS_EXIT_FAIL;
		}
		printf("extracted to %s\n", dir);
		extracted = *changed = 1;
	}
	if (installed && !mismatch && (have_ver || !accept_license)) {
		printf("NVIDIA's vGPU userspace %s is already installed; NVIDIA's installer not run\n", want);
		return source_pahole_mode(root, want);
	}
	if (!accept_license) {
		if (installed)
			fprintf(stderr, "geforce-sriov: refused: extracted only. NVIDIA's nvidia module for this kernel is the %s one, and geforce-sriov\n"
				"needs the proprietary one. Run NVIDIA's installer yourself (`sh %s --dkms --skip-module-load --kernel-module-type=proprietary`),\n"
				"or rerun with --accept-nvidia-license to have install run it. Nothing else changed.\n",
				gs_nv_module_name(have_module), real);
		else
			fprintf(stderr, "geforce-sriov: refused: extracted only. Building NVIDIA's module needs NVIDIA's vGPU userspace\n"
				"(nvidia-vgpud, nvidia-vgpu-mgr, libnvidia-vgpu.so and sriov-manage), which is not installed.\n"
				"Run NVIDIA's installer yourself (`sh %s --dkms --skip-module-load --kernel-module-type=proprietary`), or rerun with\n"
				"--accept-nvidia-license to have install run it. Nothing else changed.\n", real);
		return extracted ? GS_EXIT_FAIL : GS_EXIT_REFUSED;
	}
	/* Only a loaded driver refuses here ("" as the release); one that is merely not blocked is a warning of the host check. */
	if (gs_gpu_driver_conflict(root, "", "", p, sizeof(p))) {
		fprintf(stderr, "geforce-sriov: refused: %s, then rerun.\nNothing else changed.\n", p);
		return extracted ? GS_EXIT_FAIL : GS_EXIT_REFUSED;
	}
	/* The patch sites are checked on the extraction before NVIDIA's installer changes the host: a refusal then changes nothing more. */
	if (preflight) {
		const char *argv[16];
		size_t n = 0;

		while (preflight[n] && n < 12) {
			argv[n] = preflight[n];
			n++;
		}
		argv[n++] = "--source";
		argv[n++] = dir;
		argv[n] = NULL;
		fflush(stdout);
		if (gs_run(argv) != 0) {
			fprintf(stderr, "geforce-sriov: NVIDIA's installer was not run, so the host driver is as it was. The package stays extracted in %s.\n"
				"The lines above name the patch site this release cannot find in that package; give another vGPU host package.\n",
				dir);
			return extracted ? GS_EXIT_FAIL : GS_EXIT_REFUSED;
		}
	}
	{
		/* --skip-module-load: nothing may load nvidia before the early unit loads the livepatch.
		 * --kernel-module-type=proprietary: the installer otherwise selects the type from the attached GPUs.
		 * --no-x-check: its check refuses any X server, also one on another GPU; display_gate has refused a session on an NVIDIA one. */
		char reason[1024];
		const char *inst_argv[] = { "sh", run, "--silent", "--dkms", "--skip-module-load", "--kernel-module-type=proprietary", "--no-x-check", NULL };
		const char *stop_argv[] = { "systemctl", "stop", unit, NULL };
		const char *start_argv[] = { "systemctl", "start", unit, NULL };
		time_t began = time(NULL);

		gs_pathf(p, sizeof(p), "%s/LICENSE", dir);
		printf("NVIDIA's license: --accept-nvidia-license accepts the license agreement of this package for you\n"
		       "(%s). NVIDIA's installer runs with --silent and asks nothing.\n"
		       "sh %s --silent --dkms --skip-module-load --kernel-module-type=proprietary --no-x-check\n",
		       gs_exists(p) ? p : "NVIDIA's installer shows it when run without --silent", run);
		if (unit[0]) {
			/* A Ctrl-C or a hangup while the display manager is stopped waits until it is started again. */
			gs_signals_hold();
			printf("systemctl stop %s\n", unit);
			fflush(stdout);
			if ((r = gs_host_run(h, stop_argv, GS_MODULE_DEADLINE_MS))) {
				fprintf(stderr, "geforce-sriov: systemctl stop %s exited with %d; NVIDIA's installer was not run.\n", unit, r);
				gs_signals_release();
				return extracted ? GS_EXIT_FAIL : GS_EXIT_REFUSED;
			}
			if (gs_desktop_session(h->sys, h->proc, NULL, line, sizeof(line))) {
				gs_host_run(h, start_argv, GS_MODULE_DEADLINE_MS);
				fprintf(stderr, "geforce-sriov: a graphical session on an NVIDIA GPU still runs after %s was stopped: %s.\n"
					"NVIDIA's installer does not run beside one. Log out of that session or end that process, then run the same\n"
					"command again. NVIDIA's installer was not run.\n", unit, line);
				gs_signals_release();
				return extracted ? GS_EXIT_FAIL : GS_EXIT_REFUSED;
			}
		}
		fflush(stdout);
		*changed = 1;
		r = gs_run(inst_argv);
		if (unit[0]) {
			printf("systemctl start %s\n", unit);
			if (gs_host_run(h, start_argv, GS_MODULE_DEADLINE_MS))
				fprintf(stderr, "geforce-sriov: systemctl start %s failed; start it yourself to get the display back\n", unit);
			gs_signals_release();
		}
		if (r != 0) {
			fprintf(stderr, "geforce-sriov: NVIDIA's installer exited with %d; see /var/log/nvidia-installer.log.\n", r);
			installer_reason(root, began, reason, sizeof(reason));
			if (reason[0])
				fprintf(stderr, "NVIDIA's installer says: %s\n", reason);
			fprintf(stderr, "geforce-sriov's own files are not installed\n");
			return GS_EXIT_FAIL;
		}
	}
	return source_pahole_mode(root, want);
}

/*
 * --driver-file on a live install: NVIDIA's package extracted (and installed, with the license
 * accepted), then its vGPU daemon units and sriov-manage put in place where systemd and the config
 * do not find them yet. dir receives the extracted root; x->written is set once anything was written.
 */
int gs_nvidia_files(struct ctx *x, const struct gs_install_opts *o, const struct gs_config *cfg, const char *const preflight[], char *dir, size_t len)
{
	static const char *const units[] = { "nvidia-vgpud.service", "nvidia-vgpu-mgr.service" };
	static const char *const unit_dirs[] = { "systemd", "init-scripts/systemd" };
	char src[GS_PATH_MAX], dst[GS_PATH_MAX];
	int changed, copied = 0;
	int r = gs_nvidia_package(o->driver_file, GS_NVIDIA_PKG_DIR, &gs_host_live, o->accept_nvidia_license, o->stop_display_manager,
				  preflight, dir, len, &changed);

	x->written |= changed;
	if (r)
		return r;
	for (size_t u = 0; u < sizeof(units) / sizeof(units[0]); u++) {
		size_t k;

		if (gs_unit_file_present(units[u]))
			continue;
		for (k = 0; k < sizeof(unit_dirs) / sizeof(unit_dirs[0]); k++)
			if (!gs_pathf(src, sizeof(src), "%s/%s/%s", dir, unit_dirs[k], units[u]) && gs_exists(src))
				break;
		if (k == sizeof(unit_dirs) / sizeof(unit_dirs[0])) {
			printf("warning: %s is not installed and not in %s/systemd/; `activate` needs it\n", units[u], dir);
			continue;
		}
		gs_pathf(dst, sizeof(dst), "%s/%s", UNIT_DIR, units[u]);
		if ((r = gs_install_copy(x, src, dst, 0644))) {
			fprintf(stderr, "geforce-sriov: installing %s failed: %s\n", dst, strerror(-r));
			return GS_EXIT_FAIL;
		}
		copied = 1;
	}
	if (copied) {
		const char *reload_argv[] = { "systemctl", "daemon-reload", NULL };

		if (gs_run(reload_argv) != 0) {
			fprintf(stderr, "geforce-sriov: systemctl daemon-reload failed\n");
			return GS_EXIT_FAIL;
		}
	}
	if (!gs_exists(cfg->sriov_manage) && !gs_exists(GS_SRIOV_MANAGE_DEFAULT) &&
	    !gs_pathf(src, sizeof(src), "%s/sriov-manage", dir) && gs_exists(src) &&
	    (r = gs_install_copy(x, src, GS_SRIOV_MANAGE_DEFAULT, 0755))) {
		fprintf(stderr, "geforce-sriov: installing %s failed: %s\n", GS_SRIOV_MANAGE_DEFAULT, strerror(-r));
		return GS_EXIT_FAIL;
	}
	return GS_EXIT_OK;
}

int gs_is_kernel_source(const char *name)
{
	size_t n = strlen(name);

	if (name[0] == '.')
		return 0;
	if (strcmp(name, "Kbuild") == 0 || strcmp(name, "Makefile") == 0 || strcmp(name, "dkms.conf") == 0)
		return 1;
	if (strstr(name, ".mod."))
		return 0;
	return n > 2 && name[n - 2] == '.' && (name[n - 1] == 'c' || name[n - 1] == 'h');
}

#define DRIVER_TAG "geforce-sriov-driver: "
#define DRIVER_LOG_TAIL 40

/* One line of the driver step's output: a refused or failed line's reason into why; filter: its own lines to the screen. */
static void driver_line(const char *line, int filter, char *why, size_t len, enum gs_driver_result *result)
{
	static const char *const tags[] = { DRIVER_TAG "refused: ", DRIVER_TAG "failed: " };
	/* The script's result line. It carries no tag, so it is logged and not shown; its messages are not parsed. */
	static const char key[] = "install_result=";

	if (result && strncmp(line, key, strlen(key)) == 0) {
		const char *v = line + strlen(key);

		*result = strcmp(v, "unchanged") == 0 ? GS_DRIVER_UNCHANGED : GS_DRIVER_CHANGED;
	}

	for (size_t k = 0; k < sizeof(tags) / sizeof(tags[0]); k++)
		if (strncmp(line, tags[k], strlen(tags[k])) == 0)
			snprintf(why, len, "%s", line + strlen(tags[k]));
	if (filter && strncmp(line, DRIVER_TAG, strlen(DRIVER_TAG)) == 0) {
		printf("%s\n", line);
		fflush(stdout);
	}
}

/* The last DRIVER_LOG_TAIL lines of the log open at fd, to standard error. */
static void log_tail(int fd)
{
	char buf[65536];
	off_t size = lseek(fd, 0, SEEK_END);
	unsigned int lines = 0;
	size_t start;
	ssize_t n;

	if (size <= 0)
		return;
	n = pread(fd, buf, sizeof(buf), size > (off_t)sizeof(buf) ? size - (off_t)sizeof(buf) : 0);
	if (n <= 0)
		return;
	/* Back from the end, past its own newline, to the start of the DRIVER_LOG_TAIL-th line. */
	for (start = (size_t)n - (buf[n - 1] == '\n'); start > 0; start--)
		if (buf[start - 1] == '\n' && ++lines == DRIVER_LOG_TAIL)
			break;
	fwrite(buf + start, 1, (size_t)n - start, stderr);
	if (buf[n - 1] != '\n')
		fputc('\n', stderr);
}

/* All of data to fd: 0, or -1 with errno set. */
static int write_all(int fd, const char *data, size_t len)
{
	while (len) {
		ssize_t n = write(fd, data, len);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return -1;
		data += n;
		len -= (size_t)n;
	}
	return 0;
}

int gs_driver_step(const char *const argv[], const char *log, char *why, size_t len, enum gs_driver_result *result)
{
	static char *const envp[] = { "PATH=/usr/sbin:/usr/bin:/sbin:/bin", "LC_ALL=C", NULL };
	char buf[4096], line[4096];
	int fd[2], status, rc, logfd = -1, log_ok = 1;
	size_t fill = 0;
	ssize_t n;
	pid_t pid;

	why[0] = '\0';
	if (result)
		*result = GS_DRIVER_CHANGED;
	if (log && ((logfd = open(log, O_RDWR | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600)) < 0 ||
		    fchmod(logfd, 0600))) {
		fprintf(stderr, "geforce-sriov: cannot write %s: %s\n", log, strerror(errno));
		if (logfd >= 0)
			close(logfd);
		return -1;
	}
	if (pipe(fd)) {
		if (logfd >= 0)
			close(logfd);
		return -1;
	}
	fflush(NULL);
	pid = fork();
	if (pid < 0) {
		close(fd[0]);
		close(fd[1]);
		if (logfd >= 0)
			close(logfd);
		return -1;
	}
	if (pid == 0) {
		/* Without a log, standard output passes through and standard error is read for the reason. */
		if (logfd >= 0)
			dup2(fd[1], 1);
		dup2(fd[1], 2);
		close(fd[0]);
		close(fd[1]);
		/* What the step writes below the state directory is root's, whatever umask this command was run with. */
		umask(022);
		execve(argv[0], (char *const *)argv, envp);
		_exit(127);
	}
	close(fd[1]);
	for (;;) {
		n = read(fd[0], buf, sizeof(buf));
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		if (logfd < 0)
			fwrite(buf, 1, (size_t)n, stderr);
		else if (log_ok && write_all(logfd, buf, (size_t)n)) {
			fprintf(stderr, "geforce-sriov: writing %s failed: %s\n", log, strerror(errno));
			log_ok = 0;
		}
		/* Lines longer than line keep their start, which is all the tags need. */
		for (ssize_t i = 0; i < n; i++) {
			if (buf[i] != '\n') {
				if (fill < sizeof(line) - 1)
					line[fill++] = buf[i];
				continue;
			}
			line[fill] = '\0';
			driver_line(line, logfd >= 0, why, len, result);
			fill = 0;
		}
	}
	close(fd[0]);
	if (fill) {
		line[fill] = '\0';
		driver_line(line, logfd >= 0, why, len, result);
	}
	while (waitpid(pid, &status, 0) < 0)
		if (errno != EINTR) {
			if (logfd >= 0)
				close(logfd);
			return -1;
		}
	rc = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
	/* Nothing is concluded from a step that failed. */
	if (rc && result)
		*result = GS_DRIVER_CHANGED;
	if (rc && logfd >= 0) {
		fprintf(stderr, "Last %d lines of the build log (full log: %s):\n", DRIVER_LOG_TAIL, log);
		log_tail(logfd);
	}
	if (logfd >= 0)
		close(logfd);
	return rc;
}
