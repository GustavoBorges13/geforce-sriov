# Changelog

## [0.5.1] - 2026-11-30

### Upgrading from 0.5.0

Run `sudo geforce-sriov uninstall` from 0.5.0, reboot, then install 0.5.1. See [Another version installed](docs/upgrade-uninstall.md#another-version-installed).

For each Windows VM that 0.5.0's `vm attach` set to `localtime: 0`, run `qm set <ID> --delete localtime`, then stop and start the VM. If you set `RealTimeIsUniversal` in that guest yourself, remove it at the same time. 0.5.0 kept no record of the line it wrote, so 0.5.1 changes no VM by itself. To find those VMs, run `grep -l '^localtime: 0' /etc/pve/qemu-server/*.conf`.

On libvirt, if you added `<clock offset='utc'/>` to a Windows domain as 0.5.0's `vm attach` advised, change it to `<clock offset='localtime'/>` (`virsh edit <name>`). On plain QEMU, use `-rtc base=localtime` instead of `-rtc base=utc` for a Windows guest. Then shut the guest down and start it again.

### Fixed

- Windows VMs keep Proxmox's clock default. 0.5.0's `vm attach` set `localtime: 0`, so a Windows guest whose time zone was not UTC started off by hours, Windows Time wound the clock back, and NVIDIA's licensing refused the license (`Clock windback has been detected`) and restricted the vGPU 20 minutes after the driver loaded. `vm attach` no longer writes `localtime`, and the lines it prints for libvirt and plain QEMU give a Windows guest local time (`<clock offset='localtime'/>`, `-rtc base=localtime`). Keep the Windows time zone the same as the host's.
- A settings change from `setup`, such as `--frame-rate-cap ADDRESS=off`, now takes effect at once when the running `nvidia` module is not the installed build but the VFs of this boot are up and `activate` would load no module, as after `uninstall` and `setup` without a reboot. Before, `setup` left the GPUs to the next boot, so the setting and the frame-rate cap keeper waited for a reboot, and VMs started before it got NVIDIA's 60 FPS cap. `setup` now runs `activate`, which applies the setting and starts the keeper, and says that the reboot only loads the new module. A change that needs a module loaded, such as the host display or host CUDA turned on, still waits for the reboot. A VF that a running VM holds gets the new cap after that VM stops, and the keeper now starts in that case too.
- After `--frame-rate-cap ADDRESS=default`, the command that `setup` prints to repeat the setup no longer gives that cap to another GPU.
- The host check before an install now says that its count is of its own `WARN` lines. Before, it said "0 warnings above" under a plan that showed a warning.
- The release tarball's file modes no longer depend on the umask of the machine that built it, so the same release has the same SHA-256 on every build.

### Changed

- `geforce-sriov report` now also shows the vGPU state that NVIDIA's host tools report: each running vGPU's type and frame-rate limit, each vGPU start of this boot with its frame-rate settings, and up to 30 warnings and errors of NVIDIA's vGPU manager. It adds the Proxmox VM lines the package depends on for each VM with a VF of a selected GPU, the frame-rate cap and its keeper, the running and installed `nvidia` module build-ids, the guest tools ISO, the display modules' `gpu_allow` and the vGPU plugin in use. The kernel log part also keeps `nvidia-modeset` and `nvidia-vgpu-vfio` lines. The report still reads only the host, and it now leaves out every line about NVIDIA licensing. See [What the report holds](docs/compatibility.md#what-the-report-holds).
- The compatibility report form asks, as optional fields, whether the guest time zone matches the host's and what the VM is used for.

## [0.5.0] - 2026-11-28

This release adds Blackwell cards, the `vm` commands and a guest tools disc. `setup` now shows one plan for the whole host before it changes anything.

### Breaking changes

- Uninstall any other version first. `install` and `setup` refuse while another version of geforce-sriov is installed: run that version's own `sudo geforce-sriov uninstall`, reboot, then install this one. See [Another version installed](docs/upgrade-uninstall.md#another-version-installed).
- Ada guests now use the R580 guest drivers, like Ampere and Blackwell guests. See [Supported versions](docs/getting-started.md#supported-versions).
- The host display is off by default on every GPU, as on NVIDIA's vGPU host. A monitor on the boot display GPU goes dark once geforce-sriov takes the GPU, and you reach the host over SSH or the Proxmox VE web interface. `setup` warns before you confirm. To keep the console, run `sudo geforce-sriov setup --display=boot-gpu`. See [The host display and NVIDIA's defaults](docs/host.md#the-host-display-and-nvidias-defaults).
- The `display` setting takes `boot-gpu` or `off`. `boot-gpu` does what `display=boot` did in 0.4.x. `auto`, `on` and `boot` are gone, because NVIDIA's display module hangs when it takes a GPU that is not the boot display. A config file that still holds one of them is refused: edit the line to `display=boot-gpu` or `display=off`.
- The `host_desktop` setting takes `on` or `off`, and `on` needs `display=boot-gpu`. `auto` is gone, and a config file that holds it is refused. See [Host desktop](docs/host.md#host-desktop).
- On Proxmox VE, Proxmox sets each VF's vGPU type at VM start and clears it at stop. Attach VFs with `mdev=`: `sudo geforce-sriov vm attach VM` corrects an attachment without it. See [Create a VM](docs/vms.md#create-a-vm).
- On a host that is set up, change settings with `setup`. `install` refuses other changes.
- Without a terminal, `setup` shows the plan and changes nothing. Add `--no-prompt` to apply it. See [Without a terminal](docs/configuration.md#without-a-terminal).
- `setup` takes NVIDIA's drivers only from NVIDIA's vGPU software download (`--vgpu-bundle PATH`). `--host-driver`, `--linux-driver` and `--windows-driver` are gone, and `setup` no longer downloads NVIDIA's GeForce Linux driver. See [What to download](docs/getting-started.md#what-to-download).
- The config keys `type_ada`, `type_ampere` and `type_blackwell` are gone. Set a card's vGPU type with `sudo geforce-sriov setup --type`, which writes `type.ADDRESS`. `--type` is an option of `setup` only. See [Choosing a vGPU type](docs/configuration.md#choosing-a-vgpu-type).

### Added

- Blackwell cards: the GeForce RTX 50 series and the Blackwell RTX PRO cards, with up to 16 VFs per card. See [Blackwell](docs/blackwell.md).
- One NVIDIA download. `setup` finds NVIDIA's vGPU software for Linux KVM and takes the host driver and both guest drivers from it. See [What to download](docs/getting-started.md#what-to-download).
- Every R580 build is supported: any 580.x host driver, with the guest drivers of the same release. A build whose code differs is refused before anything changes, with the reason. See [Supported versions](docs/getting-started.md#supported-versions).
- A guest tools disc for Linux and Windows guests. It installs NVIDIA's guest driver from the disc, writes the driver setting the guest needs and patches a few NVIDIA guest files, asking before each step. `setup` builds the disc on the host with the guest drivers from your download. See [Guest tools](docs/vms.md#guest-tools).
- In a Windows guest, the guest tools turn off Fast Startup and block driver installs for the vGPU device, so that Windows Update does not replace NVIDIA's guest driver. Both are asked, and uninstall undoes both. See [Windows guest](docs/vms.md#windows-guest).
- In a Linux guest, the guest tools install NVIDIA's proprietary kernel module and the packages NVIDIA's installer needs. They also keep NVIDIA's DKMS rebuild working on newer guest kernels. See [Linux guest](docs/vms.md#linux-guest).
- You set up your own NVIDIA license. The guest tools only change NVIDIA's guest driver files so that your license works in a VM on this host. See [License the guest](docs/getting-started.md#license-the-guest).
- `vm attach`, `vm detach`, `vm check`, `vm list` and `vm guest-tools` give a VM a VF and the guest tools disc, take them away and check the attachment, on Proxmox VE and libvirt. For plain QEMU, `vm attach --print` prints the lines to add. See [VM helpers](docs/vms.md#vm-helpers).
- Each card gets 4 VFs by default, or fewer when its memory holds fewer VMs of its vGPU type, and a default vGPU type that lets all of its VFs run at once. See [The default type](docs/configuration.md#the-default-type).
- NVIDIA's vGPU daemon offers each card only the vGPU types that fit its memory, each with a count scaled to the card. The driver build carries a change that lets the daemon accept these counts, which also relaxes the check that ties a published type to its card. See [The vGPU type list](docs/configuration.md#the-vgpu-type-list).
- `check` reports a vGPU type table that is out of date or that NVIDIA's daemon refused, a card whose memory `nvidia-smi` cannot read, and a VM that got less video memory than its type. Each line names the fix. See [Counts and the limits that lower them](docs/configuration.md#counts-and-the-limits-that-lower-them).
- Settings for one card: its VF count, its vGPU type, its frame-rate cap and its scheduler. See [Per-card choices](docs/configuration.md#per-card-choices).
- Mixed vGPU sizes on one card the host does not use. See [Mixed sizes](docs/configuration.md#mixed-sizes).
- NVIDIA's vGPU schedulers: best effort, equal share and fixed share. The host display and host CUDA run only on a card with best effort, and `setup` warns or refuses when they meet. See [Choosing the vGPU scheduler](docs/configuration.md#choosing-the-vgpu-scheduler).
- A frame-rate cap switch per card. On Proxmox VE, a keeper restores the cap after each VM stop. See [Frame-rate cap](docs/configuration.md#frame-rate-cap).
- `setup`, `vm attach` and `check` warn when VMs would leave the host display too little video memory. See [The host display's video memory](docs/configuration.md#the-host-displays-video-memory).
- Host CUDA also installs NVENC, NVDEC, OptiX and OpenCL, and the host desktop installs the rest of NVIDIA's default desktop libraries and programs. A file of another package in the way is set aside and put back later. See [Host CUDA](docs/host.md#host-cuda) and [Host desktop](docs/host.md#host-desktop).
- How to use host CUDA in a container. See [Host CUDA in a container](docs/host.md#host-cuda-in-a-container).
- OpenGL programs in a guest no longer pause from time to time. See [What install does](docs/driver-patch.md#what-install-does).
- `install` refuses while `nova_core` or `nova` is loaded. On Proxmox VE, the docs use Proxmox's own helper for the host prerequisites. See [Before you start](docs/getting-started.md#before-you-start).
- A page that lists every part geforce-sriov installs and changes. See [What geforce-sriov installs and changes](docs/components.md).

### Changed

- `setup` shows one plan with each card's vGPU type and scheduler, has a Customize page for every setting and asks you to accept NVIDIA's license before NVIDIA's installer runs.
- `status` prints a table of the selected cards with the VFs in use, and `setup` has a page for one card. See [One card's view and page](docs/configuration.md#one-cards-view-and-page).
- `--help` lists the main commands, and `--help-all` shows every command and option.
- A command that changes the host refuses without root and prints the command with `sudo`.
- `check`, `status` and `setup` say when Proxmox's own SR-IOV unit is enabled and print the command that turns it off.
- `uninstall` keeps the build inputs, so a later install uses them again. A failed `install` puts back the files it replaced.
- `activate` and `check` stop at once, naming the card, when NVIDIA reports a card that vGPU does not support.
- `install` refuses, and `setup` asks to stop the display manager, only when a graphical session uses an NVIDIA GPU. A frame-rate cap change on an active host needs no display manager stop. See [Display clients](docs/host.md#display-clients).
- An Ada card the host does not use keeps NVIDIA's fixed slot for each VM, sized as on NVIDIA's datacenter boards. On an Ada card with host use, each VM takes free video memory. Turning host use on or off rebuilds NVIDIA's driver. See [VM video memory](docs/ada.md#vm-video-memory).
- Turning the host console on or off rebuilds NVIDIA's modules. With the boot display GPU selected, power the machine off and on afterwards, not a reboot. See [The display change](docs/driver-patch.md#the-display-change).
- With the host display on, NVIDIA's display modules drive the boot display GPU only.
- `check` and activation name `sudo geforce-sriov rebuild` when the driver build no longer matches what the host needs, for example after the boot display GPU moved.
- Three changes of NVIDIA's behavior are retired, so NVIDIA's defaults apply. See [Host console and host CUDA builds](docs/driver-patch.md#host-console-and-host-cuda-builds).
- The boot activation runs as two units around NVIDIA's vGPU daemons, so the daemons start once and the boot journal shows no failed NVIDIA units. See [Systemd units](docs/configuration.md#systemd-units).
- On a boot with `geforce_sriov.skip`, `nvidia-vgpud` does not start and `check` reports not ready. See [Turn features off](docs/recovery.md#turn-features-off).
- A changed VF count takes effect at the next boot. A higher Blackwell count set in the config file by hand also needs `sudo geforce-sriov rebuild`. See [Module parameters](docs/configuration.md#module-parameters).
- The identity hook changes only the identity of a selected card. See [The identity hook](docs/technical-reference.md#the-identity-hook).
- The help and `status` say that the ARI and MSI-X switches apply to Ampere and Ada cards. A Blackwell card shows both itself. See [Configuration file](docs/configuration.md#configuration-file).

### Fixed

- A program that uses the GPU early in the boot no longer stops the boot activation.
- A host whose boot display GPU is not selected keeps its normal display.
- With the host display off, activation releases the boot display GPU's firmware framebuffer before it removes the card.
- The display manager no longer restarts in a loop after a failed boot activation.
- The GeForce card's HDMI audio keeps its driver after the VFs are enabled.
- The docs and `uninstall` say to run NVIDIA's `nvidia-uninstall` only with no VM running and no VFs, because NVIDIA's uninstaller can crash the host while VFs exist.
- Another `libnvidia-vgpu.so.*` file next to NVIDIA's plugin can no longer take over the plugin link. `install` and `rebuild` refuse while one is there and name it.
- `uninstall` removes the identity hook's folder.
- `vm attach --vf` refuses a VF that another VM names, and says how to free it. See [When attach refuses](docs/vms.md#when-attach-refuses).
- On a host kernel that builds module BTF, NVIDIA's DKMS build no longer fails: `install` sets the execute bit that NVIDIA's installer leaves off.

## [0.4.4] - 2026-11-22

### Fixed

- `install` no longer refuses with `module .text differences are not the eight expected offsets` on a newer Proxmox kernel whose module layout differs, such as 7.0.14-30-pve. You do not need to do anything beyond updating. If you edited `gs-driver-versions.tbl` by hand to get past this error, a reinstall replaces it. See [Compare with a stock build](docs/driver-patch.md#compare-with-a-stock-build).

## [0.4.3] - 2026-11-17

### Added

- `geforce-sriov report` collects what a compatibility report needs, removes private details and prints one block to paste into the form. `setup` offers to create it when it ends. See [Compatibility reports](docs/compatibility.md).

## [0.4.2] - 2026-11-15

### Fixed

- `uninstall` now also removes the configuration folder and the state folder when nothing is left in them, and keeps a folder that still holds a file you edited.
- `setup` now finishes with the install-complete message and the power-cycle step, and exits 0, when a display manager holds a selected GPU and is left running. This covers `--no-prompt` and a no at the question. See [One command from a clean host](docs/installation.md#one-command-from-a-clean-host).

## [0.4.1] - 2026-11-13

This release keeps NVIDIA's driver away from GPUs you gave to other drivers, releases GPUs that NVIDIA's driver cannot start, and shows the host console on every selected GPU.

### Upgrading from 0.4.0

Run `sudo geforce-sriov uninstall` from 0.4.0, power the machine off and on, then install 0.4.1. See [Another version installed](docs/upgrade-uninstall.md#another-version-installed).

### Breaking changes

- NVIDIA's driver now loads after your own driver rules, so a service that needs it early should wait for `geforce-sriov-activate.service`.
- A monitor on any selected GPU now shows the host console. Set `display=boot` to keep the 0.4.0 behavior.

### Added

- A GPU that is not selected and that NVIDIA's driver cannot start is released by activation. See [A GPU that NVIDIA's driver cannot start](docs/installation.md#a-gpu-that-nvidias-driver-cannot-start).
- `status` lists every NVIDIA GPU that is not selected, with its driver and what that means. See [NVIDIA GPUs that are not selected](docs/installation.md#nvidia-gpus-that-are-not-selected).
- The config value `display=boot` gives the display modules to the boot display GPU only. See [Boot display GPU](docs/installation.md#boot-display-gpu).

### Fixed

- A build for a kernel that is not running no longer replaces the running kernel's published build record, and the next `install` or `rebuild` for the running kernel puts its record back.
- The apt hook now rebuilds a kernel whose NVIDIA module is gone, `dkms autoinstall` has a time limit, and the hook checks the module's vermagic.

## [0.4.0] - 2026-11-13

This release gives Ada VMs a better way to get video memory and lets the GPU draw the host desktop. It also includes the fixes prepared as 0.3.1, which was not released.

### Upgrading from 0.3.0

Upgrade if you use an Ada card or if the boot display GPU is one of your selected cards. To upgrade, run `sudo geforce-sriov uninstall` from 0.3.0, power the machine off and on, then install 0.4.0. See [Another version installed](docs/upgrade-uninstall.md#another-version-installed). To go back, do the same steps in the other direction.

### Breaking changes

- Every upgrade uses the same steps: uninstall the installed version, power the machine off and on, then install the new version.
- Commands stop before they change anything when another version is installed, and DKMS no longer replaces another registered version.
- The Ada framebuffer slot reservation of 0.3.0 and its setting are gone, and a leftover `fb_slots=` line is ignored.
- Ada VM video memory replaces the slot reservation.
- `doctor` is no longer a command, and its checks now run in `status` and in `install --dry-run`.
- The old 0.2.x names and the migrations that handled them are gone.

### Added

- An Ada VM takes its video memory from free memory when it starts, so a host program can no longer keep a stopped VM from starting. See [VM video memory](docs/ada.md#vm-video-memory).
- The 1 GiB vGPU type works on Ada.
- `install --dry-run` checks your host and changes nothing.
- The GPU can draw the host desktop on X11. See [Host desktop](docs/installation.md#host-desktop).
- A new kernel is built for automatically on most systems. See [After a kernel update](docs/installation.md#after-a-kernel-update).
- Up to 32 cards can be selected, up from 8.
- The commands refuse to run when a different card sits at a selected address.
- `install` run from the installed copy can change the card selection and the display setting.
- Other host driver versions are built on a best-effort basis, but they are not guaranteed to work.

### Changed

- The activation timeout now follows the number of cards and VFs.
- Guest autostart waits for activation but is never blocked by it.
- With an Ada card, `install` stops when it cannot make the video memory change, and it installs nothing.
- `uninstall` is safer about restoring NVIDIA's module and keeps every backup when something looks wrong.

### Known limitations

- A VM needs one free piece of video memory of its size. A full or fragmented Ada card refuses the VM, not the host program.
- For an Ada card, use host driver 580.159.01. See [Ada](docs/ada.md#known-limits).
- With the host desktop on, a VM card is not completely free of the desktop. See [Host desktop](docs/installation.md#host-desktop).
- The host desktop feature is for X11 only.
- More than 4 VFs per card is not available.

## [0.3.0] - 2026-11-12

This beta release lets the boot display GPU serve VFs, adds host CUDA, and replaces `prepare` with `activate`.

### Breaking changes and how to migrate

- `prepare` is replaced by `activate`, and `--clear-guard` is now `--clear-lock`, so use the new names.
- `--release-console`, `--boot-display-release`, `--hold-nvidia` and `--hold-note-shown` are gone, so drop them and use `--display` or `--no-display` to choose the display build.
- The `boot_display_release=` config line is gone, so run `install` once to remove it, or delete the line yourself if you edited the config.
- Obsolete units and files are removed by `install`, and a file or unit you changed is kept or disabled with a message.
- After a kernel update, run `sudo geforce-sriov rebuild` instead of `install`. See [After a kernel update](docs/installation.md#after-a-kernel-update).

### Added

- The boot display GPU can serve VFs while its console stays on. See [Boot display GPU](docs/installation.md#boot-display-gpu).
- Host CUDA lets CUDA programs run on the host. See [Host CUDA](docs/installation.md#host-cuda).
- On Ada, a stopped VM keeps its video memory.
- An early boot unit loads the livepatch and NVIDIA's driver in a fixed order.
- `rebuild` builds the modules again after a kernel update.
- `check --daemon-ready` and guest autostart drop-ins start guests only when their VFs are ready.
- Other host driver versions can be tried on a best-effort basis.

### Changed

- `activate` is now the one command that brings the GPUs up.
- `status` exits 0 only when everything is ready.
- `activate` refuses a laptop GPU without D3cold consent. See [Consent](docs/laptops.md#consent).
- `setup` exits 0 after an install that needs a power cycle.

### Removed

- `prepare`, its unit and the old console release options.

### Known limitations

- Blackwell is not supported.
- Host driver 580.159.01 is the supported version; other versions run on a best-effort basis.
- On an Ada card, the reserved slots limit host programs. See [Ada](docs/ada.md#known-limits).

## [0.2.2] - 2026-11-10

This release makes the driver step stricter about which NVIDIA module flavor it accepts.

### Added

- The driver step refuses an installed open-flavor NVIDIA module and explains how to install the proprietary one.

### Changed

- NVIDIA's installer now receives the proprietary module type (thanks to @Neko-0v0, PR #3).

## [0.2.1] - 2026-11-08

This release adds laptop GPU support and makes several messages and removals safer.

### Added

- 60 Ampere and Ada laptop GPUs are supported. See [Laptop support](docs/laptops.md).
- D3cold consent and power guards for laptop GPUs.
- `setup` shows a notice and asks permission before it creates the NVIDIA module hold file.

### Changed

- Several messages are clearer, and `uninstall` is more careful with files you changed.
- `install` removes other geforce-sriov versions from DKMS.

## [0.2.0] - 2026-11-07

This release adds Ada support, guided setup and automatic activation at boot.

### Added

- `install` and `setup` can install NVIDIA's vGPU host package and patch its driver. See [What install does](docs/driver-patch.md).
- `setup` runs the required steps and guides you through the power cycle.
- `activate` and `check` bring up and verify all selected cards, and a boot unit runs `activate` once per boot.
- Ada has the same support level as Ampere. See [Ada](docs/ada.md).
- `geforce-sriov-patch ada` applies the Ada patches offline.
- More workstation cards and GitHub issue forms for reports. See [Compatibility reports](docs/compatibility.md).
- `type_ada` and `type_ampere` choose the vGPU type. See [Choosing a vGPU type](docs/configuration.md#choosing-a-vgpu-type).
- Guest driver steps are documented in [Guests](docs/installation.md#guests).

### Changed

- Each generation has one vGPU target.
- MSI-X is exposed on Ada as well as Ampere.
- Ada guests can use more of their profile.
- Messages tell you to power the machine off and on instead of rebooting.

### Removed

- `enable`, because `activate` creates the VFs.
- Blackwell device IDs and the `experimental_vfs` option.

### Known limitations

- Loading `nvidia` binds every NVIDIA card on the host, so select every card a mixed host uses.
- Blackwell is not supported.

## [0.1.0]

Initial release with the `geforce-sriov` command, the livepatch module, the identity hook and the offline patcher.

### Added

- Commands to check, install, prepare and remove the setup.
- Support for 38 Ampere, Ada and Blackwell GeForce IDs.
- Optional console release for the boot display GPU.
- A VF count setting, 4 by default.

### Known limitations

- Hardware ARI decoding does not work, so the VF count defaults to 4.
- NVIDIA's vGPU host driver and guest licenses are not included, so you must supply both.
