// SPDX-License-Identifier: MIT

package elfpatch

import (
	"bytes"
	"debug/elf"
	"encoding/binary"
	"fmt"
)

const schedSiteOffset = 17

var (
	schedulerCode620 = []byte{
		0x66, 0x83, 0x3a, 0x0e, 0x0f, 0x85, 0x3f, 0x01, 0x00, 0x00, 0xf6, 0x87, 0xd8, 0x56, 0x00, 0x00,
		0x10, 0x0f, 0x85, 0xd2, 0x00, 0x00, 0x00,
	}
	schedulerMask620 = []byte{
		0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00,
		0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00,
	}
	schedulerNew620 = []byte{0x90, 0x90, 0x90, 0x90, 0x90, 0x90}

	// Narrow scheduler disable-block argument setup:
	// mov $1,%r8d; mov $1,%ecx; mov %r13,%rdi; mov %rax,%rsi; mov $0xd334df00,%edx; mov <slot>(%rax),%rax
	narrowSchedArgs = []byte{
		0x41, 0xb8, 1, 0, 0, 0,
		0xb9, 1, 0, 0, 0,
		0x4c, 0x89, 0xef,
		0x48, 0x89, 0xc6,
		0xba, 0, 0xdf, 0x34, 0xd3,
		0x48, 0x8b, 0x80,
	}

	writerLeaSig = []byte{0x8d, 0x88, 0x94, 0, 0, 0}
	writerMovSig = []byte{0x41, 0xb8, 0x0b, 0, 0, 0}
)

func schedulerWidth(p []byte) int {
	if len(p) < schedSiteOffset+2 {
		return 0
	}
	if !bytes.Equal(p[0:6], schedulerCode620[0:6]) || p[10] != 0xf6 || p[11] != 0x87 || p[16] != 0x10 {
		return 0
	}
	if len(p) >= len(schedulerCode620) {
		patched := p[schedSiteOffset] == 0x90
		matched := true
		for i := schedSiteOffset; i < len(schedulerCode620); i++ {
			if patched {
				if p[i] != schedulerNew620[i-schedSiteOffset] {
					matched = false
					break
				}
			} else {
				if (p[i]^schedulerCode620[i])&schedulerMask620[i] != 0 {
					matched = false
					break
				}
			}
		}
		if matched {
			return len(schedulerNew620)
		}
	}
	if p[schedSiteOffset] == 0x75 || (p[schedSiteOffset] == 0x90 && p[schedSiteOffset+1] == 0x90) {
		return 2
	}
	return 0
}

func verifySchedulerWriter(obj *relocObj, slot uint32) error {
	var found uint32
	for _, rel := range obj.textRelas {
		if rel.typ != elf.R_X86_64_32S || rel.addend != 0 || rel.offset < 7 || rel.offset+4 > uint64(len(obj.text)) {
			continue
		}
		if !bytes.Equal(obj.text[rel.offset-7:rel.offset-4], []byte{0x48, 0xc7, 0x87}) {
			continue
		}
		if binary.LittleEndian.Uint32(obj.text[rel.offset-4:rel.offset]) != slot {
			continue
		}
		if rel.sym == 0 || int(rel.sym) >= len(obj.syms) {
			continue
		}
		w := obj.syms[rel.sym]
		if w.typ != elf.STT_FUNC || int(w.shndx) != obj.textIdx {
			continue
		}
		wr, _, err := obj.symbolBytes(w)
		if err != nil {
			continue
		}
		if !bytes.Contains(wr, writerLeaSig) || !bytes.Contains(wr, writerMovSig) {
			continue
		}
		if found != 0 && found != w.index {
			return fmt.Errorf("more than one scheduler writer is stored at the callback's slot")
		}
		found = w.index
	}
	if found == 0 {
		return fmt.Errorf("installer does not store a scheduler writer at the callback's slot")
	}
	return nil
}

func verifyNarrowScheduler(obj *relocObj, cb objSym, cbBytes []byte, i int) error {
	if binary.LittleEndian.Uint32(cbBytes[i+6:i+10]) != 0xaf {
		return fmt.Errorf("conditional control-flow mismatch")
	}
	if cbBytes[i+17] == 0x75 && cbBytes[i+18] != 0x76 {
		return fmt.Errorf("unsupported JNE displacement")
	}
	anchor := 0
	ac := 0
	for j := i + 19; j+39 <= len(cbBytes) && j <= i+0xc0; j++ {
		if bytes.Equal(cbBytes[j:j+len(narrowSchedArgs)], narrowSchedArgs) && cbBytes[j+29] == 0xe8 && cbBytes[j+34] == 0xe9 {
			anchor = j
			ac++
		}
	}
	if ac != 1 || anchor < 5 || anchor-5 != i+19+0x76 || cbBytes[anchor-5] != 0xe8 {
		return fmt.Errorf("disable block instruction/branch anchors mismatch")
	}
	jmpDisp := int32(binary.LittleEndian.Uint32(cbBytes[anchor+35 : anchor+39]))
	if int64(anchor+39)+int64(jmpDisp) != int64(i+19) {
		return fmt.Errorf("disable block does not return to fallthrough")
	}
	slot := binary.LittleEndian.Uint32(cbBytes[anchor+25 : anchor+29])

	rel, err := obj.relocAt(cb.value + uint64(anchor) - 4)
	if err != nil || rel.typ != elf.R_X86_64_PC32 || rel.addend != -4 || rel.sym == 0 || int(rel.sym) >= len(obj.syms) {
		return fmt.Errorf("getter relocation/function mismatch")
	}
	get := obj.syms[rel.sym]
	if get.typ != elf.STT_FUNC || int(get.shndx) != obj.textIdx {
		return fmt.Errorf("getter relocation/function mismatch")
	}
	if _, _, err := obj.symbolBytes(get); err != nil {
		return fmt.Errorf("getter relocation/function mismatch")
	}

	rel, err = obj.relocAt(cb.value + uint64(anchor) + 30)
	if err != nil || rel.typ != elf.R_X86_64_PC32 || rel.addend != -4 || rel.symName != "__x86_indirect_thunk_rax" {
		return fmt.Errorf("indirect thunk relocation mismatch")
	}
	return verifySchedulerWriter(obj, slot)
}

func locateScheduler(obj *relocObj) (*PatchSite, error) {
	sig := 0
	width := 0
	count := 0
	for i := 0; i+schedSiteOffset+2 <= len(obj.text); i++ {
		if obj.text[i] != 0x66 {
			continue
		}
		if w := schedulerWidth(obj.text[i:]); w > 0 {
			sig = i
			width = w
			count++
		}
	}
	if count != 1 {
		return nil, fmt.Errorf("patch site not found or ambiguous (open and GSP objects are not supported)")
	}
	cb, ok := obj.functionAt(uint64(sig))
	if !ok {
		return nil, fmt.Errorf("the patch site is not inside a function")
	}
	cbBytes, _, err := obj.symbolBytes(cb)
	if err != nil {
		return nil, fmt.Errorf("the patch site is not inside a function")
	}
	relOff := int(uint64(sig) - cb.value)
	if relOff < 0 || relOff >= len(cbBytes) || len(cbBytes)-relOff < schedSiteOffset+2 {
		return nil, fmt.Errorf("signature outside expected callback")
	}
	patched := cbBytes[relOff+schedSiteOffset] == 0x90
	if width == 2 {
		if err := verifyNarrowScheduler(obj, cb, cbBytes, relOff); err != nil {
			return nil, err
		}
	} else if patched && verifyNarrowScheduler(obj, cb, cbBytes, relOff) == nil {
		// A narrow edit may be followed by NOP padding; its independent anchors settle the width.
		width = 2
	}
	if len(cbBytes)-relOff < schedSiteOffset+width {
		return nil, fmt.Errorf("signature outside expected callback")
	}

	siteTextOff := uint64(sig + schedSiteOffset)
	for _, rel := range obj.textRelas {
		if rel.offset < siteTextOff+uint64(width) && rel.offset+8 > siteTextOff {
			return nil, fmt.Errorf("relocation overlaps patch bytes")
		}
	}

	oldBytes := append([]byte(nil), obj.text[siteTextOff:siteTextOff+uint64(width)]...)
	newBytes := bytes.Repeat([]byte{0x90}, width)
	return &PatchSite{
		Name:          "scheduler",
		FileOffset:    obj.textOff + siteTextOff,
		TextOffset:    siteTextOff,
		Width:         width,
		Function:      cb.name,
		Patched:       patched,
		OldBytes:      oldBytes,
		NewBytes:      newBytes,
		funcOffset:    uint64(relOff + schedSiteOffset),
		hasFuncOffset: true,
	}, nil
}

func inspectScheduler(data []byte) (*PatchSite, error) {
	obj, err := openTextObj(data, false)
	if err != nil {
		return nil, err
	}
	return locateScheduler(obj)
}

// RevertScheduler verifies that patched differs from stock solely at the
// located scheduler patch site (with patched in output state and stock in
// unpatched state) and returns a clean copy of stock.
func RevertScheduler(patched, stock []byte) ([]byte, error) {
	a, err := inspectScheduler(patched)
	if err != nil {
		return nil, err
	}
	b, err := inspectScheduler(stock)
	if err != nil {
		return nil, err
	}
	if !a.Patched || b.Patched || len(patched) != len(stock) || a.FileOffset != b.FileOffset || a.Width != b.Width {
		return nil, fmt.Errorf("revert requires matching patched and stock objects")
	}
	if !bytes.Equal(patched[:a.FileOffset], stock[:a.FileOffset]) ||
		!bytes.Equal(patched[a.FileOffset+uint64(a.Width):], stock[a.FileOffset+uint64(a.Width):]) {
		return nil, fmt.Errorf("objects differ outside the exact scheduler patch")
	}
	return append([]byte(nil), stock...), nil
}
