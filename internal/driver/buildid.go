package driver

import (
	"bytes"
	"encoding/binary"
	"encoding/hex"
	"strings"

	"github.com/noon-at-cgn/geforce-sriov/internal/sys"
)

const elfNoteTypeGNUBuildID = 3

// ReadLiveModuleBuildID reads /sys/module/<mod>/notes/.note.gnu.build-id via h
// and returns its lowercase hex GNU build ID, or "" if unavailable or unreadable.
func ReadLiveModuleBuildID(h sys.Host, mod string) string {
	if h == nil || strings.TrimSpace(mod) == "" {
		return ""
	}
	raw, err := h.ReadFile(h.SysfsPath("module", mod, "notes", ".note.gnu.build-id"))
	if err != nil || len(raw) == 0 {
		return ""
	}
	return ParseELFBuildIDNote(raw)
}

// ParseELFBuildIDNote extracts the lowercase hex GNU build ID from raw ELF
// note bytes (Elf32_Nhdr: namesz, descsz, type uint32 LE + 4-byte-aligned
// "GNU\0" name + descsz-byte descriptor), as exposed by Linux sysfs
// /sys/module/<mod>/notes/.note.gnu.build-id. Falls back cleanly to plain hex
// text if present.
func ParseELFBuildIDNote(raw []byte) string {
	off := 0
	for off+12 <= len(raw) {
		namesz := binary.LittleEndian.Uint32(raw[off : off+4])
		descsz := binary.LittleEndian.Uint32(raw[off+4 : off+8])
		noteType := binary.LittleEndian.Uint32(raw[off+8 : off+12])
		if namesz > 1024 || descsz > 1024 {
			break
		}
		nameStart := uint64(off) + 12
		nameEnd := nameStart + uint64(namesz)
		nameAligned := (uint64(namesz) + 3) &^ 3
		descStart := nameStart + nameAligned
		descEnd := descStart + uint64(descsz)
		if descEnd > uint64(len(raw)) {
			break
		}
		if noteType == elfNoteTypeGNUBuildID && descsz > 0 {
			name := bytes.TrimRight(raw[nameStart:nameEnd], "\x00")
			if bytes.Equal(name, []byte("GNU")) {
				return hex.EncodeToString(raw[descStart:descEnd])
			}
		}
		descAligned := (uint64(descsz) + 3) &^ 3
		nextOff := descStart + descAligned
		if nextOff <= uint64(off) || nextOff > uint64(len(raw)) {
			break
		}
		off = int(nextOff)
	}

	// Clean fallback for plain hex text fixtures.
	trimmed := strings.TrimSpace(string(raw))
	if len(trimmed) >= 4 && len(trimmed)%2 == 0 {
		if _, err := hex.DecodeString(trimmed); err == nil {
			return strings.ToLower(trimmed)
		}
	}
	return ""
}
