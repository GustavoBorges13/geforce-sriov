/* SPDX-License-Identifier: MIT */
/*
 * What the test fixtures' simulated cards say about their VF BARs, one table of three generations. The package itself reads
 * every VF BAR size from the card (include/gs_window.h); this table is the hardware the fixtures stand in for: the sizes the
 * simulated all-ones BAR sizing returns, and the type bits of the BAR registers of the SR-IOV capability the fixtures write.
 * The numbers are those of the lab cards (RTX 3080 Arm I, RTX 4070 SUPER, RTX 5060 Ti).
 */
#ifndef GS_TEST_FX_VFBAR_H
#define GS_TEST_FX_VFBAR_H

#include "gs_devices.h"

/* Per-VF sizes in bytes, not the aggregate PF resource rows. */
struct gs_vf_bar_size {
	unsigned int bar;
	unsigned long long bytes;
	int prefetchable;
	const char *source;
};

/* Returns 1 for a known layout and 0 for no entry. */
static inline int gs_vf_bar_size_lookup(unsigned int generation, unsigned int bar,
					struct gs_vf_bar_size *out)
{
	static const unsigned long long sizes[] = { 262144ull, 268435456ull, 33554432ull };
	unsigned int index;
	const char *source;

	if (generation == GS_AMPERE)
		source = "RTX 3080 Arm I PF resource rows";
	else if (generation == GS_ADA)
		source = "RTX 4070 SUPER prepared PF resource rows (ada-4070-survey)";
	else if (generation == GS_BLACKWELL)
		source = "RTX 5060 Ti SR-IOV capability (VF BAR0, BAR2 and BAR4, each 64-bit: resource indices 7, 9 and 11)";
	else
		return 0;
	if (generation == GS_BLACKWELL) {
		/* 64-bit register pairs 0-1, 2-3 and 4-5, every one above 4 GiB, so all three are prefetchable. */
		if (bar != 0 && bar != 2 && bar != 4)
			return 0;
		index = bar / 2;
	} else if (bar == 0) {
		index = 0;
	} else if (bar == 1) {
		index = 1;
	} else if (bar == 3) {
		index = 2;
	} else {
		return 0;
	}
	if (out) {
		out->bar = bar;
		out->bytes = sizes[index];
		out->prefetchable = generation == GS_BLACKWELL || bar != 0;
		out->source = source;
	}
	return 1;
}

#endif
