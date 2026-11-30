# Removing geforce-sriov

Use this page to remove geforce-sriov, or to replace it with another version.

## Contents

- [Another version installed](#another-version-installed)
- [Uninstall](#uninstall)

## Another version installed

`install` and `setup` refuse while another version of geforce-sriov is installed, and the refusal names the uninstall command to run. Remove that version with its own uninstall ([Uninstall](#uninstall)), reboot, then install this one as on a new host ([Run setup](getting-started.md#run-setup)).

With this version installed, run `sudo geforce-sriov setup` to change settings, or `sudo geforce-sriov rebuild` after a kernel update. Neither needs an uninstall. Run `setup` from the folder of another build of the same version, and it installs that build: its plan says `This package is another build of geforce-sriov 0.5.1 than the installed one`.

## Uninstall

1. Stop the VMs that use a vGPU.
2. Run:

   ```sh
   sudo geforce-sriov uninstall
   ```

3. Run any command `uninstall` prints.
4. Reboot the machine.

`uninstall` disables the boot units, removes the DKMS modules and deletes the files it installed while they are unchanged. It restores the stock `nvidia.ko`, the vGPU plugin link and the modprobe files while the installed ones are unchanged. Changed modules, links and files, including an edited config, are left alone.

What `install` adds and what `uninstall` does with it:

| `install` adds or changes | `uninstall` |
|---|---|
| CLI, hook, units, drop-ins, DKMS modules | Removes them while they are unchanged |
| Rebuilt `nvidia.ko`, stock modules backed up | Restores the stock modules while the installed ones are unchanged |
| Patched plugin copy and link | Restores the link and removes the copy while it is unchanged ([Reverting](driver-patch.md#reverting)) |
| Modprobe files, including `geforce-sriov-registry.conf` on a host with a Blackwell card or a card whose scheduler is not best effort | Removes each one while it is unchanged |
| Kernel hook, state files | Removes them, and keeps a set activation lock |
| `/etc/geforce-sriov/config` | Removes it, and the folder when empty |
| The guest tools ISO, on the host storage and in `<prefix>/share/geforce-sriov/` | Ejects it, then removes both files |
| `/var/lib/geforce-sriov/vm-seen` | Removes it |
| `/var/lib/geforce-sriov/inputs` | Leaves it |
| `/var/lib/geforce-sriov/vm-backups` | Leaves it |
| Execute bit of NVIDIA's DKMS `pahole.sh` (`/usr/src/nvidia-<version>/`) | Leaves it |
| NVIDIA's driver install and extraction | Leaves them |

Three directories in `/var/lib/geforce-sriov/` stay, and `uninstall` names each with the command that deletes it:

- `nvidia/` is NVIDIA's host driver package as `install` extracted it.
- `inputs/` holds the files the host console and host CUDA took, so the next `install` needs no `--vgpu-bundle` or `--nvkms-source`.
- `vm-backups/` holds the copies of VM definitions that `vm attach` and `vm detach` saved, each with the command that restores it.

Delete them with `rm -r` when you no longer need them.

NVIDIA's own module, which `uninstall` puts back, refuses GeForce cards. After the reboot a GeForce card has no NVIDIA driver on this host until you install a driver that supports it. A VM that still names a VF keeps naming it: run `sudo geforce-sriov vm detach VM` before the uninstall, or restore its definition from `vm-backups`. Host `uninstall` changes nothing inside a guest. To undo the guest tools there, run their uninstall command in the guest ([Guest tools](vms.md#guest-tools)).

Other details:

- `uninstall` removes only geforce-sriov's DKMS registration `geforce-sriov`. If NVIDIA's installer registered the stock driver with `--dkms`, `dkms status` still lists NVIDIA's `nvidia/<version>` registration.
- NVIDIA's own host driver stays installed, and `uninstall` says so. Remove it with `sudo nvidia-uninstall`, only with no VM running and no VFs: after the reboot that follows `uninstall`, or right after `uninstall --unload`. NVIDIA's uninstaller unloads `nvidia_vgpu_vfio` and disables SR-IOV itself, which can crash the host while VFs exist.
- For a libvirt domain that names the guest tools ISO, `uninstall` prints the `virsh change-media` command that ejects it.
- `install` keeps a previous copy (`*.gs-prev`) of a file it replaces only until the run can no longer roll back. No such copy outlives a run. `uninstall` removes one that a killed run left.

### Unload without a reboot

The livepatch stays loaded until the next boot. `uninstall --unload` unloads it now: it stops the vGPU daemons, unloads NVIDIA's client modules, disables the VFs of the selected cards, then unloads the livepatch.

- It refuses while a running VM holds a VF. Stop the VM, then run it again.
- It refuses after an interrupted activation.
- It refuses before it changes anything if a display manager is running, a process such as Xorg holds an NVIDIA or DRM device, and an NVIDIA client module is loaded. Stop the process that holds the GPU and run it again, or add `--stop-display-manager` if the display manager holds it.

### Stock module backups

Backups live in `/var/lib/geforce-sriov/stock/`. The running kernel's backup is removed after it is restored. Backups for other kernels stay, and `uninstall` prints a restore command for each, of this form:

```sh
cp /var/lib/geforce-sriov/stock/<kernel release>/nvidia.ko <path to nvidia.ko> && depmod -a <kernel release>
```

The target is the path from `modinfo -k <kernel release> -n nvidia`, or `/lib/modules/<kernel release>/updates/dkms/nvidia.ko` if none is found. A later install takes a fresh backup.

If the restore fails, `uninstall` exits 1 but removes its other files. It keeps `geforce-sriov-driver` and all stock backups. Fix the reported cause, then run the printed `geforce-sriov-driver --restore` command or the backup-copy command above as root.

If `geforce-sriov-driver` changed since install, `uninstall` refuses to run it and exits 1. Check the file, or put the installed copy back with `sudo ./geforce-sriov install` in the source folder, and run `uninstall` again. The refusal also lists the backup-copy commands.

If you installed with `--skip-driver`, restore your own backup of NVIDIA's files ([Reverting](driver-patch.md#reverting)). See [Recovery](recovery.md) for the activation lock and every switch.
