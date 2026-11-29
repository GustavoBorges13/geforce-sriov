# What install does to NVIDIA's files

> Read this page to know what `geforce-sriov install` does to NVIDIA's files, or to work by hand.

NVIDIA's vGPU host driver needs a few byte changes before it works on these cards. `install` makes them on copies of your own `nv-kernel.o_binary` and vGPU plugin, then rebuilds NVIDIA's proprietary kernel module.

`install` makes the revisions in [Revisions](#revisions), rebuilds `nvidia.ko` and places the patched plugin copy. [What install does](#what-install-does) lists each step. If you prefer to do these steps by hand, `setup --skip-driver` turns them all off. See [The manual path](#the-manual-path).

> [!NOTE]
> geforce-sriov is **not** a vBIOS flasher or a licensing tool. It does not distribute any NVIDIA
> software.

Every R580 build is supported ([Supported versions](getting-started.md#supported-versions)). See [Supported inputs](#supported-inputs) for how `install` admits each file.

## Contents

- [What install does](#what-install-does)
- [Supported inputs](#supported-inputs)
- [Usage](#usage)
- [Revisions](#revisions)
- [Byte patches](#byte-patches)
- [Which revisions to make](#which-revisions-to-make)
- [Compare with a stock build](#compare-with-a-stock-build)
- [Host console and host CUDA builds](#host-console-and-host-cuda-builds)
- [After a kernel or NVIDIA driver update](#after-a-kernel-or-nvidia-driver-update)
- [Reverting](#reverting)
- [The manual path](#the-manual-path)

## What install does

`install` works on one of these NVIDIA kernel source trees:

- the tree installed with DKMS, the framework that rebuilds kernel modules for each new kernel, for example `/usr/src/nvidia-580.159.01`. The one `/usr/src/nvidia-580.*` tree is used, and `install` refuses when there is none or several;
- the `kernel/` directory extracted from the vGPU host driver package that `setup` takes from NVIDIA's vGPU software download.

When `install` runs NVIDIA's installer for that package, it first checks the patch sites in the extracted package. A build where a site is not found exactly once is refused, NVIDIA's installer is not run and the host driver stays as it was.

If `install` fails before the driver step, it puts back the files it replaced, restores the earlier record of the installation and says so. Run the same command again. The extraction of the host driver package stays. A failure after the driver step is past that rollback, and the message says so.

It then runs these steps in order:

1. Copies NVIDIA's source tree. The stock tree stays untouched.
2. Makes the host-object revisions on the copy's `nvidia/nv-kernel.o_binary`: scheduler, probe gate and VF count (a VF is a virtual function; see the [Glossary](glossary.md)). See [Which revisions to make](#which-revisions-to-make).
   - When an Ada card is selected (`--ada-selected`), it also makes the Ada slot change, named `ada-slot`. When an Ada card also has host use (`--ada-host-use`: the host display on that card as the boot GPU, or host CUDA), it makes the Ada placement change, named `ada-placement`, before it.
   - When a Blackwell card is selected, it also makes the two Blackwell VF count changes, named `blackwell-vf-count-1` and `blackwell-vf-count-2`, with the largest VF count of the selected Blackwell cards (up to 16). A build where they are not found exactly twice in the driver's code is refused before anything is installed. There is no fallback to the stock count.
   - On every host, it also makes the type table acceptance change, named `type-table-accept`, after the Blackwell changes. See [The type table and the build](#the-type-table-and-the-build).
   - When the host display is on and the boot display GPU is an Ada or Ampere card (`--display-idx39`), it also makes the display change, named `display-idx39`, last. See [The display change](#the-display-change).
   - `geforce-sriov-patch ada list` prints every change by name. See [Revisions](#revisions).
   - Each site is found by its code, not by a version number or a digest. A file whose site is not found exactly once is refused, and `install` gives the reason. See [Supported inputs](#supported-inputs).
3. Rebuilds `nvidia.ko` for the running kernel.
   The build also prints `objtool` warnings about functions in NVIDIA's closed object. Each warning reports a call without a frame pointer save or setup. These warnings are expected.
4. Checks the build.
   - It compares the code (`.text`) of the build with that of the installed stock module. The two must differ only at the patch sites: the four sites of every build, plus the sites of the Ada changes when an Ada card is selected, the two VF count sites when a Blackwell card is selected and the five call bytes of the display change when it is built. See [Compare with a stock build](#compare-with-a-stock-build). Any other difference refuses the build before anything is installed.
   - A host console build that carries `client-accept.patch` gets a different check, because that source patch moves `.text`: the built `.text` must hold the patched byte at every patch site.
5. Backs up the stock `nvidia.ko` to `/var/lib/geforce-sriov/stock/<kernel release>/` and installs the patched one in its place.
6. Makes the patched plugin copy from the stock `libnvidia-vgpu.so.<version>`.
   It applies the OpenGL change, `plugin-gr-caps`, and checks the result.
   It then points `libnvidia-vgpu.so` at the copy. One plugin copy serves the Ampere, Ada and Blackwell cards on the host. NVIDIA's plugin file is never written in place.
7. Writes `options nvidia NVreg_EnableGpuFirmware=0` in `/etc/modprobe.d/geforce-sriov-nvidia.conf` (the driver runs on the host CPU).
   - If another file in `/etc/modprobe.d/` already sets the option to `0`, the step accepts and keeps it, and writes no file of its own.
   - A file written by an earlier install stays until `uninstall`.
   - A file that sets any other value makes the step refuse. The error names the file and the value.
   - `activate` refuses unless the loaded driver runs with the option set to `0`.
8. When the host has a Blackwell card, selected or not, writes `/etc/modprobe.d/geforce-sriov-registry.conf`, which holds `options nvidia NVreg_RegistryDwords="Rm4598628=0xbf5ae9c6"`. The same file also holds `options nvidia NVreg_RegistryDwordsPerDevice="pci=ADDRESS;RmPVMRL=VALUE;..."` with one entry for each selected card whose scheduler (`scheduler.ADDRESS=`, or `scheduler=` for a card without its own key) is equal share or fixed share. A card on best effort gets no entry ([Choosing the vGPU scheduler](configuration.md#choosing-the-vgpu-scheduler)). It takes effect at the next load of `nvidia`, so a reboot follows.
   - When the file would hold neither line, `install` removes the file it wrote earlier.
   - If another file in `/etc/modprobe.d/` already sets `NVreg_RegistryDwords` for `nvidia` with `Rm4598628=0xbf5ae9c6` in it, `install` leaves that line out of its own file.
   - If another file sets `NVreg_RegistryDwords` without that value, `install` refuses before it changes anything and names the value to add to that line.
   - While any selected card uses equal share or fixed share, if another file sets `NVreg_RegistryDwordsPerDevice` for `nvidia`, `install` refuses before it changes anything, because NVIDIA's driver takes one value of that option.

The OpenGL change (`plugin-gr-caps`) keeps OpenGL programs in the guests from pausing for about 300 ms at a time. NVIDIA's vGPU manager loads the patched plugin copy when it starts, so the change takes effect after the reboot or `activate`.

- The plugin sends each guest a table of the card's graphics features, the GR caps table. The guest's OpenGL driver uses one bit in that table to hold a frame for about 300 ms. The change clears that bit before the table goes to the guest.
- To do this, it redirects one call to a small routine in the zero padding at the end of the plugin's code segment, which the segment then takes in.
- It finds the place to change by its code, like every other row. A plugin where the place is not found exactly once is refused, and `install` installs nothing.
- The build record names it as `gr_caps=1`, and it is part of `patchset_sha256`. A build whose record lacks it is made again at the next `install` or `rebuild`.

`install` always backs up the stock module and plugin before it replaces them. `uninstall` puts them back when they still match what `install` wrote. See [Reverting](#reverting) for details.

Running `install` again leaves files that are already correct unchanged. The initramfs needs no rebuild, because `nvidia` is not in it. `status` reports a boot module configuration that loads `nvidia` at boot, but it does not inspect built initramfs images.

Afterward, `dkms status` reports that the installed `nvidia` module differs from the module DKMS built. That is expected, because the installed file is no longer the one DKMS built.

With Secure Boot on, you must sign the rebuilt module with an enrolled key. This guide does not cover that.

## Supported inputs

`install` admits any host driver of the R580 major (580.x). It reads the version that the package or the kernel tree declares, never the file name, and it refuses another major before it writes anything. The refusal names the version and the major that this release builds.

The version number does not decide what `install` patches. Every patch site is found by its code in the file in hand, with the parts that change between builds masked: the symbol names, the function sizes, the registers and the field offsets. The jump distances are found by code too, except in the scheduler site, where the distance must match exactly. The step records no digest or site offset of a build and compares none.

- **Found exactly once:** the revision is made.
- **Not found, or found more than once:** the file is refused before the first write. The refusal names the site that failed, for example the scheduler, the probe gate, the VF count, the Ada slot or the Ada placement. The shell step then stops, and nothing is installed. No option skips this check.
- **Already patched:** a plugin that already carries a revision takes no second one, and a file that is not NVIDIA's host object or plugin is refused.

Every build of the R580 major is supported. [Supported versions](getting-started.md#supported-versions) lists the versions this release recommends. A build that moves one of these code shapes is refused before the first write, with the reason.

These are the refusals and what each prints:

- **A host driver of another major.** `install` reads the version that the package or the kernel tree declares, and refuses a major other than R580. The message names the version and its family, and ends with `Give a vGPU host driver of that family.`
- **A host patch site that is not found exactly once.** `install` tries each revision on a copy first. For each revision that fails, it prints a line that starts with `preflight <revision>:`, followed by the reason of the patch tool. It then stops and exits 3. The last line starts with `geforce-sriov-driver: refused:` and ends with `nothing was installed`.
- **A guest patch site that is not found exactly once.** The Linux guest tools print `refused: line <N>: <M> matches, expected 1`. The Windows guest tools print `row <N>: <M> matches, expected 1; refused`. No file is changed.
- **A guest driver version that has no row.** The guest tools print `NVIDIA driver <version> is not supported by this guest-tools release; nothing was changed` and exit 3. A Linux guest driver of another major than 580 stops here.

The standalone `geforce-sriov-patch` commands below read your own copy of a file and write only `NEWOUTPUT`.
`apply` changes exactly the two scheduler bytes of a stock object, and `revert` restores the stock file.
These commands accept a file only when each site is found exactly once. For this check, the two patched bytes count as stock.
They refuse any other file and give a reason.

## Usage

`install` calls the patcher for you. You call it yourself only on the manual path, or to check a file.

```
geforce-sriov-patch inspect INPUT
geforce-sriov-patch apply INPUT NEWOUTPUT
geforce-sriov-patch revert PATCHED STOCK NEWOUTPUT
geforce-sriov-patch --help | --version
```

After `make`, the tool is `driver/geforce-sriov-patch` in this repository. Once `setup` has installed it to `/usr/local/bin`, it is on your `PATH`.

- `inspect` prints `key=value` lines: the revision, whether the file is `patched`, the SHA-256 of the input and of the output, and the function, the offset in the function and the file offset of the two bytes. It writes nothing.
- `apply` writes a new file that differs from `INPUT` in exactly those two bytes. It refuses an already-patched input.
- `revert` checks that `PATCHED` and `STOCK` are accepted inputs, that only `PATCHED` is patched, and that they differ in nothing but the two bytes. It then writes `STOCK` to `NEWOUTPUT`.
- `NEWOUTPUT` must not exist. The tool does not modify its inputs.
- If writing `NEWOUTPUT` fails, the tool tries to remove the partial file and reports what happened to it. If that removal fails too, the error says so and the file can remain. If the directory cannot be synced, the output is complete, but a power loss can undo the new name.
- If `apply` or `revert` cannot print its own messages, it exits 1 and says that it already created the output file. That file is complete.
- Exit status: 0 for success, 1 for failed, 3 for refused (a site not found exactly once), 2 for usage errors. On a nonzero exit, the reason is on standard error.

## Revisions

With NVIDIA's vGPU-KVM host driver, guest CUDA work can stall.
A PMU-service callback in the closed `nv-kernel.o_binary` calls a routine that sets the GPU's runlist scheduler-disable register.
The scheduler revision replaces the two-byte conditional jump in front of that call with two `NOP`s. The jump is `jne`, bytes `75 76`, and the `NOP`s are `90 90`. The callback then skips the call.
This revision is made on every host, for every generation. See [Ampere](ampere.md) and [Ada](ada.md).

This is a workaround, not a root-cause fix. The stall is **not** guaranteed to stay away.
The revision does not apply to guest drivers.
It changes no firmware.

An Ada or Blackwell card needs more changes to the host object, the probe gate and the VF count. An Ada card also gets the slot change, and with host use the placement change. See [Ada](ada.md) for details. The `ada` commands make them.
The stock module refuses a card of a newer architecture on a vGPU host. Its check `rm_is_supported_device` returns `NV_ERR_NOT_SUPPORTED` (`0x56`) for an architecture above `0x17`, and Ada is `0x19`.
The probe gate replaces a two-byte conditional jump in that check with two `NOP`s.

| Revision | File | Size | When | Change |
|---|---|---|---|---|
| Scheduler (stall workaround) | `nvidia/nv-kernel.o_binary` | 2 bytes | Always | `75 76` → `90 90` |
| Probe gate (`module-gate`) | `nvidia/nv-kernel.o_binary` | 2 bytes | Always | The branch after the support check (`75 xx`, a 2-byte `jne`) becomes two `NOP`s (`90 90`) |
| VF count (`vf-count`) | `nvidia/nv-kernel.o_binary` | 4 bytes | Always | The total VF count the driver reads from the card becomes 4 |
| Ada placement change (`ada-placement`) | `nvidia/nv-kernel.o_binary` | 1 byte | An Ada card with host use (the host display on it as the boot GPU, or host CUDA) | The immediate `1` of the `homogeneousPlacementSupported` store becomes `0` |
| Ada slot change (`ada-slot`) | `nvidia/nv-kernel.o_binary` | 13 bytes at two sites | An Ada card selected | The branch that takes a GSP host to the GSP guest framebuffer formula, `0f 85 rel32` (`jne`), becomes `e9 (rel32+1) 90` (`jmp; nop`) to the same target, and the subtraction of the GSP heap size in that formula (`sub 0x358(%rbx),%rax`) becomes seven NOPs, so the driver sizes each Ada VM's slot by that formula without a GSP heap. The branch's code window ends with `8b bb 10 03 00 00 4c 01 e8`. Exactly one site of each is required, and a file with only one of them changed is refused |
| Blackwell VF count (`blackwell-vf-count-1`, `-2`) | `nvidia/nv-kernel.o_binary` | 4 bytes each | A Blackwell card selected | `0f b7 45 06` → `31 c0 b0 N` at each of the two sites that cache the card's total VF count. Exactly two sites are required |
| Type table acceptance (`type-table-accept`) | `nvidia/nv-kernel.o_binary` | 2 bytes | Always | The test of the status that the per-entry check of NVIDIA's type table returns, `85 c0` (`test %eax,%eax`), becomes `31 c0` (`xor %eax,%eax`), so `nvidia-vgpud` accepts the scaled counts. Exactly one site is required |
| Display change (`display-idx39`) | `nvidia/nv-kernel.o_binary` | 5 bytes and the type of one relocation | The host display on an Ada or Ampere boot display GPU | The call to the vGPU host check in one display-engine routine, `e8 rel32`, becomes `31 c0 90 90 90` (`xor %eax,%eax` and three NOPs), and its relocation becomes `R_X86_64_NONE`. See [The display change](#the-display-change). Exactly one site is required |
| Source patch (`client-accept.patch`) | `nvidia/nv.c` | Source hunk | Host console build with a Linux driver package of another version | See [Host console and host CUDA builds](#host-console-and-host-cuda-builds) |
| Source patch (`gpu-allow.patch`) | `nvidia-drm/nvidia-drm-drv.c`, `nvidia-modeset/nvidia-modeset-linux.c` | Source hunks | Host console build | See [Host console and host CUDA builds](#host-console-and-host-cuda-builds) |
| OpenGL change (`plugin-gr-caps`) | `libnvidia-vgpu.so.<version>` | One 5-byte call (or 7-byte store), a 12-byte (or 19-byte) routine in the padding after the code segment, and the segment's two sizes | Always | Bit 2 of byte 1 of the GR caps table is cleared. See [What install does](#what-install-does) |

- The Ada placement change is made on the VF count result when an Ada card has host use. The Ada slot change follows it when an Ada card is selected.
- The OpenGL change is the one plugin change. Its result is the patched plugin copy.
- When a site is not found exactly once, `install` refuses with exit 3 and installs nothing. One row only warns: when `client-accept.patch` does not fit, the build goes on, and NVIDIA's graphics libraries are not installed.

`install` applies the revisions in the order of the table.
For the host object, the order is scheduler, probe gate, VF count, then the Ada placement change when an Ada card has host use, then the Ada slot change when an Ada card is selected, then the two Blackwell VF count changes when a Blackwell card is selected, then the rows of the type table (see below), then the display change when it is built.
Each patch tool run prints the SHA-256 of its input and of its output, and `install` checks that each stage starts from the previous output. Check each step with `sha256sum FILE`.

The VF-count revision lets a card present 4 VFs.
NVIDIA's driver accepts vGPUs only up to the VF total it reads from the card. Most GeForce rows report 1.
The revision replaces a 16-bit load inside the driver's VF-info routine with the constant 4.
A Blackwell card reports its VF count to the kernel through the `geforce_sriov` kernel module ([The kernel module](technical-reference.md#the-kernel-module)). The driver caches that count itself, and the stock driver keeps 1, so a second VF would get no vGPU type. The two Blackwell VF count changes make the driver keep the package's VF count instead, the largest count of the selected Blackwell cards, up to 16. They are made only when a Blackwell card is selected, on any 580.x build that has the two sites. A later config change of the Blackwell VF count builds the driver again.

The Ada placement change is the store of 1 to `homogeneousPlacementSupported`.
With the change, the card reports homogeneous placements as not supported and an Ada VF has no `placement_id`.
A VM takes one contiguous free piece of video memory when it starts, as on Ampere.
`install` makes it only when an Ada card has host use, because host allocations can land in a stopped VM's fixed slot, and never for a Blackwell or Ampere card. The build record names it as `ada_placement=1` (`0`: not carried). Turning host use on or off for an Ada card builds the module again, and the next boot loads it; `setup`'s plan says so.

The Ada slot change keeps NVIDIA's fixed slots and sizes them as NVIDIA's datacenter boards do.
NVIDIA's driver has two formulas for the fixed slot of a VM. A host whose driver runs on the GPU's firmware (GSP), as on NVIDIA's datacenter boards, takes the card's memory divided by the type's count, less a heap and the type's reservation, at most the type's frame buffer. That tiles the card with the type's count of VMs. A host whose driver runs on the CPU, as this package's does, takes the other formula, which makes each slot larger than the scaled counts allow.
The change turns the branch that selects the GSP formula into a jump, so the CPU-side driver uses it too. GSP stays off.
`install` makes it whenever an Ada card is selected. The build record names it as `ada_slot=1` (`0`: not carried).
See [VM video memory](ada.md#vm-video-memory) for details.

### The display change

On a vGPU host, NVIDIA's driver sets one display-engine setting that it leaves clear on a host without vGPU. With that setting, an Ada card's display never starts: the console and the desktop stay dark on it. A Blackwell card shows the host display with it.

The display change keeps that setting in the state NVIDIA's driver uses on a host without vGPU. It turns the driver's call to its vGPU host check in that one routine into a constant "no", so only that routine sees a host without vGPU.
`install` makes it only when the host display is on (`display=boot-gpu`) and the boot display GPU is an Ada or Ampere card (`--display-idx39`). With the display off, or with a Blackwell boot display GPU, the build does not carry it and NVIDIA's behavior applies. Ampere gets it because 0.4.x shipped it for every host display.
The build record names it as `display_idx39=1` (`0`: not carried). Turning the host display on or off for an Ada or Ampere boot display GPU builds the module again; then power the machine off and on (not a reboot) to load it. `setup`'s plan says so.
See [The display change](technical-reference.md#the-display-change) for the register it keeps.

### The type table and the build

The rows the build carries for the scaled type table are part of the build's identity. The build record names them as `type_table_rows=` (space separated, `type-table-accept`), and they enter `patchset_sha256`. Each kernel's record holds the module digests of the build made for that kernel and that identity.

The build is where the row that lets NVIDIA's daemon accept the scaled counts goes, after the Blackwell rows (`--type-table-row NAME` of the driver step; the CLI names the rows in one place, `gs_type_table_build_rows()`). Only a build whose record lists that row gets a type table. When the installed build's record lacks the row, no type table is written: `activate` stops before NVIDIA's daemons and names `sudo geforce-sriov rebuild`.

The row turns off the per-entry check of NVIDIA's type table, so it also relaxes the binding of a published type to its card: the daemon accepts the package's scaled entries, and it would accept any other changed entry too.

### The ada commands

A second command family makes the Ada revisions. Like the commands above, it reads a copy of your own file and writes only `NEWOUTPUT`.

```
geforce-sriov-patch ada list
geforce-sriov-patch ada inspect INPUT [--row NAME]
geforce-sriov-patch ada apply INPUT NEWOUTPUT [--row NAME [--vf-count N]]
```

The tool's table has nine rows:

1. `module-gate`: the probe gate of the host object.
2. `vf-count`.
3. `ada-placement`: the object after `vf-count` to the object with the Ada placement change.
   The driver step runs this row only with `--ada-host-use`, which needs `--ada-selected`.
   Without it, the row is left out, and a module that carries its one changed byte is refused.
   Its code window is searched in all of `.text`, with the build-specific parts masked, and it must occur exactly once.
   The count includes the original and the rewritten form together.
   The search does not depend on the names of the build's functions.
   When a symbol holds the match, the tool reports the containing function and its offset.
   A window that is not found, or found more than once, refuses the step at that row but not the rows before it.
   The driver step stops when an Ada card has host use and the row is refused.
4. `ada-slot`: the branch that takes a GSP host to the GSP guest framebuffer formula, `0f 85 rel32` (`jne`), becomes `e9 (rel32+1) 90` (`jmp; nop`) to the same target, and the GSP heap subtraction in that formula (`sub 0x358(%rbx),%rax`) becomes seven NOPs. The tool reports the branch's offset.
   It is not part of the chain: it is taken by name (`ada apply INPUT NEWOUTPUT --row ada-slot`; `ada inspect INPUT --row ada-slot` reports one row), and the driver step runs it on the host object after `ada-placement`, only with `--ada-selected`.
   Its 57-byte code window, which ends with `8b bb 10 03 00 00 4c 01 e8`, is found in all of `.text` in its original or rewritten form, with the displacements and the one register a build moves masked, and it must occur exactly once. The branch must lead to the GSP block, and the GSP guest framebuffer formula must be in `.text` exactly once. The rewritten displacement is derived from the file.
5. `blackwell-vf-count-1` and `blackwell-vf-count-2`: the two functions of the host object that read the card's total VF count and keep it as the RM's own count. Stock Blackwell keeps 1, so a second VF fails with `NV_ERR_OUT_OF_RANGE`. Each row replaces the read (`movzwl 0x6(%rbp),%eax`, 4 bytes) with `xor %eax,%eax; mov $N,%al`, N being the package's VF count (1 to 16).
   They are not part of the chain: they are taken by name (`ada apply INPUT NEWOUTPUT --row NAME --vf-count N`; `ada inspect INPUT --row NAME` reports `vf_count`), and the driver step runs them only with `--blackwell-vfs N`.
   The window is found by its instructions in all of `.text`; exactly two are required, and the rows take them in address order. Any other count refuses with `unique: <n> Blackwell VF-count windows in .text (want 2)`, none with `window: ...`. The build record names `blackwell_vfcount=N` (0: not carried).
6. `type-table-accept`: the test of the status that the per-entry check of NVIDIA's type table returns, `85 c0` (`test %eax,%eax`) at offset 18 of a 35-byte code window, becomes `31 c0` (`xor %eax,%eax`).
   It is not part of the chain: it is taken by name (`ada apply INPUT NEWOUTPUT --row type-table-accept`), and the driver step runs it on the host object after the Blackwell rows, with `--type-table-row type-table-accept`, which `install` and `rebuild` always pass.
   The window is found by its instructions in all of `.text`, with the jump target masked, and it must occur exactly once, counting the original and the rewritten form together.
7. `display-idx39`: the call to the vGPU host check in one display-engine routine, `e8 rel32`, becomes `31 c0 90 90 90` (`xor %eax,%eax` and three NOPs), and the call's relocation (`R_X86_64_PC32`) becomes `R_X86_64_NONE`, so that the kernel's module loader does not write the call's address over the new bytes.
   It is not part of the chain: it is taken by name (`ada apply INPUT NEWOUTPUT --row display-idx39`; `ada inspect INPUT --row display-idx39` reports one row), and the driver step runs it last on the host object, only with `--display-idx39`, which needs `--display`.
   Its 20-byte code window (`mov %eax,%r13d; test %eax,%eax; jne; call; test %al,%al; je`) is found in all of `.text` in its original or rewritten form, with the low byte of the branch displacement masked, and it must occur exactly once. The call's one relocation must name another function of `.text`, and a file whose bytes and relocation are in different states is refused.
8. `plugin-gr-caps`: the OpenGL change of the plugin. The call at the end of the head of the function that fills the GR caps table (an exact byte signature, which must occur exactly once) is redirected to a 12-byte routine in the zero padding after the executable segment that holds it: the routine calls the original helper and clears bit 2 of byte 1 of the table. Builds that inline the copy have a 16-byte store instead, which becomes a jump to a 19-byte routine that makes the store, clears the bit and jumps back. The segment's file and memory sizes then reach to the end of its last page.
   It is not part of the chain: it is taken by name (`ada apply INPUT NEWOUTPUT --row plugin-gr-caps`; `ada inspect INPUT --row plugin-gr-caps` reports one row), and the driver step runs it on the stock plugin, with `--gr-caps`, which `install` and `rebuild` always pass.
   A plugin without the site, with it twice, with the site outside an executable read-only segment, or without zero padding for the routine is refused with the reason (`sig-absent`, `sig-ambiguous`, `rx-segment-shape`, `cave-size`, `cave-not-empty`).

- `list` prints each row: its name and what it does. It reads no file.
- `inspect` prints `key=value` lines for the row that the file is at: the revision, whether it is `patched`, the input and output SHA-256, the file offset of the site and, when known, the function and the offset in it.
- `apply` prints the same lines, then writes the output state. It refuses a file that is already at the output state unless another row takes it as input.
- Every row is admitted by its code window, as `install` does. See [Supported inputs](#supported-inputs).
- `NEWOUTPUT` and the exit status follow [Usage](#usage).

### The abi-check command

- `abi-check` is the check `install` runs on every build.
  It compares the `vermagic` of each `--module` with `--vermagic`.
  Unless you give `--vermagic-only`, it also compares the stored symbol CRCs of each module against the core module (`--core`) and the kernel's `Module.symvers` (`--kernel-symvers`). `Module.symvers` is the kernel's list of exported symbols with their CRCs.
  `install` passes `--vermagic-only` for a plain build on a kernel without module versioning, because such a kernel stores no CRCs.

## Byte patches

The byte patches are the revisions of NVIDIA's host object and of the vGPU plugin copy that [Revisions](#revisions) describes.
See [Which revisions to make](#which-revisions-to-make) for which revisions each host needs, and [Supported inputs](#supported-inputs) for which files `install` admits.

## Which revisions to make

Every host uses the scheduler, probe gate and VF count object revisions and the patched plugin copy, whatever generation its cards are.
A host with a selected Ada card (`--ada-selected`) also uses the Ada slot revision, and the Ada placement revision when an Ada card has host use (`--ada-host-use`).
A host with a selected Blackwell card (`--blackwell-vfs N`) also uses the two Blackwell VF count revisions.
Every host also uses the type table acceptance revision.
A host whose display is on an Ada or Ampere boot display GPU (`--display-idx39`) also uses the display change.
Every host also uses the OpenGL change of the plugin.
One host module and one plugin serve every card on the host. The same module and plugin also serve an Ampere card with no Ada card beside it.
The VF count revision makes every TU/GA/AD card bound to the module present 4 VFs. See [Combining generations](devices.md#combining-generations).

| Revision | On an Ada card | On an Ampere card |
|---|---|---|
| Scheduler | needed | needed |
| Probe gate | needed | inert |
| VF count | forces 4 total VFs | forces 4 total VFs |
| Ada placement change (only when an Ada card has host use) | needed with host use | part of the shared module on a host that also has an Ada card with host use |
| Ada slot change (only when an Ada card is selected) | needed | part of the shared module on a host that also has a selected Ada card |
| Type table acceptance | needed for the scaled counts | needed for the scaled counts |
| Display change (only when the host display is on an Ada or Ampere boot display GPU) | keeps the host display working on the boot display GPU | carried when the Ampere card is the boot display GPU, as in 0.4.x |
| OpenGL change | removes the guest OpenGL pauses | removes the guest OpenGL pauses |

- **Probe gate:** the stock check rejects an architecture above `0x17`, and Ada is `0x19`. An Ampere card is architecture `0x17`, so the check did not reject it.
- **VF count:** 4 total VFs is what an Ampere card uses.
- **Ada placement change:** a VM takes free video memory and no fixed slot.
- **Ada slot change:** each fixed slot is sized as on NVIDIA's datacenter boards. An Ampere card takes another path, so it does not reach it.

`install` applies the revisions in this order:

1. Scheduler workaround: `geforce-sriov-patch apply` on the stock object.
2. Probe gate: `geforce-sriov-patch ada apply` on that output.
3. VF count: `geforce-sriov-patch ada apply` on the output of step 2.
4. OpenGL change: `geforce-sriov-patch ada apply INPUT NEWOUTPUT --row plugin-gr-caps` on a copy of the stock plugin.
   The output of this step is the patched plugin copy, which serves every card on the host.
5. Ada placement change, only when an Ada card has host use: `geforce-sriov-patch ada apply` on the object from step 3.
6. Ada slot change, only when an Ada card is selected: `geforce-sriov-patch ada apply INPUT NEWOUTPUT --row ada-slot` on the object from step 3 or 5.
7. Blackwell VF count changes, only when a Blackwell card is selected: `geforce-sriov-patch ada apply INPUT NEWOUTPUT --row blackwell-vf-count-1 --vf-count N` on the last object of steps 3, 5 and 6, then the same with `--row blackwell-vf-count-2` on its output.
8. Type table acceptance: `geforce-sriov-patch ada apply INPUT NEWOUTPUT --row type-table-accept` on the last object of steps 3, 5, 6 and 7.
9. Display change, only when the host display is on an Ada or Ampere boot display GPU: `geforce-sriov-patch ada apply INPUT NEWOUTPUT --row display-idx39` on the object from step 8.
   The last object of these steps is the final host object.

Each step accepts only the output of the step before it, so the scheduler commands refuse an object that carries the probe gate or the VF count.
`ada apply` on the stock object also works. It writes a gate-only object, which the scheduler commands refuse. Restoring the stock module from your own backup, or starting again from the untouched stock object, undoes it.
See [Reverting](#reverting) for details.

## Compare with a stock build

The comparison shows that the rebuilt module differs from the stock one only at the revision sites.
`install` extracts the code (`.text`) of the installed stock module and of the module it built, and compares the two.
You can repeat the comparison by hand. This example uses the patched tree in `/var/tmp/nvidia-$VER-patched` from [The manual path](#the-manual-path):

```sh
STOCK=$(modinfo -n nvidia)        # the installed stock module, before you replace it
objcopy -O binary -j .text "$STOCK" /var/tmp/stock.text
objcopy -O binary -j .text /var/tmp/nvidia-$VER-patched/nvidia.ko /var/tmp/patched.text
cmp -l /var/tmp/stock.text /var/tmp/patched.text
```

`cmp -l` prints one line per differing byte: the one-based position in decimal, then the two bytes in octal.
For every build without `client-accept.patch`, `install` requires the differing bytes to be exactly the patch sites, with exactly the patched bytes.
It finds each site from the function of NVIDIA's code that holds it, which the patch tool reports for the revision (`function=` and `function_offset=`), plus the offset inside that function.
The function is looked up in the symbol table of the built module, so the absolute position of a site in `.text` can differ between kernels.
If a kernel changes the code compiled before NVIDIA's object, every site moves by the same amount and nothing else changes.
For a host console build that carries `client-accept.patch`, `install` checks instead that the built `.text` holds the patched byte at each of these sites.
A plain build has the first four sites of this list. A build with an Ada card selected also has the Ada slot site, and the Ada placement site when an Ada card has host use. A build with a Blackwell card selected also has the two Blackwell VF count sites, `31 c0 b0 N` in place of `0f b7 45 06` (N is the VF count). A build with the display change also has its five call bytes:

| Site | Stock → built | Revision |
|---|---|---|
| The VF-info routine | `0f b7 45 06` → `31 c0 b0 04` | VF count |
| The PMU-service callback | `75 76` → `90 90` | scheduler |
| `rm_is_supported_device` | `75 xx` → `90 90` (`75 7f` in 580.159.01) | probe gate |
| The per-entry check of NVIDIA's type table | `85 c0` → `31 c0` | type table acceptance |
| The routine that stores `homogeneousPlacementSupported` | `01` → `00` | Ada placement change (an Ada card with host use only) |
| The branch to the GSP guest framebuffer formula | `0f 85 rel32` → `e9 (rel32+1) 90` | Ada slot change (an Ada card selected only) |
| Two routines that cache the card's total VF count | `0f b7 45 06` → `31 c0 b0 N` | Blackwell VF count (a Blackwell card selected only) |
| The display-engine routine that calls the vGPU host check | `e8 rel32` → `31 c0 90 90 90` | Display change (the host display on an Ada or Ampere boot display GPU only) |

The four bytes after the call's `e8` are the call's displacement, which NVIDIA's module may already hold resolved, so the comparison accepts any old byte there, and no difference where that byte already is the new one. The built module must hold the new byte at each of the five.

Any other difference, or `.text` sections of different sizes, means the build is not the expected one.
The step then refuses before it installs anything and names the first unexpected offset.

When there is no difference at all, the installed module already is this build.
The step then checks that these are in place:

- the modprobe file, or another file that sets the option to `0`
- the patched plugin copy
- this kernel's backup of the stock module, which differs from the build at exactly the sites above

If they are, the step writes the record for this kernel and ends without changing NVIDIA's files.
If they are not, the step refuses and tells you to reinstall the stock module first. It also names `setup --skip-driver`, which keeps the installed module as it is and installs the rest.

<a id="display-and-host-cuda-builds"></a>

## Host console and host CUDA builds

By default, `install` builds only `nvidia.ko`.
Two optional builds add modules and need NVIDIA software beyond the host driver. See [What to download](getting-started.md#what-to-download):

| Build | Switch | Modules added |
|---|---|---|
| Host console | `display=boot-gpu`; `--display=boot-gpu\|off` (off by default) | `nvidia-modeset`, `nvidia-drm` |
| Host CUDA | `host_cuda=on`; `--host-cuda=on\|off` (off by default) | `nvidia-uvm` |

- The host console build runs when the boot display GPU is selected and the host display is on (`display=boot-gpu`). That is the card that shows the BIOS/UEFI screen at power-on. No other selected GPU takes the host console modules.
- Host CUDA needs the Linux driver package, which supplies the CUDA libraries.

Both builds need the Linux driver package. The host console build also needs NVIDIA's public kernel module source.

- The Linux driver package is the Linux guest driver of NVIDIA's vGPU software download (`NVIDIA-Linux-x86_64-580.159.03-grid.run` in vGPU software 19.5). `setup` takes it from the download ([What to download](getting-started.md#what-to-download)).
  It is a Linux driver of the R580 family (580.x), for example 580.159.03.
- NVIDIA's public kernel module source at a 580.x tag, for example 580.159.03, as a folder or a tarball. `setup` downloads the source at tag 580.159.03 over HTTPS and checks it against the SHA-256 that its version table records, or takes it with `--nvkms-source PATH`. It comes from [open-gpu-kernel-modules](https://github.com/NVIDIA/open-gpu-kernel-modules). NVKMS is its display mode-setting part.

Each of these declares its version, and `install` records it.

```mermaid
flowchart LR
    host["Host package<br/>nv-kernel.o_binary"] --> rev["Byte patches"]
    second["Linux driver package"] --> stage["Staged source tree"]
    nvkms["NVKMS source<br/>(display only)"] --> stage
    rev --> stage
    stage --> mods["nvidia.ko<br/>nvidia-modeset, nvidia-drm<br/>nvidia-uvm"]
```

A host console build differs from the plain build in these ways:

- It stages the source files of the Linux driver package and of the public source into a copy of the tree.
- It applies `driver-patches/gpu-allow.patch`, a GPU-ID allowlist with the same `gpu_allow` parameter in the DRM driver (`nvidia-drm`) and in NVIDIA's display core (`nvidia-modeset`). DRM is the Linux graphics subsystem. Activation names the GPUs that get KMS. `nvidia-drm` creates no DRM device for any other GPU, and `nvidia-modeset` refuses to open any other GPU, whichever program asks: `nvidia-drm`, the display server or another program that uses `/dev/nvidia-modeset`. Each hunk must match exactly once; a source tree that it does not fit is refused with the reason.
- When the boot display GPU is an Ada or Ampere card, the host object also carries the display change ([The display change](#the-display-change)).
- When the version of the Linux driver package differs from the host driver's, it applies `driver-patches/client-accept.patch`, which lets the driver accept the programs of exactly that version. `modinfo` shows `gs_client_accept` for a build that has it. See [What install adds](host.md#what-install-adds) for details.
  - Each hunk of the patch must match exactly once.
  - If it does not fit the source, the build goes ahead without it, and NVIDIA's graphics libraries are not installed.
- With `client-accept.patch` applied, it does **not** use the patch-site comparison, because the source patch moves `.text`. The built `nvidia.ko` must hold the patched byte at every patch site instead.
- Its ABI check is the full one.
  It uses the sibling modules' own `Module.symvers` as a second symbol provider.
  It also requires `nvidia-modeset` to carry the NVKMS version of the public source.

`install` records the result in `/var/lib/geforce-sriov/driver-build`.
The record holds the versions of the host package, the Linux driver package and the public kernel module source, the SHA-256 of each input and the modules built.
`status` shows the record.

The manual path below covers the plain build only.

## After a kernel or NVIDIA driver update

DKMS does not know about the patch, and DKMS alone does not apply it.
After an update:

1. **New kernel, same driver.** DKMS builds a stock `nvidia.ko` for the new kernel.
   The kernel hook rebuilds the patched module for that kernel by itself.
   If `status` shows a report, run `sudo geforce-sriov rebuild --kernel RELEASE`, then reboot the machine.
   On the manual path, repeat the rebuild with `KERNEL_UNAME` set to the new kernel, and install the result before you boot it.
2. **New NVIDIA driver version.** A reinstalled or upgraded host package installs a stock module.
   `install` builds any 580.x version when it finds each patch site exactly once. See [Supported inputs](#supported-inputs) for details.
   When a site is not found, `install` stops and installs nothing, and names the site.
   Either keep the stock module, where the stall can return, or use another 580.x build, for example 580.159.01, one of the versions this release supports.
   Do not patch it by hand.
3. **Replace the module only while no VF exists.** The simplest safe order is to install the patched file and reboot the machine.
   The boot loads the livepatch module (see the [Glossary](glossary.md)) and then `nvidia`, and the activate unit creates the VFs on the patched module.

`install` records the build it installed in `/var/lib/geforce-sriov/driver-build`.
`status` compares the build ID of the installed `nvidia.ko` with that record and reports the result.
`activate` refuses when the record does not name the installed `nvidia.ko` for the running kernel. That includes a record written for another kernel. Running `rebuild` for the running kernel rewrites the record.
With no record at all (`--skip-driver`), `activate` only warns.

## Reverting

`geforce-sriov uninstall` restores the stock `nvidia.ko` when the installed module is still the one `install` wrote. It leaves a module that has changed since.
It also points `libnvidia-vgpu.so` back at the stock `libnvidia-vgpu.so.<version>`, removes the patched plugin copies, and removes `/etc/modprobe.d/geforce-sriov-nvidia.conf` and `/etc/modprobe.d/geforce-sriov-registry.conf`. Another file of yours that sets the option stays.
After a successful restore, it removes the running kernel's backup from `/var/lib/geforce-sriov/stock/`. It then removes `/var/lib/geforce-sriov/build/` and `/var/lib/geforce-sriov/stock/` when they are empty.
For each other kernel whose backup stays, it prints a restore command. The command copies that kernel's backup over NVIDIA's module and runs `depmod -a` for that kernel, which puts NVIDIA's module back there.
Reboot the machine afterwards. The stock module refuses GeForce cards, so after a revert they have no NVIDIA driver until you install one that supports them.

When restoring fails, `uninstall` exits 1 and keeps the driver-step script `geforce-sriov-driver` and the backup in `/var/lib/geforce-sriov/stock/`.
It prints the reason and the ways to finish by hand:

- Run `geforce-sriov-driver --restore` after fixing the failure.
- Copy the kernel's backup over `nvidia.ko`, run `depmod -a <kernel release>`, and do the rest of the steps below.
- If `geforce-sriov-driver` changed since install, `uninstall` does not run it.
  Check the file, or put the installed copy back as the message says, then run `uninstall` again.
  Alternatively, copy the backup as described above.

To revert by hand:

1. Copy the stock `nvidia.ko` (your backup, or `/var/lib/geforce-sriov/stock/<kernel release>/nvidia.ko`)
   back to the path `modinfo -k <kernel release> -n nvidia` prints, and run
   `depmod -a <kernel release>`.
2. Point `libnvidia-vgpu.so` back at `libnvidia-vgpu.so.<version>` (for example
   `ln -sfn libnvidia-vgpu.so.<version> /usr/lib/x86_64-linux-gnu/libnvidia-vgpu.so`).
3. Remove `/etc/modprobe.d/geforce-sriov-nvidia.conf`, and `/etc/modprobe.d/geforce-sriov-registry.conf` when it exists.
4. Reboot the machine.

Rebuilding from the untouched `/usr/src/nvidia-<version>` tree also works.

To restore a stock object from a patched one, `geforce-sriov-patch revert PATCHED STOCK NEWOUTPUT` checks the pair first. It handles the scheduler revision. For a host object with more revisions, use your stock copy of the object: the stock tree stays untouched.

## The manual path

Choose the manual path if you prefer to change NVIDIA's files yourself.

`sudo ./geforce-sriov setup --skip-driver` in the source folder installs everything else and leaves NVIDIA's module, the plugin and the modprobe option to you.
Do the steps below once, before the reboot in the [installation guide](getting-started.md#first-boot).
`activate` refuses until the module, the plugin copy and the `NVreg_EnableGpuFirmware=0` option are in place.
Adapt the paths to your system.

### Rebuild NVIDIA's module

The vGPU-KVM host package installed with DKMS places its kernel source in `/usr/src/nvidia-<version>`. The closed object is at `nvidia/nv-kernel.o_binary`.
Build the patched module from a copy of that tree, and leave the stock tree untouched.

```sh
GS=$HOME/geforce-sriov       # this repository, after `make`; adapt
VER=580.159.01
cp -a /usr/src/nvidia-$VER /var/tmp/nvidia-$VER-patched
cd /var/tmp/nvidia-$VER-patched

"$GS"/driver/geforce-sriov-patch inspect nvidia/nv-kernel.o_binary
"$GS"/driver/geforce-sriov-patch apply nvidia/nv-kernel.o_binary /var/tmp/nv-kernel.o_binary.patched
"$GS"/driver/geforce-sriov-patch ada apply /var/tmp/nv-kernel.o_binary.patched /var/tmp/nv-kernel.o_binary.gate
"$GS"/driver/geforce-sriov-patch ada apply /var/tmp/nv-kernel.o_binary.gate /var/tmp/nv-kernel.o_binary.ada
# Only when an Ada card has host use: the Ada placement change (row 3)
"$GS"/driver/geforce-sriov-patch ada apply /var/tmp/nv-kernel.o_binary.ada /var/tmp/nv-kernel.o_binary.place
# Only when an Ada card is selected: the Ada slot change (row 4), on the .place file, or on the .ada file without host use
"$GS"/driver/geforce-sriov-patch ada apply /var/tmp/nv-kernel.o_binary.place /var/tmp/nv-kernel.o_binary.slot --row ada-slot
# Copy the last file you made into the tree: .ada without an Ada card, .slot with one
cp /var/tmp/nv-kernel.o_binary.slot nvidia/nv-kernel.o_binary   # without an Ada card: cp /var/tmp/nv-kernel.o_binary.ada nvidia/nv-kernel.o_binary
"$GS"/driver/geforce-sriov-patch ada inspect nvidia/nv-kernel.o_binary   # after rows 1-2 only: row 3 (ada-placement) is at its input state; after the placement step: row 3 is at its output state

make -j"$(nproc)" NV_EXCLUDE_BUILD_MODULES= KERNEL_UNAME="$(uname -r)" modules
```

The first `inspect` reports that the file is stock and names the stall workaround, with the function and the file offset it found.

The first `ada apply` reports row 1 (`module-gate`) at its input state, and the second reports row 2 (`vf-count`) at its input state.
With the placement step, the next one reports row 3 (`ada-placement`) at its input state, and the slot step reports row 4 (`ada-slot`) at its input state.
The plain `inspect` refuses the final file, because that file carries more than the scheduler change.

Skip both Ada steps on a host with no Ada card.
With an Ada card, make the slot step always, and the placement step only when the card has host use (the host display on it, or host CUDA). Without the placement step the card keeps NVIDIA's fixed slots, and a host program in the slot of a stopped VM keeps that VM from starting. Without the slot step a fixed slot is larger than the scaled counts allow.

With a Blackwell card, make the two Blackwell VF count changes on the last file before you copy it into the tree: `"$GS"/driver/geforce-sriov-patch ada apply INPUT NEWOUTPUT --row blackwell-vf-count-1 --vf-count N`, then the same with `--row blackwell-vf-count-2` on its output. N is the card's VF count, or the largest count when there are several Blackwell cards. See [The ada commands](#the-ada-commands).

Make the type table acceptance change last, on the object of the steps before it and before you copy it into the tree: `"$GS"/driver/geforce-sriov-patch ada apply INPUT NEWOUTPUT --row type-table-accept`. Without it NVIDIA's daemon drops every scaled entry of the type table.

The build writes `nvidia.ko` and `nvidia-vgpu-vfio.ko` to the top of the copied tree.
Only `nvidia.ko` contains the patched object, so the installed `nvidia-vgpu-vfio.ko` stays as it is.
Compare the result with a stock build before you install it. See [Compare with a stock build](#compare-with-a-stock-build).

### Install the patched module

Do this while `nvidia` is not in use. Back up the installed stock module first:

```sh
M=$(modinfo -n nvidia)        # usually /lib/modules/<kernel>/updates/dkms/nvidia.ko
cp -a "$M" /root/nvidia.ko.stock-"$(uname -r)"
cp /var/tmp/nvidia-$VER-patched/nvidia.ko "$M"
sha256sum "$M" /var/tmp/nvidia-$VER-patched/nvidia.ko   # both sums must be equal
```

- Keep the backup outside `/lib/modules`, so `depmod` and `modprobe` do not pick it up.
- Replacing the file under the same name needs no `depmod`. If `modinfo -n` names a compressed file (`nvidia.ko.xz`, `nvidia.ko.zst`), skip the two `cp` lines. Move that file to your backup location, copy the patched module into the same directory as `nvidia.ko`, and run `depmod <kernel>`.
- One driver serves every GPU in the host, so the patched module applies to all of them.
- The patched module is built for one kernel, so rebuild it for each kernel you boot.

### Make and place the plugin copy

Make the OpenGL change on a copy of the stock plugin, `libnvidia-vgpu.so.<version>`.
Name the result `libnvidia-vgpu.so.<version>.geforce-sriov`, put it next to the stock plugin, and point the symlink `libnvidia-vgpu.so` at it. Do not use another name: NVIDIA's plugins all share one SONAME, so `ldconfig` can point the link at any `libnvidia-vgpu.so.*` file in that directory, and a later `install` or `rebuild` refuses while another such file sits there.

```sh
# The OpenGL change (row 8)
"$GS"/driver/geforce-sriov-patch ada apply libnvidia-vgpu.so.$VER /var/tmp/libnvidia-vgpu.so.patched --row plugin-gr-caps
```

`ada apply` reports the row at its input state.
Only the `.patched` file is the copy to install.

### Run on the host CPU

The driver must run on the host CPU.
Load the module with `NVreg_EnableGpuFirmware=0`, for example with `options nvidia NVreg_EnableGpuFirmware=0` in a file in `/etc/modprobe.d/`.
`activate` refuses otherwise.
A later `install` without `--skip-driver` accepts and keeps an existing file that sets the option to `0`. It refuses one that sets any other value.
