#!/bin/sh
# SPDX-License-Identifier: MIT
# `make verify`: the offline check of the package before every commit, in about a minute. make builds first; this runs, in order,
#   1. tests/test_verify         the host matrix (every combination of Ada, Blackwell and Ampere cards, selected or not:
#                                setup and status), the Blackwell VF-fit
#                                property, and the staged install / reinstall / installed copy / uninstall cycle on a fake root
#   2. tests/test_lifecycle      the sections that cover install, install --device, setup, status, report and uninstall
#   3. tests/test_devices        the device table
#   4. the patchers              apply and revert of the closed byte patches (a property over generated files)
# Nothing here touches the host: every root is a temporary directory, every host a fixture. A section that matches no
# check fails (a renamed section must not drop out of the verify silently).
set -eu

here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
repo=$(CDPATH='' cd -- "$here/.." && pwd)
cd "$repo"
GS_CLI=$repo/geforce-sriov
GS_SRC=$repo
export GS_CLI GS_SRC
failed=0
start=$(date +%s)

# step NAME COMMAND...: runs it, prints its last line and its time; a failure prints its output.
step() {
	name=$1
	shift
	t0=$(date +%s)
	out=$("$@" 2>&1) && rc=0 || rc=$?
	t1=$(date +%s)
	last=$(printf '%s\n' "$out" | awk 'NF { l = $0 } END { print l }')
	if [ "$rc" -ne 0 ]; then
		printf '%s\n' "$out" | awk '/^FAIL|^test_|FAIL:|failed|refused|error/' | head -n 60
		failed=$((failed + 1))
		printf 'verify: FAIL %-34s %3ss  %s\n' "$name" "$((t1 - t0))" "$last"
		return 0
	fi
	case $last in
	*" 0 checks,"* | *"; skipped"* | *"is missing; skipped"*)
		failed=$((failed + 1))
		printf 'verify: FAIL %-34s %3ss  nothing was checked: %s\n' "$name" "$((t1 - t0))" "$last"
		return 0
		;;
	esac
	printf 'verify: ok   %-34s %3ss  %s\n' "$name" "$((t1 - t0))" "$last"
}

# The sections of test_lifecycle that carry the lifecycle: one name per line, each a part of the name of the test function
# (test_lifecycle runs every test whose name contains it). A new section is one line here.
lifecycle_sections='
install_select
first_install
package_copy
package_stack
rebuild
setup_
uninstall_empty_dirs
report_command
report_redact
percard
cli_smoke
start_timeout
'

# The activation scenarios (vf_pin, the window step, the scheduler, per-card) run in the unfiltered test_lifecycle of make check, not here.
step 'test_verify (matrix, fit, stage cycle)' ./tests/test_verify
for s in $lifecycle_sections; do
	step "test_lifecycle $s" ./tests/test_lifecycle "$s"
done
step 'test_uniform (every generation the same)' ./tests/test_uniform
step 'test_lifecycle_fix (install and uninstall lifecycle)' ./tests/test_lifecycle_fix
step 'test_vm (VM readers, mappings, lint, vm command)' ./tests/test_vm
step 'test_cardview (status table, card view)' ./tests/test_cardview
step 'test_devices' ./tests/test_devices
step 'test_window (bridge-window rule)' ./tests/test_window
# test_patch_ada (about 40 s of its own) stays in make check.
step 'test_patch (apply and revert)' ./tests/test_patch

printf 'verify: %s in %ss\n' "$([ "$failed" -eq 0 ] && echo 'all steps passed' || echo "$failed step(s) FAILED")" "$(($(date +%s) - start))"
[ "$failed" -eq 0 ]
