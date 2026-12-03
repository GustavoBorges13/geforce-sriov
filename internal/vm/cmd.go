package vm

import (
	"context"
	"errors"
	"flag"
	"fmt"
	"io"
	"strings"
	"text/tabwriter"

	"github.com/noon-at-cgn/geforce-sriov/internal/config"
	"github.com/noon-at-cgn/geforce-sriov/internal/devices"
	"github.com/noon-at-cgn/geforce-sriov/internal/sys"
)

// Exit codes matching the geforce-sriov CLI contract.
const (
	ExitOK      = 0
	ExitFail    = 1
	ExitUsage   = 2
	ExitRefused = 3
)

// RunCommand dispatches `geforce-sriov vm <subcommand> [args...]`.
// Subcommands: list, check, attach, detach, iso, types.
func RunCommand(ctx context.Context, h sys.Host, cfg config.Config, args []string, stdout, stderr io.Writer) int {
	// Allow --hypervisor before the subcommand as well as after it.
	var globalHV string
	args, globalHV = extractLeadingHypervisor(args)

	if len(args) == 0 || args[0] == "-h" || args[0] == "--help" || args[0] == "help" {
		printVMUsage(stdout)
		return ExitOK
	}

	sub := args[0]
	rest := args[1:]

	switch sub {
	case "list":
		return cmdList(ctx, h, cfg, globalHV, rest, stdout, stderr)
	case "check":
		return cmdCheck(ctx, h, cfg, globalHV, rest, stdout, stderr)
	case "attach":
		return cmdAttach(ctx, h, cfg, globalHV, rest, stdout, stderr)
	case "detach":
		return cmdDetach(ctx, h, cfg, globalHV, rest, stdout, stderr)
	case "iso":
		return cmdISO(ctx, h, cfg, globalHV, rest, stdout, stderr)
	case "types":
		return cmdTypes(ctx, h, cfg, rest, stdout, stderr)
	default:
		fmt.Fprintf(stderr, "geforce-sriov: unknown vm subcommand %q\n", sub)
		printVMUsage(stderr)
		return ExitUsage
	}
}

func printVMUsage(w io.Writer) {
	fmt.Fprint(w, `Usage: geforce-sriov vm <subcommand> [options]

Subcommands:
  list [--all]                         Show VMs with vGPU VFs, free VFs, and other VMs on this host
  check <VM>                           Verify VM config, VF type, q35/OVMF, and host readiness
  attach [<VM>] [options]              Attach a vGPU VF to a VM (or --print snippet)
  detach <VM> [--vf ADDR | --all]      Detach vGPU VF(s) from a VM
  iso [<VM>] [options]                 Attach, eject, or build the combined guest-tools ISO
  types [--gpu ADDR]                   List offered vGPU types per GPU

Common options:
  --hypervisor proxmox|libvirt|qemu    Override hypervisor auto-detection
`)
}

// --- vm list [--all] ---

func cmdList(ctx context.Context, h sys.Host, cfg config.Config, defaultHV string, args []string, stdout, stderr io.Writer) int {
	fs := flag.NewFlagSet("vm list", flag.ContinueOnError)
	fs.SetOutput(stderr)
	hv := fs.String("hypervisor", defaultHV, "hypervisor backend (proxmox, libvirt, qemu)")
	showAll := fs.Bool("all", false, "show all VMs on this host without capping at 20 rows")
	if err := fs.Parse(reorderFlags(args, map[string]bool{"--hypervisor": true})); err != nil {
		return ExitUsage
	}

	backend, err := DetectBackend(h, *hv)
	if err != nil {
		fmt.Fprintf(stderr, "geforce-sriov: %v\n", err)
		return ExitUsage
	}

	cards := DiscoverCards(h, cfg)
	vms, err := backend.ListVMs(ctx)
	if err != nil {
		fmt.Fprintf(stderr, "geforce-sriov: list VMs: %v\n", err)
		return ExitFail
	}

	if len(cards) == 0 {
		fmt.Fprintln(stdout, "No selected GPU has VFs yet. Run: sudo geforce-sriov activate")
		printOtherVMs(stdout, vms, nil, *showAll)
		return ExitOK
	}

	vfToCard := make(map[devices.BDF]devices.BDF)
	for _, c := range cards {
		for _, vf := range c.VFs {
			vfToCard[vf] = c.PF
		}
	}

	usedVFs := make(map[devices.BDF]bool)
	attachedVMs := make(map[string]bool)
	tw := tabwriter.NewWriter(stdout, 0, 0, 2, ' ', 0)
	rows := 0
	for _, vm := range vms {
		for _, a := range vm.HostPCIs {
			pf, ours := vfToCard[a.VF]
			if !ours && !a.ViaMapping {
				continue
			}
			if rows == 0 {
				fmt.Fprintln(tw, "HYPERVISOR\tVM\tSTATE\tGPU\tVF\tATTACHMENT\tSTATUS")
			}
			usedVFs[a.VF] = true
			attachedVMs[string(vm.Hypervisor)+":"+vm.ID] = true
			vmLabel := vm.ID
			if vm.Name != "" && vm.Name != vm.ID {
				vmLabel = vm.ID + " (" + vm.Name + ")"
			}
			state := vmStateLabel(vm)
			pfStr := pf.String()
			if !ours {
				pfStr = "-"
			}
			vfStr := a.VF.String()
			if a.ViaMapping && a.VF == (devices.BDF{}) {
				vfStr = "(mapping:" + a.MappingName + ")"
			}
			status := quickAttachmentStatus(vm, a)
			fmt.Fprintf(tw, "%s\t%s\t%s\t%s\t%s\t%s\t%s\n",
				vm.Hypervisor, vmLabel, state, pfStr, vfStr, formatAttachmentSummary(a), status)
			rows++
		}
	}
	if rows > 0 {
		_ = tw.Flush()
	} else {
		if backend.Kind() == HypervisorGenericKVM {
			fmt.Fprintln(stdout, "No running unmanaged QEMU VMs found with our VFs. Run 'geforce-sriov vm attach --print' for QEMU flags.")
		} else {
			fmt.Fprintln(stdout, "No VM uses a vGPU VF yet. Next: sudo geforce-sriov vm attach <VM>")
		}
	}

	for _, c := range cards {
		var free []string
		for _, vf := range c.VFs {
			if !usedVFs[vf] {
				free = append(free, vf.String())
			}
		}
		if len(free) == 0 {
			fmt.Fprintf(stdout, "%s free VFs: none\n", c.PF)
		} else {
			fmt.Fprintf(stdout, "%s free VFs: %s\n", c.PF, strings.Join(free, " "))
		}
	}

	printOtherVMs(stdout, vms, attachedVMs, *showAll)
	return ExitOK
}

const otherVMsDefaultLimit = 20

func printOtherVMs(stdout io.Writer, vms []VMInfo, attachedVMs map[string]bool, showAll bool) {
	var others []VMInfo
	for _, v := range vms {
		if attachedVMs != nil && attachedVMs[string(v.Hypervisor)+":"+v.ID] {
			continue
		}
		others = append(others, v)
	}
	if len(others) == 0 {
		return
	}

	fmt.Fprintln(stdout)
	fmt.Fprintln(stdout, "Other VMs on this host (ready for 'sudo geforce-sriov vm attach <VM>'):")
	limit := len(others)
	if !showAll && limit > otherVMsDefaultLimit {
		limit = otherVMsDefaultLimit
	}
	tw := tabwriter.NewWriter(stdout, 0, 0, 2, ' ', 0)
	fmt.Fprintln(tw, "  VM\tSTATE")
	for i := 0; i < limit; i++ {
		v := others[i]
		label := v.ID
		if v.Name != "" && v.Name != v.ID {
			label = v.ID + " (" + v.Name + ")"
		}
		fmt.Fprintf(tw, "  %s\t%s\n", label, vmStateLabel(v))
	}
	_ = tw.Flush()
	if !showAll && len(others) > otherVMsDefaultLimit {
		fmt.Fprintf(stdout, "  ... and %d more; run 'geforce-sriov vm list --all' to show all\n", len(others)-otherVMsDefaultLimit)
	}
}

// --- vm check <VM> ---

func cmdCheck(ctx context.Context, h sys.Host, cfg config.Config, defaultHV string, args []string, stdout, stderr io.Writer) int {
	fs := flag.NewFlagSet("vm check", flag.ContinueOnError)
	fs.SetOutput(stderr)
	hv := fs.String("hypervisor", defaultHV, "hypervisor backend (proxmox, libvirt, qemu)")
	if err := fs.Parse(reorderFlags(args, map[string]bool{"--hypervisor": true})); err != nil {
		return ExitUsage
	}
	if fs.NArg() < 1 {
		fmt.Fprintln(stderr, "geforce-sriov: vm check requires a VM ID or name (usage: geforce-sriov vm check <VM>)")
		return ExitUsage
	}
	vmRef := fs.Arg(0)

	backend, err := DetectBackend(h, *hv)
	if err != nil {
		fmt.Fprintf(stderr, "geforce-sriov: %v\n", err)
		return ExitUsage
	}

	detail, err := backend.GetVM(ctx, vmRef)
	if err != nil {
		fmt.Fprintf(stderr, "geforce-sriov: %v\n", err)
		return exitCodeForVMError(err)
	}

	allVMs, _ := backend.ListVMs(ctx)
	cards := DiscoverCards(h, cfg)
	vfToCard := make(map[devices.BDF]CardVFs)
	for _, c := range cards {
		for _, vf := range c.VFs {
			vfToCard[vf] = c
		}
	}

	var errs, warns []string

	if !IsQ35Machine(detail.Machine) {
		m := detail.Machine
		if m == "" {
			m = "default/i440fx"
		}
		warns = append(warns, fmt.Sprintf("machine type is %q (not q35); PCIe vGPU works best with q35 + OVMF", m))
	}
	if !IsOVMFBIOS(detail.BIOS) {
		warns = append(warns, "firmware is not OVMF/UEFI; OVMF is recommended (required for Windows guests)")
	}
	if detail.IsWindows && (detail.Localtime == nil || !*detail.Localtime) {
		warns = append(warns, "Windows VM does not have localtime enabled; enable localtime to avoid guest clock windback")
	}

	// Host daemon readiness (informational warning if daemons are inactive).
	if active, err := h.IsUnitActive(ctx, "nvidia-vgpu-mgr.service"); err == nil && !active {
		if _, err := h.Stat(h.SysfsPath("bus", "pci", "devices")); err == nil && len(cards) > 0 {
			warns = append(warns, "host nvidia-vgpu-mgr.service is not active (run 'sudo geforce-sriov activate')")
		}
	}

	ourCount := 0
	hasLargeVFBAR1 := false
	for _, a := range detail.HostPCIs {
		card, ours := vfToCard[a.VF]
		if !ours && !a.ViaMapping {
			continue
		}
		ourCount++
		if ours && VFNeedsOVMFMMIO64(h, cfg, card.PF, a.VF) {
			hasLargeVFBAR1 = true
		}

		if detail.Hypervisor == HypervisorProxmox && !a.ViaArgs && a.MdevType == 0 {
			errs = append(errs, fmt.Sprintf("%s (%s): missing mdev=nvidia-<type> on Proxmox hostpci line; run 'sudo geforce-sriov vm attach %s --vf %s'", a.Slot, a.VF, detail.ID, a.VF))
		}
		if detail.Hypervisor == HypervisorProxmox && !a.ViaArgs && !a.PCIe {
			warns = append(warns, fmt.Sprintf("%s (%s): pcie=1 is not set", a.Slot, a.VF))
		}
		if detail.Hypervisor == HypervisorLibvirt && a.Managed {
			errs = append(errs, fmt.Sprintf("%s (%s): libvirt hostdev has managed='yes' (must be managed='no'); run 'sudo geforce-sriov vm attach %s --vf %s'", a.Slot, a.VF, detail.ID, a.VF))
		}

		// Check cross-VM VF sharing.
		for _, other := range allVMs {
			if other.ID == detail.ID && other.Hypervisor == detail.Hypervisor {
				continue
			}
			for _, oa := range other.HostPCIs {
				if oa.VF != a.VF {
					continue
				}
				if other.Running {
					errs = append(errs, fmt.Sprintf("VF %s is currently held by running VM '%s'", a.VF, other.ID))
				} else {
					warns = append(warns, fmt.Sprintf("VF %s is also referenced by stopped VM '%s' (do not run both simultaneously)", a.VF, other.ID))
				}
			}
		}

		// Inspect sysfs VF state when present.
		if ours {
			drv := ReadVFDriver(h, a.VF)
			if drv != "" && drv != "nvidia" && drv != "vfio-pci" {
				errs = append(errs, fmt.Sprintf("VF %s is bound to %q instead of nvidia/vfio-pci", a.VF, drv))
			}
			if pwr := ReadVFPowerControl(h, a.VF); pwr != "" && pwr != "on" {
				warns = append(warns, fmt.Sprintf("VF %s power/control is %q (expected 'on')", a.VF, pwr))
			}
			curType := ReadVFCurrentType(h, a.VF)
			wantType := a.MdevType
			if wantType == 0 {
				wantType = PlannedTypeForVF(h, cfg, card, a.VF)
			}
			if detail.Hypervisor == HypervisorLibvirt && curType == 0 && wantType > 0 {
				warns = append(warns, fmt.Sprintf("VF %s current_vgpu_type is 0 in sysfs (expected %d before starting libvirt domain)", a.VF, wantType))
			}
		}
	}

	if (hasLargeVFBAR1 || ourCount >= 2) && !detail.HasOVMFMMIO64 {
		warns = append(warns, FormatOVMFMMIO64Warning(detail.Hypervisor, &detail.VMInfo, mmio64Reason(hasLargeVFBAR1, ourCount >= 2)))
	}

	if ourCount == 0 {
		fmt.Fprintf(stdout, "VM %s (%s): no vGPU VF attached yet. Next: sudo geforce-sriov vm attach %s\n", detail.ID, vmStateLabel(detail.VMInfo), detail.ID)
	}
	for _, w := range warns {
		fmt.Fprintf(stdout, "WARN  %s\n", w)
	}
	for _, e := range errs {
		fmt.Fprintf(stdout, "ERROR %s\n", e)
	}
	if len(errs) > 0 {
		return ExitFail
	}
	if ourCount > 0 {
		fmt.Fprintf(stdout, "OK    VM %s (%s): %d vGPU VF(s) checked, no blocking errors.\n", detail.ID, vmStateLabel(detail.VMInfo), ourCount)
	}
	return ExitOK
}

// --- vm attach [<VM>] ---

func cmdAttach(ctx context.Context, h sys.Host, cfg config.Config, defaultHV string, args []string, stdout, stderr io.Writer) int {
	fs := flag.NewFlagSet("vm attach", flag.ContinueOnError)
	fs.SetOutput(stderr)
	hv := fs.String("hypervisor", defaultHV, "hypervisor backend (proxmox, libvirt, qemu)")
	vfStr := fs.String("vf", "", "specific VF PCI address (e.g. 0000:01:00.4)")
	typeID := fs.Int("type", 0, "vGPU type ID (e.g. 1519)")
	gpuStr := fs.String("gpu", "", "GPU PF PCI address")
	printOnly := fs.Bool("print", false, "print hypervisor attach snippet without modifying any VM")
	setLocaltime := fs.Bool("localtime", false, "set localtime=1 on Windows Proxmox VMs")
	isoPath := fs.String("iso", "", "optional guest-tools ISO path/volid to attach alongside the VF")
	noGuestTools := fs.Bool("no-guest-tools", false, "do not attach the guest-tools ISO automatically")

	valFlags := map[string]bool{
		"--hypervisor": true, "--vf": true, "--type": true,
		"--gpu": true, "--iso": true,
	}
	if err := fs.Parse(reorderFlags(args, valFlags)); err != nil {
		return ExitUsage
	}

	backend, err := DetectBackend(h, *hv)
	if err != nil {
		fmt.Fprintf(stderr, "geforce-sriov: %v\n", err)
		return ExitUsage
	}

	cards := DiscoverCards(h, cfg)
	var vmRef string
	if fs.NArg() > 0 {
		vmRef = fs.Arg(0)
	}

	if !*printOnly && vmRef == "" {
		if backend.Kind() == HypervisorGenericKVM {
			*printOnly = true
		} else {
			fmt.Fprintln(stderr, "geforce-sriov: vm attach requires a VM ID/name (or pass --print)")
			return ExitUsage
		}
	}

	// Resolve target VM (if named and not pure snippet mode without VM).
	var detail *VMDetail
	if vmRef != "" {
		d, err := backend.GetVM(ctx, vmRef)
		if err != nil {
			if !*printOnly {
				fmt.Fprintf(stderr, "geforce-sriov: %v\n", err)
				return exitCodeForVMError(err)
			}
		} else {
			detail = d
		}
	}

	allVMs, _ := backend.ListVMs(ctx)

	// Resolve card and VF.
	card, vf, err := resolveCardAndVF(cards, allVMs, *gpuStr, *vfStr)
	if err != nil {
		fmt.Fprintf(stderr, "geforce-sriov: %v\n", err)
		return ExitRefused
	}

	vgpuType := *typeID
	if vgpuType == 0 {
		vgpuType = PlannedTypeForVF(h, cfg, card, vf)
	}

	if *printOnly {
		var info *VMInfo
		if detail != nil {
			info = &detail.VMInfo
		}
		snippet := backend.PrintAttachSnippet(info, vf, vgpuType, *isoPath)
		if !strings.Contains(snippet, "X-PciMmio64Mb") && (info == nil || !info.HasOVMFMMIO64) &&
			(VFNeedsOVMFMMIO64(h, cfg, card.PF, vf) || vmHasMultipleVFsAfter(info, vf)) {
			if snippet != "" && !strings.HasSuffix(snippet, "\n") {
				snippet += "\n"
			}
			snippet += FormatOVMFMMIO64Snippet(backend.Kind(), info)
		}
		fmt.Fprint(stdout, snippet)
		return ExitOK
	}

	// Policy checks: hard-refuse running VM conflict; warn + proceed for homelab flexibility.
	policyRes, err := CheckVFAttachPolicy(detail, allVMs, card, vf)
	if err != nil {
		fmt.Fprintf(stderr, "geforce-sriov: refused: %v\n", err)
		return ExitRefused
	}
	for _, w := range policyRes.Warnings {
		fmt.Fprintln(stderr, w)
	}

	attachISO := *isoPath
	if attachISO == "" && !*noGuestTools && cfg.GuestTools && backend.Kind() == HypervisorProxmox {
		if loc, err := LocateGuestISO(ctx, h, cfg, ""); err == nil {
			if _, statErr := h.Stat(loc.Path); statErr == nil {
				attachISO = loc.VMRef()
			}
		}
	}

	res, err := backend.AttachVF(ctx, detail.ID, AttachOpts{
		VF:           vf,
		VGPU:         vgpuType,
		SetLocaltime: *setLocaltime,
		ISOPath:      attachISO,
	})
	if err != nil {
		if res != nil && res.Snippet != "" {
			fmt.Fprint(stdout, res.Snippet)
		}
		fmt.Fprintf(stderr, "geforce-sriov: %v\n", err)
		if errors.Is(err, ErrUnsupportedOp) {
			return ExitRefused
		}
		return ExitFail
	}

	for _, w := range res.Warnings {
		fmt.Fprintln(stderr, w)
	}
	if !detail.HasOVMFMMIO64 {
		largeBAR1 := VFNeedsOVMFMMIO64(h, cfg, card.PF, vf)
		if !largeBAR1 {
			vfToPF := make(map[devices.BDF]devices.BDF)
			for _, c := range cards {
				for _, v := range c.VFs {
					vfToPF[v] = c.PF
				}
			}
			for _, a := range detail.HostPCIs {
				if VFNeedsOVMFMMIO64(h, cfg, vfToPF[a.VF], a.VF) {
					largeBAR1 = true
					break
				}
			}
		}
		multiVF := vmHasMultipleVFsAfter(&detail.VMInfo, vf)
		if largeBAR1 || multiVF {
			fmt.Fprintf(stderr, "hint: %s\n", FormatOVMFMMIO64Warning(detail.Hypervisor, &detail.VMInfo, mmio64Reason(largeBAR1, multiVF)))
		}
	}
	if !res.Changed {
		fmt.Fprintf(stdout, "VM %s already has VF %s (type %d) on %s; nothing changed.\n", detail.ID, res.VF, res.VGPU, res.Slot)
		return ExitOK
	}
	action := "attached"
	if res.Updated {
		action = "updated"
	}
	fmt.Fprintf(stdout, "VM %s: %s VF %s (vGPU type %d) on %s\n", detail.ID, action, res.VF, res.VGPU, res.Slot)
	if res.BackupPath != "" {
		fmt.Fprintf(stdout, "Backup saved: %s\n", res.BackupPath)
		if res.RestoreCmd != "" {
			fmt.Fprintf(stdout, "Restore with: %s\n", res.RestoreCmd)
		}
	}
	return ExitOK
}

// --- vm detach <VM> ---

func cmdDetach(ctx context.Context, h sys.Host, cfg config.Config, defaultHV string, args []string, stdout, stderr io.Writer) int {
	fs := flag.NewFlagSet("vm detach", flag.ContinueOnError)
	fs.SetOutput(stderr)
	hv := fs.String("hypervisor", defaultHV, "hypervisor backend (proxmox, libvirt, qemu)")
	vfStr := fs.String("vf", "", "specific VF PCI address to detach")
	all := fs.Bool("all", false, "detach all vGPU VFs from this VM")
	gpuStr := fs.String("gpu", "", "restrict detach to VFs of this GPU PF")
	ejectISO := fs.Bool("eject-iso", false, "also eject guest-tools ISO if no vGPU VFs remain")

	valFlags := map[string]bool{"--hypervisor": true, "--vf": true, "--gpu": true}
	if err := fs.Parse(reorderFlags(args, valFlags)); err != nil {
		return ExitUsage
	}
	if fs.NArg() < 1 {
		fmt.Fprintln(stderr, "geforce-sriov: vm detach requires a VM ID or name (usage: geforce-sriov vm detach <VM> [--vf ADDR | --all])")
		return ExitUsage
	}
	if *vfStr != "" && *all {
		fmt.Fprintln(stderr, "geforce-sriov: use either --vf or --all, not both")
		return ExitUsage
	}

	backend, err := DetectBackend(h, *hv)
	if err != nil {
		fmt.Fprintf(stderr, "geforce-sriov: %v\n", err)
		return ExitUsage
	}

	detail, err := backend.GetVM(ctx, fs.Arg(0))
	if err != nil {
		fmt.Fprintf(stderr, "geforce-sriov: %v\n", err)
		return exitCodeForVMError(err)
	}

	var opts DetachOpts
	opts.All = *all
	opts.EjectISO = *ejectISO

	if *vfStr != "" {
		bdf, err := devices.ParseBDF(*vfStr)
		if err != nil {
			fmt.Fprintf(stderr, "geforce-sriov: invalid --vf %q: %v\n", *vfStr, err)
			return ExitUsage
		}
		opts.VF = &bdf
	} else {
		cards := DiscoverCards(h, cfg)
		owned := make(map[devices.BDF]bool)
		var filterPF *devices.BDF
		if *gpuStr != "" {
			pf, err := devices.ParsePF(*gpuStr)
			if err != nil {
				fmt.Fprintf(stderr, "geforce-sriov: invalid --gpu %q: %v\n", *gpuStr, err)
				return ExitUsage
			}
			filterPF = &pf
		}
		for _, c := range cards {
			if filterPF != nil && c.PF != *filterPF {
				continue
			}
			for _, vf := range c.VFs {
				owned[vf] = true
			}
		}
		if len(owned) > 0 {
			opts.OwnedVFs = owned
		}
		// When multiple VFs are attached and neither --vf nor --all is given, refuse
		// with a self-describing error listing each attached VF and slot.
		if !*all {
			var matched []Attachment
			for _, a := range detail.HostPCIs {
				if len(opts.OwnedVFs) == 0 || opts.OwnedVFs[a.VF] {
					matched = append(matched, a)
				}
			}
			if len(matched) > 1 {
				var sb strings.Builder
				fmt.Fprintf(&sb, "geforce-sriov: VM '%s' has %d vGPU VFs attached; specify --vf <ADDR> or --all:\n", detail.ID, len(matched))
				for _, a := range matched {
					slot := a.Slot
					if slot == "" {
						slot = "hostdev"
					}
					if a.MdevType > 0 {
						fmt.Fprintf(&sb, "  %s: %s (type %d)\n", slot, a.VF, a.MdevType)
					} else {
						fmt.Fprintf(&sb, "  %s: %s\n", slot, a.VF)
					}
				}
				fmt.Fprint(stderr, sb.String())
				return ExitRefused
			}
		}
	}

	res, err := backend.DetachVF(ctx, detail.ID, opts)
	if err != nil {
		fmt.Fprintf(stderr, "geforce-sriov: %v\n", err)
		return ExitRefused
	}
	for _, w := range res.Warnings {
		fmt.Fprintln(stderr, w)
	}
	if !res.Changed {
		fmt.Fprintf(stdout, "VM %s has no matching vGPU VF; nothing changed.\n", detail.ID)
		return ExitOK
	}

	// Best-effort reset of detached VFs to type 0 if no other VM references them.
	allVMs, _ := backend.ListVMs(ctx)
	for _, rem := range res.Removed {
		fmt.Fprintf(stdout, "VM %s: detached VF %s (%s)\n", detail.ID, rem.VF, rem.Slot)
		if !vfReferencedByOtherVM(allVMs, detail.ID, detail.Hypervisor, rem.VF) && ReadVFCurrentType(h, rem.VF) > 0 {
			_ = WriteVFCurrentType(h, rem.VF, 0)
		}
	}
	if res.BackupPath != "" {
		fmt.Fprintf(stdout, "Backup saved: %s\n", res.BackupPath)
		if res.RestoreCmd != "" {
			fmt.Fprintf(stdout, "Restore with: %s\n", res.RestoreCmd)
		}
	}
	return ExitOK
}

// --- vm iso [<VM>] ---

func cmdISO(ctx context.Context, h sys.Host, cfg config.Config, defaultHV string, args []string, stdout, stderr io.Writer) int {
	fs := flag.NewFlagSet("vm iso", flag.ContinueOnError)
	fs.SetOutput(stderr)
	hv := fs.String("hypervisor", defaultHV, "hypervisor backend (proxmox, libvirt, qemu)")
	eject := fs.Bool("eject", false, "eject the guest-tools ISO from the VM")
	isoFlag := fs.String("iso", "", "explicit ISO path or Proxmox storage volume ID")
	storage := fs.String("storage", "", "Proxmox ISO storage name (default from config or 'local')")
	build := fs.Bool("build", false, "build the combined guest-tools ISO before attaching")
	gtDir := fs.String("guest-tools-dir", "", "guest-tools source directory for --build (auto-detected if omitted)")
	linDrv := fs.String("linux-driver", "", "extracted Linux guest driver installer for --build")
	winDrv := fs.String("windows-driver", "", "extracted Windows guest driver installer for --build")
	printOnly := fs.Bool("print", false, "print hypervisor ISO attach snippet without modifying any VM")

	valFlags := map[string]bool{
		"--hypervisor": true, "--iso": true, "--storage": true,
		"--guest-tools-dir": true, "--linux-driver": true, "--windows-driver": true,
	}
	if err := fs.Parse(reorderFlags(args, valFlags)); err != nil {
		return ExitUsage
	}

	backend, err := DetectBackend(h, *hv)
	if err != nil {
		fmt.Fprintf(stderr, "geforce-sriov: %v\n", err)
		return ExitUsage
	}

	isoRef := *isoFlag
	if *build {
		resolvedGTDir := *gtDir
		if resolvedGTDir == "" {
			resolvedGTDir = FindGuestToolsDir(h)
		}
		bopts := BuildISOOpts{
			GuestToolsDir: resolvedGTDir,
			OutputPath:    *isoFlag,
			Storage:       *storage,
		}
		if *linDrv != "" {
			bopts.LinuxDriver = &GuestDriverFile{Path: *linDrv}
		}
		if *winDrv != "" {
			bopts.WindowsDriver = &GuestDriverFile{Path: *winDrv}
		}
		built, err := BuildGuestISO(ctx, h, cfg, bopts)
		if err != nil {
			fmt.Fprintf(stderr, "geforce-sriov: build guest-tools ISO: %v\n", err)
			return ExitFail
		}
		fmt.Fprintf(stdout, "Built guest-tools ISO (%s): %s (sha256=%s)\n", built.Tool, built.Location.Path, built.SHA256)
		isoRef = built.Location.VMRef()
		if fs.NArg() == 0 && !*printOnly {
			return ExitOK
		}
	}

	if *printOnly {
		if isoRef == "" {
			if loc, err := LocateGuestISO(ctx, h, cfg, *storage); err == nil {
				isoRef = loc.VMRef()
			} else {
				isoRef = DefaultGuestISOPath
			}
		}
		var info *VMInfo
		if fs.NArg() > 0 {
			if d, err := backend.GetVM(ctx, fs.Arg(0)); err == nil {
				info = &d.VMInfo
			}
		}
		fmt.Fprint(stdout, backend.PrintISOSnippet(info, isoRef))
		return ExitOK
	}

	if fs.NArg() < 1 {
		fmt.Fprintln(stderr, "geforce-sriov: vm iso requires a VM ID/name (or pass --build / --print)")
		return ExitUsage
	}

	detail, err := backend.GetVM(ctx, fs.Arg(0))
	if err != nil {
		fmt.Fprintf(stderr, "geforce-sriov: %v\n", err)
		return exitCodeForVMError(err)
	}

	if *eject {
		res, err := backend.DetachISO(ctx, detail.ID)
		if err != nil {
			fmt.Fprintf(stderr, "geforce-sriov: %v\n", err)
			return ExitFail
		}
		for _, w := range res.Warnings {
			fmt.Fprintln(stderr, w)
		}
		if !res.Changed {
			fmt.Fprintf(stdout, "VM %s has no guest-tools ISO mounted; nothing changed.\n", detail.ID)
			return ExitOK
		}
		fmt.Fprintf(stdout, "VM %s: ejected guest-tools ISO from %s\n", detail.ID, res.Slot)
		if res.BackupPath != "" {
			fmt.Fprintf(stdout, "Backup saved: %s\n", res.BackupPath)
		}
		return ExitOK
	}

	if isoRef == "" {
		loc, err := LocateGuestISO(ctx, h, cfg, *storage)
		if err != nil {
			fmt.Fprintf(stderr, "geforce-sriov: %v\n", err)
			return ExitRefused
		}
		if _, err := h.Stat(loc.Path); err != nil {
			fmt.Fprintf(stderr, "geforce-sriov: guest-tools ISO not found at %s (build it with 'geforce-sriov vm iso --build' or pass --iso PATH)\n", loc.Path)
			return ExitRefused
		}
		isoRef = loc.VMRef()
	}

	res, err := backend.AttachISO(ctx, detail.ID, isoRef)
	if err != nil {
		if res != nil && res.Snippet != "" {
			fmt.Fprint(stdout, res.Snippet)
		}
		fmt.Fprintf(stderr, "geforce-sriov: %v\n", err)
		if errors.Is(err, ErrUnsupportedOp) {
			return ExitRefused
		}
		return ExitFail
	}
	for _, w := range res.Warnings {
		fmt.Fprintln(stderr, w)
	}
	if !res.Changed {
		fmt.Fprintf(stdout, "VM %s already has the guest-tools ISO mounted in %s; nothing changed.\n", detail.ID, res.Slot)
		return ExitOK
	}
	fmt.Fprintf(stdout, "VM %s: attached guest-tools ISO (%s) to %s\n", detail.ID, res.ISOPath, res.Slot)
	if res.BackupPath != "" {
		fmt.Fprintf(stdout, "Backup saved: %s\n", res.BackupPath)
		if res.RestoreCmd != "" {
			fmt.Fprintf(stdout, "Restore with: %s\n", res.RestoreCmd)
		}
	}
	return ExitOK
}

// --- vm types [--gpu ADDR] ---

func cmdTypes(_ context.Context, h sys.Host, cfg config.Config, args []string, stdout, stderr io.Writer) int {
	fs := flag.NewFlagSet("vm types", flag.ContinueOnError)
	fs.SetOutput(stderr)
	gpuStr := fs.String("gpu", "", "show vGPU types for one GPU PF PCI address")
	if err := fs.Parse(reorderFlags(args, map[string]bool{"--gpu": true})); err != nil {
		return ExitUsage
	}

	cards := DiscoverCards(h, cfg)
	if *gpuStr != "" {
		pf, err := devices.ParsePF(*gpuStr)
		if err != nil {
			fmt.Fprintf(stderr, "geforce-sriov: invalid --gpu %q: %v\n", *gpuStr, err)
			return ExitUsage
		}
		var filtered []CardVFs
		for _, c := range cards {
			if c.PF == pf {
				filtered = append(filtered, c)
			}
		}
		if len(filtered) == 0 {
			filtered = append(filtered, CardVFs{PF: pf, Device: readPCIDevice(h, pf), VFs: ReadPFVFs(h, pf)})
		}
		cards = filtered
	}

	if len(cards) == 0 {
		fmt.Fprintln(stdout, "No GPUs found. Run: sudo geforce-sriov setup")
		return ExitOK
	}

	for i, c := range cards {
		if i > 0 {
			fmt.Fprintln(stdout)
		}
		label := c.PF.String()
		if c.Device.Name != "" {
			label = fmt.Sprintf("%s (%s)", c.PF, c.Device.Name)
		}
		offers := ListOfferedTypes(h, cfg, c)
		if len(offers) == 0 {
			fmt.Fprintf(stdout, "GPU %s:\n", label)
			fmt.Fprintln(stdout, "  No vGPU types offered yet. Run: sudo geforce-sriov activate")
			continue
		}
		if offers[0].FromXML {
			fmt.Fprintf(stdout, "GPU %s (planned from vgpuConfig.xml; run 'sudo geforce-sriov activate' to apply):\n", label)
		} else {
			fmt.Fprintf(stdout, "GPU %s:\n", label)
		}
		tw := tabwriter.NewWriter(stdout, 0, 0, 2, ' ', 0)
		fmt.Fprintln(tw, "  ID\tNAME\tVRAM\tMAX/CARD\tAVAILABLE\tDEFAULT")
		for _, o := range offers {
			vram := "-"
			if o.VRAMMiB > 0 {
				if o.VRAMMiB%1024 == 0 {
					vram = fmt.Sprintf("%d GiB", o.VRAMMiB/1024)
				} else {
					vram = fmt.Sprintf("%d MiB", o.VRAMMiB)
				}
			}
			maxStr := "-"
			if o.MaxPerCard > 0 {
				maxStr = fmt.Sprintf("%d", o.MaxPerCard)
			}
			availStr := "-"
			if o.Available > 0 {
				availStr = fmt.Sprintf("%d", o.Available)
			}
			defStr := ""
			if o.IsDefault {
				defStr = "*"
			}
			fmt.Fprintf(tw, "  %d\t%s\t%s\t%s\t%s\t%s\n", o.ID, o.Name, vram, maxStr, availStr, defStr)
		}
		_ = tw.Flush()
	}
	return ExitOK
}

// --- helpers ---

func resolveCardAndVF(cards []CardVFs, allVMs []VMInfo, gpuStr, vfStr string) (CardVFs, devices.BDF, error) {
	if vfStr != "" {
		vf, err := devices.ParseBDF(vfStr)
		if err != nil {
			return CardVFs{}, devices.BDF{}, fmt.Errorf("invalid --vf %q: %w", vfStr, err)
		}
		for _, c := range cards {
			for _, candidate := range c.VFs {
				if candidate == vf {
					return c, vf, nil
				}
			}
		}
		// Allow explicit --vf even on a fresh/unactivated host when --print or explicit GPU is given.
		if gpuStr != "" {
			if pf, err := devices.ParsePF(gpuStr); err == nil {
				for _, c := range cards {
					if c.PF == pf {
						return c, vf, nil
					}
				}
				return CardVFs{PF: pf, VFs: []devices.BDF{vf}}, vf, nil
			}
		}
		if len(cards) == 1 {
			return cards[0], vf, nil
		}
		return CardVFs{VFs: []devices.BDF{vf}}, vf, nil
	}

	usedByRunning := make(map[devices.BDF]bool)
	usedByAny := make(map[devices.BDF]bool)
	for _, vm := range allVMs {
		for _, a := range vm.HostPCIs {
			usedByAny[a.VF] = true
			if vm.Running {
				usedByRunning[a.VF] = true
			}
		}
	}

	var card CardVFs
	if gpuStr != "" {
		pf, err := devices.ParsePF(gpuStr)
		if err != nil {
			return CardVFs{}, devices.BDF{}, fmt.Errorf("invalid --gpu %q: %w", gpuStr, err)
		}
		found := false
		for _, c := range cards {
			if c.PF == pf {
				card = c
				found = true
				break
			}
		}
		if !found {
			return CardVFs{}, devices.BDF{}, fmt.Errorf("GPU %s is not a selected GPU with VFs", pf)
		}
	} else {
		if len(cards) == 0 {
			return CardVFs{}, devices.BDF{}, fmt.Errorf("no selected GPU has active VFs (run 'sudo geforce-sriov activate' or specify --vf)")
		}
		if len(cards) > 1 {
			var sb strings.Builder
			sb.WriteString("multiple GPUs present; specify --gpu <ADDR> or --vf <VF>:")
			for _, c := range cards {
				freeCount := 0
				for _, vf := range c.VFs {
					if !usedByAny[vf] {
						freeCount++
					}
				}
				model := c.Device.Name
				if model == "" {
					model = "NVIDIA GPU"
				}
				fmt.Fprintf(&sb, "\n  --gpu %s  %s (%d/%d VFs free)", c.PF, model, freeCount, len(c.VFs))
			}
			return CardVFs{}, devices.BDF{}, errors.New(sb.String())
		}
		card = cards[0]
	}

	if len(card.VFs) == 0 {
		return CardVFs{}, devices.BDF{}, fmt.Errorf("GPU %s has no active VFs (run 'sudo geforce-sriov activate')", card.PF)
	}

	// Prefer a VF not referenced by any VM; fall back to a VF only referenced by stopped VMs.
	for _, vf := range card.VFs {
		if !usedByAny[vf] {
			return card, vf, nil
		}
	}
	for _, vf := range card.VFs {
		if !usedByRunning[vf] {
			return card, vf, nil
		}
	}
	return CardVFs{}, devices.BDF{}, fmt.Errorf("all %d VFs of GPU %s are currently held by running VMs", len(card.VFs), card.PF)
}

func vfReferencedByOtherVM(vms []VMInfo, selfID string, selfHV HypervisorKind, vf devices.BDF) bool {
	for _, vm := range vms {
		if vm.ID == selfID && vm.Hypervisor == selfHV {
			continue
		}
		for _, a := range vm.HostPCIs {
			if a.VF == vf {
				return true
			}
		}
	}
	return false
}

func exitCodeForVMError(err error) int {
	var notFound *ErrVMNotFound
	if errors.As(err, &notFound) {
		return ExitRefused
	}
	return ExitFail
}

func vmStateLabel(vm VMInfo) string {
	if vm.Running {
		return "running"
	}
	if vm.Hypervisor == HypervisorLibvirt {
		return "shut off"
	}
	return "stopped"
}

func formatAttachmentSummary(a Attachment) string {
	switch {
	case a.ViaArgs:
		return "args vfio-pci"
	case a.ViaMapping:
		if a.MdevType > 0 {
			return fmt.Sprintf("mapping=%s,mdev=nvidia-%d", a.MappingName, a.MdevType)
		}
		return fmt.Sprintf("mapping=%s (no mdev=)", a.MappingName)
	case a.MdevType > 0:
		return fmt.Sprintf("%s mdev=nvidia-%d", a.Slot, a.MdevType)
	case a.Managed:
		return "hostdev managed=yes"
	case strings.HasPrefix(a.Slot, "hostpci"):
		return a.Slot + " (no mdev=)"
	default:
		return "hostdev managed=no"
	}
}

func quickAttachmentStatus(vm VMInfo, a Attachment) string {
	if vm.Hypervisor == HypervisorProxmox && !a.ViaArgs && a.MdevType == 0 {
		return "ERROR(no mdev=)"
	}
	if vm.Hypervisor == HypervisorLibvirt && a.Managed {
		return "ERROR(managed=yes)"
	}
	if !IsQ35Machine(vm.Machine) && vm.Machine != "" {
		return "WARN(non-q35)"
	}
	return "ok"
}

func extractLeadingHypervisor(args []string) ([]string, string) {
	var hv string
	var rest []string
	i := 0
	for i < len(args) {
		if args[i] == "--hypervisor" && i+1 < len(args) {
			hv = args[i+1]
			i += 2
			continue
		}
		if strings.HasPrefix(args[i], "--hypervisor=") {
			hv = strings.TrimPrefix(args[i], "--hypervisor=")
			i++
			continue
		}
		rest = append(rest, args[i:]...)
		break
	}
	return rest, hv
}

// reorderFlags moves flags before positional arguments so users can write
// `vm attach 101 --vf 0000:01:00.4` or `vm attach --vf 0000:01:00.4 101`.
func reorderFlags(args []string, valueFlags map[string]bool) []string {
	var flags, pos []string
	for i := 0; i < len(args); i++ {
		a := args[i]
		if a == "--" {
			pos = append(pos, args[i+1:]...)
			break
		}
		if strings.HasPrefix(a, "-") && a != "-" {
			flags = append(flags, a)
			if !strings.Contains(a, "=") && valueFlags[a] && i+1 < len(args) {
				i++
				flags = append(flags, args[i])
			}
			continue
		}
		pos = append(pos, a)
	}
	return append(flags, pos...)
}
