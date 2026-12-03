#!/bin/sh
# SPDX-License-Identifier: MIT
# One step for the installed NVIDIA guest driver (the Linux twin of windows/driver-files.ps1).
#   driver-files.sh plan | apply [file...] | saved | revert [file...] | status
# plan:   prints "patch<TAB>file" for each file that apply would change, "already<TAB>file" for each file that has
#         the patch already, "unchanged<TAB>glob" for each file whose row for the version has the pattern - (the version
#         is supported and the file needs no change), "skipped<TAB>file<TAB>reason" for each file that does not hold the
#         code of its rows (not found the expected number of times, as in a newer build: a warning, the file stays as it
#         is), "mismatch<TAB>file<TAB>reason" for each file whose code is found but not as the rows expect (other bytes at
#         a site, or the code of two builds), "needs<TAB>file<TAB>libraries" for the X driver when libraries it loads are
#         not installed (messages on stderr), and "unrecognized<TAB>version" when the version has no row (a warning;
#         nothing to apply). Exit 1 when a file is missing or any file is a mismatch.
# apply:  for nvidia-gridd, the libraries libcuda and libnvidia-opencl and the X driver nvidia_drv.so, runs
#         pattern_apply.py with the rows of ../driver-rows.tsv for the installed driver version and, when a file
#         changes, installs the result with driver-file.sh (the original is saved there); only the named files when
#         any are given. A library is every file the loader resolves for its .so.1 name: the 64-bit one and, when
#         installed, the 32-bit one. libcuda must be installed; libnvidia-opencl and the X driver are skipped with a
#         note when absent (no OpenCL, no desktop). The X driver is patched like the others; when libraries it loads
#         are missing (ldd shows them as not found), a note names them. A skipped file is named in a warning and left
#         unchanged; the other files are applied. All or nothing otherwise: a mismatch in any file changes
#         no file; when a replace fails, every file this run replaced is put back, then the exit code is 1. Then
#         restarts nvidia-gridd, if it is installed.
# saved:  prints the installed path of every saved original of this driver version.
# revert: puts every saved original (or the named files) of this driver version back and restarts nvidia-gridd.
# status: driver-file.sh status.
# Exit codes: 0 done (or nothing to do, also for a driver version this release does not recognize), 1 failed, 2 usage.
# Test overrides: GS_DRIVER_VERSION, GS_STATE_DIR, GS_ROWS, GS_GRIDD, GS_XMODDIRS (X module dirs, colon-separated);
# the libraries come from "ldconfig -p", which a test replaces with a stand-in ldconfig earlier in PATH.
set -u
PATH=$PATH:/usr/sbin:/sbin   # ldconfig is in /sbin, also when root's PATH lacks it (Debian's su)

here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
rows=${GS_ROWS:-$here/../driver-rows.tsv}
gridd=${GS_GRIDD:-/usr/bin/nvidia-gridd}

die() { echo "driver-files: $1" >&2; exit "${2:-1}"; }
[ $# -ge 1 ] || die "usage: $0 plan | apply [file...] | saved | revert [file...] | status" 2

version() { sh "$here/driver-file.sh" version; }

# lib <soname>: every file the loader resolves for <soname>: the first ldconfig -p entry of each ABI (64-bit and
# 32-bit), followed to the real file (libcuda.so.1 -> libcuda.so.<version>). Nothing when the loader has none.
lib() {
	command -v ldconfig >/dev/null 2>&1 || return 0
	ldconfig -p 2>/dev/null | awk -v n="$1" '$1 == n && !seen[$2]++ { sub(/^.*=>[ \t]*/, ""); print }' |
		while IFS= read -r p; do f=$(readlink -f -- "$p") && [ -f "$f" ] && printf '%s\n' "$f"; done | awk '!seen[$0]++'
}

# missing_libs <file>: the libraries <file> loads that the loader cannot find (ldd's "not found"), space-separated.
missing_libs() {
	command -v ldd >/dev/null 2>&1 || return 0
	ldd -- "$1" 2>/dev/null | awk '/not found/ { printf "%s%s", s, $1; s = " " }'
}

# row_globs [-]: the file globs of ../driver-rows.tsv that have a row to apply for $ver (a row's version is the version or its
# major, x = any digit); with -, the globs whose row for $ver has the pattern - (supported, no change).
row_globs() {
	major=${ver%%.*}
	awk -F'\t' -v want="${1:-}" '!/^[ \t]*(#|$)/ && (($3 == "-") == (want == "-")) { print $2 "\t" $1 }' "$rows" | while IFS='	' read -r v g; do
		linux_glob "$g" || continue
		vp=$(printf '%s' "$v" | tr x '?')
		# shellcheck disable=SC2254
		case $major in $vp) printf '%s\n' "$g"; continue ;; esac
		[ "$v" = "$ver" ] && printf '%s\n' "$g"
	done | awk '!seen[$0]++'   # in the order of the rows file
}

# xdrv: the installed X driver module, searched in the X module dirs; nothing when the guest has none (headless).
xdrv() {
	oldifs=$IFS
	IFS=:
	for d in ${GS_XMODDIRS:-/usr/lib64/xorg/modules/drivers:/usr/lib/xorg/modules/drivers:/usr/lib/x86_64-linux-gnu/xorg/modules/drivers}; do
		[ -f "$d/nvidia_drv.so" ] && { IFS=$oldifs; readlink -f -- "$d/nvidia_drv.so"; return 0; }
	done
	IFS=$oldifs
	return 0
}

# driver_file <glob>: the installed files a row glob stands for, one per line, or nothing. Other globs (nvxdapix.dll) are the Windows tool's rows.
driver_file() {
	case $1 in
	nvidia-gridd) printf '%s\n' "$gridd" ;;
	libcuda.so.*) lib libcuda.so.1 ;;
	libnvidia-opencl.so.*) lib libnvidia-opencl.so.1 ;;
	nvidia_drv.so) xdrv ;;
	esac
}
linux_glob() { case $1 in nvidia-gridd | libcuda.so.* | libnvidia-opencl.so.* | nvidia_drv.so) return 0 ;; esac; return 1; }

restart_gridd() {
	command -v systemctl >/dev/null 2>&1 || return 0
	systemctl cat nvidia-gridd.service >/dev/null 2>&1 || return 0
	systemctl restart nvidia-gridd.service || die "the files are in place, but nvidia-gridd did not restart: see systemctl status nvidia-gridd"
	echo "nvidia-gridd restarted"
}

# unrecognized <tmp>: the driver version has no row; a warning, and nothing to do.
unrecognized() {
	unknown=1
	for _u in list already mismatch skipped needs unchanged; do : >"$1/$_u"; done
	echo "warning: NVIDIA driver $ver: this driver version is not recognized; the guest tools have nothing to apply" >&2
}

# plan_files <tmp>: runs pattern_apply.py on the installed files of every row glob of this driver version (the files of
# one glob in one run); fills <tmp>/list with "file<TAB>patched copy" for the files that change, <tmp>/already with
# the files that have the patch, <tmp>/skipped and <tmp>/mismatch with "file<TAB>reason" and <tmp>/needs with "file<TAB>libraries".
# A driver version with no row is warned about on stderr (unknown=1, nothing to do); exit 1 when a row's file is not found (or not the file the glob names);
# nothing is installed.
plan_files() {
	tmpd=$1
	: >"$tmpd/list"
	: >"$tmpd/already"
	: >"$tmpd/mismatch"
	: >"$tmpd/skipped"
	: >"$tmpd/needs"
	globs=$(row_globs) || die "cannot read $rows"
	row_globs - >"$tmpd/unchanged" || die "cannot read $rows"
	unknown=0
	[ -n "$globs" ] || [ -s "$tmpd/unchanged" ] || unrecognized "$tmpd"
	[ -n "$globs" ] || return 0
	command -v python3 >/dev/null 2>&1 || die "python3 is needed: install it with your package manager, then run this again; nothing was changed"
	n=0
	oldifs=$IFS
	IFS='
'
	set -f   # the row globs (libcuda.so.*) are patterns to match, never to expand
	for g in $globs; do
		files=$(driver_file "$g")
		[ -n "$files" ] || {
			case $g in
			nvidia_drv.so) echo "skipped: the X driver nvidia_drv.so is not installed (no desktop on this guest)" >&2; continue ;;
			libnvidia-opencl.so.*) echo "skipped: libnvidia-opencl.so.1 is not installed (no OpenCL on this guest)" >&2; continue ;;
			esac
			die "no installed file found for the driver-rows entry '$g' (driver $ver); nothing was changed"
		}
		if [ "$g" = nvidia_drv.so ]; then
			miss=$(missing_libs "$files")
			[ -z "$miss" ] || printf '%s\t%s\n' "$files" "$miss" >>"$tmpd/needs"
		fi
		set --
		for f in $files; do
			[ -f "$f" ] || die "the file for the driver-rows entry '$g' does not exist: $f; nothing was changed"
			[ "$g" = nvidia-gridd ] || {   # GS_GRIDD may name its file anything; a library must be the file the glob names
				# shellcheck disable=SC2254
				case $(basename -- "$f") in $g) ;; *) die "$f is not a file the driver-rows entry '$g' names; nothing was changed" ;; esac
			}
			n=$((n + 1))
			set -- "$@" "$f" "$tmpd/$n"
		done
		python3 "$here/pattern_apply.py" "$rows" "$ver" "$@" >"$tmpd/log" 2>&1
		rc=$?
		case $rc in
		0) ;;
		2)   # refused: not the code the rows expect; recorded, and the other files are still checked
			why=$(sed -n 's/^refused: //p' "$tmpd/log" | head -n 1)
			while [ $# -gt 0 ]; do printf '%s\t%s\n' "$1" "${why:-the rows do not match}" >>"$tmpd/mismatch"; shift 2; done
			continue ;;
		3) unrecognized "$tmpd"; break ;;   # pattern_apply.py has no row for the version either
		*) cat "$tmpd/log" >&2; die "pattern_apply.py failed for $files (exit $rc); nothing was changed" ;;
		esac
		while [ $# -gt 0 ]; do
			if [ ! -e "$2" ]; then   # pattern_apply.py skipped it: its rows did not match (its warning names the row)
				why=$(grep -F -- "warning: $1: " "$tmpd/log" | head -n 1)
				why=${why#"warning: $1: "}
				printf '%s\t%s\n' "$1" "${why%"; skipping this file, it is left unchanged"}" >>"$tmpd/skipped"
			elif cmp -s -- "$1" "$2"; then printf '%s\n' "$1" >>"$tmpd/already"; else printf '%s\t%s\n' "$1" "$2" >>"$tmpd/list"; fi
			shift 2
		done
	done
	set +f
	IFS=$oldifs
}

# wanted <path>: true when no file was named on the command line, or this one was.
wanted() {
	[ "$argc" -eq 0 ] && return 0
	case $args in *"
$1
"*) return 0 ;; esac
	return 1
}

# needs_notes <tmp>: one line per X driver whose libraries are missing.
needs_notes() {
	while IFS='	' read -r f libs; do
		echo "note: the X driver $f needs these libraries, which are not installed: $libs; install them with your package manager"
	done <"$1/needs"
}

# skipped_notes <tmp>: one warning per file whose rows did not match.
skipped_notes() {
	while IFS='	' read -r f why; do
		echo "warning: $f does not match the expected binary pattern for driver $ver ($why); left unchanged"
	done <"$1/skipped"
}

do_plan() {
	ver=$(version) || exit $?
	tmp=$(mktemp -d) || die "no temp folder"
	trap 'rm -rf "$tmp"' EXIT INT TERM
	plan_files "$tmp"
	sed 's/^/already	/' "$tmp/already"
	sed 's/^/unchanged	/' "$tmp/unchanged"
	cut -f1 "$tmp/list" | sed 's/^/patch	/'
	sed 's/^/needs	/' "$tmp/needs"
	sed 's/^/skipped	/' "$tmp/skipped"
	sed 's/^/mismatch	/' "$tmp/mismatch"
	[ "$unknown" = 0 ] || printf 'unrecognized\t%s\n' "$ver"
	[ ! -s "$tmp/mismatch" ]
}

# rollback <done>: puts back the original of every file listed in <done> (the files this run replaced).
rollback() {
	back=0
	while IFS= read -r p; do
		sh "$here/driver-file.sh" revert "$p" >/dev/null && back=$((back + 1)) ||
			echo "driver-files: putting back the original of $p FAILED; run 'sh driver-files.sh revert'" >&2
	done <"$1"
	[ "$back" = "$(wc -l <"$1")" ]
}

do_apply() {
	ver=$(version) || exit $?
	tmp=$(mktemp -d) || die "no temp folder"
	trap 'rm -rf "$tmp"' EXIT INT TERM
	plan_files "$tmp"
	if [ -s "$tmp/mismatch" ]; then
		while IFS='	' read -r f why; do echo "driver-files: $f: $why" >&2; done <"$tmp/mismatch"
		die "the files above do not match the rows of driver $ver; nothing was changed"
	fi
	needs_notes "$tmp" >&2
	skipped_notes "$tmp" >&2
	: >"$tmp/done"
	while IFS='	' read -r f out; do
		wanted "$f" || continue
		sh "$here/driver-file.sh" replace "$f" "$out" && { printf '%s\n' "$f" >>"$tmp/done"; continue; }
		rollback "$tmp/done" || die "replacing $f failed, and not every file this run replaced could be put back (see above)"
		die "replacing $f failed; the $(wc -l <"$tmp/done") file(s) this run had replaced were put back, so nothing was changed"
	done <"$tmp/list"
	[ -s "$tmp/done" ] || { sed 's/^/already patched: /' "$tmp/already"; sed "s/^/no change needed: /; s/\$/ (driver $ver)/" "$tmp/unchanged"; echo "nothing to do"; exit 0; }
	echo "The driver files are patched."
	restart_gridd
}

do_revert() {
	ver=$(version) || exit $?
	saved=$(sh "$here/driver-file.sh" saved) || exit $?
	did=0
	while IFS= read -r p; do
		[ -n "$p" ] && wanted "$p" || continue
		sh "$here/driver-file.sh" revert "$p" || die "revert failed"
		did=1
	done <<EOF
$saved
EOF
	[ "$did" = 1 ] || die "nothing saved for driver $ver" 0
	echo "The original driver files are back."
	restart_gridd
}

op=$1
shift
argc=$#
args=$(printf '\n'; for a in "$@"; do printf '%s\n' "$a"; done; printf x)
case $op in
plan) do_plan ;;
apply) do_apply ;;
saved) exec sh "$here/driver-file.sh" saved ;;
revert) do_revert ;;
status) exec sh "$here/driver-file.sh" status ;;
*) die "usage: $0 plan | apply [file...] | saved | revert [file...] | status" 2 ;;
esac
