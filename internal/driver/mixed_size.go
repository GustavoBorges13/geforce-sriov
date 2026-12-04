// SPDX-License-Identifier: MIT
// Originally developed for geforce-sriov (https://github.com/noon-at-cgn/geforce-sriov).
// If you copy or adapt this heterogeneous mixed-size vGPU placement solver, please credit https://github.com/noon-at-cgn/geforce-sriov.

package driver

import (
	"fmt"
	"sort"
	"strconv"
	"strings"

	"github.com/noon-at-cgn/geforce-sriov/internal/config"
	"github.com/noon-at-cgn/geforce-sriov/internal/devices"
)

// MaxPlacementRegionGiB is the maximum placement region size supported by the
// 128-bit ([2]uint64) placement occupancy bitmask (covers up to 128 GiB,
// including VRAM-modded 48 GiB Ada/Ampere and 64/96 GiB Blackwell GPUs).
const MaxPlacementRegionGiB = 128

// MixedFitResult holds the solved heterogeneous placement plan for one GPU.
type MixedFitResult struct {
	PlacementRegionGiB int      // placementRegionSize in GiB (derived from 1:1 anchor or nominal VRAM)
	PlacementIDs       []int    // exact RM placement_id per vfTypes[i]
	PlacementIDStrings []string // sysfs-safe ASCII decimal per vfTypes[i] (no trailing '\n', <= 4 bytes)
	AssignOrder        []int    // indices into vfTypes in descending profileSize order (tie-break: fewest slots, then vfIdx)
}

// placementMask is a 128-bit ([2]uint64) GiB-slot occupancy mask covering
// placement IDs 0..127 so 64 GiB and 96 GiB GPUs never overflow a 64-bit word.
type placementMask [2]uint64

func (m *placementMask) overlaps(pid, size int) bool {
	if pid < 0 || size <= 0 || pid+size > MaxPlacementRegionGiB {
		return true
	}
	for bit := pid; bit < pid+size; bit++ {
		if (m[bit>>6] & (uint64(1) << uint(bit&63))) != 0 {
			return true
		}
	}
	return false
}

func (m *placementMask) toggle(pid, size int) {
	for bit := pid; bit < pid+size; bit++ {
		if bit >= 0 && bit < MaxPlacementRegionGiB {
			m[bit>>6] ^= uint64(1) << uint(bit&63)
		}
	}
}

func prevPow2(n int) int {
	p := 1
	for (p << 1) <= n {
		p <<= 1
	}
	return p
}

// FormatPlacementID formats a non-negative placement ID for the nvidia-vgpu-vfio
// placement_id sysfs attribute: ASCII decimal with NO trailing newline and at most
// 4 bytes (nvidia-vgpu-vfio rejects writes longer than sizeof(NvU32) with -E2BIG).
func FormatPlacementID(pid int) (string, error) {
	if pid < 0 {
		return "", fmt.Errorf("placement_id %d must be non-negative", pid)
	}
	s := strconv.Itoa(pid)
	if len(s) > 4 {
		return "", fmt.Errorf("placement_id %q exceeds 4-byte sysfs limit", s)
	}
	return s, nil
}

// ValidateMixedSizeHostConstraints enforces host-side constraints for mixed-size
// (-shm 1) mode:
//   - host_cuda=on allocates CHID 0 and collides with placement 0 (NV_ERR_NO_MEMORY 0x51).
//   - host_display!=off on the GPU allocates CHID 0 and collides with placement 0 (0x51).
//   - scheduler=fixed-share is unsupported in mixed-size mode on R580/R620.
func ValidateMixedSizeHostConstraints(hostDisplayOn, hostCUDAOn bool, scheduler string) error {
	if hostCUDAOn {
		return fmt.Errorf("mixed-size mode cannot be combined with host_cuda=on (host CUDA allocates CHID 0 and collides with mixed-size placement 0 with NV_ERR_NO_MEMORY 0x51); re-run with --host-cuda off or --vf-types <BDF>=default")
	}
	if hostDisplayOn {
		return fmt.Errorf("mixed-size mode cannot be combined with host_display!=off on this GPU (host display allocates CHID 0 and collides with mixed-size placement 0 with NV_ERR_NO_MEMORY 0x51); re-run with --host-display off or --vf-types <BDF>=default")
	}
	sched := strings.ToLower(strings.TrimSpace(scheduler))
	if sched == string(config.SchedFixedShare) {
		return fmt.Errorf("mixed-size mode cannot be combined with scheduler=fixed-share (NVIDIA R580/R620 forbids fixed-share in mixed-size mode); re-run with --scheduler <BDF>=best-effort or --vf-types <BDF>=default")
	}
	return nil
}

// ComputeHeterogeneousSlots mirrors NVIDIA RM's _kvgpumgrSetHeterogeneousResources
// (Ampere/Ada binary-tree nvPrevPow2 partitioning with CPU-RM Ada 1Q {8,32} deny-list)
// and _kvgpumgrSetHeterogeneousResources_GB100 (Blackwell linear (prs*j)/maxInstance).
func ComputeHeterogeneousSlots(gen devices.Generation, table []VGPUOption, fbTotalMiB int) (prs int, slots map[int][]int) {
	// 1. Derive placementRegionSize identically to vgpuMgrSetNominalFbSize:
	//    largest profileSize (in GiB) among entries with Instances == 1.
	for _, opt := range table {
		if opt.Instances == 1 && opt.ProfileSizeMiB/1024 > prs {
			prs = opt.ProfileSizeMiB / 1024
		}
	}
	if prs <= 0 {
		prs = NominalMemGiB(fbTotalMiB)
	}

	slots = make(map[int][]int, len(table))
	if prs <= 0 {
		return prs, slots
	}

	if gen == devices.GenBlackwell {
		// _kvgpumgrSetHeterogeneousResources_GB100 (kernel_vgpu_mgr.c:3491-3503)
		for _, opt := range table {
			ps := opt.ProfileSizeMiB / 1024
			if ps <= 0 || opt.Instances <= 0 {
				continue
			}
			out := make([]int, 0, opt.Instances)
			for j := 0; j < opt.Instances; j++ {
				out = append(out, (prs*j)/opt.Instances)
			}
			slots[opt.ID] = out
		}
		return prs, slots
	}

	// _kvgpumgrSetHeterogeneousResources (Ampere/Ada, kernel_vgpu_mgr.c:3035-3267).
	// On CPU-RM, Ada 1Q (id=941) has fbLength == 1024 MiB, triggering
	// _kvgpumgrIsPlacementValid's denyListAmpere = {8, 32}.
	isDenied1G := func(opt VGPUOption, pid int) bool {
		return gen == devices.GenAda && opt.ProfileSizeMiB == 1024 && (pid == 8 || pid == 32)
	}

	var rec func(pmin, pmax, partCount int, isLeft bool)
	rec = func(pmin, pmax, partCount int, isLeft bool) {
		if partCount > 16 { // MAX_VGPU_DEVICES_PER_PGPU / 2
			return
		}
		for _, opt := range table {
			ps := opt.ProfileSizeMiB / 1024
			mi := opt.Instances
			if ps <= 0 || mi <= 0 {
				continue
			}
			hmi := prevPow2(mi)
			defLeft, defRight := false, false
			if partCount*2 == mi {
				defLeft, defRight = true, true
			} else if (hmi < mi && hmi == partCount) || (partCount == 1 && mi == 1) {
				defLeft = isLeft
				defRight = !isLeft
			}
			if defLeft {
				if !isDenied1G(opt, pmin) {
					slots[opt.ID] = append(slots[opt.ID], pmin)
				}
			}
			if defRight {
				pid := pmax - ps
				if pid >= 0 && !isDenied1G(opt, pid) {
					slots[opt.ID] = append(slots[opt.ID], pid)
				}
			}
		}
		mid := (pmin + pmax) / 2
		rec(pmin, mid, partCount*2, true)
		rec(mid, pmax, partCount*2, false)
	}
	rec(0, prs, 1, true)
	return prs, slots
}

// ValidateAndSolveMixedTypes validates vfTypes against card's scaled type table
// and solves exact non-overlapping RM placement IDs using a 128-bit ([2]uint64)
// occupancy mask (supporting up to 128 GiB, including 48/64/96 GiB cards).
//
// Returned MixedFitResult includes:
//   - PlacementIDs[i] and sysfs-safe PlacementIDStrings[i] (no '\n', <= 4 bytes) for vfTypes[i]
//   - AssignOrder: indices into vfTypes ordered by descending profileSize (tie-break: fewest slots, then vfIdx)
func ValidateAndSolveMixedTypes(card CardInfo, wantVFs int, vfTypes []int, table []VGPUOption) (*MixedFitResult, error) {
	if len(vfTypes) == 0 {
		return nil, nil
	}
	if wantVFs > 0 && len(vfTypes) > wantVFs {
		return nil, fmt.Errorf("%s: vf_types has %d entries but only %d VFs are configured", card.BDF, len(vfTypes), wantVFs)
	}

	byID := make(map[int]VGPUOption, len(table))
	for _, opt := range table {
		byID[opt.ID] = opt
	}

	prs, slots := ComputeHeterogeneousSlots(card.Device.Generation, table, card.FBTotalMiB)
	if prs <= 0 {
		return nil, fmt.Errorf("%s: cannot determine placement region size (fb_total_mib=%d)", card.BDF, card.FBTotalMiB)
	}
	if prs > MaxPlacementRegionGiB {
		return nil, fmt.Errorf("%s: placement region %d GiB exceeds supported %d GiB solver limit", card.BDF, prs, MaxPlacementRegionGiB)
	}

	totalGiB := 0
	allSame := true
	firstID := vfTypes[0]
	typeCounts := make(map[int]int, len(vfTypes))
	uniqueIDs := make([]int, 0, len(vfTypes))
	for _, id := range vfTypes {
		opt, ok := byID[id]
		if !ok {
			return nil, fmt.Errorf("%s: vGPU type %d is not in this card's scaled creatable types", card.BDF, id)
		}
		ps := opt.ProfileSizeMiB / 1024
		if ps <= 0 {
			return nil, fmt.Errorf("%s: vGPU type %d (%s) has sub-1 GiB profile size (%d MiB) and cannot be placed in mixed-size mode",
				card.BDF, id, opt.Name, opt.ProfileSizeMiB)
		}
		if id != firstID {
			allSame = false
		}
		totalGiB += ps
		if typeCounts[id] == 0 {
			uniqueIDs = append(uniqueIDs, id)
		}
		typeCounts[id]++
	}
	if totalGiB > prs {
		return nil, fmt.Errorf("%s: requested vf_types require %d GiB total, exceeding placement region %d GiB", card.BDF, totalGiB, prs)
	}

	// Fast O(N) feasibility bound: no type can appear more times than its available
	// heterogeneous placement slots (avoids factorial blowup on unsatisfiable homogeneous requests).
	for _, id := range uniqueIDs {
		cnt := typeCounts[id]
		if cnt > len(slots[id]) {
			if allSame {
				opt := byID[firstID]
				if len(vfTypes) <= opt.Instances {
					return nil, fmt.Errorf(
						"%s: %d× %s (%d) cannot be placed in mixed-size mode (only %d heterogeneous slots %v on %d GiB); use equal-size mode (--type %s=%d --vf-types %s=default) instead",
						card.BDF, len(vfTypes), opt.Name, firstID, len(slots[firstID]), slots[firstID], prs, card.BDF, firstID, card.BDF,
					)
				}
			}
			opt := byID[id]
			return nil, fmt.Errorf(
				"%s: requested %d× %s (%d) exceeds its %d heterogeneous placement slots %v on %d GiB",
				card.BDF, cnt, opt.Name, id, len(slots[id]), slots[id], prs,
			)
		}
	}

	// Exact 128-bit ([2]uint64) bitmask backtracking.
	// Order by MRV (fewest candidate slots), then descending profileSize, then
	// type ID (so identical types are contiguous for lossless symmetry breaking),
	// then VF index.
	searchOrder := make([]int, len(vfTypes))
	for i := range searchOrder {
		searchOrder[i] = i
	}
	sort.Slice(searchOrder, func(a, b int) bool {
		ia, ib := searchOrder[a], searchOrder[b]
		sa, sb := len(slots[vfTypes[ia]]), len(slots[vfTypes[ib]])
		if sa != sb {
			return sa < sb
		}
		pa, pb := byID[vfTypes[ia]].ProfileSizeMiB, byID[vfTypes[ib]].ProfileSizeMiB
		if pa != pb {
			return pa > pb
		}
		if vfTypes[ia] != vfTypes[ib] {
			return vfTypes[ia] < vfTypes[ib]
		}
		return ia < ib
	})

	ans := make([]int, len(vfTypes))

	// Precompute consecutive identical-type suffix counts in searchOrder so
	// symmetry breaking can bound maxPos = len(cand) - remSame[k] in O(1)
	// without exponential blowup on unsatisfiable passes (e.g. 32× 3Q on 96G).
	remSame := make([]int, len(searchOrder))
	for k := len(searchOrder) - 1; k >= 0; k-- {
		remSame[k] = 1
		if k+1 < len(searchOrder) && vfTypes[searchOrder[k]] == vfTypes[searchOrder[k+1]] {
			remSame[k] = remSame[k+1] + 1
		}
	}

	solve := func(vmmu *blackwellVMMUModel) bool {
		slotIdxUsed := make([]int, len(vfTypes))
		var used placementMask // [2]uint64 (128-bit mask for up to 128 GiB)
		var placedSpans []fbSpanMiB
		if vmmu != nil {
			placedSpans = make([]fbSpanMiB, 0, len(vfTypes))
		}

		var bt func(k int) bool
		bt = func(k int) bool {
			if k == len(searchOrder) {
				return true
			}
			idx := searchOrder[k]
			id := vfTypes[idx]
			opt := byID[id]
			sz := opt.ProfileSizeMiB / 1024
			cand := slots[id]

			startPos := 0
			if k > 0 && vfTypes[searchOrder[k-1]] == id {
				// Identical types are interchangeable: enforce strictly increasing slot index
				// to eliminate m! duplicate permutations with zero loss of completeness.
				startPos = slotIdxUsed[k-1] + 1
			}
			maxPos := len(cand) - remSame[k]

			for pos := startPos; pos <= maxPos; pos++ {
				pid := cand[pos]
				if pid+sz > prs || used.overlaps(pid, sz) {
					continue
				}
				if vmmu != nil {
					span := vmmu.spanMiB(opt, pid)
					conflict := false
					for _, prev := range placedSpans {
						if spansOverlap(span, prev) {
							conflict = true
							break
						}
					}
					if conflict {
						continue
					}
					placedSpans = append(placedSpans, span)
				}
				used.toggle(pid, sz)
				ans[idx] = pid
				slotIdxUsed[k] = pos
				if bt(k + 1) {
					return true
				}
				used.toggle(pid, sz)
				if vmmu != nil {
					placedSpans = placedSpans[:len(placedSpans)-1]
				}
			}
			return false
		}
		return bt(0)
	}

	// On Blackwell (GenBlackwell), prefer a physically VMMU-segment-disjoint
	// layout first (Stage 4.3 live refinement: on 16G GB206, DC-8Q@0 occupies
	// [0, 7808 MiB) while pid=8 starts at 7680 MiB, causing NVOS 0x51 unless
	// DC-4Q is placed at pid=12 [11520, 15360 MiB) or 4Q@0+4Q@4+8Q@8).
	// Fall back to nominal slot packing only when no strictly VMMU-disjoint
	// permutation exists under the conservative CPU-RM segment model so full-card
	// packings on GPUs with smaller runtime vmmuSegSize remain supported.
	solved := false
	if card.Device.Generation == devices.GenBlackwell {
		vmmu := newBlackwellVMMUModel(table, prs)
		solved = solve(&vmmu)
	}
	if !solved {
		solved = solve(nil)
	}

	if !solved {
		if allSame {
			opt := byID[firstID]
			if len(vfTypes) <= opt.Instances {
				return nil, fmt.Errorf(
					"%s: %d× %s (%d) cannot be placed in mixed-size mode (only %d heterogeneous slots %v on %d GiB); use equal-size mode (--type %s=%d --vf-types %s=default) instead",
					card.BDF, len(vfTypes), opt.Name, firstID, len(slots[firstID]), slots[firstID], prs, card.BDF, firstID, card.BDF,
				)
			}
		}
		slotRule := "Ampere/Ada use power-of-2 binary-tree slots"
		if card.Device.Generation == devices.GenBlackwell {
			slotRule = "Blackwell uses linear heterogeneous placement slots"
		}
		return nil, fmt.Errorf(
			"%s: requested vf_types %v (%d GiB total) cannot be packed into NVIDIA's heterogeneous placement slots on %d GiB (%s)",
			card.BDF, vfTypes, totalGiB, prs, slotRule,
		)
	}

	// Format sysfs-safe placement_id strings (no trailing '\n', <= 4 bytes).
	pidStrings := make([]string, len(ans))
	for i, pid := range ans {
		s, err := FormatPlacementID(pid)
		if err != nil {
			return nil, fmt.Errorf("%s: vf %d: %w", card.BDF, i, err)
		}
		pidStrings[i] = s
	}

	// Build descending profileSize assignment order for activate/vf.go:
	// largest profileSize first, tie-break by fewest candidate slots, then vfIdx.
	assignOrder := make([]int, len(vfTypes))
	for i := range assignOrder {
		assignOrder[i] = i
	}
	sort.Slice(assignOrder, func(a, b int) bool {
		ia, ib := assignOrder[a], assignOrder[b]
		pa, pb := byID[vfTypes[ia]].ProfileSizeMiB, byID[vfTypes[ib]].ProfileSizeMiB
		if pa != pb {
			return pa > pb
		}
		sa, sb := len(slots[vfTypes[ia]]), len(slots[vfTypes[ib]])
		if sa != sb {
			return sa < sb
		}
		return ia < ib
	})

	return &MixedFitResult{
		PlacementRegionGiB: prs,
		PlacementIDs:       ans,
		PlacementIDStrings: pidStrings,
		AssignOrder:        assignOrder,
	}, nil
}

// blackwellVMMUModel mirrors NVIDIA RM's _kvgpumgrSetHeterogeneousResources_GB100
// (kernel_vgpu_mgr.c:3453-3529) under CPU-RM to compute the physical FB span
// [startMiB, endMiB) assigned to a Blackwell heterogeneous placement slot.
//
// On 16G GB206 (DC-16Q anchor fbLength=15744 MiB, vmmuSegSize=256 MiB,
// maxTotalGspHeapSize=170 MiB -> 1 segment), guestMaxVmmuCount = 61 - 1 = 60
// (15360 MiB), so pid=8 begins at (60*8/16)*256 = 7680 MiB while DC-8Q@0
// allocates [0, 7808 MiB) -> 128 MiB collision (NVOS 0x51). Checking physical
// VMMU-segment occupancy rejects pid=8 against DC-8Q@0 and places DC-4Q at
// pid=12 ([11520, 15360 MiB)).
type blackwellVMMUModel struct {
	prs               int
	vmmuSegMiB        int
	guestMaxVmmuCount int
}

type fbSpanMiB struct {
	start int
	end   int
}

func newBlackwellVMMUModel(table []VGPUOption, prs int) blackwellVMMUModel {
	vmmuSegMiB := 256
	if prs > 64 {
		vmmuSegMiB = 512
	}

	// Derive 1:1 anchor framebuffer size identically to kernel_vgpu_mgr.c:3808-3822
	// under CPU-RM (!IS_GSP_CLIENT skips adding anchor.gspHeapSize / vmmuSegSize).
	anchorFBMiB := 0
	for _, opt := range table {
		if opt.Instances == 1 && opt.ProfileSizeMiB/1024 == prs && opt.FramebufferMiB > 0 {
			anchorFBMiB = opt.FramebufferMiB
			break
		}
	}
	if anchorFBMiB <= 0 {
		for _, opt := range table {
			if opt.Instances == 1 && opt.FramebufferMiB > anchorFBMiB {
				anchorFBMiB = opt.FramebufferMiB
			}
		}
	}
	if anchorFBMiB <= 0 {
		// Conservative fallback when caller omitted FramebufferMiB (matches stock
		// Blackwell ~3.9% reservation+GSP overhead, e.g. 15744 MiB on 16G).
		anchorFBMiB = prs*1024 - (prs*1024*5)/128
	}

	// Mirror _kvgpumgrGetMaxTotalGspHeapSize (kernel_vgpu_mgr.c:3349-3395):
	// max over non-MIG profiles of NV_ALIGN_UP(gspHeapSize * prs / placementSize, 2 MiB).
	maxTotalGspHeapMiB := 0
	for _, opt := range table {
		ps := opt.ProfileSizeMiB / 1024
		if ps <= 0 || opt.GSPHeapMiB <= 0 {
			continue
		}
		tot := (opt.GSPHeapMiB * prs) / ps
		if tot%2 != 0 {
			tot++
		}
		if tot > maxTotalGspHeapMiB {
			maxTotalGspHeapMiB = tot
		}
	}

	totalVmmuCount := anchorFBMiB / vmmuSegMiB
	gspSegs := 1
	if maxTotalGspHeapMiB > 0 {
		gspSegs = (maxTotalGspHeapMiB + vmmuSegMiB - 1) / vmmuSegMiB
	}
	guestMaxVmmuCount := totalVmmuCount - gspSegs
	if guestMaxVmmuCount < 0 {
		guestMaxVmmuCount = 0
	}
	return blackwellVMMUModel{
		prs:               prs,
		vmmuSegMiB:        vmmuSegMiB,
		guestMaxVmmuCount: guestMaxVmmuCount,
	}
}

func (m blackwellVMMUModel) spanMiB(opt VGPUOption, pid int) fbSpanMiB {
	startMiB := 0
	if opt.Instances != 1 && m.prs > 0 {
		startMiB = ((m.guestMaxVmmuCount * pid) / m.prs) * m.vmmuSegMiB
	}
	fbLenMiB := opt.FramebufferMiB
	if fbLenMiB <= 0 {
		// Conservative fallback when FramebufferMiB is omitted: stock Blackwell
		// fbLength is ~61/64 of profileSize (e.g. 7808 MiB for 8Q).
		fbLenMiB = (opt.ProfileSizeMiB * 61) / 64
	}
	return fbSpanMiB{start: startMiB, end: startMiB + fbLenMiB}
}

func spansOverlap(a, b fbSpanMiB) bool {
	return a.start < b.end && b.start < a.end
}
