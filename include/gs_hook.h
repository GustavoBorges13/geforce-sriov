/* SPDX-License-Identifier: MIT */
/*
 * geforce-sriov identity hook: the driver interface it touches and the inputs it reads.
 *
 * Shared by hook/gs_hook.c (the LD_PRELOAD library for nvidia-vgpud) and its behavioral test
 * fixtures under hook/tests/. See docs/technical-reference.md#userspace-identity-hook.
 *
 * ABI provenance. Every value below is from NVIDIA's MIT-licensed open-gpu-kernel-modules
 * headers, compared at tags 580.159.03, 580.178.04, 595.91.07 and 620.70.06:
 *   src/common/sdk/nvidia/inc/nvos.h                      NVOS54_PARAMETERS (32 bytes)
 *   src/common/sdk/nvidia/inc/ctrl/ctrl2080/ctrl2080bus.h  NV2080_CTRL_CMD_BUS_GET_PCI_INFO
 *   src/common/sdk/nvidia/inc/ctrl/ctrl2080/ctrl2080gpu.h  NV2080_CTRL_CMD_GPU_GET_ID
 *   src/common/sdk/nvidia/inc/ctrl/ctrl0000/ctrl0000gpu.h  NV0000_CTRL_CMD_GPU_GET_PCI_INFO
 *   src/nvidia/arch/nvalloc/unix/include/nv_escape.h       NV_ESC_RM_CONTROL 0x2A
 *   kernel-open/common/inc/nv-ioctl-numbers.h              NV_IOCTL_MAGIC 'F'
 * nvos.h, ctrl2080bus.h, ctrl2080gpu.h and ctrl0000gpu.h are byte-identical at 580.159.03 and
 * 580.178.04; at 595.91.07 and 620.70.06 they differ in bytes but declare the same structures and
 * command values used here.
 *
 * The two attribution queries (GET_ID, root GET_PCI_INFO) are exported in the open RM sources
 * of 580.159.03 and 595.91.07 with flags that include NON_PRIVILEGED and API_LOCK_READONLY and
 * not ROUTE_TO_PHYSICAL (g_subdevice_nvoc.c, g_client_resource_nvoc.c). That the proprietary
 * vGPU host builds export them identically is NOT verified.
 */
#ifndef GS_HOOK_H
#define GS_HOOK_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* The only process the hook acts in, compared with /proc/self/comm. */
#define GS_HOOK_TARGET_PROCESS "nvidia-vgpud"

/* Shared key=value config (format owned by the CLI, see README "Config"). */
#define GS_HOOK_DEFAULT_CONFIG "/etc/geforce-sriov/config"
#define GS_HOOK_ENV_CONFIG "GEFORCE_SRIOV_CONFIG"
#define GS_HOOK_CONFIG_MAX_BYTES 65536

/*
 * The subsystem presented for one selected PF (D171): GS_HOOK_ENV_SUBSYSTEM followed by the PF address with ':' and '.' as '_'
 * (GEFORCE_SRIOV_SUBSYSTEM_0000_03_00_0), value "0x" and 1 to 4 hex digits, not zero. The CLI writes it into the vgpud environment
 * file beside NV_VGPU_CFG_FILE, from the same card memory as the type table's section (GS_PRESENTED_SUBSYSTEM_BASE + whole GiB).
 */
#define GS_HOOK_ENV_SUBSYSTEM "GEFORCE_SRIOV_SUBSYSTEM_"
#define GS_PRESENTED_SUBSYSTEM_BASE 0x1000u
/* The variable name for PF domain:bus:slot.func into buf (at least GS_HOOK_ENV_SUBSYSTEM_SIZE bytes). */
#define GS_HOOK_ENV_SUBSYSTEM_SIZE 48
static inline void gs_hook_subsystem_var(char *buf, size_t len, unsigned int domain, unsigned int bus, unsigned int slot,
					 unsigned int func)
{
	snprintf(buf, len, GS_HOOK_ENV_SUBSYSTEM "%04x_%02x_%02x_%x", domain, bus & 0xffu, slot & 0x1fu, func & 7u);
}

/* Running driver version and the PCI tree the bdfs key is resolved against. */
#define GS_HOOK_DRIVER_VERSION_PATH "/proc/driver/nvidia/version"
#define GS_HOOK_SYSFS_ROOT "/sys"

/*
 * Test-harness-only overrides. They are honored only by a library compiled with
 * -DGS_HOOK_TEST_ENV (hook/tests); the shipped hook/libgeforce_sriov.so ignores them.
 */
#define GS_HOOK_TEST_ENV_DRIVER_VERSION "GEFORCE_SRIOV_TEST_DRIVER_VERSION_FILE"
#define GS_HOOK_TEST_ENV_SYSFS_ROOT "GEFORCE_SRIOV_TEST_SYSFS_ROOT"

/*
 * The hook acts on any host build of an admitted major (the version token of the "NVRM version:" line): the package's one list,
 * GS_ADMITTED_MAJORS in gs_majors.h, through gs_version_admitted(). It passes every ioctl through on any other major. See
 * docs/ampere.md.
 */
#include "gs_majors.h"

#define GS_NV_OK 0u
#define GS_NVOS54_FLAGS_FINN_SERIALIZED 0x00000004u
#define GS_NV2080_CTRL_CMD_BUS_GET_PCI_INFO 0x20801801u

/* Read-only queries the hook sends to attribute a reply to a GPU (see docs/technical-reference.md#userspace-identity-hook). */
#define GS_NV2080_CTRL_CMD_GPU_GET_ID 0x20800142u
#define GS_NV0000_CTRL_CMD_GPU_GET_PCI_INFO 0x0000021bu

/* NVOS54_PARAMETERS: the argument of NV_ESC_RM_CONTROL. */
struct gs_nvos54 {
	uint32_t h_client;
	uint32_t h_object;
	uint32_t cmd;
	uint32_t flags;
	uint64_t params; /* NvP64, 8-byte aligned */
	uint32_t params_size;
	uint32_t status;
};

/* NV2080_CTRL_BUS_GET_PCI_INFO_PARAMS. Each ID word is (device << 16) | vendor. */
struct gs_pci_info {
	uint32_t pci_device_id;
	uint32_t pci_sub_system_id;
	uint32_t pci_revision_id;
	uint32_t pci_ext_device_id;
};

/* NV2080_CTRL_GPU_GET_ID_PARAMS (ctrl2080gpu.h), sent on a subdevice handle. */
struct gs_gpu_id {
	uint32_t gpu_id;
};

/*
 * NV0000_CTRL_GPU_GET_PCI_INFO_PARAMS (ctrl0000gpu.h), sent on the root object (hObject =
 * hClient). gpuId in; the GPU's full 32-bit PCI domain, bus and device (slot) number out.
 * There is no function number: the driver registers PFs only, never VFs.
 */
struct gs_gpu_pci_loc {
	uint32_t gpu_id;
	uint32_t domain;
	uint16_t bus;
	uint16_t slot;
};

/* _IOWR(NV_IOCTL_MAGIC 'F', NV_ESC_RM_CONTROL 0x2A, NVOS54_PARAMETERS) */
#define GS_NV_ESC_RM_CONTROL                                                     \
	((3UL << 30) | ((unsigned long)sizeof(struct gs_nvos54) << 16) |         \
	 ((unsigned long)'F' << 8) | 0x2aUL)

_Static_assert(sizeof(struct gs_nvos54) == 32, "NVOS54_PARAMETERS is 32 bytes");
_Static_assert(offsetof(struct gs_nvos54, cmd) == 8, "NVOS54 cmd at +8");
_Static_assert(offsetof(struct gs_nvos54, flags) == 12, "NVOS54 flags at +12");
_Static_assert(offsetof(struct gs_nvos54, params) == 16, "NVOS54 params at +16");
_Static_assert(offsetof(struct gs_nvos54, params_size) == 24, "NVOS54 paramsSize at +24");
_Static_assert(offsetof(struct gs_nvos54, status) == 28, "NVOS54 status at +28");
_Static_assert(sizeof(struct gs_pci_info) == 16, "GET_PCI_INFO params are 16 bytes");
_Static_assert(sizeof(struct gs_gpu_id) == 4, "GPU_GET_ID params are 4 bytes");
_Static_assert(sizeof(struct gs_gpu_pci_loc) == 12, "root GPU_GET_PCI_INFO params are 12 bytes");
_Static_assert(offsetof(struct gs_gpu_pci_loc, domain) == 4, "GPU_GET_PCI_INFO domain at +4");
_Static_assert(offsetof(struct gs_gpu_pci_loc, bus) == 8, "GPU_GET_PCI_INFO bus at +8");
_Static_assert(offsetof(struct gs_gpu_pci_loc, slot) == 10, "GPU_GET_PCI_INFO slot at +10");
_Static_assert(GS_NV_ESC_RM_CONTROL == 0xc020462aUL, "NV_ESC_RM_CONTROL request");

#endif /* GS_HOOK_H */
