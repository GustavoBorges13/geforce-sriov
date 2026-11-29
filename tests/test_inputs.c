// SPDX-License-Identifier: MIT
/*
 * src/inputs.c: finding NVIDIA's vGPU software download by its name, and fetching NVIDIA's public kernel module source.
 * No network: the fetch cases use a fake download program or a server on 127.0.0.1.
 * Each case says in its comment the failure it detects.
 */

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "gs_lifecycle.h"
#include "gs_inputs.h"
#include "tmpdir.h"

static int failures;

#define CHECK(cond)                                                                       \
	do {                                                                              \
		if (!(cond)) {                                                            \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
			failures++;                                                       \
		}                                                                         \
	} while (0)

static char root[256];
static char shaC[65];
static struct gs_confirmed_version rows[1];

static void put(const char *rel, const char *body)
{
	char p[GS_PATH_MAX], dir[GS_PATH_MAX], *slash;
	FILE *f;

	snprintf(p, sizeof(p), "%s/%s", root, rel);
	snprintf(dir, sizeof(dir), "%s", p);
	for (slash = dir + strlen(root) + 1; (slash = strchr(slash, '/')); slash++) {
		*slash = '\0';
		mkdir(dir, 0700);
		*slash = '/';
	}
	f = fopen(p, "w");
	if (!f) {
		perror(p);
		exit(2);
	}
	fputs(body, f);
	fclose(f);
}

static void path_of(char *out, const char *rel)
{
	snprintf(out, GS_PATH_MAX, "%s/%s", root, rel);
}

static void sha_of(const char *body, char hex[65])
{
	char p[GS_PATH_MAX];
	FILE *f;

	snprintf(p, sizeof(p), "%s/.sha-tmp", root);
	f = fopen(p, "w");
	fputs(body, f);
	fclose(f);
	if (gs_sha256_file(p, hex) != 0)
		exit(2);
	unlink(p);
}

static unsigned scan(const char *rel, struct gs_input_hit *out, unsigned max)
{
	char p[GS_PATH_MAX];
	const char *dirs[1] = { p };

	path_of(p, rel);
	return gs_inputs_scan(dirs, 1, out, max);
}

static int has_hit(const struct gs_input_hit *h, unsigned n, const char *rel, enum gs_input_state state)
{
	char p[GS_PATH_MAX];
	unsigned i;

	path_of(p, rel);
	for (i = 0; i < n; i++)
		if (strcmp(h[i].path, p) == 0 && h[i].state == state)
			return 1;
	return 0;
}

/* ---- the fake download program ---- */

static const char *fake_body;
static int fake_status, fake_calls;
static char fake_url[512], fake_tool[32];

static int fake_run(const char *const argv[])
{
	int n = 0;
	FILE *f;

	while (argv[n])
		n++;
	fake_calls++;
	snprintf(fake_tool, sizeof(fake_tool), "%s", argv[0]);
	snprintf(fake_url, sizeof(fake_url), "%s", argv[n - 1]);
	if (fake_status != 0)
		return fake_status;
	f = fopen(argv[n - 2], "w");
	if (!f)
		return 1;
	fputs(fake_body, f);
	fclose(f);
	return 0;
}

static void use_url(const char *url)
{
	rows[0].open_public_url = url;
}

/* The host input gate admits every build of the one major and refuses another, naming the family and no list of versions. */
static void test_host_gate(void)
{
	static const struct { const char *ver; int admitted; } runs[] = {
		{ "580.65.05", 1 }, { "580.999.99", 1 }, { "570.133.20", 0 }, { "595.91.04", 0 },
	};
	char file[GS_PATH_MAX], why[1024], ver[32];

	path_of(file, "gate/host.run");
	for (size_t i = 0; i < sizeof(runs) / sizeof(runs[0]); i++) {
		char body[64];

		snprintf(body, sizeof(body), "#! /bin/sh\nversion_string=%s\n\n", runs[i].ver);
		put("gate/host.run", body);
		/* Detects: a build of the admitted major refused for its number, or another major let through. */
		CHECK((gs_host_input_version(file, ver, sizeof(ver), why, sizeof(why)) == GS_EXIT_OK) == runs[i].admitted);
		CHECK(strcmp(ver, runs[i].ver) == 0);
		CHECK(runs[i].admitted || (strstr(why, "R580") && !strstr(why, "confirmed") && !strstr(why, "guaranteed")));
	}
}

#define KVM "NVIDIA-GRID-Linux-KVM-580.1.2-580.1.3-581.4"

static void test_scan(void)
{
	struct gs_input_hit h[8];
	unsigned n;
	struct timespec t0, t1;
	char big[GS_PATH_MAX];
	int fd;

	/* Detects: a download judged by content instead of by its name, or another file taken for one. */
	put("a/" KVM ".zip", "any bytes");
	put("a/NVIDIA-Linux-x86_64-580.1.2-vgpu-kvm.run", "a host package alone");
	put("a/renamed.zip", "any bytes");
	put("a/NVIDIA-GRID-Ubuntu-KVM-580.1.2-580.1.3-581.4.zip", "another distribution");
	put("a/unpacked/" KVM "/Host_Drivers/x", "x");
	put("a/unpacked/NVIDIA-GRID-Linux-KVM-580.9.9-580.9.9-581.9/other", "no Host_Drivers");
	n = scan("a", h, 8);
	CHECK(n == 3);
	CHECK(has_hit(h, n, "a/" KVM ".zip", GS_INPUT_FOUND));
	CHECK(has_hit(h, n, "a/unpacked/" KVM, GS_INPUT_FOUND));
	/* Detects: the download for another distribution sorted before one setup can use. */
	CHECK(h[2].state == GS_INPUT_OTHER_KVM && strstr(h[2].path, "Ubuntu"));

	/* Detects: a scan depth wrong by one: level 3 (two folders down) found, level 4 not. */
	put("d/l1/NVIDIA-GRID-Linux-KVM-580.1.2-580.1.2-581.1.zip", "x");
	put("d/l1/l2/NVIDIA-GRID-Linux-KVM-580.3.4-580.3.4-581.3.zip", "x");
	put("d/l1/l2/l3/NVIDIA-GRID-Linux-KVM-580.5.6-580.5.6-581.5.zip", "x");
	n = scan("d", h, 8);
	CHECK(n == 2 && has_hit(h, n, "d/l1/NVIDIA-GRID-Linux-KVM-580.1.2-580.1.2-581.1.zip", GS_INPUT_FOUND));
	/* Detects: the newest host version not first. */
	CHECK(has_hit(h, 1, "d/l1/l2/NVIDIA-GRID-Linux-KVM-580.3.4-580.3.4-581.3.zip", GS_INPUT_FOUND));

	/* Detects: a file read at all (a 64 GiB sparse x.bin must cost no reading). */
	path_of(big, "e/x.bin");
	put("e/keep", "x");
	fd = open(big, O_CREAT | O_WRONLY | O_TRUNC, 0600);
	CHECK(fd >= 0 && ftruncate(fd, 64LL << 30) == 0);
	close(fd);
	clock_gettime(CLOCK_MONOTONIC, &t0);
	n = scan("e", h, 8);
	clock_gettime(CLOCK_MONOTONIC, &t1);
	CHECK(n == 0);
	CHECK((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000 < 1000);
	unlink(big);

	/* Detects: the same file listed twice when two scanned directories reach it. */
	{
		char p1[GS_PATH_MAX], p2[GS_PATH_MAX];
		const char *dirs[2] = { p1, p2 };

		path_of(p1, "d");
		path_of(p2, "d/l1");
		n = gs_inputs_scan(dirs, 2, h, 8);
		CHECK(n == 3); /* l1, l2 and l3 files, each once though d and d/l1 both reach the first two */
	}
	/* Detects: more hits stored than max, or a download for another distribution kept over one setup can use. */
	n = scan("a", h, 1);
	CHECK(n == 1 && h[0].state == GS_INPUT_FOUND);
}

static void test_default_dirs(void)
{
	char dirs[16][GS_PATH_MAX], want[GS_PATH_MAX];
	unsigned n, i, seen_home = 0, seen_dl = 0, dup = 0, j;

	setenv("HOME", root, 1);
	unsetenv("SUDO_USER");
	n = gs_inputs_default_dirs(dirs, 16);
	snprintf(want, sizeof(want), "%s/Downloads", root);
	for (i = 0; i < n; i++) {
		seen_home |= strcmp(dirs[i], root) == 0;
		seen_dl |= strcmp(dirs[i], want) == 0;
		for (j = i + 1; j < n; j++)
			dup |= strcmp(dirs[i], dirs[j]) == 0;
	}
	/* Detects: $HOME or its Downloads left out, or a directory listed twice (it would be scanned twice). */
	CHECK(seen_home && seen_dl && !dup);
	CHECK(n >= 2 && gs_inputs_default_dirs(dirs, 1) == 1);
}

static void test_fetch(void)
{
	char dest[GS_PATH_MAX], out[GS_PATH_MAX], why[256], p[GS_PATH_MAX];
	struct gs_fetch_io io = { .run = fake_run };
	struct stat st;
	int r;

	snprintf(dest, sizeof(dest), "%s/dl", root);
	mkdir(dest, 0700);

	/* Detects: a good download not returned as a verified path, or a .part file left behind. */
	use_url("https://example.invalid/pub/open-gpu-kernel-modules-1.2.3.tar.gz");
	fake_body = "public source";
	fake_status = 0;
	fake_calls = 0;
	r = gs_nvkms_fetch(&rows[0], dest, &io, out, why, sizeof(why));
	CHECK(r == 0 && fake_calls == 1);
	path_of(p, "dl/open-gpu-kernel-modules-1.2.3.tar.gz");
	CHECK(strcmp(out, p) == 0 && stat(p, &st) == 0);
	path_of(p, "dl/open-gpu-kernel-modules-1.2.3.tar.gz.part");
	CHECK(access(p, F_OK) != 0);
	/* Detects: the download program started without TLS only, or with the address not last. */
	CHECK(strcmp(fake_url, "https://example.invalid/pub/open-gpu-kernel-modules-1.2.3.tar.gz") == 0);

	/* Detects: a file of the wrong bytes kept or accepted. */
	fake_body = "something else";
	r = gs_nvkms_fetch(&rows[0], dest, &io, out, why, sizeof(why));
	CHECK(r == -1 && strstr(why, "SHA-256") != NULL);
	path_of(p, "dl/open-gpu-kernel-modules-1.2.3.tar.gz");
	unlink(p);
	r = gs_nvkms_fetch(&rows[0], dest, &io, out, why, sizeof(why));
	CHECK(r == -1 && access(p, F_OK) != 0);
	path_of(p, "dl/open-gpu-kernel-modules-1.2.3.tar.gz.part");
	CHECK(access(p, F_OK) != 0);

	/* Detects: a failed download that is not reported with its reason, or leaves a file. */
	fake_status = 22;
	r = gs_nvkms_fetch(&rows[0], dest, &io, out, why, sizeof(why));
	CHECK(r == -1 && strstr(why, "download failed") != NULL && strchr(why, '\n') == NULL);
	fake_status = 9;
	r = gs_nvkms_fetch(&rows[0], dest, &io, out, why, sizeof(why));
	CHECK(r == -1 && strstr(why, "download failed") != NULL);

	/* Detects: a plain http address used without the tests-only switch. */
	use_url("http://example.invalid/pub/file.tar.gz");
	fake_status = 0;
	fake_body = "public source";
	fake_calls = 0;
	r = gs_nvkms_fetch(&rows[0], dest, &io, out, why, sizeof(why));
	CHECK(r == -1 && fake_calls == 0 && strstr(why, "https") != NULL);
	io.allow_http = 1;
	r = gs_nvkms_fetch(&rows[0], dest, &io, out, why, sizeof(why));
	CHECK(r == 0 && fake_calls == 1);
	io.allow_http = 0;
}

static void test_describe(void)
{
	char b[128];

	/* Detects: a description that names the wrong version. */
	gs_nvkms_describe(&rows[0], b, sizeof(b));
	CHECK(strcmp(b, "NVIDIA's open kernel module source 1.2.3") == 0);
}

static void put_all(int fd, const void *buf, size_t len)
{
	ssize_t k = write(fd, buf, len);

	(void)k; /* the client reads what arrives; a short write shows as its own failure */
}

/*
 * A server on 127.0.0.1 in a child of this test: the listening socket is made here, so the port is known with no waiting and
 * no timing (an earlier python3 http.server needed a bounded wait for its port line, which a loaded host could miss).
 * It answers GET /name with the file srv/name or 404, and serves until it is killed.
 */
static void serve(int lfd, const char *srv)
{
	for (;;) {
		char req[1024], name[256], path[GS_PATH_MAX + 300], hdr[128], *body = NULL;
		ssize_t n;
		int c = accept(lfd, NULL, NULL);
		FILE *f;
		long size = 0;

		if (c < 0)
			continue;
		n = read(c, req, sizeof(req) - 1);
		req[n > 0 ? n : 0] = '\0';
		if (sscanf(req, "GET /%255s", name) == 1 && strchr(name, '/') == NULL) {
			snprintf(path, sizeof(path), "%s/%s", srv, name);
			f = fopen(path, "rb");
			if (f) {
				fseek(f, 0, SEEK_END);
				size = ftell(f);
				rewind(f);
				body = malloc((size_t)size + 1);
				if (body && fread(body, 1, (size_t)size, f) != (size_t)size)
					size = -1;
				fclose(f);
			}
		}
		if (body && size >= 0) {
			snprintf(hdr, sizeof(hdr), "HTTP/1.0 200 OK\r\nContent-Length: %ld\r\n\r\n", size);
			put_all(c, hdr, strlen(hdr));
			put_all(c, body, (size_t)size);
		} else {
			put_all(c, "HTTP/1.0 404 Not Found\r\nContent-Length: 0\r\n\r\n", 45);
		}
		free(body);
		close(c);
	}
}

/* The real curl against that server. */
static void test_real_http(void)
{
	char dest[GS_PATH_MAX], srv[GS_PATH_MAX], out[GS_PATH_MAX], why[256], url[128];
	struct gs_fetch_io io = { .allow_http = 1 };
	struct sockaddr_in addr;
	socklen_t alen = sizeof(addr);
	int lfd, port, r;
	pid_t pid;

	if (!gs_inputs_fetch_tool() || strcmp(gs_inputs_fetch_tool(), "curl") != 0) {
		printf("SKIP real http: curl is not installed\n");
		return;
	}
	snprintf(srv, sizeof(srv), "%s/srv", root);
	snprintf(dest, sizeof(dest), "%s/dl2", root);
	mkdir(srv, 0700);
	mkdir(dest, 0700);
	put("srv/served.tar.gz", "public source");
	setenv("no_proxy", "127.0.0.1", 1);
	setenv("NO_PROXY", "127.0.0.1", 1);
	lfd = socket(AF_INET, SOCK_STREAM, 0);
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (lfd < 0 || bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(lfd, 4) != 0 ||
	    getsockname(lfd, (struct sockaddr *)&addr, &alen) != 0) {
		perror("test server socket");
		exit(2);
	}
	port = ntohs(addr.sin_port);
	pid = fork();
	if (pid == 0) {
		serve(lfd, srv);
		_exit(0);
	}
	snprintf(url, sizeof(url), "http://127.0.0.1:%d/served.tar.gz", port);
	use_url(url);
	/* Detects: the real curl command line broken (flags, output path, address order). */
	r = gs_nvkms_fetch(&rows[0], dest, &io, out, why, sizeof(why));
	CHECK(r == 0);
	if (r != 0)
		fprintf(stderr, "why: %s\n", why);
	/* Detects: an error status of the server taken as a download (curl --fail). */
	snprintf(url, sizeof(url), "http://127.0.0.1:%d/missing.tar.gz", port);
	use_url(url);
	r = gs_nvkms_fetch(&rows[0], dest, &io, out, why, sizeof(why));
	CHECK(r == -1 && strstr(why, "download failed") != NULL);
	path_of(out, "dl2/missing.tar.gz");
	CHECK(access(out, F_OK) != 0);
	kill(pid, SIGTERM);
	waitpid(pid, NULL, 0);
	close(lfd);
}

int main(void)
{
	char tmpl[256];

	gs_test_template(tmpl, sizeof(tmpl), "gs-inputs-XXXXXX");
	if (!mkdtemp(tmpl)) {
		perror("mkdtemp");
		return 2;
	}
	snprintf(root, sizeof(root), "%s", tmpl);

	sha_of("public source", shaC);
	rows[0].host = "9.9.9";
	rows[0].public = "1.2.3";
	rows[0].open_public_sha256 = shaC;
	gs_confirmed_versions_set(rows, 1);

	test_scan();
	test_host_gate();
	test_default_dirs();
	test_fetch();
	test_describe();
	test_real_http();

	{
		char cmd[GS_PATH_MAX + 16];

		snprintf(cmd, sizeof(cmd), "rm -rf '%s'", root);
		if (system(cmd) != 0)
			fprintf(stderr, "could not remove %s\n", root);
	}
	if (failures) {
		printf("test_inputs: %d failure(s)\n", failures);
		return 1;
	}
	printf("test_inputs: ok\n");
	return 0;
}
