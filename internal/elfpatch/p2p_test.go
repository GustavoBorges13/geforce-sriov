// SPDX-License-Identifier: MIT

package elfpatch

import (
	"bytes"
	"crypto/sha256"
	"debug/elf"
	"encoding/binary"
	"encoding/hex"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

// addSyntheticP2P appends minimal valid x86_64 instruction sequences for all 10
// R620 P2P rows (E1-E10, 11 sites total) to b.
func addSyntheticP2P(b *relBuilder) {
	b.padText(16)
	// E1: p2p-kbus-mask
	e1Off := b.addText(append([]byte(nil), p2pKbusMaskCode...))
	b.addFunc("_nv_kbus_init", e1Off, len(p2pKbusMaskCode))

	b.padText(16)
	// E2: p2p-kbus-disp
	e2Off := b.addText(append([]byte(nil), p2pKbusDispCode...))
	b.addFunc("_nv_kbus_disp", e2Off, len(p2pKbusDispCode))

	b.padText(16)
	// E3: p2p-vma-mask
	e3Off := b.addText(append([]byte(nil), p2pVMAMaskCode...))
	b.addFunc("_nv_vma_init", e3Off, len(p2pVMAMaskCode))

	b.padText(16)
	// E4: p2p-vgx-bar1 (calls os_is_vgx_hyper directly, jne -> mov $0x56,%eax)
	vgxSym := uint32(0)
	for i, s := range b.syms {
		if s.name == "os_is_vgx_hyper" {
			vgxSym = uint32(i + 1)
			break
		}
	}
	if vgxSym == 0 {
		vgxSym = b.addUndef("os_is_vgx_hyper")
	}
	var e4Buf []byte
	e4Buf = append(e4Buf, 0x4c, 0x8b, 0xb3, 0x60, 0x05, 0x00, 0x00) // mov 0x560(%rbx), %r14
	callRel := len(e4Buf)
	e4Buf = append(e4Buf, 0xe8, 0x00, 0x00, 0x00, 0x00) // call os_is_vgx_hyper
	e4Buf = append(e4Buf, 0x84, 0xc0)                   // test %al,%al
	brPos := len(e4Buf)
	e4Buf = append(e4Buf, 0x75, 0x00)                               // jne target (filled below)
	e4Buf = append(e4Buf, 0x4c, 0x89, 0xe7, 0xe8, 0, 0, 0, 0)       // mov %r12,%rdi; call ...
	e4Buf = append(e4Buf, 0x84, 0xc0, 0x75, 0x10)                   // test %al,%al; jne ...
	e4Buf = append(e4Buf, 0x83, 0xf8, 0x01, 0x83, 0xf8, 0x02, 0xc3) // cmp $1,%eax; cmp $2,%eax; ret
	tgtPos := len(e4Buf)
	e4Buf[brPos+1] = byte(tgtPos - (brPos + 2))
	e4Buf = append(e4Buf, 0xb8, 0x56, 0x00, 0x00, 0x00, 0xc3) // mov $0x56,%eax; ret
	e4Off := b.addText(e4Buf)
	b.addRelaText(uint64(e4Off+callRel+1), elf.R_X86_64_PC32, vgxSym, -4)
	b.addFunc("_nv_kbus_static_bar1", e4Off, len(e4Buf))

	b.padText(16)
	// E5: p2p-status-clean
	roForceOff := b.addRodataStr("ForceP2P")
	roSym := b.addSym(synthSym{name: ".rodata", typ: elf.STT_SECTION, bind: elf.STB_LOCAL, shndx: 2})
	var e5Buf []byte
	e5Buf = append(e5Buf, 0xc7, 0x86, 0x80, 0x03, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff) // movl $0xffffffff, 0x380(%rsi)
	strRefRel := len(e5Buf)
	e5Buf = append(e5Buf, 0x48, 0xc7, 0xc6, 0x00, 0x00, 0x00, 0x00) // mov $.rodata, %rsi
	e5Buf = append(e5Buf, 0x85, 0xc0, 0x75, 0x1b)                   // test %eax,%eax; jne +0x1b
	e5Buf = append(e5Buf, buildP2PStatusStockBytes(0x380, 0x36a, 0x36b)...)
	e5Buf = append(e5Buf, 0xc3)
	e5Off := b.addText(e5Buf)
	b.addRelaText(uint64(e5Off+strRefRel+3), elf.R_X86_64_32S, roSym, int64(roForceOff))
	b.addFunc("_nv_kbif_overrides", e5Off, len(e5Buf))

	b.padText(16)
	// E6: p2p-cap-allow
	var e6Buf []byte
	e6Buf = append(e6Buf, 0x66, 0x44, 0x89, 0x46, 0x03)                         // mov %r8w, 0x3(%rsi)
	e6Buf = append(e6Buf, 0x41, 0x80, 0xbc, 0x24, 0x76, 0x54, 0x00, 0x00, 0x00) // cmpb $0, 0x5476(%r12)
	e6Buf = append(e6Buf, 0x0f, 0x85, 0x99, 0x00, 0x00, 0x00)                   // jne ...
	e6Buf = append(e6Buf, 0x41, 0x80, 0xbc, 0x24, 0x73, 0x54, 0x00, 0x00, 0x00) // cmpb $0, 0x5473(%r12) [E6 site]
	e6Buf = append(e6Buf, 0x74, 0x2e)                                           // je ...
	e6Buf = append(e6Buf, 0x41, 0x80, 0xbc, 0x24, 0xa3, 0x55, 0x00, 0x00, 0x00) // cmpb $0, 0x55a3(%r12)
	e6Buf = append(e6Buf, 0x74, 0x20)                                           // je ...
	e6Buf = append(e6Buf, bytes.Repeat([]byte{0x90}, 0x30)...)                  // intermediate checks
	e6Buf = append(e6Buf, p2pCapAllowDCTuple...)                                // DataCenter OK tuple
	e6Buf = append(e6Buf, 0xaa, 0xc3)
	e6Off := b.addText(e6Buf)
	b.addFunc("_nv_ctrl_20800ab8", e6Off, len(e6Buf))

	b.padText(16)
	// E7a + E7b: p2p-cross-gen
	var e7Buf []byte
	e7Buf = append(e7Buf, 0x66, 0x81, 0xbe, 0x6e, 0x28, 0x00, 0x00, 0x86, 0x80) // cmpw $0x8086, 0x286e(%rsi)
	e7Buf = append(e7Buf, 0x0f, 0x84, 0x10, 0x01, 0x00, 0x00)                   // je ...
	e7Buf = append(e7Buf, 0x4d, 0x85, 0xe4, 0x0f, 0x84, 0x00, 0x01, 0x00, 0x00) // test %r12,%r12; je ...
	// arch compare
	e7Buf = append(e7Buf, 0x8b, 0x86, 0x84, 0x0e, 0x00, 0x00)             // mov 0xe84(%rsi), %eax
	e7Buf = append(e7Buf, 0x41, 0x39, 0x84, 0x24, 0x84, 0x0e, 0x00, 0x00) // cmp %eax, 0xe84(%r12)
	e7aPos := len(e7Buf)
	e7Buf = append(e7Buf, 0x0f, 0x85, 0, 0, 0, 0) // jne reject [E7a]
	// impl compare
	e7Buf = append(e7Buf, 0x8b, 0x86, 0x88, 0x0e, 0x00, 0x00)             // mov 0xe88(%rsi), %eax
	e7Buf = append(e7Buf, 0x41, 0x39, 0x84, 0x24, 0x88, 0x0e, 0x00, 0x00) // cmp %eax, 0xe88(%r12)
	e7bPos := len(e7Buf)
	e7Buf = append(e7Buf, 0x0f, 0x85, 0, 0, 0, 0) // jne reject [E7b]
	// IsMobile compare (kept intact)
	e7Buf = append(e7Buf, 0x0f, 0xb6, 0x86, 0x8a, 0x0a, 0x00, 0x00)       // movzbl 0xa8a(%rsi), %eax
	e7Buf = append(e7Buf, 0x41, 0x38, 0x84, 0x24, 0x8a, 0x0a, 0x00, 0x00) // cmp %al, 0xa8a(%r12)
	e7Buf = append(e7Buf, 0x0f, 0x85, 0x40, 0x00, 0x00, 0x00)             // jne ...
	rejectPos := len(e7Buf)
	e7Buf = append(e7Buf, 0xc3)
	binary.LittleEndian.PutUint32(e7Buf[e7aPos+2:e7aPos+6], uint32(rejectPos-(e7aPos+6)))
	binary.LittleEndian.PutUint32(e7Buf[e7bPos+2:e7bPos+6], uint32(rejectPos-(e7bPos+6)))
	e7Off := b.addText(e7Buf)
	b.addFunc("_nv_p2p_caps_status", e7Off, len(e7Buf))

	b.padText(16)
	// E8: p2p-cpu-allow
	var e8Buf []byte
	e8Buf = append(e8Buf, p2pCPUAllowCode...)
	e8Buf = append(e8Buf, 0x00, 0x00, 0xff, 0xff) // tail of jne rel32
	e8Buf = append(e8Buf, p2pConnBar1Store...)    // movl $2, (%rax)
	e8Buf = append(e8Buf, 0xc3)
	e8Off := b.addText(e8Buf)
	b.addFunc("_nv_p2p_host_cpu", e8Off, len(e8Buf))

	b.padText(16)
	// E9: p2p-hshub-ada
	e9Off := b.addText(append([]byte(nil), p2pHshubAdaCode...))
	b.addFunc("_nv_hshub_init", e9Off, len(p2pHshubAdaCode))

	b.padText(16)
	// E10 decoy (vgpuGetCallingContextPlugin sibling: no shr/and/cmp/jne immediately before NV_OK).
	var e10Decoy []byte
	e10Decoy = append(e10Decoy, 0x48, 0x8b, 0x82, 0xf0, 0x02, 0x00, 0x00, 0x48, 0x85, 0xc0, 0x74, 0x30, 0x49, 0x89, 0x04, 0x24)
	decoyOK := len(e10Decoy)
	e10Decoy = append(e10Decoy, 0x31, 0xc0, 0x48, 0x83, 0xc4, 0x08, 0x5b, 0x41, 0x5c, 0xc3, 0x0f, 0x1f, 0x00)
	e10Decoy = append(e10Decoy, 0x80, 0xbb, 0x7e, 0x54, 0x00, 0x00, 0x00) // cmpb $0, 0x547e(%rbx)
	decoyBr1 := len(e10Decoy)
	e10Decoy = append(e10Decoy, 0x74, byte(int8(decoyOK-(decoyBr1+2))))   // je decoyOK
	e10Decoy = append(e10Decoy, 0x80, 0xbb, 0x7f, 0x54, 0x00, 0x00, 0x00) // cmpb $0, 0x547f(%rbx)
	decoyBr2 := len(e10Decoy)
	e10Decoy = append(e10Decoy, 0x75, byte(int8(decoyOK-(decoyBr2+2)))) // jne decoyOK
	e10Decoy = append(e10Decoy, 0xb8, 0x57, 0x00, 0x00, 0x00, 0xc3)     // mov $0x57, %eax; ret
	decoyOff := b.addText(e10Decoy)
	b.addFunc("_nv_vgpu_ctx_plugin", decoyOff, len(e10Decoy))

	b.padText(16)
	// E10: p2p-sriov-gfid (vgpuGetCallingContextHostVgpuDevice)
	var e10Buf []byte
	e10Buf = append(e10Buf, 0xc1, 0xe8, 0x0d, 0x83, 0xe0, 0x01, 0x38, 0xc2, 0x75, 0x30) // shr $0xd,%eax; and $1,%eax; cmp %al,%dl; jne ...
	e10OK := len(e10Buf)
	e10Buf = append(e10Buf, 0x31, 0xc0, 0x48, 0x83, 0xc4, 0x08, 0x5b, 0x41, 0x5c, 0xc3, 0x0f, 0x1f, 0x00) // xor %eax,%eax; epilogue; nop
	e10Buf = append(e10Buf, 0x41, 0x80, 0xbc, 0x24, 0x7e, 0x54, 0x00, 0x00, 0x00)                         // cmpb $0, 0x547e(%r12)
	e10Br1 := len(e10Buf)
	e10Buf = append(e10Buf, 0x74, byte(int8(e10OK-(e10Br1+2))))                   // je e10OK [E10 site]
	e10Buf = append(e10Buf, 0x41, 0x80, 0xbc, 0x24, 0x7f, 0x54, 0x00, 0x00, 0x00) // cmpb $0, 0x547f(%r12)
	e10Br2 := len(e10Buf)
	e10Buf = append(e10Buf, 0x75, byte(int8(e10OK-(e10Br2+2)))) // jne e10OK
	e10Buf = append(e10Buf, 0x90, 0x90, 0x90)                   // log/trace stub
	e10Buf = append(e10Buf, 0xb8, 0x57, 0x00, 0x00, 0x00, 0xc3) // mov $0x57, %eax; ret
	e10Off := b.addText(e10Buf)
	b.addFunc("_nv_vgpu_ctx_host_dev", e10Off, len(e10Buf))
}

func buildFullSynthetic620WithP2P() []byte {
	b := newRelBuilder()
	addSyntheticBaseline620(b)
	addSyntheticP2P(b)
	return b.build()
}

func addSyntheticBaseline620(b *relBuilder) {
	// Reuse existing synthetic builders from elfpatch_test.go via buildSynthetic620Object layout:
	// Build each baseline row cleanly.
	b.padText(16)
	// scheduler (620 6-byte form)
	sOff := b.addText(append([]byte(nil), schedulerCode620...))
	b.addFunc("_nv_sched_cb", sOff, len(schedulerCode620))

	b.padText(16)
	// module-gate
	vgxSym := b.addUndef("os_is_vgx_hyper")
	roGate := b.addRodataStr(gateRejectString)
	roSym := b.addSym(synthSym{name: ".rodata", typ: elf.STT_SECTION, bind: elf.STB_LOCAL, shndx: 2})
	var gate []byte
	gate = append(gate, 0xe8, 0, 0, 0, 0) // call os_is_vgx_hyper
	gate = append(gate, 0x84, 0xc0)       // test %al,%al
	gate = append(gate, 0x75, 0x02)       // jne +2
	gate = append(gate, 0x90, 0xc3)
	strOff := len(gate)
	gate = append(gate, 0x48, 0xc7, 0xc7, 0, 0, 0, 0, 0xc3)
	gOff := b.addText(gate)
	b.addRelaText(uint64(gOff+1), elf.R_X86_64_PC32, vgxSym, -4)
	b.addRelaText(uint64(gOff+strOff+3), elf.R_X86_64_32S, roSym, int64(roGate))
	b.addFunc("rm_is_supported_device", gOff, len(gate))

	b.padText(16)
	// vf-count
	cfgRead := b.addUndef("os_pci_read")
	var vf []byte
	vf = append(vf, 0xbe, 0xd8, 0x0b, 0x00, 0x00)
	vfCall0 := len(vf)
	vf = append(vf, 0xe8, 0, 0, 0, 0)
	vf = append(vf, 0x0f, 0xb7, 0x45, 0x06)
	vf = append(vf, 0x89, 0x83, 0x10, 0x00, 0x00, 0x00)
	vf = append(vf, 0xbe, 0xe0, 0x0b, 0x00, 0x00)
	var barCalls []int
	for _, bar := range [][]byte{
		{0xbe, 0xf0, 0x0b, 0x00, 0x00},
		{0xbe, 0xf4, 0x0b, 0x00, 0x00},
		{0xbe, 0xf8, 0x0b, 0x00, 0x00},
		{0xbe, 0xfc, 0x0b, 0x00, 0x00},
		{0xbe, 0x00, 0x0c, 0x00, 0x00},
	} {
		vf = append(vf, bar...)
		barCalls = append(barCalls, len(vf))
		vf = append(vf, 0xe8, 0, 0, 0, 0)
	}
	vfOff := b.addText(vf)
	b.addRelaText(uint64(vfOff+vfCall0+1), elf.R_X86_64_PC32, cfgRead, -4)
	for _, c := range barCalls {
		b.addRelaText(uint64(vfOff+c+1), elf.R_X86_64_PC32, cfgRead, -4)
	}
	b.addFunc("_nv_vf_info", vfOff, len(vf))

	b.padText(16)
	// ada-placement (620)
	pl := append([]byte(nil), placementCode620...)
	pl[10] = 0x45 // mov disp(%rbp), %rax -> reg 0
	pl[14] = 0x00 // base reg 0
	plOff := b.addText(pl)
	b.addFunc("_nv_placement", plOff, len(pl))

	b.padText(16)
	// ada-slot (620)
	var sl []byte
	sl = append(sl, slotCode620...)
	gspRel := len(sl)
	binary.LittleEndian.PutUint32(sl[2:6], uint32(gspRel-6))
	sl = append(sl, slotGsp620...)
	padNeeded := int(slotShapes[1].arm) - len(slotGsp620)
	sl = append(sl, bytes.Repeat([]byte{0x90}, padNeeded)...)
	sl = append(sl, slotFormulaStock...)
	slOff := b.addText(sl)
	b.addFunc("_nv_slot", slOff, len(sl))

	b.padText(16)
	// type-table-accept
	ac := append([]byte(nil), acceptCode...)
	ac[3] = 0x10
	ac[12] = 0x18
	ac[29] = 0x10
	acOff := b.addText(ac)
	b.addFunc("_nv_type_accept", acOff, len(ac))

	b.padText(16)
	// config-accept
	caOff := b.addText(append([]byte(nil), configAcceptCode...))
	b.addFunc("_nv_cfg_accept", caOff, len(configAcceptCode))

	b.padText(16)
	// display-idx39
	dispStubOff := b.addText([]byte{0xc3})
	dispStubSym := b.addFunc("_nv_disp_stub", dispStubOff, 1)
	b.padText(8)
	d39 := append([]byte(nil), idx39Code...)
	d39Off := b.addText(d39)
	b.addRelaText(uint64(d39Off+idx39CallOffset+1), elf.R_X86_64_PC32, dispStubSym, -4)
	b.addFunc("_nv_disp_idx39", d39Off, len(d39))
}

func TestP2PKernelRowsSynthetic(t *testing.T) {
	stock := buildFullSynthetic620WithP2P()

	// 1. p2p=off matches empty P2P bit-for-bit and emits 0 P2P sites.
	resEmpty, err := PatchObject(stock, PatchPlan{Major: 620, NeedVFCount: true})
	if err != nil {
		t.Fatalf("PatchObject(P2P=\"\"): %v", err)
	}
	resOff, err := PatchObject(stock, PatchPlan{Major: 620, NeedVFCount: true, P2P: "off"})
	if err != nil {
		t.Fatalf("PatchObject(P2P=off): %v", err)
	}
	if resEmpty.PatchsetHash != resOff.PatchsetHash || !bytes.Equal(resEmpty.Data, resOff.Data) {
		t.Fatalf("p2p=off must be 100%% identical to empty P2P")
	}
	for _, s := range resOff.Sites {
		if strings.HasPrefix(s.Name, "p2p-") {
			t.Fatalf("p2p=off unexpectedly included P2P site %s", s.Name)
		}
	}

	// 2. p2p=on applies 9 same-gen P2P sites (no p2p-cross-gen) and passes CompareText.
	resOn, err := PatchObject(stock, PatchPlan{Major: 620, NeedVFCount: true, P2P: "on"})
	if err != nil {
		t.Fatalf("PatchObject(P2P=on): %v", err)
	}
	if err := CompareText(stock, resOn.Data, resOn.Sites); err != nil {
		t.Fatalf("CompareText(P2P=on): %v", err)
	}
	p2pOnCount := 0
	for _, s := range resOn.Sites {
		if strings.HasPrefix(s.Name, "p2p-") {
			p2pOnCount++
			if s.Name == "p2p-cross-gen" || s.Name == "p2p-cross-gen-impl" {
				t.Fatalf("p2p=on must not include cross-gen site %s", s.Name)
			}
		}
	}
	if p2pOnCount != 9 {
		t.Fatalf("p2p=on P2P site count = %d, want 9", p2pOnCount)
	}

	// 3. p2p=cross applies all 11 P2P sites (9 same-gen + E7a + E7b) and passes CompareText.
	resCross, err := PatchObject(stock, PatchPlan{Major: 620, NeedVFCount: true, KeepBootDisplay: true, P2P: "cross"})
	if err != nil {
		t.Fatalf("PatchObject(P2P=cross): %v", err)
	}
	if err := CompareText(stock, resCross.Data, resCross.Sites); err != nil {
		t.Fatalf("CompareText(P2P=cross): %v", err)
	}
	p2pCrossCount := 0
	for _, s := range resCross.Sites {
		if strings.HasPrefix(s.Name, "p2p-") {
			p2pCrossCount++
		}
	}
	if p2pCrossCount != 11 {
		t.Fatalf("p2p=cross P2P site count = %d, want 11", p2pCrossCount)
	}

	// 4. Every P2P row inspects as Patched=true on resCross.Data and Patched=false on stock.
	for _, row := range P2PCrossGenRows {
		sStock, err := InspectRow(stock, row)
		if err != nil || sStock.Patched {
			t.Fatalf("InspectRow(%s) on stock: site=%+v err=%v", row, sStock, err)
		}
		sPatched, err := InspectRow(resCross.Data, row)
		if err != nil || !sPatched.Patched {
			t.Fatalf("InspectRow(%s) on patched: site=%+v err=%v", row, sPatched, err)
		}
	}

	// 5. R580 fails closed cleanly for p2p=on and p2p=cross.
	for _, mode := range []string{"on", "cross"} {
		_, err := PatchObject(stock, PatchPlan{Major: 580, NeedVFCount: true, P2P: mode})
		if err == nil || !strings.Contains(err.Error(), "R620+") {
			t.Fatalf("PatchObject(Major=580, P2P=%s) err = %v, want explicit R620+ refusal", mode, err)
		}
	}

	// 6. Partial edit on p2p-cross-gen (only E7a NOPed, E7b still stock) fails closed.
	partial := append([]byte(nil), stock...)
	sCross, err := InspectRow(stock, "p2p-cross-gen")
	if err != nil {
		t.Fatalf("InspectRow(p2p-cross-gen): %v", err)
	}
	copy(partial[sCross.FileOffset:sCross.FileOffset+6], bytes.Repeat([]byte{0x90}, 6))
	if _, err := InspectRow(partial, "p2p-cross-gen"); err == nil || !strings.Contains(err.Error(), "partly edited") {
		t.Fatalf("partial p2p-cross-gen edit should fail closed, got %v", err)
	}

	// 7. CLI `patch p2p list|inspect|apply` round-trip.
	tmp := t.TempDir()
	inPath := filepath.Join(tmp, "stock.o")
	outPath := filepath.Join(tmp, "p2p.o")
	if err := os.WriteFile(inPath, stock, 0o644); err != nil {
		t.Fatal(err)
	}
	var out, errBuf bytes.Buffer
	if rc := RunCLI([]string{"p2p", "list"}, &out, &errBuf); rc != 0 ||
		!strings.Contains(out.String(), "p2p-hshub-ada:") ||
		!strings.Contains(out.String(), "p2p-sriov-gfid:") {
		t.Fatalf("patch p2p list: rc=%d out=%q err=%q", rc, out.String(), errBuf.String())
	}
	out.Reset()
	errBuf.Reset()
	if rc := RunCLI([]string{"p2p", "inspect", inPath, "--mode", "cross"}, &out, &errBuf); rc != 0 ||
		!strings.Contains(out.String(), "row=p2p-cross-gen patched=0") ||
		!strings.Contains(out.String(), "row=p2p-sriov-gfid patched=0") {
		t.Fatalf("patch p2p inspect: rc=%d out=%q err=%q", rc, out.String(), errBuf.String())
	}
	out.Reset()
	errBuf.Reset()
	if rc := RunCLI([]string{"p2p", "apply", inPath, outPath, "--mode", "cross"}, &out, &errBuf); rc != 0 || !strings.Contains(out.String(), "sites=11") {
		t.Fatalf("patch p2p apply: rc=%d out=%q err=%q", rc, out.String(), errBuf.String())
	}
	out.Reset()
	errBuf.Reset()
	if rc := RunCLI([]string{"p2p", "inspect", outPath, "--mode", "cross"}, &out, &errBuf); rc != 0 ||
		!strings.Contains(out.String(), "row=p2p-cross-gen patched=1") ||
		!strings.Contains(out.String(), "row=p2p-sriov-gfid patched=1") {
		t.Fatalf("patch p2p inspect patched: rc=%d out=%q err=%q", rc, out.String(), errBuf.String())
	}
}

func TestP2PRealBinariesOfflineProof(t *testing.T) {
	if os.Getenv("GEFORCE_SRIOV_REAL_BIN_TEST") != "1" {
		t.Skip("set GEFORCE_SRIOV_REAL_BIN_TEST=1 to run offline proof against local NVIDIA objects")
	}

	shaHex := func(b []byte) string {
		sum := sha256.Sum256(b)
		return hex.EncodeToString(sum[:])
	}

	const (
		stock620Path  = "/ssd/620/host620/kernel/nvidia/nv-kernel.o_binary"
		wantStockSHA  = "39aa9c0bebc328fe15390b993d632b217c11130eff987fece755796a3792da1b"
		wantE1E9SHA   = "092498e4e7ce4bb5c4529628c4a6762a476936f401752a43339ef0df683dc92f"
		wantP2PSHA    = "f449b233624c65921331389ed15300c015960142ee51eda6387031b4fffdbb43"
		wantE10VA     = uint64(0x000d4c61)
		wantE10File   = uint64(0x000d4ca1)
		wantDiffBytes = 68
	)

	raw620, err := os.ReadFile(stock620Path)
	if err != nil {
		t.Fatalf("read %s: %v", stock620Path, err)
	}
	if got := shaHex(raw620); got != wantStockSHA {
		t.Fatalf("stock 620.70.04 sha256 = %s, want %s", got, wantStockSHA)
	}

	// Verify exact E10 (p2p-sriov-gfid) offset on stock 620.70.04.
	sE10Stock, err := InspectRow(raw620, "p2p-sriov-gfid")
	if err != nil {
		t.Fatalf("InspectRow(620.70.04, p2p-sriov-gfid): %v", err)
	}
	if sE10Stock.Patched || sE10Stock.TextOffset != wantE10VA || sE10Stock.FileOffset != wantE10File ||
		sE10Stock.Width != 1 || !bytes.Equal(sE10Stock.OldBytes, []byte{0x74}) || !bytes.Equal(sE10Stock.NewBytes, []byte{0xeb}) {
		t.Fatalf("620.70.04 p2p-sriov-gfid site = %+v, want VA=0x%x file=0x%x 74->eb", sE10Stock, wantE10VA, wantE10File)
	}
	t.Logf("620.70.04 p2p-sriov-gfid: func=%s VA=0x%08x file=0x%08x %x->%x",
		sE10Stock.Function, sE10Stock.TextOffset, sE10Stock.FileOffset, sE10Stock.OldBytes, sE10Stock.NewBytes)

	// 1. Exact byte-for-byte proof on 620.70.04 P2P-only cross mode (E1-E10, 11 sites, 68 differing bytes)!
	p2pRes, err := PatchObjectP2POnly(raw620, "cross")
	if err != nil {
		t.Fatalf("PatchObjectP2POnly(620.70.04, cross): %v", err)
	}
	diffBytes := 0
	for i := range raw620 {
		if raw620[i] != p2pRes.Data[i] {
			diffBytes++
		}
	}
	gotP2PSHA := shaHex(p2pRes.Data)
	t.Logf("620.70.04 P2P-only cross sha256 = %s (sites=%d diff_bytes=%d)", gotP2PSHA, len(p2pRes.Sites), diffBytes)
	if len(p2pRes.Sites) != 11 || diffBytes != wantDiffBytes {
		t.Fatalf("620.70.04 P2P-only cross sites=%d diff_bytes=%d, want 11 and %d", len(p2pRes.Sites), diffBytes, wantDiffBytes)
	}
	if gotP2PSHA != wantP2PSHA {
		t.Fatalf("620.70.04 P2P-only cross sha256 = %s, want %s", gotP2PSHA, wantP2PSHA)
	}
	// Mathematical delta check: reverting ONLY E10 at file 0x000d4ca1 reproduces exact E1-E9 SHA-256!
	e1e9Check := append([]byte(nil), p2pRes.Data...)
	e1e9Check[wantE10File] = 0x74
	if got := shaHex(e1e9Check); got != wantE1E9SHA {
		t.Fatalf("reverting E10 at 0x%x produced sha256 %s, want E1-E9 sha256 %s", wantE10File, got, wantE1E9SHA)
	}
	if err := CompareText(raw620, p2pRes.Data, p2pRes.Sites); err != nil {
		t.Fatalf("CompareText(620.70.04 P2P-only): %v", err)
	}
	for _, r := range P2PCrossGenRows {
		s, err := InspectRow(p2pRes.Data, r)
		if err != nil || !s.Patched {
			t.Fatalf("InspectRow(%s) on patched 620.70.04: site=%+v err=%v", r, s, err)
		}
	}

	// 2. Full 0.6.0 baseline + display-idx39 + p2p=cross (0 overlapping sites + CompareText).
	fullRes, err := PatchObject(raw620, PatchPlan{
		Major:           620,
		NeedVFCount:     true,
		KeepBootDisplay: true,
		P2P:             "cross",
	})
	if err != nil {
		t.Fatalf("PatchObject(620.70.04 full+cross): %v", err)
	}
	if err := CompareText(raw620, fullRes.Data, fullRes.Sites); err != nil {
		t.Fatalf("CompareText(620.70.04 full+cross): %v", err)
	}
	t.Logf("620.70.04 baseline+display+p2p=cross sha256 = %s (sites=%d)", shaHex(fullRes.Data), len(fullRes.Sites))

	// 3. 620.73.04 guest object portability check.
	if raw73, err := os.ReadFile("/ssd/cov-review/bin/620/nv-kernel.o_binary"); err == nil {
		sE10_73, err := InspectRow(raw73, "p2p-sriov-gfid")
		if err != nil || sE10_73.Patched {
			t.Fatalf("InspectRow(620.73.04, p2p-sriov-gfid): site=%+v err=%v", sE10_73, err)
		}
		t.Logf("620.73.04 p2p-sriov-gfid: func=%s VA=0x%08x file=0x%08x %x->%x",
			sE10_73.Function, sE10_73.TextOffset, sE10_73.FileOffset, sE10_73.OldBytes, sE10_73.NewBytes)
		res73, err := PatchObjectP2POnly(raw73, "cross")
		if err != nil {
			t.Fatalf("PatchObjectP2POnly(620.73.04): %v", err)
		}
		if err := CompareText(raw73, res73.Data, res73.Sites); err != nil {
			t.Fatalf("CompareText(620.73.04): %v", err)
		}
		sE10_73Patched, err := InspectRow(res73.Data, "p2p-sriov-gfid")
		if err != nil || !sE10_73Patched.Patched {
			t.Fatalf("InspectRow(620.73.04 patched, p2p-sriov-gfid): site=%+v err=%v", sE10_73Patched, err)
		}
		t.Logf("620.73.04 P2P-only cross sha256 = %s (sites=%d)", shaHex(res73.Data), len(res73.Sites))
	}

	// 4. 580.159.01 fail-closed check.
	if raw580, err := os.ReadFile("/home/nathan/workspace/vgpu_unlock/scratch/p2p580/nv-kernel.o_binary"); err == nil {
		_, err := PatchObject(raw580, PatchPlan{Major: 580, NeedVFCount: true, P2P: "on"})
		if err == nil {
			t.Fatalf("580.159.01 p2p=on must fail closed")
		}
		t.Logf("580.159.01 p2p=on fail-closed as expected: %v", err)
	}
}
