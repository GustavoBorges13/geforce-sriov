/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Self-contained FIPS 180-4 SHA-256 helper for firmware digest verification.
 */
#ifndef GS_PLM_SHA256_H
#define GS_PLM_SHA256_H

#include <linux/types.h>

#define PLM_SHA256_DIGEST_SIZE 32

void plm_sha256(const u8 *data, size_t len, u8 out[PLM_SHA256_DIGEST_SIZE]);

#endif
