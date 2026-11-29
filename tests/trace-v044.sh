#!/bin/sh
# SPDX-License-Identifier: MIT
# The differential test against 0.4.4 (`make trace-v044`): the golden trace of the lifecycle suite (make trace) of the release
# (tag v0.4.4, 72e1ddb, in a worktree) and of this tree, compared after the approved differences are taken out.
#
#   tests/trace-v044.sh WORKTREE OUTDIR
#
# WORKTREE is the checkout of 72e1ddb (made here when it is not there); its trace is made once and kept (V044_REFRESH=1 makes
# it again). V044_HEAD_TRACE=DIR compares an existing trace of this tree (a `make trace TRACE=DIR`) instead of making one.
# OUTDIR gets this tree's trace (head/), both normalized traces (base.norm/, head.norm/) and the diff (trace.diff).
# Output is the diff, empty when the traces agree; the exit status is 1 otherwise.
#
# tests/trace-v044-approved.txt lists what is taken out, one entry per line, fields separated by a tab:
#   KIND  FILES  EXPR  REASON
#   sub   the trace files the entry applies to (an ERE on the file name), a sed -E substitution applied to every line of them
#         on both sides (version stamps, a digest the older suite did not normalize)
#   drop  files, an ERE: lines that match it are removed on both sides (a line that 0.5.0 adds or no longer prints, as intended)
#   new   -, an ERE on the file name: a trace file only this tree has (a scenario or run 0.5.0 added; it has no 0.4.4 counterpart)
#   removed  -, an ERE on the file name: a trace file only the release has (a run 0.5.0 no longer makes, as intended)
#   sort  files, an ERE: runs of consecutive lines that match it are put in byte order on both sides (the order a copy was made in)
# Runs are compared by content within a scenario: a run of this tree whose normalized files equal those of a release run with
# another number takes that number first (a scenario that makes its runs in another order, or one run fewer at the start),
# then files are compared by name. Any other difference is reported. Nothing else is approved.
set -eu

tree=$1
out=$2
here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
repo=$here/..
approved=$here/trace-v044-approved.txt
tag=72e1ddb
cd "$repo"
tab=$(printf '\t')

full=$(git rev-parse --verify "$tag^{commit}")
if [ ! -e "$tree/.git" ]; then
	git worktree add --detach "$tree" "$tag" >&2
fi
[ "$(git -C "$tree" rev-parse HEAD)" = "$full" ] || { echo "trace-v044: $tree is not at $tag" >&2; exit 2; }

base=$tree/trace-out
if [ -n "${V044_REFRESH:-}" ] || [ ! -f "$tree/trace-out.done" ]; then
	rm -f "$tree/trace-out.done"
	${MAKE:-make} -C "$tree" trace TRACE="$base" >&2
	: >"$tree/trace-out.done"
fi
rm -rf "$out"
mkdir -p "$out"
if [ -n "${V044_HEAD_TRACE:-}" ]; then
	ln -s "$(cd "$V044_HEAD_TRACE" && pwd)" "$out/head"
else
	${MAKE:-make} trace TRACE="$out/head" >&2
fi

# normalize SRC DST: every file through the sed script of the entries that apply to its name.
normalize() {
	mkdir -p "$2"
	for f in $(ls "$1"); do
		script=$2/.sed
		sorts=$2/.sorts
		: >"$script"
		: >"$sorts"
		while IFS="$tab" read -r kind files expr _reason; do
			case $kind in '#'* | '' | new | removed) continue ;; esac
			printf '%s\n' "$f" | grep -Eq -- "$files" || continue
			case $kind in
			sub) printf 's%s\n' "${expr#s}" >>"$script" ;;
			drop) printf '\\%%%s%%d\n' "$expr" >>"$script" ;;
			sort) printf '%s\n' "$expr" >>"$sorts" ;;
			*) echo "trace-v044: unknown kind $kind in $approved" >&2; exit 2 ;;
			esac
		done <"$approved"
		sed -E -f "$script" "$1/$f" >"$2/$f"
		while IFS= read -r re; do
			LC_ALL=C awk -v re="$re" '
				function flush(  i, j, t) { for (i = 2; i <= n; i++) { t = buf[i]; for (j = i - 1; j >= 1 && buf[j] > t; j--) buf[j + 1] = buf[j]; buf[j + 1] = t } for (i = 1; i <= n; i++) print buf[i]; n = 0 }
				$0 ~ re { buf[++n] = $0; next }
				{ flush(); print }
				END { flush() }' "$2/$f" >"$2/$f.sorted"
			mv "$2/$f.sorted" "$2/$f"
		done <"$sorts"
	done
	rm -f "$2/.sed" "$2/.sorts"
}

# runsigs DIR: "run<TAB>signature" for each run (scenario.NN) of DIR: the extension and checksum of each of its files.
runsigs() {
	(cd "$1" && ls | while IFS= read -r f; do printf '%s %s\n' "$f" "$(cksum <"$f" | tr ' ' :)"; done) |
		LC_ALL=C awk '{ run = $1; sub(/\.[^.]*$/, "", run); sig[run] = sig[run] substr($1, length(run) + 2) "=" $2 " " }
			END { for (r in sig) print r "\t" sig[r] }' | LC_ALL=C sort
}

# rematch BASE HEAD: a run of HEAD that differs from the release run of its number, and equals another release run of its
# scenario that no run of HEAD equals, takes that run's number, unless a run of HEAD that keeps its number holds it.
rematch() {
	runsigs "$1" >"$out/base.sigs"
	runsigs "$2" >"$out/head.sigs"
	LC_ALL=C awk -F'\t' '
		function scen(r) { sub(/\.[0-9]+$/, "", r); return r }
		NR == FNR { bsig[$1] = $2; bord[++nb] = $1; next }
		{ hsig[$1] = $2; hord[++nh] = $1 }
		END {
			for (i = 1; i <= nh; i++)
				if ((hord[i] in bsig) && bsig[hord[i]] == hsig[hord[i]])
					kept[hord[i]] = used[hord[i]] = 1
			for (i = 1; i <= nh; i++) {
				h = hord[i]
				if (h in kept)
					continue
				for (j = 1; j <= nb; j++)
					if (!(bord[j] in used) && scen(bord[j]) == scen(h) && bsig[bord[j]] == hsig[h]) {
						to[h] = bord[j]
						used[bord[j]] = 1
						break
					}
			}
			do {
				changed = 0
				for (h in to)
					if ((to[h] in hsig) && !(to[h] in to)) {
						delete to[h]
						changed = 1
					}
			} while (changed)
			for (h in to)
				print h "\t" to[h]
		}' "$out/base.sigs" "$out/head.sigs" | LC_ALL=C sort >"$out/rematch"
	mkdir "$2/.rematch"
	while IFS="$tab" read -r h b; do
		echo "trace-v044: run $h of this tree is compared with run $b of 0.4.4 (same content)" >&2
		for f in "$2/$h".*; do mv "$f" "$2/.rematch/$b.${f##*.}"; done
	done <"$out/rematch"
	mv "$2/.rematch"/* "$2/" 2>/dev/null || :
	rmdir "$2/.rematch"
}

normalize "$base" "$out/base.norm"
normalize "$out/head" "$out/head.norm"
rematch "$out/base.norm" "$out/head.norm"

# only KIND LIST: the names of LIST that no entry of KIND approves.
only() {
	while IFS="$tab" read -r kind _files expr _reason; do
		[ "$kind" = "$1" ] || continue
		grep -Ev -- "$expr" "$2" >"$2.next" || :
		mv "$2.next" "$2"
	done <"$approved"
}

: >"$out/trace.diff"
ls "$out/base.norm" >"$out/base.list"
ls "$out/head.norm" >"$out/head.list"
comm -23 "$out/base.list" "$out/head.list" >"$out/base.only"
comm -13 "$out/base.list" "$out/head.list" >"$out/head.only"
only removed "$out/base.only"
only new "$out/head.only"
sed 's/^/only in 0.4.4, not approved: /' "$out/base.only" >>"$out/trace.diff"
sed 's/^/only in this tree, not approved: /' "$out/head.only" >>"$out/trace.diff"
comm -12 "$out/base.list" "$out/head.list" | while read -r f; do
	diff -u --label "0.4.4/$f" --label "head/$f" "$out/base.norm/$f" "$out/head.norm/$f" || :
done >>"$out/trace.diff"
cat "$out/trace.diff"
[ ! -s "$out/trace.diff" ] && echo "trace-v044: the closed-flavor trace is the 0.4.4 trace, after the approved differences" >&2
[ ! -s "$out/trace.diff" ]
