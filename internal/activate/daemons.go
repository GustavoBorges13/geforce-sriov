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
	vgpuMgrDropInPath       = "/etc/systemd/system/nvidia-vgpu-mgr.service.d/geforce-sriov.conf"
	vgpuMgrDropInTemplate   = "systemd/nvidia-vgpu-mgr.service.d/geforce-sriov.conf.in"
	xidLogdDropInPath       = "/etc/systemd/system/nvidia-xid-logd.service.d/geforce-sriov.conf"
	xidLogdDropInTemplate   = "systemd/nvidia-xid-logd.service.d/geforce-sriov.conf.in"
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

// RenderSkipDropIn renders an embedded ConditionKernelCommandLine=!geforce_sriov.skip
// drop-in template (such as nvidia-vgpu-mgr or nvidia-xid-logd).
func RenderSkipDropIn(templatePath string) (string, error) {
	raw, err := geforcesriov.SystemdUnits.ReadFile(templatePath)
	if err != nil {
		return "", fmt.Errorf("read embedded template %s: %w", templatePath, err)
	}
	return strings.ReplaceAll(string(raw), "@VERSION@", devices.Version), nil
}

func systemdUnitExists(host sys.Host, unitName string) bool {
	for _, dir := range []string{"/etc/systemd/system", "/usr/lib/systemd/system", "/lib/systemd/system"} {
		if _, err := host.Stat(rootRel(host, filepath.Join(dir, unitName))); err == nil {
			return true
		}
	}
	return false
}

// InstallVGPUDDropIn manages nvidia-vgpud.service.d/geforce-sriov.conf as well as
// the matching ConditionKernelCommandLine=!geforce_sriov.skip drop-ins for
// nvidia-vgpu-mgr.service (always) and nvidia-xid-logd.service (when installed).
// Whenever at least one GPU is selected (hasSelectedCards), the drop-ins are
// installed so ConditionKernelCommandLine, ExecStartPre readiness checks,
// and EnvironmentFile (NV_VGPU_CFG_FILE) stay active; Environment=LD_PRELOAD=
// is included in nvidia-vgpud only when needIdentity is true (D194). The drop-ins
// are removed only when zero GPUs are selected.
func InstallVGPUDDropIn(ctx context.Context, host sys.Host, hasSelectedCards, needIdentity bool, opts Options) error {
	opts = opts.withDefaults()
	dropIn := rootRel(host, vgpudDropInPath)
	mgrDropIn := rootRel(host, vgpuMgrDropInPath)
	xidDropIn := rootRel(host, xidLogdDropInPath)

	if !hasSelectedCards {
		removed := false
		for _, pair := range [][2]string{
			{vgpudDropInPath, dropIn},
			{vgpuMgrDropInPath, mgrDropIn},
			{xidLogdDropInPath, xidDropIn},
		} {
			if _, err := host.Stat(pair[1]); err == nil {
				if opts.DryRun {
					opts.logf("[dry-run] no GPU selected; would remove %s", pair[0])
					continue
				}
				opts.logf("no GPU selected; removing %s", pair[0])
				_ = host.Remove(pair[1])
				removed = true
			}
		}
		if removed && !opts.DryRun {
			_, _ = host.Run(ctx, "systemctl", "daemon-reload")
		}
		return nil
	}

	rendered, err := RenderVGPUDDropIn(opts.BinDir, opts.HookPath, needIdentity)
	if err != nil {
		return &ExitError{Code: ExitFail, Msg: "failed to render nvidia-vgpud drop-in", Err: err}
	}
	mgrRendered, err := RenderSkipDropIn(vgpuMgrDropInTemplate)
	if err != nil {
		return &ExitError{Code: ExitFail, Msg: "failed to render nvidia-vgpu-mgr drop-in", Err: err}
	}

	syncDropIn := func(absPath, hostPath, content, label string) (bool, error) {
		if existing, err := host.ReadFile(hostPath); err == nil && bytes.Equal(existing, []byte(content)) {
			return false, nil
		}
		if opts.DryRun {
			opts.logf("[dry-run] would install %s", absPath)
			return false, nil
		}
		if err := host.MkdirAll(filepath.Dir(hostPath), 0o755); err != nil {
			return false, exitErr(ExitFail, "failed to create %s: %v", filepath.Dir(hostPath), err)
		}
		if err := host.AtomicWriteFile(hostPath, []byte(content), 0o644); err != nil {
			return false, exitErr(ExitFail, "failed to write %s: %v", hostPath, err)
		}
		opts.logf("installed %s%s", absPath, label)
		return true, nil
	}

	vgpudLabel := " (without LD_PRELOAD)"
	if needIdentity {
		vgpudLabel = " (with identity hook)"
	}
	changed := false
	c1, err := syncDropIn(vgpudDropInPath, dropIn, rendered, vgpudLabel)
	if err != nil {
		return err
	}
	changed = changed || c1

	c2, err := syncDropIn(vgpuMgrDropInPath, mgrDropIn, mgrRendered, "")
	if err != nil {
		return err
	}
	changed = changed || c2

	if systemdUnitExists(host, "nvidia-xid-logd.service") {
		xidRendered, err := RenderSkipDropIn(xidLogdDropInTemplate)
		if err != nil {
			return &ExitError{Code: ExitFail, Msg: "failed to render nvidia-xid-logd drop-in", Err: err}
		}
		c3, err := syncDropIn(xidLogdDropInPath, xidDropIn, xidRendered, "")
		if err != nil {
			return err
		}
		changed = changed || c3
	}

	if changed && !opts.DryRun {
		_, _ = host.Run(ctx, "systemctl", "daemon-reload")
	}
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
