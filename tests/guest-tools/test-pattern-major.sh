#!/bin/sh
# SPDX-License-Identifier: MIT
# The version field of a row is the installed version or its driver major (580, or 58x for 580-589), in both pattern
# tools (real pattern_apply.py, and real pattern-apply.ps1 under pwsh): another build of the same major applies,
# another major has no row (exit 3). A row whose pattern is - (a file that needs no change) is passed over by both.
# The real guest-tools/driver-rows.tsv gives each file of each admitted release its row sets. GS_PWSH names another pwsh binary.
set -u
here=$(CDPATH="" cd -- "$(dirname -- "$0")" && pwd)
g=$here/../../guest-tools
pwsh=${GS_PWSH:-pwsh}
command -v "$pwsh" >/dev/null 2>&1 || { echo "pattern major: FAILED, needs pwsh; set GS_PWSH"; exit 1; }
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT INT TERM
fail=0
ok() { echo "ok   $1"; }
bad() { echo "FAIL $1"; fail=1; }
printf '\252\273' >"$t/in"
printf 'example.bin\t580\taa ??\t1\tbb\tcc\t1\n' >"$t/rows580"
mkdir -p "$t/d"
cp "$t/in" "$t/d/example.bin"

py() { python3 "$g/linux/pattern_apply.py" "$t/rows580" "$1" "$t/d/example.bin" "$t/out" >/dev/null 2>&1; }
ps() { "$pwsh" -NoProfile -File "$g/windows/pattern-apply.ps1" -Rows "$t/rows580" -Version "$1" -In "$t/d/example.bin" -Out "$t/out" >/dev/null 2>&1; }

for tool in py ps; do
	rm -f "$t/out"
	$tool 580.159.03
	rc=$?
	if [ "$rc" = 0 ] && [ "$(od -An -tx1 "$t/out" | tr -d ' \n')" = aacc ]; then ok "$tool: another build of the same major applies"
	else bad "$tool: another build of the same major applies (rc=$rc)"; fi
	$tool 570.10.01
	rc=$?
	if [ "$rc" = 3 ]; then ok "$tool: another major has no row"; else bad "$tool: another major has no row (rc=$rc)"; fi
done
# the 58x major range: 582.53 and 589.1 match, 590.1 does not
printf 'example.bin\t58x\taa ??\t1\tbb\tdd\t1\n' >"$t/rows580"
py 582.53; a=$?; py 589.1; b=$?; py 590.1; c=$?
if [ "$a$b$c" = 003 ]; then ok "py: 58x covers 580-589 only"; else bad "py: 58x covers 580-589 only ($a$b$c)"; fi
ps 582.53; a=$?; ps 589.1; b=$?; ps 590.1; c=$?
if [ "$a$b$c" = 003 ]; then ok "ps: 58x covers 580-589 only"; else bad "ps: 58x covers 580-589 only ($a$b$c)"; fi

# a no-change row (pattern -) of the same file: passed over, so 62x has no row to apply and 580 still applies
printf 'example.bin\t62x\t-\t-\t-\t-\t-\nexample.bin\t580\taa ??\t1\tbb\tcc\t1\n' >"$t/rows580"
py 621.14; a=$?; py 580.1.1; b=$?
if [ "$a$b" = 30 ]; then ok "py: a no-change row is passed over"; else bad "py: a no-change row is passed over ($a$b)"; fi
ps 621.14; a=$?; ps 580.1.1; b=$?
if [ "$a$b" = 30 ]; then ok "ps: a no-change row is passed over"; else bad "ps: a no-change row is passed over ($a$b)"; fi

# the real table: per release and file, the number of row sets and of rows in each (580: gridd one set of two rows, libcuda
# and libnvidia-opencl a 64-bit and a 32-bit set of two rows each; 620: gridd one row found twice; Windows: one row on 58x, none on 62x)
sets=$(cd "$g/linux" && python3 -B -c '
import sys, pattern_apply as p
for v, n in [("580.159.03", "nvidia-gridd"), ("580.159.03", "libcuda.so.580.159.03"), ("580.159.03", "libnvidia-opencl.so.580.159.03"),
             ("580.159.03", "nvidia_drv.so"), ("582.53", "nvxdapix.dll"), ("620.70.06", "nvidia-gridd"), ("620.73.04", "libcuda.so.620.73.04"),
             ("620.70.06", "libnvidia-opencl.so.620.70.06"), ("620.70.06", "nvidia_drv.so"), ("621.14", "nvxdapix.dll")]:
    s = p.load_sets(sys.argv[1], v, n)
    print(v.split(".")[0] + ":" + n.split(".so")[0] + "=" + ",".join("%d*%d" % (len(x), x[0][5]) for x in s))
' "$g/driver-rows.tsv" | tr '\n' ' ')
want='580:nvidia-gridd=2*1 580:libcuda=2*1,2*1 580:libnvidia-opencl=2*1,2*1 580:nvidia_drv=3*1 582:nvxdapix.dll=1*1 620:nvidia-gridd=1*2 620:libcuda=2*1,2*1 620:libnvidia-opencl=2*1,2*1 620:nvidia_drv=3*1 621:nvxdapix.dll= '
if [ "$sets" = "$want" ]; then ok "the real table: the row sets of each file of 580 and 620"
else bad "the real table: the row sets of each file of 580 and 620 (got: $sets)"; fi

[ "$fail" = 0 ] || { echo "pattern major: FAILED"; exit 1; }
echo "pattern major: all passed"
