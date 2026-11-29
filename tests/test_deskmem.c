// SPDX-License-Identifier: MIT
/*
 * The host display's memory against the VMs' (src/deskmem.c, D172): the warning's arithmetic and words, where the display's need
 * comes from (a display server measured with nvidia-smi, the documented floor, the console alone), and the VMs counted on a card.
 * Each CHECK names the failure it catches.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "gs_devices.h"
#include "gs_lifecycle.h"
#include "gs_vm.h"
#include "tmpdir.h"

static int failures;

#define CHECK(cond, ...)                                     \
	do {                                                 \
		if (!(cond)) {                               \
			fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
			fprintf(stderr, __VA_ARGS__);        \
			fputc('\n', stderr);                 \
			failures++;                          \
		}                                            \
	} while (0)

/* Two Blackwell types in NVIDIA's shape: DC-8Q (7808 + 320 MiB) and DC-4Q (3712 + 160 MiB). */
static const char xml[] =
	"<vgpuconfig>\n"
	"  <vgpuType id=\"1525\" name=\"NVIDIA RTX Pro 6000 Blackwell DC-8Q\" class=\"Quadro\">\n"
	"    <profileSize>0x200000000</profileSize>\n    <framebuffer>0x1E8000000</framebuffer>\n    <fbReservation>0x14000000</fbReservation>\n"
	"  </vgpuType>\n"
	"  <vgpuType id=\"1522\" name=\"NVIDIA RTX Pro 6000 Blackwell DC-4Q\" class=\"Quadro\">\n"
	"    <profileSize>0x100000000</profileSize>\n    <framebuffer>0xE8000000</framebuffer>\n    <fbReservation>0xA000000</fbReservation>\n"
	"  </vgpuType>\n"
	"</vgpuconfig>\n";

static char root[256], smi_answer[128];

static void put(const char *rel, const char *text)
{
	char p[512], *s;

	snprintf(p, sizeof(p), "%s/%s", root, rel);
	for (s = p + strlen(root) + 1; (s = strchr(s, '/')); s++) {
		*s = '\0';
		mkdir(p, 0755);
		*s = '/';
	}
	FILE *f = fopen(p, "w");

	if (!f || fputs(text, f) < 0 || fclose(f)) {
		perror(p);
		exit(1);
	}
}

static void link_at(const char *rel, const char *target)
{
	char p[512];

	snprintf(p, sizeof(p), "%s/%s", root, rel);
	unlink(p);
	if (symlink(target, p)) {
		perror(p);
		exit(1);
	}
}

/* nvidia-smi answers the memory query of 0000:04:00.0 with smi_answer; "" fails as a host without NVIDIA's driver does. */
static int fake_capture(const char *const argv[], char *out, size_t len)
{
	if (strcmp(argv[0], "nvidia-smi") || !smi_answer[0] || !argv[1] || strcmp(argv[1], "-i") || strcmp(argv[2], "0000:04:00.0") ||
	    strcmp(argv[3], "--query-gpu=memory.total,memory.used"))
		return -1;
	snprintf(out, len, "%s", smi_answer);
	return 0;
}

static int contains(const char *s, const char *what)
{
	return s && strstr(s, what) != NULL;
}

/* Plain user text: no em dash and no contraction. */
static int plain(const char *s)
{
	return !contains(s, "\xe2\x80\x94") && !contains(s, "n't");
}

static void arithmetic(void)
{
	struct gs_addr pf;
	struct gs_desk_need need = { .mib = GS_DESK_FLOOR_MIB, .card_mib = 16039, .desktop = 1 };
	unsigned int two[] = { 1525, 1525 }, mixed[] = { 1525, 1522, 1522 };
	char line[2048];

	gs_addr_parse("0000:04:00.0", &pf);
	CHECK(gs_vgpu_vm_mib(xml, 1525) == 8128 && gs_vgpu_vm_mib(xml, 1522) == 3872 && gs_vgpu_vm_mib(xml, 999) == 0,
	      "a VM's memory is its type's frame buffer plus its reserved memory: %u %u", gs_vgpu_vm_mib(xml, 1525), gs_vgpu_vm_mib(xml, 1522));
	/* The measured case (BW-TESTS Session 2): two DC-8Q VMs on the 16 GB card left Xorg too little; it did not start. */
	CHECK(gs_desk_mem_line(&pf, &need, xml, two, 2, line, sizeof(line)) == 1 &&
	      contains(line, "0000:04:00.0: the host desktop on this card needs 512 MiB of video memory (the floor documented for a display server: "
			     "Xorg does not start with 414 MiB free; nvidia-smi reads no display server on the card now)") &&
	      contains(line, "2 VMs of vGPU type 1525 (8128 MiB each, frame buffer plus reserved memory) take 16256 MiB of the card's 16039 MiB, "
			     "which leaves it nothing") &&
	      contains(line, "type.0000:04:00.0=ID") && contains(line, "vfs.0000:04:00.0=N") && contains(line, "host_desktop=off") && plain(line),
	      "two DC-8Q VMs and the desktop on 16 GB: warned with the numbers, the source and the fixes: %s", line);
	CHECK(gs_desk_mem_line(&pf, &need, xml, two, 1, line, sizeof(line)) == 0 && !line[0], "one DC-8Q leaves the desktop room: %s", line);
	/* A display server measured above the floor counts what it uses; mixed types are counted each. */
	need.mib = 900, need.measured = 1, need.now_mib = 900;
	snprintf(need.who, sizeof(need.who), "process 4242 (Xorg)");
	CHECK(gs_desk_mem_line(&pf, &need, xml, mixed, 3, line, sizeof(line)) == 1 &&
	      contains(line, "needs 900 MiB of video memory (what the display server (process 4242 (Xorg)) uses on the card now, read with nvidia-smi)") &&
	      contains(line, "3 VMs of different vGPU types (frame buffer plus reserved memory of each) take 15872 MiB of the card's 16039 MiB, "
			     "which leaves it 167 MiB"),
	      "a measured display server and mixed types: %s", line);
	/* The console alone: its own use, and display=off is the way to turn it off. */
	need = (struct gs_desk_need){ .mib = 300, .card_mib = 16039, .measured = 1, .now_mib = 300 };
	CHECK(gs_desk_mem_line(&pf, &need, xml, mixed, 3, line, sizeof(line)) == 1 && contains(line, "the host console on this card needs 300 MiB") &&
	      contains(line, "what the host console uses on the card now") && contains(line, "turn the host console off (display=off)"),
	      "the console alone: %s", line);
	/* Nothing is guessed: no need, no card memory, no table or a type the table does not size gives no line. */
	need.card_mib = 0;
	CHECK(!gs_desk_mem_line(&pf, &need, xml, two, 2, line, sizeof(line)), "unknown card memory: no line");
	need.card_mib = 16039;
	CHECK(!gs_desk_mem_line(&pf, &need, NULL, two, 2, line, sizeof(line)), "no table: no line");
	unsigned int unknown[] = { 1525, 999 };
	CHECK(!gs_desk_mem_line(&pf, &need, xml, unknown, 2, line, sizeof(line)), "an unsized type: no line");
	need.mib = 0;
	CHECK(!gs_desk_mem_line(&pf, &need, xml, two, 2, line, sizeof(line)), "no host display: no line");
}

/* Two VFs of 0000:04:00.0 (.4 typed 1525), the VMs 100 (.4), 101 (.5) and 102 (a VF of another card). */
static void vm_tree(void)
{
	static const char *const vfs[] = { "0000:04:00.4", "0000:04:00.5" };
	char rel[128];

	put("sys/bus/pci/devices/0000:04:00.0/sriov_numvfs", "2\n");
	for (unsigned int i = 0; i < 2; i++) {
		snprintf(rel, sizeof(rel), "sys/bus/pci/devices/%s/vendor", vfs[i]);
		put(rel, "0x10de\n");
		snprintf(rel, sizeof(rel), "sys/bus/pci/devices/%s/physfn", vfs[i]);
		link_at(rel, "../0000:04:00.0");
	}
	link_at("sys/bus/pci/devices/0000:04:00.0/virtfn0", "../0000:04:00.4");
	link_at("sys/bus/pci/devices/0000:04:00.0/virtfn1", "../0000:04:00.5");
	put("sys/bus/pci/devices/0000:04:00.4/nvidia/current_vgpu_type", "1525\n");
	put("etc/pve/qemu-server/100.conf", "hostpci0: 0000:04:00.4,mdev=nvidia-1525,pcie=1\n");
	put("etc/pve/qemu-server/101.conf", "hostpci0: 0000:04:00.5,mdev=nvidia-1522,pcie=1\n");
	put("etc/pve/qemu-server/102.conf", "hostpci0: 0000:09:00.4,mdev=nvidia-1525,pcie=1\n");
}

static void needs(void)
{
	char sys[300], proc[300];
	struct gs_host h;
	struct gs_config cfg;
	struct gs_card c;
	struct gs_desk_need need;

	gs_test_template(root, sizeof(root), "gs-deskmem-XXXXXX");
	if (!mkdtemp(root)) {
		perror(root);
		exit(1);
	}
	snprintf(sys, sizeof(sys), "%s/sys", root);
	snprintf(proc, sizeof(proc), "%s/proc", root);
	put("sys/bus/pci/devices/0000:04:00.0/vendor", "0x10de\n");
	put("proc/driver/nvidia/gpus/0000:04:00.0/information", "Model: \t\t NVIDIA\nDevice Minor: \t 0\n");
	memset(&h, 0, sizeof(h));
	h.sys = sys, h.proc = proc, h.root = root, h.capture = fake_capture;
	memset(&cfg, 0, sizeof(cfg));
	cfg.display = GS_DISPLAY_BOOT_GPU;
	cfg.host_desktop = GS_DESKTOP_ON;
	memset(&c, 0, sizeof(c));
	gs_addr_parse("0000:04:00.0", &c.pf);
	c.present = 1, c.boot_vga = 1, c.entry = &gs_devices[0];

	/* No display server runs: the documented floor, and the card's memory from nvidia-smi. */
	snprintf(smi_answer, sizeof(smi_answer), "16039, 9\n");
	gs_desk_need_read(&h, &cfg, &c, xml, &need);
	CHECK(need.desktop && !need.measured && need.mib == GS_DESK_FLOOR_MIB && need.card_mib == 16039, "no server: the floor (%u, measured %d)",
	      need.mib, need.measured);
	/* Xorg on the card (its /dev/nvidia0 is the card's minor) below the floor: measured, and the floor still counts. */
	put("proc/4242/comm", "Xorg\n");
	put("proc/4242/maps", "");
	put("proc/4242/fd/.made", "");
	link_at("proc/4242/fd/3", "/dev/nvidia0");
	snprintf(smi_answer, sizeof(smi_answer), "16039, 126\n");
	gs_desk_need_read(&h, &cfg, &c, xml, &need);
	CHECK(need.measured && need.now_mib == 126 && need.mib == GS_DESK_FLOOR_MIB && contains(need.who, "4242"),
	      "a light X server: measured %u, the floor counts (%u), who %s", need.now_mib, need.mib, need.who);
	/* Above the floor, what it uses counts. */
	snprintf(smi_answer, sizeof(smi_answer), "16039, 1200\n");
	gs_desk_need_read(&h, &cfg, &c, xml, &need);
	CHECK(need.measured && need.mib == 1200, "a heavy desktop counts what it uses: %u", need.mib);
	/* The X server on another card's minor is not this card's display: the floor again. */
	link_at("proc/4242/fd/3", "/dev/nvidia1");
	gs_desk_need_read(&h, &cfg, &c, xml, &need);
	CHECK(!need.measured && need.mib == GS_DESK_FLOOR_MIB, "a server on another card is not measured here: %u", need.mib);
	/* The console alone (host_desktop=off): what the card holds now. */
	cfg.host_desktop = GS_DESKTOP_OFF;
	snprintf(smi_answer, sizeof(smi_answer), "16039, 9\n");
	gs_desk_need_read(&h, &cfg, &c, xml, &need);
	CHECK(!need.desktop && need.measured && need.mib == 9, "the console alone: %u", need.mib);
	/* Without nvidia-smi the console's use is not known: no need is claimed. */
	smi_answer[0] = '\0';
	gs_desk_need_read(&h, &cfg, &c, xml, &need);
	CHECK(need.mib == 0, "the console unmeasured: no need (%u)", need.mib);
	/* The desktop without nvidia-smi: the floor, and the card's memory from the type table's record. */
	cfg.host_desktop = GS_DESKTOP_ON;
	c.fb_total_mib = 16039;
	gs_desk_need_read(&h, &cfg, &c, xml, &need);
	CHECK(need.mib == GS_DESK_FLOOR_MIB && need.card_mib == 16039, "no nvidia-smi: the floor (%u) and the recorded memory (%u)", need.mib,
	      need.card_mib);
	/* A running VM's frame buffer is in memory.used: what is left of it is the display's (7934 - 7808 = 126, BW-TESTS: VM104 plus the desktop). */
	link_at("proc/4242/fd/3", "/dev/nvidia0");
	vm_tree();
	put("var/run/qemu-server/100.pid", "5000\n");
	{
		static const char cmd[] = "/usr/bin/kvm\0-id\0" "100\0-device\0vfio-pci,host=0000:04:00.4,id=hostpci0\0";
		char p[512];
		FILE *f;

		snprintf(p, sizeof(p), "%s/proc/5000", root);
		mkdir(p, 0755);
		strcat(p, "/cmdline");
		if (!(f = fopen(p, "w")) || fwrite(cmd, 1, sizeof(cmd) - 1, f) != sizeof(cmd) - 1 || fclose(f)) {
			perror(p);
			exit(1);
		}
	}
	snprintf(smi_answer, sizeof(smi_answer), "16039, 7934\n");
	gs_desk_need_read(&h, &cfg, &c, xml, &need);
	CHECK(need.measured && need.now_mib == 126, "the running VM's frame buffer is not the display's: %u", need.now_mib);
	/* The VMs of the card: one per VF a VM names, a VM on another card's VF left out. */
	{
		struct gs_addr vf[2];
		unsigned int vf_type[2] = { 1525, 1522 }, out[8], n;

		gs_addr_parse("0000:04:00.4", &vf[0]);
		gs_addr_parse("0000:04:00.5", &vf[1]);
		n = gs_desk_vm_types(root, vf, vf_type, 2, out, 8);
		CHECK(n == 2 && out[0] == 1525 && out[1] == 1522, "two VMs on the card, one elsewhere: %u", n);
		n = gs_desk_vm_types(root, vf, vf_type, 1, out, 8);
		CHECK(n == 1 && out[0] == 1525, "the VMs of the first VF only: %u", n);
	}
	/* No host display on the card: nothing. */
	cfg.display = GS_DISPLAY_OFF;
	gs_desk_need_read(&h, &cfg, &c, xml, &need);
	CHECK(need.mib == 0, "display=off: no need (%u)", need.mib);
	cfg.display = GS_DISPLAY_BOOT_GPU;
	c.boot_vga = 0;
	gs_desk_need_read(&h, &cfg, &c, xml, &need);
	CHECK(need.mib == 0, "not the boot display with display=boot-gpu: no need (%u)", need.mib);
}

int main(void)
{
	arithmetic();
	needs();
	if (failures)
		fprintf(stderr, "test_deskmem: %d failure(s)\n", failures);
	else
		printf("test_deskmem: all checks passed\n");
	return failures ? 1 : 0;
}
