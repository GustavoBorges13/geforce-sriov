// SPDX-License-Identifier: MIT
/*
 * src/bundle.c and the guest driver reading of src/guesttools.c: NVIDIA's vGPU software download for Linux KVM, on small zips this
 * test makes with python3 (stored and deflated members) and on the unpacked folder. Nothing of NVIDIA's is read: every member is a
 * line of text under NVIDIA's member names. Each case says in its comment the failure it detects.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "gs_bundle.h"
#include "gs_guesttools.h"
#include "gs_inputs.h"
#include "gs_lifecycle.h"
#include "tmpdir.h"

static int failures;

#define CHECK(cond, ...)                                                                  \
	do {                                                                              \
		if (!(cond)) {                                                            \
			fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond);   \
			fprintf(stderr, __VA_ARGS__);                                     \
			fputc('\n', stderr);                                              \
			failures++;                                                       \
		}                                                                         \
	} while (0)

static char root[256];

#define HOST "Host_Drivers/NVIDIA-Linux-x86_64-580.1.1-vgpu-kvm.run"
#define GRID "Guest_Drivers/NVIDIA-Linux-x86_64-580.1.2-grid.run"
#define WIN "Guest_Drivers/581.10_grid_win10_win11_server2022_dch_64bit_international.exe"
#define NAME "NVIDIA-GRID-Linux-KVM-580.1.1-580.1.2-581.10"

static const char py_zip[] =
	"import sys, zipfile\n"
	"z = zipfile.ZipFile(sys.argv[1], 'w', zipfile.ZIP_STORED if sys.argv[2] == 'stored' else zipfile.ZIP_DEFLATED)\n"
	"for a in sys.argv[3:]:\n"
	"    n, _, t = a.partition('=')\n"
	"    z.writestr(n, t * 200)\n"
	"z.close()\n";

static int run(const char *const argv[])
{
	int status;
	pid_t pid = fork();

	if (pid == 0) {
		execvp(argv[0], (char *const *)argv);
		_exit(127);
	}
	if (pid < 0 || waitpid(pid, &status, 0) < 0)
		return -1;
	return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

/* The directories above path, below root. */
static void parents(const char *path)
{
	char dir[GS_PATH_MAX], *slash;

	snprintf(dir, sizeof(dir), "%s", path);
	for (slash = dir + strlen(root) + 1; (slash = strchr(slash, '/')); slash++) {
		*slash = '\0';
		mkdir(dir, 0700);
		*slash = '/';
	}
}

/* A zip of members "name=text" (each text 200 times), stored or deflated. */
static void mkzip(const char *path, const char *method, const char *const members[])
{
	const char *argv[24] = { "python3", "-c", py_zip, path, method };
	size_t n = 5;

	for (size_t i = 0; members[i]; i++)
		argv[n++] = members[i];
	argv[n] = NULL;
	parents(path);
	if (run(argv) != 0) {
		fprintf(stderr, "cannot make %s\n", path);
		exit(2);
	}
}

static void put(const char *path, const char *text)
{
	FILE *f;

	parents(path);
	f = fopen(path, "w");
	if (!f) {
		perror(path);
		exit(2);
	}
	for (int i = 0; i < 200; i++)
		fputs(text, f);
	fclose(f);
}

/* The SHA-256 of text written 200 times, as the zips and folders hold it. */
static void sha_of(const char *text, char hex[65])
{
	struct gs_sha256 s;

	gs_sha256_init(&s);
	for (int i = 0; i < 200; i++)
		gs_sha256_update(&s, text, strlen(text));
	gs_sha256_final(&s, hex);
}

static void pathf(char *out, const char *rel)
{
	snprintf(out, GS_PATH_MAX, "%s/%s", root, rel);
}

static int exists(const char *rel)
{
	char p[GS_PATH_MAX];

	pathf(p, rel);
	return access(p, F_OK) == 0;
}

static const char *const good[] = { HOST "=host\n", GRID "=grid\n", WIN "=windows\n", "Guest_Drivers/nvidia-linux-grid-580_580.1.2_amd64.deb=deb\n",
				    "580.1.1-580.1.2-581.10-grid-vgpu-user-guide.pdf=pdf\n", NULL };

/* Names: the download for Linux KVM is told from the ones for other distributions and from anything else. Detects: a Ubuntu or RHEL
 * download taken (its host driver is a .deb), a name with two versions or a trailing word taken, a folder of the zip's name refused. */
static void test_names(void)
{
	char v[GS_BUNDLE_PARTS][GS_BUNDLE_VER_MAX];

	CHECK(gs_bundle_name(NAME ".zip", 0, v) == GS_BUNDLE_LINUX_KVM && !strcmp(v[0], "580.1.1") && !strcmp(v[1], "580.1.2") && !strcmp(v[2], "581.10"),
	      "the zip's name gives its three versions");
	CHECK(gs_bundle_name(NAME, 1, v) == GS_BUNDLE_LINUX_KVM, "the unpacked folder of that name");
	CHECK(gs_bundle_name(NAME, 0, v) == GS_BUNDLE_NOT, "a file without .zip");
	CHECK(gs_bundle_name("NVIDIA-GRID-Linux-KVM-580.1.1-580.1.2.zip", 0, v) == GS_BUNDLE_NOT, "two versions");
	CHECK(gs_bundle_name(NAME "-copy.zip", 0, v) == GS_BUNDLE_NOT, "a trailing word");
	CHECK(gs_bundle_name("NVIDIA-GRID-Ubuntu-KVM-580.1.1-580.1.2-581.10.zip", 0, v) == GS_BUNDLE_OTHER_KVM, "the Ubuntu download");
	CHECK(gs_bundle_name("NVIDIA-GRID-RHEL-KVM-580.1.1-580.1.1-581.10.zip", 0, v) == GS_BUNDLE_OTHER_KVM, "the RHEL download");
	CHECK(gs_windows_driver_name("582.53_grid_win10_win11_server2022_server_2025_dch_64bit_international.exe", v[0], sizeof(v[0])) &&
	      !strcmp(v[0], "582.53"), "NVIDIA's Windows driver name");
	CHECK(!gs_windows_driver_name("582.53_win10_win11_64bit_international.exe", v[0], sizeof(v[0])), "a GeForce Windows driver is not the vGPU guest driver");
	CHECK(gs_windows_version_ok("580.88") && gs_windows_version_ok("582.53") && !gs_windows_version_ok("573.48") && !gs_windows_version_ok("583.1"),
	      "the Windows guest drivers of release 580 are 580.x to 582.x");
}

/* One bundle: open, then each part unpacked into out (a zip) and checked. Detects: a member taken by a loose name, a part unpacked with
 * other bytes than the zip holds, a .part file left behind, a folder's file copied instead of used in place. */
static void check_parts(const char *what, const char *bundle, int dir)
{
	static const char *const text[] = { "host\n", "grid\n", "windows\n" };
	struct gs_bundle b;
	char why[1024], out[GS_PATH_MAX], path[GS_PATH_MAX], sha[65], want[65], rel[64];

	CHECK(gs_bundle_open(bundle, &b, why, sizeof(why)) == 0, "%s opens: %s", what, why);
	CHECK(b.dir == dir && !strcmp(b.m[GS_BUNDLE_HOST].name, HOST) && !strcmp(b.m[GS_BUNDLE_LINUX].name, GRID) && !strcmp(b.m[GS_BUNDLE_WINDOWS].name, WIN),
	      "%s: the three parts by their exact names", what);
	snprintf(rel, sizeof(rel), "out-%s", what);
	pathf(out, rel);
	mkdir(out, 0700);
	for (int p = 0; p < GS_BUNDLE_PARTS; p++) {
		sha_of(text[p], want);
		CHECK(gs_bundle_extract(&b, p, out, path, sizeof(path), sha, why, sizeof(why)) == 0, "%s: %s unpacks: %s", what, gs_bundle_part_name(p), why);
		CHECK(!strcmp(sha, want), "%s: %s has the member's SHA-256", what, gs_bundle_part_name(p));
		if (dir) {
			CHECK(!strncmp(path, bundle, strlen(bundle)), "%s: the folder's file is used where it is: %s", what, path);
		} else {
			char again[65];

			CHECK(!strncmp(path, out, strlen(out)) && gs_sha256_file(path, again) == 0 && !strcmp(again, want), "%s: the unpacked file is the member: %s",
			      what, path);
		}
	}
	snprintf(rel, sizeof(rel), "out-%s/%s.part", what, gs_bundle_file_name(&b, GS_BUNDLE_HOST));
	CHECK(!exists(rel), "%s: no .part file is left", what);
}

static void test_forms(void)
{
	char zip[GS_PATH_MAX], dir[GS_PATH_MAX], p[GS_PATH_MAX];

	pathf(zip, "stored/" NAME ".zip");
	mkzip(zip, "stored", good);
	check_parts("stored", zip, 0);
	pathf(zip, "deflate/" NAME ".zip");
	mkzip(zip, "deflate", good);
	check_parts("deflate", zip, 0);
	pathf(dir, "folder/" NAME);
	pathf(p, "folder/" NAME "/" HOST);
	put(p, "host\n");
	pathf(p, "folder/" NAME "/" GRID);
	put(p, "grid\n");
	pathf(p, "folder/" NAME "/" WIN);
	put(p, "windows\n");
	check_parts("folder", dir, 1);
}

/* A bundle that is not NVIDIA's download as shipped is refused with the reason. Detects: a member of another version than the name taken
 * (the host driver and the guest drivers would not match), a missing part passed over, two Windows drivers with one picked at random, the
 * Ubuntu download, a bundle of another release. */
static void test_refusals(void)
{
	static const char *const wrong_version[] = { "Host_Drivers/NVIDIA-Linux-x86_64-580.1.9-vgpu-kvm.run=host\n", GRID "=grid\n", WIN "=w\n", NULL };
	static const char *const missing[] = { HOST "=host\n", GRID "=grid\n", NULL };
	static const char *const two[] = { HOST "=host\n", GRID "=grid\n", WIN "=w\n",
					   "Guest_Drivers/581.10_grid_win10_dch_64bit_international.exe=w2\n", NULL };
	static const struct {
		const char *dir, *name;
		const char *const *members;
		const char *says;
	} cases[] = {
		{ "r1", NAME ".zip", wrong_version, "its name says 580.1.1" },
		{ "r2", NAME ".zip", missing, "does not hold the Windows guest driver 581.10" },
		{ "r3", NAME ".zip", two, "more than one file of the Windows guest driver" },
		{ "r4", "NVIDIA-GRID-Ubuntu-KVM-580.1.1-580.1.2-581.10.zip", good, "another Linux distribution" },
		{ "r5", "NVIDIA-GRID-Linux-KVM-590.1.1-590.1.2-591.10.zip", good, "works with release 580" },
	};
	struct gs_bundle b;
	char zip[GS_PATH_MAX], rel[128], why[1024];

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		snprintf(rel, sizeof(rel), "%s/%s", cases[i].dir, cases[i].name);
		pathf(zip, rel);
		mkzip(zip, "deflate", cases[i].members);
		why[0] = '\0';
		CHECK(gs_bundle_open(zip, &b, why, sizeof(why)) == -1 && strstr(why, cases[i].says), "%s is refused: %s", cases[i].dir, why);
	}
	pathf(zip, "not-a-zip/" NAME ".zip");
	put(zip, "this is not a zip file\n");
	CHECK(gs_bundle_open(zip, &b, why, sizeof(why)) == -1 && strstr(why, "not a complete zip file"), "a damaged zip: %s", why);
}

/* Flip the bytes of a member's text inside a stored zip: the central directory still records the old CRC-32. Detects: a damaged member
 * unpacked and used, a .part or a file left behind after the refusal. */
static void test_crc(void)
{
	struct gs_bundle b;
	char zip[GS_PATH_MAX], out[GS_PATH_MAX], p[GS_PATH_MAX], why[1024], sha[65], buf[1 << 16], *at;
	int fd;
	ssize_t n;

	pathf(zip, "crc/" NAME ".zip");
	strcpy(p, zip);
	*strrchr(p, '/') = '\0';
	mkdir(p, 0700);
	mkzip(zip, "stored", good);
	fd = open(zip, O_RDWR);
	n = fd >= 0 ? read(fd, buf, sizeof(buf)) : -1;
	at = n > 0 ? memmem(buf, (size_t)n, "grid\ngrid\n", 10) : NULL;
	CHECK(at != NULL, "the stored member's text is in the zip");
	if (at) {
		at[0] = 'G';
		(void)!pwrite(fd, buf, (size_t)n, 0);
	}
	if (fd >= 0)
		close(fd);
	pathf(out, "crc/out");
	mkdir(out, 0700);
	CHECK(gs_bundle_open(zip, &b, why, sizeof(why)) == 0, "the damaged zip still lists its files: %s", why);
	CHECK(gs_bundle_extract(&b, GS_BUNDLE_LINUX, out, p, sizeof(p), sha, why, sizeof(why)) == -1, "a member with another CRC-32 is refused");
	CHECK(!exists("crc/out/NVIDIA-Linux-x86_64-580.1.2-grid.run") && !exists("crc/out/NVIDIA-Linux-x86_64-580.1.2-grid.run.part"),
	      "nothing is left after the refusal");
}

/* A version the table records must have the recorded SHA-256; one it does not record is used with the zip's CRC-32 only. Detects: a
 * repacked file with the right name and size taken for NVIDIA's, an unknown 580.x build refused although its zip is intact. */
static void test_known_digest(void)
{
	struct gs_confirmed_version row = { .host = "580.1.1", .host_sha256 = "0000000000000000000000000000000000000000000000000000000000000000",
					    .second = "580.1.2" };
	struct gs_bundle b;
	char zip[GS_PATH_MAX], out[GS_PATH_MAX], p[GS_PATH_MAX], why[1024], sha[65];

	pathf(zip, "deflate/" NAME ".zip");
	pathf(out, "known");
	mkdir(out, 0700);
	gs_confirmed_versions_set(&row, 1);
	CHECK(gs_bundle_open(zip, &b, why, sizeof(why)) == 0, "opens: %s", why);
	CHECK(gs_bundle_known_sha(&b, GS_BUNDLE_HOST) == row.host_sha256 && !gs_bundle_known_sha(&b, GS_BUNDLE_LINUX) &&
	      !gs_bundle_known_sha(&b, GS_BUNDLE_WINDOWS), "the recorded digest is the one of the bundle's host version only");
	CHECK(gs_bundle_extract(&b, GS_BUNDLE_HOST, out, p, sizeof(p), sha, why, sizeof(why)) == -1 && strstr(why, "has the SHA-256") &&
	      strstr(why, row.host_sha256), "a host driver with another digest than the recorded one is refused: %s", why);
	CHECK(!exists("known/NVIDIA-Linux-x86_64-580.1.1-vgpu-kvm.run") && !exists("known/NVIDIA-Linux-x86_64-580.1.1-vgpu-kvm.run.part"),
	      "and is not left behind");
	CHECK(gs_bundle_extract(&b, GS_BUNDLE_LINUX, out, p, sizeof(p), sha, why, sizeof(why)) == 0, "an unrecorded Linux guest driver is taken: %s", why);
	gs_confirmed_versions_set(NULL, 0);
}

/* Without python3 and unzip a zip cannot be unpacked, and that is said; a folder needs neither. Detects: a silent empty file, a refusal
 * of the unpacked folder for want of a tool it does not need. With unzip alone, unzip unpacks. */
static void test_extractor(void)
{
	char empty[GS_PATH_MAX], only[GS_PATH_MAX], link_to[GS_PATH_MAX], zip[GS_PATH_MAX], dir[GS_PATH_MAX], out[GS_PATH_MAX], p[GS_PATH_MAX];
	char why[1024], sha[65], want[65], *saved = getenv("PATH") ? strdup(getenv("PATH")) : NULL;
	struct gs_bundle bz, bd;
	static const char *const tool_dirs[] = { "/usr/bin", "/bin", "/usr/local/bin" };

	pathf(empty, "no-tools");
	mkdir(empty, 0700);
	pathf(zip, "deflate/" NAME ".zip");
	pathf(dir, "folder/" NAME);
	pathf(out, "tool-out");
	mkdir(out, 0700);
	CHECK(gs_bundle_open(zip, &bz, why, sizeof(why)) == 0 && gs_bundle_open(dir, &bd, why, sizeof(why)) == 0, "both open: %s", why);
	setenv("PATH", empty, 1);
	CHECK(gs_bundle_extractor() == NULL, "no extractor on an empty PATH");
	CHECK(gs_bundle_extract(&bz, GS_BUNDLE_HOST, out, p, sizeof(p), sha, why, sizeof(why)) == -1 && strstr(why, "needs python3 or unzip"),
	      "a zip without an extractor is refused with what to install: %s", why);
	CHECK(gs_bundle_extract(&bd, GS_BUNDLE_HOST, out, p, sizeof(p), sha, why, sizeof(why)) == 0, "the folder needs no extractor: %s", why);
	/* unzip alone, when this host has it. */
	pathf(only, "unzip-only");
	mkdir(only, 0700);
	for (size_t i = 0; i < sizeof(tool_dirs) / sizeof(tool_dirs[0]); i++) {
		snprintf(link_to, sizeof(link_to), "%s/unzip", tool_dirs[i]);
		if (access(link_to, X_OK) == 0) {
			pathf(p, "unzip-only/unzip");
			(void)!symlink(link_to, p);
			setenv("PATH", only, 1);
			sha_of("windows\n", want);
			CHECK(gs_bundle_extractor() && !strcmp(gs_bundle_extractor(), "unzip"), "unzip is the extractor without python3");
			CHECK(gs_bundle_extract(&bz, GS_BUNDLE_WINDOWS, out, p, sizeof(p), sha, why, sizeof(why)) == 0 && !strcmp(sha, want),
			      "unzip unpacks the member: %s", why);
			break;
		}
	}
	if (saved) {
		setenv("PATH", saved, 1);
		free(saved);
	}
}

/* The scan finds the zip and the unpacked folder by name, newest host version first, and reports another distribution's download.
 * Detects: an older download preferred over a newer one, the Ubuntu download offered as usable, a folder without Host_Drivers/ taken. */
static void test_scan(void)
{
	char d[GS_PATH_MAX], p[GS_PATH_MAX];
	const char *dirs[1] = { d };
	struct gs_input_hit hit[8];
	unsigned n;

	pathf(d, "scan");
	pathf(p, "scan/a/NVIDIA-GRID-Linux-KVM-580.1.1-580.1.2-581.10.zip");
	put(p, "old");
	pathf(p, "scan/b/NVIDIA-GRID-Linux-KVM-580.10.1-580.10.2-581.20.zip");
	put(p, "new");
	pathf(p, "scan/c/NVIDIA-GRID-Ubuntu-KVM-580.1.1-580.1.2-581.10.zip");
	put(p, "ubuntu");
	pathf(p, "scan/NVIDIA-GRID-Linux-KVM-580.5.1-580.5.2-581.15/Host_Drivers/x");
	put(p, "x");
	pathf(p, "scan/NVIDIA-GRID-Linux-KVM-580.6.1-580.6.2-581.16/Guest_Drivers/x");
	put(p, "no host folder");
	n = gs_inputs_scan(dirs, 1, hit, 8);
	CHECK(n == 4, "three downloads and the Ubuntu one: %u", n);
	CHECK(n >= 4 && strstr(hit[0].path, "580.10.1") && strstr(hit[1].path, "580.5.1") && strstr(hit[2].path, "580.1.1") && hit[0].state == GS_INPUT_FOUND &&
	      hit[2].state == GS_INPUT_FOUND && hit[3].state == GS_INPUT_OTHER_KVM && strstr(hit[3].path, "Ubuntu"),
	      "newest host version first, the folder among them, the other distribution last: %s %s %s %s", n > 0 ? hit[0].path : "",
	      n > 1 ? hit[1].path : "", n > 2 ? hit[2].path : "", n > 3 ? hit[3].path : "");
}

/* install --vgpu-bundle: a part the options name already is not taken from the download. Detects: --host-driver overridden by the
 * download, a part unpacked twice. */
static void test_fill(void)
{
	char zip[GS_PATH_MAX], out[GS_PATH_MAX], paths[GS_BUNDLE_PARTS][GS_PATH_MAX];
	struct gs_install_opts o;

	pathf(zip, "stored/" NAME ".zip");
	pathf(out, "fill");
	mkdir(out, 0700);
	memset(&o, 0, sizeof(o));
	o.bundle = zip;
	o.driver_file = "/my/own/NVIDIA-Linux-x86_64-580.1.1-vgpu-kvm.run";
	CHECK(gs_bundle_fill(&o, out, paths) == GS_EXIT_OK, "fills");
	CHECK(!strcmp(o.driver_file, "/my/own/NVIDIA-Linux-x86_64-580.1.1-vgpu-kvm.run") && !exists("fill/NVIDIA-Linux-x86_64-580.1.1-vgpu-kvm.run"),
	      "--host-driver wins over the download: %s", o.driver_file);
	CHECK(o.companion_file && strstr(o.companion_file, "/fill/NVIDIA-Linux-x86_64-580.1.2-grid.run") && o.windows_driver &&
	      strstr(o.windows_driver, "/fill/581.10_grid_win"), "the guest drivers come from the download");
}

/* The guest drivers install reads for the ISO. Detects: a GeForce Linux driver put on the disc, a Windows driver of another release or
 * with a loose name taken, a renamed -grid.run missed although its digest is recorded, a Linux guest driver of another major taken. */
static void test_guest_drivers(void)
{
	struct gs_gt_drivers d;
	char grid[GS_PATH_MAX], geforce[GS_PATH_MAX], renamed[GS_PATH_MAX], win[GS_PATH_MAX], oldwin[GS_PATH_MAX], other[GS_PATH_MAX], sha[65];
	struct gs_confirmed_version row = { .host = "580.1.1", .second = "580.1.2", .windows = "581.10" };

	pathf(grid, "gd/NVIDIA-Linux-x86_64-580.1.2-grid.run");
	put(grid, "grid\n");
	pathf(geforce, "gd/NVIDIA-Linux-x86_64-580.1.2.run");
	put(geforce, "geforce\n");
	pathf(renamed, "gd/driver.run");
	put(renamed, "grid\n");
	pathf(win, "gd/581.10_grid_win10_win11_server2022_dch_64bit_international.exe");
	put(win, "windows\n");
	pathf(oldwin, "gd/573.48_grid_win10_win11_server2022_dch_64bit_international.exe");
	put(oldwin, "old\n");
	pathf(other, "gd/NVIDIA-Linux-x86_64-590.1.2-grid.run");
	put(other, "grid 590\n");
	sha_of("grid\n", sha);
	row.second_grid = sha;
	gs_confirmed_versions_set(&row, 1);

	CHECK(gs_guesttools_drivers(grid, win, &d) == 0 && d.lin.path == grid && !strcmp(d.lin.version, "580.1.2") && d.win.path == win &&
	      !strcmp(d.win.version, "581.10"), "the -grid.run and the Windows driver");
	CHECK(gs_guesttools_drivers(geforce, NULL, &d) == 0 && !d.lin.path, "the GeForce .run is never put on the disc");
	CHECK(gs_guesttools_drivers(renamed, NULL, &d) == 0 && d.lin.path == renamed && !strcmp(d.lin.version, "580.1.2"),
	      "a renamed -grid.run is told by its recorded digest");
	CHECK(gs_guesttools_drivers(NULL, oldwin, &d) == GS_EXIT_REFUSED, "a Windows driver of another release is refused");
	CHECK(gs_guesttools_drivers(NULL, geforce, &d) == GS_EXIT_REFUSED, "a file not named as NVIDIA's Windows guest driver is refused");
	CHECK(gs_guesttools_drivers(other, NULL, &d) == GS_EXIT_REFUSED, "a Linux guest driver of another major is refused");
	row.windows_sha256 = "1111111111111111111111111111111111111111111111111111111111111111";
	CHECK(gs_guesttools_drivers(NULL, win, &d) == GS_EXIT_REFUSED, "a Windows driver whose digest is not the recorded one is refused");
	gs_confirmed_versions_set(NULL, 0);
}

int main(void)
{
	if (!mkdtemp(gs_test_template(root, sizeof(root), "gs-bundle-test.XXXXXX"))) {
		perror("mkdtemp");
		return 2;
	}
	if (run((const char *const[]){ "python3", "-c", "import zipfile", NULL }) != 0) {
		fprintf(stderr, "test_bundle: python3 with zipfile is needed to make the test zips\n");
		return 2;
	}
	test_names();
	test_forms();
	test_refusals();
	test_crc();
	test_known_digest();
	test_extractor();
	test_scan();
	test_fill();
	test_guest_drivers();
	if (failures) {
		fprintf(stderr, "test_bundle: %d failure(s)\n", failures);
		return 1;
	}
	printf("test_bundle: ok\n");
	return 0;
}
