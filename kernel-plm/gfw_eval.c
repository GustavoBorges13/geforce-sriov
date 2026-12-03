// SPDX-License-Identifier: GPL-2.0-only
/*
 * GFW completion assessment and PCI command/PMCSR helpers.
 * Adapted from Zagitta/gpu-unlock (GPL-2.0-only).
 */
#include <linux/errno.h>

#include "gfw_eval.h"

int plm_gfw_assess(const struct plm_gfw_sample *sample)
{
	if (!sample || !sample->config_ok)
		return -ENODEV;
	if (sample->plm == (u32)~0u || sample->boot == (u32)~0u ||
	    sample->cpuctl == (u32)~0u)
		return -ENODEV;
	if (!(sample->cpuctl & PLM_GFW_CPUCTL_HALTED))
		return -EAGAIN;
	if (!(sample->plm & PLM_GFW_PLM_LEVEL0))
		return -EAGAIN;
	if ((sample->boot & 0xffu) != PLM_GFW_BOOT_COMPLETED)
		return -EAGAIN;
	return 0;
}

u16 plm_command_restore(u16 original, u16 live)
{
	u16 mask = PLM_PCI_COMMAND_MEMORY | PLM_PCI_COMMAND_MASTER;

	return (live & (u16)~mask) | (original & mask);
}

bool plm_pmcsr_d0(u16 pmcsr)
{
	return (pmcsr & PLM_PCI_PM_CTRL_MASK) == PLM_PCI_PM_STATE_D0;
}
