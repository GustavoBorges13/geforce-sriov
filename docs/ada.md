# Ada support

Use this page for what is specific to an Ada card: how it is presented, how its VMs get video memory, how it comes up, and what its guests need.

## Contents

- [At a glance](#at-a-glance)
- [How it works](#how-it-works)
- [VM video memory](#vm-video-memory)
- [Bring-up differences](#bring-up-differences)
- [Guests and VMs](#guests-and-vms)
- [Screenshots](#screenshots)
- [Known limits](#known-limits)

## At a glance

| Item | Value |
|---|---|
| Device IDs | Every Ada row in [devices.md](devices.md#rows). Example card: `10de:2783` (RTX 4070 SUPER, AD104) |
| Laptop GPUs | Supported through the same path as the desktop cards ([Laptop support](laptops.md)) |
| Presented as | RTX 6000 Ada, `10de:26b1` |
| VFs per card | 1 to 4, default 4, or fewer when the card's memory holds fewer vGPUs of its type ([VF](glossary.md#vf)) |
| Host driver | Any 580.x vGPU host driver (NVIDIA vGPU software 19.x), run on the host CPU (`NVreg_EnableGpuFirmware=0`) |
| vGPU plugin | The patched plugin copy that `install` makes from the stock plugin |
| Host module | `nvidia.ko` built from the host driver's object with the scheduler, probe gate, VF count, type table acceptance and VM video memory revisions, and the display change when the host display is on an Ada boot GPU |
| Guest setting | `RMSetVgpuGspPluginOffloadMode=0` |

Every R580 build is supported: 580.x host drivers, with the guest drivers of the same NVIDIA vGPU software release. See [Supported versions](getting-started.md#supported-versions) for the recommended versions.

## How it works

NVIDIA's vGPU software does not list the GeForce cards and some workstation cards. geforce-sriov reveals the card's hidden SR-IOV virtual functions (VFs) and presents the card to NVIDIA's software as an RTX 6000 Ada, whatever its model. Most Ada cards report 1 VF. `install` makes NVIDIA's driver accept 4.

- The identity hook presents the card as an RTX 6000 Ada.
- NVIDIA's stock host module refuses Ada cards on a vGPU host. `install` removes that check, and the driver runs on the host CPU.
- The scheduler change keeps guest GPU work from stalling. Ampere uses the same change.
- The VM video memory changes size each VM's fixed slot as on NVIDIA's datacenter boards, or let a VM take free memory when the host uses the card. See [VM video memory](#vm-video-memory).

See [Revisions](driver-patch.md#revisions) for the symbols, codes and byte details.

With the default type on a 12 GB card (943, 3Q: the largest type that lets all four VFs run at the same time):

```mermaid
flowchart TD
    card["Ada card"] -->|Presented as| identity["RTX 6000 Ada · 10de:26b1"]
    identity --> host["Patched host module and plugin"]
    host --> vfs["Four VFs · type 943"]
    vfs --> guests["VFIO guests · 3 GiB each"]
```

### With the other generation

An Ada card can share the host with Ampere and Blackwell cards. Select each card with its own `--device`. See [Combining generations](devices.md#combining-generations) for the rules.

- One module and one plugin serve every generation.
- `activate` refuses any plugin other than the patched copy that the build record names, NVIDIA's stock plugin included.
- Each generation has its own type IDs. `type.ADDRESS` in the config sets the type of one card. Without it, each card gets its default type.
- `setup --type N` is refused when the selection holds two generations, or when a selected card does not offer that type. Give each card its own type with `setup --type ADDRESS=N` instead.
- The recovery rule is host-wide. If any card disappears from `lspci` or the host cannot be reached, power the whole machine off and on. See [The one rule](recovery.md#the-one-rule).

<a id="choosing-a-profile"></a>
### Choosing a vGPU type

A vGPU type, also called a profile, sets how much of the card's memory each vGPU gets. The card offers the RTX 6000 Ada types. Its Q types are:

| Type | Profile | Size |
|---|---|---|
| 941 | 1Q | 1 GiB |
| 942 | 2Q | 2 GiB |
| 943 | 3Q | 3 GiB |
| 944 | 4Q | 4 GiB |
| 945 | 6Q | 6 GiB |
| 946 | 8Q | 8 GiB |
| 947 | 12Q | 12 GiB |
| 948 | 16Q | 16 GiB |
| 949 | 24Q | 24 GiB |
| 950 | 48Q | 48 GiB |

The card also offers NVS-class types. NVIDIA's daemon offers only the types that fit the card's memory. Set the type with `sudo geforce-sriov setup --type ADDRESS=ID`, or with `type.ADDRESS` in the config. Every VF of the card gets it, unless you give each VF its own type with `vf_types.ADDRESS` ([Mixed sizes](configuration.md#mixed-sizes)).

The vGPUs you run at once must fit in the card's memory together. See [Choosing a vGPU type](configuration.md#choosing-a-vgpu-type) for the rule and the counts.

## VM video memory

Where an Ada VM's video memory comes from depends on whether the host uses the card. Host use means the host display on the card (the boot GPU with `display=boot-gpu`) or host CUDA (`host_cuda=on`).

Without host use, the card keeps NVIDIA's fixed placement. Each VF has one fixed slot of the card's memory, which holds its VM's frame buffer. NVIDIA's driver sizes the slots with the formula it uses on NVIDIA's datacenter boards: the card's memory divided by the type's count, less a small driver heap and the type's reservation, never more than the type's frame buffer. The type's count of VMs then fits the card together, at any VF count, as on NVIDIA's 48 GB board. On its own, the driver uses another formula on a GeForce card, and the slots come out larger than the scaled counts allow. `install` builds the change that makes the driver use the datacenter formula, `ada-slot`, whenever a selected card is Ada ([Revisions](driver-patch.md#revisions)).

With host use, host programs take video memory too, and a host allocation can land in the fixed slot of a stopped VM. `install` then also builds `ada-placement`: an Ada VM has no fixed slot and takes one contiguous free piece of its size when it starts, as an Ampere VM does. On such a module:

- `nvidia-smi -q` reports that homogeneous placements are not supported for the Ada card.
- `placement_id` of each Ada VF (`/sys/bus/pci/devices/<vf>/nvidia/placement_id`) reads as not applicable.

A VM then needs one contiguous free piece of its size, so a full or fragmented card can refuse a VM. The VM is refused, not the host program. To start it, close host programs on that card.

```text
starts:   [####........####]   one free piece, large enough
refused:  [##....####....##]   same free memory, in two pieces
```

Both changes are part of NVIDIA's driver build. Turning host use on or off for an Ada card builds the driver again and needs a reboot. When the change is the host console on the boot display GPU, it needs a power cycle instead. `setup`'s plan says which. There is no other setting for them.

`status` and `check` print one line per Ada card:

- `VM video memory: NVIDIA's fixed slot for each VM (0, 2, ...)`: no host use, fixed slots.
- `VM video memory: taken from free memory when each VM starts`: host use, free placement.
- When the running driver does not match the card's host use, the line says so and names `sudo geforce-sriov rebuild`, then a reboot.

The host desktop and host CUDA put video memory on the card they use. See [Host desktop](host.md#host-desktop) and [Host CUDA](host.md#host-cuda).

With another host driver version and an Ada card, `install` stops when it cannot make these changes. See [Ada VM placement](technical-reference.md#ada-vm-placement) for the mechanism and the refusal.

## Bring-up differences

Ada follows [First boot](getting-started.md#first-boot): the boot units activate the card, and `check` gates every VM start. Activation works the same on every generation. See [activate and the VF power gate](technical-reference.md#activate-and-the-vf-power-gate) for its steps and [Run activate by hand](technical-reference.md#activate) to run it yourself.

Until you reboot the machine after `install`, the module that was loaded before stays in use. `status` and `check` say which module is loaded.

## Guests and VMs

Install NVIDIA's vGPU guest driver from the same vGPU software release as the host driver, then run the guest tools, which set `RMSetVgpuGspPluginOffloadMode=0`. Without the setting, a Linux guest driver fails to initialize the adapter in a loop with resource manager error `0x22:0x65:897`, and a Windows guest shows Code 43. See [Guests](vms.md#guests) for the steps.

Attach the VF with `sudo geforce-sriov vm attach VM`. Use the q35 machine type, and turn the VM display off (`vga: none` on Proxmox VE) when the VF is the guest's only GPU. `geforce-sriov vm check VM` reports an attachment that does not follow these rules. See [Create a VM](vms.md#create-a-vm) for details.

## Screenshots

<a href="images/ada/proxmox-host.png"><img src="images/ada/proxmox-host.png" width="100%" alt="nvidia-smi on a Proxmox VE host showing two vGPU processes on the Ada card"></a>

The Proxmox VE host runs driver 580.159.01. `nvidia-smi` shows two vGPU processes on the Ada card, each using 2016 MiB.

<a href="images/ada/debian-guest.png"><img src="images/ada/debian-guest.png" width="100%" alt="Debian 12 guest with fastfetch and nvidia-smi showing an RTX6000-Ada-2Q vGPU"></a>

A Debian 12 guest shows `NVIDIA RTX6000-Ada-2Q` with 2048 MiB.

<a href="images/ada/windows11-guest.jpeg"><img src="images/ada/windows11-guest.jpeg" width="100%" alt="Windows 11 guest with Settings, NVIDIA Control Panel and GPU-Z showing an RTX 6000 Ada-2Q vGPU"></a>

A Windows 11 guest shows `NVIDIA RTX 6000 Ada-2Q` with 2 GB in Settings, NVIDIA Control Panel and GPU-Z.

## Known limits

- `vfs` accepts values from 1 to 4, and a global `vfs` above 4 is refused naming ARI. The VFs take functions 4 to 7 of the card's slot, because the GPU decodes function numbers 0 to 7 only.
- Xorg can segfault in `libGLX_nvidia.so.0` as the X server exits. The desktop session before that is not affected. See [The host desktop](technical-reference.md#the-host-desktop).
