package driver

import (
	"context"
	"fmt"
	"path/filepath"
	"strings"
	"testing"

	"github.com/noon-at-cgn/geforce-sriov/internal/config"
	"github.com/noon-at-cgn/geforce-sriov/internal/devices"
	"github.com/noon-at-cgn/geforce-sriov/internal/sys"
)

func addFakePeermemSource(fh *sys.FakeHost, dir string) {
	fh.AddFile(filepath.Join(dir, "nvidia-peermem.c"), "/* nvidia-peermem stub */\n")
	fh.AddFile(filepath.Join(dir, "nvidia-peermem.Kbuild"), "obj-m += nvidia-peermem.o\n")
	fh.AddFile(filepath.Join(dir, "nv-p2p.h"), "/* nv-p2p stub */\n")
	fh.AddFile(filepath.Join(dir, "peer_mem.h"), "/* peer_mem stub */\n")
}

func TestPeermem_SkippedWhenDCUnlocksOff(t *testing.T) {
	const (
		kernel    = "7.0.14-16-pve"
		driverVer = "620.70.04"
	)

	fh := setupFakeDriverHost(t, kernel, driverVer, ".ko")
	fh.AddFile("/lib/modules/"+kernel+"/build/include/rdma/peer_mem.h", "/* rdma peer_mem */\n")
	addFakePeermemSource(fh, "/usr/src/nvidia-"+driverVer+"/nvidia-peermem")

	// 1. Direct BuildAndInstallPeermem call with DCUnlocks=false skips cleanly.
	direct := BuildAndInstallPeermem(context.Background(), fh, PeermemOptions{
		DCUnlocks:     false,
		TargetKernel:  kernel,
		DriverVersion: driverVer,
		ScratchDir:    "/usr/src/nvidia-" + driverVer,
	})
	if direct.Built || !direct.Skipped || direct.SkipReason != "dc_unlocks_off" {
		t.Fatalf("expected clean skip when DCUnlocks=false, got %+v", direct)
	}

	// 2. End-to-end Prepare with DCUnlocks=false must never build or install nvidia-peermem.ko.
	adaBDF, _ := devices.ParsePF("0000:03:00.0")
	cfg := config.Default()
	cfg.BDFs = []devices.BDF{adaBDF}
	cfg.DCUnlocks = false
	cfg.P2P = config.P2POff

	var makeCalls [][]string
	origExec := fh.ExecEnvHandler
	fh.ExecEnvHandler = func(env []string, dir, name string, args []string) (sys.ExecResult, error) {
		if name == "make" {
			makeCalls = append(makeCalls, append([]string(nil), args...))
		}
		return origExec(env, dir, name, args)
	}

	res, err := Prepare(context.Background(), fh, PrepareOptions{
		Config:  cfg,
		Cards:   []CardInfo{{BDF: adaBDF, Device: devices.Entry(0x2704), FBTotalMiB: 12282}},
		Patcher: &fakePatcher{},
	})
	if err != nil {
		t.Fatalf("Prepare(DCUnlocks=false) failed: %v", err)
	}
	if res.Peermem != nil {
		t.Fatalf("expected res.Peermem == nil when DCUnlocks=false, got %+v", res.Peermem)
	}
	if _, err := fh.Stat("/lib/modules/" + kernel + "/updates/dkms/nvidia-peermem.ko"); err == nil {
		t.Fatalf("nvidia-peermem.ko must not be installed when DCUnlocks=false")
	}
	for _, call := range makeCalls {
		if strings.Contains(strings.Join(call, " "), "nvidia-peermem") {
			t.Fatalf("unexpected nvidia-peermem make invocation when DCUnlocks=false: %v", call)
		}
	}
}

func TestPeermem_GracefulSkipWhenSourceAbsent(t *testing.T) {
	const (
		kernel    = "7.0.14-16-pve"
		driverVer = "620.70.04"
	)

	fh := setupFakeDriverHost(t, kernel, driverVer, ".ko")
	// IB/RDMA header is present, but no nvidia-peermem source exists in host or companion tree.
	fh.AddFile("/lib/modules/"+kernel+"/build/include/rdma/ib_peer_mem.h", "/* rdma ib_peer_mem */\n")

	adaBDF, _ := devices.ParsePF("0000:03:00.0")
	cfg := config.Default()
	cfg.BDFs = []devices.BDF{adaBDF}
	cfg.DCUnlocks = true

	res, err := Prepare(context.Background(), fh, PrepareOptions{
		Config:  cfg,
		Cards:   []CardInfo{{BDF: adaBDF, Device: devices.Entry(0x2704), FBTotalMiB: 12282}},
		Patcher: &fakePatcher{},
	})
	if err != nil {
		t.Fatalf("Prepare must not fail when nvidia-peermem source is absent: %v", err)
	}
	if res.Peermem == nil || res.Peermem.Built || !res.Peermem.Skipped || res.Peermem.SkipReason != "source_absent" {
		t.Fatalf("expected source_absent skip, got %+v", res.Peermem)
	}
	if res.Peermem.HeaderPath != "/lib/modules/"+kernel+"/build/include/rdma/ib_peer_mem.h" {
		t.Fatalf("expected detected header path recorded, got %q", res.Peermem.HeaderPath)
	}
	if len(res.Notes) == 0 || !strings.Contains(res.Notes[0], "nvidia-peermem.ko skipped") {
		t.Fatalf("expected concise non-fatal info note, got notes=%v", res.Notes)
	}
	if _, err := fh.Stat("/lib/modules/" + kernel + "/updates/dkms/nvidia-peermem.ko"); err == nil {
		t.Fatalf("nvidia-peermem.ko must not exist when source is absent")
	}
}

func TestPeermem_GracefulSkipWhenRDMAHeadersAbsent(t *testing.T) {
	const (
		kernel    = "7.0.14-16-pve"
		driverVer = "620.70.04"
	)

	fh := setupFakeDriverHost(t, kernel, driverVer, ".ko")
	// Source is present in the extracted driver build tree, but no RDMA/IB headers exist.
	addFakePeermemSource(fh, "/usr/src/nvidia-"+driverVer+"/nvidia-peermem")

	adaBDF, _ := devices.ParsePF("0000:03:00.0")
	cfg := config.Default()
	cfg.BDFs = []devices.BDF{adaBDF}
	cfg.DCUnlocks = true

	res, err := Prepare(context.Background(), fh, PrepareOptions{
		Config:  cfg,
		Cards:   []CardInfo{{BDF: adaBDF, Device: devices.Entry(0x2704), FBTotalMiB: 12282}},
		Patcher: &fakePatcher{},
	})
	if err != nil {
		t.Fatalf("Prepare must not fail when RDMA headers are absent: %v", err)
	}
	if res.Peermem == nil || res.Peermem.Built || !res.Peermem.Skipped || res.Peermem.SkipReason != "rdma_headers_absent" {
		t.Fatalf("expected rdma_headers_absent skip, got %+v", res.Peermem)
	}
	if len(res.Notes) == 0 || !strings.Contains(res.Notes[0], "nvidia-peermem.ko skipped") {
		t.Fatalf("expected concise non-fatal info note, got notes=%v", res.Notes)
	}
	if _, err := fh.Stat("/lib/modules/" + kernel + "/updates/dkms/nvidia-peermem.ko"); err == nil {
		t.Fatalf("nvidia-peermem.ko must not exist when IB/RDMA headers are absent")
	}
}

func TestPeermem_BuildAndInstallFromCompanionTreeWithZstd(t *testing.T) {
	const (
		kernel    = "6.14.0-1-pve"
		driverVer = "620.70.04"
	)

	fh := setupFakeDriverHost(t, kernel, driverVer, ".ko.zst")
	fh.AddFile("/lib/modules/"+kernel+"/build/include/rdma/peer_mem.h", "/* rdma peer_mem */\n")
	// Pre-populate stale uncompressed nvidia-peermem.ko to verify stale extension cleanup.
	fh.AddFile("/lib/modules/"+kernel+"/updates/dkms/nvidia-peermem.ko", "STALE-UNCOMPRESSED")

	// Companion Linux driver tree carries kernel/nvidia-peermem/ (host vgpu-kvm does not).
	guestDir := "/var/lib/geforce-sriov/nvidia/extracted-620.73.04"
	addFakePeermemSource(fh, filepath.Join(guestDir, "kernel", "nvidia-peermem"))

	var (
		peermemMakeArgs []string
		symversSeen     string
		depmodRanAfter  bool
		peermemBuilt    bool
	)
	origExec := fh.ExecEnvHandler
	fh.ExecEnvHandler = func(env []string, dir, name string, args []string) (sys.ExecResult, error) {
		switch name {
		case "make":
			joined := strings.Join(args, " ")
			if strings.Contains(joined, "NV_KERNEL_MODULES=nvidia-peermem") {
				peermemMakeArgs = append([]string(nil), args...)
				for _, a := range args {
					if strings.HasPrefix(a, "KBUILD_EXTRA_SYMBOLS=") {
						symversSeen = strings.TrimPrefix(a, "KBUILD_EXTRA_SYMBOLS=")
						// Verify copied nvidia.ko Module.symvers is readable at build time.
						symData, err := fh.ReadFile(symversSeen)
						if err != nil || !strings.Contains(string(symData), "nvidia_p2p_get_pages") {
							t.Errorf("expected KBUILD_EXTRA_SYMBOLS to contain nvidia_p2p symbols; path=%q err=%v data=%q", symversSeen, err, string(symData))
						}
					}
				}
				fh.AddFile(filepath.Join(dir, "nvidia-peermem.ko"), "BUILT-NVIDIA-PEERMEM-KO")
				peermemBuilt = true
				return sys.ExecResult{}, nil
			}
			// Core nvidia.ko build also emits Module.symvers with nvidia_p2p_* exports.
			res, err := origExec(env, dir, name, args)
			fh.AddFile(filepath.Join(dir, "Module.symvers"), "0x12345678\tnvidia_p2p_get_pages\tnvidia\tEXPORT_SYMBOL\n")
			return res, err
		case "depmod":
			if peermemBuilt {
				depmodRanAfter = true
			}
			return origExec(env, dir, name, args)
		default:
			return origExec(env, dir, name, args)
		}
	}

	adaBDF, _ := devices.ParsePF("0000:03:00.0")
	cfg := config.Default()
	cfg.BDFs = []devices.BDF{adaBDF}
	cfg.DCUnlocks = true

	res, err := Prepare(context.Background(), fh, PrepareOptions{
		Config:            cfg,
		Cards:             []CardInfo{{BDF: adaBDF, Device: devices.Entry(0x2704), FBTotalMiB: 12282}},
		LinuxGuestRunPath: guestDir,
		LinuxGuestVersion: "620.73.04",
		Patcher:           &fakePatcher{},
	})
	if err != nil {
		t.Fatalf("Prepare with peermem failed: %v", err)
	}
	if res.Peermem == nil || !res.Peermem.Built || res.Peermem.Skipped {
		t.Fatalf("expected nvidia-peermem.ko built, got %+v", res.Peermem)
	}
	wantInstalled := "/lib/modules/" + kernel + "/updates/dkms/nvidia-peermem.ko.zst"
	if res.Peermem.InstalledPath != wantInstalled {
		t.Fatalf("InstalledPath = %q, want %q", res.Peermem.InstalledPath, wantInstalled)
	}
	if _, err := fh.Stat(wantInstalled); err != nil {
		t.Fatalf("expected installed %s: %v", wantInstalled, err)
	}
	if _, err := fh.Stat("/lib/modules/" + kernel + "/updates/dkms/nvidia-peermem.ko"); err == nil {
		t.Fatalf("expected stale uncompressed nvidia-peermem.ko to be removed")
	}
	if !depmodRanAfter {
		t.Fatalf("expected depmod -a to run after nvidia-peermem.ko installation")
	}
	if len(peermemMakeArgs) == 0 || !strings.Contains(strings.Join(peermemMakeArgs, " "), "SYSSRC=/lib/modules/"+kernel+"/build") {
		t.Fatalf("expected make invoked with SYSSRC=KDIR, got %v", peermemMakeArgs)
	}
	if !strings.Contains(symversSeen, "Module.symvers") {
		t.Fatalf("expected KBUILD_EXTRA_SYMBOLS pointing to Module.symvers, got %q", symversSeen)
	}
	if len(res.Notes) == 0 || !strings.Contains(res.Notes[0], "built and installed nvidia-peermem.ko") {
		t.Fatalf("expected success info note, got notes=%v", res.Notes)
	}
}

func TestPeermem_MOFEDHeadersAndSymversWithStandaloneBuild(t *testing.T) {
	const (
		kernel    = "7.0.14-16-pve"
		driverVer = "620.70.04"
	)

	fh := setupFakeDriverHost(t, kernel, driverVer, ".ko")
	// Headers and Module.symvers live under /usr/src/ofa_kernel/default (MOFED).
	fh.AddFile("/usr/src/ofa_kernel/default/include/rdma/ib_peer_mem.h", "/* mofed ib_peer_mem */\n")
	fh.AddFile("/usr/src/ofa_kernel/default/Module.symvers", "0xdeadbeef\tib_register_peer_memory_client\tib_core\tEXPORT_SYMBOL\n")

	scratchDir := "/var/lib/geforce-sriov/build/" + kernel + ".work"
	fh.AddFile(filepath.Join(scratchDir, "Makefile"), "modules:\n")
	fh.AddFile(filepath.Join(scratchDir, "Module.symvers"), "0x12345678\tnvidia_p2p_get_pages\tnvidia\tEXPORT_SYMBOL\n")
	addFakePeermemSource(fh, filepath.Join(scratchDir, "nvidia-peermem"))

	var (
		gotExtraSymvers string
		depmodCalled    bool
	)
	fh.ExecEnvHandler = func(_ []string, dir, name string, args []string) (sys.ExecResult, error) {
		switch name {
		case "make":
			for _, a := range args {
				if strings.HasPrefix(a, "KBUILD_EXTRA_SYMBOLS=") {
					gotExtraSymvers = strings.TrimPrefix(a, "KBUILD_EXTRA_SYMBOLS=")
				}
			}
			fh.AddFile(filepath.Join(dir, "nvidia-peermem.ko"), "BUILT-MOFED-PEERMEM-KO")
			return sys.ExecResult{}, nil
		case "depmod":
			depmodCalled = true
			return sys.ExecResult{}, nil
		default:
			return sys.ExecResult{}, nil
		}
	}

	res := BuildAndInstallPeermem(context.Background(), fh, PeermemOptions{
		DCUnlocks:     true,
		TargetKernel:  kernel,
		DriverVersion: driverVer,
		ScratchDir:    scratchDir,
		RunDepmod:     true,
	})
	if !res.Built || res.Skipped {
		t.Fatalf("expected MOFED peermem build to succeed, got %+v", res)
	}
	if res.HeaderPath != "/usr/src/ofa_kernel/default/include/rdma/ib_peer_mem.h" {
		t.Fatalf("unexpected HeaderPath: %q", res.HeaderPath)
	}
	if !strings.Contains(gotExtraSymvers, "peermem-symvers/Module.symvers") ||
		!strings.Contains(gotExtraSymvers, "/usr/src/ofa_kernel/default/Module.symvers") {
		t.Fatalf("expected both nvidia and MOFED Module.symvers in KBUILD_EXTRA_SYMBOLS, got %q", gotExtraSymvers)
	}
	if !depmodCalled {
		t.Fatalf("expected RunDepmod=true to run depmod -a")
	}
	gotKO, err := fh.ReadFile("/lib/modules/" + kernel + "/updates/dkms/nvidia-peermem.ko")
	if err != nil || string(gotKO) != "BUILT-MOFED-PEERMEM-KO" {
		t.Fatalf("installed nvidia-peermem.ko mismatch: got=%q err=%v", string(gotKO), err)
	}
}

func TestPeermem_BuildFailureIsNonFatalToPrepare(t *testing.T) {
	const (
		kernel    = "7.0.14-16-pve"
		driverVer = "620.70.04"
	)

	fh := setupFakeDriverHost(t, kernel, driverVer, ".ko")
	fh.AddFile("/lib/modules/"+kernel+"/build/include/rdma/peer_mem.h", "/* rdma peer_mem */\n")
	addFakePeermemSource(fh, "/usr/src/nvidia-"+driverVer+"/nvidia-peermem")

	origExec := fh.ExecEnvHandler
	fh.ExecEnvHandler = func(env []string, dir, name string, args []string) (sys.ExecResult, error) {
		if name == "make" && strings.Contains(strings.Join(args, " "), "NV_KERNEL_MODULES=nvidia-peermem") {
			return sys.ExecResult{ExitCode: 2, Stderr: "peermem compile error"}, fmt.Errorf("exit status 2")
		}
		return origExec(env, dir, name, args)
	}

	adaBDF, _ := devices.ParsePF("0000:03:00.0")
	cfg := config.Default()
	cfg.BDFs = []devices.BDF{adaBDF}
	cfg.DCUnlocks = true

	res, err := Prepare(context.Background(), fh, PrepareOptions{
		Config:  cfg,
		Cards:   []CardInfo{{BDF: adaBDF, Device: devices.Entry(0x2704), FBTotalMiB: 12282}},
		Patcher: &fakePatcher{},
	})
	if err != nil {
		t.Fatalf("nvidia-peermem build failure must never fail Prepare(): %v", err)
	}
	if res.Peermem == nil || res.Peermem.Built || !res.Peermem.Skipped || res.Peermem.SkipReason != "build_failed" {
		t.Fatalf("expected non-fatal build_failed result, got %+v", res.Peermem)
	}
	foundWarn := false
	for _, w := range res.Warnings {
		if strings.Contains(w, "nvidia-peermem.ko build skipped") {
			foundWarn = true
		}
	}
	if !foundWarn {
		t.Fatalf("expected non-fatal warning on peermem build failure, got warnings=%v", res.Warnings)
	}
}

func TestPeermem_EmptyScratchDirUsesTempWorkDirAndCleansUp(t *testing.T) {
	const (
		kernel    = "7.0.14-16-pve"
		driverVer = "620.70.04"
	)

	fh := setupFakeDriverHost(t, kernel, driverVer, ".ko")
	fh.AddFile("/lib/modules/"+kernel+"/build/include/rdma/peer_mem.h", "/* rdma peer_mem */\n")
	guestDir := "/tmp/guest-peermem-src"
	addFakePeermemSource(fh, filepath.Join(guestDir, "kernel", "nvidia-peermem"))

	var makeDir string
	fh.ExecEnvHandler = func(_ []string, dir, name string, _ []string) (sys.ExecResult, error) {
		if name == "make" {
			makeDir = dir
			fh.AddFile(filepath.Join(dir, "nvidia-peermem.ko"), "BUILT-TEMP-PEERMEM-KO")
		}
		return sys.ExecResult{}, nil
	}

	res := BuildAndInstallPeermem(context.Background(), fh, PeermemOptions{
		DCUnlocks:         true,
		TargetKernel:      kernel,
		DriverVersion:     driverVer,
		ScratchDir:        "", // must NOT stage into relative "nvidia-peermem"
		LinuxGuestRunPath: guestDir,
	})
	if !res.Built || res.Skipped {
		t.Fatalf("expected build with empty ScratchDir to succeed, got %+v", res)
	}
	wantWork := "/var/lib/geforce-sriov/build/" + kernel + ".peermem-work"
	if !strings.HasPrefix(makeDir, wantWork) {
		t.Fatalf("expected make to run inside %s, got %q", wantWork, makeDir)
	}
	if _, err := fh.Stat(wantWork); err == nil {
		t.Fatalf("expected temp work dir %s to be cleaned up after build", wantWork)
	}
}
