#!/bin/sh
# SPDX-License-Identifier: MIT
# The Windows scripts of the guest tools ISO must run on Windows PowerShell 5.1, the shell a user gets
# from install.cmd, not only on PowerShell 7.
# Designed to detect: $PSScriptRoot in a param block (empty under `powershell -File` in 5.1, so the
# install failed with "Cannot bind argument to parameter 'Path' because it is an empty string"), and
# PowerShell 7 only syntax (ternary, ??, ||, &&, -Parallel) that 5.1 cannot parse.
# GS_PS_DIR names another folder of .ps1 files (the self-test of this check uses it).
set -u
here=$(CDPATH="" cd -- "$(dirname -- "$0")" && pwd)
dir=${GS_PS_DIR:-$here/../../guest-tools/windows}
bad=0
for f in "$dir"/*.ps1; do
	# Whole-line comments, the C# of an Add-Type here-string (@' ... '@) and the quoted '??' wildcard token are dropped.
	# The rest is checked as text, other quoted strings included: no script here needs these characters in a string.
	code=$(sed -e '/^[[:space:]]*#/d' -e "/@'\$/,/^'@/d" -e "s/'??'//g" "$f")
	if printf '%s\n' "$code" | grep -nE 'param[[:space:]]*\(.*\$PS(ScriptRoot|CommandPath)'; then
		echo "$f: a script path variable in a param block"
		bad=1
	fi
	if printf '%s\n' "$code" | grep -nE '\?\?|\|\||&&|-Parallel|\)[[:space:]]*\?[[:space:]]+[^[:space:]]+[[:space:]]*:'; then
		echo "$f: PowerShell 7 only syntax"
		bad=1
	fi
done
[ "$bad" = 0 ] || { echo "windows scripts: FAILED"; exit 1; }
echo "windows scripts: no PowerShell 7 only syntax and no script path variable in a param block"
