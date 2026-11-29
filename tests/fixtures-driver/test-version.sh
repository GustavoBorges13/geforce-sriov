#!/bin/sh
# SPDX-License-Identifier: MIT
# Offline version-policy checks. Every package, source tree and patch result
# here is synthetic; no NVIDIA file, kernel module or device is involved.
set -eu
here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
lib=$here/../../scripts/gs-driver-version.sh
[ -f "$lib" ] || { printf '%s\n' "missing library: $lib" >&2; exit 1; }
# shellcheck source=../../scripts/gs-driver-version.sh
. "$lib"
# The CLI's one VF limit, as make writes it from include/gs_devices.h; the fake patcher below holds it as the real one does.
# shellcheck source=../../scripts/gs-driver-limits.sh
. "$here/../../scripts/gs-driver-limits.sh"
export GS_VFS_MAX
host_sha=$(printf '%064d' 1)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
mkdir "$tmp/work" "$tmp/bin"
failures=0
check() {
    if "$@"; then return 0; fi
    printf 'FAIL: %s\n' "$*" >&2
    failures=$((failures + 1))
}
check_named() {
    name=$1
    shift
    if "$@"; then return 0; fi
    printf 'FAIL: %s\n' "$name" >&2
    failures=$((failures + 1))
}
expect_rc3() {
    rc=0
    "$@" >"$tmp/out" 2>"$tmp/err" || rc=$?
    check test "$rc" -eq 3
}
has_line() { grep -qx -- "$1" "$2"; }
lacks_line() { ! grep -qx -- "$1" "$2"; }
has_text() { grep -q -- "$1" "$2"; }
lacks_text() { ! grep -q -- "$1" "$2"; }

# A synthetic package: manifest version, Kbuild version, conftest kind flag.
make_pkg() {
    dir=$1 version=$2 kind=$3
    mkdir -p "$dir/kernel"
    printf 'NVIDIA Accelerated Graphics Driver for Linux-x86_64\n%s\n \nnvidia nvidia-vgpu-vfio\n' \
        "$version" >"$dir/.manifest"
    printf 'ccflags-y += -D__KERNEL__ -DMODULE -DNVRM\nccflags-y += -DNV_VERSION_STRING=\\"%s\\"\n' \
        "$version" >"$dir/kernel/Kbuild"
    {
        printf '#!/bin/sh\n# synthetic conftest\n'
        case $kind in
            host) printf 'VGX_KVM_BUILD=1\n' ;;
            grid-guest) printf 'GRID_BUILD=1\n' ;;
            consumer) printf '# GRID_BUILD parameter defined only for GRID builds\nGRID_BUILD_CSP=\n' ;;
        esac
    } >"$dir/kernel/conftest.sh"
}

# A synthetic .run: only the documented --extract-only interface, no installer.
make_run() {
    run=$1 src=$2
    {
        # shellcheck disable=SC2016
        printf '#!/bin/sh\nset -eu\n[ "$#" -eq 1 ] && [ "$1" = --extract-only ] || exit 2\n'
        printf 'cp -a %s ./package\n' "'$src'"
    } >"$run"
    chmod +x "$run"
}

make_pkg "$tmp/host" 580.159.01 host
make_pkg "$tmp/grid" 580.159.03 grid-guest
make_pkg "$tmp/consumer" 580.159.03 consumer
make_run "$tmp/host.run" "$tmp/host"
mkdir -p "$tmp/public-src"
printf 'NVIDIA_VERSION = 580.159.03\nNVIDIA_NVID_VERSION = 580.159.03\n' >"$tmp/public-src/version.mk"
mkdir -p "$tmp/tar/open-gpu-kernel-modules-580.159.03"
cp "$tmp/public-src/version.mk" "$tmp/tar/open-gpu-kernel-modules-580.159.03/version.mk"
tar -cf "$tmp/public.tar" -C "$tmp/tar" open-gpu-kernel-modules-580.159.03

# 1. Identity detection from metadata, not the file name.
identity() { gs_detect_identity "$@" >"$tmp/out" 2>"$tmp/err"; }

identity host "$tmp/host" "$tmp/work"
check has_line 'version=580.159.01' "$tmp/out"
check has_line 'kind=host' "$tmp/out"
identity host "$tmp/host.run" "$tmp/work"
check has_line 'version=580.159.01' "$tmp/out"
check has_line 'kind=host' "$tmp/out"
identity second "$tmp/grid" "$tmp/work"
check has_line 'version=580.159.03' "$tmp/out"
check has_line 'kind=grid-guest' "$tmp/out"
identity second "$tmp/consumer" "$tmp/work"
check has_line 'kind=consumer' "$tmp/out"
identity public "$tmp/public.tar" "$tmp/work"
check has_line 'version=580.159.03' "$tmp/out"
check has_line 'kind=public' "$tmp/out"
identity public "$tmp/public-src" "$tmp/work"
check has_line 'version=580.159.03' "$tmp/out"
check test -z "$(ls -A "$tmp/work")"

# 1b. Refusals: contradictory, missing, wrong role, unreadable, bad kind flags.
mkdir -p "$tmp/bad-version/kernel"
cp "$tmp/host/.manifest" "$tmp/bad-version/.manifest"
printf 'ccflags-y += -DNV_VERSION_STRING=\\"580.159.02\\"\n' >"$tmp/bad-version/kernel/Kbuild"
cp "$tmp/host/kernel/conftest.sh" "$tmp/bad-version/kernel/conftest.sh"
expect_rc3 gs_detect_identity host "$tmp/bad-version" "$tmp/work"
check has_text 'contradictory' "$tmp/err"
mkdir -p "$tmp/no-version/kernel"
cp "$tmp/host/kernel/conftest.sh" "$tmp/no-version/kernel/conftest.sh"
expect_rc3 gs_detect_identity host "$tmp/no-version" "$tmp/work"
check has_text 'missing or contradictory' "$tmp/err"
expect_rc3 gs_detect_identity host "$tmp/grid" "$tmp/work"
check has_text 'grid-guest' "$tmp/err"
expect_rc3 gs_detect_identity second "$tmp/host" "$tmp/work"
expect_rc3 gs_detect_identity host "$tmp/absent" "$tmp/work"
expect_rc3 gs_detect_identity other "$tmp/host" "$tmp/work"
mkdir -p "$tmp/two-kinds/kernel"
cp "$tmp/host/.manifest" "$tmp/two-kinds/.manifest"
cp "$tmp/host/kernel/Kbuild" "$tmp/two-kinds/kernel/Kbuild"
printf 'VGX_KVM_BUILD=1\nGRID_BUILD=1\n' >"$tmp/two-kinds/kernel/conftest.sh"
expect_rc3 gs_detect_identity host "$tmp/two-kinds" "$tmp/work"
check has_text 'contradictory package kind' "$tmp/err"
printf '#!/bin/sh\nexit 1\n' >"$tmp/broken.run"
expect_rc3 gs_detect_identity host "$tmp/broken.run" "$tmp/work"
check has_text 'extraction failed' "$tmp/err"
expect_rc3 gs_detect_identity public "$tmp/host" "$tmp/work"
check has_text 'binary package' "$tmp/err"

# 2. Admission is by major release only: every build of the admitted major is admitted, and any other major is
# refused with its own major named and the family that is built. No build is listed anywhere.
check test "$GS_ADMITTED_MAJOR" = 580
for version in 580.65.05 580.105.06 580.126.08 580.159.01 580.159.04 580.178.05 580.196.09 580.999.1; do
    check_named "580.x is admitted: $version" gs_host_family "$version"
done
expect_rc3 gs_host_family 575.57.08
check has_text 'the host driver 575.57.08 belongs to the R575 family' "$tmp/err"
check has_text 'builds for the R580 family only' "$tmp/err"
check lacks_text 'confirmed' "$tmp/err"
expect_rc3 gs_host_family 590.44.01
check has_text 'R590 family' "$tmp/err"
expect_rc3 gs_host_family ''
expect_rc3 gs_host_family 580.1.1.x
expect_rc3 gs_host_family

# 2a. A package of any digest and any file name is run to extract it, after one plain notice that says so; the
# version it declares, never its name, is what counts.
printf 'not the package\n' >"$tmp/any.run"
gs_package_notice "$tmp/any.run" "$tmp/shown.run" 2>"$tmp/err"
check test "$(grep -c . "$tmp/err")" -eq 1
check has_text 'Notice: .*shown.run is a shell script and is run to extract it' "$tmp/err"
check lacks_text 'SHA-256' "$tmp/err"
make_pkg "$tmp/other-host" 580.65.05 host
make_run "$tmp/NVIDIA-Linux-x86_64-999.9.9-vgpu-kvm.run" "$tmp/other-host"
identity host "$tmp/NVIDIA-Linux-x86_64-999.9.9-vgpu-kvm.run" "$tmp/work"
check has_line 'version=580.65.05' "$tmp/out"
check has_text 'is a shell script and is run to extract it' "$tmp/err"

# 3. Preflight against a fake patcher that follows the tool contract: every verb reports revision, patched,
# input_sha256, output_sha256, file_offset and, where it has them, function and function_offset.
cat >"$tmp/bin/geforce-sriov-patch" <<'EOF'
#!/bin/sh
set -eu
family=$1
# ada inspect FILE --row NAME: FAKE_PLUGIN_PATCHED=1 says the plugin carries every plugin row.
if [ "$family" = ada ] && [ "${2:-}" = inspect ]; then
    [ "$#" -eq 5 ] && [ "$4" = --row ] || exit 2
    printf 'revision=%s\npatched=%s\n' "$5" "${FAKE_PLUGIN_PATCHED:-0}"
    exit 0
fi
[ "$#" -ge 3 ] || exit 2
queue=${FAKE_QUEUE:?}
line=$(sed -n '1p' "$queue")
tail -n +2 "$queue" >"$queue.next"
mv "$queue.next" "$queue"
rev=${line%% *}
case $line in
    *' '*) rest=${line#* } ;;
    *) rest= ;;
esac
case $family in
    apply) sub=apply ;;
    ada) sub=$2; shift ;;
    *) exit 2 ;;
esac
[ "$sub" = apply ] || exit 2
# A Blackwell row names itself and its count: --row NAME --vf-count N (1 to GS_VFS_MAX, as the real patcher holds it).
if [ "$#" -eq 7 ] && [ "$4" = --row ] && [ "$6" = --vf-count ]; then
    [ "$5" = "$rev" ] && [ "$7" -ge 1 ] && [ "$7" -le "${GS_VFS_MAX:?}" ] || exit 2
    set -- "$1" "$2" "$3"
fi
# A plugin row, the ada-slot row, the display-idx39 row or the type-table row is named: --row NAME, and only those come this way.
named=0
if [ "$#" -eq 5 ] && [ "$4" = --row ]; then
    case $rev in ada-slot|display-idx39|plugin-gr-caps|type-table-accept) [ "$5" = "$rev" ] || exit 2 ;; *) exit 2 ;; esac
    named=1
    set -- "$1" "$2" "$3"
fi
case $rev in plugin-*|ada-slot|display-idx39) [ "$named" -eq 1 ] || exit 2 ;; esac
[ "$#" -eq 3 ] || exit 2
case $rev in
    scheduler) [ "$family" = apply ] || exit 2 ;;
    *) [ "$family" = ada ] || exit 2 ;;
esac
emit() {
    cp "$2" "$3"
    in_hash=$(sha256sum -- "$2" | cut -d ' ' -f 1)
    out_hash=$(sha256sum -- "$3" | cut -d ' ' -f 1)
    printf 'revision=%s\npatched=1\ninput_sha256=%s\noutput_sha256=%s\nfunction=fake\nfunction_offset=0x0\nfile_offset=0x0\n' \
        "$rev" "$in_hash" "$out_hash"
}
[ -n "$rest" ] || { emit "$@"; exit 0; }
case $rest in
    fail*) printf '%s\n' "${rest#fail }" >&2; exit 3 ;;
    exit*) exit "${rest#exit }" ;;
    badhash*)
        cp "$2" "$3"
        printf 'revision=%s\npatched=1\ninput_sha256=%s\noutput_sha256=%s\n' "$rev" \
            0000000000000000000000000000000000000000000000000000000000000000 \
            "$(sha256sum -- "$3" | cut -d ' ' -f 1)"
        exit 0 ;;
    *) exit 2 ;;
esac
EOF
chmod +x "$tmp/bin/geforce-sriov-patch"
patcher=$tmp/bin/geforce-sriov-patch
object=$tmp/host/kernel/nv-kernel.o_binary
plugin=$tmp/libnvidia-vgpu.so.580.159.01
printf 'synthetic host object\n' >"$object"
printf 'synthetic plugin\n' >"$plugin"
object_before=$(gs_sha256 "$object")
plugin_before=$(gs_sha256 "$plugin")

# 3a. Every required revision of a host without an Ada card, display off: one block per revision and nothing else
# (no state line). No Ada row and no plugin row is run.
export FAKE_QUEUE="$tmp/queue"
cat >"$FAKE_QUEUE" <<'EOF'
scheduler
module-gate
vf-count
EOF
gs_preflight "$patcher" "$object" "$plugin" "$tmp/work" >"$tmp/out" 2>"$tmp/err"
for stage in scheduler module-gate vf-count; do
    check has_line "stage=$stage" "$tmp/out"
done
check test "$(grep -c '^stage=' "$tmp/out")" -eq 3
check lacks_line 'stage=ada-slot' "$tmp/out"
check lacks_line 'stage=plugin-gr-caps' "$tmp/out"
check lacks_text 'preflight_state\|admission\|^state=' "$tmp/out"
check test ! -s "$tmp/err"
check test "$(gs_sha256 "$object")" = "$object_before"
check test "$(gs_sha256 "$plugin")" = "$plugin_before"
check test -z "$(ls -A "$tmp/work")"

# 3b. An Ada card selected runs the ada-slot row after vf-count, by name, and not the ada-placement row; with host use the
# ada-placement row runs first and ada-slot onto its output. Detects a preflight that checks another chain than the build makes.
cat >"$FAKE_QUEUE" <<'EOF'
scheduler
module-gate
vf-count
ada-slot
EOF
gs_preflight "$patcher" "$object" "$plugin" "$tmp/work" 1 0 >"$tmp/out" 2>"$tmp/err"
check test "$(grep '^stage=' "$tmp/out" | tr '\n' ' ')" = 'stage=scheduler stage=module-gate stage=vf-count stage=ada-slot '
check test ! -s "$tmp/err"
check test -z "$(ls -A "$tmp/work")"
cat >"$FAKE_QUEUE" <<'EOF'
scheduler
module-gate
vf-count
ada-placement
ada-slot
EOF
gs_preflight "$patcher" "$object" "$plugin" "$tmp/work" 1 1 >"$tmp/out" 2>"$tmp/err"
check test "$(grep '^stage=' "$tmp/out" | sed -n '3,5p' | tr '\n' ' ')" = 'stage=vf-count stage=ada-placement stage=ada-slot '
check test "$(grep -c '^stage=' "$tmp/out")" -eq 5
check test ! -s "$tmp/err"
# Without an Ada card, and with no flag given, neither Ada row is run.
cat >"$FAKE_QUEUE" <<'EOF'
scheduler
module-gate
vf-count
EOF
gs_preflight "$patcher" "$object" "$plugin" "$tmp/work" 0 >"$tmp/out" 2>"$tmp/err"
check test "$(grep -c '^stage=' "$tmp/out")" -eq 3
check lacks_line 'stage=ada-slot' "$tmp/out"
check lacks_line 'stage=ada-placement' "$tmp/out"
cat >"$FAKE_QUEUE" <<'EOF'
scheduler
module-gate
vf-count
EOF
gs_preflight "$patcher" "$object" "$plugin" "$tmp/work" >"$tmp/out" 2>"$tmp/err"
check lacks_line 'stage=ada-placement' "$tmp/out"
check lacks_line 'stage=ada-slot' "$tmp/out"
# A flag that is not one, or host use without an Ada card, is refused before any revision.
expect_rc3 gs_preflight "$patcher" "$object" "$plugin" "$tmp/work" middle
expect_rc3 gs_preflight "$patcher" "$object" "$plugin" "$tmp/work" 2 0
expect_rc3 gs_preflight "$patcher" "$object" "$plugin" "$tmp/work" 1 2
expect_rc3 gs_preflight "$patcher" "$object" "$plugin" "$tmp/work" 0 1
check has_text 'invalid Ada flags' "$tmp/err"
# The Blackwell rows come after the Ada rows, the type-table rows after them.
cat >"$FAKE_QUEUE" <<'EOF'
scheduler
module-gate
vf-count
ada-slot
blackwell-vf-count-1
blackwell-vf-count-2
type-table-accept
EOF
gs_preflight "$patcher" "$object" "$plugin" "$tmp/work" 1 0 2 type-table-accept >"$tmp/out" 2>"$tmp/err"
check test "$(grep '^stage=' "$tmp/out" | sed -n '4,7p' | tr '\n' ' ')" = \
    'stage=ada-slot stage=blackwell-vf-count-1 stage=blackwell-vf-count-2 stage=type-table-accept '
# A Blackwell count above 4 (4 is the default, not a cap: up to what the card holds, GS_VFS_MAX at most) reaches the two Blackwell rows; the patcher holds the range.
for count in 5 "$GS_VFS_MAX"; do
    cat >"$FAKE_QUEUE" <<'EOF'
scheduler
module-gate
vf-count
blackwell-vf-count-1
blackwell-vf-count-2
EOF
    gs_preflight "$patcher" "$object" "$plugin" "$tmp/work" 0 0 "$count" >"$tmp/out" 2>"$tmp/err"
    check test "$(grep -c '^stage=blackwell-vf-count-' "$tmp/out")" -eq 2
    check lacks_line 'stage=plugin-gr-caps' "$tmp/out"
done
expect_rc3 gs_preflight "$patcher" "$object" "$plugin" "$tmp/work" 0 0 05
# One past the limit: the patcher refuses it, and the preflight stops.
cat >"$FAKE_QUEUE" <<'EOF'
scheduler
module-gate
vf-count
blackwell-vf-count-1
EOF
expect_rc3 gs_preflight "$patcher" "$object" "$plugin" "$tmp/work" 0 0 "$((GS_VFS_MAX + 1))"
# A type-table row that is not a name is refused before any revision.
expect_rc3 gs_preflight "$patcher" "$object" "$plugin" "$tmp/work" 1 0 0 'bad/row'

# 3d. With --gr-caps the plugin row plugin-gr-caps runs last; a plugin that reports patched=1 has no plugin row left to apply.
cat >"$FAKE_QUEUE" <<'EOF'
scheduler
module-gate
vf-count
plugin-gr-caps
EOF
gs_preflight "$patcher" "$object" "$plugin" "$tmp/work" 0 0 0 '' 1 >"$tmp/out" 2>"$tmp/err"
check test "$(grep '^stage=' "$tmp/out" | sed -n '$p')" = 'stage=plugin-gr-caps'
cat >"$FAKE_QUEUE" <<'EOF'
scheduler
module-gate
vf-count
ada-slot
EOF
FAKE_PLUGIN_PATCHED=1
export FAKE_PLUGIN_PATCHED
gs_preflight "$patcher" "$object" "$plugin" "$tmp/work" 1 0 0 '' 1 >"$tmp/out" 2>"$tmp/err"
unset FAKE_PLUGIN_PATCHED
check test "$(grep -c '^stage=' "$tmp/out")" -eq 4
check lacks_line 'stage=plugin-gr-caps' "$tmp/out"
expect_rc3 gs_preflight "$patcher" "$object" "$plugin" "$tmp/work" 0 0 0 '' 2

# 3d'. With the display-idx39 flag its row runs by name after the type-table rows and before the plugin row; without it, never.
cat >"$FAKE_QUEUE" <<'EOF'
scheduler
module-gate
vf-count
type-table-accept
display-idx39
plugin-gr-caps
EOF
gs_preflight "$patcher" "$object" "$plugin" "$tmp/work" 0 0 0 type-table-accept 1 1 >"$tmp/out" 2>"$tmp/err"
check test "$(grep '^stage=' "$tmp/out" | sed -n '4,6p' | tr '\n' ' ')" = \
    'stage=type-table-accept stage=display-idx39 stage=plugin-gr-caps '
check test ! -s "$tmp/err"
cat >"$FAKE_QUEUE" <<'EOF'
scheduler
module-gate
vf-count
EOF
gs_preflight "$patcher" "$object" "$plugin" "$tmp/work" 0 0 0 '' 0 0 >"$tmp/out" 2>"$tmp/err"
check lacks_line 'stage=display-idx39' "$tmp/out"
expect_rc3 gs_preflight "$patcher" "$object" "$plugin" "$tmp/work" 0 0 0 '' 0 2
check has_text 'invalid gr-caps or display-idx39 flag' "$tmp/err"
expect_rc3 gs_preflight "$patcher" "$object" "$plugin" "$tmp/work" 0 0 0 '' 0 0 extra

# 3e. A revision whose site is not found refuses everything and prints the patch tool's own reason; the
# revisions that do not depend on it still run.
cat >"$FAKE_QUEUE" <<'EOF'
scheduler
module-gate
vf-count fail window: the code window of vf-count was not found in .text
plugin-gr-caps
EOF
rc=0
gs_preflight "$patcher" "$object" "$plugin" "$tmp/work" 1 0 0 '' 1 >"$tmp/out" 2>"$tmp/err" || rc=$?
check test "$rc" -eq 3
check has_text 'preflight vf-count: window: the code window of vf-count was not found in .text' "$tmp/err"
check has_text 'preflight ada-slot: skipped after vf-count failed' "$tmp/err"
check lacks_line 'stage=vf-count' "$tmp/out"
check has_line 'stage=plugin-gr-caps' "$tmp/out"
check test -z "$(ls -A "$tmp/work")"

# 3f. Any nonzero exit, not only 3, refuses the attempt.
cat >"$FAKE_QUEUE" <<'EOF'
scheduler
module-gate
vf-count
ada-slot exit 1
EOF
rc=0
gs_preflight "$patcher" "$object" "$plugin" "$tmp/work" 1 0 >"$tmp/out" 2>"$tmp/err" || rc=$?
check test "$rc" -eq 3
check has_text 'anchor ada-slot: patch command failed with exit 1' "$tmp/err"

# 3g. A result that contradicts the actual digests refuses the attempt.
cat >"$FAKE_QUEUE" <<'EOF'
scheduler
module-gate
vf-count badhash
EOF
rc=0
gs_preflight "$patcher" "$object" "$plugin" "$tmp/work" >"$tmp/out" 2>"$tmp/err" || rc=$?
check test "$rc" -eq 3
check has_text 'anchor vf-count.contract' "$tmp/err"

# 3h. Unusable inputs refuse before running the patcher.
expect_rc3 gs_preflight "$tmp/bin/absent" "$object" "$plugin" "$tmp/work"
expect_rc3 gs_preflight "$patcher" "$tmp/absent" "$plugin" "$tmp/work"
expect_rc3 gs_preflight "$patcher" "$object" "$plugin" "$tmp/absent-work"

# 4. The build record carries the versions and digests of its inputs and states no verdict about the version.
gs_version_fields 580.159.01 none none 0 0 "$host_sha" none none >"$tmp/fields"
gs_record_module nvidia 580.159.01 "$host_sha" >>"$tmp/fields"
gs_record_module nvidia-vgpu-vfio 580.159.01 "$host_sha" >>"$tmp/fields"
gs_record_emit <"$tmp/fields" >"$tmp/record"
check has_line 'driver_version=580.159.01' "$tmp/record"
check has_line "driver_version_policy=$GS_VERSION_POLICY" "$tmp/record"
check has_line "host_sha256=$host_sha" "$tmp/record"
check has_line 'second_sha256=none' "$tmp/record"
check has_line 'public_sha256=none' "$tmp/record"
check has_line 'display=0' "$tmp/record"
check has_line 'host_cuda=0' "$tmp/record"
check lacks_text 'confirm' "$tmp/record"
check lacks_text 'evidence' "$tmp/record"
check has_line 'module_nvidia_stamp=580.159.01' "$tmp/record"
check has_line "module_nvidia_vgpu_vfio_sha256=$host_sha" "$tmp/record"
gs_record_read "$tmp/record" >"$tmp/out"
check has_line 'record_state=recorded' "$tmp/out"

# Any 580.x version records the same way, with the versions of its second package and public source.
gs_version_fields 580.65.05 580.65.07 580.65.07 1 1 "$host_sha" "$host_sha" none >"$tmp/fields"
gs_record_emit <"$tmp/fields" >"$tmp/record-other"
check has_line 'driver_version=580.65.05' "$tmp/record-other"
check has_line 'driver_second_version=580.65.07' "$tmp/record-other"
check has_line 'driver_public_version=580.65.07' "$tmp/record-other"
check lacks_text 'confirm' "$tmp/record-other"
gs_record_read "$tmp/record-other" >"$tmp/out"
check has_line 'record_state=recorded' "$tmp/out"
expect_rc3 gs_version_fields 580.65.05 none none 1 "$host_sha" none none
expect_rc3 gs_version_fields '' none none 0 0 none none none
expect_rc3 gs_version_fields 580.65.05 none none 2 0 none none none

# 4a. The display record keeps the public version and no public digest.
gs_version_fields 580.159.01 580.159.03 580.159.03 1 0 "$host_sha" "$host_sha" none >"$tmp/fields"
gs_record_emit <"$tmp/fields" >"$tmp/record-display"
check has_line 'driver_second_version=580.159.03' "$tmp/record-display"
check has_line 'driver_public_version=580.159.03' "$tmp/record-display"
check has_line 'public_sha256=none' "$tmp/record-display"
check has_line "second_sha256=$host_sha" "$tmp/record-display"
check has_line 'display=1' "$tmp/record-display"
check has_line 'host_cuda=0' "$tmp/record-display"
gs_record_read "$tmp/record-display" >"$tmp/out"
check has_line 'record_state=recorded' "$tmp/out"

printf 'kernel=7.0.14-16-pve\nmodule_sha256=5efecf2946e318419bdc52af608641ce93a3b66626865f7f9a3763b3bc1b86b2\nmodule_build_id=9271bc1b91b68522421eac69b71429744e53079f\nstock_sha256=5ad2b281ba7a63768bc3c98857475f52a4de2ce7941c0e18db365f15682259fb\n' >"$tmp/old-record"
gs_record_read "$tmp/old-record" >"$tmp/out"
check has_line 'record_state=not-recorded' "$tmp/out"
check has_line 'kernel=7.0.14-16-pve' "$tmp/out"
check has_line 'module_build_id=9271bc1b91b68522421eac69b71429744e53079f' "$tmp/out"
check test "$(gs_record_emit <"$tmp/old-record")" = "$(cat "$tmp/old-record")"
expect_rc3 gs_record_read "$tmp/absent-record"

# 4b. Record validation rejects duplicates, malformed lines and CR.
printf 'kernel=a\nkernel=b\n' >"$tmp/dup"
rc=0
gs_record_emit <"$tmp/dup" >"$tmp/out" 2>"$tmp/err" || rc=$?
check test "$rc" -eq 3
printf 'Kernel=a\n' >"$tmp/malformed"
rc=0
gs_record_emit <"$tmp/malformed" >"$tmp/out" 2>"$tmp/err" || rc=$?
check test "$rc" -eq 3
printf 'kernel=a\r\n' >"$tmp/cr"
rc=0
gs_record_emit <"$tmp/cr" >"$tmp/out" 2>"$tmp/err" || rc=$?
check test "$rc" -eq 3
printf 'no separator\n' >"$tmp/nosep"
rc=0
gs_record_emit <"$tmp/nosep" >"$tmp/out" 2>"$tmp/err" || rc=$?
check test "$rc" -eq 3

# 5. The version a tree declares comes from its manifest and its Kbuild; nothing is looked up.
check test "$(gs_source_version "$tmp/host")" = 580.159.01
check test "$(gs_source_version "$tmp/host/kernel")" = 580.159.01
check test "$(gs_source_version "$tmp/other-host")" = 580.65.05
expect_rc3 gs_source_version "$tmp/no-version"
expect_rc3 gs_source_version "$tmp/absent"

if [ "$failures" -ne 0 ]; then
    printf '%s version-policy check(s) failed\n' "$failures" >&2
    exit 1
fi
printf '%s\n' 'offline version-policy checks passed'
