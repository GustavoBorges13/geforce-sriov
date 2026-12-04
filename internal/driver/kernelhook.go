package driver

import (
	"bytes"
	"context"
	"fmt"
	"path/filepath"
	"sort"
	"strings"

	"github.com/noon-at-cgn/geforce-sriov/internal/config"
	"github.com/noon-at-cgn/geforce-sriov/internal/devices"
	"github.com/noon-at-cgn/geforce-sriov/internal/sys"
)

const (
	DKMSModuleName    = "geforce-sriov"
	DKMSPLMModuleName = "geforce-sriov-plm"

	KernelHookBinName       = "geforce-sriov-kernel-hook"
	PostinstHookPath        = "/etc/kernel/postinst.d/geforce-sriov"
	HeaderPostinstPath      = "/etc/kernel/header_postinst.d/geforce-sriov"
	AptConfHookPath         = "/etc/apt/apt.conf.d/99geforce-sriov"
	KernelInstallHook       = "/etc/kernel/install.d/45-geforce-sriov.install"
	LegacyKernelInstallHook = "/etc/kernel/install.d/90-geforce-sriov.install"
	PacmanHookPath          = "/etc/pacman.d/hooks/90-geforce-sriov.hook"
)

// KernelHookResult summarizes which distro kernel hooks were installed.
type KernelHookResult struct {
	Installed []string
	Warnings  []string
}

// InstallDKMSLivepatch stages kernel/{geforce_sriov.c,Kbuild,Makefile,dkms.conf}
// and include/gs_devices.h into /usr/src/geforce-sriov-<version> and builds/installs
// the geforce_sriov PCI helper module (pci_bus_set_ops(), no CONFIG_LIVEPATCH
// required) via DKMS. When any staged source file changes or force is true,
// --force is passed to dkms build and dkms install so an already-installed
// module for the same version is rebuilt and replaced instead of silently kept.
func InstallDKMSLivepatch(ctx context.Context, h sys.Host, srcRoot, kernelRelease string, force bool) error {
	ver := devices.Version
	dstDir := h.RootPath("usr", "src", DKMSModuleName+"-"+ver)
	if err := h.MkdirAll(dstDir, 0o755); err != nil {
		return fmt.Errorf("create DKMS source dir %s: %w", dstDir, err)
	}

	hdrSrc := filepath.Join(srcRoot, "include", "gs_devices.h")
	if _, err := h.Stat(hdrSrc); err != nil {
		if alt := filepath.Join(srcRoot, "kernel", "gs_devices.h"); func() bool { _, e := h.Stat(alt); return e == nil }() {
			hdrSrc = alt
		}
	}
	files := []struct {
		src string
		dst string
	}{
		{filepath.Join(srcRoot, "kernel", "geforce_sriov.c"), filepath.Join(dstDir, "geforce_sriov.c")},
		{filepath.Join(srcRoot, "kernel", "Kbuild"), filepath.Join(dstDir, "Kbuild")},
		{filepath.Join(srcRoot, "kernel", "Makefile"), filepath.Join(dstDir, "Makefile")},
		{filepath.Join(srcRoot, "kernel", "dkms.conf"), filepath.Join(dstDir, "dkms.conf")},
		{hdrSrc, filepath.Join(dstDir, "gs_devices.h")},
	}

	changed := false
	for _, f := range files {
		data, err := h.ReadFile(f.src)
		if err != nil {
			return fmt.Errorf("read PCI helper module source %s: %w", f.src, err)
		}
		if filepath.Base(f.dst) == "dkms.conf" {
			data = []byte(strings.ReplaceAll(string(data), "@VERSION@", ver))
		}
		existing, readErr := h.ReadFile(f.dst)
		if readErr != nil || !bytes.Equal(existing, data) {
			changed = true
			if err := h.AtomicWriteFile(f.dst, data, 0o644); err != nil {
				return fmt.Errorf("write %s: %w", f.dst, err)
			}
		}
	}

	if _, err := h.LookPath("dkms"); err != nil {
		return fmt.Errorf("dkms not found in PATH; install dkms so the geforce_sriov PCI helper module can be built")
	}

	// dkms add is idempotent when already added (exit 3 / "already in the tree").
	addRes, err := h.Run(ctx, "dkms", "add", "-m", DKMSModuleName, "-v", ver)
	if (err != nil || addRes.ExitCode != 0) && !strings.Contains(strings.ToLower(addRes.Stderr+addRes.Stdout), "already") {
		return fmt.Errorf("dkms add %s/%s failed: %v (%s)", DKMSModuleName, ver, err, strings.TrimSpace(addRes.Stderr))
	}

	buildArgs := []string{"build"}
	installArgs := []string{"install"}
	if changed || force {
		buildArgs = append(buildArgs, "--force")
		installArgs = append(installArgs, "--force")
	}
	buildArgs = append(buildArgs, "-m", DKMSModuleName, "-v", ver)
	installArgs = append(installArgs, "-m", DKMSModuleName, "-v", ver)
	if kernelRelease != "" {
		buildArgs = append(buildArgs, "-k", kernelRelease)
		installArgs = append(installArgs, "-k", kernelRelease)
	}

	if bRes, err := h.Run(ctx, "dkms", buildArgs...); err != nil || bRes.ExitCode != 0 {
		return fmt.Errorf("dkms build %s/%s failed: %v (%s)", DKMSModuleName, ver, err, strings.TrimSpace(bRes.Stderr))
	}
	if iRes, err := h.Run(ctx, "dkms", installArgs...); err != nil || iRes.ExitCode != 0 {
		return fmt.Errorf("dkms install %s/%s failed: %v (%s)", DKMSModuleName, ver, err, strings.TrimSpace(iRes.Stderr))
	}
	return nil
}

// InstallDKMSPLMHelper stages kernel-plm/{*.c,*.h,Kbuild,Makefile,dkms.conf}
// into /usr/src/geforce-sriov-plm-<version> and builds/installs the
// geforce_sriov_plm SEC2 PLM helper module via DKMS. When any staged source
// file changes or force is true, --force is passed to dkms build and dkms
// install so an already-installed module for the same version is rebuilt.
func InstallDKMSPLMHelper(ctx context.Context, h sys.Host, srcRoot, kernelRelease string, force bool) error {
	ver := devices.Version
	srcDir := filepath.Join(srcRoot, "kernel-plm")
	if _, err := h.Stat(filepath.Join(srcDir, "main.c")); err != nil {
		return fmt.Errorf("SEC2 PLM helper source %s/main.c not found: %w", srcDir, err)
	}

	entries, err := h.ReadDir(srcDir)
	if err != nil {
		return fmt.Errorf("read SEC2 PLM helper source dir %s: %w", srcDir, err)
	}
	var names []string
	hasFile := make(map[string]bool)
	for _, de := range entries {
		if de.IsDir() {
			continue
		}
		name := de.Name()
		if isDKMSPLMSourceFile(name) {
			names = append(names, name)
			hasFile[name] = true
		}
	}
	for _, req := range []string{"main.c", "Kbuild", "Makefile", "dkms.conf"} {
		if !hasFile[req] {
			return fmt.Errorf("SEC2 PLM helper source %s is missing required file %s", srcDir, req)
		}
	}
	sort.Strings(names)

	dstDir := h.RootPath("usr", "src", DKMSPLMModuleName+"-"+ver)
	if err := h.MkdirAll(dstDir, 0o755); err != nil {
		return fmt.Errorf("create DKMS source dir %s: %w", dstDir, err)
	}

	changed := false
	for _, name := range names {
		srcPath := filepath.Join(srcDir, name)
		dstPath := filepath.Join(dstDir, name)
		data, err := h.ReadFile(srcPath)
		if err != nil {
			return fmt.Errorf("read SEC2 PLM helper source %s: %w", srcPath, err)
		}
		if name == "dkms.conf" {
			data = normalizeDKMSConfVersion(data, ver)
		}
		existing, readErr := h.ReadFile(dstPath)
		if readErr != nil || !bytes.Equal(existing, data) {
			changed = true
			if err := h.AtomicWriteFile(dstPath, data, 0o644); err != nil {
				return fmt.Errorf("write %s: %w", dstPath, err)
			}
		}
	}

	if _, err := h.LookPath("dkms"); err != nil {
		return fmt.Errorf("dkms not found in PATH; install dkms so the geforce_sriov_plm SEC2 PLM helper module can be built")
	}

	// dkms add is idempotent when already added (exit 3 / "already in the tree").
	addRes, err := h.Run(ctx, "dkms", "add", "-m", DKMSPLMModuleName, "-v", ver)
	if (err != nil || addRes.ExitCode != 0) && !strings.Contains(strings.ToLower(addRes.Stderr+addRes.Stdout), "already") {
		return fmt.Errorf("dkms add %s/%s failed: %v (%s)", DKMSPLMModuleName, ver, err, strings.TrimSpace(addRes.Stderr))
	}

	buildArgs := []string{"build"}
	installArgs := []string{"install"}
	if changed || force {
		buildArgs = append(buildArgs, "--force")
		installArgs = append(installArgs, "--force")
	}
	buildArgs = append(buildArgs, "-m", DKMSPLMModuleName, "-v", ver)
	installArgs = append(installArgs, "-m", DKMSPLMModuleName, "-v", ver)
	if kernelRelease != "" {
		buildArgs = append(buildArgs, "-k", kernelRelease)
		installArgs = append(installArgs, "-k", kernelRelease)
	}

	if bRes, err := h.Run(ctx, "dkms", buildArgs...); err != nil || bRes.ExitCode != 0 {
		return fmt.Errorf("dkms build %s/%s failed: %v (%s)", DKMSPLMModuleName, ver, err, strings.TrimSpace(bRes.Stderr))
	}
	if iRes, err := h.Run(ctx, "dkms", installArgs...); err != nil || iRes.ExitCode != 0 {
		return fmt.Errorf("dkms install %s/%s failed: %v (%s)", DKMSPLMModuleName, ver, err, strings.TrimSpace(iRes.Stderr))
	}
	return nil
}

// RemoveDKMSPLMHelper removes the geforce-sriov-plm DKMS module across all
// kernels and deletes /usr/src/geforce-sriov-plm-<version>.
func RemoveDKMSPLMHelper(ctx context.Context, h sys.Host) error {
	ver := devices.Version
	if _, err := h.LookPath("dkms"); err == nil {
		_, _ = h.Run(ctx, "dkms", "remove", DKMSPLMModuleName+"/"+ver, "--all")
	}
	return h.RemoveAll(h.RootPath("usr", "src", DKMSPLMModuleName+"-"+ver))
}

func isDKMSPLMSourceFile(name string) bool {
	if name == "Kbuild" || name == "Makefile" || name == "dkms.conf" {
		return true
	}
	return strings.HasSuffix(name, ".c") || strings.HasSuffix(name, ".h")
}

func normalizeDKMSConfVersion(data []byte, ver string) []byte {
	text := strings.ReplaceAll(string(data), "@VERSION@", ver)
	lines := strings.Split(text, "\n")
	for i, line := range lines {
		if strings.HasPrefix(strings.TrimSpace(line), "PACKAGE_VERSION=") {
			lines[i] = fmt.Sprintf("PACKAGE_VERSION=%q", ver)
		}
	}
	return []byte(strings.Join(lines, "\n"))
}

// InstallKernelHooks installs /usr/local/bin/geforce-sriov-kernel-hook (or
// <binDir>/geforce-sriov-kernel-hook) plus the distribution-appropriate hooks
// for Debian/Proxmox (postinst.d, header_postinst.d, apt.conf.d), Fedora/systemd
// (kernel-install), and Arch (pacman).
func InstallKernelHooks(h sys.Host, binDir string) (*KernelHookResult, error) {
	if binDir == "" {
		binDir = "/usr/local/bin"
	}
	res := &KernelHookResult{}
	hookScript := renderKernelHookScript(binDir)

	// Always install the helper script beside the CLI binary.
	helperLogical := filepath.Join(binDir, KernelHookBinName)
	helperFull := h.RootPath(strings.TrimPrefix(helperLogical, "/"))
	if err := h.MkdirAll(filepath.Dir(helperFull), 0o755); err != nil {
		return nil, fmt.Errorf("create %s: %w", filepath.Dir(helperFull), err)
	}
	if err := h.AtomicWriteFile(helperFull, []byte(hookScript), 0o755); err != nil {
		return nil, fmt.Errorf("write %s: %w", helperFull, err)
	}
	res.Installed = append(res.Installed, helperLogical)

	hasPostinst := false
	for _, logical := range []string{PostinstHookPath, HeaderPostinstPath} {
		dirFull := h.RootPath(strings.TrimPrefix(filepath.Dir(logical), "/"))
		if fi, err := h.Stat(dirFull); err == nil && fi.IsDir() {
			full := h.RootPath(strings.TrimPrefix(logical, "/"))
			if err := h.AtomicWriteFile(full, []byte(hookScript), 0o755); err != nil {
				return nil, fmt.Errorf("write %s: %w", full, err)
			}
			res.Installed = append(res.Installed, logical)
			if logical == PostinstHookPath {
				hasPostinst = true
			}
		}
	}

	if hasPostinst {
		aptDir := h.RootPath("etc", "apt", "apt.conf.d")
		if fi, err := h.Stat(aptDir); err == nil && fi.IsDir() {
			aptFull := h.RootPath(strings.TrimPrefix(AptConfHookPath, "/"))
			if err := h.AtomicWriteFile(aptFull, []byte(aptHookSnippet()), 0o644); err != nil {
				return nil, fmt.Errorf("write %s: %w", aptFull, err)
			}
			res.Installed = append(res.Installed, AptConfHookPath)
		}
	}

	// Fedora / systemd kernel-install (independent of postinst.d; priority 45
	// runs after 40-dkms.install and before 50-dracut.install).
	etcKI := h.RootPath("etc", "kernel", "install.d")
	usrKI := h.RootPath("usr", "lib", "kernel", "install.d")
	_, errEtc := h.Stat(etcKI)
	_, errUsr := h.Stat(usrKI)
	if errEtc == nil || errUsr == nil {
		if err := h.MkdirAll(etcKI, 0o755); err != nil {
			return nil, fmt.Errorf("create %s: %w", etcKI, err)
		}
		kiFull := h.RootPath(strings.TrimPrefix(KernelInstallHook, "/"))
		if err := h.AtomicWriteFile(kiFull, []byte(kernelInstallSnippet(helperLogical)), 0o755); err != nil {
			return nil, fmt.Errorf("write %s: %w", kiFull, err)
		}
		res.Installed = append(res.Installed, KernelInstallHook)
	}
	legacyKI := h.RootPath(strings.TrimPrefix(LegacyKernelInstallHook, "/"))
	if _, err := h.Lstat(legacyKI); err == nil {
		_ = h.Remove(legacyKI)
	}

	// Arch pacman hook.
	pacmanDir := h.RootPath("etc", "pacman.d")
	if fi, err := h.Stat(pacmanDir); err == nil && fi.IsDir() {
		hooksDir := filepath.Join(pacmanDir, "hooks")
		if err := h.MkdirAll(hooksDir, 0o755); err != nil {
			return nil, fmt.Errorf("create %s: %w", hooksDir, err)
		}
		pacFull := h.RootPath(strings.TrimPrefix(PacmanHookPath, "/"))
		if err := h.AtomicWriteFile(pacFull, []byte(pacmanHookSnippet(helperLogical)), 0o644); err != nil {
			return nil, fmt.Errorf("write %s: %w", pacFull, err)
		}
		res.Installed = append(res.Installed, PacmanHookPath)
	}

	return res, nil
}

func renderKernelHookScript(binDir string) string {
	return fmt.Sprintf(`#!/bin/sh
# SPDX-License-Identifier: MIT
# geforce-sriov %s: kernel upgrade hook (always exits 0 so package managers never fail).

kernel=${1:-}
cli=%s/geforce-sriov
state=%s
failed=$state/kernel-hook-failed
logs=$state/kernel-hook-logs

case $kernel in ''|.*|*/*) exit 0 ;; esac
[ -x "$cli" ] && [ -f "$state/driver-build" ] || exit 0

say() {
    printf 'geforce-sriov: %%s\n' "$*" >&2
    logger -t geforce-sriov-kernel-hook -- "$*" >/dev/null 2>&1 || true
}

if [ "$kernel" = --retry ]; then
    current=$(sed -n 's/^kernel=//p' "$state/driver-build" 2>/dev/null)
    for dir in /lib/modules/*/; do
        k=${dir%%/}
        k=${k##*/}
        case $k in ''|'*'|.*) continue ;; esac
        [ -f "/lib/modules/$k/build/Makefile" ] || continue
        [ -e "/boot/vmlinuz-$k" ] || [ -e "/lib/modules/$k/vmlinuz" ] || continue
        if [ "$k" = "$current" ] || [ -e "$state/driver-builds/$k" ]; then
            continue
        fi
        GS_HOOK_RETRY=1 sh "$0" "$k" || :
    done
    exit 0
fi

if [ ! -f "/lib/modules/$kernel/build/Makefile" ]; then
    mkdir -p "$failed" 2>/dev/null
    printf 'the headers of kernel %%s are not installed\n' "$kernel" >"$failed/$kernel" 2>/dev/null
    say "headers for kernel $kernel are not installed; run: sudo geforce-sriov rebuild --kernel $kernel"
    exit 0
fi

mkdir -p "$logs" 2>/dev/null
log=$logs/$kernel.log
say "rebuilding NVIDIA driver for kernel $kernel (log: $log)"

tries=0
max=5
[ -z "${GS_HOOK_RETRY:-}" ] || max=0
while :; do
    "$cli" rebuild --kernel "$kernel" >"$log" 2>&1 </dev/null
    rc=$?
    [ "$rc" -eq 4 ] && [ "$tries" -lt "$max" ] || break
    tries=$((tries + 1))
    sleep 10
done

if [ "$rc" -eq 4 ] && [ -n "${GS_HOOK_RETRY:-}" ]; then
    say "another geforce-sriov process is running; next apt/pacman run will retry"
    exit 0
fi

if [ "$rc" -eq 0 ]; then
    rm -f "$failed/$kernel" 2>/dev/null
    say "NVIDIA module for kernel $kernel is built (details: $log)"
else
    mkdir -p "$failed" 2>/dev/null
    printf 'exit %%s; see %%s\n' "$rc" "$log" >"$failed/$kernel" 2>/dev/null
    say "rebuild for kernel $kernel failed (exit $rc); see $log, then run: sudo geforce-sriov rebuild --kernel $kernel"
fi
exit 0
`, devices.Version, binDir, config.StateDir)
}

func aptHookSnippet() string {
	return "// geforce-sriov: build NVIDIA's module for installed kernels whose headers arrived after the image.\n" +
		"DPkg::Post-Invoke { \"if [ -x /etc/kernel/postinst.d/geforce-sriov ]; then /etc/kernel/postinst.d/geforce-sriov --retry >&2 || true; fi\"; };\n"
}

func kernelInstallSnippet(helperPath string) string {
	return fmt.Sprintf(`#!/bin/sh
# SPDX-License-Identifier: MIT
# geforce-sriov %s: systemd kernel-install plugin (always exits 0).
[ "${1:-}" = add ] || exit 0
hook=%s
[ -x "$hook" ] || exit 0
"$hook" "${2:-}" || :
exit 0
`, devices.Version, helperPath)
}

func pacmanHookSnippet(helperPath string) string {
	return fmt.Sprintf(`# geforce-sriov %s: rebuild NVIDIA module after kernel or headers upgrade.
[Trigger]
Operation = Install
Operation = Upgrade
Type = Path
Target = usr/lib/modules/*/build/include/
Target = usr/lib/modules/*/modules.order

[Action]
Description = Building NVIDIA's module for geforce-sriov
When = PostTransaction
Exec = %s --retry
`, devices.Version, helperPath)
}
