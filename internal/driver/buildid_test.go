package driver

import (
	"debug/elf"
	"encoding/binary"
	"strings"
	"testing"

	"github.com/noon-at-cgn/geforce-sriov/internal/sys"
)

// buildMinimalELFWithBuildIDNote constructs a minimal valid ELF64 little-endian
// relocatable object containing a .note.gnu.build-id section holding noteBytes.
func buildMinimalELFWithBuildIDNote(noteBytes []byte) []byte {
	le := binary.LittleEndian
	shstr := []byte("\x00.shstrtab\x00.note.gnu.build-id\x00")
	noteNameOff := uint32(1 + len(".shstrtab") + 1)

	const ehdrSize = 64
	const shdrSize = 64
	noteOff := uint64(ehdrSize)
	shstrOff := noteOff + uint64(len(noteBytes))
	if rem := shstrOff % 8; rem != 0 {
		shstrOff += 8 - rem
	}
	shOff := shstrOff + uint64(len(shstr))
	if rem := shOff % 8; rem != 0 {
		shOff += 8 - rem
	}

	buf := make([]byte, shOff+3*shdrSize)
	copy(buf[0:4], []byte{0x7f, 'E', 'L', 'F'})
	buf[elf.EI_CLASS] = byte(elf.ELFCLASS64)
	buf[elf.EI_DATA] = byte(elf.ELFDATA2LSB)
	buf[elf.EI_VERSION] = byte(elf.EV_CURRENT)
	le.PutUint16(buf[16:18], uint16(elf.ET_REL))
	le.PutUint16(buf[18:20], uint16(elf.EM_X86_64))
	le.PutUint32(buf[20:24], uint32(elf.EV_CURRENT))
	le.PutUint64(buf[40:48], shOff)
	le.PutUint16(buf[52:54], ehdrSize)
	le.PutUint16(buf[58:60], shdrSize)
	le.PutUint16(buf[60:62], 3) // null, .shstrtab, .note.gnu.build-id
	le.PutUint16(buf[62:64], 1) // shstrndx = 1

	copy(buf[noteOff:], noteBytes)
	copy(buf[shstrOff:], shstr)

	// Section 1: .shstrtab
	s1 := shOff + shdrSize
	le.PutUint32(buf[s1+0:s1+4], 1)
	le.PutUint32(buf[s1+4:s1+8], uint32(elf.SHT_STRTAB))
	le.PutUint64(buf[s1+24:s1+32], shstrOff)
	le.PutUint64(buf[s1+32:s1+40], uint64(len(shstr)))

	// Section 2: .note.gnu.build-id
	s2 := shOff + 2*shdrSize
	le.PutUint32(buf[s2+0:s2+4], noteNameOff)
	le.PutUint32(buf[s2+4:s2+8], uint32(elf.SHT_NOTE))
	le.PutUint64(buf[s2+8:s2+16], uint64(elf.SHF_ALLOC))
	le.PutUint64(buf[s2+24:s2+32], noteOff)
	le.PutUint64(buf[s2+32:s2+40], uint64(len(noteBytes)))
	le.PutUint64(buf[s2+48:s2+56], 4)

	return buf
}

func TestParseELFBuildIDNoteAndReadLiveModuleBuildID(t *testing.T) {
	// Real Linux /sys/module/nvidia/notes/.note.gnu.build-id raw ELF note bytes:
	// namesz=4, descsz=20, type=3 (NT_GNU_BUILD_ID), name="GNU\0", 20-byte SHA-1 desc.
	rawNote := []byte{
		0x04, 0x00, 0x00, 0x00,
		0x14, 0x00, 0x00, 0x00,
		0x03, 0x00, 0x00, 0x00,
		0x47, 0x4e, 0x55, 0x00,
		0x32, 0x49, 0x17, 0xee, 0xe9, 0xd1, 0x9d, 0x11, 0x38, 0x18,
		0x78, 0x9a, 0xa1, 0x6c, 0x6e, 0x85, 0x79, 0x9b, 0x6d, 0x25,
	}
	const wantID = "324917eee9d19d113818789aa16c6e85799b6d25"

	if got := ParseELFBuildIDNote(rawNote); got != wantID {
		t.Fatalf("ParseELFBuildIDNote(raw ELF note) = %q, want %q", got, wantID)
	}
	if got := ParseELFBuildIDNote([]byte(strings.ToUpper(wantID) + "\n")); got != wantID {
		t.Fatalf("ParseELFBuildIDNote(plain hex fallback) = %q, want %q", got, wantID)
	}
	if got := ParseELFBuildIDNote([]byte{0x04, 0x00, 0x00, 0x00, 0x14, 0x00}); got != "" {
		t.Fatalf("ParseELFBuildIDNote(truncated binary) = %q, want empty", got)
	}
	if got := ParseELFBuildIDNote([]byte("not-hex\n")); got != "" {
		t.Fatalf("ParseELFBuildIDNote(non-hex) = %q, want empty", got)
	}

	// Leading unrelated ELF note followed by NT_GNU_BUILD_ID note.
	multiNote := append([]byte{
		0x04, 0x00, 0x00, 0x00, // namesz=4
		0x04, 0x00, 0x00, 0x00, // descsz=4
		0x01, 0x00, 0x00, 0x00, // type=1 (not GNU build-id)
		0x46, 0x4f, 0x4f, 0x00, // "FOO\0"
		0xde, 0xad, 0xbe, 0xef, // desc
	}, rawNote...)
	if got := ParseELFBuildIDNote(multiNote); got != wantID {
		t.Fatalf("ParseELFBuildIDNote(multi-note) = %q, want %q", got, wantID)
	}

	fh := sys.NewFakeHost()
	if got := ReadLiveModuleBuildID(fh, "nvidia"); got != "" {
		t.Fatalf("ReadLiveModuleBuildID(missing) = %q, want empty", got)
	}
	if got := ReadLiveModuleBuildID(nil, "nvidia"); got != "" {
		t.Fatalf("ReadLiveModuleBuildID(nil host) = %q, want empty", got)
	}
	if got := ReadLiveModuleBuildID(fh, ""); got != "" {
		t.Fatalf("ReadLiveModuleBuildID(empty mod) = %q, want empty", got)
	}

	fh.AddFileBytes("/sys/module/nvidia/notes/.note.gnu.build-id", rawNote, 0o444)
	if got := ReadLiveModuleBuildID(fh, "nvidia"); got != wantID {
		t.Fatalf("ReadLiveModuleBuildID(nvidia ELF note) = %q, want %q", got, wantID)
	}

	elfBytes := buildMinimalELFWithBuildIDNote(rawNote)
	if got := ReadModuleBuildIDFromELF(elfBytes); got != wantID {
		t.Fatalf("ReadModuleBuildIDFromELF(valid ELF) = %q, want %q", got, wantID)
	}
	if got := ReadModuleBuildIDFromELF([]byte("not an ELF")); got != "" {
		t.Fatalf("ReadModuleBuildIDFromELF(non-ELF) = %q, want empty", got)
	}
}
