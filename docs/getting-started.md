# Getting started

This page takes a clean Linux KVM host to a working vGPU in a VM: the prerequisites, the downloads, `setup`, the first boot, a VM, the guest driver and tools, and the guest license. Each step links to the reference page that has more details.

```mermaid
flowchart TD
    A["Check the host and download NVIDIA's vGPU software"] --> B["Run setup"]
    B --> C["Reboot"]
    C --> E["Attach a VF to a VM"]
    E --> G["Run the guest tools from the disc"]
    G --> H["License the guest"]
    H --> I["Check that it works"]
```

## Contents

- [Before you start](#before-you-start)
- [What to download](#what-to-download)
- [Get geforce-sriov](#get-geforce-sriov)
- [Run setup](#run-setup)
- [First boot](#first-boot)
- [Create a VM](#create-a-vm)
- [Install the guest driver](#install-the-guest-driver)
- [Install the guest tools](#install-the-guest-tools)
- [License the guest](#license-the-guest)
- [Check that it works](#check-that-it-works)
- [Next steps](#next-steps)

## Before you start

If another version of geforce-sriov is installed, uninstall it first. See [Another version installed](upgrade-uninstall.md#another-version-installed) for how.

You need:

- A card from the [device table](devices.md#generations). On a laptop, read [Laptop support](laptops.md) first: system sleep must be blocked and NVIDIA's runtime power management turned off.
- A Linux host (x86_64) with KVM and libvirt or QEMU, running kernel 6.9 or later and built with livepatch support (`CONFIG_LIVEPATCH`). The `geforce_sriov` kernel module uses livepatch to show the kernel the card's SR-IOV capability and VF count. See [The kernel module](technical-reference.md#the-kernel-module) for how.
- The IOMMU turned on in firmware (VT-d or AMD-Vi, plus *Above 4G decoding*) and in the kernel.
- NVIDIA vGPU software for Linux KVM, which you download from NVIDIA yourself. See [What to download](#what-to-download).
- An NVIDIA vGPU license for the guests. You license each guest with your own NVIDIA license.
- A way to power the machine off and on, such as IPMI, a smart plug or the power button, and SSH to get back in.

A card that is the host's boot display GPU can be selected like any other. The host display is off by default, so its monitor shows no host screen after activation. Reach the host over SSH or the Proxmox VE web interface. See [Boot display GPU](host.md#boot-display-gpu) to keep the screen on.

Install these on the host: the kernel headers for the running kernel, `dkms`, `pciutils`, a C compiler and `make`. The `nouveau` and `nova` drivers must not take the card.

Install on a host with only NVIDIA's driver files. If other vGPU tools left files next to NVIDIA's plugin, such as other `libnvidia-vgpu.so.*` files, move them out of that folder first. `install` and `rebuild` refuse while one is there, and name each one.

On Proxmox VE, use Proxmox's own helper, as the [Proxmox VE wiki](https://pve.proxmox.com/wiki/NVIDIA_vGPU_on_Proxmox_VE) does before NVIDIA's driver install, then reboot:

```sh
apt install pve-nvidia-vgpu-helper
pve-nvidia-vgpu-helper setup
```

In helper version 0.3.1, `setup` installs `dkms`, `gcc`, `libc6-dev` and `proxmox-default-headers`, which brings the headers of each later kernel with it. It also writes `/etc/modprobe.d/block-nouveau.conf` with `blacklist nouveau`, `blacklist nova` and `blacklist nova_core`, and rebuilds the initramfs. `install --dry-run` still checks each prerequisite and names anything missing, such as `make` or `pciutils`.

On another distribution, install the packages with its package manager. For example, on Debian:

```sh
apt install build-essential dkms pciutils linux-headers-$(uname -r)
```

Check these on the host before you run `setup`:

1. Neither `nouveau` nor `nova` is loaded: `lsmod | grep -E 'nouveau|nova'` prints nothing. Otherwise, put `blacklist nouveau`, `options nouveau modeset=0`, `blacklist nova` and `blacklist nova_core` in `/etc/modprobe.d/block-nouveau.conf`, run `update-initramfs -u` and reboot. On Proxmox VE, the helper above does this. `install` refuses while one of these drivers is loaded.
2. The IOMMU is on: `ls /sys/kernel/iommu_groups` lists numbered folders. Otherwise, turn on VT-d or AMD-Vi and *Above 4G decoding* in the BIOS/UEFI setup. `setup` only warns about this, and the VM fails to start later.
3. Secure Boot is off: `mokutil --sb-state`. With Secure Boot on, DKMS's signing key must be enrolled and the rebuilt `nvidia.ko` must be signed. This documentation does not cover those steps.
4. You know whether the card is the boot display: `cat /sys/bus/pci/devices/<address>/boot_vga` prints `1` for it. That is the case when it is the host's only GPU. The plan of `setup` then shows a "Host screen" warning that says what the monitor shows and how to reach the host. To keep the host console on that monitor, turn the host display on in `setup`. You then also need the public kernel module source. See [With the host display on](host.md#with-the-host-display-on).

`install --dry-run` runs these checks and more without changing anything. See [What install --dry-run and status check](technical-reference.md#what-install---dry-run-and-status-check) for the full list.

### Prepare a way back

Have these ready before the first `setup`:

- A way to power the machine off and on. Normal recovery needs only a power cycle. See [The one rule](recovery.md#the-one-rule).
- A backup of your VM configs and of any data you cannot recreate.
- A bootable recovery medium, such as a USB installer.
- SSH access from another machine, tried once beforehand, so the host stays reachable while its screen is blank.

## What to download

Download NVIDIA vGPU software for Linux KVM before `setup`. `setup` can download the one public file it may also need.

| What | File | Needed when |
|---|---|---|
| NVIDIA vGPU software for Linux KVM, release 19.x | `NVIDIA-GRID-Linux-KVM-580.159.01-580.159.03-582.53.zip` | Always |
| NVIDIA's public kernel module source | [open-gpu-kernel-modules](https://github.com/NVIDIA/open-gpu-kernel-modules), tag 580.159.03. `setup` downloads it | Host console |

**NVIDIA vGPU software for Linux KVM** is the one NVIDIA input of `setup`. Licensed users download it from the NVIDIA Licensing Portal, so `setup` cannot download it. You do not need to unpack it. `setup` takes three files from it and ignores the rest:

- the vGPU host driver;
- the Linux guest driver, `NVIDIA-Linux-x86_64-580.159.03-grid.run`, which is also the Linux driver package for the host console, host CUDA and the host desktop;
- the Windows guest driver.

`setup` puts both guest drivers on the guest tools disc, which it builds on this host. It looks for the zip, or the folder you unpacked it into, in the current folder, your home folder and its `Downloads`. You can also name it with `--vgpu-bundle PATH`. When `setup` finds none, it asks once for the path. See [What setup finds and fetches](configuration.md#what-setup-finds-and-fetches) for every folder it searches and how it unpacks and checks the files.

**NVIDIA's public kernel module source** gives the host console NVIDIA's display modules. On a terminal, `setup` names the file, downloads it over HTTPS after a yes and checks it against a recorded SHA-256 sum. To give your own copy instead, answer no and pass `--nvkms-source PATH`. See [Inputs for the host features](host.md#inputs-for-the-host-features) for the inputs of each host feature.

### Supported versions

geforce-sriov supports every build of NVIDIA's R580 branch (vGPU software 19.x):

| Part | Supported builds |
|---|---|
| Host driver | Every 580.x build |
| Linux guest driver | Every 580.x build |
| Windows guest driver | Every build from 580.x to 582.x |

Use the guest drivers from the same NVIDIA vGPU software release as the host driver.

`install` and the guest tools find each place they patch by its code, not by the version number. They refuse a build whose code differs before anything changes, and the message gives the reason. See [Supported inputs](driver-patch.md#supported-inputs) for the refusal messages.

These versions work on Ampere, Ada and Blackwell with 0.5.0:

| Part | Recommended version (vGPU software 19.5) |
|---|---|
| Host driver | 580.159.01 |
| Linux guest driver | 580.159.03 |
| Windows guest driver | 582.53 |

Other versions are **not** guaranteed to work.

NVIDIA's Linux guest driver 580.159.03 builds on guest kernels 4.15 to 7.0. Linux 7.1 removed a kernel header that it includes, so NVIDIA's installer stops on 7.1 and later. On a rolling distribution such as Fedora or Arch Linux, start the guest with a kernel of 7.0 or older, for example the LTS kernel. See [Linux guest](vms.md#linux-guest) for the other notes.

## Get geforce-sriov

1. Get `geforce-sriov-<version>.tar.gz` from the [latest release](https://github.com/noon-at-cgn/geforce-sriov/releases/latest).
2. In the folder that holds it, compare the file's SHA-256 with the `SHA-256 of geforce-sriov-<version>.tar.gz` line in the release notes. Replace `<version>` with the release number, without angle brackets:

   ```sh
   sha256sum geforce-sriov-<version>.tar.gz
   ```

3. If the sums match, unpack the release and build the tools:

   ```sh
   tar xzf geforce-sriov-<version>.tar.gz
   cd geforce-sriov-<version>
   make
   ```

`make` builds the tools in that folder and installs nothing. A clone of this repository works the same way. The release carries the guest tools disc, and `install` puts it on the host.

## Run setup

`setup` is the one command for the first install and for later changes. It detects your GPUs, existing settings and the inputs it needs, then shows a plan for you to confirm.

```sh
sudo ./geforce-sriov setup
```

1. Read the plan. It lists the GPUs, the VFs per GPU and the vGPU type. Press Enter to proceed, select 2 to customize the plan, or select 3 to cancel without changes. On a host with several GPUs, the plan selects every supported GPU: pick the GPUs for VMs in Customize, or pass one `--device ADDRESS` per GPU. See [Customize](configuration.md#customize) for every page and setting.
2. If `setup` finds no NVIDIA vGPU software download, give the path to the zip or its folder when it asks (`q` stops).
3. If a prerequisite is missing, `setup` stops, changes nothing and names the action to take, such as blacklisting `nouveau` and rebooting first. Fix it and run `setup` again.
4. Accept NVIDIA's license when `setup` asks. Only the word `yes`, or `--accept-nvidia-license` on the command line, accepts it. Any other answer stops `setup` before it installs anything.
5. Wait while `setup` installs, starts the VFs and checks them. The NVIDIA module build takes a few minutes. A laptop GPU also needs your consent to keep it powered. See [Consent](laptops.md#consent).

ARI, MSI-X and SR-IOV are on by default. See [Configuration file](configuration.md#configuration-file) to change them.

### Default VF count

Without a VF count that you set, each GPU gets 4 VFs, or fewer when its memory holds fewer than 4 vGPUs of its type.

- When `setup` can read the GPU's memory, it works out the count, shows it in the plan and saves it as the GPU's VF count. It can read the memory when NVIDIA's driver is bound to the GPU, or from the type table that an earlier boot kept.
- On a new host where the memory is not known yet, the first boot makes 4 VFs, and the next boot makes the count that fits. The plan says so.

A VF count that you set above the count that fits is refused before anything changes, and the message names the count that fits. Ampere and Ada GPUs present at most 4 VFs. A Blackwell GPU can present up to 16. See [Counts and the limits that lower them](configuration.md#counts-and-the-limits-that-lower-them) for every limit.

### Without a terminal and at the end

Without a terminal, `setup` asks nothing. It prints the plan, changes nothing and exits with code 3. Add `--no-prompt` to run the plan without questions. It runs when every input is on hand. Otherwise it exits with code 3 and names the flags that would let it run. See [setup](configuration.md#setup) for every option.

When the install is done, `setup` lists the guest drivers for every GPU and tells you whether to reboot. It also asks for a reboot when a display manager holds a selected GPU, because `setup` stops the display manager only when you ask it to. Its last line is the next step: `Next: reboot, then run: sudo geforce-sriov vm attach VM`, or `Next: stop a VM, then run: ...` when no reboot is needed.

## First boot

1. Reboot the machine.
2. Check the host:

   ```sh
   geforce-sriov status
   geforce-sriov check
   ```

   `status` exits with code 0 when every selected VF is ready and no host check fails. Otherwise it names the next step. `check` prints one line for each VF. An unused VF has type 0, which is normal.
3. Attach a VF to a VM. See [Create a VM](#create-a-vm). The installed command works from any folder.

At each boot, three systemd units bring the GPUs up. VM autostart waits for them to finish, but not for them to succeed, so run `geforce-sriov check` before you start a guest that uses a vGPU. See [What activation does](technical-reference.md#what-activation-does) for how the units work. To read their logs:

```sh
journalctl -b -u geforce-sriov-livepatch.service -u geforce-sriov-activate.service -u geforce-sriov-activate-finish.service
```

If `check` reports a VF as not ready, do not start a VM yet. See [If something goes wrong](recovery.md#if-something-goes-wrong) and [Symptoms](recovery.md#symptoms).

If the host stops responding or a card disappears from `lspci`, power the machine fully off and on instead of rebooting. See [The one rule](recovery.md#the-one-rule).

> [!TIP]
> To skip the boot units for one boot, add `geforce_sriov.skip` to the kernel command line. In GRUB, press `e` on the entry and append it to the `linux` line. That boot has no NVIDIA driver at all, because geforce-sriov keeps udev from loading it. `nvidia-vgpud` does not start, and `check` reports `NOT READY`. Run `modprobe nvidia` if you need the driver.

## Create a VM

Give the VM one VF for each vGPU it should have. You do not need to set the type by hand: Proxmox sets it at VM start, and `vm attach` sets it for libvirt. Leave the VF on the `nvidia` driver.

1. Use the q35 machine type, and OVMF firmware for a Windows guest.
2. Stop the VM and attach a VF:

   ```sh
   sudo geforce-sriov vm attach VM
   ```

   `VM` is a Proxmox VMID or name, or a libvirt domain name. The command adds the VF and inserts the guest tools disc into the VM's CD drive. It ends with the GPU's check verdict and the next step.
3. Run `geforce-sriov check` immediately before you start the VM with your hypervisor's usual command, such as `virsh start <name>` or `qm start <vmid>`. Some warnings at VM start are harmless. See [Expected messages](recovery.md#expected-messages).

With several GPUs, add `--device ADDRESS` to pick one. `vm attach --print` shows the lines it would add and changes nothing. See [Create a VM](vms.md#create-a-vm) for libvirt, plain QEMU and the options.

> [!WARNING]
> Never add a VF as a Proxmox PCI device (`hostpci`) without `mdev=`, and do not bind it to `vfio-pci`. The VF can stay unusable until the machine is powered off and on. See [Symptoms](recovery.md#symptoms).

### Choose a vGPU type

A vGPU type, also called a profile, sets how much video memory each VM gets. Each GPU gets a default type: the largest type that lets all of its VFs run at the same time. For example, that is 943 (3Q) on a 12 GB Ada and 1521 (DC-4Q) on a 16 GB Blackwell.

To choose another type, run `sudo geforce-sriov setup` and answer the vGPU type question in Customize, or pass `--type ADDRESS=N`. Setup lists the types each GPU offers. The vGPUs you run at once must fit in the GPU's video memory together. See [Choosing a vGPU type](configuration.md#choosing-a-vgpu-type) for the rule and the type list.

## Install the guest driver

Each guest needs NVIDIA's vGPU guest driver from the same vGPU software release as the host driver. A regular GeForce or Data Center driver does not work. geforce-sriov does not change the kernel driver of the guest.

The guest tools disc that `setup` built carries NVIDIA's guest drivers from your download. The guest tools install the driver from it, so you download nothing in the guest. The tools look for NVIDIA's guest driver only on the disc.

The disc of the release carries no NVIDIA driver. With that disc, install NVIDIA's guest driver yourself, then run the guest tools. See [Linux guest](vms.md#linux-guest) for the installer options a Linux guest needs.

## Install the guest tools

The guest tools set up NVIDIA's driver in each guest. Run them from the CD drive that `vm attach` inserted:

| Guest | Command |
|---|---|
| Linux | `sudo mount -o ro /dev/sr0 /mnt && sudo sh /mnt/linux/install.sh` |
| Windows | Double-click `install.cmd` on the CD drive. It asks for administrator rights |

The tools take these steps, and each step asks first:

1. They install NVIDIA's guest driver from the disc. A guest that already has an NVIDIA driver gets one question: replace it with the driver on the disc, patch the installed driver, or skip. In a Linux guest, they first install any missing compiler, `dkms` and kernel headers.
2. They write the driver setting every guest needs, `RMSetVgpuGspPluginOffloadMode=0`. Without it, a Windows guest shows Code 43 and a Linux guest driver fails to initialize the adapter. A Blackwell guest also gets `Rm4598628=0xbf5ae9c6`.
3. They patch a few bytes in NVIDIA's user-space files, so that the guest works with this host.
4. In a Windows guest, they turn off Fast Startup when hibernation and Fast Startup are both on.
5. In a Windows guest, they block driver installs for the NVIDIA vGPU device, so that Windows Update does not replace NVIDIA's guest driver. The default is yes.

They change no kernel driver in the guest. They save each original file, and their uninstall command puts it back.

Answer each question with `y`, `n` or `a`. `a` accepts this step and every later one. `--yes` (Linux) or `install.cmd /yes` (Windows) asks nothing and prints the same text as a log.

If you attached the VM yourself, insert the disc with `sudo geforce-sriov vm guest-tools VM`. A new drive on a running VM appears only after you stop the VM and start it again. See [Guest tools](vms.md#guest-tools) for every step, the options and the uninstall commands.

## License the guest

You set up and manage your own NVIDIA license. The guest tools only change NVIDIA's guest driver files, so that your genuine license works in a VM on this host. See NVIDIA's [Configuring a Licensed Client of NVIDIA License System](https://docs.nvidia.com/vgpu/latest/grid-licensing-user-guide/configuring-nls-licensed-client.html) for the client configuration token and `gridd.conf`. Check that guide for your driver release.

Without a license, NVIDIA restricts the guest:

- CUDA is restricted.
- OpenGL runs at 15 FPS.
- In a Linux guest, video encoding and decoding (NVENC, NVDEC) are slowed too.

NVIDIA does not slow OpenCL in an unlicensed guest, and OpenCL works once the guest is licensed. In a Linux guest, Vulkan and offscreen EGL are not capped.

## Check that it works

On the host, `geforce-sriov status` exits with code 0 and `geforce-sriov check` reports every VF as ready. In each guest:

- In a Linux guest, `nvidia-smi` lists each vGPU of the VM.
- In a Windows guest, Device Manager or `Get-PnpDevice` shows the NVIDIA display adapter with the status OK. A D3D11 test that does not name the NVIDIA adapter can pass on the Microsoft Basic Render Driver, so it does not verify the vGPU.
- If a Windows guest shows Code 43, run `install.cmd` again. See [Symptoms](recovery.md#symptoms) for the other causes.

On later boots, the boot units restore the VFs. Run `setup` again only to change a setting.

## Next steps

- See [VMs and guests](vms.md) for the VM helpers and guest details.
- See [Host desktop](host.md#host-desktop) and [Host CUDA](host.md#host-cuda) to use the card on the host as well.
- See [Configuration and commands](configuration.md) to change settings after the install.
- See [Removing geforce-sriov](upgrade-uninstall.md) and [Recovery](recovery.md) for maintenance and problems.
- See the [FAQ](faq.md) for common questions.
