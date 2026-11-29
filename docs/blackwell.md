# Blackwell support

Use this page for what is specific to a Blackwell card: how it is presented, how it gets more than one VF, and what its guests need.

## Contents

- [At a glance](#at-a-glance)
- [How it works](#how-it-works)
- [With other cards](#with-other-cards)
- [More than one VF per card](#more-than-one-vf-per-card)
- [Guests](#guests)
- [Screenshots](#screenshots)
- [Known limits](#known-limits)

## At a glance

| Item | Value |
|---|---|
| Device IDs | Every Blackwell row in [devices.md](devices.md#rows). Example card: `10de:2d04` (RTX 5060 Ti, GB206) |
| Presented as | RTX PRO 6000 Blackwell Server Edition, `10de:2bb5` |
| Host driver | Any 580.x vGPU host driver (NVIDIA vGPU software 19.x) |
| Livepatch | `geforce_sriov` module ([livepatch](glossary.md#livepatch)) |
| VFs per card | 1 to 16, default 4, or fewer when the card's memory holds fewer vGPUs of its type ([VF](glossary.md#vf)) |

Every R580 build is supported: 580.x host drivers, with the guest drivers of the same NVIDIA vGPU software release. See [Supported versions](getting-started.md#supported-versions) for the recommended versions.

## How it works

- NVIDIA's vGPU software does not list the GeForce and most workstation Blackwell cards. geforce-sriov presents every Blackwell card to that software as an RTX PRO 6000 Blackwell Server Edition, whatever its model.
- A Blackwell card shows SR-IOV, ARI and MSI-X in its PCI capability list. The `geforce_sriov` module raises the VF count that the kernel sees for the card ([More than one VF per card](#more-than-one-vf-per-card)).
- NVIDIA's host driver needs one setting to attach a Blackwell card, and each Blackwell guest needs the same setting. When the host has a Blackwell card, selected for VMs or not (a Blackwell boot display GPU counts too), `install` writes `/etc/modprobe.d/geforce-sriov-registry.conf` with the setting for the host:

  ```text
  options nvidia NVreg_RegistryDwords="Rm4598628=0xbf5ae9c6"
  ```

  It takes effect the next time `nvidia` loads, so after the next reboot. If another file in `/etc/modprobe.d/` already sets `NVreg_RegistryDwords` for `nvidia`, add `Rm4598628=0xbf5ae9c6` to that line: `install` refuses before it changes anything until the line has it. `install` removes the file when the host has no Blackwell card, and `uninstall` removes it.

## With other cards

A Blackwell card can share the host with Ampere and Ada cards. Select each with its own `--device`. Each card gets its own count and type with `vfs.ADDRESS` and `type.ADDRESS` ([Per-card choices](configuration.md#per-card-choices)).

## More than one VF per card

A Blackwell card reports one VF. NVIDIA's driver takes its VF count from the kernel, so the `geforce_sriov` module shows the kernel a higher count for the card, `vfs` VFs. The default is 4, and the most is 16. A Blackwell card decodes ARI function numbers, so it is not held to 4 VFs as Ampere and Ada cards are.

At boot:

1. The livepatch unit loads the module with the count for each Blackwell card.
2. Activation wakes the card's root port, removes the card's functions and rescans the emptied bus once. The kernel then gives the bus a window sized for the raised count.
3. Activation reads the grown window and checks that the VFs fit before it enables them. The root port's power setting goes back to what it was.
4. NVIDIA's driver creates the VFs, and `activate` gives a vGPU type to each VF that a VM names. `vm attach` types the other VFs when it gives them to a VM. The driver keeps the VF count that `install` wrote into it for a Blackwell card ([What install does](driver-patch.md#what-install-does)).

The module reads the count when it loads, so a new count for a Blackwell card takes effect after a reboot. The driver build must also accept the count. When it does not, `status` says so and names `sudo geforce-sriov rebuild`.

The count is the lowest of:

- `vfs` or `vfs.ADDRESS` from the config. Without a count of your own, the default is 4, or fewer when the card's memory holds fewer vGPUs of the card's type.
- The VFs that fit the address space above the card.
- The VFs that land on free functions of the card's bus. Behind a root port that forwards ARI, the VFs sit on functions 1 and up. Without ARI forwarding, they must fit functions 1 to 7 of the card's slot.

`status` and the host checks say which of these limited the count. If the grown window still does not hold the VFs, activation stops before it enables one and names the window before and after the rescan and what the VFs need. Then try one of these:

- Set a lower `vfs.ADDRESS` and reboot the machine.
- Turn on Above 4G decoding in the firmware, or boot with `pci=realloc`.

geforce-sriov does not remove a root port, because that would take every device below it away.

## Guests

1. Attach the VF with `sudo geforce-sriov vm attach VM` ([Create a VM](vms.md#create-a-vm)). Use the q35 machine type, and turn the VM display off (`vga: none` on Proxmox VE) when the VF is the guest's only GPU.
2. Install NVIDIA's vGPU guest driver from the same vGPU software release as the host driver.
3. Run the guest tools ([Guests](vms.md#guests)). They set `RMSetVgpuGspPluginOffloadMode=0` in every guest and `Rm4598628=0xbf5ae9c6` in a Blackwell guest. A Linux guest gets both in one modprobe line, which is `options nvidia NVreg_RegistryDwords="RMSetVgpuGspPluginOffloadMode=0;Rm4598628=0xbf5ae9c6"`.
4. License the guest ([License the guest](getting-started.md#license-the-guest)).

`geforce-sriov vm check VM` reports an attachment that does not follow these rules.

Video encoding and decoding in a VM include AV1: ffmpeg's `av1_nvenc` encoder and its `av1_cuvid` and `-hwaccel cuda` decoders run on the vGPU, as do H.264 and HEVC ([Performance](performance.md#blackwell-a-vm-compared-with-the-host)).

## Screenshots

Debian 12 guest: the XFCE desktop is drawn by the vGPU, and `nvidia-smi` shows an RTX Pro 6000 Blackwell DC-8Q vGPU with 8 GB.

<a href="images/blackwell-linux-guest.png"><img src="images/blackwell-linux-guest.png" width="100%" alt="Debian 12 guest with the XFCE desktop drawn by the vGPU, fastfetch and nvidia-smi showing an RTX Pro 6000 Blackwell DC-8Q vGPU with 8 GB"></a>

Windows 11 guest: the RTX PRO 6000 Blackwell DC-8Q vGPU in Settings, GPU-Z and the NVIDIA Control Panel.

<a href="images/blackwell-windows-guest.jpg"><img src="images/blackwell-windows-guest.jpg" width="100%" alt="Windows 11 guest with an RTX PRO 6000 Blackwell DC-8Q vGPU in Settings, GPU-Z showing 8192 MB and driver 582.53, and the NVIDIA Control Panel"></a>

## Known limits

- The vGPUs you run at once must fit in the card's memory together. A count you set above the vGPUs of the card's type that its memory holds is refused before anything changes, and the message names the count that fits. See [Choosing a vGPU type](configuration.md#choosing-a-vgpu-type) for the rule.
- The default type is the largest type that lets all of the card's VFs run at the same time: 1521 (DC-4Q) on a 16 GB card, and 1519 (DC-3Q) with 2 VFs on an 8 GB card. See [Default VF count](getting-started.md#default-vf-count) for when `setup` knows the count.
- A card gets fewer VFs than `vfs` when the address space or the bus has no room for more. `status` says why ([More than one VF per card](#more-than-one-vf-per-card)).
- A changed VF count for a Blackwell card needs a reboot. A higher count set in the config file by hand also needs `sudo geforce-sriov rebuild` before the reboot. `setup` does that itself.
- `status` and the host checks say when the installed driver build lacks the two Blackwell VF count changes, or accepts fewer VFs than the card presents. The kernel then shows the VFs, but the VFs past the driver's count get no vGPU type. Run `sudo geforce-sriov rebuild` to build the driver for the count.
- Every VF of a card gets the same vGPU type, unless you give each VF its own type with `vf_types.ADDRESS`. A card the host uses (the host display on it, or host CUDA) takes one type only ([Mixed sizes](configuration.md#mixed-sizes)).
- On the card that draws the host desktop, a type that needs most of the card's memory starts only while the display manager is stopped at the moment the VM starts. `setup`, `vm attach` and `check` warn with the numbers ([After install](host.md#after-install)).
