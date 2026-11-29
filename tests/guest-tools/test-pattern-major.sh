#!/bin/sh
# SPDX-License-Identifier: MIT
# The version field of a row is the installed version or its driver major (580, or 58x for 580-589), in both pattern
# tools (real pattern_apply.py, and real pattern-apply.ps1 under pwsh): another build of the same major applies,
# another major has no row (exit 3). GS_PWSH names another pwsh binary.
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

[ "$fail" = 0 ] || { echo "pattern major: FAILED"; exit 1; }
echo "pattern major: all passed"
