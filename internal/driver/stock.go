package driver

import (
	"bytes"
	"context"
	"debug/elf"
	"fmt"
	"path/filepath"
	"strings"

	"github.com/noon-at-cgn/geforce-sriov/internal/config"
	"github.com/noon-at-cgn/geforce-sriov/internal/sys"
)

// StockModuleBackupPath returns the versioned stock module backup path:
// /var/lib/geforce-sriov/stock/<kernel>/<driverVersion>/<modName>.ko.
func StockModuleBackupPath(h sys.Host, kernel, driverVer, modName string) string {
	return h.RootPath(strings.TrimPrefix(config.StockDir, "/"), kernel, driverVer, modName+".ko")
}

// LegacyStockModuleBackupPath returns the kernel-level stock module path:
// /var/lib/geforce-sriov/stock/<kernel>/<modName>.ko.
func LegacyStockModuleBackupPath(h sys.Host, kernel, modName string) string {
	return h.RootPath(strings.TrimPrefix(config.StockDir, "/"), kernel, modName+".ko")
}

// StockBackupPath returns the versioned stock nvidia.ko backup path:
// /var/lib/geforce-sriov/stock/<kernel>/<driverVersion>/nvidia.ko.
func StockBackupPath(h sys.Host, kernel, driverVer string) string {
	return StockModuleBackupPath(h, kernel, driverVer, "nvidia")
}

// LegacyStockBackupPath returns the kernel-level stock nvidia.ko path
// (/var/lib/geforce-sriov/stock/<kernel>/nvidia.ko), which newer builds
// maintain as a relative symlink to <driverVersion>/nvidia.ko.
func LegacyStockBackupPath(h sys.Host, kernel string) string {
	return LegacyStockModuleBackupPath(h, kernel, "nvidia")
}

// ReadModuleVersionFromELF extracts the version= field from an uncompressed
// kernel module's .modinfo ELF section. Returns "" if data is not a valid ELF
// module or carries no version= entry.
func ReadModuleVersionFromELF(data []byte) string {
	f, err := elf.NewFile(bytes.NewReader(data))
	if err != nil {
		return ""
	}
	sec := f.Section(".modinfo")
	if sec == nil {
		return ""
	}
	raw, err := sec.Data()
	if err != nil {
		return ""
	}
	for _, entry := range bytes.Split(raw, []byte{0}) {
		if len(entry) > len("version=") && bytes.HasPrefix(entry, []byte("version=")) {
			return strings.TrimSpace(string(entry[len("version="):]))
		}
	}
	return ""
}

type stockLookupResult struct {
	rawKO            []byte
	sha256           string
	staleLegacyVer   string
	staleLegacyBytes []byte
	warnings         []string
}

func resolveStockForBuild(
	ctx context.Context,
	h sys.Host,
	targetKernel, driverVer, installedPath, installedExt string,
	existingRec config.BuildRecord,
	hasExistingRec bool,
) (stockLookupResult, error) {
	var out stockLookupResult

	// 1. Prefer the versioned stock backup keyed by (targetKernel, driverVer).
	versionedPath := StockBackupPath(h, targetKernel, driverVer)
	if b, err := h.ReadFile(versionedPath); err == nil && len(b) > 0 {
		if modVer := ReadModuleVersionFromELF(b); modVer == "" || modVer == driverVer {
			out.rawKO = b
			out.sha256 = sha256Hex(b)
			return out, nil
		}
	}

	// 2. Inspect a legacy unversioned regular file at stock/<kernel>/nvidia.ko.
	//    Symlinks point at another versioned backup and are skipped here.
	legacyPath := LegacyStockBackupPath(h, targetKernel)
	if lfi, err := h.Lstat(legacyPath); err == nil && lfi.Mode().IsRegular() {
		if b, err := h.ReadFile(legacyPath); err == nil && len(b) > 0 {
			legacyVer := ReadModuleVersionFromELF(b)
			if legacyVer == "" && hasExistingRec && existingRec.DriverVersion != "" {
				legacyVer = existingRec.DriverVersion
			}
			if legacyVer == "" || legacyVer == driverVer {
				out.rawKO = b
				out.sha256 = sha256Hex(b)
				return out, nil
			}
			// Legacy backup belongs to a different driver branch (for example,
			// 620.70.04 left over after switching to 580.159.01 without uninstall).
			out.staleLegacyVer = legacyVer
			out.staleLegacyBytes = b
		}
	}

	// 3. No matching backup exists yet; inspect the currently installed module.
	if installedPath == "" {
		return out, nil
	}

	// Never treat our own previously built patched module as stock.
	if hasExistingRec && existingRec.ModuleSHA256 != "" {
		if curSHA, err := sys.FileSHA256(h, installedPath); err == nil && curSHA == existingRec.ModuleSHA256 {
			out.warnings = append(out.warnings, fmt.Sprintf(
				"no stock nvidia.ko backup found for driver %s (installed module matches previous patched build); skipping post-link .text diff (pre-link nv-kernel.o_binary .text verification passed)",
				driverVer))
			return out, nil
		}
	}

	raw, err := readDecompressedModule(ctx, h, installedPath, installedExt)
	if err != nil {
		return out, fmt.Errorf("read stock module %s: %w", installedPath, err)
	}
	if modVer := ReadModuleVersionFromELF(raw); modVer != "" && modVer != driverVer {
		out.warnings = append(out.warnings, fmt.Sprintf(
			"installed nvidia module version (%s) differs from target driver %s; skipping post-link .text diff and stock backup (pre-link nv-kernel.o_binary .text verification passed)",
			modVer, driverVer))
		return out, nil
	}
	out.rawKO = raw
	out.sha256 = sha256Hex(raw)
	return out, nil
}

func saveStockBackup(h sys.Host, targetKernel, driverVer string, lookup stockLookupResult) error {
	legacyPath := LegacyStockBackupPath(h, targetKernel)

	// Archive any mismatched legacy unversioned regular file under its own
	// driver version so switching back later still has it, and clear the
	// misleading unversioned path.
	if lookup.staleLegacyVer != "" && len(lookup.staleLegacyBytes) > 0 {
		staleDest := StockBackupPath(h, targetKernel, lookup.staleLegacyVer)
		if _, err := h.Stat(staleDest); err != nil {
			if err := h.MkdirAll(filepath.Dir(staleDest), 0o755); err != nil {
				return fmt.Errorf("create stock backup dir: %w", err)
			}
			if err := h.AtomicWriteFile(staleDest, lookup.staleLegacyBytes, 0o644); err != nil {
				return fmt.Errorf("archive legacy stock backup %s: %w", staleDest, err)
			}
		}
		if lfi, err := h.Lstat(legacyPath); err == nil && lfi.Mode().IsRegular() {
			_ = h.Remove(legacyPath)
		}
	}

	if len(lookup.rawKO) == 0 {
		// If the active symlink points at a different driver version, remove it
		// (leaving the other driver's versioned backup intact) so
		// stock/<kernel>/nvidia.ko never points at the wrong driver.
		if target, err := h.Readlink(legacyPath); err == nil {
			wantTarget := filepath.Join(driverVer, "nvidia.ko")
			if target != wantTarget {
				_ = h.Remove(legacyPath)
			}
		}
		return nil
	}

	versionedPath := StockBackupPath(h, targetKernel, driverVer)
	if _, err := h.Stat(versionedPath); err != nil {
		if err := h.MkdirAll(filepath.Dir(versionedPath), 0o755); err != nil {
			return fmt.Errorf("create stock backup dir: %w", err)
		}
		if err := h.AtomicWriteFile(versionedPath, lookup.rawKO, 0o644); err != nil {
			return fmt.Errorf("write stock backup %s: %w", versionedPath, err)
		}
	}

	// Maintain stock/<kernel>/nvidia.ko as a relative symlink to the active
	// driver version's stock backup for backward compatibility.
	relTarget := filepath.Join(driverVer, "nvidia.ko")
	if _, err := ensureSymlink(h, legacyPath, relTarget); err != nil {
		return fmt.Errorf("update stock backup symlink %s -> %s: %w", legacyPath, relTarget, err)
	}
	return nil
}

// saveCompanionStockBackup preserves the stock copy of a patched companion
// module (such as nvidia-vgpu-vfio) under stock/<kernel>/<driverVersion>/<mod>.ko
// before installation overwrites it, never overwriting an existing versioned
// backup or backing up a module that already carries patchedMarker.
func saveCompanionStockBackup(ctx context.Context, h sys.Host, targetKernel, driverVer, modName string, patchedMarker []byte) error {
	versionedPath := StockModuleBackupPath(h, targetKernel, driverVer, modName)
	legacyPath := LegacyStockModuleBackupPath(h, targetKernel, modName)
	relTarget := filepath.Join(driverVer, modName+".ko")

	if b, err := h.ReadFile(versionedPath); err == nil && len(b) > 0 {
		if modVer := ReadModuleVersionFromELF(b); modVer == "" || modVer == driverVer {
			if _, err := ensureSymlink(h, legacyPath, relTarget); err != nil {
				return fmt.Errorf("update stock backup symlink %s -> %s: %w", legacyPath, relTarget, err)
			}
			return nil
		}
	}

	installedPath, installedExt := findInstalledModule(h, targetKernel, modName)
	if installedPath == "" {
		return nil
	}
	raw, err := readDecompressedModule(ctx, h, installedPath, installedExt)
	if err != nil {
		return fmt.Errorf("read stock %s module %s: %w", modName, installedPath, err)
	}
	if len(raw) == 0 {
		return nil
	}
	if modVer := ReadModuleVersionFromELF(raw); modVer != "" && modVer != driverVer {
		return nil
	}
	if len(patchedMarker) > 0 && bytes.Contains(raw, patchedMarker) {
		return nil
	}

	if err := h.MkdirAll(filepath.Dir(versionedPath), 0o755); err != nil {
		return fmt.Errorf("create stock backup dir: %w", err)
	}
	if err := h.AtomicWriteFile(versionedPath, raw, 0o644); err != nil {
		return fmt.Errorf("write stock backup %s: %w", versionedPath, err)
	}
	if _, err := ensureSymlink(h, legacyPath, relTarget); err != nil {
		return fmt.Errorf("update stock backup symlink %s -> %s: %w", legacyPath, relTarget, err)
	}
	return nil
}
