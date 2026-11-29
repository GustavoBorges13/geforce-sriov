/* SPDX-License-Identifier: MIT */
/*
 * The guest tools ISO on the host (src/guesttools.c): placed by install, put into a VM's CD drive by `vm guest-tools` and
 * `vm attach`, taken out of every VM and deleted by uninstall. The ISO holds guest setup instructions and tools. When NVIDIA's guest
 * drivers are given (from NVIDIA's vGPU software download), the ISO is built on the host from
 * the installed guest tools and those drivers, under the same name, with the drivers in nvidia/linux/ and nvidia/windows/ and their
 * versions and SHA-256 in nvidia/MANIFEST ("linux<TAB>VERSION<TAB>SHA256" and "windows<TAB>..." lines).
 */
#ifndef GS_GUESTTOOLS_H
#define GS_GUESTTOOLS_H

#include "gs_inputs.h"
#include "gs_lifecycle.h"
#include "gs_vm.h"

/* The file of this version, shipped in the release tarball and installed with the package. Its SHA-256 is the pin in guest-tools/iso.sha256, built in by the Makefile. */
#define GS_GT_NAME "geforce-sriov-guest-tools-" GS_VERSION ".iso"
/* In the state directory: the folder that holds the ISO off Proxmox, and beside it GS_GT_RECORD ".rec", the record of what was placed:
 * "volume<TAB>path", and for an ISO built on the host a second line
 * "built<TAB><ISO SHA-256><TAB>tools=<pin><TAB>linux=<SHA-256 or -><TAB>windows=<SHA-256 or ->" with, for a driver taken from a zip,
 * "<TAB>linux_zip=<size>:<CRC-32>" and "<TAB>windows_zip=...". */
#define GS_GT_NAME_PREFIX "geforce-sriov-guest-tools-"
#define GS_GT_RECORD "guest-tools"
/* Below the package's data folder (<prefix>/share/geforce-sriov) and in the source tree: the files of the guest tools, as they go on the ISO. */
#define GS_GT_TREE "guest-tools"

/* One NVIDIA guest driver for the ISO: path NULL when none is given. zip_id is "<size>:<CRC-32>" when it came from a zip, else "". */
struct gs_gt_driver {
	const char *path;
	char version[32];
	char sha[65];
	char zip_id[40];
};
struct gs_gt_drivers {
	struct gs_gt_driver lin, win;
};
/*
 * The drivers of install's options: the Linux guest driver is companion_file when it is NVIDIA's -grid.run (by its name, or by the SHA-256
 * the table records for it), the Windows guest driver is windows_driver (named <version>_grid_win*_64bit_international.exe). Both are
 * hashed. 0; or GS_EXIT_REFUSED with the reason on standard error, for a Linux guest driver of another release than the host's
 * (GS_HOST_MAJOR) or a Windows driver of another release than 580 to 582.
 */
int gs_guesttools_drivers(const char *companion_file, const char *windows_driver, struct gs_gt_drivers *drv);
/* 1 when the drivers in drv are on the ISO the record names (same tools pin, same driver digests, or for a zip's member the same size
 * and CRC-32), and the placed file is that ISO. Nothing needs building then. */
int gs_guesttools_current(const struct gs_host *h, const struct gs_config *cfg, const struct gs_gt_drivers *drv);
/* The files of the guest tools: their names below GS_GT_TREE and their SHA-256, built in from guest-tools/ by the Makefile. */
struct gs_gt_file {
	const char *name, *sha;
};
const struct gs_gt_file *gs_guesttools_tree(size_t *count);

/* The SHA-256 the ISO must have: the pin of guest-tools/iso.sha256, built in. A variable only so that a test can point it at a file of its own. */
extern const char *gs_guesttools_pin;

/*
 * --guest-tools-iso FILE: 0 when FILE is this version's ISO (its SHA-256 is the pin) or none was given; else GS_EXIT_REFUSED with the
 * reason on standard error. Install runs it before it changes anything.
 */
int gs_guesttools_check_opts(const struct gs_install_opts *o);
/* The ISO the unpacked package carries (GS_GT_NAME in src_dir): 0 when it is absent or is the pinned file; else GS_EXIT_REFUSED, said on standard error. */
int gs_guesttools_check_package(const char *src_dir);

/*
 * The install step: put the ISO where this host keeps it (the Proxmox storage the config names, else a folder of the state
 * directory). The file is iso_file when given, else package_iso, the copy the install put beside the program; either must have the pinned
 * SHA-256, and nothing is downloaded. With a driver in drv (NULL: none) and no iso_file, the ISO is built instead: the guest tools from
 * tree (each file checked against gs_guesttools_tree()) and the drivers, with genisoimage, else xorriso; with neither the pinned ISO is
 * placed and the step says how to get one. Says what it did; a failure is a warning, never an error of the install.
 */
void gs_guesttools_install(const struct gs_host *h, const struct gs_config *cfg, const char *iso_file, const char *package_iso, const char *tree,
			   const struct gs_gt_drivers *drv);
/* The step on the live host after install wrote the config: nothing when guest_tools=off and no file was given. drv: the drivers install
 * read from its options before it changed anything (gs_guesttools_drivers), NULL for none; the tree is GS_GT_TREE beside package_iso. */
void gs_guesttools_live(const struct gs_install_opts *o, const char *package_iso, const struct gs_gt_drivers *drv);
/* The uninstall step: the ISO leaves every VM drive that holds it, then the file and the record go. A drive that cannot be emptied keeps the file. */
void gs_guesttools_uninstall(const struct gs_host *h);
/*
 * `vm guest-tools VM [--detach]`: GS_EXIT_OK, GS_EXIT_FAIL, or GS_EXIT_REFUSED. Proxmox: the ISO goes into the CD drive that is empty or
 * already holds a guest tools ISO, else into a new drive; a drive with another ISO is never touched. libvirt and plain QEMU: the path
 * and the command that attaches it are printed.
 */
int gs_guesttools_vm(const struct gs_host *h, const struct gs_config *cfg, const struct gs_vm *vm, int detach);

/*
 * The change of the CD drives of one Proxmox VM that puts the guest tools ISO in (attach) or takes it out (detach), planned from the VM's
 * definition and not yet written, so that the caller writes it in the same `qm set` and under the same backup as its own change. `boot` is
 * the boot: value to write back when Proxmox would append a CD drive to an explicit `boot: order=` (qemu-server does that for every CD
 * drive it sets that the order lacks); "" when the order is not touched.
 */
#define GS_GT_SLOTS 8
#define GS_GT_VALUE_MAX (GS_STORAGE_ID_MAX + 96)
struct gs_gt_change {
	unsigned int n;
	char slot[GS_GT_SLOTS][16];
	char value[GS_GT_SLOTS][GS_GT_VALUE_MAX];
	int added;         /* attach: the drive is a new one */
	int already;       /* attach: the drive holds this ISO; n is 0 */
	char boot[512];
	char why[GS_PATH_MAX]; /* on failure: the whole line for standard error */
};
/* 0 with the plan (n may be 0: nothing to change); else GS_EXIT_FAIL or GS_EXIT_REFUSED with ch->why. Proxmox only. */
int gs_guesttools_plan(const struct gs_host *h, const struct gs_config *cfg, const struct gs_vm *vm, int detach, struct gs_gt_change *ch);
/* After the write: says what changed (the ISO ejected, inserted, or already in place). */
void gs_guesttools_said(const struct gs_vm *vm, const struct gs_gt_change *ch, int detach);

#endif
