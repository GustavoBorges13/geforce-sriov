package driver

import (
	"reflect"
	"sort"
	"strings"
	"testing"

	"github.com/noon-at-cgn/geforce-sriov/internal/devices"
)

func scaleTestCardTable(t *testing.T, devID uint16, fbMiB int) (CardInfo, []VGPUOption, ScaledSection) {
	t.Helper()
	bdf, err := devices.ParsePF("0000:03:00.0")
	if err != nil {
		t.Fatalf("ParsePF: %v", err)
	}
	card := CardInfo{
		BDF:        bdf,
		Device:     devices.Entry(devID),
		FBTotalMiB: fbMiB,
	}
	res, err := ScaleVGPUConfigXML([]byte(realisticStockVGPUConfigXML), []CardInfo{card})
	if err != nil {
		t.Fatalf("ScaleVGPUConfigXML(dev=0x%04x, fb=%d): %v", devID, fbMiB, err)
	}
	return card, res.CardOptions[bdf], res.Sections[0]
}

// TestComputeHeterogeneousSlots_All24CellsPlusVRAMModded verifies all 24
// (gen × VRAM) cells from MIXED-SIZE-ALL-GAPS-SPEC.md (6G..32G × Ampere/Ada/Blackwell)
// PLUS VRAM-modded 48G (Ampere 3090 / Ada 4090 / Blackwell) and 64G/96G (Blackwell 5090):
// 0 div-by-zero, 0 OOB, 0 duplicate IDs, 0 self-overlaps, and prs == nominalGiB.
func TestComputeHeterogeneousSlots_All24CellsPlusVRAMModded(t *testing.T) {
	genSpecs := []struct {
		name  string
		gen   devices.Generation
		devID uint16
		vrams []int
	}{
		{"Ampere", devices.GenAmpere, 0x2204, []int{6, 8, 10, 12, 16, 20, 24, 32, 48}},
		{"Ada", devices.GenAda, 0x2783, []int{6, 8, 10, 12, 16, 20, 24, 32, 48}},
		{"Blackwell", devices.GenBlackwell, 0x2d04, []int{6, 8, 10, 12, 16, 20, 24, 32, 48, 64, 96}},
	}

	totalCells := 0
	for _, gs := range genSpecs {
		for _, gib := range gs.vrams {
			totalCells++
			card, table, _ := scaleTestCardTable(t, gs.devID, gib*1024-12) // realistic VBIOS floor
			prs, slots := ComputeHeterogeneousSlots(gs.gen, table, card.FBTotalMiB)
			if prs != gib {
				t.Fatalf("%s %dG: prs = %d, want %d (exact-GiB anchor missing?)", gs.name, gib, prs, gib)
			}

			for _, opt := range table {
				ps := opt.ProfileSizeMiB / 1024
				s := slots[opt.ID]
				if len(s) == 0 {
					t.Fatalf("%s %dG type %d (%s): empty heterogeneous slots", gs.name, gib, opt.ID, opt.Name)
				}
				seen := make(map[int]bool, len(s))
				for _, pid := range s {
					if pid < 0 || pid+ps > prs {
						t.Fatalf("%s %dG type %d (%s): OOB pid=%d ps=%d prs=%d", gs.name, gib, opt.ID, opt.Name, pid, ps, prs)
					}
					if seen[pid] {
						t.Fatalf("%s %dG type %d (%s): duplicate pid=%d in %v", gs.name, gib, opt.ID, opt.Name, pid, s)
					}
					seen[pid] = true
				}
				sorted := append([]int(nil), s...)
				sort.Ints(sorted)
				for i := 1; i < len(sorted); i++ {
					if sorted[i-1]+ps > sorted[i] {
						t.Fatalf("%s %dG type %d (%s): self-overlap %d+%d > %d in %v",
							gs.name, gib, opt.ID, opt.Name, sorted[i-1], ps, sorted[i], sorted)
					}
				}
			}
		}
	}
	if totalCells != 29 {
		t.Fatalf("tested %d cells, want 29 (24 baseline + 5 VRAM-modded)", totalCells)
	}
}

// TestComputeHeterogeneousSlots_ExactSpecTables spot-checks exact slot vectors
// from MIXED-SIZE-ALL-GAPS-SPEC.md §2.4 (including Ada 1Q 1056 MiB FitCount and
// CPU-RM {8, 32} deny-list).
func TestComputeHeterogeneousSlots_ExactSpecTables(t *testing.T) {
	// 1. 12G Ada (AD104): 1Q drops slot 8 (7 slots); 2Q, 3Q, 4Q, 6Q, 12Q match §2.4.
	card12Ada, tbl12Ada, _ := scaleTestCardTable(t, 0x2783, 12282)
	prs, slots := ComputeHeterogeneousSlots(devices.GenAda, tbl12Ada, card12Ada.FBTotalMiB)
	if prs != 12 {
		t.Fatalf("12G Ada prs = %d, want 12", prs)
	}
	want12Ada := map[int][]int{
		941: {0, 2, 3, 5, 6, 9, 11}, // slot 8 denied!
		942: {0, 4, 6, 10},
		943: {0, 3, 6, 9},
		944: {0, 8},
		945: {0, 6},
		946: {0},
		947: {0},
	}
	for id, want := range want12Ada {
		if !reflect.DeepEqual(slots[id], want) {
			t.Fatalf("12G Ada slots[%d] = %v, want %v", id, slots[id], want)
		}
	}

	// 2. 8G & 16G & 48G Ada 1Q: verifies FitCount 1056 MiB + {8, 32} deny-list.
	card8Ada, tbl8Ada, _ := scaleTestCardTable(t, 0x2860, 8192)
	_, slots8Ada := ComputeHeterogeneousSlots(devices.GenAda, tbl8Ada, card8Ada.FBTotalMiB)
	if want := []int{0, 3, 4, 7}; !reflect.DeepEqual(slots8Ada[941], want) {
		t.Fatalf("8G Ada 1Q slots = %v, want %v", slots8Ada[941], want)
	}

	card16Ada, tbl16Ada, _ := scaleTestCardTable(t, 0x2704, 16384)
	_, slots16Ada := ComputeHeterogeneousSlots(devices.GenAda, tbl16Ada, card16Ada.FBTotalMiB)
	if want := []int{0, 3, 4, 7, 11, 12, 15}; !reflect.DeepEqual(slots16Ada[941], want) {
		t.Fatalf("16G Ada 1Q slots = %v, want %v", slots16Ada[941], want)
	}

	card24Ada, tbl24Ada, _ := scaleTestCardTable(t, 0x2684, 24564)
	_, slots24Ada := ComputeHeterogeneousSlots(devices.GenAda, tbl24Ada, card24Ada.FBTotalMiB)
	if want := []int{0, 2, 3, 5, 6, 9, 11, 12, 14, 15, 17, 18, 20, 21, 23}; !reflect.DeepEqual(slots24Ada[941], want) {
		t.Fatalf("24G Ada 1Q slots = %v, want %v", slots24Ada[941], want)
	}

	card32Ada, tbl32Ada, _ := scaleTestCardTable(t, 0x2684, 32768)
	_, slots32Ada := ComputeHeterogeneousSlots(devices.GenAda, tbl32Ada, card32Ada.FBTotalMiB)
	if want := []int{0, 3, 4, 7, 11, 12, 15, 16, 19, 20, 23, 24, 27, 28, 31}; !reflect.DeepEqual(slots32Ada[941], want) {
		t.Fatalf("32G Ada 1Q slots = %v, want %v", slots32Ada[941], want)
	}

	card48Ada, tbl48Ada, _ := scaleTestCardTable(t, 0x2684, 49152)
	_, slots48Ada := ComputeHeterogeneousSlots(devices.GenAda, tbl48Ada, card48Ada.FBTotalMiB)
	if len(slots48Ada[941]) != 30 {
		t.Fatalf("48G Ada 1Q len(slots) = %d, want 30 (32 minus denied {8, 32})", len(slots48Ada[941]))
	}
	for _, pid := range slots48Ada[941] {
		if pid == 8 || pid == 32 {
			t.Fatalf("48G Ada 1Q must deny slot %d (got %v)", pid, slots48Ada[941])
		}
	}

	// 3. 10G Ampere (RTX 3080 10GB + Tier-1 804): 1Q does NOT deny slot 8 (fbLength=896M != 1024M).
	card10Amp, tbl10Amp, _ := scaleTestCardTable(t, 0x2206, 10240)
	prs10, slots10Amp := ComputeHeterogeneousSlots(devices.GenAmpere, tbl10Amp, card10Amp.FBTotalMiB)
	if prs10 != 10 {
		t.Fatalf("10G Ampere prs = %d, want 10", prs10)
	}
	want10Amp := map[int][]int{
		524: {0, 1, 2, 4, 5, 6, 7, 9},
		525: {0, 3, 5, 8},
		526: {0, 7},
		527: {0, 6},
		528: {0},
		529: {0},
		804: {0},
	}
	for id, want := range want10Amp {
		if !reflect.DeepEqual(slots10Amp[id], want) {
			t.Fatalf("10G Ampere slots[%d] = %v, want %v", id, slots10Amp[id], want)
		}
	}

	// 4. 16G Blackwell (GB206): linear (prs * j) / maxInstance.
	card16BW, tbl16BW, _ := scaleTestCardTable(t, 0x2d04, 16311)
	prs16, slots16BW := ComputeHeterogeneousSlots(devices.GenBlackwell, tbl16BW, card16BW.FBTotalMiB)
	if prs16 != 16 {
		t.Fatalf("16G Blackwell prs = %d, want 16", prs16)
	}
	want16BW := map[int][]int{
		1519: {0, 3, 6, 9, 12},
		1521: {0, 4, 8, 12},
		1523: {0, 8},
		1525: {0, 8},
		1528: {0},
		1531: {0},
	}
	for id, want := range want16BW {
		if !reflect.DeepEqual(slots16BW[id], want) {
			t.Fatalf("16G Blackwell slots[%d] = %v, want %v", id, slots16BW[id], want)
		}
	}
}

func assertValidPlacementPlan(t *testing.T, card CardInfo, vfTypes []int, table []VGPUOption, res *MixedFitResult, wantPRS int) {
	t.Helper()
	if res == nil {
		t.Fatalf("expected non-nil MixedFitResult")
	}
	if res.PlacementRegionGiB != wantPRS {
		t.Fatalf("PlacementRegionGiB = %d, want %d", res.PlacementRegionGiB, wantPRS)
	}
	if len(res.PlacementIDs) != len(vfTypes) || len(res.PlacementIDStrings) != len(vfTypes) || len(res.AssignOrder) != len(vfTypes) {
		t.Fatalf("result slice lengths mismatch vfTypes(%d): pids=%d strs=%d order=%d",
			len(vfTypes), len(res.PlacementIDs), len(res.PlacementIDStrings), len(res.AssignOrder))
	}
	byID := make(map[int]VGPUOption, len(table))
	for _, o := range table {
		byID[o.ID] = o
	}
	_, slots := ComputeHeterogeneousSlots(card.Device.Generation, table, card.FBTotalMiB)

	var mask placementMask
	for i, id := range vfTypes {
		pid := res.PlacementIDs[i]
		ps := byID[id].ProfileSizeMiB / 1024
		// Check pid is in legal RM slot list.
		inSlots := false
		for _, cand := range slots[id] {
			if cand == pid {
				inSlots = true
				break
			}
		}
		if !inSlots {
			t.Fatalf("vf %d (type %d): pid %d not in legal slots %v", i, id, pid, slots[id])
		}
		if pid < 0 || pid+ps > wantPRS {
			t.Fatalf("vf %d (type %d): pid %d + size %d exceeds prs %d", i, id, pid, ps, wantPRS)
		}
		if mask.overlaps(pid, ps) {
			t.Fatalf("vf %d (type %d): pid %d..%d overlaps previous assignment", i, id, pid, pid+ps)
		}
		mask.toggle(pid, ps)

		// Check sysfs string formatting: no '\n' and <= 4 bytes.
		s := res.PlacementIDStrings[i]
		if strings.Contains(s, "\n") || len(s) == 0 || len(s) > 4 {
			t.Fatalf("vf %d: invalid sysfs placement_id string %q (len=%d)", i, s, len(s))
		}
	}

	// Verify AssignOrder is a valid permutation in non-increasing profileSize order.
	seenOrder := make([]bool, len(vfTypes))
	for pos, vfIdx := range res.AssignOrder {
		if vfIdx < 0 || vfIdx >= len(vfTypes) || seenOrder[vfIdx] {
			t.Fatalf("invalid AssignOrder %v", res.AssignOrder)
		}
		seenOrder[vfIdx] = true
		if pos > 0 {
			prevSize := byID[vfTypes[res.AssignOrder[pos-1]]].ProfileSizeMiB
			curSize := byID[vfTypes[vfIdx]].ProfileSizeMiB
			if prevSize < curSize {
				t.Fatalf("AssignOrder %v is not descending profileSize (%d MiB < %d MiB)", res.AssignOrder, prevSize, curSize)
			}
		}
	}
}

func TestValidateAndSolveMixedTypes_ValidCombosIncludingVRAMModded(t *testing.T) {
	// 1. 12G Ada: 6Q+4Q+2Q and reversed 2Q+4Q+6Q (order-independent + descending AssignOrder).
	card12Ada, tbl12Ada, _ := scaleTestCardTable(t, 0x2783, 12282)
	res, err := ValidateAndSolveMixedTypes(card12Ada, 4, []int{945, 944, 942}, tbl12Ada)
	if err != nil {
		t.Fatalf("12G Ada 6Q+4Q+2Q: %v", err)
	}
	assertValidPlacementPlan(t, card12Ada, []int{945, 944, 942}, tbl12Ada, res, 12)
	if !reflect.DeepEqual(res.PlacementIDs, []int{0, 8, 6}) {
		t.Fatalf("12G Ada 6Q+4Q+2Q pids = %v, want [0 8 6]", res.PlacementIDs)
	}
	if !reflect.DeepEqual(res.PlacementIDStrings, []string{"0", "8", "6"}) {
		t.Fatalf("12G Ada 6Q+4Q+2Q pidStrings = %v, want [0 8 6]", res.PlacementIDStrings)
	}
	if !reflect.DeepEqual(res.AssignOrder, []int{0, 1, 2}) {
		t.Fatalf("12G Ada 6Q+4Q+2Q assignOrder = %v, want [0 1 2]", res.AssignOrder)
	}

	resRev, err := ValidateAndSolveMixedTypes(card12Ada, 4, []int{942, 944, 945}, tbl12Ada)
	if err != nil {
		t.Fatalf("12G Ada 2Q+4Q+6Q: %v", err)
	}
	assertValidPlacementPlan(t, card12Ada, []int{942, 944, 945}, tbl12Ada, resRev, 12)
	if !reflect.DeepEqual(resRev.PlacementIDs, []int{6, 8, 0}) {
		t.Fatalf("12G Ada 2Q+4Q+6Q pids = %v, want [6 8 0]", resRev.PlacementIDs)
	}
	if !reflect.DeepEqual(resRev.AssignOrder, []int{2, 1, 0}) {
		t.Fatalf("12G Ada 2Q+4Q+6Q assignOrder = %v, want [2 1 0] (6Q -> 4Q -> 2Q)", resRev.AssignOrder)
	}

	// 2. 16G Blackwell: 8Q+4Q (Stage 4.3 VMMU-segment refinement: 8Q@0 + 4Q@12, NOT 4Q@8!)
	//    and 6Q+4Q+3Q+3Q (full-card packing preserved).
	card16BW, tbl16BW, _ := scaleTestCardTable(t, 0x2d04, 16311)
	resBW1, err := ValidateAndSolveMixedTypes(card16BW, 4, []int{1525, 1521}, tbl16BW)
	if err != nil {
		t.Fatalf("16G Blackwell 8Q+4Q: %v", err)
	}
	assertValidPlacementPlan(t, card16BW, []int{1525, 1521}, tbl16BW, resBW1, 16)
	if !reflect.DeepEqual(resBW1.PlacementIDs, []int{0, 12}) {
		t.Fatalf("16G Blackwell 8Q+4Q pids = %v, want [0 12]", resBW1.PlacementIDs)
	}

	resBW2, err := ValidateAndSolveMixedTypes(card16BW, 4, []int{1523, 1521, 1519, 1519}, tbl16BW)
	if err != nil {
		t.Fatalf("16G Blackwell 6Q+4Q+3Q+3Q: %v", err)
	}
	assertValidPlacementPlan(t, card16BW, []int{1523, 1521, 1519, 1519}, tbl16BW, resBW2, 16)
	if !reflect.DeepEqual(resBW2.PlacementIDs, []int{0, 12, 6, 9}) {
		t.Fatalf("16G Blackwell 6Q+4Q+3Q+3Q pids = %v, want [0 12 6 9]", resBW2.PlacementIDs)
	}

	// 3. 10G Ampere (+804 anchor): 6Q+4Q and 8Q+2Q (previously impossible without Gap 2!).
	card10Amp, tbl10Amp, _ := scaleTestCardTable(t, 0x2206, 10240)
	res10, err := ValidateAndSolveMixedTypes(card10Amp, 4, []int{528, 527}, tbl10Amp)
	if err != nil {
		t.Fatalf("10G Ampere 6Q+4Q: %v", err)
	}
	assertValidPlacementPlan(t, card10Amp, []int{528, 527}, tbl10Amp, res10, 10)
	if !reflect.DeepEqual(res10.PlacementIDs, []int{0, 6}) {
		t.Fatalf("10G Ampere 6Q+4Q pids = %v, want [0 6]", res10.PlacementIDs)
	}

	// 4. 20G Ampere (+805 anchor): 12Q+8Q and 16Q+4Q.
	card20Amp, tbl20Amp, _ := scaleTestCardTable(t, 0x2206, 20480)
	res20, err := ValidateAndSolveMixedTypes(card20Amp, 4, []int{530, 529}, tbl20Amp)
	if err != nil {
		t.Fatalf("20G Ampere 12Q+8Q: %v", err)
	}
	assertValidPlacementPlan(t, card20Amp, []int{530, 529}, tbl20Amp, res20, 20)
	if !reflect.DeepEqual(res20.PlacementIDs, []int{0, 12}) {
		t.Fatalf("20G Ampere 12Q+8Q pids = %v, want [0 12]", res20.PlacementIDs)
	}

	// 5. 32G Ada (+1035 anchor): 16Q+8Q+4Q+4Q.
	card32Ada, tbl32Ada, _ := scaleTestCardTable(t, 0x2684, 32768)
	res32, err := ValidateAndSolveMixedTypes(card32Ada, 4, []int{944, 948, 944, 946}, tbl32Ada)
	if err != nil {
		t.Fatalf("32G Ada 16Q+8Q+4Q+4Q: %v", err)
	}
	assertValidPlacementPlan(t, card32Ada, []int{944, 948, 944, 946}, tbl32Ada, res32, 32)

	// 6. 48G VRAM-modded Ampere (RTX 3090 48GB) & Ada (RTX 4090 48GB): 24Q+16Q+8Q = 48 GiB.
	card48Amp, tbl48Amp, _ := scaleTestCardTable(t, 0x2204, 49152)
	res48Amp, err := ValidateAndSolveMixedTypes(card48Amp, 4, []int{532, 531, 529}, tbl48Amp)
	if err != nil {
		t.Fatalf("48G Ampere 24Q+16Q+8Q: %v", err)
	}
	assertValidPlacementPlan(t, card48Amp, []int{532, 531, 529}, tbl48Amp, res48Amp, 48)

	card48Ada, tbl48Ada, _ := scaleTestCardTable(t, 0x2684, 49152)
	res48Ada, err := ValidateAndSolveMixedTypes(card48Ada, 4, []int{949, 948, 946}, tbl48Ada)
	if err != nil {
		t.Fatalf("48G Ada 24Q+16Q+8Q: %v", err)
	}
	assertValidPlacementPlan(t, card48Ada, []int{949, 948, 946}, tbl48Ada, res48Ada, 48)

	// 7. 64G VRAM-modded Blackwell (RTX 5090 64GB + Tier-2 9264 anchor):
	//    proves full 64 GiB (bits 0..63) packs cleanly without 64-bit overflow!
	card64BW, tbl64BW, _ := scaleTestCardTable(t, 0x2b85, 65500)
	res64, err := ValidateAndSolveMixedTypes(card64BW, 4, []int{1540, 1531}, tbl64BW) // 48Q + 16Q = 64G
	if err != nil {
		t.Fatalf("64G Blackwell 48Q+16Q: %v", err)
	}
	assertValidPlacementPlan(t, card64BW, []int{1540, 1531}, tbl64BW, res64, 64)
	if !reflect.DeepEqual(res64.PlacementIDs, []int{0, 48}) {
		t.Fatalf("64G Blackwell 48Q+16Q pids = %v, want [0 48]", res64.PlacementIDs)
	}

	res64Mix, err := ValidateAndSolveMixedTypes(card64BW, 4, []int{1525, 1537, 1525, 1531}, tbl64BW) // 8+32+8+16 = 64G
	if err != nil {
		t.Fatalf("64G Blackwell 32Q+16Q+8Q+8Q: %v", err)
	}
	assertValidPlacementPlan(t, card64BW, []int{1525, 1537, 1525, 1531}, tbl64BW, res64Mix, 64)

	// 8. 96G VRAM-modded Blackwell (RTX 5090 96GB / RTX Pro 6000):
	//    proves [2]uint64 128-bit placement mask handles bits 64..95 AND cross-64-bit spans!
	card96BW, tbl96BW, _ := scaleTestCardTable(t, 0x2bb5, 98250)

	// 48Q + 32Q + 16Q = 96 GiB (32Q placed at pid=64..96 entirely in high uint64 word!)
	res96a, err := ValidateAndSolveMixedTypes(card96BW, 4, []int{1540, 1537, 1531}, tbl96BW)
	if err != nil {
		t.Fatalf("96G Blackwell 48Q+32Q+16Q: %v", err)
	}
	assertValidPlacementPlan(t, card96BW, []int{1540, 1537, 1531}, tbl96BW, res96a, 96)
	if !reflect.DeepEqual(res96a.PlacementIDs, []int{0, 64, 48}) {
		t.Fatalf("96G Blackwell 48Q+32Q+16Q pids = %v, want [0 64 48]", res96a.PlacementIDs)
	}

	// 48Q + 24Q + 12Q + 12Q = 96 GiB (24Q at pid=48 spans [48..72) right across bit 63 -> bit 64!)
	res96b, err := ValidateAndSolveMixedTypes(card96BW, 4, []int{1540, 1534, 1528, 1528}, tbl96BW)
	if err != nil {
		t.Fatalf("96G Blackwell 48Q+24Q+12Q+12Q: %v", err)
	}
	assertValidPlacementPlan(t, card96BW, []int{1540, 1534, 1528, 1528}, tbl96BW, res96b, 96)
	if !reflect.DeepEqual(res96b.PlacementIDs, []int{0, 48, 72, 84}) {
		t.Fatalf("96G Blackwell 48Q+24Q+12Q+12Q pids = %v, want [0 48 72 84]", res96b.PlacementIDs)
	}

	// 32× 3Q = 96 GiB (fills all 96 bits 0..95 across both uint64 words; verifies symmetry breaking is instant!).
	all3Q := make([]int, 32)
	for i := range all3Q {
		all3Q[i] = 1519
	}
	res96c, err := ValidateAndSolveMixedTypes(card96BW, 32, all3Q, tbl96BW)
	if err != nil {
		t.Fatalf("96G Blackwell 32x3Q: %v", err)
	}
	assertValidPlacementPlan(t, card96BW, all3Q, tbl96BW, res96c, 96)
	if res96c.PlacementIDs[31] != 93 || res96c.PlacementIDStrings[31] != "93" {
		t.Fatalf("96G Blackwell 32x3Q last pid = %d (%q), want 93", res96c.PlacementIDs[31], res96c.PlacementIDStrings[31])
	}
}

func TestValidateAndSolveMixedTypes_InvalidCombosAndRefusals(t *testing.T) {
	card12Ada, tbl12Ada, _ := scaleTestCardTable(t, 0x2783, 12282)
	card16Ada, tbl16Ada, _ := scaleTestCardTable(t, 0x2704, 16384)
	card32Ada, tbl32Ada, _ := scaleTestCardTable(t, 0x2684, 32768)
	card96BW, tbl96BW, _ := scaleTestCardTable(t, 0x2bb5, 98250)

	// 1. Empty vfTypes returns (nil, nil).
	if res, err := ValidateAndSolveMixedTypes(card12Ada, 4, nil, tbl12Ada); err != nil || res != nil {
		t.Fatalf("empty vfTypes = (%v, %v), want (nil, nil)", res, err)
	}

	// 2. Exceeding wantVFs.
	if _, err := ValidateAndSolveMixedTypes(card12Ada, 2, []int{945, 944, 942}, tbl12Ada); err == nil || !strings.Contains(err.Error(), "only 2 VFs") {
		t.Fatalf("expected wantVFs refusal, got %v", err)
	}

	// 3. Unknown type ID.
	if _, err := ValidateAndSolveMixedTypes(card12Ada, 4, []int{99999}, tbl12Ada); err == nil || !strings.Contains(err.Error(), "not in this card's scaled creatable types") {
		t.Fatalf("expected unknown type refusal, got %v", err)
	}

	// 4. Total VRAM overflow on 12G Ada (8Q + 6Q = 14G > 12G) and 96G Blackwell (48Q + 48Q + 3Q = 99G > 96G).
	if _, err := ValidateAndSolveMixedTypes(card12Ada, 4, []int{946, 945}, tbl12Ada); err == nil || !strings.Contains(err.Error(), "exceeding placement region 12 GiB") {
		t.Fatalf("expected 12G VRAM overflow refusal, got %v", err)
	}
	if _, err := ValidateAndSolveMixedTypes(card96BW, 4, []int{1540, 1540, 1519}, tbl96BW); err == nil || !strings.Contains(err.Error(), "exceeding placement region 96 GiB") {
		t.Fatalf("expected 96G VRAM overflow refusal, got %v", err)
	}

	// 5. 12G Ada 4Q+4Q+4Q: homogeneous non-power-of-2 fits equal-size (3) but only 2 heterogeneous slots [0 8]!
	if _, err := ValidateAndSolveMixedTypes(card12Ada, 4, []int{944, 944, 944}, tbl12Ada); err == nil ||
		!strings.Contains(err.Error(), "only 2 heterogeneous slots") ||
		!strings.Contains(err.Error(), "equal-size mode") {
		t.Fatalf("expected actionable equal-size suggestion for 3x4Q on 12G Ada, got %v", err)
	}

	// 6. 12G Ada 8Q+2Q+2Q = 12 GiB total, but 8Q occupies [0..8) leaving only slot 10 for 2Q -> MUST reject!
	if _, err := ValidateAndSolveMixedTypes(card12Ada, 4, []int{946, 942, 942}, tbl12Ada); err == nil ||
		!strings.Contains(err.Error(), "cannot be packed") {
		t.Fatalf("expected unaligned nvPrevPow2 rejection for 8Q+2Q+2Q on 12G Ada, got %v", err)
	}

	// 7. Ada 1Q deny-list + 1056 MiB FitCount: 8× 1Q on 16G Ada (only 7 slots) and 16× 1Q on 32G Ada (only 15 slots).
	//    Also proves instant O(N) refusal (zero factorial blowup!).
	eight1Q := []int{941, 941, 941, 941, 941, 941, 941, 941}
	if _, err := ValidateAndSolveMixedTypes(card16Ada, 8, eight1Q, tbl16Ada); err == nil ||
		!strings.Contains(err.Error(), "only 7 heterogeneous slots") {
		t.Fatalf("expected 7-slot refusal for 8x1Q on 16G Ada, got %v", err)
	}
	sixteen1Q := make([]int, 16)
	for i := range sixteen1Q {
		sixteen1Q[i] = 941
	}
	if _, err := ValidateAndSolveMixedTypes(card32Ada, 16, sixteen1Q, tbl32Ada); err == nil ||
		!strings.Contains(err.Error(), "only 15 heterogeneous slots") {
		t.Fatalf("expected 15-slot refusal for 16x1Q on 32G Ada, got %v", err)
	}

	// 8. 16G Blackwell 6Q+6Q+4Q = 16 GiB: 6Q slots [0,8] occupy [0..6) and [8..14),
	//    leaving no valid 4Q slot among [0,4,8,12] -> MUST reject with Blackwell message.
	card16BW, tbl16BW, _ := scaleTestCardTable(t, 0x2d04, 16311)
	if _, err := ValidateAndSolveMixedTypes(card16BW, 4, []int{1523, 1523, 1521}, tbl16BW); err == nil ||
		!strings.Contains(err.Error(), "cannot be packed") ||
		!strings.Contains(err.Error(), "Blackwell") {
		t.Fatalf("expected Blackwell packing refusal for 6Q+6Q+4Q on 16G Blackwell, got %v", err)
	}

	// 9. Sub-1 GiB profile refusal and >128 GiB placement region refusal.
	sub1GTable := []VGPUOption{
		{ID: 777, Name: "Tiny-512M", ProfileSizeMiB: 512, Instances: 2, IsQType: false},
		{ID: 778, Name: "Anchor-8Q", ProfileSizeMiB: 8192, Instances: 1, IsQType: true},
	}
	if _, err := ValidateAndSolveMixedTypes(card12Ada, 4, []int{777}, sub1GTable); err == nil ||
		!strings.Contains(err.Error(), "sub-1 GiB") {
		t.Fatalf("expected sub-1 GiB refusal, got %v", err)
	}
	hugeTable := []VGPUOption{
		{ID: 888, Name: "Huge-192Q", ProfileSizeMiB: 192 * 1024, Instances: 1, IsQType: true},
	}
	if _, err := ValidateAndSolveMixedTypes(card96BW, 4, []int{888}, hugeTable); err == nil ||
		!strings.Contains(err.Error(), "exceeds supported 128 GiB") {
		t.Fatalf("expected >128 GiB solver limit refusal, got %v", err)
	}
}

func TestFormatPlacementID(t *testing.T) {
	for _, tc := range []struct {
		pid  int
		want string
	}{
		{0, "0"},
		{6, "6"},
		{12, "12"},
		{93, "93"},
		{9999, "9999"},
	} {
		got, err := FormatPlacementID(tc.pid)
		if err != nil {
			t.Fatalf("FormatPlacementID(%d) unexpected err: %v", tc.pid, err)
		}
		if got != tc.want || strings.Contains(got, "\n") || len(got) > 4 {
			t.Fatalf("FormatPlacementID(%d) = %q, want %q (no newline, <=4 bytes)", tc.pid, got, tc.want)
		}
	}
	if _, err := FormatPlacementID(-1); err == nil {
		t.Fatalf("FormatPlacementID(-1) expected error")
	}
	if _, err := FormatPlacementID(10000); err == nil {
		t.Fatalf("FormatPlacementID(10000) expected >4-byte sysfs error")
	}
}

func TestValidateMixedSizeHostConstraints(t *testing.T) {
	// Valid combinations.
	for _, sched := range []string{"", "best-effort", "equal-share", " Best-Effort ", "EQUAL-SHARE"} {
		if err := ValidateMixedSizeHostConstraints(false, false, sched); err != nil {
			t.Fatalf("ValidateMixedSizeHostConstraints(false, false, %q) unexpected err: %v", sched, err)
		}
	}

	// Hard refusal: host_display != off (CHID-0 0x51 conflict).
	if err := ValidateMixedSizeHostConstraints(true, false, "best-effort"); err == nil ||
		!strings.Contains(err.Error(), "host_display") || !strings.Contains(err.Error(), "0x51") ||
		!strings.Contains(err.Error(), "--host-display off") {
		t.Fatalf("expected host_display 0x51 refusal with --host-display off, got %v", err)
	}

	// Hard refusal: host_cuda = on (CHID-0 0x51 conflict).
	if err := ValidateMixedSizeHostConstraints(false, true, "best-effort"); err == nil ||
		!strings.Contains(err.Error(), "host_cuda=on") || !strings.Contains(err.Error(), "0x51") ||
		!strings.Contains(err.Error(), "--host-cuda off") {
		t.Fatalf("expected host_cuda 0x51 refusal with --host-cuda off, got %v", err)
	}

	// Hard refusal: scheduler = fixed-share.
	for _, sched := range []string{"fixed-share", "FIXED-SHARE", " fixed-share "} {
		if err := ValidateMixedSizeHostConstraints(false, false, sched); err == nil ||
			!strings.Contains(err.Error(), "fixed-share") || !strings.Contains(err.Error(), "--scheduler") {
			t.Fatalf("expected fixed-share refusal with --scheduler hint for %q, got %v", sched, err)
		}
	}
}

// TestValidateAndSolveMixedTypes_BlackwellVMMUSegmentOverlap verifies Stage 4.3
// Live Refinement #2 (boot c0f08c1b): on 16G GB206, DC-8Q@0 occupies [0, 7808 MiB)
// while pid=8 starts at 7680 MiB, causing NVOS 0x51 if DC-4Q is placed at pid=8.
// The Blackwell solver MUST place 8Q+4Q at [0, 12] (and 4Q+8Q at [12, 0]), pack
// 8Q+4Q+4Q VMMU-disjointly at [8, 0, 4], preserve valid full-card packings like
// 8Q+8Q and 6Q+4Q+3Q+3Q, and leave 12G AD104 Ada placements untouched.
func TestValidateAndSolveMixedTypes_BlackwellVMMUSegmentOverlap(t *testing.T) {
	// 1. 16G GB206 (fbTotalMiB=16303): 8Q (1525) + 4Q (1521) -> [0, 12] (NOT [0, 8]!).
	card16BW, tbl16BW, _ := scaleTestCardTable(t, 0x2d04, 16303)
	res84, err := ValidateAndSolveMixedTypes(card16BW, 4, []int{1525, 1521}, tbl16BW)
	if err != nil {
		t.Fatalf("16G GB206 (16303 MiB) 8Q+4Q: %v", err)
	}
	assertValidPlacementPlan(t, card16BW, []int{1525, 1521}, tbl16BW, res84, 16)
	if !reflect.DeepEqual(res84.PlacementIDs, []int{0, 12}) {
		t.Fatalf("16G GB206 8Q+4Q pids = %v, want [0 12]", res84.PlacementIDs)
	}
	if !reflect.DeepEqual(res84.PlacementIDStrings, []string{"0", "12"}) {
		t.Fatalf("16G GB206 8Q+4Q pidStrings = %v, want [0 12]", res84.PlacementIDStrings)
	}

	// Reversed user order 4Q + 8Q -> [12, 0], AssignOrder [1, 0].
	res48, err := ValidateAndSolveMixedTypes(card16BW, 4, []int{1521, 1525}, tbl16BW)
	if err != nil {
		t.Fatalf("16G GB206 (16303 MiB) 4Q+8Q: %v", err)
	}
	assertValidPlacementPlan(t, card16BW, []int{1521, 1525}, tbl16BW, res48, 16)
	if !reflect.DeepEqual(res48.PlacementIDs, []int{12, 0}) {
		t.Fatalf("16G GB206 4Q+8Q pids = %v, want [12 0]", res48.PlacementIDs)
	}
	if !reflect.DeepEqual(res48.AssignOrder, []int{1, 0}) {
		t.Fatalf("16G GB206 4Q+8Q assignOrder = %v, want [1 0]", res48.AssignOrder)
	}

	// 2. Fallback when caller omitted FramebufferMiB / GSPHeapMiB on VGPUOption
	//    (e.g. minimal struct literals): MUST STILL solve 8Q+4Q to [0, 12]!
	strippedTbl := make([]VGPUOption, len(tbl16BW))
	for i, opt := range tbl16BW {
		strippedTbl[i] = VGPUOption{
			ID:             opt.ID,
			Name:           opt.Name,
			ProfileSizeMiB: opt.ProfileSizeMiB,
			Instances:      opt.Instances,
			IsQType:        opt.IsQType,
		}
	}
	resStripped, err := ValidateAndSolveMixedTypes(card16BW, 4, []int{1525, 1521}, strippedTbl)
	if err != nil {
		t.Fatalf("16G GB206 stripped VGPUOption 8Q+4Q: %v", err)
	}
	if !reflect.DeepEqual(resStripped.PlacementIDs, []int{0, 12}) {
		t.Fatalf("16G GB206 stripped VGPUOption 8Q+4Q pids = %v, want [0 12]", resStripped.PlacementIDs)
	}

	// 3. 16G GB206 8Q+4Q+4Q (full 16 GiB): solves VMMU-disjointly to [8, 0, 4]
	//    (4Q@0=[0,3840), 4Q@4=[3840,7680), 8Q@8=[7680,15488) -> zero 0x51!).
	res844, err := ValidateAndSolveMixedTypes(card16BW, 4, []int{1525, 1521, 1521}, tbl16BW)
	if err != nil {
		t.Fatalf("16G GB206 8Q+4Q+4Q: %v", err)
	}
	assertValidPlacementPlan(t, card16BW, []int{1525, 1521, 1521}, tbl16BW, res844, 16)
	if !reflect.DeepEqual(res844.PlacementIDs, []int{8, 0, 4}) {
		t.Fatalf("16G GB206 8Q+4Q+4Q pids = %v, want [8 0 4]", res844.PlacementIDs)
	}

	// 4. 16G GB206 8Q+8Q: full-card packing remains supported via nominal fallback ([0, 8]).
	res88, err := ValidateAndSolveMixedTypes(card16BW, 4, []int{1525, 1525}, tbl16BW)
	if err != nil {
		t.Fatalf("16G GB206 8Q+8Q: %v", err)
	}
	assertValidPlacementPlan(t, card16BW, []int{1525, 1525}, tbl16BW, res88, 16)
	if !reflect.DeepEqual(res88.PlacementIDs, []int{0, 8}) {
		t.Fatalf("16G GB206 8Q+8Q pids = %v, want [0 8]", res88.PlacementIDs)
	}

	// 5. 24G & 32G Blackwell also avoid adjacent-boundary VMMU overlaps when room exists.
	card24BW, tbl24BW, _ := scaleTestCardTable(t, 0x2d04, 24564)
	res24, err := ValidateAndSolveMixedTypes(card24BW, 4, []int{1528, 1521}, tbl24BW) // 12Q + 4Q
	if err != nil {
		t.Fatalf("24G Blackwell 12Q+4Q: %v", err)
	}
	assertValidPlacementPlan(t, card24BW, []int{1528, 1521}, tbl24BW, res24, 24)
	if !reflect.DeepEqual(res24.PlacementIDs, []int{0, 16}) {
		t.Fatalf("24G Blackwell 12Q+4Q pids = %v, want [0 16]", res24.PlacementIDs)
	}

	card32BW, tbl32BW, _ := scaleTestCardTable(t, 0x2b85, 32607)
	res32, err := ValidateAndSolveMixedTypes(card32BW, 4, []int{1531, 1525}, tbl32BW) // 16Q + 8Q
	if err != nil {
		t.Fatalf("32G Blackwell 16Q+8Q: %v", err)
	}
	assertValidPlacementPlan(t, card32BW, []int{1531, 1525}, tbl32BW, res32, 32)
	if !reflect.DeepEqual(res32.PlacementIDs, []int{0, 24}) {
		t.Fatalf("32G Blackwell 16Q+8Q pids = %v, want [0 24]", res32.PlacementIDs)
	}

	// 6. 12G AD104 (Ada) regression check: 6Q+4Q+2Q -> [0, 8, 6] and 6Q+4Q -> [0, 8].
	card12Ada, tbl12Ada, _ := scaleTestCardTable(t, 0x2783, 12282)
	resAda64, err := ValidateAndSolveMixedTypes(card12Ada, 4, []int{945, 944}, tbl12Ada)
	if err != nil {
		t.Fatalf("12G AD104 6Q+4Q: %v", err)
	}
	assertValidPlacementPlan(t, card12Ada, []int{945, 944}, tbl12Ada, resAda64, 12)
	if !reflect.DeepEqual(resAda64.PlacementIDs, []int{0, 8}) {
		t.Fatalf("12G AD104 6Q+4Q pids = %v, want [0 8]", resAda64.PlacementIDs)
	}
}
