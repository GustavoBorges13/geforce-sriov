package devices

import (
	"fmt"
	"strings"
)

// BDF represents a canonical PCI function address "dddd:bb:ss.f".
type BDF struct {
	Domain uint32
	Bus    uint8
	Slot   uint8
	Func   uint8
}

func hexVal(c byte, allowUpper bool) (uint32, bool) {
	switch {
	case c >= '0' && c <= '9':
		return uint32(c - '0'), true
	case c >= 'a' && c <= 'f':
		return uint32(c-'a') + 10, true
	case allowUpper && c >= 'A' && c <= 'F':
		return uint32(c-'A') + 10, true
	default:
		return 0, false
	}
}

func parseHexFixed(s string, n int, allowUpper bool) (uint32, bool) {
	if len(s) != n {
		return 0, false
	}
	var v uint32
	for i := 0; i < n; i++ {
		d, ok := hexVal(s[i], allowUpper)
		if !ok {
			return 0, false
		}
		v = v*16 + d
	}
	return v, true
}

func parseDomain(s string, allowUpper bool) (uint32, bool) {
	if len(s) < 4 || len(s) > 8 {
		return 0, false
	}
	if len(s) > 4 && s[0] == '0' {
		return 0, false
	}
	v, ok := parseHexFixed(s, len(s), allowUpper)
	if !ok || v > PCIDomainMax {
		return 0, false
	}
	return v, true
}

func parseBDFInternal(s string, allowShort, allowUpper bool) (BDF, error) {
	var dom uint32
	rest := s

	if strings.Count(s, ":") == 2 {
		domStr, after, _ := strings.Cut(s, ":")
		d, ok := parseDomain(domStr, allowUpper)
		if !ok {
			return BDF{}, fmt.Errorf("invalid PCI domain in %q", s)
		}
		dom = d
		rest = after
	} else if allowShort && strings.Count(s, ":") == 1 {
		dom = 0
	} else {
		return BDF{}, fmt.Errorf("invalid PCI address %q (expected dddd:bb:ss.f)", s)
	}

	busStr, devFnStr, ok := strings.Cut(rest, ":")
	if !ok {
		return BDF{}, fmt.Errorf("invalid PCI address %q", s)
	}
	slotStr, fnStr, ok := strings.Cut(devFnStr, ".")
	if !ok {
		return BDF{}, fmt.Errorf("invalid PCI address %q", s)
	}

	bus, ok := parseHexFixed(busStr, 2, allowUpper)
	if !ok {
		return BDF{}, fmt.Errorf("invalid PCI bus in %q", s)
	}
	slot, ok := parseHexFixed(slotStr, 2, allowUpper)
	if !ok || slot > 0x1f {
		return BDF{}, fmt.Errorf("invalid PCI slot in %q", s)
	}
	fn, ok := parseHexFixed(fnStr, 1, allowUpper)
	if !ok || fn > 7 {
		return BDF{}, fmt.Errorf("invalid PCI function in %q", s)
	}
	return BDF{
		Domain: dom,
		Bus:    uint8(bus),
		Slot:   uint8(slot),
		Func:   uint8(fn),
	}, nil
}

// ParseBDF parses a PCI address in canonical ("0000:03:00.0", "10000:03:00.0"),
// uppercase ("0000:0A:00.0"), or short ("03:00.0") form and normalizes it.
func ParseBDF(s string) (BDF, error) {
	return parseBDFInternal(s, true, true)
}

// ParseStrictBDF parses a strictly canonical lowercase PCI address matching
// Linux sysfs / gs_devices.h (no short form, no uppercase).
func ParseStrictBDF(s string) (BDF, error) {
	return parseBDFInternal(s, false, false)
}

// ParsePF parses a PCI address (accepting uppercase and short form) and
// requires Function == 0 (a physical function).
func ParsePF(s string) (BDF, error) {
	b, err := ParseBDF(s)
	if err != nil {
		return BDF{}, err
	}
	if b.Func != 0 {
		return BDF{}, fmt.Errorf("PCI address %q is not function 0 (physical function required)", s)
	}
	return b, nil
}

// String formats the canonical lowercase PCI address ("%04x:%02x:%02x.%d").
func (b BDF) String() string {
	return fmt.Sprintf("%04x:%02x:%02x.%d", b.Domain, b.Bus, b.Slot, b.Func)
}

// BusString formats "%04x:%02x" as used in /sys/class/pci_bus.
func (b BDF) BusString() string {
	return fmt.Sprintf("%04x:%02x", b.Domain, b.Bus)
}

// DevFn returns the PCI devfn byte (Slot<<3 | Func).
func (b BDF) DevFn() uint8 {
	return (b.Slot << 3) | (b.Func & 7)
}

// EnvSuffix formats "0000_03_00_0" for GEFORCE_SRIOV_SUBSYSTEM_<suffix>.
func (b BDF) EnvSuffix() string {
	return fmt.Sprintf("%04x_%02x_%02x_%x", b.Domain, b.Bus, b.Slot, b.Func)
}

// Compare orders two BDFs deterministically for sorting.
func (b BDF) Compare(other BDF) int {
	if b.Domain != other.Domain {
		if b.Domain < other.Domain {
			return -1
		}
		return 1
	}
	if b.Bus != other.Bus {
		if b.Bus < other.Bus {
			return -1
		}
		return 1
	}
	if b.Slot != other.Slot {
		if b.Slot < other.Slot {
			return -1
		}
		return 1
	}
	if b.Func != other.Func {
		if b.Func < other.Func {
			return -1
		}
		return 1
	}
	return 0
}

// FnMask tracks occupied PCI functions (0..255) on a bus or slot.
type FnMask [ARIFns / 64]uint64

// Set marks function fn as occupied.
func (m *FnMask) Set(fn int) {
	if fn >= 0 && fn < ARIFns {
		m[fn/64] |= 1 << uint(fn%64)
	}
}

// Test reports whether function fn is marked occupied.
func (m FnMask) Test(fn int) bool {
	if fn < 0 || fn >= ARIFns {
		return false
	}
	return (m[fn/64]>>uint(fn%64))&1 != 0
}

// Text formats the occupied functions below fns as "0, 8-9" or "none",
// matching gs_fn_mask_text() in include/gs_devices.h.
func (m FnMask) Text(fns int) string {
	if fns > ARIFns {
		fns = ARIFns
	}
	var parts []string
	for fn := 0; fn < fns; {
		if !m.Test(fn) {
			fn++
			continue
		}
		last := fn
		for last+1 < fns && m.Test(last+1) {
			last++
		}
		if last > fn {
			parts = append(parts, fmt.Sprintf("%d-%d", fn, last))
		} else {
			parts = append(parts, fmt.Sprintf("%d", fn))
		}
		fn = last + 1
	}
	if len(parts) == 0 {
		return "none"
	}
	return strings.Join(parts, ", ")
}

// VFGeometry reports the result of checking SR-IOV VF placement on a slot/bus.
type VFGeometry uint8

const (
	GeomOK VFGeometry = iota
	GeomOffsetZero
	GeomStrideZero
	GeomBeyondSlot
	GeomCollision
	GeomNumVFsMismatch
)

func (g VFGeometry) String() string {
	switch g {
	case GeomOK:
		return "every VF on its own free function 1-7 of the PF's slot"
	case GeomOffsetZero:
		return "first VF offset 0 puts VF0 on the PF itself"
	case GeomStrideZero:
		return "VF stride 0 puts every VF on one function"
	case GeomBeyondSlot:
		return "a VF would land beyond the last function the card decodes (function 7 of the PF's slot without ARI; a function past it may answer as the PF or its audio function)"
	case GeomCollision:
		return "a VF would land on a function another device already uses"
	case GeomNumVFsMismatch:
		return "NumVFs does not read back the value the kernel wrote"
	default:
		return "unknown"
	}
}

// VFCeiling mirrors gs_vf_ceiling() in include/gs_devices.h.
func VFCeiling(d Device, raw uint16) int {
	c := int(raw)
	if c == 1 && d.Generation == GenAda {
		c = DefaultVFs
	}
	g := d.Generation.VFCeiling()
	if c < g {
		return c
	}
	return g
}

// VFLimit mirrors gs_vf_limit() in include/gs_devices.h.
func VFLimit(d Device, raw uint16, vfs int) int {
	ceiling := VFCeiling(d, raw)
	if vfs < ceiling {
		return vfs
	}
	return ceiling
}

// VFRaise mirrors gs_vf_raise() in include/gs_devices.h: raises a non-zero raw
// TotalVFs up to vfs without ever lowering it.
func VFRaise(raw, vfs int) int {
	if raw > 0 && raw < vfs {
		return vfs
	}
	return raw
}

// CheckVFGeometry mirrors gs_vf_geometry_check_fns() in include/gs_devices.h.
func CheckVFGeometry(numVFs, offset, stride int, occupied FnMask, fns int) VFGeometry {
	if numVFs <= 0 {
		return GeomOK
	}
	if offset <= 0 {
		return GeomOffsetZero
	}
	if numVFs > 1 && stride <= 0 {
		return GeomStrideZero
	}
	if fns <= 0 || offset > fns-1 || (numVFs > 1 && stride > (fns-1-offset)/(numVFs-1)) {
		return GeomBeyondSlot
	}
	for i, fn := 0, offset; i < numVFs; i, fn = i+1, fn+stride {
		if occupied.Test(fn) {
			return GeomCollision
		}
	}
	return GeomOK
}

// MaxGeometryVFs returns the largest VF count in 0..capLimit that satisfies
// CheckVFGeometry for the given offset, stride, occupied mask, and decoded function count.
func MaxGeometryVFs(offset, stride int, occupied FnMask, fns, capLimit int) int {
	if capLimit <= 0 {
		return 0
	}
	if capLimit > VFsMax {
		capLimit = VFsMax
	}
	best := 0
	for n := 1; n <= capLimit; n++ {
		if CheckVFGeometry(n, offset, stride, occupied, fns) != GeomOK {
			break
		}
		best = n
	}
	return best
}
