# Supported cards

This page lists the supported cards and how the generations combine on one host. Use it to check your card or to plan a mixed host.

The device table in `include/gs_devices.h` lists the cards geforce-sriov acts on and how it handles each generation.
The kernel module, the CLI and the identity hook all use this table. `geforce-sriov status` shows whether each GPU of this host is in it.
This page is a readable copy. If it disagrees with the header, the header is correct.

- A listed ID means the tools act on that card when you select it.
- Every entry is one exact PCI device ID with vendor `10de`. There are no ranges.
- A card whose ID is not listed is not presented or activated, and `install --dry-run`, `install --device` and `setup` refuse it as missing from the device table. The rebuilt `nvidia.ko` still applies to it whenever it is bound to `nvidia` ([Combining generations](#combining-generations)).

## Contents

- [Generations](#generations)
- [Status of every row](#status-of-every-row)
- [Combining generations](#combining-generations)
- [Rows](#rows)
- [Capability positions per generation](#capability-positions-per-generation)
- [Excluded](#excluded)

## Generations

```mermaid
flowchart LR
    GPU["GPU"] --> AMPERE["Ampere"]
    GPU --> ADA["Ada"]
    GPU --> BLACKWELL["Blackwell"]
    AMPERE --> A6000["RTX A6000"]
    ADA --> RTX6000["RTX 6000 Ada"]
    BLACKWELL --> PRO6000["RTX PRO 6000 Blackwell Server Edition"]
```

| Generation | Presented as | Status | Page |
|---|---|---|---|
| Ampere | RTX A6000, `10de:2230` | supported | [Ampere](ampere.md) |
| Ada | RTX 6000 Ada, `10de:26b1` | supported | [Ada](ada.md) |
| Blackwell | RTX PRO 6000 Blackwell Server Edition, `10de:2bb5` | supported | [Blackwell](blackwell.md) |

NVIDIA's vGPU software sees each card as the professional card named in the *Presented as* column.
It also sees the card with a subsystem ID that names the card's memory, so that it picks the card's own section of the vGPU type table. See [Identity per generation](technical-reference.md#identity-per-generation) for the details.

## Status of every row

Every listed card is supported, the laptop rows included ([Laptop support](laptops.md)). Every R580 driver build is supported too: 580.x host drivers, with the guest drivers of the same NVIDIA vGPU software release. [Supported versions](getting-started.md#supported-versions) lists the versions this release supports.
`install` finds each place it patches by its code. It stops with the reason, before it changes anything, when it does not find a place exactly once.
If you use the manual path with `--skip-driver`, `activate` still refuses until the module, the plugin copy and the module option are in place.
See [Ampere](ampere.md), [Ada](ada.md) and [Blackwell](blackwell.md) for hardware details.

- `geforce-sriov status` lists the GPUs of this host and says when one is not in the device table. [Rows](#rows) lists every row with its
  device ID, die, name and generation.
- Each row carries the positions of the hidden capabilities that its card has. Laptop and embedded rows use the positions of their generation ([Laptop support](laptops.md#ampere-and-ada-laptop-gpus)).
  The kernel module re-reads and validates each header on the running card. It does nothing if the header does not match.

> [!IMPORTANT]
> Choose vGPU types that fit your card's physical VRAM. A [vGPU type](glossary.md#vgpu-type), also called a profile, has a fixed memory size, and the vGPUs you run at once must fit in the card's memory together. See [Choosing a vGPU type](configuration.md#choosing-a-vgpu-type) for the rule and the type list.

If you have a card from this table, please submit a
[compatibility report](https://github.com/noon-at-cgn/geforce-sriov/issues/new?template=compatibility-report.yml),
whether it works or not.

## Combining generations

Ampere, Ada and Blackwell cards can share one host. All of them use the same host driver path.
Select up to 32 cards, with one `--device` per card.
Each card uses its generation's target, and `activate` and `check` process every selected card.
Select every card you use.

Rules that apply to every combination:

- One host module serves all cards, so it includes every revision that any selected generation needs ([Which revisions to make](driver-patch.md#which-revisions-to-make)). Loading `nvidia` binds
  every NVIDIA card on the host that no other driver holds, so select every card you will use.
- The rebuilt `nvidia.ko` applies to every card bound to it, selected or not.
- Its VF-count revision forces 4 virtual functions on every Turing, Ampere and Ada card bound to it, whatever its row. Each virtual function ([VF](glossary.md#vf)) serves one vGPU.
- The default VF count is 4 on every generation, or fewer when the card's memory holds fewer vGPUs of the card's type.
- Ampere and Ada cards present at most 4 VFs, because the GPU decodes function numbers 0 to 7 only. A global `vfs` above 4 is refused when an Ampere or Ada card is selected, and the message names ARI. A Blackwell card decodes ARI function numbers and presents up to 16 VFs.
- Every card takes one vGPU size for all its VFs, unless you give each VF its own type with `vf_types.ADDRESS`. A card the host uses (the host display on it, or host CUDA) takes one size only ([Mixed sizes](configuration.md#mixed-sizes)).
- The selection, `bdfs`, limits what the kernel module presents for SR-IOV. It also limits the identity hook
  and `activate`. NVIDIA's driver still binds a card outside the selection, but nothing activates it. The exception is a card outside the device table that NVIDIA's driver cannot start. See [A GPU that NVIDIA's driver cannot start](host.md#a-gpu-that-nvidias-driver-cannot-start).
- `status` and `install --dry-run` print one note (INFO) when a selection holds two generations. Nothing refuses the selection itself.
- `setup --type N` is refused when the selection holds two generations, because type IDs differ per generation. It is also refused with exit 3 when a selected card does not offer that type. Omit it to give each card its default type, the largest type that lets all of its VFs run at the same time ([The default type](configuration.md#the-default-type)). To choose a type for one card, use `setup --type ADDRESS=N`, which sets `type.ADDRESS`.
- `activate` restarts NVIDIA's daemons for the whole host, so it refuses while a GPU outside `bdfs`
  has VFs.

See [Ampere](ampere.md#with-the-other-generation), [Ada](ada.md#with-the-other-generation) and [Blackwell](blackwell.md#with-other-cards) for how startup works on a mixed host. [Performance](performance.md#the-host-and-the-vms-share-one-card) has a screenshot of a Proxmox VE host with vGPU processes.

See [the technical reference](technical-reference.md#multiple-gpus-and-pci-topology) for host layouts such as switches, shared buses, IOMMU groups and BAR space.

## Rows

| Device | Die | Product | Generation |
|---|---|---|---|
| `2203` | GA102 | GeForce RTX 3090 Ti | Ampere |
| `2204` | GA102 | GeForce RTX 3090 | Ampere |
| `2206` | GA102 | GeForce RTX 3080 | Ampere |
| `2208` | GA102 | GeForce RTX 3080 Ti | Ampere |
| `220a` | GA102 | GeForce RTX 3080 12GB | Ampere |
| `2216` | GA102 | GeForce RTX 3080 LHR | Ampere |
| `2482` | GA104 | GeForce RTX 3070 Ti | Ampere |
| `2484` | GA104 | GeForce RTX 3070 | Ampere |
| `2486` | GA104 | GeForce RTX 3060 Ti | Ampere |
| `2487` | GA104 | GeForce RTX 3060 | Ampere |
| `2488` | GA104 | GeForce RTX 3070 LHR | Ampere |
| `2489` | GA104 | GeForce RTX 3060 Ti LHR | Ampere |
| `249c` | GA104 | GeForce RTX 3080 Laptop GPU | Ampere |
| `249d` | GA104 | GeForce RTX 3070 Laptop GPU | Ampere |
| `24a0` | GA104 | GeForce RTX 3070 Ti Laptop GPU | Ampere |
| `24b0` | GA104 | RTX A4000 | Ampere |
| `24b6` | GA104 | RTX A5000 Laptop GPU | Ampere |
| `24b7` | GA104 | RTX A4000 Mobile | Ampere |
| `24b8` | GA104 | RTX A3000 Mobile | Ampere |
| `24b9` | GA104 | RTX A3000 12GB Laptop GPU | Ampere |
| `24ba` | GA104 | RTX A4500 Laptop GPU | Ampere |
| `24bb` | GA104 | RTX A3000 Laptop GPU | Ampere |
| `24dc` | GA104 | GeForce RTX 3080 Laptop GPU | Ampere |
| `24dd` | GA104 | GeForce RTX 3070 Laptop GPU | Ampere |
| `24e0` | GA104 | GeForce RTX 3070 Ti Laptop GPU | Ampere |
| `2503` | GA106 | GeForce RTX 3060 | Ampere |
| `2504` | GA106 | GeForce RTX 3060 LHR | Ampere |
| `2507` | GA106 | GeForce RTX 3050 | Ampere |
| `2520` | GA106 | GeForce RTX 3060 Laptop GPU | Ampere |
| `2523` | GA106 | GeForce RTX 3050 Ti Laptop GPU | Ampere |
| `2544` | GA106 | GeForce RTX 3060 | Ampere |
| `2560` | GA106 | GeForce RTX 3060 Laptop GPU | Ampere |
| `2563` | GA106 | GeForce RTX 3050 Ti Mobile / Max-Q | Ampere |
| `2571` | GA106 | RTX A2000 12GB | Ampere |
| `2582` | GA107 | GeForce RTX 3050 8GB | Ampere |
| `2584` | GA107 | GeForce RTX 3050 6GB | Ampere |
| `25a0` | GA107 | GeForce RTX 3050 Ti Laptop GPU | Ampere |
| `25a2` | GA107 | GeForce RTX 3050 Laptop GPU | Ampere |
| `25a5` | GA107 | GeForce RTX 3050 Mobile | Ampere |
| `25a6` | GA107 | GeForce MX570 | Ampere |
| `25a7` | GA107 | GeForce MX570 | Ampere |
| `25a9` | GA107 | GeForce RTX 2050 | Ampere |
| `25ab` | GA107 | GeForce RTX 3050 4GB Laptop GPU | Ampere |
| `25ac` | GA107 | GeForce RTX 3050 6GB Laptop GPU | Ampere |
| `25ad` | GA107 | GeForce RTX 2050 | Ampere |
| `25b8` | GA107 | RTX A2000 Mobile | Ampere |
| `25b9` | GA107 | RTX A1000 Laptop GPU | Ampere |
| `25ba` | GA107 | RTX A2000 8GB Laptop GPU | Ampere |
| `25bb` | GA107 | RTX A500 Laptop GPU | Ampere |
| `25bc` | GA107 | RTX A1000 6GB Laptop GPU | Ampere |
| `25bd` | GA107 | RTX A500 Laptop GPU | Ampere |
| `25e0` | GA107 | GeForce RTX 3050 Ti Mobile | Ampere |
| `25e2` | GA107 | GeForce RTX 3050 Mobile | Ampere |
| `25e5` | GA107 | GeForce RTX 3050 Mobile | Ampere |
| `25ec` | GA107 | GeForce RTX 3050 6GB Laptop GPU | Ampere |
| `25ed` | GA107 | GeForce RTX 2050 | Ampere |
| `25f9` | GA107 | RTX A1000 Embedded GPU | Ampere |
| `25fa` | GA107 | RTX A2000 Embedded GPU | Ampere |
| `25fb` | GA107 | RTX A500 Embedded GPU | Ampere |
| `2684` | AD102 | GeForce RTX 4090 | Ada |
| `2685` | AD102 | GeForce RTX 4090 D | Ada |
| `2689` | AD102 | GeForce RTX 4070 Ti SUPER | Ada |
| `2702` | AD103 | GeForce RTX 4080 SUPER | Ada |
| `2704` | AD103 | GeForce RTX 4080 | Ada |
| `2705` | AD103 | GeForce RTX 4070 Ti SUPER | Ada |
| `2709` | AD103 | GeForce RTX 4070 | Ada |
| `2717` | AD103 | GeForce RTX 4090 Laptop GPU | Ada |
| `2730` | AD103 | RTX 5000 Ada Generation Laptop GPU | Ada |
| `2757` | AD103 | GeForce RTX 4090 Laptop GPU | Ada |
| `2770` | AD103 | RTX 5000 Ada Generation Embedded GPU | Ada |
| `2782` | AD104 | GeForce RTX 4070 Ti | Ada |
| `2783` | AD104 | GeForce RTX 4070 SUPER | Ada |
| `2786` | AD104 | GeForce RTX 4070 | Ada |
| `2788` | AD104 | GeForce RTX 4060 Ti | Ada |
| `27a0` | AD104 | GeForce RTX 4080 Max-Q / Mobile | Ada |
| `27b1` | AD104 | RTX 4500 Ada Generation | Ada |
| `27b2` | AD104 | RTX 4000 Ada Generation | Ada |
| `27ba` | AD104 | RTX 4000 Ada Generation Laptop GPU | Ada |
| `27bb` | AD104 | RTX 3500 Ada Generation Laptop GPU | Ada |
| `27e0` | AD104 | GeForce RTX 4080 Laptop GPU | Ada |
| `27fb` | AD104 | RTX 3500 Ada Generation Embedded GPU | Ada |
| `2803` | AD106 | GeForce RTX 4060 Ti | Ada |
| `2805` | AD106 | GeForce RTX 4060 Ti 16GB | Ada |
| `2820` | AD106 | GeForce RTX 4070 Laptop GPU | Ada |
| `2838` | AD106 | RTX 3000 Ada Generation Laptop GPU | Ada |
| `2860` | AD106 | GeForce RTX 4070 Laptop GPU | Ada |
| `2882` | AD107 | GeForce RTX 4060 | Ada |
| `28a0` | AD107 | GeForce RTX 4060 Laptop GPU | Ada |
| `28a1` | AD107 | GeForce RTX 4050 Laptop GPU | Ada |
| `28b0` | AD107 | RTX 2000 / 2000E Ada Generation | Ada |
| `28b8` | AD107 | RTX 2000 Ada Laptop GPU | Ada |
| `28b9` | AD107 | RTX 1000 Ada Generation Laptop GPU | Ada |
| `28ba` | AD107 | RTX 500 Ada Generation Laptop GPU | Ada |
| `28bb` | AD107 | RTX 500 Ada Generation Laptop GPU | Ada |
| `28e0` | AD107 | GeForce RTX 4060 Laptop GPU | Ada |
| `28e1` | AD107 | GeForce RTX 4050 Laptop GPU | Ada |
| `28e3` | AD107 | GeForce RTX 3050 A Laptop GPU | Ada |
| `2b85` | GB202 | GeForce RTX 5090 | Blackwell |
| `2b87` | GB202 | GeForce RTX 5090 D | Blackwell |
| `2b8c` | GB202 | GeForce RTX 5090 D v2 | Blackwell |
| `2bb1` | GB202GL | RTX PRO 6000 Blackwell Workstation Edition | Blackwell |
| `2bb4` | GB202GL | RTX PRO 6000 Blackwell Max-Q Workstation Edition | Blackwell |
| `2c02` | GB203 | GeForce RTX 5080 | Blackwell |
| `2c05` | GB203 | GeForce RTX 5070 Ti | Blackwell |
| `2c18` | GB203M | GeForce RTX 5090 Laptop GPU | Blackwell |
| `2c19` | GB203M | GeForce RTX 5080 Laptop GPU | Blackwell |
| `2c31` | GB203GL | RTX PRO 4500 Blackwell | Blackwell |
| `2c33` | GB203GL | RTX PRO 4000 Blackwell SFF Edition | Blackwell |
| `2c34` | GB203GL | RTX PRO 4000 Blackwell | Blackwell |
| `2c38` | GB203GLM | RTX PRO 5000 Blackwell Generation Laptop GPU | Blackwell |
| `2c39` | GB203GLM | RTX PRO 4000 Blackwell Generation Laptop GPU | Blackwell |
| `2c58` | GB203M | GeForce RTX 5090 Laptop GPU | Blackwell |
| `2c59` | GB203M | GeForce RTX 5080 Laptop GPU | Blackwell |
| `2c77` | GB203GLM | RTX PRO 5000 Blackwell Embedded GPU | Blackwell |
| `2c79` | GB203GLM | RTX PRO 4000 Blackwell Embedded GPU | Blackwell |
| `2d04` | GB206 | GeForce RTX 5060 Ti | Blackwell |
| `2d05` | GB206 | GeForce RTX 5060 | Blackwell |
| `2d18` | GB206M | GeForce RTX 5070 Laptop GPU | Blackwell |
| `2d19` | GB206M | GeForce RTX 5060 Laptop GPU | Blackwell |
| `2d30` | GB206GL | RTX PRO 2000 Blackwell | Blackwell |
| `2d39` | GB206GLM | RTX PRO 2000 Blackwell Generation Laptop GPU | Blackwell |
| `2d58` | GB206M | GeForce RTX 5070 Laptop GPU | Blackwell |
| `2d59` | GB206M | GeForce RTX 5060 Laptop GPU | Blackwell |
| `2d79` | GB206GLM | RTX PRO 2000 Blackwell Embedded GPU | Blackwell |
| `2d83` | GB207 | GeForce RTX 5050 | Blackwell |
| `2d98` | GB207M | GeForce RTX 5050 Laptop GPU | Blackwell |
| `2db8` | GB207GLM | RTX PRO 1000 Blackwell Generation Laptop GPU | Blackwell |
| `2db9` | GB207GLM | RTX PRO 500 Blackwell Generation Laptop GPU | Blackwell |
| `2dd8` | GB207M | GeForce RTX 5050 Laptop GPU | Blackwell |
| `2df9` | GB207GLM | RTX PRO 500 Blackwell Embedded GPU | Blackwell |
| `2f04` | GB205 | GeForce RTX 5070 | Blackwell |
| `2f18` | GB205M | GeForce RTX 5070 Ti Laptop GPU | Blackwell |
| `2f38` | GB205GLM | RTX PRO 3000 Blackwell Generation Laptop GPU | Blackwell |
| `2f58` | GB205M | GeForce RTX 5070 Ti Laptop GPU | Blackwell |

The Ampere and Ada desktop workstation rows are `24b0`, `2571`, `27b1`, `27b2` and `28b0`. They carry the same hidden SR-IOV block as the GeForce cards of their generation and are handled the same way.
The laptop and embedded rows, including workstation parts, take the same path with added power guards. See [Laptop support](laptops.md).
See [Ada](ada.md) for the Ada rows and [Blackwell](blackwell.md) for the Blackwell rows.
The Blackwell rows that name a laptop, mobile or embedded part take the laptop path with its power guards. If a card from any Blackwell row shows no SR-IOV capability, the tools refuse it when you select it.

## Capability positions per generation

The kernel module exposes capabilities that the card hides in its PCI config space.
The table lists their positions and the register bit that hides MSI-X.

| Generation | SR-IOV | ARI | MSI-X | MSI-X hide bit |
|---|---|---|---|---|
| Ampere | hidden at `0xBCC` (TotalVFs 16, first VF offset 4, stride 1) | hidden at `0xC14` | `0xC8` | `0x41C` bit 29 |
| Ada | hidden at `0xBCC` (first VF offset 4, stride 1) | hidden at `0xC14` | `0xC8` | `0x41C` bit 29 |
| Blackwell | in the standard capability list | in the standard capability list | in the standard capability list | none |

TotalVFs is 1 on most Ada cards and 16 on the RTX 2000 / 2000E Ada Generation (`28b0`).
On Ada, the VF-count revision of the host module makes NVIDIA's driver report 4.

A Blackwell card shows its own TotalVFs in the standard capability list. The livepatch module `geforce_sriov` raises it for the kernel when the card can present more VFs ([More than one VF per card](blackwell.md#more-than-one-vf-per-card)).

The VF count is a standard SR-IOV setting.
Set it with `sudo geforce-sriov setup` or with `vfs.ADDRESS=N` in the config: 1 to 4 on Ampere and Ada, 1 to 16 on Blackwell. The default is 4, or fewer when the card's memory holds fewer vGPUs of the card's type.
If the card has no enabled VFs, `activate` enables every presented VF.

- ARI and MSI-X are on by default (`setup --ari=on|off`, `--msix=on|off`). The switches apply to Ampere and Ada cards, which hide ARI and MSI-X on their VFs. A Blackwell card shows both itself, so they do not change it.
- On Ampere and Ada, ARI is enabled in software: the module presents the card's ARI capability and turns on ARI forwarding in the bridge above it. The card does not answer functions above 7.
- A Blackwell card decodes ARI function numbers behind a port that forwards ARI. The livepatch module raises its VF count when it loads, so a new Blackwell count needs a reboot. A higher count set in the config file by hand also needs `sudo geforce-sriov rebuild` before the reboot; `setup` does it itself.
- On an Ada card that reports 1, `status` and `install --dry-run` report the hardware default of 1 and the count that geforce-sriov presents, 4 by default.

The module also checks each card's reported first VF offset and stride.
The module refuses to load, or the kernel sets up no SR-IOV on that card, when:

- a VF would land on the card's own function, or two VFs would share a function
- a VF would land beyond function 7 or on a function another device already uses
- the card's NumVFs register does not read back the value the kernel wrote during setup

## Excluded

- Turing and earlier: NVIDIA does not support SR-IOV on Turing or earlier generations
  ([NVIDIA's list of supported platforms](https://docs.nvidia.com/vgpu/19.0/grid-vgpu-release-notes-red-hat-el-kvm/validated-platforms.html)).
  For these cards, use [polloloco/vgpu-proxmox](https://gitlab.com/polloloco/vgpu-proxmox).
- Other professional cards: they have NVIDIA's own vGPU support and are not in the device table, so
  no component presents or activates them. The rebuilt `nvidia.ko` still applies to them
  when they are bound to `nvidia`.
