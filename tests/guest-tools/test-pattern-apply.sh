#!/bin/sh
# SPDX-License-Identifier: MIT
# The real pattern_apply.py and pattern-apply.ps1 (pwsh) on synthetic files, one case per behaviour: apply, wildcard
# match, a count mismatch skips the file (exit 0, a warning, no output file), old-bytes mismatch refused, a rerun that
# finds the new bytes ("already"), a change site that is not ?? refused, and both tools give the same exit code and the
# same bytes. A refusal writes no output file.
# pattern_apply.py alone: row sets (rows of one name that follow each other) and several files of one name in one run.
# GS_PWSH names another pwsh binary. GS_REAL_XDRV=<real 580.159.03 nvidia_drv.so> adds the real-file check.
set -u
here=$(CDPATH="" cd -- "$(dirname -- "$0")" && pwd)
g=$here/../../guest-tools
pwsh=${GS_PWSH:-pwsh}
command -v "$pwsh" >/dev/null 2>&1 || { echo "pattern apply: FAILED, needs pwsh (PowerShell 7); set GS_PWSH"; exit 1; }
t=$(mktemp -d) || exit 1
trap 'rm -rf "$t"' EXIT INT TERM
fail=0
tab=$(printf '\t')

unhex() { python3 -c 'import sys; sys.stdout.buffer.write(bytes.fromhex(sys.argv[1]))' "$1"; }

# run_tool <py|ps> <rows file> <input file> <output file>
run_tool() {
	case $1 in
	py) python3 "$g/linux/pattern_apply.py" "$2" 580.1 "$3" "$4" ;;
	ps) "$pwsh" -NoProfile -File "$g/windows/pattern-apply.ps1" -Rows "$2" -Version 580.1 -In "$3" -Out "$4" ;;
	esac
}

# check <name> <pattern> <at> <old> <new> <count> <input hex> <rc> <output hex, or - when no file may exist>
check() {
	name=$1 rc_want=$8 out_want=$9
	printf 'f.bin%s580%s%s%s%s%s%s%s%s%s%s\n' "$tab" "$tab" "$2" "$tab" "$3" "$tab" "$4" "$tab" "$5" "$tab" "$6" >"$t/rows"
	for tool in py ps; do
		rm -rf "${t:?}/$tool"
		mkdir "$t/$tool"
		unhex "$7" >"$t/$tool/f.bin"
		run_tool "$tool" "$t/rows" "$t/$tool/f.bin" "$t/$tool/out" >/dev/null 2>&1
		rc=$?
		if [ -e "$t/$tool/out" ]; then got=$(od -An -tx1 -v "$t/$tool/out" | tr -d ' \n'); else got=-; fi
		if [ "$rc" = "$rc_want" ] && [ "$got" = "$out_want" ]; then echo "ok   $name ($tool)"
		else echo "FAIL $name ($tool): rc=$rc output=$got, wanted rc=$rc_want output=$out_want"; fail=1; fi
	done
	if [ "$out_want" != - ]; then
		if cmp -s "$t/py/out" "$t/ps/out"; then echo "ok   $name: both tools write the same bytes"
		else echo "FAIL $name: the two tools write different bytes"; fail=1; fi
	fi
}

check "apply changes the site"                 "aa ?? cc" 1 11 22 1 00aa11cc00 0 00aa22cc00
check "wildcard matches any byte, even 0a"     "aa ?? cc" 1 0a 0b 1 aa0acc     0 aa0bcc
check "too few matches skip the file"          "aa ?? cc" 1 11 22 2 aa11cc     0 -
check "too many matches skip the file"         "aa ?? cc" 1 11 22 1 aa11ccaa11cc 0 -
check "old bytes mismatch is refused"          "aa ?? cc" 1 11 22 1 aa33cc     2 -
check "mixed old and new sites are refused"    "aa ?? cc" 1 11 22 2 aa11ccaa22cc 2 -
check "a rerun finds the new bytes: already"   "aa ?? cc" 1 11 22 1 aa22cc     0 aa22cc
check "a change site that is not ?? is refused" "aa bb"   1 bb cc 1 aabb       2 -
check "overlapping matches are all found"       "aa ??"    1 aa bb 3 aaaaaaaa   0 aabbbbbb
check "a change outside the pattern is refused" "aa ??"    2 11 22 1 aa11       2 -
check "old and new of different length are refused" "aa ??" 1 11 "22 33" 1 aa11 2 -

# a skipped file is named in a warning on stderr, with the row and its count
for tool in py ps; do
	printf 'f.bin\t580\taa ?? cc\t1\t11\t22\t2\n' >"$t/rows"
	rm -rf "${t:?}/$tool"; mkdir "$t/$tool"; unhex aa11cc >"$t/$tool/f.bin"
	msg=$(run_tool "$tool" "$t/rows" "$t/$tool/f.bin" "$t/$tool/out" 2>&1 >/dev/null)
	case $tool in py) row='line 1' ;; ps) row='row 0' ;; esac
	case $msg in "warning: $t/$tool/f.bin: $row: 1 matches, expected 2; skipping this file, it is left unchanged") echo "ok   the skip warning names the file and the row ($tool)" ;;
	*) echo "FAIL the skip warning names the file and the row ($tool): $msg"; fail=1 ;; esac
done

# several rows: the second row's count is wrong, so the whole file is skipped and the first row is not written either
# (every row is planned before any write; a file is patched as a whole or not at all)
rows2() { printf 'f.bin\t580\taa ??\t1\t11\t22\t1\nf.bin\t580\tcc ??\t1\t33\t44\t%s\n' "$1" >"$t/rows"; }
for tool in py ps; do
	for case in ok bad; do
		rm -rf "${t:?}/$tool"; mkdir "$t/$tool"; unhex aa11cc33 >"$t/$tool/f.bin"
		if [ $case = ok ]; then rows2 1; want_rc=0 want=aa22cc44; else rows2 2; want_rc=0 want=-; fi
		run_tool "$tool" "$t/rows" "$t/$tool/f.bin" "$t/$tool/out" >/dev/null 2>&1; rc=$?
		if [ -e "$t/$tool/out" ]; then got=$(od -An -tx1 -v "$t/$tool/out" | tr -d ' \n'); else got=-; fi
		if [ "$rc" = $want_rc ] && [ "$got" = $want ]; then echo "ok   several rows, $case ($tool)"
		else echo "FAIL several rows, $case ($tool): rc=$rc output=$got"; fail=1; fi
	done
done

# Row sets, pattern_apply.py: two sets of f.bin (a comment line between them), as for the 64-bit and the 32-bit libcuda.
# Each file must match every row of exactly one set; several files of one name are planned together. A file that does
# not (a count other than the row's, or no set found) is skipped and the others are written; any refusal writes no
# output at all.
printf 'f.bin\t580\taa ??\t1\t11\t22\t1\nf.bin\t580\tab ??\t1\t11\t22\t1\n# the other build\nf.bin\t580\tcc ??\t1\t33\t44\t1\n' >"$t/rows"
# sets <case> <rc> <input hex>... : the inputs are <n>/f.bin, the outputs <n>/out
sets() {
	name=$1 want_rc=$2
	shift 2
	rm -rf "${t:?}/m"
	i=0 args=''
	for h in "$@"; do
		i=$((i + 1))
		mkdir -p "$t/m/$i"
		unhex "$h" >"$t/m/$i/f.bin"
		args="$args $t/m/$i/f.bin $t/m/$i/out"
	done
	# shellcheck disable=SC2086
	python3 "$g/linux/pattern_apply.py" "$t/rows" 580.1 $args >/dev/null 2>&1
	rc=$?
	got=$(for d in "$t"/m/*; do [ -e "$d/out" ] && od -An -tx1 -v "$d/out" | tr -d ' \n'; echo; done | tr '\n' ' ')
	[ "$rc" = "$want_rc" ] || { echo "FAIL $name: rc=$rc, wanted $want_rc"; fail=1; return 1; }
}
# want <case> <outputs>: one field per input file, its output bytes or empty when no output was written
want() { if [ "$got" = "$2" ]; then echo "ok   $1"; else echo "FAIL $1: outputs '$got', wanted '$2'"; fail=1; fi; }
sets "own sets" 0 aa11ab11 cc33 && want "two files of one name, each matches its own set" "aa22ab22 cc44 "
sets "second set" 0 cc33 && want "one file that matches the second set (no 32-bit file) applies it" "cc44 "
sets "part of a set" 0 aa11ab11 cc33 aa11 && want "a file that matches only part of a set is skipped, the others written" "aa22ab22 cc44  "
sets "no set" 0 aa11ab11 0000 && want "a file that matches no set is skipped, the others written" "aa22ab22  "
sets "two sets" 2 aa11ab11cc33 && want "a file that matches rows of two sets is refused" " "
sets "count" 0 aa11ab11 aa11ab11aa11 && want "a count other than the row's in one file skips it, the others written" "aa22ab22  "
sets "refused" 2 aa11ab11 aa33ab11 && want "a refusal in one file writes no file at all" "  "
rm -rf "${t:?}/m"
mkdir -p "$t/m/1" "$t/m/2"
unhex aa11ab11 >"$t/m/1/f.bin"
unhex cc33 >"$t/m/2/g.bin"
python3 "$g/linux/pattern_apply.py" "$t/rows" 580.1 "$t/m/1/f.bin" "$t/m/1/out" "$t/m/2/g.bin" "$t/m/2/out" >/dev/null 2>&1
rc=$?
if [ "$rc" = 2 ] && [ ! -e "$t/m/1/out" ]; then echo "ok   input files of different names are refused"
else echo "FAIL input files of different names are refused (rc=$rc)"; fail=1; fi

# The real 580.159.03 nvidia_drv.so with the shipped rows, when GS_REAL_XDRV names it (a file is not in the repository):
# both tools must write the file that was tested in a guest, sha256 GS_REAL_XDRV_OUT (default below).
if [ -n "${GS_REAL_XDRV:-}" ]; then
	want=${GS_REAL_XDRV_OUT:-812ed99b650408e0954d185a9ffae5b9d4500b75cbc658dfabb4ed227ffb9007}
	rm -f "$t/real.py" "$t/real.ps"
	cp "$GS_REAL_XDRV" "$t/nvidia_drv.so"
	for tool in py ps; do
		case $tool in
		py) python3 "$g/linux/pattern_apply.py" "$g/driver-rows.tsv" 580.159.03 "$t/nvidia_drv.so" "$t/real.$tool" ;;
		ps) "$pwsh" -NoProfile -File "$g/windows/pattern-apply.ps1" -Rows "$g/driver-rows.tsv" -Version 580.159.03 -In "$t/nvidia_drv.so" -Out "$t/real.$tool" ;;
		esac >/dev/null 2>&1; rc=$?
		got=$(sha256sum "$t/real.$tool" 2>/dev/null | cut -d' ' -f1)
		if [ "$rc" = 0 ] && [ "$got" = "$want" ]; then echo "ok   real nvidia_drv.so 580.159.03 ($tool)"
		else echo "FAIL real nvidia_drv.so 580.159.03 ($tool): rc=$rc sha256=$got, wanted $want"; fail=1; fi
	done
fi

[ "$fail" = 0 ] || { echo "pattern apply: FAILED"; exit 1; }
echo "pattern apply: all passed"
