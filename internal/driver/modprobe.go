package driver

import (
	"bytes"
	"fmt"
	"io/fs"
	"path/filepath"
	"sort"
	"strings"

	"github.com/noon-at-cgn/geforce-sriov/internal/config"
	"github.com/noon-at-cgn/geforce-sriov/internal/devices"
	"github.com/noon-at-cgn/geforce-sriov/internal/sys"
)

const (
	ModprobeDir          = "/etc/modprobe.d"
	ModprobeNvidiaPath   = "/etc/modprobe.d/geforce-sriov-nvidia.conf"
	ModprobeRegistryPath = "/etc/modprobe.d/geforce-sriov-registry.conf"
	ModprobeAutoloadPath = "/etc/modprobe.d/geforce-sriov-autoload.conf"

	NvidiaCPUModprobeLine           = "options nvidia NVreg_EnableGpuFirmware=0\n"
	NvidiaResizableBarLine          = "options nvidia NVreg_EnableResizableBar=1\n"
	NvidiaUnprivilegedProfilingLine = "options nvidia NVreg_RestrictProfilingToAdminUsers=0\n"
	NvidiaUVMDisableHMMLine         = "options nvidia_uvm uvm_disable_hmm=1\n"
	BlackwellRegistryDword          = "Rm4598628=0xbf5ae9c6"
	P2PRegistryDwords               = "RMPcieP2PType=1;RMForceStaticBar1=1"
	LiveMigrationDisableDword       = "RmEnableKvmVgpuMigration=0"
)

const autoloadBlockContent = "" +
	"alias pci:v000010DEd*sv*sd*bc06sc80i00* off\n" +
	"alias pci:v000010DEd*sv*sd*bc03sc02i00* off\n" +
	"alias pci:v000010DEd*sv*sd*bc03sc00i00* off\n"

// ModprobeResult summarizes what SyncModprobe wrote, removed, or warned about.
type ModprobeResult struct {
	Changed  []string
	Removed  []string
	Warnings []string
}

// SchedulerRmPVMRL returns NVIDIA's RmPVMRL registry DWORD value for policy
// (0 for best-effort default, 0x01 for equal-share, 0x11 for fixed-share).
func SchedulerRmPVMRL(p config.SchedulerPolicy) uint32 {
	switch p {
	case config.SchedEqualShare:
		return 0x01
	case config.SchedFixedShare:
		return 0x11
	default:
		return 0
	}
}

// ComputeStaticBar1RsvdMB computes the per-device RMIncreaseRsvdMemorySizeMB
// bump needed for RMForceStaticBar1=1 on GPUs whose physical Resizable BAR1
// aperture is >= 4 GiB and <= total VRAM (e.g. 16 GiB BAR1 on a 16 GiB RTX 5060 Ti).
// Returns 0 when Static BAR1 already fits without extra reserved memory (BAR1 > VRAM)
// or when ReBAR is inactive (BAR1 < 4 GiB) or VRAM size is unknown.
func ComputeStaticBar1RsvdMB(bar1Bytes uint64, fbTotalMiB int) int {
	const minReBARBytes = uint64(4) << 30
	if bar1Bytes < minReBARBytes || fbTotalMiB <= 0 {
		return 0
	}
	bar1MiB := int(bar1Bytes / (1024 * 1024))
	nominalVRAMMiB := NominalMemMiB(fbTotalMiB)
	if bar1MiB > nominalVRAMMiB {
		return 0
	}
	effectiveTotal := fbTotalMiB
	if effectiveTotal == nominalVRAMMiB {
		// Nominal GiB without live ECC/VBIOS floor; match observed ~73 MiB floor
		// so a 16 GiB VRAM / 16 GiB BAR1 GPU computes exact 113 MiB.
		effectiveTotal -= 73
	}
	deficit := (effectiveTotal - 223 + 2) - (bar1MiB - 512)
	rsvd := (deficit + 8 + 1) / 2
	if rsvd < 113 {
		rsvd = 113
	}
	return rsvd
}

// FormatPerDeviceRegistryOption builds the merged NVreg_RegistryDwordsPerDevice
// line combining per-device scheduler (RmPVMRL) and P2P static-BAR1 reservation
// keys on a single `pci=<bdf>;...` clause per GPU, or "" if none apply.
// Per-device P2P keys are emitted only when P2P is enabled on a multi-GPU host
// (len(cfg.BDFs) >= 2) so single-GPU hosts never reserve 113 MiB unnecessarily.
func FormatPerDeviceRegistryOption(cfg config.Config, cards ...CardInfo) string {
	cardsByBDF := make(map[devices.BDF]CardInfo, len(cards))
	for _, c := range cards {
		cardsByBDF[c.BDF] = c
	}
	p2pOn := cfg.P2PEnabled() && len(cfg.BDFs) >= 2

	var clauses []string
	for _, bdf := range cfg.BDFs {
		var kvs []string
		if v := SchedulerRmPVMRL(cfg.SchedulerFor(bdf)); v != 0 {
			kvs = append(kvs, fmt.Sprintf("RmPVMRL=0x%08x", v))
		}
		if p2pOn {
			if c, ok := cardsByBDF[bdf]; ok {
				if rsvd := ComputeStaticBar1RsvdMB(c.BAR1Size, c.FBTotalMiB); rsvd > 0 {
					kvs = append(kvs,
						"RMForceStaticBar1=1",
						fmt.Sprintf("RMIncreaseRsvdMemorySizeMB=%d", rsvd),
						"RMPcieP2PType=1",
					)
				}
			}
		}
		if len(kvs) == 0 {
			continue
		}
		clauses = append(clauses, fmt.Sprintf("pci=%s;%s", bdf.String(), strings.Join(kvs, ";")))
	}
	if len(clauses) == 0 {
		return ""
	}
	return fmt.Sprintf("options nvidia NVreg_RegistryDwordsPerDevice=\"%s\"\n", strings.Join(clauses, ";"))
}

// FormatSchedulerRegistryOption builds the NVreg_RegistryDwordsPerDevice line
// for all selected cards that use a non-default scheduler policy, or "".
func FormatSchedulerRegistryOption(cfg config.Config) string {
	return FormatPerDeviceRegistryOption(cfg)
}

// SyncModprobe verifies and writes all geforce-sriov /etc/modprobe.d files:
//   - geforce-sriov-nvidia.conf   (NVreg_EnableGpuFirmware=0, plus NVreg_EnableResizableBar=1 when DC unlocks or multi-GPU P2P is active, NVreg_RestrictProfilingToAdminUsers=0 when host CUDA or DC unlocks is active, and uvm_disable_hmm=1 when host CUDA, host display, or multi-GPU P2P is active)
//   - geforce-sriov-registry.conf (Rm4598628=0xbf5ae9c6 + optional multi-GPU R620+ P2P dwords + optional RmEnableKvmVgpuMigration=0 + merged per-device dwords)
//   - geforce-sriov-autoload.conf (PCI class alias mask while any GPU is selected)
//
// Obs #1 fix: SyncModprobe runs unconditionally on BOTH full builds and the
// fast-path ("already prepared"), ensuring a missing/deleted modprobe.d file
// is always recreated.
func SyncModprobe(h sys.Host, cfg config.Config, cards ...CardInfo) (*ModprobeResult, error) {
	modprobeDir := h.RootPath(strings.TrimPrefix(ModprobeDir, "/"))
	if err := h.MkdirAll(modprobeDir, 0o755); err != nil {
		return nil, fmt.Errorf("create %s: %w", modprobeDir, err)
	}

	p2pActive := cfg.P2PEnabled() && len(cfg.BDFs) >= 2
	if p2pActive {
		if ver, err := DetectInstalledDriverVersion(h); err == nil {
			if major := devices.VersionMajor(ver); major > 0 && major < 620 {
				p2pActive = false
			}
		}
	}

	res := &ModprobeResult{}

	// Inspect other /etc/modprobe.d/*.conf files for conflicts or existing settings.
	otherDwordsCovered := false
	if entries, err := h.ReadDir(modprobeDir); err == nil {
		names := make([]string, 0, len(entries))
		for _, de := range entries {
			names = append(names, de.Name())
		}
		sort.Strings(names)
		for _, name := range names {
			if !strings.HasSuffix(name, ".conf") {
				continue
			}
			if name == filepath.Base(ModprobeNvidiaPath) ||
				name == filepath.Base(ModprobeRegistryPath) ||
				name == filepath.Base(ModprobeAutoloadPath) {
				continue
			}
			full := filepath.Join(modprobeDir, name)
			data, err := h.ReadFile(full)
			if err != nil {
				continue
			}
			for _, raw := range strings.Split(string(data), "\n") {
				line := strings.TrimSpace(raw)
				if line == "" || strings.HasPrefix(line, "#") {
					continue
				}
				if strings.Contains(line, "NVreg_EnableGpuFirmware=1") {
					res.Warnings = append(res.Warnings, fmt.Sprintf(
						"%s enables GSP (NVreg_EnableGpuFirmware=1); remove it so CPU-RM stays active",
						full,
					))
				}
				if strings.Contains(line, "NVreg_RegistryDwords=") && !strings.Contains(line, "NVreg_RegistryDwordsPerDevice=") {
					hasBW := strings.Contains(line, BlackwellRegistryDword)
					hasP2P := !p2pActive || strings.Contains(line, "RMPcieP2PType=1")
					hasLiveMig := cfg.LiveMigration || strings.Contains(line, LiveMigrationDisableDword)
					if hasBW && hasP2P && hasLiveMig {
						otherDwordsCovered = true
					} else {
						if !hasBW {
							res.Warnings = append(res.Warnings, fmt.Sprintf(
								"%s sets NVreg_RegistryDwords without %s; add ;%s there so Blackwell GPUs attach",
								full, BlackwellRegistryDword, BlackwellRegistryDword,
							))
						}
						if !hasP2P {
							res.Warnings = append(res.Warnings, fmt.Sprintf(
								"%s sets NVreg_RegistryDwords without %s; add ;%s there for BAR1 P2P",
								full, P2PRegistryDwords, P2PRegistryDwords,
							))
						}
						if !hasLiveMig {
							res.Warnings = append(res.Warnings, fmt.Sprintf(
								"%s sets NVreg_RegistryDwords without %s; add ;%s there so live_migration=off takes effect",
								full, LiveMigrationDisableDword, LiveMigrationDisableDword,
							))
						}
					}
				}
				if p2pActive && strings.Contains(line, "ForceP2P=") {
					res.Warnings = append(res.Warnings, fmt.Sprintf(
						"%s sets ForceP2P=; remove ForceP2P when using geforce-sriov P2P (clean p2p-status-clean computes status without ForceP2P)",
						full,
					))
				}
			}
		}
	}

	// 1. geforce-sriov-nvidia.conf (always ensured; fixes Obs #1).
	// Include NVreg_EnableResizableBar=1 for DC unlocks / multi-GPU P2P so host PF BAR1 expands
	// automatically at probe when BIOS left it at 256 MiB, NVreg_RestrictProfilingToAdminUsers=0
	// for non-root host profiling when host CUDA or DC unlocks is active, and defensive
	// uvm_disable_hmm=1 whenever host CUDA, host display, or multi-GPU P2P uses UVM.
	nvidiaContent := NvidiaCPUModprobeLine
	if cfg.DCUnlocks || p2pActive {
		nvidiaContent += NvidiaResizableBarLine
	}
	if cfg.HostCUDA || cfg.DCUnlocks {
		nvidiaContent += NvidiaUnprivilegedProfilingLine
	}
	if cfg.HostCUDA || cfg.KeepBootDisplay() || p2pActive {
		nvidiaContent += NvidiaUVMDisableHMMLine
	}
	if defaultVGPUParams := cfg.FormatDefaultVGPUParams(); defaultVGPUParams != "" {
		nvidiaContent += fmt.Sprintf("options nvidia_vgpu_vfio default_vgpu_params=\"%s\"\n", defaultVGPUParams)
	}
	nvidiaConf := h.RootPath(strings.TrimPrefix(ModprobeNvidiaPath, "/"))
	changed, err := writeIfDifferent(h, nvidiaConf, []byte(nvidiaContent), 0o644)
	if err != nil {
		return nil, fmt.Errorf("write %s: %w", nvidiaConf, err)
	}
	if changed {
		res.Changed = append(res.Changed, ModprobeNvidiaPath)
	}

	// 2. geforce-sriov-registry.conf (always sets Rm4598628=0xbf5ae9c6 + optional P2P/live-migration dwords + merged per-device dwords).
	var regBuf strings.Builder
	if !otherDwordsCovered {
		globalDwords := BlackwellRegistryDword
		if p2pActive {
			globalDwords += ";" + P2PRegistryDwords
		}
		if !cfg.LiveMigration {
			globalDwords += ";" + LiveMigrationDisableDword
		}
		regBuf.WriteString("options nvidia NVreg_RegistryDwords=\"" + globalDwords + "\"\n")
	}
	perDevCfg := cfg
	if !p2pActive {
		perDevCfg.P2P = config.P2POff
	}
	if perDevLine := FormatPerDeviceRegistryOption(perDevCfg, cards...); perDevLine != "" {
		regBuf.WriteString(perDevLine)
	}
	registryConf := h.RootPath(strings.TrimPrefix(ModprobeRegistryPath, "/"))
	if regBuf.Len() > 0 {
		changed, err := writeIfDifferent(h, registryConf, []byte(regBuf.String()), 0o644)
		if err != nil {
			return nil, fmt.Errorf("write %s: %w", registryConf, err)
		}
		if changed {
			res.Changed = append(res.Changed, ModprobeRegistryPath)
		}
	} else if _, err := h.Lstat(registryConf); err == nil {
		if err := h.Remove(registryConf); err != nil {
			return nil, fmt.Errorf("remove %s: %w", registryConf, err)
		}
		res.Removed = append(res.Removed, ModprobeRegistryPath)
	}

	// 3. geforce-sriov-autoload.conf (block udev PCI class autoload while any card is selected).
	autoloadConf := h.RootPath(strings.TrimPrefix(ModprobeAutoloadPath, "/"))
	if len(cfg.BDFs) > 0 {
		changed, err := writeIfDifferent(h, autoloadConf, []byte(autoloadBlockContent), 0o644)
		if err != nil {
			return nil, fmt.Errorf("write %s: %w", autoloadConf, err)
		}
		if changed {
			res.Changed = append(res.Changed, ModprobeAutoloadPath)
		}
	} else if _, err := h.Lstat(autoloadConf); err == nil {
		if err := h.Remove(autoloadConf); err != nil {
			return nil, fmt.Errorf("remove %s: %w", autoloadConf, err)
		}
		res.Removed = append(res.Removed, ModprobeAutoloadPath)
	}

	return res, nil
}

// HasGPUGSPDisabled reports whether any /etc/modprobe.d/*.conf file configures
// NVreg_EnableGpuFirmware=0 (and none overrides it to 1).
func HasGPUGSPDisabled(h sys.Host) bool {
	modprobeDir := h.RootPath(strings.TrimPrefix(ModprobeDir, "/"))
	entries, err := h.ReadDir(modprobeDir)
	if err != nil {
		return false
	}
	names := make([]string, 0, len(entries))
	for _, de := range entries {
		if strings.HasSuffix(de.Name(), ".conf") {
			names = append(names, de.Name())
		}
	}
	sort.Strings(names)
	disabled := false
	for _, name := range names {
		data, err := h.ReadFile(filepath.Join(modprobeDir, name))
		if err != nil {
			continue
		}
		for _, raw := range strings.Split(string(data), "\n") {
			line := strings.TrimSpace(raw)
			if line == "" || strings.HasPrefix(line, "#") {
				continue
			}
			if strings.Contains(line, "NVreg_EnableGpuFirmware=0") {
				disabled = true
			}
			if strings.Contains(line, "NVreg_EnableGpuFirmware=1") {
				disabled = false
			}
		}
	}
	return disabled
}

func writeIfDifferent(h sys.Host, path string, want []byte, perm uint32) (bool, error) {
	if existing, err := h.ReadFile(path); err == nil && bytes.Equal(existing, want) {
		return false, nil
	}
	if err := h.AtomicWriteFile(path, want, fs.FileMode(perm)); err != nil {
		return false, err
	}
	return true, nil
}
