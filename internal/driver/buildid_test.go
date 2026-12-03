package driver

import (
	"strings"
	"testing"

	"github.com/noon-at-cgn/geforce-sriov/internal/sys"
)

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
}
