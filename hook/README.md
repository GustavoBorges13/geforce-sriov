# Identity hook (`libgeforce_sriov.so`)


The identity hook is a small library that NVIDIA's `nvidia-vgpud` loads before its other libraries, through `LD_PRELOAD`. The stock `vgpuConfig.xml` lists no GeForce device ID, so the daemon refuses a GeForce card as unsupported by vGPU.

The hook fixes this by presenting each selected card to the daemon under the device ID of the professional card of its generation, called the vGPU target. The IDs come from the shared device table (`include/gs_devices.h`). An Ampere card appears as the RTX A6000 (`10de:2230`), an Ada card appears as the RTX 6000 Ada (`10de:26b1`) and a Blackwell card appears as the RTX PRO 6000 Blackwell Server Edition (`10de:2bb5`). The daemon then offers that target's vGPU types, also called profiles ([vGPU type](../docs/glossary.md#vgpu-type)). Each profile has a fixed memory size. NVIDIA does not support this configuration.

## Contents

- [When it matters](#when-it-matters)
- [What it changes](#what-it-changes)
- [When it stays inactive](#when-it-stays-inactive)
- [Config](#config)
- [Per-card subsystem](#per-card-subsystem)
- [Logs](#logs)
- [Install](#install)
- [Status](#status)
- [Build and tests](#build-and-tests)
- [Provenance and credits](#provenance-and-credits)

## When it matters

The hook matters when `nvidia-vgpud` has to see a GeForce card as its professional counterpart, so that vGPU types appear for it. The CLI installs it for `nvidia-vgpud` only. It does nothing in any other process.

The daemon builds its card table from sysfs once, when it starts. After a PCI rescan, a hot-plug, or a bus renumbering, rebuild it:

1. Stop the vGPU VMs.
2. Clear their VF types to `0`.
3. Run `sudo geforce-sriov activate`. It restarts `nvidia-vgpud`, which reads the cards again.

## What it changes

The hook looks only at `NV_ESC_RM_CONTROL` (`ioctl` request `0xc020462a`), and only after the driver has answered successfully. It changes one reply:

| Command | Action |
|---|---|
| `NV2080_CTRL_CMD_BUS_GET_PCI_INFO` `0x20801801` | For a selected card whose device word is its own `10de:<device>`, the hook writes `10de:<target>`. When the daemon's environment sets the card's subsystem variable, the reply also gets that subsystem (see [Per-card subsystem](#per-card-subsystem)). Without it: for Ampere and Ada the board's own subsystem is kept, because the stock `<pgpu>` entry of those targets matches any subsystem. For Blackwell the same reply also gets the target's subsystem, `10de:204e` (`pci_sub_system_id` `0x204e10de`): the stock `<pgpu>` entry of 2BB5 requires `subsystemId` 0x204E, and without it `nvidia-vgpud` finds the GPU unsupported and publishes no vGPU types. Revision and `pciExtDeviceId` are unchanged |

Everything else reaches the driver and comes back unchanged. That covers other devices, failed calls, unexpected sizes, the virtualization-mode reply (`NV0080_CTRL_CMD_GPU_GET_VIRTUALIZATION_MODE`), and every other `ioctl`. The caller always gets the driver's return value and `errno`.

The hook does not touch `SET_TYPES_INFO`, SR-IOV caps, type info, licensing, or `nvidia-vgpu-mgr`. It also does not edit or redirect `vgpuConfig.xml`. The vGPU types come from the file the daemon reads: the package's scaled copy of the stock file, set by the drop-in's environment file. It has one section for each card memory size, with the types that fit that size and their scaled counts. See [The vGPU type table](../docs/technical-reference.md#the-vgpu-type-table).

## When it stays inactive

The hook decides once per process whether to act. If any check fails, it stays inactive and every `ioctl` passes through. The checks are:

1. **Process.** `/proc/self/comm` must be `nvidia-vgpud`.
2. **Config.** The file is `/etc/geforce-sriov/config`, or the path in `GEFORCE_SRIOV_CONFIG`. It must:
   - exist and be a regular file
   - be owned by root or the process's user
   - be writable by no one else
   - be at most 65536 bytes and valid
   - list at least one card in `bdfs`
3. **Driver build.** The version on the `NVRM version:` line of `/proc/driver/nvidia/version` must be a build of the R580 major (`580.x.y`), the host builds that `install` admits ([Supported versions](../docs/getting-started.md#supported-versions)). The reference version is 580.159.01. The headers the hook uses are those of NVIDIA's open-gpu-kernel-modules tags 580.159.03 and 580.178.04, which are byte-identical for them. Every build of the major is supported. Any other major leaves the hook inactive and passes every call through.
4. **Cards.** The hook acts on the GPUs `bdfs` lists. It maps each listed PF (function 0) only when:
   - the vendor is `10de` and it is not a VF;
   - it is a display-class device (base class `0x03`);
   - its device ID is in the table;
   - no other NVIDIA display-class physical function shares its domain, bus and slot. VFs and the audio function do not count;
   - its subsystem variable, when set, is valid (see [Per-card subsystem](#per-card-subsystem)).

   The driver names a GPU by domain, bus and slot only. A second display function makes the slot ambiguous, so the hook skips the card. It also skips a card when a function in the slot cannot be read.

   At least one card must remain. You can install and select identical cards in any combination.

### Attribution

A `GET_PCI_INFO` reply carries no bus address. Before it changes a reply, the hook asks the driver which GPU the daemon's handle belongs to. It does this with two standard read-only RM controls on the daemon's own fd and client. The hook compares the answer exactly with the mapped cards by domain, bus and slot. Domains above `ffff` work, as behind Intel VMD. The config accepts them as the kernel prints them, for example `10000:81:00.0`.

- **Attributed to a mapped card:** the hook rewrites the reply if its device word is that card's own `10de:<device>`. A different word is left unchanged and logged once.
- **Attributed to any other GPU:** the reply is left unchanged. This covers an unselected identical card, the boot display, a skipped card, and a GPU in another domain or behind another switch port.
- **Not attributable:** a query fails or answers out of range. The hook falls back to the device ID only if two sysfs scans agree, one at startup and one at the time of the reply. Both scans must find that every NVIDIA physical function with that device ID is a mapped card. The mapped cards of that device ID must also all present the same subsystem, because the fallback presents the reply as the first of them. Otherwise the reply is left unchanged and the reason is logged once.

The hook caches nothing, because handles can be freed and reused for another GPU. This costs 2 extra controls per matching `GET_PCI_INFO` reply.

## Config

The hook reads the same file and format as the CLI, which owns the file:

- Lines are separated by `\n`. Empty lines and lines starting with `#` are ignored.
- Every other line is `key=value`, where the key matches `[a-z0-9_.:]+` and the value is non-empty. The dot and the colon are for the per-card keys `vfs.<address>`, `type.<address>`, `vf_types.<address>`, `frame_rate_cap.<address>` and `scheduler.<address>`, which the hook ignores.
- No whitespace or `\r` may appear on a line, and a key may not repeat.
- The hook ignores keys it does not use.

Any violation makes the whole file invalid, and the hook stays inactive.

| Key | Default | Meaning to the hook |
|---|---|---|
| `bdfs` | none | 1 to 32 distinct canonical PFs `dddd:bb:ss.0`, comma-separated. The domain has 4 to 8 hex digits, as the kernel prints it |

## Per-card subsystem

Each selected PF can be presented with its own PCI subsystem ID, so that the type table the daemon reads can carry one section per card memory class. The variable is set in the environment of `nvidia-vgpud`, one per PF:

```text
GEFORCE_SRIOV_SUBSYSTEM_<domain>_<bus>_<slot>_<function>=0x<subsystem>
```

The name is `GEFORCE_SRIOV_SUBSYSTEM_` followed by the PF address in lowercase hex, with `:` and `.` written as `_`, for example `GEFORCE_SRIOV_SUBSYSTEM_0000_01_00_0`. The value is `0x` (or `0X`) followed by 1 to 4 hex digits and nothing else, and it is not zero. The CLI writes it into `/var/lib/geforce-sriov/vgpud-type-table.env` (the `EnvironmentFile` of the drop-in, see [Install](#install)) in the same write as `NV_VGPU_CFG_FILE`. Its value is `0x1000` plus the card's memory in whole GiB, the same memory the type table's section for that card is built from. The name and value format are defined in `include/gs_hook.h` (`GS_HOOK_ENV_SUBSYSTEM`, `gs_hook_subsystem_var()`), which the CLI and the hook share.

- **Set and valid:** the `GET_PCI_INFO` reply of that card gets `10de:<subsystem>` together with the target device ID. This replaces the target's subsystem from the device table (`gs_targets[]` in `include/gs_devices.h`), also for Blackwell.
- **Set and invalid:** the hook logs an error naming the variable and its value, and skips the card. The card's replies are left unchanged, as for any other skipped card.
- **Unset or empty:** the subsystem of the target from `gs_targets[]` is presented as before (Blackwell: `10de:204e`; Ampere and Ada: the board's own subsystem is kept).

Two mapped cards with the same device ID can present different subsystems. The hook then refuses the device-ID fallback for that device ID (see [Attribution](#attribution)) and logs it once per card at startup.

## Logs

Log lines go to syslog (`LOG_DAEMON`). Each line starts with the prefix `geforce-sriov-hook:`. Read the lines with `journalctl -t nvidia-vgpud`. When the hook becomes active, it logs:

- each card mapping: the card's PCI address, name, device ID and die, and the target it is presented as, with the subsystem it gets (from the card's subsystem variable, named in the line; otherwise Blackwell: the target's `10de:204e`; Ampere and Ada: the note that the board's own subsystem is kept);
- why a card was skipped, including that its slot is ambiguous or that its subsystem variable is invalid;
- that a card has no device-ID fallback, with the reason (including that the cards of its device ID present different subsystems);
- the first rewrite for each card.

Once per process, the hook also logs each of the following with its outcome. The outcome is one of: the reply was left unchanged, the reply was changed by device ID, or the device-ID fallback was refused with a reason.

- size mismatches
- FINN-serialized calls
- device words of no card
- replies from a GPU that is not a mapped card
- replies the hook cannot attribute to a GPU

## Install

The CLI installs the library as `$(PREFIX)/lib/geforce-sriov/libgeforce_sriov.so` and adds a drop-in for `nvidia-vgpud.service`:

```ini
[Unit]
ConditionKernelCommandLine=!geforce_sriov.skip
[Service]
ExecStartPre=/usr/local/bin/geforce-sriov check --daemon-ready
Environment=LD_PRELOAD=/usr/local/lib/geforce-sriov/libgeforce_sriov.so
EnvironmentFile=-/var/lib/geforce-sriov/vgpud-type-table.env
```

The `ConditionKernelCommandLine` line keeps `nvidia-vgpud` from starting on a boot with `geforce_sriov.skip`, which has no NVIDIA driver. The `ExecStartPre` line holds `nvidia-vgpud` back until the selected VFs are ready. The `EnvironmentFile` line points the daemon at the package's vGPU type table, and carries the [per-card subsystem](#per-card-subsystem) variables. With no GPU selected the file is absent, and the daemon reads NVIDIA's own `vgpuConfig.xml`.

Do not preload the library system-wide or into `nvidia-vgpu-mgr`. It stays inactive in any process other than `nvidia-vgpud` anyway.

## Status

The hook serves Ampere, Ada and Blackwell cards. Every R580 build is supported: 580.x host drivers, Linux guest drivers 580.x and Windows guest drivers 580.x to 582.x. See [Supported versions](../docs/getting-started.md#supported-versions).

The hook acts on the builds listed in [When it stays inactive](#when-it-stays-inactive) and passes any other build through unchanged. See [Status of every row](../docs/devices.md#status-of-every-row) for how the device table marks each row. See [Ampere](../docs/ampere.md), [Ada](../docs/ada.md) and [Blackwell](../docs/blackwell.md) for the details of each generation.

For an Ada card, the device word becomes the RTX 6000 Ada's, for example `10de:2783` → `10de:26b1`. For a Blackwell card it becomes `10de:2bb5`. The subsystem is the one the card's subsystem variable names, `0x1000` plus its memory in whole GiB. Without the variable, an Ada card keeps the board's own subsystem and a Blackwell card gets `10de:204e` (see [Per-card subsystem](#per-card-subsystem)). The hook tells several selected Ada cards apart by PCI address, as it does for Ampere cards.

## Build and tests

```sh
make -C hook          # hook/libgeforce_sriov.so  (needs a C11 compiler, libc, libdl)
make -C hook check    # behavioral tests, no GPU/driver/root needed
```

`check` runs a stand-in `nvidia-vgpud` under the hook against a fake driver. It uses temporary configs, version files and sysfs trees. Only a test-only build of `gs_hook.c` (`-DGS_HOOK_TEST_ENV`) honors the test environment variables, and that build logs to stderr. The fake driver validates every query the hook sends. The runner compares each reply, return value, `errno` and status with the expected one.

The scenarios (including a no-hook baseline) cover:

- topologies with unselected identical cards, mixed device IDs, several PCI domains, PCIe switch ports,
  adjacent slots, audio functions and VFs in a card's slot, and ambiguous slots;
- failures of each attribution query, and the device-ID fallback in each of its on and off states;
- per-card subsystem variables: presented per card by bus address, empty treated as unset, each kind of invalid value skipping its card, and the device-ID fallback refused when the cards of one device ID present different subsystems;
- handles reassigned mid-run, client changes, and 8 threads × 500 calls on selected and unselected
  cards at once;
- replies that must stay unchanged and send no queries, among them every virtualization-mode reply;
- inactive configs, inactive drivers, and the process gate.

## Provenance and credits

The structures and command values in `include/gs_hook.h` come from NVIDIA's MIT-licensed [open-gpu-kernel-modules](https://github.com/NVIDIA/open-gpu-kernel-modules) headers, compared at tags 580.159.03, 580.178.04 and 595.91.07. The headers are `nvos.h`, `ctrl2080bus.h`, `ctrl2080gpu.h`, `ctrl0000gpu.h`, `nv_escape.h` and `nv-ioctl-numbers.h`. Sizes and offsets are pinned with `_Static_assert`.

The design is adapted from earlier unpublished code by the same copyright holder. That code was trimmed from a fork of [vgpu_unlock-rs](https://github.com/mbilker/vgpu_unlock-rs) 2.5.0 (MIT, © 2021 Jonathan Johansson, © 2021 Matt Bilker). vgpu_unlock-rs builds on DualCoder's [vgpu_unlock](https://github.com/DualCoder/vgpu_unlock). Their notices are kept in `LICENSE`.
