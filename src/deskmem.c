// SPDX-License-Identifier: MIT
/*
 * The host display's video memory against the VMs' (D172). A display server that cannot get its memory on a full card does not
 * start, and the display manager restarts it again and again: measured on a 16 GB Blackwell with two DC-8Q VMs, 414 MiB were
 * left, Xorg failed in AddScreen/ScreenInit, lightdm restarted 13 times in a minute, and NVIDIA's driver on the card stayed
 * degraded until a cold boot. setup, `vm attach` and check count what the host display needs on a card against the frame
 * buffer plus the reserved memory of each VM's type (vgpuConfig.xml) and warn, never refuse, before the VMs would leave the
 * display less than that.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gs_internal.h"
#include "gs_lifecycle.h"
#include "gs_vm.h"

unsigned int gs_vgpu_vm_mib(const char *xml, unsigned int type)
{
	unsigned long long fb = xml ? gs_vgpu_framebuffer_mib(xml, type) : 0;

	return fb ? (unsigned int)(fb + gs_vgpu_reservation_mib(xml, type)) : 0;
}

/* The frame buffer that the running VMs of pf's VFs hold now (nvidia-smi counts it in memory.used): their VF's type in xml. */
static unsigned int running_fb(const struct gs_host *h, const struct gs_addr *pf, const char *xml)
{
	struct gs_addr vf[GS_VFS_MAX];
	struct gs_vf_user *rows;
	char p[GS_PATH_MAX], why[256], unreadable[GS_PATH_MAX];
	unsigned int numvfs = 0, sum = 0;
	int n;

	if (!xml || gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/sriov_numvfs", h->sys, pf->str) || gs_read_uint(p, &numvfs) || !numvfs)
		return 0;
	numvfs = numvfs < GS_VFS_MAX ? numvfs : GS_VFS_MAX;
	if (gs_vf_list(h->sys, pf, numvfs, vf, why, sizeof(why)) || !(rows = calloc(GS_MAX_PFS * GS_VFS_MAX, sizeof(*rows))))
		return 0;
	n = gs_vf_users(h->root ? h->root : "", rows, GS_MAX_PFS * GS_VFS_MAX, unreadable, sizeof(unreadable));
	for (unsigned int j = 0; j < numvfs; j++)
		for (int i = 0; i < n; i++)
			if (rows[i].running && rows[i].holds && strcmp(rows[i].vf, vf[j].str) == 0) {
				sum += (unsigned int)gs_vgpu_framebuffer_mib(xml, gs_vm_vf_type(h->sys, vf[j].str));
				break;
			}
	free(rows);
	return sum;
}

void gs_desk_need_read(const struct gs_host *h, const struct gs_config *cfg, const struct gs_card *c, const char *xml, struct gs_desk_need *out)
{
	const char *argv[] = { "nvidia-smi", "-i", c->pf.str, "--query-gpu=memory.total,memory.used", "--format=csv,noheader,nounits", NULL };
	unsigned int total, used, vms;
	char smi[256];
	int server;

	memset(out, 0, sizeof(*out));
	if (!c->entry || !gs_display_console(cfg, c))
		return;
	out->desktop = cfg->host_desktop != GS_DESKTOP_OFF;
	out->card_mib = c->fb_total_mib;
	if (h->capture && h->capture(argv, smi, sizeof(smi)) == 0 && sscanf(smi, "%u, %u", &total, &used) == 2 && total) {
		out->card_mib = total;
		server = gs_desktop_session(h->sys, h->proc, &c->pf, out->who, sizeof(out->who));
		out->desktop |= server;
		vms = running_fb(h, &c->pf, xml);
		out->now_mib = used > vms ? used - vms : 0;
		/* The console alone draws into what it holds now; a display server is measured only while it runs. */
		out->measured = server || !out->desktop;
	}
	if (!out->desktop)
		out->mib = out->measured ? out->now_mib : 0;
	else
		out->mib = out->measured && out->now_mib > GS_DESK_FLOOR_MIB ? out->now_mib : GS_DESK_FLOOR_MIB;
}

/* Where the need comes from, one clause. */
static void need_source(const struct gs_desk_need *need, char *buf, size_t len)
{
	if (!need->desktop)
		snprintf(buf, len, "what the host console uses on the card now, read with nvidia-smi");
	else if (need->measured && need->now_mib > GS_DESK_FLOOR_MIB)
		snprintf(buf, len, "what the display server (%s) uses on the card now, read with nvidia-smi", need->who);
	else if (need->measured)
		snprintf(buf, len, "the floor documented for a display server: Xorg does not start with %u MiB free; the display server (%s) uses "
			 "%u MiB now, read with nvidia-smi, but needs more while it starts", GS_DESK_FAILED_MIB, need->who, need->now_mib);
	else
		snprintf(buf, len, "the floor documented for a display server: Xorg does not start with %u MiB free; nvidia-smi reads no display "
			 "server on the card now", GS_DESK_FAILED_MIB);
}

int gs_desk_mem_line(const struct gs_addr *pf, const struct gs_desk_need *need, const char *xml, const unsigned int *types, unsigned int n,
		     char *buf, size_t len)
{
	unsigned int sum = 0, one, same = 1;
	char source[512], what[160], left[48];

	if (len)
		buf[0] = '\0';
	if (!need->mib || !need->card_mib || !xml || !n)
		return 0;
	for (unsigned int i = 0; i < n; i++) {
		if (!(one = gs_vgpu_vm_mib(xml, types[i])))
			return 0; /* a type the table does not size: nothing is counted */
		sum += one;
		same &= types[i] == types[0];
	}
	if (sum < need->card_mib && need->card_mib - sum >= need->mib)
		return 0;
	if (same)
		snprintf(what, sizeof(what), "%u VM%s of vGPU type %u (%u MiB each, frame buffer plus reserved memory) take%s", n, n == 1 ? "" : "s",
			 types[0], gs_vgpu_vm_mib(xml, types[0]), n == 1 ? "s" : "");
	else
		snprintf(what, sizeof(what), "%u VMs of different vGPU types (frame buffer plus reserved memory of each) take", n);
	if (sum < need->card_mib)
		snprintf(left, sizeof(left), "%u MiB", need->card_mib - sum);
	else
		snprintf(left, sizeof(left), "nothing");
	need_source(need, source, sizeof(source));
	snprintf(buf, len, "%s: the host %s on this card needs %u MiB of video memory (%s), and %s %u MiB of the card's %u MiB, which leaves it "
		 "%s. A display server that cannot get its memory does not start, and the card's driver can stay degraded until a reboot. "
		 "Choose a smaller type (type.%s=ID), fewer VMs (vfs.%s=N, or start fewer of them), or turn the host %s off (%s)",
		 pf->str, need->desktop ? "desktop" : "console", need->mib, source, what, sum, need->card_mib, left, pf->str, pf->str,
		 need->desktop ? "desktop" : "console", need->desktop ? "host_desktop=off" : "display=off");
	return 1;
}

/* The index of address s among the n VFs, or n. */
static unsigned int vf_index(const struct gs_addr *vf, unsigned int n, const char *s)
{
	unsigned int j = 0;

	while (j < n && strcmp(vf[j].str, s) != 0)
		j++;
	return j;
}

static int same_vm(const struct gs_vf_user *a, const struct gs_vf_user *b)
{
	return strcmp(a->vmid, b->vmid) == 0 && strcmp(a->manager, b->manager) == 0;
}

unsigned int gs_desk_vm_types(const char *root, const struct gs_addr *vf, const unsigned int *vf_type, unsigned int nvf, unsigned int *out,
			      unsigned int max)
{
	struct gs_vf_user *rows = calloc(GS_MAX_PFS * GS_VFS_MAX, sizeof(*rows));
	char unreadable[GS_PATH_MAX];
	unsigned int n, k = 0;
	int r;

	if (!rows)
		return 0;
	r = gs_vf_users(root, rows, GS_MAX_PFS * GS_VFS_MAX, unreadable, sizeof(unreadable));
	n = r > 0 ? (unsigned int)r : 0;
	/* A VF a VM holds counts once. */
	for (unsigned int j = 0; j < nvf && k < max; j++)
		for (unsigned int i = 0; i < n; i++)
			if (rows[i].holds && strcmp(rows[i].vf, vf[j].str) == 0) {
				out[k++] = vf_type[j];
				break;
			}
	/* A VM that holds no VF of the card and has candidates on it (a mapping of a stopped VM) counts once, with its first candidate's type. */
	for (unsigned int i = 0; i < n && k < max; i++) {
		unsigned int at = vf_index(vf, nvf, rows[i].vf);
		int first = !rows[i].holds && at < nvf;

		for (unsigned int e = 0; e < n && first; e++)
			if (e != i && same_vm(&rows[e], &rows[i]) && vf_index(vf, nvf, rows[e].vf) < nvf && (rows[e].holds || e < i))
				first = 0;
		if (first)
			out[k++] = vf_type[at];
	}
	free(rows);
	return k;
}

unsigned int gs_desk_mem_print(const struct gs_host *h, const struct gs_config *cfg, const struct gs_addr *pf, FILE *out, const char *prefix)
{
	struct gs_vm_card *cards = calloc(GS_CFG_MAX_BDFS, sizeof(*cards));
	char p[GS_PATH_MAX], line[2048], *xml = NULL;
	unsigned int ncards, said = 0;
	size_t len;

	if (!cards || gs_pathf(p, sizeof(p), "%s%s", h->root ? h->root : "", GS_VGPU_CONFIG) || gs_read_whole(p, &xml, &len, 64u << 20)) {
		free(cards);
		return 0;
	}
	ncards = gs_vm_cards(h, cfg, cards, GS_CFG_MAX_BDFS);
	for (unsigned int i = 0; i < ncards; i++) {
		struct gs_vm_card *k = &cards[i];
		unsigned int types[GS_VFS_MAX], n;
		struct gs_desk_need need;
		struct gs_card c;

		if (pf && strcmp(pf->str, k->pf.str) != 0)
			continue;
		gs_card_inspect(h->sys, &k->pf, &c);
		if (!c.entry || !gs_display_console(cfg, &c))
			continue;
		gs_card_types_load(h, &c);
		n = gs_desk_vm_types(h->root ? h->root : "", k->vf, k->vf_type, k->usable, types, GS_VFS_MAX);
		gs_desk_need_read(h, cfg, &c, xml, &need);
		if (gs_desk_mem_line(&k->pf, &need, xml, types, n, line, sizeof(line)))
			fprintf(out, "%s%s\n", prefix, line), said++;
	}
	free(xml);
	free(cards);
	return said;
}
