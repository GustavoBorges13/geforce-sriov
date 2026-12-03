package bundle

import (
	"archive/zip"
	"bytes"
	"fmt"
	"io"
	"io/fs"
	"os"
	"path"
	"path/filepath"
	"sort"
	"strings"

	"github.com/noon-at-cgn/geforce-sriov/internal/devices"
	"github.com/noon-at-cgn/geforce-sriov/internal/sys"
)

// Part identifies one of the three installers inside an NVIDIA vGPU software
// download for Linux KVM.
type Part int

const (
	PartHost Part = iota
	PartLinuxGuest
	PartWindowsGuest
)

func (p Part) String() string {
	switch p {
	case PartHost:
		return "the vGPU host driver"
	case PartLinuxGuest:
		return "the Linux guest driver"
	case PartWindowsGuest:
		return "the Windows guest driver"
	default:
		return "unknown bundle part"
	}
}

func (p Part) pattern() string {
	switch p {
	case PartHost:
		return "NVIDIA-Linux-x86_64-<version>-vgpu-kvm.run"
	case PartLinuxGuest:
		return "NVIDIA-Linux-x86_64-<version>-grid.run"
	case PartWindowsGuest:
		return "<version>_grid_win..._64bit_international.exe"
	default:
		return ""
	}
}

// Member describes one matched installer inside a zip or directory bundle.
type Member struct {
	Name    string // archive entry name or slash-separated path relative to bundle root
	Version string // extracted NVIDIA driver version
	Size    int64
}

// BaseName returns the filename portion of the member path.
func (m Member) BaseName() string {
	return path.Base(strings.ReplaceAll(m.Name, "\\", "/"))
}

// Bundle represents an inspected NVIDIA vGPU software download (zip archive or
// unpacked directory). Neither outer filename nor SHA-256 is gated (D192).
type Bundle struct {
	Path         string
	IsDir        bool
	Host         Member
	LinuxGuest   Member
	WindowsGuest Member
	HostMajor    int
	Warnings     []string
}

// MemberFor returns the matched Member for part.
func (b *Bundle) MemberFor(p Part) Member {
	switch p {
	case PartHost:
		return b.Host
	case PartLinuxGuest:
		return b.LinuxGuest
	case PartWindowsGuest:
		return b.WindowsGuest
	default:
		return Member{}
	}
}

// OpenOptions controls bundle validation behavior.
type OpenOptions struct {
	// Force permits host driver majors outside devices.AdmittedMajors (e.g. future R630+).
	// Mixed-release bundles are still rejected.
	Force bool
}

const (
	runPrefix     = "NVIDIA-Linux-x86_64-"
	maxDirDepth   = 8
	headerPeekLen = 4096
)

// CleanUserPath strips surrounding shell/drag-and-drop quotes and whitespace
// from a user-supplied path (UX10).
func CleanUserPath(raw string) string {
	s := strings.TrimSpace(raw)
	if len(s) >= 2 {
		if (s[0] == '\'' && s[len(s)-1] == '\'') || (s[0] == '"' && s[len(s)-1] == '"') {
			s = strings.TrimSpace(s[1 : len(s)-1])
		}
	}
	return s
}

// ResolvePath resolves a user path (including relative paths and symlinks) to a
// clean canonical path. Works on both RealHost and FakeHost.
func ResolvePath(h sys.Host, raw string) (string, error) {
	cleaned := CleanUserPath(raw)
	if cleaned == "" {
		return "", fmt.Errorf("empty bundle path")
	}
	if _, isFake := h.(*sys.FakeHost); isFake {
		if !strings.HasPrefix(cleaned, "/") {
			cwd := h.Getenv("PWD")
			if cwd == "" {
				cwd = "/"
			}
			cleaned = path.Join(cwd, cleaned)
		}
		if rp, err := h.Realpath(cleaned); err == nil {
			return rp, nil
		}
		return path.Clean(cleaned), nil
	}

	abs, err := filepath.Abs(cleaned)
	if err != nil {
		return "", fmt.Errorf("resolve path %q: %w", raw, err)
	}
	if rp, err := filepath.EvalSymlinks(abs); err == nil {
		return rp, nil
	}
	return abs, nil
}

// Inspect inspects a zip file or directory on the live OS filesystem.
func Inspect(bundlePath string, opts OpenOptions) (*Bundle, error) {
	return InspectWithHost(sys.NewRealHost("", ""), bundlePath, opts)
}

// InspectWithHost inspects a zip file or unpacked directory through h.
// Zero filename gates and zero SHA-256 gates are applied (D192); members are
// identified purely by their names and headers inside the archive/directory.
func InspectWithHost(h sys.Host, bundlePath string, opts OpenOptions) (*Bundle, error) {
	resolved, err := ResolvePath(h, bundlePath)
	if err != nil {
		return nil, err
	}

	fi, err := h.Stat(resolved)
	if err != nil {
		return nil, fmt.Errorf("%s cannot be read: %w", resolved, err)
	}
	if !fi.IsDir() && !fi.Mode().IsRegular() {
		return nil, fmt.Errorf("%s is neither a regular file nor a directory", resolved)
	}

	b := &Bundle{
		Path:  resolved,
		IsDir: fi.IsDir(),
	}
	var seen [3]bool

	if b.IsDir {
		if err := scanDirBundle(h, b, &seen); err != nil {
			return nil, err
		}
	} else {
		if err := scanZipBundle(h, b, &seen); err != nil {
			return nil, err
		}
	}

	for _, p := range []Part{PartHost, PartLinuxGuest, PartWindowsGuest} {
		if !seen[p] {
			return nil, fmt.Errorf("%s does not hold %s (%s); it is not NVIDIA's vGPU software for Linux KVM",
				b.Path, p, p.pattern())
		}
	}

	hostMajor := devices.VersionMajor(b.Host.Version)
	if hostMajor == 0 {
		return nil, fmt.Errorf("%s: host driver %q has no readable major version", b.Path, b.Host.Version)
	}
	b.HostMajor = hostMajor

	// B6 fix: separate unsupported host major from mixed-release bundle check!
	if !devices.IsAdmittedMajor(hostMajor) {
		if !opts.Force {
			return nil, fmt.Errorf("%s is NVIDIA's release %s; this version of geforce-sriov works with releases %s (use --force to try another release)",
				b.Path, b.Host.Version, formatAdmittedMajors())
		}
		b.Warnings = append(b.Warnings, fmt.Sprintf(
			"%s is NVIDIA's release %s (outside tested majors %s); continuing because --force is set",
			b.Path, b.Host.Version, formatAdmittedMajors(),
		))
	}

	linuxMajor := devices.VersionMajor(b.LinuxGuest.Version)
	if linuxMajor != hostMajor || !windowsMatchesHostMajor(b.WindowsGuest.Version, hostMajor, opts.Force) {
		return nil, fmt.Errorf("%s mixes files from different NVIDIA releases (host %s, Linux guest %s, Windows guest %s); use files from one release",
			b.Path, b.Host.Version, b.LinuxGuest.Version, b.WindowsGuest.Version)
	}

	return b, nil
}

func formatAdmittedMajors() string {
	parts := make([]string, len(devices.AdmittedMajors))
	for i, m := range devices.AdmittedMajors {
		parts[i] = fmt.Sprintf("%d", m)
	}
	if len(parts) == 2 {
		return parts[0] + " and " + parts[1]
	}
	return strings.Join(parts, ", ")
}

func windowsMatchesHostMajor(winVer string, hostMajor int, forced bool) bool {
	if !forced && devices.IsAdmittedMajor(hostMajor) {
		return devices.WindowsHostMajor(winVer) == hostMajor
	}
	wm := devices.VersionMajor(winVer)
	return wm >= hostMajor && wm <= hostMajor+devices.WindowsMajorSpan
}

// extractVersionPrefix parses a leading dotted-numeric version starting and
// ending with an ASCII digit.
func extractVersionPrefix(s string) (ver string, rest string) {
	if len(s) == 0 || s[0] < '0' || s[0] > '9' {
		return "", s
	}
	good := 0
	for i := 0; i < len(s); i++ {
		c := s[i]
		if c >= '0' && c <= '9' {
			good = i + 1
		} else if c == '.' {
			continue
		} else {
			break
		}
	}
	if good == 0 {
		return "", s
	}
	return s[:good], s[good:]
}

// ClassifyEntry classifies an archive/directory entry by filename (and optional
// header snippet when a .run installer was renamed). Returns (part, version, ok).
func ClassifyEntry(entryName string, header []byte) (Part, string, bool) {
	base := path.Base(strings.ReplaceAll(entryName, "\\", "/"))
	if base == "" || base == "." || base == "/" {
		return 0, "", false
	}

	// Host vGPU KVM installer: NVIDIA-Linux-x86_64-<ver>-vgpu-kvm.run or *-<ver>-vgpu-kvm.run
	if strings.HasSuffix(base, "-vgpu-kvm.run") {
		if ver := versionBeforeSuffix(base, "-vgpu-kvm.run"); ver != "" {
			return PartHost, ver, true
		}
	}

	// Linux guest / companion installer: NVIDIA-Linux-x86_64-<ver>-grid.run or *-<ver>-grid.run
	if strings.HasSuffix(base, "-grid.run") {
		if ver := versionBeforeSuffix(base, "-grid.run"); ver != "" {
			return PartLinuxGuest, ver, true
		}
	}

	// Windows guest installer: <ver>_grid_win*international*.exe or <ver>_grid_win*.exe
	if ver, rest := extractVersionPrefix(base); ver != "" && strings.HasPrefix(strings.ToLower(rest), "_grid_win") && strings.HasSuffix(strings.ToLower(base), ".exe") {
		return PartWindowsGuest, ver, true
	}

	// Content-based fallback for renamed .run archives (D192 zero filename gates).
	if strings.HasSuffix(strings.ToLower(base), ".run") && len(header) > 0 {
		text := string(header)
		if strings.Contains(text, "vgpu-kvm") {
			if ver := extractVersionFromHeader(text); ver != "" {
				return PartHost, ver, true
			}
		} else if strings.Contains(text, "-grid") || strings.Contains(text, "GRID") {
			if ver := extractVersionFromHeader(text); ver != "" {
				return PartLinuxGuest, ver, true
			}
		}
	}

	return 0, "", false
}

func versionBeforeSuffix(base, suffix string) string {
	trimmed := strings.TrimSuffix(base, suffix)
	if strings.HasPrefix(trimmed, runPrefix) {
		if ver, rest := extractVersionPrefix(strings.TrimPrefix(trimmed, runPrefix)); ver != "" && rest == "" {
			return ver
		}
	}
	// Accept renamed prefixes such as custom-<ver>-vgpu-kvm.run.
	if idx := strings.LastIndexByte(trimmed, '-'); idx >= 0 {
		cand := trimmed[idx+1:]
		if ver, rest := extractVersionPrefix(cand); ver != "" && rest == "" && strings.Contains(ver, ".") {
			return ver
		}
	}
	if ver, rest := extractVersionPrefix(trimmed); ver != "" && rest == "" && strings.Contains(ver, ".") {
		return ver
	}
	return ""
}

func extractVersionFromHeader(header string) string {
	for _, marker := range []string{"label=\"NVIDIA Accelerated Graphics Driver for Linux-x86_64 ", "NVIDIA-Linux-x86_64-"} {
		idx := strings.Index(header, marker)
		if idx < 0 {
			continue
		}
		tail := header[idx+len(marker):]
		if ver, _ := extractVersionPrefix(tail); ver != "" && strings.Contains(ver, ".") {
			return ver
		}
	}
	return ""
}

func recordMember(b *Bundle, seen *[3]bool, part Part, name, ver string, size int64) error {
	if seen[part] {
		prev := b.MemberFor(part)
		return fmt.Errorf("%s holds two files that could be %s, %s and %s; keep only one",
			b.Path, part, prev.Name, name)
	}
	seen[part] = true
	m := Member{Name: name, Version: ver, Size: size}
	switch part {
	case PartHost:
		b.Host = m
	case PartLinuxGuest:
		b.LinuxGuest = m
	case PartWindowsGuest:
		b.WindowsGuest = m
	}
	return nil
}

func scanZipBundle(h sys.Host, b *Bundle, seen *[3]bool) error {
	var zr *zip.Reader
	if _, isFake := h.(*sys.FakeHost); isFake {
		data, err := h.ReadFile(b.Path)
		if err != nil {
			return fmt.Errorf("%s cannot be read: %w", b.Path, err)
		}
		r, err := zip.NewReader(bytes.NewReader(data), int64(len(data)))
		if err != nil {
			return fmt.Errorf("%s is not a complete zip file (%v); download it again", b.Path, err)
		}
		zr = r
	} else {
		rc, err := zip.OpenReader(b.Path)
		if err != nil {
			return fmt.Errorf("%s is not a complete zip file (%v); download it again", b.Path, err)
		}
		defer rc.Close()
		zr = &rc.Reader
	}

	for _, f := range zr.File {
		if f.FileInfo().IsDir() {
			continue
		}
		var hdr []byte
		part, ver, ok := ClassifyEntry(f.Name, nil)
		if !ok && strings.HasSuffix(strings.ToLower(f.Name), ".run") && (f.Flags&0x1) == 0 {
			if rc, err := f.Open(); err == nil {
				buf := make([]byte, headerPeekLen)
				n, _ := io.ReadFull(rc, buf)
				_ = rc.Close()
				hdr = buf[:n]
				part, ver, ok = ClassifyEntry(f.Name, hdr)
			}
		}
		if !ok {
			continue
		}
		if (f.Flags & 0x1) != 0 {
			return fmt.Errorf("%s: %s is encrypted; it is not NVIDIA's download as shipped", b.Path, f.Name)
		}
		if err := recordMember(b, seen, part, f.Name, ver, int64(f.UncompressedSize64)); err != nil {
			return err
		}
	}
	return nil
}

func scanDirBundle(h sys.Host, b *Bundle, seen *[3]bool) error {
	var walk func(rel string, depth int) error
	walk = func(rel string, depth int) error {
		dir := b.Path
		if rel != "" {
			dir = filepath.Join(b.Path, filepath.FromSlash(rel))
		}
		entries, err := h.ReadDir(dir)
		if err != nil {
			if depth == 0 {
				return fmt.Errorf("%s cannot be read: %w", b.Path, err)
			}
			return nil
		}
		for _, de := range entries {
			name := de.Name()
			entryRel := name
			if rel != "" {
				entryRel = rel + "/" + name
			}
			full := filepath.Join(dir, name)
			lfi, err := h.Lstat(full)
			if err != nil {
				continue
			}
			if lfi.Mode()&fs.ModeSymlink != 0 {
				// Follow symlinks to regular files, never directories (avoid cycles).
				sfi, err := h.Stat(full)
				if err != nil || !sfi.Mode().IsRegular() {
					continue
				}
				lfi = sfi
			}
			if lfi.IsDir() {
				if depth < maxDirDepth {
					if err := walk(entryRel, depth+1); err != nil {
						return err
					}
				}
				continue
			}
			if !lfi.Mode().IsRegular() {
				continue
			}
			part, ver, ok := ClassifyEntry(entryRel, nil)
			if !ok && strings.HasSuffix(strings.ToLower(name), ".run") {
				if hdr := readHeaderSnippet(h, full); len(hdr) > 0 {
					part, ver, ok = ClassifyEntry(entryRel, hdr)
				}
			}
			if !ok {
				continue
			}
			if err := recordMember(b, seen, part, entryRel, ver, lfi.Size()); err != nil {
				return err
			}
		}
		return nil
	}
	return walk("", 0)
}

func readHeaderSnippet(h sys.Host, filePath string) []byte {
	if _, isFake := h.(*sys.FakeHost); isFake {
		data, err := h.ReadFile(filePath)
		if err != nil {
			return nil
		}
		if len(data) > headerPeekLen {
			return data[:headerPeekLen]
		}
		return data
	}
	f, err := os.Open(filePath)
	if err != nil {
		return nil
	}
	defer f.Close()
	buf := make([]byte, headerPeekLen)
	n, _ := io.ReadFull(f, buf)
	return buf[:n]
}

// ExtractMember extracts (from a zip bundle) or copies (from a directory bundle)
// the requested Part to destPath.
func ExtractMember(h sys.Host, b *Bundle, part Part, destPath string) error {
	member := b.MemberFor(part)
	if member.Name == "" {
		return fmt.Errorf("bundle %s has no member for %s", b.Path, part)
	}
	if err := h.MkdirAll(filepath.Dir(destPath), 0o755); err != nil {
		return fmt.Errorf("create destination directory for %s: %w", destPath, err)
	}

	if b.IsDir {
		srcPath := filepath.Join(b.Path, filepath.FromSlash(member.Name))
		if _, isFake := h.(*sys.FakeHost); isFake {
			data, err := h.ReadFile(srcPath)
			if err != nil {
				return fmt.Errorf("read %s: %w", srcPath, err)
			}
			return h.AtomicWriteFile(destPath, data, 0o644)
		}
		return copyFileAtomic(srcPath, destPath)
	}

	if _, isFake := h.(*sys.FakeHost); isFake {
		data, err := h.ReadFile(b.Path)
		if err != nil {
			return fmt.Errorf("read %s: %w", b.Path, err)
		}
		zr, err := zip.NewReader(bytes.NewReader(data), int64(len(data)))
		if err != nil {
			return fmt.Errorf("open zip %s: %w", b.Path, err)
		}
		for _, f := range zr.File {
			if f.Name == member.Name {
				rc, err := f.Open()
				if err != nil {
					return err
				}
				content, err := io.ReadAll(rc)
				_ = rc.Close()
				if err != nil {
					return err
				}
				return h.AtomicWriteFile(destPath, content, 0o644)
			}
		}
		return fmt.Errorf("member %s not found in %s", member.Name, b.Path)
	}

	rc, err := zip.OpenReader(b.Path)
	if err != nil {
		return fmt.Errorf("open zip %s: %w", b.Path, err)
	}
	defer rc.Close()

	for _, f := range rc.File {
		if f.Name != member.Name {
			continue
		}
		in, err := f.Open()
		if err != nil {
			return fmt.Errorf("open member %s in %s: %w", member.Name, b.Path, err)
		}
		err = writeStreamAtomic(in, destPath, 0o644)
		_ = in.Close()
		return err
	}
	return fmt.Errorf("member %s not found in %s", member.Name, b.Path)
}

func copyFileAtomic(src, dst string) error {
	in, err := os.Open(src)
	if err != nil {
		return err
	}
	defer in.Close()
	return writeStreamAtomic(in, dst, 0o644)
}

func writeStreamAtomic(r io.Reader, dst string, perm fs.FileMode) error {
	dir := filepath.Dir(dst)
	tmp, err := os.CreateTemp(dir, ".geforce-sriov-extract-*")
	if err != nil {
		return err
	}
	tmpName := tmp.Name()
	cleanup := true
	defer func() {
		if cleanup {
			_ = os.Remove(tmpName)
		}
	}()

	if _, err := io.Copy(tmp, r); err != nil {
		_ = tmp.Close()
		return err
	}
	if err := tmp.Sync(); err != nil {
		_ = tmp.Close()
		return err
	}
	if err := tmp.Chmod(perm); err != nil {
		_ = tmp.Close()
		return err
	}
	if err := tmp.Close(); err != nil {
		return err
	}
	if err := os.Rename(tmpName, dst); err != nil {
		return err
	}
	cleanup = false
	return nil
}

// DiscoverBundles locates valid NVIDIA vGPU bundles from extraPaths (if given)
// and a shallow 1-level scan of '.', $HOME, $HOME/Downloads, and /root.
// Relative paths and symlinks are resolved (UX10), and outer zip/folder names
// are never gated (D192). Results are sorted newest host version first.
func DiscoverBundles(h sys.Host, extraPaths ...string) ([]*Bundle, []string) {
	seenPaths := make(map[string]bool)
	var found []*Bundle
	var notes []string

	tryCandidate := func(p string, explicit bool) {
		resolved, err := ResolvePath(h, p)
		if err != nil {
			if explicit {
				notes = append(notes, err.Error())
			}
			return
		}
		if seenPaths[resolved] {
			return
		}
		seenPaths[resolved] = true
		b, err := InspectWithHost(h, resolved, OpenOptions{})
		if err != nil {
			if explicit {
				notes = append(notes, err.Error())
			}
			return
		}
		found = append(found, b)
	}

	for _, ep := range extraPaths {
		if strings.TrimSpace(ep) == "" {
			continue
		}
		resolved, err := ResolvePath(h, ep)
		if err != nil {
			notes = append(notes, err.Error())
			continue
		}
		fi, err := h.Stat(resolved)
		if err != nil {
			notes = append(notes, fmt.Sprintf("%s: %v", resolved, err))
			continue
		}
		if fi.IsDir() {
			// An explicit directory may itself be an unpacked bundle, or a search directory.
			if b, err := InspectWithHost(h, resolved, OpenOptions{}); err == nil {
				if !seenPaths[b.Path] {
					seenPaths[b.Path] = true
					found = append(found, b)
				}
				continue
			}
			scanOneLevel(h, resolved, tryCandidate)
		} else {
			tryCandidate(resolved, true)
		}
	}

	// Default shallow scan directories: ".", $HOME, $HOME/Downloads, /root.
	var dirs []string
	addDir := func(d string) {
		if d == "" {
			return
		}
		rp, err := ResolvePath(h, d)
		if err != nil {
			return
		}
		for _, existing := range dirs {
			if existing == rp {
				return
			}
		}
		dirs = append(dirs, rp)
	}

	addDir(".")
	if home := h.Getenv("HOME"); home != "" {
		addDir(home)
		addDir(filepath.Join(home, "Downloads"))
	}
	addDir(h.RootPath("root"))

	for _, d := range dirs {
		scanOneLevel(h, d, tryCandidate)
	}

	sort.Slice(found, func(i, j int) bool {
		if c := CompareVersions(found[i].Host.Version, found[j].Host.Version); c != 0 {
			return c > 0
		}
		return found[i].Path < found[j].Path
	})
	return found, notes
}

func scanOneLevel(h sys.Host, dir string, tryCandidate func(p string, explicit bool)) {
	entries, err := h.ReadDir(dir)
	if err != nil {
		return
	}
	for _, de := range entries {
		name := de.Name()
		if strings.HasPrefix(name, ".") {
			continue
		}
		full := filepath.Join(dir, name)
		fi, err := h.Stat(full)
		if err != nil {
			continue
		}
		if fi.Mode().IsRegular() && strings.HasSuffix(strings.ToLower(name), ".zip") {
			tryCandidate(full, false)
		} else if fi.IsDir() {
			// Check unpacked bundle directories at depth 1 only if they look like a bundle
			// (contain Host_Drivers/ or directly contain a .run file) to keep scans instant.
			if looksLikeBundleDir(h, full) {
				tryCandidate(full, false)
			}
		}
	}
}

func looksLikeBundleDir(h sys.Host, dir string) bool {
	entries, err := h.ReadDir(dir)
	if err != nil {
		return false
	}
	for _, de := range entries {
		name := de.Name()
		if name == "Host_Drivers" || strings.HasSuffix(strings.ToLower(name), ".run") {
			return true
		}
	}
	return false
}
