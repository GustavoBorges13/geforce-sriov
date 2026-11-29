#!/bin/sh
# SPDX-License-Identifier: MIT
# Builds the guest tools ISO: scripts/build-guest-tools-iso.sh <out.iso>
# Needs sha256sum and xorriso. Every file on the ISO comes from guest-tools/ in git (every file there but the pin,
# iso.sha256: the same files the package installs for the ISO a host builds with NVIDIA's drivers); nothing is downloaded.
# The build is deterministic: the same files in git give the same ISO byte for byte, so
# guest-tools/iso.sha256 can pin it. The pin was made with the xorriso of Ubuntu 24.04, the image
# CI builds in; another xorriso version can differ.
set -eu

# 2026-01-01 00:00:00 UTC. Fixed, so the ISO does not change from one build to the next.
SOURCE_DATE_EPOCH=1767225600
export SOURCE_DATE_EPOCH

die() { echo "build-guest-tools-iso: $*" >&2; exit 1; }

[ $# -eq 1 ] || die "usage: $0 <out.iso>"
out=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
src=$(cd "$(dirname "$0")/../guest-tools" && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT INT TERM

tree=$work/tree
mkdir -p "$tree"
(cd "$src" && find . -type f ! -name '.*' ! -path ./iso.sha256 | LC_ALL=C sort) | while IFS= read -r f; do
	mkdir -p "$tree/$(dirname "$f")"
	cp "$src/$f" "$tree/$f"
done

# Same modes and times everywhere. Rock Ridge (-r) also clears the owner.
find "$tree" -type d -exec chmod 755 {} +
find "$tree" -type f -exec chmod 644 {} +
find "$tree" -exec touch -h -d "@$SOURCE_DATE_EPOCH" {} +

rm -f "$out"
(cd "$tree" && LC_ALL=C xorriso -as mkisofs \
	-volid GSRIOV_TOOLS -appid GEFORCE-SRIOV -publisher GEFORCE-SRIOV -preparer GEFORCE-SRIOV \
	-iso-level 3 -r -J -joliet-long \
	-o "$out" . 2>"$work/xorriso.log") || { cat "$work/xorriso.log" >&2; die "xorriso failed"; }
sha256sum "$out"
