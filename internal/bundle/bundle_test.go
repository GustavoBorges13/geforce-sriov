package bundle

import (
	"archive/zip"
	"bytes"
	"context"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"github.com/noon-at-cgn/geforce-sriov/internal/config"
	"github.com/noon-at-cgn/geforce-sriov/internal/sys"
)

func buildTestZip(t *testing.T, entries map[string]string) []byte {
	t.Helper()
	var buf bytes.Buffer
	zw := zip.NewWriter(&buf)
	for name, content := range entries {
		w, err := zw.Create(name)
		if err != nil {
			t.Fatalf("zip create %s: %v", name, err)
		}
		if _, err := w.Write([]byte(content)); err != nil {
			t.Fatalf("zip write %s: %v", name, err)
		}
	}
	if err := zw.Close(); err != nil {
		t.Fatalf("zip close: %v", err)
	}
	return buf.Bytes()
}

func TestKnownReleases(t *testing.T) {
	rels := KnownReleases()
	if len(rels) < 2 {
		t.Fatalf("expected at least 2 known releases, got %d", len(rels))
	}
	rec := RecommendedRelease()
	if rec.Name != "21.1" || rec.Host != "620.70.04" || rec.LinuxGuest != "620.73.04" || rec.WindowsGuest != "621.40" {
		t.Fatalf("unexpected recommended release: %+v", rec)
	}
	r580, ok := ReleaseForMajor(580)
	if !ok || r580.Host != "580.159.01" || r580.LinuxGuest != "580.159.03" || r580.WindowsGuest != "582.53" {
		t.Fatalf("unexpected 580 release: %+v ok=%v", r580, ok)
	}
}

func TestB1_ResolveNVKMSURLMatchesTargetMajor(t *testing.T) {
	cases := []struct {
		name       string
		hostVer    string
		linuxGuest string
		wantSuffix string
		wantErr    bool
	}{
		{
			name:       "fresh 620 host without explicit guest",
			hostVer:    "620.70.04",
			linuxGuest: "",
			wantSuffix: "/620.73.04.tar.gz",
		},
		{
			name:       "fresh 620 host with explicit linux guest",
			hostVer:    "620.70.04",
			linuxGuest: "620.73.04",
			wantSuffix: "/620.73.04.tar.gz",
		},
		{
			name:       "unlisted 620 minor uses 620 public source, never 580",
			hostVer:    "620.99.01",
			linuxGuest: "",
			wantSuffix: "/620.73.04.tar.gz",
		},
		{
			name:       "unlisted 620 minor with matching guest uses guest tag",
			hostVer:    "620.99.01",
			linuxGuest: "620.99.05",
			wantSuffix: "/620.99.05.tar.gz",
		},
		{
			name:       "fresh 580 host without explicit guest",
			hostVer:    "580.159.01",
			linuxGuest: "",
			wantSuffix: "/580.159.03.tar.gz",
		},
		{
			name:       "future major with --force stays on future major",
			hostVer:    "630.10.01",
			linuxGuest: "",
			wantSuffix: "/630.10.01.tar.gz",
		},
		{
			name:       "mismatched guest major refused",
			hostVer:    "620.70.04",
			linuxGuest: "580.159.03",
			wantErr:    true,
		},
		{
			name:       "empty host version refused (never falls back to rows[0])",
			hostVer:    "",
			linuxGuest: "",
			wantErr:    true,
		},
	}

	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			got, err := ResolveNVKMSURL(tc.hostVer, tc.linuxGuest)
			if tc.wantErr {
				if err == nil {
					t.Fatalf("expected error for host=%q guest=%q, got %q", tc.hostVer, tc.linuxGuest, got)
				}
				return
			}
			if err != nil {
				t.Fatalf("unexpected error: %v", err)
			}
			if !strings.HasPrefix(got, "https://github.com/NVIDIA/open-gpu-kernel-modules/archive/refs/tags/") {
				t.Fatalf("unexpected URL prefix: %q", got)
			}
			if !strings.HasSuffix(got, tc.wantSuffix) {
				t.Fatalf("ResolveNVKMSURL(%q, %q) = %q, want suffix %q", tc.hostVer, tc.linuxGuest, got, tc.wantSuffix)
			}
		})
	}
}

func TestB1_Upgrade580To620IgnoresKept580NVKMS(t *testing.T) {
	fh := sys.NewFakeHost()
	tar580 := filepath.Join(config.InputsDir, "580.159.03.tar.gz")
	fh.AddFile(tar580, "fake-tarball-580")
	if err := WriteKeptInputs(fh, config.InputsDir, KeptInputs{
		NVKMSPath:    tar580,
		NVKMSVersion: "580.159.03",
	}); err != nil {
		t.Fatalf("WriteKeptInputs: %v", err)
	}

	// For 580 target, kept 580 NVKMS is accepted.
	gotPath, ok := HasKeptNVKMS(fh, 580)
	if !ok || gotPath != tar580 {
		t.Fatalf("HasKeptNVKMS(580) = (%q, %v), want (%q, true)", gotPath, ok, tar580)
	}

	// B1: During 580 -> 620 upgrade, kept 580 NVKMS MUST be ignored!
	gotPath, ok = HasKeptNVKMS(fh, 620)
	if ok || gotPath != "" {
		t.Fatalf("HasKeptNVKMS(620) = (%q, %v), want (\"\", false) when only 580 is kept", gotPath, ok)
	}

	// Once 620 NVKMS is stored, 620 target accepts it and 580 ignores it.
	tar620 := filepath.Join(config.InputsDir, "620.73.04.tar.gz")
	fh.AddFile(tar620, "fake-tarball-620")
	if err := WriteKeptInputs(fh, config.InputsDir, KeptInputs{
		NVKMSPath:    tar620,
		NVKMSVersion: "620.73.04",
	}); err != nil {
		t.Fatalf("WriteKeptInputs 620: %v", err)
	}
	if gotPath, ok := HasKeptNVKMS(fh, 620); !ok || gotPath != tar620 {
		t.Fatalf("HasKeptNVKMS(620) after update = (%q, %v), want (%q, true)", gotPath, ok, tar620)
	}
	if _, ok := HasKeptNVKMS(fh, 580); ok {
		t.Fatalf("HasKeptNVKMS(580) should ignore kept 620 NVKMS")
	}
}

func TestInspectZipArbitraryNameAndExtract(t *testing.T) {
	fh := sys.NewFakeHost()
	zipBytes := buildTestZip(t, map[string]string{
		"Host_Drivers/NVIDIA-Linux-x86_64-620.70.04-vgpu-kvm.run":       "host-run-bytes",
		"Guest_Drivers/NVIDIA-Linux-x86_64-620.73.04-grid.run":          "linux-guest-bytes",
		"Guest_Drivers/621.40_grid_win10_win11_64bit_international.exe": "win-guest-bytes",
		"README.txt": "ignored",
	})
	// Completely arbitrary zip filename (D192: zero filename gate).
	zipPath := "/tmp/whatever-download-name.zip"
	fh.AddFileBytes(zipPath, zipBytes, 0o644)

	b, err := InspectWithHost(fh, zipPath, OpenOptions{})
	if err != nil {
		t.Fatalf("InspectWithHost: %v", err)
	}
	if b.Host.Version != "620.70.04" || b.LinuxGuest.Version != "620.73.04" || b.WindowsGuest.Version != "621.40" {
		t.Fatalf("unexpected bundle versions: %+v", b)
	}
	if b.HostMajor != 620 {
		t.Fatalf("HostMajor = %d, want 620", b.HostMajor)
	}

	dest := "/tmp/out/host.run"
	if err := ExtractMember(fh, b, PartHost, dest); err != nil {
		t.Fatalf("ExtractMember: %v", err)
	}
	got, err := fh.ReadFile(dest)
	if err != nil || string(got) != "host-run-bytes" {
		t.Fatalf("extracted content = %q (err=%v), want %q", string(got), err, "host-run-bytes")
	}
}

func TestB6_MixedReleaseVsUnsupportedMajorAndForce(t *testing.T) {
	fh := sys.NewFakeHost()

	// Case 1: Mixed release (host 620 + Linux guest 580).
	mixedZip := buildTestZip(t, map[string]string{
		"Host_Drivers/NVIDIA-Linux-x86_64-620.70.04-vgpu-kvm.run":       "h",
		"Guest_Drivers/NVIDIA-Linux-x86_64-580.159.03-grid.run":         "l",
		"Guest_Drivers/621.40_grid_win10_win11_64bit_international.exe": "w",
	})
	fh.AddFileBytes("/tmp/mixed.zip", mixedZip, 0o644)
	_, err := InspectWithHost(fh, "/tmp/mixed.zip", OpenOptions{})
	if err == nil {
		t.Fatalf("expected error for mixed-release bundle")
	}
	if !strings.Contains(err.Error(), "mixes files from different NVIDIA releases") ||
		!strings.Contains(err.Error(), "host 620.70.04") ||
		!strings.Contains(err.Error(), "Linux guest 580.159.03") ||
		!strings.Contains(err.Error(), "Windows guest 621.40") {
		t.Fatalf("B6 error wording wrong: %v", err)
	}
	// Mixed-release is still refused even with --force.
	if _, err := InspectWithHost(fh, "/tmp/mixed.zip", OpenOptions{Force: true}); err == nil {
		t.Fatalf("expected mixed-release bundle to be refused even with --force")
	}

	// Case 2: Unsupported host major (R550) vs future major (R630) with --force.
	futureZip := buildTestZip(t, map[string]string{
		"Host_Drivers/NVIDIA-Linux-x86_64-630.10.01-vgpu-kvm.run":       "h",
		"Guest_Drivers/NVIDIA-Linux-x86_64-630.10.02-grid.run":          "l",
		"Guest_Drivers/631.05_grid_win10_win11_64bit_international.exe": "w",
	})
	fh.AddFileBytes("/tmp/r630.zip", futureZip, 0o644)

	_, err = InspectWithHost(fh, "/tmp/r630.zip", OpenOptions{})
	if err == nil {
		t.Fatalf("expected unsupported major R630 to fail without --force")
	}
	if strings.Contains(err.Error(), "mixes files") {
		t.Fatalf("unsupported major should not claim mixed releases: %v", err)
	}
	if !strings.Contains(err.Error(), "works with releases 580 and 620") {
		t.Fatalf("unexpected unsupported-major message: %v", err)
	}

	b, err := InspectWithHost(fh, "/tmp/r630.zip", OpenOptions{Force: true})
	if err != nil {
		t.Fatalf("expected --force to allow consistent future major R630: %v", err)
	}
	if b.HostMajor != 630 || len(b.Warnings) == 0 {
		t.Fatalf("expected HostMajor=630 and warning, got %+v", b)
	}
}

func TestInspectDirectoryAndHeaderFallback(t *testing.T) {
	dir := t.TempDir()
	// Put a renamed host .run whose header carries vgpu-kvm + version.
	if err := os.MkdirAll(filepath.Join(dir, "sub"), 0o755); err != nil {
		t.Fatal(err)
	}
	hostHeader := "#!/bin/sh\nlabel=\"NVIDIA Accelerated Graphics Driver for Linux-x86_64 620.70.04\"\n# package NVIDIA-Linux-x86_64-620.70.04-vgpu-kvm\n"
	if err := os.WriteFile(filepath.Join(dir, "sub", "renamed_host.run"), []byte(hostHeader), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(dir, "NVIDIA-Linux-x86_64-620.73.04-grid.run"), []byte("grid"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(dir, "621.40_grid_win11_64bit_international.exe"), []byte("win"), 0o644); err != nil {
		t.Fatal(err)
	}

	b, err := Inspect(dir, OpenOptions{})
	if err != nil {
		t.Fatalf("Inspect dir: %v", err)
	}
	if !b.IsDir || b.Host.Version != "620.70.04" || b.LinuxGuest.Version != "620.73.04" || b.WindowsGuest.Version != "621.40" {
		t.Fatalf("unexpected dir bundle: %+v", b)
	}
}

func TestDiscoverBundlesRelativePathAndSort(t *testing.T) {
	tmp := t.TempDir()
	zip580 := buildTestZip(t, map[string]string{
		"NVIDIA-Linux-x86_64-580.159.01-vgpu-kvm.run":     "h580",
		"NVIDIA-Linux-x86_64-580.159.03-grid.run":         "l580",
		"582.53_grid_win10_win11_64bit_international.exe": "w580",
	})
	zip620 := buildTestZip(t, map[string]string{
		"NVIDIA-Linux-x86_64-620.70.04-vgpu-kvm.run":      "h620",
		"NVIDIA-Linux-x86_64-620.73.04-grid.run":          "l620",
		"621.40_grid_win10_win11_64bit_international.exe": "w620",
	})

	p580 := filepath.Join(tmp, "old-bundle.zip")
	p620 := filepath.Join(tmp, "new-bundle.zip")
	if err := os.WriteFile(p580, zip580, 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(p620, zip620, 0o644); err != nil {
		t.Fatal(err)
	}

	// Test UX10: relative path + drag-and-drop quotes resolved cleanly.
	oldWD, err := os.Getwd()
	if err != nil {
		t.Fatal(err)
	}
	if err := os.Chdir(tmp); err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { _ = os.Chdir(oldWD) })

	h := sys.NewRealHost("", "")
	found, _ := DiscoverBundles(h, "'./old-bundle.zip'", "./new-bundle.zip")
	if len(found) < 2 {
		t.Fatalf("expected at least 2 bundles, got %d", len(found))
	}
	if found[0].Host.Version != "620.70.04" || found[1].Host.Version != "580.159.01" {
		t.Fatalf("expected newest-first order [620.70.04, 580.159.01], got [%s, %s]",
			found[0].Host.Version, found[1].Host.Version)
	}
	if !filepath.IsAbs(found[0].Path) {
		t.Fatalf("expected absolute resolved path, got %q", found[0].Path)
	}
}

func TestDownloadNVKMS(t *testing.T) {
	var requestedPath string
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		requestedPath = r.URL.Path
		_, _ = w.Write([]byte("fake-nvkms-620-tarball"))
	}))
	defer srv.Close()

	fh := sys.NewFakeHost()
	dest := "/var/lib/geforce-sriov/inputs/620.73.04.tar.gz"
	urlStr, ver, err := DownloadNVKMS(context.Background(), fh, "620.70.04", "", dest, DownloadOptions{
		Client:  srv.Client(),
		BaseURL: srv.URL,
	})
	if err != nil {
		t.Fatalf("DownloadNVKMS: %v", err)
	}
	if ver != "620.73.04" || requestedPath != "/620.73.04.tar.gz" || !strings.HasSuffix(urlStr, "/620.73.04.tar.gz") {
		t.Fatalf("unexpected download result: ver=%q path=%q url=%q", ver, requestedPath, urlStr)
	}
	data, err := fh.ReadFile(dest)
	if err != nil || string(data) != "fake-nvkms-620-tarball" {
		t.Fatalf("downloaded file mismatch: %q err=%v", string(data), err)
	}
}
