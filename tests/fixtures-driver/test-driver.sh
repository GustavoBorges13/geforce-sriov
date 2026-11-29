#!/bin/sh
# SPDX-License-Identifier: MIT
# Offline tests for scripts/geforce-sriov-driver.sh. Every host path is under a
# temporary directory, and the tools that would act on the host are replaced by
# stubs. Two fixture kinds are used:
#
#   marker  text marker files stand in for the vendor object and the modules. It
#           exercises the plain route and the transaction, not ELF.
#   elf     real ELF objects and modules built with the host compiler. It
#           exercises the source staging, the ABI gate, symbol correspondence
#           and the patch-site check of the finished module.
#
# Nothing here proves a driver works on hardware; no module is loaded and no
# device is touched.
set -eu

here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
driver=$here/../../scripts/geforce-sriov-driver.sh
kernel=6.1.0-gs-fixture
kdir=$kernel
passed=0
failed=0

say() { printf '%s\n' "$*"; }
check() {
	description=$1
	shift
	if "$@"; then
		passed=$((passed + 1))
	else
		failed=$((failed + 1))
		printf 'FAIL: %s\n' "$description" >&2
		[ -z "${out:-}" ] || printf '%s\n' "$out" >&2
	fi
}
contains() { case $1 in *"$2"*) return 0 ;; *) return 1 ;; esac; }
not_contains() { case $1 in *"$2"*) return 1 ;; *) return 0 ;; esac; }
exists() { [ -e "$1" ] || [ -L "$1" ]; }

# --- fixture construction ----------------------------------------------------

fx_stub() {
	path=$1
	shift
	{
		printf '#!/bin/sh\n'
		printf '%s\n' "$*"
	} >"$path"
	chmod 0755 "$path"
}

# Where the patch sites are depends on how the build laid the module out, and the checks must not
# depend on it. A fixture layout (1 or 2) puts four functions of the fake NVIDIA code at other
# places of the module's .text: the symbols file says where each function is, stage-functions says
# which function each revision names and the offset inside it, stage-bytes says which bytes of the
# object each revision changes, and sitepos says where those bytes land in the module. Layout 2
# moves the sites by different amounts, as another kernel's objects before the blob could.
fx_poke() {
	file=$1
	shift
	for at; do
		printf '\220' | dd of="$file" bs=1 seek="$at" conv=notrunc status=none
	done
}
fx_layout() {
	mkdir -p "$FX/obj"
	case $1 in
		1) va=64 vb=144 vc=288 vd=448 ve=336 vg=368 vh=400 ;;
		2) va=88 vb=416 vc=272 vd=472 ve=320 vg=352 vh=384 ;;
	esac
	printf '%s\n' "fx_sched $va" "fx_gate $vb" "fx_count $vc" "fx_place $vd" "fx_bw1 $ve" "fx_bw2 $vg" "fx_slot $vh" >"$FX/symbols"
	printf '%s\n' 'scheduler fx_sched 2 10' 'module-gate fx_gate 3 20' 'vf-count fx_count 1 30' 'ada-placement fx_place 0 40' \
		'ada-slot fx_slot 1 62' 'blackwell-vf-count-1 fx_bw1 1 50' 'blackwell-vf-count-2 fx_bw2 1 60' >"$FX/stage-functions"
	printf '%s\n' 'scheduler 10 11 12 13' 'module-gate 20 21' 'vf-count 30 31' 'ada-placement 40' 'ada-slot 62 63' \
		'blackwell-vf-count-1 50 51' 'blackwell-vf-count-2 60 61' >"$FX/stage-bytes"
	{
		printf 'scheduler %s %s %s %s\n' $((va + 2)) $((va + 3)) $((va + 4)) $((va + 5))
		printf 'module-gate %s %s\n' $((vb + 3)) $((vb + 4))
		printf 'vf-count %s %s\n' $((vc + 1)) $((vc + 2))
		printf 'ada-placement %s\n' "$vd"
		printf 'ada-slot %s %s\n' $((vh + 1)) $((vh + 2))
		printf 'blackwell-vf-count-1 %s %s\n' $((ve + 1)) $((ve + 2))
		printf 'blackwell-vf-count-2 %s %s\n' $((vg + 1)) $((vg + 2))
	} >"$FX/sitepos"
	# The vendor object of each revision, as the fixture patcher makes it from the one before.
	dd if=/dev/zero of="$FX/obj/stock" bs=64 count=1 status=none
	cp "$FX/obj/stock" "$FX/obj/scheduler" && fx_poke "$FX/obj/scheduler" 10 11 12 13
	cp "$FX/obj/scheduler" "$FX/obj/gate" && fx_poke "$FX/obj/gate" 20 21
	cp "$FX/obj/gate" "$FX/obj/patched" && fx_poke "$FX/obj/patched" 30 31
	cp "$FX/obj/patched" "$FX/obj/placed" && fx_poke "$FX/obj/placed" 40
}

# A .text image of the fixture module: zeros, with the bytes of the revisions set when patched. The third argument is the
# Ada rows: 0 none, 1 the ada-slot row (an Ada card selected), 2 the ada-placement row as well (an Ada card with host use).
# The fourth is 1 for the two Blackwell rows.
fx_plain_text() {
	path=$1
	patched=$2
	ada=${3:-0}
	blackwell=${4:-0}
	dd if=/dev/zero of="$path" bs=512 count=1 status=none
	[ "$patched" -eq 0 ] && return 0
	while read -r stage positions; do
		case $stage in
			ada-slot) [ "$ada" -ge 1 ] || continue ;;
			ada-placement) [ "$ada" = 2 ] || continue ;;
			blackwell-vf-count-*) [ "$blackwell" = 1 ] || continue ;;
		esac
		# shellcheck disable=SC2086 # the positions are numbers
		fx_poke "$path" $positions
	done <"$FX/sitepos"
}

fx_init() {
	FX=$1
	MODE=$2
	rm -rf "$FX"
	mkdir -p "$FX/bin" "$FX/tmp" "$FX/root" "$FX/companion/kernel/common/inc" \
		"$FX/src/common/inc" "$FX/src/nvidia" "$FX/modules" "$FX/objects" "$FX/patchdir"
	REAL_SHA=$(command -v sha256sum)
	REAL_PATCH=$here/../../driver/geforce-sriov-patch
	REAL_MODINFO=$(command -v modinfo || true)
	export FXDIR="$FX" FXMODE="$MODE"
	export TMPDIR="$FX/tmp"

	fx_layout 1
	fx_stub "$FX/bin/depmod" 'exit 0'
	# The kernel that is running, as uname says: FXDIR/running, or the real one.
	fx_stub "$FX/bin/uname" "if [ -f \"$FX/running\" ] && [ \"\$*\" = -r ]; then cat \"$FX/running\"; else exec /usr/bin/uname \"\$@\"; fi"
	fx_stub "$FX/bin/make" "exec sh '$here/make-stub.sh' \"\$@\""
	# The patcher follows the documented key=value contract and records each
	# revision under the name of its output, which is what the driver passes.
	cat >"$FX/bin/geforce-sriov-patch" <<'EOF'
#!/bin/sh
set -eu
fx=${FXDIR:?}
mode=${FXMODE:?}
sha() { sha256sum "$1" | cut -d' ' -f1; }
case $1 in
	abi-check)
		# Marker files are not modules; the ELF-mode cases run the real check.
		[ "$mode" = elf ] || exit 0
		exec "$REAL_PATCH" "$@" ;;
	apply) shift ;;
	ada)
		shift
		case $1 in
			inspect)
				# A plugin fixture whose content ends in -grcaps carries plugin-gr-caps, the one plugin row.
				case "$4:$(cat "$2" 2>/dev/null || true)" in
					plugin-gr-caps:*-grcaps) patched=1 ;;
					*) patched=0 ;;
				esac
				printf 'revision=%s\npatched=%s\n' "$4" "$patched"
				exit 0 ;;
			apply) shift ;;
			*) exit 2 ;;
		esac ;;
	*) exit 2 ;;
esac
input=$1 output=$2
key=$(cat "$input" 2>/dev/null || true)
case $key in
	REFUSE:*) printf 'geforce-sriov-patch: anchor fixture: the recorded context was not found\n' >&2; exit 3 ;;
esac
base=${output##*/}
base=${base%.out}
case $base in
	scheduler|module-gate|vf-count|ada-placement|ada-slot|type-table-accept|blackwell-vf-count-1|blackwell-vf-count-2) stage=$base ;;
	gate) stage=module-gate ;;
	patched) stage=vf-count ;;
	placed) stage=ada-placement ;;
	slotted) stage=ada-slot ;;
	bw1) stage=blackwell-vf-count-1 ;;
	bw2) stage=blackwell-vf-count-2 ;;
	*) stage=scheduler ;;
esac
# A named row is the stage, whatever the output is called.
[ "${3:-}" != --row ] || stage=$4
printf '%s\n' "$stage" >>"$fx/stages.log"
# A fixture can make one revision fail to find its anchors, as a driver that the patch does not fit would.
if [ -f "$fx/refuse-stage" ] && [ "$stage" = "$(cat "$fx/refuse-stage")" ]; then
	printf 'geforce-sriov-patch: anchor %s: %s\n' "$stage" "$(cat "$fx/refuse-text" 2>/dev/null || echo 'the recorded context was not found')" >&2
	exit 3
fi
# Marker mode: a revision of the object sets its own bytes in a copy of its input.
if [ "$mode" = marker ]; then
	case $stage in
		scheduler|module-gate|vf-count|ada-placement|ada-slot|type-table-accept|blackwell-vf-count-1|blackwell-vf-count-2)
			cp "$input" "$output"
			for at in $(awk -v want="$stage" '$1 == want { for (i = 2; i <= NF; i++) print $i }' "$fx/stage-bytes"); do
				printf '\220' | dd of="$output" bs=1 seek="$at" conv=notrunc status=none
			done ;;
	esac
fi
[ -e "$output" ] || case $base in
	patched)
		if [ "$mode" = elf ] && [ -f "$fx/objects/final-object" ]; then
			cp "$fx/objects/final-object" "$output"
		else
			case $key in
				gate-object) printf 'patched-object\n' >"$output" ;;
				*) cp "$input" "$output" ;;
			esac
		fi ;;
	*)
		# A fixture may supply the object after each revision, as a real patcher produces it.
		if [ "$mode" = elf ] && [ "$base" = scheduler ] && [ -f "$fx/objects/stage1-object" ]; then
			cp "$fx/objects/stage1-object" "$output"
		elif [ "$mode" = elf ] && [ "$base" = gate ] && [ -f "$fx/objects/stage2-object" ]; then
			cp "$fx/objects/stage2-object" "$output"
		elif [ "$mode" = elf ] && { [ "$base" = placed ] || [ "$base" = ada-placement ]; } && [ -f "$fx/objects/placed-object" ]; then
			cp "$fx/objects/placed-object" "$output"
		elif [ "$mode" = elf ] && [ "$stage" = display-idx39 ] && [ -f "$fx/objects/idx39-object" ]; then
			# The display-idx39 row onto the plain chain: its five call bytes rewritten.
			cp "$fx/objects/idx39-object" "$output"
		elif [ "$mode" = elf ] && [ "$stage" = ada-slot ] && [ -f "$fx/objects/slotted-object" ]; then
			# The ada-slot row onto the plain chain, or onto the ada-placement row's output.
			if cmp -s "$input" "$fx/objects/placed-object"; then
				cp "$fx/objects/placed-slotted-object" "$output"
			else
				cp "$fx/objects/slotted-object" "$output"
			fi
		elif [ "$stage" = plugin-gr-caps ]; then
			printf '%s-grcaps\n' "$key" >"$output"
		else
			case $key in
				stock-object) printf 'scheduler-object\n' >"$output" ;;
				scheduler-object) printf 'gate-object\n' >"$output" ;;
				patched-object) printf 'placed-object\n' >"$output" ;;
				*) cp "$input" "$output" ;;
			esac
		fi ;;
esac
in_sha=$(sha "$input"); out_sha=$(sha "$output")
printf 'revision=%s\npatched=1\ninput_sha256=%s\noutput_sha256=%s\n' "$stage" "$in_sha" "$out_sha"
# Where the revision was found, when the fixture says: "stage function function_offset file_offset".
if [ -f "$fx/stage-functions" ]; then
	awk -v want="$stage" '$1 == want { printf "function=%s\nfunction_offset=%s\nfile_offset=%s\n", $2, $3, $4 }' \
		"$fx/stage-functions"
fi
EOF
	chmod 0755 "$FX/bin/geforce-sriov-patch"

	if [ "$MODE" = marker ]; then
		cat >"$FX/bin/modinfo" <<'STUB'
#!/bin/sh
# -k answers for the fixture kernel; a file path goes to the real tool.
if [ "$1" = -k ]; then
	kernel=$2
	shift 2
	case $1 in
		-n) if [ "$2" = nvidia ] && [ -f "$FXDIR/root/lib/modules/$kernel/updates/dkms/nvidia.ko" ]; then
			printf '%s/root/lib/modules/%s/updates/dkms/nvidia.ko\n' "$FXDIR" "$kernel"
		fi
		exit 0 ;;
		-F) case $2 in
			vermagic) printf '%s SMP mod_unload\n' "$kernel" ;;
			license) printf 'NVIDIA\n' ;;
			esac
			exit 0 ;;
	esac
	exit 0
fi
exec "$REAL_MODINFO" "$@"
STUB
		chmod 0755 "$FX/bin/modinfo"
		fx_stub "$FX/bin/objcopy" "cp \"$FX/\$(sed -n 's/^text=//p' \"\$5\").text\" \"\$6\""
		cat >"$FX/bin/readelf" <<'STUB'
#!/bin/sh
# The symbols and the one section the fixture's patch sites are found from, or a build id.
case $1 in
	-sW) awk '{ printf "%6d: %016x %5d FUNC    GLOBAL DEFAULT %3d %s\n", NR, $2, 0, 1, $1 }' "$FXDIR/symbols" ;;
	-SW) printf '  [ 1] .text             PROGBITS        0000000000000000 000040 000200 00  AX  0   0  1\n' ;;
	*) printf '    Build ID: %s\n' "$(sed -n 's/^id=//p' "$2")" ;;
esac
STUB
		chmod 0755 "$FX/bin/readelf"
		fx_stub "$FX/bin/make" "cp '$FX/built.ko' \"\$2/nvidia.ko\"; cp '$FX/built.ko' \"\$2/nvidia-vgpu-vfio.ko\""
	fi
	if [ "$MODE" = elf ]; then
		cat >"$FX/bin/modinfo" <<'STUB'
#!/bin/sh
# -k answers for the fixture kernel; a file path goes to the real tool.
if [ "$1" = -k ]; then
	kernel=$2
	shift 2
	case $1 in
		-n) if [ "$2" = nvidia ]; then
			printf '%s/root/lib/modules/%s/updates/dkms/nvidia.ko\n' "$FXDIR" "$kernel"
		fi
		exit 0 ;;
		-F) case $2 in
			vermagic) printf '%s SMP mod_unload\n' "$kernel" ;;
			license) printf 'NVIDIA\n' ;;
			esac
			exit 0 ;;
	esac
	exit 0
fi
exec "$REAL_MODINFO" "$@"
STUB
		chmod 0755 "$FX/bin/modinfo"
	fi

	# Host source tree.
	printf '%s\n' '-DNV_VERSION_STRING=\"580.159.01\"' >"$FX/src/Kbuild"
	printf '%s\n' 'VGX_KVM_BUILD=1' >"$FX/src/conftest.sh"
	printf '%s\n' 'obj-m += nvidia.o' >"$FX/src/nvidia/nvidia-sources.Kbuild"
	printf '#define SHARED 1\n' >"$FX/src/common/inc/shared.h"
	# Companion source tree.
	printf '%s\n' '-DNV_VERSION_STRING=\"580.159.03\"' >"$FX/companion/kernel/Kbuild"
	printf '%s\n' 'GRID_BUILD=1' >"$FX/companion/kernel/conftest.sh"
	printf '#define SHARED 1\n' >"$FX/companion/kernel/common/inc/shared.h"
	printf '#define SECOND_ONLY 1\n' >"$FX/companion/kernel/common/inc/second-only.h"
	mkdir -p "$FX/companion/kernel/nvidia-uvm" "$FX/companion/kernel/nvidia-modeset" "$FX/companion/kernel/nvidia-drm"
	printf 'obj-m += nvidia-uvm.o\n' >"$FX/companion/kernel/nvidia-uvm/nvidia-uvm.Kbuild"
	printf 'obj-m += nvidia-modeset.o\n' >"$FX/companion/kernel/nvidia-modeset/nvidia-modeset.Kbuild"
	printf '#include "nvidia-drm-priv.h"\n#include "nvidia-drm-drv.h"\nint fixture_drm;\n' \
		>"$FX/companion/kernel/nvidia-drm/nvidia-drm-drv.c"
	printf 'obj-m += nvidia-drm.o\n' >"$FX/companion/kernel/nvidia-drm/nvidia-drm.Kbuild"
	# Public source: version.mk, the NVKMS Makefile and a mode 0 source tree.
	printf 'NVIDIA_VERSION = 580.159.03\n' >"$FX/nvkms-version.mk"
	mkdir -p "$FX/nvkms/src/nvidia-modeset"
	cp "$FX/nvkms-version.mk" "$FX/nvkms/version.mk"
	printf 'all:\n\t@true\n' >"$FX/nvkms/src/nvidia-modeset/Makefile"
	printf '/* stock sysmem push buffer */\n' >"$FX/nvkms/src/nvidia-modeset/nvkms-rm.c"
	# Fixture source patches, unique in the fixture files.
	cat >"$FX/patchdir/gpu-allow.patch" <<'EOF'
--- a/nvidia-drm/nvidia-drm-drv.c
+++ b/nvidia-drm/nvidia-drm-drv.c
@@ -1,2 +1,3 @@
 #include "nvidia-drm-priv.h"
 #include "nvidia-drm-drv.h"
+/* fixture: selected GPU IDs */
EOF
	# The patch that makes nvidia.ko accept the second package's version: its marker takes the version.
	cat >"$FX/patchdir/client-accept.patch" <<'EOF'
--- a/nvidia/nv-version.c
+++ b/nvidia/nv-version.c
@@ -1,2 +1,3 @@
 /* fixture version check */
+#define GS_CLIENT_ACCEPT "@GS_CLIENT_ACCEPT@"
 int fixture_check;
EOF
	printf '/* fixture version check */\nint fixture_check;\n' >"$FX/src/nvidia/nv-version.c"
	# Header tree the script and the ABI gate read.
	mkdir -p "$FX/root/lib/modules/$kdir/build"
	printf '\n' >"$FX/root/lib/modules/$kdir/build/Makefile"
	printf '0xdeadbeef\tmodule_layout\tvmlinux\tEXPORT_SYMBOL\t\n' \
		>"$FX/root/lib/modules/$kdir/build/Module.symvers"
	printf 'NVIDIA\n' >"$FX/license"
	cat >"$FX/host.run" <<'RUN'
#!/bin/sh
# Fixture package: --extract-only copies the prepared kernel tree.
set -eu
[ "$1" = --extract-only ] || exit 2
mkdir NVIDIA-Linux-x86_64-580.159.01-vgpu-kvm
cp -a "$FXDIR/src/." NVIDIA-Linux-x86_64-580.159.01-vgpu-kvm/
mkdir -p NVIDIA-Linux-x86_64-580.159.01-vgpu-kvm/kernel
cp -a "$FXDIR/src/." NVIDIA-Linux-x86_64-580.159.01-vgpu-kvm/kernel/
RUN
	chmod 0755 "$FX/host.run"
}

# Marker-mode files: the vendor object, the installed module, the built module,
# the plugin and the two .text images.
fx_marker_files() {
	cp "$FX/obj/stock" "$FX/src/nvidia/nv-kernel.o_binary"
	mkdir -p "$FX/root/lib/modules/$kdir/updates/dkms" "$FX/root/usr/lib/x86_64-linux-gnu"
	printf 'text=BBBB\nid=installed-id\n' >"$FX/root/lib/modules/$kdir/updates/dkms/nvidia.ko"
	printf 'stock-plugin\n' >"$FX/root/usr/lib/x86_64-linux-gnu/libnvidia-vgpu.so.580.159.01"
	printf 'text=AAAA\nid=built-id\n' >"$FX/built.ko"
	fx_plain_text "$FX/AAAA.text" 1
	fx_plain_text "$FX/BBBB.text" 0
}

# ELF-mode files: a stock object, its patched counterpart, and the modules.
fx_elf_files() {
	cc=${CC:-gcc}
	ld=${LD:-ld}
	objcopy=${OBJCOPY:-objcopy}
	command -v "$cc" >/dev/null 2>&1 || return 1
	command -v "$ld" >/dev/null 2>&1 || return 1
	cat >"$FX/objects/a.c" <<'EOF'
__attribute__((noinline)) int f1(int x) { return x + 1; }
__attribute__((noinline)) int f2(int x) { return x * 3; }
__attribute__((noinline)) int _nv045867rm(void) { return 0; }
__attribute__((noinline)) int fx_place(int x) { return x - 1; }
__attribute__((noinline)) int fx_slot(int x) { return x - 2; }
/* Room that no revision touches, for the cases that change one more byte; then the call of the display-idx39 row (a call
 * whose displacement the object holds as zeros: the linker writes it in NVIDIA's module). */
__asm__(".text\n.globl fx_pad\nfx_pad:\n.fill 4096,1,0\n"
	".globl fx_idx39\n.type fx_idx39,@function\nfx_idx39:\n.byte 0xe8,0,0,0,0\nret\n.size fx_idx39,.-fx_idx39\n");
EOF
	"$cc" -O1 -c -fno-asynchronous-unwind-tables -fno-stack-protector \
		"$FX/objects/a.c" -o "$FX/objects/compiled-object"
	# Each revision changes bytes wherever this build put its function. The object after each
	# revision is kept, and the table says where the patcher found it. padoff is a place in .text
	# that no revision changes, adasite the byte the placement change rewrites and slotsite the byte
	# the ada-slot row rewrites, onto the plain chain (slotted) or onto the placement change (placed-slotted).
	# idx39site is the first of the five call bytes the display-idx39 row rewrites onto the plain chain (idx39);
	# resolved.text is NVIDIA's module as its linker left it, with the call's displacement written (one of its
	# bytes already the row's new byte, 0x90).
	"$objcopy" -O binary -j .text "$FX/objects/compiled-object" "$FX/objects/stock.text"
	python3 - "$FX/objects" "$FX/stage-functions" "$FX/padoff" "$FX/adasite" "$FX/slotsite" "$FX/idx39site" <<'PYSHIFT' || return 1
import re, subprocess, sys
objects, table, padoff, adasite, slotsite, idx39site = sys.argv[1:7]
path = objects + '/compiled-object'
syms = {}
for line in subprocess.run(['readelf', '-sW', path], capture_output=True, text=True).stdout.splitlines():
    p = line.split()
    if len(p) >= 8 and p[0].rstrip(':').isdigit() and p[6] not in ('UND', 'ABS'):
        syms[p[7]] = int(p[1], 16)
text_off = None
for line in subprocess.run(['readelf', '-SW', path], capture_output=True, text=True).stdout.splitlines():
    m = re.match(r'\s*\[\s*(\d+)\]\s+(\S+)\s+(\S+)\s+([0-9a-fA-F]+)\s+([0-9a-fA-F]+)', line)
    if m and m.group(2) == '.text':
        text_off = int(m.group(5), 16)
sites = [('scheduler', 'f1', 0, 2), ('module-gate', 'f2', 1, 2), ('vf-count', '_nv045867rm', 0, 2), ('ada-placement', 'fx_place', 0, 1)]
if text_off is None or 'fx_pad' not in syms or 'fx_slot' not in syms or 'fx_idx39' not in syms or any(name not in syms for _, name, _, _ in sites):
    sys.exit(1)
text = bytearray(open(objects + '/stock.text', 'rb').read())
rows = []
names = ['/stage1.text', '/stage2.text', '/patched.text', '/placed.text']
for number, (stage, name, inside, width) in enumerate(sites):
    at = syms[name] + inside
    text[at:at + width] = b'\x90' * width
    open(objects + names[number], 'wb').write(text)
    rows.append('%s %s 0x%x 0x%x' % (stage, name, inside, text_off + at))
slot = syms['fx_slot']
for before, after in (('/patched.text', '/slotted.text'), ('/placed.text', '/placed-slotted.text')):
    text = bytearray(open(objects + before, 'rb').read())
    text[slot] = 0x90
    open(objects + after, 'wb').write(text)
rows.append('ada-slot fx_slot 0x0 0x%x' % (text_off + slot))
call = syms['fx_idx39']
text = bytearray(open(objects + '/patched.text', 'rb').read())
text[call:call + 5] = b'\x90' * 5
open(objects + '/idx39.text', 'wb').write(text)
text = bytearray(open(objects + '/stock.text', 'rb').read())
text[call + 1:call + 5] = b'\x12\x34\x90\x56'
open(objects + '/resolved.text', 'wb').write(text)
rows.append('display-idx39 fx_idx39 0x0 0x%x' % (text_off + call))
open(table, 'w').write('\n'.join(rows) + '\n')
open(padoff, 'w').write('%d\n' % syms['fx_pad'])
open(adasite, 'w').write('%d\n' % syms['fx_place'])
open(slotsite, 'w').write('%d\n' % slot)
open(idx39site, 'w').write('%d\n' % call)
PYSHIFT
	for number in 1 2; do
		"$objcopy" --update-section .text="$FX/objects/stage$number.text" \
			"$FX/objects/compiled-object" "$FX/objects/stage$number-object"
	done
	for object in placed slotted placed-slotted idx39; do
		"$objcopy" --update-section .text="$FX/objects/$object.text" \
			"$FX/objects/compiled-object" "$FX/objects/$object-object"
	done
	"$objcopy" --update-section .text="$FX/objects/stock.text" \
		"$FX/objects/compiled-object" "$FX/objects/stock-object"
	"$objcopy" --update-section .text="$FX/objects/patched.text" \
		"$FX/objects/compiled-object" "$FX/objects/final-object"
	python3 - "$FX/objects/buildid.bin" <<'PY'
import struct, sys
name = b'GNU\x00'
desc = bytes.fromhex('00112233445566778899aabbccddeeff00112233')
open(sys.argv[1], 'wb').write(struct.pack('<III', len(name), len(desc), 3) + name + desc)
PY
	python3 - "$FX/objects/core.modinfo" "$kernel" <<'PYMOD'
import sys
fields = ['vermagic=%s SMP mod_unload' % sys.argv[2], 'version=580.159.01',
          'depends=nvidia', 'license=NVIDIA']
open(sys.argv[1], 'wb').write(b'\0'.join(f.encode() for f in fields) + b'\0')
PYMOD
	python3 - "$FX/objects/core.versions" <<'PY'
import struct
name = 'module_layout'.encode()
open(__import__('sys').argv[1], 'wb').write(struct.pack('<Q', 0xdeadbeef) + name + b'\x00' * (56 - len(name)))
PY
	"$ld" -r "$FX/objects/stock-object" -o "$FX/objects/stock.ko"
	"$ld" -r "$FX/objects/final-object" -o "$FX/objects/built.ko"
	for module in stock built; do
		"$objcopy" --add-section ".modinfo=$FX/objects/core.modinfo" \
			--add-section ".note.gnu.build-id=$FX/objects/buildid.bin" \
			--add-section "__versions=$FX/objects/core.versions" \
			"$FX/objects/$module.ko" "$FX/objects/$module.core.ko"
	done
	mkdir -p "$FX/root/lib/modules/$kdir/updates/dkms" "$FX/root/usr/lib/x86_64-linux-gnu"
	cp "$FX/objects/stock.core.ko" "$FX/root/lib/modules/$kdir/updates/dkms/nvidia.ko"
	cp "$FX/objects/stock-object" "$FX/src/nvidia/nv-kernel.o_binary"
	cp "$FX/objects/built.core.ko" "$FX/modules/nvidia.ko"
	cp "$FX/objects/stock.core.ko" "$FX/modules/nvidia-vgpu-vfio.ko"
	printf 'stock-plugin\n' >"$FX/root/usr/lib/x86_64-linux-gnu/libnvidia-vgpu.so.580.159.01"
	fx_elf_companion nvidia-uvm 580.159.01 'depends=nvidia' ''
	fx_elf_companion nvidia-modeset 580.159.01 'depends=nvidia' ''
	fx_elf_companion nvidia-drm 580.159.03 'depends=nvidia,nvidia-modeset' ''
	printf 'nv-modeset-kernel 580.159.03\n' >"$FX/modules/nv-modeset-kernel.o"
	return 0
}

# A companion module with its own version metadata and, optionally, one required CRC.
fx_elf_companion() {
	name=$1
	version=$2
	depends=$3
	crc_symbol=$4
	modinfo=$FX/objects/$name.modinfo
	python3 - "$modinfo" "$kernel" "$version" "$depends" <<'PYMOD'
import sys
fields = ['vermagic=%s SMP mod_unload' % sys.argv[2], 'version=' + sys.argv[3],
          sys.argv[4], 'license=NVIDIA']
if sys.argv[1].endswith('nvidia-modeset.modinfo'):
    fields.append('description=NVKMS core 580.159.03')
open(sys.argv[1], 'wb').write(b'\0'.join(f.encode() for f in fields) + b'\0')
PYMOD
	python3 - "$FX/objects/$name.versions" "$crc_symbol" <<'PY'
import struct, sys
entries = [(0xdeadbeef, 'module_layout')]
if sys.argv[2]:
    entries.append((0x12345678, sys.argv[2]))
data = b''
for crc, name in entries:
    raw = name.encode()
    data += struct.pack('<Q', crc) + raw + b'\x00' * (56 - len(raw))
open(sys.argv[1], 'wb').write(data)
PY
	objcopy --add-section ".modinfo=$modinfo" \
		--add-section ".note.gnu.build-id=$FX/objects/buildid.bin" \
		--add-section "__versions=$FX/objects/$name.versions" \
		"$FX/objects/stock.ko" "$FX/modules/$name.ko"
}

# Run and keep the exit status in rc (POSIX sh has no way to return and keep $?).
fx_exec() {
	rc=0
	source_args="--source $FX/src"
	case " $* " in
		*" --driver-file "*|*" --retained "*) source_args= ;;
	esac
	# FX_EVERY_KERNEL=1: no --kernel, as uninstall runs --restore.
	kernel_args="--kernel $kernel"
	[ -z "${FX_EVERY_KERNEL:-}" ] || kernel_args=
	(
		cd "$FX"
		# shellcheck disable=SC2086 # the fields are built above, never split from data
		/usr/bin/env -i PATH="$FX/bin:/usr/sbin:/usr/bin:/sbin:/bin" TMPDIR="$FX/tmp" \
			FXDIR="$FX" FXMODE="$MODE" HOME="$FX" \
			REAL_MODINFO="$REAL_MODINFO" REAL_PATCH="$REAL_PATCH" \
			GS_DRIVER_PATCH_DIR="$FX/patchdir" GS_DRIVER_FAULT="${FX_FAULT:-}" \
			sh "$driver" --root "$FX/root" $kernel_args $source_args "$@" \
			>"$FX/out" 2>&1
	) || rc=$?
	out=$(cat "$FX/out")
}

record_field() { sed -n "s/^$1=//p" "$FX/root/var/lib/geforce-sriov/driver-build"; }
# The record states what was built from what, and nothing about whether the version was confirmed: no field of a
# version verdict, a profile or a per-row admission.
record_is_plain() { test -z "$(sed -n '/confirm\|evidence\|^patch_/p' "$FX/root/var/lib/geforce-sriov/driver-build")"; }
# Give one field of the build record another value, as an earlier run could have left it.
record_set() {
	sed "s|^$1=.*|$1=$2|" "$FX/root/var/lib/geforce-sriov/driver-build" >"$FX/record.edit" &&
		cp "$FX/record.edit" "$FX/root/var/lib/geforce-sriov/driver-build"
}
# Take a field out of the build record, as a build of an earlier release left it.
record_unset() {
	sed "/^$1=/d" "$FX/root/var/lib/geforce-sriov/driver-build" >"$FX/record.edit" &&
		cp "$FX/record.edit" "$FX/root/var/lib/geforce-sriov/driver-build"
}

# --- the Ada rows on an ELF fixture host, and an Ada card with a driver it cannot be placed on ----

# One byte of the .text of a module, as two hex digits (the placement and slot offsets are 0x90 in an Ada build).
text_byte() {
	objcopy -O binary -j .text "$1" "$FX/tmp/module.text" 2>/dev/null &&
		od -An -tx1 -j "$(($2))" -N 1 "$FX/tmp/module.text" | tr -d ' \n'
}
# The module the fixture build makes: the plain one with the .text of objects/NAME.text (patched, slotted, placed-slotted).
elf_module() {
	objcopy --update-section .text="$FX/objects/$1.text" "$FX/objects/built.core.ko" "$FX/modules/nvidia.ko"
}

# An Ada card selected carries the ada-slot row (D183); with host use also the ada-placement row before it. Each is recorded
# (ada_slot, ada_placement), and a record that differs in either is built again, the message naming it.
case_placement_elf() {
	fx_init "$FXROOT/placement-elf" elf
	if ! fx_elf_files; then
		say 'SKIP: no C compiler or linker for the ELF fixtures'
		return 0
	fi
	installed=$FX/root/lib/modules/$kdir/updates/dkms/nvidia.ko
	adasite=$(cat "$FX/adasite")
	slotsite=$(cat "$FX/slotsite")
	# An unrecorded driver, an Ada card with host use: both rows, both bytes rewritten.
	elf_module placed-slotted
	fx_exec --ada-selected --ada-host-use
	check "ada elf: installs" test "$rc" -eq 0
	check "ada elf: the installed module carries the placement byte rewritten" test "$(text_byte "$installed" "$adasite")" = 90
	check "ada elf: the installed module carries the slot byte rewritten" test "$(text_byte "$installed" "$slotsite")" = 90
	check "ada elf: one build" test "$(printf '%s\n' "$out" | grep -c "^+ 'make' ")" -eq 1
	check "ada elf: said" contains "$out" 'geforce-sriov-driver: the build record names ada_placement=1 ada_slot=1'
	check "ada elf: the record names ada_placement=1" test "$(record_field ada_placement)" = 1
	check "ada elf: the record names ada_slot=1" test "$(record_field ada_slot)" = 1
	check "ada elf: the record has no fb_placement key" test -z "$(record_field fb_placement)$(record_field fb_placement_setting)$(record_field fb_placement_measured)"
	check "ada elf: the record has no plugin_divisor or type_table key" test -z "$(grep -E '^(plugin_divisor|type_table)=' "$FX/root/var/lib/geforce-sriov/driver-build")"
	check "ada elf: the record states no version verdict" record_is_plain
	fx_exec --ada-selected --ada-host-use
	check "ada elf, again: nothing to do" contains "$out" 'already prepared for'
	# An Ada card without host use: built again without the placement row, so a module that carries its offset is refused.
	: >"$FX/stages.log"
	fx_exec --ada-selected
	check "ada elf, no host use: built again" contains "$out" \
		'the installed nvidia.ko was built with ada_placement=1 and ada_placement=0 is asked for; the modules are built again'
	check "ada elf, no host use: a module with the placement site is refused" contains "$out" \
		"module .text differences are not the patch sites of this build; first unexpected offset: $(printf '0x%x' "$adasite")"
	check "ada elf, no host use: the placement row was not run" not_contains "$(cat "$FX/stages.log")" ada-placement
	check "ada elf, no host use: the slot row was run" contains "$(cat "$FX/stages.log")" ada-slot
	# The module of that build: the slot byte alone.
	elf_module slotted
	fx_exec --ada-selected
	check "ada elf, no host use: installs" test "$rc" -eq 0
	check "ada elf, no host use: the record names ada_placement=0 ada_slot=1" test "$(record_field ada_placement)/$(record_field ada_slot)" = 0/1
	check "ada elf, no host use: the installed module has no placement byte" test "$(text_byte "$installed" "$adasite")" != 90
	check "ada elf, no host use: the installed module carries the slot byte" test "$(text_byte "$installed" "$slotsite")" = 90
	fx_exec --ada-selected
	check "ada elf, no host use, again: nothing to do" contains "$out" 'already prepared for'
	# No Ada card selected: neither row is run, and a module that carries the slot offset is not the build of this request.
	: >"$FX/stages.log"
	fx_exec
	check "no Ada card: a module with the slot site is refused" contains "$out" \
		"module .text differences are not the patch sites of this build; first unexpected offset: $(printf '0x%x' "$slotsite")"
	check "no Ada card: no Ada row was run on the way" not_contains "$(cat "$FX/stages.log")" ada-
	# The module of a build with no Ada card: the plain one.
	elf_module patched
	: >"$FX/stages.log"
	fx_exec
	check "no Ada card: built again" contains "$out" \
		'the installed nvidia.ko was built with ada_slot=1 and ada_slot=0 is asked for; the modules are built again'
	check "no Ada card: the record" test "$(record_field ada_placement)/$(record_field ada_slot)" = 0/0
	check "no Ada card: the installed module has no slot byte" test "$(text_byte "$installed" "$slotsite")" != 90
	check "no Ada card: no Ada row was run" not_contains "$(cat "$FX/stages.log")" ada-
	check "no Ada card: the plain chain was run" contains "$(cat "$FX/stages.log")" vf-count
	fx_exec
	check "no Ada card, again: nothing to do" contains "$out" 'already prepared for'
	fx_exec --fb-placement default
	check "the removed option is refused" test "$rc" -eq 2
	check "the removed option: the refusal leaves the record" test "$(record_field ada_placement)" = 0
	# An Ada card with host use, with a module that lacks both offsets: the rows are expected, and missing.
	: >"$FX/stages.log"
	fx_exec --ada-selected --ada-host-use
	check "ada: a module without the Ada sites is refused" contains "$out" \
		'module .text differences are not the patch sites of this build; first unexpected offset: none (expected offset missing)'
	check "ada: the placement row then the slot row ran after vf-count" contains \
		"$(grep -E '^(vf-count|ada-)' "$FX/stages.log" | tr '\n' ' ')" 'vf-count ada-placement ada-slot '
	elf_module placed-slotted
	fx_exec --ada-selected --ada-host-use
	check "ada again: built again" not_contains "$out" 'already prepared for'
	check "ada again: the record" test "$(record_field ada_placement)" = 1
	# A driver whose placement window is missing: with host use refused with exit 3, the site named, no version suggested,
	# nothing installed.
	fx_init "$FXROOT/placement-elf-missing" elf
	fx_elf_files || return 0
	printf 'ada-placement\n' >"$FX/refuse-stage"
	fx_exec --ada-selected --ada-host-use
	check "ada elf, window missing: refused with exit 3" test "$rc" -eq 3
	check "ada elf, window missing: says why" contains "$out" \
		"the VMs of an Ada card cannot be placed from free video memory: the code window of the placement change was not found in the driver; nothing was installed"
	check "ada elf, window missing: names no version to use" not_contains "$out" 'Install NVIDIA'
	check "ada elf, window missing: nothing installed" test ! -e "$FX/root/var/lib/geforce-sriov/driver-build"
	check "ada elf, window missing: no fallback to fixed slots" not_contains "$out" 'built again'
	# A window found more than once is not "not found".
	printf 'unique: 2 windows of ada-placement in .text (want 1)\n' >"$FX/refuse-text"
	fx_exec --ada-selected --ada-host-use
	check "ada elf, window twice: refused with exit 3" test "$rc" -eq 3
	check "ada elf, window twice: says found more than once" contains "$out" "was found more than once in the driver; nothing was installed"
	check "ada elf, window twice: does not say not found" not_contains "$out" "placement change was not found"
	rm -f "$FX/refuse-text"
	# Without host use the placement row is not run: the same driver builds for the Ada card.
	elf_module slotted
	fx_exec --ada-selected
	check "ada elf, window missing, no host use: the same driver installs" test "$rc" -eq 0
	check "ada elf, window missing, no host use: no placement refusal" not_contains "$out" 'VMs of an Ada card'
	# Without an Ada card the same driver builds: no Ada row is run.
	elf_module patched
	fx_exec
	check "no Ada card, window missing: the same driver installs" test "$rc" -eq 0
}

# An Ada card with host use is never built without the placement change: when its byte patch cannot be applied to
# the driver, the step stops, names the site that was not found and no version, and nothing is installed. A
# build without host use of an Ada card does not run the row at all.
case_ada_refusals() {
	fx_init "$FXROOT/ada-anchor" marker
	fx_marker_files
	printf 'ada-placement\n' >"$FX/refuse-stage"
	fx_exec --driver-file "$FX/host.run" --ada-selected --ada-host-use
	check "ada, site not found: refused with exit 3" test "$rc" -eq 3
	check "ada, site not found: the patch tool's own reason is printed" contains "$out" 'preflight ada-placement: geforce-sriov-patch: anchor ada-placement'
	check "ada, site not found: says why and suggests no version" contains "$out" \
		"the VMs of an Ada card cannot be placed from free video memory: the code window of the placement change was not found in the driver; nothing was installed"
	check "ada, site not found: no fallback to fixed slots" not_contains "$out" 'built again'
	check "ada, site not found: nothing installed" test \
		"$(exists "$FX/root/var/lib/geforce-sriov/driver-build" && echo record)$(exists "$FX/root/etc/modprobe.d/geforce-sriov-nvidia.conf" && echo config)$(exists "$FX/root/usr/lib/x86_64-linux-gnu/libnvidia-vgpu.so.580.159.01.geforce-sriov" && echo plugin)" = ''
	check "ada, site not found: the module is untouched" test \
		"$(cat "$FX/root/lib/modules/$kdir/updates/dkms/nvidia.ko")" = "$(printf 'text=BBBB\nid=installed-id\n')"
	# Another row failing is the plain refusal, not a placement one: vf-count, or the ada-slot row of an Ada card.
	printf 'vf-count\n' >"$FX/refuse-stage"
	fx_exec --ada-selected --ada-host-use
	check "other site not found: refused" test "$rc" -eq 3
	check "other site not found: names the site" contains "$out" 'preflight vf-count: geforce-sriov-patch: anchor vf-count'
	check "other site not found: not the placement message" not_contains "$out" 'VMs of an Ada card'
	printf 'ada-slot\n' >"$FX/refuse-stage"
	fx_exec --driver-file "$FX/host.run" --ada-selected
	check "slot site not found: refused" test "$rc" -eq 3
	check "slot site not found: names the site" contains "$out" 'preflight ada-slot: geforce-sriov-patch: anchor ada-slot'
	check "slot site not found: not the placement message" not_contains "$out" 'VMs of an Ada card'
	check "slot site not found: nothing installed" test ! -e "$FX/root/var/lib/geforce-sriov/driver-build"
	# An Ada card without host use does not run the placement row: the same driver builds.
	printf 'ada-placement\n' >"$FX/refuse-stage"
	rm -f "$FX/AAAA.text"
	fx_plain_text "$FX/AAAA.text" 1 1
	fx_exec --driver-file "$FX/host.run" --ada-selected
	check "Ada card without host use: the same driver installs" test "$rc" -eq 0
	check "Ada card without host use: no placement refusal" not_contains "$out" 'VMs of an Ada card'
	check "Ada card without host use: the record names ada_placement=0 ada_slot=1" test \
		"$(record_field ada_placement)/$(record_field ada_slot)" = 0/1
	# A build with no Ada card does not run the row: the same driver builds.
	rm -f "$FX/AAAA.text"
	fx_plain_text "$FX/AAAA.text" 1
	fx_exec --driver-file "$FX/host.run"
	check "no Ada card: the same driver installs" test "$rc" -eq 0
	check "no Ada card: no placement refusal" not_contains "$out" 'VMs of an Ada card'
	check "no Ada card: the record names ada_placement=0" test "$(record_field ada_placement)" = 0
	check "no Ada card: no plugin row is applied" not_contains "$out" "'--row' 'plugin-"
	# Host use is the use of a selected Ada card: alone it is a usage error, before anything runs.
	fx_exec --driver-file "$FX/host.run" --ada-host-use
	check "--ada-host-use without --ada-selected: exits 2" test "$rc" -eq 2
	check "--ada-host-use without --ada-selected: says why" contains "$out" '--ada-host-use needs --ada-selected'
	# The removed options are unknown arguments.
	fx_exec --driver-file "$FX/host.run" --ada-vfs 4
	check "--ada-vfs: exits 2" test "$rc" -eq 2
	check "--ada-vfs: an unknown argument" contains "$out" 'unknown argument: --ada-vfs'
	fx_exec --driver-file "$FX/host.run" --type-table nvidia
	check "--type-table: exits 2" test "$rc" -eq 2
	check "--type-table: an unknown argument" contains "$out" 'unknown argument: --type-table'
}

# An Ada card selected records ada_slot=1, with host use also ada_placement=1, and nothing else about the rows; the ada-slot row
# is run by name for an Ada card, the placement row only with host use, and a record of a build for another value is built
# again once, the message naming the key.
case_ada_placement() {
	fx_init "$FXROOT/ada-placement" marker
	fx_marker_files
	rm -f "$FX/AAAA.text"
	fx_plain_text "$FX/AAAA.text" 1 1
	: >"$FX/stages.log"
	fx_exec --driver-file "$FX/host.run" --ada-selected
	check "ada slot: installs" test "$rc" -eq 0
	check "ada slot: the row is named" contains "$out" "'--row' 'ada-slot'"
	check "ada slot: no placement row" not_contains "$(cat "$FX/stages.log")" ada-placement
	check "ada slot: the record names ada_slot=1 ada_placement=0" test "$(record_field ada_slot)/$(record_field ada_placement)" = 1/0
	check "ada slot: said" contains "$out" 'geforce-sriov-driver: the build record names ada_placement=0 ada_slot=1 '
	check "ada slot: the record states no version verdict" record_is_plain
	check "ada slot: the module is built the same" contains "$out" 'NVIDIA'"'"'s module and plugin are prepared'
	fx_exec --driver-file "$FX/host.run" --ada-selected
	check "ada slot, again: nothing is rebuilt" contains "$out" 'already prepared for'
	# Host use added: built again with the placement row before the slot row, in the preflight and the build.
	rm -f "$FX/AAAA.text"
	fx_plain_text "$FX/AAAA.text" 1 2
	: >"$FX/stages.log"
	fx_exec --driver-file "$FX/host.run" --ada-selected --ada-host-use
	check "ada host use: installs" test "$rc" -eq 0
	check "ada host use: built again" contains "$out" \
		'the installed nvidia.ko was built with ada_placement=0 and ada_placement=1 is asked for; the modules are built again'
	check "ada host use: the placement row then the slot row, in the preflight and the build" test \
		"$(grep -E '^ada-' "$FX/stages.log" | tr '\n' ' ')" = 'ada-placement ada-slot ada-placement ada-slot '
	check "ada host use: the record names ada_slot=1 ada_placement=1" test "$(record_field ada_slot)/$(record_field ada_placement)" = 1/1
	fx_exec --driver-file "$FX/host.run" --ada-selected --ada-host-use
	check "ada host use, again: nothing is rebuilt" contains "$out" 'already prepared for'
	# A record that differs in ada_slot alone, or lacks it: built again, the message naming it.
	record_set ada_slot 0
	fx_exec --driver-file "$FX/host.run" --ada-selected --ada-host-use
	check "ada, a record with ada_slot=0: built again" contains "$out" \
		'the installed nvidia.ko was built with ada_slot=0 and ada_slot=1 is asked for; the modules are built again'
	check "ada, a record with ada_slot=0: the record now names 1" test "$(record_field ada_slot)" = 1
	record_unset ada_slot
	fx_exec --driver-file "$FX/host.run" --ada-selected --ada-host-use
	check "ada, a record without ada_slot: built again" contains "$out" \
		'the installed nvidia.ko was built with ada_slot= and ada_slot=1 is asked for; the modules are built again'
	# The record of a build that is not the one asked for: built again, once.
	rm -f "$FX/AAAA.text"
	fx_plain_text "$FX/AAAA.text" 1
	: >"$FX/stages.log"
	fx_exec --driver-file "$FX/host.run"
	check "ada placement, no Ada card after: built for 0" test "$(record_field ada_placement)/$(record_field ada_slot)" = 0/0
	check "ada placement, no Ada card after: no Ada row was run" not_contains "$(cat "$FX/stages.log")" ada-
	# A record without the key is built again.
	record_unset ada_placement
	rm -f "$FX/AAAA.text"
	fx_plain_text "$FX/AAAA.text" 1 2
	fx_exec --driver-file "$FX/host.run" --ada-selected --ada-host-use
	check "ada, a record without the key: built again" contains "$out" 'the installed nvidia.ko was built with ada_placement= and ada_placement=1 is asked for; the modules are built again'
	check "ada, a record without the key: the record now has it" test "$(record_field ada_placement)" = 1
}

# A Blackwell card selected (--blackwell-vfs N): the build carries the two VF-count rows with the configured N and records
# blackwell_vfcount=N; the rows run only then, and a record of a build for another value is built again once.
case_blackwell_vfcount() {
	fx_init "$FXROOT/blackwell-vfcount" marker
	fx_marker_files
	rm -f "$FX/AAAA.text"
	fx_plain_text "$FX/AAAA.text" 1 0 1
	: >"$FX/stages.log"
	fx_exec --driver-file "$FX/host.run" --blackwell-vfs 3
	check "blackwell: installs" test "$rc" -eq 0
	check "blackwell: the first row is given the configured count" contains "$out" "'--row' 'blackwell-vf-count-1' '--vf-count' '3'"
	check "blackwell: the second row is given the configured count" contains "$out" "'--row' 'blackwell-vf-count-2' '--vf-count' '3'"
	check "blackwell: both rows ran after vf-count" contains \
		"$(grep -E '^(vf-count|blackwell)' "$FX/stages.log" | tr '\n' ' ')" 'vf-count blackwell-vf-count-1 blackwell-vf-count-2 '
	check "blackwell: the record names blackwell_vfcount=3" test "$(record_field blackwell_vfcount)" = 3
	check "blackwell: said" contains "$out" 'geforce-sriov-driver: the build record names ada_placement=0 ada_slot=0 display_idx39=0 blackwell_vfcount=3'
	# The build-compare check (patch_sites) covers the two VF-count sites: with a Blackwell card its list names both of them
	# (module offsets 337/338 and 369/370), and without one it names neither.
	check "blackwell: the compared patch sites include the two VF-count sites" contains "$out" ' 0x151 0x152 '
	check "blackwell: the record states no version verdict" record_is_plain
	fx_exec --driver-file "$FX/host.run" --blackwell-vfs 3
	check "blackwell, again: nothing is rebuilt" contains "$out" 'already prepared for'
	# Another count is another build.
	fx_exec --driver-file "$FX/host.run" --blackwell-vfs 4
	check "blackwell, another count: built again" contains "$out" \
		'the installed nvidia.ko was built with blackwell_vfcount=3 and blackwell_vfcount=4 is asked for; the modules are built again'
	check "blackwell, another count: the record" test "$(record_field blackwell_vfcount)" = 4
	# No Blackwell card: the rows are not run, the module has no such sites, the record says 0.
	rm -f "$FX/AAAA.text"
	fx_plain_text "$FX/AAAA.text" 1
	: >"$FX/stages.log"
	fx_exec --driver-file "$FX/host.run"
	check "no Blackwell card: built for 0" contains "$out" \
		'the installed nvidia.ko was built with blackwell_vfcount=4 and blackwell_vfcount=0 is asked for; the modules are built again'
	check "no Blackwell card: the record names blackwell_vfcount=0" test "$(record_field blackwell_vfcount)" = 0
	check "no Blackwell card: the rows were not run" not_contains "$(cat "$FX/stages.log")" blackwell
	check "no Blackwell card: the plain chain was run" contains "$(cat "$FX/stages.log")" vf-count
	fx_exec --driver-file "$FX/host.run"
	check "no Blackwell card, again: nothing to do" contains "$out" 'already prepared for'
	# A record without the key is built again.
	record_unset blackwell_vfcount
	fx_exec --driver-file "$FX/host.run"
	check "no Blackwell card, a record without the key: built again" contains "$out" \
		'the installed nvidia.ko was built with blackwell_vfcount= and blackwell_vfcount=0 is asked for; the modules are built again'
	rm -f "$FX/AAAA.text"
	fx_plain_text "$FX/AAAA.text" 1 0 1
	fx_exec --driver-file "$FX/host.run" --blackwell-vfs 4
	check "blackwell after none: built again" contains "$out" \
		'the installed nvidia.ko was built with blackwell_vfcount=0 and blackwell_vfcount=4 is asked for; the modules are built again'
	# 4 VFs is the default, not a cap: Blackwell takes more, up to GS_VFS_MAX of include/gs_devices.h (make writes it for the shell steps); one more is
	# refused before anything runs.
	. "$here/../../scripts/gs-driver-limits.sh"
	fx_exec --driver-file "$FX/host.run" --blackwell-vfs 5
	check "blackwell: a count of 5 is built" test "$rc" -eq 0
	check "blackwell: the rows are given 5" contains "$out" "'--row' 'blackwell-vf-count-1' '--vf-count' '5'"
	fx_exec --driver-file "$FX/host.run" --blackwell-vfs "$GS_VFS_MAX"
	check "blackwell: the limit $GS_VFS_MAX is built" test "$rc" -eq 0
	check "blackwell: the rows are given $GS_VFS_MAX" contains "$out" "'--row' 'blackwell-vf-count-1' '--vf-count' '$GS_VFS_MAX'"
	fx_exec --driver-file "$FX/host.run" --blackwell-vfs "$((GS_VFS_MAX + 1))"
	check "blackwell: a count past the limit is refused" test "$rc" -eq 2
	check "blackwell: the refusal names the limit" contains "$out" "(1 to $GS_VFS_MAX)"
	# The plan names the rows only with a Blackwell card.
	fx_exec --dry-run --blackwell-vfs 2
	check "dry-run, Blackwell: names the rows with the count" contains "$out" "--row blackwell-vf-count-2 --vf-count 2 # with a Blackwell card selected"
	fx_exec --dry-run
	check "dry-run, no Blackwell card: names no Blackwell row" not_contains "$out" 'blackwell-vf-count'
}

# A Blackwell card is never built with its stock VF count of 1: when the VF-count windows are not found (twice), the step
# stops, says why and nothing is installed. A build with no Blackwell card does not run the rows at all.
case_blackwell_refusals() {
	fx_init "$FXROOT/blackwell-anchor" marker
	fx_marker_files
	printf 'blackwell-vf-count-1\n' >"$FX/refuse-stage"
	fx_exec --driver-file "$FX/host.run" --blackwell-vfs 4
	check "blackwell, window not found: refused with exit 3" test "$rc" -eq 3
	check "blackwell, window not found: the patch tool's own reason is printed" contains "$out" \
		'preflight blackwell-vf-count-1: geforce-sriov-patch: anchor blackwell-vf-count-1'
	check "blackwell, window not found: says why" contains "$out" \
		'the VF count of a Blackwell card cannot be raised in the driver: the code window of the VF count was not found in the driver; nothing was installed'
	check "blackwell, window not found: nothing installed" test \
		"$(exists "$FX/root/var/lib/geforce-sriov/driver-build" && echo record)$(exists "$FX/root/etc/modprobe.d/geforce-sriov-nvidia.conf" && echo config)" = ''
	check "blackwell, window not found: the module is untouched" test \
		"$(cat "$FX/root/lib/modules/$kdir/updates/dkms/nvidia.ko")" = "$(printf 'text=BBBB\nid=installed-id\n')"
	# A window found a number of times other than two is not "not found".
	printf 'unique: 3 Blackwell VF-count windows in .text (want 2)\n' >"$FX/refuse-text"
	fx_exec --driver-file "$FX/host.run" --blackwell-vfs 4
	check "blackwell, windows not two: refused with exit 3" test "$rc" -eq 3
	check "blackwell, windows not two: says so" contains "$out" 'was found a number of times other than two in the driver; nothing was installed'
	check "blackwell, windows not two: does not say not found" not_contains "$out" 'VF count was not found'
	rm -f "$FX/refuse-text"
	# Without a Blackwell card the same driver builds: the rows are not run.
	fx_exec --driver-file "$FX/host.run"
	check "no Blackwell card: the same driver installs" test "$rc" -eq 0
	check "no Blackwell card: no Blackwell refusal" not_contains "$out" 'Blackwell'
	check "no Blackwell card: the record names blackwell_vfcount=0" test "$(record_field blackwell_vfcount)" = 0
}

# --- marker-mode cases -------------------------------------------------------

# A build with no Ada card selected is the plain build of any 580.x driver. (An Ada build adds the
# placement row: case_ada_placement.)
case_plain() {
	fx_init "$FXROOT/plain" marker
	fx_marker_files
	rm -f "$FX/AAAA.text"
	fx_plain_text "$FX/AAAA.text" 1
	fx_exec --driver-file "$FX/host.run"
	check "plain: installs" test "$rc" -eq 0
	check "plain: completion line" contains "$out" 'NVIDIA'"'"'s module and plugin are prepared'
	check "plain: the record states no version verdict" record_is_plain
	check "plain: record names no Ada placement" test "$(record_field ada_placement)" = 0
	check "plain: record has no fb_placement key" test -z "$(grep -a fb_placement "$FX/root/var/lib/geforce-sriov/driver-build")"
	check "plain: record names the host version" test "$(record_field driver_version)" = 580.159.01
	check "plain: record flags" test "$(record_field display)/$(record_field host_cuda)" = 0/0
	check "plain: patched plugin copy installed" exists \
		"$FX/root/usr/lib/x86_64-linux-gnu/libnvidia-vgpu.so.580.159.01.geforce-sriov"
	check "plain: modprobe file written" test -f "$FX/root/etc/modprobe.d/geforce-sriov-nvidia.conf"
	check "plain: build tree kept" exists "$FX/root/var/lib/geforce-sriov/build/$kernel/nvidia.ko"
	check "plain: unrelated module not installed" test ! -e \
		"$FX/root/lib/modules/$kdir/updates/dkms/nvidia-uvm.ko"
	# A rerun is a no-op.
	fx_exec --driver-file "$FX/host.run"
	check "plain rerun: no-op" contains "$out" 'already prepared for'
	check "plain rerun: the result is unchanged" contains "$out" 'install_result=unchanged'
	# The patch set is an input of the rerun check. Failure detected: a package update that changes a patch file
	# is reported 'already prepared' and the modules keep the old patches.
	check "plain: record holds the patch-set digest" test -n "$(record_field patchset_sha256)"
	ps_before=$(record_field patchset_sha256)
	printf '# a later package\n' >>"$FX/patchdir/client-accept.patch"
	fx_exec --driver-file "$FX/host.run"
	check "changed patch file: succeeds" test "$rc" -eq 0
	check "changed patch file: a rebuild is planned and said so" contains "$out" 'the patch set or the generated tables changed'
	check "changed patch file: not reported as prepared" not_contains "$out" 'already prepared for'
	check "changed patch file: the record holds the new digest" test "$(record_field patchset_sha256)" != "$ps_before"
	fx_exec --driver-file "$FX/host.run"
	check "unchanged patch set, rerun: no-op" contains "$out" 'already prepared for'
	# A record without patchset_sha256: changed, once.
	record_unset patchset_sha256
	fx_exec --driver-file "$FX/host.run"
	check "record without the field: rebuilt" contains "$out" 'patchset_sha256 absent is recorded'
	check "record without the field: the field is written" test -n "$(record_field patchset_sha256)"
	fx_exec --driver-file "$FX/host.run"
	check "after the rebuild of a record without the field: no-op" contains "$out" 'already prepared for'
	# A plugin copy with the wrong mode is fixed, and that is a change.
	chmod 0644 "$FX/root/usr/lib/x86_64-linux-gnu/libnvidia-vgpu.so.580.159.01.geforce-sriov"
	fx_exec --driver-file "$FX/host.run"
	check "plain rerun: a mode fix is a change" contains "$out" 'install_result=changed'
	check "plain rerun: the mode is fixed" test \
		"$(stat -c %a "$FX/root/usr/lib/x86_64-linux-gnu/libnvidia-vgpu.so.580.159.01.geforce-sriov")" = 755
	# Foreign change is kept by --restore; an owned module is restored.
	module=$FX/root/lib/modules/$kdir/updates/dkms/nvidia.ko
	printf 'foreign\n' >"$module"
	fx_exec --restore
	check "plain restore: foreign module kept" contains "$out" 'it is not the module this script installed'
	check "plain restore: a kept core is a failed restore (exit 1)" test "$rc" -eq 1
	check "plain restore: the failure is reported as failed" contains "$out" \
		"was kept: it is not the module this script installed"
	check "plain restore: foreign module untouched" test "$(cat "$module")" = foreign
	check "plain restore: the backup stays for a later attempt" test -f \
		"$FX/root/var/lib/geforce-sriov/stock/$kernel/nvidia.ko"
	check "plain restore: a failed restore keeps the record, so the restore can be run again" test -e \
		"$FX/root/var/lib/geforce-sriov/driver-build"
	# A foreign file at the plugin copy's name is not removed.
	pcopy=$FX/root/usr/lib/x86_64-linux-gnu/libnvidia-vgpu.so.580.159.01.geforce-sriov
	printf 'foreign plugin\n' >"$pcopy"
	fx_exec --restore
	check "plain restore: foreign plugin copy kept" contains "$out" "left $pcopy"
	check "plain restore: foreign plugin copy untouched" test "$(cat "$pcopy")" = 'foreign plugin'
}

# Install and rebuild need a host with only NVIDIA's plugin files. ldconfig owns libnvidia-vgpu.so, the SONAME link of NVIDIA's
# plugin, and points it at the file of that SONAME that it ranks highest, so another regular libnvidia-vgpu.so.* file beside the
# plugin could take the link from the patched plugin copy.
case_plugin_strays() {
	# Failure detected: an install next to such a file succeeded, and the package's own ldconfig moved the link to it.
	fx_init "$FXROOT/plugin-stray" marker
	fx_marker_files
	pdir=$FX/root/usr/lib/x86_64-linux-gnu
	printf 'lab leftover\n' >"$pdir/libnvidia-vgpu.so.580.159.01.w19w5"
	printf 'backup\n' >"$pdir/libnvidia-vgpu.so.580.159.01.orig"
	printf 'interrupted\n' >"$pdir/libnvidia-vgpu.so.580.159.01.geforce-sriov.new"
	ln -s libnvidia-vgpu.so.580.159.01 "$pdir/libnvidia-vgpu.so.1"
	fx_exec --driver-file "$FX/host.run"
	check "stray plugin files: refused" test "$rc" -eq 3
	check "stray plugin files: each is named" contains "$out" \
		"sit next to NVIDIA's plugin $pdir/libnvidia-vgpu.so.580.159.01: $pdir/libnvidia-vgpu.so.580.159.01.orig $pdir/libnvidia-vgpu.so.580.159.01.w19w5. ldconfig may point libnvidia-vgpu.so at one of them"
	check "stray plugin files: the user is told to move them" contains "$out" "Move each of them out of $pdir"
	check "stray plugin files: the copy's .new is not named" not_contains "$out" 'geforce-sriov.new'
	check "stray plugin files: a link is not named" not_contains "$out" 'libnvidia-vgpu.so.1'
	check "stray plugin files: nothing was installed" test ! -e "$pdir/libnvidia-vgpu.so.580.159.01.geforce-sriov"
	mv "$pdir/libnvidia-vgpu.so.580.159.01.orig" "$pdir/libnvidia-vgpu.so.580.159.01.w19w5" "$FX/tmp/"
	fx_exec --driver-file "$FX/host.run"
	check "stray plugin files moved away: installs" test "$rc" -eq 0
	# Failure detected: rebuild reported "nothing to do" beside such a file, and ldconfig kept the link on it.
	printf 'lab leftover\n' >"$pdir/libnvidia-vgpu.so.580.159.01.w19w5"
	fx_exec --driver-file "$FX/host.run"
	check "stray plugin file, rerun: refused" test "$rc" -eq 3
	check "stray plugin file, rerun: it is named" contains "$out" \
		"sit next to NVIDIA's plugin $pdir/libnvidia-vgpu.so.580.159.01: $pdir/libnvidia-vgpu.so.580.159.01.w19w5."
	rm -f "$pdir/libnvidia-vgpu.so.580.159.01.w19w5"
	fx_exec --driver-file "$FX/host.run"
	check "stray plugin file moved away, rerun: unchanged" contains "$out" 'install_result=unchanged'
	# Failure detected: with the link moved off the copy (ldconfig), activation said to run rebuild and rebuild said "nothing to do".
	ln -sfn libnvidia-vgpu.so.580.159.01 "$pdir/libnvidia-vgpu.so"
	fx_exec --driver-file "$FX/host.run"
	check "link off the copy, rerun: succeeds" test "$rc" -eq 0
	check "link off the copy, rerun: not nothing to do" not_contains "$out" 'nothing to do'
	check "link off the copy, rerun: changed" not_contains "$out" 'install_result=unchanged'
	check "link off the copy, rerun: the link names the copy" \
		test "$(readlink "$pdir/libnvidia-vgpu.so")" = libnvidia-vgpu.so.580.159.01.geforce-sriov
	fx_exec --driver-file "$FX/host.run"
	check "link on the copy again, rerun: unchanged" contains "$out" 'install_result=unchanged'
	# Failure detected: with the record gone and the installed module already this build, the step wrote a record without
	# plugin_sha256, so activation refused: "no build record names the patched plugin copy".
	rm -f "$FX/root/var/lib/geforce-sriov/driver-build"
	fx_exec --driver-file "$FX/host.run"
	check "record rewritten: succeeds" test "$rc" -eq 0
	check "record rewritten: the installed module is recorded" contains "$out" 'recorded the installed module'
	check "record rewritten: the record names the copy's digest" test "$(record_field plugin_sha256)" = \
		"$(sha256sum "$pdir/libnvidia-vgpu.so.580.159.01.geforce-sriov" | cut -d' ' -f1)"
}

# The patch sites sit in NVIDIA's code, and where a build puts that code depends on the kernel it is
# built for: a kernel header that changes the objects linked before it moves it. Layout 2 puts each
# function at another place than layout 1, by different amounts. The build still installs,
# compared at the sites that follow the functions, and a build that changes any other byte, or a
# site to a byte other than the patched one, is refused.
case_layout_shift() {
	fx_init "$FXROOT/layout" marker
	fx_layout 2
	fx_marker_files
	fx_exec --driver-file "$FX/host.run"
	check "layout shift: a build whose sites moved installs" test "$rc" -eq 0
	check "layout shift: the record states no version verdict" record_is_plain
	check "layout shift: compared at the moved sites" contains "$out" 'at the patch sites of this build: 0x5a 0x5b 0x5c 0x5d'
	fx_init "$FXROOT/layout-byte" marker
	fx_layout 2
	fx_marker_files
	printf '\221' | dd of="$FX/AAAA.text" bs=1 seek=90 conv=notrunc status=none
	fx_exec --driver-file "$FX/host.run"
	check "layout shift, another byte at a site: refused" test "$rc" -eq 3
	check "layout shift, another byte at a site: names the site" contains "$out" \
		'module .text differences are not the patch sites of this build; first unexpected offset: 0x5a'
	fx_init "$FXROOT/layout-extra" marker
	fx_layout 2
	fx_marker_files
	fx_poke "$FX/AAAA.text" 20
	fx_exec --driver-file "$FX/host.run"
	check "layout shift, one more changed byte: refused" test "$rc" -eq 3
	check "layout shift, one more changed byte: names it" contains "$out" 'first unexpected offset: 0x14'
}

# A restore with no module for the kernel (it was purged) has nothing to restore: it ends clean and the record goes,
# so that no record outlives a finished uninstall.
case_restore_gone() {
	fx_init "$FXROOT/restore-gone" marker
	fx_marker_files
	rm -f "$FX/AAAA.text"
	fx_plain_text "$FX/AAAA.text" 1
	fx_exec --driver-file "$FX/host.run"
	check "restore gone: installs" test "$rc" -eq 0
	check "restore gone: a record exists" test -f "$FX/root/var/lib/geforce-sriov/driver-build"
	rm -f "$FX/root/lib/modules/$kdir/updates/dkms/nvidia.ko"
	fx_exec --restore
	check "restore gone: nothing to restore" contains "$out" 'nothing to restore'
	check "restore gone: exits 0" test "$rc" -eq 0
	check "restore gone: the record is removed" test ! -e "$FX/root/var/lib/geforce-sriov/driver-build"
}

# NVIDIA's host package is installed again for the same kernel and install runs once more: the installed
# module is NVIDIA's new one, which is what an uninstall must put back, not the backup of the old one.
case_stock_replaced() {
	fx_init "$FXROOT/stock-replaced" marker
	fx_marker_files
	fx_exec --driver-file "$FX/host.run"
	check "stock replaced: the first install succeeds" test "$rc" -eq 0
	module=$FX/root/lib/modules/$kdir/updates/dkms/nvidia.ko
	backup=$FX/root/var/lib/geforce-sriov/stock/$kernel/nvidia.ko
	old_stock=$(sha256sum "$backup" | cut -d' ' -f1)
	printf 'text=BBBB\nid=replaced-id\n' >"$module"
	new_stock=$(sha256sum "$module" | cut -d' ' -f1)
	check "stock replaced: the fixture's two stock modules differ" test "$old_stock" != "$new_stock"
	fx_exec --driver-file "$FX/host.run"
	check "stock replaced: the second install succeeds" test "$rc" -eq 0
	check "stock replaced: the backup is the module NVIDIA installed last" test \
		"$(sha256sum "$backup" | cut -d' ' -f1)" = "$new_stock"
	check "stock replaced: the record names that backup" test "$(record_field stock_sha256)" = "$new_stock"
	fx_exec --restore
	check "stock replaced: uninstall puts NVIDIA's last module back" test \
		"$(sha256sum "$module" | cut -d' ' -f1)" = "$new_stock"
	check "stock replaced: the restore succeeds" test "$rc" -eq 0
}

# A copy of our build signed for Secure Boot (same build-id, other bytes) is still our build: installing
# again keeps the backup of NVIDIA's module and does not replace it with our own output.
case_signed_reinstall() {
	fx_init "$FXROOT/signed-reinstall" marker
	fx_marker_files
	fx_exec --driver-file "$FX/host.run"
	module=$FX/root/lib/modules/$kdir/updates/dkms/nvidia.ko
	backup=$FX/root/var/lib/geforce-sriov/stock/$kernel/nvidia.ko
	old_stock=$(sha256sum "$backup" | cut -d' ' -f1)
	printf 'text=AAAA\nid=built-id\nsignature\n' >"$module"
	fx_exec --driver-file "$FX/host.run"
	check "signed reinstall: the install succeeds" test "$rc" -eq 0
	check "signed reinstall: the backup is still NVIDIA's original module" test \
		"$(sha256sum "$backup" | cut -d' ' -f1)" = "$old_stock"
}

# --restore tells our own build, changed since install, from a module that is not ours. The same build-id
# with other bytes (a signed copy for Secure Boot) is ours: it stays and the restore fails. Another build-id
# is NVIDIA's package installed again: nothing is put back and the old backup and record are removed.
case_restore_modified_and_replaced() {
	fx_init "$FXROOT/restore-signed" marker
	fx_marker_files
	fx_exec --driver-file "$FX/host.run"
	check "restore kinds: the install succeeds" test "$rc" -eq 0
	module=$FX/root/lib/modules/$kdir/updates/dkms/nvidia.ko
	state=$FX/root/var/lib/geforce-sriov
	printf 'text=AAAA\nid=built-id\nsignature\n' >"$module"
	fx_exec --restore
	check "signed build: the restore fails (exit 1)" test "$rc" -eq 1
	check "signed build: the module stays" test "$(sed -n '3p' "$module")" = signature
	check "signed build: the backup and the record stay" test -f "$state/stock/$kernel/nvidia.ko" -a -f "$state/driver-build"
	check "signed build: the failure is named" contains "$out" "was kept: it is not the module this script installed"
	fx_init "$FXROOT/restore-replaced" marker
	fx_marker_files
	fx_exec --driver-file "$FX/host.run"
	module=$FX/root/lib/modules/$kdir/updates/dkms/nvidia.ko
	state=$FX/root/var/lib/geforce-sriov
	printf 'text=BBBB\nid=replaced-id\n' >"$module"
	fx_exec --restore
	check "replaced module: the restore succeeds" test "$rc" -eq 0
	check "replaced module: NVIDIA's module is untouched" test "$(sed -n '2p' "$module")" = id=replaced-id
	check "replaced module: the stale backup is gone" test ! -e "$state/stock/$kernel/nvidia.ko"
	check "replaced module: no stock directory is left" test ! -e "$state/stock"
	check "replaced module: the stale record is gone" test ! -e "$state/driver-build"
	check "replaced module: it is reported" contains "$out" 'it is another build, so nothing is put back'
}

# The plugin copy: NVIDIA's plugin takes one row, plugin-gr-caps, only with --gr-caps (case_gr_caps), and a row the plugin
# carries already is not applied again. The patch tool says which from the file's own bytes, never a table. The record holds
# the digest of the copy as made at run time, and a copy that is not the one of this host is replaced. No GPU generation
# adds a plugin row.
case_plugin_rows() {
	fx_init "$FXROOT/plugin-rows" marker
	fx_marker_files
	pcopy=$FX/root/usr/lib/x86_64-linux-gnu/libnvidia-vgpu.so.580.159.01.geforce-sriov
	# An Ampere-only host (no flag): catches a plugin row made on a host where no card reaches its code.
	: >"$FX/stages.log"
	fx_exec
	check "plugin rows, Ampere only: the stock plugin builds" test "$rc" -eq 0
	check "plugin rows, Ampere only: no plugin row ran" not_contains "$(cat "$FX/stages.log")" plugin-
	check "plugin rows, Ampere only: no plugin row is applied" not_contains "$out" "'--row' 'plugin-"
	check "plugin rows, Ampere only: the copy is the stock plugin" test "$(cat "$pcopy")" = stock-plugin
	check "plugin rows: the record's plugin digest is that of the copy" test \
		"$(record_field plugin_sha256)" = "$(real_digest stock-plugin)"
	check "plugin rows: the record keeps the digest of the input plugin" test \
		"$(record_field plugin_sha256_input)" = "$(real_digest stock-plugin)"
	check "plugin rows: no notice about versions" not_contains "$out" 'Best effort'
	fx_exec
	check "plugin rows, rerun: the copy is recognised and nothing is done" contains "$out" 'already prepared for'
	# An Ada card added later, with host use: both Ada rows are object rows, and the plugin copy stays the stock plugin.
	# Detects a plugin row (the retired plugin-mixed or plugin-div4) made for an Ada card.
	rm -f "$FX/AAAA.text"
	fx_plain_text "$FX/AAAA.text" 1 2
	: >"$FX/stages.log"
	fx_exec --driver-file "$FX/host.run" --ada-selected --ada-host-use
	check "plugin rows, Ada added: built again" contains "$out" 'ada_placement=0 and ada_placement=1 is asked for; the modules are built again'
	check "plugin rows, Ada added: no plugin row ran" not_contains "$(cat "$FX/stages.log")" plugin-
	check "plugin rows, Ada added: the copy is the stock plugin" test "$(cat "$pcopy")" = stock-plugin
	check "plugin rows, Ada added: the record has no plugin_divisor" test -z "$(grep '^plugin_divisor=' "$FX/root/var/lib/geforce-sriov/driver-build")"
	fx_exec --driver-file "$FX/host.run" --ada-selected --ada-host-use
	check "plugin rows, Ada, rerun: nothing is done" contains "$out" 'already prepared for'
	# A Blackwell-only host: catches a plugin row made because the Blackwell rows were.
	fx_init "$FXROOT/plugin-blackwell" marker
	fx_marker_files
	rm -f "$FX/AAAA.text"
	fx_plain_text "$FX/AAAA.text" 1 0 1
	: >"$FX/stages.log"
	fx_exec --driver-file "$FX/host.run" --blackwell-vfs 3
	check "plugin rows, Blackwell only: installs" test "$rc" -eq 0
	check "plugin rows, Blackwell only: no plugin row ran" not_contains "$(cat "$FX/stages.log")" plugin-
	check "plugin rows, Blackwell only: the copy is the stock plugin" test \
		"$(cat "$FX/root/usr/lib/x86_64-linux-gnu/libnvidia-vgpu.so.580.159.01.geforce-sriov")" = stock-plugin
	# A plugin that carries the row already is copied, and no plugin row runs, also without --gr-caps.
	fx_init "$FXROOT/plugin-patched" marker
	fx_marker_files
	printf 'stock-plugin-grcaps\n' >"$FX/root/usr/lib/x86_64-linux-gnu/libnvidia-vgpu.so.580.159.01"
	: >"$FX/stages.log"
	fx_exec
	check "patched plugin: builds" test "$rc" -eq 0
	check "patched plugin: no plugin row ran" not_contains "$(cat "$FX/stages.log")" plugin-
	check "patched plugin: the copy is the plugin" test \
		"$(cat "$FX/root/usr/lib/x86_64-linux-gnu/libnvidia-vgpu.so.580.159.01.geforce-sriov")" = stock-plugin-grcaps
	fx_exec
	check "patched plugin, rerun: nothing is done" contains "$out" 'already prepared for'
}

# The plugin row plugin-gr-caps (--gr-caps, which the CLI always passes): the last plugin row, in the preflight and the build, made
# into the patched plugin copy itself and recorded as gr_caps=1; another value builds again, and the revert is the plugin copy's.
# Detects a second copy beside the patched one, a row that is not recorded, or a flag change that keeps the old copy.
case_gr_caps() {
	fx_init "$FXROOT/gr-caps" marker
	fx_marker_files
	pdir=$FX/root/usr/lib/x86_64-linux-gnu
	pcopy=$pdir/libnvidia-vgpu.so.580.159.01.geforce-sriov
	: >"$FX/stages.log"
	fx_exec --gr-caps
	check "gr-caps: builds" test "$rc" -eq 0
	check "gr-caps: the row runs in the preflight and the build" test \
		"$(grep '^plugin-' "$FX/stages.log" | tr '\n' ' ')" = 'plugin-gr-caps plugin-gr-caps '
	check "gr-caps: the patched plugin copy carries the row" test "$(cat "$pcopy")" = stock-plugin-grcaps
	check "gr-caps: the link names the patched plugin copy" test "$(readlink "$pdir/libnvidia-vgpu.so")" = libnvidia-vgpu.so.580.159.01.geforce-sriov
	check "gr-caps: no second copy" test -z "$(find "$pdir" -name '*.grcaps')"
	check "gr-caps: recorded" test "$(record_field gr_caps)" = 1
	check "gr-caps: the record's plugin digest is that of the copy" test "$(record_field plugin_sha256)" = "$(real_digest stock-plugin-grcaps)"
	fx_exec --gr-caps
	check "gr-caps, rerun: nothing is done" contains "$out" 'already prepared for'
	# Without --gr-caps (a build of the script alone): built again, and the copy is the stock plugin's bytes.
	fx_exec
	check "gr-caps off: built again" contains "$out" 'made with gr_caps=1 and gr_caps=0 is asked for; the modules are built again'
	check "gr-caps off: the copy is the stock plugin" test "$(cat "$pcopy")" = stock-plugin
	check "gr-caps off: recorded" test "$(record_field gr_caps)" = 0
	# A copy with the row on a host without it is not this host's copy.
	printf 'stock-plugin-grcaps\n' >"$pcopy"
	fx_exec
	check "gr-caps off, a copy with the row: replaced" contains "$out" 'installing the patched plugin copy and pointing'
	check "gr-caps off, a copy with the row: now the stock plugin" test "$(cat "$pcopy")" = stock-plugin
	# With an Ada card the row is still the one plugin row.
	rm -f "$FX/AAAA.text"
	fx_plain_text "$FX/AAAA.text" 1 1
	: >"$FX/stages.log"
	fx_exec --driver-file "$FX/host.run" --ada-selected --gr-caps
	check "gr-caps, Ada: builds" test "$rc" -eq 0
	check "gr-caps, Ada: the one plugin row, in the preflight and the build" test \
		"$(grep '^plugin-' "$FX/stages.log" | tr '\n' ' ')" = 'plugin-gr-caps plugin-gr-caps '
	check "gr-caps, Ada: the copy carries the row" test "$(cat "$pcopy")" = stock-plugin-grcaps
	# The revert takes the copy away with the build: the link names NVIDIA's plugin again.
	fx_exec --restore
	check "gr-caps, restore: exits 0" test "$rc" -eq 0
	check "gr-caps, restore: the link names the stock plugin" test "$(readlink "$pdir/libnvidia-vgpu.so")" = libnvidia-vgpu.so.580.159.01
	check "gr-caps, restore: the copy is gone" test ! -e "$pcopy"
}

case_identity_refused() {
	fx_init "$FXROOT/identity" marker
	fx_marker_files
	: >"$FX/src/Kbuild"
	fx_exec --driver-file "$FX/host.run"
	check "unreadable host identity: refused" test "$rc" -eq 3
	check "unreadable host identity: named" contains "$out" 'cannot determine the host driver version'
	check "unreadable host identity: nothing installed" test ! -e \
		"$FX/root/var/lib/geforce-sriov/driver-build"
	printf '%s\n' '-DNV_VERSION_STRING=\"580.159.01\"' '-DNV_VERSION_STRING=\"580.159.03\"' >"$FX/src/Kbuild"
	fx_exec --driver-file "$FX/host.run"
	check "contradictory host identity: refused" test "$rc" -eq 3
	check "contradictory host identity: nothing installed" test ! -e \
		"$FX/root/var/lib/geforce-sriov/driver-build"
}

# A required patch site that the patch tool does not find refuses before anything is installed, with the tool's
# own reason; no version is named or suggested.
case_site_refused() {
	fx_init "$FXROOT/refused" marker
	fx_marker_files
	printf 'REFUSE: no anchor\n' >"$FX/src/nvidia/nv-kernel.o_binary"
	fx_exec
	check "missing site: refused with exit 3" test "$rc" -eq 3
	check "missing site: nothing installed" test ! -e \
		"$FX/root/var/lib/geforce-sriov/driver-build"
	check "missing site: no modprobe file" test ! -e "$FX/root/etc/modprobe.d/geforce-sriov-nvidia.conf"
	check "missing site: names the failed anchor" contains "$out" 'anchor fixture'
	check "missing site: says the patch tool refused, and nothing was installed" contains "$out" \
		'the patch tool refused a revision, its reason is above; nothing was installed'
	check "missing site: suggests no version" not_contains "$out" 'Install NVIDIA'
}

# install checks NVIDIA's extracted package with --preflight-only before NVIDIA's installer runs: the patch sites of its object and of the
# plugin at its root, found by the patch tool, and nothing written to the host either way.
case_preflight_only() {
	fx_init "$FXROOT/preflight-only" marker
	fx_marker_files
	cp "$FX/root/usr/lib/x86_64-linux-gnu/libnvidia-vgpu.so.580.159.01" "$FX/src/"
	fx_exec --preflight-only
	check "preflight only: a package whose sites are all found passes" test "$rc" -eq 0
	check "preflight only: says every site is found" contains "$out" 'every patch site of libnvidia-vgpu.so.580.159.01 is found exactly once'
	check "preflight only: nothing written to the host" test ! -e "$FX/root/var/lib/geforce-sriov"
	printf 'REFUSE: no anchor\n' >"$FX/src/nvidia/nv-kernel.o_binary"
	fx_exec --preflight-only
	check "preflight only: a site that is not found refuses with exit 3" test "$rc" -eq 3
	check "preflight only: names the failed anchor" contains "$out" 'anchor fixture'
	check "preflight only: says nothing was installed" contains "$out" 'the patch tool refused a revision of this package'
	check "preflight only: still nothing written" test ! -e "$FX/root/var/lib/geforce-sriov"
	cp "$FX/obj/stock" "$FX/src/nvidia/nv-kernel.o_binary"
	rm "$FX/src/libnvidia-vgpu.so.580.159.01"
	fx_exec --preflight-only
	check "preflight only: a package without the plugin is refused" test "$rc" -eq 3
	check "preflight only: the refusal names the plugin" contains "$out" 'the package has no libnvidia-vgpu.so.580.159.01'
}

# A package is a shell script and extracting it runs it. NVIDIA's packages are supplied by the user and have no
# pinned digest, so a file of any name is run, after one plain notice that says so.
case_package_notice() {
	fx_init "$FXROOT/pkgnotice" marker
	fx_marker_files
	pkg=$FX/NVIDIA-Linux-x86_64-580.159.01-vgpu-kvm.run
	printf '#!/bin/sh\n: >"%s/ran"\nexit 0\n' "$FX" >"$pkg"
	fx_exec --driver-file "$pkg"
	check "package notice: a file under the name of a version is run" test -e "$FX/ran"
	check "package notice: one notice says so" test "$(printf '%s\n' "$out" | grep -c 'is a shell script and is run to extract it')" -eq 1
	check "package notice: no digest is looked up" not_contains "$out" 'recorded'
	check "package notice: a package that extracts nothing is refused" test "$rc" -eq 3
	check "package notice: the refusal says why" contains "$out" 'package extraction produced no directory'
	check "package notice: nothing installed" test ! -e "$FX/root/var/lib/geforce-sriov/driver-build"
}

# The digest of a marker file as the fixture's own tools see it.
real_digest() { printf '%s\n' "$1" | "$REAL_SHA" | cut -d' ' -f1; }
# The fixture host of another version of the R580 family: its tree declares the version and NVIDIA's plugin carries it.
fx_version() {
	fx_init "$FXROOT/$1" marker
	fx_marker_files
	printf '%s\n' "-DNV_VERSION_STRING=\\\"$2\\\"" >"$FX/src/Kbuild"
	mv "$FX/root/usr/lib/x86_64-linux-gnu/libnvidia-vgpu.so.580.159.01" \
		"$FX/root/usr/lib/x86_64-linux-gnu/libnvidia-vgpu.so.$2"
}
# Every 580.x driver is built: no list of versions exists, so a version that was never seen is planned, built,
# recorded under its own name, found again by its own plugin name and restored.
case_any_version() {
	pcopy_dir=usr/lib/x86_64-linux-gnu

	fx_version any-version 580.65.05
	fx_exec --dry-run
	check "any version, plan: exits 0" test "$rc" -eq 0
	check "any version, plan: its own plugin" contains "$out" "/libnvidia-vgpu.so.580.65.05'"
	check "any version, plan: its own sites" contains "$out" \
		'require differences at exactly the patch sites, with exactly the patched bytes'
	check "any version, plan: no classification" not_contains "$out" 'classification'
	fx_exec
	check "any version: the build installs" test "$rc" -eq 0
	check "any version: the record names it" test "$(record_field driver_version)" = 580.65.05
	check "any version: the record states no version verdict" record_is_plain
	check "any version: nothing is said about a best effort" not_contains "$out" 'Best effort'
	check "any version: its plugin copy is installed (no Ada card: the stock plugin's bytes)" test \
		"$(real_digest stock-plugin)" = "$("$REAL_SHA" "$FX/root/$pcopy_dir/libnvidia-vgpu.so.580.65.05.geforce-sriov" | cut -d' ' -f1)"
	check "any version: the link points at that copy" test \
		"$(readlink "$FX/root/$pcopy_dir/libnvidia-vgpu.so")" = libnvidia-vgpu.so.580.65.05.geforce-sriov
	# The plugin copy and the link are the driver step's own, not manifest entries: its --restore removes them.
	check "any version: the step lists no plugin copy in an installed-files manifest" test ! -e "$FX/root/var/lib/geforce-sriov/installed-files"
	fx_exec
	check "any version, rerun: nothing to do" contains "$out" 'install_result=unchanged'
	fx_exec --restore
	check "any version, restore: exit 0" test "$rc" -eq 0
	check "any version, restore: the link is back at its stock plugin" test \
		"$(readlink "$FX/root/$pcopy_dir/libnvidia-vgpu.so")" = libnvidia-vgpu.so.580.65.05
	check "any version, restore: the copy is gone" test ! -e \
		"$FX/root/$pcopy_dir/libnvidia-vgpu.so.580.65.05.geforce-sriov"
	check "any version, restore: the stock module is back" test \
		"$(cat "$FX/root/lib/modules/$kdir/updates/dkms/nvidia.ko")" = "$(printf 'text=BBBB\nid=installed-id\n')"

	# A module with one more changed byte than the patch sites is not this version's build.
	fx_version any-version-extra 580.999.2
	fx_poke "$FX/AAAA.text" 20
	fx_exec
	check "any version, other offsets: refused" test "$rc" -eq 3
	check "any version, other offsets: names the first one" contains "$out" \
		'module .text differences are not the patch sites of this build; first unexpected offset: 0x14'
	check "any version, extra byte: no record" test ! -e "$FX/root/var/lib/geforce-sriov/driver-build"

	# A host of another major release is refused before anything is written, by the plan as by the build, and the
	# refusal names the version and the family that is built, and no build to use instead.
	fx_version other-major 590.1.1
	tree_before=$(cd "$FX/root" && find . | LC_ALL=C sort && cat "lib/modules/$kdir/updates/dkms/nvidia.ko")
	fx_exec --dry-run
	check "other major, plan: refused with exit 3" test "$rc" -eq 3
	check "other major, plan: names the version and the family" contains "$out" \
		'the host driver 590.1.1 belongs to the R590 family, and this release builds for the R580 family only'
	fx_exec
	check "other major: refused with exit 3" test "$rc" -eq 3
	check "other major: names the version and the family" contains "$out" \
		'the host driver 590.1.1 belongs to the R590 family, and this release builds for the R580 family only. Install a vGPU host driver of the R580 family'
	check "other major: refused before the preflight" not_contains "$out" 'preflight'
	check "other major: no file under the root changed" test \
		"$(cd "$FX/root" && find . | LC_ALL=C sort && cat "lib/modules/$kdir/updates/dkms/nvidia.ko")" = "$tree_before"
}

# A clean commit leaves no journal and no staged file behind, and an older journal is still read.
case_interrupted_commit() {
	fx_init "$FXROOT/interrupted" marker
	fx_marker_files
	fx_exec --driver-file "$FX/host.run"
	check "commit: the install succeeds" test "$rc" -eq 0
	rec=$FX/root/var/lib/geforce-sriov/driver-build
	check "commit: no journal after a clean run" test ! -e "$rec.gs-new"
	check "commit: no staged plugin after a clean run" test ! -e "$FX/root/var/lib/geforce-sriov/plugin-copy.gs-new"
	check "commit: no copy of a replaced file after a clean run" test ! -e "$FX/root/var/lib/geforce-sriov/txn"
	check "commit: no temporary module name is left" test ! -e \
		"$FX/root/lib/modules/$kdir/updates/dkms/nvidia.ko.gs-new"
	check "commit: the module is renamed into place" contains "$out" 'nvidia.ko.gs-new'
	check "commit: the published record has no journal line" test -z "$(sed -n '/^journal_/p' "$rec")"
	# A journal in the first form of this commit, which had no journal lines: its module is in place,
	# so its record is published.
	mv "$rec" "$rec.gs-new"
	fx_exec --restore
	check "commit: an older journal is published" contains "$out" 'its record is now in place'
	check "commit: restore then returns the stock module" contains "$out" 'restored the stock module'
	# A leftover that names no module is not a journal.
	mkdir -p "${rec%/*}"
	printf 'kernel=%s\nmodule_sha256=0000\n' "$kernel" >"$rec.gs-new"
	fx_exec --restore
	check "commit: a leftover that names no module is removed" test ! -e "$rec.gs-new"
	check "commit: and it is not taken for the record" test ! -e "$rec"
}

# --- ELF-mode cases ----------------------------------------------------------

case_cuda() {
	fx_init "$FXROOT/cuda" elf
	if ! fx_elf_files; then
		say 'SKIP: no C compiler or linker for the ELF fixtures'
		return 0
	fi
	stock_core=$(sha256sum "$FX/root/lib/modules/$kdir/updates/dkms/nvidia.ko" | cut -d' ' -f1)
	fx_exec --host-cuda --companion-source "$FX/companion"
	check "host CUDA: installs" test "$rc" -eq 0
	check "host CUDA: uvm installed" exists "$FX/root/lib/modules/$kdir/updates/dkms/nvidia-uvm.ko"
	check "host CUDA: record flag" test "$(record_field host_cuda)" = 1
	check "host CUDA: uvm digest recorded" test -n "$(record_field module_nvidia_uvm_sha256)"
	check "host CUDA: uvm stamp is the host version" test "$(record_field module_nvidia_uvm_stamp)" = 580.159.01
	check "host CUDA: second-input-only header imported" exists \
		"$FX/root/var/lib/geforce-sriov/build/$kernel/common/inc/second-only.h"
	check "host CUDA: the record states no version verdict" record_is_plain
	# A later plain request drops UVM; the core is unchanged by that request.
	fx_exec
	check "retire: the plain build keeps the same core" test "$rc" -eq 0
	check "retire: uvm removed" test ! -e "$FX/root/lib/modules/$kdir/updates/dkms/nvidia-uvm.ko"
	check "retire: uvm backup removed" test ! -e "$FX/root/var/lib/geforce-sriov/stock/$kernel/nvidia-uvm.ko"
	check "retire: record no longer names uvm" test -z "$(record_field module_nvidia_uvm_path)"
	check "retire: record feature flags" test "$(record_field host_cuda)/$(record_field display)" = 0/0
	# The stock backup survived the feature change, so restore returns the original module.
	fx_exec --restore
	check "retire: restore returns the stock core" test \
		"$(sha256sum "$FX/root/lib/modules/$kdir/updates/dkms/nvidia.ko" | cut -d' ' -f1)" = "$stock_core"
	# A fresh host with a module whose vermagic differs.
	fx_init "$FXROOT/cuda-vermagic" elf
	fx_elf_files || return 0
	uvm=$FX/modules/nvidia-uvm.ko
	python3 - "$FX/objects/uvm.modinfo" <<'PYMOD'
import sys
fields = ['vermagic=other SMP mod_unload', 'version=580.159.01', 'depends=nvidia']
open(sys.argv[1], 'wb').write(b'\0'.join(f.encode() for f in fields) + b'\0')
PYMOD
	objcopy --update-section ".modinfo=$FX/objects/uvm.modinfo" \
		--update-section "__versions=$FX/objects/nvidia-uvm.versions" "$uvm" "$uvm.new"
	mv "$uvm.new" "$uvm"
	fx_exec --host-cuda --companion-source "$FX/companion"
	check "ABI gate, wrong vermagic: refused" test "$rc" -eq 3
	check "ABI gate, wrong vermagic: names vermagic" contains "$out" 'vermagic'
	check "ABI gate, wrong vermagic: uvm not installed" test ! -e \
		"$FX/root/lib/modules/$kdir/updates/dkms/nvidia-uvm.ko"
}

# The Linux driver package's .manifest, as NVIDIA's packages have it (the description, the version, the modules, then one
# line per file from standard input), and the kernel directory of the same version: the driver step selects a set by it.
fx_manifest() {
	{
		printf 'NVIDIA Accelerated Graphics Driver for Linux-x86_64\n%s\n \nnvidia nvidia-uvm nvidia-modeset nvidia-drm\n \n \n \n \n' "$1"
		cat
	} >"$FX/companion/.manifest"
	printf '%s\n' "-DNV_VERSION_STRING=\\\"$1\\\"" >"$FX/companion/kernel/Kbuild"
}
# fx_lib FILE SONAME [LINKER ARGUMENTS]: a shared library of the package (FILE below companion/), naming SONAME.
fx_lib() {
	printf 'int fixture_%s(void) { return 1; }\n' "$(printf '%s' "${1##*/}" | tr -c 'a-z\n' '_')" >"$FX/objects/lib.c"
	mkdir -p "$(dirname "$FX/companion/$1")"
	f=$1 s=$2
	shift 2
	"${CC:-gcc}" -shared -fPIC -Wl,-soname,"$s" "$@" -o "$FX/companion/$f" "$FX/objects/lib.c"
}

# NVIDIA's CUDA libraries for host CUDA: with --cuda-stage the driver step copies the files of the CUDA modules from the
# second package into a directory of their own, with an index, for the CLI to install.
fx_cuda_libs() {
	v=$2
	fx_lib "libcuda.so.$v" libcuda.so.1
	fx_lib "32/libcuda.so.$v" libcuda.so.1
	fx_lib "libnvidia-ptxjitcompiler.so.$v" libnvidia-ptxjitcompiler.so.1
	fx_lib "libnvidia-nvvm.so.$v" libnvidia-nvvm.so.4
	fx_lib libnvidia-nvvm70.so.4 libnvidia-nvvm70.so.4
	fx_lib "libnvidia-ml.so.$v" libnvidia-ml.so.1
	fx_lib "libnvcuvid.so.$v" libnvcuvid.so.1
	fx_lib "32/libnvcuvid.so.$v" libnvcuvid.so.1
	# NVENC's library links against NVDEC's, by the name the loader follows, as in NVIDIA's package.
	fx_lib "libnvidia-encode.so.$v" libnvidia-encode.so.1 -Wl,--no-as-needed "$FX/companion/libnvcuvid.so.$v"
	fx_lib "libnvoptix.so.$v" libnvoptix.so.1
	fx_lib "libnvidia-rtcore.so.$v" "libnvidia-rtcore.so.$v"
	fx_lib "libnvidia-opencl.so.$v" libnvidia-opencl.so.1
	fx_lib libOpenCL.so.1.0.0 libOpenCL.so.1
	printf 'optix data %s\n' "$v" >"$FX/companion/nvoptix.bin"
	printf 'libnvidia-opencl.so.1\n' >"$FX/companion/nvidia.icd"
	for p in nvidia-cuda-mps-control nvidia-persistenced nvidia-smi nvidia-debugdump nvidia-modprobe nvidia-bug-report.sh; do
		printf '#!/bin/sh\necho %s %s\n' "$p" "$1" >"$FX/companion/$p"
	done
	printf 'manual\n' >"$FX/companion/nvidia-persistenced.1.gz"
	ln -sf "libcuda.so.$v" "$FX/companion/libcuda.so.1"
	fx_manifest "$v" <<EOF
libcuda.so.$v 0755 CUDA_LIB NATIVE / MODULE:gpgpu
libcuda.so.1 0000 CUDA_SYMLINK NATIVE / libcuda.so.$v MODULE:gpgpu
libcuda.so 0000 CUDA_SYMLINK NATIVE / libcuda.so.1 MODULE:gpgpu
./32/libcuda.so.$v 0755 CUDA_LIB COMPAT32 / MODULE:gpgpu
libcuda.so.1 0000 CUDA_SYMLINK COMPAT32 / libcuda.so.$v MODULE:gpgpu
libnvidia-ptxjitcompiler.so.$v 0755 CUDA_LIB NATIVE / MODULE:gpgpucomp
libnvidia-ptxjitcompiler.so.1 0000 CUDA_SYMLINK NATIVE / libnvidia-ptxjitcompiler.so.$v MODULE:gpgpucomp
libnvidia-nvvm.so.$v 0755 CUDA_LIB NATIVE / MODULE:compiler
libnvidia-nvvm.so.4 0000 CUDA_SYMLINK NATIVE / libnvidia-nvvm.so.$v MODULE:compiler
libnvidia-nvvm70.so.4 0755 CUDA_LIB NATIVE / MODULE:compiler
libnvidia-ml.so.$v 0755 CUDA_LIB NATIVE / MODULE:nvml
libnvidia-ml.so.1 0000 CUDA_SYMLINK NATIVE / libnvidia-ml.so.$v MODULE:nvml
libnvcuvid.so.$v 0755 NVCUVID_LIB NATIVE MODULE:nvcuvid
libnvcuvid.so.1 0000 NVCUVID_LIB_SYMLINK NATIVE libnvcuvid.so.$v MODULE:nvcuvid
./32/libnvcuvid.so.$v 0755 NVCUVID_LIB COMPAT32 MODULE:nvcuvid
libnvcuvid.so.1 0000 NVCUVID_LIB_SYMLINK COMPAT32 libnvcuvid.so.$v MODULE:nvcuvid
libnvidia-encode.so.$v 0755 ENCODEAPI_LIB NATIVE MODULE:encodeapi
libnvidia-encode.so.1 0000 ENCODEAPI_LIB_SYMLINK NATIVE libnvidia-encode.so.$v MODULE:encodeapi
libnvoptix.so.$v 0755 OPENGL_LIB NATIVE MODULE:optix
libnvoptix.so.1 0000 OPENGL_SYMLINK NATIVE libnvoptix.so.$v MODULE:optix
libnvidia-rtcore.so.$v 0755 OPENGL_LIB NATIVE MODULE:raytracing
libnvidia-opencl.so.$v 0755 OPENCL_LIB NATIVE / MODULE:gpgpu
libnvidia-opencl.so.1 0000 OPENCL_LIB_SYMLINK NATIVE / libnvidia-opencl.so.$v MODULE:gpgpu
libOpenCL.so.1.0.0 0755 OPENCL_WRAPPER_LIB NATIVE / MODULE:gpgpu
libOpenCL.so.1 0000 OPENCL_WRAPPER_SYMLINK NATIVE / libOpenCL.so.1.0.0 MODULE:gpgpu
nvoptix.bin 0444 OPENGL_DATA /usr/share/nvidia MODULE:optix
nvidia.icd 0444 CUDA_ICD MODULE:gpgpu
nvidia-cuda-mps-control 0755 UTILITY_BINARY MODULE:gpgpu
nvidia-persistenced 0755 UTILITY_BINARY MODULE:nvpd
nvidia-persistenced.1.gz 0444 MANPAGE man1/ MODULE:nvpd
nvidia-persistenced-init.tar.bz2 0644 DOCUMENTATION share/doc/NVIDIA_GLX-1.0/samples/ MODULE:nvpd
nvidia-smi 0755 UTILITY_BINARY MODULE:nvml
nvidia-debugdump 0755 UTILITY_BINARY MODULE:nvml
nvidia-modprobe 04755 NVIDIA_MODPROBE /usr/bin/ MODULE:installer
nvidia-bug-report.sh 0755 UTILITY_BINARY MODULE:installer
EOF
}
idx() { cat "$stage/index"; }
case_cuda_libs() {
	fx_init "$FXROOT/cuda-libs" elf
	if ! fx_elf_files; then
		say 'SKIP: no C compiler or linker for the ELF fixtures'
		return 0
	fi
	stage=$FX/root/var/lib/geforce-sriov/host-cuda
	fx_cuda_libs 1 580.159.03
	# Without --cuda-stage nothing is looked for.
	fx_exec --host-cuda --companion-source "$FX/companion"
	check "CUDA libraries, not asked for: installs" test "$rc" -eq 0
	check "CUDA libraries, not asked for: none is staged" test ! -e "$stage"
	fx_exec
	# After a build.
	fx_exec --host-cuda --companion-source "$FX/companion" --cuda-stage "$stage"
	check "CUDA libraries: installs" test "$rc" -eq 0
	check "CUDA libraries: said" contains "$out" \
		"NVIDIA's CUDA libraries and programs 580.159.03 are ready to be installed: libcuda.so.580.159.03 32/libcuda.so.580.159.03 libnvidia-ptxjitcompiler.so.580.159.03"
	check "CUDA libraries: the ones the package lacks are named" contains "$out" \
		'warning: the Linux driver package does not have libnvidia-gpucomp libcudadebugger libnvidia-opticalflow libnvidia-sandboxutils libnvidia-pkcs11 libnvidia-pkcs11-openssl3; a CUDA program that needs it may fail'
	check "CUDA libraries: NVENC's library needs NVDEC's, which is taken too" not_contains "$out" 'links against libnvcuvid.so.1'
	check "CUDA libraries: the index names the version" test "$(sed -n 's/^version=//p' "$stage/index")" = 580.159.03
	check "CUDA libraries: libcuda with its mode and digest, for the library directory" contains "$(idx)" \
		"file=lib libcuda.so.580.159.03 0755 $(sha256sum "$FX/companion/libcuda.so.580.159.03" | cut -d' ' -f1) libcuda.so.580.159.03"
	# A failure it catches: a link of NVIDIA's installer left out, so a program asking for libcuda.so.1 or a build linking -lcuda finds none.
	check "CUDA libraries: the links NVIDIA's installer makes" test \
		"$(grep -c '^link=lib libcuda\.so\.1 libcuda\.so\.580\.159\.03$\|^link=lib libcuda\.so libcuda\.so\.1$\|^link=lib libnvidia-nvvm\.so\.4 libnvidia-nvvm\.so\.580\.159\.03$\|^link=lib libnvoptix\.so\.1 libnvoptix\.so\.580\.159\.03$' "$stage/index")" -eq 4
	check "CUDA libraries: nine 64-bit libraries" test "$(grep -c '^file=lib ' "$stage/index")" -eq 9
	# A failure it catches: the 32-bit files dropped (NVIDIA's installer installs them), or put over the 64-bit ones in the stage.
	check "CUDA libraries: the 32-bit files, in a folder of their own" test \
		"$(grep -c '^file=lib32 32/libcuda\.so\.580\.159\.03 0755 [0-9a-f]* libcuda\.so\.580\.159\.03$\|^file=lib32 32/libnvcuvid\.so\.580\.159\.03 \|^link=lib32 libcuda\.so\.1 libcuda\.so\.580\.159\.03$' "$stage/index")" -eq 3
	check "CUDA libraries: the 32-bit copy is the 32-bit file" cmp -s "$FX/companion/32/libcuda.so.580.159.03" "$stage/32/libcuda.so.580.159.03"
	# A failure it catches: the MPS programs or nvidia-persistenced left out, or nvidia-persistenced's service sample taken.
	check "CUDA libraries: NVIDIA's programs and their manual pages" test \
		"$(grep -c '^file=bin nvidia-cuda-mps-control 0755 \|^file=bin nvidia-persistenced 0755 \|^file=man/man1 nvidia-persistenced\.1\.gz 0444 ' "$stage/index")" -eq 3
	check "CUDA libraries: nvidia-persistenced's service sample is not taken" not_contains "$(idx)" 'nvidia-persistenced-init'
	# A failure it catches: a file of the vGPU host package (NVML, nvidia-smi, nvidia-debugdump, nvidia-modprobe, nvidia-bug-report.sh)
	# or the distribution's OpenCL loader replaced by the Linux driver package's copy.
	for f in libnvidia-ml nvidia-smi nvidia-debugdump nvidia-modprobe nvidia-bug-report.sh libOpenCL; do
		check "CUDA libraries: $f is not taken" not_contains "$(idx)" " $f"
	done
	# A failure it catches: the OptiX data file or the OpenCL vendor file left out, or given the wrong place or mode.
	check "CUDA libraries: OptiX's data file, read-only, for /usr/share/nvidia" test \
		"$(sed -n 's/^file=share_nvidia nvoptix\.bin 0444 \([0-9a-f]*\) nvoptix\.bin$/\1/p' "$stage/index")/$(stat -c %a "$stage/nvoptix.bin")" = \
		"$(sha256sum "$FX/companion/nvoptix.bin" | cut -d' ' -f1)/444"
	check "CUDA libraries: the OpenCL vendor file, read-only" contains "$(idx)" 'file=opencl_icd nvidia.icd 0444 '
	check "CUDA libraries: the copy is the file" cmp -s "$FX/companion/libcuda.so.580.159.03" "$stage/libcuda.so.580.159.03"
	check "CUDA libraries: no link is copied" test ! -e "$stage/libcuda.so.1"
	# The build is installed: the kept second package is opened for the libraries alone.
	rm -rf "$stage"
	fx_exec --retained --host-cuda --cuda-stage "$stage"
	check "CUDA libraries, build installed: nothing is built" contains "$out" 'already prepared for'
	check "CUDA libraries, build installed: taken from the kept package" contains "$(idx)" \
		"file=lib libcuda.so.580.159.03 0755 $(sha256sum "$FX/companion/libcuda.so.580.159.03" | cut -d' ' -f1) "
	check "CUDA libraries, build installed: no build" not_contains "$out" "'make'"
	# A second package of another version, given again: its libraries replace the staged ones.
	rm -rf "$FX/companion/32" "$FX"/companion/lib*.so.*
	fx_cuda_libs 2 580.159.05
	fx_exec --host-cuda --companion-source "$FX/companion" --cuda-stage "$stage"
	check "CUDA libraries, another version: staged" test "$(sed -n 's/^version=//p' "$stage/index")" = 580.159.05
	check "CUDA libraries, another version: the earlier ones are gone" test ! -e "$stage/libcuda.so.580.159.03"
	# A second package without libcuda: one warning, and the run succeeds.
	rm -rf "$stage"
	rm -f "$FX"/companion/lib*.so.*
	fx_exec --host-cuda --companion-source "$FX/companion" --cuda-stage "$stage"
	check "CUDA libraries, a package without them: the run succeeds" test "$rc" -eq 0
	check "CUDA libraries, a package without them: one warning" contains "$out" \
		"warning: NVIDIA's CUDA libraries were not taken from the Linux driver package: the Linux driver package has no libcuda"
	check "CUDA libraries, a package without them: nothing is staged" test ! -e "$stage" -a ! -e "$stage.gs-new"
	# A failure it catches: a package without a .manifest staged by guessed names, which may not be what NVIDIA's installer installs.
	fx_cuda_libs 1 580.159.05
	rm -f "$FX/companion/.manifest"
	fx_exec --host-cuda --companion-source "$FX/companion" --cuda-stage "$stage"
	check "CUDA libraries, a package without a .manifest: the run succeeds" test "$rc" -eq 0
	check "CUDA libraries, a package without a .manifest: one warning" contains "$out" \
		"warning: NVIDIA's CUDA libraries were not taken from the Linux driver package: it has no .manifest"
	check "CUDA libraries, a package without a .manifest: nothing is staged" test ! -e "$stage"
	# Host CUDA off: nothing is staged whatever the option says.
	fx_cuda_libs 1 580.159.03
	fx_exec --cuda-stage "$stage"
	check "CUDA libraries, host CUDA off: nothing is staged" test ! -e "$stage"

	# The second package as a file: the kept copy is checked and extracted for the libraries alone.
	fx_init "$FXROOT/cuda-libs-file" elf
	fx_elf_files || return 0
	stage=$FX/root/var/lib/geforce-sriov/host-cuda
	fx_cuda_libs 1 580.159.03
	cat >"$FX/second.run" <<'RUN'
#!/bin/sh
# Fixture package: --extract-only copies the prepared second package.
set -eu
printf '%s\n' "$0" >>"$FXDIR/ran-from"
[ "$1" = --extract-only ] || exit 2
mkdir second-package
cp -a "$FXDIR/companion/." second-package/
RUN
	chmod 0755 "$FX/second.run"
	fx_exec --host-cuda --companion-file "$FX/second.run"
	check "CUDA libraries, a package file: the build installs" test "$rc" -eq 0
	rm -f "$FX/second.run" "$FX/ran-from"
	fx_exec --retained --host-cuda --cuda-stage "$stage"
	check "CUDA libraries, a kept package file: nothing is built" contains "$out" 'already prepared for'
	check "CUDA libraries, a kept package file: staged" test "$(grep -c '^file=lib ' "$stage/index")" -eq 9
	check "CUDA libraries, a kept package file: only a copy of the package was run" test -s "$FX/ran-from" -a \
		-z "$(grep -v "^$FX/tmp/geforce-sriov-driver\.[A-Za-z0-9]*/second\.run\$" "$FX/ran-from")"
	check "CUDA libraries, a kept package file: no scratch directory is left" test \
		-z "$(find "$FX/tmp" -maxdepth 1 -name 'geforce-sriov-driver.*' -print)"
	# A kept package that was changed since is not run.
	rm -rf "$stage" "$FX/ran-from"
	printf '\n: >"%s/ran"\n' "$FX" >>"$(kept_dir)/companion/second.run"
	fx_exec --retained --host-cuda --cuda-stage "$stage"
	check "CUDA libraries, a kept package that was changed: the run succeeds" test "$rc" -eq 0
	check "CUDA libraries, a kept package that was changed: not run" test ! -e "$FX/ran" -a ! -e "$FX/ran-from"
	check "CUDA libraries, a kept package that was changed: one warning" contains "$out" \
		"warning: NVIDIA's CUDA libraries were not taken from the Linux driver package: none was given, and none that an earlier install kept can be used"
	check "CUDA libraries, a kept package that was changed: nothing is staged" test ! -e "$stage"
}

# NVIDIA's graphics libraries for the host desktop: with --display and --desktop-stage the driver step copies the files
# of the desktop modules from the second package into a directory of their own, with an index.
fx_desktop_libs() {
	v=$2
	# NVIDIA's libnvidia-present (the Smooth Motion layer) links against libcuda.so.1, as in NVIDIA's package.
	printf 'int fixture_cuda(void) { return 1; }\n' >"$FX/objects/cuda.c"
	"${CC:-gcc}" -shared -fPIC -Wl,-soname,libcuda.so.1 -o "$FX/objects/libcuda.so.1" "$FX/objects/cuda.c"
	{
		for lib in libEGL_nvidia:libEGL_nvidia.so.0:EGL_CLIENT:opengl libGLX_nvidia:libGLX_nvidia.so.0:GLX_CLIENT:opengl \
			libGLESv2_nvidia:libGLESv2_nvidia.so.2:EGL_CLIENT:opengl libGLESv1_CM_nvidia:libGLESv1_CM_nvidia.so.1:EGL_CLIENT:opengl \
			libnvidia-glcore:-:OPENGL:opengl libnvidia-glsi:-:OPENGL:opengl libnvidia-glvkspirv:-:OPENGL:opengl \
			libnvidia-eglcore:-:OPENGL:opengl libnvidia-present:-:OPENGL:nvpresent libnvidia-gpucomp:-:UTILITY:nvgpucomp \
			libnvidia-allocator:libnvidia-allocator.so.1:UTILITY:nvalloc; do
			IFS=: read -r name so type mod <<-LIB
			$lib
			LIB
			needs=
			[ "$name" != libnvidia-present ] || needs="-Wl,--no-as-needed $FX/objects/libcuda.so.1"
			# shellcheck disable=SC2086 # the linker arguments are split on purpose; the fixture path has no blank
			fx_lib "$name.so.$v" "$([ "$so" = - ] && printf '%s' "$name.so.$v" || printf '%s' "$so")" $needs
			printf '%s.so.%s 0755 %s_LIB NATIVE MODULE:%s\n' "$name" "$v" "$type" "$mod"
			[ "$so" = - ] || printf '%s 0000 %s_SYMLINK NATIVE %s.so.%s MODULE:%s\n' "$so" "$(printf '%s' "$type" | sed 's/^UTILITY$/UTILITY_LIB/')" "$name" "$v" "$mod"
		done
		fx_lib "libnvidia-tls.so.$v" "libnvidia-tls.so.$v"
		printf 'libnvidia-tls.so.%s 0755 TLS_LIB NATIVE / MODULE:opengl\n' "$v"
		# The four libraries that have a version of their own in their names.
		for lib in libnvidia-egl-gbm:1.1.3 libnvidia-egl-wayland:1.1.20 libnvidia-egl-xcb:1.0.5 libnvidia-egl-xlib:1.0.5; do
			fx_lib "${lib%%:*}.so.${lib#*:}" "${lib%%:*}.so.1"
			printf '%s.so.%s 0755 OPENGL_LIB NATIVE MODULE:egl\n' "${lib%%:*}" "${lib#*:}"
			printf '%s.so.1 0000 OPENGL_SYMLINK NATIVE %s.so.%s MODULE:egl\n' "${lib%%:*}" "${lib%%:*}" "${lib#*:}"
		done
		# NVAPI's library has no driver version in its name, as in NVIDIA's package.
		fx_lib libnvidia-api.so.1 libnvidia-api.so.1
		printf 'libnvidia-api.so.1 0755 UTILITY_LIB NATIVE MODULE:nvapi\n'
		fx_lib "libvdpau_nvidia.so.$v" libvdpau_nvidia.so.1
		printf 'libvdpau_nvidia.so.%s 0755 VDPAU_LIB NATIVE vdpau/ MODULE:vdpau\n' "$v"
		printf 'libvdpau_nvidia.so.1 0000 VDPAU_SYMLINK NATIVE vdpau/ libvdpau_nvidia.so.%s MODULE:vdpau\n' "$v"
		printf 'libvdpau_nvidia.so 0000 VDPAU_SYMLINK NATIVE / vdpau/libvdpau_nvidia.so.%s MODULE:vdpau\n' "$v"
		printf 'nvidia-drm_gbm.so 0000 GBM_BACKEND_LIB_SYMLINK NATIVE libnvidia-allocator.so.1 MODULE:nvalloc\n'
		# A 32-bit library, and libglvnd's own copy, which the distribution has.
		fx_lib "32/libGLX_nvidia.so.$v" libGLX_nvidia.so.0
		printf './32/libGLX_nvidia.so.%s 0755 GLX_CLIENT_LIB COMPAT32 MODULE:opengl\n' "$v"
		printf 'libGLX_nvidia.so.0 0000 GLX_CLIENT_SYMLINK COMPAT32 libGLX_nvidia.so.%s MODULE:opengl\n' "$v"
		fx_lib libGLX.so.0 libGLX.so.0
		printf 'libGLX.so.0 0755 GLVND_LIB NATIVE MODULE:opengl\n'
		fx_lib nvidia_drv.so nvidia_drv.so
		printf 'nvidia_drv.so 0755 XMODULE_SHARED_LIB drivers/ MODULE:xdriver\n'
		fx_lib "libglxserver_nvidia.so.$v" "libglxserver_nvidia.so.$v"
		printf 'libglxserver_nvidia.so.%s 0755 GLX_MODULE_SHARED_LIB extensions MODULE:opengl\n' "$v"
		printf 'libglxserver_nvidia.so 0000 GLX_MODULE_SYMLINK extensions/ libglxserver_nvidia.so.%s MODULE:opengl\n' "$v"
		for json in 10_nvidia.json:GLVND_EGL_ICD_JSON 15_nvidia_gbm.json:EGL_EXTERNAL_PLATFORM_JSON 10_nvidia_wayland.json:EGL_EXTERNAL_PLATFORM_JSON \
			20_nvidia_xcb.json:EGL_EXTERNAL_PLATFORM_JSON 20_nvidia_xlib.json:EGL_EXTERNAL_PLATFORM_JSON; do
			printf '{ "file_format_version" : "1.0.0", "name" : "%s" }\n' "${json%%:*}" >"$FX/companion/${json%%:*}"
			printf '%s 0644 %s MODULE:%s\n' "${json%%:*}" "${json#*:}" "$([ "${json#*:}" = GLVND_EGL_ICD_JSON ] && echo opengl || echo egl)"
		done
		for json in nvidia_icd.json:icd.d nvidia_layers.json:implicit_layer.d; do
			printf '{ "file_format_version" : "1.0.0", "name" : "%s" }\n' "${json%%:*}" >"$FX/companion/${json%%:*}"
			printf '%s 0644 VULKAN_ICD_JSON %s/ MODULE:opengl\n' "${json%%:*}" "${json#*:}"
		done
		printf 'Section "OutputClass"\n    Identifier     "nvidia"\n    MatchDriver    "nvidia-drm"\n    Driver         "nvidia"\nEndSection\n' \
			>"$FX/companion/nvidia-drm-outputclass.conf"
		printf 'nvidia-drm-outputclass.conf 0444 XORG_OUTPUTCLASS_CONFIG MODULE:xdriver\n'
		printf 'profiles\n' >"$FX/companion/nvidia-application-profiles-$v-rc"
		printf 'keys\n' >"$FX/companion/nvidia-application-profiles-$v-key-documentation"
		printf 'nvidia-application-profiles-%s-rc 0444 APPLICATION_PROFILE / MODULE:opengl\n' "$v"
		printf 'nvidia-application-profiles-%s-key-documentation 0444 APPLICATION_PROFILE / MODULE:opengl\n' "$v"
		for p in nvidia-settings nvidia-xconfig; do
			printf '#!/bin/sh\necho %s\n' "$p" >"$FX/companion/$p"
			printf '%s 0755 UTILITY_BINARY MODULE:xutils\n' "$p"
		done
		printf 'manual\n' >"$FX/companion/nvidia-settings.1.gz"
		printf 'nvidia-settings.1.gz 0444 MANPAGE man1/ MODULE:xutils\n'
		printf '[Desktop Entry]\nExec=__UTILS_PATH__/nvidia-settings\nIcon=nvidia-settings\n' >"$FX/companion/nvidia-settings.desktop"
		printf 'nvidia-settings.desktop 0444 DOT_DESKTOP NVIDIA_GLX-1.0/ MODULE:xutils\n'
		printf 'png\n' >"$FX/companion/nvidia-settings.png"
		printf 'nvidia-settings.png 0444 ICON 128x128/apps/ MODULE:xutils\n'
		printf 'dll\n' >"$FX/companion/_nvngx.dll"
		printf '_nvngx.dll 0644 WINE_LIB NATIVE MODULE:ngx\n'
	} >"$FX/objects/manifest-lines"
	fx_manifest "$v" <"$FX/objects/manifest-lines"
	ln -sf "libEGL_nvidia.so.$v" "$FX/companion/libEGL_nvidia.so.0"
}
case_desktop_libs() {
	fx_init "$FXROOT/desktop-libs" elf
	if ! fx_elf_files; then
		say 'SKIP: no C compiler or linker for the ELF fixtures'
		return 0
	fi
	stage=$FX/root/var/lib/geforce-sriov/host-desktop
	fx_desktop_libs 1 580.159.03
	# Without --desktop-stage nothing is looked for.
	fx_exec --display --companion-source "$FX/companion" --nvkms-source "$FX/nvkms"
	check "graphics libraries, not asked for: installs" test "$rc" -eq 0
	check "graphics libraries, not asked for: none is staged" test ! -e "$stage"
	# Without --display they are not taken either: there is no console for them to draw on.
	fx_init "$FXROOT/desktop-libs-plain" elf
	fx_elf_files || return 0
	fx_desktop_libs 1 580.159.03
	fx_exec --host-cuda --companion-source "$FX/companion" --desktop-stage "$stage"
	check "graphics libraries, no display build: the run succeeds" test "$rc" -eq 0
	check "graphics libraries, no display build: nothing is staged" test ! -e "$stage"
	# After a display build.
	fx_init "$FXROOT/desktop-libs-built" elf
	fx_elf_files || return 0
	fx_desktop_libs 1 580.159.03
	fx_exec --display --companion-source "$FX/companion" --nvkms-source "$FX/nvkms" --desktop-stage "$stage"
	check "graphics libraries: installs" test "$rc" -eq 0
	check "graphics libraries: said" contains "$out" "NVIDIA's graphics libraries and programs 580.159.03 are ready to be installed: libEGL_nvidia.so.580.159.03"
	# libnvidia-present needs libcuda.so.1, which only host CUDA brings: without it one plain information line names the
	# opt-in Smooth Motion layer, and no warning. Detects the old warning that a program may fail to start.
	check "graphics libraries, no host CUDA: the Smooth Motion line" contains "$out" \
		"links against libcuda.so.1, which host CUDA brings (host_cuda=on). Without it only NVIDIA's opt-in Smooth Motion layer (NVPRESENT_ENABLE_SMOOTH_MOTION=1) cannot load; the host desktop does not use it"
	check "graphics libraries, no host CUDA: no warning about libnvidia-present" test \
		"$(printf '%s\n' "$out" | grep -c 'warning: .*libnvidia-present.* links against')" -eq 0
	check "graphics libraries: the index names the version" test "$(sed -n 's/^version=//p' "$stage/index")" = 580.159.03
	check "graphics libraries: libEGL_nvidia with its mode and digest, and its link" test \
		"$(grep -c "^file=lib libEGL_nvidia\.so\.580\.159\.03 0755 $(sha256sum "$FX/companion/libEGL_nvidia.so.580.159.03" | cut -d' ' -f1) libEGL_nvidia\.so\.580\.159\.03\$\|^link=lib libEGL_nvidia\.so\.0 libEGL_nvidia\.so\.580\.159\.03\$" "$stage/index")" -eq 2
	check "graphics libraries: seventeen 64-bit libraries" test "$(grep -c '^file=lib ' "$stage/index")" -eq 17
	# A failure it catches: NVIDIA's VDPAU driver put beside the others instead of in its vdpau/ folder, or its links missing.
	check "graphics libraries: VDPAU in its folder, with NVIDIA's links" test \
		"$(grep -c '^file=lib/vdpau libvdpau_nvidia\.so\.580\.159\.03 \|^link=lib/vdpau libvdpau_nvidia\.so\.1 libvdpau_nvidia\.so\.580\.159\.03$\|^link=lib libvdpau_nvidia\.so vdpau/libvdpau_nvidia\.so\.580\.159\.03$' "$stage/index")" -eq 3
	# A failure it catches: the GBM backend link aimed at the stage or at an absolute path, so libgbm finds no backend.
	check "graphics libraries: the GBM backend link, in gbm/ beside the allocator" contains "$(idx)" 'link=lib/gbm nvidia-drm_gbm.so ../libnvidia-allocator.so.1'
	# A failure it catches: a package without an optional part loses the whole desktop set, or the missing part is not named.
	check "graphics libraries: the ones the package lacks are named, and the set is taken without them" contains "$out" \
		'warning: the Linux driver package does not have libnvidia-fbc libnvidia-ngx libnvidia-cfg libnvidia-vksc-core libnvidia-gtk3 libnvidia-wayland-client; the host desktop is installed without them'
	check "graphics libraries: the four with a version of their own, under their own names" contains "$(idx)" \
		'file=lib libnvidia-egl-wayland.so.1.1.20 '
	check "graphics libraries: the X driver and its GLX module, with its link" test \
		"$(grep -c '^file=xorg/drivers nvidia_drv\.so \|^file=xorg/extensions libglxserver_nvidia\.so\.580\.159\.03 \|^link=xorg/extensions libglxserver_nvidia\.so libglxserver_nvidia\.so\.580\.159\.03$' "$stage/index")" -eq 3
	check "graphics libraries: the EGL files, for glvnd's and EGL's own directories" test \
		"$(grep -c '^file=egl_vendor 10_nvidia\.json \|^file=egl_platform ' "$stage/index")" -eq 5
	check "graphics libraries: the Vulkan files" test "$(grep -c '^file=vulkan_icd nvidia_icd\.json \|^file=vulkan_layer nvidia_layers\.json ' "$stage/index")" -eq 2
	check "graphics libraries: the output-class file" contains "$(idx)" 'file=xconf nvidia-drm-outputclass.conf 0444 '
	check "graphics libraries: the profiles carry the version" contains "$(idx)" 'file=share_nvidia nvidia-application-profiles-580.159.03-rc 0444 '
	# A failure it catches: nvidia-settings and nvidia-xconfig left out (NVIDIA's installer installs them), or the menu entry naming no program.
	check "graphics libraries: nvidia-settings and nvidia-xconfig, their manual page, menu entry and icon" test \
		"$(grep -c '^file=bin nvidia-settings 0755 \|^file=bin nvidia-xconfig 0755 \|^file=man/man1 nvidia-settings\.1\.gz \|^file=applications nvidia-settings\.desktop 0444 \|^file=icons/128x128/apps nvidia-settings\.png ' "$stage/index")" -eq 5
	check "graphics libraries: the menu entry names /usr/bin/nvidia-settings" contains "$(cat "$stage/nvidia-settings.desktop")" 'Exec=/usr/bin/nvidia-settings'
	check "graphics libraries: the 32-bit library" contains "$(idx)" 'file=lib32 32/libGLX_nvidia.so.580.159.03 0755 '
	check "graphics libraries: the copy is the file" cmp -s "$FX/companion/libGLX_nvidia.so.580.159.03" "$stage/libGLX_nvidia.so.580.159.03"
	check "graphics libraries: no link is copied" test ! -e "$stage/libEGL_nvidia.so.0"
	check "graphics libraries: no copy of libglvnd and no Wine DLL is taken" test ! -e "$stage/libGLX.so.0" -a ! -e "$stage/_nvngx.dll"
	check "graphics libraries: a library is executable, a small file is not" test \
		"$(stat -c %a "$stage/libGLX_nvidia.so.580.159.03")/$(stat -c %a "$stage/10_nvidia.json")" = 755/644
	# The build is installed: the kept second package is opened for the libraries alone.
	rm -rf "$stage"
	fx_exec --retained --display --desktop-stage "$stage"
	check "graphics libraries, build installed: nothing is built" contains "$out" 'already prepared for'
	check "graphics libraries, build installed: taken from the kept package" test "$(grep -c '^file=lib ' "$stage/index")" -eq 17
	# A package without one of the required files: nothing is staged, one warning.
	rm -rf "$stage"
	rm -f "$FX/companion/libnvidia-egl-wayland.so.1.1.20"
	fx_exec --display --companion-source "$FX/companion" --nvkms-source "$FX/nvkms" --desktop-stage "$stage"
	check "graphics libraries, one missing: the run succeeds" test "$rc" -eq 0
	check "graphics libraries, one missing: one warning" contains "$out" \
		"warning: NVIDIA's graphics libraries were not taken from the Linux driver package: the Linux driver package has no libnvidia-egl-wayland"
	check "graphics libraries, one missing: nothing is staged" test ! -e "$stage" -a ! -e "$stage.gs-new"
	# Libraries of another version than the NVKMS core was stamped with: refused, X could not start. A stage that an earlier run left goes too.
	rm -rf "$stage"
	mkdir -p "$stage"
	printf 'version=580.159.03\n' >"$stage/index"
	rm -rf "$FX"/companion/lib*.so.* "$FX"/companion/nvidia_drv.so "$FX/companion/32"
	fx_desktop_libs 1 580.159.05
	fx_exec --display --companion-source "$FX/companion" --nvkms-source "$FX/nvkms" --desktop-stage "$stage"
	check "graphics libraries, another version: the run succeeds" test "$rc" -eq 0
	check "graphics libraries, another version: one warning" contains "$out" \
		"its graphics libraries are version 580.159.05 and NVIDIA's NVKMS core is stamped 580.159.03"
	check "graphics libraries, another version: nothing is staged" test ! -e "$stage"
	check "graphics libraries, another version: a stage left by an earlier run is removed, so the CLI cannot install it" test ! -e "$stage/index"
	# Host CUDA staged in the same run: the desktop set may link the CUDA set's libraries, so libnvidia-present's libcuda.so.1
	# is found and nothing is said about it. Detects a desktop set checked against its own sonames alone.
	fx_init "$FXROOT/desktop-libs-cuda" elf
	fx_elf_files || return 0
	cuda_stage=$FX/root/var/lib/geforce-sriov/host-cuda
	fx_cuda_libs 1 580.159.03
	sed -n '9,$p' "$FX/companion/.manifest" >"$FX/objects/cuda-manifest-lines"
	fx_desktop_libs 1 580.159.03
	cat "$FX/objects/cuda-manifest-lines" "$FX/objects/manifest-lines" | fx_manifest 580.159.03
	fx_exec --display --host-cuda --companion-source "$FX/companion" --nvkms-source "$FX/nvkms" \
		--cuda-stage "$cuda_stage" --desktop-stage "$stage"
	check "graphics libraries with host CUDA: installs" test "$rc" -eq 0
	check "graphics libraries with host CUDA: both sets are staged" test -f "$cuda_stage/index" -a -f "$stage/index"
	check "graphics libraries with host CUDA: libcuda.so.1 is found in the CUDA set" not_contains "$out" 'links against libcuda.so.1'
}

# A display build is installed, and the next request has no display: host CUDA alone, or plain.
# With client-accept applied the display build's own .text moves (the patch changes nv.c), so the new
# build is compared with NVIDIA's module, which is the recorded backup, and not with the installed module.
fx_display_installed() {
	fx_init "$FXROOT/$1" elf
	fx_elf_files || return 1
	stock_core=$(sha256sum "$FX/root/lib/modules/$kdir/updates/dkms/nvidia.ko" | cut -d' ' -f1)
	fx_exec
	[ "$rc" -eq 0 ] || return 1
	# The installed core becomes one whose .text carries four more changed bytes, and the record
	# names it as a display build, as a display install leaves both.
	installed=$FX/root/lib/modules/$kdir/updates/dkms/nvidia.ko
	cp "$FX/objects/patched.text" "$FX/objects/display.text"
	pad=$(cat "$FX/padoff")
	for at in $pad $((pad + 1)) $((pad + 0x40)) $((pad + 0x41)); do
		printf '\220' | dd of="$FX/objects/display.text" bs=1 seek="$((at))" conv=notrunc status=none
	done
	objcopy --update-section .text="$FX/objects/display.text" "$installed" "$installed.new"
	mv "$installed.new" "$installed"
	display_core=$(sha256sum "$installed" | cut -d' ' -f1)
	record_set module_sha256 "$display_core"
	record_set module_nvidia_sha256 "$display_core"
	record_set display 1
}
case_after_display() {
	if ! fx_display_installed after-display-cuda; then
		say 'SKIP: no C compiler or linker for the ELF fixtures'
		return 0
	fi
	fx_exec --no-display --host-cuda --companion-source "$FX/companion"
	check "host CUDA after display: installs" test "$rc" -eq 0
	check "host CUDA after display: compared with NVIDIA's module" contains "$out" \
		"'.text' '$FX/root/var/lib/geforce-sriov/stock/$kernel/nvidia.ko'"
	check "host CUDA after display: the record flags" test "$(record_field display)/$(record_field host_cuda)" = 0/1
	check "host CUDA after display: the core is the new build" test \
		"$(sha256sum "$FX/root/lib/modules/$kdir/updates/dkms/nvidia.ko" | cut -d' ' -f1)" = "$(record_field module_sha256)"
	check "host CUDA after display: uvm is installed" exists "$FX/root/lib/modules/$kdir/updates/dkms/nvidia-uvm.ko"
	check "host CUDA after display: the backup is still NVIDIA's module" test \
		"$(sha256sum "$FX/root/var/lib/geforce-sriov/stock/$kernel/nvidia.ko" | cut -d' ' -f1)/$(record_field stock_sha256)" = \
		"$stock_core/$stock_core"
	fx_exec --restore
	check "host CUDA after display: restore returns NVIDIA's module" test \
		"$(sha256sum "$FX/root/lib/modules/$kdir/updates/dkms/nvidia.ko" | cut -d' ' -f1)" = "$stock_core"

	fx_display_installed after-display-plain || return 0
	fx_exec --no-display --no-host-cuda
	check "plain after display: installs" test "$rc" -eq 0
	check "plain after display: the record flags" test "$(record_field display)/$(record_field host_cuda)" = 0/0
	check "plain after display: the backup is still NVIDIA's module" test \
		"$(sha256sum "$FX/root/var/lib/geforce-sriov/stock/$kernel/nvidia.ko" | cut -d' ' -f1)" = "$stock_core"

	# The check is not weakened: a build that differs from NVIDIA's module anywhere else is refused.
	fx_display_installed after-display-extra || return 0
	cp "$FX/objects/patched.text" "$FX/objects/extra.text"
	printf '\220' | dd of="$FX/objects/extra.text" bs=1 seek="$(cat "$FX/padoff")" conv=notrunc status=none
	objcopy --update-section .text="$FX/objects/extra.text" "$FX/modules/nvidia.ko" "$FX/modules/nvidia.ko.new"
	mv "$FX/modules/nvidia.ko.new" "$FX/modules/nvidia.ko"
	fx_exec --no-display --host-cuda --companion-source "$FX/companion"
	check "host CUDA after display, another difference: refused" test "$rc" -eq 3
	check "host CUDA after display, another difference: names it" contains "$out" \
		"module .text differences are not the patch sites of this build; first unexpected offset: $(printf '0x%x' "$(cat "$FX/padoff")")"
	check "host CUDA after display, another difference: the installed core stays" test \
		"$(sha256sum "$FX/root/lib/modules/$kdir/updates/dkms/nvidia.ko" | cut -d' ' -f1)" = "$display_core"

	# A build whose .text is NVIDIA's own, byte for byte, carries none of the revisions. Equal to
	# the backup is not "already installed": it is refused, and nothing is recorded as this build.
	fx_display_installed after-display-stock || return 0
	record_before=$(cat "$FX/root/var/lib/geforce-sriov/driver-build")
	objcopy --update-section .text="$FX/objects/stock.text" "$FX/modules/nvidia.ko" "$FX/modules/nvidia.ko.new"
	mv "$FX/modules/nvidia.ko.new" "$FX/modules/nvidia.ko"
	fx_exec --no-display --host-cuda --companion-source "$FX/companion"
	check "host CUDA after display, a build without the revisions: refused" test "$rc" -eq 3
	check "host CUDA after display, a build without the revisions: says so" contains "$out" \
		'module .text differences are not the patch sites of this build; first unexpected offset: none (expected offset missing)'
	check "host CUDA after display, a build without the revisions: the installed core stays" test \
		"$(sha256sum "$FX/root/lib/modules/$kdir/updates/dkms/nvidia.ko" | cut -d' ' -f1)" = "$display_core"
	check "host CUDA after display, a build without the revisions: the record stays" test \
		"$(cat "$FX/root/var/lib/geforce-sriov/driver-build")" = "$record_before"
}

case_cuda_crc_and_provider() {
	fx_init "$FXROOT/cuda-crc" elf
	if ! fx_elf_files; then
		say 'SKIP: no C compiler or linker for the ELF fixtures'
		return 0
	fi
	# module_layout with a CRC the kernel's Module.symvers does not record.
	python3 - "$FX/objects/nvidia-uvm.versions" <<'PY'
import struct
name = b'module_layout'
data = struct.pack('<Q', 0x11111111) + name + b'\x00' * (56 - len(name))
open(__import__('sys').argv[1], 'wb').write(data)
PY
	objcopy --update-section ".modinfo=$FX/objects/nvidia-uvm.modinfo" \
		--update-section "__versions=$FX/objects/nvidia-uvm.versions" "$FX/modules/nvidia-uvm.ko" "$FX/modules/nvidia-uvm.ko.new"
	mv "$FX/modules/nvidia-uvm.ko.new" "$FX/modules/nvidia-uvm.ko"
	fx_exec --host-cuda --companion-source "$FX/companion"
	check "ABI gate, wrong CRC: refused" test "$rc" -eq 3
	check "ABI gate, wrong CRC: reports the mismatch" contains "$out" 'failure=crc_mismatch'
	# A symbol no provider exports.
	python3 - "$FX/objects/nvidia-uvm.versions" <<'PY'
import struct, sys
name = b'nv_absent'
data = struct.pack('<Q', 0x12345678) + name + b'\x00' * (56 - len(name))
open(sys.argv[1], 'wb').write(data)
PY
	objcopy --update-section "__versions=$FX/objects/nvidia-uvm.versions" "$FX/modules/nvidia-uvm.ko" "$FX/modules/nvidia-uvm.ko.new"
	mv "$FX/modules/nvidia-uvm.ko.new" "$FX/modules/nvidia-uvm.ko"
	fx_exec --host-cuda --companion-source "$FX/companion"
	check "ABI gate, missing provider: refused" test "$rc" -eq 3
	check "ABI gate, missing provider: names the symbol" contains "$out" 'nv_absent'
	check "ABI gate refusals: nothing installed" test ! -e \
		"$FX/root/var/lib/geforce-sriov/driver-build"
}

# The gate runs for the plain build too, and the expected vermagic is the target kernel's own.
case_plain_gate() {
	fx_init "$FXROOT/plain-gate" elf
	if ! fx_elf_files; then
		say 'SKIP: no C compiler or linker for the ELF fixtures'
		return 0
	fi
	fx_exec
	check "plain gate: a matching build installs" test "$rc" -eq 0
	check "plain gate: the check ran" contains "$out" 'abi-check'
	check "plain gate: no kernel module, so the installed nvidia module is named" contains "$out" \
		'(vermagic) comes from the installed nvidia module'
	# A module of the kernel itself says the kernel is another build: the built core must not go in.
	fx_init "$FXROOT/plain-gate-kernel" elf
	fx_elf_files || return 0
	mkdir -p "$FX/root/lib/modules/$kdir/kernel/drivers"
	python3 - "$FX/objects/intree.modinfo" <<'PYMOD'
import sys
fields = ['vermagic=other-kernel SMP mod_unload', 'license=GPL']
open(sys.argv[1], 'wb').write(b'\0'.join(f.encode() for f in fields) + b'\0')
PYMOD
	objcopy --add-section ".modinfo=$FX/objects/intree.modinfo" "$FX/objects/stock.ko" \
		"$FX/root/lib/modules/$kdir/kernel/drivers/fixture.ko"
	before=$(sha256sum "$FX/root/lib/modules/$kdir/updates/dkms/nvidia.ko" | cut -d' ' -f1)
	fx_exec
	check "plain gate, kernel vermagic differs: refused" test "$rc" -eq 3
	check "plain gate, kernel vermagic differs: names vermagic" contains "$out" 'failure=vermagic'
	check "plain gate, kernel vermagic differs: expected value is the kernel's" contains "$out" 'expected=other-kernel'
	check "plain gate, kernel vermagic differs: the installed module is untouched" test \
		"$(sha256sum "$FX/root/lib/modules/$kdir/updates/dkms/nvidia.ko" | cut -d' ' -f1)" = "$before"
	check "plain gate, kernel vermagic differs: no record" test ! -e "$FX/root/var/lib/geforce-sriov/driver-build"
}

# Another host version of the R580 family on the plain path, on real ELF objects whose layout is shifted. The built
# module is compared at the offsets the patcher reported for that build, as exactly as the eight sites of any
# other. The ELF fixture host as a host of 580.65.06.
fx_other_version() {
	printf '%s\n' '-DNV_VERSION_STRING=\"580.65.06\"' >"$FX/src/Kbuild"
	mv "$FX/root/usr/lib/x86_64-linux-gnu/libnvidia-vgpu.so.580.159.01" \
		"$FX/root/usr/lib/x86_64-linux-gnu/libnvidia-vgpu.so.580.65.06"
}
case_plain_other_version() {
	fx_init "$FXROOT/other-version" elf
	if ! fx_elf_files; then
		say 'SKIP: no C compiler or linker for the ELF fixtures'
		return 0
	fi
	fx_other_version
	printf 'ada-placement\n' >"$FX/refuse-stage"
	fx_exec --ada-selected --ada-host-use
	check "other version, Ada, window not found: refused" test "$rc" -eq 3
	check "other version, Ada, window not found: the reason" contains "$out" \
		"the VMs of an Ada card cannot be placed from free video memory: the code window of the placement change was not found in the driver; nothing was installed"
	check "other version, Ada, window not found: suggests no version" not_contains "$out" 'Install NVIDIA'
	check "other version, Ada, window not found: nothing installed" test ! -e "$FX/root/var/lib/geforce-sriov/driver-build"
	rm -f "$FX/refuse-stage"
	# The window is found: the build goes on, compared at the sites the tool reported.
	elf_module placed-slotted
	fx_exec --ada-selected --ada-host-use
	check "other version, Ada, window found: the build installs" test "$rc" -eq 0
	check "other version, Ada, window found: the record names ada_placement=1" test "$(record_field ada_placement)" = 1
	elf_module patched
	fx_exec
	check "other version, plain: the build installs" test "$rc" -eq 0
	check "other version, plain: no notice about the version" not_contains "$out" 'Best effort'
	check "other version, plain: compared at the patch sites" contains "$out" \
		'at the patch sites of this build: 0x'
	check "other version, plain: the record names it, with no confirmation" test \
		"$(record_field driver_version)/$(sed -n '/confirm\|evidence\|^patch_/p' "$FX/root/var/lib/geforce-sriov/driver-build")" = 580.65.06/
	check "other version, plain: the plugin copy carries its version" exists \
		"$FX/root/usr/lib/x86_64-linux-gnu/libnvidia-vgpu.so.580.65.06.geforce-sriov"
	check "other version, plain: the module was replaced" test \
		"$(sha256sum "$FX/root/lib/modules/$kdir/updates/dkms/nvidia.ko" | cut -d' ' -f1)" = \
		"$(sha256sum "$FX/modules/nvidia.ko" | cut -d' ' -f1)"
	# One more changed byte anywhere else: refused before any installed file changes.
	fx_init "$FXROOT/other-version-extra" elf
	fx_elf_files || return 0
	fx_other_version
	cp "$FX/objects/patched.text" "$FX/objects/extra.text"
	printf '\220' | dd of="$FX/objects/extra.text" bs=1 seek=3 conv=notrunc status=none
	objcopy --update-section .text="$FX/objects/extra.text" "$FX/modules/nvidia.ko" "$FX/modules/nvidia.ko.new"
	mv "$FX/modules/nvidia.ko.new" "$FX/modules/nvidia.ko"
	before=$(sha256sum "$FX/root/lib/modules/$kdir/updates/dkms/nvidia.ko" | cut -d' ' -f1)
	fx_exec
	check "other version, extra change: refused" test "$rc" -eq 3
	check "other version, extra change: names the offset" contains "$out" \
		'are not the patch sites of this build; first unexpected offset: 0x3'
	check "other version, extra change: the installed module is untouched" test \
		"$(sha256sum "$FX/root/lib/modules/$kdir/updates/dkms/nvidia.ko" | cut -d' ' -f1)" = "$before"
	check "other version, extra change: no record" test ! -e "$FX/root/var/lib/geforce-sriov/driver-build"
}

case_display() {
	fx_init "$FXROOT/display" elf
	if ! fx_elf_files; then
		say 'SKIP: no C compiler or linker for the ELF fixtures'
		return 0
	fi
	fx_exec --display --companion-source "$FX/companion" --nvkms-source "$FX/nvkms"
	check "display: installs" test "$rc" -eq 0
	for name in nvidia-modeset nvidia-drm; do
		check "display: $name installed" exists "$FX/root/lib/modules/$kdir/updates/dkms/$name.ko"
		check "display: $name recorded" test -n "$(record_field "module_$(printf '%s' "$name" | tr '-' '_')_sha256")"
	done
	check "display: record flag" test "$(record_field display)" = 1
	check "display: modeset wrapper stamp is the host version" test \
		"$(record_field module_nvidia_modeset_stamp)" = 580.159.01
	check "display: DRM stamp is the public version" test "$(record_field module_nvidia_drm_stamp)" = 580.159.03
	check "display with client-accept: the patch bytes are found at the sites" contains "$out" \
		'the built module carries the patch bytes at the patch sites of this build'
	check "display: no idx 39 record line" test -z "$(record_field idx39_function)"
	check "display: gpu-selection patch applied" contains \
		"$(cat "$FX/root/var/lib/geforce-sriov/build/$kernel/nvidia-drm/nvidia-drm-drv.c")" 'fixture: selected GPU IDs'
	check "display: client-accept patch applied with the second package's version" contains \
		"$(cat "$FX/root/var/lib/geforce-sriov/build/$kernel/nvidia/nv-version.c")" '#define GS_CLIENT_ACCEPT "580.159.03"'
	check "display: the record names the version nvidia.ko accepts" test "$(record_field client_accept)" = 580.159.03
	check "display: said" contains "$out" 'nvidia.ko accepts programs of version 580.159.03 besides its own'
	# A record that lacks it: the module is built again, once.
	record_unset client_accept
	fx_exec --display --companion-source "$FX/companion" --nvkms-source "$FX/nvkms"
	check "display, record without client_accept: built again" contains "$out" \
		'the installed nvidia.ko does not accept the programs of the Linux driver package (client_accept= is recorded, 580.159.03 is wanted); the modules are built again'
	check "display, record without client_accept: recorded again" test "$(record_field client_accept)" = 580.159.03
	fx_exec --display --companion-source "$FX/companion" --nvkms-source "$FX/nvkms"
	check "display, the rerun: nothing is built" contains "$out" 'already prepared for'
	# A source the client-accept patch does not fit: the display build is not refused (host_desktop=off needs it); it is made without the
	# patch, says so, records no client_accept and records that the patch did not match, so that the next run does not build it again.
	record_unset client_accept
	printf '/* another version check */\nint other_check;\n' >"$FX/src/nvidia/nv-version.c"
	fx_exec --display --companion-source "$FX/companion" --nvkms-source "$FX/nvkms"
	check "display, patch that does not match: the build is not refused" test "$rc" -eq 0
	check "display, patch that does not match: said once" contains "$out" \
		"warning: the client-accept patch does not match this driver's source, so nvidia.ko is built without it and does not accept programs of version 580.159.03; NVIDIA's graphics libraries are not installed"
	check "display, patch that does not match: no client_accept recorded" test -z "$(record_field client_accept)"
	check "display, patch that does not match: the record says why" test "$(record_field client_accept_unmatched)" = 580.159.03
	check "display, patch that does not match: the module was built" exists "$FX/root/lib/modules/$kdir/updates/dkms/nvidia-drm.ko"
	fx_exec --display --companion-source "$FX/companion" --nvkms-source "$FX/nvkms"
	check "display, patch that does not match: the rerun builds nothing" contains "$out" 'already prepared for'
	check "display: uvm not built" test ! -e \
		"$FX/root/lib/modules/$kdir/updates/dkms/nvidia-uvm.ko"
	# A foreign change to a companion module is preserved by --restore.
	drm=$FX/root/lib/modules/$kdir/updates/dkms/nvidia-drm.ko
	cp "$drm" "$FX/objects/drm.installed"
	printf 'foreign\n' >"$drm"
	fx_exec --restore
	check "display restore: foreign companion kept" contains "$out" "kept $drm"
	check "display restore: foreign companion untouched" test "$(cat "$drm")" = foreign
	check "display restore: owned modules removed" test ! -e \
		"$FX/root/lib/modules/$kdir/updates/dkms/nvidia-modeset.ko"
	check "display restore: core restored" test "$(cat "$FX/root/lib/modules/$kdir/updates/dkms/nvidia.ko")" != ''
	# With client-accept applied, a built module that lacks a patch byte at one of the sites is refused. Detects a check that
	# trusts the build once .text has moved.
	fx_init "$FXROOT/display-missing" elf
	fx_elf_files || return 0
	cp "$FX/objects/stock.core.ko" "$FX/modules/nvidia.ko"
	fx_exec --display --companion-source "$FX/companion" --nvkms-source "$FX/nvkms"
	check "display with client-accept, no patch byte: refused" test "$rc" -eq 3
	check "display with client-accept, no patch byte: names the site" contains "$out" \
		'the built module does not carry the patch byte at .text offset'
}

# The display-idx39 row (D185). With --display-idx39 (the host display on an Ada or Ampere card) it runs by name after the
# chain and is recorded as display_idx39=1; a record of another value is built again. Its five call bytes are its sites: the
# four after the opcode may hold any byte in NVIDIA's module (the call's displacement, which it may hold resolved) and one already
# equal to the new byte is no difference, but the build must hold the new byte at each. The client-accept patch does not fit
# this source, so the built module is compared with NVIDIA's at the patch sites (sites_match).
idx39_files() {
	printf '/* another version check */\nint other_check;\n' >"$FX/src/nvidia/nv-version.c"
	objcopy --update-section .text="$FX/objects/resolved.text" "$FX/objects/stock.core.ko" "$installed"
	elf_module "$1"
}
case_display_idx39() {
	fx_init "$FXROOT/display-idx39" elf
	if ! fx_elf_files; then
		say 'SKIP: no C compiler or linker for the ELF fixtures'
		return 0
	fi
	installed=$FX/root/lib/modules/$kdir/updates/dkms/nvidia.ko
	call=$(cat "$FX/idx39site")
	idx39_files idx39
	fx_exec --dry-run --display --display-idx39 --companion-source "$FX/companion" --nvkms-source "$FX/nvkms"
	check "display-idx39, dry run: the row is named" contains "$out" \
		"--row display-idx39 # the host display GPU is an Ada or Ampere card"
	: >"$FX/stages.log"
	fx_exec --display --display-idx39 --companion-source "$FX/companion" --nvkms-source "$FX/nvkms"
	check "display-idx39: installs" test "$rc" -eq 0
	check "display-idx39: compared with NVIDIA's module" contains "$out" \
		'the built module is compared with the installed one at the patch sites of this build'
	check "display-idx39: the row ran after the chain" contains \
		"$(grep -E '^(vf-count|display-idx39)' "$FX/stages.log" | tr '\n' ' ')" 'vf-count display-idx39 '
	check "display-idx39: said" contains "$out" 'the build record names ada_placement=0 ada_slot=0 display_idx39=1 '
	check "display-idx39: the record names display_idx39=1" test "$(record_field display_idx39)" = 1
	check "display-idx39: the installed module carries the five call bytes" test \
		"$(text_byte "$installed" "$call")$(text_byte "$installed" "$((call + 1))")$(text_byte "$installed" "$((call + 2))")$(text_byte "$installed" "$((call + 3))")$(text_byte "$installed" "$((call + 4))")" = 9090909090
	fx_exec --display --display-idx39 --companion-source "$FX/companion" --nvkms-source "$FX/nvkms"
	check "display-idx39, again: nothing to do" contains "$out" 'already prepared for'
	# The display off the Ada card: built again without the row, so a module that carries its call bytes is refused.
	: >"$FX/stages.log"
	fx_exec --display --companion-source "$FX/companion" --nvkms-source "$FX/nvkms"
	check "display-idx39 off: built again" contains "$out" \
		'the installed nvidia.ko was built with display_idx39=1 and display_idx39=0 is asked for; the modules are built again'
	check "display-idx39 off: a module with the call bytes is refused" contains "$out" \
		"module .text differences are not the patch sites of this build; first unexpected offset: $(printf '0x%x' "$call")"
	check "display-idx39 off: the row was not run" not_contains "$(cat "$FX/stages.log")" display-idx39
	# A build that lacks the row's bytes where NVIDIA's module holds the displacement is refused at the first such byte:
	# any old byte is accepted there, never another new one.
	fx_init "$FXROOT/display-idx39-missing" elf
	fx_elf_files || return 0
	installed=$FX/root/lib/modules/$kdir/updates/dkms/nvidia.ko
	idx39_files patched
	fx_exec --display --display-idx39 --companion-source "$FX/companion" --nvkms-source "$FX/nvkms"
	check "display-idx39, module without the row: refused" test "$rc" -eq 3
	check "display-idx39, module without the row: names the first call byte that differs" contains "$out" \
		"module .text differences are not the patch sites of this build; first unexpected offset: $(printf '0x%x' "$((call + 1))")"
	check "display-idx39, module without the row: nothing installed" test ! -e "$FX/root/var/lib/geforce-sriov/driver-build"
	# The row is for the card that shows the host display.
	fx_exec --display-idx39
	check "display-idx39 without --display: refused with exit 2" test "$rc" -eq 2
	check "display-idx39 without --display: says why" contains "$out" '--display-idx39 needs --display'
}

# A power loss at each point of the commit. The process is killed there, so nothing is rolled back
# by the run itself. The next run finishes the installation from the files the first run had built.
loss_run() {
	FX_FAULT=$1
	fx_exec --display --companion-source "$FX/companion" --nvkms-source "$FX/nvkms"
	FX_FAULT=
}
case_power_loss() {
	for point in after-core after-companion before-plugin after-plugin before-record; do
		fx_init "$FXROOT/loss-$point" elf
		if ! fx_elf_files; then
			say 'SKIP: no C compiler or linker for the ELF fixtures'
			return 0
		fi
		rec=$FX/root/var/lib/geforce-sriov/driver-build
		mods=$FX/root/lib/modules/$kdir/updates/dkms
		loss_run "$point"
		check "power loss $point: the run is cut off" test "$rc" -ne 0
		check "power loss $point: the journal stays" test -f "$rec.gs-new"
		check "power loss $point: no record is published" test ! -e "$rec"
		loss_run ''
		check "power loss $point: the next run succeeds" test "$rc" -eq 0
		check "power loss $point: it completes the installation" contains "$out" 'Completing that installation'
		check "power loss $point: the journal is gone" test ! -e "$rec.gs-new"
		check "power loss $point: the staged plugin is gone" test ! -e "$FX/root/var/lib/geforce-sriov/plugin-copy.gs-new"
		for name in nvidia nvidia-modeset nvidia-drm; do
			flat=$(printf '%s' "$name" | tr '-' '_')
			check "power loss $point: $name is the module the record names" test \
				"$(sha256sum "$mods/$name.ko" | cut -d' ' -f1)" = "$(record_field "module_${flat}_sha256")"
		done
		pcopy=$FX/root/usr/lib/x86_64-linux-gnu/libnvidia-vgpu.so.580.159.01.geforce-sriov
		check "power loss $point: the plugin copy is the one the record names" test \
			"$(sha256sum "$pcopy" | cut -d' ' -f1)" = "$(record_field plugin_sha256)"
		check "power loss $point: the plugin link points at the copy" test \
			"$(readlink "$FX/root/usr/lib/x86_64-linux-gnu/libnvidia-vgpu.so")" = "${pcopy##*/}"
		check "power loss $point: the published record has no journal line" test -z "$(sed -n '/^journal_/p' "$rec")"
	done

	# A build for a kernel that is not running, cut off before its record: the record lands where the first run
	# decided, also when the host runs another kernel when the commit is finished.
	fx_init "$FXROOT/loss-kept" elf
	fx_elf_files || return 0
	state=$FX/root/var/lib/geforce-sriov
	rec=$state/driver-build
	printf '%s\n' 6.9.9-gs-running >"$FX/running"
	mkdir -p "$state"
	printf '%s\n' 'kernel=6.9.9-gs-running' >"$rec"
	loss_run before-record
	check "power loss, kept record: the run is cut off" test "$rc" -ne 0
	check "power loss, kept record: the journal stays" test -f "$rec.gs-new"
	printf '%s\n' '6.9.8-gs-other' >"$FX/running"
	loss_run ''
	check "power loss, kept record: the next run succeeds" test "$rc" -eq 0
	check "power loss, kept record: it completes the installation" contains "$out" 'Completing that installation'
	check "power loss, kept record: the published record is as the first run decided" test "$(cat "$rec")" = 'kernel=6.9.9-gs-running'
	check "power loss, kept record: the record is kept under the kernel's name" test \
		"$(sed -n 's/^kernel=//p' "$state/driver-builds/$kernel")" = "$kernel"
	check "power loss, kept record: the journal is gone" test ! -e "$rec.gs-new"

	# A staged module is gone as well: the commit cannot be finished, so what it replaced is put back.
	fx_init "$FXROOT/loss-undo" elf
	fx_elf_files || return 0
	rec=$FX/root/var/lib/geforce-sriov/driver-build
	mods=$FX/root/lib/modules/$kdir/updates/dkms
	stock=$(sha256sum "$mods/nvidia.ko" | cut -d' ' -f1)
	loss_run after-first-module
	check "power loss, undo: the core was replaced" test "$(sha256sum "$mods/nvidia.ko" | cut -d' ' -f1)" != "$stock"
	rm -f "$FX/root/var/lib/geforce-sriov/build/$kernel"/*.ko
	fx_exec --restore
	check "power loss, undo: the run succeeds" test "$rc" -eq 0
	check "power loss, undo: it says what it does" contains "$out" 'Putting back the files as they were before that run'
	check "power loss, undo: the stock core is back" test "$(sha256sum "$mods/nvidia.ko" | cut -d' ' -f1)" = "$stock"
	check "power loss, undo: the journal is gone" test ! -e "$rec.gs-new"
	check "power loss, undo: no record is published" test ! -e "$rec"
	loss_run ''
	check "power loss, undo: a new install then succeeds" test "$rc" -eq 0

	# Neither the staged modules nor the copy of the replaced core is there: nothing is changed and the journal is kept.
	fx_init "$FXROOT/loss-stuck" elf
	fx_elf_files || return 0
	rec=$FX/root/var/lib/geforce-sriov/driver-build
	mods=$FX/root/lib/modules/$kdir/updates/dkms
	loss_run after-first-module
	new=$(sha256sum "$mods/nvidia.ko" | cut -d' ' -f1)
	rm -f "$FX/root/var/lib/geforce-sriov/build/$kernel"/*.ko "$FX/root/var/lib/geforce-sriov/txn/nvidia.ko"
	fx_exec --restore
	check "power loss, stuck: refused" test "$rc" -eq 3
	check "power loss, stuck: it says why" contains "$out" 'can be neither completed nor undone'
	check "power loss, stuck: the journal is kept" test -f "$rec.gs-new"
	check "power loss, stuck: the core is untouched" test "$(sha256sum "$mods/nvidia.ko" | cut -d' ' -f1)" = "$new"

	# An upgrade of an installed build, display only to display with host CUDA, cut off after its first
	# module, with the staged files gone. The files of the earlier build come back, not NVIDIA's, and
	# the earlier record, which was never touched, describes the installation again.
	fx_init "$FXROOT/loss-upgrade" elf
	fx_elf_files || return 0
	rec=$FX/root/var/lib/geforce-sriov/driver-build
	mods=$FX/root/lib/modules/$kdir/updates/dkms
	pcopy=$FX/root/usr/lib/x86_64-linux-gnu/libnvidia-vgpu.so.580.159.01.geforce-sriov
	loss_run ''
	check "power loss, upgrade: the display build installs" test "$rc" -eq 0
	before=$(cd "$mods" && sha256sum nvidia.ko nvidia-modeset.ko nvidia-drm.ko)
	before_rec=$(sha256sum "$rec" | cut -d' ' -f1)
	before_plugin=$(sha256sum "$pcopy" | cut -d' ' -f1)
	stock_modeset=$(sha256sum "$FX/root/var/lib/geforce-sriov/stock/$kernel/nvidia-modeset.ko" 2>/dev/null | cut -d' ' -f1)
	# The next build's companion modules differ from the installed ones, as a rebuild's do.
	printf 'rebuilt\n' >>"$FX/modules/nvidia-modeset.ko"
	printf 'rebuilt\n' >>"$FX/modules/nvidia-drm.ko"
	FX_FAULT='after-first-module'
	fx_exec --display --host-cuda --companion-source "$FX/companion" --nvkms-source "$FX/nvkms"
	FX_FAULT=
	check "power loss, upgrade: the run is cut off" test "$rc" -ne 0
	check "power loss, upgrade: a journal is left" test -f "$rec.gs-new"
	check "power loss, upgrade: a module of the new build is in place" test \
		"$(cd "$mods" && sha256sum nvidia.ko nvidia-modeset.ko nvidia-drm.ko)" != "$before"
	check "power loss, upgrade: the earlier record is still the record" test "$(sha256sum "$rec" | cut -d' ' -f1)" = "$before_rec"
	rm -f "$FX/root/var/lib/geforce-sriov/build/$kernel"/*.ko
	# The next run asks for the earlier build again: it undoes the upgrade and then finds that build installed.
	loss_run ''
	check "power loss, upgrade: the next run succeeds" test "$rc" -eq 0
	check "power loss, upgrade: it says what it does" contains "$out" 'Putting back the files as they were before that run'
	check "power loss, upgrade: the modules are those of the earlier build" test \
		"$(cd "$mods" && sha256sum nvidia.ko nvidia-modeset.ko nvidia-drm.ko)" = "$before"
	check "power loss, upgrade: the companion is not NVIDIA's stock file" test \
		"$(sha256sum "$mods/nvidia-modeset.ko" | cut -d' ' -f1)" != "$stock_modeset"
	check "power loss, upgrade: host CUDA's module is not left behind" test ! -e "$mods/nvidia-uvm.ko"
	check "power loss, upgrade: the record is the earlier record" test "$(sha256sum "$rec" | cut -d' ' -f1)" = "$before_rec"
	check "power loss, upgrade: the plugin copy is the earlier one" test "$(sha256sum "$pcopy" | cut -d' ' -f1)" = "$before_plugin"
	check "power loss, upgrade: the journal is gone" test ! -e "$rec.gs-new"
	check "power loss, upgrade: the copies are gone" test ! -e "$FX/root/var/lib/geforce-sriov/txn"

	# A module was changed by someone else after the interruption: it is not overwritten.
	fx_init "$FXROOT/loss-foreign" elf
	fx_elf_files || return 0
	rec=$FX/root/var/lib/geforce-sriov/driver-build
	mods=$FX/root/lib/modules/$kdir/updates/dkms
	loss_run after-first-module
	printf 'foreign\n' >"$mods/nvidia-drm.ko"
	fx_exec --restore
	check "power loss, foreign module: refused" test "$rc" -eq 3
	check "power loss, foreign module: it says the file was changed" contains "$out" 'so it was changed since'
	check "power loss, foreign module: the file is untouched" test "$(cat "$mods/nvidia-drm.ko")" = foreign
	check "power loss, foreign module: the journal is kept" test -f "$rec.gs-new"

	# The same for the plugin copy.
	fx_init "$FXROOT/loss-foreign-plugin" elf
	fx_elf_files || return 0
	rec=$FX/root/var/lib/geforce-sriov/driver-build
	pcopy=$FX/root/usr/lib/x86_64-linux-gnu/libnvidia-vgpu.so.580.159.01.geforce-sriov
	loss_run before-plugin
	printf 'foreign plugin\n' >"$pcopy"
	fx_exec --restore
	check "power loss, foreign plugin: refused" test "$rc" -eq 3
	check "power loss, foreign plugin: it says the file was changed" contains "$out" 'so it was changed since'
	check "power loss, foreign plugin: the file is untouched" test "$(cat "$pcopy")" = 'foreign plugin'
	check "power loss, foreign plugin: the journal is kept" test -f "$rec.gs-new"
}

# A display build whose installed core was signed for Secure Boot (the same build-id, bytes appended) is
# still our build: installing again reaches the backup plan, and the backup of NVIDIA's core stays.
case_signed_reinstall_elf() {
	fx_init "$FXROOT/signed-reinstall-elf" elf
	if ! fx_elf_files; then
		say 'SKIP: no C compiler or linker for the ELF fixtures'
		return 0
	fi
	mods=$FX/root/lib/modules/$kdir/updates/dkms
	stock_core=$(sha256sum "$mods/nvidia.ko" | cut -d' ' -f1)
	fx_exec --display --companion-source "$FX/companion" --nvkms-source "$FX/nvkms"
	check "signed reinstall, display: the first install succeeds" test "$rc" -eq 0
	printf 'module signature appended by sign-file\n' >>"$mods/nvidia.ko"
	fx_exec --display --companion-source "$FX/companion" --nvkms-source "$FX/nvkms"
	check "signed reinstall, display: the install succeeds" test "$rc" -eq 0
	check "signed reinstall, display: the backup is still NVIDIA's core" test \
		"$(sha256sum "$FX/root/var/lib/geforce-sriov/stock/$kernel/nvidia.ko" | cut -d' ' -f1)" = "$stock_core"
}

# --restore puts back a companion module that was there before the install, and then its backup is
# gone like the core's: nothing is left that a later message could offer to restore again.
case_restore_companion() {
	fx_init "$FXROOT/restore-companion" elf
	if ! fx_elf_files; then
		say 'SKIP: no C compiler or linker for the ELF fixtures'
		return 0
	fi
	mods=$FX/root/lib/modules/$kdir/updates/dkms
	stock_core=$(sha256sum "$mods/nvidia.ko" | cut -d' ' -f1)
	printf 'drm of the package\n' >"$mods/nvidia-drm.ko"
	fx_exec --display --companion-source "$FX/companion" --nvkms-source "$FX/nvkms"
	check "restore companion: installs" test "$rc" -eq 0
	check "restore companion: the earlier module is backed up" test -f "$FX/root/var/lib/geforce-sriov/stock/$kernel/nvidia-drm.ko"
	fx_exec --restore
	check "restore companion: the restore succeeds" test "$rc" -eq 0
	check "restore companion: the earlier module is back" test "$(cat "$mods/nvidia-drm.ko")" = 'drm of the package'
	check "restore companion: the stock core is back" test "$(sha256sum "$mods/nvidia.ko" | cut -d' ' -f1)" = "$stock_core"
	check "restore companion: no backup is left" test ! -e "$FX/root/var/lib/geforce-sriov/stock"
	check "restore companion: no record is left" test ! -e "$FX/root/var/lib/geforce-sriov/driver-build"
}

case_rollback() {
	fx_init "$FXROOT/rollback" elf
	if ! fx_elf_files; then
		say 'SKIP: no C compiler or linker for the ELF fixtures'
		return 0
	fi
	cat >"$FX/bin/depmod" <<'EOF'
#!/bin/sh
exit 1
EOF
	chmod 0755 "$FX/bin/depmod"
	before=$(sha256sum "$FX/root/lib/modules/$kdir/updates/dkms/nvidia.ko" | cut -d' ' -f1)
	fx_exec --host-cuda --companion-source "$FX/companion"
	check "rollback: the run fails" test "$rc" -ne 0
	after=$(sha256sum "$FX/root/lib/modules/$kdir/updates/dkms/nvidia.ko" | cut -d' ' -f1)
	check "rollback: the core is restored" test "$before" = "$after"
	check "rollback: no uvm left behind" test ! -e \
		"$FX/root/lib/modules/$kdir/updates/dkms/nvidia-uvm.ko"
	check "rollback: no record left behind" test ! -e "$FX/root/var/lib/geforce-sriov/driver-build"
}

# --- a kernel update: the same build again, from the inputs the install kept ---

first_kernel=$kernel
next_kernel=6.2.0-gs-next
# The fixture host after a kernel update: the new kernel's headers and, as DKMS leaves them,
# NVIDIA's own modules for it. The fixture files are made again for the kernel named in $kernel.
fx_next_kernel() {
	kernel=$next_kernel
	kdir=$next_kernel
	mkdir -p "$FX/root/lib/modules/$kdir/build"
	cp "$FX/root/lib/modules/$first_kernel/build/Makefile" "$FX/root/lib/modules/$first_kernel/build/Module.symvers" \
		"$FX/root/lib/modules/$kdir/build/"
	if [ "$MODE" = elf ]; then
		fx_elf_files "$1"
	else
		fx_marker_files
	fi
}
fx_first_kernel() {
	kernel=$first_kernel
	kdir=$first_kernel
}
kept_dir() { printf '%s' "$FX/root/var/lib/geforce-sriov/inputs"; }
kept_field() { sed -n "s/^$1=//p" "$(kept_dir)/index"; }

case_kernel_update() {
	umask_before=$(umask)
	umask 022
	# Directories as inputs: a display and host CUDA build for the first kernel.
	fx_init "$FXROOT/update-trees" elf
	if ! fx_elf_files; then
		say 'SKIP: no C compiler or linker for the ELF fixtures'
		return 0
	fi
	fx_exec --display --host-cuda --companion-source "$FX/companion" --nvkms-source "$FX/nvkms"
	check "kernel update: the first build installs" test "$rc" -eq 0
	check "kernel update: the second package is kept" test -f "$(kept_dir)/companion/companion/kernel/Kbuild"
	check "kernel update: the public source is kept" test -f "$(kept_dir)/nvkms/nvkms/version.mk"
	check "kernel update: the host tree is kept as a copy" test \
		"$(kept_field nvidia_source)/$(kept_field nvidia_source_kind)/$(kept_field nvidia_source_origin)" = \
		"$(kept_dir)/nvidia_source/kernel/directory/$FX/src"
	check "kernel update: the copy holds the tree" test -f "$(kept_dir)/nvidia_source/kernel/nvidia/nv-kernel.o_binary"
	check "kernel update: the index names what was kept" test \
		"$(kept_field companion_kind)/$(kept_field companion_version)/$(kept_field nvkms_kind)/$(kept_field nvkms_version)" = \
		directory/580.159.03/directory/580.159.03
	check "kernel update: nothing kept is writable by others" test -z "$(find "$(kept_dir)" -perm /022 ! -type l)"
	first_record=$(cat "$FX/root/var/lib/geforce-sriov/driver-build")
	# install again without any input option, as `make install` runs it: the index is written
	# again for the host tree, and what it says about the kept inputs stays.
	index_before=$(sort "$(kept_dir)/index")
	fx_exec --retained --source "$FX/src" --display --host-cuda
	check "install again without inputs: exit 0" test "$rc" -eq 0
	check "install again without inputs: nothing is built" contains "$out" 'already prepared for'
	check "install again without inputs: the index holds the same lines" test "$(sort "$(kept_dir)/index")" = "$index_before"
	check "install again without inputs: it still names both inputs" test \
		"$(kept_field companion)/$(kept_field companion_version)/$(kept_field nvkms)/$(kept_field nvkms_version)" = \
		"$(kept_dir)/companion/companion/580.159.03/$(kept_dir)/nvkms/nvkms/580.159.03"
	check "install again without inputs: the kept copies are there" test -f "$(kept_dir)/companion/companion/kernel/Kbuild" -a \
		-f "$(kept_dir)/nvkms/nvkms/version.mk"
	# An installation made before inputs were kept: a rerun with the inputs keeps them and builds nothing.
	rm -rf "$(kept_dir)"
	fx_exec --display --host-cuda --companion-source "$FX/companion" --nvkms-source "$FX/nvkms"
	check "kernel update, rerun: nothing is built" contains "$out" 'already prepared for'
	check "kernel update, rerun: the inputs are kept" contains "$out" "kept the Linux driver package for a later build"
	check "kernel update, rerun: the index is back" test "$(kept_field nvkms_version)" = 580.159.03
	# An input that is not the one the installed build was made from is not kept.
	rm -rf "$(kept_dir)"
	cp -a "$FX/nvkms" "$FX/nvkms-other"
	printf 'NVIDIA_VERSION = 580.159.04\n' >"$FX/nvkms-other/version.mk"
	fx_exec --display --host-cuda --companion-source "$FX/companion" --nvkms-source "$FX/nvkms-other"
	check "kernel update, another source: it is not kept" contains "$out" \
		"was not kept: it is not NVIDIA's public kernel module source that the installed build was made from"
	check "kernel update, another source: the index does not name it" test -z "$(kept_field nvkms)"
	fx_exec --display --host-cuda --companion-source "$FX/companion" --nvkms-source "$FX/nvkms"

	# A host installed before inputs were kept, upgraded: the build is installed already, so a run
	# without any input needs none, changes nothing and does not refuse.
	rm -rf "$(kept_dir)"
	before=$(cd "$FX/root/lib/modules/$kdir/updates/dkms" && sha256sum nvidia.ko nvidia-modeset.ko nvidia-drm.ko nvidia-uvm.ko)
	fx_exec --retained --source "$FX/src" --display --host-cuda
	check "upgrade without inputs: exit 0" test "$rc" -eq 0
	check "upgrade without inputs: nothing is built" contains "$out" 'already prepared for'
	check "upgrade without inputs: no refusal" not_contains "$out" 'refused:'
	check "upgrade without inputs: the modules are untouched" test \
		"$(cd "$FX/root/lib/modules/$kdir/updates/dkms" && sha256sum nvidia.ko nvidia-modeset.ko nvidia-drm.ko nvidia-uvm.ko)" = "$before"
	check "upgrade without inputs: the record is unchanged" test \
		"$(cat "$FX/root/var/lib/geforce-sriov/driver-build")" = "$first_record"
	check "upgrade without inputs: no input is claimed as kept" test -z "$(kept_field companion)$(kept_field nvkms)"
	fx_exec --display --host-cuda --companion-source "$FX/companion" --nvkms-source "$FX/nvkms"

	# The kernel update. The user's own copies are gone; no input is given.
	rm -rf "$FX/companion" "$FX/nvkms"
	fx_next_kernel display
	stock=$(sha256sum "$FX/root/lib/modules/$kdir/updates/dkms/nvidia.ko" | cut -d' ' -f1)
	# A kept input that is gone refuses, says what to do, and changes nothing.
	mv "$(kept_dir)/nvkms" "$FX/nvkms.aside"
	fx_exec --retained --display --host-cuda
	check "kernel update, kept source gone: refused" test "$rc" -eq 3
	check "kernel update, kept source gone: says so" contains "$out" \
		"NVIDIA's public kernel module source that an earlier install kept is missing: $(kept_dir)/nvkms/nvkms."
	check "kernel update, kept source gone: names the next step" contains "$out" \
		'To keep it again, run in the source folder: sudo ./geforce-sriov setup --nvkms-source PATH'
	check "kernel update, kept source gone: the record is the first kernel's" test \
		"$(cat "$FX/root/var/lib/geforce-sriov/driver-build")" = "$first_record"
	check "kernel update, kept source gone: the new kernel's module is untouched" test \
		"$(sha256sum "$FX/root/lib/modules/$kdir/updates/dkms/nvidia.ko" | cut -d' ' -f1)" = "$stock"
	mv "$FX/nvkms.aside" "$(kept_dir)/nvkms"
	# A kept tree that declares another version is not the one that was kept.
	printf '%s\n' '-DNV_VERSION_STRING=\"580.159.05\"' >"$(kept_dir)/companion/companion/kernel/Kbuild"
	fx_exec --retained --display --host-cuda
	check "kernel update, kept package changed: refused" test "$rc" -eq 3
	check "kernel update, kept package changed: says so" contains "$out" \
		'declares version 580.159.05, and the one that was kept declared 580.159.03'
	printf '%s\n' '-DNV_VERSION_STRING=\"580.159.03\"' >"$(kept_dir)/companion/companion/kernel/Kbuild"
	# One command, no input.
	fx_exec --retained --display --host-cuda
	check "kernel update: the build for the new kernel installs" test "$rc" -eq 0
	check "kernel update: the record names the new kernel" test "$(record_field kernel)" = "$next_kernel"
	check "kernel update: the same features" test "$(record_field display)/$(record_field host_cuda)" = 1/1
	check "kernel update: the same input versions" test \
		"$(record_field driver_version)/$(record_field driver_second_version)/$(record_field driver_public_version)" = \
		580.159.01/580.159.03/580.159.03
	for name in nvidia nvidia-modeset nvidia-drm nvidia-uvm; do
		check "kernel update: $name is installed for the new kernel" test \
			"$(sha256sum "$FX/root/lib/modules/$kdir/updates/dkms/$name.ko" | cut -d' ' -f1)" = \
			"$(record_field "module_$(printf '%s' "$name" | tr '-' '_')_sha256")"
	done
	check "kernel update: NVIDIA's module for the new kernel is backed up" test \
		"$(sha256sum "$FX/root/var/lib/geforce-sriov/stock/$kdir/nvidia.ko" | cut -d' ' -f1)" = "$stock"
	check "kernel update: the first kernel's backup stays" test -f "$FX/root/var/lib/geforce-sriov/stock/$first_kernel/nvidia.ko"
	check "kernel update: the kept inputs stay" test -f "$(kept_dir)/nvkms/nvkms/version.mk"
	fx_exec --retained --display --host-cuda
	check "kernel update, rerun: nothing is built again" contains "$out" "already prepared for $next_kernel"
	fx_first_kernel

	# Files as inputs: the package and a source archive, each kept with its digest.
	fx_init "$FXROOT/update-files" elf
	fx_elf_files || return 0
	cat >"$FX/second.run" <<'RUN'
#!/bin/sh
# Fixture package: --extract-only copies the prepared second package.
set -eu
printf '%s\n' "$0" >>"$FXDIR/ran-from"
[ "$1" = --extract-only ] || exit 2
mkdir second-package
cp -a "$FXDIR/companion/." second-package/
RUN
	chmod 0755 "$FX/second.run"
	tar -C "$FX" -cf "$FX/nvkms.tar" nvkms
	fx_exec --display --host-cuda --companion-file "$FX/second.run" --nvkms-source "$FX/nvkms.tar"
	check "kernel update, files: the first build installs" test "$rc" -eq 0
	check "kernel update, files: only a copy of the package was run" test -s "$FX/ran-from" -a \
		-z "$(grep -v "^$FX/tmp/geforce-sriov-driver\.[A-Za-z0-9]*/in/companion/second\.run\$" "$FX/ran-from")"
	second_sha=$(record_field second_sha256)
	check "kernel update, files: the package is kept with its digest" test \
		"$(kept_field companion_kind)/$(kept_field companion_sha256)" = "file/$(sha256sum "$FX/second.run" | cut -d' ' -f1)"
	check "kernel update, files: the record holds the same digest" test "$second_sha" = "$(kept_field companion_sha256)"
	check "kernel update, files: the archive is kept with its digest" test \
		"$(kept_field nvkms_kind)/$(kept_field nvkms_sha256)" = "file/$(sha256sum "$FX/nvkms.tar" | cut -d' ' -f1)"
	first_record=$(cat "$FX/root/var/lib/geforce-sriov/driver-build")
	fx_next_kernel display
	rm -f "$FX/second.run" "$FX/nvkms.tar"
	# A kept file that was changed is not run and not used.
	cp -p "$(kept_dir)/companion/second.run" "$FX/second.aside"
	printf '\n: >"%s/ran"\n' "$FX" >>"$(kept_dir)/companion/second.run"
	fx_exec --retained --display --host-cuda
	check "kernel update, kept file changed: refused" test "$rc" -eq 3
	check "kernel update, kept file changed: says so" contains "$out" \
		"the Linux driver package that an earlier install kept was changed since: $(kept_dir)/companion/second.run has SHA-256"
	check "kernel update, kept file changed: names the digest that was kept" contains "$out" \
		"and the file that was kept had $second_sha"
	check "kernel update, kept file changed: names the next step" contains "$out" \
		'To keep it again, run in the source folder: sudo ./geforce-sriov setup --vgpu-bundle PATH'
	check "kernel update, kept file changed: it was not run" test ! -e "$FX/ran"
	check "kernel update, kept file changed: the record is the first kernel's" test \
		"$(cat "$FX/root/var/lib/geforce-sriov/driver-build")" = "$first_record"
	cp -p "$FX/second.aside" "$(kept_dir)/companion/second.run"
	fx_exec --retained --display --host-cuda
	check "kernel update, files: the build for the new kernel installs" test "$rc" -eq 0
	check "kernel update, files: the record names the new kernel" test "$(record_field kernel)" = "$next_kernel"
	check "kernel update, files: the same package digest" test "$(record_field second_sha256)" = "$second_sha"
	fx_first_kernel

	# Nothing kept: a feature build without its inputs says what is missing.
	fx_init "$FXROOT/update-none" elf
	fx_elf_files || return 0
	fx_exec --retained --source "$FX/src" --display
	check "kernel update, nothing kept: refused" test "$rc" -eq 3
	check "kernel update, nothing kept: says so" contains "$out" \
		"this build needs the Linux driver package, and no earlier install kept one"
	check "kernel update, nothing kept: no record" test ! -e "$FX/root/var/lib/geforce-sriov/driver-build"

	# The plain build keeps a copy of the host tree and needs nothing else.
	fx_init "$FXROOT/update-plain" marker
	fx_marker_files
	fx_exec
	check "kernel update, plain: the first build installs" test "$rc" -eq 0
	check "kernel update, plain: the host tree is kept as a copy" test \
		"$(kept_field nvidia_source)" = "$(kept_dir)/nvidia_source/kernel"
	# The build, installed, with nothing kept, as install runs the step: nothing changed.
	rm -rf "$(kept_dir)"
	fx_exec --retained --source "$FX/src"
	check "upgrade without inputs, plain: exit 0" test "$rc" -eq 0
	check "upgrade without inputs, plain: nothing changed" contains "$out" 'install_result=unchanged'
	# A new kernel for which DKMS has not built NVIDIA's module: the refusal says how to build it.
	kernel=6.3.0-gs-unbuilt
	mkdir -p "$FX/root/lib/modules/$kernel/build"
	cp "$FX/root/lib/modules/$first_kernel/build/Makefile" "$FX/root/lib/modules/$kernel/build/"
	fx_exec --retained
	check "kernel update, no module yet: refused" test "$rc" -eq 3
	check "kernel update, no module yet: says so" contains "$out" \
		"NVIDIA's own module for 6.3.0-gs-unbuilt is not built yet"
	check "kernel update, no module yet: names the commands" contains "$out" \
		'build NVIDIA'"'"'s module with `dkms install nvidia/580.159.01 -k 6.3.0-gs-unbuilt` (or `dkms autoinstall -k 6.3.0-gs-unbuilt`), then run `sudo geforce-sriov rebuild --kernel 6.3.0-gs-unbuilt`'
	check "kernel update, no module yet: the record is the first kernel's" test "$(record_field kernel)" = "$first_kernel"
	kernel=$first_kernel
	fx_next_kernel plain
	fx_exec --retained
	check "kernel update, plain: the build for the new kernel installs" test "$rc" -eq 0
	check "kernel update, plain: the record names the new kernel and the driver version" test \
		"$(record_field kernel)/$(record_field driver_version)" = "$next_kernel/580.159.01"
	fx_first_kernel

	# Root builds from its own copy of a tree, never from a place. A tree that others can write to
	# is copied, and nobody else can write to the copy. A link that stays inside the tree is kept.
	fx_init "$FXROOT/update-copy" marker
	fx_marker_files
	chmod go+w "$FX/src/Kbuild"
	ln -s Kbuild "$FX/src/inside-link"
	fx_exec
	check "kept tree: the first build installs" test "$rc" -eq 0
	check "kept tree: says so" contains "$out" "kept NVIDIA's kernel tree for a later build: $(kept_dir)/nvidia_source/kernel"
	check "kept tree: nobody else can write to the copy" test -z "$(find "$(kept_dir)/nvidia_source" -perm /022 ! -type l)"
	check "kept tree: a link inside the tree is kept" test "$(readlink "$(kept_dir)/nvidia_source/kernel/inside-link")" = Kbuild
	# The place belongs to someone else afterwards, who puts a link to another tree there. The
	# build for the next kernel is made from the copy.
	fx_next_kernel plain
	mkdir "$FX/other"
	cp -a "$FX/src/." "$FX/other/"
	printf 'another-object\n' >"$FX/other/nvidia/nv-kernel.o_binary"
	mv "$FX/src" "$FX/src.real"
	ln -s "$FX/other" "$FX/src"
	fx_exec --retained
	check "place replaced by a link: the build for the new kernel installs" test "$rc" -eq 0
	check "place replaced by a link: it is built from the copy" test \
		"$(record_field kernel)/$(record_field driver_version)" = "$next_kernel/580.159.01"
	check "place replaced by a link: the other tree is not read" not_contains "$out" "$FX/other"
	rm "$FX/src"
	mv "$FX/src.real" "$FX/src"
	fx_first_kernel

	# An index of an earlier version names the place of the tree. A place is not built from: not
	# one that is a link now, and not one below a directory that another user owns.
	fx_init "$FXROOT/update-place" marker
	fx_marker_files
	fx_exec
	check "kept by place: the first build installs" test "$rc" -eq 0
	record_before=$(cat "$FX/root/var/lib/geforce-sriov/driver-build")
	mv "$FX/src" "$FX/src.real"
	ln -s "$FX/src.real" "$FX/src"
	rm -rf "$(kept_dir)/nvidia_source"
	printf 'nvidia_source=%s\n' "$FX/src" >"$(kept_dir)/index"
	fx_next_kernel plain
	fx_exec --retained
	check "kept by place, a link now: refused, with no tree of its own to build from" test "$rc" -eq 3
	check "kept by place, a link now: names where it looked" contains "$out" \
		"source tree missing: $FX/root/usr/src/nvidia-580.*"
	check "kept by place, a link now: the place is not used" contains "$out" \
		"an earlier install kept only the place of the kernel tree it used, $FX/src. A place is not built from again without being named"
	check "kept by place, a link now: it names the option" contains "$out" 'To install the tree again, run in the source folder: sudo ./geforce-sriov setup --vgpu-bundle PATH'
	check "kept by place, a link now: nothing is built from it" not_contains "$out" "'$FX/src"
	check "kept by place, a link now: the record is as it was" test \
		"$(cat "$FX/root/var/lib/geforce-sriov/driver-build")" = "$record_before"
	rm "$FX/src"
	mkdir -p "$FX/home/user"
	chmod 0777 "$FX/home/user"
	mv "$FX/src.real" "$FX/home/user/kernel"
	printf 'nvidia_source=%s\n' "$FX/home/user/kernel" >"$(kept_dir)/index"
	fx_exec --retained
	check "kept by place, below a directory of another user: the place is not used" contains "$out" \
		"an earlier install kept only the place of the kernel tree it used, $FX/home/user/kernel."
	check "kept by place, below a directory of another user: nothing is built from it" not_contains "$out" "'$FX/home/user/kernel"
	check "kept by place, below a directory of another user: the record is as it was" test \
		"$(cat "$FX/root/var/lib/geforce-sriov/driver-build")" = "$record_before"
	# Naming the tree is the way out: install copies it and keeps the copy.
	fx_first_kernel
	mv "$FX/home/user/kernel" "$FX/src"
	fx_exec
	check "kept by place, named again: the copy is kept" test \
		"$(kept_field nvidia_source)/$(kept_field nvidia_source_kind)" = "$(kept_dir)/nvidia_source/kernel/directory"

	# A link that leads out of a tree makes the bytes behind it someone else's: such a tree is
	# not built from, whether it is given or was kept by an earlier version.
	fx_init "$FXROOT/update-link" marker
	fx_marker_files
	printf 'int x;\n' >"$FX/outside.c"
	ln -s "$FX/outside.c" "$FX/src/nvidia/outside.c"
	fx_exec
	check "given tree with a link out: refused" test "$rc" -eq 3
	check "given tree with a link out: names the link" contains "$out" \
		"$FX/src/nvidia/outside.c is a symbolic link to $FX/outside.c, which is outside $FX/src"
	check "given tree with a link out: says what happens" contains "$out" \
		"$FX/src is not built from; the line above says why. NVIDIA's files are as they were"
	check "given tree with a link out: nothing installed" test ! -e "$FX/root/var/lib/geforce-sriov/driver-build"
	rm "$FX/src/nvidia/outside.c"
	fx_exec
	check "link removed: the build installs" test "$rc" -eq 0
	ln -s ../../../../../../outside.c "$(kept_dir)/nvidia_source/kernel/nvidia/outside.c"
	fx_next_kernel plain
	fx_exec --retained
	check "kept tree with a link out: refused" test "$rc" -eq 3
	check "kept tree with a link out: names the link" contains "$out" \
		"$(kept_dir)/nvidia_source/kernel/nvidia/outside.c is a symbolic link to ../../../../../../outside.c, which is outside $(kept_dir)/nvidia_source/kernel"
	check "kept tree with a link out: says how to keep it again" contains "$out" \
		'the kernel tree that an earlier install kept is not built from; the line above says why. NVIDIA'"'"'s files are as they were. To install the tree again, run in the source folder: sudo ./geforce-sriov setup --vgpu-bundle PATH'
	check "kept tree with a link out: no build for the new kernel" test "$(record_field kernel)" = "$first_kernel"
	fx_first_kernel

	# A file with the set-user-ID bit would become root's set-user-ID file in a copy that root makes,
	# in a directory everyone can reach. The copies carry no such bit, and hold nothing but regular
	# files, directories and links.
	fx_init "$FXROOT/update-special" marker
	fx_marker_files
	chmod u+s "$FX/src/Kbuild"
	mkdir "$FX/src/group"
	chmod g+s "$FX/src/group"
	fx_exec
	check "set-user-ID in the tree: the build installs" test "$rc" -eq 0
	check "set-user-ID in the tree: the copy is kept" test -f "$(kept_dir)/nvidia_source/kernel/Kbuild"
	check "set-user-ID in the tree: no copy carries the bits" test -z "$(find "$FX/root/var/lib/geforce-sriov" -perm /6000)"
	# A tree that an earlier build kept with such a file is not built from.
	chmod u+s "$(kept_dir)/nvidia_source/kernel/Kbuild"
	fx_next_kernel plain
	fx_exec --retained
	check "kept tree with a set-user-ID file: refused" test "$rc" -eq 3
	check "kept tree with a set-user-ID file: names it" contains "$out" \
		"$(kept_dir)/nvidia_source/kernel/Kbuild has the set-user-ID or set-group-ID bit. A tree that is built as root holds no such file"
	check "kept tree with a set-user-ID file: no build for the new kernel" test "$(record_field kernel)" = "$first_kernel"
	chmod u-s "$(kept_dir)/nvidia_source/kernel/Kbuild"
	mkfifo "$FX/src/nvidia/pipe"
	fx_exec
	check "FIFO in the tree: refused" test "$rc" -eq 3
	check "FIFO in the tree: names it" contains "$out" \
		"$FX/src/nvidia/pipe is not a regular file, a directory or a symbolic link. A tree that is built as root holds nothing else: remove it"
	check "FIFO in the tree: no build for the new kernel" test "$(record_field kernel)" = "$first_kernel"
	check "FIFO in the tree: nothing left in the scratch directory" test -z "$(ls -A "$FX/tmp")"
	rm "$FX/src/nvidia/pipe"
	fx_first_kernel

	# What is kept is what the installed build was made from: the record holds the digest of each
	# input, and a run that builds nothing keeps a tree only when its copy has that digest.
	fx_init "$FXROOT/update-bound" marker
	fx_marker_files
	fx_exec
	check "bound to the build: the first build installs" test "$rc" -eq 0
	check "bound to the build: the record holds the digest of the tree" test "$(record_field input_source_sha256 | wc -c)" -eq 65
	rm -rf "$(kept_dir)"
	printf 'int extra;\n' >"$FX/src/nvidia/extra.c"
	fx_exec
	check "tree changed since the build: nothing is built" contains "$out" 'already prepared for'
	check "tree changed since the build: it is not kept" contains "$out" \
		"$FX/src was not kept: it is not NVIDIA's kernel tree that the installed build was made from"
	check "tree changed since the build: no copy, no index line" test ! -e "$(kept_dir)/nvidia_source" -a -z "$(kept_field nvidia_source 2>/dev/null)"
	rm "$FX/src/nvidia/extra.c"
	fx_exec
	check "tree as it was built: it is kept" test "$(kept_field nvidia_source)" = "$(kept_dir)/nvidia_source/kernel"
	# A record of an earlier build holds no such digest: nothing is kept until the next build.
	rm -rf "$(kept_dir)"
	sed -i '/^input_/d' "$FX/root/var/lib/geforce-sriov/driver-build"
	fx_exec
	check "record without the digest: says so" contains "$out" \
		"$FX/src was not kept: the record of the installed build does not hold the digest of NVIDIA's kernel tree it was made from. The next build keeps it"
	check "record without the digest: no copy" test ! -e "$(kept_dir)/nvidia_source"

	# A package is a script that root runs. The file that is checked is the file that is run: a
	# copy in this run's own directory, never the file at the place that was given.
	fx_init "$FXROOT/update-run" marker
	fx_marker_files
	sed -i 's|^set -eu$|set -eu; printf "%s\\n" "$0" >>"$FXDIR/ran"|' "$FX/host.run"
	# The caller's umask allows everything: what the step writes is still root's alone to write.
	umask 000
	fx_exec --driver-file "$FX/host.run"
	umask 022
	check "host package: the build installs" test "$rc" -eq 0
	check "lax umask: nobody else can write to anything in the state directory" test -z \
		"$(find "$FX/root/var/lib/geforce-sriov" -perm /022 ! -type l)"
	check "host package: it was run" test -s "$FX/ran"
	check "host package: only the copy was run" test -z "$(grep -v "^$FX/tmp/geforce-sriov-driver\.[A-Za-z0-9]*/package/host\.run\$" "$FX/ran")"
	check "host package: the copy is gone afterwards" test -z "$(find "$FX/tmp" -name host.run)"
	# Too little room for a copy: the run refuses before its first change and leaves nothing behind.
	fx_init "$FXROOT/update-space" marker
	fx_marker_files
	cat >"$FX/bin/df" <<'STUB'
#!/bin/sh
# Free space as the fixture says: FXDIR/df-free for every place, FXDIR/df-free-inputs for the kept inputs.
for last do :; done
free=
[ ! -f "$FXDIR/df-free" ] || free=$(cat "$FXDIR/df-free")
case $last in */inputs) [ ! -f "$FXDIR/df-free-inputs" ] || free=$(cat "$FXDIR/df-free-inputs") ;; esac
[ -n "$free" ] || exec /usr/bin/df "$@"
printf 'Filesystem 1024-blocks Used Available Capacity Mounted on\nfixture 1000000 0 %s 0%% /\n' "$free"
STUB
	chmod 0755 "$FX/bin/df"
	printf '0\n' >"$FX/df-free"
	fx_exec
	check "no room for the copy of the tree: refused" test "$rc" -eq 3
	check "no room for the copy of the tree: says how much" contains "$out" \
		"not enough space in $FX/tmp: 1 MB needed for a copy of $FX/src, 0 MB free. NVIDIA's files are as they were. Free some space, then run the same command again"
	check "no room for the copy of the tree: nothing installed" test ! -e "$FX/root/var/lib/geforce-sriov/driver-build"
	check "no room for the copy of the tree: nothing left in the scratch directory" test -z "$(ls -A "$FX/tmp")"
	fx_exec --driver-file "$FX/host.run"
	check "no room for the copy of the package: refused" test "$rc" -eq 3
	check "no room for the copy of the package: says so" contains "$out" \
		"not enough space in $FX/tmp: 1 MB needed for a copy of $FX/host.run, 0 MB free"
	check "no room for the copy of the package: nothing left in the scratch directory" test -z "$(ls -A "$FX/tmp")"
	# Room for the build and none for what is kept: the build installs, and the run says what was not kept.
	rm "$FX/df-free"
	printf '0\n' >"$FX/df-free-inputs"
	fx_exec
	check "no room for the kept copy: the build installs" test "$rc" -eq 0
	check "no room for the kept copy: says how much" contains "$out" \
		"not enough space in $(kept_dir): 1 MB needed for a copy of"
	check "no room for the kept copy: says what follows" contains "$out" \
		"warning: $FX/src could not be kept under $(kept_dir); a build for another kernel then needs it passed to install again"
	check "no room for the kept copy: nothing partial is left" test -z "$(find "$(kept_dir)" -name '*.gs-new')" -a \
		-z "$(kept_field nvidia_source)"
	rm "$FX/df-free-inputs"
	fx_exec
	check "room again: the tree is kept" test "$(kept_field nvidia_source)" = "$(kept_dir)/nvidia_source/kernel"

	# A path with a line break would add a line to the index.
	fx_exec --source "$FX/src
companion=/tmp/x"
	check "path with a line break: usage error" test "$rc" -eq 2
	check "path with a line break: says so" contains "$out" 'a path given to this script holds a control character'
	fx_first_kernel
	umask "$umask_before"
}

# Builds for two kernels on one host: the build for the old kernel, a build for the new one, and
# the old kernel again. Each kernel keeps its own record and the backup of NVIDIA's own modules;
# a module this script built is never taken for NVIDIA's.
modules_of() { (cd "$FX/root/lib/modules/$1/updates/dkms" && sha256sum nvidia.ko nvidia-modeset.ko nvidia-drm.ko nvidia-uvm.ko); }
stock_of() { sha256sum "$FX/root/var/lib/geforce-sriov/stock/$1/nvidia.ko" | cut -d' ' -f1; }
case_two_kernels() {
	umask 022
	fx_init "$FXROOT/two-kernels" elf
	if ! fx_elf_files; then
		say 'SKIP: no C compiler or linker for the ELF fixtures'
		return 0
	fi
	state=$FX/root/var/lib/geforce-sriov
	dkms_first=$(sha256sum "$FX/root/lib/modules/$first_kernel/updates/dkms/nvidia.ko" | cut -d' ' -f1)
	fx_exec --display --host-cuda --companion-source "$FX/companion" --nvkms-source "$FX/nvkms"
	check "two kernels: the first build installs" test "$rc" -eq 0
	first_record=$(cat "$state/driver-build")
	first_modules=$(modules_of "$first_kernel")
	check "two kernels: the first backup is NVIDIA's module" test "$(stock_of "$first_kernel")" = "$dkms_first"

	# The kernel update: DKMS builds NVIDIA's module for the new kernel, then rebuild --kernel.
	fx_next_kernel display
	dkms_next=$(sha256sum "$FX/root/lib/modules/$next_kernel/updates/dkms/nvidia.ko" | cut -d' ' -f1)
	fx_exec --retained --display --host-cuda
	check "two kernels: the build for the new kernel installs" test "$rc" -eq 0
	check "two kernels: the published record names the new kernel" test "$(record_field kernel)" = "$next_kernel"
	next_record=$(cat "$state/driver-build")
	next_modules=$(modules_of "$next_kernel")
	check "two kernels: the new kernel's backup is NVIDIA's module" test "$(stock_of "$next_kernel")" = "$dkms_next"
	check "two kernels: the first kernel's record is kept" test \
		"$(cat "$state/driver-builds/$first_kernel")" = "$first_record"
	check "two kernels: the first kernel's modules are untouched" test "$(modules_of "$first_kernel")" = "$first_modules"

	# A third kernel with no headers: the run refuses, says what to do for that kernel, and leaves
	# the state directory exactly as it was, the records and their places included.
	state_listing() { (cd "$state" && find . ! -name driver-step.log | sort && find . -type f ! -name driver-step.log -exec sha256sum {} + | sort); }
	listing_before=$(state_listing)
	kernel=6.3.0-gs-noheaders
	fx_exec --retained --display --host-cuda
	check "no headers: refused" test "$rc" -eq 3
	check "no headers: says what is missing" contains "$out" \
		"the headers of kernel 6.3.0-gs-noheaders are not installed: $FX/root/lib/modules/6.3.0-gs-noheaders/build/Makefile is missing"
	check "no headers: names the commands for that kernel" contains "$out" \
		'build it with `dkms install nvidia/580.159.01 -k 6.3.0-gs-noheaders`. Then run `sudo geforce-sriov rebuild --kernel 6.3.0-gs-noheaders`'
	check "no headers: the state directory is as it was" test "$(state_listing)" = "$listing_before"
	kernel=$next_kernel

	# The old kernel again. Its build is installed: nothing is built, and no backup is taken.
	# The fixture's built modules are the new kernel's, so a build here would not pass the ABI gate.
	fx_first_kernel
	fx_exec --retained --display --host-cuda
	check "two kernels, back on the first: exit 0" test "$rc" -eq 0
	check "two kernels, back on the first: nothing is built" contains "$out" "already prepared for $first_kernel"
	check "two kernels, back on the first: no build" not_contains "$out" "'make'"
	check "two kernels, back on the first: its record is read where it is kept" test \
		"$(cat "$state/driver-builds/$first_kernel")" = "$first_record"
	check "two kernels, back on the first: the published record is still the latest build's" test \
		"$(cat "$state/driver-build")" = "$next_record"
	check "two kernels, back on the first: the modules are untouched" test \
		"$(modules_of "$first_kernel")/$(modules_of "$next_kernel")" = "$first_modules/$next_modules"
	check "two kernels, back on the first: its backup is still NVIDIA's module" test "$(stock_of "$first_kernel")" = "$dkms_first"
	check "two kernels, back on the first: the other backup is still NVIDIA's module" test "$(stock_of "$next_kernel")" = "$dkms_next"
	check "two kernels: one record per kernel, no more" test \
		"$(ls "$state/driver-builds")" = "$first_kernel"
	# A copy under the published record's own kernel name is stale: the published record decides.
	sed 's/^module_sha256=.*/module_sha256=stale/' "$state/driver-build" >"$state/driver-builds/$next_kernel"
	kernel=$next_kernel
	kdir=$next_kernel
	fx_exec --retained --display --host-cuda
	check "stale copy: the published record decides" contains "$out" "already prepared for $next_kernel"
	check "stale copy: the modules are untouched" test "$(modules_of "$next_kernel")" = "$next_modules"
	rm -f "$state/driver-builds/$next_kernel"
	fx_first_kernel

	# The first kernel again, where its record no longer describes what is asked for: the record is
	# the one kept under its name, the build is made and published, the other kernel's record takes
	# its place under driver-builds, and the inputs the run was given are kept, as after any build.
	cp -a "$state" "$FX/state.before-change"
	cp -a "$FX/root/lib/modules" "$FX/modules.before-change"
	kernel=$first_kernel
	kdir=$first_kernel
	fx_elf_files
	cp -a "$FX/modules.before-change/$first_kernel/updates/dkms/." "$FX/root/lib/modules/$first_kernel/updates/dkms/"
	sed 's/^host_cuda=1$/host_cuda=0/' "$FX/state.before-change/driver-builds/$first_kernel" >"$state/driver-builds/$first_kernel"
	rm -rf "$(kept_dir)"
	fx_exec --display --host-cuda --companion-source "$FX/companion" --nvkms-source "$FX/nvkms"
	check "kept record no longer fits: the build installs" test "$rc" -eq 0
	check "kept record no longer fits: its record is published" test \
		"$(record_field kernel)/$(record_field host_cuda)" = "$first_kernel/1"
	check "kept record no longer fits: the other kernel's record is kept" test \
		"$(cat "$state/driver-builds/$next_kernel")" = "$next_record"
	check "kept record no longer fits: the old copy is gone" test ! -e "$state/driver-builds/$first_kernel"
	check "kept record no longer fits: the inputs are kept" test "$(kept_field companion_version)/$(kept_field nvkms_version)" = 580.159.03/580.159.03
	rm -rf "$state" "$FX/root/lib/modules"
	cp -a "$FX/state.before-change" "$state"
	cp -a "$FX/modules.before-change" "$FX/root/lib/modules"

	# The running kernel is the first one, and the published record names the other, as a build for a
	# kernel that was not running left it. The next run for the running kernel makes its record the
	# published one again, builds nothing, and keeps the other kernel's under driver-builds.
	printf '%s\n' "$first_kernel" >"$FX/running"
	kernel=$first_kernel
	kdir=$first_kernel
	fx_exec --retained --display --host-cuda
	check "published names another kernel: exit 0" test "$rc" -eq 0
	check "published names another kernel: nothing is built" contains "$out" "already prepared for $first_kernel"
	check "published names another kernel: the running kernel's record is published" test "$(cat "$state/driver-build")" = "$first_record"
	check "published names another kernel: the other record is kept" test "$(cat "$state/driver-builds/$next_kernel")" = "$next_record"
	check "published names another kernel: no copy of the running kernel's is left" test ! -e "$state/driver-builds/$first_kernel"
	check "published names another kernel: the modules are untouched" test \
		"$(modules_of "$first_kernel")/$(modules_of "$next_kernel")" = "$first_modules/$next_modules"
	# A build for the kernel that is not running leaves the published record alone and keeps its own under driver-builds.
	printf '%s\n' "$first_record" >"$state/driver-build"
	printf '%s\n' "$next_record" >"$state/driver-builds/$next_kernel"
	kernel=$next_kernel
	kdir=$next_kernel
	fx_elf_files
	cp -a "$FX/modules.before-change/$next_kernel/updates/dkms/." "$FX/root/lib/modules/$next_kernel/updates/dkms/"
	sed 's/^host_cuda=1$/host_cuda=0/' "$state/driver-builds/$next_kernel" >"$state/driver-builds/$next_kernel.new"
	mv "$state/driver-builds/$next_kernel.new" "$state/driver-builds/$next_kernel"
	fx_exec --retained --display --host-cuda --companion-source "$FX/companion" --nvkms-source "$FX/nvkms"
	check "build for a kernel that is not running: installs" test "$rc" -eq 0
	check "build for a kernel that is not running: it is built" contains "$out" "'make'"
	check "build for a kernel that is not running: the published record still names the running kernel" test \
		"$(cat "$state/driver-build")" = "$first_record"
	check "build for a kernel that is not running: its record is kept under its name" test \
		"$(sed -n 's/^kernel=//p;s/^host_cuda=/cuda=/p' "$state/driver-builds/$next_kernel" | tr '\n' ' ')" = "$next_kernel cuda=1 "
	check "build for a kernel that is not running: no other record is made" test \
		"$(ls "$state/driver-builds")" = "$next_kernel"
	rm -f "$FX/running"
	rm -rf "$state" "$FX/root/lib/modules"
	cp -a "$FX/state.before-change" "$state"
	cp -a "$FX/modules.before-change" "$FX/root/lib/modules"
	fx_first_kernel

	# A host where the first kernel's record was lost, as a build for another kernel left it before
	# records were kept per kernel. The installed module is recognized as this script's build by the
	# build kept for the kernel, and the backup of NVIDIA's module stays.
	cp -a "$state" "$FX/state.aside"
	cp -a "$FX/root/lib/modules" "$FX/modules.aside"
	rm -f "$state/driver-builds/$first_kernel"
	kernel=$first_kernel
	kdir=$first_kernel
	fx_elf_files
	# fx_elf_files put NVIDIA's module back; the host under test has this script's build installed.
	cp -a "$FX/modules.aside/$first_kernel/updates/dkms/." "$FX/root/lib/modules/$first_kernel/updates/dkms/"
	fx_exec --retained --display --host-cuda
	check "lost record: the build installs" test "$rc" -eq 0
	check "lost record: it is built" contains "$out" "'make'"
	check "lost record: the backup is still NVIDIA's module" test "$(stock_of "$first_kernel")" = "$dkms_first"
	check "lost record: the record says so" test "$(record_field stock_sha256)/$(record_field module_nvidia_previous)" = "$dkms_first/present"
	check "lost record: the published record is this kernel's again" test "$(record_field kernel)" = "$first_kernel"
	check "lost record: a module this script added has no backup" test \
		"$(record_field module_nvidia_uvm_previous)/$(record_field module_nvidia_uvm_backup_sha256)" = absent/none
	# And with no backup at all there is nothing to put back: refused before any change.
	rm -f "$state/driver-build" "$state/stock/$first_kernel/nvidia.ko"
	before=$(modules_of "$first_kernel")
	fx_exec --retained --display --host-cuda
	check "lost record and backup: refused" test "$rc" -eq 3
	check "lost record and backup: says so" contains "$out" \
		"nvidia.ko is a module geforce-sriov built for $first_kernel earlier, and $state/stock/$first_kernel holds no backup of NVIDIA's own module"
	check "lost record and backup: names the command" contains "$out" \
		"dkms install --force nvidia/580.159.01 -k $first_kernel"
	check "lost record and backup: nothing is installed" test "$(modules_of "$first_kernel")" = "$before"
	check "lost record and backup: no backup is made" test ! -e "$state/stock/$first_kernel/nvidia.ko"
	rm -rf "$state" "$FX/root/lib/modules"
	cp -a "$FX/state.aside" "$state"
	cp -a "$FX/modules.aside" "$FX/root/lib/modules"

	# uninstall runs --restore without --kernel: NVIDIA's own modules come back for both kernels.
	FX_EVERY_KERNEL=1
	fx_exec --restore
	FX_EVERY_KERNEL=
	check "two kernels, restore: exit 0" test "$rc" -eq 0
	for k in "$first_kernel" "$next_kernel"; do
		want=$dkms_first
		[ "$k" = "$first_kernel" ] || want=$dkms_next
		check "two kernels, restore: NVIDIA's module is back for $k" test \
			"$(sha256sum "$FX/root/lib/modules/$k/updates/dkms/nvidia.ko" | cut -d' ' -f1)" = "$want"
		for name in nvidia-modeset nvidia-drm nvidia-uvm; do
			check "two kernels, restore: $name is gone for $k" test ! -e "$FX/root/lib/modules/$k/updates/dkms/$name.ko"
		done
	done
	check "two kernels, restore: no record is left" test ! -e "$state/driver-build" -a ! -e "$state/driver-builds"
	check "two kernels, restore: no backup is left" test ! -e "$state/stock"
	check "two kernels, restore: the plugin link is back at NVIDIA's plugin" test \
		"$(readlink "$FX/root/usr/lib/x86_64-linux-gnu/libnvidia-vgpu.so")" = libnvidia-vgpu.so.580.159.01
	fx_first_kernel
}

FXROOT=$(mktemp -d "${TMPDIR:-/tmp}/gs-driver-fixtures.XXXXXX")
trap 'rm -rf "$FXROOT"' EXIT HUP INT TERM
# GS_CASES="plain display ..." runs only those cases (names without the case_ prefix), in that
# order; `make check` splits the cases into shards that way, see CASE_SHARD_<n> in the Makefile.
# Every case starts with fx_init in its own directory under FXROOT; the list is every case_<name>() in this file.
ALL_CASES=$(sed -n 's/^case_\([a-z0-9_]*\)() {$/\1/p' "$0")
if [ "${1:-}" = --list ]; then
	printf '%s\n' $ALL_CASES
	exit 0
fi
for c in ${GS_CASES:-$ALL_CASES}; do
	if [ -n "${GS_CASE_TIMES:-}" ]; then
		t0=$(date +%s)
		"case_$c"
		printf '%s %ss\n' "$c" "$(($(date +%s) - t0))" >&2
	else
		"case_$c"
	fi
done
say "driver fixtures: $passed passed, $failed failed"
[ "$failed" -eq 0 ]
