/* SPDX-License-Identifier: MIT */
/*
 * The VMs of the host and what they hold of ours (VM-UX-0.5.0.md 4.6): one normalized record per VM, one reader per VM
 * manager (Proxmox, libvirt, plain QEMU processes), and the questions every command asks of that record.
 *
 * Readers only read files below a root ("" is the live host), so a test points them at a fixture tree. Nothing here runs a
 * program except the writers (src/vmcmd.c), which go through the host's run callbacks.
 */
#ifndef GS_VM_H
#define GS_VM_H

#include "gs_lifecycle.h"

/* How a VM holds a device (VM-UX 4.3). Only the forms of a PCI device of ours matter to the lint. */
enum gs_vm_form {
	GS_VF_MDEV,              /* Proxmox hostpci with a PCI address and mdev=nvidia-N: what `vm attach` writes; Proxmox sets the type at each start */
	GS_VF_MAPPING,           /* Proxmox hostpci naming a resource mapping (mdev= or not) */
	GS_VF_PLAIN,             /* Proxmox hostpci with an address and no mdev=: Proxmox binds the VF to vfio-pci */
	GS_VF_KEEP,              /* Proxmox hostpci with driver=keep and no mdev=: the VF stays on nvidia, but nothing sets its type */
	GS_VF_ARGS,              /* Proxmox `args: -device vfio-pci,host=...` written by hand: Proxmox sets no type for it; `vm attach` and `vm detach` refuse to edit it */
	GS_VF_HOSTDEV_UNMANAGED, /* libvirt <hostdev managed='no'> */
	GS_VF_HOSTDEV_MANAGED,   /* libvirt <hostdev managed='yes'>: libvirt binds the VF to vfio-pci */
	GS_VF_QEMU               /* a QEMU process that no manager claims */
};

#define GS_VM_AT_MAX 24u /* hostpci0 to hostpci15 and the vfio-pci devices of args */
#define GS_PVE_HOSTPCI_MAX 16u /* Proxmox's hostpci0 to hostpci15 */
#define GS_VM_NAME_MAX 64u
/* The longest mapping id a VM config can name: a name is never cut short, or it would not match its mapping. */
#define GS_MAP_NAME_MAX 128u

/* What a VM has of one device. */
struct gs_vm_attach {
	enum gs_vm_form form;
	char slot[16];                  /* Proxmox "hostpci0"; libvirt and QEMU: "" */
	char vf[GS_BDF_STR_SIZE];       /* the device address, "" for a mapping */
	char mapping[GS_MAP_NAME_MAX];  /* the mapping name, "" otherwise */
	unsigned int type;              /* the N of mdev=nvidia-N; 0: none */
	char held[GS_BDF_STR_SIZE];     /* a mapping of a running VM: the VF its QEMU process holds now (from the process command line), "" when unknown or stopped */
	int pcie, root_port, driver_keep;
};

struct gs_vm {
	char manager[12];               /* "proxmox", "libvirt", "qemu" */
	char ref[GS_VM_NAME_MAX];       /* Proxmox VMID, libvirt domain name, QEMU "pid N" */
	char name[GS_VM_NAME_MAX];
	int running;                    /* the QEMU process is alive */
	int q35, ovmf, win, agent;       /* machine type q35, OVMF firmware, a Windows guest, the guest agent is enabled for the VM */
	int clock_local;                 /* libvirt: the guest clock is local time (<clock offset='localtime'>), as a Windows guest reads it */
	int is_template, pending;        /* Proxmox: `template: 1`; a [PENDING] section of changes not applied yet */
	char owner[24];                  /* a platform that owns the definition and regenerates it (OpenStack Nova, oVirt, ...): "" when none; attach and detach refuse such a VM */
	struct gs_vm_attach at[GS_VM_AT_MAX];
	unsigned int nat;
	unsigned int hostpci_used;       /* Proxmox: bit N is set when the VM has a hostpciN line, whatever device it names */
};

/* "dddd:bb:ss.f" from "bb:ss.f" or "dddd:bb:ss.f" in any case; 0, or -1 when it is no PCI address. */
int gs_vm_norm_bdf(const char *in, char out[GS_BDF_STR_SIZE]);

/* A Proxmox resource mapping (/etc/pve/mapping/pci.cfg). */
/* GS_MAP_NAME_MAX is above. */
struct gs_map_entry {
	char node[64], path[GS_BDF_STR_SIZE], id[10], subsystem[10];
	int iommugroup;                 /* -1: not given */
};
struct gs_mapping {
	char name[GS_MAP_NAME_MAX];
	int mdev;
	char description[256];
	struct gs_map_entry *map;       /* malloc'd */
	unsigned int nmap;
};
/* The mappings of root's pci.cfg, malloc'd (free with gs_mappings_free). 0 with *n 0 when there is no file; -1 with the path in why when it cannot be read. */
int gs_mappings_read(const char *root, struct gs_mapping **out, unsigned int *n, char *why, size_t len);
void gs_mappings_free(struct gs_mapping *m, unsigned int n);

/*
 * Every VM of every manager that names a PCI device, malloc'd in *out (free it). root: "" for the host, else a fixture tree.
 * Proxmox VMs are the .conf files of <root>/etc/pve/qemu-server. unreadable gets the first path that could not be read
 * ("" when none).
 */
int gs_vm_list(const char *root, struct gs_vm **out, unsigned int *n, char *unreadable, size_t ulen);
/*
 * One Proxmox VM, read from <root>/etc/pve/qemu-server/<vmid>.conf as gs_vm_list reads it. 0, or -1 when the file cannot be read.
 */
int gs_vm_proxmox_read(const char *root, const char *vmid, struct gs_vm *vm);

/*
 * Who holds which device, one row each (MgmtView's per-card table, status, vm attach read it). The contract:
 *   - a device a VM names by address: one row, holds 1 (running says whether its QEMU process is alive);
 *   - a mapping of a RUNNING VM: one row, for the VF its process holds now (its command line), holds 1; the other VFs of the
 *     mapping are free, so they get no row;
 *   - a mapping of a STOPPED VM (or of a running one whose command line does not say): one row per VF of the mapping, holds 0:
 *     a candidate the VM may get at its next start, which holds nothing.
 * running is the QEMU process of the VM: its pid file names a process whose command line has "-id <vmid>". vf is the address of any
 * device the VM names; the caller matches it with its VFs. Returns the number of rows (at most max).
 */
struct gs_vf_user {
	char vf[GS_BDF_STR_SIZE];
	char vmid[32];       /* Proxmox VMID, libvirt domain name, QEMU "pid N" */
	int running;
	char mapping[GS_MAP_NAME_MAX]; /* the mapping this row comes from, "" when the VM names the VF itself */
	/* added after the first users: */
	enum gs_vm_form form;
	unsigned int type;   /* N of mdev=nvidia-N; 0: none */
	char manager[12];
	int holds;           /* 1: the VM holds the VF (running or by name), 0: a candidate of a mapping */
};
int gs_vf_users(const char *root, struct gs_vf_user *out, unsigned int max, char *unreadable, size_t ulen);
/*
 * The rows of gs_vf_users for libvirt domains and QEMU processes only: the VMs whose VF type nobody but the package sets (Proxmox
 * sets it from mdev= at each start). It never reads /etc/pve, so boot activation does not wait for pmxcfs.
 */
int gs_vf_users_libvirt_qemu(const char *root, struct gs_vf_user *out, unsigned int max, char *unreadable, size_t ulen);

/*
 * Whether a VF with the type 0 is normal for the VMs that name it (VM-UX 4.4). 0 (a fault) when a RUNNING VM holds it (Proxmox
 * clears the type only at stop), or a libvirt domain, a QEMU process or a mapping without mdev= names it. 2 when a stopped Proxmox
 * VM gives it in a way that sets no type (plain hostpci, driver=keep, raw args): the VM's line is at fault, which `vm check` reports,
 * and why gets "VM 210 names it in hostpci without mdev=, which gives it no vGPU type; run `sudo geforce-sriov vm attach 210`" (for
 * args: "remove that device from the VM's args: line, then run ..."). Otherwise 1
 * when at least one VM has mdev=nvidia-N, directly or through a mapping; why gets "Proxmox sets the type when VM 210 starts
 * (mdev=nvidia-1519) and clears it when the VM stops".
 */
int gs_vf_type_zero_normal(const char *root, const char *vf, char *why, size_t len);
/* 1 when a VM names vf (by address, or through a mapping that lists it), 0 when none does, -1 when a VM file or the mappings cannot be read. */
int gs_vf_named(const char *root, const char *vf);

/* ---- the Proxmox side of the package (src/pvemap.c) ---- */

/* In the state directory: the attachment signature each VM was last checked with (a record), and the copies of VM definitions the vm commands save before editing one (kept at uninstall). */
#define GS_VM_SEEN_NAME "vm-seen"
#define GS_VM_BACKUPS_NAME "vm-backups"
/*
 * Proxmox's pve-nvidia-sriov@ units that are enabled (QUEUE-3 item 5): the template, @ALL and the instance of each selected card, asked with
 * `systemctl is-enabled` through h->capture (state "enabled" or "enabled-runtime"), and any instance that has a link in a .wants directory
 * under h->root. With no h->capture only the links count. Names go to names (GS_PVE_SRIOV_NAME bytes each, at most max); returns how many.
 * Read only: the package never enables, disables or masks the unit.
 */
#define GS_PVE_SRIOV_NAME 64
unsigned int gs_pve_sriov_enabled(const struct gs_host *h, const struct gs_config *cfg, char names[][GS_PVE_SRIOV_NAME], unsigned int max);
/* One block for each enabled unit, after lead (printed once, only when a unit is enabled): label (e.g. "WARN "), the unit, why it matters and the command that turns it off. Returns how many. */
unsigned int gs_pve_sriov_print(const struct gs_host *h, const struct gs_config *cfg, const char *lead, const char *label, const char *indent);

/* ---- the VM commands (src/vmlint.c, src/vmcmd.c) ---- */

/* A selected card as the VM commands see it. */
struct gs_vm_card {
	struct gs_addr pf;
	const struct gs_device *entry;
	unsigned int type;                  /* the type of VF 0 (gs_card_type()) */
	int mixed;                          /* vf_types.<address> is in use: each VF has its own type */
	unsigned int vf_type[GS_VFS_MAX];   /* the type `vm attach` gives each VF: activation's plan (gs_vgpu_cards_plan()) */
	struct gs_addr vf[GS_VFS_MAX];
	unsigned int nvf;
	unsigned int usable;                /* the VFs that can get a type (gs_vgpu_card_usable()); the others stay without one */
	char cap_why[160];                  /* why usable is below nvf, "" otherwise */
	char fit_unread[256];               /* the card's memory is not known, so no type size is checked (gs_vgpu_card's fit_unread); "" when known */
	int keeper;                         /* gs_frl_keeper(): the card has a frame-rate cap of the config, so Proxmox VMs get their VF typed by the package */
};
/* The selected cards of cfg that are present, with their VFs; at most max. */
unsigned int gs_vm_cards(const struct gs_host *h, const struct gs_config *cfg, struct gs_vm_card *out, unsigned int max);
/* The vGPU type the driver reports on a VF now (nvidia/current_vgpu_type below sys); 0 when it reports none. */
unsigned int gs_vm_vf_type(const char *sys, const char *vf);
/* For a VF a VM names: 0 when the VM can use it, bound to nvidia and typed. 1: not bound to nvidia, 2: type 0 (the VM would start without a vGPU); why gets the reason. */
int gs_vm_vf_state(const char *sys, const char *vf, char *why, size_t len);
/*
 * The vGPU type of one VF for a VM (src/activate.c): the type when nvidia/current_vgpu_type reads 0 (or reads it already), then the
 * card's frame-rate cap, then power/control on. wait_ms: how long the type may take to be offered. 0, or a GS_EXIT_* code after the
 * message that names the failed write.
 */
int gs_vf_bring_up(const struct gs_host *h, const struct gs_config *cfg, const struct gs_addr *pf, const struct gs_addr *vf, unsigned int type,
		   unsigned int wait_ms);
/* vGPU type 0 on one VF that reads had (the memory goes back to the card). 0, or a GS_EXIT_* code after the message. */
int gs_vf_type_zero(const struct gs_host *h, const struct gs_addr *pf, const struct gs_addr *vf, const char *had);

enum gs_vm_level { GS_VL_OK, GS_VL_NOTE, GS_VL_WARN, GS_VL_ERROR };
struct gs_vm_finding {
	enum gs_vm_level level;
	char text[640];
};
#define GS_VM_FINDINGS 24u
/*
 * The host-side lint of one VM (VM-UX 4.3), one function over the normalized record whatever the manager: every attachment of a VF of
 * a selected card (or of a mapping that lists one), against the other VMs (all, nall), the cards, the mappings and the VFs' state below
 * h->sys. Returns the number of findings written. A VM that names nothing of ours gets none.
 */
unsigned int gs_vm_lint(const struct gs_host *h, const struct gs_vm *vm, const struct gs_vm *all, unsigned int nall,
			const struct gs_vm_card *cards, unsigned int ncards, const struct gs_mapping *maps, unsigned int nmaps,
			struct gs_vm_finding *out, unsigned int max);
/* The level's word: "ok", "NOTE", "WARN", "ERROR". */
const char *gs_vm_level_name(enum gs_vm_level l);

enum gs_vm_hv { GS_HV_PROXMOX, GS_HV_LIBVIRT, GS_HV_QEMU };
/*
 * The two QEMU devices that give a plain QEMU VM the VF vf (dddd:bb:ss.f) as an SR-IOV device behind PCIe root port number port of
 * that VM (0 for its first VF, 1 for its second, ...):
 *   -device pcie-root-port,id=gs-rp-<vf>,bus=pcie.0,addr=<0x10 + port / 8>.<port % 8>,chassis=<bus>,slot=<devfn + 1>
 *   -device vfio-pci,host=<vf>,id=gs-vf-<vf>,bus=gs-rp-<vf>,display=off
 * The VF's option ROM follows QEMU's default (D144: VM starts measured without rombar=0). 0, or -1 when vf is no VF address this form
 * can name, port is past the 120 the slots hold, or buf is too small.
 */
int gs_vm_args_pair(const char *vf, unsigned int port, char *buf, size_t len);
/*
 * The lines that give a VM a vGPU of card c on hypervisor hv, with the real VF address. vf: the VF to name, or NULL for the card's first.
 * port: the number of VFs the VM already has, the plain QEMU root port's number. One generator serves `vm attach --print`.
 */
size_t gs_vm_attach_text(enum gs_vm_hv hv, const struct gs_vm_card *c, const char *vf, unsigned int port, char *buf, size_t len);

struct gs_vm_opts {
	const char *ref;     /* the VM: a Proxmox VMID, a libvirt domain name, "pid N" */
	const char *card;    /* --device ADDRESS: the GPU to take the VF from */
	const char *vf;      /* --vf ADDRESS */
	int print;           /* --print: write nothing, print the lines */
	int detach;          /* vm guest-tools --detach: take the guest tools ISO out instead of putting it in */
	int no_guest_tools;  /* vm attach --no-guest-tools: do not insert the guest tools ISO */
};
/* Copy the VM definition at src (a Proxmox .conf, a libvirt .xml) into the state directory's vm-backups before it is changed; out gets the copy's path. 0 or -errno. */
int gs_vm_backup(const struct gs_host *h, const char *manager, const char *ref, const char *src, const char *ext, char *out, size_t len);
/* The two lines that say where the backup is and how to put it back. */
void gs_vm_print_restore(const char *manager, const char *ref, const char *backup);
/* `vm list|check|attach|detach` on host h with the selection cfg. The exit status: 0, 1 a finding of level error, 2 usage, 3 refused. */
int gs_vm_command(const struct gs_host *h, const struct gs_config *cfg, const char *sub, const struct gs_vm_opts *o);
int gs_cmd_vm(const char *sub, const struct gs_vm_opts *o);
/* The findings of every VM that holds a VF of a selected card, as status prints them under "Problems"; returns how many are not ok. */
unsigned int gs_vm_problems(const struct gs_host *h, const struct gs_config *cfg, const char *indent);

#endif
