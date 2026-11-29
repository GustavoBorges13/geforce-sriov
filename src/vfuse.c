// SPDX-License-Identifier: MIT
/*
 * Which VFs a VM uses: the one place that asks it (uninstall --unload). The
 * answer is gs_vf_users() of src/vm.c, the one "which VM holds this VF" reader of the package. It lists every device a VM names,
 * so a row counts only when its address is an NVIDIA VF on this host (it has a physfn and vendor 0x10de): a VM that holds a
 * network card or a USB controller is no reason to refuse. A vGPU type on a VF is not use.
 */
#include <stdio.h>

#include "gs_lifecycle.h"
#include "gs_vm.h"

static int nvidia_vf(const char *sys, const char *bdf)
{
	char p[GS_PATH_MAX];
	unsigned int vendor;

	return !gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/physfn", sys, bdf) && gs_exists(p) &&
	       !gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/vendor", sys, bdf) && !gs_read_hex(p, &vendor) && vendor == 0x10de;
}

int gs_vm_holds_vf(const struct gs_host *h, char *which, size_t len)
{
	static struct gs_vf_user u[GS_MAX_PFS * GS_VFS_MAX];
	char bad[GS_PATH_MAX];
	int n = gs_vf_users(h->root, u, GS_MAX_PFS * GS_VFS_MAX, bad, sizeof(bad));

	if (bad[0])
		return snprintf(which, len, "%.150s is unreadable, so it is not known whether a VM uses a VF", bad), -1;
	for (int i = 0; i < n; i++)
		if (u[i].holds && u[i].running && nvidia_vf(h->sys, u[i].vf))
			return snprintf(which, len, "VM %.40s (%.12s) holds %s", u[i].vmid, u[i].manager, u[i].vf), 1;
	return 0;
}
