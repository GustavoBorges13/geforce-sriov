// SPDX-License-Identifier: MIT
/* Finding NVIDIA's vGPU software download, and fetching NVIDIA's public kernel module source. */
#include "gs_inputs.h"
#include "gs_bundle.h"

#include <stdarg.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/* ---- the directories ---- */

static void add_dir(char dirs[][GS_PATH_MAX], unsigned max, unsigned *n, const char *path)
{
	unsigned i;

	if (!path || path[0] != '/' || strlen(path) >= GS_PATH_MAX || *n >= max)
		return;
	for (i = 0; i < *n; i++)
		if (strcmp(dirs[i], path) == 0)
			return;
	strcpy(dirs[(*n)++], path);
}

static void add_downloads(char dirs[][GS_PATH_MAX], unsigned max, unsigned *n, const char *home)
{
	char p[GS_PATH_MAX];

	if (home && snprintf(p, sizeof(p), "%s/Downloads", home) < (int)sizeof(p))
		add_dir(dirs, max, n, p);
}

unsigned gs_inputs_default_dirs(char dirs[][GS_PATH_MAX], unsigned max)
{
	unsigned n = 0;
	char cwd[GS_PATH_MAX], root_home[GS_PATH_MAX] = "", sudo_home[GS_PATH_MAX] = "";
	const char *home = getenv("HOME"), *sudo_user = getenv("SUDO_USER");
	const struct passwd *pw;

	pw = getpwnam("root");
	if (pw && pw->pw_dir && strlen(pw->pw_dir) < sizeof(root_home))
		strcpy(root_home, pw->pw_dir);
	if (sudo_user && *sudo_user) {
		pw = getpwnam(sudo_user);
		if (pw && pw->pw_dir && strlen(pw->pw_dir) < sizeof(sudo_home))
			strcpy(sudo_home, pw->pw_dir);
	}
	if (getcwd(cwd, sizeof(cwd)))
		add_dir(dirs, max, &n, cwd);
	add_dir(dirs, max, &n, home);
	add_dir(dirs, max, &n, root_home);
	add_dir(dirs, max, &n, sudo_home);
	add_downloads(dirs, max, &n, home);
	add_downloads(dirs, max, &n, root_home);
	add_downloads(dirs, max, &n, sudo_home);
	add_dir(dirs, max, &n, "/root");
	add_dir(dirs, max, &n, "/tmp");
	return n;
}

/* ---- the scan ---- */

#define SCAN_LEVELS 3

struct file_id {
	dev_t dev;
	ino_t ino;
};

struct scan {
	struct gs_input_hit *out;
	unsigned max, n;
	struct file_id *seen;
	size_t nseen, capseen;
};

static int seen_before(struct scan *s, const struct stat *st)
{
	size_t i;

	for (i = 0; i < s->nseen; i++)
		if (s->seen[i].dev == st->st_dev && s->seen[i].ino == st->st_ino)
			return 1;
	if (s->nseen == s->capseen) {
		size_t cap = s->capseen ? s->capseen * 2 : 64;
		struct file_id *p = realloc(s->seen, cap * sizeof(*p));

		if (!p)
			return 0;
		s->seen = p;
		s->capseen = cap;
	}
	s->seen[s->nseen].dev = st->st_dev;
	s->seen[s->nseen].ino = st->st_ino;
	s->nseen++;
	return 0;
}

static void add_hit(struct scan *s, const char *path, enum gs_input_state state)
{
	struct gs_input_hit *h;

	if (s->n == s->max) {
		unsigned i;

		/* Full: a download setup can use takes the place of one for another distribution. */
		if (state != GS_INPUT_FOUND)
			return;
		for (i = s->n; i > 0; i--)
			if (s->out[i - 1].state == GS_INPUT_OTHER_KVM)
				break;
		if (!i)
			return;
		h = &s->out[i - 1];
	} else {
		h = &s->out[s->n++];
	}
	snprintf(h->path, sizeof(h->path), "%s", path);
	h->state = state;
}

static void walk(struct scan *s, const char *dir, unsigned level)
{
	DIR *d = opendir(dir);
	struct dirent *e;

	if (!d)
		return;
	while ((e = readdir(d))) {
		char path[GS_PATH_MAX], sub[GS_PATH_MAX];
		struct stat st;

		if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
			continue;
		if (snprintf(path, sizeof(path), "%s/%s", dir, e->d_name) >= (int)sizeof(path))
			continue;
		if (lstat(path, &st) != 0)
			continue;
		if (S_ISLNK(st.st_mode)) {
			/* A link to a file is a file; a link to a directory is not followed. */
			if (stat(path, &st) != 0 || !S_ISREG(st.st_mode))
				continue;
		}
		if (S_ISDIR(st.st_mode)) {
			/* The unpacked download: the folder of the zip's name, which holds Host_Drivers/. */
			if (gs_bundle_name(e->d_name, 1, NULL) == GS_BUNDLE_LINUX_KVM &&
			    snprintf(sub, sizeof(sub), "%s/Host_Drivers", path) < (int)sizeof(sub)) {
				struct stat hd;

				if (stat(sub, &hd) == 0 && S_ISDIR(hd.st_mode)) {
					if (!seen_before(s, &st))
						add_hit(s, path, GS_INPUT_FOUND);
					continue;
				}
			}
			if (level < SCAN_LEVELS)
				walk(s, path, level + 1);
		} else if (S_ISREG(st.st_mode)) {
			enum gs_bundle_kind k = gs_bundle_name(e->d_name, 0, NULL);

			if (k != GS_BUNDLE_NOT && !seen_before(s, &st))
				add_hit(s, path, k == GS_BUNDLE_LINUX_KVM ? GS_INPUT_FOUND : GS_INPUT_OTHER_KVM);
		}
	}
	closedir(d);
}

/* The host version a bundle's name states, as numbers to compare: 0 when the name is not a bundle's. */
static int bundle_version_cmp(const char *a, const char *b)
{
	char va[GS_BUNDLE_PARTS][GS_BUNDLE_VER_MAX], vb[GS_BUNDLE_PARTS][GS_BUNDLE_VER_MAX];
	const char *ba = strrchr(a, '/') ? strrchr(a, '/') + 1 : a, *bb = strrchr(b, '/') ? strrchr(b, '/') + 1 : b;
	struct stat st;

	if (gs_bundle_name(ba, stat(a, &st) == 0 && S_ISDIR(st.st_mode), va) != GS_BUNDLE_LINUX_KVM ||
	    gs_bundle_name(bb, stat(b, &st) == 0 && S_ISDIR(st.st_mode), vb) != GS_BUNDLE_LINUX_KVM)
		return 0;
	return strverscmp(vb[GS_BUNDLE_HOST], va[GS_BUNDLE_HOST]);
}

static int hit_cmp(const void *a, const void *b)
{
	const struct gs_input_hit *x = a, *y = b;
	int v;

	if (x->state != y->state)
		return x->state < y->state ? -1 : 1;
	if (x->state == GS_INPUT_FOUND && (v = bundle_version_cmp(x->path, y->path)))
		return v;
	return strcmp(x->path, y->path);
}

unsigned gs_inputs_scan(const char *const dirs[], unsigned ndirs, struct gs_input_hit *out, unsigned max)
{
	struct scan s = { .out = out, .max = max };
	unsigned i;

	for (i = 0; i < ndirs && max; i++)
		walk(&s, dirs[i], 1);
	free(s.seen);
	qsort(out, s.n, sizeof(*out), hit_cmp);
	return s.n;
}

/* ---- the fetch ---- */

static int on_path(const char *prog)
{
	const char *path = getenv("PATH");
	char p[GS_PATH_MAX];

	if (!path)
		path = "/usr/local/bin:/usr/bin:/bin";
	while (*path) {
		size_t n = strcspn(path, ":");

		if (n && snprintf(p, sizeof(p), "%.*s/%s", (int)n, path, prog) < (int)sizeof(p) && access(p, X_OK) == 0)
			return 1;
		path += n + (path[n] == ':');
	}
	return 0;
}

const char *gs_inputs_fetch_tool(void)
{
	if (on_path("curl"))
		return "curl";
	if (on_path("wget"))
		return "wget";
	return NULL;
}

static int real_run(const char *const argv[])
{
	int status;
	pid_t pid = fork();

	if (pid < 0)
		return -1;
	if (pid == 0) {
		execvp(argv[0], (char *const *)argv);
		_exit(127);
	}
	while (waitpid(pid, &status, 0) < 0)
		if (errno != EINTR)
			return -1;
	if (WIFEXITED(status))
		return WEXITSTATUS(status);
	return 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
}

static void say(char *why, size_t len, const char *fmt, ...) __attribute__((format(printf, 3, 4)));

static void say(char *why, size_t len, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(why, len, fmt, ap);
	va_end(ap);
}

static const char *curl_reason(int rc)
{
	switch (rc) {
	case 6: return "the server name could not be found";
	case 7: return "the server could not be reached";
	case 22: return "the server answered with an error";
	case 28: return "the connection timed out";
	case 35: case 51: case 58: case 59: case 60: return "the secure connection could not be made";
	default: return NULL;
	}
}

int gs_fetch_url(const char *url, const char *sha, const char *dest_dir, const struct gs_fetch_io *io, char *path_out, char *why,
		 size_t whylen)
{
	const char *tool, *name, *argv[16];
	char part[GS_PATH_MAX], final[GS_PATH_MAX], have[65], real[GS_PATH_MAX];
	int allow_http = io && io->allow_http, rc, n = 0, tty = isatty(2);
	int (*run)(const char *const *) = io && io->run ? io->run : real_run;

	why[0] = '\0';
	if (strncmp(url, "https://", 8) != 0 && !(allow_http && strncmp(url, "http://", 7) == 0)) {
		say(why, whylen, "the download address does not use https");
		return -1;
	}
	tool = gs_inputs_fetch_tool();
	if (!tool && io && io->run)
		tool = "curl";
	if (!tool) {
		say(why, whylen, "no curl or wget is installed");
		return -1;
	}
	name = strrchr(url, '/') + 1;
	if (!*name || strchr(name, '?') || strcmp(name, "..") == 0) {
		say(why, whylen, "the download address does not name a file");
		return -1;
	}
	if (snprintf(final, sizeof(final), "%s/%s", dest_dir, name) >= (int)sizeof(final) ||
	    snprintf(part, sizeof(part), "%s/%s.part", dest_dir, name) >= (int)sizeof(part)) {
		say(why, whylen, "the folder name is too long");
		return -1;
	}
	unlink(part);

	argv[n++] = tool;
	if (strcmp(tool, "curl") == 0) {
		argv[n++] = "--proto";
		argv[n++] = allow_http ? "=http,https" : "=https";
		argv[n++] = "--proto-redir";
		argv[n++] = allow_http ? "=http,https" : "=https";
		if (!allow_http) {
			argv[n++] = "--tlsv1.2";
		}
		argv[n++] = "--fail";
		argv[n++] = "--location";
		argv[n++] = "--connect-timeout";
		argv[n++] = "30";
		argv[n++] = tty ? "--progress-bar" : "--silent";
		argv[n++] = "-o";
	} else {
		if (!allow_http) {
			argv[n++] = "--https-only";
			argv[n++] = "--secure-protocol=TLSv1_2";
		}
		argv[n++] = "--tries=1";
		argv[n++] = "--quiet";
		if (tty)
			argv[n++] = "--show-progress";
		argv[n++] = "-O";
	}
	argv[n++] = part;
	argv[n++] = url;
	argv[n] = NULL;

	rc = run(argv);
	if (rc != 0) {
		const char *r = strcmp(tool, "curl") == 0 ? curl_reason(rc) : NULL;

		unlink(part);
		if (r)
			say(why, whylen, "the download failed (%s)", r);
		else
			say(why, whylen, "the download failed (%s exit status %d)", tool, rc);
		return -1;
	}
	if (gs_sha256_file_resolved(part, have, real) != 0) {
		unlink(part);
		say(why, whylen, "the download left no file");
		return -1;
	}
	if (strcmp(have, sha) != 0) {
		unlink(part);
		say(why, whylen, "the file does not match the recorded SHA-256");
		return -1;
	}
	if (rename(part, final) != 0) {
		unlink(part);
		say(why, whylen, "the file could not be moved into place (%s)", strerror(errno));
		return -1;
	}
	snprintf(path_out, GS_PATH_MAX, "%s", final);
	return 0;
}
int gs_nvkms_fetch(const struct gs_confirmed_version *row, const char *dest_dir, const struct gs_fetch_io *io, char *path_out, char *why,
		   size_t whylen)
{
	why[0] = '\0';
	if (!row->open_public_url || !row->open_public_sha256) {
		say(why, whylen, "no download address is recorded for this version");
		return -1;
	}
	return gs_fetch_url(row->open_public_url, row->open_public_sha256, dest_dir, io, path_out, why, whylen);
}

void gs_nvkms_describe(const struct gs_confirmed_version *row, char *buf, size_t len)
{
	snprintf(buf, len, "NVIDIA's open kernel module source %s", row->public ? row->public : row->host);
}
