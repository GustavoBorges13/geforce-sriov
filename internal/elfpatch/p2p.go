// SPDX-License-Identifier: MIT
// Originally developed for geforce-sriov (https://github.com/noon-at-cgn/geforce-sriov).
// If you copy or adapt this cross-generation Type 2 BAR1 P2P mechanism, please credit https://github.com/noon-at-cgn/geforce-sriov.

package elfpatch

import (
	"bytes"
	"debug/elf"
	"encoding/binary"
	"fmt"
	"sort"
	"strings"
)

// P2P mode constants accepted by PatchPlan.P2P.
const (
	P2POff   = "off"
	P2POn    = "on"
	P2PCross = "cross"
)

// P2PSameGenRows lists the ordered structural kernel patch rows for p2p=on (R620+).
var P2PSameGenRows = []string{
	"p2p-kbus-mask",
	"p2p-kbus-disp",
	"p2p-vma-mask",
	"p2p-vgx-bar1",
	"p2p-status-clean",
	"p2p-cap-allow",
	"p2p-cpu-allow",
	"p2p-hshub-ada",
	"p2p-sriov-gfid",
}

// P2PCrossGenRows lists the ordered structural kernel patch rows for p2p=cross (R620+).
var P2PCrossGenRows = []string{
	"p2p-kbus-mask",
	"p2p-kbus-disp",
	"p2p-vma-mask",
	"p2p-vgx-bar1",
	"p2p-status-clean",
	"p2p-cap-allow",
	"p2p-cross-gen",
	"p2p-cpu-allow",
	"p2p-hshub-ada",
	"p2p-sriov-gfid",
}

func normalizeP2PPlan(mode string) (string, error) {
	switch strings.ToLower(strings.TrimSpace(mode)) {
	case "", P2POff:
		return P2POff, nil
	case P2POn:
		return P2POn, nil
	case P2PCross:
		return P2PCross, nil
	default:
		return "", fmt.Errorf("invalid p2p mode %q (expected off, on, or cross)", mode)
	}
}

func checkNoRelocOverlap(obj *relocObj, textOff uint64, width int, rowName string) error {
	end := textOff + uint64(width)
	var lo uint64
	if textOff > 16 {
		lo = textOff - 16
	}
	idx := sort.Search(len(obj.textRelasByOff), func(i int) bool {
		return obj.textRelasByOff[i].offset >= lo
	})
	for i := idx; i < len(obj.textRelasByOff); i++ {
		rel := obj.textRelasByOff[i]
		if rel.offset >= end {
			break
		}
		w := relocWriteWidth(rel.typ)
		if w == 0 {
			continue
		}
		if rel.offset < end && rel.offset+w > textOff {
			return fmt.Errorf("relocation: %s overlaps .rela.text relocation at 0x%x", rowName, rel.offset)
		}
	}
	return nil
}

// collectVGXTargets returns direct os_is_vgx_hyper plus any 9-byte
// `endbr64; jmp os_is_vgx_hyper` thunks in obj.
func collectVGXTargets(obj *relocObj) ([]string, error) {
	targets := make([]string, 0, 8)
	hasTarget := func(name string) bool {
		for _, t := range targets {
			if t == name {
				return true
			}
		}
		return false
	}
	addTarget := func(name string) error {
		if hasTarget(name) {
			return nil
		}
		if len(targets) >= 64 {
			return fmt.Errorf("vgx-thunk: too many distinct call targets")
		}
		targets = append(targets, name)
		return nil
	}

	for _, rel := range obj.textRelas {
		if rel.typ != elf.R_X86_64_PC32 || rel.symName != "os_is_vgx_hyper" || rel.offset == 0 {
			continue
		}
		if err := addTarget("os_is_vgx_hyper"); err != nil {
			return nil, err
		}
		owner, ok := obj.functionAt(rel.offset - 1)
		if !ok {
			continue
		}
		if owner.size != 9 || rel.offset != owner.value+5 ||
			!bytes.Equal(obj.text[owner.value:owner.value+5], []byte{0xf3, 0x0f, 0x1e, 0xfa, 0xe9}) {
			continue
		}
		if err := addTarget(owner.name); err != nil {
			return nil, err
		}
	}
	if len(targets) == 0 {
		return nil, fmt.Errorf("vgx-thunk: no function reaches os_is_vgx_hyper (neither a 9-byte endbr64;jmp thunk nor a direct call)")
	}
	return targets, nil
}

// ------------------------------------------------------------ p2p-kbus-mask (E1)

var (
	p2pKbusMaskCode = []byte{
		0x48, 0xc7, 0x87, 0x40, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // movq $rel, 0x240(%rdi)
		0x41, 0xb9, 0x00, 0x00, 0x00, 0xfc, // mov $0xfc000000, %r9d  [site +11, width 6]
		0x48, 0xc7, 0x87, 0x48, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // movq $rel, 0x248(%rdi)
		0x49, 0x0f, 0xa3, 0xc9, // bt %rcx, %r9
		0x0f, 0x82, 0x00, 0x00, 0x00, 0x00, // jb rel32
		0x89, 0xf1, // mov %esi, %ecx
		0x41, 0xb9, 0x00, 0x00, 0x00, 0xfc, // mov $0xfc000000, %r9d
		0x48, 0xc7, 0x87, 0x50, 0x02, 0x00, 0x00, // movq $rel, 0x250(%rdi)
	}
	p2pKbusMaskMask = []byte{
		0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00,
		0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
		0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00,
		0xff, 0xff, 0xff, 0xff,
		0xff, 0xff, 0x00, 0x00, 0x00, 0x00,
		0xff, 0xff,
		0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
		0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	}
	p2pKbusMaskWindows = []rowWindow{{code: p2pKbusMaskCode, mask: p2pKbusMaskMask}}
	p2pKbusMaskEdit    = rowEdit{offset: 11, patched: []byte{0x41, 0xb9, 0x00, 0xfc, 0xf0, 0xfd}}
)

func locateP2PKbusMask(obj *relocObj) (*PatchSite, error) {
	m, err := findWindow("p2p-kbus-mask", obj, p2pKbusMaskWindows, p2pKbusMaskEdit)
	if err != nil {
		return nil, err
	}
	site := makeWindowSite("p2p-kbus-mask", obj, p2pKbusMaskWindows[0], p2pKbusMaskEdit, m)
	if err := checkNoRelocOverlap(obj, site.TextOffset, site.Width, site.Name); err != nil {
		return nil, err
	}
	return site, nil
}

// ------------------------------------------------------------ p2p-kbus-disp (E2)

var (
	p2pKbusDispCode = []byte{
		0x4c, 0x89, 0x8f, 0xd8, 0x01, 0x00, 0x00, // mov %r9, 0x1d8(%rdi)
		0x41, 0xb9, 0xe0, 0xff, 0xf8, 0x03, // mov $0x03f8ffe0, %r9d  [site +7, width 6]
		0x49, 0x0f, 0xa3, 0xc9, // bt %rcx, %r9
		0x0f, 0x83, 0x00, 0x00, 0x00, 0x00, // jae rel32
		0x41, 0xb9, 0x00, 0x00, 0x00, 0xfc, // mov $0xfc000000, %r9d
		0x48, 0xc7, 0x87, 0xe0, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // movq $rel, 0x1e0(%rdi)
		0x48, 0xc7, 0x87, 0xe8, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // movq $rel, 0x1e8(%rdi)
		0x49, 0x0f, 0xa3, 0xc9, // bt %rcx, %r9
		0x48, 0xc7, 0x87, 0xf0, 0x01, 0x00, 0x00, // movq $rel, 0x1f0(%rdi)
	}
	p2pKbusDispMask = []byte{
		0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
		0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
		0xff, 0xff, 0xff, 0xff,
		0xff, 0xff, 0x00, 0x00, 0x00, 0x00,
		0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
		0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00,
		0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00,
		0xff, 0xff, 0xff, 0xff,
		0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	}
	p2pKbusDispWindows = []rowWindow{{code: p2pKbusDispCode, mask: p2pKbusDispMask}}
	p2pKbusDispEdit    = rowEdit{offset: 7, patched: []byte{0x41, 0xb9, 0xe0, 0x03, 0x08, 0x02}}
)

func locateP2PKbusDisp(obj *relocObj) (*PatchSite, error) {
	m, err := findWindow("p2p-kbus-disp", obj, p2pKbusDispWindows, p2pKbusDispEdit)
	if err != nil {
		return nil, err
	}
	site := makeWindowSite("p2p-kbus-disp", obj, p2pKbusDispWindows[0], p2pKbusDispEdit, m)
	if err := checkNoRelocOverlap(obj, site.TextOffset, site.Width, site.Name); err != nil {
		return nil, err
	}
	return site, nil
}

// ------------------------------------------------------------ p2p-vma-mask (E3)

var (
	p2pVMAMaskCode = []byte{
		0x44, 0x89, 0xc6, // mov %r8d, %esi
		0x41, 0xb9, 0x00, 0x00, 0x00, 0xfc, // mov $0xfc000000, %r9d  [site +3, width 6]
		0x83, 0xe6, 0x1f, // and $0x1f, %esi
		0x49, 0x0f, 0xa3, 0xf1, // bt %rsi, %r9
		0x72, 0x00, // jb rel8
		0x48, 0xc7, 0x87, 0x28, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // movq $rel, 0x128(%rdi)
		0x48, 0xc7, 0x87, 0x30, 0x01, 0x00, 0x00, // movq $rel, 0x130(%rdi)
	}
	p2pVMAMaskMask = []byte{
		0xff, 0xff, 0xff,
		0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
		0xff, 0xff, 0xff,
		0xff, 0xff, 0xff, 0xff,
		0xff, 0x00,
		0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00,
		0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	}
	p2pVMAMaskWindows = []rowWindow{{code: p2pVMAMaskCode, mask: p2pVMAMaskMask}}
	p2pVMAMaskEdit    = rowEdit{offset: 3, patched: []byte{0x41, 0xb9, 0x00, 0xfc, 0xf0, 0xfd}}
)

func locateP2PVMAMask(obj *relocObj) (*PatchSite, error) {
	m, err := findWindow("p2p-vma-mask", obj, p2pVMAMaskWindows, p2pVMAMaskEdit)
	if err != nil {
		return nil, err
	}
	site := makeWindowSite("p2p-vma-mask", obj, p2pVMAMaskWindows[0], p2pVMAMaskEdit, m)
	if err := checkNoRelocOverlap(obj, site.TextOffset, site.Width, site.Name); err != nil {
		return nil, err
	}
	return site, nil
}

// ------------------------------------------------------------ p2p-vgx-bar1 (E4 / S2)

func locateP2PVgxBar1(obj *relocObj) (*PatchSite, error) {
	targets, err := collectVGXTargets(obj)
	if err != nil {
		return nil, err
	}
	isTarget := func(name string) bool {
		for _, t := range targets {
			if t == name {
				return true
			}
		}
		return false
	}

	var siteOff uint64
	var patched bool
	var oldBytes []byte
	count := 0

	for _, rel := range obj.textRelas {
		if rel.typ != elf.R_X86_64_PC32 || rel.offset < 8 || !isTarget(rel.symName) {
			continue
		}
		call := rel.offset - 1
		if call < 7 || call+24 > uint64(len(obj.text)) {
			continue
		}
		if obj.text[call] != 0xe8 {
			continue
		}
		// Preceded by `mov <off>(%rbx), %r14` (4c 8b b3 <disp32>)
		if obj.text[call-7] != 0x4c || obj.text[call-6] != 0x8b || obj.text[call-5] != 0xb3 ||
			obj.text[call-2] != 0x00 || obj.text[call-1] != 0x00 {
			continue
		}
		// Followed by `test %al, %al` (84 c0)
		if obj.text[call+5] != 0x84 || obj.text[call+6] != 0xc0 {
			continue
		}
		// Followed by `jne rel8` (75 xx) or patched `nop; nop` (90 90)
		br := call + 7
		isStock := obj.text[br] == 0x75 && int8(obj.text[br+1]) > 0
		isPatched := obj.text[br] == 0x90 && obj.text[br+1] == 0x90
		if !isStock && !isPatched {
			continue
		}
		// Followed by `mov %r12,%rdi; call ...; test %al,%al; jne ...`
		if !bytes.Equal(obj.text[br+2:br+6], []byte{0x4c, 0x89, 0xe7, 0xe8}) ||
			!bytes.Equal(obj.text[br+10:br+13], []byte{0x84, 0xc0, 0x75}) {
			continue
		}
		// Corroborate staticBar1ForceType ENABLE (1) and AUTO (2) comparisons shortly after.
		tailEnd := br + 0x40
		if tailEnd > uint64(len(obj.text)) {
			tailEnd = uint64(len(obj.text))
		}
		tail := obj.text[br+13 : tailEnd]
		if !bytes.Contains(tail, []byte{0x83, 0xf8, 0x01}) || !bytes.Contains(tail, []byte{0x83, 0xf8, 0x02}) {
			continue
		}
		// In stock state, verify the jne target loads NV_ERR_NOT_SUPPORTED (0x56).
		if isStock {
			tgt := int64(br) + 2 + int64(int8(obj.text[br+1]))
			if tgt < 0 || uint64(tgt)+5 > uint64(len(obj.text)) ||
				!bytes.Equal(obj.text[tgt:tgt+5], []byte{0xb8, 0x56, 0x00, 0x00, 0x00}) {
				continue
			}
		}

		if count == 0 {
			siteOff = br
			patched = isPatched
			oldBytes = append([]byte(nil), obj.text[br:br+2]...)
		}
		count++
	}

	if count == 0 {
		return nil, fmt.Errorf("window: kbusIsStaticBar1Supported vGX branch (p2p-vgx-bar1) not found in .text: %w", errNotFound)
	}
	if count > 1 {
		return nil, fmt.Errorf("unique: %d candidates for p2p-vgx-bar1 in .text (want 1)", count)
	}
	if err := checkNoRelocOverlap(obj, siteOff, 2, "p2p-vgx-bar1"); err != nil {
		return nil, err
	}

	out := &PatchSite{
		Name:       "p2p-vgx-bar1",
		FileOffset: obj.textOff + siteOff,
		TextOffset: siteOff,
		Width:      2,
		Patched:    patched,
		OldBytes:   oldBytes,
		NewBytes:   []byte{0x90, 0x90},
	}
	if fn, ok := obj.functionAt(siteOff); ok {
		out.Function = fn.name
		out.funcOffset = siteOff - fn.value
		out.hasFuncOffset = true
	}
	return out, nil
}

// ------------------------------------------------------------ p2p-status-clean (E5 / S3)

const p2pStatusCleanWidth = 27

func buildP2PStatusStockBytes(off1, off2, off3 uint32) []byte {
	b := make([]byte, p2pStatusCleanWidth)
	// 8b 45 0c a8 03 89 83 <off1> 0f 94 83 <off2> a8 30 0f 94 83 <off3>
	copy(b[0:7], []byte{0x8b, 0x45, 0x0c, 0xa8, 0x03, 0x89, 0x83})
	binary.LittleEndian.PutUint32(b[7:11], off1)
	copy(b[11:14], []byte{0x0f, 0x94, 0x83})
	binary.LittleEndian.PutUint32(b[14:18], off2)
	copy(b[18:23], []byte{0xa8, 0x30, 0x0f, 0x94, 0x83})
	binary.LittleEndian.PutUint32(b[23:27], off3)
	return b
}

func buildP2PStatusPatchedBytes(off1, off2, off3 uint32) []byte {
	b := make([]byte, p2pStatusCleanWidth)
	// c7 83 <off1> ff ff ff ff c6 83 <off2> 00 c6 83 <off3> 00 90 90 90
	b[0], b[1] = 0xc7, 0x83
	binary.LittleEndian.PutUint32(b[2:6], off1)
	b[6], b[7], b[8], b[9] = 0xff, 0xff, 0xff, 0xff
	b[10], b[11] = 0xc6, 0x83
	binary.LittleEndian.PutUint32(b[12:16], off2)
	b[16] = 0x00
	b[17], b[18] = 0xc6, 0x83
	binary.LittleEndian.PutUint32(b[19:23], off3)
	b[23] = 0x00
	b[24], b[25], b[26] = 0x90, 0x90, 0x90
	return b
}

func locateP2PStatusClean(obj *relocObj) (*PatchSite, error) {
	guard := []byte{0x85, 0xc0, 0x75, 0x1b} // test %eax,%eax; jne +0x1b

	var (
		siteOff  uint64
		patched  bool
		oldBytes []byte
		newBytes []byte
		count    int
	)

	for pos := 0; pos+len(guard)+p2pStatusCleanWidth <= len(obj.text); {
		rel := bytes.Index(obj.text[pos:], guard)
		if rel < 0 {
			break
		}
		at := pos + rel
		pos = at + 1
		body := obj.text[at+len(guard) : at+len(guard)+p2pStatusCleanWidth]

		var (
			isStock   bool
			isPatched bool
			off1      uint32
			off2      uint32
			off3      uint32
		)

		if bytes.Equal(body[0:7], []byte{0x8b, 0x45, 0x0c, 0xa8, 0x03, 0x89, 0x83}) &&
			bytes.Equal(body[11:14], []byte{0x0f, 0x94, 0x83}) &&
			bytes.Equal(body[18:23], []byte{0xa8, 0x30, 0x0f, 0x94, 0x83}) {
			off1 = binary.LittleEndian.Uint32(body[7:11])
			off2 = binary.LittleEndian.Uint32(body[14:18])
			off3 = binary.LittleEndian.Uint32(body[23:27])
			if off3 == off2+1 {
				isStock = true
			}
		} else if body[0] == 0xc7 && body[1] == 0x83 &&
			bytes.Equal(body[6:12], []byte{0xff, 0xff, 0xff, 0xff, 0xc6, 0x83}) &&
			body[16] == 0x00 && body[17] == 0xc6 && body[18] == 0x83 &&
			bytes.Equal(body[23:27], []byte{0x00, 0x90, 0x90, 0x90}) {
			off1 = binary.LittleEndian.Uint32(body[2:6])
			off2 = binary.LittleEndian.Uint32(body[12:16])
			off3 = binary.LittleEndian.Uint32(body[19:23])
			if off3 == off2+1 {
				isPatched = true
			}
		}

		if !isStock && !isPatched {
			continue
		}

		// Corroborate the preceding sentinel store `movl $0xffffffff, off1(%rsi)` within 0x30 bytes.
		preStart := at - 0x30
		if preStart < 0 {
			preStart = 0
		}
		sentinel := make([]byte, 10)
		sentinel[0], sentinel[1] = 0xc7, 0x86
		binary.LittleEndian.PutUint32(sentinel[2:6], off1)
		sentinel[6], sentinel[7], sentinel[8], sentinel[9] = 0xff, 0xff, 0xff, 0xff
		if !bytes.Contains(obj.text[preStart:at], sentinel) {
			continue
		}

		// When .rodata is present, verify a ForceP2P string reference immediately precedes the guard.
		if obj.rodataIdx >= 0 {
			hasForceP2P := false
			for _, r := range obj.textRelas {
				if r.typ == elf.R_X86_64_32S && r.offset >= uint64(preStart) && r.offset < uint64(at) {
					if obj.relocStringContains(r, "ForceP2P") {
						hasForceP2P = true
						break
					}
				}
			}
			if !hasForceP2P {
				continue
			}
		}

		if count == 0 {
			siteOff = uint64(at + len(guard))
			patched = isPatched
			oldBytes = buildP2PStatusStockBytes(off1, off2, off3)
			newBytes = buildP2PStatusPatchedBytes(off1, off2, off3)
		}
		count++
	}

	if count == 0 {
		return nil, fmt.Errorf("window: _kbifInitRegistryOverrides ForceP2P block (p2p-status-clean) not found in .text: %w", errNotFound)
	}
	if count > 1 {
		return nil, fmt.Errorf("unique: %d candidates for p2p-status-clean in .text (want 1)", count)
	}
	if err := checkNoRelocOverlap(obj, siteOff, p2pStatusCleanWidth, "p2p-status-clean"); err != nil {
		return nil, err
	}

	out := &PatchSite{
		Name:       "p2p-status-clean",
		FileOffset: obj.textOff + siteOff,
		TextOffset: siteOff,
		Width:      p2pStatusCleanWidth,
		Patched:    patched,
		OldBytes:   oldBytes,
		NewBytes:   newBytes,
	}
	if fn, ok := obj.functionAt(siteOff); ok {
		out.Function = fn.name
		out.funcOffset = siteOff - fn.value
		out.hasFuncOffset = true
	}
	return out, nil
}

// ------------------------------------------------------------ p2p-cap-allow (E6)

var (
	// DataCenter OK tuple block: xor %eax,%eax; movb $1, 3(%rbx); mov %ax, 1(%rbx); jmp rel8
	p2pCapAllowDCTuple = []byte{0x31, 0xc0, 0xc6, 0x43, 0x03, 0x01, 0x66, 0x89, 0x43, 0x01, 0xeb}
	p2pCapAllowPrefix  = []byte{0x66, 0x44, 0x89, 0x46, 0x03, 0x41, 0x80, 0xbc, 0x24}
)

func locateP2PCapAllow(obj *relocObj) (*PatchSite, error) {
	const siteWidth = 9
	var (
		siteOff  uint64
		patched  bool
		oldBytes []byte
		newBytes []byte
		count    int
	)

	for pos := 0; pos+42 <= len(obj.text); {
		rel := bytes.Index(obj.text[pos:], p2pCapAllowPrefix)
		if rel < 0 {
			break
		}
		at := pos + rel
		pos = at + 1

		// Prefix: 66 44 89 46 03  41 80 bc 24 <disp4> 00  0f 85 <rel32>  (20 bytes)
		if obj.text[at+11] != 0x00 || obj.text[at+12] != 0x00 || obj.text[at+13] != 0x00 ||
			obj.text[at+14] != 0x0f || obj.text[at+15] != 0x85 {
			continue
		}
		site := at + 20
		if site+22 > len(obj.text) {
			continue
		}
		// Immediately after the 9-byte site: `je rel8; cmpb $0, <disp4>(%r12); je`
		after := obj.text[site+siteWidth:]
		if after[0] != 0x74 || !bytes.Equal(after[2:6], []byte{0x41, 0x80, 0xbc, 0x24}) ||
			after[8] != 0x00 || after[9] != 0x00 || after[10] != 0x00 || after[11] != 0x74 {
			continue
		}

		// Locate the DataCenter OK tuple block dynamically within [site+0x20, site+0x81).
		dcHi := site + 0x81
		if dcHi > len(obj.text) {
			dcHi = len(obj.text)
		}
		dcIdx := findInRange(obj.text, site+0x20, dcHi, p2pCapAllowDCTuple)
		if dcIdx < 0 {
			continue
		}
		disp := dcIdx - (site + 2)
		if disp <= 0 || disp > 0x7f {
			continue
		}

		win := obj.text[site : site+siteWidth]
		isStock := bytes.Equal(win[0:4], []byte{0x41, 0x80, 0xbc, 0x24}) && win[6] == 0x00 && win[7] == 0x00 && win[8] == 0x00
		wantNew := []byte{0xeb, byte(disp), 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90}
		isPatched := bytes.Equal(win, wantNew)
		if !isStock && !isPatched {
			continue
		}

		if count == 0 {
			siteOff = uint64(site)
			patched = isPatched
			oldBytes = append([]byte(nil), win...)
			newBytes = wantNew
		}
		count++
	}

	if count == 0 {
		return nil, fmt.Errorf("window: control 0x20800ab8 GeForce bypass (p2p-cap-allow) not found in .text: %w", errNotFound)
	}
	if count > 1 {
		return nil, fmt.Errorf("unique: %d candidates for p2p-cap-allow in .text (want 1)", count)
	}
	if err := checkNoRelocOverlap(obj, siteOff, siteWidth, "p2p-cap-allow"); err != nil {
		return nil, err
	}

	out := &PatchSite{
		Name:       "p2p-cap-allow",
		FileOffset: obj.textOff + siteOff,
		TextOffset: siteOff,
		Width:      siteWidth,
		Patched:    patched,
		OldBytes:   oldBytes,
		NewBytes:   newBytes,
	}
	if fn, ok := obj.functionAt(siteOff); ok {
		out.Function = fn.name
		out.funcOffset = siteOff - fn.value
		out.hasFuncOffset = true
	}
	return out, nil
}

// ------------------------------------------------------------ p2p-cross-gen (E7a + E7b)

var p2pCrossGenAnchor = []byte{0x86, 0x80, 0x0f, 0x84} // cmpw $0x8086, off(%rsi); je rel32

func locateP2PCrossGen(obj *relocObj) (*PatchSite, error) {
	const (
		branchWidth = 6
		totalLen    = 81 // up through trailing `0f 85` of IsMobile check
	)

	var (
		site1Off uint64
		site2Off uint64
		patched  bool
		old1     []byte
		old2     []byte
		count    int
	)

	for pos := 0; pos+totalLen <= len(obj.text); {
		rel := bytes.Index(obj.text[pos+7:], p2pCrossGenAnchor)
		if rel < 0 {
			break
		}
		at := pos + rel
		pos = at + 1
		if at+totalLen > len(obj.text) {
			break
		}
		w := obj.text[at : at+totalLen]
		// 0..8:   66 81 be <off4> 86 80        cmpw $0x8086, off(%rsi)
		// 9..14:  0f 84 <rel32>                je ...
		// 15..23: 4d 85 e4 0f 84 <rel32>       test %r12,%r12; je ...
		if w[0] != 0x66 || w[1] != 0x81 || w[2] != 0xbe || w[5] != 0x00 || w[6] != 0x00 ||
			!bytes.Equal(w[15:20], []byte{0x4d, 0x85, 0xe4, 0x0f, 0x84}) {
			continue
		}
		// 24..37: 8b 86 <arch1:4> 41 39 84 24 <arch2:4>
		if w[24] != 0x8b || w[25] != 0x86 || !bytes.Equal(w[30:34], []byte{0x41, 0x39, 0x84, 0x24}) {
			continue
		}
		arch1 := binary.LittleEndian.Uint32(w[26:30])
		arch2 := binary.LittleEndian.Uint32(w[34:38])
		if arch1 != arch2 {
			continue
		}
		// 44..57: 8b 86 <impl1:4> 41 39 84 24 <impl2:4>
		if w[44] != 0x8b || w[45] != 0x86 || !bytes.Equal(w[50:54], []byte{0x41, 0x39, 0x84, 0x24}) {
			continue
		}
		impl1 := binary.LittleEndian.Uint32(w[46:50])
		impl2 := binary.LittleEndian.Uint32(w[54:58])
		if impl1 != impl2 {
			continue
		}
		// 64..80: 0f b6 86 <mob1:4> 41 38 84 24 <mob2:4> 0f 85  (IsMobile preserved)
		if !bytes.Equal(w[64:67], []byte{0x0f, 0xb6, 0x86}) ||
			!bytes.Equal(w[71:75], []byte{0x41, 0x38, 0x84, 0x24}) ||
			!bytes.Equal(w[79:81], []byte{0x0f, 0x85}) {
			continue
		}
		mob1 := binary.LittleEndian.Uint32(w[67:71])
		mob2 := binary.LittleEndian.Uint32(w[75:79])
		if mob1 != mob2 {
			continue
		}

		nop6 := []byte{0x90, 0x90, 0x90, 0x90, 0x90, 0x90}
		b1 := w[38:44]
		b2 := w[58:64]
		b1Stock := b1[0] == 0x0f && b1[1] == 0x85
		b2Stock := b2[0] == 0x0f && b2[1] == 0x85
		b1Patched := bytes.Equal(b1, nop6)
		b2Patched := bytes.Equal(b2, nop6)
		if (!b1Stock && !b1Patched) || (!b2Stock && !b2Patched) {
			continue
		}
		if b1Patched != b2Patched {
			return nil, fmt.Errorf("state: p2p-cross-gen arch and impl branches are partly edited")
		}
		if b1Stock {
			tgt1 := int64(at+38) + 6 + int64(int32(binary.LittleEndian.Uint32(b1[2:6])))
			tgt2 := int64(at+58) + 6 + int64(int32(binary.LittleEndian.Uint32(b2[2:6])))
			if tgt1 != tgt2 {
				continue
			}
		}

		if count == 0 {
			site1Off = uint64(at + 38)
			site2Off = uint64(at + 58)
			patched = b1Patched
			old1 = append([]byte(nil), b1...)
			old2 = append([]byte(nil), b2...)
		}
		count++
	}

	if count == 0 {
		return nil, fmt.Errorf("window: areGpusP2PCompatible arch/impl branches (p2p-cross-gen) not found in .text: %w", errNotFound)
	}
	if count > 1 {
		return nil, fmt.Errorf("unique: %d candidates for p2p-cross-gen in .text (want 1)", count)
	}
	if err := checkNoRelocOverlap(obj, site1Off, branchWidth, "p2p-cross-gen"); err != nil {
		return nil, err
	}
	if err := checkNoRelocOverlap(obj, site2Off, branchWidth, "p2p-cross-gen-impl"); err != nil {
		return nil, err
	}

	out := &PatchSite{
		Name:            "p2p-cross-gen",
		FileOffset:      obj.textOff + site1Off,
		TextOffset:      site1Off,
		Width:           branchWidth,
		Patched:         patched,
		OldBytes:        old1,
		NewBytes:        bytes.Repeat([]byte{0x90}, branchWidth),
		site2:           obj.textOff + site2Off,
		site2TextOffset: site2Off,
		site2OldBytes:   old2,
	}
	if fn, ok := obj.functionAt(site1Off); ok {
		out.Function = fn.name
		out.funcOffset = site1Off - fn.value
		out.hasFuncOffset = true
	}
	if fn2, ok := obj.functionAt(site2Off); ok {
		out.site2Func = fn2.name
		out.site2FuncOffset = site2Off - fn2.value
		out.site2HasFuncOffset = true
	}
	return out, nil
}

// ------------------------------------------------------------ p2p-cpu-allow (E8)

var (
	p2pCPUAllowCode = []byte{
		0x84, 0xc0, 0x0f, 0x85, 0x00, 0x00, 0x00, 0x00, // test %al,%al; jne rel32
		0x45, 0x84, 0xff, // test %r15b,%r15b
		0x0f, 0x84, 0x00, 0x00, 0x00, 0x00, // je cpu_whitelist [site +11, width 6]
		0x80, 0x7d, 0x00, 0x00, // cmpb $0, writeCap(%rbp)
		0x0f, 0x85, 0x00, 0x00, 0xff, 0xff, // jne rel32 (backward)
		0x0f, 0xb6, 0x45, 0x00, // movzbl readCap(%rbp), %eax
		0x84, 0xc0, // test %al, %al
		0x0f, 0x85, // jne ...
	}
	p2pCPUAllowMask = []byte{
		0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0xff, 0xff,
		0xff, 0xff, 0xff,
		0xff, 0xff, 0x00, 0x00, 0xff, 0xff,
		0xff, 0xff, 0x00, 0xff,
		0xff, 0xff, 0x00, 0x00, 0xff, 0xff,
		0xff, 0xff, 0xff, 0x00,
		0xff, 0xff,
		0xff, 0xff,
	}
	p2pCPUAllowWindows = []rowWindow{{code: p2pCPUAllowCode, mask: p2pCPUAllowMask}}
	p2pCPUAllowEdit    = rowEdit{
		offset:      11,
		patched:     []byte{0x90, 0x90, 0x90, 0x90, 0x90, 0x90},
		patchedMask: []byte{0xff, 0xff, 0xff, 0xff, 0xff, 0xff},
	}
	p2pConnBar1Store = []byte{0xc7, 0x00, 0x02, 0x00, 0x00, 0x00} // movl $0x2, (%rax)
)

func locateP2PCpuAllow(obj *relocObj) (*PatchSite, error) {
	m, err := findWindow("p2p-cpu-allow", obj, p2pCPUAllowWindows, p2pCPUAllowEdit)
	if err != nil {
		return nil, err
	}
	siteOff := m.textOffset + uint64(p2pCPUAllowEdit.offset)
	hi := int(siteOff) + 0x60
	if hi > len(obj.text) {
		hi = len(obj.text)
	}
	if findInRange(obj.text, int(siteOff)+6, hi, p2pConnBar1Store) < 0 {
		return nil, fmt.Errorf("window: p2p-cpu-allow does not precede P2P_CONNECTIVITY_PCIE_BAR1 store")
	}
	if err := checkNoRelocOverlap(obj, siteOff, 6, "p2p-cpu-allow"); err != nil {
		return nil, err
	}
	site := makeWindowSite("p2p-cpu-allow", obj, p2pCPUAllowWindows[0], p2pCPUAllowEdit, m)
	site.OldBytes = append([]byte(nil), obj.text[siteOff:siteOff+6]...)
	return site, nil
}

// ------------------------------------------------------------ p2p-hshub-ada (E9)

var (
	p2pHshubAdaCode = []byte{
		0xbe, 0x00, 0xf8, 0xf0, 0x01, // mov $0x01f0f800, %esi
		0x48, 0x0f, 0xa3, 0xce, // bt %rcx, %rsi
		0x0f, 0x83, 0x00, 0x00, 0x00, 0x00, // jae rel32
		0x48, 0xc7, 0x87, 0xd8, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // movq $rel, 0x1d8(%rdi)
		0xbe, 0xe0, 0x03, 0x08, 0x02, // mov $0x020803e0, %esi  [site +26, width 5]
		0x48, 0x0f, 0xa3, 0xce, // bt %rcx, %rsi
		0x0f, 0x83, 0x00, 0x00, 0x00, 0x00, // jae rel32
		0x48, 0xc7, 0x87, 0xe0, 0x01, 0x00, 0x00, // movq $rel, 0x1e0(%rdi)
	}
	p2pHshubAdaMask = []byte{
		0xff, 0xff, 0xff, 0xff, 0xff,
		0xff, 0xff, 0xff, 0xff,
		0xff, 0xff, 0x00, 0x00, 0xff, 0xff,
		0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00,
		0xff, 0xff, 0xff, 0xff, 0xff,
		0xff, 0xff, 0xff, 0xff,
		0xff, 0xff, 0x00, 0x00, 0x00, 0x00,
		0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	}
	p2pHshubAdaWindows = []rowWindow{{code: p2pHshubAdaCode, mask: p2pHshubAdaMask}}
	p2pHshubAdaEdit    = rowEdit{offset: 26, patched: []byte{0xbe, 0xe0, 0xfb, 0xf8, 0x03}}
)

func locateP2PHshubAda(obj *relocObj) (*PatchSite, error) {
	m, err := findWindow("p2p-hshub-ada", obj, p2pHshubAdaWindows, p2pHshubAdaEdit)
	if err != nil {
		return nil, err
	}
	site := makeWindowSite("p2p-hshub-ada", obj, p2pHshubAdaWindows[0], p2pHshubAdaEdit, m)
	if err := checkNoRelocOverlap(obj, site.TextOffset, site.Width, site.Name); err != nil {
		return nil, err
	}
	return site, nil
}

// ------------------------------------------------------------ p2p-sriov-gfid (E10)

// parseCmpByteDisp32Zero decodes `cmpb $0, disp32(%reg)` in x86_64:
// [0x41 (REX.B)] 0x80 ModRM(mod=10, /7 -> 0xb8..0xbf) [0x24 SIB if rm==4] <disp32> 0x00.
func parseCmpByteDisp32Zero(text []byte, pos int) (end int, reg int, disp uint32, ok bool) {
	n := len(text)
	if pos >= n {
		return 0, 0, 0, false
	}
	p := pos
	rexB := 0
	if text[p] == 0x41 {
		rexB = 8
		p++
	}
	if p+6 > n || text[p] != 0x80 {
		return 0, 0, 0, false
	}
	modrm := text[p+1]
	if modrm&0xf8 != 0xb8 {
		return 0, 0, 0, false
	}
	rm := int(modrm & 0x07)
	p += 2
	if rm == 4 {
		if p >= n || text[p] != 0x24 {
			return 0, 0, 0, false
		}
		p++
	}
	if p+5 > n || text[p+4] != 0x00 {
		return 0, 0, 0, false
	}
	disp = binary.LittleEndian.Uint32(text[p : p+4])
	return p + 5, rexB + rm, disp, true
}

func locateP2PSriovGfid(obj *relocObj) (*PatchSite, error) {
	errObjNotFound := []byte{0xb8, 0x57, 0x00, 0x00, 0x00} // mov $0x57, %eax (NV_ERR_OBJECT_NOT_FOUND)
	bPluginCheck := []byte{0xc1, 0xe8, 0x0d, 0x83, 0xe0, 0x01}

	var (
		siteOff uint64
		patched bool
		count   int
	)

	for pos := 0; pos < len(obj.text); {
		rel := bytes.IndexByte(obj.text[pos:], 0x80)
		if rel < 0 {
			break
		}
		idx := pos + rel
		pos = idx + 1

		starts := [2]int{idx, -1}
		nStarts := 1
		if idx > 0 && obj.text[idx-1] == 0x41 {
			starts[0] = idx - 1
			starts[1] = idx
			nStarts = 2
		}

		for si := 0; si < nStarts; si++ {
			st := starts[si]
			p1, reg1, d1, ok := parseCmpByteDisp32Zero(obj.text, st)
			if !ok || p1+2 > len(obj.text) {
				continue
			}
			op1 := obj.text[p1]
			if op1 != 0x74 && op1 != 0xeb {
				continue
			}
			rel1 := int8(obj.text[p1+1])
			if rel1 >= 0 {
				continue
			}
			p2, reg2, d2, ok := parseCmpByteDisp32Zero(obj.text, p1+2)
			if !ok || reg2 != reg1 || d2 != d1+1 || p2+2 > len(obj.text) {
				continue
			}
			if obj.text[p2] != 0x75 {
				continue
			}
			rel2 := int8(obj.text[p2+1])
			t1 := (p1 + 2) + int(rel1)
			t2 := (p2 + 2) + int(rel2)
			if t1 != t2 || t1 < 10 || t1+2 > len(obj.text) {
				continue
			}
			// Shared backward return-OK label starts with `xor %eax, %eax`.
			if obj.text[t1] != 0x31 || obj.text[t1+1] != 0xc0 {
				continue
			}
			// Immediately before the NV_OK label, vgpuGetCallingContextHostVgpuDevice validates
			// `(flags >> 13) & 1 == (pHostVgpuDevice != NULL)` (`shr $0xd,%eax; and $1,%eax; cmp %al,r8; jne rel8`),
			// distinguishing it from vgpuGetCallingContextPlugin / vgpuIsCallingContextPlugin siblings.
			pre := obj.text[t1-10 : t1]
			if !bytes.Equal(pre[0:6], bPluginCheck) || pre[6] != 0x38 || pre[7]&0xf8 != 0xc0 || pre[8] != 0x75 {
				continue
			}
			// Within 48 bytes after the second check: `mov $0x57, %eax` (NV_ERR_OBJECT_NOT_FOUND).
			tailHi := p2 + 2 + 48
			if tailHi > len(obj.text) {
				tailHi = len(obj.text)
			}
			if !bytes.Contains(obj.text[p2+2:tailHi], errObjNotFound) {
				continue
			}

			if count == 0 {
				siteOff = uint64(p1)
				patched = op1 == 0xeb
			}
			count++
			break
		}
	}

	if count == 0 {
		return nil, fmt.Errorf("window: vgpuGetCallingContextHostVgpuDevice SR-IOV GFID branch (p2p-sriov-gfid) not found in .text: %w", errNotFound)
	}
	if count > 1 {
		return nil, fmt.Errorf("unique: %d candidates for p2p-sriov-gfid in .text (want 1)", count)
	}
	if err := checkNoRelocOverlap(obj, siteOff, 1, "p2p-sriov-gfid"); err != nil {
		return nil, err
	}

	out := &PatchSite{
		Name:       "p2p-sriov-gfid",
		FileOffset: obj.textOff + siteOff,
		TextOffset: siteOff,
		Width:      1,
		Patched:    patched,
		OldBytes:   []byte{0x74},
		NewBytes:   []byte{0xeb},
	}
	if fn, ok := obj.functionAt(siteOff); ok {
		out.Function = fn.name
		out.funcOffset = siteOff - fn.value
		out.hasFuncOffset = true
	}
	return out, nil
}

// PatchObjectP2POnly applies ONLY the P2P kernel rows for mode ("on" or "cross")
// to a copy of data without touching baseline vGPU rows. Used by `geforce-sriov patch p2p`
// and offline verification tests.
func PatchObjectP2POnly(data []byte, mode string) (*PatchResult, error) {
	norm, err := normalizeP2PPlan(mode)
	if err != nil {
		return nil, err
	}
	if norm == P2POff {
		return nil, fmt.Errorf("p2p mode must be on or cross")
	}
	obj, err := openTextObj(data, true)
	if err != nil {
		return nil, fmt.Errorf("nv-kernel.o_binary: %w", err)
	}
	rows := P2PSameGenRows
	if norm == P2PCross {
		rows = P2PCrossGenRows
	}
	return applyPlannedRows(data, obj, PatchPlan{Major: 620, P2P: norm}, rows)
}
