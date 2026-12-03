/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Diagnostic helpers for geforce_sriov_plm.
 * Adapted from Zagitta/gpu-unlock (GPL-2.0-only).
 */
#ifndef GS_PLM_DIAGNOSTIC_H
#define GS_PLM_DIAGNOSTIC_H

#include <linux/printk.h>

#define PLM_NOTE(fmt, ...) pr_debug("geforce_sriov_plm: " fmt, ##__VA_ARGS__)

static inline int plm_diagnostic_result(int error, const char *file,
					const char *function, unsigned int line)
{
	if (error)
		PLM_NOTE("failure %s:%u %s error=%d\n", file, line, function, error);
	return error;
}

#define PLM_DIAG(result) plm_diagnostic_result((result), __FILE__, __func__, __LINE__)

#endif
