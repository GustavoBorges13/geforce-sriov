// SPDX-License-Identifier: MIT
// Originally developed for geforce-sriov (https://github.com/noon-at-cgn/geforce-sriov).
// If you copy or adapt this vGPU plugin GR capability patcher, please credit https://github.com/noon-at-cgn/geforce-sriov.

package elfpatch

import (
	"bytes"
	"crypto/sha256"
	"debug/elf"
	"encoding/binary"
	"encoding/hex"
	"fmt"
	"strings"
)

const (
	grCapsPage         = 0x1000
	grCapsCallTrampLen = 12
	grCapsVecTrampLen  = 19
	grCapsVecWindow    = 0x100
)

// Head of the function that fills pVSI->grCapsBits, up to and including the
// opcode (0xe8) of its last call (the 23-byte copy). Struct/context disp32 and
// stack-frame imm32 bytes are wildcarded in grCapsOriginMask so the structural
// skeleton matches both R580 and R620+ point releases uniquely.
var grCapsOriginSig = []byte{
	0x55, 0xb9, 0x17, 0x00, 0x00, 0x00, 0xbe, 0x17, 0x00, 0x00, 0x00, 0x48,
	0x8d, 0x97, 0x6a, 0x0d, 0x00, 0x00, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41,
	0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x89, 0xfb, 0x48, 0x81, 0xc7,
	0x6c, 0x02, 0x01, 0x00, 0x48, 0x81, 0xec, 0xa8, 0x01, 0x00, 0x00, 0x64,
	0x48, 0x8b, 0x04, 0x25, 0x28, 0x00, 0x00, 0x00, 0x48, 0x89, 0x45, 0xc8,
	0x8b, 0x87, 0x2c, 0x0b, 0xff, 0xff, 0xc7, 0x87, 0x50, 0xbf, 0x01, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x89, 0x87, 0x5c, 0xbf, 0x01, 0x00, 0x89, 0x87,
	0x60, 0xbf, 0x01, 0x00, 0x48, 0x8b, 0x87, 0x34, 0x0b, 0xff, 0xff, 0x48,
	0x89, 0x87, 0x54, 0xbf, 0x01, 0x00, 0x48, 0x8b, 0x87, 0x24, 0x0b, 0xff,
	0xff, 0x48, 0x89, 0x87, 0x94, 0xa9, 0x01, 0x00, 0xe8,
}

// Mask for grCapsOriginSig: 0xff pins opcodes, registers, both 0x17 size
// immediates, stack canary load/store, zero immediate, and the trailing 0xe8
// call opcode; 0x00 wildcards the 10 disp32/imm32 struct offsets and the
// sub rsp, imm32 frame size.
var grCapsOriginMask = []byte{
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0xff, 0xff,
	0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0xff,
	0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00,
	0x00, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0xff,
}

// Tail of the call-shape trampoline: pop rdi ; andb $0xfb,1(%rdi) ; ret
var grCapsTrampTail = []byte{0x5f, 0x80, 0x67, 0x01, 0xfb, 0xc3}

type grCapsVecShape struct {
	load  uint32
	store uint32
}

var grCapsVecShapes = []grCapsVecShape{
	{load: 0xd68, store: 0x10264},
	{load: 0xd6a, store: 0x1026c},
}

type grCapsSeg struct {
	typ    uint32
	flags  uint32
	off    uint64
	vaddr  uint64
	filesz uint64
	memsz  uint64
	at     uint64
}

type grCapsSite struct {
	patched   bool
	site      uint64
	width     int
	oldBytes  []byte
	newBytes  []byte
	cave      uint64
	caveBytes []byte
	phdr      uint64
	newFilesz uint64
}

func readGrCapsSeg(img []byte, at uint64) grCapsSeg {
	le := binary.LittleEndian
	return grCapsSeg{
		typ:    le.Uint32(img[at : at+4]),
		flags:  le.Uint32(img[at+4 : at+8]),
		off:    le.Uint64(img[at+8 : at+16]),
		vaddr:  le.Uint64(img[at+0x10 : at+0x18]),
		filesz: le.Uint64(img[at+0x20 : at+0x28]),
		memsz:  le.Uint64(img[at+0x28 : at+0x30]),
		at:     at,
	}
}

func vecShapeBytes(s grCapsVecShape) (load [8]byte, store [7]byte, clear [7]byte) {
	le := binary.LittleEndian
	copy(load[0:4], []byte{0xf3, 0x0f, 0x6f, 0x87})
	le.PutUint32(load[4:8], s.load)
	copy(store[0:3], []byte{0x0f, 0x11, 0x87})
	le.PutUint32(store[3:7], s.store)
	copy(clear[0:2], []byte{0x80, 0xa7})
	le.PutUint32(clear[2:6], s.store+1)
	clear[6] = 0xfb
	return load, store, clear
}

func findAllBytes(img, pat []byte, maxKeep int) (hits int, at []uint64) {
	n := len(pat)
	if n == 0 || len(img) < n {
		return 0, nil
	}
	limit := len(img) - n
	first := pat[0]
	for i := 0; i <= limit; {
		rel := bytes.IndexByte(img[i:limit+1], first)
		if rel < 0 {
			break
		}
		i += rel
		if bytes.Equal(img[i:i+n], pat) {
			if len(at) < maxKeep {
				at = append(at, uint64(i))
			}
			hits++
		}
		i++
	}
	return hits, at
}

func findAllMaskedBytes(img, pat, mask []byte, maxKeep int) (hits int, at []uint64) {
	n := len(pat)
	if n == 0 || n != len(mask) || len(img) < n {
		return 0, nil
	}
	prefixLen := 0
	for prefixLen < n && mask[prefixLen] == 0xff {
		prefixLen++
	}
	limit := len(img) - n
	for i := 0; i <= limit; {
		if prefixLen > 0 {
			rel := bytes.Index(img[i:limit+prefixLen], pat[:prefixLen])
			if rel < 0 {
				break
			}
			i += rel
		}
		match := true
		for j := prefixLen; j < n; j++ {
			if mask[j] != 0 && (img[i+j]&mask[j]) != (pat[j]&mask[j]) {
				match = false
				break
			}
		}
		if match {
			if len(at) < maxKeep {
				at = append(at, uint64(i))
			}
			hits++
		}
		i++
	}
	return hits, at
}

func formatAmbiguous(what string, hits int, at []uint64) error {
	parts := make([]string, 0, len(at))
	for _, off := range at {
		parts = append(parts, fmt.Sprintf("0x%x", off))
	}
	return fmt.Errorf("sig-ambiguous:%s (%d hits at %s)", what, hits, strings.Join(parts, ","))
}

func placeGrCapsCave(img []byte, x grCapsSeg, phoff, phent, phnum, align, need uint64) (caveVA, newFilesz uint64, err error) {
	endVA := x.vaddr + x.filesz
	pageVA := (endVA + grCapsPage - 1) &^ (grCapsPage - 1)
	start := ((endVA + align - 1) / align) * align
	cave := x.off + (start - x.vaddr)
	pageOff := x.off + (pageVA - x.vaddr)

	if x.memsz != x.filesz || (x.off-x.vaddr)%grCapsPage != 0 {
		return 0, 0, fmt.Errorf("rx-segment-shape:memsz 0x%x, filesz 0x%x, offset 0x%x, vaddr 0x%x",
			x.memsz, x.filesz, x.off, x.vaddr)
	}
	if start+need > pageVA || pageOff > uint64(len(img)) {
		avail := uint64(0)
		if pageVA > start {
			avail = pageVA - start
		}
		return 0, 0, fmt.Errorf("cave-size:%d bytes of padding in the segment's last page, %d needed", avail, need)
	}
	for i := uint64(0); i < need; i++ {
		if img[cave+i] != 0 {
			return 0, 0, fmt.Errorf("cave-not-empty")
		}
	}
	for i := uint64(0); i < phnum; i++ {
		p := readGrCapsSeg(img, phoff+i*phent)
		if elf.ProgType(p.typ) == elf.PT_LOAD && p.at != x.at {
			if (p.vaddr < pageVA && p.vaddr+p.memsz > endVA) ||
				(p.off < pageOff && p.off+p.filesz > x.off+x.filesz) {
				return 0, 0, fmt.Errorf("rx-segment-shape:another PT_LOAD starts inside the page the segment would take")
			}
		}
	}
	return start, pageVA - x.vaddr, nil
}

func locateGrCapsInternal(img []byte) (*grCapsSite, error) {
	le := binary.LittleEndian
	imgLen := uint64(len(img))
	if imgLen < 0x40 || !bytes.Equal(img[0:4], []byte{0x7f, 'E', 'L', 'F'}) ||
		img[4] != byte(elf.ELFCLASS64) || img[5] != byte(elf.ELFDATA2LSB) ||
		elf.Machine(le.Uint16(img[0x12:0x14])) != elf.EM_X86_64 {
		return nil, fmt.Errorf("not-elf-x86_64")
	}
	if elf.Type(le.Uint16(img[0x10:0x12])) != elf.ET_DYN {
		return nil, fmt.Errorf("not a shared object (e_type %d): %w", le.Uint16(img[0x10:0x12]), errWrongInput)
	}
	phoff := le.Uint64(img[0x20:0x28])
	phent := uint64(le.Uint16(img[0x36:0x38]))
	phnum := uint64(le.Uint16(img[0x38:0x3a]))
	if phent < 0x38 || phoff > imgLen || phnum > (imgLen-phoff)/phent {
		return nil, fmt.Errorf("rx-segment-shape:no usable program header table")
	}

	hits, at := findAllMaskedBytes(img, grCapsOriginSig, grCapsOriginMask, 6)
	vec := hits == 0
	var (
		vload  [8]byte
		vstore [7]byte
		vclear [7]byte
		lhits  int
		lat    []uint64
	)
	if vec {
		for _, shape := range grCapsVecShapes {
			vload, vstore, vclear = vecShapeBytes(shape)
			lhits, lat = findAllBytes(img, vload[:], 6)
			if lhits > 0 {
				break
			}
		}
		if lhits > 0 {
			hits, at = findAllBytes(img, vstore[:], 6)
		}
		if lhits == 1 {
			// Check already-patched vector form: jmp rel32; nop (66 90) near load reaching vstore trampoline.
			for i := lat[0]; i+7 <= imgLen && i < lat[0]+grCapsVecWindow; i++ {
				if img[i] == 0xe9 && img[i+5] == 0x66 && img[i+6] == 0x90 {
					rel := int32(le.Uint32(img[i+1 : i+5]))
					t := int64(i) + 5 + int64(rel)
					if t >= 0 && uint64(t)+uint64(len(vstore)) <= imgLen && bytes.Equal(img[t:uint64(t)+uint64(len(vstore))], vstore[:]) {
						cur := append([]byte(nil), img[i:i+7]...)
						return &grCapsSite{
							patched:  true,
							site:     i,
							width:    7,
							oldBytes: cur,
							newBytes: append([]byte(nil), cur...),
						}, nil
					}
				}
			}
		}
	}

	if hits == 0 {
		return nil, fmt.Errorf("sig-absent:origin")
	}
	if hits > 1 {
		what := "origin"
		if vec {
			what = "origin-vector"
		}
		return nil, formatAmbiguous(what, hits, at)
	}

	var site, size uint64
	if vec {
		if lhits != 1 || lat[0] >= at[0] || at[0]-lat[0] > grCapsVecWindow {
			return nil, fmt.Errorf("sig-mislocated:origin-vector (%d loads, none once just before the store)", lhits)
		}
		site = at[0]
		size = uint64(len(vstore))
	} else {
		site = at[0] + uint64(len(grCapsOriginSig)) - 1
		size = 5
	}

	// Find the executable, non-writable PT_LOAD containing the site.
	var x grCapsSeg
	found := false
	for i := uint64(0); i < phnum; i++ {
		p := readGrCapsSeg(img, phoff+i*phent)
		if elf.ProgType(p.typ) == elf.PT_LOAD && p.off <= site && site+size <= p.off+p.filesz && p.filesz <= imgLen-p.off {
			x = p
			found = true
		}
	}
	if !found || elf.ProgFlag(x.flags)&elf.PF_X == 0 || elf.ProgFlag(x.flags)&elf.PF_W != 0 {
		return nil, fmt.Errorf("rx-segment-shape:the site is not in an executable, read-only PT_LOAD")
	}

	siteVA := x.vaddr + (site - x.off)
	out := &grCapsSite{
		site:     site,
		width:    int(size),
		phdr:     x.at,
		oldBytes: append([]byte(nil), img[site:site+size]...),
		newBytes: make([]byte, size),
	}

	var caveVA, newFilesz uint64
	var err error
	if !vec {
		rel := int32(le.Uint32(img[site+1 : site+5]))
		targetSigned := int64(siteVA) + 5 + int64(rel)
		target := uint64(targetSigned)
		if targetSigned < 0 || target < x.vaddr || target > x.vaddr+x.filesz || (x.vaddr+x.filesz)-target < grCapsCallTrampLen {
			return nil, fmt.Errorf("call-target:0x%x is outside the segment", target)
		}
		tOff := x.off + (target - x.vaddr)
		t := img[tOff : tOff+grCapsCallTrampLen]
		if t[0] == 0x57 && t[1] == 0xe8 && bytes.Equal(t[6:12], grCapsTrampTail) {
			cur := append([]byte(nil), img[site:site+5]...)
			return &grCapsSite{
				patched:  true,
				site:     site,
				width:    5,
				oldBytes: cur,
				newBytes: append([]byte(nil), cur...),
			}, nil
		}
		caveVA, newFilesz, err = placeGrCapsCave(img, x, phoff, phent, phnum, 1, grCapsCallTrampLen)
		if err != nil {
			return nil, err
		}
		caveBytes := make([]byte, grCapsCallTrampLen)
		caveBytes[0] = 0x57 // push rdi
		caveBytes[1] = 0xe8 // call helper
		le.PutUint32(caveBytes[2:6], uint32(target-(caveVA+6)))
		copy(caveBytes[6:12], grCapsTrampTail)
		out.caveBytes = caveBytes

		out.newBytes[0] = 0xe8
		le.PutUint32(out.newBytes[1:5], uint32(caveVA-(siteVA+5)))
	} else {
		caveVA, newFilesz, err = placeGrCapsCave(img, x, phoff, phent, phnum, 16, grCapsVecTrampLen)
		if err != nil {
			return nil, err
		}
		caveBytes := make([]byte, grCapsVecTrampLen)
		copy(caveBytes[0:7], vstore[:])
		copy(caveBytes[7:14], vclear[:])
		caveBytes[14] = 0xe9
		le.PutUint32(caveBytes[15:19], uint32((siteVA+7)-(caveVA+19)))
		out.caveBytes = caveBytes

		out.newBytes[0] = 0xe9
		le.PutUint32(out.newBytes[1:5], uint32(caveVA-(siteVA+5)))
		out.newBytes[5] = 0x66
		out.newBytes[6] = 0x90
	}

	out.cave = x.off + (caveVA - x.vaddr)
	out.newFilesz = newFilesz
	return out, nil
}

func writeGrCapsInternal(dst []byte, s *grCapsSite) {
	le := binary.LittleEndian
	copy(dst[s.cave:s.cave+uint64(len(s.caveBytes))], s.caveBytes)
	copy(dst[s.site:s.site+uint64(s.width)], s.newBytes)
	le.PutUint64(dst[s.phdr+0x20:s.phdr+0x28], s.newFilesz) // p_filesz
	le.PutUint64(dst[s.phdr+0x28:s.phdr+0x30], s.newFilesz) // p_memsz
}

// InspectGrCaps locates the plugin-gr-caps site in an x86_64 ET_DYN vGPU plugin
// image (supporting both call/origin and inlined-vector shapes) without mutating it.
func InspectGrCaps(data []byte) (*PatchSite, error) {
	s, err := locateGrCapsInternal(data)
	if err != nil {
		return nil, err
	}
	return &PatchSite{
		Name:       "plugin-gr-caps",
		FileOffset: s.site,
		Width:      s.width,
		Patched:    s.patched,
		OldBytes:   append([]byte(nil), s.oldBytes...),
		NewBytes:   append([]byte(nil), s.newBytes...),
	}, nil
}

// PatchGrCaps patches an R580 or R620 libnvidia-vgpu.so image in memory, writing
// the trampoline into the RX PT_LOAD page tail and extending p_filesz/p_memsz.
// If the image is already patched, it returns a copy and its SHA-256 hex digest.
func PatchGrCaps(data []byte) (patched []byte, sha256Hex string, err error) {
	s, err := locateGrCapsInternal(data)
	if err != nil {
		return nil, "", err
	}
	out := append([]byte(nil), data...)
	if !s.patched {
		writeGrCapsInternal(out, s)
	}
	sum := sha256.Sum256(out)
	return out, hex.EncodeToString(sum[:]), nil
}
