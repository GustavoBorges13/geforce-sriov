#!/bin/sh
# SPDX-License-Identifier: MIT
# Run every job of .github/workflows/ci.yml on this host, in Docker, for one commit.
#
#   tests/ci-local.sh [<commit>] [job...]
#
# <commit> defaults to HEAD of the repository this script lives in. It is exported with
# git archive into a fresh directory under /tmp, so the working tree is never touched and
# an uncommitted change is never tested by mistake. Jobs: gcc clang sanitizers shell units
# module (default: all of them, in that order). Exit status is 0 only if every job passed.
#
# Images (both labeled gs-local-ci=1, built once, reused):
#   gs-local-ci:ubuntu  ubuntu:24.04 (the runner of ci.yml) + gcc, clang, shellcheck, dash, systemd, PowerShell 7.
#   gs-local-ci:kmod    debian:trixie + gcc + the Proxmox kernel headers of the RUNNING kernel
#                       (or, if that package is gone, the newest 7.0.x one; a notice says so).
# Nothing is installed on the host and no job loads a module or touches a PCI device.
# Remove the images with:  docker rmi gs-local-ci:ubuntu gs-local-ci:kmod
set -eu

here=$(cd "$(dirname "$0")/.." && pwd)
commit=HEAD
case "${1:-}" in ''|gcc|clang|sanitizers|shell|units|module) ;; *) commit=$1; shift ;; esac
[ "$#" -gt 0 ] || set -- gcc clang sanitizers shell units module

command -v docker >/dev/null || { echo "ci-local: docker is required" >&2; exit 2; }
sha=$(git -C "$here" rev-parse --short=12 "$commit^{commit}")
mkdir -p /tmp/ci-local
work=$(mktemp -d "/tmp/ci-local/$sha.XXXXXX")
trap 'rm -rf "$work"' EXIT INT TERM
mkdir "$work/src"
git -C "$here" archive "$commit" | tar -x -C "$work/src"
echo "ci-local: commit $sha exported to $work/src"

ubuntu_img=gs-local-ci:ubuntu
kmod_img=gs-local-ci:kmod
kver=$(uname -r)

build_ubuntu() {
	docker image inspect "$ubuntu_img" >/dev/null 2>&1 && return 0
	echo "ci-local: building $ubuntu_img"
	docker build --label gs-local-ci=1 -t "$ubuntu_img" - <<'EOF'
FROM ubuntu:24.04
ENV DEBIAN_FRONTEND=noninteractive
# powershell: the runner image of GitHub has it, and the Windows guest-tools suites run the real .ps1 files under pwsh.
RUN apt-get update && apt-get install -y --no-install-recommends \
	build-essential clang shellcheck dash systemd kmod git patch python3 ca-certificates curl \
	&& curl -fsSL https://packages.microsoft.com/config/ubuntu/24.04/packages-microsoft-prod.deb -o /tmp/ms.deb \
	&& dpkg -i /tmp/ms.deb && rm /tmp/ms.deb && apt-get update && apt-get install -y --no-install-recommends powershell \
	&& rm -rf /var/lib/apt/lists/*
EOF
}

build_kmod() {
	docker image inspect "$kmod_img" >/dev/null 2>&1 && return 0
	echo "ci-local: building $kmod_img for $kver"
	docker build --label gs-local-ci=1 --build-arg KVER="$kver" -t "$kmod_img" - <<'EOF'
FROM debian:trixie
ARG KVER
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
	build-essential make gcc bc flex bison libelf-dev libssl-dev kmod curl ca-certificates gnupg \
	&& curl -fsSL -o /usr/share/keyrings/proxmox-archive-keyring.gpg \
	   https://enterprise.proxmox.com/debian/proxmox-archive-keyring-trixie.gpg \
	&& echo "deb [signed-by=/usr/share/keyrings/proxmox-archive-keyring.gpg] http://download.proxmox.com/debian/pve trixie pve-no-subscription" \
	   > /etc/apt/sources.list.d/pve.list \
	&& apt-get update \
	&& if apt-get install -y --no-install-recommends "proxmox-headers-$KVER"; then \
	     echo "$KVER" > /headers-version; \
	   else \
	     pkg=$(apt-cache search --names-only '^proxmox-headers-7\.0\.[0-9]+-[0-9]+-pve$' | cut -d' ' -f1 | sort -V | tail -n1); \
	     echo "NOTICE: proxmox-headers-$KVER unavailable, using $pkg" >&2; \
	     apt-get install -y --no-install-recommends "$pkg" && echo "${pkg#proxmox-headers-}" > /headers-version; \
	   fi \
	&& rm -rf /var/lib/apt/lists/*
EOF
}

# A throwaway container per job; the user-namespace test needs unconfined seccomp and AppArmor.
run_ubuntu() {
	docker run --rm --label gs-local-ci=1 --user "$(id -u):$(id -g)" -e HOME=/tmp --tmpfs /tmp:exec,mode=1777 --security-opt seccomp=unconfined --security-opt apparmor=unconfined \
		-v "$work/src:/src" -w /src -e GS_TEST_REQUIRE_NS=1 "$ubuntu_img" sh -ec "$1"
}

job_userspace() { # $1 = gcc|clang
	run_ubuntu '
cc='"$1"'
RUNNER_TEMP=/tmp/rt; mkdir -p "$RUNNER_TEMP"
make CC=$cc
make CC=$cc test
make CC=$cc install DESTDIR="$RUNNER_TEMP/stage" PREFIX=/usr DEVICES=0000:01:00.0
find "$RUNNER_TEMP/stage" -type f | sort
test -x "$RUNNER_TEMP/stage/usr/bin/geforce-sriov"
test -x "$RUNNER_TEMP/stage/usr/bin/geforce-sriov-driver"
test -f "$RUNNER_TEMP/stage/usr/bin/gs-driver-version.sh"
sh "$RUNNER_TEMP/stage/usr/bin/geforce-sriov-driver" --dry-run --kernel ci --source /nonexistent >"$RUNNER_TEMP/plan"
test -s "$RUNNER_TEMP/plan"
"$RUNNER_TEMP/stage/usr/bin/geforce-sriov" install >"$RUNNER_TEMP/again" 2>&1 || true
grep -q "install needs root. Run: sudo geforce-sriov install" "$RUNNER_TEMP/again"
! grep -q "run make first" "$RUNNER_TEMP/again"
test -f "$RUNNER_TEMP/stage/usr/src/geforce-sriov-0.5.0/dkms.conf"
test -f "$RUNNER_TEMP/stage/usr/src/geforce-sriov-0.5.0/include/gs_devices.h"
grep -qx "bdfs=0000:01:00.0" "$RUNNER_TEMP/stage/etc/geforce-sriov/config"
./geforce-sriov --version'
}

job_sanitizers() {
	run_ubuntu '
SAN="-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer"
TESTS="tests/test_lifecycle tests/test_devices tests/test_contracts tests/test_patch tests/test_patch_ada tests/test_modcheck tests/test_insn_find tests/test_verify"
make hook
make CFLAGS="$SAN" geforce-sriov driver/geforce-sriov-patch $TESTS
export UBSAN_OPTIONS=print_stacktrace=1
for t in $TESTS; do
	echo "== $t"
	GS_CLI="$PWD/geforce-sriov" GS_SRC="$PWD" "./$t"
done'
}

job_shell() {
	run_ubuntu '
shellcheck -x --source-path=SCRIPTDIR -S warning scripts/*.sh tests/fixtures-driver/*.sh
for f in scripts/*.sh tests/fixtures-driver/*.sh; do dash -n "$f"; done'
}

job_units() {
	run_ubuntu '
RUNNER_TEMP=/tmp/rt; mkdir -p "$RUNNER_TEMP"
make install DESTDIR="$RUNNER_TEMP/stage" PREFIX=/usr DEVICES=0000:01:00.0
stage="$RUNNER_TEMP/stage"
mkdir "$RUNNER_TEMP/units"
for u in "$stage"/etc/systemd/system/geforce-sriov-*.service; do
	sed "s|/usr/bin/geforce-sriov|$stage/usr/bin/geforce-sriov|g" "$u" >"$RUNNER_TEMP/units/$(basename "$u")"
done
test -f "$RUNNER_TEMP/units/geforce-sriov-livepatch.service"
test -f "$RUNNER_TEMP/units/geforce-sriov-activate.service"
test -f "$RUNNER_TEMP/units/geforce-sriov-activate-finish.service"
systemd-analyze verify "$RUNNER_TEMP"/units/*.service'
}

job_module() {
	docker run --rm --label gs-local-ci=1 --user "$(id -u):$(id -g)" -e HOME=/tmp -v "$work/src:/src" -w /src "$kmod_img" sh -ec '
echo "kernel headers: $(cat /headers-version) (running kernel: '"$kver"')"
kdir=/usr/src/linux-headers-$(cat /headers-version)
test -d "$kdir"
make module KDIR="$kdir"'
}

status=0
results=
for j in "$@"; do
	case "$j" in
	gcc|clang|sanitizers|shell|units) build_ubuntu ;;
	module) build_kmod ;;
	*) echo "ci-local: unknown job $j" >&2; exit 2 ;;
	esac
	echo "::: job $j"
	t0=$(date +%s)
	# Each job starts from a pristine export, as a fresh runner checkout would.
	rm -rf "$work/src"; mkdir "$work/src"; git -C "$here" archive "$commit" | tar -x -C "$work/src"
	case "$j" in
	gcc|clang) job_userspace "$j" ;;
	*) "job_$j" ;;
	esac && r=PASS || { r=FAIL; status=1; }
	results="$results
$r $j $(( $(date +%s) - t0 ))s"
done
echo "::: summary for $sha$results"
exit "$status"
