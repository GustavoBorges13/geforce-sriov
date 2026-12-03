# Upgrades, kernel updates, and uninstall

How to handle host kernel updates, upgrade NVIDIA drivers (including R580 to R620), upgrade `geforce-sriov` in place, and uninstall.

## Contents

- [Host kernel updates](#host-kernel-updates)
- [Upgrading NVIDIA drivers](#upgrading-nvidia-drivers)
- [Upgrading geforce-sriov](#upgrading-geforce-sriov)
- [Uninstalling geforce-sriov](#uninstalling-geforce-sriov)

## Host kernel updates

`geforce-sriov` protects you from broken kernel updates in two layers:

```mermaid
flowchart LR
    U["apt / dnf / pacman<br/>kernel upgrade"] --> H["Distro kernel hook<br/>rebuilds nvidia.ko"]
    H -->|"OK"| B["Reboot into new kernel"]
    H -->|"Headers arrived late or<br/>DKMS overwrote module"| G["Boot self-heal guard<br/>(activate --before-daemons)"]
    G -->|"Rebuilds before modprobe nvidia"| B
```

### Layer 1: Distro upgrade hooks

`setup` automatically installs the hook for your distribution:

| Distribution | Installed hook(s) |
|---|---|
| Debian / Ubuntu / Proxmox VE | `/etc/kernel/postinst.d/geforce-sriov`, `/etc/kernel/header_postinst.d/geforce-sriov`, `/etc/apt/apt.conf.d/99geforce-sriov` |
| Fedora / RHEL (`kernel-install`) | `/etc/kernel/install.d/90-geforce-sriov.install` |
| Arch Linux (`pacman`) | `/etc/pacman.d/hooks/90-geforce-sriov.hook` |

The hooks call `/usr/local/bin/geforce-sriov-kernel-hook` and log to `/var/lib/geforce-sriov/kernel-hook-logs/<kernel>.log`. They always exit `0` so package managers never break.

### Layer 2: Boot-time self-heal guard

At every boot, `geforce-sriov activate --before-daemons` (and `livepatch --load-driver`) checks whether `nvidia.ko` for the running kernel is missing or differs from the recorded SHA-256 (for example, if `dkms autoinstall` overwrote it with stock). When kernel headers and `/usr/src/nvidia-<ver>` are present, it automatically rebuilds the patched module before `modprobe nvidia` runs (extending the systemd timeout to 300 seconds). If headers are missing, it logs the exact header package to install without blocking boot.

### Manual rebuild

To rebuild for a specific kernel or every installed kernel with headers manually:

```sh
sudo geforce-sriov rebuild --kernel <kernel-release>
# Rebuild/verify every installed kernel that has headers (skips up-to-date kernels unless --force):
sudo geforce-sriov rebuild --all
# Or for the running kernel:
sudo geforce-sriov rebuild
```

## Upgrading NVIDIA drivers

To move from R580 (19.x) to R620 (21.x), or to a newer minor release:

1. Stop all VMs using vGPU VFs.
2. Run `setup` pointing at the new NVIDIA vGPU `.zip`:
   ```sh
   sudo geforce-sriov setup --bundle ~/Downloads/NVIDIA-GRID-Linux-KVM-620.70.04-620.73.04-621.40.zip
   ```
3. `setup` installs the new host driver, applies the matching patches (adding `config-accept` on R620 and updating the patched `libnvidia-vgpu.so` plugin copy), fetches the matching `open-gpu-kernel-modules` tag if host display is enabled, and rebuilds the combined guest-tools ISO.
4. Reboot the host and verify with `geforce-sriov status` and `geforce-sriov check`.
5. Start each VM and re-run the updated guest tools (`install.cmd` or `sudo sh /mnt/linux/install.sh`) to install the matching guest driver.

## Upgrading geforce-sriov

- **Within 0.6.x (in-place upgrade):** build, install, and re-run `setup`:
  ```sh
  tar xzf geforce-sriov-0.6.x.tar.gz && cd geforce-sriov-0.6.x
  make && sudo make install
  sudo geforce-sriov setup
  ```
- **From 0.5.x to 0.6.0:** 0.6.0 replaces the 0.5.x C binaries and shell scripts (`geforce-sriov-driver`, `geforce-sriov-patch`) with a single Go binary. Uninstall 0.5.x first:
  ```sh
  # Stop all vGPU VMs, then:
  sudo geforce-sriov uninstall
  sudo reboot
  # Then build, install, and run 0.6.0 setup
  ```

## Uninstalling geforce-sriov

1. Stop all VMs using vGPU VFs.
2. Optionally detach VFs from VMs (`sudo geforce-sriov vm detach <VM> --all`).
3. Run uninstall and reboot:
   ```sh
   sudo geforce-sriov uninstall
   sudo reboot
   ```

To unload `geforce_sriov.ko` and `geforce_sriov_plm.ko` cleanly with `modprobe -r` without waiting for a reboot when zero VFs are active (refuses if any VM holds a VF; if VFs are active on any selected GPU, warns and skips live `geforce_sriov` unload so a reboot finishes unloading safely without lowering `sriov_numvfs` while `nvidia` is bound):

```sh
sudo geforce-sriov uninstall --unload
# If a host display manager holds the GPU:
sudo geforce-sriov uninstall --unload --stop-display-manager
```

### What uninstall removes and keeps

| Item | Action on `uninstall` |
|---|---|
| `geforce-sriov` CLI, `gsriov`/`gs` aliases (only symlinks pointing to `geforce-sriov`), `libgeforce_sriov.so`, `/usr/local/share/geforce-sriov/`, systemd units, drop-ins, kernel hooks, DKMS `geforce-sriov` and `geforce-sriov-plm` modules | Removed (`make uninstall` removes the installed binary, hook library, and share tree after running `geforce-sriov uninstall`) |
| Patched `nvidia.ko` and `.geforce-sriov` plugin copy | Replaced with versioned stock backups from `/var/lib/geforce-sriov/stock/<kernel>/<driverVersion>/` |
| `geforce-sriov`-installed host-only modules (`nvidia-uvm`, `nvidia-modeset`, `nvidia-drm`, `nvidia-peermem`) | Removed if unchanged since install (pre-existing stock modules are never deleted) |
| Modprobe rules (`/etc/modprobe.d/geforce-sriov-*.conf`) and initramfs copies | Removed, then initramfs is refreshed |
| Host desktop / CUDA libraries & diverted files | Removed; diverted distro files restored |
| Guest-tools ISO | Ejected from VMs and deleted (including the Proxmox ISO path recorded in `/var/lib/geforce-sriov/guest-tools.rec`) |
| `/etc/geforce-sriov/config` | Removed if unchanged |
| `/var/lib/geforce-sriov/{inputs,vm-backups,nvidia}` | Kept so a later reinstall is faster; delete with `rm -rf` if no longer needed |
| NVIDIA's stock vGPU host driver | Kept. To remove it completely, run `sudo nvidia-uninstall` **only after** rebooting (or after `uninstall --unload`) when zero VFs exist. |

Host `uninstall` does not touch guest VMs. Inside guests, run `uninstall.cmd` (Windows) or `sudo sh /mnt/linux/uninstall.sh` (Linux) from the guest-tools ISO.
