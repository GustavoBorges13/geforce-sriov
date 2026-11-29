# VMs and guests

Use this page to give a VM a vGPU, install the guest driver and run the guest tools.

## Contents

- [Create a VM](#create-a-vm)
- [Guests](#guests)
- [Guest tools](#guest-tools)

## Create a VM

Give a VM one VF for each vGPU it should have. NVIDIA's vGPU software allows up to 16 vGPUs in one VM with Q-series types. Leave the VF on the `nvidia` driver: `check` expects it there, and `nvidia-vgpu-vfio` exposes the VF to QEMU.

Who sets the VF's vGPU type:

- On Proxmox VE, Proxmox sets the type when the VM starts and writes type 0 when it stops. A GPU with its frame-rate cap off is the exception. See [Frame-rate cap on Proxmox VE](#frame-rate-cap-on-proxmox-ve).
- On libvirt, `vm attach` sets the type.
- At each boot, `activate` types the VFs named by libvirt domains or plain QEMU processes.

To attach a VF:

1. Use the q35 machine type, and OVMF firmware for a Windows guest.
2. Stop the VM.
3. Attach a free VF:

   ```sh
   sudo geforce-sriov vm attach <vm>
   ```

   `vm attach` ends with the check verdict and the next steps.
4. Run `geforce-sriov check` immediately before you start the VM with your hypervisor's usual command, such as `virsh start <name>` or `qm start <vmid>` on Proxmox.
5. Run the [guest tools](#guest-tools) in the VM. They offer NVIDIA's guest driver installer. See [Guests](#guests) for the steps.

After the start, this prints the type ID that the VF carries, or 0 for none:

```sh
cat /sys/bus/pci/devices/0000:01:00.4/nvidia/current_vgpu_type
```

Some VM-start warnings are harmless. See [Expected messages](recovery.md#expected-messages).

> [!WARNING]
> Never add a VF as a Proxmox PCI device (`hostpci`) without `mdev=`, and do not bind it to `vfio-pci`. The VF can stay unusable until the machine is powered off and on. See [Symptoms](recovery.md#symptoms).

### VM helpers

`geforce-sriov vm` shows and checks the VMs that use the VFs of your selected GPUs. It changes a VM only when you ask it to. A VM is a Proxmox VMID or name, a libvirt domain name, or `pid N` for a plain QEMU process.

| Command | What it does |
|---|---|
| `vm list` | Lists the VF attachments and the free VFs |
| `vm check VM` | Checks the attachment of one VM |
| `vm attach VM` | Gives the VM a vGPU and the guest tools ISO |
| `vm attach --print` | Prints the attachment lines and changes nothing |
| `vm detach VM` | Removes the VFs of selected GPUs from the VM |
| `vm guest-tools VM` | Inserts the guest tools ISO, or ejects it with `--detach` |
| `retype VF` | Sets the vGPU type of one VF again |

- `vm attach`, `vm detach` and `vm guest-tools` need root. `vm attach` and `vm detach` also need a stopped VM.
- `vm attach` takes the first free VF of the GPU. `--vf ADDRESS` names the VF, and with it the GPU. `--device ADDRESS` names the GPU. With more than one selected GPU and neither option, it uses the GPU the VM already has a VF of, or the first selected GPU with a free VF, and prints which one.
- If the VM already has a VF of the GPU in the supported form, `vm attach VM` keeps it. It names that VF and the command to add another: `sudo geforce-sriov vm attach VM --vf ADDRESS`, with a free VF of the GPU. There can be up to 16 vGPUs in one VM. Naming a VF that the VM already has does not add another device.
- `vm attach` gives the VM the VF's vGPU type: the card's type, or the VF's own type from `vf_types`. To change it, run `sudo geforce-sriov setup --type` or `setup --vf-types`. See [Choosing a vGPU type](#choosing-a-vgpu-type).
- `vm attach` also inserts the guest tools ISO into a CD drive in the same step as the VF. Proxmox lists a new CD drive last in an explicit boot order, so a second `qm set` puts your `boot:` line back, and the disk keeps booting first. If that second write fails, `attach` prints the exact command. `--no-guest-tools` leaves the CD out.
- `vm attach --print` prints the lines for each VM manager on this host (Proxmox, libvirt), and always the plain QEMU lines, naming the free VF that an attach would take. With a VM named, it prints the lines for that VM's manager only. It needs no root.
- `vm check VM` lists findings about the VM's attachment and exits 1 if any finding is an error.

#### What attach changes

On Proxmox VE, `vm attach` uses the lowest free `hostpci` slot, from 0 to 15, for each new PCI device line. It writes the attachment, the guest tools ISO and `localtime: 0` for a Windows VM in one `qm set` with the VM configuration digest. Proxmox refuses the write if the configuration has changed since `attach` read it. `vm detach` leaves `localtime: 0`. Set it back with `qm set VM --localtime 1`, or with the restore command `attach` printed. An attachment looks like this:

```text
hostpci0: 0000:01:00.4,mdev=nvidia-525,pcie=1
```

Proxmox creates its own PCIe port for the VF. It uses `mdev=` to set the VF's `nvidia/current_vgpu_type` when the VM starts. This is SR-IOV, not NVIDIA's mediated device mode. `vm attach` does not set the type on Proxmox unless the GPU has a configured [frame-rate cap](#frame-rate-cap-on-proxmox-ve).

Proxmox's wiki ([NVIDIA vGPU on Proxmox VE](https://pve.proxmox.com/wiki/NVIDIA_vGPU_on_Proxmox_VE)) documents adding the vGPU in the web interface instead, with the fields `vm attach` writes:

1. With the VM stopped, open its Hardware, choose Add, then PCI Device, then Raw Device.
2. Pick the VF's address.
3. Choose the MDev Type `nvidia-<type>`.
4. Under Advanced, turn on PCI-Express.

Proxmox lists the types a VF offers with:

```sh
pvesh get /nodes/<node>/hardware/pci/<VF address>/mdev
```

The web interface adds neither the guest tools ISO nor `localtime: 0` for a Windows VM. Insert the ISO with `sudo geforce-sriov vm guest-tools VM`, and run `sudo geforce-sriov vm check VM` to check the attachment.

When you run `vm attach VM` on a stopped Proxmox VM whose attachment of a VF of a selected GPU lacks `mdev=`, it corrects that attachment in the same write:

- A `hostpci` line without `mdev=` keeps its slot and VF and gets `mdev=`. This includes lines with `driver=keep`.
- A mapping without `mdev=` is replaced by a free VF of the same GPU.

An existing address or mapping with `mdev=` stays as it is. Running `vm attach VM` again does not change a VM that already has the supported attachment.

On libvirt, `vm attach` sets the VF's type, then adds an unmanaged `<hostdev managed='no'>` through `virsh define`. If the VF does not take the type, it changes nothing in the VM. If the definition write fails, it sets the VF's type back to 0.

A plain QEMU process has no definition to change. Run `geforce-sriov vm attach --print` and add the lines it prints to your QEMU command. Before QEMU starts, write the VF's type to its `nvidia/current_vgpu_type`, as the printed lines say. The VF sits behind a PCIe root port of its own, and the printed root port names its place on the guest's `pcie.0` with `addr=`:

- The root ports of one VM are numbered in order, eight to a slot from 0x10, as libvirt places its own: port 0 at `addr=0x10,multifunction=on`, ports 1 to 7 at `addr=0x10.0x1` to `addr=0x10.0x7`, port 8 at `addr=0x11,multifunction=on`, and so on.
- The printed lines give the number: 0 with no VM named, and with a VM named the count of VFs it already has. For each further VF of the same command, take the next number. VFs of different GPUs, up to 16 VFs, then never share a place.
- A root port without `addr=` would take the lowest free slot, which QEMU's default VGA at slot 1 or another device of the command can claim.
- The slot must be free in your command. When another device there already uses that `addr=`, move the root ports to another free slot from 0x10 to 0x1e.

A Windows VM needs its real-time clock in UTC. On libvirt and plain QEMU, `vm attach` prints the setting to add.

Live migration and suspend to disk follow NVIDIA's support for the guest driver. geforce-sriov neither turns them on nor blocks them.

Before any change, `attach` and `detach` save one copy of the VM definition in `/var/lib/geforce-sriov/vm-backups/` and print the command that restores it. A copy is never replaced, so the restore command always gives back the VM as it was before that command.

When it is done, `attach` prints the check verdict of the GPU (`Check: every VF of ADDRESS is ready.`, or the reason it is not ready) and the next step: `Next: sudo geforce-sriov check && qm start VM` on Proxmox VE, `virsh start VM` on libvirt.

#### When attach refuses

`vm attach` changes nothing and names the next step when:

- The VM is running, is a template, is not a q35 machine, or has changes that are not applied yet.
- The VM already has 16 vGPUs, the most that NVIDIA's vGPU software gives one VM. Remove one with `sudo geforce-sriov vm detach VM --vf ADDRESS` first.
- No selected GPU gives its VFs the type you asked for. Change the GPU's type with `sudo geforce-sriov setup`. See [Choosing a vGPU type](#choosing-a-vgpu-type).
- Every VF of the GPU is used by a VM or does not stay on NVIDIA's driver. The message names the VMs that hold each VF, stopped VMs included, and the `sudo geforce-sriov vm detach VM --vf ADDRESS` command that frees one. When only `args:` lines name the VFs, it says to remove one from its VM's `args:` line.
- The VF you named with `--vf` is named by another VM, stopped or running. Two VMs that name one VF cannot both run. The message names each of those VMs and how to free the VF: `sudo geforce-sriov vm detach VM --vf ADDRESS`, or for a VF in a VM's `args:` line, removing it from that line.
- The GPU does not offer the VF's type now. A GPU with one vGPU size runs one size at a time, so a VF that holds another type blocks it. The message names that VF. Stop the VM that uses it, or write 0 to its `nvidia/current_vgpu_type`, then attach again.
- The VF you named with `--vf` holds a type that was set outside geforce-sriov. Without `--vf`, `attach` skips such a VF.
- The `args:` line gives a VF of a selected GPU (`-device vfio-pci,host=<VF>`). Remove that device from the line, then attach again.
- All 16 Proxmox `hostpci` slots are in use and the attachment needs a new slot.
- Another platform owns the VM, such as OpenStack Nova or oVirt.

On Proxmox, `vm detach` removes the `hostpci` lines for the selected VFs. It refuses, and changes nothing, while the `args:` line gives one of them: remove that device from the line by hand. `--device ADDRESS` limits detach to one GPU, and `--vf ADDRESS` to one VF. It ejects the guest tools ISO only when no VF of a selected GPU remains in the VM.
Then `detach` sets the vGPU type of each VF it removed back to 0, when no other VM names that VF and no QEMU process holds it. The video memory of the type goes back to the GPU, as in NVIDIA's own vGPU setup.

#### What vm check reports

On Proxmox VE, a VF address or a resource mapping with `mdev=` is a supported form. `vm check` and the `Problems with VMs` section of `status` report these findings:

- **Error:** A plain `hostpci` line without `mdev=`. Proxmox binds the VF to `vfio-pci`, which leaves it unusable until the host is powered off and on. Run `sudo geforce-sriov vm attach VM` to correct the attachment.
- **Error:** A resource mapping without `mdev=`. Proxmox binds the VF it picks to `vfio-pci`. Run `sudo geforce-sriov vm attach VM` to replace the mapping with a free VF of the same GPU.
- **Warning:** `driver=keep` without `mdev=` leaves the VF on `nvidia`, but Proxmox clears its type at stop and does not set it at the next start. Run `sudo geforce-sriov vm attach VM`.
- **Error, once per VM:** VFs given through the `args:` line. Proxmox does not set their type. Remove those devices from the line, then run `sudo geforce-sriov vm attach VM`.
- **Error:** A `hostpci` VF with `mdev=` is bound to a driver other than `nvidia`, the requested type is not offered, or `pcie=1` is set on a VM that is not q35.
- **Warning:** The requested type differs from the GPU's type, another VM uses a mapping that includes the VF, or two VMs name the same VF.

On libvirt, `<hostdev managed='yes'>` is an error. Use `managed='no'`. For a plain QEMU process, `vm check` notes that no manager owns it and there is no definition to change. `check` treats type 0 as normal for a stopped Proxmox VM with `mdev=`. It does not judge type 0 a fault when it cannot read VM definitions.

It also tells you once when the attachment of a VM changed since the last check. A Windows guest then needs the guest setting for its new device. See [Windows guest](#windows-guest).

#### retype VF

`sudo geforce-sriov retype VF` is for a VF whose guest fails to initialize the vGPU adapter (`RmInitAdapter` error 0x22:0x65, or the VM fails to start with "Cannot attach gpu"). With the VM stopped, it sets the VF's vGPU type to 0, then to its own type again, and reads it back. Start the VM again afterwards.

It refuses and changes nothing:

- while an activation runs or did not finish;
- while a running VM holds the VF;
- while `nvidia-vgpu-mgr` is stopped;
- for a VF of a GPU that is not selected;
- for a VF that has no vGPU type because the GPU holds no more instances of its type.

<a id="types-after-a-vm-stops"></a>

#### Frame-rate cap on Proxmox VE

By default, Proxmox sets the VF's vGPU type at start and clears it at stop. If no GPU has a configured cap, no geforce-sriov command runs at VM stop.

A GPU with `frame_rate_cap.ADDRESS=off` is a keeper card on Proxmox:

- `activate` sets the type and cap on every usable VF of the card, and `vm attach` sets both on the VF it adds.
- When the VM stops, Proxmox clears the type and cap. The cap keeper watches `/run/qemu-server` through `geforce-sriov-retype.path` and runs `geforce-sriov retype` without a VF address to restore both.
- At the next start, Proxmox finds the type already set and leaves the cap in place.
- The VFs hold their type's video memory while their VMs are stopped.

See [Frame-rate cap](configuration.md#frame-rate-cap) for the setting.

Proxmox's own `pve-nvidia-sriov@` unit runs NVIDIA's `sriov-manage` at boot, before `activate` sets the VF count. If it is enabled, `check`, `status` and `setup` say so and print the command that turns it off. geforce-sriov does not change that unit.

### Choosing a vGPU type

A vGPU type, also called a profile, sets the size of the vGPU a VM gets, for example RTXA6000-4Q with 4096 MiB. By default every VF of a GPU gets the same type, the GPU's default type: the largest type that lets all of its VFs run at the same time. With [mixed sizes](configuration.md#mixed-sizes), each VF of one GPU can have its own type. See [The default type](configuration.md#the-default-type) for the default of each GPU.

To choose another type:

1. Stop the VMs that use the GPU's VFs.
2. Run `sudo geforce-sriov setup`, choose Customize and answer "How much video memory should each VM get (vGPU type)?". Setup lists the types each GPU offers. Without questions, `sudo geforce-sriov setup --type ADDRESS=N` sets the type of one GPU, and `--type N` the type of every selected GPU when they are all of one generation.
3. On Proxmox, update the `mdev=` field in each existing attachment to the new type before you start the VM. Proxmox uses the type that field names.

Setup saves the type in `/etc/geforce-sriov/config` (`type.ADDRESS=N`) and applies it with `activate`, without a reboot. For libvirt and plain QEMU, activation updates the VFs the VM names. On a Proxmox keeper card, activation updates all usable VFs. The boot unit, `setup`, `activate`, `check` and `vm attach` use the setting from then on.

The vGPUs you run at once must fit in the GPU's video memory together. A VF count that you set above what fits is refused. See [Choosing a vGPU type](configuration.md#choosing-a-vgpu-type) for the rule and per-GPU settings.

## Guests

```mermaid
flowchart TD
    A[Attach VF and the guest tools disc] --> B[Run host check]
    B --> C[Start VM]
    C --> D[Run the guest tools once]
    D --> E[Restart the VM when told]
    E --> F[License the guest]
    F --> G[Verify the NVIDIA device]
```

Each guest needs NVIDIA's vGPU guest driver. A regular GeForce or Data Center driver does not work. geforce-sriov does not change the kernel driver of the guest.

The [guest tools](#guest-tools) disc that `setup` builds on your host carries NVIDIA's Linux and Windows guest drivers from the NVIDIA vGPU software download, and the tools install the driver from it. The tools look for NVIDIA's guest driver only on the disc. With the release disc, which carries no NVIDIA driver, install the driver yourself before you run the tools. On Linux, install NVIDIA's proprietary kernel module:

```sh
sh NVIDIA-Linux-x86_64-<version>-grid.run --dkms --kernel-module-type=proprietary
```

NVIDIA's installer otherwise picks its open kernel module, which cannot work with this host. The guest log then shows `RmInitAdapter failed! (0x22:0x65:776)`.

Every GPU uses the same guest drivers: Linux 580.x and Windows 580.x to 582.x. Use the guest drivers from the same NVIDIA vGPU software release as the host driver. For example, Linux 580.159.03 and Windows 582.53 go with host driver 580.159.01. When `setup` ends, it prints these versions under `Guest drivers (every GPU):`. See [Supported versions](getting-started.md#supported-versions) for the recommended versions.

You license each guest with your own NVIDIA license. See [License the guest](getting-started.md#license-the-guest).

OpenGL programs in a guest run without the pauses of about 300 ms that NVIDIA's host plugin otherwise causes, because `install` applies the OpenGL change `plugin-gr-caps` to the plugin copy on the host. See [What install does](driver-patch.md#what-install-does).

Every guest driver needs the setting `RMSetVgpuGspPluginOffloadMode=0`, and a Blackwell guest also needs `Rm4598628=0xbf5ae9c6`. The [guest tools](#guest-tools) set both:

| Guest | Where it goes | Without it |
|---|---|---|
| Linux | A file in `/etc/modprobe.d/` | The guest driver fails `RmInitAdapter` in a loop |
| Windows | The adapter's display class key and `HKLM\SYSTEM\CurrentControlSet\Services\nvlddmkm` | The device shows Code 43 |

### Linux guest

1. Mount the guest tools disc and run the tools as root:

   ```sh
   sudo mount -o ro /dev/sr0 /mnt
   sudo sh /mnt/linux/install.sh
   ```

   The tools ask before each step. Answer `y`, `n` or `a`. They install NVIDIA's driver from the disc after one question that lists any missing packages that NVIDIA's installer needs: a C compiler, make, the running kernel's headers, dkms, the 32-bit C library and python3. They install those packages with apt, dnf, zypper or pacman. They then write the setting and patch the driver files.
2. Restart the VM when the summary says so.
3. Check with `nvidia-smi`. It lists the vGPU by its type name, for example an RTXA6000 type on an Ampere GPU and an RTX6000-Ada type on an Ada GPU.

`install.sh --yes` asks nothing and prints the same text as a log. It installs the driver on the disc and the missing prerequisites, and stops a running desktop for NVIDIA's installer. It never runs an installer found elsewhere. `--existing=patch` or `--existing=replace` chooses what happens to an installed driver. The exit code is 0 done, 1 failed, 2 wrong usage, 3 driver version not supported, or the exit code of NVIDIA's installer when it fails. A second run changes nothing.

To check the setting, read `/proc/driver/nvidia/params`: its `RegistryDwords` line shows the value. `sh /mnt/linux/driver-files.sh status` shows `original` or `replaced` for each file.

To undo, run `sudo sh /mnt/linux/uninstall.sh`, with `--yes` for no questions and `--keep-driver` to keep NVIDIA's driver. It puts the saved files back, removes the modprobe file and rebuilds the initramfs, then removes NVIDIA's driver unless you keep it.

Notes for a Linux guest:

- **The desktop.** NVIDIA's installer cannot run while the desktop runs. The tools stop it after one question and start it again afterwards. Run them from a text console (Ctrl+Alt+F3) or over ssh, because a terminal inside the desktop closes with it. The tools say so and change nothing when they run there.
- **32-bit libraries.** Install the 32-bit C library before NVIDIA's installer runs, which the tools offer: `libc6:i386` on Debian and Ubuntu, `glibc.i686` on Fedora and RHEL, `glibc-32bit` on openSUSE, `lib32-glibc` on Arch Linux. NVIDIA's installer then puts its 32-bit libraries next to it. The tools pass no 32-bit option to NVIDIA's installer.
- **32-bit CUDA and OpenCL.** On Ada guests, Linux and Windows, the 32-bit libraries work once the guest tools have run. On Blackwell guests, Linux and Windows, NVIDIA's 32-bit CUDA library finds no GPU (`cuInit` returns 100) and its 32-bit OpenCL library offers no platform. On the Linux guest, the same happens with NVIDIA's unchanged files. Use 64-bit programs there.
- **`nouveau`.** When the `nouveau` driver is in use, NVIDIA's installer turns it off for the next start and stops. The tools rebuild the initramfs and ask you to restart the VM and run them again.
- **Kernel updates.** With `dkms` installed before NVIDIA's installer, which the tools do, a kernel update rebuilds NVIDIA's kernel module. Without it, run the guest tools again after a kernel update: they see that the module is missing for the running kernel and install the driver again.
- **Guest kernel.** NVIDIA's Linux guest driver 580.159.03 (vGPU software 19.5) builds on guest kernels 4.15 to 7.0. Linux 7.1 removed a kernel header that it includes, so on 7.1 and later NVIDIA's installer stops with `linux/of_gpio.h: No such file or directory`, and the tools say to use an older kernel. On a rolling distribution such as Fedora or Arch Linux, start the guest with a kernel of 7.0 or older, for example the LTS kernel. `uname -r` shows the running kernel.
- **pahole.sh.** NVIDIA's .run guest driver installs `/usr/src/nvidia-<version>/pahole.sh` without its execute bit. On guest kernels whose headers build module BTF (6.12 and newer, for example Debian bookworm-backports and Debian 13), a kernel update then fails NVIDIA's DKMS rebuild with `pahole.sh: Permission denied`. The kernel package stays half configured (`dpkg -l` shows `iF`). The guest tools of this version set the bit when they run. To repair a guest that is already stuck, run as root `chmod +x /usr/src/nvidia-<version>/pahole.sh && dpkg --configure -a`. A newer pahole does not help.
- **The open kernel module.** NVIDIA's open kernel module cannot work with this host, so the tools install NVIDIA's proprietary kernel module. When they find the open module installed, replace is the default, also with `--yes`. Without a driver on the disc, or with patch, they stop with exit code 1 and change nothing.
- **The X desktop libraries.** When a library that NVIDIA's X driver (`nvidia_drv.so`) loads is not installed, for example `libcrypto.so.3` of OpenSSL 3, the tools patch the X driver all the same and the summary names the library. Install it with your package manager.
- **Wayland apps render in software.** The vGPU guest has no DRM device, so Wayland clients in a Linux guest fall back to Mesa's software renderer. X11 programs use the vGPU.
- **Other settings files.** `install.sh` warns when another file in `/etc/modprobe.d/` also sets `NVreg_RegistryDwords`, because that file can override the setting. Keep one such line for the `nvidia` module.

### Windows guest

1. Open the guest tools CD drive and double-click `install.cmd`. It asks for administrator rights.
2. Answer each question with `y`, `n` or `a`. The tool says what a step changes and what stops working if you skip it. It installs NVIDIA's driver from the disc, writes the setting, patches the driver file, turns off Fast Startup when the VM has hibernation and blocks driver installs for the NVIDIA vGPU device.
3. Restart Windows when the summary says so.
4. Check the adapter in Device Manager or with `Get-PnpDevice`. A working vGPU has the status OK.

`install.cmd /yes` asks nothing, does not pause and returns the result as its exit code: 0 done, 1 failed, 2 wrong usage, 3 driver version not supported, or the exit code of NVIDIA's installer when it fails. An unknown option prints the usage line and returns 2. It installs the driver on the disc. It does not ask for elevation, so run it from an administrator prompt. `/existing:patch` or `/existing:replace` chooses what happens to an installed driver. A second run changes nothing.

To check the setting, run this in an administrator PowerShell from the CD drive:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File windows\driver-setting.ps1 status
```

Every NVIDIA adapter shows `status=OK` and `class=0`, and the last line shows `nvlddmkm=0`.

To undo, run `uninstall.cmd`, or `install.cmd /uninstall` with `/yes` for no questions and `/keepdriver` to keep NVIDIA's driver. It lifts the block on driver installs for the vGPU device and puts the saved originals back. It offers to remove the driver setting, after which the adapter shows Code 43. It turns hibernation and Fast Startup on again when the tools turned them off, and it removes NVIDIA's driver unless you keep it.

**A new PCI layout.** Windows creates a new device, with a new display class key, when the VM's PCI layout changes. Any of these changes the layout:

- another VF or another GPU;
- another attach form;
- a change to other hardware that moves the vGPU to another slot, for example turning the Proxmox VE Display option on or off, which moves the vGPU's root port.

A new device shows Code 43 until the tools run again, so run `install.cmd` from the guest tools CD after such a change. The tools write the setting into the class key of every NVIDIA display device Windows knows, also of devices that are not present, so a VM that goes back to an earlier slot keeps working. When the tools' block on driver installs keeps the new device without a driver, `install.cmd` lifts the block and has Windows scan for devices (`pnputil /scan-devices`), so that it installs the driver from its store. It then sets the block again. If Code 43 remains with the setting in both keys, remove the display adapter in Device Manager (show hidden devices) or with `pnputil /remove-device`, then restart the guest. See [Symptoms](recovery.md#symptoms).

**Driver installs for the vGPU device.** Windows Update can replace NVIDIA's guest driver with another build, which undoes the tools' changes (Code 43, or the patched file gone). The tools therefore block driver installs for the NVIDIA vGPU device only, with Microsoft's device installation restriction by hardware ID: the Group Policy "Prevent installation of devices that match any of these device IDs".

- They write `DenyDeviceIDs` = 1 and `DenyDeviceIDsRetroactive` = 0 under `HKLM\SOFTWARE\Policies\Microsoft\Windows\DeviceInstall\Restrictions`, and the device's hardware IDs, most specific first, under its `DenyDeviceIDs` subkey.
- The installed driver stays, and other devices are not affected. Microsoft documents this policy for Windows Pro, Enterprise and Education.
- The tools ask, and Enter is yes. `install.cmd /yes` applies it and `/allowdriverupdates` leaves it out.
- The tools lift the block themselves before they install or replace the driver, and set it again afterwards.
- To turn it off, run `install.cmd /allowdriverupdates` or `uninstall.cmd`. Both remove only what the tools added, which they record in `%ProgramData%\geforce-sriov\driver-install-block`.

Other notes for a Windows guest:

- With an emulated display present, a streaming app such as Sunshine may capture the wrong display. Set Display to none (`vga: none` on Proxmox VE), or point the app at the NVIDIA display.
- A D3D11 test that does not name the NVIDIA adapter can pass on the Microsoft Basic Render Driver, so it does not verify the vGPU.
- NVWMI, NVIDIA's WMI provider, is intermittent in Windows guests. It returns the vGPU in some boots and no instances in others. NVIDIA's original files show the same, and the cause is unknown.

## Guest tools

The guest tools are one ISO image, `geforce-sriov-guest-tools-<version>.iso`, with the volume label `GSRIOV_TOOLS`.

- The release tarball carries it, and `install` installs it with the package. That disc carries no NVIDIA software.
- When you give `setup` NVIDIA's vGPU software download for Linux KVM, `setup` builds the ISO of the same name on this host. It holds the installed guest tools and NVIDIA's guest drivers, the Linux `.run` and the Windows `.exe` as NVIDIA ships them, in the disc's `nvidia` folder with their SHA-256 sums in `nvidia/MANIFEST`. The drivers come only from your own download, and the disc stays on this host.
- Building it needs `genisoimage`, which every Proxmox VE host has, or `xorriso`. Without either, `setup` places the release ISO and names the package.
- A later `setup` run builds the disc again only when a driver or the guest tools changed. A VM that holds the disc sees a new one after its next start, or after `sudo geforce-sriov vm guest-tools VM`.

Each guest OS has one command. See [Linux guest](#linux-guest) and [Windows guest](#windows-guest) for the steps.

### What the guest tools change

The tools run once and leave nothing running in the guest: they install no service, scheduled task, timer, udev rule or startup entry. Run them again after:

- a reinstall or update of NVIDIA's guest driver;
- on Windows, a change of the VM's PCI layout;
- on Linux, a kernel update when `dkms` was not installed with the driver.

The tools make these changes, and each is a step that you can accept or skip:

1. **NVIDIA's guest driver.** The tools take NVIDIA's installer only from the disc's `nvidia` folder, when its SHA-256 matches `nvidia/MANIFEST` on the disc. They never download it. A disc without a driver, such as the release disc, needs NVIDIA's guest driver installed first. The tools then patch the installed driver.
   - No NVIDIA driver installed: they ask `Install NVIDIA's guest driver <version> from this disc now? [Y/n]` and run it with `--silent --kernel-module-type=proprietary` (Linux) or `-s -n` (Windows). On Linux they first install the missing prerequisites and stop a running desktop, each after one question. If the installer fails, the tools stop with its exit code.
   - An NVIDIA driver installed, and a driver on the disc: one question, `[r]` replace, `[p]` patch or `[s]` skip. There is no question when the versions are equal and the files are already patched. `--existing=patch|replace` (Linux) and `/existing:patch|replace` (Windows) choose without a question.
     - Replace puts the saved original files back, removes the installed driver and installs the one on the disc. It is the default when the versions differ. On Linux it is also the default when NVIDIA's kernel module is not built for the running kernel or is NVIDIA's open kernel module. On Linux, replace removes a driver that a `.deb` or `.rpm` package installed with the package manager.
     - Patch changes the installed driver's files and is the default when the versions are equal. On Linux the tools neither patch nor skip a driver with NVIDIA's open kernel module, and stop with exit code 1.
     - Skip leaves the installed driver as it is.
2. **The driver setting.** It is `RMSetVgpuGspPluginOffloadMode=0`, because this host runs NVIDIA's driver with its resource manager on the host CPU. A Blackwell guest also gets `Rm4598628=0xbf5ae9c6`. The tools recognize a Blackwell vGPU by the device ID the host presents for it: `10de:2bb5` in sysfs on Linux, `PCI\VEN_10DE&DEV_2BB5` on Windows.
   - On Linux, the setting is one line for the `nvidia` module in `/etc/modprobe.d/nvidia-vgpu-guest.conf`, and the tools rebuild the initramfs (`update-initramfs`, `dracut` or `mkinitcpio`).
   - On Windows, it is a DWORD in `HKLM\SYSTEM\CurrentControlSet\Services\nvlddmkm` and in the display class key of every NVIDIA display device Windows knows, present or not. The Blackwell value goes in the same keys. The tools then restart the present adapters.
3. **Small adjustments to NVIDIA user-space files,** so that the guest works with this host type. The tools change a few bytes of each file at a place that they find by its code, and save the original first. One question covers all the files. The files are:
   - Linux: `nvidia-gridd`, `libcuda.so.<version>`, `libnvidia-opencl.so.<version>` and NVIDIA's X driver `nvidia_drv.so`. The tools change both the 64-bit and the 32-bit libraries when they are installed. They skip the X driver on a guest without X.
   - Windows: `nvxdapix.dll`.
4. **Fast Startup off (Windows).** When hibernation and Fast Startup are both on, the tools run `powercfg /h off` once, which turns off Fast Startup and hibernation, and the summary names it. The Proxmox VE wiki lists Fast Startup as a known issue: after a Fast Startup shutdown, the next start fails with a blue screen and the vGPU is disabled. The tools record the change, and uninstall turns hibernation on again with `powercfg /h on`. When either is off, as on many Proxmox VMs, Fast Startup cannot act, and the tools leave this step out.
5. **Driver installs for the vGPU device blocked (Windows).** After the driver is installed, the tools ask `Block driver installs for the NVIDIA vGPU device? [Y/n]`, so that Windows Update cannot replace NVIDIA's guest driver. `/yes` applies it and `/allowdriverupdates` leaves it out. See [Windows guest](#windows-guest) for how the block works. Linux guests need no such step: no package manager updates a driver from NVIDIA's `.run` installer.

The file step is all or nothing:

- Before any change, the tools check every file of the installed driver against the rows for its version: the 58x version check and an exact match of each pattern.
- When a file does not match, they name each such file with the reason, change nothing, not even the setting, and exit with code 1.
- A driver version that has no row stops the file step with exit code 3, after the setting step.
- The tools then patch every file into a temporary copy. If one file cannot be replaced, they put back every file that the run replaced and exit with a code that is not 0.

The guest kernel driver is not modified: NVIDIA's driver is installed as NVIDIA ships it.

**Uninstall.** `uninstall.sh` and `uninstall.cmd` ask `Remove NVIDIA's guest driver too? [Y/n]`. Yes removes the driver, also one you installed yourself. No keeps it as NVIDIA shipped it, and the GPU stops working in this VM until you run the tools again. They put the saved original files back and remove the driver setting (asked). Then they remove NVIDIA's driver: on Linux with `nvidia-uninstall`, or with the package manager for a driver from a package, and on Windows with NVIDIA's uninstaller, or with `pnputil /delete-driver` when its entry is missing. Unattended (`--yes`, `/yes`), they remove the driver unless `--keep-driver` or `/keepdriver` is given. On Windows they turn hibernation on again only when they turned it off.

### Getting the ISO into the VM

`install` and `setup` copy the ISO of the release tarball to `<prefix>/share/geforce-sriov/`, check it against a SHA-256 sum that ships with geforce-sriov, and place it on the host. On Proxmox VE the ISO goes to the ISO storage that `guest_tools_storage` names (default `local`). On other hosts it goes to `/var/lib/geforce-sriov/guest-tools/`.

- `vm attach` inserts the ISO into the VM's CD drive in the same digest-checked step as the VF and puts the Proxmox boot order back. It ends with the check verdict and `Next: sudo geforce-sriov check && qm start VM`, then: run the guest tools from the CD drive. Pass `--no-guest-tools` to skip the CD. With `guest_tools=off` it does not insert the ISO. `vm detach` ejects it again, restores the boot order and changes no other drive. The emptied CD drive stays in the VM definition.
- `sudo geforce-sriov vm guest-tools VM` inserts it into any VM, and `--detach` ejects it. On Proxmox VE it uses an empty CD drive or one that holds the ISO, and otherwise adds a drive. It never replaces another ISO, and it saves a copy of the VM definition first.
- A new drive on a running VM appears only after you stop the VM and start it again. A restart inside the guest is not enough.
- On libvirt and plain QEMU, `vm guest-tools` prints the path of the ISO and the command that attaches it.
- `--guest-tools=off` on `setup` keeps the ISO off the host and saves `guest_tools=off`. See [Configuration file](configuration.md#configuration-file).
- A missing ISO, a failed copy or an unusable storage is a warning, and the host install still succeeds. `sudo geforce-sriov install --guest-tools-iso FILE` places another copy of the ISO. A file with another sum is refused before anything is written.
- `uninstall` ejects the ISO from every Proxmox VE drive that holds it, then deletes the file. For a libvirt domain that names the ISO, it prints the `virsh change-media` command that ejects it.
