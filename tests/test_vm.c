// SPDX-License-Identifier: MIT
/*
 * The VM readers, the lint, the text generator and the `vm` command (src/vm*.c), offline: fixture trees for the Proxmox
 * configs and mappings, the libvirt XML and the QEMU processes, and a fake pvesh, qm and virsh that record their arguments.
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

#include "gs_vm.h"

/* The two args devices `vm attach` writes for VFs 0000:03:00.4 and 0000:03:00.6 (chassis = bus 3, slot = devfn + 1); QEMU's default ROM bar (D144), no enable-migration (D147). */
#define PAIR_0304 "-device pcie-root-port,id=gs-rp-0000-03-00-4,bus=pcie.0,chassis=3,slot=5 " \
		  "-device vfio-pci,host=0000:03:00.4,id=gs-vf-0000-03-00-4,bus=gs-rp-0000-03-00-4,display=off"
#define PAIR_0306 "-device pcie-root-port,id=gs-rp-0000-03-00-6,bus=pcie.0,chassis=3,slot=7 " \
		  "-device vfio-pci,host=0000:03:00.6,id=gs-vf-0000-03-00-6,bus=gs-rp-0000-03-00-6,display=off"
#define LEGACY_MARKER "geforce-sriov: card " /* the description of a mapping an earlier version created */

static char vroot[GS_PATH_MAX];

static void vm_root(const char *name)
{
	gs_pathf(vroot, sizeof(vroot), "%s/%s", tmp, name);
	gs_mkdir_p(vroot, 0755);
}

static void vm_file(const char *rel, const char *text)
{
	char p[GS_PATH_MAX];

	gs_pathf(p, sizeof(p), "%s/%s", vroot, rel);
	writef(p, "%s", text);
}

static const struct gs_vf_user *user_of(const struct gs_vf_user *u, int n, const char *vf, const char *vmid)
{
	for (int i = 0; i < n; i++)
		if (!strcmp(u[i].vf, vf) && (!vmid || !strcmp(u[i].vmid, vmid)))
			return &u[i];
	return NULL;
}

/*
 * The Proxmox reader: every form of hostpci and args the lint tells apart, a mapping that holds one VF while its VM runs and
 * lists candidates while it is stopped, a snapshot section that is not the VM, running from the process command line. Detects: a
 * plain `hostpci` read as an mdev one (the poisoned-VF line passing as fine); every VF of a mapping shown as held by a running
 * VM (vm attach would see no free VF); a stale pid file whose number another program reuses read as a running VM.
 */
static void test_proxmox_reader(void)
{
	struct gs_vf_user u[32];
	char unreadable[GS_PATH_MAX], why[256];
	int n;
	const struct gs_vf_user *x;

	vm_root("vm-pve");
	vm_file("etc/pve/qemu-server/203.conf",
		"name: win\nmachine: q35\nbios: ovmf\nostype: win11\nagent: 1\nhostpci0: mapping=gs-card,mdev=nvidia-1519,pcie=1\n"
		"[snap1]\nhostpci1: 0000:03:00.7,mdev=nvidia-1519\n");
	vm_file("etc/pve/qemu-server/210.conf", "name: lin\nhostpci0: 0000:03:00.4,pcie=1,rombar=0\n");
	vm_file("etc/pve/qemu-server/211.conf", "hostpci0: 03:00.5,driver=keep,pcie=1\nhostpci1: host=0000:03:00.6,mdev=nvidia-1519,pcie=1\n");
	vm_file("etc/pve/qemu-server/212.conf",
		"args: -device pcie-root-port,id=rp1,chassis=1 -device vfio-pci,host=0000:04:00.5,bus=rp1,rombar=0 -uuid x\n");
	vm_file("etc/pve/qemu-server/213.conf", "args: -device vfio-pci,host=0000:04:00.6,enable-migration=off\n");
	vm_file("etc/pve/qemu-server/214.conf", "name: none\n");
	vm_file("etc/pve/mapping/pci.cfg",
		"gs-card\n\tdescription geforce-sriov: card 0000:03:00.0\n\tmdev 1\n"
		"\tmap id=10de:2d04,iommugroup=50,node=pve,path=0000:03:00.2,subsystem-id=1043:8a43\n"
		"\tmap id=10de:2d04,iommugroup=51,node=pve,path=0000:03:00.3,subsystem-id=1043:8a43\n\n"
		"mine\n\tmap id=1234:5678,iommugroup=7,node=pve,path=0000:09:00.0\n");
	/* VM 203 runs as process 4242 and holds .3 through its mapping; the pid file of 211 names a process that is not its VM. */
	vm_file("var/run/qemu-server/203.pid", "4242\n");
	vm_file("var/run/qemu-server/211.pid", "4343\n");
	{
		static const char c203[] = "/usr/bin/kvm\0-id\0" "203\0-name\0win\0-device\0vfio-pci,host=0000:03:00.3,id=hostpci0,bus=ich9-pcie-port-1,addr=0x0\0";
		static const char c211[] = "/usr/bin/other\0-id\0" "999\0";
		char p[GS_PATH_MAX];

		gs_pathf(p, sizeof(p), "%s/proc/4242/cmdline", vroot);
		write_bin(p, c203, sizeof(c203));
		gs_pathf(p, sizeof(p), "%s/proc/4343/cmdline", vroot);
		write_bin(p, c211, sizeof(c211));
	}
	vm_file("etc/pve/qemu-server/204.conf", "hostpci0: mapping=gs-card,mdev=nvidia-1519,pcie=1\n");
	vm_file("etc/pve/qemu-server/215.conf", "hostpci0: 0000:05:00.4,mdev=nvidia-1519,pcie=1\n");
	vm_file("etc/pve/qemu-server/216.conf", "hostpci0: 0000:05:00.5,mdev=nvidia-1519,pcie=1\n");
	vm_file("var/run/qemu-server/215.pid", "4545\n");
	{
		static const char c215[] = "/usr/bin/kvm\0-id\0" "215\0-device\0vfio-pci,host=0000:05:00.4,id=hostpci0\0";
		char p[GS_PATH_MAX];

		gs_pathf(p, sizeof(p), "%s/proc/4545/cmdline", vroot);
		write_bin(p, c215, sizeof(c215));
	}

	n = gs_vf_users(vroot, u, 32, unreadable, sizeof(unreadable));
	CHECK(!unreadable[0], "nothing unreadable: %s", unreadable);
	CHECK(n == 10, "rows: 1 held by the running VM 203, 2 candidates of the stopped VM 204, .4, .5, .6, two args, 215 and 216: %d", n);
	x = user_of(u, n, "0000:03:00.3", "203");
	CHECK(x && x->form == GS_VF_MAPPING && !strcmp(x->mapping, "gs-card") && x->type == 1519 && x->running && x->holds && !strcmp(x->manager, "proxmox"),
	      "a running VM's mapping gives one row, the VF its process holds, with the VM's mdev type: %s", x ? x->mapping : "(none)");
	CHECK(!user_of(u, n, "0000:03:00.2", "203") && !user_of(u, n, "0000:03:00.7", NULL),
	      "the other VF of the mapping is free (no row for VM 203); the snapshot's hostpci1 is not the VM's");
	x = user_of(u, n, "0000:03:00.2", "204");
	CHECK(x && !x->running && !x->holds && x->form == GS_VF_MAPPING && user_of(u, n, "0000:03:00.3", "204") && !user_of(u, n, "0000:03:00.3", "204")->holds,
	      "a stopped VM's mapping lists every VF as a candidate that holds nothing");
	x = user_of(u, n, "0000:03:00.4", "210");
	CHECK(x && x->form == GS_VF_PLAIN && x->type == 0 && !x->running && !x->mapping[0] && x->holds, "a plain hostpci is PLAIN (the line that poisons the VF) and the VM is stopped (no pid file)");
	x = user_of(u, n, "0000:03:00.5", "211");
	CHECK(x && x->form == GS_VF_KEEP && !x->running, "driver=keep without mdev= is KEEP; a pid file whose process is another VM's is not running");
	x = user_of(u, n, "0000:03:00.6", "211");
	CHECK(x && x->form == GS_VF_MDEV && x->type == 1519, "host=ADDR with mdev= is MDEV");
	x = user_of(u, n, "0000:04:00.5", "212");
	CHECK(x && x->form == GS_VF_ARGS, "a raw args vfio-pci is ARGS");
	x = user_of(u, n, "0000:04:00.6", "213");
	CHECK(x && x->form == GS_VF_ARGS, "the closed form of args");

	/* Type 0 is normal only where a VM's mdev= sets the type again and nothing else names the VF without it. */
	CHECK(gs_vf_type_zero_normal(vroot, "0000:03:00.2", why, sizeof(why)) && strstr(why, "VM 203"),
	      "a VF of a mapping that VMs 203 and 204 use with mdev=: normal, said with a VM: %s", why);
	CHECK(!gs_vf_type_zero_normal(vroot, "0000:03:00.3", why, sizeof(why)), "the VF the running VM 203 holds has no type: a fault, Proxmox clears the type only at stop");
	CHECK(!gs_vf_type_zero_normal(vroot, "0000:05:00.4", why, sizeof(why)), "a running VM with mdev= on its VF at type 0: a fault");
	CHECK(gs_vf_type_zero_normal(vroot, "0000:05:00.5", why, sizeof(why)), "a stopped VM with mdev=: type 0 is normal");
	CHECK(gs_vf_type_zero_normal(vroot, "0000:03:00.6", why, sizeof(why)) && strstr(why, "mdev=nvidia-1519"), "a VF named with mdev=: normal: %s", why);
	CHECK(gs_vf_type_zero_normal(vroot, "0000:03:00.4", why, sizeof(why)) == 2 &&
		      !strcmp(why, "VM 210 names it in hostpci without mdev=, which gives it no vGPU type; run `sudo geforce-sriov vm attach 210`"),
	      "a stopped VM's plain hostpci sets no type: told with the vm attach that fixes the VM: %s", why);
	CHECK(gs_vf_type_zero_normal(vroot, "0000:03:00.5", why, sizeof(why)) == 2 && strstr(why, "VM 211 names it with driver=keep and no mdev=") &&
		      strstr(why, "vm attach 211`"),
	      "a stopped VM's driver=keep sets no type: told with the vm attach that fixes the VM: %s", why);
	CHECK(gs_vf_type_zero_normal(vroot, "0000:04:00.5", why, sizeof(why)) == 2 && strstr(why, "VM 212 names it through args:") &&
		      strstr(why, "remove that device from the VM's args: line, then run `sudo geforce-sriov vm attach 212`"),
	      "a stopped raw args VM sets no type: told to remove the args: device, then vm attach: %s", why);
	CHECK(!gs_vf_type_zero_normal(vroot, "0000:03:00.7", why, sizeof(why)), "a VF no VM names: type 0 is a fault");
}

static void test_mapping_reader(void)
{
	struct gs_mapping *m;
	unsigned int n;
	char why[GS_PATH_MAX];

	vm_root("vm-map");
	CHECK(gs_mappings_read(vroot, &m, &n, why, sizeof(why)) == 0 && n == 0 && !m, "no pci.cfg is no mappings, not an error");
	vm_file("etc/pve/mapping/pci.cfg",
		"# a comment\npci: one\n\tdescription a b c\n\tmdev 1\n\tmap id=10de:2d04,iommugroup=50,node=pve,path=0000:03:00.2,subsystem-id=1043:8a43\n"
		"\tmap id=10de:2d04,iommugroup=51,node=other,path=03:00.3\npci: two\n\tmap id=1:2,node=pve,path=0000:09:00.0\n");
	CHECK(gs_mappings_read(vroot, &m, &n, why, sizeof(why)) == 0 && n == 2 && !strcmp(m[0].name, "one") && m[0].mdev && m[0].nmap == 2 &&
	      !strcmp(m[0].description, "a b c") && m[0].map[0].iommugroup == 50 && !strcmp(m[0].map[0].subsystem, "1043:8a43") &&
	      !strcmp(m[0].map[1].path, "0000:03:00.3") && !strcmp(m[0].map[1].node, "other") && m[1].nmap == 1 && !m[1].mdev && m[1].map[0].iommugroup == -1,
	      "sections, indented properties, a short address made whole, and a map entry without iommugroup");
	gs_mappings_free(m, n);
}

/* The groups below main(): each is declared here so that a new one is a function and one call. */
static void test_type0(void);
static void test_attach_default_type(void);
static void test_desk_memory(void);
static void test_vm_clock(void);
static void test_vm_attach_type(void);
static void test_vm_several_vfs(void);
static void test_vm_refusal_and_card_pick(void);
static void test_vm_lint(void);
static void test_vm_legacy_mapping(void);
static void test_vm_list_attach(void);
static void test_vm_libvirt(void);
static void test_vm_attach_property(void);
static void test_vm_args_attach(void);
static void test_vm_args_pair(void);
static void test_vm_hermetic(void);

static void test_setup_closing_vm(void);
static void test_pve_sriov(void);

static void test_guest_tools_place(void);
static void test_guest_tools_package(void);
static void test_guest_tools_uninstall(void);
static void test_guest_tools_built(void);
static void test_guest_tools_record_fails(void);
static void test_vm_guest_tools(void);
static void test_vm_audit_fixes(void);

static void test_status_vm_problems(void);

int main(void)
{
	cli = getenv("GS_CLI");
	srcdir = getenv("GS_SRC");
	if (!cli || !srcdir) {
		fprintf(stderr, "set GS_CLI and GS_SRC (make check does)\n");
		return 2;
	}
	if (geteuid() == 0 && !getenv("GS_TEST_ALLOW_ROOT")) {
		fprintf(stderr, "test_vm: refusing to run as root\n");
		return 2;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	signal(SIGALRM, watchdog);
	alarm(300);
	gs_test_template(tmp, sizeof(tmp), "gs-vm-test.XXXXXX");
	if (!mkdtemp(tmp))
		die("mkdtemp");
	set_section("proxmox");
	test_proxmox_reader();
	test_mapping_reader();
	set_section("type0");
	test_type0();
	test_status_vm_problems();
	test_attach_default_type();
	test_desk_memory();
	set_section("vmcmd");
	test_vm_lint();
	test_vm_legacy_mapping();
	test_vm_list_attach();
	test_vm_libvirt();
	test_vm_attach_property();
	test_vm_args_attach();
	test_vm_args_pair();
	test_vm_hermetic();
	test_vm_clock();
	test_vm_attach_type();
	test_vm_several_vfs();
	test_setup_closing_vm();
	test_pve_sriov();
	set_section("guest tools");
	test_guest_tools_place();
	test_guest_tools_package();
	test_guest_tools_uninstall();
	test_guest_tools_built();
	test_guest_tools_record_fails();
	test_vm_guest_tools();
	test_vm_audit_fixes();
	test_vm_refusal_and_card_pick();
	printf("test_vm: %d checks, %d failures, %d skipped\n", checks, failures, skips);
	if (!failures && !getenv("GS_TEST_KEEP"))
		rm_rf(tmp);
	return failures ? 1 : 0;
}

/*
 * Item 12(a): a VF of type 0 because its Proxmox VM is stopped is healthy; a stopped VM whose line sets no type (plain hostpci,
 * driver=keep, args:) is told with the `vm attach` that fixes it; a running VM's VF at type 0 is NOT READY. check and status judge
 * it the same way. Detects: `check` printing NOT READY (and start no VM) for every VF after a Proxmox stop or for a stopped VM's
 * form that only `vm attach` fixes (B1-a), and the opposite fault, a running VM's VF at type 0 passing as normal.
 */
static void test_type0(void)
{
	char root[GS_PATH_MAX], cfg[GS_PATH_MAX], *out;
	const char *status[] = { "status", "--sysfs-root", root, "--config", cfg, NULL };

	ready_host("t0-check", "525", root, sizeof(root));
	gs_pathf(cfg, sizeof(cfg), "%s/config", root);
	writef(cfg, "bdfs=0000:03:00.0\ntype.0000:03:00.0=525\n"); /* status reads the live run directory: no type table there (D167) */
	sim_writef("bus/pci/devices/0000:03:00.4/nvidia/current_vgpu_type", "0\n");
	sim_writef("bus/pci/devices/0000:03:00.5/nvidia/current_vgpu_type", "0\n");
	sim_writef("bus/pci/devices/0000:03:00.6/nvidia/current_vgpu_type", "0\n");
	sim_writef("etc/pve/qemu-server/203.conf", "hostpci0: 0000:03:00.4,pcie=1,mdev=nvidia-525\n");
	sim_writef("etc/pve/qemu-server/204.conf", "hostpci0: 0000:03:00.5,pcie=1\n");
	sim_writef("etc/pve/qemu-server/205.conf", "hostpci0: 0000:03:00.6,pcie=1,driver=keep\n");
	CHECK(run_host(check_host, &out) == GS_EXIT_OK &&
	      contains(out, "OK 0000:03:00.4 (VF of 0000:03:00.0): "
			    "Proxmox sets the type when VM 203 starts (mdev=nvidia-525) and clears it when the VM stops") &&
	      contains(out, "OK 0000:03:00.5 (VF of 0000:03:00.0): VM 204 names it in hostpci without mdev=, which gives it no vGPU type; "
			    "run `sudo geforce-sriov vm attach 204`") &&
	      contains(out, "OK 0000:03:00.6 (VF of 0000:03:00.0): VM 205 names it with driver=keep and no mdev=, which gives it no vGPU type; "
			    "run `sudo geforce-sriov vm attach 205`") &&
	      contains(out, "OK 0000:03:00.7 (VF of 0000:03:00.0)"),
	      "check: mdev= VF at type 0 is OK, and a stopped VM's plain or keep line is told with the vm attach that fixes it: %s", out);
	free(out);
	CHECK(run_cli(&out, NULL, status) == GS_EXIT_OK &&
	      contains(out, "  VF 0000:03:00.4 is ready: Proxmox sets the type when VM 203 starts") &&
	      contains(out, "  VF 0000:03:00.5 is not in use: VM 204 names it in hostpci without mdev=") && contains(out, "  VFs: 4 of 4 ready"),
	      "status judges the same: %s", out);
	free(out);
	/*
	 * Every VF of type 0 with only mdev= users is a healthy host, and so is a VF no VM names: NVIDIA's default leaves it without a
	 * type until a VM is attached (D147). Detects `check` refusing every VM start after a boot that typed only the attached VFs.
	 */
	sim_remove("etc/pve/qemu-server/204.conf");
	sim_remove("etc/pve/qemu-server/205.conf");
	sim_writef("etc/pve/qemu-server/204.conf", "hostpci0: 0000:03:00.5,pcie=1,mdev=nvidia-525\nhostpci1: 0000:03:00.6,mdev=nvidia-525\n");
	sim_writef("bus/pci/devices/0000:03:00.7/nvidia/current_vgpu_type", "0\n");
	CHECK(run_host(check_host, &out) == GS_EXIT_OK &&
	      contains(out, "OK 0000:03:00.7 (VF of 0000:03:00.0): no vGPU type until a VM is attached (NVIDIA's default)"),
	      "a VF no VM names is OK at type 0: %s", out);
	free(out);
	run_cli(&out, NULL, status);
	CHECK(out &&
	      contains(out, "  VF 0000:03:00.7 is not in use: no vGPU type until a VM is attached (NVIDIA's default)") &&
	      contains(out, "  VFs: 4 of 4 ready, 3 in use (vGPU type 525)"),
	      "status: the unnamed VF is not in use, and the summary counts the VFs a VM names: %s", out);
	free(out);
	/* A VF a stopped VM names through args: is told with the args: removal and vm attach; while that VM runs, type 0 is NOT READY. */
	sim_writef("etc/pve/qemu-server/206.conf", "args: -device vfio-pci,host=0000:03:00.7\n");
	CHECK(run_host(check_host, &out) == GS_EXIT_OK &&
	      contains(out, "OK 0000:03:00.7 (VF of 0000:03:00.0): VM 206 names it through args:, which gives it no vGPU type; "
			    "remove that device from the VM's args: line, then run `sudo geforce-sriov vm attach 206`"),
	      "a stopped args VM's VF at type 0 is told, not judged: %s", out);
	free(out);
	sim_writef("var/run/qemu-server/206.pid", "4646\n");
	{
		static const char c206[] = "/usr/bin/kvm\0-id\0" "206\0-device\0vfio-pci,host=0000:03:00.7\0";
		char p[GS_PATH_MAX];

		gs_pathf(p, sizeof(p), "%s/proc/4646/cmdline", sim.root);
		write_bin(p, c206, sizeof(c206));
	}
	CHECK(run_host(check_host, &out) == GS_EXIT_FAIL && contains(out, "NOT READY 0000:03:00.7 (VF of 0000:03:00.0): it has no vGPU type yet (it should have 525)"),
	      "a running VM's VF at type 0 is NOT READY: %s", out);
	free(out);
	sim_remove("var/run/qemu-server/206.pid");
	sim_remove("proc/4646");
	sim_remove("etc/pve/qemu-server/206.conf");
}


/* A mapping for the pure tests. */
static void pm_make(struct gs_mapping *m, const char *name, int ours_marker, unsigned int nvf, int group0)
{
	memset(m, 0, sizeof(*m));
	gs_copy(m->name, sizeof(m->name), name);
	m->mdev = 1;
	snprintf(m->description, sizeof(m->description), "%s%s", ours_marker ? LEGACY_MARKER : "mine ", "0000:03:00.0");
	m->map = calloc(nvf ? nvf : 1, sizeof(*m->map));
	for (unsigned int i = 0; i < nvf; i++) {
		snprintf(m->map[i].node, sizeof(m->map[i].node), "pve");
		snprintf(m->map[i].path, sizeof(m->map[i].path), "0000:03:00.%u", 2 + i);
		snprintf(m->map[i].id, sizeof(m->map[i].id), "10de:2d04");
		snprintf(m->map[i].subsystem, sizeof(m->map[i].subsystem), "1043:8a43");
		m->map[i].iommugroup = group0 + (int)i;
	}
	m->nmap = nvf;
}

static unsigned int lcg_state = 12345;
static unsigned int lcg(void)
{
	lcg_state = lcg_state * 1103515245u + 12345u;
	return (lcg_state >> 16) & 0x7fff;
}


static void write_cfg(const struct gs_mapping *m, unsigned int n)
{
	char text[16384] = "";
	size_t off = 0;
	char p[GS_PATH_MAX];

	for (unsigned int i = 0; i < n; i++) {
		off += (size_t)snprintf(text + off, sizeof(text) - off, "pci: %s\n", m[i].name);
		if (m[i].description[0])
			off += (size_t)snprintf(text + off, sizeof(text) - off, "\tdescription %s\n", m[i].description);
		for (unsigned int k = 0; k < m[i].nmap; k++)
			off += (size_t)snprintf(text + off, sizeof(text) - off, "\tmap id=%s,iommugroup=%d,node=%s,path=%s%s%s\n", m[i].map[k].id,
						m[i].map[k].iommugroup, m[i].map[k].node, m[i].map[k].path, m[i].map[k].subsystem[0] ? ",subsystem-id=" : "",
						m[i].map[k].subsystem);
		if (m[i].mdev)
			off += (size_t)snprintf(text + off, sizeof(text) - off, "\tmdev 1\n");
	}
	gs_pathf(p, sizeof(p), "%s/etc/pve/mapping/pci.cfg", sim.root);
	writef(p, "%s", text);
}

/*
 * A fake qm and virsh. `qm set ID [--KEY VALUE]... [--delete KEY,KEY...] [--digest D]` edits etc/pve/qemu-server/ID.conf the way
 * Proxmox does (a value replaces its line or is added at the end of the VM's own section, a deleted key's line goes) and refuses the whole
 * call, changing nothing, when D is not the digest the fake pvesh gives for the file now; `virsh define FILE` stores the XML as
 * etc/libvirt/qemu/NAME.xml. Every call is logged in sim.log; mgr_fail makes both fail.
 */
static int mgr_fail;
/* The fake pvesh changes the VM's file right after it gives its digest this many times from now: 1 makes the next read race a change. */
static int pvesh_race;

/* The fake configuration digest: 40 hex digits of the file's SHA-256 (Proxmox uses the SHA-1; only equality matters to the command). */
static int fake_digest(const char *rel, char out[41])
{
	char *text = sim_text(rel), hex[65];

	if (!text)
		return -1;
	gs_sha256_buf(text, strlen(text), hex);
	free(text);
	memcpy(out, hex, 40);
	out[40] = '\0';
	return 0;
}

/* text with the line of key in the VM's own section set to value (NULL: removed), as the fake qm writes it; snapshot sections stay. */
static char *conf_apply(const char *text, const char *key, const char *value)
{
	size_t cap = strlen(text) + strlen(key) + (value ? strlen(value) : 0) + 8;
	char *copy = strdup(text), *out = calloc(1, cap), *l, *save = NULL;
	int done = 0, section = 0;

	for (l = strtok_r(copy, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
		if (!section && !strncmp(l, key, strlen(key)) && l[strlen(key)] == ':') {
			if (value && !done) {
				snprintf(out + strlen(out), cap - strlen(out), "%s: %s\n", key, value);
				done = 1;
			}
			continue;
		}
		if (*l == '[') {
			if (value && !done) {
				snprintf(out + strlen(out), cap - strlen(out), "%s: %s\n", key, value);
				done = 1;
			}
			section = 1;
		}
		snprintf(out + strlen(out), cap - strlen(out), "%s\n", l);
	}
	if (value && !done)
		snprintf(out + strlen(out), cap - strlen(out), "%s: %s\n", key, value);
	free(copy);
	return out;
}

static int fake_mgr(const char *const argv[])
{
	char line[2048] = "", rel[GS_PATH_MAX];

	for (unsigned int i = 0; argv[i]; i++) {
		strncat(line, i ? " " : "", sizeof(line) - strlen(line) - 1);
		strncat(line, argv[i], sizeof(line) - strlen(line) - 1);
	}
	sim_log("R %s\n", line);
	if (mgr_fail)
		return 1;
	if (!strcmp(argv[0], "qm") && argv[1] && !strcmp(argv[1], "set") && argv[2] && argv[3]) {
		char *text, digest[41];
		const char *want = NULL;

		snprintf(rel, sizeof(rel), "etc/pve/qemu-server/%s.conf", argv[2]);
		if (!(text = sim_text(rel)))
			return 2;
		for (unsigned int i = 3; argv[i] && argv[i + 1]; i += 2)
			if (!strcmp(argv[i], "--digest"))
				want = argv[i + 1];
		if (want && (fake_digest(rel, digest) || strcmp(want, digest))) {
			sim_log("R qm: configuration file has changed by another update\n");
			free(text);
			return 255;
		}
		for (unsigned int i = 3; argv[i] && argv[i + 1]; i += 2) {
			char *next = NULL;

			if (!strcmp(argv[i], "--digest") || strncmp(argv[i], "--", 2))
				continue;
			if (!strcmp(argv[i], "--delete")) {
				char keys[512], *k, *ks = NULL;

				snprintf(keys, sizeof(keys), "%s", argv[i + 1]);
				for (k = strtok_r(keys, ",", &ks); k; k = strtok_r(NULL, ",", &ks)) {
					next = conf_apply(text, k, NULL);
					free(text);
					text = next;
				}
				continue;
			}
			next = conf_apply(text, argv[i] + 2, argv[i + 1]);
			free(text);
			text = next;
			/* qemu-server (API2/Qemu.pm): a CD drive set by `qm set` is appended to an explicit boot: order= that lacks it */
			if (strstr(argv[i + 1], "media=cdrom") && strcmp(argv[i], "--boot") != 0) {
				char *b = !strncmp(text, "boot: order=", 12) ? text : strstr(text, "\nboot: order="), newboot[256];

				if (b) {
					const char *v = b + (b == text ? 0 : 1) + strlen("boot: "), *nl = strchr(v, '\n'), *p;
					size_t vl = nl ? (size_t)(nl - v) : strlen(v), sl = strlen(argv[i] + 2);
					int has = 0;

					for (p = v + strlen("order="); p < v + vl; p += strcspn(p, ";\n") + 1)
						has |= strcspn(p, ";\n") == sl && !strncmp(p, argv[i] + 2, sl);
					if (!has) {
						snprintf(newboot, sizeof(newboot), "%.*s;%s", (int)vl, v, argv[i] + 2);
						next = conf_apply(text, "boot", newboot);
						free(text);
						text = next;
					}
				}
			}
		}
		sim_writef(rel, text);
		free(text);
		return 0;
	}
	if (!strcmp(argv[0], "virsh") && argv[1] && !strcmp(argv[1], "define") && argv[2]) {
		char *xml = slurp(argv[2]), name[64] = "", *a, *b;

		if (!xml)
			return 2;
		a = strstr(xml, "<name>");
		b = a ? strstr(a, "</name>") : NULL;
		if (!a || !b) {
			free(xml);
			return 2;
		}
		snprintf(name, sizeof(name), "%.*s", (int)(b - a - 6), a + 6);
		snprintf(rel, sizeof(rel), "etc/libvirt/qemu/%s.xml", name);
		sim_writef(rel, xml);
		free(xml);
		return 0;
	}
	return 0;
}

/*
 * A fake genisoimage: its argument vector goes to iso-argv.log (one line per run), and the -o file gets the graft points and the text of
 * nvidia/MANIFEST, so that other inputs give another ISO. iso_fail makes it fail and write nothing.
 */
static int iso_fail;

static int fake_iso(const char *const argv[])
{
	char p[GS_PATH_MAX], *manifest = NULL;
	const char *out = NULL;
	FILE *log, *iso;

	gs_pathf(p, sizeof(p), "%s/iso-argv.log", sim.root);
	if (!(log = fopen(p, "a")))
		die(p);
	for (size_t i = 0; argv[i]; i++) {
		fprintf(log, "%s%s", i ? " " : "", argv[i]);
		if (!strcmp(argv[i], "-o") && argv[i + 1])
			out = argv[i + 1];
		if (!strncmp(argv[i], "nvidia/MANIFEST=", 16))
			manifest = slurp(argv[i] + 16);
	}
	fputc('\n', log);
	fclose(log);
	if (iso_fail || !out || !(iso = fopen(out, "w"))) {
		free(manifest);
		return 2;
	}
	for (size_t i = 0; argv[i]; i++)
		if (strchr(argv[i], '='))
			fprintf(iso, "%s\n", argv[i]);
	fprintf(iso, "MANIFEST\n%s", manifest ? manifest : "");
	fclose(iso);
	free(manifest);
	return 0;
}

static int vm_run(const char *const argv[])
{
	if (!strcmp(argv[0], "qm") || !strcmp(argv[0], "virsh"))
		return fake_mgr(argv);
	if (!strcmp(argv[0], "genisoimage") || !strcmp(argv[0], "xorriso"))
		return fake_iso(argv);
	return sim_run(argv);
}

static struct gs_config pv_cfg;

/* An Ampere host with four VFs, a standalone Proxmox node (pvesh, /etc/pve/nodes/pve) and an IOMMU group for each VF. */
static void pve_host(const char *name, char *root, size_t len)
{
	char rel[160], target[96];

	ready_host(name, "525", root, len);
	pv_cfg = check_cfg;
	sim_writef("usr/bin/pvesh", "");
	sim_writef("etc/pve/nodes/pve/qemu-server/.keep", "");
	for (unsigned int i = 4; i <= 7; i++) {
		char p[GS_PATH_MAX];

		snprintf(rel, sizeof(rel), "bus/pci/devices/0000:03:00.%u/subsystem_vendor", i);
		sim_writef(rel, "0x10de\n");
		snprintf(rel, sizeof(rel), "bus/pci/devices/0000:03:00.%u/subsystem_device", i);
		sim_writef(rel, "0x1234\n");
		snprintf(target, sizeof(target), "../../../kernel/iommu_groups/%u", 50 + i);
		gs_pathf(p, sizeof(p), "%s/bus/pci/devices/0000:03:00.%u/iommu_group", sim.root, i);
		link_to(target, p);
	}
}

static int same_text(const char *a, const char *b)
{
	return (!a && !b) || (a && b && !strcmp(a, b));
}


/* ---- the vm command ------------------------------------------------------------------------------------------------------------- */

static const char *vc_sub;
static struct gs_vm_opts vc_opts;

static int gt_capture(const char *const argv[], char *out, size_t len);

static int vmcmd_host(void)
{
	struct gs_host h = sim_host();

	h.run = vm_run;
	h.run_deadline = NULL;
	h.capture = gt_capture;
	return gs_vm_command(&h, &pv_cfg, vc_sub, &vc_opts);
}

/* gs_vm_command in a child: the exit status, the output in *out. */
static int vmc(const char *sub, const char *ref, const char *card, const char *vf, int print, char **out)
{
	vc_sub = sub;
	memset(&vc_opts, 0, sizeof(vc_opts));
	vc_opts.ref = ref;
	vc_opts.card = card;
	vc_opts.vf = vf;
	vc_opts.print = print;
	return run_host(vmcmd_host, out);
}

static void pve_vm(const char *id, const char *text)
{
	char rel[96];

	snprintf(rel, sizeof(rel), "etc/pve/qemu-server/%s.conf", id);
	sim_writef(rel, text);
}

/*
 * D167: `vm attach` on Proxmox with no type key writes the card's default type in mdev=, the one rule activation uses: with the boot's
 * table of a 20 GB Ampere card (NVIDIA's counts), 527 (4Q), the largest Q type that lets all 4 VFs run. Detects an attach that writes a
 * generation constant or a type of its own.
 */
static void test_attach_default_type(void)
{
	char root[GS_PATH_MAX], *out, *conf;
	int rc;

	pve_host("attach-default", root, sizeof(root));
	for (unsigned int i = 4; i <= 7; i++) {
		char rel[96];

		snprintf(rel, sizeof(rel), "bus/pci/devices/0000:03:00.%u/nvidia/current_vgpu_type", i);
		sim_writef(rel, "0\n");
		snprintf(rel, sizeof(rel), "bus/pci/devices/0000:03:00.%u/nvidia/creatable_vgpu_types", i);
		sim_writef(rel, "ID    : vGPU Name\n525   : NVIDIA RTXA6000-2Q\n527   : NVIDIA RTXA6000-4Q\n");
	}
	sim_writef("run/" GS_TYPEPLAN_NAME, "0000:03:00.0 placeable 0\n0000:03:00.0 fbtotal 20470\n0000:03:00.0 525 2048 24 1 0\n"
					     "0000:03:00.0 527 4096 12 1 0\n0000:03:00.0 528 6144 8 1 0\n0000:03:00.0 516 1024 32 0 0\n");
	pve_vm("230", "machine: q35\n");
	rc = vmc("attach", "230", NULL, NULL, 0, &out);
	conf = sim_text("etc/pve/qemu-server/230.conf");
	CHECK(rc == 0 && contains(conf, "hostpci0: 0000:03:00.4,mdev=nvidia-527,pcie=1"), "attach writes the rule's default 527 (rc=%d): %s / %s", rc, out,
	      conf ? conf : "");
	free(out);
	free(conf);
}

static void card_mapping(void)
{
	struct gs_mapping m;

	pm_make(&m, "geforce-sriov-rtx-3080-03-00-0", 1, 4, 54);
	for (unsigned int i = 0; i < 4; i++) {
		snprintf(m.map[i].path, sizeof(m.map[i].path), "0000:03:00.%u", 4 + i);
		snprintf(m.map[i].id, sizeof(m.map[i].id), "10de:2206");
	}
	snprintf(m.description, sizeof(m.description), LEGACY_MARKER "0000:03:00.0, kept current by geforce-sriov (do not edit)");
	write_cfg(&m, 1);
	free(m.map);
}

static void backups(char *first, size_t len, unsigned int *count)
{
	char dir[GS_PATH_MAX];
	struct dirent *de;
	DIR *d;

	*count = 0;
	first[0] = '\0';
	gs_pathf(dir, sizeof(dir), "%s/state/vm-backups", sim.root);
	if (!(d = opendir(dir)))
		return;
	while ((de = readdir(d)))
		if (de->d_name[0] != '.' && !strstr(de->d_name, ".new.")) {
			if (!*count)
				gs_pathf(first, len, "%s/%s", dir, de->d_name);
			(*count)++;
		}
	closedir(d);
}

/*
 * The lint, one fixture VM for each rule of VM-UX 4.3 on the Proxmox side (D165). Detects: the plain-hostpci line passing as fine (the
 * poisoned-VF incident), a mapping without mdev= passing or told with the plain-hostpci text, Proxmox's own mdev= form or a mapping with
 * mdev= told as an error, a mapping that does not exist passing, a VM that cannot start (no q35) passing, a type the card does not carry
 * passing, a VF given to two VMs unseen, and an older args: line told more than once or without `vm attach VM`.
 */
static void test_vm_lint(void)
{
	char root[GS_PATH_MAX], *out;
	int rc;

	pve_host("vl", root, sizeof(root));
	card_mapping();
	pve_vm("301", "machine: q35\nhostpci0: 0000:03:00.4,pcie=1\n");
	pve_vm("302", "machine: q35\nhostpci0: 0000:03:00.5,pcie=1,mdev=nvidia-525\n");
	pve_vm("303", "machine: q35\nhostpci0: 0000:03:00.6,driver=keep,pcie=1\n");
	pve_vm("304", "machine: q35\nhostpci0: mapping=geforce-sriov-rtx-3080-03-00-0,pcie=1\n");
	pve_vm("305", "machine: q35\nhostpci0: mapping=geforce-sriov-nowhere,mdev=nvidia-525,pcie=1\n");
	pve_vm("306", "hostpci0: 0000:03:00.7,pcie=1,mdev=nvidia-525\n");
	pve_vm("307", "machine: q35\nhostpci0: 0000:03:00.5,pcie=1,mdev=nvidia-526\n");
	pve_vm("308", "machine: q35\nhostpci0: mapping=geforce-sriov-rtx-3080-03-00-0,mdev=nvidia-525,pcie=1\n");
	pve_vm("309", "name: other\nhostpci0: 0000:09:00.0,pcie=1\n");

	rc = vmc("check", "301", NULL, NULL, 0, &out);
	CHECK(rc == 1 && contains(out, "ERROR VM 301 hostpci0 gives VF 0000:03:00.4 to Proxmox without mdev=.") &&
	      contains(out, "Run `sudo geforce-sriov vm attach 301`: it writes the line with mdev=nvidia-525") && !contains(out, "qm set"),
	      "plain hostpci is an error and the fix is vm attach, which writes the mdev= line: rc=%d %s", rc, out);
	free(out);
	rc = vmc("check", "302", NULL, NULL, 0, &out);
	CHECK(rc == 0 && !contains(out, "ERROR") && contains(out, "WARN VM 302 hostpci0 and VM 307 name VF 0000:03:00.5"),
	      "Proxmox's own mdev= form is no error; the same VF in VM 307 is told: rc=%d %s", rc, out);
	free(out);
	rc = vmc("check", "303", NULL, NULL, 0, &out);
	CHECK(rc == 0 && contains(out, "WARN VM 303 hostpci0 uses driver=keep without mdev=") && contains(out, "vm attach 303"), "driver=keep: a warning: %s", out);
	free(out);
	rc = vmc("check", "304", NULL, NULL, 0, &out);
	CHECK(rc == 1 && contains(out, "ERROR VM 304 hostpci0 gives the resource mapping geforce-sriov-rtx-3080-03-00-0 without mdev=.") &&
	      contains(out, "Run `sudo geforce-sriov vm attach 304`") && !contains(out, "gives VF"),
	      "a mapping without mdev= is an error with its own text, not the plain-hostpci one: rc=%d %s", rc, out);
	free(out);
	rc = vmc("check", "305", NULL, NULL, 0, &out);
	CHECK(rc == 0 && contains(out, "has no VF or mapping of a selected GPU"), "a mapping that does not exist is no business of ours: rc=%d %s", rc, out);
	free(out);
	rc = vmc("check", "306", NULL, NULL, 0, &out);
	CHECK(rc == 1 && contains(out, "pcie=1 and the VM is not a q35 machine"), "no q35: %s", out);
	free(out);
	rc = vmc("check", "307", NULL, NULL, 0, &out);
	CHECK(rc == 0 && contains(out, "asks for nvidia-526 and the GPU 0000:03:00.0 carries type 525") && contains(out, "vgpu type '526' not available") &&
	      contains(out, "run: sudo geforce-sriov setup"), "another type than the card's: a warning: rc=%d %s", rc, out);
	free(out);
	rc = vmc("check", "308", NULL, NULL, 0, &out);
	CHECK(rc == 0 && contains(out, "OK VM 308"), "a mapping with mdev= is fine: rc=%d %s", rc, out);
	free(out);
	rc = vmc("check", "309", NULL, NULL, 0, &out);
	CHECK(rc == 0 && contains(out, "has no VF or mapping of a selected GPU"), "a VM with another device is none of our business: %s", out);
	free(out);
	rc = vmc("check", "999", NULL, NULL, 0, &out);
	CHECK(rc == 3, "a VM that does not exist is refused: rc=%d", rc);
	free(out);

	/* A type the card does not offer now: the creatable list of a VF at type 0 is read. */
	for (unsigned int i = 4; i <= 7; i++) {
		char rel[96];

		snprintf(rel, sizeof(rel), "bus/pci/devices/0000:03:00.%u/nvidia/current_vgpu_type", i);
		sim_writef(rel, "0\n");
	}
	pve_vm("310", "machine: q35\nhostpci0: 0000:03:00.7,pcie=1,mdev=nvidia-999\n");
	rc = vmc("check", "310", NULL, NULL, 0, &out);
	CHECK(rc == 1 && contains(out, "asks for nvidia-999, which 0000:03:00.0 does not offer now (it offers: 525)"), "a type the card does not offer: rc=%d %s", rc, out);
	free(out);

	/* The attachment changed since the last check: told once (the stale Windows device instance, item 12c). */
	pve_vm("311", "machine: q35\nhostpci0: 0000:03:00.7,pcie=1,mdev=nvidia-525\n");
	rc = vmc("check", "311", NULL, NULL, 0, &out);
	CHECK(!contains(out, "changed since the last check"), "the first check records and says nothing: %s", out);
	free(out);
	pve_vm("311", "machine: q35\nhostpci0: mapping=geforce-sriov-rtx-3080-03-00-0,mdev=nvidia-525,pcie=1\n");
	rc = vmc("check", "311", NULL, NULL, 0, &out);
	CHECK(contains(out, "NOTE: the attachment of VM 311 changed since the last check. If its Windows guest shows Code 43") && contains(out, "RMSetVgpuGspPluginOffloadMode=0") && contains(out, "scan for hardware changes"),
	      "a changed attachment is told: %s", out);
	free(out);
	rc = vmc("check", "311", NULL, NULL, 0, &out);
	CHECK(!contains(out, "changed since the last check"), "and only once: %s", out);
	free(out);

	/* VFs given by hand through args:: one error per VM, naming every such VF and the fix. */
	pve_vm("320", "machine: q35\nargs: -device vfio-pci,host=0000:03:00.6\n");
	pve_vm("321", "machine: q35\nostype: win11\nargs: -device pcie-root-port,id=rp1,chassis=1 -device vfio-pci,host=0000:03:00.7,bus=rp1 "
		      "-device vfio-pci,host=0000:03:00.4\n");
	rc = vmc("check", "320", NULL, NULL, 0, &out);
	CHECK(rc == 1 && count_of(out, "ERROR") == 1 && contains(out, "ERROR VM 320 gives 0000:03:00.6 through its args: line") &&
	      contains(out, "Remove those devices from the args: line, then run `sudo geforce-sriov vm attach 320`") && !contains(out, "root bus"),
	      "an args: VM: one error naming the fix: rc=%d %s", rc, out);
	free(out);
	rc = vmc("check", "321", NULL, NULL, 0, &out);
	CHECK(rc == 1 && count_of(out, "through its args: line") == 1 && contains(out, "VM 321 gives 0000:03:00.7, 0000:03:00.4 through its args: line"),
	      "two args: devices are one message: rc=%d %s", rc, out);
	free(out);
	sim_remove("etc/pve/qemu-server/320.conf");
	sim_remove("etc/pve/qemu-server/321.conf");
}

/* A package-named mapping that lists the given VFs (id of the host's card unless other_id): the stale mappings of a card that moved. */
static void stale_mappings(void)
{
	struct gs_mapping m[4];

	pm_make(&m[0], "geforce-sriov-rtx-3080-03-00-0", 1, 4, 54);
	for (unsigned int i = 0; i < 4; i++) {
		snprintf(m[0].map[i].path, sizeof(m[0].map[i].path), "0000:03:00.%u", 4 + i);
		snprintf(m[0].map[i].id, sizeof(m[0].map[i].id), "10de:2206");
	}
	snprintf(m[0].description, sizeof(m[0].description), LEGACY_MARKER "0000:03:00.0, kept current by geforce-sriov (do not edit)");
	/* another model's name over this card's VFs: the card of that name moved away and this card sits at its old address */
	pm_make(&m[1], "geforce-sriov-rtx-5060-ti-04-00-0", 1, 2, 70);
	for (unsigned int i = 0; i < 2; i++)
		snprintf(m[1].map[i].path, sizeof(m[1].map[i].path), "0000:03:00.%u", 4 + i);
	/* a package mapping whose VFs are no card's here */
	pm_make(&m[2], "geforce-sriov-rtx-4070-super-05-00-0", 1, 2, 80);
	for (unsigned int i = 0; i < 2; i++)
		snprintf(m[2].map[i].path, sizeof(m[2].map[i].path), "0000:09:00.%u", 4 + i);
	pm_make(&m[3], "mine", 0, 1, 7);
	write_cfg(m, 4);
	for (unsigned int i = 0; i < 4; i++)
		free(m[i].map);
}

/*
 * A VM line that names a mapping (the mapping lists VFs of the card). Detects: `vm attach` writing a second vGPU next to a mapping with
 * mdev= or rewriting it unasked; a mapping without mdev= left in place by attach; `vm detach` touching a line of no card of ours, or
 * needing more than one write; a VF given while a mapping another VM names still lists it.
 */
static void test_vm_legacy_mapping(void)
{
	char root[GS_PATH_MAX], *out, *conf, *before, *log;
	int rc;

	pve_host("vs", root, sizeof(root));
	stale_mappings();
	pve_vm("401", "machine: q35\nhostpci0: mapping=geforce-sriov-rtx-5060-ti-04-00-0,mdev=nvidia-525,pcie=1\n");
	pve_vm("402", "machine: q35\nhostpci0: mapping=geforce-sriov-rtx-4070-super-05-00-0,mdev=nvidia-525,pcie=1\nhostpci1: 0000:09:00.0,pcie=1\nhostpci2: mapping=mine,pcie=1\n");
	pve_vm("403", "machine: q35\nhostpci0: 0000:09:00.0,pcie=1\n");
	pve_vm("404", "machine: q35\nhostpci0: mapping=geforce-sriov-rtx-3080-03-00-0,mdev=nvidia-525,pcie=1\n");
	pve_vm("405", "machine: q35\nhostpci0: mapping=geforce-sriov-rtx-5060-ti-04-00-0,mdev=nvidia-525,pcie=1\nhostpci1: mapping=geforce-sriov-rtx-4070-super-05-00-0,mdev=nvidia-525,pcie=1\n");

	rc = vmc("check", "404", NULL, NULL, 0, &out);
	CHECK(rc == 0 && contains(out, "OK VM 404"), "a mapping line with mdev= is fine: rc=%d %s", rc, out);
	free(out);

	/* attach leaves a mapping with mdev= alone: the VM has a vGPU of the card, nothing is written. */
	sim_remove("sim.log");
	before = sim_text("etc/pve/qemu-server/401.conf");
	rc = vmc("attach", "401", NULL, NULL, 0, &out);
	conf = sim_text("etc/pve/qemu-server/401.conf");
	log = sim_text("sim.log");
	CHECK(rc == 0 && contains(out, "VM 401 already has the mapping geforce-sriov-rtx-5060-ti-04-00-0 of 0000:03:00.0; nothing changed") && same_text(before, conf) &&
	      !contains(log, "R qm"), "attach keeps a mapping with mdev= and writes nothing (rc=%d): %s", rc, out);
	free(out);
	free(conf);
	free(before);
	free(log);

	/* detach takes every line of ours away in one write that carries the digest, and keeps the user's. */
	sim_remove("sim.log");
	rc = vmc("detach", "405", NULL, NULL, 0, &out);
	conf = sim_text("etc/pve/qemu-server/405.conf");
	log = sim_text("sim.log");
	CHECK(rc == 0 && contains(out, "removing hostpci0") && !contains(out, "removing hostpci1") && !contains(conf, "hostpci0") &&
	      contains(conf, "hostpci1: mapping=geforce-sriov-rtx-4070-super-05-00-0") && count_of(log, "R qm set") == 1 && contains(log, "--delete hostpci0 --digest "),
	      "the line that names a VF of ours goes in one write, the mapping of no card of ours stays (rc=%d): %s / %s", rc, out, log ? log : "");
	free(out);
	free(conf);
	free(log);
	rc = vmc("detach", "402", NULL, NULL, 0, &out);
	conf = sim_text("etc/pve/qemu-server/402.conf");
	CHECK(rc == 0 && contains(out, "holds no device of a selected GPU") && contains(conf, "hostpci0: mapping=geforce-sriov-rtx-4070-super-05-00-0,mdev=nvidia-525,pcie=1\n") &&
	      contains(conf, "hostpci1: 0000:09:00.0,pcie=1\n") && contains(conf, "hostpci2: mapping=mine,pcie=1\n"),
	      "nothing of a selected card in it: no line goes (rc=%d): %s / %s", rc, out, conf ? conf : "");
	free(out);
	free(conf);

	/* While VMs 401 and 404 name mappings that list every VF, Proxmox could hand any of them out at a start: attach refuses. */
	rc = vmc("attach", "403", NULL, NULL, 0, &out);
	CHECK(rc == 3 && contains(out, "is in the Proxmox resource mapping") && contains(out, "vm detach"), "a VF a used mapping lists is not given: rc=%d %s", rc, out);
	free(out);
	rc = vmc("detach", "401", NULL, NULL, 0, &out);
	free(out);
	rc = vmc("detach", "404", NULL, NULL, 0, &out);
	free(out);
	rc = vmc("attach", "403", NULL, NULL, 0, &out);
	conf = sim_text("etc/pve/qemu-server/403.conf");
	CHECK(rc == 0 && contains(conf, "hostpci0: 0000:09:00.0,pcie=1\n") && contains(conf, "hostpci1: 0000:03:00.4,mdev=nvidia-525,pcie=1\n") &&
	      !contains(conf, "args:"), "a VM with only a user hostpci line keeps it and gets the VF on the next hostpci line (rc=%d): %s", rc, conf ? conf : "");
	free(out);
	free(conf);
	rc = vmc("check", "403", NULL, NULL, 0, &out);
	CHECK(rc == 0 && contains(out, "OK VM 403"), "after the attach the VM checks clean: %s", out);
	free(out);

	/* A mapping without mdev= is replaced by a VF of its card with mdev=, in one write; the deleted slot is not set in that write. */
	pve_vm("406", "machine: q35\nhostpci0: mapping=geforce-sriov-rtx-3080-03-00-0,pcie=1\n");
	sim_remove("sim.log");
	rc = vmc("attach", "406", NULL, NULL, 0, &out);
	conf = sim_text("etc/pve/qemu-server/406.conf");
	log = sim_text("sim.log");
	CHECK(rc == 0 && contains(out, "VM 406: removing hostpci0 (the mapping geforce-sriov-rtx-3080-03-00-0 without mdev=)") && !contains(conf, "mapping=") &&
	      contains(conf, "hostpci1: 0000:03:00.5,mdev=nvidia-525,pcie=1\n") && count_of(log, "R qm set") == 1 && contains(log, "--delete hostpci0"),
	      "attach replaces a mapping without mdev= (rc=%d): %s / %s", rc, out, conf ? conf : "");
	free(out);
	free(conf);
	free(log);
}

static void lv_xml(const char *name, const char *vf_fn, const char *managed, int override)
{
	char rel[96], text[4096];

	snprintf(rel, sizeof(rel), "etc/libvirt/qemu/%s.xml", name);
	snprintf(text, sizeof(text),
		 "<domain type='kvm'>\n  <name>%s</name>\n  <os>\n    <type arch='x86_64' machine='pc-q35-8.2'>hvm</type>\n    <loader readonly='yes' type='pflash'>/usr/share/OVMF/OVMF_CODE.fd</loader>\n  </os>\n"
		 "  <devices>\n    <disk type='file' device='disk'/>\n    <hostdev mode='subsystem' type='pci' managed='%s'>\n      <source>\n"
		 "        <address domain='0x0000' bus='0x03' slot='0x00' function='0x%s'/>\n      </source>\n%s    </hostdev>\n  </devices>\n</domain>\n",
		 name, managed, vf_fn, override ? "      <alias name='ua-gs-0000-03-00-4'/>\n" : "");
	sim_writef(rel, text);
}

/*
 * The same attachment through every manager gives the same verdict: the poisoned forms (Proxmox plain hostpci, libvirt
 * managed='yes') are errors, the supported forms have none. Detects a backend parser that reads one of the poisoned forms as fine.
 */
static void test_vm_libvirt(void)
{
	char root[GS_PATH_MAX], *out, *before, *after, backup[GS_PATH_MAX];
	unsigned int nb;
	int rc;

	pve_host("vlv", root, sizeof(root));
	pve_vm("350", "machine: q35\nhostpci0: 0000:03:00.4,pcie=1\n");
	lv_xml("bad", "5", "yes", 0);
	lv_xml("good", "6", "no", 0);
	sim_writef("etc/libvirt/qemu/nova.xml", "<domain type='kvm'>\n  <name>nova</name>\n  <metadata><nova:instance xmlns:nova='x'/></metadata>\n  <devices>\n  </devices>\n</domain>\n");
	rc = vmc("check", "350", NULL, NULL, 0, &out);
	CHECK(rc == 1 && contains(out, "ERROR"), "proxmox plain hostpci: error: %s", out);
	free(out);
	rc = vmc("check", "bad", NULL, NULL, 0, &out);
	CHECK(rc == 1 && contains(out, "ERROR libvirt domain bad has <hostdev managed='yes'> for VF 0000:03:00.5. libvirt then binds the VF to vfio-pci"),
	      "libvirt managed='yes': error: %s", out);
	free(out);
	rc = vmc("check", "good", NULL, NULL, 0, &out);
	/* Live migration follows NVIDIA and QEMU (D147): a hostdev without an enable-migration override is no finding. Detects the old note coming back. */
	CHECK(rc == 0 && !contains(out, "ERROR") && !contains(out, "enable-migration") && contains(out, "no problem found"),
	      "libvirt managed='no' without an override: no finding: %s", out);
	free(out);

	/* attach to an empty domain, then detach: the definition is the same bytes again, and a backup and the restore command exist. */
	sim_writef("etc/libvirt/qemu/empty.xml", "<domain type='kvm'>\n  <name>empty</name>\n  <os>\n    <type arch='x86_64' machine='pc-q35-8.2'>hvm</type>\n  </os>\n  <devices>\n    <disk type='file'/>\n  </devices>\n</domain>\n");
	before = sim_text("etc/libvirt/qemu/empty.xml");
	rc = vmc("attach", "empty", NULL, NULL, 0, &out);
	after = sim_text("etc/libvirt/qemu/empty.xml");
	backups(backup, sizeof(backup), &nb);
	CHECK(rc == 0 && contains(out, "domain empty: adding VF 0000:03:00.7 as an unmanaged hostdev") && contains(out, "restore: virsh define ") && nb == 1,
	      "libvirt attach: rc=%d backups=%u %s", rc, nb, out);
	/* Detects attach forcing migration off again: the hostdev and its alias are there, and no qemu: override or namespace. */
	CHECK(contains(after, "<hostdev mode='subsystem' type='pci' managed='no'>") && contains(after, "function='0x7'") &&
	      contains(after, "<alias name='ua-gs-0000-03-00-7'/>") && !contains(after, "qemu:") && contains(after, "<disk type='file'/>"),
	      "the hostdev and its alias are there, and no override: %s", after);
	free(out);
	{
		char *saved = backup[0] ? slurp(backup) : NULL;

		CHECK(same_text(saved, before), "the backup is the definition as it was");
		free(saved);
	}
	/* A second plain attach changes nothing and says no other VF is free; the definition stays as the first attach wrote it. */
	rc = vmc("attach", "empty", NULL, NULL, 0, &out);
	CHECK(rc == 0 && contains(out, "domain empty already has VF 0000:03:00.7 of 0000:03:00.0; nothing changed. No other VF of 0000:03:00.0 is free now"),
	      "a second attach writes nothing: %s", out);
	free(out);
	rc = vmc("detach", "empty", NULL, NULL, 0, &out);
	free(after);
	after = sim_text("etc/libvirt/qemu/empty.xml");
	CHECK(rc == 0 && same_text(before, after), "attach then detach gives the definition back byte for byte: rc=%d\n%s\n---\n%s", rc, after, before);
	free(out);
	free(before);
	free(after);

	/* managed='yes': attach corrects that one attribute and nothing else. */
	before = sim_text("etc/libvirt/qemu/bad.xml");
	rc = vmc("attach", "bad", NULL, NULL, 0, &out);
	after = sim_text("etc/libvirt/qemu/bad.xml");
	CHECK(rc == 0 && contains(after, "managed='no'") && !contains(after, "managed='yes'") && strlen(after) + 1 == strlen(before), "only managed='yes' became managed='no': rc=%d %s", rc, out);
	free(out);
	free(before);
	free(after);

	/* Refusals: a domain another platform owns, a running domain, a failed define. */
	sim_remove("sim.log");
	rc = vmc("attach", "nova", NULL, NULL, 0, &out);
	CHECK(rc == 3 && contains(out, "managed by another platform") && !sim_text("sim.log"), "an OpenStack Nova domain: refused, nothing run: rc=%d", rc);
	free(out);
	sim_writef("run/libvirt/qemu/good.pid", "4600\n");
	sim_writef("proc/4600/cmdline", "qemu-system-x86_64");
	{
		char p[GS_PATH_MAX];
		static const char cmd[] = "/usr/bin/qemu-system-x86_64\0-name\0guest=good,debug-threads=on\0";

		gs_pathf(p, sizeof(p), "%s/proc/4600/cmdline", sim.root);
		write_bin(p, cmd, sizeof(cmd));
	}
	rc = vmc("detach", "good", NULL, NULL, 0, &out);
	CHECK(rc == 3 && contains(out, "the VM is running; stop it first") && !sim_text("sim.log"), "a running domain: refused, nothing run: rc=%d %s", rc, out);
	free(out);

	/* A domain that is not q35 is refused before anything is written, like a Proxmox VM; a failed define prints no restore command. */
	sim_writef("etc/libvirt/qemu/pcdom.xml", "<domain type='kvm'>\n  <name>pcdom</name>\n  <os>\n    <type arch='x86_64' machine='pc-i440fx-8.0'>hvm</type>\n  </os>\n"
		   "  <devices>\n  </devices>\n</domain>\n");
	sim_remove("sim.log");
	rc = vmc("attach", "pcdom", NULL, NULL, 0, &out);
	CHECK(rc == 3 && contains(out, "not a q35 machine") && contains(out, "`virsh edit pcdom`") && !sim_text("sim.log"),
	      "a domain that is not q35: refused with the fix, no virsh run (rc=%d): %s", rc, out);
	free(out);
	sim_writef("etc/libvirt/qemu/fail1.xml", "<domain type='kvm'>\n  <name>fail1</name>\n  <os>\n    <type arch='x86_64' machine='pc-q35-8.2'>hvm</type>\n  </os>\n"
		   "  <devices>\n  </devices>\n</domain>\n");
	mgr_fail = 1;
	rc = vmc("attach", "fail1", NULL, NULL, 0, &out);
	mgr_fail = 0;
	CHECK(rc == 1 && contains(out, "`virsh define` refused") && !contains(out, "restore:") && contains(out, "The unused backup is kept at "),
	      "virsh define fails: no restore command, the backup is named (rc=%d): %s", rc, out);
	free(out);
}

/*
 * list, attach and detach of Proxmox VMs, print-only and the plain QEMU process. Detects: an editor that changes more than one line or
 * writes without a backup, a second attach that writes again, a running VM edited, a mapping VM shown as holding every VF.
 */
static void test_vm_list_attach(void)
{
	char root[GS_PATH_MAX], *out, *before, *after, backup[GS_PATH_MAX], *log;
	unsigned int nb;
	int rc;

	pve_host("vla", root, sizeof(root));
	card_mapping();
	pve_vm("203", "name: win\nmachine: q35\nbios: ovmf\nostype: win11\nhostpci0: mapping=geforce-sriov-rtx-3080-03-00-0,mdev=nvidia-525,pcie=1\n");
	pve_vm("210", "name: lin\nmachine: q35\nhostpci0: 0000:03:00.4,pcie=1,mdev=nvidia-525\nhostpci1: 0000:09:00.0\n");
	sim_writef("var/run/qemu-server/210.pid", "4210\n");
	{
		char p[GS_PATH_MAX];
		static const char c210[] = "/usr/bin/kvm\0-id\0" "210\0-device\0vfio-pci,host=0000:03:00.4,id=hostpci0\0";
		static const char cq[] = "/usr/bin/qemu-system-x86_64\0-device\0vfio-pci,host=0000:03:00.7,bus=rp1,rombar=0\0";

		gs_pathf(p, sizeof(p), "%s/proc/4210/cmdline", sim.root);
		write_bin(p, c210, sizeof(c210));
		gs_pathf(p, sizeof(p), "%s/proc/4412/cmdline", sim.root);
		write_bin(p, cq, sizeof(cq));
	}
	lv_xml("ubuntu-t", "5", "no", 1);
	rc = vmc("list", NULL, NULL, NULL, 0, &out);
	CHECK(rc == 0 && contains(out, "proxmox  203 win") && contains(out, "stopped   0000:03:00.0  (any, mapping)") && contains(out, "mapping geforce-sriov-rtx-3080-03-00-0") &&
	      contains(out, "proxmox  210 lin") && contains(out, "running   0000:03:00.0  0000:03:00.4") && contains(out, "hostpci mdev=nvidia-525") &&
	      contains(out, "libvirt  ubuntu-t") && contains(out, "hostdev managed=no") && contains(out, "qemu     pid 4412") && contains(out, "-device vfio-pci") &&
	      contains(out, "0000:03:00.0 free VFs: 0000:03:00.6\n"),
	      "list over three managers, the free VF is the one nobody names: rc=%d\n%s", rc, out);
	free(out);

	/* attach --print writes nothing and runs nothing; the Proxmox line is Proxmox's own hostpci form with mdev=, never an args line. It names the
	 * VF an attach would take: the free .6, not the card's first VF .4, which VM 210 holds. */
	rc = vmc("attach", "203", NULL, NULL, 1, &out);
	backups(backup, sizeof(backup), &nb);
	CHECK(rc == 0 && contains(out, "qm set <vmid> --hostpci0 0000:03:00.6,mdev=nvidia-525,pcie=1\n") && contains(out, "Always with mdev=") &&
	      contains(out, "Proxmox gives VF 0000:03:00.6 vGPU type 525 when the VM starts") && !contains(out, "0000:03:00.4") && !contains(out, "--args") &&
	      nb == 0 && !sim_text("sim.log"),
	      "--print: the lines for the free VF, no backup, no command: %s", out);
	free(out);
	rc = vmc("attach", NULL, NULL, "0000:03:00.6", 1, &out);
	CHECK(rc == 0 && contains(out, "qm set <vmid> --hostpci0 0000:03:00.6,mdev=nvidia-525,pcie=1") && contains(out, "<hostdev mode='subsystem'") && contains(out, "function='0x6'") &&
	      contains(out, "-device vfio-pci,host=0000:03:00.6") && !contains(out, "enable-migration") && !contains(out, "qemu:override"),
	      "--print with no VM: every manager's lines and the plain QEMU lines, the VF named, no migration override: %s", out);
	free(out);
	rc = vmc("attach", NULL, NULL, NULL, 1, &out);
	CHECK(rc == 0 && contains(out, "qm set <vmid> --hostpci0 0000:03:00.6,mdev=nvidia-525,pcie=1") && contains(out, "-device vfio-pci,host=0000:03:00.6") &&
	      !contains(out, "0000:03:00.4"),
	      "--print with no VM and no --vf: the lines name the free VF, the plain QEMU lines too: %s", out);
	free(out);

	/* VM 203 names the card's mapping, so Proxmox may give it any VF at its start: attach refuses until VM 203 has a VF of its own. */
	pve_vm("220", "name: new\nmachine: q35\nbios: ovmf\nscsi0: local:vm-220-disk-0\n");
	before = sim_text("etc/pve/qemu-server/220.conf");
	sim_remove("sim.log");
	rc = vmc("attach", "220", NULL, NULL, 0, &out);
	log = sim_text("sim.log");
	CHECK(rc == 3 && contains(out, "is in the Proxmox resource mapping geforce-sriov-rtx-3080-03-00-0 (Datacenter > Resource Mappings), which VM 203 uses") && !contains(log, "R qm"),
	      "a VF in a used mapping is not given: rc=%d %s", rc, out);
	free(out);
	free(log);
	rc = vmc("detach", "203", NULL, NULL, 0, &out);
	CHECK(rc == 0 && contains(out, "VM 203: removing hostpci0"), "detach of the mapping line: %s", out);
	free(out);

	/* A stopped Proxmox VM gets the free VF as a hostpci line with mdev=: one write with the digest, a backup of the VM as it was, no type write. */
	sim_remove("sim.log");
	backups(backup, sizeof(backup), &nb);
	rc = vmc("attach", "220", NULL, NULL, 0, &out);
	after = sim_text("etc/pve/qemu-server/220.conf");
	log = sim_text("sim.log");
	{
		unsigned int nb2;
		char want[1024];

		backups(backup, sizeof(backup), &nb2);
		CHECK(rc == 0 && contains(out, "VM 220: adding VF 0000:03:00.6 (vGPU type 525): hostpci0: 0000:03:00.6,mdev=nvidia-525,pcie=1") && contains(out, "restore: cp ") &&
		      nb2 == nb + 1 && !contains(out, "echo 525 > nvidia/current_vgpu_type"), "attach: rc=%d backups=%u %s", rc, nb2, out);
		snprintf(want, sizeof(want), "%shostpci0: 0000:03:00.6,mdev=nvidia-525,pcie=1\n", before);
		CHECK(same_text(after, want), "exactly the hostpci line was added: %s", after);
		CHECK(count_of(log, "R qm set") == 1 && contains(log, "R qm set 220 --hostpci0 0000:03:00.6,mdev=nvidia-525,pcie=1 --digest "), "one write, with the digest: %s",
		      log ? log : "");
	}
	free(log);
	free(out);

	/* A second attach changes nothing and runs nothing (setup and scripts run it again), with --vf of the VF the VM has or without --vf. */
	sim_remove("sim.log");
	rc = vmc("attach", "220", NULL, "0000:03:00.6", 0, &out);
	CHECK(rc == 0 && contains(out, "VM 220 already has VF 0000:03:00.6 of 0000:03:00.0; nothing changed") && !sim_text("sim.log"), "idempotent: no command: %s", out);
	free(out);
	rc = vmc("attach", "220", NULL, NULL, 0, &out);
	CHECK(rc == 0 && contains(out, "VM 220 already has VF 0000:03:00.6 of 0000:03:00.0; nothing changed. No other VF of 0000:03:00.0 is free now") &&
	      !sim_text("sim.log"), "a plain second attach: nothing changed, nothing run (rc=%d): %s", rc, out);
	free(out);

	/* detach takes the devices away and nothing else: the bytes of the start are back. */
	rc = vmc("detach", "220", NULL, NULL, 0, &out);
	free(after);
	after = sim_text("etc/pve/qemu-server/220.conf");
	CHECK(rc == 0 && contains(out, "VM 220: removing hostpci0") && same_text(before, after), "attach then detach: the VM definition is as it began: rc=%d\n%s", rc, after);
	/* NVIDIA's default (D147): the type goes with the last VM that names the VF. Detects a detach that keeps the VF's memory held. */
	{
		char *t = sim_text("bus/pci/devices/0000:03:00.6/nvidia/current_vgpu_type");

		CHECK(t && !strncmp(t, "0", 1) && contains(out, "0000:03:00.6: echo 0 > nvidia/current_vgpu_type (it had type 525)"),
		      "detach writes type 0 to the VF no other VM names: %s / %s", t ? t : "(none)", out);
		free(t);
	}
	free(out);
	free(before);
	free(after);

	/* detach leaves a device that is not ours. */
	pve_vm("221", "machine: q35\nhostpci0: 0000:09:00.0\nhostpci1: 0000:03:00.5,pcie=1\n");
	rc = vmc("detach", "221", NULL, NULL, 0, &out);
	after = sim_text("etc/pve/qemu-server/221.conf");
	CHECK(rc == 0 && contains(after, "hostpci0: 0000:09:00.0\n") && !contains(after, "hostpci1"), "only the device of ours is removed: %s", after);
	free(out);
	free(after);

	/* Refusals write and run nothing: a running VM, a VM without q35, a plain QEMU process, an unknown VM. */
	sim_remove("sim.log");
	rc = vmc("attach", "210", NULL, NULL, 0, &out);
	CHECK(rc == 3 && contains(out, "the VM is running; stop it first") && !sim_text("sim.log"), "a running VM is refused, no command: %s", out);
	free(out);
	pve_vm("222", "name: old\nscsi0: x\n");
	rc = vmc("attach", "222", NULL, NULL, 0, &out);
	CHECK(rc == 3 && contains(out, "not a q35 machine") && !sim_text("sim.log"), "no q35: refused with the fix: %s", out);
	free(out);
	rc = vmc("attach", "pid 4412", NULL, NULL, 0, &out);
	CHECK(rc == 3 && contains(out, "a plain QEMU process has no definition to change") && contains(out, "-device vfio-pci,host=0000:03:00.") && !sim_text("sim.log"),
	      "a plain QEMU process: refused with the reason, nothing run: rc=%d %s", rc, out);
	free(out);
	rc = vmc("attach", "nope", NULL, NULL, 0, &out);
	CHECK(rc == 3 && !sim_text("sim.log"), "an unknown VM: refused");
	free(out);
	mgr_fail = 1;
	pve_vm("223", "machine: q35\n");
	rc = vmc("attach", "223", NULL, NULL, 0, &out);
	after = sim_text("etc/pve/qemu-server/223.conf");
	CHECK(rc == 1 && contains(out, "failed, so Proxmox kept the VM definition as it was") && !contains(out, "restore:") && contains(out, "The unused backup is kept at ") &&
	      same_text(after, "machine: q35\n"), "qm fails: said, the definition untouched, no restore command, the backup named: %s", out);
	free(out);
	free(after);
	mgr_fail = 0;
}

/*
 * The VF an attach chooses is one that no VM of any manager names or holds (property over random fixtures); with every VF named, the
 * attach is refused and writes nothing. Detects: two VMs given one VF.
 */
static void test_vm_attach_property(void)
{
	char root[GS_PATH_MAX], *out;
	unsigned int bad = 0, runs = 0;

	pve_host("vap", root, sizeof(root));
	/* no mapping here: direct VF attachments */
	for (unsigned int it = 0; it < 120; it++) {
		unsigned int used = 0;
		char *conf;
		int rc;
		char want[GS_BDF_STR_SIZE] = "";

		for (unsigned int k = 0; k < 4; k++) {
			char id[8], text[256];
			unsigned int form = lcg() % 4;

			snprintf(id, sizeof(id), "40%u", k);
			sim_remove("etc/pve/qemu-server/400.conf");
			sim_remove("etc/pve/qemu-server/401.conf");
			sim_remove("etc/pve/qemu-server/402.conf");
			sim_remove("etc/pve/qemu-server/403.conf");
			(void)form;
			(void)text;
		}
		for (unsigned int k = 0; k < 4; k++) {
			char id[8], text[256];
			unsigned int form = lcg() % 4, vfn = 4 + k;

			if (lcg() % 2)
				continue;
			snprintf(id, sizeof(id), "40%u", k);
			if (form == 0)
				snprintf(text, sizeof(text), "machine: q35\nhostpci0: 0000:03:00.%u,pcie=1,mdev=nvidia-525\n", vfn);
			else if (form == 1)
				snprintf(text, sizeof(text), "machine: q35\nargs: -device vfio-pci,host=0000:03:00.%u\n", vfn);
			else if (form == 2)
				snprintf(text, sizeof(text), "machine: q35\nhostpci0: 03:00.%u,driver=keep\n", vfn);
			else
				snprintf(text, sizeof(text), "machine: q35\nhostpci0: host=0000:03:00.%u,mdev=nvidia-525,pcie=1\n", vfn);
			pve_vm(id, text);
			used |= 1u << k;
		}
		pve_vm("450", "machine: q35\n");
		rc = vmc("attach", "450", NULL, NULL, 0, &out);
		conf = sim_text("etc/pve/qemu-server/450.conf");
		runs++;
		if (used == 0xf) {
			bad += rc != 3 || contains(conf, "args:") || contains(conf, "hostpci");
		} else {
			const char *p = conf ? strstr(conf, "hostpci0: 0000:03:00.") : NULL;
			unsigned int vfn = p ? (unsigned int)(p[strlen("hostpci0: 0000:03:00.")] - '0') : 0;

			snprintf(want, sizeof(want), "%u", vfn);
			bad += rc != 0 || vfn < 4 || vfn > 7 || (used & (1u << (vfn - 4))) || !contains(conf, ",mdev=nvidia-525,pcie=1\n");
		}
		free(conf);
		free(out);
	}
	CHECK(bad == 0, "%u of %u random attaches took a VF another VM names, or wrote with none free", bad, runs);
}

/* attach or detach of VM ref, then: the exit status, and whether the VM's file is byte for byte what it was and no qm write ran. */
static int untouched(const char *sub, const char *ref, const char *vf, int *rc, char **out)
{
	char rel[96], *before, *after, *log;
	int same;

	snprintf(rel, sizeof(rel), "etc/pve/qemu-server/%s.conf", ref);
	before = sim_text(rel);
	sim_remove("sim.log");
	*rc = vmc(sub, ref, NULL, vf, 0, out);
	after = sim_text(rel);
	log = sim_text("sim.log");
	same = same_text(before, after) && !contains(log, "R qm");
	free(before);
	free(after);
	free(log);
	return same;
}

/*
 * The args line of a Proxmox VM holds the user's own arguments: attach writes the VF as a hostpci line and leaves them alone, and a VF
 * the user gives through args: is refused by attach and detach, which do not edit that line. Each write is one `qm set` with the digest
 * read before it. Pending changes, a template and a configuration that changes while it is read are refused before any write.
 * Detects: a writer that rewrites the user's arguments, a write without the digest guard, and an edit of a device in args:.
 */
static void test_vm_args_attach(void)
{
	static const char base[] = "name: keep\nmachine: q35\nargs: -uuid 2a46abe5-8212-465b-b1e0-1f86e46e22bf -smbios type=1,serial=S1\n"
				   "scsi0: local:vm-460-disk-0\n[snap1]\nargs: -cpu old\n";
	char root[GS_PATH_MAX], *out, *after, *log;
	int rc;

	pve_host("vaa", root, sizeof(root));
	pve_vm("460", base);
	sim_remove("sim.log");
	rc = vmc("attach", "460", NULL, "0000:03:00.4", 0, &out);
	after = sim_text("etc/pve/qemu-server/460.conf");
	log = sim_text("sim.log");
	CHECK(rc == 0 && contains(after, "args: -uuid 2a46abe5-8212-465b-b1e0-1f86e46e22bf -smbios type=1,serial=S1\n") &&
	      contains(after, "hostpci0: 0000:03:00.4,mdev=nvidia-525,pcie=1\n") && contains(after, "[snap1]\nargs: -cpu old\n") &&
	      count_of(log, "R qm set") == 1 && contains(log, " --digest ") && !contains(log, "--args"),
	      "attach keeps the user's arguments and adds the hostpci line, in one write with the digest (rc=%d): %s / %s", rc, after ? after : "", log ? log : "");
	free(out);
	free(after);
	free(log);
	rc = vmc("check", "460", NULL, NULL, 0, &out);
	CHECK(rc == 0 && contains(out, "OK VM 460"), "the written form checks clean: %s", out);
	free(out);
	rc = vmc("detach", "460", NULL, NULL, 0, &out);
	after = sim_text("etc/pve/qemu-server/460.conf");
	CHECK(rc == 0 && same_text(after, base), "detach gives the VM back as it was: rc=%d\n%s", rc, after ? after : "");
	free(out);
	free(after);

	pve_vm("462", "machine: q35\nargs: -device vfio-pci,host=0000:03:00.6\n");
	CHECK(untouched("attach", "462", NULL, &rc, &out) && rc == 3 && contains(out, "VM 462 gives VF 0000:03:00.6 through its args: line, which this command does not edit"),
	      "attach with a VF in args: refused, nothing written: %s", out);
	free(out);
	CHECK(untouched("detach", "462", NULL, &rc, &out) && rc == 3 && contains(out, "Remove that device from the args: line by hand"),
	      "detach with a VF in args: refused, nothing written: %s", out);
	free(out);
	pve_vm("464", "machine: q35\n[PENDING]\nargs: -x\n");
	CHECK(untouched("attach", "464", NULL, &rc, &out) && rc == 3 && contains(out, "not applied yet"), "pending changes: refused: %s", out);
	free(out);
	pve_vm("465", "machine: q35\ntemplate: 1\n");
	CHECK(untouched("attach", "465", NULL, &rc, &out) && rc == 3 && contains(out, "it is a template"), "a template: refused: %s", out);
	free(out);

	/* The configuration changes between the two digest reads: refused before any write. */
	pve_vm("466", "machine: q35\n");
	pvesh_race = 1;
	sim_remove("sim.log");
	rc = vmc("attach", "466", NULL, NULL, 0, &out);
	log = sim_text("sim.log");
	CHECK(rc == 3 && contains(out, "changed while it was read") && !contains(log, "R qm"), "a change during the read: refused, nothing written: %s", out);
	free(out);
	free(log);
	/* It changes after both reads: the write carries the old digest, and the manager refuses it. */
	pve_vm("466", "machine: q35\n");
	pvesh_race = 2;
	rc = vmc("attach", "466", NULL, NULL, 0, &out);
	after = sim_text("etc/pve/qemu-server/466.conf");
	CHECK(rc == 1 && contains(out, "failed, so Proxmox kept the VM definition as it was") && !contains(after, "hostpci"),
	      "a change after the read: the digest makes the write fail (rc=%d): %s", rc, out);
	free(out);
	free(after);
	pvesh_race = 0;
}

/*
 * One generator, one reader: the devices gs_vm_args_pair writes (the plain QEMU lines, and the Proxmox args form of earlier versions) read
 * back as one SR-IOV attachment of that VF behind its own root port, with QEMU's default ROM bar (D144: no rombar=0), and the root port's
 * slot is never 0; a devfn whose slot would wrap past 8 bits is refused. The root ports of one VM are numbered in order, eight to a slot
 * from 0x10, function 0 with multifunction=on, so VFs of two GPUs with the same devfn and 16 VFs of one VM never share a place. The
 * printed Proxmox line is Proxmox's own hostpci form with mdev=. Detects: a generator and parser that drift apart, rombar=0 written
 * again, a place taken from the VF's address (two GPUs collide), and the args form printed for Proxmox again.
 */
static void test_vm_args_pair(void)
{
	static const char *const vfs[] = { "0000:03:00.4", "0000:81:1f.6", "0001:00:00.1" };
	static const unsigned int ports[] = { 0, 7, 9 };
	/* The root port's place on pcie.0 is explicit: never QEMU's default VGA at slot 1 nor ICH9 at 0x1f. */
	static const char *const slots[] = { "bus=pcie.0,addr=0x10,multifunction=on,chassis=3,slot=5 ", "bus=pcie.0,addr=0x10.0x7,chassis=129,slot=255 ",
					     "bus=pcie.0,addr=0x11.0x1,chassis=0,slot=2 " };
	char pair[512], conf[700], rel[96], unread[GS_PATH_MAX], text[4096];
	struct gs_vm *vms = NULL;
	struct gs_vm_card c;
	unsigned int nvm = 0;

	vm_root("vm-pair");
	for (unsigned int k = 0; k < 3; k++) {
		CHECK(gs_vm_args_pair(vfs[k], ports[k], pair, sizeof(pair)) == 0 && contains(pair, slots[k]) && !contains(pair, "rombar"), "%s: %s", vfs[k], pair);
		snprintf(conf, sizeof(conf), "machine: q35\nargs: -uuid u %s\n", pair);
		snprintf(rel, sizeof(rel), "etc/pve/qemu-server/70%u.conf", k);
		vm_file(rel, conf);
	}
	gs_vm_list(vroot, &vms, &nvm, unread, sizeof(unread));
	CHECK(nvm == 3, "three VMs read: %u", nvm);
	for (unsigned int i = 0; i < nvm; i++) {
		const struct gs_vm_attach *a = &vms[i].at[0];
		unsigned int k = (unsigned int)(vms[i].ref[2] - '0');

		CHECK(k < 3 && vms[i].nat == 1 && a->form == GS_VF_ARGS && !strcmp(a->vf, vfs[k]) && a->root_port,
		      "VM %s reads back one SR-IOV attachment of %s behind a root port", vms[i].ref, k < 3 ? vfs[k] : "?");
	}
	free(vms);
	CHECK(gs_vm_args_pair("0000:03:1f.7", 0, pair, sizeof(pair)) == -1, "devfn 0xff: its slot would wrap to 0, refused");
	CHECK(gs_vm_args_pair("0000:03:00.4", 0, pair, 16) == -1, "a buffer too small: refused");
	CHECK(gs_vm_args_pair("0000:03:00.4", 119, pair, sizeof(pair)) == 0 && contains(pair, "addr=0x1e.0x7,"), "port 119: the last place, 0x1e.0x7: %s", pair);
	CHECK(gs_vm_args_pair("0000:03:00.4", 120, pair, sizeof(pair)) == -1, "port 120: past ICH9's slot 0x1f, refused");
	{
		/* Two GPUs, the same devfn, in one VM; and 16 VFs of one VM: every place differs. */
		char seen[16][24];

		for (unsigned int p = 0; p < 16; p++) {
			char vf[GS_BDF_STR_SIZE];
			const char *at, *end;

			snprintf(vf, sizeof(vf), "0000:%02x:00.4", 3 + p % 2);
			gs_vm_args_pair(vf, p, pair, sizeof(pair));
			at = strstr(pair, "addr=");
			end = at ? strstr(at, ",chassis") : NULL;
			snprintf(seen[p], sizeof(seen[p]), "%.*s", at && end ? (int)(end - at) : 0, at ? at : "");
			for (unsigned int q = 0; q < p; q++)
				CHECK(strcmp(seen[p], seen[q]), "port %u and port %u share %s", p, q, seen[p]);
		}
	}
	memset(&c, 0, sizeof(c));
	gs_addr_parse("0000:03:00.0", &c.pf);
	gs_addr_parse("0000:03:00.4", &c.vf[0]);
	c.nvf = 1;
	c.type = c.vf_type[0] = 525;
	gs_vm_attach_text(GS_HV_PROXMOX, &c, NULL, 0, text, sizeof(text));
	/* Detects text that still says activate types the VF: Proxmox sets the type at the start (D165). */
	CHECK(contains(text, "qm set <vmid> --hostpci0 0000:03:00.4,mdev=nvidia-525,pcie=1\n") && !contains(text, "--args") &&
	      contains(text, "Proxmox gives VF 0000:03:00.4 vGPU type 525 when the VM starts and takes it back when the VM stops"),
	      "the Proxmox line is hostpci with mdev=: %s", text);
	c.keeper = 1;
	gs_vm_attach_text(GS_HV_PROXMOX, &c, NULL, 0, text, sizeof(text));
	CHECK(contains(text, "0000:03:00.0 has its frame-rate cap off, so geforce-sriov gives VF 0000:03:00.4 vGPU type 525 and turns the cap off before each start"),
	      "a keeper card's line says the package types the VF: %s", text);
	gs_vm_attach_text(GS_HV_QEMU, &c, NULL, 0, text, sizeof(text));
	CHECK(contains(text, "  -device pcie-root-port,id=gs-rp-0000-03-00-4,bus=pcie.0,addr=0x10,multifunction=on,chassis=3,slot=5 "
			     "-device vfio-pci,host=0000:03:00.4,id=gs-vf-0000-03-00-4,bus=gs-rp-0000-03-00-4,display=off\n") &&
	      contains(text, "This is root port 0 of the VM.") && contains(text, "that slot must be free in your command") &&
	      contains(text, "echo 525 > /sys/bus/pci/devices/0000:03:00.4/nvidia/current_vgpu_type"),
	      "the QEMU lines name the root port's place, its number, say the slot must be free, and say how to set the type: %s", text);
	gs_vm_attach_text(GS_HV_QEMU, &c, NULL, 2, text, sizeof(text));
	CHECK(contains(text, "bus=pcie.0,addr=0x10.0x2,chassis=3,slot=5 ") && contains(text, "This is root port 2 of the VM."),
	      "a VM with two VFs: the next root port is number 2, function 2 of slot 0x10: %s", text);
}

/*
 * status lists what the VMs hold wrong under "Problems with VMs:", and only then. Detects: a plain hostpci VF unseen by status, and
 * the block printed for a host whose VMs are fine.
 */
static void test_status_vm_problems(void)
{
	char root[GS_PATH_MAX], cfg[GS_PATH_MAX], *out;
	const char *status[] = { "status", "--sysfs-root", root, "--config", cfg, NULL };

	pve_host("st-vm", root, sizeof(root));
	gs_pathf(cfg, sizeof(cfg), "%s/config", root);
	writef(cfg, "bdfs=0000:03:00.0\ntype.0000:03:00.0=525\n"); /* status reads the live run directory: no type table there (D167) */
	pve_vm("501", "machine: q35\nhostpci0: 0000:03:00.5,pcie=1,mdev=nvidia-525\n");
	run_cli(&out, NULL, status);
	CHECK(!contains(out, "Problems with VMs:"), "Proxmox's own mdev= form is no problem: %s", out);
	free(out);
	pve_vm("502", "machine: q35\nhostpci0: 0000:03:00.4,pcie=1\n");
	run_cli(&out, NULL, status);
	CHECK(contains(out, "Problems with VMs:") && contains(out, "gives VF 0000:03:00.4 to Proxmox without mdev="),
	      "a plain hostpci VF is listed in status: %s", out);
	free(out);
}

/*
 * The end of setup sends the user to vm attach, which writes the attachment. Detects: a hand-written hostpci or mdev= line coming
 * back into setup's text, a relative docs/ link (it does not exist on an installed host), and --device asked of a one-GPU host.
 */
static void test_setup_closing_vm(void)
{
	char root[GS_PATH_MAX], pkg[GS_PATH_MAX], cfg[GS_PATH_MAX], *out;
	struct gs_install_opts o;

	snprintf(root, sizeof(root), "%s/close-setup", tmp);
	make_card(root, &topo_default, gpu_ampere, 0, NULL);
	sim_reset(root);
	sim_writef("proc/driver/nvidia/version", "NVRM version: NVIDIA UNIX x86_64 Kernel Module  580.159.01  Release Build\n");
	gs_pathf(pkg, sizeof(pkg), "%s/NVIDIA-Linux-x86_64-580.159.01-vgpu-kvm.run", root);
	writef(pkg, RUN_HEADER("580.159.01"));
	gs_pathf(cfg, sizeof(cfg), "%s/config", root);
	gs_pathf(setup_log, sizeof(setup_log), "%s/setup.log", root);
	writef(cfg, "bdfs=0000:03:00.0\n");
	setup_write_config = NULL;
	setup_opts(&o, pkg);
	gs_addr_parse("0000:03:00.0", &o.devices[0]);
	CHECK(run_setup(root, NULL, &o, 0, cfg, NULL, &out) == GS_EXIT_OK && contains(out, "Create a VM: "), "setup closing has the VM block: %s", out);
	{
		const char *vmb = out ? strstr(out, "Create a VM: ") : NULL;

		CHECK(vmb && contains(vmb, "q35") && contains(vmb, "  sudo geforce-sriov vm attach VM\n") && contains(vmb, "guest tools ISO") &&
		      contains(vmb, GS_DOCS_URL "vms.md#create-a-vm") && !contains(vmb, "hostpci") && !contains(vmb, "mdev=") &&
		      !contains(vmb, "--device ADDRESS") && !contains(out, "docs/installation.md"),
		      "setup closing names the VM steps: %s", vmb ? vmb : "");
	}
	free(out);
}

/* A symlink as `systemctl enable` makes it: etc/systemd/system/multi-user.target.wants/UNIT. */
static void enable_unit_link(const char *root, const char *unit)
{
	char dir[GS_PATH_MAX], p[GS_PATH_MAX];

	gs_pathf(dir, sizeof(dir), "%s/etc/systemd/system/multi-user.target.wants", root);
	gs_mkdir_p(dir, 0755);
	gs_pathf(p, sizeof(p), "%s/%s", dir, unit);
	link_to("/usr/lib/systemd/system/pve-nvidia-sriov@.service", p);
}

/* The `check` command on the simulated host: its report, then the note for an enabled pve-nvidia-sriov@ unit. */
static int check_note_host(void)
{
	struct gs_host h = sim_host();

	return gs_check_command(&h, &check_cfg, &check_opts);
}

static struct gs_diag_opts sr_status_opts;
static int sr_status_host(void)
{
	return gs_cmd_status(&sr_status_opts);
}

/*
 * Proxmox's pve-nvidia-sriov@ unit, enabled by a user, runs sriov-manage at boot before the package sets the VF count. check, status and
 * setup say so and name the command that turns it off; none of them enables, disables or masks a unit. The command layer is asked for
 * the template, @ALL and the instance of each selected card; a link in a .wants directory names an instance of any device. Detects:
 * an enabled instance nobody mentions, the note printed with no instance enabled, a disabled or masked unit taken as enabled, and the
 * package changing a unit.
 */
static void test_pve_sriov(void)
{
	static const struct { const char *unit, *words; } units[] = {
		{ "pve-nvidia-sriov@ALL.service", "on every NVIDIA card, selected or not" },
		{ "pve-nvidia-sriov@0000:03:00.0.service", "on the card it names" },
		{ "pve-nvidia-sriov@.service", "on the card it names" },
	};
	char root[GS_PATH_MAX], cfg[GS_PATH_MAX], names[8][GS_PVE_SRIOV_NAME], want[256], *out, *log;
	struct gs_install_opts o;
	struct gs_host h;

	/* The command layer: nothing enabled, then each unit alone, through `systemctl is-enabled`. */
	ready_host("sr-check", "525", root, sizeof(root));
	CHECK(run_host(check_note_host, &out) == GS_EXIT_OK && !contains(out, "pve-nvidia-sriov"), "no unit enabled, nothing said: %s", out);
	free(out);
	for (size_t k = 0; k < sizeof(units) / sizeof(units[0]); k++) {
		snprintf(want, sizeof(want), "%s\n", units[k].unit);
		sim_writef("sim.units", want);
		sim_remove("sim.log");
		snprintf(want, sizeof(want), "WARN %s is enabled. It is Proxmox's unit: at boot it runs NVIDIA's sriov-manage", units[k].unit);
		CHECK(run_host(check_note_host, &out) == GS_EXIT_OK && contains(out, want) && contains(out, units[k].words) &&
		      contains(out, "To turn it off, run:\n    systemctl disable --now ") && contains(out, units[k].unit) &&
		      contains(out, "geforce-sriov never changes Proxmox's units."), "%s: said, exit unchanged: %s", units[k].unit, out);
		free(out);
		log = sim_text("sim.log");
		CHECK(contains(log, "R systemctl is-enabled pve-nvidia-sriov@ALL.service") && !contains(log, "systemctl enable") &&
		      !contains(log, "systemctl disable") && !contains(log, "systemctl mask"), "%s: the unit was asked, never changed: %s", units[k].unit, log ? log : "");
		free(log);
	}
	/* A state other than enabled is not enabled; an instance of a card that is not selected is not asked about. */
	sim_writef("sim.units", "pve-nvidia-sriov@0000:05:00.0.service\n");
	CHECK(run_host(check_note_host, &out) == GS_EXIT_OK && !contains(out, "pve-nvidia-sriov"), "an unselected card's instance by name only: not asked: %s", out);
	free(out);
	memset(&h, 0, sizeof(h));
	h.capture = NULL;
	h.root = root;
	CHECK(gs_pve_sriov_enabled(&h, &check_cfg, names, 8) == 0, "no command layer and no link: none");
	enable_unit_link(root, "pve-nvidia-sriov@0000:05:00.0.service");
	CHECK(gs_pve_sriov_enabled(&h, &check_cfg, names, 8) == 1 && !strcmp(names[0], "pve-nvidia-sriov@0000:05:00.0.service"),
	      "a link names an instance of any device");
	h = sim_host();
	sim_remove("sim.units");
	CHECK(gs_pve_sriov_enabled(&h, &check_cfg, names, 8) == 0, "a link whose unit is disabled is not enabled");
	sim_writef("sim.units", "pve-nvidia-sriov@0000:05:00.0.service\n");
	CHECK(gs_pve_sriov_enabled(&h, &check_cfg, names, 8) == 1, "a link whose unit is enabled counts, as asked");

	/*
	 * The same states on every surface, each through its own host's command layer: check (the sim host), status (gs_diag_opts.unit_capture) and
	 * setup (the setup host's capture). The state word decides (static, indirect and masked are not enabled whatever the exit status), a link
	 * with a disabled unit says nothing, and an enabled unit with no link is told.
	 */
	{
		static const struct { const char *units, *link, *warn; } cases[] = {
			{ "", NULL, NULL },
			{ "pve-nvidia-sriov@ALL.service\n", NULL, "pve-nvidia-sriov@ALL.service" },
			{ "", "pve-nvidia-sriov@ALL.service", NULL },
			{ "pve-nvidia-sriov@ALL.service\n", "pve-nvidia-sriov@ALL.service", "pve-nvidia-sriov@ALL.service" },
			{ "pve-nvidia-sriov@ALL.service static\n", NULL, NULL },
			{ "pve-nvidia-sriov@ALL.service indirect\n", NULL, NULL },
			{ "pve-nvidia-sriov@ALL.service masked\n", NULL, NULL },
			{ "pve-nvidia-sriov@ALL.service disabled\n", "pve-nvidia-sriov@ALL.service", NULL },
			{ "pve-nvidia-sriov@ALL.service enabled-runtime\n", NULL, "pve-nvidia-sriov@ALL.service" },
			{ "pve-nvidia-sriov@0000:03:00.0.service\n", NULL, "pve-nvidia-sriov@0000:03:00.0.service" },
			{ "pve-nvidia-sriov@.service\n", NULL, "pve-nvidia-sriov@.service" },
		};
		static const char *const surface[] = { "check", "status", "setup" };
		unsigned int serial = 0;

		for (size_t k = 0; k < sizeof(cases) / sizeof(cases[0]); k++)
			for (unsigned int s = 0; s < 3; s++) {
				char pkg[GS_PATH_MAX], lnk[GS_PATH_MAX], name[48], line[160];
				struct stat st;
				int rc;

				snprintf(name, sizeof(name), "sr-%s-%u", surface[s], serial++);
				if (s == 0) {
					ready_host(name, "525", root, sizeof(root));
				} else if (s == 1) {
					pve_host(name, root, sizeof(root));
					gs_pathf(cfg, sizeof(cfg), "%s/config", root);
					writef(cfg, "bdfs=0000:03:00.0\n");
				} else {
					snprintf(root, sizeof(root), "%s/%s", tmp, name);
					make_card(root, &topo_default, gpu_ampere, 0, NULL);
					sim_reset(root);
					sim_writef("proc/driver/nvidia/version", "NVRM version: NVIDIA UNIX x86_64 Kernel Module  580.159.01  Release Build\n");
					gs_pathf(pkg, sizeof(pkg), "%s/NVIDIA-Linux-x86_64-580.159.01-vgpu-kvm.run", root);
					writef(pkg, RUN_HEADER("580.159.01"));
					gs_pathf(cfg, sizeof(cfg), "%s/config", root);
					gs_pathf(setup_log, sizeof(setup_log), "%s/setup.log", root);
					writef(cfg, "bdfs=0000:03:00.0\n");
					setup_write_config = NULL;
					setup_opts(&o, pkg);
					gs_addr_parse("0000:03:00.0", &o.devices[0]);
				}
				sim_writef("sim.units", cases[k].units);
				if (cases[k].link)
					enable_unit_link(root, cases[k].link);
				if (s == 0) {
					rc = run_host(check_note_host, &out);
				} else if (s == 1) {
					memset(&sr_status_opts, 0, sizeof(sr_status_opts));
					sr_status_opts.sysroot = root;
					sr_status_opts.config_path = cfg;
					sr_status_opts.unit_capture = sim_capture;
					run_host(sr_status_host, &out);
					rc = 0;
				} else {
					rc = run_setup(root, NULL, &o, 0, cfg, NULL, &out);
					rc = rc == GS_EXIT_OK ? 0 : rc;
				}
				snprintf(line, sizeof(line), "WARN %s is enabled.", cases[k].warn ? cases[k].warn : "");
				CHECK(cases[k].warn ? contains(out, line) && contains(out, "systemctl disable --now ") && contains(out, "geforce-sriov never changes Proxmox's units.")
						    : !contains(out, "pve-nvidia-sriov"),
				      "%s, case %zu (units '%s', link %s): %s", surface[s], k, cases[k].units, cases[k].link ? "yes" : "no", out);
				if (s != 1)
					CHECK(rc == 0, "%s, case %zu: the exit status is not changed by the unit (rc %d)", surface[s], k, rc);
				free(out);
				if (cases[k].link) {
					gs_pathf(lnk, sizeof(lnk), "%s/etc/systemd/system/multi-user.target.wants/%s", root, cases[k].link);
					CHECK(lstat(lnk, &st) == 0 && S_ISLNK(st.st_mode), "%s, case %zu: the unit's link is as it was", surface[s], k);
				}
			}
	}
	/*
	 * activate (the boot unit's run) never asks systemd: with the unit enabled, a ready host's rerun prints no note and runs no command
	 * but the read of NVIDIA's scheduler policy.
	 */
	rerun_host("sr-activate", "525\n", "nvidia_uvm", root, sizeof(root));
	sim_writef("sim.units", "pve-nvidia-sriov@ALL.service\n");
	{
		char *trace = NULL;

		CHECK(run_host(activate_host, &out) == GS_EXIT_OK && contains(out, "Every selected VF is already configured") &&
		      !contains(out, "pve-nvidia-sriov") && (trace = sim_text("sim.log")) && strcmp(trace, "R nvidia-smi vgpu -i 0000:03:00.0 -ss\n") == 0,
		      "activate: no unit note, no command: %s", out);
		free(trace);
	}
	free(out);
}


/*
 * A host with no root reads no VM manager at all, and status never prints another command's refusal. Detects: a fixture or a test
 * host that reads the real /etc/pve, /proc or /var/run of the machine it runs on (results then depend on the machine's own VMs),
 * and the activate-style "refused, nothing changed" text reaching status when the configured card is not usable.
 */
static void test_vm_hermetic(void)
{
	struct gs_vf_user u[8];
	struct gs_vm *vms;
	struct gs_mapping *maps;
	unsigned int n, nm;
	char why[GS_PATH_MAX], root[GS_PATH_MAX], cfg[GS_PATH_MAX], *out;
	const char *status[] = { "status", "--sysfs-root", root, "--config", cfg, NULL };

	CHECK(gs_vf_users(NULL, u, 8, why, sizeof(why)) == 0 && !why[0], "a NULL root has no VM users");
	CHECK(gs_vm_list(NULL, &vms, &n, why, sizeof(why)) == 0 && n == 0 && !vms, "a NULL root lists no VM");
	CHECK(gs_mappings_read(NULL, &maps, &nm, why, sizeof(why)) == 0 && nm == 0 && !maps, "a NULL root reads no mapping file");
	CHECK(!gs_vf_type_zero_normal(NULL, "0000:03:00.4", why, sizeof(why)), "a NULL root makes no type 0 normal");
	/* a selected card that is not on the bus: status says its own line, and no refusal text of activate */
	pve_host("hm-status", root, sizeof(root));
	gs_pathf(cfg, sizeof(cfg), "%s/config", root);
	writef(cfg, "bdfs=0000:0a:00.0\n");
	run_cli(&out, NULL, status);
	CHECK(!contains(out, "refused, nothing changed"), "status prints no activate refusal for an absent card: %s", out);
	free(out);
}

/*
 * A Windows guest keeps its clock in UTC (`localtime: 0`): the Proxmox attach sets it in the same digest-protected write when ostype is
 * win* and it is not 0, detach leaves it; libvirt and the printed lines say what to add. Detects: a Windows VM attached with the host's
 * local-time clock, a second key written for a VM that has it, a Linux VM changed, detach undoing the setting.
 */
static void test_vm_clock(void)
{
	char root[GS_PATH_MAX], *out, *conf, *log;
	int rc;

	pve_host("vclk", root, sizeof(root));
	pve_vm("601", "machine: q35\nostype: win11\n");
	pve_vm("602", "machine: q35\nostype: win10\nlocaltime: 0\n");
	pve_vm("603", "machine: q35\nostype: l26\n");
	pve_vm("604", "machine: q35\nostype: win11\nlocaltime: 1\n");
	sim_remove("sim.log");
	rc = vmc("attach", "601", NULL, NULL, 0, &out);
	conf = sim_text("etc/pve/qemu-server/601.conf");
	log = sim_text("sim.log");
	CHECK(rc == 0 && contains(conf, "localtime: 0\n") && contains(conf, "hostpci0: 0000:03:00.") && count_of(log, "R qm set 601") == 1 &&
	      contains(log, " --localtime 0 --digest ") && contains(out, "setting localtime: 0"),
	      "a Windows VM gets localtime: 0 in the attach's one write (rc=%d): %s / %s", rc, conf ? conf : "", log ? log : "");
	free(out);
	free(conf);
	free(log);
	rc = vmc("detach", "601", NULL, NULL, 0, &out);
	conf = sim_text("etc/pve/qemu-server/601.conf");
	CHECK(rc == 0 && !contains(conf, "hostpci0") && contains(conf, "localtime: 0\n"), "detach removes the line and leaves the clock (rc=%d): %s", rc, conf ? conf : "");
	free(out);
	free(conf);
	sim_remove("sim.log");
	rc = vmc("attach", "602", NULL, NULL, 0, &out);
	log = sim_text("sim.log");
	CHECK(rc == 0 && !contains(log, "--localtime") && !contains(out, "localtime"), "a Windows VM with localtime: 0: the key is not written again (rc=%d): %s", rc, log ? log : "");
	free(out);
	free(log);
	rc = vmc("attach", "603", NULL, NULL, 0, &out);
	log = sim_text("sim.log");
	CHECK(rc == 0 && !contains(log, "--localtime"), "a Linux VM keeps its clock setting (rc=%d): %s", rc, log ? log : "");
	free(out);
	free(log);
	rc = vmc("attach", "604", NULL, NULL, 0, &out);
	conf = sim_text("etc/pve/qemu-server/604.conf");
	CHECK(rc == 0 && contains(conf, "localtime: 0\n") && !contains(conf, "localtime: 1"), "localtime: 1 becomes 0 (rc=%d): %s", rc, conf ? conf : "");
	free(out);
	free(conf);

	rc = vmc("attach", NULL, NULL, NULL, 1, &out);
	CHECK(rc == 0 && contains(out, "A Windows guest (ostype win*) also needs `localtime: 0`") && contains(out, "qm set <vmid> --localtime 0"),
	      "--print names the clock line of each manager: %s", out);
	free(out);

	/* libvirt: the line to add is printed; a domain that has it is not told. */
	sim_writef("etc/libvirt/qemu/wlocal.xml", "<domain type='kvm'>\n  <name>wlocal</name>\n  <metadata><libosinfo:libosinfo xmlns:libosinfo='x'><libosinfo:os id='http://microsoft.com/win/11'/></libosinfo:libosinfo></metadata>\n"
		   "  <os>\n    <type arch='x86_64' machine='pc-q35-8.2'>hvm</type>\n  </os>\n  <clock offset='localtime'/>\n  <devices>\n  </devices>\n</domain>\n");
	sim_writef("etc/libvirt/qemu/wutc.xml", "<domain type='kvm'>\n  <name>wutc</name>\n  <metadata><libosinfo:libosinfo xmlns:libosinfo='x'><libosinfo:os id='http://microsoft.com/win/11'/></libosinfo:libosinfo></metadata>\n"
		   "  <os>\n    <type arch='x86_64' machine='pc-q35-8.2'>hvm</type>\n  </os>\n  <clock offset='utc'/>\n  <devices>\n  </devices>\n</domain>\n");
	rc = vmc("attach", "wlocal", NULL, NULL, 0, &out);
	CHECK(rc == 0 && contains(out, "A Windows guest also needs its clock in UTC: add <clock offset='utc'/> to the domain (`virsh edit wlocal`)"), "libvirt: the line to add is printed (rc=%d): %s", rc, out);
	free(out);
	rc = vmc("detach", "wlocal", NULL, NULL, 0, &out);	/* the one free VF is the first domain's: free it for the second */
	free(out);
	rc = vmc("attach", "wutc", NULL, NULL, 0, &out);
	CHECK(rc == 0 && !contains(out, "clock"), "libvirt: a UTC clock is not told (rc=%d): %s", rc, out);
	free(out);
}

/*
 * `vm attach` gives a free VF the card's configured type and names that type in the line. On a keeper card (a frame-rate cap of its
 * own, D165) the package types the VF and writes the cap before the definition names it. Detects: an attach that hands a VF of another
 * size to the VM, an untyped VF refused, a definition written after a failed type write, and a type left on a VF whose definition write
 * failed.
 */
static void test_vm_attach_type(void)
{
	char root[GS_PATH_MAX], *out, *conf;
	int rc;

	pve_host("vty", root, sizeof(root));
	sim_writef("bus/pci/devices/0000:03:00.0/device", "0x2d04\n");
	config_of(&pv_cfg, "bdfs=0000:03:00.0\ntype.0000:03:00.0=1519\n");
	/* The card's type table, as activation records it: attach plans the VFs from it, as activation does. Each untyped VF offers both sizes. */
	sim_writef("run/" GS_TYPEPLAN_NAME, "0000:03:00.0 placeable 0\n0000:03:00.0 1519 2048 4 0 0\n0000:03:00.0 1521 2048 4 0 0\n");
	for (unsigned int i = 0; i < 4; i++) {
		char rel[96];

		snprintf(rel, sizeof(rel), "bus/pci/devices/0000:03:00.%u/nvidia/current_vgpu_type", 4 + i);
		sim_writef(rel, "0\n");
		snprintf(rel, sizeof(rel), "bus/pci/devices/0000:03:00.%u/nvidia/creatable_vgpu_types", 4 + i);
		sim_writef(rel, "ID    : vGPU Name\n1519  : NVIDIA RTX PRO 6000 Blackwell DC-3Q\n1521  : NVIDIA RTX PRO 6000 Blackwell DC-4Q\n");
	}
	pve_vm("630", "machine: q35\n");
	rc = vmc("attach", "630", NULL, NULL, 0, &out);
	conf = sim_text("etc/pve/qemu-server/630.conf");
	CHECK(rc == 0 && contains(conf, "hostpci0: 0000:03:00.4,mdev=nvidia-1519,pcie=1\n") && contains(out, "(vGPU type 1519)"),
	      "the configured type 1519: the first free VF, named with type 1519 (rc=%d): %s / %s", rc, out, conf ? conf : "");
	free(out);
	free(conf);

	/* A keeper card's untyped VF is the normal free VF: attach types it and writes the cap, then the definition. A VF off nvidia is never given. */
	pve_host("vty2", root, sizeof(root));
	config_of(&pv_cfg, "bdfs=0000:03:00.0\nframe_rate_cap.0000:03:00.0=off\n");
	pve_vm("632", "machine: q35\n");
	pve_vm("633", "machine: q35\n");
	sim_writef("bus/pci/devices/0000:03:00.4/nvidia/current_vgpu_type", "0\n");
	{
		char p[GS_PATH_MAX];

		sim_remove("bus/pci/devices/0000:03:00.6/driver");
		gs_pathf(p, sizeof(p), "%s/bus/pci/devices/0000:03:00.6/driver", sim.root);
		link_to("../../../../bus/pci/drivers/vfio-pci", p);
	}
	rc = vmc("attach", "632", NULL, NULL, 0, &out);
	conf = sim_text("etc/pve/qemu-server/632.conf");
	{
		char *t = sim_text("bus/pci/devices/0000:03:00.4/nvidia/current_vgpu_type");

		CHECK(rc == 0 && contains(conf, "hostpci0: 0000:03:00.4,mdev=nvidia-525,pcie=1\n") && t && !strncmp(t, "525", 3) &&
		      contains(out, "0000:03:00.4: echo 525 > nvidia/current_vgpu_type") && strstr(out, "echo 525") < strstr(out, "now has VF 0000:03:00.4"),
		      "the pick takes the untyped VF and types it before the definition names it (rc=%d): %s / %s", rc, out, conf ? conf : "");
		free(t);
		CHECK(contains(out, "0000:03:00.4: echo frame_rate_limiter=0 > nvidia/vgpu_params"), "a keeper card's VF gets the cap with its type: %s", out);
	}
	free(out);
	free(conf);
	sim_remove("sim.log");
	rc = vmc("attach", "633", NULL, "0000:03:00.6", 0, &out);
	CHECK(rc == 3 && contains(out, "0000:03:00.6 is bound to vfio-pci, not nvidia") && contains(out, "`sudo geforce-sriov check`") && !sim_text("sim.log"),
	      "--vf of a VF off nvidia: refused with the reason, nothing run (rc=%d): %s", rc, out);
	free(out);
	/* A VF typed by hand with another type is the user's: --vf names it, and the pick goes past it. */
	sim_writef("bus/pci/devices/0000:03:00.5/nvidia/current_vgpu_type", "526\n");
	rc = vmc("attach", "633", NULL, "0000:03:00.5", 0, &out);
	CHECK(rc == 3 && contains(out, "0000:03:00.5 has vGPU type 526, set outside geforce-sriov, not its type 525") && !sim_text("sim.log"),
	      "--vf of a VF typed by hand: refused, nothing run (rc=%d): %s", rc, out);
	free(out);
	sim_writef("bus/pci/devices/0000:03:00.5/nvidia/current_vgpu_type", "0\n");
	/* The type write fails: nothing is written to the definition, and the refusal says so. */
	sim_writef("bus/pci/devices/0000:03:00.7/nvidia/current_vgpu_type", "0\n");
	sim.write_fail = "0000:03:00.7/nvidia/current_vgpu_type";
	conf = sim_text("etc/pve/qemu-server/633.conf");
	rc = vmc("attach", "633", NULL, "0000:03:00.7", 0, &out);
	sim.write_fail = NULL;
	{
		char *now = sim_text("etc/pve/qemu-server/633.conf");

		CHECK(rc == 3 && contains(out, "0000:03:00.7 did not take vGPU type 525") && contains(out, "the VM definition was not changed") && same_text(conf, now),
		      "a failed type write leaves the definition as it was (rc=%d): %s", rc, out);
		free(now);
	}
	free(out);
	/* The definition write fails: the type goes back to 0, so the VF holds no memory for a VM that does not name it. */
	mgr_fail = 1;
	rc = vmc("attach", "633", NULL, "0000:03:00.7", 0, &out);
	mgr_fail = 0;
	{
		char *t = sim_text("bus/pci/devices/0000:03:00.7/nvidia/current_vgpu_type"), *now = sim_text("etc/pve/qemu-server/633.conf");

		CHECK(rc == 1 && t && !strncmp(t, "0", 1) && contains(out, "0000:03:00.7: echo 0 > nvidia/current_vgpu_type (it had type 525)") && same_text(conf, now),
		      "a failed definition write resets the type it set (rc=%d): %s", rc, out);
		free(t);
		free(now);
	}
	free(out);
	free(conf);
	/* A VF of another size on the card: the card in equal-size mode does not offer the type, and the refusal names that VF. */
	sim_writef("bus/pci/devices/0000:03:00.5/nvidia/current_vgpu_type", "526\n");
	rc = vmc("attach", "633", NULL, "0000:03:00.7", 0, &out);
	CHECK(rc == 3 && contains(out, "0000:03:00.5 has vGPU type 526, and 0000:03:00.0 runs one vGPU size at a time"),
	      "attach next to a VF of another size: refused, naming that VF (rc=%d): %s", rc, out);
	free(out);
}

/*
 * Several VFs of one card in one Proxmox VM (D151: NVIDIA's multi-vGPU, measured with two DC-8Q VFs of one Blackwell card). Detects: a
 * plain second attach that changes the VM (setup and scripts run attach again) or does not name the command that adds a VF, --vf of a
 * free VF refused or reusing the first VF, two VFs sharing a root port (QEMU refuses the start), the second VF left untyped, `vm check`
 * flagging the two-VF VM, `detach --vf` taking the other VF or its type, and a 17th vGPU accepted.
 */
static void test_vm_several_vfs(void)
{
	char root[GS_PATH_MAX], first[GS_PATH_MAX], want[8192], *out, *conf, *log, *t4, *t5;
	unsigned int nb, nb2;
	size_t n;
	int rc;

	pve_host("vmulti", root, sizeof(root));
	sim_writef("bus/pci/devices/0000:03:00.4/nvidia/current_vgpu_type", "0\n");
	sim_writef("bus/pci/devices/0000:03:00.5/nvidia/current_vgpu_type", "0\n");
	pve_vm("670", "machine: q35\n");
	rc = vmc("attach", "670", NULL, NULL, 0, &out);
	CHECK(rc == 0 && contains(out, "VM 670 now has VF 0000:03:00.4. It has 1 VF of 0000:03:00.0."), "first attach (rc=%d): %s", rc, out);
	free(out);
	backups(first, sizeof(first), &nb);
	sim_remove("sim.log");
	rc = vmc("attach", "670", NULL, NULL, 0, &out);
	log = sim_text("sim.log");
	backups(first, sizeof(first), &nb2);
	CHECK(rc == 0 &&
	      contains(out, "VM 670 already has VF 0000:03:00.4 of 0000:03:00.0; nothing changed. To add another VF of 0000:03:00.0, run: sudo geforce-sriov vm attach 670 --vf 0000:03:00.5\n") &&
	      !contains(log, "R qm") && nb2 == nb, "a plain second attach: nothing changed, the command that adds a free VF named (rc=%d): %s", rc, out);
	free(out);
	free(log);
	rc = vmc("attach", "670", NULL, "0000:03:00.5", 0, &out);
	conf = sim_text("etc/pve/qemu-server/670.conf");
	t4 = sim_text("bus/pci/devices/0000:03:00.4/nvidia/current_vgpu_type");
	t5 = sim_text("bus/pci/devices/0000:03:00.5/nvidia/current_vgpu_type");
	snprintf(want, sizeof(want), "machine: q35\nhostpci0: 0000:03:00.4,mdev=nvidia-525,pcie=1\nhostpci1: 0000:03:00.5,mdev=nvidia-525,pcie=1\n");
	CHECK(rc == 0 && contains(out, "VM 670 now has VF 0000:03:00.5. It has 2 VFs of 0000:03:00.0.") && same_text(conf, want) &&
	      t4 && !strncmp(t4, "0", 1) && t5 && !strncmp(t5, "0", 1),
	      "--vf of a free VF adds it on its own hostpci line, and neither VF is typed (Proxmox types them at the start) (rc=%d): %s / %s", rc, out, conf ? conf : "");
	free(out);
	free(conf);
	free(t4);
	free(t5);
	rc = vmc("check", "670", NULL, NULL, 0, &out);
	CHECK(rc == 0 && !contains(out, "WARN") && !contains(out, "ERROR"), "vm check of a VM with two VFs of one card: no finding (rc=%d): %s", rc, out);
	free(out);
	sim_remove("sim.log");
	rc = vmc("attach", "670", NULL, "0000:03:00.5", 0, &out);
	log = sim_text("sim.log");
	CHECK(rc == 0 && contains(out, "VM 670 already has VF 0000:03:00.5 of 0000:03:00.0; nothing changed") && !contains(log, "R qm set"),
	      "attach --vf of a VF the VM has: nothing written (rc=%d): %s", rc, out);
	free(out);
	free(log);

	rc = vmc("detach", "670", NULL, "0000:03:00.4", 0, &out);
	conf = sim_text("etc/pve/qemu-server/670.conf");
	t4 = sim_text("bus/pci/devices/0000:03:00.4/nvidia/current_vgpu_type");
	t5 = sim_text("bus/pci/devices/0000:03:00.5/nvidia/current_vgpu_type");
	snprintf(want, sizeof(want), "machine: q35\nhostpci1: 0000:03:00.5,mdev=nvidia-525,pcie=1\n");
	CHECK(rc == 0 && contains(out, "VM 670: removing hostpci0") && same_text(conf, want) && t4 && !strncmp(t4, "0", 1) && t5 && !strncmp(t5, "0", 1),
	      "detach --vf takes that VF's line, the other VF stays (rc=%d): %s / %s", rc, out, conf ? conf : "");
	free(out);
	free(conf);
	free(t4);
	free(t5);

	/* NVIDIA gives one VM at most 16 vGPUs. The fixture card has 4 VFs, so VM 671 names three of them 16 times in all, and --vf names the fourth. */
	n = (size_t)snprintf(want, sizeof(want), "machine: q35\n");
	for (unsigned int i = 0; i < 16; i++)
		n += (size_t)snprintf(want + n, sizeof(want) - n, "hostpci%u: 0000:03:00.%u,mdev=nvidia-525,pcie=1\n", i, 4 + i % 3);
	pve_vm("671", want);
	sim_remove("sim.log");
	rc = vmc("attach", "671", NULL, "0000:03:00.7", 0, &out);
	conf = sim_text("etc/pve/qemu-server/671.conf");
	log = sim_text("sim.log");
	CHECK(rc == 3 && contains(out, "VM 671 already has 16 vGPUs, the most that NVIDIA's vGPU software gives one VM") && same_text(conf, want) && !contains(log, "R qm"),
	      "a 17th vGPU: refused, nothing changed (rc=%d): %s", rc, out);
	free(out);
	free(conf);
	free(log);
}

/* ---- the guest tools ISO --------------------------------------------------------------------------------------------------------- */

#include "gs_guesttools.h"

static const char gt_good[] = "guest tools iso, the right bytes\n";
static char gt_pin[65];
static const char *gt_file;
static const char *gt_package;
enum { GT_INSTALL, GT_UNINSTALL, GT_CHECK };
static const char *gt_tree;               /* the guest tools the ISO is built from */
static const struct gs_gt_drivers *gt_drv; /* NVIDIA's guest drivers for the built ISO; NULL: none */
static int gt_act;

/*
 * A fake pvesh for `pvesh get /nodes/localhost/qemu/ID/config` (the digest of the VM's file, as fake_digest makes it) and a fake pvesm:
 * storages local and fast hold ISO images, lvmthin does not, ghost does not exist; `pvesm path` puts every volume in store/STORAGE/.
 */
static int gt_capture(const char *const argv[], char *out, size_t len)
{
	if (!strcmp(argv[0], "pvesh") && argv[1] && !strcmp(argv[1], "get") && argv[2]) {
		unsigned int id;
		char rel[96], d[41], *text;

		out[0] = '\0';
		if (sscanf(argv[2], "/nodes/localhost/qemu/%u/config", &id) != 1)
			return 2;
		snprintf(rel, sizeof(rel), "etc/pve/qemu-server/%u.conf", id);
		if (fake_digest(rel, d))
			return 2;
		snprintf(out, len, "{\"description\":\"a \\\"digest\\\" word\",\"digest\":\"%s\",\"name\":\"x\"}\n", d);
		if (pvesh_race && !--pvesh_race && (text = sim_text(rel))) {
			char *changed = conf_apply(text, "tags", "changed");

			sim_writef(rel, changed);
			free(changed);
			free(text);
		}
		return 0;
	}
	if (strcmp(argv[0], "pvesm"))
		return sim_capture(argv, out, len);
	out[0] = '\0';
	if (!strcmp(argv[1], "status")) {
		if (!strcmp(argv[5], "ghost"))
			return 2;
		snprintf(out, len, "Name Type Status Total Used Available %%\n");
		if (strcmp(argv[5], "lvmthin"))
			snprintf(out + strlen(out), len - strlen(out), "%s dir active 100 1 99 1.00%%\n", argv[5]);
		return 0;
	}
	if (!strcmp(argv[1], "path")) {
		const char *colon = strchr(argv[2], ':');

		snprintf(out, len, "%s/store/%.*s/%s\n", sim.root, (int)(colon - argv[2]), argv[2], colon + 1);
		return 0;
	}
	return 1;
}

/* ---- D172: the host display's memory against the card's VMs ---------------------------------------------------------------- */

/* nvidia-smi answers the display memory check: an 8 GiB card whose host uses 9 MiB, no VM running. */
static int desk_capture(const char *const argv[], char *out, size_t len)
{
	for (unsigned int i = 0; argv[i]; i++)
		if (!strcmp(argv[i], "--query-gpu=memory.total,memory.used"))
			return gs_copy(out, len, "8192, 9\n"), 0;
	return gt_capture(argv, out, len);
}

static int desk_vm_host(void)
{
	struct gs_host h = sim_host();

	h.run = vm_run;
	h.run_deadline = NULL;
	h.capture = desk_capture;
	return gs_vm_command(&h, &pv_cfg, "attach", &vc_opts);
}

static int desk_check_host(void)
{
	struct gs_host h = sim_host();

	h.capture = desk_capture;
	return gs_check_command(&h, &pv_cfg, &check_opts);
}

/*
 * The boot display card (display=boot-gpu) with type 525 (1856 MiB frame buffer, 128 MiB reserved): 4 VMs take 7936 MiB of 8192 and leave the
 * desktop 256 MiB, under the 512 MiB floor. Detects: `vm attach` silent when the VM it adds leaves the desktop too little, a warning that
 * refuses or undoes the attach, a warning for two VMs that leave room, `check` silent about the four, and a warning with the display off.
 */
static void test_desk_memory(void)
{
	char root[GS_PATH_MAX], *out, *conf;
	int rc;

	pve_host("desk-memory", root, sizeof(root));
	sim_writef("bus/pci/devices/0000:03:00.0/boot_vga", "1\n");
	sim_writef("usr/share/nvidia/vgpu/vgpuConfig.xml", "<vgpuconfig><vgpuType id=\"525\" name=\"NVIDIA RTXA6000-2Q\" class=\"Quadro\">"
							   "<profileSize>0x80000000</profileSize><framebuffer>0x74000000</framebuffer>"
							   "<fbReservation>0x8000000</fbReservation></vgpuType></vgpuconfig>\n");
	config_of(&pv_cfg, "bdfs=0000:03:00.0\ntype.0000:03:00.0=525\ndisplay=boot-gpu\nhost_desktop=on\n");
	pve_vm("230", "machine: q35\nhostpci0: 0000:03:00.4,mdev=nvidia-525,pcie=1\n");
	pve_vm("231", "machine: q35\n");
	memset(&vc_opts, 0, sizeof(vc_opts));
	vc_opts.ref = "231";
	rc = run_host(desk_vm_host, &out);
	CHECK(rc == 0 && !contains(out, "host desktop on this card"), "two VMs leave the desktop room: no warning (rc=%d): %s", rc, out);
	free(out);
	pve_vm("232", "machine: q35\nhostpci0: 0000:03:00.6,mdev=nvidia-525,pcie=1\n");
	pve_vm("233", "machine: q35\n");
	vc_opts.ref = "233";
	rc = run_host(desk_vm_host, &out);
	conf = sim_text("etc/pve/qemu-server/233.conf");
	CHECK(rc == 0 && contains(conf, "hostpci0: 0000:03:00.7,mdev=nvidia-525") &&
	      contains(out, "geforce-sriov: warning: 0000:03:00.0: the host desktop on this card needs 512 MiB of video memory (the floor documented") &&
	      contains(out, "4 VMs of vGPU type 525 (1984 MiB each, frame buffer plus reserved memory) take 7936 MiB of the card's 8192 MiB, which leaves "
			    "it 256 MiB") && contains(out, "turn the host desktop off (host_desktop=off)"),
	      "the fourth VM: attached, and warned with the numbers (rc=%d): %s / %s", rc, out, conf ? conf : "");
	free(out);
	free(conf);
	rc = run_host(desk_check_host, &out);
	CHECK(contains(out, "WARNING 0000:03:00.0: the host desktop on this card needs 512 MiB") && contains(out, "take 7936 MiB of the card's 8192 MiB"),
	      "check tells the same (rc=%d): %s", rc, out);
	free(out);
	config_of(&pv_cfg, "bdfs=0000:03:00.0\ntype.0000:03:00.0=525\ndisplay=off\n");
	rc = run_host(desk_check_host, &out);
	CHECK(!contains(out, "on this card needs"), "no host display: no warning (rc=%d): %s", rc, out);
	free(out);
}

static int gt_host_fn(void)
{
	struct gs_host h = sim_host();
	struct gs_install_opts o;

	h.run = vm_run;
	h.run_deadline = NULL;
	h.capture = gt_capture;
	gs_guesttools_pin = gt_pin;
	memset(&o, 0, sizeof(o));
	o.guest_iso = gt_file;
	if (gt_act == GT_CHECK)
		return gs_guesttools_check_opts(&o);
	if (gt_act == GT_INSTALL)
		gs_guesttools_install(&h, &pv_cfg, gt_file, gt_package, gt_tree, gt_drv);
	else
		gs_guesttools_uninstall(&h);
	return 0;
}

static int gt_run(int act, const char *file, char **out)
{
	gt_act = act;
	gt_file = file;
	return run_host(gt_host_fn, out);
}

/* A Proxmox fixture, the two ISO files (the right one has the pin's bytes) and the path of the placed file. */
static void gt_fixture(const char *name, char *good, char *bad, size_t len)
{
	char root[GS_PATH_MAX];

	pve_host(name, root, sizeof(root));
	sim_writef("usr/sbin/pvesm", "");
	mgr_fail = 0;
	gs_pathf(good, len, "%s/good.iso", root);
	gs_pathf(bad, len, "%s/bad.iso", root);
	writef(good, "%s", gt_good);
	writef(bad, "%s", "some other file\n");
	gs_sha256_file(good, gt_pin);
}

/* Does the VM's config hold this text? */
static int vm_has(const char *vmid, const char *line)
{
	char rel[96], *text;
	int r;

	snprintf(rel, sizeof(rel), "etc/pve/qemu-server/%s.conf", vmid);
	text = sim_text(rel);
	r = text && contains(text, line);
	free(text);
	return r;
}

/*
 * The ISO is placed only when it is the file of this version. Detects: a file with another SHA-256 landing in the storage (a VM would
 * then boot a CD nobody checked), a failed copy leaving a half file under the real name, a storage without ISO content taking the file.
 */
static void test_guest_tools_place(void)
{
	char good[GS_PATH_MAX], bad[GS_PATH_MAX], *out, *rec;
	int rc;

	gt_fixture("gt-place", good, bad, sizeof(good));
	rc = gt_run(GT_CHECK, bad, &out);
	CHECK(rc == GS_EXIT_REFUSED && contains(out, "is not the guest tools ISO of this version") && contains(out, gt_pin) && contains(out, "nothing changed"),
	      "--guest-tools-iso with another SHA-256 is refused, and the message names the digest it expects: rc=%d %s", rc, out);
	free(out);
	rc = gt_run(GT_INSTALL, bad, &out);
	CHECK(rc == 0 && contains(out, "was not placed") && !sim_exists("store/local/iso/" GS_GT_NAME) && !sim_exists("store/local/iso/" GS_GT_NAME ".part") &&
	      !sim_exists("state/" GS_GT_RECORD ".rec"), "a wrong file that reaches the install step still lands nowhere, not even as a .part: %s", out);
	free(out);

	rc = gt_run(GT_CHECK, good, &out);
	CHECK(rc == 0 && !out[0], "the right file passes the check: rc=%d %s", rc, out);
	free(out);
	rc = gt_run(GT_INSTALL, good, &out);
	rec = sim_text("state/" GS_GT_RECORD ".rec");
	CHECK(contains(out, "the ISO is in place") && sim_exists("store/local/iso/" GS_GT_NAME) && rec && contains(rec, "local:iso/" GS_GT_NAME "\t") &&
	      contains(out, "vm guest-tools VM"), "the right file is placed in the storage and recorded: %s / %s", out, rec ? rec : "");
	free(out);
	free(rec);
	sim_remove("sim.log");
	rc = gt_run(GT_INSTALL, NULL, &out);
	CHECK(rc == 0 && contains(out, "already in place") && !contains(out, "downloading"), "a second install finds the file and downloads nothing: %s", out);
	free(out);

	snprintf(pv_cfg.guest_tools_storage, sizeof(pv_cfg.guest_tools_storage), "lvmthin");
	rc = gt_run(GT_INSTALL, good, &out);
	CHECK(contains(out, "storage lvmthin does not hold ISO images") && contains(out, "guest_tools_storage=ID") && !sim_exists("store/lvmthin"),
	      "a storage without ISO content is told by name, with the key that names another, and gets no file: %s", out);
	free(out);
	snprintf(pv_cfg.guest_tools_storage, sizeof(pv_cfg.guest_tools_storage), "ghost");
	rc = gt_run(GT_INSTALL, good, &out);
	CHECK(contains(out, "Proxmox storage ghost is not defined") && !sim_exists("store/ghost"), "an unknown storage is said: %s", out);
	free(out);
	pv_cfg.guest_tools_storage[0] = '\0';
}

/*
 * A record that cannot be written leaves uninstall blind to the ISO. Detects: install saying the ISO is fine and changing VM drives anyway,
 * so that uninstall later leaves the file and the drives behind without a word.
 */
static void test_guest_tools_record_fails(void)
{
	char good[GS_PATH_MAX], bad[GS_PATH_MAX], rec[GS_PATH_MAX], *out;

	gt_fixture("gt-recfail", good, bad, sizeof(good));
	pve_vm("101", "ide2: none,media=cdrom\n");
	/* A directory where the record goes: the atomic write cannot replace it. */
	gs_pathf(rec, sizeof(rec), "%s/state/" GS_GT_RECORD ".rec", sim.root);
	gs_mkdir_p(rec, 0755);
	gt_run(GT_INSTALL, good, &out);
	CHECK(contains(out, "cannot write the record") && contains(out, GS_GT_RECORD ".rec") && contains(out, "uninstall") &&
	      !contains(out, "vm guest-tools VM") && !sim_exists("store/local/iso/" GS_GT_NAME) && vm_has("101", "ide2: none,media=cdrom\n"),
	      "an unwritable record is said in one message, the ISO placed now is removed and no VM drive is touched: %s", out);
	free(out);
}

/*
 * The ISO comes from the copy the package carries, with no download. Detects: a package copy with another SHA-256 landing in the storage
 * (a VM would boot a CD nobody checked), an unpacked tarball whose ISO is not the pinned file passing the install check, the pinned copy
 * not being found.
 */
static void test_guest_tools_package(void)
{
	char good[GS_PATH_MAX], bad[GS_PATH_MAX], pkg[GS_PATH_MAX], *out;
	int rc;

	gt_fixture("gt-pkg", good, bad, sizeof(good));
	gt_package = bad;
	rc = gt_run(GT_INSTALL, NULL, &out);
	CHECK(rc == 0 && contains(out, "was not placed") && contains(out, "did not match") && !sim_exists("store/local/iso/" GS_GT_NAME) &&
	      !sim_exists("store/local/iso/" GS_GT_NAME ".part") && !sim_exists("state/" GS_GT_RECORD ".rec"),
	      "a package copy with another SHA-256 is refused and lands nowhere: %s", out);
	free(out);
	gt_package = good;
	rc = gt_run(GT_INSTALL, NULL, &out);
	CHECK(rc == 0 && contains(out, "the ISO is in place") && !contains(out, "download") && sim_exists("store/local/iso/" GS_GT_NAME),
	      "the package copy is found and placed without a download: %s", out);
	free(out);

	gs_guesttools_pin = gt_pin;
	gs_pathf(pkg, sizeof(pkg), "%s/" GS_GT_NAME, sim.root);
	CHECK(gs_guesttools_check_package(sim.root) == 0, "a tree without the ISO passes the package check");
	writef(pkg, "%s", "some other file\n");
	CHECK(gs_guesttools_check_package(sim.root) == GS_EXIT_REFUSED, "a tarball whose ISO has another SHA-256 is refused");
	writef(pkg, "%s", gt_good);
	CHECK(gs_guesttools_check_package(sim.root) == 0, "the pinned ISO passes the package check");
	gt_package = NULL;
}

/*
 * Uninstall empties every drive that holds the ISO, then deletes it; when a drive cannot be emptied the file stays, with its record, so
 * that a second uninstall can finish. Detects: a VM definition left pointing at a deleted volume, and the order (file deleted first).
 */
static void test_guest_tools_uninstall(void)
{
	char good[GS_PATH_MAX], bad[GS_PATH_MAX], *out;
	int rc;

	gt_fixture("gt-un", good, bad, sizeof(good));
	gt_run(GT_INSTALL, good, &out);
	free(out);
	pve_vm("101", "ide2: local:iso/" GS_GT_NAME ",media=cdrom\n");
	pve_vm("102", "ide0: local:iso/win11.iso,media=cdrom\nide3: local:iso/" GS_GT_NAME ",media=cdrom\n");

	mgr_fail = 1;
	rc = gt_run(GT_UNINSTALL, NULL, &out);
	CHECK(rc == 0 && contains(out, "kept ") && sim_exists("store/local/iso/" GS_GT_NAME) && sim_exists("state/" GS_GT_RECORD ".rec") &&
	      vm_has("101", GS_GT_NAME), "a drive that cannot be emptied keeps the file and the record: %s", out);
	free(out);
	mgr_fail = 0;
	rc = gt_run(GT_UNINSTALL, NULL, &out);
	CHECK(rc == 0 && vm_has("101", "ide2: none,media=cdrom\n") && vm_has("102", "ide3: none,media=cdrom\n") && vm_has("102", "ide0: local:iso/win11.iso,media=cdrom\n") &&
	      !sim_exists("store/local/iso/" GS_GT_NAME) && !sim_exists("state/" GS_GT_RECORD ".rec") && contains(out, "VM 101: ejected"),
	      "every drive with the ISO is empty before the file goes, the user's ISO stays: %s", out);
	free(out);
	rc = gt_run(GT_UNINSTALL, NULL, &out);
	CHECK(rc == 0 && !out[0], "uninstall again, with nothing recorded, says nothing and calls nothing: %s", out);
	free(out);
}

/* How many times the fake genisoimage ran. */
static unsigned iso_runs(void)
{
	char *log = sim_text("iso-argv.log");
	unsigned n = 0;

	for (const char *c = log; c && *c; c++)
		n += *c == '\n';
	free(log);
	return n;
}

/*
 * The ISO built on the host with NVIDIA's guest drivers. Detects: a build without genisoimage leaving no ISO at all (the pinned one must go
 * in its place), the drivers or the MANIFEST missing from the disc, a rebuild on every run although nothing changed, no rebuild when a driver
 * changed, a VM that holds the old disc not told, a built ISO replaced by the tools-only one on an install without drivers or after a build
 * that failed, a changed guest tools file put on the disc, --guest-tools-iso taking a built ISO, uninstall leaving the built ISO or its record.
 */
static void test_guest_tools_built(void)
{
	char good[GS_PATH_MAX], bad[GS_PATH_MAX], lin[GS_PATH_MAX], win[GS_PATH_MAX], tree[GS_PATH_MAX], placed[GS_PATH_MAX], p[GS_PATH_MAX];
	char *out, *rec, *iso, *argv_log, want[256];
	struct gs_gt_drivers drv;
	int rc;

	gt_fixture("gt-built", good, bad, sizeof(good));
	gt_package = good;
	gs_pathf(tree, sizeof(tree), "%s/guest-tools", srcdir);
	gt_tree = tree;
	gs_pathf(lin, sizeof(lin), "%s/in/NVIDIA-Linux-x86_64-580.1.2-grid.run", sim.root);
	gs_pathf(win, sizeof(win), "%s/in/581.10_grid_win10_win11_server2022_dch_64bit_international.exe", sim.root);
	sim_writef("in/NVIDIA-Linux-x86_64-580.1.2-grid.run", "linux guest driver\n");
	sim_writef("in/581.10_grid_win10_win11_server2022_dch_64bit_international.exe", "windows guest driver\n");
	CHECK(gs_guesttools_drivers(lin, win, &drv) == 0 && drv.lin.path && drv.win.path, "the two drivers are read");
	gt_drv = &drv;
	gs_pathf(placed, sizeof(placed), "%s/store/local/iso/" GS_GT_NAME, sim.root);

	/* No genisoimage and no xorriso: the tools-only ISO, and how to get the tool. */
	rc = gt_run(GT_INSTALL, NULL, &out);
	rec = sim_text("state/" GS_GT_RECORD ".rec");
	CHECK(rc == 0 && contains(out, "needs genisoimage or xorriso") && contains(out, "apt install genisoimage") && contains(out, "the ISO is in place") &&
	      rec && !contains(rec, "built\t"), "without a tool the pinned ISO is placed and the tool is named: %s / %s", out, rec ? rec : "");
	free(out);
	free(rec);

	sim_writef("usr/bin/genisoimage", "");
	gs_pathf(p, sizeof(p), "%s/usr/bin/genisoimage", sim.root);
	chmod(p, 0755);
	rc = gt_run(GT_INSTALL, NULL, &out);
	rec = sim_text("state/" GS_GT_RECORD ".rec");
	iso = slurp(placed);
	argv_log = sim_text("iso-argv.log");
	snprintf(want, sizeof(want), "linux\t580.1.2\t%s\nwindows\t581.10\t%s\n", drv.lin.sha, drv.win.sha);
	CHECK(rc == 0 && contains(out, "the ISO is in place with NVIDIA's guest drivers, Linux 580.1.2, Windows 581.10") && iso && contains(iso, want) &&
	      contains(iso, "nvidia/linux/NVIDIA-Linux-x86_64-580.1.2-grid.run=") && contains(iso, "nvidia/windows/581.10_grid_win10") &&
	      contains(iso, "linux/install.sh=") && contains(iso, "install.cmd="),
	      "the ISO carries the guest tools, both drivers and the MANIFEST: %s / %s", out, iso ? iso : "");
	CHECK(argv_log && contains(argv_log, "genisoimage -quiet -volid GSRIOV_TOOLS") && contains(argv_log, " -r -J -joliet-long -graft-points -o ") &&
	      contains(argv_log, GS_GT_NAME ".part"), "genisoimage gets the release ISO's options and writes a .part file: %s", argv_log ? argv_log : "");
	snprintf(want, sizeof(want), "\tlinux=%s\twindows=%s", drv.lin.sha, drv.win.sha);
	CHECK(rec && contains(rec, "\nbuilt\t") && contains(rec, gt_pin) && contains(rec, want) && !sim_exists("store/local/iso/" GS_GT_NAME ".part") &&
	      !sim_exists("state/" GS_GT_RECORD "-MANIFEST.tmp"), "the record names the build and its inputs, nothing temporary is left: %s", rec ? rec : "");
	free(out);
	free(rec);
	free(iso);
	free(argv_log);

	rc = gt_run(GT_INSTALL, NULL, &out);
	CHECK(rc == 0 && contains(out, "with NVIDIA's guest drivers is already in place") && iso_runs() == 1, "the same inputs build nothing: %s", out);
	free(out);
	gt_drv = NULL;
	rc = gt_run(GT_INSTALL, NULL, &out);
	rec = sim_text("state/" GS_GT_RECORD ".rec");
	CHECK(rc == 0 && contains(out, "with NVIDIA's guest drivers is already in place") && rec && contains(rec, "\nbuilt\t") && iso_runs() == 1,
	      "an install without drivers keeps the built ISO and its record: %s", out);
	free(out);
	free(rec);
	CHECK(gt_run(GT_CHECK, placed, &out) == GS_EXIT_REFUSED, "--guest-tools-iso still takes the pinned file only");
	free(out);

	/* Another Windows driver: built again, and the VM that holds the disc is told how to see the new one. */
	pve_vm("101", "ide2: local:iso/" GS_GT_NAME ",media=cdrom\n");
	sim_writef("in/581.10_grid_win10_win11_server2022_dch_64bit_international.exe", "windows guest driver, another build\n");
	CHECK(gs_guesttools_drivers(lin, win, &drv) == 0, "read again");
	gt_drv = &drv;
	rc = gt_run(GT_INSTALL, NULL, &out);
	CHECK(rc == 0 && iso_runs() == 2 && contains(out, "in place with NVIDIA's guest drivers") && contains(out, "VM 101 has the ISO in a CD drive") &&
	      contains(out, "vm guest-tools 101"), "a changed driver builds again and names the VM: %s", out);
	free(out);

	/* A guest tools file that is not this version's never goes on the disc. */
	{
		size_t n;
		const struct gs_gt_file *files = gs_guesttools_tree(&n);

		for (size_t i = 0; i < n; i++) {
			char from[GS_PATH_MAX], rel[256], *text;

			gs_pathf(from, sizeof(from), "%s/%s", tree, files[i].name);
			snprintf(rel, sizeof(rel), "tree/%s", files[i].name);
			text = slurp(from);
			gs_pathf(p, sizeof(p), "%s/%s", sim.root, rel);
			*strrchr(p, '/') = '\0';
			gs_mkdir_p(p, 0755);
			sim_writef(rel, i ? text : "changed\n");
			free(text);
		}
	}
	gs_pathf(p, sizeof(p), "%s/tree", sim.root);
	gt_tree = p;
	sim_writef("in/NVIDIA-Linux-x86_64-580.1.2-grid.run", "linux guest driver, another build\n");
	CHECK(gs_guesttools_drivers(lin, win, &drv) == 0, "read again");
	rc = gt_run(GT_INSTALL, NULL, &out);
	CHECK(rc == 0 && iso_runs() == 2 && contains(out, "is not the file of this version") && contains(out, "with NVIDIA's guest drivers is already in place"),
	      "a changed guest tools file stops the build, and the ISO built before stays: %s", out);
	free(out);

	/* genisoimage fails: nothing half written stays, the ISO built before stays. */
	gt_tree = tree;
	iso_fail = 1;
	rc = gt_run(GT_INSTALL, NULL, &out);
	CHECK(rc == 0 && contains(out, "genisoimage failed") && contains(out, "already in place") && !sim_exists("store/local/iso/" GS_GT_NAME ".part"),
	      "a failed build leaves no .part and keeps the ISO in place: %s", out);
	free(out);
	iso_fail = 0;
	gt_run(GT_INSTALL, NULL, &out);
	CHECK(contains(out, "in place with NVIDIA's guest drivers") && iso_runs() == 4, "built again once the tool works: %s", out);
	free(out);

	rc = gt_run(GT_UNINSTALL, NULL, &out);
	CHECK(rc == 0 && !sim_exists("store/local/iso/" GS_GT_NAME) && !sim_exists("state/" GS_GT_RECORD ".rec") && contains(out, "VM 101: ejected"),
	      "uninstall ejects and removes the built ISO and its record: %s", out);
	free(out);
	gt_drv = NULL;
	gt_tree = NULL;
	gt_package = NULL;
}

static int gtvm(const char *sub, const char *ref, int detach, int no_gt, char **out)
{
	vc_sub = sub;
	memset(&vc_opts, 0, sizeof(vc_opts));
	vc_opts.ref = ref;
	vc_opts.detach = detach;
	vc_opts.no_guest_tools = no_gt;
	return run_host(vmcmd_host, out);
}

/*
 * `vm guest-tools` and the insertion by `vm attach`. Detects: an empty CD drive passed over for a new one, another ISO in a CD drive
 * replaced, a drive added when the ISO is already in one, a VM with every slot used changed anyway, attach ignoring --no-guest-tools.
 */
static void test_vm_guest_tools(void)
{
	char good[GS_PATH_MAX], bad[GS_PATH_MAX], *out;
	const char *full = "machine: q35\nide0: a:d0,size=1G\nide1: a:d1,size=1G\nide2: a:d2,size=1G\nide3: a:d3,size=1G\nsata0: a:d4,size=1G\nsata1: a:d5,size=1G\n"
			   "sata2: a:d6,size=1G\nsata3: a:d7,size=1G\nsata4: a:d8,size=1G\nsata5: a:d9,size=1G\n";
	int rc;

	gt_fixture("gt-vm", good, bad, sizeof(good));
	sim_writef("store/local/iso/" GS_GT_NAME, "iso");
	pve_vm("201", "machine: q35\nide0: local:iso/win.iso,media=cdrom\nide2: none,media=cdrom\n");
	pve_vm("202", "machine: q35\nide2: local:iso/win.iso,media=cdrom\nscsi0: a:disk,size=1G\n");
	pve_vm("203", full);
	pve_vm("204", "machine: q35\nsata1: local:iso/" GS_GT_NAME_PREFIX "0.4.9.iso,media=cdrom\nide2: none,media=cdrom\n");

	rc = gtvm("guest-tools", "201", 0, 0, &out);
	CHECK(rc == 0 && vm_has("201", "ide2: local:iso/" GS_GT_NAME ",media=cdrom\n") && vm_has("201", "ide0: local:iso/win.iso,media=cdrom\n") && !vm_has("201", "ide1:"),
	      "an empty CD drive is used, the drive with another ISO is left, no drive is added (rc=%d): %s", rc, out);
	free(out);
	sim_remove("sim.log");
	rc = gtvm("guest-tools", "201", 0, 0, &out);
	CHECK(rc == 0 && contains(out, "already holds the guest tools ISO in ide2; nothing changed") && !sim_exists("sim.log"), "a second run changes and calls nothing: %s", out);
	free(out);
	rc = gtvm("guest-tools", "202", 0, 0, &out);
	CHECK(rc == 0 && vm_has("202", "ide0: local:iso/" GS_GT_NAME ",media=cdrom\n") && vm_has("202", "ide2: local:iso/win.iso,media=cdrom\n") && contains(out, "the new drive ide0"),
	      "the only CD drive holds the user's ISO: it stays and a new drive takes the guest tools (rc=%d): %s", rc, out);
	free(out);
	rc = gtvm("guest-tools", "203", 0, 0, &out);
	CHECK(rc == GS_EXIT_REFUSED && contains(out, "no CD drive to use") && vm_has("203", "sata5: a:d9,size=1G\n") && !vm_has("203", "iso/"),
	      "every slot used: refused and the definition is as it was (rc=%d): %s", rc, out);
	free(out);
	rc = gtvm("guest-tools", "204", 0, 0, &out);
	CHECK(rc == 0 && vm_has("204", "sata1: local:iso/" GS_GT_NAME ",media=cdrom\n") && vm_has("204", "ide2: none,media=cdrom\n"),
	      "a drive that holds an older guest tools ISO is the one that gets the new file, before an empty one: %s", out);
	free(out);
	rc = gtvm("guest-tools", "204", 1, 0, &out);
	CHECK(rc == 0 && vm_has("204", "sata1: none,media=cdrom\n") && contains(out, "ejected the guest tools ISO from sata1"), "--detach empties the drive, it does not delete it: %s", out);
	free(out);
	/*
	 * The bus follows what the guest sees by default. Detects: the ISO on ide/sata of a cloud-kernel guest that has no ahci driver (the disc
	 * is invisible), scsi chosen for a Windows guest that has no virtio driver yet, and detach missing a drive that is not on ide.
	 */
	pve_vm("401", "machine: q35\nostype: l26\nscsihw: virtio-scsi-single\nscsi0: a:disk,size=1G\nide2: none,media=cdrom\n");
	pve_vm("402", "machine: q35\nostype: win11\nscsihw: virtio-scsi-single\nscsi0: a:disk,size=1G\n");
	pve_vm("403", "machine: q35\nostype: l26\nsata0: a:disk,size=1G\n");
	rc = gtvm("guest-tools", "401", 0, 0, &out);
	CHECK(rc == 0 && vm_has("401", "scsi1: local:iso/" GS_GT_NAME ",media=cdrom\n") && vm_has("401", "ide2: none,media=cdrom\n"),
	      "a Linux VM with virtio-scsi gets the ISO on the next free scsi slot (rc=%d): %s", rc, out);
	free(out);
	rc = gtvm("guest-tools", "401", 1, 0, &out);
	CHECK(rc == 0 && vm_has("401", "scsi1: none,media=cdrom\n") && contains(out, "ejected the guest tools ISO from scsi1"), "--detach finds the ISO on scsi1: %s", out);
	free(out);
	rc = gtvm("guest-tools", "402", 0, 0, &out);
	CHECK(rc == 0 && vm_has("402", "ide2: local:iso/" GS_GT_NAME ",media=cdrom\n") && !vm_has("402", "scsi1:"), "a Windows VM keeps ide even with virtio-scsi (rc=%d): %s", rc, out);
	free(out);
	rc = gtvm("guest-tools", "403", 0, 0, &out);
	CHECK(rc == 0 && vm_has("403", "sata1: local:iso/" GS_GT_NAME ",media=cdrom\n"), "a Linux VM that uses sata gets a free sata slot (rc=%d): %s", rc, out);
	free(out);

	pve_vm("301", "machine: q35\nname: a\n");
	pve_vm("302", "machine: q35\nname: b\n");
	rc = gtvm("attach", "301", 0, 0, &out);
	CHECK(rc == 0 && vm_has("301", ",mdev=nvidia-525,pcie=1\n") && vm_has("301", "ide2: local:iso/" GS_GT_NAME ",media=cdrom\n") &&
	      contains(out, "Check: ") && contains(out, "Next: sudo geforce-sriov check && qm start 301\n") &&
	      contains(out, "In the VM, run the guest tools from the CD drive: they offer NVIDIA's guest driver installer.\n"),
	      "attach gives the VM the ISO with its vGPU, in the Proxmox default CD slot, and ends with the next steps (rc=%d): %s", rc, out);
	free(out);
	rc = gtvm("attach", "302", 0, 1, &out);
	CHECK(rc == 0 && vm_has("302", ",mdev=nvidia-525,pcie=1\n") && !vm_has("302", "iso/"), "attach --no-guest-tools adds no drive (rc=%d): %s", rc, out);
	free(out);
	/* The boot order is not touched by attach; detach empties only the drive that holds our ISO and leaves the user's CD. */
	pve_vm("305", "machine: q35\nboot: order=scsi0;ide0\nide0: local:iso/win.iso,media=cdrom\nscsi0: a:disk,size=1G\n");
	rc = gtvm("attach", "305", 0, 0, &out);
	CHECK(rc == 0 && vm_has("305", "boot: order=scsi0;ide0\n") && vm_has("305", "ide0: local:iso/win.iso,media=cdrom\n") && vm_has("305", "ide2: local:iso/" GS_GT_NAME ",media=cdrom\n"),
	      "attach: the ISO goes in a free CD slot, the boot order and the user's CD stay (rc=%d): %s", rc, out);
	free(out);
	rc = gtvm("detach", "305", 0, 0, &out);
	CHECK(rc == 0 && vm_has("305", "ide2: none,media=cdrom\n") && vm_has("305", "ide0: local:iso/win.iso,media=cdrom\n") && vm_has("305", "boot: order=scsi0;ide0\n") &&
	      !vm_has("305", "mdev="), "detach: our CD drive is emptied, the user's CD and the boot order stay (rc=%d): %s", rc, out);
	free(out);
	pv_cfg.guest_tools_off = 1;
	pve_vm("303", "machine: q35\nname: c\n");
	rc = gtvm("attach", "303", 0, 0, &out);
	CHECK(rc == 0 && vm_has("303", ",mdev=nvidia-525,pcie=1\n") && !vm_has("303", "iso/"), "guest_tools=off: attach adds no drive (rc=%d): %s", rc, out);
	free(out);
	pv_cfg.guest_tools_off = 0;
}

/*
 * Audit fixes of attach and detach on Proxmox and libvirt. Detects: the guest tools write replacing the backup of the VM as it was before
 * attach or detach, the boot: order= growing by the CD drive of the ISO (Proxmox appends a CD drive it sets; the fake qm does too),
 * `vm detach --card` removing the VF of another card or ejecting the ISO while another package VF stays, libvirt attach of a second VF
 * of one card reusing the first one's hostdev or alias, and libvirt detach --vf taking the other VF too.
 */
static void test_vm_audit_fixes(void)
{
	char good[GS_PATH_MAX], bad[GS_PATH_MAX], *out, *before, *after, *saved, *log, first[GS_PATH_MAX], pa[512], pb[512], conf[2048];
	unsigned int nb;
	int rc;

	gt_fixture("vm-fix", good, bad, sizeof(good));
	sim_writef("store/local/iso/" GS_GT_NAME, "iso");

	/* attach with the ISO is one backup and two writes; detach another backup; the first keeps the VM as it was */
	pve_vm("601", "machine: q35\nboot: order=scsi0\nscsi0: a:disk,size=1G\nide0: local:iso/win.iso,media=cdrom\n");
	before = sim_text("etc/pve/qemu-server/601.conf");
	sim_remove("sim.log");
	rc = vmc("attach", "601", NULL, NULL, 0, &out);
	log = sim_text("sim.log");
	backups(first, sizeof(first), &nb);
	saved = first[0] ? slurp(first) : NULL;
	CHECK(rc == 0 && nb == 1 && same_text(saved, before) && count_of(out, "restore: cp ") == 1 && vm_has("601", "ide2: local:iso/" GS_GT_NAME ",media=cdrom\n") &&
	      vm_has("601", "hostpci0: ") && vm_has("601", "boot: order=scsi0\n") && count_of(log, "R qm set") == 2 && contains(log, "--ide2 local:iso/" GS_GT_NAME ",media=cdrom --digest ") &&
	      contains(log, "R qm set 601 --boot order=scsi0 --digest "),
	      "attach: one backup holding the VM as it was, the ISO in the same write as the hostpci line, the boot order put back (rc=%d backups=%u): %s / %s", rc, nb, out, log ? log : "");
	free(out);
	free(log);
	free(saved);
	rc = vmc("detach", "601", NULL, NULL, 0, &out);
	after = sim_text("etc/pve/qemu-server/601.conf");
	snprintf(conf, sizeof(conf), "%side2: none,media=cdrom\n", before);
	saved = slurp(first);
	{
		unsigned int nb2;
		char other[GS_PATH_MAX];

		backups(other, sizeof(other), &nb2);
		CHECK(rc == 0 && nb2 == 2 && same_text(saved, before) && same_text(after, conf) && contains(out, "ejected the guest tools ISO from ide2") && count_of(out, "restore: cp ") == 1,
		      "detach: its own backup, the first one is still the VM as it was, the boot order and the user's CD are as they were (rc=%d backups=%u): %s / %s", rc, nb2, out, after);
	}
	free(out);
	free(after);
	free(saved);
	free(before);

	/* libvirt: a second VF of the card is its own hostdev with its own alias, and detach --vf takes only that one. */
	lv_xml("lvx", "6", "no", 0);
	before = sim_text("etc/libvirt/qemu/lvx.xml");
	sim_remove("sim.log");
	rc = vmc("attach", "lvx", NULL, NULL, 0, &out);
	log = sim_text("sim.log");
	CHECK(rc == 0 &&
	      contains(out, "domain lvx already has VF 0000:03:00.6 of 0000:03:00.0; nothing changed. To add another VF of 0000:03:00.0, run: sudo geforce-sriov vm attach lvx --vf 0000:03:00.4\n") &&
	      !contains(log, "R virsh"), "libvirt: a plain second attach changes nothing and names the command (rc=%d): %s", rc, out);
	free(out);
	free(log);
	rc = vmc("attach", "lvx", NULL, "0000:03:00.4", 0, &out);
	after = sim_text("etc/libvirt/qemu/lvx.xml");
	log = sim_text("sim.log");
	CHECK(rc == 0 && count_of(after, "<hostdev ") == 2 && count_of(after, "<alias name='ua-gs-0000-03-00-4'/>") == 1 && contains(after, "function='0x6'") &&
	      contains(out, "domain lvx now has VF 0000:03:00.4. It has 2 VFs of 0000:03:00.0.") && contains(log, "R virsh"),
	      "libvirt attach of another VF of the card: a second hostdev (rc=%d): %s / %s", rc, out, after);
	free(out);
	free(after);
	free(log);
	rc = vmc("detach", "lvx", NULL, "0000:03:00.4", 0, &out);
	after = sim_text("etc/libvirt/qemu/lvx.xml");
	CHECK(rc == 0 && same_text(before, after), "libvirt detach --vf takes only that hostdev (rc=%d): %s / %s", rc, out, after);
	free(out);
	free(before);
	free(after);

	/* --card limits detach to that card; the ISO goes with the last package VF */
	make_card(sim.root, &topo_display, gpu_ada04, 0, "0/4");
	make_card(sim.root, &topo_third, gpu_ada05, 0, "0/4");
	sim_enable_vfs("0000:04:00.0");
	sim_enable_vfs("0000:05:00.0");
	config_of(&pv_cfg, "bdfs=0000:04:00.0,0000:05:00.0\n");
	snprintf(pa, sizeof(pa), "hostpci0: 0000:04:00.4,mdev=nvidia-942,pcie=1\n");
	snprintf(pb, sizeof(pb), "hostpci1: 0000:05:00.4,mdev=nvidia-942,pcie=1\n");
	snprintf(conf, sizeof(conf), "machine: q35\n%s%side2: local:iso/" GS_GT_NAME ",media=cdrom\n", pa, pb);
	pve_vm("602", conf);
	rc = vmc("detach", "602", "0000:09:00.0", NULL, 0, &out);
	after = sim_text("etc/pve/qemu-server/602.conf");
	CHECK(rc == 3 && contains(out, "not a selected GPU") && same_text(after, conf), "detach --device of a GPU nobody selected: refused, nothing changed (rc=%d): %s", rc, out);
	free(out);
	free(after);
	rc = vmc("detach", "602", "0000:05:00.0", NULL, 0, &out);
	after = sim_text("etc/pve/qemu-server/602.conf");
	CHECK(rc == 0 && contains(after, pa) && !contains(after, pb) && contains(after, "ide2: local:iso/" GS_GT_NAME ",media=cdrom\n") && !contains(out, "ejected"),
	      "detach --card 05: only that card's VF goes, the ISO stays for the other card's VF (rc=%d): %s / %s", rc, out, after);
	free(out);
	free(after);
	rc = vmc("detach", "602", "0000:04:00.0", NULL, 0, &out);
	after = sim_text("etc/pve/qemu-server/602.conf");
	CHECK(rc == 0 && !contains(after, "hostpci") && contains(after, "ide2: none,media=cdrom\n") && contains(out, "ejected the guest tools ISO from ide2"),
	      "detach --card 04: the last package VF goes and the ISO with it (rc=%d): %s / %s", rc, out, after);
	free(out);
	free(after);
}

/*
 * Two attach refusals. When every VF is held, the refusal names each VM that holds one (stopped VMs too) and the detach command that
 * frees it; --vf of a VF other VMs name (one through its args: line) names each VM and how it lets the VF go. --device on a host with
 * cards of two generations takes a VF of that card, never one a user typed by hand.
 */
static void test_vm_refusal_and_card_pick(void)
{
	char root[GS_PATH_MAX], p[GS_PATH_MAX], first[GS_PATH_MAX], rel[96], *out, *conf, id[8];
	unsigned int nb;
	int rc;

	pve_host("vho", root, sizeof(root));
	for (unsigned int i = 0; i < 4; i++) {
		snprintf(id, sizeof(id), "%u", 641 + i);
		pve_vm(id, "machine: q35\n");
		rc = vmc("attach", id, NULL, NULL, 0, &out);
		CHECK(rc == 0, "VM %s takes a VF (rc=%d): %s", id, rc, out);
		free(out);
	}
	pve_vm("645", "machine: q35\n");
	rc = vmc("attach", "645", NULL, NULL, 0, &out);
	CHECK(rc == 3 && contains(out, "0000:03:00.4 is held by VM 641 (stopped)") && contains(out, "0000:03:00.7 is held by VM 644 (stopped)") &&
	      contains(out, "`sudo geforce-sriov vm detach 641 --vf 0000:03:00.4`"),
	      "every VF held: the refusal names the VMs and the detach command (rc=%d): %s", rc, out);
	free(out);
	pve_vm("647", "machine: q35\nargs: -device vfio-pci,host=0000:03:00.4\n");
	rc = vmc("attach", "645", NULL, "0000:03:00.4", 0, &out);
	CHECK(rc == 3 && contains(out, "0000:03:00.4 is already given to VM 641 (stopped), VM 647 (stopped, through its args: line)") &&
	      contains(out, "Free it first: `sudo geforce-sriov vm detach 641 --vf 0000:03:00.4`; remove it from the args: line of VM 647"),
	      "--vf of a VF two stopped VMs name: the refusal names both and how each frees it (rc=%d): %s", rc, out);
	free(out);

	pve_host("vcp", root, sizeof(root));
	make_card(sim.root, &topo_display, gpu_ada04, 0, "0/4");
	sim_enable_vfs("0000:04:00.0");
	for (unsigned int i = 4; i <= 7; i++) {
		char ty[16];

		snprintf(rel, sizeof(rel), "bus/pci/devices/0000:04:00.%u/nvidia/current_vgpu_type", i);
		snprintf(ty, sizeof(ty), "%u\n", 942u);
		sim_writef(rel, ty);
	}
	config_of(&pv_cfg, "bdfs=0000:03:00.0,0000:04:00.0\n");
	pve_vm("646", "machine: q35\n");
	pve_vm("647", "machine: q35\n");
	rc = vmc("attach", "646", "0000:04:00.0", NULL, 0, &out);
	conf = sim_text("etc/pve/qemu-server/646.conf");
	CHECK(rc == 0 && contains(conf, "hostpci0: 0000:04:00.4,mdev="), "--device of the Ada card: a VF of the Ada card (rc=%d): %s / %s", rc, out, conf ? conf : "");
	free(out);
	free(conf);

	/*
	 * VFs typed by hand with another type are the user's (D147): the Ada card has no free VF for its own type. Detects an attach that
	 * hands such a VF to a VM.
	 */
	for (unsigned int i = 5; i <= 7; i++) {
		snprintf(rel, sizeof(rel), "bus/pci/devices/0000:04:00.%u/nvidia/current_vgpu_type", i);
		sim_writef(rel, "777\n");
	}
	rc = vmc("attach", "647", "0000:04:00.0", NULL, 0, &out);
	CHECK(rc == 3 && contains(out, "0000:04:00.5 has vGPU type 777, set outside geforce-sriov"), "VFs typed by hand are not given (rc=%d): %s", rc, out);
	free(out);
	for (unsigned int i = 5; i <= 7; i++) {
		snprintf(rel, sizeof(rel), "bus/pci/devices/0000:04:00.%u/nvidia/current_vgpu_type", i);
		sim_writef(rel, "0\n");
	}
	rc = vmc("attach", "647", "0000:04:00.0", NULL, 0, &out);
	conf = sim_text("etc/pve/qemu-server/647.conf");
	CHECK(rc == 0 && contains(conf, "hostpci0: 0000:04:00.5,mdev="), "an untyped VF of the Ada card is the next one (rc=%d): %s / %s", rc, out, conf ? conf : "");
	free(out);
	free(conf);

	/* --vf alone names the card of that VF; an address no selected card has is refused; neither names --device. */
	pve_vm("649", "machine: q35\n");
	rc = vmc("attach", "649", NULL, "0000:04:00.6", 0, &out);
	conf = sim_text("etc/pve/qemu-server/649.conf");
	CHECK(rc == 0 && contains(conf, "hostpci0: 0000:04:00.6,mdev="), "--vf alone on two cards takes that VF (rc=%d): %s / %s", rc, out,
	      conf ? conf : "");
	free(out);
	free(conf);
	pve_vm("650", "machine: q35\n");
	rc = vmc("attach", "650", NULL, "0000:09:00.4", 0, &out);
	CHECK(rc == 3 && contains(out, "0000:09:00.4 is not a VF of a selected GPU") && !contains(out, "several GPUs are selected"),
	      "--vf of no selected card: refused, named (rc=%d): %s", rc, out);
	free(out);
	/* Neither --device nor --vf on two cards: the first card with a free VF, named; the next card once it is full; refused only when none has one. */
	rc = vmc("attach", "650", NULL, NULL, 0, &out);
	conf = sim_text("etc/pve/qemu-server/650.conf");
	CHECK(rc == 0 && contains(out, "Using 0000:03:00.0, the first selected GPU with a free VF") && contains(conf, "hostpci0: 0000:03:00.4,mdev="),
	      "no option on two cards: the first card with a free VF, named (rc=%d): %s / %s", rc, out, conf ? conf : "");
	free(out);
	free(conf);
	for (unsigned int i = 0; i < 4; i++) {
		snprintf(id, sizeof(id), "%u", 660 + i);
		pve_vm(id, "machine: q35\n");
		rc = vmc("attach", id, NULL, NULL, 0, &out);
		CHECK(rc == 0, "VM %s takes a free VF of either card (rc=%d): %s", id, rc, out);
		free(out);
	}
	conf = sim_text("etc/pve/qemu-server/663.conf");
	CHECK(contains(conf, "hostpci0: 0000:04:00.7,mdev="), "the first card full: the next card with a free VF: %s", conf ? conf : "");
	free(conf);
	pve_vm("664", "machine: q35\n");
	rc = vmc("attach", "664", NULL, NULL, 0, &out);
	CHECK(rc == 3 && contains(out, "no selected GPU has a free VF"), "every VF of both cards held: refused (rc=%d): %s", rc, out);
	free(out);

	/* A selected card with no VFs yet: the refusal says so and names activate, then the attach. */
	pve_host("vnv", root, sizeof(root));
	sim_writef("bus/pci/devices/0000:03:00.0/sriov_numvfs", "0\n");
	pve_vm("648", "machine: q35\n");
	sim_remove("sim.log");
	rc = vmc("attach", "648", NULL, NULL, 0, &out);
	CHECK(rc == 3 && contains(out, "0000:03:00.0 has no VFs yet") && contains(out, "`sudo geforce-sriov activate`, then `sudo geforce-sriov vm attach 648`") &&
	      !sim_text("sim.log"), "a card without VFs: refused, activate named (rc=%d): %s", rc, out);
	free(out);

	/* A VM definition or the mapping file that cannot be read: attach and detach refuse before any change. */
	pve_host("vun", root, sizeof(root));
	pve_vm("651", "machine: q35\n");
	pve_vm("652", "machine: q35\n");
	gs_pathf(p, sizeof(p), "%s/etc/pve/qemu-server/651.conf", sim.root);
	chmod(p, 0);
	sim_remove("sim.log");
	rc = vmc("attach", "652", NULL, NULL, 0, &out);
	backups(first, sizeof(first), &nb);
	conf = sim_text("etc/pve/qemu-server/652.conf");
	CHECK(rc == 3 && contains(out, "cannot read ") && contains(out, "651.conf") && contains(out, "`sudo geforce-sriov vm attach 652`") && !sim_text("sim.log") &&
	      nb == 0 && same_text(conf, "machine: q35\n"), "attach with an unreadable VM definition: refused, nothing changed (rc=%d): %s", rc, out);
	free(out);
	free(conf);
	rc = vmc("detach", "652", NULL, NULL, 0, &out);
	CHECK(rc == 3 && contains(out, "651.conf") && contains(out, "`sudo geforce-sriov vm detach 652`") && !sim_text("sim.log"),
	      "detach with an unreadable VM definition: refused (rc=%d): %s", rc, out);
	free(out);
	chmod(p, 0644);
	sim_writef("etc/pve/mapping/pci.cfg", "");
	gs_pathf(p, sizeof(p), "%s/etc/pve/mapping/pci.cfg", sim.root);
	chmod(p, 0);
	rc = vmc("attach", "652", NULL, NULL, 0, &out);
	CHECK(rc == 3 && contains(out, "pci.cfg") && !sim_text("sim.log"), "attach with an unreadable mapping file: refused, nothing run (rc=%d): %s", rc, out);
	free(out);
	chmod(p, 0644);
}
