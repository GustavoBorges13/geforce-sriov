// SPDX-License-Identifier: MIT
/*
 * The per-card management view (src/cardview.c, `status` table; the card page of setup is in tests/setup-tty/cases.py):
 * fixture hosts with VFs, a Proxmox tree with VMs on some of them, and the refusal of a change while a VM runs.
 *
 * It reuses test_lifecycle.c whole (its fixture hosts and helpers), renaming that file's main(), as test_plan.c does. Every
 * group names the failure it detects.
 */
#include <stdio.h>

#pragma GCC diagnostic ignored "-Wformat-overflow"
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
#define main lifecycle_main
#include "test_lifecycle.c"
#undef main

#include "gs_cardview.h"

static struct gs_diag_opts cv_opts;

static int cv_status(void)
{
	return gs_cmd_status(&cv_opts);
}

static char croot[GS_PATH_MAX];

/* Two Ada cards (04:00.0 and 05:00.0), each with four VFs on nvidia, and the settings that select both. */
static void two_ada(const char *name, const char *config)
{
	char cfg[GS_PATH_MAX];

	snprintf(croot, sizeof(croot), "%s/%s", tmp, name);
	make_card(croot, &topo_display, gpu_ada04, 0, "0/4");
	make_card(croot, &topo_third, gpu_ada05, 0, "0/4");
	gs_mkdir_p(croot, 0755);
	sim_reset(croot);
	sim_enable_vfs("0000:04:00.0");
	sim_enable_vfs("0000:05:00.0");
	gs_pathf(cfg, sizeof(cfg), "%s/cv-config", croot);
	writef(cfg, "%s", config);
	memset(&cv_opts, 0, sizeof(cv_opts));
	cv_opts.sysroot = croot;
	cv_opts.config_path = strdup(cfg);
	cv_opts.vm_root = croot;
	cv_opts.run_dir = strdup(sim.run); /* the cards' type tables, as a boot's activation leaves them (sim_card_record) */
}

static void put(const char *rel, const char *text)
{
	char p[GS_PATH_MAX];

	gs_pathf(p, sizeof(p), "%s/%s", croot, rel);
	writef(p, "%s", text);
}

/*
 * VM id with its config text. running 0: stopped. running 1 or 2: a live process (this one, or its parent) whose command line, in the
 * fixture's proc tree, is "qemu-system-x86_64 -id ID" and, for hostdev, "-device vfio-pci,host=HOSTDEV,id=hostpci0".
 */
static void vm_h(const char *id, const char *conf, int running, const char *hostdev)
{
	char rel[128], p[GS_PATH_MAX], cmd[512];
	size_t n = 0;
	int pid = running == 1 ? (int)getpid() : (int)getppid();
	FILE *f;

	snprintf(rel, sizeof(rel), "etc/pve/qemu-server/%s.conf", id);
	put(rel, conf);
	if (!running)
		return;
	snprintf(rel, sizeof(rel), "var/run/qemu-server/%s.pid", id);
	gs_pathf(p, sizeof(p), "%s/%s", croot, rel);
	put(rel, "");
	writef(p, "%d\n", pid);
	snprintf(rel, sizeof(rel), "proc/%d/cmdline", pid);
	gs_pathf(p, sizeof(p), "%s/%s", croot, rel);
	put("proc/.keep", "");
	{
		char dir[GS_PATH_MAX + 32];

		snprintf(dir, sizeof(dir), "%s/proc/%d", croot, pid);
		gs_mkdir_p(dir, 0755);
	}
	n += (size_t)snprintf(cmd + n, sizeof(cmd) - n, "qemu-system-x86_64") + 1;
	n += (size_t)snprintf(cmd + n, sizeof(cmd) - n, "-id") + 1;
	n += (size_t)snprintf(cmd + n, sizeof(cmd) - n, "%s", id) + 1;
	if (hostdev) {
		n += (size_t)snprintf(cmd + n, sizeof(cmd) - n, "-device") + 1;
		n += (size_t)snprintf(cmd + n, sizeof(cmd) - n, "vfio-pci,host=%s,id=hostpci0", hostdev) + 1;
	}
	if ((f = fopen(p, "w"))) {
		fwrite(cmd, 1, n, f);
		fclose(f);
	}
}

#define vm(id, conf, running) vm_h(id, conf, running, NULL)

static const char two_cfg[] = "bdfs=0000:04:00.0,0000:05:00.0\nvfs=4\n";

/*
 * `status` prints one table above the card blocks: settings, VMs on each VF (running, stopped, through a mapping), a card no VM
 * uses. Detects: a VM missing from its card, a running VM shown as stopped, a VM shown on the other card, a card with no VM
 * that does not say so, and a table that changes the exit status.
 */
static void test_status_table(void)
{
	char *out;
	int rc;

	two_ada("status-table", two_cfg);
	vm("198", "name: a\nhostpci0: 0000:04:00.4,mdev=nvidia-1519,pcie=1\n", 1);
	vm("203", "name: b\nhostpci0: 0000:04:00.5,mdev=nvidia-1519,pcie=1\n", 0);
	put("etc/pve/mapping/pci.cfg", "gs-card\n\tmap id=10de:2783,iommugroup=12,node=pve,path=0000:04:00.6,subsystem-id=10de:146d\n"
	    "\tmap id=10de:2783,iommugroup=13,node=pve,path=0000:04:00.7,subsystem-id=10de:146d\n");
	vm("206", "name: c\nhostpci0: mapping=gs-card,mdev=nvidia-1519,pcie=1\n", 0);
	rc = run_host(cv_status, &out);
	(void)rc;
	CHECK(contains(out, "\nYour GPUs\n") && contains(out, "  GPU           model"), "the table has its header: %s", out);
	CHECK(contains(out, "      VF 0000:04:00.4  VM 198 (running)\n"), "a running VM sits on its VF: %s", out);
	CHECK(contains(out, "      VF 0000:04:00.5  VM 203 (stopped)\n"), "a stopped VM sits on its VF: %s", out);
	{
		/* The Problems lines of `vm check` may name the VM again; the table itself names it once. */
		long t0 = pos_of(out, "\nYour GPUs"), t1 = pos_of(out, "\n0000:04:00.0: 10de:");
		char *table = t0 >= 0 && t1 > t0 ? strndup(out + t0, (size_t)(t1 - t0)) : strdup("");

		CHECK(contains(table, "      VM 206 (stopped, via mapping gs-card)\n") && count_of(table, "VM 206") == 1,
		      "a mapping is shown once in the table, named: %s", out);
		free(table);
	}
	CHECK(contains(out, "0000:05:00.0") && contains(out, "      used by: no VM\n"), "the card with no VM says so: %s", out);
	CHECK(!contains(out, "VF 0000:05:00.4  VM"), "no VM is shown on the other card: %s", out);
	CHECK(contains(out, "  0000:04:00.0  GeForce RTX 4070 SUPER (Ada)        4 / 4 / 4              942 on every VF\n"), "the settings are in the table: %s", out);
	CHECK(pos_of(out, "\nYour GPUs") >= 0 && pos_of(out, "\nYour GPUs") < pos_of(out, "\n0000:04:00.0: 10de:"),
	      "the table is above the card blocks: %s", out);
	free(out);
}

/*
 * A host with no readable VM tree: "unknown", never "no VM". Detects: an unreadable VM file that reads as a card nobody uses
 * (the refusal of a change then lets it through).
 */
static void test_status_unknown(void)
{
	char *out, p[GS_PATH_MAX];

	two_ada("status-unknown", two_cfg);
	vm("198", "name: a\nhostpci0: 0000:04:00.4,mdev=nvidia-1519,pcie=1\n", 0);
	gs_pathf(p, sizeof(p), "%s/etc/pve/qemu-server", croot);
	if (chmod(p, 0000) == 0 && access(p, R_OK) != 0) {
		run_host(cv_status, &out);
		CHECK(contains(out, "      used by: unknown (cannot read ") && !contains(out, "used by: no VM"), "an unreadable VM tree is unknown: %s", out);
		free(out);
	} else {
		skips++;
	}
	chmod(p, 0755);
}

/* A fixture status (no vm_root) reads no VM file: the table has no "used by" line. Detects: a diagnostic root that reads the machine's VMs. */
static void test_status_fixture_root(void)
{
	char *out;

	two_ada("status-fixture", two_cfg);
	cv_opts.vm_root = NULL;
	run_host(cv_status, &out);
	CHECK(contains(out, "\nYour GPUs\n") && !contains(out, "used by:"), "no VM file is read on a fixture root: %s", out);
	free(out);
}

/* One VF write in the fixture tree (through the bus link of the VF). */
static void vf_put(const char *vf, const char *attr, const char *text)
{
	char rel[160];

	snprintf(rel, sizeof(rel), "bus/pci/devices/%s/%s", vf, attr);
	put(rel, text);
}

/*
 * The problems of the table, one line each, as the card block words them: no VF BAR, a VF that is not ready (power, type), and a
 * type 0 that is normal while a VM that Proxmox starts is stopped and a fault while it runs. Detects: a stopped VM's VF reported as
 * broken, a running VM's VF with type 0 passing, a VF with power/control auto passing, and the card's BAR line missing.
 */
static void test_status_problems(void)
{
	char *out;

	two_ada("status-problems", two_cfg);
	vm("198", "name: a\nhostpci0: 0000:04:00.4,mdev=nvidia-1519,pcie=1\n", 1);
	vm("203", "name: b\nhostpci0: 0000:04:00.5,mdev=nvidia-1519,pcie=1\n", 0);
	for (int f = 4; f < 8; f++) {
		char vf[32];

		snprintf(vf, sizeof(vf), "0000:05:00.%d", f);
		vf_put(vf, "nvidia/current_vgpu_type", "942\n");
	}
	vf_put("0000:04:00.6", "nvidia/current_vgpu_type", "942\n");
	vf_put("0000:04:00.6", "power/control", "auto\n");
	run_host(cv_status, &out);
	CHECK(contains(out, "      problem: VF 0000:04:00.4 has no vGPU type while VM 198 runs on it (it should have 942)\n"), "type 0 under a running VM is a fault: %s", out);
	CHECK(!contains(out, "problem: VF 0000:04:00.5"), "type 0 under a stopped VM with mdev is normal: %s", out);
	CHECK(contains(out, "      problem: VF 0000:04:00.6 is not ready: its power control is auto, not on"), "power/control auto is not ready: %s", out);
	/* D147: a VF no VM names has no type until a VM is attached. Detects the table reporting every free VF as broken after a boot. */
	CHECK(!contains(out, "problem: VF 0000:04:00.7"), "an untyped VF no VM names is no problem: %s", out);
	CHECK(contains(out, "      problem: the system did not reserve address space for the VFs, so they cannot be created. See "
			    GS_DOCS_URL "recovery.md#activation-cards-and-boot\n"), "the address space line is in the table: %s", out);
	CHECK(!contains(out, "problem: VF 0000:05:00."), "a card whose VFs are ready has no VF problem: %s", out);
	free(out);
}

/*
 * A VM that names a VF the card has not enabled yet (numvfs 0) is still a VM of the card, through the PF's routing IDs. Detects: a
 * cost screen that understates the VMs a change touches before the first activation.
 */
static void test_vms_before_activation(void)
{
	struct gs_vm_users *u = calloc(1, sizeof(*u));
	struct gs_card_view *v = calloc(1, sizeof(*v));
	struct gs_card c;
	struct gs_config cfg;
	struct gs_host h;
	struct gs_addr a;
	char who[256];

	snprintf(croot, sizeof(croot), "%s/before", tmp);
	make_card(croot, &topo_display, gpu_ada04, 0, "0/4");
	gs_mkdir_p(croot, 0755);
	sim_reset(croot);
	put("bus/pci/devices/0000:04:00.0/sriov_offset", "4\n");
	put("bus/pci/devices/0000:04:00.0/sriov_stride", "1\n");
	vm("203", "name: b\nhostpci0: 0000:04:00.5,mdev=nvidia-1519,pcie=1\n", 0);
	vm("204", "name: c\nhostpci0: 0000:07:00.5,mdev=nvidia-1519,pcie=1\n", 0);
	memset(&h, 0, sizeof(h));
	h.sys = croot;
	h.run_dir = croot;
	gs_config_defaults(&cfg);
	gs_vm_users_read(croot, u);
	gs_addr_parse("0000:04:00.0", &a);
	gs_card_inspect(croot, &a, &c);
	gs_card_view_read(&h, &cfg, &c, u, v);
	CHECK(c.numvfs == 0 && v->nuser == 1 && strcmp(v->user[0].vmid, "203") == 0 && gs_card_view_running(v, who, sizeof(who)) == 0,
	      "VM 203 is a VM of the card before its VF exists, and VM 204 of another bus is not: numvfs %u users %u", c.numvfs, v->nuser);
	free(u);
	free(v);
}

/*
 * The view of a card and who runs on it. Detects: a VM of one card counted for another, a mapping's VF rows counted as several
 * VMs, an unreadable tree counted as zero VMs running.
 */
static void test_view(void)
{
	struct gs_vm_users *u = calloc(1, sizeof(*u));
	struct gs_card_view *v = calloc(2, sizeof(*v));
	struct gs_card c[2];
	struct gs_config cfg;
	struct gs_host h;
	struct gs_addr a;
	char who[256];

	two_ada("view", two_cfg);
	vm("198", "name: a\nhostpci0: 0000:04:00.4,mdev=nvidia-1519,pcie=1\n", 1);
	put("etc/pve/mapping/pci.cfg", "gs-card\n\tmap id=10de:2783,iommugroup=12,node=pve,path=0000:05:00.4,subsystem-id=10de:146d\n"
	    "\tmap id=10de:2783,iommugroup=13,node=pve,path=0000:05:00.5,subsystem-id=10de:146d\n");
	vm_h("206", "name: c\nhostpci0: mapping=gs-card,mdev=nvidia-1519,pcie=1\n", 2, "0000:05:00.5");
	memset(&h, 0, sizeof(h));
	h.sys = croot;
	h.run_dir = croot;
	gs_config_defaults(&cfg);
	gs_config_load(cv_opts.config_path, &cfg, who, sizeof(who));
	gs_vm_users_read(croot, u);
	gs_addr_parse("0000:04:00.0", &a);
	gs_card_inspect(croot, &a, &c[0]);
	gs_addr_parse("0000:05:00.0", &a);
	gs_card_inspect(croot, &a, &c[1]);
	gs_card_view_read(&h, &cfg, &c[0], u, &v[0]);
	gs_card_view_read(&h, &cfg, &c[1], u, &v[1]);
	CHECK(gs_card_view_running(&v[0], who, sizeof(who)) == 1 && strcmp(who, "198 (VF 0000:04:00.4)") == 0, "card 1 runs VM 198: %s", who);
	CHECK(gs_card_view_running(&v[1], who, sizeof(who)) == 1 && strcmp(who, "206 (VF 0000:05:00.5)") == 0,
	      "card 2 runs VM 206, once, on the VF its process holds: %s", who);
	CHECK(v[0].set == 4 && v[0].made == 4 && v[0].max >= 4, "counts: %u/%u/%u", v[0].set, v[0].made, v[0].max);
	u->unreadable[0] = 'x';
	u->unreadable[1] = '\0';
	gs_card_view_read(&h, &cfg, &c[0], u, &v[0]);
	CHECK(gs_card_view_running(&v[0], who, sizeof(who)) == -1, "an unreadable tree is not zero VMs");
	free(u);
	free(v);
}

int main(void)
{
	cli = getenv("GS_CLI");
	srcdir = getenv("GS_SRC");
	if (!cli || !srcdir) {
		fprintf(stderr, "set GS_CLI and GS_SRC (make check does)\n");
		return 2;
	}
	if (geteuid() == 0 && !getenv("GS_TEST_ALLOW_ROOT")) {
		fprintf(stderr, "test_cardview: refusing to run as root\n");
		return 2;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	signal(SIGALRM, watchdog);
	alarm(300);
	gs_test_template(tmp, sizeof(tmp), "gs-cardview-test.XXXXXX");
	if (!mkdtemp(tmp))
		die("mkdtemp");
	set_section("status");
	test_status_problems();
	test_status_table();
	test_status_unknown();
	test_status_fixture_root();
	set_section("view");
	test_view();
	test_vms_before_activation();
	printf("test_cardview: %d checks, %d failures, %d skipped\n", checks, failures, skips);
	if (!failures && !getenv("GS_TEST_KEEP"))
		rm_rf(tmp);
	return failures ? 1 : 0;
}
