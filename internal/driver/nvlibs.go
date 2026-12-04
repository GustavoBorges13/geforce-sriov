package driver

import (
	"context"
	"errors"
	"fmt"
	"io/fs"
	"path/filepath"
	"sort"
	"strings"
	"syscall"

	"github.com/noon-at-cgn/geforce-sriov/internal/config"
	"github.com/noon-at-cgn/geforce-sriov/internal/sys"
)

// Curated host CUDA and host desktop library lists matching v060-merge
// GS_CUDA_LIBS, GS_DESKTOP_EXTRA_LIBS, and desktop_required.
// Host vGPU package files (libnvidia-ml, nvidia-smi, nvidia-debugdump,
// nvidia-modprobe, nvidia-bug-report.sh) are NEVER included or overwritten.
var (
	HostCUDALibs = []string{
		"libcuda",
		"libnvidia-ptxjitcompiler",
		"libnvidia-nvvm",
		"libnvidia-nvvm70",
		"libnvidia-gpucomp",
		"libcudadebugger",
		"libnvcuvid",
		"libnvidia-encode",
		"libnvoptix",
		"libnvidia-rtcore",
		"libnvidia-opencl",
		"libnvidia-opticalflow",
		"libnvidia-sandboxutils",
		"libnvidia-pkcs11",
		"libnvidia-pkcs11-openssl3",
	}

	HostCUDAUtilities = []string{
		"nvidia-cuda-mps-control",
		"nvidia-cuda-mps-server",
		"nvidia-persistenced",
	}

	HostDesktopRequiredLibs = []string{
		"libEGL_nvidia",
		"libGLX_nvidia",
		"libnvidia-glcore",
		"libnvidia-tls",
		"libnvidia-glsi",
		"libnvidia-glvkspirv",
		"libnvidia-gpucomp",
		"libGLESv2_nvidia",
		"libGLESv1_CM_nvidia",
		"libnvidia-eglcore",
		"libnvidia-allocator",
		"libnvidia-egl-gbm",
		"libnvidia-egl-wayland",
		"libnvidia-egl-wayland2",
		"libnvidia-egl-xcb",
		"libnvidia-egl-xlib",
	}

	HostDesktopExtraLibs = []string{
		"libnvidia-present",
		"libnvidia-fbc",
		"libnvidia-ngx",
		"libnvidia-api",
		"libnvidia-cfg",
		"libnvidia-vksc-core",
		"libnvidia-gtk3",
		"libnvidia-wayland-client",
		"libvdpau_nvidia",
	}

	HostDesktopXorgModules = []string{
		"nvidia_drv.so",
		"libglxserver_nvidia.so",
	}

	HostDesktopEGLConfigs = []string{
		"10_nvidia.json",
		"15_nvidia_gbm.json",
		"10_nvidia_wayland.json",
		"09_nvidia_wayland2.json",
		"20_nvidia_xcb.json",
		"20_nvidia_xlib.json",
	}

	// NeverOverwriteHostFiles protects files owned by NVIDIA's vGPU host package.
	NeverOverwriteHostFiles = map[string]bool{
		"libnvidia-ml.so":      true,
		"nvidia-smi":           true,
		"nvidia-debugdump":     true,
		"nvidia-modprobe":      true,
		"nvidia-bug-report.sh": true,
		"nvidia-vgpud":         true,
		"nvidia-vgpu-mgr":      true,
	}
)

const (
	nvlibsManifestPath     = "/var/lib/geforce-sriov/nvlibs-manifest"
	nvlibsDivertDir        = "/var/lib/geforce-sriov/diverted"
	xorgConfDir            = "/usr/share/X11/xorg.conf.d"
	xorgConfName           = "nvidia-drm-outputclass.conf"
	xorgModulesDir         = "/usr/lib/xorg/modules"
	eglVendorDir           = "/usr/share/glvnd/egl_vendor.d"
	eglPlatformDir         = "/usr/share/egl/egl_external_platform.d"
	vulkanICDDir           = "/etc/vulkan/icd.d"
	vulkanImplicitLayerDir = "/etc/vulkan/implicit_layer.d"
	openclICDDir           = "/etc/OpenCL/vendors"
	nvidiaShareDir         = "/usr/share/nvidia"
	utilityBinDir          = "/usr/bin"
)

// NVLibsOptions configures SyncHostLibs.
type NVLibsOptions struct {
	HostCUDA      bool
	HostDesktop   bool
	LinuxGuestRun string // path to NVIDIA-Linux-x86_64-<ver>-grid.run
	ExtractedDir  string // optional already-extracted Linux guest .run directory (skips --extract-only)
	DriverVersion string // Linux guest driver version (e.g. "620.73.04")
}

// NVLibsResult summarizes host CUDA / desktop library installation or rollback.
type NVLibsResult struct {
	Installed []string
	Restored  []string
	Warnings  []string
}

// RenderOutputClassConf injects Option "ProbeAllGpus" "false" before the first
// EndSection of NVIDIA's nvidia-drm-outputclass.conf so Xorg does not probe
// vGPU-reserved GPUs.
func RenderOutputClassConf(nvidiaConf []byte) ([]byte, error) {
	const header = "# NVIDIA's nvidia-drm-outputclass.conf, with one option that geforce-sriov adds.\n"
	const optionBlock = "" +
		"    # geforce-sriov: X probes only the boot display card, not the other NVIDIA cards.\n" +
		"    # To run X on another NVIDIA GPU too, edit or remove this file, or run: sudo geforce-sriov setup --host-display=console\n" +
		"    Option         \"ProbeAllGpus\" \"false\"\n"

	var b strings.Builder
	b.WriteString(header)
	found := false
	lines := strings.Split(string(nvidiaConf), "\n")
	for idx, raw := range lines {
		if idx == len(lines)-1 && raw == "" {
			break
		}
		trimmed := strings.TrimSpace(strings.TrimSuffix(raw, "\r"))
		if !found && trimmed == "EndSection" {
			b.WriteString(optionBlock)
			found = true
		}
		b.WriteString(raw)
		b.WriteByte('\n')
	}
	if !found {
		return nil, fmt.Errorf("nvidia-drm-outputclass.conf missing EndSection")
	}
	return []byte(b.String()), nil
}

// DetectLibDir selects the host 64-bit library directory in the same priority
// order as NVIDIA's installer: /usr/lib/x86_64-linux-gnu, /usr/lib64, /usr/lib.
func DetectLibDir(ctx context.Context, h sys.Host) (string, error) {
	candidates := []string{"/usr/lib/x86_64-linux-gnu", "/usr/lib64", "/usr/lib"}
	var ldOut string
	if res, err := h.Run(ctx, "ldconfig", "-p"); err == nil && res.ExitCode == 0 {
		ldOut = res.Stdout
	}
	for _, cand := range candidates {
		full := h.RootPath(strings.TrimPrefix(cand, "/"))
		fi, err := h.Stat(full)
		if err != nil || !fi.IsDir() {
			continue
		}
		if ldOut != "" && strings.Contains(ldOut, cand+"/") {
			return cand, nil
		}
	}
	for _, cand := range candidates {
		full := h.RootPath(strings.TrimPrefix(cand, "/"))
		fi, err := h.Stat(full)
		if err == nil && fi.IsDir() {
			return cand, nil
		}
	}
	return "", fmt.Errorf("no 64-bit library directory found (%s)", strings.Join(candidates, ", "))
}

// DetectXorgModulesDir selects the host Xorg modules directory. On Fedora/RHEL
// (where 64-bit libraries live in /usr/lib64 or /usr/lib64/xorg/modules exists),
// Xorg loads drivers and extensions from /usr/lib64/xorg/modules; otherwise it
// falls back to /usr/lib/xorg/modules.
func DetectXorgModulesDir(h sys.Host, libDir string) string {
	const lib64Xorg = "/usr/lib64/xorg/modules"
	if libDir == "/usr/lib64" {
		return lib64Xorg
	}
	if h != nil {
		if fi, err := h.Stat(h.RootPath(strings.TrimPrefix(lib64Xorg, "/"))); err == nil && fi.IsDir() {
			return lib64Xorg
		}
	}
	return xorgModulesDir
}

type nvlibRecord struct {
	Kind string // "f" file, "l" link, "v" dpkg-divert, "b" backup
	Meta string // sha256, link target, or dpkg package
	Path string
}

// SyncHostLibs installs or removes the curated host CUDA and/or host desktop
// libraries from the Linux guest .run package, tracking diversions/backups for
// clean rollback.
func SyncHostLibs(ctx context.Context, h sys.Host, opts NVLibsOptions) (*NVLibsResult, error) {
	res := &NVLibsResult{}
	if !opts.HostCUDA && !opts.HostDesktop {
		if err := RestoreHostLibs(ctx, h, res); err != nil {
			res.Warnings = append(res.Warnings, err.Error())
		}
		return res, nil
	}

	libDir, err := DetectLibDir(ctx, h)
	if err != nil {
		return nil, err
	}

	extractDir := opts.ExtractedDir
	cleanupExtract := false
	if extractDir == "" {
		if opts.LinuxGuestRun == "" {
			return nil, fmt.Errorf("Linux guest driver package is required for host CUDA/desktop libraries")
		}
		extractDir = filepath.Join(h.RootPath(strings.TrimPrefix(config.StateDir, "/")), "tmp-nvlibs-extract")
		_ = h.RemoveAll(extractDir)
		runRes, err := h.Run(ctx, "sh", opts.LinuxGuestRun, "--extract-only", "--target", extractDir)
		if err != nil || runRes.ExitCode != 0 {
			return nil, fmt.Errorf("extract %s failed: %v (%s)", opts.LinuxGuestRun, err, strings.TrimSpace(runRes.Stderr))
		}
		cleanupExtract = true
	}
	if cleanupExtract {
		defer func() { _ = h.RemoveAll(extractDir) }()
	}

	manifest, _ := loadNVLibsManifest(h)
	installedFiles, _ := loadGlobalManifest(h)

	type installOp struct {
		phase   int // 0=libs/xorg, 1=xconf, 2=egl/gbm (X-safe order!)
		srcPath string
		dstPath string // logical absolute path (before h.RootPath)
		content []byte // non-nil for rendered xconf
		linkTo  string // non-empty for symlink
		perm    uint32
	}

	var ops []installOp
	seenDst := make(map[string]bool)
	addOp := func(op installOp) {
		if seenDst[op.dstPath] {
			return
		}
		base := filepath.Base(op.dstPath)
		for protected := range NeverOverwriteHostFiles {
			if base == protected || strings.HasPrefix(base, protected+".") {
				return
			}
		}
		seenDst[op.dstPath] = true
		ops = append(ops, op)
	}

	// Helper to queue matching versioned shared libraries from extractDir.
	queueLibs := func(prefixes []string) {
		entries, err := h.ReadDir(extractDir)
		if err != nil {
			return
		}
		for _, pfx := range prefixes {
			soPrefix := pfx + ".so."
			for _, de := range entries {
				name := de.Name()
				if !strings.HasPrefix(name, soPrefix) {
					continue
				}
				subDir := libDir
				if pfx == "libvdpau_nvidia" {
					subDir = filepath.Join(libDir, "vdpau")
				}
				src := filepath.Join(extractDir, name)
				dst := filepath.Join(subDir, name)
				addOp(installOp{phase: 0, srcPath: src, dstPath: dst, perm: 0o755})
				// Create standard SONAME and unversioned symlinks matching NVIDIA's .manifest.
				switch pfx {
				case "libcuda", "libnvidia-ptxjitcompiler", "libnvcuvid", "libnvidia-encode",
					"libnvidia-opticalflow", "libnvidia-sandboxutils", "libnvidia-allocator",
					"libnvidia-cfg", "libnvidia-fbc":
					so1 := pfx + ".so.1"
					addOp(installOp{phase: 0, dstPath: filepath.Join(subDir, so1), linkTo: name})
					addOp(installOp{phase: 0, dstPath: filepath.Join(subDir, pfx+".so"), linkTo: so1})
				case "libnvidia-nvvm":
					so4 := pfx + ".so.4"
					addOp(installOp{phase: 0, dstPath: filepath.Join(subDir, so4), linkTo: name})
					addOp(installOp{phase: 0, dstPath: filepath.Join(subDir, pfx+".so"), linkTo: so4})
				case "libcudadebugger", "libnvidia-opencl", "libnvoptix",
					"libGLESv1_CM_nvidia", "libnvidia-vksc-core", "libvdpau_nvidia":
					addOp(installOp{phase: 0, dstPath: filepath.Join(subDir, pfx+".so.1"), linkTo: name})
				case "libEGL_nvidia", "libGLX_nvidia":
					addOp(installOp{phase: 0, dstPath: filepath.Join(subDir, pfx+".so.0"), linkTo: name})
				case "libGLESv2_nvidia":
					addOp(installOp{phase: 0, dstPath: filepath.Join(subDir, pfx+".so.2"), linkTo: name})
				}
			}
		}
	}

	if opts.HostCUDA {
		queueLibs(HostCUDALibs)
		oclSrc := filepath.Join(extractDir, "nvidia.icd")
		if _, err := h.Stat(oclSrc); err == nil {
			addOp(installOp{phase: 0, srcPath: oclSrc, dstPath: filepath.Join(openclICDDir, "nvidia.icd"), perm: 0o644})
		}
		optixSrc := filepath.Join(extractDir, "nvoptix.bin")
		if _, err := h.Stat(optixSrc); err == nil {
			addOp(installOp{phase: 0, srcPath: optixSrc, dstPath: filepath.Join(nvidiaShareDir, "nvoptix.bin"), perm: 0o644})
		}
		for _, bin := range HostCUDAUtilities {
			binSrc := filepath.Join(extractDir, bin)
			if _, err := h.Stat(binSrc); err == nil {
				addOp(installOp{phase: 0, srcPath: binSrc, dstPath: filepath.Join(utilityBinDir, bin), perm: 0o755})
			}
		}
	}

	if opts.HostDesktop {
		queueLibs(HostDesktopRequiredLibs)
		queueLibs(HostDesktopExtraLibs)

		// Phase 0: Xorg modules + Vulkan ICD.
		xorgModDir := DetectXorgModulesDir(h, libDir)
		entries, _ := h.ReadDir(extractDir)
		for _, mod := range HostDesktopXorgModules {
			sub := "drivers"
			if strings.HasPrefix(mod, "libglxserver") {
				sub = "extensions"
			}
			src := filepath.Join(extractDir, mod)
			if _, err := h.Stat(src); err == nil {
				addOp(installOp{phase: 0, srcPath: src, dstPath: filepath.Join(xorgModDir, sub, mod), perm: 0o755})
				continue
			}
			// NVIDIA ships versioned libglxserver_nvidia.so.<ver> with an unversioned symlink.
			prefix := mod + "."
			for _, de := range entries {
				if strings.HasPrefix(de.Name(), prefix) {
					addOp(installOp{phase: 0, srcPath: filepath.Join(extractDir, de.Name()), dstPath: filepath.Join(xorgModDir, sub, de.Name()), perm: 0o755})
					addOp(installOp{phase: 0, dstPath: filepath.Join(xorgModDir, sub, mod), linkTo: de.Name()})
					break
				}
			}
		}
		vkSrc := filepath.Join(extractDir, "nvidia_icd.json")
		if _, err := h.Stat(vkSrc); err == nil {
			addOp(installOp{phase: 0, srcPath: vkSrc, dstPath: filepath.Join(vulkanICDDir, "nvidia_icd.json"), perm: 0o644})
		}
		vkLayerSrc := filepath.Join(extractDir, "nvidia_layers.json")
		if _, err := h.Stat(vkLayerSrc); err == nil {
			addOp(installOp{phase: 0, srcPath: vkLayerSrc, dstPath: filepath.Join(vulkanImplicitLayerDir, "nvidia_layers.json"), perm: 0o644})
		}

		// Phase 1: nvidia-drm-outputclass.conf with ProbeAllGpus=false (before EGL!).
		xconfSrc := filepath.Join(extractDir, xorgConfName)
		if raw, err := h.ReadFile(xconfSrc); err == nil {
			rendered, err := RenderOutputClassConf(raw)
			if err != nil {
				return nil, fmt.Errorf("render %s: %w", xorgConfName, err)
			}
			addOp(installOp{phase: 1, dstPath: filepath.Join(xorgConfDir, xorgConfName), content: rendered, perm: 0o644})
		}

		// Phase 2: EGL vendor/platform configs + GBM backend symlink (after Xorg & outputclass!).
		for _, cfgName := range HostDesktopEGLConfigs {
			src := filepath.Join(extractDir, cfgName)
			if _, err := h.Stat(src); err != nil {
				continue
			}
			destDir := eglPlatformDir
			if cfgName == "10_nvidia.json" {
				destDir = eglVendorDir
			}
			addOp(installOp{phase: 2, srcPath: src, dstPath: filepath.Join(destDir, cfgName), perm: 0o644})
		}
		// GBM backend link: <libDir>/gbm/nvidia-drm_gbm.so -> ../libnvidia-allocator.so.<ver>
		if entries, err := h.ReadDir(extractDir); err == nil {
			for _, de := range entries {
				if strings.HasPrefix(de.Name(), "libnvidia-allocator.so.") {
					addOp(installOp{
						phase:   2,
						dstPath: filepath.Join(libDir, "gbm", "nvidia-drm_gbm.so"),
						linkTo:  "../" + de.Name(),
					})
					break
				}
			}
		}
	}

	sort.SliceStable(ops, func(i, j int) bool {
		if ops[i].phase != ops[j].phase {
			return ops[i].phase < ops[j].phase
		}
		return ops[i].dstPath < ops[j].dstPath
	})

	for _, op := range ops {
		fullDst := h.RootPath(strings.TrimPrefix(op.dstPath, "/"))
		if err := h.MkdirAll(filepath.Dir(fullDst), 0o755); err != nil {
			res.Warnings = append(res.Warnings, fmt.Sprintf("mkdir %s: %v", filepath.Dir(fullDst), err))
			continue
		}

		if !isOwnedInNVManifest(manifest, op.dstPath) {
			if _, err := h.Lstat(fullDst); err == nil {
				rec, err := setAsideExisting(ctx, h, op.dstPath, fullDst)
				if err != nil {
					res.Warnings = append(res.Warnings, fmt.Sprintf("set aside %s: %v", op.dstPath, err))
					continue
				}
				manifest = append(manifest, rec)
			}
		}

		if op.linkTo != "" {
			if _, err := ensureSymlink(h, fullDst, op.linkTo); err != nil {
				res.Warnings = append(res.Warnings, fmt.Sprintf("symlink %s: %v", op.dstPath, err))
				continue
			}
			manifest = upsertNVRecord(manifest, nvlibRecord{Kind: "l", Meta: op.linkTo, Path: op.dstPath})
			installedFiles.Set(op.dstPath, "link:"+op.linkTo)
			res.Installed = append(res.Installed, op.dstPath)
			continue
		}

		var data []byte
		if op.content != nil {
			data = op.content
		} else {
			data, err = h.ReadFile(op.srcPath)
			if err != nil {
				res.Warnings = append(res.Warnings, fmt.Sprintf("read %s: %v", op.srcPath, err))
				continue
			}
		}
		perm := op.perm
		if perm == 0 {
			perm = 0o644
		}
		if err := h.AtomicWriteFile(fullDst, data, 0o644); err != nil {
			res.Warnings = append(res.Warnings, fmt.Sprintf("write %s: %v", op.dstPath, err))
			continue
		}
		if perm != 0o644 {
			_ = h.Chmod(fullDst, 0o755)
		}
		sum := sha256Hex(data)
		manifest = upsertNVRecord(manifest, nvlibRecord{Kind: "f", Meta: sum, Path: op.dstPath})
		installedFiles.Set(op.dstPath, sum)
		res.Installed = append(res.Installed, op.dstPath)
	}

	if err := saveNVLibsManifest(h, manifest); err != nil {
		return nil, err
	}
	if err := saveGlobalManifest(h, installedFiles); err != nil {
		return nil, err
	}

	if len(res.Installed) > 0 {
		if ldRes, err := h.Run(ctx, "ldconfig"); err != nil || ldRes.ExitCode != 0 {
			res.Warnings = append(res.Warnings, "ldconfig failed; run `sudo ldconfig` so programs find NVIDIA libraries")
		}
	}
	return res, nil
}

// RestoreHostLibs removes all unchanged files installed by SyncHostLibs in
// reverse X-safe order (EGL/GBM first, then libs/Xorg, then outputclass last)
// and restores any dpkg-divert diversions or backups.
func RestoreHostLibs(ctx context.Context, h sys.Host, res *NVLibsResult) error {
	manifest, err := loadNVLibsManifest(h)
	if err != nil || len(manifest) == 0 {
		return nil
	}
	installedFiles, _ := loadGlobalManifest(h)

	// Separate installed files/links from diversions/backups.
	var owned, asides []nvlibRecord
	for _, r := range manifest {
		if r.Kind == "f" || r.Kind == "l" {
			owned = append(owned, r)
		} else {
			asides = append(asides, r)
		}
	}

	// Reverse X-safe removal order: EGL/GBM (pass 0), libs/Xorg (pass 1), outputclass (pass 2).
	removePass := func(p string) int {
		if strings.HasPrefix(p, eglVendorDir+"/") || strings.HasPrefix(p, eglPlatformDir+"/") || strings.HasSuffix(p, "/nvidia-drm_gbm.so") {
			return 0
		}
		if filepath.Base(p) == xorgConfName {
			return 2
		}
		return 1
	}
	sort.SliceStable(owned, func(i, j int) bool {
		return removePass(owned[i].Path) < removePass(owned[j].Path)
	})

	var remaining []nvlibRecord
	changed := false
	for _, r := range owned {
		full := h.RootPath(strings.TrimPrefix(r.Path, "/"))
		if _, err := h.Lstat(full); err != nil {
			installedFiles.Remove(r.Path)
			continue
		}
		intact := false
		managedP2P := false
		if r.Kind == "f" {
			if sum, err := sys.FileSHA256(h, full); err == nil {
				if sum == r.Meta {
					intact = true
				} else if isManagedLibCUDACrossP2PPatch(h, r.Path, r.Meta, sum) {
					intact = true
					managedP2P = true
				}
			}
		} else if r.Kind == "l" {
			if target, err := h.Readlink(full); err == nil && target == r.Meta {
				intact = true
			}
		}
		if !intact {
			if res != nil {
				res.Warnings = append(res.Warnings, fmt.Sprintf("kept %s (changed since install)", r.Path))
			}
			remaining = append(remaining, r)
			continue
		}
		if err := h.Remove(full); err != nil {
			remaining = append(remaining, r)
			continue
		}
		if managedP2P {
			clearLibCUDACrossP2PBackup(h)
		}
		installedFiles.Remove(r.Path)
		changed = true
		if res != nil {
			res.Restored = append(res.Restored, r.Path)
		}
	}

	for _, r := range asides {
		full := h.RootPath(strings.TrimPrefix(r.Path, "/"))
		if _, err := h.Lstat(full); err == nil {
			// Original slot still occupied (e.g. modified file kept); keep backup/diversion.
			remaining = append(remaining, r)
			continue
		}
		if r.Kind == "v" {
			divRes, err := h.Run(ctx, "dpkg-divert", "--package", "geforce-sriov", "--rename", "--remove", r.Path)
			if err != nil || divRes.ExitCode != 0 {
				remaining = append(remaining, r)
				if res != nil {
					res.Warnings = append(res.Warnings, fmt.Sprintf("dpkg-divert --remove %s failed", r.Path))
				}
				continue
			}
			changed = true
		} else if r.Kind == "b" {
			backupPath := h.RootPath(strings.TrimPrefix(filepath.Join(config.BackupDir, r.Path), "/"))
			if err := moveFile(h, backupPath, full); err != nil {
				remaining = append(remaining, r)
				continue
			}
			changed = true
		}
	}

	if err := saveNVLibsManifest(h, remaining); err != nil {
		return err
	}
	if err := saveGlobalManifest(h, installedFiles); err != nil {
		return err
	}
	if changed {
		_, _ = h.Run(ctx, "ldconfig")
	}
	return nil
}

func setAsideExisting(ctx context.Context, h sys.Host, logicalPath, fullPath string) (nvlibRecord, error) {
	// On Debian/Proxmox, divert package-owned files cleanly with dpkg-divert.
	if _, err := h.LookPath("dpkg-query"); err == nil {
		if _, err := h.LookPath("dpkg-divert"); err == nil {
			qRes, err := h.Run(ctx, "dpkg-query", "-S", logicalPath)
			if err == nil && qRes.ExitCode == 0 {
				pkg := parseDpkgOwner(qRes.Stdout, logicalPath)
				if pkg != "" {
					divertTo := filepath.Join(nvlibsDivertDir, logicalPath)
					fullDivert := h.RootPath(strings.TrimPrefix(divertTo, "/"))
					if err := h.MkdirAll(filepath.Dir(fullDivert), 0o755); err != nil {
						return nvlibRecord{}, err
					}
					dRes, err := h.Run(ctx, "dpkg-divert", "--package", "geforce-sriov", "--rename", "--divert", divertTo, logicalPath)
					if err == nil && dRes.ExitCode == 0 {
						return nvlibRecord{Kind: "v", Meta: pkg, Path: logicalPath}, nil
					}
				}
			}
		}
	}

	// Non-Debian (Fedora/Arch) or unpackaged file: move to /var/lib/geforce-sriov/backup/<path>.
	backupPath := h.RootPath(strings.TrimPrefix(filepath.Join(config.BackupDir, logicalPath), "/"))
	if err := h.MkdirAll(filepath.Dir(backupPath), 0o755); err != nil {
		return nvlibRecord{}, err
	}
	meta := ""
	if target, err := h.Readlink(fullPath); err == nil {
		meta = "link:" + target
	} else if sum, err := sys.FileSHA256(h, fullPath); err == nil {
		meta = sum
	}
	if err := moveFile(h, fullPath, backupPath); err != nil {
		return nvlibRecord{}, err
	}
	return nvlibRecord{Kind: "b", Meta: meta, Path: logicalPath}, nil
}

// moveFile renames src to dst, falling back to a copy + atomic write + remove
// (or symlink recreation) when src and dst reside on different filesystems
// (EXDEV, for example /usr and /var on separate mounts).
func moveFile(h sys.Host, src, dst string) error {
	if err := h.Rename(src, dst); err == nil || !errors.Is(err, syscall.EXDEV) {
		return err
	}
	if err := h.MkdirAll(filepath.Dir(dst), 0o755); err != nil {
		return err
	}
	if target, err := h.Readlink(src); err == nil {
		_ = h.Remove(dst)
		if err := h.Symlink(target, dst); err != nil {
			return err
		}
		return h.Remove(src)
	}
	data, err := h.ReadFile(src)
	if err != nil {
		return err
	}
	perm := fs.FileMode(0o644)
	if fi, serr := h.Lstat(src); serr == nil && fi.Mode().Perm() != 0 {
		perm = fi.Mode().Perm()
	}
	if err := h.AtomicWriteFile(dst, data, perm); err != nil {
		return err
	}
	return h.Remove(src)
}

func parseDpkgOwner(out, wantPath string) string {
	for _, raw := range strings.Split(out, "\n") {
		line := strings.TrimSpace(raw)
		if strings.HasPrefix(line, "diversion by ") {
			continue
		}
		lhs, rhs, ok := strings.Cut(line, ": ")
		if !ok || strings.TrimSpace(rhs) != wantPath {
			continue
		}
		pkg := strings.TrimSpace(lhs)
		if idx := strings.IndexAny(pkg, ", "); idx >= 0 {
			pkg = pkg[:idx]
		}
		if pkg != "" {
			return pkg
		}
	}
	return ""
}

func isOwnedInNVManifest(recs []nvlibRecord, p string) bool {
	for _, r := range recs {
		if (r.Kind == "f" || r.Kind == "l") && r.Path == p {
			return true
		}
	}
	return false
}

func upsertNVRecord(recs []nvlibRecord, rec nvlibRecord) []nvlibRecord {
	for i := range recs {
		if recs[i].Kind == rec.Kind && recs[i].Path == rec.Path {
			recs[i].Meta = rec.Meta
			return recs
		}
	}
	return append(recs, rec)
}

func loadNVLibsManifest(h sys.Host) ([]nvlibRecord, error) {
	p := h.RootPath(strings.TrimPrefix(nvlibsManifestPath, "/"))
	data, err := h.ReadFile(p)
	if err != nil {
		return nil, err
	}
	var out []nvlibRecord
	for _, raw := range strings.Split(string(data), "\n") {
		line := strings.TrimSpace(raw)
		if line == "" || strings.HasPrefix(line, "#") {
			continue
		}
		parts := strings.SplitN(line, " ", 3)
		if len(parts) != 3 {
			continue
		}
		out = append(out, nvlibRecord{Kind: parts[0], Meta: parts[1], Path: parts[2]})
	}
	return out, nil
}

func saveNVLibsManifest(h sys.Host, recs []nvlibRecord) error {
	p := h.RootPath(strings.TrimPrefix(nvlibsManifestPath, "/"))
	if len(recs) == 0 {
		_ = h.Remove(p)
		return nil
	}
	if err := h.MkdirAll(filepath.Dir(p), 0o755); err != nil {
		return err
	}
	var b strings.Builder
	for _, r := range recs {
		fmt.Fprintf(&b, "%s %s %s\n", r.Kind, r.Meta, r.Path)
	}
	return h.AtomicWriteFile(p, []byte(b.String()), 0o644)
}

func loadGlobalManifest(h sys.Host) (config.Manifest, error) {
	p := h.RootPath(strings.TrimPrefix(config.InstalledFilesPath, "/"))
	data, err := h.ReadFile(p)
	if err != nil {
		return config.Manifest{}, err
	}
	return config.ParseManifest(data)
}

func saveGlobalManifest(h sys.Host, m config.Manifest) error {
	p := h.RootPath(strings.TrimPrefix(config.InstalledFilesPath, "/"))
	if err := h.MkdirAll(filepath.Dir(p), 0o755); err != nil {
		return err
	}
	return h.AtomicWriteFile(p, config.FormatManifest(m), 0o644)
}
