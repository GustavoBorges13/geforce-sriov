package driver

import (
	"bytes"
	"compress/gzip"
	"context"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strings"
	"sync/atomic"

	"github.com/noon-at-cgn/geforce-sriov/internal/config"
	"github.com/noon-at-cgn/geforce-sriov/internal/sys"
)

var modCodecSeq atomic.Uint64

func makeModCodecTempDir(h sys.Host) (string, error) {
	name := fmt.Sprintf(".modcodec-%d-%d", os.Getpid(), modCodecSeq.Add(1))
	candidates := []string{
		filepath.Join(h.RootPath(strings.TrimPrefix(config.StateDir, "/")), name),
		filepath.Join(h.RootPath("tmp"), name),
	}
	var lastErr error
	for _, dir := range candidates {
		if err := h.MkdirAll(dir, 0o700); err == nil {
			return dir, nil
		} else {
			lastErr = err
		}
	}
	return "", fmt.Errorf("create temp dir for module codec: %w", lastErr)
}

// ReadDecompressedModule reads a kernel module from modPath, decompressing
// .ko.gz in pure Go and .ko.zst/.ko.xz via file-to-file subprocess I/O so
// large modules (70-85 MiB) never pass through a stdout capture cap.
func ReadDecompressedModule(ctx context.Context, h sys.Host, modPath, ext string) ([]byte, error) {
	switch ext {
	case "", ".ko":
		return h.ReadFile(modPath)
	case ".ko.gz":
		raw, err := h.ReadFile(modPath)
		if err != nil {
			return nil, fmt.Errorf("read %s: %w", modPath, err)
		}
		gr, err := gzip.NewReader(bytes.NewReader(raw))
		if err != nil {
			return nil, fmt.Errorf("gzip decompress %s: %w", modPath, err)
		}
		defer gr.Close()
		out, err := io.ReadAll(gr)
		if err != nil {
			return nil, fmt.Errorf("gzip decompress %s: %w", modPath, err)
		}
		if err := gr.Close(); err != nil {
			return nil, fmt.Errorf("gzip decompress %s: %w", modPath, err)
		}
		return out, nil
	case ".ko.zst":
		tmpDir, err := makeModCodecTempDir(h)
		if err != nil {
			return nil, err
		}
		defer func() { _ = h.RemoveAll(tmpDir) }()
		outPath := filepath.Join(tmpDir, "mod.ko")
		res, err := h.Run(ctx, "zstd", "-d", "-q", "-f", modPath, "-o", outPath)
		if err != nil || res.ExitCode != 0 {
			return nil, fmt.Errorf("zstd decompress %s: %v (%s)", modPath, err, strings.TrimSpace(res.Stderr))
		}
		out, err := h.ReadFile(outPath)
		if err != nil {
			return nil, fmt.Errorf("read zstd output %s: %w", outPath, err)
		}
		return out, nil
	case ".ko.xz":
		tmpDir, err := makeModCodecTempDir(h)
		if err != nil {
			return nil, err
		}
		defer func() { _ = h.RemoveAll(tmpDir) }()
		raw, err := h.ReadFile(modPath)
		if err != nil {
			return nil, fmt.Errorf("read %s: %w", modPath, err)
		}
		inPath := filepath.Join(tmpDir, "mod.ko.xz")
		if err := h.WriteFile(inPath, raw, 0o600); err != nil {
			return nil, fmt.Errorf("stage %s: %w", inPath, err)
		}
		res, err := h.Run(ctx, "xz", "-d", "-f", inPath)
		if err != nil || res.ExitCode != 0 {
			return nil, fmt.Errorf("xz decompress %s: %v (%s)", modPath, err, strings.TrimSpace(res.Stderr))
		}
		outPath := filepath.Join(tmpDir, "mod.ko")
		out, err := h.ReadFile(outPath)
		if err != nil {
			return nil, fmt.Errorf("read xz output %s: %w", outPath, err)
		}
		return out, nil
	default:
		return h.ReadFile(modPath)
	}
}

// CompressModuleForExt encodes an uncompressed kernel module at rawKOPath for
// installation with extension ext (.ko, .ko.gz, .ko.zst, or .ko.xz). Uses
// pure-Go gzip and file-to-file zstd/xz invocations with zero stdout payload.
func CompressModuleForExt(ctx context.Context, h sys.Host, rawKOPath, ext string) ([]byte, error) {
	switch ext {
	case "", ".ko":
		return h.ReadFile(rawKOPath)
	case ".ko.gz":
		raw, err := h.ReadFile(rawKOPath)
		if err != nil {
			return nil, fmt.Errorf("read %s: %w", rawKOPath, err)
		}
		var buf bytes.Buffer
		gw := gzip.NewWriter(&buf)
		if _, err := gw.Write(raw); err != nil {
			_ = gw.Close()
			return nil, fmt.Errorf("gzip compress %s: %w", rawKOPath, err)
		}
		if err := gw.Close(); err != nil {
			return nil, fmt.Errorf("gzip compress %s: %w", rawKOPath, err)
		}
		return buf.Bytes(), nil
	case ".ko.zst":
		tmpDir, err := makeModCodecTempDir(h)
		if err != nil {
			return nil, err
		}
		defer func() { _ = h.RemoveAll(tmpDir) }()
		outPath := filepath.Join(tmpDir, "mod.ko.zst")
		res, err := h.Run(ctx, "zstd", "-q", "-f", rawKOPath, "-o", outPath)
		if err != nil || res.ExitCode != 0 {
			return nil, fmt.Errorf("zstd compress %s: %v (%s)", rawKOPath, err, strings.TrimSpace(res.Stderr))
		}
		out, err := h.ReadFile(outPath)
		if err != nil {
			return nil, fmt.Errorf("read zstd output %s: %w", outPath, err)
		}
		return out, nil
	case ".ko.xz":
		tmpDir, err := makeModCodecTempDir(h)
		if err != nil {
			return nil, err
		}
		defer func() { _ = h.RemoveAll(tmpDir) }()
		raw, err := h.ReadFile(rawKOPath)
		if err != nil {
			return nil, fmt.Errorf("read %s: %w", rawKOPath, err)
		}
		inPath := filepath.Join(tmpDir, "mod.ko")
		if err := h.WriteFile(inPath, raw, 0o600); err != nil {
			return nil, fmt.Errorf("stage %s: %w", inPath, err)
		}
		res, err := h.Run(ctx, "xz", "-f", inPath)
		if err != nil || res.ExitCode != 0 {
			return nil, fmt.Errorf("xz compress %s: %v (%s)", rawKOPath, err, strings.TrimSpace(res.Stderr))
		}
		outPath := filepath.Join(tmpDir, "mod.ko.xz")
		out, err := h.ReadFile(outPath)
		if err != nil {
			return nil, fmt.Errorf("read xz output %s: %w", outPath, err)
		}
		return out, nil
	default:
		return h.ReadFile(rawKOPath)
	}
}
