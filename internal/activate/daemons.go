package activate

import (
	"bytes"
	"context"
	"fmt"
	"path/filepath"
	"strings"

	geforcesriov "github.com/noon-at-cgn/geforce-sriov"
	"github.com/noon-at-cgn/geforce-sriov/internal/config"
	"github.com/noon-at-cgn/geforce-sriov/internal/devices"
	"github.com/noon-at-cgn/geforce-sriov/internal/sys"
)

const (
	vgpudDropInPath         = "/etc/systemd/system/nvidia-vgpud.service.d/geforce-sriov.conf"
	vgpudDropInTemplate     = "systemd/nvidia-vgpud.service.d/geforce-sriov.conf.in"
	unselectedReleaseDriver = "geforce-sriov-released"
)

// RenderVGPUDDropIn renders the embedded nvidia-vgpud drop-in template.
// When needIdentity is false, the Environment=LD_PRELOAD= line is omitted while
// retaining ConditionKernelCommandLine, ExecStartPre, and EnvironmentFile.
func RenderVGPUDDropIn(binDir, hookPath string, needIdentity bool) (string, error) {
	raw, err := geforcesriov.SystemdUnits.ReadFile(vgpudDropInTemplate)
	if err != nil {
		return "", fmt.Errorf("read embedded template %s: %w", vgpudDropInTemplate, err)
	}
	r := strings.NewReplacer(
		"@VERSION@", devices.Version,
		"@BINDIR@", binDir,
		"@HOOK@", hookPath,
	)
	rendered := r.Replace(string(raw))
	if needIdentity {
		return rendered, nil
	}
	var out []string
	for _, line := range strings.Split(rendered, "\n") {
		if strings.HasPrefix(strings.TrimSpace(line), "Environment=LD_PRELOAD=") {
			continue
		}
		out = append(out, line)
	}
	return strings.Join(out, "\n"), nil
}

// InstallVGPUDDropIn manages nvidia-vgpud.service.d/geforce-sriov.conf.
// Whenever at least one GPU is selected (hasSelectedCards), the drop-in is
// always installed so ConditionKernelCommandLine, ExecStartPre readiness checks,
// and EnvironmentFile (NV_VGPU_CFG_FILE) stay active; Environment=LD_PRELOAD=
// is included only when needIdentity is true (D194). The drop-in is removed
// only when zero GPUs are selected.
func InstallVGPUDDropIn(ctx context.Context, host sys.Host, hasSelectedCards, needIdentity bool, opts Options) error {
	opts = opts.withDefaults()
	dropIn := rootRel(host, vgpudDropInPath)

	if !hasSelectedCards {
		if _, err := host.Stat(dropIn); err == nil {
			if opts.DryRun {
				opts.logf("[dry-run] no GPU selected; would remove %s", vgpudDropInPath)
				return nil
			}
			opts.logf("no GPU selected; removing %s", vgpudDropInPath)
			_ = host.Remove(dropIn)
			_, _ = host.Run(ctx, "systemctl", "daemon-reload")
		}
		return nil
	}

	rendered, err := RenderVGPUDDropIn(opts.BinDir, opts.HookPath, needIdentity)
	if err != nil {
		return &ExitError{Code: ExitFail, Msg: "failed to render nvidia-vgpud drop-in", Err: err}
	}

	if existing, err := host.ReadFile(dropIn); err == nil && bytes.Equal(existing, []byte(rendered)) {
		return nil // already up to date
	}
	if opts.DryRun {
		opts.logf("[dry-run] would install %s", vgpudDropInPath)
		return nil
	}

	if err := host.MkdirAll(filepath.Dir(dropIn), 0o755); err != nil {
		return exitErr(ExitFail, "failed to create %s: %v", filepath.Dir(dropIn), err)
	}
	if err := host.AtomicWriteFile(dropIn, []byte(rendered), 0o644); err != nil {
		return exitErr(ExitFail, "failed to write %s: %v", dropIn, err)
	}
	if needIdentity {
		opts.logf("installed %s (with identity hook)", vgpudDropInPath)
	} else {
		opts.logf("installed %s (without LD_PRELOAD)", vgpudDropInPath)
	}
	_, _ = host.Run(ctx, "systemctl", "daemon-reload")
	return nil
}

// ensureDaemons starts nvidia-vgpud and nvidia-vgpu-mgr cleanly when not yet active.
// If nvidia-vgpu-mgr was already running without registered vGPU types (e.g. nvidia-vgpud
// was skipped or failed at boot, leaving VFs without nvidia/current_vgpu_type), it restarts
// nvidia-vgpu-mgr after starting nvidia-vgpud so nvidia-vgpu-vfio creates the VF sysfs nodes.
func ensureDaemons(ctx context.Context, host sys.Host, cards []CardInfo, opts Options) error {
	vgpudActive, _ := host.IsUnitActive(ctx, "nvidia-vgpud.service")
	startedVGPUD := false
	if vgpudActive {
		opts.logf("nvidia-vgpud.service already active")
	} else if opts.DryRun {
		opts.logf("[dry-run] systemctl start nvidia-vgpud.service")
		startedVGPUD = true
	} else {
		opts.logf("starting nvidia-vgpud.service")
		res, err := host.Run(ctx, "systemctl", "start", "nvidia-vgpud.service")
		if err != nil || res.ExitCode != 0 {
			return exitErr(ExitFail, "failed to start nvidia-vgpud.service (exit %d): %s",
				res.ExitCode, strings.TrimSpace(res.Stderr))
		}
		startedVGPUD = true
	}

	mgrActive, _ := host.IsUnitActive(ctx, "nvidia-vgpu-mgr.service")
	if !mgrActive {
		if opts.DryRun {
			opts.logf("[dry-run] systemctl start nvidia-vgpu-mgr.service")
			return nil
		}
		opts.logf("starting nvidia-vgpu-mgr.service")
		res, err := host.Run(ctx, "systemctl", "start", "nvidia-vgpu-mgr.service")
		if err != nil || res.ExitCode != 0 {
			return exitErr(ExitFail, "failed to start nvidia-vgpu-mgr.service (exit %d): %s",
				res.ExitCode, strings.TrimSpace(res.Stderr))
		}
		return nil
	}

	if startedVGPUD && anyVFMissingTypeSysfs(host, cards) {
		if opts.DryRun {
			opts.logf("[dry-run] systemctl restart nvidia-vgpu-mgr.service (VF sysfs missing)")
			return nil
		}
		opts.logf("restarting nvidia-vgpu-mgr.service (VF vGPU sysfs missing after nvidia-vgpud start)")
		res, err := host.Run(ctx, "systemctl", "restart", "nvidia-vgpu-mgr.service")
		if err != nil || res.ExitCode != 0 {
			return exitErr(ExitFail, "failed to restart nvidia-vgpu-mgr.service (exit %d): %s",
				res.ExitCode, strings.TrimSpace(res.Stderr))
		}
		return nil
	}

	opts.logf("nvidia-vgpu-mgr.service already active")
	return nil
}

// anyVFMissingTypeSysfs reports whether any selected card has enabled VFs that lack
// nvidia/current_vgpu_type (meaning nvidia-vgpu-mgr started before nvidia-vgpud registered types).
func anyVFMissingTypeSysfs(host sys.Host, cards []CardInfo) bool {
	for _, card := range cards {
		for _, vf := range ListVFs(host, card.BDF) {
			curPath := host.SysfsPath("bus", "pci", "devices", vf.String(), "nvidia", "current_vgpu_type")
			if _, err := host.Stat(curPath); err != nil {
				return true
			}
		}
	}
	return false
}

// releaseUnselectedGPUs cleanly releases unselected, unlisted NVIDIA GPUs that NVIDIA's
// vGPU host driver cannot initialize (best-effort; never fails activation).
func releaseUnselectedGPUs(ctx context.Context, host sys.Host, cfg config.Config, opts Options) {
	if moduleLoaded(host, "nvidia_vgpu_vfio") {
		return
	}
	all := ScanNVIDIAGPUs(host)
	for _, c := range all {
		if c.NumVFs > 0 {
			return // never unbind any PF once VFs exist on the host
		}
	}

	for _, c := range all {
		if cfg.HasCard(c.BDF) || c.Driver != "nvidia" {
			continue
		}
		if _, listed := devices.Lookup(c.DeviceID); listed {
			continue
		}
		ovrPath := host.SysfsPath("bus", "pci", "devices", c.BDF.String(), "driver_override")
		if ovr, err := sys.ReadTrimmed(host, ovrPath); err == nil && ovr != "" && ovr != "(null)" {
			continue // respect user driver_override
		}
		if opts.DryRun {
			opts.logf("[dry-run] %s (10de:%04x): would release unselected unsupported NVIDIA GPU", c.BDF, c.DeviceID)
			continue
		}
		// Only release if NVIDIA's unbindLock can be acquired (no active client holds the GPU).
		lockPath := host.ProcPath("driver", "nvidia", "gpus", c.BDF.String(), "unbindLock")
		if _, err := host.Stat(lockPath); err == nil {
			if err := host.WriteFile(lockPath, []byte("1"), 0o644); err != nil {
				continue
			}
			if val, err := sys.ReadTrimmed(host, lockPath); err != nil || val != "1" {
				_ = host.WriteFile(lockPath, []byte("0"), 0o644)
				continue
			}
		}
		if err := host.WriteFile(ovrPath, []byte(unselectedReleaseDriver), 0o644); err != nil {
			continue
		}
		unbindPath := host.SysfsPath("bus", "pci", "drivers", "nvidia", "unbind")
		if err := host.WriteFile(unbindPath, []byte(c.BDF.String()), 0o644); err != nil {
			_ = host.WriteFile(ovrPath, []byte("\n"), 0o644)
			continue
		}
		opts.logf("%s (10de:%04x): released unselected GPU (driver_override=%s)", c.BDF, c.DeviceID, unselectedReleaseDriver)
	}
}
