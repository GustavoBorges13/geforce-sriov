/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * GFW completion assessment and PCI command/PMCSR helpers.
 * Adapted from Zagitta/gpu-unlock (GPL-2.0-only).
 */
#ifndef GS_PLM_GFW_EVAL_H
#define GS_PLM_GFW_EVAL_H

#include <linux/types.h>

#include "registers.h"

#define PLM_GFW_TIMEOUT_US       2050000u
#define PLM_GFW_PLM_LEVEL0       0x1u
#define PLM_GFW_BOOT_COMPLETED   0xffu
#define PLM_GFW_CPUCTL_HALTED    0x10u
#define PLM_PCI_COMMAND_MEMORY   0x2u
#define PLM_PCI_COMMAND_MASTER   0x4u
#define PLM_PCI_PM_CTRL_MASK     0x3u
#define PLM_PCI_PM_STATE_D0      0x0u

struct plm_gfw_sample {
	bool config_ok;
	u32 plm;
	u32 boot;
	u32 cpuctl;
};

/* 0 complete, -EAGAIN still running, -ENODEV inaccessible. */
int plm_gfw_assess(const struct plm_gfw_sample *sample);

/* Restore memory and bus-master bits while leaving other command bits alone. */
u16 plm_command_restore(u16 original, u16 live);

/* True when PMCSR reports D0. */
bool plm_pmcsr_d0(u16 pmcsr);

#endif
