/* SPDX-License-Identifier: MIT */
/*
 * Shared by the files of the CLI and not part of gs_lifecycle.h: what was local to one file
 * while its users sat in that file.
 */
#ifndef GS_INTERNAL_H
#define GS_INTERNAL_H

#include "gs_lifecycle.h"

/* ---- from lifecycle.c ---- */

/* systemd's unit search path, most significant first. */
static const char *const gs_unit_dirs[] = { "/etc/systemd/system", "/run/systemd/system", "/usr/local/lib/systemd/system",
					 "/usr/lib/systemd/system", "/lib/systemd/system" };

/* What a refusal of a GPU that does not come back from a power-off suggests. */
#define WAKE_REMEDY \
	"Switch the laptop to its discrete GPU (dGPU or discrete mode in the firmware setup), or stop whatever powers " \
	"the GPU off (for example bbswitch), then run activate again"

/* Room for build_line: the module, record and release paths, both build-ids and the sentence. */
#define BUILD_LINE_MAX (3 * GS_PATH_MAX)

const char *gs_sw_name(int v);
const char *gs_display_mode_name(enum gs_display_mode m);
int gs_pf_runtime_status(const char *sysroot, const struct gs_addr *pf, char *buf, size_t len);
int gs_is_live_root(const char *sysroot);
int gs_diag_config(const struct gs_diag_opts *o, struct gs_config *cfg, const char **used, char *err,
		       size_t errlen);
unsigned int gs_selected_devices(const struct gs_diag_opts *o, const struct gs_config *cfg,
				     const char *sysroot, struct gs_addr *out, const char **source);
int gs_same_selection(const struct gs_addr *a, unsigned int na, const struct gs_addr *b, unsigned int nb);
int gs_module_selects(const struct gs_module_state *m, const struct gs_addr *pf);
const struct gs_device *gs_pf_entry(const char *sysroot, const struct gs_addr *pf, unsigned int *device);
int gs_config_dword(const char *dir, unsigned int off, unsigned int *out);
int gs_config_gate(const char *dir, unsigned int device, char *why, size_t len);
int gs_pf_bridge_dir(const char *sysroot, const struct gs_addr *pf, char *out, size_t len);
unsigned int gs_laptop_lost(const char *sysroot, const struct gs_card *c, char out[2][256]);
int gs_iommu_peers(const char *sysroot, const struct gs_card *c, int *with_bridge, char *first, size_t len,
		       unsigned int *nothers);
int gs_config_file_safe(const char *path, char *why, size_t len);
int gs_installed_module_present(void);
int gs_nvidia_autoload(char *where, size_t len);
int gs_record_value(const char *record, const char *key, char *out, size_t len);
int gs_activating_left(const struct gs_diag_opts *o, int live, char *p, size_t len);

/* ---- from pci.c ---- */

/* 1 on a Proxmox VE host (PVE::QemuServer is installed under root; "" or NULL: the real root). */
int gs_proxmox_host(const char *root);
/*
 * Said next to GS_HOST_DISPLAY_NOTICE wherever the host display is turned on. Measured: a DC-12Q VM on a 16 GB Blackwell card did not
 * start with the host desktop running, and started with it stopped.
 */
#define GS_HOST_DISPLAY_MEMORY "The host display also uses video memory on this GPU, so the largest vGPU types can fail to start while it runs."
/*
 * The warning for a selected boot display GPU (c) when mode is display=off: four lines joined by '\n', no trailing newline.
 * proxmox (gs_proxmox_host()) adds the web interface to the way in; prog is the program word of the command it names (NULL:
 * geforce-sriov). 1 when written to buf, 0 when there is no such warning.
 */
int gs_boot_display_off_text(enum gs_display_mode mode, const struct gs_card *c, int proxmox, const char *prog, char *buf, size_t len);

/* ---- from install.c ---- */
/* The longest target a link in the manifest can have; a file's digest is shorter. */
#define GS_LINK_MAX 256

#define MAX_ENTRIES 1024

#define DKMS_ID GS_DKMS_NAME "/" GS_VERSION

#define UNIT_DIR GS_UNIT_DIR

/*
 * The one modprobe option file of the package's registry dwords: Rm4598628, the key a Blackwell card needs on the
 * host, as NVIDIA's driver reads it (written while the host has a Blackwell card), and the scheduler's RmPVMRL of each
 * selected card (src/scheduler.c, written while the config asks for equal share).
 */
#define GS_MODPROBE_DIR "/etc/modprobe.d"
#define GS_REGISTRY_OPTION_NAME "geforce-sriov-registry.conf"
#define GS_REGISTRY_OPTION_PATH GS_MODPROBE_DIR "/" GS_REGISTRY_OPTION_NAME
#define GS_REGISTRY_ITEM "Rm4598628=0xbf5ae9c6"

struct entry {
	char type;            /* 'f' file, 'd' directory created by install, 'l' symbolic link; for NVIDIA's libraries (src/nvlibs.c): 'v' a file of
	                       * another package diverted (sha: the package), 'b' a file moved to the backup (sha: its digest, or link:<target>),
	                       * 's' the sets a file belongs to (sha: cuda, desktop or cuda,desktop) */
	char sha[GS_LINK_MAX]; /* of a file; "-" for a directory; the target of a link */
	char path[GS_PATH_MAX];
};

struct manifest {
	struct entry e[MAX_ENTRIES];
	unsigned int n;
};

/*
 * Does install still own the file at path, recorded with hash want? Only while it is the regular file
 * with that hash: gs_sha256_file never follows a link, so a link put in its place is not owned.
 */
enum owned { OWN_ABSENT, OWN_UNREADABLE, OWN_CHANGED, OWN_YES };

struct ctx {
	const char *destdir; /* "" for live */
	struct manifest m;
	int written;         /* this run created a file or directory */
	int files;           /* this run wrote or linked a file of the manifest (the state directory and the stamp are not one) */
};

static const char *const kernel_required[] = { "geforce_sriov.c", "Kbuild", "Makefile", "dkms.conf", NULL };

struct entry *gs_manifest_find(struct manifest *m, char type, const char *path);
int gs_manifest_load(const char *file, struct manifest *m);
int gs_manifest_save(const char *file, const struct manifest *m);
enum owned gs_manifest_owns(const char *path, const char *want);
int gs_install_copy(struct ctx *x, const char *src, const char *target, mode_t mode);
int gs_install_put(struct ctx *x, const char *target, const void *data, size_t len, mode_t mode);
/* A symbolic link at target that names to, recorded as 'l'. One that is there and is not this package's refuses. */
int gs_install_link(struct ctx *x, const char *target, const char *to);
/* Adds the entry of that type and path, or updates its sha field. -ENOSPC when the manifest is full. */
int gs_manifest_add(struct manifest *m, char type, const char *sha, const char *path);
/* mkdir -p of dir below x->destdir, recording each directory it makes ('d'). */
int gs_install_dirs(struct ctx *x, const char *dir);
/* What install set aside for NVIDIA's libraries ('v' diverted, 'b' backed up) goes back where its place is free again (src/nvlibs.c). The number put back. */
int gs_nvlibs_restore(struct manifest *m, const char *destdir, const struct gs_nvlibs_io *io);
/* The pass uninstall removes an entry in: 0 what makes NVIDIA's EGL reachable, 1 the rest, 2 the output-class file (src/nvlibs.c). */
int gs_nvlibs_pass(char type, const char *path);
void gs_manifest_drop(struct manifest *m, struct entry *e);
/* NVIDIA's libraries from the Linux driver package (src/nvlibs.c): what was written or removed; never an error of the install. */
int gs_nvlibs_sync(struct ctx *x, const struct gs_nvset *set, const struct gs_nvdest *d, int want, const struct gs_nvlibs_io *io);
int gs_deps_step(void);
int gs_package_conflict(const char *file, const char *root, int accept_license);
/*
 * A kernel GPU driver that can take an NVIDIA GPU before nvidia does, below root (live: ""): nouveau, nova_core or nova loaded
 * (GS_GPU_DRIVER_LOADED), else nova_core or nova a loadable module of kernel release with no `blacklist` line for it in any
 * modprobe.d directory (GS_GPU_DRIVER_UNBLOCKED; never with release ""). msg gets what was found and the fix, each further
 * line starting with indent, without a final period. 0 when there is none.
 */
enum { GS_GPU_DRIVER_LOADED = 1, GS_GPU_DRIVER_UNBLOCKED };
int gs_gpu_driver_conflict(const char *root, const char *release, const char *indent, char *msg, size_t len);
int gs_nvidia_files(struct ctx *x, const struct gs_install_opts *o, const struct gs_config *cfg, const char *const preflight[], char *dir, size_t len);
int gs_is_kernel_source(const char *name);
/* A failed install before its first file: removes the version stamp when stamp_new, and the directories added to x->m since entry state_from while they are empty. */
void gs_install_state_rollback(struct ctx *x, unsigned int state_from, int stamp_new, const char *stamp);
/* A file install replaces keeps its previous copy at <path>GS_PREV_SUFFIX until the run can no longer roll back. */
#define GS_PREV_SUFFIX ".gs-prev"
void gs_install_prev_drop(struct ctx *x);

#endif
