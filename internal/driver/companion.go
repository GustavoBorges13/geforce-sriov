package driver

import (
	"archive/tar"
	"bytes"
	"compress/gzip"
	"context"
	"fmt"
	"io"
	"io/fs"
	"path/filepath"
	"regexp"
	"runtime"
	"sort"
	"strings"

	"github.com/noon-at-cgn/geforce-sriov/internal/bundle"
	"github.com/noon-at-cgn/geforce-sriov/internal/config"
	"github.com/noon-at-cgn/geforce-sriov/internal/devices"
	"github.com/noon-at-cgn/geforce-sriov/internal/sys"
)

var (
	gridRunVerRe   = regexp.MustCompile(`NVIDIA-Linux-[^-]+-([0-9]+(?:\.[0-9]+)+)-grid\.run$`)
	kbuildVerRe    = regexp.MustCompile(`-DNV_VERSION_STRING=\\"([0-9]+(?:\.[0-9]+)+)\\"`)
	nvVersionMkRe  = regexp.MustCompile(`(?m)^NVIDIA_VERSION\s*[:?]?=\s*([^\s#]+)`)
	nvkmsPBModeRe  = regexp.MustCompile(`(?m)^#define\s+NVKMS_PB_MODE\s+(\S+)`)
	drmStampLineRe = regexp.MustCompile(`(?m)^NVIDIA_DRM_VERSION_STRING\s*:=`)
)

type companionStageResult struct {
	LinuxGuestRunPath string
	LinuxGuestVersion string
	NVKMSSourcePath   string
	NVKMSVersion      string
	DRMVersion        string
	Warnings          []string
}

// ParseGridRunVersion extracts the driver version from a Linux guest installer
// filename such as NVIDIA-Linux-x86_64-620.73.04-grid.run.
func ParseGridRunVersion(name string) string {
	m := gridRunVerRe.FindStringSubmatch(filepath.Base(name))
	if len(m) != 2 {
		return ""
	}
	if devices.VersionMajor(m[1]) == 0 {
		return ""
	}
	return m[1]
}

// DiscoverLinuxGuestRun locates a previously extracted or recorded Linux guest
// driver package (*-grid.run or extracted directory) matching targetMajor.
// Checks driver-build, inputs/index, and /var/lib/geforce-sriov/nvidia/*-grid.run.
func DiscoverLinuxGuestRun(h sys.Host, targetMajor int) (path string, version string) {
	if targetMajor <= 0 {
		return "", ""
	}

	// 1. Existing BuildRecord (/var/lib/geforce-sriov/driver-build).
	pubPath := h.RootPath(strings.TrimPrefix(config.DriverBuildPath, "/"))
	if data, err := h.ReadFile(pubPath); err == nil {
		if rec, err := config.ParseBuildRecord(data); err == nil && rec.LinuxPkgPath != "" {
			ver := rec.LinuxPkgVersion
			if ver == "" {
				ver = ParseGridRunVersion(rec.LinuxPkgPath)
			}
			if ver == "" || devices.VersionMajor(ver) == targetMajor {
				if _, err := h.Stat(rec.LinuxPkgPath); err == nil {
					return rec.LinuxPkgPath, ver
				}
			}
		}
	}

	// 2. Kept inputs index (/var/lib/geforce-sriov/inputs/index).
	if kept, err := bundle.ReadKeptInputs(h, ""); err == nil && kept.CompanionPath != "" {
		ver := kept.CompanionVersion
		if ver == "" {
			ver = ParseGridRunVersion(kept.CompanionPath)
		}
		if ver == "" || devices.VersionMajor(ver) == targetMajor {
			p := kept.CompanionPath
			if !strings.HasPrefix(p, "/") {
				p = filepath.Join(h.RootPath(strings.TrimPrefix(config.InputsDir, "/")), p)
			}
			if _, err := h.Stat(p); err == nil {
				return p, ver
			}
		}
	}

	// 3. Cached Linux guest .run files under /var/lib/geforce-sriov/nvidia/.
	nvidiaDir := h.RootPath(strings.TrimPrefix(config.StateDir, "/"), "nvidia")
	entries, err := h.ReadDir(nvidiaDir)
	if err != nil {
		return "", ""
	}
	type cand struct {
		path string
		ver  string
	}
	var cands []cand
	for _, de := range entries {
		if de.IsDir() || !strings.HasSuffix(de.Name(), "-grid.run") {
			continue
		}
		ver := ParseGridRunVersion(de.Name())
		if devices.VersionMajor(ver) != targetMajor {
			continue
		}
		cands = append(cands, cand{
			path: filepath.Join(nvidiaDir, de.Name()),
			ver:  ver,
		})
	}
	if len(cands) == 0 {
		return "", ""
	}
	sort.Slice(cands, func(i, j int) bool {
		return bundle.CompareVersions(cands[i].ver, cands[j].ver) < 0
	})
	best := cands[len(cands)-1]
	return best.path, best.ver
}

// DiscoverNVKMSSource locates a previously recorded or kept open-gpu-kernel-modules
// source matching targetMajor (B1-safe: ignores other majors).
func DiscoverNVKMSSource(h sys.Host, targetMajor int) (path string, version string) {
	if targetMajor <= 0 {
		return "", ""
	}

	pubPath := h.RootPath(strings.TrimPrefix(config.DriverBuildPath, "/"))
	if data, err := h.ReadFile(pubPath); err == nil {
		if rec, err := config.ParseBuildRecord(data); err == nil && rec.NVKMSPath != "" && rec.NVKMSVersion != "" {
			if devices.VersionMajor(rec.NVKMSVersion) == targetMajor {
				if _, err := h.Stat(rec.NVKMSPath); err == nil {
					return rec.NVKMSPath, rec.NVKMSVersion
				}
			}
		}
	}

	if keptPath, ok := bundle.HasKeptNVKMS(h, targetMajor); ok {
		kept, _ := bundle.ReadKeptInputs(h, "")
		return keptPath, kept.NVKMSVersion
	}
	return "", ""
}

// stageCompanionModules stages nvidia-uvm, nvidia-modeset, and/or nvidia-drm
// from the Linux guest driver package into scratchDir before kbuild, merges
// missing common/ headers and conftest checks, optionally builds open
// nv-modeset-kernel.o from NVKMSSourcePath, and stamps NVIDIA_DRM_VERSION_STRING.
func stageCompanionModules(
	ctx context.Context,
	h sys.Host,
	scratchDir, targetKernel, driverVer string,
	opts PrepareOptions,
) (companionStageResult, error) {
	needDisplay := opts.Config.KeepBootDisplay()
	needCUDA := opts.Config.HostCUDA
	if !needDisplay && !needCUDA {
		return companionStageResult{}, nil
	}

	major := devices.VersionMajor(driverVer)
	res := companionStageResult{
		LinuxGuestRunPath: opts.LinuxGuestRunPath,
		LinuxGuestVersion: opts.LinuxGuestVersion,
		NVKMSSourcePath:   opts.NVKMSSourcePath,
		NVKMSVersion:      opts.NVKMSVersion,
	}

	if res.LinuxGuestRunPath == "" {
		foundPath, foundVer := DiscoverLinuxGuestRun(h, major)
		res.LinuxGuestRunPath = foundPath
		if res.LinuxGuestVersion == "" {
			res.LinuxGuestVersion = foundVer
		}
	}
	if res.LinuxGuestVersion == "" && res.LinuxGuestRunPath != "" {
		res.LinuxGuestVersion = ParseGridRunVersion(res.LinuxGuestRunPath)
	}
	if needDisplay && res.NVKMSSourcePath == "" {
		foundPath, foundVer := DiscoverNVKMSSource(h, major)
		res.NVKMSSourcePath = foundPath
		if res.NVKMSVersion == "" {
			res.NVKMSVersion = foundVer
		}
	}

	var wantComps []string
	if needDisplay {
		wantComps = append(wantComps, "nvidia-modeset", "nvidia-drm")
	}
	if needCUDA {
		wantComps = append(wantComps, "nvidia-uvm")
	}

	var missingComps []string
	for _, comp := range wantComps {
		if fi, err := h.Stat(filepath.Join(scratchDir, comp)); err != nil || !fi.IsDir() {
			missingComps = append(missingComps, comp)
		}
	}

	if len(missingComps) > 0 {
		if res.LinuxGuestRunPath == "" {
			return res, fmt.Errorf("Linux guest driver package (*-grid.run) is required to build companion kernel modules (%s); re-run setup with --bundle PATH",
				strings.Join(missingComps, ", "))
		}

		guestKernelDir, cleanup, err := resolveGuestKernelDir(ctx, h, res.LinuxGuestRunPath, targetKernel)
		if err != nil {
			return res, err
		}
		if cleanup != nil {
			defer cleanup()
		}

		if res.LinuxGuestVersion == "" {
			if kb, err := h.ReadFile(filepath.Join(guestKernelDir, "Kbuild")); err == nil {
				if m := kbuildVerRe.FindSubmatch(kb); len(m) == 2 {
					res.LinuxGuestVersion = string(m[1])
				}
			}
		}
		if res.LinuxGuestVersion != "" && devices.VersionMajor(res.LinuxGuestVersion) != major {
			return res, fmt.Errorf("Linux guest driver %s (major %d) does not match host driver %s (major %d)",
				res.LinuxGuestVersion, devices.VersionMajor(res.LinuxGuestVersion), driverVer, major)
		}

		// Merge missing files from <guest>/kernel/common/ into <scratch>/common/,
		// keeping host common/ files authoritative.
		guestCommon := filepath.Join(guestKernelDir, "common")
		if fi, err := h.Stat(guestCommon); err == nil && fi.IsDir() {
			if err := mergeCommonDir(h, guestCommon, filepath.Join(scratchDir, "common")); err != nil {
				return res, fmt.Errorf("merge companion common/ headers: %w", err)
			}
		}

		// Merge header-presence-tests.mk and conftest.sh when the guest point
		// release adds conftests or header checks needed by companion modules
		// (for example, vma_is_hugetlb and drm_fbdev_helper.h in 620.73.04 vs 620.70.04).
		if err := mergeConftestAndHeaders(h, scratchDir, guestKernelDir, driverVer, res.LinuxGuestVersion); err != nil {
			return res, fmt.Errorf("merge companion conftest metadata: %w", err)
		}

		for _, comp := range missingComps {
			srcComp := filepath.Join(guestKernelDir, comp)
			if fi, err := h.Stat(srcComp); err != nil || !fi.IsDir() {
				return res, fmt.Errorf("companion module source %s not found in %s", comp, guestKernelDir)
			}
			if err := copyTree(h, srcComp, filepath.Join(scratchDir, comp)); err != nil {
				return res, fmt.Errorf("stage companion module %s: %w", comp, err)
			}
		}
	}

	if needDisplay {
		if res.NVKMSSourcePath != "" {
			builtVer, err := buildOpenNVKMS(ctx, h, res.NVKMSSourcePath, res.NVKMSVersion, scratchDir, targetKernel)
			if err != nil {
				return res, err
			}
			if builtVer != "" {
				res.NVKMSVersion = builtVer
			}
			res.DRMVersion = res.NVKMSVersion
		} else {
			// Use the Linux guest package's matching nv-modeset-kernel.o_binary directly
			// (for example, R620 where NVIDIA does not publish matching GitHub NVKMS tarballs).
			res.DRMVersion = res.LinuxGuestVersion
		}

		if res.DRMVersion != "" && res.DRMVersion != driverVer {
			drmKbuild := filepath.Join(scratchDir, "nvidia-drm", "nvidia-drm.Kbuild")
			if _, err := h.Stat(drmKbuild); err == nil {
				if err := stampDRMVersion(h, drmKbuild, res.DRMVersion); err != nil {
					return res, err
				}
			}
		}
	}

	return res, nil
}

func resolveGuestKernelDir(ctx context.Context, h sys.Host, guestPath, targetKernel string) (kernelDir string, cleanup func(), err error) {
	fi, err := h.Stat(guestPath)
	if err != nil {
		return "", nil, fmt.Errorf("read Linux guest driver %s: %w", guestPath, err)
	}
	if fi.IsDir() {
		sub := filepath.Join(guestPath, "kernel")
		if sfi, serr := h.Stat(sub); serr == nil && sfi.IsDir() {
			return sub, nil, nil
		}
		return guestPath, nil, nil
	}

	extractDir := h.RootPath(strings.TrimPrefix(config.StateDir, "/"), "build", targetKernel+".guest-extract")
	_ = h.RemoveAll(extractDir)
	runRes, runErr := h.Run(ctx, "sh", guestPath, "--extract-only", "--target", extractDir)
	if runErr != nil || runRes.ExitCode != 0 {
		_ = h.RemoveAll(extractDir)
		return "", nil, fmt.Errorf("extract Linux guest driver %s failed: %v (%s)",
			guestPath, runErr, strings.TrimSpace(runRes.Stderr))
	}

	cleanup = func() { _ = h.RemoveAll(extractDir) }
	sub := filepath.Join(extractDir, "kernel")
	if sfi, serr := h.Stat(sub); serr == nil && sfi.IsDir() {
		return sub, cleanup, nil
	}
	return extractDir, cleanup, nil
}

// mergeCommonDir copies files from srcCommon into dstCommon only when the
// relative path does not already exist in dstCommon. Existing host common/
// files stay authoritative so point-release version differences never fail staging.
func mergeCommonDir(h sys.Host, srcCommon, dstCommon string) error {
	if err := h.MkdirAll(dstCommon, 0o755); err != nil {
		return err
	}
	entries, err := h.ReadDir(srcCommon)
	if err != nil {
		return err
	}
	for _, de := range entries {
		src := filepath.Join(srcCommon, de.Name())
		dst := filepath.Join(dstCommon, de.Name())
		lfi, err := h.Lstat(src)
		if err != nil {
			return err
		}
		if lfi.Mode()&fs.ModeSymlink != 0 {
			return fmt.Errorf("refusing symlink %s in companion common/", src)
		}
		if lfi.IsDir() {
			if err := mergeCommonDir(h, src, dst); err != nil {
				return err
			}
			continue
		}
		if !lfi.Mode().IsRegular() {
			continue
		}
		if _, err := h.Lstat(dst); err == nil {
			// Preserve host common/ file untouched.
			continue
		}
		data, err := h.ReadFile(src)
		if err != nil {
			return err
		}
		perm := lfi.Mode().Perm()
		if perm == 0 {
			perm = 0o644
		}
		if err := h.WriteFile(dst, data, perm); err != nil {
			return err
		}
	}
	return nil
}

// mergeConftestAndHeaders brings in newer header-presence-tests.mk entries and
// conftest.sh compile checks from guestKernelDir when the guest point release is
// newer than the host driver, while preserving host build flags (VGX_KVM_BUILD=1)
// and stripping guest-only GRID_BUILD=1.
func mergeConftestAndHeaders(h sys.Host, scratchDir, guestKernelDir, hostVer, guestVer string) error {
	if guestVer == "" || bundle.CompareVersions(guestVer, hostVer) <= 0 {
		return nil
	}

	// 1. header-presence-tests.mk: add any header names present in guest but absent in host.
	hostHdrPath := filepath.Join(scratchDir, "header-presence-tests.mk")
	guestHdrPath := filepath.Join(guestKernelDir, "header-presence-tests.mk")
	if hostHdr, err := h.ReadFile(hostHdrPath); err == nil {
		if guestHdr, err := h.ReadFile(guestHdrPath); err == nil {
			merged := mergeHeaderPresenceTests(hostHdr, guestHdr)
			if !bytes.Equal(merged, hostHdr) {
				if err := h.AtomicWriteFile(hostHdrPath, merged, 0o644); err != nil {
					return err
				}
			}
		}
	}

	// 2. conftest.sh: use newer guest conftest.sh with host build flags preserved.
	hostCTPath := filepath.Join(scratchDir, "conftest.sh")
	guestCTPath := filepath.Join(guestKernelDir, "conftest.sh")
	if hostCT, err := h.ReadFile(hostCTPath); err == nil {
		if guestCT, err := h.ReadFile(guestCTPath); err == nil {
			merged := mergeConftestScript(hostCT, guestCT)
			if err := h.AtomicWriteFile(hostCTPath, merged, 0o755); err != nil {
				return err
			}
		}
	}

	return nil
}

func mergeHeaderPresenceTests(hostData, guestData []byte) []byte {
	hostText := string(hostData)
	var extra []string
	for _, raw := range strings.Split(string(guestData), "\n") {
		tok := strings.TrimSpace(strings.TrimSuffix(strings.TrimSpace(raw), `\`))
		if tok == "" || strings.HasPrefix(tok, "#") || strings.Contains(tok, "=") {
			continue
		}
		if !strings.Contains(hostText, tok) {
			extra = append(extra, tok)
		}
	}
	if len(extra) == 0 {
		return hostData
	}
	var b strings.Builder
	b.Write(hostData)
	if len(hostData) > 0 && hostData[len(hostData)-1] != '\n' {
		b.WriteByte('\n')
	}
	b.WriteString("\n# Companion headers merged by geforce-sriov\n")
	for _, hdr := range extra {
		b.WriteString("NV_HEADER_PRESENCE_TESTS += " + hdr + "\n")
	}
	return []byte(b.String())
}

// mergeConftestScript replaces guest build-flavour flags (GRID_BUILD=1) with
// the host vGPU build-flavour flags (VGX_KVM_BUILD=1, etc.) from hostCT so
// newer conftest cases (such as vma_is_hugetlb) are available while keeping
// NV_VGX_KVM_BUILD defined and NV_GRID_BUILD undefined.
func mergeConftestScript(hostCT, guestCT []byte) []byte {
	isBuildFlagLine := func(line string) bool {
		t := strings.TrimSpace(line)
		for _, pfx := range []string{
			"VGX_BUILD=",
			"VGX_KVM_BUILD=",
			"GRID_BUILD=",
			"GRID_BUILD_CSP=",
			"VGX_DEVICE_VM_BUILD=",
		} {
			if strings.HasPrefix(t, pfx) {
				return true
			}
		}
		return false
	}

	var hostFlags []string
	for _, line := range strings.Split(string(hostCT), "\n") {
		if isBuildFlagLine(line) {
			hostFlags = append(hostFlags, line)
		}
	}

	var out []string
	injected := false
	for _, line := range strings.Split(string(guestCT), "\n") {
		if isBuildFlagLine(line) {
			if !injected {
				out = append(out, hostFlags...)
				injected = true
			}
			continue
		}
		out = append(out, line)
	}
	if !injected && len(hostFlags) > 0 {
		// Insert after shebang line if guest script had no build-flag line.
		if len(out) > 0 && strings.HasPrefix(out[0], "#!") {
			merged := make([]string, 0, len(out)+len(hostFlags))
			merged = append(merged, out[0])
			merged = append(merged, hostFlags...)
			merged = append(merged, out[1:]...)
			out = merged
		} else {
			out = append(hostFlags, out...)
		}
	}
	return []byte(strings.Join(out, "\n"))
}

func buildOpenNVKMS(ctx context.Context, h sys.Host, nvkmsSource, wantVersion, scratchDir, targetKernel string) (string, error) {
	fi, err := h.Stat(nvkmsSource)
	if err != nil {
		return "", fmt.Errorf("read NVKMS source %s: %w", nvkmsSource, err)
	}

	pubWork := h.RootPath(strings.TrimPrefix(config.StateDir, "/"), "build", targetKernel+".nvkms-work")
	_ = h.RemoveAll(pubWork)
	if err := h.MkdirAll(pubWork, 0o755); err != nil {
		return "", fmt.Errorf("create NVKMS work dir %s: %w", pubWork, err)
	}
	defer func() { _ = h.RemoveAll(pubWork) }()

	if fi.IsDir() {
		if err := copyTree(h, nvkmsSource, pubWork); err != nil {
			return "", fmt.Errorf("copy NVKMS source %s: %w", nvkmsSource, err)
		}
	} else {
		if err := extractNVKMSTarball(ctx, h, nvkmsSource, pubWork); err != nil {
			return "", err
		}
	}

	pubRoot, err := locateVersionMkDir(h, pubWork)
	if err != nil {
		return "", err
	}

	vmkData, err := h.ReadFile(filepath.Join(pubRoot, "version.mk"))
	if err != nil {
		return "", fmt.Errorf("read %s/version.mk: %w", pubRoot, err)
	}
	matches := nvVersionMkRe.FindAllStringSubmatch(string(vmkData), -1)
	if len(matches) != 1 {
		return "", fmt.Errorf("NVKMS version.mk does not uniquely define NVIDIA_VERSION (found %d)", len(matches))
	}
	gotVer := strings.TrimSpace(matches[0][1])
	if wantVersion != "" && gotVer != wantVersion {
		return "", fmt.Errorf("NVKMS source version %s does not match expected %s", gotVer, wantVersion)
	}

	nvkmsMakeDir := filepath.Join(pubRoot, "src", "nvidia-modeset")
	if _, err := h.Stat(filepath.Join(nvkmsMakeDir, "Makefile")); err != nil {
		return "", fmt.Errorf("NVKMS Makefile missing under %s", nvkmsMakeDir)
	}

	if err := verifyNoExperimentalPBMode(h, filepath.Join(pubRoot, "src")); err != nil {
		return "", err
	}

	_ = h.RemoveAll(filepath.Join(nvkmsMakeDir, "_out"))
	jobs := runtime.NumCPU()
	if jobs < 1 {
		jobs = 1
	}
	mkRes, err := h.RunWithEnv(ctx, nil, nvkmsMakeDir, "make", fmt.Sprintf("-j%d", jobs))
	if err != nil || mkRes.ExitCode != 0 {
		return "", fmt.Errorf("NVKMS core build failed: %v (%s)", err, strings.TrimSpace(mkRes.Stderr))
	}

	arch := kernelArch(ctx, h)
	blobPath := filepath.Join(nvkmsMakeDir, "_out", "Linux_"+arch, "nv-modeset-kernel.o")
	blobData, err := h.ReadFile(blobPath)
	if err != nil {
		return "", fmt.Errorf("NVKMS object missing after build (%s): %w", blobPath, err)
	}

	dstBlob := filepath.Join(scratchDir, "nvidia-modeset", "nv-modeset-kernel.o_binary")
	if err := h.AtomicWriteFile(dstBlob, blobData, 0o644); err != nil {
		return "", fmt.Errorf("install built nv-modeset-kernel.o: %w", err)
	}
	return gotVer, nil
}

func extractNVKMSTarball(ctx context.Context, h sys.Host, archivePath, dstDir string) error {
	raw, err := h.ReadFile(archivePath)
	if err != nil {
		return fmt.Errorf("read NVKMS archive %s: %w", archivePath, err)
	}

	var reader io.Reader = bytes.NewReader(raw)
	if len(raw) >= 2 && raw[0] == 0x1f && raw[1] == 0x8b {
		gz, err := gzip.NewReader(bytes.NewReader(raw))
		if err != nil {
			return fmt.Errorf("open gzip NVKMS archive %s: %w", archivePath, err)
		}
		defer gz.Close()
		reader = gz
	}

	tr := tar.NewReader(reader)
	extractedAny := false
	for {
		hdr, err := tr.Next()
		if err == io.EOF {
			break
		}
		if err != nil {
			if !extractedAny {
				// Non-tar/gzip archive (for example .tar.xz): fall back to system tar.
				tRes, tErr := h.Run(ctx, "tar", "-xf", archivePath, "-C", dstDir)
				if tErr != nil || tRes.ExitCode != 0 {
					return fmt.Errorf("extract NVKMS archive %s: %v (%s)", archivePath, tErr, strings.TrimSpace(tRes.Stderr))
				}
				return nil
			}
			return fmt.Errorf("read NVKMS tar archive %s: %w", archivePath, err)
		}
		extractedAny = true
		clean := filepath.ToSlash(filepath.Clean(hdr.Name))
		if clean == "." || clean == "" {
			continue
		}
		if strings.HasPrefix(clean, "/") || clean == ".." || strings.HasPrefix(clean, "../") || strings.Contains(clean, "/../") {
			return fmt.Errorf("unsafe NVKMS archive member %q", hdr.Name)
		}
		outPath := filepath.Join(dstDir, filepath.FromSlash(clean))
		switch hdr.Typeflag {
		case tar.TypeDir:
			if err := h.MkdirAll(outPath, 0o755); err != nil {
				return err
			}
		case tar.TypeReg, tar.TypeRegA:
			if err := h.MkdirAll(filepath.Dir(outPath), 0o755); err != nil {
				return err
			}
			data, err := io.ReadAll(tr)
			if err != nil {
				return fmt.Errorf("read NVKMS archive entry %s: %w", hdr.Name, err)
			}
			perm := fs.FileMode(hdr.Mode).Perm() &^ 0o022
			if perm == 0 {
				perm = 0o644
			}
			if err := h.WriteFile(outPath, data, perm); err != nil {
				return err
			}
		case tar.TypeXGlobalHeader, tar.TypeXHeader:
			continue
		default:
			return fmt.Errorf("unsupported NVKMS archive member type for %q", hdr.Name)
		}
	}
	if !extractedAny {
		return fmt.Errorf("NVKMS archive %s is empty", archivePath)
	}
	return nil
}

func locateVersionMkDir(h sys.Host, root string) (string, error) {
	if _, err := h.Stat(filepath.Join(root, "version.mk")); err == nil {
		return root, nil
	}
	entries, err := h.ReadDir(root)
	if err != nil {
		return "", fmt.Errorf("inspect NVKMS root %s: %w", root, err)
	}
	var found []string
	for _, de := range entries {
		if !de.IsDir() {
			continue
		}
		cand := filepath.Join(root, de.Name())
		if _, err := h.Stat(filepath.Join(cand, "version.mk")); err == nil {
			found = append(found, cand)
		}
	}
	if len(found) != 1 {
		return "", fmt.Errorf("cannot locate unique version.mk inside NVKMS source (found %d)", len(found))
	}
	return found[0], nil
}

func verifyNoExperimentalPBMode(h sys.Host, srcDir string) error {
	entries, err := h.ReadDir(srcDir)
	if err != nil {
		return nil
	}
	for _, de := range entries {
		p := filepath.Join(srcDir, de.Name())
		if de.IsDir() {
			if err := verifyNoExperimentalPBMode(h, p); err != nil {
				return err
			}
			continue
		}
		ext := filepath.Ext(de.Name())
		if ext != ".c" && ext != ".h" {
			continue
		}
		data, err := h.ReadFile(p)
		if err != nil {
			continue
		}
		for _, m := range nvkmsPBModeRe.FindAllStringSubmatch(string(data), -1) {
			if len(m) == 2 && m[1] != "0" {
				return fmt.Errorf("refusing experimental NVKMS_PB_MODE %s in %s", m[1], p)
			}
		}
	}
	return nil
}

func kernelArch(ctx context.Context, h sys.Host) string {
	switch runtime.GOARCH {
	case "amd64":
		return "x86_64"
	case "arm64":
		return "aarch64"
	}
	if res, err := h.Run(ctx, "uname", "-m"); err == nil && res.ExitCode == 0 {
		if v := strings.TrimSpace(res.Stdout); v != "" {
			return v
		}
	}
	return "x86_64"
}

func stampDRMVersion(h sys.Host, drmKbuildPath, drmVersion string) error {
	data, err := h.ReadFile(drmKbuildPath)
	if err != nil {
		return fmt.Errorf("read %s: %w", drmKbuildPath, err)
	}
	if drmStampLineRe.Match(data) {
		return fmt.Errorf("%s already carries a NVIDIA_DRM_VERSION_STRING stamp", drmKbuildPath)
	}
	stamp := fmt.Sprintf(`
# DRM talks to the NVKMS core, not the host RM version boundary.
NVIDIA_DRM_VERSION_STRING := %s
$(foreach _o, $(NVIDIA_DRM_OBJECTS), \
 $(eval CFLAGS_REMOVE_$(_o) += $$(filter -DNV_VERSION_STRING=%%,$$(ccflags-y))))
$(call ASSIGN_PER_OBJ_CFLAGS, $(NVIDIA_DRM_OBJECTS), \
 -DNV_VERSION_STRING=\"$(NVIDIA_DRM_VERSION_STRING)\")
`, drmVersion)
	out := append(append([]byte(nil), data...), []byte(stamp)...)
	return h.AtomicWriteFile(drmKbuildPath, out, 0o644)
}
