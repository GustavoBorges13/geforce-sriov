package driver

import (
	"bytes"
	"context"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"

	"github.com/noon-at-cgn/geforce-sriov/internal/sys"
)

func TestModCodec_RealHostLargeRoundTrip(t *testing.T) {
	const payloadSize = (5 << 20) + 12345 // >5 MiB, well past RealHost's 4 MiB stdout cap
	orig := make([]byte, payloadSize)
	// Deterministic incompressible pseudo-random bytes so BOTH compressed and
	// decompressed streams exceed RealHost's 4 MiB maxCaptureBytes limit.
	var state uint64 = 0x9e3779b97f4a7c15
	for i := range orig {
		state ^= state << 13
		state ^= state >> 7
		state ^= state << 17
		orig[i] = byte(state)
	}

	root := t.TempDir()
	h := sys.NewRealHost(filepath.Join(root, "sys"), root)
	ctx := context.Background()

	rawPath := filepath.Join(root, "nvidia.ko")
	if err := h.WriteFile(rawPath, orig, 0o644); err != nil {
		t.Fatalf("write raw fixture: %v", err)
	}

	formats := []struct {
		ext  string
		tool string
	}{
		{ext: ".ko"},
		{ext: ".ko.gz"},
		{ext: ".ko.xz", tool: "xz"},
		{ext: ".ko.zst", tool: "zstd"},
	}

	for _, tc := range formats {
		t.Run(strings.TrimPrefix(tc.ext, "."), func(t *testing.T) {
			if tc.tool != "" {
				if _, err := exec.LookPath(tc.tool); err != nil {
					t.Skipf("%s not installed on PATH: %v", tc.tool, err)
				}
			}

			encoded, err := CompressModuleForExt(ctx, h, rawPath, tc.ext)
			if err != nil {
				t.Fatalf("CompressModuleForExt(%s): %v", tc.ext, err)
			}
			if len(encoded) <= 4<<20 {
				t.Fatalf("encoded %s payload unexpectedly small (%d bytes); expected >4 MiB", tc.ext, len(encoded))
			}

			modPath := filepath.Join(root, "installed"+tc.ext)
			if err := h.WriteFile(modPath, encoded, 0o644); err != nil {
				t.Fatalf("write %s: %v", modPath, err)
			}

			decoded, err := ReadDecompressedModule(ctx, h, modPath, tc.ext)
			if err != nil {
				t.Fatalf("ReadDecompressedModule(%s): %v", tc.ext, err)
			}
			if len(decoded) != len(orig) || !bytes.Equal(decoded, orig) {
				t.Fatalf("%s round-trip mismatch: got %d bytes, want %d bytes", tc.ext, len(decoded), len(orig))
			}
		})
	}

	// Ensure no temporary .modcodec-* directories remain after completion.
	for _, base := range []string{
		h.RootPath("var", "lib", "geforce-sriov"),
		h.RootPath("tmp"),
	} {
		entries, err := h.ReadDir(base)
		if err != nil {
			continue
		}
		for _, de := range entries {
			if strings.HasPrefix(de.Name(), ".modcodec-") {
				t.Errorf("leaked temporary codec directory: %s/%s", base, de.Name())
			}
		}
	}
}

func TestFindInstalledModule_KernelDriversVideoAndOrder(t *testing.T) {
	fh := sys.NewFakeHost()
	kver := "7.3.6-200.fc44.x86_64"
	videoPath := "/lib/modules/" + kver + "/kernel/drivers/video/nvidia.ko.xz"
	fh.AddFile(videoPath, "fedora-video-ko-xz")

	gotPath, gotExt := FindInstalledModule(fh, kver, "nvidia")
	if gotPath != videoPath || gotExt != ".ko.xz" {
		t.Fatalf("FindInstalledModule(kernel/drivers/video) = (%q, %q), want (%q, %q)", gotPath, gotExt, videoPath, ".ko.xz")
	}

	// Higher-priority updates/dkms takes precedence over kernel/drivers/video.
	dkmsPath := "/lib/modules/" + kver + "/updates/dkms/nvidia.ko.xz"
	fh.AddFile(dkmsPath, "dkms-ko-xz")
	gotPath, gotExt = FindInstalledModule(fh, kver, "nvidia")
	if gotPath != dkmsPath || gotExt != ".ko.xz" {
		t.Fatalf("FindInstalledModule(dkms priority) = (%q, %q), want (%q, %q)", gotPath, gotExt, dkmsPath, ".ko.xz")
	}
}
