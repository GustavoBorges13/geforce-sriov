// SPDX-License-Identifier: MIT

package driver

import (
	"bytes"
	"context"
	"debug/elf"
	"encoding/binary"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"github.com/noon-at-cgn/geforce-sriov/internal/sys"
)

// buildSyntheticLibCUDA creates a minimal valid x86_64 ELF64 LE ET_DYN shared
// object with PT_LOAD, .text, .got, .dynsym (cuDeviceCanAccessPeer &
// cuCtxEnablePeerAccess), and .dynstr.
// predCount controls how many silicon-class predicates are reachable from both
// anchors (0 = absent, 1 = valid unique, 2 = ambiguous).
func buildSyntheticLibCUDA(t *testing.T, predCount int) []byte {
	t.Helper()
	const (
		ehdrSize  = 64
		phdrSize  = 56
		shdrSize  = 64
		textOff   = 0x1000
		gotOff    = 0x2000
		dynsymOff = 0x2100
		dynstrOff = 0x2200
		shstrOff  = 0x2300
		shoff     = 0x2400
		totalSz   = 0x2800
	)

	img := make([]byte, totalSz)
	le := binary.LittleEndian

	// Helper to emit a 620-shape silicon-class predicate body.
	makePred := func() []byte {
		var p []byte
		p = append(p, 0xf3, 0x0f, 0x1e, 0xfa)                               // endbr64
		p = append(p, 0x49, 0x8b, 0x84, 0x24, 0x50, 0x0c, 0x00, 0x00)       // mov 0xc50(%r12),%rax
		p = append(p, 0x49, 0x8b, 0x95, 0x50, 0x0c, 0x00, 0x00)             // mov 0xc50(%r13),%rdx
		p = append(p, 0x48, 0x39, 0xd0)                                     // cmp %rdx,%rax
		p = append(p, 0x74, 0x58)                                           // je +0x58  <-- patch site
		p = append(p, 0x48, 0x81, 0xfa, 0xc8, 0x00, 0x00, 0x00, 0x75, 0x08) // cmp $0xc8,%rdx; jne
		p = append(p, 0x48, 0x3d, 0xc0, 0x00, 0x00, 0x00, 0x74, 0x47)       // cmp $0xc0,%rax; je
		p = append(p, 0x48, 0x3d, 0xc8, 0x00, 0x00, 0x00, 0x75, 0x09)       // cmp $0xc8,%rax; jne
		p = append(p, 0x48, 0x81, 0xfa, 0xc0, 0x00, 0x00, 0x00, 0x74, 0x36) // cmp $0xc0,%rdx; je
		p = append(p, 0x83, 0xe0, 0xf0)                                     // and $0xfffffff0,%eax
		p = append(p, 0x48, 0x3d, 0xf0, 0x00, 0x00, 0x00, 0x75, 0x13)       // cmp $0xf0,%rax; jne
		p = append(p, 0x83, 0xe2, 0xf0)                                     // and $0xfffffff0,%edx
		p = append(p, 0x48, 0x81, 0xfa, 0xf0, 0x00, 0x00, 0x00, 0x74, 0x1f) // cmp $0xf0,%rdx; je
		p = append(p, 0xc3)                                                 // ret
		return p
	}

	// Layout inside .text (VA == file offset for simplicity, matching real libcuda):
	// +0x000: stub cuDeviceCanAccessPeer (ff 15 disp32 -> GOT[0])
	// +0x020: stub cuCtxEnablePeerAccess (ff 15 disp32 -> GOT[1])
	// +0x040: body B_can -> calls pred0 (and pred1 if predCount == 2)
	// +0x080: body B_en  -> calls helper_en
	// +0x0c0: helper_en  -> calls pred0 (and pred1 if predCount == 2)
	// +0x100: pred0 (if predCount >= 1)
	// +0x200: pred1 (if predCount >= 2)
	// +0x300: unanchored decoy predicate (proves caller anchor ignores unanchored copies!)
	stubCanVA := uint64(textOff + 0x000)
	stubEnVA := uint64(textOff + 0x020)
	bCanVA := uint64(textOff + 0x040)
	bEnVA := uint64(textOff + 0x080)
	helperEnVA := uint64(textOff + 0x0c0)
	pred0VA := uint64(textOff + 0x100)
	pred1VA := uint64(textOff + 0x200)
	decoyVA := uint64(textOff + 0x300)

	// Write GOT slots: GOT[0] = bCanVA, GOT[1] = bEnVA.
	le.PutUint64(img[gotOff:gotOff+8], bCanVA)
	le.PutUint64(img[gotOff+8:gotOff+16], bEnVA)

	// Stubs: ff 15 <got - (stub+6)>; c3
	writeStub := func(va, got uint64) {
		img[va] = 0xff
		img[va+1] = 0x15
		le.PutUint32(img[va+2:va+6], uint32(int32(got-(va+6))))
		img[va+6] = 0xc3
	}
	writeStub(stubCanVA, gotOff)
	writeStub(stubEnVA, gotOff+8)

	emitCall := func(at, target uint64) uint64 {
		img[at] = 0xe8
		le.PutUint32(img[at+1:at+5], uint32(int32(target-(at+5))))
		return at + 5
	}

	// B_can calls pred0 (and pred1 if predCount == 2)
	cur := bCanVA
	if predCount >= 1 {
		cur = emitCall(cur, pred0VA)
	}
	if predCount >= 2 {
		cur = emitCall(cur, pred1VA)
	}
	img[cur] = 0xc3

	// B_en calls helperEnVA (tests depth-2 call graph traversal)
	cur = emitCall(bEnVA, helperEnVA)
	img[cur] = 0xc3

	// helper_en calls pred0 (and pred1 if predCount == 2)
	cur = helperEnVA
	if predCount >= 1 {
		cur = emitCall(cur, pred0VA)
	}
	if predCount >= 2 {
		cur = emitCall(cur, pred1VA)
	}
	img[cur] = 0xc3

	if predCount >= 1 {
		copy(img[pred0VA:], makePred())
	}
	if predCount >= 2 {
		copy(img[pred1VA:], makePred())
	}
	// Always place an unanchored decoy copy in .text to verify caller anchoring filters it out!
	copy(img[decoyVA:], makePred())

	// Build .dynstr
	var dynstr bytes.Buffer
	dynstr.WriteByte(0)
	canNameOff := uint32(dynstr.Len())
	dynstr.WriteString("cuDeviceCanAccessPeer\x00")
	enNameOff := uint32(dynstr.Len())
	dynstr.WriteString("cuCtxEnablePeerAccess\x00")
	copy(img[dynstrOff:], dynstr.Bytes())

	// Build .dynsym (entry 0 null, entry 1 cuDeviceCanAccessPeer, entry 2 cuCtxEnablePeerAccess)
	writeSym := func(idx int, nameOff uint32, val uint64) {
		off := dynsymOff + idx*24
		le.PutUint32(img[off:off+4], nameOff)
		img[off+4] = elf.ST_INFO(elf.STB_GLOBAL, elf.STT_FUNC)
		le.PutUint16(img[off+6:off+8], 1) // .text is section 1
		le.PutUint64(img[off+8:off+16], val)
		le.PutUint64(img[off+16:off+24], 7)
	}
	writeSym(1, canNameOff, stubCanVA)
	writeSym(2, enNameOff, stubEnVA)

	// Build .shstrtab
	var shstr bytes.Buffer
	shstr.WriteByte(0)
	addShStr := func(s string) uint32 {
		o := uint32(shstr.Len())
		shstr.WriteString(s)
		shstr.WriteByte(0)
		return o
	}
	nText := addShStr(".text")
	nGot := addShStr(".got")
	nDynsym := addShStr(".dynsym")
	nDynstr := addShStr(".dynstr")
	nShstr := addShStr(".shstrtab")
	copy(img[shstrOff:], shstr.Bytes())

	// ELF64 header
	copy(img[0:4], []byte{0x7f, 'E', 'L', 'F'})
	img[4] = byte(elf.ELFCLASS64)
	img[5] = byte(elf.ELFDATA2LSB)
	img[6] = byte(elf.EV_CURRENT)
	le.PutUint16(img[16:18], uint16(elf.ET_DYN))
	le.PutUint16(img[18:20], uint16(elf.EM_X86_64))
	le.PutUint32(img[20:24], uint32(elf.EV_CURRENT))
	le.PutUint64(img[32:40], ehdrSize) // e_phoff
	le.PutUint64(img[40:48], shoff)    // e_shoff
	le.PutUint16(img[52:54], ehdrSize)
	le.PutUint16(img[54:56], phdrSize)
	le.PutUint16(img[56:58], 1) // e_phnum
	le.PutUint16(img[58:60], shdrSize)
	le.PutUint16(img[60:62], 6) // e_shnum (null + 5 sections)
	le.PutUint16(img[62:64], 5) // e_shstrndx

	// Program header 0: PT_LOAD covering [0, totalSz) with VA == offset
	ph := ehdrSize
	le.PutUint32(img[ph:ph+4], uint32(elf.PT_LOAD))
	le.PutUint32(img[ph+4:ph+8], uint32(elf.PF_R|elf.PF_X|elf.PF_W))
	le.PutUint64(img[ph+8:ph+16], 0)
	le.PutUint64(img[ph+16:ph+24], 0)
	le.PutUint64(img[ph+24:ph+32], 0)
	le.PutUint64(img[ph+32:ph+40], totalSz)
	le.PutUint64(img[ph+40:ph+48], totalSz)
	le.PutUint64(img[ph+48:ph+56], 0x1000)

	// Section headers
	writeShdr := func(idx int, name uint32, typ elf.SectionType, flags elf.SectionFlag, addr, off, size uint64, link, info uint32, entsz uint64) {
		base := shoff + idx*shdrSize
		le.PutUint32(img[base:base+4], name)
		le.PutUint32(img[base+4:base+8], uint32(typ))
		le.PutUint64(img[base+8:base+16], uint64(flags))
		le.PutUint64(img[base+16:base+24], addr)
		le.PutUint64(img[base+24:base+32], off)
		le.PutUint64(img[base+32:base+40], size)
		le.PutUint32(img[base+40:base+44], link)
		le.PutUint32(img[base+44:base+48], info)
		le.PutUint64(img[base+48:base+56], 8)
		le.PutUint64(img[base+56:base+64], entsz)
	}
	writeShdr(1, nText, elf.SHT_PROGBITS, elf.SHF_ALLOC|elf.SHF_EXECINSTR, textOff, textOff, 0x1000, 0, 0, 0)
	writeShdr(2, nGot, elf.SHT_PROGBITS, elf.SHF_ALLOC|elf.SHF_WRITE, gotOff, gotOff, 0x100, 0, 0, 8)
	writeShdr(3, nDynsym, elf.SHT_DYNSYM, elf.SHF_ALLOC, dynsymOff, dynsymOff, 3*24, 4, 1, 24)
	writeShdr(4, nDynstr, elf.SHT_STRTAB, elf.SHF_ALLOC, dynstrOff, dynstrOff, uint64(dynstr.Len()), 0, 0, 0)
	writeShdr(5, nShstr, elf.SHT_STRTAB, 0, 0, shstrOff, uint64(shstr.Len()), 0, 0, 0)

	return img
}

func TestLibCUDACrossP2PPatchIdempotentFailClosedAndRevert(t *testing.T) {
	stock := buildSyntheticLibCUDA(t, 1)
	stockSHA := sha256Hex(stock)

	fh := sys.NewFakeHost()
	libDir := "/usr/lib/x86_64-linux-gnu"
	libPath := libDir + "/libcuda.so.620.70.04"
	fh.AddFileBytes(libPath, stock, 0o755)
	fh.AddSymlink(libDir+"/libcuda.so.1", "libcuda.so.620.70.04")

	// 1. FindHostLibCUDA resolves symlink to versioned library.
	found, err := FindHostLibCUDA(context.Background(), fh)
	if err != nil || found != libPath {
		t.Fatalf("FindHostLibCUDA = (%q, %v), want %q", found, err, libPath)
	}

	// 2. Patch applies 1-byte 74 -> eb, writes backup & metadata.
	res, err := PatchLibCUDAForCrossP2P(fh, libPath, "")
	if err != nil {
		t.Fatalf("PatchLibCUDAForCrossP2P: %v", err)
	}
	if !res.Changed || res.AlreadyPatched || res.OriginalSHA256 != stockSHA || res.PatchedSHA256 == stockSHA {
		t.Fatalf("unexpected PatchLibCUDAForCrossP2P result: %+v", res)
	}
	if !HasActiveLibCUDACrossP2PBackup(fh, "") {
		t.Fatalf("expected active libcuda P2P backup")
	}
	patchedDisk, _ := fh.ReadFile(libPath)
	if len(patchedDisk) != len(stock) || patchedDisk[res.FileOffset] != 0xeb {
		t.Fatalf("patched byte at 0x%x = 0x%02x, want 0xeb", res.FileOffset, patchedDisk[res.FileOffset])
	}

	// 3. Re-applying is cleanly idempotent (Changed=false, AlreadyPatched=true).
	res2, err := PatchLibCUDAForCrossP2P(fh, libPath, "")
	if err != nil {
		t.Fatalf("second PatchLibCUDAForCrossP2P: %v", err)
	}
	if res2.Changed || !res2.AlreadyPatched || res2.PatchedSHA256 != res.PatchedSHA256 {
		t.Fatalf("expected idempotent no-op, got %+v", res2)
	}

	// 4. Revert restores exact stock SHA-256 and removes backup artifacts.
	rev, err := RevertLibCUDACrossP2P(fh, "")
	if err != nil {
		t.Fatalf("RevertLibCUDACrossP2P: %v", err)
	}
	if !rev.Changed || !rev.Reverted || rev.OriginalSHA256 != stockSHA {
		t.Fatalf("unexpected RevertLibCUDACrossP2P result: %+v", rev)
	}
	restoredDisk, _ := fh.ReadFile(libPath)
	if sha256Hex(restoredDisk) != stockSHA {
		t.Fatalf("reverted sha256 = %s, want %s", sha256Hex(restoredDisk), stockSHA)
	}
	if HasActiveLibCUDACrossP2PBackup(fh, "") {
		t.Fatalf("backup metadata should be removed after revert")
	}

	// 5. Reverting when no backup exists is a clean no-op.
	revNoop, err := RevertLibCUDACrossP2P(fh, "")
	if err != nil || revNoop.Changed {
		t.Fatalf("noop revert = (%+v, %v), want Changed=false nil", revNoop, err)
	}

	// 6. Fail closed on 0 matches and 2 matches.
	if _, err := LocateLibCUDACrossP2P(buildSyntheticLibCUDA(t, 0)); err == nil || !strings.Contains(err.Error(), "0 matches") {
		t.Fatalf("expected 0-match fail-closed error, got %v", err)
	}
	if _, err := LocateLibCUDACrossP2P(buildSyntheticLibCUDA(t, 2)); err == nil || !strings.Contains(err.Error(), "2 matches") {
		t.Fatalf("expected 2-match fail-closed error, got %v", err)
	}

	// 7. Refuse revert if target was externally replaced after patching.
	if _, err := PatchLibCUDAForCrossP2P(fh, libPath, ""); err != nil {
		t.Fatalf("re-patch: %v", err)
	}
	fh.AddFileBytes(libPath, []byte("upgraded-unrelated-library"), 0o755)
	if _, err := RevertLibCUDACrossP2P(fh, ""); err == nil || !strings.Contains(err.Error(), "replaced externally") {
		t.Fatalf("expected external replacement refusal on revert, got %v", err)
	}
}

func TestLibCUDARealBinariesOfflineProof(t *testing.T) {
	if os.Getenv("GEFORCE_SRIOV_REAL_BIN_TEST") != "1" {
		t.Skip("set GEFORCE_SRIOV_REAL_BIN_TEST=1 to run offline proof against local libcuda.so.* files")
	}

	const (
		src62070     = "/home/nathan/workspace/vgpu_unlock/scratch/p2p-inv/libcuda.so.620.70.04"
		wantStockSHA = "ea95e9352ded7f0ddd6daf68f42b0cf4c98af3c668c51aefda872bac4b1b362c"
		wantPatchSHA = "1f47665e4bffd1cc8bf8b449314b85fe48a492a3b31cd0deeba9501612a55adf"
	)

	raw, err := os.ReadFile(src62070)
	if err != nil {
		t.Fatalf("read %s: %v", src62070, err)
	}
	if got := sha256Hex(raw); got != wantStockSHA {
		t.Fatalf("stock libcuda.so.620.70.04 sha256 = %s, want %s", got, wantStockSHA)
	}

	// Test full RealHost atomic patch + idempotency + verified revert on a temp copy (NEVER touching original!).
	tmp := t.TempDir()
	copyPath := filepath.Join(tmp, "libcuda.so.620.70.04")
	stateDir := filepath.Join(tmp, "state")
	if err := os.WriteFile(copyPath, raw, 0o755); err != nil {
		t.Fatal(err)
	}

	h := sys.NewRealHost("", "")
	res, err := PatchLibCUDAForCrossP2P(h, copyPath, stateDir)
	if err != nil {
		t.Fatalf("PatchLibCUDAForCrossP2P(620.70.04): %v", err)
	}
	t.Logf("libcuda.so.620.70.04 patched off=0x%x sha256=%s", res.FileOffset, res.PatchedSHA256)
	if res.PatchedSHA256 != wantPatchSHA {
		t.Fatalf("patched libcuda.so.620.70.04 sha256 = %s, want %s", res.PatchedSHA256, wantPatchSHA)
	}

	// Idempotent second call.
	res2, err := PatchLibCUDAForCrossP2P(h, copyPath, stateDir)
	if err != nil || res2.Changed || !res2.AlreadyPatched {
		t.Fatalf("idempotent re-patch failed: res=%+v err=%v", res2, err)
	}

	// Verified revert back to exact stock SHA-256.
	rev, err := RevertLibCUDACrossP2P(h, stateDir)
	if err != nil || !rev.Changed || !rev.Reverted {
		t.Fatalf("RevertLibCUDACrossP2P(620.70.04): res=%+v err=%v", rev, err)
	}
	restoredBytes, err := os.ReadFile(copyPath)
	if err != nil {
		t.Fatal(err)
	}
	if got := sha256Hex(restoredBytes); got != wantStockSHA {
		t.Fatalf("reverted libcuda.so.620.70.04 sha256 = %s, want %s", got, wantStockSHA)
	}
	t.Logf("libcuda.so.620.70.04 revert verified exact stock sha256=%s", wantStockSHA)

	// Cross-version portability check on other local libcuda.so.* copies (read-only in-memory).
	others := []struct {
		label string
		path  string
	}{
		{"620.70.06", "/ssd/coverage/trees/NVIDIA-Linux-x86_64-620.70.06-grid/libcuda.so.620.70.06"},
		{"620.73.04", "/ssd/cov-review/bin/620/libcuda.so.620.73.04"},
		{"615.71.09", "/usr/lib/x86_64-linux-gnu/libcuda.so.615.71.09"},
		{"580.159.03", "/ssd/cov-review/bin/580/libcuda.so.580.159.03"},
	}
	for _, o := range others {
		b, err := os.ReadFile(o.path)
		if err != nil {
			continue
		}
		patched, site, changed, err := PatchLibCUDACrossP2PBytes(b)
		if err != nil {
			t.Fatalf("cross-version %s (%s): %v", o.label, o.path, err)
		}
		if !changed || !site.Patched {
			t.Fatalf("cross-version %s expected changed=true, got changed=%v site=%+v", o.label, changed, site)
		}
		t.Logf("libcuda %s portability PASS: func=0x%x site=0x%x disp=0x%x stock=%s patched=%s",
			o.label, site.FuncVA, site.FileOffset, site.Disp, sha256Hex(b)[:16], sha256Hex(patched)[:16])
	}
}
