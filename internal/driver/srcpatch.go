package driver

import (
	"bytes"
	"fmt"
	"io/fs"
	"path/filepath"
	"regexp"
	"sort"
	"strings"

	geforcesriov "github.com/noon-at-cgn/geforce-sriov"
	"github.com/noon-at-cgn/geforce-sriov/internal/config"
	"github.com/noon-at-cgn/geforce-sriov/internal/sys"
)

var hunkHeaderRe = regexp.MustCompile(`^@@ -\d+(?:,\d+)? \+\d+(?:,\d+)? @@`)

type pendingPatchEdit struct {
	targetPath string
	data       []byte
	mode       fs.FileMode
}

type patchHunk struct {
	start       int
	end         int
	replacement [][]byte
	header      string
}

// SourcePatchReader reads a named embedded source patch (for example
// "gpu-allow.patch" or "client-accept.patch"). When nil, embedded files from
// geforcesriov.DriverPatches are read.
type SourcePatchReader func(name string) ([]byte, error)

func defaultSourcePatchReader(name string) ([]byte, error) {
	patchPath := "driver-patches/" + strings.TrimPrefix(name, "driver-patches/")
	return geforcesriov.DriverPatches.ReadFile(patchPath)
}

// ComputeSourcePatchesHash returns a deterministic SHA-256 hex digest covering
// all embedded source patches applicable to the build (gpu-allow.patch when
// KeepBootDisplay is set; client-accept.patch and linuxGuestVer when
// KeepBootDisplay or HostCUDA is set and linuxGuestVer differs from driverVer;
// cprm-nostall-nvc.patch when OpenCScheduler is set;
// hags-gb20x-gfxp-wfi.patch for nvidia.ko nv.c;
// os-free-mem-vmalloc-guard.patch for nvidia.ko os-interface.c; and
// vgpu-vfio-default-params.patch for nvidia-vgpu-vfio.ko).
func ComputeSourcePatchesHash(cfg config.Config, driverVer, linuxGuestVer string, reader SourcePatchReader) string {
	return computeSourcePatchesHashFor(cfg.KeepBootDisplay(),
		(cfg.KeepBootDisplay() || cfg.HostCUDA) && linuxGuestVer != "" && linuxGuestVer != driverVer,
		cfg.OpenCScheduler,
		true,
		true,
		true,
		linuxGuestVer, reader)
}

func computeSourcePatchesHashFor(wantGPUAllow, wantClientAccept, wantOpenCSched, wantHagsGFXPWFI, wantOSFreeMemGuard, wantVGPUVFIOParams bool, linuxGuestVer string, reader SourcePatchReader) string {
	if reader == nil {
		reader = defaultSourcePatchReader
	}
	var parts []string
	if wantGPUAllow {
		if raw, err := reader("gpu-allow.patch"); err == nil {
			parts = append(parts, "gpu-allow.patch="+sha256Hex(raw))
		}
	}
	if wantClientAccept && linuxGuestVer != "" {
		if raw, err := reader("client-accept.patch"); err == nil {
			parts = append(parts, "client-accept.patch:"+linuxGuestVer+"="+sha256Hex(raw))
		}
	}
	if wantOpenCSched {
		if raw, err := reader("cprm-nostall-nvc.patch"); err == nil {
			parts = append(parts, "cprm-nostall-nvc.patch="+sha256Hex(raw))
		}
	}
	if wantHagsGFXPWFI {
		if raw, err := reader("hags-gb20x-gfxp-wfi.patch"); err == nil {
			parts = append(parts, "hags-gb20x-gfxp-wfi.patch="+sha256Hex(raw))
		}
	}
	if wantOSFreeMemGuard {
		if raw, err := reader("os-free-mem-vmalloc-guard.patch"); err == nil {
			parts = append(parts, "os-free-mem-vmalloc-guard.patch="+sha256Hex(raw))
		}
	}
	if wantVGPUVFIOParams {
		if raw, err := reader("vgpu-vfio-default-params.patch"); err == nil {
			parts = append(parts, "vgpu-vfio-default-params.patch="+sha256Hex(raw))
		}
	}
	if len(parts) == 0 {
		return ""
	}
	return sha256Hex([]byte(strings.Join(parts, "\n") + "\n"))
}

// CombinePatchsetHash folds binaryHash (from ELF PatchObject) and sourceHash
// (from ComputeSourcePatchesHash) into the BuildRecord patchset_sha256 digest.
func CombinePatchsetHash(binaryHash, sourceHash string) string {
	if sourceHash == "" {
		return binaryHash
	}
	return sha256Hex([]byte("binary=" + binaryHash + "\nsource=" + sourceHash + "\n"))
}

// ApplyEmbeddedPatch reads driver-patches/<patchName> from the embedded FS
// (geforcesriov.DriverPatches) and applies it cleanly to treeDir.
func ApplyEmbeddedPatch(h sys.Host, treeDir, patchName string, replacements map[string]string) error {
	patchPath := "driver-patches/" + strings.TrimPrefix(patchName, "driver-patches/")
	raw, err := geforcesriov.DriverPatches.ReadFile(patchPath)
	if err != nil {
		return fmt.Errorf("read embedded patch %s: %w", patchPath, err)
	}
	return ApplySourcePatch(h, treeDir, raw, replacements)
}

// ApplySourcePatch applies an exact, unique unified-diff patch to regular files
// inside treeDir. Every hunk must match exactly once (zero fuzzy offsets). All
// files and hunks are validated before any file is written.
func ApplySourcePatch(h sys.Host, treeDir string, patchData []byte, replacements map[string]string) error {
	if len(replacements) > 0 {
		text := string(patchData)
		for k, v := range replacements {
			text = strings.ReplaceAll(text, k, v)
		}
		patchData = []byte(text)
	}

	lines := splitKeepEnds(patchData)
	i := 0
	for i < len(lines) && !bytes.HasPrefix(lines[i], []byte("--- ")) {
		i++
	}

	seen := make(map[string]bool)
	var edits []pendingPatchEdit

	for i < len(lines) {
		if !bytes.HasPrefix(lines[i], []byte("--- a/")) || i+1 >= len(lines) || !bytes.HasPrefix(lines[i+1], []byte("+++ b/")) {
			return fmt.Errorf("source patch: invalid file header at line %d", i+1)
		}
		relName := strings.TrimSpace(string(lines[i][6:]))
		bName := strings.TrimSpace(string(lines[i+1][6:]))
		if relName == "" || relName != bName || !safeRelPath(relName) {
			return fmt.Errorf("source patch: invalid target path %q", relName)
		}
		if seen[relName] {
			return fmt.Errorf("source patch: duplicate file target %q", relName)
		}
		seen[relName] = true

		// Ensure no symlink traversal along target path components.
		parts := strings.Split(relName, "/")
		cur := treeDir
		for _, part := range parts {
			cur = filepath.Join(cur, part)
			lfi, err := h.Lstat(cur)
			if err != nil {
				return fmt.Errorf("source patch: %s: %w", relName, err)
			}
			if lfi.Mode()&fs.ModeSymlink != 0 {
				return fmt.Errorf("source patch: %s: refusing symlink target", relName)
			}
		}

		targetPath := filepath.Join(treeDir, filepath.FromSlash(relName))
		fi, err := h.Stat(targetPath)
		if err != nil || !fi.Mode().IsRegular() {
			return fmt.Errorf("source patch: %s: missing or not a regular file", relName)
		}
		origBytes, err := h.ReadFile(targetPath)
		if err != nil {
			return fmt.Errorf("source patch: read %s: %w", relName, err)
		}
		origLines := splitKeepEnds(origBytes)

		i += 2
		var hunks []patchHunk
		for i < len(lines) && bytes.HasPrefix(lines[i], []byte("@@ ")) {
			hdr := strings.TrimSpace(string(lines[i]))
			if !hunkHeaderRe.MatchString(hdr) {
				return fmt.Errorf("source patch: %s: invalid hunk header %q", relName, hdr)
			}
			i++
			var before, after [][]byte
			for i < len(lines) {
				line := lines[i]
				if bytes.HasPrefix(line, []byte("--- ")) || bytes.HasPrefix(line, []byte("+++ ")) || bytes.HasPrefix(line, []byte("@@ ")) {
					break
				}
				if len(line) == 0 {
					break
				}
				tag := line[0]
				if tag != ' ' && tag != '+' && tag != '-' {
					break
				}
				val := line[1:]
				if tag != '+' {
					before = append(before, val)
				}
				if tag != '-' {
					after = append(after, val)
				}
				i++
			}
			if len(before) == 0 {
				return fmt.Errorf("source patch: %s: empty context in hunk %s", relName, hdr)
			}
			locs := findLineMatches(origLines, before)
			if len(locs) != 1 {
				return fmt.Errorf("source patch: %s: hunk %s: expected 1 exact match, found %d", relName, hdr, len(locs))
			}
			pos := locs[0]
			hunks = append(hunks, patchHunk{
				start:       pos,
				end:         pos + len(before),
				replacement: after,
				header:      hdr,
			})
		}
		if len(hunks) == 0 {
			return fmt.Errorf("source patch: %s: no hunks", relName)
		}

		sort.Slice(hunks, func(a, b int) bool { return hunks[a].start < hunks[b].start })
		for j := 0; j+1 < len(hunks); j++ {
			if hunks[j].end > hunks[j+1].start {
				return fmt.Errorf("source patch: %s: overlapping hunks %s and %s", relName, hunks[j].header, hunks[j+1].header)
			}
		}

		// Reconstruct patched file from back to front so earlier indices stay valid.
		outLines := append([][]byte(nil), origLines...)
		for j := len(hunks) - 1; j >= 0; j-- {
			hk := hunks[j]
			next := make([][]byte, 0, len(outLines)-(hk.end-hk.start)+len(hk.replacement))
			next = append(next, outLines[:hk.start]...)
			next = append(next, hk.replacement...)
			next = append(next, outLines[hk.end:]...)
			outLines = next
		}

		var buf bytes.Buffer
		for _, l := range outLines {
			buf.Write(l)
		}
		edits = append(edits, pendingPatchEdit{
			targetPath: targetPath,
			data:       buf.Bytes(),
			mode:       fi.Mode().Perm(),
		})

		for i < len(lines) && !bytes.HasPrefix(lines[i], []byte("--- ")) {
			i++
		}
	}

	if len(edits) == 0 {
		return fmt.Errorf("source patch: no file headers found")
	}

	for _, e := range edits {
		mode := e.mode
		if mode == 0 {
			mode = 0o644
		}
		if err := h.AtomicWriteFile(e.targetPath, e.data, mode); err != nil {
			return fmt.Errorf("source patch: write %s: %w", e.targetPath, err)
		}
	}
	return nil
}

func splitKeepEnds(data []byte) [][]byte {
	if len(data) == 0 {
		return nil
	}
	var out [][]byte
	start := 0
	for i := 0; i < len(data); i++ {
		if data[i] == '\n' {
			out = append(out, data[start:i+1])
			start = i + 1
		}
	}
	if start < len(data) {
		out = append(out, data[start:])
	}
	return out
}

func safeRelPath(p string) bool {
	if p == "" || strings.HasPrefix(p, "/") || strings.Contains(p, "\\") {
		return false
	}
	for _, part := range strings.Split(p, "/") {
		if part == "" || part == "." || part == ".." {
			return false
		}
	}
	return true
}

func findLineMatches(haystack, needle [][]byte) []int {
	if len(needle) == 0 || len(needle) > len(haystack) {
		return nil
	}
	var matches []int
	limit := len(haystack) - len(needle)
	for i := 0; i <= limit; i++ {
		ok := true
		for j := 0; j < len(needle); j++ {
			if !bytes.Equal(haystack[i+j], needle[j]) {
				ok = false
				break
			}
		}
		if ok {
			matches = append(matches, i)
		}
	}
	return matches
}
