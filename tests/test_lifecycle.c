// SPDX-License-Identifier: MIT
/*
 * CLI and lifecycle tests for geforce-sriov 0.5.1.
 *
 * Fixture sysfs trees are built in a temporary directory; only read-only commands and DESTDIR
 * staging run against them. The activation flow is exercised in-process against a simulated
 * kernel behind struct gs_host: its writes and commands move fixture files, and the deadline
 * callbacks can inject a hang (a bounded operation whose completion is uncertain).
 * Environment: GS_CLI = built geforce-sriov binary, GS_SRC = source tree.
 */
#include <dirent.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <limits.h>
#include <stdarg.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <stddef.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "gs_lifecycle.h"
#include "gs_plan.h"
#include "tmpdir.h"
#include "fx_vfbar.h"
#include "gs_window.h"
#include "gs_typetable.h"
#include "gs_vm.h"
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-const-variable"
#include "../src/gs_internal.h" /* struct ctx and the install rollback, which has no other way in */
#pragma GCC diagnostic pop

static int failures, checks, skips;
static char tmp[256];
static const char *cli, *srcdir;

#define CHECK(cond, ...) do { \
		checks++; \
		if (!(cond)) { \
			failures++; \
			fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
			fprintf(stderr, __VA_ARGS__); \
			fputc('\n', stderr); \
		} \
	} while (0)

/*
 * A check that documents a confirmed product bug: the behavior the spec requires is stated once,
 * the suite records that it was not asserted. Used only where the report names file and line.
 */
#define SKIP_BUG(what, ...) do { \
		skips++; \
		fprintf(stderr, "SKIP (product bug: " what ") %s:%d: ", __FILE__, __LINE__); \
		fprintf(stderr, __VA_ARGS__); \
		fputc('\n', stderr); \
	} while (0)

static void die(const char *what) __attribute__((noreturn));

static void die(const char *what)
{
	perror(what);
	exit(2);
}
static void writef(const char *path, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

static void writef(const char *path, const char *fmt, ...)
{
	char dir[GS_PATH_MAX], *slash;
	va_list ap;
	FILE *f;

	gs_pathf(dir, sizeof(dir), "%s", path);
	slash = strrchr(dir, '/');
	if (slash) {
		*slash = '\0';
		if (gs_mkdir_p(dir, 0755))
			die(dir);
	}
	f = fopen(path, "w");
	if (!f)
		die(path);
	va_start(ap, fmt);
	vfprintf(f, fmt, ap);
	va_end(ap);
	fclose(f);
}

/* Binary content (a fixture config space). */
static void write_bin(const char *path, const void *data, size_t len)
{
	char dir[GS_PATH_MAX], *slash;
	FILE *f;

	gs_pathf(dir, sizeof(dir), "%s", path);
	slash = strrchr(dir, '/');
	if (slash) {
		*slash = '\0';
		if (gs_mkdir_p(dir, 0755))
			die(dir);
	}
	f = fopen(path, "wb");
	if (!f)
		die(path);
	if (fwrite(data, 1, len, f) != len)
		die(path);
	fclose(f);
}

static void link_to(const char *target, const char *path)
{
	unlink(path);
	if (symlink(target, path))
		die(path);
}

static char *slurp(const char *path)
{
	char *data;
	size_t len;

	if (gs_read_whole(path, &data, &len, 1 << 22))
		return NULL;
	return data;
}

static int contains(const char *hay, const char *needle)
{
	return hay && needle && strstr(hay, needle) != NULL;
}

/* -1 when absent. */
static long pos_of(const char *hay, const char *needle)
{
	const char *p;

	if (!hay || !needle || !(p = strstr(hay, needle)))
		return -1;
	return (long)(p - hay);
}

/* -1 when absent. */
static long pos_of_last(const char *hay, const char *needle)
{
	const char *p, *last = NULL;
	size_t len;

	if (!hay || !needle || !(len = strlen(needle)))
		return -1;
	for (p = hay; (p = strstr(p, needle)); p += len)
		last = p;
	return last ? (long)(last - hay) : -1;
}

static int count_of(const char *hay, const char *needle)
{
	int n = 0;
	size_t len;

	if (!hay || !needle || !(len = strlen(needle)))
		return 0;
	for (const char *p = hay; (p = strstr(p, needle)); p += len)
		n++;
	return n;
}

static int ends_with(const char *s, const char *suffix)
{
	size_t n = strlen(s), m = strlen(suffix);

	return n >= m && strcmp(s + n - m, suffix) == 0;
}

/* Everything the child writes to fd until it exits; returns its exit status. */
static int collect(int fd, pid_t pid, char **out)
{
	size_t cap = 65536, len = 0;
	char *buf = malloc(cap);
	int status;

	if (!buf)
		die("malloc");
	for (;;) {
		ssize_t r;

		if (len + 1 >= cap) {
			cap *= 2;
			buf = realloc(buf, cap);
			if (!buf)
				die("realloc");
		}
		r = read(fd, buf + len, cap - len - 1);
		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			break;
		len += (size_t)r;
	}
	buf[len] = '\0';
	close(fd);
	waitpid(pid, &status, 0);
	*out = buf;
	return WIFEXITED(status) ? WEXITSTATUS(status) : 128;
}

/*
 * The golden trace (`make trace`): with GS_TRACE_DIR set, every CLI run and every run against the
 * simulated host saves what it printed, and the simulated host also saves its log of writes and
 * commands. Files are named after the running section and numbered within it; the temporary
 * directory, the CLI and the source tree are replaced by fixed words, so two runs of the same
 * sources give identical directories and `make trace-diff` shows what a change did.
 */
static const char *trace_section(void);
static unsigned int trace_seq;

/* Runs are numbered within their section, so a new fixture does not rename the files after it. */
static void trace_next(void)
{
	static char last[96];

	if (strcmp(last, trace_section()) != 0) {
		snprintf(last, sizeof(last), "%s", trace_section());
		trace_seq = 0;
	}
	trace_seq++;
}

static void trace_replace(FILE *f, const char *text)
{
	const struct { const char *from, *to; } map[] = { { cli, "@CLI@" }, { srcdir, "@SRC@" }, { tmp, "@TMP@" } };

	while (*text) {
		size_t k;

		for (k = 0; k < sizeof(map) / sizeof(map[0]); k++) {
			size_t n = map[k].from ? strlen(map[k].from) : 0;

			if (n && strncmp(text, map[k].from, n) == 0) {
				fputs(map[k].to, f);
				text += n;
				break;
			}
		}
		if (k == sizeof(map) / sizeof(map[0])) {
			/* Run-to-run noise: the digest of a package built by the test, and the random suffix of a scratch directory. */
			static const char sha[] = "(SHA-256 ", scratch[] = "geforce-sriov-dkms.";
			size_t h = 0;

			if (strncmp(text, sha, sizeof(sha) - 1) == 0) {
				while (h < 64 && ((text[sizeof(sha) - 1 + h] >= '0' && text[sizeof(sha) - 1 + h] <= '9') ||
						  (text[sizeof(sha) - 1 + h] >= 'a' && text[sizeof(sha) - 1 + h] <= 'f')))
					h++;
				if (h == 64) {
					fputs("(SHA-256 @SHA@", f);
					text += sizeof(sha) - 1 + 64;
					continue;
				}
			}
			if (strncmp(text, scratch, sizeof(scratch) - 1) == 0 && strlen(text) >= sizeof(scratch) - 1 + 6 &&
			    strspn(text + sizeof(scratch) - 1, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789") >= 6) {
				fputs("geforce-sriov-dkms.@RAND@", f);
				text += sizeof(scratch) - 1 + 6;
				continue;
			}
			fputc(*text++, f);
		}
	}
}

/* One trace file of this run: kind is "out", "log" or "cli"; rc < 0 writes no exit line. */
static void trace_put(const char *kind, int rc, const char *text)
{
	const char *dir = getenv("GS_TRACE_DIR");
	char p[GS_PATH_MAX], name[128];
	FILE *f;

	if (!dir || !dir[0])
		return;
	snprintf(name, sizeof(name), "%s", trace_section());
	for (char *c = name; *c; c++)
		if (*c == '/' || *c == ' ')
			*c = '_';
	if (gs_pathf(p, sizeof(p), "%s/%s.%02u.%s", dir, name, trace_seq, kind) || !(f = fopen(p, "w")))
		die("GS_TRACE_DIR");
	if (rc >= 0)
		fprintf(f, "exit=%d\n", rc);
	trace_replace(f, text ? text : "");
	fclose(f);
}

/* Run the CLI; returns exit status, output (stdout+stderr) in *out (caller frees). cli_untraced: the run is not part of the golden trace. */
static int cli_untraced;
static int run_cli(char **out, const char *destdir, const char *const args[]) __attribute__((unused));
static int run_cli(char **out, const char *destdir, const char *const args[])
{
	const char *argv[8 + 2 * GS_MAX_PFS + 8];
	int pipefd[2];
	size_t n;
	pid_t pid;

	argv[0] = cli;
	for (n = 0; args[n]; n++)
		argv[n + 1] = args[n];
	argv[n + 1] = NULL;
	if (pipe(pipefd))
		die("pipe");
	pid = fork();
	if (pid < 0)
		die("fork");
	if (pid == 0) {
		dup2(pipefd[1], 1);
		dup2(pipefd[1], 2);
		close(pipefd[0]);
		unsetenv(GS_CONFIG_ENV);
		if (destdir)
			setenv("DESTDIR", destdir, 1);
		else
			unsetenv("DESTDIR");
		execv(cli, (char *const *)argv);
		_exit(127);
	}
	close(pipefd[1]);
	{
		int rc = collect(pipefd[0], pid, out);

		if (!cli_untraced) {
			trace_next();
			trace_put("cli", rc, *out);
		}
		return rc;
	}
}

/* ---- fixture ---------------------------------------------------------- */

struct fx_fn {
	const char *bdf;
	const char *device;
	const char *class_code;
	const char *driver; /* NULL: unbound */
};

/* Where a card sits: its immediate bridge (path below root/devices, ending in the bridge's name) and its PF. */
struct fx_topo {
	const char *bridge_path;
	const char *pf;
};

static const struct fx_topo topo_default = { "pci0000:00/0000:00:02.0", "0000:03:00.0" };
static const struct fx_topo topo_display = { "pci0000:00/0000:00:03.0", "0000:04:00.0" };

/*
 * A PCI config space of 256 bytes with the capability list at 0x40: a PCIe capability whose
 * DevCap2 has ARI Forwarding Supported (bit 5 of the dword at 0x64) when ari_fwd, then MSI-X at
 * 0x80 when msix. Both walkers read no more than this: msix_linked() and bridge_ari_forwarding().
 */
static void put_config(const char *dir, int msix, int ari_fwd)
{
	unsigned char cfg[4096] = { 0 };
	unsigned int devcap2 = ari_fwd ? 1u << 5 : 0;
	char p[GS_PATH_MAX];
	size_t len = 256;
	FILE *old;

	gs_pathf(p, sizeof(p), "%s/config", dir);
	/* A device that comes back after a rescan keeps the extended capabilities it had (its SR-IOV capability): only the first 256 bytes are made again. */
	old = fopen(p, "r");
	if (old) {
		size_t n = fread(cfg, 1, sizeof(cfg), old);

		fclose(old);
		if (n > 256)
			len = n;
		memset(cfg, 0, 256);
	}
	cfg[0x06] = 0x10;               /* status: capability list present */
	cfg[0x34] = 0x40;               /* first capability */
	cfg[0x40] = 0x10;               /* PCI Express */
	cfg[0x41] = msix ? 0x80 : 0x00; /* next capability */
	cfg[0x64] = (unsigned char)(devcap2 & 0xff);
	cfg[0x65] = (unsigned char)((devcap2 >> 8) & 0xff);
	cfg[0x66] = (unsigned char)((devcap2 >> 16) & 0xff);
	cfg[0x67] = (unsigned char)((devcap2 >> 24) & 0xff);
	cfg[0x80] = 0x11;               /* MSI-X */
	cfg[0x81] = 0x00;
	write_bin(p, cfg, len);
}

/*
 * What the simulated card answers when the package sizes a VF BAR by writing all ones (gs_win_probe_hook): the per-VF sizes of
 * tests/fx_vfbar.h for the generation of the device file next to the config file. The SR-IOV capability sits at 0x100.
 */
static int fx_probe(const char *config, unsigned int reg, struct gs_vf_bar_probe *out)
{
	char p[GS_PATH_MAX], *slash;
	unsigned int dev = 0, bar;
	const struct gs_device *e;
	struct gs_vf_bar_size s;

	memset(out, 0, sizeof(*out));
	gs_copy(p, sizeof(p), config);
	slash = strrchr(p, '/');
	if (!slash || gs_pathf(slash, sizeof(p) - (size_t)(slash - p), "/device") || gs_read_hex(p, &dev))
		return 0;
	e = gs_device_lookup(dev);
	bar = e ? (reg - (e->sriov_pos ? e->sriov_pos : 0x100) - 0x24) / 4 : 0;
	if (e && gs_vf_bar_size_lookup(e->generation, bar, &s)) {
		out->size = s.bytes;
		out->prefetch = s.prefetchable;
		out->is64 = !(e->generation != GS_BLACKWELL && bar == 0);
	}
	return 0;
}

/*
 * The PF's config space of put_config() with an SR-IOV extended capability (TotalVFs total, VF Enable set when enabled): 4096 bytes. It
 * is at pos, not linked from the chain when pos is a card's hidden offset (Ada, Ampere), and the first of the chain at 0x100 when pos is 0.
 */
static void put_pf_config(const char *dir, int msix, int ari_fwd, unsigned int total, unsigned int pos, int enabled)
{
	unsigned char cfg[4096] = { 0 };
	unsigned int devcap2 = ari_fwd ? 1u << 5 : 0;
	char p[GS_PATH_MAX];

	cfg[0x06] = 0x10;
	cfg[0x34] = 0x40;
	cfg[0x40] = 0x10;
	cfg[0x41] = msix ? 0x80 : 0x00;
	cfg[0x64] = (unsigned char)(devcap2 & 0xff);
	cfg[0x80] = 0x11;
	if (!pos)
		pos = 0x100;
	cfg[pos] = 0x10;
	cfg[pos + 2] = 0x01;
	cfg[pos + 8] = enabled ? 1 : 0;
	cfg[pos + 0x0e] = (unsigned char)total;
	gs_pathf(p, sizeof(p), "%s/config", dir);
	write_bin(p, cfg, sizeof(cfg));
}

/* <dev>/resource: 13 lines. BAR0 assigned; VF BAR rows 7-12 assigned when vf_bars. */
static void put_resource(const char *dir, int vf_bars)
{
	char text[13 * 128];
	char p[GS_PATH_MAX];
	size_t off = 0;

	off += (size_t)snprintf(text + off, sizeof(text) - off,
				"0x0000000038000000 0x0000000038000fff 0x0000000000040200\n");
	for (unsigned int i = 1; i <= 12; i++) {
		if (i >= 7 && vf_bars) {
			unsigned long long start = 0x387fc0000000ull + (i - 7) * 0x1000000ull;

			off += (size_t)snprintf(text + off, sizeof(text) - off, "0x%016llx 0x%016llx 0x000000000014220c\n",
						start, start + 0xffffffull);
		} else {
			off += (size_t)snprintf(text + off, sizeof(text) - off,
						"0x0000000000000000 0x0000000000000000 0x0000000000000000\n");
		}
	}
	gs_pathf(p, sizeof(p), "%s/resource", dir);
	write_bin(p, text, off);
}

/* A Blackwell-sized resource file: BAR0, the prefetchable BAR1 of pref_mib MiB, and the VF BAR rows 7-12 when vf_bars. */
static void put_resource_pref(const char *dir, unsigned int pref_mib, int vf_bars)
{
	char text[13 * 128], p[GS_PATH_MAX];
	size_t off = 0;

	off += (size_t)snprintf(text + off, sizeof(text) - off, "0x0000000038000000 0x0000000038ffffff 0x0000000000040200\n");
	/* one prefetchable BAR per set bit of pref_mib, largest first (16416 MiB: a 16 GiB BAR and a 32 MiB BAR), as bwr_resource_at() */
	for (unsigned int i = 1, rest = pref_mib; i <= 12; i++) {
		unsigned int bit = i <= 5 && rest ? 1u << (31 - (unsigned int)__builtin_clz(rest)) : 0;

		if (bit) {
			unsigned long long start = 0x3800000000ull + (i - 1) * 0x400000000ull;

			off += (size_t)snprintf(text + off, sizeof(text) - off, "0x%016llx 0x%016llx 0x000000000014220c\n", start,
						start + ((unsigned long long)bit << 20) - 1);
			rest -= bit;
		} else if (i >= 7 && vf_bars) {
			unsigned long long start = 0x387fc0000000ull + (i - 7) * 0x1000000ull;

			off += (size_t)snprintf(text + off, sizeof(text) - off, "0x%016llx 0x%016llx 0x000000000014220c\n", start, start + 0xffffffull);
		} else {
			off += (size_t)snprintf(text + off, sizeof(text) - off, "0x0000000000000000 0x0000000000000000 0x0000000000000000\n");
		}
	}
	gs_pathf(p, sizeof(p), "%s/resource", dir);
	write_bin(p, text, off);
}

/* The bridge-scoped rescan file of the bus the PF sits on ("0000:03"). */
static void make_rescan_file(const char *root, const struct fx_topo *k)
{
	char bridge[GS_PATH_MAX], p[GS_PATH_MAX], bus[GS_BUS_STR_SIZE];
	struct gs_addr a;

	gs_addr_parse(k->pf, &a);
	snprintf(bus, sizeof(bus), "%04x:%02x", a.domain, a.bus);
	gs_pathf(bridge, sizeof(bridge), "%s/devices/%s", root, k->bridge_path);
	gs_pathf(p, sizeof(p), "%s/pci_bus/%s/rescan", bridge, bus);
	writef(p, "%s", "");
}

/* The bridge function: vendor/device/class, power, windows and a config space. */
static void make_bridge(const char *root, const char *bridge_path)
{
	char bridge[GS_PATH_MAX], p[GS_PATH_MAX], q[GS_PATH_MAX];
	const char *bname = strrchr(bridge_path, '/');

	bname = bname ? bname + 1 : bridge_path;
	gs_pathf(bridge, sizeof(bridge), "%s/devices/%s", root, bridge_path);
	gs_pathf(p, sizeof(p), "%s/vendor", bridge);
	writef(p, "0x8086\n");
	gs_pathf(p, sizeof(p), "%s/device", bridge);
	writef(p, "0x1901\n");
	gs_pathf(p, sizeof(p), "%s/class", bridge);
	writef(p, "0x060400\n");
	gs_pathf(p, sizeof(p), "%s/power/control", bridge);
	writef(p, "auto\n");
	gs_pathf(p, sizeof(p), "%s/power/runtime_status", bridge);
	writef(p, "suspended\n");
	gs_pathf(p, sizeof(p), "%s/resource", bridge);
	writef(p, "0x0000000000001000 0x0000000000001fff 0x0000000000000101\n"
		  "0x0000000090000000 0x0000000091ffffff 0x0000000000000200\n"
		  "0x0000000380000000 0x00000003d9ffffff 0x0000000000002200\n");
	put_config(bridge, 0, 1);
	gs_pathf(p, sizeof(p), "%s/bus/pci/devices", root);
	gs_mkdir_p(p, 0755);
	gs_pathf(p, sizeof(p), "%s/bus/pci/drivers/nvidia", root);
	gs_mkdir_p(p, 0755);
	gs_pathf(p, sizeof(p), "%s/bus/pci/drivers/snd_hda_intel", root);
	gs_mkdir_p(p, 0755);
	gs_pathf(p, sizeof(p), "%s/bus/pci/drivers/pci-pf-stub", root);
	gs_mkdir_p(p, 0755);
	gs_pathf(p, sizeof(p), "%s/bus/pci/drivers/xhci_hcd", root);
	gs_mkdir_p(p, 0755);
	gs_pathf(p, sizeof(p), "%s/bus/platform/drivers/simple-framebuffer", root);
	gs_mkdir_p(p, 0755);
	gs_pathf(p, sizeof(p), "%s/kernel/livepatch", root);
	gs_mkdir_p(p, 0755);
	gs_pathf(p, sizeof(p), "%s/class/drm", root);
	gs_mkdir_p(p, 0755);
	gs_pathf(p, sizeof(p), "%s/class/graphics", root);
	gs_mkdir_p(p, 0755);
	gs_pathf(p, sizeof(p), "%s/class/vtconsole", root);
	gs_mkdir_p(p, 0755);
	gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s", root, bname);
	gs_pathf(q, sizeof(q), "../../../devices/%s", bridge_path);
	link_to(q, p);
}

/*
 * The type table of a simulated card of generation g as `nvidia-smi vgpu -c -v` prints it, with memory.total SIM_CARD_MIB: one Q type, the
 * one the sim's creatable list offers (525 RTXA6000-2Q, 942 RTX6000-Ada-2Q, 1519 DC-3Q), and one B type, each with Max Instances 32 and no
 * placements. The default type (gs_card_default_type()) is then that Q type, and 48 GiB caps no count a test asks for.
 */
#define SIM_CARD_MIB 49140u
static const struct { unsigned int id; const char *name; unsigned int mib; } sim_card_types[][2] = {
	[GS_AMPERE] = { { 525, "NVIDIA RTXA6000-2Q", 2048 }, { 516, "NVIDIA RTXA6000-1B", 1024 } },
	[GS_ADA] = { { 942, "NVIDIA RTX6000-Ada-2Q", 2048 }, { 935, "NVIDIA RTX6000-Ada-1B", 1024 } },
	[GS_BLACKWELL] = { { 1519, "NVIDIA RTX Pro 6000 Blackwell DC-3Q", 3072 }, { 1518, "NVIDIA RTX Pro 6000 Blackwell DC-2B", 2048 } },
};

static void sim_card_table(unsigned int g, char *out, size_t len)
{
	size_t off = (size_t)snprintf(out, len, "GPU 00000000:03:00.0\n");

	for (unsigned int k = 0; k < 2 && off < len; k++)
		off += (size_t)snprintf(out + off, len - off,
					"    vGPU Type ID                          : 0x%x\n        Name                              : %s\n"
					"        Max Instances                     : 32\n        FB Memory                         : %u MiB\n"
					"        Placement Size                    : %u\n        Placement IDs                     : N/A\n",
					sim_card_types[g][k].id, sim_card_types[g][k].name, sim_card_types[g][k].mib, sim_card_types[g][k].mib / 1024);
}

/*
 * The card's run record (GS_TYPEPLAN_NAME in root/run) as a boot's activation leaves it: the sim's table and memory, so check, status and
 * vm read the card's default type as they do after a boot. Replaces the PF's earlier lines; a test of a card whose table is not known
 * removes the record.
 */
static void sim_card_record(const char *root, const char *pf, unsigned int g)
{
	char p[GS_PATH_MAX], *old, *line, *save = NULL, text[8192];
	size_t len, off = 0, pl = strlen(pf);

	gs_pathf(p, sizeof(p), "%s/run", root);
	gs_mkdir_p(p, 0755);
	gs_pathf(p, sizeof(p), "%s/run/" GS_TYPEPLAN_NAME, root);
	text[0] = '\0';
	if (!gs_read_whole(p, &old, &len, 1 << 20)) {
		for (line = strtok_r(old, "\n", &save); line; line = strtok_r(NULL, "\n", &save))
			if (strncmp(line, pf, pl) != 0 || line[pl] != ' ')
				off += (size_t)snprintf(text + off, sizeof(text) - off, "%s\n", line);
		free(old);
	}
	off += (size_t)snprintf(text + off, sizeof(text) - off, "%s placeable 0\n%s fbtotal %u\n", pf, pf, SIM_CARD_MIB);
	for (unsigned int k = 0; k < 2; k++)
		off += (size_t)snprintf(text + off, sizeof(text) - off, "%s %u %u 32 %d 0\n", pf, sim_card_types[g][k].id, sim_card_types[g][k].mib,
					k == 0);
	writef(p, "%s", text);
}

/* A GPU (+ functions) at k->pf behind the bridge k->bridge_path; several cards may share one root. */
static void make_card(const char *root, const struct fx_topo *k, const struct fx_fn *fns, int boot_vga,
		      const char *sriov)
{
	char bridge[GS_PATH_MAX], p[GS_PATH_MAX], q[GS_PATH_MAX];

	gs_pathf(bridge, sizeof(bridge), "%s/devices/%s", root, k->bridge_path);
	make_bridge(root, k->bridge_path);
	make_rescan_file(root, k);
	for (; fns->bdf; fns++) {
		char dev[GS_PATH_MAX];
		int is_pf = strcmp(fns->bdf, k->pf) == 0;

		gs_pathf(dev, sizeof(dev), "%s/%s", bridge, fns->bdf);
		gs_pathf(p, sizeof(p), "%s/vendor", dev);
		writef(p, "0x%s\n", strncmp(fns->device, "8086", 4) == 0 ? "8086" : "10de");
		gs_pathf(p, sizeof(p), "%s/device", dev);
		writef(p, "0x%s\n", strncmp(fns->device, "8086:", 5) == 0 ? fns->device + 5 : fns->device);
		gs_pathf(p, sizeof(p), "%s/class", dev);
		writef(p, "0x%s\n", fns->class_code);
		gs_pathf(p, sizeof(p), "%s/subsystem_vendor", dev);
		writef(p, "0x10de\n");
		gs_pathf(p, sizeof(p), "%s/subsystem_device", dev);
		writef(p, "0x146d\n");
		if (is_pf && fns->driver && strcmp(fns->driver, "nvidia") == 0) {
			/* NVIDIA's driver publishes one unbindLock per GPU it is bound to. */
			gs_pathf(p, sizeof(p), "%s/proc/driver/nvidia/gpus/%s/unbindLock", root, fns->bdf);
			writef(p, "0\n");
		}
		if (is_pf) {
			gs_pathf(p, sizeof(p), "%s/boot_vga", dev);
			writef(p, "%d\n", boot_vga);
			gs_pathf(p, sizeof(p), "%s/ari_enabled", dev);
			writef(p, "%d\n", 0);
			if (sriov) {
				unsigned int total = 0, num = 0;

				sscanf(sriov, "%u/%u", &num, &total);
				gs_pathf(p, sizeof(p), "%s/sriov_totalvfs", dev);
				writef(p, "%u\n", total);
				gs_pathf(p, sizeof(p), "%s/sriov_numvfs", dev);
				writef(p, "%u\n", num);
			}
		}
		gs_pathf(p, sizeof(p), "%s/power/control", dev);
		writef(p, "auto\n");
		gs_pathf(p, sizeof(p), "%s/power/runtime_status", dev);
		writef(p, "suspended\n");
		put_resource(dev, 0);
		gs_win_probe_hook(fx_probe);
		if (is_pf) {
			const struct gs_device *e = gs_device_lookup((unsigned int)strtoul(fns->device, NULL, 16));
			unsigned int num = 0, total = 0;

			if (sriov)
				sscanf(sriov, "%u/%u", &num, &total);
			/* A Blackwell card's TotalVFs register is what its tests set (bwr_config_at); the others show the card's own. */
			put_pf_config(dev, 1, is_pf, e && e->generation == GS_BLACKWELL ? 0 : total, e ? e->sriov_pos : 0, num > 0);
			if (e && fns->driver && strcmp(fns->driver, "nvidia") == 0)
				sim_card_record(root, fns->bdf, e->generation);
		} else {
			put_config(dev, 1, is_pf);
		}
		if (fns->driver) {
			gs_pathf(p, sizeof(p), "%s/driver", dev);
			gs_pathf(q, sizeof(q), "../../../../bus/pci/drivers/%s", fns->driver);
			link_to(q, p);
		}
		gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s", root, fns->bdf);
		gs_pathf(q, sizeof(q), "../../../devices/%s/%s", k->bridge_path, fns->bdf);
		link_to(q, p);
	}
}

/* Replace a card's resource file: VF BAR rows assigned (1) or zero. */
static void set_vf_bars(const char *root, const struct fx_topo *k, const char *bdf, int assigned)
{
	char dev[GS_PATH_MAX];

	gs_pathf(dev, sizeof(dev), "%s/devices/%s/%s", root, k->bridge_path, bdf);
	put_resource(dev, assigned);
}

/*
 * Bridge windows (and the room above them): growth_room() reads the bridge's parent (here the
 * root bus 0000:00) minus its children's windows, so a small bridge under a large root can grow
 * on rescan. Values in MiB; 0 leaves that resource out.
 */
static void set_bridge_windows(const char *root, const struct fx_topo *k, unsigned int np_mib, unsigned int pref_mib)
{
	char p[GS_PATH_MAX];

	gs_pathf(p, sizeof(p), "%s/devices/%s/resource", root, k->bridge_path);
	/* Rewrite in one go: every writef() truncates. */
	{
		char text[3 * 128];

		snprintf(text, sizeof(text), "0x0000000000001000 0x0000000000001fff 0x0000000000000101\n");
		if (np_mib)
			snprintf(text + strlen(text), sizeof(text) - strlen(text),
				 "0x0000000090000000 0x%016llx 0x0000000000000200\n",
				 0x90000000ull + (unsigned long long)np_mib * 0x100000ull - 1);
		if (pref_mib)
			snprintf(text + strlen(text), sizeof(text) - strlen(text),
				 "0x%016llx 0x%016llx 0x0000000000002200\n", 0x3800000000ull,
				 0x3800000000ull + (unsigned long long)pref_mib * 0x100000ull - 1);
		write_bin(p, text, strlen(text));
	}
}

static void set_root_windows(const char *root, unsigned int mem_mib, unsigned int pref_mib)
{
	char p[GS_PATH_MAX], text[3 * 128];

	gs_pathf(p, sizeof(p), "%s/devices/pci0000:00/resource", root);
	snprintf(text, sizeof(text), "0x0000000000000000 0x0000000000000fff 0x0000000000000101\n");
	if (mem_mib)
		snprintf(text + strlen(text), sizeof(text) - strlen(text),
			 "0x0000000080000000 0x%016llx 0x0000000000000200\n",
			 0x80000000ull + (unsigned long long)mem_mib * 0x100000ull - 1);
	if (pref_mib)
		snprintf(text + strlen(text), sizeof(text) - strlen(text),
			 "0x0000000000000000 0x%016llx 0x0000000000002200\n",
			 (unsigned long long)pref_mib * 0x100000ull - 1);
	write_bin(p, text, strlen(text));
}

/* The PF's firmware framebuffer: a simple-framebuffer platform device child of the PF. */
static void add_firmware_fb(const char *root, const struct fx_topo *k, const char *name, const char *driver)
{
	char dev[GS_PATH_MAX], p[GS_PATH_MAX], q[GS_PATH_MAX];

	gs_pathf(dev, sizeof(dev), "%s/devices/%s/%s/%s", root, k->bridge_path, k->pf, name);
	gs_pathf(p, sizeof(p), "%s/subsystem", dev);
	writef(p, "platform\n");
	if (driver) {
		gs_pathf(p, sizeof(p), "%s/driver", dev);
		gs_pathf(q, sizeof(q), "../../../../bus/platform/drivers/%s", driver);
		link_to(q, p);
	}
	/* What /sys/bus/platform/devices lists: the platform device the kernel created for it. */
	{
		char dir[GS_PATH_MAX], link[GS_PATH_MAX];

		gs_pathf(dir, sizeof(dir), "%s/bus/platform/devices", root);
		gs_mkdir_p(dir, 0755);
		gs_pathf(link, sizeof(link), "%s/%s", dir, name);
		gs_pathf(q, sizeof(q), "../../../devices/%s/%s/%s", k->bridge_path, k->pf, name);
		link_to(q, link);
	}
}

/* /proc/iomem with the PF's BAR containing BOOTFB, as a bound firmware framebuffer leaves it. */
static void add_iomem_fw(const char *root, const struct fx_topo *k, int bootfb)
{
	char p[GS_PATH_MAX];

	gs_pathf(p, sizeof(p), "%s/proc/iomem", root);
	writef(p, "00000000-00000fff : Reserved\n"
		  "80000000-fbffffff : PCI Bus 0000:00\n"
		  "  90000000-91ffffff : PCI Bus 0000:03\n"
		  "    90000000-90ffffff : %s\n"
		  "%s",
	       k->pf, bootfb ? "      90000000-9007ffff : BOOTFB\n" : "");
	gs_pathf(p, sizeof(p), "%s/proc/consoles", root);
	writef(p, "tty0                 -WU (EC p  )    4:7\nnetcon0              EW    (EC    )\n");
	gs_pathf(p, sizeof(p), "%s/proc/cmdline", root);
	writef(p, "BOOT_IMAGE=/vmlinuz root=/dev/sda1\n");
}

/* ---- the simulated kernel ---------------------------------------------- */

/*
 * The rules of the model, and where each comes from. MEASURED: seen on the hardware this project
 * runs on. KNOWN: documented behavior of Linux or kmod. ASSUMED: a choice of the fixtures, not
 * established; a test result must not depend on it unless the test says so.
 *
 * | Rule                                                                         | Source   |
 * |------------------------------------------------------------------------------|----------|
 * | A sysfs write changes an attribute that exists and never creates a file      | MEASURED |
 * | Boolean module parameters read back as Y or N                                | MEASURED |
 * | A restart of nvidia-vgpud or nvidia-vgpu-mgr sets every vGPU type to 0       | MEASURED |
 * | udev loads nvidia_drm for an NVIDIA display device through its PCI class     | MEASURED |
 * |   alias when the device appears; `blacklist` and `install` lines do not stop |          |
 * |   that load, an `alias <pattern> off` line does (sim.udev)                   |          |
 * | A module loaded that way has no parameters from a command line               | MEASURED |
 * | modprobe loads what a module depends on first                                | KNOWN    |
 * | modprobe runs an `install NAME command` line instead of loading, unless      | KNOWN    |
 * |   --ignore-install is given                                                  |          |
 * | rmmod refuses a module that another module holds or whose refcount is not 0, | KNOWN    |
 * |   and unloading drops the refcount of what the module depended on            |          |
 * | nvidia_drm needs nvidia_modeset and nvidia; nvidia_modeset needs nvidia;      | MEASURED |
 * |   nvidia_uvm needs nvidia; nvidia_vgpu_vfio needs none of NVIDIA's modules   |          |
 * |   (`modinfo -F depends` of the 580.159.01 build on the project's host)       |          |
 * | Unloading nvidia unbinds its devices and removes /proc/driver/nvidia;        | KNOWN    |
 * |   loading it binds every NVIDIA display PF that has no driver and whose      |          |
 * |   driver_override is empty or names nvidia (pci_match_device)                |          |
 * | NVIDIA's unbindLock is denied while a client holds the GPU; which client is  | ASSUMED  |
 * |   named by each fixture (sim.lock_holder)                                    |          |
 * | Whether a program has nvidia open when activation starts. Both are possible  | ASSUMED  |
 * |   host states and neither is established for the boot path. sim_module()     |          |
 * |   gives nvidia one reference for such a program; sim_core_unused() takes it  |          |
 * |   away, and the display fixtures run both ways                               |          |
 * | A rescan presents SR-IOV on a card the loaded livepatch module names, with   | ASSUMED  |
 * |   no regard to whether the livepatch has finished its transition             |          |
 * | sriov-manage -e creates the VFs and binds them at once                       | ASSUMED  |
 * | Everything is synchronous: nothing appears later than the call that causes it| ASSUMED  |
 *
 * Not modeled: why a first VF can fail to start on a non-boot Ada card with KMS (NVOS status 0x51). Its
 * mechanism is unknown, and no fixture claims to reproduce it; display=boot-gpu is the way back.
 */

static struct {
	char root[GS_PATH_MAX];
	char proc[GS_PATH_MAX], state[GS_PATH_MAX], run[GS_PATH_MAX];
	char display_pf[GS_BDF_STR_SIZE]; /* the card nvidia_drm registers after loading */
	/* Injection points. A suffix match keeps them readable in the tests. */
	const char *write_fail;    /* a write to a path ending in this fails with EIO */
	const char *write_lie;     /* a write to this path stores "auto" instead of the value */
	const char *write_timeout; /* a write to this path returns -ETIMEDOUT once */
	const char *run_timeout;   /* a command containing this text returns -ETIMEDOUT once */
	const char *run_fail;      /* a command containing this text returns 1 */
	int run_fail_n;            /* with run_fail: only the first run_fail_n such commands fail (0: all of them) */
	const char *run_noisy;     /* a command containing this text takes effect and then returns 1 */
	int lock_denied;           /* NVIDIA's unbindLock reads 0 after writing 1 */
	int settle_fail;           /* `udevadm settle` exits 1 */
	int prereq_missing;        /* the host says sriov-manage is not installed */
	int no_nvidia_modprobe;    /* nvidia-modprobe is not installed */
	int gpu_info;              /* a loaded nvidia lists each GPU's /proc information with Device Minor = its bus number */
	const char *open_fail;     /* an open of a node whose path ends in this fails with open_err */
	int open_err;              /* -errno, or -ETIMEDOUT */
	/*
	 * Who holds the GPU, so that unbindLock is denied: "mgr" while nvidia-vgpu-mgr is active, or
	 * the name of a module (nvidia_drm, nvidia_uvm) while that module is loaded. NULL: nobody.
	 * Reported on hardware: sriov-manage and the PF re-probe lose the lock on an activated host.
	 * Which client denies it is not established, so each fixture names the one it assumes and
	 * no test result may depend on the choice.
	 */
	const char *lock_holder;
	int mgr_active;            /* nvidia-vgpu-mgr is active after its restart */
	int vgpud_active;          /* vgpud is active (a oneshot may stay inactive) */
	int is_active_delay_ms;    /* each `systemctl is-active` takes this long */
	int mgr_stays_down;        /* nvidia-vgpu-mgr is not active after its restart */
	int manager_active;        /* the display manager is active */
	int no_types;              /* a VF has no nvidia/creatable_vgpu_types file (the manager registered none) */
	const char *vgpud_journal; /* what `journalctl -u nvidia-vgpud` prints; NULL: nothing */
	int dm_start_skipped;      /* the display manager's unit skips its start (its activation-lock condition) */
	int msix_hidden_after_rescan;
	int no_sriov_after_rescan;
	int zero_vf_bars_after_rescan;
	int keep_removed;          /* a remove write leaves the device in place */
	int neighbor_on_bus;      /* a PF remove adds an unrelated device to its bus */
	int grow_windows;          /* a rescan grows the bridge's windows */
	int suspend_before_rescan; /* the root port goes to sleep just before a rescan (its power/control reads auto then) */
	int pf_auto_after_rescan;  /* the rescanned PF comes back with power/control auto, as a fresh device does */
	unsigned int pf_pref_mib;  /* a rescan gives the PF a prefetchable BAR1 of this size, in MiB (0: none, as the plain fixture) */
	unsigned int grow_pref_mib; /* with grow_windows: the prefetchable window the rescan gives, in MiB (0: the fixed 1440) */
	int sticky_suspend;        /* power/control=on does not change runtime_status */
	int lp_busy;               /* rmmod of the livepatch module always fails: it stays in use once it was enabled */
	/*
	 * Something that happens on the host while activation runs: after a command containing on_run,
	 * the file on_run_path (below the root) is written with on_run_write, or removed when that is NULL.
	 */
	int udev;                  /* udev loads modules for a device that appears, as on a real host */
	const char *on_run, *on_run_path, *on_run_write;
	const char *on_write;            /* the same, after a write to a path ending in this */
	const char *on_mkdir;            /* instead of a file: on_run_path becomes a directory */
	const char *write_timeout_value; /* write_timeout applies only to a write of this value */
	int write_timeout_after;         /* the write takes effect and then reports the timeout */
	/*
	 * nvidia-smi vgpu -ss: the scheduler policy NVIDIA reports for the card is the file sim.sched below the root (`-p` of
	 * set-scheduler-state: 2 equal share, 3 fixed share, anything else or no file: best effort). set-scheduler-state writes it,
	 * unless sched_refuse: then nvidia-smi refuses it (exit 3, as with a vGPU active or a desktop on the GPU); or sched_stuck: it
	 * exits 0 and the policy stays (a set that NVIDIA did not take).
	 */
	int sched_refuse, sched_stuck;
	const char *capture_timeout; /* the next capture whose command line holds this text returns -ETIMEDOUT, once */
} sim;

static void sim_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static void rm_rf(const char *path);

static void sim_log(const char *fmt, ...)
{
	char p[GS_PATH_MAX];
	va_list ap;
	FILE *f;

	gs_pathf(p, sizeof(p), "%s/sim.log", sim.root);
	f = fopen(p, "a");
	if (!f)
		die(p);
	va_start(ap, fmt);
	vfprintf(f, fmt, ap);
	va_end(ap);
	fclose(f);
}

static char *sim_text(const char *rel)
{
	char p[GS_PATH_MAX];

	gs_pathf(p, sizeof(p), "%s/%s", sim.root, rel);
	return slurp(p);
}

static int sim_exists(const char *rel)
{
	char p[GS_PATH_MAX];

	gs_pathf(p, sizeof(p), "%s/%s", sim.root, rel);
	return gs_exists(p);
}

static void sim_writef(const char *rel, const char *text)
{
	char p[GS_PATH_MAX];

	gs_pathf(p, sizeof(p), "%s/%s", sim.root, rel);
	writef(p, "%s", text);
}

static void sim_remove(const char *rel)
{
	char p[GS_PATH_MAX];

	gs_pathf(p, sizeof(p), "%s/%s", sim.root, rel);
	rm_rf(p);
}

static void sim_reset(const char *root)
{
	memset(&sim, 0, sizeof(sim));
	gs_copy(sim.root, sizeof(sim.root), root);
	gs_pathf(sim.proc, sizeof(sim.proc), "%s/proc", root);
	gs_pathf(sim.state, sizeof(sim.state), "%s/state", root);
	gs_pathf(sim.run, sizeof(sim.run), "%s/run", root);
	gs_mkdir_p(sim.state, 0755);
	gs_mkdir_p(sim.run, 0755);
	gs_mkdir_p(sim.proc, 0755);
}

/* The command line as one line ("systemctl restart x") for run_timeout/run_fail. */
static void joined(const char *const argv[], char *buf, size_t len)
{
	size_t off = 0;

	buf[0] = '\0';
	for (unsigned int i = 0; argv[i] && off + 1 < len; i++)
		off += (size_t)snprintf(buf + off, len - off, "%s%s", i ? " " : "", argv[i]);
}

/* Recursively remove a fixture path ("modprobe -r", class devices); never follows a symlink. */
static void rm_rf(const char *path)
{
	struct stat st;
	DIR *d;
	struct dirent *de;

	if (lstat(path, &st) < 0)
		return;
	if (!S_ISDIR(st.st_mode)) {
		unlink(path);
		return;
	}
	d = opendir(path);
	if (!d) {
		rmdir(path);
		return;
	}
	while ((de = readdir(d))) {
		char p[GS_PATH_MAX];

		if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
			continue;
		gs_pathf(p, sizeof(p), "%s/%s", path, de->d_name);
		rm_rf(p);
	}
	closedir(d);
	rmdir(path);
}

static int systemctl_is_active(const char *unit)
{
	if (strncmp(unit, "display-manager", 15) == 0)
		return sim.manager_active;
	if (strcmp(unit, "nvidia-vgpu-mgr.service") == 0)
		return sim.mgr_active;
	if (strcmp(unit, "nvidia-vgpud.service") == 0)
		return sim.vgpud_active;
	return 1;
}

/* 1: the VFs have the fixed slots of a module without the Ada placement change (placement_id 0, 2, 4, 6). */
static int sim_placement_ids;

/* Create one VF: its device dir, driver link, physfn link and nvidia attributes. */
static void sim_make_vf(const char *pf, const char *vf, unsigned int generation)
{
	char dev[GS_PATH_MAX], p[GS_PATH_MAX], q[GS_PATH_MAX], bridge_dir[GS_PATH_MAX], rel[GS_PATH_MAX];
	char *slash, *text;
	const char *devices;

	gs_pathf(dev, sizeof(dev), "%s/bus/pci/devices/%s", sim.root, pf);
	if (!realpath(dev, bridge_dir))
		return;
	slash = strrchr(bridge_dir, '/');
	if (!slash)
		return;
	*slash = '\0';
	gs_pathf(dev, sizeof(dev), "%s/%s", bridge_dir, vf);
	gs_pathf(p, sizeof(p), "%s/vendor", dev);
	writef(p, "0x10de\n");
	gs_pathf(p, sizeof(p), "%s/device", dev);
	gs_pathf(q, sizeof(q), "%s/bus/pci/devices/%s/device", sim.root, pf);
	text = slurp(q);
	writef(p, "%s", text ? text : "0x2206\n");
	free(text);
	gs_pathf(p, sizeof(p), "%s/class", dev);
	writef(p, "0x030000\n");
	gs_pathf(p, sizeof(p), "%s/driver_override", dev);
	writef(p, "(null)\n");
	gs_pathf(p, sizeof(p), "%s/power/control", dev);
	writef(p, "on\n");
	gs_pathf(p, sizeof(p), "%s/power/runtime_status", dev);
	writef(p, "active\n");
	gs_pathf(p, sizeof(p), "%s/nvidia/current_vgpu_type", dev);
	writef(p, "0\n");
	gs_pathf(p, sizeof(p), "%s/nvidia/vgpu_params", dev);
	writef(p, "\n");
	gs_pathf(p, sizeof(p), "%s/nvidia/placement_id", dev);
	{
		struct gs_addr a;

		if (sim_placement_ids && gs_addr_parse(vf, &a) == 0)
			writef(p, "%u\n", 2 * (a.func - 4));
		else
			writef(p, "Not Applicable\n");
	}
	gs_pathf(p, sizeof(p), "%s/nvidia/creatable_vgpu_types", dev);
	if (!sim.no_types)
		writef(p, "ID    : vGPU Name\n%u   : %s\n%s",
		       generation == GS_ADA ? 942u : generation == GS_BLACKWELL ? 1519u : 525u,
		       generation == GS_ADA ? "NVIDIA RTX6000-Ada-2Q" : generation == GS_BLACKWELL ? "NVIDIA RTX PRO 6000 Blackwell DC-3Q" : "NVIDIA RTXA6000-2Q",
		       generation == GS_ADA ? "941   : NVIDIA RTX6000-Ada-1Q\n" : "");
	{
		/* a test that needs more creatable types gives their lines in sim.creatable_extra */
		char *extra = sim_text("sim.creatable_extra");

		if (extra) {
			FILE *f = fopen(p, "a");

			if (f) {
				fputs(extra, f);
				fclose(f);
			}
			free(extra);
		}
	}
	put_resource(dev, 0);
	put_config(dev, 1, 0);
	gs_pathf(p, sizeof(p), "%s/physfn", dev);
	gs_pathf(q, sizeof(q), "../%s", pf);
	link_to(q, p);
	gs_pathf(p, sizeof(p), "%s/driver", dev);
	link_to("../../../../bus/pci/drivers/nvidia", p);
	devices = strstr(dev, "/devices/");
	gs_copy(rel, sizeof(rel), devices ? devices + 1 : dev);
	gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s", sim.root, vf);
	gs_pathf(q, sizeof(q), "../../../%s", rel);
	link_to(q, p);
}

/* Where the simulated VFs sit: the function of the first VF (an Ampere or Ada card 4) and the most it makes (4, the functions 4-7). A Blackwell test sets 2 and 16. */
static unsigned int sim_vf_first_fn = 4, sim_vf_max = 4;

/* sriov-manage -e pf: enable the presented count, create the VFs and bind them to nvidia. */
static void sim_enable_vfs(const char *pf)
{
	struct gs_addr a;
	struct gs_card c;
	char p[GS_PATH_MAX], total[32] = "", vf[GS_BDF_STR_SIZE], *text;
	unsigned int n, generation;

	if (gs_addr_parse(pf, &a))
		return;
	gs_card_inspect(sim.root, &a, &c);
	generation = c.entry ? c.entry->generation : GS_AMPERE;
	gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/sriov_totalvfs", sim.root, pf);
	text = slurp(p);
	if (text) {
		gs_copy(total, sizeof(total), text);
		free(text);
	}
	n = (unsigned int)strtoul(total, NULL, 10);
	for (unsigned int i = 0; i < n && i < sim_vf_max; i++) {
		struct gs_addr vfa;
		char link[64];

		vfa = a;
		/* The function number is slot * 8 + function: past function 7 it is the next slot of an ARI bus (03:01.0 is function 8). */
		vfa.slot = a.slot + (sim_vf_first_fn + i) / 8;
		vfa.func = (sim_vf_first_fn + i) % 8;
		snprintf(vfa.str, sizeof(vfa.str), "%04x:%02x:%02x.%u", vfa.domain, vfa.bus, vfa.slot, vfa.func);
		snprintf(vf, sizeof(vf), "%s", vfa.str);
		sim_make_vf(pf, vf, generation);
		gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/virtfn%u", sim.root, pf, i);
		snprintf(link, sizeof(link), "../%s", vf);
		link_to(link, p);
	}
	gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/sriov_numvfs", sim.root, pf);
	writef(p, "%u\n", n);
	/* The card's SR-IOV capability shows VF Enable (the fixture's capability: put_pf_config()). */
	gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/config", sim.root, pf);
	{
		unsigned char cfg[4096];
		unsigned int pos = c.entry && c.entry->sriov_pos ? c.entry->sriov_pos : 0x100;
		FILE *f = fopen(p, "r");
		size_t got = f ? fread(cfg, 1, sizeof(cfg), f) : 0;

		if (f)
			fclose(f);
		if (got > pos + 8 && (cfg[pos] | cfg[pos + 1] << 8) == 0x10) {
			cfg[pos + 8] |= 1;
			write_bin(p, cfg, got);
		}
	}
	gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/ari_enabled", sim.root, pf);
	writef(p, "1\n");
	/*
	 * sriov-manage's setup_kernel_driver_bindings: every other function on the bus that is not on nvidia is unbound (line 146) and
	 * offered to nvidia, which refuses a function that is no GPU (line 148, ENODEV). The card's HDMI audio is left without a driver.
	 */
	for (unsigned int i = 0; i < c.nfns; i++) {
		if (!c.fns[i].driver[0] || strcmp(c.fns[i].driver, "nvidia") == 0)
			continue;
		gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/driver", sim.root, c.fns[i].bdf.str);
		unlink(p);
	}
}

/* sriov-manage -d pf: remove the VFs of the card and write sriov_numvfs 0. */
static void sim_disable_vfs(const char *pf)
{
	char p[GS_PATH_MAX], real[GS_PATH_MAX], target[GS_PATH_MAX], link[GS_PATH_MAX];

	for (unsigned int i = 0; i < 16; i++) {
		ssize_t n;
		const char *base;

		gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/virtfn%u", sim.root, pf, i);
		if (!realpath(p, real))
			continue;
		n = readlink(p, target, sizeof(target) - 1);
		if (n > 0) {
			target[n] = '\0';
			base = strrchr(target, '/');
			gs_pathf(link, sizeof(link), "%s/bus/pci/devices/%s", sim.root, base ? base + 1 : target);
			unlink(link);
		}
		rm_rf(real);
		unlink(p);
	}
	gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/sriov_numvfs", sim.root, pf);
	writef(p, "0\n");
}

/* The bus part of a BDF: 0000:03. */
static void bus_of(const char *bdf, char *out, size_t len)
{
	const char *colon = strrchr(bdf, ':');

	gs_copy(out, len, bdf);
	if (colon)
		out[(size_t)(colon - bdf)] = '\0';
}

/* A listed device on the bus ("0000:03")? 1 with its name, 0 none. */
static int bus_has_device(const char *bus, char *which, size_t len)
{
	char p[GS_PATH_MAX];
	struct dirent *de;
	DIR *d;

	gs_pathf(p, sizeof(p), "%s/bus/pci/devices", sim.root);
	if (!(d = opendir(p)))
		return 0;
	while ((de = readdir(d))) {
		struct gs_addr a;
		char b[32];

		if (de->d_name[0] == '.' || gs_addr_parse(de->d_name, &a))
			continue;
		bus_of(de->d_name, b, sizeof(b));
		if (strcmp(b, bus) == 0) {
			gs_copy(which, len, de->d_name);
			closedir(d);
			return 1;
		}
	}
	closedir(d);
	return 0;
}

static void sim_udev_add(const char *devdir, const char *bdf);

/* A Blackwell PF's count after a rescan when the card does not show the module's blackwell_vfs (a kernel that does not read the words the module answers): 0 follows the module. */
static unsigned int sim_bw_after;
/* Its first VF offset after a rescan (a layout other than the one the module checked at load): 0 leaves the file as it was. */
static unsigned int sim_bw_offset_after;

/* Restore one stashed device directory, with the injections a rescan applies. */
static void sim_restore(const char *bdf, int is_pf)
{
	char pathfile[GS_PATH_MAX], p[GS_PATH_MAX], q[GS_PATH_MAX], *orig, *drv;
	char modvfs[32] = "4", bdfs[512] = "", bwbdfs[512] = "", bwvfs[32] = "0";

	gs_pathf(pathfile, sizeof(pathfile), "%s/.stash/%s.path", sim.root, bdf);
	orig = slurp(pathfile);
	if (!orig)
		return;
	gs_pathf(q, sizeof(q), "%s/.stash/%s", sim.root, bdf);
	if (rename(q, orig)) {
		free(orig);
		return;
	}
	unlink(pathfile);
	gs_pathf(p, sizeof(p), "%s/.stash/%s.driver", sim.root, bdf);
	drv = slurp(p);
	unlink(p);
	if (drv) {
		drv[strcspn(drv, "\n")] = '\0';
		gs_pathf(p, sizeof(p), "%s/driver", orig);
		if (drv[0] && strcmp(drv, "(none)") != 0) {
			gs_pathf(q, sizeof(q), "../../../../bus/pci/drivers/%s", drv);
			link_to(q, p);
		}
		free(drv);
	}
	/* With nvidia loaded, the driver core binds a rescanned PF that had no driver when it was removed. */
	if (is_pf) {
		gs_pathf(p, sizeof(p), "%s/driver", orig);
		gs_pathf(q, sizeof(q), "%s/module/nvidia", sim.root);
		if (!gs_exists(p) && gs_exists(q)) {
			gs_pathf(q, sizeof(q), "../../../../bus/pci/drivers/nvidia");
			link_to(q, p);
		}
	}
	{
		char rel[GS_PATH_MAX];
		const char *devices = strstr(orig, "/devices/");

		gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s", sim.root, bdf);
		gs_copy(rel, sizeof(rel), devices ? devices + 1 : orig);
		gs_pathf(q, sizeof(q), "../../../%s", rel);
		link_to(q, p);
	}
	if (is_pf && sim.pf_pref_mib)
		put_resource_pref(orig, sim.pf_pref_mib, !sim.zero_vf_bars_after_rescan);
	else
		put_resource(orig, !sim.zero_vf_bars_after_rescan);
	put_config(orig, !sim.msix_hidden_after_rescan, 1);
	gs_pathf(p, sizeof(p), "%s/d3cold_allowed", orig);
	writef(p, "1\n");
	if (!is_pf) {
		free(orig);
		return;
	}
	gs_pathf(p, sizeof(p), "%s/module/%s/parameters/vfs", sim.root, GS_MODULE_NAME);
	{
		char *v = slurp(p);

		if (v) {
			v[strcspn(v, "\n")] = '\0';
			gs_copy(modvfs, sizeof(modvfs), v);
			free(v);
		}
	}
	gs_pathf(p, sizeof(p), "%s/module/%s/parameters/bdfs", sim.root, GS_MODULE_NAME);
	{
		char *v = slurp(p);

		if (v) {
			v[strcspn(v, "\n")] = '\0';
			gs_copy(bdfs, sizeof(bdfs), v);
			free(v);
		}
	}
	/* A Blackwell PF listed in blackwell_bdfs shows the module's blackwell_vfs after a rescan. */
	gs_pathf(p, sizeof(p), "%s/module/%s/parameters/blackwell_bdfs", sim.root, GS_MODULE_NAME);
	{
		char *v = slurp(p);

		if (v) {
			v[strcspn(v, "\n")] = '\0';
			gs_copy(bwbdfs, sizeof(bwbdfs), v);
			free(v);
		}
	}
	gs_pathf(p, sizeof(p), "%s/module/%s/parameters/blackwell_vfs", sim.root, GS_MODULE_NAME);
	{
		char *v = slurp(p);

		if (v) {
			v[strcspn(v, "\n")] = '\0';
			gs_copy(bwvfs, sizeof(bwvfs), v);
			free(v);
		}
	}
	if (!sim.no_sriov_after_rescan && (contains(bdfs, bdf) || contains(bwbdfs, bdf))) {
		char *pfv;

		if (sim_bw_after)
			snprintf(bwvfs, sizeof(bwvfs), "%u", sim_bw_after);
		/* The module's pf_vfs entry of the PF is its count, else the list's. */
		gs_pathf(p, sizeof(p), "%s/module/%s/parameters/pf_vfs", sim.root, GS_MODULE_NAME);
		pfv = slurp(p);
		if (pfv) {
			char key[GS_PATH_MAX], *e;

			snprintf(key, sizeof(key), "%s=", bdf);
			e = strstr(pfv, key);
			if (e && (e == pfv || e[-1] == ',')) {
				unsigned int k = (unsigned int)strtoul(e + strlen(key), NULL, 10);

				snprintf(contains(bwbdfs, bdf) ? bwvfs : modvfs, 32, "%u", k);
			}
			free(pfv);
		}
		gs_pathf(p, sizeof(p), "%s/sriov_totalvfs", orig);
		writef(p, "%s\n", contains(bwbdfs, bdf) ? bwvfs : modvfs);
		if (sim_bw_offset_after) {
			gs_pathf(p, sizeof(p), "%s/sriov_offset", orig);
			writef(p, "%u\n", sim_bw_offset_after);
		}
		gs_pathf(p, sizeof(p), "%s/sriov_numvfs", orig);
		writef(p, "0\n");
		gs_pathf(p, sizeof(p), "%s/ari_enabled", orig);
		writef(p, "1\n");
	} else {
		gs_pathf(p, sizeof(p), "%s/sriov_totalvfs", orig);
		unlink(p);
		gs_pathf(p, sizeof(p), "%s/sriov_numvfs", orig);
		unlink(p);
		gs_pathf(p, sizeof(p), "%s/ari_enabled", orig);
		unlink(p);
	}
	sim_udev_add(orig, bdf);
	/* The firmware framebuffer is not recreated by a rescan. */
	{
		char fw[GS_PATH_MAX], *slash;

		gs_pathf(fw, sizeof(fw), "%s", orig);
		while ((slash = strrchr(fw, '/')) != NULL) {
			char name[64];

			gs_copy(name, sizeof(name), slash + 1);
			if (strncmp(name, "simple-framebuffer.", 19) != 0)
				break;
			rm_rf(fw);
			break;
		}
	}
	free(orig);
}

/* Drop the class devices of a released firmware framebuffer, as kernfs does when its driver goes. */
static void sim_drop_consumers(const char *fwreal)
{
	static const char *const cls[] = { "graphics/fb0", "drm/card0" };
	char p[GS_PATH_MAX], real[PATH_MAX];

	for (size_t i = 0; i < 2; i++) {
		gs_pathf(p, sizeof(p), "%s/class/%s/device", sim.root, cls[i]);
		if (realpath(p, real) && strcmp(real, fwreal) == 0) {
			gs_pathf(p, sizeof(p), "%s/class/%s", sim.root, cls[i]);
			rm_rf(p);
		}
	}
}

/* Add an unrelated device (0000:03:00.2) to the bus of bdf, for the empty-bus check. */
static void sim_add_neighbor(const char *real, const char *bdf)
{
	struct gs_addr a;
	char bridge[GS_PATH_MAX], nb[GS_BDF_STR_SIZE], p[GS_PATH_MAX], q[GS_PATH_MAX], rel[GS_PATH_MAX];
	char *slash;
	const char *devices;

	gs_addr_parse(bdf, &a);
	gs_copy(bridge, sizeof(bridge), real);
	slash = strrchr(bridge, '/');
	if (!slash)
		return;
	*slash = '\0';
	snprintf(nb, sizeof(nb), "%04x:%02x:%02x.2", a.domain, a.bus, a.slot);
	gs_pathf(q, sizeof(q), "%s/%s", bridge, nb);
	gs_pathf(p, sizeof(p), "%s/vendor", q);
	writef(p, "0x8086\n");
	gs_pathf(p, sizeof(p), "%s/device", q);
	writef(p, "0x1234\n");
	gs_pathf(p, sizeof(p), "%s/class", q);
	writef(p, "0x020000\n");
	devices = strstr(q, "/devices/");
	gs_copy(rel, sizeof(rel), devices ? devices + 1 : q);
	gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s", sim.root, nb);
	gs_pathf(q, sizeof(q), "../../../%s", rel);
	link_to(q, p);
}

static int sim_write(const char *path, const char *value);

/* 1 when this write is the one write_timeout names. */
static int sim_timeout_hit(const char *r, const char *value)
{
	return sim.write_timeout && ends_with(r, sim.write_timeout) &&
	       (!sim.write_timeout_value || strcmp(value, sim.write_timeout_value) == 0);
}

/* What on_run or on_write does to the host. */
static void sim_hook(void)
{
	char p[GS_PATH_MAX];

	if (sim.on_mkdir) {
		gs_pathf(p, sizeof(p), "%s/%s", sim.root, sim.on_run_path);
		rm_rf(p);
		gs_mkdir_p(p, 0755);
	} else if (sim.on_run_write) {
		sim_writef(sim.on_run_path, sim.on_run_write);
	} else {
		sim_remove(sim.on_run_path);
	}
}

static int sim_write_impl(const char *path, const char *value)
{
	size_t n = strlen(sim.root);
	const char *r = strncmp(path, sim.root, n) == 0 && path[n] == '/' ? path + n + 1 : path;
	char p[GS_PATH_MAX], q[GS_PATH_MAX], real[PATH_MAX];

	sim_log("W %s %s\n", r, value);
	if (sim.write_fail && ends_with(r, sim.write_fail))
		return -EIO;
	if (!sim.write_timeout_after && sim_timeout_hit(r, value)) {
		sim.write_timeout = NULL;
		return -ETIMEDOUT;
	}
	if (sim.write_lie && ends_with(r, sim.write_lie)) {
		writef(path, "auto\n");
		return 0;
	}
	if (ends_with(r, "/power/control")) {
		writef(path, "%s\n", value);
		if (strcmp(value, "on") == 0 && !sim.sticky_suspend) {
			gs_pathf(p, sizeof(p), "%.*s/runtime_status", (int)(strlen(path) - 8), path);
			writef(p, "active\n");
		} else if (strcmp(value, "auto") == 0) {
			gs_pathf(p, sizeof(p), "%.*s/runtime_status", (int)(strlen(path) - 8), path);
			writef(p, "suspended\n");
		}
		return 0;
	}
	if (ends_with(r, "/nvidia/current_vgpu_type")) {
		/* A sysfs attribute takes the new value whole: "0" written over "942" reads back "0". A type write clears the VF's vgpu_params (measured). */
		writef(path, "%s\n", value);
		gs_pathf(p, sizeof(p), "%.*svgpu_params", (int)(strlen(path) - strlen("current_vgpu_type")), path);
		if (gs_exists(p))
			writef(p, "\n");
		/* A card that holds sim.instances instances of the type: once that many VFs have it, no VF's list offers it (the list is the card's). */
		if (sim_exists("sim.instances") && atoi(value) != 0) {
			char *cap = sim_text("sim.instances"), rel[128];
			unsigned int typed = 0;

			for (unsigned int fn = 4; fn < 8; fn++) {
				char *t;

				snprintf(rel, sizeof(rel), "bus/pci/devices/0000:03:00.%u/nvidia/current_vgpu_type", fn);
				t = sim_exists(rel) ? sim_text(rel) : NULL;
				typed += t && atoi(t) != 0;
				free(t);
			}
			for (unsigned int fn = 4; typed >= (unsigned int)atoi(cap) && fn < 8; fn++) {
				snprintf(rel, sizeof(rel), "bus/pci/devices/0000:03:00.%u/nvidia/creatable_vgpu_types", fn);
				if (sim_exists("sim.types_eio")) {
					/* the manager's answer for a VF with no room is EIO on read; a directory is unreadable the same way */
					char dir[GS_PATH_MAX];

					sim_remove(rel);
					gs_pathf(dir, sizeof(dir), "%s/%s", sim.root, rel);
					gs_mkdir_p(dir, 0755);
				} else {
					sim_writef(rel, "ID    : vGPU Name\n");
				}
			}
			free(cap);
		}
		return 0;
	}
	if (ends_with(r, "/nvidia/vgpu_params")) {
		/* A VM holds the VF: the attribute refuses the write (measured: EPERM). */
		if (sim_exists("sim.frl_busy"))
			return -EPERM;
		/*
		 * NVIDIA's store drops the last byte of the write as if it were the newline (measured: "frame_rate_limiter=0" without one
		 * is stored as "frame_rate_limiter=", which QEMU refuses). Detects a write without "\n".
		 */
		writef(path, "%.*s\n", (int)(*value ? strlen(value) - 1 : 0), value);
		return 0;
	}
	if (strncmp(r, "module/" GS_MODULE_NAME "/parameters/", sizeof("module/" GS_MODULE_NAME "/parameters/") - 1) == 0) {
		/* A module parameter takes the new value whole, without its newline (the module's own set callback). */
		char v[GS_PF_VFS_STR_SIZE + 8];

		gs_copy(v, sizeof(v), value);
		v[strcspn(v, "\n")] = '\0';
		writef(path, "%s\n", v);
		return 0;
	}
	if (ends_with(r, "/unbindLock")) {
		char holder[128];
		int held = 0;

		if (sim.lock_holder && strcmp(sim.lock_holder, "mgr") == 0) {
			held = sim.mgr_active;
		} else if (sim.lock_holder) {
			snprintf(holder, sizeof(holder), "module/%s", sim.lock_holder);
			held = sim_exists(holder);
		}

		writef(path, "%s\n", sim.lock_denied || held ? "0" : value);
		return 0;
	}
	if (strncmp(r, "bus/platform/devices/", 21) == 0 && ends_with(r, "/driver/unbind")) {
		gs_pathf(p, sizeof(p), "%s/bus/platform/devices/%s", sim.root, value);
		if (!realpath(p, real))
			return -ENODEV;
		gs_pathf(q, sizeof(q), "%s/driver", real);
		unlink(q);
		sim_drop_consumers(real);
		return 0;
	}
	if (strcmp(r, "bus/pci/drivers_probe") == 0) {
		/* The kernel offers the device to every driver: the fixture's driver for an audio function is snd_hda_intel; nothing takes another. */
		struct gs_addr a;
		struct gs_card f;

		if (gs_addr_parse(value, &a))
			return -EINVAL;
		gs_card_inspect(sim.root, &a, &f);
		gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s", sim.root, value);
		if (!f.present || !realpath(p, real))
			return -ENODEV;
		if ((f.class_code >> 8) != 0x0403 || f.driver[0])
			return 0;
		gs_pathf(q, sizeof(q), "%s/driver", real);
		gs_pathf(p, sizeof(p), "%s/bus/pci/drivers/snd_hda_intel", sim.root);
		return symlink(p, q) ? -errno : 0;
	}
	if ((strncmp(r, "bus/platform/drivers/", 21) == 0 || strncmp(r, "bus/pci/drivers/", 16) == 0) &&
	    ends_with(r, "/bind")) {
		gs_pathf(p, sizeof(p), "%s/bus/%s/devices/%s", sim.root,
			 strncmp(r, "bus/platform/", 13) == 0 ? "platform" : "pci", value);
		if (!realpath(p, real))
			return -ENODEV;
		gs_pathf(q, sizeof(q), "%s/driver", real);
		gs_pathf(p, sizeof(p), "%.*s", (int)(strlen(path) - 5), path);
		if (symlink(p, q))
			return -errno;
		return 0;
	}
	if (strncmp(r, "bus/pci/drivers/", 16) == 0 && ends_with(r, "/unbind")) {
		gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/driver", sim.root, value);
		if (unlink(p))
			return -errno;
		/* The driver's own entry for a GPU goes when the GPU is unbound (when the simulator made it). */
		gs_pathf(p, sizeof(p), "%s/driver/nvidia/gpus/%s/information", sim.proc, value);
		if (sim.gpu_info)
			unlink(p);
		return 0;
	}
	if (strncmp(r, "bus/pci/devices/", 16) == 0 && ends_with(r, "/driver/unbind")) {
		gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/driver", sim.root, value);
		return unlink(p) ? -errno : 0;
	}
	if (strncmp(r, "bus/pci/devices/", 16) == 0 && ends_with(r, "/remove")) {
		char bdf[32], drv[64] = "(none)";
		char dlink[GS_PATH_MAX], target[GS_PATH_MAX];
		struct gs_addr a;
		ssize_t m;

		gs_copy(bdf, sizeof(bdf), r + 16);
		*strchr(bdf, '/') = '\0';
		gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s", sim.root, bdf);
		if (!realpath(p, real))
			return -ENODEV;
		if (sim.keep_removed)
			return 0;
		if (gs_addr_parse(bdf, &a))
			return -EINVAL;
		gs_pathf(dlink, sizeof(dlink), "%s/driver", real);
		m = readlink(dlink, target, sizeof(target) - 1);
		if (m > 0) {
			const char *base;

			target[m] = '\0';
			base = strrchr(target, '/');
			gs_copy(drv, sizeof(drv), base ? base + 1 : target);
		}
		gs_pathf(q, sizeof(q), "%s/.stash/%s.driver", sim.root, bdf);
		writef(q, "%s\n", drv);
		gs_pathf(q, sizeof(q), "%s/.stash/%s.path", sim.root, bdf);
		writef(q, "%s", real);
		gs_pathf(q, sizeof(q), "%s/.stash/%s", sim.root, bdf);
		if (rename(real, q))
			return -errno;
		unlink(p);
		if (sim.neighbor_on_bus && a.func == 0)
			sim_add_neighbor(real, bdf);
		return 0;
	}
	if (ends_with(r, "/rescan")) {
		char bus[32], which[32];
		char *prefix = strstr(r, "/pci_bus/");

		if (prefix) {
			gs_copy(bus, sizeof(bus), prefix + strlen("/pci_bus/"));
			*strchr(bus, '/') = '\0';
		} else {
			bus[0] = '\0';
		}
		if (bus_has_device(bus, which, sizeof(which))) {
			sim_log("rescan skipped: %s still on bus %s\n", which, bus);
			return 0;
		}
		{
			struct dirent *de;
			DIR *d;
			char stash[GS_PATH_MAX];
			char names[32][32];
			unsigned int k = 0;
			char brd[GS_PATH_MAX], pc[16] = "", *bat = strstr(r, "/pci_bus/");
			int pf_lost;

			/* A port that is not awake when the rescan runs loses the card (measured); suspend_before_rescan is the port going to sleep at that moment. */
			gs_copy(brd, sizeof(brd), r);
			if (bat)
				brd[bat - r] = '\0';
			gs_pathf(p, sizeof(p), "%s/%s/power/control", sim.root, brd);
			if (sim.suspend_before_rescan)
				writef(p, "auto\n");
			pf_lost = !gs_read_attr(p, pc, sizeof(pc)) && strcmp(pc, "on") != 0;
			gs_pathf(stash, sizeof(stash), "%s/.stash", sim.root);
			d = opendir(stash);
			while (d && (de = readdir(d)) && k < 32)
				if (de->d_name[0] != '.' && !ends_with(de->d_name, ".path") &&
				    !ends_with(de->d_name, ".driver"))
					gs_copy(names[k++], sizeof(names[0]), de->d_name);
			if (d)
				closedir(d);
			for (unsigned int i = 0; i < k; i++) {
				struct gs_addr a;
				char b[32];

				if (gs_addr_parse(names[i], &a) || (pf_lost && a.func == 0))
					continue;
				bus_of(names[i], b, sizeof(b));
				if (strcmp(b, bus) == 0) {
					sim_restore(names[i], a.func == 0);
					if (a.func == 0 && sim.pf_auto_after_rescan) {
						gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/power/control", sim.root, names[i]);
						writef(p, "auto\n");
						gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/power/runtime_status", sim.root, names[i]);
						writef(p, "suspended\n");
					}
				}
			}
			if (sim.grow_windows) {
				char res[GS_PATH_MAX], *at = strstr(r, "/pci_bus/");

				gs_pathf(res, sizeof(res), "%s", r);
				if (at)
					res[at - r] = '\0';
				gs_pathf(p, sizeof(p), "%s/%s/resource", sim.root, res);
				if (sim.grow_pref_mib)
					writef(p, "0x0000000000001000 0x0000000000001fff 0x0000000000000101\n"
						  "0x0000000090000000 0x0000000091ffffff 0x0000000000000200\n"
						  "0x0000003800000000 0x%016llx 0x0000000000002200\n",
					       0x3800000000ull + ((unsigned long long)sim.grow_pref_mib << 20) - 1);
				else
					writef(p, "0x0000000000001000 0x0000000000001fff 0x0000000000000101\n"
						  "0x0000000090000000 0x0000000091ffffff 0x0000000000000200\n"
						  "0x0000000380000000 0x00000003d9ffffff 0x0000000000002200\n");
			}
		}
		return 0;
	}
	return gs_write_attr(path, value);
}

/* What a module needs loaded first, among NVIDIA's modules; at most two, NULL where there is none. */
static const char *sim_dep(const char *name, unsigned int k)
{
	static const char *const deps[][3] = { { "nvidia_drm", "nvidia_modeset", "nvidia" }, { "nvidia_modeset", "nvidia", NULL },
					       { "nvidia_uvm", "nvidia", NULL } };

	for (size_t i = 0; i < sizeof(deps) / sizeof(deps[0]); i++)
		if (strcmp(name, deps[i][0]) == 0)
			return k < 2 ? deps[i][1 + k] : NULL;
	return NULL;
}

static int sim_refcnt(const char *name)
{
	char p[GS_PATH_MAX], *text;
	int v;

	gs_pathf(p, sizeof(p), "%s/module/%s/refcnt", sim.root, name);
	if (!(text = slurp(p)))
		return 0;
	v = atoi(text);
	free(text);
	return v;
}

static void sim_add_refcnt(const char *name, int by)
{
	char p[GS_PATH_MAX];
	int v = sim_refcnt(name) + by;

	gs_pathf(p, sizeof(p), "%s/module/%s/refcnt", sim.root, name);
	writef(p, "%d\n", v < 0 ? 0 : v);
}

/* Every PCI device: fn(real directory, bdf). */
static void sim_each_device(void (*fn)(const char *dir, const char *bdf))
{
	char p[GS_PATH_MAX], real[PATH_MAX];
	struct dirent *de;
	DIR *d;

	gs_pathf(p, sizeof(p), "%s/bus/pci/devices", sim.root);
	if (!(d = opendir(p)))
		return;
	while ((de = readdir(d))) {
		if (de->d_name[0] == '.')
			continue;
		gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s", sim.root, de->d_name);
		if (realpath(p, real))
			fn(real, de->d_name);
	}
	closedir(d);
}

/* nvidia is gone: the devices it drove have no driver. */
static void sim_nvidia_release(const char *dir, const char *bdf)
{
	char p[GS_PATH_MAX], target[GS_PATH_MAX];
	ssize_t n;

	(void)bdf;
	gs_pathf(p, sizeof(p), "%s/driver", dir);
	n = readlink(p, target, sizeof(target) - 1);
	if (n > 0 && (target[n] = '\0', ends_with(target, "/nvidia")))
		unlink(p);
}

/* nvidia is loaded: it binds each NVIDIA display PF that has no driver and lists it under /proc. */
static void sim_nvidia_claim(const char *dir, const char *bdf)
{
	char p[GS_PATH_MAX], q[GS_PATH_MAX], *vendor, *class;
	int ours;

	gs_pathf(p, sizeof(p), "%s/vendor", dir);
	vendor = slurp(p);
	gs_pathf(p, sizeof(p), "%s/class", dir);
	class = slurp(p);
	ours = vendor && class && strtoul(vendor, NULL, 16) == 0x10de && (strtoul(class, NULL, 16) >> 16) == 0x03;
	free(vendor);
	free(class);
	gs_pathf(p, sizeof(p), "%s/physfn", dir);
	gs_pathf(q, sizeof(q), "%s/driver", dir);
	if (!ours || gs_exists(p) || lstat(q, &(struct stat){ 0 }) == 0)
		return;
	/* A driver_override names the only driver the PCI core offers the device to. */
	{
		char *ov;
		int other;

		gs_pathf(p, sizeof(p), "%s/driver_override", dir);
		ov = slurp(p);
		other = ov && ov[0] && ov[0] != '\n' && strncmp(ov, "(null)", 6) != 0 && strncmp(ov, "nvidia\n", 7) != 0 &&
			strcmp(ov, "nvidia") != 0;
		free(ov);
		if (other)
			return;
	}
	gs_pathf(p, sizeof(p), "%s/bus/pci/drivers/nvidia", sim.root);
	gs_mkdir_p(p, 0755);
	if (symlink(p, q))
		return;
	gs_pathf(p, sizeof(p), "%s/driver/nvidia/gpus/%s/unbindLock", sim.proc, bdf);
	if (!gs_exists(p))
		writef(p, "0\n");
	if (sim.gpu_info) {
		gs_pathf(p, sizeof(p), "%s/driver/nvidia/gpus/%s/information", sim.proc, bdf);
		writef(p, "Model: \t\t NVIDIA test GPU\nBus Location: \t %s\nDevice Minor: \t %lu\n", bdf, strtoul(bdf + 5, NULL, 16));
	}
}

/*
 * A loaded module as sysfs shows it: the directory, its holders and a refcount. What it depends on
 * is loaded with it and lists it as a holder. Calling this for a loaded module changes nothing, so
 * a fixture may write a refcount of its own afterwards. nvidia starts with one reference, for a
 * program that has the driver open; see sim_core_unused().
 */
static void sim_module(const char *name)
{
	char p[GS_PATH_MAX];
	const char *dep;

	gs_pathf(p, sizeof(p), "%s/module/%s/holders", sim.root, name);
	gs_mkdir_p(p, 0755);
	gs_pathf(p, sizeof(p), "%s/module/%s/refcnt", sim.root, name);
	if (!gs_exists(p))
		writef(p, "%d\n", strcmp(name, "nvidia") == 0 ? 1 : 0);
	for (unsigned int k = 0; (dep = sim_dep(name, k)); k++) {
		sim_module(dep);
		gs_pathf(p, sizeof(p), "%s/module/%s/holders/%s", sim.root, dep, name);
		if (!gs_exists(p)) {
			writef(p, "%s", "");
			sim_add_refcnt(dep, 1);
		}
	}
}

/* What loading nvidia does besides appearing under /sys/module: its /proc tree is back and it binds the GPUs. */
static void sim_nvidia_up(void)
{
	char p[GS_PATH_MAX], q[GS_PATH_MAX];

	gs_pathf(p, sizeof(p), "%s/.stash/proc-driver-nvidia", sim.root);
	if (gs_exists(p)) {
		gs_pathf(q, sizeof(q), "%s/driver/nvidia", sim.proc);
		rm_rf(q);
		if (rename(p, q))
			die(q);
	}
	sim_each_device(sim_nvidia_claim);
}

/* 1: every load of nvidia starts with no program holding it (a test of an activation that unloads nvidia again). */
static int sim_nvidia_free;

/* No program has nvidia open: only the modules on top of it hold it. */
static void sim_core_unused(void)
{
	sim_add_refcnt("nvidia", -1);
}

/* rmmod: 0, or 1 while another module holds this one or its refcount is not 0. */
static int sim_unload(const char *name)
{
	char p[GS_PATH_MAX], q[GS_PATH_MAX];
	const char *dep;
	struct dirent *de;
	int held = 0;
	DIR *d;

	gs_pathf(p, sizeof(p), "%s/module/%s", sim.root, name);
	if (!gs_exists(p))
		return 1;
	gs_pathf(p, sizeof(p), "%s/module/%s/holders", sim.root, name);
	if ((d = opendir(p))) {
		while ((de = readdir(d)))
			held |= de->d_name[0] != '.';
		closedir(d);
	}
	if (held || sim_refcnt(name) > 0)
		return 1;
	if (sim.lp_busy && strcmp(name, GS_MODULE_NAME) == 0)
		return 1; /* a livepatch module that was enabled stays in use (measured: rmmod refuses it) */
	for (unsigned int k = 0; (dep = sim_dep(name, k)); k++) {
		gs_pathf(p, sizeof(p), "%s/module/%s/holders/%s", sim.root, dep, name);
		if (gs_exists(p)) {
			unlink(p);
			sim_add_refcnt(dep, -1);
		}
	}
	gs_pathf(p, sizeof(p), "%s/module/%s", sim.root, name);
	rm_rf(p);
	if (strcmp(name, GS_MODULE_NAME) == 0) {
		/* The kernel drops the livepatch's own directory with the module. */
		gs_pathf(p, sizeof(p), "%s/kernel/livepatch/%s", sim.root, name);
		rm_rf(p);
	}
	if (strcmp(name, "nvidia") == 0) {
		sim_each_device(sim_nvidia_release);
		gs_pathf(p, sizeof(p), "%s/driver/nvidia", sim.proc);
		gs_pathf(q, sizeof(q), "%s/.stash/proc-driver-nvidia", sim.root);
		rm_rf(q);
		gs_pathf(q, sizeof(q), "%s/.stash", sim.root);
		gs_mkdir_p(q, 0755);
		gs_pathf(q, sizeof(q), "%s/.stash/proc-driver-nvidia", sim.root);
		if (gs_exists(p) && rename(p, q))
			die(q);
		/* Its claim on the card's BAR goes with it. */
		gs_pathf(p, sizeof(p), "%s/iomem", sim.proc);
		{
			char *text = slurp(p), *out = text ? calloc(1, strlen(text) + 1) : NULL, *line, *save = NULL;

			for (line = text ? strtok_r(text, "\n", &save) : NULL; out && line; line = strtok_r(NULL, "\n", &save))
				if (!ends_with(line, " : nvidia"))
					sprintf(out + strlen(out), "%s\n", line);
			if (out)
				writef(p, "%s", out);
			free(out);
			free(text);
		}
	}
	return 0;
}

/* One line of the *.conf files in dir matches: fn(line, arg) returned 1. */
static int sim_conf_any(const char *dir, int (*fn)(const char *line, const char *arg), const char *arg)
{
	char p[GS_PATH_MAX], *text, *line, *save = NULL;
	struct dirent *de;
	int hit = 0;
	DIR *d;

	if (!(d = opendir(dir)))
		return 0;
	while (!hit && (de = readdir(d))) {
		if (!ends_with(de->d_name, ".conf"))
			continue;
		gs_pathf(p, sizeof(p), "%s/%s", dir, de->d_name);
		if (!(text = slurp(p)))
			continue;
		for (line = strtok_r(text, "\n", &save); line && !hit; line = strtok_r(NULL, "\n", &save))
			hit = fn(line, arg);
		free(text);
	}
	closedir(d);
	return hit;
}

static int sim_modprobe_dirs(int (*fn)(const char *line, const char *arg), const char *arg)
{
	char p[GS_PATH_MAX];

	gs_pathf(p, sizeof(p), "%s/etc/modprobe.d", sim.root);
	if (sim_conf_any(p, fn, arg))
		return 1;
	gs_pathf(p, sizeof(p), "%s/../modprobe.d", sim.run);
	return sim_conf_any(p, fn, arg);
}

/* `install NAME /bin/false`: modprobe runs that command instead of loading NAME, and it fails. */
static int line_install_false(const char *line, const char *name)
{
	char mod[64] = "", cmd[64] = "";

	return sscanf(line, "install %63s %63s", mod, cmd) == 2 && strcmp(mod, name) == 0 && strcmp(cmd, "/bin/false") == 0;
}

/* `alias PATTERN off`: the alias no longer resolves to a module. */
static int line_alias_off(const char *line, const char *modalias)
{
	char pattern[160] = "", target[64] = "";

	return sscanf(line, "alias %159s %63s", pattern, target) == 2 && strcmp(target, "off") == 0 &&
	       fnmatch(pattern, modalias, 0) == 0;
}

/* The boolean parameters of the modules: sysfs prints Y or N for them, whatever was passed. */
static int sim_param_bool(const char *module, const char *param, size_t len)
{
	static const char *const bools[][2] = { { GS_MODULE_NAME, "ari" }, { GS_MODULE_NAME, "msix" },
						{ "nvidia_drm", "modeset" }, { "nvidia_drm", "fbdev" } };

	for (size_t k = 0; k < sizeof(bools) / sizeof(bools[0]); k++)
		if (strcmp(module, bools[k][0]) == 0 && strlen(bools[k][1]) == len && strncmp(param, bools[k][1], len) == 0)
			return 1;
	return 0;
}

/* Create module/name with the parameters of a modprobe argv. */
static void sim_load(const char *name, const char *const argv[], unsigned int from)
{
	char p[GS_PATH_MAX];
	int had_core;

	gs_pathf(p, sizeof(p), "%s/module/nvidia", sim.root);
	had_core = gs_exists(p);
	sim_module(name);
	if (!had_core && gs_exists(p)) {
		sim_nvidia_up();
		if (sim_nvidia_free)
			sim_core_unused();
	}
	if (strcmp(name, GS_MODULE_NAME) == 0) {
		/* A loaded livepatch module enables itself and finishes its transition. */
		gs_pathf(p, sizeof(p), "%s/kernel/livepatch/%s/enabled", sim.root, name);
		writef(p, "1\n");
		gs_pathf(p, sizeof(p), "%s/kernel/livepatch/%s/transition", sim.root, name);
		writef(p, "0\n");
	}
	for (unsigned int i = from; argv[i]; i++) {
		const char *eq = strchr(argv[i], '=');

		if (!eq)
			continue;
		gs_pathf(p, sizeof(p), "%s/module/%s/parameters/%.*s", sim.root, name, (int)(eq - argv[i]), argv[i]);
		if (sim_param_bool(name, argv[i], (size_t)(eq - argv[i])) && (strcmp(eq + 1, "1") == 0 || strcmp(eq + 1, "0") == 0))
			writef(p, "%s\n", strcmp(eq + 1, "1") == 0 ? "Y" : "N");
		else
			writef(p, "%s\n", eq + 1);
	}
	if (strcmp(name, "nvidia_drm") == 0 && sim.display_pf[0]) {
		gs_pathf(p, sizeof(p), "%s/class/drm/card0", sim.root);
		rm_rf(p);
		gs_mkdir_p(p, 0755);
		gs_pathf(p, sizeof(p), "%s/class/drm/card0/device", sim.root);
		{
			char target[GS_PATH_MAX];

			gs_pathf(target, sizeof(target), "../../../bus/pci/devices/%s", sim.display_pf);
			link_to(target, p);
		}
	}
}

/*
 * udev's part when an NVIDIA display device appears: its class alias resolves to nvidia_drm, and
 * udev inserts that module and what it needs. It does not go through modprobe's `install` and
 * `blacklist` rules; only an `alias <pattern> off` line makes the alias resolve to nothing. The
 * module then has its built-in defaults, not the options activation passes.
 */
static void sim_udev_add(const char *devdir, const char *bdf)
{
	static const char *const none[] = { NULL };
	char p[GS_PATH_MAX], modalias[160], *vendor, *device, *class;
	unsigned int v = 0, dev = 0, cls = 0;

	if (!sim.udev)
		return;
	gs_pathf(p, sizeof(p), "%s/vendor", devdir);
	vendor = slurp(p);
	gs_pathf(p, sizeof(p), "%s/device", devdir);
	device = slurp(p);
	gs_pathf(p, sizeof(p), "%s/class", devdir);
	class = slurp(p);
	if (vendor && device && class) {
		v = (unsigned int)strtoul(vendor, NULL, 16);
		dev = (unsigned int)strtoul(device, NULL, 16);
		cls = (unsigned int)strtoul(class, NULL, 16);
	}
	free(vendor);
	free(device);
	free(class);
	if (v != 0x10de || (cls >> 16) != 0x03)
		return;
	snprintf(modalias, sizeof(modalias), "pci:v%08Xd%08Xsv00000000sd00000000bc%02Xsc%02Xi%02X", v, dev, cls >> 16,
		 (cls >> 8) & 0xff, cls & 0xff);
	if (sim_modprobe_dirs(line_alias_off, modalias))
		return;
	sim_log("U udev loads nvidia_drm for %s\n", bdf);
	sim_load("nvidia_drm", none, 0);
}

/* A restart of either vGPU daemon drops every vGPU type (reported on hardware: a rerun left the types at 0). */
static void sim_clear_types(void)
{
	char p[GS_PATH_MAX];
	struct dirent *de;
	DIR *d;

	gs_pathf(p, sizeof(p), "%s/bus/pci/devices", sim.root);
	if (!(d = opendir(p)))
		return;
	while ((de = readdir(d))) {
		if (de->d_name[0] == '.')
			continue;
		gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/physfn", sim.root, de->d_name);
		if (!gs_exists(p))
			continue;
		gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/nvidia/current_vgpu_type", sim.root, de->d_name);
		if (gs_exists(p))
			writef(p, "0\n");
	}
	closedir(d);
}

static int sim_run_impl(const char *const argv[])
{
	char line[1024], p[GS_PATH_MAX];
	unsigned int n = 0;

	while (argv[n])
		n++;
	joined(argv, line, sizeof(line));
	sim_log("R %s\n", line);
	if (sim.run_timeout && strstr(line, sim.run_timeout)) {
		sim.run_timeout = NULL;
		return -ETIMEDOUT;
	}
	if (sim.run_fail && strstr(line, sim.run_fail)) {
		if (sim.run_fail_n && --sim.run_fail_n == 0)
			sim.run_fail = NULL;
		return 1;
	}
	if (strcmp(argv[0], "udevadm") == 0 && n > 1 && strcmp(argv[1], "settle") == 0)
		return sim.settle_fail == 2 ? -ENOENT : sim.settle_fail ? 1 : 0;
	if (ends_with(argv[0], "sriov-manage") && argv[1] && strcmp(argv[1], "-e") == 0) {
		char *block;

		/* What the enable-window module block holds while the VFs are enabled, for the tests to read. */
		gs_pathf(p, sizeof(p), "%s/../modprobe.d/zz-geforce-sriov-enable.conf", sim.run);
		if ((block = slurp(p))) {
			sim_writef("sim.block", block);
			free(block);
		}
		sim_enable_vfs(argv[2]);
		return 0;
	}
	if (ends_with(argv[0], "sriov-manage") && argv[1] && strcmp(argv[1], "-d") == 0) {
		sim_disable_vfs(argv[2]);
		return 0;
	}
	if (strcmp(argv[0], "systemctl") == 0 && n > 1) {
		const char *verb = argv[1], *unit = argv[n - 1];

		if (strcmp(verb, "is-active") == 0) {
			if (sim.is_active_delay_ms)
				gs_sleep_ms((unsigned int)sim.is_active_delay_ms);
			return systemctl_is_active(unit) ? 0 : 3;
		}
		if (strcmp(verb, "restart") == 0 && strcmp(unit, "nvidia-vgpu-mgr.service") == 0) {
			sim.mgr_active = !sim.mgr_stays_down;
			sim_clear_types();
			return 0;
		}
		if (strcmp(verb, "restart") == 0 && strcmp(unit, "nvidia-vgpud.service") == 0) {
			sim_clear_types();
			return 0;
		}
		if ((strcmp(verb, "stop") == 0 || strcmp(verb, "start") == 0) &&
		    strncmp(unit, "display-manager", 15) == 0) {
			sim.manager_active = strcmp(verb, "stop") != 0 && !sim.dm_start_skipped;
			return 0;
		}
		return 0;
	}
	/* NVIDIA's node maker, as its source reads: -c minors are UVM's base minor after -u, and 255 is nvidiactl. */
	if (strcmp(argv[0], "nvidia-modprobe") == 0) {
		int uvm = 0;

		if (sim.no_nvidia_modprobe)
			return -ENOENT;
		for (unsigned int i = 1; i < n; i++)
			uvm |= strcmp(argv[i], "-u") == 0;
		for (unsigned int i = 1; i < n; i++) {
			char rel[128];

			if (strcmp(argv[i], "-m") == 0) {
				sim_writef("dev/nvidia-modeset", "");
			} else if (strcmp(argv[i], "-c") == 0 && i + 1 < n) {
				if (uvm) {
					sim_writef("dev/nvidia-uvm", "");
					sim_writef("dev/nvidia-uvm-tools", "");
				} else if (strcmp(argv[i + 1], "255") == 0) {
					sim_writef("dev/nvidiactl", "");
				} else {
					snprintf(rel, sizeof(rel), "dev/nvidia%s", argv[i + 1]);
					sim_writef(rel, "");
				}
				i++;
			} else if (strcmp(argv[i], "-f") == 0 && i + 1 < n) {
				char *cap = slurp(argv[i + 1]);
				const char *minor = cap ? strstr(cap, "DeviceFileMinor: ") : NULL;

				if (!minor) {
					free(cap);
					return 1;
				}
				snprintf(rel, sizeof(rel), "dev/nvidia-caps/nvidia-cap%d", atoi(minor + 17));
				sim_writef(rel, "");
				free(cap);
				i++;
			}
		}
		return 0;
	}
	if (strcmp(argv[0], "rmmod") == 0 && n >= 2)
		return sim_unload(argv[1]);
	if (strcmp(argv[0], "modprobe") == 0 && n >= 2) {
		if (strcmp(argv[1], "--ignore-install") == 0 && n >= 3) {
			sim_load(argv[2], argv, 3);
			return 0;
		}
		if (strcmp(argv[1], "-r") == 0 && n >= 3)
			return sim_unload(argv[2]);
		if (sim_modprobe_dirs(line_install_false, argv[1]))
			return 1;
		sim_load(argv[1], argv, 2);
		return 0;
	}
	return 0;
}

static int sim_run(const char *const argv[])
{
	char line[1024];
	int r = sim_run_impl(argv);

	joined(argv, line, sizeof(line));
	if (sim.on_run && strstr(line, sim.on_run))
		sim_hook();
	if (sim.run_noisy && strstr(line, sim.run_noisy) && r == 0)
		return 1;
	return r;
}

static int sim_write(const char *path, const char *value)
{
	size_t n = strlen(sim.root);
	const char *rel = strncmp(path, sim.root, n) == 0 && path[n] == '/' ? path + n + 1 : path;
	int late = sim.write_timeout_after && sim_timeout_hit(rel, value), r;

	if (late)
		sim.write_timeout = NULL;
	r = sim_write_impl(path, value);
	if (sim.on_write && ends_with(rel, sim.on_write))
		sim_hook();
	return late ? -ETIMEDOUT : r;
}

/* The card nvidia-smi names with -i ("00000000:03:00.0"), by its sysfs device file: its generation, or -1. */
static int sim_smi_generation(const char *const argv[])
{
	unsigned int d, b, s, f;
	char rel[96], *text;
	const struct gs_device *e;

	for (unsigned int i = 1; argv[i]; i++) {
		if (strcmp(argv[i - 1], "-i") != 0 || sscanf(argv[i], "%x:%x:%x.%x", &d, &b, &s, &f) != 4)
			continue;
		snprintf(rel, sizeof(rel), "bus/pci/devices/%04x:%02x:%02x.%x/device", d, b, s, f);
		if (!(text = sim_text(rel)))
			return -1;
		e = gs_device_lookup((unsigned short)strtoul(text, NULL, 16));
		free(text);
		return e ? (int)e->generation : -1;
	}
	return -1;
}

/* A card without sim.types or sim.no_table: nvidia-smi answers with sim_card_table() and SIM_CARD_MIB (sim_card_record()). */
static int sim_default_table(const char *const argv[], char *out, size_t len)
{
	int g = sim_smi_generation(argv);

	if (g < 0 || sim_exists("sim.no_table"))
		return -1;
	if (argv[1] && strcmp(argv[1], "vgpu") == 0)
		sim_card_table((unsigned int)g, out, len);
	else
		snprintf(out, len, "%u\n", SIM_CARD_MIB);
	return 0;
}

/* nvidia-smi answers with the fixture's nvidia-smi.out; without it, nvidia-smi is not installed. */
static int sim_capture(const char *const argv[], char *out, size_t len)
{
	char line[1024], p[GS_PATH_MAX], *text;

	joined(argv, line, sizeof(line));
	sim_log("R %s\n", line);
	out[0] = '\0';
	if (strcmp(argv[0], "journalctl") == 0) {
		if (sim.vgpud_journal)
			snprintf(out, len, "%s\n", sim.vgpud_journal);
		return 0;
	}
	if (sim.capture_timeout && strstr(line, sim.capture_timeout)) {
		sim.capture_timeout = NULL;
		return -ETIMEDOUT;
	}
	/*
	 * `systemctl is-enabled UNIT`: the state word of the line "UNIT STATE" in sim.units (a bare "UNIT" is enabled), else disabled. The exit
	 * status is systemd's: 0 for enabled, enabled-runtime, static and indirect, 1 for the others, so only the word tells enabled from static.
	 */
	if (strcmp(argv[0], "systemctl") == 0 && argv[1] && strcmp(argv[1], "is-enabled") == 0 && argv[2]) {
		char state[32] = "disabled";
		size_t k = strlen(argv[2]);

		if ((text = sim_text("sim.units"))) {
			for (char *l = strtok(text, "\n"); l; l = strtok(NULL, "\n"))
				if (strncmp(l, argv[2], k) == 0 && (l[k] == '\0' || l[k] == ' '))
					snprintf(state, sizeof(state), "%s", l[k] ? l + k + 1 : "enabled");
			free(text);
		}
		snprintf(out, len, "%s\n", state);
		return !strcmp(state, "enabled") || !strcmp(state, "enabled-runtime") || !strcmp(state, "static") || !strcmp(state, "indirect") ? 0 : 1;
	}
	/* NVIDIA's management library cannot read the GPUs: every nvidia-smi prints the file sim.nvml_fail and exits 9, as NVML's errors do. */
	if (strcmp(argv[0], "nvidia-smi") == 0 && (text = sim_text("sim.nvml_fail"))) {
		gs_copy(out, len, text);
		free(text);
		return 9;
	}
	if (strcmp(argv[0], "nvidia-smi") == 0 && argv[1] && strcmp(argv[1], "-q") == 0) {
		/* mixed-size mode: the file sim.shm holds 1 once `vgpu -shm 1` was accepted (volatile: a reload or a boot removes it) */
		text = sim_text("sim.shm");
		snprintf(out, len, "GPU 00000000:03:00.0\n    vGPU Heterogeneous Mode           : %s\n", text && atoi(text) == 1 ? "Enabled" : "Disabled");
		free(text);
		return 0;
	}
	if (strcmp(argv[0], "nvidia-smi") == 0 && argv[1] && strcmp(argv[1], "vgpu") == 0) {
		/* the card's type table: the file sim.types is what `vgpu -c -v` prints; without it nothing answers */
		if (argv[2] && strcmp(argv[2], "-c") == 0) {
			if (!(text = sim_text("sim.types")))
				return sim_default_table(argv, out, len);
			gs_copy(out, len, text);
			free(text);
			return 0;
		}
		/* the types NVIDIA's daemon published for the card: the file sim.supported is what `vgpu -s -v` prints; without it nothing answers */
		if (argv[2] && strcmp(argv[2], "-s") == 0) {
			if (!(text = sim_text("sim.supported")))
				return -1;
			gs_copy(out, len, text);
			free(text);
			return 0;
		}
		for (unsigned int i = 2; argv[i]; i++) {
			if (strcmp(argv[i], "-shm") == 0 && argv[i + 1]) {
				if (sim_exists("sim.shm_refuse"))
					return 1;
				/* As NVIDIA's tool does (measured): refused while any VF of the card carries a type. */
				for (unsigned int fn = 1; fn < 8; fn++) {
					char rel[128];

					snprintf(rel, sizeof(rel), "bus/pci/devices/0000:03:00.%u/nvidia/current_vgpu_type", fn);
					if ((text = sim_text(rel))) {
						int typed = atoi(text) != 0;

						free(text);
						if (typed) {
							snprintf(out, len, "Unable to set the heterogeneous mode: In use by another client.\n");
							return 1;
						}
					}
				}
				sim_writef("sim.shm", argv[i + 1]);
				return 0;
			}
		}
		if (argv[2] && strcmp(argv[2], "set-scheduler-state") == 0) {
			if (sim.sched_refuse) {
				snprintf(out, len, "Unable to set the vGPU scheduler state on GPU \"00000000:03:00.0\".\n");
				return 3;
			}
			for (unsigned int i = 3; argv[i] && argv[i + 1]; i++)
				if (strcmp(argv[i], "-p") == 0 && !sim.sched_stuck)
					sim_writef("sim.sched", argv[i + 1]);
			return 0;
		}
		text = sim_text("sim.sched");
		snprintf(out, len, "GPU 00000000:03:00.0\n    Active vGPUs                          : 0\n    Scheduler Policy                      : %s\n",
			 text && atoi(text) == 2 ? "Equal Share" : text && atoi(text) == 3 ? "Fixed Share" : "Best Effort");
		free(text);
		return 0;
	}
	gs_pathf(p, sizeof(p), "%s/nvidia-smi.out", sim.root);
	if (strcmp(argv[0], "nvidia-smi") == 0 && !gs_exists(p) && !sim_exists("sim.types") && argv[1] && strcmp(argv[1], "-i") == 0 && argv[3] &&
	    strcmp(argv[3], "--query-gpu=memory.total") == 0)
		return sim_default_table(argv, out, len);
	if (strcmp(argv[0], "nvidia-smi") != 0 || !(text = slurp(p)))
		return -1;
	gs_copy(out, len, text);
	free(text);
	return 0;
}

static int sim_write_deadline(const struct gs_host *h, const char *path, const char *value, unsigned int ms)
{
	(void)h;
	(void)ms;
	return sim_write(path, value);
}

static int sim_run_deadline(const struct gs_host *h, const char *const argv[], unsigned int ms)
{
	(void)h;
	(void)ms;
	return sim_run(argv);
}

/* An open of a node: it must exist; open_fail names a node whose open the driver refuses. */
static int sim_open_node(const struct gs_host *h, const char *path, unsigned int ms)
{
	(void)h;
	(void)ms;
	sim_log("O %s\n", path + strlen(sim.root));
	if (access(path, F_OK))
		return -ENOENT;
	if (sim.open_fail && ends_with(path, sim.open_fail))
		return sim.open_err;
	return 0;
}

/* The simulated host's programs are the simulator's own; a test can still report one as missing. */
static int sim_prereq(const struct gs_config *cfg, char *why, size_t len)
{
	if (!sim.prereq_missing)
		return 0;
	return snprintf(why, len, "%.300s: No such file or directory (install NVIDIA's vGPU host driver)", cfg->sriov_manage), -1;
}

static struct gs_host sim_host(void)
{
	struct gs_host h;

	memset(&h, 0, sizeof(h));
	h.sys = sim.root;
	h.proc = sim.proc;
	h.state_dir = sim.state;
	h.run_dir = sim.run;
	h.write_attr = sim_write;
	h.run = sim_run;
	h.capture = sim_capture;
	h.write_attr_deadline = sim_write_deadline;
	h.run_deadline = sim_run_deadline;
	h.open_node = sim_open_node;
	h.root = sim.root;
	h.enable_prereq = sim_prereq;
	return h;
}

/* fn against the simulated host in a child; returns its exit status and output. */
typedef int (*host_fn)(void);

static int run_host(host_fn fn, char **out)
{
	int pipefd[2];
	pid_t pid;

	if (pipe(pipefd))
		die("pipe");
	pid = fork();
	if (pid < 0)
		die("fork");
	if (pid == 0) {
		int rc;

		dup2(pipefd[1], 1);
		dup2(pipefd[1], 2);
		close(pipefd[0]);
		rc = fn();
		fflush(stdout);
		fflush(stderr);
		/* exit, not _exit: the leak checker and the coverage counters run at a normal exit only. */
		exit(rc);
	}
	close(pipefd[1]);
	{
		int rc = collect(pipefd[0], pid, out);
		char *log = sim_text("sim.log");

		trace_next();
		trace_put("out", rc, *out);
		trace_put("log", -1, log);
		free(log);
		return rc;
	}
}

/* ---- addresses and configuration --------------------------------------- */

static void test_addr(void)
{
	struct gs_addr a;
	char list[GS_BDF_LIST_STR_SIZE];

	CHECK(gs_addr_parse("0000:03:00.0", &a) == 0 && a.domain == 0 && a.bus == 3 && a.slot == 0 && a.func == 0 &&
	      strcmp(a.str, "0000:03:00.0") == 0, "canonical address");
	CHECK(gs_addr_parse("10000:03:00.0", &a) == 0 && a.domain == 0x10000, "five-digit domain");
	CHECK(gs_addr_parse("0000:03:00.0", &a) == 0 && gs_addr_parse("0000:03:00.00", &a) != 0, "leading zero function");
	CHECK(gs_addr_parse("0000:3:00.0", &a) != 0, "short bus");
	CHECK(gs_addr_parse("0000:03:00.0\n", &a) != 0, "trailing newline");
	CHECK(gs_addr_parse("0000:03:00.8", &a) != 0, "function 8");
	CHECK(gs_addr_parse("0000:03:00.0", &a) == 0 && gs_addr_parse("00000000:03:00.0", &a) != 0,
	      "a domain over 4 digits has no leading zero");
	gs_addr_parse("0000:03:00.0", &a);
	CHECK(gs_addr_parse(a.str, &a) == 0 && strcmp(a.str, "0000:03:00.0") == 0, "parse str round trip");
	{
		struct gs_addr l[2];

		gs_addr_parse("0000:03:00.0", &l[0]);
		gs_addr_parse("0000:04:00.0", &l[1]);
		gs_addr_list_str(l, 2, list, sizeof(list));
		CHECK(strcmp(list, "0000:03:00.0,0000:04:00.0") == 0, "address list: %s", list);
	}
}

static void test_config(void)
{
	struct gs_config c, back;
	char err[512], text[4096];
	const char *bad[] = {
		"max_vfs=8\n",
		"display=sometimes\n",
		"host_cuda=maybe\n",
		"vfs=0\n",
		"vfs=17\n",
		"d3cold=on\n",
		"bdfs=0000:03:00.0\nbdfs=0000:04:00.0\n",
		"bdfs=0000:03:00.1\n",
		"bdfs=0000:03:00.0,0000:03:00.0\n",
		"ari =on\n",
		"unknown_key=1\n",
		NULL
	};

	gs_config_defaults(&c);
	/* D147: the host display is off by default, NVIDIA's vGPU host default. Detects a fresh config that takes the console. */
	CHECK(c.display == GS_DISPLAY_OFF && c.host_cuda == GS_SW_OFF && c.ari == GS_SW_ON && c.msix == GS_SW_ON &&
	      c.vfs == 0 && c.d3cold_off == 0 && !c.present, "defaults");
	CHECK(gs_config_vfs_for(&c, NULL) == GS_DEFAULT_VFS && gs_config_vfs_for(&c, NULL) == GS_DEFAULT_VFS &&
	      gs_config_vfs_for(&c, NULL) == GS_DEFAULT_VFS, "default VF count is 4 for every generation");
	CHECK(strcmp(c.sriov_manage, GS_SRIOV_MANAGE_DEFAULT) == 0, "default sriov-manage");

	CHECK(gs_config_parse("bdfs=0000:03:00.0,0000:04:00.0\ndisplay=boot-gpu\nhost_cuda=on\nari=off\nmsix=off\n"
			      "vfs=3\nd3cold=off\ntype.0000:03:00.0=942\ntype.0000:04:00.0=525\n"
			      "sriov_manage=/opt/sriov-manage\n",
			      strlen("bdfs=0000:03:00.0,0000:04:00.0\ndisplay=boot-gpu\nhost_cuda=on\nari=off\nmsix=off\n"
				     "vfs=3\nd3cold=off\ntype.0000:03:00.0=942\ntype.0000:04:00.0=525\n"
				     "sriov_manage=/opt/sriov-manage\n"),
			      &c, err, sizeof(err)) == 0,
	      "new keys parse: %s", err);
	CHECK(c.nbdfs == 2 && strcmp(c.bdfs[1].str, "0000:04:00.0") == 0 && c.display == GS_DISPLAY_BOOT_GPU &&
	      c.host_cuda == GS_SW_ON && c.ari == GS_SW_OFF && c.msix == GS_SW_OFF && c.vfs == 3 && c.d3cold_off &&
	      strcmp(c.sriov_manage, "/opt/sriov-manage") == 0, "parsed values");
	CHECK(gs_config_vgpu_type_for(&c, "0000:03:00.0") == 942 && gs_config_vgpu_type_for(&c, "0000:04:00.0") == 525, "per-card type");
	memset(&back, 0, sizeof(back));
	CHECK(gs_config_render(&c, text, sizeof(text)) > 0, "render");
	CHECK(gs_config_parse(text, strlen(text), &back, err, sizeof(err)) == 0, "reparse render: %s", err);
	CHECK(back.display == c.display && back.host_cuda == c.host_cuda && back.ari == c.ari && back.msix == c.msix &&
	      back.vfs == c.vfs && back.d3cold_off == c.d3cold_off && back.nbdfs == c.nbdfs &&
	      gs_config_vgpu_type_for(&back, "0000:03:00.0") == 942 && gs_config_vgpu_type_for(&back, "0000:04:00.0") == 525, "render round trip");

	for (unsigned int i = 0; bad[i]; i++)
		CHECK(gs_config_parse(bad[i], strlen(bad[i]), &c, err, sizeof(err)) != 0, "rejected: %s", bad[i]);
	gs_config_defaults(&c);
	CHECK(gs_config_parse("max_vfs=8\n", strlen("max_vfs=8\n"), &c, err, sizeof(err)) != 0 &&
	      contains(err, "unknown key 'max_vfs'; the VF count key is vfs"), "vf key hint: %s", err);
	CHECK(gs_config_parse("vfs=4 \n", strlen("vfs=4 \n"), &c, err, sizeof(err)) != 0 &&
	      contains(err, "whitespace is not allowed"), "whitespace: %s", err);
	CHECK(gs_config_parse("display=boot-gpu", strlen("display=boot-gpu"), &c, err, sizeof(err)) == 0 &&
	      c.display == GS_DISPLAY_BOOT_GPU, "last line needs no newline");
	CHECK(gs_config_parse("", 0, &c, err, sizeof(err)) == 0 && c.present && c.nbdfs == 0, "empty file selects nothing");

	CHECK(gs_parse_vfs("4", &c.vfs) == 0 && c.vfs == 4, "vfs 4");
	CHECK(gs_parse_vfs("0", &c.vfs) != 0 && gs_parse_vfs("01", &c.vfs) != 0 && gs_parse_vfs("17", &c.vfs) != 0 &&
	      gs_parse_vfs("", &c.vfs) != 0, "vfs bounds");
	CHECK(gs_parse_vgpu_type("525", &c.vfs) == 0 && c.vfs == 525, "type 525");
	CHECK(gs_parse_vgpu_type("0", &c.vfs) != 0 && gs_parse_vgpu_type("0525", &c.vfs) != 0,
	      "type bounds");
	/* type.<address>: 0 and a non-number are refused; the per-generation keys are unknown keys. */
	CHECK(gs_config_parse("type.0000:03:00.0=0\n", strlen("type.0000:03:00.0=0\n"), &c, err, sizeof(err)) != 0, "type.<address> 0: %s", err);
	CHECK(gs_config_parse("type.0000:03:00.0=x\n", strlen("type.0000:03:00.0=x\n"), &c, err, sizeof(err)) != 0, "type.<address> x");
	CHECK(gs_config_parse("type_ada=942\n", strlen("type_ada=942\n"), &c, err, sizeof(err)) != 0 && contains(err, "unknown key 'type_ada'"),
	      "type_ada is an unknown key: %s", err);

	{
		char path[GS_PATH_MAX];

		gs_pathf(path, sizeof(path), "%s/config-missing", tmp);
		CHECK(gs_config_load(path, &c, err, sizeof(err)) == 0 && !c.present, "missing config: defaults");
		gs_pathf(path, sizeof(path), "%s/config-bad", tmp);
		writef(path, "display=bogus\n");
		CHECK(gs_config_load(path, &c, err, sizeof(err)) != 0 && contains(err, path) &&
		      contains(err, "display must be boot-gpu or off"), "invalid config names the file: %s", err);
		/* D179: display=on and the old display=auto are unknown values, with no alias. */
		writef(path, "bdfs=0000:03:00.0\ndisplay=on\n");
		CHECK(gs_config_load(path, &c, err, sizeof(err)) != 0 && contains(err, "line 2: display must be boot-gpu or off"),
		      "display=on is refused: %s", err);
		writef(path, "bdfs=0000:03:00.0\ndisplay=auto\n");
		CHECK(gs_config_load(path, &c, err, sizeof(err)) != 0 && contains(err, "line 2: display must be boot-gpu or off"),
		      "display=auto is refused: %s", err);
	}
}

/* The switched-off switch and the switch names the config calls out. */
static void test_switches(void)
{
	struct gs_config c;
	char err[256];

	gs_config_defaults(&c);
	CHECK(gs_parse_switch("on", &c.ari) == 0 && c.ari == GS_SW_ON, "on");
	CHECK(gs_parse_switch("off", &c.ari) == 0 && c.ari == GS_SW_OFF, "off");
	CHECK(gs_parse_switch("ON", &c.ari) != 0 && gs_parse_switch("1", &c.ari) != 0, "other values");
	CHECK(gs_config_parse("ari=on\nmsix=on\n", strlen("ari=on\nmsix=on\n"), &c, err, sizeof(err)) == 0 &&
	      c.ari == GS_SW_ON && c.msix == GS_SW_ON, "switches: %s", err);
}

/* A temporary file an earlier process left (its PID reused after a power loss) never blocks an atomic write. */
static void test_write_atomic(void)
{
	char dir[GS_PATH_MAX], path[GS_PATH_MAX], stale[GS_PATH_MAX], *text;
	struct dirent *de;
	DIR *d;
	int found = 0;

	gs_pathf(dir, sizeof(dir), "%s/atomic", tmp);
	gs_mkdir_p(dir, 0755);
	gs_pathf(path, sizeof(path), "%s/file", dir);
	gs_pathf(stale, sizeof(stale), "%s/file.gs-tmp.ABC123", dir);
	writef(stale, "stale");
	CHECK(gs_write_file_atomic(path, "hello\n", 6, 0640) == 0, "atomic write");
	text = slurp(path);
	CHECK(text && strcmp(text, "hello\n") == 0, "content: %s", text ? text : "(none)");
	free(text);
	d = opendir(dir);
	while (d && (de = readdir(d)))
		found += strncmp(de->d_name, "file.gs-tmp.", 12) == 0;
	if (d)
		closedir(d);
	CHECK(found == 1, "a stale temporary file is not the new one (found %d)", found);
	CHECK(gs_write_file_atomic(path, "x", 1, 0600) == 0, "overwrite");
	text = slurp(path);
	CHECK(text && strcmp(text, "x") == 0, "overwritten: %s", text ? text : "(none)");
	free(text);
}

static void test_sha256(void)
{
	char hex[65], path[GS_PATH_MAX], lnk[GS_PATH_MAX], real[GS_PATH_MAX];
	int r;

	gs_sha256_buf("abc", 3, hex);
	CHECK(strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0, "sha256(abc): %s", hex);
	gs_pathf(path, sizeof(path), "%s/sha-file", tmp);
	writef(path, "abc");
	CHECK(gs_sha256_file(path, hex) == 0 && strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0,
	      "file sha: %s", hex);
	gs_pathf(lnk, sizeof(lnk), "%s/sha-link", tmp);
	link_to(path, lnk);
	CHECK(gs_sha256_file(lnk, hex) == -ELOOP, "a symlink is never followed by the strict hash");
	CHECK(gs_sha256_file_resolved(lnk, hex, real) == 0 && strcmp(real, path) == 0, "resolved path: %s", real);
	r = gs_sha256_file(tmp, hex);
	CHECK(r == -EINVAL || r == -EISDIR || r < 0, "a directory is refused: %d", r);
}

/*
 * gs_write_attr writes regular files only: a FIFO with no reader fails at the open (ENXIO, no hang), a device that
 * opens is refused by the fstat check (EINVAL), and a link is not followed.
 */
static void test_write_attr(void)
{
	char p[GS_PATH_MAX], q[GS_PATH_MAX], *t;
	int r;

	gs_pathf(p, sizeof(p), "%s/attr-fifo", tmp);
	unlink(p);
	if (mkfifo(p, 0600))
		die(p);
	r = gs_write_attr(p, "on");
	CHECK(r == -ENXIO, "FIFO refused at the open without blocking: %d", r);
	r = gs_write_attr("/dev/null", "on");
	CHECK(r == -EINVAL, "a device that opens is refused by the fstat check: %d", r);
	gs_pathf(p, sizeof(p), "%s/attr-file", tmp);
	writef(p, "auto\n");
	CHECK(gs_write_attr(p, "on") == 0, "regular file written");
	t = slurp(p);
	CHECK(t && strncmp(t, "on", 2) == 0, "regular file holds the value: %s", t ? t : "(none)");
	free(t);
	gs_pathf(q, sizeof(q), "%s/attr-link", tmp);
	link_to(p, q);
	CHECK(gs_write_attr(q, "on") == -ELOOP, "link not followed");
}

/* ---- shared fixtures ---------------------------------------------------- */

/* A sysfs write that stays in the kernel: it returns long after any deadline the test gives. */
static int slow_write(const char *path, const char *value)
{
	gs_sleep_ms(3000);
	return gs_write_attr(path, value);
}

static long now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long)ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

/* The live host's bounded write: it returns at the deadline even when the write itself does not. */
static void test_live_deadline(void)
{
	struct gs_host h = gs_host_live;
	char p[GS_PATH_MAX], *text;
	long t0;
	int r;

	gs_pathf(p, sizeof(p), "%s/deadline/attr", tmp);
	writef(p, "0\n");
	r = h.write_attr_deadline(&h, p, "1", 2000);
	text = slurp(p);
	CHECK(r == 0 && text && text[0] == '1', "a write that finishes in time: r=%d text=%s", r, text ? text : "");
	free(text);

	h.write_attr = slow_write;
	t0 = now_ms();
	r = h.write_attr_deadline(&h, p, "2", 200);
	CHECK(r == -ETIMEDOUT, "a write that outlasts its deadline reports a timeout: r=%d", r);
	CHECK(now_ms() - t0 < 1500, "and the caller is back near the deadline, not after the write: %ld ms", now_ms() - t0);

	/* A command that outlasts its deadline is killed with what it started; nothing of it runs on. */
	{
		char mark[GS_PATH_MAX], script[GS_PATH_MAX + 64];
		const char *argv[] = { "sh", "-c", script, NULL };

		h = gs_host_live;
		gs_pathf(mark, sizeof(mark), "%s/deadline/late", tmp);
		snprintf(script, sizeof(script), "(sleep 1; : >'%s') & wait", mark);
		t0 = now_ms();
		r = h.run_deadline(&h, argv, 200);
		CHECK(r == -ETIMEDOUT && now_ms() - t0 < 900, "a command that outlasts its deadline: r=%d after %ld ms", r,
		      now_ms() - t0);
		gs_sleep_ms(1300);
		CHECK(!gs_exists(mark), "its child was killed with it and did not finish its work");
		snprintf(script, sizeof(script), "exit 7");
		r = h.run_deadline(&h, argv, 2000);
		CHECK(r == 7, "a command that finishes in time returns its status: %d", r);
	}
	/*
	 * A caller that ignores SIGCHLD: the kernel reaps each child itself, so it cannot be waited for.
	 * A write whose result arrived is still that result, and a command whose status is lost is a
	 * failure. Neither is a timeout, which would mean uncertain state and a guard.
	 */
	{
		const char *argv[] = { "sh", "-c", "exit 7", NULL };
		pid_t pid = fork();
		int st = 0;

		if (pid == 0) {
			struct gs_host hh = gs_host_live;
			int bad = 0, w, c;

			signal(SIGCHLD, SIG_IGN);
			w = hh.write_attr_deadline(&hh, p, "3", 2000);
			c = hh.run_deadline(&hh, argv, 2000);
			if (w != 0)
				bad |= 1;
			if (c == -ETIMEDOUT || c == 0)
				bad |= 2;
			_exit(bad);
		}
		while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
			;
		CHECK(pid > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0, "with SIGCHLD ignored no finished operation is a timeout: %d",
		      WIFEXITED(st) ? WEXITSTATUS(st) : -1);
		text = slurp(p);
		CHECK(text && text[0] == '3', "and the write took effect: %s", text ? text : "");
		free(text);
	}
	/* The CLI itself takes the default back, whatever its caller left. */
	{
		pid_t pid = fork();
		int st = 0;

		if (pid == 0) {
			signal(SIGCHLD, SIG_IGN);
			execl(cli, cli, "--version", (char *)NULL);
			_exit(127);
		}
		while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
			;
		CHECK(pid > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0, "the CLI runs under a caller that ignores SIGCHLD");
	}
}

static const struct fx_fn gpu_ampere[] = {
	{ "0000:03:00.0", "2206", "030000", "nvidia" },
	{ "0000:03:00.1", "1aef", "040300", "snd_hda_intel" },
	{ NULL, NULL, NULL, NULL }
};

static const struct fx_fn gpu_ada[] = {
	{ "0000:03:00.0", "2783", "030000", "nvidia" },
	{ "0000:03:00.1", "22bc", "040300", "snd_hda_intel" },
	{ NULL, NULL, NULL, NULL }
};

static const struct fx_fn gpu_display[] = {
	{ "0000:04:00.0", "2206", "030000", "nvidia" },
	{ "0000:04:00.1", "1aef", "040300", "snd_hda_intel" },
	{ NULL, NULL, NULL, NULL }
};

/* A fresh fixture root with one card, and the simulator pointed at it. */
static void fixture(const char *name, const struct fx_topo *k, const struct fx_fn *fns, int boot_vga, const char *sriov,
		    char *root, size_t len)
{
	snprintf(root, len, "%s/%s", tmp, name);
	make_card(root, k, fns, boot_vga, sriov);
	sim_reset(root);
}

static void config_of(struct gs_config *cfg, const char *text)
{
	char err[256];

	gs_config_defaults(cfg);
	if (gs_config_parse(text, strlen(text), cfg, err, sizeof(err)))
		die(text);
}

/*
 * A libvirt domain (etc/libvirt/qemu/NAME.xml) with an unmanaged hostdev for each VF function of fn[0..n) at slot ("0000:03:00"). Activation
 * gives a vGPU type only to the VFs a libvirt or QEMU VM names (D147, NVIDIA's default; Proxmox types its own at each start, D165), so a
 * test of the type writes names its VFs first.
 */
static void domain_names(const char *name, const char *slot, const unsigned int *fn, unsigned int n)
{
	char rel[96], text[8192];
	unsigned int d = 0, b = 0, s = 0;
	size_t off;

	sscanf(slot, "%x:%x:%x", &d, &b, &s);
	off = (size_t)snprintf(text, sizeof(text), "<domain type='kvm'>\n  <name>%s</name>\n  <os>\n    <type arch='x86_64' machine='pc-q35-8.2'>hvm</type>\n  </os>\n"
			       "  <devices>\n", name);
	for (unsigned int i = 0; i < n && off < sizeof(text); i++)
		off += (size_t)snprintf(text + off, sizeof(text) - off,
					"    <hostdev mode='subsystem' type='pci' managed='no'>\n      <source>\n        <address domain='0x%04x' bus='0x%02x' slot='0x%02x' "
					"function='0x%x'/>\n      </source>\n    </hostdev>\n", d, b, s + fn[i] / 8, fn[i] % 8);
	if (off < sizeof(text))
		snprintf(text + off, sizeof(text) - off, "  </devices>\n</domain>\n");
	snprintf(rel, sizeof(rel), "etc/libvirt/qemu/%s.xml", name);
	sim_writef(rel, text);
}

/* libvirt domain vm<vmid> names the VFs first..last of slot. */
static void vm_names(const char *vmid, const char *slot, unsigned int first, unsigned int last)
{
	unsigned int fn[64], n = 0;
	char name[48];

	for (unsigned int f = first; f <= last && n < 64; f++)
		fn[n++] = f;
	snprintf(name, sizeof(name), "vm%s", vmid);
	domain_names(name, slot, fn, n);
}

/* ---- VF BAR sizing and the bridge growth envelope ---------------------- */

static struct gs_config act_cfg;
static struct gs_activate_opts act_opts;

static int activate_host(void)
{
	struct gs_host h = sim_host();

	return gs_activate(&h, &act_cfg, &act_opts);
}

static void fit_one(const char *name, const struct fx_topo *k, const struct fx_fn *fns, int vf_bars,
		    unsigned int vfs, struct gs_resource_fit *fit, char *root, size_t len)
{
	struct gs_host h;
	struct gs_addr pf;
	struct gs_card c;

	fixture(name, k, fns, 0, NULL, root, len);
	if (vf_bars)
		set_vf_bars(root, k, k->pf, 1);
	set_bridge_windows(root, k, 18, 1440);
	set_root_windows(root, 64, 4096);
	gs_addr_parse(k->pf, &pf);
	gs_card_inspect(root, &pf, &c);
	memset(&h, 0, sizeof(h));
	h.sys = root;
	CHECK(gs_resource_fit_assess(&h, &c, vfs, fit) == 0, "%s: assessment runs", name);
}

static void test_resource_fit(void)
{
	struct gs_resource_fit fit;
	char root[GS_PATH_MAX];

	/* The fit is judged as activation judges it: the VF BARs of an unassigned card are sized by the (simulated) all-ones read. */
	gs_win_probe_allow(1);
	/*
	 * Ampere, four VFs: the space the BARs hold is 4 x 256 KiB non-prefetch and the two 4 KiB BARs of the PF and its audio function
	 * (2 MiB with the window grain), 4 * (256 + 32) MiB prefetch.
	 */
	fit_one("fit-ampere", &topo_default, gpu_ampere, 0, 4, &fit, root, sizeof(root));
	CHECK(fit.state == GS_RESOURCE_FIT_OK && fit.vfs == 4 && fit.nonprefetch_need == 2ull * 0x100000 &&
	      fit.prefetch_need == 4ull * (268435456 + 33554432) && fit.nonprefetch_window == 18ull * 0x100000 &&
	      fit.prefetch_window == 1440ull * 0x100000,
	      "Ampere need is per-VF x count, not the aggregate rows: np=%llu pf=%llu win=%llu/%llu source=%s",
	      fit.nonprefetch_need, fit.prefetch_need, fit.nonprefetch_window, fit.prefetch_window, fit.source);
	CHECK(contains(fit.source, "current windows"), "Ampere source: %s", fit.source);

	/* Two VFs must halve the need (the per-VF value is never multiplied twice). */
	fit_one("fit-ampere-2", &topo_default, gpu_ampere, 0, 2, &fit, root, sizeof(root));
	CHECK(fit.prefetch_need == 2ull * (268435456 + 33554432), "two VFs: %llu", fit.prefetch_need);

	/* Ada's table is its own row set; one VF. */
	fit_one("fit-ada", &topo_default, gpu_ada, 0, 1, &fit, root, sizeof(root));
	CHECK(fit.state == GS_RESOURCE_FIT_OK && fit.nonprefetch_need == 0x100000 &&
	      fit.prefetch_need == 268435456 + 33554432 && contains(fit.source, "current windows"),
	      "Ada layout: np=%llu pf=%llu source=%s", fit.nonprefetch_need, fit.prefetch_need, fit.source);

	/* Already placed: nothing has to fit, whatever the windows say. */
	fixture("fit-assigned", &topo_default, gpu_ampere, 0, "0/4", root, sizeof(root));
	set_vf_bars(root, &topo_default, "0000:03:00.0", 1);
	{
		struct gs_host h = { .sys = root };
		struct gs_addr pf;
		struct gs_card c;

		gs_addr_parse("0000:03:00.0", &pf);
		gs_card_inspect(root, &pf, &c);
		CHECK(gs_resource_fit_assess(&h, &c, 4, &fit) == 0 && fit.state == GS_RESOURCE_FIT_OK &&
		      contains(fit.source, "assigned on this bus"), "assigned: %s", fit.source);
	}

	/* A window too small now but inside the room above the bridge: OK, the rescan grows it. */
	fixture("fit-grow", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	set_bridge_windows(root, &topo_default, 18, 128);
	set_root_windows(root, 64, 4096);
	{
		struct gs_host h = { .sys = root };
		struct gs_addr pf;
		struct gs_card c;

		gs_addr_parse("0000:03:00.0", &pf);
		gs_card_inspect(root, &pf, &c);
		CHECK(gs_resource_fit_assess(&h, &c, 4, &fit) == 0 && fit.state == GS_RESOURCE_FIT_OK &&
		      contains(fit.source, "grows on rescan; the room above it suffices"),
		      "growable window: state=%d source=%s", fit.state, fit.source);
	}

	/* Neither the window nor the room above it fits: insufficient, before any removal. */
	set_root_windows(root, 64, 256);
	{
		struct gs_host h = { .sys = root };
		struct gs_addr pf;
		struct gs_card c;

		gs_addr_parse("0000:03:00.0", &pf);
		gs_card_inspect(root, &pf, &c);
		CHECK(gs_resource_fit_assess(&h, &c, 4, &fit) == 0 && fit.state == GS_RESOURCE_FIT_INSUFFICIENT &&
		      contains(fit.source, "exceeds the bridge windows and the room above them"),
		      "insufficient: state=%d source=%s", fit.state, fit.source);
	}

	/* Unreadable windows: UNKNOWN, never OK. */
	fixture("fit-unknown", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	{
		struct gs_host h = { .sys = root };
		struct gs_addr pf;
		struct gs_card c;
		char p[GS_PATH_MAX];

		gs_pathf(p, sizeof(p), "%s/devices/%s/resource", root, topo_default.bridge_path);
		unlink(p);
		gs_addr_parse("0000:03:00.0", &pf);
		gs_card_inspect(root, &pf, &c);
		CHECK(gs_resource_fit_assess(&h, &c, 4, &fit) == 0 && fit.state == GS_RESOURCE_FIT_UNKNOWN &&
		      contains(fit.source, "bridge windows are unreadable"), "unknown: state=%d source=%s", fit.state,
		      fit.source);
	}

	/* 16 VFs: 4608 MiB against a 4096 MiB window with 4096 MiB of room above it: the rescan grows it. */
	fixture("fit-sixteen", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	set_bridge_windows(root, &topo_default, 18, 4096);
	set_root_windows(root, 64, 8192);
	{
		struct gs_host h = { .sys = root };
		struct gs_addr pf;
		struct gs_card c;

		gs_addr_parse("0000:03:00.0", &pf);
		gs_card_inspect(root, &pf, &c);
		CHECK(gs_resource_fit_assess(&h, &c, 16, &fit) == 0 && fit.state == GS_RESOURCE_FIT_OK &&
		      fit.prefetch_need == 16ull * 288 * 0x100000 && contains(fit.source, "grows on rescan"),
		      "16 VFs: state=%d need=%llu source=%s", fit.state, fit.prefetch_need, fit.source);
		/* And the card reports what fits: the largest count of the window and the room, never more than the generation shows. */
		CHECK(fit.fits_known && fit.fits == gs_generation_vf_ceiling(GS_AMPERE), "the count that fits is the generation's ceiling: %u", fit.fits);
	}
	/* Read-only, a card whose VF BARs are unassigned cannot be sized without writing: unknown, with the reason. */
	gs_win_probe_allow(0);
	fixture("fit-readonly", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	set_bridge_windows(root, &topo_default, 18, 128);
	{
		struct gs_host h = { .sys = root };
		struct gs_addr pf;
		struct gs_card c;

		gs_addr_parse("0000:03:00.0", &pf);
		gs_card_inspect(root, &pf, &c);
		CHECK(gs_resource_fit_assess(&h, &c, 4, &fit) == 0 && fit.state == GS_RESOURCE_FIT_UNKNOWN && fit.sizes_unknown &&
		      contains(fit.source, "read only by activation") && !c.window_cap_known,
		      "read-only, unassigned: state=%d source=%s", fit.state, fit.source);
	}
	gs_win_probe_allow(1);

	/* A removal whose need cannot be sized refuses before any write; nothing is changed. */
	fixture("fit-refuse", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	set_bridge_windows(root, &topo_default, 18, 128);
	set_root_windows(root, 64, 256);
	{
		char *out;

		config_of(&act_cfg, "bdfs=0000:03:00.0\n");
		memset(&act_opts, 0, sizeof(act_opts));
		CHECK(run_host(activate_host, &out) == GS_EXIT_REFUSED &&
		      contains(out, "the VF need does not fit: source=the need exceeds the bridge windows and the room above them") &&
		      contains(out, "refused, nothing changed"), "insufficient refuses: %s", out);
		CHECK(!sim_text("sim.log"), "insufficient: nothing written");
		free(out);
	}
	gs_win_probe_allow(0);
}

/* ---- display clients, holders and the runtime display plan -------------- */

static void test_display_plan(void)
{
	struct gs_config cfg;
	struct gs_display_plan plan;
	struct gs_host h;
	char root[GS_PATH_MAX];

	fixture("plan-clean", &topo_display, gpu_display, 1, "0/4", root, sizeof(root));
	config_of(&cfg, "bdfs=0000:04:00.0\ndisplay=boot-gpu\n");
	h = sim_host();
	CHECK(gs_display_plan_build(&h, &cfg, &plan) == 0 && !plan.inspection_unknown && !plan.manager_active &&
	      plan.reason[0] == '\0', "no clients: unknown=%d active=%d reason=%s", plan.inspection_unknown,
	      plan.manager_active, plan.reason);

	/* The manager is active; the unit it resolves to is named when the link is readable (live only). */
	sim.manager_active = 1;
	CHECK(gs_display_plan_build(&h, &cfg, &plan) == 0 && plan.manager_active &&
	      strcmp(plan.manager_unit, "display-manager.service") == 0, "manager active: %s", plan.manager_unit);
	sim.manager_active = 0;

	/* The unit that display-manager.service points at is the one that is asked about and stopped. */
	{
		char link[GS_PATH_MAX], dir[GS_PATH_MAX];

		gs_pathf(dir, sizeof(dir), "%s/etc/systemd/system", sim.root);
		gs_mkdir_p(dir, 0755);
		gs_pathf(link, sizeof(link), "%s/display-manager.service", dir);
		link_to("/usr/lib/systemd/system/gdm.service", link);
		CHECK(gs_display_plan_build(&h, &cfg, &plan) == 0 && strcmp(plan.manager_unit, "gdm.service") == 0 &&
		      !plan.inspection_unknown, "the display manager's own unit: %s", plan.manager_unit);
		unlink(link);
	}
	/* A session on a seat holds a display node, whatever the display manager's unit says; one without a seat does not. */
	sim_writef("run/systemd/sessions/4", "UID=0\nSEAT=\nTYPE=tty\n");
	CHECK(gs_display_plan_build(&h, &cfg, &plan) == 0 && !plan.manager_active && !contains(plan.reason, "session 4"),
	      "a session without a seat: active=%d reason=%s", plan.manager_active, plan.reason);
	sim_writef("run/systemd/sessions/3", "UID=1000\nSEAT=seat0\nTYPE=wayland\n");
	CHECK(gs_display_plan_build(&h, &cfg, &plan) == 0 && plan.manager_active &&
	      contains(plan.reason, "session 3 is active on a seat"), "a session on a seat: active=%d reason=%s",
	      plan.manager_active, plan.reason);
	sim_remove("run/systemd/sessions/3");
	sim_remove("run/systemd/sessions/4");

	/* A module holder graph is reported; a readable tree is not unknown. */
	sim_writef("module/nvidia_modeset/holders/nvidia_drm", "");
	sim_writef("module/nvidia_modeset/refcnt", "2\n");
	CHECK(gs_display_plan_build(&h, &cfg, &plan) == 0 && !plan.inspection_unknown &&
	      contains(plan.reason, "module nvidia_modeset is held by nvidia_drm") &&
	      contains(plan.reason, "nvidia_modeset has refcnt 2"), "holders: unknown=%d reason=%s",
	      plan.inspection_unknown, plan.reason);

	/* A compositor that the unit does not own: a process holding a DRM node. */
	{
		char fd[GS_PATH_MAX], link[GS_PATH_MAX];

		gs_pathf(fd, sizeof(fd), "%s/proc/4242/fd", sim.root);
		gs_mkdir_p(fd, 0755);
		gs_pathf(link, sizeof(link), "%s/3", fd);
		link_to("/dev/dri/card0", link);
	}
	CHECK(gs_display_plan_build(&h, &cfg, &plan) == 0 && contains(plan.reason, "process 4242 holds /dev/dri/card0"),
	      "process client: %s", plan.reason);

	/* Unreadable /proc is unknown, never "no clients". */
	{
		char proc[GS_PATH_MAX];

		gs_pathf(proc, sizeof(proc), "%s/proc", sim.root);
		if (chmod(proc, 0000))
			die(proc);
		CHECK(gs_display_plan_build(&h, &cfg, &plan) == 0 && plan.inspection_unknown &&
		      contains(plan.reason, "cannot list"), "unreadable proc: unknown=%d reason=%s", plan.inspection_unknown,
		      plan.reason);
		if (chmod(proc, 0755))
			die(proc);
		gs_pathf(proc, sizeof(proc), "%s/proc/4242", sim.root);
		rm_rf(proc);
	}

	/* An unreadable holders directory is UNKNOWN, with the module named; a readable one is not. */
	{
		char holders[GS_PATH_MAX];

		gs_pathf(holders, sizeof(holders), "%s/module/nvidia_modeset/holders", sim.root);
		if (chmod(holders, 0000))
			die(holders);
		CHECK(gs_display_plan_build(&h, &cfg, &plan) == 0 && plan.inspection_unknown &&
		      contains(plan.reason, "cannot list the holders of nvidia_modeset"),
		      "unreadable holders: unknown=%d reason=%s", plan.inspection_unknown, plan.reason);
		if (chmod(holders, 0755))
			die(holders);
	}
	CHECK(gs_display_plan_build(&h, &cfg, &plan) == 0 && !plan.inspection_unknown &&
	      contains(plan.reason, "module nvidia_modeset is held by nvidia_drm"),
	      "readable again: unknown=%d reason=%s", plan.inspection_unknown, plan.reason);

	/* No DRM class directory at all is unknown as well. */
	{
		char drm[GS_PATH_MAX];

		gs_pathf(drm, sizeof(drm), "%s/class/drm", sim.root);
		rm_rf(drm);
	}
	CHECK(gs_display_plan_build(&h, &cfg, &plan) == 0 && plan.inspection_unknown &&
	      contains(plan.reason, "cannot list"), "missing class/drm: %s", plan.reason);
}

/* ---- boot display consumers and the firmware framebuffer handoff -------- */

static void display_inspect_case(const char *name, const struct fx_fn *fns, int boot_vga, const char *fw_kind,
				 const char *fw_driver, int consumers, const char *iomem_extra, const char *want_refuse,
				 char *root, size_t len)
{
	struct gs_addr pf;
	struct gs_card c;
	struct gs_display d;

	fixture(name, &topo_display, fns, boot_vga, NULL, root, len);
	if (fw_kind)
		add_firmware_fb(root, &topo_display, fw_kind, fw_driver);
	if (consumers) {
		char p[GS_PATH_MAX], dir[GS_PATH_MAX], target[GS_PATH_MAX];

		gs_pathf(dir, sizeof(dir), "%s/class/graphics/fb0", root);
		gs_mkdir_p(dir, 0755);
		gs_pathf(p, sizeof(p), "%s/device", dir);
		gs_pathf(target, sizeof(target), "../../../devices/%s/%s/%s", topo_display.bridge_path, topo_display.pf,
			 fw_kind);
		link_to(target, p);
	}
	{
		char p[GS_PATH_MAX];

		gs_pathf(p, sizeof(p), "%s/proc/iomem", root);
		writef(p, "00000000-00000fff : Reserved\n"
			  "80000000-fbffffff : PCI Bus 0000:00\n"
			  "  90000000-91ffffff : PCI Bus 0000:04\n"
			  "    90000000-90ffffff : %s\n"
			  "%s",
		       topo_display.pf, iomem_extra ? iomem_extra : "");
		gs_pathf(p, sizeof(p), "%s/proc/consoles", root);
		writef(p, "tty0                 -WU (EC p  )    4:7\n");
	}
	gs_addr_parse(topo_display.pf, &pf);
	gs_card_inspect(root, &pf, &c);
	memset(&d, 0, sizeof(d));
	CHECK(gs_display_inspect(root, sim.proc, &c, &d) == 0, "%s: inspect runs", name);
	if (want_refuse) {
		CHECK(contains(d.refuse, want_refuse), "%s: refuse=%s", name, d.refuse);
	} else {
		CHECK(d.refuse[0] == '\0', "%s: no refusal: %s", name, d.refuse);
	}
	(void)consumers;
}

static void test_display_inspect(void)
{
	char root[GS_PATH_MAX];

	/* Bound simple-framebuffer with one fb consumer and BOOTFB inside the PF's BAR: safe to release. */
	display_inspect_case("disp-ok", gpu_display, 1, "simple-framebuffer.0", "simple-framebuffer", 1,
			     "      90000000-9007ffff : BOOTFB\n", NULL, root, sizeof(root));
	{
		struct gs_addr pf;
		struct gs_card c;
		struct gs_display d;

		gs_addr_parse(topo_display.pf, &pf);
		gs_card_inspect(root, &pf, &c);
		gs_display_inspect(root, sim.proc, &c, &d);
		CHECK(strcmp(d.fw, "simple-framebuffer.0") == 0 && gs_display_fw_state(&d) == GS_FW_BOUND &&
		      d.nconsumers == 1, "fw=%s state=%d consumers=%u", d.fw, gs_display_fw_state(&d), d.nconsumers);
	}

	/* Released, but a framebuffer device of it remains: refuse. */
	display_inspect_case("disp-consumers", gpu_display, 1, "simple-framebuffer.0", NULL, 1, NULL,
			     "is unbound, but 1 fb/DRM device(s) of it remain", root, sizeof(root));
	/* Bound to simpledrm: only simple-framebuffer may be released. */
	display_inspect_case("disp-driver", gpu_display, 1, "simple-framebuffer.0", "simpledrm", 0, NULL,
			     "is bound to 'simpledrm', not to simple-framebuffer", root, sizeof(root));
	/* An EFI framebuffer is not a simple-framebuffer device. */
	display_inspect_case("disp-efi", gpu_display, 1, "efi-framebuffer.0", "simple-framebuffer", 0, NULL,
			     "is not a simple-framebuffer device; only simple-framebuffer is released", root, sizeof(root));
	/* A firmware framebuffer of another card cannot be attributed. */
	{
		struct gs_addr pf;
		struct gs_card c;
		struct gs_display d;
		char other[GS_PATH_MAX];

		fixture("disp-other", &topo_display, gpu_display, 1, NULL, root, sizeof(root));
		add_firmware_fb(root, &topo_default, "simple-framebuffer.1", "simple-framebuffer");
		gs_pathf(other, sizeof(other), "%s/proc/iomem", root);
		writef(other, "80000000-fbffffff : PCI Bus 0000:00\n"
			      "  90000000-90ffffff : %s\n"
			      "    90000000-9007ffff : BOOTFB\n",
		       topo_display.pf);
		gs_pathf(other, sizeof(other), "%s/proc/consoles", root);
		writef(other, "tty0                 -WU (EC p  )    4:7\n");
		gs_addr_parse(topo_display.pf, &pf);
		gs_card_inspect(root, &pf, &c);
		gs_display_inspect(root, sim.proc, &c, &d);
		CHECK(contains(d.refuse, "belongs to") && contains(d.refuse, "not to this card"), "other card's fw: %s",
		      d.refuse);
	}
	/* An unrelated resource inside a BAR refuses. */
	display_inspect_case("disp-iomem", gpu_display, 1, "simple-framebuffer.0", "simple-framebuffer", 0,
			     "      90000000-9007ffff : BAR 0\n", "uses memory inside a BAR", root, sizeof(root));
	/* A released BOOTFB that still has a child refuses. */
	display_inspect_case("disp-bootfb", gpu_display, 1, "simple-framebuffer.0", NULL, 0,
			     "      90000000-9007ffff : BOOTFB\n"
			     "        90000000-90000fff : simpledrm\n",
			     "still holds memory inside BOOTFB", root, sizeof(root));
	/* An early efifb console refuses. */
	{
		struct fx_fn fns[] = { { "0000:04:00.0", "2206", "030000", "nvidia" }, { NULL, NULL, NULL, NULL } };
		struct gs_addr pf;
		struct gs_card c;
		struct gs_display d;
		char p[GS_PATH_MAX];

		fixture("disp-consoles", &topo_display, fns, 1, NULL, root, sizeof(root));
		add_firmware_fb(root, &topo_display, "simple-framebuffer.0", "simple-framebuffer");
		gs_pathf(p, sizeof(p), "%s/proc/iomem", root);
		writef(p, "80000000-fbffffff : PCI Bus 0000:00\n"
			  "  90000000-90ffffff : %s\n"
			  "    90000000-9007ffff : BOOTFB\n",
		       topo_display.pf);
		gs_pathf(p, sizeof(p), "%s/proc/consoles", root);
		writef(p, "efifb                -WU (EC p  )    4:7\n");
		gs_addr_parse(topo_display.pf, &pf);
		gs_card_inspect(root, &pf, &c);
		gs_display_inspect(root, sim.proc, &c, &d);
		CHECK(contains(d.refuse, "an early EFI framebuffer console"), "efifb console: %s", d.refuse);
	}
}

/* ---- check and check --daemon-ready ------------------------------------ */

static struct gs_config check_cfg;
static struct gs_activate_opts check_opts;

static int check_host(void)
{
	struct gs_host h = sim_host();

	return gs_check_vfs(&h, &check_cfg, &check_opts);
}

/* The `check` command: gs_check_vfs() and the host-level lines only the command prints. */
static int check_command_host(void)
{
	struct gs_host h = sim_host();

	return gs_check_command(&h, &check_cfg, &check_opts);
}

static int daemon_host(void)
{
	struct gs_host h = sim_host();

	return gs_daemon_ready(&h, &check_cfg, &check_opts);
}

/* An Ampere host whose four VFs are enabled and bound, with the given vGPU type on each. */
static void ready_host(const char *name, const char *type, char *root, size_t len)
{
	fixture(name, &topo_default, gpu_ampere, 0, "0/4", root, len);
	memset(&check_opts, 0, sizeof(check_opts));
	config_of(&check_cfg, "bdfs=0000:03:00.0\n");
	sim_enable_vfs("0000:03:00.0");
	set_vf_bars(sim.root, &topo_default, "0000:03:00.0", 1);
	if (type) {
		char rel[128];

		for (unsigned int i = 4; i <= 7; i++) {
			snprintf(rel, sizeof(rel), "bus/pci/devices/0000:03:00.%u/nvidia/current_vgpu_type", i);
			sim_writef(rel, type);
		}
	}
}

static void test_check(void)
{
	char root[GS_PATH_MAX], *out;

	ready_host("check-ready", "525", root, sizeof(root));
	CHECK(run_host(check_host, &out) == GS_EXIT_OK &&
	      contains(out, "OK 0000:03:00.4 (VF of 0000:03:00.0): vGPU type 525\n") &&
	      contains(out, "OK 0000:03:00.7 (VF of 0000:03:00.0)"), "ready: %s", out);
	free(out);
	/* Without the card's table the default type is not known (D167), so the card names its type here. */
	sim_remove("run/" GS_TYPEPLAN_NAME);
	config_of(&check_cfg, "bdfs=0000:03:00.0\ntype.0000:03:00.0=525\n");
	sim_writef("bus/pci/devices/0000:03:00.5/nvidia/current_vgpu_type", "942\n");
	/* One VF a VM names with another type: NOT READY, exit 1, and the guidance names what to do. */
	sim_writef("etc/pve/qemu-server/100.conf", "args: -device vfio-pci,host=0000:03:00.5\n");
	CHECK(run_host(check_host, &out) == GS_EXIT_FAIL &&
	      contains(out, "NOT READY 0000:03:00.5 (VF of 0000:03:00.0): it has vGPU type 942, not 525") &&
	      contains(out, "not ready: do not start a VM on a VF marked NOT READY"), "wrong type: %s", out);
	free(out);
	sim_remove("etc/pve/qemu-server/100.conf");
	sim_writef("bus/pci/devices/0000:03:00.5/nvidia/current_vgpu_type", "525\n");

	/* The PF unbound, no VF at all, and a VF off nvidia. */
	sim_remove("bus/pci/devices/0000:03:00.0/driver");
	CHECK(run_host(check_host, &out) == GS_EXIT_FAIL &&
	      contains(out, "NOT READY 0000:03:00.0: the GPU has no driver, not nvidia"), "PF unbound: %s", out);
	free(out);

	ready_host("check-novf", "525", root, sizeof(root));
	sim_writef("bus/pci/devices/0000:03:00.0/sriov_numvfs", "0\n");
	CHECK(run_host(check_host, &out) == GS_EXIT_FAIL &&
	      contains(out, "NOT READY 0000:03:00.0: the GPU has no VFs yet. Run: sudo geforce-sriov activate"),
	      "no VF: %s", out);
	free(out);

	/* The guard blocks readiness; the activating marker names activate's own run. */
	ready_host("check-guard", "525", root, sizeof(root));
	sim_writef("state/" GS_ATTEMPT_NAME, "boot_id=x\nstep=reprobe\n");
	CHECK(run_host(check_host, &out) == GS_EXIT_FAIL &&
	      contains(out, "NOT READY: ") && contains(out, GS_ATTEMPT_NAME) &&
	      contains(out, "an earlier activation did not finish (") && contains(out, "do not start a VM"), "guard: %s", out);
	free(out);
	sim_remove("state/" GS_ATTEMPT_NAME);
	sim_writef("run/" GS_ACTIVATING_NAME, "boot_id=x\n");
	CHECK(run_host(check_host, &out) == GS_EXIT_FAIL && contains(out, GS_ACTIVATING_NAME) &&
	      contains(out, "`sudo geforce-sriov activate` is running or did not finish"), "activating: %s", out);
	free(out);
	sim_remove("run/" GS_ACTIVATING_NAME);

	/* A laptop VF whose config space reads all ones is dead: NOT READY with the power-off hint. */
	{
		static const struct fx_fn lap[] = {
			{ "0000:03:00.0", "28e0", "030000", "nvidia" },
			{ NULL, NULL, NULL, NULL }
		};
		unsigned char ones[256];

		fixture("check-dead-vf", &topo_default, lap, 0, "0/1", root, sizeof(root));
		memset(&check_opts, 0, sizeof(check_opts));
		config_of(&check_cfg, "bdfs=0000:03:00.0\n");
		sim_enable_vfs("0000:03:00.0");
		sim_writef("bus/pci/devices/0000:03:00.4/nvidia/current_vgpu_type", "942\n");
		memset(ones, 0xff, sizeof(ones));
		{
			char p[GS_PATH_MAX];

			gs_pathf(p, sizeof(p), "%s/bus/pci/devices/0000:03:00.4/config", sim.root);
			write_bin(p, ones, sizeof(ones));
		}
		CHECK(run_host(check_host, &out) == GS_EXIT_FAIL &&
		      contains(out, "it does not answer (the GPU may have been powered off)"), "dead laptop VF: %s", out);
		free(out);
	}
}

/*
 * Own section, so the runs of test_check keep their numbers in the trace against 0.4.4: the card's memory against its types (D154)
 * and a VF no VM names (D147) are checks 0.4.4 did not make.
 */
static void test_check_sizes(void)
{
	char root[GS_PATH_MAX], *out;

	ready_host("check-sizes", "525", root, sizeof(root));
	/*
	 * Whether the card's memory holds its VFs of their type. Detects: a card whose memory activation could not read (nvidia-smi failing,
	 * as on BENCH-ADA's host) passed with no word, or without nvidia-smi's reason when activation kept it; a card whose table and memory
	 * are known warned about; and a VF whose VM got less frame buffer than its type at its last start (the 12 GiB Ada with 4 VFs of 8Q got
	 * 2688 of 7808 MiB) told OK alone, or with a VF count as the advice. Without the card's table the default type is not known (D167), so
	 * the card names its type here.
	 */
	sim_remove("run/" GS_TYPEPLAN_NAME);
	config_of(&check_cfg, "bdfs=0000:03:00.0\ntype.0000:03:00.0=525\n");
	CHECK(run_host(check_host, &out) == GS_EXIT_OK &&
	      contains(out, "WARNING 0000:03:00.0: the GPU's memory was not read this boot (activation reads it with nvidia-smi); type sizes were not checked\n"),
	      "memory not read: %s", out);
	free(out);
	sim_writef("run/" GS_TYPEPLAN_NAME, "0000:03:00.0 unread Failed to initialize NVML: Driver/library version mismatch\n");
	CHECK(run_host(check_host, &out) == GS_EXIT_OK &&
	      contains(out, "WARNING 0000:03:00.0: could not read the GPU's memory with nvidia-smi: Failed to initialize NVML: Driver/library version "
			    "mismatch; type sizes were not checked\n"), "memory unread, reason kept: %s", out);
	free(out);
	sim_writef("run/" GS_TYPEPLAN_NAME, "0000:03:00.0 placeable 8188\n0000:03:00.0 fbtotal 8188\n0000:03:00.0 525 2048 4 1 0\n");
	CHECK(run_host(check_host, &out) == GS_EXIT_OK && !contains(out, "WARNING"), "table and memory known: %s", out);
	free(out);
	sim_writef("usr/share/nvidia/vgpu/vgpuConfig.xml", "<vgpuTypes><vgpuType id=\"525\" name=\"NVIDIA A40-2Q\"><profileSize>0x80000000</profileSize>"
							     "<framebuffer>0x78000000</framebuffer></vgpuType></vgpuTypes>\n");
	sim.vgpud_journal = "Nov 27 14:59:00 pve nvidia-vgpu-mgr[42]: notice: vmiop_log: (0x0): Framebuffer: 0x40000000\n"
			    "Nov 27 14:59:00 pve nvidia-vgpu-mgr[42]: notice: vmiop_env_log: (0x0): Received start call from nvidia-vgpu-vfio module: "
			    "mdev uuid 30303030 GPU PCI id 00:03:00.5 config params vgpu_type_id=525,";
	CHECK(run_host(check_host, &out) == GS_EXIT_OK &&
	      contains(out, "WARNING 0000:03:00.5 (VF of 0000:03:00.0): its VM got 1024 MiB of video memory at its last start, less than the 1920 MiB "
			    "of vGPU type 525") &&
	      contains(out, "Choose a type whose frame buffer is at most 1024 MiB with type.0000:03:00.0=ID") && !contains(out, "WARNING 0000:03:00.4"),
	      "a VF short of its type's frame buffer: %s", out);
	free(out);
	sim.vgpud_journal = NULL;
	sim_remove("usr/share/nvidia/vgpu/vgpuConfig.xml");
	sim_remove("run/" GS_TYPEPLAN_NAME);

	/* A VF no VM names with a type set by hand is the user's: OK, and said (D147). Detects check refusing the host for it. */
	sim_writef("bus/pci/devices/0000:03:00.5/nvidia/current_vgpu_type", "942\n");
	CHECK(run_host(check_host, &out) == GS_EXIT_OK &&
	      contains(out, "OK 0000:03:00.5 (VF of 0000:03:00.0): vGPU type 942, set outside geforce-sriov, so `vm attach` does not choose it"),
	      "unnamed VF with a hand type: %s", out);
	free(out);
}

static void test_daemon_ready(void)
{
	char root[GS_PATH_MAX], *out;

	/* Ready: types and VF power are not part of the admission predicate. */
	ready_host("ready-daemon", "0", root, sizeof(root));
	for (unsigned int i = 4; i <= 7; i++) {
		char rel[128];

		snprintf(rel, sizeof(rel), "bus/pci/devices/0000:03:00.%u/power/control", i);
		sim_writef(rel, "auto\n");
		snprintf(rel, sizeof(rel), "bus/pci/devices/0000:03:00.%u/power/runtime_status", i);
		sim_writef(rel, "suspended\n");
	}
	CHECK(run_host(daemon_host, &out) == GS_EXIT_OK && out[0] == '\0', "ready without published types: %d %s",
	      failures, out);
	free(out);

	/* activate's own marker must not reject admission; a guard without it must. */
	{
		char lock[GS_PATH_MAX];
		int fd;

		/* The running activation holds the lock; this process stands in for it. */
		gs_pathf(lock, sizeof(lock), "%s/lock", sim.run);
		fd = open(lock, O_RDWR | O_CREAT, 0600);
		if (fd < 0 || flock(fd, LOCK_EX | LOCK_NB))
			die(lock);
		sim_writef("run/" GS_ACTIVATING_NAME, "boot_id=x\n");
		CHECK(run_host(daemon_host, &out) == GS_EXIT_OK && out[0] == '\0', "activating marker ignored: %s", out);
		free(out);
		sim_writef("state/" GS_ATTEMPT_NAME, "boot_id=x\n");
		CHECK(run_host(daemon_host, &out) == GS_EXIT_OK && out[0] == '\0',
		      "the running activation's own guard is ignored while its marker is present: %s", out);
		free(out);
		/* The activation was killed: its marker is still there, the lock is not held any more. */
		close(fd);
		CHECK(run_host(daemon_host, &out) == GS_EXIT_REFUSED && contains(out, "the activation lock"),
		      "a marker left by a killed activation does not hide the guard: %s", out);
		free(out);
	}
	sim_remove("run/" GS_ACTIVATING_NAME);
	CHECK(run_host(daemon_host, &out) == GS_EXIT_REFUSED && contains(out, "the activation lock"), "guard alone: %s",
	      out);
	free(out);
	sim_remove("state/" GS_ATTEMPT_NAME);

	/* Not ready: a missing PF, a wrong VF count, a VF off nvidia, an unassigned BAR. */
	sim_remove("bus/pci/devices/0000:03:00.0");
	CHECK(run_host(daemon_host, &out) == GS_EXIT_REFUSED && contains(out, "0000:03:00.0 is missing"),
	      "missing PF: %s", out);
	free(out);
	ready_host("ready-daemon-2", "0", root, sizeof(root));
	sim_writef("bus/pci/devices/0000:03:00.0/sriov_numvfs", "2\n");
	CHECK(run_host(daemon_host, &out) == GS_EXIT_REFUSED &&
	      contains(out, "0000:03:00.0 has 2 of 4 VFs enabled"), "wrong count: %s", out);
	free(out);
	ready_host("ready-daemon-3", "0", root, sizeof(root));
	sim_remove("bus/pci/devices/0000:03:00.6/driver");
	CHECK(run_host(daemon_host, &out) == GS_EXIT_REFUSED &&
	      contains(out, "VF 0000:03:00.6 of 0000:03:00.0 is bound to nothing, not nvidia"), "VF unbound: %s", out);
	free(out);
	ready_host("ready-daemon-4", "0", root, sizeof(root));
	{
		/* BAR0 unassigned: rewrite line 0 only, VF BAR rows stay assigned. */
		char p[GS_PATH_MAX];
		char lines[13][128];
		char text[13 * 128];
		size_t off = 0;

		gs_pathf(p, sizeof(p), "%s/devices/%s/0000:03:00.0/resource", sim.root, topo_default.bridge_path);
		snprintf(lines[0], sizeof(lines[0]), "0x0 0x0 0x0\n");
		for (unsigned int i = 1; i <= 12; i++)
			snprintf(lines[i], sizeof(lines[i]), "0x%016llx 0x%016llx 0x000000000014220c\n",
				 0x387fc0000000ull + (i - 1) * 0x1000000ull,
				 0x387fc0000000ull + (i - 1) * 0x1000000ull + 0xffffffull);
		for (unsigned int i = 0; i <= 12; i++) {
			size_t n = strlen(lines[i]);

			memcpy(text + off, lines[i], n);
			off += n;
		}
		write_bin(p, text, off);
	}
	CHECK(run_host(daemon_host, &out) == GS_EXIT_REFUSED && contains(out, "BAR0 or a VF BAR is unassigned"),
	      "unassigned BAR: %s", out);
	free(out);
}

/* ---- activation --------------------------------------------------------- */

/*
 * A host activation can bring up: the livepatch is already loaded with the configured parameters
 * (the early boot unit's work), NVIDIA's driver is bound, the card hides SR-IOV (so it needs the
 * empty-bus resize) and, when display, the display stack is loaded and the PF has a bound
 * simple-framebuffer. The default action is --boot with short waits.
 */
static void set_section(const char *name);

#define LAB_VM "etc/libvirt/qemu/lab.xml"
static void act_host(const char *name, const struct fx_topo *k, const struct fx_fn *fns, int boot_vga, const char *sriov,
		     char *root, size_t len)
{
	char p[GS_PATH_MAX], rel[256];

	fixture(name, k, fns, boot_vga, sriov, root, len);
	/* Name the fixture in the progress line: a stall inside this group names the case. */
	set_section(name);
	set_bridge_windows(root, k, 18, 1440);
	set_root_windows(root, 64, 8192);
	sim_writef("proc/driver/nvidia/version",
		   "NVRM version: NVIDIA UNIX x86_64 Kernel Module  580.159.01  Release Build\n"
		   "GCC version:  gcc version 12.2.0 (Debian 12.2.0-14)\n");
	sim_writef("proc/driver/nvidia/params", "ResmanDebugLevel: 4294967295\nEnableGpuFirmware: 0\nRegistryDwords: \"\"\n");
	snprintf(rel, sizeof(rel), "proc/driver/nvidia/gpus/%s/unbindLock", k->pf);
	sim_writef(rel, "0\n");
	sim_writef("module/geforce_sriov/parameters/ari", "Y\n");
	sim_writef("module/geforce_sriov/parameters/msix", "Y\n");
	sim_writef("module/geforce_sriov/parameters/vfs", "4\n");
	{
		char b[GS_BDF_STR_SIZE + 8];

		snprintf(b, sizeof(b), "%s\n", k->pf);
		sim_writef("module/geforce_sriov/parameters/bdfs", b);
	}
	sim_writef("kernel/livepatch/geforce_sriov/enabled", "1\n");
	sim_writef("kernel/livepatch/geforce_sriov/transition", "0\n");
	sim_writef("module/geforce_sriov/refcnt", "0\n");
	sim_module("nvidia");
	if (boot_vga) {
		sim_module("nvidia_modeset");
		sim_module("nvidia_drm");
		add_firmware_fb(root, k, "simple-framebuffer.0", "simple-framebuffer");
		gs_pathf(p, sizeof(p), "%s/class/graphics/fb0", root);
		gs_mkdir_p(p, 0755);
		gs_pathf(p, sizeof(p), "%s/class/graphics/fb0/device", root);
		{
			char target[GS_PATH_MAX];

			gs_pathf(target, sizeof(target), "../../../devices/%s/%s/simple-framebuffer.0", k->bridge_path, k->pf);
			link_to(target, p);
		}
		add_iomem_fw(root, k, 1);
		gs_copy(sim.display_pf, sizeof(sim.display_pf), k->pf);
	}
	config_of(&act_cfg, "");
	act_cfg.nbdfs = 1;
	gs_addr_parse(k->pf, &act_cfg.bdfs[0]);
	/*
	 * A display host keeps its console and desktop: the settings an existing install has written (display=boot-gpu, host_desktop=on);
	 * a fresh config says off for both (D147).
	 */
	if (boot_vga) {
		act_cfg.display = GS_DISPLAY_BOOT_GPU;
		act_cfg.host_desktop = GS_DESKTOP_ON;
	}
	/*
	 * A lab libvirt domain names every VF the card can have (the PF's bus, slots 0 to 3), as on a host whose VMs are attached: activation
	 * then types every VF. A test of the attach-time typing (D147) removes it with sim_remove(LAB_VM).
	 */
	{
		unsigned int fn[31];
		char slot[16];

		for (unsigned int i = 0; i < 31; i++)
			fn[i] = i + 1;
		snprintf(slot, sizeof(slot), "%.10s", k->pf);
		domain_names("lab", slot, fn, 31);
	}
	memset(&act_opts, 0, sizeof(act_opts));
	act_opts.boot = 1;
	act_opts.boot_wait_ms = 1;
	act_opts.holder_wait_ms = 1;
	act_opts.types_wait_ms = 100;
}

/* The lines the empty-bus resize prints before a successful enable. */
static void check_rescan_out(const char *out)
{
	CHECK(contains(out, "livepatch geforce_sriov already loaded"), "livepatch reused: %s", out);
	CHECK(contains(out, "0000:03:00.0: bridge 0000:00:02.0 power/control=on runtime_status=active (held awake)"),
	      "bridge readback: %s", out);
	CHECK(contains(out, "0000:03:00.0: remove 0000:03:00.1") && contains(out, "0000:03:00.0: remove 0000:03:00.0"),
	      "companions then PF removed: %s", out);
	CHECK(contains(out, "0000:03:00.0: rescan ") && contains(out, "MSI-X") == 0 &&
	      contains(out, "sriov_totalvfs=4 ari_enabled=1 msix_linked=1, VF BARs assigned"),
	      "SR-IOV, ARI and MSI-X re-presented: %s", out);
	CHECK(contains(out, "4 VFs enabled and bound to nvidia"), "VF enable: %s", out);
	CHECK(contains(out, "activation finished"), "finished: %s", out);
}

static struct gs_livepatch_opts lp_opts;

static int livepatch_host(void)
{
	struct gs_host h = sim_host();
	char config[GS_PATH_MAX];

	gs_pathf(config, sizeof(config), "%s/livepatch.conf", sim.root);
	lp_opts.host = &h;
	lp_opts.config_path = config;
	return gs_cmd_livepatch(&lp_opts);
}

static void test_livepatch_guard(void)
{
	char root[GS_PATH_MAX], *out, *log;

	memset(&lp_opts, 0, sizeof(lp_opts));
	act_host("livepatch-guard", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	sim_writef("livepatch.conf", "bdfs=0000:03:00.0\nvfs=4\n");
	sim_writef("proc/sys/kernel/random/boot_id", "11111111-1111-1111-1111-111111111111\n");
	sim_writef("state/" GS_ATTEMPT_NAME, "boot_id=11111111-1111-1111-1111-111111111111\n");
	sim_remove("module/geforce_sriov");
	CHECK(run_host(livepatch_host, &out) == GS_EXIT_COLD_CYCLE && contains(out, "Nothing done"),
	      "same boot blocks livepatch: %s", out);
	free(out);
	CHECK(!sim_text("sim.log"), "same boot causes no module load");
	sim_writef("state/" GS_ATTEMPT_NAME, "boot_id=22222222-2222-2222-2222-222222222222\n");
	CHECK(run_host(livepatch_host, &out) == GS_EXIT_OK && contains(out, "the lock remains set"),
	      "previous boot permits livepatch: %s", out);
	free(out);
	log = sim_text("sim.log");
	CHECK(contains(log, "R modprobe geforce_sriov") && !contains(log, "sriov-manage") &&
	      !contains(log, "/rescan") && sim_exists("state/" GS_ATTEMPT_NAME),
	      "only livepatch loaded and guard retained: %s", log);
	free(log);
	/* A manual activate (not the boot unit's --boot) still refuses on a previous boot's lock, as 0.4.3 does; the boot unit's rule is test_stale_lock. */
	{
		int boot_was = act_opts.boot;

		act_opts.boot = 0;
		CHECK(run_host(activate_host, &out) == GS_EXIT_COLD_CYCLE && contains(out, "nothing done"),
		      "previous boot still blocks activation: %s", out);
		act_opts.boot = boot_was;
	}
	free(out);
	sim_writef("state/" GS_ATTEMPT_NAME, "boot_id=unknown\n");
	CHECK(run_host(livepatch_host, &out) == GS_EXIT_COLD_CYCLE, "unknown ID fails closed: %s", out);
	free(out);
}

/* The lock of a previous boot is removed by install and by `activate --boot`, with one line; the lock of this boot stays and keeps refusing. */
static int stale_lock_host(void)
{
	struct gs_host h = sim_host();

	return gs_guard_clear_stale(&h);
}

static void test_stale_lock(void)
{
	char root[GS_PATH_MAX], *out;
	int boot_was;
	int rc;

	act_host("stale-lock", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	sim_writef("proc/sys/kernel/random/boot_id", "11111111-1111-1111-1111-111111111111\n");

	/* install and upgrade (gs_guard_clear_stale): another boot's lock goes, with one line; this boot's stays; unreadable IDs stay. */
	sim_writef("state/" GS_ATTEMPT_NAME, "boot_id=22222222-2222-2222-2222-222222222222\nstep=activate\n");
	rc = run_host(stale_lock_host, &out);
	CHECK(rc == 1 && !sim_exists("state/" GS_ATTEMPT_NAME) && count_of(out, "\n") == 1 && contains(out, "left by a previous boot") && contains(out, "removed"),
	      "a lock of a previous boot is removed with one line (rc %d): %s", rc, out);
	free(out);
	sim_writef("state/" GS_ATTEMPT_NAME, "boot_id=11111111-1111-1111-1111-111111111111\nstep=activate\n");
	rc = run_host(stale_lock_host, &out);
	CHECK(rc == 0 && sim_exists("state/" GS_ATTEMPT_NAME) && !out[0], "a lock of this boot stays, silently (rc %d): %s", rc, out);
	free(out);
	sim_writef("state/" GS_ATTEMPT_NAME, "boot_id=unknown\n");
	rc = run_host(stale_lock_host, &out);
	CHECK(rc == 0 && sim_exists("state/" GS_ATTEMPT_NAME), "a lock with no valid boot_id stays (rc %d): %s", rc, out);
	free(out);
	sim_writef("state/" GS_ATTEMPT_NAME, "step=activate\n");
	rc = run_host(stale_lock_host, &out);
	CHECK(rc == 0 && sim_exists("state/" GS_ATTEMPT_NAME), "a lock with no boot_id line stays (rc %d): %s", rc, out);
	free(out);

	/* activate --boot: the same rule before the lock is judged; without --boot it keeps refusing, and so does this boot's lock. */
	boot_was = act_opts.boot;
	act_opts.boot = 1;
	sim_writef("state/" GS_ATTEMPT_NAME, "boot_id=22222222-2222-2222-2222-222222222222\nstep=activate\n");
	rc = run_host(activate_host, &out);
	CHECK(contains(out, "left by a previous boot") && !contains(out, "is set; nothing done"), "activate --boot goes on past a previous boot's lock (rc %d): %s", rc, out);
	free(out);
	sim_writef("state/" GS_ATTEMPT_NAME, "boot_id=11111111-1111-1111-1111-111111111111\nstep=activate\n");
	rc = run_host(activate_host, &out);
	CHECK(rc == GS_EXIT_COLD_CYCLE && contains(out, "is set; nothing done") && !contains(out, "left by a previous boot") && sim_exists("state/" GS_ATTEMPT_NAME),
	      "activate --boot keeps refusing for this boot's lock (rc %d): %s", rc, out);
	free(out);
	act_opts.boot = boot_was;
}

/* --load-driver: nvidia only after the livepatch is present and enabled, and only on request. */
static void test_livepatch_load_driver(void)
{
	char root[GS_PATH_MAX], *out, *log;

	/* The livepatch modprobe comes first, then nvidia, in one run. */
	fixture("livepatch-order", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	sim_writef("livepatch.conf", "bdfs=0000:03:00.0\nvfs=4\n");
	sim_writef("kernel/livepatch/geforce_sriov/enabled", "1\n");
	sim_writef("kernel/livepatch/geforce_sriov/transition", "0\n");
	memset(&lp_opts, 0, sizeof(lp_opts));
	lp_opts.load_driver = 1;
	CHECK(run_host(livepatch_host, &out) == GS_EXIT_OK &&
	      contains(out, "nvidia loaded after the livepatch\n") && !contains(out, "before udev"),
	      "livepatch then driver: %s", out);
	log = sim_text("sim.log");
	CHECK(pos_of(log, "R modprobe geforce_sriov") >= 0 && pos_of(log, "R modprobe nvidia") > 0 &&
	      pos_of(log, "R modprobe nvidia") > pos_of(log, "R modprobe geforce_sriov") &&
	      sim_exists("module/nvidia"), "the driver loads only after the livepatch: %s", log);
	free(log);
	free(out);

	/* The livepatch load fails: no driver load follows. */
	fixture("livepatch-refuse", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	sim_writef("livepatch.conf", "bdfs=0000:03:00.0\nvfs=4\n");
	sim.run_fail = "modprobe geforce_sriov";
	memset(&lp_opts, 0, sizeof(lp_opts));
	lp_opts.load_driver = 1;
	CHECK(run_host(livepatch_host, &out) == GS_EXIT_REFUSED &&
	      contains(out, "modprobe geforce_sriov exited with 1"), "livepatch refused: %s", out);
	sim.run_fail = NULL;
	log = sim_text("sim.log");
	CHECK(contains(log, "R modprobe geforce_sriov") && !contains(log, "R modprobe nvidia") &&
	      !sim_exists("module/nvidia"), "a refused livepatch loads no driver: %s", log);
	free(log);
	free(out);

	/* Without --load-driver the command still loads the livepatch only. */
	fixture("livepatch-noflag", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	sim_writef("livepatch.conf", "bdfs=0000:03:00.0\nvfs=4\n");
	sim_writef("kernel/livepatch/geforce_sriov/enabled", "1\n");
	sim_writef("kernel/livepatch/geforce_sriov/transition", "0\n");
	memset(&lp_opts, 0, sizeof(lp_opts));
	CHECK(run_host(livepatch_host, &out) == GS_EXIT_OK, "livepatch without the flag: %s", out);
	log = sim_text("sim.log");
	CHECK(!contains(log, "R modprobe nvidia") && !sim_exists("module/nvidia"),
	      "no driver without the flag: %s", log);
	free(log);
	free(out);

	/* nvidia is already resident: it is never modprobed again. */
	act_host("livepatch-bound", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	sim_writef("livepatch.conf", "bdfs=0000:03:00.0\nvfs=4\n");
	memset(&lp_opts, 0, sizeof(lp_opts));
	lp_opts.load_driver = 1;
	CHECK(run_host(livepatch_host, &out) == GS_EXIT_OK &&
	      contains(out, "nvidia is already loaded; not loading it again"), "bound driver: %s", out);
	log = sim_text("sim.log");
	CHECK(!contains(log, "R modprobe nvidia"), "an already loaded driver is not loaded again: %s", log);
	free(log);
	free(out);

	/* The escape hatch: skip means no livepatch and no driver, and the run says so. */
	act_host("livepatch-skip", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	sim_writef("livepatch.conf", "bdfs=0000:03:00.0\nvfs=4\n");
	sim_writef("proc/cmdline", "BOOT_IMAGE=/vmlinuz-6.8.0 geforce_sriov.skip\n");
	memset(&lp_opts, 0, sizeof(lp_opts));
	lp_opts.load_driver = 1;
	CHECK(run_host(livepatch_host, &out) == GS_EXIT_OK && contains(out, "no NVIDIA driver") &&
	      contains(out, "modprobe nvidia"), "skip names the manual driver step: %s", out);
	log = sim_text("sim.log");
	CHECK(!contains(log, "R modprobe"), "skip loads no module at all: %s", log ? log : "");
	free(log);
	free(out);
	/*
	 * check on a skip boot (the guests unit runs it at every boot): NOT READY with the fix, and no NVIDIA tool and no module load.
	 * Detects check running nvidia-smi on a host whose boot has no NVIDIA driver, or reporting such a boot as ready.
	 */
	sim_remove("sim.log");
	memset(&check_opts, 0, sizeof(check_opts));
	config_of(&check_cfg, "bdfs=0000:03:00.0\n");
	CHECK(run_host(check_command_host, &out) == GS_EXIT_FAIL &&
	      contains(out, "NOT READY: geforce_sriov.skip is on the kernel command line, so this boot has no NVIDIA driver and no VF; "
			    "check runs no NVIDIA tool. Remove geforce_sriov.skip, then reboot the machine\n"),
	      "check on a skip boot: not ready, with the fix: %s", out);
	free(out);
	log = sim_text("sim.log");
	CHECK(!contains(log ? log : "", "nvidia-smi") && !contains(log ? log : "", "modprobe"), "check on a skip boot runs no NVIDIA tool: %s",
	      log ? log : "");
	free(log);
	/* activate --boot on a skip boot (act_begin): says so and changes nothing. Detects a boot activation that loads or writes anything. */
	act_opts.boot = 1;
	act_opts.boot_wait_ms = 1;
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK &&
	      contains(out, "geforce_sriov.skip is on the kernel command line: activation changes nothing this boot\n"),
	      "activate --boot on a skip boot: said: %s", out);
	act_opts.boot = 0;
	free(out);
	log = sim_text("sim.log");
	CHECK(!log || (!contains(log, "R modprobe") && !contains(log, "nvidia-smi") && !contains(log, "W ")),
	      "activate --boot on a skip boot loads no module, runs no NVIDIA tool and writes nothing: %s", log ? log : "");
	free(log);
	CHECK(!sim_exists("state/" GS_ATTEMPT_NAME), "activate --boot on a skip boot sets no activation lock");

	/* The boot unit asks for that mode exactly once. */
	{
		char p[GS_PATH_MAX], *unit;

		gs_pathf(p, sizeof(p), "%s/systemd/geforce-sriov-livepatch.service.in", srcdir);
		unit = slurp(p);
		CHECK(unit && count_of(unit, "ExecStart=@BINDIR@/geforce-sriov livepatch\n") == 1 &&
		      !contains(unit, "--load-driver"),
		      "the early unit loads the livepatch only: %s", unit ? unit : "(missing)");
		free(unit);
	}
}

/* ---- NVIDIA GPUs that are not selected: nvidia loads after udev's rules, status lists them ---- */

static const struct fx_fn gpu_other04[] = {
	{ "0000:04:00.0", "2d04", "030000", NULL },
	{ "0000:04:00.1", "22bc", "040300", NULL },
	{ NULL, NULL, NULL, NULL }
};
/* A card that is in no table: the only kind NVIDIA's driver is tested on (src/unselected.c). */
static const struct fx_fn gpu_l2_04[] = {
	{ "0000:04:00.0", "2c3a", "030000", NULL },
	{ "0000:04:00.1", "22bc", "040300", NULL },
	{ NULL, NULL, NULL, NULL }
};
static const struct fx_fn gpu_l2_04_vfio[] = {
	{ "0000:04:00.0", "2c3a", "030000", "vfio-pci" },
	{ NULL, NULL, NULL, NULL }
};
static const struct fx_fn gpu_other04_vfio[] = {
	{ "0000:04:00.0", "2d04", "030000", "vfio-pci" },
	{ NULL, NULL, NULL, NULL }
};
static const struct fx_fn gpu_3070_05[] = {
	{ "0000:05:00.0", "2484", "030000", "nvidia" },
	{ NULL, NULL, NULL, NULL }
};
static const struct fx_fn gpu_ampere_vfio[] = {
	{ "0000:03:00.0", "2206", "030000", "vfio-pci" },
	{ NULL, NULL, NULL, NULL }
};

static void set_override(const char *root, const struct fx_topo *k, const char *bdf, const char *value)
{
	char p[GS_PATH_MAX];

	gs_pathf(p, sizeof(p), "%s/devices/%s/%s/driver_override", root, k->bridge_path, bdf);
	writef(p, "%s\n", value);
}

/* A boot step host: the selected Ampere card at 03:00.0 and an unselected card at 04:00.0, nvidia not loaded. */
static void unsel_host(const char *name, const struct fx_fn *other, const char *override, char *root, size_t len)
{
	fixture(name, &topo_default, gpu_ampere, 0, NULL, root, len);
	make_card(root, &topo_display, other, 0, NULL);
	if (override)
		set_override(root, &topo_display, "0000:04:00.0", override);
	sim_writef("livepatch.conf", "bdfs=0000:03:00.0\nvfs=4\n");
	sim_writef("kernel/livepatch/geforce_sriov/enabled", "1\n");
	sim_writef("kernel/livepatch/geforce_sriov/transition", "0\n");
	memset(&lp_opts, 0, sizeof(lp_opts));
	lp_opts.load_driver = 1;
}

/*
 * An activation host: the selected Ampere card at 03:00.0 and an unselected card at 04:00.0. nvidia is not loaded,
 * so activation loads it and the cards bind to it as they do at a boot.
 */
static void unsel_act(const char *name, const struct fx_fn *other, const char *override, char *root, size_t len)
{
	act_host(name, &topo_default, gpu_ampere, 0, NULL, root, len);
	make_card(root, &topo_display, other, 0, NULL);
	if (override)
		set_override(root, &topo_display, "0000:04:00.0", override);
	sim_remove("module/nvidia");
	sim.gpu_info = 1;
}

static struct gs_diag_opts unsel_status_opts;
static int unsel_status_host(void)
{
	return gs_cmd_status(&unsel_status_opts);
}

static int unsel_status(const char *root, char **out)
{
	char cfg[GS_PATH_MAX];

	gs_pathf(cfg, sizeof(cfg), "%s/config", root);
	writef(cfg, "bdfs=0000:03:00.0\n");
	memset(&unsel_status_opts, 0, sizeof(unsel_status_opts));
	unsel_status_opts.sysroot = root;
	unsel_status_opts.config_path = cfg;
	return run_host(unsel_status_host, out);
}

static void test_unselected(void)
{
	char root[GS_PATH_MAX], p[GS_PATH_MAX], *out, *log, *unit;
	static const struct fx_topo topo_05 = { "pci0000:00/0000:00:04.0", "0000:05:00.0" };
	int rc, rc_without;

	/* Units: the early unit loads the livepatch only; the activate unit loads the driver first, before the display manager. */
	gs_pathf(p, sizeof(p), "%s/systemd/geforce-sriov-livepatch.service.in", srcdir);
	unit = slurp(p);
	CHECK(unit && count_of(unit, "ExecStart=") == 1 && count_of(unit, "ExecStart=@BINDIR@/geforce-sriov livepatch\n") == 1 &&
	      !contains(unit, "load-driver") && contains(unit, "Before=systemd-udevd.service"),
	      "early unit: livepatch only, still before udev: %s", unit ? unit : "(missing)");
	free(unit);
	gs_pathf(p, sizeof(p), "%s/systemd/geforce-sriov-activate.service.in", srcdir);
	unit = slurp(p);
	CHECK(unit && count_of(unit, "ExecStartPre=-@BINDIR@/geforce-sriov livepatch --load-driver\n") == 1 &&
	      count_of(unit, "ExecStartPre=") == 1 && count_of(unit, "\nNotifyAccess=exec\n") == 1 &&
	      pos_of(unit, "ExecStartPre=") > 0 && pos_of(unit, "ExecStartPre=") < pos_of(unit, "\nExecStart=@BINDIR@"),
	      "activate unit: pre-step before ExecStart: %s", unit ? unit : "(missing)");
	/*
	 * Proxmox's own SR-IOV unit shape (pve-nvidia-sriov@.service): the VFs and the type table nvidia-vgpud reads exist before the
	 * daemons start, so systemd starts them once. Failure named: this boot's journal pair "Failed to start nvidia-vgpud.service" /
	 * "Dependency failed for nvidia-vgpu-mgr.service" with the daemons unordered, and a type table written after vgpud read it.
	 */
	CHECK(unit && contains(unit, "\nType=oneshot\n") && contains(unit, "\nExecStart=@BINDIR@/geforce-sriov activate --before-daemons\n") &&
	      contains(unit, "\nBefore=nvidia-vgpud.service nvidia-vgpu-mgr.service geforce-sriov-activate-finish.service\n") &&
	      contains(unit, "\nWants=geforce-sriov-activate-finish.service\n") && !contains(unit, "\nAfter=nvidia-vgpu") &&
	      pos_of(unit, "\nBefore=nvidia-vgpud.service") < pos_of(unit, "\n[Service]"),
	      "activate unit: a oneshot ordered before NVIDIA's daemons, running the enable stage: %s", unit ? unit : "(missing)");
	free(unit);
	gs_pathf(p, sizeof(p), "%s/systemd/geforce-sriov-activate-finish.service.in", srcdir);
	unit = slurp(p);
	CHECK(unit && contains(unit, "\nType=oneshot\n") && contains(unit, "\nExecStart=@BINDIR@/geforce-sriov activate --after-daemons\n") &&
	      count_of(unit, "ExecStart") == 1 && contains(unit, "\nRequires=geforce-sriov-activate.service\n") &&
	      contains(unit, "\nAfter=geforce-sriov-activate.service nvidia-vgpud.service nvidia-vgpu-mgr.service\n") &&
	      contains(unit, "\nBefore=display-manager.service libvirt-guests.service pve-guests.service nvidia-persistenced.service\n") &&
	      contains(unit, "\nConditionKernelCommandLine=!geforce_sriov.skip\n") && !contains(unit, "[Install]"),
	      "finish unit: one oneshot after the daemons, before the display manager and VM autostart: %s", unit ? unit : "(missing)");
	free(unit);
	/*
	 * vgpud reads the table through the environment file the enable stage writes; nothing of the package's is ordered after vgpud and
	 * writes it. A geforce_sriov.skip boot has no NVIDIA driver, so the drop-in keeps vgpud from starting. Detects vgpud started on a
	 * skip boot (its check then runs NVIDIA tools on a host without the driver).
	 */
	gs_pathf(p, sizeof(p), "%s/systemd/nvidia-vgpud.service.d/geforce-sriov.conf.in", srcdir);
	unit = slurp(p);
	CHECK(unit && contains(unit, "\nEnvironmentFile=-" GS_STATE_DIR "/vgpud-type-table.env\n") && !contains(unit, "After=") &&
	      !contains(unit, "Before=") && contains(unit, "\n[Unit]\nConditionKernelCommandLine=!geforce_sriov.skip\n[Service]\n"),
	      "vgpud drop-in: reads the table, adds no ordering of its own, skipped on a skip boot: %s", unit ? unit : "(missing)");
	free(unit);
	gs_pathf(p, sizeof(p), "%s/systemd/geforce-sriov-display-manager.conf.in", srcdir);
	unit = slurp(p);
	/* D172: a display server that fails on a full card stops being restarted; systemd's default limit never trips at its pace (3 s a start). */
	CHECK(unit && contains(unit, "\n[Unit]\nAfter=geforce-sriov-activate-finish.service\nStartLimitIntervalSec=120\nStartLimitBurst=5\n\n[Service]\n"),
	      "display-manager drop-in: After= the finish unit and a start-rate limit in [Unit]: %s", unit ? unit : "(missing)");
	free(unit);

	/* Order: udevadm settle, then modprobe nvidia; the selected card is bound; no unselected card is touched. */
	unsel_host("unsel-order", gpu_other04, NULL, root, sizeof(root));
	CHECK(run_host(livepatch_host, &out) == GS_EXIT_OK && contains(out, "udevadm settle --timeout=30\n") &&
	      contains(out, "nvidia loaded after the livepatch\n") && !contains(out, "udev has not finished"),
	      "settle then load: %s", out);
	log = sim_text("sim.log");
	CHECK(pos_of(log, "R udevadm settle --timeout=30") >= 0 &&
	      pos_of(log, "R modprobe nvidia") > pos_of(log, "R udevadm settle --timeout=30") &&
	      pos_of(log, "R modprobe nvidia") > pos_of(log, "R modprobe geforce_sriov"), "the order in the log: %s", log);
	free(log);
	/* A second wait follows the load; the boot step says nothing about the unselected card and opens none. */
	CHECK(count_of(out, "udevadm settle --timeout=30\n") == 2 &&
	      pos_of(out, "nvidia loaded after the livepatch\n") < pos_of_last(out, "udevadm settle --timeout=30\n") &&
	      !contains(out, "0000:04:00.0 (10de:2d04)") && !contains(out, "NVIDIA GPU not selected"),
	      "settle after the load, no unselected card test: %s", out);
	free(out);
	/* No driver rule and none of the user's: nvidia takes the card, as in 0.4.0. */
	CHECK(sim_exists("bus/pci/devices/0000:04:00.0/driver"), "an unselected card without a rule is bound by nvidia");

	/* udev not idle after 30 s: the load goes on and the line says what may be missing. */
	unsel_host("unsel-settle-fail", gpu_other04, NULL, root, sizeof(root));
	sim.settle_fail = 1;
	CHECK(run_host(livepatch_host, &out) == GS_EXIT_OK &&
	      contains(out, "udev has not finished its queue after 30 s; a driver_override rule of yours can still be pending\n") &&
	      contains(out, "nvidia loaded after the livepatch\n"), "settle failure continues: %s", out);
	log = sim_text("sim.log");
	CHECK(pos_of(log, "R modprobe nvidia") > pos_of(log, "R udevadm settle"), "still loaded after the wait: %s", log);
	free(log);
	free(out);
	sim.settle_fail = 0;
	/* No udevadm: the line names that, not a wait that did not happen. */
	unsel_host("unsel-no-udevadm", gpu_other04, NULL, root, sizeof(root));
	sim.settle_fail = 2;
	CHECK(run_host(livepatch_host, &out) == GS_EXIT_OK &&
	      contains(out, "udevadm was not found, so udev's queue was not waited for; a driver_override rule of yours can still be pending\n") &&
	      !contains(out, "udev has not finished") && contains(out, "nvidia loaded after the livepatch\n"),
	      "udevadm missing: %s", out);
	free(out);
	sim.settle_fail = 0;

	/* driver_override=vfio-pci, no driver: nvidia does not bind it; the selected card is bound. */
	unsel_host("unsel-override", gpu_other04, "vfio-pci", root, sizeof(root));
	CHECK(run_host(livepatch_host, &out) == GS_EXIT_OK, "override: %s", out);
	CHECK(!sim_exists("bus/pci/devices/0000:04:00.0/driver") && sim_exists("bus/pci/devices/0000:03:00.0/driver") &&
	      !sim_exists("proc/driver/nvidia/gpus/0000:04:00.0/unbindLock"),
	      "the overridden card is not offered to nvidia, the selected one is bound");
	free(out);
	/* driver_override=nvidia: the user asked for nvidia. */
	unsel_host("unsel-override-nvidia", gpu_other04, "nvidia", root, sizeof(root));
	CHECK(run_host(livepatch_host, &out) == GS_EXIT_OK && sim_exists("bus/pci/devices/0000:04:00.0/driver"),
	      "override=nvidia is bound: %s", out);
	free(out);

	/* L2: a card NVIDIA's driver cannot start is released; every other case is left alone. */
	{
		static const struct fx_fn gpu_3070_04[] = {
			{ "0000:04:00.0", "2484", "030000", NULL },
			{ NULL, NULL, NULL, NULL }
		};
		static const struct fx_fn gpu_l2_04_vf[] = {
			{ "0000:05:00.2", "2206", "030200", "nvidia" },
			{ NULL, NULL, NULL, NULL }
		};
		static const struct fx_fn gpu_3d04[] = {
			{ "0000:04:00.0", "2c3a", "030200", NULL },
			{ NULL, NULL, NULL, NULL }
		};
		static const struct fx_fn gpu_other05[] = {
			{ "0000:05:00.0", "2c3a", "030000", NULL },
			{ NULL, NULL, NULL, NULL }
		};
		static const struct fx_topo topo_05_l2 = { "pci0000:00/0000:00:04.0", "0000:05:00.0" };
		char *ov, node[GS_PATH_MAX];

		/* Refused (open gives EIO): override, unbind, stale node removed, one line, exit 0. */
		unsel_act("unsel-l2-refused", gpu_l2_04, "", root, sizeof(root));
		sim.gpu_info = 1;
		sim.open_fail = "/dev/nvidia4";
		sim.open_err = -EIO;
		CHECK(run_host(activate_host, &out) == GS_EXIT_OK &&
		      count_of(out, "0000:04:00.0 (10de:2c3a): ") == 1 &&
		      contains(out, "0000:04:00.0 (10de:2c3a): NVIDIA's driver cannot start this GPU (open /dev/nvidia4: Input/output error). Released: no driver binds it now (driver_override=geforce-sriov-released)\n"),
		      "refused card is released: %s", out);
		ov = sim_text("bus/pci/devices/0000:04:00.0/driver_override");
		CHECK(ov && contains(ov, GS_UNSELECTED_RELEASED), "the override is set: %s", ov ? ov : "(none)");
		free(ov);
		gs_pathf(node, sizeof(node), "%s/dev/nvidia4", root);
		CHECK(!sim_exists("bus/pci/devices/0000:04:00.0/driver") && !sim_exists("dev/nvidia4"),
		      "unbound, stale node gone");
		log = sim_text("sim.log");
		CHECK(count_of(log, "O /dev/nvidia4\n") == 1 && contains(log, "R nvidia-modprobe -c 4\n") &&
		      pos_of(log, "gpus/0000:04:00.0/unbindLock 1") > pos_of(log, "O /dev/nvidia4\n") &&
		      pos_of(log, "W bus/pci/devices/0000:04:00.0/driver_override geforce-sriov-released") >
		      pos_of(log, "gpus/0000:04:00.0/unbindLock 1") &&
		      pos_of(log, "W bus/pci/drivers/nvidia/unbind 0000:04:00.0") >
		      pos_of(log, "W bus/pci/devices/0000:04:00.0/driver_override geforce-sriov-released"),
		      "order of the release: %s", log);
		CHECK(pos_of(log, "R modprobe nvidia\n") >= 0 && pos_of(log, "O /dev/nvidia4\n") > pos_of(log, "R modprobe nvidia\n") &&
		      pos_of(log, "R modprobe nvidia_vgpu_vfio\n") > pos_of(log, "O /dev/nvidia4\n") && !contains(log, "R rmmod nvidia\n"),
		      "modprobe nvidia < the test open < modprobe nvidia_vgpu_vfio, no rmmod nvidia: %s", log);
		free(log);
		free(out);
		/*
		 * A second activation in the same boot has nothing to do (every VF is configured), so it opens no node
		 * and the released card stays without a driver.
		 */
		CHECK(run_host(activate_host, &out) == GS_EXIT_OK && contains(out, "there is nothing to do") &&
		      !contains(out, "NVIDIA's driver cannot start this GPU"), "second activation: %s", out);
		log = sim_text("sim.log");
		CHECK(count_of(log, "O /dev/nvidia4\n") == 1 && count_of(log, "driver_override geforce-sriov-released") == 1 &&
		      !sim_exists("bus/pci/devices/0000:04:00.0/driver"),
		      "the released card is not opened again and stays driverless: %s", log);
		free(log);
		free(out);

		/* A card the driver starts stays bound; nothing is written for it. */
		unsel_act("unsel-l2-works", gpu_l2_04, "", root, sizeof(root));
		sim.gpu_info = 1;
		CHECK(run_host(activate_host, &out) == GS_EXIT_OK &&
		      contains(out, "0000:04:00.0 (10de:2c3a): NVIDIA's driver started this GPU (open /dev/nvidia4 worked); left on nvidia\n"),
		      "working card: %s", out);
		log = sim_text("sim.log");
		CHECK(sim_exists("bus/pci/devices/0000:04:00.0/driver") && !contains(log, "0000:04:00.0/driver_override") &&
		      !contains(log, "gpus/0000:04:00.0/unbindLock") && !contains(log, "drivers/nvidia/unbind 0000:04:00.0"),
		      "working card untouched: %s", log);
		CHECK(sim_exists("dev/nvidia4"), "a working unselected card keeps /dev/nvidia4 that the test made");
		free(log);
		free(out);

		/*
		 * An activation that stops after the test (nvidia_vgpu_vfio does not load) leaves its lock and the card's
		 * marker. Once the lock is cleared and activation runs again in the same boot, the card is not opened again;
		 * and when the marker is there and the run reaches the step, the step skips the card.
		 */
		unsel_act("unsel-l2-rerun", gpu_l2_04, "", root, sizeof(root));
		sim.run_fail = "modprobe nvidia_vgpu_vfio";
		CHECK(run_host(activate_host, &out) != GS_EXIT_OK &&
		      contains(out, "0000:04:00.0 (10de:2c3a): NVIDIA's driver started this GPU (open /dev/nvidia4 worked); left on nvidia\n"),
		      "the first run stops after the test: %s", out);
		free(out);
		sim.run_fail = NULL;
		sim_remove("state/" GS_ATTEMPT_NAME);
		sim_remove("run/" GS_ACTIVATING_NAME);
		CHECK(run_host(activate_host, &out) == GS_EXIT_OK && sim_exists("run/unselected-tested-0000:04:00.0"),
		      "the second run finishes, the marker stays: %s", out);
		log = sim_text("sim.log");
		CHECK(count_of(log, "O /dev/nvidia4\n") == 1 && sim_exists("bus/pci/devices/0000:04:00.0/driver"),
		      "one open of the card in the boot: %s", log);
		free(log);
		free(out);

		/* A card whose marker is there is skipped, even though the driver would refuse it. */
		unsel_act("unsel-l2-marked", gpu_l2_04, "", root, sizeof(root));
		sim.open_fail = "/dev/nvidia4";
		sim.open_err = -EIO;
		sim_writef("run/unselected-tested-0000:04:00.0", "\n");
		CHECK(run_host(activate_host, &out) == GS_EXIT_OK &&
		      contains(out, "0000:04:00.0 (10de:2c3a): not tested again: it was tested earlier in this boot; left as it is\n") &&
		      sim_exists("bus/pci/devices/0000:04:00.0/driver"), "a marked card is not tested: %s", out);
		log = sim_text("sim.log");
		CHECK(!contains(log, "O /dev/nvidia4") && !contains(log, "0000:04:00.0/driver_override"),
		      "a marked card is not opened or written: %s", log ? log : "");
		free(log);
		free(out);

		/*
		 * The boot display GPU is tested like any other: a Blackwell boot display card that the closed module refuses is released
		 * before nvidia-vgpud restarts, or nvidia-vgpu-mgr dies on "Failed to attach device" and no VF is served.
		 */
		unsel_act("unsel-l2-bootvga", gpu_l2_04, "", root, sizeof(root));
		sim.gpu_info = 1;
		sim.open_fail = "/dev/nvidia4";
		sim.open_err = -EIO;
		gs_pathf(node, sizeof(node), "%s/devices/%s/0000:04:00.0/boot_vga", root, topo_display.bridge_path);
		writef(node, "1\n");
		CHECK(run_host(activate_host, &out) == GS_EXIT_OK &&
		      contains(out, "0000:04:00.0 (10de:2c3a): NVIDIA's driver cannot start this GPU (open /dev/nvidia4: Input/output error). Released: no driver binds it now (driver_override=geforce-sriov-released)\n") &&
		      !contains(out, "not tested; it is the boot display GPU"),
		      "boot display card the driver refuses is released: %s", out);
		log = sim_text("sim.log");
		CHECK(!sim_exists("bus/pci/devices/0000:04:00.0/driver") &&
		      pos_of(log, "W bus/pci/drivers/nvidia/unbind 0000:04:00.0") >= 0 &&
		      pos_of(log, "restart nvidia-vgpud.service") > pos_of(log, "W bus/pci/drivers/nvidia/unbind 0000:04:00.0"),
		      "boot display card released before the vgpud restart: %s", log ? log : "");
		free(log);
		free(out);

		/* The user's override (nvidia) and the user's driver (vfio-pci): never opened, never written. */
		unsel_act("unsel-l2-useroverride", gpu_l2_04, "nvidia", root, sizeof(root));
		sim.gpu_info = 1;
		sim.open_fail = "/dev/nvidia4";
		sim.open_err = -EIO;
		CHECK(run_host(activate_host, &out) == GS_EXIT_OK && sim_exists("bus/pci/devices/0000:04:00.0/driver"),
		      "user override: %s", out);
		log = sim_text("sim.log");
		CHECK(!contains(log, "O /dev/nvidia4") && !contains(log, "drivers/nvidia/unbind 0000:04:00.0") &&
		      !contains(log, "0000:04:00.0/driver_override"), "user override untouched: %s", log ? log : "");
		free(log);
		free(out);
		unsel_act("unsel-l2-uservfio", gpu_l2_04_vfio, NULL, root, sizeof(root));
		sim.gpu_info = 1;
		sim.open_fail = "/dev/nvidia4";
		sim.open_err = -EIO;
		CHECK(run_host(activate_host, &out) == GS_EXIT_OK, "user driver: %s", out);
		log = sim_text("sim.log");
		CHECK(!contains(log, "O /dev/nvidia4") && !contains(log, "drivers/nvidia/unbind 0000:04:00.0") &&
		      !contains(log, "0000:04:00.0/driver_override"), "user driver untouched: %s", log ? log : "");
		free(log);
		free(out);

		/* A card in the device table: bound by nvidia and left alone, never opened. */
		unsel_act("unsel-l2-table", gpu_3070_04, "", root, sizeof(root));
		sim.gpu_info = 1;
		sim.open_fail = "/dev/nvidia4";
		sim.open_err = -EIO;
		CHECK(run_host(activate_host, &out) == GS_EXIT_OK &&
		      contains(out, "NVIDIA GPU not selected, 0000:04:00.0: 10de:2484 GeForce RTX 3070 driver nvidia; Bound by NVIDIA's driver and not set up for VMs."),
		      "table card: %s", out);
		log = sim_text("sim.log");
		CHECK(sim_exists("bus/pci/devices/0000:04:00.0/driver") && !contains(log, "O /dev/nvidia4") &&
		      !contains(log, "drivers/nvidia/unbind 0000:04:00.0") && !contains(log, "0000:04:00.0/driver_override"),
		      "table card untouched: %s", log ? log : "");
		free(log);
		free(out);

		/* unbindLock refused: left bound, one line, the lock written back to 0, no override. */
		unsel_act("unsel-l2-lock", gpu_l2_04, "", root, sizeof(root));
		sim.gpu_info = 1;
		sim.open_fail = "/dev/nvidia4";
		sim.open_err = -EIO;
		sim.lock_denied = 1;
		/* The selected card's unbindLock is denied as well, so the activation stops there, after the step. */
		CHECK(run_host(activate_host, &out) != GS_EXIT_OK &&
		      contains(out, "0000:04:00.0 (10de:2c3a): NVIDIA's driver cannot start this GPU (open /dev/nvidia4: Input/output error), but it did not grant unbindLock, so a program holds the GPU; left on nvidia\n"),
		      "lock refused: %s", out);
		log = sim_text("sim.log");
		CHECK(sim_exists("bus/pci/devices/0000:04:00.0/driver") && sim_exists("dev/nvidia4") &&
		      contains(log, "gpus/0000:04:00.0/unbindLock 1") && contains(log, "gpus/0000:04:00.0/unbindLock 0") &&
		      !contains(log, "0000:04:00.0/driver_override") && !contains(log, "drivers/nvidia/unbind 0000:04:00.0"),
		      "lock refused: nothing changed: %s", log ? log : "");
		free(log);
		free(out);

		/* The open does not finish: left bound, one line, nothing written. */
		unsel_act("unsel-l2-timeout", gpu_l2_04, "", root, sizeof(root));
		sim.gpu_info = 1;
		sim.open_fail = "/dev/nvidia4";
		sim.open_err = -ETIMEDOUT;
		CHECK(run_host(activate_host, &out) == GS_EXIT_OK &&
		      contains(out, "0000:04:00.0 (10de:2c3a): cannot test: open /dev/nvidia4 did not finish within 30 s; left on nvidia\n"),
		      "open timeout: %s", out);
		log = sim_text("sim.log");
		CHECK(sim_exists("bus/pci/devices/0000:04:00.0/driver") && !contains(log, "gpus/0000:04:00.0/unbindLock") &&
		      !contains(log, "0000:04:00.0/driver_override") && !contains(log, "drivers/nvidia/unbind 0000:04:00.0"),
		      "open timeout: nothing written: %s", log ? log : "");
		free(log);
		free(out);

		/* Another error from the open: not the driver's refusal, so no release. */
		unsel_act("unsel-l2-eacces", gpu_l2_04, "", root, sizeof(root));
		sim.gpu_info = 1;
		sim.open_fail = "/dev/nvidia4";
		sim.open_err = -EACCES;
		CHECK(run_host(activate_host, &out) == GS_EXIT_OK &&
		      contains(out, "0000:04:00.0 (10de:2c3a): cannot test: open /dev/nvidia4: Permission denied; left on nvidia\n") &&
		      sim_exists("bus/pci/devices/0000:04:00.0/driver"), "other open error: %s", out);
		free(out);

		/* No nvidia-modprobe: the node cannot be made, so the card cannot be tested. */
		unsel_act("unsel-l2-nomodprobe", gpu_l2_04, "", root, sizeof(root));
		sim.gpu_info = 1;
		sim.no_nvidia_modprobe = 1;
		sim.open_fail = "/dev/nvidia4";
		sim.open_err = -EIO;
		CHECK(run_host(activate_host, &out) == GS_EXIT_OK &&
		      contains(out, "0000:04:00.0 (10de:2c3a): cannot test: nvidia-modprobe -c 4 did not make /dev/nvidia4; left on nvidia\n") &&
		      sim_exists("bus/pci/devices/0000:04:00.0/driver"), "no nvidia-modprobe: %s", out);
		free(out);

		/* VFs on the host: no card is tested, because an unbind puts their power management back to auto. */
		unsel_act("unsel-l2-vfs", gpu_l2_04, "", root, sizeof(root));
		make_card(root, &topo_05_l2, gpu_l2_04_vf, 0, NULL);
		gs_pathf(node, sizeof(node), "%s/devices/%s/0000:05:00.2/physfn", root, topo_05_l2.bridge_path);
		writef(node, "\n");
		sim.gpu_info = 1;
		sim.open_fail = "/dev/nvidia4";
		sim.open_err = -EIO;
		/* Activation itself refuses before any test: another GPU has a VF. */
		CHECK(run_host(activate_host, &out) != GS_EXIT_OK &&
		      contains(out, "VF 0000:05:00.2 of physfn: that GPU is not selected"), "VFs exist: %s", out);
		log = sim_text("sim.log");
		CHECK(!contains(log, "O /dev/nvidia4") && !contains(log, "drivers/nvidia/unbind 0000:04:00.0"), "VFs exist: nothing opened: %s", log ? log : "");
		free(log);
		free(out);

		/* nvidia_vgpu_vfio loaded: a late unbind is not asked for, so no card is tested. */
		unsel_act("unsel-l2-vgpuvfio", gpu_l2_04, "", root, sizeof(root));
		sim_writef("module/nvidia_vgpu_vfio/refcnt", "0\n");
		sim.gpu_info = 1;
		sim.open_fail = "/dev/nvidia4";
		sim.open_err = -EIO;
		CHECK(run_host(activate_host, &out) == GS_EXIT_OK &&
		      contains(out, "0000:04:00.0 (10de:2c3a): not tested: nvidia_vgpu_vfio is loaded; left on nvidia\n") &&
		      sim_exists("bus/pci/devices/0000:04:00.0/driver"), "vgpu module loaded: %s", out);
		log = sim_text("sim.log");
		CHECK(!contains(log, "O /dev/nvidia4") && !contains(log, "drivers/nvidia/unbind 0000:04:00.0"), "vgpu module loaded: nothing opened: %s", log ? log : "");
		free(log);
		free(out);

		/* A 3D-class card has no boot_vga file: it is not the boot display, so it is tested and released. */
		unsel_act("unsel-l2-3d", gpu_3d04, "", root, sizeof(root));
		sim_remove("bus/pci/devices/0000:04:00.0/boot_vga");
		sim.gpu_info = 1;
		sim.open_fail = "/dev/nvidia4";
		sim.open_err = -EIO;
		CHECK(run_host(activate_host, &out) == GS_EXIT_OK &&
		      contains(out, "0000:04:00.0 (10de:2c3a): NVIDIA's driver cannot start this GPU (open /dev/nvidia4: Input/output error). Released:") &&
		      !sim_exists("bus/pci/devices/0000:04:00.0/driver"), "3D-class card without boot_vga: %s", out);
		free(out);

		/* An unbindLock write that does not finish: the step tests no further card, with one line for it. */
		unsel_act("unsel-l2-stuck", gpu_l2_04, "", root, sizeof(root));
		make_card(root, &topo_05_l2, gpu_other05, 0, NULL);
		set_override(root, &topo_05_l2, "0000:05:00.0", "");
		sim.gpu_info = 1;
		sim.open_fail = "/dev/nvidia4";
		sim.open_err = -EIO;
		sim.write_timeout = "/unbindLock";
		CHECK(run_host(activate_host, &out) == GS_EXIT_OK &&
		      contains(out, "0000:04:00.0 (10de:2c3a): NVIDIA's driver cannot start this GPU (open /dev/nvidia4: Input/output error), but asking it for unbindLock did not finish within 10 s; left as it is\n") &&
		      contains(out, "0000:05:00.0 (10de:2c3a): not tested: a write to NVIDIA's driver for an earlier card did not finish; left on nvidia\n"),
		      "a stuck write stops the step: %s", out);
		log = sim_text("sim.log");
		CHECK(!contains(log, "O /dev/nvidia5"), "no open of the second card: %s", log ? log : "");
		free(log);
		free(out);
	}

	/* A card bound to vfio-pci stays there. */
	unsel_host("unsel-vfio", gpu_l2_04_vfio, NULL, root, sizeof(root));
	CHECK(run_host(livepatch_host, &out) == GS_EXIT_OK, "vfio-pci bound: %s", out);
	{
		char target[GS_PATH_MAX];
		ssize_t n;

		gs_pathf(p, sizeof(p), "%s/bus/pci/devices/0000:04:00.0/driver", root);
		n = readlink(p, target, sizeof(target) - 1);
		CHECK(n > 0 && (target[n] = '\0', ends_with(target, "/vfio-pci")), "the card stays on vfio-pci");
	}
	free(out);

	/* nvidia already loaded (an early unit of an older install, or modules-load): not loaded again, no wait. */
	act_host("unsel-loaded", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	sim_writef("livepatch.conf", "bdfs=0000:03:00.0\nvfs=4\n");
	memset(&lp_opts, 0, sizeof(lp_opts));
	lp_opts.load_driver = 1;
	CHECK(run_host(livepatch_host, &out) == GS_EXIT_OK && contains(out, "nvidia is already loaded; not loading it again"),
	      "loaded: %s", out);
	log = sim_text("sim.log");
	CHECK(!contains(log, "R modprobe nvidia") && !contains(log, "udevadm"), "no second load: %s", log ? log : "");
	free(log);
	free(out);

	/* A selected card that vfio-pci took (same ID as a passthrough card): activation's refusal names the driver. */
	act_host("unsel-samepair", &topo_default, gpu_ampere_vfio, 0, NULL, root, sizeof(root));
	CHECK(run_host(activate_host, &out) != GS_EXIT_OK &&
	      contains(out, "0000:03:00.0: still bound to vfio-pci after ") &&
	      contains(out, "0000:03:00.0 is bound to vfio-pci, not nvidia"), "selected card on vfio-pci: %s", out);
	free(out);

	/* Console order: the pre-step loads nvidia first; phase C then unloads it, hands the framebuffer over, loads it again. */
	act_host("unsel-console", &topo_display, gpu_display, 1, NULL, root, sizeof(root));
	sim_remove("module/nvidia_drm");
	sim_remove("module/nvidia_modeset");
	sim_remove("module/nvidia");
	sim_writef("livepatch.conf", "bdfs=0000:04:00.0\nvfs=4\n");
	memset(&lp_opts, 0, sizeof(lp_opts));
	lp_opts.load_driver = 1;
	CHECK(run_host(livepatch_host, &out) == GS_EXIT_OK && contains(out, "nvidia loaded after the livepatch"),
	      "pre-step on the display host: %s", out);
	free(out);
	sim_core_unused();
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK && contains(out, "firmware framebuffer simple-framebuffer.0 released"),
	      "activation after the pre-step: %s", out);
	log = sim_text("sim.log");
	CHECK(pos_of(log, "R modprobe nvidia\n") >= 0 && pos_of(log, "R rmmod nvidia\n") > pos_of(log, "R modprobe nvidia\n") &&
	      pos_of(log, "simple-framebuffer.0/driver/unbind") > pos_of(log, "R rmmod nvidia\n") &&
	      pos_of(log, "nvidia_drm modeset=1") > pos_of(log, "simple-framebuffer.0/driver/unbind"),
	      "pre-step load, unload, handoff, display load: %s", log);
	{
		const char *l = log, *second = NULL, *first = strstr(l, "R modprobe nvidia\n");

		if (first)
			second = strstr(first + 1, "R modprobe nvidia\n");
		CHECK(second && second - log > pos_of(log, "simple-framebuffer.0/driver/unbind") &&
		      second - log < pos_of(log, "nvidia_drm modeset=1"), "the second nvidia load is after the handoff, before nvidia_drm: %s", log);
	}
	free(log);
	free(out);

	/*
	 * With the console handoff: nvidia is unloaded for it and loaded again, and the unselected card that the reload
	 * bound is tested after that load, before nvidia_vgpu_vfio, with no unload of nvidia after it.
	 */
	{
		static const struct fx_fn gpu_other05h[] = {
			{ "0000:05:00.0", "2c3a", "030000", NULL },
			{ NULL, NULL, NULL, NULL }
		};
		static const struct fx_topo topo_05h = { "pci0000:00/0000:00:04.0", "0000:05:00.0" };
		long ld, rm, op, vf;

		act_host("unsel-l2-console", &topo_display, gpu_display, 1, NULL, root, sizeof(root));
		make_card(root, &topo_05h, gpu_other05h, 0, NULL);
		set_override(root, &topo_05h, "0000:05:00.0", "");
		sim_core_unused();
		sim.gpu_info = 1;
		sim.open_fail = "/dev/nvidia5";
		sim.open_err = -EIO;
		CHECK(run_host(activate_host, &out) == GS_EXIT_OK &&
		      contains(out, "0000:05:00.0 (10de:2c3a): NVIDIA's driver cannot start this GPU (open /dev/nvidia5: Input/output error). Released:"),
		      "handoff host: the refused card is released: %s", out);
		log = sim_text("sim.log");
		rm = pos_of(log, "R rmmod nvidia\n");
		ld = pos_of(log, "R modprobe nvidia\n");
		op = pos_of(log, "O /dev/nvidia5\n");
		vf = pos_of(log, "R modprobe nvidia_vgpu_vfio\n");
		CHECK(rm >= 0 && ld > rm && op > ld && vf > op && count_of(log, "O /dev/nvidia5\n") == 1 &&
		      pos_of(log, "R rmmod nvidia\n") == pos_of_last(log, "R rmmod nvidia\n"),
		      "rmmod nvidia < modprobe nvidia < the test open < modprobe nvidia_vgpu_vfio, no rmmod after it: %s", log);
		free(log);
		free(out);
	}

	/* status: each meaning, and the boot display mark. */
	fixture("unsel-status", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	rc_without = unsel_status(root, &out);
	CHECK(!contains(out, "NVIDIA GPUs that are not selected"), "no unselected card, no section: %s", out);
	free(out);
	make_card(root, &topo_display, gpu_other04, 1, NULL);
	make_card(root, &topo_05, gpu_3070_05, 0, NULL);
	rc = unsel_status(root, &out);
	CHECK(rc == rc_without, "the section does not change the exit status (%d, %d)", rc, rc_without);
	CHECK(contains(out, "\nNVIDIA GPUs that are not selected:\n0000:04:00.0: 10de:2d04 GeForce RTX 5060 Ti driver none, boot display\n"
			    "  No driver is bound. geforce-sriov does not touch it.\n") &&
	      contains(out, "0000:05:00.0: 10de:2484 GeForce RTX 3070 driver nvidia\n"
			    "  Bound by NVIDIA's driver and not set up for VMs. To use it for VMs, run: sudo geforce-sriov setup\n") &&
	      pos_of(out, "NVIDIA GPUs that are not selected") > pos_of(out, "0000:03:00.0: 10de:2206"),
	      "none and nvidia: %s", out);
	free(out);
	set_override(root, &topo_display, "0000:04:00.0", "vfio-pci");
	unsel_status(root, &out);
	CHECK(contains(out, "0000:04:00.0: 10de:2d04 GeForce RTX 5060 Ti driver none, driver_override=vfio-pci, boot display\n"
			    "  No driver is bound, and driver_override=vfio-pci lets only a driver of that name bind it. geforce-sriov does not touch it.\n"),
	      "override and no driver: %s", out);
	free(out);
	fixture("unsel-status2", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	make_card(root, &topo_display, gpu_other04_vfio, 0, NULL);
	set_override(root, &topo_display, "0000:04:00.0", "vfio-pci");
	unsel_status(root, &out);
	CHECK(contains(out, "0000:04:00.0: 10de:2d04 GeForce RTX 5060 Ti driver vfio-pci, driver_override=vfio-pci\n"
			    "  Kept by vfio-pci (your configuration). geforce-sriov does not touch it.\n"), "vfio-pci: %s", out);
	free(out);
	/* A released card: status says who released it and how to undo it. */
	fixture("unsel-status-released", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	make_card(root, &topo_display, gpu_other04, 0, NULL);
	set_override(root, &topo_display, "0000:04:00.0", GS_UNSELECTED_RELEASED);
	unsel_status(root, &out);
	CHECK(contains(out, "0000:04:00.0: 10de:2d04 GeForce RTX 5060 Ti driver none, driver_override=geforce-sriov-released\n"
			    "  NVIDIA's driver could not start this GPU, so geforce-sriov released it. No driver binds it.\n"
			    "  To ask NVIDIA's driver to bind it again until the next boot, run: `echo > /sys/bus/pci/devices/0000:04:00.0/driver_override && echo 0000:04:00.0 > /sys/bus/pci/drivers_probe`\n"
			    "  A card that driver still cannot start stays without a driver. With VFs on the host, run sudo geforce-sriov check afterwards. If it says NOT READY, stop the VMs and run: sudo geforce-sriov activate\n"
			    "  To keep it on NVIDIA's driver at every boot, write `nvidia` to its driver_override with a udev rule.\n"),
	      "released card in status: %s", out);
	free(out);
	/* sysfs prints (null) for an unset driver_override: that is no override, for nvidia's bind and for status. */
	unsel_host("unsel-null", gpu_other04, "(null)", root, sizeof(root));
	CHECK(run_host(livepatch_host, &out) == GS_EXIT_OK && sim_exists("bus/pci/devices/0000:04:00.0/driver"),
	      "(null) is bound by nvidia: %s", out);
	free(out);
	unsel_status(root, &out);
	CHECK(contains(out, "0000:04:00.0: 10de:2d04 GeForce RTX 5060 Ti driver nvidia\n"
			    "  Bound by NVIDIA's driver and not set up for VMs. To use it for VMs, run: sudo geforce-sriov setup\n") &&
	      !contains(out, "driver_override=") &&
	      !contains(out, "0000:04:00.1"), "(null) is no override, and the audio function is not listed: %s", out);
	free(out);
	/* The audio function of an unselected card never appears. */
	unsel_host("unsel-audio", gpu_other04, NULL, root, sizeof(root));
	unsel_status(root, &out);
	CHECK(contains(out, "0000:04:00.0: 10de:2d04") && !contains(out, "0000:04:00.1"), "audio function not listed: %s", out);
	free(out);
	/* check lists selected cards only: identical with and without an unselected card. */
	{
		char *without;
		int rc_check;

		ready_host("unsel-check", "525", root, sizeof(root));
		rc_check = run_host(check_host, &without);
		make_card(root, &topo_display, gpu_other04, 0, NULL);
		rc = run_host(check_host, &out);
		CHECK(rc == rc_check && strcmp(out, without) == 0, "check unchanged:\n%s\n--\n%s", without, out);
		free(without);
		free(out);
	}

	/* A board that is in no table (it carries its own identity) keeps the wording of an unlisted card. */
	{
		static const struct fx_fn gpu_unlisted04[] = {
			{ "0000:04:00.0", "2c3a", "030000", "nvidia" },
			{ NULL, NULL, NULL, NULL }
		};

		fixture("unsel-status4", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
		make_card(root, &topo_display, gpu_unlisted04, 0, NULL);
		unsel_status(root, &out);
		CHECK(contains(out, "0000:04:00.0: 10de:2c3a (not supported) driver nvidia\n"
				    "  Bound by NVIDIA's driver and not set up for VMs.\n"), "not in any table: %s", out);
		free(out);
	}
}

/* A datagram socket standing in for systemd's $NOTIFY_SOCKET: a path under tmp, or "@name" (abstract). */
static int notify_bind(const char *name)
{
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	size_t n = strlen(name);
	socklen_t len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + n + 1);
	int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0);

	if (fd < 0 || n >= sizeof(sa.sun_path))
		die("notify socket");
	memcpy(sa.sun_path, name, n);
	if (name[0] == '@') {
		sa.sun_path[0] = '\0';
		len--;
	}
	if (bind(fd, (struct sockaddr *)&sa, len))
		die("bind notify socket");
	return fd;
}

/* Every datagram waiting, each followed by ';'. */
static void notify_drain(int fd, char *out, size_t len)
{
	char m[256];
	ssize_t n;

	out[0] = '\0';
	while ((n = recv(fd, m, sizeof(m) - 1, 0)) > 0) {
		m[n] = '\0';
		snprintf(out + strlen(out), len - strlen(out), "%s;", m);
	}
}

static void test_notify(void)
{
	char path[GS_PATH_MAX], got[16384], root[GS_PATH_MAX], *out, *unit;
	int fd;

	/* The wire message: the step's own limit plus the margin, in microseconds. */
	unsetenv("NOTIFY_SOCKET");
	gs_pathf(path, sizeof(path), "%s/notify.sock", tmp);
	unlink(path);
	fd = notify_bind(path);
	gs_notify_extend(5000);
	notify_drain(fd, got, sizeof(got));
	CHECK(got[0] == '\0', "without $NOTIFY_SOCKET nothing is sent: %s", got);
	setenv("NOTIFY_SOCKET", path, 1);
	gs_notify_extend(5000);
	gs_notify_extend(60000);
	gs_notify_extend(0);
	notify_drain(fd, got, sizeof(got));
	CHECK(strcmp(got, "EXTEND_TIMEOUT_USEC=35000000;EXTEND_TIMEOUT_USEC=90000000;EXTEND_TIMEOUT_USEC=30000000;") == 0,
	      "path socket: %s", got);
	/* A name that is neither a path nor an abstract name is ignored, as sd_notify does. */
	setenv("NOTIFY_SOCKET", "notify.sock", 1);
	gs_notify_extend(5000);
	setenv("NOTIFY_SOCKET", "", 1);
	gs_notify_extend(5000);
	notify_drain(fd, got, sizeof(got));
	CHECK(got[0] == '\0', "a relative or empty name sends nothing: %s", got);
	close(fd);
	setenv("NOTIFY_SOCKET", path, 1);
	gs_notify_extend(5000); /* nobody listens: no error, no hang */
	unlink(path);

	snprintf(got, sizeof(got), "@gs-notify-test-%d", (int)getpid());
	fd = notify_bind(got);
	setenv("NOTIFY_SOCKET", got, 1);
	gs_notify_extend(10000);
	notify_drain(fd, got, sizeof(got));
	CHECK(strcmp(got, "EXTEND_TIMEOUT_USEC=40000000;") == 0, "abstract socket: %s", got);
	close(fd);

	/* An activation sends one message per waiting step, each well formed and none shorter than the margin. */
	gs_pathf(path, sizeof(path), "%s/notify-act.sock", tmp);
	unlink(path);
	fd = notify_bind(path);
	setenv("NOTIFY_SOCKET", path, 1);
	act_host("act-notify", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	set_bridge_windows(root, &topo_default, 18, 128);
	set_root_windows(root, 64, 8192);
	sim.grow_windows = 1;
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK, "activate: %s", out);
	free(out);
	unsetenv("NOTIFY_SOCKET");
	notify_drain(fd, got, sizeof(got));
	close(fd);
	unlink(path);
	{
		unsigned int n = 0;
		const char *p = got;

		for (; *p; n++) {
			unsigned long long usec;
			int used = 0;

			CHECK(sscanf(p, "EXTEND_TIMEOUT_USEC=%llu;%n", &usec, &used) == 1 && used > 0 &&
			      usec >= GS_NOTIFY_MARGIN_MS * 1000ull, "a well-formed extension at: %.60s", p);
			if (used <= 0)
				break;
			p += used;
		}
		CHECK(n >= 10 && contains(got, "EXTEND_TIMEOUT_USEC=40000000;"),
		      "the activation extended the timeout before its waiting steps (%u messages): %.200s", n, got);
	}

	/* The units: a modest base timeout and the permission to extend it from the main process, in both boot units. */
	for (int u = 0; u < 2; u++) {
		gs_pathf(path, sizeof(path), "%s/systemd/%s.in", srcdir, u ? GS_UNIT_ACTIVATE_FINISH : GS_UNIT_ACTIVATE);
		unit = slurp(path);
		CHECK(unit && count_of(unit, "\nType=oneshot\n") == 1 && count_of(unit, "\nNotifyAccess=exec\n") == 1 &&
		      count_of(unit, "\nTimeoutStartSec=@START_TIMEOUT@\n") == 1 && count_of(unit, "TimeoutStartSec=") == 1 &&
		      !contains(unit, "TimeoutSec="), "%s extends its own timeout: %s", path, unit ? unit : "(missing)");
		free(unit);
	}
}

/* GS_MAX_PFS cards are accepted by the config, one more is not. */
static void test_many_cards(void)
{
	char text[GS_BDF_LIST_STR_SIZE + 64], err[256];
	struct gs_config c;
	size_t len = 0;

	len += (size_t)snprintf(text + len, sizeof(text) - len, "bdfs=");
	for (unsigned int i = 0; i < GS_MAX_PFS; i++)
		len += (size_t)snprintf(text + len, sizeof(text) - len, "%s0000:%02x:00.0", i ? "," : "", i + 1);
	len += (size_t)snprintf(text + len, sizeof(text) - len, "\n");
	CHECK(gs_config_parse(text, len, &c, err, sizeof(err)) == 0 && c.nbdfs == GS_MAX_PFS &&
	      strcmp(c.bdfs[GS_MAX_PFS - 1].str, "0000:20:00.0") == 0, "%u cards: %s", GS_MAX_PFS, err);
	len--;
	len += (size_t)snprintf(text + len, sizeof(text) - len, ",0000:%02x:00.0\n", GS_MAX_PFS + 1);
	CHECK(gs_config_parse(text, len, &c, err, sizeof(err)) != 0 && contains(err, "more than 32 devices"),
	      "one card more: %s", err);
	/* Every buffer that holds the card list or one entry per card is sized from GS_MAX_PFS. */
	{
		struct gs_module_state m;
		struct gs_dev_nodes dn;

		CHECK(sizeof(m.bdfs) >= GS_BDF_LIST_STR_SIZE, "the loaded module's bdfs fits the longest list");
		CHECK(sizeof("bdfs=") - 1 + GS_BDF_LIST_STR_SIZE > GS_BDF_LIST_STR_SIZE, "modprobe option has room for its prefix");
		CHECK(GS_DEV_NODES_MAX >= GS_MAX_PFS + 8, "device nodes: every GPU plus the seven others");
		CHECK(sizeof(dn.core) >= 15 + 7 * GS_DEV_NODES_MAX, "the nvidia-modprobe -c list fits %u nodes", GS_DEV_NODES_MAX);
	}
}

/*
 * The selection texts at the most cards the module takes: the command that names all of them, in the
 * verdict, in the display forms and in the line status prints, is whole (the 32nd address is
 * in it and the text ends as it should), not cut at a fixed buffer.
 */
static void test_selection_many(void)
{
	char root[GS_PATH_MAX], bdfs[GS_BDF_LIST_STR_SIZE + 16] = "bdfs=", last[64], cmd[GS_SEL_CMD_MAX];
	char tail[96], msg[GS_SEL_MSG_MAX], line[GS_SEL_LINE_MAX], forms[GS_SEL_FORMS_MAX], args[GS_SEL_ARGS_MAX];
	struct gs_config c;
	struct gs_host h;

	for (unsigned int i = 0; i < GS_MAX_PFS; i++)
		snprintf(bdfs + strlen(bdfs), sizeof(bdfs) - strlen(bdfs), "%s0000:%02x:00.0", i ? "," : "", i + 1);
	strcat(bdfs, "\n");
	snprintf(last, sizeof(last), "--device 0000:%02x:00.0", GS_MAX_PFS);
	snprintf(tail, sizeof(tail), "0000:%02x:00.0` to record them", GS_MAX_PFS);
	act_host("sel-many", &topo_default, gpu_ampere, 0, "0/4", root, sizeof(root));
	config_of(&c, bdfs);
	CHECK(c.nbdfs == GS_MAX_PFS, "%u cards in the config", c.nbdfs);
	h = sim_host();
	gs_selection_command(c.bdfs, c.nbdfs, 1, NULL, cmd, sizeof(cmd));
	CHECK(strlen(cmd) < sizeof(cmd) - 1 && strlen(cmd) < GS_SEL_ARGS_MAX && contains(cmd, last) &&
	      contains(cmd, " --disable-d3cold") && !strstr(cmd, "--disable-d3cold --disable-d3cold"),
	      "the command names all %u cards and the option: %s", GS_MAX_PFS, cmd);
	/* The record cannot be read: the verdict names the whole command. */
	sim_writef("state/" GS_SELECTION_NAME, "not a record\n");
	CHECK(gs_selection_verdict(&h, &c, NULL, msg, sizeof(msg)) == 1 && contains(msg, last) &&
	      contains(msg, "--device 0000:01:00.0") && strstr(msg, last)[strlen(last)] == '\n',
	      "the verdict has the whole command with the %uth address: %s", GS_MAX_PFS, msg);
	/* No record of some card: the line says the whole command and ends with its sentence. */
	sim_remove("state/" GS_SELECTION_NAME);
	CHECK(gs_selection_unrecorded(sim.state, &c, line, sizeof(line)) == 1 && contains(line, last) &&
	      contains(line, tail), "the unrecorded line has the whole command: %s", line);
	/* The two display forms each repeat the options. */
	gs_selection_command(c.bdfs, c.nbdfs, 0, NULL, args, sizeof(args));
	CHECK(gs_display_forms(&h, args + strlen("sudo geforce-sriov install "), forms, sizeof(forms)) == 1 &&
	      count_of(forms, last) == 2 && contains(forms, "--display=off\n") && contains(forms, "--nvkms-source PATH\n") &&
	      contains(forms, "sudo ./geforce-sriov install --device"),
	      "both forms carry all cards: %s", forms);
}

/*
 * The start timeout is an upper bound built from activation's own limits (include/gs_lifecycle.h).
 * This fails when a limit or the number of waiting calls in src/activate.c changes without the sum
 * following: update the limits and counts in gs_lifecycle.h, then the expected numbers here.
 */
static void test_start_timeout(void)
{
	static const struct { const char *name; unsigned int value, expect; } limits[] = {
		{ "POLL_MS", POLL_MS, 50 }, { "LIVEPATCH_WAIT_MS", LIVEPATCH_WAIT_MS, 10000 },
		{ "VF_BIND_WAIT_MS", VF_BIND_WAIT_MS, 30000 }, { "ENABLE_RETRY_MS", ENABLE_RETRY_MS, 30000 }, { "ENABLE_PAUSE_MS", ENABLE_PAUSE_MS, 300 },
		{ "MGR_ACTIVE_WAIT_MS", MGR_ACTIVE_WAIT_MS, 30000 },
		{ "VF_ACTIVE_WAIT_MS", VF_ACTIVE_WAIT_MS, 5000 }, { "VF_TYPES_WAIT_MS", VF_TYPES_WAIT_MS, 15000 },
		{ "REMOVE_WAIT_MS", REMOVE_WAIT_MS, 5000 }, { "RETURN_WAIT_MS", RETURN_WAIT_MS, 15000 },
		{ "SRIOV_ATTR_WAIT_MS", SRIOV_ATTR_WAIT_MS, 5000 }, { "FN_RETURN_WAIT_MS", FN_RETURN_WAIT_MS, 5000 },
		{ "BRIDGE_WAKE_MS", BRIDGE_WAKE_MS, 5000 }, { "PF_WAKE_MS", PF_WAKE_MS, 5000 },
		{ "DM_ACTIVE_WAIT_MS", DM_ACTIVE_WAIT_MS, 10000 }, { "SYSFS_DEADLINE_MS", SYSFS_DEADLINE_MS, 10000 },
		{ "RELEASE_WAIT_MS", RELEASE_WAIT_MS, 5000 }, { "GS_BOOT_BIND_WAIT_MS", GS_BOOT_BIND_WAIT_MS, 30000 },
		{ "GS_MODULE_DEADLINE_MS", GS_MODULE_DEADLINE_MS, 60000 }, { "GS_CAPTURE_TIMEOUT_MS", GS_CAPTURE_TIMEOUT_MS, 5000 },
		{ "GS_SLOT_FNS", GS_SLOT_FNS, 8 }, { "GS_ACT_CARD_WRITES", GS_ACT_CARD_WRITES, 37 },
		{ "GS_ACT_MODULE_RUNS", GS_ACT_MODULE_RUNS, 31 }, { "GS_ACTIVATE_CARD_MS", GS_ACTIVATE_CARD_MS, 665000 },
		{ "GS_ACTIVATE_VF_MS", GS_ACTIVATE_VF_MS, 95000 }, { "GS_ACTIVATE_PRESTEP_MS", GS_ACTIVATE_PRESTEP_MS, 460000 },
		{ "GS_UDEV_SETTLE_MS", GS_UDEV_SETTLE_MS, 35000 }, { "GS_ACTIVATE_BASE_MS", GS_ACTIVATE_BASE_MS, 2415000 },
		{ "GS_HOLDER_WAIT_MS", GS_HOLDER_WAIT_MS, 15000 },
		{ "GS_UNSELECTED_OPEN_MS", GS_UNSELECTED_OPEN_MS, 30000 }, { "GS_UNSELECTED_BUDGET_MS", GS_UNSELECTED_BUDGET_MS, 120000 },
		{ "GS_UNSELECTED_CARD_MS", GS_UNSELECTED_CARD_MS, 140000 },
		/* The vGPU types: the type table read, the card's memory read and the three mixed-size captures per card (src/cardplan.c, finish_card). */
		{ "GS_ACTIVATE_TYPES_MS", GS_ACTIVATE_TYPES_MS, 25000 },
	};
	/* How often src/activate.c calls what the sum counts: a new waiting call needs a new term. */
	/*
	 * dm_resume (3 gs_host_run: cat, reset-failed, start) and the reset of the boot unit's failed flag (1) run only in a manual activate, never in the unit, so they are not in the sum.
	 * Also outside the sum: retype VF (1 sysfs_write, 1 gs_host_run, a command of its own that is not the unit) and retype
	 * with no VF, the frame-rate cap keeper (1 gs_host_run, run by geforce-sriov-retype.service, not by the activate unit). keeper_watch's
	 * one gs_host_run is in the sum (GS_ACTIVATE_BASE_MS).
	 */
	static const struct { const char *token; int expect; } sites[] = {
		{ "sysfs_write(h,", 19 }, { "wait_exists(", 7 }, { "wait_attr_eq(", 3 }, { "gs_host_run(", 18 },
		{ "gs_module_load(", 6 }, { "gs_module_unload(", 9 }, { "daemon_start(", 2 }, { "daemon_restart(", 3 },
		{ "ensure_livepatch(", 3 }, { "gs_sleep_ms(", 16 }, { "h->capture(", 1 },
	};
	static const struct { unsigned int cards, vfs, seconds; } rows[] = {
		{ 0, 4, 2657 }, { 1, 4, 3806 }, { 8, 4, 11853 }, { 32, 4, 39441 }, { 1, 1, 3493 },
	};
	char path[GS_PATH_MAX], *src;

	for (unsigned int i = 0; i < sizeof(limits) / sizeof(limits[0]); i++)
		CHECK(limits[i].value == limits[i].expect, "%s is %u; the start timeout was built for %u", limits[i].name,
		      limits[i].value, limits[i].expect);
	gs_pathf(path, sizeof(path), "%s/src/activate.c", srcdir);
	src = slurp(path);
	CHECK(src != NULL, "src/activate.c is readable");
	for (unsigned int i = 0; src && i < sizeof(sites) / sizeof(sites[0]); i++)
		CHECK(count_of(src, sites[i].token) == sites[i].expect,
		      "activate.c has %d uses of %s; the start timeout was built for %d", count_of(src, sites[i].token),
		      sites[i].token, sites[i].expect);
	free(src);
	/* src/cardplan.c: the type table read, the memory read and the mode read (gs_card_mixed_mode) are three of the captures of GS_ACTIVATE_TYPES_MS (the other is mixed_mode_set in activate.c). */
	gs_pathf(path, sizeof(path), "%s/src/cardplan.c", srcdir);
	src = slurp(path);
	CHECK(src && count_of(src, "h->capture(") == 3, "cardplan.c has %d h->capture( sites; the start timeout was built for 3", count_of(src, "h->capture("));
	free(src);
	for (unsigned int r = 0; r < sizeof(rows) / sizeof(rows[0]); r++)
		CHECK(gs_activate_start_timeout_s(rows[r].cards, rows[r].vfs) == rows[r].seconds,
		      "%u cards with %u VFs: %u s, got %u", rows[r].cards, rows[r].vfs, rows[r].seconds,
		      gs_activate_start_timeout_s(rows[r].cards, rows[r].vfs));
	/* install writes it for 1, 8 and 32 cards (the default VF count). */
	for (unsigned int r = 1; r < sizeof(rows) / sizeof(rows[0]); r++) {
		unsigned int n = rows[r].cards;
		char stage[GS_PATH_MAX], p[GS_PATH_MAX], addr[GS_MAX_PFS][24], want[64], *out, *unit;
		const char *args[8 + 2 * GS_MAX_PFS + 1];
		unsigned int k = 0;

		if (rows[r].vfs != GS_DEFAULT_VFS)
			continue;
		snprintf(stage, sizeof(stage), "%s/stage-timeout-%u", tmp, n);
		args[k++] = "install";
		args[k++] = "--destdir";
		args[k++] = stage;
		args[k++] = "--source";
		args[k++] = srcdir;
		args[k++] = "--prefix";
		args[k++] = "/usr";
		for (unsigned int i = 0; i < n; i++) {
			snprintf(addr[i], sizeof(addr[i]), "0000:%02x:00.0", i + 1);
			args[k++] = "--device";
			args[k++] = addr[i];
		}
		args[k] = NULL;
		CHECK(run_cli(&out, NULL, args) == GS_EXIT_OK, "staged install of %u cards: %s", n, out);
		free(out);
		snprintf(want, sizeof(want), "\nTimeoutStartSec=%u\n", rows[r].seconds);
		for (int u = 0; u < 2; u++) {
			gs_pathf(p, sizeof(p), "%s/etc/systemd/system/%s", stage, u ? GS_UNIT_ACTIVATE_FINISH : GS_UNIT_ACTIVATE);
			unit = slurp(p);
			CHECK(unit && count_of(unit, want) == 1 && !contains(unit, "@START_TIMEOUT@"),
			      "%u cards write %s into %s: %s", n, want, p, unit ? unit : "(missing)");
			free(unit);
		}
	}
}

/*
 * The polling loops end on elapsed time: a `systemctl is-active` that takes 1 s per call and never
 * says active ends the manager wait after MGR_ACTIVE_WAIT_MS (30 s) plus one call, not after 600
 * iterations of 1 s.
 */
static void test_poll_elapsed(void)
{
	char root[GS_PATH_MAX], *out;
	long t0, took;

	act_host("act-poll-elapsed", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	sim.mgr_stays_down = 1;
	sim.is_active_delay_ms = 1000;
	t0 = now_ms();
	CHECK(run_host(activate_host, &out) != GS_EXIT_OK, "the manager never becomes active: %s", out);
	took = now_ms() - t0;
	CHECK(contains(out, "nvidia-vgpu-mgr.service is not active 30000 ms after its restart"),
	      "the wait names its limit: %s", out);
	CHECK(took >= 30000 && took < 45000, "the wait ended on elapsed time, after %ld ms", took);
	free(out);
}

/* D163: 1 when the log shows a PF unbound from or bound to nvidia after the manager restart (a re-probe), or no restart at all. */
static int pf_bound_after_daemons(const char *log)
{
	const char *after = log ? strstr(log, "R systemctl restart nvidia-vgpu-mgr.service") : NULL;

	return !after || strstr(after, "drivers/nvidia/unbind ") || strstr(after, "drivers/nvidia/bind ");
}

static void test_activate_rescan(void)
{
	char root[GS_PATH_MAX], *out, *log;

	act_host("act-rescan", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	/* A window too small now, but inside the room above the bridge: the rescan grows it. */
	set_bridge_windows(root, &topo_default, 18, 128);
	set_root_windows(root, 64, 8192);
	sim.grow_windows = 1;
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK, "activate: %s", out);
	log = sim_text("sim.log");
	check_rescan_out(out);
	CHECK(contains(out, "VF resources source=the bridge grows on rescan; the room above it suffices count=4 "
			   "nonprefetch need=2097152 window=18874368 prefetch need=1207959552 window=134217728"),
	      "resource line: %s", out);
	/* Every mandatory order. */
	CHECK(pos_of(log, "W bus/pci/devices/0000:03:00.0/power/control on") > 0 &&
	      pos_of(log, "W devices/pci0000:00/0000:00:02.0/power/control on") <
		      pos_of(log, "W bus/pci/devices/0000:03:00.0/power/control on"),
	      "the bridge is held awake before the PF: %s", log);
	CHECK(pos_of(log, "bus/pci/devices/0000:03:00.1/driver/unbind 0000:03:00.1") > 0 &&
	      pos_of(log, "bus/pci/devices/0000:03:00.1/driver/unbind 0000:03:00.1") <
		      pos_of(log, "bus/pci/devices/0000:03:00.1/remove 1") &&
	      pos_of(log, "bus/pci/devices/0000:03:00.1/remove 1") <
		      pos_of(log, "bus/pci/devices/0000:03:00.0/remove 1"),
	      "audio unbound, removed, then the PF: %s", log);
	CHECK(count_of(log, "/rescan 1") == 1 && pos_of(log, "/rescan 1") > pos_of(log, "0000:03:00.0/remove 1"),
	      "exactly one rescan, after the empty bus: %s", log);
	CHECK(!contains(log, "sriov_numvfs"), "never writes sriov_numvfs: %s", log);
	CHECK(!contains(log, "modprobe -f") && !contains(log, "rmmod -f") && !contains(log, " -f\n"), "never forces an unload: %s", log);
	CHECK(pos_of(log, "R /usr/lib/nvidia/sriov-manage -e 0000:03:00.0") > 0 &&
	      count_of(log, "sriov-manage -e 0000:03:00.0") == 1, "sriov-manage once per card: %s", log);
	CHECK(pos_of(log, "R systemctl restart nvidia-vgpud.service") > 0 &&
	      pos_of(log, "R systemctl restart nvidia-vgpud.service") <
		      pos_of(log, "R systemctl restart nvidia-vgpu-mgr.service"),
	      "vgpud then the manager: %s", log);
	CHECK(!pf_bound_after_daemons(log), "the PF is not re-probed after the daemons: %s", log);
	CHECK(!contains(out, "re-probed"), "no re-probe reported: %s", out);
	CHECK(!sim_exists("state/" GS_ATTEMPT_NAME) && !sim_exists("run/" GS_ACTIVATING_NAME),
	      "guard and activating marker cleared");
	free(log);
	free(out);
}

/* SR-IOV already presented with its VF BARs assigned: enable only, no removal or rescan. */
static void test_activate_enable(void)
{
	char root[GS_PATH_MAX], *out, *log;

	act_host("act-enable", &topo_default, gpu_ampere, 0, "0/4", root, sizeof(root));
	set_vf_bars(root, &topo_default, "0000:03:00.0", 1);
	sim_writef("bus/pci/devices/0000:03:00.0/power/control", "on\n");
	sim_writef("bus/pci/devices/0000:03:00.0/power/runtime_status", "active\n");
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK, "enable: %s", out);
	log = sim_text("sim.log");
	CHECK(!contains(log, "/remove") && !contains(log, "/rescan"), "no removal and no rescan: %s", log);
	CHECK(count_of(log, "sriov-manage -e 0000:03:00.0") == 1 && contains(out, "4 VFs enabled and bound to nvidia"),
	      "VFs enabled once: %s", out);
	CHECK(!contains(out, "0000:03:00.0: was runtime_status="), "no wake when the PF is already active: %s", out);
	/*
	 * sriov-manage -e leaves the card's HDMI audio without a driver (it offers the function to nvidia, which refuses it). Failure named:
	 * `lspci -k` shows no driver on 03:00.1 after activation. The kernel's generic probe gives it back, after the enable.
	 */
	CHECK(pos_of(log, "W bus/pci/drivers_probe 0000:03:00.1") > pos_of(log, "R /usr/lib/nvidia/sriov-manage -e 0000:03:00.0") &&
	      sim_exists("bus/pci/devices/0000:03:00.1/driver") && contains(out, "0000:03:00.1: audio function bound to snd_hda_intel again"),
	      "the HDMI audio is given back after the enable: %s %s", out, log);
	free(log);
	free(out);

	/* A function that had no driver before the enable (the user unbound it) is left as it was. */
	act_host("act-enable-noaudio", &topo_default, gpu_ampere, 0, "0/4", root, sizeof(root));
	set_vf_bars(root, &topo_default, "0000:03:00.0", 1);
	sim_writef("bus/pci/devices/0000:03:00.0/power/control", "on\n");
	sim_writef("bus/pci/devices/0000:03:00.0/power/runtime_status", "active\n");
	sim_remove("bus/pci/devices/0000:03:00.1/driver");
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK, "enable: %s", out);
	log = sim_text("sim.log");
	CHECK(!contains(log, "drivers_probe") && !sim_exists("bus/pci/devices/0000:03:00.1/driver"),
	      "an audio function without a driver before the enable stays without one: %s", log);
	free(log);
	free(out);
}

/* The one-shot vgpud may end inactive; the manager must become active. */
static void test_activate_oneshot(void)
{
	char root[GS_PATH_MAX], *out, *log;

	act_host("act-oneshot", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	sim.vgpud_active = 0; /* is-active says inactive, as a finished oneshot does */
	{
		int rc = run_host(activate_host, &out);

		CHECK(rc == GS_EXIT_OK && contains(out, "activation finished"),
		      "oneshot vgpud counts as success: rc=%d %s", rc, out);
	}
	log = sim_text("sim.log");
	CHECK(contains(log, "R systemctl restart nvidia-vgpud.service") &&
	      !contains(log, "R systemctl is-active --quiet nvidia-vgpud"), "vgpud restarted, never polled: %s", log);
	CHECK(contains(log, "R systemctl restart nvidia-vgpu-mgr.service") &&
	      contains(log, "R systemctl is-active --quiet nvidia-vgpu-mgr.service"),
	      "the manager is restarted and then polled: %s", log);
	free(log);
	free(out);
}

static void build_for(struct gs_build_src *src, const char *dir, int display);

/*
 * A host's NVIDIA vgpuConfig.xml with an Ampere section (525 2Q, 529 8Q) at xml, a memory.total of 10000 MiB for 0000:03:00.0, and a
 * build that carries the type table's entry-acceptance row: what activation needs to write the type table (it refuses otherwise).
 */
static struct gs_build_src lc_row_src;

static void lc_type_table_host(const char *root, const char *xml)
{
	build_for(&lc_row_src, root, 0);
	writef(lc_row_src.record, "kernel=6.8.0\nmodule_build_id=deadbeef01020304\ndisplay=0\nhost_cuda=0\n"
				  "type_table_rows=" GS_TYPE_TABLE_ACCEPT_ROW "\n");
	writef(xml, "<vgpuconfig>\n"
		    "<vgpuType id=\"525\" name=\"NVIDIA RTXA6000-2Q\"><profileSize>0x80000000</profileSize></vgpuType>\n"
		    "<vgpuType id=\"529\" name=\"NVIDIA RTXA6000-8Q\"><profileSize>0x200000000</profileSize></vgpuType>\n"
		    "<pgpu>\n<devId vendorId=\"0x10de\" deviceId=\"0x2230\" subsystemVendorId=\"0x10de\" subsystemId=\"0x0\"/>\n"
		    "<supportedVgpu vgpuId=\"525\">\n<maxVgpus>24</maxVgpus>\n</supportedVgpu>\n"
		    "<supportedVgpu vgpuId=\"529\">\n<maxVgpus>6</maxVgpus>\n</supportedVgpu>\n</pgpu>\n</vgpuconfig>\n");
	sim_writef("nvidia-smi.out", "00000000:03:00.0, 10000\n");
	act_opts.build = &lc_row_src;
}

/*
 * The boot units split one activation where NVIDIA's daemons start (enum gs_act_stage). The first stage enables the VFs and writes the
 * type table nvidia-vgpud reads, never starts or stops a daemon (it is ordered before them: a start would wait for itself, a stop would
 * cancel theirs), clears the lock and keeps the activating record. The finish stage, after systemd started the daemons, restarts
 * neither, writes no type table, and ends the activation. Failure named: the boot journal's "Failed to start nvidia-vgpud" /
 * "Dependency failed for nvidia-vgpu-mgr" pair, and a type table written after vgpud read it.
 */
static void test_boot_stages(void)
{
	char root[GS_PATH_MAX], xml[GS_PATH_MAX], *out, *log, *table;

	act_host("act-stage-enable", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	gs_pathf(xml, sizeof(xml), "%s/vgpuConfig.xml", root);
	lc_type_table_host(root, xml);
	act_opts.vgpu_config = xml;
	act_opts.stage = GS_STAGE_ENABLE;
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK && contains(out, "4 VFs enabled and bound to nvidia") &&
	      contains(out, "NVIDIA's vGPU daemons start next, then " GS_UNIT_ACTIVATE_FINISH " finishes the activation") &&
	      !contains(out, "activation finished"), "enable stage: %s", out);
	free(out);
	log = sim_text("sim.log");
	CHECK(log && !contains(log, "nvidia-vgpud") && !contains(log, "nvidia-vgpu-mgr") && !contains(log, "drivers/nvidia/unbind"),
	      "enable stage: no daemon started or stopped, no re-probe: %s", log ? log : "");
	free(log);
	table = sim_text("state/vgpud-type-table.env");
	CHECK(table && contains(table, "NV_VGPU_CFG_FILE=") && contains(table, "\nGEFORCE_SRIOV_SUBSYSTEM_0000_03_00_0=0x100A\n"),
	      "enable stage: the type table and the subsystem the hook presents (D171) are written in one step before the daemons: %s",
	      table ? table : "(none)");
	free(table);
	CHECK(!sim_exists("state/" GS_ATTEMPT_NAME) && sim_exists("run/" GS_ACTIVATING_NAME),
	      "enable stage: the lock goes, the activating record stays until the finish unit");

	/* systemd starts the daemons from NVIDIA's units; the finish stage then runs. */
	sim_remove("sim.log");
	sim_remove("state/vgpud-type-table.env");
	sim.mgr_active = 1;
	act_opts.stage = GS_STAGE_FINISH;
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK && contains(out, "activation finished") &&
	      contains(out, "nvidia-vgpud and nvidia-vgpu-mgr are started by their own units, after the VFs") &&
	      !contains(out, "sriov-manage"), "finish stage: %s", out);
	free(out);
	log = sim_text("sim.log");
	CHECK(log && !contains(log, "R systemctl restart nvidia-vgpu") && !contains(log, "R systemctl stop nvidia-vgpu") &&
	      !contains(log, "R systemctl start nvidia-vgpu") && !contains(log, "sriov-manage") && !contains(log, "drivers/nvidia/unbind"),
	      "finish stage: the daemons run once, from their units; no PF is re-probed: %s", log ? log : "");
	free(log);
	CHECK(!sim_exists("state/vgpud-type-table.env"), "finish stage: no type table is written after nvidia-vgpud started");
	CHECK(!sim_exists("state/" GS_ATTEMPT_NAME) && !sim_exists("run/" GS_ACTIVATING_NAME), "finish stage: the activation is over");
}

/* MSI-X hidden after the rescan: stop before any VF is enabled, no retry, guard retained. */
static void test_activate_msix(void)
{
	char root[GS_PATH_MAX], *out, *log;

	act_host("act-msix", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	sim.msix_hidden_after_rescan = 1;
	CHECK(run_host(activate_host, &out) == GS_EXIT_FAIL, "msix hidden: %d\n%s", 0, out);
	log = sim_text("sim.log");
	CHECK(contains(out, "came back with MSI-X hidden after the rescan; no VF is enabled and the rescan is not retried"),
	      "msix message: %s", out);
	CHECK(!contains(log, "sriov-manage") && count_of(log, "/rescan 1") == 1 &&
	      !contains(log, "modprobe geforce_sriov"), "no VF enabled, one rescan, no livepatch reload: %s", log);
	CHECK(sim_exists("state/" GS_ATTEMPT_NAME) && sim_exists("run/" GS_ACTIVATING_NAME),
	      "guard and activating marker retained");
	CHECK(contains(out, "activation stopped after it had started to change the GPUs or NVIDIA's modules") &&
	      contains(out, "The activation lock stays set.") && contains(out, "Recovery: do not rescan again"), "stop message: %s", out);
	free(log);
	free(out);

	/* SR-IOV not re-presented after the rescan. */
	act_host("act-nosriov", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	sim.no_sriov_after_rescan = 1;
	CHECK(run_host(activate_host, &out) == GS_EXIT_FAIL &&
	      contains(out, "came back without sriov_totalvfs, so SR-IOV is not presented"), "no SR-IOV: %s", out);
	free(out);

	/* VF BAR rows unassigned after the rescan. */
	act_host("act-nobars", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	sim.zero_vf_bars_after_rescan = 1;
	CHECK(run_host(activate_host, &out) == GS_EXIT_FAIL &&
	      contains(out, "no VF BAR was assigned after the rescan, so enabling VFs would fail") &&
	      contains(out, "Above 4G decoding"), "no VF BARs: %s", out);
	free(out);
}

/* The empty-bus requirement and bounded operations. */
static void test_activate_bounded(void)
{
	char root[GS_PATH_MAX], *out, *log;

	/* Another device appears on the bus between the preflight and the emptiness check: no rescan. */
	act_host("act-neighbour", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	sim.neighbor_on_bus = 1;
	CHECK(run_host(activate_host, &out) == GS_EXIT_COLD_CYCLE && contains(out, "is still on bus 0000:03"),
	      "non-empty bus: %s", out);
	log = sim_text("sim.log");
	CHECK(!contains(log, "/rescan"), "the rescan is not issued: %s", log);
	CHECK(sim_exists("state/" GS_ATTEMPT_NAME), "guard retained");
	free(log);
	free(out);

	/* A remove that completes but leaves the device listed: no rescan, uncertain state. */
	act_host("act-keepremoved", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	sim.keep_removed = 1;
	CHECK(run_host(activate_host, &out) == GS_EXIT_COLD_CYCLE &&
	      contains(out, "is still listed 5000 ms after its remove; do not rescan"), "listed after remove: %s", out);
	log = sim_text("sim.log");
	CHECK(!contains(log, "/rescan"), "no rescan after an incomplete remove: %s", log);
	free(log);
	free(out);

	/* A write whose read-back says something else: refused before anything is removed. */
	act_host("act-lie", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	sim.write_lie = "power/control";
	CHECK(run_host(activate_host, &out) == GS_EXIT_FAIL &&
	      contains(out, "power/control reads 'auto' after writing on; nothing was removed"), "readback: %s", out);
	log = sim_text("sim.log");
	CHECK(!contains(log, "/remove") && !contains(log, "/rescan") && !sim_exists("state/" GS_ATTEMPT_NAME),
	      "nothing removed, guard cleared: %s", log);
	free(log);
	free(out);

	/* A write that times out: exit 5, one attempt, guard and activating marker retained. */
	act_host("act-wtimeout", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	sim.write_timeout = "power/control";
	CHECK(run_host(activate_host, &out) == GS_EXIT_COLD_CYCLE &&
	      contains(out, "did not finish within 10000 ms; whether the bridge is awake is unknown"), "write timeout: %s",
	      out);
	log = sim_text("sim.log");
	CHECK(count_of(log, "power/control on") == 1 && !contains(log, "/remove"), "one attempt, no removal: %s", log);
	CHECK(sim_exists("state/" GS_ATTEMPT_NAME) && sim_exists("run/" GS_ACTIVATING_NAME),
	      "guard and activating marker retained after an uncertain write");
	/* Regression: the retained guard stops every later run before it writes anything. */
	free(log);
	free(out);
	{
		char lp[GS_PATH_MAX];

		gs_pathf(lp, sizeof(lp), "%s/sim.log", sim.root);
		unlink(lp);
	}
	CHECK(run_host(activate_host, &out) == GS_EXIT_COLD_CYCLE && contains(out, "activation lock") &&
	      contains(out, "nothing done"), "a second run with the retained guard: %s", out);
	CHECK(!sim_text("sim.log"), "the retained guard stops the second run before any write");
	free(out);

	/* Stale display modules on a plain host: unloaded drm then modeset, never with any VF present. */
	act_host("act-unload-order", &topo_default, gpu_ampere, 0, "0/4", root, sizeof(root));
	set_vf_bars(root, &topo_default, "0000:03:00.0", 1);
	sim_module("nvidia_drm");
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK, "stale modules: %s", out);
	log = sim_text("sim.log");
	CHECK(pos_of(log, "R rmmod nvidia_drm") > 0 &&
	      pos_of(log, "R rmmod nvidia_drm") < pos_of(log, "R rmmod nvidia_modeset") &&
	      pos_of(log, "R rmmod nvidia_modeset") < pos_of(log, "sriov-manage -e"),
	      "nvidia_drm then nvidia_modeset, before any VF is enabled: %s", log);
	free(log);
	free(out);

	/* An unload that times out: exit 5, one attempt, guard retained. */
	act_host("act-utimeout", &topo_default, gpu_ampere, 0, "0/4", root, sizeof(root));
	set_vf_bars(root, &topo_default, "0000:03:00.0", 1);
	sim_module("nvidia_drm");
	sim.run_timeout = "rmmod nvidia_drm";
	CHECK(run_host(activate_host, &out) == GS_EXIT_COLD_CYCLE &&
	      contains(out, "rmmod nvidia_drm did not finish within 60000 ms; whether it unloaded is unknown") &&
	      contains(out, "An operation did not finish in time, so the state of the GPUs is uncertain. The activation lock stays set.") && contains(out, "Recovery: do not rescan again"), "unload timeout: %s", out);
	log = sim_text("sim.log");
	CHECK(count_of(log, "R rmmod nvidia_drm") == 1 && !contains(log, "R rmmod nvidia_modeset") &&
	      !contains(log, "sriov-manage"), "one unload attempt, no second module unload: %s", log);
	CHECK(sim_exists("state/" GS_ATTEMPT_NAME), "guard retained after an uncertain unload");
	free(log);
	free(out);
}

/* The global zero-VF rule for each unload, and the NVIDIA lock. */
static void test_activate_gates(void)
{
	char root[GS_PATH_MAX], *out, *log;

	/* Another NVIDIA PF has VFs: stale display modules must not be unloaded. */
	act_host("act-anyvf", &topo_default, gpu_ampere, 0, "0/4", root, sizeof(root));
	set_vf_bars(root, &topo_default, "0000:03:00.0", 1);
	sim_module("nvidia_drm");
	{
		static const struct fx_fn spare[] = { { "0000:05:00.0", "2206", "030000", "nvidia" }, { NULL, NULL, NULL, NULL } };
		static const struct fx_topo t5 = { "pci0000:00/0000:00:04.0", "0000:05:00.0" };

		make_card(root, &t5, spare, 0, "4/4");
	}
	CHECK(run_host(activate_host, &out) == GS_EXIT_FAIL &&
	      contains(out, "has sriov_numvfs=4; NVIDIA's display modules are unloaded only while no affected GPU has VFs") &&
	      contains(out, "check reports NOT READY"), "any VFs: %s", out);
	log = sim_text("sim.log");
	CHECK(!contains(log, "rmmod nvidia_drm"), "no display unload: %s", log);
	free(log);
	free(out);

	/* nvidia_uvm loaded with a VF anywhere: refuse before any change. */
	act_host("act-uvm", &topo_default, gpu_ampere, 0, "0/4", root, sizeof(root));
	sim_module("nvidia_uvm");
	{
		static const struct fx_fn spare[] = { { "0000:05:00.0", "2206", "030000", "nvidia" }, { NULL, NULL, NULL, NULL } };
		static const struct fx_topo t5 = { "pci0000:00/0000:00:04.0", "0000:05:00.0" };

		make_card(root, &t5, spare, 0, "4/4");
	}
	CHECK(run_host(activate_host, &out) == GS_EXIT_REFUSED &&
	      contains(out, "nvidia_uvm is loaded and 0000:05:00.0 has sriov_numvfs=4; UVM is unloaded only while no "
			    "VF exists and no user holds it"), "uvm with VFs: %s", out);
	CHECK(!sim_text("sim.log"), "uvm with VFs: nothing written");
	free(out);

	/* A CUDA client holding the UVM node refuses too. */
	act_host("act-cuda", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	sim_module("nvidia_uvm");
	{
		char fd[GS_PATH_MAX], link[GS_PATH_MAX];

		gs_pathf(fd, sizeof(fd), "%s/proc/777/fd", sim.root);
		gs_mkdir_p(fd, 0755);
		gs_pathf(link, sizeof(link), "%s/3", fd);
		link_to("/dev/nvidia-uvm", link);
	}
	CHECK(run_host(activate_host, &out) == GS_EXIT_REFUSED &&
	      contains(out, "process 777 holds /dev/nvidia-uvm. Stop it, then run: sudo geforce-sriov activate"), "cuda client: %s", out);
	free(out);

	/* A program holds a GPU that has to be removed: it is not removed, and nothing else changed. */
	act_host("act-remove-lock", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	sim.lock_denied = 1;
	{
		char fd[GS_PATH_MAX], link[GS_PATH_MAX];

		gs_pathf(fd, sizeof(fd), "%s/proc/777/fd", sim.root);
		gs_mkdir_p(fd, 0755);
		gs_pathf(link, sizeof(link), "%s/3", fd);
		link_to("/dev/nvidia0", link);
	}
	CHECK(run_host(activate_host, &out) == GS_EXIT_REFUSED &&
	      contains(out, "NVIDIA's driver did not grant unbindLock") && contains(out, "it was not removed") &&
	      contains(out, "process 777 holds /dev/nvidia0"), "a held GPU is not removed: %s", out);
	log = sim_text("sim.log");
	CHECK(!contains(log, "/remove") && !contains(log, "/rescan") && contains(log, "unbindLock 1") &&
	      contains(log, "unbindLock 0"), "no removal, and the lock is given back: %s", log);
	CHECK(contains(log, "W bus/pci/drivers_probe 0000:03:00.1") && sim_exists("bus/pci/devices/0000:03:00.1/driver"),
	      "the audio function is bound again: %s", log);
	CHECK(!sim_exists("state/" GS_ATTEMPT_NAME), "no guard after a refusal that removed nothing");
	free(log);
	free(out);
}

static void cold_display_host(const char *name, char *root, size_t len);

/* Display consent, the compositor that is not the manager's, the handoff and the dry run. */
static void test_activate_display(void)
{
	char root[GS_PATH_MAX], *out, *log;

	/* The whole display transaction: framebuffer handoff, display unload, reload after the daemons. */
	act_host("act-display", &topo_display, gpu_display, 1, NULL, root, sizeof(root));
	sim.manager_active = 0; /* the manager is down and this is a manual run: it starts the manager */
	act_opts.boot = 0;
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK, "display activate: %s", out);
	log = sim_text("sim.log");
	CHECK(contains(out, "firmware framebuffer simple-framebuffer.0 released"), "handoff: %s", out);
	CHECK(contains(log, "bus/platform/devices/simple-framebuffer.0/driver/unbind simple-framebuffer.0") &&
	      pos_of(log, "simple-framebuffer.0/driver/unbind") < pos_of(log, "bus/pci/devices/0000:04:00.0/remove 1"),
	      "the firmware framebuffer is released before the removal: %s", log);
	CHECK(pos_of(log, "R rmmod nvidia_drm") > 0 &&
	      pos_of(log, "R rmmod nvidia_drm") < pos_of(log, "R rmmod nvidia_modeset") &&
	      pos_of(log, "R rmmod nvidia_modeset") < pos_of(log, "sriov-manage -e 0000:04:00.0"),
	      "drm then modeset, before any VF is enabled: %s", log);
	CHECK(contains(log, "R modprobe --ignore-install nvidia_drm modeset=1 fbdev=1 gpu_allow=0x400") &&
	      pos_of(log, "R systemctl restart nvidia-vgpu-mgr.service") <
		      pos_of_last(log, "R modprobe --ignore-install nvidia_drm modeset=1 fbdev=1 gpu_allow=0x400"),
	      "the display stack returns after the daemons with the GPU allowlist: %s", log);
	CHECK(count_of(log, "R rmmod nvidia_drm") == 2 && count_of(log, "R modprobe --ignore-install nvidia_drm") == 2,
	      "the initial load and the host-wide unload/reload around sriov-manage: %s", log);
	CHECK(!contains(log, "systemctl stop display-manager"), "an inactive manager is not stopped: %s", log);
	CHECK(contains(log, "R systemctl reset-failed display-manager.service") && contains(log, "R systemctl start display-manager.service") &&
	      pos_of(log, "R systemctl reset-failed geforce-sriov-activate.service") > 0 &&
	      pos_of(log, "R systemctl reset-failed geforce-sriov-activate.service") < pos_of(log, "R systemctl start display-manager.service"),
	      "a manager that is not running is started after a manual activation, and the boot unit's failed flag is reset: %s", log);
	free(log);
	free(out);

	/*
	 * D177: a hand-written equal or fixed share on the GPU that shows the host display. Detects activation that sets the scheduler
	 * there (Xorg then gets no GPU time and the display manager restarts it again and again), a refusal that does not name both
	 * ways out, a check that passes the combination, and a refusal once the host display is off for the GPU.
	 */
	for (int fixed = 0; fixed < 2; fixed++) {
		act_host(fixed ? "act-share-display-fixed" : "act-share-display", &topo_display, gpu_display, 1, NULL, root, sizeof(root));
		sim.manager_active = 0;
		act_opts.boot = 0;
		act_cfg.sched.policy = fixed ? GS_SCHED_FIXED_SHARE : GS_SCHED_EQUAL_SHARE;
		CHECK(run_host(activate_host, &out) == GS_EXIT_REFUSED &&
		      contains(out, "refused, nothing changed: 0000:04:00.0 shows the host display (console or desktop), and ") &&
		      contains(out, fixed ? "fixed share on the same GPU" : "equal share on the same GPU") &&
		      contains(out, "(scheduler.0000:04:00.0=best-effort)") && contains(out, "turn the host display off (display=off)"),
		      "%s share beside the host display: %s", fixed ? "fixed" : "equal", out);
		free(out);
		log = sim_text("sim.log");
		CHECK(!contains(log, "W ") && !contains(log, "set-scheduler-state"), "the refusal changed nothing: %s", log);
		free(log);
		check_cfg = act_cfg;
		CHECK(run_host(check_command_host, &out) != GS_EXIT_OK && contains(out, "FAIL 0000:04:00.0 shows the host display"),
		      "check reports the combination: %s", out);
		free(out);
		check_cfg.display = GS_DISPLAY_OFF;
		run_host(check_command_host, &out);
		CHECK(!contains(out, "shows the host display"), "with the host display off the check names no combination: %s", out);
		free(out);
	}

	/*
	 * D182: with host CUDA on, check warns for each GPU under equal or fixed share, as host CUDA does not run there; a best effort GPU
	 * beside it gets no warning, and host CUDA off none at all. Detects a share GPU taken as one host CUDA can use, and a warning that
	 * fails the check (host CUDA keeps working on the best effort GPU).
	 */
	act_host("check-share-cuda", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	make_card(root, &topo_display, gpu_display, 0, NULL);
	for (int cuda = 1; cuda >= 0; cuda--) {
		config_of(&check_cfg, cuda ? "bdfs=0000:03:00.0,0000:04:00.0\nhost_cuda=on\nscheduler.0000:04:00.0=fixed-share\n" :
					     "bdfs=0000:03:00.0,0000:04:00.0\nhost_cuda=off\nscheduler.0000:04:00.0=fixed-share\n");
		run_host(check_command_host, &out);
		if (cuda)
			CHECK(contains(out, "WARNING 0000:04:00.0 uses fixed share, and host CUDA is on: host CUDA does not run on this GPU while it uses "
					    "fixed share") && !contains(out, "0000:03:00.0 uses ") && !contains(out, "FAIL 0000:04:00.0 uses"),
			      "check warns for the fixed share GPU only: %s", out);
		else
			CHECK(!contains(out, "host CUDA does not run"), "check with host CUDA off: no warning: %s", out);
		free(out);
	}

	/* A running display manager without consent refuses and names the commands. */
	act_host("act-dm", &topo_display, gpu_display, 1, NULL, root, sizeof(root));
	sim.manager_active = 1;
	CHECK(run_host(activate_host, &out) == GS_EXIT_REFUSED &&
	      contains(out, "display-manager.service holds a selected GPU") &&
	      contains(out, "does not stop graphical sessions") &&
	      contains(out, "systemctl stop display-manager.service") && contains(out, "systemctl start display-manager.service"),
	      "no consent: %s", out);
	log = sim_text("sim.log");
	CHECK(!contains(log, "W ") && !sim_exists("state/" GS_ATTEMPT_NAME), "nothing written, no guard: %s", log);
	free(log);
	free(out);

	/* Consent given, but a process still holds a node after the stop: fail without touching the GPU. */
	act_host("act-client", &topo_display, gpu_display, 1, NULL, root, sizeof(root));
	sim.manager_active = 1;
	act_opts.stop_display_manager = 1;
	{
		char fd[GS_PATH_MAX], link[GS_PATH_MAX];

		gs_pathf(fd, sizeof(fd), "%s/proc/8080/fd", sim.root);
		gs_mkdir_p(fd, 0755);
		gs_pathf(link, sizeof(link), "%s/3", fd);
		link_to("/dev/nvidia0", link);
	}
	CHECK(run_host(activate_host, &out) == GS_EXIT_FAIL &&
	      contains(out, "was stopped, but a process still holds a selected GPU's device node") &&
	      contains(out, "Nothing else changed, and display-manager.service is started again"), "client after stop: %s", out);
	log = sim_text("sim.log");
	CHECK(contains(log, "R systemctl stop display-manager.service") &&
	      contains(log, "R systemctl start display-manager.service") && !contains(log, "W "),
	      "manager stopped and started again, nothing written: %s", log);
	free(log);
	free(out);

	/* At boot a holder that does not let go within the wait is refused, and the message names its command (a manual run names it too). */
	act_host("act-boot-holder", &topo_display, gpu_display, 1, NULL, root, sizeof(root));
	act_opts.boot = 1;
	act_opts.boot_wait_ms = 1;
	act_opts.holder_wait_ms = 120;
	{
		char fd[GS_PATH_MAX], link[GS_PATH_MAX];

		gs_pathf(fd, sizeof(fd), "%s/proc/8081/fd", sim.root);
		gs_mkdir_p(fd, 0755);
		gs_pathf(link, sizeof(link), "%s/3", fd);
		link_to("/dev/nvidia0", link);
		sim_writef("proc/8081/comm", "nvidia-smi\n");
	}
	CHECK(run_host(activate_host, &out) == GS_EXIT_REFUSED &&
	      contains(out, "process 8081 (nvidia-smi) holds /dev/nvidia0"), "boot holder named: %s", out);
	free(out);

	/* Consent given and the manager stopped, then the guard cannot be written: the manager is started again. */
	act_host("act-dm-guard", &topo_display, gpu_display, 1, NULL, root, sizeof(root));
	sim.manager_active = 1;
	act_opts.stop_display_manager = 1;
	sim.on_run = "systemctl stop display-manager";
	sim.on_run_path = "state/" GS_ATTEMPT_NAME;
	sim.on_mkdir = "1";
	CHECK(run_host(activate_host, &out) == GS_EXIT_FAIL && contains(out, "cannot write the activation lock") &&
	      !contains(out, "the activation lock stays set"), "guard write fails after the stop: %s", out);
	log = sim_text("sim.log");
	CHECK(log && contains(log, "R systemctl stop display-manager.service") &&
	      contains(log, "R systemctl start display-manager.service") && !contains(log, "W ") && sim.manager_active,
	      "the manager is started again and nothing else is written: %s", log ? log : "");
	{
		char guard[GS_PATH_MAX];
		struct stat st;

		/* What blocked the write is a directory the fixture put there; no guard file exists. */
		gs_pathf(guard, sizeof(guard), "%s/state/" GS_ATTEMPT_NAME, sim.root);
		CHECK(lstat(guard, &st) == 0 && S_ISDIR(st.st_mode), "no guard file was written");
	}
	free(log);
	free(out);

	/* A terminal asks before the display manager is stopped; a yes stops it and starts it again. */
	act_host("act-dm-ask", &topo_display, gpu_display, 1, NULL, root, sizeof(root));
	sim.manager_active = 1;
	{
		int fds[2];

		CHECK(pipe(fds) == 0 && write(fds[1], "y\n", 2) == 2, "pipe");
		close(fds[1]);
		act_opts.boot = 0;
		act_opts.interactive = 1;
		act_opts.in_fd = fds[0];
		run_host(activate_host, &out);
		close(fds[0]);
	}
	log = sim_text("sim.log");
	CHECK(contains(out, "[y/N]") && contains(out, "= --stop-display-manager") &&
	      contains(log, "R systemctl stop display-manager.service") && contains(log, "R systemctl start display-manager.service"),
	      "a yes at the prompt stops the manager and starts it again: %s / %s", out, log);
	free(log);
	free(out);
	/* A no at the prompt, and a run with nobody to ask, refuse and name the flag. */
	act_host("act-dm-ask-no", &topo_display, gpu_display, 1, NULL, root, sizeof(root));
	sim.manager_active = 1;
	{
		int fds[2];

		CHECK(pipe(fds) == 0 && write(fds[1], "n\n", 2) == 2, "pipe");
		close(fds[1]);
		act_opts.boot = 0;
		act_opts.interactive = 1;
		act_opts.in_fd = fds[0];
		CHECK(run_host(activate_host, &out) == GS_EXIT_REFUSED && contains(out, "[y/N]") &&
		      contains(out, "--stop-display-manager"), "a no refuses and names the flag: %s", out);
		close(fds[0]);
	}
	log = sim_text("sim.log");
	CHECK(!contains(log, "systemctl stop display-manager"), "a no stops nothing: %s", log);
	free(log);
	free(out);

	/*
	 * vgpud says the card is not supported, so the manager publishes no types: the run names the card at once instead of waiting
	 * the whole types wait, and the display manager it stopped is started again (its unit may skip the start while the lock is
	 * set, which is said).
	 */
	act_host("act-unsupported", &topo_display, gpu_display, 1, NULL, root, sizeof(root));
	sim.manager_active = 1;
	sim.no_types = 1;
	sim.dm_start_skipped = 1;
	sim.vgpud_journal = "nvidia-vgpud: GPU not supported by vGPU at PCI Id: 0:4:0:0 DevID: 0x10de / 0x2bb5 / 0x10de / 0x8a43";
	act_opts.stop_display_manager = 1;
	act_opts.types_wait_ms = 20000;
	{
		long t0 = now_ms(), took;

		CHECK(run_host(activate_host, &out) != GS_EXIT_OK && contains(out, "0000:04:00.0: nvidia-vgpud reports \"GPU not supported by vGPU\"") &&
		      contains(out, "geforce-sriov report"), "an unsupported card is named: %s", out);
		took = now_ms() - t0;
		CHECK(took < 8000, "no wait for creatable_vgpu_types: %ld ms", took);
	}
	log = sim_text("sim.log");
	CHECK(contains(log, "R systemctl start display-manager.service"), "the manager is started again: %s", log);
	CHECK(contains(out, "did not start: its unit skips the start while the activation lock is set"), "a skipped start is said: %s", out);
	free(log);
	free(out);

	/* A genuinely unreadable plan refuses before any change, distinct from a readable one. */
	act_host("act-unknown-plan", &topo_display, gpu_display, 1, NULL, root, sizeof(root));
	{
		char drm[GS_PATH_MAX];

		gs_pathf(drm, sizeof(drm), "%s/class/drm", sim.root);
		rm_rf(drm);
	}
	CHECK(run_host(activate_host, &out) == GS_EXIT_REFUSED &&
	      contains(out, "the display clients cannot all be inspected") &&
	      contains(out, "cannot list"), "unknown plan: %s", out);
	free(out);

	/* Dry run on a display host names the display steps without writing. */
	act_host("act-dry-display", &topo_display, gpu_display, 1, NULL, root, sizeof(root));
	act_opts.dry_run = 1;
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK &&
	      contains(out, "dry run: every check passed; activation would run, in this order:") &&
	      contains(out, "unload nvidia_drm, then nvidia_modeset") &&
	      contains(out, "load nvidia_modeset gpu_allow=0x400, then nvidia_drm modeset=1 fbdev=1 gpu_allow=0x400") &&
	      !contains(out, "gpu_allow=<display GPU IDs>"),
	      "display dry run: %s", out);
	/* A garbage VF count in the card (an uninitialized field) shows up here as extra type lines. */
	{
		int lines = 0;
		const char *q = out;

		while ((q = strstr(q, "nvidia/current_vgpu_type")) != NULL) {
			lines++;
			q++;
		}
		CHECK(lines == 4, "display dry run lists one type line per configured VF: %d\n%s", lines, out);
	}
	free(out);

	/* Dry run on a plain host: every check passes, nothing is written, the plan names each step. */
	act_host("act-dry", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	act_opts.dry_run = 1;
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK &&
	      contains(out, "dry run: every check passed; activation would run, in this order:") &&
	      contains(out, "remove and rescan the empty bus (bridge held awake, one rescan)") &&
	      contains(out, "systemctl restart nvidia-vgpud.service") &&
	      contains(out, "echo 525 > nvidia/current_vgpu_type"), "dry run: %s", out);
	log = sim_text("sim.log");
	CHECK(!contains(log, "W ") && !sim_exists("state/" GS_ATTEMPT_NAME) && !sim_exists("run/" GS_ACTIVATING_NAME),
	      "dry run writes nothing: %s", log);
	free(log);
	free(out);

	/* No display work on a non-display card. */
	act_host("act-plain", &topo_default, gpu_ampere, 0, "0/4", root, sizeof(root));
	set_vf_bars(root, &topo_default, "0000:03:00.0", 1);
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK && !contains(out, "nvidia_drm") &&
	      !contains(out, "display allowlist"), "plain host: %s", out);
	log = sim_text("sim.log");
	CHECK(!contains(log, "nvidia_drm") && !contains(log, "nvidia_modeset"), "no display modules touched: %s", log);
	free(log);
	free(out);

	/*
	 * Cold display host: the firmware framebuffer is still the only user (no nvidia, no display
	 * modules loaded). The release must happen before the driver binds and before nvidia_drm
	 * loads; that is the order the lifecycle owner fixed.
	 */
	cold_display_host("act-cold-display", root, sizeof(root));
	config_of(&act_cfg, "bdfs=0000:04:00.0\ndisplay=boot-gpu\n");
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK && contains(out, "firmware framebuffer simple-framebuffer.0 released") &&
	      contains(out, "activation finished"), "cold display: %s", out);
	log = sim_text("sim.log");
	CHECK(pos_of(log, "simple-framebuffer.0/driver/unbind") > 0 &&
	      pos_of(log, "simple-framebuffer.0/driver/unbind") < pos_of(log, "R modprobe nvidia\n") &&
	      pos_of(log, "simple-framebuffer.0/driver/unbind") < pos_of(log, "R modprobe --ignore-install nvidia_drm") &&
	      pos_of(log, "simple-framebuffer.0/driver/unbind") < pos_of(log, "bus/pci/devices/0000:04:00.0/remove 1"),
	      "the firmware framebuffer is released before the driver and DRM load, and before the remove: %s", log);
	CHECK(contains(log, "R modprobe nvidia_modeset gpu_allow=0x400\n") &&
	      contains(log, "R modprobe --ignore-install nvidia_drm modeset=1 fbdev=1 gpu_allow=0x400") &&
	      pos_of(log, "R modprobe nvidia_modeset gpu_allow=0x400\n") < pos_of(log, "R modprobe --ignore-install nvidia_drm"),
	      "the display stack loads after the release, nvidia_modeset first, both with the allowlist: %s", log);
	{
		char *allow = sim_text("module/nvidia_modeset/parameters/gpu_allow");

		CHECK(allow && strcmp(allow, "0x400\n") == 0, "nvidia_modeset carries the allowlist: %s", allow ? allow : "(none)");
		free(allow);
	}
	/* Detects the display-off screen note written on a host that keeps its console: display=boot-gpu hands the screen to KMS, so nothing goes to /dev/tty0. */
	CHECK(!contains(log, "dev/tty0"), "display=boot-gpu: no note is written to the screen: %s", log);
	free(log);
	free(out);

	/*
	 * The same boot GPU with the host display off (D147's default): the removal still moves its BARs, so the firmware framebuffer is
	 * released first, and no display module loads. Detects efifb or simpledrm left writing to the card's old address after the rescan.
	 */
	cold_display_host("act-cold-fb-off", root, sizeof(root));
	config_of(&act_cfg, "bdfs=0000:04:00.0\ndisplay=off\n");
	act_opts.dry_run = 1;
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK &&
	      contains(out, "  0000:04:00.0: write a note to the screen (/dev/tty0), then unbind its firmware framebuffer before the removal "
			    "(the host display is off, so the screen keeps the note until the next boot)"),
	      "dry run names the note and the release with the display off: %s", out);
	free(out);
	act_opts.dry_run = 0;
	sim_remove("sim.log");
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK && contains(out, "firmware framebuffer simple-framebuffer.0 released") &&
	      contains(out, "activation finished"), "cold boot GPU, display off: %s", out);
	log = sim_text("sim.log");
	CHECK(pos_of(log, "simple-framebuffer.0/driver/unbind") > 0 &&
	      pos_of(log, "simple-framebuffer.0/driver/unbind") < pos_of(log, "bus/pci/devices/0000:04:00.0/remove 1") &&
	      !contains(log, "nvidia_drm") && !contains(log, "nvidia_modeset"),
	      "display off: the firmware framebuffer is released before the remove, and no display module loads: %s", log);
	/*
	 * The note goes to the screen while the firmware framebuffer still shows it. Detects a note written after the unbind (the screen
	 * never shows it), no note at all, and a note that does not say how to reach the host or how to turn the display on.
	 */
	{
		long at = pos_of(log, "W dev/tty0"), unbind = pos_of(log, "simple-framebuffer.0/driver/unbind");
		char *note = at >= 0 && unbind > at ? strndup(log + at, (size_t)(unbind - at)) : NULL;

		CHECK(at > 0 && unbind > at, "display off: the note is written to /dev/tty0 before the framebuffer is unbound: %s", log);
		CHECK(note && contains(note, "Reach this host over SSH") && contains(note, "setup --display=boot-gpu"),
		      "the note says how to reach the host and how to turn the display on: %s", note ? note : "(no note)");
		free(note);
	}
	free(log);
	free(out);

	/* A note that cannot be written: said, and the activation goes on. Detects a failed screen write that stops the release or the activation. */
	cold_display_host("act-cold-fb-note-fail", root, sizeof(root));
	config_of(&act_cfg, "bdfs=0000:04:00.0\ndisplay=off\n");
	sim.write_fail = "dev/tty0";
	log = NULL;
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK && contains(out, "firmware framebuffer simple-framebuffer.0 released") &&
	      contains(out, "0000:04:00.0: the message for the screen was not written to /dev/tty0 (") && contains(out, "the activation goes on") &&
	      contains(out, "activation finished") && (log = sim_text("sim.log")) && pos_of(log, "W dev/tty0") > 0 &&
	      pos_of(log, "simple-framebuffer.0/driver/unbind") > pos_of(log, "W dev/tty0"),
	      "the note write fails: it is said, the framebuffer is still released, activation exits 0: %s", out);
	sim.write_fail = NULL;
	free(log);
	free(out);

	/* A boot GPU that needs no removal keeps its firmware framebuffer with the display off: nothing moves its BARs. */
	act_host("act-fb-keep", &topo_display, gpu_display, 1, "0/4", root, sizeof(root));
	set_vf_bars(root, &topo_display, "0000:04:00.0", 1);
	act_cfg.display = GS_DISPLAY_OFF;
	log = NULL;
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK && (log = sim_text("sim.log")) && !contains(log, "simple-framebuffer.0/driver/unbind") &&
	      !contains(log, "/remove 1"), "display off, no removal: the firmware framebuffer is left alone: %s", out);
	free(log);
	free(out);

	/*
	 * A headless boot with the display off while nvidia-vgpu-mgr holds /dev/nvidia0 and /dev/nvidiactl: NVIDIA's services draw
	 * nothing on the screen, so the framebuffer is released and the activation proceeds. Detects the release refusing a headless
	 * host for a service, a CUDA job or a VM (the host checks' rule: only a session on the screen counts).
	 */
	cold_display_host("act-cold-fb-svc", root, sizeof(root));
	config_of(&act_cfg, "bdfs=0000:04:00.0\ndisplay=off\n");
	{
		char p[GS_PATH_MAX];

		gs_pathf(p, sizeof(p), "%s/4711/fd", sim.proc);
		gs_mkdir_p(p, 0755);
		gs_pathf(p, sizeof(p), "%s/4711/comm", sim.proc);
		writef(p, "nvidia-vgpu-mgr\n");
		gs_pathf(p, sizeof(p), "%s/4711/fd/3", sim.proc);
		CHECK(symlink("/dev/nvidia0", p) == 0, "fd link %s", p);
		gs_pathf(p, sizeof(p), "%s/4711/fd/4", sim.proc);
		CHECK(symlink("/dev/nvidiactl", p) == 0, "fd link %s", p);
	}
	log = NULL;
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK && contains(out, "firmware framebuffer simple-framebuffer.0 released") &&
	      !contains(out, "4711") && (log = sim_text("sim.log")) && pos_of(log, "simple-framebuffer.0/driver/unbind") > 0,
	      "headless boot, nvidia-vgpu-mgr holds /dev/nvidia0: the release proceeds: %s", out);
	free(log);
	free(out);
}

/* A boot display card that activation finds cold: the firmware framebuffer is the only user, and no nvidia or display module is loaded. */
static void cold_display_host(const char *name, char *root, size_t len)
{
	fixture(name, &topo_display, gpu_display, 1, NULL, root, len);
	set_bridge_windows(root, &topo_display, 18, 1440);
	set_root_windows(root, 64, 8192);
	sim_writef("module/geforce_sriov/refcnt", "0\n");
	sim_writef("module/geforce_sriov/parameters/ari", "Y\n");
	sim_writef("module/geforce_sriov/parameters/msix", "Y\n");
	sim_writef("module/geforce_sriov/parameters/vfs", "4\n");
	sim_writef("module/geforce_sriov/parameters/bdfs", "0000:04:00.0\n");
	sim_writef("kernel/livepatch/geforce_sriov/enabled", "1\n");
	sim_writef("kernel/livepatch/geforce_sriov/transition", "0\n");
	add_firmware_fb(root, &topo_display, "simple-framebuffer.0", "simple-framebuffer");
	{
		char p[GS_PATH_MAX], target[GS_PATH_MAX];

		gs_pathf(p, sizeof(p), "%s/class/graphics/fb0", root);
		gs_mkdir_p(p, 0755);
		gs_pathf(p, sizeof(p), "%s/class/graphics/fb0/device", root);
		gs_pathf(target, sizeof(target), "../../../devices/%s/%s/simple-framebuffer.0",
			 topo_display.bridge_path, topo_display.pf);
		link_to(target, p);
	}
	add_iomem_fw(root, &topo_display, 1);
	gs_copy(sim.display_pf, sizeof(sim.display_pf), topo_display.pf);
	memset(&act_opts, 0, sizeof(act_opts));
	act_opts.boot = 1;
	act_opts.boot_wait_ms = 1;
	act_opts.types_wait_ms = 100;
}

static void cp_type(char *t, size_t len, unsigned int id, const char *name, unsigned int fb, unsigned int size, const char *ids);

/*
 * The types a configuration asks for against what the driver lists. A type the driver does not offer is refused before any type or
 * mode is written (the lock must not be left for a validation). A type that holds fewer VFs than the count types the VFs it holds
 * and says so, instead of stopping with an error halfway.
 */
static void test_activate_types(void)
{
	char root[GS_PATH_MAX], *out, *log;
	int rc;

	/* These cases judge the driver's own list, so nvidia-smi reads no table and the configuration names the type (D167). */
	act_host("act-type-missing", &topo_default, gpu_ampere, 0, "0/4", root, sizeof(root));
	set_vf_bars(root, &topo_default, "0000:03:00.0", 1);
	sim_writef("sim.no_table", "1\n");
	sim_remove("run/" GS_TYPEPLAN_NAME);
	config_of(&act_cfg, "bdfs=0000:03:00.0\ntype.0000:03:00.0=999\n");
	rc = run_host(activate_host, &out);
	log = sim_text("sim.log");
	CHECK(rc != GS_EXIT_OK && contains(out, "this GPU does not offer vGPU type 999 now") && !contains(log, "nvidia/current_vgpu_type") &&
	      !contains(log, "-shm"), "a type the driver does not list: refused before any type is written: rc=%d %s %s", rc, out, log ? log : "");
	free(log);
	free(out);

	/*
	 * Failure named: activation retyped the VFs of the first card, then refused on the second card's type table, and said "nothing
	 * written". Two cards, the VFs of the first carry a type: the type the second card lacks is refused before any write.
	 */
	act_host("act-type-2cards", &topo_default, gpu_ampere, 0, "4/4", root, sizeof(root));
	make_card(root, &topo_display, gpu_display, 0, "0/4");
	set_vf_bars(root, &topo_default, "0000:03:00.0", 1);
	set_vf_bars(root, &topo_display, "0000:04:00.0", 1);
	sim_enable_vfs("0000:03:00.0");
	sim_writef("module/geforce_sriov/parameters/bdfs", "0000:03:00.0,0000:04:00.0\n");
	for (unsigned int fn = 4; fn < 8; fn++) {
		char rel[96];

		snprintf(rel, sizeof(rel), "bus/pci/devices/0000:03:00.%u/nvidia/current_vgpu_type", fn);
		sim_writef(rel, "525\n");
	}
	sim_writef("run/" GS_TYPEPLAN_NAME, "0000:03:00.0 placeable 0\n0000:03:00.0 999 2048 4 0 0\n0000:03:00.0 525 2048 4 0 0\n"
		   "0000:04:00.0 placeable 0\n0000:04:00.0 525 2048 4 0 0\n");
	config_of(&act_cfg, "bdfs=0000:03:00.0,0000:04:00.0\ntype.0000:03:00.0=999\ntype.0000:04:00.0=999\n");
	rc = run_host(activate_host, &out);
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_REFUSED && contains(out, "0000:04:00.0: type 999 is not one of the types this card offers") &&
	      !contains(out, "0000:03:00.0: type 999 is not one") && !contains(log, "nvidia/current_vgpu_type") && !contains(log, "remove 1"),
	      "a type one card lacks: refused over every card before any type write: rc=%d %s %s", rc, out, log ? log : "");
	free(log);
	free(out);

	/* Cards that hold 1 and 2 instances of the type: that many VFs get it, the others are untyped by design, and check does not fail on them. */
	for (unsigned int inst = 1; inst <= 2; inst++) {
		char name[32], want[160], nope[160];

		snprintf(name, sizeof(name), "act-type-%s", inst == 1 ? "one" : "two");
		act_host(name, &topo_default, gpu_ampere, 0, "0/4", root, sizeof(root));
		set_vf_bars(root, &topo_default, "0000:03:00.0", 1);
		sim_writef("sim.no_table", "1\n");
		sim_remove("run/" GS_TYPEPLAN_NAME);
		config_of(&act_cfg, "bdfs=0000:03:00.0\ntype.0000:03:00.0=525\n");
		sim_writef("sim.instances", inst == 1 ? "1\n" : "2\n");
		rc = run_host(activate_host, &out);
		log = sim_text("sim.log");
		snprintf(want, sizeof(want), "type 525 holds %u VF%s on this GPU, so %u of 4 VFs get a vGPU type", inst, inst == 1 ? "" : "s", inst);
		snprintf(nope, sizeof(nope), "0000:03:00.%u (VF of 0000:03:00.0): no vGPU type: vGPU type 525 holds %u", 4 + inst, inst);
		CHECK(rc == GS_EXIT_OK && contains(out, want) && contains(out, nope) && !contains(out, "NOT READY") &&
		      count_of(log, "nvidia/current_vgpu_type 525") == (int)inst,
		      "a type that holds %u VF%s types them, says so, and check reads the others as untyped by design, not failed: rc=%d %s %s", inst,
		      inst == 1 ? "" : "s", rc, out, log ? log : "");
		free(log);
		free(out);
	}

	/* A VF past the instances answers EIO on its list (measured on Blackwell): activation does not wait the types wait for it. */
	act_host("act-type-eio", &topo_default, gpu_ampere, 0, "0/4", root, sizeof(root));
	set_vf_bars(root, &topo_default, "0000:03:00.0", 1);
	sim_writef("sim.no_table", "1\n");
	sim_remove("run/" GS_TYPEPLAN_NAME);
	config_of(&act_cfg, "bdfs=0000:03:00.0\ntype.0000:03:00.0=525\n");
	sim_writef("sim.instances", "2\n");
	sim_writef("sim.types_eio", "1\n");
	act_opts.types_wait_ms = 20000;
	{
		long t0 = now_ms(), took;

		rc = run_host(activate_host, &out);
		took = now_ms() - t0;
		CHECK(rc == GS_EXIT_OK && contains(out, "type 525 holds 2 VFs on this GPU, so 2 of 4 VFs get a vGPU type") && took < 8000,
		      "an unreadable list is not waited for: rc=%d %ld ms %s", rc, took, out);
	}
	act_opts.types_wait_ms = 0;
	free(out);

	/*
	 * D147: only the VFs a VM names get a type at activation; every VF that can get one is powered on, and check reads an unnamed
	 * untyped VF as OK. Detects an activation that types every VF (memory held for no VM), or one that skips the power of a free VF.
	 */
	act_host("act-type-named", &topo_default, gpu_ampere, 0, "0/4", root, sizeof(root));
	set_vf_bars(root, &topo_default, "0000:03:00.0", 1);
	sim_remove(LAB_VM);
	vm_names("901", "0000:03:00", 5, 5);
	rc = run_host(activate_host, &out);
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_OK && count_of(log, "nvidia/current_vgpu_type 525") == 1 && contains(log, "W bus/pci/devices/0000:03:00.5/nvidia/current_vgpu_type 525") &&
	      contains(out, "0000:03:00.4: gate: power/control=on runtime_status=active") && contains(out, "0000:03:00.7: gate: power/control=on runtime_status=active") &&
	      contains(out, "OK 0000:03:00.4 (VF of 0000:03:00.0): no vGPU type until a VM is attached (NVIDIA's default)") &&
	      contains(out, "OK 0000:03:00.5 (VF of 0000:03:00.0): vGPU type 525"),
	      "only the named VF is typed, every VF is powered on, check is OK: rc=%d %s %s", rc, out, log ? log : "");
	free(log);
	free(out);
	/* A second run on the settled host writes nothing: the unnamed VFs are not a reason to run again. */
	sim_remove("sim.log");
	rc = run_host(activate_host, &out);
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_OK && contains(out, "Every selected VF is already configured, so there is nothing to do.") && !contains(log, "current_vgpu_type"),
	      "the host with untyped free VFs is settled: rc=%d %s", rc, out);
	free(log);
	free(out);

	/*
	 * D167, a fresh install's first activation: no type table of an earlier boot and no type key. Once NVIDIA's daemons run, activation
	 * reads the card's table (`nvidia-smi vgpu -c -v`), takes the rule's default from it (here 527, 4Q: the largest Q type that places
	 * 4) and types the VF a libvirt domain names, in the same run. Detects a first boot that leaves the VFs without a type, or one that
	 * types a generation constant.
	 */
	act_host("act-type-fresh", &topo_default, gpu_ampere, 0, "0/4", root, sizeof(root));
	set_vf_bars(root, &topo_default, "0000:03:00.0", 1);
	sim_remove(LAB_VM);
	sim_remove("run/" GS_TYPEPLAN_NAME);
	{
		char t[4096];

		snprintf(t, sizeof(t), "GPU 00000000:03:00.0\n");
		cp_type(t, sizeof(t), 525, "NVIDIA RTXA6000-2Q", 2048, 2, "0 2 4 6 8 10");
		cp_type(t, sizeof(t), 527, "NVIDIA RTXA6000-4Q", 4096, 4, "0 4 8 12");
		cp_type(t, sizeof(t), 528, "NVIDIA RTXA6000-6Q", 6144, 6, "0 6");
		sim_writef("sim.types", t);
	}
	sim_writef("sim.creatable_extra", "527   : NVIDIA RTXA6000-4Q\n");
	vm_names("901", "0000:03:00", 5, 5);
	rc = run_host(activate_host, &out);
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_OK && pos_of(log, "R nvidia-smi vgpu -c -v") >= 0 &&
	      pos_of(log, "R nvidia-smi vgpu -c -v") < pos_of(log, "W bus/pci/devices/0000:03:00.5/nvidia/current_vgpu_type 527") &&
	      count_of(log, "nvidia/current_vgpu_type 527") == 1 && !contains(log, "current_vgpu_type 525") && sim_exists("run/" GS_TYPEPLAN_NAME),
	      "fresh install: the table read after the daemons gives the default 527 to the named VF in the same run: rc=%d %s %s", rc, out,
	      log ? log : "");
	free(log);
	free(out);

	/* The VM files cannot be read: every VF gets its type, and one line says why, so no VM starts without its type. */
	act_host("act-type-unread", &topo_default, gpu_ampere, 0, "0/4", root, sizeof(root));
	set_vf_bars(root, &topo_default, "0000:03:00.0", 1);
	sim_remove(LAB_VM);
	vm_names("901", "0000:03:00", 5, 5);
	{
		char dir[GS_PATH_MAX];

		gs_pathf(dir, sizeof(dir), "%s/etc/libvirt/qemu", sim.root);
		chmod(dir, 0);
		rc = run_host(activate_host, &out);
		chmod(dir, 0755);
	}
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_OK && count_of(log, "nvidia/current_vgpu_type 525") == 4 &&
	      contains(out, "cannot be read, so it is not known which VFs the VMs use. Every VF gets its vGPU type, so that no VM starts without one"),
	      "unreadable VM files: every VF typed, said once: rc=%d %s %s", rc, out, log ? log : "");
	free(log);
	free(out);

	/* A card that needs a rescan for a new count while its VFs are on: the refusal names the step, not only the fact. */
	act_host("act-count-active", &topo_default, gpu_ampere, 0, "4/4", root, sizeof(root));
	set_vf_bars(root, &topo_default, "0000:03:00.0", 0);
	rc = run_host(activate_host, &out);
	CHECK(rc == GS_EXIT_REFUSED && contains(out, "4 virtual functions are active; activation never disables VFs. To apply a changed VF count: stop the VMs of the card, then reboot the machine"),
	      "a count change with VFs on names the apply step: rc=%d %s", rc, out);
	free(out);
}

/* Two cards on two bridges: per-bus rescan, one enable each, display=boot-gpu limits KMS to the boot GPU. */
static void test_activate_mixed(void)
{
	char root[GS_PATH_MAX], *out, *log;
	static const struct fx_topo t4 = { "pci0000:00/0000:00:03.0", "0000:04:00.0" };

	/* 0000:03:00.0 is plain, 0000:04:00.0 is the boot display; one host-wide core serves both. */
	act_host("act-mixed", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	make_card(root, &topo_display, gpu_display, 1, NULL);
	set_bridge_windows(root, &topo_display, 18, 1440);
	sim_module("nvidia_modeset");
	sim_module("nvidia_drm");
	sim_writef("module/geforce_sriov/parameters/bdfs", "0000:03:00.0,0000:04:00.0\n");
	add_firmware_fb(root, &t4, "simple-framebuffer.0", "simple-framebuffer");
	add_iomem_fw(root, &t4, 1);
	gs_copy(sim.display_pf, sizeof(sim.display_pf), "0000:04:00.0");
	act_cfg.nbdfs = 2;
	gs_addr_parse("0000:03:00.0", &act_cfg.bdfs[0]);
	gs_addr_parse("0000:04:00.0", &act_cfg.bdfs[1]);
	act_cfg.display = GS_DISPLAY_BOOT_GPU;
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK, "two cards: %s", out);
	log = sim_text("sim.log");
	CHECK(contains(log, "devices/pci0000:00/0000:00:02.0/pci_bus/0000:03/rescan") &&
	      contains(log, "devices/pci0000:00/0000:00:03.0/pci_bus/0000:04/rescan") &&
	      count_of(log, "/rescan 1") == 2, "one rescan on each card's own bus: %s", log);
	CHECK(count_of(log, "sriov-manage -e") == 2 &&
	      contains(log, "sriov-manage -e 0000:03:00.0") && contains(log, "sriov-manage -e 0000:04:00.0"),
	      "one enable per card: %s", log);
	CHECK(!pf_bound_after_daemons(log), "no PF is re-probed after the daemons: %s", log);
	CHECK(contains(log, "R modprobe --ignore-install nvidia_drm modeset=1 fbdev=1 gpu_allow=0x400") &&
	      !contains(log, "gpu_allow=0x300") && !contains(log, "0x300,0x400"),
	      "the allowlist names only the boot display GPU: %s", log);
	CHECK(count_of(log, "R rmmod nvidia_drm") == 2 && count_of(log, "R modprobe --ignore-install nvidia_drm") == 2,
	      "the initial load and the host-wide unload/reload around sriov-manage: %s", log);
	CHECK(count_of(log, "R systemctl restart nvidia-vgpud.service") == 1,
	      "the host-wide daemons restart once: %s", log);
	CHECK(contains(out, "OK 0000:03:00.4 (VF of 0000:03:00.0)") &&
	      contains(out, "OK 0000:04:00.4 (VF of 0000:04:00.0)"), "both cards' VFs ready: %s", out);
	free(log);
	free(out);
}

/*
 * display=boot-gpu puts KMS on the boot display GPU only, also beside another selected card, so gpu_allow names that one card (D179:
 * NVIDIA's display module hangs when it takes a card that is not the boot display). A selection without any boot display GPU loads
 * no display stack at all rather than an empty allowlist (which would mean every GPU).
 */
static struct gs_build_src kms_src;
static void build_for(struct gs_build_src *src, const char *dir, int display);

static void test_activate_display_two_cards(void)
{
	char root[GS_PATH_MAX], *out, *log;
	static const struct fx_topo t4 = { "pci0000:00/0000:00:03.0", "0000:04:00.0" };

	/* 0000:03:00.0 is plain, 0000:04:00.0 is the boot display. */
	act_host("act-on-mixed", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	make_card(root, &topo_display, gpu_display, 1, NULL);
	set_bridge_windows(root, &topo_display, 18, 1440);
	sim_module("nvidia_modeset");
	sim_module("nvidia_drm");
	sim_writef("module/geforce_sriov/parameters/bdfs", "0000:03:00.0,0000:04:00.0\n");
	add_firmware_fb(root, &t4, "simple-framebuffer.0", "simple-framebuffer");
	add_iomem_fw(root, &t4, 1);
	gs_copy(sim.display_pf, sizeof(sim.display_pf), "0000:04:00.0");
	act_cfg.nbdfs = 2;
	gs_addr_parse("0000:03:00.0", &act_cfg.bdfs[0]);
	gs_addr_parse("0000:04:00.0", &act_cfg.bdfs[1]);
	act_cfg.display = GS_DISPLAY_BOOT_GPU;
	build_for(&kms_src, root, 1);
	writef(kms_src.record, "kernel=6.8.0\nmodule_build_id=deadbeef01020304\ndisplay=1\nhost_cuda=0\n");
	act_opts.build = &kms_src;

	/* The dry run names the allowlist with the boot display GPU only, and writes nothing. */
	act_opts.dry_run = 1;
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK && contains(out, "gpu_allow=0x400") && !contains(out, "0x300,0x400") &&
	      !contains(out, "gpu_allow=<display GPU IDs>"), "display=boot-gpu dry run: %s", out);
	log = sim_text("sim.log");
	CHECK(!contains(log, "W ") && !sim_exists("state/" GS_ATTEMPT_NAME), "display=boot-gpu dry run writes nothing: %s", log);
	free(log);
	free(out);

	/* The run loads nvidia_drm with the boot display GPU alone in gpu_allow. */
	act_opts.dry_run = 0;
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK, "display=boot-gpu two cards: %s", out);
	log = sim_text("sim.log");
	CHECK(contains(log, "R modprobe --ignore-install nvidia_drm modeset=1 fbdev=1 gpu_allow=0x400\n"),
	      "display=boot-gpu names the boot display GPU alone in gpu_allow: %s", log);
	CHECK(count_of(log, "R modprobe --ignore-install nvidia_drm") == 2,
	      "the display stack loads around the VF enable: %s", log);
	free(log);
	free(out);

	/* display=boot-gpu and no selected card boots the display (0 and unknown): no stack, and the plain path still runs. */
	act_host("act-on-noboot", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	make_card(root, &topo_display, gpu_display, 0, NULL);
	set_bridge_windows(root, &topo_display, 18, 1440);
	sim_writef("module/geforce_sriov/parameters/bdfs", "0000:03:00.0,0000:04:00.0\n");
	sim_remove("bus/pci/devices/0000:04:00.0/boot_vga");
	act_cfg.nbdfs = 2;
	gs_addr_parse("0000:03:00.0", &act_cfg.bdfs[0]);
	gs_addr_parse("0000:04:00.0", &act_cfg.bdfs[1]);
	act_cfg.display = GS_DISPLAY_BOOT_GPU;
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK && contains(out, "activation finished"),
	      "display=boot-gpu without a boot display: %s", out);
	log = sim_text("sim.log");
	CHECK(!contains(log, "nvidia_drm") && !contains(log, "nvidia_modeset") &&
	      !sim_exists("module/nvidia_drm") && !sim_exists("module/nvidia_modeset"),
	      "no display stack without a boot display: %s", log);
	free(log);
	free(out);
}

/*
 * A host that a boot activation already finished: four VFs enabled and registered, each with type
 * ("0": none). holder names the client that would deny unbindLock (see sim.lock_holder).
 */
static void rerun_host(const char *name, const char *type, const char *holder, char *root, size_t len)
{
	char rel[128];

	act_host(name, &topo_default, gpu_ampere, 0, "0/4", root, len);
	set_vf_bars(root, &topo_default, "0000:03:00.0", 1);
	sim_writef("bus/pci/devices/0000:03:00.0/power/control", "on\n");
	sim_writef("bus/pci/devices/0000:03:00.0/power/runtime_status", "active\n");
	sim_enable_vfs("0000:03:00.0");
	for (unsigned int i = 4; i <= 7; i++) {
		snprintf(rel, sizeof(rel), "bus/pci/devices/0000:03:00.%u/nvidia/current_vgpu_type", i);
		sim_writef(rel, type);
		/* A host this version activated has its VFs pinned to nvidia. */
		snprintf(rel, sizeof(rel), "bus/pci/devices/0000:03:00.%u/driver_override", i);
		sim_writef(rel, "nvidia\n");
	}
	sim_module("nvidia_vgpu_vfio");
	sim_module("nvidia_uvm");
	/* An active host has the device nodes of its modules: an earlier activation made them. */
	sim_writef("dev/nvidiactl", "");
	sim_writef("dev/nvidia-uvm", "");
	sim_writef("dev/nvidia-uvm-tools", "");
	act_cfg.host_cuda = GS_SW_ON;
	sim.mgr_active = 1;
	sim.lock_holder = holder;
	act_opts.boot = 0;
}

/* A laptop GPU is touched only with the D3cold consent in the config. */
static void test_activate_d3cold_consent(void)
{
	static const struct fx_fn lap[] = {
		{ "0000:03:00.0", "28e0", "030000", "nvidia" },
		{ NULL, NULL, NULL, NULL }
	};
	char root[GS_PATH_MAX], *out;

	act_host("act-laptop", &topo_default, lap, 0, NULL, root, sizeof(root));
	CHECK(run_host(activate_host, &out) == GS_EXIT_REFUSED &&
	      contains(out, "refused, nothing changed: no D3cold consent in the config for laptop GPU 0000:03:00.0") &&
	      contains(out, "geforce-sriov install --device 0000:03:00.0 --disable-d3cold"), "laptop GPU without consent: %s", out);
	CHECK(!sim_text("sim.log") && !sim_exists("state/" GS_ATTEMPT_NAME), "nothing was written");
	free(out);
	act_cfg.d3cold_off = 1;
	run_host(activate_host, &out);
	CHECK(!contains(out, "no D3cold consent"), "with d3cold=off the consent check passes: %s", out);
	free(out);
}

/* The console card needs a removal while another selected card has VFs: nothing is unloaded. */
static void test_activate_handoff_vfs(void)
{
	char root[GS_PATH_MAX], *out;
	static const struct fx_topo t4 = { "pci0000:00/0000:00:03.0", "0000:04:00.0" };

	act_host("act-handoff-vfs", &topo_default, gpu_ampere, 0, "0/4", root, sizeof(root));
	set_vf_bars(root, &topo_default, "0000:03:00.0", 1);
	sim_enable_vfs("0000:03:00.0");
	make_card(root, &topo_display, gpu_display, 1, NULL);
	set_bridge_windows(root, &topo_display, 18, 1440);
	sim_module("nvidia_modeset");
	sim_module("nvidia_drm");
	sim_writef("module/nvidia/refcnt", "0\n");
	sim_writef("module/geforce_sriov/parameters/bdfs", "0000:03:00.0,0000:04:00.0\n");
	add_firmware_fb(root, &t4, "simple-framebuffer.0", "simple-framebuffer");
	add_iomem_fw(root, &t4, 1);
	gs_copy(sim.display_pf, sizeof(sim.display_pf), "0000:04:00.0");
	act_cfg.nbdfs = 2;
	gs_addr_parse("0000:03:00.0", &act_cfg.bdfs[0]);
	gs_addr_parse("0000:04:00.0", &act_cfg.bdfs[1]);
	CHECK(run_host(activate_host, &out) == GS_EXIT_REFUSED &&
	      contains(out, "refused, nothing changed: 0000:03:00.0 has sriov_numvfs=4") &&
	      contains(out, "0000:04:00.0 carries the host console"), "console card with VFs elsewhere: %s", out);
	CHECK(!sim_text("sim.log") && sim_exists("module/nvidia_drm") && sim_exists("module/nvidia") &&
	      !sim_exists("state/" GS_ATTEMPT_NAME), "nothing was unloaded or written");
	free(out);
}

/* One card whose VFs activation has to enable: SR-IOV presented, no VF yet. */
static void enable_host(const char *name, char *root, size_t len)
{
	act_host(name, &topo_default, gpu_ampere, 0, "0/4", root, len);
	set_vf_bars(root, &topo_default, "0000:03:00.0", 1);
	sim.on_run = sim.on_run_path = sim.on_run_write = NULL;
}

/* Gates and stops that end an activation early: each refuses or fails, and none reports success. */
static void test_activate_stops(void)
{
	char root[GS_PATH_MAX], p[GS_PATH_MAX], *out, *log, *text;
	struct gs_build_src src;

	/* The loaded livepatch was loaded for other GPUs, or for another VF count: refused before any write. */
	enable_host("act-lp-bdfs", root, sizeof(root));
	sim_writef("module/geforce_sriov/parameters/bdfs", "0000:05:00.0\n");
	CHECK(run_host(activate_host, &out) == GS_EXIT_REFUSED && contains(out, "loaded with other settings. Reboot to apply the new ones (loaded: ari=Y msix=Y vfs=4 bdfs=0000:05:00.0;") &&
	      !sim_exists("sim.log"), "livepatch loaded for other GPUs: %s", out);
	free(out);
	enable_host("act-lp-vfs", root, sizeof(root));
	sim_writef("module/geforce_sriov/parameters/vfs", "3\n");
	CHECK(run_host(activate_host, &out) == GS_EXIT_REFUSED && contains(out, "(loaded: ari=Y msix=Y vfs=3 bdfs=0000:03:00.0; configured: ari=Y msix=Y vfs=4") &&
	      !sim_exists("sim.log"), "livepatch loaded for another VF count: %s", out);
	free(out);

	/* A build record exists and the module is not that build (a kernel update put the stock module back). */
	enable_host("act-stock-module", root, sizeof(root));
	gs_pathf(p, sizeof(p), "%s/driver-build", root);
	writef(p, "kernel=6.8.0\n");
	memset(&src, 0, sizeof(src));
	src.record = p;
	src.release = "6.8.0";
	src.module = "/nonexistent/nvidia.ko";
	act_opts.build = &src;
	CHECK(run_host(activate_host, &out) == GS_EXIT_REFUSED &&
	      contains(out, "refused, nothing changed: nvidia.ko for 6.8.0 is not") &&
	      contains(out, "build it again for this kernel (`sudo geforce-sriov rebuild`)") && !sim_exists("sim.log"),
	      "module is not the recorded build: %s", out);
	free(out);
	/* No record at all: a warning, and activation goes on. */
	enable_host("act-no-record", root, sizeof(root));
	gs_pathf(p, sizeof(p), "%s/no-driver-build", root);
	act_opts.build = &src;
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK && contains(out, "warning: nvidia.ko for 6.8.0 is not") &&
	      contains(out, "activation finished"), "no build record warns and goes on: %s", out);
	free(out);

	/* Another NVIDIA GPU, not selected, has VFs: the daemon restart would re-register it too. */
	enable_host("act-foreign-vf", root, sizeof(root));
	make_card(root, &topo_display, gpu_display, 0, "0/4");
	set_bridge_windows(root, &topo_display, 18, 1440);
	set_vf_bars(root, &topo_display, "0000:04:00.0", 1);
	sim_enable_vfs("0000:04:00.0");
	CHECK(run_host(activate_host, &out) == GS_EXIT_REFUSED && contains(out, "of 0000:04:00.0: that GPU is not selected") &&
	      !sim_exists("sim.log"), "VFs on a GPU that is not selected: %s", out);
	free(out);

	/* A VF that sriov-manage left without the nvidia driver: no daemon is restarted. */
	enable_host("act-vf-unbound", root, sizeof(root));
	sim.on_run = "sriov-manage -e";
	sim.on_run_path = "bus/pci/devices/0000:03:00.4/driver";
	CHECK(run_host(activate_host, &out) == GS_EXIT_FAIL && !contains(out, "activation finished"), "a VF without a driver: %s", out);
	log = sim_text("sim.log");
	CHECK(log && !contains(log, "R systemctl restart nvidia-vgpud.service"), "no daemon restart after an unbound VF: %s", log);
	free(log);
	free(out);

	/* nvidia-vgpud does not restart: nvidia-vgpu-mgr is not started. */
	enable_host("act-vgpud-fail", root, sizeof(root));
	sim.run_fail = "systemctl restart nvidia-vgpud.service";
	CHECK(run_host(activate_host, &out) == GS_EXIT_FAIL && contains(out, "nvidia-vgpu-mgr was not restarted") &&
	      !contains(out, "activation finished"), "vgpud restart fails: %s", out);
	log = sim_text("sim.log");
	CHECK(log && !contains(log, "nvidia-vgpu-mgr.service"), "the manager is left alone after vgpud failed: %s", log);
	free(log);
	free(out);
	sim.run_fail = NULL;

	/* nvidia-vgpu-mgr does not start: no VF gets its type. */
	enable_host("act-mgr-fail", root, sizeof(root));
	sim.run_fail = "nvidia-vgpu-mgr.service";
	CHECK(run_host(activate_host, &out) == GS_EXIT_FAIL && contains(out, "no VF has its vGPU type yet") &&
	      !contains(out, "activation finished"), "manager start fails: %s", out);
	free(out);
	sim.run_fail = NULL;

	/* A VM took a vGPU between the checks and the vgpud restart: the manager is not restarted. */
	enable_host("act-vm-late", root, sizeof(root));
	sim.on_run = "systemctl restart nvidia-vgpud.service";
	sim.on_run_path = "bus/pci/devices/0000:03:00.4/nvidia/current_vgpu_type";
	sim.on_run_write = "525\n";
	CHECK(run_host(activate_host, &out) == GS_EXIT_FAIL &&
	      contains(out, "VF 0000:03:00.4 has vGPU type 525 since the checks; nvidia-vgpud was restarted and nvidia-vgpu-mgr was not"),
	      "a VM started after the checks: %s", out);
	free(out);

	/* Host CUDA with VFs to enable: loads by name are blocked for the window, and the block is released. */
	enable_host("act-enable-block", root, sizeof(root));
	act_cfg.host_cuda = GS_SW_ON;
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK &&
	      contains(out, "nvidia_drm and nvidia_uvm autoloading is blocked while the VFs are enabled") &&
	      !contains(out, "cannot block module autoloading"), "the enable window is blocked: %s", out);
	text = sim_text("sim.block");
	CHECK(text && contains(text, "install nvidia_drm /bin/false") && contains(text, "install nvidia_uvm /bin/false"),
	      "the block is in place while sriov-manage runs: %s", text ? text : "(no file)");
	free(text);
	gs_pathf(p, sizeof(p), "%s/../modprobe.d/zz-geforce-sriov-enable.conf", sim.run);
	text = slurp(p);
	CHECK(text && contains(text, "# released by geforce-sriov") && !contains(text, "/bin/false"),
	      "the block is released afterwards: %s", text ? text : "(no file)");
	free(text);
	free(out);

	/* The last check decides the exit status: a VF that lost its driver after it was configured is a failure. */
	enable_host("act-final-check", root, sizeof(root));
	act_cfg.host_cuda = GS_SW_ON;
	sim.on_run = "nvidia_uvm";
	sim.on_run_path = "bus/pci/devices/0000:03:00.4/driver";
	CHECK(run_host(activate_host, &out) == GS_EXIT_FAIL && contains(out, "activation finished") &&
	      contains(out, "NOT READY 0000:03:00.4"), "the final check sets the exit status: %s", out);
	free(out);
	sim.on_run = sim.on_run_path = sim.on_run_write = NULL;
}

/*
 * The device nodes of the loaded modules exist when activation ends. Reported on hardware: a
 * container that is given /dev/nvidia-modeset did not start after a boot, because the module was
 * loaded and nothing had made its node.
 */
static void test_activate_nodes(void)
{
	char root[GS_PATH_MAX], *out, *log;

	/* A display build: the modeset node, the control node, the GPU's node and the capability nodes. */
	act_host("nodes-display", &topo_display, gpu_display, 1, NULL, root, sizeof(root));
	sim_writef("proc/driver/nvidia/gpus/0000:04:00.0/information",
		   "Model: \t\t NVIDIA GeForce RTX 3080\nBus Location: \t 0000:04:00.0\nDevice Minor: \t 0\nGPU Excluded:\t No\n");
	sim_writef("proc/driver/nvidia/capabilities/mig/config", "DeviceFileMinor: 1\nDeviceFileMode: 256\nDeviceFileModify: 1\n");
	sim_writef("proc/driver/nvidia/capabilities/mig/monitor", "DeviceFileMinor: 2\nDeviceFileMode: 256\nDeviceFileModify: 1\n");
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK && contains(out, "nvidia-modprobe -c 0 -c 255 -m -f ") &&
	      contains(out, "/driver/nvidia/capabilities/mig/config -f ") && !contains(out, "warning: these device nodes"),
	      "display: the nodes are made: %s", out);
	CHECK(sim_exists("dev/nvidia-modeset") && sim_exists("dev/nvidiactl") && sim_exists("dev/nvidia0") &&
	      sim_exists("dev/nvidia-caps/nvidia-cap1") && sim_exists("dev/nvidia-caps/nvidia-cap2"),
	      "display: every node of the loaded modules exists");
	CHECK(!sim_exists("dev/nvidia-uvm") && !contains(out, "nvidia-modprobe -u"), "display: no UVM node without nvidia_uvm: %s", out);
	CHECK(pos_of(out, "nvidia-modprobe -c 0") < pos_of(out, "activation finished"), "display: before activation ends: %s", out);
	free(out);

	/* Host CUDA: the two UVM nodes, and no modeset node without the module. */
	enable_host("nodes-cuda", root, sizeof(root));
	act_cfg.host_cuda = GS_SW_ON;
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK && contains(out, "nvidia-modprobe -c 255\n") &&
	      contains(out, "nvidia-modprobe -u -c 0\n"), "host CUDA: the nodes are made: %s", out);
	log = sim_text("sim.log");
	CHECK(sim_exists("dev/nvidia-uvm") && sim_exists("dev/nvidia-uvm-tools") && sim_exists("dev/nvidiactl") &&
	      !sim_exists("dev/nvidia-modeset"), "host CUDA: the UVM nodes exist, the modeset node does not");
	CHECK(pos_of(log, "R modprobe nvidia_uvm") < pos_of(log, "R nvidia-modprobe -u -c 0"), "host CUDA: after the module is loaded: %s", log);
	free(log);
	free(out);
	/* A second run finds every node and runs nothing. */
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK && contains(out, "there is nothing to do") &&
	      !contains(out, "nvidia-modprobe"), "host CUDA, again: nothing is run: %s", out);
	free(out);
	/* A node that went away is made again by a run that has nothing else to do. */
	sim_remove("dev/nvidia-uvm-tools");
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK && contains(out, "there is nothing to do") &&
	      contains(out, "nvidia-modprobe -u -c 0\n") && !contains(out, "nvidia-modprobe -c") &&
	      sim_exists("dev/nvidia-uvm-tools"), "host CUDA, a node gone: it is made again: %s", out);
	free(out);

	/* nvidia-modprobe is not installed: a warning with the commands, and activation succeeds. */
	enable_host("nodes-noprogram", root, sizeof(root));
	act_cfg.host_cuda = GS_SW_ON;
	sim.no_nvidia_modprobe = 1;
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK && contains(out, "activation finished") &&
	      contains(out, "warning: these device nodes of NVIDIA's loaded modules do not exist: /dev/nvidiactl, /dev/nvidia-uvm, /dev/nvidia-uvm-tools.") &&
	      contains(out, "nvidia-modprobe, the program of NVIDIA's host driver package that creates them, was not found. To create them, run as root:\n"
			    "  nvidia-modprobe -c 255\n  nvidia-modprobe -u -c 0\n"),
	      "no nvidia-modprobe: a warning, not a failure: %s", out);
	free(out);
	sim.no_nvidia_modprobe = 0;

	/* It fails for one group of nodes: the others are made, and the warning names what is left. */
	enable_host("nodes-fail", root, sizeof(root));
	act_cfg.host_cuda = GS_SW_ON;
	sim.run_fail = "nvidia-modprobe -u";
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK && sim_exists("dev/nvidiactl") &&
	      contains(out, "do not exist: /dev/nvidia-uvm, /dev/nvidia-uvm-tools.") &&
	      contains(out, "`nvidia-modprobe -u -c 0` exited with 1. To create them, run as root:\n  nvidia-modprobe -u -c 0\n") &&
	      !contains(out, "  nvidia-modprobe -c 255"), "nvidia-modprobe fails: %s", out);
	free(out);
	sim.run_fail = NULL;

	/* The dry run names the step. */
	enable_host("nodes-dry", root, sizeof(root));
	act_opts.dry_run = 1;
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK &&
	      contains(out, "  nvidia-modprobe, for each device node of a loaded NVIDIA module that does not exist\n") &&
	      !sim_exists("dev/nvidiactl"), "dry run: %s", out);
	free(out);
	act_opts.dry_run = 0;
}

/* One card whose VFs activation has to enable. */
static void one_card_host(const char *name, const struct fx_fn *fns, char *root, size_t len)
{
	act_host(name, &topo_default, fns, 0, "0/4", root, len);
	set_vf_bars(root, &topo_default, "0000:03:00.0", 1);
	sim_writef("bus/pci/devices/0000:03:00.0/power/control", "on\n");
	sim_writef("bus/pci/devices/0000:03:00.0/power/runtime_status", "active\n");
}

/* The removed fb_placement key, host_desktop, which Ada card is selected, and the VM video memory line of status and check. */
static void test_ada_placement(void)
{
#define FP_PARSE(text) gs_config_parse(text, sizeof(text) - 1, &c, err, sizeof(err))
	struct gs_config c, back;
	char line[768], text[4096], err[256], sys[GS_PATH_MAX], p[GS_PATH_MAX], q[GS_PATH_MAX];

	/* fb_placement was never released: every value of it is an unknown key, and the message is the existing one. */
	CHECK(FP_PARSE("fb_placement=auto\n") != 0 && strcmp(err, "line 1: unknown key 'fb_placement'") == 0, "fb_placement=auto: %s", err);
	CHECK(FP_PARSE("fb_placement=top\n") != 0 && strcmp(err, "line 1: unknown key 'fb_placement'") == 0, "fb_placement=top: %s", err);
	CHECK(FP_PARSE("fb_placement=default\n") != 0 && strcmp(err, "line 1: unknown key 'fb_placement'") == 0, "fb_placement=default: %s", err);
	CHECK(FP_PARSE("ari=on\nfb_placement=auto\n") != 0 && strcmp(err, "line 2: unknown key 'fb_placement'") == 0, "fb_placement after another key: %s", err);
	/* The written config has no placement line, and what it writes reads back. */
	gs_config_defaults(&c);
	CHECK(gs_config_render(&c, text, sizeof(text)) > 0 && !contains(text, "fb_placement") && !contains(text, "placement"),
	      "the rendered config has no placement line: %s", text);
	CHECK(gs_config_parse(text, strlen(text), &back, err, sizeof(err)) == 0, "the written config reads back: %s", err);
	/* host_desktop: on or off; off, which is what an absent key means, is written back as off. auto is gone (D179). */
	CHECK(FP_PARSE("host_desktop=auto\n") != 0 && contains(err, "line 1: host_desktop must be on or off"), "host_desktop=auto: %s", err);
	CHECK(FP_PARSE("display=boot-gpu\nhost_desktop=on\n") == 0 && c.host_desktop == GS_DESKTOP_ON, "host_desktop=on");
	CHECK(FP_PARSE("host_desktop=on\n") != 0 && contains(err, "host_desktop=on needs display=boot-gpu"), "host_desktop=on, display off: %s", err);
	CHECK(FP_PARSE("host_desktop=off\n") == 0 && c.host_desktop == GS_DESKTOP_OFF, "host_desktop=off");
	CHECK(FP_PARSE("host_desktop=maybe\n") != 0 && contains(err, "line 1: host_desktop must be on or off"), "host_desktop=maybe: %s", err);
	CHECK(FP_PARSE("host_desktop=on\nhost_desktop=off\n") != 0, "host_desktop twice: %s", err);
	gs_config_defaults(&c);
	CHECK(c.host_desktop == GS_DESKTOP_OFF, "host_desktop: off by default, also for a config of 0.3.0 that has no such line");
	CHECK(gs_config_render(&c, text, sizeof(text)) > 0 && contains(text, "\nhost_cuda=off\nhost_desktop=off\n"), "off is written after host_cuda: %s", text);
	c.host_desktop = GS_DESKTOP_OFF;
	CHECK(gs_config_render(&c, text, sizeof(text)) > 0 && contains(text, "\nhost_desktop=off\n"), "off is written: %s", text);
	CHECK(gs_config_parse(text, strlen(text), &back, err, sizeof(err)) == 0 && back.host_desktop == GS_DESKTOP_OFF, "and read back: %s", err);

	/* Which selection asks for the Ada placement change: one selected GPU that is Ada. */
	{
		struct gs_addr ampere[1], ada[1], mixed[2], none[1];

		gs_pathf(sys, sizeof(sys), "%s/fp-sys", tmp);
		gs_pathf(p, sizeof(p), "%s/bus/pci/devices/0000:01:00.0/device", sys);
		writef(p, "0x2206\n");
		gs_pathf(p, sizeof(p), "%s/bus/pci/devices/0000:02:00.0/device", sys);
		writef(p, "0x2684\n");
		CHECK(gs_parse_addr_list("bdfs", "0000:01:00.0", ampere, &(unsigned int){ 0 }, err, sizeof(err)) == 0 &&
		      gs_parse_addr_list("bdfs", "0000:02:00.0", ada, &(unsigned int){ 0 }, err, sizeof(err)) == 0 &&
		      gs_parse_addr_list("bdfs", "0000:01:00.0,0000:02:00.0", mixed, &(unsigned int){ 0 }, err, sizeof(err)) == 0 &&
		      gs_parse_addr_list("bdfs", "0000:09:00.0", none, &(unsigned int){ 0 }, err, sizeof(err)) == 0, "fixture addresses: %s", err);
		CHECK(!gs_fb_ada_selected(sys, ampere, 1), "Ampere only: no Ada card");
		CHECK(gs_fb_ada_selected(sys, ada, 1), "Ada only: an Ada card");
		CHECK(gs_fb_ada_selected(sys, mixed, 2), "Ampere and Ada: an Ada card");
		CHECK(!gs_fb_ada_selected(sys, none, 1) && !gs_fb_ada_selected(sys, ampere, 0), "a GPU that is absent or no GPU selected: no Ada card");

		/*
		 * D183: an Ada card has host use when it draws the host console (the boot display GPU with display=boot-gpu) or when
		 * host_cuda=on; the build then carries the ada-placement row beside ada-slot. Detects host use read from display=boot-gpu
		 * on a card that is not the boot display, host CUDA ignored, or host use given to a card of another generation.
		 */
		{
			static const struct { const char *conf; int boot_vga; unsigned int device; int want; } hu[] = {
				{ "bdfs=0000:02:00.0\ndisplay=boot-gpu\n", 1, 0x2684, 1 },
				{ "bdfs=0000:02:00.0\ndisplay=boot-gpu\n", 0, 0x2684, 0 },
				{ "bdfs=0000:02:00.0\ndisplay=off\n", 1, 0x2684, 0 },
				{ "bdfs=0000:02:00.0\ndisplay=off\nhost_cuda=on\n", 0, 0x2684, 1 },
				{ "bdfs=0000:02:00.0\ndisplay=boot-gpu\nhost_cuda=on\n", 0, 0x2684, 1 },
				{ "bdfs=0000:02:00.0\ndisplay=boot-gpu\nhost_cuda=on\n", 1, 0x2b85, 0 },
				{ "bdfs=0000:02:00.0\ndisplay=boot-gpu\nhost_cuda=on\n", 1, 0x2206, 0 },
			};

			gs_pathf(p, sizeof(p), "%s/bus/pci/devices/0000:01:00.0/vendor", sys);
			writef(p, "0x10de\n");
			gs_pathf(p, sizeof(p), "%s/bus/pci/devices/0000:02:00.0/vendor", sys);
			writef(p, "0x10de\n");
			for (size_t k = 0; k < sizeof(hu) / sizeof(hu[0]); k++) {
				struct gs_card card = { .entry = gs_device_lookup(hu[k].device), .boot_vga = hu[k].boot_vga };

				CHECK(gs_config_parse(hu[k].conf, strlen(hu[k].conf), &c, err, sizeof(err)) == 0, "host use case %zu parses: %s", k, err);
				CHECK(gs_card_ada_host_use(&c, &card) == hu[k].want, "host use case %zu (device %04x, boot_vga %d, %s): want %d",
				      k, hu[k].device, hu[k].boot_vga, hu[k].conf, hu[k].want);
				/* The same card in the fixture sysfs: the build's question (--ada-host-use) answers alike. */
				gs_pathf(p, sizeof(p), "%s/bus/pci/devices/0000:02:00.0/device", sys);
				writef(p, "0x%04x\n", hu[k].device);
				gs_pathf(p, sizeof(p), "%s/bus/pci/devices/0000:02:00.0/boot_vga", sys);
				writef(p, "%d\n", hu[k].boot_vga);
				CHECK(gs_fb_ada_host_use(sys, &c) == hu[k].want, "fixture host use case %zu (device %04x, boot_vga %d, %s): want %d",
				      k, hu[k].device, hu[k].boot_vga, hu[k].conf, hu[k].want);
			}
			gs_pathf(p, sizeof(p), "%s/bus/pci/devices/0000:02:00.0/device", sys);
			writef(p, "0x2684\n");
			gs_pathf(p, sizeof(p), "%s/bus/pci/devices/0000:02:00.0/boot_vga", sys);
			writef(p, "0\n");
			CHECK(gs_config_parse("bdfs=0000:01:00.0,0000:02:00.0\nhost_cuda=on\n", strlen("bdfs=0000:01:00.0,0000:02:00.0\nhost_cuda=on\n"),
					      &c, err, sizeof(err)) == 0 && gs_fb_ada_host_use(sys, &c),
			      "Ampere and Ada with host_cuda=on: the Ada card has host use");
			CHECK(gs_config_parse("bdfs=0000:01:00.0\nhost_cuda=on\n", strlen("bdfs=0000:01:00.0\nhost_cuda=on\n"), &c, err, sizeof(err)) == 0 &&
			      !gs_fb_ada_host_use(sys, &c), "Ampere only with host_cuda=on: no Ada host use");
		}
	}

	/* The VM video memory line, from a fixture sysfs: a card 0000:02:00.0 with two VFs. */
	{
		static const char *const vfs[2] = { "0000:02:00.4", "0000:02:00.5" };
		struct gs_addr pf;
		const char *set[3][2] = { { "Not Applicable", "Not Applicable" }, { "0", "2" }, { "Not Applicable", "4" } };

		CHECK(gs_addr_parse("0000:02:00.0", &pf) == 0, "pf address");
		for (unsigned int i = 0; i < 2; i++) {
			gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/nvidia/placement_id", sys, vfs[i]);
			writef(p, "%s\n", set[0][i]);
			gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/physfn", sys, vfs[i]);
			link_to("../0000:02:00.0", p);
			gs_pathf(p, sizeof(p), "%s/bus/pci/devices/0000:02:00.0/virtfn%u", sys, i);
			snprintf(q, sizeof(q), "../%s", vfs[i]);
			link_to(q, p);
		}
		/*
		 * D183: the line weighs the placement against the card's host use. Free memory is right with host use and calls for a
		 * rebuild without it; NVIDIA's fixed slots are right without host use and call for a rebuild with it. Detects a rebuild
		 * asked for on the state the build intends, or none on a driver that no longer matches the card's host use.
		 */
		CHECK(gs_ada_placement_line(sys, &pf, 2, 1, line, sizeof(line)) == 1 &&
		      strcmp(line, "VM video memory: taken from free memory when each VM starts") == 0,
		      "every VF Not Applicable, host use: %s", line);
		CHECK(gs_ada_placement_line(sys, &pf, 2, 0, line, sizeof(line)) == 0 &&
		      strcmp(line, "VM video memory: taken from free memory, and the host no longer uses this card: the running NVIDIA driver "
			     "carries the change for host use. Run: sudo geforce-sriov rebuild, then reboot") == 0,
		      "every VF Not Applicable, no host use: %s", line);
		for (unsigned int k = 1; k < 3; k++) {
			const char *ids = k == 1 ? "0, 2" : "4";
			char want[320];

			for (unsigned int i = 0; i < 2; i++) {
				gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/nvidia/placement_id", sys, vfs[i]);
				writef(p, "%s\n", set[k][i]);
			}
			snprintf(want, sizeof(want), "VM video memory: fixed slots (%s), and the host uses this card: the running NVIDIA driver lacks "
				 "geforce-sriov's change that lets each VM take free memory. Run: sudo geforce-sriov rebuild, then reboot", ids);
			CHECK(gs_ada_placement_line(sys, &pf, 2, 1, line, sizeof(line)) == 0 && strcmp(line, want) == 0,
			      "a VF reads a number (%u), host use: %s", k, line);
			snprintf(want, sizeof(want), "VM video memory: NVIDIA's fixed slot for each VM (%s)", ids);
			CHECK(gs_ada_placement_line(sys, &pf, 2, 0, line, sizeof(line)) == 1 && strcmp(line, want) == 0,
			      "a VF reads a number (%u), no host use: %s", k, line);
		}
		/* A VF with a vGPU type whose file cannot be read, or reads anything else: said. */
		for (unsigned int i = 0; i < 2; i++) {
			gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/nvidia/current_vgpu_type", sys, vfs[i]);
			writef(p, "942\n");
		}
		gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/nvidia/placement_id", sys, vfs[1]);
		unlink(p);
		CHECK(gs_ada_placement_line(sys, &pf, 2, 1, line, sizeof(line)) == 0 &&
		      strcmp(line, "VM video memory: unknown (the VFs' placement cannot be read)") == 0, "a file that cannot be read: %s", line);
		writef(p, "n/a\n");
		CHECK(gs_ada_placement_line(sys, &pf, 2, 0, line, sizeof(line)) == 0 &&
		      strcmp(line, "VM video memory: unknown (the VFs' placement cannot be read)") == 0, "a value that is neither: %s", line);
		/*
		 * B1-c: a VF without a vGPU type has no vGPU, and NVIDIA's driver answers its placement_id with ENXIO (here: no file). The
		 * typed VFs alone decide, and with none the line says when it is known. Detects "unknown" on every Ada host with no VM running.
		 */
		unlink(p);
		gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/nvidia/current_vgpu_type", sys, vfs[1]);
		writef(p, "0\n");
		CHECK(gs_ada_placement_line(sys, &pf, 2, 1, line, sizeof(line)) == 1 &&
		      strcmp(line, "VM video memory: taken from free memory when each VM starts") == 0, "the typed VF alone decides: %s", line);
		gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/nvidia/current_vgpu_type", sys, vfs[0]);
		writef(p, "0\n");
		CHECK(gs_ada_placement_line(sys, &pf, 2, 1, line, sizeof(line)) == 0 &&
		      strcmp(line, "VM video memory: shown once a VF has a vGPU type") == 0, "no VF has a vGPU type: %s", line);
	}
#undef FP_PARSE
}

/*
 * udev's module loading when a GPU comes back from the rescan, and what does and does not stop it.
 * Each case is a defect this project met on hardware: nvidia_drm loaded behind activation's back.
 */
static void test_activate_udev(void)
{
	char root[GS_PATH_MAX], stage[GS_PATH_MAX], p[GS_PATH_MAX], *out, *log, *alias;
	const char *sel[] = { "install", "--destdir", stage, "--source", srcdir, "--prefix", "/usr",
			      "--device", "0000:03:00.0", "--display=off", NULL };

	/* No alias override: udev loads nvidia_drm for the rescanned GPU. It is unloaded before a VF is enabled. */
	act_host("act-udev", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	sim.udev = 1;
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK && contains(out, "activation finished"), "udev autoload: %s", out);
	log = sim_text("sim.log");
	CHECK(pos_of(log, "U udev loads nvidia_drm for 0000:03:00.0") > 0 &&
	      pos_of(log, "U udev loads nvidia_drm for 0000:03:00.0") < pos_of(log, "R rmmod nvidia_drm") &&
	      pos_of(log, "R rmmod nvidia_drm") < pos_of(log, "R rmmod nvidia_modeset") &&
	      pos_of(log, "R rmmod nvidia_modeset") < pos_of(log, "sriov-manage -e") && !sim_exists("module/nvidia_drm"),
	      "the autoloaded display modules are gone before any VF is enabled: %s", log);
	free(log);
	free(out);

	/* A blacklist line and an install rule do not stop udev. */
	act_host("act-udev-blacklist", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	sim.udev = 1;
	sim_writef("etc/modprobe.d/local.conf", "blacklist nvidia_drm\ninstall nvidia_drm /bin/false\n");
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK, "udev with a blacklist: %s", out);
	log = sim_text("sim.log");
	CHECK(contains(log, "U udev loads nvidia_drm for 0000:03:00.0"), "blacklist and install do not stop udev: %s", log);
	free(log);
	free(out);

	/* The alias overrides that install writes do: the file is taken from a staged install as it is. */
	snprintf(stage, sizeof(stage), "%s/stage-udev", tmp);
	CHECK(run_cli(&out, NULL, sel) == GS_EXIT_OK, "staged install for the alias file: %s", out);
	free(out);
	gs_pathf(p, sizeof(p), "%s/etc/modprobe.d/geforce-sriov-autoload.conf", stage);
	alias = slurp(p);
	CHECK(alias != NULL, "install wrote %s", p);
	act_host("act-udev-alias", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	sim.udev = 1;
	sim_writef("etc/modprobe.d/geforce-sriov-autoload.conf", alias ? alias : "");
	free(alias);
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK && contains(out, "activation finished"), "udev with the alias file: %s", out);
	log = sim_text("sim.log");
	CHECK(log && !contains(log, "U udev loads") && !contains(log, "rmmod nvidia_drm"),
	      "install's alias file keeps udev from loading nvidia_drm: %s", log ? log : "");
	free(log);
	free(out);

	/* On the boot display GPU the autoloaded nvidia_drm has no options; the console still gets them. */
	act_host("act-udev-display", &topo_display, gpu_display, 1, NULL, root, sizeof(root));
	sim.udev = 1;
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK && contains(out, "activation finished"), "udev on the display GPU: %s", out);
	log = sim_text("sim.log");
	{
		char *modeset = sim_text("module/nvidia_drm/parameters/modeset");
		char *allow = sim_text("module/nvidia_drm/parameters/gpu_allow");

		CHECK(contains(log, "U udev loads nvidia_drm for 0000:04:00.0") && modeset && modeset[0] == 'Y' && allow &&
		      strncmp(allow, "0x400", 5) == 0, "nvidia_drm ends up loaded with modeset and the allowlist: modeset=%s allow=%s",
		      modeset ? modeset : "(none)", allow ? allow : "(none)");
		free(modeset);
		free(allow);
		allow = sim_text("module/nvidia_modeset/parameters/gpu_allow");
		CHECK(allow && strncmp(allow, "0x400", 5) == 0, "nvidia_modeset ends up loaded with the allowlist: %s",
		      allow ? allow : "(none)");
		free(allow);
	}
	free(log);
	free(out);

	/* A display module that something still uses cannot be unloaded: activation stops before any VF is enabled. */
	enable_host("act-drm-in-use", root, sizeof(root));
	sim_module("nvidia_drm");
	sim_writef("module/nvidia_drm/refcnt", "1\n");
	CHECK(run_host(activate_host, &out) == GS_EXIT_FAIL && contains(out, "rmmod nvidia_drm exited with 1 and the module is still loaded"),
	      "a display module in use: %s", out);
	log = sim_text("sim.log");
	CHECK(log && !contains(log, "sriov-manage") && !contains(log, "rmmod nvidia_modeset"), "nothing after the failed unload: %s",
	      log ? log : "");
	free(log);
	free(out);
}

/*
 * The display fixtures once more with no program holding nvidia: after its display modules are gone the
 * driver itself is unused, and the console handoff unloads it and loads it again. Whether a program
 * holds the driver on the boot path is not established, so both states have to work.
 */
static void test_activate_core_unused(void)
{
	char root[GS_PATH_MAX], *out, *log;
	static const struct fx_topo t4 = { "pci0000:00/0000:00:03.0", "0000:04:00.0" };

	/* One boot display GPU. */
	act_host("act-display-core0", &topo_display, gpu_display, 1, NULL, root, sizeof(root));
	sim_core_unused();
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK && contains(out, "activation finished") &&
	      contains(out, "firmware framebuffer simple-framebuffer.0 released"), "display GPU, driver unused: %s", out);
	log = sim_text("sim.log");
	CHECK(pos_of(log, "R rmmod nvidia_modeset") > 0 && pos_of(log, "R rmmod nvidia\n") > pos_of(log, "R rmmod nvidia_modeset") &&
	      pos_of(log, "R modprobe nvidia\n") > pos_of(log, "R rmmod nvidia\n") &&
	      pos_of(log, "simple-framebuffer.0/driver/unbind") > pos_of(log, "R rmmod nvidia\n") &&
	      pos_of(log, "simple-framebuffer.0/driver/unbind") < pos_of(log, "R modprobe nvidia\n"),
	      "nvidia is unloaded after its display modules, and loaded again after the framebuffer is released: %s", log);
	CHECK(sim_exists("module/nvidia") && sim_exists("module/nvidia_drm") && sim_exists("bus/pci/devices/0000:04:00.0/driver") &&
	      contains(out, "OK 0000:04:00.4 (VF of 0000:04:00.0)"), "the driver, the console and the VFs are up: %s", out);
	free(log);
	free(out);

	/* A plain GPU and the boot display GPU on one host. */
	act_host("act-mixed-core0", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	make_card(root, &topo_display, gpu_display, 1, NULL);
	set_bridge_windows(root, &topo_display, 18, 1440);
	sim_module("nvidia_drm");
	sim_core_unused();
	sim_writef("module/geforce_sriov/parameters/bdfs", "0000:03:00.0,0000:04:00.0\n");
	add_firmware_fb(root, &t4, "simple-framebuffer.0", "simple-framebuffer");
	add_iomem_fw(root, &t4, 1);
	gs_copy(sim.display_pf, sizeof(sim.display_pf), "0000:04:00.0");
	act_cfg.nbdfs = 2;
	gs_addr_parse("0000:03:00.0", &act_cfg.bdfs[0]);
	gs_addr_parse("0000:04:00.0", &act_cfg.bdfs[1]);
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK && contains(out, "activation finished"), "two cards, driver unused: %s", out);
	log = sim_text("sim.log");
	CHECK(count_of(log, "R rmmod nvidia\n") == 1 && count_of(log, "R modprobe nvidia\n") == 1 && count_of(log, "/rescan 1") == 2 &&
	      count_of(log, "sriov-manage -e") == 2, "one unload and one load of the driver, one rescan and one enable per card: %s", log);
	CHECK(contains(out, "OK 0000:03:00.4 (VF of 0000:03:00.0)") && contains(out, "OK 0000:04:00.4 (VF of 0000:04:00.0)"),
	      "both cards' VFs ready: %s", out);
	free(log);
	free(out);
}

/*
 * A host service that polls the GPUs from early boot (`nvidia-smi -L` in a loop, a monitoring exporter) has nvidia, nvidia_uvm and the
 * display modules loaded and holding the boot display card's BAR before the boot unit starts. Failure named: boot activation refused with
 * "its console is in use: 'nvidia' uses memory inside a BAR", left its lock, and the host had no desktop.
 */
static void nvidia_first_host(const char *name, char *root, size_t len)
{
	char p[GS_PATH_MAX];

	act_host(name, &topo_display, gpu_display, 1, NULL, root, len);
	sim_module("nvidia_uvm");
	gs_pathf(p, sizeof(p), "%s/iomem", sim.proc);
	writef(p, "80000000-fbffffff : PCI Bus 0000:00\n"
		  "  90000000-91ffffff : PCI Bus 0000:04\n"
		  "    90000000-90ffffff : %s\n"
		  "      90000000-9007ffff : BOOTFB\n"
		  "      90080000-9008ffff : nvidia\n",
	       topo_display.pf);
}

static void hold_gpu(const char *pid, const char *comm)
{
	char fd[GS_PATH_MAX], link[GS_PATH_MAX], rel[64];

	gs_pathf(fd, sizeof(fd), "%s/proc/%s/fd", sim.root, pid);
	gs_mkdir_p(fd, 0755);
	gs_pathf(link, sizeof(link), "%s/3", fd);
	link_to("/dev/nvidia0", link);
	snprintf(rel, sizeof(rel), "proc/%s/comm", pid);
	sim_writef(rel, comm);
}

static void test_activate_nvidia_first(void)
{
	char root[GS_PATH_MAX], *out, *log;

	/* The client lets go once nvidia_uvm is unloaded: the driver is unloaded too, the console is handed over, and the run finishes. */
	nvidia_first_host("act-nvidia-first", root, sizeof(root));
	sim.on_run = "rmmod nvidia_uvm";
	sim.on_run_path = "module/nvidia/refcnt";
	sim.on_run_write = "0\n";
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK && contains(out, "activation finished") && !contains(out, "its console is in use"),
	      "nvidia loaded first, its client gone: %s", out);
	log = sim_text("sim.log");
	CHECK(pos_of(log, "R rmmod nvidia_uvm") > 0 && pos_of(log, "R rmmod nvidia\n") > pos_of(log, "R rmmod nvidia_uvm") &&
	      pos_of(log, "simple-framebuffer.0/driver/unbind") > pos_of(log, "R rmmod nvidia\n"),
	      "clients, then nvidia, then the console handoff: %s", log);
	CHECK(!sim_exists("state/" GS_ATTEMPT_NAME) && !sim_exists("run/" GS_ACTIVATING_NAME), "no lock or record is left");
	free(log);
	free(out);

	/* A poller that keeps nvidia open past the wait: the console check refuses and says why, nothing is half done, and no lock or record is left. */
	nvidia_first_host("act-nvidia-held", root, sizeof(root));
	CHECK(run_host(activate_host, &out) == GS_EXIT_FAIL && contains(out, "its console is in use: 'nvidia' uses memory inside a BAR") &&
	      contains(out, "nvidia is loaded and in use"), "held nvidia is explained: %s", out);
	log = sim_text("sim.log");
	CHECK(!contains(log, "/remove 1") && !contains(log, "sriov-manage"), "nothing removed: %s", log);
	CHECK(!sim_exists("state/" GS_ATTEMPT_NAME) && !sim_exists("run/" GS_ACTIVATING_NAME),
	      "a refusal that changed nothing leaves no lock and no activating record");
	free(log);
	free(out);
}

/*
 * Failure named: boot activation fails when a monitor polls NVML. The poller (nvidia-smi for 0.2 s every 1.2 s) held the GPU at the one
 * moment sriov-manage -e asked for it, which failed with unbindLock; activation then waited 30 s for VFs that no second run would create.
 */
static void test_activate_enable_poller(void)
{
	char root[GS_PATH_MAX], *out, *log;

	act_host("act-enable-poller", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	sim.run_fail = "sriov-manage -e";
	sim.run_fail_n = 3;
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK && contains(out, "activation finished"),
	      "a holder that lets go between runs still gets its VFs: %s", out);
	log = sim_text("sim.log");
	CHECK(count_of(log, "sriov-manage -e") == 4, "the run is repeated until it works (3 failures, 1 success): %s", log);
	free(log);
	free(out);
}

/*
 * Failure named: after a card was removed and rescanned, sriov-manage -e failed because a program (an NVML poller) held the GPU. The lock
 * stayed, and `activate` and `activate --clear-lock` both demanded a power cycle in the same boot although nothing had faulted. Here the
 * holder never lets go: every run fails, the holder is named, the lock goes, and the gate of the display manager (its drop-in) is open.
 */
static void test_activate_enable_holder(void)
{
	char root[GS_PATH_MAX], *out, *log;

	act_host("act-enable-holder", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	act_opts.enable_retry_ms = 1000;
	hold_gpu("8083", "nvidia-smi\n");
	sim.run_fail = "sriov-manage -e";
	CHECK(run_host(activate_host, &out) == GS_EXIT_FAIL && contains(out, "still has nvidia bound and no VF, so sriov-manage changed nothing: process nvidia-smi (pid 8083) holds /dev/nvidia0") &&
	      contains(out, "no power-off is needed") && !contains(out, "The activation lock stays set") && contains(out, "attempts over"),
	      "holder named after every run failed: %s", out);
	log = sim_text("sim.log");
	CHECK(count_of(log, "sriov-manage -e") >= 2, "more than one run: %s", log);
	free(log);
	CHECK(!sim_exists("state/" GS_ATTEMPT_NAME), "the lock is removed: the card state is known");
	free(out);

	/* The holder is gone: the next activate in the same boot finishes the run. */
	sim.run_fail = NULL;
	{
		char gone[GS_PATH_MAX];

		gs_pathf(gone, sizeof(gone), "%s/proc/8083", sim.root);
		rm_rf(gone);
	}
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK && contains(out, "activation finished"), "same-boot retry: %s", out);
	free(out);
}

/* A module load whose command fails: not loaded is a failure; loaded all the same is uncertain. */
static void test_activate_load_outcomes(void)
{
	char root[GS_PATH_MAX], *out, *log;

	enable_host("act-vfio-absent", root, sizeof(root));
	sim.run_fail = "modprobe nvidia_vgpu_vfio";
	CHECK(run_host(activate_host, &out) == GS_EXIT_FAIL && contains(out, "modprobe nvidia_vgpu_vfio exited with 1;") &&
	      !contains(out, "activation finished"), "the module is not loaded: %s", out);
	log = sim_text("sim.log");
	CHECK(log && !contains(log, "systemctl restart nvidia-vgpud.service") && !sim_exists("module/nvidia_vgpu_vfio"),
	      "no daemon is restarted without the module: %s", log ? log : "");
	free(log);
	free(out);

	enable_host("act-vfio-noisy", root, sizeof(root));
	sim.run_noisy = "modprobe nvidia_vgpu_vfio";
	CHECK(run_host(activate_host, &out) == GS_EXIT_COLD_CYCLE && contains(out, "but the module is loaded") &&
	      !contains(out, "activation finished"), "the command fails and the module is loaded: %s", out);
	log = sim_text("sim.log");
	CHECK(log && !contains(log, "systemctl restart nvidia-vgpud.service") && sim_exists("module/nvidia_vgpu_vfio") &&
	      sim_exists("state/" GS_ATTEMPT_NAME), "nothing goes on from an unknown load, and the guard stays: %s", log ? log : "");
	free(log);
	free(out);
}

/* What the VF enable needs from the host, and that activation asks before it changes anything. */
static void test_enable_prereq(void)
{
	char root[GS_PATH_MAX], p[GS_PATH_MAX], why[512] = "", *out;
	struct gs_config cfg;

	gs_config_defaults(&cfg);
	gs_pathf(p, sizeof(p), "%s/prereq/sriov-manage", tmp);
	gs_copy(cfg.sriov_manage, sizeof(cfg.sriov_manage), p);
	CHECK(gs_enable_prereq(&cfg, why, sizeof(why)) && contains(why, "install NVIDIA's vGPU host driver"),
	      "sriov-manage missing: %s", why);
	writef(p, "#!/bin/sh\n");
	chmod(p, 0644);
	CHECK(gs_enable_prereq(&cfg, why, sizeof(why)) && contains(why, "is not an executable file"), "not executable: %s", why);
	chmod(p, 0775);
	CHECK(gs_enable_prereq(&cfg, why, sizeof(why)) && contains(why, "is not root-owned or is group/world-writable"),
	      "not root's, or writable by others: %s", why);

	/* A host without sriov-manage is refused before the guard or any write. */
	act_host("act-prereq", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	sim.prereq_missing = 1;
	CHECK(run_host(activate_host, &out) == GS_EXIT_REFUSED && contains(out, "refused, nothing changed:") &&
	      contains(out, "install NVIDIA's vGPU host driver"), "activation without sriov-manage: %s", out);
	CHECK(!sim_exists("sim.log") && !sim_exists("state/" GS_ATTEMPT_NAME), "nothing was written and no guard was set");
	free(out);
	sim.prereq_missing = 0;
}

/* How often the simulated host's log holds text. */
static unsigned int log_count(const char *log, const char *text)
{
	unsigned int n = 0;

	for (const char *at = log; at && (at = strstr(at, text)); at += strlen(text))
		n++;
	return n;
}

static void sim_no_injection(void)
{
	sim.write_timeout = sim.write_timeout_value = sim.on_run = sim.on_write = sim.on_run_path = NULL;
	sim.on_run_write = sim.on_mkdir = NULL;
	sim.write_timeout_after = 0;
}

/* A bounded write that does not finish is uncertain state wherever it happens: exit 5, the guard set, no second try. */
static void test_activate_write_timeouts(void)
{
	char root[GS_PATH_MAX], *out, *log;

	/* The short path of a rerun: the vGPU type write of the first VF does not finish. */
	rerun_host("act-finish-ttimeout", "0\n", "mgr", root, sizeof(root));
	sim_no_injection();
	sim.write_timeout = "nvidia/current_vgpu_type";
	CHECK(run_host(activate_host, &out) == GS_EXIT_COLD_CYCLE &&
	      contains(out, "writing the vGPU type did not finish within") && contains(out, "The activation lock is set.") &&
	      !contains(out, "activation finished"), "type write timeout on the short path: %s", out);
	log = sim_text("sim.log");
	CHECK(sim_exists("state/" GS_ATTEMPT_NAME) && sim_exists("run/" GS_ACTIVATING_NAME) &&
	      log_count(log, "nvidia/current_vgpu_type 525") == 1, "guard and record kept, one write only: %s", log ? log : "");
	free(log);
	free(out);

	/* The same for the power write of a VF. */
	rerun_host("act-finish-ptimeout", "0\n", "mgr", root, sizeof(root));
	sim_no_injection();
	sim_writef("bus/pci/devices/0000:03:00.4/power/control", "auto\n");
	sim.write_timeout = "0000:03:00.4/power/control";
	CHECK(run_host(activate_host, &out) == GS_EXIT_COLD_CYCLE &&
	      contains(out, "writing on to power/control did not finish within") && contains(out, "The activation lock is set."),
	      "power write timeout on the short path: %s", out);
	log = sim_text("sim.log");
	CHECK(sim_exists("state/" GS_ATTEMPT_NAME) && sim_exists("run/" GS_ACTIVATING_NAME) &&
	      log_count(log, "0000:03:00.4/power/control on") == 1 && !contains(log, "0000:03:00.5/"),
	      "guard and record kept, one write, no later VF: %s", log ? log : "");
	free(log);
	free(out);

	/* The rollback of a wake: giving the PF's power/control back does not finish. One try, exit 5, guard kept. */
	act_host("act-unwake-timeout", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	sim_no_injection();
	sim.lock_denied = 1;
	sim.write_timeout = "0000:03:00.0/power/control";
	sim.write_timeout_value = "auto";
	CHECK(run_host(activate_host, &out) == GS_EXIT_COLD_CYCLE &&
	      contains(out, "restoring power/control=auto did not finish within") && contains(out, "the activation lock stays set"),
	      "rollback write timeout: %s", out);
	log = sim_text("sim.log");
	CHECK(sim_exists("state/" GS_ATTEMPT_NAME) && log_count(log, "0000:03:00.0/power/control auto") == 1 &&
	      !contains(log, "/remove 1"), "guard kept, the restore is tried once, nothing removed: %s", log ? log : "");
	free(log);
	free(out);

	/* The guard cannot be updated right before a removal: NVIDIA's lock is not taken and nothing is removed. */
	act_host("act-guard-fail", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	sim_no_injection();
	sim.on_write = "0000:03:00.1/driver/unbind";
	sim.on_run_path = "state/" GS_ATTEMPT_NAME;
	sim.on_mkdir = "1";
	CHECK(run_host(activate_host, &out) != GS_EXIT_OK && contains(out, "cannot update the activation lock") &&
	      contains(out, "nothing removed"), "guard update fails before a removal: %s", out);
	log = sim_text("sim.log");
	{
		char *lock = sim_text("proc/driver/nvidia/gpus/0000:03:00.0/unbindLock");

		CHECK(log && !contains(log, "unbindLock 1") && !contains(log, "/remove 1") && lock && lock[0] == '0' &&
		      contains(log, "W bus/pci/drivers_probe 0000:03:00.1"),
		      "the lock is not held, nothing is removed, the audio function is bound again: %s", log ? log : "");
		free(lock);
	}
	free(log);
	free(out);
	sim_no_injection();
}

/* What the driver step's result line tells install: whether the run changed a module or the plugin. */
static void test_driver_result(void)
{
	static const struct {
		const char *line;
		enum gs_driver_result want;
	} c[] = {
		{ "install_result=unchanged", GS_DRIVER_UNCHANGED },
		{ "install_result=changed", GS_DRIVER_CHANGED },
		{ "install_result=something-new", GS_DRIVER_CHANGED },
		/* A message is not the result, whatever it says. */
		{ "geforce-sriov-driver: already prepared for 6.8.0 (module abc); nothing to do", GS_DRIVER_CHANGED },
		{ "geforce-sriov-driver: NVIDIA's module and plugin are prepared", GS_DRIVER_CHANGED },
	};
	char script[GS_PATH_MAX], log[GS_PATH_MAX], why[256];
	const char *argv[] = { script, NULL };

	gs_pathf(script, sizeof(script), "%s/driver-result.sh", tmp);
	gs_pathf(log, sizeof(log), "%s/driver-result.log", tmp);
	for (size_t i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
		enum gs_driver_result got = (enum gs_driver_result)-1;

		writef(script, "#!/bin/sh\nprintf '%%s\\n' \"%s\"\n", c[i].line);
		chmod(script, 0755);
		CHECK(gs_driver_step(argv, log, why, sizeof(why), &got) == 0 && got == c[i].want, "driver result for: %s (got %d)",
		      c[i].line, (int)got);
	}
	/* A step that fails reports a change: nothing may be concluded from it. */
	writef(script, "#!/bin/sh\necho 'install_result=unchanged'\nexit 3\n");
	{
		enum gs_driver_result got = GS_DRIVER_UNCHANGED;

		CHECK(gs_driver_step(argv, log, why, sizeof(why), &got) == 3 && got == GS_DRIVER_CHANGED,
		      "a failing step reports a change (got %d)", (int)got);
	}
}

/* The read-only commands and the root check, through the built CLI. */
static void test_cli_smoke(void)
{
	char root[GS_PATH_MAX], cfg[GS_PATH_MAX], *out;
	const char *devices[] = { "devices", NULL }, *uninstall[] = { "uninstall", NULL };
	const char *status[] = { "status", "--sysfs-root", root, "--config", cfg, NULL };

	CHECK(run_cli(&out, NULL, devices) == GS_EXIT_OK && contains(out, "10de:2204 Ampere    GA102  GeForce RTX 3090\n") &&
	      contains(out, "10de:2684 Ada       AD102  GeForce RTX 4090\n") && contains(out, "10de:2d04 Blackwell GB206  GeForce RTX 5060 Ti\n"),
	      "devices lists the table: %s", out);
	free(out);
	CHECK(run_cli(&out, NULL, uninstall) == GS_EXIT_REFUSED && contains(out, "uninstall needs root. Run: sudo geforce-sriov uninstall"),
	      "uninstall needs root: %s", out);
	free(out);
	fixture("smoke", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	gs_pathf(cfg, sizeof(cfg), "%s/config", root);
	writef(cfg, "bdfs=0000:03:00.0\n");
	CHECK(run_cli(&out, NULL, status) == GS_EXIT_FAIL && contains(out, "\n0 of 1 GPUs ready.\n") &&
	      contains(out, "Next: sudo geforce-sriov ") && contains(out, "\nhost desktop: off\n"), "status on a host that is not activated: %s", out);
	free(out);
	{
		const char *gone[] = { "doctor", NULL };
		const char *dry_stage[] = { "install", "--dry-run", "--destdir", root, NULL };

		CHECK(run_cli(&out, NULL, gone) == GS_EXIT_USAGE && contains(out, "unknown command 'doctor'"),
		      "doctor is not a command: %s", out);
		free(out);
		CHECK(run_cli(&out, NULL, dry_stage) == GS_EXIT_USAGE && contains(out, "install --dry-run checks the GPU"),
		      "install --dry-run takes no --destdir: %s", out);
		free(out);
	}
}

/* report removes the private details of a text and keeps what a reader needs. */
static void test_report_redact(void)
{
	struct gs_redactor r;
	char *out;
	const char *in =
		"ip 192.168.1.20 and 10.0.0.46:8080 and 2001:db8::1 and fe80::1ff:fe23:4567:890a\n"
		"mac aa:bb:cc:dd:ee:ff and AA-BB-CC-DD-EE-FF\n"
		"uuid GPU-12345678-1234-1234-1234-123456789abc and MIG-12345678-1234-1234-1234-123456789abc\n"
		"Serial Number : 1424723012345\n"
		"board serial=0324\n"
		"serial\n"
		"host labbox and labbox.example.com and user alice in /home/alice/x and alice-pc\n"
		"ServerAddress=lic.example.com\n"
		"Token file /etc/nvidia/ClientConfigToken/client_configuration_token_11-16.tok\n"
		"license server 10.1.2.3 refused\n"
		"run on pve with pve-manager/8.3.2 and kernel 6.8.12-4-pve\n"
		"keep 0000:03:00.0 10de:2783 580.159.01 7.0.14-16-pve 12:34:56 NVRM: Xid 79 std::string 1.2.3\n";

	gs_redactor_init(&r);
	gs_redactor_add_host(&r, "labbox.example.com");
	gs_redactor_add_user(&r, "alice");
	gs_redactor_add_host(&r, "pve");
	gs_redactor_add_user(&r, "root");
	CHECK(r.nhost == 3 && r.nuser == 1, "root is not private, every host name is: %u hosts, %u users", r.nhost, r.nuser);
	out = gs_redact(&r, in);
	CHECK(out != NULL, "redact returns text");
	CHECK(!contains(out, "192.168.1.20") && !contains(out, "10.0.0.46") && !contains(out, "2001:db8") &&
	      !contains(out, "fe80::") && !contains(out, "10.1.2.3") && r.n_ip == 4, "IP addresses (%u): %s", r.n_ip, out);
	CHECK(contains(out, "ip <ip> and <ip>:8080 and <ip> and <ip>\n"), "IPs become <ip>: %s", out);
	CHECK(!contains(out, "aa:bb:cc") && !contains(out, "AA-BB-CC") && r.n_mac == 2 && contains(out, "mac <mac> and <mac>\n"),
	      "MAC addresses (%u): %s", r.n_mac, out);
	CHECK(!contains(out, "12345678-1234") && r.n_uuid == 2 && contains(out, "uuid <uuid> and <uuid>\n"),
	      "GPU UUIDs (%u): %s", r.n_uuid, out);
	CHECK(!contains(out, "1424723012345") && !contains(out, "0324") && r.n_serial == 3 &&
	      contains(out, "Serial Number : <serial removed>\n") && contains(out, "board serial= <serial removed>\n") &&
	      contains(out, "\n<serial line removed>\n"), "serial numbers (%u): %s", r.n_serial, out);
	CHECK(!contains(out, "labbox") && !contains(out, "alice ") && !contains(out, "/alice/") &&
	      contains(out, "host <hostname> and <hostname> and user <user> in /home/<user>/x and alice-pc\n") &&
	      contains(out, "run on <hostname> with pve-manager/8.3.2 and kernel 6.8.12-4-pve\n") && r.n_name == 5,
	      "host and user names (%u): %s", r.n_name, out);
	CHECK(!contains(out, "lic.example.com") && !contains(out, "client_configuration_token") && r.n_license == 3 &&
	      contains(out, "<line removed>\n<line removed>\n<line removed>\n"),
	      "client configuration and licensing lines (%u): %s", r.n_license, out);
	CHECK(contains(out, "keep 0000:03:00.0 10de:2783 580.159.01 7.0.14-16-pve 12:34:56 NVRM: Xid 79 std::string 1.2.3\n"),
	      "PCI addresses, IDs and versions stay: %s", out);
	free(out);
}

static void test_report_log_filter(void)
{
	char log[4096] = "";
	unsigned int omitted = 99;
	char *out;

	for (int i = 0; i < 10; i++) {
		char line[128];

		snprintf(line, sizeof(line), "[%d.0] unrelated line %d\n", i, i);
		strcat(log, line);
		snprintf(line, sizeof(line), "[%d.1] NVRM: line %d\n", i, i);
		strcat(log, line);
	}
	strcat(log, "[11.0] pcieport 0000:00:03.0: AER: Corrected error received\n[12.0] geforce_sriov: loaded\n");
	out = gs_report_log_filter(log, 3, &omitted);
	CHECK(omitted == 9 && contains(out, "NVRM: line 9\n") && contains(out, "AER: Corrected") &&
	      contains(out, "geforce_sriov: loaded\n") && !contains(out, "NVRM: line 8") && !contains(out, "unrelated"),
	      "the last 3 matching lines, %u left out: %s", omitted, out);
	free(out);
	out = gs_report_log_filter("[1.0] nvidia-modeset: ERROR: GPU:0: Error while waiting for GPU progress\n[2.0] other\n"
				   "[3.0] nvidia-vgpu-vfio 00000000-0000-0000-0000-000000000000: start failed. status: 0x1\n", 5, &omitted);
	CHECK(omitted == 0 && contains(out, "nvidia-modeset: ERROR") && contains(out, "nvidia-vgpu-vfio") && !contains(out, "other"),
	      "nvidia-modeset and nvidia-vgpu-vfio lines are kept: %s", out);
	free(out);
	out = gs_report_log_filter("nothing here\n", 5, &omitted);
	CHECK(omitted == 0 && out[0] == '\0', "no matching line gives no text");
	free(out);
	CHECK(gs_report_chid_note("[1.0] NVRM: kfifoChidMgrReserveSystemChids_IMPL: Failed to reserve channel IDs. Status = 0x51\n") &&
	      gs_report_chid_note("Nov 29 10:00:00 nvidia-vgpu-mgr[7]: error: vmiop_log: (0x0): Failed to reserve channel using placementID. Error 0x51\n") &&
	      contains(gs_report_chid_note("NVRM: Failed to reserve channel IDs\n"), "had no channel IDs left") &&
	      contains(gs_report_chid_note("NVRM: Failed to reserve channel IDs\n"), "with mixed vGPU sizes no VM starts while the host uses the card") &&
	      contains(gs_report_chid_note("NVRM: Failed to reserve channel IDs\n"), "stop another VM, stop the host desktop on this card, or give its VFs one vGPU size") &&
	      !gs_report_chid_note("[1.0] NVRM: unrelated\n"), "the channel-ID start failure is named, from the kernel log or the vGPU manager, other lines are not");
}

/*
 * The vGPU sections of the report, from NVIDIA's host tools only: `nvidia-smi vgpu -q` kept to its listed fields, the vGPU starts and
 * license state changes of the manager journal, the manager's warnings and errors once each, and the Proxmox VM lines the package
 * depends on. Detects: a VM name, VM or vGPU UUID, MAC, disk, network or description line in the report, a missed license state
 * change or frame_rate_limiter=0, backtrace frames in the problems, a VM without one of our VFs listed.
 */
static void test_report_vgpus(void)
{
	static const char smi[] =
		"GPU 00000000:04:00.0\n    Active vGPUs                          : 1\n    vGPU ID                               : 1000000001\n"
		"        VM UUID                           : 11111111-2222-3333-4444-555555555555\n        VM Name                           : Windows-11-alice\n"
		"        vGPU Name                         : NVIDIA RTX Pro 6000 Blackwell DC-8Q\n        vGPU Type                         : 1525\n"
		"        vGPU UUID                         : 66666666-7777-8888-9999-aaaaaaaaaaaa\n        Guest Driver Version              : 582.53\n"
		"        License Status                    : Unlicensed (Restricted)\n        Frame Rate Limit                  : 60 FPS\n"
		"        PCI\n            Bus Id                        : 00000000:01:00.0\n";
	static const char journal[] =
		"Nov 29 19:47:24 nvidia-vgpu-mgr[4242]: notice: vmiop_env_log: (0x0): Received start call from nvidia-vgpu-vfio module: mdev uuid "
		"bbbbbbbb-cccc-dddd-eeee-ffffffffffff GPU PCI id 00:04:00.2 config params vgpu_type_id=1525\n"
		"Nov 29 19:47:24 nvidia-vgpu-mgr[4242]: notice: vmiop_log: (0x0): FRL Value: 60 FPS\n"
		"Nov 29 19:47:24 nvidia-vgpu-mgr[4242]: notice: vmiop_log: (0x0): vGPU UUID : 66666666-7777-8888-9999-aaaaaaaaaaaa\n"
		"Nov 29 19:47:42 nvidia-vgpu-mgr[4242]: notice: vmiop_log: (0x0): vGPU license state: Unlicensed (Unrestricted)\n"
		"Nov 29 19:47:42 nvidia-vgpu-mgr[4242]: error: vmiop_log: NVOS status 0x56\n"
		"Nov 29 19:47:42 nvidia-vgpu-mgr[4242]: error: vmiop_log: (0x0): Failed to set guest license state in host\n"
		"Nov 29 19:47:42 nvidia-vgpu-mgr[4242]: error: vmiop_log: 8 frames returned by backtrace\n"
		"Nov 29 19:47:42 nvidia-vgpu-mgr[4242]: error: vmiop_log: /lib/x86_64-linux-gnu/libnvidia-vgpu.so(_nv011185vgpu+0x35) [0x7000000000a1]\n"
		"Nov 29 19:47:42 nvidia-vgpu-mgr[4242]: error: vmiop_log: vgpu(+0x199a3) [0x5000000000b2]\n"
		"Nov 29 20:00:01 nvidia-vgpu-mgr[4343]: notice: vmiop_env_log: (0x0): Received start call from nvidia-vgpu-vfio module: mdev uuid "
		"bbbbbbbb-cccc-dddd-eeee-000000000000 GPU PCI id 00:04:00.3 config params vgpu_type_id=1525,frame_rate_limiter=0\n"
		"Nov 29 20:00:01 nvidia-vgpu-mgr[4343]: notice: vmiop_log: (0x0): FRL Value: disabled\n"
		"Nov 29 20:00:02 nvidia-vgpu-mgr[4343]: warning: vmiop_log: (0x0): placement_fb_length 0x7e000000 is not equal to allocation_size 0x78000000\n"
		"Nov 29 20:07:43 nvidia-vgpu-mgr[4242]: notice: vmiop_log: (0x0): vGPU license state: Unlicensed (Restricted)\n"
		"Nov 29 20:07:43 nvidia-vgpu-mgr[4242]: error: vmiop_log: NVOS status 0x56\n"
		"Nov 29 20:07:43 nvidia-vgpu-mgr[4242]: error: vmiop_log: (0x0): Failed to set guest license state in host\n"
		"Nov 29 20:08:00 nvidia-vgpu-mgr[4242]: error: vmiop_log: (0x0): Failed to reset guest's licence info in host\n";
	static const char conf[] =
		"agent: 1\nargs: -device vfio-pci,host=0000:04:00.5\nboot: order=scsi0\ndescription: alice's gaming box at 192.168.1.20\n"
		"hookscript: local:snippets/alice.pl\nhostpci0: 0000:04:00.2,mdev=nvidia-1525,pcie=1,x-vga=1\nhostpci1: 0000:05:00.0\n"
		"machine: pc-q35-9.2+pve1\nname: alice-desktop\nnet0: virtio=AA:BB:CC:DD:EE:FF,bridge=vmbr0\nostype: win11\n"
		"scsi0: local-lvm:vm-900-disk-0,size=200G\nvga: none\n\n[snap1]\nhostpci0: 0000:04:00.3,mdev=nvidia-1521\nlocaltime: 1\n";
	const char *vfs[] = { "0000:04:00.2", "0000:04:00.5" };
	struct gs_map_entry entry = { .path = "0000:04:00.2", .iommugroup = -1 };
	struct gs_mapping map = { .name = "alice-gpu", .mdev = 1, .map = &entry, .nmap = 1 };
	struct gs_redactor r;
	unsigned int omitted;
	char line[1024], *out, *clean, *many;

	out = gs_report_vgpu_q(smi);
	CHECK(contains(out, "GPU 00000000:04:00.0\n  active vGPUs: 1\n  vGPU\n    vGPU Name: NVIDIA RTX Pro 6000 Blackwell DC-8Q\n    vGPU Type: 1525\n"
			    "    Guest Driver Version: 582.53\n    Frame Rate Limit: 60 FPS\n") &&
	      !contains(out, "Windows-11") && !contains(out, "11111111") && !contains(out, "66666666") && !contains(out, "Bus Id") && !strcasestr(out, "licen"),
	      "nvidia-smi vgpu -q keeps only its listed fields, nothing about licensing: %s", out);
	free(out);
	out = gs_report_vgpu_starts(journal);
	CHECK(!strcmp(out, "VF 00:04:00.2, started 19:47:24: config params vgpu_type_id=1525 (frame_rate_limiter=0: no), FRL 60 FPS\n"
			   "VF 00:04:00.3, started 20:00:01: config params vgpu_type_id=1525,frame_rate_limiter=0 (frame_rate_limiter=0: yes), FRL disabled\n"),
	      "each vGPU start with its params and FRL, no mdev UUID and nothing about licensing: %s", out);
	free(out);
	out = gs_report_mgr_problems(journal, 30, &omitted);
	CHECK(omitted == 0 && !strcmp(out, "20:00:02 warning: vmiop_log: (0x0): placement_fb_length 0x7e000000 is not equal to allocation_size 0x78000000\n"
					   "20:07:43 error: vmiop_log: NVOS status 0x56 (2 times)\n"),
	      "the manager's warnings and errors once each, in the order of their last time, without backtraces or licensing lines: %s", out);
	free(out);
	out = gs_report_mgr_problems(journal, 1, &omitted);
	CHECK(omitted == 1 && !strcmp(out, "20:07:43 error: vmiop_log: NVOS status 0x56 (2 times)\n"), "the last max messages: %s", out);
	free(out);
	/* More starts than the report keeps, and more distinct messages than its table holds: the newest stay, the rest are counted. */
	many = malloc(300 * 200);
	many[0] = '\0';
	for (int i = 0; i < 20; i++)
		sprintf(many + strlen(many), "Nov 29 10:00:%02d nvidia-vgpu-mgr[%d]: notice: vmiop_env_log: (0x0): Received start call from nvidia-vgpu-vfio "
			"module: GPU PCI id 00:04:00.%d config params vgpu_type_id=%d\n", i, 100 + i, i % 8, 1500 + i);
	out = gs_report_vgpu_starts(many);
	CHECK(out == strstr(out, "(4 earlier starts left out)\nVF 00:04:00.4, started 10:00:04: config params vgpu_type_id=1504 (") &&
	      contains(out, "vgpu_type_id=1519 (") && !contains(out, "vgpu_type_id=1503 "), "the last 16 starts and a count of the earlier ones: %s", out);
	free(out);
	many[0] = '\0';
	for (int i = 0; i < 260; i++)
		sprintf(many + strlen(many), "Nov 29 11:%02d:%02d nvidia-vgpu-mgr[7]: error: vmiop_log: message %d\n", i / 60, i % 60, i);
	out = gs_report_mgr_problems(many, 30, &omitted);
	CHECK(omitted == 230 && contains(out, "error: vmiop_log: message 259\n") && contains(out, "error: vmiop_log: message 230\n") &&
	      !contains(out, "message 229\n"), "a full table drops the oldest messages and counts them (%u left out): %s", omitted, out);
	free(out);
	free(many);
	CHECK(gs_report_pve_vm("900", conf, vfs, 2, NULL, 0, line, sizeof(line)) &&
	      !strcmp(line, "VM 900: ostype win11, machine pc-q35-9.2+pve1, localtime unset, vga none, hostpci0 0000:04:00.2 mdev=nvidia-1525 pcie=1 "
			    "(other options: x-vga), args names a VF: yes, hookscript: yes\n"),
	      "the VM line: only the lines the package depends on, the snapshot section left out: %s", line);
	gs_redactor_init(&r);
	gs_redactor_add_user(&r, "alice");
	clean = gs_redact(&r, line);
	CHECK(!contains(clean, "alice") && !contains(clean, "192.168") && !contains(clean, "AA:BB") && !contains(clean, "vm-900-disk") &&
	      !contains(clean, "snippets") && !contains(clean, "05:00.0") && !contains(clean, "1521"), "no name, address, disk or path of the VM: %s", clean);
	free(clean);
	CHECK(!gs_report_pve_vm("905", "ostype: l26\nhostpci0: 0000:04:00.20\nargs: -device vfio-pci,host=0000:14:00.2\n", vfs, 2, NULL, 0, line, sizeof(line)) &&
	      gs_report_pve_vm("906", "hostpci0: 04:00.2,pcie=1\n", vfs, 2, NULL, 0, line, sizeof(line)) &&
	      contains(line, "VM 906: ostype unset, machine unset (i440fx), localtime unset, vga unset, hostpci0 04:00.2 pcie=1, args names a VF: no"),
	      "a VM without one of our VFs is not listed, the short address form is: %s", line);
	/* Proxmox's other forms: host=ADDRESS, and a resource mapping that lists one of our VFs (shown without its name). */
	CHECK(gs_report_pve_vm("907", "hostpci0: host=0000:04:00.5,pcie=1\n", vfs, 2, NULL, 0, line, sizeof(line)) && contains(line, "hostpci0 host=0000:04:00.5 pcie=1,"),
	      "the host= form: %s", line);
	CHECK(!gs_report_pve_vm("908", "hostpci0: mapping=alice-gpu,mdev=nvidia-1525,pcie=1\n", vfs, 2, NULL, 0, line, sizeof(line)) &&
	      gs_report_pve_vm("908", "hostpci0: mapping=alice-gpu,mdev=nvidia-1525,pcie=1\n", vfs, 2, &map, 1, line, sizeof(line)) &&
	      contains(line, "hostpci0 a resource mapping (its name left out) mdev=nvidia-1525 pcie=1,") && !contains(line, "alice"),
	      "a resource mapping that lists one of our VFs, its name left out: %s", line);
}

/* The command through the built CLI on a fixture host: structure, options and the output file. */
static void test_report_command(void)
{
	char root[GS_PATH_MAX], cfg[GS_PATH_MAX], file[GS_PATH_MAX], *out, *saved;
	const char *rep[] = { "report", "--sysfs-root", root, "--config", cfg, NULL };
	const char *to_file[] = { "report", "--sysfs-root", root, "--config", cfg, "--out", file, NULL };
	const char *bad_opt[] = { "report", "--vfs", "4", NULL };
	const char *no_out[] = { "report", "--out", NULL };
	static const char *const sections[] = { "== Host ==", "== GPUs ==", "== Software and settings ==",
		"== geforce-sriov status ==", "== geforce-sriov install --dry-run (the host checks) ==",
		"== Kernel log (geforce_sriov, NVRM, nvidia-modeset, nvidia-vgpu-vfio and AER lines of this boot) ==",
		"vGPUs, the vGPU manager journal and the VMs: not collected (diagnostic root)" };

	fixture("report", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	gs_pathf(cfg, sizeof(cfg), "%s/config", root);
	gs_pathf(file, sizeof(file), "%s/report.txt", root);
	writef(cfg, "bdfs=0000:03:00.0\nvfs=2\n");
	CHECK(run_cli(&out, NULL, rep) == GS_EXIT_OK && !strncmp(out, "~~~text\ngeforce-sriov compatibility report (geforce-sriov ", 58),
	      "report starts with a fence and a header: %s", out);
	CHECK(contains(out, "Removed before this report was written: IP addresses (") && contains(out, "client configuration and similar lines (") &&
	      contains(out, "The report reads only the host. It does not look inside your VMs"), "the header says what was removed: %s", out);
	for (size_t i = 0; i < sizeof(sections) / sizeof(sections[0]); i++)
		CHECK(contains(out, sections[i]), "report has the section %s: %s", sections[i], out);
	CHECK(contains(out, "\nState: installed, not yet activated (a reboot may be pending), VFs: 0, VMs using a VF now: none\n\n== Host =="),
	      "the state line comes first: %s", out);
	{
		char aroot[GS_PATH_MAX], acfg[GS_PATH_MAX], *aout;
		const char *arep[] = { "report", "--sysfs-root", aroot, "--config", acfg, NULL };

		fixture("report-active", &topo_default, gpu_ampere, 0, "2/4", aroot, sizeof(aroot));
		gs_pathf(acfg, sizeof(acfg), "%s/config", aroot);
		writef(acfg, "bdfs=0000:03:00.0\n");
		CHECK(run_cli(&aout, NULL, arep) == GS_EXIT_OK &&
		      contains(aout, "\nState: active, VFs: 2 on 0000:03:00.0, VMs using a VF now: not checked (diagnostic root)\n\n== Host =="),
		      "active state: %s", aout);
		free(aout);
		unlink(acfg);
		CHECK(run_cli(&aout, NULL, arep) == GS_EXIT_OK &&
		      contains(aout, "\nState: not installed (no config file), VFs: 0, VMs using a VF now: none\n\n== Host =="),
		      "not installed state: %s", aout);
		free(aout);
	}
	CHECK(contains(out, "GPU 0000:03:00.0\n  PCI ID: 10de:") && contains(out, "  boot display: ") &&
	      contains(out, "  generation: Ampere\n") && contains(out, "settings changed from the defaults (config: bdfs=0000:03:00.0, vfs=2)") &&
	      contains(out, "VFs per card: 2 (set in the config)") && contains(out, "frame-rate cap of 0000:03:00.0: NVIDIA's default\n") && contains(out, "(exit status "),
	      "report lists the GPU, the settings and the command outputs: %s", out);
	CHECK(strlen(out) > 7 && !strcmp(out + strlen(out) - 5, "\n~~~\n"), "report ends with the closing fence: %s", out);
	saved = out;
	CHECK(run_cli(&out, NULL, to_file) == GS_EXIT_OK && contains(out, "Report written to ") && !contains(out, "== Host =="),
	      "--out prints only where the report went: %s", out);
	free(out);
	out = slurp(file);
	CHECK(out && strncmp(out, "~~~text\n", 8) == 0 && contains(out, "== GPUs =="), "--out writes the report: %s", out ? out : "(none)");
	free(out);
	free(saved);
	CHECK(run_cli(&out, NULL, bad_opt) == GS_EXIT_USAGE && contains(out, "--vfs"), "report takes no VF option: %s", out);
	free(out);
	CHECK(run_cli(&out, NULL, no_out) == GS_EXIT_USAGE && contains(out, "--out needs a file"), "--out needs a file: %s", out);
	free(out);
}

/* Exit 5 always leaves the guard set: a module load that did not finish is uncertain state. */
static void test_activate_exit5_guard(void)
{
	char root[GS_PATH_MAX], *out;

	/* The livepatch load times out before anything else was changed. */
	act_host("act-lp-timeout", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	sim_remove("kernel/livepatch/geforce_sriov");
	sim_remove("module/geforce_sriov");
	sim_remove("module/nvidia");
	sim.run_timeout = "modprobe geforce_sriov";
	CHECK(run_host(activate_host, &out) == GS_EXIT_COLD_CYCLE, "a livepatch load that times out is exit 5: %s", out);
	CHECK(sim_exists("state/" GS_ATTEMPT_NAME), "and the guard is still set");
	free(out);

	/* The display module load times out on the console card. */
	act_host("act-drm-timeout", &topo_default, gpu_ampere, 1, "0/4", root, sizeof(root));
	set_vf_bars(root, &topo_default, "0000:03:00.0", 1);
	sim_remove("module/nvidia_drm");
	sim_writef("module/nvidia_modeset/parameters/gpu_allow", "0x300\n");
	sim.run_timeout = "nvidia_drm modeset=1";
	CHECK(run_host(activate_host, &out) == GS_EXIT_COLD_CYCLE &&
	      contains(out, "did not finish within"), "a display module load that times out is exit 5: %s", out);
	CHECK(sim_exists("state/" GS_ATTEMPT_NAME), "and the guard is still set");
	free(out);
}

/* activate on a host that is already active: nothing is restarted, re-probed or unloaded. */
static void test_activate_rerun(void)
{
	char root[GS_PATH_MAX], *out, *log;

	/* Every VF configured: no write, no command, no marker. */
	rerun_host("act-rerun-ready", "525\n", "nvidia_uvm", root, sizeof(root));
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK &&
	      contains(out, "Every selected VF is already configured, so there is nothing to do.") &&
	      contains(out, "OK 0000:03:00.7 (VF of 0000:03:00.0)"), "rerun on a ready host: %s", out);
	log = sim_text("sim.log");
	CHECK(log && strcmp(log, "R nvidia-smi vgpu -i 0000:03:00.0 -ss\n") == 0,
	      "a ready host is not written to and only the scheduler policy is read: %s", log ? log : "");
	CHECK(!sim_exists("state/" GS_ATTEMPT_NAME) && !sim_exists("run/" GS_ACTIVATING_NAME), "no guard and no record");
	free(log);
	free(out);
	sim_remove("sim.log");
	act_opts.dry_run = 1;
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK &&
	      contains(out, "Every selected VF is already configured, so there is nothing to do.") &&
	      !sim_text("sim.log"), "dry run on a ready host: %s", out);
	free(out);

	/* The types are gone (a daemon restart): only the types are written again. */
	rerun_host("act-rerun-untyped", "0\n", "mgr", root, sizeof(root));
	act_opts.dry_run = 1;
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK &&
	      contains(out, "0000:03:00.0: VF 0: echo 525 > nvidia/current_vgpu_type") &&
	      !contains(out, "systemctl restart") && !contains(out, "unbindLock") && !sim_text("sim.log"),
	      "dry run with the types missing: %s", out);
	free(out);
	act_opts.dry_run = 0;
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK && contains(out, "activation finished") &&
	      contains(out, "0000:03:00.4: echo 525 > nvidia/current_vgpu_type") &&
	      contains(out, "OK 0000:03:00.7 (VF of 0000:03:00.0)"), "rerun with the types missing: %s", out);
	log = sim_text("sim.log");
	CHECK(count_of(log, "/nvidia/current_vgpu_type 525") == 4, "each type is written once: %s", log);
	CHECK(!contains(log, "R systemctl") && !contains(log, "R modprobe") && !contains(log, "unbindLock") &&
	      !contains(log, "/unbind") && !contains(log, "sriov-manage"),
	      "no daemon restart, no module change and no re-probe: %s", log);
	CHECK(!sim_exists("state/" GS_ATTEMPT_NAME) && !sim_exists("run/" GS_ACTIVATING_NAME),
	      "no guard, and the record is gone after the run");
	free(log);
	free(out);

	/*
	 * An earlier run that stopped half-way left its record: the short path does not apply, whoever
	 * holds the GPU. The full path restarts the daemons and finishes, with no re-probe that needs the GPU free.
	 */
	{
		static const char *const holders[] = { "mgr", "nvidia_uvm" };

		for (size_t k = 0; k < sizeof(holders) / sizeof(holders[0]); k++) {
			rerun_host("act-rerun-unfinished", "0\n", holders[k], root, sizeof(root));
			sim_remove("sim.log");
			sim_writef("run/" GS_ACTIVATING_NAME, "boot_id=unknown\npfs=0000:03:00.0\n");
			CHECK(run_host(activate_host, &out) == GS_EXIT_OK && contains(out, "activation finished") &&
			      !contains(out, "already configured"), "an unfinished run takes the full path (%s): %s",
			      holders[k], out);
			log = sim_text("sim.log");
			CHECK(contains(log, "R systemctl restart nvidia-vgpu-mgr.service"),
			      "the full path restarts the daemons (%s): %s", holders[k], log);
			free(log);
			free(out);
		}
	}

	/* The type changed on a host whose VFs carry the old one (527) and no VM runs: each VF goes to 0, then to the new type. No
	 * hand-written `echo 0`, no daemon restart, no power cycle. */
	rerun_host("act-rerun-retype", "527\n", "mgr", root, sizeof(root));
	act_opts.dry_run = 1;
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK &&
	      contains(out, "0000:03:00.0: VF 0: echo 0 > nvidia/current_vgpu_type (it has type 527; no running VM holds it)") &&
	      contains(out, "0000:03:00.0: VF 3: echo 525 > nvidia/current_vgpu_type") && !contains(out, "each VF below has a vGPU type set") &&
	      !sim_text("sim.log"), "dry run with the old type on every VF: %s", out);
	free(out);
	act_opts.dry_run = 0;
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK && contains(out, "activation finished") &&
	      contains(out, "0000:03:00.4: echo 0 > nvidia/current_vgpu_type (it had type 527)") &&
	      contains(out, "0000:03:00.4: echo 525 > nvidia/current_vgpu_type") &&
	      !contains(out, "each VF below has a vGPU type set") && !contains(out, "power the machine"),
	      "a changed type on typed VFs of stopped VMs: %s", out);
	log = sim_text("sim.log");
	CHECK(count_of(log, "/nvidia/current_vgpu_type 0") == 4 && count_of(log, "/nvidia/current_vgpu_type 525") == 4 &&
	      pos_of(log, "0000:03:00.4/nvidia/current_vgpu_type 0") < pos_of(log, "0000:03:00.4/nvidia/current_vgpu_type 525"),
	      "each VF is zeroed before its new type: %s", log);
	CHECK(!contains(log, "R systemctl") && !contains(log, "R modprobe") && !contains(log, "sriov-manage"), "no restart, no module change: %s", log);
	free(log);
	free(out);

	/*
	 * The same type change while a monitor (nvidia-smi, nvtop) or CUDA job holds /dev/nvidia-uvm. The failure this detects: the
	 * host CUDA step refused because a UVM client exists, so activate exited 1 after every VF had its new type, although
	 * nvidia_uvm was loaded already and nothing was left to do.
	 */
	rerun_host("act-rerun-retype-uvm", "527\n", "mgr", root, sizeof(root));
	{
		char fd[GS_PATH_MAX], link[GS_PATH_MAX];

		gs_pathf(fd, sizeof(fd), "%s/proc/888/fd", sim.root);
		gs_mkdir_p(fd, 0755);
		gs_pathf(link, sizeof(link), "%s/3", fd);
		link_to("/dev/nvidia-uvm", link);
	}
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK && contains(out, "activation finished") &&
	      contains(out, "0000:03:00.7: echo 525 > nvidia/current_vgpu_type") && !contains(out, "CUDA client") &&
	      !contains(out, "holds /dev/nvidia-uvm"), "a type change while a process holds /dev/nvidia-uvm: %s", out);
	log = sim_text("sim.log");
	CHECK(count_of(log, "/nvidia/current_vgpu_type 525") == 4 && !contains(log, "R modprobe"),
	      "every VF gets the new type and UVM is left alone: %s", log);
	free(log);
	free(out);

	/* A running VM holds VF .4 (VM 100: config, pid file, process): nothing is written, the VM is named. VM 101 is stopped and holds
	 * VF .5, which is no reason to refuse. */
	rerun_host("act-rerun-retype-vm", "527\n", "mgr", root, sizeof(root));
	sim_writef("etc/pve/qemu-server/100.conf", "hostpci0: 0000:03:00.4,mdev=nvidia-527,pcie=1\n");
	sim_writef("etc/pve/qemu-server/101.conf", "hostpci0: 0000:03:00.5,mdev=nvidia-527,pcie=1\n");
	sim_writef("var/run/qemu-server/100.pid", "4242\n");
	{
		static const char cmd[] = "/usr/bin/kvm\0-id\0" "100\0-device\0vfio-pci,host=0000:03:00.4,id=hostpci0\0";
		char p[GS_PATH_MAX];

		gs_pathf(p, sizeof(p), "%s/proc/4242/cmdline", sim.root);
		write_bin(p, cmd, sizeof(cmd));
	}
	CHECK(run_host(activate_host, &out) == GS_EXIT_REFUSED &&
	      contains(out, "refused, nothing changed: VM 100 (proxmox) holds 0000:03:00.4, which has vGPU type 527 and is to get type 525. Stop it, then run activate again") &&
	      !contains(out, "0000:03:00.5, which has"), "a running VM holds a VF that changes type: %s", out);
	log = sim_text("sim.log");
	CHECK(!log, "nothing was written or run: %s", log ? log : "");
	CHECK(!sim_exists("state/" GS_ATTEMPT_NAME) && !sim_exists("run/" GS_ACTIVATING_NAME), "no guard and no record");
	free(log);
	free(out);

	/*
	 * Two cards are configured and active. Card 03 holds the old type (527) on every VF, so the planned type 525 is a change for it;
	 * card 04 already holds 525 on every VF, is powered on and active, and VM 100 runs on its VF .4. The failure this detects: a
	 * change on one card makes activate plan, print and write the type, the frame-rate cap and the power state of the other card's
	 * VFs too, a write the card does not need and a running VM must not see.
	 */
	rerun_host("act-rerun-onecard", "527\n", "mgr", root, sizeof(root));
	make_card(root, &topo_display, gpu_display, 0, "0/4");
	set_bridge_windows(root, &topo_display, 18, 1440);
	set_vf_bars(root, &topo_display, "0000:04:00.0", 1);
	sim_writef("bus/pci/devices/0000:04:00.0/power/control", "on\n");
	sim_writef("bus/pci/devices/0000:04:00.0/power/runtime_status", "active\n");
	sim_enable_vfs("0000:04:00.0");
	for (unsigned int i = 4; i <= 7; i++) {
		char rel[128];

		snprintf(rel, sizeof(rel), "bus/pci/devices/0000:04:00.%u/nvidia/current_vgpu_type", i);
		sim_writef(rel, "525\n");
		snprintf(rel, sizeof(rel), "bus/pci/devices/0000:04:00.%u/driver_override", i);
		sim_writef(rel, "nvidia\n");
	}
	sim_writef("module/geforce_sriov/parameters/bdfs", "0000:03:00.0,0000:04:00.0\n");
	sim_writef("proc/driver/nvidia/gpus/0000:04:00.0/unbindLock", "0\n");
	act_cfg.nbdfs = 2;
	gs_addr_parse("0000:03:00.0", &act_cfg.bdfs[0]);
	gs_addr_parse("0000:04:00.0", &act_cfg.bdfs[1]);
	sim_writef("etc/pve/qemu-server/100.conf", "hostpci0: 0000:04:00.4,mdev=nvidia-525,pcie=1\n");
	sim_writef("var/run/qemu-server/100.pid", "4242\n");
	{
		static const char cmd[] = "/usr/bin/kvm\0-id\0" "100\0-device\0vfio-pci,host=0000:04:00.4,id=hostpci0\0";
		char p[GS_PATH_MAX];

		gs_pathf(p, sizeof(p), "%s/proc/4242/cmdline", sim.root);
		write_bin(p, cmd, sizeof(cmd));
	}
	act_opts.dry_run = 1;
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK &&
	      contains(out, "0000:03:00.0: VF 0: echo 0 > nvidia/current_vgpu_type (it has type 527; no running VM holds it)") &&
	      contains(out, "0000:03:00.0: VF 3: echo 525 > nvidia/current_vgpu_type") && !contains(out, "0000:04:00.0: VF"),
	      "dry run: the plan has the changed card only: %s", out);
	free(out);
	act_opts.dry_run = 0;
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK && contains(out, "activation finished") &&
	      contains(out, "0000:03:00.4: echo 525 > nvidia/current_vgpu_type") && !contains(out, "0000:04:00.4: echo") &&
	      !contains(out, "0000:04:00.4: vGPU type already"), "one card changes, the other is not touched: %s", out);
	log = sim_text("sim.log");
	CHECK(count_of(log, "0000:03:00.4/nvidia/current_vgpu_type 525") == 1 && count_of(log, "/nvidia/current_vgpu_type 525") == 4 &&
	      count_of(log, "/nvidia/current_vgpu_type 0") == 4 && !contains(log, "0000:04:00.4/nvidia") && !contains(log, "0000:04:00.5/nvidia") &&
	      !contains(log, "0000:04:00.6/nvidia") && !contains(log, "0000:04:00.7/nvidia") && !contains(log, "0000:04:00.4/power"),
	      "the changed card is retyped and no sysfs write reaches the other card's VFs: %s", log);
	free(log);
	free(out);
}

/*
 * A frame-rate cap change on a host that is already active, while the display manager holds the console GPU. The cap is a VF
 * attribute: activate writes it with no display step, no PF work and no display-manager refusal.
 */
static void test_activate_frl_light(void)
{
	char root[GS_PATH_MAX], *out, *log;
	int rc;

	act_host("act-frl-light", &topo_display, gpu_display, 1, NULL, root, sizeof(root));
	sim.manager_active = 0;
	act_opts.boot = 0;
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK, "the first activation brings the card up: %s", out);
	free(out);

	/*
	 * (a) Failure named: a cap-only change was refused with "display-manager.service holds a selected GPU", or it stopped the
	 * manager, unloaded a module or re-probed the GPU. Only nvidia/vgpu_params of each VF may be written.
	 */
	sim.manager_active = 1;
	config_of(&act_cfg, "bdfs=0000:04:00.0\nframe_rate_cap.0000:04:00.0=off\n");
	sim_remove("sim.log");
	rc = run_host(activate_host, &out);
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_OK && contains(out, "The frame-rate cap was written on 4 VFs") && !contains(out, "holds a selected GPU") &&
	      count_of(log, "W ") == 4 && count_of(log, "/nvidia/vgpu_params frame_rate_limiter=0") == 4 && !contains(log, "systemctl stop") &&
	      !contains(log, "rmmod") && !contains(log, "modprobe") && !contains(log, "unbind") && !contains(log, "remove") && sim.manager_active,
	      "a cap-only change with the display manager running: only the VF params are written: rc=%d %s %s", rc, out, log ? log : "");
	free(log);
	free(out);

	/*
	 * Failure named: removing the cap (it retypes each idle VF that reads a cap of ours) asked for the display manager to be stopped,
	 * or touched more than the VF types. The retype writes current_vgpu_type 0 and the type back, and the power state, on the VF only.
	 */
	config_of(&act_cfg, "bdfs=0000:04:00.0\n");
	sim_remove("sim.log");
	rc = run_host(activate_host, &out);
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_OK && !contains(out, "holds a selected GPU") && count_of(log, "/nvidia/current_vgpu_type 0") == 4 &&
	      count_of(log, "/nvidia/current_vgpu_type 525") == 4 && !contains(log, "vgpu_params") && !contains(log, "systemctl stop") &&
	      !contains(log, "rmmod") && !contains(log, "0000:04:00.0/"),
	      "the cap removed with the display manager running: the idle VFs are retyped, nothing else: rc=%d %s %s", rc, out, log ? log : "");
	free(log);
	free(out);

	/*
	 * (c) Failure named: a VF that a running VM holds was written (the attribute is not writable then), or was skipped without its
	 * name, or the run exited 0 although that VF keeps the old cap. VM 100 holds .4: it is named, the other VFs are written.
	 */
	config_of(&act_cfg, "bdfs=0000:04:00.0\nframe_rate_cap.0000:04:00.0=off\n");
	sim_writef("etc/pve/qemu-server/100.conf", "hostpci0: 0000:04:00.4,mdev=nvidia-525,pcie=1\n");
	sim_writef("var/run/qemu-server/100.pid", "4242\n");
	{
		static const char cmd[] = "/usr/bin/kvm\0-id\0" "100\0-device\0vfio-pci,host=0000:04:00.4,id=hostpci0\0";
		char p[GS_PATH_MAX];

		gs_pathf(p, sizeof(p), "%s/proc/4242/cmdline", sim.root);
		write_bin(p, cmd, sizeof(cmd));
	}
	sim_remove("sim.log");
	rc = run_host(activate_host, &out);
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_REFUSED && contains(out, "0000:04:00.4: the frame-rate cap is") && contains(out, "VM 100") &&
	      contains(out, "Stop it, then run: sudo geforce-sriov activate") && !contains(out, "holds a selected GPU") &&
	      count_of(log, "/nvidia/vgpu_params frame_rate_limiter=0") == 3 && !contains(log, "0000:04:00.4/nvidia") && !contains(log, "systemctl stop"),
	      "a VM holds one VF: it is named and skipped, the others are written: rc=%d %s %s", rc, out, log ? log : "");
	free(log);
	free(out);

	/*
	 * (b) Failure named: a cap change took the short path on a host that needs more than VF attributes (here the VFs are not
	 * enabled), so the display manager was not judged. Such a run is the full activation: with the manager running and no
	 * consent it is refused, and nothing is written.
	 */
	act_host("act-frl-full", &topo_display, gpu_display, 1, NULL, root, sizeof(root));
	sim.manager_active = 1;
	act_opts.boot = 0;
	config_of(&act_cfg, "bdfs=0000:04:00.0\ndisplay=boot-gpu\nframe_rate_cap.0000:04:00.0=off\n");
	rc = run_host(activate_host, &out);
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_REFUSED && contains(out, "display-manager.service holds a selected GPU") && !contains(log, "W "),
	      "a cap change on a host that is not active yet: the full path, refused for the display manager: rc=%d %s %s", rc, out, log ? log : "");
	free(log);
	free(out);
}

/* A VF that another driver holds: check and status say which VF and which driver, and the fix (the VM's line, and a power cycle). */
static void test_vf_driver_fix(void)
{
	static const char fix[] = "0000:03:00.6 is bound to vfio-pci, so NVIDIA's driver cannot serve it, and only a power cycle brings it back. "
				  "If a VM's configuration or a tool gave it away, stop the VM, correct that, power the machine off and on, then run `sudo geforce-sriov activate`. "
				  "Give a VM a VF with `sudo geforce-sriov vm attach <vm>`; `geforce-sriov vm attach --print` shows the lines for your VM manager";
	char root[GS_PATH_MAX], cfg[GS_PATH_MAX], p[GS_PATH_MAX], text[1024], *out;
	const char *status[] = { "status", "--sysfs-root", root, "--config", cfg, NULL };

	CHECK(gs_vf_driver_fix("0000:03:00.4", "nvidia", text, sizeof(text)) == 0 && !text[0], "a VF on nvidia: no line");
	CHECK(gs_vf_driver_fix("0000:03:00.4", "", text, sizeof(text)) == 0 && !text[0], "a VF with no driver: no cause is guessed, no line");
	CHECK(gs_vf_driver_fix("0000:03:00.4", "vfio-pci", text, sizeof(text)) > 0 && contains(text, "`sudo geforce-sriov vm attach <vm>`") &&
	      contains(text, "`geforce-sriov vm attach --print`") && !contains(text, "mdev=") && !contains(text, "hostpci"),
	      "a VF another driver took: the fix names the vm command, never a hostpci or mdev= line: %s", text);
	ready_host("vfdrv-check", "525", root, sizeof(root));
	gs_pathf(p, sizeof(p), "%s/devices/%s/0000:03:00.6/driver", sim.root, topo_default.bridge_path);
	unlink(p);
	link_to("../../../../bus/pci/drivers/vfio-pci", p);
	CHECK(run_host(check_host, &out) == GS_EXIT_FAIL &&
	      contains(out, "NOT READY 0000:03:00.6 (VF of 0000:03:00.0): it is bound to vfio-pci, not nvidia") &&
	      contains(out, "NOT READY 0000:03:00.6: ") && contains(out, fix) && contains(out, "OK 0000:03:00.4 (VF of 0000:03:00.0)"),
	      "check names the VF, its driver and the fix: %s", out);
	free(out);
	gs_pathf(cfg, sizeof(cfg), "%s/config", root);
	/* status reads the live run directory, where this fixture has no type table: the configuration names the type (D167). */
	writef(cfg, "bdfs=0000:03:00.0\ntype.0000:03:00.0=525\n");
	CHECK(run_cli(&out, NULL, status) == GS_EXIT_FAIL && contains(out, "  VF 0000:03:00.6 is not ready: it is bound to vfio-pci, not nvidia") &&
	      contains(out, fix) && contains(out, "  VFs: 3 of 4 ready"), "status names the VF and the fix: %s", out);
	free(out);

	/* The preflight of an activation on a host whose existing VF another driver holds: refused, with the same fix line. */
	rerun_host("vfdrv-preflight", "525\n", "nvidia_uvm", root, sizeof(root));
	gs_pathf(p, sizeof(p), "%s/devices/%s/0000:03:00.6/driver", sim.root, topo_default.bridge_path);
	unlink(p);
	link_to("../../../../bus/pci/drivers/vfio-pci", p);
	CHECK(run_host(activate_host, &out) == GS_EXIT_REFUSED &&
	      contains(out, "VF 0000:03:00.6 of 0000:03:00.0 is bound to vfio-pci, not nvidia. ") && contains(out, "0000:03:00.6 is bound to vfio-pci, so NVIDIA's driver cannot serve it") &&
	      contains(out, "`sudo geforce-sriov vm attach <vm>`") && !sim_text("sim.log"),
	      "the preflight names the fix and writes nothing: %s", out);
	free(out);
}

/* Preflight refusals that change nothing. */
static void test_activate_refusals(void)
{
	char root[GS_PATH_MAX], *out;

	/* A guard from an unfinished attempt stops before anything. */
	act_host("act-guard", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	sim_writef("state/" GS_ATTEMPT_NAME, "boot_id=x\n");
	CHECK(run_host(activate_host, &out) == GS_EXIT_COLD_CYCLE && contains(out, "activation lock") &&
	      contains(out, "Recovery: do not rescan again"), "guard: %s", out);
	CHECK(!sim_text("sim.log"), "guard: nothing written");
	free(out);

	/* A card not in the device table. */
	act_host("act-unlisted", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	sim_writef("devices/pci0000:00/0000:00:02.0/0000:03:00.0/device", "0xdead\n");
	{
		int rc = run_host(activate_host, &out);

		CHECK(rc == GS_EXIT_REFUSED && contains(out, "0000:03:00.0 (10de:dead) is not in the device table") &&
		      contains(out, "refused, nothing changed"), "unlisted: rc=%d %s", rc, out);
		CHECK(!sim_text("sim.log"), "unlisted: nothing written");
	}
	free(out);

	/* Bound to a driver that is not nvidia. */
	act_host("act-driver", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	sim_remove("bus/pci/devices/0000:03:00.0/driver");
	{
		char p[GS_PATH_MAX];

		gs_pathf(p, sizeof(p), "%s/devices/pci0000:00/0000:00:02.0/0000:03:00.0/driver", sim.root);
		link_to("../../../../bus/pci/drivers/xhci_hcd", p);
	}
	CHECK(run_host(activate_host, &out) == GS_EXIT_REFUSED &&
	      contains(out, "0000:03:00.0 is bound to xhci_hcd, not nvidia"), "driver: %s", out);
	free(out);

	/* More VFs active than the configured count. */
	act_host("act-manyvfs", &topo_default, gpu_ampere, 0, "5/4", root, sizeof(root));
	CHECK(run_host(activate_host, &out) == GS_EXIT_REFUSED &&
	      contains(out, "0000:03:00.0 has 5 VFs of 4, more than the configured 4. To apply the new count: reboot the machine; the boot activation applies it (`sriov-manage -d` fails while the client modules"),
	      "too many VFs: %s", out);
	free(out);

	/* The same on the boot display GPU with the display build: sriov-manage -d is no way out (measured), so the text says reboot. */
	act_host("act-manyvfs-boot", &topo_default, gpu_ampere, 1, "5/4", root, sizeof(root));
	CHECK(run_host(activate_host, &out) == GS_EXIT_REFUSED &&
	      contains(out, "0000:03:00.0 has 5 VFs of 4, more than the configured 4, and the host console uses this GPU, so its VFs cannot be turned off") &&
	      contains(out, "The new count needs a reboot") && !contains(out, "disable them with NVIDIA's own tool") &&
	      !contains(out, "then run activate again"), "too many VFs on the boot GPU: %s", out);
	free(out);

	/* The livepatch is loaded with other parameters. */
	act_host("act-lp", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	sim_writef("module/geforce_sriov/parameters/msix", "N\n");
	CHECK(run_host(activate_host, &out) == GS_EXIT_REFUSED &&
	      contains(out, "was loaded with other settings. Reboot to apply the new ones (loaded: ari=Y msix=N vfs=4 bdfs=0000:03:00.0") &&
	      contains(out, "configured: ari=Y msix=Y vfs=4"), "livepatch mismatch: %s", out);
	free(out);

	/* No livepatch and NVIDIA already loaded: the one reboot that fixes it. */
	act_host("act-nolp", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	sim_remove("module/geforce_sriov");
	sim_remove("kernel/livepatch/geforce_sriov");
	CHECK(run_host(activate_host, &out) == GS_EXIT_REFUSED &&
	      contains(out, "the livepatch geforce_sriov is not loaded and NVIDIA's driver is") &&
	      contains(out, "reboot the machine, and activation then runs with it in place"), "no livepatch: %s",
	      out);
	free(out);

	/* No livepatch support in the kernel at all. */
	act_host("act-nolpsupport", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	sim_remove("module/geforce_sriov");
	sim_remove("module/nvidia");
	sim_remove("kernel/livepatch");
	CHECK(run_host(activate_host, &out) == GS_EXIT_REFUSED &&
	      contains(out, "the kernel has no livepatch support (CONFIG_LIVEPATCH)"), "no livepatch support: %s", out);
	free(out);

	/* A VF BAR state that cannot be read refuses before a removal. */
	act_host("act-nobars-state", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	sim_remove("devices/pci0000:00/0000:00:02.0/0000:03:00.0/resource");
	CHECK(run_host(activate_host, &out) == GS_EXIT_REFUSED &&
	      contains(out, "its VF BAR state is unreadable, so neither a removal nor an enable can be judged"),
	      "unreadable resources: %s", out);
	free(out);

	/* A vGPU on a VF stops the daemon restart: the VMs must go first. */
	act_host("act-hostvgpu", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	{
		static const struct fx_fn spare[] = { { "0000:05:00.0", "2206", "030000", "nvidia" }, { NULL, NULL, NULL, NULL } };
		static const struct fx_topo t5 = { "pci0000:00/0000:00:04.0", "0000:05:00.0" };

		make_card(root, &t5, spare, 0, "4/4");
		sim_enable_vfs("0000:05:00.0");
		sim_writef("bus/pci/devices/0000:05:00.4/nvidia/current_vgpu_type", "525\n");
	}
	CHECK(run_host(activate_host, &out) == GS_EXIT_REFUSED &&
	      contains(out, "each VF below has a vGPU type set, and restarting NVIDIA's vGPU daemons would clear it") &&
	      contains(out, "VF 0000:05:00.4 has vGPU type 525") &&
	      contains(out, "echo 0 > /sys/bus/pci/devices/$f/nvidia/current_vgpu_type"), "host vGPU: %s", out);
	free(out);
}

/* ---- activate --clear-lock -------------------------------------------- */

/*
 * gs_cmd_activate's clear-lock branch uses the live paths (GS_STATE_DIR, gs_host_live) and
 * requires root, so it can only be exercised hermetically in a private mount namespace: tmpfs
 * over /run and /var/lib, uid 0 inside a user namespace mapped to this user.
 */
#define SKIP_ENV(what, ...) do { \
		skips++; \
		if (getenv("GS_TEST_REQUIRE_NS")) \
			failures++; \
		fprintf(stderr, "SKIP (environment: " what ") %s:%d: ", __FILE__, __LINE__); \
		fprintf(stderr, __VA_ARGS__); \
		fputc('\n', stderr); \
	} while (0)

static int run_in_ns(const char *script, char **out)
{
	const char *argv[] = { "unshare", "-Urm", "/bin/sh", "-c", script, NULL };
	int pipefd[2];
	pid_t pid;

	if (pipe(pipefd))
		die("pipe");
	pid = fork();
	if (pid < 0)
		die("fork");
	if (pid == 0) {
		dup2(pipefd[1], 1);
		dup2(pipefd[1], 2);
		close(pipefd[0]);
		execvp(argv[0], (char *const *)argv);
		_exit(127);
	}
	close(pipefd[1]);
	return collect(pipefd[0], pid, out);
}

/* mount a private /run and /var/lib; then the case's own commands. */
#define NS_PREFIX \
	"mount -t tmpfs none /run || exit 90; " \
	"mount -t tmpfs none /var/lib || exit 91; " \
	"mkdir -p /run/geforce-sriov /var/lib/geforce-sriov || exit 92; "
#define GUARD "/var/lib/geforce-sriov/" GS_ATTEMPT_NAME
/* The self-extractor header of NVIDIA's .run package (version_string and label, as in 580.159.01-vgpu-kvm), then a body that does nothing. */
#define RUN_HEADER(v) "#! /bin/sh\nlabel=\"NVIDIA Accelerated Graphics Driver for Linux-x86_64 " v "\"\nversion_string=" v "\n\nexit 0\n"

static void test_clear_guard(void)
{
	char script[4096], *out, *probe;

	/*
	 * Probe the exact capability the cases need (a private user+mount namespace whose tmpfs
	 * mounts succeed). Ubuntu restricts unprivileged user namespaces, so this is an environment
	 * skip there, not a test failure: the four cases below stay real wherever the probe passes.
	 */
	int ns = run_in_ns(NS_PREFIX "true", &probe);

	/* The helper reports a process status in every environment (0 here, 1/127 where restricted). */
	CHECK(ns == 0 || ns == 1 || ns == 127, "the namespace probe answers with a status: %d", ns);
	if (ns != 0) {
		SKIP_ENV("unprivileged user namespaces are unavailable; run as root or with "
			 "kernel.apparmor_restrict_unprivileged_userns=0 to cover this",
			 "%s", probe ? probe : "unshare failed");
		free(probe);
		return;
	}
	free(probe);

	/* No guard: idempotent, exit 0, nothing created. */
	snprintf(script, sizeof(script), NS_PREFIX "'%s' activate --clear-lock; echo RC=$?", cli);
	CHECK(run_in_ns(script, &out) == 0 &&
	      contains(out, "activation lock " GUARD " is not set") && contains(out, "RC=0"),
	      "no guard is not an error: %s", out);
	CHECK(!contains(out, "modprobe") && !contains(out, "sriov-manage") && !contains(out, "rescan"),
	      "no module or GPU operation: %s", out);
	free(out);

	/* A guard from another boot: printed, removed, nothing else touched; a plain activate passes it. */
	snprintf(script, sizeof(script),
		 NS_PREFIX
		 "printf 'boot_id=00000000-0000-0000-0000-000000000000\\nstep=activate\\n' > " GUARD "; "
		 "'%s' activate --clear-lock; rc=$?; echo CLEAR-RC=$rc; "
		 "if [ -e " GUARD " ]; then echo STILL-THERE; else echo GUARD-GONE; fi; "
		 "ls -A /var/lib/geforce-sriov | sed 's/^/LEFT:/'; "
		 "GEFORCE_SRIOV_CONFIG=/var/lib/no-config '%s' activate; echo ACT-RC=$?; "
		 "exit $rc",
		 cli, cli);
	CHECK(run_in_ns(script, &out) == 0 &&
	      contains(out, "activation lock " GUARD ":") && contains(out, "boot_id=00000000-0000-0000-0000-000000000000") &&
	      contains(out, "Activation lock cleared. Make sure the machine was powered off and on since the failure, then run: "
			    "sudo geforce-sriov activate") && contains(out, "CLEAR-RC=0") && contains(out, "GUARD-GONE") &&
	      !contains(out, "LEFT:") && contains(out, "ACT-RC=3") && !contains(out, "is set; nothing done"),
	      "guard cleared, nothing else touched, a later activate passes the guard: %s", out);
	CHECK(!contains(out, "modprobe") && !contains(out, "sriov-manage") && !contains(out, "rescan") &&
	      !contains(out, "W "), "no module or GPU operation: %s", out);
	free(out);

	/* A guard written in this boot cannot be cleared: exit 5, the guard stays, no other change. */
	snprintf(script, sizeof(script),
		 NS_PREFIX
		 "boot=$(cat /proc/sys/kernel/random/boot_id); printf 'boot_id=%%s\\n' \"$boot\" > " GUARD "; "
		 "'%s' activate --clear-lock; rc=$?; echo CLEAR-RC=$rc; "
		 "if [ -e " GUARD " ]; then echo STILL-THERE; fi; exit $rc",
		 cli);
	CHECK(run_in_ns(script, &out) == 5 &&
	      contains(out, "the unfinished attempt is from this boot, so the activation lock stays.") &&
	      contains(out, "Recovery: do not rescan again or restart in a loop.") &&
	      contains(out, "CLEAR-RC=5") && contains(out, "STILL-THERE") && !contains(out, "modprobe") &&
	      !contains(out, "sriov-manage"), "a guard from this boot stays: %s", out);
	free(out);

	/* The guard cannot be removed: a read-only state filesystem gives exit 1 and keeps it. */
	snprintf(script, sizeof(script),
		 NS_PREFIX
		 "printf 'boot_id=x\\n' > " GUARD "; "
		 "mount --bind /var/lib/geforce-sriov /var/lib/geforce-sriov && "
		 "mount -o remount,ro,bind /var/lib/geforce-sriov || exit 93; "
		 "'%s' activate --clear-lock; rc=$?; echo CLEAR-RC=$rc; "
		 "if [ -e " GUARD " ]; then echo STILL-THERE; fi; exit $rc",
		 cli);
	CHECK(run_in_ns(script, &out) == 1 &&
	      contains(out, "geforce-sriov: cannot remove " GUARD) && contains(out, "CLEAR-RC=1") &&
	      contains(out, "STILL-THERE") && !contains(out, "modprobe") && !contains(out, "sriov-manage"),
	      "an unremovable guard fails loudly: %s", out);
	free(out);

	/* uninstall of this version stops on another version's DKMS registration, and names the way out. */
	snprintf(script, sizeof(script),
		 NS_PREFIX "mkdir -p /var/lib/dkms/" GS_DKMS_NAME "/0.3.0; '%s' uninstall; echo RC=$?; "
		 "if [ -d /var/lib/dkms/" GS_DKMS_NAME "/0.3.0 ]; then echo DKMS-STILL-THERE; fi", cli);
	CHECK(run_in_ns(script, &out) == 0 && contains(out, "RC=3") && contains(out, "DKMS-STILL-THERE") &&
	      contains(out, "another version of geforce-sriov than " GS_VERSION " is installed") &&
	      contains(out, "dkms remove " GS_DKMS_NAME "/0.3.0 --all"),
	      "uninstall stops on another installed version and names the manual way out: %s", out);
	free(out);
}

/*
 * A live install with a package whose header declares another major (595) under a 580 file name: refused at the version gate,
 * before the lock, the other stack's unload, the stamp and NVIDIA's installer. Detects the package run, a write, or the name trusted.
 */
static void test_install_host_gate(void)
{
	char script[4096], *out, *probe;
	int ns = run_in_ns(NS_PREFIX "true", &probe);

	if (ns != 0) {
		SKIP_ENV("unprivileged user namespaces are unavailable", "%s", probe ? probe : "unshare failed");
		free(probe);
		return;
	}
	free(probe);
	snprintf(script, sizeof(script),
		 NS_PREFIX "pkg=/run/NVIDIA-Linux-x86_64-580.159.01-vgpu-kvm.run; "
		 "printf '#! /bin/sh\\nlabel=\"NVIDIA Accelerated Graphics Driver for Linux-x86_64 595.45.04\"\\nversion_string=595.45.04\\n\\n"
		 "touch /run/ran\\n' >$pkg; "
		 "'%s' install --host-driver $pkg --accept-nvidia-license --device 0000:03:00.0; echo RC=$?; "
		 "[ ! -e /run/ran ] || echo PACKAGE-RAN; find /run/geforce-sriov /var/lib/geforce-sriov -mindepth 1 | sed 's/^/LEFT:/'",
		 cli);
	CHECK(run_in_ns(script, &out) == 0 && contains(out, "RC=3") && contains(out, "declares the host driver 595.45.04, of the R595 family") &&
	      !contains(out, "PACKAGE-RAN") && !contains(out, "LEFT:"), "a foreign major is refused before any change: %s", out);
	free(out);
}

static void build_record(const char *path, const char *const lines[]);
static void test_version_policy(void)
{
	/* The built-in rows are the blocks of the table the driver step reads. */
	size_t count;
	const struct gs_confirmed_version *rows = gs_confirmed_versions(&count);
	char path[GS_PATH_MAX], want[256], *table;
	struct gs_confirmed_version two[2];

	gs_pathf(path, sizeof(path), "%s/scripts/gs-driver-versions.tbl", srcdir);
	table = slurp(path);
	CHECK(count >= 1 && table, "the table of confirmed versions is read: %zu rows", count);
	for (size_t i = 0; table && i < count; i++) {
		snprintf(want, sizeof(want), "\nhost=%s\n", rows[i].host);
		CHECK(contains(table, want), "row %zu is a block of the table: %s", i, rows[i].host);
	}
	free(table);
	CHECK(strcmp(gs_default_host_version(), rows[0].host) == 0, "the first row is the default");
	/* A replaced table is read through the same calls, and the first row is still the default. */
	two[0] = (struct gs_confirmed_version){ .host = "580.200.01" };
	two[1] = (struct gs_confirmed_version){ .host = "580.300.02" };
	gs_confirmed_versions_set(two, 2);
	rows = gs_confirmed_versions(&count);
	CHECK(count == 2 && strcmp(gs_default_host_version(), "580.200.01") == 0, "a replaced table: %zu rows", count);
	gs_confirmed_versions_set(NULL, 0);
	CHECK(strcmp(gs_default_host_version(), gs_confirmed_versions(&count)[0].host) == 0, "the built-in table is back");
}

/* The plugin is judged by the digest the driver step recorded: the same is accepted, another or none is refused with the reason. */
static void test_plugin_verdict(void)
{
	static const char sha[] = "1111111111111111111111111111111111111111111111111111111111111111";
	static const char other[] = "2222222222222222222222222222222222222222222222222222222222222222";
	const char *const lines[] = { "plugin_sha256=1111111111111111111111111111111111111111111111111111111111111111", NULL };
	char record[GS_PATH_MAX], why[1024];

	gs_pathf(record, sizeof(record), "%s/plugin-record", tmp);
	build_record(record, lines);
	CHECK(gs_plugin_verdict(record, "/usr/lib/libnvidia-vgpu.so", "/usr/lib/libnvidia-vgpu.so.580.159.01", sha, why, sizeof(why)) == 0,
	      "the recorded digest is accepted");
	CHECK(gs_plugin_verdict(record, "/usr/lib/libnvidia-vgpu.so", "/usr/lib/libnvidia-vgpu.so.580.159.01", other, why, sizeof(why)) == -1 &&
	      contains(why, "not the patched plugin copy the driver step recorded") && contains(why, sha),
	      "another digest is refused and the recorded one named: %s", why);
	unlink(record);
	CHECK(gs_plugin_verdict(record, "/usr/lib/libnvidia-vgpu.so", "/usr/lib/libnvidia-vgpu.so.580.159.01", sha, why, sizeof(why)) == -1 &&
	      contains(why, "no build record"), "no record, no verdict of the patched copy: %s", why);
}

/* A driver-build record: fields are lines "key=value"; only the ones a test names are written. */
static void build_record(const char *path, const char *const lines[])
{
	FILE *f = fopen(path, "w");

	if (!f)
		die(path);
	for (size_t i = 0; lines[i]; i++)
		fprintf(f, "%s\n", lines[i]);
	fclose(f);
}

static void test_version_record(void)
{
	char record[GS_PATH_MAX];
	struct gs_build b;

	gs_pathf(record, sizeof(record), "%s/driver-build", tmp);
	{
		static const char *const lines[] = { "kernel=6.8.0", "driver_version=580.159.01", "display=1", "host_cuda=0", NULL };

		build_record(record, lines);
	}
	CHECK(gs_driver_build_read(record, "6.8.0", NULL, &b) == GS_BUILD_PRESENT &&
	      b.record_read && b.display == 1 && b.host_cuda == 0 &&
	      strcmp(b.driver_version, "580.159.01") == 0, "a record");
	{
		static const char *const lines[] = { "kernel=6.8.0", "driver_version=595.91.04", NULL };

		build_record(record, lines);
	}
	CHECK(gs_driver_build_read(record, "6.8.0", NULL, &b) == GS_BUILD_PRESENT && b.display == -1 && b.host_cuda == -1,
	      "features not recorded");
	{
		static const char *const lines[] = { "kernel=6.8.0", NULL };

		build_record(record, lines);
	}
	CHECK(gs_driver_build_read(record, "6.9.0", NULL, &b) == GS_BUILD_ABSENT && b.record_read &&
	      !b.driver_version[0], "a record for another kernel names nothing");
	/* The record of a kernel the driver step built for earlier is kept beside the published one. */
	{
		static const char *const lines[] = { "kernel=6.9.0", "module_build_id=abc", "driver_version=580.159.01",
						     "display=1", "host_cuda=1", NULL };
		char other[GS_PATH_MAX];

		gs_pathf(other, sizeof(other), "%s/" GS_DRIVER_BUILDS_NAME, tmp);
		gs_mkdir_p(other, 0755);
		gs_pathf(other, sizeof(other), "%s/" GS_DRIVER_BUILDS_NAME "/6.9.0", tmp);
		build_record(other, lines);
		CHECK(gs_driver_build_read(record, "6.9.0", NULL, &b) == GS_BUILD_PRESENT && b.record_read &&
		      strcmp(b.rec_kernel, "6.9.0") == 0 && strcmp(b.rec_id, "abc") == 0 && b.display == 1 && b.host_cuda == 1 &&
		      strcmp(b.record, other) == 0, "the record kept for another kernel is read: %s", b.record);
		CHECK(gs_driver_build_read(record, "6.8.0", NULL, &b) == GS_BUILD_PRESENT && strcmp(b.record, record) == 0,
		      "the published record still answers for its own kernel");
		CHECK(gs_driver_build_read(record, "6.7.0", NULL, &b) == GS_BUILD_ABSENT && strcmp(b.record, record) == 0,
		      "a kernel with no record of its own has none");
		unlink(other);
	}
	gs_pathf(record, sizeof(record), "%s/no-record", tmp);
	unlink(record);
	CHECK(gs_driver_build_read(record, "6.8.0", NULL, &b) == GS_BUILD_ABSENT && !b.record_read,
	      "no record at all");
}

/*
 * gs_setup on a fixture host: the steps are logged by setup_run and never run. install writes the
 * config the test names (a staged install would, in the real binary); install --dry-run/activate/check return
 * setup_rc.
 */
static char setup_log[GS_PATH_MAX];
static const char *setup_write_config;

/*
 * rebuild makes sure that the livepatch module is installed for the kernel it builds NVIDIA's module
 * for. DKMS is the fixture here: what `dkms status` prints, and whether `dkms install` succeeds.
 */
static const char *dkms_status_text;
static int dkms_status_rc, dkms_install_rc, dkms_managed;
static const char *dkms_release, *dkms_named;
static int dkms_fake_capture(const char *const argv[], char *out, size_t len)
{
	printf("C");
	for (unsigned int i = 0; argv[i]; i++)
		printf(" %s", argv[i]);
	printf("\n");
	snprintf(out, len, "%s", dkms_status_text);
	return dkms_status_rc;
}
static int dkms_fake_run(const char *const argv[])
{
	printf("R");
	for (unsigned int i = 0; argv[i]; i++)
		printf(" %s", argv[i]);
	printf("\n");
	return dkms_install_rc;
}
static const struct gs_dkms_pkg *dkms_pkg = &gs_dkms_livepatch;
static int dkms_ensure_host(void)
{
	return gs_dkms_ensure(dkms_pkg, dkms_fake_run, dkms_fake_capture, dkms_managed, dkms_release, dkms_named);
}
static const char *dkms_other_root, *dkms_other_state;
static int dkms_other_host(void)
{
	gs_dkms_other_kernels(dkms_pkg, dkms_fake_run, dkms_other_root, dkms_other_state);
	return 0;
}
/* One more installed kernel that NVIDIA's module was built for. */
static void writef_kernel(const char *root, const char *state, const char *release)
{
	char p[GS_PATH_MAX];

	gs_pathf(p, sizeof(p), "%s/driver-builds/%s", state, release);
	writef(p, "kernel=%s\n", release);
	gs_pathf(p, sizeof(p), "%s/lib/modules/%s/kernel", root, release);
	gs_mkdir_p(p, 0755);
}
static void test_dkms_ensure(void)
{
	char root[GS_PATH_MAX], state[GS_PATH_MAX], p[GS_PATH_MAX], list[256], *out;
	static const char install_cmd[] = "R dkms install -m geforce-sriov -v " GS_VERSION " -k 7.0.14-12-pve\n";

	dkms_managed = 1;
	dkms_release = "7.0.14-12-pve";
	dkms_named = "7.0.14-12-pve";
	dkms_status_rc = dkms_install_rc = 0;

	/* A kernel that was installed before geforce-sriov: DKMS has the module for the other kernel only. It is built. */
	dkms_status_text = "";
	CHECK(run_host(dkms_ensure_host, &out) == GS_EXIT_OK &&
	      contains(out, "C dkms status -m geforce-sriov -v " GS_VERSION " -k 7.0.14-12-pve\n") && contains(out, install_cmd) &&
	      contains(out, "The livepatch module geforce_sriov is not installed for 7.0.14-12-pve: dkms install -m geforce-sriov -v " GS_VERSION " -k 7.0.14-12-pve\n") &&
	      contains(out, "The livepatch module geforce_sriov is now installed for 7.0.14-12-pve.\n"), "missing for the kernel: installed: %s", out);
	free(out);
	/* Built but not installed, and a kernel whose name only begins like the one asked for, do not count. */
	dkms_status_text = "geforce-sriov/" GS_VERSION ", 7.0.14-12-pve, x86_64: built\n"
			   "geforce-sriov/" GS_VERSION ", 7.0.14-12-pve-extra, x86_64: installed\n";
	CHECK(run_host(dkms_ensure_host, &out) == GS_EXIT_OK && contains(out, install_cmd), "built only, or another kernel: installed: %s", out);
	free(out);
	/* A status that cannot be read is no reason to skip the install, which DKMS repeats without harm. */
	dkms_status_text = "geforce-sriov/" GS_VERSION ", 7.0.14-12-pve, x86_64: installed\n";
	dkms_status_rc = 1;
	CHECK(run_host(dkms_ensure_host, &out) == GS_EXIT_OK && contains(out, install_cmd), "status fails: installed all the same: %s", out);
	free(out);
	dkms_status_rc = 0;

	/* Present: nothing is run. Both layouts of `dkms status`. */
	CHECK(run_host(dkms_ensure_host, &out) == GS_EXIT_OK && !contains(out, "R dkms") &&
	      contains(out, "The livepatch module geforce_sriov is installed for 7.0.14-12-pve.\n"), "present: untouched: %s", out);
	free(out);
	dkms_status_text = "geforce-sriov, " GS_VERSION ", 7.0.14-16-pve, x86_64: installed\n"
			   "geforce-sriov, " GS_VERSION ", 7.0.14-12-pve, x86_64: installed (original_module exists)\n";
	CHECK(run_host(dkms_ensure_host, &out) == GS_EXIT_OK && !contains(out, "R dkms"), "present, the older layout: untouched: %s", out);
	free(out);

	/* DKMS fails (no headers for that kernel, for example): refused, with the command that failed and the one to repeat. */
	dkms_status_text = "geforce-sriov/" GS_VERSION ", 7.0.14-16-pve, x86_64: installed\n";
	dkms_install_rc = 1;
	CHECK(run_host(dkms_ensure_host, &out) == GS_EXIT_FAIL &&
	      contains(out, "`dkms install -m geforce-sriov -v " GS_VERSION " -k 7.0.14-12-pve` failed (DKMS's output is above)") &&
	      contains(out, "geforce_sriov is not installed for 7.0.14-12-pve, and that kernel would boot with no VFs") &&
	      contains(out, "The usual cause is that the headers of that kernel are not installed") &&
	      contains(out, "run `sudo geforce-sriov rebuild --kernel 7.0.14-12-pve` again"), "dkms fails: %s", out);
	free(out);
	dkms_named = NULL;
	CHECK(run_host(dkms_ensure_host, &out) == GS_EXIT_FAIL && contains(out, "run `sudo geforce-sriov rebuild` again"),
	      "dkms fails for the running kernel: the command has no --kernel: %s", out);
	free(out);
	dkms_install_rc = 0;

	/* A host where DKMS does not hold the module (a packaged install): a warning, nothing is run, rebuild goes on. */
	dkms_managed = 0;
	CHECK(run_host(dkms_ensure_host, &out) == GS_EXIT_OK && !contains(out, "C dkms") && !contains(out, "R dkms") &&
	      contains(out, "warning: DKMS does not hold geforce-sriov/" GS_VERSION " on this host"), "not managed by DKMS: %s", out);
	free(out);

	/* The host checks: the kernels NVIDIA's module was built for that are installed and have no livepatch module. */
	gs_pathf(root, sizeof(root), "%s/dkms-root", tmp);
	gs_pathf(state, sizeof(state), "%s/var/lib/geforce-sriov", root);
	gs_pathf(p, sizeof(p), "%s/driver-builds", state);
	gs_mkdir_p(p, 0755);
	gs_pathf(p, sizeof(p), "%s/driver-builds/7.0.14-12-pve", state);
	writef(p, "kernel=a\n");
	gs_pathf(p, sizeof(p), "%s/driver-builds/7.0.14-16-pve", state);
	writef(p, "kernel=b\n");
	gs_pathf(p, sizeof(p), "%s/driver-builds/6.8.0-removed", state);
	writef(p, "kernel=c\n");
	gs_pathf(p, sizeof(p), "%s/lib/modules/7.0.14-12-pve/kernel", root);
	gs_mkdir_p(p, 0755);
	gs_pathf(p, sizeof(p), "%s/lib/modules/7.0.14-16-pve/kernel", root);
	gs_mkdir_p(p, 0755);
	gs_pathf(p, sizeof(p), "%s/lib/modules/7.0.14-16-pve/updates/dkms", root);
	gs_mkdir_p(p, 0755);
	gs_pathf(p, sizeof(p), "%s/lib/modules/7.0.14-16-pve/updates/dkms/geforce_sriov.ko.zst", root);
	writef(p, "module\n");
	CHECK(gs_kernels_without_module(GS_MODULE_NAME, root, state, list, sizeof(list)) == 1 && strcmp(list, "7.0.14-12-pve") == 0,
	      "the kernel without a livepatch module is named, a kernel that is gone is not: %s", list);
	CHECK(gs_module_present_for(GS_MODULE_NAME, root, "7.0.14-16-pve") && !gs_module_present_for(GS_MODULE_NAME, root, "7.0.14-12-pve"),
	      "the module of each kernel");

	/*
	 * install: its DKMS step removes this version for every kernel and builds it again for the running
	 * one. The other installed kernels with a build of NVIDIA's module get the livepatch module back;
	 * one that is gone, and the running one, which has it, are left alone.
	 */
	dkms_install_rc = 0;
	dkms_other_root = root;
	dkms_other_state = state;
	writef_kernel(root, state, "7.0.14-9-pve");
	CHECK(run_host(dkms_other_host, &out) == 0 &&
	      contains(out, "R dkms install -m geforce-sriov -v " GS_VERSION " -k 7.0.14-12-pve\n") &&
	      contains(out, "R dkms install -m geforce-sriov -v " GS_VERSION " -k 7.0.14-9-pve\n") &&
	      !contains(out, "-k 7.0.14-16-pve") && !contains(out, "-k 6.8.0-removed") &&
	      contains(out, "NVIDIA's module is also built for 7.0.14-12-pve, so the livepatch module geforce_sriov is installed for it too") &&
	      !contains(out, "warning"), "install: every other kernel with a build keeps the livepatch module: %s", out);
	free(out);
	/* The published record names the kernel of the latest build, which need not be the running one. */
	gs_pathf(p, sizeof(p), "%s/driver-build", state);
	writef(p, "kernel=7.0.14-20-pve\nmodule_sha256=0\n");
	gs_pathf(p, sizeof(p), "%s/lib/modules/7.0.14-20-pve/kernel", root);
	gs_mkdir_p(p, 0755);
	CHECK(gs_kernels_without_module(GS_MODULE_NAME, root, state, list, sizeof(list)) == 3 && contains(list, "7.0.14-20-pve") &&
	      contains(list, "7.0.14-12-pve") && contains(list, "7.0.14-9-pve"), "the kernel of the published record counts too: %s", list);
	dkms_install_rc = 1;
	CHECK(run_host(dkms_other_host, &out) == 0 &&
	      contains(out, "warning: `dkms install -m geforce-sriov -v " GS_VERSION " -k 7.0.14-12-pve` failed") &&
	      contains(out, "`sudo geforce-sriov rebuild --kernel 7.0.14-12-pve`") &&
	      contains(out, "-k 7.0.14-9-pve"), "install: a kernel DKMS cannot build for is a warning, and the next one is still tried: %s", out);
	free(out);
	dkms_install_rc = 0;

}

/* ---- the install tail's fixture: an Ampere and an Ada card, a driver record and a config (install_open) ---------------- */

static const struct fx_fn gpu_ada_wk[] = {
	{ "0000:04:00.0", "2783", "030000", "nvidia" },
	{ "0000:04:00.1", "22bc", "040300", "snd_hda_intel" },
	{ NULL, NULL, NULL, NULL }
};

static char wk_root[GS_PATH_MAX], wk_sys[GS_PATH_MAX], wk_scratch[GS_PATH_MAX];
static const char *wk_fail;    /* a command, as logged, that fails when it contains this text */
static int wk_enabled;         /* `systemctl is-enabled` answers yes */
static struct gs_config wk_cfg;

/* The commands of the install tail: logged as "R ...", failing on wk_fail; the DKMS ones keep a registration on disk, as dkms does. */
static int wk_run(const char *const argv[])
{
	char line[1024] = "", p[GS_PATH_MAX], name[128];
	int tree = 0;

	for (unsigned int i = 0; argv[i]; i++) {
		snprintf(line + strlen(line), sizeof(line) - strlen(line), "%s%s", i ? " " : "", argv[i]);
		tree |= strcmp(argv[i], "--dkmstree") == 0;
	}
	printf("R %s\n", line);
	if (strcmp(argv[0], "rmmod") == 0 && wk_fail && strstr(line, wk_fail))
		return 1;
	if (strcmp(argv[0], "rmmod") == 0) {
		gs_pathf(p, sizeof(p), "%s/module/%s", wk_sys, argv[1]);
		rm_rf(p);
		return 0;
	}
	if (strcmp(argv[0], "rm") == 0)
		return gs_run(argv);
	if (wk_fail && strstr(line, wk_fail))
		return 1;
	if (strcmp(argv[0], "systemctl") == 0 && strcmp(argv[1], "is-enabled") == 0)
		return wk_enabled ? 0 : 1;
	if (strcmp(argv[0], "dkms") == 0 && strcmp(argv[1], "add") == 0 && !tree) {
		gs_pathf(p, sizeof(p), "%s/var/lib/dkms/%s/" GS_VERSION, wk_root, argv[3]);
		gs_mkdir_p(p, 0755);
	}
	if (strcmp(argv[0], "dkms") == 0 && strcmp(argv[1], "remove") == 0) {
		gs_copy(name, sizeof(name), argv[2]);
		*strchr(name, '/') = '\0';
		gs_pathf(p, sizeof(p), "%s/var/lib/dkms/%s", wk_root, name);
		rm_rf(p);
	}
	return 0;
}

/* A host with the Ampere card at 03:00.0 and the Ada card at 04:00.0, a driver record (record), and the config text selecting cards. */
static void wk_new(const char *name, const char *record, const char *config)
{
	char p[GS_PATH_MAX];

	gs_pathf(wk_root, sizeof(wk_root), "%s/wk-%s", tmp, name);
	gs_pathf(wk_sys, sizeof(wk_sys), "%s/sys", wk_root);
	gs_pathf(wk_scratch, sizeof(wk_scratch), "%s/scratch", wk_root);
	gs_mkdir_p(wk_scratch, 0755);
	make_card(wk_sys, &topo_default, gpu_ampere, 0, "0/4");
	make_card(wk_sys, &topo_display, gpu_ada_wk, 0, "0/4");
	gs_pathf(p, sizeof(p), "%s" GS_STATE_DIR, wk_root);
	gs_mkdir_p(p, 0755);
	gs_pathf(p, sizeof(p), "%s" GS_DRIVER_BUILD, wk_root);
	writef(p, "%s", record);
	config_of(&wk_cfg, config);
	wk_fail = NULL;
	wk_enabled = 0;
}

static char *wk_file(const char *rel)
{
	char p[GS_PATH_MAX];

	gs_pathf(p, sizeof(p), "%s%s", wk_root, rel);
	return slurp(p);
}

static int run_hostcheck(char **out, enum gs_hostcheck_mode mode, const char *root, const char *cfg,
			 const struct gs_diag_opts *extra);
/* install --device's fixture, defined with test_install_select below. */
static struct gs_install_opts sel_opts;
static struct gs_select_env sel_env;
static struct gs_build_src sel_build;
static int select_host(void);
static void select_fixture(const char *name, int ada_boot, int display_record, const char *config);

/* ---- the activation fixtures: one card, a build record that names the stack, the config ---- */

static struct gs_build_src wka_src;
static char wka_root[GS_PATH_MAX];
static int wka_display; /* the record says display=1: a host with a display GPU */

/* The build record of the host; config (NULL: the defaults) is read as the config. */
static void wka_record(const char *config)
{
	build_for(&wka_src, wka_root, wka_display);
	writef(wka_src.record, "kernel=6.8.0\nmodule_build_id=deadbeef01020304\ndisplay=%d\nhost_cuda=0\nblackwell_vfcount=4\n", wka_display);
	act_opts.build = &wka_src;
	if (config)
		config_of(&act_cfg, config);
}

/* One card at 03:00.0 whose VFs activation enables. */
static void wka_host(const char *name, const struct fx_fn *fns, const char *config)
{
	one_card_host(name, fns, wka_root, sizeof(wka_root));
	wka_record(config ? config : "bdfs=0000:03:00.0\n");
}

static const struct fx_fn gpu_bw_03[] = {
	{ "0000:03:00.0", "2d04", "030000", "nvidia" },
	{ "0000:03:00.1", "22bc", "040300", "snd_hda_intel" },
	{ NULL, NULL, NULL, NULL }
};

/* A process below proc: its comm, and when node is set an open fd 3 on it. */
static void desk_proc(const char *proc, const char *pid, const char *comm, const char *node)
{
	char p[GS_PATH_MAX];

	gs_pathf(p, sizeof(p), "%s/%s/comm", proc, pid);
	writef(p, "%s\n", comm);
	if (!node)
		return;
	gs_pathf(p, sizeof(p), "%s/%s/fd", proc, pid);
	gs_mkdir_p(p, 0755);
	gs_pathf(p, sizeof(p), "%s/%s/fd/3", proc, pid);
	CHECK(symlink(node, p) == 0, "fd link %s", p);
}

/*
 * A display device below sys: the class device cls/name (drm card0, graphics fb0) with its device link to the PCI function bdf, which
 * gets vendor and a driver link to driver. bdf NULL: the link leads to the platform device simple-framebuffer.0 (simpledrm, efifb).
 */
static void desk_dev(const char *sys, const char *cls, const char *name, const char *bdf, const char *vendor, const char *driver)
{
	char p[GS_PATH_MAX], q[GS_PATH_MAX];

	if (bdf) {
		gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/vendor", sys, bdf);
		writef(p, "%s\n", vendor);
		gs_pathf(p, sizeof(p), "%s/bus/pci/drivers/%s", sys, driver);
		gs_mkdir_p(p, 0755);
		gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/driver", sys, bdf);
		gs_pathf(q, sizeof(q), "../../drivers/%s", driver);
		link_to(q, p);
		gs_pathf(q, sizeof(q), "../../../bus/pci/devices/%s", bdf);
	} else {
		gs_pathf(p, sizeof(p), "%s/devices/platform/simple-framebuffer.0", sys);
		gs_mkdir_p(p, 0755);
		gs_copy(q, sizeof(q), "../../../devices/platform/simple-framebuffer.0");
	}
	gs_pathf(p, sizeof(p), "%s/class/%s/%s", sys, cls, name);
	gs_mkdir_p(p, 0755);
	gs_pathf(p, sizeof(p), "%s/class/%s/%s/device", sys, cls, name);
	link_to(q, p);
}

/*
 * The graphical session detector of install, setup and status (src/nvlibs.c): only a session that draws on an NVIDIA GPU counts,
 * because only that one is touched by NVIDIA's installer. Designed to detect each false refusal of a fine install (each check
 * names it), and a session on an NVIDIA GPU that is not seen: a display server or a process off the list on an NVIDIA card node or
 * framebuffer, and NVIDIA's X driver without KMS, which holds only /dev/nvidia* nodes.
 */
static void test_desktop_session(void)
{
	static const char *const refused[] = { "Xorg", "gnome-shell", "sway" };
	char proc[GS_PATH_MAX], sys[GS_PATH_MAX], p[GS_PATH_MAX], who[96];

	gs_pathf(proc, sizeof(proc), "%s/desk-proc", tmp);
	gs_pathf(sys, sizeof(sys), "%s/desk-sys", tmp);
	gs_mkdir_p(proc, 0755);
	desk_dev(sys, "drm", "card0", "0000:00:02.0", "0x8086", "i915");        /* an Intel iGPU */
	desk_dev(sys, "drm", "card1", "0000:03:00.0", "0x10de", "nvidia");      /* the NVIDIA card */
	desk_dev(sys, "drm", "card2", "0000:05:00.0", "0x1a03", "ast");         /* a server BMC */
	desk_dev(sys, "graphics", "fb0", NULL, NULL, NULL);                     /* simpledrm or efifb */
	desk_dev(sys, "graphics", "fb2", "0000:03:00.0", "0x10de", "nvidia");   /* nvidia-drm's fbdev */
	gs_pathf(p, sizeof(p), "%s/class/graphics/fb1", sys);                   /* a framebuffer without a device link */
	gs_mkdir_p(p, 0755);
	CHECK(!gs_desktop_session(sys, proc, NULL, who, sizeof(who)) && !who[0], "no process: no session");

	/* Fails if a desktop on an iGPU or a BMC refuses install: the compositor and the X server hold only those GPUs' card nodes. */
	desk_proc(proc, "20", "gnome-shell", "/dev/dri/card0");
	desk_proc(proc, "21", "Xwayland", NULL);
	desk_proc(proc, "22", "Xorg", "/dev/dri/card2");
	desk_proc(proc, "23", "systemd-logind", "/dev/dri/card0");
	CHECK(!gs_desktop_session(sys, proc, NULL, who, sizeof(who)), "a desktop on an iGPU and on a BMC: no session: %s", who);

	/* Fails if a framebuffer of simpledrm or efifb, or one whose device cannot be resolved, refuses install. */
	desk_proc(proc, "24", "fbterm", "/dev/fb0");
	desk_proc(proc, "25", "fbi", "/dev/fb1");
	CHECK(!gs_desktop_session(sys, proc, NULL, who, sizeof(who)), "firmware and unresolvable framebuffers: no session: %s", who);

	/* Fails if the boot splash or a console login refuses install: plymouth on the NVIDIA card's node, getty on a terminal. A greeter
	 * that has exited holds nothing, so it has no process here. */
	desk_proc(proc, "26", "plymouthd", "/dev/dri/card1");
	desk_proc(proc, "27", "agetty", "/dev/tty1");
	CHECK(!gs_desktop_session(sys, proc, NULL, who, sizeof(who)), "plymouth and getty: no session: %s", who);

	/* Fails if NVIDIA's daemons, a transcoder or a CUDA job refuses install: they hold /dev/nvidia* and render nodes only. */
	desk_proc(proc, "28", "nvidia-vgpu-mgr", "/dev/nvidiactl");
	desk_proc(proc, "29", "nvidia-vgpud", "/dev/nvidia0");
	desk_proc(proc, "30", "ffmpeg", "/dev/dri/renderD129");
	desk_proc(proc, "31", "python3", "/dev/nvidia-uvm");
	CHECK(!gs_desktop_session(sys, proc, NULL, who, sizeof(who)), "vGPU daemons, a transcoder, a CUDA job: no session: %s", who);

	/* Fails if a VM refuses install: QEMU holds VFIO nodes and, for a GL display, a render node. */
	desk_proc(proc, "32", "qemu-system-x86", "/dev/vfio/12");
	desk_proc(proc, "33", "qemu-system-x86", "/dev/dri/renderD128");
	CHECK(!gs_desktop_session(sys, proc, NULL, who, sizeof(who)), "QEMU: no session: %s", who);

	/* The status line counts no display server that draws on another GPU only: no "draws in software" for the iGPU's desktop. */
	gs_pathf(p, sizeof(p), "%s/20/maps", proc);
	writef(p, "7f00 r-xp /usr/lib/x86_64-linux-gnu/libEGL_mesa.so.0\n");
	gs_pathf(p, sizeof(p), "%s/22/maps", proc);
	writef(p, "7f00 r-xp /usr/lib/xorg/modules/drivers/modesetting_drv.so\n");
	CHECK(gs_desktop_servers(sys, proc, who, sizeof(who)) == -2 && strcmp(who, "Xwayland (pid 21)") == 0,
	      "only Xwayland, whose nodes and map are not seen, is left: %s", who);
	gs_pathf(p, sizeof(p), "%s/21", proc);
	rm_rf(p);
	CHECK(gs_desktop_servers(sys, proc, who, sizeof(who)) == -1, "a desktop on another GPU: no display server on an NVIDIA GPU: %s", who);

	/* The true refusals: a process off the list on the NVIDIA card's framebuffer or card node, then a display server on the list wins. */
	desk_proc(proc, "40", "fbterm", "/dev/fb2");
	CHECK(gs_desktop_session(sys, proc, NULL, who, sizeof(who)) && strcmp(who, "process 40 (fbterm)") == 0, "the NVIDIA card's framebuffer: %s", who);
	gs_pathf(p, sizeof(p), "%s/40", proc);
	rm_rf(p);
	desk_proc(proc, "41", "hikari", "/dev/dri/card1");
	CHECK(gs_desktop_session(sys, proc, NULL, who, sizeof(who)) && strcmp(who, "process 41 (hikari)") == 0,
	      "a process off the list on the NVIDIA card's node: %s", who);
	for (size_t k = 0; k < sizeof(refused) / sizeof(refused[0]); k++) {
		char want[64];

		gs_pathf(p, sizeof(p), "%s/50", proc);
		rm_rf(p);
		desk_proc(proc, "50", refused[k], "/dev/dri/card1");
		snprintf(want, sizeof(want), "process 50 (%s)", refused[k]);
		CHECK(gs_desktop_session(sys, proc, NULL, who, sizeof(who)) && strcmp(who, want) == 0, "%s on the NVIDIA card, named first: %s",
		      refused[k], who);
	}
	gs_pathf(p, sizeof(p), "%s/41", proc);
	rm_rf(p);
	gs_pathf(p, sizeof(p), "%s/50", proc);
	rm_rf(p);
	desk_proc(proc, "51", "Xorg", "/dev/nvidia-modeset");
	CHECK(gs_desktop_session(sys, proc, NULL, who, sizeof(who)) && strcmp(who, "process 51 (Xorg)") == 0,
	      "NVIDIA's X driver without KMS holds only NVIDIA nodes: %s", who);
	gs_pathf(p, sizeof(p), "%s/51/maps", proc);
	writef(p, "7f00 r-xp /usr/lib/x86_64-linux-gnu/libEGL_nvidia.so.580.95.02\n");
	CHECK(gs_desktop_servers(sys, proc, who, sizeof(who)) == 1 && strcmp(who, "the X server (pid 51)") == 0,
	      "the draw check reads the same list: %s", who);

	/*
	 * The form for one GPU (the scheduler step: NVIDIA refuses it while a session draws on that GPU). Fails if a session on another
	 * NVIDIA GPU counts for this one, if a node of no GPU (nvidia-modeset) counts, or if a session on this GPU is missed: its card
	 * node, or for NVIDIA's X driver without KMS the /dev/nvidiaN node of the GPU's Device Minor.
	 */
	{
		struct gs_addr a03, a04;

		gs_addr_parse("0000:03:00.0", &a03);
		gs_addr_parse("0000:04:00.0", &a04);
		desk_dev(sys, "drm", "card3", "0000:04:00.0", "0x10de", "nvidia");
		gs_pathf(p, sizeof(p), "%s/driver/nvidia/gpus/0000:03:00.0/information", proc);
		writef(p, "Model: NVIDIA GeForce\nDevice Minor: 0\n");
		gs_pathf(p, sizeof(p), "%s/driver/nvidia/gpus/0000:04:00.0/information", proc);
		writef(p, "Model: NVIDIA GeForce\nDevice Minor: 1\n");
		CHECK(!gs_desktop_session(sys, proc, &a03, who, sizeof(who)), "nvidia-modeset belongs to no GPU: %s", who);
		desk_proc(proc, "52", "Xorg", "/dev/nvidia1");
		CHECK(gs_desktop_session(sys, proc, &a04, who, sizeof(who)) && strcmp(who, "process 52 (Xorg)") == 0, "X on the minor of 04:00.0: %s", who);
		CHECK(!gs_desktop_session(sys, proc, &a03, who, sizeof(who)), "X on another GPU's minor: no session on 03:00.0: %s", who);
		desk_proc(proc, "53", "gnome-shell", "/dev/dri/card1");
		CHECK(gs_desktop_session(sys, proc, &a03, who, sizeof(who)) && strcmp(who, "process 53 (gnome-shell)") == 0,
		      "a compositor on the card node of 03:00.0: %s", who);
	}
}

/* ---- status on a fixture root: the helper of the stack, Blackwell and slot sections ---- */

static struct gs_diag_opts wks_opts;
static int wks_host(void)
{
	return gs_cmd_status(&wks_opts);
}

static int wks_status(const char *root, const char *config, const struct gs_build_src *src, char **out)
{
	char cfg[GS_PATH_MAX];

	gs_pathf(cfg, sizeof(cfg), "%s/wks-config", root);
	writef(cfg, "%s", config);
	memset(&wks_opts, 0, sizeof(wks_opts));
	wks_opts.sysroot = root;
	wks_opts.config_path = cfg;
	wks_opts.build = src;
	return run_host(wks_host, out);
}

/* The paths of the library fixtures are far shorter than the buffers; GCC cannot know that. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-truncation"
/*
 * NVIDIA's libraries and programs for host CUDA and the host desktop (src/nvlibs.c). The driver step leaves a set in a staging
 * directory with an index; install puts each file where NVIDIA's installer puts it, here in a fixture tree that gs_nvgl points
 * into. ldconfig, dpkg-query and dpkg-divert are fixtures: what they are run with, what `ldconfig -p` answers, which package owns
 * which file, and which diversions dpkg holds.
 */
#define NV_INDEX_MAX 32768
static char nv_root[GS_PATH_MAX], nv_state_dir[GS_PATH_MAX], nv_manifest[GS_PATH_MAX], nv_stage[GS_PATH_MAX];
static char nv_loader[4 * GS_PATH_MAX], nv_index[NV_INDEX_MAX];
static size_t nv_at;
static char nv_owned[4][GS_PATH_MAX], nv_owner[4][64]; /* the files dpkg says a package owns */
static int nv_want;
static const char *nv_accept;     /* the version the installed nvidia.ko accepts; NULL: not known */
static const char *nv_xconf_text; /* NVIDIA's output-class file in the stage; NULL: a usual one */

/* gs_nvgl into the fixture tree, as NVIDIA's installer lays out a Debian host. */
static void nv_paths(const char *root)
{
	gs_pathf(gs_nvgl.lib[0], GS_PATH_MAX, "%s/usr/lib/x86_64-linux-gnu", root);
	gs_pathf(gs_nvgl.lib[1], GS_PATH_MAX, "%s/usr/lib64", root);
	gs_pathf(gs_nvgl.lib[2], GS_PATH_MAX, "%s/usr/lib", root);
	gs_pathf(gs_nvgl.lib32[0], GS_PATH_MAX, "%s/usr/lib/i386-linux-gnu", root);
	gs_pathf(gs_nvgl.lib32[1], GS_PATH_MAX, "%s/usr/lib32", root);
	gs_pathf(gs_nvgl.bin, GS_PATH_MAX, "%s/usr/bin", root);
	gs_pathf(gs_nvgl.man, GS_PATH_MAX, "%s/usr/share/man", root);
	gs_pathf(gs_nvgl.xorg, GS_PATH_MAX, "%s/usr/lib/xorg/modules", root);
	gs_pathf(gs_nvgl.xconf, GS_PATH_MAX, "%s/usr/share/X11/xorg.conf.d", root);
	gs_pathf(gs_nvgl.egl_vendor, GS_PATH_MAX, "%s/usr/share/glvnd/egl_vendor.d", root);
	gs_pathf(gs_nvgl.egl_platform, GS_PATH_MAX, "%s/usr/share/egl/egl_external_platform.d", root);
	gs_pathf(gs_nvgl.vulkan_icd, GS_PATH_MAX, "%s/etc/vulkan/icd.d", root);
	gs_pathf(gs_nvgl.vulkan_layer, GS_PATH_MAX, "%s/etc/vulkan/implicit_layer.d", root);
	gs_pathf(gs_nvgl.vulkansc_icd, GS_PATH_MAX, "%s/etc/vulkansc/icd.d", root);
	gs_pathf(gs_nvgl.opencl_icd, GS_PATH_MAX, "%s/etc/OpenCL/vendors", root);
	gs_pathf(gs_nvgl.share_nvidia, GS_PATH_MAX, "%s/usr/share/nvidia", root);
	gs_pathf(gs_nvgl.applications, GS_PATH_MAX, "%s/usr/share/applications", root);
	gs_pathf(gs_nvgl.icons, GS_PATH_MAX, "%s/usr/share/icons/hicolor", root);
	gs_pathf(gs_nvgl.divert, GS_PATH_MAX, "%s/state/diverted", root);
	gs_pathf(gs_nvgl.backup, GS_PATH_MAX, "%s/state/backup", root);
	gs_pathf(gs_nvgl.nvidia_log, GS_PATH_MAX, "%s/var/lib/nvidia/log", root);
}

static int nv_capture(const char *const argv[], char *out, size_t len)
{
	out[0] = '\0';
	if (strcmp(argv[0], "ldconfig") == 0) {
		snprintf(out, len, "%s", nv_loader);
		return 0;
	}
	if (strcmp(argv[0], "dpkg-query") == 0) {
		for (unsigned int k = 0; k < 4; k++)
			if (nv_owned[k][0] && strcmp(argv[2], nv_owned[k]) == 0) {
				snprintf(out, len, "%s: %s\n", nv_owner[k], argv[2]);
				return 0;
			}
		snprintf(out, len, "dpkg-query: no path found matching pattern %s\n", argv[2]);
		return 1;
	}
	/* dpkg-divert --listpackage PATH: the fixture's diversion is the diverted file itself (run_host runs in a child process). */
	if (strcmp(argv[0], "dpkg-divert") == 0) {
		char to[GS_PATH_MAX];

		if (!gs_pathf(to, sizeof(to), "%s%s", gs_nvgl.divert, argv[2]) && gs_exists(to))
			snprintf(out, len, "geforce-sriov\n");
		return 0;
	}
	return 0;
}

/* Says what it runs; rm runs, and dpkg-divert moves the file as dpkg does. */
static int nv_run(const char *const argv[])
{
	char to[GS_PATH_MAX];

	printf("R");
	for (unsigned int i = 0; argv[i]; i++)
		printf(" %s", argv[i]);
	printf("\n");
	fflush(stdout);
	if (strcmp(argv[0], "rm") == 0)
		return gs_run(argv);
	if (strcmp(argv[0], "dpkg-divert") == 0 && strcmp(argv[4], "--divert") == 0)
		return rename(argv[6], argv[5]) ? 2 : 0;
	if (strcmp(argv[0], "dpkg-divert") == 0 && strcmp(argv[4], "--remove") == 0)
		return gs_pathf(to, sizeof(to), "%s%s", gs_nvgl.divert, argv[5]) || rename(to, argv[5]) ? 2 : 0;
	return 0;
}
static const struct gs_nvlibs_io nv_io = { nv_run, nv_capture };

/* The fixture tree: an empty manifest, a stage directory that is not made yet, and gs_nvgl inside it. */
static void nv_tree(const char *name)
{
	gs_pathf(nv_root, sizeof(nv_root), "%s/%s", tmp, name);
	gs_pathf(nv_state_dir, sizeof(nv_state_dir), "%s/state", nv_root);
	gs_mkdir_p(nv_state_dir, 0755);
	gs_pathf(nv_manifest, sizeof(nv_manifest), "%s/installed-files", nv_state_dir);
	nv_paths(nv_root);
	gs_mkdir_p(gs_nvgl.lib[0], 0755);
	memset(nv_owned, 0, sizeof(nv_owned));
}

/* A new index for version v in nv_stage. */
static void nv_begin(const char *v)
{
	const char *const rm[] = { "rm", "-rf", "--", nv_stage, NULL };

	gs_run(rm);
	gs_mkdir_p(nv_stage, 0755);
	nv_at = (size_t)snprintf(nv_index, sizeof(nv_index), "version=%s\n", v);
}
/* One file of the stage at rel, with its index line: file=<class> <rel> <mode> <digest> <name>. */
static void nv_file(const char *class, const char *rel, const char *mode, const char *name, const char *content)
{
	char p[GS_PATH_MAX], d[GS_PATH_MAX], sha[65];
	const char *slash;

	gs_pathf(p, sizeof(p), "%s/%s", nv_stage, rel);
	slash = strrchr(p, '/');
	gs_pathf(d, sizeof(d), "%.*s", (int)(slash - p), p);
	gs_mkdir_p(d, 0755);
	writef(p, "%s", content);
	gs_sha256_file(p, sha);
	nv_at += (size_t)snprintf(nv_index + nv_at, sizeof(nv_index) - nv_at, "file=%s %s %s %s %s\n", class, rel, mode, sha, name);
}
static void nv_link(const char *class, const char *name, const char *to)
{
	nv_at += (size_t)snprintf(nv_index + nv_at, sizeof(nv_index) - nv_at, "link=%s %s %s\n", class, name, to);
}
static void nv_end(void)
{
	char p[GS_PATH_MAX];

	gs_pathf(p, sizeof(p), "%s/index", nv_stage);
	writef(p, "%s", nv_index);
}

/* Is there an entry (any kind) at dir/name, a link to to? */
static int nv_has(const char *dir, const char *name)
{
	char p[GS_PATH_MAX];
	struct stat st;

	return !gs_pathf(p, sizeof(p), "%s/%s", dir, name) && lstat(p, &st) == 0;
}
static int nv_link_is(const char *dir, const char *name, const char *to)
{
	char p[GS_PATH_MAX], have[GS_PATH_MAX];
	ssize_t n;

	gs_pathf(p, sizeof(p), "%s/%s", dir, name);
	n = readlink(p, have, sizeof(have) - 1);
	return n > 0 && (have[n] = '\0', strcmp(have, to) == 0);
}
static int nv_mode_is(const char *dir, const char *name, mode_t mode)
{
	char p[GS_PATH_MAX];
	struct stat st;

	gs_pathf(p, sizeof(p), "%s/%s", dir, name);
	return stat(p, &st) == 0 && (st.st_mode & 0777) == mode;
}
static int nv_text_is(const char *path, const char *want)
{
	char *text = slurp(path);
	int r = text && strcmp(text, want) == 0;

	free(text);
	return r;
}
static int nv_uninstall(void)
{
	return gs_uninstall_files(nv_manifest, nv_root, NULL);
}

/* Every file, directory and link below dir with its digest or target, in name order, except skip. */
static void nv_dump(const char *dir, const char *skip, char *out, size_t cap)
{
	struct dirent **names;
	int n = scandir(dir, &names, NULL, alphasort);

	for (int i = 0; i < n; i++) {
		char p[GS_PATH_MAX], sha[65], to[GS_PATH_MAX];
		struct stat st;
		size_t at = strlen(out);
		ssize_t k;

		if (strcmp(names[i]->d_name, ".") && strcmp(names[i]->d_name, "..") &&
		    !gs_pathf(p, sizeof(p), "%s/%s", dir, names[i]->d_name) && !(skip && strcmp(p, skip) == 0) && lstat(p, &st) == 0) {
			if (S_ISDIR(st.st_mode)) {
				snprintf(out + at, cap - at, "d %s\n", p);
				nv_dump(p, skip, out, cap);
			} else if (S_ISLNK(st.st_mode)) {
				k = readlink(p, to, sizeof(to) - 1);
				to[k > 0 ? k : 0] = '\0';
				snprintf(out + at, cap - at, "l %s -> %s\n", p, to);
			} else {
				gs_sha256_file(p, sha);
				snprintf(out + at, cap - at, "f %s %s\n", p, sha);
			}
		}
		free(names[i]);
	}
	free(names);
}

/* ---- uninstall: the package's library directory ---- */

static char ul_manifest[GS_PATH_MAX], ul_modprobe[GS_PATH_MAX];

static int ul_uninstall(void)
{
	return gs_uninstall_files(ul_manifest, ul_modprobe, NULL);
}

/*
 * The manifest lists <prefix>/lib/geforce-sriov and its libgeforce_sriov.so; an earlier build left libgeforce_sriov.so.1234abcd
 * beside it, which no manifest lists. Uninstall removes both libraries and then the directory; a file of another name stays, and so
 * does the directory that holds it. The same holds when the manifest lists only the library (the directory was there before the
 * install). Detects a leftover hook library that keeps the directory (and the hook) on the host, or a file that is not the
 * package's removed.
 */
static void test_uninstall_libdir(void)
{
	for (int extra = 0; extra < 3; extra++) {
		char base[GS_PATH_MAX], dir[GS_PATH_MAX], lib[GS_PATH_MAX], old[GS_PATH_MAX], other[GS_PATH_MAX], sha[65], want[GS_PATH_MAX + 16], *out;
		int rc;

		gs_pathf(base, sizeof(base), "%s/uninstall-libdir-%d", tmp, extra);
		gs_pathf(dir, sizeof(dir), "%s/usr/lib/geforce-sriov", base);
		gs_pathf(lib, sizeof(lib), "%s/libgeforce_sriov.so", dir);
		gs_pathf(old, sizeof(old), "%s/libgeforce_sriov.so.1234abcd", dir);
		gs_pathf(other, sizeof(other), "%s/notes.txt", dir);
		writef(lib, "the hook\n");
		writef(old, "an earlier build's hook\n");
		if (extra == 1)
			writef(other, "not the package's\n");
		if (gs_sha256_file(lib, sha))
			die(lib);
		gs_pathf(ul_manifest, sizeof(ul_manifest), "%s/installed-files", base);
		writef(ul_manifest, "%s%s%sf %s %s\n", extra == 2 ? "" : "d - ", extra == 2 ? "" : dir, extra == 2 ? "" : "\n", sha, lib);
		gs_pathf(ul_modprobe, sizeof(ul_modprobe), "%s/modprobe.d", base);
		gs_mkdir_p(ul_modprobe, 0755);
		rc = run_host(ul_uninstall, &out);
		snprintf(want, sizeof(want), "removed %s\n", old);
		CHECK(!gs_exists(lib) && !gs_exists(old) && contains(out, want), "%s: both libraries removed: rc=%d %s",
		      extra == 1 ? "another file beside them" : extra ? "no directory entry" : "the libraries alone", rc, out);
		CHECK(extra == 1 ? gs_exists(other) && gs_exists(dir) : rc == GS_EXIT_OK && !gs_exists(dir),
		      "%s: rc=%d %s", extra == 1 ? "the file of another name and its directory stay" : "the directory is removed", rc, out);
		free(out);
	}
}

/* ---- host CUDA ---- */

static int cu_apply(void)
{
	const struct gs_nvdest d = { nv_stage, NULL };

	return gs_nvlibs_apply(&gs_nvset_cuda, nv_manifest, &d, nv_want, &nv_io);
}
/*
 * What the driver step leaves for the libraries of names (space-separated) in one version: each file for the library directory with
 * the link the loader follows (.so.4 for the NVVM libraries, .so.1 for the others, as in NVIDIA's package); with libcuda, its link
 * without a version and its 32-bit file.
 */
static void cu_stage_names(const char *v, const char *names)
{
	char rel[96], so[96];

	nv_begin(v);
	for (const char *n = names; *n; n += strspn(n, " ")) {
		size_t nl = strcspn(n, " ");

		snprintf(rel, sizeof(rel), "%.*s.so.%s", (int)nl, n, v);
		snprintf(so, sizeof(so), "%.*s.so.%s", (int)nl, n, strncmp(n, "libnvidia-nvvm", 14) == 0 ? "4" : "1");
		nv_file("lib", rel, "0755", rel, rel);
		nv_link("lib", so, rel);
		n += nl;
	}
	if (strstr(names, "libcuda ") || strcmp(names, "libcuda") == 0) {
		snprintf(rel, sizeof(rel), "libcuda.so.%s", v);
		nv_link("lib", "libcuda.so", "libcuda.so.1");
		snprintf(so, sizeof(so), "32/libcuda.so.%s", v);
		nv_file("lib32", so, "0755", rel, "32-bit libcuda\n");
		nv_link("lib32", "libcuda.so.1", rel);
	}
	nv_end();
}
/* The rest of the CUDA set: OptiX's data file, the OpenCL vendor file, the programs and a manual page; the same in every version. */
static void cu_stage_rest(void)
{
	nv_file("share_nvidia", "nvoptix.bin", "0444", "nvoptix.bin", "optix data\n");
	nv_file("opencl_icd", "nvidia.icd", "0444", "nvidia.icd", "libnvidia-opencl.so.1\n");
	nv_file("bin", "nvidia-persistenced", "0755", "nvidia-persistenced", "#!/bin/sh\n");
	nv_file("bin", "nvidia-cuda-mps-control", "0755", "nvidia-cuda-mps-control", "#!/bin/sh\nmps\n");
	nv_file("man/man1", "nvidia-persistenced.1.gz", "0444", "nvidia-persistenced.1.gz", "manual\n");
	/* A program the vGPU host package installs too: its log lists it (test_cuda_libs). */
	nv_file("bin", "nvidia-debugdump", "0755", "nvidia-debugdump", "#!/bin/sh\nlinux package's\n");
	nv_end();
}
static void cu_stage_make(const char *v)
{
	cu_stage_names(v, GS_CUDA_LIBS);
	cu_stage_rest();
}

static void test_cuda_libs(void)
{
	const struct gs_nvgl_paths saved = gs_nvgl;
	char p[GS_PATH_MAX], q[GS_PATH_MAX], line[2 * GS_PATH_MAX], dir[GS_PATH_MAX], version[32], bad[GS_PATH_MAX], icd[GS_PATH_MAX];
	char want_line[2 * GS_PATH_MAX], debugdump[GS_PATH_MAX], other[GS_PATH_MAX], *out, *text;
	const char *L;

	nv_tree("cuda-libs");
	L = gs_nvgl.lib[0];
	gs_pathf(nv_stage, sizeof(nv_stage), "%s/host-cuda", nv_state_dir);
	snprintf(nv_loader, sizeof(nv_loader), "\tlibc.so.6 (libc6,x86-64) => %s/libc.so.6\n", L);
	gs_pathf(icd, sizeof(icd), "%s/nvidia.icd", gs_nvgl.opencl_icd);
	gs_pathf(debugdump, sizeof(debugdump), "%s/nvidia-debugdump", gs_nvgl.bin);

	/* Host CUDA is on and nothing was handed over: one warning, nothing installed. */
	nv_want = 1;
	CHECK(run_host(cu_apply, &out) == 0 && !nv_has(L, "libcuda.so.1") &&
	      contains(out, "warning: host CUDA is on, but NVIDIA's CUDA library (libcuda) is not installed, so CUDA\n"
			    "programs on the host cannot start.") &&
	      contains(out, "Run `sudo ./geforce-sriov setup --host-cuda=on --vgpu-bundle PATH` in the source folder with that download."),
	      "nothing staged, nothing installed: %s", out);
	free(out);
	CHECK(gs_nvlibs_line(&gs_nvset_cuda, nv_manifest, 1, NULL, line, sizeof(line)) == -1 && contains(line, "not installed, so CUDA programs on the host cannot start"),
	      "status says so: %s", line);
	CHECK(gs_nvlibs_line(&gs_nvset_cuda, nv_manifest, 0, NULL, line, sizeof(line)) == 0 && !line[0], "and nothing when host CUDA is off");

	/* An index that does not fit its files is not installed from. */
	cu_stage_make("580.159.03");
	gs_pathf(p, sizeof(p), "%s/libcuda.so.580.159.03", nv_stage);
	writef(p, "not the file the index names\n");
	CHECK(run_host(cu_apply, &out) == 0 && !nv_has(L, "libcuda.so.580.159.03") &&
	      contains(out, "does not hold what the driver step recorded there; NVIDIA's CUDA libraries\nare not installed from it."),
	      "a staging directory that was changed: %s", out);
	free(out);

	/*
	 * What is in the way: the distribution's nvidia.icd (a Debian package owns it), a libcuda.so.1 of no package, and the vGPU host
	 * package's nvidia-debugdump, which its installer's log lists.
	 */
	gs_mkdir_p(gs_nvgl.opencl_icd, 0755);
	writef(icd, "the distribution's nvidia.icd\n");
	gs_copy(nv_owned[0], sizeof(nv_owned[0]), icd);
	gs_copy(nv_owner[0], sizeof(nv_owner[0]), "nvidia-opencl-icd:amd64");
	gs_pathf(other, sizeof(other), "%s/libcuda.so.1", L);
	writef(other, "another libcuda\n");
	writef(debugdump, "host package's\n");
	snprintf(line, sizeof(line), "580.159.01\nNVIDIA Accelerated Graphics Driver for Linux-x86_64\n1: %s\n123456\n", debugdump);
	writef(gs_nvgl.nvidia_log, "%s", line);

	/* Install: the libraries and their links in the system's library directory, the programs in /usr/bin, ldconfig. */
	cu_stage_make("580.159.03");
	CHECK(run_host(cu_apply, &out) == 0 && nv_has(L, "libcuda.so.580.159.03") && nv_has(L, "libnvidia-nvvm.so.580.159.03") &&
	      nv_has(L, "libnvidia-ptxjitcompiler.so.580.159.03") && nv_has(L, "libnvcuvid.so.580.159.03") && nv_has(L, "libnvidia-encode.so.580.159.03"),
	      "the libraries are in the system's library directory: %s", out);
	CHECK(nv_link_is(L, "libcuda.so.1", "libcuda.so.580.159.03") && nv_link_is(L, "libcuda.so", "libcuda.so.1") &&
	      nv_link_is(L, "libnvidia-nvvm.so.4", "libnvidia-nvvm.so.580.159.03") && nv_link_is(L, "libnvcuvid.so.1", "libnvcuvid.so.580.159.03") &&
	      nv_link_is(L, "libnvoptix.so.1", "libnvoptix.so.580.159.03"), "the links NVIDIA's installer makes: %s", out);
	/* A failure it catches: nvidia-persistenced or the MPS programs left out, or not executable, or put anywhere but /usr/bin. */
	CHECK(nv_mode_is(gs_nvgl.bin, "nvidia-persistenced", 0755) && nv_mode_is(gs_nvgl.bin, "nvidia-cuda-mps-control", 0755) &&
	      nv_mode_is(L, "libcuda.so.580.159.03", 0755) && nv_has(gs_nvgl.man, "man1/nvidia-persistenced.1.gz") &&
	      nv_mode_is(gs_nvgl.share_nvidia, "nvoptix.bin", 0444), "the programs in /usr/bin, executable; the manual page; the data file read-only");
	/* A failure it catches: a file of the vGPU host package replaced by the Linux driver package's copy. */
	CHECK(nv_text_is(debugdump, "host package's\n") && contains(out, "nvidia-debugdump is not installed: NVIDIA's vGPU host package installed it"),
	      "the host package's nvidia-debugdump is not touched: %s", out);
	/* A failure it catches: a file of a Debian package overwritten (apt would then put its own back over the set), or not diverted. */
	snprintf(q, sizeof(q), "R dpkg-divert --package geforce-sriov --rename --divert %s%s %s\n", gs_nvgl.divert, icd, icd);
	gs_pathf(p, sizeof(p), "%s%s", gs_nvgl.divert, icd);
	CHECK(contains(out, q) && nv_text_is(p, "the distribution's nvidia.icd\n") && nv_text_is(icd, "libnvidia-opencl.so.1\n") &&
	      contains(out, "set aside ") && contains(out, "the file of the package nvidia-opencl-icd:amd64 is diverted to"),
	      "the distribution's nvidia.icd is diverted, and NVIDIA's is in its place: %s", out);
	/* A failure it catches: a file of no package overwritten, so uninstall cannot put it back. */
	gs_pathf(p, sizeof(p), "%s%s", gs_nvgl.backup, other);
	CHECK(nv_text_is(p, "another libcuda\n") && nv_link_is(L, "libcuda.so.1", "libcuda.so.580.159.03") &&
	      contains(out, "it belongs to no package and is moved to "), "a libcuda.so.1 of no package is moved to the backup: %s", out);
	/* A failure it catches: 32-bit files written to /usr/lib, which holds the 64-bit directory, on a host without a 32-bit one. */
	gs_pathf(p, sizeof(p), "%s/libcuda.so.580.159.03", gs_nvgl.lib[2]);
	CHECK(!gs_exists(p) && !gs_exists(gs_nvgl.lib32[0]) && !gs_exists(gs_nvgl.lib32[1]) &&
	      contains(out, "host CUDA: the 32-bit files are not installed: this host has no 32-bit library directory"),
	      "no 32-bit library directory: the 32-bit files are left out, and said: %s", out);
	snprintf(want_line, sizeof(want_line), "host CUDA: NVIDIA's CUDA libraries and programs 580.159.03 are installed where NVIDIA's installer puts them (libraries in %s)\n", L);
	CHECK(contains(out, want_line) && contains(out, "R ldconfig\n") && !gs_exists(nv_stage) && !contains(out, "warning"),
	      "said, ldconfig is run, the staging directory is gone: %s", out);
	free(out);
	text = slurp(nv_manifest);
	snprintf(q, sizeof(q), "s cuda %s/libcuda.so.580.159.03\n", L);
	snprintf(want_line, sizeof(want_line), "v nvidia-opencl-icd:amd64 %s\n", icd);
	CHECK(text && contains(text, q) && contains(text, want_line) && contains(text, "b ") && contains(text, "l libcuda.so.580.159.03 "),
	      "the manifest lists the files, the links, the set and what was set aside: %s", text ? text : "(none)");
	free(text);
	CHECK(gs_nvlibs_state(&gs_nvset_cuda, nv_manifest, dir, sizeof(dir), version, sizeof(version), bad, sizeof(bad)) == 1 &&
	      strcmp(dir, L) == 0 && strcmp(version, "580.159.03") == 0, "the manifest says what is installed: %s %s", dir, version);
	snprintf(nv_loader, sizeof(nv_loader), "\tlibcuda.so.1 (libc6,x86-64) => %s/libcuda.so.1\n", L);
	snprintf(want_line, sizeof(want_line), "libcuda 580.159.03 is installed in %s", L);
	CHECK(gs_nvlibs_line(&gs_nvset_cuda, nv_manifest, 1, nv_capture, line, sizeof(line)) == 1 && strcmp(line, want_line) == 0, "status and doctor: %s", line);
	/* A failure it catches: dpkg dropped the diversion (dpkg-divert --remove by hand), and an apt upgrade can now write over the file. */
	gs_pathf(p, sizeof(p), "%s%s", gs_nvgl.divert, icd);
	gs_pathf(q, sizeof(q), "%s.away", p);
	CHECK(rename(p, q) == 0, "the diversion goes");
	CHECK(gs_nvlibs_line(&gs_nvset_cuda, nv_manifest, 1, nv_capture, line, sizeof(line)) == -1 && contains(line, "dpkg no longer diverts ") &&
	      contains(line, icd), "a diversion dpkg no longer has: %s", line);
	CHECK(rename(q, p) == 0, "the diversion is back");
	/* Under the merged /usr the loader names /lib/x86_64-linux-gnu: the same directory. */
	gs_pathf(p, sizeof(p), "%s/lib", nv_root);
	CHECK(symlink("usr/lib", p) == 0, "the merged /usr");
	snprintf(nv_loader, sizeof(nv_loader), "\tlibcuda.so.1 (libc6,x86-64) => %s/lib/x86_64-linux-gnu/libcuda.so.1\n", nv_root);
	CHECK(gs_nvlibs_line(&gs_nvset_cuda, nv_manifest, 1, nv_capture, line, sizeof(line)) == 1, "/lib/x86_64-linux-gnu is the library directory: %s", line);

	/* Again, with nothing handed over: nothing is written and ldconfig is not run. */
	CHECK(run_host(cu_apply, &out) == 0 && !contains(out, "R ") && !contains(out, "installed") && !contains(out, "warning"),
	      "a rerun changes nothing: %s", out);
	free(out);
	/* Again, with the same files handed over: every file is as it was. */
	cu_stage_make("580.159.03");
	CHECK(run_host(cu_apply, &out) == 0 && contains(out, "unchanged ") && !contains(out, "R ldconfig") && !contains(out, "linked ") &&
	      !contains(out, "set aside") && !gs_exists(nv_stage), "the same files again: %s", out);
	free(out);

	/*
	 * The 32-bit library directory, picked as NVIDIA's installer picks it. A failure it catches: a directory the loader does not
	 * use taken over one it uses, or the 64-bit /usr/lib taken for 32-bit files.
	 */
	gs_mkdir_p(gs_nvgl.lib32[1], 0755);
	cu_stage_make("580.159.03");
	CHECK(run_host(cu_apply, &out) == 0 && nv_link_is(gs_nvgl.lib32[1], "libcuda.so.1", "libcuda.so.580.159.03") &&
	      nv_text_is(strcat(strcpy(p, gs_nvgl.lib32[1]), "/libcuda.so.580.159.03"), "32-bit libcuda\n") && contains(out, "R ldconfig\n") &&
	      !contains(out, "32-bit files are not installed"), "only /usr/lib32 exists: the 32-bit files go there: %s", out);
	free(out);
	gs_mkdir_p(gs_nvgl.lib32[0], 0755);
	snprintf(nv_loader, sizeof(nv_loader), "\tlibcuda.so.1 (libc6,x86-64) => %s/libcuda.so.1\n\tlibc.so.6 (libc6) => %s/libc.so.6\n", L, gs_nvgl.lib32[1]);
	cu_stage_make("580.159.03");
	CHECK(run_host(cu_apply, &out) == 0 && nv_has(gs_nvgl.lib32[1], "libcuda.so.1") && !nv_has(gs_nvgl.lib32[0], "libcuda.so.1"),
	      "i386-linux-gnu exists, the loader lists /usr/lib32: /usr/lib32 stays: %s", out);
	free(out);
	snprintf(nv_loader, sizeof(nv_loader), "\tlibcuda.so.1 (libc6,x86-64) => %s/libcuda.so.1\n\tlibc.so.6 (libc6) => %s/libc.so.6\n", L, gs_nvgl.lib32[0]);
	cu_stage_make("580.159.03");
	CHECK(run_host(cu_apply, &out) == 0 && nv_link_is(gs_nvgl.lib32[0], "libcuda.so.1", "libcuda.so.580.159.03") && !nv_has(gs_nvgl.lib32[1], "libcuda.so.1") &&
	      !nv_has(gs_nvgl.lib32[1], "libcuda.so.580.159.03"), "the loader lists i386-linux-gnu: the 32-bit files move there: %s", out);
	free(out);

	/* The loader finds another libcuda first: said, and that file is left alone. A 32-bit entry before it does not count. */
	snprintf(nv_loader, sizeof(nv_loader), "\tlibcuda.so.1 (libc6,x86-64) => /opt/other/libcuda.so.1\n\tlibcuda.so.1 (libc6,x86-64) => %s/libcuda.so.1\n", L);
	CHECK(run_host(cu_apply, &out) == 0 && contains(out, "warning: programs on this host load another CUDA library first: /opt/other/libcuda.so.1"),
	      "another libcuda comes first: %s", out);
	free(out);
	CHECK(gs_nvlibs_line(&gs_nvset_cuda, nv_manifest, 1, nv_capture, line, sizeof(line)) == -1 && contains(line, "but programs load another one first: "),
	      "doctor says so: %s", line);
	snprintf(nv_loader, sizeof(nv_loader), "\tlibcuda.so.1 (libc6) => /usr/lib32/libcuda.so.1\n\tlibcuda.so.1 (libc6,x86-64) => %s/libcuda.so.1\n", L);
	CHECK(gs_nvlibs_line(&gs_nvset_cuda, nv_manifest, 1, nv_capture, line, sizeof(line)) == 1, "a 32-bit libcuda does not count: %s", line);

	/* A second package of another version: its files replace the installed ones. */
	snprintf(nv_loader, sizeof(nv_loader), "\tlibcuda.so.1 (libc6,x86-64) => %s/libcuda.so.1\n\tlibc.so.6 (libc6) => %s/libc.so.6\n", L, gs_nvgl.lib32[0]);
	cu_stage_make("580.159.05");
	CHECK(run_host(cu_apply, &out) == 0 && nv_has(L, "libcuda.so.580.159.05") && !nv_has(L, "libcuda.so.580.159.03") &&
	      !nv_has(L, "libnvidia-nvvm.so.580.159.03") && !nv_has(gs_nvgl.lib32[0], "libcuda.so.580.159.03") && nv_link_is(L, "libcuda.so.1", "libcuda.so.580.159.05") &&
	      nv_link_is(L, "libnvcuvid.so.1", "libnvcuvid.so.580.159.05") &&
	      contains(out, "libcuda.so.580.159.03: it belongs to another version of NVIDIA's CUDA libraries") && contains(out, "R ldconfig\n") &&
	      !contains(out, "set aside"), "another version replaces the installed one: %s", out);
	free(out);

	/* A library that was changed since install: incomplete, and said. */
	gs_pathf(p, sizeof(p), "%s/libnvidia-nvvm.so.580.159.05", L);
	writef(p, "changed\n");
	CHECK(gs_nvlibs_line(&gs_nvset_cuda, nv_manifest, 1, NULL, line, sizeof(line)) == -1 && contains(line, "incomplete: ") && contains(line, p),
	      "a changed library: %s", line);
	CHECK(run_host(cu_apply, &out) == 0 && contains(out, "warning: NVIDIA's CUDA libraries are incomplete: ") && contains(out, p),
	      "install says so too: %s", out);
	free(out);

	/* Host CUDA off: what this package installed goes, what was changed stays, and what was set aside comes back. */
	nv_want = 0;
	CHECK(gs_nvlibs_line(&gs_nvset_cuda, nv_manifest, 0, NULL, line, sizeof(line)) == 2 && contains(line, "although host_cuda=off"), "off, still installed: %s", line);
	snprintf(q, sizeof(q), "R dpkg-divert --package geforce-sriov --rename --remove %s\n", icd);
	CHECK(run_host(cu_apply, &out) == 0 && !nv_has(L, "libcuda.so.580.159.05") && !nv_has(L, "libcuda.so") && !nv_has(L, "libnvcuvid.so.1") &&
	      !nv_has(gs_nvgl.bin, "nvidia-persistenced") && !nv_has(gs_nvgl.share_nvidia, "nvoptix.bin") && !nv_has(gs_nvgl.lib32[0], "libcuda.so.1") &&
	      gs_exists(p) && contains(out, ": host CUDA is off\n") && contains(out, "(changed since install)") && contains(out, "R ldconfig\n"),
	      "host CUDA off removes them: %s", out);
	CHECK(contains(out, q) && nv_text_is(icd, "the distribution's nvidia.icd\n") && nv_text_is(other, "another libcuda\n") &&
	      nv_text_is(debugdump, "host package's\n") && !gs_exists(gs_nvgl.backup) && !gs_exists(gs_nvgl.divert),
	      "and puts back what it set aside, with the diversion: %s", out);
	free(out);
	unlink(p);
	CHECK(run_host(cu_apply, &out) == 0 && !contains(out, "R ldconfig") && !contains(out, "removed"), "off again: nothing: %s", out);
	free(out);

	unlink(icd);
	nv_owned[0][0] = '\0';

	/* Uninstall removes exactly what was installed and puts back what was set aside: a link that the user changed stays. */
	nv_want = 0;
	CHECK(run_host(cu_apply, &out) == 0 && nv_text_is(other, "another libcuda\n") && !nv_has(L, "libcuda.so.580.159.03"), "off: %s", out);
	free(out);
	nv_want = 1;
	cu_stage_make("580.159.03");
	CHECK(run_host(cu_apply, &out) == 0 && contains(out, "set aside "), "installed again over a file of no package: %s", out);
	free(out);
	gs_pathf(p, sizeof(p), "%s/libnvidia-encode.so.1", L);
	unlink(p);
	CHECK(symlink("somewhere-else", p) == 0, "a link that the user changed");
	CHECK(run_host(nv_uninstall, &out) == GS_EXIT_OK && !nv_has(L, "libcuda.so.580.159.03") && !nv_has(gs_nvgl.bin, "nvidia-persistenced") &&
	      nv_text_is(other, "another libcuda\n") && gs_exists(p) && contains(out, "libnvidia-encode.so.1 (changed since install)") &&
	      contains(out, "put back ") && !gs_exists(gs_nvgl.backup), "uninstall: %s", out);
	free(out);
	text = slurp(nv_manifest);
	CHECK(text && contains(text, "/libnvidia-encode.so.1\n") && !contains(text, "libcuda.so.580.159.03 /") && !contains(text, "\nb "),
	      "the manifest keeps the link that stayed: %s", text ? text : "(none)");
	free(text);
	unlink(p);
	unlink(other);

	/*
	 * A host installed from a package whose list had no codec libraries kept its set, because install asks the driver step to stage
	 * only a set that is not complete (install.c: gs_nvlibs_state() != 1), and the anchor alone counted as complete. The set is
	 * complete only with every library of GS_CUDA_LIBS: the older set is incomplete (so install stages again), and the same version
	 * staged with the whole list adds them and keeps the rest.
	 */
	writef(nv_manifest, "%s", "");
	cu_stage_names("580.159.03", "libcuda libnvidia-ptxjitcompiler libnvidia-nvvm libnvidia-nvvm70 libnvidia-gpucomp libcudadebugger");
	CHECK(run_host(cu_apply, &out) == 0 && nv_has(L, "libcuda.so.580.159.03") && !nv_has(L, "libnvcuvid.so.1"), "the set of an earlier list: %s", out);
	free(out);
	CHECK(gs_nvlibs_state(&gs_nvset_cuda, nv_manifest, dir, sizeof(dir), version, sizeof(version), bad, sizeof(bad)) == -1 &&
	      contains(bad, "/libnvcuvid.so.580.159.03"), "a set without a library of the list is incomplete, so install stages it again: %s", bad);
	cu_stage_make("580.159.03");
	CHECK(run_host(cu_apply, &out) == 0 && nv_link_is(L, "libnvcuvid.so.1", "libnvcuvid.so.580.159.03") && contains(out, "unchanged ") &&
	      !contains(out, "warning"), "the same version with the whole list adds the codec libraries and keeps the rest: %s", out);
	free(out);
	CHECK(gs_nvlibs_state(&gs_nvset_cuda, nv_manifest, dir, sizeof(dir), version, sizeof(version), bad, sizeof(bad)) == 1,
	      "then the set is complete: %s", bad);
	CHECK(run_host(nv_uninstall, &out) == GS_EXIT_OK && !nv_has(L, "libnvidia-encode.so.1"), "uninstall: %s", out);
	free(out);
	gs_nvgl = saved;
}

/* ---- host desktop ---- */

static int dt_apply(void)
{
	const struct gs_nvdest d = { nv_stage, nv_accept };

	return gs_nvlibs_apply(&gs_nvset_desktop, nv_manifest, &d, nv_want, &nv_io);
}
static int dt_cuda(void)
{
	const struct gs_nvdest d = { nv_stage, NULL };

	return gs_nvlibs_apply(&gs_nvset_cuda, nv_manifest, &d, nv_want, &nv_io);
}
/* What the driver step leaves for the desktop set: libraries, X modules, small files, programs, the GBM backend link, one index. */
static void dt_stage_make(const char *v)
{
	/* Library, and the link the loader asks for (NULL: the file name is its own soname). */
	static const char *const libs[][2] = {
		{ "libEGL_nvidia", "libEGL_nvidia.so.0" }, { "libGLX_nvidia", "libGLX_nvidia.so.0" }, { "libnvidia-glcore", NULL },
		{ "libnvidia-allocator", "libnvidia-allocator.so.1" }, { "libnvidia-gpucomp", NULL },
	};
	char name[128], so[96];

	nv_begin(v);
	for (unsigned int i = 0; i < sizeof(libs) / sizeof(libs[0]); i++) {
		snprintf(name, sizeof(name), "%s.so.%s", libs[i][0], v);
		nv_file("lib", name, "0755", name, name);
		if (libs[i][1])
			nv_link("lib", libs[i][1], name);
	}
	nv_file("lib", "libnvidia-egl-gbm.so.1.1.3", "0755", "libnvidia-egl-gbm.so.1.1.3", "egl gbm\n");
	nv_link("lib", "libnvidia-egl-gbm.so.1", "libnvidia-egl-gbm.so.1.1.3");
	/* The libraries of the list; NVIDIA's VDPAU driver goes to its vdpau/ folder, with a link beside the others. */
	for (const char *n = GS_DESKTOP_EXTRA_LIBS; *n; n += strspn(n, " ")) {
		size_t nl = strcspn(n, " ");
		int vdpau = strncmp(n, "libvdpau_", 9) == 0;

		snprintf(name, sizeof(name), "%.*s.so.%s", (int)nl, n, v);
		snprintf(so, sizeof(so), "%.*s.so.1", (int)nl, n);
		nv_file(vdpau ? "lib/vdpau" : "lib", name, "0755", name, name);
		nv_link(vdpau ? "lib/vdpau" : "lib", so, name);
		n += nl;
	}
	snprintf(so, sizeof(so), "vdpau/libvdpau_nvidia.so.%s", v);
	nv_link("lib", "libvdpau_nvidia.so", so);
	snprintf(name, sizeof(name), "libGLX_nvidia.so.%s", v);
	snprintf(so, sizeof(so), "32/libGLX_nvidia.so.%s", v);
	nv_file("lib32", so, "0755", name, "32-bit GLX\n");
	nv_link("lib32", "libGLX_nvidia.so.0", name);
	nv_file("xorg/drivers", "nvidia_drv.so", "0755", "nvidia_drv.so", "x driver\n");
	snprintf(name, sizeof(name), "libglxserver_nvidia.so.%s", v);
	nv_file("xorg/extensions", name, "0755", name, "glx module\n");
	nv_link("xorg/extensions", "libglxserver_nvidia.so", name);
	nv_file("egl_vendor", "10_nvidia.json", "0644", "10_nvidia.json", "{ \"library_path\" : \"libEGL_nvidia.so.0\" }\n");
	nv_file("egl_platform", "15_nvidia_gbm.json", "0644", "15_nvidia_gbm.json", "gbm platform\n");
	nv_file("egl_platform", "10_nvidia_wayland.json", "0644", "10_nvidia_wayland.json", "wayland platform\n");
	nv_file("vulkan_icd", "nvidia_icd.json", "0644", "nvidia_icd.json", "{ \"library_path\": \"libGLX_nvidia.so.0\" }\n");
	nv_file("vulkan_layer", "nvidia_layers.json", "0644", "nvidia_layers.json", "layers\n");
	snprintf(name, sizeof(name), "nvidia-application-profiles-%s-rc", v);
	nv_file("share_nvidia", name, "0444", name, "profiles\n");
	nv_file("xconf", "nvidia-drm-outputclass.conf", "0444", "nvidia-drm-outputclass.conf",
		nv_xconf_text ? nv_xconf_text : "# NVIDIA's own words.\n\nSection \"OutputClass\"\n    Identifier     \"nvidia\"\n"
						"    MatchDriver    \"nvidia-drm\"\n    Driver         \"nvidia\"\nEndSection\n");
	nv_file("bin", "nvidia-settings", "0755", "nvidia-settings", "#!/bin/sh\nsettings\n");
	nv_file("man/man1", "nvidia-settings.1.gz", "0444", "nvidia-settings.1.gz", "manual\n");
	nv_file("applications", "nvidia-settings.desktop", "0444", "nvidia-settings.desktop", "[Desktop Entry]\nExec=/usr/bin/nvidia-settings\n");
	nv_file("icons/128x128/apps", "nvidia-settings.png", "0444", "nvidia-settings.png", "png\n");
	nv_link("lib/gbm", "nvidia-drm_gbm.so", "../libnvidia-allocator.so.1");
	nv_end();
}

static void test_host_desktop(void)
{
	static const char v[] = "580.159.03";
	const struct gs_nvgl_paths saved = gs_nvgl;
	char p[GS_PATH_MAX], q[GS_PATH_MAX], line[2 * GS_PATH_MAX], dir[GS_PATH_MAX], version[32], bad[GS_PATH_MAX];
	char *before = calloc(1, 1 << 17), *after = calloc(1, 1 << 17), *out, *text;
	char xconf[GS_PATH_MAX], wayland[GS_PATH_MAX], vendor[GS_PATH_MAX], gbm[GS_PATH_MAX];
	const char *L;

	nv_tree("desktop");
	L = gs_nvgl.lib[0];
	gs_pathf(nv_stage, sizeof(nv_stage), "%s/host-desktop", nv_state_dir);
	gs_pathf(xconf, sizeof(xconf), "%s/nvidia-drm-outputclass.conf", gs_nvgl.xconf);
	gs_pathf(wayland, sizeof(wayland), "%s/10_nvidia_wayland.json", gs_nvgl.egl_platform);
	gs_pathf(vendor, sizeof(vendor), "%s/10_nvidia.json", gs_nvgl.egl_vendor);
	gs_pathf(gbm, sizeof(gbm), "%s/gbm/nvidia-drm_gbm.so", L);
	/*
	 * A Debian host: Mesa's libglvnd, libgbm with its backend directory, Mesa's EGL vendor file, the X server's configuration and
	 * module directories, and NVIDIA's Wayland platform file from the distribution's libnvidia-egl-wayland1.
	 */
	gs_pathf(p, sizeof(p), "%s/libEGL.so.1", L);
	writef(p, "libglvnd's libEGL\n");
	gs_pathf(p, sizeof(p), "%s/gbm/dri_gbm.so", L);
	writef(p, "mesa's gbm backend\n");
	gs_pathf(p, sizeof(p), "%s/50_mesa.json", gs_nvgl.egl_vendor);
	writef(p, "mesa\n");
	gs_pathf(p, sizeof(p), "%s/10-quirks.conf", gs_nvgl.xconf);
	writef(p, "quirks\n");
	gs_pathf(p, sizeof(p), "%s/drivers/modesetting_drv.so", gs_nvgl.xorg);
	writef(p, "modesetting\n");
	writef(wayland, "libnvidia-egl-wayland1's\n");
	gs_copy(nv_owned[0], sizeof(nv_owned[0]), wayland);
	gs_copy(nv_owner[0], sizeof(nv_owner[0]), "libnvidia-egl-wayland1:amd64");
	snprintf(nv_loader, sizeof(nv_loader), "\tlibgbm.so.1 (libc6,x86-64) => %s/libgbm.so.1\n", L);
	/* And an EGL vendor file of no package (another NVIDIA install by hand) in NVIDIA's place: install sets it aside. */
	writef(vendor, "an earlier install by hand\n");
	nv_dump(nv_root, nv_state_dir, before, 1 << 17);

	/* Host desktop is on and nothing was handed over: one warning, nothing installed. */
	nv_want = GS_NVLIBS_ON;
	CHECK(run_host(dt_apply, &out) == 0 && !nv_has(L, "libEGL_nvidia.so.0") &&
	      contains(out, "warning: host_desktop=on, but NVIDIA's graphics libraries are not installed, so the desktop\nis drawn by the CPU.") &&
	      contains(out, "Run `sudo ./geforce-sriov setup --host-desktop=on --vgpu-bundle PATH` in the source folder with that download."),
	      "nothing staged, nothing installed: %s", out);
	free(out);
	CHECK(gs_nvlibs_line(&gs_nvset_desktop, nv_manifest, 1, NULL, line, sizeof(line)) == -1 && contains(line, "the desktop is drawn by the CPU"),
	      "status says so: %s", line);
	CHECK(gs_nvlibs_line(&gs_nvset_desktop, nv_manifest, 0, NULL, line, sizeof(line)) == 0 && !line[0], "and nothing when it is off");

	/* An index that does not fit its files is not installed from. */
	nv_want = GS_NVLIBS_ON;
	dt_stage_make(v);
	gs_pathf(p, sizeof(p), "%s/nvidia_drv.so", nv_stage);
	writef(p, "not the file the index names\n");
	CHECK(run_host(dt_apply, &out) == 0 && !nv_has(L, "libEGL_nvidia.so.0") &&
	      contains(out, "does not hold what the driver step recorded there; NVIDIA's graphics libraries\nare not installed from it."),
	      "a staging directory that was changed: %s", out);
	free(out);

	/* Install: libraries, X modules, programs and small files, ldconfig, the output-class file, then NVIDIA's EGL. */
	dt_stage_make(v);
	CHECK(run_host(dt_apply, &out) == 0 && !contains(out, "warning"), "installs: %s", out);
	CHECK(nv_has(L, "libEGL_nvidia.so.580.159.03") && nv_has(L, "libGLX_nvidia.so.580.159.03") && nv_has(L, "libnvidia-glcore.so.580.159.03") &&
	      nv_has(L, "libnvidia-egl-gbm.so.1.1.3") && nv_link_is(L, "libEGL_nvidia.so.0", "libEGL_nvidia.so.580.159.03") &&
	      nv_link_is(L, "libnvidia-allocator.so.1", "libnvidia-allocator.so.580.159.03") && !nv_has(L, "libnvidia-glcore.so.0"),
	      "the libraries and their links are in the system's library directory: %s", out);
	CHECK(nv_has(gs_nvgl.xorg, "drivers/nvidia_drv.so") && nv_has(gs_nvgl.xorg, "extensions/libglxserver_nvidia.so.580.159.03") &&
	      nv_link_is(gs_nvgl.xorg, "extensions/libglxserver_nvidia.so", "libglxserver_nvidia.so.580.159.03") && gs_exists(xconf),
	      "the X modules in the X server's module directory, the output-class file in its configuration directory");
	CHECK(nv_has(gs_nvgl.egl_vendor, "10_nvidia.json") && nv_has(gs_nvgl.egl_platform, "15_nvidia_gbm.json") && nv_has(gs_nvgl.vulkan_icd, "nvidia_icd.json") &&
	      nv_has(gs_nvgl.vulkan_layer, "nvidia_layers.json") && nv_mode_is(gs_nvgl.share_nvidia, "nvidia-application-profiles-580.159.03-rc", 0444),
	      "the small files where NVIDIA's installer puts them");
	CHECK(nv_link_is(L, "vdpau/libvdpau_nvidia.so.1", "libvdpau_nvidia.so.580.159.03") && !nv_has(L, "libvdpau_nvidia.so.580.159.03") &&
	      nv_link_is(L, "libvdpau_nvidia.so", "vdpau/libvdpau_nvidia.so.580.159.03"), "NVIDIA's VDPAU driver in its vdpau/ folder");
	/* A failure it catches: the GBM backend link aimed anywhere but the allocator beside it, so libgbm finds no NVIDIA backend. */
	CHECK(nv_link_is(L, "gbm/nvidia-drm_gbm.so", "../libnvidia-allocator.so.1"), "the GBM backend link names the allocator");
	/* A failure it catches: nvidia-settings left out, or its menu entry and icon not where the desktop looks for them. */
	CHECK(nv_mode_is(gs_nvgl.bin, "nvidia-settings", 0755) && nv_has(gs_nvgl.man, "man1/nvidia-settings.1.gz") &&
	      nv_has(gs_nvgl.applications, "nvidia-settings.desktop") && nv_has(gs_nvgl.icons, "128x128/apps/nvidia-settings.png"),
	      "nvidia-settings, its manual page, menu entry and icon");
	CHECK(nv_link_is(gs_nvgl.lib32[0], "libGLX_nvidia.so.0", "libGLX_nvidia.so.580.159.03") == 0 && !gs_exists(gs_nvgl.lib32[0]) &&
	      contains(out, "host desktop: the 32-bit files are not installed"), "no 32-bit library directory: no 32-bit files: %s", out);
	/* The output-class file: NVIDIA's own, with ProbeAllGpus=false inside its OutputClass section, and no module path (X's own path has the modules). */
	text = slurp(xconf);
	CHECK(text && strncmp(text, "# NVIDIA's nvidia-drm-outputclass.conf, with one option that geforce-sriov adds.\n# NVIDIA's own words.\n", 100) == 0 &&
	      contains(text, "Section \"OutputClass\"\n    Identifier     \"nvidia\"\n    MatchDriver    \"nvidia-drm\"\n    Driver         \"nvidia\"\n") &&
	      contains(text, "    Option         \"ProbeAllGpus\" \"false\"\nEndSection\n") && !contains(text, "ModulePath") && !contains(text, "Section \"Files\"") &&
	      !contains(text, "BusID") && contains(text, "# geforce-sriov: X probes only the boot display card"), "the output-class file: %s", text ? text : "(none)");
	free(text);
	/* A failure it catches: a file of a Debian package overwritten, or one of no package lost. Both are set aside. */
	gs_pathf(p, sizeof(p), "%s%s", gs_nvgl.divert, wayland);
	gs_pathf(q, sizeof(q), "%s%s", gs_nvgl.backup, vendor);
	CHECK(nv_text_is(p, "libnvidia-egl-wayland1's\n") && nv_text_is(wayland, "wayland platform\n") && nv_text_is(q, "an earlier install by hand\n") &&
	      contains(out, "the file of the package libnvidia-egl-wayland1:amd64 is diverted to"), "the distribution's file is diverted, the other is in the backup: %s", out);
	{
		const char *ld = strstr(out, "R ldconfig\n"), *xc = strstr(out, xconf), *drv = strstr(out, "drivers/nvidia_drv.so");
		const char *js = strstr(out, "installed "), *gl = strstr(out, gbm), *pl = strstr(out, "15_nvidia_gbm.json");

		js = strstr(out, "egl_vendor.d/10_nvidia.json\n");
		/*
		 * The order that keeps the X server alive (X on NVIDIA's EGL without NVIDIA's X driver dies): the X driver, then the
		 * output-class file, and only then, after the loader's cache has the libraries, what makes NVIDIA's EGL reachable.
		 */
		CHECK(drv && xc && js && gl && pl && ld, "every step of the order is in the output: %s", out);
		CHECK(drv < xc && ld < xc, "the X driver and the loader's cache before the output-class file: %s", out);
		CHECK(xc < js && xc < gl && xc < pl, "the output-class file is in before the EGL vendor file, the platform file and the GBM link: %s", out);
		CHECK(contains(out, "host desktop: NVIDIA's graphics libraries and programs 580.159.03 are installed where NVIDIA's installer puts them") &&
		      !gs_exists(nv_stage), "said, and the staging directory is used up: %s", out);
	}
	free(out);
	gs_pathf(p, sizeof(p), "%s/libEGL.so.1", L);
	CHECK(nv_text_is(p, "libglvnd's libEGL\n"), "libglvnd's libEGL is as it was");
	gs_pathf(p, sizeof(p), "%s/50_mesa.json", gs_nvgl.egl_vendor);
	CHECK(nv_text_is(p, "mesa\n"), "Mesa's EGL vendor file is as it was");
	CHECK(gs_nvlibs_state(&gs_nvset_desktop, nv_manifest, dir, sizeof(dir), version, sizeof(version), bad, sizeof(bad)) == 1 &&
	      strcmp(dir, L) == 0 && strcmp(version, v) == 0, "the manifest says what is installed: %s %s %s", dir, version, bad);
	CHECK(gs_nvlibs_state(&gs_nvset_cuda, nv_manifest, dir, sizeof(dir), version, sizeof(version), bad, sizeof(bad)) == 0,
	      "and the CUDA set sees none of it");
	snprintf(nv_loader, sizeof(nv_loader), "\tlibgbm.so.1 (libc6,x86-64) => %s/libgbm.so.1\n\tlibEGL_nvidia.so.0 (libc6,x86-64) => %s/libEGL_nvidia.so.0\n"
		 "\tlibGLX_nvidia.so.0 (libc6,x86-64) => %s/libGLX_nvidia.so.0\n", L, L, L);
	snprintf(q, sizeof(q), "NVIDIA's graphics libraries 580.159.03 are installed in %s", L);
	CHECK(gs_nvlibs_line(&gs_nvset_desktop, nv_manifest, 1, nv_capture, line, sizeof(line)) == 1 && strcmp(line, q) == 0, "status and doctor: %s", line);
	snprintf(nv_loader, sizeof(nv_loader), "\tlibEGL_nvidia.so.0 (libc6,x86-64) => /opt/other/libEGL_nvidia.so.0\n");
	CHECK(gs_nvlibs_line(&gs_nvset_desktop, nv_manifest, 1, nv_capture, line, sizeof(line)) == -1 && contains(line, "but programs load another one first: "),
	      "another libEGL_nvidia first: %s", line);
	snprintf(nv_loader, sizeof(nv_loader), "\tlibgbm.so.1 (libc6,x86-64) => %s/libgbm.so.1\n", L);

	/* Again, with nothing handed over: nothing is written and ldconfig is not run. */
	CHECK(run_host(dt_apply, &out) == 0 && !contains(out, "R ") && !contains(out, "installed") && !contains(out, "warning"), "a rerun changes nothing: %s", out);
	free(out);
	/* Again, with the same files handed over: every file is as it was. */
	dt_stage_make(v);
	CHECK(run_host(dt_apply, &out) == 0 && contains(out, "unchanged ") && !contains(out, "R ldconfig") && !contains(out, "linked ") && !gs_exists(nv_stage),
	      "the same files again: %s", out);
	free(out);

	/*
	 * One library is the CUDA set's too (libnvidia-gpucomp). A failure it catches: the desktop set off taking a file that host CUDA
	 * still uses.
	 */
	cu_stage_names(v, "libcuda libnvidia-gpucomp");
	nv_want = 1;
	CHECK(run_host(dt_cuda, &out) == 0 && contains(out, "unchanged ") && nv_has(L, "libcuda.so.580.159.03"), "host CUDA with the shared library: %s", out);
	free(out);
	text = slurp(nv_manifest);
	snprintf(q, sizeof(q), "s cuda,desktop %s/libnvidia-gpucomp.so.580.159.03\n", L);
	CHECK(text && contains(text, q), "the shared library belongs to both sets: %s", text ? text : "(none)");
	free(text);

	/* A second package of another version: its files replace the installed ones; X's two halves are replaced in place. */
	nv_want = GS_NVLIBS_ON;
	dt_stage_make("580.159.05");
	CHECK(run_host(dt_apply, &out) == 0 && nv_has(L, "libEGL_nvidia.so.580.159.05") && !nv_has(L, "libEGL_nvidia.so.580.159.03") &&
	      !nv_has(gs_nvgl.xorg, "extensions/libglxserver_nvidia.so.580.159.03") && !nv_has(gs_nvgl.share_nvidia, "nvidia-application-profiles-580.159.03-rc") &&
	      nv_has(gs_nvgl.share_nvidia, "nvidia-application-profiles-580.159.05-rc") && nv_link_is(L, "libEGL_nvidia.so.0", "libEGL_nvidia.so.580.159.05") &&
	      nv_has(L, "libnvidia-gpucomp.so.580.159.03") && contains(out, "libEGL_nvidia.so.580.159.03: it belongs to another version of NVIDIA's graphics libraries") &&
	      contains(out, "R ldconfig\n"), "another version replaces the installed one, and leaves host CUDA's library: %s", out);
	{
		char rm_xc[GS_PATH_MAX + 16], rm_drv[GS_PATH_MAX + 16];
		const char *xc = strstr(out, xconf), *js = strstr(out, "egl_vendor.d/10_nvidia.json\n");

		snprintf(rm_xc, sizeof(rm_xc), "removed %s", xconf);
		snprintf(rm_drv, sizeof(rm_drv), "removed %s/drivers/nvidia_drv.so", gs_nvgl.xorg);
		CHECK(!contains(out, rm_xc) && !contains(out, rm_drv), "an upgrade never removes the output-class file or the X driver: %s", out);
		CHECK(xc && js && xc < js, "an upgrade writes the EGL vendor file after the output-class file: %s", out);
	}
	free(out);

	/* A library that was changed since install: incomplete, and said; with the set off it is kept and named, the rest goes. */
	gs_pathf(p, sizeof(p), "%s/libnvidia-glcore.so.580.159.05", L);
	writef(p, "changed\n");
	CHECK(gs_nvlibs_line(&gs_nvset_desktop, nv_manifest, 1, NULL, line, sizeof(line)) == -1 && contains(line, "incomplete: ") && contains(line, p), "a changed library: %s", line);
	nv_want = 0;
	CHECK(gs_nvlibs_line(&gs_nvset_desktop, nv_manifest, 0, NULL, line, sizeof(line)) == 2 && contains(line, "although host_desktop=off"), "off, still installed: %s", line);
	CHECK(run_host(dt_apply, &out) == 0 && !nv_has(L, "libEGL_nvidia.so.0") && !nv_has(gs_nvgl.xorg, "drivers/nvidia_drv.so") && !gs_exists(xconf) &&
	      !gs_exists(gbm) && !nv_has(gs_nvgl.bin, "nvidia-settings") && gs_exists(p) && nv_has(L, "libnvidia-gpucomp.so.580.159.03") &&
	      contains(out, "(changed since install)") && contains(out, ": host desktop is off\n") && contains(out, "R ldconfig\n"),
	      "off removes what is unchanged, keeps what was changed and host CUDA's library: %s", out);
	CHECK(nv_text_is(wayland, "libnvidia-egl-wayland1's\n") && nv_text_is(vendor, "an earlier install by hand\n") && contains(out, "put back "),
	      "and puts back what it set aside: %s", out);
	{
		const char *xc = strstr(out, "outputclass.conf: host desktop is off"), *js = strstr(out, "15_nvidia_gbm.json: host desktop is off");
		const char *gl = strstr(out, "nvidia-drm_gbm.so: host desktop is off"), *lib = strstr(out, "libEGL_nvidia.so.580.159.05: host desktop is off");
		const char *drv = strstr(out, "drivers/nvidia_drv.so: host desktop is off");

		CHECK(xc && js && gl && lib && drv, "every removal is said: %s", out);
		CHECK(js < xc && gl < xc && lib < xc && drv < xc && js < drv && gl < drv,
		      "NVIDIA's EGL files and the GBM link go first, the output-class file last: %s", out);
	}
	free(out);
	unlink(p);
	nv_want = 0;
	CHECK(run_host(dt_cuda, &out) == 0 && !nv_has(L, "libnvidia-gpucomp.so.580.159.03"), "host CUDA off takes the shared library: %s", out);
	free(out);

	/* M2: an install that fails half-way is taken back completely, and nothing reports a partial set as installed. */
	CHECK(gs_mkdir_p(xconf, 0755) == 0, "the output-class file cannot be written: a directory is in its place");
	nv_want = GS_NVLIBS_ON;
	dt_stage_make(v);
	CHECK(run_host(dt_apply, &out) == 0 && contains(out, "warning: NVIDIA's graphics libraries could not be installed: ") &&
	      contains(out, "What this run wrote was taken\nout again, and what it set aside was put back") && !contains(out, "host_desktop=on, but") &&
	      !nv_has(L, "libEGL_nvidia.so.580.159.03") && !nv_has(gs_nvgl.xorg, "drivers/nvidia_drv.so") && nv_text_is(wayland, "libnvidia-egl-wayland1's\n") &&
	      nv_text_is(vendor, "an earlier install by hand\n") && gs_exists(nv_stage), "a failed install is rolled back, the stage stays for the next run: %s", out);
	free(out);
	CHECK(gs_nvlibs_state(&gs_nvset_desktop, nv_manifest, dir, sizeof(dir), version, sizeof(version), bad, sizeof(bad)) == 0 &&
	      gs_nvlibs_line(&gs_nvset_desktop, nv_manifest, 1, NULL, line, sizeof(line)) == -1 && contains(line, "not installed"),
	      "status and doctor say it is not installed: %s", line);
	rmdir(xconf);
	after[0] = '\0';
	nv_dump(nv_root, nv_state_dir, after, 1 << 17);
	CHECK(strcmp(before, after) == 0, "the host is as before the failed install:\n%s\n--- against ---\n%s", before, after);
	CHECK(run_host(dt_apply, &out) == 0 && !contains(out, "warning") && nv_has(L, "libEGL_nvidia.so.0"), "the same command installs once the cause is gone: %s", out);
	free(out);
	/* A manifest that lists the libraries but not the output-class file, the EGL vendor file or VDPAU is not a complete set. */
	text = slurp(nv_manifest);
	CHECK(text != NULL, "the manifest of the complete set");
	{
		static const char *const parts[] = { "/nvidia-drm-outputclass.conf", "egl_vendor.d/10_nvidia.json", "libvdpau_nvidia.so.580.159.03" };

		for (unsigned int k = 0; k < 3 && text; k++) {
			FILE *f = fopen(nv_manifest, "w");
			char *copy = strdup(text), *l, *save = NULL;

			for (l = strtok_r(copy, "\n", &save); f && l; l = strtok_r(NULL, "\n", &save))
				if (!strstr(l, parts[k]) || l[0] == 'b' || l[0] == 'v')
					fprintf(f, "%s\n", l);
			if (f)
				fclose(f);
			free(copy);
			CHECK(gs_nvlibs_state(&gs_nvset_desktop, nv_manifest, dir, sizeof(dir), version, sizeof(version), bad, sizeof(bad)) == -1 && contains(bad, parts[k] + 1),
			      "a manifest without %s is not a complete set: %s", parts[k], bad);
		}
		if (text)
			writef(nv_manifest, "%s", text);
	}
	free(text);
	nv_want = 0;
	CHECK(run_host(dt_apply, &out) == 0 && !nv_has(L, "libEGL_nvidia.so.0"), "off again: %s", out);
	free(out);

	/* M2, late: the failure comes after the EGL vendor file is in place (the platform directory's parent is a file). The rollback takes
	 * NVIDIA's EGL file out before the output-class file. */
	gs_pathf(p, sizeof(p), "%s/usr/share/egl", nv_root);
	gs_pathf(q, sizeof(q), "%s/usr/share/egl.moved", nv_root);
	CHECK(rename(p, q) == 0, "the distribution's EGL directory out of the way");
	writef(p, "not a directory\n");
	nv_want = GS_NVLIBS_ON;
	dt_stage_make(v);
	CHECK(run_host(dt_apply, &out) == 0 && contains(out, "warning: NVIDIA's graphics libraries could not be installed: "), "a late failure: %s", out);
	{
		const char *js = strstr(out, "egl_vendor.d/10_nvidia.json: the install of NVIDIA's graphics libraries failed");
		const char *xc = strstr(out, "outputclass.conf: the install of NVIDIA's graphics libraries failed");

		CHECK(js && xc && js < xc, "the rollback removes the EGL vendor file before the output-class file: %s", out);
	}
	free(out);
	CHECK(gs_nvlibs_state(&gs_nvset_desktop, nv_manifest, dir, sizeof(dir), version, sizeof(version), bad, sizeof(bad)) == 0 &&
	      !nv_has(L, "libEGL_nvidia.so.0") && !gs_exists(xconf), "and the set is not installed");
	unlink(p);
	CHECK(rename(q, p) == 0, "the distribution's EGL directory back");

	/* S2: NVIDIA's output-class file that cannot be used is found before the first write. A keyword with blanks and a CR line end is usable. */
	nv_xconf_text = "Section \"OutputClass\"\n    Identifier \"nvidia\"\n";
	dt_stage_make(v);
	CHECK(run_host(dt_apply, &out) == 0 && contains(out, "has no `EndSection` line") && contains(out, "Nothing was written.") && !contains(out, "installed ") &&
	      !contains(out, "R ldconfig") && !nv_has(L, "libEGL_nvidia.so.0") && gs_exists(nv_stage),
	      "an unusable output-class file refuses the set before anything is written: %s", out);
	free(out);
	nv_xconf_text = "Section \"OutputClass\"\r\n    Identifier \"nvidia\"\r\n   EndSection \r\n";
	dt_stage_make(v);
	CHECK(run_host(dt_apply, &out) == 0 && !contains(out, "warning") && gs_exists(xconf), "an indented keyword with a CR is usable: %s", out);
	free(out);
	text = slurp(xconf);
	CHECK(text && contains(text, "    Option         \"ProbeAllGpus\" \"false\"\n   EndSection"), "the option is put before that keyword: %s", text ? text : "(none)");
	free(text);
	nv_xconf_text = NULL;
	nv_want = 0;
	CHECK(run_host(dt_apply, &out) == 0 && !nv_has(L, "libEGL_nvidia.so.0"), "off again: %s", out);
	free(out);

	/* S3: a stage of another version than the build accepts is refused with one line, and kept. */
	nv_want = GS_NVLIBS_ON;
	nv_accept = "580.159.05";
	dt_stage_make(v);
	CHECK(run_host(dt_apply, &out) == 0 && contains(out, "the staged ones are version 580.159.03 and the installed\nnvidia.ko accepts version 580.159.05.") &&
	      !nv_has(L, "libEGL_nvidia.so.0") && gs_exists(nv_stage), "another version than the build accepts: %s", out);
	free(out);
	nv_accept = "580.159.03";
	CHECK(run_host(dt_apply, &out) == 0 && !contains(out, "warning") && nv_has(L, "libEGL_nvidia.so.0"), "the version the build accepts installs: %s", out);
	free(out);
	nv_accept = NULL;

	/* Off, then on again with nothing owned by a package: the uninstall below runs dpkg-divert for real, so what this install sets
	 * aside is moved to the backup, not diverted. */
	nv_want = 0;
	CHECK(run_host(dt_apply, &out) == 0, "off: %s", out);
	free(out);
	nv_owned[0][0] = '\0';
	nv_want = GS_NVLIBS_ON;
	dt_stage_make(v);
	CHECK(run_host(dt_apply, &out) == 0 && nv_has(L, "libEGL_nvidia.so.0") && gs_exists(xconf), "on again: %s", out);
	free(out);

	/* Uninstall removes exactly what was installed and puts back what was set aside: a link that the user changed stays; the output-class file last. */
	gs_pathf(p, sizeof(p), "%s/libnvidia-egl-gbm.so.1", L);
	unlink(p);
	CHECK(symlink("somewhere-else", p) == 0, "a link that the user changed");
	CHECK(run_host(nv_uninstall, &out) == GS_EXIT_OK && !nv_has(L, "libEGL_nvidia.so.0") && !nv_has(gs_nvgl.xorg, "drivers/nvidia_drv.so") &&
	      !gs_exists(xconf) && !gs_exists(gbm) && gs_exists(p) && contains(out, "libnvidia-egl-gbm.so.1 (changed since install)"), "uninstall: %s", out);
	{
		const char *xc = strstr(out, "nvidia-drm-outputclass.conf\n"), *js = strstr(out, "egl_vendor.d/10_nvidia.json\n");
		const char *gl = strstr(out, "nvidia-drm_gbm.so\n"), *lib = strstr(out, "libEGL_nvidia.so.580.159.03\n");

		CHECK(xc && js && gl && lib && js < xc && gl < xc && lib < xc, "the output-class file is removed last: %s", out);
	}
	free(out);
	text = slurp(nv_manifest);
	CHECK(text && contains(text, "/libnvidia-egl-gbm.so.1\n") && !contains(text, "libEGL_nvidia.so.580.159.03 /"), "the manifest keeps the link that stayed: %s",
	      text ? text : "(none)");
	free(text);
	unlink(p);

	/* A clean cycle puts everything back exactly as it was: the same files, links and directories. */
	{
		const char *rm_all[] = { "rm", "-rf", "--", nv_state_dir, NULL };

		gs_run(rm_all);
	}
	gs_pathf(p, sizeof(p), "%s/etc", nv_root);
	{
		const char *rm_etc[] = { "rm", "-rf", "--", p, NULL };

		gs_run(rm_etc);
	}
	gs_pathf(p, sizeof(p), "%s/usr/local", nv_root);
	{
		const char *rm_local[] = { "rm", "-rf", "--", p, NULL };

		gs_run(rm_local);
	}
	after[0] = '\0';
	nv_dump(nv_root, nv_state_dir, after, 1 << 17);
	CHECK(strcmp(before, after) == 0, "the earlier runs left nothing behind:\n%s\n--- against ---\n%s", before, after);
	gs_mkdir_p(nv_state_dir, 0755);
	gs_copy(nv_owned[0], sizeof(nv_owned[0]), wayland);
	nv_want = GS_NVLIBS_ON;
	dt_stage_make(v);
	CHECK(run_host(dt_apply, &out) == 0 && nv_has(L, "libEGL_nvidia.so.0"), "installed again: %s", out);
	free(out);
	nv_want = 0;
	CHECK(run_host(dt_apply, &out) == 0, "off: %s", out);
	free(out);
	CHECK(run_host(nv_uninstall, &out) == GS_EXIT_OK, "uninstall: %s", out);
	free(out);
	after[0] = '\0';
	nv_dump(nv_root, nv_state_dir, after, 1 << 17);
	CHECK(strcmp(before, after) == 0, "install, off and uninstall leave the host as it was:\n%s\n--- against ---\n%s", before, after);

	/* The display server, from a fake /proc: NVIDIA's libraries mapped, not mapped, a map that cannot be read, none. */
	{
		char pr[GS_PATH_MAX], who[256];

		gs_pathf(pr, sizeof(pr), "%s/proc", nv_root);
		CHECK(gs_desktop_servers(nv_root, pr, who, sizeof(who)) == -1, "no /proc: no display server");
		gs_pathf(p, sizeof(p), "%s/100/comm", pr);
		writef(p, "Xorg\n");
		gs_pathf(p, sizeof(p), "%s/100/maps", pr);
		CHECK(symlink("maps", p) == 0, "a map that cannot be opened (a link loop)");
		CHECK(gs_desktop_servers(nv_root, pr, who, sizeof(who)) == -2 && contains(who, "the X server (pid 100)"), "unreadable map: cannot be told: %s", who);
		unlink(p);
		writef(p, "7f00 r-xp /usr/lib/xorg/modules/drivers/modesetting_drv.so\n");
		CHECK(gs_desktop_servers(nv_root, pr, who, sizeof(who)) == 0, "readable, without NVIDIA's libraries: software");
		writef(p, "7f00 r-xp /usr/lib/xorg/modules/drivers/nvidia_drv.so\n");
		CHECK(gs_desktop_servers(nv_root, pr, who, sizeof(who)) == 1, "readable, with the X driver: NVIDIA");
		{
			const char *loaded = "the running NVIDIA module (build-id aa) is not the installed one (bb); reboot to load it";

			CHECK(gs_desktop_draw_line(1, who, 1, loaded, line, sizeof(line)) == 1 && contains(line, "draws with NVIDIA's driver") &&
			      contains(line, "used after the next reboot") && !contains(line, "in software"), "stale module, NVIDIA renderer: %s", line);
			CHECK(gs_desktop_draw_line(-1, who, 1, loaded, line, sizeof(line)) == 1 && contains(line, "used after the next reboot") &&
			      !contains(line, "in software"), "stale module, no server: %s", line);
			CHECK(gs_desktop_draw_line(0, who, 1, loaded, line, sizeof(line)) == 3 && contains(line, "draws in software"), "stale module, software renderer: %s", line);
			CHECK(gs_desktop_draw_line(1, who, 0, loaded, line, sizeof(line)) == 0, "current module, NVIDIA renderer: nothing to say");
		}
	}

	gs_nvgl = saved;
	free(before);
	free(after);
}

#pragma GCC diagnostic pop

/* The build sentence names the one command that builds again for this kernel, whatever the features. */
static void test_build_line(void)
{
	struct gs_build b;
	char line[3 * GS_PATH_MAX];

	memset(&b, 0, sizeof(b));
	b.state = GS_BUILD_PRESENT;
	b.record_read = 1;
	gs_copy(b.release, sizeof(b.release), "6.8.0");
	gs_copy(b.record, sizeof(b.record), "/var/lib/geforce-sriov/driver-build");
	b.display = 1;
	b.host_cuda = 1;
	CHECK(gs_build_line(&b, line, sizeof(line)) == 1 &&
	      contains(line, "build it again for this kernel (`sudo geforce-sriov rebuild`)") &&
	      !contains(line, "--companion") && !contains(line, "geforce-sriov-driver"),
	      "a display and host CUDA record needs no option: %s", line);
	b.display = b.host_cuda = 0;
	CHECK(gs_build_line(&b, line, sizeof(line)) == 1 && contains(line, "(`sudo geforce-sriov rebuild`)"),
	      "a plain record: %s", line);
	b.display = b.host_cuda = -1;
	b.state = GS_BUILD_ABSENT;
	CHECK(gs_build_line(&b, line, sizeof(line)) == 1 && contains(line, "(`sudo geforce-sriov rebuild`)"),
	      "an old record without feature lines: %s", line);
}

/*
 * The steps of setup are recorded, not run. An install step is still read by install's own parser, as the installed program
 * reads it: an option setup passes that install refuses fails the step here as it fails on a host.
 */
static int setup_run(const char *const argv[])
{
	char line[1024], p[GS_PATH_MAX];

	joined(argv, line, sizeof(line));
	if (argv[1] && strcmp(argv[1], "install") == 0) {
		struct gs_install_opts parsed;
		int argc = 0, r;

		while (argv[argc])
			argc++;
		if ((r = gs_install_opts_parse(argc, (char **)argv, 2, GS_OPTS_INSTALL, &parsed, NULL)))
			return r;
	}
	gs_pathf(p, sizeof(p), "%s/setup.log", sim.root);
	{
		FILE *f = fopen(p, "a");

		if (!f)
			die(p);
		fprintf(f, "R %s\n", line);
		fclose(f);
	}
	if (strcmp(argv[0], "systemctl") == 0 && argv[1] && strcmp(argv[1], "is-active") == 0 && argv[2] && argv[3] &&
	    strncmp(argv[3], "display-manager", 15) == 0)
		return sim.manager_active ? 0 : 3;
	if (strcmp(argv[1], "install") == 0 && (!argv[2] || strcmp(argv[2], "--dry-run") != 0) && setup_write_config) {
		char text[128];

		/* An installed host that keeps its console on the boot GPU (display=boot-gpu, explicit since D147 made off the default): the display manager holds that GPU. */
		snprintf(text, sizeof(text), "bdfs=0000:03:00.0\ndisplay=boot-gpu\n");
		writef(setup_write_config, "%s", text);
	}
	return 0;
}

static int setup_capture(const char *const argv[], char *out, size_t len)
{
	/* Only systemctl answers (through the simulator's unit states); every other command fails as it did when the host ran nothing. */
	if (strcmp(argv[0], "systemctl") == 0)
		return sim_capture(argv, out, len);
	out[0] = '\0';
	return -1;
}

static const struct gs_build_src *setup_build; /* the driver build the setup under test reads; NULL: none */
static const char *setup_self; /* the binary setup runs its steps through; NULL: the test binary */
static const struct gs_build_src *setup_host_build; /* the build record the setup host names (gs_host_live.build does live): closing() reads the stack from it; NULL: none */

static int (*setup_runner)(const char *const argv[]) = setup_run; /* what the steps of setup run through; a test may wrap it */
static int run_setup(const char *root, const char *answers, const struct gs_install_opts *o, int driver_present,
		     const char *config_path, const char *destdir, char **out)
{
	struct gs_host h;
	struct gs_setup_host s;
	int in[2] = { -1, -1 }, pipefd[2];
	pid_t pid;

	memset(&h, 0, sizeof(h));
	h.sys = root;
	h.proc = root;
	h.state_dir = root;
	h.run_dir = root;
	h.root = root;
	h.run = setup_runner;
	h.capture = setup_capture;
	h.build = setup_host_build;
	memset(&s, 0, sizeof(s));
	s.h = &h;
	s.in = -1;
	s.driver_present = driver_present;
	s.config = config_path;
	s.build = setup_build;
	s.self = setup_self;
	if (answers) {
		if (pipe(in) || write(in[1], answers, strlen(answers)) != (ssize_t)strlen(answers))
			die("pipe");
		close(in[1]);
		s.in = in[0];
	}
	if (pipe(pipefd))
		die("pipe");
	pid = fork();
	if (pid < 0)
		die("fork");
	if (pid == 0) {
		int rc;

		dup2(pipefd[1], 1);
		dup2(pipefd[1], 2);
		close(pipefd[0]);
		if (destdir)
			setenv("DESTDIR", destdir, 1);
		else
			unsetenv("DESTDIR");
		rc = gs_setup(&s, o);
		fflush(stdout);
		fflush(stderr);
		_exit(rc);
	}
	if (answers)
		close(in[0]);
	close(pipefd[1]);
	return collect(pipefd[0], pid, out);
}

/*
 * NVIDIA's vGPU software download as an unpacked folder beside the host driver package driver (NVIDIA-Linux-x86_64-<V>-vgpu-kvm.run):
 * Host_Drivers/ holds a copy of it, Guest_Drivers/ a Linux guest driver of the same version and a Windows guest driver. The fixture's
 * files are not NVIDIA's, so the table's digests are left out while a test runs setup with it. Returns the folder, kept for the rest
 * of the run in the list bundles: a run_setup child that exits reports every allocation nothing points to as a leak.
 */
static struct bundle {
	struct bundle *next;
	char dir[GS_PATH_MAX];
} *bundles;

static const char *bundle_beside(const char *driver)
{
	static struct gs_confirmed_version rows[8];
	const struct gs_confirmed_version *now;
	struct bundle *b = calloc(1, sizeof(*b));
	char *dir = b->dir, ver[32], p[GS_PATH_MAX], *text;
	const char *base = strrchr(driver, '/') + 1;
	size_t n;

	now = gs_confirmed_versions(&n);
	for (size_t i = 0; i < n && i < 8; i++) {
		rows[i] = now[i];
		rows[i].host_sha256 = rows[i].second_grid = rows[i].windows_sha256 = NULL;
	}
	gs_confirmed_versions_set(rows, n < 8 ? n : 8);
	snprintf(ver, sizeof(ver), "%.*s", (int)(strstr(base, "-vgpu-kvm.run") - base - 20), base + 20);
	gs_pathf(dir, sizeof(b->dir), "%.*s/NVIDIA-GRID-Linux-KVM-%s-%s-581.10", (int)(base - 1 - driver), driver, ver, ver);
	gs_pathf(p, sizeof(p), "%s/Host_Drivers", dir);
	gs_mkdir_p(p, 0755);
	gs_pathf(p, sizeof(p), "%s/Guest_Drivers", dir);
	gs_mkdir_p(p, 0755);
	text = slurp(driver);
	gs_pathf(p, sizeof(p), "%s/Host_Drivers/%s", dir, base);
	writef(p, "%s", text ? text : "");
	free(text);
	gs_pathf(p, sizeof(p), "%s/Guest_Drivers/NVIDIA-Linux-x86_64-%s-grid.run", dir, ver);
	writef(p, "#! /bin/sh\nversion_string=%s\n\nexit 0\n", ver);
	gs_pathf(p, sizeof(p), "%s/Guest_Drivers/581.10_grid_win10_win11_server2022_dch_64bit_international.exe", dir);
	writef(p, "windows guest driver\n");
	b->next = bundles;
	bundles = b;
	return dir;
}

/* setup's options for one card; driver: NVIDIA's host driver package, given as the download that holds it (bundle_beside). */
static void setup_opts(struct gs_install_opts *o, const char *driver)
{
	memset(o, 0, sizeof(*o));
	o->ov.ari = o->ov.msix = GS_SW_UNSET;
	o->bundle = driver ? bundle_beside(driver) : NULL;
	o->accept_nvidia_license = 1; /* so the version question, not the license one, comes first */
	o->ndevices = 1;
}

/* The install stamp of this version under root: a host with a config is an installed one only with it. */
static void stamp_installed(const char *root)
{
	char p[GS_PATH_MAX];

	gs_pathf(p, sizeof(p), "%s" GS_STATE_DIR, root);
	gs_mkdir_p(p, 0755);
	gs_pathf(p, sizeof(p), "%s" GS_FORMAT_PATH, root);
	writef(p, "%s\n", GS_VERSION);
}

/* setup on the simulated host with a build record of its own; the steps go to sim.root/setup.log. */
static struct gs_build_src stale_src;
static struct gs_install_opts stale_opts;
static char stale_cfg[GS_PATH_MAX];
static int stale_setup_host(void)
{
	struct gs_host h = sim_host();
	struct gs_setup_host s;

	h.run = setup_run;
	h.build = &stale_src;
	memset(&s, 0, sizeof(s));
	s.h = &h;
	s.in = -1;
	s.driver_present = 1;
	s.config = stale_cfg;
	s.build = &stale_src;
	return gs_setup(&s, &stale_opts);
}

/*
 * A host whose running nvidia module is not the installed build (every rebuild changes the build-id: an uninstall and a setup without
 * a reboot) and whose VFs of this boot are up: a settings change runs activation now, which applies the settings and starts the cap
 * keeper, and says the reboot only loads the new module. When activation would load a module (here nvidia_uvm for host CUDA), setup
 * leaves the GPUs to the next boot as before. Detects: a frame-rate cap change that needs a manual activate on such a host, a module
 * of the new build loaded into the old core.
 */
static void test_setup_stale_module(void)
{
	static const unsigned char note[] = { 4, 0, 0, 0, 8, 0, 0, 0, 3, 0, 0, 0, 'G', 'N', 'U', 0, 0xaa, 0xbb, 0xcc, 0xdd, 1, 2, 3, 4 };
	char root[GS_PATH_MAX], p[GS_PATH_MAX], *out, *steps;

	for (int up = 1; up >= 0; up--) {
		rerun_host(up ? "setup-stale-up" : "setup-stale-load", "0\n", NULL, root, sizeof(root));
		build_for(&stale_src, root, 0);
		gs_pathf(p, sizeof(p), "%s/module/nvidia/notes", root);
		gs_mkdir_p(p, 0755);
		gs_pathf(p, sizeof(p), "%s/module/nvidia/notes/.note.gnu.build-id", root);
		write_bin(p, note, sizeof(note));
		gs_pathf(stale_cfg, sizeof(stale_cfg), "%s/config", root);
		writef(stale_cfg, "bdfs=0000:03:00.0\n%s", up ? "" : "host_cuda=on\n");
		if (!up) {
			gs_pathf(p, sizeof(p), "%s/module/nvidia_uvm", root);
			rm_rf(p);
		}
		stamp_installed(root);
		setup_write_config = NULL;
		memset(&stale_opts, 0, sizeof(stale_opts));
		stale_opts.ov.ari = stale_opts.ov.msix = GS_SW_UNSET;
		stale_opts.ncard = 1;
		gs_addr_parse("0000:03:00.0", &stale_opts.card[0].pf);
		gs_frl_parse("off", &stale_opts.card[0].frl);
		gs_pathf(p, sizeof(p), "%s/setup.log", root);
		unlink(p);
		CHECK(run_host(stale_setup_host, &out) == GS_EXIT_OK, "stale module, %s: setup (exit): %s", up ? "nothing to load" : "nvidia_uvm to load", out);
		steps = slurp(p);
		if (up)
			CHECK(steps && contains(steps, " activate") &&
			      contains(out, "The nvidia module that is running is not the installed build; the next boot loads it.") &&
			      contains(out, "\nNext: reboot,"), "nothing to load: activation applies the settings now and the reboot is for the module: %s %s",
			      out, steps ? steps : "(no log)");
		else
			CHECK(!(steps && contains(steps, " activate")) && contains(out, "so the GPUs were\nnot brought up. They start at the next boot."),
			      "a module to load: no activation, the GPUs start at the next boot: %s %s", out, steps ? steps : "(no log)");
		free(steps);
		free(out);
	}
}

/*
 * setup on a host with a config, run as the installed copy, with nothing to change in the selection: the installed copy's install
 * is refused with no option, so setup builds with rebuild and activates, and never runs install.
 */
static void test_setup_installed_copy(void)
{
	char root[GS_PATH_MAX], cfg[GS_PATH_MAX], inst[GS_PATH_MAX], copy[GS_PATH_MAX], *out, *steps;
	struct gs_install_opts o;

	snprintf(root, sizeof(root), "%s/installed-copy-setup", tmp);
	make_card(root, &topo_default, gpu_ampere, 0, NULL);
	sim_reset(root);
	gs_pathf(cfg, sizeof(cfg), "%s/config", root);
	gs_pathf(setup_log, sizeof(setup_log), "%s/setup.log", root);
	gs_pathf(inst, sizeof(inst), "%s/inst/bin", root);
	gs_mkdir_p(inst, 0755);
	gs_pathf(copy, sizeof(copy), "%s/geforce-sriov-driver", inst);
	writef(copy, "#!/bin/sh\nexit 0\n");
	gs_pathf(copy, sizeof(copy), "%s/geforce-sriov", inst);
	writef(cfg, "bdfs=0000:03:00.0\n");
	stamp_installed(root);
	setup_write_config = NULL;
	memset(&o, 0, sizeof(o));
	o.ov.ari = o.ov.msix = GS_SW_UNSET;
	setup_self = copy;
	unlink(setup_log);
	CHECK(run_setup(root, NULL, &o, 1, cfg, NULL, &out) == GS_EXIT_OK && !contains(out, "refused"), "installed copy, nothing to change: %s", out);
	{
		static const char next[] = "\nNext: stop a VM, then run: sudo geforce-sriov vm attach VM\n";
		size_t n = strlen(out);

		CHECK(n >= sizeof(next) - 1 && strcmp(out + n - (sizeof(next) - 1), next) == 0 &&
		      strstr(out, "please share a compatibility report") < strstr(out, next),
		      "setup ends with the next step, after the report line: %s", out);
	}
	free(out);
	steps = slurp(setup_log);
	CHECK(steps && contains(steps, " rebuild") && contains(steps, " activate") && !contains(steps, " install"),
	      "the installed copy builds with rebuild, activates and runs no install: %s", steps ? steps : "");
	free(steps);
	setup_self = NULL;
	/* Run as the build tree's binary the install step is still the one that runs. */
	unlink(setup_log);
	run_setup(root, NULL, &o, 1, cfg, NULL, &out);
	free(out);
	steps = slurp(setup_log);
	CHECK(steps && contains(steps, " install") && !contains(steps, " rebuild"), "not the installed copy: install runs: %s", steps ? steps : "");
	free(steps);
}

/*
 * There is no in-place upgrade. Another build of this version is told by the files install copies as they are, against the SHA-256 the install
 * recorded: every one of them counts (a changed driver patch, not only the program), and with no recorded program there is
 * nothing to compare.
 */
static void test_package_differs(void)
{
	static const char *const files[][2] = {
		{ "geforce-sriov", "/bin/geforce-sriov" }, { "driver/geforce-sriov-patch", "/bin/geforce-sriov-patch" },
		{ "scripts/geforce-sriov-driver.sh", "/bin/geforce-sriov-driver" }, { "scripts/gs-driver-limits.sh", "/bin/gs-driver-limits.sh" },
		{ "driver-patches/a.patch", "/bin/driver-patches/a.patch" }, { "hook/libgeforce_sriov.so", "/lib/geforce-sriov/libgeforce_sriov.so" },
		{ "config/config.example", "/share/geforce-sriov/config.example" },
	};
	char root[GS_PATH_MAX], src[GS_PATH_MAX], p[GS_PATH_MAX], what[GS_PATH_MAX], sha[65], manifest[8192] = "";
	size_t off = 0;

	snprintf(root, sizeof(root), "%s/package-differs", tmp);
	gs_pathf(src, sizeof(src), "%s/pkg", root);
	for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
		gs_pathf(p, sizeof(p), "%s/%s", src, files[i][0]);
		*strrchr(p, '/') = '\0';
		gs_mkdir_p(p, 0755);
		gs_pathf(p, sizeof(p), "%s/%s", src, files[i][0]);
		writef(p, "%s\n", files[i][0]);
		if (gs_sha256_file(p, sha))
			die(p);
		off += (size_t)snprintf(manifest + off, sizeof(manifest) - off, "f %s " GS_DEFAULT_PREFIX "%s\n", sha, files[i][1]);
	}
	CHECK(gs_package_differs(root, src, GS_DEFAULT_PREFIX, what, sizeof(what)) == 0 && !what[0], "no install recorded: nothing to compare: %s", what);
	gs_pathf(p, sizeof(p), "%s" GS_STATE_DIR, root);
	gs_mkdir_p(p, 0755);
	gs_pathf(p, sizeof(p), "%s" GS_MANIFEST, root);
	writef(p, "%s", manifest);
	CHECK(gs_package_differs(root, src, GS_DEFAULT_PREFIX, what, sizeof(what)) == 0 && !what[0], "the installed build: %s", what);
	gs_pathf(p, sizeof(p), "%s/driver-patches/a.patch", src);
	writef(p, "another build\n");
	CHECK(gs_package_differs(root, src, GS_DEFAULT_PREFIX, what, sizeof(what)) == 1 && strcmp(what, GS_DEFAULT_PREFIX "/bin/driver-patches/a.patch") == 0,
	      "a changed driver patch is another build: %s", what);
	writef(p, "driver-patches/a.patch\n");
	gs_pathf(p, sizeof(p), "%s/driver-patches/b.patch", src);
	writef(p, "new\n");
	CHECK(gs_package_differs(root, src, GS_DEFAULT_PREFIX, what, sizeof(what)) == 1 && strcmp(what, GS_DEFAULT_PREFIX "/bin/driver-patches/b.patch") == 0,
	      "a patch the install did not record is another build: %s", what);
}

/*
 * C7: the end of setup asks nothing about the report; it names the command for later in one line, on a terminal or not.
 * Detects: a report question coming back, a report step that runs, and the line missing.
 */
static void test_setup_report_later(void)
{
	char root[GS_PATH_MAX], pkg[GS_PATH_MAX], cfg[GS_PATH_MAX], *out, *steps;
	struct gs_install_opts o;

	snprintf(root, sizeof(root), "%s/offer-setup", tmp);
	make_card(root, &topo_default, gpu_ampere, 0, NULL);
	sim_reset(root);
	sim_writef("proc/driver/nvidia/version",
		   "NVRM version: NVIDIA UNIX x86_64 Kernel Module  580.159.01  Release Build\n");
	gs_pathf(pkg, sizeof(pkg), "%s/NVIDIA-Linux-x86_64-580.159.01-vgpu-kvm.run", root);
	writef(pkg, RUN_HEADER("580.159.01"));
	gs_pathf(cfg, sizeof(cfg), "%s/config", root);
	gs_pathf(setup_log, sizeof(setup_log), "%s/setup.log", root);
	writef(cfg, "bdfs=0000:03:00.0\n");
	setup_write_config = NULL;
	setup_opts(&o, pkg);
	gs_addr_parse("0000:03:00.0", &o.devices[0]);

	/* No prompt, then a terminal that answers the plan question: the same one line, no question, no report step. */
	for (size_t i = 0; i < 2; i++) {
		unlink(setup_log);
		CHECK(run_setup(root, i ? "\n" : NULL, &o, 0, cfg, NULL, &out) == GS_EXIT_OK &&
		      contains(out, "\nLater, after your first VM runs, please share a compatibility report: sudo geforce-sriov report\n") &&
		      !contains(out, "Create a compatibility report now?"), "run %zu: the report line: %s", i, out);
		steps = slurp(setup_log);
		CHECK(!steps || !contains(steps, " report"), "run %zu runs no report: %s", i, steps ? steps : "");
		free(steps);
		free(out);
	}
}

/* setup lists the guest drivers of every confirmed row with the host driver each goes with, and marks the install it runs. */
static void test_setup_guest_rows(void)
{
	char root[GS_PATH_MAX], pkg[GS_PATH_MAX], cfg[GS_PATH_MAX], *out, *steps;
	struct gs_confirmed_version two[2];
	struct gs_install_opts o;
	size_t count;

	snprintf(root, sizeof(root), "%s/ver-setup", tmp);
	make_card(root, &topo_default, gpu_ampere, 0, NULL);
	sim_reset(root);
	gs_pathf(pkg, sizeof(pkg), "%s/NVIDIA-Linux-x86_64-580.65.05-vgpu-kvm.run", root);
	writef(pkg, RUN_HEADER("580.65.05"));
	gs_pathf(cfg, sizeof(cfg), "%s/no-config", root);
	gs_pathf(setup_log, sizeof(setup_log), "%s/setup.log", root);
	setup_write_config = cfg;
	setup_opts(&o, pkg);
	gs_addr_parse("0000:03:00.0", &o.devices[0]);

	/* The table's own row, and a synthetic second one. */
	two[0] = gs_confirmed_versions(&count)[0];
	two[1] = (struct gs_confirmed_version){
		.host = "580.65.05", .second = "595.91.05",
		.guest = "Linux 595.91.05, Windows 596.10",
	};
	gs_confirmed_versions_set(two, 2);
	unlink(cfg);
	unlink(setup_log);
	CHECK(run_setup(root, NULL, &o, 0, cfg, NULL, &out) == GS_EXIT_OK && contains(out, "(with host driver 580.65.05)"),
	      "a second confirmed row is listed by setup with its host driver: %s", out);
	steps = slurp(setup_log);
	CHECK(contains(steps, " install ") && contains(steps, "--from-setup"),
	      "setup runs its steps and marks the install it runs, so that install prints no closing instructions of its own: %s", steps ? steps : "");
	free(steps);
	free(out);
	gs_confirmed_versions_set(NULL, 0);
}

static const char *un_manifest, *un_modprobe;
static int uninstall_files_host(void);
/* uninstall removes the config and state directories only when they are empty at the end. */
static void test_uninstall_empty_dirs(void)
{
	char cfgdir[GS_PATH_MAX], state[GS_PATH_MAX], cfg[GS_PATH_MAX], manifest[GS_PATH_MAX], modprobe[GS_PATH_MAX];
	char p[GS_PATH_MAX], sha[65], *out;

	gs_pathf(cfgdir, sizeof(cfgdir), "%s/ued/etc/geforce-sriov", tmp);
	gs_pathf(state, sizeof(state), "%s/ued/var/lib/geforce-sriov", tmp);
	gs_pathf(cfg, sizeof(cfg), "%s/config", cfgdir);
	gs_pathf(manifest, sizeof(manifest), "%s/" GS_MANIFEST_NAME, state);
	gs_pathf(modprobe, sizeof(modprobe), "%s/ued/modprobe.d", tmp);
	gs_mkdir_p(cfgdir, 0755);
	gs_mkdir_p(state, 0755);
	gs_mkdir_p(modprobe, 0755);
	un_manifest = manifest;
	un_modprobe = modprobe;

	/* The directory existed before install, so the manifest lists the config file only: both directories go. */
	writef(cfg, "bdfs=0000:03:00.0\n");
	CHECK(gs_sha256_file(cfg, sha) == 0, "config digest");
	writef(manifest, "f %s %s\n", sha, cfg);
	CHECK(run_host(uninstall_files_host, &out) == GS_EXIT_OK && !gs_exists(cfg) && !gs_exists(state),
	      "the manifest's own directory goes with an emptied uninstall: %s", out);
	CHECK(contains(out, "NVIDIA's own host driver") && contains(out, "stays installed") && contains(out, "sudo nvidia-uninstall"),
	      "uninstall says NVIDIA's driver stays and names nvidia-uninstall: %s", out);
	/* NVIDIA's pre-unload and pre-uninstall hooks unload nvidia_vgpu_vfio and disable SR-IOV: with VFs present, a known crash. */
	CHECK(contains(out, "Run it only with no VM running and no VFs") && contains(out, "uninstall --unload") &&
	      pos_of(out, "Run it only with no VM running") > pos_of(out, "sudo nvidia-uninstall"),
	      "the nvidia-uninstall hint carries the no-VM, no-VF precondition: %s", out);
	free(out);
	CHECK(gs_exists(cfgdir), "the manifest does not name the config directory, so uninstall_files leaves it");
	gs_uninstall_empty_dirs(cfgdir, state);
	CHECK(!gs_exists(cfgdir), "the empty config directory is removed");

	/* A config edited since install is kept, and its directory stays with it. */
	gs_mkdir_p(cfgdir, 0755);
	gs_mkdir_p(state, 0755);
	writef(cfg, "bdfs=0000:03:00.0\n");
	CHECK(gs_sha256_file(cfg, sha) == 0, "config digest");
	writef(manifest, "f %s %s\n", sha, cfg);
	writef(cfg, "bdfs=0000:03:00.0\nvfs=2\n");
	CHECK(run_host(uninstall_files_host, &out) == GS_EXIT_OK && gs_exists(cfg), "an edited config is kept: %s", out);
	free(out);
	gs_uninstall_empty_dirs(cfgdir, state);
	CHECK(gs_exists(cfgdir) && gs_exists(cfg), "the kept config keeps its directory");
	CHECK(gs_exists(state), "the state directory still holds the kept manifest");

	/* Only empty directories go, never what is inside: a folder inside the state directory keeps it. */
	gs_pathf(p, sizeof(p), "%s/nvidia/580.159.01", state);
	gs_mkdir_p(p, 0755);
	unlink(cfg);
	unlink(manifest);
	gs_uninstall_empty_dirs(cfgdir, state);
	CHECK(!gs_exists(cfgdir) && gs_exists(p), "empty config directory removed, state directory with content kept");
}

/* setup --no-prompt, a display manager on a selected GPU: the install is complete, the reboot applies it. */
static void test_setup_display_manager(void)
{
	char root[GS_PATH_MAX], pkg[GS_PATH_MAX], cfg[GS_PATH_MAX], *out, *log;
	struct gs_install_opts o;

	snprintf(root, sizeof(root), "%s/dm-setup", tmp);
	make_card(root, &topo_default, gpu_ada, 1, NULL);
	sim_reset(root);
	sim.manager_active = 1;
	gs_pathf(pkg, sizeof(pkg), "%s/NVIDIA-Linux-x86_64-580.159.01-vgpu-kvm.run", root);
	writef(pkg, RUN_HEADER("580.159.01"));
	gs_pathf(cfg, sizeof(cfg), "%s/no-config", root);
	gs_pathf(setup_log, sizeof(setup_log), "%s/setup.log", root);
	unlink(setup_log);
	setup_write_config = cfg;
	setup_opts(&o, pkg);
	gs_addr_parse("0000:03:00.0", &o.devices[0]);
	o.display = GS_DISPLAY_OFF; /* this test is about the display manager, not the display build's inputs */
	o.display_set = 1;
	o.stop_display_manager = 1; /* this test is about the activation step; the installer's own consent is the test below */

	CHECK(run_setup(root, NULL, &o, 0, cfg, NULL, &out) == GS_EXIT_OK &&
	      contains(out, "display-manager.service holds a selected GPU. --no-prompt does not stop graphical sessions.") &&
	      contains(out, "The install is complete. display-manager.service holds a selected GPU and was left running, so the GPUs were not brought up.") &&
	      contains(out, "Next: reboot, then run: sudo geforce-sriov vm attach VM\n") &&
	      contains(out, "  sudo systemctl stop display-manager.service\n  sudo geforce-sriov activate\n  sudo systemctl start display-manager.service\n"),
	      "no-prompt with a display manager: complete, reboot, exit 0: %s", out);
	log = slurp(setup_log);
	CHECK(contains(log, " install ") && !contains(log, " activate"), "install ran, activation did not: %s", log ? log : "");
	free(log);
	free(out);

	/* The same install answered with no at the stop question: the same complete install, exit 0. */
	unlink(cfg);
	unlink(setup_log);
	CHECK(run_setup(root, "\nn\nn\nn\nn\nn\n", &o, 0, cfg, NULL, &out) == GS_EXIT_OK &&
	      contains(out, "Stop display-manager.service temporarily and bring the GPUs up now? [y/N]") &&
	      contains(out, "The install is complete. display-manager.service holds a selected GPU and was left running, so the GPUs were not brought up.") &&
	      contains(out, "Next: reboot, then run: sudo geforce-sriov vm attach VM\n"), "a no at the stop question: complete, reboot, exit 0: %s", out);
	log = slurp(setup_log);
	CHECK(contains(log, " install ") && !contains(log, " activate"), "a no: install ran, activation did not: %s", log ? log : "");
	free(log);
	free(out);

	/* Programs that use the GPUs cannot be inspected: the install is just as complete. */
	{
		char link[GS_PATH_MAX];

		gs_pathf(link, sizeof(link), "%s/etc/systemd/system", root);
		gs_mkdir_p(link, 0755);
		gs_pathf(link, sizeof(link), "%s/etc/systemd/system/display-manager.service", root);
		writef(link, "%s", "not a link\n");
		unlink(cfg);
		unlink(setup_log);
		CHECK(run_setup(root, NULL, &o, 0, cfg, NULL, &out) == GS_EXIT_FAIL &&
		      contains(out, "setup: cannot tell which programs use the selected GPUs:") &&
		      contains(out, "The install is complete. The programs that use the selected GPUs could not be inspected, so the GPUs were not\nbrought up, and boot activation refuses for the same reason.") &&
		      contains(out, "Next: fix the cause above, then reboot the machine."), "inspection unknown: complete, exit 1: %s", out);
		log = slurp(setup_log);
		CHECK(contains(log, " install ") && !contains(log, " activate"), "inspection unknown: activation did not run: %s", log ? log : "");
		free(log);
		free(out);
		unlink(link);
	}

	/*
	 * Failure named: after a VF count change setup said "bring them up now: activate", and activate refused (it disables no VF while the
	 * run-time path of the count is off) or told to run sriov-manage -d, which fails on unbindLock. With VFs enabled and another count planned
	 * the closing step is the reboot, and activation is not run.
	 */
	snprintf(root, sizeof(root), "%s/dm-setup-count", tmp);
	make_card(root, &topo_default, gpu_ada, 0, "4/2");
	sim_reset(root);
	sim.manager_active = 0;
	gs_pathf(pkg, sizeof(pkg), "%s/NVIDIA-Linux-x86_64-580.159.01-vgpu-kvm.run", root);
	writef(pkg, RUN_HEADER("580.159.01"));
	gs_pathf(cfg, sizeof(cfg), "%s/no-config", root);
	gs_pathf(setup_log, sizeof(setup_log), "%s/setup.log", root);
	unlink(setup_log);
	setup_write_config = cfg;
	setup_opts(&o, pkg);
	gs_addr_parse("0000:03:00.0", &o.devices[0]);
	o.vfs = 3;
	CHECK(run_setup(root, NULL, &o, 0, cfg, NULL, &out) == GS_EXIT_OK &&
	      contains(out, "The new VF count needs a reboot: activation never disables VFs while the host runs.") &&
	      contains(out, "Next: reboot, then run: sudo geforce-sriov vm attach VM\n"), "a VF count change on an enabled card: the reboot, not activate: %s", out);
	log = slurp(setup_log);
	CHECK(contains(log, " install ") && !contains(log, " activate"), "the count change: install ran, activation did not: %s", log ? log : "");
	free(log);
	free(out);

	/*
	 * Failure named: `setup --frame-rate-cap` on a host whose cards were already active, with the display manager on the console GPU,
	 * ended "display-manager.service holds a selected GPU and was left running, so the GPUs were not brought up", although the
	 * activation it runs writes only VF attributes there. The same host with no VFs yet still gets the display question.
	 */
	snprintf(root, sizeof(root), "%s/dm-setup-settled", tmp);
	make_card(root, &topo_default, gpu_ada, 1, "0/4");
	sim_reset(root);
	set_vf_bars(root, &topo_default, "0000:03:00.0", 1);
	sim.manager_active = 1;
	gs_pathf(pkg, sizeof(pkg), "%s/NVIDIA-Linux-x86_64-580.159.01-vgpu-kvm.run", root);
	writef(pkg, RUN_HEADER("580.159.01"));
	gs_pathf(cfg, sizeof(cfg), "%s/no-config", root);
	gs_pathf(setup_log, sizeof(setup_log), "%s/setup.log", root);
	setup_write_config = cfg;
	setup_opts(&o, pkg);
	gs_addr_parse("0000:03:00.0", &o.devices[0]);
	o.display = GS_DISPLAY_OFF;
	o.display_set = 1;
	o.stop_display_manager = 1; /* the installer's own consent; the activation's is the one judged here */
	o.ncard = 1;
	gs_addr_parse("0000:03:00.0", &o.card[0].pf);
	gs_frl_parse("off", &o.card[0].frl);
	for (int active = 0; active < 2; active++) {
		if (active)
			sim_enable_vfs("0000:03:00.0");
		unlink(cfg);
		unlink(setup_log);
		CHECK(run_setup(root, NULL, &o, 0, cfg, NULL, &out) == GS_EXIT_OK &&
		      (!contains(out, "--no-prompt does not stop graphical sessions")) == active && (!contains(out, "was left running")) == active,
		      "cap change, VFs %s: the display question %s: %s", active ? "active" : "absent", active ? "is skipped" : "is asked", out);
		log = slurp(setup_log);
		CHECK(log && (!contains(log, " activate --boot")) == !active && !contains(log, "activate --boot --stop-display-manager"),
		      "cap change, VFs %s: activate %s, never with --stop-display-manager: %s", active ? "active" : "absent",
		      active ? "runs" : "does not run", log ? log : "");
		free(log);
		free(out);
	}
}

/*
 * NVIDIA's installer refuses to run beside an X server, so setup asks for the display manager's consent before install runs.
 * Designed to detect: an install that runs without consent, a refusal that changed something, a refusal that does not name
 * --stop-display-manager, and a yes that does not reach install.
 */
/*
 * A failed install rolls back the state files it made itself and never a previous install's. Designed to detect: a stamp
 * or directory of an earlier install that goes, a directory of this run that stays, and a directory that holds a file and goes.
 */
static void test_install_rollback(void)
{
	static struct ctx x;
	char root[GS_PATH_MAX], old[GS_PATH_MAX], fresh[GS_PATH_MAX], stamp[GS_PATH_MAX], keep[GS_PATH_MAX];

	snprintf(root, sizeof(root), "%s/rollback", tmp);
	gs_pathf(old, sizeof(old), "%s/old", root);
	gs_pathf(fresh, sizeof(fresh), "%s/old/fresh", root);
	gs_pathf(keep, sizeof(keep), "%s/old/keep", root);
	gs_pathf(stamp, sizeof(stamp), "%s/old/stamp", root);
	gs_mkdir_p(fresh, 0755);
	gs_mkdir_p(keep, 0755);
	writef(stamp, "0.5.0\n");
	x.destdir = "";
	x.m.n = 0;
	x.m.e[0].type = 'd';
	gs_copy(x.m.e[0].sha, sizeof(x.m.e[0].sha), "-");
	gs_copy(x.m.e[0].path, sizeof(x.m.e[0].path), old);
	x.m.e[1] = x.m.e[0];
	gs_copy(x.m.e[1].path, sizeof(x.m.e[1].path), keep);
	x.m.e[2] = x.m.e[0];
	gs_copy(x.m.e[2].path, sizeof(x.m.e[2].path), fresh);
	x.m.n = 3;
	{
		char f[GS_PATH_MAX];

		gs_pathf(f, sizeof(f), "%s/file", keep);
		writef(f, "x\n");
	}
	/* An earlier install owns entry 0; this run added 1 and 2; the stamp was there before. */
	gs_install_state_rollback(&x, 1, 0, stamp);
	CHECK(gs_exists(stamp) && gs_exists(old) && !gs_exists(fresh) && gs_exists(keep),
	      "the earlier stamp and directory stay, an empty directory of this run goes, one with a file stays");
	gs_mkdir_p(fresh, 0755);
	gs_install_state_rollback(&x, 1, 1, stamp);
	CHECK(!gs_exists(stamp) && !gs_exists(fresh) && gs_exists(old), "a stamp this run wrote goes");

	/*
	 * A failure in the driver step comes after the files and units were laid down: the files of this run go while they are
	 * still as recorded, a file the user changed stays, an entry of the earlier install stays.
	 */
	{
		char mine[GS_PATH_MAX], edited[GS_PATH_MAX], earlier[GS_PATH_MAX], hex[65];

		gs_pathf(mine, sizeof(mine), "%s/old/mine", root);
		gs_pathf(edited, sizeof(edited), "%s/old/edited", root);
		gs_pathf(earlier, sizeof(earlier), "%s/old/earlier", root);
		writef(mine, "mine\n");
		writef(edited, "as installed\n");
		writef(earlier, "earlier install\n");
		gs_mkdir_p(fresh, 0755);
		x.m.n = 1;
		for (int k = 0; k < 4; k++) {
			const char *path = k == 0 ? earlier : k == 1 ? mine : k == 2 ? edited : fresh;

			if (k == 3) {
				x.m.e[x.m.n].type = 'd';
				gs_copy(x.m.e[x.m.n].sha, sizeof(x.m.e[x.m.n].sha), "-");
			} else {
				x.m.e[x.m.n].type = 'f';
				gs_sha256_file(path, hex);
				gs_copy(x.m.e[x.m.n].sha, sizeof(x.m.e[x.m.n].sha), hex);
			}
			gs_copy(x.m.e[x.m.n].path, sizeof(x.m.e[x.m.n].path), path);
			x.m.n++;
		}
		writef(edited, "changed by the user\n");
		gs_install_state_rollback(&x, 2, 0, stamp); /* entry 1 (earlier) belongs to the earlier install */
		CHECK(gs_exists(earlier) && !gs_exists(mine) && gs_exists(edited) && !gs_exists(fresh),
		      "the driver step failed: this run's files and directory go, the earlier install's and a changed file stay");
	}

	/*
	 * A failed run puts the previous install's files back as they were, the CLI first of all. Designed to detect: a CLI (or any file of
	 * the earlier install) that a failed driver step leaves replaced or removed, a recorded digest that no longer matches the restored
	 * file (uninstall would then keep it as "changed"), and a previous copy that outlives a finished run.
	 */
	{
		static struct ctx y;
		char cli_path[GS_PATH_MAX], bin[GS_PATH_MAX], hex[65], prevp[GS_PATH_MAX], *got;
		const char *old_cli = "#!/bin/sh\necho previous cli\n", *new_cli = "#!/bin/sh\necho new cli\n";

		gs_pathf(bin, sizeof(bin), "%s/old/bin", root);
		gs_mkdir_p(bin, 0755);
		gs_pathf(cli_path, sizeof(cli_path), "%s/geforce-sriov", bin);
		gs_pathf(prevp, sizeof(prevp), "%s" GS_PREV_SUFFIX, cli_path);
		writef(cli_path, "%s", old_cli);
		chmod(cli_path, 0755);
		gs_sha256_file(cli_path, hex);
		memset(&y, 0, sizeof(y));
		y.destdir = "";
		y.m.e[0].type = 'f';
		gs_copy(y.m.e[0].sha, sizeof(y.m.e[0].sha), hex);
		gs_copy(y.m.e[0].path, sizeof(y.m.e[0].path), cli_path);
		y.m.n = 1;
		CHECK(gs_install_put(&y, cli_path, new_cli, strlen(new_cli), 0755) == 0, "the run replaces the CLI");
		got = slurp(cli_path);
		CHECK(got && strcmp(got, new_cli) == 0 && gs_exists(prevp), "the new CLI is in place and the old one is kept beside it");
		free(got);
		gs_install_state_rollback(&y, 1, 0, stamp);
		got = slurp(cli_path);
		gs_sha256_file(cli_path, hex);
		CHECK(got && strcmp(got, old_cli) == 0 && !gs_exists(prevp) && strcmp(y.m.e[0].sha, hex) == 0,
		      "the failed run puts the previous CLI back, and its recorded digest matches it");
		free(got);
		CHECK(gs_install_put(&y, cli_path, new_cli, strlen(new_cli), 0755) == 0, "the next run replaces it again");
		gs_install_prev_drop(&y);
		CHECK(!gs_exists(prevp), "a finished run drops the previous copy");
	}
}

/* 1 when the setup log has an install that is not a dry run. */
static int real_install(const char *log)
{
	for (const char *l = log; l && (l = strstr(l, " install ")); l++) {
		const char *e = strchr(l, '\n');

		if (!e)
			e = l + strlen(l);
		if (!memmem(l, (size_t)(e - l), "--dry-run", 9))
			return 1;
	}
	return 0;
}

/*
 * The host of the setup consent test below: one Ada card at 03:00.0, NVIDIA's package, an active display manager, and process 77, an
 * X server on the DRM card node card. run_setup's processes are below the root.
 */
static void consent_host(const char *name, const char *card, char *root, char *pkg, char *cfg, struct gs_install_opts *o)
{
	snprintf(root, GS_PATH_MAX, "%s/%s", tmp, name);
	make_card(root, &topo_default, gpu_ada, 1, NULL);
	sim_reset(root);
	gs_pathf(pkg, GS_PATH_MAX, "%s/NVIDIA-Linux-x86_64-580.159.01-vgpu-kvm.run", root);
	writef(pkg, RUN_HEADER("580.159.01"));
	gs_pathf(cfg, GS_PATH_MAX, "%s/no-config", root);
	gs_pathf(setup_log, sizeof(setup_log), "%s/setup.log", root);
	unlink(setup_log);
	setup_write_config = cfg;
	setup_opts(o, pkg);
	gs_addr_parse("0000:03:00.0", &o->devices[0]);
	o->display = GS_DISPLAY_OFF; /* this test is about the display manager, not the display build's inputs */
	o->display_set = 1;
	sim.manager_active = 1;
	{
		char p[GS_PATH_MAX];

		/* card1 is the Ada card's DRM node; card0 belongs to an Intel iGPU. */
		gs_pathf(p, sizeof(p), "%s/class/drm/card1", root);
		gs_mkdir_p(p, 0755);
		gs_pathf(p, sizeof(p), "%s/class/drm/card1/device", root);
		link_to("../../../bus/pci/devices/0000:03:00.0", p);
		desk_dev(root, "drm", "card0", "0000:00:02.0", "0x8086", "i915");
	}
	desk_proc(root, "77", "Xorg", card);
}

static void test_setup_display_consent(void)
{
	char root[GS_PATH_MAX], pkg[GS_PATH_MAX], cfg[GS_PATH_MAX], *out, *log;
	struct gs_install_opts o;

	/* Fails if setup asks to stop, or refuses for, a display manager whose desktop is on an iGPU: install stops nothing for it. */
	consent_host("dm-consent-igpu", "/dev/dri/card0", root, pkg, cfg, &o);
	run_setup(root, NULL, &o, 0, cfg, NULL, &out);
	log = slurp(setup_log);
	CHECK(!contains(out, "Stop the display manager") && !contains(out, "display-manager.service is running") && real_install(log) &&
	      !contains(log, "--stop-display-manager"), "a desktop on an iGPU: install runs, no display manager question: %s / %s", out, log ? log : "");
	free(log);
	free(out);

	consent_host("dm-consent", "/dev/dri/card1", root, pkg, cfg, &o);

	/* No terminal, no flag: refused up front. */
	CHECK(run_setup(root, NULL, &o, 0, cfg, NULL, &out) == GS_EXIT_REFUSED && contains(out, "display-manager.service is running") &&
	      contains(out, "--stop-display-manager") && contains(out, "Nothing changed"), "no terminal, no consent: refused: %s", out);
	log = slurp(setup_log);
	CHECK(!real_install(log), "refused: install did not run: %s", log ? log : "");
	free(log);
	free(out);

	/* A terminal and a no. */
	unlink(setup_log);
	CHECK(run_setup(root, "\nn\nn\nn\nn\nn\n", &o, 0, cfg, NULL, &out) == GS_EXIT_REFUSED &&
	      contains(out, "Stop the display manager for NVIDIA's installer? [y/N]") && contains(out, "this step needs it stopped") &&
	      contains(out, " setup --no-prompt") && !contains(out, "sudo geforce-sriov setup") && contains(out, "--vgpu-bundle") && contains(out, "--stop-display-manager") &&
	      contains(out, "--accept-nvidia-license"), "a no: refused, with the command that continues: %s", out);
	log = slurp(setup_log);
	CHECK(!real_install(log), "a no: install did not run: %s", log ? log : "");
	free(log);
	free(out);

	/* A yes reaches install as the flag. */
	unlink(setup_log);
	unlink(cfg);
	run_setup(root, "\ny\nn\nn\nn\nn\n", &o, 0, cfg, NULL, &out);
	log = slurp(setup_log);
	CHECK(contains(out, "= --stop-display-manager") && real_install(log) && contains(log, "--stop-display-manager"),
	      "a yes: install gets --stop-display-manager: %s / %s", out, log ? log : "");
	free(log);
	free(out);
	sim.manager_active = 0;
}

/*
 * setup --vgpu-bundle --accept-nvidia-license, through to the install step setup runs (read by install's parser, setup_run). Fails
 * if install refuses the consent setup passes it: on a host that has NVIDIA's host driver already, setup unpacks only the Linux
 * driver package (host CUDA), and install got the license with no host driver package to apply it to (0.5.0 boot-4 on pve).
 */
static void test_setup_bundle_license(void)
{
	char root[GS_PATH_MAX], pkg[GS_PATH_MAX], cfg[GS_PATH_MAX], *out, *log;
	struct gs_install_opts o;

	for (int present = 0; present < 2; present++) {
		consent_host(present ? "bundle-license-driver" : "bundle-license", "/dev/dri/card0", root, pkg, cfg, &o);
		sim.manager_active = 0;
		o.host_cuda_set = o.host_cuda = 1;
		CHECK(run_setup(root, NULL, &o, present, cfg, NULL, &out) == GS_EXIT_OK, "driver %s: setup completes: %s",
		      present ? "on the host" : "absent", out);
		log = slurp(setup_log);
		CHECK(real_install(log) && contains(log, "--linux-driver ") &&
		      (present ? !contains(log, "--host-driver") && !contains(log, "--accept-nvidia-license")
			       : contains(log, "--host-driver ") && contains(log, "--accept-nvidia-license")),
		      "driver %s: install gets the unpacked files, the license with the host driver package only: %s", present ? "on the host" : "absent",
		      log ? log : "");
		free(log);
		free(out);
	}
}

/* ---- migration of 0.2.x artifacts (staged) ----------------------------- */

/* A manifest line for an existing file: "f <sha256> <absolute path>". */
static void manifest_add_file(const char *stage, const char *rel)
{
	char full[GS_PATH_MAX], manifest[GS_PATH_MAX], sha[65];
	FILE *f;

	gs_pathf(full, sizeof(full), "%s%s", stage, rel);
	if (gs_sha256_file(full, sha))
		die(full);
	gs_pathf(manifest, sizeof(manifest), "%s" GS_MANIFEST, stage);
	f = fopen(manifest, "a");
	if (!f)
		die(manifest);
	fprintf(f, "f %s %s\n", sha, rel);
	fclose(f);
}

static void stage_install(char **out, const char *stage)
{
	const char *args[] = { "install", "--destdir", stage, "--source", srcdir, "--prefix", "/usr", NULL };

	CHECK(run_cli(out, NULL, args) == GS_EXIT_OK, "staged install: %s", *out);
}

/*
 * The installed copy, as `install` lays it out: the binary beside geforce-sriov-driver and
 * geforce-sriov-patch, with no build tree. `install` from there names rebuild, and rebuild reaches the
 * driver step. Neither looks for the build tree's driver/geforce-sriov-patch.
 */
static void test_rebuild(void)
{
	char stage[GS_PATH_MAX], installed[GS_PATH_MAX], p[GS_PATH_MAX], script[GS_PATH_MAX + 1024], *out, *probe;
	const char *built = cli;
	const char *again[] = { "install", NULL };
	const char *nonroot[] = { "rebuild", NULL };
	const char *badopt[] = { "rebuild", "--kernel", "a/b", NULL };
	int ns;

	gs_pathf(stage, sizeof(stage), "%s/stage-rebuild", tmp);
	stage_install(&out, stage);
	free(out);
	gs_pathf(installed, sizeof(installed), "%s/usr/bin/geforce-sriov", stage);
	gs_pathf(p, sizeof(p), "%s/usr/bin/geforce-sriov-patch", stage);
	CHECK(gs_exists(installed) && gs_exists(p), "the staged layout has the binary and the patch tool side by side");
	gs_pathf(p, sizeof(p), "%s/usr/bin/driver", stage);
	CHECK(!gs_exists(p), "and no build tree");

	cli = installed;
	CHECK(run_cli(&out, NULL, again) == GS_EXIT_REFUSED && contains(out, "install needs root") && !contains(out, "run make first"),
	      "install from the installed copy as a user: the root refusal: %s", out);
	free(out);
	CHECK(run_cli(&out, NULL, badopt) == GS_EXIT_USAGE, "rebuild --kernel takes a release: %s", out);
	free(out);
	if (geteuid() != 0) {
		CHECK(run_cli(&out, NULL, nonroot) == GS_EXIT_REFUSED && contains(out, "rebuild needs root. Run: sudo geforce-sriov rebuild"),
		      "rebuild as a user: %s", out);
		free(out);
	}
	cli = built;
	CHECK(run_cli(&out, NULL, badopt) == GS_EXIT_USAGE, "the built binary parses rebuild too: %s", out);
	free(out);

	/* As root in a private namespace: the installed rebuild runs the driver step, which refuses for a kernel that has no headers. */
	ns = run_in_ns(NS_PREFIX "true", &probe);
	if (ns != 0) {
		SKIP_ENV("unprivileged user namespaces are unavailable; run as root or with "
			 "kernel.apparmor_restrict_unprivileged_userns=0 to cover this",
			 "%s", probe ? probe : "unshare failed");
		free(probe);
	} else {
		free(probe);
		snprintf(script, sizeof(script),
			 NS_PREFIX "GEFORCE_SRIOV_CONFIG=/var/lib/no-config '%s' rebuild --kernel gs-no-such-kernel; echo RC=$?; "
			 "ls /var/lib/geforce-sriov | sed 's/^/STATE:/'", installed);
		CHECK(run_in_ns(script, &out) == 0 && contains(out, "RC=3") && !contains(out, "run make first") &&
		      contains(out, "/usr/bin/geforce-sriov-driver --retained --kernel gs-no-such-kernel") &&
		      !contains(out, "--fb-placement") && !contains(out, "--ada-selected") && !contains(out, "placement") &&
		      contains(out, "geforce-sriov-driver: refused: ") &&
		      contains(out, "NVIDIA's module and plugin for gs-no-such-kernel are as they were") &&
		      contains(out, "run `sudo geforce-sriov rebuild --kernel gs-no-such-kernel` again") && !contains(out, "STATE:driver-build") &&
		      !contains(out, "STATE:inputs"),
		      "the installed rebuild reaches the driver step and changes nothing: %s", out);
		free(out);
	}

	/* The index of kept inputs, as the host checks and setup read it. */
	gs_pathf(p, sizeof(p), "%s/kept/state/inputs", tmp);
	gs_mkdir_p(p, 0755);
	CHECK(!gs_kept_input(p, "companion"), "no index: nothing is kept");
	gs_pathf(script, sizeof(script), "%s/index", p);
	writef(script, "nvidia_source=/usr/src/nvidia-580.159.01\ncompanion=/x/companion/a.run\ncompanion_kind=file\nnvkms=\n");
	CHECK(gs_kept_input(p, "companion") && !gs_kept_input(p, "nvkms") && !gs_kept_input(p, "companion_k"),
	      "the index names the second package and no public source");

	/*
	 * uninstall keeps the downloaded inputs (public files): the install after it, a stack change, takes them without --companion-file or
	 * --nvkms-source. Detects: an uninstall that deletes them, so that the documented flow needs flags the user was never told.
	 */
	gs_pathf(script, sizeof(script), "%s/companion", p);
	gs_mkdir_p(script, 0755);
	gs_pathf(script, sizeof(script), "%s/companion/a.run", p);
	writef(script, "kept package\n");
	/* The kept type table of the cards (what the livepatch's default count reads at boot) is a record of this install: it goes with it, or the state directory stays. */
	gs_pathf(script, sizeof(script), "%s/kept/state/" GS_TYPEPLAN_NAME, tmp);
	writef(script, "0000:03:00.0 key 2bb5 1234 580.159.03 open 1\n");
	gs_pathf(script, sizeof(script), "%s/kept/state/" GS_WINDOW_FIT_NAME, tmp);
	writef(script, "0000:03:00.0 18874368 17516462080 1\n");
	gs_pathf(script, sizeof(script), "%s/kept/state/installed-files", tmp);
	writef(script, "%s", "");
	gs_pathf(installed, sizeof(installed), "%s/kept/modprobe.d", tmp);
	gs_mkdir_p(installed, 0755);
	fflush(stdout);
	CHECK(gs_uninstall_files(script, installed, NULL) == GS_EXIT_OK && gs_exists(p) && gs_kept_input(p, "companion"),
	      "uninstall keeps the kept inputs, and the next install still sees them");
	gs_pathf(p, sizeof(p), "%s/kept/state", tmp);
	CHECK(gs_exists(p), "and the state directory with them");
	gs_pathf(p, sizeof(p), "%s/kept/state/" GS_WINDOW_FIT_NAME, tmp);
	CHECK(!gs_exists(p), "the window fit record goes with the install");
}

/* ---- a first install, as a newcomer sees it ---------------------------- */

static struct gs_diag_opts doctor_opts;
static int doctor_host(void)
{
	return gs_hostcheck(&doctor_opts, GS_HOSTCHECK_POST);
}

static struct gs_diag_opts hostcheck_opts;
static enum gs_hostcheck_mode hostcheck_mode;
static int hostcheck_host(void)
{
	return gs_hostcheck(&hostcheck_opts, hostcheck_mode);
}

/* gs_hostcheck on a fixture root, as install --dry-run (PRE) or status (POST) runs it; extra: the options install took. */
static int run_hostcheck(char **out, enum gs_hostcheck_mode mode, const char *root, const char *cfg,
			 const struct gs_diag_opts *extra)
{
	memset(&hostcheck_opts, 0, sizeof(hostcheck_opts));
	if (extra)
		hostcheck_opts = *extra;
	hostcheck_opts.sysroot = root;
	hostcheck_opts.config_path = cfg;
	hostcheck_mode = mode;
	return run_host(hostcheck_host, out);
}

static struct gs_config next_cfg;
static int next_from_setup;
static const char *next_sys;
static int install_next_host(void)
{
	gs_install_next(&next_cfg, next_from_setup, next_sys);
	return 0;
}

static const char *un_manifest, *un_modprobe;
static int uninstall_files_host(void)
{
	return gs_uninstall_files(un_manifest, un_modprobe, NULL);
}

/*
 * NVIDIA's package is a script that root runs. It is run from a copy that only root can change,
 * and the copy is what is hashed: whoever owns the file or its directory cannot put another script
 * there between the check and the run.
 */
static char pkg_file[GS_PATH_MAX], pkg_base[GS_PATH_MAX], pkg_root[GS_PATH_MAX];
static int pkg_accept;
static const char *const *pkg_preflight;

/*
 * The host of NVIDIA's package step: root is pkg_root, its processes are below pkg_root/proc and its sysfs below pkg_root/sys, and
 * systemctl is a stub that logs to pkg_calls. The display manager is active while pkg_root/dm-active exists; stop removes it and the
 * X server's process 42 (unless pkg_x_stays), start puts it back.
 */
static int pkg_stop, pkg_x_stays;
static char pkg_calls[GS_PATH_MAX], pkg_proc[GS_PATH_MAX];

static int pkg_systemctl(const char *const argv[])
{
	char active[GS_PATH_MAX], x[GS_PATH_MAX];
	FILE *f = fopen(pkg_calls, "a");

	if (f) {
		fprintf(f, "%s %s\n", argv[0], argv[1]);
		fclose(f);
	}
	gs_pathf(active, sizeof(active), "%s/dm-active", pkg_root);
	gs_pathf(x, sizeof(x), "%s/42", pkg_proc);
	if (strcmp(argv[1], "is-active") == 0)
		return gs_exists(active) ? 0 : 3;
	if (strcmp(argv[1], "stop") == 0) {
		unlink(active);
		if (!pkg_x_stays)
			rm_rf(x);
	} else if (strcmp(argv[1], "start") == 0) {
		writef(active, "%s", "1\n");
	}
	return 0;
}

static int package_host(void)
{
	char dir[GS_PATH_MAX], sys[GS_PATH_MAX];
	struct gs_host h;
	int changed;

	memset(&h, 0, sizeof(h));
	gs_pathf(pkg_proc, sizeof(pkg_proc), "%s/proc", pkg_root);
	gs_pathf(sys, sizeof(sys), "%s/sys", pkg_root);
	h.root = pkg_root;
	h.proc = pkg_proc;
	h.sys = sys;
	h.run = pkg_systemctl;
	return gs_nvidia_package(pkg_file, pkg_base, &h, pkg_accept, pkg_stop, pkg_preflight, dir, sizeof(dir), &changed);
}

/* 1 when dir holds an entry whose name starts with prefix. */
static int dir_has_prefix(const char *dir, const char *prefix)
{
	struct dirent *de;
	DIR *d = opendir(dir);
	int found = 0;

	while (d && (de = readdir(d)))
		found |= strncmp(de->d_name, prefix, strlen(prefix)) == 0;
	if (d)
		closedir(d);
	return found;
}

static void test_package_copy(void)
{
	char p[GS_PATH_MAX], ran[GS_PATH_MAX], state[GS_PATH_MAX], *out, *text;
	static const char body[] = "#!/bin/sh\nprintf '%%s\\n' \"$0\" >>%s\n"
				   "[ \"$1\" != --extract-only ] || mkdir -p \"$3/kernel\"\nexit 0\n";

	gs_pathf(p, sizeof(p), "%s/pkgcopy/given", tmp);
	gs_mkdir_p(p, 0755);
	gs_pathf(state, sizeof(state), "%s/pkgcopy/state", tmp);
	gs_pathf(pkg_base, sizeof(pkg_base), "%s/nvidia", state);
	gs_pathf(pkg_root, sizeof(pkg_root), "%s/pkgcopy/root", tmp);
	gs_pathf(ran, sizeof(ran), "%s/pkgcopy/ran", tmp);
	gs_pathf(p, sizeof(p), "%s/usr/lib/x86_64-linux-gnu", pkg_root);
	gs_mkdir_p(p, 0755);
	gs_pathf(p, sizeof(p), "%s/usr/lib/x86_64-linux-gnu/libnvidia-vgpu.so.999.0.1", pkg_root);
	writef(p, "%s", "library\n");

	/* A package without a recorded digest: the copy is what runs, and it is removed afterwards. */
	gs_pathf(pkg_file, sizeof(pkg_file), "%s/pkgcopy/given/NVIDIA-Linux-x86_64-999.0.1-vgpu-kvm.run", tmp);
	writef(pkg_file, body, ran);
	CHECK(run_host(package_host, &out) == GS_EXIT_OK &&
	      contains(out, "What is run below is a copy of that file that only root can change: ") &&
	      contains(out, "/pkgcopy/state/.package/"), "the copy is named: %s", out);
	text = slurp(ran);
	CHECK(text && contains(text, "/pkgcopy/state/.package/") && contains(text, "/NVIDIA-Linux-x86_64-999.0.1-vgpu-kvm.run\n") &&
	      !contains(text, "/pkgcopy/given/"), "only the copy was run: %s", text ? text : "(not run)");
	free(text);
	gs_pathf(p, sizeof(p), "%s/999.0.1/kernel", pkg_base);
	CHECK(gs_exists(p) && !dir_has_prefix(state, ".package"), "the extraction is in place and the copy is gone");
	free(out);

	/* The file given is a link to the package: the link is resolved once, and the copy is still what runs. */
	gs_pathf(p, sizeof(p), "%s/pkgcopy/given/link.run", tmp);
	if (symlink(pkg_file, p))
		die(p);
	gs_copy(pkg_file, sizeof(pkg_file), p);
	unlink(ran);
	gs_pathf(p, sizeof(p), "%s/999.0.1", pkg_base);
	rm_rf(p);
	/* A run that was killed left its copy behind: the next run removes it first. */
	gs_pathf(p, sizeof(p), "%s/.package/left-behind.run", state);
	writef(p, "%s", "left\n");
	CHECK(run_host(package_host, &out) == GS_EXIT_OK, "a link to the package: %s", out);
	text = slurp(ran);
	CHECK(text && contains(text, "/pkgcopy/state/.package/") && !contains(text, "/pkgcopy/given/"),
	      "a link to the package: only the copy was run: %s", text ? text : "(not run)");
	CHECK(!dir_has_prefix(state, ".package"), "what an earlier run left behind is gone too");
	free(text);
	free(out);
}

/*
 * NVIDIA's installer always gets the proprietary module type; it also runs over an installed userspace when the nvidia module for
 * the kernel is NVIDIA's open one. Designed to detect: an installer run with another module type, an open module left in place
 * behind an installed userspace, and a refusal that names another command than the one to run.
 */
static void test_package_stack(void)
{
	char p[GS_PATH_MAX], ran[GS_PATH_MAX], lic[GS_PATH_MAX], state[GS_PATH_MAX], *out, *text;
	static const char body[] = "#!/bin/sh\nprintf '%%s\\n' \"$*\" >>%s\n"
				   "if [ \"$1\" = --extract-only ]; then mkdir -p \"$3/kernel\"; fi\nexit 0\n";

	gs_pathf(p, sizeof(p), "%s/pkgstack/given", tmp);
	gs_mkdir_p(p, 0755);
	gs_pathf(state, sizeof(state), "%s/pkgstack/state", tmp);
	gs_pathf(pkg_base, sizeof(pkg_base), "%s/nvidia", state);
	gs_pathf(pkg_root, sizeof(pkg_root), "%s/pkgstack/root", tmp);
	gs_pathf(ran, sizeof(ran), "%s/pkgstack/ran", tmp);
	gs_pathf(lic, sizeof(lic), "%s/pkgstack/license", tmp);
	writef(lic, "%s", "");
	gs_pathf(p, sizeof(p), "%s/usr/lib/x86_64-linux-gnu", pkg_root);
	gs_mkdir_p(p, 0755);
	gs_pathf(p, sizeof(p), "%s/usr/lib/x86_64-linux-gnu/libnvidia-vgpu.so.999.0.1", pkg_root);
	writef(p, "%s", "library\n");
	/* The nvidia module's license, as `modinfo -F license nvidia` prints it; the version query prints nothing. */
	gs_pathf(p, sizeof(p), "%s/usr/bin", pkg_root);
	gs_mkdir_p(p, 0755);
	gs_pathf(p, sizeof(p), "%s/usr/bin/modinfo", pkg_root);
	writef(p, "#!/bin/sh\n[ \"$2\" = license ] && cat %s\nexit 0\n", lic);
	chmod(p, 0755);

	/* A package whose userspace is not installed: NVIDIA's installer gets the proprietary module type. */
	gs_pathf(pkg_file, sizeof(pkg_file), "%s/pkgstack/given/NVIDIA-Linux-x86_64-999.0.2-vgpu-kvm.run", tmp);
	writef(pkg_file, body, ran);
	pkg_accept = 1;
	CHECK(run_host(package_host, &out) == GS_EXIT_OK && contains(out, "--kernel-module-type=proprietary"), "installer: %s", out);
	text = slurp(ran);
	CHECK(text && contains(text, "--silent --dkms --skip-module-load --kernel-module-type=proprietary --no-x-check\n") && !contains(text, "type=open"),
	      "the installer got the proprietary type: %s", text ? text : "(not run)");
	free(text);
	free(out);

	/* Without the license option the refusal names the command with the proprietary type. */
	pkg_accept = 0;
	CHECK(run_host(package_host, &out) == GS_EXIT_REFUSED && contains(out, "--kernel-module-type=proprietary`") && contains(out, "is not installed"),
	      "no license option: %s", out);
	free(out);

	/* An installed userspace (999.0.1): NVIDIA's proprietary module changes nothing, its open one runs the installer. */
	gs_pathf(pkg_file, sizeof(pkg_file), "%s/pkgstack/given/NVIDIA-Linux-x86_64-999.0.1-vgpu-kvm.run", tmp);
	writef(pkg_file, body, ran);
	for (unsigned int k = 0; k < 3; k++) {
		static const struct { const char *license; int accept; int rc; int ran_installer; const char *say; } cases[] = {
			{ "NVIDIA\n", 0, GS_EXIT_OK, 0, "already installed; NVIDIA's installer not run" },
			{ "Dual MIT/GPL\n", 0, GS_EXIT_REFUSED, 0, "module for this kernel is the open one, and geforce-sriov\nneeds the proprietary one" },
			{ "Dual MIT/GPL\n", 1, GS_EXIT_OK, 1, "--kernel-module-type=proprietary" },
		};

		pkg_accept = cases[k].accept;
		writef(lic, "%s", cases[k].license);
		unlink(ran);
		/* the extraction of the first case is reused by the others */
		CHECK(run_host(package_host, &out) == cases[k].rc && contains(out, cases[k].say), "installed userspace, case %u: %s", k, out);
		text = slurp(ran);
		CHECK((text && contains(text, "--silent")) == cases[k].ran_installer, "installed userspace, case %u: installer ran %d: %s", k,
		      cases[k].ran_installer, text ? text : "(not run)");
		free(text);
		free(out);
	}

	/* No nvidia module known (modinfo prints no license): the installed userspace is enough, as before. */
	pkg_accept = 1;
	writef(lic, "%s", "");
	unlink(ran);
	gs_pathf(p, sizeof(p), "%s/999.0.1", pkg_base);
	rm_rf(p);
	CHECK(run_host(package_host, &out) == GS_EXIT_OK && contains(out, "already installed; NVIDIA's installer not run"), "no module known: %s", out);
	free(out);
	/*
	 * NVIDIA's DKMS source with pahole.sh at the .manifest's 0644: made executable, said once; a second run leaves it as it is.
	 * Detects the bit left off (kernels whose headers build module BTF then fail NVIDIA's DKMS build) and a change on every run.
	 */
	{
		struct stat st;

		gs_pathf(p, sizeof(p), "%s/usr/src/nvidia-999.0.1", pkg_root);
		gs_mkdir_p(p, 0755);
		gs_pathf(p, sizeof(p), "%s/usr/src/nvidia-999.0.1/pahole.sh", pkg_root);
		writef(p, "%s", "#!/bin/sh\n");
		chmod(p, 0644);
		CHECK(run_host(package_host, &out) == GS_EXIT_OK && contains(out, "made ") && contains(out, "pahole.sh executable") &&
		      stat(p, &st) == 0 && (st.st_mode & 07777) == 0755, "pahole.sh at 0644 is made executable: %o %s", (unsigned)st.st_mode, out);
		free(out);
		CHECK(run_host(package_host, &out) == GS_EXIT_OK && !contains(out, "pahole.sh") && stat(p, &st) == 0 && (st.st_mode & 07777) == 0755,
		      "an executable pahole.sh is left as it is: %s", out);
		free(out);
	}
	pkg_accept = 0;
}

/*
 * The patch sites of the extraction are checked before NVIDIA's installer runs. Designed to detect: an installer that runs although a site
 * is missing, a check that is given another input than the extracted root, and a refusal that does not say the installer was not run.
 */
static void test_package_preflight(void)
{
	char p[GS_PATH_MAX], ran[GS_PATH_MAX], state[GS_PATH_MAX], seen[GS_PATH_MAX], check[GS_PATH_MAX], *out, *text;
	static const char body[] = "#!/bin/sh\nprintf '%%s\\n' \"$*\" >>%s\n"
				   "if [ \"$1\" = --extract-only ]; then mkdir -p \"$3/kernel\"; fi\nexit 0\n";
	const char *const refusing[] = { "sh", check, "refuse", NULL };
	const char *const passing[] = { "sh", check, "pass", NULL };

	gs_pathf(p, sizeof(p), "%s/pkgpre/given", tmp);
	gs_mkdir_p(p, 0755);
	gs_pathf(state, sizeof(state), "%s/pkgpre/state", tmp);
	gs_pathf(pkg_base, sizeof(pkg_base), "%s/nvidia", state);
	gs_pathf(pkg_root, sizeof(pkg_root), "%s/pkgpre/root", tmp);
	gs_pathf(ran, sizeof(ran), "%s/pkgpre/ran", tmp);
	gs_pathf(seen, sizeof(seen), "%s/pkgpre/seen", tmp);
	gs_pathf(check, sizeof(check), "%s/pkgpre/check.sh", tmp);
	writef(check, "printf '%%s\\n' \"$*\" >%s\n[ \"$1\" = pass ]\n", seen);
	gs_pathf(p, sizeof(p), "%s/usr/bin", pkg_root);
	gs_mkdir_p(p, 0755);
	gs_pathf(pkg_file, sizeof(pkg_file), "%s/pkgpre/given/NVIDIA-Linux-x86_64-999.0.4-vgpu-kvm.run", tmp);
	writef(pkg_file, body, ran);
	pkg_accept = 1;

	/* A site that is not found: NVIDIA's installer is never run, and the refusal says so. */
	pkg_preflight = refusing;
	CHECK(run_host(package_host, &out) == GS_EXIT_FAIL && contains(out, "NVIDIA's installer was not run, so the host driver is as it was"),
	      "a missing patch site stops the run: %s", out);
	text = slurp(ran);
	CHECK(text && contains(text, "--extract-only") && !contains(text, "--silent"), "the installer never ran: %s", text ? text : "(not run)");
	free(text);
	text = slurp(seen);
	CHECK(text && contains(text, "--source ") && contains(text, "/nvidia/999.0.4"), "the check was given the extracted root: %s", text ? text : "(not run)");
	free(text);
	free(out);

	/* Every site found: the installer runs. */
	pkg_preflight = passing;
	unlink(ran);
	CHECK(run_host(package_host, &out) == GS_EXIT_OK, "all sites found: %s", out);
	text = slurp(ran);
	CHECK(text && contains(text, "--silent"), "all sites found: the installer ran: %s", text ? text : "(not run)");
	free(text);
	free(out);
	pkg_preflight = NULL;
	pkg_accept = 0;
}

/*
 * nouveau, nova_core and nova: loaded, any of them refuses NVIDIA's installer; nova_core or nova in the kernel's modules with no
 * `blacklist` line is reported for the next boot. Designed to detect: nova missed while nouveau is still caught, a commented or longer
 * name taken for the blacklist line, nova taken for nova_core, a refusal that runs the installer, and a fix that does not name the
 * Proxmox VE helper and the lines it writes.
 */
static void test_gpu_driver_conflict(void)
{
	char root[GS_PATH_MAX], p[GS_PATH_MAX], msg[2048], ran[GS_PATH_MAX], state[GS_PATH_MAX], *out, *text;
	static const char body[] = "#!/bin/sh\nprintf '%%s\\n' \"$*\" >>%s\n"
				   "if [ \"$1\" = --extract-only ]; then mkdir -p \"$3/kernel\"; fi\nexit 0\n";

	gs_pathf(root, sizeof(root), "%s/gpudrv/root", tmp);
	gs_pathf(p, sizeof(p), "%s/lib/modules/9.9.9", root);
	gs_mkdir_p(p, 0755);
	CHECK(gs_gpu_driver_conflict(root, "9.9.9", "  ", msg, sizeof(msg)) == 0, "no GPU driver: nothing reported");

	gs_pathf(p, sizeof(p), "%s/lib/modules/9.9.9/modules.dep", root);
	writef(p, "%s", "kernel/drivers/gpu/drm/nouveau/nouveau.ko.zst: kernel/drivers/x.ko.zst\n"
			"kernel/drivers/gpu/nova-core/nova_core.ko.zst: kernel/drivers/x.ko.zst\n");
	CHECK(gs_gpu_driver_conflict(root, "9.9.9", "  ", msg, sizeof(msg)) == GS_GPU_DRIVER_UNBLOCKED &&
	      contains(msg, "nova_core is a module of kernel 9.9.9 and no modprobe.d file blocks it") &&
	      contains(msg, "\n  Put `blacklist nouveau`, `options nouveau modeset=0`, `blacklist nova` and `blacklist nova_core` in") &&
	      contains(msg, "`pve-nvidia-vgpu-helper setup`") && !contains(msg, "reboot"), "nova_core not blocked: %s", msg);
	CHECK(gs_gpu_driver_conflict(root, "", "", msg, sizeof(msg)) == 0, "no release: only a loaded driver counts");
	gs_pathf(p, sizeof(p), "%s/etc/modprobe.d", root);
	gs_mkdir_p(p, 0755);
	gs_pathf(p, sizeof(p), "%s/etc/modprobe.d/other.conf", root);
	writef(p, "%s", "# blacklist nova_core\nblacklist nova_core_extra\nblacklist nova\n");
	CHECK(gs_gpu_driver_conflict(root, "9.9.9", "", msg, sizeof(msg)) == GS_GPU_DRIVER_UNBLOCKED && contains(msg, "nova_core is a module"),
	      "a comment, a longer name or nova does not block nova_core: %s", msg);
	gs_pathf(p, sizeof(p), "%s/usr/lib/modprobe.d", root);
	gs_mkdir_p(p, 0755);
	gs_pathf(p, sizeof(p), "%s/usr/lib/modprobe.d/block-nouveau.conf", root);
	writef(p, "%s", "blacklist nouveau\nblacklist nova\nblacklist nova_core\n");
	CHECK(gs_gpu_driver_conflict(root, "9.9.9", "", msg, sizeof(msg)) == 0, "a blacklist line in /usr/lib/modprobe.d blocks it");

	gs_pathf(p, sizeof(p), "%s/sys/module/nova_core", root);
	gs_mkdir_p(p, 0755);
	CHECK(gs_gpu_driver_conflict(root, "9.9.9", "", msg, sizeof(msg)) == GS_GPU_DRIVER_LOADED &&
	      contains(msg, "nova_core is loaded, and it can take the GPU before NVIDIA's driver does") && contains(msg, "and reboot the machine"),
	      "nova_core loaded: %s", msg);
	gs_pathf(p, sizeof(p), "%s/sys/module/nouveau", root);
	gs_mkdir_p(p, 0755);
	CHECK(gs_gpu_driver_conflict(root, "", "", msg, sizeof(msg)) == GS_GPU_DRIVER_LOADED &&
	      contains(msg, "nouveau is loaded, and NVIDIA's installer cannot run while it is"), "nouveau loaded: %s", msg);

	/* NVIDIA's installer is refused while nova_core is loaded, as while nouveau is. */
	gs_pathf(p, sizeof(p), "%s/gpudrv/given", tmp);
	gs_mkdir_p(p, 0755);
	gs_pathf(state, sizeof(state), "%s/gpudrv/state", tmp);
	gs_pathf(pkg_base, sizeof(pkg_base), "%s/nvidia", state);
	gs_pathf(pkg_root, sizeof(pkg_root), "%s/gpudrv/pkgroot", tmp);
	gs_pathf(ran, sizeof(ran), "%s/gpudrv/ran", tmp);
	gs_pathf(p, sizeof(p), "%s/sys/module/nova_core", pkg_root);
	gs_mkdir_p(p, 0755);
	gs_pathf(p, sizeof(p), "%s/usr/bin", pkg_root);
	gs_mkdir_p(p, 0755);
	gs_pathf(pkg_file, sizeof(pkg_file), "%s/gpudrv/given/NVIDIA-Linux-x86_64-999.0.5-vgpu-kvm.run", tmp);
	writef(pkg_file, body, ran);
	pkg_accept = 1;
	CHECK(run_host(package_host, &out) == GS_EXIT_FAIL && contains(out, "refused: nova_core is loaded") &&
	      contains(out, "`blacklist nova_core`") && contains(out, "and reboot the machine, then rerun.\nNothing else changed."),
	      "nova_core loaded refuses NVIDIA's installer: %s", out);
	text = slurp(ran);
	CHECK(text && !contains(text, "--silent"), "the installer never ran: %s", text ? text : "(not run)");
	free(text);
	free(out);
	pkg_accept = 0;
}

/*
 * NVIDIA's installer must not run beside a graphical session on an NVIDIA GPU, and its failure used to reach the user as an exit status
 * only. Designed to detect: a run that stops or starts the display manager without consent, a graphical session on an NVIDIA GPU that is
 * not refused before anything is written (an X server, a Wayland compositor holding the NVIDIA card's DRM node, or a process not on the
 * name list that holds it), a refusal that does not name the process, a display manager that is not started again after the installer,
 * and a failure that does not print the reason from the installer's log. And the false refusals of a fine install: a desktop on an iGPU
 * with its display manager running, and a display manager whose greeter has exited, which install must neither refuse nor stop.
 */
static void test_package_display(void)
{
	char p[GS_PATH_MAX], ran[GS_PATH_MAX], state[GS_PATH_MAX], active[GS_PATH_MAX], fail[GS_PATH_MAX], sys[GS_PATH_MAX], *out, *text;
	static const char body[] = "#!/bin/sh\nprintf '%%s\\n' \"$*\" >>%s\n"
				   "[ \"$1\" != --extract-only ] || { mkdir -p \"$3/kernel\"; exit 0; }\n"
				   "if [ -e %s ]; then mkdir -p %s/var/log; printf 'noise\\nERROR: You appear to be running an X server; please exit X before installing.\\nmore\\n' >%s/var/log/nvidia-installer.log; exit 1; fi\n"
				   "exit 0\n";

	gs_pathf(p, sizeof(p), "%s/pkgdisplay/given", tmp);
	gs_mkdir_p(p, 0755);
	gs_pathf(state, sizeof(state), "%s/pkgdisplay/state", tmp);
	gs_pathf(pkg_base, sizeof(pkg_base), "%s/nvidia", state);
	gs_pathf(pkg_root, sizeof(pkg_root), "%s/pkgdisplay/root", tmp);
	gs_pathf(ran, sizeof(ran), "%s/pkgdisplay/ran", tmp);
	gs_pathf(pkg_calls, sizeof(pkg_calls), "%s/pkgdisplay/calls", tmp);
	gs_pathf(active, sizeof(active), "%s/dm-active", pkg_root);
	gs_pathf(fail, sizeof(fail), "%s/pkgdisplay/fail", tmp);
	gs_pathf(p, sizeof(p), "%s/proc", pkg_root);
	gs_mkdir_p(p, 0755);
	gs_pathf(sys, sizeof(sys), "%s/sys", pkg_root);
	desk_dev(sys, "drm", "card0", "0000:00:02.0", "0x8086", "i915");
	desk_dev(sys, "drm", "card1", "0000:03:00.0", "0x10de", "nvidia");
	gs_pathf(pkg_file, sizeof(pkg_file), "%s/pkgdisplay/given/NVIDIA-Linux-x86_64-999.0.3-vgpu-kvm.run", tmp);
	writef(pkg_file, body, ran, fail, pkg_root, pkg_root);
	pkg_accept = 1;
	/* Process 42 is an X server on the given card node (X_ON), on the NVIDIA card (X_UP); X_DOWN ends it. */
#define X_ON(card) do { X_DOWN(); gs_pathf(p, sizeof(p), "%s/proc", pkg_root); desk_proc(p, "42", "Xorg", card); } while (0)
#define X_DOWN() do { gs_pathf(p, sizeof(p), "%s/proc/42", pkg_root); rm_rf(p); } while (0)
#define X_UP() X_ON("/dev/dri/card1")
#define RESET() do { unlink(ran); unlink(pkg_calls); unlink(fail); rm_rf(state); } while (0)

	/* An X server and an active display manager, no consent: refused before the package is copied or extracted, with the command. */
	RESET();
	X_UP();
	writef(active, "%s", "1\n");
	pkg_stop = 0;
	CHECK(run_host(package_host, &out) == GS_EXIT_REFUSED && contains(out, "display-manager.service is running") &&
	      contains(out, "beside a graphical\nsession on an NVIDIA GPU. The graphical session runs as process 42 (Xorg).") &&
	      contains(out, "again with --stop-display-manager") && contains(out, "systemctl stop display-manager.service") &&
	      !contains(out, "exited with"), "X and manager, no consent: %s", out);
	text = slurp(pkg_calls);
	CHECK(!gs_exists(ran) && !gs_exists(state) && text && !contains(text, " stop") && !contains(text, " start"),
	      "no consent: nothing ran, nothing written, the manager untouched: %s", text ? text : "(no calls)");
	free(text);
	free(out);

	/* The consent: the manager is stopped, NVIDIA's installer runs, the manager starts again. */
	RESET();
	X_UP();
	writef(active, "%s", "1\n");
	pkg_stop = 1;
	CHECK(run_host(package_host, &out) == GS_EXIT_OK && contains(out, "systemctl stop display-manager.service\n") &&
	      contains(out, "systemctl start display-manager.service\n"), "consent: %s", out);
	text = slurp(pkg_calls);
	CHECK(text && pos_of(text, "systemctl stop") > pos_of(text, "systemctl is-active") && pos_of(text, "systemctl start") > pos_of(text, "systemctl stop") &&
	      gs_exists(active), "consent: stop, then start, and the manager is up again: %s", text ? text : "(no calls)");
	free(text);
	free(out);
	text = slurp(ran);
	CHECK(text && contains(text, "--silent"), "consent: the installer ran: %s", text ? text : "(not run)");
	free(text);

	/*
	 * Fails if a desktop on an iGPU refuses install or has its display manager stopped: the X server holds only the iGPU's card node,
	 * so install runs NVIDIA's installer without consent, stops nothing, and tells it not to refuse that X server itself (--no-x-check).
	 */
	RESET();
	X_ON("/dev/dri/card0");
	writef(active, "%s", "1\n");
	pkg_stop = 0;
	CHECK(run_host(package_host, &out) == GS_EXIT_OK && !contains(out, "refused") && !contains(out, "systemctl stop"),
	      "a desktop on an iGPU: install goes on: %s", out);
	free(out);
	text = slurp(pkg_calls);
	CHECK(!text || (!contains(text, " stop") && !contains(text, " start")), "a desktop on an iGPU: the manager untouched: %s", text ? text : "");
	free(text);
	text = slurp(ran);
	CHECK(text && contains(text, "--silent") && contains(text, "--no-x-check"), "a desktop on an iGPU: the installer ran: %s", text ? text : "(not run)");
	free(text);

	/* Fails if a display manager whose greeter has exited refuses install: it is active and nothing holds the NVIDIA card. */
	RESET();
	X_DOWN();
	writef(active, "%s", "1\n");
	CHECK(run_host(package_host, &out) == GS_EXIT_OK && !contains(out, "refused") && !contains(out, "systemctl stop"),
	      "an active manager without a session: install goes on: %s", out);
	free(out);
	text = slurp(ran);
	CHECK(text && contains(text, "--silent"), "an active manager without a session: the installer ran: %s", text ? text : "(not run)");
	free(text);

	/* An X server on the NVIDIA card that no unit owns cannot be stopped: refused with or without the consent. */
	RESET();
	X_UP();
	unlink(active);
	CHECK(run_host(package_host, &out) == GS_EXIT_REFUSED && contains(out, "a graphical session on an NVIDIA GPU is running: process 42 (Xorg).") &&
	      contains(out, "No display manager unit owns it") && !gs_exists(ran) && !gs_exists(state), "X without a unit: %s", out);
	free(out);

	/* A Wayland compositor started from a console, holding the NVIDIA card's DRM node, and no unit: refused, with the consent too, and named. */
	RESET();
	X_DOWN();
	gs_pathf(p, sizeof(p), "%s/proc", pkg_root);
	desk_proc(p, "44", "kwin_wayland", "/dev/dri/card1");
	CHECK(run_host(package_host, &out) == GS_EXIT_REFUSED && contains(out, "a graphical session on an NVIDIA GPU is running: process 44 (kwin_wayland).") &&
	      contains(out, "Log out of that session or end that process") && !gs_exists(ran) && !gs_exists(state),
	      "Wayland compositor without a unit: %s", out);
	free(out);
	text = slurp(pkg_calls);
	CHECK(!text || (!contains(text, " stop") && !contains(text, " start")), "Wayland without a unit: nothing stopped: %s", text ? text : "");
	free(text);
	gs_pathf(p, sizeof(p), "%s/proc/44", pkg_root);
	rm_rf(p);

	/* A compositor whose name is not on the list is still found by the NVIDIA card's DRM node it holds. */
	RESET();
	gs_pathf(p, sizeof(p), "%s/proc", pkg_root);
	desk_proc(p, "45", "hikari", "/dev/dri/card1");
	CHECK(run_host(package_host, &out) == GS_EXIT_REFUSED && contains(out, "is running: process 45 (hikari).") && !gs_exists(ran) &&
	      !gs_exists(state), "an unlisted holder of a card node: %s", out);
	free(out);
	gs_pathf(p, sizeof(p), "%s/proc/45", pkg_root);
	rm_rf(p);

	/* The manager is stopped and the X server still runs: the manager comes back, the installer does not run. */
	RESET();
	X_UP();
	writef(active, "%s", "1\n");
	pkg_stop = 1;
	pkg_x_stays = 1;
	CHECK(run_host(package_host, &out) == GS_EXIT_FAIL &&
	      contains(out, "a graphical session on an NVIDIA GPU still runs after display-manager.service was stopped: process 42 (Xorg).") &&
	      gs_exists(active), "X stays after the stop: %s", out);
	free(out);
	text = slurp(ran);
	CHECK(!text || !contains(text, "--silent"), "X stays: the installer did not run: %s", text ? text : "");
	free(text);
	pkg_x_stays = 0;

	/* No X server and no manager: nothing is asked or run. A failing installer: its ERROR line is printed, and the manager (when it was stopped) starts again. */
	RESET();
	unlink(pkg_calls);
	X_DOWN();
	unlink(active);
	writef(fail, "%s", "1\n");
	pkg_stop = 0;
	CHECK(run_host(package_host, &out) == GS_EXIT_FAIL && contains(out, "NVIDIA's installer exited with 1; see /var/log/nvidia-installer.log.") &&
	      contains(out, "NVIDIA's installer says: ERROR: You appear to be running an X server; please exit X before installing.") &&
	      !contains(out, "noise") && !contains(out, "more\n"), "installer failure names the log's ERROR line: %s", out);
	free(out);
	RESET();
	X_UP();
	writef(active, "%s", "1\n");
	writef(fail, "%s", "1\n");
	pkg_stop = 1;
	CHECK(run_host(package_host, &out) == GS_EXIT_FAIL && contains(out, "NVIDIA's installer says: ERROR:"), "failure with consent: %s", out);
	text = slurp(pkg_calls);
	CHECK(text && pos_of(text, "systemctl start") > pos_of(text, "systemctl stop") && gs_exists(active),
	      "failure: the manager starts again: %s", text ? text : "(no calls)");
	free(text);
	free(out);
#undef X_ON
#undef X_DOWN
#undef X_UP
#undef RESET
	pkg_stop = 0;
	pkg_accept = 0;
}

static void test_first_install(void)
{
	char sysroot[GS_PATH_MAX], state[GS_PATH_MAX], record[GS_PATH_MAX], manifest[GS_PATH_MAX], units[GS_PATH_MAX];
	char p[GS_PATH_MAX], *out;
	struct gs_build_src src;

	/*
	 * The checks after install, as status runs them, on a host that has not been installed yet: what install is about to put
	 * in place is noted, not warned about, and nothing is said about a build record that does not exist.
	 */
	fixture("doctor-fresh", &topo_display, gpu_display, 1, NULL, sysroot, sizeof(sysroot));
	gs_pathf(state, sizeof(state), "%s/doctor-state", tmp);
	gs_mkdir_p(state, 0755);
	gs_pathf(record, sizeof(record), "%s/driver-build", state);
	gs_pathf(manifest, sizeof(manifest), "%s/" GS_MANIFEST_NAME, state);
	gs_pathf(units, sizeof(units), "%s/doctor-units", tmp);
	gs_mkdir_p(units, 0755);
	memset(&src, 0, sizeof(src));
	src.record = record;
	src.release = "6.8.0";
	src.module = "/nonexistent/nvidia.ko";
	memset(&doctor_opts, 0, sizeof(doctor_opts));
	doctor_opts.sysroot = sysroot;
	gs_pathf(p, sizeof(p), "%s/no-config", state);
	doctor_opts.config_path = p;
	doctor_opts.build = &src;
	doctor_opts.unit_dir = units;
	doctor_opts.ndevices = 1;
	CHECK(gs_addr_parse("0000:04:00.0", &doctor_opts.devices[0]) == 0, "the fixture's device parses");
	run_host(doctor_host, &out);
	CHECK(contains(out, "[INFO] no vgpud drop-in yet; setup writes nvidia-vgpud.service.d/") &&
	      !contains(out, "no vgpud drop-in found"), "no install yet: the drop-in is noted, not warned about: %s", out);
	CHECK(contains(out, "[INFO] NVIDIA's module has not been built on this host yet; install builds it"),
	      "no install yet: the build is noted: %s", out);
	CHECK(!contains(out, "the build record does not") && !contains(out, "build record: no confirmation line") &&
	      !contains(out, "to record it"), "no install yet: nothing is said about a record that does not exist: %s", out);
	if (!gs_unit_file_present(GS_UNIT_ACTIVATE))
		CHECK(contains(out, "[INFO] " GS_UNIT_ACTIVATE " is not installed yet; setup installs it") &&
		      !contains(out, "nothing brings the GPUs up at boot"), "no install yet: the unit is noted: %s", out);
	free(out);

	/* The same host after an install (its manifest is there): what is missing is a warning, as before. */
	writef(manifest, "%s", "");
	run_host(doctor_host, &out);
	CHECK(contains(out, "[WARN] no vgpud drop-in found: vgpud may start before the VFs are configured") &&
	      !contains(out, "no vgpud drop-in yet"), "installed host: a missing drop-in is a warning: %s", out);
	CHECK(contains(out, "[WARN] nvidia.ko for 6.8.0 is not known to be the build geforce-sriov installed"),
	      "installed host: a missing build is a warning: %s", out);
	if (!gs_unit_file_present(GS_UNIT_ACTIVATE))
		CHECK(contains(out, "[WARN] " GS_UNIT_ACTIVATE " is not installed: nothing brings the GPUs up at boot"),
		      "installed host: a missing unit is a warning: %s", out);
	free(out);

	/* And with a record that names no features, the record lines are back. The host keeps its console (display=boot-gpu: off is the default since D147). */
	doctor_opts.display = GS_DISPLAY_BOOT_GPU;
	doctor_opts.display_set = 1;
	writef(record, "kernel=6.8.0\n");
	run_host(doctor_host, &out);
	CHECK(contains(out, "[WARN] host console: unknown whether its modules are installed. Run: sudo geforce-sriov rebuild"),
	      "installed host with an old record: the display line stays: %s", out);
	free(out);

	/* install alone: one closing block, which does not send the user to setup. */
	gs_config_defaults(&next_cfg);
	next_from_setup = 0;
	run_host(install_next_host, &out);
	CHECK(contains(out, "Next: reboot. The GPUs start their VFs at boot; then run: sudo geforce-sriov check") &&
	      !contains(out, "geforce-sriov doctor") &&
	      !contains(out, "geforce-sriov setup"), "install alone: its own instructions, no word of setup: %s", out);
	free(out);
	/* install under setup: no instructions; setup's closing lines are the only ones. */
	next_from_setup = 1;
	run_host(install_next_host, &out);
	CHECK(contains(out, "are enabled for the next boot, not started.") && contains(out, "geforce_sriov.skip") &&
	      !contains(out, "Next:") && !contains(out, "After the boot") && !contains(out, "setup"),
	      "install under setup: no closing instructions: %s", out);
	free(out);

	/* uninstall says what it leaves: NVIDIA's host driver package as install extracted it. */
	gs_pathf(state, sizeof(state), "%s/un-state", tmp);
	gs_pathf(p, sizeof(p), "%s/nvidia/580.159.01/kernel", state);
	gs_mkdir_p(p, 0755);
	gs_pathf(manifest, sizeof(manifest), "%s/" GS_MANIFEST_NAME, state);
	writef(manifest, "%s", "");
	gs_pathf(units, sizeof(units), "%s/un-modprobe.d", tmp);
	gs_mkdir_p(units, 0755);
	un_manifest = manifest;
	un_modprobe = units;
	gs_pathf(p, sizeof(p), "kept %s/nvidia/: NVIDIA's host driver package as install extracted it, and the only thing left in %s.",
		 state, state);
	gs_pathf(record, sizeof(record), "`sudo rm -r %s` removes both", state);
	CHECK(run_host(uninstall_files_host, &out) == GS_EXIT_OK && contains(out, p) && contains(out, record),
	      "uninstall names the extraction it leaves, alone in the state directory: %s", out);
	free(out);
	gs_pathf(p, sizeof(p), "%s/nvidia/580.159.01", state);
	CHECK(gs_exists(p), "and leaves it");
	/* With something else left beside it (the activation lock), the command names the folder only. */
	writef(manifest, "%s", "");
	gs_pathf(p, sizeof(p), "%s/" GS_ATTEMPT_NAME, state);
	writef(p, "boot_id=x\n");
	gs_pathf(p, sizeof(p), "delete it with `sudo rm -r %s/nvidia` when you do not need it.", state);
	CHECK(run_host(uninstall_files_host, &out) == GS_EXIT_OK && contains(out, p) && !contains(out, "the only thing left"),
	      "uninstall names the extraction beside other kept files: %s", out);
	free(out);
	/* No extraction: no such line. */
	gs_pathf(p, sizeof(p), "%s/nvidia", state);
	rm_rf(p);
	writef(manifest, "%s", "");
	CHECK(run_host(uninstall_files_host, &out) == GS_EXIT_OK && !contains(out, "install extracted"),
	      "no extraction, no line about it: %s", out);
	free(out);
	/* The version stamp goes with a finished uninstall only: a failed step (a restore, a unit, dkms remove) keeps it. */
	gs_pathf(p, sizeof(p), "%s/" GS_FORMAT_NAME, state);
	writef(p, GS_VERSION "\n");
	gs_format_release(state, GS_EXIT_FAIL);
	CHECK(gs_exists(p), "a failed uninstall keeps the version stamp, so a re-install of this version is not refused");
	gs_format_release(state, GS_EXIT_OK);
	CHECK(!gs_exists(p), "a finished uninstall removes the version stamp");
}

/* A staged host of an older install: the files an uninstall of any version removes, without the stamp of this one. */
static void older_stage(const char *name, char *stage, size_t len, int record, int dkms, int program, int link)
{
	char p[GS_PATH_MAX], wants[GS_PATH_MAX];

	snprintf(stage, len, "%s/%s", tmp, name);
	if (record) {
		char sha[65], rec[256];

		/* A record whose module is still installed with the recorded digest: a restore would have work to do. */
		gs_pathf(p, sizeof(p), "%s/lib/modules/7.0.0/updates/dkms/nvidia.ko", stage);
		writef(p, "patched module\n");
		gs_sha256_buf("patched module\n", 15, sha);
		snprintf(rec, sizeof(rec), "kernel=7.0.0\nmodule_sha256=%s\nmodule_build_id=00\nstock_sha256=00\n", sha);
		gs_pathf(p, sizeof(p), "%s" GS_DRIVER_BUILD, stage);
		writef(p, "%s", rec);
	}
	if (dkms) {
		gs_pathf(p, sizeof(p), "%s/var/lib/dkms/" GS_DKMS_NAME "/0.3.0", stage);
		gs_mkdir_p(p, 0755);
	}
	if (program) {
		gs_pathf(p, sizeof(p), "%s/usr/bin/geforce-sriov", stage);
		writef(p, "#!/bin/sh\n");
		gs_pathf(p, sizeof(p), "%s/var/lib/geforce-sriov", stage);
		gs_mkdir_p(p, 0755);
		manifest_add_file(stage, "/usr/bin/geforce-sriov");
	}
	if (link) {
		gs_pathf(p, sizeof(p), "%s" GS_UNIT_WANTS_LIVEPATCH, stage);
		gs_pathf(wants, sizeof(wants), "%s/etc/systemd/system/sysinit.target.wants", stage);
		gs_mkdir_p(wants, 0755);
		link_to("../" GS_UNIT_LIVEPATCH, p);
	}
}

/* install over a host that another version installed stops before any write; the same version, and a host the uninstall emptied, do not. */
static void test_older_install(void)
{
	char stage[GS_PATH_MAX], p[GS_PATH_MAX], wants[GS_PATH_MAX], *out, *text;
	const char *args[] = { "install", "--destdir", stage, "--source", srcdir, "--prefix", "/usr", NULL };
	static const struct { const char *name; int record, dkms, program, link; const char *what; } signs[] = {
		{ "old-all", 1, 1, 1, 1, "a host as 0.3.0 left it" },
		{ "old-disabled", 1, 1, 1, 0, "units disabled by hand: the record, DKMS and the program remain" },
		{ "old-record", 1, 0, 0, 0, "the build record alone" },
		{ "old-dkms", 0, 1, 0, 0, "the DKMS registration alone" },
		{ "old-program", 0, 0, 1, 0, "the installed program alone" },
		{ "old-link", 0, 0, 0, 1, "the enabled boot unit alone" },
	};

	for (size_t i = 0; i < sizeof(signs) / sizeof(signs[0]); i++) {
		older_stage(signs[i].name, stage, sizeof(stage), signs[i].record, signs[i].dkms, signs[i].program, signs[i].link);
		CHECK(run_cli(&out, NULL, args) == GS_EXIT_REFUSED &&
		      contains(out, "refused, nothing changed: another version of geforce-sriov than " GS_VERSION " is installed") &&
		      contains(out, "Run the installed version's `sudo geforce-sriov uninstall`") &&
		      contains(out, "reboot the machine, then run this install again"),
		      "%s: refused with the one instruction: %s", signs[i].what, out);
		free(out);
		gs_pathf(p, sizeof(p), "%s" GS_FORMAT_PATH, stage);
		CHECK(!gs_exists(p), "%s: no stamp written", signs[i].what);
		gs_pathf(p, sizeof(p), "%s/usr/bin/geforce-sriov-patch", stage);
		CHECK(!gs_exists(p), "%s: nothing installed", signs[i].what);
		gs_pathf(p, sizeof(p), "%s/usr/share/geforce-sriov/config.example", stage);
		CHECK(!gs_exists(p), "%s: no file written", signs[i].what);
	}
	/* setup stops the same way, before any step runs. */
	{
		struct gs_install_opts so;
		char cfg[GS_PATH_MAX];

		older_stage("old-setup", stage, sizeof(stage), 1, 1, 1, 0);
		gs_pathf(cfg, sizeof(cfg), "%s/no-config", stage);
		gs_pathf(setup_log, sizeof(setup_log), "%s/setup.log", stage);
		setup_write_config = cfg;
		setup_opts(&so, NULL);
		CHECK(run_setup(stage, NULL, &so, 0, cfg, stage, &out) == GS_EXIT_REFUSED &&
		      contains(out, "refused, nothing changed: another version of geforce-sriov than " GS_VERSION " is installed") &&
		      contains(out, "reboot the machine, then run this install again"), "setup: refused: %s", out);
		CHECK(!slurp(setup_log), "setup: no step ran");
		free(out);
		/* Without DESTDIR the host's own root is read: a record under it refuses the same way. */
		CHECK(run_setup(stage, NULL, &so, 0, cfg, NULL, &out) == GS_EXIT_REFUSED &&
		      contains(out, "refused, nothing changed: another version of geforce-sriov"), "setup, live root: refused: %s", out);
		free(out);
	}
	/*
	 * A record that outlives a finished uninstall (the kernel was purged, or NVIDIA's module was replaced) is no sign:
	 * its restore had nothing to do. install goes through.
	 */
	older_stage("record-purged", stage, sizeof(stage), 1, 0, 0, 0);
	gs_pathf(p, sizeof(p), "%s/lib/modules/7.0.0/updates/dkms/nvidia.ko", stage);
	unlink(p);
	CHECK(run_cli(&out, NULL, args) == GS_EXIT_OK && contains(out, "staged below"),
	      "a record of a purged kernel does not stop the install: %s", out);
	free(out);
	older_stage("record-replaced", stage, sizeof(stage), 1, 0, 0, 0);
	gs_pathf(p, sizeof(p), "%s/lib/modules/7.0.0/updates/dkms/nvidia.ko", stage);
	writef(p, "NVIDIA's own module, reinstalled\n");
	CHECK(run_cli(&out, NULL, args) == GS_EXIT_OK && contains(out, "staged below"),
	      "a record of a module that was replaced does not stop the install: %s", out);
	free(out);
	older_stage("record-archived", stage, sizeof(stage), 0, 0, 0, 0);
	gs_pathf(p, sizeof(p), "%s/var/lib/geforce-sriov/driver-builds/6.8.0-old", stage);
	writef(p, "kernel=6.8.0-old\nmodule_sha256=00\nmodule_build_id=00\nstock_sha256=00\n");
	CHECK(run_cli(&out, NULL, args) == GS_EXIT_OK && contains(out, "staged below"),
	      "an archived record of a kernel that is gone does not stop the install: %s", out);
	free(out);

	/* The way out is printed when the installed program is gone, and not when it is there. */
	older_stage("old-gone", stage, sizeof(stage), 1, 1, 0, 1);
	CHECK(run_cli(&out, NULL, args) == GS_EXIT_REFUSED && contains(out, "If that program is gone") &&
	      contains(out, "dkms remove " GS_DKMS_NAME "/0.3.0 --all") && contains(out, "systemctl disable " GS_UNIT_LIVEPATCH) &&
	      contains(out, "--restore --kernel 7.0.0"), "the manual way out: %s", out);
	free(out);
	older_stage("old-here", stage, sizeof(stage), 1, 1, 1, 1);
	CHECK(run_cli(&out, NULL, args) == GS_EXIT_REFUSED && !contains(out, "If that program is gone"),
	      "no manual lines while the installed program is there: %s", out);
	free(out);

	/* A long --prefix with every sign does not overrun the evidence buffer. */
	{
		char longp[GS_PATH_MAX], rel[1200] = "", bin[GS_PATH_MAX];
		const char *largs[] = { "install", "--destdir", stage, "--source", srcdir, "--prefix", rel, NULL };

		for (int k = 0; k < 40; k++)
			strcat(rel, "/abcdefghijklmnopqrstuvwxyz");
		older_stage("old-long", stage, sizeof(stage), 1, 1, 0, 1);
		gs_pathf(bin, sizeof(bin), "%s%s/bin", stage, rel);
		gs_mkdir_p(bin, 0755);
		gs_pathf(longp, sizeof(longp), "%s/geforce-sriov", bin);
		writef(longp, "#!/bin/sh\n");
		manifest_add_file(stage, longp + strlen(stage));
		CHECK(run_cli(&out, NULL, largs) == GS_EXIT_REFUSED && contains(out, "refused, nothing changed"),
		      "a long prefix with every sign is refused without overrunning: %s", out);
		free(out);
	}

	/* The stamp names another version: refused, and the version is named. */
	older_stage("other-version", stage, sizeof(stage), 1, 1, 1, 0);
	gs_pathf(p, sizeof(p), "%s" GS_FORMAT_PATH, stage);
	writef(p, "0.0.1\n");
	CHECK(run_cli(&out, NULL, args) == GS_EXIT_REFUSED && contains(out, "version 0.0.1: "), "another version's stamp: %s", out);
	free(out);

	/*
	 * What an uninstall of any version leaves on purpose is not a sign: the config, the manifest listing it and an edited unit,
	 * the activation lock, NVIDIA's extracted package, and
	 * a stale /run marker. The install goes through and writes the stamp.
	 */
	snprintf(stage, sizeof(stage), "%s/after-uninstall", tmp);
	gs_pathf(p, sizeof(p), "%s/etc/geforce-sriov/config", stage);
	writef(p, "bdfs=0000:03:00.0\ndisplay=boot-gpu\n");
	gs_pathf(p, sizeof(p), "%s/etc/systemd/system/" GS_UNIT_ACTIVATE, stage);
	writef(p, "[Unit]\nDescription=edited by the user\n");
	gs_pathf(p, sizeof(p), "%s" GS_ATTEMPT_MARKER, stage);
	writef(p, "boot_id=x\n");
	gs_pathf(p, sizeof(p), "%s" GS_STATE_DIR "/nvidia/x", stage);
	writef(p, "x\n");
	manifest_add_file(stage, "/etc/geforce-sriov/config");
	manifest_add_file(stage, "/etc/systemd/system/" GS_UNIT_ACTIVATE);
	CHECK(run_cli(&out, NULL, args) == GS_EXIT_OK && contains(out, "staged below"),
	      "after an uninstall that kept its config: %s", out);
	free(out);
	gs_pathf(p, sizeof(p), "%s" GS_FORMAT_PATH, stage);
	text = slurp(p);
	CHECK(text && strcmp(text, GS_VERSION "\n") == 0, "the stamp names this version: %s", text ? text : "(none)");
	free(text);

	/* An edited program that the uninstall kept on purpose (still in the kept manifest) is no sign. */
	older_stage("kept-program", stage, sizeof(stage), 0, 0, 1, 0);
	gs_pathf(p, sizeof(p), "%s/usr/bin/geforce-sriov", stage);
	writef(p, "#!/bin/sh\n# edited by the user\n");
	CHECK(run_cli(&out, NULL, args) == GS_EXIT_OK && contains(out, "staged below"),
	      "a kept, edited program does not stop the install: %s", out);
	free(out);

	/* The same version again: nothing stops it, whatever it left (record, DKMS registration, program, enabled unit). */
	gs_pathf(p, sizeof(p), "%s/var/lib/dkms/" GS_DKMS_NAME "/" GS_VERSION, stage);
	gs_mkdir_p(p, 0755);
	gs_pathf(p, sizeof(p), "%s" GS_DRIVER_BUILD, stage);
	writef(p, "kernel=7.0.0\nmodule_sha256=00\nmodule_build_id=00\nstock_sha256=00\n");
	gs_pathf(p, sizeof(p), "%s" GS_UNIT_WANTS_LIVEPATCH, stage);
	gs_pathf(wants, sizeof(wants), "%s/etc/systemd/system/sysinit.target.wants", stage);
	gs_mkdir_p(wants, 0755);
	link_to("../" GS_UNIT_LIVEPATCH, p);
	gs_pathf(p, sizeof(p), "%s/usr/bin/geforce-sriov", stage);
	CHECK(gs_exists(p), "the program of the first install is there");
	CHECK(run_cli(&out, NULL, args) == GS_EXIT_OK && contains(out, "staged below") && !contains(out, "refused"),
	      "install again over the same version: %s", out);
	free(out);

	/* A plain staged install writes below DESTDIR only, and the manifest and the stamp are there. */
	snprintf(stage, sizeof(stage), "%s/stage-plain", tmp);
	stage_install(&out, stage);
	CHECK(contains(out, "staged below"), "a staged install stops at the staging boundary: %s", out);
	gs_pathf(p, sizeof(p), "%s/var/lib/geforce-sriov/installed-files", stage);
	CHECK(gs_exists(p), "the manifest is written below DESTDIR");
	gs_pathf(p, sizeof(p), "%s" GS_FORMAT_PATH, stage);
	CHECK(gs_exists(p), "the stamp is written below DESTDIR");
	gs_pathf(p, sizeof(p), "%s/usr/bin/geforce-sriov", stage);
	CHECK(gs_exists(p), "the binary is staged below DESTDIR");
	free(out);
}

/* ---- the kernel hook ---------------------------------------------------- */

static struct gs_diag_opts hook_status_opts;
static int hook_status_host(void)
{
	return gs_cmd_status(&hook_status_opts);
}

/*
 * install puts the hook where the distribution runs its kernel hooks (the image's and the headers'),
 * only on a host that has those directories; uninstall removes it through the manifest; status
 * reports a kernel whose automatic build failed, with the command that fixes it.
 */
static void test_kernel_hook(void)
{
	char stage[GS_PATH_MAX], p[GS_PATH_MAX], q[GS_PATH_MAX], manifest[GS_PATH_MAX], modprobe[GS_PATH_MAX], sha[65];
	char root[GS_PATH_MAX], cfg[GS_PATH_MAX], marks[GS_PATH_MAX], *out, *text;
	static const char *const dirs[] = { "etc/kernel/postinst.d", "etc/kernel/header_postinst.d" };
	struct stat st;
	FILE *f;

	/* A Debian-style host: both directories exist, so both get the hook. */
	snprintf(stage, sizeof(stage), "%s/stage-hook", tmp);
	for (size_t i = 0; i < 2; i++) {
		gs_pathf(p, sizeof(p), "%s/%s", stage, dirs[i]);
		gs_mkdir_p(p, 0755);
	}
	gs_pathf(p, sizeof(p), "%s/etc/apt/apt.conf.d", stage);
	gs_mkdir_p(p, 0755);
	stage_install(&out, stage);
	CHECK(contains(out, "kernel hook: a kernel update builds NVIDIA's module for the new kernel itself") &&
	      !contains(out, "this host has no /etc/kernel/postinst.d"), "install says the hook is in place: %s", out);
	CHECK(contains(out, "headers that apt installs after their kernel make the missing build too"), "install says the apt snippet is in place: %s", out);
	free(out);
	for (size_t i = 0; i < 2; i++) {
		gs_pathf(p, sizeof(p), "%s/%s/geforce-sriov", stage, dirs[i]);
		text = slurp(p);
		CHECK(text && !stat(p, &st) && (st.st_mode & 0777) == 0755, "the hook in %s is executable", dirs[i]);
		CHECK(text && contains(text, "cli=/usr/bin/geforce-sriov\n") && contains(text, "state=/var/lib/geforce-sriov\n") &&
		      contains(text, "rebuild --kernel \"$kernel\"") && !contains(text, "@BINDIR@") && !contains(text, "@STATE@") &&
		      !contains(text, "@VERSION@"), "the hook in %s is rendered for the install", dirs[i]);
		free(text);
	}
	gs_pathf(p, sizeof(p), "%s" GS_MANIFEST, stage);
	text = slurp(p);
	CHECK(text && contains(text, " /etc/kernel/postinst.d/geforce-sriov\n") &&
	      contains(text, " /etc/kernel/header_postinst.d/geforce-sriov\n"), "the manifest owns both hooks: %s", text ? text : "");
	CHECK(text && contains(text, " /etc/apt/apt.conf.d/99geforce-sriov\n"), "the manifest owns the apt snippet: %s", text ? text : "");
	free(text);
	gs_pathf(p, sizeof(p), "%s/etc/apt/apt.conf.d/99geforce-sriov", stage);
	text = slurp(p);
	CHECK(text && !stat(p, &st) && (st.st_mode & 0777) == 0644 && contains(text, "DPkg::Post-Invoke") &&
	      contains(text, "/etc/kernel/postinst.d/geforce-sriov --retry") && contains(text, "|| true"),
	      "the apt snippet runs the hook with --retry after dpkg and never fails apt: %s", text ? text : "");
	free(text);

	/* uninstall removes what the manifest lists: here a manifest of the staged copies, so that only they go. */
	gs_pathf(manifest, sizeof(manifest), "%s/hook-manifest", tmp);
	gs_pathf(modprobe, sizeof(modprobe), "%s/hook-modprobe.d", tmp);
	gs_mkdir_p(modprobe, 0755);
	f = fopen(manifest, "w");
	if (!f)
		die(manifest);
	for (size_t i = 0; i < 3; i++) {
		gs_pathf(p, sizeof(p), "%s/%s", stage, i < 2 ? dirs[i] : "etc/apt/apt.conf.d/99geforce-sriov");
		if (i < 2)
			strncat(p, "/geforce-sriov", sizeof(p) - strlen(p) - 1);
		if (gs_sha256_file(p, sha))
			die(p);
		fprintf(f, "f %s %s\n", sha, p);
	}
	fclose(f);
	fflush(stdout);
	CHECK(gs_uninstall_files(manifest, modprobe, NULL) == GS_EXIT_OK, "uninstall of the hooks succeeds");
	for (size_t i = 0; i < 2; i++) {
		gs_pathf(p, sizeof(p), "%s/%s/geforce-sriov", stage, dirs[i]);
		CHECK(!gs_exists(p), "uninstall removed the hook in %s", dirs[i]);
		gs_pathf(p, sizeof(p), "%s/%s", stage, dirs[i]);
		CHECK(gs_exists(p), "and left the distribution's directory %s", dirs[i]);
	}
	gs_pathf(p, sizeof(p), "%s/etc/apt/apt.conf.d/99geforce-sriov", stage);
	CHECK(!gs_exists(p), "uninstall removed the apt snippet");
	gs_pathf(p, sizeof(p), "%s/etc/apt/apt.conf.d", stage);
	CHECK(gs_exists(p), "and left apt's directory");

	/* A host without those directories gets no hook, and is told what to run instead. */
	snprintf(stage, sizeof(stage), "%s/stage-nohook", tmp);
	stage_install(&out, stage);
	CHECK(contains(out, "kernel hook: this host has no /etc/kernel/postinst.d, so after a kernel update run "
			    "`sudo geforce-sriov rebuild` for the new kernel") &&
	      !contains(out, "builds NVIDIA's module for the new kernel itself"), "no hook directory: said: %s", out);
	free(out);
	gs_pathf(p, sizeof(p), "%s/etc/kernel", stage);
	CHECK(!gs_exists(p), "and nothing is created there");

	/* --driver=skip leaves no build record: the hook is installed and does nothing, and install says so. */
	snprintf(stage, sizeof(stage), "%s/stage-hook-skip", tmp);
	for (size_t i = 0; i < 2; i++) {
		gs_pathf(p, sizeof(p), "%s/%s", stage, dirs[i]);
		gs_mkdir_p(p, 0755);
	}
	{
		const char *args[] = { "install", "--destdir", stage, "--source", srcdir, "--prefix", "/usr", "--skip-driver", NULL };

		CHECK(run_cli(&out, NULL, args) == GS_EXIT_OK && contains(out, "kernel hook: --skip-driver leaves no build record, so the hook does nothing") &&
		      !contains(out, "builds NVIDIA's module for the new kernel itself"), "--skip-driver: the hook is not announced as building: %s", out);
		free(out);
	}

	/* status: a kernel whose automatic build failed is named with the command that fixes it. */
	fixture("hook-status", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	gs_pathf(cfg, sizeof(cfg), "%s/config", root);
	writef(cfg, "bdfs=0000:03:00.0\n");
	gs_pathf(marks, sizeof(marks), "%s/kernel-hook-failed", root);
	memset(&hook_status_opts, 0, sizeof(hook_status_opts));
	hook_status_opts.sysroot = root;
	hook_status_opts.config_path = cfg;
	hook_status_opts.kernel_hook_dir = marks;
	run_host(hook_status_host, &out);
	CHECK(!contains(out, "kernel hook:"), "no failure reported: nothing is said: %s", out);
	free(out);
	gs_pathf(q, sizeof(q), "%s/7.0.99-1-pve", marks);
	writef(q, "exit 3 at 2026-11-12 10:00:00; see /var/lib/geforce-sriov/kernel-hook-logs/7.0.99-1-pve.log\n");
	run_host(hook_status_host, &out);
	CHECK(contains(out, "kernel hook: the automatic build for kernel 7.0.99-1-pve failed (exit 3 at 2026-11-12 10:00:00; see "
			    "/var/lib/geforce-sriov/kernel-hook-logs/7.0.99-1-pve.log). Run: sudo geforce-sriov rebuild --kernel 7.0.99-1-pve"),
	      "a failed automatic build is reported with the fix: %s", out);
	free(out);
}

/* `rebuild` asks for a reboot only for the running kernel; a kernel that is not running has its build ready for the boot that uses it. */
static void test_rebuild_done_text(void)
{
	char text[512];

	gs_rebuild_done_text("7.0.14-16-pve", "7.0.14-16-pve", text, sizeof(text));
	CHECK(contains(text, "for 7.0.14-16-pve are now the build") && contains(text, "Next: reboot. The GPUs start their VFs at boot"),
	      "the running kernel: the reboot is asked: %s", text);
	gs_rebuild_done_text("7.0.14-12-pve", "7.0.14-16-pve", text, sizeof(text));
	CHECK(contains(text, "for 7.0.14-12-pve are now the build") && contains(text, "it is used when the machine boots that kernel") &&
	      contains(text, "The running kernel (7.0.14-16-pve) is not changed") && !contains(text, "reboot"),
	      "another kernel: ready for its boot, no reboot: %s", text);
	gs_rebuild_done_text("7.0.14-12-pve", "", text, sizeof(text));
	CHECK(contains(text, "The running kernel (unknown) is not changed") && !contains(text, "reboot the machine"),
	      "the running kernel unknown: no reboot: %s", text);
}

/*
 * Hosts whose kernel packages run no postinst.d hook: kernel-install (Fedora, openSUSE, any systemd host) gets a plugin, pacman (Arch) a
 * hook, each only where its directory exists; both call the hook script, installed beside the program. A host with postinst.d keeps its
 * hook and gets no plugin. uninstall removes them through the manifest.
 */
static void test_kernel_install_pacman(void)
{
	char stage[GS_PATH_MAX], p[GS_PATH_MAX], man[GS_PATH_MAX], modprobe[GS_PATH_MAX], sha[65], *out, *text;
	static const char *const files[] = { "/etc/kernel/install.d/90-geforce-sriov.install", "/usr/bin/geforce-sriov-kernel-hook",
					     "/etc/pacman.d/hooks/90-geforce-sriov.hook" };
	struct stat st;
	FILE *f;

	/* A host with kernel-install and no postinst.d. */
	snprintf(stage, sizeof(stage), "%s/stage-kinstall", tmp);
	gs_pathf(p, sizeof(p), "%s/usr/lib/kernel/install.d", stage);
	gs_mkdir_p(p, 0755);
	stage_install(&out, stage);
	CHECK(contains(out, "kernel-install plugin /etc/kernel/install.d/90-geforce-sriov.install") &&
	      !contains(out, "this host has no /etc/kernel/postinst.d") && !contains(out, "pacman builds"),
	      "kernel-install host: install says the plugin is in place: %s", out);
	free(out);
	gs_pathf(p, sizeof(p), "%s%s", stage, files[0]);
	text = slurp(p);
	CHECK(text && !stat(p, &st) && (st.st_mode & 0777) == 0755 && contains(text, "hook=/usr/bin/geforce-sriov-kernel-hook\n") &&
	      contains(text, "[ \"${1:-}\" = add ] || exit 0") && !contains(text, "@BINDIR@") && !contains(text, "@VERSION@"),
	      "the plugin is executable, runs the hook for add only and is rendered: %s", text ? text : "");
	free(text);
	gs_pathf(p, sizeof(p), "%s%s", stage, files[1]);
	text = slurp(p);
	CHECK(text && !stat(p, &st) && (st.st_mode & 0777) == 0755 && contains(text, "cli=/usr/bin/geforce-sriov\n") && !contains(text, "@BINDIR@"),
	      "the hook script is installed beside the program, rendered: %s", text ? text : "");
	free(text);
	gs_pathf(p, sizeof(p), "%s/etc/pacman.d", stage);
	CHECK(!gs_exists(p), "and no pacman hook or directory is made");
	gs_pathf(p, sizeof(p), "%s" GS_MANIFEST, stage);
	text = slurp(p);
	CHECK(text && contains(text, " /etc/kernel/install.d/90-geforce-sriov.install\n") && contains(text, " /usr/bin/geforce-sriov-kernel-hook\n"),
	      "the manifest owns the plugin and the hook script: %s", text ? text : "");
	free(text);

	/* A host with pacman. */
	snprintf(stage, sizeof(stage), "%s/stage-pacman", tmp);
	gs_pathf(p, sizeof(p), "%s/etc/pacman.d", stage);
	gs_mkdir_p(p, 0755);
	stage_install(&out, stage);
	CHECK(contains(out, "pacman builds NVIDIA's module for every installed kernel that has headers and no build yet (/etc/pacman.d/hooks/90-geforce-sriov.hook)") &&
	      !contains(out, "kernel-install plugin"), "pacman host: install says the hook is in place: %s", out);
	free(out);
	gs_pathf(p, sizeof(p), "%s%s", stage, files[2]);
	text = slurp(p);
	CHECK(text && !stat(p, &st) && (st.st_mode & 0777) == 0644 && contains(text, "\nWhen = PostTransaction\n") &&
	      contains(text, "\nExec = /usr/bin/geforce-sriov-kernel-hook --retry\n") && contains(text, "\nTarget = usr/lib/modules/*/build/include/\n") &&
	      contains(text, "\nTarget = usr/lib/modules/*/modules.order\n") && !contains(text, "@BINDIR@"),
	      "the pacman hook runs the hook script after the transaction on kernel and header paths: %s", text ? text : "");
	free(text);
	gs_pathf(p, sizeof(p), "%s/etc/kernel/install.d", stage);
	CHECK(!gs_exists(p), "and no kernel-install plugin is made");

	/* postinst.d wins: a host that has it keeps its hook and gets no plugin. */
	snprintf(stage, sizeof(stage), "%s/stage-kinstall-apt", tmp);
	gs_pathf(p, sizeof(p), "%s/usr/lib/kernel/install.d", stage);
	gs_mkdir_p(p, 0755);
	gs_pathf(p, sizeof(p), "%s/etc/kernel/postinst.d", stage);
	gs_mkdir_p(p, 0755);
	stage_install(&out, stage);
	free(out);
	gs_pathf(p, sizeof(p), "%s/etc/kernel/install.d", stage);
	CHECK(!gs_exists(p), "a host with postinst.d gets no kernel-install plugin");

	/* uninstall removes the files the manifest lists (a manifest of the staged copies, so that only they go). */
	snprintf(stage, sizeof(stage), "%s/stage-kinstall", tmp);
	gs_pathf(man, sizeof(man), "%s/ki-manifest", tmp);
	gs_pathf(modprobe, sizeof(modprobe), "%s/ki-modprobe.d", tmp);
	gs_mkdir_p(modprobe, 0755);
	f = fopen(man, "w");
	if (!f)
		die(man);
	for (size_t i = 0; i < 2; i++) {
		gs_pathf(p, sizeof(p), "%s%s", stage, files[i]);
		if (gs_sha256_file(p, sha))
			die(p);
		fprintf(f, "f %s %s\n", sha, p);
	}
	snprintf(stage, sizeof(stage), "%s/stage-pacman", tmp);
	gs_pathf(p, sizeof(p), "%s%s", stage, files[2]);
	if (gs_sha256_file(p, sha))
		die(p);
	fprintf(f, "f %s %s\n", sha, p);
	fclose(f);
	fflush(stdout);
	CHECK(gs_uninstall_files(man, modprobe, NULL) == GS_EXIT_OK, "uninstall of the plugin, the hook script and the pacman hook succeeds");
	snprintf(stage, sizeof(stage), "%s/stage-kinstall", tmp);
	for (size_t i = 0; i < 2; i++) {
		gs_pathf(p, sizeof(p), "%s%s", stage, files[i]);
		CHECK(!gs_exists(p), "uninstall removed %s", files[i]);
	}
	snprintf(stage, sizeof(stage), "%s/stage-pacman", tmp);
	gs_pathf(p, sizeof(p), "%s%s", stage, files[2]);
	CHECK(!gs_exists(p), "uninstall removed %s", files[2]);
}

/*
 * Guest autostart is ordered after activation and never blocked by it. The four triggers that used to stop
 * every guest on the host: activation failed, one VF not ready, no GPU selected, a geforce_sriov.skip boot.
 * systemd is not run here. What decides each case is in the files install writes: the drop-in must not
 * require, its check must not fail the unit, and the finish unit must be bounded and must name both
 * autostart units in Before= (the ordering; the drop-in repeats none of it).
 */
static void test_vm_autostart(void)
{
	static const char *const units[] = { "libvirt-guests.service", "pve-guests.service" };
	char stage[GS_PATH_MAX], p[GS_PATH_MAX], root[GS_PATH_MAX], cfg[GS_PATH_MAX], *out, *text;
	const char *check[] = { "check", "--sysfs-root", root, "--config", cfg, NULL };

	snprintf(stage, sizeof(stage), "%s/stage-vm-autostart", tmp);
	for (size_t i = 0; i < 2; i++) {
		gs_pathf(p, sizeof(p), "%s/usr/lib/systemd/system/%s", stage, units[i]);
		writef(p, "[Service]\nExecStart=/bin/true\n");
	}
	stage_install(&out, stage);
	free(out);
	for (size_t i = 0; i < 2; i++) {
		gs_pathf(p, sizeof(p), "%s/etc/systemd/system/%s.d/geforce-sriov.conf", stage, units[i]);
		text = slurp(p);
		/* Activation failed, or one VF is not ready: the finish unit's Before= orders, and no dependency exists to fail. */
		CHECK(text && !contains(text, "\nAfter=") && !contains(text, "[Unit]"), "%s: the ordering is the finish unit's own Before=: %s",
		      units[i], text ? text : "(missing)");
		CHECK(text && !contains(text, "\nRequires=") && !contains(text, "\nBindsTo=") &&
		      !contains(text, "\nWants=") && !contains(text, "\nPartOf=") && !contains(text, "\nRequisite="),
		      "%s: no dependency on activation: %s", units[i], text ? text : "(missing)");
		/* Not ready, or no GPU selected: check exits non-zero, and the leading '-' ignores that. */
		CHECK(text && contains(text, "\nExecStartPre=-/usr/bin/geforce-sriov check\n") &&
		      !contains(text, "\nExecStartPre=/"), "%s: the check cannot fail the unit: %s", units[i],
		      text ? text : "(missing)");
		free(text);
	}
	/* A skip boot or a host without config skips the activation units; ordering on a skipped unit orders nothing. */
	gs_pathf(p, sizeof(p), "%s/etc/systemd/system/" GS_UNIT_ACTIVATE_FINISH, stage);
	text = slurp(p);
	CHECK(text && contains(text, "\nBefore=display-manager.service libvirt-guests.service pve-guests.service nvidia-persistenced.service\n") &&
	      contains(text, "\nConditionKernelCommandLine=!geforce_sriov.skip\n") &&
	      contains(text, "\nConditionPathExists=/etc/geforce-sriov/config\n"),
	      "the finish unit orders before autostart and is skipped on a skip boot: %s", text ? text : "(missing)");
	/* Autostart can wait for activation only as long as the unit may run. */
	CHECK(text && contains(text, "\nTimeoutStartSec=") && !contains(text, "TimeoutStartSec=0") &&
	      !contains(text, "TimeoutStartSec=infinity") && !contains(text, "@START_TIMEOUT@"),
	      "the finish unit has a finite start timeout: %s", text ? text : "(missing)");
	free(text);
	/* D165: a Proxmox host whose cards have no frame-rate cap of their own gets no keeper units. */
	gs_pathf(p, sizeof(p), "%s/etc/systemd/system/" GS_UNIT_RETYPE_PATH, stage);
	CHECK(!gs_exists(p), "no cap: no keeper units on a Proxmox host");
	/* No GPU selected: check refuses, which the drop-in tolerates. */
	fixture("vm-autostart-nogpu", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	gs_pathf(cfg, sizeof(cfg), "%s/config", root);
	writef(cfg, "vfs=2\n");
	CHECK(run_cli(&out, NULL, check) != 0, "check with no GPU selected is not ready: %s", out);
	free(out);
}

/*
 * A display card makes the display manager wait for a successful activation: a manager that starts after a failed one only crashes X
 * until systemd gives up. Without a display card the file goes, so a compute host's manager never depends on activation. A staged
 * install reads no card, so display=boot-gpu (the boot GPU only, D179) is judged on the target host and stages no drop-in; the drop-in's
 * text is judged from its template.
 */
static void test_display_manager_dropin(void)
{
	char stage[GS_PATH_MAX], p[GS_PATH_MAX], prevp[GS_PATH_MAX], tpl[GS_PATH_MAX], *out, *text;
	const char *on[] = { "install", "--destdir", stage, "--source", srcdir, "--prefix", "/usr", "--display=boot-gpu", NULL };
	const char *nodesk[] = { "install", "--destdir", stage, "--source", srcdir, "--prefix", "/usr", "--display=boot-gpu", "--host-desktop=off", NULL };
	const char *off[] = { "install", "--destdir", stage, "--source", srcdir, "--prefix", "/usr", "--display=off", NULL };

	gs_pathf(tpl, sizeof(tpl), "%s/systemd/geforce-sriov-display-manager.conf.in", srcdir);
	text = slurp(tpl);
	CHECK(text && contains(text, "\nAfter=geforce-sriov-activate-finish.service\n") &&
	      contains(text, "\nExecCondition=/bin/sh -c '! test -e @STATE@/" GS_ATTEMPT_NAME "'\n") && !contains(text, "is-failed") &&
	      !contains(text, "\nRequires=") && !contains(text, "\nBindsTo=") && !contains(text, "\nWants=") && !contains(text, "\nPartOf="),
	      "the display manager waits for the activation lock and cannot be pulled down by it: %s", text ? text : "(missing)");
	/*
	 * Failure named: a failed boot activation left the unit failed, and the display manager stayed off after `activate` had recovered the
	 * GPUs. The gate is the lock, not the unit's state: it skips the start only while the lock exists. Run the command with the state
	 * directory under the test's own.
	 */
	{
		const char *ec = text ? strstr(text, "\nExecCondition=") : NULL;
		const char *at = ec ? strstr(ec, "@STATE@") : NULL;
		char dir[GS_PATH_MAX], lock[GS_PATH_MAX], cmd[3 * GS_PATH_MAX], mk[GS_PATH_MAX + 16];

		snprintf(dir, sizeof(dir), "%s/dm-gate", tmp);
		gs_pathf(lock, sizeof(lock), "%s/" GS_ATTEMPT_NAME, dir);
		snprintf(mk, sizeof(mk), "mkdir -p %s", dir);
		CHECK(at != NULL && system(mk) == 0, "the gate names the state directory");
		if (at) {
			snprintf(cmd, sizeof(cmd), "%.*s%s%s", (int)(at - (ec + 15)), ec + 15, dir, at + strlen("@STATE@"));
			*strchr(cmd, '\n') = '\0';
			CHECK(system(cmd) == 0, "no lock: the display manager may start: %s", cmd);
			writef(lock, "boot_id=x\nstep=activate\n");
			CHECK(system(cmd) != 0, "a lock: the display manager is skipped");
		}
	}
	free(text);

	snprintf(stage, sizeof(stage), "%s/stage-dm-dropin", tmp);
	gs_pathf(p, sizeof(p), "%s/etc/systemd/system/display-manager.service.d/geforce-sriov.conf", stage);
	gs_pathf(prevp, sizeof(prevp), "%s%s" GS_PREV_SUFFIX, stage, GS_CONFIG_PATH);
	CHECK(run_cli(&out, NULL, on) == GS_EXIT_OK && contains(out, "staging: display=boot-gpu is judged on the target host"),
	      "staged install with display=boot-gpu: %s", out);
	free(out);
	CHECK(!gs_exists(p), "a staged display=boot-gpu stages no drop-in: the target host judges the boot GPU");
	CHECK(run_cli(&out, NULL, nodesk) == GS_EXIT_OK, "staged install with host_desktop=off: %s", out);
	free(out);
	CHECK(!gs_exists(p), "host_desktop=off: the display manager does not wait for activation");
	/* Failure named: a second install that changes the config left config.gs-prev (the old inode) beside it, and uninstall never removes it. */
	CHECK(!gs_exists(prevp), "uninstall left config.gs-prev behind: install kept the old config's hard link after a finished run");
	CHECK(run_cli(&out, NULL, off) == GS_EXIT_OK, "staged install without the display build: %s", out);
	free(out);
	CHECK(!gs_exists(p), "no display build: the display manager does not wait for activation");
}

/* The unload of nvidia_vgpu_vfio and nvidia, against the simulated host: 0 when both were refused. */
static int vf_guard_host(void)
{
	struct gs_host h = sim_host();
	char why[256];
	int a = gs_module_unload(&h, "nvidia_vgpu_vfio", why, sizeof(why)), b;

	printf("%s\n", a ? why : "");
	b = gs_module_unload(&h, "nvidia", why, sizeof(why));
	printf("%s\n", b ? why : "");
	return a == 0 || b == 0;
}

/*
 * Failure named: rmmod of nvidia_vgpu_vfio with VFs configured is a kernel Oops (NULL dereference in its remove, measured with 4 VFs, the
 * host rebooted). Every unload goes through gs_module_unload: with sriov_numvfs=4 nothing is rmmod'ed, with 0 it is.
 */
static void test_unload_with_vfs(void)
{
	char root[GS_PATH_MAX], *out, *log;

	act_host("vf-guard", &topo_default, gpu_ada, 0, NULL, root, sizeof(root));
	sim_module("nvidia_vgpu_vfio");
	sim_writef("bus/pci/devices/0000:03:00.0/sriov_numvfs", "4\n");
	CHECK(run_host(vf_guard_host, &out) == 0 && contains(out, "is not unloaded while a GPU has VFs (0000:03:00.0 has sriov_numvfs=4)"),
	      "numvfs=4: both unloads are refused with the card named: %s", out);
	free(out);
	log = sim_text("sim.log");
	CHECK(!log || !contains(log, "rmmod"), "numvfs=4: nothing is rmmod'ed: %s", log ? log : "");
	free(log);
	CHECK(sim_exists("module/nvidia_vgpu_vfio") && sim_exists("module/nvidia"), "numvfs=4: both modules are still loaded");
	sim_writef("bus/pci/devices/0000:03:00.0/sriov_numvfs", "0\n");
	run_host(vf_guard_host, &out);
	free(out);
	log = sim_text("sim.log");
	CHECK(log && contains(log, "rmmod nvidia_vgpu_vfio") && contains(log, "rmmod nvidia"), "numvfs=0: the modules are unloaded: %s", log ? log : "");
	free(log);
}

/*
 * Failure named: a Blackwell boot display GPU that is not selected (the proprietary flavor cannot start it) made the host write NVIDIA's X
 * configuration and the display-manager drop-in for a selected Ada card that draws no desktop; X then probed the released card and the
 * display manager restarted without end. Install and dm_resume ask one predicate: a selected card that is the boot display.
 */
static void test_selected_desktop_card(void)
{
	static const struct fx_fn gpu_blackwell_boot[] = {
		{ "0000:04:00.0", "2d04", "030000", "nvidia" },
		{ "0000:04:00.1", "22eb", "040300", "snd_hda_intel" },
		{ NULL, NULL, NULL, NULL }
	};
	char root[GS_PATH_MAX];
	struct gs_config ada_only, both;

	fixture("desktop-card", &topo_default, gpu_ada, 0, NULL, root, sizeof(root));
	make_card(root, &topo_display, gpu_blackwell_boot, 1, NULL);
	/* display=boot-gpu keeps the console on the boot display (off is the default since D147): without it no card draws a desktop at all. */
	config_of(&ada_only, "bdfs=0000:03:00.0\ndisplay=boot-gpu\nhost_desktop=on\n");
	config_of(&both, "bdfs=0000:03:00.0,0000:04:00.0\ndisplay=boot-gpu\nhost_desktop=on\n");
	CHECK(!gs_selected_drives_desktop(root, &ada_only),
	      "Ada selected, the unselected Blackwell card is the boot display: no selected card draws the desktop");
	CHECK(gs_selected_drives_desktop(root, &both), "the boot display card is selected: it draws the desktop");
	both.host_desktop = GS_DESKTOP_OFF;
	CHECK(!gs_selected_drives_desktop(root, &both), "host_desktop=off: no card draws the desktop");
	/*
	 * Failure named: status and the host checks said [FAIL] "host desktop libraries not installed, desktop drawn by the CPU" while install said no
	 * selected GPU is the boot display. All three ask gs_desktop_libs_wanted(); unwanted, the library line says nothing (no line, no FAIL).
	 */
	{
		char line[256], mf[GS_PATH_MAX];

		gs_pathf(mf, sizeof(mf), "%s/no-such-manifest", root);
		both.host_desktop = GS_DESKTOP_ON;
		CHECK(!gs_desktop_libs_wanted(root, &ada_only, 1), "Ada selected, the Blackwell boot display is not: the desktop libraries are not wanted");
		CHECK(gs_desktop_libs_wanted(root, &both, 1) && !gs_desktop_libs_wanted(root, &both, 0), "the boot display selected: wanted only with the display build");
		CHECK(gs_nvlibs_line(&gs_nvset_desktop, mf, gs_desktop_libs_wanted(root, &ada_only, 1), NULL, line, sizeof(line)) == 0 && !line[0],
		      "not wanted and not installed: no line, so no FAIL: %s", line);
		CHECK(gs_nvlibs_line(&gs_nvset_desktop, mf, gs_desktop_libs_wanted(root, &both, 1), NULL, line, sizeof(line)) == -1,
		      "wanted and not installed: still a failure line");
	}
}

/* ---- manifest removal rules ------------------------------------------- */

/* install --dry-run and status name the display state activation produces: display=boot-gpu puts KMS on the boot display GPU only (D179). */
static void test_display_report(void)
{
	char root[GS_PATH_MAX], cfg[GS_PATH_MAX], *out;
	const char *status[] = { "status", "--sysfs-root", root, "--config", cfg, NULL };

	fixture("disp-report", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	gs_pathf(cfg, sizeof(cfg), "%s/config", root);
	writef(cfg, "bdfs=0000:03:00.0\ndisplay=boot-gpu\n");
	run_hostcheck(&out, GS_HOSTCHECK_PRE, root, cfg, NULL);
	CHECK(contains(out, "  host console: off\n"), "install --dry-run, display=boot-gpu on a non-boot card: %s", out);
	free(out);
	run_cli(&out, NULL, status);
	CHECK(contains(out, "\nhost console: off\n"), "status, display=boot-gpu on a non-boot card: %s", out);
	free(out);

	/* The boot display GPU keeps its line. */
	fixture("disp-report-boot", &topo_default, gpu_ampere, 1, NULL, root, sizeof(root));
	gs_pathf(cfg, sizeof(cfg), "%s/config", root);
	writef(cfg, "bdfs=0000:03:00.0\ndisplay=boot-gpu\n");
	run_hostcheck(&out, GS_HOSTCHECK_PRE, root, cfg, NULL);
	CHECK(contains(out, "  host console: on (the boot GPU)\n"),
	      "install --dry-run, display=boot-gpu on the boot display: %s", out);
	/* The display build's inputs are named before install runs, and no longer once they are given. */
	CHECK(contains(out, "[FAIL] 0000:03:00.0 is the boot display GPU, so install builds the modules for the host console") &&
	      contains(out, "--vgpu-bundle PATH: NVIDIA's vGPU software download, for its Linux driver package") &&
	      contains(out, "--nvkms-source PATH: NVIDIA's public kernel module source"), "the checks name the display inputs: %s", out);
	free(out);
	{
		struct gs_diag_opts given = { .companion_file = cfg, .nvkms_source = root };
		struct gs_diag_opts half = { .companion_file = cfg };
		struct gs_diag_opts none = { .display_set = 1, .display = GS_DISPLAY_OFF };
		struct gs_diag_opts cuda = { .display_set = 1, .display = GS_DISPLAY_OFF, .host_cuda_set = 1, .host_cuda = 1 };
		struct gs_diag_opts skip = { .skip_driver = 1 };
		struct gs_diag_opts gone = { .companion_file = "/nonexistent/p.run", .nvkms_source = root };


		run_hostcheck(&out, GS_HOSTCHECK_PRE, root, cfg, &given);
		CHECK(!contains(out, "that\n       build needs two more inputs"), "inputs given: %s", out);
		free(out);
		run_hostcheck(&out, GS_HOSTCHECK_PRE, root, cfg, &half);
		CHECK(contains(out, "--nvkms-source PATH: NVIDIA's public kernel module source") &&
		      !contains(out, "--vgpu-bundle PATH:"), "only the missing input is named: %s", out);
		free(out);
		run_hostcheck(&out, GS_HOSTCHECK_PRE, root, cfg, &none);
		CHECK(!contains(out, "build needs two more inputs") && !contains(out, "host CUDA is selected"),
		      "--no-display needs no input: %s", out);
		free(out);
		run_hostcheck(&out, GS_HOSTCHECK_PRE, root, cfg, &cuda);
		CHECK(contains(out, "[FAIL] host CUDA is selected, and its build needs the Linux driver package"),
		      "host CUDA names its input: %s", out);
		free(out);
		run_hostcheck(&out, GS_HOSTCHECK_PRE, root, cfg, &skip);
		CHECK(!contains(out, "build needs two more inputs"), "--driver=skip builds nothing and needs no input: %s", out);
		free(out);
		run_hostcheck(&out, GS_HOSTCHECK_PRE, root, cfg, &gone);
		CHECK(contains(out, "[FAIL] --linux-driver /nonexistent/p.run does not exist"), "a missing path: %s", out);
	}
	free(out);
	run_cli(&out, NULL, status);
	CHECK(contains(out, "\nhost console: on (the boot GPU)\n"),
	      "status, display=boot-gpu with the boot display: %s", out);
	free(out);
}

/* ---- the KMS rule of gs_display_console() ------------------------------------------------------------ */

static const struct fx_fn gpu_ada_display[] = {
	{ "0000:04:00.0", "2783", "030000", "nvidia" },
	{ "0000:04:00.1", "22bc", "040300", "snd_hda_intel" },
	{ NULL, NULL, NULL, NULL }
};

static struct gs_build_src kms_src;

/* A card for the pure rule: a table entry of the device id, and the boot role. */
static void kms_card_of(struct gs_card *c, unsigned int device, int boot_vga)
{
	memset(c, 0, sizeof(*c));
	c->present = 1;
	c->device = device;
	c->entry = device ? gs_device_lookup(device) : NULL;
	c->boot_vga = boot_vga;
}
static void build_for(struct gs_build_src *src, const char *dir, int display);


/* 1 when the log shows unbindLock taken for bdf before that card's removal: the lock of the removal, not of the re-probe. */
static int kms_removal_lock(const char *log, const char *bdf)
{
	char lock[96], rm[96];
	long l, r;

	snprintf(lock, sizeof(lock), "gpus/%s/unbindLock 1", bdf);
	snprintf(rm, sizeof(rm), "devices/%s/remove 1", bdf);
	l = pos_of(log, lock);
	r = pos_of(log, rm);
	return l >= 0 && r >= 0 && l < r;
}

/*
 * Two selected cards, 0000:03:00.0 (fns03, not the boot display) and the Ampere boot display 0000:04:00.0,
 * activated with display=boot-gpu and, when lab is 1 or extra is not NULL, a build record with
 * display=display_rec and the extra lines. Returns the exit status; the output and the simulator log go to out and log.
 */
static int kms_two(const char *name, const struct fx_fn *fns03, int lab, const char *extra, int display_rec, char **out, char **log)
{
	char root[GS_PATH_MAX], nm[96];
	static const struct fx_topo t4 = { "pci0000:00/0000:00:03.0", "0000:04:00.0" };
	int rc;

	snprintf(nm, sizeof(nm), "%s-%d", name, lab);
	act_host(nm, &topo_default, fns03, 0, NULL, root, sizeof(root));
	make_card(root, &topo_display, gpu_display, 1, NULL);
	set_bridge_windows(root, &topo_display, 18, 1440);
	sim_module("nvidia_modeset");
	sim_module("nvidia_drm");
	sim_writef("module/geforce_sriov/parameters/bdfs", "0000:03:00.0,0000:04:00.0\n");
	add_firmware_fb(root, &t4, "simple-framebuffer.0", "simple-framebuffer");
	add_iomem_fw(root, &t4, 1);
	gs_copy(sim.display_pf, sizeof(sim.display_pf), "0000:04:00.0");
	act_cfg.nbdfs = 2;
	gs_addr_parse("0000:03:00.0", &act_cfg.bdfs[0]);
	gs_addr_parse("0000:04:00.0", &act_cfg.bdfs[1]);
	act_cfg.display = GS_DISPLAY_BOOT_GPU;
	if (extra || lab) {
		build_for(&kms_src, root, display_rec);
		writef(kms_src.record, "kernel=6.8.0\nmodule_build_id=deadbeef01020304\ndisplay=%d\nhost_cuda=0\n%s", display_rec,
		       extra ? extra : "");
		act_opts.build = &kms_src;
	}
	rc = run_host(activate_host, out);
	*log = sim_text("sim.log");
	return rc;
}

/* Which GPUs get KMS: the boot display GPU alone, on every generation, and only with display=boot-gpu (D179). */
static void test_kms_table(void)
{
	static const unsigned int devs[] = { 0x2206, 0x2783, 0x2d04, 0 }; /* Ampere, Ada, Blackwell, a card outside the table */
	struct gs_config off, boot_only, unset;
	struct gs_card c;
	char root[GS_PATH_MAX], cfg[GS_PATH_MAX], *out, *log;

	config_of(&off, "display=off\n");
	config_of(&boot_only, "display=boot-gpu\n");
	config_of(&unset, "");
	/* D147: an unset key is display=off, NVIDIA's vGPU host default. Detects a fresh config that gives the boot display KMS. */
	CHECK(off.display == GS_DISPLAY_OFF && boot_only.display == GS_DISPLAY_BOOT_GPU && unset.display == GS_DISPLAY_OFF, "the configs for the rule");
	for (unsigned int g = 0; g < sizeof(devs) / sizeof(devs[0]); g++) {
		kms_card_of(&c, devs[g], 1);
		CHECK(gs_display_console(&boot_only, &c) == 1 && gs_display_console(&off, &c) == 0 && gs_display_console(&unset, &c) == 0,
		      "%04x boot display: KMS with display=boot-gpu only (D147)", devs[g]);
		for (int boot = 0; boot > -2; boot--) {
			kms_card_of(&c, devs[g], boot);
			CHECK(gs_display_console(&boot_only, &c) == 0 && gs_display_console(&off, &c) == 0,
			      "%04x boot_vga %d: never KMS on a card that is not the boot display (D179)", devs[g], boot);
		}
	}
	CHECK(kms_two("kms-two-default", gpu_ampere, 1, NULL, 1, &out, &log) == GS_EXIT_OK &&
	      contains(log, "gpu_allow=0x400") && !contains(log, "0x300") && kms_removal_lock(log, "0000:03:00.0") == 1,
	      "non-boot selected card got KMS by default and lost its first VF (two cards, display unset): %s", log);
	free(log);
	free(out);
	/* Two cards, boot_vga 1 and 0, without (lab 0) and with (lab 1) a build record: KMS on the boot card only. */
	for (int lab = 0; lab < 2; lab++) {
		CHECK(kms_two("kms-two", gpu_ampere, lab, NULL, 1, &out, &log) == GS_EXIT_OK &&
		      contains(out, "activation finished"), "two cards, lab %d: %s", lab, out);
		CHECK(contains(log, "gpu_allow=0x400") && !contains(log, "0x300"), "the allowlist, lab %d: %s", lab, log);
		CHECK(count_of(out, "firmware framebuffer simple-framebuffer.0 released") == 1,
		      "the firmware framebuffer is released once, for the boot card, lab %d: %s", lab, out);
		CHECK(count_of(log, "R modprobe --ignore-install nvidia_drm modeset=1 fbdev=1 gpu_allow=") == 2 &&
		      count_of(log, "nvidia_drm modeset=1 fbdev=1 gpu_allow=0x400") == 2,
		      "the display stack comes back after the daemons with the same allowlist, lab %d: %s", lab, log);
		/* The non-boot card has no KMS, so it takes unbindLock for its removal. */
		CHECK(kms_removal_lock(log, "0000:03:00.0") == 1 && kms_removal_lock(log, "0000:04:00.0") == 0,
		      "unbindLock of the non-boot card, lab %d: %s", lab, log);
		free(log);
		free(out);
	}

	/* An Ada card that is not the boot display has no KMS (a record with another ada_placement is refused: gs_build_choices_stale()). */
	CHECK(kms_two("kms-ada-nb", gpu_ada, 1, "ada_placement=0\n", 1, &out, &log) == GS_EXIT_OK &&
	      contains(log, "gpu_allow=0x400") && !contains(log, "0x300") && count_of(out, "simple-framebuffer.0 released") == 1,
	      "Ada non-boot: %s", out);
	CHECK(kms_removal_lock(log, "0000:03:00.0") == 1, "Ada non-boot without KMS takes the lock: %s", log);
	free(log);
	free(out);
	/* An Ada boot display keeps KMS: that is what 0.4.0 does. */
	act_host("kms-ada-boot", &topo_display, gpu_ada_display, 1, NULL, root, sizeof(root));
	build_for(&kms_src, root, 1);
	writef(kms_src.record, "kernel=6.8.0\nmodule_build_id=deadbeef01020304\ndisplay=1\nhost_cuda=0\nada_placement=1\n");
	act_opts.build = &kms_src;
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK && contains(out, "firmware framebuffer simple-framebuffer.0 released"),
	      "Ada boot display: %s", out);
	log = sim_text("sim.log");
	CHECK(contains(log, "gpu_allow=0x400"), "Ada boot display keeps KMS: %s", log);
	free(log);
	free(out);

	/* Only a non-boot card selected, and a build without display modules: no refusal, no display load, no release. */
	act_host("kms-nb-only-0", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	build_for(&kms_src, root, 0);
	act_opts.build = &kms_src;
	act_cfg.display = GS_DISPLAY_BOOT_GPU;
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK && contains(out, "activation finished") &&
	      !contains(out, "refused") && !contains(out, "simple-framebuffer.0 released"),
	      "non-boot card only, no display modules: %s", out);
	log = sim_text("sim.log");
	CHECK(!contains(log, "nvidia_drm") && !contains(log, "nvidia_modeset") && !contains(log, "unbind simple") &&
	      kms_removal_lock(log, "0000:03:00.0") == 1,
	      "no display load, and the lock is taken: %s", log);
	free(log);
	free(out);

	/* The same for nvidia_modeset: any NVKMS client (X included) opens a GPU through it, so a wrong list is refused under VFs. */
	CHECK(kms_two("kms-wrong-modeset-allow", gpu_ampere, 1, NULL, 1, &out, &log) == GS_EXIT_OK,
	      "the run that makes the VFs: %s", out);
	free(log);
	free(out);
	sim_writef("module/nvidia_modeset/parameters/gpu_allow", "\n");
	act_opts.boot = 0;
	CHECK(run_host(activate_host, &out) != GS_EXIT_OK &&
	      contains(out, "nvidia_modeset is loaded with gpu_allow=, not gpu_allow=0x400") && contains(out, "reboot the machine"),
	      "a live nvidia_modeset without the allowlist, with VFs: %s", out);
	log = sim_text("sim.log");
	CHECK(count_of(log, "R rmmod nvidia_modeset") == 2 && count_of(log, "R modprobe nvidia_modeset") == 2,
	      "nvidia_modeset is not unloaded or reloaded under the VFs: %s", log);
	free(log);
	free(out);

	/* A wrong live allowlist with VFs present is refused, not reloaded. */
	CHECK(kms_two("kms-wrong-allow", gpu_ampere, 1, NULL, 1, &out, &log) == GS_EXIT_OK,
	      "the run that makes the VFs: %s", out);
	free(log);
	free(out);
	sim_writef("module/nvidia_drm/parameters/gpu_allow", "0x300,0x400\n");
	act_opts.boot = 0;
	CHECK(run_host(activate_host, &out) != GS_EXIT_OK &&
	      contains(out, "gpu_allow=0x300,0x400, not modeset=1 fbdev=1 gpu_allow=0x400"),
	      "a wrong live allowlist with VFs: %s", out);
	log = sim_text("sim.log");
	CHECK(count_of(log, "R rmmod nvidia_drm") == 2 && count_of(log, "R modprobe --ignore-install nvidia_drm") == 2,
	      "nvidia_drm is not unloaded or reloaded under the VFs: %s", log);
	free(log);
	free(out);

	/* The build decision and the reports follow the rule. */
	{
		struct gs_config e;
		char why[256];
		const char *boot_txt = "bdfs=0000:03:00.0\ndisplay=boot-gpu\n";

		fixture("kms-eff-boot", &topo_default, gpu_ampere, 1, NULL, root, sizeof(root));
		config_of(&e, boot_txt);
		CHECK(gs_display_effective(root, &e, why, sizeof(why)) == 1 && contains(why, "on for the selected boot-display GPU") && contains(why, "(display=boot-gpu)"),
		      "boot card: %s", why);
		/* D147: with the key unset the boot card has no display, as with display=off. */
		config_of(&e, "bdfs=0000:03:00.0\n");
		CHECK(gs_display_effective(root, &e, why, sizeof(why)) == 0 && contains(why, "not enabled"), "boot card, display unset: off by default (D147): %s", why);
		config_of(&e, "bdfs=0000:03:00.0\ndisplay=off\n");
		CHECK(gs_display_effective(root, &e, why, sizeof(why)) == 0 && contains(why, "not enabled"), "display=off: %s", why);
		fixture("kms-eff-nb", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
		config_of(&e, boot_txt);
		CHECK(gs_display_effective(root, &e, why, sizeof(why)) == 0 && contains(why, "not enabled"), "non-boot only, display=boot-gpu: %s", why);
		/* A staged tree reads no card, and the target host judges display=boot-gpu. */
		CHECK(gs_display_effective(NULL, &e, why, sizeof(why)) == 0, "staged tree, display=boot-gpu: %s", why);
	}
	/* install --dry-run and status say the same, with display=boot-gpu and with display=off. */
	fixture("kms-report", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	gs_pathf(cfg, sizeof(cfg), "%s/config", root);
	for (int dpoff = 0; dpoff < 2; dpoff++) {
		writef(cfg, "bdfs=0000:03:00.0\ndisplay=%s\n", dpoff ? "off" : "boot-gpu");
		run_hostcheck(&out, GS_HOSTCHECK_PRE, root, cfg, NULL);
		CHECK(contains(out, "  host console: off\n"), "dry run, display=%s: %s", dpoff ? "off" : "boot-gpu", out);
		free(out);
		memset(&hook_status_opts, 0, sizeof(hook_status_opts));
		hook_status_opts.sysroot = root;
		hook_status_opts.config_path = cfg;
		run_host(hook_status_host, &out);
		CHECK(contains(out, "\nhost console: off\n"), "status, display=%s: %s", dpoff ? "off" : "boot-gpu", out);
		free(out);
	}

	/* install's Next text: the console sentence only when a selected card is the boot display and display is on. */
	for (int boot = 0; boot < 2; boot++)
		for (int dpoff = 0; dpoff < 2; dpoff++) {
			fixture("kms-next", &topo_default, gpu_ampere, boot, NULL, root, sizeof(root));
			config_of(&next_cfg, dpoff ? "bdfs=0000:03:00.0\ndisplay=off\n" : "bdfs=0000:03:00.0\ndisplay=boot-gpu\n");
			next_sys = root;
			next_from_setup = 0;
			run_host(install_next_host, &out);
			CHECK(contains(out, "switch the console") == (boot && !dpoff),
			      "Next text promises a console switch when display is off or the selection has no boot display "
			      "(boot_vga %d, display %s): %s", boot, dpoff ? "off" : "boot-gpu", out);
			free(out);
		}
	next_sys = NULL;
}

/*
 * The build and report lines for every cell of display (auto, off) x the card's boot role x the build inputs (given or not):
 * setup's summary, install --dry-run's card line and status.
 */
static void test_kms_reports(void)
{
	static const char *const mode[] = { "boot-gpu", "off" };
	static const enum gs_display_mode mode_v[] = { GS_DISPLAY_BOOT_GPU, GS_DISPLAY_OFF };

	for (int boot = 0; boot < 2; boot++) {
		char nocfg[GS_PATH_MAX], pkg[GS_PATH_MAX];
		char root[GS_PATH_MAX], cfg[GS_PATH_MAX];
		const char *bundle;

		fixture(boot ? "kms-rep-boot" : "kms-rep-nb", &topo_default, gpu_ampere, boot, NULL, root, sizeof(root));
		gs_pathf(cfg, sizeof(cfg), "%s/config", root);
		gs_pathf(setup_log, sizeof(setup_log), "%s/setup.log", root);
		setup_write_config = NULL;
		gs_pathf(pkg, sizeof(pkg), "%s/NVIDIA-Linux-x86_64-580.159.01-vgpu-kvm.run", root);
		writef(pkg, RUN_HEADER("580.159.01"));
		bundle = bundle_beside(pkg);
		for (int m = 0; m < 2; m++)
			for (int inputs = 0; inputs < 2; inputs++) {
				int kms = m == 0 && boot;
				char want[256], *out;
				struct gs_diag_opts extra = { 0 };
				struct gs_install_opts o;

				writef(cfg, "bdfs=0000:03:00.0\ndisplay=%s\n", mode[m]);
				stamp_installed(root);

				/* install --dry-run: the card's line follows the KMS rule alone. */
				if (inputs)
					extra.companion_file = cfg, extra.nvkms_source = root;
				run_hostcheck(&out, GS_HOSTCHECK_PRE, root, cfg, &extra);
				snprintf(want, sizeof(want), "  host console: %s\n", kms ? "on (the boot GPU)" : "off");
				CHECK(contains(out, want), "dry run (the display line), boot %d, display=%s, inputs %d: %s", boot, mode[m], inputs, out);
				free(out);

				/* status. */
				memset(&hook_status_opts, 0, sizeof(hook_status_opts));
				hook_status_opts.sysroot = root;
				hook_status_opts.config_path = cfg;
				run_host(hook_status_host, &out);
				snprintf(want, sizeof(want), "\nhost console: %s\n", kms ? "on (the boot GPU)" : "off");
				CHECK(contains(out, want) && contains(out, "shows the host's screen, and the host display is off for it") == (boot && m == 1),
				      "status (the display line, the D147 warning only for display=off on the boot card), boot %d, display=%s: %s",
				      boot, mode[m], out);
				free(out);

				/* setup on a first install: the summary says whether install builds the display modules. */
				setup_opts(&o, NULL);
				gs_addr_parse("0000:03:00.0", &o.devices[0]);
				if (inputs)
					o.bundle = bundle, o.nvkms_source = root;
				gs_pathf(nocfg, sizeof(nocfg), "%s/no-config", root);
				o.display_set = 1;
				o.display = mode_v[m];
				run_setup(root, "\nnone\n", &o, 1, nocfg, NULL, &out);
				snprintf(want, sizeof(want), "  Host console     %s", kms ? "on " : "off ");
				/* The plan's notice row says once that NVIDIA does not officially support a host display, and only when it has one (the
				 * boot-display-off warning carries the same sentence on one line with the memory sentence). */
				CHECK(contains(out, want) && contains(out, GS_HOST_DISPLAY_NOTICE "\n                   " GS_HOST_DISPLAY_MEMORY) == kms &&
				      !contains(out, "less stable"),
				      "setup plan screen (the display line, and the notice only with a host display), boot %d, display=%s, inputs %d: %s", boot,
				      mode[m], inputs, out);
				free(out);
			}
	}
}

/*
 * The two ways to run the host checks: before install (every line, a summary, the banner) and after it, inside
 * status (INFO, WARN and FAIL only; a FAIL is the exit code). doctor itself is not a command.
 */
static void test_hostcheck_modes(void)
{
	char root[GS_PATH_MAX], cfg[GS_PATH_MAX], p[GS_PATH_MAX], *out;
	const char *status[] = { "status", "--sysfs-root", root, "--config", cfg, NULL };
	struct gs_diag_opts d3 = { .disable_d3cold = 1 };

	fixture("hostcheck-modes", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	gs_pathf(cfg, sizeof(cfg), "%s/config", root);
	writef(cfg, "bdfs=0000:03:00.0\n");

	/* The count names what it counts (the check's WARN lines), not every warning above: setup's plan rows come before it. */
	CHECK(run_hostcheck(&out, GS_HOSTCHECK_PRE, root, cfg, NULL) == GS_EXIT_OK && contains(out, "checking this host before install (nothing changes)") &&
	      contains(out, "[OK  ] kernel livepatch support present") && contains(out, "\nNothing blocks the install (") &&
	      contains(out, " WARN line") && contains(out, " in this check).\n") && !contains(out, "warnings above"),
	      "before install: banner, OK lines and the summary: %s", out);
	free(out);
	CHECK(run_hostcheck(&out, GS_HOSTCHECK_POST, root, cfg, NULL) == GS_EXIT_OK && !contains(out, "[OK  ]") &&
	      !contains(out, "Nothing blocks the install") && !contains(out, "before install"),
	      "after install: no OK lines, no summary, no banner: %s", out);
	free(out);
	/* --disable-d3cold needs a laptop GPU among the GPUs judged. */
	CHECK(run_hostcheck(&out, GS_HOSTCHECK_PRE, root, cfg, &d3) == GS_EXIT_USAGE, "--disable-d3cold without a laptop GPU: %s", out);
	free(out);

	/* A FAIL after install is the exit code of status; the lines come under their own heading. */
	gs_pathf(p, sizeof(p), "%s/kernel/livepatch", root);
	CHECK(rmdir(p) == 0, "the fixture's livepatch directory goes");
	CHECK(run_hostcheck(&out, GS_HOSTCHECK_POST, root, cfg, NULL) == GS_EXIT_REFUSED &&
	      contains(out, "Other host checks (OK lines are not shown):\n[FAIL] kernel: no "), "after install: a FAIL: %s", out);
	free(out);
	CHECK(run_hostcheck(&out, GS_HOSTCHECK_PRE, root, cfg, NULL) == GS_EXIT_REFUSED &&
	      contains(out, "\n1 problem must be fixed before install (marked FAIL above). Then run: sudo geforce-sriov setup\n"),
	      "before install: the same FAIL is exit 3: %s", out);
	free(out);
	CHECK(run_cli(&out, NULL, status) == GS_EXIT_FAIL && contains(out, "Other host checks (OK lines are not shown):\n[FAIL] kernel: no ") &&
	      contains(out, "Next: ") && !contains(out, "doctor"), "status carries the FAIL and names no doctor: %s", out);
	free(out);
}

/* The alias overrides follow the selection: written with a GPU selected, removed without one. */
static void test_autoload_scope(void)
{
	char stage[GS_PATH_MAX], p[GS_PATH_MAX], *out, *text;
	const char *sel[] = { "install", "--destdir", stage, "--source", srcdir, "--prefix", "/usr",
			      "--device", "0000:03:00.0", "--display=off", NULL };

	/* A selected GPU gets the file whatever the display mode: nvidia_vgpu_vfio carries the aliases too. */
	snprintf(stage, sizeof(stage), "%s/stage-autoload-sel", tmp);
	CHECK(run_cli(&out, NULL, sel) == GS_EXIT_OK, "staged install with a GPU: %s", out);
	/* The command printed for the target host builds what was chosen: --display=off is not --display. */
	CHECK(contains(out, "geforce-sriov-driver --source") && !contains(out, " --display") && !contains(out, " --host-cuda") &&
	      contains(out, "Host desktop: disabled (host_desktop=off).\n"),
	      "the staged hint follows the effective features: %s", out);
	free(out);
	{
		const char *both[] = { "install", "--destdir", stage, "--source", srcdir, "--prefix", "/usr",
				       "--display=boot-gpu", "--host-cuda=on", NULL };

		/* A staged tree reads no card: display=boot-gpu is left to the target host, which builds the host console for a boot GPU. */
		CHECK(run_cli(&out, NULL, both) == GS_EXIT_OK &&
		      contains(out, "geforce-sriov-driver --source ") && contains(out, " --host-cuda") && !contains(out, " --display --host-cuda") &&
		      contains(out, "staging: display=boot-gpu is judged on the target host") &&
		      contains(out, "Host desktop: disabled (host_desktop=off).\n"),
		      "the staged hint names host CUDA, and display=boot-gpu is judged on the target host: %s", out);
		free(out);
	}
	{
		const char *off[] = { "install", "--destdir", stage, "--source", srcdir, "--prefix", "/usr",
				      "--display=boot-gpu", "--host-desktop=off", NULL };

		CHECK(run_cli(&out, NULL, off) == GS_EXIT_OK && contains(out, "Host desktop: disabled (host_desktop=off).\n") &&
		      !contains(out, "Host desktop: enabled"), "--no-host-desktop: %s", out);
		free(out);
		gs_pathf(p, sizeof(p), "%s" GS_CONFIG_PATH, stage);
		text = slurp(p);
		CHECK(text && contains(text, "\nhost_desktop=off\n"), "the config keeps it: %s", text ? text : "(absent)");
		free(text);
	}
	gs_pathf(p, sizeof(p), "%s" GS_AUTOLOAD_PATH, stage);
	text = slurp(p);
	CHECK(text && count_of(text, "alias pci:v000010DEd*") == 3 && count_of(text, " off\n") == 3,
	      "three alias overrides with a GPU selected: %s", text ? text : "(absent)");
	free(text);

	/* No GPU selected: the units stay disabled, so nothing may stop udev from loading the driver. */
	snprintf(stage, sizeof(stage), "%s/stage-autoload-none", tmp);
	stage_install(&out, stage);
	free(out);
	gs_pathf(p, sizeof(p), "%s" GS_AUTOLOAD_PATH, stage);
	CHECK(!gs_exists(p), "no alias overrides without a selected GPU");

	/* An unchanged copy an earlier install wrote is removed; the manifest forgets it. */
	writef(p, "alias pci:v000010DEd*sv*sd*bc03sc00i00* off\n");
	manifest_add_file(stage, GS_AUTOLOAD_PATH);
	stage_install(&out, stage);
	CHECK(!gs_exists(p) && contains(out, "it is not needed while no GPU is selected"), "the earlier copy is removed: %s", out);
	free(out);
	gs_pathf(p, sizeof(p), "%s" GS_MANIFEST, stage);
	text = slurp(p);
	CHECK(text && !contains(text, GS_AUTOLOAD_PATH), "the manifest no longer lists it: %s", text ? text : "");
	free(text);
}

/* The alias file keeps udev from loading nvidia; the warning follows the unit whose first step loads it. */
static void test_unselected_units(void)
{
	char root[GS_PATH_MAX], cfg[GS_PATH_MAX], units[GS_PATH_MAX], mod[GS_PATH_MAX], p[GS_PATH_MAX], *out;
	struct gs_diag_opts extra = { 0 };

	fixture("unsel-units", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	gs_pathf(cfg, sizeof(cfg), "%s/config", root);
	writef(cfg, "bdfs=0000:03:00.0\n");
	gs_pathf(units, sizeof(units), "%s/units", root);
	gs_pathf(mod, sizeof(mod), "%s/modprobe.d", root);
	gs_pathf(p, sizeof(p), "%s/multi-user.target.wants", units);
	gs_mkdir_p(p, 0755);
	gs_mkdir_p(mod, 0755);
	gs_pathf(p, sizeof(p), "%s/geforce-sriov-autoload.conf", mod);
	writef(p, "alias pci:v000010DEd*sv*sd*bc03sc00i00* off\n");
	extra.unit_dir = units;
	extra.modprobe_dir = mod;
	run_hostcheck(&out, GS_HOSTCHECK_POST, root, cfg, &extra);
	CHECK(contains(out, "geforce-sriov-activate.service, whose first step loads it at boot instead, is not enabled"),
	      "activate unit not enabled: warned: %s", out);
	free(out);
	/* The early unit's link alone does not stand in for it. */
	gs_pathf(p, sizeof(p), "%s/sysinit.target.wants", units);
	gs_mkdir_p(p, 0755);
	gs_pathf(p, sizeof(p), "%s/sysinit.target.wants/" GS_UNIT_LIVEPATCH, units);
	link_to("../" GS_UNIT_LIVEPATCH, p);
	run_hostcheck(&out, GS_HOSTCHECK_POST, root, cfg, &extra);
	CHECK(contains(out, "whose first step loads it at boot instead, is not enabled"), "livepatch link alone: still warned: %s", out);
	free(out);
	gs_pathf(p, sizeof(p), "%s/multi-user.target.wants/" GS_UNIT_ACTIVATE, units);
	link_to("../" GS_UNIT_ACTIVATE, p);
	run_hostcheck(&out, GS_HOSTCHECK_POST, root, cfg, &extra);
	CHECK(!contains(out, "stops udev from loading NVIDIA's driver"), "activate unit enabled: no warning: %s", out);
	free(out);
}

static void test_manifest_remove(void)
{
	char dir[GS_PATH_MAX], path[GS_PATH_MAX], link[GS_PATH_MAX], sha[65];
	int r;

	snprintf(dir, sizeof(dir), "%s/manifest", tmp);
	gs_mkdir_p(dir, 0755);
	gs_pathf(path, sizeof(path), "%s/file", dir);
	writef(path, "content\n");
	gs_sha256_file(path, sha);
	CHECK(gs_uninstall_file(path, sha) == 1 && !gs_exists(path), "unchanged file removed");
	writef(path, "changed\n");
	CHECK(gs_uninstall_file(path, sha) == 0 && gs_exists(path), "a changed file is kept");
	CHECK(gs_uninstall_file(path, sha) == 0 && gs_exists(path), "still kept on a second look");
	unlink(path);
	gs_pathf(link, sizeof(link), "%s/link", dir);
	link_to(path, link);
	writef(path, "content\n");
	r = gs_uninstall_file(link, sha);
	CHECK(r <= 0 && gs_exists(path), "a link is never followed for removal: %d", r);
}

/* ---- progress reporting and the watchdog -------------------------------- */

static char cur_section[96];
static size_t cur_section_len;

/* SIGALRM: name the section that stalled and exit; write(2) only, so the handler is safe. */
static void watchdog(int sig)
{
	static const char prefix[] = "test_lifecycle: WATCHDOG: section ";
	static const char suffix[] = " was running when the suite hit its 240 s limit\n";

	(void)sig;
	/* The result is deliberately ignored, but both compilers mark write() warn_unused_result. */
	if (write(2, prefix, sizeof(prefix) - 1) < 0) {
	}
	if (write(2, cur_section, cur_section_len) < 0) {
	}
	if (write(2, suffix, sizeof(suffix) - 1) < 0) {
	}
	_exit(3);
}

/* Print the section name before it runs, line-buffered and flushed: a killed CI log ends here. */
static void set_section(const char *name)
{
	sigset_t block, saved;

	sigemptyset(&block);
	sigaddset(&block, SIGALRM);
	sigprocmask(SIG_BLOCK, &block, &saved);
	snprintf(cur_section, sizeof(cur_section), "%s", name);
	cur_section_len = strlen(cur_section);
	printf("test_lifecycle: section %s\n", cur_section);
	fflush(stdout);
	sigprocmask(SIG_SETMASK, &saved, NULL);
}

static const char *trace_section(void)
{
	return cur_section;
}

/* "test_addr" -> "addr": the section line names the group, not its C symbol. */
static const char *section_name(const char *symbol)
{
	return strncmp(symbol, "test_", 5) == 0 ? symbol + 5 : symbol;
}

/* ---- the selection record: the card at a selected address against the card that was selected ---- */

static const struct fx_fn gpu_ada04[] = {
	{ "0000:04:00.0", "2783", "030000", "nvidia" },
	{ "0000:04:00.1", "22bc", "040300", "snd_hda_intel" },
	{ NULL, NULL, NULL, NULL }
};
static const struct fx_topo topo_third = { "pci0000:00/0000:00:04.0", "0000:05:00.0" };
static const struct fx_fn gpu_ada05[] = {
	{ "0000:05:00.0", "2783", "030000", "nvidia" },
	{ "0000:05:00.1", "22bc", "040300", "snd_hda_intel" },
	{ NULL, NULL, NULL, NULL }
};

/* ---- hosts with the cards of several generations ---- */

static const struct fx_fn gpu_bw05[] = {
	{ "0000:05:00.0", "2d04", "030000", "nvidia" },
	{ "0000:05:00.1", "22bc", "040300", "snd_hda_intel" },
	{ NULL, NULL, NULL, NULL }
};

static const struct fx_fn gpu_bw_04[] = {
	{ "0000:04:00.0", "2d04", "030000", "nvidia" },
	{ "0000:04:00.1", "22bc", "040300", "snd_hda_intel" },
	{ NULL, NULL, NULL, NULL }
};

/* A host with the cards of the generations in gens (bit 1 << generation): Ampere at 03:00.0, Ada at 04:00.0, Blackwell at 05:00.0. */
static void fl_cards(const char *name, unsigned int gens, char *root, size_t len)
{
	snprintf(root, len, "%s/%s", tmp, name);
	if (gens & (1u << GS_AMPERE))
		make_card(root, &topo_default, gpu_ampere, 0, NULL);
	if (gens & (1u << GS_ADA))
		make_card(root, &topo_display, gpu_ada04, 0, NULL);
	if (gens & (1u << GS_BLACKWELL))
		make_card(root, &topo_third, gpu_bw05, 0, "0/1");
	gs_mkdir_p(root, 0755);
	sim_reset(root);
}

/* What install records for the two cards of the fixture: an Ampere 3080 at 03:00.0, an Ada 4070 SUPER at 04:00.0. */
#define REC_TWO "0000:03:00.0 10de:2206 10de:146d\n0000:04:00.0 10de:2783 10de:146d\n"

/* Rewrite what a card says it is: its device ID and the subsystem IDs. NULL leaves one as it was. */
static void set_card_ids(const char *root, const struct fx_topo *k, const char *bdf, const char *device, const char *subvendor,
			 const char *subdevice)
{
	const char *name[3] = { "device", "subsystem_vendor", "subsystem_device" };
	const char *value[3] = { device, subvendor, subdevice };
	char p[GS_PATH_MAX];

	for (unsigned int i = 0; i < 3; i++) {
		if (!value[i])
			continue;
		gs_pathf(p, sizeof(p), "%s/devices/%s/%s/%s", root, k->bridge_path, bdf, name[i]);
		writef(p, "0x%s\n", value[i]);
	}
}

/* A host with the Ampere card at 03:00.0, the Ada card at 04:00.0 (when with04) or 05:00.0 (when with05), and the record of both. */
static void ident_host(const char *name, int with04, int with05, char *root, size_t len)
{
	act_host(name, &topo_default, gpu_ampere, 0, "0/4", root, len);
	if (with04)
		make_card(root, &topo_display, gpu_ada04, 0, "0/4");
	if (with05)
		make_card(root, &topo_third, gpu_ada05, 0, "0/4");
	config_of(&act_cfg, "bdfs=0000:03:00.0,0000:04:00.0\n");
	check_cfg = act_cfg;
	memset(&check_opts, 0, sizeof(check_opts));
	memset(&lp_opts, 0, sizeof(lp_opts));
	sim_writef("livepatch.conf", "bdfs=0000:03:00.0,0000:04:00.0\nvfs=4\n");
	sim_remove("module/geforce_sriov");
	sim_writef("state/" GS_SELECTION_NAME, REC_TWO);
}

/* The four commands that look before they act refuse, and nothing was written or run. */
static void ident_refused(const char *what, const char *const must[])
{
	static int (*const hosts[])(void) = { activate_host, livepatch_host, check_host, daemon_host };
	static const char *const names[] = { "activate", "livepatch", "check", "check --daemon-ready" };

	for (unsigned int i = 0; i < 4; i++) {
		char *out;

		CHECK(run_host(hosts[i], &out) == GS_EXIT_REFUSED && contains(out, "refused, nothing changed: ") &&
		      !sim_exists("sim.log"), "%s, %s: refused and nothing run: %s", what, names[i], out);
		for (unsigned int k = 0; must[k]; k++)
			CHECK(contains(out, must[k]), "%s, %s: names '%s': %s", what, names[i], must[k], out);
		free(out);
	}
}

static void test_selection_identity(void)
{
	char root[GS_PATH_MAX], text[4096], *out, *log, line[1024];
	struct gs_ident ids[GS_CFG_MAX_BDFS], back[GS_CFG_MAX_BDFS];
	struct gs_addr list[GS_CFG_MAX_BDFS];
	unsigned int n, nback = 0;
	char err[256];
	int len;

	/* What install records: read from the cards, rendered, read back; an address that was recorded stays unless named again. */
	ident_host("ident-roundtrip", 1, 0, root, sizeof(root));
	set_card_ids(root, &topo_display, "0000:04:00.0", NULL, "1043", "88e2");
	CHECK(gs_parse_addr_list("bdfs", "0000:03:00.0,0000:04:00.0", list, &n, err, sizeof(err)) == 0 && n == 2, "two addresses");
	CHECK(gs_selection_collect(root, list, n, NULL, 0, 1, ids) == 2 && ids[0].device == 0x2206 && ids[1].device == 0x2783 &&
	      ids[1].subvendor == 0x1043 && ids[1].subdevice == 0x88e2, "the identities are read from the cards");
	len = gs_selection_render(ids, 2, text, sizeof(text));
	CHECK(len > 0 && contains(text, "0000:04:00.0 10de:2783 1043:88e2\n"), "rendered: %s", text);
	sim_writef("state/" GS_SELECTION_NAME, text);
	CHECK(gs_selection_read(sim.state, back, &nback) == 0 && nback == 2 && back[1].subdevice == 0x88e2 &&
	      strcmp(back[0].pf.str, "0000:03:00.0") == 0, "read back");
	set_card_ids(root, &topo_display, "0000:04:00.0", "2782", NULL, NULL);
	CHECK(gs_selection_collect(root, list, n, back, nback, 0, ids) == 2 && ids[1].device == 0x2783,
	      "without refresh the recorded line stays, whatever is there now");
	CHECK(gs_selection_collect(root, list, n, back, nback, 1, ids) == 2 && ids[1].device == 0x2782,
	      "with refresh the card there now is recorded");
	set_card_ids(root, &topo_display, "0000:04:00.0", "1234", NULL, NULL);
	CHECK(gs_selection_collect(root, list, n, NULL, 0, 1, ids) == 1, "a card that is not in the device table is not recorded");

	/* A selected card that is the one that was selected: nothing is refused, whatever else is on the host. */
	ident_host("ident-same", 1, 0, root, sizeof(root));
	CHECK(run_host(livepatch_host, &out) == GS_EXIT_OK && contains(out, "loaded for"), "unchanged cards: %s", out);
	free(out);
	log = sim_text("sim.log");
	CHECK(contains(log, "R modprobe geforce_sriov"), "the livepatch loads for the cards that were selected: %s", log);
	free(log);

	/* Two selected cards of different kinds trade places: both are refused, the command names each card where it is now. */
	ident_host("ident-swap", 1, 0, root, sizeof(root));
	set_card_ids(root, &topo_default, "0000:03:00.0", "2783", NULL, NULL);
	set_card_ids(root, &topo_display, "0000:04:00.0", "2206", NULL, NULL);
	{
		static const char *const must[] = { "0000:03:00.0 is not the GPU that was selected", "0000:04:00.0 is not the GPU that was selected",
						    "the selected GPU is at 0000:04:00.0 now", "the selected GPU is at 0000:03:00.0 now",
						    "Nothing was written to any GPU",
						    "sudo geforce-sriov install --device 0000:03:00.0 --device 0000:04:00.0\n",
						    "reboot the machine", NULL };

		ident_refused("swap", must);
	}
	{
		struct gs_host h = sim_host();

		CHECK(gs_selection_verdict(&h, &act_cfg, NULL, text, sizeof(text)) == 1 &&
		      contains(text, "selected:  GeForce RTX 3080 10de:2206 (subsystem 10de:146d)") &&
		      contains(text, "there now: GeForce RTX 4070 SUPER 10de:2783 (subsystem 10de:146d)"), "the cards are named: %s", text);
		act_opts.ndevices = 1;
		gs_addr_parse("0000:03:00.0", &act_opts.devices[0]);
		CHECK(gs_selection_verdict(&h, &act_cfg, &act_opts, text, sizeof(text)) == 1 &&
		      !contains(text, "0000:04:00.0 is not"), "check --device judges only the card it names: %s", text);
		act_opts.ndevices = 0;
	}

	/* A selected card replaced by a card of another kind the tool supports: refused; the command selects the card that is there. */
	ident_host("ident-replaced", 1, 0, root, sizeof(root));
	set_card_ids(root, &topo_display, "0000:04:00.0", "2782", NULL, NULL);
	{
		static const char *const must[] = { "0000:04:00.0 is not the GPU that was selected", "there now: GeForce RTX 4070 Ti 10de:2782",
						    "sudo geforce-sriov install --device 0000:03:00.0 --device 0000:04:00.0\n", NULL };

		ident_refused("replaced", must);
	}
	/* The same chip on another board (the subsystem IDs differ) is another card too. */
	ident_host("ident-board", 1, 0, root, sizeof(root));
	set_card_ids(root, &topo_display, "0000:04:00.0", NULL, "1043", "88e2");
	{
		static const char *const must[] = { "there now: GeForce RTX 4070 SUPER 10de:2783 (subsystem 1043:88e2)", NULL };

		ident_refused("another board", must);
	}
	/* Replaced by a card the tool does not support: no address is named for it. */
	ident_host("ident-unsupported", 1, 0, root, sizeof(root));
	set_card_ids(root, &topo_display, "0000:04:00.0", "1234", NULL, NULL);
	{
		static const char *const must[] = { "there now: 10de:1234", "sudo geforce-sriov install --device 0000:03:00.0\n", NULL };

		ident_refused("unsupported replacement", must);
	}

	/* A selected card at a new address: found there and named. The card at the old address is gone. */
	ident_host("ident-moved", 0, 1, root, sizeof(root));
	{
		static const char *const must[] = { "0000:04:00.0 is not the GPU that was selected", "there now: nothing",
						    "the selected GPU is at 0000:05:00.0 now (the PCI addresses changed)",
						    "sudo geforce-sriov install --device 0000:03:00.0 --device 0000:05:00.0\n", NULL };

		ident_refused("moved", must);
	}

	/* A selected card is missing and the other still matches: nothing is activated, as for a missing card before. */
	ident_host("ident-missing", 0, 0, root, sizeof(root));
	{
		static const char *const must[] = { "0000:04:00.0 is not the GPU that was selected", "there now: nothing",
						    "sudo geforce-sriov install --device 0000:03:00.0\n", NULL };

		ident_refused("missing", must);
	}


	/* A config from 0.3.0 has no record: every command goes on as before, and status says so once. */
	enable_host("ident-unrecorded", root, sizeof(root));
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK && contains(out, "activation finished"), "no record: activation as before: %s", out);
	free(out);
	{
		struct gs_config c;

		config_of(&c, "bdfs=0000:03:00.0\n");
		CHECK(gs_selection_unrecorded(sim.state, &c, line, sizeof(line)) == 1 &&
		      contains(line, "the card identities are not recorded yet") &&
		      contains(line, "run `sudo geforce-sriov install --device 0000:03:00.0` to record them"), "said once: %s", line);
		sim_writef("state/" GS_SELECTION_NAME, "0000:03:00.0 10de:2206 10de:146d\n");
		CHECK(gs_selection_unrecorded(sim.state, &c, line, sizeof(line)) == 0, "recorded: nothing to say");
		config_of(&c, "bdfs=0000:03:00.0,0000:04:00.0\n");
		CHECK(gs_selection_unrecorded(sim.state, &c, line, sizeof(line)) == 1, "one address without a line is not recorded yet");
	}
	/* An address with no line in a record that exists is not judged: that card is activated as before. */
	enable_host("ident-partial", root, sizeof(root));
	sim_writef("state/" GS_SELECTION_NAME, "0000:09:00.0 10de:2783 10de:146d\n");
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK && contains(out, "activation finished"), "a card with no line: %s", out);
	free(out);
	/* The record, with its card, is what lets activation go on. */
	enable_host("ident-recorded", root, sizeof(root));
	sim_writef("state/" GS_SELECTION_NAME, "0000:03:00.0 10de:2206 10de:146d\n");
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK && contains(out, "activation finished"), "the card that was selected: %s", out);
	free(out);
	/* A record that cannot be read: the cards cannot be told apart, so nothing is touched. */
	enable_host("ident-corrupt", root, sizeof(root));
	sim_writef("state/" GS_SELECTION_NAME, "0000:03:00.0 10de:2206\n");
	CHECK(run_host(activate_host, &out) == GS_EXIT_REFUSED && contains(out, "cannot be read as the record of the selected GPUs") &&
	      contains(out, "sudo geforce-sriov install --device 0000:03:00.0\n") && !sim_exists("sim.log"), "corrupt record: %s", out);
	free(out);
}

/* A GNU build-id note in a minimal ELF64 relocatable file, as a kernel module has one. */
static void make_ko(const char *path, const unsigned char *id, size_t idlen)
{
	Elf64_Ehdr eh;
	Elf64_Shdr sh[2];
	unsigned char buf[512], note[64];
	unsigned int hdr[3] = { 4, (unsigned int)idlen, 3 };
	size_t nlen = 16 + ((idlen + 3) & ~(size_t)3);

	memset(&eh, 0, sizeof(eh));
	memset(sh, 0, sizeof(sh));
	memset(note, 0, sizeof(note));
	memcpy(note, hdr, sizeof(hdr));
	memcpy(note + 12, "GNU", 4);
	memcpy(note + 16, id, idlen);
	memcpy(eh.e_ident, ELFMAG, SELFMAG);
	eh.e_ident[EI_CLASS] = ELFCLASS64;
	eh.e_ident[EI_DATA] = ELFDATA2LSB;
	eh.e_ident[EI_VERSION] = EV_CURRENT;
	eh.e_type = ET_REL;
	eh.e_machine = EM_X86_64;
	eh.e_version = EV_CURRENT;
	eh.e_ehsize = sizeof(eh);
	eh.e_shentsize = sizeof(Elf64_Shdr);
	eh.e_shnum = 2;
	eh.e_shoff = sizeof(eh) + nlen;
	sh[1].sh_type = SHT_NOTE;
	sh[1].sh_offset = sizeof(eh);
	sh[1].sh_size = nlen;
	memcpy(buf, &eh, sizeof(eh));
	memcpy(buf + sizeof(eh), note, nlen);
	memcpy(buf + sizeof(eh) + nlen, sh, sizeof(sh));
	write_bin(path, buf, sizeof(eh) + nlen + sizeof(sh));
}

/* A build record for kernel 6.8.0 whose module is the one at ko, with the given display flag. */
static void build_for(struct gs_build_src *src, const char *dir, int display)
{
	static const unsigned char id[] = { 0xde, 0xad, 0xbe, 0xef, 1, 2, 3, 4 };
	static char record[GS_PATH_MAX], ko[GS_PATH_MAX];
	char text[256];

	gs_pathf(record, sizeof(record), "%s/driver-build", dir);
	gs_pathf(ko, sizeof(ko), "%s/nvidia.ko", dir);
	make_ko(ko, id, sizeof(id));
	snprintf(text, sizeof(text), "kernel=6.8.0\nmodule_build_id=deadbeef01020304\ndisplay=%d\nhost_cuda=0\n", display);
	writef(record, "%s", text);
	memset(src, 0, sizeof(*src));
	src->record = record;
	src->release = "6.8.0";
	src->module = ko;
}

/* The Ada INFO line about the host driver setup is for a host where the driver step has not built it: silent once the build matches. */
static void test_ada_note_quiet(void)
{
	char sysroot[GS_PATH_MAX], dir[GS_PATH_MAX], units[GS_PATH_MAX], cfgp[GS_PATH_MAX], *out;
	struct gs_build_src src;

	fixture("doctor-ada-note", &topo_default, gpu_ada, 1, NULL, sysroot, sizeof(sysroot));
	gs_pathf(dir, sizeof(dir), "%s/ada-note-state", tmp);
	gs_mkdir_p(dir, 0755);
	gs_pathf(units, sizeof(units), "%s/ada-note-units", tmp);
	gs_mkdir_p(units, 0755);
	gs_pathf(cfgp, sizeof(cfgp), "%s/no-config", dir);
	memset(&doctor_opts, 0, sizeof(doctor_opts));
	doctor_opts.sysroot = sysroot;
	doctor_opts.config_path = cfgp;
	doctor_opts.unit_dir = units;
	doctor_opts.ndevices = 1;
	CHECK(gs_addr_parse("0000:03:00.0", &doctor_opts.devices[0]) == 0, "the fixture's device parses");
	memset(&src, 0, sizeof(src));
	{
		char record[GS_PATH_MAX];

		gs_pathf(record, sizeof(record), "%s/driver-build", dir);
		src.record = record;
		src.release = "6.8.0";
		src.module = "/nonexistent/nvidia.ko";
		doctor_opts.build = &src;
		/* Detects: the note missing where the build is not there. */
		run_host(doctor_host, &out);
		CHECK(contains(out, "vGPU host driver with geforce-sriov's changes"), "no build: the driver note is printed: %s", out);
		free(out);
	}
	build_for(&src, dir, 0);
	doctor_opts.build = &src;
	/* Detects: the note printed although the installed build matches the module. */
	run_host(doctor_host, &out);
	CHECK(!contains(out, "install rebuilds NVIDIA's"), "a matching build: no driver note: %s", out);
	free(out);
}

/* A failure report of the kernel hook for a kernel whose installed module is the recorded build is not shown: a later install made it. */
static void test_hook_report_cleared(void)
{
	char root[GS_PATH_MAX], cfg[GS_PATH_MAX], marks[GS_PATH_MAX], q[GS_PATH_MAX], *out;
	struct gs_build_src src;

	fixture("hook-cleared", &topo_default, gpu_ampere, 0, NULL, root, sizeof(root));
	gs_pathf(cfg, sizeof(cfg), "%s/config", root);
	writef(cfg, "bdfs=0000:03:00.0\n");
	gs_pathf(marks, sizeof(marks), "%s/kernel-hook-failed", root);
	build_for(&src, root, 0);
	memset(&hook_status_opts, 0, sizeof(hook_status_opts));
	hook_status_opts.sysroot = root;
	hook_status_opts.config_path = cfg;
	hook_status_opts.kernel_hook_dir = marks;
	hook_status_opts.build = &src;
	gs_mkdir_p(marks, 0755);
	gs_pathf(q, sizeof(q), "%s/6.8.0", marks);
	writef(q, "exit 1 at 2026-11-12 10:00:00; see x\n");
	run_host(hook_status_host, &out);
	CHECK(!contains(out, "kernel hook:"), "the kernel's module is the recorded build: no failure is reported: %s", out);
	free(out);
	gs_pathf(q, sizeof(q), "%s/7.0.99-1-pve", marks);
	writef(q, "exit 1 at 2026-11-12 10:00:00; see x\n");
	run_host(hook_status_host, &out);
	CHECK(contains(out, "kernel hook: the automatic build for kernel 7.0.99-1-pve failed") && !contains(out, "automatic build for kernel 6.8.0"),
	      "a kernel with no build is still reported: %s", out);
	free(out);
}

/*
 * The boot display GPU is selected and the installed build has no display modules: the firmware framebuffer
 * is not released for modules that are not there, so nothing is touched and the command that fixes it is named.
 */
static void test_activate_nodisplay_build(void)
{
	char root[GS_PATH_MAX], *out, *log;
	struct gs_build_src src;

	act_host("nodisplay-build", &topo_display, gpu_display, 1, NULL, root, sizeof(root));
	build_for(&src, root, 0);
	act_opts.build = &src;
	CHECK(run_host(activate_host, &out) == GS_EXIT_REFUSED &&
	      contains(out, "refused, nothing changed: 0000:04:00.0 is the boot display GPU, and the installed build of NVIDIA's module has no display") &&
	      contains(out, "sudo geforce-sriov install --display=off\n") &&
	      contains(out, "sudo ./geforce-sriov install --vgpu-bundle PATH --nvkms-source PATH") &&
	      !contains(out, "released") && !sim_exists("sim.log") && !sim_exists("state/" GS_ATTEMPT_NAME),
	      "no display modules, no inputs kept: %s", out);
	free(out);
	/* The inputs for the display modules were kept: rebuild is the command. */
	sim_writef("state/" GS_INPUTS_NAME "/index", "nvidia_source=/usr/src/nvidia-580.159.01\ncompanion=/x/c.run\nnvkms=/x/nvkms\n");
	CHECK(run_host(activate_host, &out) == GS_EXIT_REFUSED && contains(out, "To build them, run:\n  sudo geforce-sriov rebuild\n") &&
	      !contains(out, "--display=off") && !sim_exists("sim.log"), "inputs kept: %s", out);
	free(out);
	/* display=off: there is no console to hand over, so a build without display modules is right. */
	act_cfg.display = GS_DISPLAY_OFF;
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK && contains(out, "activation finished") &&
	      !contains(out, "boot display GPU, and the installed build"), "display=off: %s", out);
	free(out);

	/* A build with the display modules, or a host with no record of the build: the handoff goes on. */
	act_host("display-build", &topo_display, gpu_display, 1, NULL, root, sizeof(root));
	build_for(&src, root, 1);
	act_opts.build = &src;
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK && contains(out, "firmware framebuffer simple-framebuffer.0 released"),
	      "a display build: %s", out);
	free(out);
	log = sim_text("sim.log");
	CHECK(contains(log, "simple-framebuffer.0/driver/unbind"), "the handoff ran: %s", log);
	free(log);
	act_host("display-norecord", &topo_display, gpu_display, 1, NULL, root, sizeof(root));
	CHECK(run_host(activate_host, &out) == GS_EXIT_OK && contains(out, "firmware framebuffer simple-framebuffer.0 released"),
	      "no build record: %s", out);
	free(out);
}

/* ---- install from the installed copy: a change of the selection ---------------------------------- */

static struct gs_install_opts sel_opts;
static struct gs_select_env sel_env;
static struct gs_build_src sel_build;
static char sel_dest[GS_PATH_MAX], sel_driver[GS_PATH_MAX], sel_args[GS_PATH_MAX], sel_drvlog[GS_PATH_MAX];

static int select_host(void)
{
	return gs_install_select(&sel_opts, &sel_env);
}

/*
 * A host with the Ampere card at 03:00.0 and the Ada card at 04:00.0 (the boot display when ada_boot), an
 * install of this tool that selected 03:00.0, and a driver step that records what it was asked.
 */
static void select_fixture(const char *name, int ada_boot, int display_record, const char *config)
{
	static char root[GS_PATH_MAX]; /* sel_env keeps a pointer to it */
	char p[GS_PATH_MAX], sha[65];

	act_host(name, &topo_default, gpu_ampere, 0, "0/4", root, sizeof(root));
	make_card(root, &topo_display, gpu_ada04, ada_boot, "0/4");
	gs_pathf(sel_dest, sizeof(sel_dest), "%s/dest", root);
	gs_pathf(p, sizeof(p), "%s" GS_CONFIG_PATH, sel_dest);
	{
		struct gs_config c;
		char text[4096];

		config_of(&c, config);
		if (gs_config_render(&c, text, sizeof(text)) < 0)
			die("render");
		writef(p, "%s", text);
		chmod(p, 0644);
	}
	if (gs_sha256_file(p, sha))
		die(p);
	gs_pathf(p, sizeof(p), "%s" GS_MANIFEST, sel_dest);
	writef(p, "f %s " GS_CONFIG_PATH "\n", sha);
	gs_pathf(sel_driver, sizeof(sel_driver), "%s/fake-driver", root);
	gs_pathf(sel_args, sizeof(sel_args), "%s/driver-args", root);
	gs_pathf(sel_drvlog, sizeof(sel_drvlog), "%s/driver.log", root);
	writef(sel_driver, "#!/bin/sh\necho \"$@\" >>%s\nexit 0\n", sel_args);
	chmod(sel_driver, 0755);
	if (display_record >= 0)
		build_for(&sel_build, root, display_record);
	memset(&sel_opts, 0, sizeof(sel_opts));
	sel_opts.ov.ari = sel_opts.ov.msix = GS_SW_UNSET;
	sel_env = (struct gs_select_env){ root, sel_dest, display_record >= 0 ? &sel_build : NULL, sel_driver, sel_drvlog, "6.8.0", NULL };
}

static char *sel_file(const char *rel)
{
	char p[GS_PATH_MAX];

	gs_pathf(p, sizeof(p), "%s%s", sel_dest, rel);
	return slurp(p);
}

static void test_install_select(void)
{
	/* An installed config as 0.5.0 wrote it: display=boot-gpu, so the boot display keeps its console (off is the default since D147). */
	static const char cfg[] = "bdfs=0000:03:00.0\ndisplay=boot-gpu\n";
	char *out, *text, p[GS_PATH_MAX];


	/* The selection changes: checked, written with the cards' identities, no file copied, the reboot named. */
	select_fixture("select-device", 0, -1, cfg);
	sel_opts.devices[0] = (struct gs_addr){ 0 };
	gs_addr_parse("0000:04:00.0", &sel_opts.devices[0]);
	sel_opts.ndevices = 1;
	CHECK(run_host(select_host, &out) == GS_EXIT_OK && contains(out, "installed " ) && contains(out, "recorded the card at 0000:04:00.0: 10de:2783") &&
	      contains(out, "reboot the machine") && contains(out, "no file was copied"), "device change: %s", out);
	free(out);
	text = sel_file(GS_CONFIG_PATH);
	CHECK(contains(text, "bdfs=0000:04:00.0") && !contains(text, "0000:03:00.0"), "the config names the new card: %s", text);
	free(text);
	text = sel_file(GS_SELECTION);
	CHECK(contains(text, "0000:04:00.0 10de:2783 10de:146d\n") && !contains(text, "0000:03:00.0"), "the record names it: %s", text);
	free(text);
	text = sel_file(GS_MANIFEST);
	CHECK(contains(text, " " GS_SELECTION "\n") && contains(text, " " GS_CONFIG_PATH "\n"), "the manifest lists the record: %s", text);
	free(text);
	gs_pathf(p, sizeof(p), "%s/usr", sel_dest);
	CHECK(!gs_exists(p) && !gs_exists(sel_args), "nothing was copied and the driver step did not run");
	/* The same command again changes nothing. */
	CHECK(run_host(select_host, &out) == GS_EXIT_OK && contains(out, "Nothing changed"), "again: %s", out);
	free(out);

	/* The Ada slot change: a selection that needs another build than the installed one runs the driver step, with --ada-selected
	 * when an Ada card is selected. A record without ada_slot is built again. */
	for (int k = 0; k < 4; k++) {
		static const struct { const char *from, *to, *record; int runs, ada; } t[] = {
			{ "0000:03:00.0", "0000:04:00.0", "", 1, 1 },
			{ "0000:03:00.0", "0000:04:00.0", "ada_placement=0\nada_slot=1\n", 0, 1 },
			{ "0000:04:00.0", "0000:03:00.0", "ada_placement=0\nada_slot=1\n", 1, 0 },
			{ "0000:04:00.0", "0000:03:00.0", "ada_placement=0\nada_slot=0\n", 0, 0 },
		};
		char conf[256], name[64], *rec;

		snprintf(conf, sizeof(conf), "bdfs=%s\n", t[k].from);
		snprintf(name, sizeof(name), "select-ada-placement-%d", k);
		select_fixture(name, 0, 0, conf);
		rec = slurp(sel_build.record);
		writef(sel_build.record, "%s%sdisplay_idx39=0\ngr_caps=1\nblackwell_vfcount=0\ntype_table_rows=" GS_TYPE_TABLE_ACCEPT_ROW "\n", rec ? rec : "", t[k].record);
		free(rec);
		sel_opts.devices[0] = (struct gs_addr){ 0 };
		gs_addr_parse(t[k].to, &sel_opts.devices[0]);
		sel_opts.ndevices = 1;
		CHECK(run_host(select_host, &out) == GS_EXIT_OK, "ada slot case %d: %s", k, out);
		free(out);
		CHECK(gs_exists(sel_args) == t[k].runs, "ada slot case %d: the driver step %s", k, t[k].runs ? "runs" : "does not run");
		if (t[k].runs) {
			text = slurp(sel_args);
			CHECK(contains(text, "--retained --kernel 6.8.0") && contains(text, "--ada-selected") == t[k].ada && !contains(text, "--ada-host-use") &&
			      !contains(text, "--ada-vfs") && !contains(text, "--flavor"),
			      "ada slot case %d: --ada-selected is %s, no host use, no flavor option: %s", k, t[k].ada ? "passed" : "not passed",
			      text ? text : "(none)");
			free(text);
		}
	}

	/*
	 * D183: the Ada rows follow the selected generation and the card's host use. An Ada card selected has the driver step built
	 * with --ada-selected whatever the host display, and with --ada-host-use only when the host uses it: the boot display GPU with
	 * display=boot-gpu, or host_cuda=on. A Blackwell card gets neither. Detects ada-slot left out of a VMs-only Ada host (its
	 * scaled-type VMs then cannot start in NVIDIA's fixed slots), the placement row built without host use (the VMs lose NVIDIA's
	 * fixed slots), or left out with it (the host's own allocations then collide with the VMs' slots).
	 * D185: --display-idx39 goes with the host display on an Ada or Ampere boot GPU, and only then: not with the display off, not
	 * with host CUDA alone, not on a Blackwell card. Detects an Ada host display built without the row (its display never
	 * starts), or the row built for a card or a host that does not show the display.
	 */
	for (int k = 0; k < 8; k++) {
		static const struct { const char *conf; const char *device; int display, ada, host, idx39; const char *record; } t[] = {
			{ "bdfs=0000:04:00.0\ndisplay=off\n", NULL, 0, 1, 0, 0, "ada_placement=1\nada_slot=0\n" },
			{ "bdfs=0000:04:00.0\ndisplay=boot-gpu\n", NULL, 1, 1, 1, 1, "ada_placement=0\nada_slot=0\n" },
			{ "bdfs=0000:04:00.0\ndisplay=off\nhost_cuda=on\n", NULL, 0, 1, 1, 0, "ada_placement=0\nada_slot=0\n" },
			{ "bdfs=0000:04:00.0\ndisplay=off\n", "0x2d04\n", 0, 0, 0, 0, "ada_placement=1\nada_slot=1\n" },
			{ "bdfs=0000:04:00.0\ndisplay=boot-gpu\n", "0x2d04\n", 1, 0, 0, 0, "ada_placement=1\nada_slot=1\n" },
			{ "bdfs=0000:04:00.0\ndisplay=off\nhost_cuda=on\n", "0x2d04\n", 0, 0, 0, 0, "ada_placement=1\nada_slot=1\n" },
			{ "bdfs=0000:04:00.0\ndisplay=off\n", "0x2206\n", 0, 0, 0, 0, "ada_placement=1\nada_slot=1\n" },
			{ "bdfs=0000:04:00.0\ndisplay=boot-gpu\n", "0x2206\n", 1, 0, 0, 1, "ada_placement=0\nada_slot=0\n" },
		};
		char name[64], *rec;

		snprintf(name, sizeof(name), "select-placement-generation-%d", k);
		select_fixture(name, 1, 0, t[k].conf);
		if (t[k].display) { /* the display modules are built from the kept inputs */
			gs_pathf(p, sizeof(p), "%s" GS_INPUTS_DIR "/index", sel_dest);
			writef(p, "companion=/x/c.run\nnvkms=/x/nvkms\n");
		}
		if (t[k].device)
			sim_writef("bus/pci/devices/0000:04:00.0/device", t[k].device);
		rec = slurp(sel_build.record);
		writef(sel_build.record, "%s%sgr_caps=1\nblackwell_vfcount=0\ntype_table_rows=" GS_TYPE_TABLE_ACCEPT_ROW "\n", rec ? rec : "", t[k].record);
		free(rec);
		sel_opts.devices[0] = (struct gs_addr){ 0 };
		gs_addr_parse("0000:04:00.0", &sel_opts.devices[0]);
		sel_opts.ndevices = 1;
		CHECK(run_host(select_host, &out) == GS_EXIT_OK, "placement generation case %d: %s", k, out);
		free(out);
		text = slurp(sel_args);
		CHECK(text && contains(text, "--retained --kernel 6.8.0") && contains(text, " --display ") == t[k].display &&
		      contains(text, "--ada-selected") == t[k].ada && contains(text, "--ada-host-use") == t[k].host &&
		      contains(text, "--display-idx39") == t[k].idx39,
		      "placement generation case %d (%s, %s): --ada-selected is %s, --ada-host-use is %s, --display-idx39 is %s: %s", k,
		      t[k].device ? t[k].device : "Ada\n", t[k].conf, t[k].ada ? "passed" : "not passed", t[k].host ? "passed" : "not passed",
		      t[k].idx39 ? "passed" : "not passed", text ? text : "(none)");
		free(text);
	}

	/*
	 * The build record against what the host needs now (gs_build_choices_stale(), read by check and activation): the boot display
	 * GPU or a card's host use changed after the build. Detects a record that lacks a row the host now needs taken as current, a
	 * row the host no longer needs left unnamed, a stale record that does not name rebuild, and a current record refused.
	 */
	for (int k = 0; k < 6; k++) {
		static const struct { const char *conf; const char *device; int boot; const char *record; const char *named; } t[] = {
			{ "bdfs=0000:04:00.0\ndisplay=boot-gpu\n", NULL, 1, "ada_slot=1\nada_placement=1\ndisplay_idx39=1\n", NULL },
			{ "bdfs=0000:04:00.0\ndisplay=boot-gpu\n", NULL, 1, "ada_slot=1\nada_placement=1\ndisplay_idx39=0\n",
			  "records display_idx39=0, and this host now needs display_idx39=1: the host display is on an Ada or Ampere boot display GPU" },
			{ "bdfs=0000:04:00.0\ndisplay=off\n", NULL, 1, "ada_slot=1\nada_placement=1\ndisplay_idx39=1\n",
			  "records ada_placement=1, and this host now needs ada_placement=0: no selected Ada GPU has host use" },
			{ "bdfs=0000:04:00.0\ndisplay=boot-gpu\n", NULL, 0, "ada_slot=1\nada_placement=0\ndisplay_idx39=0\n", NULL },
			{ "bdfs=0000:04:00.0\ndisplay=off\n", NULL, 0, "ada_slot=0\n", "records ada_slot=0, and this host now needs ada_slot=1: an Ada GPU is selected" },
			{ "bdfs=0000:04:00.0\ndisplay=boot-gpu\n", "0x2d04\n", 1, "ada_slot=0\nada_placement=0\ndisplay_idx39=0\n", NULL },
		};
		struct gs_config now;
		char name[64], why[512] = "", *rec;
		int stale;

		snprintf(name, sizeof(name), "select-stale-choices-%d", k);
		select_fixture(name, t[k].boot, 0, t[k].conf);
		if (t[k].device)
			sim_writef("bus/pci/devices/0000:04:00.0/device", t[k].device);
		rec = slurp(sel_build.record);
		writef(sel_build.record, "%s%s", rec ? rec : "", t[k].record);
		free(rec);
		config_of(&now, t[k].conf);
		stale = gs_build_choices_stale(&sel_build, sel_env.sys, &now, why, sizeof(why));
		CHECK(stale == !!t[k].named && (!t[k].named || (contains(why, t[k].named) && contains(why, "Run: sudo geforce-sriov rebuild"))),
		      "stale choices case %d (%s): %d '%s'", k, t[k].conf, stale, why);
	}

	/*
	 * D160: every build carries the entry-acceptance row and serves the scaled type table. A VF count change does not rebuild a
	 * build that records the row, and a build without it is made again with the row. Detects a rebuild on every VF-count change,
	 * a build without the row kept, or the removed type-table mode or plugin divisor passed again.
	 */
	for (int k = 0; k < 2; k++) {
		static const struct { const char *record; int runs; } t[] = {
			{ "ada_placement=0\nada_slot=1\ntype_table_rows=" GS_TYPE_TABLE_ACCEPT_ROW "\n", 0 },
			{ "ada_placement=0\nada_slot=1\n", 1 },
		};
		char name[64];

		snprintf(name, sizeof(name), "select-scaled-%d", k);
		select_fixture(name, 0, 0, "bdfs=0000:04:00.0\nvfs=2\n");
		writef(sel_build.record, "kernel=6.8.0\nmodule_build_id=deadbeef01020304\ndisplay=0\nhost_cuda=0\ngr_caps=1\nblackwell_vfcount=0\ndisplay_idx39=0\n%s", t[k].record);
		sel_opts.devices[0] = (struct gs_addr){ 0 };
		gs_addr_parse("0000:04:00.0", &sel_opts.devices[0]);
		sel_opts.ndevices = 1;
		CHECK(run_host(select_host, &out) == GS_EXIT_OK, "scaled case %d: %s", k, out);
		free(out);
		CHECK(gs_exists(sel_args) == t[k].runs, "scaled case %d: the driver step %s", k, t[k].runs ? "runs" : "does not run");
		if (t[k].runs) {
			text = slurp(sel_args);
			CHECK(text && contains(text, "--ada-selected --type-table-row " GS_TYPE_TABLE_ACCEPT_ROW) && !contains(text, "--ada-vfs") &&
			      !contains(text, "--type-table ") && !contains(text, "--ada-host-use"),
			      "scaled case %d: the row is passed, no divisor or mode: %s", k, text ? text : "(none)");
			free(text);
		}
	}
	/* The plugin row plugin-gr-caps is part of every build (D174: no switch). A build whose record names gr_caps=0, or none, runs
	 * the driver step with --gr-caps, and one that names gr_caps=1 does not. Detects a build without the row kept, or a rebuild on
	 * every run. */
	for (int k = 0; k < 3; k++) {
		static const struct { const char *record; int runs; } t[] = {
			{ "", 1 },
			{ "gr_caps=1\n", 0 },
			{ "gr_caps=0\n", 1 },
		};
		char name[64];

		snprintf(name, sizeof(name), "select-gr-caps-%d", k);
		select_fixture(name, 0, 0, "bdfs=0000:04:00.0\nvfs=2\n");
		writef(sel_build.record, "kernel=6.8.0\nmodule_build_id=deadbeef01020304\ndisplay=0\nhost_cuda=0\nada_placement=0\nada_slot=1\ndisplay_idx39=0\nblackwell_vfcount=0\n"
			"type_table_rows=" GS_TYPE_TABLE_ACCEPT_ROW "\n%s", t[k].record);
		sel_opts.devices[0] = (struct gs_addr){ 0 };
		gs_addr_parse("0000:04:00.0", &sel_opts.devices[0]);
		sel_opts.ndevices = 1;
		CHECK(run_host(select_host, &out) == GS_EXIT_OK, "gr-caps case %d: %s", k, out);
		free(out);
		CHECK(gs_exists(sel_args) == t[k].runs, "gr-caps case %d: the driver step %s", k, t[k].runs ? "runs" : "does not run");
		if (t[k].runs) {
			text = slurp(sel_args);
			CHECK(text && contains(text, "--gr-caps"), "gr-caps case %d: --gr-caps is passed: %s", k, text ? text : "(none)");
			free(text);
		}
	}

	/* The Blackwell VF count: a selected Blackwell card has the driver step built with --blackwell-vfs and its configured count; a build made for
	 * another count is built again; with no Blackwell card selected the flag is not passed. */
	for (int k = 0; k < 2; k++) {
		static const struct { const char *from, *to, *record; } t[] = {
			{ "0000:03:00.0", "0000:04:00.0", "ada_placement=0\n" },
			{ "0000:04:00.0", "0000:03:00.0", "ada_placement=0\nblackwell_vfcount=4\n" },
		};
		char conf[256], name[64];

		snprintf(conf, sizeof(conf), "bdfs=%s\nvfs=3\n", t[k].from);
		snprintf(name, sizeof(name), "select-bw-vfs-%d", k);
		select_fixture(name, 0, 0, conf);
		sim_writef("bus/pci/devices/0000:04:00.0/device", "0x2d04\n");
		writef(sel_build.record, "kernel=6.8.0\nmodule_build_id=deadbeef01020304\ndisplay=0\nhost_cuda=0\n%s", t[k].record);
		sel_opts.devices[0] = (struct gs_addr){ 0 };
		gs_addr_parse(t[k].to, &sel_opts.devices[0]);
		sel_opts.ndevices = 1;
		CHECK(run_host(select_host, &out) == GS_EXIT_OK, "blackwell vfs case %d: %s", k, out);
		free(out);
		text = slurp(sel_args);
		CHECK(text && contains(text, "--retained --kernel 6.8.0") && contains(text, "--blackwell-vfs 3") == (k == 0) && contains(text, "--blackwell-vfs") == (k == 0),
		      "blackwell vfs case %d: --blackwell-vfs 3 is %s: %s", k, k == 0 ? "passed" : "not passed", text ? text : "(none)");
		free(text);
	}

	/* The activate unit installed earlier gets the start timeout of the new card count; an edited unit is kept. */
	for (int edited = 0; edited < 2; edited++) {
		char unit[GS_PATH_MAX], sha[65], want[64];
		char *t;

		select_fixture(edited ? "select-unit-edited" : "select-unit", 0, -1, cfg);
		gs_pathf(unit, sizeof(unit), "%s%s/" GS_UNIT_ACTIVATE, sel_dest, GS_UNIT_DIR);
		gs_mkdir_p(strrchr(unit, '/') ? (gs_pathf(p, sizeof(p), "%s%s", sel_dest, GS_UNIT_DIR), p) : p, 0755);
		writef(unit, "[Service]\nTimeoutStartSec=%u\nStandardOutput=journal\n", gs_activate_start_timeout_s(1, GS_DEFAULT_VFS));
		if (gs_sha256_file(unit, sha))
			die(unit);
		gs_pathf(p, sizeof(p), "%s" GS_MANIFEST, sel_dest);
		t = slurp(p);
		writef(p, "%sf %s %s/" GS_UNIT_ACTIVATE "\n", t, sha, GS_UNIT_DIR);
		free(t);
		if (edited)
			writef(unit, "[Service]\nTimeoutStartSec=77\n");
		sel_opts.devices[0] = (struct gs_addr){ 0 };
		sel_opts.devices[1] = (struct gs_addr){ 0 };
		gs_addr_parse("0000:03:00.0", &sel_opts.devices[0]);
		gs_addr_parse("0000:04:00.0", &sel_opts.devices[1]);
		sel_opts.ndevices = 2;
		CHECK(run_host(select_host, &out) == GS_EXIT_OK, "two cards: %s", out);
		free(out);
		t = slurp(unit);
		snprintf(want, sizeof(want), "TimeoutStartSec=%u\n", edited ? 77u : gs_activate_start_timeout_s(2, GS_DEFAULT_VFS));
		CHECK(t && contains(t, want) && contains(t, "StandardOutput=journal\n") == !edited,
		      "%s unit: the start timeout of two cards, the rest of the unit as it was: %s", edited ? "edited" : "installed", t ? t : "(missing)");
		free(t);
	}

	/* The record alone (the cards were selected before the record existed): no reboot. */
	select_fixture("select-record", 0, -1, cfg);
	sel_opts.devices[0] = (struct gs_addr){ 0 };
	gs_addr_parse("0000:03:00.0", &sel_opts.devices[0]);
	sel_opts.ndevices = 1;
	CHECK(run_host(select_host, &out) == GS_EXIT_OK && contains(out, "only the record of the cards changed") &&
	      contains(out, "reboot the machine if an earlier change still waits for it"), "record only: %s", out);
	free(out);

	/* An address that cannot be selected stops before anything is written. */
	select_fixture("select-refused", 0, -1, cfg);
	gs_addr_parse("0000:09:00.0", &sel_opts.devices[0]);
	sel_opts.ndevices = 1;
	CHECK(run_host(select_host, &out) == GS_EXIT_REFUSED && contains(out, "refused --device: 0000:09:00.0: no such PCI function"), "%s", out);
	free(out);
	text = sel_file(GS_CONFIG_PATH);
	gs_pathf(p, sizeof(p), "%s" GS_SELECTION, sel_dest);
	CHECK(contains(text, "bdfs=0000:03:00.0") && !gs_exists(p), "config and record untouched: %s", text);
	free(text);
	/*
	 * A Blackwell card on the bus: the package-owned registry file is written with the host dword; a modprobe.d file of another
	 * name that sets NVreg_RegistryDwords without the key would override it, so the selection refuses before anything is written.
	 */
	select_fixture("select-registry", 0, -1, cfg);
	make_card(sel_env.sys, &topo_third, gpu_bw05, 0, "0/1");
	gs_addr_parse("0000:04:00.0", &sel_opts.devices[0]);
	sel_opts.ndevices = 1;
	gs_pathf(p, sizeof(p), "%s" GS_REGISTRY_OPTION_PATH, sel_dest);
	CHECK(run_host(select_host, &out) == GS_EXIT_OK, "a Blackwell card on the bus: %s", out);
	free(out);
	text = slurp(p);
	CHECK(text && strcmp(text, "options nvidia NVreg_RegistryDwords=\"" GS_REGISTRY_ITEM "\"\n") == 0, "the registry file: %s", text ? text : "(missing)");
	free(text);
	select_fixture("select-registry-other", 0, -1, cfg);
	make_card(sel_env.sys, &topo_third, gpu_bw05, 0, "0/1");
	gs_pathf(p, sizeof(p), "%s" GS_MODPROBE_DIR "/other.conf", sel_dest);
	writef(p, "options nvidia NVreg_RegistryDwords=\"RmFoo=0x1\"\n");
	gs_addr_parse("0000:04:00.0", &sel_opts.devices[0]);
	sel_opts.ndevices = 1;
	CHECK(run_host(select_host, &out) == GS_EXIT_REFUSED && contains(out, "other.conf sets NVreg_RegistryDwords without " GS_REGISTRY_ITEM), "another file sets the registry dwords: %s", out);
	free(out);
	gs_pathf(p, sizeof(p), "%s" GS_REGISTRY_OPTION_PATH, sel_dest);
	text = sel_file(GS_CONFIG_PATH);
	CHECK(text && contains(text, "bdfs=0000:03:00.0") && !gs_exists(p), "the refusal wrote nothing: %s", text ? text : "(missing)");
	free(text);
	/* A modprobe.d file of another name that sets NVreg_RegistryDwordsPerDevice would replace the scheduler's RmPVMRL: refused, nothing written. */
	select_fixture("select-registry-per-device", 0, -1, cfg);
	gs_pathf(p, sizeof(p), "%s" GS_MODPROBE_DIR "/other.conf", sel_dest);
	writef(p, "options nvidia NVreg_RegistryDwordsPerDevice=\"pci=0000:03:00.0;RmFoo=0x1\"\n");
	sel_opts.sched_set = 1;
	sel_opts.sched.policy = GS_SCHED_EQUAL_SHARE;
	CHECK(run_host(select_host, &out) == GS_EXIT_REFUSED && contains(out, "other.conf sets NVreg_RegistryDwordsPerDevice"),
	      "another file sets the per-device registry dwords: %s", out);
	free(out);
	gs_pathf(p, sizeof(p), "%s" GS_REGISTRY_OPTION_PATH, sel_dest);
	text = sel_file(GS_CONFIG_PATH);
	CHECK(text && !contains(text, "scheduler") && !gs_exists(p), "the refusal wrote nothing: %s", text ? text : "(missing)");
	free(text);
	/*
	 * D177: a hand-written equal share on the GPU that shows the host display. Detects an RmPVMRL written for it (the display
	 * server then gets no GPU time at the next boot) and a refusal that does not name both ways out.
	 */
	select_fixture("select-share-display", 1, -1, "bdfs=0000:04:00.0\ndisplay=boot-gpu\nscheduler.0000:04:00.0=equal-share\n");
	gs_addr_parse("0000:04:00.0", &sel_opts.devices[0]);
	sel_opts.ndevices = 1;
	CHECK(run_host(select_host, &out) == GS_EXIT_REFUSED &&
	      contains(out, "refused, nothing changed: 0000:04:00.0 shows the host display (console or desktop), and equal share") &&
	      contains(out, "(scheduler.0000:04:00.0=best-effort)") && contains(out, "turn the host display off (display=off)"),
	      "equal share beside the host display: %s", out);
	free(out);
	gs_pathf(p, sizeof(p), "%s" GS_REGISTRY_OPTION_PATH, sel_dest);
	CHECK(!gs_exists(p), "no RmPVMRL was written");
	/* --disable-d3cold needs a laptop GPU among the selected. */
	select_fixture("select-d3cold", 0, -1, cfg);
	sel_opts.disable_d3cold = 1;
	CHECK(run_host(select_host, &out) == GS_EXIT_USAGE, "d3cold without a laptop GPU: %s", out);
	free(out);
	/* A host with no selection yet needs the source folder: it enables the boot units. */
	select_fixture("select-none", 0, -1, "ari=on\n");
	gs_addr_parse("0000:03:00.0", &sel_opts.devices[0]);
	sel_opts.ndevices = 1;
	CHECK(run_host(select_host, &out) == GS_EXIT_REFUSED && contains(out, "no GPU is selected yet"), "%s", out);
	free(out);
	/* A config this tool did not write is left alone. */
	select_fixture("select-foreign", 0, -1, cfg);
	gs_pathf(p, sizeof(p), "%s" GS_MANIFEST, sel_dest);
	writef(p, "%s", "");
	gs_addr_parse("0000:04:00.0", &sel_opts.devices[0]);
	sel_opts.ndevices = 1;
	CHECK(run_host(select_host, &out) == GS_EXIT_REFUSED && contains(out, "was not written by geforce-sriov"), "%s", out);
	free(out);

	/* The boot display joins the selection and the installed build has no display modules: with no kept inputs, the two forms. */
	select_fixture("select-display-refused", 1, 0, cfg);
	gs_addr_parse("0000:04:00.0", &sel_opts.devices[0]);
	sel_opts.ndevices = 1;
	CHECK(run_host(select_host, &out) == GS_EXIT_REFUSED && contains(out, "no earlier install kept them") &&
	      contains(out, "sudo geforce-sriov install --device 0000:04:00.0 --display=off\n") &&
	      contains(out, "sudo ./geforce-sriov install --device 0000:04:00.0 --vgpu-bundle PATH --nvkms-source PATH") &&
	      !gs_exists(sel_args), "display, nothing kept: %s", out);
	free(out);
	text = sel_file(GS_CONFIG_PATH);
	CHECK(contains(text, "bdfs=0000:03:00.0"), "the config is as it was: %s", text);
	free(text);
	/* With the inputs kept the driver step runs, as rebuild runs it, before the config is written. */
	select_fixture("select-display", 1, 0, cfg);
	gs_pathf(p, sizeof(p), "%s" GS_INPUTS_DIR "/index", sel_dest);
	writef(p, "companion=/x/c.run\nnvkms=/x/nvkms\n");
	gs_addr_parse("0000:04:00.0", &sel_opts.devices[0]);
	sel_opts.ndevices = 1;
	CHECK(run_host(select_host, &out) == GS_EXIT_OK && contains(out, "Display: on for the selected boot-display GPU 0000:04:00.0 (display=boot-gpu)") &&
	      contains(out, "== NVIDIA's files:") && contains(out, "NVIDIA's modules for 6.8.0 were rebuilt and installed (nvidia, nvidia-modeset, nvidia-drm)") &&
	      contains(out, "The reboot loads them") && !contains(out, "no file was copied"), "display, inputs kept: %s", out);
	free(out);
	text = slurp(sel_args);
	CHECK(contains(text, "--retained --kernel 6.8.0 --display --no-host-cuda --ada-selected"), "the driver step builds the display modules, for an Ada card: %s", text ? text : "(none)");
	free(text);
	text = sel_file(GS_CONFIG_PATH);
	CHECK(contains(text, "bdfs=0000:04:00.0"), "then the config is written: %s", text);
	free(text);
	/* Leaving the display out of a build that has it: the driver step without it, and display=off in the config. */
	select_fixture("select-nodisplay", 0, 1, cfg);
	sel_opts.display_set = 1;
	sel_opts.display = GS_DISPLAY_OFF;
	CHECK(run_host(select_host, &out) == GS_EXIT_OK && contains(out, "Display: not enabled.") &&
	      contains(out, "NVIDIA's modules for 6.8.0 were rebuilt and installed (nvidia)") && !contains(out, "no file was copied"), "--no-display: %s", out);
	free(out);
	text = slurp(sel_args);
	CHECK(contains(text, "--kernel 6.8.0 --no-display --no-host-cuda"), "the driver step leaves the display modules out: %s", text ? text : "(none)");
	free(text);
	text = sel_file(GS_CONFIG_PATH);
	CHECK(contains(text, "display=off") && contains(text, "bdfs=0000:03:00.0"), "display=off, the selection kept: %s", text);
	free(text);
	/* A driver step that refuses leaves the config alone. */
	select_fixture("select-driver-fails", 0, 1, cfg);
	writef(sel_driver, "#!/bin/sh\necho 'geforce-sriov-driver: refused: no headers' >&2\nexit 3\n");
	sel_opts.display_set = 1;
	sel_opts.display = GS_DISPLAY_OFF;
	CHECK(run_host(select_host, &out) == GS_EXIT_REFUSED && contains(out, "NVIDIA's module and plugin are as they were, and the config is not written"), "%s", out);
	free(out);
	text = sel_file(GS_CONFIG_PATH);
	CHECK(!contains(text, "display=off"), "the config is as it was: %s", text);
	free(text);

	/*
	 * The installed copy takes only the options that copy no file; everything else is refused, named by its flag. (main refuses a
	 * user before this check, so it is judged directly.) named NULL: taken.
	 */
	{
		/* --host-desktop=off is the installed default (off) and changes nothing, so the installed copy takes it. */
		static const char *const named[] = { "", "--vfs N", "--host-cuda=on", "--ari", "--skip-driver", "--prefix", "--host-desktop=on",
						     NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL };
		struct gs_config icfg;
		char bad[256], inert[256];

		gs_config_defaults(&icfg);
		for (unsigned int i = 0; i < sizeof(named) / sizeof(named[0]); i++) {
			struct gs_install_opts o;
			int takes;

			memset(&o, 0, sizeof(o));
			o.ov.ari = o.ov.msix = GS_SW_UNSET;
			switch (i) {
			case 1: o.vfs = 3; break;
			case 2: o.host_cuda_set = o.host_cuda = 1; break;
			case 3: o.ndevices = 1; o.ov.ari = GS_SW_OFF; break;
			case 4: o.skip_driver = 1; break;
			case 5: o.ndevices = 1; o.prefix = "/usr"; break;
			case 6: o.ndevices = 1; o.host_desktop_set = 1; o.host_desktop = GS_DESKTOP_ON; break;
			case 7: o.host_desktop_set = 1; o.host_desktop = GS_DESKTOP_OFF; break;
			case 8: o.ndevices = 1; break;
			case 9: o.disable_d3cold = 1; break;
			case 10: o.display_set = 1; o.display = GS_DISPLAY_OFF; break;
			case 11: o.ndevices = 1; o.display_set = 1; o.display = GS_DISPLAY_BOOT_GPU; break;
			case 12: o.ncard = 1; break;
			case 13: o.sched_set = 1, o.sched.policy = GS_SCHED_EQUAL_SHARE; break;
			/* The options of a printed setup command whose values are the installed ones (the defaults). */
			case 14: o.ndevices = 1; o.ov.ari = o.ov.msix = GS_SW_ON; o.host_cuda_set = 1; break;
			}
			takes = gs_installed_copy_takes(&o, &icfg, bad, sizeof(bad), inert, sizeof(inert));
			CHECK(named[i] ? !takes && strstr(bad, named[i]) : takes && !bad[0], "installed copy, case %u: takes %d, refuses '%s'", i, takes, bad);
		}
		/*
		 * From a person (no --from-setup) only the forms the CLI prints itself: --device (with --disable-d3cold or
		 * --display=off), or --guest-tools-iso FILE alone. Detects a settings change taken without setup, or a printed
		 * recovery form refused. Every other change is setup's.
		 */
		for (unsigned int i = 0; i < 9; i++) {
			static const int person_takes[] = { 1, 1, 1, 1, 0, 0, 0, 0, 0 };
			struct gs_install_opts o;
			int takes;

			memset(&o, 0, sizeof(o));
			o.ov.ari = o.ov.msix = GS_SW_UNSET;
			switch (i) {
			case 0: o.ndevices = 1; break;
			case 1: o.ndevices = 2; o.disable_d3cold = 1; break;
			case 2: o.ndevices = 1; o.display_set = 1; o.display = GS_DISPLAY_OFF; break;
			case 3: o.guest_iso = "/x.iso"; break;
			case 4: o.ndevices = 1; o.ncard = 1; break;
			case 5: o.ndevices = 1; o.type = 1519; break;
			case 6: o.display_set = 1; o.display = GS_DISPLAY_OFF; break;
			case 7: o.ndevices = 1; o.sched_set = 1, o.sched.policy = GS_SCHED_EQUAL_SHARE; break;
			case 8: o.ndevices = 1; o.driver_file = "/x.run"; break;
			}
			takes = gs_installed_copy_person(&o, &icfg, bad, sizeof(bad));
			CHECK(takes == person_takes[i] && (takes || bad[0]), "installed copy from a person, case %u: takes %d, refuses '%s'", i, takes, bad);
		}
	}

	/*
	 * D165: the frame-rate cap keeper's units are on the host only while a card has a cap of its own, on a Proxmox host. A cap change from
	 * the installed copy places them, and taking the cap away removes them. Detects: the units on every Proxmox host, units left behind
	 * after the last cap goes, units on a host without Proxmox, and a service that does not run the installed program.
	 */
	{
		char path_unit[GS_PATH_MAX], service_unit[GS_PATH_MAX], pve[GS_PATH_MAX], want[GS_PATH_MAX + 64], *slash;

		select_fixture("select-keeper", 0, -1, cfg);
		gs_pathf(pve, sizeof(pve), "%s/usr/lib/systemd/system/pve-guests.service", sel_dest);
		writef(pve, "[Service]\nExecStart=/bin/true\n");
		gs_pathf(path_unit, sizeof(path_unit), "%s/etc/systemd/system/" GS_UNIT_RETYPE_PATH, sel_dest);
		gs_pathf(service_unit, sizeof(service_unit), "%s/etc/systemd/system/" GS_UNIT_RETYPE, sel_dest);
		gs_copy(want, sizeof(want), sel_driver);
		if ((slash = strrchr(want, '/')))
			*slash = '\0';
		snprintf(want + strlen(want), sizeof(want) - strlen(want), "/geforce-sriov retype\n");
		sel_opts.ncard = 1;
		gs_addr_parse("0000:03:00.0", &sel_opts.card[0].pf);
		gs_frl_parse("off", &sel_opts.card[0].frl);
		CHECK(run_host(select_host, &out) == GS_EXIT_OK && gs_exists(path_unit) && gs_exists(service_unit), "a cap on a Proxmox host places the keeper: %s", out);
		free(out);
		text = slurp(service_unit);
		CHECK(text && contains(text, "\nExecStart=") && contains(text, want) && !contains(text, "@"), "the keeper runs the installed program: %s", text ? text : "(missing)");
		free(text);
		text = sel_file(GS_MANIFEST);
		CHECK(contains(text, " /etc/systemd/system/" GS_UNIT_RETYPE_PATH "\n") && contains(text, " /etc/systemd/system/" GS_UNIT_RETYPE "\n"),
		      "the manifest lists the keeper, so uninstall removes it: %s", text);
		free(text);
		gs_frl_parse("default", &sel_opts.card[0].frl);
		CHECK(run_host(select_host, &out) == GS_EXIT_OK && !gs_exists(path_unit) && !gs_exists(service_unit) &&
		      contains(out, "no selected GPU has its frame-rate cap off"), "the last cap removed takes the keeper away: %s", out);
		free(out);
		text = sel_file(GS_MANIFEST);
		CHECK(!contains(text, GS_UNIT_RETYPE), "and the manifest no longer lists it: %s", text);
		free(text);
		unlink(pve);
		gs_frl_parse("off", &sel_opts.card[0].frl);
		CHECK(run_host(select_host, &out) == GS_EXIT_OK && !gs_exists(path_unit) && !gs_exists(service_unit), "no keeper without Proxmox: %s", out);
		free(out);
	}
}

/*
 * Own section, so the runs of test_install_select keep their numbers in the trace against 0.4.3: the selection change under setup
 * prints no closing instructions of its own.
 */
static void test_select_from_setup(void)
{
	static const char cfg[] = "bdfs=0000:03:00.0\n";
	char *out;

	select_fixture("select-from-setup", 0, 0, cfg);
	sel_opts.devices[0] = (struct gs_addr){ 0 };
	gs_addr_parse("0000:04:00.0", &sel_opts.devices[0]);
	sel_opts.ndevices = 1;
	sel_opts.from_setup = 1;
	CHECK(run_host(select_host, &out) == GS_EXIT_OK && contains(out, "The selection is saved, and NVIDIA's modules for ") &&
	      !contains(out, "reboot the machine") && !contains(out, "restart"), "from setup: %s", out);
	free(out);
	/* The branch setup hits from the installed copy when the build already fits: no driver step, the config only. */
	select_fixture("select-from-setup-config", 0, -1, cfg);
	sel_opts.devices[0] = (struct gs_addr){ 0 };
	gs_addr_parse("0000:04:00.0", &sel_opts.devices[0]);
	sel_opts.ndevices = 1;
	sel_opts.from_setup = 1;
	CHECK(run_host(select_host, &out) == GS_EXIT_OK && contains(out, "The selection is saved, and no file was copied.") &&
	      !contains(out, "reboot the machine") && !contains(out, "restart"), "from setup, config only: %s", out);
	free(out);
	/*
	 * The closing line follows the keys the command changed (N11): the scheduler is NVIDIA's registry setting RmPVMRL, which its
	 * module reads when it loads, so it waits for the next boot as a new selection does, and the registry file carries it.
	 */
	select_fixture("select-closing-scheduler", 0, -1, cfg);
	set_section("select-from-setup-config");
	sel_opts.sched_set = 1;
	sel_opts.sched.policy = GS_SCHED_EQUAL_SHARE;
	CHECK(run_host(select_host, &out) == GS_EXIT_OK && contains(out, "It takes effect at the next boot: reboot the machine.") &&
	      !contains(out, "Activation applies them"), "a scheduler-only change closes with the reboot: %s", out);
	free(out);
	{
		char p[GS_PATH_MAX], *text;

		gs_pathf(p, sizeof(p), "%s" GS_REGISTRY_OPTION_PATH, sel_dest);
		text = slurp(p);
		CHECK(text && strcmp(text, "options nvidia NVreg_RegistryDwordsPerDevice=\"pci=0000:03:00.0;RmPVMRL=0x00000001\"\n") == 0,
		      "the registry file carries RmPVMRL for the selected card: %s", text ? text : "(missing)");
		free(text);
	}
	select_fixture("select-closing-selection", 0, -1, cfg);
	set_section("select-from-setup-config");
	sel_opts.devices[0] = (struct gs_addr){ 0 };
	gs_addr_parse("0000:04:00.0", &sel_opts.devices[0]);
	sel_opts.ndevices = 1;
	CHECK(run_host(select_host, &out) == GS_EXIT_OK && contains(out, "The selection is saved, and no file was copied. It takes effect at the next boot: reboot the machine."),
	      "a new selection closes with the reboot of 0.4.3: %s", out);
	free(out);
}

/* A card of a generation whose capabilities the board does not hide must show SR-IOV by itself to be selectable (Blackwell). */
static void test_blackwell_selectable(void)
{
	char root[GS_PATH_MAX], why[256];
	struct gs_addr pf;
	struct gs_card c;

	gs_addr_parse("0000:03:00.0", &pf);
	fixture("sel-bw", &topo_default, gpu_bw_03, 0, "0/1", root, sizeof(root));
	gs_card_inspect(root, &pf, &c);
	CHECK(gs_check_selectable(&c, why, sizeof(why)) == 0, "a Blackwell card with SR-IOV is selectable: %s", why);
	fixture("sel-bw-none", &topo_default, gpu_bw_03, 0, NULL, root, sizeof(root));
	gs_card_inspect(root, &pf, &c);
	CHECK(gs_check_selectable(&c, why, sizeof(why)) != 0 &&
	      strcmp(why, "0000:03:00.0: this card shows no SR-IOV capability. Run `sudo geforce-sriov report` for the full report.") == 0,
	      "a Blackwell card without SR-IOV: %s", why);
	fixture("sel-ada", &topo_default, gpu_ada, 0, NULL, root, sizeof(root));
	gs_card_inspect(root, &pf, &c);
	CHECK(gs_check_selectable(&c, why, sizeof(why)) == 0, "an Ada card hides its capability and is selectable without it: %s", why);
}

/* ---- install on a Blackwell host ---- */

static const struct fx_fn gpu_bw_03_late[] = {
	{ "0000:03:00.0", "2d04", "030000", "nvidia" },
	{ "0000:03:00.1", "22bc", "040300", "snd_hda_intel" },
	{ NULL, NULL, NULL, NULL }
};

static int bw_tail_host(void)
{
	struct gs_install_tail t = { wk_run, NULL, wk_root, wk_sys, wk_scratch, "6.8.0", 0, 0, 0, 0 };

	return gs_install_tail(&t, &wk_cfg);
}

static void test_install_blackwell(void)
{
	static const char drop[] = "/etc/systemd/system/nvidia-vgpud.service.d/" GS_VGPUD_DROPIN_NAME;
	char stage[GS_PATH_MAX], p[GS_PATH_MAX], sha[65], *out, *text;
	int rc;

	/* The vgpud drop-in: the ordering line and the identity hook in its preload line. */
	gs_pathf(stage, sizeof(stage), "%s/stage-dropin", tmp);
	stage_install(&out, stage);
	free(out);
	gs_pathf(p, sizeof(p), "%s%s", stage, drop);
	text = slurp(p);
	CHECK(text && contains(text, "ExecStartPre=/usr/bin/geforce-sriov check --daemon-ready\n") &&
	      contains(text, "Environment=LD_PRELOAD=/usr/lib/geforce-sriov/libgeforce_sriov.so\n"), "the vgpud drop-in: %s", text ? text : "(missing)");
	free(text);

	/* The tail on a host with a Blackwell card only: no livepatch DKMS step and no other DKMS package. */
	wk_new("bw", "kernel=6.8.0\n", "bdfs=0000:03:00.0\n");
	make_card(wk_sys, &topo_default, gpu_bw_03_late, 0, "0/1");
	rc = run_host(bw_tail_host, &out);
	CHECK(rc == GS_EXIT_OK && !contains(out, "R dkms add -m geforce-sriov -v " GS_VERSION "\n") &&
	      !contains(out, "R dkms build -m geforce-sriov -v " GS_VERSION) && !contains(out, "R dkms install -m geforce-sriov -v " GS_VERSION) &&
	      contains(out, "R systemctl enable " GS_UNIT_LIVEPATCH "\n"),
	      "Blackwell only, no livepatch step (exit %d): %s", rc, out);
	free(out);

	/* The same host with room above the card for the raise: the livepatch DKMS step runs. */
	wk_new("bw-raise", "kernel=6.8.0\n", "bdfs=0000:03:00.0\n");
	make_card(wk_sys, &topo_default, gpu_bw_03_late, 0, "0/1");
	set_bridge_windows(wk_sys, &topo_default, 18, 20000);
	{
		unsigned char cfg[4096] = { 0 };

		cfg[0x100] = 0x10;
		cfg[0x102] = 0x01;
		cfg[0x10c] = cfg[0x10e] = 1;
		gs_pathf(p, sizeof(p), "%s/devices/pci0000:00/0000:00:02.0/0000:03:00.0/config", wk_sys);
		write_bin(p, cfg, sizeof(cfg));
	}
	gs_pathf(p, sizeof(p), "%s/devices/pci0000:00/0000:00:02.0/0000:03:00.0/resource", wk_sys);
	/* a 16 GiB BAR and a 32 MiB BAR (16416 MiB), the VF BARs 0, 2 and 4 assigned for the one VF of the register (256 KiB, 256 MiB, 32 MiB) */
	writef(p, "0x0000000038000000 0x0000000038ffffff 0x0000000000040200\n0x0000003800000000 0x0000003bffffffff 0x000000000014220c\n"
		  "0x0 0x0 0x0\n0x0000003c00000000 0x0000003c01ffffff 0x000000000014220c\n0x0 0x0 0x0\n0x0 0x0 0x0\n0x0 0x0 0x0\n"
		  "0x0000003900000000 0x000000390003ffff 0x000000000014220c\n0x0 0x0 0x0\n0x0000003a00000000 0x0000003a0fffffff 0x000000000014220c\n0x0 0x0 0x0\n"
		  "0x0000003b00000000 0x0000003b01ffffff 0x000000000014220c\n0x0 0x0 0x0\n");
	gs_pathf(p, sizeof(p), "%s/bus/pci/devices/0000:03:00.0/sriov_offset", wk_sys);
	writef(p, "2\n");
	gs_pathf(p, sizeof(p), "%s/bus/pci/devices/0000:03:00.0/sriov_stride", wk_sys);
	writef(p, "1\n");
	rc = run_host(bw_tail_host, &out);
	CHECK(rc == GS_EXIT_OK && contains(out, "R dkms add -m geforce-sriov -v " GS_VERSION "\n") && contains(out, "R dkms install -m geforce-sriov -v " GS_VERSION),
	      "Blackwell with a raise, the livepatch step runs (exit %d): %s", rc, out);
	free(out);

	/* A livepatch registration and tree that an earlier install left are removed, the unchanged copies only. */
	wk_new("bw-left", "kernel=6.8.0\n", "bdfs=0000:03:00.0\n");
	make_card(wk_sys, &topo_default, gpu_bw_03_late, 0, "0/1");
	gs_pathf(p, sizeof(p), "%s/var/lib/dkms/geforce-sriov/" GS_VERSION, wk_root);
	gs_mkdir_p(p, 0755);
	gs_pathf(p, sizeof(p), "%s/usr/src/geforce-sriov-" GS_VERSION "/Kbuild", wk_root);
	writef(p, "obj-m := x.o\n");
	if (gs_sha256_file(p, sha))
		die(p);
	gs_pathf(p, sizeof(p), "%s" GS_MANIFEST, wk_root);
	writef(p, "d - /usr/src/geforce-sriov-" GS_VERSION "\nf %s /usr/src/geforce-sriov-" GS_VERSION "/Kbuild\n", sha);
	rc = run_host(bw_tail_host, &out);
	gs_pathf(p, sizeof(p), "%s/usr/src/geforce-sriov-" GS_VERSION "/Kbuild", wk_root);
	text = wk_file(GS_MANIFEST);
	CHECK(rc == GS_EXIT_OK && contains(out, "R dkms remove geforce-sriov/" GS_VERSION " --all\n") &&
	      contains(out, "The livepatch module geforce_sriov is not needed on this host now") && !gs_exists(p) &&
	      !contains(text, "/usr/src/geforce-sriov-" GS_VERSION), "the livepatch registration and tree are removed (exit %d): %s %s", rc, out, text);
	free(text);
	free(out);
}

/* ---- the Blackwell pages of status and the host check, on fixture roots ---- */

static void test_blackwell_status(void)
{
	char *out;
	int rc;

	/* A Blackwell-only host needs no livepatch; the card's own TotalVFs is the VF line. */
	wka_host("bw-status", gpu_bw_03, "bdfs=0000:03:00.0\n");
	sim_remove("module/geforce_sriov");
	sim_writef("bus/pci/devices/0000:03:00.0/sriov_totalvfs", "1\n");
	rc = wks_status(wka_root, "bdfs=0000:03:00.0\n", &wka_src, &out);
	CHECK(contains(out, "geforce-sriov kernel module: not needed (no selected GPU needs it)\n") && !contains(out, "\nlivepatch:") &&
	      contains(out, "  VFs configured: hardware default 1, geforce-sriov presents 1 (default)\n"), "Blackwell only (exit %d): %s", rc, out);
	free(out);
	sim_remove("bus/pci/devices/0000:03:00.0/sriov_totalvfs");
	rc = wks_status(wka_root, "bdfs=0000:03:00.0\n", &wka_src, &out);
	CHECK(contains(out, "  VFs configured: the card's own TotalVFs, at most 4 (default)\n"), "Blackwell, SR-IOV not shown (exit %d): %s", rc, out);
	free(out);
}

/* The host check of a Blackwell card: no livepatch, the registry dword row by whether a modprobe.d file carries it, and the SR-IOV FAIL row. */
static void test_blackwell_hostcheck(void)
{
	char root[GS_PATH_MAX], cfg[GS_PATH_MAX], mdir[GS_PATH_MAX], p[GS_PATH_MAX], *out;
	struct gs_diag_opts extra;
	int rc;

	memset(&extra, 0, sizeof(extra));
	fixture("bw-hc", &topo_default, gpu_bw_03, 0, "0/1", root, sizeof(root));
	gs_pathf(cfg, sizeof(cfg), "%s/config", root);
	writef(cfg, "bdfs=0000:03:00.0\n");
	gs_pathf(mdir, sizeof(mdir), "%s/modprobe.d", root);
	gs_pathf(p, sizeof(p), "%s/x.conf", mdir);
	writef(p, "options nvidia NVreg_EnableGpuFirmware=0\n");
	extra.modprobe_dir = mdir;
	rc = run_hostcheck(&out, GS_HOSTCHECK_PRE, root, cfg, &extra);
	CHECK(contains(out, "[INFO] no modprobe.d file sets NVreg_RegistryDwords with " GS_REGISTRY_ITEM ", which a Blackwell card's host driver needs; install writes ") &&
	      !contains(out, "CONFIG_LIVEPATCH"), "Blackwell, no registry dword (exit %d): %s", rc, out);
	free(out);
	writef(p, "options nvidia NVreg_RegistryDwords=\"" GS_REGISTRY_ITEM "\"\n");
	rc = run_hostcheck(&out, GS_HOSTCHECK_PRE, root, cfg, &extra);
	CHECK(contains(out, "[OK  ] ") && contains(out, "/x.conf sets NVreg_RegistryDwords with " GS_REGISTRY_ITEM ", which a Blackwell card's host driver needs\n"),
	      "Blackwell, the dword is set (exit %d): %s", rc, out);
	free(out);
	/* No SR-IOV capability: a FAIL row. */
	fixture("bw-hc-nosriov", &topo_default, gpu_bw_03, 0, NULL, root, sizeof(root));
	gs_pathf(cfg, sizeof(cfg), "%s/config", root);
	writef(cfg, "bdfs=0000:03:00.0\n");
	rc = run_hostcheck(&out, GS_HOSTCHECK_PRE, root, cfg, NULL);
	CHECK(rc == GS_EXIT_REFUSED &&
	      contains(out, "[FAIL] 0000:03:00.0: this GPU shows no SR-IOV capability. Run `sudo geforce-sriov report` for the full report.\n"),
	      "no SR-IOV (exit %d): %s", rc, out);
	free(out);
}

/* The VF count: Ada's raw 1 counts as 4, and 4 is the ceiling on every generation. */
static void test_vfs_ceiling(void)
{
	const struct gs_device *ada = gs_device_lookup(0x2783), *amp = gs_device_lookup(0x2206), *bw = gs_device_lookup(0x2d04);
	struct gs_config cfg;
	char why[512];

	gs_config_defaults(&cfg);
	CHECK(gs_effective_vfs(ada, &cfg, NULL, 1) == 4, "Ada, default count");
	CHECK(gs_effective_vfs(amp, &cfg, NULL, 16) == 4, "Ampere, default count");
	CHECK(gs_effective_vfs(bw, &cfg, NULL, 1) == 1 && gs_effective_vfs(bw, &cfg, NULL, 8) == 4 &&
	      gs_effective_vfs(bw, &cfg, NULL, 0) == 0, "Blackwell takes the count the card reads, at most the default 4");
	cfg.vfs = 2;
	CHECK(gs_effective_vfs(ada, &cfg, NULL, 1) == 2 && gs_effective_vfs(bw, &cfg, NULL, 8) == 2, "vfs=2");
	gs_vfs_describe(ada, &cfg, NULL, why, sizeof(why));
	CHECK(strcmp(why, "hardware default 1, geforce-sriov presents 2 (vfs=2)") == 0, "describe: %s", why);
	cfg.vfs = 4;
	CHECK(gs_vfs_check(ada, &cfg, NULL, why, sizeof(why)) == 0 && gs_vfs_check(bw, &cfg, NULL, why, sizeof(why)) == 0, "vfs=4 is the ceiling");
	cfg.vfs = 5;
	CHECK(gs_vfs_check(ada, &cfg, NULL, why, sizeof(why)) == -1 &&
	      strcmp(why, "vfs=5 is above the 4 VFs an Ada card presents: its VFs sit on functions 4 to 7 of the slot, as ARI decoding in the GPU does not work") == 0,
	      "vfs=5 on Ada: %s", why);
	CHECK(gs_vfs_check(amp, &cfg, NULL, why, sizeof(why)) == -1 && contains(why, "an Ampere card presents") && contains(why, "ARI decoding"),
	      "vfs=5 on Ampere: refused naming ARI, as on Ada: %s", why);
	CHECK(gs_vfs_check(bw, &cfg, NULL, why, sizeof(why)) == 0, "vfs=5 on Blackwell: judged against the card, not refused here: %s", why);
	cfg.vfs = 0;
	CHECK(gs_vfs_check(ada, &cfg, NULL, why, sizeof(why)) == 0 && gs_vfs_check(bw, &cfg, NULL, why, sizeof(why)) == 0,
	      "no vfs line: the default is silently the ceiling");
}

/*
 * An Ada card (the board's TotalVFs reads 1): the VF count is the default 4, or vfs, in every place: the livepatch plan,
 * `status`, the host check and its refusal above the ceiling.
 */
static void test_ada_vf_count(void)
{
	struct gs_diag_opts extra;
	struct gs_addr pfs[GS_CFG_MAX_BDFS];
	struct gs_config cfg;
	unsigned int vfs;
	char *out, cpath[GS_PATH_MAX];
	int rc;

	wka_host("ada-vf-count", gpu_ada, "bdfs=0000:03:00.0\n");
	config_of(&cfg, "bdfs=0000:03:00.0\n");
	CHECK(gs_livepatch_pfs(wka_root, &cfg, NULL, pfs, &vfs) == 1 && vfs == 4, "the livepatch is loaded with 4 (%u)", vfs);
	config_of(&cfg, "bdfs=0000:03:00.0\nvfs=2\n");
	CHECK(gs_livepatch_pfs(wka_root, &cfg, NULL, pfs, &vfs) == 1 && vfs == 2, "vfs=2 loads it with 2 (%u)", vfs);
	rc = wks_status(wka_root, "bdfs=0000:03:00.0\n", &wka_src, &out);
	CHECK(contains(out, "  VFs configured: hardware default 1, geforce-sriov presents 4 (default)\n"), "status (exit %d): %s", rc, out);
	free(out);
	rc = wks_status(wka_root, "bdfs=0000:03:00.0\nvfs=2\n", &wka_src, &out);
	CHECK(contains(out, "  VFs configured: hardware default 1, geforce-sriov presents 2 (vfs=2)\n"), "status, vfs=2 (exit %d): %s", rc, out);
	free(out);
	memset(&extra, 0, sizeof(extra));
	extra.build = &wka_src;
	gs_pathf(cpath, sizeof(cpath), "%s/ada-count-config", wka_root);
	writef(cpath, "bdfs=0000:03:00.0\n");
	rc = run_hostcheck(&out, GS_HOSTCHECK_PRE, wka_root, cpath, &extra);
	CHECK(contains(out, "  VFs: hardware default 1, geforce-sriov presents 4 (default)\n") && !contains(out, "activate refuses it"),
	      "host check (exit %d): %s", rc, out);
	free(out);
	writef(cpath, "bdfs=0000:03:00.0\nvfs=5\n");
	rc = run_hostcheck(&out, GS_HOSTCHECK_PRE, wka_root, cpath, &extra);
	CHECK(contains(out, "[FAIL] 0000:03:00.0: vfs=5 is above the 4 VFs an Ada card presents") && contains(out, "ARI decoding in the GPU does not work"),
	      "host check, vfs=5 on Ada: refused naming ARI (exit %d): %s", rc, out);
	free(out);
}

/* The guard of the root port above a card: read-only; no verdict ever yields a command (the owner has not approved any user-visible root-port procedure). */
static void rp_check(const char *name, const char *root, const char *pf, enum gs_rp_verdict want, int has_cmd, const char *needle)
{
	struct gs_rp_guard g;
	struct gs_card c;
	struct gs_addr a;
	char text[768];

	gs_addr_parse(pf, &a);
	gs_card_inspect(root, &a, &c);
	gs_root_port_guard(root, &c, &g);
	gs_root_port_text(&g, text, sizeof(text));
	CHECK(g.verdict == want, "%s: verdict %d, wanted %d (%s)", name, (int)g.verdict, (int)want, text);
	CHECK((strstr(text, "echo 1 > /sys/bus/pci/devices/") != NULL) == (has_cmd != 0), "%s: commands %s: %s", name, has_cmd ? "expected" : "unexpected", text);
	CHECK(strstr(text, BAR_REMEDY) == text, "%s: the cheap remedy comes first: %s", name, text);
	CHECK(!needle || strstr(text, needle), "%s: names '%s': %s", name, needle ? needle : "", text);
}

static void test_root_port_guard(void)
{
	static const struct fx_fn pf_only[] = { { "0000:03:00.0", "2d04", "030000", "nvidia" }, { NULL, NULL, NULL, NULL } };
	static const struct fx_fn pf_stub_audio[] = {
		{ "0000:03:00.0", "2d04", "030000", "nvidia" }, { "0000:03:00.1", "22bc", "040300", "pci-pf-stub" }, { NULL, NULL, NULL, NULL } };
	static const struct fx_fn sibling[] = { { "0000:03:01.0", "8086:1234", "0c0330", "xhci_hcd" }, { NULL, NULL, NULL, NULL } };
	static const struct fx_fn nested_pf[] = { { "0000:02:00.0", "2d04", "030000", "nvidia" }, { NULL, NULL, NULL, NULL } };
	static const struct fx_topo topo_sibling = { "pci0000:00/0000:00:02.0", "0000:03:01.0" };
	static const struct fx_topo topo_nested = { "pci0000:00/0000:00:02.0/0000:01:00.0", "0000:02:00.0" };
	static const struct fx_topo topo_nested2 = { "pci0000:00/0000:00:02.0/0000:01:00.0/0000:02:08.0", "0000:03:00.0" };
	char root[GS_PATH_MAX], cfg[GS_PATH_MAX], p[GS_PATH_MAX], q[GS_PATH_MAX], text[768], *out;
	struct gs_rp_guard g;
	struct gs_card c;
	struct gs_addr a;
	int rc;

	/* The card alone below its root port, with its NVIDIA audio function: detected, and still nothing is offered or done. */
	snprintf(root, sizeof(root), "%s/rpg-alone", tmp);
	make_card(root, &topo_default, gpu_bw_03, 0, "0/1");
	rp_check("alone with its audio function", root, "0000:03:00.0", GS_RP_ALONE, 0, "(0000:03:00.0, 0000:03:00.1) sit below its root port 0000:00:02.0");
	rp_check("alone, the same read again", root, "0000:03:00.0", GS_RP_ALONE, 0, "`sudo geforce-sriov report`");
	gs_addr_parse("0000:03:00.0", &a);
	gs_card_inspect(root, &a, &c);
	CHECK(gs_root_port_guard(root, &c, &g) == 1 && g.nown == 2, "alone: returns 1, two own functions (%u)", g.nown);
	/* The same host through the host check: a card that the window step can rescan is told so, with no root-port command. */
	gs_pathf(cfg, sizeof(cfg), "%s/config", root);
	writef(cfg, "bdfs=0000:03:00.0\n");
	rc = run_hostcheck(&out, GS_HOSTCHECK_PRE, root, cfg, NULL);
	CHECK(contains(out, "[INFO] 0000:03:00.0: no address space is reserved for the VFs yet: activation wakes 0000:00:02.0, removes the GPU's functions and rescans its bus once, which grows the bridge window; it refuses, with the window it found, only when the grown window still does not hold the VFs") &&
	      !contains(out, "echo 1 >"),
	      "host check, card alone (exit %d): %s", rc, out);
	free(out);
	/* The PF alone, no audio function. */
	snprintf(root, sizeof(root), "%s/rpg-pfonly", tmp);
	make_card(root, &topo_default, pf_only, 0, "0/1");
	rp_check("PF only", root, "0000:03:00.0", GS_RP_ALONE, 0, "(0000:03:00.0) sit below");
	/* An unrelated device on the same port: refused, named, no command. */
	snprintf(root, sizeof(root), "%s/rpg-sibling", tmp);
	make_card(root, &topo_default, gpu_bw_03, 0, "0/1");
	make_card(root, &topo_sibling, sibling, 0, NULL);
	rp_check("a sibling device", root, "0000:03:00.0", GS_RP_OTHER, 0, "root port 0000:00:02.0 also carries 0000:03:01.0 (8086:1234)");
	gs_pathf(cfg, sizeof(cfg), "%s/config", root);
	writef(cfg, "bdfs=0000:03:00.0\n");
	rc = run_hostcheck(&out, GS_HOSTCHECK_PRE, root, cfg, NULL);
	CHECK(contains(out, "does not remove a root port: root port 0000:00:02.0 also carries 0000:03:01.0") &&
	      !contains(out, "echo 1 >"), "host check, a sibling (exit %d): %s", rc, out);
	free(out);
	/* A function of the card bound to a driver the removal does not expect. */
	snprintf(root, sizeof(root), "%s/rpg-driver", tmp);
	make_card(root, &topo_default, pf_stub_audio, 0, "0/1");
	rp_check("the audio function bound to pci-pf-stub", root, "0000:03:00.0", GS_RP_DRIVER, 0, "0000:03:00.1 is bound to pci-pf-stub");
	/* A VF of the card exists. */
	snprintf(root, sizeof(root), "%s/rpg-vf", tmp);
	make_card(root, &topo_default, gpu_bw_03, 0, "0/1");
	gs_pathf(p, sizeof(p), "%s/devices/%s/0000:03:00.2/physfn", root, topo_default.bridge_path);
	gs_pathf(q, sizeof(q), "%s/devices/%s/0000:03:00.2/vendor", root, topo_default.bridge_path);
	writef(q, "0x10de\n");
	gs_pathf(q, sizeof(q), "%s/devices/%s/0000:03:00.2/device", root, topo_default.bridge_path);
	writef(q, "0x2d04\n");
	link_to("../0000:03:00.0", p);
	gs_pathf(p, sizeof(p), "%s/bus/pci/devices/0000:03:00.2", root);
	link_to("../../../devices/pci0000:00/0000:00:02.0/0000:03:00.2", p);
	rp_check("a VF exists", root, "0000:03:00.0", GS_RP_VFS, 0, "virtual function 0000:03:00.2 exists");
	/* A bridge between the card and the root port: nested. */
	snprintf(root, sizeof(root), "%s/rpg-nested", tmp);
	make_card(root, &topo_nested, nested_pf, 0, "0/1");
	rp_check("one bridge in between", root, "0000:02:00.0", GS_RP_NESTED, 0, "a bridge or switch port sits between the card and its root port 0000:00:02.0");
	snprintf(root, sizeof(root), "%s/rpg-nested2", tmp);
	make_card(root, &topo_nested2, pf_only, 0, "0/1");
	rp_check("two bridges in between", root, "0000:03:00.0", GS_RP_NESTED, 0, "root port 0000:00:02.0");
	/* The device above the card is not a bridge: refused. */
	snprintf(root, sizeof(root), "%s/rpg-notbridge", tmp);
	make_card(root, &topo_default, pf_only, 0, "0/1");
	gs_pathf(p, sizeof(p), "%s/devices/%s/class", root, topo_default.bridge_path);
	writef(p, "0x020000\n");
	rp_check("the parent is not a bridge", root, "0000:03:00.0", GS_RP_NOT_BRIDGE, 0, "is not a PCI bridge");
	/* The root port is bound to a driver of its own: a held port, refused. */
	snprintf(root, sizeof(root), "%s/rpg-heldport", tmp);
	make_card(root, &topo_default, pf_only, 0, "0/1");
	gs_pathf(p, sizeof(p), "%s/devices/%s/driver", root, topo_default.bridge_path);
	link_to("../../../../bus/pci/drivers/vfio-pci", p);
	rp_check("the root port is bound to vfio-pci", root, "0000:03:00.0", GS_RP_PORT_DRIVER, 0, "root port 0000:00:02.0 is bound to vfio-pci");
	/* Bound to pcieport is the normal case: allowed. */
	gs_pathf(p, sizeof(p), "%s/devices/%s/driver", root, topo_default.bridge_path);
	unlink(p);
	link_to("../../../../bus/pci/drivers/pcieport", p);
	rp_check("the root port is bound to pcieport", root, "0000:03:00.0", GS_RP_ALONE, 0, NULL);
	/* An unknown topology: the card is not there, or the sysfs root has no devices. */
	snprintf(root, sizeof(root), "%s/rpg-unknown", tmp);
	make_card(root, &topo_default, pf_only, 0, "0/1");
	gs_pathf(p, sizeof(p), "%s/bus/pci/devices/0000:03:00.0", root);
	unlink(p);
	gs_addr_parse("0000:03:00.0", &a);
	gs_card_inspect(root, &a, &c);
	CHECK(!c.present && gs_root_port_guard(root, &c, &g) == 0 && g.verdict == GS_RP_UNKNOWN, "an absent card: unknown (%d)", (int)g.verdict);
	gs_root_port_text(&g, text, sizeof(text));
	CHECK(strstr(text, "cannot be read") && strstr(text, "`sudo geforce-sriov report`") && !strstr(text, "echo 1 >"), "unknown: refusal text: %s", text);
	snprintf(root, sizeof(root), "%s/rpg-nodevices", tmp);
	gs_pathf(p, sizeof(p), "%s/bus/pci/devices", root);
	gs_mkdir_p(p, 0755);
	memset(&c, 0, sizeof(c));
	c.present = 1;
	gs_addr_parse("0000:03:00.0", &c.pf);
	CHECK(gs_root_port_guard(root, &c, &g) == 0 && g.verdict == GS_RP_UNKNOWN, "no devices directory: unknown (%d)", (int)g.verdict);
}

/* ---- the raised VF count of a Blackwell card (the livepatch's blackwell_bdfs and blackwell_vfs): evaluation, load, activation, status, host check ---- */

/* The config space of the Blackwell PF at rel (below the fixture root) whose SR-IOV extended capability (at 0x100) has TotalVFs hw. */
static void bwr_config_at(const char *rel, unsigned int hw)
{
	unsigned char cfg[4096] = { 0 };
	char p[GS_PATH_MAX];

	cfg[0x06] = 0x10;
	cfg[0x34] = 0x40;
	cfg[0x40] = 0x10;
	cfg[0x41] = 0x80;
	cfg[0x64] = 0x20;
	cfg[0x80] = 0x11;
	cfg[0x100] = 0x10;
	cfg[0x102] = 0x01;
	cfg[0x10c] = (unsigned char)hw;
	cfg[0x10e] = (unsigned char)hw;
	gs_pathf(p, sizeof(p), "%s/%s/config", wka_root, rel);
	write_bin(p, cfg, sizeof(cfg));
}

/*
 * The resource file of a Blackwell PF: BAR0 not prefetchable, prefetchable BARs of pf_mib MiB in all (one BAR per set bit, largest first:
 * 16416 MiB is a 16 GiB BAR and a 32 MiB BAR), and the VF BAR rows 7, 9 and 11 assigned for hw VFs (hw times the per-VF sizes of the fixture card).
 */
static void bwr_resource_at(const char *rel, unsigned int pf_mib, unsigned int hw)
{
	char text[13 * 128], p[GS_PATH_MAX];
	size_t off = 0;
	unsigned int rest = pf_mib, row = 1;
	struct gs_vf_bar_size s;

	off += (size_t)snprintf(text + off, sizeof(text) - off, "0x0000000038000000 0x0000000038ffffff 0x0000000000040200\n");
	for (; row <= 5; row++) {
		unsigned int bit = rest ? 1u << (31 - (unsigned int)__builtin_clz(rest)) : 0;

		if (bit) {
			unsigned long long start = 0x3800000000ull + (row - 1) * 0x400000000ull;

			off += (size_t)snprintf(text + off, sizeof(text) - off, "0x%016llx 0x%016llx 0x000000000014220c\n", start,
						start + ((unsigned long long)bit << 20) - 1);
			rest -= bit;
		} else {
			off += (size_t)snprintf(text + off, sizeof(text) - off, "0x0000000000000000 0x0000000000000000 0x0000000000000000\n");
		}
	}
	off += (size_t)snprintf(text + off, sizeof(text) - off, "0x0000000000000000 0x0000000000000000 0x0000000000000000\n");
	for (unsigned int i = 7; i <= 12; i++) {
		if ((i & 1) && gs_vf_bar_size_lookup(GS_BLACKWELL, i - 7, &s)) {
			unsigned long long start = 0x387fc0000000ull + (i - 7) * 0x10000000ull;

			off += (size_t)snprintf(text + off, sizeof(text) - off, "0x%016llx 0x%016llx 0x000000000014220c\n", start,
						start + s.bytes * hw - 1);
		} else {
			off += (size_t)snprintf(text + off, sizeof(text) - off, "0x0000000000000000 0x0000000000000000 0x0000000000000000\n");
		}
	}
	gs_pathf(p, sizeof(p), "%s/resource", rel);
	sim_writef(p, text);
}

/* A Blackwell PF at bdf (device directory rel): register hw (0: unreadable), the kernel's first VF offset (0: none shown) and a stride of 1, its prefetchable BAR of pf_mib MiB. */
static void bwr_pf(const char *rel, const char *bdf, unsigned int hw, unsigned int offset, unsigned int pf_mib)
{
	char p[GS_PATH_MAX], text[16];

	if (hw)
		bwr_config_at(rel, hw);
	bwr_resource_at(rel, pf_mib, hw ? hw : 1);
	if (offset) {
		snprintf(p, sizeof(p), "bus/pci/devices/%s/sriov_offset", bdf);
		snprintf(text, sizeof(text), "%u\n", offset);
		sim_writef(p, text);
		snprintf(p, sizeof(p), "bus/pci/devices/%s/sriov_stride", bdf);
		sim_writef(p, "1\n");
	}
}

static void bwr_ari(int on);

/*
 * A host with a Blackwell card at 03:00.0 and its audio function: the kernel shows 1 VF and the bridge's prefetchable window is
 * win_mib MiB. The numbers are fixture data of one possible card layout.
 */
static void bwr_host(const char *name, const char *config, unsigned int hw, unsigned int offset, unsigned int pf_mib, unsigned int win_mib)
{
	wka_host(name, gpu_bw_03, config);
	sim_remove("module/geforce_sriov");
	sim_writef("bus/pci/devices/0000:03:00.0/sriov_totalvfs", "1\n");
	/* NVIDIA's driver is not loaded yet, as when the early boot unit loads the livepatch: no card is bound to it. */
	sim_remove("module/nvidia");
	sim_remove("devices/pci0000:00/0000:00:02.0/0000:03:00.0/driver");
	sim_remove("bus/pci/devices/0000:03:00.0/driver");
	bwr_pf("devices/pci0000:00/0000:00:02.0/0000:03:00.0", "0000:03:00.0", hw, offset, pf_mib);
	set_bridge_windows(wka_root, &topo_default, 18, win_mib);
	bwr_ari(0);
}

/* The port above the card forwards ARI (DevCap2 bit 5) or not: bwr_host leaves it off, the layout rule of functions 1-7; the ARI tests turn it on. */
static void bwr_ari(int on)
{
	char bridge[GS_PATH_MAX];

	gs_pathf(bridge, sizeof(bridge), "%s/devices/pci0000:00/0000:00:02.0", wka_root);
	put_config(bridge, 0, on);
}

/* The raise of the card at 03:00.0 for config, as the record of the host and the card read now give it. */
static void bwr_eval(const char *config, struct gs_bw_raise *r)
{
	struct gs_host h = { .sys = wka_root };
	struct gs_config cfg;
	struct gs_build b;
	struct gs_card c;
	struct gs_addr pf;

	config_of(&cfg, config);
	gs_driver_build_read(wka_src.record, "6.8.0", NULL, &b);
	gs_addr_parse("0000:03:00.0", &pf);
	gs_card_inspect(wka_root, &pf, &c);
	gs_blackwell_raise(&h, &cfg, &b, &c, r);
}

/* bwr_eval with a bridge-window cap measured by an earlier rescan (include/gs_window.h): the card is as inspected, the cap is set as gs_win_card_cap would. */
static void bwr_eval_wcap(const char *config, unsigned int wcap, struct gs_bw_raise *r)
{
	struct gs_host h = { .sys = wka_root };
	struct gs_config cfg;
	struct gs_build b;
	struct gs_card c;
	struct gs_addr pf;

	config_of(&cfg, config);
	gs_driver_build_read(wka_src.record, "6.8.0", NULL, &b);
	gs_addr_parse("0000:03:00.0", &pf);
	gs_card_inspect(wka_root, &pf, &c);
	c.window_cap_known = 1;
	c.window_vfs_cap = wcap;
	snprintf(c.window_cap_why, sizeof(c.window_cap_why), "an earlier rescan of the bridge window held %u VFs", wcap);
	gs_blackwell_raise(&h, &cfg, &b, &c, r);
}

/* The Blackwell PFs the livepatch raises for config, and its count; *needed is gs_livepatch_needed(). */
static unsigned int bwr_plan(const char *config, int *needed, unsigned int *vfs)
{
	struct gs_addr pfs[GS_CFG_MAX_BDFS];
	struct gs_config cfg;
	struct gs_build b;

	config_of(&cfg, config);
	gs_driver_build_read(wka_src.record, "6.8.0", NULL, &b);
	*needed = gs_livepatch_needed(wka_root, &cfg, &b);
	return gs_livepatch_blackwell(wka_root, &cfg, &b, pfs, vfs);
}

/* The module as the early boot unit would have loaded it for the Blackwell card at 03:00.0 alone: ari, msix, vfs, no hidden PF, the raise. */
static void bwr_loaded(unsigned int vfs, unsigned int bw_vfs, const char *bw_bdfs)
{
	char text[16];

	snprintf(text, sizeof(text), "%u\n", vfs);
	sim_writef("module/geforce_sriov/parameters/ari", "Y\n");
	sim_writef("module/geforce_sriov/parameters/msix", "Y\n");
	sim_writef("module/geforce_sriov/parameters/vfs", text);
	sim_writef("module/geforce_sriov/parameters/bdfs", "\n");
	snprintf(text, sizeof(text), "%u\n", bw_vfs);
	sim_writef("module/geforce_sriov/parameters/blackwell_vfs", text);
	sim_writef("module/geforce_sriov/parameters/blackwell_bdfs", bw_bdfs);
}

static void test_blackwell_raise(void)
{
	static const char cfg0[] = "bdfs=0000:03:00.0\n", cfg1[] = "bdfs=0000:03:00.0\nvfs=1\n", cfg3[] = "bdfs=0000:03:00.0\nvfs=3\n",
			  cfg4[] = "bdfs=0000:03:00.0\nvfs=4\n";
	static const char want_prefix[] = "vfs=4 is above the card's own TotalVFs of 1, and the card has no room for more: ";
	char line[768], *out, *log, cfgp[GS_PATH_MAX];
	struct gs_diag_opts extra;
	struct gs_bw_raise r;
	unsigned int vfs = 0, n;
	int needed, rc;

	memset(&extra, 0, sizeof(extra));

	/* No vfs line is the default count: the card is raised to it when the room allows, and the default wording is used. */
	bwr_host("bwr-default", cfg0, 1, 2, 16416, 20000);
	bwr_eval(cfg0, &r);
	CHECK(r.state == GS_BW_RAISE && r.count == 4 && !r.set && gs_bw_raise_line(&r, line, sizeof(line)) == 1 &&
	      strcmp(line, "geforce-sriov raises the card's own TotalVFs of 1 to 4 through the livepatch (the default VF count of 4)") == 0, "no vfs line: a raise to the default (%d): %s", (int)r.state, line);
	n = bwr_plan(cfg0, &needed, &vfs);
	CHECK(n == 1 && vfs == 4 && needed, "no vfs line: the livepatch is needed (%u, %u, %d)", n, vfs, needed);
	bwr_eval(cfg0, &r);
	CHECK(r.cap == 6 && r.count == 4, "room for 6 (functions 2-7, no ARI), the default count 4: cap %u, count %u", r.cap, r.count);
	bwr_eval("bdfs=0000:03:00.0\nvfs=3\n", &r);
	CHECK(r.cap == 6 && r.count == 3, "vfs=3 below the cap: the count is the user's, the cap is not lowered (%u, %u)", r.cap, r.count);
	/* No room: the default count is not met, the line says so with the default wording, and no livepatch is needed. */
	bwr_host("bwr-default-noroom", cfg0, 1, 2, 16416, 16705);
	bwr_eval(cfg0, &r);
	CHECK(r.state == GS_BW_NO_ROOM && gs_bw_raise_line(&r, line, sizeof(line)) == 1 &&
	      contains(line, "the default VF count of 4 is above the card's own TotalVFs of 1, and the card has no room for more: 2 VFs need 16993 MiB"),
	      "no vfs line, no room: %s", line);
	CHECK(bwr_plan(cfg0, &needed, &vfs) == 0 && !needed, "no vfs line, no room: the livepatch is not needed");
	bwr_eval(cfg0, &r);
	CHECK(r.cap == 1, "no room above the card's own count: the cap is its own count (%u)", r.cap);
	bwr_host("bwr-one", cfg1, 1, 2, 16416, 20000);
	CHECK(bwr_plan(cfg1, &needed, &vfs) == 0 && !needed, "vfs=1: the card's own count, the livepatch is not needed");
	bwr_eval(cfg1, &r);
	CHECK(r.state == GS_BW_OFF_CONFIG, "vfs=1: no raise (%d)", (int)r.state);
	/* No raise asked for (the count is the card's own): the cap is not judged. */
	CHECK(r.cap == 0 && r.count == 0, "vfs=1: no cap judged (%u)", r.cap);
	/* The slot, an explicit count and room for it: the livepatch raises the card, and is needed. */
	bwr_host("bwr-raise", cfg4, 1, 2, 16416, 20000);
	bwr_eval(cfg4, &r);
	CHECK(r.state == GS_BW_RAISE && r.count == 4 && r.hw == 1 && r.want == 4 && !r.why[0] && gs_bw_raise_line(&r, line, sizeof(line)) == 1 &&
	      strcmp(line, "geforce-sriov raises the card's own TotalVFs of 1 to 4 through the livepatch (vfs=4)") == 0, "a raise to 4: %s", line);
	n = bwr_plan(cfg4, &needed, &vfs);
	CHECK(n == 1 && vfs == 4 && needed, "the livepatch is needed for one PF with 4 (%u, %u, %d)", n, vfs, needed);
	bwr_eval(cfg3, &r);
	CHECK(r.state == GS_BW_RAISE && r.count == 3, "a raise to 3 (%u)", r.count);

	/* One cap function: the count is min(asked, generation ceiling, window cap), and the reported cap never exceeds the window cap. */
	bwr_host("bwr-bounds", cfg4, 1, 2, 16416, 40000);
	bwr_eval_wcap(cfg3, 5, &r);
	CHECK(r.state == GS_BW_RAISE && r.count == 3 && r.cap == 5, "the user's count binds (3 asked, window 5): count %u cap %u", r.count, r.cap);
	bwr_eval_wcap(cfg4, 2, &r);
	CHECK(r.state == GS_BW_RAISE && r.count == 2 && r.cap == 2 && contains(r.why, "earlier rescan"),
	      "the window binds (4 asked, window 2): count %u cap %u: %s", r.count, r.cap, r.why);
	bwr_eval_wcap(cfg4, 1, &r);
	CHECK(r.state == GS_BW_NO_ROOM && r.cap == 1 && contains(r.why, "earlier rescan"), "a window that holds the card's own count only: no raise (%d, cap %u)", (int)r.state, r.cap);

	/* The address space holds fewer VFs than asked: the count follows it, and the line says why. */
	bwr_host("bwr-limited", cfg4, 1, 2, 16416, 17300);
	bwr_eval(cfg4, &r);
	CHECK(r.state == GS_BW_RAISE && r.count == 3 && gs_bw_raise_line(&r, line, sizeof(line)) == 1 &&
	      strcmp(line, "geforce-sriov raises the card's own TotalVFs of 1 to 3 through the livepatch; vfs=4 asks for more, and 4 VFs need 17569 MiB of prefetchable address space (the card's own BARs take 16416 MiB) and the bridge window above the card holds 17300 MiB: the need exceeds the bridge windows and the room above them") == 0,
	      "limited by the address space: %s", line);
	/* No vfs line, the same window: the default count of 4 is capped by the room, 3 (min(4, fit)), and says so. */
	bwr_host("bwr-default-limited", cfg0, 1, 2, 16416, 17300);
	bwr_eval(cfg0, &r);
	CHECK(r.state == GS_BW_RAISE && r.count == 3 && !r.set && r.want == 4 && gs_bw_raise_line(&r, line, sizeof(line)) == 1 &&
	      contains(line, "raises the card's own TotalVFs of 1 to 3 through the livepatch") && contains(line, "the default VF count of 4 asks for more"),
	      "vfs unset, the window holds 3: min(4, fit) (%d, %u): %s", (int)r.state, r.count, line);
	/* A VF offset of 7 puts a second VF beyond function 7 of the slot: the geometry refuses every count above the card's own, whatever the room. */
	bwr_host("bwr-geometry-none", cfg0, 1, 7, 16416, 30000);
	bwr_eval(cfg0, &r);
	CHECK(r.state == GS_BW_NO_ROOM && r.count == 0 && contains(r.why, "would not fit the card's slot (VF offset 7, stride 1"),
	      "geometry refuses every count: %d, %u, %s", (int)r.state, r.count, r.why);
	CHECK(bwr_plan(cfg0, &needed, &vfs) == 0 && !needed, "geometry refuses: the livepatch is not needed");

	/* The window sized at boot for the card's own count (the measured case): no room for a second VF, no raise, no livepatch. */
	bwr_host("bwr-noroom", cfg4, 1, 2, 16416, 16705);
	bwr_eval(cfg4, &r);
	snprintf(line, sizeof(line), "%s2 VFs need 16993 MiB of prefetchable address space (the card's own BARs take 16416 MiB) and the bridge window above the card holds 16705 MiB: the need exceeds the bridge windows and the room above them; geforce-sriov presents 1", want_prefix);
	{
		char got[768];

		CHECK(r.state == GS_BW_NO_ROOM && r.count == 0 && gs_bw_raise_line(&r, got, sizeof(got)) == 1 && strcmp(got, line) == 0, "no room: %s", got);
	}
	CHECK(bwr_plan(cfg4, &needed, &vfs) == 0 && !needed, "no room: the livepatch is not needed");
	/* The same window where the room above it cannot be read (a root port under the host bridge): the rescan of the window step decides, so the raise is made and judged after the rescan. */
	sim_remove("devices/pci0000:00/resource");
	bwr_eval(cfg4, &r);
	CHECK(r.state == GS_BW_RAISE && r.count == 4 && gs_bw_raise_line(&r, line, sizeof(line)) == 1 &&
	      strcmp(line, "geforce-sriov raises the card's own TotalVFs of 1 to 4 through the livepatch (vfs=4)") == 0,
	      "room unknown: the raise is made (%d, %u): %s", (int)r.state, r.count, line);
	CHECK(bwr_plan(cfg4, &needed, &vfs) == 1 && needed && vfs == 4, "room unknown: the livepatch raises to 4 (the rescan decides)");
	/* The same host: the cap counts the window the rescan step will grow: 4, not the card's own 1. */
	CHECK(r.cap == 6, "room unknown, card alone: the cap is the 6 free functions thanks to the rescan (%u)", r.cap);
	/* gs_window_rescan_grows(): the window is short and the room above the port is unknown, on a Blackwell card alone on its bus. */
	{
		struct gs_host h = { .sys = wka_root };
		struct gs_resource_fit fit;
		struct gs_card c;
		struct gs_addr pf;

		gs_addr_parse("0000:03:00.0", &pf);
		gs_card_inspect(wka_root, &pf, &c);
		CHECK(gs_resource_fit_assess(&h, &c, 4, &fit) == 0 && fit.state == GS_RESOURCE_FIT_UNKNOWN && fit.room_unknown && gs_window_rescan_grows(&c, &fit),
		      "short window, room unknown, card alone: the window step grows it (%d)", (int)fit.state);
		set_root_windows(wka_root, 64, 40000);
		CHECK(gs_resource_fit_assess(&h, &c, 4, &fit) == 0 && fit.state == GS_RESOURCE_FIT_OK && !gs_window_rescan_grows(&c, &fit),
		      "room known and enough: nothing for the window step to decide (%d)", (int)fit.state);
		sim_remove("devices/pci0000:00/resource");
		c.nothers = 1;
		CHECK(gs_resource_fit_assess(&h, &c, 4, &fit) == 0 && !gs_window_rescan_grows(&c, &fit), "another device on the card's bus: no window step");
		c.nothers = 0;
		c.rescan_present = 0;
		CHECK(!gs_window_rescan_grows(&c, &fit), "no rescan file: no window step");
		c.rescan_present = 1;
		c.entry = gs_device_lookup(0x2204);
		CHECK(c.entry && gs_window_rescan_grows(&c, &fit), "the window step is every generation's: an Ampere card takes it too");
	}

	/* The slot layout limits the count: offset 5 and stride 1 beside the audio function hold three VFs (functions 5 to 7), not four. */
	bwr_host("bwr-geometry", cfg0, 1, 5, 16416, 30000);
	bwr_eval(cfg0, &r);
	CHECK(r.state == GS_BW_RAISE && r.count == 3 && gs_bw_raise_line(&r, line, sizeof(line)) == 1 &&
	      contains(line, "raises the card's own TotalVFs of 1 to 3 through the livepatch; the default VF count of 4 asks for more, and 4 VFs would not fit the card's slot (VF offset 5, stride 1, functions in use 0x03): a VF would land beyond the last function the card decodes"),
	      "limited by the slot layout: %s", line);
	/* A function of the bus that another device uses is not free for a VF: with function 8 taken, 6 VFs (functions 2-7) fit and a 7th collides. */
	bwr_host("bwr-ari-busy", cfg4, 1, 2, 16416, 40000);
	bwr_ari(1);
	{
		struct gs_card bc;
		struct gs_addr bpf;

		gs_addr_parse("0000:03:00.0", &bpf);
		gs_card_inspect(wka_root, &bpf, &bc);
		CHECK(gs_card_geom_fns(&bc) == GS_ARI_FNS && gs_card_vf_geometry(&bc, 8) == GS_GEOM_OK && gs_card_vf_geometry(&bc, 16) == GS_GEOM_OK,
		      "the card reads as an ARI card: %u functions", gs_card_geom_fns(&bc));
		bc.nothers = 1;
		memset(&bc.others[0], 0, sizeof(bc.others[0]));
		bc.others[0].bdf.slot = 1;
		bc.others[0].bdf.func = 0;
		CHECK(gs_card_geom_mask(&bc) == 0x103u && gs_card_vf_geometry(&bc, 6) == GS_GEOM_OK && gs_card_vf_geometry(&bc, 7) == GS_GEOM_COLLISION,
		      "a device on function 8 of the bus: 6 VFs fit below it, 7 collide (mask %#x)", gs_card_geom_mask(&bc));
		bc.ari_enabled = 0;
		bc.bridge_ari_fwd_supported = 0;
		CHECK(gs_card_geom_fns(&bc) == GS_SLOT_FNS && gs_card_vf_geometry(&bc, 8) == GS_GEOM_BEYOND_SLOT, "no ARI: the slot's 8 functions");
		bc.bridge_ari_fwd_supported = 1;
		bc.entry = gs_device_lookup(0x2204);
		CHECK(gs_card_geom_fns(&bc) == GS_SLOT_FNS, "an Ampere card never decodes beyond function 7, whatever the port does");
	}

	/* What cannot be read is not guessed: the register (a read as root), and the VF offset. */
	bwr_host("bwr-nohw", cfg4, 0, 2, 16416, 20000);
	bwr_eval(cfg4, &r);
	CHECK(r.state == GS_BW_UNKNOWN && gs_bw_raise_line(&r, line, sizeof(line)) == 1 &&
	      strcmp(line, "vfs=4 asks for more VFs than the card's own TotalVFs, and a raise cannot be judged: the card's own TotalVFs could not be read (it needs a read of the card's config space as root); geforce-sriov presents the card's own count") == 0,
	      "register unreadable: %s", line);
	bwr_host("bwr-nooffset", cfg4, 1, 0, 16416, 20000);
	bwr_eval(cfg4, &r);
	CHECK(r.state == GS_BW_UNKNOWN && contains(r.why, "the kernel shows no VF offset for the card"), "offset unreadable: %s", r.why);

	/* livepatch --boot: the raise is loaded with the count and the Blackwell PF, and no PF with hidden capabilities is listed. */
	memset(&lp_opts, 0, sizeof(lp_opts));
	bwr_host("bwr-lp", cfg4, 1, 2, 16416, 20000);
	sim_writef("livepatch.conf", cfg4);
	rc = run_host(livepatch_host, &out);
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_OK && contains(out, "livepatch geforce_sriov loaded for 0000:03:00.0; activation does the rest") &&
	      contains(log, "R modprobe geforce_sriov ari=1 msix=1 blackwell_bdfs=0000:03:00.0 blackwell_vfs=4\n"),
	      "livepatch, a Blackwell raise: rc=%d %s %s", rc, out, log ? log : "");
	free(log);
	free(out);
	/* Without a raise nothing is loaded: no count was asked for above the card's own, or the address space holds none. */
	{
		static const struct { const char *name, *config; unsigned int win; } none[] = {
			{ "bwr-lp-one", cfg1, 20000 }, { "bwr-lp-noroom", cfg4, 16705 },
		};

		for (unsigned int k = 0; k < sizeof(none) / sizeof(none[0]); k++) {
			bwr_host(none[k].name, none[k].config, 1, 2, 16416, none[k].win);
			sim_writef("livepatch.conf", none[k].config);
			rc = run_host(livepatch_host, &out);
			log = sim_text("sim.log");
			CHECK(rc == GS_EXIT_OK && contains(out, "no selected GPU needs the livepatch") && !contains(out, "loaded for") && !log,
			      "%s: nothing is loaded: rc=%d %s %s", none[k].name, rc, out, log ? log : "");
			free(log);
			free(out);
		}
	}
	/* --load-driver: nvidia loads right after the livepatch, whatever the card still needs; the remove and rescan are activation's step. */
	lp_opts.load_driver = 1;
	bwr_host("bwr-lp-driver", cfg4, 1, 2, 16416, 20000);
	sim_writef("livepatch.conf", cfg4);
	sim_remove("module/nvidia");
	rc = run_host(livepatch_host, &out);
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_OK && contains(out, "nvidia loaded after the livepatch") && pos_of(log, "R modprobe nvidia\n") > pos_of(log, "R modprobe geforce_sriov"),
	      "load-driver: nvidia after the livepatch: rc=%d %s %s", rc, out, log ? log : "");
	free(log);
	free(out);
	memset(&lp_opts, 0, sizeof(lp_opts));

	/* Activation: the module is in place (loaded before udev); the card is removed and rescanned, shows the count, and its VFs are enabled. */
	bwr_host("bwr-act", cfg3, 1, 2, 16416, 20000);
	bwr_loaded(3, 3, "0000:03:00.0\n");
	act_opts.dry_run = 1;
	rc = run_host(activate_host, &out);
	CHECK(rc == GS_EXIT_OK && contains(out, "in this order:") && contains(out, "no selected GPU needs the livepatch") == 0 &&
	      contains(out, "0000:03:00.0: remove and rescan the empty bus (bridge held awake, one rescan)") &&
	      contains(out, "0000:03:00.0: VF 2: echo 1519"), "dry run of a raise: rc=%d %s", rc, out);
	CHECK(!sim_exists("sim.log"), "the dry run writes nothing");
	free(out);
	act_opts.dry_run = 0;
	rc = run_host(activate_host, &out);
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_OK && contains(out, "livepatch geforce_sriov already loaded") &&
	      contains(out, "0000:03:00.0: VF resources source=the bridge's current windows count=3 ") &&
	      contains(out, "0000:03:00.0: sriov_totalvfs=3 ari_enabled=1 msix_linked=1, VF BARs assigned") && contains(out, "activation finished"),
	      "activation of a raised card: rc=%d %s", rc, out);
	CHECK(pos_of(log, "0000:03:00.0/remove 1") > 0 && pos_of(log, "/rescan 1") > pos_of(log, "0000:03:00.0/remove 1") &&
	      pos_of(log, "sriov-manage -e") > pos_of(log, "/rescan 1") && count_of(log, "current_vgpu_type 1519") == 3 &&
	      !contains(log, "R modprobe geforce_sriov"), "removal and rescan first, then the VFs, three typed: %s", log);
	free(log);
	free(out);

	/* The module was loaded with another count or list than the host asks for now: refused before the first write, as for every other parameter. */
	bwr_host("bwr-act-other", cfg3, 1, 2, 16416, 20000);
	bwr_loaded(3, 2, "0000:03:00.0\n");
	rc = run_host(activate_host, &out);
	CHECK(rc == GS_EXIT_REFUSED &&
	      contains(out, "was loaded with other settings. Reboot to apply the new ones") && contains(out, "blackwell_vfs=2 blackwell_bdfs=0000:03:00.0;") &&
	      contains(out, "blackwell_vfs=3 blackwell_bdfs=0000:03:00.0)") &&
	      !sim_exists("sim.log"), "another count: rc=%d %s", rc, out);
	free(out);

	/* The rescan does not show the count (a kernel that does not read the words the module answers): refused before any VF, with the way out. */
	bwr_host("bwr-act-short", cfg3, 1, 2, 16416, 20000);
	bwr_loaded(3, 3, "0000:03:00.0\n");
	sim_bw_after = 1;
	rc = run_host(activate_host, &out);
	sim_bw_after = 0;
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_FAIL && contains(out, "0000:03:00.0: 0000:03:00.0 came back with sriov_totalvfs=1, not the 3 the livepatch presents (blackwell_vfs); no VF is enabled and the rescan is not retried.") &&
	      !contains(log, "sriov-manage"), "the count after the rescan: rc=%d %s", rc, out);
	free(log);
	free(out);

	/* The grown window still does not hold the VFs: the refusal names the window before and after, and no root-port command. */
	bwr_host("bwr-act-window", cfg3, 1, 2, 16416, 20000);
	bwr_loaded(3, 3, "0000:03:00.0\n");
	sim.zero_vf_bars_after_rescan = 1;
	rc = run_host(activate_host, &out);
	sim.zero_vf_bars_after_rescan = 0;
	CHECK(rc == GS_EXIT_FAIL && contains(out, "the VF BARs are still unassigned after one rescan of the card's emptied bus") && contains(out, "does not remove a root port") && !contains(out, "echo 1 >"),
	      "the window did not grow: rc=%d %s", rc, out);
	free(out);

	/*
	 * The window step: the card's window is 16705 MiB and 4 VFs need 17569, and the room above the port suffices, so the raise is made
	 * as it stands. The port sleeps (auto, suspended) as on a booted host; with the card asleep too, the wake gives its value back, and
	 * with the card awake the step does. Measured: with the port awake one rescan of the emptied bus grows the window (16705 to 17569
	 * MiB for 4 VFs); with the port suspended the same rescan loses the card.
	 */
	for (unsigned int awake = 0; awake < 2; awake++) {
		char *ctl;

		bwr_host(awake ? "bwr-win-awake" : "bwr-win-grow", cfg4, 1, 2, 16416, 16705);
		set_root_windows(wka_root, 64, 40000);
		bwr_loaded(4, 4, "0000:03:00.0\n");
		sim_writef("bus/pci/devices/0000:03:00.0/power/control", awake ? "on\n" : "auto\n");
		sim_writef("bus/pci/devices/0000:03:00.0/power/runtime_status", awake ? "active\n" : "suspended\n");
		sim.grow_windows = 1;
		sim.pf_auto_after_rescan = awake;
		sim.grow_pref_mib = 17569;
		sim.pf_pref_mib = 16416;
		rc = run_host(activate_host, &out);
		log = sim_text("sim.log");
		ctl = sim_text("devices/pci0000:00/0000:00:02.0/power/control");
		CHECK(rc == GS_EXIT_OK && contains(out, "0000:03:00.0: VF resources source=the bridge grows on rescan; the room above it suffices count=4 ") &&
		      contains(out, "0000:03:00.0: the prefetchable window above the card: 16705 MiB before the rescan, 17569 MiB after; the VF BARs are assigned\n") &&
		      contains(out, "0000:00:02.0: bridge power/control restored to auto\n") && contains(out, "activation finished") &&
		      contains(out, "0000:03:00.0: was runtime_status=suspended") == !awake,
		      "window step, %s: rc=%d %s", awake ? "card awake" : "card asleep", rc, out);
		CHECK(pos_of(log, "W devices/pci0000:00/0000:00:02.0/power/control on") >= 0 &&
		      pos_of(log, "W devices/pci0000:00/0000:00:02.0/power/control on") < pos_of(log, "0000:03:00.0/remove 1") &&
		      count_of(log, "/rescan 1") == 1 && pos_of(log, "/rescan 1") > pos_of(log, "0000:03:00.0/remove 1") &&
		      pos_of(log, "W devices/pci0000:00/0000:00:02.0/power/control auto") > pos_of(log, "/rescan 1") &&
		      count_of(log, "W devices/pci0000:00/0000:00:02.0/power/control auto") == 1 &&
		      pos_of(log, "W devices/pci0000:00/0000:00:02.0/power/control auto") > pos_of(log, "sriov-manage -e") &&
		      !contains(log, "bus/pci/devices/0000:00:02.0/remove") && !contains(log, "echo 1 >"),
		      "window step, %s: the port is awake before the removal, one rescan, then the port's value comes back once, the port is never removed: %s",
		      awake ? "card awake" : "card asleep", log);
		CHECK(ctl && strcmp(ctl, "auto\n") == 0, "window step, %s: the port ends on the value it had: %s", awake ? "card awake" : "card asleep", ctl ? ctl : "(none)");
		/* The rescanned PF that came back auto is held on while the VFs are enabled, before the port is given back. */
		CHECK(!awake || (contains(out, "0000:03:00.0: power/control on (the rescanned card came back with 'auto')\n") &&
				 pos_of(log, "W bus/pci/devices/0000:03:00.0/power/control on") > pos_of(log, "/rescan 1") &&
				 pos_of(log, "W bus/pci/devices/0000:03:00.0/power/control on") < pos_of(log, "sriov-manage -e")),
		      "window step: the rescanned PF is set on after the rescan: %s", log);
		free(ctl);
		free(log);
		free(out);
		sim.grow_windows = 0;
		sim.pf_auto_after_rescan = 0;
		sim.grow_pref_mib = 0;
		sim.pf_pref_mib = 0;
	}

	/*
	 * Detects: the end-of-run restore of the root port's power/control timing out after the VFs are up, ending as plain failure
	 * (exit 1) with the guard cleared although the port's setting is unknown. Expected: exit 5, the lock and the activating record stay.
	 */
	bwr_host("bwr-win-giveback-timeout", cfg4, 1, 2, 16416, 16705);
	set_root_windows(wka_root, 64, 40000);
	bwr_loaded(4, 4, "0000:03:00.0\n");
	sim_writef("bus/pci/devices/0000:03:00.0/power/control", "on\n");
	sim_writef("bus/pci/devices/0000:03:00.0/power/runtime_status", "active\n");
	sim_writef("devices/pci0000:00/0000:00:02.0/power/control", "auto\n");
	sim.grow_windows = 1;
	sim.pf_pref_mib = 16416;
	sim.grow_pref_mib = 17569;
	sim.write_timeout = "0000:00:02.0/power/control";
	sim.write_timeout_value = "auto";
	rc = run_host(activate_host, &out);
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_COLD_CYCLE && contains(out, "did not finish within") && contains(out, "lock stays set") && contains(log, "sriov-manage") &&
	      sim_exists("state/" GS_ATTEMPT_NAME) && sim_exists("run/" GS_ACTIVATING_NAME) &&
	      log_count(log, "0000:00:02.0/power/control auto") == 1,
	      "the port's restore timed out after the VFs were up: rc=%d %s %s", rc, out, log ? log : "");
	free(log);
	free(out);
	sim.write_timeout = NULL;
	sim.write_timeout_value = NULL;
	sim.grow_windows = 0;
	sim.pf_pref_mib = 0;
	sim.grow_pref_mib = 0;

	/* The port is asleep when the rescan runs: the card is missing after it. A clean refusal, no VF enabled, and the port's value comes back. */
	bwr_host("bwr-win-lost", cfg4, 1, 2, 16416, 16705);
	set_root_windows(wka_root, 64, 40000);
	bwr_loaded(4, 4, "0000:03:00.0\n");
	sim_writef("bus/pci/devices/0000:03:00.0/power/control", "on\n");
	sim_writef("bus/pci/devices/0000:03:00.0/power/runtime_status", "active\n");
	sim.grow_windows = 1;
	sim.grow_pref_mib = 17569;
	sim.pf_pref_mib = 16416;
	sim.suspend_before_rescan = 1;
	rc = run_host(activate_host, &out);
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_COLD_CYCLE && contains(out, "0000:03:00.0 did not come back after the rescan; ") && !contains(out, "power/control stays on") &&
	      contains(out, "0000:00:02.0: bridge power/control restored to auto\n") && !contains(log, "sriov-manage") && count_of(log, "/rescan 1") == 1 &&
	      pos_of(log, "W devices/pci0000:00/0000:00:02.0/power/control auto") > pos_of(log, "/rescan 1") &&
	      !contains(log, "bus/pci/devices/0000:00:02.0/remove"),
	      "the card is missing after the rescan: rc=%d %s %s", rc, out, log ? log : "");
	free(log);
	free(out);
	sim.suspend_before_rescan = 0;

	/* The grown window (16800 MiB) does not hold 4 VFs: refused before any VF, naming the window before and after and what the VFs need; the port's value comes back. */
	bwr_host("bwr-win-small", cfg4, 1, 2, 16416, 16705);
	set_root_windows(wka_root, 64, 40000);
	bwr_loaded(4, 4, "0000:03:00.0\n");
	sim_writef("bus/pci/devices/0000:03:00.0/power/control", "on\n");
	sim_writef("bus/pci/devices/0000:03:00.0/power/runtime_status", "active\n");
	sim.grow_windows = 1;
	sim.grow_pref_mib = 16800;
	sim.pf_pref_mib = 16416;
	sim.zero_vf_bars_after_rescan = 1;
	rc = run_host(activate_host, &out);
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_FAIL &&
	      contains(out, "The prefetchable window above the card went from 16705 MiB to 16800 MiB. 4 VFs need 17569 MiB of prefetchable and ") &&
	      contains(out, "The largest count that fits is 1.") && contains(out, "The next activation loads the livepatch with 1 VFs") && contains(out, "Above 4G Decoding") && contains(out, "pci=realloc") &&
	      contains(out, "pci=hpmmioprefsize=<size> as well only when the card sits behind a hotplug port") &&
	      contains(out, "geforce-sriov does not remove a root port") && !contains(out, "echo 1 >") &&
	      contains(out, "0000:00:02.0: bridge power/control restored to auto\n") && !contains(log, "sriov-manage") &&
	      !contains(log, "bus/pci/devices/0000:00:02.0/remove"),
	      "the grown window is too small: rc=%d %s %s", rc, out, log ? log : "");
	free(log);
	free(out);
	/* The refusal kept what the rescan measured (1 VF fits the grown window), keyed by the windows before it: the next plan loads that count. */
	{
		char *fit = sim_text("state/window-fit");

		CHECK(fit && contains(fit, "0000:03:00.0 18874368 17516462080 1\n"), "the short rescan's count is kept for the next plan: %s", fit ? fit : "(none)");
		free(fit);
	}
	sim.zero_vf_bars_after_rescan = 0;
	sim.grow_windows = 0;
	sim.grow_pref_mib = 0;
	sim.pf_pref_mib = 0;

	/*
	 * The next boot's plan (the window is the firmware's again): with the room above the port unreadable the raise is accepted, with what
	 * the short rescan measured (1 VF) there is no raise, and with a measurement of 2 the module is raised to 2 and no further.
	 */
	bwr_host("bwr-persist", cfg4, 1, 2, 16416, 16705);
	sim_remove("devices/pci0000:00/resource"); /* a root port: the room above it is not readable */
	n = bwr_plan(cfg4, &needed, &vfs);
	CHECK(n == 1 && vfs == 4, "room unknown, nothing measured: the raise to 4 stands (%u PFs, %u)", n, vfs);
	sim_writef("state/window-fit", "0000:03:00.0 18874368 17516462080 1\n");
	n = bwr_plan(cfg4, &needed, &vfs);
	CHECK(n == 0 && !needed, "a short rescan measured 1 VF: no raise on the same windows (%u PFs)", n);
	sim_writef("state/window-fit", "0000:03:00.0 18874368 17516462080 2\n");
	n = bwr_plan(cfg4, &needed, &vfs);
	CHECK(n == 1 && vfs == 2, "a measurement of 2: the raise is limited to 2 (%u PFs, %u)", n, vfs);
	sim_writef("state/window-fit", "0000:03:00.0 18874368 20000000000 2\n");
	n = bwr_plan(cfg4, &needed, &vfs);
	CHECK(n == 1 && vfs == 4, "other windows: the measurement is stale (%u PFs, %u)", n, vfs);

	/* The layout after the rescan does not fit the slot (it changed since the module checked it at load): refused before any VF. */
	bwr_host("bwr-act-layout", cfg3, 1, 2, 16416, 20000);
	bwr_loaded(3, 3, "0000:03:00.0\n");
	sim_bw_offset_after = 31; /* the PF reads ari_enabled=1 after the rescan, so the whole function space counts: 31, 32 and 33 do not fit it */
	rc = run_host(activate_host, &out);
	sim_bw_offset_after = 0;
	CHECK(rc == GS_EXIT_FAIL && contains(out, "3 VFs would not fit the card's slot after the rescan (VF offset 31, stride 1, functions in use 0x03): a VF would land beyond the last function the card decodes"),
	      "the layout after the rescan: rc=%d %s", rc, out);
	free(out);

	/* An Ada card (hidden capabilities) and a Blackwell card: one module, the Ada card listed in bdfs with its own count, the Blackwell card raised. */
	act_host("bwr-mixed", &topo_default, gpu_ada, 0, NULL, wka_root, sizeof(wka_root));
	wka_record("bdfs=0000:03:00.0,0000:04:00.0\nvfs=3\n");
	make_card(wka_root, &topo_display, gpu_bw_04, 0, "0/1");
	set_vf_bars(wka_root, &topo_display, "0000:04:00.0", 1);
	set_bridge_windows(wka_root, &topo_display, 18, 1440);
	sim_writef("bus/pci/devices/0000:04:00.0/power/control", "on\n");
	sim_writef("bus/pci/devices/0000:04:00.0/power/runtime_status", "active\n");
	bwr_pf("devices/pci0000:00/0000:00:03.0/0000:04:00.0", "0000:04:00.0", 1, 2, 100);
	sim_remove("module/geforce_sriov");
	sim_writef("livepatch.conf", "bdfs=0000:03:00.0,0000:04:00.0\nvfs=3\n");
	memset(&lp_opts, 0, sizeof(lp_opts));
	rc = run_host(livepatch_host, &out);
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_OK && contains(out, "livepatch geforce_sriov loaded for 0000:03:00.0, 0000:04:00.0; activation does the rest") &&
	      contains(log, "R modprobe geforce_sriov ari=1 msix=1 vfs=3 bdfs=0000:03:00.0 blackwell_bdfs=0000:04:00.0 blackwell_vfs=3\n"),
	      "Ada and Blackwell: rc=%d %s %s", rc, out, log ? log : "");
	free(log);
	free(out);
	/* The dry run of that host, the module as that load left it: both cards are removed and rescanned before their VFs are enabled. */
	act_opts.dry_run = 1;
	rc = run_host(activate_host, &out);
	act_opts.dry_run = 0;
	CHECK(rc == GS_EXIT_OK &&
	      contains(out, "0000:03:00.0: remove and rescan the empty bus") && contains(out, "0000:04:00.0: remove and rescan the empty bus"),
	      "Ada and Blackwell, dry run: rc=%d %s", rc, out);
	free(out);
	memset(&lp_opts, 0, sizeof(lp_opts));

	/* status and the host check: what the card is given, and why not more. */
	bwr_host("bwr-status", cfg4, 1, 2, 16416, 20000);
	rc = wks_status(wka_root, cfg4, &wka_src, &out);
	CHECK(contains(out, "  VF count: geforce-sriov raises the card's own TotalVFs of 1 to 4 through the livepatch (vfs=4)\n") &&
	      contains(out, "  VF limit: this GPU can have up to 6 VFs (a Blackwell GPU at most 16, fewer when its slot or the address space above it holds fewer; activation may grow that space). sudo geforce-sriov setup sets how many\n"),
	      "status, a raise: the count and the cap (exit %d): %s", rc, out);
	free(out);
	rc = wks_status(wka_root, cfg0, &wka_src, &out);
	CHECK(contains(out, "  VF count: geforce-sriov raises the card's own TotalVFs of 1 to 4 through the livepatch (the default VF count of 4)\n"),
	      "status, no vfs line: the default is raised (exit %d): %s", rc, out);
	free(out);
	/* A closed build whose record names no blackwell_vfcount: status does not say the driver count is raised. */
	writef(wka_src.record, "kernel=6.8.0\nmodule_build_id=deadbeef01020304\ndisplay=1\nhost_cuda=0\n");
	rc = wks_status(wka_root, cfg4, &wka_src, &out);
	CHECK(contains(out, "this driver build lacks the Blackwell VF-count patch") && !contains(out, "through the livepatch"),
	      "status, a build without the VF-count sites (exit %d): %s", rc, out);
	free(out);
	/* A build for fewer VFs than the raise: status names the count the driver accepts and the command that rebuilds it. */
	writef(wka_src.record, "kernel=6.8.0\nmodule_build_id=deadbeef01020304\ndisplay=1\nhost_cuda=0\nblackwell_vfcount=2\n");
	rc = wks_status(wka_root, cfg4, &wka_src, &out);
	CHECK(contains(out, "this driver build accepts 2 VFs per Blackwell card") && contains(out, "`sudo geforce-sriov rebuild` to build the driver for 4") &&
	      contains(out, "Next: sudo geforce-sriov rebuild (it builds the driver for the VF count above), then reboot") && rc != GS_EXIT_OK,
	      "status, a build for 2 VFs under a raise to 4 (exit %d): %s", rc, out);
	free(out);
	bwr_eval(cfg4, &r);
	CHECK(gs_bw_driver_short(&r), "a build for 2 under a raise to 4 is short");
	writef(wka_src.record, "kernel=6.8.0\nmodule_build_id=deadbeef01020304\ndisplay=1\nhost_cuda=0\nblackwell_vfcount=4\n");
	bwr_eval(cfg4, &r);
	CHECK(r.state == GS_BW_RAISE && !gs_bw_driver_short(&r), "a build for 4 under a raise to 4 is not short");
	bwr_host("bwr-status-room", cfg4, 1, 2, 16416, 16705);
	rc = wks_status(wka_root, cfg4, &wka_src, &out);
	CHECK(contains(out, "  VF count: vfs=4 is above the card's own TotalVFs of 1, and the card has no room for more: 2 VFs need 16993 MiB") &&
	      contains(out, "; geforce-sriov presents 1\n") && contains(out, "geforce-sriov kernel module: not needed (no selected GPU needs it)\n"),
	      "status, no room (exit %d): %s", rc, out);
	free(out);
	bwr_host("bwr-status-loaded", cfg4, 1, 2, 16416, 20000);
	bwr_loaded(4, 4, "0000:03:00.0\n");
	rc = wks_status(wka_root, cfg4, &wka_src, &out);
	CHECK(contains(out, "geforce-sriov kernel module: loaded") &&
	      contains(out, " (ARI on and MSI-X on for Ampere and Ada; a Blackwell card shows both itself; 4 VFs for no GPU; Blackwell: 4 VFs for 0000:03:00.0)\n"),
	      "status, the module's parameters (exit %d): %s", rc, out);
	free(out);
	/*
	 * One planned count for status and activation: the module is loaded with 3 (a count it keeps for the rest of the boot). Detects:
	 * the status table saying "settings give 4" while activation and the status detail say 3. VM configs are not read
	 * by either, so a VM naming more VFs than the card has cannot change the count.
	 */
	{
		struct gs_host ph = { .sys = wka_root };
		struct gs_config pcfg;
		struct gs_build pb;
		struct gs_card pc;
		struct gs_addr ppf;
		char pwhy[200];
		unsigned int planned, plain;

		bwr_host("bwr-planned", cfg0, 1, 2, 16416, 20000);
		bwr_loaded(3, 3, "0000:03:00.0\n");
		sim_writef("etc/pve/qemu-server/9001.conf", "hostpci0: 0000:03:00.7,mdev=nvidia-1519,pcie=1\n");
		config_of(&pcfg, cfg0);
		gs_driver_build_read(wka_src.record, "6.8.0", NULL, &pb);
		gs_addr_parse("0000:03:00.0", &ppf);
		gs_card_inspect(wka_root, &ppf, &pc);
		gs_blackwell_raise(&ph, &pcfg, &pb, &pc, &r);
		plain = gs_card_vfs(&pcfg, &pc, pwhy, sizeof(pwhy));
		planned = gs_card_planned_vfs(&ph, &pcfg, &pc, pwhy, sizeof(pwhy));
		CHECK(r.want == 3 && planned == 3 && plain == 4, "planned count follows the loaded module like activation: raise want %u, planned %u, plain gs_card_vfs %u", r.want, planned, plain);
		sim_remove("module/geforce_sriov");
		gs_blackwell_raise(&ph, &pcfg, &pb, &pc, &r);
		planned = gs_card_planned_vfs(&ph, &pcfg, &pc, pwhy, sizeof(pwhy));
		CHECK(r.want == planned, "no module loaded: both give %u and %u", r.want, planned);
		config_of(&pcfg, "bdfs=0000:03:00.0\nvfs=3\n");
		gs_blackwell_raise(&ph, &pcfg, &pb, &pc, &r);
		CHECK(r.want == 3 && gs_card_planned_vfs(&ph, &pcfg, &pc, pwhy, sizeof(pwhy)) == gs_card_vfs(&pcfg, &pc, pwhy, sizeof(pwhy)),
		      "a set count is the same in both: %u", r.want);
	}
	bwr_host("bwr-hostcheck", cfg4, 1, 2, 16416, 20000);
	gs_pathf(cfgp, sizeof(cfgp), "%s/bwr-config", wka_root);
	writef(cfgp, "%s", cfg4);
	extra.build = &wka_src;
	rc = run_hostcheck(&out, GS_HOSTCHECK_PRE, wka_root, cfgp, &extra);
	CHECK(contains(out, "[INFO] 0000:03:00.0: geforce-sriov raises the card's own TotalVFs of 1 to 4 through the livepatch (vfs=4)\n") &&
	      contains(out, "0000:03:00.0: enough address space for 4 VFs (the bridge's current windows"), "host check, a raise (exit %d): %s", rc, out);
	free(out);
	bwr_host("bwr-hostcheck-room", cfg4, 1, 2, 16416, 16705);
	writef(cfgp, "%s", cfg4);
	rc = run_hostcheck(&out, GS_HOSTCHECK_PRE, wka_root, cfgp, &extra);
	CHECK(contains(out, "[WARN] 0000:03:00.0: vfs=4 is above the card's own TotalVFs of 1, and the card has no room for more: 2 VFs need 16993 MiB"),
	      "host check, no room (exit %d): %s", rc, out);
	free(out);
}

/* ---- the vGPU scheduler: keys, NVIDIA's registry setting RmPVMRL and status ---- */

/*
 * Failures detected: a scheduler key that parses but is stored or written wrong, a canonical text that does not read back the
 * same, a card's own key (D168) lost, taken for the host's or not written back, and the withdrawn scheduler_persist key and the
 * tuning keys (D174) accepted again.
 */
static void test_scheduler_config(void)
{
	static const char full[] = "scheduler=equal-share\n";
	static const char card[] = "bdfs=0000:03:00.0,0000:04:00.0\nscheduler.0000:04:00.0=fixed-share\n";
	struct gs_config c, d;
	struct gs_sched s;
	char err[256], text[4096];

	gs_config_defaults(&c);
	CHECK(c.sched.policy == GS_SCHED_BEST_EFFORT, "the default is NVIDIA's best effort");
	CHECK(gs_config_parse(full, strlen(full), &c, err, sizeof(err)) == 0 && c.sched.policy == GS_SCHED_EQUAL_SHARE, "equal share: %s", err);
	CHECK(gs_config_render(&c, text, sizeof(text)) > 0 && contains(text, full), "the canonical text keeps the key: %s", text);
	CHECK(gs_config_parse(text, strlen(text), &d, err, sizeof(err)) == 0 && d.sched.policy == GS_SCHED_EQUAL_SHARE,
	      "the canonical text reads back the same: %s", err);
	CHECK(gs_config_parse("scheduler=best-effort\n", 22, &c, err, sizeof(err)) == 0 && c.sched.policy == GS_SCHED_BEST_EFFORT, "best-effort is accepted: %s", err);
	CHECK(gs_config_render(&c, text, sizeof(text)) > 0 && !contains(text, "scheduler"), "best effort writes no key: %s", text);
	CHECK(gs_config_parse("scheduler=fixed-share\n", 22, &c, err, sizeof(err)) == 0 && c.sched.policy == GS_SCHED_FIXED_SHARE,
	      "fixed share, NVIDIA's third policy, is accepted: %s", err);
	CHECK(gs_config_parse("scheduler=round-robin\n", 22, &c, err, sizeof(err)) == -1 &&
	      contains(err, "scheduler must be best-effort, equal-share or fixed-share"), "another policy is refused: %s", err);
	{
		static const char freq[] = "scheduler=equal-share\nscheduler_freq_hz=480\n";
		static const char avg[] = "bdfs=0000:03:00.0\nscheduler.0000:03:00.0=equal-share\nscheduler_avg_factor.0000:03:00.0=33\n";

		CHECK(gs_config_parse(freq, strlen(freq), &c, err, sizeof(err)) == -1 && contains(err, "line 2: unknown key 'scheduler_freq_hz'"),
		      "the frequency key is gone: %s", err);
		CHECK(gs_config_parse(avg, strlen(avg), &c, err, sizeof(err)) == -1 && contains(err, "line 3: "), "the averaging factor key is gone: %s", err);
	}
	/* A key given twice. */
	{
		static const char *const twice[] = {
			"scheduler=equal-share\nscheduler=equal-share\n",
			"bdfs=0000:03:00.0\nscheduler.0000:03:00.0=equal-share\nscheduler.0000:03:00.0=equal-share\n",
		};

		for (size_t i = 0; i < sizeof(twice) / sizeof(twice[0]); i++)
			CHECK(gs_config_parse(twice[i], strlen(twice[i]), &c, err, sizeof(err)) == -1, "%s: %s", twice[i], err);
	}
	/* A card's own keys win for that card only; the other card keeps the host's (best effort here); they render back. */
	CHECK(gs_config_parse(card, strlen(card), &c, err, sizeof(err)) == 0, "per-card keys: %s", err);
	s = gs_config_sched_for(&c, "0000:04:00.0");
	CHECK(s.policy == GS_SCHED_FIXED_SHARE, "the card's own: %u", s.policy);
	s = gs_config_sched_for(&c, "0000:03:00.0");
	CHECK(s.policy == GS_SCHED_BEST_EFFORT, "the other card follows the host's: %u", s.policy);
	CHECK(gs_config_render(&c, text, sizeof(text)) > 0 && contains(text, "scheduler.0000:04:00.0=fixed-share\n") &&
	      !contains(text, "\nscheduler="), "rendered: %s", text);
	{
		static const char cap_be[] = "bdfs=0000:03:00.0,0000:04:00.0\nscheduler.0000:04:00.0=equal-share\nframe_rate_cap.0000:03:00.0=off\n";
		static const char cap_eq[] = "bdfs=0000:03:00.0,0000:04:00.0\nscheduler.0000:04:00.0=equal-share\nframe_rate_cap.0000:04:00.0=off\n";

		/* The cap rule follows each card's own scheduler (D165): off is refused on a share card only. */
		CHECK(gs_config_parse(cap_be, strlen(cap_be), &c, err, sizeof(err)) == 0, "cap off on the best effort card: %s", err);
		CHECK(gs_config_parse(cap_eq, strlen(cap_eq), &c, err, sizeof(err)) == -1 &&
		      contains(err, "frame_rate_cap.0000:04:00.0=off needs the best effort scheduler on that card"), "cap off on the equal share card: %s", err);
	}
	CHECK(gs_config_parse("scheduler=equal-share\nscheduler_persist=on\n", 43, &c, err, sizeof(err)) == -1 &&
	      contains(err, "line 2: unknown key 'scheduler_persist'"), "the withdrawn scheduler_persist key is refused: %s", err);
	CHECK(gs_config_parse("scheduler=equal-share\n", 22, &c, err, sizeof(err)) == 0, "without the key nothing changes: %s", err);
}

/* A status call on the fixture host; the scheduler line reads NVIDIA's state through the simulator's nvidia-smi. */
static int sched_status(const char *config, char **out)
{
	char cfg[GS_PATH_MAX];

	gs_pathf(cfg, sizeof(cfg), "%s/sched-config", wka_root);
	writef(cfg, "%s", config);
	memset(&wks_opts, 0, sizeof(wks_opts));
	wks_opts.sysroot = wka_root;
	wks_opts.config_path = cfg;
	wks_opts.build = &wka_src;
	wks_opts.run_dir = sim.run;
	wks_opts.unit_capture = sim_capture;
	return run_host(wks_host, out);
}

/* The loaded module's parameters as NVIDIA prints them, with entry its RegistryDwordsPerDevice ("" for none). */
static void sched_loaded(const char *entry)
{
	char text[512];

	snprintf(text, sizeof(text), "ResmanDebugLevel: 4294967295\nEnableGpuFirmware: 0\nRegistryDwords: \"\"\nRegistryDwordsPerDevice: \"%s\"\n", entry);
	sim_writef("proc/driver/nvidia/params", text);
}

/* No VF of the card at 03:00.0 (functions 4 to 7) has a vGPU type, as on a Proxmox host whose VMs are stopped. */
static void sched_untyped(void)
{
	for (unsigned int fn = 4; fn < 8; fn++) {
		char rel[96];

		snprintf(rel, sizeof(rel), "bus/pci/devices/0000:03:00.%u/nvidia/current_vgpu_type", fn);
		if (sim_exists(rel))
			sim_writef(rel, "0");
	}
}

/*
 * Failures detected: an RmPVMRL value that is not NVIDIA's encoding (user guide table "RmPVMRL Registry Key": 0x01 and 0x11), an
 * entry written for a best effort card or a card's own value taken from the host's, a list cut short instead of refused; at
 * activation, a command when NVIDIA already reports the config's policy, no command (or an error) for a policy NVIDIA does not report
 * (nvidia-smi now on a card with no typed VF, the next boot with its reason otherwise or on a refusal), "now" said when the policy
 * read back is not the config's, a change back to best effort judged by the value the module loaded (finding e); and a status line
 * that does not show the card's scheduler and the policy NVIDIA reports.
 */
static void test_scheduler_registry(void)
{
	static const char eq[] = "bdfs=0000:03:00.0\nscheduler=equal-share\n";
	static const char two[] = "bdfs=0000:03:00.0,0000:04:00.0\nscheduler=equal-share\n";
	static const char mixed[] = "bdfs=0000:03:00.0,0000:04:00.0\nscheduler.0000:04:00.0=fixed-share\n";
	static const char set[] = "R nvidia-smi vgpu set-scheduler-state -i 0000:03:00.0 -p 2\n";
	struct gs_config c;
	struct gs_sched s = { 0 };
	char err[256], line[512], *out, *log;
	int rc;

	gs_config_defaults(&c);
	CHECK(gs_sched_rmpvmrl(&c.sched) == 0 && gs_sched_registry_option(&c, line, sizeof(line)) == 0 && !line[0], "best effort writes no option: %s", line);
	CHECK(gs_config_parse(two, strlen(two), &c, err, sizeof(err)) == 0, "%s", err);
	CHECK(gs_sched_rmpvmrl(&c.sched) == 0x01, "equal share with NVIDIA's defaults is 0x01: %#x", gs_sched_rmpvmrl(&c.sched));
	CHECK(gs_sched_registry_option(&c, line, sizeof(line)) > 0 &&
	      strcmp(line, "options nvidia NVreg_RegistryDwordsPerDevice=\"pci=0000:03:00.0;RmPVMRL=0x00000001;pci=0000:04:00.0;RmPVMRL=0x00000001\"\n") == 0,
	      "one entry per selected card: %s", line);
	CHECK(gs_sched_registry_option(&c, line, 40) == -1 && !line[0], "a buffer too small is refused, not cut: %s", line);
	s.policy = GS_SCHED_FIXED_SHARE;
	CHECK(gs_sched_rmpvmrl(&s) == 0x11, "fixed share is 0x11: %#x", gs_sched_rmpvmrl(&s));
	/* Per card (D168): the best effort card has no entry, the fixed share card its own value. */
	CHECK(gs_config_parse(mixed, strlen(mixed), &c, err, sizeof(err)) == 0 && gs_sched_registry_option(&c, line, sizeof(line)) > 0 &&
	      strcmp(line, "options nvidia NVreg_RegistryDwordsPerDevice=\"pci=0000:04:00.0;RmPVMRL=0x00000011\"\n") == 0, "mixed cards: %s %s", err, line);

	/* Activation: no command and no scheduler line while NVIDIA reports the config's policy, with or without the key. */
	for (int k = 0; k < 2; k++) {
		wka_host(k ? "sched-eq" : "sched-none", gpu_ada, k ? eq : NULL);
		sched_loaded(k ? "pci=0000:03:00.0;RmPVMRL=0x00000001" : "");
		if (k)
			sim_writef("sim.sched", "2");
		rc = run_host(activate_host, &out);
		free(out);
		rc = run_host(activate_host, &out);
		log = sim_text("sim.log");
		CHECK(rc == GS_EXIT_OK && !contains(log, "set-scheduler-state") && contains(log, "R nvidia-smi vgpu -i 0000:03:00.0 -ss\n") &&
		      !contains(out, "scheduler"),
		      "activation %s the key reads the policy and runs no scheduler command (exit %d): %s%s", k ? "with" : "without", rc, out, log);
		free(log);
		free(out);
	}
	sim_remove("sim.sched");
	/* A change since the module loaded, no VF typed: nvidia-smi sets it now and reads it back; a second run changes nothing. */
	sched_loaded("");
	sim_writef("sim.log", "");
	sched_untyped();
	rc = run_host(activate_host, &out);
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_OK && contains(log, set) && pos_of_last(log, "R nvidia-smi vgpu -i 0000:03:00.0 -ss\n") > pos_of(log, set) &&
	      pos_of_last(log, "nvidia/current_vgpu_type") > pos_of(log, set) &&
	      contains(out, "0000:03:00.0: scheduler set to equal share now with nvidia-smi"),
	      "set now (exit %d): %s%s", rc, out, log);
	free(log);
	free(out);
	sim_writef("sim.log", "");
	sched_untyped();
	rc = run_host(activate_host, &out);
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_OK && !contains(log, "set-scheduler-state") && !contains(out, "scheduler"), "set already this boot (exit %d): %s%s", rc, out, log);
	free(log);
	free(out);
	/* nvidia-smi refuses (a desktop or a vGPU on the GPU): the next boot, exit 0. */
	sim_remove("sim.sched");
	sim.sched_refuse = 1;
	sched_untyped();
	rc = run_host(activate_host, &out);
	CHECK(rc == GS_EXIT_OK && contains(out, "0000:03:00.0: scheduler equal share takes effect at the next boot: "
					   "nvidia-smi vgpu set-scheduler-state refused it: Unable to set the vGPU scheduler state on GPU \"00000000:03:00.0\". (it reads Best Effort now)\n") &&
	      !contains(out, "now with nvidia-smi"),
	      "a refusal is the next boot with nvidia-smi's reason, never an error (exit %d): %s", rc, out);
	free(out);
	sim.sched_refuse = 0;
	/* nvidia-smi exits 0 and the policy reads Best Effort after it: no "now", the next boot with what was read. */
	sim.sched_stuck = 1;
	sched_untyped();
	rc = run_host(activate_host, &out);
	CHECK(rc == GS_EXIT_OK && !contains(out, "now with nvidia-smi") &&
	      contains(out, "takes effect at the next boot: after nvidia-smi vgpu set-scheduler-state, `nvidia-smi vgpu -i 0000:03:00.0 -ss` reads Best Effort\n"),
	      "a set NVIDIA did not take is not said as done (exit %d): %s", rc, out);
	free(out);
	sim.sched_stuck = 0;
	/* A VF with a vGPU type: no command, the next boot. */
	sched_untyped();
	sim_writef("bus/pci/devices/0000:03:00.4/nvidia/current_vgpu_type", "942");
	sim_writef("sim.log", "");
	rc = run_host(activate_host, &out);
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_OK && !contains(log, "set-scheduler-state") && contains(out, "takes effect at the next boot: VF 0 has a vGPU type"),
	      "a typed VF waits for the boot (exit %d): %s%s", rc, out, log);
	free(log);
	free(out);
	sim_writef("bus/pci/devices/0000:03:00.4/nvidia/current_vgpu_type", "0");

	/*
	 * Finding e: the module loaded best effort, equal share was set at once in this boot, and the config goes back to NVIDIA's default
	 * (no key). The value the module loaded equals the config's; NVIDIA's policy does not: set back now, read back, said.
	 */
	sched_loaded("");
	sim_writef("sim.sched", "2");
	config_of(&act_cfg, "bdfs=0000:03:00.0\n");
	sched_untyped();
	sim_writef("sim.log", "");
	rc = run_host(activate_host, &out);
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_OK && contains(log, "R nvidia-smi vgpu set-scheduler-state -i 0000:03:00.0 -p 1\n") &&
	      contains(out, "0000:03:00.0: scheduler set to best effort now with nvidia-smi") && !contains(out, "next boot"),
	      "back to best effort is set now, judged by NVIDIA's policy (exit %d): %s%s", rc, out, log);
	free(log);
	free(out);

	/* status: the card's scheduler (the next boot's) and the policy NVIDIA reports now. */
	sim_remove("sim.sched");
	rc = sched_status(eq, &out);
	CHECK(contains(out, "\n  scheduler: reads Best Effort now; equal share (RmPVMRL=0x00000001) from the next boot\n"),
	      "status before the boot that reads the key (exit %d): %s", rc, out);
	free(out);
	sim_writef("sim.sched", "2");
	rc = sched_status(eq, &out);
	CHECK(contains(out, "\n  scheduler: equal share (RmPVMRL=0x00000001); reads Equal Share\n"),
	      "status once NVIDIA reads it (exit %d): %s", rc, out);
	free(out);
	rc = sched_status("bdfs=0000:03:00.0\n", &out);
	CHECK(contains(out, "\n  scheduler: reads Equal Share now; best effort (NVIDIA's default) from the next boot\n"),
	      "status with the key removed (exit %d): %s", rc, out);
	free(out);
	sim_remove("sim.sched");
	rc = sched_status("bdfs=0000:03:00.0\n", &out);
	CHECK(contains(out, "\n  scheduler: best effort (NVIDIA's default); reads Best Effort\n"), "best effort set and read (exit %d): %s", rc, out);
	free(out);
	rc = sched_status("bdfs=0000:03:00.0\nscheduler.0000:03:00.0=fixed-share\n", &out);
	CHECK(contains(out, "\n  scheduler: reads Best Effort now; fixed share (RmPVMRL=0x00000011) from the next boot\n"),
	      "a card's own scheduler (exit %d): %s", rc, out);
	free(out);
}

#define PC_PARSE(text) (gs_config_parse((text), strlen(text), &c, err, sizeof(err)))

/*
 * Per-card choices (vfs.<address>, type.<address>): the keys parse in any order, a card without its own count falls back to vfs
 * and then the default, the file renders back to what was read, and every refusal names its line. Each CHECK
 * names the failure it detects: a per-card key that is ignored, applied to the wrong card, accepted for an unselected card,
 * or written back without its address.
 */
static void test_percard_config(void)
{
	static const char *const A = "0000:03:00.0", *const B = "0000:04:00.0";
	struct gs_config c, back;
	char err[512], text[4096];
	struct gs_addr dev[2];

	CHECK(PC_PARSE("vfs.0000:04:00.0=2\ntype.0000:03:00.0=1518\nbdfs=0000:03:00.0,0000:04:00.0\nvfs=3\n") == 0 && c.ncard == 2,
	      "per-card keys before bdfs parse: %s", err);
	CHECK(gs_config_vfs_for(&c, A) == 3 && gs_config_vfs_for(&c, B) == 2 && gs_config_vfs_for(&c, B) == 2 &&
	      gs_config_vfs_for(&c, NULL) == 3, "vfs.<address> wins for its card, vfs for the other");
	CHECK(gs_config_vgpu_type_for(&c, A) == 1518 && gs_config_vgpu_type_for(&c, B) == 0,
	      "type.<address> wins for its card; the other has no type from the config (its default applies)");
	CHECK(gs_config_render(&c, text, sizeof(text)) > 0 && contains(text, "\nvfs.0000:04:00.0=2\n") && contains(text, "\ntype.0000:03:00.0=1518\n") &&
	      PC_PARSE(text) == 0, "render keeps the per-card keys: %s", err);
	back = c;
	CHECK(back.ncard == 2 && strcmp(back.card[0].pf, B) == 0 && back.card[0].vfs == 2 && strcmp(back.card[1].pf, A) == 0 && back.card[1].type == 1518,
	      "render round trip of the per-card keys");

	/* The default count of each generation when nothing is set. */
	gs_config_defaults(&c);
	CHECK(gs_config_vfs_for(&c, A) == 4 && gs_config_vfs_for(&c, A) == 4 && gs_config_vfs_for(&c, A) == 4 &&
	      !gs_config_vfs_is_set(&c, A), "defaults 4, 4, 4");

	CHECK(PC_PARSE("vfs.0000:04:00.0=2\nbdfs=0000:03:00.0\n") != 0 &&
	      strcmp(err, "line 1: 0000:04:00.0 is not in bdfs; vfs.<address> and type.<address> name a selected card") == 0,
	      "a card that is not selected: %s", err);
	CHECK(PC_PARSE("bdfs=0000:03:00.0\nvfs.0000:03:00.0=2\nvfs.0000:03:00.0=3\n") != 0 &&
	      strcmp(err, "line 3: duplicate key 'vfs.0000:03:00.0'") == 0, "a duplicate per-card key: %s", err);
	CHECK(PC_PARSE("bdfs=0000:03:00.0\nvfs.0000:03:00.1=2\n") != 0 && contains(err, "line 2: 'vfs.0000:03:00.1' needs a full PCI address"),
	      "a VF function, not a PF: %s", err);
	CHECK(PC_PARSE("bdfs=0000:03:00.0\nvfs.=2\n") != 0 && contains(err, "line 2: 'vfs.' needs a full PCI address"), "no address: %s", err);
	CHECK(PC_PARSE("bdfs=0000:03:00.0\nvfs.0000:03:00.0=0\n") != 0 && contains(err, "line 2: vfs.0000:03:00.0 must be a number of VFs from 1 to 16"),
	      "vfs.<address>=0: %s", err);
	CHECK(PC_PARSE("bdfs=0000:03:00.0\nvfs.0000:03:00.0=17\n") != 0 && contains(err, "must be a number of VFs from 1 to 16"), "vfs.<address>=17: %s", err);
	CHECK(PC_PARSE("bdfs=0000:03:00.0\ntype.0000:03:00.0=0\n") != 0 && contains(err, "line 2: type.0000:03:00.0 must be a vGPU type ID from 1 to"),
	      "type.<address>=0: %s", err);
	/* vf_types.<address> parses now (it was reserved in 0.5.0 development): a list read as a single number, with a gap or past 16 entries is refused, and the card's row decides at use whether mixed sizes are offered. */
	CHECK(PC_PARSE("bdfs=0000:03:00.0\nvf_types.0000:03:00.0=942,942,946\n") == 0 && c.card[0].nvf_types == 3 && c.card[0].vf_types[2] == 946 &&
	      gs_config_render(&c, text, sizeof(text)) > 0 && contains(text, "\nvf_types.0000:03:00.0=942,942,946\n"), "vf_types parses and renders: %s", err);
	CHECK(PC_PARSE("bdfs=0000:03:00.0\nvf_types.0000:03:00.0=942,,946\n") != 0 && contains(err, "line 2: vf_types.0000:03:00.0 must list one vGPU type ID for each VF"), "a gap in vf_types: %s", err);
	CHECK(PC_PARSE("bdfs=0000:03:00.0\nvf_types.0000:03:00.0=942,\n") != 0 && contains(err, "must list one vGPU type ID"), "a trailing comma in vf_types: %s", err);
	CHECK(PC_PARSE("bdfs=0000:03:00.0\nvf_types.0000:03:00.0=942\nvf_types.0000:03:00.0=943\n") != 0 && contains(err, "line 3: duplicate key 'vf_types.0000:03:00.0'"), "vf_types twice: %s", err);
	CHECK(PC_PARSE("bdfs=0000:03:00.0\nfoo.0000:03:00.0=1\n") != 0 && strcmp(err, "line 2: unknown key 'foo.0000:03:00.0'") == 0, "unknown dotted key: %s", err);
	CHECK(PC_PARSE("bdfs=0000:03:00.0\nVfs.0000:03:00.0=1\n") != 0 && contains(err, "key must match"), "an upper case key: %s", err);

	/* The selection changes: the keys of a card that leaves go with it; install --vfs N sets one count for every card. */
	CHECK(PC_PARSE("bdfs=0000:03:00.0,0000:04:00.0\nvfs.0000:03:00.0=2\nvfs.0000:04:00.0=3\ntype.0000:04:00.0=1518\n") == 0, "two cards: %s", err);
	gs_addr_parse(B, &dev[0]);
	gs_config_select(&c, dev, 1);
	CHECK(c.nbdfs == 1 && c.ncard == 1 && strcmp(c.card[0].pf, B) == 0 && gs_config_render(&c, text, sizeof(text)) > 0 &&
	      !contains(text, "vfs.0000:03:00.0") && PC_PARSE(text) == 0, "a card that is not selected any more loses its keys: %s", err);
	CHECK(gs_config_set_vfs_all(&c, 2) == 1 && c.vfs == 2 && c.ncard == 1 && c.card[0].vfs == 0 && c.card[0].type == 1518 &&
	      gs_config_set_vfs_all(&c, 2) == 0, "--vfs N sets every card and keeps the types");
}

/*
 * The livepatch plan of two cards with different counts: each PF has its own count, the module's vfs is the largest, and the
 * module is given the map of the PFs that differ. With equal counts there is no map, so a host of one count loads the module
 * with the same parameters as before the per-card keys existed.
 */
static void test_percard_plan(void)
{
	struct gs_livepatch_plan p;
	struct gs_config c;
	char err[512], root[GS_PATH_MAX];

	fl_cards("pc-plan", (1u << GS_AMPERE) | (1u << GS_ADA), root, sizeof(root));
	CHECK(PC_PARSE("bdfs=0000:03:00.0,0000:04:00.0\nvfs.0000:03:00.0=2\nvfs.0000:04:00.0=3\n") == 0, "config: %s", err);
	gs_livepatch_plan(root, &c, NULL, &p);
	CHECK(p.npfs == 2 && p.pf_vfs[0] == 2 && p.pf_vfs[1] == 3 && p.vfs == 3 && p.vfs_set &&
	      strcmp(p.pf_map, "0000:03:00.0=2,0000:04:00.0=3") == 0,
	      "different counts: each PF has its own, vfs is the largest, the map names both (%u %u %u, %s)", p.pf_vfs[0], p.pf_vfs[1], p.vfs, p.pf_map);
	CHECK(PC_PARSE("bdfs=0000:03:00.0,0000:04:00.0\nvfs=3\n") == 0, "config: %s", err);
	gs_livepatch_plan(root, &c, NULL, &p);
	CHECK(p.npfs == 2 && p.vfs == 3 && p.vfs_set && !p.pf_map[0], "one count for both cards: no map");
	CHECK(PC_PARSE("bdfs=0000:03:00.0,0000:04:00.0\n") == 0, "config: %s", err);
	gs_livepatch_plan(root, &c, NULL, &p);
	CHECK(p.npfs == 2 && p.vfs == 4 && !p.vfs_set && !p.pf_map[0], "nothing set on the proprietary flavor: the module's own default of 4, not named");
	/* The largest count of the selection is what the activation's start timeout is sized for. */
	CHECK(PC_PARSE("bdfs=0000:03:00.0,0000:04:00.0\nvfs.0000:03:00.0=2\nvfs.0000:04:00.0=3\n") == 0, "config: %s", err);
	CHECK(gs_config_vfs_largest(&c) == 3, "the largest count of the selection");
	{
		char vfs[GS_PF_VFS_STR_SIZE];

		gs_config_vfs_text(&c, vfs, sizeof(vfs));
		CHECK(strcmp(vfs, "0000:03:00.0=2,0000:04:00.0=3") == 0, "the counts as one text: %s", vfs);
	}
	/* A count above the 4 the product presents is refused at parse, for the global key and a card's own. */
	{
		const struct gs_device *bw = gs_device_lookup(0x2d04);
		char why[512];

		CHECK(PC_PARSE("bdfs=0000:03:00.0,0000:04:00.0\nvfs.0000:03:00.0=17\n") != 0 && contains(err, "from 1 to 16"), "vfs.<address>=17 is refused at parse: %s", err);
		CHECK(PC_PARSE("bdfs=0000:03:00.0\nvfs.0000:03:00.0=4\n") == 0, "config: %s", err);
		CHECK(gs_vfs_check(bw, &c, "0000:03:00.0", why, sizeof(why)) == 0, "Blackwell, vfs.<address>=4: the ceiling itself passes");
		CHECK(PC_PARSE("bdfs=0000:03:00.0\nvfs.0000:03:00.0=17\n") != 0, "a count above the 16 of the PCI function space is refused at parse");
	}
}

/* ---- the per-card resolver (src/cardplan.c): types, counts and their caps ---- */

static int config_ok(struct gs_config *c, const char *text, char *err)
{
	return gs_config_parse(text, strlen(text), c, err, 256) == 0;
}

static void cp_type(char *t, size_t len, unsigned int id, const char *name, unsigned int fb, unsigned int size, const char *ids)
{
	size_t off = strlen(t);

	snprintf(t + off, len - off,
		 "    vGPU Type ID                          : 0x%x\n        Name                              : %s\n"
		 "        Max Instances                     : 32\n        FB Memory                         : %u MiB\n"
		 "        Placement Size                    : %u\n        Placement IDs                     : %s \n", id, name, fb, size, ids);
}

/* What `nvidia-smi vgpu -c -v` prints on a 16 GiB Blackwell card after the placement clamp: DC-3Q has 4 placements (ids as measured); ids3q replaces them. */
static void cp_table(char *t, size_t len, const char *ids3q)
{
	snprintf(t, len, "GPU 00000000:03:00.0\n");
	cp_type(t, len, 1518, "NVIDIA RTX Pro 6000 Blackwell DC-2B", 2048, 2, "0 2 4 6 8 10 12");
	cp_type(t, len, 1519, "NVIDIA RTX Pro 6000 Blackwell DC-3Q", 3072, 3, ids3q);
	cp_type(t, len, 1521, "NVIDIA RTX Pro 6000 Blackwell DC-4Q", 4096, 4, "0 4 9");
	cp_type(t, len, 1523, "NVIDIA RTX Pro 6000 Blackwell DC-6Q", 6144, 6, "0 7");
	cp_type(t, len, 1525, "NVIDIA RTX Pro 6000 Blackwell DC-8Q", 8192, 8, "0");
}

static void cp_card(struct gs_card *c, unsigned int device, const char *table)
{
	memset(c, 0, sizeof(*c));
	gs_addr_parse("0000:03:00.0", &c->pf);
	c->present = 1;
	c->entry = gs_device_lookup((unsigned short)device);
	c->has_sriov = 1;
	c->totalvfs = 1;
	if (table)
		c->ntypes = gs_vtypes_parse(table, c->types, GS_VTYPES_MAX, &c->placeable_mib);
}

/*
 * The resolver. Each CHECK names the failure it catches: a default type that ignores the card's own table (6 VFs of DC-3Q on a
 * card that places 4), a cap taken from the wrong card, a request that raises a count, a precedence that lets a lower key win,
 * and a mixed-size list accepted where its row says no.
 */
static void test_percard_resolver(void)
{
	char t[8192], why[300], err[256];
	struct gs_config c;
	struct gs_card card;
	struct gs_vgpu_card k;

	cp_table(t, sizeof(t), "0 3 7 10");
	cp_card(&card, 0x2d04, t);
	CHECK(card.ntypes == 5 && card.types[1].id == 1519 && card.types[1].instances == 4 && card.types[1].compute && card.types[1].fb_mib == 3072 &&
	      !card.types[0].compute && card.placeable_mib == 14336, "the table parses: %u types, DC-3Q %u instances, placeable %u", card.ntypes,
	      card.types[1].instances, card.placeable_mib);
	CHECK(config_ok(&c, "bdfs=0000:03:00.0\n", err), "config: %s", err);
	/* Default config: 4 asked; DC-3Q places 4 and DC-4Q 3 (its 3 placements): the default is DC-3Q, the largest Q type that lets all 4 VFs run
	 * (DC-2B, without CUDA, is never the default), and the count is the 4 it holds. */
	CHECK(gs_card_type(&c, &card, 0) == 1519 && gs_card_vfs(&c, &card, why, sizeof(why)) == 4 && !why[0],
	      "16 GiB card, defaults: type %u, VFs, why '%s'", gs_card_type(&c, &card, 0), why);
	/* A card that places 3 DC-3Q presents 3: the default count follows what the type holds. */
	cp_table(t, sizeof(t), "0 3 7");
	cp_card(&card, 0x2d04, t);
	CHECK(gs_card_vfs(&c, &card, why, sizeof(why)) == 3 && !why[0] && gs_card_wanted_vfs(&c, &card) == 3,
	      "a card that places 3 DC-3Q: the default count is the 3 it fits, nothing is cut: why '%s'", why);
	card.ntypes = 0;
	CHECK(gs_card_type(&c, &card, 0) == 0 && gs_card_vfs(&c, &card, why, sizeof(why)) == 4 && !why[0],
	      "no table: no default type is known yet, the generation's count, no cap: why '%s'", why);
	/* A card that places 32 DC-3Q: the default 4 fit, nothing is said. */
	cp_table(t, sizeof(t), "0 3 6 9 12 15 18 21 24 27 30 33 36 39 42 45 48 51 54 57 60 63 66 69 72 75 78 81 84 87 90 93");
	cp_card(&card, 0x2d04, t);
	CHECK(gs_card_type(&c, &card, 0) == 1519 && gs_card_vfs(&c, &card, why, sizeof(why)) == 4 && !why[0],
	      "large card: 4 x DC-3Q, the largest Q type that places 4 (DC-4Q places 3), why '%s'", why);
	/* The rule reads the card's list: with DC-3Q placing 3 and DC-5Q 4, DC-5Q is the largest that holds 4 VFs. */
	cp_table(t, sizeof(t), "0 3 7");
	cp_type(t, sizeof(t), 9998, "NVIDIA RTX Pro 6000 Blackwell DC-5Q", 5120, 5, "0 5 10 15");
	cp_card(&card, 0x2d04, t);
	card.fb_total_mib = 32768;
	CHECK(config_ok(&c, "bdfs=0000:03:00.0\n", err) && gs_card_type(&c, &card, 0) == 9998 && !gs_card_type_refusal(&c, &card, why, sizeof(why)) &&
	      gs_card_vfs(&c, &card, why, sizeof(why)) == 4, "the default is the largest Q type that holds 4: %u", gs_card_type(&c, &card, 0));
	CHECK(config_ok(&c, "bdfs=0000:03:00.0\ntype.0000:03:00.0=1519\n", err) && gs_card_type(&c, &card, 0) == 1519 &&
	      gs_card_vfs(&c, &card, why, sizeof(why)) == 3, "an explicit type.ADDRESS stays as it is: DC-3Q, 3 take it");
	CHECK(config_ok(&c, "bdfs=0000:03:00.0\nvfs.0000:03:00.0=4\ntype.0000:03:00.0=1519\n", err) && gs_card_type_refusal(&c, &card, why, sizeof(why)) &&
	      contains(why, "type 1519 (3 GiB) holds 3 VFs") && contains(why, "fewer than the 4 VFs chosen") && contains(why, "set vfs.0000:03:00.0=3"),
	      "a chosen count above what DC-3Q holds is refused: '%s'", why);
	CHECK(config_ok(&c, "bdfs=0000:03:00.0\nvfs.0000:03:00.0=3\ntype.0000:03:00.0=1519\n", err) && !gs_card_type_refusal(&c, &card, why, sizeof(why)),
	      "3 VFs are accepted");
	/* A table without placement IDs gives its count as Max Instances. */
	cp_table(t, sizeof(t), "N/A");
	cp_card(&card, 0x2d04, t);
	CHECK(card.types[1].id == 1519 && card.types[1].instances == 32, "no placement IDs: Max Instances is the count: %u", card.types[1].instances);
	/* Max Instances may be the larger card's: the card's memory bounds it (8000 MiB holds 2 of 3 GiB), and the chosen type is refused up front. */
	card.fb_total_mib = 8000;
	CHECK(gs_card_type_instances(&card, 1519) == 2 && config_ok(&c, "bdfs=0000:03:00.0\nvfs.0000:03:00.0=4\ntype.0000:03:00.0=1519\n", err) &&
	      gs_card_type_refusal(&c, &card, why, sizeof(why)) && contains(why, "holds 2 VFs") && contains(why, "set vfs.0000:03:00.0=2"),
	      "8000 MiB holds 2 DC-3Q, though Max Instances says 32: '%s'", why);
	/* Blackwell above the default of 4: the count is derived from the card. With its first VF at function 2 and no ARI (neither the
	 * card nor the port above), 8 VFs do not fit functions 2-7: it presents 6 and says why; with ARI on the card, the 8 fit. */
	card.fb_total_mib = 98304;
	card.sriov_offset = 2;
	card.sriov_stride = 1;
	CHECK(config_ok(&c, "bdfs=0000:03:00.0\nvfs.0000:03:00.0=8\n", err) && gs_card_vfs(&c, &card, why, sizeof(why)) == 6 &&
	      contains(why, "do not land on free functions of the card's slot"), "Blackwell, 8 VFs without ARI: 6, why '%s'", why);
	card.ari_enabled = 1;
	CHECK(gs_card_vfs(&c, &card, why, sizeof(why)) == 8 && !why[0], "Blackwell, 8 VFs with ARI: all 8, why '%s'", why);
	card.sriov_offset = 0;
	card.ari_enabled = 0;
	/* Ada stays at 4: a 5th VF is refused by the config check, naming ARI. */
	{
		const struct gs_device *ada = gs_device_lookup(0x2783);

		CHECK(ada && config_ok(&c, "bdfs=0000:03:00.0\nvfs.0000:03:00.0=5\n", err) && gs_vfs_check(ada, &c, "0000:03:00.0", why, sizeof(why)) < 0 &&
		      contains(why, "ARI decoding in the GPU does not work"), "Ada, 5 VFs: refused naming ARI: '%s'", why);
	}

	cp_table(t, sizeof(t), "0 3 7 10");
	cp_card(&card, 0x2d04, t);
	/* A type the user chose that holds fewer lowers the count; a count the user asked for below that is kept; no request raises it. */
	CHECK(config_ok(&c, "bdfs=0000:03:00.0\ntype.0000:03:00.0=1523\n", err) && gs_card_type(&c, &card, 3) == 1523 &&
	      gs_card_vfs(&c, &card, why, sizeof(why)) == 2 && !why[0], "DC-6Q holds 2: the default count follows the chosen type: why '%s'", why);
	CHECK(config_ok(&c, "bdfs=0000:03:00.0\nvfs.0000:03:00.0=3\n", err) && gs_card_vfs(&c, &card, why, sizeof(why)) == 3 && !why[0],
	      "vfs=3 below the 4 DC-3Q holds: 3, nothing said: why '%s'", why);
	CHECK(config_ok(&c, "bdfs=0000:03:00.0\nvfs.0000:03:00.0=4\n", err) && gs_card_vfs(&c, &card, why, sizeof(why)) == 4,
	      "vfs=16 never raises past what the type holds");
	/* An Ada card with a table that does not list its type: no cap is taken from it, the type is the generation's. */
	cp_card(&card, 0x2783, t);
	card.has_sriov = 0;
	CHECK(config_ok(&c, "bdfs=0000:03:00.0\n", err) && gs_card_vfs(&c, &card, why, sizeof(why)) == 4 && !why[0] && gs_card_type(&c, &card, 0) == 1519,
	      "Ada: the default comes from the card's own list (here DC-3Q places 4), no cap: why '%s'", why);

	/* Precedence: vf_types.<address>, then type.<address>, then the card's default. */
	cp_card(&card, 0x2d04, t);
	CHECK(config_ok(&c, "bdfs=0000:03:00.0\ntype.0000:03:00.0=1525\n", err) && gs_card_type(&c, &card, 0) == 1525,
	      "type.<address> sets the card's type");
	CHECK(config_ok(&c, "bdfs=0000:03:00.0\nvf_types.0000:03:00.0=1519,1519,1521,1521\n", err), "config: %s", err);
	/* Mixed sizes, the same path on every generation: the sizes apply per VF and are judged against the placeable region. */
	CHECK(gs_card_mixed(&c, &card, why, sizeof(why)) == 1 && gs_card_type(&c, &card, 0) == 1519 && gs_card_type(&c, &card, 2) == 1521 &&
	      gs_card_vfs(&c, &card, why, sizeof(why)) == 4 && !why[0], "mixed 3+3+4+4 GiB in 14 GiB: 4 VFs, why '%s'", why);
	gs_card_sizes_text(&c, &card, 4, why, sizeof(why));
	CHECK(strcmp(why, "3 GiB, 3 GiB, 4 GiB, 4 GiB") == 0, "the sizes text: %s", why);
	gs_vgpu_card_types(&c, &card, &k);
	CHECK(k.mixed && k.vf_type[1] == 1519 && k.vf_type[3] == 1521 && k.cap == 4, "the VF types of the card: mixed %d cap %u", k.mixed, k.cap);
	CHECK(config_ok(&c, "bdfs=0000:03:00.0\nvf_types.0000:03:00.0=1525,1525\n", err) && gs_card_mixed(&c, &card, why, sizeof(why)) == -1 &&
	      contains(why, "add up to 16384 MiB, and the card places 14336 MiB") && gs_card_vfs(&c, &card, why, sizeof(why)) == 1 &&
	      contains(why, "fit 1 VFs"), "two DC-8Q do not fit 14 GiB: '%s'", why);
	CHECK(config_ok(&c, "bdfs=0000:03:00.0\nvfs.0000:03:00.0=3\nvf_types.0000:03:00.0=1519,1519,1521,1521\n", err) &&
	      gs_card_mixed(&c, &card, why, sizeof(why)) == -1 && contains(why, "lists 4 types, and vfs says 3 VFs") && contains(why, "vfs.0000:03:00.0=4"),
	      "a list and a count that disagree: '%s'", why);
	CHECK(config_ok(&c, "bdfs=0000:03:00.0\nvf_types.0000:03:00.0=1519,7777\n", err) && gs_card_mixed(&c, &card, why, sizeof(why)) == -1 &&
	      contains(why, "names type 7777, which the card's own list does not have"), "a type the card does not list: '%s'", why);
}

/*
 * The host desktop on the boot display: mixed sizes are accepted beside it when they fit (D184). Each CHECK names the failure it
 * catches: a default count lowered for the desktop by a constant of one card (the 16 GiB card holds 4 DC-3Q, the 8 GiB card 2);
 * mixed sizes refused beside the desktop, or accepted past the placeable region.
 */
static void check_desktop_card(const char *label, unsigned int device, const char *placements, unsigned int inst)
{
	char t[8192], why[400], err[256];
	struct gs_config c;
	struct gs_card card;

	cp_table(t, sizeof(t), placements);
	cp_card(&card, device, t);
	card.boot_vga = 1;
	CHECK(config_ok(&c, "bdfs=0000:03:00.0\ndisplay=boot-gpu\nhost_desktop=on\n", err), "config: %s", err);
	CHECK(gs_card_vfs(&c, &card, why, sizeof(why)) == (inst < 4 ? inst : 4) && !contains(why, "desktop"),
	      "%s, boot display, desktop on: the default is what the type holds (%u), no desktop clause: why '%s'", label, inst, why);
	CHECK(config_ok(&c, "bdfs=0000:03:00.0\ndisplay=boot-gpu\nhost_desktop=on\nvfs.0000:03:00.0=4\n", err) && gs_card_vfs(&c, &card, why, sizeof(why)) == inst &&
	      !contains(why, "desktop"), "%s: a count asked for goes to the type's %u, not lower: why '%s'", label, inst, why);
	card.boot_vga = 0;
	CHECK(config_ok(&c, "bdfs=0000:03:00.0\n", err) && gs_card_vfs(&c, &card, why, sizeof(why)) == (inst < 4 ? inst : 4),
	      "%s: not the boot display", label);
}

static void test_host_desktop_share(void)
{
	char t[8192], why[768], err[256];
	struct gs_config c;
	struct gs_card card;

	/* Blackwell: a 16 GiB card holds 4 DC-3Q, an 8 GiB card 2. */
	check_desktop_card("Blackwell 16 GiB", 0x2d04, "0 3 7 10", 4);
	check_desktop_card("Blackwell 8 GiB", 0x2d04, "0 3", 2);
	/* Ada: the 12 GiB AD104 and the 16 GiB AD106 board. */
	for (unsigned int i = 0; i < 2; i++) {
		unsigned int dev = i ? 0x2805 : 0x2783;

		cp_card(&card, dev, NULL);
		card.has_sriov = 0;
		card.boot_vga = 1;
		CHECK(config_ok(&c, "bdfs=0000:03:00.0\ndisplay=boot-gpu\nhost_desktop=on\n", err) && gs_card_vfs(&c, &card, why, sizeof(why)) == 4 && !why[0],
		      "Ada board %04x, boot display, desktop on: 4 VFs: why '%s'", dev, why);
	}
	/*
	 * Mixed sizes and host use (D184 refuted): in mixed-size mode NVIDIA reserves each VM's GPU channels from channel 0, where the
	 * host's own clients sit, so a card with host use (the host display on it, or host_cuda=on) refuses a list of different
	 * types, on both card sizes, naming the card, the channel range and both ways out. One type on such a card, or different
	 * types on a card without host use, are accepted. Detects the refusal gone, a refusal of one type, a card without host use
	 * refused, or host CUDA left out of host use.
	 */
	for (unsigned int size = 0; size < 2; size++) {
		cp_table(t, sizeof(t), size ? "0 3" : "0 3 7 10");
		cp_card(&card, 0x2d04, t);
		card.boot_vga = 1;
		CHECK(config_ok(&c, "bdfs=0000:03:00.0\ndisplay=boot-gpu\nhost_desktop=on\nvf_types.0000:03:00.0=1518,1519\n", err) &&
		      gs_card_mixed(&c, &card, why, sizeof(why)) == -1 && contains(why, "vf_types.0000:03:00.0 mixes sizes on a card the host uses (host display)") &&
		      contains(why, "reserve GPU channels in a fixed range that the host's own programs (the desktop, CUDA) also use") &&
		      contains(why, "setup --vf-types 0000:03:00.0=none removes vf_types.0000:03:00.0") && contains(why, "type.0000:03:00.0=ID") &&
		      contains(why, "(display=off)"),
		      "mixed sizes on the Blackwell display card are refused (card %u): '%s'", size, why);
		CHECK(config_ok(&c, "bdfs=0000:03:00.0\ndisplay=boot-gpu\nhost_desktop=on\nvf_types.0000:03:00.0=1519,1519\n", err) &&
		      gs_card_mixed(&c, &card, why, sizeof(why)) == 1 && !why[0], "one type on the display card is accepted (card %u): '%s'", size, why);
		CHECK(config_ok(&c, "bdfs=0000:03:00.0\ndisplay=boot-gpu\nhost_desktop=on\ntype.0000:03:00.0=1519\n", err) &&
		      gs_card_mixed(&c, &card, why, sizeof(why)) == 0 && !why[0], "a type key on the display card is not refused (card %u): '%s'", size, why);
		CHECK(config_ok(&c, "bdfs=0000:03:00.0\ndisplay=boot-gpu\nhost_desktop=on\nvf_types.0000:03:00.0=1525,1525\n", err) &&
		      gs_card_mixed(&c, &card, why, sizeof(why)) == -1 && contains(why, "add up to 16384 MiB") && !contains(why, "channels"),
		      "one type that does not fit is refused for its sizes (card %u): '%s'", size, why);
		CHECK(config_ok(&c, "bdfs=0000:03:00.0\nvf_types.0000:03:00.0=1518,1519\n", err) && gs_card_mixed(&c, &card, why, sizeof(why)) == 1,
		      "the default display=off: no host use, mixed sizes accepted on the boot card (card %u): '%s'", size, why);
		card.boot_vga = 0;
		CHECK(config_ok(&c, "bdfs=0000:03:00.0\nvf_types.0000:03:00.0=1518,1519\n", err) && gs_card_mixed(&c, &card, why, sizeof(why)) == 1,
		      "a card without host use takes mixed sizes (card %u): '%s'", size, why);
		CHECK(config_ok(&c, "bdfs=0000:03:00.0\nhost_cuda=on\nvf_types.0000:03:00.0=1518,1519\n", err) &&
		      gs_card_mixed(&c, &card, why, sizeof(why)) == -1 && contains(why, "(host_cuda=on)") &&
		      contains(why, "(host_cuda=off, which turns host CUDA off on every GPU)"),
		      "host_cuda=on: mixed sizes refused on a card that shows no display (card %u): '%s'", size, why);
		CHECK(config_ok(&c, "bdfs=0000:03:00.0\nhost_cuda=on\nvf_types.0000:03:00.0=1519,1519\n", err) && gs_card_mixed(&c, &card, why, sizeof(why)) == 1,
		      "host_cuda=on: one type accepted (card %u): '%s'", size, why);
	}
}

/* The table text of nvidia-smi into types: a type with no placement list gives no instances, and the Homogeneous list wins over the plain one. */
static void test_percard_table(void)
{
	static const char text[] =
		"GPU 00000000:03:00.0\n"
		"    vGPU Type ID                          : 0x5f5\n        Name                              : NVIDIA RTX Pro 6000 Blackwell DC-8Q\n"
		"        FB Memory                         : 8192 MiB\n        Placement Size                    : 8\n"
		"        Heterogeneous Placement IDs       : 0 8 16\n        Homogeneous Placement IDs         : 0 8\n"
		"    vGPU Type ID                          : 0x5f6\n        Name                              : NVIDIA RTX Pro 6000 Blackwell DC-8A\n"
		"        FB Memory                         : 8192 MiB\n";
	struct gs_vtype t[4];
	unsigned int placeable, n = gs_vtypes_parse(text, t, 4, &placeable);

	CHECK(n == 2 && t[0].id == 0x5f5 && t[0].instances == 2 && t[0].compute && t[0].end_mib == 16384 && t[1].id == 0x5f6 && t[1].instances == 0 && !t[1].compute &&
	      placeable == 16384, "table parse: %u types, DC-8Q %u instances end %u", n, t[0].instances, t[0].end_mib);
}

/*
 * The line status and setup print when the card's memory holds fewer VMs of its type than the count. Each CHECK names the failure
 * it catches: no line on a card that holds the count, a line naming the wrong type or count, a way out that is not a smaller type
 * without CUDA, and a line on a card with no table (nothing is known about its memory then).
 */
static void test_percard_fit_line(void)
{
	char t[8192], line[600], err[256];
	struct gs_config c;
	struct gs_card card;

	cp_table(t, sizeof(t), "0 3 7");
	cp_card(&card, 0x2d04, t);
	CHECK(config_ok(&c, "bdfs=0000:03:00.0\n", err), "config: %s", err);
	CHECK(gs_card_fit_line(&c, &card, line, sizeof(line)) == 0 && !line[0], "the default count is what the card fits, so no line: '%s'", line);
	CHECK(config_ok(&c, "bdfs=0000:03:00.0\nvfs.0000:03:00.0=4\n", err) &&
	      gs_card_fit_line(&c, &card, line, sizeof(line)) == 1 && contains(line, "fewer than the 4 VFs asked for") &&
	      contains(line, "which fits 7"), "a count the user set: '%s'", line);
	CHECK(config_ok(&c, "bdfs=0000:03:00.0\nvfs.0000:03:00.0=3\n", err) && gs_card_fit_line(&c, &card, line, sizeof(line)) == 0 && !line[0],
	      "the card holds the 3 VFs asked for: no line, '%s'", line);
	/* A table with no type below DC-3Q: there is no smaller type to point at. */
	snprintf(t, sizeof(t), "GPU 00000000:03:00.0\n");
	cp_type(t, sizeof(t), 1519, "NVIDIA RTX Pro 6000 Blackwell DC-3Q", 3072, 3, "0 3 7");
	cp_type(t, sizeof(t), 1521, "NVIDIA RTX Pro 6000 Blackwell DC-4Q", 4096, 4, "0 4 9");
	cp_card(&card, 0x2d04, t);
	CHECK(config_ok(&c, "bdfs=0000:03:00.0\nvfs.0000:03:00.0=4\n", err) && gs_card_fit_line(&c, &card, line, sizeof(line)) == 1 &&
	      contains(line, "This card has no smaller type that fits more VMs") && !contains(line, "set type."), "no smaller type without CUDA: '%s'", line);
	/* A card that places 32 DC-3Q holds the default count; a card with no table says nothing. */
	cp_table(t, sizeof(t), "0 3 6 9 12 15 18 21 24 27 30 33 36 39 42 45 48 51 54 57 60 63 66 69 72 75 78 81 84 87 90 93");
	cp_card(&card, 0x2d04, t);
	CHECK(gs_card_fit_line(&c, &card, line, sizeof(line)) == 0 && !line[0], "a large card: no line, '%s'", line);
	card.ntypes = 0;
	CHECK(gs_card_fit_line(&c, &card, line, sizeof(line)) == 0 && !line[0], "no table: no line, '%s'", line);
}

/*
 * The default VF count of a Blackwell card is 4, as on every generation: never lowered to what the type holds. The
 * card's memory then decides how many take the type, and the capacity rule refuses the count up front once the kept table is known.
 * Failures each CHECK catches: a default lowered from the kept table (the removed Blackwell-only rule); a typed count above what the
 * table holds; a kept table used for another driver or card; a count a loaded module presents changed by a second activation.
 */
static const char *dc_text;
static int dc_capture(const char *const argv[], char *out, size_t len)
{
	(void)argv;
	gs_copy(out, len, dc_text);
	return 0;
}

/* The table of a card with place_gib GiB of placeable memory: each type holds floor(place / its size) placements. Fixture data, one possible layout of the table. */
static void dc_table(char *t, size_t len, unsigned int place_gib)
{
	static const struct { unsigned int id, gib; const char *name; } ty[] = {
		{ 1518, 2, "DC-2B" }, { 1519, 3, "DC-3Q" }, { 1521, 4, "DC-4Q" }, { 1523, 6, "DC-6Q" }, { 1525, 8, "DC-8Q" } };

	snprintf(t, len, "GPU 00000000:03:00.0\n");
	for (unsigned int i = 0; i < sizeof(ty) / sizeof(ty[0]); i++) {
		char ids[256] = "", name[64];
		unsigned int n = place_gib / ty[i].gib;

		for (unsigned int k = 0; k < n; k++)
			snprintf(ids + strlen(ids), sizeof(ids) - strlen(ids), "%s%u", k ? " " : "", k * ty[i].gib);
		if (!n)
			continue;
		snprintf(name, sizeof(name), "NVIDIA RTX Pro 6000 Blackwell %s", ty[i].name);
		cp_type(t, len, ty[i].id, name, ty[i].gib * 1024, ty[i].gib, ids);
	}
}

/* What activation does with the table: reads it live, and keeps it. */
static void dc_activation_reads(const char *table)
{
	struct gs_host h;
	struct gs_card c;
	struct gs_addr pf;
	char run[GS_PATH_MAX];

	gs_pathf(run, sizeof(run), "%s/run", wka_root);
	gs_mkdir_p(run, 0755);
	memset(&h, 0, sizeof(h));
	h.sys = wka_root;
	h.run_dir = run;
	h.build = &wka_src;
	h.capture = dc_capture;
	dc_text = table;
	gs_addr_parse("0000:03:00.0", &pf);
	gs_card_inspect(wka_root, &pf, &c);
	CHECK(gs_card_types_read(&h, &c) > 0, "activation reads the table");
}

/* The kept table of this card and driver, read as a boot reads it before activation (no run record). */
static unsigned int dc_kept(struct gs_card *c)
{
	struct gs_host h;
	struct gs_addr pf;

	memset(&h, 0, sizeof(h));
	h.sys = wka_root;
	h.run_dir = "/nonexistent";
	h.build = &wka_src;
	gs_addr_parse("0000:03:00.0", &pf);
	gs_card_inspect(wka_root, &pf, c);
	return gs_card_types_load(&h, c);
}

static void test_percard_default_count(void)
{
	static const unsigned int vram[] = { 8, 12, 16, 20, 24, 32, 48, 64, 96 };
	static const char cfg0[] = "bdfs=0000:03:00.0\n";
	char t[8192], *rec, why[300];
	struct gs_bw_raise r;
	unsigned int vfs, n, expect, place;
	int needed;

	for (unsigned int i = 0; i < sizeof(vram) / sizeof(vram[0]); i++) {
		struct gs_config cfg;
		struct gs_card c;
		char name[32];

		place = vram[i] - 2; /* fixture: the placeable region is the memory less a fixed reserve; the code reads the table, not this rule */
		expect = place / 3 < 4 ? place / 3 : 4;
		snprintf(name, sizeof(name), "dc-count-%u", vram[i]);
		bwr_host(name, cfg0, 1, 2, 16416, 40000);
		rec = slurp(wka_src.record);
		writef(wka_src.record, "%sdriver_version=580.159.03\n", rec);
		free(rec);
		dc_table(t, sizeof(t), place);
		dc_activation_reads(t);
		/* The next boot: the kept table is known, so the default count is what DC-3Q fits, at most 4, and every VF it makes gets the type. */
		n = bwr_plan(cfg0, &needed, &vfs);
		CHECK(n == 1 && vfs == expect, "%u GiB: the default count is the %u the type fits (%u, %u)", vram[i], expect, n, vfs);
		bwr_eval(cfg0, &r);
		CHECK(r.state == GS_BW_RAISE && r.count == expect && r.want == expect, "%u GiB: presented %u (state %d, count %u)", vram[i], expect,
		      (int)r.state, r.count);
		config_of(&cfg, cfg0);
		CHECK(dc_kept(&c) > 0 && gs_card_vfs(&cfg, &c, why, sizeof(why)) == expect && gs_card_wanted_vfs(&cfg, &c) == expect && !why[0] &&
		      !gs_card_fit_line(&cfg, &c, why, sizeof(why)), "%u GiB: all %u VFs take DC-3Q, no untyped VF and no fit line (%s)", vram[i], expect, why);
		CHECK(!gs_card_type_refusal(&cfg, &c, why, sizeof(why)), "%u GiB: the default count is never refused: '%s'", vram[i], why);
		config_of(&cfg, "bdfs=0000:03:00.0\nvfs=4\n");
		CHECK(gs_card_type_refusal(&cfg, &c, why, sizeof(why)) == (expect < 4) && (expect == 4 || contains(why, "set vfs.0000:03:00.0=")),
		      "%u GiB: vfs=4 chosen is refused up front exactly when the type holds fewer: '%s'", vram[i], why);
		/* A module loaded with a count keeps it for the rest of the boot. */
		bwr_loaded(1, 3, "0000:03:00.0\n");
		bwr_eval(cfg0, &r);
		CHECK(r.state == GS_BW_RAISE && r.count == 3 && r.want == 3, "%u GiB, loaded 3: a second activation asks for 3 (%u)", vram[i], r.count);
		sim_remove("module/geforce_sriov");
	}

	/* The kept table is for the card and driver it was read for. */
	{
		struct gs_card c;

		bwr_host("dc-count-key", cfg0, 1, 2, 16416, 40000);
		rec = slurp(wka_src.record);
		writef(wka_src.record, "%sdriver_version=580.159.03\n", rec);
		dc_table(t, sizeof(t), 8);
		dc_activation_reads(t);
		CHECK(dc_kept(&c) > 0, "the kept table of this card and driver is read");
		writef(wka_src.record, "%sdriver_version=580.159.99\n", rec);
		CHECK(dc_kept(&c) == 0, "another driver version: the kept table is not used");
		writef(wka_src.record, "%sdriver_version=580.159.03\n", rec);
		sim_writef("bus/pci/devices/0000:03:00.0/subsystem_device", "0x1234\n");
		CHECK(dc_kept(&c) == 0, "another card in the slot (subsystem ID): the kept table is not used");
		free(rec);
	}
}

/*
 * Activation with a type table: a card that places fewer instances of its type than it has VFs types the VFs it can hold and
 * leaves the others without one, says so, and check and status agree with it. A second activation of the same boot reads a
 * partial list (a VF is typed, so only the free placements are listed): it must neither shrink the cap nor rewrite the record.
 */
static int cp_status_host(void)
{
	return gs_cmd_status(&unsel_status_opts);
}

static void test_percard_activate(void)
{
	char *out, *log, tbl[8192], cfg[GS_PATH_MAX];
	int rc;

	wka_host("cp-bw-cap", gpu_bw_03, "bdfs=0000:03:00.0\n");
	{
		char *rec = slurp(wka_src.record);

		writef(wka_src.record, "%sdriver_version=580.159.01\n", rec);
		free(rec);
	}
	set_vf_bars(wka_root, &topo_default, "0000:03:00.0", 1);
	sim_remove("module/geforce_sriov");
	sim_remove("kernel/livepatch/geforce_sriov");
	sim_remove("module/nvidia");
	sim_writef("bus/pci/devices/0000:03:00.0/sriov_totalvfs", "4\n");
	sim_writef("bus/pci/devices/0000:03:00.0/sriov_numvfs", "0\n");
	cp_table(tbl, sizeof(tbl), "0 3");
	sim_writef("sim.types", tbl);
	rc = run_host(activate_host, &out);
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_OK && contains(out, "0000:03:00.0: 2 of 4 VFs can get a vGPU type: vGPU type 1519 has room for 2 instances on this card's frame buffer") &&
	      contains(out, "The other VFs stay without one. To change the VF count, run: sudo geforce-sriov setup"), "the cap is said: rc=%d %s", rc, out);
	CHECK(contains(log, "W bus/pci/devices/0000:03:00.4/nvidia/current_vgpu_type 1519") && contains(log, "W bus/pci/devices/0000:03:00.5/nvidia/current_vgpu_type 1519") &&
	      !contains(log, "0000:03:00.6/nvidia/current_vgpu_type 1519") && !contains(log, "0000:03:00.7/nvidia/current_vgpu_type 1519"),
	      "two VFs get the type, two stay without: %s", log);
	CHECK(!contains(log, "-shm"), "equal-size mode: no mixed-size command");
	free(log);
	free(out);
	CHECK(sim_exists("run/" GS_TYPEPLAN_NAME), "the type table of this boot is kept");

	/* check reads the record, not nvidia-smi, and expects the two typed VFs only. */
	memset(&check_opts, 0, sizeof(check_opts));
	check_cfg = act_cfg;
	check_opts.build = &wka_src;
	rc = run_host(check_host, &out);
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_OK && contains(out, "OK 0000:03:00.4 (VF of 0000:03:00.0): vGPU type 1519\n") &&
	      contains(out, "INFO 0000:03:00.6 (VF of 0000:03:00.0): no vGPU type: vGPU type 1519 has room for 2 instances") &&
	      contains(out, "INFO 0000:03:00.7"), "check: rc=%d %s", rc, out);
	free(log);
	free(out);

	/* status names the VFs without a type and no config key: the default count is 4 lowered to what the card fits, not the user's to fix. */
	gs_pathf(cfg, sizeof(cfg), "%s/config", wka_root);
	writef(cfg, "bdfs=0000:03:00.0\n");
	memset(&unsel_status_opts, 0, sizeof(unsel_status_opts));
	unsel_status_opts.sysroot = wka_root;
	unsel_status_opts.config_path = cfg;
	unsel_status_opts.run_dir = sim.run;
	unsel_status_opts.build = &wka_src;
	rc = run_host(cp_status_host, &out);
	CHECK(contains(out, "  VF 0000:03:00.6 is not used: it has no vGPU type: vGPU type 1519 has room for 2 instances") &&
	      contains(out, "  VFs: 4 of 4 ready") && !contains(out, "vfs.0000:03:00.0="), "status: rc=%d %s", rc, out);
	free(out);

	/* The second activation of the boot: the live list now has only the free placements, and the record stays. */
	cp_table(tbl, sizeof(tbl), "3");
	sim_writef("sim.types", tbl);
	rc = run_host(activate_host, &out);
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_OK && !contains(out, "get a vGPU type") && contains(out, "Every selected VF is already configured, so there is nothing to do."),
	      "a second activation changes nothing: rc=%d %s", rc, out);
	CHECK(!contains(log, "0000:03:00.6/nvidia/current_vgpu_type 1519"), "no write to the unused VFs: %s", log);
	free(log);
	free(out);
}

/*
 * The card's table holds 4 of the type, and the driver stops offering it after 2 VFs (a build for fewer VFs answers EIO on the
 * list, BW-VF3-DIAG): activation says the driver limits the VFs, and keeps no count inferred from it (no held line).
 */
static void test_percard_activate_driver_limit(void)
{
	char *out, *rec, tbl[8192];
	int rc;

	wka_host("cp-bw-driver", gpu_bw_03, "bdfs=0000:03:00.0\n");
	set_vf_bars(wka_root, &topo_default, "0000:03:00.0", 1);
	sim_remove("module/geforce_sriov");
	sim_remove("kernel/livepatch/geforce_sriov");
	sim_remove("module/nvidia");
	sim_writef("bus/pci/devices/0000:03:00.0/sriov_totalvfs", "4\n");
	sim_writef("bus/pci/devices/0000:03:00.0/sriov_numvfs", "0\n");
	cp_table(tbl, sizeof(tbl), "0 3 7 10");
	sim_writef("sim.types", tbl);
	sim_writef("sim.instances", "2\n");
	sim_writef("sim.types_eio", "1\n");
	rc = run_host(activate_host, &out);
	rec = sim_text("run/" GS_TYPEPLAN_NAME);
	/* The VFs the driver did not type are not ready, and not by design: activation's closing check fails, so the run does not look done (lesson 4). */
	CHECK(rc == GS_EXIT_FAIL && contains(out, "does not offer type 1519, which the card's type table holds 4 of, so 2 of 4 VFs get a vGPU type") &&
	      !contains(out, "type 1519 holds 2 VFs") && rec && !contains(rec, " held "),
	      "a driver limit is named as one, not kept as the type's count: rc=%d %s %s", rc, out, rec ? rec : "");
	free(rec);
	free(out);
}

/*
 * retype VF: the VM is stopped, the VF's type goes to 0 and back to its type while the manager runs. Failures each CHECK catches:
 * a type written without the 0 first, a repair under a running VM, a repair of a VF the card gives no type, a repair with the
 * manager stopped, an address that is not a VF of a selected card, and any write made by a refusal.
 */
static const char *repair_vf_arg;
static int repair_host(void)
{
	struct gs_host h = sim_host();

	return gs_repair_vf(&h, &act_cfg, repair_vf_arg);
}

static void test_repair_vf(void)
{
	char *out, *log, tbl[8192];
	int rc;

	wka_host("repair-bw", gpu_bw_03, "bdfs=0000:03:00.0\n");
	set_vf_bars(wka_root, &topo_default, "0000:03:00.0", 1);
	sim_remove("module/geforce_sriov");
	sim_remove("kernel/livepatch/geforce_sriov");
	sim_remove("module/nvidia");
	sim_writef("bus/pci/devices/0000:03:00.0/sriov_totalvfs", "4\n");
	sim_writef("bus/pci/devices/0000:03:00.0/sriov_numvfs", "0\n");
	cp_table(tbl, sizeof(tbl), "0 3");
	sim_writef("sim.types", tbl);
	rc = run_host(activate_host, &out);
	CHECK(rc == GS_EXIT_OK && contains(out, "2 of 4 VFs can get a vGPU type"), "the host is activated first: rc=%d %s", rc, out);
	free(out);

	/* A typed VF, no VM: 0, then its type, read back; the log shows the order and nothing else is written to another VF. */
	sim_remove("sim.log");
	sim.mgr_active = 1; /* nvidia-vgpu-mgr is running (the activation above ran in a process of its own) */
	repair_vf_arg = "0000:03:00.4";
	rc = run_host(repair_host, &out);
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_OK && contains(out, "0000:03:00.4: echo 0 > nvidia/current_vgpu_type (it had type 1519)") &&
	      contains(out, "0000:03:00.4: vGPU type 1519 was set to 0 and then to 1519 again, and read back. Start the VM again. If the VM still fails") &&
	      !contains(out, "tested on Blackwell") &&
	      !contains(out, "power the machine"),
	      "repair of a typed VF: rc=%d %s", rc, out);
	CHECK(pos_of(log, "W bus/pci/devices/0000:03:00.4/nvidia/current_vgpu_type 0") > 0 &&
	      pos_of(log, "W bus/pci/devices/0000:03:00.4/nvidia/current_vgpu_type 1519") > pos_of(log, "W bus/pci/devices/0000:03:00.4/nvidia/current_vgpu_type 0") &&
	      !contains(log, "0000:03:00.5/nvidia/current_vgpu_type") && pos_of(log, "R systemctl is-active --quiet nvidia-vgpu-mgr.service") >= 0,
	      "the type goes to 0 and then back, on that VF only, with the manager checked: %s", log);
	free(out);
	free(log);
	{
		char cur[32];

		CHECK(gs_read_dev_attr(wka_root, "0000:03:00.4", "nvidia/current_vgpu_type", cur, sizeof(cur)) == 0 && strcmp(cur, "1519") == 0, "the type reads 1519 after the repair: %s", cur);
	}

	/* A VF that already reads 0 gets its type, no needless 0 first. */
	sim_writef("bus/pci/devices/0000:03:00.4/nvidia/current_vgpu_type", "0\n");
	sim_remove("sim.log");
	rc = run_host(repair_host, &out);
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_OK && !contains(out, "echo 0 >") && count_of(log, "0000:03:00.4/nvidia/current_vgpu_type 1519") == 1, "type 0: set once: rc=%d %s %s", rc, out, log ? log : "");
	free(out);
	free(log);

	/* A VF the card gives no type (2 of 4 here): refused, nothing written. */
	sim_remove("sim.log");
	repair_vf_arg = "0000:03:00.6";
	rc = run_host(repair_host, &out);
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_REFUSED && contains(out, "0000:03:00.6 has no vGPU type: ") && (!log || !contains(log, "W ")), "no type by design: rc=%d %s %s", rc, out, log ? log : "");
	free(out);
	free(log);

	/* The manager stopped: refused. */
	sim_remove("sim.log");
	repair_vf_arg = "0000:03:00.4";
	sim.run_fail = "is-active --quiet nvidia-vgpu-mgr";
	rc = run_host(repair_host, &out);
	sim.run_fail = NULL;
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_REFUSED && contains(out, "nvidia-vgpu-mgr is not running") && (!log || !contains(log, "W ")), "manager stopped: rc=%d %s", rc, out);
	free(out);
	free(log);

	/* An address that is not a VF, and a VF of a card that is not selected: refused. */
	repair_vf_arg = "0000:03:00.0";
	rc = run_host(repair_host, &out);
	CHECK(rc == GS_EXIT_REFUSED && contains(out, "0000:03:00.0 is not a VF of a GPU on this host"), "the PF itself: rc=%d %s", rc, out);
	free(out);
	repair_vf_arg = "not-an-address";
	rc = run_host(repair_host, &out);
	CHECK(rc == GS_EXIT_USAGE && contains(out, "is not a PCI address"), "no address: rc=%d %s", rc, out);
	free(out);

	/* A running VM that holds the VF: refused with its name, nothing written. */
	sim_writef("etc/pve/qemu-server/100.conf", "hostpci0: 0000:03:00.4,mdev=nvidia-1519,pcie=1\n");
	sim_writef("var/run/qemu-server/100.pid", "4242\n");
	{
		static const char cmd[] = "/usr/bin/kvm\0-id\0" "100\0-device\0vfio-pci,host=0000:03:00.4,id=hostpci0\0";
		char p[GS_PATH_MAX];

		gs_pathf(p, sizeof(p), "%s/proc/4242/cmdline", sim.root);
		write_bin(p, cmd, sizeof(cmd));
	}
	sim_remove("sim.log");
	repair_vf_arg = "0000:03:00.4";
	rc = run_host(repair_host, &out);
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_REFUSED && contains(out, "VM 100") && contains(out, "holds 0000:03:00.4. Stop it") && (!log || !contains(log, "W ")),
	      "a running VM holds it: rc=%d %s", rc, out);
	free(out);
	free(log);

	/* An activation marker or guard (a run in progress, or one that did not finish): refused first, nothing written. */
	sim_remove("var/run/qemu-server/100.pid");
	for (int i = 0; i < 2; i++) {
		const char *marker = i ? "state/" GS_ATTEMPT_NAME : "run/" GS_ACTIVATING_NAME;

		sim_writef(marker, "0000:03:00.0\n");
		sim_remove("sim.log");
		rc = run_host(repair_host, &out);
		log = sim_text("sim.log");
		CHECK(rc == GS_EXIT_REFUSED && contains(out, "refused, nothing changed: ") && contains(out, i ? "activation lock" : "an activation is running") &&
		      (!log || !contains(log, "W ")), "%s set: rc=%d %s", marker, rc, out);
		free(out);
		free(log);
		sim_remove(marker);
	}
}

/*
 * retype with no VF, the frame-rate cap keeper (D165): Proxmox writes type 0 to the VF of every VM it stops, and a type write clears the
 * cap, so on a card with a cap of its own the keeper types the VF again with the type the VM's mdev= names and writes the cap. Failures
 * each CHECK catches: anything written on a card without a cap (NVIDIA's default), a stopped VM's VF left at type 0 or without the cap,
 * a VF that a running VM holds or that Proxmox has reserved for a starting VM written to, a VF that is typed already rewritten, a VF no
 * Proxmox VM names typed, and a write with the manager stopped or an activation running.
 */
static int retype_host(void)
{
	struct gs_host h = sim_host();

	return gs_retype(&h, &act_cfg);
}

static void retype_types(const char *a, const char *b, const char *c, const char *d)
{
	const char *t[4] = { a, b, c, d };

	for (unsigned int i = 0; i < 4; i++) {
		char rel[128], v[16];

		snprintf(rel, sizeof(rel), "bus/pci/devices/0000:03:00.%u/nvidia/current_vgpu_type", i + 4);
		snprintf(v, sizeof(v), "%s\n", t[i]);
		sim_writef(rel, v);
	}
}

static void test_retype(void)
{
	char *out, *log, tbl[8192], cur[32];
	int rc;

	wka_host("retype-bw", gpu_bw_03, "bdfs=0000:03:00.0\nframe_rate_cap.0000:03:00.0=off\n");
	set_vf_bars(wka_root, &topo_default, "0000:03:00.0", 1);
	sim_remove("module/geforce_sriov");
	sim_remove("kernel/livepatch/geforce_sriov");
	sim_remove("module/nvidia");
	sim_writef("bus/pci/devices/0000:03:00.0/sriov_totalvfs", "4\n");
	sim_writef("bus/pci/devices/0000:03:00.0/sriov_numvfs", "0\n");
	sim_writef("sim.creatable_extra", "1521 : NVIDIA RTX Pro 6000 Blackwell DC-4Q\n");
	cp_table(tbl, sizeof(tbl), "0 3 7 10");
	sim_writef("sim.types", tbl);
	rc = run_host(activate_host, &out);
	CHECK(rc == GS_EXIT_OK, "the host is activated first: rc=%d %s", rc, out);
	free(out);
	sim.mgr_active = 1;
	sim_remove(LAB_VM);
	for (unsigned int i = 0; i < 4; i++) {
		char rel[96], text[96];

		snprintf(rel, sizeof(rel), "etc/pve/qemu-server/10%u.conf", i + 1);
		snprintf(text, sizeof(text), "machine: q35\nhostpci0: 0000:03:00.%u,mdev=nvidia-1519,pcie=1\n", i + 4);
		sim_writef(rel, text);
	}

	/* No cap of the config: NVIDIA's default, the keeper writes nothing and says nothing. */
	config_of(&act_cfg, "bdfs=0000:03:00.0\n");
	retype_types("0", "0", "0", "0");
	sim_remove("sim.log");
	rc = run_host(retype_host, &out);
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_OK && out[0] == '\0' && (!log || !contains(log, "W ")), "no cap: nothing written, nothing said: rc=%d %s", rc, out);
	free(out);
	free(log);
	config_of(&act_cfg, "bdfs=0000:03:00.0\nframe_rate_cap.0000:03:00.0=off\n");

	/* Every VM stopped (Proxmox cleared all four): each VF gets its VM's type and the cap, in one run, with nothing else written. */
	sim_remove("sim.log");
	rc = run_host(retype_host, &out);
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_OK && contains(out, "0000:03:00.4: type 0, and VM 101 names it with mdev=nvidia-1519; setting the type and the frame-rate cap") &&
	      contains(out, "0000:03:00.7: type 0, and VM 104 names it with mdev=nvidia-1519; setting the type and the frame-rate cap"), "all four retyped: rc=%d %s", rc, out);
	CHECK(contains(log, "W bus/pci/devices/0000:03:00.4/nvidia/current_vgpu_type 1519") && contains(log, "W bus/pci/devices/0000:03:00.5/nvidia/current_vgpu_type 1519") &&
	      contains(log, "W bus/pci/devices/0000:03:00.6/nvidia/current_vgpu_type 1519") && contains(log, "W bus/pci/devices/0000:03:00.7/nvidia/current_vgpu_type 1519") &&
	      contains(log, "0000:03:00.4/nvidia/vgpu_params") && !contains(log, "current_vgpu_type 0"),
	      "each VF gets the type and the cap, no 0 is written: %s", log);
	free(out);
	free(log);

	/* Nothing to do: typed VFs are not written again, and the run prints nothing. */
	sim_remove("sim.log");
	rc = run_host(retype_host, &out);
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_OK && out[0] == '\0' && (!log || !contains(log, "W ")), "all typed: nothing written, nothing said: rc=%d %s %s", rc, out, log ? log : "");
	free(out);
	free(log);

	/*
	 * .4: stopped VM (type 0, no process). .5: Proxmox has reserved it for a VM that is starting. .6: a running VM holds it (type 0
	 * here is the fault `status` reports; a write would still fail the VM's own). .7: typed already.
	 */
	retype_types("0", "0", "0", "1519");
	sim_writef("var/run/qemu-server/pci-id-reservations", "0000:03:00.5 101 time:1767225600\n");
	sim_writef("etc/pve/qemu-server/103.conf", "hostpci0: 0000:03:00.6,mdev=nvidia-1519,pcie=1\n");
	sim_writef("var/run/qemu-server/103.pid", "4243\n");
	{
		static const char cmd[] = "/usr/bin/kvm\0-id\0" "103\0-device\0vfio-pci,host=0000:03:00.6,id=hostpci0\0";
		char p[GS_PATH_MAX];

		gs_pathf(p, sizeof(p), "%s/proc/4243/cmdline", sim.root);
		write_bin(p, cmd, sizeof(cmd));
	}
	sim_remove("sim.log");
	rc = run_host(retype_host, &out);
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_OK && contains(out, "0000:03:00.4: type 0") && !contains(out, "0000:03:00.5") && !contains(out, "0000:03:00.6") && !contains(out, "0000:03:00.7"),
	      "only the stopped VM's VF is retyped: rc=%d %s", rc, out);
	CHECK(contains(log, "W bus/pci/devices/0000:03:00.4/nvidia/current_vgpu_type 1519") && !contains(log, "0000:03:00.5/nvidia/current_vgpu_type") &&
	      !contains(log, "0000:03:00.6/nvidia/current_vgpu_type") && !contains(log, "0000:03:00.7/nvidia/current_vgpu_type"),
	      "the reserved VF, the running VM's VF and the typed VF are not written: %s", log);
	free(out);
	free(log);
	CHECK(gs_read_dev_attr(wka_root, "0000:03:00.7", "nvidia/current_vgpu_type", cur, sizeof(cur)) == 0 && strcmp(cur, "1519") == 0,
	      "a typed VF keeps its type: %s", cur);

	/* Both VMs end: the reservation goes and the process is gone; the next run gives .5 and .6 the card's type. */
	sim_remove("var/run/qemu-server/pci-id-reservations");
	sim_remove("var/run/qemu-server/103.pid");
	sim_remove("sim.log");
	rc = run_host(retype_host, &out);
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_OK && contains(log, "W bus/pci/devices/0000:03:00.5/nvidia/current_vgpu_type 1519") &&
	      contains(log, "W bus/pci/devices/0000:03:00.6/nvidia/current_vgpu_type 1519") && !contains(log, "0000:03:00.7/nvidia/current_vgpu_type"),
	      "after the VMs end their VFs get the card's type: rc=%d %s %s", rc, out, log ? log : "");
	free(out);
	free(log);

	/* The manager stopped, or an activation running: nothing is written and the run succeeds (the next trigger or activation does it). */
	retype_types("0", "1519", "1519", "1519");
	sim_remove("sim.log");
	sim.run_fail = "is-active --quiet nvidia-vgpu-mgr";
	rc = run_host(retype_host, &out);
	sim.run_fail = NULL;
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_OK && (!log || !contains(log, "W ")), "manager stopped: nothing written: rc=%d %s", rc, out);
	free(out);
	free(log);
	sim_writef("run/" GS_ACTIVATING_NAME, "0000:03:00.0\n");
	sim_remove("sim.log");
	rc = run_host(retype_host, &out);
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_OK && (!log || !contains(log, "W ")), "activation running: nothing written: rc=%d %s", rc, out);
	free(out);
	free(log);
	sim_remove("run/" GS_ACTIVATING_NAME);

	/* A VF no Proxmox VM names stays at type 0 (NVIDIA's default), whatever else names it. Detects the keeper typing every free VF. */
	sim_remove("etc/pve/qemu-server/102.conf");
	sim_remove("etc/pve/qemu-server/103.conf");
	sim_remove("etc/pve/qemu-server/104.conf");
	vm_names("105", "0000:03:00", 5, 5);
	retype_types("0", "0", "0", "0");
	sim_remove("sim.log");
	rc = run_host(retype_host, &out);
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_OK && contains(out, "0000:03:00.4: type 0, and VM 101 names it with mdev=nvidia-1519") && contains(log, "0000:03:00.4/nvidia/current_vgpu_type 1519") &&
	      !contains(log, "0000:03:00.5/nvidia/current_vgpu_type") && !contains(log, "0000:03:00.6/nvidia/current_vgpu_type") &&
	      !contains(log, "0000:03:00.7/nvidia/current_vgpu_type"),
	      "only the VF a Proxmox VM names with mdev= is retyped: rc=%d %s %s", rc, out, log ? log : "");
	free(out);
	free(log);

	/*
	 * Equal sizes, and another VF carries a type of another size set by hand (seen on pve: retype of 1525 next to a DC-12Q VF): the card
	 * does not offer the type now. Said once, naming that VF, nothing written, and the run succeeds, so the unit does not fail and
	 * trigger again. Detects a retype that fails the unit in a loop on "this GPU does not offer vGPU type N now".
	 */
	config_of(&act_cfg, "bdfs=0000:03:00.0\ntype.0000:03:00.0=1519\nframe_rate_cap.0000:03:00.0=off\n");
	retype_types("0", "1521", "0", "0");
	sim_remove("sim.log");
	rc = run_host(retype_host, &out);
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_OK && count_of(out, "geforce-sriov: retype: ") == 1 &&
	      contains(out, "0000:03:00.4: not set to vGPU type 1519 for VM 101. 0000:03:00.5 has vGPU type 1521, and this GPU runs one vGPU size at a time") &&
	      (!log || !contains(log, "W ")),
	      "a type the card's mode cannot hold: one line naming the other VF, nothing written, exit 0: rc=%d %s %s", rc, out, log ? log : "");
	free(out);
	free(log);

	/*
	 * Finding d: the keeper turned off (the cap back to NVIDIA's default) on a Proxmox host. The types it left on the free VFs go back
	 * to 0 at activation, as NVIDIA's default leaves them; the VF a running VM holds keeps its type, and the scheduler change waits for
	 * it, said. Once that VM stops, the next activation clears its VF too and the scheduler change applies now. Detects VFs left typed
	 * after the keeper is turned off (a scheduler change then says "next boot"), and a running VM's VF written.
	 */
	sim_writef("usr/share/perl5/PVE/QemuServer.pm", "1;\n");
	sim_remove("etc/libvirt/qemu/vm105.xml");
	sched_loaded("");
	sim_writef("sim.sched", "2");
	config_of(&act_cfg, "bdfs=0000:03:00.0\n");
	retype_types("1519", "1519", "1519", "1519");
	sim_writef("etc/pve/qemu-server/103.conf", "hostpci0: 0000:03:00.6,mdev=nvidia-1519,pcie=1\n");
	sim_writef("var/run/qemu-server/103.pid", "4243\n");
	sim_remove("sim.log");
	rc = run_host(activate_host, &out);
	log = sim_text("sim.log");
	CHECK(contains(log, "W bus/pci/devices/0000:03:00.4/nvidia/current_vgpu_type 0") && contains(log, "W bus/pci/devices/0000:03:00.5/nvidia/current_vgpu_type 0") &&
	      contains(log, "W bus/pci/devices/0000:03:00.7/nvidia/current_vgpu_type 0") && !contains(log, "0000:03:00.6/nvidia/current_vgpu_type") &&
	      !contains(log, "set-scheduler-state") && !contains(out, "now with nvidia-smi") &&
	      contains(out, "0000:03:00.0: scheduler best effort takes effect at the next boot: VF 2 has a vGPU type"),
	      "keeper off: the free VFs go to 0, the running VM's VF keeps its type, the scheduler waits, said: rc=%d %s %s", rc, out, log ? log : "");
	free(out);
	free(log);
	sim_remove("var/run/qemu-server/103.pid");
	sim_remove("sim.log");
	rc = run_host(activate_host, &out);
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_OK && contains(log, "W bus/pci/devices/0000:03:00.6/nvidia/current_vgpu_type 0") &&
	      contains(log, "R nvidia-smi vgpu set-scheduler-state -i 0000:03:00.0 -p 1\n") &&
	      contains(out, "0000:03:00.0: scheduler set to best effort now with nvidia-smi"),
	      "the VM stopped: its VF goes to 0 and the scheduler change applies now: rc=%d %s %s", rc, out, log ? log : "");
	free(out);
	free(log);
	sim_remove("usr/share/perl5/PVE/QemuServer.pm");
	sim_remove("sim.sched");
}

/*
 * The frame-rate cap (src/frl.c): the value grammar, the config key and the flag, the write order in activation (after the
 * VF's type, before power on), nothing written without a cap, a refused write while a VM holds the VF, and the status line.
 */
static void test_percard_frl(void)
{
	struct gs_config c;
	struct gs_frl f;
	struct gs_install_opts o;
	char err[512], text[4096], buf[32], *out, *log, tbl[8192], cfg[GS_PATH_MAX];
	const char *ty, *fr, *pw;
	int rc;

	CHECK(gs_frl_parse("off", &f) == 0 && f.mode == GS_FRL_OFF && gs_frl_parse("default", &f) == 0 && f.mode == GS_FRL_DEFAULT,
	      "frame-rate cap values");
	CHECK(gs_frl_parse("0", &f) && gs_frl_parse("60", &f) && gs_frl_parse("", &f) && gs_frl_parse("fast", &f) && gs_frl_parse("on", &f),
	      "frame-rate cap: a number or another word is refused (D174)");
	gs_frl_parse("off", &f);
	/* NVIDIA's user guide documents frame_rate_limiter=0 for "off". */
	CHECK(gs_frl_param(&f, buf, sizeof(buf)) == 1 && strcmp(buf, "frame_rate_limiter=0") == 0, "off writes frame_rate_limiter=0: %s", buf);
	CHECK(gs_frl_written("frame_rate_limiter=0") && !gs_frl_written("disable_vnc=1") && !gs_frl_written(""), "the cap of ours is recognised");
	gs_frl_parse("default", &f);
	CHECK(gs_frl_param(&f, buf, sizeof(buf)) == 0, "default writes nothing");

	/* config key: parse, render, round trip; errors name the line. */
	CHECK(PC_PARSE("bdfs=0000:03:00.0\nframe_rate_cap.0000:03:00.0=off\n") == 0 && gs_config_frl_for(&c, "0000:03:00.0").mode == GS_FRL_OFF &&
	      gs_config_frl_for(&c, "0000:04:00.0").mode == GS_FRL_UNSET, "frame_rate_cap.<address>=off: %s", err);
	CHECK(gs_config_render(&c, text, sizeof(text)) > 0 && contains(text, "\nframe_rate_cap.0000:03:00.0=off\n") && PC_PARSE(text) == 0 &&
	      gs_config_frl_for(&c, "0000:03:00.0").mode == GS_FRL_OFF, "frame_rate_cap round trip through render: %s", err);
	CHECK(PC_PARSE("bdfs=0000:03:00.0\nframe_rate_cap.0000:03:00.0=90\n") != 0 &&
	      contains(err, "line 2: frame_rate_cap.0000:03:00.0 must be default or off"), "a number is refused: %s", err);
	CHECK(PC_PARSE("bdfs=0000:03:00.0\nframe_rate_cap.0000:03:00.0=off\nframe_rate_cap.0000:03:00.0=default\n") != 0 && contains(err, "duplicate key"),
	      "frame_rate_cap twice: %s", err);
	CHECK(PC_PARSE("bdfs=0000:03:00.0\n") == 0 && gs_config_render(&c, text, sizeof(text)) > 0 && !contains(text, "frame_rate_cap."),
	      "no cap: no key is written");

	/* the flag: install applies it to the config, and "default" gives NVIDIA's default back (the key goes). */
	CHECK(PC_PARSE("bdfs=0000:03:00.0\n") == 0, "config: %s", err);
	memset(&o, 0, sizeof(o));
	o.ncard = 1;
	gs_addr_parse("0000:03:00.0", &o.card[0].pf);
	gs_frl_parse("off", &o.card[0].frl);
	CHECK(gs_plan_apply_opts(&c, &o, err, sizeof(err)) == 1 && gs_config_frl_for(&c, "0000:03:00.0").mode == GS_FRL_OFF, "--frame-rate-cap off sets the key: %s", err);
	CHECK(gs_plan_apply_opts(&c, &o, err, sizeof(err)) == 0, "the same flag again changes nothing");
	gs_frl_parse("default", &o.card[0].frl);
	CHECK(gs_plan_apply_opts(&c, &o, err, sizeof(err)) == 1 && gs_config_frl_for(&c, "0000:03:00.0").mode == GS_FRL_UNSET &&
	      gs_config_render(&c, text, sizeof(text)) > 0 && !contains(text, "frame_rate_cap."), "--frame-rate-cap default removes the key");
	/* D165: off is the best effort scheduler's opt-in; equal share has no cap already. */
	CHECK(PC_PARSE("bdfs=0000:03:00.0\nscheduler=equal-share\n") == 0, "config: %s", err);
	gs_frl_parse("off", &o.card[0].frl);
	CHECK(gs_plan_apply_opts(&c, &o, err, sizeof(err)) < 0 &&
	      contains(err, "--frame-rate-cap 0000:03:00.0=off needs the best effort scheduler on that card: equal share already has no frame-rate cap"),
	      "off with equal share is refused: %s", err);

	/* activation: the write comes after the VF's type and before power on. */
	wka_host("cp-bw-frl", gpu_bw_03, "bdfs=0000:03:00.0\nframe_rate_cap.0000:03:00.0=off\n");
	set_vf_bars(wka_root, &topo_default, "0000:03:00.0", 1);
	sim_remove("module/geforce_sriov");
	sim_remove("kernel/livepatch/geforce_sriov");
	sim_remove("module/nvidia");
	sim_writef("bus/pci/devices/0000:03:00.0/sriov_totalvfs", "4\n");
	sim_writef("bus/pci/devices/0000:03:00.0/sriov_numvfs", "0\n");
	cp_table(tbl, sizeof(tbl), "0 3");
	sim_writef("sim.types", tbl);
	rc = run_host(activate_host, &out);
	log = sim_text("sim.log");
	ty = log ? strstr(log, "W bus/pci/devices/0000:03:00.4/nvidia/current_vgpu_type 1519") : NULL;
	fr = log ? strstr(log, "W bus/pci/devices/0000:03:00.4/nvidia/vgpu_params frame_rate_limiter=0") : NULL;
	pw = log ? strstr(log, "W bus/pci/devices/0000:03:00.4/power/control on") : NULL;
	CHECK(rc == GS_EXIT_OK && contains(out, "0000:03:00.4: echo frame_rate_limiter=0 > nvidia/vgpu_params") && ty && fr && ty < fr && (!pw || fr < pw),
	      "frame_rate_limiter=0 is written after the type, before power on: rc=%d %s %s", rc, out, log ? log : "");
	CHECK(contains(log, "W bus/pci/devices/0000:03:00.5/nvidia/vgpu_params frame_rate_limiter=0") && !contains(log, "0000:03:00.6/nvidia/vgpu_params"),
	      "each typed VF gets it, an untyped VF does not: %s", log);
	/* What the driver stores, not what was written: a write without "\n" loses its last byte ("frame_rate_limiter=", which QEMU refuses). */
	{
		char *st = sim_text("bus/pci/devices/0000:03:00.4/nvidia/vgpu_params");

		CHECK(st && strcmp(st, "frame_rate_limiter=0\n") == 0 && !contains(out, "the frame-rate cap was not set"),
		      "the driver stores frame_rate_limiter=0 whole: '%s' %s", st ? st : "(none)", out);
		free(st);
	}
	free(log);
	free(out);

	/* The cap missing on VFs that are already typed (cleared by a type reset) is written by the next activate; it does not say "nothing to do". */
	sim_writef("bus/pci/devices/0000:03:00.4/nvidia/vgpu_params", "\n");
	sim_writef("bus/pci/devices/0000:03:00.5/nvidia/vgpu_params", "\n");
	sim_remove("sim.log");
	rc = run_host(activate_host, &out);
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_OK && contains(out, "0000:03:00.4: echo frame_rate_limiter=0 > nvidia/vgpu_params") && contains(out, "The frame-rate cap was written on") &&
	      !contains(out, "nothing to do") && contains(log, "W bus/pci/devices/0000:03:00.4/nvidia/vgpu_params frame_rate_limiter=0") &&
	      !contains(log, "current_vgpu_type"), "a missing cap is written, no type is touched: rc=%d %s %s", rc, out, log ? log : "");
	free(log);
	free(out);
	/* The same config again: nothing to write. */
	sim_remove("sim.log");
	rc = run_host(activate_host, &out);
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_OK && contains(out, "nothing to do") && (!log || !contains(log, "vgpu_params")), "an unchanged cap: nothing is written: rc=%d %s", rc, out);
	free(log);
	free(out);
	/*
	 * Failure named: removing the cap (the frl key gone, `--frame-rate-cap BDF=default`) left frame_rate_limiter=0 on the VFs ("Every
	 * selected VF is already configured, so there is nothing to do"). The idle VFs that read it are retyped, once: a type write clears
	 * vgpu_params, and the type's own default is what remains. No value is written to vgpu_params.
	 */
	config_of(&act_cfg, "bdfs=0000:03:00.0\n");
	sim_remove("sim.log");
	rc = run_host(activate_host, &out);
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_OK && contains(out, "The frame-rate cap was written on 2 VFs") &&
	      contains(log, "W bus/pci/devices/0000:03:00.4/nvidia/current_vgpu_type 0") &&
	      contains(log, "W bus/pci/devices/0000:03:00.4/nvidia/current_vgpu_type 1519") &&
	      contains(log, "W bus/pci/devices/0000:03:00.5/nvidia/current_vgpu_type 0") &&
	      contains(log, "W bus/pci/devices/0000:03:00.5/nvidia/current_vgpu_type 1519") && !contains(log, "vgpu_params"),
	      "the cap removed: the VFs that read it are retyped, no value is written: rc=%d %s %s", rc, out, log ? log : "");
	free(log);
	free(out);
	{
		char *st = sim_text("bus/pci/devices/0000:03:00.4/nvidia/vgpu_params");

		CHECK(st && !contains(st, "frame_rate_limiter="), "the VF ends with the type's default, not the stored cap: '%s'", st ? st : "(none)");
		free(st);
	}
	sim_remove("sim.log");
	rc = run_host(activate_host, &out);
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_OK && contains(out, "nothing to do") && (!log || !contains(log, "vgpu_params")), "the default again: nothing is written: rc=%d %s", rc, out);
	free(log);
	free(out);
	/* A VF a running VM holds is named and left; the other VFs are written. */
	config_of(&act_cfg, "bdfs=0000:03:00.0\nframe_rate_cap.0000:03:00.0=off\n");
	sim_writef("etc/pve/qemu-server/100.conf", "hostpci0: 0000:03:00.4,mdev=nvidia-1519,pcie=1\n");
	sim_writef("var/run/qemu-server/100.pid", "4242\n");
	{
		static const char cmd[] = "/usr/bin/kvm\0-id\0" "100\0-device\0vfio-pci,host=0000:03:00.4,id=hostpci0\0";
		char p[GS_PATH_MAX];

		gs_pathf(p, sizeof(p), "%s/proc/4242/cmdline", sim.root);
		write_bin(p, cmd, sizeof(cmd));
	}
	/* The keeper starts all the same: it gives the held VF the cap after that VM stops. Detects: the keeper left stopped (R2-N1). */
	sim_writef("etc/systemd/system/" GS_UNIT_RETYPE_PATH, "[Path]\n");
	sim_remove("sim.log");
	rc = run_host(activate_host, &out);
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_REFUSED && contains(out, "0000:03:00.4: the frame-rate cap is '', the config says frame_rate_limiter=0") && contains(out, "VM 100") &&
	      contains(log, "W bus/pci/devices/0000:03:00.5/nvidia/vgpu_params frame_rate_limiter=0") && !contains(log, "0000:03:00.4/nvidia/vgpu_params") &&
	      contains(log, "systemctl start --no-block " GS_UNIT_RETYPE_PATH),
	      "a VM holds one VF: named, the others are written, the keeper starts: rc=%d %s %s", rc, out, log ? log : "");
	sim_remove("etc/systemd/system/" GS_UNIT_RETYPE_PATH);
	free(log);
	free(out);
	sim_remove("var/run/qemu-server/100.pid");

	/* status says the cap. */
	gs_pathf(cfg, sizeof(cfg), "%s/config", wka_root);
	writef(cfg, "bdfs=0000:03:00.0\nframe_rate_cap.0000:03:00.0=off\n");
	memset(&unsel_status_opts, 0, sizeof(unsel_status_opts));
	unsel_status_opts.sysroot = wka_root;
	unsel_status_opts.config_path = cfg;
	unsel_status_opts.run_dir = sim.run;
	unsel_status_opts.build = &wka_src;
	rc = run_host(cp_status_host, &out);
	CHECK(contains(out, "  frame-rate cap: off (activate sets it on each VF; on Proxmox the cap keeper sets it again after each VM stop)\n"), "status, cap off: rc=%d %s", rc, out);
	free(out);
	writef(cfg, "bdfs=0000:03:00.0\n");
	rc = run_host(cp_status_host, &out);
	CHECK(contains(out, "  frame-rate cap: NVIDIA's default (60 FPS under best effort; equal share has none); sudo geforce-sriov setup can turn it off\n"), "status, no cap: rc=%d %s", rc, out);
	free(out);

	/* no cap: nothing is written. */
	wka_host("cp-bw-nofrl", gpu_bw_03, "bdfs=0000:03:00.0\n");
	set_vf_bars(wka_root, &topo_default, "0000:03:00.0", 1);
	sim_remove("module/geforce_sriov");
	sim_remove("kernel/livepatch/geforce_sriov");
	sim_remove("module/nvidia");
	sim_writef("bus/pci/devices/0000:03:00.0/sriov_totalvfs", "4\n");
	sim_writef("bus/pci/devices/0000:03:00.0/sriov_numvfs", "0\n");
	sim_writef("sim.types", tbl);
	rc = run_host(activate_host, &out);
	log = sim_text("sim.log");
	CHECK(rc == GS_EXIT_OK && !contains(log, "vgpu_params"), "no cap: nothing is written to vgpu_params: rc=%d %s", rc, log ? log : "");
	free(log);
	free(out);

	/* a VM holds the VF: the write is refused, activation says so and the VF keeps NVIDIA's limit. */
	wka_host("cp-bw-frlbusy", gpu_bw_03, "bdfs=0000:03:00.0\nframe_rate_cap.0000:03:00.0=off\n");
	set_vf_bars(wka_root, &topo_default, "0000:03:00.0", 1);
	sim_remove("module/geforce_sriov");
	sim_remove("kernel/livepatch/geforce_sriov");
	sim_remove("module/nvidia");
	sim_writef("bus/pci/devices/0000:03:00.0/sriov_totalvfs", "4\n");
	sim_writef("bus/pci/devices/0000:03:00.0/sriov_numvfs", "0\n");
	sim_writef("sim.types", tbl);
	sim_writef("sim.frl_busy", "1\n");
	rc = run_host(activate_host, &out);
	CHECK(contains(out, "warning: 0000:03:00.4: the frame-rate cap was not set (writing frame_rate_limiter=0 to nvidia/vgpu_params failed: Operation not permitted)"),
	      "a VM holds the VF: refused and said: rc=%d %s", rc, out);
	free(out);
}

static void test_percard(void)
{
	test_percard_config();
	test_percard_activate();
	test_percard_activate_driver_limit();
	test_percard_frl();
	test_percard_plan();
	test_percard_resolver();
	test_host_desktop_share();
	test_percard_table();
	test_percard_fit_line();
	test_percard_default_count();
}

int main(int argc, char **argv)
{
	const char *only = argc > 1 ? argv[1] : NULL;

/* "test_addr" -> "addr": the section line names the group, not its C symbol. */
#define RUN(fn) do { if (!only || strstr(#fn, only)) { set_section(section_name(#fn)); fn(); } } while (0)
	/* Line-buffered stdout: a CI cancellation must not lose the last section line. */
	setvbuf(stdout, NULL, _IOLBF, 0);
	signal(SIGALRM, watchdog);
	alarm(240); /* the sanitizers job runs this suite in about 110 s on a good runner: 120 s left no margin */
	/* Several tests run the CLI against the live system and rely on it refusing an unprivileged caller. */
	if (geteuid() == 0 && !getenv("GS_TEST_ALLOW_ROOT")) {
		fprintf(stderr, "test_lifecycle: refusing to run as root, where some tests could change this host; "
			"set GS_TEST_ALLOW_ROOT=1 to run anyway\n");
		return 2;
	}
	cli = getenv("GS_CLI");
	srcdir = getenv("GS_SRC");
	if (!cli || !srcdir) {
		fprintf(stderr, "set GS_CLI and GS_SRC (make test does)\n");
		return 2;
	}
	gs_test_template(tmp, sizeof(tmp), "gs-lifecycle-test.XXXXXX");
	if (!mkdtemp(tmp))
		die("mkdtemp");

	RUN(test_selection_identity);
	RUN(test_activate_nodisplay_build);
	RUN(test_install_select);
	RUN(test_select_from_setup);
	RUN(test_addr);
	RUN(test_config);
	RUN(test_many_cards);
	RUN(test_switches);
	RUN(test_write_atomic);
	RUN(test_sha256);
	RUN(test_write_attr);
	RUN(test_live_deadline);
	RUN(test_resource_fit);
	RUN(test_display_plan);
	RUN(test_display_inspect);
	RUN(test_check);
	RUN(test_check_sizes);
	RUN(test_vf_driver_fix);
	RUN(test_daemon_ready);
	RUN(test_livepatch_guard);
	RUN(test_stale_lock);
	RUN(test_livepatch_load_driver);
	RUN(test_unselected);
	RUN(test_activate_rescan);
	RUN(test_notify);
	RUN(test_hook_report_cleared);
	RUN(test_selection_many);
	RUN(test_start_timeout);
	RUN(test_poll_elapsed);
	RUN(test_activate_enable);
	RUN(test_activate_oneshot);
	RUN(test_boot_stages);
	RUN(test_activate_msix);
	RUN(test_activate_bounded);
	RUN(test_activate_gates);
	RUN(test_activate_display);
	RUN(test_activate_types);
	RUN(test_activate_mixed);
	RUN(test_activate_display_two_cards);
	RUN(test_kms_table);
	RUN(test_setup_installed_copy);
	RUN(test_setup_stale_module);
	RUN(test_package_differs);
	RUN(test_kms_reports);
	RUN(test_activate_d3cold_consent);
	RUN(test_activate_handoff_vfs);
	RUN(test_activate_stops);
	RUN(test_cli_smoke);
	RUN(test_report_redact);
	RUN(test_report_log_filter);
	RUN(test_report_vgpus);
	RUN(test_report_command);
	RUN(test_setup_report_later);
	RUN(test_driver_result);
	RUN(test_activate_write_timeouts);
	RUN(test_enable_prereq);
	RUN(test_activate_udev);
	RUN(test_activate_core_unused);
	RUN(test_activate_nvidia_first);
	RUN(test_activate_enable_holder);
	RUN(test_activate_enable_poller);
	RUN(test_activate_load_outcomes);
	RUN(test_activate_exit5_guard);
	RUN(test_activate_rerun);
	RUN(test_activate_frl_light);
	RUN(test_activate_refusals);
	RUN(test_clear_guard);
	RUN(test_install_host_gate);
	RUN(test_rebuild);
	RUN(test_cuda_libs);
	RUN(test_host_desktop);
	RUN(test_dkms_ensure);
	RUN(test_desktop_session);
	RUN(test_first_install);
	RUN(test_ada_note_quiet);
	RUN(test_package_copy);
	RUN(test_package_preflight);
	RUN(test_gpu_driver_conflict);
	RUN(test_package_stack);
	RUN(test_package_display);
	RUN(test_activate_nodes);
	RUN(test_ada_placement);
	RUN(test_version_policy);
	RUN(test_version_record);
	RUN(test_plugin_verdict);
	RUN(test_build_line);
	RUN(test_setup_guest_rows);
	RUN(test_setup_display_manager);
	RUN(test_setup_bundle_license);
	RUN(test_setup_display_consent);
	RUN(test_install_rollback);
	RUN(test_uninstall_libdir);
	RUN(test_uninstall_empty_dirs);
	RUN(test_older_install);
	RUN(test_kernel_hook);
	RUN(test_kernel_install_pacman);
	RUN(test_rebuild_done_text);
	RUN(test_vm_autostart);
	RUN(test_display_manager_dropin);
	RUN(test_unload_with_vfs);
	RUN(test_selected_desktop_card);
	RUN(test_autoload_scope);
	RUN(test_display_report);
	RUN(test_hostcheck_modes);
	RUN(test_unselected_units);
	RUN(test_manifest_remove);
	RUN(test_blackwell_selectable);
	RUN(test_install_blackwell);
	RUN(test_blackwell_status);
	RUN(test_blackwell_hostcheck);
	RUN(test_vfs_ceiling);
	RUN(test_ada_vf_count);
	RUN(test_root_port_guard);
	RUN(test_blackwell_raise);
	RUN(test_scheduler_config);
	RUN(test_scheduler_registry);
	RUN(test_percard);
	RUN(test_repair_vf);
	RUN(test_retype);

	printf("test_lifecycle: %d checks, %d failures, %d skipped\n", checks, failures, skips);
	/* A passing run leaves nothing behind; a failing one keeps its fixtures, and so does GS_TEST_KEEP. */
	if (!failures && !getenv("GS_TEST_KEEP"))
		rm_rf(tmp);
	return failures ? 1 : 0;
}

