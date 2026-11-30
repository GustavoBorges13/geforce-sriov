# Configuration and commands

This is a reference page, and you do not have to read it for normal installation. The usual path is in [Getting started](getting-started.md). Use this page to look up a configuration key, a command and its options, a systemd unit, a modprobe file or a kernel module parameter.
See [Configuration file](#configuration-file) for parsing and validation rules, and [Commands](#commands) for each command's complete option list.

## Contents

- [Common changes](#common-changes)
- [Configuration file](#configuration-file)
- [Commands](#commands)
- [Systemd units](#systemd-units)
- [Modprobe files](#modprobe-files)
- [Module parameters](#module-parameters)

## Common changes

The most frequent changes, each with the command to use.
The full reference follows below.

- Any setting: run `sudo geforce-sriov setup` and choose to change the settings. Before it changes anything, `setup` lists what each change costs: a reboot, or only an activation ([Installed host](#installed-host)).
- VFs per GPU: run `sudo geforce-sriov setup --vfs N` for every selected GPU, or `--vfs ADDRESS=N` for one GPU. They write `vfs=N` and `vfs.ADDRESS=N` in `/etc/geforce-sriov/config`. A VF (virtual function) is one slice of the GPU that a VM can use ([glossary](glossary.md#vf)).
  - Without a count of your own, each GPU gets 4 VFs, or fewer when its memory holds fewer vGPUs of its type ([Counts and the limits that lower them](#counts-and-the-limits-that-lower-them)).
  - Ampere and Ada present at most 4 VFs. A Blackwell card presents up to 16.
  - A new count takes a reboot.
- vGPU type: run `sudo geforce-sriov setup --type N` for every selected GPU, or `--type ADDRESS=N` for one GPU. They write `type.ADDRESS=N` in `/etc/geforce-sriov/config`. The [vGPU type](glossary.md#vgpu-type) fixes the memory of each vGPU.
  Stop the VMs of the GPU first. No reboot is needed ([Choosing a vGPU type](#choosing-a-vgpu-type)).
  - For libvirt and plain QEMU, `activate` resets the type of each idle VF that a VM names and writes the new type. Proxmox uses the type named in the VM's `mdev=` field, so update that field on existing attachments. On a Proxmox [keeper card](glossary.md#keeper-card), activation sets the type on every usable VF ([Frame-rate cap](#frame-rate-cap)).
  - If a running VM holds a VF, `activate` names the VM, changes nothing and refuses.
- Host console: run `sudo geforce-sriov setup --display=boot-gpu` or `--display=off`. NVIDIA does not officially support a host display on a vGPU card ([The host display and NVIDIA's defaults](host.md#the-host-display-and-nvidias-defaults)).
  - `off`, the default, gives KMS to no GPU, as on NVIDIA's vGPU host. A monitor on the boot display GPU then shows no host screen after activation ([With the host display off](host.md#with-the-host-display-off)).
  - `boot-gpu` gives KMS to the boot display GPU only. The console and desktop run on the boot GPU only ([the `display` key](#configuration-file) says why).
  - The host console needs the Linux driver package and NVIDIA's public kernel module source. `setup` takes the first from NVIDIA's vGPU software download and downloads the second ([What to download](getting-started.md#what-to-download)).
- Host CUDA: run `sudo ./geforce-sriov setup --host-cuda=on` or `--host-cuda=off` in the source folder. It is off by default. NVIDIA does not officially support host CUDA on a vGPU card.
  Host CUDA needs the Linux driver package ([What to download](getting-started.md#what-to-download)).
- Frame-rate cap: under best effort, run `sudo geforce-sriov setup --frame-rate-cap ADDRESS=off` to remove NVIDIA's frame-rate limit on one GPU ([Frame-rate cap](#frame-rate-cap)).
- vGPU scheduler: set `scheduler=equal-share` to share a GPU equally between busy VMs ([Choosing the vGPU scheduler](#choosing-the-vgpu-scheduler)).
- Applying a change: the `geforce_sriov` kernel module reads `ari`, `msix` and the VF count once, when it loads at boot. Changing them takes a reboot. On a Blackwell GPU, a higher VF count set in the config file by hand also needs `sudo geforce-sriov rebuild` before the reboot; `setup` does it itself.
  A vGPU type change does not need a reboot. See [Choosing a vGPU type](#choosing-a-vgpu-type) and [Turn features off](recovery.md#turn-features-off).

## Configuration file

The configuration file holds your GPU selection, feature switches, VF count and each generation's vGPU type.
`setup` writes it.

- Its path is `/etc/geforce-sriov/config`.
  - `status`, `check`, `activate`, `uninstall`, `report` and `vm` read the path in `$GEFORCE_SRIOV_CONFIG` instead when it is set.
  - `install` always uses `/etc/geforce-sriov/config`.
  - The boot units read only `/etc/geforce-sriov/config`, because their `ConditionPathExists` is fixed. On a host that is set up, `setup` refuses a `$GEFORCE_SRIOV_CONFIG` that names another file. It says so and changes nothing.
- It holds one `key=value` per line, with `#` comments and no spaces.
- Keys match `[a-z0-9_.:]+`: lowercase letters, digits, `_`, `.` and `:`.
- It must be owned by root and not writable by group or others.
- An annotated copy is installed as `/usr/local/share/geforce-sriov/config.example`
  ([config/config.example](../config/config.example)).

The keys:

| Key | Values | Default | Meaning |
|---|---|---|---|
| `bdfs` | 1–32 GPU addresses, comma-separated | none | GPUs that the kernel module, `activate` and the hook act on |
| `ari` | `on`/`off` | `on` | Reveal the hidden ARI capability of an Ampere or Ada GPU. No effect on a Blackwell GPU |
| `msix` | `on`/`off` | `on` | Reveal the hidden MSI-X interrupts of an Ampere or Ada GPU. No effect on a Blackwell GPU |
| `vfs` | 1–4 on Ampere and Ada, 1–16 on Blackwell | `4`; the default vGPU type follows the VF count | VFs presented per selected GPU |
| `sriov_manage` | absolute path | `/usr/lib/nvidia/sriov-manage` | NVIDIA's VF tool, which `activate` runs |
| `vfs.ADDRESS` | as `vfs` | none | VF count of one GPU |
| `type.ADDRESS` | vGPU type ID | none | vGPU type of one GPU |
| `vf_types.ADDRESS` | type IDs, comma-separated | none | One type for each VF of one GPU ([Mixed sizes](#mixed-sizes)) |
| `frame_rate_cap.ADDRESS` | `default`/`off` | `default` (NVIDIA's scheduler decides) | Frame-rate cap of one GPU's VMs under best effort |
| `scheduler` | `best-effort`/`equal-share`/`fixed-share` | `best-effort` | vGPU scheduler of the GPUs without their own key |
| `scheduler.ADDRESS` | `best-effort`/`equal-share`/`fixed-share` | `scheduler` | vGPU scheduler of one GPU |
| `guest_tools` | `on`/`off` | `on` | Guest tools ISO on the host and in VMs |
| `guest_tools_storage` | Proxmox storage ID | `local` | Proxmox storage that holds the ISO |
| `d3cold` | `off` | none (no consent) | Consent to keep laptop GPUs powered |
| `display` | `boot-gpu`/`off` | `off` | NVIDIA's display modules and KMS for the host console |
| `host_cuda` | `on`/`off` | `off` | CUDA programs on the host |
| `host_desktop` | `on`/`off` | `off` | NVIDIA's graphics libraries for the host desktop. `on` needs `display=boot-gpu` |

Details for each key:

- `bdfs`: the GPUs that the kernel module, `activate` and the hook act on. The hook in `nvidia-vgpud` presents each listed GPU as its vGPU target ([Identity per generation](technical-reference.md#identity-per-generation)). The rebuilt `nvidia.ko` applies to every GPU bound to it, selected or not ([What install does](driver-patch.md#what-install-does)).
- `ari`: reveals the GPU's hidden ARI capability and turns on ARI forwarding in the bridge above it. `pci=noari` on the kernel command line forces it off. Ampere and Ada GPUs hide ARI and MSI-X on their VFs, and the switch applies to them. A Blackwell GPU shows both itself, so the switch does not change a Blackwell GPU.
- `msix`: reveals the GPU's hidden MSI-X interrupts on an Ampere or Ada GPU. A Blackwell GPU shows MSI-X itself, so the switch does not change it.
- `vfs`: the VFs presented per selected GPU, 4 without the key. The default vGPU type follows the VF count ([The default type](#the-default-type), [Counts and the limits that lower them](#counts-and-the-limits-that-lower-them)). `setup --vfs N` writes it for every GPU.
  - Ampere and Ada present at most 4. A `vfs` above 4 is refused on them, and the message names ARI.
  - A Blackwell GPU presents up to 16.
- `sriov_manage`: NVIDIA's VF tool, which `activate` runs to create the VFs of a GPU that has none.
- `type.ADDRESS`: the vGPU type of one GPU, also used by `vm attach` and `check` ([Choosing a vGPU type](#choosing-a-vgpu-type)). `setup --type N` writes it for every GPU.
  Absent: the GPU's default type, the largest Q (CUDA) type that lets all of the GPU's VFs run at the same time ([The default type](#the-default-type)).
- `vfs.ADDRESS`: wins over `vfs`. The same limits apply.
- `vf_types.ADDRESS`: a type for each VF of one GPU ([Mixed sizes](#mixed-sizes)).
- `frame_rate_cap.ADDRESS`: see [Frame-rate cap](#frame-rate-cap) for how it is applied.
  - `off` lifts NVIDIA's frame-rate limit under best effort without changing the scheduler. Setup refuses `off` with equal share or fixed share because NVIDIA already disables the limiter there.
  - `default`, the same as no key, leaves the cap to NVIDIA's scheduler.
- `scheduler` ([Choosing the vGPU scheduler](#choosing-the-vgpu-scheduler)):
  - `best-effort` is NVIDIA's default. It keeps the frame-rate limit of a vGPU unless `frame_rate_cap.ADDRESS` lifts it.
  - `equal-share` shares the GPU equally between the running vGPUs and also removes that limit.
- `guest_tools`: puts the guest tools ISO on the host at install, and inserts it into a VM at `vm attach`. `off` does neither ([Guest tools](vms.md#guest-tools)).
- `guest_tools_storage`: the Proxmox VE storage must allow the content type `iso`. Other hosts keep the ISO in `/var/lib/geforce-sriov/guest-tools/`.
- `d3cold`: records consent to keep the selected laptop GPUs powered. Without it, `activate` refuses the run if a laptop GPU is selected. `setup --disable-d3cold` writes the key. Any value but `off` is refused ([Consent](laptops.md#consent)).
- `display`: builds NVIDIA's display modules and gives KMS (kernel mode setting) to the boot display GPU, so a monitor on it shows the host console ([Boot display GPU](host.md#boot-display-gpu)). NVIDIA's vGPU host driver runs a card without a display, and NVIDIA does not officially support a host display on a vGPU card. A host display uses video memory, so the largest vGPU types can fail to start while it runs ([The host display and NVIDIA's defaults](host.md#the-host-display-and-nvidias-defaults)).
  - `off` (an absent key, the default) builds no display modules. The boot display GPU shows no host screen after activation, and `setup`, `install --dry-run` and `status` say how to reach the host ([With the host display off](host.md#with-the-host-display-off)).
  - `boot-gpu`: KMS goes to the boot display GPU only, and the other selected GPUs serve VMs only. It needs the Linux driver package and NVIDIA's public kernel module source.
  - There is no value that gives KMS to a GPU that is not the boot display: NVIDIA's display module hangs the host GPU setup when it takes such a GPU.
  - Any other value is refused with `line N: display must be boot-gpu or off`. That includes `auto`, `on` and `boot`, which older versions wrote: edit the line to `display=boot-gpu` or `display=off`. `boot-gpu` does what `boot` did in 0.4.x.
- `host_cuda`: builds `nvidia-uvm` and installs NVIDIA's CUDA library and its NVENC and NVDEC libraries, so that CUDA and video programs can run on the host. Needs the Linux driver package ([Host CUDA](host.md#host-cuda)). NVIDIA does not officially support host CUDA on a vGPU card.
- `host_desktop`: installs NVIDIA's graphics libraries for the host desktop. NVIDIA does not officially support a host desktop on a vGPU card. See [X11 and Wayland](host.md#x11-and-wayland) and [The host display and NVIDIA's defaults](host.md#the-host-display-and-nvidias-defaults).
  - `off` (an absent key, the default) installs none.
  - `on` needs the host console, so `display` must be `boot-gpu`. A config file with `host_desktop=on` and `display=off` is refused with `host_desktop=on needs display=boot-gpu: the desktop draws on the host console of the boot GPU. Set display=boot-gpu, or host_desktop=off`.
  - With `on`, the install step installs the libraries when a selected GPU is the boot display, and needs the Linux driver package for them. When no selected GPU is the boot display, it skips them and says so. `status` then shows the desktop feature as off, and the host checks do not fail because the libraries are absent. Otherwise `on` means required: missing libraries are a failure in the host checks.
  - Any other value is refused with `line N: host_desktop must be on or off`. That includes `auto`, which older versions wrote: edit the line to `host_desktop=on` or `host_desktop=off`.

### Limits and validation

The parser takes a `vfs` or `vfs.ADDRESS` from 1 to 16.
Ampere and Ada present at most 4 VFs, so a count above 4 is refused on them. A Blackwell GPU takes up to 16.
`status` and `install --dry-run` show both counts: the hardware default and the count geforce-sriov presents.

The CLI refuses a file with an unknown key and names the line and the key.
When the key contains `vf`, the message also names `vfs`, the VF count key (`vfs=1..16`, default 4, Ampere and Ada at most 4).

`setup`, `install` and `install --dry-run` refuse these counts before any change.

The module's switches and VF count are fixed when it loads.
To change them, run `sudo geforce-sriov setup`, then reboot the machine, as after the first install.

See [Turn features off](recovery.md#turn-features-off) for the switch to turn off for each symptom.

### Choosing a vGPU type

A vGPU type, also called a profile, sets how much of the GPU's memory each vGPU gets. For example, type 527, RTXA6000-4Q, gets 4096 MiB.
Every VF of a GPU gets the same type. Proxmox sets it at VM start from `mdev=`, unless the cap keeper has already set it. On libvirt, `vm attach` sets the type. At boot, `activate` sets the type on VFs that libvirt domains or plain QEMU processes name.
`setup`, `activate`, `check` and `vm attach` use the first applicable value in this order:

```mermaid
flowchart TD
    card{"type.ADDRESS set?"} -->|Yes| own["Use the type of that GPU"]
    card -->|No| defaults["The GPU's default type"]
```

#### The default type

Without a key of yours, each GPU gets the largest Q (CUDA) type that lets all of the GPU's VFs run at the same time: the largest Q type whose count on that GPU is at least the GPU's VF count (`vfs.ADDRESS` or `vfs`, 4 without either). When no Q type reaches that count, the GPU gets the smallest Q type with a count of at least 1. The count is the one the GPU's type list gives it ([The vGPU type list](#the-vgpu-type-list)). One rule decides on every generation; `setup`, the plan, `activate`, `check` and `status` use the same function.

With NVIDIA's 580 list and the default count of 4, alone in its generation:

| GPU | Default type |
|---|---|
| Ampere, 10 GB | 525 (RTXA6000-2Q, 2 GiB) |
| Ampere, 20 GB | 527 (RTXA6000-4Q, 4 GiB) |
| Ada, 12 GB | 943 (RTX6000-Ada-3Q, 3 GiB) |
| Blackwell, 8 GB | 1519 (DC-3Q, 3 GiB; it holds 2, so the GPU gets 2 VFs) |
| Blackwell, 16 GB | 1521 (DC-4Q, 4 GiB) |

Each GPU gets the counts of its own memory, also next to a GPU of the same generation with other memory: with a 16 GB and an 8 GB Blackwell selected together, the 16 GB one gets 1521 with 4 VFs and the 8 GB one gets 1519 with 2.

The default type is known once the GPU's memory and type list are: `setup` reads them from a bound NVIDIA driver and the host driver's `vgpuConfig.xml`, and every boot reads them with `nvidia-smi`. Until then the GPU has no default type: `setup` says so, and `activate` gives its VFs no type and names `type.ADDRESS` as the way to set one.

Set the type with `setup --type`, which writes `type.ADDRESS`. The boot unit, `activate`, `check` and `vm attach` read it from the file.
`setup --type N` is refused on a selection that holds two generations. On such a host, `setup --type ADDRESS=N` gives each GPU its own type.

To see the types a GPU offers, run `nvidia-smi vgpu -s` before a type is set, or use the lists in [Ada](ada.md#choosing-a-vgpu-type), [Ampere](ampere.md#choosing-a-vgpu-type) and [Blackwell](blackwell.md#more-than-one-vf-per-card).
An unknown value in the file is refused with its line number. The message says that the type must be a vGPU type ID from 1 to 999999, as `nvidia/creatable_vgpu_types` lists it.

> [!IMPORTANT]
> Choose vGPU types that fit your GPU's physical VRAM.
> The type list comes from the professional card. NVIDIA's daemon leaves out the types larger than your GPU from the next boot on ([The vGPU type list](#the-vgpu-type-list)).
> A type you choose is refused when the GPU's memory holds fewer vGPUs of it than the VF count you set.
> All the vGPUs you run at once must fit in the VRAM together, beside what the host itself uses on the GPU (a host display or host CUDA).
> For example, a 16 GB GPU runs four `4Q` vGPUs or two `8Q` vGPUs together, but not three `8Q` vGPUs.

#### The vGPU type list

NVIDIA's daemon `nvidia-vgpud` offers the types of the professional card a GPU is presented as: a 48 GB board for Ampere and Ada, a 96 GB board for Blackwell. Without a filter, a 16 GB GPU offers types up to 96 GB, and a type larger than the GPU fails only when its VM starts.

`setup`, `install` and `activate` write a copy of NVIDIA's list that leaves those types out, and the daemon reads that copy ([The vGPU type table](technical-reference.md#the-vgpu-type-table)). The rule is the one `setup` uses for its type list: a type stays when its size fits the GPU's memory (`memory.total`, rounded up to whole GiB).

Each GPU gets its own list. NVIDIA's list has one section per presented board, so the copy holds one section for each memory size among the selected GPUs, and NVIDIA's daemon is shown each GPU with a PCI subsystem ID that names its memory: `0x1000` plus the memory in whole GiB, `0x100C` for a 12 GB GPU and `0x1010` for a 16 GB one. Only the daemon sees that value; `nvidia-smi`, CUDA and the host desktop see the real card. Two GPUs with the same memory share a section. A GPU with other memory, another model of the generation or a card with more memory fitted, gets its own section with its own types and counts.

NVIDIA's daemon refuses an entry whose bytes were changed and drops that type. So the copy changes the counts only when NVIDIA's driver build carries the change that lets the daemon accept them, the `type-table-accept` row ([The type table and the build](driver-patch.md#the-type-table-and-the-build)). The package builds it, and the build record lists it in `type_table_rows=`. The row also relaxes the binding of a published type to its card: the daemon then accepts any entry, not only NVIDIA's own. Then each type that stays gets the GPU's own count: the GPU's memory rounded up to whole GiB, divided by the larger of the type's size and its frame buffer plus reservation plus GSP heap (`<profileSize>`, and `<framebuffer>` + `<fbReservation>` + `<gspHeapSize>` in `vgpuConfig.xml`). The sum exceeds the size only for the 1 GiB types of Ada (1024 + 0 + 32 MiB). They get one instance fewer, so every VM's memory slot matches its allocation: an 8, 12, 16, 20 or 24 GB Ada offers 7, 11, 15, 19 or 23 of a 1 GiB type. This is a guard: with at most 4 VFs on an Ada GPU, the lower count never limits how many VMs run. A type whose count is 0 is left out, and every other field of the entry stays NVIDIA's. A 16 GB GPU then offers DC-3Q 5, DC-8Q 2, DC-12Q 1 and DC-16Q 1, and a 12 GB Ada GPU 2Q 6, 8Q 1 and 12Q 1. When the copy cannot be made this way (the installed build lacks the row, a GPU's memory cannot be read, NVIDIA's file has no section for the GPU), nothing is written in its place: `activate` stops before NVIDIA's daemons and names the cause and its fix, such as `sudo geforce-sriov rebuild`, and `status` and `check` report it ([The vGPU type table](technical-reference.md#the-vgpu-type-table)).

`check` and `status` fail when the subsystem a GPU is shown with has no section in the copy, because the daemon then offers that GPU no type. Both are written in one step, before the daemon starts, so this happens only when one of the two files was changed by hand; the next boot, or `sudo geforce-sriov activate`, writes them again.

NVIDIA's driver keeps the types it registered when its module loaded. A new list takes effect at the next boot, or at a reload of NVIDIA's module with no VFs and no VMs, not at a restart of the daemon. Until then the driver offers the list it registered. `status` says whether the driver registered the list at this boot, and how many types each GPU leaves out.

#### Per-card choices

Each GPU can have its own VF count and its own type. The key carries the address of the GPU's physical function, the same address as in `bdfs`.

```text
bdfs=0000:01:00.0,0000:02:00.0
vfs.0000:01:00.0=4
type.0000:01:00.0=1521
vfs.0000:02:00.0=2
```

- `vfs.ADDRESS` wins over `vfs`. A GPU with no count of its own uses `vfs` and then the default; a GPU without `type.ADDRESS` gets its default type.
- An address that is not in `bdfs` is refused with its line number.
- A count can lower a GPU's VFs, but it cannot raise them above what the GPU or the type holds.

#### Counts and the limits that lower them

Without a count you set, each GPU gets 4 VFs, or fewer: the instances of the GPU's default type that its memory holds, if that is less than 4 ([The default type](#the-default-type)).

- The instances of a type are its count in the GPU's type list ([The vGPU type list](#the-vgpu-type-list)): the GPU's memory divided by the type's size. The GPU's memory is `memory.total` of `nvidia-smi` rounded up to whole GiB, as `memory.total` leaves out the few MiB that NVIDIA's driver keeps for itself. A 16 GiB GPU therefore holds 2 VFs of an 8 GiB type, and a 12 GiB GPU holds 1.
- `setup` works this count out when it can read the GPU's memory and the type's size. It reads the memory from a bound NVIDIA driver, or from the type table that an earlier boot kept. It reads the type's size from the installed host driver's `vgpuConfig.xml`, or from the type table that an earlier boot kept. It shows the count in the plan and saves it as the GPU's VF count.
- On a fresh host where the memory is not known yet, the first boot makes 4 VFs. The next boot makes the count that fits, from the kept type table. The plan of `setup` says so.
- When `nvidia-smi` cannot read the GPU's memory on a host that is set up, for example with `Failed to initialize NVML: Driver/library version mismatch`, no type size is checked. `setup`, `check` and `status` then say so once, with the reason: `could not read the GPU's memory with nvidia-smi: REASON; type sizes were not checked`. Fix `nvidia-smi`; the next boot reads the memory again.

These limits apply as well. No limit raises a count. `status` names the limit that applies in one line.

- The generation. Ampere and Ada present at most 4 VFs: their GPU decodes function numbers 0 to 7 only, with no ARI decoding. A Blackwell GPU decodes ARI function numbers and presents up to 16. geforce-sriov derives that count at run time from the free functions of the bus, the bridge window and the type table.
- The GPU's own TotalVFs, where nothing raises it. The `geforce_sriov` module shows an Ampere or Ada GPU its count and raises the count that a Blackwell GPU reports (as low as 1 on some boards). The kernel reads a Blackwell count when the module loads, so a new Blackwell count needs a reboot ([The kernel module](technical-reference.md#the-kernel-module)). When the driver build carries fewer Blackwell VFs than the config asks for, `status` names `sudo geforce-sriov rebuild`.
- The window above the GPU: the VFs must fit the address space of the bridge. Before `activate` enables the VFs of a Blackwell GPU, it grows that window with one rescan of the GPU's bus ([PCI resources](technical-reference.md#pci-resources)).
- The instances of the type:
  - A count you set above the instances of the GPU's type is refused before anything changes. The message names the count that fits; a new count takes effect at the next reboot.
  - A type you choose with the default count lowers the count to what the type fits. Nothing is refused.
- On Ada, each VM's share of the GPU's memory follows its type's count, not the VF count ([VM video memory](ada.md#vm-video-memory)). The VF count does not change the driver build.

After a VM starts, `check` compares the video memory that NVIDIA's vGPU manager gave it (the `Framebuffer:` line of `journalctl -u nvidia-vgpu-mgr`) with the frame buffer of its type in `vgpuConfig.xml`. A VF whose VM got less gets a `WARNING` line that names the size it got and the fix: a type whose frame buffer is at most that size. `vm attach` prints the same line when it gives a VF its type.

#### The host display's video memory

When the host display is on for a card (the console with `display`, the desktop with `host_desktop`), `setup`, `vm attach` and `check` count the video memory the display needs on that card against the VMs' types. Each VM counts its type's frame buffer plus its reserved memory (`<framebuffer>` and `<fbReservation>` in `vgpuConfig.xml`), against the card's memory (`memory.total` of `nvidia-smi`). When the VMs would leave the display less than it needs, the command prints a warning with the numbers and the fixes: a smaller type, fewer VMs, or the host display off. It never refuses. `setup` counts every planned VF as one VM; `vm attach` and `check` count the VMs whose definitions name the card's VFs. `setup` can count only when NVIDIA's driver is on the host, because the card's memory and the type sizes come from it.

The warning says where the display's need comes from:

- A display server (an X server or a Wayland compositor) runs on the card: what it uses now, read with `nvidia-smi` (`memory.used` less the frame buffer of the card's running VMs), but never less than 512 MiB.
- The desktop is on, but no display server runs on the card or `nvidia-smi` cannot read it: 512 MiB. The floor also applies to a running display server, because it needs more memory while it starts than while it runs.
- The console alone (`host_desktop=off`): what the card holds now, read with `nvidia-smi`. Without `nvidia-smi` nothing is counted.

A display server that does not start on a full card is started again by the display manager, and NVIDIA's driver on the card can stay degraded until the machine is powered off and on. The package's display-manager drop-in therefore stops the restarts after 5 starts in 2 minutes ([Display and desktop](recovery.md#display-and-desktop)).

#### Mixed sizes

Mixed sizes, a different vGPU type on each VF of one GPU, are offered on every generation, through one path. They work because the driver build carries the change that lets NVIDIA's daemon accept the scaled counts ([The vGPU type list](#the-vgpu-type-list)). With NVIDIA's own counts the card's mixed-size placement list stays empty and every vGPU type write fails.

The key `vf_types.ADDRESS=T1,T2,...` and `setup --vf-types` set the types. `setup` asks for a type for each VF of a GPU with more than one VF.

Mixed sizes do not work on a GPU the host uses: the GPU that shows the host display (`display=boot-gpu`), or any GPU while host CUDA is on (`host_cuda=on`). In mixed-size mode NVIDIA's driver reserves each VM's GPU channels in a fixed range that the host's own programs, the desktop and CUDA, also use on that GPU, so no VM could start. `setup` refuses different types in `--vf-types` for such a GPU, and `activate`, `check` and `status` refuse them in a `vf_types.ADDRESS` key written by hand. Each names the GPU. Use one type for the GPU (`type.ADDRESS`), or turn host use off for it.

See [Choosing a vGPU type](vms.md#choosing-a-vgpu-type) for the steps to change a GPU's type.

On an Ada GPU that the host does not use, each VF has NVIDIA's fixed slot of video memory, sized so that the type's count of VMs fits the GPU's memory together. On an Ada GPU with host use (the host display or host CUDA), a VM takes free video memory when it starts ([VM video memory](ada.md#vm-video-memory)).

### Choosing the vGPU scheduler

The vGPU scheduler decides how a GPU shares its time between the VMs that use it.
It is unrelated to the "scheduler revision", the byte change that [Revisions](driver-patch.md#revisions) describe.
NVIDIA's default, best effort, lets a vGPU use time that the other vGPUs leave unused.
It also keeps the frame-rate limiter of each vGPU, which can hold OpenGL programs at 60 FPS on Q and A types and 45 FPS on B types ([Frame-rate cap](#frame-rate-cap)).

To remove that cap, keep best effort and turn the cap off for the GPU ([Frame-rate cap](#frame-rate-cap)):

```text
frame_rate_cap.0000:01:00.0=off
```

Equal share is the choice for fair sharing between busy VMs:

```text
scheduler=equal-share
```

With equal share, the GPU is shared equally between the running vGPUs.
A busy vGPU does **not** use time that another vGPU leaves unused, and the share of each vGPU grows only when other vGPUs stop.
Fixed share (`scheduler=fixed-share`) gives each vGPU the share its type sets: one quarter for a type that NVIDIA allows 4 times on the GPU, whatever the other VMs do.
NVIDIA documents that equal share and fixed share turn the frame-rate limiter off.
Keep best effort when one VM should be able to use the whole GPU.

Each GPU can have its own scheduler, because NVIDIA's setting is per GPU. `scheduler.ADDRESS` sets one GPU and wins over `scheduler=` for it; a GPU without its own key takes `scheduler=`. For example, the Ada GPU at `0000:01:00.0` keeps best effort and the Blackwell GPU at `0000:02:00.0` gets equal share:

```text
scheduler.0000:02:00.0=equal-share
```

`setup` asks the scheduler of each GPU in its per-GPU questions, and `setup --scheduler ADDRESS=POLICY` sets it from the command line (`ADDRESS=default` makes the GPU follow `scheduler=` again).
The frame-rate cap rule follows each GPU's own scheduler: `frame_rate_cap.ADDRESS=off` is refused only on a GPU with equal or fixed share, which have no cap already.
The host desktop and host CUDA run on a GPU only while that GPU uses best effort. Under equal share or fixed share, NVIDIA's scheduler serves only the VMs of the GPU, so equal share and fixed share are for GPUs that only VMs use.
Equal share and fixed share do not run on a GPU that shows the host display (console or desktop): the display server then gets no GPU time, and the display manager restarts it again and again.
`setup` refuses the combination and names the two ways out: best effort for that GPU, or the host display off (`display=off`).
`install` and `activate` refuse a config written by hand with the combination before they set any scheduler, and `check` fails with a line that names it.
With host CUDA on, `setup` and `check` warn for each GPU with equal share or fixed share, because host CUDA does not run on it. Host CUDA keeps working on the GPUs with best effort.
When every selected GPU uses equal share or fixed share, host CUDA has no GPU to run on: `setup` and the config file refuse `host_cuda=on` and name the two ways out, best effort for one of the GPUs, or host CUDA off (`host_cuda=off`).

The package sets the scheduler the way NVIDIA's vGPU user guide documents for Linux hypervisors: the `RmPVMRL` registry setting, given for each GPU whose scheduler is not best effort in `/etc/modprobe.d/geforce-sriov-registry.conf` ([Modprobe files](#modprobe-files)).
NVIDIA's driver reads it when its module loads, before any VM uses the GPU.
A change of the scheduler on a running host is also set at once with NVIDIA's `nvidia-smi vgpu set-scheduler-state` when no VF of the GPU has a vGPU type, because NVIDIA changes it only while no vGPU exists on the GPU. `setup` runs `activate` for that. `activate` compares the config with the policy `nvidia-smi vgpu -ss` reports now, so a change back to best effort is also set at once. It reads the policy back and says "now" only when NVIDIA took it. On a GPU with a typed VF, or when `nvidia-smi` refuses, for example while a desktop draws on the GPU, it says the change takes effect at the next boot and why. `setup` says which to expect in its plan.
`geforce-sriov status` shows each GPU's scheduler, the one of the next boot, and the policy NVIDIA reports now (`nvidia-smi vgpu -i ADDRESS -ss`), for example before the boot that applies a change:

```text
scheduler: reads Best Effort now; equal share (RmPVMRL=0x00000001) from the next boot
```

Equal share and fixed share use NVIDIA's own time slice, which NVIDIA's driver picks from the vGPU type's maximum number of vGPUs per GPU:

- Under best effort: 1 ms when the type allows 8 or more, otherwise 2 ms.
- Under equal share: 1 ms when it allows 9 or more, otherwise 2 ms.

For example, under best effort a 1 GiB type of a 12 GB Ada card (allowed 11 times) gets 1 ms, and DC-4Q of a 16 GB Blackwell card (allowed 4 times) gets 2 ms.
A GPU at `0000:01:00.0` with equal share gets this line in the registry file (`0x11` for fixed share):

```text
options nvidia NVreg_RegistryDwordsPerDevice="pci=0000:01:00.0;RmPVMRL=0x00000001"
```

NVIDIA's driver keeps the setting from boot to boot.
To go back to best effort, run `setup --scheduler best-effort` (and `--scheduler ADDRESS=default` for a GPU with its own key); the install step then removes the GPU's entry.

### Frame-rate cap

With `default` or no key, geforce-sriov does not write a cap. NVIDIA's scheduler decides: best effort uses a 60 FPS limiter for the default Q types. NVIDIA documents that equal share and fixed share turn the limiter off.

The default cap holds OpenGL programs. It does not hold every Vulkan program.
On a Blackwell card, in a Linux guest with an X server, the default cap holds the first OpenGL program of each X server and every program that starts while that one runs. Programs that start after it exits are not held. With the cap off, no program is held.
Editing `frlConfig` in `vgpuConfig.xml` does not change the limit.
To lift the limit of one GPU under best effort without changing its scheduler:

```text
frame_rate_cap.0000:01:00.0=off
```

Setup asks the cap only for a GPU with best effort, and refuses `off` with equal share or fixed share because they already have no cap.
`setup --frame-rate-cap ADDRESS=default|off` and the `setup` question "Frame-rate cap for VMs on this GPU?" set the cap for one GPU. `default` removes the key. `status` shows NVIDIA's default or `off` and notes when the Proxmox cap keeper reapplies it.

How it works:

- `activate` writes `frame_rate_limiter=0` to `nvidia/vgpu_params` after it sets the VF type, the parameter NVIDIA's vGPU user guide documents for turning the frame-rate limiter off. This applies to VFs used by libvirt and plain QEMU. The attribute can only be written while no VM holds the VF. A type reset clears it, and `sudo geforce-sriov retype VF` writes it again after setting the type.
- On Proxmox, `off` makes the GPU a keeper card. `activate` types every usable VF and writes the cap, and `vm attach` does the same for the VF it adds. Proxmox clears the type and cap at VM stop. The keeper restores both so that Proxmox finds the type in place at the next start and does not overwrite it. The VFs hold their type's video memory even while their VMs are stopped. Activation starts the keeper watch only while there is a keeper card and stops it otherwise. When a GPU stops being a keeper card, `activate` resets the type of each VF that no running VM holds to 0, as NVIDIA's default leaves a free VF without a type. A VF a running VM holds keeps its type until the VM stops; run `activate` again then. See [Frame-rate cap on Proxmox VE](vms.md#frame-rate-cap-on-proxmox-ve).
- If you change `frame_rate_cap.ADDRESS` later, run `activate` again to apply the new value to the affected VFs.
- When the GPUs are already active, a cap change needs no display manager stop. `activate` writes only the VF settings, so it does not ask for `--stop-display-manager`, and `setup --frame-rate-cap` does not ask about the display manager either.
- If you remove the cap (`--frame-rate-cap ADDRESS=default`, or the key deleted), `activate` sets the type of every VF that still reads `frame_rate_limiter` to 0 and back, which clears it. This touches only VFs that no running VM holds.
- A VF that a running VM holds is named and keeps its value, and `activate` exits 3. Stop the VM, then run `sudo geforce-sriov activate` again.
- If the write fails, `activate` warns.


## Commands

| Command | Root | Purpose |
|---|---|---|
| [`geforce-sriov setup`](#setup) | yes | Run the guided install and change settings. Start here |
| [`geforce-sriov status`](#status) | no | Show each GPU, its VFs, the host checks and the next step |
| [`geforce-sriov check`](#check) | no | Check readiness before VM start |
| [`geforce-sriov vm list\|check\|attach\|detach\|guest-tools`](#vm) | `attach`, `detach` and `guest-tools`, not with `--print` | List the VMs and free VFs, check a VM, give a VM a vGPU or take it away |
| [`geforce-sriov report`](#report) | optional | Print one block with your host, GPUs, settings and logs, without private details, for a compatibility report. Without root the kernel log and some checks are missing |
| [`geforce-sriov rebuild`](#rebuild) | yes | Build NVIDIA's modules again for a kernel |
| [`geforce-sriov uninstall`](#uninstall) | yes | Remove geforce-sriov, restore NVIDIA's stock driver |
| [`geforce-sriov activate`](#activate) | yes, not with `--dry-run` | Create and configure VFs, or clear the activation lock; the boot runs it (hidden) |
| [`geforce-sriov install`](#install) | yes, not with `--dry-run` or `--destdir` | The install step that `setup` runs (hidden) |
| [`geforce-sriov install --dry-run`](#install---dry-run) | no | Check the host for an install and change nothing |
| [`geforce-sriov retype [VF]`](#retype) | yes | Repair one VF, or with no address, run the Proxmox frame-rate cap keeper (hidden) |
| [`geforce-sriov livepatch`](#livepatch) | yes | Load the livepatch; the boot units run it (hidden) |
| `geforce-sriov --version`, `version` | no | Print the version number |
| [`geforce-sriov --help`](#help) | no | Print the help |
| [`geforce-sriov-patch`](#driver-patcher) | no | Inspect, apply or revert driver patches |

Exit codes:

- 0: ok
- 1: failed
- 2: wrong usage
- 3: refused (nothing changed)
- 4: busy (another `geforce-sriov` command is running; wait for it to finish, then run the command again)
- 5: an earlier activation did not finish (activation lock set, cold power cycle needed)

`install` exits 1, not 3, when it fails or refuses after it has written anything.

A command that needs root refuses without it, exits 3 and reads nothing first. It prints the command to run:

```text
geforce-sriov: setup needs root. Run: sudo geforce-sriov setup
```

### Help

- `geforce-sriov --help` (also `-h` and `help`) prints a short map of the commands, starting with `Start here: sudo geforce-sriov setup`, and the exit codes.
- `geforce-sriov COMMAND --help` (or `geforce-sriov help COMMAND`) prints the page of one command.
- `geforce-sriov --help-all` prints every page, with the advanced options of each command.

The map leaves out the hidden commands: `activate`, `install`, `retype` and `livepatch`. They work and have a page, but `setup`, the boot units or packaging run them.

### status

`geforce-sriov status` shows each selected GPU's state and next step. It then shows the NVIDIA GPUs that are not selected, when the host has any, and the host checks.
It exits 0 once every selected GPU has every VF ready and no host check fails, and 1 otherwise.
For each GPU, `status` shows the VF count the config asks for, the count the GPU can hold of its type when that is lower, and the reason in one line. A count you set above what fits is named, with `Next: sudo geforce-sriov setup`.
An untyped VF that no VM names is listed as `VF ADDRESS is not in use: no vGPU type until a VM is attached (NVIDIA's default)` and counts as ready. A stopped Proxmox VM with `mdev=` can also have a VF with no type. The summary line of each GPU counts ready and used VFs, for example `VFs: 4 of 4 ready, 1 in use (vGPU type 943)`.
`status` does not run `nvidia-smi`.

Options:

- `--device ADDRESS`, repeatable.
- `--sysfs-root DIR`: read a copy of a sysfs tree, for fixtures and tests.
- `--config FILE`: read another config file, for fixtures and tests.

Each Ada or Ampere GPU's line says whether the installed `nvidia.ko` is the driver step's build.
It compares the build-id of the installed `nvidia.ko` with the driver step's record in `/var/lib/geforce-sriov/driver-build`.
When the installed `nvidia.ko` is the driver step's build but the loaded `nvidia` module is not, `status` warns with the build-id of each and tells you to reboot the machine to load the installed one.
In that case:

- The first next step is to reboot the machine.
- A GPU with SR-IOV presented but no VFs gets no next step of its own.
- `status` exits 1.

While `/run/geforce-sriov/activating` exists, `status` reports that activate is running or did not finish, names that file and exits 1.
Unless the loaded module is not the installed build, it also tells you to stop every VM that uses a vGPU, then run: `sudo geforce-sriov activate`.

With the activation lock set, `status` reports a failure and ends with `Next: power the machine off and on (not a reboot), then run: sudo geforce-sriov activate --clear-lock && sudo geforce-sriov activate` ([The activation lock](recovery.md#the-activation-lock)).

#### Other host checks

After the per-GPU report, `status` lists the other host checks: one line for each information, warning or failure result of the checks that apply after install. Results that are OK are not shown.
A failure makes `status` exit 1.
Information and warning lines only print.
The checks cover:

- the module and livepatch state, and the livepatch module for the running kernel;
- kernels that have NVIDIA's module but no livepatch module;
- IOMMU groups and `pci=noari`;
- the activation lock;
- `nvidia` loaded at boot by `modules-load.d` or the initramfs;
- the identity hook against the loaded driver version;
- drop-ins of `nvidia-vgpud` or `nvidia-vgpu-mgr` that set `LD_PRELOAD`;
- the boot units, the vGPU plugin link and missing device nodes;
- the host console, host CUDA and host desktop requests against the installed build;
- display clients and the display manager;
- config file permissions;
- for each GPU:
  - laptop consent and power state;
  - ARI forwarding;
  - BAR0 and the VF BARs;
  - IOMMU peers and VFs that share the PF's group;
  - MSI-X;
  - whether the resources fit;
  - a driver other than `nvidia` bound to the GPU;
  - mixed generations and the identity mapping.

`status` also prints a plain `driver:` line with the loaded host driver version. That line is not a warning check and does not change the exit status.
See [`status` and `install --dry-run`](technical-reference.md#status-and-install---dry-run).

#### Other status lines

`status` also prints these lines:

- The driver and build lines: the loaded driver version, whether the installed `nvidia.ko` is the build `geforce-sriov` installed, and the features it carries.
- The selection line: a selected address now holds another GPU than the one the install recorded.
  `status` exits 1 and tells you to run the command it names, then reboot the machine.
  When no identity is recorded yet, it says so once, with the command that records them.
- A VM video memory line is printed inside the block of each selected Ada GPU when VFs are enabled. It says whether a VM takes its video memory from NVIDIA's fixed slot or from free memory, read from each VF's `nvidia/placement_id` file: NVIDIA's driver writes the slot there, or `Not Applicable`. When the running driver does not match the GPU's host use (fixed slots on a GPU the host uses, or free memory on one it no longer uses), the line names `sudo geforce-sriov rebuild`, then a reboot ([VM video memory](ada.md#vm-video-memory)).
- A scheduler line is printed inside the block of each selected GPU when a scheduler key is set, or when an earlier activation left equal share set after the key was removed. It says what the config asks for and whether `activate` applied it since boot ([Choosing the vGPU scheduler](#choosing-the-vgpu-scheduler)).
- A section for the NVIDIA GPUs that are not selected is printed after the selected GPUs. It appears only when the host has an NVIDIA GPU outside `bdfs`. The GPU is of the VGA or 3D class, or of the bridge class that NVIDIA's driver also binds. Each GPU has one line with its address, ID, driver, `driver_override`, and a boot display marker when it is the boot display GPU. A second line says what that means: bound by NVIDIA's driver and not set up for VMs (`sudo geforce-sriov setup` uses it), kept by another driver, no driver bound, or released by geforce-sriov because NVIDIA's driver cannot start it. A released GPU shows `driver_override=geforce-sriov-released`, and the following lines give the commands that undo it. This section changes no exit status, and `check` does not list these GPUs. See [NVIDIA GPUs that are not selected](host.md#nvidia-gpus-that-are-not-selected).
- The host desktop lines: on or off, and why, and whether the driver build accepts the installed libraries ([Host desktop](host.md#host-desktop)). With `host_desktop=on` and a selected boot display GPU, missing libraries are a failure. Missing libraries are not an error when the desktop feature is off, including when the boot display GPU is not selected.
  The host CUDA libraries line reports the same for host CUDA ([Host CUDA](host.md#host-cuda)).
- The vGPU type table line: whether the table NVIDIA's daemon reads is in use (NVIDIA's driver registered it at this boot) or generated and waiting for the next boot. Without a record of this boot it says whether the table was written before or after the boot started. One line per selected GPU follows with how many types it leaves out and the memory that decided it ([The vGPU type list](#the-vgpu-type-list)).
- A kernel hook line: the build that runs when a kernel is installed failed. The line names the kernel and the command to run, `sudo geforce-sriov rebuild --kernel RELEASE` ([`rebuild`](#rebuild)).

### report

`geforce-sriov report [--out FILE]` collects what a [compatibility report](compatibility.md) asks for and prints it as one block to paste.
It changes nothing on the host.

- Run it with `sudo`. Without root it still runs, but the kernel log and some checks are missing.
- `--out FILE` writes the block to `FILE` instead of printing it.
- The block holds the host, the GPUs, the driver, your changed settings, the `status` output, the host checks of `install --dry-run` and the relevant kernel log lines.
- The command removes IP and MAC addresses, serial numbers, GPU UUIDs, host and user names and license details first. The top of the block says what was removed.

See [Compatibility reports](compatibility.md#make-the-report) for the contents and how to post it.

### setup

`geforce-sriov setup` is the single command for both the first install and later changes. It inspects the host before it asks for any input. It detects your GPUs, existing settings and the inputs it needs, then shows a plan for you to confirm.
It runs the next steps and says whether a reboot is needed. It creates no VM.
[Getting started](getting-started.md) describes the usual path through it. This section is the reference for its options and behavior.

```mermaid
flowchart TD
    start["setup"] --> installed{"Is geforce-sriov installed?"}
    installed -->|No| dry["Checking this host (install --dry-run)"]
    installed -->|Yes| check["Checking the VFs (check)"]
    check --> ready{"Is every VF ready and nothing to change?"}
    ready -->|Yes| done["Stop"]
    ready -->|No| dry
    dry --> failed{"Did a check fail?"}
    failed -->|Yes| halt["Stop, nothing changed"]
    failed -->|No| install["Installing (install)"]
    install --> loaded{"Is the loaded nvidia module the installed build?"}
    loaded -->|No| reboot["Reboot the machine; the boot starts the VFs"]
    loaded -->|Yes| activate["Starting the VFs (activate), then Checking the VFs"]
```

The plan lists the VFs per GPU, the vGPU type of every VF and the other settings. You can proceed, customize the plan or cancel and change nothing. Proceeding is the default, so on the common path you press Enter once.
Each step then runs under its own header: `== Checking this host`, `== Installing`, `== Starting the VFs` and `== Checking the VFs`. The NVIDIA module build in the install step takes a few minutes. See [What to download](getting-started.md#what-to-download) for the inputs.

At the end, `setup` prints:

- the guest drivers, one list for every GPU (`Guest drivers (every GPU):`). When the guest tools disc carries no NVIDIA driver, it prints the recommended versions instead, followed by `These are the versions this release supports. Any guest driver from the same vGPU software release as the host driver works.`;
- how to create a VM and give it a VF with `vm attach`;
- `Later, after your first VM runs, please share a compatibility report: sudo geforce-sriov report`. It asks nothing;
- one last line: `Next: stop a VM, then run: sudo geforce-sriov vm attach VM`, or `Next: reboot, then run: sudo geforce-sriov vm attach VM` when a reboot is needed. With 2 or more GPUs it adds `--device ADDRESS`.

Options (`geforce-sriov setup --help` prints them, and `--help-all` adds the advanced ones):

- `--device ADDRESS`, repeatable.
- `--vfs N`, or `--vfs ADDRESS=N` for one GPU (repeatable): VMs that can share each GPU (default 4; the default vGPU type follows the VF count). They write the `vfs` and `vfs.ADDRESS` keys.
- `--type N`, or `--type ADDRESS=N` for one GPU (repeatable): the vGPU type. It writes the `type.ADDRESS` keys. `--type N` is refused when the selection holds two generations: give each GPU its own type with `--type ADDRESS=N`. `--type ADDRESS=default` removes the key, and the GPU gets its default type again ([The default type](#the-default-type)).
- `--vf-types ADDRESS=ID,ID,...` asks for a type for each VF of one GPU (mixed sizes, [Mixed sizes](#mixed-sizes)).
- `--frame-rate-cap ADDRESS=default|off` (repeatable): the frame-rate cap of one GPU's VMs (`frame_rate_cap.ADDRESS` key, [Frame-rate cap](#frame-rate-cap)).
- `--scheduler [ADDRESS=]best-effort|equal-share|fixed-share`: how VMs share a GPU, for every GPU or one (`scheduler` and `scheduler.ADDRESS` keys, [Choosing the vGPU scheduler](#choosing-the-vgpu-scheduler)).
- `--display=boot-gpu|off`: the host console. `off` shows it on none and is the default, as on NVIDIA's vGPU host. `boot-gpu` shows it on the boot GPU only. NVIDIA does not officially support a host display on a vGPU card.
- `--host-cuda=on|off`: lets CUDA programs run on the host too. Off by default. NVIDIA does not officially support host CUDA on a vGPU card.
- `--guest-tools=on|off`: put the guest tools ISO on the host, or not (`guest_tools` key).
- `--vgpu-bundle PATH`: NVIDIA's vGPU software for Linux KVM, the zip `NVIDIA-GRID-Linux-KVM-<host>-<Linux guest>-<Windows guest>.zip` or the folder you unpacked it into. It is the one NVIDIA driver input of `setup`: `setup` takes the vGPU host driver, the Linux driver package and both guest drivers from it ([What to download](getting-started.md#what-to-download)).
- `--accept-nvidia-license`: accept the license of NVIDIA's vGPU host driver package without asking.
- `--disable-d3cold`: on laptop GPUs, keep the GPU powered so it does not lose its VFs.
- `--stop-display-manager`: stop the display manager while NVIDIA's installer runs, then start it again.
- `--no-prompt`: ask nothing and apply the plan. Take the defaults and the options given.

Advanced options:

- `--download=on|off`: fetch NVIDIA's public kernel module source. Without a terminal, it is fetched only with `--download=on`.
- `--host-desktop=on|off`: NVIDIA's graphics libraries for the host desktop. Off by default. NVIDIA does not officially support a host desktop on a vGPU card. `on` needs `--display=boot-gpu`, and is refused otherwise with `--host-desktop=on needs --display=boot-gpu: the desktop draws on the host console of the boot GPU. Add --display=boot-gpu, or give --host-desktop=off`.
- `--ari=on|off` and `--msix=on|off`: ARI and MSI-X for Ampere and Ada cards, which hide both on their VFs. A Blackwell card shows both itself, so they do not change it. Leave them on unless a host check says otherwise.
- `--nvkms-source PATH`: NVIDIA's public kernel module source, a folder or tarball, for the host console. `setup` downloads it.
- `--skip-driver`: leave NVIDIA's files alone, because you build and install NVIDIA's driver yourself.

`setup` passes options to the steps that take them.
`setup` does not stage files for a package: with `DESTDIR` set it refuses, changes nothing and names `make install DESTDIR=DIR`.

#### What setup finds and fetches

- **NVIDIA's vGPU software download.** `setup` looks in the current folder, your home folder and its `Downloads` (also root's and the sudo user's home folder and `Downloads`), `/root` and `/tmp`, up to three folders deep, for `NVIDIA-GRID-Linux-KVM-<host>-<Linux guest>-<Windows guest>.zip` or the folder of that name, and takes the newest host version. Nothing is unpacked or hashed before you confirm the plan. The plan prints it as `NVIDIA files     NVIDIA vGPU software for Linux KVM: PATH (host ..., Linux guest ..., Windows guest ...)`, and the Driver row as `NVIDIA's vGPU host driver <version>, from NVIDIA's vGPU software download`. A download for another distribution (Ubuntu KVM, RHEL KVM) carries the host driver as a `.deb` or `.rpm` package and is shown as `Skipped`.
- **Unpacking.** After you confirm, `setup` reads the zip's list of files and unpacks the three files it needs into a folder under `/var/tmp`, which it removes when it ends. It uses `python3`, which every Proxmox VE host has, or else `unzip`. A later run reads the zip again. An unpacked folder needs neither program. Each file must be of the version that the zip's name states. A file of a version that `setup` knows must have the SHA-256 sum recorded for it. Another 580.x build is checked against the zip's CRC-32 only.
- **No download found.** NVIDIA lets only licensed users download this file, so `setup` never downloads it. On a terminal, `setup` says where it looked and asks once for the path to the zip or its folder; `q` stops. Without a terminal it stops, changes nothing and names `--vgpu-bundle PATH`.
- **NVIDIA's public kernel module source.** The host console needs the `open-gpu-kernel-modules` tag tarball 580.159.03 from GitHub, which is public.
  - Before it downloads, `setup` names the file, for example `Setup can download NVIDIA's open kernel module source 580.159.03 from NVIDIA's public archive.`, then asks `Download now? [Y/n]`.
  - It fetches it with `curl` or `wget` over HTTPS, checks it against its recorded SHA-256 sum and does not use a file that does not match. The plan shows such a file as `Skipped`.
  - Without a terminal it downloads only with `--download=on`. `--download=off` makes it ask for your own copy (`--nvkms-source PATH`) instead.
- **NVIDIA's license.** This is a separate step, after the plan is confirmed and before NVIDIA's installer runs. `setup` names where the license is. Only the word `yes`, or `--accept-nvidia-license` on the command line, accepts it. Any other answer stops `setup` before it installs anything.

#### Customize

Select 2 on the plan screen to change any setting. Each prompt shows the current value in brackets. Press Enter to keep it.

| Page | What you can change |
|---|---|
| GPUs | Which GPUs serve VMs, when the host has more than one |
| Per GPU | The VF count, the vGPU type and the frame-rate cap of each GPU. The page names the most the GPU can present and what limits it. With 2 or more selected GPUs of one model, `setup` first asks "Use the same settings for every GPU?" |
| Host features | The host console, the host desktop and host CUDA |
| Guest tools | Whether `setup` puts the guest tools ISO on the host and inserts it with `vm attach`. On by default ([Guest tools](vms.md#guest-tools)) |
| Advanced | Low-level PCIe switches (ARI, MSI-X) and a custom NVIDIA kernel source |
| Downloads | Whether `setup` fetches NVIDIA's public kernel module source, when it is missing |

After the last page, `setup` shows the plan again and asks the same question. It ends with a command that repeats the run without questions, for example:

```sh
sudo geforce-sriov setup --no-prompt --device 0000:01:00.0 --vfs 0000:01:00.0=3 ...
```

The command lists only what differs from the defaults of your host, plus what a run without questions needs, such as `--vgpu-bundle PATH`, `--accept-nvidia-license` and `--stop-display-manager` when you agreed to it. It names NVIDIA's download with `--vgpu-bundle PATH`, never the files `setup` unpacks from it. A public kernel module source that `/var/lib/geforce-sriov/inputs/` keeps is named by its kept copy, so the command stays valid when the original moves.

#### First install

Before a first install, `setup` shows one plan and asks you to confirm it. It finds NVIDIA's vGPU software download itself, or asks for its path, and asks for the license as a step of its own. Anything the options did not supply is asked when its input is a terminal. See [Without a terminal](#without-a-terminal) for the run without questions.

- With exactly one eligible GPU, it selects that GPU itself.
- A GPU that is the boot display can be selected like any other.
  With the host display off, the default, the plan shows a "Host screen" warning for it before you confirm: what its monitor shows, how to reach the host, and the command that turns the display on ([With the host display off](host.md#with-the-host-display-off)). With the host display on, `activate` refuses the GPU unless the installed build has NVIDIA's display modules, and then hands its console to them ([What activation does](technical-reference.md#what-activation-does)).
- When a selected GPU is the boot display, `setup` asks "Show the host console on this GPU's monitor?". The default answer is no on a new install, and the current setting on an installed host. A yes also asks "Draw the host desktop with the GPU?". A no turns the host desktop off too. The plan shows a note that NVIDIA does not officially support a host display on a vGPU card, and that the display uses video memory.
- If a display manager is running before NVIDIA's installer, `setup` asks "Stop the display manager for NVIDIA's installer?" because the installer does not run beside a graphical session (X11 or Wayland). `--stop-display-manager` gives that consent. On a no, or with `--no-prompt` and no flag, `setup` exits 3 and changes nothing. It says the step needs the unit stopped and prints the complete `sudo geforce-sriov setup --no-prompt ... --stop-display-manager ...` command with your answers so far (driver file, license, GPUs and flags), or you can stop the unit yourself and run `setup` again.
  Before the program is installed, the command starts with the path of the file you ran (for example `sudo ./geforce-sriov setup --no-prompt ...`), not with `geforce-sriov`.
- If a display manager holds a selected GPU, `setup` asks a second question before it brings the GPUs up in this boot. `--no-prompt` does not give that consent.
  Without a yes, the display manager keeps running and the GPUs are not brought up in this boot. `setup` finishes the install, says it is complete, tells you to reboot the machine, also says how to bring the GPUs up now, and exits 0.
  If it cannot tell which programs use the selected GPUs, it finishes the install, asks you to fix the cause it names and exits 1, because boot activation refuses for the same cause.
- If any selected GPU is a laptop GPU, `setup` asks for D3cold consent ([Other things setup does](#other-things-setup-does)).

#### Installed host

<a id="running-setup-again"></a>

On an installed host, `setup` shows your current settings and the table of your GPUs, and asks whether to keep them or change them:

1. Keep these settings and check that every VF is ready (the default).
2. Change settings: the same Customize pages with your current values.
3. Change the VFs and vGPU types of one GPU ([One card's view and page](#one-cards-view-and-page)).
4. Cancel, change nothing.

Before it asks you to confirm a change, it lists what the change costs:

| Change | Cost |
|---|---|
| A different VF count, GPU selection, or ARI or MSI-X switch | A reboot |
| Host CUDA on or off | NVIDIA's modules are built again, then a reboot |
| Host console on or off | NVIDIA's modules are built again, on every generation. With the boot display GPU selected, then power the machine off and on (not a reboot); otherwise a reboot |
| A different vGPU type or frame-rate cap | Applied at the next activation with no reboot. Stop the VMs of the GPU first |
| A different scheduler | Set at once on a GPU where no VF has a vGPU type, else at the next boot |

Some changes of host use also change what NVIDIA's driver build carries:

- On an Ada GPU, turning host use on or off (the host display on it as the boot GPU, or host CUDA): the change that lets a VM take free memory ([VM video memory](ada.md#vm-video-memory)).
- On an Ada or Ampere boot display GPU, turning the host display on or off: the display change ([The display change](driver-patch.md#the-display-change)).

The plan says so for each such GPU.

- A `--device` selection limits what the run changes. A GPU that is already selected stays selected, with its settings and its place in the config. A GPU that joins the selection comes last. A GPU that joins or leaves the selection needs a reboot.
- With nothing to change, it runs only `check`.
- If a laptop GPU is selected and the config lacks D3cold consent, `setup` asks for it before `check`.
  Accepting or passing `--disable-d3cold` records it, and `setup` goes on. Declining stops `setup` with exit 3.
- If the install completes while the loaded `nvidia` module is not the installed build, `setup` brings the GPUs up only when their VFs of this boot are already up and `activate` would load no module, as after `uninstall` and `setup` without a reboot. It then runs `activate`, which applies the settings, and says that the next boot loads the installed build. Otherwise, for example when the host display or host CUDA is newly turned on, it does not bring the GPUs up. It says so and tells you to reboot the machine.
- If `check` refuses, `setup` stops with its exit code and changes nothing.
- With another version of geforce-sriov installed, `setup` refuses and names that version's own `uninstall` command. Run it, reboot the machine, then run `setup` of the new version.

Repeating `setup` is safe. Run from the installed copy, it applies a change of the selection, the host console, the VF count of one GPU, a vGPU type, the frame-rate cap or the scheduler. A change of the installation, such as host CUDA, the host desktop, ARI, MSI-X or `--vfs N` for every GPU, needs `sudo ./geforce-sriov setup` in the source folder.

#### One card's view and page

`geforce-sriov status` prints one table of the selected GPUs above the GPU blocks. Each row shows the GPU model, the VF count set, the number made, the maximum and the vGPU type. The scheduler, VMs and problems are listed below the row. Type 0 is normal on an unused VF or a VF of a stopped Proxmox VM with `mdev=`. A Proxmox VM is running when its process in `/var/run/qemu-server` is alive. When the VM files cannot be read, the table marks the VMs as unknown.

When `setup` runs again on a host that is set up, it shows this table, and the menu offers a page to change the VFs and vGPU types of one GPU. The page shows the GPU, its VMs and its problems, then asks for the VF count and the vGPU type. `setup` then shows what the change costs and which VMs use the GPU. A VF count change only writes the settings, so it is offered while a VM runs. A change that `activate` applies at once (the vGPU type and the scheduler) is refused while a VM runs on the GPU, or while it is unknown which VMs use it. The refusal names the VMs and changes nothing. A VM on another GPU does not block the change.

#### Without a terminal

Without a terminal, `setup` asks nothing. It prints the plan and, on a host that is set up, the changes. Then it exits 3 and changes nothing, with `Nothing changed. Run setup on a terminal, or add --no-prompt to apply.`
With `--no-prompt`, `setup` asks nothing and runs the plan when every input is on hand.
In both cases, when an input is not on hand, it exits 3 and names the flags that would let it run, such as `--vgpu-bundle PATH` and `--accept-nvidia-license`.
With exactly one supported GPU it prints `Using the only supported GPU, ADDRESS.`
With more than one eligible GPU, pass one `--device ADDRESS` per GPU, at most 32.

#### Other things setup does

- When a selected GPU is the boot display and you turn the host console on, the console needs NVIDIA's display modules.
  - `setup` takes the Linux driver package from NVIDIA's vGPU software download and finds or downloads the public kernel module source.
  - By default (`--display=off`) no GPU gets the console. `--display=boot-gpu` gives it to the boot display GPU only.
- If any selected GPU is a laptop GPU, `setup` shows a notice about D3cold, the state in which a laptop cuts power to an idle GPU. It asks `Keep the laptop GPU ADDRESS powered while VMs use it? [y/N]`, and the default is no ([Consent](laptops.md#consent)). Answering yes passes `--disable-d3cold` to the check and install steps. `setup` exits 3 before installing anything if you decline, or if it cannot ask and `--disable-d3cold` was not given.
- `setup` runs the checks of `install --dry-run` first. A failure stops it, and it says to fix what the checks name and run `setup` again. Nothing has changed at that point.
- If a prerequisite is missing, `setup` stops. Install the listed packages and run it again.
- A config file that the parser refuses stops `setup` with `setup: PATH: line N: ...` and `Nothing changed. Fix the config file, then run: sudo geforce-sriov setup`. A key the parser does not know is refused with `line N: unknown key 'KEY'`.

#### After setup

If NVIDIA's driver already owns a GPU, activation waits until the next boot, and `setup` ends with `Next: reboot, then run: sudo geforce-sriov vm attach VM`.
At boot, `geforce-sriov-livepatch.service` loads the `geforce_sriov` kernel module. Then `geforce-sriov-activate.service` loads NVIDIA's driver and enables the VFs before NVIDIA's vGPU daemons start, and `geforce-sriov-activate-finish.service` configures the VFs after them.
The installed command works from any folder without `./`. Run `sudo geforce-sriov check` to see that every VF is ready.

`check` reports one line per VF with its driver, its type, the expected type, `power/control` and `runtime_status`. Type 0 is normal for a VF that no VM names or for a stopped Proxmox VM with `mdev=`. If the VM files cannot be read, for example before pmxcfs starts or without sufficient permissions, `check` does not judge an untyped VF a fault.
When a VF is not ready, do not start a VM yet. See [If something goes wrong](recovery.md#if-something-goes-wrong).

### install

`geforce-sriov install` is the install step that `setup` runs. It is hidden from `--help`. To change settings, run `sudo geforce-sriov setup`.
The step installs files, writes the GPU selection and the VF count, patches and installs NVIDIA's module and plugin, and enables the boot units.
After the driver step succeeds, it writes the vGPU drop-in and config.

```sh
# the usual way, from the source folder
sudo ./geforce-sriov setup
# stage the files for a package (no root needed)
make install DESTDIR=DIR
```

Loading `nvidia` binds every NVIDIA GPU on the host that no other driver holds.
A host with GPUs of more than one generation ([Combining generations](devices.md#combining-generations)) must therefore select every GPU it will use, with one `--device` each.
The driver binds a GPU you leave out, but `activate` does not activate it, and the rebuilt `nvidia.ko` applies to it as well.
See [NVIDIA GPUs that are not selected](host.md#nvidia-gpus-that-are-not-selected) for keeping a GPU away from NVIDIA's driver.

#### Install options

`install` takes the options of `setup` except `--no-prompt` and `--download`, and these of its own:

- `--dry-run`: check the host and change nothing ([install --dry-run](#install---dry-run)).
- `--prefix PATH`: where the program goes.
- `--destdir DIR`, or `DESTDIR`: only stage files below `DIR`, to build a package. `make install DESTDIR=DIR` uses it. Staging needs no root and notes that you run `geforce-sriov install --dry-run` on the target host.
- `--source DIR`: install from this built tree instead of the binary's own folder.
- `--guest-tools-iso FILE`: place this guest tools ISO instead of the package's. It is checked against the same SHA-256 sum. `--guest-tools=off` puts no ISO on the host, and the two options together are a usage error ([Guest tools](vms.md#guest-tools)).

What the shared options do in the install step:

- `--vgpu-bundle PATH`: NVIDIA's vGPU software download. The step unpacks the vGPU host driver package and the Linux driver package from it into a folder under `/var/tmp` that it removes when it ends.
  - The host driver package is extracted and its `kernel/` tree is used. The step copies NVIDIA's systemd units `nvidia-vgpud.service` and `nvidia-vgpu-mgr.service`, and its `sriov-manage` script for enabling a GPU's VFs, from the package when the host lacks them. It reuses an earlier extraction of the same package, but refuses a folder that holds another package's extraction.
  - Before writing, the step refuses a non-vGPU driver or distribution-owned driver and names its removal command.
  - It cannot be combined with `--skip-driver` (usage error, exit 2).
- `--accept-nvidia-license`: accepts NVIDIA's license, and the step then runs NVIDIA's installer with the host driver package from the download. Before it runs the installer, the step checks the patch sites in the extracted package. A build that fails the check is refused with the reason, NVIDIA's installer is not run and the host driver stays as it was.
  - It runs `sh PATH --silent --dkms --skip-module-load --kernel-module-type=proprietary --no-x-check` when the package's programs and libraries are not already installed, or when the installed module is NVIDIA's open module.
  - The license is `LICENSE` in the extraction.
  - Without this flag, the step extracts the package and refuses before other writes in those cases. It gives the manual installer command, `sh PATH --dkms --skip-module-load --kernel-module-type=proprietary`.
- `--skip-driver`: leaves NVIDIA's `nvidia.ko`, the `libnvidia-vgpu.so` link and the `NVreg_EnableGpuFirmware` modprobe option untouched. Use only after completing [the manual driver path](driver-patch.md#the-manual-path). See [The driver step](#the-driver-step).
- `--display=boot-gpu|off`: builds NVIDIA's display modules (`nvidia-modeset`, `nvidia-drm`) or leaves them out.
  - `off`, the default, builds none.
  - `boot-gpu` builds them for the boot display GPU when it is selected ([Boot display GPU](host.md#boot-display-gpu)). Other selected GPUs serve VMs only.
  - The Linux driver package comes from the download (`--vgpu-bundle PATH`).
  - `--nvkms-source PATH` names NVIDIA's public kernel module source.
  - The host console build is the build of `nvidia.ko` that includes the display modules ([What to download](getting-started.md#what-to-download)). It is in effect only when a selected GPU is the boot display and `display` is `boot-gpu`.
- `--host-cuda=on|off`: builds `nvidia-uvm` and installs NVIDIA's CUDA library and its NVENC and NVDEC libraries, so CUDA and video programs can run on the host, or leaves them out. Off unless you ask. Needs the Linux driver package from the download. See [Host CUDA](host.md#host-cuda).
- `--host-desktop=on|off`: installs NVIDIA's graphics libraries, so the host desktop is drawn by the GPU, or leaves them out. Off by default. `on` needs `--display=boot-gpu` and is refused without it. The libraries are installed when a selected GPU is the boot display, and need the Linux driver package. See [Host desktop](host.md#host-desktop) and [X11 and Wayland](host.md#x11-and-wayland).
- `--disable-d3cold`: records D3cold consent as `d3cold=off` in the config, so `activate` keeps the selected laptop GPUs powered ([Consent](laptops.md#consent)).
  - Requires at least one selected laptop GPU (exit 2 otherwise).
  - When staging with `--destdir`, the step records consent without this check.
  - `install --device` keeps every other key of the config, `d3cold=off` included.
- `--vfs N`, `--vfs ADDRESS=N`: the number of VFs for every GPU, or for one GPU. Repeat `--vfs ADDRESS=N` for more GPUs. The per-GPU form writes `vfs.ADDRESS` to the config. A change needs a reboot ([Counts and the limits that lower them](#counts-and-the-limits-that-lower-them)).
- `--type N`, `--type ADDRESS=N`: the vGPU type of the VFs of every GPU or of one GPU. Repeat the per-GPU form for more GPUs. It writes `type.ADDRESS` to the config. `--type ADDRESS=default` removes the key, and the GPU gets its default type again. `activate` applies it with no reboot.
- `--vf-types ADDRESS=ID,ID,...`: a vGPU type for each VF of one GPU, in VF order (mixed sizes, [Mixed sizes](#mixed-sizes)).
- `--frame-rate-cap ADDRESS=default|off`: the frame-rate cap of the VMs of one GPU.
  - `off` lifts NVIDIA's limit under best effort and is refused with equal share or fixed share. `default` removes the key and leaves the cap to NVIDIA's scheduler.
  - It writes `frame_rate_cap.ADDRESS`. `activate` applies it with no VM running on the GPU ([Frame-rate cap](#frame-rate-cap)).
- `--scheduler [ADDRESS=]best-effort|equal-share|fixed-share`: the scheduler keys ([Choosing the vGPU scheduler](#choosing-the-vgpu-scheduler)).
- `--ari=on|off` and `--msix=on|off`: turn off or on the two PCIe capabilities that the kernel module reveals on the GPU (ARI and MSI-X). They apply to Ampere and Ada cards, which hide both on their VFs. A Blackwell card shows both itself, so they do not change it. `setup` takes them too. See [Turn features off](recovery.md#turn-features-off) for when to use them.

NVIDIA's `.run` package is extracted with `sh PATH --extract-only` into `/var/lib/geforce-sriov/nvidia/<version>/`.
If its filename has no version, the folder uses the first 16 hex digits of its SHA-256 instead.
`--skip-module-load` keeps `nvidia` unloaded until the GPUs can be activated.
If `nouveau`, `nova_core` or `nova` is loaded, installation refuses: blacklist all three in `/etc/modprobe.d/` (on Proxmox VE, `pve-nvidia-vgpu-helper setup` does this), rebuild the initramfs, reboot the machine, and rerun.
For extraction and driver internals, see [Install details](technical-reference.md#install-details) and [What install does](driver-patch.md#what-install-does).

You are responsible for:

- Getting the vGPU host driver from NVIDIA.
- Accepting NVIDIA's license, which `--accept-nvidia-license` records on the command line.
- The reboot after the install.
- Attaching a VF to a VM ([Create a VM](vms.md#create-a-vm)) and the guests' vGPU licensing.

`uninstall` removes the unit files and `sriov-manage` that the install copied, along with every other file it recorded.
The extraction stays in `/var/lib/geforce-sriov/nvidia/` until you delete it.
The driver installed by NVIDIA's installer stays until you remove it with NVIDIA's `nvidia-uninstall`. Run it only with no VM running and no VFs: after the reboot that follows `uninstall`, or right after `uninstall --unload`. NVIDIA's uninstaller unloads `nvidia_vgpu_vfio` and disables SR-IOV itself, which can crash the host while VFs exist.

#### Install from the installed copy

The installed copy of the program copies no file, so it cannot install itself again.
Run from the installed copy, `install` takes the calls that `setup` makes. From you it takes only two forms:

- `--device ADDRESS...`, optionally with `--disable-d3cold` or `--display=off`. This is the recovery path for a GPU that moved: the selection refusals of `status`, `activate` and `check` print the command, `sudo geforce-sriov install --device ...`.
- `--guest-tools-iso FILE` alone. It places the guest tools ISO again.

Every other use is refused with exit 3 and nothing changed. The message includes:

```text
install is the step setup runs, and here it does not take a change of settings (from you it takes only the --device form a refusal prints, or --guest-tools-iso FILE). To change settings, run: sudo geforce-sriov setup
```

To change a setting, run `sudo geforce-sriov setup`. After a kernel update, run `sudo geforce-sriov rebuild`.
A change of the installation (host CUDA, the host desktop, ARI, MSI-X or `--vfs N` for every GPU) and `--prefix`, `--destdir`, `--source` and `--skip-driver` need `sudo ./geforce-sriov setup` in the source folder.
`--dry-run` is answered before this check, so it works from the installed copy and takes the options of [`install --dry-run`](#install---dry-run).
`--source DIR` skips the check: the installed copy then installs from that tree like any other install.
With `--device`, `install` records the identity of each GPU it names in `/var/lib/geforce-sriov/selection`. Without it, `install` records only the addresses that have no line yet.

#### What install puts on the host

See [Install details](technical-reference.md#install-details) for the paths. `uninstall` removes what the install recorded.

- The `geforce-sriov` program, the identity hook, the config, the source of the kernel module for DKMS, and the tools that change NVIDIA's files (`geforce-sriov-driver` and `geforce-sriov-patch`).
- The systemd units, including two drop-ins for `nvidia-vgpud` and for VM autostart. A drop-in is a small file that adds settings to another service.
- A rebuilt copy of NVIDIA's module, a patched copy of the vGPU plugin and a backup of the stock module. None of this happens with `--skip-driver`. See [What install does](driver-patch.md#what-install-does).
- The kernel hook, a script that the package manager runs when a kernel or its headers are installed ([After a kernel update](host.md#after-a-kernel-update)). Its files are:
  - `/etc/kernel/postinst.d/geforce-sriov` and `/etc/kernel/header_postinst.d/geforce-sriov`, for each of those directories that exists
  - the apt snippet `/etc/apt/apt.conf.d/99geforce-sriov`, when `/etc/kernel/postinst.d` and `/etc/apt/apt.conf.d` both exist
  - on a host with `kernel-install` and no `/etc/kernel/postinst.d`, the plugin `/etc/kernel/install.d/90-geforce-sriov.install`
  - on a host with pacman, `/etc/pacman.d/hooks/90-geforce-sriov.hook`
  - for the last two, the hook script `geforce-sriov-kernel-hook` beside the program
- State files in `/var/lib/geforce-sriov/`:
  - `installed-files`: every file the install recorded
  - `format`: the version stamp
  - `selection`: the identity of each selected GPU
  - `driver-build`: the build record, meaning the kernel, SHA-256 and build-id of the `nvidia.ko` that the install built
  - `inputs/`: the packages and source the install kept for later builds
  - `kernel-hook-logs/` and `kernel-hook-failed/`: the output and the failures of the kernel hook
  - `driver-step.log`
- The files named in [Modprobe files](#modprobe-files).
- With host CUDA or the host desktop, NVIDIA's libraries ([Host CUDA](host.md#host-cuda), [Host desktop](host.md#host-desktop)).

The boot units are enabled, not started. The GPUs wait until the reboot.
See [What install does](driver-patch.md#what-install-does) for the driver work.

#### What install checks and refuses

`install` refuses a GPU in any of these cases:

- The GPU is not in the device table.
- It shares its bus with another device.
- It has no PCI bridge above it.

`install` checks NVIDIA's files before it changes them and checks the rebuilt module before it installs it.
A file it cannot patch is refused before the first write.
A host driver of another major than R580 is refused. Every 580.x build is supported. `install` builds it when it finds each place it patches exactly once, and refuses it with the reason when it does not ([Supported inputs](driver-patch.md#supported-inputs), [Compare with a stock build](driver-patch.md#compare-with-a-stock-build)).

Rerunning leaves identical files alone and updates older plugin copies.
It can repair a missing or wrong-kernel build record only when the installed module, plugin, modprobe option and stock backup match the expected build.
Otherwise it refuses. See [driver build records](driver-patch.md#after-a-kernel-or-nvidia-driver-update).

#### Result and log

The vGPU drop-in and config are written only after the driver step succeeds. The driver step is the part of `install` that patches NVIDIA's files and rebuilds `nvidia.ko`, done by the script `geforce-sriov-driver`.
Exit 3 means refusal without changes. After any write, a later failure exits 1.
Full driver output goes to `/var/lib/geforce-sriov/driver-step.log` (mode 0600, replaced each run).
On failure, the command also shows the last 40 lines and the log path.
A previous copy of a file the step replaces (`*.gs-prev`) never outlives a run.

> [!NOTE]
> This guide assumes Secure Boot is off.
> With Secure Boot on, DKMS's signing key must be enrolled and the rebuilt `nvidia.ko` must also be signed.
> This guide does not cover those steps.

### install --dry-run

`geforce-sriov install --dry-run` checks this host for an install and changes nothing. `setup` runs it as its first step, `== Checking this host`.
It writes nothing, takes no lock and needs no root.

Options:

- `--device ADDRESS`, repeatable.
- The feature and package options: `--display=boot-gpu|off`, `--host-cuda=on|off`, `--host-desktop=on|off`, `--vgpu-bundle PATH`, `--nvkms-source PATH`, `--skip-driver`, `--accept-nvidia-license`, `--disable-d3cold` and `--stop-display-manager`.
  With `--vgpu-bundle`, `install --dry-run` first lists the three files of the download with their SHA-256 sums; it reads them and writes nothing.
  The checks assess the host as the install step with those options will leave it.
  `--disable-d3cold` is assessed as if the consent were recorded, and exits 2 without a laptop GPU.

It refuses the settings options `--vfs`, `--type`, `--vf-types`, `--frame-rate-cap`, `--scheduler*`, `--guest-tools*`, `--ari` and `--msix`, and the packaging options `--prefix`, `--destdir` (or `DESTDIR`) and `--source` (exit 2).
`--no-prompt` and `--download` are `setup` options, so `install --dry-run` refuses them as unknown options (exit 2).

It prints a header line with the version and the sysfs root, then one line per check marked OK, information, warning or failure, and ends with the number of failures and warnings.
It exits 0, or 3 when a check fails.

The checks cover:

- the config summary;
- kernel headers, a C compiler and `make`;
- NVIDIA's kernel source tree, the extraction of the host driver package from the download, whether `nouveau`, `nova_core` or `nova` is loaded, and whether `nova_core` or `nova` is a module of the running kernel that no `blacklist` line blocks;
- `dkms` and `systemctl`;
- the build inputs for the host console and host CUDA;
- the selected GPUs, laptop consent and generation notes;
- the identity plan;
- a warning when no GPU is selected.

They also cover what applies both before and after install:

- kernel livepatch support and `sriov-manage`;
- NVIDIA's `nvidia-vgpud` and `nvidia-vgpu-mgr` unit files;
- `lspci` and `setpci`;
- modprobe.d conflicts;
- per-GPU answers and power;
- mixed generations.

### activate

`geforce-sriov activate` brings the VFs of every selected GPU up now. Each boot does this; run it after a failed activation or a change of the vGPU type.
It acts on every Ada, Ampere and Blackwell GPU selected by `bdfs`, and takes no `--device`.
Running `activate` on a host that is already active does not disturb running VMs. If every VF is ready, it changes nothing. Otherwise it only sets the missing types and VF power state, or loads a missing display or CUDA module, without restarting the daemons or re-probing a GPU.

Options:

- `--dry-run`: show what it would do and change nothing. It needs no root.
- `--clear-lock`: clear the activation lock of an unfinished activation, only after a cold power cycle. It takes no other option ([The activation lock](recovery.md#the-activation-lock)).
- `--stop-display-manager`: let activation stop the display manager that holds a selected GPU and start it again at the end. Without it, activation refuses while such a manager runs.

Advanced options:

- `--boot`: used by the activate unit. Boot activation does not prompt and does not stop a running display manager. The install step sets the unit's start timeout from the number of selected GPUs and VFs, with a minimum of 900 s. It rewrites the timeout when the selection changes ([What activation does](technical-reference.md#what-activation-does)).

The activation order is:

```mermaid
flowchart TD
    check["Preflight checks"] --> power["Wake GPUs, load livepatch and nvidia"]
    power --> rescan["Remove and rescan GPUs that need it"]
    rescan --> create["Create missing VFs"]
    create --> load["Load nvidia_vgpu_vfio, restart both vGPU daemons"]
    load --> type["Power on every VF and set types where needed"]
    type --> verify["Read back and check"]
```

A selected boot display GPU is handled inside this transaction. With the host display on, activation refuses it unless the installed build has NVIDIA's display modules, and then hands the console to them. With the host display off, activation releases the firmware framebuffer before it removes the GPU ([What activation does](technical-reference.md#what-activation-does)).

Types follow [Choosing a vGPU type](#choosing-a-vgpu-type): the per-GPU key, then the default type of the GPU ([The default type](#the-default-type)).
`activate` sets the type on VFs named by libvirt domains or plain QEMU processes. When those VM definitions cannot be read, it warns and sets the type on every usable VF for that case. It does not read Proxmox VM definitions in `/etc/pve`. Proxmox uses `mdev=` at VM start and clears the type at stop. On a Proxmox keeper card, `activate` sets the type and cap on every usable VF without reading any VM definition ([Frame-rate cap](#frame-rate-cap)).
On every generation, `activate` reads the GPU's type table with `nvidia-smi vgpu -c -v` and its memory with `memory.total`, and keeps them for later boots.
When the GPU holds fewer instances of its type than it has VFs, `activate` says how many VFs can get a type and why. The other VFs stay without one.

When a scheduler key is set, `activate` then applies the vGPU scheduler of each selected GPU ([Choosing the vGPU scheduler](#choosing-the-vgpu-scheduler)).
A refusal by NVIDIA's tool makes `activate` exit 1 after the VFs are up.

#### Driver and selection checks

- It needs the patched plugin copy that the build record names, and it refuses any other plugin, NVIDIA's stock plugin included.
- It refuses when the record does not name the installed `nvidia.ko` for the running kernel, including a record made on another kernel.
  `sudo geforce-sriov rebuild` on the running kernel rewrites the record.
  With no record at all, it only warns.
- If the loaded `nvidia` module is not the installed build, it prints [status](#status)'s loaded-module warning and continues.
- It refuses a GPU in scope that is not in the device table.
- It refuses while a GPU outside `bdfs` has VFs.
- It refuses when a selected address holds another GPU than the one recorded in `/var/lib/geforce-sriov/selection`, and says that the address is not the GPU that was selected.
  Nothing is written to any GPU.
  `check`, `check --daemon-ready` and the early boot unit refuse for the same reason.
  `install --device` records each GPU it names. `install` without `--device` records only addresses that have no line yet.

See [What activation does](technical-reference.md#what-activation-does) and [Combining generations](devices.md#combining-generations).

### retype

`sudo geforce-sriov retype` runs the Proxmox frame-rate cap keeper. Only cards with a configured cap are included. After a VM stops, the keeper sets the VF's type and cap again if the VF is at type 0 and is not in use or reserved for a VM that is starting. The watch runs only while there is a keeper card ([Systemd units](#systemd-units)). The command does nothing while activation runs or `nvidia-vgpu-mgr` is stopped. It prints only what it changes.

`sudo geforce-sriov retype VF` repairs one VF whose guest cannot attach the GPU ("Cannot attach gpu") or fails to initialize the adapter with error `0x22:0x65`. Stop the VM first. The command sets the VF's vGPU type to 0 and then to the type `activate` gives it, while `nvidia-vgpu-mgr` runs, and reads it back. It then writes the frame-rate cap again.
It refuses, and writes nothing, while an activation is running or did not finish, while a running VM holds the VF, while `nvidia-vgpu-mgr` is not running, and for a VF the GPU gives no type. See [Recovery](recovery.md) and [retype VF](technical-reference.md#retype-vf).

### vm

`geforce-sriov vm` works with the VMs that use the VFs of the selected GPUs. It reads Proxmox VE (`/etc/pve/qemu-server`), libvirt and running QEMU processes. See [VM helpers](vms.md#vm-helpers).

- `vm list` prints one row for each VM that holds a VF of a selected GPU, with its state, GPU, VF, how it is attached and its findings. It then lists the free VFs of each GPU. It takes no option.
- `vm check VM` reports notes, warnings and errors for one VM, and exits 1 if any finding is an error. It takes only the VM.
- `vm attach VM` gives a stopped VM a vGPU. On Proxmox VE it writes `hostpciN: <VF>,mdev=nvidia-<type>,pcie=1` in one digest-checked `qm set`. It gives a selected VF's attachment without `mdev=` that form and keeps existing attachments with `mdev=`. Proxmox sets the type at VM start unless the cap keeper has already set it. On libvirt, `attach` sets the type and writes an unmanaged `<hostdev>` (`managed='no'`) through `virsh define`. It keeps a backup and prints the restore command. Use `--device ADDRESS` or `--vf ADDRESS` to pick a GPU or VF. The VM gets the VF's vGPU type: the card's type, or the VF's own type from `vf_types`. Change it with `setup --type` or `setup --vf-types`. `--print` changes nothing and prints the lines to add by hand, naming the VF an attach would take: with no VM named, the lines for each VM manager on this host and always the plain QEMU lines; with a VM named, the lines for that VM's manager only. With `guest_tools=on` it also inserts the guest tools ISO; `--no-guest-tools` skips it. It ends with the check verdict and the start command. See [What attach changes](vms.md#what-attach-changes).
- `vm detach VM` removes the devices of the selected GPUs from a stopped VM. `--device ADDRESS` limits it to that GPU (an unselected GPU is refused) and `--vf ADDRESS` to one VF. It sets each removed VF's type back to 0 when no other VM names it and no QEMU process holds it. It ejects the guest tools ISO only when no VF of a selected GPU remains in the VM.
- `vm guest-tools VM` inserts the guest tools ISO into the VM's CD drive, and `--detach` ejects it. See [Guest tools](vms.md#guest-tools).

VM is a Proxmox VMID or name, a libvirt domain name, or `pid N` for a plain QEMU process (`vm list` shows each). `attach` and `detach` refuse a running VM and a VM that no manager owns. `attach`, `detach` and `guest-tools` need root, except `attach --print`.
The exit codes are 0 for success, 1 if the check finds an error, 2 for a usage error and 3 for a refusal that changed nothing.

### livepatch

`sudo geforce-sriov livepatch [--load-driver]` loads the livepatch module. It is hidden from `--help`, because the boot units run it.
With `--load-driver` it then waits for udev's queue (`udevadm settle --timeout=30`), loads `nvidia`, and waits once more. The livepatch boot unit runs it without `--load-driver`. The first step of the activate unit runs it with `--load-driver`.
It removes and rescans no GPU.
It refuses when the loaded module has other parameters or when no GPU is selected. It also refuses when the activation lock is from this boot or has an unknown boot ID.
`--config FILE` and `--sysfs-root DIR` read another config or sysfs tree, for tests.

### check

Run `geforce-sriov check` before every VM start on Ada, Ampere and Blackwell.

Options:

- `--device ADDRESS`, repeatable.
- `--daemon-ready`: succeed only when the selected VFs are enabled and bound.
  The `nvidia-vgpud` drop-in runs it before the daemon starts.

It exits 0 only when every VF of every selected GPU:

- Is on `nvidia`.
- Has `power/control=on`.
- Has `runtime_status=active`.
- On a laptop GPU, answers a config read at offset `0x08`.
- Has the expected type if it needs one: the configured type in the order of [Choosing a vGPU type](#choosing-a-vgpu-type), else the GPU's default. A VF is not judged unready for having type 0 when it is unused, its stopped Proxmox VM uses `mdev=`, or VM definitions cannot be read. `check` does not run `nvidia-smi`. `vm attach` skips otherwise free VFs typed outside geforce-sriov.
- A VF that the GPU cannot fit at its configured type has no type. `check` reports this for information and excludes that VF from the readiness check.

Otherwise it exits 1, or 3 for a configuration or selection it refuses.

Its `nvidia.ko` line adds the loaded-module warning under the same conditions as [status](#status).
That warning does not change the exit status.
See [The VF power gate](technical-reference.md#activate-and-the-vf-power-gate) and [Ada](ada.md).

### rebuild

`sudo geforce-sriov rebuild [--kernel RELEASE]` builds NVIDIA's modules again for a kernel.
The default is the running kernel.

- It uses the inputs the install kept and the features the config selects: host console and host CUDA.
- It builds the livepatch module for that kernel first, then NVIDIA's module and plugin.
- The kernel hook runs it when a kernel is installed.
  Run it yourself after a failed automatic build, as `status` tells you.
- It must run as root from the installed copy. It takes geforce-sriov's run lock (`/run/geforce-sriov/lock`), as `install` does.
- It exits 0 on success, 3 when it refuses with nothing changed, and 1 on a failure.
  When it built something new, the next step is to reboot the machine.

### uninstall

`sudo geforce-sriov uninstall [--unload [--stop-display-manager]]` removes what the install put there.
Without `--stop-display-manager`, `--unload` refuses before making changes if a display manager is running, a process such as Xorg holds an NVIDIA or DRM device, and an NVIDIA client module is loaded. This leaves `nvidia-vgpu-mgr` and `nvidia-vgpud` as they were. Stop the process that holds the GPU and retry, or add `--stop-display-manager` if the display manager holds it.

With `--unload` it first does what activation's run-time path does: it stops `nvidia-vgpu-mgr` and `nvidia-vgpud`, unloads `nvidia_drm`, `nvidia_modeset` and `nvidia_uvm`, and only then disables the VFs (with those modules loaded the driver cannot take its unbind lock, so `sriov-manage -d` fails).
A refusal names the process (its name and pid) or the module that holds the GPU. A display manager that holds the GPU is stopped only with `--stop-display-manager`; it is started again when the run ends, also when it refuses. After the VF disable every GPU must read 0 VFs, otherwise nothing is removed.
It restores the stock module and plugin when they still match what the install wrote. It points the plugin link back at the stock plugin and removes the modprobe file the driver step wrote.
It removes only geforce-sriov's DKMS registration, `geforce-sriov`. If NVIDIA's installer registered the stock driver with `--dkms`, its `nvidia/<version>` entry remains in `dkms status`.

Removal reports:

- The plugin copy it removes, named by its path.
- A link to a file this package did not install stays, and `uninstall` names the link and its target.
- Another file in `/etc/modprobe.d/` that sets the option stays.
- The kernel-hook files and their logs:
  - `/etc/kernel/postinst.d/geforce-sriov`
  - `/etc/kernel/header_postinst.d/geforce-sriov`
  - the apt snippet `/etc/apt/apt.conf.d/99geforce-sriov`
  - the `kernel-install` plugin `/etc/kernel/install.d/90-geforce-sriov.install`
  - the pacman hook `/etc/pacman.d/hooks/90-geforce-sriov.hook`
  - the hook script `geforce-sriov-kernel-hook`
  - `/var/lib/geforce-sriov/kernel-hook-logs/` and `/var/lib/geforce-sriov/kernel-hook-failed/`
- NVIDIA's CUDA and graphics libraries and the files that name them to the loader and to X, including the X output-class file. `ldconfig` runs again afterwards.
- The build inputs in `/var/lib/geforce-sriov/inputs/` stay: the next install uses them without `--vgpu-bundle` or `--nvkms-source`. `uninstall` names the folder and the `rm -r` that deletes it.
- The selection record `/var/lib/geforce-sriov/selection`, and the record `/var/lib/geforce-sriov/vm-seen` that `vm check` keeps.
- A previous copy (`*.gs-prev`) that a killed run left.
- The version stamp `/var/lib/geforce-sriov/format`, as the last step.
  It is kept when a step failed, so the next install of the same version is **not** refused.

Once the stock module is back, it removes the running kernel's backup and the empty `build/` and `stock/` directories.
It removes `/var/lib/geforce-sriov/` when nothing is left in it.
Two directories stay, and `uninstall` names each with its `rm -r` command: the extraction of the host driver package in `/var/lib/geforce-sriov/nvidia/`, and the copies of VM definitions in `/var/lib/geforce-sriov/vm-backups` that `vm attach` and `vm detach` saved before editing a VM. Delete them with `rm -r /var/lib/geforce-sriov/nvidia /var/lib/geforce-sriov/vm-backups` when you do not need them.
The module it puts back is NVIDIA's own, which refuses GeForce GPUs: they have no NVIDIA driver after the reboot until you install one that supports them.
For each other kernel whose backup stays, it prints a command that restores the module with `cp` and then runs `depmod -a` for that kernel release.

If restoration fails, `uninstall` exits 1 and keeps `geforce-sriov-driver` and every backup. It names the reason and gives two ways to finish by hand.
If `geforce-sriov-driver` changed since install, `uninstall` does not run it, exits 1 and keeps the script and every backup.
See [Remove geforce-sriov](recovery.md#remove-geforce-sriov) for the removal order and `--unload` safety conditions.

### Driver patcher

- `geforce-sriov-patch inspect|apply|revert …`
- `geforce-sriov-patch ada list|inspect|apply|revert …`

See [Driver patcher](driver-patch.md) and [Revisions](driver-patch.md#revisions).

### The driver step

The install step also does the NVIDIA driver work, unless you pass `--skip-driver` ([What install does](driver-patch.md#what-install-does)).

The driver work is:

- it patches your own `nv-kernel.o_binary` with the scheduler, probe gate, VF count and type table acceptance revisions, plus the Ada, Blackwell and display revisions that the selected GPUs need ([Which revisions to make](driver-patch.md#which-revisions-to-make))
- it rebuilds `nvidia.ko` and requires its `.text` to differ from your stock module at the patch sites and nowhere else, with exactly the bytes the patch writes.
  The sites are found from the symbols of NVIDIA's code in the built module, so a different module layout in another kernel does not affect the check.
  A host console build that carries the client-accept source patch, which moves `.text`, is checked instead for the patched byte at every patch site.
- it backs up the stock module and installs the patched one
- it places the patched plugin copy
- it writes the `NVreg_EnableGpuFirmware=0` module option

`--skip-driver` skips the driver work and installs only the rest.
You must then provide the module, plugin and option ([The manual path](driver-patch.md#the-manual-path)). `activate` refuses until they are in place.
The install step takes any 580.x host driver. It refuses one with the reason when it does not find each place it patches exactly once ([Supported versions](getting-started.md#supported-versions)).
On a host whose `nvidia.ko` you already patched by hand, `--skip-driver` keeps that module as it is.

The driver step reads NVIDIA's kernel tree from the single `/usr/src/nvidia-580.*` directory. NVIDIA's package puts it there when installed with DKMS, the framework that rebuilds kernel modules for each new kernel. With no such directory, or with more than one, the step refuses and names the candidates.
With `--vgpu-bundle PATH`, the step uses the `kernel/` tree of the host driver package that it extracts from the download.
Combining it with `--skip-driver` is a usage error with exit 2.

By default, the package is only extracted with `sh PATH --extract-only`.
NVIDIA's installer for the vGPU userspace runs only when you also accept NVIDIA's license, at the `setup` question or with `--accept-nvidia-license`.
See [What setup finds and fetches](#what-setup-finds-and-fetches) for both options.

## Systemd units

The boot path depends on the config:

```mermaid
flowchart TD
    config{"/etc/geforce-sriov/config exists<br/>and no skip flag?"} -->|No| skip["Skip the package units"]
    config -->|Yes| lp["livepatch<br/>before udev"]
    lp --> activate["activate unit: livepatch --load-driver, then activate --before-daemons<br/>VFs enabled, type table written"]
    activate --> daemons["NVIDIA's nvidia-vgpud, then nvidia-vgpu-mgr<br/>started once by systemd"]
    daemons --> finish["finish unit: activate --after-daemons<br/>before display manager and guests"]
```

The units read only `/etc/geforce-sriov/config`: their `ConditionPathExists` is fixed, so `$GEFORCE_SRIOV_CONFIG` does not apply to them.

| Unit | When it runs | What it does |
|---|---|---|
| `geforce-sriov-livepatch.service` | Once per boot, before `systemd-udevd`, module autoloading and NVIDIA's services | Runs `geforce-sriov livepatch`: loads the livepatch and waits until it is enabled. It removes and rescans nothing. Skipped when the config is missing or the kernel command line has `geforce_sriov.skip` |
| `geforce-sriov-activate.service` | Once per boot, after `geforce-sriov-livepatch.service` and before NVIDIA's `nvidia-vgpud.service` and `nvidia-vgpu-mgr.service` (as Proxmox orders its own `pve-nvidia-sriov@.service`) and NVIDIA's persistence daemon. It does not wait for `pve-cluster.service` | First runs `geforce-sriov livepatch --load-driver`. That step waits for udev's queue for at most 30 seconds and loads `nvidia`, so a driver you gave another GPU is already in place. A failure of that step does not stop the unit. Then it runs `geforce-sriov activate --before-daemons`: activation up to the enabled VFs, `nvidia_vgpu_vfio` and the vGPU type table `nvidia-vgpud` reads ([What activation does](technical-reference.md#what-activation-does)). It starts and stops no daemon. It does not read VM definitions in `/etc/pve`. After its last load of `nvidia` it releases each unselected GPU that NVIDIA's driver binds and cannot start ([A GPU that NVIDIA's driver cannot start](host.md#a-gpu-that-nvidias-driver-cannot-start)). It pulls in the finish unit. Skipped in the same cases as the livepatch unit |
| `geforce-sriov-activate-finish.service` | Once per boot, after the activate unit and NVIDIA's two daemons, and before the display manager, NVIDIA's persistence daemon and VM autostart. It has no `[Install]` section: the activate unit pulls it in, and it is skipped when the activate unit failed | Runs `geforce-sriov activate --after-daemons`: the rest of the same activation (display modules, VF types and power) without starting or stopping the daemons. The two units are one activation: `check` reports NOT READY until this unit ends. It also pulls in NVIDIA's two daemon units, so they start on a host where they are not enabled |
| `libvirt-guests.service` and `pve-guests.service` drop-ins | When those units start | Run `geforce-sriov check` first. The finish unit's own `Before=` orders guest autostart after activation; the drop-ins add no ordering and do not require any package unit. `check` cannot fail them, because it only logs which VFs are not ready, so a failed activation does not keep guests from starting |
| `display-manager.service.d/geforce-sriov.conf` (drop-in) | When the display manager starts. Written only when a selected GPU is the boot display and `host_desktop` is `on`; a host whose boot display GPU is not selected keeps its own display path | Orders it after the finish unit and skips its start while the activation lock (`/var/lib/geforce-sriov/prepare-attempt`) exists. A failed activation that stopped with the GPU state known clears the lock, so it does not block the display manager. It does not require any package unit, so restarting or stopping one does not stop the desktop. A skipped start is not a failure; a successful `geforce-sriov activate` starts the display manager. `uninstall` removes it |
| `geforce-sriov-retype.path` and `geforce-sriov-retype.service` | Installed only on Proxmox, and only while a selected GPU has its frame-rate cap off (`frame_rate_cap.ADDRESS=off`). Turning the first cap off adds them, and setting the last one back to `default` removes them. Activation starts the watch on `/run/qemu-server` | Run `geforce-sriov retype` ([retype](#retype)) to restore the VF type and cap after a VM stops on a keeper card |
| `nvidia-vgpud.service.d/geforce-sriov.conf` (drop-in) | Whenever `nvidia-vgpud` starts | Loads the hook into `nvidia-vgpud` only, through `LD_PRELOAD`, and runs `geforce-sriov check --daemon-ready` first |

`nvidia-vgpud.service` and `nvidia-vgpu-mgr.service` are NVIDIA's units and not part of this package ([NVIDIA's vGPU daemon units](technical-reference.md#nvidias-vgpu-daemon-units)).

## Modprobe files

The install step writes these files in `/etc/modprobe.d/`.
`uninstall` removes each one while it is unchanged.

| File | Content | When |
|---|---|---|
| `geforce-sriov-nvidia.conf` | `options nvidia NVreg_EnableGpuFirmware=0` | Unless `--skip-driver` |
| `geforce-sriov-autoload.conf` | Three `alias pci:v000010DE... off` lines | While a GPU is selected |
| `geforce-sriov-registry.conf` | `options nvidia NVreg_RegistryDwords="Rm4598628=0xbf5ae9c6"`, and `options nvidia NVreg_RegistryDwordsPerDevice="pci=ADDRESS;RmPVMRL=VALUE;..."` | The first line when the host has a Blackwell GPU, selected or not; the second for each selected GPU whose scheduler (`scheduler.ADDRESS` or `scheduler=`) is equal share or fixed share |

- `geforce-sriov-nvidia.conf`: the driver step writes it, unless another file there already sets the option to `0`. Not with `--skip-driver` ([What install does](driver-patch.md#what-install-does)).
- `geforce-sriov-autoload.conf`: the aliases are NVIDIA's PCI class aliases. They match by PCI class, so they cover every NVIDIA GPU on the host, not only the selected ones. They keep udev from loading NVIDIA's modules. The first step of `geforce-sriov-activate.service` loads `nvidia` after udev's rules have applied. `activate` loads the other modules.
- `geforce-sriov-registry.conf`: NVIDIA's registry settings for `nvidia`. The install step writes `NVreg_RegistryDwords="Rm4598628=0xbf5ae9c6"` only when the host has a Blackwell GPU, selected for VMs or not, because NVIDIA's driver attaches a Blackwell GPU only with this setting. If another file in `/etc/modprobe.d/` already sets `NVreg_RegistryDwords` for `nvidia` with `Rm4598628=0xbf5ae9c6` in it, the step leaves that line out. If that line lacks the value, the step refuses before any change and names the value to add to it. While a selected GPU uses equal share or fixed share, the step also writes `NVreg_RegistryDwordsPerDevice="pci=ADDRESS;RmPVMRL=VALUE;..."` with one entry for each such GPU ([Choosing the vGPU scheduler](#choosing-the-vgpu-scheduler)); a GPU with best effort gets no entry. `RmPVMRL` is `0x01` for equal share or `0x11` for fixed share, each with NVIDIA's own scheduling frequency and averaging factor, as NVIDIA's table "RmPVMRL Registry Key" gives it. If another file there sets `NVreg_RegistryDwordsPerDevice`, the step refuses before any change, because NVIDIA's driver takes one value of that option. `setup` runs the install step. The install step removes the file when it would hold nothing. It takes effect at the next load of `nvidia`, so reboot the machine.

## Module parameters

The `geforce_sriov` kernel module takes the parameters below. You rarely need to set them by hand.
`livepatch` loads the module with `bdfs` and the switches from the configuration file, as `0` or `1`. It adds `vfs=N` when the file sets a VF count, and `blackwell_bdfs` with `blackwell_vfs` for a Blackwell GPU that gets more than one VF.
Every parameter is read-only once the module is loaded, so a changed count or list takes effect at the next boot. Find them in `/sys/module/geforce_sriov/parameters/`, or run `geforce-sriov status`.

| Parameter | Type | Default | Meaning |
|---|---|---|---|
| `bdfs` | comma-separated PFs `dddd:bb:ss.0` | none | Up to 32 GPUs that get any change, as named in `/sys/bus/pci/devices`. Required unless `blackwell_bdfs` lists a GPU; both empty refuses to load. Set from `bdfs` |
| `vfs` | 1–4 | `4` | VFs presented per listed GPU, at most the GPU's hardware TotalVFs. Ampere and Ada decode no ARI, so their VFs are functions 4 to 7 of the slot. Set from `vfs` |
| `pf_vfs` | comma-separated `ADDRESS=N` | none | A VF count for one GPU in place of `vfs` or `blackwell_vfs`: N from 1 to 4 for a GPU in `bdfs`, 1 to 16 for a GPU in `blackwell_bdfs`. Set from `vfs.ADDRESS` |
| `blackwell_bdfs` | comma-separated PFs `dddd:bb:ss.0` | none | Blackwell GPUs whose TotalVFs the kernel sees as `blackwell_vfs`. Set when the GPU reports fewer VFs than the config asks for ([Blackwell](blackwell.md)); a GPU is in this list or in `bdfs`, not both |
| `blackwell_vfs` | 2–16 | `0` (no GPU is changed) | The count `blackwell_bdfs` GPUs show the kernel. The CLI works it out for the host from the config, so you do not set it by hand. The kernel reads it when the module loads, so a new count needs a reboot. A higher count also needs NVIDIA's driver built for it: `setup` does that, and after a hand edit of the config file run `sudo geforce-sriov rebuild` before the reboot |
| `ari` | `0`/`1` | `1` | Present the GPU's hidden ARI capability and enable ARI forwarding on its upstream bridge. The module cannot see `pci=noari`, so the CLI passes `ari=0` with it. Set from `ari` |
| `msix` | `0`/`1` | `1` | Relink the GPU's hidden MSI-X capability at load. Set from `msix` |

What the module does with each parameter, and when it refuses to load, is described in
[technical-reference.md](technical-reference.md#the-kernel-module).
