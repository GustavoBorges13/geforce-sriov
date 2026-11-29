// SPDX-License-Identifier: MIT
#include <ctype.h>
#include <dirent.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "gs_cardview.h"
#include "gs_hook.h"
#include "gs_lifecycle.h"
#include "gs_typetable.h"
#include "gs_internal.h"
#include "gs_vm.h"

/* ---- check: the CPU-RM host stack ----------------------------------------------------------- */

int gs_parse_vgpu_type(const char *value, unsigned int *out)
{
	unsigned long v;
	char *end;

	if (!value || value[0] < '1' || value[0] > '9')
		return -1;
	errno = 0;
	v = strtoul(value, &end, 10);
	if (errno || *end || v > GS_VGPU_TYPE_MAX)
		return -1;
	*out = (unsigned int)v;
	return 0;
}

/*
 * The verdict half of check_plugin, on a digest already taken; prints nothing. The plugin must be the copy the driver step
 * made: the digest its build record (record) holds as plugin_sha256, read at run time.
 */
int gs_plugin_verdict(const char *record, const char *path, const char *real, const char *sha, char *why, size_t len)
{
	char recorded[65];

	if (!gs_record_value(record, "plugin_sha256", recorded, sizeof(recorded)) || strlen(recorded) != 64)
		return snprintf(why, len, "%.300s (%.300s) has SHA-256 %s, and no build record (%.300s) names the patched plugin copy;\n"
				"`sudo geforce-sriov rebuild` makes it (" GS_DOCS_URL "driver-patch.md#revisions)", path, real, sha, record), -1;
	if (strcmp(sha, recorded) == 0)
		return 0;
	return snprintf(why, len, "%.300s (%.300s) has SHA-256 %s: not the patched plugin copy the driver step recorded,\n"
			"SHA-256 %s; run `sudo geforce-sriov rebuild` to replace it (" GS_DOCS_URL "driver-patch.md#revisions)",
			path, real, sha, recorded), -1;
}

const char *gs_plugin_kind(void)
{
	return "the patched plugin copy";
}

/* ---- check ------------------------------------------------------------------------------- */

/* nvidia-vgpud's journal of this boot (malloc), or NULL when it cannot be read. */
static char *vgpud_journal(const struct gs_host *h)
{
	const char *const argv[] = { "journalctl", "-u", "nvidia-vgpud", "-b", "--no-pager", "-o", "cat", "-n", "2000", NULL };
	char *out;

	if (!h->capture || !(out = calloc(1, 1 << 17)))
		return NULL;
	if (h->capture(argv, out, 1 << 17) != 0) {
		free(out);
		return NULL;
	}
	return out;
}

/*
 * 1 when nvidia-vgpud's journal of this boot says it does not support the card pf ("GPU not supported by vGPU at PCI Id:
 * 0:4:0:0 ..."): the manager then publishes zero types for it, and waiting for creatable_vgpu_types only wastes time. why gets
 * the sentence naming the card. 0 when the journal says nothing of it or cannot be read.
 */
int gs_vgpud_unsupported(const struct gs_host *h, const struct gs_addr *pf, char *why, size_t len)
{
	static const char key[] = "GPU not supported by vGPU at PCI Id: ";
	unsigned int dom, bus, dev, fn;
	char want[64], *out, *at;
	int found = 0;

	if (sscanf(pf->str, "%x:%x:%x.%x", &dom, &bus, &dev, &fn) != 4 || !(out = vgpud_journal(h)))
		return 0;
	snprintf(want, sizeof(want), "%x:%x:%x:%x", dom, bus, dev, fn);
	for (at = out; (at = strstr(at, key)); at += sizeof(key) - 1)
		if (strncmp(at + sizeof(key) - 1, want, strlen(want)) == 0 && !isxdigit((unsigned char)at[sizeof(key) - 1 + strlen(want)])) {
			found = 1;
			break;
		}
	free(out);
	if (found)
		snprintf(why, len, "%s: nvidia-vgpud reports \"GPU not supported by vGPU\" for this GPU, so NVIDIA's manager registers no vGPU\n"
			 "types for it. Run sudo geforce-sriov report and paste the report into " GS_REPORT_FORM_URL, pf->str);
	return found;
}

unsigned int gs_vgpud_refusals(const struct gs_host *h)
{
	static const char key[] = "failed to set vGPU config information";
	char *out = vgpud_journal(h);
	unsigned int n = 0;

	for (const char *at = out; at && (at = strstr(at, key)); at += sizeof(key) - 1)
		n++;
	free(out);
	return n;
}

unsigned int gs_mgr_framebuffers(const struct gs_host *h, struct gs_vf_fb *out, unsigned int max)
{
	static const char unit[] = "nvidia-vgpu-mgr[", start[] = "GPU PCI id ", tid[] = "vgpu_type_id=", size[] = "): Framebuffer: ";
	const char *const argv[] = { "journalctl", "-u", "nvidia-vgpu-mgr", "-b", "--no-pager", "-o", "short", "-r", "-n", "4000", NULL };
	struct {
		long pid;
		unsigned int mib;
	} fb[32];
	unsigned int nfb = 0, n = 0;
	char *text, *line, *save = NULL;

	if (!h->capture || !(text = calloc(1, 1 << 20)))
		return 0;
	if (h->capture(argv, text, 1 << 20) != 0) {
		free(text);
		return 0;
	}
	/* Newest first (-r, so a long journal drops the oldest starts): a VM's size comes before its start line, and the first start seen of a VF is its newest. */
	for (line = strtok_r(text, "\n", &save); line && n < max; line = strtok_r(NULL, "\n", &save)) {
		const char *p = strstr(line, unit), *q, *t;
		unsigned int d, b, s, f, k, seen = 0;
		char addr[GS_BDF_STR_SIZE];
		long pid;

		if (!p)
			continue;
		pid = strtol(p + sizeof(unit) - 1, NULL, 10);
		if ((q = strstr(line, size))) {
			fb[nfb % 32].pid = pid;
			fb[nfb % 32].mib = (unsigned int)(strtoull(q + sizeof(size) - 1, NULL, 16) >> 20);
			nfb++;
			continue;
		}
		if (!(q = strstr(line, start)) || !(t = strstr(line, tid)) || sscanf(q + sizeof(start) - 1, "%x:%x:%x.%x", &d, &b, &s, &f) != 4)
			continue;
		snprintf(addr, sizeof(addr), "%04x:%02x:%02x.%x", d, b, s, f);
		for (k = 0; k < n && !seen; k++)
			seen = strcmp(out[k].vf.str, addr) == 0;
		for (k = 0; !seen && k < nfb && k < 32; k++) {
			if (fb[k].pid != pid || gs_addr_parse(addr, &out[n].vf))
				continue;
			out[n].type = (unsigned int)strtoul(t + sizeof(tid) - 1, NULL, 10);
			out[n++].mib = fb[k].mib;
			break;
		}
	}
	free(text);
	return n;
}

int gs_vf_fb_line(const struct gs_vf_fb *fb, unsigned int n, const char *xml, const struct gs_addr *pf, const struct gs_addr *vf, unsigned int type,
		  char *buf, size_t len)
{
	unsigned long long want = xml ? gs_vgpu_framebuffer_mib(xml, type) : 0;
	unsigned int i;

	for (i = 0; i < n && strcmp(fb[i].vf.str, vf->str) != 0; i++)
		;
	if (i == n || fb[i].type != type || !want || fb[i].mib >= want)
		return 0;
	/* What caps it differs by generation (on Ada NVIDIA's fixed slot, which the ada-slot revision sizes): the readout is what the VF
	 * delivers, so the fix named is a type that fits it. */
	snprintf(buf, len, "%s (VF of %s): its VM got %u MiB of video memory at its last start, less than the %llu MiB of vGPU type %u, so the "
		 "guest shows the type's size but can use only %u MiB. Choose a type whose frame buffer is at most %u MiB with type.%s=ID", vf->str,
		 pf->str, fb[i].mib, want, type, fb[i].mib, fb[i].mib, pf->str);
	return 1;
}

/* The VFs of card k whose VM got less frame buffer than its type at its newest start this boot: one WARNING line each. Told, never judged. */
static void fb_short_lines(const struct gs_host *h, const struct gs_vgpu_card *k, unsigned int usable)
{
	struct gs_vf_fb fb[64];
	char p[GS_PATH_MAX], line[768], *xml;
	unsigned int j, n, any = 0;
	size_t len;

	if (gs_pathf(p, sizeof(p), "%s%s", h->root ? h->root : "", GS_VGPU_CONFIG) || gs_read_whole(p, &xml, &len, 64u << 20))
		return;
	for (j = 0; j < usable; j++)
		any |= gs_vgpu_framebuffer_mib(xml, k->vf_type[j]) != 0;
	n = any ? gs_mgr_framebuffers(h, fb, sizeof(fb) / sizeof(fb[0])) : 0;
	for (j = 0; j < usable; j++)
		if (gs_vf_fb_line(fb, n, xml, &k->pf, &k->vf[j], k->vf_type[j], line, sizeof(line)))
			printf("WARNING %s\n", line);
	free(xml);
}

/* One clause onto text, after a "; " when it holds one already; cut short when it does not fit. */
static void clause(char *text, size_t len, const char *fmt, ...) __attribute__((format(printf, 3, 4)));

static void clause(char *text, size_t len, const char *fmt, ...)
{
	size_t at = strlen(text);
	va_list ap;

	if (at && at + 2 < len)
		memcpy(text + at, "; ", 3), at += 2;
	va_start(ap, fmt);
	vsnprintf(text + at, len - at, fmt, ap);
	va_end(ap);
}

int gs_vf_ready(const char *sys, const char *vmroot, const struct gs_addr *vf, unsigned int expect, int laptop, char *text, size_t len)
{
	char drv[64], ctl[32], st[32], type[32], want[16], dir[GS_PATH_MAX], zero[256];
	unsigned int id08 = 0xffffffffu;
	int typed, nv, on, active, dead, normal;

	text[0] = '\0';
	gs_dev_driver(sys, vf->str, drv, sizeof(drv));
	gs_read_dev_attr(sys, vf->str, "power/control", ctl, sizeof(ctl));
	gs_read_dev_attr(sys, vf->str, "power/runtime_status", st, sizeof(st));
	typed = gs_read_dev_attr(sys, vf->str, "nvidia/current_vgpu_type", type, sizeof(type)) == 0 && type[0];
	snprintf(want, sizeof(want), "%u", expect);
	nv = strcmp(drv, "nvidia") == 0;
	on = strcmp(ctl, "on") == 0;
	active = strcmp(st, "active") == 0;
	/* A laptop VF's liveness: its revision/class dword (offset 0x08). Its IDs read ffff by design; a VF that does not answer reads ffffffff. */
	dead = laptop && (gs_pathf(dir, sizeof(dir), "%s/bus/pci/devices/%s", sys, vf->str) || gs_config_dword(dir, 0x08, &id08) ||
			  id08 == 0xffffffffu);
	if (nv && on && active && !dead && typed) {
		int named = vmroot ? gs_vf_named(vmroot, vf->str) : 1;

		/* A VF no VM names: its type is set when a VM is attached to it (NVIDIA's default), and a type set by hand is the user's. */
		if (named == 0) {
			if (strcmp(type, "0") == 0)
				gs_copy(text, len, "no vGPU type until a VM is attached (NVIDIA's default)");
			else if (strcmp(type, want) == 0)
				snprintf(text, len, "vGPU type %s", type);
			else
				snprintf(text, len, "vGPU type %s, set outside geforce-sriov, so `vm attach` does not choose it", type);
			return 2;
		}
		if (strcmp(type, want) == 0)
			return 1;
		/*
		 * Type 0 while its VM is stopped: Proxmox clears the type at stop and sets it from mdev= at the next start (VM-UX 4.4). A
		 * stopped VM whose line sets no type is told with the `vm attach` that fixes it (2): the VM is at fault, not the VF.
		 */
		if (strcmp(type, "0") == 0 && vmroot && (normal = gs_vf_type_zero_normal(vmroot, vf->str, zero, sizeof(zero)))) {
			gs_copy(text, len, zero);
			return normal;
		}
		/*
		 * The VM files cannot be read (at boot before Proxmox's pmxcfs mounts /etc/pve, or without root): type 0 is NVIDIA's default
		 * and Proxmox sets the type at a VM's start, so it is not judged as a fault.
		 */
		if (strcmp(type, "0") == 0 && named < 0) {
			gs_copy(text, len, "no vGPU type; the VM definitions cannot be read now, so whether a VM needs one is not known");
			return 2;
		}
	}
	if (!drv[0])
		clause(text, len, "it has no driver");
	else if (!nv)
		clause(text, len, "it is bound to %s, not nvidia", drv);
	if (!typed)
		clause(text, len, "its vGPU type cannot be read");
	else if (strcmp(type, "0") == 0)
		clause(text, len, "it has no vGPU type yet (it should have %u)", expect);
	else if (strcmp(type, want) != 0)
		clause(text, len, "it has vGPU type %s, not %u", type, expect);
	if (!on)
		clause(text, len, "its power control is %s, not on", ctl[0] ? ctl : "unreadable");
	if (!active && st[0])
		clause(text, len, "it is %s, not active", st);
	else if (!active)
		clause(text, len, "its power state cannot be read");
	if (dead)
		clause(text, len, "it does not answer (the GPU may have been powered off)");
	return 0;
}

int gs_check_vfs(const struct gs_host *h, const struct gs_config *cfg, const struct gs_activate_opts *o)
{
	const char *sys = h->sys;
	struct gs_vgpu_card *cards;
	unsigned int n = 0, i, j;
	int r, ready = 1, rebuild = 0;

	cards = calloc(GS_CFG_MAX_BDFS, sizeof(*cards));
	if (!cards)
		return GS_EXIT_FAIL;
	if ((r = gs_selection_verify(h, cfg, o))) {
		free(cards);
		return r;
	}
	if ((r = gs_select_cards(sys, cfg, o, cards, &n))) {
		free(cards);
		return r;
	}
	/* Mixed sizes the card refuses are no reason to start a VM: the same resolver and the same record as activation's. */
	{
		char why[512];

		if ((r = gs_vgpu_cards_plan(h, cfg, o, cards, n, 0, why, sizeof(why)))) {
			printf("NOT READY: %s\n", why);
			free(cards);
			return GS_EXIT_FAIL;
		}
	}
	/* An unfinished activate: the VF state read now may be about to change. */
	for (i = 0; i < 2; i++) {
		char p[GS_PATH_MAX];
		struct stat st;

		if (gs_pathf(p, sizeof(p), "%s/%s", i ? h->run_dir : h->state_dir, i ? GS_ACTIVATING_NAME : GS_ATTEMPT_NAME)) {
			printf("NOT READY: the %s path is too long\n", i ? GS_ACTIVATING_NAME : GS_ATTEMPT_NAME);
			free(cards);
			return GS_EXIT_FAIL;
		}
		if (lstat(p, &st) == 0) {
			printf("NOT READY: %s did not finish (%s exists); do not start a VM\n",
			       i ? "`sudo geforce-sriov activate` is running or" : "an earlier activation", p);
			free(cards);
			return GS_EXIT_FAIL;
		}
		if (errno != ENOENT) {
			printf("NOT READY: cannot tell whether %s exists: %s\n", p, strerror(errno));
			free(cards);
			return GS_EXIT_FAIL;
		}
	}
	/*
	 * The driver version and the driver step's build are reported; the build is judged only for the choices the host's selection
	 * needs now (gs_build_choices_stale()), the VF lines below decide the rest.
	 */
	{
		char ver[32], line[BUILD_LINE_MAX], loaded[256];
		struct gs_build b;

		gs_nvidia_version(h->proc, ver, sizeof(ver));
		if (ver[0])
			printf("driver: NVIDIA %s\n", ver);
		if (gs_build_identity(o->build, gs_is_live_root(sys), &b)) {
			gs_build_line(&b, line, sizeof(line));
			if (gs_loaded_line(sys, &b, loaded, sizeof(loaded)))
				printf("%s; %s\n", line, loaded);
			else
				printf("%s\n", line);
		}
		if (gs_build_choices_stale(o->build, sys, cfg, line, sizeof(line))) {
			printf("NOT READY: %s\n", line);
			ready = 0;
		}
	}
	for (i = 0; i < n; i++) {
		struct gs_vgpu_card *k = &cards[i];
		char why[512];
		struct gs_card c;
		unsigned int usable;
		int card_bad = 0;

		gs_card_inspect(sys, &k->pf, &c);
		if (strcmp(c.driver, "nvidia") != 0) {
			printf("NOT READY %s: the GPU %s%s, not nvidia\n", k->pf.str, c.driver[0] ? "is bound to " : "has no driver", c.driver);
			ready = 0;
			continue;
		}
		if (c.numvfs < 1) {
			printf("NOT READY %s: the GPU has no VFs yet. Run: sudo geforce-sriov activate\n", k->pf.str);
			ready = 0;
			continue;
		}
		if (gs_vf_list(sys, &k->pf, c.numvfs, k->vf, why, sizeof(why))) {
			printf("NOT READY %s\n", why);
			ready = 0;
			continue;
		}
		/* A laptop GPU powered off since its VFs were configured (warnings only; the VF lines decide). */
		{
			char lost[2][256];
			unsigned int nlost = gs_laptop_lost(sys, &c, lost);

			for (j = 0; j < nlost; j++)
				printf("WARNING %s\n", lost[j]);
		}
		usable = gs_vgpu_card_usable(k, c.numvfs);
		for (j = 0; j < c.numvfs; j++) {
			char drv[64], fix[1024], text[512];
			int ok;

			if (j >= usable) {
				printf("INFO %s (VF of %s): no vGPU type: %s\n", k->vf[j].str, k->pf.str, k->cap_why);
				continue;
			}
			ok = gs_vf_ready(sys, h->root, &k->vf[j], k->vf_type[j], c.entry && c.entry->laptop, text, sizeof(text));
			if (!ok)
				printf("NOT READY %s (VF of %s): %s\n", k->vf[j].str, k->pf.str, text);
			else if (text[0])
				printf("OK %s (VF of %s): %s\n", k->vf[j].str, k->pf.str, text);
			else
				printf("OK %s (VF of %s): vGPU type %u\n", k->vf[j].str, k->pf.str, k->vf_type[j]);
			gs_dev_driver(sys, k->vf[j].str, drv, sizeof(drv));
			if (gs_vf_driver_fix(k->vf[j].str, drv, fix, sizeof(fix)))
				printf("NOT READY %s: %s\n", k->vf[j].str, fix);
			if (!ok)
				ready = 0, card_bad = 1;
		}
		/* A card the manager refuses, or whose driver build accepts fewer VFs than the card presents, has VFs that cannot become
		 * ready: said by name, once, when a VF is not (the journal and the build are read only then). */
		if (card_bad) {
			char refused[640];
			struct gs_bw_raise raise;
			struct gs_build bb;

			if (gs_vgpud_unsupported(h, &k->pf, refused, sizeof(refused)))
				printf("NOT READY %s\n", refused);
			gs_blackwell_raise(h, cfg, gs_build_judged(o->build, gs_is_live_root(sys), &bb), &c, &raise);
			if (gs_bw_driver_short(&raise) && gs_bw_raise_line(&raise, refused, sizeof(refused)))
				printf("NOT READY %s: %s\n", k->pf.str, refused), rebuild = 1;
		}
		/* Whether the card's memory holds its VFs of their type: said once when the memory is not known (nothing was checked), and what each VM
		 * got at its last start where the vGPU manager logged it. Told, never judged. */
		if (usable && k->fit_unread[0])
			printf("WARNING %s: %s\n", k->pf.str, k->fit_unread);
		fb_short_lines(h, k, usable);
		/* Ada: where the video memory of a VM comes from, against what the card's host use asks for (D183). Told, never judged. */
		if (k->generation == GS_ADA) {
			char line[768];

			gs_ada_placement_line(sys, &k->pf, c.numvfs, gs_card_ada_host_use(cfg, &c), line, sizeof(line));
			printf("INFO %s: %s\n", k->pf.str, line);
		}
	}
	/* An activate that started during the reads: what was read above may be changing. */
	for (i = 0; i < 2; i++) {
		char p[GS_PATH_MAX];
		struct stat st;

		if (gs_pathf(p, sizeof(p), "%s/%s", i ? h->run_dir : h->state_dir, i ? GS_ACTIVATING_NAME : GS_ATTEMPT_NAME)) {
			printf("NOT READY: the %s path is too long\n", i ? GS_ACTIVATING_NAME : GS_ATTEMPT_NAME);
			free(cards);
			return GS_EXIT_FAIL;
		}
		if (lstat(p, &st) == 0) {
			printf("NOT READY: %s started during the check (%s appeared); the readings above do not count; do not start a VM\n",
			       i ? "`sudo geforce-sriov activate`" : "an activation", p);
			free(cards);
			return GS_EXIT_FAIL;
		}
		if (errno != ENOENT) {
			printf("NOT READY: cannot tell whether %s exists: %s; the readings above do not count\n", p,
			       strerror(errno));
			free(cards);
			return GS_EXIT_FAIL;
		}
	}
	free(cards);
	if (!ready)
		fprintf(stderr, "geforce-sriov: not ready: do not start a VM on a VF marked NOT READY. %s\n",
			rebuild ? "Run: sudo geforce-sriov rebuild, then reboot (it builds the driver for this VF count)" :
			"Stop the VMs that use a vGPU, then run: sudo geforce-sriov activate. Then run sudo geforce-sriov vm check: it names "
			"the `vm attach` that a VM still needs");
	return ready ? GS_EXIT_OK : GS_EXIT_FAIL;
}

/* NVIDIA's management library as nvidia-smi loads it: the first libnvidia-ml.so.1 of the library directories below root, with what it links to. */
static void nvml_library(const char *root, char *buf, size_t len)
{
	static const char *const dirs[] = { "/usr/lib/x86_64-linux-gnu", "/usr/lib64", "/usr/lib" };
	char p[GS_PATH_MAX], to[GS_PATH_MAX];
	struct stat st;

	for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
		ssize_t n;

		if (gs_pathf(p, sizeof(p), "%s%s/libnvidia-ml.so.1", root, dirs[i]) || lstat(p, &st) != 0)
			continue;
		if ((n = readlink(p, to, sizeof(to) - 1)) > 0) {
			to[n] = '\0';
			snprintf(buf, len, "%s/libnvidia-ml.so.1, which links to %s", dirs[i], to);
		} else {
			snprintf(buf, len, "%s/libnvidia-ml.so.1", dirs[i]);
		}
		return;
	}
	snprintf(buf, len, "libnvidia-ml.so.1, which is in none of /usr/lib/x86_64-linux-gnu, /usr/lib64 and /usr/lib");
}

/*
 * The management-library preflight: each selected GPU on nvidia that nvidia-smi (rc, its text smi) cannot read gets the card's memory line
 * (gs_card_unread_line()) and that Proxmox, which checks the vGPU type through the same library, fails to start its VMs for that reason.
 */
static void nvml_lines(const struct gs_host *h, const struct gs_config *cfg, int rc, const char *smi)
{
	char lib[2 * GS_PATH_MAX + 64] = "";

	for (unsigned int i = 0; i < cfg->nbdfs; i++) {
		struct gs_card c;
		char line[512];

		gs_card_inspect(h->sys, &cfg->bdfs[i], &c);
		if (!c.present || strcmp(c.driver, "nvidia") != 0 || (rc == 0 && gs_smi_card_mib(smi, &c.pf)))
			continue;
		c.ntypes = 0;
		c.fb_total_mib = 0;
		if (rc)
			gs_card_unread_reason(&c, smi, rc);
		else
			snprintf(c.mem_unread, sizeof(c.mem_unread), "it does not list this GPU");
		if (!gs_card_unread_line(&c, line, sizeof(line)))
			continue;
		if (!lib[0])
			nvml_library(h->root ? h->root : "", lib, sizeof(lib));
		printf("WARNING %s: %s. Proxmox VM starts fail for the same reason: Proxmox checks the vGPU type through NVIDIA's management library, "
		       "the one nvidia-smi loads (%s)\n", c.pf.str, line, lib);
	}
}

int gs_check_command(const struct gs_host *h, const struct gs_config *cfg, const struct gs_activate_opts *o)
{
	int rc;

	/* A boot with geforce_sriov.skip has no NVIDIA driver, and check (run by the guests unit at boot too) runs no NVIDIA tool there. */
	if (h->proc && gs_cmdline_skip(h->proc)) {
		printf("NOT READY: geforce_sriov.skip is on the kernel command line, so this boot has no NVIDIA driver and no VF; "
		       "check runs no NVIDIA tool. Remove geforce_sriov.skip, then reboot the machine\n");
		return GS_EXIT_FAIL;
	}
	rc = gs_check_vfs(h, cfg, o);

	/*
	 * Read only, told and never judged: whether nvidia-smi (NVIDIA's management library) reads each GPU, whether NVIDIA's daemon
	 * published every type of the generated table, and whether the VMs of a card leave its host display the memory it needs (D172).
	 * Judged: a type table that cannot be generated, is not written or keeps NVIDIA's counts (nvidia-vgpud then does not start, or
	 * serves counts the build does not size VMs for).
	 */
	if (h->capture) {
		char smi[4096];
		int smi_rc = gs_smi_memory(h, smi, sizeof(smi));

		nvml_lines(h, cfg, smi_rc, smi);
		if (gs_type_table_check(h, cfg, smi_rc ? "" : smi) && rc == GS_EXIT_OK)
			rc = GS_EXIT_FAIL;
		gs_type_table_published(h, cfg, stdout, "WARNING ");
		gs_desk_mem_print(h, cfg, NULL, stdout, "WARNING ");
	}
	/* The subsystem the identity hook presents each GPU with against the table's sections (D171): a GPU without its section is offered
	 * nothing, so this one fails the check. */
	if (gs_type_table_presented_check(h->sys, cfg, h->state_dir, stdout, "FAIL ") && rc == GS_EXIT_OK)
		rc = GS_EXIT_FAIL;
	/*
	 * D177: equal or fixed share on a GPU that shows the host display fails the check, as activate refuses it. D182: with host CUDA on,
	 * each GPU under equal or fixed share is a warning, as host CUDA does not run there.
	 */
	for (unsigned int i = 0; i < cfg->nbdfs; i++) {
		struct gs_sched s = gs_config_sched_for(cfg, cfg->bdfs[i].str);
		struct gs_card c;
		char why[600];

		gs_card_inspect(h->sys, &cfg->bdfs[i], &c);
		if (gs_sched_display_refusal(cfg, &c, 0, why, sizeof(why))) {
			printf("FAIL %s\n", why);
			rc = rc == GS_EXIT_OK ? GS_EXIT_FAIL : rc;
		}
		if (cfg->host_cuda == GS_SW_ON && gs_sched_host_cuda_warning(&s, cfg->bdfs[i].str, why, sizeof(why)))
			printf("WARNING %s\n", why);
	}

	/*
	 * Proxmox's own unit that enables the VFs at boot, before the package sets their count: told, never judged and never changed. Only the
	 * `check` command asks: activate runs gs_check_vfs too, and a boot run must add no command.
	 */
	gs_pve_sriov_print(h, cfg, "", "WARN ", "");
	return rc;
}

int gs_cmd_check(const struct gs_activate_opts *o)
{
	const char *path = gs_config_path();
	struct gs_config cfg;
	char err[512];

	if (gs_config_load(path, &cfg, err, sizeof(err))) {
		fprintf(stderr, "geforce-sriov: config: %s: %s\n", path, err);
		return GS_EXIT_REFUSED;
	}
	if (cfg.nbdfs == 0) {
		fprintf(stderr, "geforce-sriov: no GPU is set up for VMs yet. Run: " GS_NEXT_SETUP "\n");
		return GS_EXIT_REFUSED;
	}
	/* vgpud's ExecStartPre: the read-only admission predicate, without the per-VF report. */
	if (o->daemon_ready)
		return gs_daemon_ready(&gs_host_live, &cfg, o);
	return gs_check_command(&gs_host_live, &cfg, o);
}
