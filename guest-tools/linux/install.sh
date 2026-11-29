#!/bin/sh
# SPDX-License-Identifier: MIT
# The one Linux guest step, as root. It runs once and leaves nothing running: no service, timer, udev rule or startup
# entry of its own.
#   sh install.sh [--yes] [--existing=patch|replace]
#   sh uninstall.sh [--yes] [--keep-driver]           (= install.sh --uninstall ...)
# Install:
#  1. NVIDIA's guest driver. The source is the disc's ../nvidia/linux/NVIDIA-Linux-x86_64-<version>-grid.run when
#     ../nvidia/MANIFEST names it with a matching SHA-256; the tools look nowhere else. No driver installed: the source is
#     installed (asked; --yes installs it). A driver
#     installed: [r]eplace (default when the versions differ), [p]atch it (default when they are equal; no question
#     when it is already patched) or [s]kip; --existing chooses without a question. Replace puts the saved originals
#     back, removes the installed driver (with the package manager when a package installed it, else nvidia-uninstall)
#     and installs the source. Before NVIDIA's installer runs, missing prerequisites (C compiler, make, the running
#     kernel's headers, dkms, the 32-bit C library, python3) are installed with apt, dnf, zypper or pacman after one
#     confirmation that lists the packages, and a running desktop is stopped after one confirmation and started again
#     afterwards. NVIDIA's installer runs with --silent --kernel-module-type=proprietary (NVIDIA's open kernel module
#     cannot work with this host): it registers the module with DKMS when dkms is installed and puts the 32-bit
#     libraries in the folder of the 32-bit C library. An installed open kernel module is replaced with the disc's
#     driver (the default, also with --yes); without a driver on the disc, or with patch or skip, the run stops (exit 1).
#     When NVIDIA's installer fails on a kernel header the guest kernel no longer has, the message says which kernel
#     to use. With the driver in place, the execute bit NVIDIA's installer leaves off its DKMS source's pahole.sh is set.
#  2. Every driver file is checked against driver-rows.tsv before anything changes: when one does not match, nothing
#     changes (all or nothing).
#  3. The driver setting (one modprobe line, then the initramfs).
#  4. The driver files, one question for the set.
# Uninstall: removes NVIDIA's guest driver unless --keep-driver (asked without --yes), puts the saved driver files back
# and removes the setting.
# A second run changes nothing. Messages are the same with --yes, as a log.
# Exit: 0 done, 1 failed, 2 usage, 3 driver version not supported (the setting step still ran); NVIDIA's installer's
# exit code when it fails.
# Test overrides: GS_MODPROBE_DIR, GS_PCI_DIR, GS_DISC_DIR,
# GS_PKG (apt, dnf, zypper, pacman or none), GS_KERNEL, GS_MODULES_DIR, GS_PREREQ_PATH (where the build tools are
# looked up), GS_SESSION_TYPE, GS_SYSMOD, GS_INSTALLER_LOG, GS_USR_SRC, and those of driver-files.sh.
set -u
PATH=$PATH:/usr/sbin:/sbin   # update-initramfs and ldconfig, also when root's PATH lacks them (Debian's su)
here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
conf=${GS_MODPROBE_DIR:-/etc/modprobe.d}/nvidia-vgpu-guest.conf
disc=${GS_DISC_DIR:-$here/../nvidia}
state=${GS_STATE_DIR:-/var/lib/geforce-sriov/driver-file}
kver=${GS_KERNEL:-$(uname -r)}
moddir=${GS_MODULES_DIR:-/lib/modules}
ilog=${GS_INSTALLER_LOG:-/var/log/nvidia-installer.log}
usrsrc=${GS_USR_SRC:-/usr/src}

die() { echo "install: $1" >&2; exit "${2:-1}"; }
usage="usage: install.sh [--yes] [--existing=patch|replace]   (uninstall: uninstall.sh [--yes] [--keep-driver])"
openmsg="NVIDIA's open kernel module is installed, and this host needs NVIDIA's proprietary kernel module; the driver, \
its files and the setting were not changed. Run install.sh again with --existing=replace from a disc that carries \
NVIDIA's guest driver, or remove the driver (nvidia-uninstall) and install it with: \
sh NVIDIA-Linux-x86_64-<version>-grid.run --dkms --kernel-module-type=proprietary"

un=0 all=0 yes=0 keep=0 existing=''
for a in "$@"; do
	case $a in
	--uninstall) un=1 ;;
	--yes) all=1 yes=1 ;;
	--keep-driver) keep=1 ;;
	--existing=patch | --existing=replace) existing=${a#--existing=} ;;
	*) die "$usage" 2 ;;
	esac
done
{ [ "$un" = 1 ] && [ -n "$existing" ]; } || { [ "$un" = 0 ] && [ "$keep" = 1 ]; } && die "$usage" 2

applied='' skipped='' kept='' notes='' restart=0 reload=0 rc=0
note() { printf '%s\n' "$*"; }
add() { eval "$1=\"\${$1}  - \$2
\""; }

# ask <what is lost when skipped>: y -> 0, n -> 1, a -> 0 and no more questions. End of input counts as no.
ask() {
	[ "$all" = 1 ] && return 0
	verb=Apply
	[ "$un" = 1 ] && verb=Undo
	while :; do
		printf '%s this step? [y]es / [n]o / [a]ll: ' "$verb"
		read -r ans || { echo; ans=n; }
		case $ans in
		y | Y | yes) return 0 ;;
		a | A | all) all=1; return 0 ;;
		n | N | no) note "Skipped. $1"; return 1 ;;
		esac
	done
}

# yn <question>: Enter or y -> 0, anything else or end of input -> 1; --yes answers yes.
yn() {
	if [ "$yes" = 1 ]; then note "$1 [Y/n] yes (--yes)"; return 0; fi
	printf '%s [Y/n] ' "$1"
	read -r ans || { echo; ans=n; }
	case $ans in '' | y | Y | yes) return 0 ;; esac
	return 1
}

rebuild_initramfs() {   # a failed rebuild is reported (exit code 1) and the run goes on
	if command -v update-initramfs >/dev/null 2>&1; then set -- update-initramfs -u
	elif command -v dracut >/dev/null 2>&1; then set -- dracut -f
	elif command -v mkinitcpio >/dev/null 2>&1; then set -- mkinitcpio -P
	else note "No update-initramfs, dracut or mkinitcpio found: if this guest loads nvidia from an initramfs, rebuild it yourself."; return 0
	fi
	"$@" && return 0
	note "'$*' failed: run it again yourself before you restart the VM."
	add skipped "initramfs rebuild ('$*' failed)"
	rc=1
}

driver_files() { sh "$here/driver-files.sh" "$@"; }
installed_version() { sh "$here/driver-file.sh" version 2>/dev/null; }

# ---- where NVIDIA's installer comes from: this disc only

# disc_driver: sets src and srcver to the disc's Linux driver when ../nvidia/MANIFEST names it and its SHA-256 matches.
disc_driver() {
	[ -r "$disc/MANIFEST" ] || return 0
	line=$(awk -F'\t' '$1 == "linux" { print $2 "\t" $3; exit }' "$disc/MANIFEST")
	[ -n "$line" ] || return 0
	v=${line%%	*} s=${line#*	}
	f=$disc/linux/NVIDIA-Linux-x86_64-$v-grid.run
	[ -f "$f" ] || { note "$disc/MANIFEST names $f, which is not on the disc."; return 0; }
	[ "$(sha256sum -- "$f" | cut -d' ' -f1)" = "$s" ] ||
		{ note "$f does not match the SHA-256 in $disc/MANIFEST; it is not used."; return 0; }
	src=$f srcver=$v
}

# ---- the package manager: prerequisites and a driver that a package installed

pkg_family() {
	if [ -n "${GS_PKG:-}" ]; then printf '%s\n' "$GS_PKG"; return; fi
	for m in apt-get:apt dnf:dnf zypper:zypper pacman:pacman; do
		command -v "${m%%:*}" >/dev/null 2>&1 && { printf '%s\n' "${m#*:}"; return; }
	done
	echo none
}

have() { (PATH=${GS_PREREQ_PATH:-$PATH}; command -v "$1") >/dev/null 2>&1; }
has_libc32() { ldconfig -p 2>/dev/null | awk '$1 == "libc.so.6" && $2 == "(libc6)" { f = 1 } END { exit !f }'; }

# missing_prereqs <driver>: sets miss (what is missing, for people) and pkgs (the packages of $fam that provide it).
# python3 always (the driver file step needs it); with <driver> 1 also what NVIDIA's installer needs.
missing_prereqs() {
	miss='' pkgs='' i386=0
	need() { miss="$miss${miss:+, }$1"; pkgs="$pkgs $2"; }
	if ! have python3; then
		case $fam in pacman) need python3 python ;; *) need python3 python3 ;; esac
	fi
	[ "$1" = 1 ] || return 0
	if ! have cc && ! have gcc || ! have make; then
		case $fam in apt) need "a C compiler and make" build-essential ;; pacman) need "a C compiler and make" base-devel ;;
		*) need "a C compiler and make" "gcc make" ;; esac
	fi
	if [ ! -f "$moddir/$kver/build/Makefile" ]; then
		case $fam in
		apt) h=linux-headers-$kver ;;
		dnf) h=kernel-devel-$kver ;;
		zypper) h=kernel-${kver##*-}-devel ;;   # the kernel flavour: 6.4.0-150600.23-default -> kernel-default-devel
		pacman) h=$(pacman -Qoq -- "$moddir/$kver/vmlinuz" 2>/dev/null || echo linux)-headers ;;
		*) h=- ;;
		esac
		need "the headers of the running kernel $kver" "$h"
	fi
	have dkms || need dkms dkms
	if ! has_libc32; then
		case $fam in
		apt) h='libc6:i386'; dpkg --print-foreign-architectures 2>/dev/null | grep -qx i386 || i386=1 ;;
		dnf) h=glibc.i686 ;;
		zypper) h=glibc-32bit ;;
		pacman) h=lib32-glibc ;;
		*) h=- ;;
		esac
		need "the 32-bit C library (for 32-bit programs)" "$h"
	fi
}

pm_line() {   # the commands pm_install runs, for the question
	case $fam in
	apt) [ "$i386" = 0 ] || printf 'dpkg --add-architecture i386; '; printf 'apt-get update; apt-get install -y%s' "$pkgs" ;;
	dnf) printf 'dnf install -y%s' "$pkgs" ;;
	zypper) printf 'zypper -n install%s' "$pkgs" ;;
	pacman) printf 'pacman -S --needed --noconfirm%s' "$pkgs" ;;
	esac
}

pm_install() {
	# shellcheck disable=SC2086
	case $fam in
	apt) { [ "$i386" = 0 ] || dpkg --add-architecture i386; } && apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y $pkgs ;;
	dnf) dnf install -y $pkgs ;;
	zypper) zypper -n install $pkgs ;;
	pacman) pacman -S --needed --noconfirm $pkgs ;;
	esac
}

# prerequisites <driver>: 0 when nothing is missing or the missing packages were installed after one confirmation.
prerequisites() {
	missing_prereqs "$1"
	[ -n "$miss" ] || return 0
	note
	note "Step: prerequisites"
	note "Missing: $miss."
	if [ "$fam" = none ]; then
		note "No apt, dnf, zypper or pacman found: install them with your package manager, then run this again. Nothing was changed."
		return 1
	fi
	note "Changes: installs these packages:$pkgs"
	note "Runs: $(pm_line)"
	yn "Install them now?" || { note "Install them yourself, then run this again. Nothing was changed."; return 1; }
	pm_install || { note "Installing the packages failed (see above). Nothing else was changed."; return 1; }
	add applied "packages installed:$pkgs"
	missing_prereqs "$1"
	[ -n "$miss" ] || return 0
	case $miss in
	*"headers of the running kernel"*)
		note "The headers of the running kernel $kver are still not installed: the package manager offers only those of a newer kernel."
		note "Update the system, restart the VM into the new kernel, then run this again." ;;
	*) note "Still missing: $miss. Install them yourself, then run this again." ;;
	esac
	return 1
}

# driver_packages: the packages that own the installed driver's files (libcuda, nvidia-smi), one per line; nothing
# when NVIDIA's .run installer put them there.
driver_packages() {
	l=$(ldconfig -p 2>/dev/null | awk '$1 == "libcuda.so.1" && /x86-64/ { sub(/^.*=>[ \t]*/, ""); print; exit }')
	for f in $l ${l:+$(readlink -f -- "$l")} $(command -v nvidia-smi 2>/dev/null); do
		case $fam in
		apt) p=$(dpkg-query -S -- "$f" 2>/dev/null) && printf '%s\n' "$p" | grep -v '^diversion' | sed 's/: \/.*$//' | tr ',' '\n' ;;
		dnf | zypper) p=$(rpm -qf --qf '%{NAME}\n' -- "$f" 2>/dev/null) && printf '%s\n' "$p" ;;
		pacman) p=$(pacman -Qoq -- "$f" 2>/dev/null) && printf '%s\n' "$p" ;;
		esac
	done | sed 's/^[[:space:]]*//; s/[[:space:]]*$//' | awk 'NF && !seen[$0]++'
}

# remove_driver: removes the installed NVIDIA driver; the remover's exit code.
remove_driver() {
	pk=$(driver_packages)
	if [ -n "$pk" ]; then
		pk=$(printf '%s\n' "$pk" | tr '\n' ' ')
		note "The installed driver comes from the packages $pk; they are removed with the package manager."
		# shellcheck disable=SC2086
		case $fam in
		apt) DEBIAN_FRONTEND=noninteractive apt-get remove -y $pk ;;
		dnf) dnf remove -y $pk ;;
		zypper) zypper -n remove $pk ;;
		pacman) pacman -R --noconfirm $pk ;;
		esac
	elif command -v nvidia-uninstall >/dev/null 2>&1; then nvidia-uninstall --silent
	else
		[ -n "$src" ] || disc_driver
		[ -n "$src" ] || { note "No nvidia-uninstall and no NVIDIA installer were found to remove the driver."; return 1; }
		sh "$src" --uninstall --silent
	fi
}

# ---- the desktop, which must not run while NVIDIA's installer changes the driver

dm_stopped=0
session_type() {   # the type of the login session this runs in (x11, wayland, tty...), empty when unknown
	if [ "${GS_SESSION_TYPE+set}" ]; then printf '%s\n' "$GS_SESSION_TYPE"; return; fi
	id=$(sed -n 's|.*/session-\([^/]*\)\.scope.*|\1|p' /proc/self/cgroup 2>/dev/null | head -n 1)
	[ -z "$id" ] || loginctl show-session "$id" -p Type --value 2>/dev/null
}
desktop_stop() {   # 0 when no desktop runs or it was stopped
	command -v systemctl >/dev/null 2>&1 && systemctl is-active --quiet display-manager.service 2>/dev/null || return 0
	note
	note "Step: the desktop"
	note "The desktop is running, and NVIDIA's installer cannot change the driver while it runs."
	case $(session_type) in
	x11 | wayland | mir)
		note "This terminal belongs to the desktop, which would close it. Switch to a text console (Ctrl+Alt+F3) or log in"
		note "over ssh, and run the same command there. Nothing was changed."
		return 1 ;;
	esac
	note "Changes: stops the desktop (display-manager.service) and starts it again when NVIDIA's installer is done."
	yn "Stop the desktop now?" || { note "The desktop keeps running. Nothing was changed."; return 1; }
	systemctl stop display-manager.service || { note "The desktop could not be stopped. Nothing was changed."; return 1; }
	dm_stopped=1
}
desktop_start() {
	[ "$dm_stopped" = 1 ] || return 0
	dm_stopped=0
	if systemctl start display-manager.service; then note "The desktop was started again."
	else note "The desktop did not start again: run 'systemctl start display-manager.service' or restart the VM."; fi
}

summary() {
	desktop_start
	note
	note "Summary"
	[ -z "$applied" ] || { note "Done:"; printf '%s' "$applied"; }
	[ -z "$kept" ] || { note "Already in place:"; printf '%s' "$kept"; }
	[ -z "$skipped" ] || { note "Skipped:"; printf '%s' "$skipped"; }
	[ -z "$notes" ] || { note "Notes:"; printf '%s' "$notes"; }
	[ -n "$applied$kept$skipped" ] || note "Nothing to do."
	if [ "$restart" = 1 ]; then note "Restart the VM so the nvidia module picks up the change."
	elif [ "$reload" = 1 ]; then note "Restart running CUDA programs and the X desktop (or the VM) so they load the changed driver files."
	else note "No VM restart is needed."; fi
	note "The tools do not modify the guest kernel driver, and nothing of theirs keeps running."
	exit "$rc"
}

if [ "$un" = 1 ]; then what="removes"; else what="installs NVIDIA's guest driver when needed and changes"; fi
note "geforce-sriov guest tools: this $what files and settings in the guest."
note "The guest kernel driver is not modified. The tools run once and leave nothing running."

fam=$(pkg_family)
cur=$(installed_version)
src='' srcver=''
[ "$un" = 1 ] || disc_driver

# ---- install: NVIDIA's guest driver
plan='' prc=''
action='patch'
if [ "$un" = 0 ]; then
	note
	note "Step: NVIDIA's guest driver"
	if [ -z "$cur" ]; then
		action=none
		if [ -z "$src" ]; then
			note "No NVIDIA driver is installed, and this disc carries no NVIDIA guest driver."
			note "Install NVIDIA's vGPU guest driver, then run this again."
		else
			note "No NVIDIA driver is installed. This disc carries NVIDIA's guest driver $srcver."
			if yn "Install NVIDIA's guest driver $srcver from this disc now?"; then action=install
			else add skipped "NVIDIA's guest driver (the other steps need it)"; fi
		fi
	else
		# replace is possible with the disc's driver
		canr=0
		[ -n "$src" ] && canr=1
		prerequisites 0 || { rc=1; add skipped "every step (python3 is missing)"; summary; }
		plan=$(driver_files plan 2>&1)
		prc=$?
		def=p
		[ "$canr" = 1 ] && [ "$srcver" != "$cur" ] && def=r
		if [ "$canr" = 1 ]; then
			note "NVIDIA driver $cur is installed; this disc carries $srcver."
		else note "NVIDIA driver $cur is installed."; fi
		# a kernel update without dkms leaves no nvidia module for the running kernel: installing the driver again builds it
		if command -v modinfo >/dev/null 2>&1 && ! modinfo -k "$kver" nvidia >/dev/null 2>&1; then
			note "NVIDIA's kernel module is not built for the running kernel $kver (dkms was not installed with the driver)."
			if [ "$canr" = 1 ]; then def=r
			else add notes "NVIDIA's kernel module is not built for the running kernel $kver: install NVIDIA's driver again (dkms installed), or put it on this disc and run this again"; fi
		fi
		# NVIDIA's open kernel module never works with this host; its license tells it, as on the host
		openmod=0
		if command -v modinfo >/dev/null 2>&1 && [ "$(modinfo -k "$kver" -F license nvidia 2>/dev/null)" = "Dual MIT/GPL" ]; then
			openmod=1
			note "NVIDIA's open kernel module is installed. This host needs NVIDIA's proprietary kernel module."
			[ "$canr" = 1 ] && def=r
		fi
		if [ -n "$existing" ]; then
			choice=${existing%"${existing#?}"}
			[ "$choice" = p ] || [ "$canr" = 1 ] || die "--existing=replace: no NVIDIA driver to replace it with is on this disc; nothing was changed"
			[ "$choice" = p ] && [ "$openmod" = 1 ] && die "$openmsg"
			note "--existing=$existing chooses: $existing."
		elif [ "$canr" = 0 ] || { [ "$def" = p ] && [ "$prc" = 0 ] && ! printf '%s\n' "$plan" | grep -q '^patch	'; }; then
			choice=p   # nothing to replace it with (the file step asks), or the same version already patched
		elif [ "$yes" = 1 ]; then
			choice=$def
			if [ "$def" = r ]; then note "--yes chooses replace."; else note "--yes chooses patch."; fi
		else
			note "  [r] replace: put the saved original files back, remove driver $cur, install $srcver, then make the changes"
			note "  [p] patch: change the installed driver's files, all or nothing"
			note "  [s] skip: leave the installed driver as it is"
			if [ "$def" = r ]; then opts='R/p/s'; else opts='r/P/s'; fi
			while :; do
				printf 'What should the tools do with the installed driver? [%s] ' "$opts"
				read -r ans || { echo; ans=s; }
				case $ans in
				'') choice=$def; break ;;
				r | R) choice=r; break ;;
				p | P) choice=p; break ;;
				s | S) choice=s; break ;;
				esac
			done
		fi
		case $choice in
		r) action=replace ;;
		s) action=skip; add skipped "NVIDIA driver $cur is left as it is (no driver file is changed)" ;;
		esac
		{ [ "$choice" = p ] || [ "$choice" = s ]; } && [ "$openmod" = 1 ] && die "$openmsg"
	fi

	if [ "$action" = install ] || [ "$action" = replace ]; then
		prerequisites 1 || { rc=1; add skipped "NVIDIA's guest driver (prerequisites missing)"; summary; }
		desktop_stop || { rc=1; add skipped "NVIDIA's guest driver (the desktop is running)"; summary; }
		if [ "$action" = replace ]; then
			if [ -n "$(driver_files saved 2>/dev/null)" ]; then
				driver_files revert || { rc=1; add skipped "the driver replacement (the original files could not be put back)"; summary; }
			fi
			remove_driver
			r=$?
			[ "$r" = 0 ] || { rc=$r; add skipped "the driver replacement (removing driver $cur failed, exit $r)"; summary; }
			rm -rf -- "${state:?}/$cur"
			add applied "NVIDIA driver $cur removed"
		fi
		note "Running NVIDIA's installer: sh $src --silent --kernel-module-type=proprietary"
		ilogt=$(stat -c %Y -- "$ilog" 2>/dev/null)   # the log of an earlier run is not read
		sh "$src" --silent --kernel-module-type=proprietary
		irc=$?
		desktop_start
		if [ "$irc" != 0 ]; then
			if [ -d "${GS_SYSMOD:-/sys/module}/nouveau" ]; then
				note "The nouveau driver is in use. NVIDIA's installer turned it off for the next start of the VM."
				rebuild_initramfs
				note "Restart the VM, then run install.sh again."
			fi
			hdr=''
			[ "$(stat -c %Y -- "$ilog" 2>/dev/null)" = "$ilogt" ] ||
				hdr=$(sed -n 's/.*fatal error: \(linux\/[^:]*\): No such file or directory.*/\1/p' "$ilog" 2>/dev/null | head -n1)
			if [ -n "$hdr" ]; then
				note "NVIDIA's guest driver $srcver does not build on kernel $kver: it needs the kernel header $hdr, which this kernel does not have."
				note "Start the VM with an older kernel (on a rolling distribution, its LTS kernel), then run install.sh again."
			fi
			die "NVIDIA's installer failed (exit $irc); see $ilog." "$irc"
		fi
		add applied "NVIDIA's guest driver $srcver installed from $src"
		restart=1
		cur=$(installed_version)
		plan=$(driver_files plan 2>&1)
		prc=$?
	fi
	if [ -z "$cur" ]; then
		[ "$action" = install ] && note "The driver version cannot be read after NVIDIA's installer ran."
		add skipped "the driver setting and the driver files (NVIDIA's guest driver is not installed)"
		rc=1
		summary
	fi
fi

# ---- install: every driver file is checked before anything changes
if [ "$un" = 0 ] && [ "$action" != skip ]; then
	case $prc in
	0) ;;
	3) add skipped "driver files (this NVIDIA driver version is not supported by this guest-tools release)"; rc=3 ;;
	*)
		note
		note "Step: the driver files"
		if printf '%s\n' "$plan" | grep -q '^mismatch	'; then
			note "These files of driver $cur do not match what this guest-tools release expects, so nothing was changed:"
			printf '%s\n' "$plan" | sed -n 's/^mismatch	\([^	]*\)	\(.*\)$/  - \1: \2/p'
			note "Replace the driver with the one on this disc instead (--existing=replace) when it carries one."
			add skipped "every step (the driver files do not match; nothing was changed)"
		else
			printf '%s\n' "$plan" | grep -v '^\(patch\|already\|needs\)	' | sed '/^$/d'
			add skipped "every step (the driver files could not be checked; nothing was changed)"
		fi
		rc=1
		summary ;;
	esac
fi

# ---- install: NVIDIA's .run installer leaves its DKMS source's pahole.sh without the execute bit; on a kernel whose headers
# build module BTF, a kernel update then fails NVIDIA's DKMS rebuild
if [ "$un" = 0 ] && [ "$action" != skip ]; then
	f=$usrsrc/nvidia-$cur/pahole.sh
	if [ -f "$f" ] && [ ! -x "$f" ]; then
		chmod a+x -- "$f" || die "cannot make $f executable"
		add applied "NVIDIA's DKMS source: pahole.sh made executable (NVIDIA's installer leaves it 0644; kernels with BTF headers fail the module rebuild without it)"
	fi
fi

# ---- install: the driver setting
if [ "$un" = 0 ]; then
	dwords="RMSetVgpuGspPluginOffloadMode=0"
	for d in "${GS_PCI_DIR:-/sys/bus/pci/devices}"/*; do   # a Blackwell vGPU shows the ID the host presents for every Blackwell card (10de:2bb5)
		[ "$(cat -- "$d/vendor" 2>/dev/null):$(cat -- "$d/device" 2>/dev/null)" = 0x10de:0x2bb5 ] && dwords="$dwords;Rm4598628=0xbf5ae9c6" && break
	done
	want="options nvidia NVreg_RegistryDwords=\"$dwords\""
	note
	note "Step: the driver setting"
	if [ "$(cat -- "$conf" 2>/dev/null)" = "$want" ]; then
		note "Already in $conf."
		add kept "driver setting"
	else
		note "Changes: writes one line to $conf ($dwords) and rebuilds the initramfs."
		note "Solves: without it the NVIDIA driver in this guest cannot start the GPU."
		note "Needed here because this host runs NVIDIA's driver with its resource manager on the host CPU."
		if ask "Without this setting the GPU will not work in this guest."; then
			mkdir -p -- "$(dirname -- "$conf")" && printf '%s\n' "$want" >"$conf" || die "cannot write $conf"
			rebuild_initramfs
			add applied "driver setting written to $conf"
			restart=1
		else
			add skipped "driver setting (the GPU will not work in this guest)"
		fi
	fi
	for f in "$(dirname -- "$conf")"/*.conf; do
		[ "$f" = "$conf" ] || ! grep -qs 'NVreg_RegistryDwords' "$f" || note "Warning: $f also sets NVreg_RegistryDwords and can override $conf."
	done
	[ "$rc" = 3 ] && summary
fi

# ---- the driver files: one question for the set
if [ "$un" = 0 ]; then
	if [ "$action" = skip ]; then files=''
	else
		files=$(printf '%s\n' "$plan" | sed -n 's/^patch	//p')
		for f in $(printf '%s\n' "$plan" | sed -n 's/^already	//p'); do add kept "$f already patched"; done
		while IFS='	' read -r f libs; do
			[ -n "$f" ] || continue
			add notes "the X driver $f needs these libraries, which are not installed: $libs; install them with your package manager"
		done <<EOF
$(printf '%s\n' "$plan" | sed -n 's/^needs	//p')
EOF
	fi
else
	removedrv=0
	if [ "$keep" = 0 ] && [ -n "$cur" ]; then
		note
		note "Step: NVIDIA's guest driver"
		if [ "$yes" = 1 ]; then
			note "--yes removes NVIDIA's guest driver $cur too (--keep-driver keeps it)."
			removedrv=1
		else
			note "Yes removes the driver, also when you installed it yourself. No keeps it as NVIDIA shipped it, and the GPU"
			note "stops working in this VM until you run install.sh again."
			yn "Remove NVIDIA's guest driver too?" && removedrv=1
		fi
	fi
	files=$(driver_files saved) || { add skipped "driver files (they could not be checked)"; rc=1; }
fi
if [ -n "$files" ]; then
	note
	note "Step: the driver files"
	if [ "$un" = 0 ]; then
		note "Changes: patches a few bytes of each of these NVIDIA user-space files; the originals are saved first:"
		printf '%s\n' "$files" | sed 's/^/  /'
		note "Solves: lets the guest's NVIDIA components work with this host's configuration record."
		case $files in *nvidia_drv.so*) note "The X driver nvidia_drv.so can then start a desktop on this host type." ;; esac
		note "Your NVIDIA license is still required and still checked."
		note "Restore: uninstall.sh puts the originals back."
		lost="The driver files stay as NVIDIA shipped them, without the fix for this host's configuration record."
	else
		note "Changes: puts the saved originals of these NVIDIA user-space files back:"
		printf '%s\n' "$files" | sed 's/^/  /'
		lost="The files keep the patch."
	fi
	if [ "$un" = 1 ] && [ "$removedrv" = 1 ]; then
		note "Needed before the driver is removed, so NVIDIA's uninstaller finds its own files."
		go=0
	else ask "$lost"; go=$?; fi
	if [ "$go" = 0 ]; then
		if [ "$un" = 0 ]; then driver_files apply; else driver_files revert; fi
		frc=$?
		if [ "$un" = 0 ]; then verb=patched; else verb=restored; fi
		if [ "$frc" = 0 ]; then
			for f in $files; do add applied "$f $verb"; done
			reload=1
		else
			add skipped "driver files (failed, see the messages above; driver-files.sh status shows each file)"
			rc=1
		fi
	else add skipped "$lost"; fi
fi

if [ "$un" = 0 ]; then summary; fi

# ---- uninstall: the setting, then the driver
if [ -e "$conf" ]; then
	note
	note "Step: the driver setting"
	note "Changes: removes $conf and rebuilds the initramfs."
	note "After this, the NVIDIA driver in this guest cannot start the GPU until you run install.sh again."
	if ask "The setting stays; the GPU keeps working."; then
		rm -f -- "$conf" || die "cannot remove $conf"
		rebuild_initramfs
		add applied "driver setting removed"
		restart=1
	else
		add skipped "driver setting (it stays)"
	fi
fi
if [ "$removedrv" = 1 ]; then
	note
	note "Step: removing NVIDIA's guest driver $cur"
	if [ "$rc" != 0 ]; then
		add skipped "NVIDIA's guest driver (the driver files were not put back, see above)"
	elif remove_driver; then
		rm -rf -- "${state:?}/$cur"
		add applied "NVIDIA's guest driver $cur removed"
		restart=1
	else
		add skipped "NVIDIA's guest driver (its removal failed, see above)"
		rc=1
	fi
fi
summary
