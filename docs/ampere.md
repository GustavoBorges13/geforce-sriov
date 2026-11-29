# Ampere support

This page describes how an Ampere card works with geforce-sriov, for readers who want the details or who combine generations.

## Contents

- [At a glance](#at-a-glance)
- [How it works](#how-it-works)
- [Host driver](#host-driver)
- [Bring-up differences](#bring-up-differences)
- [Guests and VMs](#guests-and-vms)
- [Screenshots](#screenshots)
- [Known limits](#known-limits)

## At a glance

| Item | Value |
|---|---|
| Device IDs | Every Ampere row in [devices.md](devices.md#rows). Example card: `10de:2206` (RTX 3080 20GB) |
| Laptop GPUs | Supported through the same path as the desktop cards ([Laptop support](laptops.md)) |
| Presented as | RTX A6000, `10de:2230` |
| VFs per card | 1 to 4, default 4, or fewer when the card's memory holds fewer vGPUs of its type ([VF](glossary.md#vf)) |
| Host driver | Any 580.x vGPU host driver (NVIDIA vGPU software 19.x) |
| vGPU plugin | The patched plugin copy |
| Host module | `nvidia.ko` with four revisions |
| Guest setting | `RMSetVgpuGspPluginOffloadMode=0` |
| Status | supported |

- Host driver: NVIDIA's proprietary vGPU-KVM module, rebuilt by `install`. `NVreg_EnableGpuFirmware=0` runs it on the host CPU.
- vGPU plugin: the patched plugin copy that geforce-sriov makes from your stock plugin.
- Host module: `nvidia.ko`, built from your host driver's object with the four revisions, and the display change when the host display is on an Ampere boot GPU.

## How it works

- NVIDIA's vGPU software does not list the GeForce cards.
  geforce-sriov reveals the card's hidden SR-IOV virtual functions (VFs) and presents the card to NVIDIA's software as the RTX A6000, whatever its model.
- Ampere uses the same host driver changes as Ada: four object revisions (scheduler, probe gate, VF count and type table acceptance) and the patched plugin copy. See [Revisions](driver-patch.md#revisions).
  Without the scheduler revision, guest GPU work stalls.
  The VF count revision forces 4 VFs on every card bound to the module, which is the count Ampere uses.
- The probe-gate revision, which Ada cards need, has no effect on Ampere.
  The revision replaces a two-byte conditional jump in an architecture check that rejects any architecture above `0x17`.
  An Ampere card is architecture `0x17`, so the check accepts it.
- The default type is the largest type that lets all of the card's VFs run at the same time: 525 (RTXA6000-2Q, 2048 MiB per vGPU) on a 10 GB card, 527 (RTXA6000-4Q, 4096 MiB) on a 20 GB card. See [The default type](configuration.md#the-default-type).

With the default type on a 10 GB card:

```mermaid
flowchart TD
    card["Ampere card"] -->|Presented as| identity["RTX A6000 · 10de:2230"]
    identity --> host["Patched module and plugin"]
    host --> vfs["Four VFs · type 525"]
    vfs --> guests["VFIO guests · 2 GiB each"]
```

### With the other generation

A host can hold Ampere, Ada and Blackwell cards together.
Select each card with its own `--device`. No other setting is needed.
See [Combining generations](devices.md#combining-generations) for the rules.

- One module and one plugin serve every generation, alone or together, with the same bring-up procedure.
  Every generation uses the patched plugin copy.
  `activate` refuses any plugin other than the patched copy that the build record names, including NVIDIA's stock plugin.
- Each generation has its own type IDs. `type.ADDRESS` in the config sets the type of one card. Without it, each card gets its default type.
- `setup --type N` is refused when the selection holds two generations, and with exit 3 when a selected card does not offer that type.
  On a mixed host, give each card its own type with `setup --type ADDRESS=N` instead.
- `status` and `install --dry-run` print a note (INFO) when a selection holds two generations. Nothing refuses the selection.
- The recovery rule is host-wide. If any card disappears from `lspci` or the host cannot be reached, cold power cycle the whole machine. See [the one rule](recovery.md#the-one-rule).

<a id="choosing-a-profile"></a>
### Choosing a vGPU type

A vGPU type, also called a profile, sets how much of the card's memory each vGPU gets.
The card offers the RTX A6000 types.
Its Q types are:

| Type | Profile | Size |
|---|---|---|
| 524 | 1Q | 1 GiB |
| 525 | 2Q | 2 GiB |
| 526 | 3Q | 3 GiB |
| 527 | 4Q | 4 GiB |
| 528 | 6Q | 6 GiB |
| 529 | 8Q | 8 GiB |
| 530 | 12Q | 12 GiB |
| 531 | 16Q | 16 GiB |
| 532 | 24Q | 24 GiB |
| 533 | 48Q | 48 GiB |

The card also offers NVS-class types. NVIDIA's daemon offers only the types that fit the card's memory.
Set the type with `sudo geforce-sriov setup --type ADDRESS=ID`, or with `type.ADDRESS` in the config. Every VF of the card gets it, unless you give each VF its own type with `vf_types.ADDRESS` ([Mixed sizes](configuration.md#mixed-sizes)).
The vGPUs you run at once must fit in the card's memory together. For example, a 20 GB card holds four `4Q` vGPUs, its default, and a 10 GB card holds four `2Q` vGPUs. See [Choosing a vGPU type](configuration.md#choosing-a-vgpu-type) for the rule.

## Host driver

Ampere runs NVIDIA's proprietary vGPU host driver with `NVreg_EnableGpuFirmware=0`, so the driver runs on the host CPU.

`install` patches copies of your own NVIDIA files:

- It applies the object revisions, in order, to a copy of your own `nv-kernel.o_binary`. Every host gets the scheduler, probe gate, VF count and type table acceptance revisions. A host with an Ada card selected gets one or two more, and a host with a Blackwell card selected two more. With the host display on an Ampere or Ada boot GPU, the build also gets the display change ([The display change](driver-patch.md#the-display-change)), so changing the display card means a rebuild. `install` then builds and installs `nvidia.ko` from the output of the last revision. See [Revisions](driver-patch.md#revisions).
- It applies the OpenGL revision to a copy of your own `libnvidia-vgpu.so` and points the `libnvidia-vgpu.so` symlink at the plugin copy.
- It writes the module option `options nvidia NVreg_EnableGpuFirmware=0` to `/etc/modprobe.d/`, unless a file there already sets it to 0.

`install` checks every step. It finds each place to patch by its code, so it takes any 580.x host driver. It refuses a file where it cannot find a place exactly once, and gives the reason. See [Supported inputs](driver-patch.md#supported-inputs).
It compares the finished module with your stock module and refuses any other difference. See [Compare with a stock build](driver-patch.md#compare-with-a-stock-build).

When no selected GPU is Ada, the VM video memory changes are **not** applied.
On a mixed host the module carries them, and they act only on Ada cards. See [VM video memory](ada.md#vm-video-memory).
With `--skip-driver`, you must do those steps yourself. See [The manual path](driver-patch.md#the-manual-path).

The shared module's revisions have these effects on Ampere:

```mermaid
flowchart LR
    scheduler["Scheduler revision"] --> runlist["Avoid scheduler shutdown"]
    probe["Probe gate revision"] --> unchanged["No effect at architecture 0x17"]
    count["VF count revision"] --> vfs["Force four VFs"]
    table["Type table acceptance revision"] --> types["Accept the scaled type counts"]
```

## Bring-up differences

Ampere follows [First boot](getting-started.md#first-boot), with the same activation and the same `check` before each VM start. See [activate and the VF power gate](technical-reference.md#activate-and-the-vf-power-gate) for the steps.

`activate` also handles a boot display GPU. With the host display on, it refuses unless the display modules are installed, and then hands the GPU's console to them. With the host display off, the default, it releases the firmware framebuffer before it removes the card. See [Boot display GPU](host.md#boot-display-gpu).

## Guests and VMs

geforce-sriov does not change the guest kernel driver.
Use the guest drivers of the same NVIDIA vGPU software release as the host driver, and run the [guest tools](vms.md#guest-tools). They set `RMSetVgpuGspPluginOffloadMode=0` and patch a few NVIDIA files in the guest. See [Guests](vms.md#guests) for the steps.
License each guest with your own NVIDIA license. See [License the guest](getting-started.md#license-the-guest).

Each VF backs one vGPU of the GPU's vGPU type. With the VM stopped, attach a VF with `sudo geforce-sriov vm attach VM`, and use the q35 machine type. See [Create a VM](vms.md#create-a-vm) for what the command writes on Proxmox VE, libvirt and plain QEMU, and for the cases it refuses.

## Screenshots

All three show an Ampere setup with NVIDIA's vGPU host driver 580.159.01.

<a href="images/ampere/proxmox-host.png"><img src="images/ampere/proxmox-host.png" width="100%" alt="nvidia-smi on a Proxmox VE host: two Ampere cards and three vGPU processes"></a>

`nvidia-smi` on the Proxmox VE host lists two physical Ampere cards.
Three vGPUs are running. Each is a 4 GiB vGPU, shown as 4032 MiB in the process list.

<a href="images/ampere/debian-guest.png"><img src="images/ampere/debian-guest.png" width="100%" alt="Debian 12 guest desktop with fastfetch and nvidia-smi showing an RTXA6000-4Q vGPU"></a>

A Debian 12 guest desktop.
`fastfetch` on the left shows the guest's specs.
On the right, `nvidia-smi` shows the vGPU as `NVIDIA RTXA6000-4Q` with 4096 MiB and guest driver 580.159.03. A CUDA test program runs on it.

<a href="images/ampere/windows11-guest.jpg"><img src="images/ampere/windows11-guest.jpg" width="100%" alt="Windows 11 guest with Settings, NVIDIA Control Panel and GPU-Z showing an RTXA6000-4Q vGPU"></a>

A Windows 11 guest.
Settings > About, the NVIDIA Control Panel and GPU-Z all show the vGPU as `NVIDIA RTXA6000-4Q` with 4 GB. The Control Panel is version 582.53.
GPU-Z reports the device as `10DE 2230 - 10DE 14FF`.

The guests see a vGPU profile called `RTXA6000-4Q`, not the GeForce name. geforce-sriov presents the card to NVIDIA's vGPU software as the professional RTX A6000, and the guests get that board's profiles.

<a href="images/linux-guest-ampere.png"><img src="images/linux-guest-ampere.png" width="100%" alt="Debian 12 guest with the desktop drawn by the vGPU, fastfetch and nvidia-smi showing an RTXA6000-4Q vGPU"></a>

An alternate view of the Debian 12 guest on an Ampere card. The desktop is drawn by the vGPU.

## Known limits

- `vfs` accepts values from 1 to 4, and a global `vfs` above 4 is refused naming ARI. The VFs take functions 4 to 7 of the card's slot, because the GPU decodes function numbers 0 to 7 only.
