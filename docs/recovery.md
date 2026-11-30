# Recovery

This page helps you recover the host when something goes wrong.
See the [Glossary](glossary.md) for terms such as PF, VF, livepatch, the activation lock and cold power cycle.

You need:

- SSH or a console on the host.
- A way to power the machine off and on, such as IPMI, a smart plug or the power button.

The package gives you three ways back:

- A reboot. Most changes end with one. Only a GPU that stopped answering or an unfinished activation needs a full power-off.
- [Turn features off](#turn-features-off), which switches single features off.
- [`uninstall`](#remove-geforce-sriov), which removes the package and restores NVIDIA's original driver module from its backup.

Read this page before you need it.
Set up SSH access so you can read logs when the screen is dead.
Also set up netconsole, which sends the kernel log over the network, or a serial console if you have one.
Before installing, run `geforce-sriov install --dry-run`.

## Contents

- [If something goes wrong](#if-something-goes-wrong)
- [Where to start](#where-to-start)
- [The one rule](#the-one-rule)
- [Symptoms](#symptoms)
- [activate and check](#activate-and-check)
- [The activation lock](#the-activation-lock)
- [The screen goes blank](#the-screen-goes-blank)
- [Logs](#logs)
- [Turn features off](#turn-features-off)
- [What not to do](#what-not-to-do)

## If something goes wrong

These are the most common problems and the first thing to try.
Each row links to the full explanation. The [Symptoms](#symptoms) section below covers many more.

| Problem | First fix |
|---|---|
| A card is missing from `lspci`, or the host does not answer | Power the machine fully off and on. Do **not** reboot or rescan the bus. See [the one rule](#the-one-rule) |
| `activate` or the boot unit exits 5, or `status` reports that the activation lock is set | After a cold power cycle, run `geforce-sriov status`, then `sudo geforce-sriov activate --clear-lock` and `sudo geforce-sriov activate`. See [The activation lock](#the-activation-lock) |
| After a kernel update, `status` reports a failed kernel-hook build, or `activate` refuses because `nvidia.ko` is not the build geforce-sriov installed | Run `sudo geforce-sriov rebuild --kernel <release>`, then reboot. See [After a kernel update](host.md#after-a-kernel-update) |
| A VM does not start, or the start fails with an error about the vGPU type | Run `geforce-sriov check`. Put the VM on a lower VF or pick a smaller vGPU type. See [Choosing a vGPU type](configuration.md#choosing-a-vgpu-type) |
| The guest driver fails (an `RmInitAdapter` error on Linux, Code 43 on Windows) | Install NVIDIA's vGPU guest driver from the same vGPU software release as the host driver and run the guest tools, which set `RMSetVgpuGspPluginOffloadMode=0` in the guest. See [Guests](vms.md#guests) |
| The monitor of the boot display GPU goes dark after `activate` | With the host display off, the default, this is expected: reach the host over SSH or the Proxmox VE web interface ([With the host display off](host.md#with-the-host-display-off)). With the host display on, log in over SSH and run `sudo geforce-sriov status`. If the monitor stays dark, power the machine fully off and on. See [The screen goes blank](#the-screen-goes-blank) |

## Where to start

Start with `geforce-sriov status`.
It names each card's next step and ends with the host checks.
If the host is unreachable or a card is missing from `lspci`, you cannot run it yet.
Do a cold power cycle first.

The diagram follows the first questions to ask. The rest of this page holds the details for each branch.

```mermaid
flowchart TD
    start["Something is wrong"] --> reach{"Host reachable and<br/>every card in lspci?"}
    reach -->|No| cold["Cold power cycle.<br/>No rescan, no rebind"]
    reach -->|Yes| status["Run status"]
    cold --> status
    status --> lock{"Activation lock set<br/>(exit 5)?"}
    lock -->|Yes| clear["Cold power cycle,<br/>then activate --clear-lock"]
    lock -->|No| dark{"Monitor dark<br/>after activate?"}
    dark -->|Yes| blank["See The screen goes blank"]
    dark -->|No| refused{"activate stopped before<br/>changing a card (exit 3)?"}
    refused -->|Yes| fix["Fix what it names,<br/>run activate again"]
    refused -->|No| symptoms["Find the symptom<br/>in Symptoms"]
    clear --> symptoms
```

### Reboot or power-off

A reboot restarts the operating system. After `install` and after most setting changes, a reboot is enough. The GPUs start their VFs at boot. Then run `sudo geforce-sriov check`.
A cold power cycle switches the machine off, so the card loses power and starts from a clean state.
A reboot does not clear every failure, and one setting change needs a power cycle too. The table shows what each situation needs:

| Situation | What you need | Why |
|---|---|---|
| A card is missing from `lspci`, or the host cannot be reached | Full power-off, then on | A GPU that stops answering PCI config reads comes back only after a full power-off |
| `activate` or the boot unit exits 5, or the activation lock is set | Full power-off, then on | The earlier activation stopped partway, so the state of the card is unknown |
| You turned the host console of a selected boot display GPU on or off | Full power-off, then on | `setup` builds NVIDIA's modules again, and its plan asks for a power-off, not a reboot, for the boot display GPU |
| You changed `vfs`, `ari` or `msix`, or `install` put a new patched NVIDIA module in place | Reboot | The `geforce_sriov` module fixes its parameters when it loads |
| After `uninstall` | Reboot | The loaded modules stay in use until then |
| `activate` refused or stopped before it removed a card (exit 3): a program holds the GPU, a VM still has a vGPU, or a display manager is in the way | No reboot: fix it and run `activate` again | Nothing was changed for that card |

## The one rule

If a card disappears from `lspci` after activation, or the host cannot be reached, power the machine fully off and on.
This takes a cold power cycle, not a reboot.

Do not:

- Rescan the PCI bus by hand.
- Rebind a card by hand.
- Reboot again and again.

Let geforce-sriov bind and unbind your selected cards. A manual rebind or a rescan can leave the card in a state that only a power cycle clears.
A GPU that stops answering PCI config reads comes back only after a full power-off. Rescanning a bus whose GPU has left it can take the kernel down.

Keep SSH access, and netconsole or a serial console if available, so you can read logs remotely.

## Symptoms

Find your symptom in the groups below. Each row gives the fix first, then the cause.
The symptom column describes what the command or log reports. It does not repeat the exact wording, which changes between versions.

### Activation, cards and boot

| Symptom | What to do | Why |
|---|---|---|
| `activate` or the boot unit exits with status 5 because the activation lock is set | Power the machine off and on, run `geforce-sriov status`, then `sudo geforce-sriov activate --clear-lock`. See [The activation lock](#the-activation-lock) | An earlier activation did not finish |
| `status` reports `SR-IOV: off`, and exits 1 | Follow the next step `status` prints, and read `journalctl -b -u geforce-sriov-livepatch.service -u geforce-sriov-activate.service -u geforce-sriov-activate-finish.service` | The card was not activated this boot, or activation failed. This is expected after `install` until the first boot that activates the card |
| One of several selected cards is refused, and nothing is changed | Fix that card, or run `sudo geforce-sriov setup` and leave that card out of the selection to activate the others | `activate` checks every selected card first and changes nothing when one fails |
| `activate` refuses a selected card because another driver than `nvidia` holds it. `activate` removes only a card that is bound to NVIDIA's driver | Unbind the card from that driver or remove what binds it, then run `activate` again | A driver other than `nvidia` holds the card, for example `vfio-pci` |
| `activate` reports that a selected card is not bound to `nvidia` | Run `modprobe nvidia`, wait, and run `activate` again | NVIDIA's host driver is not loaded |
| `status` or `check` reports a VF as not ready because `vfio-pci` holds it | Stop the VM and run `sudo geforce-sriov vm attach VM` to correct a Proxmox attachment without `mdev=`. See [Create a VM](vms.md#create-a-vm). Power the machine fully off and on, then run `sudo geforce-sriov activate` before starting the VM again | A plain Proxmox `hostpciN: <VF>` line binds the VF to `vfio-pci`. NVIDIA's driver cannot take the VF back from another driver until the machine is powered off and on |
| `status` or `activate` reports BAR0 unassigned, or a card came back from the rescan without BAR0 | Follow [the one rule](#the-one-rule). Enable *Above 4G decoding* in the firmware or boot with `pci=realloc`. Skip activation (`geforce_sriov.skip`) until BAR0 is assigned again | The bridge windows above the card are too small |
| `activate` refuses because the MMIO resources are not enough for SR-IOV, or `status` reports that no VF BAR is assigned and enabling VFs would fail | Enable *Above 4G decoding* in firmware, or boot with `pci=realloc`. On a Blackwell card, a lower `vfs.ADDRESS` needs less window space: set it, then reboot the machine | The bridge window above the card cannot hold the VF BARs. On a Blackwell card, `activate` grows the window with one rescan of the card's bus. It refuses only when the grown window still does not hold the VFs, and it names the window before and after the rescan. geforce-sriov does not resize the windows of a switch or of bridges further up, and it does not remove a root port |
| The kernel log reports that the `geforce_sriov` module refuses a card because its first VF offset does not fit (the module is not loaded), or reports a requested VF layout while SR-IOV is not set up on the PF | If `vfs` is above the default of 4, set it to 4 or lower or remove the line, then reboot the machine. Otherwise no setting helps, so remove the card from `bdfs` | The card's VF layout does not fit its own slot, or its NumVFs register does not take the kernel's value |
| The kernel log reports an unexpected VF layout after SR-IOV setup | Disable the VFs, power the machine off and on, and do not rely on that card's VFs | The card reported another layout at VF enable than at setup |
| VF enable fails after a vendor livepatch service, such as Ubuntu Livepatch, applied a cumulative replace livepatch | Disable the vendor livepatch service, then reboot the machine | Such a patch silently disables `geforce_sriov` |
| `install --dry-run`, `install --device`, `setup`, `activate` or `check` reports that a card's PCI ID (`10de:<id>`) is not in the device table | Select only cards that [Supported cards](devices.md) lists | The card's ID is not listed |
| A command reports a line of `/etc/geforce-sriov/config` as an unknown key. For a key that contains `vf`, such as `experimental_vfs`, the report also names the VF count key: `vfs` (1 to 16, default 4; Ampere and Ada at most 4) | Delete or correct that line in `/etc/geforce-sriov/config`, then run the command again | The config holds a key geforce-sriov does not have |
| `activate`, `check`, `check --daemon-ready` or the early boot unit reports that the card at an address is not the GPU that was selected, and nothing was written to any GPU | Run the command the report prints to select the cards that are there now. Two identical boards cannot be told apart | A different card sits at the address `install` recorded in `/var/lib/geforce-sriov/selection`, for example after a card was moved or replaced |
| `activate` refuses and changes nothing because `modprobe geforce_sriov` failed while NVIDIA's driver was already bound, or `status` warns that `nvidia` loads from `modules-load.d` or the initramfs | Remove `nvidia` from those lists, rebuild the initramfs, then reboot the machine | Something loads `nvidia` before the livepatch unit, so the livepatch cannot reveal MSI-X on that boot |
| No NVIDIA driver is loaded after a boot with `geforce_sriov.skip`, and `check` reports `NOT READY` and names the switch | Run `modprobe nvidia` if you need the driver, or remove the switch and reboot. See [Turn features off](#turn-features-off) | That switch skips both boot units and `nvidia-vgpud`, the package stops udev from loading `nvidia`, and `check` runs no NVIDIA tool on such a boot |
| `install --dry-run` or `status` notes (INFO) that the selection holds two generations | Nothing to fix. The note does not stop `install` or `activate` | One host driver build and one vGPU plugin copy serve every selected generation. See [Combining generations](devices.md#combining-generations) |

### Driver version and patched module

| Symptom | What to do | Why |
|---|---|---|
| `install` or `setup` refuses, changes nothing and exits 3, and names a host driver of another major than R580, or a patch site that it did not find exactly once in NVIDIA's file | Use a vGPU host driver of the R580 major. [Supported versions](getting-started.md#supported-versions) lists the versions this release supports. For a site that is not found, see [Supported inputs](driver-patch.md#supported-inputs). Do not patch the file by hand | `install` admits any 580.x host driver, but it finds each place it patches by its code and stops with the reason when a place is missing or ambiguous |
| `status` reports that the identity hook passes the host driver version through unchanged | Install a vGPU host driver of the R580 major ([hook/README.md](../hook/README.md#when-it-stays-inactive)). On another major the hook changes nothing, so no vGPU types appear | The hook acts on builds of the R580 major only |
| Ada card: NVIDIA's stock host module does not take the card | Run `setup` without `--skip-driver`. It makes the host-object revisions and, with an Ada card selected, the VM video memory changes. Then it rebuilds `nvidia.ko`, loaded with `NVreg_EnableGpuFirmware=0`. See [What install does](driver-patch.md#what-install-does). With `--skip-driver`, do it by hand: see [The manual path](driver-patch.md#the-manual-path) | NVIDIA's stock module refuses Ada cards on a vGPU host |
| Ada card: Linux shows 4 VFs, but a vGPU on any VF after the first fails with `NV_ERR_OUT_OF_RANGE` (`0x5B`) | Run `sudo geforce-sriov rebuild`. On the manual path, build the module from an object that carries every revision the build needs ([Which revisions to make](driver-patch.md#which-revisions-to-make)), then install it. Then reboot the machine | The loaded `nvidia.ko` lacks the VF-count revision |
| `install` refuses because the `.text` differences of the module it built are not the patch sites of this build, or because the `.text` sizes differ. In both cases the report gives the first unexpected offset | The driver step changed none of NVIDIA's files. Keep the stock module, or use `--skip-driver` and follow [The manual path](driver-patch.md#the-manual-path). See [Compare with a stock build](driver-patch.md#compare-with-a-stock-build) | The module the driver step built differs from the installed stock module somewhere other than the patch sites, or at a patch site in a byte other than the patched one. A tree for another driver version, another compiler or other module options compile differently |
| `install` refuses because the installed module is already this build, but the modprobe option, the patched plugin copy or this kernel's backup of the stock module is missing or wrong. The report offers a reinstall of the stock module or `--skip-driver` | Put NVIDIA's stock `nvidia.ko` back, then run `install` again. See [Reverting](driver-patch.md#reverting). For a module you patched by hand, run `sudo ./geforce-sriov setup --skip-driver` in the source folder | The installed `nvidia.ko` already has this build's `.text`, but the modprobe option, the patched plugin copy or this kernel's backup of the stock module is missing or wrong. Once those are in place, `install` repairs a missing record, or one written for another kernel. It replaces any plugin copy that is not the patched one |
| `activate` refuses, or `status` warns, that the vGPU plugin is not the patched plugin copy that the driver step recorded, and tells you to run `rebuild` | Run `sudo geforce-sriov rebuild`. It puts the patched plugin copy in place. Then run `sudo geforce-sriov activate` with no VM running | `libnvidia-vgpu.so` points at another file, for example NVIDIA's stock plugin, or no build record names the patched plugin copy |
| `install` or `rebuild` refuses and names other `libnvidia-vgpu.so.*` files next to NVIDIA's plugin | Move each named file out of that folder, then run the same command again | `ldconfig` may point `libnvidia-vgpu.so` at one of them instead of the patched plugin copy, and `activate` then refuses the plugin |
| `activate` refuses because `nvidia.ko` for the running kernel is not the driver step's build, or is not known to be it because the record names another kernel | Run `sudo geforce-sriov rebuild` on this kernel. Then reboot the machine. See [After a kernel or NVIDIA driver update](driver-patch.md#after-a-kernel-or-nvidia-driver-update). With no record at all (`--skip-driver`), `activate` only warns | The record does not name the installed `nvidia.ko` for the running kernel. DKMS may have rebuilt the stock module after a kernel update, or the record was made on another kernel |
| `status`, `check` or `activate` reports that the running `nvidia` module (identified by its build ID) is not the installed one, and says to reboot | Reboot the machine, so the installed build is loaded. Until then `status` exits 1, and `activate` warns and continues on the loaded module | The installed `nvidia.ko` is the driver step's build, and the running `nvidia` module is not. This happens, for example, when `install` or the driver step puts a new build in place and the machine has not rebooted |
| `activate` refuses a vGPU type because it is not in `nvidia/creatable_vgpu_types`, and writes nothing | Reboot the machine, then run `activate` again | NVIDIA's `nvidia_vgpu_vfio` keeps the type table of each GPU's first registration until the next boot. Neither a PF re-probe nor a daemon restart refreshes it, so after a change of identity or professional counterpart the old table stays |
| Guest GPU work stalls | Run `sudo geforce-sriov rebuild --kernel RELEASE` for this kernel. See [After a kernel update](host.md#after-a-kernel-update). On the manual path, re-apply the [driver patch](driver-patch.md#after-a-kernel-or-nvidia-driver-update) | The stock `nvidia.ko` is loaded. DKMS rebuilt it after an update |

### install, rebuild and uninstall refusals

| Symptom | What to do | Why |
|---|---|---|
| `install`, `setup` or `uninstall` refuses, changes nothing and exits 3 because another version of geforce-sriov than 0.5.1 is installed | Run the installed version's `sudo geforce-sriov uninstall`, reboot the machine, then install again. If the installed copy is gone, run what the report names. See [Another version installed](upgrade-uninstall.md#another-version-installed) | Only the version that installed a host removes what it installed |
| `install` refuses and changes nothing, and says that `install` is the step `setup` runs | To change settings, run `sudo geforce-sriov setup`. After a kernel update, run `sudo geforce-sriov rebuild` | From you, the installed copy's `install` takes only the `--device` form that a refusal prints, or `--guest-tools-iso FILE`. Every other change goes through `setup` |
| `install` refuses with exit 3 because the code window of an Ada change (`ada-slot`, or `ada-placement` with host use) is not found exactly once in this host driver version. The report names the version, the row and the reason | Install a host driver of the R580 major that `install` accepts, for example one from [Supported versions](getting-started.md#supported-versions), then run `install` again. No option skips the check. `install` does not build a module without the change. See [VM video memory](ada.md#vm-video-memory) | An Ada card is selected, and `install` cannot find the place of a VM video memory change in this host driver |
| `rebuild` or `install` refuses because NVIDIA's own module for the kernel release is not built yet (`modinfo -k <release> -n nvidia` finds none). The report names the headers and the `dkms install` step | Install that kernel's headers. Run `sudo dkms install nvidia/<version> -k <kernel>` or `dkms autoinstall -k <kernel>`. Then run `sudo geforce-sriov rebuild --kernel <kernel>` | DKMS did not build NVIDIA's own module for that kernel, for example because its headers were missing. geforce-sriov patches NVIDIA's module, so that module must exist first. Nothing was changed |
| `rebuild` refuses because the Linux driver package that an earlier install kept is missing, because the kept copy of NVIDIA's public kernel module source is missing, or because a kept file changed since. NVIDIA's files are as they were | Run `sudo ./geforce-sriov setup` in the source folder with the option the report names: `--vgpu-bundle PATH` for the Linux driver package, or `--nvkms-source PATH`. That keeps the input again, and `rebuild` works afterwards | The kept copy of the Linux driver package or of the public kernel module source was deleted or altered. A kept file that was altered is **not** used or run. Nothing was changed (exit 3) |
| `rebuild` refuses because this build needs the Linux driver package and no earlier install kept one | Run `sudo ./geforce-sriov setup --vgpu-bundle PATH` in the source folder | The config asks for the host console or host CUDA, but the install that built NVIDIA's module kept no Linux driver package. Nothing was changed |
| `install` or `rebuild` refuses (the `geforce-sriov-driver` step) because the installed module is one geforce-sriov built for the kernel earlier, and it holds no backup of NVIDIA's own module, so an uninstall would have nothing to put back | Run the `dkms install --force nvidia/<version> -k <kernel>` command the report prints, then the command again | The installed `nvidia.ko` is one geforce-sriov built, and its backup of NVIDIA's own module is missing, so a later `uninstall` could not restore it. Nothing was changed (exit 3) |
| `install` refuses (the `geforce-sriov-driver` step) because an earlier run was interrupted while it installed its files and can be neither completed nor undone. The report gives the reason, says that nothing was changed and names the journal it kept | Check the file the reason names, or reinstall NVIDIA's vGPU host driver so that NVIDIA's own files are back. Then delete `/var/lib/geforce-sriov/driver-build.gs-new`, the journal the report names and the install's record of its file changes, and run `install` again | A power loss or kill stopped the commit of `nvidia.ko`, the plugin copy and the record. The next run finishes or undoes it, but it refuses when a file was changed in the meantime, because it cannot tell which state is right |
| `uninstall` exits 1 and reports that NVIDIA's module was not restored, with a reason | Fix the reason the report gives, then run `geforce-sriov-driver --restore`. Or copy `/var/lib/geforce-sriov/stock/<kernel release>/nvidia.ko` over the installed `nvidia.ko` and run `depmod -a <kernel release>`. See [Reverting](driver-patch.md#reverting) for the plugin link and the modprobe file, and [Remove geforce-sriov](#remove-geforce-sriov) | Restoring NVIDIA's `nvidia.ko`, plugin link or modprobe file did not complete, or `uninstall` refused to run `geforce-sriov-driver` because it changed since install. `uninstall` kept `geforce-sriov-driver` and every backup in `/var/lib/geforce-sriov/stock/`. The report gives the reason and two ways to finish |
| `status` reports that the automatic build of the kernel hook failed for a kernel, and names the `rebuild --kernel` command to run | Run the command `status` prints. A successful `rebuild` for that kernel clears the report. The log is in `/var/lib/geforce-sriov/kernel-hook-logs/` | The build that the kernel hook ran after a kernel update did not finish |

### NVIDIA daemons and vGPU types

| Symptom | What to do | Why |
|---|---|---|
| `modprobe nvidia` fails or loads nothing | Run `modprobe --ignore-install nvidia`, or remove the rule | A modprobe.d rule such as `install nvidia /bin/false` blocks it |
| systemd reports that the unit `nvidia-vgpud.service` (or `nvidia-vgpu-mgr.service`) is not found | See [NVIDIA's vGPU daemon units](technical-reference.md#nvidias-vgpu-daemon-units) | NVIDIA's unit files are not installed |
| `nvidia-vgpud` fails its start check | Run `geforce-sriov check --daemon-ready` to read the reason, then `geforce-sriov activate` with no VM running | `check --daemon-ready` refused: the activation lock is set, a selected card is missing, its VFs are not all enabled and bound to `nvidia`, or a BAR is unassigned |
| VFs exist but no vGPU types appear | Run `activate`, which restarts both daemons in order. If the patched plugin copy is not installed, run `sudo geforce-sriov rebuild` first. Then check that `bdfs` lists the card and read the hook lines of the journal | `nvidia-vgpud` or `nvidia-vgpu-mgr` did not start at boot (`journalctl -b -u nvidia-vgpud -u nvidia-vgpu-mgr`; the finish unit does not start them again), `nvidia-vgpud` started before the VFs, or the hook skipped the card |
| `status` reports that a drop-in file sets `LD_PRELOAD` for `nvidia-vgpud` (or `nvidia-vgpu-mgr`) and overrides the geforce-sriov identity hook | Remove that drop-in, or point its `LD_PRELOAD` at the hook path `status` names, then run `systemctl daemon-reload` and `activate` with no VM running | Another drop-in of that unit preloads its own library, and systemd keeps the last `LD_PRELOAD`, so the identity hook is not loaded |
| `check` reports that a VF still has its old type after a change to the GPU's configured type | Stop the VMs on the GPU. Run `activate` to update types for libvirt, plain QEMU or a Proxmox keeper card. On Proxmox, also make sure the VM's `mdev=` field names the new type before starting the VM | The config names a new type. Proxmox uses the type named in the VM's `mdev=` field |
| The VF of a stopped Proxmox VM stays at type 0 even though its GPU has its frame-rate cap off (`frame_rate_cap.ADDRESS=off`) | Check `systemctl status geforce-sriov-retype.path` and `journalctl -u geforce-sriov-retype.service`. Run `sudo geforce-sriov retype` to retry the keeper or `sudo geforce-sriov activate` to apply the card's settings again | Proxmox clears the type at stop. Type 0 is normal with NVIDIA's default cap. With the cap off, the keeper restores the type and cap on the idle VF ([Frame-rate cap on Proxmox VE](vms.md#frame-rate-cap-on-proxmox-ve)) |
| `check` warns that the generated vGPU type table is not the one activation writes now | Reboot: the boot's activation writes the table again before NVIDIA's daemon reads it. `sudo geforce-sriov activate` writes it at once, and NVIDIA's driver reads it at the next boot | A card was swapped or its memory reads differently, the selection changed, NVIDIA's `vgpuConfig.xml` changed, or the installed build gained or lost the `type-table-accept` row. Such a table can offer types that do not start on the card |
| `check` or `status` fails: the identity hook presents a GPU to nvidia-vgpud with a subsystem the vGPU type table has no section for, or the environment file gives the hook a subsystem it refuses | Reboot, or run `sudo geforce-sriov activate` with no VM running and then reboot: activation writes the table and the environment file again, in one step, before NVIDIA's daemon reads them | The table (`/var/lib/geforce-sriov/vgpuConfig.xml`) or the environment file (`vgpud-type-table.env`) was changed by hand, so the two no longer agree. NVIDIA's daemon picks a GPU's types by the subsystem the hook shows, so it offers that GPU no type |
| `check` (or the activation log) says that NVIDIA's daemon refused N type entries for a GPU, or that it publishes fewer of the generated table's types than the table holds | When the line says the build record does not list the `type-table-accept` row, run `sudo geforce-sriov rebuild`, then reboot. When it says the record lists the row, run `sudo geforce-sriov report` and paste the report into a [compatibility report](https://github.com/noon-at-cgn/geforce-sriov/issues/new?template=compatibility-report.yml) | NVIDIA's daemon checks each entry of the type table and drops the type of an entry it refuses (its journal logs `failed to set vGPU config information: 25`); it keeps going, so the list is shorter, or empty. The `type-table-accept` row of the driver build lets it accept the generated entries. `check` compares the types `nvidia-smi vgpu -s -v` reports for the GPU with the entries of its section in the table NVIDIA's driver registered at this boot |
| `check` warns that nvidia-smi could not read a GPU and that Proxmox VM starts fail for the same reason, naming `libnvidia-ml.so.1` | Read the reason in the line. A `Driver/library version mismatch` means the library is of another version than the loaded driver: reboot after an update, or install NVIDIA's vGPU host package again so that its own `libnvidia-ml` is in place | Proxmox checks the vGPU type through NVIDIA's management library (NVML), the same library `nvidia-smi` loads, so a library that cannot read the GPU stops every VM start |

### VMs and guests

| Symptom | What to do | Why |
|---|---|---|
| VM does not start, or the start fails with an error about the vGPU type | Run `geforce-sriov check`, put the VM on a lower VF or pick a smaller type, and make the daemons ready with `activate`. If the patched plugin copy is not installed, run `sudo geforce-sriov rebuild` first. See [Choosing a vGPU type](configuration.md#choosing-a-vgpu-type) | The type does not fit the free memory, or the VFs or daemons are not ready |
| A VM on one VF fails to attach. The guest reports that it cannot attach the GPU, with the `RmInitAdapter` error `0x22:0x65` | Stop the VM, then run `sudo geforce-sriov retype VF`. It sets the VF's vGPU type to 0 and then to its type again while `nvidia-vgpu-mgr` runs, and reads it back. Start the VM again. It refuses while a running VM holds the VF | That VF is in a state NVIDIA's driver cannot start a guest on. The other VFs are fine |
| A Linux guest fails to initialize the adapter with `RmInitAdapter failed! (0x22:0x65:776)`, after `Communication setup with GSP plugin failed`. `/proc/driver/nvidia/version` names the `Open Kernel Module` | Run the guest tools from a disc that carries NVIDIA's guest driver: `sudo sh /mnt/linux/install.sh --existing=replace`. Without such a disc, remove the driver (`nvidia-uninstall`) and install it with `sh NVIDIA-Linux-x86_64-<version>-grid.run --dkms --kernel-module-type=proprietary`. Restart the VM | NVIDIA's installer picked its open kernel module, which has no `RMSetVgpuGspPluginOffloadMode` and so waits for a GSP plugin this host does not run. The guest needs NVIDIA's proprietary kernel module |
| NVIDIA's installer stops in a Linux guest with `linux/of_gpio.h: No such file or directory` (in `/var/log/nvidia-installer.log`); the guest tools say it needs the kernel header `linux/of_gpio.h`, which this kernel does not have | Start the guest with a kernel of 7.0 or older, for example the LTS kernel of the distribution, and run the guest tools again | NVIDIA's guest driver 580.159.03 includes a kernel header that Linux 7.1 removed |
| A kernel update in a Linux guest stops with `pahole.sh: Permission denied` in NVIDIA's DKMS rebuild, and the kernel package stays half configured (`dpkg -l` shows `iF`) | Run as root: `chmod +x /usr/src/nvidia-<version>/pahole.sh && dpkg --configure -a`. A newer pahole does not help | NVIDIA's .run guest driver installs `/usr/src/nvidia-<version>/pahole.sh` without its execute bit, and guest kernels whose headers build module BTF (6.12 and newer, for example Debian bookworm-backports and Debian 13) run it. The guest tools of this version set the bit when they run |
| An Ada VM on a card the host uses (host display or host CUDA) does not start. The vGPU manager log reports a failed allocation of guest framebuffer memory, NVOS status `0x51` and a failed configuration step with `0x1a`, and the kernel reports a failed start with status `0x1` | Stop or close the host programs that use that card's video memory, then start the VM again. It starts once memory is freed | On an Ada card with host use, a VM needs one contiguous free piece of video memory of its size, and the card has none because it is full or fragmented. See [VM video memory](ada.md#vm-video-memory) |
| A command stops with `line N: display must be boot-gpu or off` | Change the line in `/etc/geforce-sriov/config` to `display=boot-gpu` or `display=off`, then run `sudo geforce-sriov setup` | The config file holds a value that 0.5.0 refuses, such as `display=auto`, `display=on` or `display=boot` from 0.4.x, with no alias. `boot-gpu` shows the console and desktop on the boot display GPU only, as `display=boot` did. `auto` and `on` were removed: NVIDIA's display module hangs the host GPU setup when it takes a GPU that is not the boot display |
| A command stops with `line N: host_desktop must be on or off` | Change the line in `/etc/geforce-sriov/config` to `host_desktop=on` or `host_desktop=off`, then run `sudo geforce-sriov setup` | The config file holds a value that 0.5.0 refuses, such as `host_desktop=auto` from an older version. `auto` was removed |
| A command stops with `host_desktop=on needs display=boot-gpu` | Set `display=boot-gpu` in `/etc/geforce-sriov/config`, or set `host_desktop=off`, then run `sudo geforce-sriov setup` | The desktop draws on the host console of the boot display GPU, so it needs the host console on |
| A VM with a large vGPU type does not start on the GPU that draws the host desktop. The vGPU manager log reports `Failed to alloc guest FB memory` | Stop the desktop (`sudo systemctl stop display-manager`), start the VM, then start the desktop again. Or choose a smaller type | The host desktop uses video memory on that GPU. See [The host display and NVIDIA's defaults](host.md#the-host-display-and-nvidias-defaults) |
| Windows guest shows Code 43 | Install NVIDIA's vGPU guest driver from the same vGPU software release as the host driver and run `install.cmd` from the guest tools. See [Guests](vms.md#guests). After you change the VF or the attach form of the VM, run `install.cmd` again: the new device has a new display-class key without the value | The guest has a bare-metal or Data Center driver instead of the vGPU guest build, or lacks `RMSetVgpuGspPluginOffloadMode=0` |
| Windows guest shows Code 43 after a change to the VM's hardware, such as turning the Proxmox VE Display option on or off | Run `install.cmd` from the guest tools CD again. It writes the driver setting into the new device's display class key and restarts the adapter. Or undo the hardware change. See [Windows guest](vms.md#windows-guest) | The change moved the vGPU to another PCI slot, so Windows sees it as a new device whose display class key lacks `RMSetVgpuGspPluginOffloadMode=0` |
| Windows guest shows Code 43 after the VM's attachment of the VF changed (a different VF, or a root port added or removed; `vm check` reports it once after the change), with the guest driver and its setting correct | Do this before changing anything else:<br>1. In the guest, remove the stale device. In Device Manager, choose View, Show hidden devices, then Uninstall device on the NVIDIA display adapter (and on a greyed-out copy of it). Or in an administrator prompt, run `pnputil /remove-device <InstanceId>` (`Get-PnpDevice -Class Display` lists it).<br>2. Scan again. In Device Manager, choose Action, Scan for hardware changes. Or run `pnputil /scan-devices`. Windows installs the driver again from its store. When the guest tools blocked driver installs for the vGPU device, run `install.cmd` instead: it lifts the block, scans and sets the block again.<br>3. Restart the guest | Windows keeps the failed device instance of the earlier attachment |
| A Windows guest's license drops to Unlicensed (Restricted) 20 minutes after the driver loads, and NVIDIA's licensing log in the guest reports a clock windback (`Clock windback has been detected`). The guest's clock is off by hours after each start until Windows Time corrects it | Give the VM Proxmox's clock default with `qm set VM --delete localtime` (on libvirt, `<clock offset='localtime'/>`). Set the Windows time zone to the host's. If you set `RealTimeIsUniversal` in the guest yourself, remove it. Then shut Windows down and start the VM again. See [What attach changes](vms.md#what-attach-changes) | Windows reads the VM's clock as local time in its own time zone. When the clock holds UTC, or another time zone, Windows starts off by the difference. Windows Time winds the clock back, and NVIDIA's licensing refuses the license after a clock windback |

### Display and desktop

| Symptom | What to do | Why |
|---|---|---|
| The desktop or login screen does not start on the boot display GPU while the host desktop is off. The X server log says it failed to load the `nvidia` module | Move the old `/etc/X11/xorg.conf` away and start the display manager again. X then picks its generic `modesetting` driver on its own and needs no configuration | An old `/etc/X11/xorg.conf`, such as one left by a desktop NVIDIA driver, names `Driver "nvidia"`. NVIDIA's vGPU host package has no X driver, so X cannot start |
| `activate` reports that the boot display GPU is selected and that the installed build of NVIDIA's module has no display modules | Run one of the commands the report prints: the build again with the display modules, or `sudo geforce-sriov rebuild`. Then power the machine off and on. Or turn the host display off with `sudo geforce-sriov setup --display=off`, or select another GPU instead | The host display is on for the boot display GPU, but the installed build was made without the display modules, so releasing the console would leave the host with none |
| The login screen does not appear after an install with the host desktop | Log in on a text console or over SSH, run `sudo ./geforce-sriov setup --host-desktop=off` in the source folder, then restart the display manager. See [Host desktop](host.md#host-desktop) | NVIDIA's graphics driver could not start the display server |
| The login screen does not come back on the card that draws the host desktop after VMs started on it. `systemctl status display-manager` says `Start request repeated too quickly`, and the X server log says `AddScreen/ScreenInit failed for driver 0` | Stop a VM on that card, then run `sudo systemctl reset-failed display-manager` and `sudo systemctl start display-manager`. To keep it from happening again, choose a smaller type or fewer VMs for the card, or turn the host desktop off (`sudo geforce-sriov check` names the numbers). If `nvidia-smi` then takes many seconds or VMs on the card fail to start with `status: 0x65`, power the machine off and on | The VMs took the video memory the display server needs, so it fails at start. The package's display-manager drop-in stops the restarts after 5 starts in 2 minutes. Without that limit the display manager starts it again every few seconds, which can leave NVIDIA's driver on the card degraded until a power cycle. See [The host display's video memory](configuration.md#the-host-displays-video-memory) |

## activate and check

`activate` and `check` act on every selected card.
After a manager restart or a re-probe of any card's PF outside `activate`, do this:

1. Stop the VMs on every card.
2. Set their VFs' types to `0`.
3. Run `activate` again.

A udev rule or a service that writes `on` to the VFs is no replacement.

Running `activate` on a host that is already active does not disturb running VMs.
It changes nothing when every VF is ready.
Otherwise it only sets the missing types and VF power state, or loads a missing display or CUDA module. It does not restart the daemons.
After a run that stopped halfway, the leftover `/run/geforce-sriov/activating` file makes `activate` take the full path again.

`activate` sets the activation lock before it removes a card.
If a PF does not come back to `nvidia`, it exits 5, leaves the lock set and powers none of that card's VFs.
See [The activation lock](#the-activation-lock) for recovery.
Any other stop after it has restarted NVIDIA's daemons exits 1.

To undo the VF power and type settings, see [Turn features off](#turn-features-off).
To change the selected GPUs or the display setting, run `sudo geforce-sriov setup`.

The supported generations are Ampere, Ada and Blackwell. See [Ampere](ampere.md), [Ada](ada.md) and [Blackwell](blackwell.md).

| Situation | What to do | Why |
|---|---|---|
| `activate` exits with status 3 | Fix what the report names, then run `activate` again | A check failed and nothing was changed |
| `activate` exits with status 5 | Power the machine off and on, run `geforce-sriov status`, then `sudo geforce-sriov activate --clear-lock`. See [The activation lock](#the-activation-lock) | The activation lock was set, or the PF did not come back to `nvidia` after the rescan |
| `activate` refuses because VFs have a vGPU type set, and restarting NVIDIA's vGPU daemons would clear it and end any VM that uses it. The report lists one line per VF | Stop the VMs that use those VFs. Run the `for f in …; do echo 0 > /sys/bus/pci/devices/$f/nvidia/current_vgpu_type; done` line the refusal prints, then run `activate` again. The line names every such VF, including those past the eighth that the list only counts | A vGPU type is set on a VF, and the manager restart would clear it and end any VM that uses it |
| `activate` refuses because a GPU that is not selected has VFs enabled | Stop the VMs on that GPU and disable its VFs with NVIDIA's `sriov-manage -d <PF>`, then run `activate` again | The daemon restart is host-wide |
| A leftover `/run/geforce-sriov/activating` marker: `status` reports that the file exists (`activate` is running or did not finish) and exits 1, and `check` reports not ready until `activate` succeeds | When no `activate` is running, stop every VM that uses a vGPU and run `activate` again. The leftover file does not block it, and a successful run removes it. Start no VM until `check` passes | An earlier `activate` did not finish, or one is running |
| `activate` refuses because of `driver_override` on a PF | Run `echo > /sys/bus/pci/devices/<PF>/driver_override`, then run `activate` again | A `driver_override` is set on the PF |
| `status` lists a card among the NVIDIA GPUs that are not selected, with no driver and `driver_override` set to `geforce-sriov-released` | Nothing is needed. To ask `nvidia` to bind the card again until the next boot, run `echo > /sys/bus/pci/devices/<BDF>/driver_override`, then `echo <BDF> > /sys/bus/pci/drivers_probe`. A card the driver still cannot start stays without a driver. With VFs on the host, run `geforce-sriov check` afterwards. See [A GPU that NVIDIA's driver cannot start](host.md#a-gpu-that-nvidias-driver-cannot-start) | NVIDIA's driver could not start that card at boot, so geforce-sriov released it. No driver binds it |
| `activate` exits with status 1 because NVIDIA's driver does not grant the unbind lock (`unbindLock`), and reports where it stopped | Stop the program that holds the GPU. Then read `nvidia/current_vgpu_type` of every VF and write `0` to any that is not `0`, because `activate` sets a type on every VF and refuses while one is set. Run `activate` again | A program still holds the GPU, such as `nvidia-smi` loops, `nvidia-persistenced` or a CUDA program. The cards before it may already have their VFs, but `check` reports every card as not ready until `activate` succeeds |
| `check` reports a VF as not ready with `power/control=auto` or `runtime_status=suspended` | Start no VM. Stop the VMs on every card, set every VF's type to `0`, and run `activate` again | A manager restart or a PF re-probe put VFs back to `auto`, and a re-probe on one card did so for the other cards' VFs too |

## The activation lock

The activation lock stops activation from running again after an unfinished attempt, until you do a cold power cycle and clear the lock.
`geforce-sriov activate` writes `/var/lib/geforce-sriov/prepare-attempt` before it changes a card's bus state. It removes the file once every selected card is back in a known state.
The file stays if activation is interrupted, for example by a reset or power loss, or if a card does not come back.
A stop with every card in a known state removes it. If `sriov-manage -e` fails because a program holds the GPU, the PF stays on `nvidia` with no VF. `activate` then names that program and leaves no lock, so it runs again in the same boot once the program is gone. That case needs no power cycle.
While the file exists:

- The boot unit and `geforce-sriov activate` refuse to run and exit with status 5.
- `geforce-sriov livepatch` refuses to load when the lock is from this boot or has an unknown boot ID. A lock from an earlier boot does not block that early load.
- `geforce-sriov status` reports it as a failure.

`install` and the boot unit's `activate --boot` remove a lock whose recorded boot ID is not this boot's, and report that they did.
A lock of this boot, and a lock with no readable boot ID, stay and keep refusing. Run by hand, `activate` refuses on any lock, so clear it as below.

To clear the lock:

1. Power the machine fully off and on.
2. Boot and run `geforce-sriov status`.
   Check that every selected card is present.
3. Run `sudo geforce-sriov activate --clear-lock`.
   It refuses with status 5 if the unfinished attempt was made in the current boot.
   It can only detect a changed boot ID, not whether the reboot was a full power-off. Make sure you powered the machine fully off.
4. Decide what to change, then run `sudo geforce-sriov activate`. See [Turn features off](#turn-features-off).

```mermaid
flowchart TD
    cold["Cold power cycle"] --> status["Boot and run status"]
    status --> present["Confirm selected cards present"]
    present --> clear["activate --clear-lock"]
    clear --> change["Choose changes, then run activate"]
```

If activation is refused after it had already unbound the card's HDMI audio function, it gives that function back through the kernel's generic probe (`/sys/bus/pci/drivers_probe`), which binds `snd_hda_intel` again, but only if the function is still present, unbound and the same device. The same probe gives the audio back after `sriov-manage -e` left it without a driver.
Otherwise it reports the residual state and leaves the function alone.

<a id="the-console-of-the-boot-display-gpu"></a>

## The screen goes blank

The boot display GPU is the card that shows the startup screen and the text console.

With the host display off, the default, a dark monitor after activation is expected. The startup screen and the kernel messages appear as usual, and then the monitor goes dark or stays on the startup text. When activation removes the card, the monitor stays dark until the next boot. Just before it releases the screen, `activate` writes a short note there that says how to reach the host and how to turn the display on, so a screen that keeps its last image shows that note. The host keeps running:

1. Log in over SSH, or open the Proxmox VE web interface at `https://<this host's address>:8006`.
2. Run `sudo geforce-sriov status`. Its host display lines say the same.
3. To show the host console on that monitor again, run `sudo geforce-sriov setup --display=boot-gpu` ([With the host display on](host.md#with-the-host-display-on)).

Without network access to the host, add `geforce_sriov.skip` to the kernel command line in the boot menu. That boot skips both boot units, so the monitor keeps the text console. See [Turn features off](#turn-features-off) for the steps.

With the host display on, `activate` gives the console of a selected boot display GPU to NVIDIA's display modules. See [The boot display GPU](technical-reference.md#the-boot-display-gpu).

While `activate` works on the boot display GPU, the monitor can go dark for a short time. If it stays dark after `activate` ends, the card lost the console:

1. Log in over SSH. SSH and the journal keep working, so you can read the journal from another machine.
2. Run `sudo geforce-sriov status` and follow its line for the display.
3. If the monitor is still dark, power the machine fully off and on, then run `sudo geforce-sriov status` again.

What to know:

- If `activate` stops before it removes the card, it says why (for example, that the card's console is in use) and removes nothing. It leaves no activation lock.
- When the boot unit stops that way, with nothing changed, or after it removed its lock because the GPU state is known (for example, a program held the GPU in every `sriov-manage` run), the display manager starts. The unit may show as failed, and the journal has the reason. The VFs do not exist, and `check` says so. Fix the reason, then run `activate`. A stop that left the activation lock or an unknown state keeps the display manager off. A successful `activate` resets the unit and starts the display manager.
- When `activate` stopped the display manager and the unit skips its start because the activation lock is still set, `activate` says so plainly. The console stays dark until you power the machine fully off and on and run `sudo geforce-sriov activate --clear-lock`, then `sudo systemctl start` the display manager unit. `activate` does not start it past that condition, because starting a display server on cards in an unknown state is what the condition prevents.
- `activate` fails at once, naming the card and pointing to `geforce-sriov report`, when NVIDIA's vGPU manager reports that card as not supported by vGPU. `check` shows the same line while a VF of that card is not ready. Run `sudo geforce-sriov report` and see [Compatibility reports](compatibility.md).
- After it tries the removal, `activate` does not give the console back, because the BARs may have moved. With the host display on, the console stays with the display modules until the next boot. With it off, the monitor stays dark until the next boot. Leave the framebuffer and the PCI bus to `activate`.
- Stopping the display manager ends the running desktop session, so save your work first. The boot unit does not stop it.
- When the installed build has no display modules, `activate` stops and nothing changes. See the row about the boot display GPU and the missing display modules in [Display and desktop](#display-and-desktop).

A card that does not come back follows [the one rule](#the-one-rule): cold power cycle, and no second rescan.

## Logs

Read these to find out why something failed:

- Boot units, also printed on the console: `journalctl -b -u geforce-sriov-livepatch.service -u geforce-sriov-activate.service -u geforce-sriov-activate-finish.service`
- Driver step of `install`, including NVIDIA's build: `/var/lib/geforce-sriov/driver-step.log`
- Kernel module: `journalctl -k -b | grep geforce_sriov`
- Identity hook: `journalctl -b -u nvidia-vgpud.service | grep geforce-sriov-hook`
- NVIDIA daemons: `journalctl -b -u nvidia-vgpud.service -u nvidia-vgpu-mgr.service`
- Current state: `geforce-sriov status`

### Expected messages

These messages can appear during normal operation. They do not mean a failure.
The messages of NVIDIA and QEMU can change between versions, so the table describes them instead of quoting them.

| When | What you see | What it means |
|---|---|---|
| `install --dry-run` before `install` | An informational line that the config file is absent, and a warning that the livepatch module `geforce_sriov` for the running kernel was not found | Nothing is installed |
| `install` | DKMS prints its signing details: the sign command, the signing key and the public certificate (MOK) | DKMS signs the module with its own key |
| `activate` (kernel log) | The kernel reports that it cannot assign a VF BAR | Transient during the rescan. `status` reports the final state |
| [`activate`](technical-reference.md#activate), creating the VFs | A write error that says no such device, from an `echo` in `sriov-manage` (`line 148`), once per card | Printed by NVIDIA's script when it offers the card's HDMI audio function to `nvidia`, which refuses it. `activate` judges the result from sysfs and then binds the audio function to `snd_hda_intel` again (`audio function bound to snd_hda_intel again`) |
| `activate`, creating the VFs (kernel log) | `pci-pf-stub` reports for the PF that the driver left SR-IOV enabled after remove | `sriov-manage` moves the card through `pci-pf-stub` on its way to `nvidia` |
| `activate`, creating the VFs (kernel log) | `snd_hda_intel` reports for the card's audio function that the GPU sound was probed but is not operational, and suggests a quirk for `driver_denylist` | Printed when `snd_hda_intel` probes the card's HDMI audio function, after the rescan and again when activation gives the function back after the enable. vGPU does not use it |
| `activate`, creating the VFs | The device nodes `/dev/nvidia0` and `/dev/nvidiactl` appear | `sriov-manage` runs `nvidia-smi -pm 1`, which turns on persistence mode |
| [`activate`](technical-reference.md#activate) | `nvidia-vgpud` exits successfully without staying active, and the hook logs its entries twice | NVIDIA's unit is one-shot, and starting `nvidia-vgpu-mgr` runs `nvidia-vgpud` again |
| VM start | QEMU warns for each VF that it could not enable error recovery for the device | Printed by QEMU. On Proxmox, `qm start` prints it |
| VM start | QEMU warns for each VF that VFIO dma-buf is not supported in the kernel, so PCI BAR IOMMU mappings may fail | Printed by QEMU. On Proxmox, `qm start` prints it |
| A guest driver loads | The `nvidia-vgpu-mgr` journal has a few error lines from the manager's log, the last one about a failure to set the guest license state in the host | Logged by NVIDIA's manager. License each guest with your own NVIDIA license |

## Turn features off

To skip both boot units for one boot:

1. In GRUB, press `e` on the boot entry.
2. Append `geforce_sriov.skip` to the `linux` line and boot.

Neither unit runs on that boot, and `nvidia-vgpud` does not start.
That boot has no NVIDIA driver at all, for every NVIDIA GPU, because the package keeps udev from loading it. `check` runs no NVIDIA tool there: it reports `NOT READY` and names the switch. Run `modprobe nvidia` if you need the driver.

For longer-lasting changes, use the switches below. Most are keys in `/etc/geforce-sriov/config`, read by the next `livepatch` and `activate` run. A few rows give a command, an install option or a kernel command-line setting instead.

| Symptom or wish | Change |
|---|---|
| VF enable or `nvidia-vgpu-mgr` start does not complete on your host | Set `ari=off` to turn off the revealed ARI capability. Try this first |
| `pci=noari` is on the kernel command line | Nothing. The CLI notices it and loads the module with `ari=0` |
| The kernel scans every slot below the port, with `pci=pcie_scan_all` or an x86 platform quirk | Nothing. ARI stays off automatically, and SR-IOV and the VF count are unaffected |
| PF interrupts misbehave, or after any PF reset or AER recovery | Set `msix=off`. A PF reset re-hides MSI-X and silently stops its interrupts until the next cold boot |
| You want fewer VFs per card | Run `sudo geforce-sriov setup` and choose "Change the VFs and vGPU types of one card", or set `vfs.ADDRESS=N` in the config. Then reboot the machine. `activate` creates the configured count. A lower count needs only the reboot, on every generation. A higher Blackwell count set in the config by hand also needs `sudo geforce-sriov rebuild` before the reboot; `setup` does it itself |
| Stop the identity rewrite for a card | Run `sudo geforce-sriov setup` and leave the card out of the selection. The hook rewrites only the GPUs that `bdfs` lists, and it has no switch of its own |
| Undo the VF power setting | Run `echo auto > /sys/bus/pci/devices/<VF>/power/control`. No reboot needed. On Ada, re-attaching a VM after a stop then fails again in the guest with the `RmInitAdapter` error `0x11:0x45` |
| Undo the VF type | With the VM stopped, run `echo 0 > /sys/bus/pci/devices/<VF>/nvidia/current_vgpu_type` |
| Draw the host desktop on the CPU again | Run `sudo ./geforce-sriov setup --host-desktop=off` in the source folder. It sets `host_desktop=off`, removes the graphics libraries and programs it installed and puts back the files it set aside, with no rebuild and no reboot. Then restart the display manager. See [Host desktop](host.md#host-desktop) |
| Remove NVIDIA's CUDA libraries and `nvidia-uvm` from the host | Run `sudo ./geforce-sriov setup --host-cuda=off` in the source folder. It builds the module without `nvidia-uvm`, removes the CUDA libraries and the programs, and puts back the files it set aside. `rebuild` does **not** remove them. See [Host CUDA](host.md#host-cuda) |
| Leave the host console out | This is the default. On a host where it is on, run `sudo geforce-sriov setup --display=off`, or set `display=off` and run `sudo geforce-sriov rebuild`. This builds NVIDIA's module again, and the console of the boot display GPU is no longer handed over |
| Back to NVIDIA's stock files | Point `libnvidia-vgpu.so` back at `libnvidia-vgpu.so.<version>` of your host driver and put back your stock `nvidia.ko`, then reboot the machine. See [Reverting](driver-patch.md#reverting). The stock module refuses the Ada card on a vGPU host |

`setup` takes the two kernel switches too. Run `sudo ./geforce-sriov setup --ari=off --msix=off` in the source folder. They apply to Ampere and Ada cards, which hide ARI and MSI-X on their VFs. A Blackwell card shows both itself, so they do not change it.
The module fixes its parameters when it loads, so reboot the machine after you change them.

### Remove geforce-sriov

Run:

```sh
sudo geforce-sriov uninstall
```

`uninstall` works in this order:

1. With `--unload`, it first disables the VFs of the selected cards (`sriov-manage -d`, the same step `activate` uses). It then disables the livepatch, waits for its transition and runs `rmmod geforce_sriov`.
   Nothing is removed if either of these is true:
   - A running VM holds a VF. Stop the VM, then run `uninstall --unload` again.
   - An activation was interrupted, so the card state is unknown. Power the machine off and on instead.

   Without `--unload`, the livepatch stays loaded until the next boot, which is then an ordinary boot.
2. It disables `geforce-sriov-livepatch.service` and `geforce-sriov-activate.service` and removes the DKMS module.
3. It undoes the driver step. See [Reverting](driver-patch.md#reverting).
   NVIDIA's own `nvidia.ko` is restored, `libnvidia-vgpu.so` points back at `libnvidia-vgpu.so.<version>` of your host driver, and `/etc/modprobe.d/geforce-sriov-nvidia.conf` and `/etc/modprobe.d/geforce-sriov-registry.conf` are removed.

   Once the stock module is back, `uninstall` removes the running kernel's backup in `/var/lib/geforce-sriov/stock/`. It also removes `/var/lib/geforce-sriov/build/` and `/var/lib/geforce-sriov/stock/` when they are empty.
   Other kernels' backups stay. For each one, `uninstall` prints a restore line for that kernel release. The line is a `cp … && depmod -a <kernel release>` command that puts NVIDIA's module back for that kernel.

   If the restore fails, `uninstall` removes the other installed files but keeps `geforce-sriov-driver` and every backup in `/var/lib/geforce-sriov/stock/`.
   It reports that NVIDIA's module was not restored and why, gives two ways to finish by hand, and exits 1.

   `uninstall` runs `geforce-sriov-driver --restore` only if the script is unchanged since install.
   If the script changed, `uninstall` keeps it and does not run it.
   The report then tells you to check the script, or to put the installed copy back with `sudo ./geforce-sriov install` in the source folder, and run `uninstall` again.
4. It deletes installed files only when their SHA-256 is unchanged. These files are:
   - the kernel hook in `/etc/kernel/postinst.d` and `/etc/kernel/header_postinst.d`
   - the apt snippet `/etc/apt/apt.conf.d/99geforce-sriov`
   - the `kernel-install` plugin
   - the pacman hook and the hook script
   - NVIDIA's CUDA and graphics libraries and programs, and the X output-class file. Each file that `install` set aside for them is put back: a diverted file of a Debian package through `dpkg-divert --remove`, any other file from `/var/lib/geforce-sriov/backup/`
   - the other modprobe files
   - the card selection record `/var/lib/geforce-sriov/selection`

   For the other files, including an edited `/etc/geforce-sriov/config`, it reports each one as kept because it changed since install.
   It also removes the driver step's log `/var/lib/geforce-sriov/driver-step.log`, the kernel hook's logs and failure reports, the record `/var/lib/geforce-sriov/vm-seen`, and `/var/lib/geforce-sriov/` itself when nothing is left in it.
   A previous copy of an installed file (`*.gs-prev`) never outlives an `install` run. `uninstall` removes one that a killed run left.

   Two directories in `/var/lib/geforce-sriov/` stay. When `uninstall` ends, it names each with its `rm -r` command:
   - `/var/lib/geforce-sriov/nvidia`, NVIDIA's host driver package as `install` extracted it.
   - `/var/lib/geforce-sriov/vm-backups`, the copies of VM definitions that `vm attach` and `vm detach` saved. You can put back a VM that still names a GPU from them.

   Delete both with `rm -r /var/lib/geforce-sriov/nvidia /var/lib/geforce-sriov/vm-backups` when you do not need them.

   The module that `uninstall` puts back is NVIDIA's own, and it refuses GeForce cards. After the reboot, those cards have no NVIDIA driver until you install one that supports them. `modprobe nvidia` does not change that.
5. It keeps the activation lock `/var/lib/geforce-sriov/prepare-attempt`, if set, because an unfinished activation still needs a cold power cycle. The installed command is gone after `uninstall`. After the cold power cycle, run `sudo ./geforce-sriov activate --clear-lock` from the unpacked release folder, or let the next `install` clear it.
6. It removes the version stamp `/var/lib/geforce-sriov/format` last, and only when every step above succeeded.
   When a step failed, the stamp stays. Fix the cause and run `uninstall` again. A stamp that stayed does not make `install` of the same version refuse.

## What not to do

- Do not unload `nvidia`, `nvidia_vgpu_vfio` or `geforce_sriov` while VFs exist.
- Do not write `sriov_numvfs` by hand. NVIDIA requires its `sriov-manage` script, and the VF count must stay within the presented count.
- Do not reset the PF while MSI-X is in use, for example through `/sys/bus/pci/devices/<PF>/reset`.
- Do not unbind the boot display's framebuffer, remove the card or rescan its bus yourself. `activate` hands the console over after its own checks.
- Do not delete or replace NVIDIA's modules by hand while geforce-sriov is installed. Run `uninstall`, which puts NVIDIA's own modules back.
- Do not treat IOMMU groups split by an ACS override as isolation between guests. The override changes the kernel's grouping, not what the hardware can reach.
