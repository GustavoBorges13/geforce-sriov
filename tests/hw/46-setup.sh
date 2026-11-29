#!/bin/bash
# Step 46: the interactive `geforce-sriov setup` on the real host. Setup runs on a real terminal (`expect`
# gives it one) and is answered as a person answers it; the checks read what the host then holds. Four phases, a cold boot between
# phases where the change needs one:
#   first:    a first install on a clean host (an Ada card): one Enter on the plan screen, the license
#             typed as yes, the equivalent command printed. The units are enabled. Asks for the cold boot.
#   boot:     after that boot, setup again: Keep (check exits 0, nothing is installed again, "Every selected VF is ready"), then
#             Change through Customize: the vGPU type of the Ada card. The type is applied at activation with no power cycle:
#             `check` exits 0, every VF a VM names reads the new type, and every other VF reads 0 (D147).
#   change:   Customize changes the VF count of the Ada card (a full power cycle). Asks for the cold boot; the next `boot`
#             run sees the new count.
#   refuse:   with another version (0.4.x) installed: setup refuses before any change, names the installed version's uninstall,
#             and the installed files stay as they were. There is no upgrade path: its uninstall, a reboot, then `first`.
# SRC050 is the unpacked, built 0.5.0 tree (GS_SRC050, default $HW_WORK/rel050/geforce-sriov-0.5.0): setup runs from there for an install.
# Types: SETUP_ALT_TYPE is the vGPU type the boot phase switches the Ada card to (it must be one the card lists; the dry run
# only prints it). VF count: SETUP_VFS_NEW (default 3). Card addresses come from common.sh (ADA, BW), overridable with GS_ADA, GS_BW.
# Dry mode (DRY=1, GS_DRY_DIR=<scratch>) prints every command and "CHECK name :: condition" and acts on nothing;
# tests/hw/test-hw-dry.sh compares that output with tests/hw/fixtures/setup-*.expected.
# Run on the host as root: bash tests/hw/46-setup.sh first   (the lab settings come from lab-env.sh)
. "$(dirname "$0")/common.sh"
PHASE=${1:-}
case $PHASE in first|boot|change|refuse) ;; *) echo "usage: $0 first|boot|change|refuse" >&2; exit 2 ;; esac
begin_unique 46-setup-$PHASE
EXPECT_VER=${GS_EXPECT_VERSION:-0.5.0}

if [ $DRY = 1 ]; then ADA=${GS_ADA:-0000:04:00.0}; BW=${GS_BW:-0000:03:00.0}; else ADA=${GS_ADA:-$ADA}; BW=${GS_BW:-$BW}; fi
SRC050=${GS_SRC050:-$HW_WORK/rel050/geforce-sriov-0.5.0}
ALT_TYPE=${SETUP_ALT_TYPE:-941}
VFS_NEW=${SETUP_VFS_NEW:-3}

vf_count() { ls -d /sys/bus/pci/devices/$1/virtfn* 2>/dev/null | wc -l; }

# answers NAME 'expect script body': runs setup under a terminal through expect; the transcript is $EV/NAME.txt.
# The body is Tcl: `a "text"` waits for the text, then `s "answer"` types it.
setup_session() { # setup_session NAME SETUP_ARGS... ; the Tcl body is in $TCL
	local n=$1; shift
	run $n - expect -c '
		set timeout 600
		proc a {t} { expect { -- $t {} timeout { puts "\nEXPECT TIMEOUT waiting for: $t"; exit 99 } eof { puts "\nEXPECT EOF waiting for: $t"; exit 98 } } }
		proc s {t} { send -- "$t\r" }
		spawn '"$SRC050"'/geforce-sriov setup '"$*"'
		'"$TCL"'
		expect eof
		catch wait r
		exit [lindex $r 3]'
}

if [ $PHASE = first ]; then
	check "geforce-sriov $EXPECT_VER is the tree" '[ "$('"$SRC050"'/geforce-sriov --version)" = "geforce-sriov $EXPECT_VER" ]'
	check "no VM running" 'vms_stopped'
	check "nothing of the package is installed" '[ ! -e $CFG ] && [ ! -e $STATE/installed-files ]'
	snap before
	statehash before
	TCL='a "Recommended plan"; a "1) Proceed with this plan (default, just press Enter)"; a "\n> "; s ""
		a "Do you accept NVIDIA'"'"'s license"; s "yes"
		a "To repeat this setup without questions, run:"; a "Create a compatibility report now?"; s ""'
	setup_session first-setup --driver-file "$DRV"
	check "setup exited 0" '[ "$(cat $EV/first-setup.rc)" = 0 ]'
	has first-setup 'Recommended plan'
	has first-setup 'To repeat this setup without questions, run:'
	has first-setup 'sudo geforce-sriov setup --no-prompt'
	hasnt first-setup 'EXPECT (TIMEOUT|EOF)'
	check "one question before the first step" '[ "$(sed -n "1,/== install --dry-run/p" $EV/first-setup.txt | grep -c "^> ")" = 1 ]'
	check "units enabled" 'systemctl is-enabled --quiet geforce-sriov-livepatch && systemctl is-enabled --quiet geforce-sriov-activate'
	check "config names the card" 'grep -q "^bdfs=.*$ADA" $CFG'
	snap installed
	stopcheck
	nextboot "setup first: the install needs a full power off and on"
	finish
	exit $?
fi

if [ $PHASE = boot ]; then
	check "this boot differs from the boot that asked for the power cycle" '[ "$(cat $E2E/LAST-REQUEST-BOOT 2>/dev/null)" != "$(bootid)" ]'
	check "no VM running" 'vms_stopped'
	run check-before 0 geforce-sriov check
	snap before
	statehash before
	# Keep: the host is settled, setup only checks.
	TCL='a "This host is set up"; a "1) Keep these settings and check that every VF is ready (default, just press Enter)"; a "\n> "; s ""
		a "Every selected VF is ready."; a "Create a compatibility report now?"; s ""'
	setup_session keep
	check "keep exited 0" '[ "$(cat $EV/keep.rc)" = 0 ]'
	hasnt keep '== install'
	check "keep changed nothing on the host" '[ "$(statehash after-keep)" = "$(statehash before)" ]'
	# Change: the vGPU type of the Ada card through Customize. Every page is answered; only the type differs.
	TCL='a "2) Change settings"; s "2"
		a "GPU '"$ADA"'"; a "How many VFs should it present?"; s ""
		a "Which vGPU type should each VF of this card use?"; s "'"$ALT_TYPE"'"
		a "How should VMs share the GPU'"'"'s time?"; s ""
		a "Show advanced settings?"; s ""
		a "This change needs:"; a "vGPU type of '"$ADA"'"; a "\n> "; s "1"
		a "Create a compatibility report now?"; s ""'
	setup_session change-type
	check "change exited 0" '[ "$(cat $EV/change-type.rc)" = 0 ]'
	has change-type 'vGPU type of .*: stop its VMs; activate applies it, no reboot'
	run check-after 0 geforce-sriov check
	check "the config holds the type of the card" 'grep -q "^type.$ADA=$ALT_TYPE\$" $CFG'
	check "every VF of the Ada card that a VM names reads the new type, the others none" 'vf_types_by_use '"$ALT_TYPE"' $ADA'
	snap changed
	stopcheck
	finish
	exit $?
fi

if [ $PHASE = change ]; then
	check "this boot differs from the boot that asked for the power cycle" '[ "$(cat $E2E/LAST-REQUEST-BOOT 2>/dev/null)" != "$(bootid)" ]'
	check "no VM running" 'vms_stopped'
	snap before
	TCL='a "2) Change settings"; s "2"
		a "GPU '"$ADA"'"; a "How many VFs should it present?"; s "'"$VFS_NEW"'"
		a "Which vGPU type should each VF of this card use?"; s ""
		a "How should VMs share the GPU'"'"'s time?"; s ""
		a "Show advanced settings?"; s ""
		a "needs a reboot"; a "\n> "; s "1"
		a "Create a compatibility report now?"; s ""'
	setup_session change-vfs
	check "change exited 0" '[ "$(cat $EV/change-vfs.rc)" = 0 ]'
	has change-vfs 'VF count of .* to '"$VFS_NEW"'\): .*needs a reboot'
	check "the config holds the count of the card" 'grep -q "^vfs.$ADA=$VFS_NEW\$" $CFG'
	snap changed
	stopcheck
	nextboot "setup change: the VF count is read when the livepatch loads"
	finish
	exit $?
fi

# ---- phase refuse: another version (0.4.x) is installed ----
check "geforce-sriov 0.4.x is installed (its format stamp)" 'grep -q "^0\.4\." $STATE/format 2>/dev/null'
check "no VM running" 'vms_stopped'
snap before
statehash before
TCL=''
setup_session refuse
check "setup refused (exit not 0)" '[ "$(cat $EV/refuse.rc)" != 0 ]'
has refuse 'another version of geforce-sriov than .* is installed'
has refuse 'sudo geforce-sriov uninstall'
hasnt refuse 'EXPECT (TIMEOUT|EOF)'
statehash after
check "nothing changed: the earlier version's files and stamp are still there" '[ -e $STATE/installed-files ] && grep -q "^0\.4\." $STATE/format && cmp -s $EV/state-before.txt $EV/state-after.txt'
stopcheck
finish
