# What geforce-sriov installs and changes

This page lists every part of geforce-sriov, what it changes on your host and in your VMs, and how to remove it. Read it before you install if you want to know what you are letting onto your machine. See the [Technical reference](technical-reference.md) for exact files, byte patterns and failure behavior.

## Contents

- [The parts at a glance](#the-parts-at-a-glance)
- [From install to a running VM](#from-install-to-a-running-vm)
- [On the host](#on-the-host)
- [At each host boot](#at-each-host-boot)
- [Inside the VM: the guest tools](#inside-the-vm-the-guest-tools)
- [Removing geforce-sriov](#removing-geforce-sriov)
- [What geforce-sriov never does](#what-geforce-sriov-never-does)
- [See it yourself](#see-it-yourself)

## The parts at a glance

```mermaid
flowchart TD
    PKG["geforce-sriov on the host"] --> MOD["Boot module: shows the kernel the card's VFs"]
    PKG --> DRV["Your NVIDIA host driver, rebuilt with small patches"]
    PKG --> SVC["Boot services: bring the VFs up at each boot"]
    MOD --> VF["VFs: one slice of the card per VM"]
    DRV --> VF
    SVC --> VF
    VF --> VM["Your VMs"]
    ISO["Guest tools disc"] --> VM
```

A *VF* (virtual function) is a slice of the card that the PCIe standard SR-IOV defines. Each VF backs one vGPU, and each vGPU goes to one VM.

geforce-sriov has two halves:

- **The host part.** It installs from the release tarball and changes the host.
- **The guest tools.** They are a disc image that you run inside each VM. They change only that VM.

## From install to a running VM

```mermaid
flowchart TD
    A["Run setup: it checks the host and shows a plan"] --> B["Confirm: setup installs"]
    B --> C["Reboot"]
    C --> D["Boot services create the VFs"]
    D --> E["vm attach gives a stopped VM a VF and the guest tools disc"]
    E --> F["Start the VM and run the guest tools"]
    F --> G["Add your NVIDIA license"]
    G --> H["check on the host, nvidia-smi in the guest"]
```

See [Getting started](getting-started.md) for each step.

## On the host

Every file that `install` writes is listed with its SHA-256 in `/var/lib/geforce-sriov/installed-files`. `uninstall` removes a file only while it still matches that list, so a file you edited stays.

### The program

- **What it is:** the `geforce-sriov` command and its helpers: `geforce-sriov-driver`, `geforce-sriov-patch`, the `gs-driver-*.sh` scripts and the `driver-patches/` folder.
- **Why:** `setup` plans the install, and the other commands check, activate and remove.
- **What it changes:** files under `/usr/local/bin/`, plus an example config in `/usr/local/share/geforce-sriov/`.
- **How to remove it:** `sudo geforce-sriov uninstall`.

### The settings file

- **What it is:** `/etc/geforce-sriov/config`. It lists the GPUs you selected and your choices, such as the VF count and the vGPU type.
- **Why:** the boot services and the identity hook read it.
- **How to remove it:** `uninstall` removes it while it is unchanged.

See [Configuration file](configuration.md#configuration-file) for the keys.

### The boot module

- **What it is:** a small kernel module, `geforce_sriov`. It is a *livepatch*: while it is loaded, it replaces three kernel functions that find and read a card's PCI capabilities (`pci_find_ext_capability`, `pci_read_config_word` and `pci_write_config_word`).
- **Why:** Ampere and Ada cards hide their SR-IOV capability, so Linux does not know the card can be split into VFs. A Blackwell card shows the capability but can report too few VFs. With the module, the kernel sees the SR-IOV capability and the VF count you chose. It does this only for the cards you selected. Every other device reads as before.
- **What it changes:**
  - its source in `/usr/src/geforce-sriov-0.5.0/`, built by DKMS for each kernel;
  - on Ampere and Ada cards, two settings in the hardware while the host runs. The first is a bit in the card that hides its MSI-X capability (the card's interrupt feature) from Linux. The module clears it, so Linux finds the capability. The second is ARI forwarding on the PCIe port above the card. ARI lets one device use more PCI function numbers than usual, and the port must forward them to reach the VFs. A reboot without the module leaves neither set.
- **Is it always needed:** no. A host whose only selected cards are Blackwell cards that keep their own VF count does not get it.
- **How to remove it:** `uninstall` runs `dkms remove`. The loaded copy stays until the next reboot, or until `uninstall --unload`.

See [The kernel module](technical-reference.md#the-kernel-module) for how it works.

### Your NVIDIA host driver, rebuilt

You download NVIDIA's vGPU host driver yourself. geforce-sriov ships **no** NVIDIA file.

- **What it is:** NVIDIA's kernel module and vGPU plugin, rebuilt from your copy with small changes. With the host driver package that `setup` takes from your vGPU software download and your consent to NVIDIA's license, `install` runs NVIDIA's own installer first.
- **Why:** NVIDIA's driver does not start vGPU on a GeForce card. Each change is a few bytes and removes one block. When a change does not fit your driver, nothing is installed. See [Revisions](driver-patch.md#revisions) for each change.
  - **Start on the card.** The driver starts on an Ada or Blackwell card.
  - **Accept the VF count.** The driver accepts 4 VFs, or up to 16 on a Blackwell card.
  - **Keep guest CUDA from stalling.** The driver no longer switches off the card's work scheduler. This is a workaround, so the stall can still come back.
  - **Give VMs their video memory.** On an Ada card, each VM's fixed slot fits the scaled count of its type, and with host use a VM takes free video memory instead.
- **What it changes:**
  - `nvidia.ko` is replaced by the rebuilt one. NVIDIA's original is saved in `/var/lib/geforce-sriov/stock/`.
  - `libnvidia-vgpu.so` points to a patched copy of the vGPU plugin, with a change that stops short, repeated pauses in guest OpenGL programs. NVIDIA's plugin file is **not** written. See [What install does](driver-patch.md#what-install-does).
  - `/etc/modprobe.d/geforce-sriov-nvidia.conf` runs NVIDIA's driver on the host CPU instead of the card's own firmware processor (GSP). The changes are made for that mode.
  - NVIDIA's own `/usr/src/nvidia-<version>/pahole.sh` gets its execute bit, which NVIDIA's installer leaves off, so that NVIDIA's DKMS build works on a kernel whose headers build module BTF.
- **How to remove it:** `uninstall` puts NVIDIA's module back from the saved copy and points the plugin link back. It leaves the execute bit of `pahole.sh`. NVIDIA's own driver stays installed, and it does **not** drive GeForce cards.

See [What install does to NVIDIA's files](driver-patch.md) for every change.

### The identity hook

- **What it is:** a small library, `libgeforce_sriov.so`, loaded only into NVIDIA's `nvidia-vgpud` service.
- **Why:** `nvidia-vgpud` is the NVIDIA service that decides which vGPU types a card offers. It offers them only to professional cards in NVIDIA's list, and that list has no GeForce card. Without the hook, the service offers no vGPU type for your card, so no VM can get a vGPU on it.
- **What it changes:** nothing on disk. Inside `nvidia-vgpud` only, it changes one answer of NVIDIA's driver about each selected card, the card's identity. The device ID changes from your GeForce card to the professional card of the same generation. For example, an RTX 4070 SUPER (`10de:2783`) becomes an RTX 6000 Ada (`10de:26b1`). The subsystem ID changes too, to one that names the card's memory, so that the service finds the card's section of the vGPU type table. See [Identity per generation](technical-reference.md#identity-per-generation) for every generation.

  The service then offers the vGPU types of that professional card. Every other program, every other GPU and the licensing still see the real card.
- **How to remove it:** `uninstall` removes the library and the service drop-in that loads it.

See [The identity hook](technical-reference.md#the-identity-hook) for details.

### Driver settings files

`install` writes these in `/etc/modprobe.d/`:

| File | What it does | When |
|---|---|---|
| `geforce-sriov-autoload.conf` | Stops the system from loading NVIDIA's driver on its own at boot. The boot service loads it at the right moment instead | While a GPU is selected |
| `geforce-sriov-nvidia.conf` | Runs NVIDIA's driver on the host CPU | Always, unless another file already sets it |
| `geforce-sriov-registry.conf` | NVIDIA's registry settings: one a Blackwell card needs, and the vGPU scheduler (`RmPVMRL`) of each selected card that uses equal share or fixed share | When the host has a Blackwell card, or a selected card uses equal share or fixed share (`scheduler=` or `scheduler.ADDRESS=`) |

`uninstall` removes each one while it is unchanged.

### Kernel update hook

- **What it is:** a script that runs when your package manager installs a new kernel: in `/etc/kernel/postinst.d/` and `/etc/apt/apt.conf.d/` on Debian and Proxmox VE, or a `kernel-install` plugin or pacman hook on other systems.
- **Why:** NVIDIA's module must be rebuilt for each kernel. The hook runs `geforce-sriov rebuild` for the new kernel.
- **What happens when it fails:** the kernel update still completes. `status` names the failed kernel, and the log is in `/var/lib/geforce-sriov/kernel-hook-logs/`.
- **How to remove it:** `uninstall`.

### Host console, desktop and CUDA

These are optional. `setup` asks about them.

- **Host console:** off by default, as on NVIDIA's vGPU host. When you turn it on for a selected card that is your boot display, `install` also builds NVIDIA's display modules so that the screen keeps working, and on an Ada or Ampere card the display change in NVIDIA's driver ([The display change](driver-patch.md#the-display-change)). This needs NVIDIA's Linux driver package and NVIDIA's public kernel module source.
- **Host desktop:** NVIDIA's graphics libraries and programs from the Linux driver package, where NVIDIA's installer puts them, such as `/usr/lib/x86_64-linux-gnu` and `/usr/bin`.
- **Host CUDA:** NVIDIA's CUDA libraries, its NVENC and NVDEC libraries and its CUDA programs, in the same places.

A file of another package that is in the way is set aside first, and `uninstall` puts it back ([What install adds](host.md#what-install-adds)). `install` keeps the inputs in `/var/lib/geforce-sriov/inputs/`, so a kernel update can rebuild without asking for them again. `uninstall` removes the libraries and programs and keeps the inputs. It prints the command that deletes them.

### The guest tools disc on the host

- **What it is:** `geforce-sriov-guest-tools-0.5.0.iso`, which comes in the release tarball. Its SHA-256 is built into the program, and `install` refuses another file.
- **Where it goes:** your Proxmox VE ISO storage (`local` unless you set another), or `/var/lib/geforce-sriov/guest-tools/` on other hosts.
- **How it reaches a VM:** `vm attach` puts it in the VM's CD drive. `vm guest-tools VM --detach` takes it out.
- **How to remove it:** `uninstall` ejects it from every Proxmox VM and then deletes it. If a drive cannot be emptied, it keeps the file and prints the command. On libvirt it prints the eject command for you.

### VM changes

`vm attach` and `vm detach` edit a stopped VM: they add or remove a VF, and they insert or eject the guest tools disc. Before each edit they save a copy of the VM definition in `/var/lib/geforce-sriov/vm-backups/` and print the command that restores it. `uninstall` keeps these copies.

## At each host boot

```mermaid
flowchart TD
    A["Boot module loads, before devices are set up"] --> B["NVIDIA's driver loads"]
    B --> C{"Safe to go on?"}
    C -->|"No"| D["Stop, change nothing, say why"]
    C -->|"Yes"| E["Create the VFs and give each a vGPU type"]
    E --> F["Desktop and VM autostart run"]
```

Three services do this: `geforce-sriov-livepatch.service`, `geforce-sriov-activate.service`, which enables the VFs before NVIDIA's vGPU daemons start, and `geforce-sriov-activate-finish.service`, which finishes the activation after them. Small drop-ins make the display manager wait for them and log VF readiness at VM autostart. On Proxmox VE, a GPU whose frame-rate cap is turned off (`frame_rate_cap.ADDRESS=off`, a keeper card) also gets the cap keeper's service, which sets a VF's vGPU type and cap again after its VM stops ([Frame-rate cap on Proxmox VE](vms.md#frame-rate-cap-on-proxmox-ve)).

To skip all of it for one boot, add `geforce_sriov.skip` to the kernel command line. See [Turn features off](recovery.md#turn-features-off).

## Inside the VM: the guest tools

The guest tools run inside the VM, from the CD drive: `install.cmd` in Windows, `sudo sh /mnt/linux/install.sh` in Linux. Before each step they say what it changes and ask.

```mermaid
flowchart TD
    A["Install NVIDIA's guest driver from the disc"] --> B["Add one driver setting"]
    B --> C["Save each NVIDIA file, then patch a few bytes"]
    C --> D["Windows: turn off Fast Startup"]
    D --> E["Windows: block driver installs for the vGPU device"]
    E --> F["Summary: done, skipped, restart needed"]
```

1. **NVIDIA's guest driver.** If no NVIDIA driver is installed, the tools take NVIDIA's installer from the disc's `nvidia` folder, which setup fills from your NVIDIA download, and offer to run it. They look nowhere else and never download it. With the release disc, which has no `nvidia` folder, install NVIDIA's guest driver yourself first. With a driver installed, they offer to replace it with the one on the disc or to patch it.
   - Linux: NVIDIA's installer runs with `--kernel-module-type=proprietary`. An installed open kernel module is replaced with the disc's driver.
2. **The driver setting.** `RMSetVgpuGspPluginOffloadMode=0`, plus `Rm4598628=0xbf5ae9c6` with a Blackwell vGPU. The first value tells NVIDIA's guest driver that this host runs NVIDIA's driver on the host CPU, not on the card's firmware processor. Without it, NVIDIA's guest driver does not start (Windows shows Code 43).
   - Linux: one file, `/etc/modprobe.d/nvidia-vgpu-guest.conf`, then the initramfs is rebuilt.
   - Windows: the same values in two registry keys of NVIDIA's display driver, then the display adapter restarts.
3. **NVIDIA's guest files.** This host runs NVIDIA's driver on the host CPU instead of the card's firmware processor (GSP). NVIDIA's guest software expects some answers from the host to be signed by that firmware. This host cannot give that signature, so the guest's check always fails and the guest software refuses to work. The tools change a few bytes in each file, so that the guest accepts the host's answer.
   - Linux: the license service `nvidia-gridd`, the CUDA library `libcuda`, the OpenCL library `libnvidia-opencl`, and the X desktop driver `nvidia_drv.so` when X is installed. The 32-bit CUDA and OpenCL libraries are patched too when they are installed.
   - Windows: one file of NVIDIA's display driver, `nvxdapix.dll`.
   - The tools patch every file into a temporary copy first. They refuse a driver version they have no patch for, and change no file then.
   - Each original is saved with its SHA-256 before its file is replaced. A run is all or nothing: when one file fails, the tools put back every file that run replaced.
   - The X desktop driver loads `libcrypto.so.3`. When that library is missing, the tools patch the X driver all the same and the summary names the package to install: `libssl3`, or `libssl3t64` on newer Debian and Ubuntu.
4. **Windows Fast Startup.** When hibernation and Fast Startup are both on, the tools run `powercfg /h off` once. The Proxmox VE wiki lists a blue screen and a disabled vGPU on the start after a Fast Startup shutdown. When either is off, Fast Startup cannot act, and the tools leave this step out.
5. **Windows driver installs.** The tools ask to block driver installs for the NVIDIA vGPU device, by its hardware ID; the default is yes. Without the block, Windows Update can replace NVIDIA's guest driver with another build and undo these changes. Other devices are not affected. The tools lift the block before they install or replace the driver, then set it again. `install.cmd /allowdriverupdates` leaves the block out.

The tools **never** change the guest's kernel driver.

You set up and manage your own NVIDIA license. The guest tools only change NVIDIA's guest driver files, so that your genuine license works in a VM on this host. See [License the guest](getting-started.md#license-the-guest) for NVIDIA's licensing guide.

### Undo the guest tools

Run `uninstall.cmd` in Windows or `sudo sh /mnt/linux/uninstall.sh` in Linux.

```mermaid
flowchart TD
    A["Check each saved original against its SHA-256"] --> B["Put the original files back"]
    B --> C{"Linux or Windows?"}
    C -->|"Linux"| D["Remove the setting file and rebuild the initramfs"]
    C -->|"Windows"| E["Lift the block on driver installs; offer to remove the registry setting; turn hibernation on again if the tools turned it off"]
```

- Both offer to remove NVIDIA's guest driver too. Without the driver setting, NVIDIA's guest driver does not start (Windows shows Code 43).

## Removing geforce-sriov

Run `sudo geforce-sriov uninstall`, then reboot. Until the reboot, the loaded modules and the VFs stay as they are. `uninstall --unload` takes the VFs and the boot module down at once, while no VM uses a VF.

```mermaid
flowchart TD
    A["Eject the guest tools disc from the VMs"] --> B["Disable the boot services"]
    B --> C["Remove the boot module"]
    C --> D["Put NVIDIA's own module and plugin link back"]
    D --> E["Remove every unchanged file in the list"]
    E --> F["Print what stays and how to delete it"]
```

These stay after `uninstall`:

- NVIDIA's own host driver. Remove it with NVIDIA's `nvidia-uninstall`, only with no VM running and no VFs: after the reboot that follows `uninstall`, or right after `uninstall --unload`. NVIDIA's uninstaller unloads `nvidia_vgpu_vfio` and disables SR-IOV itself, which can crash the host while VFs exist.
- A file you edited since install. `uninstall` names it.
- The kept build inputs, NVIDIA's unpacked package and the VM backups. `uninstall` prints the `rm -r` command for each.
- The activation lock, if an activation did not finish. After a cold power cycle, run `sudo ./geforce-sriov activate --clear-lock` from the unpacked release folder, or let the next `install` clear it. See [The activation lock](recovery.md#the-activation-lock).

See [Uninstall](upgrade-uninstall.md) for the full steps.

## What geforce-sriov never does

- It does **not** flash the card or change its vBIOS. Its hardware changes are two settings that last until the next reboot.
- It ships **no** NVIDIA software. You download NVIDIA's drivers yourself. `install` runs NVIDIA's installer only after you accept NVIDIA's license.
- It does **not** remove NVIDIA's license check. Guests still need your own NVIDIA license, and an unlicensed guest keeps NVIDIA's limits.
- It sends **nothing** off your machine. On the host, the only network access is `setup` downloading NVIDIA's public kernel module source from NVIDIA's GitHub, when you agree. The file is checked against a SHA-256 built into the program. In a Linux guest, the guest tools install missing packages with the guest's own package manager, after a question. `report` prints its text, and you decide whether to share it.
- On the host, it does **not** overwrite files it did not write, with one exception: NVIDIA's kernel modules and the plugin link, which it saves first and puts back on `uninstall`. A changed file of its own is kept, and `uninstall` names it.
- It does **not** edit a VM without saving a copy of its definition first.
- The guest tools do **not** change the guest's kernel driver.

## See it yourself

- `sudo geforce-sriov status` shows each card, its VFs and the next step.
- `geforce-sriov check` says whether every VF is ready for a VM. It changes nothing.
- `cat /var/lib/geforce-sriov/installed-files` lists every file `install` wrote, with its SHA-256.
- `ls /etc/modprobe.d/geforce-sriov-*` lists the driver settings files.
- `systemctl status geforce-sriov-livepatch.service geforce-sriov-activate.service geforce-sriov-activate-finish.service` shows the last boot.
- `/var/lib/geforce-sriov/driver-step.log` holds the output of the last driver build.
- `sudo geforce-sriov report` prints a report with private details removed: IP and MAC addresses, serial numbers, GPU UUIDs, host and user names.
- In a guest, `sh linux/driver-files.sh status` or `windows\driver-files.ps1 -Status` from the disc shows `original` or `replaced` for each NVIDIA file.
