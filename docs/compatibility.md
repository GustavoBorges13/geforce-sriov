# Compatibility reports

Share whether `geforce-sriov` works on your hardware using one command. Reports of broken or partial setups are just as helpful as working ones.

## How to submit

1. After rebooting and running a VM (or hitting a failure), generate a sanitized report on the host:
   ```sh
   sudo geforce-sriov report
   # Or save to a file:
   sudo geforce-sriov report --out report.txt
   # On Proxmox, optionally include a running Windows VM's HAGS registry state:
   sudo geforce-sriov report --windows-vm <VMID>
   ```
2. Copy the output block from `~~~text` to `~~~`.
3. Open a [compatibility report](https://github.com/noon-at-cgn/geforce-sriov/issues/new?template=compatibility-report.yml), paste the block, and add a line describing your guest OS, vGPU profile, and whether guest tools succeeded.

> [!NOTE]
> For software bugs unrelated to specific hardware (CLI errors, bad messages, doc typos), use a [bug report](https://github.com/noon-at-cgn/geforce-sriov/issues/new?template=bug-report.yml) instead.

## What `report` includes and strips

`geforce-sriov report` is read-only and never modifies the host.

| Included | Automatically redacted |
|---|---|
| Host OS, kernel, hypervisor, CPU/board, IOMMU, cmdline | IP and MAC addresses |
| GPU PCI IDs, VRAM, BARs, PCIe link speed, Above 4G state | Hardware serial numbers |
| Driver version, build IDs, config diffs, `status` output | GPU UUIDs |
| Kernel GPU logs (`geforce_sriov`, `NVRM`, `AER`, up to 120 lines) | Hostname and usernames |
| Active vGPUs, last 16 vGPU starts, vGPU manager errors (up to 30) | All NVIDIA licensing lines |
| Proxmox VM vGPU fields (`ostype`, `machine`, `localtime`, `hostpci`) | VM names, disks, networks, descriptions |

Review the output before posting; do not paste passwords, keys, or license details into GitHub issues.

See [Community reports](community-reports.md) for setups already verified by users.
