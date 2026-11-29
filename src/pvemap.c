// SPDX-License-Identifier: MIT
/*
 * Proxmox's own pve-nvidia-sriov@ units, which a Proxmox host may have enabled beside this package. The package only reads them.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>

#include "gs_internal.h"
#include "gs_vm.h"

/* ---- Proxmox's pve-nvidia-sriov@ units ----------------------------------------------------------------------------------- */

#define SRIOV_UNIT "pve-nvidia-sriov@"
#define SRIOV_CAND 24

static int sriov_known(char names[][GS_PVE_SRIOV_NAME], unsigned int n, const char *name)
{
	for (unsigned int i = 0; i < n; i++)
		if (!strcmp(names[i], name))
			return 1;
	return 0;
}

/* The instances whose symlink sits in a .wants directory of systemd's /etc and /run trees: an enabled instance of any device, found without asking. */
static unsigned int sriov_wants(const char *root, char names[][GS_PVE_SRIOV_NAME], unsigned int max)
{
	static const char *const trees[] = { "/etc/systemd/system", "/run/systemd/system" };
	unsigned int n = 0;

	for (unsigned int t = 0; t < 2; t++) {
		char dir[GS_PATH_MAX];
		struct dirent *de;
		DIR *d;

		if (gs_pathf(dir, sizeof(dir), "%s%s", root, trees[t]) || !(d = opendir(dir)))
			continue;
		while ((de = readdir(d))) {
			char wants[GS_PATH_MAX];
			struct dirent *le;
			DIR *w;
			size_t k = strlen(de->d_name);

			if (k < 6 || strcmp(de->d_name + k - 6, ".wants") || gs_pathf(wants, sizeof(wants), "%s/%s", dir, de->d_name) ||
			    !(w = opendir(wants)))
				continue;
			while ((le = readdir(w)))
				if (!strncmp(le->d_name, SRIOV_UNIT, strlen(SRIOV_UNIT)) && strlen(le->d_name) < GS_PVE_SRIOV_NAME &&
				    !sriov_known(names, n, le->d_name) && n < max)
					gs_copy(names[n++], GS_PVE_SRIOV_NAME, le->d_name);
			closedir(w);
		}
		closedir(d);
	}
	return n;
}

unsigned int gs_pve_sriov_enabled(const struct gs_host *h, const struct gs_config *cfg, char names[][GS_PVE_SRIOV_NAME], unsigned int max)
{
	char cand[SRIOV_CAND][GS_PVE_SRIOV_NAME];
	unsigned int n = 0, found = 0;

	if (max > SRIOV_CAND)
		max = SRIOV_CAND;
	/* The links first: they name an instance of any device. */
	n = sriov_wants(h->root ? h->root : "", cand, SRIOV_CAND);
	if (!h->capture) {
		/* No command layer (a fixture root): a link is the whole answer. */
		for (unsigned int i = 0; i < n && found < max; i++)
			gs_copy(names[found++], GS_PVE_SRIOV_NAME, cand[i]);
		return found;
	}
	/* With a command layer every candidate is asked: the template, the instance for every card, the instance of each selected card, and the links. */
	if (n < SRIOV_CAND && !sriov_known(cand, n, SRIOV_UNIT ".service"))
		snprintf(cand[n++], GS_PVE_SRIOV_NAME, SRIOV_UNIT ".service");
	if (n < SRIOV_CAND && !sriov_known(cand, n, SRIOV_UNIT "ALL.service"))
		snprintf(cand[n++], GS_PVE_SRIOV_NAME, SRIOV_UNIT "ALL.service");
	for (unsigned int i = 0; cfg && i < cfg->nbdfs && n < SRIOV_CAND; i++) {
		char unit[GS_PVE_SRIOV_NAME];

		snprintf(unit, sizeof(unit), SRIOV_UNIT "%s.service", cfg->bdfs[i].str);
		if (!sriov_known(cand, n, unit))
			gs_copy(cand[n++], GS_PVE_SRIOV_NAME, unit);
	}
	for (unsigned int i = 0; i < n && found < max; i++) {
		const char *argv[] = { "systemctl", "is-enabled", cand[i], NULL };
		char out[64];

		out[0] = '\0';
		h->capture(argv, out, sizeof(out));
		out[strcspn(out, "\n")] = '\0';
		if (!strcmp(out, "enabled") || !strcmp(out, "enabled-runtime"))
			gs_copy(names[found++], GS_PVE_SRIOV_NAME, cand[i]);
	}
	return found;
}

unsigned int gs_pve_sriov_print(const struct gs_host *h, const struct gs_config *cfg, const char *lead, const char *label, const char *indent)
{
	char names[8][GS_PVE_SRIOV_NAME];
	unsigned int n = gs_pve_sriov_enabled(h, cfg, names, 8);

	if (n)
		fputs(lead, stdout);
	for (unsigned int i = 0; i < n; i++)
		printf("%s%s%s is enabled. It is Proxmox's unit: at boot it runs NVIDIA's sriov-manage, before geforce-sriov-activate sets the VF count,\n"
		       "%s  so it enables the VFs first%s. geforce-sriov creates the VFs itself, so this unit is not needed. To turn it off, run:\n"
		       "%s    systemctl disable --now %s\n"
		       "%s  geforce-sriov never changes Proxmox's units.\n",
		       indent, label, names[i], indent, strstr(names[i], "@ALL.") ? " on every NVIDIA card, selected or not" : " on the card it names",
		       indent, names[i], indent);
	return n;
}
