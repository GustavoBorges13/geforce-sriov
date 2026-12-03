# Laptop support

Running `geforce-sriov` on Ampere, Ada, or Blackwell laptop (and embedded) GPUs.

## At a glance

- **Supported models:** 98 listed laptop/embedded GPUs across Ampere, Ada, and Blackwell ([Supported cards](devices.md)), plus unlisted laptop IDs via D193 range inference.
- **Same driver path:** Uses the exact same R580/R620 host and guest drivers and vGPU targets as desktop cards of the same generation.
- **Automatic D3cold guard:** `geforce-sriov activate` detects listed laptop GPUs automatically and writes `d3cold_allowed=0` and `power/control=on` to the GPU and parent bridge on every boot so the GPU never powers down while idle.

## Display wiring (Optimus vs. MUX)

```mermaid
flowchart LR
    Q{"Check boot_vga"} -->|"0 (iGPU drives screen)"| O["Optimus: dGPU is headless,<br/>standard setup"]
    Q -->|"1 (NVIDIA drives screen)"| M["MUX dGPU mode:<br/>use Host display options"]
```

Check with `cat /sys/bus/pci/devices/<BDF>/boot_vga`:
- `0`: The integrated GPU drives your laptop screen. Keep `--host-display=off` (default).
- `1`: The NVIDIA GPU is the boot display. Keep SSH ready or pass `--host-display=console` or `--host-display=desktop` ([Host options](host.md)).

## Required host power settings

If a laptop suspends or lets NVIDIA power down an idle GPU (D3cold), the GPU resets and erases its SR-IOV state and all running vGPUs. Configure these two settings on your laptop host:

1. **Block system sleep** (lid close and idle suspend):
   ```sh
   sudo systemctl mask sleep.target suspend.target hibernate.target hybrid-sleep.target
   ```
2. **Disable NVIDIA runtime power management** in `/etc/modprobe.d/nvidia-no-d3.conf`:
   ```text
   options nvidia NVreg_DynamicPowerManagement=0
   ```

`geforce-sriov status` checks both settings and warns if either is missing.

### Trade-offs and recovery

- **Power & heat:** Keeping the dGPU and its PCIe bridge powered increases idle power draw and heat. Run the laptop on AC power.
- **Cold power cycle on a laptop:** If SR-IOV state is lost or the GPU stops answering, shut the laptop completely down and power it back on with the power button (note that a smart plug will not power-cycle a laptop with an internal battery).
- **File a report:** Include your laptop model and whether it uses Optimus or a hardware MUX when submitting a [compatibility report](compatibility.md).
