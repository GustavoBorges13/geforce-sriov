# Compatibility reports

Submit a [compatibility report](https://github.com/noon-at-cgn/geforce-sriov/issues/new?template=compatibility-report.yml) to record whether geforce-sriov works on your card and host.
Reports from other machines show which cards and hosts work.
Failed and partially working setups are just as useful. Choose *Does not work* or *Partially* in the form and say where it stopped.

See [Supported cards](devices.md#status-of-every-row) for the status of every card and driver version.
See the [Ampere](ampere.md), [Ada](ada.md) and [Blackwell](blackwell.md) pages for generation-specific details.
See [Community reports](community-reports.md) for the setups people have reported.

Reports are voluntary.
The form takes a few minutes, because one command collects the details.

## Contents

- [Make the report](#make-the-report)
- [What the report holds](#what-the-report-holds)
- [What the report removes](#what-the-report-removes)
- [Open the report](#open-the-report)
- [What happens to a report](#what-happens-to-a-report)

## Make the report

Run this command on the host:

```
sudo geforce-sriov report
```

In a source checkout without an install, use `sudo ./geforce-sriov report` instead.
The command prints one block that starts with a `~~~text` line and ends with a `~~~` line.
Copy everything from the first of these lines to the last.
To write the block to a file instead, run `sudo geforce-sriov report --out report.txt`.

Run the command with `sudo`.
Without root, the block lacks the kernel log, the vGPU manager journal and some checks.
The command changes nothing on the host.
The report reads only the host. It does not look inside your VMs.

The state line near the top of the block says whether geforce-sriov is installed and whether the VFs are active.
It also gives the number of running VMs that use a VF now.
The most useful report comes after the reboot, once a VM has run with a vGPU.
A report taken right after the install shows the state as installed but not yet activated, so keep it for later and make a new report once a VM has run.
When `setup` ends, it asks you to share a compatibility report later, after your first VM runs, and names the command.

## What the report holds

| Section | Contents |
|---|---|
| Host | Version, OS, kernel, hardware |
| GPUs | One entry per NVIDIA GPU |
| Software and settings | Driver, module, settings and the package's own pieces |
| `status` | Output of `geforce-sriov status` |
| Host checks | Output of `geforce-sriov install --dry-run` |
| Kernel log | Up to 120 lines |
| Running vGPUs | What `nvidia-smi vgpu -q` reports for each vGPU |
| vGPU starts | Each vGPU start of this boot, the last 16 |
| vGPU manager warnings and errors | Up to 30 messages |
| Proxmox VMs | One line per VM that holds a VF of a selected GPU, up to 32 |

- **Host:** geforce-sriov version, host OS, kernel, hypervisor (Proxmox VE, libvirt or QEMU), CPU, board and firmware, kernel command line, IOMMU state.
- **GPUs:** for every NVIDIA GPU, the PCI ID, subsystem ID, model, generation, VRAM, boot display, driver, SR-IOV and ARI state, BAR placement and the PCIe path with its link speed. The block also tells whether Above 4G decoding is on.
- **Software and settings:**
  - the NVIDIA host driver version
  - whether the patched `nvidia.ko` is in use, and the build-id of the running and the installed `nvidia` module, so a pending reboot shows
  - whether the `geforce_sriov` module is loaded
  - settings you changed from the defaults
  - whether the installed `nvidia` module is NVIDIA's proprietary or open module, and its version
  - the VF count of each card
  - the frame-rate cap of each selected GPU, and whether the cap keeper is installed and active
  - the guest tools ISO on the host and whether it was built on this host
  - `gpu_allow` of NVIDIA's display modules `nvidia_modeset` and `nvidia_drm`
  - the vGPU plugin file that each running NVIDIA vGPU manager uses, with the start of its SHA-256
- **`status`:** the whole output of `geforce-sriov status`.
- **Host checks:** the whole output of `geforce-sriov install --dry-run`.
- **Kernel log:** the `geforce_sriov`, `NVRM`, `nvidia-modeset`, `nvidia-vgpu-vfio` and `AER` lines of the current boot, at most 120 lines.
- **Running vGPUs:** per GPU and vGPU, the vGPU name and type, the guest driver version and the frame-rate limit, as NVIDIA's host tools report them. The VM's name and UUID are left out.
- **vGPU starts:** from the journal of NVIDIA's vGPU manager, for each vGPU start of this boot: the VF, the start's settings (with whether `frame_rate_limiter=0` was among them) and the frame-rate limit the manager logged. The last 16 starts; a line counts the earlier ones.
- **vGPU manager warnings and errors:** each message of this boot once, with how often it came, at most 30, and a line that counts the earlier ones. NVIDIA's reasons for a refused VM start are only here. Messages about licensing are left out.
- **Proxmox VMs:** for each VM that holds a VF of a selected GPU, by VM ID: `ostype`, `machine`, `localtime`, `vga`, the `hostpci` line of the VF (its address, `mdev=` and `pcie=`, and the names of other options; for a resource mapping, not its name), whether `args:` names a VF, whether a hookscript is set, and whether the VM runs. Nothing else of the VM definition goes into the report, such as its name, description, disks or network. Up to 32 VMs; a line counts the others.

The block says so when it leaves out a field because the host lacks the tool that reads it.
The command reads `/sys` and `/proc`. It also runs `lspci`, `journalctl` (or `dmesg`), `nvidia-smi`, `modinfo`, `dkms`, `systemctl`, `pveversion`, `virsh` and `qemu-system-x86_64` when they are installed.

The report cannot see inside your guests.
The form asks for those details: one line for your guests, and optional fields for the guest time zone and what the VM is used for.
Note for each guest:

- the guest OS, with the kernel for Linux or the edition for Windows
- its vGPU type, the profile set on its VF, such as `RTXA6000-4Q`
- whether the guest tools ran without a problem

For a problem from an earlier boot, run `sudo journalctl -k -b -1 --no-hostname | grep -E 'geforce_sriov|NVRM|nvidia-modeset|nvidia-vgpu-vfio|AER'` and add the lines to the notes.
This needs a persistent journal.
See [Logs](recovery.md#logs) for other log sources.

## What the report removes

Issues are public.
The command removes these details before it prints:

- IP and MAC addresses
- serial numbers
- GPU UUIDs (`GPU-…`)
- the host name and the user names of the machine
- licensing: any line about NVIDIA licensing, such as license server addresses or client configuration tokens. The report shows no license state.

The first lines of the block say what the command removed and how many times.
Read the block before you post it.
Do not add secrets such as passwords, keys or license files.

PCI addresses such as `0000:01:00.0`, PCI IDs and version numbers are not private.
The report keeps them.

## Open the report

1. Run `sudo geforce-sriov report` and copy the block.
2. Open the [compatibility report form](https://github.com/noon-at-cgn/geforce-sriov/issues/new?template=compatibility-report.yml), or choose **Issues → New issue → Compatibility report** on GitHub.
3. Choose the result, paste the block into the report field and add your guests and notes.

File one report per card model and host.
If you need a fix for a broken setup, also check [Symptoms](recovery.md#symptoms).

Use a **Bug report** for problems in geforce-sriov's tools or documentation that do not depend on hardware, such as an incorrect message or a documentation error.

## What happens to a report

- Reports stay public as issues with the `compatibility` label, so readers with the same card can find them.
- [Supported cards](devices.md#rows) lists every card in the device table, and every listed card is supported.
  Maintainers decide whether a report calls for changes to the device table or the documentation.
- Reports of failed setups are kept.
  Maintainers decide whether to document them.
- Support, fixes and response times are not guaranteed.
