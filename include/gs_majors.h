/* SPDX-License-Identifier: MIT */
/*
 * The NVIDIA host driver majors this release admits, one list for the CLI (include/gs_lifecycle.h), the identity hook
 * (include/gs_hook.h) and the driver step, whose copy make writes into scripts/gs-driver-limits.sh (GS_ADMITTED_MAJORS='580 620').
 * Every vGPU host build of an admitted major is admitted: the patch tool finds each site by its code window and refuses by name
 * when one is not there exactly once. The guest drivers of a host major are the Linux drivers of that major and the Windows drivers
 * of that major to GS_WINDOWS_MAJOR_SPAN above it (582.53 goes with 580.159.01, 621.14 with 620.70.04).
 */
#ifndef GS_MAJORS_H
#define GS_MAJORS_H

#include <ctype.h>
#include <stddef.h>
#include <stdlib.h>

#define GS_ADMITTED_MAJORS 580, 620
/*
 * The majors whose vGPU plugin takes the row plugin-gr-caps: host RM with
 * dc-gr-ws-caps sets grCapsBits[1] bit 2 on both R580 and R620, causing
 * periodic ~300 ms guest OpenGL pauses unless the plugin clears that bit.
 */
#define GS_GR_CAPS_MAJORS 580, 620
#define GS_WINDOWS_MAJOR_SPAN 2

static const unsigned long gs_admitted_majors[] = { GS_ADMITTED_MAJORS };
#define GS_ADMITTED_COUNT (sizeof(gs_admitted_majors) / sizeof(gs_admitted_majors[0]))

static inline int gs_major_admitted(unsigned long major)
{
	for (size_t i = 0; i < GS_ADMITTED_COUNT; i++)
		if (gs_admitted_majors[i] == major)
			return 1;
	return 0;
}

/* The major of a driver version "<digits>.<...>"; 0 when ver does not start that way. */
static inline unsigned long gs_version_major(const char *ver)
{
	char *dot;
	unsigned long major;

	if (!isdigit((unsigned char)ver[0]))
		return 0;
	major = strtoul(ver, &dot, 10);
	return *dot == '.' ? major : 0;
}

/* 1 when the driver version ver is of an admitted major. */
static inline int gs_version_admitted(const char *ver)
{
	return gs_major_admitted(gs_version_major(ver));
}

/* 1 when the plugin of driver version ver takes plugin-gr-caps (GS_GR_CAPS_MAJORS): the driver step then installs a patched copy. */
static inline int gs_version_gr_caps(const char *ver)
{
	static const unsigned long majors[] = { GS_GR_CAPS_MAJORS };
	unsigned long major = gs_version_major(ver);

	for (size_t i = 0; i < sizeof(majors) / sizeof(majors[0]); i++)
		if (majors[i] == major)
			return 1;
	return 0;
}

/* The admitted host major whose Windows guest drivers include version ver; 0 when none. */
static inline unsigned long gs_windows_host_major(const char *ver)
{
	unsigned long major = gs_version_major(ver);

	for (size_t i = 0; i < GS_ADMITTED_COUNT; i++)
		if (major >= gs_admitted_majors[i] && major <= gs_admitted_majors[i] + GS_WINDOWS_MAJOR_SPAN)
			return gs_admitted_majors[i];
	return 0;
}

#endif /* GS_MAJORS_H */
