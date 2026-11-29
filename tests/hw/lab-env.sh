#!/bin/bash
# SPDX-License-Identifier: MIT
# Sourced by common.sh and smoke040.sh: loads the lab settings (VM ids, guest addresses, directories) from an untracked
# file, so none of them is in the repository. The file is tests/hw/lab.env (git-ignored), or the one GS_LAB_ENV names.
# Copy tests/hw/lab.env.example to tests/hw/lab.env and edit it; the example documents every key.
hw_env=${GS_LAB_ENV:-$(dirname "${BASH_SOURCE[0]}")/lab.env}
if [ ! -r "$hw_env" ]; then
	echo "no lab settings: $hw_env is missing. Copy tests/hw/lab.env.example to tests/hw/lab.env and edit it (or set GS_LAB_ENV)." >&2
	exit 2
fi
. "$hw_env"
for k in HW_ROOT HW_WORK HW_EVIDENCE HW_INPUTS HW_TOOLS HW_ADA_VMS HW_ADA_WIN HW_AMP_VMS HW_AMP_LINUX HW_AMP_WIN HW_LEGACY_VMS HW_GUEST_ADDRS HW_GUEST_IFACE HW_GUEST_CUDA_PROBE HW_BOOT_HINT HW_HALT_HINT; do
	[ -n "${!k:-}" ] || { echo "$hw_env: $k is not set (see tests/hw/lab.env.example)" >&2; exit 2; }
done
declare -A G=()
for kv in $HW_GUEST_ADDRS; do G[${kv%%=*}]=${kv#*=}; done
