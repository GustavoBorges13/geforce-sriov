// SPDX-License-Identifier: MIT

package status

import (
	"context"
	"flag"
	"fmt"
	"io"
	"strconv"
	"strings"

	"github.com/noon-at-cgn/geforce-sriov/internal/activate"
	"github.com/noon-at-cgn/geforce-sriov/internal/config"
	"github.com/noon-at-cgn/geforce-sriov/internal/devices"
	"github.com/noon-at-cgn/geforce-sriov/internal/driver"
	"github.com/noon-at-cgn/geforce-sriov/internal/sys"
	"github.com/noon-at-cgn/geforce-sriov/internal/vm"
)

// CheckOptions configures EvaluateCheck and RunCheck.
type CheckOptions struct {
	GPU         string
	DaemonReady bool
	ConfigPath  string
}

// CheckItem describes one individual host or VF readiness check.
type CheckItem struct {
	OK      bool
	Warn    bool
	Subject string
	Detail  string
	Fix     string
}

// CheckResult is the structured result of EvaluateCheck.
type CheckResult struct {
	Ready    bool
	ExitCode int
	Items    []CheckItem
}

// RunCheckArgs parses CLI flags for `geforce-sriov check` and runs RunCheck.
func RunCheckArgs(ctx context.Context, h sys.Host, args []string, stdout, stderr io.Writer) int {
	fs := flag.NewFlagSet("check", flag.ContinueOnError)
	fs.SetOutput(stderr)
	var opts CheckOptions
	fs.StringVar(&opts.GPU, "gpu", "", "check only one GPU PCI address")
	fs.BoolVar(&opts.DaemonReady, "daemon-ready", false, "verify pre-daemon VF readiness (for nvidia-vgpud ExecStartPre)")
	fs.StringVar(&opts.ConfigPath, "config", "", "override config file path")

	if err := fs.Parse(reorderFlags(args, map[string]bool{
		"--gpu":    true,
		"--config": true,
	})); err != nil {
		if err == flag.ErrHelp {
			return ExitOK
		}
		return ExitUsage
	}
	if fs.NArg() > 0 {
		fmt.Fprintf(stderr, "geforce-sriov check: unexpected argument %q\n", fs.Arg(0))
		fmt.Fprintln(stderr, "Usage: geforce-sriov check [--gpu ADDR] [--daemon-ready]")
		return ExitUsage
	}
	return RunCheck(ctx, h, opts, stdout, stderr)
}

// RunCheck runs read-only readiness checks (no root, no lock).
// Exit codes: 0 ready, 1 not ready, 2 usage error, 3 config error.
func RunCheck(ctx context.Context, h sys.Host, opts CheckOptions, stdout, stderr io.Writer) int {
	res := EvaluateCheck(ctx, h, opts)
	if res.ExitCode == ExitUsage {
		for _, item := range res.Items {
			if !item.OK {
				fmt.Fprintf(stderr, "geforce-sriov check: %s: %s\n", item.Subject, item.Detail)
			}
		}
		return ExitUsage
	}

	for _, item := range res.Items {
		tag := "OK  "
		if !item.OK {
			if item.Warn {
				tag = "WARN"
			} else {
				tag = "FAIL"
			}
		}
		fmt.Fprintf(stdout, "[%s] %s: %s\n", tag, item.Subject, item.Detail)
		if !item.OK && item.Fix != "" {
			fmt.Fprintf(stdout, "       Fix: %s\n", item.Fix)
		}
	}

	if res.Ready {
		if opts.DaemonReady {
			fmt.Fprintln(stdout, "READY (daemon-ready)")
		} else {
			// UX6 fix: always show VM placeholder so copy-paste does not fail with exit 2.
			fmt.Fprintln(stdout, "READY. Run 'geforce-sriov vm check <VM>' to verify a guest VM's attachment.")
		}
	} else {
		fmt.Fprintln(stdout, "NOT READY")
	}
	return res.ExitCode
}

// EvaluateCheck performs every read-only check without side effects or locks.
func EvaluateCheck(ctx context.Context, h sys.Host, opts CheckOptions) CheckResult {
	var items []CheckItem
	add := func(ok bool, subject, detail, fix string) {
		items = append(items, CheckItem{OK: ok, Subject: subject, Detail: detail, Fix: fix})
	}

	var filterBDF *devices.BDF
	if opts.GPU != "" {
		b, err := devices.ParseBDF(opts.GPU)
		if err != nil {
			add(false, "gpu", fmt.Sprintf("invalid PCI address %q: %v", opts.GPU, err), "")
			return CheckResult{Ready: false, ExitCode: ExitUsage, Items: items}
		}
		filterBDF = &b
	}

	// 1. Kernel skip flag.
	if hasKernelSkip(h) {
		add(false, "boot", "geforce_sriov.skip is set on the kernel command line",
			"reboot without geforce_sriov.skip on the kernel command line")
		return CheckResult{Ready: false, ExitCode: ExitFail, Items: items}
	}
	add(true, "boot", "geforce_sriov.skip is not set", "")

	// 2. Configuration validity (exit 3 on config error).
	cfg, hasCfg, _, cfgErr := loadConfig(h, opts.ConfigPath)
	if cfgErr != nil {
		add(false, "config", cfgErr.Error(), "sudo geforce-sriov setup")
		return CheckResult{Ready: false, ExitCode: ExitRefused, Items: items}
	}
	if !hasCfg || len(cfg.BDFs) == 0 {
		add(false, "config", "no GPUs configured in /etc/geforce-sriov/config", "sudo geforce-sriov setup")
		return CheckResult{Ready: false, ExitCode: ExitRefused, Items: items}
	}
	if filterBDF != nil && !cfg.HasCard(*filterBDF) {
		add(false, "config", fmt.Sprintf("%s is not in selected bdfs", filterBDF.String()),
			fmt.Sprintf("run 'sudo geforce-sriov setup' interactively to add %s, or pass all desired GPUs with '--gpu <ADDR1>,<ADDR2>'", filterBDF.String()))
		return CheckResult{Ready: false, ExitCode: ExitRefused, Items: items}
	}
	bootBDFs := make(map[devices.BDF]bool)
	for _, pf := range cfg.BDFs {
		if card := activate.InspectCard(h, pf); card.Present && card.BootVGA {
			bootBDFs[pf] = true
		}
	}
	if err := cfg.ValidateForHost(bootBDFs); err != nil {
		add(false, "config", err.Error(), "sudo geforce-sriov setup")
		return CheckResult{Ready: false, ExitCode: ExitRefused, Items: items}
	}
	add(true, "config", fmt.Sprintf("%d selected GPU(s)", len(cfg.BDFs)), "")

	failed := false
	fail := func(subject, detail, fix string) {
		failed = true
		add(false, subject, detail, fix)
	}

	// 3. prepare-attempt lock (same boot).
	if active, reason := sameBootPrepareAttempt(h); active {
		fail("prepare-attempt", fmt.Sprintf("activation lock set from this boot (%s)", reason),
			"cold power cycle the host, or clear after inspection with 'sudo geforce-sriov activate --clear-lock'")
	} else {
		add(true, "prepare-attempt", "no same-boot activation lock", "")
	}

	// 4. /run/geforce-sriov/activating marker.
	// In --daemon-ready mode, nvidia-vgpud starts between --before-daemons and --after-daemons,
	// so activating is expected and must not block daemon start.
	if !opts.DaemonReady {
		if pathExists(h, rootRel(h, config.ActivatingPath)) {
			fail("activating", fmt.Sprintf("%s exists (activation running or did not finish)", config.ActivatingPath),
				"sudo geforce-sriov activate")
		} else {
			add(true, "activating", "no activation in progress", "")
		}
	}

	// 5. CPU-RM invariant: NVreg_EnableGpuFirmware=0.
	nvidiaLoaded, gspOff, gspRaw := readGSPState(h)
	if !gspOff {
		detail := "NVreg_EnableGpuFirmware=0 is not configured"
		if nvidiaLoaded && gspRaw != "" {
			detail = fmt.Sprintf("NVreg_EnableGpuFirmware=%s (CPU-RM requires 0)", gspRaw)
		}
		fail("cpu-rm", detail, "sudo geforce-sriov rebuild and reboot")
	} else {
		add(true, "cpu-rm", "NVreg_EnableGpuFirmware=0 (CPU-RM active)", "")
	}

	// 5b. Defensive UVM HMM check when nvidia_uvm is loaded on the host.
	if !opts.DaemonReady {
		checkUVMDisableHMM(h, &items)
	}

	// 6. Installed vs recorded nvidia.ko SHA-256 (catches dkms autoinstall overwrite).
	kver, _ := h.KernelRelease()
	rec, hasRec := loadBuildRecord(h, kver)
	drifted, reason := detectModuleDrift(h, kver, rec, hasRec)
	if drifted {
		fail("driver-module", reason, "sudo geforce-sriov rebuild")
	} else if hasRec {
		add(true, "driver-module", fmt.Sprintf("nvidia.ko matches build record for %s", kver), "")
	} else {
		add(true, "driver-module", "no build record present", "")
	}

	// 6b. Installed-kernel visibility: warn if any installed kernel with headers lacks
	// a matching patched nvidia.ko (surfaces in both `check` and `status --verbose`).
	if !opts.DaemonReady && hasRec {
		var needRebuild []string
		for _, k := range driver.ListInstalledKernels(h) {
			if !k.HasHeaders {
				continue
			}
			if k.Release == kver && !drifted {
				continue
			}
			if k.ModulePath == "" {
				needRebuild = append(needRebuild, k.Release+" (no nvidia.ko)")
			} else if !k.RecordMatches {
				needRebuild = append(needRebuild, k.Release+" (build record mismatch)")
			}
		}
		if len(needRebuild) > 0 {
			items = append(items, CheckItem{
				OK:      false,
				Warn:    true,
				Subject: "kernels",
				Detail:  fmt.Sprintf("installed kernel(s) with headers need patched nvidia.ko: %s", strings.Join(needRebuild, ", ")),
				Fix:     "sudo geforce-sriov rebuild --all",
			})
		}
	}

	// 7. Scaled type-table record verification.
	checkTypeTable(h, &items, &failed)

	// 7b. P2P prerequisites (ReBAR >= 1 GiB, upstream PCIe ACS disabled).
	// Under D-DEFAULT-DC-WS, default p2p=on is silent on 1-GPU hosts; still check
	// prerequisites whenever 2+ GPUs are configured or p2p=cross is explicitly selected.
	if !opts.DaemonReady && cfg.P2PEnabled() && (len(cfg.BDFs) >= 2 || cfg.P2PMode() == config.P2PCross) {
		checkP2PPrerequisites(h, cfg, &items)
	}

	// 8. Per-GPU and per-VF checks.
	targetBDFs := cfg.BDFs
	if filterBDF != nil {
		targetBDFs = []devices.BDF{*filterBDF}
	}

	for _, pf := range targetBDFs {
		card := activate.InspectCard(h, pf)
		if !card.Present {
			fail(pf.String(), "GPU PCI device not found in sysfs", "check PCIe seating or run 'sudo geforce-sriov setup'")
			continue
		}

		// D177 / D182: detect equal-share or fixed-share on GPUs with host display or host CUDA.
		if !opts.DaemonReady && cfg.HostUseOn(pf, card.BootVGA) {
			cfgPol := cfg.SchedulerFor(pf)
			livePol := readLiveScheduler(ctx, h, pf)
			var badPol config.SchedulerPolicy
			var source string
			switch {
			case isShareScheduler(livePol):
				badPol = livePol
				source = "active"
			case isShareScheduler(cfgPol):
				badPol = cfgPol
				source = "configured"
			}
			if badPol != "" {
				fix := fmt.Sprintf("sudo geforce-sriov setup --scheduler %s=best-effort", pf)
				if cfg.KeepBootDisplay() && card.BootVGA {
					fail(pf.String(),
						fmt.Sprintf("boot display GPU has %s %s scheduler (NVIDIA display channels fail to schedule under equal-share/fixed-share)", source, badPol),
						fix)
				} else {
					items = append(items, CheckItem{
						OK:      false,
						Warn:    true,
						Subject: pf.String(),
						Detail:  fmt.Sprintf("host CUDA GPU has %s %s scheduler (NVIDIA refuses host CUDA contexts with error 401 under equal-share/fixed-share)", source, badPol),
						Fix:     fix,
					})
				}
			}
		}
		vfs := activate.ListVFs(h, pf)
		wantVFs := cfg.VFsFor(pf)
		if len(vfs) == 0 {
			fail(pf.String(), fmt.Sprintf("0 of %d configured VFs present", wantVFs), "sudo geforce-sriov activate")
			continue
		}
		if len(vfs) < wantVFs {
			fail(pf.String(), fmt.Sprintf("%d of %d configured VFs present", len(vfs), wantVFs), "sudo geforce-sriov activate")
		} else {
			add(true, pf.String(), fmt.Sprintf("%d/%d VFs present", len(vfs), wantVFs), "")
		}

		mixedTypes := cfg.VFTypesFor(pf)
		cardType := cfg.TypeFor(pf)

		// Verify vGPU heterogeneous mixed-size mode (via nvidia-smi -q first) is active when vf_types is configured.
		if !opts.DaemonReady && len(mixedTypes) > 0 && nvidiaLoaded {
			if ghm, ok := readLiveHeterogeneousMode(ctx, h, pf); ok {
				if strings.EqualFold(ghm, "Enabled") {
					add(true, pf.String()+"-mixed-size", "vGPU heterogeneous mode is Enabled", "")
				} else {
					fail(pf.String()+"-mixed-size",
						fmt.Sprintf("vf_types configured but vGPU heterogeneous mode is %q (expected Enabled)", ghm),
						"sudo geforce-sriov activate")
				}
			}
		}

		for idx, vf := range vfs {
			vfAddr := vf.String()
			drv := vm.ReadVFDriver(h, vf)
			if drv != "nvidia" {
				fail(vfAddr, fmt.Sprintf("driver is %q (expected nvidia)", drv), "sudo geforce-sriov activate")
				continue
			}

			if opts.DaemonReady {
				add(true, vfAddr, "bound to nvidia", "")
				continue
			}

			pwr := vm.ReadVFPowerControl(h, vf)
			if pwr != "on" {
				fail(vfAddr, fmt.Sprintf("power/control is %q (expected on)", pwr),
					fmt.Sprintf("sudo geforce-sriov retype %s", vfAddr))
				continue
			}

			rt := readVFRuntimeStatus(h, vf)
			if rt != "" && rt != "active" {
				fail(vfAddr, fmt.Sprintf("power/runtime_status is %q (expected active)", rt),
					fmt.Sprintf("sudo geforce-sriov retype %s", vfAddr))
				continue
			}

			wantType := cardType
			if idx < len(mixedTypes) && mixedTypes[idx] > 0 {
				wantType = mixedTypes[idx]
			}
			curType := vm.ReadVFCurrentType(h, vf)

			// Validate configured type against creatable_vgpu_types when sysfs lists them (UX18).
			if wantType > 0 {
				creatable := readCreatableTypes(h, vf)
				if len(creatable) > 0 && !creatable[wantType] {
					suggested := firstCreatableType(creatable)
					fail(vfAddr,
						fmt.Sprintf("configured vGPU type %d is not offered on %s", wantType, pf),
						fmt.Sprintf("sudo geforce-sriov setup --type %s=%d", pf, suggested))
					continue
				}
				if curType != 0 && curType != wantType {
					fail(vfAddr,
						fmt.Sprintf("current_vgpu_type is %d (expected %d)", curType, wantType),
						fmt.Sprintf("sudo geforce-sriov retype %s", vfAddr))
					continue
				}
			}

			detail := "driver=nvidia, power=on"
			if rt != "" {
				detail += ", runtime=" + rt
			}
			if curType > 0 {
				detail += fmt.Sprintf(", type=%d", curType)
			}
			add(true, vfAddr, detail, "")
		}
	}

	_ = ctx
	if failed {
		return CheckResult{Ready: false, ExitCode: ExitFail, Items: items}
	}
	return CheckResult{Ready: true, ExitCode: ExitOK, Items: items}
}

func checkUVMDisableHMM(h sys.Host, items *[]CheckItem) {
	if !moduleLoaded(h, "nvidia_uvm") {
		return
	}
	val, err := sys.ReadTrimmed(h, h.SysfsPath("module", "nvidia_uvm", "parameters", "uvm_disable_hmm"))
	if err != nil || val == "" {
		return
	}
	if strings.EqualFold(val, "Y") || val == "1" {
		*items = append(*items, CheckItem{
			OK:      true,
			Subject: "nvidia-uvm",
			Detail:  fmt.Sprintf("uvm_disable_hmm=%s (HMM disabled)", val),
		})
		return
	}
	*items = append(*items, CheckItem{
		OK:      false,
		Warn:    true,
		Subject: "nvidia-uvm",
		Detail:  fmt.Sprintf("uvm_disable_hmm=%s (HMM enabled; recommended uvm_disable_hmm=1 for host CUDA stability with SR-IOV)", val),
		Fix:     "run 'sudo geforce-sriov setup --skip-driver' and reboot (or reload nvidia_uvm)",
	})
}

func checkTypeTable(h sys.Host, items *[]CheckItem, failed *bool) {
	recPath := rootRel(h, config.TypeTableRecordPath)
	data, err := h.ReadFile(recPath)
	if err != nil {
		*items = append(*items, CheckItem{OK: true, Subject: "type-table", Detail: "using stock vGPU type table"})
		return
	}
	rec, err := config.ParseTypeTableRecord(data)
	if err != nil {
		*failed = true
		*items = append(*items, CheckItem{
			OK:      false,
			Subject: "type-table",
			Detail:  fmt.Sprintf("invalid %s: %v", config.TypeTableRecordPath, err),
			Fix:     "sudo geforce-sriov activate",
		})
		return
	}
	xmlPath := rootRel(h, config.TypeTableXMLPath)
	if !pathExists(h, xmlPath) {
		*failed = true
		*items = append(*items, CheckItem{
			OK:      false,
			Subject: "type-table",
			Detail:  fmt.Sprintf("scaled %s is missing", config.TypeTableXMLPath),
			Fix:     "sudo geforce-sriov activate",
		})
		return
	}
	if rec.OutputSHA256 != "" {
		got, shaErr := sys.FileSHA256(h, xmlPath)
		if shaErr != nil || got != rec.OutputSHA256 {
			*failed = true
			*items = append(*items, CheckItem{
				OK:      false,
				Subject: "type-table",
				Detail:  fmt.Sprintf("%s SHA-256 differs from %s", config.TypeTableXMLPath, config.TypeTableRecordPath),
				Fix:     "sudo geforce-sriov activate",
			})
			return
		}
	}
	*items = append(*items, CheckItem{OK: true, Subject: "type-table", Detail: "scaled vgpuConfig.xml matches type-table record"})
}

func checkP2PPrerequisites(h sys.Host, cfg config.Config, items *[]CheckItem) {
	warned := false
	if len(cfg.BDFs) < 2 {
		warned = true
		*items = append(*items, CheckItem{
			OK:      false,
			Warn:    true,
			Subject: "p2p",
			Detail:  fmt.Sprintf("p2p=%s is enabled, but only %d GPU is configured (requires at least 2 GPUs)", cfg.P2PMode(), len(cfg.BDFs)),
			Fix:     "select at least 2 GPUs or disable with 'sudo geforce-sriov setup --p2p off'",
		})
	}
	for _, pf := range cfg.BDFs {
		card := activate.InspectCard(h, pf)
		if !card.Present {
			continue
		}
		if card.BAR1Known && card.BAR1Size < (uint64(1)<<30) {
			warned = true
			*items = append(*items, CheckItem{
				OK:      false,
				Warn:    true,
				Subject: "p2p-rebar",
				Detail:  fmt.Sprintf("GPU %s has BAR1 %d MiB (< 1 GiB; Resizable BAR disabled)", pf, card.BAR1Size/(1024*1024)),
				Fix:     "enable Resizable BAR (ReBAR) and Above 4G Decoding in BIOS",
			})
		}
	}
	if !warned {
		*items = append(*items, CheckItem{
			OK:      true,
			Subject: "p2p",
			Detail:  fmt.Sprintf("mode=%s (ReBAR prerequisites ok)", cfg.P2PMode()),
		})
	}
}

func readCreatableTypes(h sys.Host, vf devices.BDF) map[int]bool {
	raw, err := h.ReadFile(h.SysfsPath("bus", "pci", "devices", vf.String(), "nvidia", "creatable_vgpu_types"))
	if err != nil {
		return nil
	}
	out := make(map[int]bool)
	for _, line := range strings.Split(string(raw), "\n") {
		fields := strings.Fields(line)
		if len(fields) == 0 {
			continue
		}
		if id, err := strconv.Atoi(fields[0]); err == nil && id > 0 {
			out[id] = true
		}
	}
	return out
}

func firstCreatableType(m map[int]bool) int {
	best := 0
	for id := range m {
		if best == 0 || id < best {
			best = id
		}
	}
	return best
}

func isShareScheduler(p config.SchedulerPolicy) bool {
	return p == config.SchedEqualShare || p == config.SchedFixedShare
}

func readLiveScheduler(ctx context.Context, h sys.Host, pf devices.BDF) config.SchedulerPolicy {
	res, err := h.Run(ctx, "nvidia-smi", "vgpu", "-i", pf.String(), "-ss")
	if err != nil || res.ExitCode != 0 {
		return ""
	}
	for _, line := range strings.Split(res.Stdout, "\n") {
		if strings.Contains(line, "Scheduler Policy") {
			_, after, ok := strings.Cut(line, ":")
			if !ok {
				continue
			}
			switch strings.ToLower(strings.TrimSpace(after)) {
			case "equal share", "equal-share":
				return config.SchedEqualShare
			case "fixed share", "fixed-share":
				return config.SchedFixedShare
			case "best effort", "best-effort":
				return config.SchedBestEffort
			}
		}
	}
	return ""
}
