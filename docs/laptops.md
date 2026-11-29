# Laptop support

This page lists the supported laptop GPUs and describes the power, display and recovery rules that differ from desktop cards.

## Contents

- [At a glance](#at-a-glance)
- [Supported laptop GPUs](#supported-laptop-gpus)
- [Display](#display)
- [D3cold](#d3cold)
- [MSI-X](#msi-x)
- [ARI](#ari)
- [VF counts](#vf-counts)
- [Guests](#guests)
- [Recovery](#recovery)
- [Reports](#reports)

## At a glance

| Item | Value |
|---|---|
| Device IDs | Every laptop row in [devices.md](devices.md#rows) |
| Path | Same as desktop cards of the generation |
| Presented as | The generation's professional card |
| VFs per card | Default 4. At most 4 on Ampere and Ada, up to 16 on Blackwell |
| Host and guest drivers | [Supported versions](getting-started.md#supported-versions) |
| Power | D3cold consent required |
| Status | Supported. Please send a [report](#reports) |

- The IDs are listed in the two tables under [Supported laptop GPUs](#supported-laptop-gpus).
- See [Ampere](ampere.md), [Ada](ada.md) and [Blackwell](blackwell.md) for the path each generation takes.
- Presented as: Ampere is the RTX A6000, `10de:2230`. Ada is the RTX 6000 Ada, `10de:26b1`. Blackwell is the RTX PRO 6000 Blackwell Server Edition, `10de:2bb5`.
- Every generation presents 4 VFs by default, or fewer when the GPU's memory holds fewer vGPUs of its type. `vfs` accepts 1 to 4 on Ampere and Ada, and 1 to 16 on Blackwell.
- With consent (`d3cold=off`), `activate` keeps the GPU powered and blocks [D3cold](glossary.md#d3cold). Without consent, it refuses the whole run and activates no GPU. You must also block system sleep yourself. See [D3cold](#d3cold).
- See [Ampere](ampere.md#at-a-glance), [Ada](ada.md#at-a-glance) and [Blackwell](blackwell.md#at-a-glance) for the status of each generation.

## Supported laptop GPUs

Ampere, Ada and Blackwell laptop GPUs are supported. Please send a [report](#reports).
They use the same target and guest drivers as desktop cards of the same generation.

<a id="ids-with-a-config-space-dump"></a><a id="ids-without-a-dump"></a>

### Ampere and Ada laptop GPUs

These GPUs hide SR-IOV, ARI and MSI-X at the same positions as the desktop cards of their generation.
The five Embedded parts are not laptop GPUs, but they use the same path and power guards and also require D3cold consent.

The kernel module checks the hidden SR-IOV block when it loads, before `activate` removes or rescans the card.
If the block is missing, the module refuses the card and `activate` stops without removing it.

| Device | Die | Product | Generation |
|---|---|---|---|
| `249c` | GA104 | GeForce RTX 3080 Laptop GPU | Ampere |
| `249d` | GA104 | GeForce RTX 3070 Laptop GPU | Ampere |
| `24a0` | GA104 | GeForce RTX 3070 Ti Laptop GPU | Ampere |
| `24b6` | GA104 | RTX A5000 Laptop GPU | Ampere |
| `24b7` | GA104 | RTX A4000 Mobile | Ampere |
| `24b8` | GA104 | RTX A3000 Mobile | Ampere |
| `24b9` | GA104 | RTX A3000 12GB Laptop GPU | Ampere |
| `24ba` | GA104 | RTX A4500 Laptop GPU | Ampere |
| `24bb` | GA104 | RTX A3000 Laptop GPU | Ampere |
| `24dc` | GA104 | GeForce RTX 3080 Laptop GPU | Ampere |
| `24dd` | GA104 | GeForce RTX 3070 Laptop GPU | Ampere |
| `24e0` | GA104 | GeForce RTX 3070 Ti Laptop GPU | Ampere |
| `2520` | GA106 | GeForce RTX 3060 Laptop GPU | Ampere |
| `2523` | GA106 | GeForce RTX 3050 Ti Laptop GPU | Ampere |
| `2560` | GA106 | GeForce RTX 3060 Laptop GPU | Ampere |
| `2563` | GA106 | GeForce RTX 3050 Ti Mobile / Max-Q | Ampere |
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
| `2717` | AD103 | GeForce RTX 4090 Laptop GPU | Ada |
| `2730` | AD103 | RTX 5000 Ada Generation Laptop GPU | Ada |
| `2757` | AD103 | GeForce RTX 4090 Laptop GPU | Ada |
| `2770` | AD103 | RTX 5000 Ada Generation Embedded GPU | Ada |
| `27a0` | AD104 | GeForce RTX 4080 Max-Q / Mobile | Ada |
| `27ba` | AD104 | RTX 4000 Ada Generation Laptop GPU | Ada |
| `27bb` | AD104 | RTX 3500 Ada Generation Laptop GPU | Ada |
| `27e0` | AD104 | GeForce RTX 4080 Laptop GPU | Ada |
| `27fb` | AD104 | RTX 3500 Ada Generation Embedded GPU | Ada |
| `2820` | AD106 | GeForce RTX 4070 Laptop GPU | Ada |
| `2838` | AD106 | RTX 3000 Ada Generation Laptop GPU | Ada |
| `2860` | AD106 | GeForce RTX 4070 Laptop GPU | Ada |
| `28a0` | AD107 | GeForce RTX 4060 Laptop GPU | Ada |
| `28a1` | AD107 | GeForce RTX 4050 Laptop GPU | Ada |
| `28b8` | AD107 | RTX 2000 Ada Laptop GPU | Ada |
| `28b9` | AD107 | RTX 1000 Ada Generation Laptop GPU | Ada |
| `28ba` | AD107 | RTX 500 Ada Generation Laptop GPU | Ada |
| `28bb` | AD107 | RTX 500 Ada Generation Laptop GPU | Ada |
| `28e0` | AD107 | GeForce RTX 4060 Laptop GPU | Ada |
| `28e1` | AD107 | GeForce RTX 4050 Laptop GPU | Ada |
| `28e3` | AD107 | GeForce RTX 3050 A Laptop GPU | Ada |

### Blackwell

Blackwell cards show SR-IOV, ARI and MSI-X in the standard capability list, so no table of capability positions applies.
The rows below name a laptop, mobile or embedded part. They take the laptop path with its power guards and require D3cold consent.
If a card from any Blackwell row shows no SR-IOV capability, the tools refuse it when you select it.

| Device | Die | Product | Generation |
|---|---|---|---|
| `2c18` | GB203M | GeForce RTX 5090 Laptop GPU | Blackwell |
| `2c19` | GB203M | GeForce RTX 5080 Laptop GPU | Blackwell |
| `2c38` | GB203GLM | RTX PRO 5000 Blackwell Generation Laptop GPU | Blackwell |
| `2c39` | GB203GLM | RTX PRO 4000 Blackwell Generation Laptop GPU | Blackwell |
| `2c58` | GB203M | GeForce RTX 5090 Laptop GPU | Blackwell |
| `2c59` | GB203M | GeForce RTX 5080 Laptop GPU | Blackwell |
| `2c77` | GB203GLM | RTX PRO 5000 Blackwell Embedded GPU | Blackwell |
| `2c79` | GB203GLM | RTX PRO 4000 Blackwell Embedded GPU | Blackwell |
| `2d18` | GB206M | GeForce RTX 5070 Laptop GPU | Blackwell |
| `2d19` | GB206M | GeForce RTX 5060 Laptop GPU | Blackwell |
| `2d39` | GB206GLM | RTX PRO 2000 Blackwell Generation Laptop GPU | Blackwell |
| `2d58` | GB206M | GeForce RTX 5070 Laptop GPU | Blackwell |
| `2d59` | GB206M | GeForce RTX 5060 Laptop GPU | Blackwell |
| `2d79` | GB206GLM | RTX PRO 2000 Blackwell Embedded GPU | Blackwell |
| `2d98` | GB207M | GeForce RTX 5050 Laptop GPU | Blackwell |
| `2db8` | GB207GLM | RTX PRO 1000 Blackwell Generation Laptop GPU | Blackwell |
| `2db9` | GB207GLM | RTX PRO 500 Blackwell Generation Laptop GPU | Blackwell |
| `2dd8` | GB207M | GeForce RTX 5050 Laptop GPU | Blackwell |
| `2df9` | GB207GLM | RTX PRO 500 Blackwell Embedded GPU | Blackwell |
| `2f18` | GB205M | GeForce RTX 5070 Ti Laptop GPU | Blackwell |
| `2f38` | GB205GLM | RTX PRO 3000 Blackwell Generation Laptop GPU | Blackwell |
| `2f58` | GB205M | GeForce RTX 5070 Ti Laptop GPU | Blackwell |

The tools refuse a laptop GPU that is not in either table, like any other unlisted card. See [Supported cards](devices.md).

## Display

Display wiring determines whether the NVIDIA GPU is the boot display:

- Optimus, with the integrated GPU driving the display: the NVIDIA GPU is not the boot display.
- MUX in dGPU mode, or HDMI or DisplayPort wired to the NVIDIA GPU: the NVIDIA GPU may be the boot display.

To check, run `cat /sys/bus/pci/devices/<BDF>/boot_vga`. Replace `<BDF>` with your GPU's PCI address, for example `0000:01:00.0`.
If it prints `1`, follow [Boot display GPU](host.md#boot-display-gpu).

```mermaid
flowchart TD
    Q{"Which GPU drives<br/>the display?"}
    O["Integrated GPU (Optimus)<br/>not the boot display"]
    M["NVIDIA GPU (MUX in dGPU mode,<br/>or HDMI/DP wired to it)"]
    B["Boot display GPU path"]
    Q -->|"Integrated GPU"| O
    Q -->|"NVIDIA GPU"| M
    M -->|"boot_vga reads 1"| B
```

## D3cold

Laptops can cut power to an idle GPU to save battery.
This state is called D3cold.
When power returns, the GPU restarts from scratch.
Its SR-IOV setup is erased, every running vGPU stops and the GPU firmware resets.

Both a hybrid laptop and NVIDIA's laptop driver can power down an idle NVIDIA GPU.
The device table flags every row in the tables above for the power guards described below.

### Consent

The power guards require consent, which is recorded in the config as `d3cold=off`.
Without it, `activate` refuses the whole run if any selected GPU is a laptop GPU. It exits 3 before waking a GPU or writing anything, and activates no GPU.
The refusal message names `geforce-sriov setup` and the `install --device ... --disable-d3cold` command that records consent.

- `setup` shows a D3cold notice and asks whether to keep the selected laptop GPUs powered. It asks once the GPUs are selected, before it shows the plan. The default is no.
- `setup` exits 3 without changes if you decline. It also exits 3 if you did not give `--disable-d3cold` and `setup` cannot prompt, which happens with `--no-prompt` or without a terminal.
- `setup --disable-d3cold` and `install --disable-d3cold` record consent without asking the D3cold question.
  On a live run, the option requires at least one selected laptop GPU. Otherwise the command exits 2.
  A staged install, which uses `--destdir`, skips this check and records consent.
- On an installed host where nothing else changes, accepting the question or passing `--disable-d3cold` runs `install --disable-d3cold` (in the source folder: `install --skip-driver --disable-d3cold`). This records consent without changing NVIDIA's files, and then ends the `setup` run.
- `install --device` keeps every other key of the config, `d3cold=off` included.
- `uninstall` removes consent along with the config, but only if the config is unchanged since install.

### What geforce-sriov does

- With consent, `activate` sets the parent bridge's and the GPU's `power/control` to `on` and writes `0` to the GPU's `d3cold_allowed` before it writes to the card.
  If the GPU reports active, a config read must succeed before these writes.
  `activate` waits up to 5 seconds for config space to return the GPU's NVIDIA ID while the GPU is powered on.
- If the GPU does not answer, `activate` restores the settings it changed and refuses with exit 3.
  The message explains how to keep the GPU powered.
- If a card is refused or fails later, `activate` also restores the power settings it changed on the other cards.
- `activate` keeps `d3cold_allowed` at `0` around the rescan.
- The parent bridge stays `on` for the rest of the session. `activate` reports this.
- `check` requires every VF to answer a config read at offset `0x08`.
  Reading the config space of a laptop GPU or VF resumes it if it is suspended.
- Before install, `install --dry-run` writes nothing, but its config-space reads resume a suspended GPU.
  The check fails if the GPU does not answer or if a laptop GPU has no D3cold consent.

  It reports this information:

  - the GPU's `runtime_status`, `power/control` and `d3cold_allowed`
  - the bridge's `power/control`
  - D3cold consent, if it is recorded in the config or planned with `install --dry-run --disable-d3cold`

  It warns in these cases:

  - NVIDIA's runtime power management is not off
  - system sleep is not blocked
  - MSI-X is hidden with the module loaded
- After install, `status` runs the same host checks and also warns if the GPU has lost its SR-IOV state.

These settings last only for the current boot.
`activate` applies them each time it brings the GPU up.

### What it costs

- Shorter battery life and a warmer laptop, because the GPU no longer powers off when idle.
- The bridge above the GPU stays powered too.
- The laptop must not suspend, because sleep powers the GPU off.
- With sleep blocked, the laptop keeps running when you close the lid.
- Keep the laptop on mains power.
  With hibernation also masked, a laptop on battery can run out of charge and lose power while VMs are running.

### What you do yourself

geforce-sriov does not block system sleep or change NVIDIA's runtime power management setting.
You must configure both yourself.
Before install, `install --dry-run` warns about missing settings. After install, `status` does. Both stop warning once you set them.

- Block system sleep, including on lid close and when idle.
  For example, this command masks the sleep targets. geforce-sriov does not run it for you:

  ```sh
  sudo systemctl mask sleep.target suspend.target hibernate.target hybrid-sleep.target
  ```

  `install --dry-run` and `status` check whether `sleep.target` is masked.
- Disable NVIDIA's GPU runtime power management with this setting in a `.conf` file in `/etc/modprobe.d/`:

  ```text
  options nvidia NVreg_DynamicPowerManagement=0
  ```

`install --dry-run` and `status` check NVIDIA's setting only in `/etc/modprobe.d/`.
The first file that sets the value to 0 satisfies the check, even if another file sets a different value.
The checks do not read `/run/modprobe.d/` or `/lib/modprobe.d/`.

## MSI-X

As on desktop cards, `msix=on` exposes the GPU's hidden MSI-X capability. This is the default. See [Module parameters](configuration.md#module-parameters).
Once the module is loaded, `install --dry-run` and `status` warn if MSI-X is hidden on a laptop GPU. `check` warns if a laptop GPU powered off after its VFs were configured.
After such a warning, power the machine off and on, then run `setup` again.

## ARI

ARI and MSI-X are on by default (`ari=on`, `msix=on`, or `setup --ari=off` and `--msix=off`). The switches apply to Ampere and Ada cards, which hide both on their VFs. A Blackwell card shows both itself, so they do not change it.
ARI matters only for functions above 7. A Blackwell card decodes ARI function numbers behind a port that forwards ARI ([Blackwell](blackwell.md#more-than-one-vf-per-card)).
ARI stays off when:

- The hidden ARI capability has next function number 0, as on most boards without an audio function.
- The parent root port lacks ARI forwarding.

In that case `activate` prints a note and continues.
`install --dry-run` and `status` warn about a bridge without ARI forwarding.

## VF counts

- Ada laptop GPUs report 1 VF, as most Ada desktop cards do.
  The geforce-sriov module presents 4 VFs, and the VF-count revision in NVIDIA's host module makes its driver accept them.
  If the card does not accept 4, the module sets up no SR-IOV on it.
- Ampere laptop GPUs report 16 VFs.
  geforce-sriov presents 4, as on desktop cards.
- A Blackwell laptop GPU reports its own TotalVFs. geforce-sriov raises it for the kernel when the card can present more VFs, as on a desktop card ([Blackwell](blackwell.md#more-than-one-vf-per-card)). `vfs` accepts 1 to 16 on it.

See [Capability positions per generation](devices.md#capability-positions-per-generation).

## Guests

Use the desktop guest setup for the card's generation. See [Guests](vms.md#guests), [Ada](ada.md#guests-and-vms) and [Blackwell](blackwell.md#guests).
On Windows, `RMSetVgpuGspPluginOffloadMode=0` is a per-device setting.
After the VM gets another VF or another attach form, run the guest tools again. See [Guests](vms.md#guests).

## Recovery

- If vGPUs stop, or `status` reports hidden MSI-X or lost SR-IOV state, stop the VMs and shut the laptop down fully. Power it on with the power button, then run `setup` again.
  This needs a cold power cycle, not a reboot.
  A smart plug cannot power off a laptop that runs on its battery.
- If the GPU disappears from `lspci` or you cannot reach the host, follow [the one rule](recovery.md#the-one-rule).
- If `activate` or `setup` refuses a laptop GPU because D3cold consent is missing, run `setup` and answer yes, or run the `install` command shown in the refusal. See [Consent](#consent).
- For other problems, see [Symptoms](recovery.md#symptoms).

## Reports

Submit a [compatibility report](https://github.com/noon-at-cgn/geforce-sriov/issues/new?template=compatibility-report.yml) if your laptop has a GPU from these tables, whether it works or not.
Include the laptop model and whether it uses Optimus or a MUX.
See [Compatibility reports](compatibility.md) for the information to collect.
