/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Firmware loading and integrity verification for geforce_sriov_plm.
 * Adapted from Zagitta/gpu-unlock (GPL-2.0-only).
 */
#ifndef GS_PLM_FIRMWARE_H
#define GS_PLM_FIRMWARE_H

#include "prep.h"
#include "recipes.h"

struct firmware;
struct pci_dev;

struct plm_device {
	struct pci_dev *pdev;
	const struct plm_family *family;
};

struct plm_firmware_bundle {
	const struct plm_fw_desc *key;
	const struct firmware *gsp;
	const struct firmware *boot;
	struct plm_span image_span;
	struct plm_span sig_span;
	struct plm_boot_desc boot_desc;
	struct plm_radix_plan radix;
	bool prepared;
	int error;
};

struct plm_loaded_booter {
	const struct plm_booter_desc *key;
	const struct firmware *fw;
	struct plm_booter_hdr hdr;
};

#define PLM_SHARED_SLOTS 2

struct plm_shared_fw {
	struct plm_firmware_bundle bundle[PLM_SHARED_SLOTS];
	struct plm_loaded_booter booter[PLM_SHARED_SLOTS];
};

static inline const struct plm_firmware_bundle *
plm_bundle_find(const struct plm_shared_fw *shared, const struct plm_fw_desc *fw)
{
	unsigned int i;

	if (!shared || !fw)
		return NULL;
	for (i = 0; i < PLM_SHARED_SLOTS; i++)
		if (shared->bundle[i].key == fw)
			return &shared->bundle[i];
	return NULL;
}

static inline const struct plm_loaded_booter *
plm_booter_find(const struct plm_shared_fw *shared, const struct plm_booter_desc *desc)
{
	unsigned int i;

	if (!shared || !desc)
		return NULL;
	for (i = 0; i < PLM_SHARED_SLOTS; i++)
		if (shared->booter[i].key == desc)
			return &shared->booter[i];
	return NULL;
}

int plm_fw_load_shared(const struct plm_device *device, struct plm_shared_fw *shared,
		       const char *fw_prefix);
void plm_fw_release_shared(struct plm_shared_fw *shared);

#endif
