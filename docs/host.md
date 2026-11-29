# Host options

This page covers the optional host features, the NVIDIA GPUs that are not selected for vGPU, and what to do after a kernel update.

## Contents

- [What the host can do while VMs run](#what-the-host-can-do-while-vms-run)
- [Inputs for the host features](#inputs-for-the-host-features)
- [Boot display GPU](#boot-display-gpu)
- [NVIDIA's Linux driver package and its license](#nvidias-linux-driver-package-and-its-license)
- [Host desktop](#host-desktop)
- [Host CUDA](#host-cuda)
  - [Host CUDA in a container](#host-cuda-in-a-container)
- [NVIDIA GPUs that are not selected](#nvidia-gpus-that-are-not-selected)
- [After a kernel update](#after-a-kernel-update)

## What the host can do while VMs run

With PCIe passthrough, a GPU belongs to one VM and the host cannot use it while that VM runs. With SR-IOV, the host and several VMs share the same card. While VMs run on the card, the host can use it for:

- its console and its desktop, including Vulkan programs;
- CUDA programs;
- NVENC and NVDEC through host CUDA: H.264 and HEVC encode and decode on Ada and Blackwell, and AV1 encode and decode on Blackwell.

Each of these is optional, off by default and has its own section below. NVIDIA does not officially support a host display or host CUDA on a vGPU card.

| Host feature | Section | Extra input |
|---|---|---|
| Console on the boot display GPU | [Boot display GPU](#boot-display-gpu) | Linux driver package and NVIDIA's public kernel module source |
| Desktop drawn by the GPU | [Host desktop](#host-desktop) | Linux driver package |
| CUDA programs, NVENC and NVDEC on the host | [Host CUDA](#host-cuda) | Linux driver package |

## Inputs for the host features

The vGPU host driver is the only input every install needs. The three features above use two more inputs. `setup` takes the host driver and the Linux driver package from NVIDIA's vGPU software download for Linux KVM. It asks only whether it may download the public kernel module source when the host console needs it. See [What to download](getting-started.md#what-to-download) for the download.

| Input | Version | Needed for |
|---|---|---|
| Linux driver package | 580.159.03 | Host CUDA, the host desktop and the host console |
| Public kernel module source | tag 580.159.03 | The host console, when a selected GPU takes the display modules |

**Linux driver package.** This is NVIDIA's Linux driver 580.159.03 as a `.run` file. `setup` takes `NVIDIA-Linux-x86_64-580.159.03-grid.run` from the vGPU software download. The same file is the Linux guest driver that `setup` puts on the guest tools disc.

The package supplies the CUDA libraries for host CUDA and the graphics libraries for the host desktop. It also supplies the source files that the host console adds to NVIDIA's kernel source.
The version is read from the package, not from the file name.
A file whose name states 580.159.03 but whose SHA-256 is not a recorded one is refused.
The package has its own license. See [NVIDIA's Linux driver package and its license](#nvidias-linux-driver-package-and-its-license).

**Public kernel module source.** This is [open-gpu-kernel-modules](https://github.com/NVIDIA/open-gpu-kernel-modules), tag [580.159.03](https://github.com/NVIDIA/open-gpu-kernel-modules/archive/refs/tags/580.159.03.tar.gz). It supplies `nvidia-modeset` and `nvidia-drm` for the host console, and nothing else.

You give it with `--nvkms-source PATH`, or `setup` downloads it and checks it against its recorded SHA-256. `setup` never downloads NVIDIA's vGPU software. `--download=off` turns the download of the public kernel module source off. Without a terminal, `setup` downloads only with `--download=on`.

<a id="boot-display-card"></a>
## Boot display GPU

The boot display GPU is the card that shows the firmware startup screen and the Linux text console.
It is often the only NVIDIA card. A server with BMC graphics usually uses that instead.
To check a card, run `cat /sys/bus/pci/devices/0000:01:00.0/boot_vga`. A value of `1` means boot display. `lspci | grep -i nvidia` lists the addresses.

You select a boot display GPU like any other card.
The host display is off by default on every selected GPU, the boot display GPU included, as on NVIDIA's vGPU host. See [The host display and NVIDIA's defaults](#the-host-display-and-nvidias-defaults) for why.
All other VM and guest steps stay the same.

### With the host display off

This is the default.
The plan of `setup` shows a "Host screen" warning for a selected boot display GPU before you confirm. `install --dry-run` and `status` show it too. It says what the monitor shows, how to reach the host and how to turn the display on.

- The firmware logo, the kernel messages and the text console appear as before, until geforce-sriov takes the GPU at startup.
- Then the monitor goes dark or stays on the startup text.
- When activation removes and rescans the card, `activate` first releases the firmware framebuffer. The monitor then stays dark until the next boot.
- Just before that release, `activate` writes a short note to the screen: the GPU now runs VMs, how to reach the host and how to turn the display on. A screen that keeps its last image shows that note.
- The host keeps running. Reach this host over SSH. On Proxmox VE, you can also use the Proxmox VE web interface (`https://<this host's address>:8006`).
- The boot menu and the early console still show at each boot, so `geforce_sriov.skip` on the kernel command line still works. See [First boot](getting-started.md#first-boot) for the switch.

A display manager that runs on that screen holds the card, so activation needs it stopped. See [Display clients](#display-clients).

### With the host display on

Run `sudo geforce-sriov setup --display=boot-gpu` to show the host console on the boot display GPU. In Customize, the same choice is the question "Show the host console on this GPU's monitor?".
`setup` then builds what the host console needs, and `activate` hands the console over in the same run. No manual step follows.

The display modules are NVIDIA's `nvidia-modeset` and `nvidia-drm`. Their build needs the Linux driver package and NVIDIA's public kernel module source. See [Inputs for the host features](#inputs-for-the-host-features).

While `activate` runs on the boot display GPU, the monitor can go dark for a short time.
SSH and the journal keep working, so you can run `setup` over SSH.
Stopping the display manager ends the running desktop session, so save your work first.
If the monitor stays dark after a failed activation, see [The screen goes blank](recovery.md#the-console-of-the-boot-display-gpu).

Turning the host display on or off with the boot display GPU selected builds NVIDIA's modules again. Then power the machine off and on, not a reboot. `setup`'s plan says so.

Changing the VF count of a GPU that has VFs needs a reboot. Activation never disables VFs while the host runs, so `activate` refuses and says why, and the boot activation applies the new count at the next boot. `setup` says that the new count needs a reboot.

### The host display and NVIDIA's defaults

NVIDIA's vGPU host driver runs a vGPU card without a display.
geforce-sriov does the same by default: the host console and the host desktop are off on every selected GPU, the boot display GPU included.

You can turn the host display on for the boot display GPU with `display=boot-gpu`. The console and the desktop run on the boot GPU only. NVIDIA's display module hangs the host GPU setup when it takes a GPU that is not the boot display, so no setting gives one to another GPU.

The host console and the host desktop on a selected card are a geforce-sriov addition. NVIDIA does not officially support a host display on a vGPU card. What changes with it:

- The host display uses video memory on the GPU, so the largest vGPU types can fail to start while it runs. See [After install](#after-install).
- On an Ada card, the host display changes where VMs take their video memory from. Turning it on or off for that card builds NVIDIA's driver again. See [VM video memory](ada.md#vm-video-memory).
- On an Ada or Ampere boot display GPU, the host display needs one change to NVIDIA's driver, the display change. With NVIDIA's vGPU host setting, an Ada card's display never starts. The change keeps one display-engine setting in the state NVIDIA's driver uses on a host without vGPU. The build carries it only while the host display is on for such a card. A Blackwell card shows the host display with NVIDIA's own setting and gets no such change. See [The display change](driver-patch.md#the-display-change).
- Equal share and fixed share do not run on the GPU that shows the host display. See [Host desktop](#host-desktop).

The plan of `setup` shows a note whenever a selected GPU has the host display, before you confirm.

The `display` key takes `boot-gpu` or `off`. Any other value is refused with `line N: display must be boot-gpu or off`, including the `auto` and `on` of older versions. Edit the line to `display=boot-gpu` or `display=off`.

To turn the host display off:

- Run `sudo geforce-sriov setup --host-desktop=off` to keep the console and draw the desktop on the CPU. See [Host desktop](#host-desktop).
- Run `sudo geforce-sriov setup --display=off` to turn off both the console and the desktop on every selected GPU. See [With the host display off](#with-the-host-display-off) for what the monitor then shows.

### What activation does

The console that the firmware set up draws into a memory region of the card, one of its BARs. Activation removes and rescans the card, which can move that region.
`activate` therefore hands the firmware framebuffer to NVIDIA's display modules, `nvidia-modeset` and `nvidia-drm`, before it removes the card. The display modules then drive the console.
The boot display GPU has them when its host display is on (`display=boot-gpu`).
With the host display off, `activate` releases the firmware framebuffer before it removes the boot display GPU, and loads no display module. The monitor then stays dark until the next boot.

Another selected GPU never has the display modules, on every generation.

KMS (kernel mode setting) lets the display driver set the screen mode. With `display=boot-gpu`, `nvidia-modeset` and `nvidia-drm` both load with `gpu_allow` naming the boot display GPU only. `nvidia-drm` then gives KMS to that GPU only. `nvidia-modeset` refuses to open any other GPU for every program that asks it, the display server included. The other selected cards serve VMs only.
A host desktop on a card is drawn by it when `host_desktop` is on and the display server runs on that card. See [Host desktop](#host-desktop).
A monitor on a selected GPU that is not the boot display shows no host screen once activation takes the GPU.

Activation with the host display on needs a build of NVIDIA's module with the display modules:

- `install` builds them when the boot display GPU is selected and `display` is `boot-gpu`.
- With a build that has no display modules, `activate` stops before it releases the card.
  It reports that the boot display GPU has no display modules in the installed build and names the commands that fix it, usually `sudo geforce-sriov rebuild`, followed by a power cycle.

See [The boot display GPU](technical-reference.md#the-boot-display-gpu) for every step of the handoff.

### Display clients

A running display manager and other display clients hold the card, and activation needs them gone.
`status` lists them.
The boot unit does not stop a display manager.
Stop it by hand, or run `sudo geforce-sriov activate --stop-display-manager` after boot. Activation then starts the display manager again afterwards.
Run by hand on a terminal, `activate` asks before it stops the display manager, and a yes is the same as `--stop-display-manager`. Without a terminal, give the option. When the answer is no, the refusal names `--stop-display-manager`. `setup` also asks before it stops the display manager.
When every selected GPU is already active, a frame-rate cap change does not need the display manager stopped: `activate` writes only the VF settings, and `setup` does not ask. See [Frame-rate cap](configuration.md#frame-rate-cap).

NVIDIA's installer, which `install` and `setup` run for the host driver package, must not run beside a graphical session that uses an NVIDIA GPU.
`install` refuses only then, and `setup` asks to stop the display manager only then. See [NVIDIA's host driver package](technical-reference.md#nvidias-host-driver-package) for the exact rule.
These do not cause a refusal, and nothing is stopped for them:

- a desktop on an iGPU or a server BMC;
- a display manager whose login screen has closed;
- plymouth, NVIDIA's daemons, CUDA programs and VMs.

### If something goes wrong

- `activate` refuses or fails: read the message and [Symptoms](recovery.md#symptoms).
  Let `geforce-sriov` bind and unbind your selected cards. A manual rebind or a PCI rescan can leave a card in a state that only a power cycle clears. See [The screen goes blank](recovery.md#the-console-of-the-boot-display-gpu).
- A card does not come back, or the host cannot be reached: follow [the one rule](recovery.md#the-one-rule) (cold power cycle).
- `nvidia-vgpud` refuses to start, or `modprobe nvidia` loads nothing: see [Symptoms](recovery.md#symptoms).

## NVIDIA's Linux driver package and its license

NVIDIA's Linux driver package has its own license, the one that came with your copy of the package.

- geforce-sriov ships and redistributes **no** file from this package. `setup` takes it from your NVIDIA vGPU software download.
- `install` copies the files it needs, unmodified, from your copy onto your own host, for your own use. The libraries and programs go where NVIDIA's installer puts them, and the build inputs go into geforce-sriov's own folders.
- `install` does **not** accept that license for you. Following it is your responsibility.
- NVIDIA's licenses limit where and how the software may be used. Check that your use is within the license of your package.

This applies to the host console, [Host desktop](#host-desktop) and [Host CUDA](#host-cuda).
It is not legal advice.

## Host desktop

With the host console, the console of the boot display GPU is shown through NVIDIA's display modules. See [Boot display GPU](#boot-display-gpu). NVIDIA does not officially support a host desktop on a vGPU card.
Without NVIDIA's graphics libraries, the CPU draws the desktop of the host.
The host desktop feature installs those libraries, so the GPU draws it.
X11 and Wayland desktops both run. See [X11 and Wayland](#x11-and-wayland).

The desktop runs on a GPU only while that GPU uses the best-effort scheduler, NVIDIA's default. Under equal share or fixed share, NVIDIA's scheduler serves only the VMs of the GPU, and the display server on the host cannot draw on it. `setup` therefore refuses equal share and fixed share on the GPU that shows the host display, and `install`, `activate` and `check` refuse it in a config written by hand. See [Choosing the vGPU scheduler](configuration.md#choosing-the-vgpu-scheduler).

```mermaid
flowchart LR
    subgraph BD["Boot display GPU"]
        CON["Console (display modules)"]
        DESK["Desktop (host_desktop)"]
        VFA["VFs for VMs"]
    end
    subgraph VC["Other selected cards"]
        VFB["VFs for VMs"]
    end
    X["Display server and window manager"] --> DESK
    X -.->|"may open the device node; no memory, no display"| VC
```

You need:

- the host console in effect: a selected GPU is the boot display and `display` is `boot-gpu`. The host display is off by default, so turn it on first. See [With the host display on](#with-the-host-display-on).
- the Linux driver package, which `setup` takes from the vGPU software download;
- no other NVIDIA graphics driver on the host.

The setting is `host_desktop=on|off`, default `off`. The option is `--host-desktop=on|off`, an advanced option that `geforce-sriov --help-all` lists. When the host console is on, Customize asks whether the GPU draws the host desktop. A no to "Show the host console on this GPU's monitor?" turns the host desktop off too.

- `on` needs `display=boot-gpu`. A config file with `host_desktop=on` and `display=off` is refused, and so is `--host-desktop=on` without `--display=boot-gpu`.
- With `on`, `install` installs the libraries when a selected GPU is the boot display. Otherwise it skips them and says so.
- `on` means required: with a selected boot display GPU, the host checks treat missing libraries as a failure.
- Any other value is refused with `line N: host_desktop must be on or off`, including the `auto` of older versions. Edit the line to `host_desktop=on` or `host_desktop=off`.

To change it, run `sudo ./geforce-sriov setup --host-desktop=on|off` in the source folder. It needs no rebuild and no reboot.

### What install adds

`install` puts NVIDIA's files where NVIDIA's installer puts them. On Debian and Proxmox VE:

- NVIDIA's libraries for X, EGL, GBM and Vulkan in the 64-bit library folder, `/usr/lib/x86_64-linux-gnu`.
- The other libraries that NVIDIA's installer installs by default for the desktop, when the Linux driver package has them: the Vulkan present layer, NvFBC, NGX, NVAPI, the Vulkan SC driver and the libraries of the `nvidia-settings` interface. NVIDIA's VDPAU driver goes in the `vdpau` folder of the library folder. See [The host desktop](technical-reference.md#the-host-desktop) for the list.
  NVIDIA's opt-in Smooth Motion layer in the Vulkan present layer (`NVPRESENT_ENABLE_SMOOTH_MOTION=1`) links against `libcuda.so.1`, so it needs host CUDA. Without host CUDA, `install` says so in one line. The host desktop does not use the layer.
- The 32-bit files of the same libraries in `/usr/lib/i386-linux-gnu`, or else in `/usr/lib32`. A host with neither folder gets no 32-bit files, and `install` says so, as NVIDIA's installer does.
- The X driver and NVIDIA's GLX module in `/usr/lib/xorg/modules/drivers` and `/usr/lib/xorg/modules/extensions`.
- NVIDIA's programs `nvidia-settings`, `nvidia-xconfig` and `nvidia-ngx-updater` in `/usr/bin`, with their manual pages, a menu entry and an icon.
- Small files that say where the libraries are:
  - the EGL vendor file in `/usr/share/glvnd/egl_vendor.d` and the EGL platform files in `/usr/share/egl/egl_external_platform.d`
  - the Vulkan ICD file, the Vulkan layer file and the Vulkan SC ICD file in `/etc/vulkan` and `/etc/vulkansc`
  - NVIDIA's application profiles in `/usr/share/nvidia`
  - one link, `nvidia-drm_gbm.so`, in the `gbm` folder of the library folder
- `/usr/share/X11/xorg.conf.d/nvidia-drm-outputclass.conf`, an X11 configuration file. It is NVIDIA's own file with one line added, `ProbeAllGpus` set to false. See [X11 and Wayland](#x11-and-wayland).

These are left out:

- NVML and `nvidia-smi`, which belong to the vGPU host driver.
- libglvnd and the OpenCL loader, which belong to the distribution.
- Every file that NVIDIA's vGPU host package installed itself, such as `nvidia-debugdump`, `nvidia-modprobe` and `nvidia-bug-report.sh`.

<a id="files-of-other-packages"></a>
A file that is already at one of these places and that geforce-sriov did not install is set aside first:

- A file of a Debian package is diverted with `dpkg-divert` to `/var/lib/geforce-sriov/diverted/`. An upgrade of that package then writes its copy there and not over NVIDIA's file.
- Any other file is moved to `/var/lib/geforce-sriov/backup/`.

`install` prints a line for each file it sets aside. `--host-desktop=off`, `--host-cuda=off` and `uninstall` put each one back.

NVIDIA's host driver refuses libraries of another version, and the Linux driver package carries 580.159.03.
The module build therefore carries a small source patch, `client_accept`. It lets the driver accept programs of exactly the version of the Linux driver package.
NVIDIA's own version check still runs and still requires the same major version.
`modinfo` shows the marker `gs_client_accept` for a build that has the patch.
See [The host desktop](technical-reference.md#the-host-desktop) for the mechanism.

### X11 and Wayland

X11 desktops run with NVIDIA's own X driver. For Wayland, the host desktop feature installs NVIDIA's EGL Wayland and GBM files.
The Wayland compositor weston runs on the boot display GPU's own monitor output through NVIDIA's DRM driver. It draws with NVIDIA's driver at the monitor's refresh rate, and Vulkan programs run under it. weston also runs as a window of the X desktop.
Wayland inside a VM is not part of the host desktop.

The output-class file sets the X11 option `ProbeAllGpus` to false, so X probes only the boot display GPU.
Xorg and the window manager may still open the device node of the other NVIDIA GPUs, but they use no memory and show no display on them.
To change the file, edit or remove it, or run `sudo ./geforce-sriov setup --host-desktop=off` in the source folder. `install` writes the file again.

### After install

1. Restart the display manager, for example `sudo systemctl restart display-manager`, or reboot. X must be restarted before it uses NVIDIA's driver. This ends the running desktop session.
2. Run `geforce-sriov status`. Its host desktop lines show:
   - the setting, on or off, and why
   - the libraries
   - whether the driver accepts them
   - whether the display server draws with NVIDIA's driver, draws in software, or is not running

When only these libraries changed, the run needs no reboot.
A reboot that an earlier run asked for still applies.

The desktop uses video memory on the boot display GPU, some hundred MiB and more with many windows. VMs on that GPU cannot have it. A VM whose type needs most of the card's memory cannot start while the desktop holds memory on that card, even when the card reports enough free memory.
Such a VM starts only while the desktop is stopped at the moment the VM starts. The desktop can start again after the VM is running. To stop the desktop, run `sudo systemctl stop display-manager`.
`setup`, `vm attach` and `check` warn with the numbers when the VMs would leave the display less memory than it needs. See [The host display's video memory](configuration.md#the-host-displays-video-memory).

### If something goes wrong

- Another NVIDIA graphics driver is on the host: `install` warns, names the file it found, and installs no graphics libraries. Remove that driver, or use `--host-desktop=off`.
- The login screen does not appear: log in on a text console or over SSH, run `sudo ./geforce-sriov setup --host-desktop=off` in the source folder, then restart the display manager.
- The libraries are of another version than the build accepts: `install` and `status` report the mismatch. Run `sudo ./geforce-sriov setup --vgpu-bundle PATH` in the source folder with the vGPU software download whose Linux driver package matches (580.159.03).
- `activate` refuses while the display manager holds a selected GPU. It stops the display manager only after a yes on a terminal or with `--stop-display-manager`, and only when activation must unload or reload the display modules. A process you started yourself that holds a selected GPU's device node also causes the refusal. These do not cause it:
  - a desktop on a GPU that is not selected;
  - a host whose selected GPUs are already active, where a frame-rate cap change is written to the VFs while the display manager runs.
- The login screen is missing after a boot, and `status` reports the activation lock: the display manager is skipped while the lock exists. This applies only when a selected card drives the host desktop. A failed activation that stopped with the card state known clears the lock and does not block the display manager. To recover:
  1. Read `journalctl -b -u geforce-sriov-activate.service -u geforce-sriov-activate-finish.service`.
  2. Fix the cause.
  3. Run `sudo geforce-sriov activate`. When it succeeds, it starts the display manager.

  A program that holds a GPU's device node at boot, such as a monitor or `nvidia-smi`, is waited for up to 15 s, and the message names its command.

### Turn it off

Run `sudo ./geforce-sriov setup --host-desktop=off` in the source folder. It removes every file `install` added for the desktop and puts back each file it set aside. It needs no rebuild and no reboot. Restart the display manager afterwards.
`uninstall` does the same.

## Host CUDA

Host CUDA lets CUDA programs run on the host itself. It also installs NVIDIA's video encoder and decoder libraries (NVENC and NVDEC). Programs such as ffmpeg load them for `h264_nvenc`, `hevc_nvenc`, `av1_nvenc`, `*_cuvid` and `-hwaccel cuda`. H.264 and HEVC encode and decode work on Ada and Blackwell, and AV1 encode and decode on Blackwell.
It is off by default. Customize asks whether to turn it on, and `--host-cuda=on|off` gives the answer without the question. NVIDIA does not officially support host CUDA on a vGPU card.
The CUDA library and the video libraries come from the Linux driver package, together with NVIDIA's OptiX and OpenCL drivers.

Host CUDA runs on a GPU only while that GPU uses the best-effort scheduler, NVIDIA's default. Under equal share or fixed share, NVIDIA's scheduler serves only the VMs of the GPU, and a CUDA program on the host cannot use it. `setup` and `check` warn for each such GPU, and host CUDA keeps working on the GPUs with best effort. When every selected GPU uses equal share or fixed share, `setup` and the config file refuse `host_cuda=on`. See [Choosing the vGPU scheduler](configuration.md#choosing-the-vgpu-scheduler).

You need the Linux driver package, which `setup` takes from the vGPU software download.
The default answer to the question is no on a first install. On an installed host it is the current setting.

The setting is `host_cuda=on|off`, default `off` in the config file. An installed host keeps its setting.
With it on, `install`:

- builds `nvidia-uvm` together with NVIDIA's module;
- installs NVIDIA's CUDA libraries, its video libraries `libnvidia-encode` (NVENC) and `libnvcuvid` (NVDEC), OptiX (`libnvoptix`, `libnvidia-rtcore`) and NVIDIA's OpenCL driver (`libnvidia-opencl`) from the Linux driver package. They go into the 64-bit library folder, `/usr/lib/x86_64-linux-gnu` on Debian and Proxmox VE, with their 32-bit files where the host has a 32-bit library folder. See [Host CUDA libraries](technical-reference.md#host-cuda-libraries) for the list;
- installs NVIDIA's programs `nvidia-cuda-mps-control`, `nvidia-cuda-mps-server` and `nvidia-persistenced` in `/usr/bin`;
- installs OptiX's data file `/usr/share/nvidia/nvoptix.bin` and the OpenCL vendor file `/etc/OpenCL/vendors/nvidia.icd`.

A file of another package at one of these places is set aside first, and put back when host CUDA is turned off. See [What install adds](#files-of-other-packages).
A CUDA library in another folder is left alone. If programs on the host load it first, `install` warns and names it. It works only if it has the version of the loaded NVIDIA driver. Otherwise remove it or move it away, then run `ldconfig`.
The module build is a driver step like any other, so the boot after it loads the new build.
Host CUDA and the host desktop share one library, `libnvidia-gpucomp`. It stays while either of them is on.
`nvidia_uvm` loads with NVIDIA's default options.

`nvidia-persistenced` is installed but not started, as NVIDIA's installer leaves it. If you enable it, stop it before you run `sudo geforce-sriov activate` by hand. At boot it starts after activation.

NVIDIA's 32-bit CUDA and OpenCL libraries find no GPU in Blackwell guests. Use 64-bit programs on a Blackwell card. See [Linux guest](vms.md#linux-guest).

On an Ada card, host CUDA changes where VMs take their video memory from. With it on, a VM takes free video memory when it starts, so a host CUDA program does not sit in the fixed slot of a stopped VM. Turning host CUDA on or off with an Ada card selected therefore builds NVIDIA's driver again before the reboot. See [VM video memory](ada.md#vm-video-memory).

Other things to know:

- A full or fragmented card refuses a VM.
- On the vGPU host driver, `nvidia-smi` lists only the vGPU processes and no host CUDA process, although the memory counts in `memory.used`.
- `activate` loads `nvidia_uvm` last, after every VF is configured. A program that holds `/dev/nvidia-uvm`, such as `nvidia-smi`, nvtop or a CUDA job, does not stop it: `nvidia_uvm` is then already loaded, and a type change finishes with status 0.
- Only an activation that has to unload the modules, to remove a GPU from NVIDIA's driver, refuses while a CUDA program holds `nvidia_uvm`. It names the process and changes nothing (status 3). Stop that program, then run `activate` again.

To turn it off, run `sudo ./geforce-sriov setup --host-cuda=off` in the source folder. This builds the module without `nvidia-uvm` and removes the CUDA and video libraries and the programs, each while it is unchanged. It also puts back each file it set aside. `uninstall` does the same.

### Host CUDA in a container

A container on the host can use host CUDA. It needs the device nodes of the card and NVIDIA's libraries of the same version inside the container.

Device nodes:

- `/dev/nvidiaN` of the card. N is the "Device Minor" in `/proc/driver/nvidia/gpus/<address>/information`, for example `/proc/driver/nvidia/gpus/0000:01:00.0/information`.
- `/dev/nvidiactl`, `/dev/nvidia-uvm` and `/dev/nvidia-uvm-tools`.
- `/dev/nvidia-modeset` for graphics, only with the host display on (`display=boot-gpu`). With the display off, the default, NVIDIA's display modules are not built or loaded and this node does not exist. A container that names it does not start.
- `/dev/nvidia0` for NVENC and NVDEC. NVIDIA's video encode and decode libraries also open `/dev/nvidia0`, so a container that uses another card needs `/dev/nvidia0` as well. Without it, CUDA works but NVENC and NVDEC fail. With it, the container can also open the card that has minor 0.

Libraries: install them inside the container with a Linux driver package of the version that `install` used, 580.159.03. `install` keeps a copy of that package in `/var/lib/geforce-sriov/inputs/`. Run the package inside the container with NVIDIA's option `--no-kernel-modules`, because the container uses the host's kernel modules. The host's module accepts programs of exactly that version. See [What install adds](#what-install-adds).

An example for a privileged Proxmox VE container (CT 200) on a card whose Device Minor is 1:

```sh
pct set 200 --dev0 /dev/nvidia1,mode=0666 --dev1 /dev/nvidiactl,mode=0666 --dev2 /dev/nvidia-uvm,mode=0666 \
  --dev3 /dev/nvidia-uvm-tools,mode=0666
pct push 200 NVIDIA-Linux-x86_64-580.159.03-grid.run /root/NVIDIA-Linux-x86_64-580.159.03-grid.run
pct exec 200 -- sh /root/NVIDIA-Linux-x86_64-580.159.03-grid.run --no-kernel-modules
```

With the host display on (`display=boot-gpu`), add `--dev4 /dev/nvidia-modeset,mode=0666` for graphics. For NVENC and NVDEC in that container, add `--dev5 /dev/nvidia0,mode=0666`.

## NVIDIA GPUs that are not selected

`nvidia` loads at the start of `geforce-sriov-activate.service`. By then udev has processed the devices present at boot, and `systemd-modules-load` has run.
The kernel offers a card to `nvidia` only when no other driver is bound to it and the card's `driver_override` is empty or names `nvidia`.
To keep a card for another driver, give it to that driver in your own configuration before the module loads. Use one of these methods:

- `vfio-pci` with `options vfio-pci ids=VENDOR:DEVICE` in `/etc/modprobe.d/`, or `vfio-pci.ids=` on the kernel command line. `vfio-pci` must load from `/etc/modules`, `/etc/modules-load.d/` or the initramfs. `ids=` matches every card with that ID, selected cards included.
- `softdep nvidia pre: vfio-pci` in a file in `/etc/modprobe.d/`, together with `ids=`. `modprobe nvidia` then loads `vfio-pci` first.
- A `driver_override` for one address. Use a udev rule that writes the driver name to the card's `driver_override` file. Use this when a selected card and a passthrough card have the same device ID.

If `ids=` makes `vfio-pci` take a selected card as well, boot activation waits for `nvidia` to bind it. It then reports that the card is still bound to `vfio-pci` after the wait and refuses to go on. Use a `driver_override` for the passthrough card instead.

Before the load, the first step waits up to 30 seconds for udev's queue to empty. If the queue is not empty by then, the load goes ahead and the step warns that a `driver_override` rule of yours can still be pending. Without `udevadm` on the host, the step warns that `udevadm` was not found.
After the load, the step waits once more for udev to finish its work on NVIDIA's module. Activation then tests each unselected card that `nvidia` bound and writes one journal line for each. See [A GPU that NVIDIA's driver cannot start](#a-gpu-that-nvidias-driver-cannot-start).
If `/etc/modules`, `/etc/modules-load.d/` or the initramfs lists `nvidia`, the module still loads before your udev rules. `status` names that file.

`nvidia` binds a card that none of your methods holds, and `activate` does not activate it.
`status` has a section that lists every NVIDIA GPU that is not selected, with its driver, its `driver_override` and what that means. The section does not change the exit status, and `check` does not list these cards.
To give a card to `nvidia` again, remove your method for it. See [First boot](getting-started.md#first-boot) for `geforce_sriov.skip`, which skips both boot units for one boot.

### A GPU that NVIDIA's driver cannot start

NVIDIA's driver binds every NVIDIA GPU that no other driver holds, including a GPU it cannot run.
Every program that opens such a card gets an error, and the kernel log gets a failed-initialization entry (`RmInitAdapter`) each time.

To avoid this, `activate` tests each unselected card that `nvidia` bound, once per boot. When NVIDIA's driver cannot start the card, geforce-sriov releases it: it unbinds the card from `nvidia` and writes `geforce-sriov-released` to the card's `driver_override`, so that no driver binds it. It binds no other driver, and it does not remove, rescan or reset the card. The release lasts until the machine is powered off or restarted. A card in the device table, such as an Ampere, Ada or Blackwell card you did not select, is never released. See [Releasing a GPU that NVIDIA's driver cannot start](technical-reference.md#releasing-a-gpu-that-nvidias-driver-cannot-start) for the test and every case in which it leaves a card alone.

`status` lists a released card with no driver and with the `driver_override` value `geforce-sriov-released`, and explains how to undo the release.
To ask NVIDIA's driver to bind a released card again until the next boot, run these commands as root:

```bash
echo > /sys/bus/pci/devices/0000:01:00.0/driver_override
echo 0000:01:00.0 > /sys/bus/pci/drivers_probe
```

A card that the driver still cannot start stays without a driver.
With VFs on the host, run `geforce-sriov check` afterwards. If it reports that the host is not ready, stop the VMs and run `geforce-sriov activate`.
To keep the card on `nvidia` at every boot, write `nvidia` to its `driver_override` with a udev rule. The test then leaves the card alone. Writing another driver name to the `driver_override` replaces `geforce-sriov-released` in the same way.

## After a kernel update

`install` puts a kernel hook in `/etc/kernel/postinst.d` and in `/etc/kernel/header_postinst.d`. It also adds an apt snippet when `/etc/apt/apt.conf.d` exists.
Debian runs the first hook when a kernel image is installed and the second when its headers are. Proxmox runs only the first, from the image package's postinst.
The hook runs `geforce-sriov rebuild --kernel RELEASE` for the new kernel. That builds the patched `nvidia.ko` and records it for that kernel, so you run nothing by hand.
Its output goes to the journal (`journalctl -t geforce-sriov-kernel-hook`) and to `/var/lib/geforce-sriov/kernel-hook-logs/RELEASE.log`.

```mermaid
flowchart TD
    K["New kernel installed"] --> H{"Headers of that kernel installed?"}
    H -->|Yes| B["Kernel hook builds the patched module"]
    H -->|No| N["status names the kernel and the command"]
    B --> S{"Build succeeded?"}
    S -->|Yes| P["Reboot the machine"]
    S -->|No| N
    N --> RB["Install the headers, which starts the apt snippet build, or run rebuild --kernel RELEASE"]
    RB --> P
```

1. Install the new kernel and its headers with `apt`, in one transaction or in two, in either order. When the headers come after the image, the snippet below builds for the kernel after apt has finished. Until the build exists, `status` keeps a kernel hook entry for that kernel.
2. Reboot the machine. Boot the new kernel.

The apt snippet `/etc/apt/apt.conf.d/99geforce-sriov` runs `geforce-sriov-kernel-hook --retry` after every apt run that ran dpkg. It is needed because the headers package can come after the image, and Proxmox's headers package does not run `/etc/kernel/header_postinst.d`.
It builds for each installed kernel that has its headers and no build yet, and returns at once when there is none. An installed kernel is one with an image in `/boot`. The first apt run after `install` therefore builds for every installed kernel that has headers, a few minutes per kernel. Any kernel you pick in the boot menu then has its build. When NVIDIA's own module for that kernel is missing, the snippet first asks DKMS to build it with `dkms autoinstall -k RELEASE`.
The snippet does not fail apt and does not wait for another geforce-sriov process. A build that finds the lock held reports that another geforce-sriov process is running, and the next apt run tries it again.
Two cases build nothing, and the hook records them:

- The headers of the new kernel are missing. `status` says which kernel lacks its headers and tells you to install them and then run the rebuild command.
- NVIDIA's own module for the kernel cannot be built. `status` says that this module is not built yet for that kernel.

The snippet tries the first case again at every apt run. It tries the second again only when NVIDIA's own module exists or the headers changed since, so no apt run repeats a DKMS build that fails every time. The kernel hook that the kernel or headers package runs does wait: if an activation just after boot holds the lock, it tries six times, ten seconds apart. `status` stops naming a kernel once its module is the recorded build.

A failed build does not fail the kernel package or apt. `geforce-sriov status` then names the kernel and says that its automatic build failed, and `activate` on that kernel refuses with the build it lacks. The snippet does not try that failed build again, so a failure for another reason stays reported until you fix it.
To fix it, read `/var/lib/geforce-sriov/kernel-hook-logs/RELEASE.log`, then run `sudo geforce-sriov rebuild --kernel RELEASE`. This is the one command that does what the hook does.

These systems build for a new kernel by themselves. `install` writes the file for each one whose directory exists:

| System | What runs the build | File |
|---|---|---|
| apt-based hosts | Kernel image package, headers package, apt snippet after dpkg | `/etc/kernel/postinst.d/geforce-sriov`, `/etc/kernel/header_postinst.d/geforce-sriov`, `/etc/apt/apt.conf.d/99geforce-sriov` |
| hosts with systemd `kernel-install` | `kernel-install add` for the new kernel | `/etc/kernel/install.d/90-geforce-sriov.install` |
| hosts with pacman | A hook after a transaction that installs or upgrades kernel modules or headers | `/etc/pacman.d/hooks/90-geforce-sriov.hook` |

The `kernel-install` plugin and the pacman hook call the hook script `geforce-sriov-kernel-hook`, which `install` puts beside the program. The plugin is written only on a host without `/etc/kernel/postinst.d`.
On an apt-based host and on a pacman host the build is made whichever of the kernel and its headers is installed first. On a `kernel-install` host the build runs when the kernel is added, so install the kernel headers package with or before the kernel. Otherwise run `sudo geforce-sriov rebuild --kernel RELEASE` after it.
On any other system, and on a host without these directories, run `sudo geforce-sriov rebuild --kernel RELEASE` after each kernel update. `uninstall` removes the hook files and the snippet.

See [After a kernel or NVIDIA driver update](driver-patch.md#after-a-kernel-or-nvidia-driver-update) for the manual path.
