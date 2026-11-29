/* SPDX-License-Identifier: MIT */
/*
 * NVIDIA's vGPU software download for Linux KVM (src/bundle.c): the zip NVIDIA-GRID-Linux-KVM-<host>-<linux guest>-<windows guest>.zip,
 * or the folder of that name a user unpacked it into. Setup takes three files from it and ignores the rest:
 *   Host_Drivers/NVIDIA-Linux-x86_64-<host>-vgpu-kvm.run                      the vGPU host driver
 *   Guest_Drivers/NVIDIA-Linux-x86_64-<linux guest>-grid.run                  the Linux guest driver, also the host's Linux driver package
 *   Guest_Drivers/<windows guest>_grid_win*_64bit_international.exe           the Windows guest driver
 * The zip is read by its central directory; nothing in it is run. A member is unpacked by python3 (its zipfile module), else by
 * unzip, streamed to a .part file whose SHA-256 and CRC-32 are computed on the way, and renamed only when both are right.
 */
#ifndef GS_BUNDLE_H
#define GS_BUNDLE_H

#include <stddef.h>

#include "gs_lifecycle.h"

#define GS_BUNDLE_PREFIX "NVIDIA-GRID-Linux-KVM-"
#define GS_BUNDLE_VER_MAX 32

enum gs_bundle_part { GS_BUNDLE_HOST, GS_BUNDLE_LINUX, GS_BUNDLE_WINDOWS, GS_BUNDLE_PARTS };

struct gs_bundle_member {
	char name[256];          /* the member's name in the zip, or its path below the folder */
	unsigned long long size; /* uncompressed size; for a folder the file's size */
	unsigned long crc;       /* the CRC-32 the zip records; 0 for a folder */
};

struct gs_bundle {
	char path[GS_PATH_MAX];
	int dir;                                             /* the unpacked folder, not the zip */
	char version[GS_BUNDLE_PARTS][GS_BUNDLE_VER_MAX];    /* host, Linux guest, Windows guest: from the name, equal to each member's */
	struct gs_bundle_member m[GS_BUNDLE_PARTS];
};

enum gs_bundle_kind { GS_BUNDLE_NOT, GS_BUNDLE_LINUX_KVM, GS_BUNDLE_OTHER_KVM };

/*
 * What a file or folder name is: GS_BUNDLE_LINUX_KVM for NVIDIA-GRID-Linux-KVM-<v>-<v>-<v>.zip (a folder: the same without .zip), with the
 * three versions in ver when ver is not NULL; GS_BUNDLE_OTHER_KVM for another KVM download of NVIDIA's (NVIDIA-GRID-Ubuntu-KVM-...,
 * NVIDIA-GRID-RHEL-KVM-...), whose host driver is a .deb or .rpm package and not the .run setup installs; GS_BUNDLE_NOT otherwise.
 */
enum gs_bundle_kind gs_bundle_name(const char *base, int is_dir, char ver[GS_BUNDLE_PARTS][GS_BUNDLE_VER_MAX]);

/*
 * Read the bundle at path (the zip, or the folder: it holds Host_Drivers/ and Guest_Drivers/). 0 when it holds exactly one file of each
 * part, each of the version its name states and of the release this version admits (host and Linux guest GS_HOST_MAJOR, Windows guest
 * 580 to 582); else -1 with one plain sentence in why.
 */
int gs_bundle_open(const char *path, struct gs_bundle *b, char *why, size_t wl);

/* The SHA-256 the table records for this part of the bundle's versions; NULL when the version has no recorded digest. */
const char *gs_bundle_known_sha(const struct gs_bundle *b, enum gs_bundle_part p);

/* "the vGPU host driver", "the Linux guest driver", "the Windows guest driver". */
const char *gs_bundle_part_name(enum gs_bundle_part p);

/* The member's file name (the part after the last /). */
const char *gs_bundle_file_name(const struct gs_bundle *b, enum gs_bundle_part p);

/*
 * One part. A zip member is unpacked into dir under its own file name; a folder's file is used where it is (nothing is copied) and
 * path_out names it. dir NULL: the member is read and hashed, nothing is written. sha gets its SHA-256. A digest the table records must
 * match, and a zip member must match its size and CRC-32; else nothing is left behind. 0, or -1 with the reason in why.
 */
int gs_bundle_extract(const struct gs_bundle *b, enum gs_bundle_part p, const char *dir, char *path_out, size_t plen, char sha[65],
		      char *why, size_t wl);

/* The program that unpacks a zip member: "python3" or "unzip", whichever is first found on PATH; NULL when neither is. */
const char *gs_bundle_extractor(void);

/* NVIDIA-Linux-x86_64-<V>-grid.run: 1 with V in ver. */
int gs_grid_run_name(const char *name, char *ver, size_t len);
/* <W>_grid_win<...>_64bit_international.exe: 1 with W in ver. */
int gs_windows_driver_name(const char *name, char *ver, size_t len);
/* 1 when a Windows guest driver of version ver belongs to the release this version admits (580.x to 582.x). */
int gs_windows_version_ok(const char *ver);

/*
 * install --vgpu-bundle: each part o does not name already comes from the bundle (the host driver only when the install builds one:
 * no --skip-driver, no --host-driver). A zip's members are unpacked into dir (it exists); paths keeps their names for o. Says each part
 * on standard output; 0, or GS_EXIT_REFUSED with the reason on standard error.
 */
int gs_bundle_fill(struct gs_install_opts *o, const char *dir, char paths[GS_BUNDLE_PARTS][GS_PATH_MAX]);

/* install --dry-run --vgpu-bundle: the three parts with their SHA-256, read and hashed, nothing written. 0, or GS_EXIT_REFUSED. */
int gs_bundle_list(const char *path);

#endif
