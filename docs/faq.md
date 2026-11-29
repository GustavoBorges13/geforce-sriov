# FAQ

Short answers to common questions. Each answer links to the page with the details.

## Contents

- [What it does](#what-it-does)
- [What you need](#what-you-need)
- [Running VMs](#running-vms)
- [The host](#the-host)
- [Maintenance](#maintenance)
- [Reporting](#reporting)

## What it does

### What does geforce-sriov do?

It makes a supported GeForce card usable with NVIDIA's vGPU software, so several VMs can share the card.
Each VM gets its own virtual function ([VF](glossary.md#vf)).
See [How it works](../README.md#how-it-works) for the parts and how they fit together.

### When do I need this?

You need it when you want several VMs, or the host and the VMs, to share one GeForce card instead of passing the whole card to one VM.
See [Motivation](../README.md#motivation) for what it changes.

### How is this different from GPU passthrough or mdev?

With passthrough, the card belongs to one VM.
With geforce-sriov, the host keeps the card and each VM gets its own SR-IOV VF, not an mdev (mediated device).
Proxmox's `mdev=` field on a VF names its vGPU type, but the attachment still uses SR-IOV, not NVIDIA's mdev mode.
See [Motivation](../README.md#motivation) for the comparison and [Related projects](../README.md#related-projects) for mdev projects.

<a id="does-it-slow-the-gpu-down"></a>
### Is there a performance overhead?

It depends on the workload.
Compute, AI, video encoding and heavy 3D matched the host in the Blackwell comparison.
At high frame rates, graphics in a VM fell behind the host: on a Blackwell card, a VM reached about 130 FPS in a test where the host reached 470 to 560 FPS.
Each frame costs a few extra milliseconds on the virtual GPU, and no setting changes this.
By default, OpenGL programs in a VM can also be held to 60 FPS on Q and A types and to 45 FPS on B types ([Why is my VM stuck at 60 FPS?](#why-is-my-vm-stuck-at-60-fps)).
See [Performance](performance.md) for the numbers and the method.

### Does it make permanent hardware changes?

No.
It changes software only. It does not flash the GPU or modify its firmware.
The VFs and vGPU types are gone after every reboot or power-off, and installed files stay until you uninstall.
See [What geforce-sriov installs and changes](components.md) for every change and how to remove it.

### Is it safe to use?

It is a beta, and some failures need a cold power cycle instead of a reboot. Prepare a way back before the first install.
See [Prepare a way back](getting-started.md#prepare-a-way-back) and [The one rule](recovery.md#the-one-rule) for the details.

## What you need

### Does it bypass NVIDIA's vGPU license?

No.
You need your own NVIDIA vGPU software and license, and you license each guest with it ([License the guest](getting-started.md#license-the-guest)).
See [What you need](../README.md#what-you-need) for the files and their versions.

### How do I get a vGPU license?

The license comes from NVIDIA, together with your NVIDIA vGPU software and the NVIDIA License System.
geforce-sriov does not provide a license or change how licensing works. The guest tools change a few bytes of some NVIDIA user-space files so that the guest works with this host type, and the license check in the guest stays in place. License each guest with your own NVIDIA license, as in [License the guest](getting-started.md#license-the-guest). That section also says what NVIDIA restricts in an unlicensed guest.
See [NVIDIA License System documentation](https://docs.nvidia.com/license-system/latest/) for NVIDIA's own licensing steps.

### Where can I download the driver packages?

Get NVIDIA vGPU software for Linux KVM from the NVIDIA Licensing Portal, with your own NVIDIA account. It is the one NVIDIA driver input of `setup`: it carries the vGPU host driver, the Linux guest driver (also the Linux driver package for the host console, host CUDA and the host desktop) and the Windows guest driver.
The host console also uses NVIDIA's public kernel module source, the [open-gpu-kernel-modules](https://github.com/NVIDIA/open-gpu-kernel-modules) tag 580.159.03.
geforce-sriov does not include any NVIDIA software. `setup` can download NVIDIA's public kernel module source over HTTPS and checks it against a recorded SHA-256 sum. It does not download NVIDIA's vGPU software.
See [What you need](../README.md#what-you-need) for each file, its exact version and when you need it.

### Which cards work?

Ampere, Ada and Blackwell cards from the device table work, laptop GPUs included. Please send a [report](compatibility.md) for your card.
See [Supported cards](devices.md#generations) for the table.

### Does it work with Turing, Pascal or Maxwell GPUs?

No, it works with Ampere, Ada and Blackwell cards.
NVIDIA does not support SR-IOV on Turing and earlier generations.
See [Related projects](../README.md#related-projects) for projects that use mdev for Turing and older cards.

### Does it work with professional cards that NVIDIA does not enable SR-IOV on?

Yes, if the card is in the device table.
The table has workstation cards such as the RTX A4000, RTX A2000 12GB, RTX 4500 Ada, RTX 4000 Ada and RTX 2000 Ada. geforce-sriov handles them like the GeForce cards of their generation.
It does not present or activate professional cards that are not in the table.
See [Supported cards](devices.md#rows) for the table and [Excluded](devices.md#excluded) for the cards it leaves out.

### Do laptop GPUs work?

Yes, the laptop GPUs in the device table.
They use the same host and guest drivers as desktop cards.
See [Laptop support](laptops.md) for the listed IDs and the power setting a laptop needs.

### Does this work on AMD GPUs?

No, it only works with NVIDIA Ampere, Ada and Blackwell cards from the device table.
See [Supported cards](devices.md#generations) for the table.

### Can I use different driver versions?

Yes, within the R580 branch. Every 580.x host driver is supported, with the guest drivers of the same NVIDIA vGPU software release: Linux 580.x and Windows 580.x to 582.x.
`install` finds each place it patches by its code. When it does not find a place exactly once, it stops with the reason and changes nothing. The guest tools work the same way. A host driver of another major is refused.
See [Supported versions](getting-started.md#supported-versions) for the recommended versions, and [Supported inputs](driver-patch.md#supported-inputs) for the refusal messages.

### Can I use any vGPU type of my card?

You can pick any type the GPU offers. The list comes from the professional card, and NVIDIA's daemon offers only the types that fit your GPU's memory, from the next boot after setup ([The vGPU type list](configuration.md#the-vgpu-type-list)).
By default every VF of a GPU gets the same type. On a GPU the host does not use (no host display on it, and host CUDA off), you can also give each VF its own type ([mixed sizes](configuration.md#mixed-sizes)).
The vGPUs you run at once must fit in the GPU's video memory together.
See [Choosing a vGPU type](configuration.md#choosing-a-vgpu-type) for how to set it.

### Which host can I use?

A Linux x86_64 host with KVM and libvirt or QEMU, such as Proxmox VE.
It needs the IOMMU on and kernel 6.9 or later with [livepatch](glossary.md#livepatch) support.
See [What you need](../README.md#what-you-need) for the full list.

### Does this work on Windows or Hyper-V?

The host is a Linux KVM host.
Windows runs as a guest.
See [What you need](../README.md#what-you-need) for the host and [Guests](vms.md#guests) for the guests.

## Running VMs

### Which guests can I use?

Linux and Windows guests work.
Every generation uses the same guest drivers: Linux 580.x and Windows 580.x to 582.x, from the same NVIDIA vGPU software release as the host driver. Every guest needs the setting `RMSetVgpuGspPluginOffloadMode=0`. The guest tools set it and offer to run NVIDIA's guest driver installer.
See [Guests](vms.md#guests) for the drivers and the setting.

### Does a VM need a modified guest driver?

No, not the guest kernel driver. It is unchanged.
The guest tools adjust a few NVIDIA user-space files and set the driver setting (two values on a Blackwell vGPU). On Windows they also block driver installs for the NVIDIA vGPU device and turn off Fast Startup, each after a question.
See [Guests](vms.md#guests) for the guest drivers and the setting they need.

### How many VMs can share one card?

Up to 4 VMs by default. Each GPU gets 4 VFs, or fewer when its memory holds fewer than 4 vGPUs of its type. Ampere and Ada GPUs present at most 4 VFs, and a Blackwell GPU up to 16. Change the count with `sudo geforce-sriov setup` (`--vfs ADDRESS=N`).
See [Default VF count](getting-started.md#default-vf-count) and [Counts and the limits that lower them](configuration.md#counts-and-the-limits-that-lower-them).

### Why is my VM stuck at 60 FPS?

With NVIDIA's default cap, OpenGL programs in a VM can be held to 60 FPS (45 FPS on B types). The cap does not always apply to every program. On a Blackwell card, in a Linux guest with an X server, it holds the first OpenGL program of each X server and every program that starts while that one runs. Programs that start after it exits are not held. With the cap off, no program is held.
To remove it on one GPU, stop its VMs and run `sudo geforce-sriov setup --frame-rate-cap ADDRESS=off`, or answer the frame-rate cap question in setup's Customize page.
Keep NVIDIA's default scheduler, best effort, when one VM should be able to use the whole GPU.
The equal share scheduler (`--scheduler equal-share`) shares the GPU equally between busy VMs, and it also turns the limiter off.
Equal share and fixed share do not run on the GPU that shows the host display: the display server then gets no GPU time, so `setup` refuses them there and names the two ways out, best effort for that GPU or the host display off for it.
See [Frame-rate cap](configuration.md#frame-rate-cap) and [Choosing the vGPU scheduler](configuration.md#choosing-the-vgpu-scheduler).

### Why does my Windows guest show Code 43?

Usually the guest setting `RMSetVgpuGspPluginOffloadMode=0` is missing in one of its two registry keys. Run `install.cmd` from the guest tools to set it ([Guests](vms.md#guests)). If Code 43 appeared after the VF or its attachment changed, remove the stale display adapter in the guest and scan for hardware changes. See [Recovery](recovery.md#symptoms).

## The host

### Can the host still use the display?

Yes, when you turn it on. By default the host display is off on every selected GPU, as on NVIDIA's vGPU host. A monitor on the boot display GPU then shows the startup screen and goes dark or stays on the startup text once geforce-sriov takes the GPU. Reach the host over SSH or the Proxmox VE web interface ([With the host display off](host.md#with-the-host-display-off)).
`--display=boot-gpu` keeps the console of the boot display GPU on through NVIDIA's display modules, and the other selected GPUs serve VMs only. The optional host desktop feature (`--host-desktop=on`, which needs `--display=boot-gpu`) then lets the GPU draw the host desktop. The console and desktop run on the boot GPU only.
NVIDIA does not officially support a host display on a vGPU card, and the display uses video memory that the largest vGPU types may need. See [Boot display GPU](host.md#boot-display-gpu) and [Host desktop](host.md#host-desktop) for how each works.

### Does Wayland work on the host display?

Yes. The host desktop feature installs NVIDIA's EGL Wayland and GBM files next to the X11 ones, and `status` names the compositor it finds, for example `kwin_wayland` or `gnome-shell`.
weston runs on the boot display GPU's own monitor output and draws with NVIDIA's driver.
See [Host desktop](host.md#host-desktop) for what it needs.

### Can the host still use CUDA?

Yes. Host CUDA needs the Linux driver package for its libraries. NVIDIA does not officially support host CUDA on a vGPU card.
Host CUDA is optional and off by default. Its libraries and programs go where NVIDIA's installer puts them. H.264 and HEVC encode and decode work on Ada and Blackwell, and AV1 encode and decode on Blackwell.
See [Host CUDA](host.md#host-cuda) for how to turn it on, and [Host CUDA in a container](host.md#host-cuda-in-a-container) for a container.

## Maintenance

### How do I uninstall?

Run `sudo geforce-sriov uninstall` and reboot the machine. To install another version, uninstall this one first.
See [Uninstall](upgrade-uninstall.md#uninstall) for the steps.

### Can cards of different generations share one host?

Yes. Ampere, Ada and Blackwell GPUs run on the same host driver. Select each GPU with its own `--device ADDRESS`. See [Combining generations](devices.md#combining-generations).

### Why does geforce-sriov ask for a reboot, and when does it ask for a power-off?

After the install or a changed setting that needs one, it asks for a reboot, because the GPUs start their VFs at boot. Then run `sudo geforce-sriov check`.
It asks for a full power-off after a GPU stops answering, after an activation does not finish, and after you turn the host console of a selected boot display GPU on or off.
See [The one rule](recovery.md#the-one-rule) for when a power-off is needed and why you must not rescan the PCI bus.

### What do I do when something fails?

Run `geforce-sriov status` first. It names the next step for each card.
If a VM does not start, run `geforce-sriov check`.
See [Recovery](recovery.md#where-to-start) for the symptoms and fixes.

## Reporting

### How do I report that my card works or does not?

Open a compatibility report on GitHub, whether the card works or not.
Remove private data from the output first.
See [Compatibility reports](compatibility.md) for what to collect and how to post it.
