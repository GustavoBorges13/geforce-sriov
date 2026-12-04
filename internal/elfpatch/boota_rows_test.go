// SPDX-License-Identifier: MIT

package elfpatch

import (
	"bytes"
	"encoding/binary"
	"encoding/hex"
	"strconv"
	"strings"
	"testing"
)

func TestPhase1BootARowsSynthetic(t *testing.T) {
	for _, major := range []int{580, 620} {
		t.Run("R"+strconv.Itoa(major), func(t *testing.T) {
			raw := buildFullSyntheticV060Opts(major, true)
			bootARows := []string{
				"dc-gr-ws-caps-nocaps4",
				"dc-w2-present-pace",
				"dc-nvenc-unlimited",
				"dc-cuda-p0-clocks",
			}

			// 1. Inspect every DC delta row in stock state.
			totalBootABytes := 0
			for _, name := range bootARows {
				s, err := InspectRow(raw, name)
				if err != nil {
					t.Fatalf("stock InspectRow(%s): %v", name, err)
				}
				if s.Patched {
					t.Fatalf("stock InspectRow(%s): expected Patched=false", name)
				}
				totalBootABytes += s.Width
			}
			if totalBootABytes != 11 {
				t.Fatalf("DC delta width = %d B, want 11 B (1+2+7+1)", totalBootABytes)
			}

			// 2. Patch full DCUnlocks plan and verify exact .text diff.
			plan := PatchPlan{
				Major:      major,
				VFCountCfg: true,
				DCUnlocks:  true,
			}
			res, err := PatchObject(raw, plan)
			if err != nil {
				t.Fatalf("PatchObject(DCUnlocks, major=%d): %v", major, err)
			}
			if err := CompareText(raw, res.Data, res.Sites); err != nil {
				t.Fatalf("CompareText(major=%d): %v", major, err)
			}

			// 3. Re-inspect every DC delta row on patched output (strict idempotency check).
			seen := make(map[string]PatchSite, len(res.Sites))
			for _, s := range res.Sites {
				seen[s.Name] = s
			}
			for _, name := range bootARows {
				if _, ok := seen[name]; !ok {
					t.Fatalf("PatchObject result missing DC delta site %q", name)
				}
				s1, err := InspectRow(res.Data, name)
				if err != nil {
					t.Fatalf("patched InspectRow(%s): %v", name, err)
				}
				if !s1.Patched {
					t.Fatalf("patched InspectRow(%s): expected Patched=true", name)
				}
			}

			// 4. Verify exact patched opcodes for each DC delta row.
			if got := hex.EncodeToString(seen["dc-gr-ws-caps-nocaps4"].NewBytes); got != "02" {
				t.Fatalf("dc-gr-ws-caps-nocaps4 new=%s, want 02", got)
			}
			if got := hex.EncodeToString(seen["dc-w2-present-pace"].NewBytes); got != "9090" {
				t.Fatalf("dc-w2-present-pace new=%s, want 9090", got)
			}
			if got := hex.EncodeToString(seen["dc-nvenc-unlimited"].NewBytes); got != "b0019090909090" {
				t.Fatalf("dc-nvenc-unlimited new=%s, want b0019090909090", got)
			}
			if got := hex.EncodeToString(seen["dc-cuda-p0-clocks"].NewBytes); got != "eb" {
				t.Fatalf("dc-cuda-p0-clocks new=%s, want eb", got)
			}

			// 5. Double-patching must refuse cleanly.
			if _, err := PatchObject(res.Data, plan); err == nil {
				t.Fatalf("double PatchObject unexpectedly succeeded")
			}
		})
	}
}

func TestPhase1BootARowsFailClosed(t *testing.T) {
	t.Run("missing_rows_fail_closed", func(t *testing.T) {
		raw := buildFullSyntheticObject(620)
		for _, name := range []string{"dc-w2-present-pace", "dc-nvenc-unlimited", "dc-cuda-p0-clocks"} {
			if _, err := InspectRow(raw, name); err == nil {
				t.Fatalf("InspectRow(%s) unexpectedly succeeded on minimal object", name)
			}
		}
	})

	t.Run("ambiguous_cuda_p0_rejected", func(t *testing.T) {
		b := newRelBuilder()
		addSyntheticV060Rows(b, 620, true)
		// Duplicate the exact D6 loop so count == 2.
		b.padText(16)
		var dup []byte
		dup = append(dup, 0xf3, 0x0f, 0x1e, 0xfa)
		head := len(dup)
		dup = append(dup, 0x41, 0x80, 0x7d, 0x00, 0x00, 0x74, 0x30)
		dup = append(dup, 0x31, 0xc9, 0x31, 0xd2, 0x49, 0x8b, 0x45, 0x40)
		dup = append(dup, 0x48, 0x8d, 0x75, 0x0e, 0x4c, 0x89, 0xef)
		dup = append(dup, 0x90, 0x90, 0x90, 0x90, 0x90)
		dup = append(dup, 0x48, 0x85, 0xc0, 0x74, 0x17)
		dup = append(dup, 0xf6, 0x40, 0x38, 0x80)
		backDisp := byte(int8(head - (len(dup) + 2)))
		dup = append(dup, 0x74, backDisp, 0x0f, 0xb6, 0x40, 0x3c, 0x89, 0x83)
		dup = binary.LittleEndian.AppendUint32(dup, 0x88a10)
		dup = append(dup, 0x41, 0x80, 0x7d, 0x00, 0x00)
		bodyDisp := byte(int8((head + 7) - (len(dup) + 2)))
		dup = append(dup, 0x75, bodyDisp, 0xc3)
		off := b.addText(dup)
		b.addFunc("_nv_perf_cuda_limit_dup", off, len(dup))
		raw := b.build()

		_, err := InspectRow(raw, "dc-cuda-p0-clocks")
		if err == nil || !strings.Contains(err.Error(), "unique:") {
			t.Fatalf("expected ambiguity error for duplicate D6, got %v", err)
		}
	})

	t.Run("nvenc_corrupted_skeleton_rejected", func(t *testing.T) {
		raw := buildFullSyntheticV060Opts(620, true)
		site, err := InspectRow(raw, "dc-nvenc-unlimited")
		if err != nil {
			t.Fatalf("InspectRow(dc-nvenc-unlimited): %v", err)
		}
		corrupt := append([]byte(nil), raw...)
		// Corrupt the movzbl opcode bytes at the site to something invalid.
		copy(corrupt[site.FileOffset:site.FileOffset+3], []byte{0xcc, 0xcc, 0xcc})
		if _, err := InspectRow(corrupt, "dc-nvenc-unlimited"); err == nil {
			t.Fatalf("expected corrupted dc-nvenc-unlimited site to fail closed")
		}
	})

	t.Run("w2_mismatched_target_rejected", func(t *testing.T) {
		raw := buildFullSyntheticV060Opts(620, true)
		site, err := InspectRow(raw, "dc-w2-present-pace")
		if err != nil {
			t.Fatalf("InspectRow(dc-w2-present-pace): %v", err)
		}
		corrupt := append([]byte(nil), raw...)
		// Break the branch target agreement between bIsQuadro je and !IS_VIRTUAL jne.
		corrupt[site.FileOffset+1] += 2
		if _, err := InspectRow(corrupt, "dc-w2-present-pace"); err == nil {
			t.Fatalf("expected W2 with mismatched branch targets to fail closed")
		}
		// Ensure input raw was never mutated.
		if bytes.Equal(raw, corrupt) {
			t.Fatalf("corrupt buffer should differ from raw")
		}
	})
}
