#!/bin/sh
# SPDX-License-Identifier: MIT
# Sourced library; no commands run on import. ELF lookups for the driver step's
# check of the patch sites in a built module. Every result comes from the files the caller names; nothing
# here loads a module or touches a device. ABI and CRC checking is the patch
# tool's `abi-check`, not this library.
#
# gs_elf_sections FILE
#   Print "index name address offset" for every section.
# gs_elf_symbol FILE NAME
#   Print "value size section" for a unique defined symbol. Return 1 when it is
#   absent and 3 when it is defined more than once.
# gs_elf_bytes FILE OFFSET COUNT
#   Print COUNT bytes as lowercase hex, no separators.

gs_elf_refuse() {
	printf 'ELF check: %s\n' "$*" >&2
	return 3
}

# Print "index name address offset" for every section of FILE. readelf pads a
# one-digit index inside the brackets, so both bracket forms are accepted.
gs_elf_sections() {
	readelf -SW -- "$1" 2>/dev/null | awk '
		$1 == "[" { i = $2; sub(/\]$/, "", i); print i, $3, $5, $6; next }
		$1 ~ /^\[[0-9]+\]$/ { i = $1; gsub(/[][]/, "", i); print i, $2, $4, $5 }
	'
}

gs_elf_symbol() (
	[ "$#" -eq 2 ] || { gs_elf_refuse 'symbol lookup requires FILE NAME'; exit 3; }
	rows=$(readelf -sW -- "$1" 2>/dev/null | awk -v want="$2" '
		$8 == want && $7 != "UND" && $7 != "ABS" { print $2, $3, $7 }')
	[ -n "$rows" ] || exit 1
	[ "$(printf '%s\n' "$rows" | wc -l)" -eq 1 ] ||
		{ printf 'ELF check: symbol %s is defined more than once in %s\n' "$2" "$1" >&2; exit 3; }
	printf '%s\n' "$rows"
)

gs_elf_bytes() {
	[ "$#" -eq 3 ] || { gs_elf_refuse 'byte read requires FILE OFFSET COUNT'; return 3; }
	od -An -tx1 -j "$2" -N "$3" -- "$1" 2>/dev/null | tr -d ' \n'
}

