#!/bin/sh
# SPDX-License-Identifier: MIT
# The shipped Linux guest tools (driver-files.sh, driver-file.sh, pattern_apply.py and the library rows of
# driver-rows.tsv) on the real 580.159.03 libraries: copies of the 64-bit and the 32-bit libcuda and libnvidia-opencl
# in two temp folders, found through a stand-in ldconfig as the loader lists them. apply must write the files tested
# in a guest (sha256 below), a second apply changes nothing, and revert gives back the originals byte for byte.
# GS_REAL_580=<folder with libcuda.so.580.159.03, libnvidia-opencl.so.580.159.03 and 32/ with the same two>; the files
# are not in the repository, so without it the test is skipped.
set -u
here=$(CDPATH="" cd -- "$(dirname -- "$0")" && pwd)
g=$here/../../guest-tools
ver=580.159.03
r=${GS_REAL_580:-}
for f in libcuda libnvidia-opencl 32/libcuda 32/libnvidia-opencl; do
	[ -n "$r" ] && [ -f "$r/$f.so.$ver" ] || { echo "linux real libraries: skipped, set GS_REAL_580 to the folder of the real $ver libraries"; exit 0; }
done
t=$(mktemp -d) || exit 1
trap 'rm -rf "$t"' EXIT INT TERM
fail=0
ok() { echo "ok   $1"; }
bad() { echo "FAIL $1"; fail=1; }
sum() { sha256sum "$1" | cut -d' ' -f1; }

mkdir -p "$t/bin" "$t/x86_64-linux-gnu" "$t/i386-linux-gnu"
: >"$t/ldconfig.out"
for n in libcuda libnvidia-opencl; do
	for a in "x86_64-linux-gnu libc6,x86-64 " "i386-linux-gnu libc6 32/"; do
		set -- $a
		cp "$r/${3:-}$n.so.$ver" "$t/$1/"
		ln -s "$n.so.$ver" "$t/$1/$n.so.1"
		printf '\t%s.so.1 (%s) => %s/%s.so.1\n' "$n" "$2" "$t/$1" "$n" >>"$t/ldconfig.out"
	done
done
printf '#!/bin/sh\ncat "%s/ldconfig.out"\n' "$t" >"$t/bin/ldconfig"
printf '#!/bin/sh\nexit 0\n' >"$t/bin/systemctl"
chmod +x "$t/bin/ldconfig" "$t/bin/systemctl"
grep '^lib' "$g/driver-rows.tsv" >"$t/rows"   # nvidia-gridd and the X driver are not in the folder
export PATH=$t/bin:$PATH GS_ROWS=$t/rows GS_DRIVER_VERSION=$ver GS_STATE_DIR=$t/state GS_XMODDIRS=$t/none
run() { sh "$g/linux/driver-files.sh" "$@"; }

run apply >"$t/out" 2>&1
rc=$?
for c in "x86_64-linux-gnu/libcuda 473817a005fd28f75e780ea14105d8192b22c734f3cb1d68774cd3805714f257" \
	"x86_64-linux-gnu/libnvidia-opencl 060445f4556cac42ec7d127a43de38c2842ba7caa003cc7fada65a9fe2d860c9" \
	"i386-linux-gnu/libcuda 59e77bbc4cbd959c737f1e8cebf74bf1a0e3a72ef70da81fabd9437242451bbf" \
	"i386-linux-gnu/libnvidia-opencl c875d7a8b804605ebb3c3b5c8ba126075e4c1e16966ac1bd429b9b2df89b3870"; do
	set -- $c
	got=$(sum "$t/$1.so.$ver")
	if [ "$rc" = 0 ] && [ "$got" = "$2" ]; then ok "apply: $1.so.$ver sha256=$2"
	else bad "apply: $1.so.$ver sha256=$got, wanted $2 (rc=$rc)"; cat "$t/out"; fi
done

run apply >"$t/out" 2>&1
rc=$?
if [ "$rc" = 0 ] && grep -q '^nothing to do' "$t/out"; then ok "a second apply changes nothing"
else bad "a second apply changes nothing (rc=$rc)"; cat "$t/out"; fi

run revert >"$t/out" 2>&1
rc=$?
n=0
for f in libcuda libnvidia-opencl; do
	cmp -s "$r/$f.so.$ver" "$t/x86_64-linux-gnu/$f.so.$ver" && n=$((n + 1))
	cmp -s "$r/32/$f.so.$ver" "$t/i386-linux-gnu/$f.so.$ver" && n=$((n + 1))
done
if [ "$rc" = 0 ] && [ "$n" = 4 ]; then ok "revert gives back the four originals byte for byte"
else bad "revert gives back the four originals byte for byte (rc=$rc, $n of 4)"; cat "$t/out"; fi

[ "$fail" = 0 ] || { echo "linux real libraries: FAILED"; exit 1; }
echo "linux real libraries: all passed"
