package bundle

import (
	"context"
	"fmt"
	"io"
	"net/http"
	"path/filepath"
	"strings"
	"time"

	"github.com/noon-at-cgn/geforce-sriov/internal/config"
	"github.com/noon-at-cgn/geforce-sriov/internal/devices"
	"github.com/noon-at-cgn/geforce-sriov/internal/sys"
)

const (
	defaultDownloadTimeout  = 10 * time.Minute
	defaultMaxDownloadBytes = 256 << 20 // 256 MiB safety bound for open-gpu-kernel-modules tarball
)

// KeptInputs records kept driver/NVKMS input files in /var/lib/geforce-sriov/inputs/index.
type KeptInputs struct {
	NVKMSPath        string
	NVKMSVersion     string
	CompanionPath    string
	CompanionVersion string
}

// ReadKeptInputs reads /var/lib/geforce-sriov/inputs/index (or <inputsDir>/index).
func ReadKeptInputs(h sys.Host, inputsDir string) (KeptInputs, error) {
	if inputsDir == "" {
		inputsDir = h.RootPath(strings.TrimPrefix(config.InputsDir, "/"))
	}
	indexPath := filepath.Join(inputsDir, "index")
	data, err := h.ReadFile(indexPath)
	if err != nil {
		return KeptInputs{}, err
	}
	var k KeptInputs
	for _, raw := range strings.Split(string(data), "\n") {
		line := strings.TrimSpace(strings.TrimSuffix(raw, "\r"))
		if line == "" || strings.HasPrefix(line, "#") {
			continue
		}
		key, val, ok := strings.Cut(line, "=")
		if !ok {
			continue
		}
		key = strings.TrimSpace(key)
		val = strings.TrimSpace(val)
		switch key {
		case "nvkms", "nvkms_path":
			k.NVKMSPath = val
		case "nvkms_version":
			k.NVKMSVersion = val
		case "companion", "companion_path":
			k.CompanionPath = val
		case "companion_version":
			k.CompanionVersion = val
		}
	}
	return k, nil
}

// WriteKeptInputs writes <inputsDir>/index atomically.
func WriteKeptInputs(h sys.Host, inputsDir string, k KeptInputs) error {
	if inputsDir == "" {
		inputsDir = h.RootPath(strings.TrimPrefix(config.InputsDir, "/"))
	}
	if err := h.MkdirAll(inputsDir, 0o755); err != nil {
		return err
	}
	var b strings.Builder
	if k.NVKMSPath != "" {
		b.WriteString("nvkms=" + k.NVKMSPath + "\n")
	}
	if k.NVKMSVersion != "" {
		b.WriteString("nvkms_version=" + k.NVKMSVersion + "\n")
	}
	if k.CompanionPath != "" {
		b.WriteString("companion=" + k.CompanionPath + "\n")
	}
	if k.CompanionVersion != "" {
		b.WriteString("companion_version=" + k.CompanionVersion + "\n")
	}
	return h.AtomicWriteFile(filepath.Join(inputsDir, "index"), []byte(b.String()), 0o644)
}

// HasKeptNVKMS reports whether /var/lib/geforce-sriov/inputs/ holds a kept
// open-gpu-kernel-modules NVKMS source matching targetMajor.
//
// B1 invariant: any kept NVKMS tarball whose major differs from targetMajor
// (for example, a kept 580.159.03 tarball during a 580->620 upgrade) is ignored
// and returns ("", false).
func HasKeptNVKMS(h sys.Host, targetMajor int) (string, bool) {
	if targetMajor <= 0 {
		return "", false
	}
	inputsDir := h.RootPath(strings.TrimPrefix(config.InputsDir, "/"))
	kept, err := ReadKeptInputs(h, inputsDir)
	if err != nil || kept.NVKMSPath == "" || kept.NVKMSVersion == "" {
		return "", false
	}
	if devices.VersionMajor(kept.NVKMSVersion) != targetMajor {
		return "", false
	}
	p := kept.NVKMSPath
	if !strings.HasPrefix(p, "/") {
		p = filepath.Join(inputsDir, p)
	}
	if _, err := h.Stat(p); err != nil {
		return "", false
	}
	return p, true
}

// DownloadOptions configures DownloadNVKMS (primarily for custom HTTP clients
// and local test servers).
type DownloadOptions struct {
	Client   *http.Client
	BaseURL  string // optional override for tests (e.g. httptest.Server URL)
	MaxBytes int64
}

// DownloadNVKMS fetches NVIDIA's public open-gpu-kernel-modules tarball matching
// hostVer (and optional linuxGuestVer) and writes it atomically to destPath.
//
// Returns the resolved download URL and version tag.
func DownloadNVKMS(ctx context.Context, h sys.Host, hostVer, linuxGuestVer, destPath string, opts DownloadOptions) (urlStr string, version string, err error) {
	version, err = ResolveNVKMSVersion(hostVer, linuxGuestVer)
	if err != nil {
		return "", "", err
	}
	if opts.BaseURL != "" {
		urlStr = strings.TrimRight(opts.BaseURL, "/") + "/" + version + ".tar.gz"
	} else {
		urlStr = OpenGPUKernelModulesURL(version)
	}

	if opts.BaseURL == "" && !strings.HasPrefix(urlStr, "https://") {
		return "", "", fmt.Errorf("refusing non-HTTPS download URL %q", urlStr)
	}

	client := opts.Client
	if client == nil {
		client = &http.Client{Timeout: defaultDownloadTimeout}
	}
	maxBytes := opts.MaxBytes
	if maxBytes <= 0 {
		maxBytes = defaultMaxDownloadBytes
	}

	req, err := http.NewRequestWithContext(ctx, http.MethodGet, urlStr, nil)
	if err != nil {
		return urlStr, version, fmt.Errorf("build download request for %s: %w", urlStr, err)
	}
	req.Header.Set("User-Agent", "geforce-sriov/"+devices.Version)

	resp, err := client.Do(req)
	if err != nil {
		return urlStr, version, fmt.Errorf("download %s: %w", urlStr, err)
	}
	defer resp.Body.Close()

	if resp.StatusCode != http.StatusOK {
		return urlStr, version, fmt.Errorf("download %s: unexpected HTTP status %s", urlStr, resp.Status)
	}

	if err := h.MkdirAll(filepath.Dir(destPath), 0o755); err != nil {
		return urlStr, version, fmt.Errorf("create directory for %s: %w", destPath, err)
	}

	limited := io.LimitReader(resp.Body, maxBytes+1)
	data, err := io.ReadAll(limited)
	if err != nil {
		return urlStr, version, fmt.Errorf("read %s: %w", urlStr, err)
	}
	if int64(len(data)) > maxBytes {
		return urlStr, version, fmt.Errorf("download %s exceeded maximum size of %d bytes", urlStr, maxBytes)
	}

	if err := h.AtomicWriteFile(destPath, data, 0o644); err != nil {
		return urlStr, version, fmt.Errorf("write %s: %w", destPath, err)
	}
	return urlStr, version, nil
}
