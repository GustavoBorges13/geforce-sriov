/* SPDX-License-Identifier: MIT */
/*
 * geforce-sriov host CLI: configuration, sysfs inspection and lifecycle commands.
 *
 * Read-only commands (devices, status) accept a diagnostic sysfs root.
 * Every mutating function in this interface takes no root argument: it acts on
 * the live /sys only, so a fixture root can never reach a mutation path.
 */
#ifndef GS_LIFECYCLE_H
#define GS_LIFECYCLE_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>

#include "gs_devices.h"

/* Exit codes of the geforce-sriov binary. */
#define GS_EXIT_OK 0
#define GS_EXIT_FAIL 1         /* a step failed; the message names it */
#define GS_EXIT_USAGE 2        /* bad command line */
#define GS_EXIT_REFUSED 3      /* a precondition does not hold; nothing was changed */
#define GS_EXIT_LOCKED 4       /* another geforce-sriov process holds the lock */
#define GS_EXIT_COLD_CYCLE 5   /* guard set: a full power-off is required before anything else */

/* Where user text points: the documentation and the compatibility report form, as full URLs (a relative docs/ path does not exist on an installed host). */
#define GS_DOCS_URL "https://github.com/noon-at-cgn/geforce-sriov/blob/main/docs/"
#define GS_REPORT_FORM_URL "https://github.com/noon-at-cgn/geforce-sriov/issues/new?template=compatibility-report.yml"
/* The one next step for every "change this" hint: setup plans the change. */
#define GS_NEXT_SETUP "sudo geforce-sriov setup"
#define GS_MODULE_NAME "geforce_sriov"
#define GS_DKMS_NAME "geforce-sriov"
#define GS_UNIT_DIR "/etc/systemd/system"
/* The early unit: loads the livepatch before udev; it removes, rescans and defers nothing. */
#define GS_UNIT_LIVEPATCH "geforce-sriov-livepatch.service"
/* The link `systemctl enable` creates for the early unit (WantedBy=sysinit.target). */
#define GS_UNIT_WANTS_LIVEPATCH GS_UNIT_DIR "/sysinit.target.wants/" GS_UNIT_LIVEPATCH
/*
 * The boot activation, split at NVIDIA's vGPU daemons as Proxmox orders its own SR-IOV unit: the activate unit enables the VFs and is
 * ordered before nvidia-vgpud and nvidia-vgpu-mgr; the finish unit, which it pulls in, is ordered after them and before the display
 * manager and the VM autostarts. Together they are one activation (enum gs_act_stage).
 */
#define GS_UNIT_ACTIVATE "geforce-sriov-activate.service"
#define GS_UNIT_ACTIVATE_FINISH "geforce-sriov-activate-finish.service"
/* The link `systemctl enable` creates for the activate unit (WantedBy=multi-user.target); its first step loads nvidia. */
#define GS_UNIT_WANTS_ACTIVATE GS_UNIT_DIR "/multi-user.target.wants/" GS_UNIT_ACTIVATE
/* On a Proxmox host: the frame-rate cap keeper's watch on /run/qemu-server that runs `retype` after a VM stops (activation starts it while a card has a cap of its own), and the service it runs. */
#define GS_UNIT_RETYPE_PATH "geforce-sriov-retype.path"
#define GS_UNIT_RETYPE "geforce-sriov-retype.service"
/* The package's drop-in for a supported VM autostart unit. */
#define GS_VM_DROPIN_NAME "geforce-sriov.conf"
/* The name of the package's drop-in in nvidia-vgpud.service.d, which preloads the identity hook. */
#define GS_VGPUD_DROPIN_NAME "geforce-sriov.conf"

#define GS_CONFIG_PATH "/etc/geforce-sriov/config"
#define GS_CONFIG_DIR "/etc/geforce-sriov"
/* Package-owned alias overrides: udev binds nvidia_drm to the PCI class alias and ignores
 * blacklist/install rules, so the alias itself is mapped away; the activate unit's first step
 * loads nvidia (livepatch --load-driver, after udev's coldplug) and activation loads nvidia_drm. */
#define GS_AUTOLOAD_PATH "/etc/modprobe.d/geforce-sriov-autoload.conf"
#define GS_CONFIG_ENV "GEFORCE_SRIOV_CONFIG"
#define GS_CONFIG_MAX_BYTES 65536
#define GS_STATE_DIR "/var/lib/geforce-sriov"
#define GS_ATTEMPT_NAME "prepare-attempt"
#define GS_ATTEMPT_MARKER GS_STATE_DIR "/" GS_ATTEMPT_NAME
#define GS_MANIFEST_NAME "installed-files"
#define GS_MANIFEST GS_STATE_DIR "/" GS_MANIFEST_NAME
/* The driver step's whole output during install, rewritten by each run (mode 0600). */
#define GS_DRIVER_LOG GS_STATE_DIR "/driver-step.log"
/*
 * The kernel hook's report: one file per kernel release whose automatic build failed, holding one
 * line with the cause; a successful `rebuild` for that release removes it. Each run's log is
 * GS_KERNEL_HOOK_LOGS/<release>.log, so one apt run for two kernels keeps both.
 */
#define GS_KERNEL_HOOK_FAILED GS_STATE_DIR "/kernel-hook-failed"
#define GS_KERNEL_HOOK_LOGS GS_STATE_DIR "/kernel-hook-logs"
/* Written by install when it replaces nvidia.ko: kernel=, module_sha256=, module_build_id= lines. */
#define GS_DRIVER_BUILD_NAME "driver-build"
#define GS_DRIVER_BUILD GS_STATE_DIR "/" GS_DRIVER_BUILD_NAME
/* Beside it: the record of each other kernel the driver step built for, one file named after the kernel. */
#define GS_DRIVER_BUILDS_NAME "driver-builds"
#define GS_NVIDIA_MODPROBE "/etc/modprobe.d/geforce-sriov-nvidia.conf"
/* Where the driver step puts NVIDIA's CUDA libraries and programs for install (host CUDA), and its graphics ones (host desktop). */
#define GS_CUDA_STAGE GS_STATE_DIR "/host-cuda"
#define GS_GL_STAGE GS_STATE_DIR "/host-desktop"
#define GS_RUN_DIR "/run/geforce-sriov"
#define GS_LOCK_PATH GS_RUN_DIR "/lock"
#define GS_LIVE_SYSFS "/sys"
#define GS_LIVE_PROC "/proc"
/* The only firmware framebuffer kind the display handoff releases. */
#define GS_SIMPLEFB_PREFIX "simple-framebuffer."
#define GS_SRIOV_MANAGE_DEFAULT "/usr/lib/nvidia/sriov-manage"
#define GS_DEFAULT_PREFIX "/usr/local"

#define GS_CFG_MAX_BDFS GS_MAX_PFS
#define GS_PATH_MAX 4096
/* A Proxmox storage ID (letters, digits, - _ .; starts with a letter) and the storage that holds the guest tools ISO when the config names none. */
#define GS_STORAGE_ID_MAX 64
#define GS_GUEST_TOOLS_STORAGE "local"

/* Canonical PCI address as sysfs names it: dddd:bb:ss.f, lowercase hex, 4 to 8 domain digits. */
struct gs_addr {
	unsigned int domain;
	unsigned int bus;
	unsigned int slot;
	unsigned int func;
	char str[GS_BDF_STR_SIZE];
};

/* 0 when s is exactly a canonical lowercase address; -1 otherwise. */
int gs_addr_parse(const char *s, struct gs_addr *out);

/* Tri-state switch values for configuration overrides. */
#define GS_SW_UNSET (-1)
#define GS_SW_OFF 0
#define GS_SW_ON 1

/* display=: boot-gpu: the host console on the boot display GPU only (gs_display_console()); off: no display modules. */
enum gs_display_mode { GS_DISPLAY_BOOT_GPU, GS_DISPLAY_OFF };
/* host_desktop=: NVIDIA's graphics libraries for the host desktop, off (what an absent key means) or on; on needs display=boot-gpu. */
enum gs_host_desktop { GS_DESKTOP_OFF, GS_DESKTOP_ON };
/*
 * The vGPU scheduler (scheduler*, src/scheduler.c): NVIDIA's three policies, best effort (NVIDIA's default), equal share and
 * fixed share, with NVIDIA's own frequency and averaging factor. A card's own key (scheduler.<address>) wins over the host's
 * scheduler=, as NVIDIA's RmPVMRL is per device.
 */
enum gs_sched_policy { GS_SCHED_BEST_EFFORT = 0, GS_SCHED_EQUAL_SHARE, GS_SCHED_FIXED_SHARE, GS_SCHED_COUNT };
struct gs_sched {
	unsigned char policy;     /* enum gs_sched_policy */
};

/*
 * The frame-rate cap of a card's VFs (frame_rate_cap.<address>, `--frame-rate-cap ADDRESS=default|off`): NVIDIA's limiter holds a
 * presenting guest loop at 60 FPS under best effort, and the plugin parameter frame_rate_limiter=0 in nvidia/vgpu_params of the VF
 * turns it off (src/frl.c). GS_FRL_UNSET and GS_FRL_DEFAULT write nothing at a VF's first type (the VFs keep NVIDIA's default); on
 * a VF that already reads the parameter, activation retypes the idle VF, which gives back the type's own default. GS_FRL_OFF
 * writes frame_rate_limiter=0.
 */
enum gs_frl_mode { GS_FRL_UNSET = 0, GS_FRL_DEFAULT, GS_FRL_OFF };
struct gs_frl {
	unsigned char mode; /* enum gs_frl_mode */
};
/* "default" or "off". 0, or -1 when value is neither. */
int gs_frl_parse(const char *value, struct gs_frl *out);
/* The value as the config and the flag write it: "default" or "off". */
const char *gs_frl_text(const struct gs_frl *f);
/* 1 when the VFs get frame_rate_limiter=0 written (off), 0 for unset and default. */
int gs_frl_param(const struct gs_frl *f, char *buf, size_t len);
/* 1 when nvidia/vgpu_params (as read) holds the parameter gs_frl_param writes. */
int gs_frl_written(const char *params);

/*
 * One card's own choices (config keys vfs.<address>= and type.<address>=, address as in bdfs): 0 is "not set", so the card
 * falls back to vfs and then to its default count, and to its default type (gs_card_default_type()).
 */
struct gs_card_choice {
	char pf[GS_BDF_STR_SIZE];
	unsigned int vfs;
	unsigned int type;
	unsigned int vf_types[GS_VFS_MAX]; /* vf_types.<address>: the type of each VF in order; nvf_types 0: not set */
	unsigned int nvf_types;
	struct gs_frl frl;                 /* frame_rate_cap.<address>: the frame-rate cap of its VFs; GS_FRL_UNSET: not set */
	int sched_set;                     /* scheduler.<address> is given: sched below is the card's own */
	struct gs_sched sched;             /* scheduler.<address> */
};

/*
 * /etc/geforce-sriov/config, shared with the identity hook. Syntax: at most
 * 65536 bytes; lines split on '\n' (the last may lack one); empty lines and
 * lines whose first byte is '#' are ignored; any other line is key=value with
 * key [a-z0-9_]+ or one of the per-card forms vfs.<address>, type.<address> (address as in bdfs, and in bdfs), a non-empty
 * value and no whitespace or '\r' anywhere; a duplicate or unknown key makes the whole file invalid.
 */
struct gs_config {
	struct gs_addr bdfs[GS_CFG_MAX_BDFS];
	unsigned int nbdfs;
	enum gs_display_mode display;
	int host_cuda;
	enum gs_host_desktop host_desktop;
	int ari;                 /* default on */
	int msix;                /* default on */
	unsigned int vfs;        /* VFs per card, 1..GS_VFS_MAX; 0: not set, GS_DEFAULT_VFS applies */
	char sriov_manage[GS_PATH_MAX];
	/* d3cold=off: consent to keep a laptop GPU powered (prepare's D3cold guards); 0 without the key */
	int d3cold_off;
	struct gs_sched sched;          /* scheduler=: the cards without their own key */
	int guest_tools_off;            /* guest_tools=off: no guest tools ISO on the host (src/guesttools.c); the default is on */
	char guest_tools_storage[GS_STORAGE_ID_MAX]; /* guest_tools_storage=: the Proxmox storage that holds the ISO; "" is GS_GUEST_TOOLS_STORAGE ("local") */
	struct gs_card_choice card[GS_CFG_MAX_BDFS]; /* per-card choices, in the order of their first key; every pf is in bdfs */
	unsigned int ncard;
	int present;             /* the file existed */
};

void gs_config_defaults(struct gs_config *cfg);
int gs_config_parse(const char *text, size_t len, struct gs_config *cfg, char *err, size_t errlen);
/* Missing file: defaults with present=0 and return 0. Invalid: -1 and err. */
int gs_config_load(const char *path, struct gs_config *cfg, char *err, size_t errlen);
/* Canonical text of cfg; returns length or -1 when buf is too small. */
int gs_config_render(const struct gs_config *cfg, char *buf, size_t len);
/* $GEFORCE_SRIOV_CONFIG when set and non-empty, else GS_CONFIG_PATH. */
const char *gs_config_path(void);
/* Comma-separated list of 1..8 canonical function-0 addresses without duplicates; errors name key. */
int gs_parse_addr_list(const char *key, const char *value, struct gs_addr *out, unsigned int *n, char *err,
		       size_t errlen);
int gs_parse_switch(const char *value, int *out);
/* "a,b,c" of n addresses into buf (room for GS_BDF_LIST_STR_SIZE). */
void gs_addr_list_str(const struct gs_addr *list, unsigned int n, char *buf, size_t len);
/*
 * The VF count asked for card pf: vfs.<pf>, else vfs, else GS_DEFAULT_VFS. The ceiling of the generation and what the card can
 * take are applied by the caller (gs_effective_vfs(), gs_card_vfs(), gs_blackwell_raise()). pf may be NULL: the generic value.
 */
unsigned int gs_config_vfs_for(const struct gs_config *cfg, const char *pf);
/* 1 when the config sets the count of pf itself (vfs.<pf> or vfs), 0 when the default applies. */
int gs_config_vfs_is_set(const struct gs_config *cfg, const char *pf);
/* The largest count asked for among the selected cards (GS_DEFAULT_VFS with none): what the activation's start timeout is sized for. */
unsigned int gs_config_vfs_largest(const struct gs_config *cfg);
/*
 * The count of every selected card as one text: the number when every card has the same, else "address=N,address=N" in bdfs
 * order (a buf of GS_PF_VFS_STR_SIZE is enough).
 */
void gs_config_vfs_text(const struct gs_config *cfg, char *buf, size_t len);
/* The selection of cfg becomes devices[0..n): the per-card keys of a card that is not in it are dropped. */
void gs_config_select(struct gs_config *cfg, const struct gs_addr *devices, unsigned int n);
/* vfs for every card (`install --vfs N`): sets vfs and removes the per-card vfs.<address> keys, so the count is the same everywhere. 1 when the config changed. */
int gs_config_set_vfs_all(struct gs_config *cfg, unsigned int vfs);
/* The vGPU type ID the config gives card pf (type.<pf>); 0 when it is not set (the card's default, gs_card_default_type(), applies). */
unsigned int gs_config_vgpu_type_for(const struct gs_config *cfg, const char *pf);
/* The frame-rate cap of the card pf (frl.<address>); mode GS_FRL_UNSET when it has none. */
struct gs_frl gs_config_frl_for(const struct gs_config *cfg, const char *pf);
/*
 * 1 when the config gives card pf a frame-rate cap of its own (frame_rate_cap.<address>=off; src/frl.c). On a Proxmox host
 * such a card is a keeper card: install places the cap keeper's units (geforce-sriov-retype.path and .service), the package types the
 * card's VFs itself and writes the cap, and after each Proxmox VM stop `geforce-sriov retype` types the VF again and writes the cap, so
 * that the next start finds the type in place and keeps the cap. 0: NVIDIA's default, nothing of ours runs for the card's VMs.
 */
int gs_frl_keeper(const struct gs_config *cfg, const char *pf);
/* 1 when a selected card of cfg is a keeper card (gs_frl_keeper()). */
int gs_frl_any_keeper(const struct gs_config *cfg);
/* vfs=N value: decimal 1..GS_VFS_MAX without a leading zero. 0 or -1. */
int gs_parse_vfs(const char *value, unsigned int *out);

/* ---- NVIDIA's kernel module type, the activation steps and the livepatch plan (src/stack.c) ---- */

/*
 * The package builds and runs NVIDIA's proprietary kernel module with the GSP off (CPU-RM) for every generation of the table.
 * NVIDIA's open kernel modules are only ever recognized, never built or chosen: an installed or loaded open module is a
 * diagnostic (NVIDIA's installer replaces it, or install refuses while it is loaded).
 */
enum gs_nv_module { GS_NV_MODULE_NONE, GS_NV_MODULE_PROPRIETARY, GS_NV_MODULE_OPEN };
/*
 * The steps of an activation between the quiesce and the success, in the order activation runs them (act_order in
 * src/activate.c): nvidia loads before the PF removal and the daemons start after the VF enable. The boot units split this one
 * list at GS_STEP_VGPUD, the first step that needs NVIDIA's daemons (enum gs_act_stage).
 */
enum gs_act_step {
	GS_STEP_END,
	GS_STEP_WAKE,
	GS_STEP_LIVEPATCH,
	GS_STEP_HANDOFF,
	GS_STEP_UVM_UNLOAD,
	GS_STEP_LOAD_NVIDIA,
	GS_STEP_RELEASE_UNSELECTED,
	GS_STEP_DISPLAY_LOAD,   /* the display modules, before the VF enable */
	GS_STEP_RESIZE,
	GS_STEP_UNLOAD_ENABLE,
	GS_STEP_VFIO,
	GS_STEP_TYPE_TABLE,     /* the vGPU type table nvidia-vgpud reads (src/typetable.c), before its restart */
	GS_STEP_VGPUD,
	GS_STEP_MGR,
	GS_STEP_DISPLAY_RELOAD, /* the display modules, after the daemons */
	GS_STEP_RELEASE_ENABLE_BLOCK,
	GS_STEP_FINISH_CARDS,
	GS_STEP_COUNT
};
/* "open" or "proprietary": how messages name NVIDIA's module type; "unknown" for none. */
const char *gs_nv_module_name(enum gs_nv_module m);
/*
 * The type the license line `modinfo -F license nvidia` prints names: Dual MIT/GPL is NVIDIA's open modules, any other
 * license the proprietary module, an empty line none. The only place that reads the license.
 */
enum gs_nv_module gs_nv_module_of_license(const char *license);
/*
 * The type of the nvidia module installed for kernel release (`modinfo -k release -F license nvidia` through capture); NONE
 * when there is none or capture is NULL.
 */
enum gs_nv_module gs_nv_module_installed(const char *release, int (*capture)(const char *const argv[], char *out, size_t len));
/* The type of the nvidia module loaded now (/proc/driver/nvidia/version); NONE when none is loaded or capture is NULL. */
enum gs_nv_module gs_nv_module_loaded(int (*capture)(const char *const argv[], char *out, size_t len));
/*
 * NVIDIA's installer cannot replace loaded modules: an install while NVIDIA's open modules are loaded is refused before anything
 * changes (1, the text in buf), with the install's own needs where they apply: display is the display build (--nvkms-source),
 * dm_unit the display manager that is running (--stop-display-manager), NULL or empty for none. 0 otherwise.
 */
int gs_open_module_gate(enum gs_nv_module loaded, int display, const char *dm_unit, char *buf, size_t len);
/* The generations of mask in words, "Ada and Blackwell". */
void gs_generation_list(unsigned int mask, char *buf, size_t len);
/*
 * 1 when the PCI bus under sysroot has a Blackwell card of the table, selected or not: NVIDIA's CPU-RM module attaches any GB20x
 * card only with the registry dword Rm4598628 (GS_REGISTRY_ITEM), so such a host gets it.
 */
int gs_host_has_blackwell(const char *sysroot);
struct gs_host;
struct gs_build_src;
struct gs_build;
/*
 * The PFs of cfg's selection the livepatch lists in bdfs=, and the VF count it is loaded with for each (counts has room for as
 * many as pfs): the PFs of a generation that hides its capabilities (gs_generation_hidden_caps()), each with the count asked for
 * (gs_card_wanted_vfs(), with the type table b's build kept from the last boot; b NULL: none), lowered to what the bridge window
 * holds. pfs has room for GS_CFG_MAX_BDFS addresses. A Blackwell PF is never listed here: its count is the livepatch's
 * blackwell_bdfs (gs_livepatch_blackwell()). Returns how many PFs; 0 on a Blackwell-only host.
 */
unsigned int gs_livepatch_pfs(const char *sys, const struct gs_config *cfg, const struct gs_build *b, struct gs_addr *pfs,
			      unsigned int *counts);

/*
 * The vGPU scheduler (src/scheduler.c): NVIDIA's persistent registry DWORD RmPVMRL per selected card, which NVIDIA's driver reads
 * when its module loads, and NVIDIA's `nvidia-smi vgpu set-scheduler-state` for a change while no vGPU exists on the card.
 */
/* "best-effort", "equal-share" or "fixed-share": the config and flag text of a policy. */
const char *gs_sched_text(unsigned int policy);
/* The policy of that text into *policy: 0, or -1 for another text. */
int gs_sched_parse(const char *value, unsigned char *policy);
/* The scheduler of card pf: its own keys when scheduler.<pf> is set, else the host's scheduler= keys. */
struct gs_sched gs_config_sched_for(const struct gs_config *cfg, const char *pf);
/* "equal share": a scheduler for a message. */
void gs_sched_describe(const struct gs_sched *s, char *buf, size_t len);
/* The RmPVMRL value of s: 0 for best effort (NVIDIA's default), else 0x01 (equal share) or 0x11 (fixed share). */
unsigned int gs_sched_rmpvmrl(const struct gs_sched *s);
/*
 * The scheduler rules of cfg: a frame-rate cap "off" needs best effort on its card (equal and fixed share have no cap, D165), and
 * host_cuda=on needs best effort on at least one selected card (gs_sched_host_cuda_check()). 0, or -1 with why naming the config
 * keys (flags 0) or the setup flags (flags 1).
 */
int gs_sched_check(const struct gs_config *cfg, int flags, char *why, size_t len);
/*
 * D182: under equal or fixed share NVIDIA's scheduler serves only the VMs of a card, so host CUDA does not run there. -1 with why
 * naming the cards and the two ways out (best effort for one of them, or host CUDA off) when host_cuda=on and every selected card
 * uses equal or fixed share; 0 otherwise. flags as gs_sched_check().
 */
int gs_sched_host_cuda_check(const struct gs_config *cfg, int flags, char *why, size_t len);
/* D182: 1 with the warning for card pf in buf when s is equal or fixed share (the caller has host CUDA on); 0 under best effort. */
int gs_sched_host_cuda_warning(const struct gs_sched *s, const char *pf, char *buf, size_t len);
/*
 * The host desktop rule of cfg: host_desktop=on needs display=boot-gpu, because the desktop draws on the host console of the boot
 * GPU. 0, or -1 with why naming the config keys (flags 0) or the setup flags (flags 1).
 */
int gs_desktop_check(const struct gs_config *cfg, int flags, char *why, size_t len);
/*
 * D177: equal and fixed share do not share a card with the host display (console or desktop): NVIDIA's scheduler then leaves the
 * display server no GPU time, and the display manager restarts it again and again. 1 with why naming the two ways out (best effort
 * for the card, or the host display off for it) when card c shows the host display (gs_display_console(cfg, c)) under equal or
 * fixed share; 0 otherwise. flags as gs_sched_check(): 0 names the config keys, 1 the setup flags.
 */
struct gs_card;
int gs_sched_display_refusal(const struct gs_config *cfg, const struct gs_card *c, int flags, char *why, size_t len);
/*
 * The modprobe line `options nvidia NVreg_RegistryDwordsPerDevice="pci=<pf>;RmPVMRL=<value>;..."` with one entry for each selected
 * card whose scheduler is not best effort, with its newline, in buf. Returns its length, 0 (buf "") when no card needs one, -1 when
 * buf is too small.
 */
int gs_sched_registry_option(const struct gs_config *cfg, char *buf, size_t len);
/*
 * Activation: a scheduler the config asks for that the loaded nvidia module did not read (its RegistryDwordsPerDevice in
 * h->proc/driver/nvidia/params gives the card another RmPVMRL) is set at once with `nvidia-smi vgpu set-scheduler-state` when
 * no VF of the card has a vGPU type (NVIDIA changes it only while no vGPU exists on the GPU), then read back with `-ss`.
 * Otherwise, or when nvidia-smi refuses, a line says that it takes effect at the next boot. Nothing runs for a card whose
 * loaded value is the config's. Never an error: RmPVMRL applies it at the next boot either way.
 */
void gs_sched_apply_now(const struct gs_host *h, const struct gs_config *cfg, const struct gs_addr *pfs, unsigned int n);
/* 1 when a scheduler change on pf can apply now: NVIDIA's module is loaded and no VF of pf has a vGPU type (setup's plan says so). */
int gs_sched_idle(const struct gs_host *h, const struct gs_addr *pf);
/*
 * `status`: the line of one card: its scheduler (the value of the next boot) and, read now with `nvidia-smi vgpu -i <pf> -ss`
 * through h->capture (NULL: no read), the policy NVIDIA reports.
 */
int gs_sched_status_line(const struct gs_host *h, const struct gs_config *cfg, const struct gs_addr *pf, char *buf, size_t len);
/*
 * The end of a live install, after NVIDIA's files, the config and the manifest are written: the livepatch module's DKMS step
 * and its other kernels (or, when it is not needed, the removal of what an earlier install left of it), daemon-reload, and the
 * boot units enabled (disabled when no GPU is selected). Every command goes through run, so tests record them; root is the
 * prefix of the files below ("" live), sys the sysfs root, scratch where the trial DKMS tree goes, release the running kernel.
 * 0, or the exit status of the step that failed.
 */
struct gs_install_tail {
	int (*run)(const char *const argv[]);
	int (*capture)(const char *const argv[], char *out, size_t len);
	const char *root, *sys, *scratch, *release;
	int from_setup, changed_files, cuda_written, desktop_written;
};
int gs_install_tail(const struct gs_install_tail *t, const struct gs_config *cfg);

/* One PCI function of the inspected card or its bus. */
struct gs_fn {
	struct gs_addr bdf;
	unsigned int vendor;
	unsigned int device;
	unsigned int class_code;  /* 24-bit class */
	int is_vf;
	char driver[64];          /* "" when unbound */
};

#define GS_MAX_BUS_FNS 32

/* One vGPU type of a card's own type table (`nvidia-smi vgpu -c -v`): what the card can hold of it, read at run time. */
#define GS_VTYPES_MAX 64u /* the 2bb5/204e section of NVIDIA's 580 table lists 54 */
struct gs_vtype {
	unsigned int id;        /* vGPU type ID */
	unsigned int fb_mib;    /* frame buffer of one instance */
	unsigned int instances; /* instances the card places (its homogeneous placement IDs); 0: the table gives none */
	int compute;            /* Q class: the types with CUDA */
	unsigned int end_mib;   /* the end of its highest placement, MiB; 0: none listed */
};

/* Everything read about one selected physical function and its bus. */
struct gs_card {
	struct gs_addr pf;
	int present;
	unsigned int vendor, device, subvendor, subdevice, class_code;
	int is_vf;
	const struct gs_device *entry; /* table entry, or NULL */
	char driver[64];
	int boot_vga;             /* -1 unknown */
	int has_sriov;            /* sriov_totalvfs exists */
	unsigned int totalvfs, numvfs;
	int ari_enabled;          /* -1 unknown */
	int msix_linked;          /* MSI-X in the config space's capability list; -1 config unreadable or short */
	char iommu_group[32];
	/* From <pf>/resource: 1 assigned, 0 all-zero (unassigned), -1 unknown or absent. */
	int bar0_assigned;        /* line 0: BAR0 */
	int vf_bars_assigned;     /* lines 7-12: the SR-IOV VF BARs (CONFIG_PCI_IOV) */
	int bridge_is_pci;        /* the parent is a PCI bridge function */
	struct gs_addr bridge;
	char bridge_dir[GS_PATH_MAX];
	char rescan_path[GS_PATH_MAX];
	int rescan_present;
	char bridge_pm[16];       /* power/control */
	char bridge_rt[32];       /* power/runtime_status */
	int bridge_ari_fwd_supported; /* DevCap2 bit 5; -1 unknown */
	struct gs_fn fns[GS_MAX_BUS_FNS];   /* card functions other than the PF (same slot) */
	unsigned int nfns;
	struct gs_fn others[GS_MAX_BUS_FNS]; /* functions on the bus outside the card's slot */
	unsigned int nothers;
	unsigned int nvfs_on_bus;
	unsigned int hw_totalvfs; /* the TotalVFs register of the PF's own SR-IOV capability (config space, root only); 0: not readable or no such capability */
	unsigned int sriov_offset, sriov_stride; /* the kernel's sriov_offset and sriov_stride of the PF; 0: absent or unreadable */
	unsigned long long pf_prefetch;          /* the PF's own prefetchable BARs, in bytes (resource lines 0-5); valid when pf_res_ok */
	int pf_res_ok;                           /* the six BAR lines of the PF's resource file were read */
	/* The largest VF count the bridge window above the card holds (include/gs_window.h), read from the card when the VF BAR sizes are readable; window_cap_known 0: not known, no cap. */
	int window_cap_known;
	unsigned int window_vfs_cap;
	char window_cap_why[320];
	/* The card's vGPU type table (gs_card_types_read(), gs_card_types_load()); ntypes 0: not read, so no cap is judged from it. */
	unsigned int ntypes;
	struct gs_vtype types[GS_VTYPES_MAX];
	unsigned int placeable_mib;              /* the card's placeable frame buffer: the largest end of a placement of any type; 0: not known */
	unsigned int fb_total_mib;               /* the card's own frame buffer (nvidia-smi memory.total, read with the table); bounds the table's instances and placeable region; 0: not known */
	/* Why nvidia-smi could not read the table or memory.total ("Failed to initialize NVML: Driver/library version mismatch"), kept in the
	 * record by activation and read by setup itself; "" when read or not tried. Said once by setup, check and status: no fit is checked then. */
	char mem_unread[160];
	/* What the driver offered at the last activation of this boot (gs_card_held_store()): with held_nvf VFs enabled, held_type had room for held VFs. 0: not measured. */
	unsigned int held_type, held, held_nvf;
};

/* An NVIDIA GPU function the configuration does not list (src/unselected.c). */
struct gs_unselected {
	struct gs_addr pf;
	unsigned int device;
	const struct gs_device *entry; /* table entry, or NULL */
	char driver[64];               /* "" when unbound */
	char override[64];             /* driver_override, "" when unset */
	int boot_vga;                  /* -1 unknown */
};
#define GS_UNSELECTED_MAX 32
/*
 * Every NVIDIA physical function of class 0300, 0302 or 0680 (the classes NVIDIA's driver matches)
 * whose address is not in sel, in address order, at most max. Reads sysroot only; returns how many.
 */
unsigned int gs_unselected_scan(const char *sysroot, const struct gs_addr *sel, unsigned int nsel,
				struct gs_unselected *out, unsigned int max);
/* One entry as status prints it (two lines), or as one journal line. */
void gs_unselected_print(const struct gs_unselected *u, int one_line);
/* The GPU's /proc node field "key: N" of the text at path (e.g. "Device Minor"); -1 when there is none. */
long gs_proc_field(const char *path, const char *key);
/* Reads sysroot (e.g. "/sys") only. Returns 0; card->present tells whether the PF exists. */
int gs_card_inspect(const char *sysroot, const struct gs_addr *pf, struct gs_card *card);

/*
 * ---- the per-card choices, resolved in one place (src/cardplan.c): activate, check, status and install ask these ----
 *
 * Both are pure: they read the card as inspected (gs_card_inspect(), and the type table when one was
 * read) and the config, never the system.
 *
 * gs_card_type: the vGPU type of VF vf_index. Precedence: vf_types.<address> (on a card the table knows), type.<address>,
 * then the card's default (gs_card_default_type()).
 * gs_card_vfs: the VF count the card gets for the count the config asks for (vfs.<address>, vfs, the default 4), after the
 * generation ceiling, the card's own TotalVFs where the build cannot raise it, and the instances of the chosen type on the card
 * (or, with mixed sizes, the VFs whose sizes sum to what the card can place). why names the cap that lowered the
 * count as a plain clause; it is "" when nothing did. A larger request never raises a count. The window above the card lowers it
 * only by a count a rescan measured (gs_card_window_cap); the room a rescan can still win is judged by gs_blackwell_raise().
 */
unsigned int gs_card_type(const struct gs_config *cfg, const struct gs_card *card, unsigned int vf_index);
/*
 * The card's default vGPU type, one rule on every generation (D158/D167): the largest type with CUDA (a Q type) of the card's table
 * that lets all of the card's VFs run at the same time (its instances on the card, gs_card_type_instances(), reach the VF count the
 * config asks for, vfs.<address> or vfs or GS_DEFAULT_VFS, within the generation's ceiling); when none does, the smallest Q type that
 * fits once. 0 when the card's table is not known (no boot has read it and setup could not read the GPU's memory).
 */
unsigned int gs_card_default_type(const struct gs_config *cfg, const struct gs_card *card);
unsigned int gs_card_vfs(const struct gs_config *cfg, const struct gs_card *card, char *why, size_t len);
/* The same for a count base that the caller already derived (the livepatch's count, the Blackwell raise): the type's cap, then the window cap (gs_card_window_cap). */
unsigned int gs_card_vfs_cap(const struct gs_config *cfg, const struct gs_card *card, unsigned int base, char *why, size_t len);
/* The one window clamp: n, or the count a rescan measured the bridge window to hold (why says so when it lowers n). gs_card_vfs_cap and the Blackwell raise both end in it. */
unsigned int gs_card_window_cap(const struct gs_card *card, unsigned int n, char *why, size_t len);
/*
 * One plain line (no newline) saying why the card shows fewer VFs than asked or defaulted when its type does not fit that many
 * ("This card's memory fits 3 VMs of type 1519 (3 GiB), fewer than the 4 VFs of the default count: set vfs.<address>=3. To run
 * more VMs, choose a smaller type without CUDA: ..."). Returns 1 and fills buf when the type's instances on this card are below
 * the count, 0 and "" otherwise (also with no type table). status and setup print it, so both say the same thing.
 */
int gs_card_fit_line(const struct gs_config *cfg, const struct gs_card *card, char *buf, size_t len);
/*
 * The one capacity rule, the same on every generation: 1 when a count (vfs, vfs.<address>) or a type (type.<address>, --type)
 * the user chose asks for more VFs, after the generation ceiling, than the instances the card's memory
 * holds of the type, with the plain refusal in buf naming the count that fits (vfs.<address>=N) or a smaller type. 0 and ""
 * otherwise: without a type table, with mixed sizes (gs_card_mixed() judges those), and for the default count and type (the VFs
 * past what the type holds then get no type, gs_card_vfs_cap()). setup, plan and install refuse by it.
 */
int gs_card_type_refusal(const struct gs_config *cfg, const struct gs_card *card, char *buf, size_t len);
/* 1 for the card the host draws its desktop on: a console GPU with host_desktop not off. */
int gs_card_drives_desktop(const struct gs_config *cfg, const struct gs_card *card);
/* 1 when the card's vGPU type table is known (this boot's record or the kept one) and does not list type; 0 when it lists it or none is known. */
int gs_card_table_lacks(const struct gs_card *c, unsigned int type);
/* "type N (3 GiB)" with the size the card's table gives, the same on every generation. */
void gs_card_type_label(const struct gs_card *card, unsigned int id, char *buf, size_t len);
/*
 * 1 when the card may be given type id: always without a type table, else only a type of the table that the card has room for and,
 * with need above 0, that holds need VFs in the card's memory (a VF count the user chose: gs_card_type_refusal() refuses less).
 */
int gs_card_type_offered(const struct gs_card *card, unsigned int id, unsigned int need);
/* The labels of the types gs_card_type_offered() offers for need (gs_card_type_label(), comma-separated) in buf; their number. 0 and "" without a table. */
unsigned int gs_card_type_list(const struct gs_card *card, unsigned int need, char *buf, size_t len);
/* 1 when a selected card present under sys is that card: the host has a desktop on a GPU that this package brings up. */
int gs_selected_drives_desktop(const char *sys, const struct gs_config *cfg);
/* 1 when the host desktop libraries are wanted: host_desktop is not off, the display build is wanted, and a selected card draws the desktop. install, status and the host checks all ask this. */
int gs_desktop_libs_wanted(const char *sys, const struct gs_config *cfg, int want_display);
/*
 * vf_types.<address>: 0 when the card has no such key; 1 when it is usable (the list is as long as
 * the card's count, the sizes fit what the card places); -1 refused, with the plain reason and the key to change in why.
 */
int gs_card_mixed(const struct gs_config *cfg, const struct gs_card *card, char *why, size_t len);
/* "2 GiB, 2 GiB, 4 GiB" for the first n VFs of the card (a size the table does not give is "type N"); the status line of mixed sizes. */
void gs_card_sizes_text(const struct gs_config *cfg, const struct gs_card *card, unsigned int n, char *buf, size_t len);
/*
 * The card's memory as the vGPU manager divides it among the VFs: memory.total (fb_total_mib) rounded up to whole GiB, as memory.total
 * leaves out what the driver keeps for itself (6 MiB on the 12 GiB Ada, 73 MiB on the 16 GiB Blackwell). Measured: with 4 VFs the
 * 12 GiB Ada gave each VM 3072 MiB (2688 MiB of frame buffer after the 384 MiB the 8Q type reserves), and with 2 VFs the 16 GiB Blackwell
 * gave each the whole 8 GiB of DC-8Q. 0 when fb_total_mib is 0.
 */
unsigned int gs_card_mem_mib(unsigned int fb_total_mib);
/* 1 for the name of a time-sliced type with CUDA, a Q type ("NVIDIA RTX6000-Ada-2Q", "... DC-3Q"); 0 for any other class and for a MIG type ("... DC-1-2Q"). */
int gs_vgpu_name_q(const char *name);
/*
 * 1 with the sentence in buf when the card's type table or memory is not known, so no type size is checked: "could not read the GPU's memory
 * with nvidia-smi: REASON; type sizes were not checked" (REASON: card->mem_unread), or that it was not read this boot. 0 when both are known.
 */
int gs_card_unread_line(const struct gs_card *card, char *buf, size_t len);
/* Why nvidia-smi failed (exit status rc, its text out), into card->mem_unread: the first line it printed (NVML says why there), else its exit. */
void gs_card_unread_reason(struct gs_card *card, const char *out, int rc);
/*
 * The one fit rule: 1 when a type of mib MiB (its profile size, nvidia-smi's "FB Memory") has room on the card: no more than its
 * placeable memory and its own memory (gs_card_mem_mib()), each where known. The types a card is offered (gs_card_type_offered(),
 * setup's type question) and the filtered vGPU type table nvidia-vgpud reads (src/typetable.c) both ask it.
 */
int gs_card_fits_mib(const struct gs_card *card, unsigned int mib);
/* The instances of type on the card: the table's count bounded by the card's memory (gs_card_mem_mib() / the type's size); 0: no table or an unlisted type. */
unsigned int gs_card_type_instances(const struct gs_card *card, unsigned int type);
/*
 * The VF count asked of a card: the count the config sets (vf_types' length with mixed sizes, else vfs.<address>, else vfs);
 * without one, the default GS_DEFAULT_VFS lowered to the instances of the card's type its memory holds, once its type table is known.
 * The default then never leaves a VF without a type; a count the user set above that is refused (gs_card_type_refusal()).
 */
unsigned int gs_card_wanted_vfs(const struct gs_config *cfg, const struct gs_card *card);
/* The type table of the card kept beside b's build record from the last boot that read it (b NULL: none); the number of types. */
unsigned int gs_card_types_kept(const struct gs_build *b, struct gs_card *card);
/* 1 when the config's card entry for pf exists. The entry of pf, or NULL. */
const struct gs_card_choice *gs_config_card(const struct gs_config *cfg, const char *pf);

/*
 * The card's type table. gs_card_types_read runs `nvidia-smi vgpu -c -v -i <address>` through h->capture (the manager must be
 * running) and keeps the record GS_TYPEPLAN_NAME in h->run_dir for this boot; gs_card_types_load reads that record, so that
 * check and status, which never run nvidia-smi, judge by what activation saw. Each returns the number of types, 0 when there
 * is no table.
 */
#define GS_TYPEPLAN_NAME "typeplan"
/* The table of how many VFs fit each card's bridge window, kept by activation in the state directory: a record, removed by uninstall. */
#define GS_WINDOW_FIT_NAME "window-fit"
struct gs_host;
unsigned int gs_card_types_read(const struct gs_host *h, struct gs_card *card);
unsigned int gs_card_types_load(const struct gs_host *h, struct gs_card *card);
/* Record for this boot that, with c's VFs enabled, the driver gave type to only `held` of them; gs_card_types_load() puts it in the card and the type cap (gs_vgpu_card_types) follows it. */
void gs_card_held_store(const struct gs_host *h, const struct gs_card *c, unsigned int type, unsigned int held);
/* The name of <vgpuType id="type" name="..."> in vgpuConfig.xml text ("NVIDIA RTX6000-Ada-2Q"); 0 with buf filled, -1 when absent. */
int gs_vgpu_type_name(const char *xml, unsigned int type, char *buf, size_t len);
/* The profileSize of <vgpuType id="type"> in vgpuConfig.xml text in MiB (the "FB Memory" nvidia-smi lists for it); 0 when absent or unreadable. */
unsigned long long gs_vgpu_profile_mib(const char *xml, unsigned int type);
/* The framebuffer of <vgpuType id="type"> in vgpuConfig.xml text in MiB: what a VM of the type gets (the vGPU manager logs it as "Framebuffer:" at its start); 0 when absent. */
unsigned long long gs_vgpu_framebuffer_mib(const char *xml, unsigned int type);
/* The fbReservation of <vgpuType id="type"> in vgpuConfig.xml text in MiB: the memory the card keeps for a VM of the type beside its frame buffer; 0 when absent. */
unsigned long long gs_vgpu_reservation_mib(const char *xml, unsigned int type);
/* The gspHeapSize of <vgpuType id="type"> in vgpuConfig.xml text in MiB: the GSP heap the card keeps for a VM of the type; 0 when absent. */
unsigned long long gs_vgpu_gsp_heap_mib(const char *xml, unsigned int type);
/*
 * The frame buffer the vGPU manager gave the VM of a VF at its newest start of this boot (src/check.c): its journal names the VF and the
 * type ("Received start call ... GPU PCI id 00:03:00.5 config params vgpu_type_id=946") and then, from the same process, the size
 * ("Framebuffer: 0xa8000000"). The run-time readout of what a VF delivers: no sysfs field gives it.
 */
struct gs_vf_fb {
	struct gs_addr vf;
	unsigned int type, mib;
};
/* The VFs whose VM started this boot, newest start of each, from `journalctl -u nvidia-vgpu-mgr`; at most max. 0 when the journal cannot be read. */
unsigned int gs_mgr_framebuffers(const struct gs_host *h, struct gs_vf_fb *out, unsigned int max);
/*
 * 1 with the sentence in buf when the VM of VF vf of pf got less frame buffer at its newest start with type than the type's own (xml:
 * vgpuConfig.xml text). What caps it is the generation's (on Ada NVIDIA's fixed slot, which the ada-slot revision sizes); the readout is
 * the same on every generation. 0 otherwise.
 */
int gs_vf_fb_line(const struct gs_vf_fb *fb, unsigned int n, const char *xml, const struct gs_addr *pf, const struct gs_addr *vf, unsigned int type,
		  char *buf, size_t len);

/*
 * ---- the host display's video memory against the VMs' (src/deskmem.c, D172) ----
 *
 * A display server that cannot get its memory on a full card does not start, and the display manager restarts it in a loop: two DC-8Q
 * VMs on a 16 GB Blackwell left 414 MiB, Xorg failed to start, and NVIDIA's driver on the card stayed degraded until a cold boot.
 * GS_DESK_FLOOR_MIB is what a display server is counted to need when no larger use of its own is measured: above that failure.
 */
#define GS_DESK_FAILED_MIB 414u
#define GS_DESK_FLOOR_MIB 512u
struct gs_desk_need {
	unsigned int mib;      /* what the host display needs on the card; 0: no host display, or the console's use is not known */
	unsigned int card_mib; /* the card's memory (nvidia-smi memory.total, else the type table's record); 0: not known */
	int desktop;           /* a display server is or may be on the card (host_desktop not off, or one runs); 0: the console alone */
	int measured;          /* now_mib was read with nvidia-smi: memory.used less the frame buffer of the card's running VMs */
	unsigned int now_mib;
	char who[96];          /* the display server measured, "process PID (COMMAND)"; "" when none runs on the card */
};
/* Frame buffer plus reserved memory of type (vgpuConfig.xml text): what one VM of it takes of the card; 0 when the table does not size it. */
unsigned int gs_vgpu_vm_mib(const char *xml, unsigned int type);
/*
 * The host display's need on card c under cfg: none without the host console on the card (gs_display_console()); a display server's measured use, never
 * less than GS_DESK_FLOOR_MIB; the floor when no display server runs on the card or nvidia-smi cannot read it; the console's measured use
 * when host_desktop is off. xml sizes the running VMs' frame buffer (NULL: none is subtracted).
 */
void gs_desk_need_read(const struct gs_host *h, const struct gs_config *cfg, const struct gs_card *c, const char *xml, struct gs_desk_need *out);
/* 1 with the warning in buf when the n VMs of types (xml sizes them) leave the host display of pf less than need; 0 when they do not or nothing can be counted. */
int gs_desk_mem_line(const struct gs_addr *pf, const struct gs_desk_need *need, const char *xml, const unsigned int *types, unsigned int n,
		     char *buf, size_t len);
/* The types of the VMs that use the nvf VFs vf (vf_type[] each) by root's VM files: one per VF a VM holds, one per VM with mapping candidates only. */
unsigned int gs_desk_vm_types(const char *root, const struct gs_addr *vf, const unsigned int *vf_type, unsigned int nvf, unsigned int *out,
			      unsigned int max);
/*
 * check and `vm attach`: one line after prefix on out for each selected card (pf: that card alone; NULL: every one) whose VMs, those its
 * VFs are named by, leave its host display less than it needs. Told, never judged. Returns how many.
 */
unsigned int gs_desk_mem_print(const struct gs_host *h, const struct gs_config *cfg, const struct gs_addr *pf, FILE *out, const char *prefix);
/* cfg with vfs.<pf> set to vfs for that card alone (the per-card key of the planning copy; the config itself is not changed). */
void gs_config_with_card_vfs(const struct gs_config *cfg, const char *pf, unsigned int vfs, struct gs_config *out);
/* The table from the text nvidia-smi prints (a pure parse; tests feed it files). */
unsigned int gs_vtypes_parse(const char *text, struct gs_vtype *out, unsigned int max, unsigned int *placeable_mib);

/*
 * ---- the raised VF count of a Blackwell card (the livepatch module's blackwell_bdfs and blackwell_vfs) ----
 *
 * A Blackwell PF shows SR-IOV by itself, with the card's own TotalVFs (1 on the GB206). The livepatch presents a higher count
 * through blackwell_bdfs/blackwell_vfs, and NVIDIA's CPU-RM module follows the count the kernel shows; the count is raised only
 * where the card has room for it. Every input is read from the card, none is a constant.
 */

/* The functions of c's slot in use, as a mask (bit n = function n): the PF and the card's other functions, its VFs left out. */
unsigned int gs_card_slot_mask(const struct gs_card *c);
/*
 * The VF layout rule for card c (include/gs_devices.h): GS_ARI_FNS functions when the card decodes ARI numbers (Blackwell behind a
 * port that forwards ARI), else the GS_SLOT_FNS of its slot. gs_card_geom_mask() is the functions in use over that range,
 * gs_card_vf_geometry() the verdict for n VFs at the card's own sriov_offset and sriov_stride.
 */
unsigned int gs_card_geom_fns(const struct gs_card *c);
unsigned int gs_card_geom_mask(const struct gs_card *c);
enum gs_vf_geometry gs_card_vf_geometry(const struct gs_card *c, unsigned int n);

enum gs_bw_state {
	GS_BW_NONE,      /* not a Blackwell card, or absent */
	GS_BW_OFF_CONFIG,/* vfs is not set above the card's own TotalVFs */
	GS_BW_UNKNOWN,   /* the card's TotalVFs, VF layout or address space could not be read */
	GS_BW_NO_ROOM,   /* the address space or the VF layout holds no VF above the card's own TotalVFs */
	GS_BW_RAISE,     /* the livepatch presents count VFs */
};
struct gs_bw_raise {
	enum gs_bw_state state;
	unsigned int hw;    /* the card's TotalVFs register; 0 when unreadable */
	unsigned int want;  /* the VF count asked for: vfs from the config, else the count a loaded module presents this boot, else the default */
	int set;            /* 1 when the config sets vfs */
	unsigned int count; /* GS_BW_RAISE: the count to present; otherwise 0 */
	int driver_vfs;     /* the VFs per Blackwell card the installed build's driver accepts (gs_build.bw_vfcount): 0 when it lacks the VF-count sites (the driver keeps the card's own TotalVFs); -1: no record */
	unsigned int cap;   /* the most VFs the card could present: the generation's ceiling lowered by the slot and the address space above the card (the hardware count when none above it fits); 0: not judged */
	char why[384];      /* what limits or blocks it, a sentence part without a final stop; "" when nothing does */
};
/* The count a Blackwell card is asked for (gs_blackwell_raise() and gs_card_planned_vfs() both use it); see src/stack.c. */
unsigned int gs_bw_default_vfs(const struct gs_host *h, const struct gs_config *cfg, const struct gs_card *c);
/* The VFs the settings make the card present, as `status` shows them and activation plans them: gs_card_vfs() after gs_bw_default_vfs(). */
unsigned int gs_card_planned_vfs(const struct gs_host *h, const struct gs_config *cfg, const struct gs_card *c, char *why, size_t len);
/*
 * The raise for card c, c inspected (gs_card_inspect()); b is the installed build's record (the VFs its driver accepts). The count
 * asked for is vfs, else the default (as for every card). It is raised when the card has room
 * for at least one more VF than its own count; an explicit vfs of the card's own count or less keeps it.
 */
void gs_blackwell_raise(const struct gs_host *h, const struct gs_config *cfg, const struct gs_build *b, const struct gs_card *c,
			struct gs_bw_raise *r);
/* 1 when r raises the count and the installed build's driver accepts fewer VFs per Blackwell card (gs_bw_raise.driver_vfs): only install fixes it. */
int gs_bw_driver_short(const struct gs_bw_raise *r);
/* The status and host-check sentence for r; 0 and an empty buf when r has nothing to say. */
int gs_bw_raise_line(const struct gs_bw_raise *r, char *buf, size_t len);
/*
 * The Blackwell PFs of cfg's selection the livepatch raises (gs_blackwell_raise() of each, GS_BW_RAISE only) and the count each
 * is raised to. Returns how many; pfs and counts have room for GS_CFG_MAX_BDFS entries.
 */
unsigned int gs_livepatch_blackwell(const char *sys, const struct gs_config *cfg, const struct gs_build *b, struct gs_addr *pfs,
				    unsigned int *counts);
/* The module's pf_vfs= text: GS_MAX_PFS entries "address=N" and the commas between them. */
#define GS_PF_VFS_STR_SIZE (GS_MAX_PFS * (GS_BDF_STR_SIZE + 4))
/*
 * What the livepatch is loaded with on a host, from one call: the PFs with hidden capabilities and the count each gets
 * (gs_livepatch_pfs()), the Blackwell PFs it raises and the count each is raised to (gs_livepatch_blackwell()), the two lists
 * as the module's bdfs= and blackwell_bdfs= texts, and whether it is loaded at all (needed: either list has a PF). vfs and bw_vfs are
 * the module's vfs= and blackwell_vfs=: the count every PF of the list has, else the largest. pf_map is the module's pf_vfs=,
 * "" when every list is uniform: the module then needs no per-PF count. vfs_set: a PF of the first list has its count set in the
 * config, so the module is given vfs= even when it equals the module's own default.
 */
struct gs_livepatch_plan {
	struct gs_addr pfs[GS_CFG_MAX_BDFS];
	unsigned int npfs, vfs, pf_vfs[GS_CFG_MAX_BDFS];
	struct gs_addr bw_pfs[GS_CFG_MAX_BDFS];
	unsigned int nbw, bw_vfs, bw_pf_vfs[GS_CFG_MAX_BDFS];
	char bdfs[GS_BDF_LIST_STR_SIZE], bw_bdfs[GS_BDF_LIST_STR_SIZE];
	char pf_map[GS_PF_VFS_STR_SIZE];
	int vfs_set;
	int needed;
};
/* b is the installed build's record (NULL: none; only the kept type table of a Blackwell card is read from it). */
void gs_livepatch_plan(const char *sys, const struct gs_config *cfg, const struct gs_build *b, struct gs_livepatch_plan *plan);
/* The plan's needed. */
int gs_livepatch_needed(const char *sys, const struct gs_config *cfg, const struct gs_build *b);
/* The installed build's record as gs_build_identity() reads it, into store: store, or NULL when none is judged. */
const struct gs_build *gs_build_judged(const struct gs_build_src *src, int live, struct gs_build *store);
/* gs_livepatch_needed() with the installed build's record read as gs_build_identity() reads it (src NULL: the live host's when live; else none is judged). */
int gs_livepatch_needed_src(const char *sys, const struct gs_config *cfg, const struct gs_build_src *src, int live);
/* 1 when the card shows the host console and desktop: display is not off and it is the boot display GPU (the rule in pci.c). */
int gs_display_console(const struct gs_config *cfg, const struct gs_card *c);
/* The one notice for a host display on a vGPU card (NVIDIA runs one without): setup's plan and its host console question show it. */
#define GS_HOST_DISPLAY_NOTICE "NVIDIA does not officially support a host display on a vGPU card."
/* The one notice for host CUDA on a vGPU card: setup's plan and its host CUDA question show it. */
#define GS_HOST_CUDA_NOTICE "NVIDIA does not officially support host CUDA on a vGPU card."
/*
 * The VF count geforce-sriov presents for card pf of table row e whose hardware TotalVFs reads raw: the count asked for
 * (gs_config_vfs_for()) capped by the card's ceiling (gs_vf_ceiling(): a raw 1 counts as GS_DEFAULT_VFS on Ada; never above
 * the generation's ceiling).
 */
unsigned int gs_effective_vfs(const struct gs_device *e, const struct gs_config *cfg, const char *pf, unsigned int raw);
/*
 * The configured VF count of card pf against its table row: -1 with why when the count is set above what the generation
 * presents (gs_generation_vf_ceiling()) or the card offers (its hardware TotalVFs, gs_vf_ceiling()); 0 otherwise. A count that
 * is not set is the generation's default and always passes.
 */
int gs_vfs_check(const struct gs_device *e, const struct gs_config *cfg, const char *pf, char *why, size_t len);
/* "hardware default 16, geforce-sriov presents 4 (default)" for a listed card. */
void gs_vfs_describe(const struct gs_device *e, const struct gs_config *cfg, const char *pf, char *buf, size_t len);
/* SR-IOV presented with sriov_totalvfs 1..vfs, the count this card is to get? 0, or -1 with why. */
int gs_check_presented(const struct gs_card *c, unsigned int vfs, char *why, size_t len);

/* The most companion functions one card may have unbound in one transaction (activation). */
#define GS_PLAN_MAX_UNBIND 8

/* Install-time selection check: the PF may legitimately be bound to nvidia or to no driver. */
int gs_check_selectable(const struct gs_card *card, char *reason, size_t len);

/*
 * Console users of a boot display PF, read by gs_display_inspect(). The only firmware framebuffer
 * it accepts is the kernel's simple-framebuffer.N platform device whose parent is this PF.
 */
enum gs_fw_state { GS_FW_NONE, GS_FW_RELEASED, GS_FW_BOUND };
struct gs_display {
	char fw[64];              /* the PF's own simple-framebuffer.N, "" when it has none */
	char fw_dir[GS_PATH_MAX]; /* its resolved sysfs directory */
	char fw_driver[64];       /* its driver; "" when unbound (released) */
	unsigned int nconsumers;  /* fb and DRM devices of that framebuffer */
	int proc_checked;         /* /proc/iomem and /proc/consoles were read */
	char refuse[384];         /* why releasing the console is not safe; "" when it is */
};

/*
 * Reads sysroot and, when procroot is not NULL, procroot/iomem and procroot/consoles. Any user
 * of the card's memory or console other than its own firmware framebuffer, an unreadable source,
 * or a firmware framebuffer that cannot be attributed to this PF sets refuse.
 */
int gs_display_inspect(const char *sysroot, const char *procroot, const struct gs_card *c, struct gs_display *d);
static inline enum gs_fw_state gs_display_fw_state(const struct gs_display *d)
{
	return !d->fw[0] ? GS_FW_NONE : d->fw_driver[0] ? GS_FW_BOUND : GS_FW_RELEASED;
}
/*
 * /proc/iomem text: the only resource inside a BAR of pf may be one BOOTFB, and only when the PF
 * has its firmware framebuffer; while that is released, nothing may remain inside BOOTFB.
 * 0 or -1 with why.
 */
int gs_iomem_check(const char *iomem, const char *pf, enum gs_fw_state fw, char *why, size_t len);
/* /proc/consoles text: -1 with why when an early EFI framebuffer console (efifb) is registered. */
int gs_consoles_check(const char *consoles, char *why, size_t len);

/*
 * The driver step's record (GS_DRIVER_BUILD) against the nvidia.ko installed for a kernel release.
 * ABSENT: no record names this release; PRESENT: a record for it names another module (or the module's
 * GNU build-id cannot be read); MATCHES: the module's build-id is the recorded module_build_id.
 */
enum gs_build_state { GS_BUILD_ABSENT, GS_BUILD_PRESENT, GS_BUILD_MATCHES };
struct gs_build {
	enum gs_build_state state;
	int record_read;         /* the record file was read */
	char record[GS_PATH_MAX], release[128];
	char module[GS_PATH_MAX]; /* the nvidia.ko read; "" when none was found */
	char found_id[129];      /* its GNU build-id; "" when unreadable */
	char rec_kernel[128], rec_sha256[65], rec_id[129]; /* the recorded values */
	char driver_version[128];
	int display, host_cuda;       /* -1 when not recorded */
	char client_accept[32];       /* the version of the libraries nvidia.ko accepts besides its own (client_accept=); empty: none */
	int bw_vfcount;               /* the record's blackwell_vfcount=N: the VFs per Blackwell card the build's driver accepts; 0 when the record names none (the build lacks the VF-count sites); -1: no record read */
};

/* The one host driver major this release builds for; every vGPU host build of it is admitted. */
#define GS_HOST_MAJOR 580

/*
 * What the CLI knows about a host driver version by name: the blocks of scripts/gs-driver-versions.tbl
 * (the build makes src/gs_versions.inc from it), which hold the companion versions, the checked downloads
 * and the wording of the guest drivers. A host version with no block is a normal case; nothing about a
 * build depends on one. A field a block does not record is NULL.
 */
struct gs_confirmed_version {
	const char *host;           /* NVIDIA's vGPU host driver */
	const char *second;         /* the Linux driver package for display and host CUDA builds */
	const char *public;         /* NVIDIA's public kernel module source for display builds */
	const char *guest;          /* guest drivers for every card, as printed */
	const char *second_grid;     /* SHA-256 of the second package as the vGPU guest driver (.run); NULL when not recorded */
	const char *open_public_url; /* where NVIDIA's public open-gpu-kernel-modules source is fetched (https) */
	const char *open_public_sha256; /* SHA-256 of that file */
	const char *host_sha256;     /* SHA-256 of NVIDIA's vGPU host package (.run) of this host version; NULL when not recorded */
	const char *windows;         /* the Windows guest driver of the same NVIDIA release; NULL when not recorded */
	const char *windows_sha256;  /* SHA-256 of that driver's .exe */
};
const struct gs_confirmed_version *gs_confirmed_versions(size_t *count);
/* The first block's host version: the one a hint names when it needs a single version. */
const char *gs_default_host_version(void);
/*
 * NVIDIA's kernel tree when none is named, by the driver step's rule: the one directory /usr/src/nvidia-<major>.*. With none or
 * several, the pattern itself (never a directory). gs_nvidia_source_candidates writes the matching directories, space separated, to
 * list and returns their number.
 */
const char *gs_nvidia_source_default(void);
unsigned int gs_nvidia_source_candidates(char *list, size_t len);
/* Replace the table (tests); NULL puts the built-in one back. The rows must outlive their use. */
void gs_confirmed_versions_set(const struct gs_confirmed_version *rows, size_t count);

enum gs_resource_fit_state { GS_RESOURCE_FIT_UNKNOWN, GS_RESOURCE_FIT_OK, GS_RESOURCE_FIT_INSUFFICIENT };
struct gs_resource_fit {
	enum gs_resource_fit_state state;
	unsigned int vfs;
	unsigned long long nonprefetch_need, prefetch_need;
	unsigned long long nonprefetch_window, prefetch_window;
	const char *source;
	/* 1 when only the growth room is unknown (a root port under the host bridge) and the
	 * rescan itself decides; the removal is still verified afterwards. */
	int room_unknown;
	/* The card's own prefetchable BARs, counted in prefetch_need when the card stays below the same bridge window as its VFs
	 * (a card whose VF count the livepatch raises); 0 otherwise. */
	unsigned long long prefetch_own;
	/* nonprefetch_need and prefetch_need are the window sizes the kernel asks for with this count (gs_win_need): the PF's and the other functions' BARs included. */
	unsigned int fits;       /* the largest count whose need the windows (and the room above) hold; valid when fits_known */
	int fits_known;
	int fits_certain;        /* 0: counted only for a room the card's bus cannot show (a root port) */
	int sizes_unknown;       /* a VF BAR size could not be read: the need is not known */
	const char *unknown_why;
};
/* The record file, the kernel release and the nvidia.ko for it ("" or NULL: none found). Reads files only. */
enum gs_build_state gs_driver_build_read(const char *record, const char *release, const char *module,
					 struct gs_build *out);
/*
 * The sentence check and activate print for b: 0 when the module is the driver step's build,
 * 1 otherwise, with the command that rebuilds it and the features the record names.
 */
int gs_build_line(const struct gs_build *b, char *line, size_t len);
/*
 * status: the provenance the build record (a path) holds, "patch set SHA256; rows the record names: ..." in buf: its patchset_sha256 and
 * the rows its keys name (ada_placement, ada_slot, blackwell_vfcount, type_table_rows, display_idx39, client_accept, gr_caps).
 * Nothing else is inferred. 1, or 0 with buf "" when the record cannot be read.
 */
int gs_build_provenance(const char *record, char *buf, size_t len);
/* The nvidia.ko a release would load, found as the driver step finds it. 0, or -1 with out "". */
int gs_nvidia_module_path(const char *release, char *out, size_t len);
/*
 * Whether the *.conf files of the modprobe.d directory dir hold nvidia back at boot (a `blacklist nvidia`
 * line and an `install nvidia /bin/false` line): 0 with files naming the file, or both files when the
 * lines are in different ones ("a and b"); -1 when they do not.
 */
int gs_nvidia_hold(const char *dir, char *files, size_t len);
/* Fixture sources for the driver build check (tests); a NULL field is the live host's. */
struct gs_build_src {
	const char *record;  /* NULL: GS_DRIVER_BUILD */
	const char *release; /* NULL: the running kernel's */
	const char *module;  /* NULL: `modinfo -k <release> -n nvidia`, else /lib/modules/<release>/updates/dkms/nvidia.ko */
};
/*
 * 1 when the installed nvidia.ko is the driver step's build and the nvidia module loaded under sysroot
 * (its build-id note) is another build; 0 otherwise. src NULL: the live host's, skipped on a fixture root.
 */
int gs_loaded_not_installed(const char *sysroot, const struct gs_build_src *src);

/* Read-only commands. sysroot NULL means the live /sys. */
struct gs_diag_opts {
	const char *sysroot;
	/* The feature selection and build inputs install would get, judged before it runs. */
	int display_set, host_cuda_set, host_cuda;
	int host_desktop_set, host_desktop; /* --host-desktop=on|off (enum gs_host_desktop) */
	int skip_driver;           /* --skip-driver: install builds nothing, so no build input is needed */
	enum gs_display_mode display;
	const char *companion_file, *nvkms_source;
	const char *config_path;   /* NULL: default rules (see gs_diag_config) */
	struct gs_addr devices[GS_CFG_MAX_BDFS];
	unsigned int ndevices;
	int disable_d3cold;       /* install writes d3cold=off (needs a laptop GPU among those judged) */
	const char *driver_file;   /* install extracts NVIDIA's tree from this package */
	const struct gs_build_src *build; /* NULL: the live host's, skipped on a fixture root */
	const char *modprobe_dir; /* modprobe.d to read; NULL: /etc/modprobe.d, skipped on a fixture root */
	const char *plugin;       /* libnvidia-vgpu.so to check; NULL: NVIDIA's plugin link, skipped on a fixture root */
	const char *unit_dir;     /* unit directory whose vGPU daemon drop-ins to read; NULL: systemd's unit
				   * directories, skipped on a fixture root */
	const char *run_dir;      /* status: where GS_ACTIVATING_NAME is; NULL: GS_RUN_DIR, skipped on a fixture root */
	const char *kernel_hook_dir; /* status: where the kernel hook's failure files are; NULL: GS_KERNEL_HOOK_FAILED, skipped on a fixture root */
	const char *vm_root;      /* status: the root the VM configs and pid files are read under (gs_vf_users()); NULL: the live host "" */
	int (*unit_capture)(const char *const argv[], char *out, size_t len); /* status: runs its commands (whether Proxmox's pve-nvidia-sriov@ units are enabled, the scheduler state of each card); NULL: gs_run_capture on the live host, no command on a fixture root */
};
int gs_cmd_devices(void);
/*
 * The host checks (the old doctor), one function with two callers. GS_HOSTCHECK_PRE: what install would meet on
 * this host, printed with every [OK|INFO|WARN|FAIL] line and the failure count; `install --dry-run` and setup
 * run it. GS_HOSTCHECK_POST: the state of an installed host, printed only as INFO, WARN and FAIL lines, for
 * status to follow its own lines with. Returns GS_EXIT_REFUSED when a line is a FAIL, GS_EXIT_USAGE for
 * --disable-d3cold without a laptop GPU, else GS_EXIT_OK.
 */
enum gs_hostcheck_mode { GS_HOSTCHECK_PRE, GS_HOSTCHECK_POST };
int gs_hostcheck(const struct gs_diag_opts *opts, enum gs_hostcheck_mode mode);
int gs_cmd_status(const struct gs_diag_opts *opts);
/* The selection a diagnostic is about, as install will write it: o->devices over cfg's bdfs (the per-card keys of a card that is not in it dropped). */
void gs_diag_selection(const struct gs_diag_opts *o, const struct gs_config *cfg, struct gs_config *sel);
/*
 * The VF line of a card: gs_vfs_describe() of its table row, or, for a row that holds no TotalVFs (Blackwell) and a card
 * that presents SR-IOV, the count the card reads and the one geforce-sriov presents.
 */
void gs_card_vfs_describe(const struct gs_card *c, const struct gs_config *cfg, char *buf, size_t len);

/*
 * report: the host, the GPUs, the driver, the settings, `status`, the host checks and the kernel log in one
 * block with private details removed, printed (or written to out_path). sysroot, config_path: as for status.
 */
struct gs_report_opts {
	const char *sysroot;
	const char *config_path;
	const char *out_path;
	const struct gs_build_src *build; /* the build record and release to judge; NULL: the live host's, not judged on a fixture root */
};
int gs_cmd_report(const struct gs_report_opts *opts);

/* What report removes: names of this host and its people, and a count of every kind of removal. */
#define GS_REDACT_NAMES 32
struct gs_redactor {
	char host[GS_REDACT_NAMES][64], user[GS_REDACT_NAMES][64];
	unsigned int nhost, nuser;
	unsigned int n_ip, n_mac, n_uuid, n_serial, n_name, n_license;
};
void gs_redactor_init(struct gs_redactor *r);
void gs_redactor_add_host(struct gs_redactor *r, const char *name);
void gs_redactor_add_user(struct gs_redactor *r, const char *name);
/* The host name and the people's accounts of this machine. */
void gs_redactor_collect(struct gs_redactor *r);
/* text without private details, one line at a time; malloc'd, the caller frees it. */
char *gs_redact(struct gs_redactor *r, const char *text);
/* The plain line for a VM start the driver refused for channel IDs, or NULL when the log has none. */
const char *gs_report_chid_note(const char *log);
/* The last max lines of log naming geforce_sriov, NVRM, nvidia-modeset, nvidia-vgpu-vfio or AER; omitted counts the earlier ones. malloc'd. */
char *gs_report_log_filter(const char *log, unsigned int max, unsigned int *omitted);
/* `nvidia-smi vgpu -q` kept to the GPU, its active vGPUs and per vGPU name, type, guest driver and frame-rate limit. malloc'd. */
char *gs_report_vgpu_q(const char *text);
/* The vGPU starts in NVIDIA's vGPU manager journal (`journalctl -o short`): VF, config params and FRL, the last 16. malloc'd. */
char *gs_report_vgpu_starts(const char *journal);
/* The manager journal's warnings and errors, each message once with its count, none about licensing, the last max; omitted counts the earlier ones. malloc'd. */
char *gs_report_mgr_problems(const char *journal, unsigned int max, unsigned int *omitted);
/*
 * One line about a Proxmox VM definition that names one of vfs in a hostpci line (an address, host=, or a resource mapping of maps
 * that lists one) or its args: ostype, machine, localtime, vga, the hostpci lines of those VFs (address, mdev=, pcie=, other options by
 * name; a mapping without its name), whether args names a VF, whether a hookscript is set. Nothing else of the definition. 1 with out
 * set, 0 when the VM names none of vfs.
 */
struct gs_mapping;
int gs_report_pve_vm(const char *vmid, const char *conf, const char *const *vfs, unsigned int nvf, const struct gs_mapping *maps,
		     unsigned int nmaps, char *out, size_t len);
/* The report before redaction; malloc'd. */
char *gs_report_body(const struct gs_report_opts *o);

/*
 * Where prepare reads and writes: gs_host_live, or a fixture tree with a simulated kernel behind
 * write_attr and run (tests).
 * Deadline callbacks execute one operation, returning -ETIMEDOUT when its
 * completion is uncertain. Fixtures should model the same single operation
 * and may inject a timeout; NULL falls back to the synchronous callback.
 * State records use state_dir and run_dir in the fixture filesystem.
 *
 * The same code runs on every host. What differs between the real system and a fixture is data in
 * this structure, never a test of which one it is: root prefixes the host's other files, build
 * says where the build record is, and enable_prereq vets the programs the real runner will execute.
 */
/* 1 when one of the n addresses of sel is an Ada card by its device attribute below sys: the build carries ada-slot. */
int gs_fb_ada_selected(const char *sys, const struct gs_addr *sel, unsigned int n);
/*
 * Host use of card c under cfg (D183): the card shows the host display (gs_display_console(): display=boot-gpu and it is the boot
 * display GPU), or host CUDA is on (host_cuda=on reaches every NVIDIA GPU of the host). The host's own programs then hold memory
 * and GPU channels on the card. Mixed sizes are refused on such a card (gs_card_mixed()).
 */
int gs_card_host_use(const struct gs_config *cfg, const struct gs_card *c);
/*
 * Host use (gs_card_host_use()) of an Ada card: host allocations can land in a stopped VM's fixed slot, so such a card takes its
 * VMs from free memory (the ada-placement row). 0 for every other generation.
 */
int gs_card_ada_host_use(const struct gs_config *cfg, const struct gs_card *c);
/* 1 when a selected card below sys has Ada host use (gs_card_ada_host_use()): the build carries ada-placement. */
int gs_fb_ada_host_use(const char *sys, const struct gs_config *cfg);
/*
 * 1 when card c shows the host display under cfg (gs_display_console(): display=boot-gpu and the card is the boot display GPU)
 * and its generation needs the display-idx39 row (gs_generation_display_idx39(): Ada and Ampere). 0 with the display off and
 * on a Blackwell card, which keep NVIDIA's behaviour.
 */
int gs_card_display_idx39(const struct gs_config *cfg, const struct gs_card *c);
/* 1 when a selected card below sys asks for the display-idx39 row (gs_card_display_idx39()): the build carries it. */
int gs_fb_display_idx39(const char *sys, const struct gs_config *cfg);
/* The VF count the driver step carries for the selected Blackwell cards (--blackwell-vfs): the largest configured count of them (1 to GS_VFS_MAX, the parser's range), 0 when none is selected. */
unsigned int gs_fb_blackwell_vfs(const char *sys, const struct gs_config *cfg);
/*
 * The line status and check print for an Ada card with numvfs VFs enabled, read from the placement_id
 * file of each VF below sys (no nvidia-smi, which can hang). The line starts with "VM video memory:".
 * A VF with type 0 has no vGPU, and NVIDIA's driver answers its placement_id with ENXIO: it is left out.
 * A VF that reads a number has NVIDIA's fixed slot; "Not Applicable" means a VM takes free memory when it
 * starts. host_use (gs_card_ada_host_use()) says which of the two the card should have: fixed slots
 * without host use, free memory with it. Another state names the rebuild. A file that cannot be read,
 * or reads anything else: that is said. No VF with a type: the line says it is shown once one has a type.
 * Returns 1 for the expected state, 0 for the others.
 */
int gs_ada_placement_line(const char *sys, const struct gs_addr *pf, unsigned int numvfs, int host_use, char *line, size_t len);

/* One VF BAR as the kernel sizes it at enumeration (gs_win_probe_vf_bar()); size 0: the BAR is not implemented. */
struct gs_vf_bar_probe {
	unsigned long long size;
	int prefetch, is64;
};
struct gs_host {
	const char *sys;       /* sysfs root */
	const char *proc;      /* procfs root */
	const char *state_dir; /* the guard GS_ATTEMPT_NAME */
	const char *run_dir;   /* this boot: GS_ACTIVATING_NAME while an activation runs */
	const char *root;      /* prefix of /etc/systemd and /run/systemd; "" or NULL: the real root */
	/* The build record and module to judge when the caller names none; NULL: none is known, nothing is judged. */
	const struct gs_build_src *build;
	/* The programs the VF enable runs are safe to run as root: 0, or -1 with why. NULL: nothing to vet. */
	int (*enable_prereq)(const struct gs_config *cfg, char *why, size_t len);
	/* The real system: the caller must be root and hold the lock, and the config must be root's. */
	int system;
	int (*write_attr)(const char *path, const char *value);
	int (*run)(const char *const argv[]);
	/* argv run with its standard output kept, as gs_run_capture; NULL: nothing is run (tests) */
	int (*capture)(const char *const argv[], char *out, size_t len);
	int (*write_attr_deadline)(const struct gs_host *, const char *, const char *, unsigned int);
	int (*run_deadline)(const struct gs_host *, const char *const [], unsigned int);
	/* Open path (read and write) once, as a program would, and close it: 0, -errno, or -ETIMEDOUT after ms. NULL: -ENOSYS. */
	int (*open_node)(const struct gs_host *, const char *path, unsigned int ms);
};
extern const struct gs_host gs_host_live;
/* 1 when nvidia-vgpud's journal says it does not support the card pf (it then registers no vGPU types); why names the card. src/check.c */
int gs_vgpud_unsupported(const struct gs_host *h, const struct gs_addr *pf, char *why, size_t len);
/* The lines of nvidia-vgpud's journal of this boot that say it refused a type entry ("failed to set vGPU config information"); 0 when unreadable. */
unsigned int gs_vgpud_refusals(const struct gs_host *h);
/*
 * Activation's work on the unselected GPUs, one journal line for each. A GPU that NVIDIA's driver bound
 * and cannot start is released: its node is opened once, and when that fails with EIO the card gets
 * driver_override GS_UNSELECTED_RELEASED and is unbound. Only a GPU outside the device table, bound to nvidia,
 * without a driver_override, is tested, the boot display GPU too. Nothing else is touched, and the step never
 * changes the exit status.
 */
#define GS_UNSELECTED_RELEASED "geforce-sriov-released"
#define GS_UNSELECTED_OPEN_MS 30000u
/* The step stops testing after this long; one card's tests run at most GS_UNSELECTED_CARD_MS more. */
#define GS_UNSELECTED_BUDGET_MS 120000u
#define GS_UNSELECTED_CARD_MS (GS_MODULE_DEADLINE_MS + GS_UNSELECTED_OPEN_MS + 5 * SYSFS_DEADLINE_MS)
void gs_unselected_release(const struct gs_host *h, const struct gs_addr *sel, unsigned int nsel);
/* The live host's build record and module: every field NULL, so each takes its default. */
extern const struct gs_build_src gs_build_live;
/* gs_host_live's enable_prereq: sriov-manage is a root-owned executable, and lspci and setpci exist for it. */
int gs_enable_prereq(const struct gs_config *cfg, char *why, size_t len);

/* Mutating commands: live system only. */
struct gs_overrides {
	int ari, msix; /* GS_SW_* */
};

/*
 * Laptop GPUs and D3cold (docs/laptops.md#d3cold). gs_laptop_gpus: the laptop rows (gs_device.laptop) among
 * the n addresses of list, by each one's device attribute below sys (readable while the card is off), into
 * out; returns how many. gs_d3cold_usage: --disable-d3cold without a laptop GPU selected, said on standard
 * error; returns GS_EXIT_USAGE.
 */
unsigned int gs_laptop_gpus(const char *sys, const struct gs_addr *list, unsigned int n, struct gs_addr *out);
int gs_d3cold_usage(void);
/*
 * Why activate refuses the laptop GPUs laptops (n of them) while the config has no d3cold=off: the text after
 * "refused, nothing changed: ", ending with the install command that keeps the selection sel.
 * Each line after the first starts with indent. buf takes GS_D3COLD_WHY_SIZE bytes.
 */
#define GS_D3COLD_WHY_SIZE 1536
void gs_d3cold_why(char *buf, size_t len, const struct gs_addr *laptops, unsigned int n, const struct gs_addr *sel,
		   unsigned int nsel, const char *indent);

/*
 * The CPU-RM host stack (docs/driver-patch.md#revisions). activate: enable the VFs of a
 * selected PF that has none, load nvidia_vgpu_vfio, restart nvidia-vgpud and nvidia-vgpu-mgr,
 * set the vGPU type on each VF of each selected PF, then power/control=on on each VF, gated on the
 * readback, and print what check prints.
 * check: read-only gate before every VM start. Both act on every selected card; activate refuses
 * while any vGPU exists.
 */
#define GS_VGPU_TYPE_MAX 999999u
/* The vGPU type of a card's VFs: gs_card_type(); without a key of the user's, gs_card_default_type(). */
/* Where NVIDIA's host package installs its vGPU type list; activate reads profile sizes from it. */
#define GS_VGPU_CONFIG "/usr/share/nvidia/vgpu/vgpuConfig.xml"
/*
 * Which part of the step list a run takes. The boot units split one activation where NVIDIA's daemons start, so that systemd starts
 * them once, after the VFs: ENABLE runs the steps before GS_STEP_VGPUD (geforce-sriov-activate.service, ordered before the daemons)
 * and ends with the VFs enabled, the lock cleared and the activating record kept; FINISH runs GS_STEP_VGPUD and the steps after it
 * (geforce-sriov-activate-finish.service, ordered after the daemons) and ends as a whole run does.
 */
enum gs_act_stage { GS_STAGE_ALL, GS_STAGE_ENABLE, GS_STAGE_FINISH };
struct gs_activate_opts {
	struct gs_addr devices[GS_CFG_MAX_BDFS]; /* check --device; none: every selected GPU (activate: always none) */
	unsigned int ndevices;
	int dry_run;
	int boot;                /* --boot: first wait up to GS_BOOT_BIND_WAIT_MS for each selected PF to bind to nvidia */
	enum gs_act_stage stage; /* --before-daemons, --after-daemons (each implies --boot); GS_STAGE_ALL otherwise */
	unsigned int boot_wait_ms; /* --boot's wait; 0: GS_BOOT_BIND_WAIT_MS (tests use a short one) */
	unsigned int holder_wait_ms; /* --boot's wait for a process that holds a selected GPU's device node to let go; 0: GS_HOLDER_WAIT_MS */
	unsigned int enable_retry_ms; /* how long sriov-manage -e is retried while a program holds the GPU; 0: ENABLE_RETRY_MS (tests use a short one) */
	unsigned int types_wait_ms; /* wait for a VF's vGPU types after the daemons start; 0: 15 s (tests use a short one) */
	const char *plugin;      /* libnvidia-vgpu.so whose SHA-256 must be the patched plugin copy; NULL: not checked (tests) */
	const char *vgpu_config; /* NVIDIA's vgpuConfig.xml the type table is made from; NULL: no table is written (tests) */
	const struct gs_build_src *build; /* driver build check; NULL: the live host's, skipped on a fixture host */
	int clear_guard;
	int daemon_ready;
	int stop_display_manager; /* setup obtained consent to stop the display manager */
	int interactive;          /* a person can answer: activate asks before it stops the display manager */
	int in_fd;                /* where the answer is read from when interactive */
};
#define GS_BOOT_BIND_WAIT_MS 30000u
/* A host service that polls the GPUs early (nvidia-smi, an exporter, nvidia-persistenced) holds the device nodes while its NVML
 * queries run; each is bounded by GS_CAPTURE_TIMEOUT_MS. The boot activation waits for three of them to end. */
#define GS_HOLDER_WAIT_MS (3 * GS_CAPTURE_TIMEOUT_MS)
/* --type and type.<address>= value: decimal 1..GS_VGPU_TYPE_MAX without a leading zero. 0 or -1. */
int gs_parse_vgpu_type(const char *value, unsigned int *out);
/*
 * Verdict on the plugin's SHA-256 sha: 0 when it is the digest the driver step's build record (record) holds as
 * plugin_sha256, else -1 with why naming path and real (its resolved path).
 */
int gs_plugin_verdict(const char *record, const char *path, const char *real, const char *sha, char *why, size_t len);
/* What the plugin is, as a clause for the OK line: "the patched plugin copy". */
const char *gs_plugin_kind(void);
int gs_cmd_activate(const struct gs_activate_opts *o);
/*
 * The frame-rate cap of one VF (src/frl.c): writes the value of f to nvidia/vgpu_params and reads it back. The attribute is writable
 * only while no VM holds the VF, after the VF's type is set (a type reset clears it) and before the VM starts. 0 written and read back;
 * 1 nothing to write (f is unset or on); -ETIMEDOUT when the write did not finish; another -errno (-EPERM: a VM holds the VF, -ENOENT:
 * no vgpu_params), or -EIO when the readback differs. why: the one-line reason of a failure.
 */
int gs_frl_write_vf(const struct gs_host *h, const struct gs_frl *f, const char *vf, char *why, size_t len);
/* What the VF's vgpu_params holds now (without the newline): 0, or -errno when it cannot be read. */
int gs_frl_read_vf(const struct gs_host *h, const char *vf, char *buf, size_t len);
/*
 * `geforce-sriov retype VF`: gs_repair_vf() on the live host (root, the lock, the config). gs_repair_vf sets the vGPU type of the
 * VF to 0 and then to the type activation gives it, while nvidia-vgpu-mgr runs, and reads it back. It refuses (GS_EXIT_REFUSED, nothing
 * written) when the address is not a VF of a selected card, a running VM holds the VF (gs_vf_users), the manager is not running, or the
 * card's type table gives that VF no type. GS_EXIT_FAIL when a write failed, or did not finish.
 */
int gs_cmd_repair_vf(const char *vf);
int gs_repair_vf(const struct gs_host *h, const struct gs_config *cfg, const char *vf);
/*
 * `geforce-sriov retype`: gs_retype() on the live host, the frame-rate cap keeper (src/activate.c). On a card with a cap of its own
 * (gs_frl_keeper()) it sets the type that a stopped Proxmox VM's mdev= names, then the cap, on every VF of the card that reads 0, except a
 * VF a running VM holds or Proxmox has reserved (var/run/qemu-server/pci-id-reservations); nothing on any other card, while an activation
 * runs or did not finish, or while nvidia-vgpu-mgr is stopped. Prints only the VFs it changes. systemd runs it through
 * geforce-sriov-retype.path when a file of /run/qemu-server changes. 0, GS_EXIT_FAIL, or GS_EXIT_COLD_CYCLE.
 */
int gs_cmd_retype(void);
int gs_retype(const struct gs_host *h, const struct gs_config *cfg);
/* activate after the root check, lock and config load. */
int gs_activate(const struct gs_host *h, const struct gs_config *cfg, const struct gs_activate_opts *o);
/*
 * 1 when activate would take its short path: every selected card has its VFs enabled and registered with NVIDIA's daemons, and no
 * run left its activating record. That path writes only VF attributes (a type, the power state, the frame-rate cap) and loads a
 * module that is missing; it stops no display manager and touches no PF. 0 otherwise, also when the state cannot be read.
 */
int gs_activate_settled(const struct gs_host *h, const struct gs_config *cfg);
/*
 * gs_activate_settled(), and activate would load no module now: the display stack is loaded with the planned gpu_allow (or no
 * selected card shows the host display), nvidia_uvm is loaded (or host CUDA is off), and the livepatch is loaded with the planned
 * parameters (or no card needs it). Setup activates on a host whose running nvidia module is not the installed build only then:
 * a module of the new build loaded into the old core can hang the host.
 */
int gs_activate_in_place(const struct gs_host *h, const struct gs_config *cfg);
int gs_cmd_check(const struct gs_activate_opts *o);
/*
 * check against h->sys with cfg (tests use a fixture host); a point-in-time read with no lock, so
 * nothing stops a daemon restart between it and a VM start. NOT READY while h->state_dir holds the
 * guard or h->run_dir holds GS_ACTIVATING_NAME, which activate writes before its first change and
 * removes only after every VF read back on/active.
 */
#define GS_ACTIVATING_NAME "activating"
int gs_check_vfs(const struct gs_host *h, const struct gs_config *cfg, const struct gs_activate_opts *o);
/*
 * The `check` command: gs_check_vfs, then read-only WARNING lines that never change the exit status: a selected GPU nvidia-smi (NVIDIA's
 * management library, which Proxmox uses to start VMs) cannot read, the generated type table against the one activation writes now
 * (gs_type_table_check()), the types NVIDIA's daemon published from it (gs_type_table_published()), and a note for each enabled Proxmox
 * pve-nvidia-sriov@ unit (gs_pve_sriov_print()). A FAIL line, which fails the check, names equal or fixed share on a GPU that shows
 * the host display (gs_sched_display_refusal(), D177). Only this command asks systemd; activate does not.
 */
int gs_check_command(const struct gs_host *h, const struct gs_config *cfg, const struct gs_activate_opts *o);

/*
 * One card's own options of install and setup: --vfs ADDRESS=N, --type ADDRESS=N, --vf-types ADDRESS=T1,T2,... and
 * --frame-rate-cap ADDRESS=... (0: not given). clear_type is --type ADDRESS=default: the card goes back to its default type
 * (gs_card_default_type()). clear_vf_types is --vf-types ADDRESS=none: the card goes back to one type for every VF.
 */
struct gs_card_opt {
	struct gs_addr pf;
	unsigned int vfs;
	unsigned int type;
	int clear_type;
	unsigned int vf_types[GS_VFS_MAX];
	unsigned int nvf_types;
	int clear_vf_types;
	struct gs_frl frl;         /* --frame-rate-cap ADDRESS=default|off: GS_FRL_UNSET when not given; GS_FRL_DEFAULT gives the card NVIDIA's default back */
	int sched_set;             /* --scheduler ADDRESS=POLICY: 1 sets the card's own policy (sched.policy), -1 is ADDRESS=default (the card follows the host's) */
	struct gs_sched sched;
};
struct gs_install_opts {
	const char *prefix;        /* absolute; default GS_DEFAULT_PREFIX */
	const char *destdir;       /* "" or NULL: live install */
	const char *source;        /* built tree; NULL: directory of the running binary */
	struct gs_addr devices[GS_CFG_MAX_BDFS];
	enum gs_display_mode display;
	int display_set;
	int host_cuda, host_cuda_set;
	enum gs_host_desktop host_desktop; int host_desktop_set; /* --host-desktop=on|off */
	/* companion_file: --linux-driver FILE, the Linux driver package setup unpacked from NVIDIA's download (install only) */
	const char *companion_file, *nvkms_source;
	int from_setup;            /* --from-setup: setup runs this install and prints the closing instructions itself */
	unsigned int ndevices;
	struct gs_overrides ov;
	unsigned int vfs;          /* --vfs N; 0: not given */
	unsigned int type;         /* --type N: the vGPU type of every selected GPU; 0: not given */
	int skip_driver;           /* --skip-driver: no NVIDIA module or plugin work */
	const char *driver_file;   /* --host-driver FILE: the vGPU host driver package setup unpacked from NVIDIA's download (install only) */
	int accept_nvidia_license; /* --accept-nvidia-license: run NVIDIA's installer from driver_file */
	int stop_display_manager;  /* --stop-display-manager: stop the display manager for NVIDIA's installer, start it again afterwards */
	int disable_d3cold;        /* --disable-d3cold: write d3cold=off (needs a laptop GPU selected) */
	int dry_run;               /* install --dry-run: run the checks before install on this host, change nothing */
	struct gs_card_opt card[GS_CFG_MAX_BDFS]; /* the per-card forms: one entry per card named */
	unsigned int ncard;
	int sched_set;               /* --scheduler best-effort|equal-share|fixed-share (sched.policy) */
	struct gs_sched sched;
	int guest_set, guest_off;    /* --guest-tools=on|off */
	const char *guest_iso;       /* --guest-tools-iso FILE: place this guest tools ISO instead of the package's (install only) */
	const char *bundle;          /* --vgpu-bundle PATH: NVIDIA's vGPU software for Linux KVM, the zip or its unpacked folder (include/gs_bundle.h) */
	const char *windows_driver;  /* NVIDIA's Windows guest driver (.exe) of the download, for the guest tools ISO; no option names it */
	int download_set, download;  /* --download=on|off: setup fetches NVIDIA's public files (setup only) */
};
/*
 * The options of setup and install (src/cliopts.c): one parser and one writer, so that what setup prints or passes to a step is
 * what the parser takes. GS_OPTS_DRY_RUN is the subset `install --dry-run` judges (selection, features, package inputs).
 */
enum gs_opts_for { GS_OPTS_SETUP, GS_OPTS_INSTALL, GS_OPTS_DRY_RUN };
/* A usage error: "geforce-sriov: " and the message on standard error, then the help hint; returns GS_EXIT_USAGE. */
int gs_bad(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* "--name=value" or "--name value" at argv[*i]; the value, "" when the value is missing, or NULL when argv[*i] is another option. */
const char *gs_opt_value(int argc, char **argv, int *i, const char *name);
/* --device ADDRESS into list (n entries): 0, or GS_EXIT_USAGE for a bad or repeated address. */
int gs_parse_device(const char *v, struct gs_addr *list, unsigned int *n);
/* An option cmd does not take: the usage error, which names where a VF count is set when that was the intent. */
int gs_unknown_opt(const char *a, const char *cmd);
/* setup's questions: AUTO asks when standard input is a terminal, OFF never (--no-prompt). */
enum gs_prompt { GS_PROMPT_AUTO, GS_PROMPT_OFF };
/* argv[from..argc) as the options of who into o (prompt: setup's --no-prompt, NULL for install): 0, or GS_EXIT_USAGE with the reason said. */
int gs_install_opts_parse(int argc, char **argv, int from, enum gs_opts_for who, struct gs_install_opts *o, enum gs_prompt *prompt);
#define GS_OPTS_ARGV_MAX (14 * GS_CFG_MAX_BDFS + 48)
struct gs_opts_argv {
	const char *v[GS_OPTS_ARGV_MAX + 1]; /* NULL-terminated */
	unsigned int n;
	char text[GS_CFG_MAX_BDFS * 7 * 160 + 256];
	size_t used;
};
/* o as the options of who, in the form gs_install_opts_parse() reads back. */
void gs_install_opts_argv(const struct gs_install_opts *o, enum gs_opts_for who, struct gs_opts_argv *a);
/* Shell quoting: appends " arg" to buf, quoted when it needs it (the commands setup and the refusals print). */
void gs_flag_add(char *buf, size_t len, const char *arg);
int gs_cmd_install(const struct gs_install_opts *opts);
/*
 * install from the installed copy with only selection options (--device, --disable-d3cold, --display=...):
 * checks each address, runs the driver step as rebuild does when the display need no longer
 * matches the installed build, then writes the config and the selection record. It copies no files; it writes the frame-rate cap
 * keeper's two units when the first card gets a cap of its own and removes them when the last one loses it (Proxmox hosts).
 * env is the host it acts on: tests pass a fixture; the real one is the live system.
 */
struct gs_select_env {
	const char *sys;       /* sysfs root */
	const char *destdir;   /* prefix of the config, the manifest and the state directory; "" for the live host */
	const struct gs_build_src *build; /* the installed build's record, as gs_build_identity takes it */
	const char *driver;    /* geforce-sriov-driver */
	const char *driver_log;
	const char *release;   /* the kernel the driver step builds for; NULL: the running one */
	int (*before_driver)(const char *release); /* run before the driver step; NULL: nothing */
};
int gs_install_select(const struct gs_install_opts *opts, const struct gs_select_env *env);
/*
 * Whether the installed copy takes o for install (see src/install.c): 1 when it does; else 0 and bad names the flags it does
 * not take (empty for a bare install). inert, when not NULL, names the options of the install's files, which it ignores.
 */
int gs_installed_copy_takes(const struct gs_install_opts *o, const struct gs_config *cfg, char *bad, size_t blen, char *inert, size_t ilen);
/* What the installed copy takes from a person, not from setup: the --device recovery form or --guest-tools-iso FILE. 1, or 0 with bad. */
int gs_installed_copy_person(const struct gs_install_opts *o, const struct gs_config *cfg, char *bad, size_t blen);
/*
 * The framed notice before setup's D3cold question for a laptop GPU: what D3cold does, what d3cold=off keeps
 * powered and what it costs, what the user must configure, and how to revert. In red when gs_color(f);
 * gs_d3cold_notice_color: in red when color, else plain.
 */
void gs_d3cold_notice(FILE *f);
void gs_d3cold_notice_color(FILE *f, int color);
/* Whether f takes color: a terminal, NO_COLOR unset or empty, and TERM not "dumb". */
int gs_color(FILE *f);
/*
 * The end of a live install: the early livepatch unit and the activation unit, how to enable them,
 * and the next step (the reboot the first install needs, then status).
 */
/* The closing lines of an install that a boot has to pick up. from_setup: setup gives the instructions itself. */
void gs_install_next(const struct gs_config *cfg, int from_setup, const char *sys);
int gs_cmd_uninstall(int unload, int stop_dm);
/*
 * _check (src/uninstall.c) refuses (GS_EXIT_REFUSED, said on standard error) while a running VM holds a VF. _closing is the
 * last text of uninstall for the host h: what stays loaded and what to do about it.
 */
int gs_uninstall_modules_check(const struct gs_host *h);
/* stop_dm: --stop-display-manager, which --unload needs to stop a display manager that holds a GPU (it is started again at the end or on a refusal). */
int gs_uninstall_unload_prepare(const struct gs_host *h, int stop_dm);
int gs_modules_unload(const struct gs_host *h, char *why, size_t len);
/* NVIDIA's open modules loaded (loaded) and unused: unloaded so that NVIDIA's installer can put the proprietary module in place. 1 when it unloaded them. */
int gs_unload_open_modules(const struct gs_host *h, enum gs_nv_module loaded);
void gs_uninstall_closing(const struct gs_host *h, int unload);
/*
 * setup: from the host's state, the next steps of a first install (install --dry-run, install, then activation
 * when it is safe) or of an installed host (install --dry-run, check, activate, check), each run as a child
 * process of this binary; ends with the guest drivers of each selected card. o carries the selection
 * and install's feature and package options; on an installed host --device must name exactly the
 * terminal or with --interactive it asks once per run: display-manager
 * consent, which it passes to activate as --stop-display-manager, and D3cold consent for a selected
 * laptop GPU (d3cold=off in the config or --disable-d3cold answers it). Without a question an
 * unconsented step refuses before any change (GS_EXIT_REFUSED). --disable-d3cold without a selected
 * laptop GPU is GS_EXIT_USAGE.
 */
int gs_cmd_setup(const struct gs_install_opts *o, enum gs_prompt prompt);
/*
 * setup with the host it reads (a fixture in tests): h->sys lists the cards, h->run runs each step.
 * in is the descriptor the answers come from, -1 to ask nothing; driver_present: NVIDIA's kernel tree
 * or vGPU userspace is on the host; config: the config file of an installed host, NULL for
 * gs_config_path() (the steps read GS_CONFIG_PATH, so another path set in the environment refuses);
 * build: the driver build sources (NULL: the live host's, skipped on a fixture host); modprobe_dir:
 * where nvidia's modprobe.d files are read (NULL: /etc/modprobe.d); self: the binary the steps run
 * (NULL: this one; a test names an installed copy); plan_only: with nobody to ask, show the plan and
 * the changes, change nothing and return GS_EXIT_REFUSED (no terminal and no --no-prompt).
 */
struct gs_setup_host {
	const struct gs_host *h;
	int in;
	int driver_present;
	const char *config;
	const struct gs_build_src *build;
	const char *modprobe_dir;
	const char *self;
	int plan_only;
};
/* in and plan_only of s from the prompt mode: with AUTO, answers come from standard input when tty (standard input and output are terminals), else only the plan is shown; OFF asks nothing. */
void gs_setup_prompt(struct gs_setup_host *s, enum gs_prompt prompt, int tty);
int gs_setup(const struct gs_setup_host *s, const struct gs_install_opts *o);
/* One manifest file: removed only while still the regular file with hash want (never through a
 * link). 1 removed; 0 kept or absent; -errno when the unlink failed. */
int gs_uninstall_file(const char *path, const char *want);
/*
 * uninstall's removal of what the manifest at path lists: the driver step's --restore first, then every
 * recorded file except those keep names (NULL-terminated, or NULL), the manifest and the emptied directories.
 * Files kept for any reason (changed since install, unreadable, or in keep) stay in the manifest, with
 * the directories still there, so a later install takes them over and a later uninstall removes them.
 * When --restore fails, the driver script, NVIDIA's backup and the record stay, the manifest keeps the
 * script, and the way back is printed. After a restore, the backups left in the manifest's directory
 * (other kernels) are named with the command that puts each back. GS_EXIT_OK or GS_EXIT_FAIL.
 */
int gs_uninstall_files(const char *path, const char *modprobe_dir, const char *const keep[]);

/* Prerequisites of a live install; install refuses, and `install --dry-run` names them, with GS_PREREQ_MSG. */
enum gs_dep { GS_DEP_HEADERS, GS_DEP_DKMS, GS_DEP_PCIUTILS, GS_DEP_TOOLCHAIN, GS_DEP_COUNT };
#define GS_PREREQ_MSG \
	"A live install needs kernel headers for the running release, dkms, pciutils, a C compiler and make; " \
	"install them with your distribution's package manager."
/* 1 when dep is present on the live host (headers: /lib/modules/<release>/build/Makefile). */
int gs_dep_present(enum gs_dep dep, const char *release);

/* The x.y.z version in a package file name ("NVIDIA-Linux-x86_64-580.159.01-vgpu-kvm.run"): 0 or -1. */
int gs_nvidia_package_version(const char *name, char *out, size_t len);
/*
 * The host driver version an input declares, read before anything runs or is written, and quietly: the header of the .run
 * package (driver_file), else the version definitions of the default tree (gs_nvidia_source_default()), never the file name.
 * 0 with the version in ver, any build of GS_HOST_MAJOR; GS_EXIT_REFUSED with the reason in why when
 * the input declares no single version (ver is then "") or one of another major (ver is that one).
 * gs_host_input_gate() is the same for an install, with the refusal printed once on standard error.
 */
int gs_host_input_version(const char *driver_file, char *ver, size_t len, char *why, size_t wlen);
int gs_host_input_gate(const struct gs_install_opts *o, char *ver, size_t len);
#define GS_NVIDIA_PKG_DIR GS_STATE_DIR "/nvidia"
/* Beside it, while install --driver-file runs: the copy of NVIDIA's package that is hashed and run. */
#define GS_PACKAGE_COPY_NAME ".package"
/*
 * What the driver step keeps after a successful run so that the same build can be made again for
 * another kernel: a copy of the Linux driver package and of the public source, and index, which names
 * them and NVIDIA's kernel tree (key=value lines). uninstall removes the directory.
 */
#define GS_INPUTS_NAME "inputs"
#define GS_INPUTS_DIR GS_STATE_DIR "/" GS_INPUTS_NAME
/* 1 when the index in dir names the kept input name ("companion", "nvkms"), else 0. */
int gs_kept_input(const char *dir, const char *name);
/*
 * rebuild: the driver step again, for kernel release (NULL: the running one), with the features
 * the config selects and the inputs an earlier install kept. It runs from the installed copy.
 */
int gs_cmd_rebuild(const char *release);
/* The closing text of `rebuild` for the kernel `release` while `running` is the running kernel (a kernel that is not running needs no reboot). */
void gs_rebuild_done_text(const char *release, const char *running, char *out, size_t len);
/*
 * NVIDIA's .run package file: extract it (`sh file --extract-only --target`) into base/<version, or
 * the first 16 hex digits of its SHA-256>/, reusing an earlier extraction of the same file.
 * When the root of h (live: "") already has that version's libnvidia-vgpu.so and its nvidia module is not NVIDIA's open one
 * (or no module is known), nothing is installed. Otherwise, with accept_license and nouveau not loaded, run NVIDIA's
 * installer (`sh file --silent --dkms --skip-module-load --kernel-module-type=proprietary --no-x-check`) after the license notice;
 * without it, refuse: the driver step needs the userspace and the proprietary module. Writes the extracted root to dir.
 * GS_EXIT_* with the reason printed; a refusal after this call extracted the package is GS_EXIT_FAIL, because something was
 * written. *changed: 1 once it extracted the package or started NVIDIA's installer, else 0.
 * NVIDIA's installer must not run beside a graphical session that uses an NVIDIA GPU (gs_desktop_session). One is refused up
 * front, before anything is written, unless stop_display is set and a display manager unit is active: that unit is then stopped
 * for the installer and started again afterwards. A session on another GPU is no reason to refuse or stop anything, so NVIDIA's
 * installer runs with --no-x-check: its own check refuses any X server. When the installer fails, the ERROR line of its log is
 * printed with the exit status.
 * preflight (NULL: none) is the command, NULL-terminated and without its input, that checks the extraction's patch sites; it runs
 * with `--source <extracted root>` appended just before NVIDIA's installer, and a non-zero exit stops the run with the installer not run.
 */
int gs_nvidia_package(const char *file, const char *base, const struct gs_host *h, int accept_license, int stop_display,
		      const char *const preflight[], char *dir, size_t len, int *changed);
/* A unit file for name in one of systemd's system unit directories (a link counts). */
int gs_unit_file_present(const char *name);
/*
 * The driver step: argv run with a fixed environment. 0, or its exit status (-1 when it cannot run)
 * with in why the reason its last "refused: " or "failed: " line gives ("" when it gave none). log
 * NULL: its output passes through. Otherwise its standard output and error go to log (truncated,
 * mode 0600), only its own "geforce-sriov-driver:" lines reach standard output, and a failure prints
 * the last 40 lines of log and its path. result (NULL: not wanted) says what a step that succeeded
 * changed, read from its line `install_result=unchanged|changed`; without that line,
 * or with another value, it is GS_DRIVER_CHANGED. No message text is parsed.
 */
enum gs_driver_result {
	GS_DRIVER_CHANGED,     /* a module or the plugin copy was built or replaced, or the step did not say */
	GS_DRIVER_UNCHANGED,   /* the build was already installed and nothing was written */
};
int gs_driver_step(const char *const argv[], const char *log, char *why, size_t len, enum gs_driver_result *result);
/*
 * One DKMS package of the project and the words the messages about it use: the livepatch module
 * (gs_dkms_livepatch). name is the DKMS name (the version is GS_VERSION), module the kernel module it
 * builds. what is the word before "module" in a sentence ("the <what> module <module>"). without_it is
 * the sentence for a kernel that does not have it, without_kernel the clause for "and <without_kernel>"
 * about a kernel that is named.
 */
struct gs_dkms_pkg {
	const char *name, *module, *what, *without_it, *without_kernel;
};
extern const struct gs_dkms_pkg gs_dkms_livepatch;
/*
 * install's DKMS step for pkg/GS_VERSION, each command run by run (gs_run; tests record them).
 * registered: DKMS holds this version already (a re-install). The new tree is then first built in a scratch
 * DKMS tree below the directory scratch (`dkms --dkmstree`), which leaves the registered module and its
 * installed copies alone; only when that succeeds is it removed (`dkms remove --all`) and added, built and
 * installed for the running kernel again. When that fails after the removal, the boot units are disabled.
 * Another version of GS_DKMS_NAME is not handled: install refuses while one is installed
 * (gs_other_install). 0, or GS_EXIT_FAIL with what was removed and the way back printed.
 */
int gs_dkms_step(const struct gs_dkms_pkg *pkg, int (*run)(const char *const argv[]), int registered, const char *scratch);
/* dkms remove pkg/GS_VERSION --all (run): 0, or GS_EXIT_FAIL with `dkms remove ... failed` printed. */
int gs_dkms_remove(const struct gs_dkms_pkg *pkg, int (*run)(const char *const argv[]));
/*
 * rebuild: the livepatch module of this version must be installed for the kernel NVIDIA's module is
 * built for. DKMS builds for a kernel only when that kernel's package is installed, so a kernel
 * that was on the host before geforce-sriov has none. managed: dkms is installed and holds this
 * version. Asks `dkms status` (capture) and, when the module is not installed for release, runs
 * `dkms install -k release` (run). GS_EXIT_OK, or GS_EXIT_FAIL when that install failed; named is
 * the kernel the user named, for the command the message repeats.
 */
/* ---- NVIDIA's libraries from the Linux driver package: host CUDA and host desktop (src/nvlibs.c) ---- */

/* How the commands that install them are run: NULL members on a staged install, fixtures in the tests. */
struct gs_nvlibs_io {
	int (*run)(const char *const argv[]);
	int (*capture)(const char *const argv[], char *out, size_t len);
};
/* The two sets; what a set is lives in nvlibs.c. */
struct gs_nvset;
extern const struct gs_nvset gs_nvset_cuda, gs_nvset_desktop;
/*
 * The library lists, one place each: make writes them into scripts/gs-driver-limits.sh for the driver step, which names a
 * library of the list that the Linux driver package lacks, and a set is complete only with each of them (gs_nvlibs_state()),
 * so an install from a package that names more than the installed set has stages the set again. Names without
 * ".so.<version>". What a set holds is what NVIDIA's installer installs for its modules (the driver step reads the
 * package's .manifest); these lists are only the anchors of its completeness.
 * GS_CUDA_LIBS: the host CUDA set. CUDA and its compilers, NVDEC and NVENC, OptiX (libnvoptix, libnvidia-rtcore, with
 * nvoptix.bin), the OpenCL driver (with nvidia.icd), Optical Flow, the sandbox utilities and the PKCS#11 wrappers.
 */
#define GS_CUDA_LIBS "libcuda libnvidia-ptxjitcompiler libnvidia-nvvm libnvidia-nvvm70 libnvidia-gpucomp libcudadebugger libnvcuvid libnvidia-encode libnvoptix libnvidia-rtcore libnvidia-opencl libnvidia-opticalflow libnvidia-sandboxutils libnvidia-pkcs11 libnvidia-pkcs11-openssl3"
/*
 * GS_DESKTOP_EXTRA_LIBS: the host desktop set's libraries that are taken when the package has them; the set is installed
 * without one that it lacks. The Vulkan present layer (with nvidia_layers.json), NvFBC, NGX, NVAPI, libnvidia-cfg, the
 * Vulkan SC driver (with nvidia_icd_vksc.json), the two libraries of nvidia-settings' interface, and VDPAU (libvdpau_nvidia,
 * in the vdpau/ folder of the library directory, as NVIDIA's installer puts it).
 */
#define GS_DESKTOP_EXTRA_LIBS "libnvidia-present libnvidia-fbc libnvidia-ngx libnvidia-api libnvidia-cfg libnvidia-vksc-core libnvidia-gtk3 libnvidia-wayland-client libvdpau_nvidia"
/*
 * Where a set comes from: the driver step's staging directory. accept: the version of the programs the installed nvidia.ko
 * accepts (its own, or the client_accept of the build); the desktop set is not installed from a stage of another version.
 * NULL or "": not known, not checked.
 */
struct gs_nvdest {
	const char *stage, *accept;
};
/*
 * Where the sets go: the directories NVIDIA's installer uses (src/nvlibs.c has the table); the fixtures point them into a
 * temporary tree. lib and lib32: the library directories in the order NVIDIA's installer tries them; the first that
 * `ldconfig -p` lists is used, else the first that exists. "" ends a list early.
 */
struct gs_nvgl_paths {
	char lib[3][GS_PATH_MAX], lib32[2][GS_PATH_MAX];
	char bin[GS_PATH_MAX], man[GS_PATH_MAX], xorg[GS_PATH_MAX], xconf[GS_PATH_MAX], egl_vendor[GS_PATH_MAX], egl_platform[GS_PATH_MAX];
	char vulkan_icd[GS_PATH_MAX], vulkan_layer[GS_PATH_MAX], vulkansc_icd[GS_PATH_MAX], opencl_icd[GS_PATH_MAX], share_nvidia[GS_PATH_MAX];
	char applications[GS_PATH_MAX], icons[GS_PATH_MAX];
	/* Where install sets aside a file of another package (dpkg-divert) and a file of no package. */
	char divert[GS_PATH_MAX], backup[GS_PATH_MAX];
	/* The log of the vGPU host package's own nvidia-installer: a file it lists is never written. */
	char nvidia_log[GS_PATH_MAX];
};
extern struct gs_nvgl_paths gs_nvgl;
/* want: 0 the set is off, GS_NVLIBS_ON it is asked for. */
#define GS_NVLIBS_ON 1
/*
 * Brings the set in line with want, on the install manifest at path manifest: installs it from the
 * staging directory when the driver step left one there, removes it when want is 0. 0, or a negative
 * errno when the manifest cannot be read or written.
 */
int gs_nvlibs_apply(const struct gs_nvset *set, const char *manifest, const struct gs_nvdest *d, int want,
		    const struct gs_nvlibs_io *io);
/*
 * What the manifest lists of a set: 1 complete, 0 nothing, -1 a file is missing or changed (bad).
 * dir and version are those of its first library (libcuda, libEGL_nvidia).
 */
int gs_nvlibs_state(const struct gs_nvset *set, const char *manifest, char *dir, size_t dlen, char *version, size_t vlen,
		    char *bad, size_t blen);
/* The 64-bit library directory the sets go to (gs_nvgl.lib, as NVIDIA's installer picks it) in out: 0, or -1 when none exists. */
int gs_nvlibs_libdir(int (*capture)(const char *const argv[], char *out, size_t len), char *out, size_t len);
/* Which library the loader takes, from `ldconfig -p`: 1 the one in dir, 0 another (found), -1 not known. */
int gs_nvlibs_loader(const struct gs_nvset *set, int (*capture)(const char *const argv[], char *out, size_t len), const char *dir,
		     char *found, size_t len);
/* 1 when the log of nvidia-installer (/var/lib/nvidia/log) lists path as a file or link it installed (src/nvpackage.c). */
int gs_nvidia_installer_lists(const char *log, const char *path);
/*
 * The sentence status and the host checks print after "host CUDA libraries: " or "host desktop libraries: ". 1 in
 * place, -1 not (a warning), 2 installed although the feature is off, 0 nothing to say. capture NULL:
 * the loader is not asked.
 */
int gs_nvlibs_line(const struct gs_nvset *set, const char *manifest, int want,
		   int (*capture)(const char *const argv[], char *out, size_t len), char *line, size_t len);
/* "on" or "off". */
const char *gs_host_desktop_name(enum gs_host_desktop m);
/*
 * The display server of the host, from the processes below proc (an X server or a Wayland compositor on the list of display
 * servers in src/nvlibs.c), and whether its memory map holds NVIDIA's graphics libraries: 1 it draws with NVIDIA's driver, 0 it
 * does not, -1 no display server runs on an NVIDIA GPU, -2 one is running and its memory map cannot be read (another user's: only
 * root can tell). A server whose open nodes below sys show it drawing on another GPU only (an iGPU, a BMC) is not counted.
 */
int gs_desktop_servers(const char *sys, const char *proc, char *line, size_t len);
/*
 * 1 when a graphical session that uses an NVIDIA GPU runs below proc, else 0: a process that holds a DRM card node (/dev/dri/card*)
 * or a framebuffer (/dev/fb*) of an NVIDIA GPU (gs_node_nvidia against sys), or a display server on the list that holds an NVIDIA
 * device node (/dev/nvidia*: NVIDIA's X driver without KMS). logind and seatd only pass card nodes on, and plymouth is the boot
 * splash: none of them is a session. A session on another GPU, NVIDIA's daemons, CUDA programs and VMs are not sessions here.
 * With pf set, only a session on that GPU counts: a card or framebuffer node whose device is pf, or an /dev/nvidiaN node whose
 * minor is pf's Device Minor (proc/driver/nvidia/gpus/<pf>/information). who gets "process PID (COMMAND)", a display server on
 * the list first.
 */
int gs_desktop_session(const char *sys, const char *proc, const struct gs_addr *pf, char *who, size_t len);
/*
 * The host desktop verdict of the host checks from gs_desktop_servers' answer sv for server, and whether the running nvidia module
 * is stale (loaded: the sentence that says so). Returns 0 nothing to say, 1 INFO, 2 WARN, 3 FAIL, with line set.
 */
int gs_desktop_draw_line(int sv, const char *server, int stale, const char *loaded, char *line, size_t len);

int gs_dkms_ensure(const struct gs_dkms_pkg *pkg, int (*run)(const char *const argv[]),
		   int (*capture)(const char *const argv[], char *out, size_t len), int managed, const char *release,
		   const char *named);
/*
 * install: the DKMS step takes this version out of DKMS for every kernel (`dkms remove --all`) before
 * it adds it again, and then builds for the running kernel alone. Every other installed kernel that
 * NVIDIA's module is built for (a record in state_dir/driver-builds) gets the module of pkg back
 * here; one that DKMS cannot build for is a warning that names `rebuild --kernel`, never a failure.
 */
void gs_dkms_other_kernels(const struct gs_dkms_pkg *pkg, int (*run)(const char *const argv[]), const char *root,
			   const char *state_dir);
/* Is the module installed for release, under root ("" on a live host)? */
int gs_module_present_for(const char *module, const char *root, const char *release);
/*
 * The installed kernels that NVIDIA's module was built for (a record in state_dir/driver-builds)
 * and that have no module of that name: their names, comma-separated, in list; the count is returned.
 */
unsigned int gs_kernels_without_module(const char *module, const char *root, const char *state_dir, char *list, size_t len);

/* ---- readers shared by the commands (src/hostinfo.c) ------------------------ */

/* What may fix an unassigned BAR; activation never resizes the bridge windows above the card. */
#define BAR_REMEDY "try enabling Above 4G decoding in the firmware, or boot with pci=realloc"

/*
 * The root port above a card, read-only (no write, no removal). A PCI remove and rescan of a root port removes every device below
 * it, so geforce-sriov never does it and prints no command for it: the guard only detects what
 * sits below the port, so the refusal that names an unassigned VF BAR can say it. The verdict is GS_RP_ALONE only when the card sits directly under a root port (a PCI bridge whose parent is the
 * host bridge), the port is unbound or bound to pcieport, and every function below the port is the card's own: its PF and the other
 * non-VF functions of its slot (the HDMI audio function), each unbound or bound to nvidia (the audio function also snd_hda_intel).
 * Anything else is a refusal with the first device that causes it; an unreadable topology is GS_RP_UNKNOWN.
 */
enum gs_rp_verdict {
	GS_RP_ALONE,        /* only the card's own functions below the root port */
	GS_RP_UNKNOWN,      /* the topology cannot be read */
	GS_RP_NO_PORT,      /* the card is not below a bridge at all (a root-bus device) */
	GS_RP_NESTED,       /* a bridge or switch port sits between the card and the root port */
	GS_RP_NOT_BRIDGE,   /* the device above is not a PCI bridge */
	GS_RP_PORT_DRIVER,  /* the root port is bound to a driver other than pcieport */
	GS_RP_VFS,          /* a VF of the card exists */
	GS_RP_OTHER,        /* another device sits below the root port */
	GS_RP_DRIVER        /* a function of the card is bound to a driver the removal does not expect */
};
struct gs_rp_guard {
	enum gs_rp_verdict verdict;
	struct gs_addr port;   /* the root port; valid unless GS_RP_UNKNOWN or GS_RP_NO_PORT */
	struct gs_fn cause;    /* GS_RP_OTHER, GS_RP_VFS, GS_RP_DRIVER, GS_RP_PORT_DRIVER: the function that causes it */
	unsigned int nown;     /* the card's own functions below the port, the PF included */
	struct gs_addr own[4]; /* the first of them */
};
/* 1 when the verdict is GS_RP_ALONE. Reads sysroot only. */
int gs_root_port_guard(const char *sysroot, const struct gs_card *card, struct gs_rp_guard *g);
/*
 * The sentence that goes with an unassigned VF BAR: the card's remedies in the order of cost (Above 4G decoding or pci=realloc, BAR_REMEDY),
 * what was found below the root port (the card alone, or the first device that is not the card's), and the pointer to
 * `geforce-sriov report`. Never a command. Returns the length written (at most len - 1).
 */
size_t gs_root_port_text(const struct gs_rp_guard *g, char *buf, size_t len);

/*
 * The fix line of a VF that another driver holds: the driver, that only a power cycle gives the VF back, and the command that attaches a
 * VF (`vm attach`). Writes nothing and returns 0 for a VF on nvidia and for a VF with no driver (no cause is guessed there); otherwise the
 * length written (at most len - 1).
 */
size_t gs_vf_driver_fix(const char *vf, const char *driver, char *buf, size_t len);

/* What to do after an activation that left the guard set. */
extern const char *const gs_recovery_msg;
/*
 * An activation lock (GS_ATTEMPT_NAME in h->state_dir) whose recorded boot_id differs from this boot's /proc/sys/kernel/random/boot_id is
 * removed, with one line on stdout. A lock of this boot, a lock with no readable boot_id and a host whose boot_id cannot be read stay.
 * install calls it, and so does `activate --boot`; a lock of the current boot keeps refusing. 1 when it removed one.
 */
int gs_guard_clear_stale(const struct gs_host *h);

struct gs_module_state {
	int loaded;
	char ari[8], msix[8], vfs[8], bdfs[GS_BDF_LIST_STR_SIZE];
	char bw_vfs[8], bw_bdfs[GS_BDF_LIST_STR_SIZE]; /* blackwell_vfs and blackwell_bdfs; empty when the module has no such parameter */
	char pf_vfs[GS_PF_VFS_STR_SIZE];               /* pf_vfs, the count of each PF whose count differs; empty when none is named or the module has no such parameter */
	int lp_present;
	unsigned int lp_enabled, lp_transition;
	int lp_ok;
};

/* One selected PF, the vGPU type to set on its VFs, and the last inspection. */
struct gs_vgpu_card {
	struct gs_addr pf;
	struct gs_addr vf[GS_VFS_MAX];
	unsigned int nvf;
	int enable;        /* no VFs yet: activate enables them first */
	unsigned int generation;
	unsigned int type; /* the type of VF 0: --type, or gs_card_type() */
	unsigned int vfs;  /* the VF count this card is to get; set by the activation's preflight */
	unsigned int vf_type[GS_VFS_MAX]; /* the type of each VF (gs_card_type(); --type for every VF) */
	int mixed;         /* the VFs take different sizes (vf_types.<address> on a card whose row offers it) */
	int mode_kept;     /* outside the boot activation, mixed-size mode cannot switch: the card stays in equal-size mode and vf_types waits for the next boot
			    * (every VF gets the card's type) */
	unsigned int cap;  /* the most VFs the chosen types let this card use (gs_card_vfs_cap() of GS_VFS_MAX); GS_VFS_MAX: no cap */
	char cap_why[160]; /* the clause that names the cap, "" without one */
	char fit_unread[256]; /* gs_card_unread_line(): the card's memory is not known, so no type size is checked; "" when it is */
};

/*
 * The types and the cap of card c into k (c inspected, its type table read or loaded): vf_type[], type, mixed, cap, from the
 * config's keys (gs_card_type()). The VFs k can use are gs_vgpu_card_usable().
 */
void gs_vgpu_card_types(const struct gs_config *cfg, const struct gs_card *c, struct gs_vgpu_card *k);
/* min(nvf, k->cap): the VFs that get a type; the others stay as they are. */
unsigned int gs_vgpu_card_usable(const struct gs_vgpu_card *k, unsigned int nvf);
/* The card's mixed-size mode as `nvidia-smi -q` names it ("vGPU Heterogeneous Mode"): 1 enabled, 0 not, -1 unknown. */
int gs_card_mixed_mode(const struct gs_host *h, const struct gs_addr *pf);
/* The same for the n selected cards with their type table: live 1 reads it through nvidia-smi (activate), 0 loads the record (check). 0, or GS_EXIT_REFUSED with why (vf_types the card refuses). */
int gs_vgpu_cards_plan(const struct gs_host *h, const struct gs_config *cfg, const struct gs_activate_opts *o,
		       struct gs_vgpu_card *cards, unsigned int n, int live, char *why, size_t len);

int gs_addr_listed(const struct gs_addr *list, unsigned int n, const char *s);
int gs_cmdline_noari(const char *procroot);
int gs_cmdline_skip(const char *procroot);
void gs_nvidia_version(const char *procroot, char *out, size_t len);
int gs_note_build_id(const unsigned char *buf, size_t size, char *out, size_t len);
int gs_loaded_line(const char *sysroot, const struct gs_build *b, char *line, size_t len);
int gs_build_identity(const struct gs_build_src *src, int live, struct gs_build *b);
void gs_read_module_state(const char *sysroot, struct gs_module_state *m);
unsigned int gs_module_vfs(const struct gs_module_state *m);
/* The Blackwell VF count the loaded module raises to (its blackwell_vfs); 0 when it raises none or has no such parameter. */
unsigned int gs_module_bw_vfs(const struct gs_module_state *m);
/*
 * What differs between the loaded livepatch module and the plan, as bits: the VF counts (vfs, blackwell_vfs, pf_vfs), ari or msix,
 * a listed GPU the module lacks, a GPU the module lists that the plan lacks. The same lists in another order are no difference: 0.
 */
#define GS_LPD_COUNT  1u
#define GS_LPD_MODE   2u
#define GS_LPD_JOINS  4u
#define GS_LPD_LEAVES 8u
unsigned int gs_lp_differences(const struct gs_module_state *m, const char *ari, const char *msix, const struct gs_livepatch_plan *p);
int gs_read_dev_attr(const char *sys, const char *bdf, const char *name, char *buf, size_t len);
void gs_dev_driver(const char *sys, const char *bdf, char *out, size_t len);
int gs_vf_list(const char *sys, const struct gs_addr *pf, unsigned int numvfs, struct gs_addr *out, char *why,
	       size_t len);
/*
 * The first VF of pf (its virtfnN links) whose nvidia/current_vgpu_type is neither 0 nor except (0 counts every typed VF): its
 * index, with its type as read in had; -1 when no VF is.
 */
int gs_vf_typed(const char *sys, const struct gs_addr *pf, unsigned int except, char *had, size_t len);
/* The selected cards of cfg (all, or those o names). */
int gs_select_cards(const char *sys, const struct gs_config *cfg, const struct gs_activate_opts *o, struct gs_vgpu_card *out,
		    unsigned int *n);

/*
 * The selection record: what install saw at each selected address, so that a card that is not the one
 * that was selected is told from it before anything is written to it. One line per card in
 * GS_STATE_DIR/selection: "address vendor:device subsystem_vendor:subsystem_device". Only install
 * writes it. An address without a line (a config edited by hand after install) is judged as before; status says so once.
 */
#define GS_SELECTION_NAME "selection"
#define GS_SELECTION GS_STATE_DIR "/" GS_SELECTION_NAME
struct gs_ident {
	struct gs_addr pf;
	unsigned int vendor, device, subvendor, subdevice;
};
/* The record in state_dir: 0; -ENOENT when there is none; -EINVAL when it cannot be parsed. */
int gs_selection_read(const char *state_dir, struct gs_ident *out, unsigned int *n);
/* The record's text: its length, or -1 when buf is too small. */
int gs_selection_render(const struct gs_ident *ids, unsigned int n, char *buf, size_t len);
/*
 * The identities to record for the n addresses: refresh 1 reads each card now; refresh 0 keeps the line
 * old already has for an address and reads only the others. A card that is absent or not in the device
 * table gets no line. Returns how many lines are in out.
 */
unsigned int gs_selection_collect(const char *sys, const struct gs_addr *bdfs, unsigned int n,
				  const struct gs_ident *old, unsigned int nold, int refresh, struct gs_ident *out);
/*
 * Buffer sizes of the selection texts, all from GS_MAX_PFS so that a host with the most cards the
 * module takes is told its whole command: GS_SEL_ARGS_MAX holds the options of one selection
 * (" --device <BDF>" for every card, --disable-d3cold, room for one more option), GS_SEL_CMD_MAX the
 * command with them, GS_SEL_FORMS_MAX the two forms gs_display_forms prints (the options appear in each),
 * GS_SEL_LINE_MAX a status line that carries the command, GS_SEL_MSG_MAX the verdict (a block of lines for
 * every card that is not the one selected, then the command or the forms).
 */
#define GS_SEL_ARGS_MAX (GS_MAX_PFS * (sizeof(" --device ") - 1 + GS_BDF_STR_SIZE) + 64)
#define GS_SEL_CMD_MAX (GS_SEL_ARGS_MAX + 64)
#define GS_SEL_FORMS_MAX (2 * GS_SEL_ARGS_MAX + 512)
#define GS_SEL_LINE_MAX (GS_SEL_CMD_MAX + 512)
#define GS_SEL_MSG_MAX (GS_MAX_PFS * 640 + GS_SEL_FORMS_MAX + GS_SEL_CMD_MAX + 1024)
/* "sudo geforce-sriov install --device A --device B" plus --disable-d3cold, then extra. */
void gs_selection_command(const struct gs_addr *list, unsigned int n, int d3cold, const char *extra, char *out,
			  size_t len);
/*
 * Compare the card at each selected address (only those of o->devices when o names some) with its record.
 * 0 when every recorded card is the card there, or nothing is recorded; 1 with msg set (the lines after
 * "refused, nothing changed: ") when one is not, naming the command that selects the cards that are there.
 */
int gs_selection_verdict(const struct gs_host *h, const struct gs_config *cfg, const struct gs_activate_opts *o,
			 char *msg, size_t len);
/* gs_selection_verdict, printed as a refusal on standard error: 0 or GS_EXIT_REFUSED. */
int gs_selection_verify(const struct gs_host *h, const struct gs_config *cfg, const struct gs_activate_opts *o);
/* 1 with line set when some selected address has no recorded identity yet (status says it once). */
int gs_selection_unrecorded(const char *state_dir, const struct gs_config *cfg, char *line, size_t len);
/*
 * When the inputs for the display modules (the Linux driver package and public kernel source) were not
 * kept, the two forms of the command that give a selection a display build: 1 with text set (selection_args
 * are the --device options to repeat, or ""). 0 when they were kept, which makes the plain command enough.
 */
int gs_display_forms(const struct gs_host *h, const char *selection_args, char *text, size_t len);
/*
 * 1 when the installed build (src, as gs_build_identity reads it; sys is the sysfs root) records no display
 * modules and the selection cfg has a boot display card that needs them.
 */
int gs_display_lacking(const struct gs_build_src *src, const char *sys, const struct gs_config *cfg);
/*
 * 1 when the installed build (src, as gs_build_identity reads it) records an ada_slot, ada_placement or display_idx39 other than
 * the selection cfg on sys needs now (the boot display GPU moved, or a card's host use changed): why names the key, both values and
 * `sudo geforce-sriov rebuild`. 0 when they agree, the record does not hold the key, or no record for the running kernel is read.
 */
int gs_build_choices_stale(const struct gs_build_src *src, const char *sys, const struct gs_config *cfg, char *why, size_t len);
const char *gs_plugin_link(void);

/* ---- NVIDIA's kernel modules (src/modules.c) --------------------------------- */

int gs_udev_settle(const struct gs_host *h);
/* The boot step waits for udev's event queue this long (seconds, text and milliseconds) before nvidia loads. */
#define GS_UDEV_SETTLE_S "30"
#define GS_UDEV_SETTLE_MS 35000u
/* How long one modprobe or rmmod may take. */
#define GS_MODULE_DEADLINE_MS 60000u
#define GS_NVIDIA_DISPLAY_MODULES 2
#define GS_NVIDIA_CLIENT_MODULES 3
extern const char *const gs_nvidia_clients[GS_NVIDIA_CLIENT_MODULES];
/* One host process through the deadline callback, or the synchronous one when there is none. */
int gs_host_run(const struct gs_host *h, const char *const argv[], unsigned int ms);
int gs_module_loaded(const struct gs_host *h, const char *name);
/*
 * The device nodes of NVIDIA's loaded modules that do not exist under h->root: /dev/nvidiactl and one
 * /dev/nvidia<minor> per GPU that is not a VF (nvidia), /dev/nvidia-modeset (nvidia_modeset),
 * /dev/nvidia-uvm and /dev/nvidia-uvm-tools (nvidia_uvm), and the two MIG capability nodes under
 * /dev/nvidia-caps that NVIDIA's programs create. core and uvm are the nvidia-modprobe commands
 * that create them, "" when nothing of theirs is missing; argv holds the same commands for
 * gs_host_run, each ended by NULL.
 */
#define GS_DEV_NODES_MAX (GS_MAX_PFS + 8) /* nvidiactl, a node per GPU, modeset, two caps, two uvm */
#define GS_NVIDIA_CTL_MINOR 255u
struct gs_dev_nodes {
	char missing[GS_DEV_NODES_MAX][48];
	unsigned int nmissing;
	char core[512], uvm[64];
	char minors[GS_DEV_NODES_MAX][8], caps[2][GS_PATH_MAX];
	const char *core_argv[2 * GS_DEV_NODES_MAX + 8], *uvm_argv[5];
};
void gs_dev_nodes_scan(const struct gs_host *h, struct gs_dev_nodes *n);
/* The missing nodes as "/dev/a, /dev/b" in buf. */
void gs_dev_nodes_list(const struct gs_dev_nodes *n, char *buf, size_t len);
/*
 * 0 loaded; -1 not loaded; -ETIMEDOUT when the outcome is unknown: the command did not finish, or it
 * failed and the module is loaded all the same. why says which.
 */
int gs_module_load(const struct gs_host *h, int force, const char *name, const char *const *opts, unsigned int nopts,
		   char *why, size_t len);
/* daemons: stop nvidia-vgpu-mgr and nvidia-vgpud first (0 in a run ordered before them: a stop would cancel their start). */
int gs_gpu_quiesce(const struct gs_host *h, const struct gs_config *cfg, int stop_dm, int daemons, int clients, char *dm_unit, size_t dmlen,
		   char *why, size_t len);
int gs_gpu_quiesce_precheck(const struct gs_host *h, int stop_dm, char *why, size_t len);
/* 1 with why when unloading name (nvidia_vgpu_vfio, nvidia) is unsafe now because a VF exists. */
int gs_unload_blocked_by_vfs(const struct gs_host *h, const char *name, char *why, size_t len);
/* 1 when any NVIDIA PF has VFs enabled (named in which), 0 none, -1 unreadable. */
int gs_any_vfs(const struct gs_host *h, char *which, size_t len);
/* nvidia_vgpu_vfio and nvidia are refused while gs_any_vfs() says 1 (or -1): the kernel oopses removing them with VFs. */
int gs_module_unload(const struct gs_host *h, const char *name, char *why, size_t len);
/*
 * Whether a running VM holds an NVIDIA VF of this host (gs_vf_users, src/vm.c; src/vfuse.c): 1 with which, 0 none, -1 with why when
 * the VM files cannot be read. A vGPU type on a VF is not use, and neither is a VM that holds some other device. gs_vfs_disable:
 * sriov-manage -d on every card of cfg that has VFs, judged by the card's state alone: 0, or -1 with why.
 */
int gs_vm_holds_vf(const struct gs_host *h, char *which, size_t len);
int gs_vfs_disable(const struct gs_host *h, const struct gs_config *cfg, char *why, size_t len);
int gs_param_bool(const char *v);

/* Utilities shared by the command implementations. */
int gs_read_attr(const char *path, char *buf, size_t len);
int gs_read_hex(const char *path, unsigned int *out);
int gs_read_uint(const char *path, unsigned int *out);
/* Copy src into dst[len], truncating; dst is always terminated. */
void gs_copy(char *dst, size_t len, const char *src);
int gs_write_attr(const char *path, const char *value);
int gs_pathf(char *out, size_t len, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
int gs_exists(const char *path);
int gs_fsync_dir(const char *dir);
int gs_write_file_atomic(const char *path, const void *data, size_t len, mode_t mode);
int gs_mkdir_p(const char *path, mode_t mode);
int gs_read_whole(const char *path, char **data, size_t *len, size_t max);
/* fork + execv of argv[0] (absolute, or looked up in a fixed system PATH); no shell. */
int gs_run(const char *const argv[]);
/* Hold SIGINT, SIGTERM and SIGHUP until released: a pending one then takes its normal effect. Not nested. */
void gs_signals_hold(void);
void gs_signals_release(void);
/*
 * gs_run with its standard output in out (the first len - 1 bytes; the rest is read and dropped) and its
 * standard error discarded. A program still running GS_CAPTURE_TIMEOUT_MS after its start is killed
 * and never waited for beyond that, so a program stuck in the kernel cannot hold the caller. The exit
 * status; -ETIMEDOUT when it ran out of time (out is then empty); -1 when it cannot run.
 */
#define GS_CAPTURE_TIMEOUT_MS 5000u
int gs_run_capture(const char *const argv[], char *out, size_t len);
int gs_find_program(const char *name, char *out, size_t len);
void gs_sleep_ms(unsigned int ms);
/*
 * Tell systemd that the step about to run may take up to ms (plus GS_NOTIFY_MARGIN_MS): sends
 * EXTEND_TIMEOUT_USEC to $NOTIFY_SOCKET. Does nothing without the variable (every run outside the
 * activation unit) and never fails.
 */
#define GS_NOTIFY_MARGIN_MS 30000u
void gs_notify_extend(unsigned int ms);
/*
 * The limits of activation's own waits and writes (src/activate.c), kept here because the start
 * timeout install writes into geforce-sriov-activate.service is built from them.
 */
#define POLL_MS 50u
#define LIVEPATCH_WAIT_MS 10000u
#define VF_BIND_WAIT_MS 30000u
#define ENABLE_RETRY_MS 30000u
#define ENABLE_PAUSE_MS 300u
#define MGR_ACTIVE_WAIT_MS 30000u
#define VF_ACTIVE_WAIT_MS 5000u
#define VF_TYPES_WAIT_MS 15000u
#define REMOVE_WAIT_MS 5000u
#define RETURN_WAIT_MS 15000u
#define SRIOV_ATTR_WAIT_MS 5000u
#define FN_RETURN_WAIT_MS 5000u
#define BRIDGE_WAKE_MS 5000u
#define PF_WAKE_MS 5000u
#define DM_ACTIVE_WAIT_MS 10000u
#define SYSFS_DEADLINE_MS 10000u
#define RELEASE_WAIT_MS 5000u

/*
 * The start timeout install writes into geforce-sriov-activate.service (TimeoutStartSec): an upper
 * bound of activation with every wait, write and process at its own limit, so that activation ends
 * through its own limits before systemd ends it, even on a systemd that ignores the extension above.
 * Normal activation takes seconds per card; the bound matters only in a real hang.
 * Scope: the polling loops end on CLOCK_MONOTONIC time, so the cost of one iteration does not extend
 * them beyond one final iteration (sysfs reads; `systemctl is-active`, which has a GS_CAPTURE_TIMEOUT_MS
 * deadline). The sum counts that final `is-active` once.
 *
 * Per card (every branch counted; the functions are in src/activate.c):
 *   sysfs writes of SYSFS_DEADLINE_MS, GS_ACT_CARD_WRITES: bridge_hold 1, wake_card 2, unwake 3,
 *     handoff_fb 1, screen_note 1, remove_lock 2, audio unbind and rebind 2 x (GS_SLOT_FNS - 1), remove of every
 *     function of the slot GS_SLOT_FNS, of the PF 1, rescan 1, d3cold 1, the window step's
 *     PF power/control on 1 and the bridge's setting given back at the end of the run 1
 *   waits: BRIDGE_WAKE, PF_WAKE, RELEASE, REMOVE x (GS_SLOT_FNS + 1), RETURN, SRIOV_ATTR,
 *     FN_RETURN x GS_SLOT_FNS, VF_BIND, ENABLE_RETRY, the boot bind wait
 *   one sriov-manage run of GS_MODULE_DEADLINE_MS (the retry window ENABLE_RETRY_MS starts further runs only while it lasts, so the last
 *   one ends at most GS_MODULE_DEADLINE_MS after the window; the pause of ENABLE_PAUSE_MS between runs is inside it)
 * Per VF: three writes (type, the frame-rate cap of src/frl.c, power) and two more on a mixed-size card, the resets of a typed VF
 *   to type 0 (clear_vf_types(): before the mixed-size mode and after it; only Blackwell has mixed sizes); the VF_ACTIVE wait and
 *   two VF_TYPES waits.
 * Once per run: GS_ACT_MODULE_RUNS modprobe, rmmod, systemctl and nvidia-modprobe runs of
 *   GS_MODULE_DEADLINE_MS (device_nodes() runs up to 2 nvidia-modprobe commands and is called twice on a path: before
 *   the host CUDA load and at the end), the livepatch and display-manager waits, the manager wait with its last
 *   `is-active` call (GS_CAPTURE_TIMEOUT_MS), one nvidia-smi capture and the start or stop of the frame-rate cap
 *   keeper's watch (keeper_watch(): one `systemctl --no-block` of GS_CAPTURE_TIMEOUT_MS).
 * The vGPU types of a card (src/cardplan.c, src/activate.c finish_card): the type table read (`nvidia-smi vgpu -c -v`), the card's
 *   memory read (`nvidia-smi --query-gpu=memory.total`) and, for mixed sizes, the mode read before, the `-shm 1` set and the mode
 *   read after, five captures of GS_CAPTURE_TIMEOUT_MS per card (GS_ACTIVATE_TYPES_MS).
 * The unit's first step (`livepatch --load-driver`, GS_ACTIVATE_PRESTEP_MS) is counted too: two udev waits, the
 *   livepatch wait, two module loads (the livepatch and nvidia), and the release of unselected GPUs, which activation runs
 *   after its last load of nvidia: GS_UNSELECTED_BUDGET_MS plus the longest test of one card, GS_UNSELECTED_CARD_MS
 *   (nvidia-modprobe, one open, 5 writes).
 *   systemd arms the full start timeout for each
 *   command, so the term keeps the value an upper bound of the whole start however the commands are counted.
 * tests/test_lifecycle.c (test_start_timeout) fails when a limit or a call count here no longer
 * matches src/activate.c.
 */
#define GS_ACT_CARD_WRITES (1 + 2 + 3 + 1 + 1 + 2 + 2 * (GS_SLOT_FNS - 1) + GS_SLOT_FNS + 1 + 1 + 1 + 1 + 1)
#define GS_ACT_MODULE_RUNS 31
#define GS_ACTIVATE_TYPES_MS (5 * GS_CAPTURE_TIMEOUT_MS)
#define GS_ACTIVATE_CARD_MS \
	(GS_ACT_CARD_WRITES * SYSFS_DEADLINE_MS + BRIDGE_WAKE_MS + PF_WAKE_MS + RELEASE_WAIT_MS + \
	 REMOVE_WAIT_MS * (GS_SLOT_FNS + 1) + RETURN_WAIT_MS + SRIOV_ATTR_WAIT_MS + FN_RETURN_WAIT_MS * GS_SLOT_FNS + \
	 VF_BIND_WAIT_MS + ENABLE_RETRY_MS + GS_BOOT_BIND_WAIT_MS + GS_MODULE_DEADLINE_MS + GS_ACTIVATE_TYPES_MS)
/* A VF's writes and waits, with the two type resets of clear_vf_types() (Blackwell offers mixed sizes). */
#define GS_ACTIVATE_VF_MS (6 * SYSFS_DEADLINE_MS + VF_ACTIVE_WAIT_MS + 2 * VF_TYPES_WAIT_MS)
#define GS_ACTIVATE_PRESTEP_MS \
	(2 * GS_UDEV_SETTLE_MS + LIVEPATCH_WAIT_MS + 2 * GS_MODULE_DEADLINE_MS + GS_UNSELECTED_BUDGET_MS + GS_UNSELECTED_CARD_MS)
#define GS_ACTIVATE_BASE_MS \
	(GS_ACT_MODULE_RUNS * GS_MODULE_DEADLINE_MS + LIVEPATCH_WAIT_MS + DM_ACTIVE_WAIT_MS + MGR_ACTIVE_WAIT_MS + \
	 GS_CAPTURE_TIMEOUT_MS + GS_CAPTURE_TIMEOUT_MS + GS_CAPTURE_TIMEOUT_MS + GS_ACTIVATE_PRESTEP_MS + 2 * GS_HOLDER_WAIT_MS)
/* 10 % margin on the sum, and the floor of the previous releases' order of magnitude. */
#define GS_ACTIVATE_START_MIN_S 900u
/* The unit's start timeout in seconds for ncards cards with nvfs VFs each. */
unsigned int gs_activate_start_timeout_s(unsigned int ncards, unsigned int nvfs);
int gs_boot_id(char *buf, size_t len);
int gs_validate_abs_path(const char *p);
int gs_lock(void);

/* SHA-256 of a file as 64 lowercase hex characters. Strict: path must be a regular file, never a
 * symbolic link (-ELOOP); the install manifest's take-over and removal checks rely on that. */
int gs_sha256_file(const char *path, char hex[65]);
/* The same, after resolving path once with realpath() into real (the vGPU plugin is a link). */
int gs_sha256_file_resolved(const char *path, char hex[65], char real[GS_PATH_MAX]);
void gs_sha256_buf(const void *data, size_t len, char hex[65]);
/* The same, fed in pieces: init, update for each piece, final. */
struct gs_sha256 {
	uint32_t h[8];
	uint64_t len;
	unsigned char buf[64];
	size_t fill;
};
void gs_sha256_init(struct gs_sha256 *s);
void gs_sha256_update(struct gs_sha256 *s, const void *data, size_t len);
void gs_sha256_final(struct gs_sha256 *s, char hex[65]);

/* Activation planning and daemon admission. Unknown inspection never means no clients. */
struct gs_display_plan {
	int inspection_unknown;
	int manager_active;
	char manager_unit[256];
	char reason[1024];
};
int gs_display_plan_build(const struct gs_host *, const struct gs_config *, struct gs_display_plan *);
/*
 * The holder scan of the plan above: fn(ctx, proc, pid, node) for every open /dev/nvidia*, /dev/dri/<node> or /dev/fb* node of a
 * process below proc other than this one. A process whose fds cannot be read is skipped. 0, or -1 (errno set) when proc cannot be listed.
 */
int gs_node_holders(const char *proc, void (*fn)(void *ctx, const char *proc, const char *pid, const char *node), void *ctx);
/* The same for the one process pid below proc: 0, or -1 when its fds cannot be listed. */
int gs_pid_nodes(const char *proc, const char *pid, void (*fn)(void *ctx, const char *proc, const char *pid, const char *node), void *ctx);
/* The PCI address a class device below sys (drm card0, graphics fb0) belongs to, through its device link: 0, or -1 when it is no PCI function. */
int gs_class_device_bdf(const char *sys, const char *cls, const char *name, struct gs_addr *out);
/*
 * 1 when node, a DRM card node (/dev/dri/cardN) or a framebuffer (/dev/fbN), belongs to an NVIDIA GPU below sys: its device is
 * bound to nvidia or has NVIDIA's vendor ID. 0 for every other node, a node of another GPU and one whose device cannot be resolved.
 */
int gs_node_nvidia(const char *sys, const char *node);
/*
 * The display manager unit of the host (display-manager.service's link target) and whether it is active, as the plan above reads it.
 * -1 with the reason in why when the link cannot be read: then the answer is unknown.
 */
int gs_display_manager(const struct gs_host *h, char *unit, size_t len, int *active, char *why, size_t wlen);
int gs_daemon_ready(const struct gs_host *, const struct gs_config *, const struct gs_activate_opts *);
int gs_resource_fit_assess(const struct gs_host *, const struct gs_card *, unsigned int, struct gs_resource_fit *);
/*
 * 1 when the window above a Blackwell card is too small now and activation's window step grows it: the card sits below a bridge whose own
 * room cannot be read (a root port), the bridge has a rescan file and nothing else sits on the card's bus. Measured on hardware: with
 * the port awake, one rescan of the card's emptied bus puts the card back and grows the port's prefetchable window. Whether it grows
 * enough is judged after the rescan; nothing here removes a root port.
 */
int gs_window_rescan_grows(const struct gs_card *, const struct gs_resource_fit *);

/* The boot step: load the livepatch; with --load-driver (the activate unit's first step) wait for udev and
 * load nvidia; removal, rescan and deferral belong to activate. */
struct gs_livepatch_opts {
	int load_driver;            /* --load-driver: after the livepatch is verified, modprobe nvidia */
	const char *config_path;    /* --config PATH; NULL: the default rules (see gs_config_load) */
	const char *sysroot;        /* fixture sysfs root; NULL: the live host's */
	const struct gs_host *host; /* fixture host; NULL: gs_host_live */
};
int gs_cmd_livepatch(const struct gs_livepatch_opts *o);

/* ---- setup, install and the boot units ----------------- */
/* The supported VM autostart units, NULL-terminated. Unrelated hypervisors are never touched. */
extern const char *const gs_vm_autostart_units[];
/*
 * The stamp install writes (one line: GS_VERSION) and a successful uninstall removes. A host is changed only
 * by the version that installed it: any other version is uninstalled first, then the machine is rebooted.
 */
#define GS_FORMAT_NAME "format"
#define GS_FORMAT_PATH GS_STATE_DIR "/" GS_FORMAT_NAME
/*
 * 1 when a geforce-sriov of another version than this one is installed below root ("" on a live host), with the
 * signs found in why; 0 when there is none, and when the stamp names this version (install runs over it again). A sign is
 * something the uninstall of any version removes: a build record, the installed program at bindir, the DKMS registration of the
 * livepatch module, an enabled boot unit. Never a file an uninstall keeps on purpose (the config, manifest entries of kept
 * files, the activation lock), and never NVIDIA's driver alone. A build record is a sign only while the module it names is
 * installed with its recorded digest (a restore would still have something to do). fix: what clears the signs when the
 * installed program is gone ("" when it is there: its uninstall does that): the commands. Reads only; never writes.
 */
int gs_other_install(const char *root, const char *bindir, char *why, size_t len, char *fix, size_t fixlen);
/* The refusal install and setup print for it, to stderr. */
void gs_other_install_refusal(const char *why, const char *fix);
/*
 * Only this version may install over itself (there is no in-place upgrade): 1 when the package in src is another build than the one installed below root (""
 * on a live host) under prefix, with in what the first installed file whose recorded SHA-256 differs from the package's
 * copy (or that the install did not record). 0 when they match, and when no install recorded its program. Reads only.
 */
int gs_package_differs(const char *root, const char *src, const char *prefix, char *what, size_t len);
/* uninstall: removes the stamp in state_dir (and the directory, when empty) only when rc is GS_EXIT_OK. */
void gs_format_release(const char *state_dir, int rc);
/* uninstall: rmdir of the config and state directories, each only when empty (named directories, never recursive). */
void gs_uninstall_empty_dirs(const char *config_dir, const char *state_dir);
/* The x.y.z version the selected input names, if its name states one: 0, or -1 when it states none. */
int gs_install_version_named(const struct gs_install_opts *o, char *out, size_t len);
/*
 * 1 when the build needs the display modules, with in why the line that says why: display is not off and a selected card is the
 * boot display GPU (gs_display_console()). sys NULL (a staged tree) reads no card. 0 otherwise. why takes 256 bytes.
 */
int gs_display_effective(const char *sys, const struct gs_config *cfg, char *why, size_t len);

#endif
