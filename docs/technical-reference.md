# Technical reference

You do not need to read this page for normal installation: `setup` makes the changes for you. Read it when you want to know what each component does, what activation changes on a card, what the checks look at, or how each PCI layout is handled. See the [README](../README.md) for the short version.
Ampere, Ada and Blackwell are supported. See [Ampere](ampere.md), [Ada](ada.md) and [Blackwell](blackwell.md).
See [Configuration and commands](configuration.md#commands) for commands and exit codes.
See the [configuration reference](configuration.md#configuration-file) for config file keys and parsing rules.

## Contents

- [How it works](#how-it-works)
- [Changes and reversibility](#changes-and-reversibility)
- [What activation does](#what-activation-does)
- [retype VF](#retype-vf)
- [When a change needs a reboot](#when-a-change-needs-a-reboot)
- [Components](#components)
- [The kernel module](#the-kernel-module)
- [Requirements in detail](#requirements-in-detail)
- [Install details](#install-details)
- [Identity per generation](#identity-per-generation)
- [The vGPU type table](#the-vgpu-type-table)
- [status and install --dry-run](#status-and-install---dry-run)
- [activate and the VF power gate](#activate-and-the-vf-power-gate)
- [Multiple GPUs and PCI topology](#multiple-gpus-and-pci-topology)
- [The boot display GPU](#the-boot-display-gpu)
- [The display change](#the-display-change)
- [Ada VM placement](#ada-vm-placement)
- [The host desktop](#the-host-desktop)
- [The identity hook](#the-identity-hook)
- [Guest tools](#guest-tools)

## How it works

Normally a GeForce card belongs to one VM or to the host. NVIDIA's vGPU software can split a card among several VMs, but it offers that only on professional cards. The supported GeForce cards have the same SR-IOV capability that vGPU builds on. Ampere and Ada cards hide it from the Linux kernel, and a Blackwell card can report a TotalVFs as low as 1. geforce-sriov automates the steps that make the capability usable:

- It reveals the hidden capability to the kernel, or raises the VF count that a Blackwell card presents.
- It builds NVIDIA's host driver with its changes: it patches the proprietary kernel module and the vGPU plugin from your own copy of NVIDIA's driver package.
- It makes the card look like its professional counterpart to NVIDIA's vGPU software.
- It creates and configures the VFs at each boot.

`geforce-sriov setup` handles the host and asks for the inputs it needs, including the vGPU host driver and which GPUs to use. You set up the guests separately.

See the [README](../README.md) for an overview.
See [Capability positions per generation](devices.md#capability-positions-per-generation) for where the VFs of each generation sit.
A VF (virtual function) is a lightweight PCI device that SR-IOV adds to a card. Each VF can back one vGPU. The [Glossary](glossary.md) explains the other terms on this page, such as livepatch and vGPU type.
The full sequence has five steps:

1. The `geforce_sriov` module is a livepatch built by DKMS. DKMS rebuilds it for each new kernel. For an Ampere or Ada card, it exposes the hidden SR-IOV feature of the cards you list to the kernel. For a Blackwell card, it raises the VF count that the card presents ([The kernel module](#the-kernel-module)).
   - It presents 4 VFs per card by default, or fewer when the card's memory holds fewer instances of its vGPU type ([configurable](configuration.md#configuration-file)). Ampere and Ada cards present at most 4, because their GPU decodes only function numbers 0-7. A Blackwell card decodes ARI function numbers, so its count can be higher, up to 16: `status` shows what the card, its slot and the bridge window above it hold.
   - For Ampere and Ada cards, it also reveals ARI and MSI-X. See the [Glossary](glossary.md) for both terms.
2. Linux can enumerate PCI devices before the livepatch loads. At boot the package loads the livepatch before udev binds the selected cards, and the activate unit loads `nvidia` later.
   - If a card needs another enumeration, for example on the first `activate` after `install`, activation removes it and rescans only its bus. Before removal, activation keeps the bridge awake and unbinds the card's HDMI audio function ([What activation does](#what-activation-does)).
3. `geforce-sriov activate` runs NVIDIA's `sriov-manage` for each selected card that has no VFs. It then checks that every VF came up bound to NVIDIA's driver.
4. `nvidia-vgpud` offers vGPU types only for cards in NVIDIA's list, which has no GeForce cards. A vGPU type is a vGPU profile with a fixed memory size, such as RTXA6000-4Q. The identity hook changes the device ID in the driver's answer to the professional card of the card's generation. It is loaded only into `nvidia-vgpud` through a systemd drop-in, and it leaves the XML file, the vGPU manager and licensing alone. See [Identity per generation](#identity-per-generation).
5. NVIDIA's driver needs a few byte changes before it works on these cards, and without them guest CUDA work can stall because NVIDIA's proprietary driver object switches off the GPU's scheduler.
   - `install` makes the changes on a copy of your own `nv-kernel.o_binary` and of your own vGPU plugin. See [Changes to NVIDIA's files](#changes-to-nvidias-files).
   - It then rebuilds NVIDIA's module. For a build without the host console modules, it requires the module's `.text` to differ from the stock module only at the patch sites. See [Install details](#install-details).
   - After a kernel update, the kernel hook that `install` places in `/etc/kernel/postinst.d` runs the patch and rebuild step again. The apt snippet covers headers installed after the image. See [Kernel hook](#kernel-hook).
   - This package distributes no NVIDIA file ([driver-patch.md](driver-patch.md)).

At boot the units load the livepatch and NVIDIA's driver, then activate the selected GPUs:

```mermaid
flowchart TD
    L["geforce-sriov-livepatch.service<br/>loads geforce_sriov before udev"] --> N["geforce-sriov-activate.service<br/>loads nvidia once udev is idle"]
    N --> A["activate --before-daemons: read-only preflight"]
    A --> P{"Preflight passes?"}
    P -->|"No"| X["Refuse, nothing changed"]
    P -->|"Yes"| S{"Does a card need another PCI scan?"}
    S -->|"Yes"| R["Remove the card and rescan its bus once"]
    S -->|"No"| V["Enable VFs, write the vGPU type table"]
    R --> V
    V --> G["systemd starts nvidia-vgpud, then nvidia-vgpu-mgr, once"]
    G --> F["geforce-sriov-activate-finish.service<br/>activate --after-daemons"]
    F --> T["Set each VF's vGPU type and power"]
    T --> D["VFs ready: guests can start"]
```

The activate unit is ordered before NVIDIA's daemons, as Proxmox orders its own `pve-nvidia-sriov@.service`, so the daemons start once, after the VFs and the type table exist. The finish unit, ordered after them, sets the VF types and power. Guest autostart waits for the finish unit, even if it fails. A guest that needs a vGPU can still fail to start until the VFs are ready.

## Changes and reversibility

This section lists what the package changes, where each change lives and what ends it.
See the [README](../README.md#safety-and-reversibility) for the short version.

geforce-sriov is software only, and it supplies neither NVIDIA software nor vGPU licensing.
It needs no hardware change. It does **not** flash the GPU or its vBIOS ROM, modify its firmware, or change anything else persistent on the card.
The `geforce_sriov` module changes two runtime register settings: the MSI-X hide bit of the GPU and the ARI Forwarding Enable bit of the PCIe port above it.
Both last only while the host runs. Neither is written to firmware. A reboot without the boot units leaves neither of them set.

### Runtime changes

These changes exist only in the running system.
The boot units that `install` enables make these changes again at each boot. Without those units or a manual `activate`, nothing makes them.

- **MSI-X setting on the GPU.** Made by the `geforce_sriov` module, at load, with `msix=on`.
  - It clears bit 29 of the GPU's configuration register at offset `0x41C`. NVIDIA uses that bit to unlink MSI-X from the capability chain.
  - Any PF reset sets it again ([The kernel module](#the-kernel-module)).
- **ARI forwarding on the PCIe port.** Made by the PCI core, or by `geforce_sriov` when the kernel does not find the hidden capability on its own.
  - It sets the ARI Forwarding Enable bit in the port's Device Control 2 register, only when the port supports it.
- **The livepatch.** Made by `geforce-sriov-livepatch.service`, or by `activate`.
  - It replaces three kernel functions in the running kernel: `pci_find_ext_capability`, `pci_read_config_word` and `pci_write_config_word`.
  - It acts only on the cards in `bdfs`.
- **Removal and rescan of a card's empty bus.** Made by `activate`. It lets the kernel read the card again with the livepatch in place.
- **VFs and vGPU types.** `activate` creates the VFs through NVIDIA's `sriov-manage` and sysfs. It sets types for VFs named by libvirt or plain QEMU. On Proxmox, the `hostpci` line names the type with `mdev=`. Proxmox sets it at VM start and clears it at stop. The [frame-rate cap keeper](configuration.md#frame-rate-cap) is the exception. `vm detach` clears the type when no other VM uses the VF. Migration and suspend to disk are left to NVIDIA and QEMU ([What attach changes](vms.md#what-attach-changes)).
- **Power settings.** Made by `activate`.
  - It sets `power/control` to `on` for the card, its bridge and its VFs.
  - With `d3cold=off` in the config, it also writes `0` to `d3cold_allowed` on a laptop GPU.
  - It gives these back when `activate` stops before the removal.
  - On a Blackwell card, it gives the bridge's setting back at the end of the run, on every path, and sets the rescanned card to `on`.
- **Module block and run files.** `activate` writes `/run/modprobe.d/zz-geforce-sriov-enable.conf` to block loads of `nvidia_drm` and `nvidia_uvm` by name while it enables VFs. It clears the block after bringing up the display modules. This file and the run files in `/run/geforce-sriov/` are temporary.
- **The boot display framebuffer.** Made by `activate`, on the boot display GPU only. With the host display on, it hands the firmware framebuffer to NVIDIA's display modules. With the host display off, it releases the firmware framebuffer before it removes the card. The framebuffer is the video memory the BIOS/UEFI set up for the boot screen ([The boot display GPU](#the-boot-display-gpu)).

One runtime change leaves a file on disk on purpose.
The activation lock, `/var/lib/geforce-sriov/prepare-attempt`, marks an activation that is incomplete or in an uncertain state.
The activation lock stays after an interrupted activation, and after `uninstall`, until you clear it ([The activation lock](recovery.md#the-activation-lock)).

### Files on disk

```mermaid
flowchart TD
    INS["geforce-sriov install"]
    INS --> BIN["Programs and the identity hook<br/>under the prefix, /usr/local by default"]
    INS --> SRC["Livepatch module source and its DKMS build<br/>/usr/src/geforce-sriov-VERSION"]
    INS --> NV["Patched nvidia.ko and vGPU plugin copy<br/>stock nvidia.ko backed up under /var/lib/geforce-sriov/stock"]
    INS --> CFG["Config and modprobe files<br/>/etc/geforce-sriov and /etc/modprobe.d"]
    INS --> UNITS["Units and drop-ins<br/>/etc/systemd/system"]
    INS --> HOOKS["Kernel hooks<br/>rebuild the module for each new kernel"]
    UNITS --> BOOT["Enabled boot units make the runtime changes at each boot"]
```

Each item below says what it is, where it lives and what `uninstall` does with it.

- **Programs:** `geforce-sriov`, `geforce-sriov-patch` and `geforce-sriov-driver`, the `gs-driver-*.sh` helpers and the `driver-patches/` directory.
  - Where: `<prefix>/bin/`.
  - `uninstall`: removes them.
- **The identity hook and the example config:** `libgeforce_sriov.so` and `config.example`.
  - Where: `<prefix>/lib/geforce-sriov/` and `<prefix>/share/geforce-sriov/`.
  - `uninstall`: removes them.
- **The livepatch module source and its DKMS registration.**
  - Where: `/usr/src/geforce-sriov-<version>/`.
  - `uninstall`: runs `dkms remove` and removes the files.
- **The built NVIDIA modules:** the patched `nvidia.ko`, with the display and `nvidia-uvm` modules when built.
  - Where: where NVIDIA's own module lives, usually `/lib/modules/<release>/updates/dkms/`.
  - `uninstall`: while they still match the build record, puts NVIDIA's module back from the backup and removes added modules.
- **The patched plugin copy:** `libnvidia-vgpu.so.<version>.geforce-sriov` and the `libnvidia-vgpu.so` link. It carries the OpenGL change `plugin-gr-caps` ([Revisions](driver-patch.md#revisions)).
  - Where: NVIDIA's library directory.
  - `uninstall`: points the link back at NVIDIA's own plugin and removes the copy while it is the one `install` made.
- **The backup of NVIDIA's module and the build records.**
  - Where: `/var/lib/geforce-sriov/stock/<release>/`, `driver-build`, `driver-builds/<kernel>`.
  - `uninstall`: removes them after a successful restore.
- **The kept build inputs.**
  - Where: `/var/lib/geforce-sriov/inputs/`.
  - `uninstall`: keeps them. It names the `rm -r` that deletes them.
- **The config:**
  - Where: `/etc/geforce-sriov/config`.
  - `uninstall`: removes it while unchanged, then the folder when it is empty.
- **The modprobe files** in `/etc/modprobe.d/`:
  - `geforce-sriov-autoload.conf` blocks NVIDIA's PCI class aliases while at least one GPU is selected. The activate unit loads `nvidia` by name after udev finishes.
  - `geforce-sriov-nvidia.conf` sets `NVreg_EnableGpuFirmware=0`. The driver step writes it unless another file already sets the option to `0`. With `--skip-driver`, it is not written.
  - `geforce-sriov-registry.conf` sets `NVreg_RegistryDwords="Rm4598628=0xbf5ae9c6"` when the host has a Blackwell card, selected or not, unless another file in `/etc/modprobe.d/` already sets it. It also sets `NVreg_RegistryDwordsPerDevice` with NVIDIA's scheduler value `RmPVMRL`, one entry for each selected card whose scheduler (`scheduler.ADDRESS=`, or `scheduler=` for a card without its own key) is equal share or fixed share. A card on best effort gets no entry ([Choosing the vGPU scheduler](configuration.md#choosing-the-vgpu-scheduler)). It takes effect at the next load of `nvidia`.
  - `uninstall` removes only unchanged copies that the package wrote.
- **The three boot units, the Proxmox cap keeper units and the daemon, display-manager and guest-autostart drop-ins.**
  - Where: `/etc/systemd/system/`. See [Components](#components) for the individual units and drop-ins.
  - `uninstall` disables the boot units, stops the cap keeper units if present and removes unchanged files.
- **The kernel hooks and the apt snippet** `/etc/apt/apt.conf.d/99geforce-sriov`.
  - On a `kernel-install` host without `/etc/kernel/postinst.d`, the plugin. On a pacman host, the pacman hook. For those two, also the `geforce-sriov-kernel-hook` script.
  - Where: `/etc/kernel/postinst.d/`, `/etc/kernel/header_postinst.d/`, `/etc/apt/apt.conf.d/`, `/etc/kernel/install.d/`, `/etc/pacman.d/hooks/`, `<prefix>/bin/`.
  - `uninstall`: removes the ones `install` wrote while unchanged.
- **NVIDIA's CUDA and video libraries and programs for host CUDA, and their links.**
  - Where: where NVIDIA's installer puts them: the system's 64-bit and 32-bit library folders, `/usr/bin`, `/usr/share/nvidia` and `/etc/OpenCL/vendors` ([Host CUDA libraries](#host-cuda-libraries)).
  - `uninstall`: removes each file and link while it is unchanged, puts back each file that `install` set aside, then runs `ldconfig`.
- **NVIDIA's graphics libraries, X modules and programs for the host desktop.** Also the EGL, Vulkan and X output-class files and the `nvidia-drm_gbm.so` link.
  - Where: where NVIDIA's installer puts them ([Files](#files)).
  - `uninstall`: removes each file and link while it is unchanged, puts back each file that `install` set aside, then runs `ldconfig`.
- **Files set aside for NVIDIA's libraries and programs.** A file of a Debian package is diverted with `dpkg-divert --package geforce-sriov`. Any other file is moved.
  - Where: `/var/lib/geforce-sriov/diverted/` and `/var/lib/geforce-sriov/backup/`.
  - `uninstall`: removes the diversion or moves the file back. A file that was changed since is kept where it is, and `uninstall` says so.
- **The install manifest, the driver log and the `vm-seen` record.**
  - Where: `/var/lib/geforce-sriov/`.
  - `uninstall`: removes them, and the directory when nothing else is in it. The `nvidia/` extraction and the `vm-backups/` copies stay (see below).
- **`format` and `selection`.** The version stamp and the identity of each selected card. `activate` and `livepatch` refuse a card that is not the recorded one.
  - Where: `/var/lib/geforce-sriov/`.
  - `uninstall`: removes both when it finishes.
- **`typeplan` and `window-fit`.** The vGPU type table of each card as activation read it, and the VF count a rescan measured for a bridge window.
  - Where: `/var/lib/geforce-sriov/`.
  - `uninstall`: removes them.
- **`kernel-hook-logs/` and `kernel-hook-failed/`.** The logs and failure notes of the [kernel hook](#kernel-hook).
  - Where: `/var/lib/geforce-sriov/`.
  - `uninstall`: removes them.
- **`host-cuda/` and `host-desktop/`.** NVIDIA's libraries as the driver step staged them, before `install` copies them.
  - Where: `/var/lib/geforce-sriov/`.
  - `uninstall`: removes what an unfinished install left.
- **`build/`, `txn/`, `driver-build.gs-new`, `plugin-copy.gs-new` and `.package`.** Work files of the driver step and of the host driver package. They exist only during a run, or after a run that was interrupted.
- **The guest tools ISO and its record `guest-tools.rec`.**
  - Where: `<prefix>/share/geforce-sriov/` (the copy that comes with the package), and the storage named by `guest_tools_storage` on Proxmox VE, otherwise `/var/lib/geforce-sriov/guest-tools/`. The record says where `install` placed it.
  - `uninstall`: ejects it from every VM that holds it, then removes the files and the record.

The state folder `/var/lib/geforce-sriov` holds files of several owners:

```mermaid
flowchart TD
    S["/var/lib/geforce-sriov"] --> M["installed-files, format, selection<br/>install"]
    S --> D["driver-build, driver-builds/, stock/, build/<br/>driver step"]
    S --> J["driver-build.gs-new, txn/, plugin-copy.gs-new<br/>only during a commit"]
    S --> I["inputs/, nvidia/<br/>kept after uninstall"]
    S --> A["prepare-attempt, typeplan, window-fit<br/>activate"]
    S --> V["vm-backups/ kept, vm-seen<br/>vm commands"]
    S --> K["kernel-hook-logs/, kernel-hook-failed/<br/>kernel hook"]
    S --> G["guest-tools/, guest-tools.rec<br/>install"]
    S --> T["vgpuConfig.xml, type-table, vgpud-type-table.env<br/>setup, install, activate"]
```

`install` records each file it writes with its SHA-256 in `/var/lib/geforce-sriov/installed-files`.
`uninstall` removes a file only while it still matches that record, and a directory only when it is empty.
It keeps a changed file and says so. It does **not** touch a file the manifest does not list.
Copies named `*.gs-prev`, which a run keeps while it can still roll back, never outlive the run. `uninstall` removes one that a killed run left.

Restoring NVIDIA's module is stricter.
`geforce-sriov-driver --restore` puts the stock `nvidia.ko` back **only** while the installed `nvidia.ko` is still the one `install` wrote. It also restores **only** from a backup whose SHA-256 matches the one in the build record.
If either check fails, `uninstall` exits 1. It keeps the installed `nvidia.ko` and the backup, and the message names the manual commands.
Without `--kernel`, `--restore` restores every kernel that has a build record, one after the other. `uninstall` runs `--restore` this way. A backup that was not put back stays, with a printed command for it. See [Uninstall](upgrade-uninstall.md#uninstall).

Four things stay after uninstall.

- NVIDIA's host driver package as `install` extracted it, in `/var/lib/geforce-sriov/nvidia/<version>/`, and the kept build inputs in `/var/lib/geforce-sriov/inputs/` stay until you delete them. `uninstall` names the directories and prints the `rm -r` commands.
- The copies of VM definitions in `/var/lib/geforce-sriov/vm-backups` stay too. `vm attach` and `vm detach` save them before they edit a VM, and they are the way back for a VM that still names a GPU. `uninstall` names the directory and prints the `rm -r /var/lib/geforce-sriov/vm-backups` command. `uninstall` does remove the record `vm-seen`, which `vm check` keeps to report a change of attachment once.
- The module `uninstall` puts back is NVIDIA's own, and it refuses GeForce cards, so those cards have no NVIDIA driver afterwards until you install one that supports them.
- The driver NVIDIA's installer put on the host stays until you remove it with NVIDIA's `nvidia-uninstall`. Run it only with no VM running and no VFs: after the reboot that follows `uninstall`, or right after `uninstall --unload`. NVIDIA's uninstaller unloads `nvidia_vgpu_vfio` and disables SR-IOV itself (its `pre-unload` and `pre-uninstall` hooks), which can crash the host while VFs exist. `dkms status` can still list `nvidia/<version>` after uninstall: that is NVIDIA's own registration for the stock driver. `uninstall` removes only the package's own registration, `geforce-sriov`, if present.

If you disable the boot units but leave the files, no NVIDIA driver loads at boot. This is because `geforce-sriov-autoload.conf` still keeps udev from loading it.
Run `modprobe nvidia` by hand, or run `uninstall`, which removes that file.

### Undoing an activation

Unless you pass `--unload`, `uninstall` leaves the VFs alone. Reboot to undo an activation completely.
A boot without `geforce_sriov` is an ordinary boot.
A boot with `geforce_sriov.skip` on the kernel command line has no NVIDIA driver. Neither unit runs, and the package's autoload file keeps udev from loading `nvidia`. `nvidia-vgpud` does not start (its drop-in has `ConditionKernelCommandLine=!geforce_sriov.skip`), and `check`, which the guest autostart drop-in also runs, runs no NVIDIA tool: it reports `NOT READY` and names the switch. See [Turn features off](recovery.md#turn-features-off).
`uninstall --unload` disables the VFs of the selected cards with `sriov-manage -d`, disables the livepatch, waits for the transition and runs `rmmod`. It refuses if a running VM holds a VF, if it cannot read or parse the livepatch module's `bdfs` parameter, or if an activation was interrupted.

When unloading needs to release a GPU, it checks for holders before stopping anything. If a display manager is running and a process such as Xorg holds an NVIDIA or DRM device node with an NVIDIA client module loaded, `uninstall --unload` refuses unless you pass `--stop-display-manager`. This refusal leaves `nvidia-vgpu-mgr`, `nvidia-vgpud`, the VFs and the installed files unchanged. Save your work before retrying with `--stop-display-manager`, which allows uninstall to stop the display manager and start it again afterward.
A card that was rescanned keeps using the revealed capability until it is removed and rescanned again. In practice, reboot the machine. See [recovery.md](recovery.md).

### Uninstall order

`uninstall` takes the steps in this order:

```mermaid
flowchart TD
    U0["--unload: refuse if a VM holds a VF, then disable VFs and unload the livepatch"] --> U1["Eject the guest tools ISO, delete it"]
    U1 --> U2["Point the plugin link back from an earlier gr-caps copy"]
    U2 --> U3["Stop the cap keeper units, disable the boot units"]
    U3 --> U4["dkms remove geforce-sriov"]
    U4 --> U5["geforce-sriov-driver --restore"]
    U5 --> U6["Remove unchanged manifest files, then empty folders"]
    U6 --> U7["ldconfig, daemon-reload, print what stays"]
```

- A unit whose `systemctl disable` fails keeps its file, so that a second `uninstall` finds it.
- When the restore fails, the version stamp and the manifest stay, and `uninstall` exits 1. The message names the manual `cp` and `depmod` commands.

### Changes to NVIDIA's files

geforce-sriov runs NVIDIA's proprietary kernel module with the GPU System Processor (GSP) off. The driver's resource manager then runs on the host CPU (CPU-RM). Every change to NVIDIA's files is made for that mode.

`install` changes only copies of NVIDIA's files, with one exception. It replaces the stock `nvidia.ko` after a backup, and it switches the plugin link to a patched copy. See [Revisions](driver-patch.md#revisions) for each change, its size, when it is made and what happens when its site is not found. The exception: it sets the execute bit of NVIDIA's DKMS `/usr/src/nvidia-<version>/pahole.sh`, which NVIDIA's installer leaves off, so that NVIDIA's DKMS build works on a kernel whose headers build module BTF; `uninstall` leaves it.

### Network access

Only `setup` downloads, and only NVIDIA's public kernel module source for the host console build: the tag tarball of `open-gpu-kernel-modules` on GitHub.

How it downloads:

- `setup` downloads by default when it asks questions. Without questions, for example with `--no-prompt`, the default is off. `--download=on|off` (an advanced option) decides it in both cases.
- It runs `curl` (or `wget`) with HTTPS only and TLS 1.2 or later, into a temporary folder under `/var/tmp`.
- The file must match the SHA-256 that the version table records for it. A file with another digest is deleted and refused.

Nothing is uploaded. `report` prints its text or writes `--out FILE`, after it removes IP and MAC addresses, serial numbers, GPU UUIDs, host and user names and license lines. `install`, `rebuild` and the kernel hook make no network access. NVIDIA's vGPU software is never downloaded: `setup` takes it from your disk ([What to download](getting-started.md#what-to-download)).

In a guest, the guest tools download nothing themselves. A Linux guest that lacks a package NVIDIA's installer needs gets it from the guest's own package manager (`apt`, `dnf`, `zypper` or `pacman`), after a question ([In a guest](#in-a-guest)).

## What activation does

`geforce-sriov activate` brings the selected cards from a cold, NVIDIA-bound or already-enabled state to VFs that are ready for a VM.
At boot two units run one activation, split where NVIDIA's daemons start. `geforce-sriov-activate.service` first loads `nvidia`, after udev's queue is empty. It then runs `activate --before-daemons`, which stops after the VFs, `nvidia_vgpu_vfio` and the vGPU type table. It runs after `geforce-sriov-livepatch.service` has loaded the livepatch before udev, and before `nvidia-vgpud.service` and `nvidia-vgpu-mgr.service`. systemd then starts the daemons once, and `geforce-sriov-activate-finish.service`, ordered after them, runs `activate --after-daemons` for the rest: the display modules and each VF's type and power. Neither unit starts or stops a daemon. Until the finish unit ends, `/run/geforce-sriov/activating` stays and `check` reports NOT READY. An `activate` run by hand does the whole list and restarts the daemons itself.
The activate units do not wait for `pve-cluster.service` or read VM definitions in `/etc/pve`.
Loading the livepatch before udev does not guarantee that Linux first enumerates the card with the patch in place. Whether activation runs at boot or by hand, it removes and rescans a card only when the card needs another enumeration and passes the checks below. An `activate` run by hand before the first reboot loads the livepatch itself, then removes and rescans each card that does not yet show SR-IOV.
Patching and installing NVIDIA's module and installing the livepatch module happen beforehand. They are not part of activation. See [driver-patch.md](driver-patch.md) for NVIDIA's module and [Install details](#install-details) for the livepatch module.

Activation also tests each unselected GPU that NVIDIA's driver binds ([Releasing a GPU that NVIDIA's driver cannot start](#releasing-a-gpu-that-nvidias-driver-cannot-start)). It does so right after its last load of `nvidia` and before it loads `nvidia_vgpu_vfio`. A host with the console handoff unloads `nvidia` and loads it again before that, and nothing unloads `nvidia` after the test.
The test open of a card that NVIDIA's driver cannot start leaves one object allocated in NVIDIA's driver, once per boot. It shows only if `nvidia` is unloaded later in the same boot: the unload then logs a kernel `BUG` or `WARNING` and taints the kernel. An `rmmod nvidia` by hand, or a second console handoff, does that.

`geforce-sriov-livepatch.service` sets `TimeoutStartSec=300`. The Proxmox cap keeper service has no explicit start timeout.

`install` sets `TimeoutStartSec` for `geforce-sriov-activate.service` to cover both its driver-loading step and activation, and writes the same bound into `geforce-sriov-activate-finish.service`. The calculation adds the fixed, per-card and per-VF limits for waits, writes and subprocesses. It uses the largest configured VF count for every selected card in the calculation. The fixed part includes two 15 s waits for GPU holders. The installer adds 10%, rounds up to whole seconds and applies a 900 s minimum.

| Selected cards | VFs per card used in the calculation | Timeout (s) |
|---:|---:|---:|
| 0 | Not applicable | 2657 |
| 1 | 1 | 3493 |
| 1 | 4 | 3806 |
| 8 | 4 | 11853 |
| 32 | 4 | 39441 |

These values are timeout calculations, not supported hardware combinations or expected startup times. Activation uses its own step limits and also asks systemd for more time before bounded steps by sending `EXTEND_TIMEOUT_USEC` over `$NOTIFY_SOCKET`, with a 30 s margin. The configured start timeout does not rely on systemd honoring these requests for a oneshot service.

`install` updates the timeout when the selection or VF count changes. If you change the selection or count from the installed copy of the CLI, it leaves a manually edited unit alone.

Activation runs in five phases:

1. A read-only preflight checks these:
   - the activation lock, the selection, the driver and build identity, the clients of each GPU, the display plan and the resource fit of every selected card;
   - that the card at each selected address is the card that was recorded. A mismatch stops the run before anything is written. `livepatch` makes the same check before it loads `geforce_sriov`.

   If any selected card has a laptop row and the config lacks `d3cold=off`, activation refuses the entire run. It does this before waking a GPU or writing anything, with exit 3.
   The refusal includes the `install` command needed to record D3cold consent ([Consent](laptops.md#consent)).
   A refusal changes nothing, and `--dry-run` stops here and prints the plan.
2. Quiesce: it stops the display manager only after a yes on a terminal or with `--stop-display-manager`, then writes the activation lock and `/run/geforce-sriov/activating`. The boot unit does not stop the display manager. It starts the display manager again on every exit path. When the lock stays set, the unit skips the start, `activate` says so, and the console stays dark until `activate --clear-lock` after a power cycle.
3. Power and reveal:
   - it wakes the cards and loads the livepatch (it reuses the loaded livepatch when its parameters are exactly the configured ones);
   - it hands the firmware framebuffer of a boot display GPU over to the display modules, or, with the host display off, releases it when the card is to be removed;
   - it loads `nvidia`, and with the host console also `nvidia_modeset` and then `nvidia_drm`.
4. Empty-bus resize, for each card that shows no SR-IOV or has no VF BAR assigned: it removes the card, rescans its bus once, and verifies what came back.
5. Enable and finish: activation enables the VFs, writes the vGPU type table and starts the vGPU daemons in the order required by the driver. At boot the daemons are started by systemd between the two units. It sets and reads back VF power and any types it is responsible for before reporting readiness. See [activate and the VF power gate](#activate-and-the-vf-power-gate).

Phase 3 wakes a card that has a laptop row or whose `power/runtime_status` reads `suspended`.
It sets `power/control` to `on` on the card and the bridge above it, and reads the bridge setting back before it goes on.
On laptop rows only, it also writes `0` to the card's `d3cold_allowed`.
If a write does not finish or a card does not answer, activation gives back what it changed.

Phase 4 removes a card only when all of these hold:

- It is function `.0`, an NVIDIA display controller in the device table ([Supported cards](devices.md)).
- It is bound to `nvidia` or to no driver.
  Its slot holds no other bound function, except its own HDMI audio on `snd_hda_intel`. Activation unbinds the audio function first.
- No VFs exist on its bus and no other device shares the bus.
- Its parent is a PCI bridge with a `pci_bus/<bus>/rescan` file and a readable `power/control`.
- BAR0 is assigned.
- The VF BARs fit the bridge windows above it ([PCI resources](#pci-resources)).

Removal then runs in this order:

1. Activation holds the bridge awake, because a bridge that runtime-suspends during the rescan loses the card.
2. It unbinds the card's own HDMI audio function.
3. It updates the activation lock to the step, `remove-rescan:<BDF>`.
4. It removes a PF bound to `nvidia` only after NVIDIA's `unbindLock` is granted. The driver grants it only while no program holds the GPU.
   A GPU with KMS skips the lock, because its own display modules hold it.
5. With SIGINT, SIGTERM, SIGHUP and SIGQUIT blocked, it removes the card's other functions, then the card itself. Each removal has a bounded wait.
6. The bus must be empty.
   Activation then writes the bridge's `rescan` once and does not retry it.
   It does not use the global `/sys/bus/pci/rescan`, and it removes no other device. It refuses a bus shared with another device.
7. Activation waits for the card to return with the same vendor and device ID and for `sriov_totalvfs` to appear.
   On a laptop row, it writes `0` to the card's `d3cold_allowed` again.
   During the rescan, the kernel may log messages that a VF BAR cannot be assigned before the layout settles. Only the final state counts.
8. It checks what the card now offers:
   - `sriov_totalvfs` must be between 1 and the card's VF count.
   - BAR0 and at least one VF BAR must be assigned. Otherwise enabling VFs fails because the MMIO resources for SR-IOV are insufficient. See [PCI resources](#pci-resources).
   - With `msix` on, the MSI-X capability must be linked.
   - With `ari` on and a bridge that supports ARI Forwarding, `ari_enabled` reads 1. Otherwise activation prints a note and goes on.

A card that does not come back follows the rule in [recovery.md](recovery.md#the-one-rule): a cold power cycle and no second rescan. A cold power cycle means powering the machine fully off and on, not a reboot.
Activation exits 5 and leaves the activation lock set.

When a selected card has no VFs, phase 5 runs NVIDIA's `sriov-manage -e` for it, with `nvidia` already bound to it.
A program that polls the GPU, such as an `nvidia-smi` loop, holds it for a moment, and `sriov-manage` then fails because it cannot obtain the `unbindLock`, before it changes anything.
When a run fails and leaves the card on `nvidia` with no VF, activation pauses 300 ms and runs it again, for up to 30 s from the first run. Only when every run failed does it name the holder and stop.
`sriov-manage` is NVIDIA's own script and the only VF enable method NVIDIA supports.
It needs `lspci` and `setpci`.
While it runs, it:

- may stop `nvidia-xid-logd` briefly;
- moves the card through `pci-pf-stub` while it sets the VF count;
- rebinds the card to `nvidia` and binds the slot's other functions to `nvidia`;
- runs `nvidia-smi -pm 1`.

Its exit status is not reliable, so the CLI checks that every VF came up bound to `nvidia`.
The CLI does not write the VF count to `sriov_numvfs` directly, because `sriov-manage` also moves the card through `pci-pf-stub` and binds the functions.
The count cannot exceed the presented one, the cap of the card. On an Ada card without host use, each VF has NVIDIA's fixed slot, sized from the type's count, not the VF count ([VM video memory](ada.md#vm-video-memory)).

The vGPU daemons start only after the VFs exist, in the order given in [First boot](getting-started.md#first-boot).
At boot systemd starts them once, between the two activate units. `activate` run by hand restarts them ([activate and the VF power gate](#activate-and-the-vf-power-gate)).

`sriov-manage -e` also offers every other function on the card's bus to `nvidia` and so unbinds the card's HDMI audio, which `nvidia` refuses. Right after the enable, activation gives each NVIDIA audio function that had a driver before the enable and has none now back through the kernel's generic probe (`echo <BDF> > /sys/bus/pci/drivers_probe`), which binds `snd_hda_intel` again. A function that had no driver before stays without one.

### Releasing a GPU that NVIDIA's driver cannot start

NVIDIA's driver binds every NVIDIA GPU that no other driver holds, including a GPU it cannot run. Every program that opens such a card gets an error, and the kernel log gets a failed-initialization entry (`RmInitAdapter`) each time. See [A GPU that NVIDIA's driver cannot start](host.md#a-gpu-that-nvidias-driver-cannot-start) for what you see and how to undo a release.

`activate` tests each unselected card that `nvidia` bound, unless one of the cases below applies. At boot, this is the second command of `geforce-sriov-activate.service`. A run by hand tests the card too, once per boot. The boot display GPU is tested like any other card. The test opens the card's device node once, as `nvidia-smi` does. If the node is missing, it makes it with `nvidia-modprobe -c MINOR`.

```mermaid
flowchart TD
    T["Open the card's device node"] --> R{"Open fails with an input/output error?"}
    R -->|No| L["Leave the card on nvidia"]
    R -->|Yes| U{"Driver grants unbindLock?"}
    U -->|No| L
    U -->|Yes| O["Write geforce-sriov-released to driver_override"]
    O --> B["Unbind the card from nvidia"]
    B --> D["Remove the device node"]
```

When the open fails with an input/output error, NVIDIA's driver cannot start the card. geforce-sriov then releases the card in four steps:

1. It asks the driver for `unbindLock`. The driver grants it only while no program holds the card.
2. It writes `geforce-sriov-released` to the card's `driver_override`. No driver is named that, so no driver can bind the card.
3. It unbinds the card from `nvidia`.
4. It removes the device node.

The kernel log gets one refusal for the card per boot. The journal of `geforce-sriov-activate.service` gets one line that names the card's address and device ID, the node that failed to open, and the `driver_override` value now set.
The step binds no other driver. It does not remove, rescan or reset the card, and it does not change the exit status of activation or touch a selected card.
The `driver_override` lasts until the machine is powered off or restarted. The next boot tests the card again.

geforce-sriov leaves a card alone, and writes one journal line that gives the reason, in these cases:

- another driver holds the card, or the card has a `driver_override`;
- the card is in the device table, such as an Ampere, Ada or Blackwell card you did not select. NVIDIA's driver can run it, so it stays on `nvidia`;
- NVIDIA's driver gives the card no device number;
- the open of the device node succeeds, fails with another error, or does not finish within 30 seconds;
- `nvidia-modprobe` is missing or does not make the node;
- the driver does not grant `unbindLock`, because a program holds the card;
- a write to NVIDIA's driver for this or an earlier card does not finish, or the `driver_override` write or the unbind fails;
- a VF exists on the host, because an unbind would put the power management of its VFs back to `auto`;
- `nvidia_vgpu_vfio` is loaded;
- the card was tested earlier in this boot, as in a second `activate` after one that stopped;
- the step has used its 120 seconds.

The test open of a card that NVIDIA's driver cannot start leaves one object allocated in NVIDIA's driver, once per boot. See the start of [What activation does](#what-activation-does) for when that shows.

## retype VF

`sudo geforce-sriov retype VF` is for one VF whose guest cannot attach the GPU ("Cannot attach gpu") or fails to initialize it (RmInitAdapter status `0x22:0x65`). It is a hidden command: `geforce-sriov --help-all` lists it. With the VM stopped and `nvidia-vgpu-mgr` running, it writes `0` to the VF's `nvidia/current_vgpu_type`, then writes and reads back the VF's planned type. It sets `power/control` to `on` and reapplies any configured frame-rate cap. Start the VM again afterward.
It refuses, and writes nothing, in these cases:

- an activation is running or did not finish (the activation lock or the activating record is set);
- the address is not a VF of a selected card;
- a running VM holds the VF (the same reader as `vm list`);
- `nvidia-vgpu-mgr` is not running, because no type is written while the manager is stopped;
- the card gives that VF no type, because the card holds fewer instances of its type than it has VFs.

On Proxmox VE, `geforce-sriov-retype.path` watches `/run/qemu-server` and runs `geforce-sriov retype` without a VF address. This is the frame-rate cap keeper. Activation starts the watch only while a selected GPU has `frame_rate_cap.ADDRESS=off`, and stops it otherwise. After a VM stops on a keeper card, the keeper restores the type named by `mdev=` and reapplies the cap. It skips VFs held by running VMs or reserved for a VM that is starting. Proxmox sees the requested type already set at the next start, so it leaves the cap in place. The VF holds its type's memory while the VM is stopped. See [Frame-rate cap](configuration.md#frame-rate-cap).

## When a change needs a reboot

Some changes cannot take effect while the machine runs. Each such change applies at the next reboot, and `status` and `setup` say that it applies after a reboot and why. A reboot is enough: the boot units bring the GPUs up. A change needs a power cycle in these cases: a GPU left the bus, an activation left a card that did not come back, the generic `vfio-pci` driver took a VF, or the console of the boot display GPU changed.

A change of vGPU type or frame-rate cap needs `activate`, not a reboot. A VF held by a running VM keeps its value until the VM stops and `activate` runs again. On Proxmox, the VM's `mdev=` field must also name the desired type.
A table that changed because a GPU or its memory did takes effect at the next boot, or at a reload of NVIDIA's module with no VFs and no VMs. NVIDIA's driver keeps the vGPU types it registered first after its module loaded, so a restart of `nvidia-vgpud` does not apply it ([The vGPU type table](#the-vgpu-type-table)).
A change of a GPU's scheduler is written as NVIDIA's registry value `RmPVMRL` for that GPU, which NVIDIA's driver reads when its module loads, so the next boot applies it. On a running host `activate` reads the policy NVIDIA reports now (`nvidia-smi vgpu -i ADDRESS -ss`). When it differs from the config and no VF of the GPU has a vGPU type, `activate` sets it with `nvidia-smi vgpu set-scheduler-state`, as NVIDIA changes it only while no vGPU exists on the GPU, and reads it back. It says the change is applied now only when the read-back policy is the config's. Otherwise it says the change takes effect at the next boot, with the reason, and still exits 0. See [Choosing the vGPU scheduler](configuration.md#choosing-the-vgpu-scheduler).

## Components

| Path in the tree | Installed as | What it is | License |
|---|---|---|---|
| `src/` | `<prefix>/bin/geforce-sriov` | CLI: setup, inspection, activation, VM changes, uninstall | MIT |
| `kernel/geforce_sriov.c` | DKMS `geforce-sriov/0.5.0` in `/usr/src/geforce-sriov-0.5.0/` | Livepatch module, loaded only when a selected card needs it | GPL-2.0-only OR MIT |
| `hook/` | `<prefix>/lib/geforce-sriov/libgeforce_sriov.so` | `LD_PRELOAD` identity hook for `nvidia-vgpud` only | MIT |
| `driver/` | `<prefix>/bin/geforce-sriov-patch` | Patcher for `nv-kernel.o_binary` and the vGPU plugin | MIT |
| `scripts/geforce-sriov-driver.sh`, `scripts/gs-driver-*.sh`, `scripts/gs-driver-versions.tbl` | `<prefix>/bin/geforce-sriov-driver`, `<prefix>/bin/gs-driver-*.sh` | The driver step and its libraries. The version table is built into the CLI | MIT |
| `driver-patches/` | `<prefix>/bin/driver-patches/` | Source patches of the host console build | MIT |
| `scripts/geforce-sriov-kernel-hook.sh`, `geforce-sriov-apt.conf`, `geforce-sriov-kernel-install.install`, `geforce-sriov-pacman.hook` | See [Kernel hook](#kernel-hook) | Rebuild NVIDIA's module for a new kernel | MIT |
| `systemd/geforce-sriov-livepatch.service.in` | `/etc/systemd/system/` | Loads the livepatch before udev | MIT |
| `systemd/geforce-sriov-activate.service.in` | `/etc/systemd/system/` | Loads NVIDIA's driver after udev and enables the VFs of the selected GPUs, before NVIDIA's vGPU daemons | MIT |
| `systemd/geforce-sriov-activate-finish.service.in` | `/etc/systemd/system/` | Finishes the activation after NVIDIA's vGPU daemons: display modules, VF types and power | MIT |
| Written by `install` and by a cap change from the installed copy (no template): `geforce-sriov-retype.path`, `geforce-sriov-retype.service` | `/etc/systemd/system/`, Proxmox VE only, and only while a selected GPU has `frame_rate_cap.ADDRESS=off` | Restore the type and cap after a VM stops on a keeper card. A cap change that removes the last keeper card removes both files | MIT |
| `systemd/nvidia-vgpud.service.d/geforce-sriov.conf.in` | `nvidia-vgpud.service.d/geforce-sriov.conf` | Keeps `nvidia-vgpud` from starting on a boot with `geforce_sriov.skip`, checks VF readiness before starting it, loads the identity hook, and reads the environment file that points the daemon at the filtered vGPU type table | MIT |
| `systemd/geforce-sriov-display-manager.conf.in` | `display-manager.service.d/geforce-sriov.conf` | When a selected GPU drives the host desktop, orders the display manager after activation, skips its start while the activation lock exists, and stops its restarts after 5 starts in 2 minutes | MIT |
| `systemd/geforce-sriov-vm-autostart.conf.in` | `libvirt-guests.service.d/`, `pve-guests.service.d/` | Logs VF readiness at VM autostart without blocking it (the finish unit orders autostart after activation) | MIT |
| `config/config.example` | `<prefix>/share/geforce-sriov/` | Example config | MIT |
| `guest-tools/` | `geforce-sriov-guest-tools-0.5.0.iso` in the release tarball, `<prefix>/share/geforce-sriov/` and the ISO storage | [Guest tools](#guest-tools) | MIT |

## The kernel module

The kernel module `geforce_sriov` is a livepatch that replaces three of the kernel's PCI functions: `pci_find_ext_capability()`, `pci_read_config_word()` and `pci_write_config_word()`. The kernel then sees SR-IOV on the cards you choose.
The module acts only on the functions named in its parameters: `bdfs` lists Ampere and Ada cards, and `blackwell_bdfs` lists Blackwell cards. A card is in one list only, at least one list must name a card, and the load refuses a card that is in the wrong list.
The CLI sets the switches from the config's `on`/`off` values, as `0`/`1`. It passes `vfs=N` when the config sets a count or when the default count is lowered to what the card's vGPU type fits. It passes `pf_vfs` when the cards of one list have different counts.

The cards differ in where the SR-IOV capability sits and in what the board reports, so the module does different work for each group:

| | Ampere and Ada | Blackwell |
|---|---|---|
| Capabilities | SR-IOV (config offset `0xBCC`) and ARI (`0xC14`) sit outside the extended capability chain, and bit 29 of config `0x41C` unlinks MSI-X | SR-IOV, ARI and MSI-X are in the standard chain |
| What the module does | Reveals SR-IOV. With `ari=1` (default), presents ARI. With `msix=1` (default), relinks MSI-X | Reveals and relinks nothing, and leaves ARI and MSI-X alone |
| TotalVFs that the board reports | Ampere: 16. Ada: 1 on the GeForce cards, the AD104 workstation cards and the RTX 2000 Ada Laptop, and 16 on the RTX 2000 and 2000E Ada desktop card | Can be as low as 1 (1 on the RTX 5060 Ti) |
| TotalVFs that the kernel is shown | The card's VF count (default 4), never above 4. An Ada board that reports exactly 1 counts as 4 | `blackwell_vfs` (2–16) when it is above the board's own value, otherwise the board's own value. It never raises 0 |
| Where the VFs land | Functions 4–7 of the card's slot | Free functions 1–7 of the slot, or up to function 31 when the card is function 0 behind a port that forwards ARI |

The board's TotalVFs is what the card's register reads. The module changes only what the kernel reads while it sets up SR-IOV. `lspci`, `setpci` and the sysfs `config` file still show the board's own values, and the kernel's `sriov_totalvfs` shows the presented count once the card has been removed and rescanned.
NVIDIA's driver follows the presented count by other routes. On Ada, it does not use these 16-bit reads and reads through a BAR0 mirror that no config accessor sees. On Ampere and Ada, its count of 4 comes from the VF-count revision of the host module, so NVIDIA's patched driver uses at most 4 VFs per card. On Blackwell, the two Blackwell VF count revisions make it keep the count of the build, the largest count of the selected Blackwell cards, up to 16.

For an Ampere or Ada card, the module does the following:

- It returns the hidden SR-IOV capability from `pci_find_ext_capability()`.
- It reports TotalVFs and InitialVFs as `vfs` (or the card's own count in `pf_vfs`), never more than the ceiling: the board's own TotalVFs, capped at 4. An Ada board that reports 1 gets the ceiling of 4. The range of `vfs` is 1–4, and the default is 4.
- With `ari=1` (the default), it presents the hidden ARI capability and turns on ARI Forwarding in the GPU's immediate upstream bridge when the bridge supports it. The capability is at `0xC14` and is presented only if its Next Function Number is non-zero.
  - ARI decoding in the GPU hardware does not work. This is why an Ampere or Ada card presents at most 4 VFs, with or without ARI.
  - ARI Forwarding stays off when the kernel scans every slot below a port, with `pci=pcie_scan_all` or a platform quirk. The card's 3-bit function decode would answer device numbers of 1 and above as alias devices.
- With `msix=1` (the default), it clears config `0x41C` bit 29 so the MSI-X capability of the PF is linked. The PF is the physical function, the card itself.
  A natively linked MSI-X is left alone.
  The bit is volatile. Any PF reset hides MSI-X again and stops PF interrupts until the next cold boot. PF resets include function-level reset, GPU reset and AER recovery.
  Use `msix=off` if you need PF resets.
- It checks where the VFs would land. Each must fall on a free function 1–7 of the PF's own slot.
  At load, the card's reported values are used.
  During the rescan, the kernel tries every count from `vfs` down to 1.
  - A bad layout at any count leaves that card with no SR-IOV, and so does a NumVFs register that does not read back. The kernel log names the VF layout and the requested count.
  - A passing check does not prove the card provides that many working VFs.
- It validates every listed card before patching anything. It refuses to load, with nothing patched, when:
  - a listed address is missing or not a table card;
  - the SR-IOV header does not match, or the hardware TotalVFs is 0;
  - the VF layout check fails (the kernel log gives the first VF offset and the stride).

A Blackwell card keeps its SR-IOV capability in the standard chain, so none of the above applies to it unless the CLI lists it in `blackwell_bdfs` and passes `blackwell_vfs`, a count it worked out for the host.
For such a card, the module does the following:

- It returns `blackwell_vfs` (or the card's own count in `pf_vfs`) for the TotalVFs and InitialVFs reads when the card's own value is smaller, and the card's own value otherwise. It does not raise a value of 0. It validates no capability header, because the chain is the card's own.
- It refuses to load, with nothing patched, when the address is not a Blackwell card, the card shows no SR-IOV capability, TotalVFs is 0, VFs are enabled, `blackwell_vfs` is not above the card's own TotalVFs, or `blackwell_vfs` VFs would not land on free functions of the card's bus: functions 1–7 of its slot, or up to function 31 when the card is function 0 and the port above it forwards ARI.
- It leaves ARI and MSI-X alone. A Blackwell card shows both itself, so the `ari` and `msix` switches do not change it.

The CLI passes the count when all of these hold:

- The card's VF count, yours or the default, is above the card's own TotalVFs.
- The VFs land on free functions of the card's bus, and the address space above the card holds them, or the window step grows it. This is the same assessment `activate` uses for every card, with the card's own BARs counted. When the room above a root port cannot be read, the rescan decides and the result is judged after it.
- The installed build carries the two Blackwell VF count revisions for at least that count (`blackwell_vfcount` in the build record). A count above 4 reaches the build too: the driver step and the patcher take counts up to 16. Otherwise `status` names the rebuild.

The kernel shows the count after the card is removed and rescanned, which activation does before NVIDIA's driver loads. If the card then shows another count, or a layout that does not fit, activation stops before it enables a VF.

The module's parameters are read-only (`0444`) once it is loaded, the lists and the counts alike.

- A loaded livepatch module stays in use, so `activate` does not unload it to change a count, and the CLI never writes these parameters. When the loaded module has other parameters than the config asks for, `activate` refuses with nothing changed and asks for a reboot.
- A changed VF count applies after a reboot, on every generation.

The module does not remove, rescan, reset or bind a device, and it has no device table that could autoload it.
The CLI removes and rescans the card once the livepatch is active. It holds the upstream bridge awake, because a bridge that runtime-suspends during the rescan loses the card. That one rescan of the emptied bus also grows the bridge window above a Blackwell card. The CLI reads the window before and after and sets the rescanned card's `power/control` to `on`. On every path, it gives the bridge's `power/control` back to what it was at the end of the run. If the grown window still does not hold the VFs, it refuses before it enables a VF. It does not remove a root port.
See [What activation does](#what-activation-does) for the step-by-step sequence.

## Requirements in detail

- x86_64 Linux 6.8 or later with `CONFIG_LIVEPATCH`, `CONFIG_PCI_IOV` and `pci_dev_is_disconnected()` exported in `<linux/pci.h>`. That export needs 6.9 or a stable backport.
  - Clang LTO (`CONFIG_LTO_CLANG`, full or thin) is refused at build time. The kernel's SR-IOV code may then use inlined copies of the config accessors the module replaces.
  - Also needed: kernel headers for the running kernel release, `dkms`, `systemd`, `pciutils`, a C compiler and `make`. Install them with your distribution's package manager. A live `install` refuses and names whichever of them is missing. `activate` refuses to create VFs without `lspci` and `setpci`.
- IOMMU enabled (for example `intel_iommu=on iommu=pt`).
- NVIDIA vGPU-KVM host driver, supporting every selected card. Either install it yourself, or let `setup` run NVIDIA's `.run` package from the vGPU software download (`--vgpu-bundle PATH`, `--accept-nvidia-license`). `install` rebuilds NVIDIA's proprietary module. See [NVIDIA's host driver package](#nvidias-host-driver-package).
  - Every R580 build is supported: 580.x host drivers, Linux guest drivers 580.x and Windows guest drivers 580.x to 582.x. See [Supported versions](getting-started.md#supported-versions) for the versions this release supports.
    - `install` refuses another major before it changes anything, and it refuses a 580.x build in which a patch site is not found exactly once. The message names the site. See [Supported inputs](driver-patch.md#supported-inputs).
    - With an Ada card selected, the code window of the Ada slot change, and with Ada host use that of the placement change, must also be found exactly once. With the host display on an Ada or Ampere boot display GPU, so must the code window of the display change ([The display change](#the-display-change)). Otherwise `install` stops. See [Ada VM placement](#ada-vm-placement).
    - The guest tools refuse a guest driver file in which a patch site is not found exactly once, and a guest driver version that has no row.
  - The hook acts on builds of the R580 major and passes other builds through unchanged. See [hook/README.md](../hook/README.md).
  - `nvidia-vgpud.service` and `nvidia-vgpu-mgr.service` must exist. `install --dry-run` and `status` warn when either is missing.
  - The module needs the host-object revisions and the GPU firmware off (`NVreg_EnableGpuFirmware=0`). An Ada card also needs the Ada slot revision, and the Ada placement revision when the host uses it ([Ada VM placement](#ada-vm-placement)).
- Select every card you will use in `bdfs`. Loading `nvidia` binds every NVIDIA card on the host that no other driver holds. See [NVIDIA GPUs that are not selected](host.md#nvidia-gpus-that-are-not-selected).
- Each selected GPU:
  - is function 0 with a PCI bridge directly above it;
  - shares its bus with no other device;
  - does not already present SR-IOV, from another livepatch or a patched kernel;
  - is not bound to a driver other than `nvidia` when activation starts.
- The boot display device is handled inside activation. Its console is handed to NVIDIA's display modules, and it is refused unless the installed build has them. See [The boot display GPU](#the-boot-display-gpu).
- `nvidia` must not load from `modules-load.d`, `/etc/modules` or the initramfs, because it then binds the card before the livepatch loads. `status` warns when it finds it there. It does not inspect built initramfs images.
- Enough bridge window space for BAR0 and the VF BARs ([PCI resources](#pci-resources)).
- `/var/lib` and the install prefix on the root filesystem or on a volume the initramfs activates. The boot unit runs before `systemd-udevd`, so a filesystem that needs udev would make it wait forever.

## Install details

`setup` runs `install` as its install step. `install` is a hidden command: `geforce-sriov --help-all` lists it.
A live install copies the binaries to `--prefix` (default `/usr/local`), the hook to `$PREFIX/lib/geforce-sriov/` and the module source to `/usr/src/geforce-sriov-0.5.0/`. It then runs `dkms add/build/install` and installs the boot units.
`install` writes:

- in `/var/lib/geforce-sriov/`: `installed-files` with every file it recorded, `format` with the version stamp, and `selection` with the identity of each selected card;
- the kernel hooks `/etc/kernel/postinst.d/geforce-sriov` and `/etc/kernel/header_postinst.d/geforce-sriov`, for each of those directories that exists;
- when `/etc/kernel/postinst.d` and `/etc/apt/apt.conf.d` both exist, the apt snippet `/etc/apt/apt.conf.d/99geforce-sriov`, which runs the hook with `--retry` after dpkg;
- on a `kernel-install` host without `/etc/kernel/postinst.d`, the plugin `/etc/kernel/install.d/90-geforce-sriov.install`;
- on a pacman host, the hook `/etc/pacman.d/hooks/90-geforce-sriov.hook`, which runs the hook script with `--retry`;
- for those last two hosts, the hook script `geforce-sriov-kernel-hook` beside the program;
- the applicable modprobe files listed under [Files on disk](#files-on-disk).

The driver step writes `driver-build` and `inputs/` in `/var/lib/geforce-sriov/`. It also handles `geforce-sriov-nvidia.conf`. `install` writes `driver-step.log`, the extraction `nvidia/<version>/` of the host driver package and the manifest. `--skip-driver` skips the driver step. `install` itself writes `geforce-sriov-registry.conf` for a Blackwell card or a card on equal share or fixed share (`scheduler=` or `scheduler.ADDRESS=`), with or without `--skip-driver`.
The kernel hook creates `kernel-hook-logs/` and `kernel-hook-failed/` in `/var/lib/geforce-sriov/` when it first runs ([Kernel hook](#kernel-hook)).

A rerun of the same version builds it with DKMS as a trial first.
If another version of `geforce-sriov` is registered, `install` refuses until that version's own `uninstall` has run. The refusal exits 3 and writes nothing.
The refusal looks only at files, the DKMS registration and the boot units. The message also tells you to reboot the machine before installing again. See [Another version installed](upgrade-uninstall.md#another-version-installed).
Every file is recorded with its SHA-256 in `/var/lib/geforce-sriov/installed-files`. A rerun leaves identical files alone and reports them as unchanged.

- It judges the VF count of every selected card, before it writes anything:
  - An Ampere or Ada card presents at most 4 VFs, because its GPU does not decode ARI function numbers. A `vfs` or `vfs.ADDRESS` above 4 for such a card is refused, and the message names ARI.
  - A Blackwell card presents up to 16 VFs, as many as its slot, its bus with ARI and the bridge window above it allow. A count you set above that is refused, and the message names the count that fits.
  - A count you set above the instances of the card's vGPU type that its memory holds is refused, and the message names the count that fits. See [Default VF count](#default-vf-count).

  See [Limits and validation](configuration.md#limits-and-validation).
- It warns for an activation lock left by an unfinished activation.
- Without `--device`, nothing is selected and the units are not enabled.
  `setup` selects the card itself when exactly one card is eligible.
- It refuses (exit 3) an existing `/etc/geforce-sriov/config` it did not write. Edit it yourself or remove it. It also refuses a `DESTDIR` with a symlink in its path.
  It stops (exit 1) rather than overwrite any other existing file it does not own.
  `--prefix` may contain only letters, digits and `/._+-`.
- Once it has written anything, a failure or a refusal exits 1, not 3.
  Exit 3 means nothing changed.

Unless `--skip-driver` is given, a live install then runs the driver step ([What install does](driver-patch.md#what-install-does)).
The steps below are the driver step, which patches NVIDIA's proprietary object.

- It admits any host object and vGPU plugin of the R580 major in which it finds the code window of each revision exactly once. It records no digest of a build and compares none.
  A file whose windows are missing is refused before the first write, with exit 3. The reason names the missing window. See [Supported inputs](driver-patch.md#supported-inputs).
  The patch tool prints the SHA-256 of each input and output, and the step checks that each stage starts from the output of the stage before it.
- It also refuses before the first write when the module, the kernel headers, a tool or the plugin is missing, or when the `.text` of a module cannot be read.
- After the build, it checks the module.
  It compares the build by `.text` with the installed stock module.
  The differing bytes must be exactly the patch sites with exactly the patched bytes.
  Each revision names the function of NVIDIA's code that holds its site and the offset inside it, and the step finds the function in the built module's symbol table.
  Every build has the site of the type table acceptance change. A build with an Ada card selected adds the site of the Ada slot change, and the site of the Ada placement change when an Ada card has host use. A build with a Blackwell card selected adds the two sites of the Blackwell VF count. A build that carries the display change adds the five call bytes of its site.
  Any other difference, or `.text` sections of different sizes, refuses (exit 3) and names the first unexpected offset.
  A host console build whose `nvidia.ko` carries the client-accept source patch is not compared by `.text`, because that patch moves the code on purpose.
  The step checks instead that the built `.text` holds the patched byte at every patch site, and refuses (exit 3) otherwise.
- Identical `.text` means the installed module already is this build.
  The step writes the record of the build for this kernel and exits 0 when all of these hold:
  - the modprobe option is in place;
  - the plugin copy of this host is in place: it carries the OpenGL change;
  - this kernel's backup of the stock module differs from the build at exactly the patch sites.
  It replaces a record that is missing or names another kernel or module. That record names the digest of the plugin copy in place.
  Otherwise it refuses (exit 3) and asks you to reinstall the stock module first. It names `setup --skip-driver`, which keeps the installed module as it is.
- A rerun on a host already installed for this kernel changes nothing when the plugin copy of this host is in place and `libnvidia-vgpu.so` points at it. Otherwise it makes the plugin copy again and points `libnvidia-vgpu.so` at it.
- Before it installs or rebuilds anything, the step refuses while another regular `libnvidia-vgpu.so.*` file sits next to NVIDIA's plugin, and names each one. NVIDIA's plugin, the patched plugin copy and its `.new` file are not counted. `ldconfig` owns the link `libnvidia-vgpu.so` and would point it at such a file.
- When the installed module is NVIDIA's open module (license `Dual MIT/GPL`), the step refuses before writing. Install NVIDIA's vGPU host package again with `--kernel-module-type=proprietary`.
- A failure after the first write restores what it replaced.
  `geforce-sriov-driver --dry-run` prints the planned commands, including the `.text` comparison, and builds nothing.
- `geforce-sriov-driver --restore` and `uninstall` act on the backup only when the installed module is ours.
  A module with another build-id is not ours, so `--restore` removes the older backup and its record and succeeds.
  The recorded build-id with other bytes, such as a signed copy, stays, and `uninstall` exits 1.
  `install` after NVIDIA's package replaced `nvidia.ko` takes the module found as the new backup.

Only after the driver step succeeds, or with `--skip-driver`, does `install` write the `nvidia-vgpud` drop-in and `/etc/geforce-sriov/config`.
The config holds `bdfs=` and the feature keys `ari`, `msix`, `display`, `host_cuda` and `host_desktop`. It also holds `vfs=N` with `--vfs N`, the per-card keys of `--vfs ADDRESS=N`, `--type ADDRESS=N`, `--vf-types` and `--frame-rate-cap`, `scheduler=` and `scheduler.ADDRESS=` with `--scheduler`, and `d3cold=off` with `--disable-d3cold`. See [Configuration file](configuration.md#configuration-file).
Then `install` enables the units for the next boot without starting them.
`install --device` keeps every other key of the config, `d3cold=off` included.
On a host that is set up, the installed copy's `install` takes from a person only `--device ADDRESS...` (optionally with `--disable-d3cold` or `--display=off`, the forms the selection refusals print) or `--guest-tools-iso FILE` alone. It refuses every other change and prints `To change settings, run: sudo geforce-sriov setup`.

See [What setup finds and fetches](configuration.md#what-setup-finds-and-fetches) for `--vgpu-bundle PATH` and `--accept-nvidia-license`, and [Consent](laptops.md#consent) for `--disable-d3cold`.

To stage into a directory instead, with nothing changed outside it:

```sh
DESTDIR=/tmp/stage ./geforce-sriov install --prefix /usr --device 0000:01:00.0
```

`setup` refuses `DESTDIR` and points at `make install DESTDIR=DIR`, which runs this staging.
Staging records `--device` addresses unchecked and checks no devices. It rejects `--config` and `--sysfs-root` (as every command that changes the host does), and `--vgpu-bundle` and `--guest-tools-iso`, which act on the live system, with exit 2. The target host is told to run `geforce-sriov install --dry-run`.

### NVIDIA's host driver package

NVIDIA's proprietary kernel module runs with the GPU System Processor (GSP) off ([Changes to NVIDIA's files](#changes-to-nvidias-files)):

- The driver step writes `/etc/modprobe.d/geforce-sriov-nvidia.conf` with `options nvidia NVreg_EnableGpuFirmware=0`. It writes nothing when another `options nvidia` line already sets `0`, and it refuses (exit 3) when one sets another value.
- `activate` refuses (exit 3) while the loaded driver does not report `EnableGpuFirmware: 0`.
- NVIDIA's open kernel module (license `Dual MIT/GPL`) is never built. The driver step refuses it, and `install` unloads an idle loaded one so that NVIDIA's installer can replace it.

With the host driver package that `setup` takes from the vGPU software download, `install` handles NVIDIA's package:

1. It reads the version from the package, and refuses another major than R580.
2. It refuses before any change when another NVIDIA driver or a distribution `nvidia*` package is installed. It refuses only when a graphical session uses an NVIDIA GPU: a process holds the DRM card node (`/dev/dri/card*`) or the framebuffer (`/dev/fb*`) of a GPU that is bound to `nvidia` or has NVIDIA's vendor ID, or a known X server or Wayland compositor holds an NVIDIA device node (`/dev/nvidia*`, NVIDIA's X driver without KMS). A running display manager with such a session is refused unless `--stop-display-manager` is given; a session that no display manager unit owns, such as a Wayland compositor or `startx` run from a console, is refused with its process named. End that session, then run `install` again. A desktop on an iGPU or a server BMC, a display manager without a session on an NVIDIA GPU, the firmware framebuffer (simpledrm, efifb), plymouth, `getty`, NVIDIA's daemons, CUDA programs, transcoders and VMs are no reason to refuse, and install stops nothing for them.
3. It copies the package to a file that only root can change, extracts it to `/var/lib/geforce-sriov/nvidia/<version>/` and finds every patch site in the extraction. A missing site stops the run here, before NVIDIA's installer runs.
4. It refuses while `nouveau`, `nova_core` or `nova` is loaded.
5. With `--accept-nvidia-license`, or a yes in `setup`, it runs `sh <package> --silent --dkms --skip-module-load --kernel-module-type=proprietary --no-x-check`. `--no-x-check` turns off the installer's own check, which refuses any X server, also one on another GPU; step 2 has refused a session on an NVIDIA GPU. Without consent it stops after the extraction and prints NVIDIA's command.

NVIDIA's installer is not run when NVIDIA's vGPU host software of that version is already installed with the proprietary module. `uninstall` never removes NVIDIA's driver: `nvidia-uninstall` does, with no VM running and no VFs (see [Files on disk](#files-on-disk)).

### Host CUDA libraries

A CUDA program needs `nvidia-uvm` in the kernel and NVIDIA's CUDA library in userspace. A program that uses NVENC or NVDEC, such as ffmpeg, also needs NVIDIA's video libraries.
NVIDIA's vGPU host package has none of them. The Linux driver package has them, in its own version. For the 580.159.01 host driver, that version is 580.159.03.
With `host_cuda=on`, `install` therefore installs these files from the Linux driver package, as far as the package has them. They are the compute and video files that NVIDIA's own installer installs by default:

| File | What it is for |
|---|---|
| `libcuda.so.<version>` | The CUDA driver library that every CUDA program loads |
| `libnvidia-ptxjitcompiler.so.<version>` | Loaded by `libcuda` when a program gives it a kernel as PTX |
| `libnvidia-nvvm.so.<version>`, `libnvidia-nvvm70.so.4` | Loaded by `libcuda` for NVVM IR and link-time optimization |
| `libnvidia-gpucomp.so.<version>` | Loaded by `libcuda` under exactly this name |
| `libcudadebugger.so.<version>` | Loaded by `libcuda` when a CUDA debugger attaches |
| `libnvcuvid.so.<version>` | NVDEC, the video decoder. ffmpeg opens it as `libnvcuvid.so.1` for `*_cuvid` and `-hwaccel cuda` |
| `libnvidia-encode.so.<version>` | NVENC, the video encoder. It loads `libnvcuvid`. ffmpeg opens it as `libnvidia-encode.so.1` for `h264_nvenc`, `hevc_nvenc` and `av1_nvenc` |
| `libnvoptix.so.<version>` | OptiX, the ray tracing engine. Programs that use OptiX, such as Blender's OptiX device, load it as `libnvoptix.so.1` |
| `libnvidia-rtcore.so.<version>` | The ray tracing core that `libnvoptix` loads |
| `/usr/share/nvidia/nvoptix.bin` | OptiX's data file. `libnvoptix` reads it from this folder |
| `libnvidia-opencl.so.<version>` | NVIDIA's OpenCL driver |
| `/etc/OpenCL/vendors/nvidia.icd` | Names `libnvidia-opencl.so.1` to the OpenCL loader |
| `libnvidia-opticalflow.so.<version>` | The Optical Flow library |
| `libnvidia-sandboxutils.so.<version>` | NVIDIA's sandbox utilities library |
| `libnvidia-pkcs11.so.<version>`, `libnvidia-pkcs11-openssl3.so.<version>` | Cryptography wrappers that NVIDIA uses for Confidential Computing |

- The libraries go where NVIDIA's installer puts them. The 64-bit folder is the first of `/usr/lib/x86_64-linux-gnu`, `/usr/lib64` and `/usr/lib` that `ldconfig -p` lists, else the first that exists. The 32-bit folder is `/usr/lib/i386-linux-gnu`, else `/usr/lib32`, and never `/usr/lib`. A host with neither gets no 32-bit files, and `install` says so, as NVIDIA's installer does. Neither folder is made. As NVIDIA's installer makes them, each library has the link the loader follows, such as `libcuda.so.1` or `libnvoptix.so.1`. `libcuda` also has the plain `libcuda.so` link.
- NVIDIA's programs `nvidia-cuda-mps-control`, `nvidia-cuda-mps-server` and `nvidia-persistenced` go into `/usr/bin`, with their manual pages. `nvidia-persistenced` is not started, as NVIDIA's installer leaves it. The activate unit is ordered before `nvidia-persistenced.service`, so a unit that you enable for it starts after activation.
- `nvoptix.bin` and `nvidia.icd` go where NVIDIA's installer puts them.
- A package that lacks one of them gets one warning naming it, and the rest is installed. Without `libnvidia-encode` and `libnvcuvid`, ffmpeg's NVENC encoders fail with `Cannot load libnvidia-encode.so.1`, and `-hwaccel cuda` decodes on the CPU instead.
- The set counts as complete only with every file in this table. When one is missing, the next `install` takes the set from the Linux driver package again and adds what is missing. `status` names the missing file until then.
- `install` runs `ldconfig` after it writes the libraries. No environment variable and no loader file are needed.
- <a id="files-in-the-way"></a>A file at one of these places that geforce-sriov did not install is set aside before it is replaced. `install` asks `dpkg-query -S` for its package. A file of a Debian package is diverted with `dpkg-divert --package geforce-sriov --rename` to `/var/lib/geforce-sriov/diverted/`, so that an upgrade of that package writes there and not over NVIDIA's file. Any other file, and every file on a host without dpkg, is moved to `/var/lib/geforce-sriov/backup/`. The manifest records each one, and `setup --host-cuda=off`, `setup --host-desktop=off` and `uninstall` put it back once its place is free.
- A file that NVIDIA's vGPU host package installed itself is never written. `install` reads the log of NVIDIA's installer, `/var/lib/nvidia/log`, and leaves out each file it lists, with one line for each.
- `install` and `status` ask `ldconfig -p` which `libcuda.so.1` programs get, and warn when it is another one.
- `libnvidia-ml`, which `nvidia-smi` uses, is **not** taken from the Linux driver package. The host package has its own, and that library checks the driver's version. The other files that are left out are listed in [Files that are not installed](#files-that-are-not-installed).
- Every file and link is in the install manifest with its digest or target. `uninstall` and `setup --host-cuda=off` remove each one while it is unchanged. `rebuild` leaves them alone, because they do not depend on the kernel.

NVIDIA's 32-bit CUDA and OpenCL libraries find no GPU in Blackwell guests ([Linux guest](vms.md#linux-guest)). Use 64-bit programs on a Blackwell card.

### Files that are not installed

Host CUDA and the host desktop together install the user-space files that NVIDIA's installer installs by default for their modules, 64-bit and 32-bit, except these:

| Files | Why they are left out |
|---|---|
| `libnvidia-ml` (NVML) and `nvidia-smi` | The vGPU host package installs its own, of the host driver's version, and NVML checks that version |
| `nvidia-debugdump`, `nvidia-modprobe`, `nvidia-bug-report.sh` | The vGPU host package installs its own |
| libglvnd (`libGL`, `libEGL`, `libGLX`, `libOpenGL`, `libGLdispatch`, `libGLES*`) and `libOpenCL` | They are loaders. The distribution has them, and they find NVIDIA's libraries through the vendor files above |
| GSP firmware | The host driver runs with GSP firmware off |
| The kernel modules | geforce-sriov builds and loads its own modules |
| `nvidia-gridd`, `libFlxCore`, `gridd.conf` | They are for vGPU licensing in a guest |
| NGX's Wine DLLs | They are for Windows programs under Wine or Proton |
| `sandboxutils-filelist.json` | It lists NVIDIA's own install paths for container tools |
| NVIDIA's documentation | It is not needed to run the libraries |

### Kept inputs and `rebuild`

A host console or host CUDA build needs the Linux driver package. A host console build also needs NVIDIA's public kernel module source. A build for another kernel needs them again.
After a successful driver step, `install` therefore keeps them in `/var/lib/geforce-sriov/inputs/`. The directory is owned by root and not writable by group or others:

- `companion/<name>`: the Linux driver package, a file or a tree as it was given.
- `nvkms/<name>`: the public source, an archive or a tree.
- `index`: `key=value` lines with `nvidia_source` and, for each input, its path, kind (file or directory), declared version and where it came from. A file also has its SHA-256.
- The host kernel tree is kept by path only, and only while every file in it belongs to root and is not writable by group or others. It is NVIDIA's own `/usr/src/nvidia-<version>` or the extraction `install` keeps under `/var/lib/geforce-sriov/nvidia/`.

`install` without input options passes `--retained` to the driver step. A host console or host CUDA build is then made from the kept inputs, and `install --dry-run` and `setup` do not ask for an input that is kept.
`geforce-sriov rebuild [--kernel RELEASE]` runs the same driver step from the installed copy. That is `geforce-sriov-driver --retained --kernel <release>`, with the driver step's own flags `--display` or `--no-display` and `--host-cuda` or `--no-host-cuda` as the config selects.
The [kernel hook](#kernel-hook) runs `rebuild --kernel` for each new kernel.
`--kernel` builds for an installed kernel that is not running yet, so one reboot is enough after a kernel update.
The driver step refuses before its first change (exit 3) in four cases:

- a kept input is missing;
- its digest or declared version differs from what was kept;
- the index does not say whether an input is a file or a directory;
- a kept host tree now has a file that another user owns or that group or others can write to.

In each case, the message names the `setup` option (`--vgpu-bundle` or `--nvkms-source`) that keeps the input again.
`install` run from the installed copy refuses a change of settings and names `setup`. After a kernel update, run `sudo geforce-sriov rebuild`. The installed copy has `geforce-sriov-driver` beside it and no source tree.

The published record `driver-build` names one kernel.
The record of every other kernel is kept in `/var/lib/geforce-sriov/driver-builds/<kernel>`. It becomes the published record again when a run is for that kernel. So a rerun for a kernel whose build is installed finds its record and builds nothing, whichever kernel was built last.
The script does not copy an `nvidia.ko` that it built into `stock/<kernel>`. When the installed `nvidia.ko` is such a build and no backup of NVIDIA's own module exists, the run refuses before any change, because an uninstall would have nothing to put back.

### Kernel hook

The hook runs `geforce-sriov rebuild --kernel <release>` for each new kernel, under a 3600 s limit. It **never** fails the package manager: it always exits 0 and records a failure instead.

- No build record (for example after `setup --skip-driver`): it does nothing.
- No headers for the kernel: it writes `kernel-hook-failed/<release>` and logs to the journal.
- NVIDIA's own module for the kernel is missing: it runs `dkms autoinstall -k <release>` first, and records a failure when the module is still missing.
- Another geforce-sriov command holds the lock (exit 4): it tries again 5 times, 10 s apart. Under `--retry` it does not wait: the next apt run tries again.
- A success removes the failure note.

The apt snippet and the pacman hook run the script with `--retry`. It then builds every kernel that has headers, an image and no build. It tries again only the two failures of a missing input (headers, NVIDIA's own module). A kernel whose build failed for another reason is left to you: `status` lists each failed kernel and the `rebuild` command for it.

### Journaled commit of the driver build

`geforce-sriov-driver` is the script that does the driver build. It replaces several files at once: each built module, the plugin copy and its link, the modprobe file and the build record (`/var/lib/geforce-sriov/driver-build`).
A power loss or a `SIGKILL` can stop it between any two of them. The commit is therefore journaled, and the next run can tell what happened:

1. Everything the commit needs goes under `/var/lib/geforce-sriov` first and is synced. That is the built modules, the patched plugin, and a copy of each file as it is before the commit (`txn/`).
   These copies belong to this commit. The stock backups under `stock/` are a different set that holds NVIDIA's own files for `--restore`.
2. The journal `driver-build.gs-new` is written. It holds the record to publish and `journal_*` lines that name the staged files. From here on, the commit is recoverable.
3. Each file is installed under a temporary `.gs-new` name, synced and renamed, so an installed file is complete, old or new. The commit touches modules of the earlier build that this build drops last. Once it touches them, the commit can be finished and does not have to be undone.
4. The record is published last, and then the journal and `txn/` are removed.

A run that finds a journal first finishes that commit from the staged files. When a staged file is gone, it puts back the files as they were from the copies in `txn/`. The earlier record was not touched, so it describes that state again.
If a file is neither what the commit found nor what it built, someone else changed it since. In that case, or when a needed copy is missing, the run changes nothing, keeps the journal and stops. See [Symptoms](recovery.md#symptoms) for the message and the two ways out.
With `--dry-run`, the script only reports that an interrupted install exists.

## Identity per generation

| Generation | Presented as |
|---|---|
| Ampere | RTX A6000 (`10de:2230`) |
| Ada | RTX 6000 Ada (`10de:26b1`) |
| Blackwell | RTX PRO 6000 Blackwell Server Edition (`10de:2bb5`) |

`nvidia-vgpud` sees each selected card with the subsystem ID of its section of the type table: `0x1000` plus the card's memory in whole GiB ([The vGPU type table](#the-vgpu-type-table)). Until the card's memory is known, a Blackwell card is shown with `10de:204e`, which NVIDIA's table requires for its board, and an Ampere or Ada card keeps its board's own subsystem.

See [The identity hook](#the-identity-hook) for how the card is presented.

## The vGPU type table

NVIDIA's `vgpuConfig.xml` (`/usr/share/nvidia/vgpu/vgpuConfig.xml`) has one `<pgpu>` section per board, and each section lists the board's types as `<supportedVgpu>` entries. Each entry carries its own signature. A GPU is presented as the board of its generation ([Identity per generation](#identity-per-generation)), so it is offered that board's types, up to 48 GB on Ampere and Ada and up to 96 GB on Blackwell.

`setup`, `install` and `activate` write these files to `/var/lib/geforce-sriov`:

| File | What it holds |
|---|---|
| `vgpuConfig.xml` | NVIDIA's file with each section of a presented board that a selected GPU has replaced by one copy per memory size of those GPUs: the same bytes with the subsystem of that memory, without the `<supportedVgpu>` entries whose type does not fit it. Every other byte is NVIDIA's, in NVIDIA's order |
| `type-table` | The record: NVIDIA's file and its SHA-256, each section with its subsystem and the GPU and memory it is made for, each GPU with its section and the types it keeps and leaves out, each entry left out with its size and name, and each scaled section (`counts` lines). When the table cannot be generated, the record holds only NVIDIA's file and the cause with its fix (a `refused` line) |
| `vgpud-type-table.env` | `NV_VGPU_CFG_FILE=/var/lib/geforce-sriov/vgpuConfig.xml`, the variable the daemon reads its table path from, and for each selected GPU with a section of its memory `GEFORCE_SRIOV_SUBSYSTEM_<address>=0x<subsystem>` (for example `GEFORCE_SRIOV_SUBSYSTEM_0000_01_00_0=0x100C`), the subsystem the identity hook shows the daemon for that GPU |

The package's drop-in `nvidia-vgpud.service.d/geforce-sriov.conf` reads the environment file with `EnvironmentFile=-`, so the variables are set only while the file exists. The table, its record and the environment file are written in one step, from one reading of each GPU's memory, before `nvidia-vgpud` starts. With no GPU selected, the three files are removed, the daemon reads NVIDIA's own file and the hook shows each GPU with its board's own subsystem. `uninstall` removes them too.

The rule:

- A section is copied only for a presented board that a selected GPU has. The sections of other boards stay as NVIDIA wrote them.
- One section per memory size. NVIDIA's daemon picks a GPU's section by the device and subsystem IDs the GPU reports, so the hook in `nvidia-vgpud` shows each GPU with the subsystem `0x1000` plus its memory in whole GiB (`memory.total` rounded up, as everywhere in the package): `0x100C` for a 12 GB Ada, `0x1010` for a 16 GB Blackwell. The section of the board is replaced by one copy per such subsystem among the selected GPUs, in the order of the GPUs. Two GPUs with the same memory share a copy; a GPU with other memory, also one of the same model with more memory fitted, gets its own, with its own types and counts. The value depends on the memory only, so it is the same at every boot. `nvidia-smi`, CUDA and the X driver read the real card; only `nvidia-vgpud` sees the value.
- A type stays in a section when it fits that memory, by the fit rule the package uses for its type list: its `profileSize` is at most `memory.total` rounded up to whole GiB.
- The memory is read now with `nvidia-smi --query-gpu=pci.bus_id,memory.total`. No earlier reading stands in for it.
- The counts: each kept entry gets the section's memory rounded up to whole GiB, divided by the larger of the type's size (`<profileSize>`) and its frame buffer plus reservation plus GSP heap (`<framebuffer>` + `<fbReservation>` + `<gspHeapSize>`), the memory each of its VMs takes on the card; an entry whose count is 0 goes. The sum exceeds the size only for the 1 GiB types of Ada (1024 + 0 + 32 MiB), so an 8, 12, 16, 20 or 24 GB Ada gets 7, 11, 15, 19 or 23 of them. With that count, each slot of the Ada slot formula of the `ada-slot` row ([Ada VM placement](#ada-vm-placement)) equals the VM's allocation. This is a guard, not a fix: an Ada card has at most 4 VFs, so the lower count never limits what runs. NVIDIA's placement rounds each slot down to the VMMU segment. Every type of the published identities (`0x26B1`, `0x2BB5`, `0x2230`) is a multiple of the segment at 32 and 64 MiB, the sizes NVIDIA's own type list allows for these boards, so the rounding changes no slot; a card with a larger segment would show NVIDIA's own `placement_fb_length ... is not equal to allocation_size` refusal at VM start. NVIDIA's own boards have a largest type of count 1 (the placement anchor), and so must the scaled section: the largest type the memory holds fills more than half of it. Publication order is not judged: NVIDIA lists its series (B, Q, A and each MIG partition) one after another, each in ascending size, so a count-1 entry follows the largest type in NVIDIA's own tables. On the 580.159.01 table a 12 GB Ada that reads 12282 MiB gets 1B/1Q/1A 11, 2B/2Q/2A 6, 3Q/3A/3B 4, 4Q/4A 3, 6Q/6A 2, 8Q/8A 1, 12Q/12A 1; a 16 GB Blackwell gets DC-2B/DC-1-2Q/A/B 8, DC-3Q/A/B and DC-1-3Q/A/B 5, DC-4Q/A and DC-1-4Q/A 4, DC-6Q/A, DC-8Q/A and the DC-1 6 and 8 types 2, and every 12 and 16 GB type 1.
- Only whole entries go. No entry is edited, reordered or renumbered, and no `<vgpuType>` definition is removed. The daemon refuses an edited entry (status `0x25`), and an entry that is left out is not offered.
- The placements of a type are known only once the daemon runs, so `setup`'s type list can still leave out a type that the table offers.

When the table cannot be generated as designed, nothing replaces it: no table is written, NVIDIA's section or counts are never kept, and any earlier table and the environment file are removed. The causes: a selected GPU's memory cannot be read, NVIDIA's file cannot be read, has an unclosed element or no section for the GPU's presented board, an entry's type has no readable size, a section cannot be scaled (no type fits, or the largest kept type does not get count 1), the installed build lacks the `type-table-accept` row (fix: `sudo geforce-sriov rebuild`, then reboot), or a write fails. The command says the cause and its fix on stderr, and the record keeps them. `activate` stops before NVIDIA's daemons (exit 1), `check --daemon-ready` keeps `nvidia-vgpud` from starting while the record holds the cause, `status` prints `vGPU type table: NOT GENERATED` with the cause, and `check` reports `NOT READY`. One case is not a failure: `setup` and `install` on a host where no NVIDIA driver serves the GPU yet write no table and say that the first boot writes it, from each card's memory; the plan of `setup` says so too.

`activate` writes the table before it restarts `nvidia-vgpud`. NVIDIA's driver keeps the types the daemon registers first after the module loads. At boot the activation loads the module, so the table it writes then is the one in use. A table written later, by `setup`, `install` or a manual `activate`, takes effect at the next boot, and the command says so when the table changed. The activation of the boot records in `/run/geforce-sriov/type-table-boot` which table the daemon read, and `status` compares it with the file: in use, or generated and waiting for the next boot.

`check` reads the table and never writes it:

- It makes the table again in memory, as activation would now: from the NVIDIA file the record names, the selected GPUs, their memory (`nvidia-smi --query-gpu=pci.bus_id,memory.total`) and the installed build record. When that cannot be done, or when the table is not written, it prints one `NOT READY` line with the cause and its fix and exits 1. When the table or the record on disk only differs, it prints one `WARNING` line, and the exit status does not change: a GPU or the selection changed, or NVIDIA's `vgpuConfig.xml` or the driver build changed. The line names the fix: the next boot writes the table before NVIDIA's daemon reads it, and `activate` writes it at once. Without a record (no activation since install) it says nothing.
- For the table NVIDIA's driver registered at this boot, it counts per GPU the types `nvidia-smi vgpu -s -v -i ADDRESS` reports against the entries of the GPU's section in the table. An entry of a MIG-backed time-sliced type (its `<vgpuType>` has `<gpuInstanceSize>` and a `<maxInstancePerGI>` above 1, such as Blackwell DC-1-2Q) is not counted: NVIDIA's daemon offers those types only in MIG mode, which a GeForce card does not have, from NVIDIA's own table too. NVIDIA's daemon drops the type of an entry it refuses and keeps going (`failed to set vGPU config information: 25` in its journal, the type missing from `nvidia-smi vgpu -s`), so a refusal shows as a shorter list. A shorter list is one line: the refused entries are named from the daemon's journal of this boot when it logs that line, else the counts alone; and whether the installed build record lists the `type-table-accept` row, with `rebuild` when it does not. The last step of activation, after NVIDIA's daemons, prints the same line as a warning in its log.
- For each selected GPU on `nvidia` that `nvidia-smi` cannot read, it prints the GPU's memory line with nvidia-smi's reason, that Proxmox VM starts fail for the same reason (Proxmox checks the vGPU type through NVIDIA's management library, NVML), and the `libnvidia-ml.so.1` that `nvidia-smi` loads with what it links to.
- For each selected GPU it compares the subsystem the environment file has the hook show (or the board's own when the file names none) with the sections of the table. A GPU whose section is missing, or whose value the hook refuses, is one `FAIL` line naming the GPU, the subsystem and the table, because the daemon then offers that GPU no type; `check` then exits with a failure. `status` prints the same line and fails too. Both files are written in one step, so this shows only after one of them was changed by hand; the next boot or `activate` writes them again.

`status` shows each GPU's section and how many types it leaves out under the type table line, and after the driver build lines the provenance its build record holds: `patchset_sha256` and the rows the record names (`ada-placement`, `ada-slot`, the two Blackwell VF count rows with their count, the rows of `type_table_rows=`, `display-idx39`, `client-accept`, `plugin-gr-caps`). The probe gate and VF count rows of every build are not recorded by name and are not listed. The identity `nvidia-vgpud` sees for each selected GPU is the `identity:` line of the host checks below it.

## status and install --dry-run

`status` lists the supported GPUs of the host, shows the state of each selected card and names its next step. It then prints the host checks that apply after install.
`install --dry-run` prints the host checks that apply before install and changes nothing. `setup` runs it as its first step.
`ADDRESS` in the [command list](configuration.md#commands) is a physical function `dddd:bb:ss.0`, as named in `/sys/bus/pci/devices`.
The domain has 4–8 lowercase hex digits, at most `7fffffff`. It has more than 4 digits only without leading zeros.
On `status`, `--sysfs-root PATH` points at a copy of a sysfs tree, and `--config PATH` points at another config file. Both are advanced options for tests. Commands that change the system reject both.
With `--sysfs-root`, the host checks for tools, the activation lock, boot units and module autoload are skipped.

Each check is one line with a level: OK, information, warning or failure.
`install --dry-run` prints every line and exits 3 when one is a failure.
`status` prints only the information, warning and failure lines, under a heading that says the OK lines are not shown. It exits 1 when one is a failure.
A failure means `install` or `activate` would refuse, or the host needs action before it can work.
A warning means a degraded setup, or a later step that will refuse. Examples:

- a missing `lspci`;
- an unassigned BAR;
- a shared IOMMU group;
- a missing `nvidia-vgpud.service` or `nvidia-vgpu-mgr.service`.

A selection of two generations is information, not a warning: one host driver build and one vGPU plugin copy serve both.

For a `--device` the config does not select, `install --dry-run` shows what the hook will do with the selection `install --device` writes.
With `--vgpu-bundle PATH` or `--disable-d3cold`, it assesses the host as `install` will leave it.
`--disable-d3cold` requires at least one laptop GPU among those assessed. Otherwise `install --dry-run` exits 2.
A laptop GPU without D3cold consent fails, because `activate` would refuse it. Recorded consent, or consent planned with `--disable-d3cold`, is reported as information.
Without a config file, the config line reads `no config yet; the GPUs come from --device` when a `--device` is given. Otherwise it reads `no GPU selected yet; setup or --device ADDRESS selects one`.

Before install, the checks cover:

- the config summary;
- kernel headers, a C compiler and `make`;
- NVIDIA's kernel source tree, the extraction of the host driver package, and whether `nouveau`, `nova_core` or `nova` is loaded, or `nova_core` or `nova` is a module of the running kernel with no `blacklist` line in `/etc/modprobe.d`, `/run/modprobe.d`, `/usr/lib/modprobe.d` or `/lib/modprobe.d`;
- `dkms` and `systemctl`;
- the build inputs for the host console and host CUDA;
- the selected cards, laptop consent and generation notes;
- the identity plan, and a warning when no GPU is selected.

Before and after install, they cover:

- kernel livepatch support;
- `sriov-manage`;
- NVIDIA's `nvidia-vgpud` and `nvidia-vgpu-mgr` unit files;
- `lspci` and `setpci`;
- modprobe.d conflicts;
- each card's answers and power state;
- laptop host checks and mixed generations.

After install, they also cover:

- the module and livepatch state, the livepatch module for the running kernel, and kernels with NVIDIA's module but no livepatch module;
- IOMMU groups and `pci=noari`;
- the activation lock and `nvidia` loaded at boot;
- the identity hook against the loaded driver version;
- `LD_PRELOAD` drop-ins, the boot units, the vGPU plugin link and missing device nodes;
- the host console and host CUDA requests against the installed build;
- the host desktop, display clients and the display manager;
- config file permissions;
- for each card: ARI forwarding, BAR0 and the VF BAR, IOMMU peers, VFs that share the PF's group, MSI-X, whether the resources fit, a driver other than `nvidia` bound to the card, and the identity mapping.

The checks compare the build-id of the installed `nvidia.ko` with the driver step's record, `/var/lib/geforce-sriov/driver-build`.
With no record and no install manifest at `/var/lib/geforce-sriov/installed-files`, they report as information that NVIDIA's module has not been built on this host yet and that `install` builds it.
The build-id identifies the module's contents. A loaded module whose build-id differs from the installed one is therefore another module, for example after a reinstall without a reboot.

- When the installed `nvidia.ko` is the driver step's build and NVIDIA's driver is loaded, the checks read the loaded module's build-id from `/sys/module/nvidia/notes/.note.gnu.build-id`.
- If it is not the installed one, they warn that the running `nvidia` module (identified by the first 12 hex digits of its build-id) is not the installed one, and that a reboot loads it.
- When the installed `nvidia.ko` is not the driver step's build, the checks say nothing about the loaded module.

`status` adds the same sentence to the line of each Ada or Ampere card.

- Its first next step is then to reboot the machine, because the running `nvidia` module is not the installed one. The next steps that lead to `activate` are left out.
- `status` then exits 1.
- `check` adds the sentence to its `nvidia.ko` line without changing its exit status.
- `activate` prints it as a warning and goes on.
- After an install, `setup` does not bring the GPUs up while it holds. It tells you to reboot the machine.

The checks read the drop-ins of `nvidia-vgpud` and `nvidia-vgpu-mgr` in systemd's unit directories.
Each `.conf` file other than the package's own `geforce-sriov.conf` that sets `LD_PRELOAD` in an `Environment=` line gets a warning. The warning names the file and the unit, says that the file overrides the geforce-sriov identity hook, and tells you to remove the file or point it at the hook path that `geforce-sriov.conf` preloads.
systemd reads a unit's drop-ins in file name order, and the last `LD_PRELOAD` wins.
In `nvidia-vgpud.service.d`, the checks do not name a file that is read before `geforce-sriov.conf`. They also do not name a file whose `LD_PRELOAD` list, with colons or blanks, still holds the hook.

`activate` keeps `/run/geforce-sriov/activating` from its first change until it succeeds.
While that file exists, `status` reports that `activate` is running or did not finish, and gives a next step. The next step is to stop every VM that uses a vGPU and run `activate`. `status` leaves it out when the running `nvidia` module is not the installed one. `status` exits 1.

`status` exits 0 only when all of these hold:

- every selected GPU presents 1 to its VF count of VFs with no BAR known to be unassigned, and every VF is on `nvidia` with its type, `power/control=on` and `runtime_status=active`;
- no host check is a failure;
- `/run/geforce-sriov/activating` does not exist;
- the running `nvidia` module is not seen to be a different build from the installed driver step's build;
- the installed build matches the host console and host CUDA requests of the config.

When the `resource` file cannot be read, `status` prints `VF address space: unknown`, and exit 0 then does not prove the BARs are assigned.
It ends with the line `N of M GPUs ready.`

### Check before installing

`install --dry-run` checks the host and the cards without changing anything. It writes nothing, and it does not take the run lock, `/run/geforce-sriov/lock`, which keeps two geforce-sriov commands from changing the host at once.
Run it first to see what must change before `install`. `setup` runs it for you. With the source of this repository on the host:

```sh
make                                  # builds geforce-sriov, hook/libgeforce_sriov.so, driver/geforce-sriov-patch
sudo ./geforce-sriov install --dry-run                      # checks only; changes nothing
sudo ./geforce-sriov install --dry-run --vgpu-bundle PATH   # the same, for the host install will leave
```

The checks use these options:

- Selection: `--device ADDRESS` (repeatable).
- Host features: `--display=boot-gpu|off`, `--host-cuda=on|off`, `--host-desktop=on|off` and `--disable-d3cold`. Without a laptop GPU in the selection, `--disable-d3cold` exits 2. `--host-desktop=on` without `--display=boot-gpu` exits 2.
- Driver and build inputs: `--vgpu-bundle PATH`, `--nvkms-source PATH` and `--skip-driver`.

The parser also accepts `--accept-nvidia-license` and `--stop-display-manager`. The dry-run checks do not act on either consent.

`install --dry-run` rejects these options with exit 2:

- Install paths and staging: `--prefix`, `--destdir` (or a nonempty `DESTDIR`) and `--source`.
- GPU and VF settings: `--vfs` (global or per GPU), `--type`, `--vf-types`, `--frame-rate-cap`, `--ari` and `--msix`.
- Other settings: `--scheduler`, `--guest-tools` and `--guest-tools-iso`.

`--download` and `--no-prompt` are `setup` options, so `install` rejects them even with `--dry-run`. See [Commands](configuration.md#commands) for what the options do.
It ends with the number of failures and warnings. Resolve failures before installing ([Symptoms](recovery.md#symptoms)). With no failures, run `install`, or let `setup` run it: `setup` runs `install --dry-run` as its first step and stops on a failure.

When the host has exactly one eligible card, `install` and `setup` select it automatically.
Otherwise, name each card with `--device ADDRESS`, one per card and at most 32.
Find the address with `geforce-sriov status` or `lspci -D -nn -d 10de:`. The first column of `lspci`, for example `0000:01:00.0`, is the address every command here expects.

Before installation, warnings about the unbuilt module or a card already owned by NVIDIA are expected, and an absent config is informational.
`setup` adds `--disable-d3cold` when you answer yes to its D3cold question.

`make check` runs the offline tests and touches no hardware.

### What install --dry-run and status check

This section lists the checks and their manual equivalents.
`install --dry-run` judges the host before installing.
`status` repeats the ones that still apply after installing and prints only their information, warning and failure lines.

| Check | Passes when | By hand |
|---|---|---|
| Kernel | Livepatch built in (unless every selected card is a Blackwell card whose VF count is not raised), Linux 6.8 or later | `uname -r`; `/sys/kernel/livepatch` exists |
| Build tools | Headers, `dkms`, compiler, `make` | `dkms status`; `cc --version` |
| System tools | `systemd` and `pciutils` | `lspci --version` |
| IOMMU | On in firmware and kernel | `dmesg \| grep -i -e DMAR -e IOMMU`; `ls /sys/kernel/iommu_groups` is not empty |
| NVIDIA's host package | Installed with DKMS, a 580.x build | `modinfo -F version nvidia` |
| NVIDIA's units | Both vGPU units exist | `systemctl list-unit-files 'nvidia-vgpu*'` lists both |
| The card | In the device table, function `.0`, bridge above | `geforce-sriov status`; `./geforce-sriov install --dry-run --device ADDRESS` |
| Laptop power | Consent and power settings | `grep d3cold /etc/geforce-sriov/config`; `grep -h NVreg_DynamicPowerManagement /etc/modprobe.d/*.conf`; `systemctl is-enabled sleep.target` prints `masked` |
| Host console | Host console modules for the boot display GPU, when the host display is on | `cat /sys/bus/pci/devices/<ADDRESS>/boot_vga` prints `1` for the boot display |
| `nvidia` not loaded early | Nothing loads it before the livepatch unit | `status` warns when it finds it |
| `nvidia` not blocked | No `blacklist nvidia` or `install nvidia /bin/false` | `grep -h nvidia /etc/modprobe.d/*.conf` |
| Daemon drop-ins | No other `LD_PRELOAD` drop-in | `grep -l LD_PRELOAD /etc/systemd/system/nvidia-vgpu*.service.d/*.conf` |
| Activation lock | `prepare-attempt` is absent | `ls /var/lib/geforce-sriov/prepare-attempt` |

What each check looks at:

- **Kernel.** Built with `CONFIG_LIVEPATCH`, unless no selected card needs the livepatch: every selected card is a Blackwell card whose VF count is not raised. The module build also needs x86_64 Linux 6.8 or later with `CONFIG_PCI_IOV`. The kernel must not be built with Clang LTO ([Requirements in detail](#requirements-in-detail)).
- **Build tools.** Kernel headers for the running kernel, `dkms`, a C compiler, `make`. `install --dry-run` names what is missing. Install it with your package manager.
- **System tools.** `systemd` and `pciutils`. NVIDIA's `sriov-manage` needs its `lspci` and `setpci`. `install --dry-run` names `pciutils` when it is missing.
- **IOMMU.** On in firmware (VT-d or AMD-Vi) and in the kernel. In firmware also enable *Above 4G decoding*, and SR-IOV and ARI if offered.
- **NVIDIA's host package.** Installed with DKMS: vGPU software 19.x, a 580.x host driver, with the proprietary module. For example 580.159.01, one of the versions this release supports ([Supported versions](getting-started.md#supported-versions)).
  - When the installed module is NVIDIA's open module, `install --dry-run` says that `install` runs NVIDIA's installer with `--kernel-module-type=proprietary`.
  - A host package of another major than R580 is refused.
  - By hand: `modinfo -F version nvidia` works without loading the module. `/proc/driver/nvidia/version` exists only while `nvidia` is loaded.
- **NVIDIA's units.** `nvidia-vgpud.service` and `nvidia-vgpu-mgr.service` exist. If not, see [NVIDIA's vGPU daemon units](#nvidias-vgpu-daemon-units).
- **The card.** In the device table, function `.0`, a PCI bridge directly above it, and no other device on its PCI bus. `./geforce-sriov install --dry-run --device ADDRESS` checks the rest.
- **Laptop power.** On a laptop GPU:
  - D3cold consent is recorded as `d3cold=off`, or assessed as recorded when `--disable-d3cold` is given to `install --dry-run`.
  - The GPU answers a config read.
  - A file in `/etc/modprobe.d/` sets `options nvidia NVreg_DynamicPowerManagement=0`.
  - `sleep.target` is masked ([D3cold](laptops.md#d3cold)).
- **Host console.** With the host display on (`display=boot-gpu`), a selected GPU that is the boot display needs the host console modules (`nvidia-modeset`, `nvidia-drm`). Building them takes the Linux driver package and NVIDIA's public kernel module source. `setup` takes the first from NVIDIA's vGPU software download and downloads the second from NVIDIA ([Network access](#network-access)), or takes it with `--nvkms-source PATH`. With the host display off, the default, they are not needed, and `install --dry-run` prints the "Host screen" warning for the boot display GPU instead ([With the host display off](host.md#with-the-host-display-off)).
- **`nvidia` not loaded early.** Nothing loads `nvidia` before `geforce-sriov-livepatch.service`: not `/etc/modules`, `/etc/modules-load.d/` or the initramfs.
- **`nvidia` not blocked.** No file in `/etc/modprobe.d/` holds `nvidia` back with `blacklist nvidia` and `install nvidia /bin/false`. `activate` loads the driver itself.
- **Daemon drop-ins.** No drop-in of `nvidia-vgpud` or `nvidia-vgpu-mgr` other than the package's own `geforce-sriov.conf` sets `LD_PRELOAD`. In `nvidia-vgpud.service.d` only a file read after `geforce-sriov.conf` counts. Each one found is a warning that names the file, the unit and the hook to point it at.
- **Activation lock.** `/var/lib/geforce-sriov/prepare-attempt` is absent. `status` names the recovery when it is set ([the one rule](recovery.md#the-one-rule)).

For laptop power, the checks warn about missing power-management or sleep settings, but fail a laptop GPU that lacks consent or does not answer.
They report recorded or assessed consent as information.
They also report the GPU's `runtime_status`, `power/control` and `d3cold_allowed`, and the bridge's `power/control`, as information.
They do not write any of these settings.

`install` separately finds the patch sites in `nv-kernel.o_binary` and `libnvidia-vgpu.so.<version>`. See [Supported inputs](driver-patch.md#supported-inputs).

These checks do not cover the following, so check them yourself:

- A KVM hypervisor, libvirt or QEMU, that can attach a VF to a VM ([Create a VM](vms.md#create-a-vm)).
- NVIDIA's vGPU guest driver from the same vGPU software release as the host driver, with its setting ([Guests](vms.md#guests)).
- Licensing for the guests, with your own NVIDIA license.
- Netconsole or a serial console, if you have one, for the case where the host stops responding.

### NVIDIA's vGPU daemon units

Both daemon unit files must exist for the hook drop-in and activation:

```sh
systemctl list-unit-files 'nvidia-vgpu*'   # expect nvidia-vgpud.service and nvidia-vgpu-mgr.service
```

Missing units are supplied in NVIDIA's extracted `init-scripts/systemd/`. Some installs keep them in `/usr/lib/nvidia/systemd/`.
Copy both unchanged and reload systemd:

```sh
sudo install -m 0644 /usr/lib/nvidia/systemd/nvidia-vgpud.service \
    /usr/lib/nvidia/systemd/nvidia-vgpu-mgr.service /etc/systemd/system/
sudo systemctl daemon-reload
```

After changing the `nvidia-vgpud` drop-in or `libnvidia-vgpu.so` link, run `sudo systemctl daemon-reload`, stop the vGPU VMs and clear their VF types to `0`. Then run `sudo geforce-sriov activate`, which restarts both daemons in order.
The units need no enabling: the finish unit pulls them in at boot, ordered after the activate unit, so they start after the VFs exist.

## activate and the VF power gate

`activate` takes the host from cards that show SR-IOV to VFs that are ready for a VM.
It creates the VFs, restarts NVIDIA's vGPU daemons and keeps each VF powered on. That last step is the VF power gate.
Ampere, Ada and Blackwell are the supported generations. See [Ampere](ampere.md), [Ada](ada.md) and [Blackwell](blackwell.md).
See [Commands](configuration.md#commands) for the options and exit codes.

`activate` refuses (exit 3, nothing changed) unless all of these hold.

- NVIDIA's driver is loaded with `EnableGpuFirmware: 0`.
- `libnvidia-vgpu.so` resolves to the patched plugin copy that the build record names. Any other plugin is refused, and the message names `sudo geforce-sriov rebuild`.
- Every VF of the selected cards is on `nvidia`, and no selected PF has a `driver_override` other than empty or `nvidia`.
- The installed `nvidia.ko` is the build `install` recorded in `/var/lib/geforce-sriov/driver-build` for the running kernel. With no record at all, it only warns.
- Every card in scope is in the device table, and no NVIDIA VF on the host has a vGPU type.
- No GPU outside `bdfs` has VFs enabled, because the daemon restart is host-wide.

These checks refuse on every host driver version. A mismatch of the firmware option or the plugin stops `activate` before a guest starts.

`activate` then writes `/run/geforce-sriov/activating` and restarts `nvidia-vgpud` and `nvidia-vgpu-mgr`. It does not unbind and bind a PF again (a re-probe): the removal and rescan happen earlier, in [What activation does](#what-activation-does).

Activation then sets `power/control=on` on every VF. The readback must show `on` and `active` before it sets any types.

- For libvirt and plain QEMU, activation sets the type on VFs named by their VMs. If it cannot read those VM definitions, it warns and types every usable VF for that case.
- Proxmox VM starts take their type from `mdev=`. Activation does not read Proxmox VM definitions. On a keeper card, it sets the type and cap on every usable VF so that the next Proxmox VM start keeps the cap.
- A type on an unused VF, for example one set by hand, is left as it is unless activation needs to set the type on that VF.

The type that a VF gets:

- The type of a card is its own type: `type.ADDRESS` from the config, else the card's default type: the largest type that lets all of the card's VFs run at the same time ([The default type](configuration.md#the-default-type)). It is the largest Q type whose count in the card's scaled type table is at least the card's VF count; when none is, the smallest Q type that fits once. Without the card's type table no default is known, and no VF gets a type until one is read or set. `vf_types.ADDRESS` (mixed sizes) gives each VF its own type instead ([Mixed sizes](configuration.md#mixed-sizes)).
- Only then is `activating` removed.

<a id="default-vf-count"></a>
**Default VF count.** Without a count of yours, a card's VF count is the smaller of 4 and the number of instances of the card's vGPU type that its memory holds. The type is the card's default type unless you choose one.

- The number of instances is the type's count in the card's scaled type table ([The vGPU type table](#the-vgpu-type-table)). The card's memory is `memory.total` rounded up to whole GiB: `memory.total` leaves out what NVIDIA's driver keeps for itself (6 MiB on a 12 GiB Ada, 73 MiB on a 16 GiB Blackwell), and two VMs of an 8 GiB type each get their whole frame buffer on a 16 GiB Blackwell. The type's size comes from NVIDIA's `vgpuConfig.xml` in the host driver.
- `setup` works the count out when it can read the card's memory: from a bound NVIDIA driver, or from the type table that activation kept at an earlier boot. It reads the type's size from the installed `vgpuConfig.xml`, or from the type table that an earlier boot kept. It shows the count in its plan and saves it as the card's VF count.
- On a fresh host where the card's memory is not known yet, or where no installed `vgpuConfig.xml` gives the type's size, the first boot makes 4 VFs, and the next boot makes the count that fits, from the type table that the first boot kept. The plan of `setup` says so: "4 on the first boot: this GPU's memory is known once NVIDIA's vGPU host driver runs on it, and from the next boot it gets as many as its vGPU type fits".
- A type you choose with the default count lowers the count to what the type fits, with no refusal. A count you set above the number of instances is refused before any change, and the message names the count that fits.

Every VF needs `power/control=on` and `runtime_status=active` after the vGPU daemons have started. With `auto`, a VF suspends between attaches, and the next guest start fails with NVIDIA resource manager error `0x11:0x45` (`NV_ERR_IRQ_NOT_FIRING`). A udev rule or a systemd `ExecStartPost` that writes `on` does not replace this gate.

The VF steps run after the daemons have started, because a manager restart, like a re-probe of any card's PF, can put VFs back to `power/control=auto`.
After a manager restart or a re-probe outside `activate`, stop the VMs and run `activate` again. This covers the whole host.
A run on a host that is already active changes nothing when every VF is ready.
Otherwise it only finishes what is missing, such as types, VF power, or a host console or CUDA module. It does not restart the daemons, so running VMs are not disturbed.
`--dry-run` checks and prints the steps.

The daemon restart is host-wide, and both daemons must be running before any VF type or power setting is written:

```mermaid
flowchart TD
    Q{"Preflight passes?"} -->|"No"| X["Refuse, nothing changed (exit 3)"]
    Q -->|"Yes"| V["Create missing VFs"]
    V --> D["Restart nvidia-vgpud"]
    D --> M["Restart nvidia-vgpu-mgr"]
    M -->|"Manager active"| T["Set VF types and power"]
    T --> R["Verify type, on and active"]
    R --> C["Clear activating record"]
    C --> K{"check passes?"}
    K -->|"Yes"| H["Ready for VM start"]
    K -->|"No"| I["Stop and recover"]
```

The type must be listed in the VF's `nvidia/creatable_vgpu_types`. With one type for every VF, a card takes one vGPU size at a time: once one VF has a type, the other VFs of the card list only types of that size there. Mixed sizes (`vf_types.ADDRESS`) give each VF its own type ([Mixed sizes](configuration.md#mixed-sizes)).
NVIDIA's `nvidia_vgpu_vfio` keeps the type table of each GPU's first registration after a boot. Neither a PF re-probe nor a daemon restart refreshes it.
When the type is missing, `activate` exits 3 and writes no type.
Its message says that the type is not in `nvidia/creatable_vgpu_types`, that the driver keeps the vGPU types it registered first after a boot, and that after a change of identity or professional counterpart you reboot the machine.

- Exit 1: a step after the checks failed, including an `unbindLock` that was not granted. `activating` stays, so `check` passes no card until `activate` succeeds.
- Exit 5: the activation lock of an unfinished activation was already set, so nothing was changed. Exit 5 also means a PF did not come back to `nvidia`, and the lock stays set.
- The display manager (when a selected card draws the desktop): its drop-in skips the start while the activation lock exists, and starts it otherwise, whatever the state of the activate unit. A successful `activate` resets the failed flag of the boot unit and starts a display manager that is not running ([The screen goes blank](recovery.md#the-screen-goes-blank)).

<a id="activate"></a>
### Run activate by hand

The boot unit normally runs `activate`. Run it yourself as root after boot if the unit did not run it. It acts on every card selected by `bdfs` in the config.

```sh
sudo geforce-sriov activate --dry-run     # preflight checks only, then prints the steps
sudo geforce-sriov activate               # brings the VFs of every selected GPU up
```

- A preflight refusal exits 3 and changes nothing. `--dry-run` stops after the preflight.
- No vGPU may exist when activation restarts `nvidia-vgpu-mgr`, NVIDIA's daemon that runs the vGPUs. Hold VM starts back. Stop existing VMs, then use the command that `activate` prints to clear their VF types to `0`.
- A PF that fails to return to `nvidia`, or an activation lock that is already set, makes `activate` exit 5. The activation lock is the file `/var/lib/geforce-sriov/prepare-attempt`. See [The activation lock](recovery.md#the-activation-lock) to clear it. Follow [the one rule](recovery.md#the-one-rule): power the machine off and on, and do not rescan the bus blindly.
- Exit 1 means a step failed after the preflight. Start no VM until a later `activate` and `check` succeed.

Restart NVIDIA's daemons through `activate`, which runs `nvidia-vgpud` before `nvidia-vgpu-mgr`. `nvidia-vgpud` normally exits successfully after it registers the types.
After any daemon restart or PF re-probe outside `activate`, stop the vGPU VMs, clear their VF types to `0` and run `activate` again to restore VF power. For harmless NVIDIA messages, see [Expected messages](recovery.md#expected-messages).

On success, `activate` exits 0, all VFs are on and active, and each VF offers vGPU types. With 4 VFs on an Ada or Ampere card, `lspci -nn -d 10de:` shows four extra functions (`01:00.4` to `01:00.7` for a card at `01:00.0`). To see the types of a VF:

```sh
cat /sys/bus/pci/devices/0000:01:00.4/nvidia/creatable_vgpu_types   # 0000:01:00.4 = a VF
```

In the type list, the first column is the type ID. Some hypervisors name the type `nvidia-<ID>`.
The identity hook also logs in the journal of `nvidia-vgpud`. See [Logs](recovery.md#logs) for the command.

<a id="check"></a>
### Run check before each VM start

```sh
geforce-sriov check [--device ADDRESS]...
```

`check` is the read-only gate before every VM start. It needs no root, changes nothing and takes no lock, so run it immediately before the VM start. `activate` reports the same result when it finishes.
On a laptop GPU, its read of the PF and VF config space resumes a suspended device.
It prints one line per VF that says whether the VF is ready.
It is a point-in-time read. It does not read the plugin, and it does not stop a later re-probe or daemon restart, so do not re-probe a PF or restart NVIDIA's daemons between the check and the start.

- Exit 0: every VF of every selected card is on `nvidia` with `power/control=on`, `runtime_status=active` and the expected type, chosen as `activate` chooses it (the type from the config, else the card's default type).
  Each VF of a laptop GPU must also answer a config read at offset `0x08`.
- Exit 1: anything else, or `/run/geforce-sriov/activating` or the activation lock exists.
- Exit 3: an invalid or empty config, no selected card, a `--device` that is not selected, a card in scope that is missing or not in the device table, or `--type` on a selection of two generations.
  `--device` can narrow the run to one generation.

## Multiple GPUs and PCI topology

You can select up to 32 physical functions. This is what geforce-sriov does in each layout:

- **One selected GPU with a PCI bridge directly above it.** This is the basic layout.
- **Several selected GPUs.**
  - `activate` checks every card first. One failing card refuses the whole run (exit 3, nothing changed).
  - Cards are then brought up one at a time, and a failure stops the run.
- **Some GPUs selected, others not.**
  - Unselected GPUs are not removed or rescanned.
  - The kernel module does not give them SR-IOV, and the hook does not rewrite them.
  - The rebuilt `nvidia.ko` applies to them too, because its VF-count and scheduler revisions are not per card ([Combining generations](devices.md#combining-generations)).
- **Identical cards, only some selected.**
  - The hook tells them apart by PCI address ([The identity hook](#the-identity-hook)).
  - If the driver does not answer its address queries, the hook falls back to the device ID only when every NVIDIA GPU with that ID is selected.
  - Otherwise the ID stays unchanged and a log line says why.
- **Different models in one host.**
  - Each card uses its own table row and its generation's target.
  - All cards use the one installed host driver, which must support every selected card.
- **Several Ada cards.** Each uses its own row and its own VF count (4 by default). `activate` and `check` act on every selected Ada card.
- **Ada card with a non-Ada card on the same host module** ([Combining generations](devices.md#combining-generations)).
  - The VF-count revision applies to every TU/GA/AD card bound to the module, so NVIDIA's driver accepts 4 VFs on each.
  - One plugin copy serves both generations.
  - `install --dry-run` and `status` note it once as information and do not refuse.
- **Ampere, Ada and Blackwell cards on one host.** All use the one host driver. Each uses its own row and type ([Combining generations](devices.md#combining-generations)).
- **GPU on a PCIe switch downstream port.**
  - Remove and rescan, the held-awake bridge and ARI Forwarding use the GPU's immediate parent bridge.
  - The switch's upstream link is shared, so throughput can differ. The VF count does not.
- **GPU on a bus shared with an unrelated device.** Refused by `install --device`, `install --dry-run` and `activate`, because removing the bus would touch the other device.
- **Boot display GPU (`boot_vga` 1).** Handled inside `activate`: its console is handed to NVIDIA's host console modules before the card is removed. It is refused unless the installed build has them ([The boot display GPU](#the-boot-display-gpu)).
- **GPU on a root bus with no PCI bridge above it.** Refused, because the bridge-scoped rescan is not possible.
- **Other functions in the GPU's slot.**
  - Refused: the module refuses to load when a planned VF function (1–7) is used by another device.
  - The hook skips a card whose slot has a second NVIDIA display function, because the slot is ambiguous.
  - The card's own audio function is expected.
- **One RM device object spanning several GPUs (grouped or SLI-style).** The hook attributes each PCI information reply through its subdevice, which names one GPU.
- **PCI domain above `ffff` (for example behind Intel VMD).** Accepted as sysfs prints it, 4–8 hex digits up to `7fffffff`.

For a GPU behind a PCIe switch, the shared upstream link sits outside the card's rescan scope:

```mermaid
flowchart TD
    S["PCIe switch"] --> B["Immediate parent bridge"]
    S --> O["Other bus: untouched"]
    subgraph Scope["Rescan scope: card's bus"]
        P["GPU PF"]
        A["Own HDMI audio"]
    end
    B --> P
    B --> A
```

An unrelated device on the card's bus makes this layout ineligible.

### PCI resources

Each GPU needs BAR0 and, once SR-IOV is presented, its VF BARs assigned inside the bridge windows above it. geforce-sriov does not write resources, with one exception: activation sizes a VF BAR the way the kernel does at enumeration (see below). A rescan can only resize the card's own bridge window.

One rule judges the windows for every generation and every host. Nothing in it comes from the card model or the board.

**What the card needs**

- The need is read from the card: its own BARs, the BARs of the other functions on its bus, and the VF count times each VF BAR of its SR-IOV capability.
- A VF BAR size is read from the VF Resizable BAR capability (ID 0x24) when the card has one. Otherwise it is the assigned row of the `resource` file divided by the TotalVFs register.
- A card whose VF BARs are not assigned and have no such capability can be sized only by `activate`. With no VF enabled, it writes all ones to the VF BAR register of the SR-IOV capability, reads it back and restores it, as the kernel does at enumeration.
- `status`, `check` and `install --dry-run` do not write, and say that the size is not known.

**What the bridge offers**

- The window is the parent bridge's prefetchable and non-prefetchable window, read from the bridge.

**When a count fits**

- A count fits when the BARs are placed in the window as the kernel places them: each aligned to its size (a VF BAR to its per-VF size), largest alignment first.
- This is not the kernel's own request. `pbus_size_mem()` (Linux v6.18, `drivers/pci/setup-bus.c`) rounds the request up to the alignment of the largest BAR and asks for less again when the space above is short, so the request is no bound on what works.

**When the VFs do not fit**

- If the card's bus can be rescanned, activation wakes the root port, rescans the card's emptied bus once, gives the port's `power/control` back and reads the window again. It does not remove a root port.
- If they still do not fit, activation refuses. It says the need, the window, the largest count that fits and the fixes:
  - *Above 4G Decoding* (large MMIO) in the BIOS;
  - the kernel parameter `pci=realloc`;
  - `pci=hpmmioprefsize=`, only when the card sits behind a hotplug port (`Documentation/admin-guide/kernel-parameters.txt`).
- The largest count that fits is also a cap on the VF count. `status` and the plan show it, and the livepatch is loaded with it, when the sizes are readable.
- When the room above a root port cannot be read, the cap is not known before the rescan. After a rescan that came up short, activation keeps the count it measured in `/var/lib/geforce-sriov/window-fit`, keyed by the card and the bridge windows before the rescan. The next activation loads the livepatch with that count while the windows stay the same.
- A BIOS change that moves the windows makes the record stale, and it is ignored.

**Other notes**

- `VF BAR … can't assign` messages during the rescan can be ignored. Only the final state counts.
- `install --dry-run` and `status` warn when BAR0 or every VF BAR is unassigned.
- `activate` refuses a card whose BAR0 is unassigned. It also stops when a card comes back from the rescan without the BAR0 it had.
- *Resizable BAR* settings change how much window space is left.

On a Blackwell card, the same rule judges the window for the raised VF count. The window above the card is sized at boot for the card's own count, so activation grows it with the one rescan described above. It wakes the card's root port first, gives the port's setting back afterwards and does not remove the port. See [Blackwell](blackwell.md) for the count per card.

### IOMMU groups and ACS

VFs can be assigned to separate VMs only when the IOMMU puts them in separate groups. That depends on ACS support in the GPU, the switch ports and the root ports.
`status` reports each card's group.
A group holding only the card's own functions and its immediate bridge is information. Other devices in the group, or a VF sharing its PF's group, are warned about.

This is the kernel's grouping, and it says nothing about isolation between tenants. Check the actual VF groups before assigning VFs.
An ACS override patch changes the grouping, not the hardware's isolation. See the [VFIO documentation](https://docs.kernel.org/driver-api/vfio.html).

PCI rescan scope and IOMMU grouping answer different questions:

```mermaid
flowchart TD
    A["GPU, switch and root ACS"] --> G["Kernel IOMMU groups"]
    O["ACS override"] -->|"Grouping only"| G
    G -->|"Separate VF groups required"| V["Separate VM assignment"]
    G -.->|"Does not prove"| I["Isolation between tenants"]
```

## The boot display GPU

The boot display GPU is the card that shows the BIOS or UEFI startup screen and the Linux text console. The package finds it itself. `cat /sys/bus/pci/devices/<ADDRESS>/boot_vga` prints `1` for it.
You can select it like any other card. The console draws into one of the card's BARs, and the rescan in `activate` can move those BARs.

- With the host display on (`display=boot-gpu`), `activate` gives the console to NVIDIA's host console modules, `nvidia-modeset` and `nvidia-drm`, inside its own run. No separate setting is needed. Before it changes anything, `activate` checks that the installed build includes the host console modules. If it does not, `activate` stops with nothing changed (exit 3) and names the commands that add them, such as `sudo geforce-sriov rebuild` when the inputs are kept.
- With the host display off, the default, `activate` releases the firmware framebuffer before it removes and rescans the card, and loads no display module. The monitor then stays dark until the next boot. When the card needs no removal, the firmware framebuffer is not touched. `setup`, `install --dry-run` and `status` warn about a selected boot display GPU with the host display off, and say how to reach the host ([With the host display off](host.md#with-the-host-display-off)).

When the card is removed and rescanned, in both cases:

- The preflight lists what the handoff would interrupt:
  - the display manager;
  - the holders of the display modules;
  - the DRM and framebuffer nodes of the selected cards;
  - processes holding NVIDIA, DRM or framebuffer nodes;
  - logged-in sessions.

  An unreadable source counts as a client, not as none.
- A display manager that holds a selected GPU is stopped only with `--stop-display-manager`, and started again at the end. Without that option, `activate` refuses. The boot unit does not stop a display manager and does not prompt.
- `nvidia_drm`, `nvidia_modeset`, `nvidia_uvm` and an idle `nvidia` that udev loaded at boot are unloaded. Activation first stops NVIDIA's daemons, as `uninstall --unload` does. This happens only while no GPU on the host has VFs. Otherwise `activate` refuses and asks for a power cycle. That way every selected GPU is brought up in one run.
  - A host program that polls the GPUs from early boot (an NVML exporter, `nvidia-smi` in a loop) can load `nvidia` before the activate unit runs. At boot, `activate` waits up to 15 s for such a program to let go. It unloads the client modules again each time the program loads `nvidia_uvm` anew, then unloads `nvidia`. If a program still uses `nvidia`, `activate` reports that `nvidia` is loaded and in use, and names the program when it holds a device node.
- The card's firmware framebuffer is unbound. Activation checks that only this card's framebuffer was released and that nothing else refuses. When something else uses the console, it refuses, names the card and removes nothing.

`display=off`, the default, gives KMS to no GPU. `display=boot-gpu` gives it to the boot display GPU only, on Ampere, Ada and Blackwell, as `display=boot` did in 0.4.x. No setting gives KMS to a GPU that is not the boot display: when NVIDIA's display module takes such a GPU, its `modprobe nvidia_drm` never finishes and the kernel logs `nvidia-modeset: ERROR: GPU:0: Error while waiting for GPU progress` every 5 s. With no selected GPU that has KMS, no host console modules are loaded. Any other `display` value is refused with `line N: display must be boot-gpu or off`, including `display=auto`, `display=on` and `display=boot` from a config file of 0.4.x.

With the host display on, activation loads `nvidia`, `nvidia_modeset` and then `nvidia_drm` before the card is removed and rescanned. It loads `nvidia_modeset` with `gpu_allow` naming the boot display GPU, and `nvidia_drm` with `modeset=1`, `fbdev=1` and the same `gpu_allow`. `nvidia_modeset` then refuses to open any other GPU for every program that asks, so a display server cannot start the display engine of a card that serves VMs. A display module that is loaded with other options is unloaded and loaded again while no VF exists; with VFs, activation stops and asks for a reboot. It loads the display modules again after the vGPU daemons have started.

```mermaid
flowchart TD
    P["Preflight: display plan, display modules in the build, no VFs"] --> U["Unload display modules and idle nvidia"]
    U --> F["Unbind firmware framebuffer"]
    F --> D["Load nvidia, nvidia_modeset, nvidia_drm"]
    D --> R["Remove and rescan the card"]
    R --> V["Enable VFs, start the vGPU daemons"]
    V --> L["Reload display modules"]
    L --> T["Set VF types and power"]
```

Once activation has started the removal, it does not give the framebuffer back to the firmware, because the BARs may have moved. With the host display on, the host console modules keep the console for the rest of the boot. With it off, the screen stays dark until the next boot.
If the monitor stays dark with the host display on, see [The screen goes blank](recovery.md#the-screen-goes-blank).
A card that does not come back follows the rule in [recovery](recovery.md#the-one-rule): cold power cycle, and no second rescan.
A selected GPU that is not the boot display GPU has no host console modules, and it serves VMs only.

## The display change

On a vGPU host, one routine of NVIDIA's host object (in 580.159.01 the function `_nv045867rm`) calls the driver's vGPU host check (`os_is_vgx_hyper`), and when it answers yes, a method of the display engine sets bit 2 (`0x4`) of the register at BAR0 offset `0x100ed0`; the routine's next step clears it on a host without vGPU. NVIDIA's open kernel source names no such register, and no registry key or module parameter sets it.
With the bit set, an Ada card's display core never fetches: its core channel stays at GET 0 with its PUT moved, and the kernel logs no Xid. The console and the desktop stay dark. A Blackwell card shows the host display with the bit set, and VMs on an Ada card run with the change.

The row `display-idx39` makes that one call answer no: the call `e8 rel32` becomes `31 c0 90 90 90` (`xor %eax,%eax` and three NOPs), and its relocation becomes `R_X86_64_NONE`, so the bit keeps the state of a host without vGPU. Every other call of the vGPU host check is NVIDIA's.

The CLI passes `--display-idx39` to the driver step only when `display=boot-gpu` and the boot display GPU is selected and an Ada or Ampere card (`gs_generation_display_idx39()`). Ampere follows the form 0.4.x shipped for every host display. With the display off, or on a Blackwell card, the build does not carry it. `install` records `display_idx39=1` or `0` in `/var/lib/geforce-sriov/driver-build`, the next `setup` or `rebuild` builds again when the value differs, and `status` names `display-idx39` among the rows when the record holds `1`.

## Ada VM placement

An Ada card reports homogeneous placements, so NVIDIA's driver gives each VF one fixed slot of the card's video memory. A VM's frame buffer lives in its VF's slot. See [VM video memory](ada.md#vm-video-memory) for the user-facing description.

### The slot formula

NVIDIA's driver has two formulas for the slot length, chosen by whether the driver runs on the GPU's firmware (GSP):

- With GSP, as on NVIDIA's datacenter boards: the card's memory divided by the type's count, less the GSP heap and the type's framebuffer reservation (`<fbReservation>`), rounded down to the placement granule and at most the type's frame buffer. The type's count of slots tiles the card: on the 48 GB RTX 6000 Ada a 2Q slot is 1920 MiB, the 2Q entry's frame buffer.
- On the CPU, as on this package's host (`NVreg_EnableGpuFirmware=0`): the type's profile size less a share of the reservation. On a card with scaled counts that slot is larger than the GSP one, so the type's count of VMs does not fit the card.

The row `ada-slot` makes the CPU-side driver take the GSP formula without the GSP heap, which a CPU-side host does not have. It changes two sites at once: the branch that selects the formula, `0f 85 rel32` (`jne`), becomes `e9 (rel32+1) 90` (`jmp; nop`) to the same target, and the subtraction of the GSP heap size (`sub 0x358(%rbx),%rax`) becomes seven NOPs. A file with only one of the two changed is refused. GSP stays off. With the scaled counts of the type table ([The vGPU type table](#the-vgpu-type-table)), each type's count of VMs then fits the card's memory together, at any VF count, as on NVIDIA's own board.

### Free placement with host use

A host program on the card can take memory inside the slot of a stopped VM, and that VM then does not start. So when an Ada card has host use, the host display on it as the boot GPU or host CUDA, the build also carries the row `ada-placement`: the immediate of the only store of 1 to `homogeneousPlacementSupported` becomes 0 (1 byte, `01` to `00`, in `nvidia/nv-kernel.o_binary`). The card then reports that homogeneous placements are not supported, every Ada VF shows placement `Not Applicable`, and a VM takes one contiguous free piece of video memory when it starts, as on Ampere.

- A VM needs one contiguous free piece of its size.
  The free memory counts only when it is in one piece: a 2 GiB VM starts in one free piece of at least its size, and it does not start when the same free memory is split into two smaller pieces.
  A full or fragmented card refuses the VM, not the host program. `nvidia-vgpu-mgr` logs a failure to allocate guest frame buffer memory (NVOS status 0x51) and a failed `vmiope_process_configuration` with code 0x1a, and the VM starts again once memory is freed.
- The host's own memory use can leave room for fewer VMs than the type's count. The host display's memory warning covers that ([The host display's video memory](configuration.md#the-host-displays-video-memory)).

### When the rows are built

The CLI passes `--ada-selected` to the driver step whenever a selected GPU is Ada, and `--ada-host-use` as well when an Ada card has host use. This covers `setup`, a change of the selection, `rebuild` and the kernel hook. There is no config key and no option for either row; a config line that sets one is refused as an ordinary `unknown key`. The module is shared, so the rows are built beside cards of other generations too, and never for a host without an Ada card. The order is `vf-count`, then `ada-placement`, then `ada-slot` ([Revisions](driver-patch.md#revisions)).

`install` records the result in `/var/lib/geforce-sriov/driver-build`:

- `ada_slot`: `1` when the build carries the Ada slot change, `0` when not.
- `ada_placement`: `1` when the build carries the Ada placement change, `0` when not.
- `client_accept`: the version of the Linux driver package's libraries the build accepts ([The host desktop](#the-host-desktop)). It is absent when the patch is not in the build.

The next `setup` or `rebuild` builds again when `ada_slot` or `ada_placement` differs from what the selection and its host use ask for. Turning host use on or off for an Ada card is such a change: `setup`'s plan lists it as a rebuild, then a reboot.

### Admission

- `ada-placement` is admitted only when its 25-byte code window occurs exactly once in `.text`, counting the original and the rewritten form together. The window is 19 bytes before the changed byte, the byte, and 5 bytes after it, with the build-specific parts masked.
- `ada-slot` is admitted only when its 57-byte code window, ending with `8b bb 10 03 00 00 4c 01 e8`, occurs exactly once in `.text` in either form, the branch leads to the GSP block, and the GSP formula occurs exactly once.
- A window that is not found, or found more than once, stops the step. It exits 3, installs nothing, has no option that skips the check, and builds no module without the change. The message names the row and the reason. Neither row records a digest of a build.

### status and check

Neither command runs `nvidia-smi`, which can hang.
Each reads `/sys/bus/pci/devices/<vf>/nvidia/placement_id` of every VF of each selected Ada card with VFs enabled and prints one line. A VF without a vGPU type (`current_vgpu_type` 0) has no vGPU yet, and NVIDIA's driver answers its `placement_id` with `ENXIO`, so it is left out. `status` indents the line, and `check` marks it as information and names the PF. The line depends on what `placement_id` reads and on the card's host use:

| `placement_id` reads | Host use | What the line says |
|---|---|---|
| A slot number (0, 2, 4, 6) | no | `VM video memory: NVIDIA's fixed slot for each VM (IDS)` |
| `Not Applicable` | yes | `VM video memory: taken from free memory when each VM starts` |
| A slot number | yes | Fixed slots, and the host uses this card: the running NVIDIA driver lacks the change that lets each VM take free memory. Run `sudo geforce-sriov rebuild`, then reboot |
| `Not Applicable` | no | Taken from free memory, and the host no longer uses this card: the running NVIDIA driver carries the change for host use. Run `sudo geforce-sriov rebuild`, then reboot |
| Unreadable | either | The `placement_id` could not be read |
| Nothing: no VF has a vGPU type | either | The answer is shown once a VF has a vGPU type |

The line reports the state and does not judge it.
Ampere and Blackwell cards print no line.
The Homogeneous Placements field of `nvidia-smi -q` is a manual check.

## The host desktop

With `host_desktop=on`, which needs `display=boot-gpu`, the host console build in effect and the Linux driver package at hand, `install` also puts NVIDIA's graphics libraries on the host. The GPU then draws the desktop on the boot display GPU.
See [Host desktop](host.md#host-desktop) for usage. The same mechanism installs the host CUDA libraries. See [Host CUDA](host.md#host-cuda).

### Files

NVIDIA's host package has no graphics libraries, so they come from the Linux driver package.
They go where NVIDIA's installer puts them. On Debian and Proxmox VE:

- `/usr/lib/x86_64-linux-gnu`: the libraries (GLX, EGL, GBM, Vulkan) and their soname links, and NVIDIA's VDPAU driver, `libvdpau_nvidia`, in its `vdpau/` folder;
- `/usr/lib/i386-linux-gnu` or `/usr/lib32`: the 32-bit files, when the host has one of these folders;
- `/usr/lib/xorg/modules/drivers` and `/usr/lib/xorg/modules/extensions`: the X driver and its GLX module;
- `/usr/bin`: `nvidia-settings`, `nvidia-xconfig` and `nvidia-ngx-updater`, with their manual pages in `/usr/share/man`, the menu entry in `/usr/share/applications` and the icon in `/usr/share/icons/hicolor`;
- the small files that say where the libraries are, in `/usr/share/glvnd/egl_vendor.d`, `/usr/share/egl/egl_external_platform.d`, `/etc/vulkan/icd.d`, `/etc/vulkan/implicit_layer.d` (`nvidia_layers.json`), `/etc/vulkansc/icd.d` (NVIDIA's `nvidia_icd_vksc.json`, installed as `nvidia_icd.json`, as NVIDIA's installer names it) and `/usr/share/nvidia` (NVIDIA's application profiles);
- one link, `nvidia-drm_gbm.so`, in the `gbm/` folder of the 64-bit library folder;
- `/usr/share/X11/xorg.conf.d/nvidia-drm-outputclass.conf`: NVIDIA's output-class file with `ProbeAllGpus` set to false ([Which GPUs X opens](#which-gpus-x-opens)).

A file in the way is set aside as for host CUDA ([Host CUDA libraries](#files-in-the-way)).

The libraries that the set needs are NVIDIA's GLX, EGL, GBM and Vulkan libraries. A package without one of them gives one warning, and no graphics library is installed.
These are taken when the package has them, and a package without one of them gives a warning naming it while the rest is installed:

| Library | What it is for |
|---|---|
| `libnvidia-present` | The Vulkan present layer that `nvidia_layers.json` names |
| `libnvidia-fbc` | NvFBC, NVIDIA's frame buffer capture library |
| `libnvidia-ngx` | NGX, NVIDIA's library for AI features in applications |
| `libnvidia-api` | NVAPI |
| `libnvidia-cfg` | A library used internally by NVIDIA's driver components |
| `libnvidia-vksc-core` | NVIDIA's Vulkan SC driver, which `nvidia_icd_vksc.json` names |
| `libnvidia-gtk3`, `libnvidia-wayland-client` | Libraries of the `nvidia-settings` interface |
| `libvdpau_nvidia` | NVIDIA's VDPAU driver, in the `vdpau/` folder |

The set counts as complete only with every library in this table and the two files `nvidia_layers.json` and `nvidia_icd.json` of Vulkan SC. When one is missing, the next `install` takes the set again. A package that lacks one of them leaves the set incomplete, and `status` names the missing file.
`install` does not install NVIDIA's copies of libglvnd. [Files that are not installed](#files-that-are-not-installed) lists what else is left out.
It puts the X modules and the output-class file in before the EGL and GBM files, and removes them after those files. NVIDIA's EGL is therefore reachable only when X runs on NVIDIA's X driver.
A set that cannot be installed gives one warning, not a failed install.
If another NVIDIA graphics driver owns files in these places, `install` installs nothing and says so.
The driver step checks that every NVIDIA library a library of the set links against (`NEEDED`) is in the set, or in the host CUDA set when the same run installs it, and warns about any other. One case is plain information, not a warning: `libnvidia-present` links against `libcuda.so.1`, which host CUDA brings. Without host CUDA, only NVIDIA's opt-in Smooth Motion layer (`NVPRESENT_ENABLE_SMOOTH_MOTION=1`) cannot load, and the host desktop does not use it; `install` prints one line that says so.
`setup --host-desktop=off` and `uninstall` remove exactly what the manifest lists, and put back what `install` set aside. No rebuild is needed.

### The version check

NVIDIA's host driver refuses libraries of another version, and the Linux driver package can be of another version than the host driver: for the 580.159.01 host driver, it is 580.159.03.
`driver-patches/client-accept.patch` is a source patch of `nvidia/nv.c`.
It applies to a strict version request whose string is exactly the version of the Linux driver package. The patch hands that request to NVIDIA's own check as a relaxed one.
That check still runs and still requires the same major version.
Every other client must still send the driver's own version. `nvidia-smi`, NVML and the vGPU manager send the host driver's version.
The build records `client_accept=<version>`, and `modinfo` shows `gs_client_accept`.
The patch is applied in a host console build whose Linux driver package is of another version than the host's.

### Which GPUs X opens

The output-class file carries `Option "ProbeAllGpus" "false"`, which tells NVIDIA's X driver not to probe every NVIDIA GPU.
On X11 with a boot display GPU and an Ada card selected for VMs, this has these effects:

- The X log probes only the boot display GPU.
- Xorg and the window manager may open the Ada card's device node, but X uses no memory and shows no display on it.

The output-class file is for X11.
To run X on another NVIDIA GPU too, edit or remove the file. `install` writes it again, so a lasting change is `setup --host-desktop=off`.

## The identity hook

`nvidia-vgpud` accepts only GPUs listed in NVIDIA's `vgpuConfig.xml`, which has no GeForce IDs.
The hook is loaded into `nvidia-vgpud` only, not `nvidia-vgpu-mgr`. It acts on every card that `bdfs` lists, matched by PCI address, and leaves every other GPU unchanged.

The hook changes one reply of NVIDIA's driver, and only for a card the driver attributes to a selected address: the PCI information reply gets the professional counterpart's device ID and the subsystem of the GPU's section of the type table: `0x1000` plus the GPU's memory in whole GiB, from the GPU's `GEFORCE_SRIOV_SUBSYSTEM_<address>` variable ([The vGPU type table](#the-vgpu-type-table)). Without the variable (no table written, or the GPU's memory not known) a Blackwell GPU gets the subsystem `10de:204e`, which NVIDIA's type table requires, and an Ampere or Ada GPU keeps its own. A value the hook cannot read leaves that GPU unchanged.

Every other reply passes through, the virtualization-mode reply included. The hook fails closed: outside `nvidia-vgpud`, without a selection, on a driver outside the R580 major, or for a card not in the device table, every call passes through unchanged. It changes no vGPU type list, no manager, no license and no XML file.
See [hook/README.md](../hook/README.md) for gates, query counts and log lines.

The preload boundary is the `nvidia-vgpud` process, not the whole NVIDIA driver:

```mermaid
flowchart TD
    D["systemd drop-in"] -->|"LD_PRELOAD"| H
    subgraph Process["nvidia-vgpud only"]
        H["Identity hook"] --> S{"Selected and eligible?"}
        S -->|"Yes"| P["Professional counterpart ID"]
        S -->|"No"| U["Unchanged replies"]
    end
```

## Guest tools

The guest tools are an ISO image that you attach to a VM. They set up the NVIDIA guest driver of a guest: the setting `RMSetVgpuGspPluginOffloadMode=0` that every guest needs (plus `Rm4598628=0xbf5ae9c6` in a Blackwell guest), and small changes to NVIDIA's user-space files of the guest driver. They also offer NVIDIA's guest driver installer when no driver is installed. See [Guest tools](vms.md#guest-tools) for the steps in a VM.

### The ISO

The image is `geforce-sriov-guest-tools-<version>.iso` with the volume label `GSRIOV_TOOLS`. Its layout is:

| Path | What it is |
|---|---|
| `install.cmd`, `uninstall.cmd` | The Windows entry points. Run them as administrator |
| `linux/install.sh`, `linux/uninstall.sh` | The Linux entry points. Run them as root |
| `README.txt` | The steps |
| `driver-rows.tsv` | The byte patches of the user-space files, by driver major, with the bytes to find |
| `windows/`, `linux/` | The scripts behind the entry points: the patch tools, the file servicing scripts and `windows/driver-setting.ps1`, which sets and checks the registry value |

The release ISO carries no NVIDIA driver. The tools change no kernel driver of the guest.

- The SHA-256 sum of the release ISO is in the file `guest-tools/iso.sha256` of the source tree.
- The release tarball carries the ISO as `geforce-sriov-guest-tools-<version>.iso` in its top folder. `make dist` builds the tarball and refuses an ISO with another sum, and `tests/docs/test-no-nvidia-files.sh` refuses a tarball that holds a file of NVIDIA's. Nothing is downloaded.
- When setup is given NVIDIA's vGPU software download for Linux KVM, it builds the ISO of the same name on the host from the download's guest drivers: the guest tools that `install` put in `<prefix>/share/geforce-sriov/guest-tools` (each file checked against the SHA-256 sums built into the program), plus `nvidia/linux/NVIDIA-Linux-x86_64-<version>-grid.run`, `nvidia/windows/<version>_grid_win<...>_international.exe` as NVIDIA ships it, and `nvidia/MANIFEST` with one line per driver: `linux` or `windows`, the version and the SHA-256, separated by tabs. It uses `genisoimage`, else `xorriso -as mkisofs`, with the options of the release build; with neither, the release ISO is placed and setup names the package. The record `/var/lib/geforce-sriov/guest-tools.rec` gets a second line, `built`, with the ISO's SHA-256, the tools pin and the drivers' SHA-256 sums. A later run builds again only when one of them changed.

### On the host

- `install` copies the ISO of the tarball to `<prefix>/share/geforce-sriov/`, where `uninstall` finds it again. It then places it on the host from that copy, or from `--guest-tools-iso FILE`. `guest_tools=off` skips both copies.
- The copy is written as `<name>.part`, checked against the pinned SHA-256 and renamed. A file with another sum is refused before anything is written, and a file already there with the pinned sum is kept. Where it went is recorded in `/var/lib/geforce-sriov/guest-tools.rec`.
- A host counts as Proxmox VE when `/etc/pve` exists and `pvesm` is installed. There the file goes where `pvesm path <storage>:iso/<name>` points, with `<storage>` from `guest_tools_storage`. `install` checks the storage with `pvesm status --content iso --storage <storage>`.
- On other hosts, it goes to `/var/lib/geforce-sriov/guest-tools/<name>`.
- A missing ISO, a failed copy or an unusable storage is a warning, and `install` still succeeds. The message names the cause and `--guest-tools-iso`.
- `vm attach` and `vm guest-tools` insert the ISO into a CD drive on Proxmox VE with `qm set <vmid> --<slot> <storage>:iso/<name>,media=cdrom`. `vm attach` and `vm detach` write it in the same digest-checked `qm set` as the VF change.
  - The slot is the first of: a drive that holds a guest tools ISO, an empty CD drive on the guest's default bus, a free slot on that bus, any empty CD drive, then a free `ide` or `sata` slot.
  - The default bus is `scsi` for a Linux VM with `scsihw: virtio-scsi*`, `sata` for a Linux VM that uses sata, and `ide` (`ide2` first) otherwise. A VM with `ostype: win*` never gets `scsi`.
  - Proxmox appends a new CD drive to an explicit `boot:` order, so a second `qm set --boot` writes the original order back, and a failure prints the exact command.
  - `vm attach` ends with the next steps: start the VM, then run the guest tools from the CD, which offer NVIDIA's guest driver installer.
- `vm guest-tools --detach` and `vm detach` eject it with `qm set <vmid> --<slot> none,media=cdrom`. Only the drive that holds the guest tools ISO is changed.
- On libvirt, `vm guest-tools` prints the `virsh attach-disk` or `virsh change-media --insert` command, and `--detach` is refused with the eject command. Plain QEMU gets the `-drive` line.
- Each of these commands saves one copy of the VM definition first, and a copy is never replaced.
- `uninstall` empties every drive that holds the ISO and then deletes the files. When a drive cannot be emptied, it keeps the ISO and prints the command. For libvirt, it names the `virsh change-media ... --eject --config` command.

### In a guest

```mermaid
flowchart TD
    A{"NVIDIA driver installed?"} -->|"No"| B["Offer NVIDIA's installer from the disc"]
    A -->|"Yes"| C["Driver setting"]
    B --> C
    C --> D["Patch every file into a temporary copy"]
    D --> E{"Every file patched?"}
    E -->|"No"| F["Stop, no file changed"]
    E -->|"Yes"| G["Save each original, replace, check the hash"]
    G --> R{"Every file replaced?"}
    R -->|"No"| P["Put back every replaced file, exit non-zero"]
    R -->|"Yes"| I["Summary"]
```

Both entry points are interactive by default. Each step prints what it changes, what problem it solves and what stops working if you skip it, then asks `[y]es / [n]o / [a]ll`. `a` accepts this step and every later one, `n` skips it, and the end of the input counts as no. At the end the tool prints a summary of what it did, what it skipped and whether the VM needs a restart.
Unattended runs are `linux/install.sh --yes` and `install.cmd /yes`. They ask nothing and print the same text as a log. They install NVIDIA's guest driver from the disc when none is installed.

The steps are:

1. **NVIDIA's guest driver.** The tool takes the installer only from the disc's `nvidia` folder, when its SHA-256 matches `nvidia/MANIFEST`, and offers to run it with `--silent --kernel-module-type=proprietary` (Linux) or `-s -n` (Windows). NVIDIA's installer otherwise picks its open kernel module, which has no `RMSetVgpuGspPluginOffloadMode` and so cannot work with this host. On a second run, an installed open kernel module (module license `Dual MIT/GPL`, the host's test) is replaced with the disc's driver by default; without a driver on the disc, or with patch or skip, the tool stops with exit code 1 and changes nothing. A failed installer stops the run with its exit code; when its log names a missing `linux/` kernel header, the tool names the missing header and says to start the VM with an older kernel. Nothing is downloaded. A disc without a driver, such as the release disc, needs NVIDIA's guest driver installed first; the tool then patches the installed driver. See [What the guest tools change](vms.md#what-the-guest-tools-change) for a guest that already has a driver.
2. **The driver setting.**
   - Linux: one line in `/etc/modprobe.d/nvidia-vgpu-guest.conf`, `options nvidia NVreg_RegistryDwords="RMSetVgpuGspPluginOffloadMode=0"`, plus `;Rm4598628=0xbf5ae9c6` when sysfs shows a Blackwell vGPU (PCI ID `10de:2bb5`). There is no option for it. The tool rebuilds the initramfs with `update-initramfs -u`, `dracut -f` or `mkinitcpio -P` when the file changed, and warns when another file in `/etc/modprobe.d/` also sets `NVreg_RegistryDwords`.
   - Windows: `RMSetVgpuGspPluginOffloadMode=0` as a DWORD in the display class key of each NVIDIA display device and in `HKLM\SYSTEM\CurrentControlSet\Services\nvlddmkm`, plus `Rm4598628=0xbf5ae9c6` in the same keys for a Blackwell vGPU (`PCI\VEN_10DE&DEV_2BB5`), then `pnputil /restart-device`. It works while the adapter shows Code 43, and a second run on a guest that has the setting changes nothing.
3. **NVIDIA's user-space files.** `driver-rows.tsv` lists the rows by driver major: `580` on Linux, `58x` (580 to 589) on Windows.

   | File | Rows | Platform |
   |---|---|---|
   | `nvidia-gridd` | 2 | Linux |
   | `libcuda.so.<version>` (64-bit) | 2 | Linux |
   | `libnvidia-opencl.so.<version>` (64-bit) | 1 | Linux, skipped without OpenCL |
   | `libcuda.so.<version>` (32-bit) | 2 | Linux, when the 32-bit library is installed |
   | `libnvidia-opencl.so.<version>` (32-bit) | 2 | Linux, when the 32-bit library is installed |
   | `nvidia_drv.so` (X driver) | 3 | Linux, skipped without X |
   | `nvxdapix.dll` | 1 | Windows |

   - The 64-bit and the 32-bit libraries are found where the loader resolves them, for example in `/usr/lib/x86_64-linux-gnu` and `/usr/lib/i386-linux-gnu`. A missing OpenCL library or 32-bit folder gives a note only.
   - Rows of one file that follow each other form a set (64-bit, 32-bit). Each file must match every row of exactly one set exactly once, and no row of another set. The changed bytes are wildcards in the pattern, so a second run reports `already`. The licensing check of the guest stays in place.
   - A run is all-or-nothing. Every file is patched into a temporary copy first. A version without rows exits 3, and a missing `nvidia-gridd` or `libcuda` exits 1, both before any file is replaced.
   - Then, per file: the original is saved once to `/var/lib/geforce-sriov/driver-file/<version>/<installed path>` or `%ProgramData%\geforce-sriov\driver-file\<version>\`, with its SHA-256. The copy replaces the file by rename. On Windows the tool stops `NVDisplay.ContainerLocalSystem` while it writes and uses `File.Replace`. The replacement is checked by its hash.
   - A failed replace puts back every file the run replaced, and the run exits 1.
   - NVIDIA's X driver loads `libcrypto.so.3` at start. When the X driver is installed and that library is not in `ldconfig -p`, the X driver is patched all the same and the summary names the fix: `apt-get install libssl3`, or `libssl3t64` on newer Debian and Ubuntu. The run still exits 0.
   - Linux needs `python3` for this step. `nvidia-gridd` is restarted afterwards on Linux, and the Windows display container service on Windows.
4. **Fast Startup (Windows).** When the `HibernateEnabled` value (else `HibernateEnabledDefault`) of `HKLM\SYSTEM\CurrentControlSet\Control\Power` and the `HiberbootEnabled` value of `HKLM\SYSTEM\CurrentControlSet\Control\Session Manager\Power` are both 1, the tool asks to run `powercfg /h off` and records that in `%ProgramData%\geforce-sriov\fast-startup-off`. A missing value counts as off. Otherwise Fast Startup cannot act, and the step and its summary line are left out; a Proxmox VM often has no hibernation. The registry reads the same on every Windows language. The Proxmox VE wiki lists a blue screen and a disabled vGPU on the start after a Fast Startup shutdown.
5. **Driver installs for the vGPU device (Windows).** The tool asks `Block driver installs for the NVIDIA vGPU device? [Y/n]` (Enter and `/yes` apply it, `/allowdriverupdates` leaves it out). It writes Microsoft's device installation restriction by hardware ID (Group Policy `DeviceInstall_IDs_Deny`): `DenyDeviceIDs` = 1 and `DenyDeviceIDsRetroactive` = 0 in `HKLM\SOFTWARE\Policies\Microsoft\Windows\DeviceInstall\Restrictions`, and each hardware ID of the present NVIDIA vGPU devices (`DEVPKEY_Device_HardwareIds`, most specific first) as a value `1`, `2`, ... of its `DenyDeviceIDs` subkey, after the numbers already in use. An ID already listed, `DenyDeviceIDs` already 1 and a `DenyDeviceIDsRetroactive` that is already set stay as they are. `%ProgramData%\geforce-sriov\driver-install-block` records each value the tool wrote and the earlier value of each policy value it set. The block also stops NVIDIA's installer, so the tool lifts it (removes what the record names) before it installs or replaces the driver, and when a present NVIDIA PCI device has no driver (Code 28, a new PCI layout), followed by `pnputil /scan-devices`; the step then sets it again. `/allowdriverupdates` and uninstall lift it. Microsoft documents the policy for Windows Pro, Enterprise and Education.

Exit codes: 0 done, 1 failed, 2 wrong usage (an unknown option), 3 driver version not supported, or the exit code of NVIDIA's installer. Exit 3 changes no driver file. The Linux setting has already been written then.

The uninstall commands mirror the install: `linux/uninstall.sh [--yes]` and `uninstall.cmd` (or `install.cmd /uninstall`, with `/yes`) ask before each undo and put the saved files back, byte for byte, after checking their hashes, and restart the services. The Linux tool then removes the modprobe file and rebuilds the initramfs. The Windows tool offers to remove the registry setting, without which NVIDIA's guest driver shows Code 43, and runs `powercfg /h on` when its record shows that it turned hibernation off. The saved originals stay on both systems.

To check, `sh linux/driver-files.sh status` and `windows\driver-files.ps1 -Status` print `original` or `replaced` for each file, with its installed path on Linux, and `windows\driver-setting.ps1 status` checks the registry value. Run the checks in an administrator PowerShell with `-ExecutionPolicy Bypass -File`.
