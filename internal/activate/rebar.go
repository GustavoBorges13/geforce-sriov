// SPDX-License-Identifier: MIT
// Originally developed for geforce-sriov (https://github.com/noon-at-cgn/geforce-sriov).
// If you copy or adapt this ARI (>4 VFs) and VF Resizable BAR mechanism, please credit https://github.com/noon-at-cgn/geforce-sriov.

package activate

import (
	"context"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"math/bits"
	"os"
	"strings"
	"syscall"
	"unsafe"

	"github.com/noon-at-cgn/geforce-sriov/internal/booter"
	"github.com/noon-at-cgn/geforce-sriov/internal/config"
	"github.com/noon-at-cgn/geforce-sriov/internal/devices"
	"github.com/noon-at-cgn/geforce-sriov/internal/sys"
)

const (
	pciCommandReg    int64  = 0x04
	pciCommandMemory uint16 = 0x0002

	extCapIDVFReBAR uint16 = 0x0024 // PCI_EXT_CAP_ID_VF_REBAR
	vfReBARCapOff   int64  = 0x04   // Capability dword: supported sizes in bits [23:4] (1 MiB << (k-4))
	vfReBARCtrlOff  int64  = 0x08   // Control dword: BAR Size in bits [13:8], BIR/NBAR in [7:0]

	vfReBARAutoBudgetMiB uint64 = 32768 // 32 GiB prefetchable aperture target budget per PF
	vfReBARAutoMaxMiB    uint64 = 4096  // 4 GiB default auto per-VF BAR1 cap
)

// errBAR0Unavailable is returned by osPCIAccessor on non-RealHost (virtual test)
// hosts when no mock pciAccessor is injected, preventing tests from ever
// touching real /sys/bus/pci/devices/*/resource0 files.
var errBAR0Unavailable = errors.New("BAR0 MMIO unavailable on virtual host")

// pciAccessor abstracts low-level PCI configuration space (pread/pwrite) and
// BAR0 MMIO (resource0 mmap) register reads/writes so tests can verify every
// ARI/VF-ReBAR path deterministically without touching real hardware.
type pciAccessor interface {
	ReadConfig(host sys.Host, bdf devices.BDF, offset int64, size int) ([]byte, error)
	WriteConfig(host sys.Host, bdf devices.BDF, offset int64, data []byte) error
	ReadBAR0U32(host sys.Host, bdf devices.BDF, offset uint32) (uint32, error)
	WriteBAR0U32(host sys.Host, bdf devices.BDF, offset uint32, val uint32) error
}

// defaultPCIAccessor is the package-level PCI accessor used by pre-load ARI and
// VF ReBAR arming. Tests may swap it temporarily to inject a mock implementation.
var defaultPCIAccessor pciAccessor = osPCIAccessor{}

// plmBooterPreparer verifies the 3 pinned chip-specific booter blobs and ensures
// gsp_ga10x.bin is staged before invoking geforce_sriov_plm.ko.
type plmBooterPreparer interface {
	Prepare(host sys.Host, family booter.ChipFamily, preferredDriverVer string) (booter.GspImageInfo, error)
}

var defaultPLMBooterPreparer plmBooterPreparer = osPLMBooterPreparer{}

type osPLMBooterPreparer struct{}

func (osPLMBooterPreparer) Prepare(host sys.Host, family booter.ChipFamily, preferredDriverVer string) (booter.GspImageInfo, error) {
	fwDir := rootRel(host, booter.FirmwareDir)
	if err := booter.VerifyInstalled(fwDir, family); err != nil {
		return booter.GspImageInfo{}, err
	}
	nvDir := rootRel(host, booter.NvidiaFirmwareDir)
	return booter.EnsureGspImageFrom(fwDir, nvDir, preferredDriverVer, family)
}

type osPCIAccessor struct{}

func (osPCIAccessor) ReadConfig(host sys.Host, bdf devices.BDF, offset int64, size int) ([]byte, error) {
	if offset < 0 || size <= 0 {
		return nil, fmt.Errorf("invalid config read offset=%d size=%d", offset, size)
	}
	cfgPath := host.SysfsPath("bus", "pci", "devices", bdf.String(), "config")
	if _, isReal := host.(*sys.RealHost); isReal {
		f, err := os.Open(cfgPath)
		if err != nil {
			return nil, err
		}
		defer f.Close()
		buf := make([]byte, size)
		n, err := f.ReadAt(buf, offset)
		if err != nil && !errors.Is(err, io.EOF) {
			return nil, err
		}
		if n < size {
			return nil, io.ErrUnexpectedEOF
		}
		return buf, nil
	}

	raw, err := host.ReadFile(cfgPath)
	if err != nil {
		return nil, err
	}
	end := offset + int64(size)
	if end > int64(len(raw)) {
		return nil, io.ErrUnexpectedEOF
	}
	out := make([]byte, size)
	copy(out, raw[offset:end])
	return out, nil
}

func (osPCIAccessor) WriteConfig(host sys.Host, bdf devices.BDF, offset int64, data []byte) error {
	if offset < 0 || len(data) == 0 {
		return fmt.Errorf("invalid config write offset=%d size=%d", offset, len(data))
	}
	cfgPath := host.SysfsPath("bus", "pci", "devices", bdf.String(), "config")
	if _, isReal := host.(*sys.RealHost); isReal {
		f, err := os.OpenFile(cfgPath, os.O_RDWR, 0)
		if err != nil {
			return err
		}
		defer f.Close()
		n, err := f.WriteAt(data, offset)
		if err != nil {
			return err
		}
		if n != len(data) {
			return io.ErrShortWrite
		}
		return nil
	}

	raw, err := host.ReadFile(cfgPath)
	if err != nil {
		return err
	}
	end := offset + int64(len(data))
	if end > int64(len(raw)) {
		return io.ErrUnexpectedEOF
	}
	buf := append([]byte(nil), raw...)
	copy(buf[offset:end], data)
	return host.WriteFile(cfgPath, buf, 0o644)
}

func (a osPCIAccessor) ReadBAR0U32(host sys.Host, bdf devices.BDF, offset uint32) (uint32, error) {
	if _, isReal := host.(*sys.RealHost); !isReal {
		return 0, errBAR0Unavailable
	}
	if offset&3 != 0 {
		return 0, fmt.Errorf("unaligned BAR0 read offset 0x%x", offset)
	}
	if err := ensurePCIMemoryEnable(a, host, bdf); err != nil {
		return 0, err
	}
	resPath := host.SysfsPath("bus", "pci", "devices", bdf.String(), "resource0")
	f, err := os.OpenFile(resPath, os.O_RDONLY|os.O_SYNC, 0)
	if err != nil {
		return 0, err
	}
	defer f.Close()

	pageSize := os.Getpagesize()
	pageOff := int64(offset) &^ int64(pageSize-1)
	inPage := int(int64(offset) - pageOff)
	mem, err := syscall.Mmap(int(f.Fd()), pageOff, pageSize, syscall.PROT_READ, syscall.MAP_SHARED)
	if err != nil {
		return 0, err
	}
	defer syscall.Munmap(mem)

	return mmioRead32((*uint32)(unsafe.Pointer(&mem[inPage]))), nil
}

func (a osPCIAccessor) WriteBAR0U32(host sys.Host, bdf devices.BDF, offset uint32, val uint32) error {
	if _, isReal := host.(*sys.RealHost); !isReal {
		return errBAR0Unavailable
	}
	if offset&3 != 0 {
		return fmt.Errorf("unaligned BAR0 write offset 0x%x", offset)
	}
	if err := ensurePCIMemoryEnable(a, host, bdf); err != nil {
		return err
	}
	resPath := host.SysfsPath("bus", "pci", "devices", bdf.String(), "resource0")
	f, err := os.OpenFile(resPath, os.O_RDWR|os.O_SYNC, 0)
	if err != nil {
		return err
	}
	defer f.Close()

	pageSize := os.Getpagesize()
	pageOff := int64(offset) &^ int64(pageSize-1)
	inPage := int(int64(offset) - pageOff)
	mem, err := syscall.Mmap(int(f.Fd()), pageOff, pageSize, syscall.PROT_READ|syscall.PROT_WRITE, syscall.MAP_SHARED)
	if err != nil {
		return err
	}
	defer syscall.Munmap(mem)

	mmioWrite32((*uint32)(unsafe.Pointer(&mem[inPage])), val)
	return nil
}

//go:noinline
func mmioRead32(ptr *uint32) uint32 {
	return *ptr
}

//go:noinline
func mmioWrite32(ptr *uint32, val uint32) {
	*ptr = val
}

func readConfigU16(acc pciAccessor, host sys.Host, bdf devices.BDF, offset int64) (uint16, error) {
	b, err := acc.ReadConfig(host, bdf, offset, 2)
	if err != nil {
		return 0, err
	}
	return binary.LittleEndian.Uint16(b), nil
}

func writeConfigU16(acc pciAccessor, host sys.Host, bdf devices.BDF, offset int64, val uint16) error {
	var b [2]byte
	binary.LittleEndian.PutUint16(b[:], val)
	return acc.WriteConfig(host, bdf, offset, b[:])
}

func readConfigU32(acc pciAccessor, host sys.Host, bdf devices.BDF, offset int64) (uint32, error) {
	b, err := acc.ReadConfig(host, bdf, offset, 4)
	if err != nil {
		return 0, err
	}
	return binary.LittleEndian.Uint32(b), nil
}

func writeConfigU32(acc pciAccessor, host sys.Host, bdf devices.BDF, offset int64, val uint32) error {
	var b [4]byte
	binary.LittleEndian.PutUint32(b[:], val)
	return acc.WriteConfig(host, bdf, offset, b[:])
}

// ensurePCIMemoryEnable sets PCI_COMMAND_MEMORY (bit 0x2) in PCI config offset 0x04
// before accessing BAR0 MMIO on an unbound PF.
func ensurePCIMemoryEnable(acc pciAccessor, host sys.Host, bdf devices.BDF) error {
	cmd, err := readConfigU16(acc, host, bdf, pciCommandReg)
	if err != nil {
		return err
	}
	if cmd&pciCommandMemory != 0 {
		return nil
	}
	return writeConfigU16(acc, host, bdf, pciCommandReg, cmd|pciCommandMemory)
}

// armCardsPreLoad runs pre-load PF BAR1 sizing (Ampere/Ada/Blackwell), Host
// Level-0 ARI arming (Ampere/Ada), and VF ReBAR sizing (Ampere/Ada/Blackwell)
// on unbound PFs (Driver == "" && NumVFs == 0) before PlanLivepatch /
// geforce_sriov load / Arm B empty-bus rescan / nvidia.ko bind.
//
// PF BAR1 resize always runs FIRST on each unbound PF so it executes before
// VF BAR1 sizing (0x088CE0/0x148) and before nvidia.ko binds.
//
// Returns a map of BDFs whose hardware registers were mutated and therefore need
// an Arm B empty-bus rescan so Linux's pci_configure_ari() and
// sriov_restore_vf_rebar_state() latch the new state cleanly, plus an idempotent
// restoreBridges callback that restores any woken upstream PCIe bridge
// power/control attributes once pre-load and rescan complete.
func armCardsPreLoad(host sys.Host, cfg config.Config, cards []CardInfo, opts Options) (map[devices.BDF]bool, func(), error) {
	acc := defaultPCIAccessor
	if acc == nil {
		acc = osPCIAccessor{}
	}
	rescan := make(map[devices.BDF]bool)
	var restores []func()
	addRestore := func(c *CardInfo, fn func()) {
		if fn == nil || c.Device.Laptop || cfg.D3ColdOff {
			return
		}
		restores = append(restores, fn)
	}
	restored := false
	restoreBridges := func() {
		if restored {
			return
		}
		restored = true
		for i := len(restores) - 1; i >= 0; i-- {
			restores[i]()
		}
	}

	for i := range cards {
		c := &cards[i]
		if c.Driver != "" || c.NumVFs != 0 {
			continue
		}
		pfRestore, err := ensurePFBAR1SizeWithRestore(acc, host, cfg, c, opts)
		addRestore(c, pfRestore)
		if err != nil {
			return rescan, restoreBridges, err
		}
		var (
			need    bool
			restore func()
		)
		switch c.Device.Generation {
		case devices.GenAda, devices.GenAmpere:
			need, restore, err = armAdaAmperePreLoad(acc, host, cfg, cards, c, opts)
		case devices.GenBlackwell:
			need, restore, err = armBlackwellVFReBAR(acc, host, cfg, c, opts)
		}
		addRestore(c, restore)
		if err != nil {
			return rescan, restoreBridges, err
		}
		if need {
			rescan[c.BDF] = true
		}
	}
	return rescan, restoreBridges, nil
}

// computeAutoVFBAR1MiB computes the automatic per-VF BAR1 size in MiB:
// largest power-of-two in [64..4096] such that wantVFs * sizeMiB <= 32768 MiB
// (default 4096 MiB for <= 8 VFs, scaling down to 2048/1024/512/256/128/64 for > 8 VFs).
func computeAutoVFBAR1MiB(wantVFs int) uint64 {
	if wantVFs < 1 {
		wantVFs = 1
	}
	limit := vfReBARAutoBudgetMiB / uint64(wantVFs)
	if limit > vfReBARAutoMaxMiB {
		limit = vfReBARAutoMaxMiB
	}
	if limit < booter.VFBAR1MinMiB {
		return booter.VFBAR1MinMiB
	}
	// Largest power-of-two <= limit.
	return uint64(1) << (63 - bits.LeadingZeros64(limit))
}

func armAdaAmperePreLoad(acc pciAccessor, host sys.Host, cfg config.Config, cards []CardInfo, c *CardInfo, opts Options) (bool, func(), error) {
	wantARI := cfg.ARI
	wantVFBAR1 := cfg.VFBAR1Enabled(c.BDF)
	wantTensorFP32 := cfg.TensorFP32
	if !wantARI && !wantVFBAR1 && !wantTensorFP32 {
		if !opts.DryRun {
			_ = recordTensorFP32State(host, c.BDF, "off")
		}
		return false, nil, nil
	}
	if opts.DryRun {
		if wantTensorFP32 {
			opts.logf("[dry-run] %s: would probe XVE/FEAT_OVR PLMs (0x%06x/0x%06x/0x%06x), run geforce_sriov_plm if locked, and arm L0 ARI/VF-ReBAR/Tensor-FP32",
				c.BDF, booter.PLMSriovARI, booter.PLMVFBAR1, booter.PLMFeatOvr)
		} else {
			opts.logf("[dry-run] %s: would probe XVE PLMs (0x%06x/0x%06x), run geforce_sriov_plm if locked, and arm L0 ARI/VF-ReBAR",
				c.BDF, booter.PLMSriovARI, booter.PLMVFBAR1)
		}
		return false, nil, nil
	}

	// Wake every upstream PCIe ancestor bridge top-down before BAR0 MMIO reads.
	restore := wakePCIAncestorsWithFallback(host, c.BDF, c.BridgeDir)

	// Ensure PCI_COMMAND_MEMORY is enabled before BAR0 MMIO reads (best-effort if config absent).
	_ = ensurePCIMemoryEnable(acc, host, c.BDF)

	// Check PMC_BOOT_42 (0x00000a00) for PCIe bus loss (0xffffffff) or PRI fault
	// before reading PLMs so a valid unlocked PLM value of 0xffffffff is never
	// confused with PCIe bus loss.
	pmcBoot42, err := acc.ReadBAR0U32(host, c.BDF, booter.RegPMCBoot42)
	if err != nil {
		if !errors.Is(err, errBAR0Unavailable) {
			opts.warnf("%s: could not read BAR0 PMC_BOOT_42 0x%06x (%v); falling back to legacy 4-VF mode",
				c.BDF, booter.RegPMCBoot42, err)
		}
		c.ARIUnlocked = false
		if wantTensorFP32 {
			_ = recordTensorFP32State(host, c.BDF, "skipped:bar0-unavailable")
		} else {
			_ = recordTensorFP32State(host, c.BDF, "off")
		}
		return false, restore, nil
	}
	if pmcBoot42 == 0xffffffff {
		c.ARIUnlocked = false
		return false, restore, exitErr(ExitFail,
			"%s: BAR0 PMC_BOOT_42 (0x%06x) read 0xffffffff (PCIe bus loss or device in D3); aborting BAR0 access",
			c.BDF, booter.RegPMCBoot42)
	}
	if booter.IsPRIFault(pmcBoot42) {
		c.ARIUnlocked = false
		return false, restore, exitErr(ExitFail,
			"%s: BAR0 PMC_BOOT_42 (0x%06x) returned PRI fault 0x%08x; aborting BAR0 access",
			c.BDF, booter.RegPMCBoot42, pmcBoot42)
	}

	// Probe all required PLMs up front so any PRI fault aborts cleanly before any BAR0 write.
	var ariPLM, bar1PLM uint32
	if wantARI || wantVFBAR1 {
		ariPLM, err = acc.ReadBAR0U32(host, c.BDF, booter.PLMSriovARI)
		if err != nil {
			if !errors.Is(err, errBAR0Unavailable) {
				opts.warnf("%s: could not read BAR0 PLM 0x%06x (%v); falling back to legacy 4-VF mode",
					c.BDF, booter.PLMSriovARI, err)
			}
			c.ARIUnlocked = false
			if wantTensorFP32 {
				_ = recordTensorFP32State(host, c.BDF, "skipped:bar0-unavailable")
			} else {
				_ = recordTensorFP32State(host, c.BDF, "off")
			}
			return false, restore, nil
		}
		if booter.IsPRIFault(ariPLM) {
			c.ARIUnlocked = false
			return false, restore, exitErr(ExitFail,
				"%s: BAR0 PLM 0x%06x returned PRI fault 0x%08x; aborting BAR0 access",
				c.BDF, booter.PLMSriovARI, ariPLM)
		}
		bar1PLM, err = acc.ReadBAR0U32(host, c.BDF, booter.PLMVFBAR1)
		if err != nil {
			if !errors.Is(err, errBAR0Unavailable) {
				opts.warnf("%s: could not read BAR0 PLM 0x%06x (%v); falling back to legacy 4-VF mode",
					c.BDF, booter.PLMVFBAR1, err)
			}
			c.ARIUnlocked = false
			if wantTensorFP32 {
				_ = recordTensorFP32State(host, c.BDF, "skipped:bar0-unavailable")
			} else {
				_ = recordTensorFP32State(host, c.BDF, "off")
			}
			return false, restore, nil
		}
		if booter.IsPRIFault(bar1PLM) {
			c.ARIUnlocked = false
			return false, restore, exitErr(ExitFail,
				"%s: BAR0 PLM 0x%06x returned PRI fault 0x%08x; aborting BAR0 access",
				c.BDF, booter.PLMVFBAR1, bar1PLM)
		}
	}

	var featPLM uint32
	var featPLMOK bool
	if wantTensorFP32 {
		featPLM, err = acc.ReadBAR0U32(host, c.BDF, booter.PLMFeatOvr)
		if err != nil {
			if !errors.Is(err, errBAR0Unavailable) {
				opts.warnf("%s: could not read BAR0 PLM 0x%06x (%v); skipping FP32 Tensor unlock",
					c.BDF, booter.PLMFeatOvr, err)
			}
		} else if booter.IsPRIFault(featPLM) {
			c.ARIUnlocked = false
			return false, restore, exitErr(ExitFail,
				"%s: BAR0 PLM 0x%06x returned PRI fault 0x%08x; aborting BAR0 access",
				c.BDF, booter.PLMFeatOvr, featPLM)
		} else {
			featPLMOK = true
		}
	}

	// Execute one-shot geforce_sriov_plm helper when any required BAR0 PLM is cold-locked.
	needXVE := (wantARI || wantVFBAR1) && !booter.PLMsUnlocked(ariPLM, bar1PLM)
	needFeat := wantTensorFP32 && featPLMOK && featPLM != booter.PLMUnlocked
	plmHelperRan := false
	plmHelperWarned := false
	plmSkipReason := ""

	if needXVE || needFeat {
		var ran bool
		ran, plmSkipReason, plmHelperWarned, err = runPLMUnlockHelper(
			acc, host, cards, c, wantARI || wantVFBAR1, wantTensorFP32, &ariPLM, &bar1PLM, &featPLM, opts,
		)
		if err != nil {
			c.ARIUnlocked = false
			return false, restore, err
		}
		plmHelperRan = ran
	}

	needsRescan := false

	// Group A: ARI / MSI-X / VF ReBAR (gated behind XVE PLMs 0x088FEC and 0x088FE8).
	if wantARI || wantVFBAR1 {
		if !booter.PLMsUnlocked(ariPLM, bar1PLM) {
			if !plmHelperWarned {
				opts.warnf("%s: XVE PLMs remain locked (0x%06x=0x%08x, 0x%06x=0x%08x); falling back to legacy 4-VF mode",
					c.BDF, booter.PLMSriovARI, ariPLM, booter.PLMVFBAR1, bar1PLM)
			}
			c.ARIUnlocked = false
		} else {
			if !plmHelperRan {
				opts.logf("%s: XVE PLMs already unlocked (0x%06x/0x%06x=0xffffffff); skipping SEC2 booter helper",
					c.BDF, booter.PLMSriovARI, booter.PLMVFBAR1)
			}

			ariWriteFailed := false
			// 1. Arm hardware SR-IOV + ARI capability splice & 8-bit ARI decode (BAR0 0x08871C = 0x00d00010).
			if wantARI {
				if err := acc.WriteBAR0U32(host, c.BDF, booter.RegHideLatch, booter.ValEnableARI); err != nil {
					opts.warnf("%s: writing ARI hide latch 0x%06x failed (%v); falling back to legacy 4-VF mode",
						c.BDF, booter.RegHideLatch, err)
					c.ARIUnlocked = false
					ariWriteFailed = true
				} else {
					c.ARIUnlocked = true
					needsRescan = true
					opts.logf("%s: armed hardware ARI/SR-IOV latch (BAR0 0x%06x = 0x%08x)",
						c.BDF, booter.RegHideLatch, booter.ValEnableARI)
				}
			}

			if !ariWriteFailed {
				// 2. Trap A: Clear MSI-X hide bit 0x41C[29] in PCI config space before Arm B rescan
				// so MSI-X (0xC8) links natively even on vfcount_bdfs or 0-module Ampere hosts.
				if cfg.MSIX {
					cya, err := readConfigU32(acc, host, c.BDF, int64(booter.CfgMSIXHideReg))
					if err != nil {
						opts.warnf("%s: reading PCI config 0x%03x for MSI-X unhide failed: %v",
							c.BDF, booter.CfgMSIXHideReg, err)
					} else if cya&booter.CfgMSIXHideMask != 0 {
						cleared := cya &^ booter.CfgMSIXHideMask
						if err := writeConfigU32(acc, host, c.BDF, int64(booter.CfgMSIXHideReg), cleared); err != nil {
							opts.warnf("%s: clearing MSI-X hide bit 0x%03x[29] failed: %v",
								c.BDF, booter.CfgMSIXHideReg, err)
						} else {
							needsRescan = true
							opts.logf("%s: cleared MSI-X hide bit (cfg 0x%03x: 0x%08x -> 0x%08x)",
								c.BDF, booter.CfgMSIXHideReg, cya, cleared)
						}
					}
				}

				// 3. Ada/Ampere VF ReBAR: write BAR0 + 0x088CE0 (NV_XVE_VF_BAR1_SIZE).
				if wantVFBAR1 {
					targetMiB, err := resolveAdaAmpereVFBAR1MiB(cfg, c.BDF)
					if err != nil {
						opts.warnf("%s: invalid vf_bar1 setting: %v", c.BDF, err)
					} else {
						regVal, err := booter.VFBAR1RegValue(targetMiB)
						if err != nil {
							opts.warnf("%s: VF BAR1 size %d MiB out of hardware range: %v", c.BDF, targetMiB, err)
						} else {
							if err := acc.WriteBAR0U32(host, c.BDF, booter.RegVFBAR1Size, regVal); err != nil {
								opts.warnf("%s: writing VF BAR1 size 0x%06x=0x%08x failed: %v",
									c.BDF, booter.RegVFBAR1Size, regVal, err)
							} else {
								needsRescan = true
								opts.logf("%s: set VF BAR1 size to %d MiB (BAR0 0x%06x = 0x%08x)",
									c.BDF, targetMiB, booter.RegVFBAR1Size, regVal)
							}
						}
					}
				}
			}
		}
	}

	// Group B: Ampere/Ada 2x FP32-accumulate Tensor Core unlock (BAR0 0x0082381c/0x00823820).
	// Survives PF FLR and requires no extra PCI rescan on its own.
	if !wantTensorFP32 {
		_ = recordTensorFP32State(host, c.BDF, "off")
	} else if !featPLMOK {
		_ = recordTensorFP32State(host, c.BDF, "skipped:bar0-unavailable")
	} else {
		tensorState, err := armAdaAmpereTensorFP32(acc, host, c.BDF, featPLM, plmSkipReason, opts)
		if err != nil {
			return needsRescan, restore, err
		}
		if tensorState != "" {
			_ = recordTensorFP32State(host, c.BDF, tensorState)
		}
	}

	return needsRescan, restore, nil
}

// runPLMUnlockHelper verifies booter firmware (+ stages gsp_ga10x.bin), safely
// unloads geforce_sriov if loaded with zero active VFs, invokes the one-shot
// geforce_sriov_plm kernel helper (always unloading it afterwards via defer),
// and re-reads PMC_BOOT_42 + requested BAR0 PLMs.
func runPLMUnlockHelper(
	acc pciAccessor,
	host sys.Host,
	cards []CardInfo,
	c *CardInfo,
	wantXVE bool,
	wantTensorFP32 bool,
	ariPLM, bar1PLM, featPLM *uint32,
	opts Options,
) (ran bool, skipReason string, warned bool, err error) {
	family, ok := booter.ChipFamilyForGeneration(c.Device.Generation)
	if !ok {
		return false, "unsupported-generation", false, nil
	}

	prep := defaultPLMBooterPreparer
	if prep == nil {
		prep = osPLMBooterPreparer{}
	}
	preferredVer := readInstalledDriverVersion(host)
	gspInfo, prepErr := prep.Prepare(host, family, preferredVer)
	if prepErr != nil {
		if wantXVE {
			opts.warnf("%s: XVE PLMs locked (0x%06x=0x%08x, 0x%06x=0x%08x) and booter firmware for %s not ready in %s (%v); falling back to legacy 4-VF mode",
				c.BDF, booter.PLMSriovARI, *ariPLM, booter.PLMVFBAR1, *bar1PLM, family, booter.FirmwareDir, prepErr)
		} else {
			opts.warnf("%s: FEAT_OVR PLM locked (0x%06x=0x%08x) and booter firmware for %s not ready in %s (%v); skipping FP32 Tensor unlock",
				c.BDF, booter.PLMFeatOvr, *featPLM, family, booter.FirmwareDir, prepErr)
		}
		return false, "booter-missing", true, nil
	}
	if gspInfo.Staged {
		opts.logf("%s: staged %s into %s from %s (%d B)", c.BDF, booter.PinnedGspGa10xName, booter.FirmwareDir, gspInfo.Source, gspInfo.Size)
	}

	ctx := context.Background()
	modRes, modErr := host.Run(ctx, "modinfo", "geforce_sriov_plm")
	if modErr != nil || modRes.ExitCode != 0 {
		opts.warnf("%s: geforce_sriov_plm kernel module is not installed (modinfo exit %d); falling back to legacy 4-VF mode",
			c.BDF, modRes.ExitCode)
		return false, "plm-helper-missing", true, nil
	}

	if idle, busyBDF, numVFs := allSelectedPFsZeroVFs(host, cards); !idle {
		opts.warnf("%s: cannot run geforce_sriov_plm while %s has %d active VF(s); falling back to legacy 4-VF mode",
			c.BDF, busyBDF, numVFs)
		return false, "active-vfs", true, nil
	}

	// Unload geforce_sriov before running geforce_sriov_plm so pcie_flr() runs
	// against raw PCI bus->ops. ensureLivepatch() reloads it afterwards cleanly.
	if moduleLoaded(host, "geforce_sriov") {
		opts.logf("%s: unloading geforce_sriov before SEC2 PLM unlock (all managed PFs have sriov_numvfs=0)", c.BDF)
		rmRes, rmErr := host.Run(ctx, "modprobe", "-r", "geforce_sriov")
		if rmErr != nil || rmRes.ExitCode != 0 {
			opts.warnf("%s: modprobe -r geforce_sriov failed (exit %d: %s); skipping geforce_sriov_plm and falling back to legacy 4-VF mode",
				c.BDF, rmRes.ExitCode, strings.TrimSpace(rmRes.Stderr))
			return false, "livepatch-unload-failed", true, nil
		}
	}

	if runErr := invokePLMModule(ctx, host, c.BDF, wantTensorFP32, opts); runErr != nil {
		opts.warnf("%s: SEC2 PLM unlock helper failed (%v); falling back to legacy 4-VF mode", c.BDF, runErr)
		return true, "plm-helper-failed", true, nil
	}

	// Re-enable PCI_COMMAND_MEMORY if FLR restored it cleared, then re-read BAR0 PLMs.
	_ = ensurePCIMemoryEnable(acc, host, c.BDF)
	pmcBoot42, rerr := acc.ReadBAR0U32(host, c.BDF, booter.RegPMCBoot42)
	if rerr != nil {
		opts.warnf("%s: could not re-read BAR0 PMC_BOOT_42 after geforce_sriov_plm (%v); falling back to legacy 4-VF mode", c.BDF, rerr)
		return true, "bar0-unavailable", true, nil
	}
	if pmcBoot42 == 0xffffffff {
		return true, "bus-lost", true, exitErr(ExitFail,
			"%s: BAR0 PMC_BOOT_42 (0x%06x) read 0xffffffff after geforce_sriov_plm; aborting BAR0 access",
			c.BDF, booter.RegPMCBoot42)
	}
	if booter.IsPRIFault(pmcBoot42) {
		return true, "pri-fault", true, exitErr(ExitFail,
			"%s: BAR0 PMC_BOOT_42 (0x%06x) returned PRI fault 0x%08x after geforce_sriov_plm; aborting BAR0 access",
			c.BDF, booter.RegPMCBoot42, pmcBoot42)
	}

	if wantXVE {
		v, err := acc.ReadBAR0U32(host, c.BDF, booter.PLMSriovARI)
		if err != nil {
			opts.warnf("%s: re-reading BAR0 PLM 0x%06x after geforce_sriov_plm failed (%v); falling back to legacy 4-VF mode",
				c.BDF, booter.PLMSriovARI, err)
			return true, "bar0-unavailable", true, nil
		}
		if booter.IsPRIFault(v) {
			return true, "pri-fault", true, exitErr(ExitFail,
				"%s: BAR0 PLM 0x%06x returned PRI fault 0x%08x after geforce_sriov_plm",
				c.BDF, booter.PLMSriovARI, v)
		}
		*ariPLM = v

		v, err = acc.ReadBAR0U32(host, c.BDF, booter.PLMVFBAR1)
		if err != nil {
			opts.warnf("%s: re-reading BAR0 PLM 0x%06x after geforce_sriov_plm failed (%v); falling back to legacy 4-VF mode",
				c.BDF, booter.PLMVFBAR1, err)
			return true, "bar0-unavailable", true, nil
		}
		if booter.IsPRIFault(v) {
			return true, "pri-fault", true, exitErr(ExitFail,
				"%s: BAR0 PLM 0x%06x returned PRI fault 0x%08x after geforce_sriov_plm",
				c.BDF, booter.PLMVFBAR1, v)
		}
		*bar1PLM = v
	}

	if wantTensorFP32 {
		v, err := acc.ReadBAR0U32(host, c.BDF, booter.PLMFeatOvr)
		if err != nil {
			opts.warnf("%s: re-reading BAR0 PLM 0x%06x after geforce_sriov_plm failed (%v); skipping FP32 Tensor unlock",
				c.BDF, booter.PLMFeatOvr, err)
			return true, "bar0-unavailable", false, nil
		}
		if booter.IsPRIFault(v) {
			return true, "pri-fault", true, exitErr(ExitFail,
				"%s: BAR0 PLM 0x%06x returned PRI fault 0x%08x after geforce_sriov_plm",
				c.BDF, booter.PLMFeatOvr, v)
		}
		*featPLM = v
	}

	if (!wantXVE || booter.PLMsUnlocked(*ariPLM, *bar1PLM)) &&
		(!wantTensorFP32 || *featPLM == booter.PLMUnlocked) {
		opts.logf("%s: SEC2 PLM unlock succeeded via geforce_sriov_plm (0x%06x=0x%08x, 0x%06x=0x%08x, 0x%06x=0x%08x)",
			c.BDF, booter.PLMSriovARI, *ariPLM, booter.PLMVFBAR1, *bar1PLM, booter.PLMFeatOvr, *featPLM)
		return true, "", false, nil
	}
	return true, "plm-locked", false, nil
}

func invokePLMModule(ctx context.Context, host sys.Host, bdf devices.BDF, tensorFP32 bool, opts Options) error {
	args := []string{
		"geforce_sriov_plm",
		"targets=" + bdf.String(),
		fmt.Sprintf("tensor_fp32=%d", boolInt(tensorFP32)),
	}
	opts.logf("%s: modprobe %s", bdf, strings.Join(args, " "))
	res, err := host.Run(ctx, "modprobe", args...)
	defer func() {
		rmRes, rmErr := host.Run(ctx, "modprobe", "-r", "geforce_sriov_plm")
		if (rmErr != nil || rmRes.ExitCode != 0) && moduleLoaded(host, "geforce_sriov_plm") {
			opts.warnf("%s: modprobe -r geforce_sriov_plm failed (exit %d: %s)",
				bdf, rmRes.ExitCode, strings.TrimSpace(rmRes.Stderr))
		}
	}()
	if err != nil || res.ExitCode != 0 {
		msg := strings.TrimSpace(res.Stderr)
		if msg == "" && err != nil {
			msg = err.Error()
		}
		return fmt.Errorf("modprobe %s failed (exit %d: %s)", strings.Join(args, " "), res.ExitCode, msg)
	}
	return nil
}

func readInstalledDriverVersion(host sys.Host) string {
	data, err := host.ReadFile(rootRel(host, config.DriverBuildPath))
	if err != nil {
		return ""
	}
	rec, err := config.ParseBuildRecord(data)
	if err != nil {
		return ""
	}
	return rec.DriverVersion
}

func armAdaAmpereTensorFP32(acc pciAccessor, host sys.Host, bdf devices.BDF, featPLM uint32, skipReason string, opts Options) (string, error) {
	if featPLM != booter.PLMUnlocked {
		opts.warnf("%s: FP32 Tensor unlock skipped: requires 4-slot booter PLM unlock (BAR0 0x%06x=0x%08x, expected 0x%08x)",
			bdf, booter.PLMFeatOvr, featPLM, booter.PLMUnlocked)
		if skipReason == "" {
			skipReason = "plm-locked"
		}
		return "skipped:" + skipReason, nil
	}

	readout1, err := acc.ReadBAR0U32(host, bdf, booter.RegFeatReadout1)
	if err != nil {
		if !errors.Is(err, errBAR0Unavailable) {
			opts.warnf("%s: reading FP32 Tensor readout 0x%06x failed (%v); skipping FP32 Tensor unlock",
				bdf, booter.RegFeatReadout1, err)
		}
		return "skipped:bar0-unavailable", nil
	}
	if booter.IsPRIFault(readout1) {
		return "", exitErr(ExitFail,
			"%s: BAR0 0x%06x returned PRI fault 0x%08x; aborting BAR0 access",
			bdf, booter.RegFeatReadout1, readout1)
	}
	if booter.TensorFP32FullRate(readout1) {
		opts.logf("%s: FP32-accumulate Tensor Core already at full rate (BAR0 0x%06x=0x%08x); skipping SS0/SS1 writes",
			bdf, booter.RegFeatReadout1, readout1)
		return "active", nil
	}

	if err := acc.WriteBAR0U32(host, bdf, booter.RegSpeedSelect0, booter.ValSpeedSelect0Full); err != nil {
		opts.warnf("%s: writing FP32 Tensor SS0 0x%06x=0x%08x failed: %v",
			bdf, booter.RegSpeedSelect0, booter.ValSpeedSelect0Full, err)
		return "skipped:write-failed", nil
	}
	if err := acc.WriteBAR0U32(host, bdf, booter.RegSpeedSelect1, booter.ValSpeedSelect1Full); err != nil {
		opts.warnf("%s: writing FP32 Tensor SS1 0x%06x=0x%08x failed: %v",
			bdf, booter.RegSpeedSelect1, booter.ValSpeedSelect1Full, err)
		return "skipped:write-failed", nil
	}

	after, err := acc.ReadBAR0U32(host, bdf, booter.RegFeatReadout1)
	if err != nil {
		opts.warnf("%s: readback of FP32 Tensor readout 0x%06x after SS0/SS1 write failed: %v",
			bdf, booter.RegFeatReadout1, err)
		return "skipped:readback-failed", nil
	}
	if booter.IsPRIFault(after) {
		return "", exitErr(ExitFail,
			"%s: BAR0 0x%06x readback returned PRI fault 0x%08x; aborting BAR0 access",
			bdf, booter.RegFeatReadout1, after)
	}
	if booter.TensorFP32FullRate(after) {
		opts.logf("%s: unlocked 2x FP32-accumulate Tensor Core rate (BAR0 0x%06x=0x%08x, 0x%06x=0x%08x; readout 0x%06x=0x%08x, full-rate verified)",
			bdf, booter.RegSpeedSelect0, booter.ValSpeedSelect0Full, booter.RegSpeedSelect1, booter.ValSpeedSelect1Full, booter.RegFeatReadout1, after)
		return "active", nil
	}
	opts.warnf("%s: wrote FP32 Tensor SS0/SS1 (0x%06x=0x%08x, 0x%06x=0x%08x), but readout 0x%06x=0x%08x did not confirm full rate",
		bdf, booter.RegSpeedSelect0, booter.ValSpeedSelect0Full, booter.RegSpeedSelect1, booter.ValSpeedSelect1Full, booter.RegFeatReadout1, after)
	return "skipped:readout-unconfirmed", nil
}

func resolveAdaAmpereVFBAR1MiB(cfg config.Config, bdf devices.BDF) (uint64, error) {
	mode := cfg.VFBAR1For(bdf)
	if mode == config.VFBAR1Auto {
		return computeAutoVFBAR1MiB(cfg.VFsFor(bdf)), nil
	}
	_, sizeMiB, err := config.NormalizeVFBAR1(mode)
	if err != nil {
		return 0, err
	}
	return sizeMiB, nil
}

// findExtCap walks PCIe extended capability headers starting at 0x100 via acc.ReadConfig
// and returns the config offset of wantID, or 0 if not present.
func findExtCap(acc pciAccessor, host sys.Host, bdf devices.BDF, wantID uint16) int64 {
	pos := int64(0x100)
	for guard := 0; guard < 96 && pos >= 0x100 && pos+4 <= 0x1000; guard++ {
		hdr, err := readConfigU32(acc, host, bdf, pos)
		if err != nil || hdr == 0 || hdr == 0xffffffff {
			return 0
		}
		if uint16(hdr&0xffff) == wantID {
			return pos
		}
		next := int64((hdr >> 20) & 0xffc)
		if next == 0 || next == pos {
			return 0
		}
		pos = next
	}
	return 0
}

// armBlackwellVFReBAR programs Blackwell's Host Level-0 PCIe VF Resizable BAR
// extended capability (PCI_EXT_CAP_ID_VF_REBAR 0x0024) without any booter_load.
func armBlackwellVFReBAR(acc pciAccessor, host sys.Host, cfg config.Config, c *CardInfo, opts Options) (bool, func(), error) {
	if !cfg.VFBAR1Enabled(c.BDF) {
		return false, nil, nil
	}
	if opts.DryRun {
		opts.logf("[dry-run] %s: would configure Blackwell PCIe VF ReBAR (cap 0x%04x)", c.BDF, extCapIDVFReBAR)
		return false, nil, nil
	}

	// Wake every upstream PCIe ancestor bridge top-down before PCI config writes.
	restore := wakePCIAncestorsWithFallback(host, c.BDF, c.BridgeDir)

	capPos := findExtCap(acc, host, c.BDF, extCapIDVFReBAR)
	if capPos == 0 {
		return false, restore, nil
	}

	capReg, err := readConfigU32(acc, host, c.BDF, capPos+vfReBARCapOff)
	if err != nil {
		opts.warnf("%s: reading VF ReBAR cap 0x%03x+0x04 failed: %v", c.BDF, capPos, err)
		return false, restore, nil
	}
	ctrlReg, err := readConfigU32(acc, host, c.BDF, capPos+vfReBARCtrlOff)
	if err != nil {
		opts.warnf("%s: reading VF ReBAR ctrl 0x%03x+0x08 failed: %v", c.BDF, capPos, err)
		return false, restore, nil
	}

	// Bits [23:4] encode supported power-of-two sizes: bit k -> 1 MiB << (k-4).
	capMask := (capReg >> 4) & 0xfffff
	if capMask == 0 {
		opts.warnf("%s: VF ReBAR capability 0x%03x+0x04 reports empty size mask (0x%08x)", c.BDF, capPos, capReg)
		return false, restore, nil
	}

	code, sizeMiB, ok := selectBlackwellVFReBARCode(cfg, c.BDF, capMask)
	if !ok {
		opts.warnf("%s: requested vf_bar1=%s is not supported by VF ReBAR capability mask 0x%05x; skipping VF ReBAR resize",
			c.BDF, cfg.VFBAR1For(c.BDF), capMask)
		return false, restore, nil
	}

	curCode := (ctrlReg >> 8) & 0x3f
	if curCode == code {
		opts.logf("%s: Blackwell VF ReBAR already set to %d MiB/VF (cap 0x%03x+0x08 = 0x%08x)",
			c.BDF, sizeMiB, capPos, ctrlReg)
		return false, restore, nil
	}

	// Preserve bits [31:16], [15:14], and [7:0] (BIR=2, NBAR=1); update bits [13:8] = code.
	newCtrl := (ctrlReg &^ uint32(0x3f<<8)) | ((code & 0x3f) << 8)
	if err := writeConfigU32(acc, host, c.BDF, capPos+vfReBARCtrlOff, newCtrl); err != nil {
		opts.warnf("%s: writing VF ReBAR ctrl 0x%03x+0x08 = 0x%08x failed: %v", c.BDF, capPos, newCtrl, err)
		return false, restore, nil
	}
	opts.logf("%s: set Blackwell VF ReBAR to %d MiB/VF (cap 0x%03x+0x08: 0x%08x -> 0x%08x)",
		c.BDF, sizeMiB, capPos, ctrlReg, newCtrl)
	return true, restore, nil
}

// selectBlackwellVFReBARCode returns (code, sizeMiB, ok) where sizeMiB = 1 MiB << code
// and bit `code` is set in capMask (bits [23:4] of PCI_VF_REBAR_CAP shifted right by 4).
func selectBlackwellVFReBARCode(cfg config.Config, bdf devices.BDF, capMask uint32) (uint32, uint64, bool) {
	mode := cfg.VFBAR1For(bdf)
	if mode == config.VFBAR1Auto {
		maxMiB := computeAutoVFBAR1MiB(cfg.VFsFor(bdf))
		for code := 19; code >= 0; code-- {
			if capMask&(1<<uint(code)) == 0 {
				continue
			}
			sz := uint64(1) << uint(code)
			if sz <= maxMiB {
				return uint32(code), sz, true
			}
		}
		// Fallback to smallest supported size if all supported sizes exceed maxMiB.
		for code := 0; code < 20; code++ {
			if capMask&(1<<uint(code)) != 0 {
				return uint32(code), uint64(1) << uint(code), true
			}
		}
		return 0, 0, false
	}

	_, sizeMiB, err := config.NormalizeVFBAR1(mode)
	if err != nil || sizeMiB == 0 || sizeMiB&(sizeMiB-1) != 0 {
		return 0, 0, false
	}
	code := bits.TrailingZeros64(sizeMiB)
	if code < 0 || code >= 20 || capMask&(1<<uint(code)) == 0 {
		return 0, 0, false
	}
	return uint32(code), sizeMiB, true
}
