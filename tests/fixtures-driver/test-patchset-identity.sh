#!/bin/sh
# SPDX-License-Identifier: MIT
# The patch-set digest of the driver step (gs_patchset_hash in scripts/geforce-sriov-driver.sh) over a patcher built by make:
# the same sources built in two other folders, one of them reached through a symlink, give the same patcher and the same digest,
# so a same-version update from a new folder does not rebuild NVIDIA's modules. A real change of the patcher's source,
# or of a patch file, gives another digest. Builds only the patcher, in copies of the tree; nothing is installed.
set -eu
here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
top=$(CDPATH='' cd -- "$here/../.." && pwd)
command -v "${CC:-cc}" >/dev/null 2>&1 || { printf 'test-patchset-identity: SKIP: no C compiler\n'; exit 0; }
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
real_tmp=$(CDPATH='' cd -P -- "$tmp" && pwd)
failures=0
checks=0
check() {
    name=$1
    shift
    checks=$((checks + 1))
    if "$@"; then return 0; fi
    printf 'FAIL: %s\n' "$name" >&2
    failures=$((failures + 1))
}

# The functions of the driver step that make the digest, taken from the script itself, so the test follows any change to them.
fns=$tmp/patchset-fns.sh
sed -n -e '/^sha() {/p' -e '/^find_patch_dir() {$/,/^}$/p' -e '/^gs_patchset_hash() {$/,/^}$/p' "$top/scripts/geforce-sriov-driver.sh" >"$fns"
check "the digest functions are found in the driver step" test "$(grep -c '^[a-z_]*() {' "$fns")" -eq 3
# shellcheck source=/dev/null
. "$fns"

# A copy of what building the patcher needs: the top Makefile and the folders it reads for that target.
copy_tree() {
    mkdir -p "$1"
    for d in Makefile driver include scripts guest-tools/iso.sha256 driver-patches; do
        mkdir -p "$1/$(dirname -- "$d")"
        cp -R "$top/$d" "$1/$d"
    done
    rm -f "$1/driver/geforce-sriov-patch"
}
build() {
    ( cd "$1" && ${MAKE:-make} --no-print-directory -s driver/geforce-sriov-patch ) >"$tmp/build.log" 2>&1 ||
        { cat "$tmp/build.log" >&2; return 1; }
}
# The inputs of the sourced gs_patchset_hash: where find_patch_dir looks, the patcher, the type-table rows (TT_ROWS; none by
# default) and the gr-caps flag (GR; 0 by default).
# shellcheck disable=SC2034
digest() {
    libdir=$1/scripts
    patcher=$1/driver/geforce-sriov-patch
    GS_DRIVER_PATCH_DIR=$1/driver-patches
    type_table_rows=${TT_ROWS:-}
    gr_caps=${GR:-0}
    gs_patchset_hash
}

copy_tree "$tmp/first-folder/geforce-sriov-0.5.0"
copy_tree "$tmp/another/much/longer/folder/geforce-sriov-0.5.0"
ln -s "$tmp/another/much/longer/folder" "$tmp/via-link"
a=$tmp/first-folder/geforce-sriov-0.5.0
b=$tmp/via-link/geforce-sriov-0.5.0
check "the patcher builds in the first folder" build "$a"
# The second build runs from the folder as reached through the symlink: the compiler then names it by that path.
check "the patcher builds in a folder reached through a symlink" sh -c "cd '$b' && PWD='$b' ${MAKE:-make} --no-print-directory -s driver/geforce-sriov-patch >'$tmp/build.log' 2>&1"
check "the same sources in two folders give the same patcher" cmp -s "$a/driver/geforce-sriov-patch" "$b/driver/geforce-sriov-patch"
check "the patcher names neither build folder" sh -c "! grep -a -q -e '$tmp' -e '$real_tmp' '$a/driver/geforce-sriov-patch' '$b/driver/geforce-sriov-patch'"
da=$(digest "$a")
db=$(digest "$b")
check "the same sources in two folders give the same patch-set digest" test -n "$da" -a "$da" = "$db"
# The type-table rows are part of the identity: a change is a build again, and back gives the first digest.
check "a type-table row gives another patch-set digest" test "$(TT_ROWS=type-table-accept digest "$a")" != "$da"
check "no type-table row again gives the first digest" test "$(TT_ROWS='' digest "$a")" = "$da"
# The plugin row plugin-gr-caps is part of the identity too.
check "gr_caps=1 gives another patch-set digest" test "$(GR=1 digest "$a")" != "$da"
check "gr_caps=0 again gives the first digest" test "$(GR=0 digest "$a")" = "$da"

# A real change of the patcher's code: another patcher and another digest.
printf '\nconst char gs_patchset_identity_probe[] = "changed";\n' >>"$b/driver/main.c"
check "the patcher builds after a source change" build "$b"
check "a source change gives another patcher" sh -c "! cmp -s '$a/driver/geforce-sriov-patch' '$b/driver/geforce-sriov-patch'"
check "a source change gives another patch-set digest" test "$(digest "$b")" != "$da"

# A changed patch file with the same patcher: another digest.
copy_tree "$tmp/third/geforce-sriov-0.5.0"
c=$tmp/third/geforce-sriov-0.5.0
cp "$a/driver/geforce-sriov-patch" "$c/driver/geforce-sriov-patch"
check "an unchanged copy gives the same digest" test "$(digest "$c")" = "$da"
printf '\n' >>"$c/driver-patches/client-accept.patch"
check "a changed patch file gives another patch-set digest" test "$(digest "$c")" != "$da"

printf 'test-patchset-identity: %d checks, %d failures\n' "$checks" "$failures"
[ "$failures" -eq 0 ]
