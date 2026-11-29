// SPDX-License-Identifier: MIT
/* NVIDIA's vGPU software download for Linux KVM (include/gs_bundle.h). */
#include "gs_bundle.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "gs_internal.h"

#define RUN_PREFIX "NVIDIA-Linux-x86_64-"
#define HOST_DIR "Host_Drivers/"
#define GUEST_DIR "Guest_Drivers/"
/* The central directory of NVIDIA's download is a few kilobytes; a larger one is not that download. */
#define CD_MAX (4u << 20)

static void say(char *why, size_t wl, const char *fmt, ...) __attribute__((format(printf, 3, 4)));

static void say(char *why, size_t wl, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(why, wl, fmt, ap);
	va_end(ap);
}

/* ---- names ---------------------------------------------------------------------------------------------------------------------------- */

/* The length of the version at the start of s: digits and dots, starting and ending with a digit. 0 when none. */
static size_t version_len(const char *s)
{
	size_t n = 0, good = 0;

	if (!isdigit((unsigned char)s[0]))
		return 0;
	while (isdigit((unsigned char)s[n]) || s[n] == '.') {
		n++;
		if (isdigit((unsigned char)s[n - 1]))
			good = n;
	}
	return good;
}

static int take_version(const char *s, size_t n, char *ver, size_t len)
{
	if (!n || n >= len)
		return 0;
	memcpy(ver, s, n);
	ver[n] = '\0';
	return 1;
}

enum gs_bundle_kind gs_bundle_name(const char *base, int is_dir, char ver[GS_BUNDLE_PARTS][GS_BUNDLE_VER_MAX])
{
	static const char *const other[] = { "NVIDIA-GRID-Ubuntu-KVM-", "NVIDIA-GRID-RHEL-KVM-" };
	size_t len = strlen(base), end = is_dir ? len : len - 4;
	const char *s;

	if (!is_dir && (len < 4 || strcmp(base + len - 4, ".zip") != 0))
		return GS_BUNDLE_NOT;
	for (size_t i = 0; i < sizeof(other) / sizeof(other[0]); i++)
		if (!strncmp(base, other[i], strlen(other[i])) && isdigit((unsigned char)base[strlen(other[i])]))
			return GS_BUNDLE_OTHER_KVM;
	if (strncmp(base, GS_BUNDLE_PREFIX, sizeof(GS_BUNDLE_PREFIX) - 1) != 0)
		return GS_BUNDLE_NOT;
	s = base + sizeof(GS_BUNDLE_PREFIX) - 1;
	for (int p = 0; p < GS_BUNDLE_PARTS; p++) {
		size_t n = version_len(s);
		char scratch[GS_BUNDLE_VER_MAX];

		if (!take_version(s, n, ver ? ver[p] : scratch, GS_BUNDLE_VER_MAX))
			return GS_BUNDLE_NOT;
		s += n;
		if (p < GS_BUNDLE_PARTS - 1 && *s++ != '-')
			return GS_BUNDLE_NOT;
	}
	return (size_t)(s - base) == end ? GS_BUNDLE_LINUX_KVM : GS_BUNDLE_NOT;
}

int gs_grid_run_name(const char *name, char *ver, size_t len)
{
	size_t n;

	if (strncmp(name, RUN_PREFIX, sizeof(RUN_PREFIX) - 1) != 0)
		return 0;
	name += sizeof(RUN_PREFIX) - 1;
	n = version_len(name);
	return n && strcmp(name + n, "-grid.run") == 0 && take_version(name, n, ver, len);
}

int gs_windows_driver_name(const char *name, char *ver, size_t len)
{
	static const char end[] = "_64bit_international.exe";
	size_t n = version_len(name), l = strlen(name);

	return n && strncmp(name + n, "_grid_win", 9) == 0 && l > n + 9 + sizeof(end) - 1 && strcmp(name + l - (sizeof(end) - 1), end) == 0 &&
	       !strchr(name, '/') && take_version(name, n, ver, len);
}

static int host_run_name(const char *name, char *ver, size_t len)
{
	size_t n;

	if (strncmp(name, RUN_PREFIX, sizeof(RUN_PREFIX) - 1) != 0)
		return 0;
	name += sizeof(RUN_PREFIX) - 1;
	n = version_len(name);
	return n && strcmp(name + n, "-vgpu-kvm.run") == 0 && take_version(name, n, ver, len);
}

int gs_windows_version_ok(const char *ver)
{
	unsigned long major = strtoul(ver, NULL, 10);

	return major >= GS_HOST_MAJOR && major <= GS_HOST_MAJOR + 2;
}

const char *gs_bundle_part_name(enum gs_bundle_part p)
{
	static const char *const names[GS_BUNDLE_PARTS] = { "the vGPU host driver", "the Linux guest driver", "the Windows guest driver" };

	return names[p];
}

const char *gs_bundle_file_name(const struct gs_bundle *b, enum gs_bundle_part p)
{
	const char *slash = strrchr(b->m[p].name, '/');

	return slash ? slash + 1 : b->m[p].name;
}

/* Which part a member name is, by its exact place and name; -1 for every other member. ver gets the version its name states. */
static int classify(const char *name, char *ver, size_t len)
{
	if (!strncmp(name, HOST_DIR, sizeof(HOST_DIR) - 1))
		return host_run_name(name + sizeof(HOST_DIR) - 1, ver, len) ? GS_BUNDLE_HOST : -1;
	if (strncmp(name, GUEST_DIR, sizeof(GUEST_DIR) - 1) != 0)
		return -1;
	name += sizeof(GUEST_DIR) - 1;
	if (gs_grid_run_name(name, ver, len))
		return GS_BUNDLE_LINUX;
	if (gs_windows_driver_name(name, ver, len))
		return GS_BUNDLE_WINDOWS;
	return -1;
}

/* One member found: it must be the only one of its part and of the version the bundle's name states. */
static int take_member(struct gs_bundle *b, int seen[GS_BUNDLE_PARTS], const char *name, unsigned long long size, unsigned long crc, char *why,
		       size_t wl)
{
	char ver[GS_BUNDLE_VER_MAX];
	int p = classify(name, ver, sizeof(ver));

	if (p < 0)
		return 0;
	if (seen[p]++) {
		say(why, wl, "%s holds more than one file of %s (%s and %s); it is not NVIDIA's download as shipped", b->path,
		    gs_bundle_part_name(p), b->m[p].name, name);
		return -1;
	}
	if (strcmp(ver, b->version[p]) != 0) {
		say(why, wl, "%s holds %s %s, but its name says %s; it is not NVIDIA's download as shipped", b->path, gs_bundle_part_name(p), ver,
		    b->version[p]);
		return -1;
	}
	if (strlen(name) >= sizeof(b->m[p].name)) {
		say(why, wl, "%s: the member name %s is too long", b->path, name);
		return -1;
	}
	strcpy(b->m[p].name, name);
	b->m[p].size = size;
	b->m[p].crc = crc;
	return 0;
}

/* ---- the zip ---------------------------------------------------------------------------------------------------------------------------- */

static unsigned le16(const unsigned char *p)
{
	return (unsigned)p[0] | (unsigned)p[1] << 8;
}

static unsigned long le32(const unsigned char *p)
{
	return (unsigned long)p[0] | (unsigned long)p[1] << 8 | (unsigned long)p[2] << 16 | (unsigned long)p[3] << 24;
}

static unsigned long long le64(const unsigned char *p)
{
	return (unsigned long long)le32(p) | (unsigned long long)le32(p + 4) << 32;
}

static int read_at(int fd, void *buf, size_t len, unsigned long long off)
{
	size_t done = 0;

	while (done < len) {
		ssize_t r = pread(fd, (char *)buf + done, len - done, (off_t)(off + done));

		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			return -1;
		done += (size_t)r;
	}
	return 0;
}

/* Where the central directory is and how large: from the end record, or the Zip64 one it points to. 0, or -1. */
static int find_cd(int fd, unsigned long long fsize, unsigned long long *cd_off, unsigned long long *cd_size, unsigned long long *count)
{
	unsigned char tail[65557], z[56];
	size_t n = fsize < sizeof(tail) ? (size_t)fsize : sizeof(tail);
	unsigned long long base = fsize - n;
	size_t at;

	if (n < 22 || read_at(fd, tail, n, base))
		return -1;
	for (at = n - 22 + 1; at-- > 0;)
		if (le32(tail + at) == 0x06054b50UL)
			break;
	if (at == (size_t)-1)
		return -1;
	*count = le16(tail + at + 10);
	*cd_size = le32(tail + at + 12);
	*cd_off = le32(tail + at + 16);
	if (*count != 0xffffu && *cd_size != 0xffffffffUL && *cd_off != 0xffffffffUL)
		return 0;
	/* Zip64: the locator sits just before the end record and names the Zip64 end record. */
	if (at < 20 || le32(tail + at - 20) != 0x07064b50UL || read_at(fd, z, sizeof(z), le64(tail + at - 20 + 8)) || le32(z) != 0x06064b50UL)
		return -1;
	*count = le64(z + 32);
	*cd_size = le64(z + 40);
	*cd_off = le64(z + 48);
	return 0;
}

static int open_zip(struct gs_bundle *b, int seen[GS_BUNDLE_PARTS], char *why, size_t wl)
{
	unsigned long long cd_off, cd_size, count, i;
	unsigned char *cd = NULL;
	struct stat st;
	size_t at = 0;
	int fd, rc = -1;

	fd = open(b->path, O_RDONLY | O_CLOEXEC);
	if (fd < 0 || fstat(fd, &st)) {
		say(why, wl, "%s cannot be read (%s)", b->path, strerror(errno));
		goto out;
	}
	if (find_cd(fd, (unsigned long long)st.st_size, &cd_off, &cd_size, &count) || cd_size > CD_MAX || cd_off + cd_size > (unsigned long long)st.st_size ||
	    !(cd = malloc(cd_size ? (size_t)cd_size : 1)) || read_at(fd, cd, (size_t)cd_size, cd_off)) {
		say(why, wl, "%s is not a complete zip file (its list of files cannot be read); download it again", b->path);
		goto out;
	}
	for (i = 0; i < count; i++) {
		unsigned long long usize;
		unsigned long crc;
		unsigned flags, nlen, xlen, clen;
		char name[512];

		if (at + 46 > cd_size || le32(cd + at) != 0x02014b50UL)
			break;
		flags = le16(cd + at + 8);
		crc = le32(cd + at + 16);
		usize = le32(cd + at + 24);
		nlen = le16(cd + at + 28);
		xlen = le16(cd + at + 30);
		clen = le16(cd + at + 32);
		if (at + 46 + nlen + xlen + clen > cd_size)
			break;
		/* Zip64 sizes: the extra field 0x0001 holds the uncompressed size first when the 32-bit field is full. */
		if (usize == 0xffffffffULL) {
			const unsigned char *x = cd + at + 46 + nlen, *xe = x + xlen;

			while (x + 4 <= xe && x + 4 + le16(x + 2) <= xe) {
				if (le16(x) == 0x0001 && le16(x + 2) >= 8) {
					usize = le64(x + 4);
					break;
				}
				x += 4 + le16(x + 2);
			}
		}
		if (nlen < sizeof(name)) {
			memcpy(name, cd + at + 46, nlen);
			name[nlen] = '\0';
			if (!memchr(name, '\0', nlen) && classify(name, (char[GS_BUNDLE_VER_MAX]){ 0 }, GS_BUNDLE_VER_MAX) >= 0 && (flags & 1)) {
				say(why, wl, "%s: %s is encrypted; it is not NVIDIA's download as shipped", b->path, name);
				goto out;
			}
			if (!memchr(name, '\0', nlen) && take_member(b, seen, name, usize, crc, why, wl))
				goto out;
		}
		at += 46 + nlen + xlen + clen;
	}
	if (i != count) {
		say(why, wl, "%s is not a complete zip file (its list of files is cut short); download it again", b->path);
		goto out;
	}
	rc = 0;
out:
	free(cd);
	if (fd >= 0)
		close(fd);
	return rc;
}

/* ---- the folder ------------------------------------------------------------------------------------------------------------------------- */

static int open_dir(struct gs_bundle *b, int seen[GS_BUNDLE_PARTS], char *why, size_t wl)
{
	static const char *const subs[] = { HOST_DIR, GUEST_DIR };

	for (size_t k = 0; k < 2; k++) {
		char dp[GS_PATH_MAX], fp[GS_PATH_MAX], name[512];
		struct dirent *de;
		struct stat st;
		DIR *d;

		if (gs_pathf(dp, sizeof(dp), "%s/%s", b->path, subs[k]) || !(d = opendir(dp))) {
			say(why, wl, "%s has no folder %.*s; it is not NVIDIA's download as shipped", b->path, (int)strlen(subs[k]) - 1, subs[k]);
			return -1;
		}
		while ((de = readdir(d))) {
			if (snprintf(name, sizeof(name), "%s%s", subs[k], de->d_name) >= (int)sizeof(name) || classify(name, (char[GS_BUNDLE_VER_MAX]){ 0 }, GS_BUNDLE_VER_MAX) < 0)
				continue;
			if (gs_pathf(fp, sizeof(fp), "%s/%s", b->path, name) || stat(fp, &st) || !S_ISREG(st.st_mode))
				continue;
			if (take_member(b, seen, name, (unsigned long long)st.st_size, 0, why, wl)) {
				closedir(d);
				return -1;
			}
		}
		closedir(d);
	}
	return 0;
}

int gs_bundle_open(const char *path, struct gs_bundle *b, char *why, size_t wl)
{
	const char *base = strrchr(path, '/') ? strrchr(path, '/') + 1 : path;
	int seen[GS_BUNDLE_PARTS] = { 0 };
	struct stat st;

	memset(b, 0, sizeof(*b));
	if (stat(path, &st) || !(S_ISREG(st.st_mode) || S_ISDIR(st.st_mode))) {
		say(why, wl, "%s cannot be read", path);
		return -1;
	}
	b->dir = S_ISDIR(st.st_mode);
	if (gs_pathf(b->path, sizeof(b->path), "%s", path)) {
		say(why, wl, "the path is too long");
		return -1;
	}
	switch (gs_bundle_name(base, b->dir, b->version)) {
	case GS_BUNDLE_OTHER_KVM:
		say(why, wl, "%s is NVIDIA's vGPU software for another Linux distribution; its host driver is a .deb or .rpm package. "
			     "Setup needs the download for Linux KVM, " GS_BUNDLE_PREFIX "<versions>.zip", path);
		return -1;
	case GS_BUNDLE_NOT:
		say(why, wl, "%s is not NVIDIA's vGPU software for Linux KVM: its name is not " GS_BUNDLE_PREFIX "<host>-<Linux guest>-<Windows guest>%s",
		    path, b->dir ? "" : ".zip");
		return -1;
	case GS_BUNDLE_LINUX_KVM:
		break;
	}
	if (strtoul(b->version[GS_BUNDLE_HOST], NULL, 10) != GS_HOST_MAJOR || strtoul(b->version[GS_BUNDLE_LINUX], NULL, 10) != GS_HOST_MAJOR ||
	    !gs_windows_version_ok(b->version[GS_BUNDLE_WINDOWS])) {
		say(why, wl, "%s is NVIDIA's release %s; this version of geforce-sriov works with release %d (host driver %d.x)", path,
		    b->version[GS_BUNDLE_HOST], GS_HOST_MAJOR, GS_HOST_MAJOR);
		return -1;
	}
	if (b->dir ? open_dir(b, seen, why, wl) : open_zip(b, seen, why, wl))
		return -1;
	for (int p = 0; p < GS_BUNDLE_PARTS; p++)
		if (!seen[p]) {
			say(why, wl, "%s does not hold %s %s; it is not NVIDIA's download as shipped", path, gs_bundle_part_name(p), b->version[p]);
			return -1;
		}
	return 0;
}

const char *gs_bundle_known_sha(const struct gs_bundle *b, enum gs_bundle_part p)
{
	size_t count;
	const struct gs_confirmed_version *rows = gs_confirmed_versions(&count);

	for (size_t i = 0; i < count; i++) {
		const struct gs_confirmed_version *r = &rows[i];

		if (p == GS_BUNDLE_HOST && !strcmp(r->host, b->version[p]))
			return r->host_sha256;
		if (p == GS_BUNDLE_LINUX && r->second && !strcmp(r->second, b->version[p]) && r->second_grid)
			return r->second_grid;
		if (p == GS_BUNDLE_WINDOWS && r->windows && !strcmp(r->windows, b->version[p]))
			return r->windows_sha256;
	}
	return NULL;
}

/* ---- unpacking ------------------------------------------------------------------------------------------------------------------------- */

static unsigned long crc32_update(unsigned long crc, const unsigned char *p, size_t n)
{
	static uint32_t table[256];

	if (!table[1])
		for (uint32_t i = 0; i < 256; i++) {
			uint32_t c = i;

			for (int k = 0; k < 8; k++)
				c = c & 1 ? 0xedb88320u ^ (c >> 1) : c >> 1;
			table[i] = c;
		}
	crc ^= 0xffffffffUL;
	while (n--)
		crc = table[(crc ^ *p++) & 0xff] ^ (crc >> 8);
	return crc ^ 0xffffffffUL;
}

static int on_path(const char *prog, char *out, size_t len)
{
	const char *path = getenv("PATH");
	char dir[GS_PATH_MAX];

	if (!path)
		path = "/usr/bin:/bin";
	while (*path) {
		size_t n = strcspn(path, ":");

		if (n && n < sizeof(dir)) {
			memcpy(dir, path, n);
			dir[n] = '\0';
			if (!gs_pathf(out, len, "%s/%s", dir, prog) && access(out, X_OK) == 0)
				return 1;
		}
		path += n + (path[n] == ':');
	}
	return 0;
}

const char *gs_bundle_extractor(void)
{
	char p[GS_PATH_MAX];

	if (on_path("python3", p, sizeof(p)))
		return "python3";
	if (on_path("unzip", p, sizeof(p)))
		return "unzip";
	return NULL;
}

/* Python's zipfile writes the member to standard output and fails on a wrong CRC; -I keeps the user's environment and site files out. */
static const char py_unzip[] =
	"import shutil, sys, zipfile\n"
	"try:\n"
	"    with zipfile.ZipFile(sys.argv[1]) as z, z.open(sys.argv[2]) as f:\n"
	"        shutil.copyfileobj(f, sys.stdout.buffer, 1 << 20)\n"
	"except (OSError, KeyError, zipfile.BadZipFile) as e:\n"
	"    sys.exit('python3: %s' % e)\n";

/* Feed every byte of fd to the hashes and to out (when >= 0). 0, or -1 with the errno of the failed write in *err. */
static int pump(int fd, int out, struct gs_sha256 *s, unsigned long *crc, unsigned long long *size, int *err)
{
	static unsigned char buf[1 << 20];
	ssize_t r;

	for (;;) {
		r = read(fd, buf, sizeof(buf));
		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			break;
		gs_sha256_update(s, buf, (size_t)r);
		*crc = crc32_update(*crc, buf, (size_t)r);
		*size += (unsigned long long)r;
		for (ssize_t off = 0; out >= 0 && off < r;) {
			ssize_t w = write(out, buf + off, (size_t)(r - off));

			if (w < 0 && errno == EINTR)
				continue;
			if (w <= 0) {
				*err = w < 0 ? errno : ENOSPC;
				return -1;
			}
			off += w;
		}
	}
	*err = r < 0 ? errno : 0;
	return r < 0 ? -1 : 0;
}

/* Run the extractor with its standard output into the hashes (and out). 0, or -1 with why. */
static int unzip_member(const struct gs_bundle *b, enum gs_bundle_part p, int out, struct gs_sha256 *s, unsigned long *crc,
			unsigned long long *size, char *why, size_t wl)
{
	const char *tool = gs_bundle_extractor();
	int fds[2], status, err = 0, r;
	pid_t pid;

	if (!tool) {
		say(why, wl, "unpacking %s needs python3 or unzip, and neither is installed. Install one (apt install python3), or unpack "
			     "the zip and give its folder", b->path);
		return -1;
	}
	if (pipe2(fds, O_CLOEXEC)) {
		say(why, wl, "cannot start %s (%s)", tool, strerror(errno));
		return -1;
	}
	pid = fork();
	if (pid < 0) {
		say(why, wl, "cannot start %s (%s)", tool, strerror(errno));
		close(fds[0]);
		close(fds[1]);
		return -1;
	}
	if (pid == 0) {
		int null = open("/dev/null", O_RDONLY);

		dup2(fds[1], STDOUT_FILENO);
		if (null >= 0)
			dup2(null, STDIN_FILENO);
		if (!strcmp(tool, "python3"))
			execlp("python3", "python3", "-I", "-c", py_unzip, b->path, b->m[p].name, (char *)NULL);
		else
			execlp("unzip", "unzip", "-p", "-qq", b->path, b->m[p].name, (char *)NULL);
		_exit(127);
	}
	close(fds[1]);
	r = pump(fds[0], out, s, crc, size, &err);
	close(fds[0]);
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
		;
	if (r) {
		say(why, wl, "writing %s failed (%s)", gs_bundle_file_name(b, p), strerror(err));
		return -1;
	}
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		say(why, wl, "%s could not unpack %s from %s (exit %d); the zip may be damaged, download it again", tool, b->m[p].name, b->path,
		    WIFEXITED(status) ? WEXITSTATUS(status) : -1);
		return -1;
	}
	return 0;
}

int gs_bundle_extract(const struct gs_bundle *b, enum gs_bundle_part p, const char *dir, char *path_out, size_t plen, char sha[65],
		      char *why, size_t wl)
{
	const char *want = gs_bundle_known_sha(b, p);
	char dest[GS_PATH_MAX], part[GS_PATH_MAX];
	struct gs_sha256 s;
	unsigned long crc = 0;
	unsigned long long size = 0;
	int out = -1, err = 0;

	gs_sha256_init(&s);
	if (b->dir) {
		int fd;

		if (gs_pathf(dest, sizeof(dest), "%s/%s", b->path, b->m[p].name) || (fd = open(dest, O_RDONLY | O_CLOEXEC)) < 0) {
			say(why, wl, "%s/%s cannot be read", b->path, b->m[p].name);
			return -1;
		}
		int rr = pump(fd, -1, &s, &crc, &size, &err);

		close(fd);
		if (rr) {
			say(why, wl, "%s cannot be read", dest);
			return -1;
		}
		gs_sha256_final(&s, sha);
	} else {
		if (dir) {
			if (gs_pathf(dest, sizeof(dest), "%s/%s", dir, gs_bundle_file_name(b, p)) || gs_pathf(part, sizeof(part), "%s.part", dest)) {
				say(why, wl, "the folder name is too long");
				return -1;
			}
			unlink(part);
			out = open(part, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
			if (out < 0) {
				say(why, wl, "%s cannot be written (%s)", part, strerror(errno));
				return -1;
			}
		}
		if (unzip_member(b, p, out, &s, &crc, &size, why, wl)) {
			if (out >= 0) {
				close(out);
				unlink(part);
			}
			return -1;
		}
		if (out >= 0 && close(out)) {
			say(why, wl, "%s cannot be written (%s)", part, strerror(errno));
			unlink(part);
			return -1;
		}
		gs_sha256_final(&s, sha);
		if (size != b->m[p].size || crc != b->m[p].crc) {
			say(why, wl, "%s in %s does not match the size and CRC-32 the zip records; the zip is damaged, download it again",
			    gs_bundle_file_name(b, p), b->path);
			if (dir)
				unlink(part);
			return -1;
		}
	}
	if (want && strcmp(sha, want) != 0) {
		say(why, wl, "%s %s in %s has the SHA-256 %s, and NVIDIA's file of that version has %s; download it again from NVIDIA",
		    gs_bundle_part_name(p), b->version[p], b->path, sha, want);
		if (!b->dir && dir)
			unlink(part);
		return -1;
	}
	if (!b->dir && dir && rename(part, dest)) {
		say(why, wl, "%s cannot be written (%s)", dest, strerror(errno));
		unlink(part);
		return -1;
	}
	if (path_out && gs_pathf(path_out, plen, "%s", dir || b->dir ? dest : b->m[p].name)) {
		say(why, wl, "the path is too long");
		return -1;
	}
	return 0;
}

/* ---- install --------------------------------------------------------------------------------------------------------------------------- */

int gs_bundle_fill(struct gs_install_opts *o, const char *dir, char paths[GS_BUNDLE_PARTS][GS_PATH_MAX])
{
	struct gs_bundle b;
	char why[1024], sha[65];
	int want[GS_BUNDLE_PARTS];

	if (gs_bundle_open(o->bundle, &b, why, sizeof(why))) {
		fprintf(stderr, "geforce-sriov: refused, nothing changed: --vgpu-bundle: %s\n", why);
		return GS_EXIT_REFUSED;
	}
	want[GS_BUNDLE_HOST] = !o->skip_driver && !o->driver_file;
	want[GS_BUNDLE_LINUX] = !o->companion_file;
	want[GS_BUNDLE_WINDOWS] = !o->windows_driver;
	printf("NVIDIA vGPU software for Linux KVM: %s (host %s, Linux guest %s, Windows guest %s)\n", b.path, b.version[GS_BUNDLE_HOST],
	       b.version[GS_BUNDLE_LINUX], b.version[GS_BUNDLE_WINDOWS]);
	for (int p = 0; p < GS_BUNDLE_PARTS; p++) {
		if (!want[p])
			continue;
		printf("  %s %s %s\n", b.dir ? "using" : "unpacking", b.m[p].name, b.dir ? "" : "...");
		fflush(stdout);
		if (gs_bundle_extract(&b, p, dir, paths[p], GS_PATH_MAX, sha, why, sizeof(why))) {
			fprintf(stderr, "geforce-sriov: refused, nothing changed: --vgpu-bundle: %s\n", why);
			return GS_EXIT_REFUSED;
		}
	}
	if (want[GS_BUNDLE_HOST])
		o->driver_file = paths[GS_BUNDLE_HOST];
	if (want[GS_BUNDLE_LINUX])
		o->companion_file = paths[GS_BUNDLE_LINUX];
	if (want[GS_BUNDLE_WINDOWS])
		o->windows_driver = paths[GS_BUNDLE_WINDOWS];
	return GS_EXIT_OK;
}

int gs_bundle_list(const char *path)
{
	struct gs_bundle b;
	char why[1024], sha[65];

	if (gs_bundle_open(path, &b, why, sizeof(why))) {
		fprintf(stderr, "geforce-sriov: refused: --vgpu-bundle: %s\n", why);
		return GS_EXIT_REFUSED;
	}
	printf("NVIDIA vGPU software for Linux KVM: %s\n", b.path);
	for (int p = 0; p < GS_BUNDLE_PARTS; p++) {
		const char *known = gs_bundle_known_sha(&b, p);

		fflush(stdout);
		if (gs_bundle_extract(&b, p, NULL, NULL, 0, sha, why, sizeof(why))) {
			fprintf(stderr, "geforce-sriov: refused: --vgpu-bundle: %s\n", why);
			return GS_EXIT_REFUSED;
		}
		printf("  %-24s %-11s %s\n  %-24s %-11s sha256 %s (%s)\n", gs_bundle_part_name(p) + 4, b.version[p], b.m[p].name, "", "", sha,
		       known ? "the recorded SHA-256 of this version" : "no SHA-256 is recorded for this version; not one of the known-to-work versions");
	}
	return GS_EXIT_OK;
}
