#!/bin/sh
# SPDX-License-Identifier: MIT
# geforce-sriov @VERSION@: kernel upgrade hook.
# Invokes `geforce-sriov rebuild --kernel <rel>` and ALWAYS exits 0 so package
# managers (apt, dnf/kernel-install, pacman) never fail on a driver rebuild issue.

kernel=${1:-}
cli=@BINDIR@/geforce-sriov
state=@STATE@
failed=$state/kernel-hook-failed
logs=$state/kernel-hook-logs

case $kernel in ''|.*|*/*) exit 0 ;; esac
[ -x "$cli" ] && [ -f "$state/driver-build" ] || exit 0

say() {
    printf 'geforce-sriov: %s\n' "$*" >&2
    logger -t geforce-sriov-kernel-hook -- "$*" >/dev/null 2>&1 || true
}

stock_module() {
    [ "$(modinfo -k "$1" -F vermagic nvidia 2>/dev/null | awk '{print $1}')" = "$1" ]
}

if [ "$kernel" = --retry ]; then
    current=$(sed -n 's/^kernel=//p' "$state/driver-build" 2>/dev/null)
    for dir in /lib/modules/*/; do
        k=${dir%/}
        k=${k##*/}
        case $k in ''|'*'|.*) continue ;; esac
        [ -f "/lib/modules/$k/build/Makefile" ] || continue
        [ -e "/boot/vmlinuz-$k" ] || [ -e "/lib/modules/$k/vmlinuz" ] || continue
        if { [ "$k" = "$current" ] || [ -e "$state/driver-builds/$k" ]; } && stock_module "$k"; then
            continue
        fi
        GS_HOOK_RETRY=1 sh "$0" "$k" || :
    done
    exit 0
fi

if [ ! -f "/lib/modules/$kernel/build/Makefile" ]; then
    mkdir -p "$failed" 2>/dev/null
    printf 'the headers of kernel %s are not installed; install them, then run: sudo geforce-sriov rebuild --kernel %s\n' \
        "$kernel" "$kernel" >"$failed/$kernel" 2>/dev/null
    say "headers for kernel $kernel are not installed; install them, then run: sudo geforce-sriov rebuild --kernel $kernel"
    exit 0
fi

limit=
if command -v timeout >/dev/null 2>&1; then
    limit="timeout 3600"
fi

if ! stock_module "$kernel" && command -v dkms >/dev/null 2>&1; then
    mkdir -p "$logs" 2>/dev/null
    say "asking DKMS to build stock NVIDIA module for kernel $kernel"
    # shellcheck disable=SC2086
    $limit dkms autoinstall -k "$kernel" >"$logs/$kernel.dkms.log" 2>&1 </dev/null || :
fi

mkdir -p "$logs" 2>/dev/null
log=$logs/$kernel.log
say "building NVIDIA module for kernel $kernel (geforce-sriov rebuild --kernel $kernel); log: $log"

tries=0
max=5
[ -z "${GS_HOOK_RETRY:-}" ] || max=0
while :; do
    # shellcheck disable=SC2086
    $limit "$cli" rebuild --kernel "$kernel" >"$log" 2>&1 </dev/null
    rc=$?
    [ "$rc" -eq 4 ] && [ "$tries" -lt "$max" ] || break
    tries=$((tries + 1))
    sleep 10
done

if [ "$rc" -eq 4 ] && [ -n "${GS_HOOK_RETRY:-}" ]; then
    say "another geforce-sriov process is running; the next package run will retry"
    exit 0
fi

logger -t geforce-sriov-kernel-hook -f "$log" >/dev/null 2>&1 || true
if [ "$rc" -eq 0 ]; then
    rm -f "$failed/$kernel" 2>/dev/null
    say "NVIDIA module for kernel $kernel is built (details: $log)"
else
    mkdir -p "$failed" 2>/dev/null
    printf 'exit %s at %s; see %s\n' "$rc" "$(date '+%Y-%m-%d %H:%M:%S')" "$log" >"$failed/$kernel" 2>/dev/null
    say "building NVIDIA module for kernel $kernel failed (exit $rc); see $log, then run: sudo geforce-sriov rebuild --kernel $kernel"
fi
exit 0
