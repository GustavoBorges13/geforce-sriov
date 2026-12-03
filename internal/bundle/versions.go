package bundle

import (
	"fmt"
	"strconv"
	"strings"

	"github.com/noon-at-cgn/geforce-sriov/internal/devices"
)

// Release describes a known NVIDIA vGPU software release and its companion
// Linux/Windows guest and public open-gpu-kernel-modules source versions.
//
// This table is informational and provides default companion tags when only
// a host driver version is known. It is never a gate: any minor version in an
// admitted major (or any future major with --force) is accepted.
type Release struct {
	Name         string // e.g. "21.1", "19.5"
	Host         string // vGPU host KVM driver version (e.g. "620.70.04")
	LinuxGuest   string // Linux guest / companion driver version (e.g. "620.73.04")
	PublicSource string // open-gpu-kernel-modules tag (e.g. "620.73.04")
	WindowsGuest string // Windows guest driver version (e.g. "621.40")
	Recommended  bool
}

var knownReleases = []Release{
	{
		Name:         "21.1",
		Host:         "620.70.04",
		LinuxGuest:   "620.73.04",
		PublicSource: "620.73.04",
		WindowsGuest: "621.40",
		Recommended:  true,
	},
	{
		Name:         "19.5",
		Host:         "580.159.01",
		LinuxGuest:   "580.159.03",
		PublicSource: "580.159.03",
		WindowsGuest: "582.53",
		Recommended:  false,
	},
}

// KnownReleases returns a copy of the known NVIDIA vGPU software release table
// (newest recommended release first).
func KnownReleases() []Release {
	out := make([]Release, len(knownReleases))
	copy(out, knownReleases)
	return out
}

// RecommendedRelease returns the current recommended NVIDIA vGPU release (21.1).
func RecommendedRelease() Release {
	for _, r := range knownReleases {
		if r.Recommended {
			return r
		}
	}
	return knownReleases[0]
}

// ReleaseForHost returns the known Release matching an exact host driver version.
func ReleaseForHost(hostVer string) (Release, bool) {
	for _, r := range knownReleases {
		if r.Host == hostVer {
			return r, true
		}
	}
	return Release{}, false
}

// ReleaseForMajor returns the known Release for a specific host driver major
// (e.g. 620 -> 21.1, 580 -> 19.5). Returns false if no known release matches.
func ReleaseForMajor(major int) (Release, bool) {
	for _, r := range knownReleases {
		if devices.VersionMajor(r.Host) == major {
			return r, true
		}
	}
	return Release{}, false
}

// OpenGPUKernelModulesURL returns the GitHub tarball URL for an
// NVIDIA/open-gpu-kernel-modules tag.
func OpenGPUKernelModulesURL(tag string) string {
	return fmt.Sprintf("https://github.com/NVIDIA/open-gpu-kernel-modules/archive/refs/tags/%s.tar.gz", tag)
}

// ResolveNVKMSVersion determines the open-gpu-kernel-modules version tag that
// matches hostVer (and optional linuxGuestVer).
//
// B1 invariant: NEVER falls back to an unrelated release row (e.g. never returns
// 580.159.03 for a 620 host or vice versa). Returns an error if hostVer has no
// valid major or if linuxGuestVer belongs to a different major.
func ResolveNVKMSVersion(hostVer, linuxGuestVer string) (string, error) {
	hostMajor := devices.VersionMajor(hostVer)
	if hostMajor == 0 {
		return "", fmt.Errorf("cannot resolve NVKMS source version: invalid host driver version %q", hostVer)
	}

	if linuxGuestVer != "" {
		guestMajor := devices.VersionMajor(linuxGuestVer)
		if guestMajor == 0 {
			return "", fmt.Errorf("invalid Linux guest driver version %q", linuxGuestVer)
		}
		if guestMajor != hostMajor {
			return "", fmt.Errorf("Linux guest driver %s (major %d) does not match host driver %s (major %d)",
				linuxGuestVer, guestMajor, hostVer, hostMajor)
		}
		return linuxGuestVer, nil
	}

	if rel, ok := ReleaseForHost(hostVer); ok && rel.PublicSource != "" {
		return rel.PublicSource, nil
	}
	if rel, ok := ReleaseForMajor(hostMajor); ok && rel.PublicSource != "" {
		return rel.PublicSource, nil
	}

	// Future major (e.g. --force R630+) without explicit linuxGuestVer:
	// stay strictly on the host version rather than crossing majors.
	return hostVer, nil
}

// ResolveNVKMSURL returns the matching NVIDIA/open-gpu-kernel-modules tarball
// URL for hostVer and optional linuxGuestVer.
//
// B1 invariant: always matches target host major; never falls back to rows[0].
func ResolveNVKMSURL(hostVer, linuxGuestVer string) (string, error) {
	tag, err := ResolveNVKMSVersion(hostVer, linuxGuestVer)
	if err != nil {
		return "", err
	}
	return OpenGPUKernelModulesURL(tag), nil
}

// CompareVersions compares dotted numeric NVIDIA driver versions (e.g.
// "620.70.04" > "580.159.01"). Returns -1, 0, or +1.
func CompareVersions(a, b string) int {
	pa := strings.Split(a, ".")
	pb := strings.Split(b, ".")
	n := len(pa)
	if len(pb) > n {
		n = len(pb)
	}
	for i := 0; i < n; i++ {
		var va, vb int
		if i < len(pa) {
			va, _ = strconv.Atoi(pa[i])
		}
		if i < len(pb) {
			vb, _ = strconv.Atoi(pb[i])
		}
		if va < vb {
			return -1
		}
		if va > vb {
			return 1
		}
	}
	return 0
}
