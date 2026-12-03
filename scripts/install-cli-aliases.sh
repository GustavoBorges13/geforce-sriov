#!/bin/sh
# SPDX-License-Identifier: MIT
# Safely install or remove short CLI alias symlinks (gs, gsriov -> geforce-sriov).
#
# Usage:
#   sh scripts/install-cli-aliases.sh install   "<DESTDIR>" "<BINDIR>"
#   sh scripts/install-cli-aliases.sh uninstall "<DESTDIR>" "<BINDIR>"
#
# Rules:
# - gsriov -> geforce-sriov is always created unless a non-geforce-sriov file
#   or symlink already exists at <DESTDIR><BINDIR>/gsriov.
# - gs -> geforce-sriov is created ONLY when no foreign gs exists at
#   <DESTDIR><BINDIR>/gs, in system bin directories (/usr/bin, /bin), or on
#   PATH (live installs only). When DESTDIR is non-empty (staged/packaging
#   install), checks stay strictly inside DESTDIR so builds stay deterministic.
# - uninstall removes gs and gsriov ONLY if they are symlinks whose target
#   basename is geforce-sriov; foreign files and symlinks are never touched.
set -eu

if [ "$#" -ne 3 ]; then
	echo "Usage: $0 <install|uninstall> <DESTDIR> <BINDIR>" >&2
	exit 2
fi

action=$1
destdir=$2
bindir=$3

# Trim any trailing slash on DESTDIR so path joins stay normalized.
destdir=${destdir%/}
dst_dir="${destdir}${bindir}"

exists_any() {
	[ -e "$1" ] || [ -L "$1" ]
}

is_geforce_sriov_link() {
	link_path=$1
	[ -L "$link_path" ] || return 1
	target=$(readlink "$link_path" 2>/dev/null) || return 1
	[ -n "$target" ] || return 1
	case "$(basename -- "$target")" in
		geforce-sriov) return 0 ;;
		*) return 1 ;;
	esac
}

find_foreign_gs() {
	gs_link="$dst_dir/gs"

	# 1. Existing non-geforce-sriov entry at target path itself.
	if exists_any "$gs_link" && ! is_geforce_sriov_link "$gs_link"; then
		printf '%s\n' "$gs_link"
		return 0
	fi

	# 2. Staged install (DESTDIR non-empty): check only inside DESTDIR.
	if [ -n "$destdir" ]; then
		for cand in "$destdir/usr/bin/gs" "$destdir/bin/gs"; do
			if exists_any "$cand" && ! is_geforce_sriov_link "$cand"; then
				printf '%s\n' "$cand"
				return 0
			fi
		done
		return 1
	fi

	# 3. Live install (DESTDIR empty): check standard system bin directories.
	sys_dirs=${GEFORCE_SRIOV_ALIAS_SYSDIRS:-/usr/bin:/bin}
	remaining=$sys_dirs
	while [ -n "$remaining" ]; do
		case $remaining in
			*:*)
				d=${remaining%%:*}
				remaining=${remaining#*:}
				;;
			*)
				d=$remaining
				remaining=
				;;
		esac
		[ -n "$d" ] || continue
		cand="${d%/}/gs"
		if exists_any "$cand" && ! is_geforce_sriov_link "$cand"; then
			printf '%s\n' "$cand"
			return 0
		fi
	done

	# 4. Live install: check command -v gs and every directory in PATH.
	found=$(command -v gs 2>/dev/null || true)
	case "$found" in
		/*)
			if [ "$found" != "$gs_link" ] && ! is_geforce_sriov_link "$found"; then
				printf '%s\n' "$found"
				return 0
			fi
			;;
	esac

	remaining=${PATH:-}
	while [ -n "$remaining" ]; do
		case $remaining in
			*:*)
				d=${remaining%%:*}
				remaining=${remaining#*:}
				;;
			*)
				d=$remaining
				remaining=
				;;
		esac
		[ -n "$d" ] || continue
		cand="${d%/}/gs"
		if [ "$cand" != "$gs_link" ] && [ -f "$cand" ] && [ -x "$cand" ] && ! is_geforce_sriov_link "$cand"; then
			printf '%s\n' "$cand"
			return 0
		fi
	done

	return 1
}

do_install() {
	mkdir -p "$dst_dir"

	# Always install collision-free short alias gsriov -> geforce-sriov unless occupied by a foreign file.
	gsriov_link="$dst_dir/gsriov"
	if ! exists_any "$gsriov_link"; then
		ln -s geforce-sriov "$gsriov_link"
	elif is_geforce_sriov_link "$gsriov_link"; then
		rm -f "$gsriov_link"
		ln -s geforce-sriov "$gsriov_link"
	else
		printf 'geforce-sriov install: existing %s is not a geforce-sriov symlink; keeping it untouched\n' "$gsriov_link"
	fi

	# Install gs -> geforce-sriov only when no foreign gs (such as Ghostscript) exists.
	gs_link="$dst_dir/gs"
	if foreign=$(find_foreign_gs); then
		# If our own previous gs symlink would now shadow a foreign gs elsewhere, remove our symlink.
		if [ "$foreign" != "$gs_link" ] && is_geforce_sriov_link "$gs_link"; then
			rm -f "$gs_link"
		fi
		printf "geforce-sriov install: existing gs detected at %s (such as Ghostscript); skipping %s alias (use 'gsriov' or 'geforce-sriov' instead)\n" \
			"$foreign" "$gs_link"
		return 0
	fi

	if is_geforce_sriov_link "$gs_link"; then
		rm -f "$gs_link"
	fi
	if ! exists_any "$gs_link"; then
		ln -s geforce-sriov "$gs_link"
	fi
}

do_uninstall() {
	for alias_name in gs gsriov; do
		link_path="$dst_dir/$alias_name"
		if is_geforce_sriov_link "$link_path"; then
			rm -f "$link_path"
		fi
	done
}

case "$action" in
	install)   do_install ;;
	uninstall) do_uninstall ;;
	*)
		echo "Usage: $0 <install|uninstall> <DESTDIR> <BINDIR>" >&2
		exit 2
		;;
esac
