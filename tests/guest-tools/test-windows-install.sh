#!/bin/sh
# SPDX-License-Identifier: MIT
# guest-tools/windows/install.ps1 under PowerShell 7 on Linux with in-memory stand-ins for the registry, the device
# lookup, pattern-apply, NVIDIA's installer and uninstaller (real temp files for the driver package and the disc):
# interactive y/n/a answers with one question for the driver files, unattended (-Yes) with the explanations as a log,
# unsupported driver version, a file that does not match (nothing changes), the newest installer by version, the
# disc's driver (checked against its MANIFEST), replace / patch / skip of an installed driver (-Existing, the defaults),
# Fast Startup turned off once and back on by uninstall, the block on driver installs for the vGPU device (by its hardware
# IDs; lifted for NVIDIA's installer and for a device without a driver, /allowdriverupdates, only what the tools added),
# and uninstall with and without -KeepDriver (NVIDIA's uninstaller or pnputil, the setting offered).
# GS_PWSH names another pwsh binary.
set -u
here=$(CDPATH="" cd -- "$(dirname -- "$0")" && pwd)
pwsh=${GS_PWSH:-pwsh}
command -v "$pwsh" >/dev/null 2>&1 || { echo "windows install: FAILED, needs pwsh (PowerShell 7); set GS_PWSH"; exit 1; }
t=$(mktemp -d) || exit 1
trap 'rm -rf "$t"' EXIT INT TERM
GS_DIR=$here/../../guest-tools/windows GS_TMP=$t
export GS_DIR GS_TMP
cat >"$t/t.ps1" <<'EOF2'
$root = $env:GS_TMP
$env:ProgramData = Join-Path $root 'pd'
$env:SystemRoot = Join-Path $root 'win'
. (Join-Path $env:GS_DIR 'install.ps1')
$fail = 0
function Check($ok, $what) { if (-not $ok) { Write-Host "install: $what"; $script:fail = 1 } }
function Stop-NvService {}
function Start-NvService {}
function Grant-FileAccess($p) {}
# registry and devices: values in $global:reg ("key|name"), keys that hold no value in $global:keys
$global:reg = @{}; $global:keys = @{}; $global:removedKeys = @()
function Get-RegVal($p, $n) { $global:reg["$p|$n"] }
function Set-RegVal($p, $n, $v, $type) { $global:reg["$p|$n"] = $v; $global:keys[$p] = $true }
function Remove-RegVal($p, $n) { $global:reg.Remove("$p|$n") }
function KeyPaths { @($global:keys.Keys) + @($global:reg.Keys | ForEach-Object { $_.Split('|')[0] }) }
function Test-RegKey($p) { [bool]@(KeyPaths | Where-Object { $_ -eq $p -or $_.StartsWith("$p\") }).Count }
function Get-RegSubkeys($p) { @(KeyPaths | ForEach-Object { if ($_.StartsWith("$p\")) { $_.Substring($p.Length + 1).Split('\')[0] } }) | Sort-Object -Unique }
function Remove-RegKey($p) { $global:keys.Remove($p); $global:removedKeys += $p }
function Get-NvDisplayDevices { [pscustomobject]@{ InstanceId = 'PCI\VEN_10DE&DEV_0000\0'; Name = 'NVIDIA Example'; Status = 'OK'; ClassKey = 'HKLM:\Example\Class\0001' } }
function Restart-NvDevice($id) {}
# the vGPU device's hardware IDs, the registry value names of a key, a device without a driver, pnputil /scan-devices
$HWIDS = @('PCI\VEN_10DE&DEV_0000&SUBSYS_000010DE&REV_A1', 'PCI\VEN_10DE&DEV_0000&SUBSYS_000010DE', 'PCI\VEN_10DE&DEV_0000')
function Get-NvHardwareIds { $HWIDS }
function Get-RegValueNames($p) { foreach ($k in @($global:reg.Keys)) { if ($k.StartsWith("$p|")) { $k.Substring($p.Length + 1) } } }
$global:undriven = $false; $global:scans = 0
function Test-NvDeviceWithoutDriver { $global:undriven }
function Invoke-DeviceScan { $global:scans++; 0 }
# NVIDIA's installer and uninstaller: Start-Program records each run (with whether example.dll was patched then); the installer
# installs the version in its name, the uninstaller removes the driver
$global:hasDriver = $true; $global:runs = @(); $global:runRc = 0; $global:unStr = '"C:\nv\RunDll32.EXE" NVI2.DLL,UninstallPackage Display.Driver'
function Test-NvidiaDriver { $global:hasDriver }
function Get-DriverUninstallString { $global:unStr }
$dl = Join-Path $root 'dl'; New-Item -ItemType Directory -Path $dl | Out-Null
function Start-Program($file, $argv) {
	$global:runs += "$file $argv patched=$(Patched $f1)"
	if ($global:runRc -notin 0, 1) { return $global:runRc }
	if ("$argv" -eq '-s -n') { $global:hasDriver = $true; $global:ver = (Split-Path -Leaf $file) -replace '_.*$', ''; $global:blockAtInstall = $null -ne $global:reg["$DEVINST|DenyDeviceIDs"] }
	elseif ("$argv" -like '*-silent' -or "$argv" -like '/delete-driver*') { $global:hasDriver = $false }
	$global:runRc }
# driver package and rows (the rows name the major, so a replaced driver of another 999 build is patched too)
$pkgDir = Join-Path $root 'pkg'; New-Item -ItemType Directory -Path $pkgDir | Out-Null
$script:ROWS = Join-Path $root 'rows.tsv'
Set-Content -LiteralPath $script:ROWS -Value "example.dll`t999`t00`t0`t00`t01`t1`nexample2.dll`t999`t00`t0`t00`t01`t1"
$global:ver = '999.1'
function Get-NvidiaVersion { $global:ver }
function Get-ActivePackage { [pscustomobject]@{ Folder = $pkgDir; Version = "32.0.15.$global:ver"; Inf = 'oem1.inf'; Device = 'example' } }
$global:mismatch = $false
function Invoke-PatternApply($v, $in, $out) {
	if ($global:mismatch -and $in -like '*example2.dll') { $script:patternError = 'row 1: 0 matches, expected 1; refused'; return 2 }
	$b = [IO.File]::ReadAllBytes($in); $m = [Text.Encoding]::ASCII.GetBytes('PATCHED')
	if (-not [Text.Encoding]::ASCII.GetString($b).EndsWith('PATCHED')) { $b = $b + $m }
	[IO.File]::WriteAllBytes($out, $b); 0 }
$global:answers = @()
function Read-Answer($prompt) { Write-Host "${prompt}: " -NoNewline   # as Read-Host shows it
	if ($global:answers.Count -eq 0) { throw 'asked with no answer left' }; $a = $global:answers[0]; $global:answers = @($global:answers | Select-Object -Skip 1); $a }
$f1 = Join-Path $pkgDir 'example.dll'; $f2 = Join-Path $pkgDir 'example2.dll'
$disc = Join-Path $root 'disc'; $script:DISC_DIR = $disc
function Reset { Remove-Item -Recurse -Force $DATA, $FAST_STARTUP_RECORD, $DRIVER_BLOCK_RECORD, $disc -ErrorAction SilentlyContinue; $global:reg = @{}; $global:keys = @{}; $global:runs = @(); $global:removedKeys = @()
	$global:hasDriver = $true; $global:ver = '999.1'; $global:runRc = 0; $global:mismatch = $false; $global:undriven = $false; $global:scans = 0
	$script:doYes = $false; $script:doUninstall = $false; $script:doKeep = $false; $script:doExisting = ''; $script:doAllowUpdates = $false
	Get-ChildItem -LiteralPath $dl | Remove-Item -Force
	[IO.File]::WriteAllText($f1, 'one'); [IO.File]::WriteAllText($f2, 'two') }
function MkDisc($v) {   # the disc's nvidia\ folder with the Windows driver and its MANIFEST line
	$w = Join-Path $disc 'windows'; New-Item -ItemType Directory -Force -Path $w | Out-Null
	$exe = Join-Path $w "$($v)_grid_win10_win11_server2022_server_2025_dch_64bit_international.exe"; [IO.File]::WriteAllText($exe, "driver $v")
	Set-Content -LiteralPath (Join-Path $disc 'MANIFEST') -Value "windows`t$v`t$(Get-Sha256 $exe)"
	$exe }
function Text($f1x, $ans) { $global:answers = $ans; $o = (& $f1x 6>&1 | Out-String); $o }
function Patched($f) { (Get-Content -LiteralPath $f -Raw).EndsWith('PATCHED') }
$SETKEY = "$SVC|$NAME"

# y / n: the setting is applied, the driver files (one question for the set) are skipped
Reset
$o = Text { Invoke-Install } @('y', 'n', '')
Check ($global:reg[$SETKEY] -eq 0 -and -not (Patched $f1) -and -not (Patched $f2)) 'y/n did not apply only the setting'
Check ($o -like '*Skipped:*The driver files stay as NVIDIA shipped them*' -and $o -like '*guest kernel driver is not modified*' -and $o -like '*nothing of theirs keeps running*') 'the summary does not say what was skipped'
Check ($o -notlike '*What should the tools do*') 'an installed driver with nothing to replace it with was asked about'

# y / y: one question patches both files
Reset
$o = Text { Invoke-Install } @('y', 'y', '')
Check ((Patched $f1) -and (Patched $f2) -and ([regex]::Matches($o, 'this step\?').Count -eq 2)) 'one question did not patch every file'

# a: yes to every remaining step, no more questions
Reset
$o = Text { Invoke-Install } @('a')
Check ($global:reg[$SETKEY] -eq 0 -and (Patched $f1) -and (Patched $f2) -and $global:answers.Count -eq 0) 'a did not apply every step'

# n to everything: nothing changes
Reset
$o = Text { Invoke-Install } @('n', 'n', 'n')
Check (-not $global:reg.Count -and -not (Patched $f1) -and $o -like '*GPU will not work*') 'n changed something or did not say what will not work'

# end of input counts as no: Read-Host gives $null, nothing changes
Reset
$answer = ${function:Read-Answer}
function Read-Answer($prompt) { $null }
$o = Text { Invoke-Install } @()
Check (-not $global:reg.Count -and -not (Patched $f1) -and -not (Patched $f2) -and $script:rc -eq 0) 'end of input did not count as no'
${function:Read-Answer} = $answer

# unattended: no question, explanations printed, exit code 0; a second run changes nothing
Reset; $doYes = $true
$o = Text { Invoke-Install } @()
Check ($global:reg[$SETKEY] -eq 0 -and (Patched $f1) -and (Patched $f2) -and $o -like '*Solves:*' -and $script:rc -eq 0) 'unattended did not apply every step with a log'
$o = Text { Invoke-Install } @()
Check ($o -like '*Already set*' -and $o -like '*example.dll already patched*' -and $script:rc -eq 0) 'a second unattended run did not leave everything alone'
Check ($o -notlike '*Rm4598628*') 'a non-Blackwell run mentioned Rm4598628'

# a Blackwell vGPU: the same step explains and sets Rm4598628
function Get-NvDisplayDevices { [pscustomobject]@{ InstanceId = 'PCI\VEN_10DE&DEV_2BB5\0'; Name = 'NVIDIA Blackwell'; Status = 'OK'; ClassKey = 'HKLM:\Example\Class\0001' } }
Reset; $doYes = $true
$o = Text { Invoke-Install } @()
Check ($o -like '*also sets Rm4598628=0xbf5ae9c6*' -and $null -ne $global:reg["$SVC|Rm4598628"]) 'a Blackwell run did not explain and set Rm4598628'
function Get-NvDisplayDevices { [pscustomobject]@{ InstanceId = 'PCI\VEN_10DE&DEV_0000\0'; Name = 'NVIDIA Example'; Status = 'OK'; ClassKey = 'HKLM:\Example\Class\0001' } }

# unsupported driver version: exit code 3, the setting is written, the files are not touched
Reset; $doYes = $true; $global:ver = '998.1'
$o = Text { Invoke-Install } @()
Check ($script:rc -eq 3 -and $global:reg[$SETKEY] -eq 0 -and -not (Patched $f1) -and $o -like '*not supported by this guest-tools release*') 'an unsupported version did not stop with 3'

# a file that does not match its rows: nothing changes, not even the setting; the file is named with the reason
Reset; $doYes = $true; $global:mismatch = $true
$o = Text { Invoke-Install } @()
Check ($script:rc -eq 1 -and -not $global:reg.Count -and -not (Patched $f1) -and $o -like '*example2.dll: row 1: 0 matches, expected 1; refused*' -and $o -like '*nothing was changed*') 'a file that does not match changed something or was not named'

# no driver and none on the disc: a package elsewhere (the current folder) is never offered or run
Reset; $global:hasDriver = $false
[IO.File]::WriteAllText((Join-Path $dl '999.115_grid_win10_win11_server2022_dch_64bit_international.exe'), 'x')
Push-Location $dl
$o = Text { Invoke-Install } @()
Pop-Location
Check (-not $global:runs.Count -and $script:rc -eq 1 -and $o -like '*this disc carries no NVIDIA guest driver*') 'a package outside the disc was offered or run'

# the disc's driver, a person answers: Enter installs it with -s -n, then the other steps; n does not; a failing installer stops the run
Reset; $global:hasDriver = $false; $exe = MkDisc '999.1'
$o = Text { Invoke-Install } @('', 'a')
Check ($global:runs.Count -eq 1 -and $global:runs[0] -like "$exe -s -n *" -and $o -like "*Install NVIDIA's guest driver 999.1 from this disc now? ``[Y/n``]*") 'no driver: the disc driver was not offered and run with -s -n'
Check ($global:reg[$SETKEY] -eq 0 -and (Patched $f1) -and $o -like '*Restart Windows to finish*') 'no driver: the steps after the installer did not run'
Reset; $global:hasDriver = $false; $exe = MkDisc '999.1'
$o = Text { Invoke-Install } @('n')
Check (-not $global:runs.Count -and $script:rc -eq 1 -and $o -like "*NVIDIA's guest driver is not installed*") 'n ran the installer or did not stop'
Reset; $global:hasDriver = $false; $global:runRc = 7; $exe = MkDisc '999.1'
$o = Text { Invoke-Install } @('')
Check ($script:rc -eq 7 -and -not $global:reg.Count -and $o -like '*installer failed (exit 7)*') 'a failing installer did not stop the run with its exit code'

# the disc's driver: -Yes installs it (MANIFEST checked), then every step; a changed file is not used
Reset; $global:hasDriver = $false; $doYes = $true
$exe = MkDisc '999.1'
$o = Text { Invoke-Install } @()
Check ($global:runs.Count -eq 1 -and $global:runs[0] -like "$exe -s -n *" -and (Patched $f1) -and $global:reg[$SETKEY] -eq 0 -and $script:rc -eq 0) '-Yes did not install the disc driver and run every step'
Reset; $global:hasDriver = $false; $doYes = $true
$exe = MkDisc '999.1'; Add-Content -LiteralPath $exe -Value 'changed'
$o = Text { Invoke-Install } @()
Check (-not $global:runs.Count -and $o -like '*does not match the SHA-256*') 'a disc driver that does not match its MANIFEST was run'

# an installed driver of another version and the disc's: -Yes replaces it (originals back before NVIDIA's uninstaller with
# -silent, then the disc's installer) and patches the new driver
Reset; $doYes = $true
$null = Text { Invoke-Install } @()
$exe = MkDisc '999.3'
$global:runs = @()
$o = Text { Invoke-Install } @()
Check ($global:runs.Count -eq 2 -and $global:runs[0] -eq 'C:\nv\RunDll32.EXE NVI2.DLL,UninstallPackage Display.Driver -silent patched=False' -and $global:runs[1] -like "$exe -s -n *") 'replace did not put the originals back, remove the driver with -silent, then install the disc driver'
Check ($o -like '*replace (the versions differ)*' -and (Patched $f1) -and $global:ver -eq '999.3') 'the replaced driver was not patched'

# a person answers: versions differ -> [R/p/s], s leaves the driver alone; the same version -> [r/P/s], Enter patches
Reset; $exe = MkDisc '999.3'
$o = Text { Invoke-Install } @('s', 'y', '')
Check ($o -like '*NVIDIA driver 999.1 is installed; this disc carries 999.3.*' -and $o -like '*`[R/p/s`]*' -and -not $global:runs.Count -and -not (Patched $f1) -and $global:reg[$SETKEY] -eq 0) 's did not leave the driver alone'
Reset; $exe = MkDisc '999.1'
$o = Text { Invoke-Install } @('', 'a')
Check ($o -like '*`[r/P/s`]*' -and -not $global:runs.Count -and (Patched $f1)) 'the same version did not default to patch'

# -Existing replace with the same version replaces; without a disc driver it stops and changes nothing
Reset; $doYes = $true; $doExisting = 'replace'; $exe = MkDisc '999.1'
$o = Text { Invoke-Install } @()
Check ($global:runs.Count -eq 2) '-Existing replace did not replace a driver of the same version'
Reset; $doYes = $true; $doExisting = 'replace'
$o = Text { Invoke-Install } @()
Check ($script:rc -eq 1 -and -not $global:reg.Count -and $o -like '*no NVIDIA driver to replace it with*') '-Existing replace without a disc driver did not stop'

# Fast Startup: with hibernation and Fast Startup on in the registry, the step runs powercfg /h off once and names it in the
# summary; a second run keeps it; uninstall runs powercfg /h on. With either off or missing (a Proxmox VM without hibernation),
# neither install nor uninstall changes it, and neither names Fast Startup.
$global:hib = @()
function Set-Hibernation($on) { $global:hib += [bool]$on; $global:reg["$POWER|HibernateEnabled"] = [int][bool]$on; 0 }
function FastStartup($hibValue, $hibDefault, $bootValue) {   # $null: the value is missing (PowerShell names are case-blind: no $hiberboot here)
	Reset; $global:hib = @()
	if ($null -ne $hibValue) { $global:reg["$POWER|HibernateEnabled"] = $hibValue }
	if ($null -ne $hibDefault) { $global:reg["$POWER|HibernateEnabledDefault"] = $hibDefault }
	if ($null -ne $bootValue) { $global:reg["$HIBERBOOT|HiberbootEnabled"] = $bootValue } }
FastStartup 1 $null 1
$o = Text { Invoke-Install } @('a')
Check ($global:hib.Count -eq 1 -and -not $global:hib[0] -and (Test-Path -LiteralPath $FAST_STARTUP_RECORD) -and $o -like '*Done:*Windows Fast Startup turned off (powercfg /h off; hibernation is off too)*' -and $o -like '*blue screen and a disabled vGPU*') 'hibernation on: Fast Startup was not turned off once with a summary line'
$doYes = $true; $o = Text { Invoke-Install } @()
Check ($global:hib.Count -eq 1 -and $o -like '*Already in place:*Windows Fast Startup off*') 'a second run turned Fast Startup off again'
$doUninstall = $true; $o = Text { Invoke-Install } @()
Check ($global:hib.Count -eq 2 -and $global:hib[1] -and -not (Test-Path -LiteralPath $FAST_STARTUP_RECORD) -and $global:reg["$POWER|HibernateEnabled"] -eq 1 -and $o -like '*Windows Fast Startup on again (powercfg /h on)*') 'uninstall did not turn hibernation on again'
# HibernateEnabledDefault stands in for a missing HibernateEnabled.
FastStartup $null 1 1; $doYes = $true
$o = Text { Invoke-Install } @()
Check ($global:hib.Count -eq 1 -and -not $global:hib[0]) 'HibernateEnabledDefault 1 did not count as hibernation on'
# Off or missing: hibernation off, hibernation missing, Fast Startup off, Fast Startup missing, a 0 that HibernateEnabled sets over the default.
foreach ($case in @(@(0, $null, 1), @($null, $null, 1), @(1, $null, 0), @(1, $null, $null), @(0, 1, 1))) {
	FastStartup $case[0] $case[1] $case[2]; $doYes = $true
	$o = Text { Invoke-Install } @()
	Check (-not $global:hib.Count -and $o -notlike '*Fast Startup*') "Fast Startup step ran or was named with HibernateEnabled=$($case[0]) HibernateEnabledDefault=$($case[1]) HiberbootEnabled=$($case[2])"
	$doUninstall = $true; $o = Text { Invoke-Install } @()
	Check (-not $global:hib.Count -and $o -notlike '*powercfg*') 'Fast Startup changed although the tools never turned it off'
}

# uninstall, interactive: n keeps the driver, n keeps the files, y removes the setting
Reset; $doYes = $true; $null = Text { Invoke-Install } @()
$doYes = $false; $doUninstall = $true; $global:runs = @()
$o = Text { Invoke-Install } @('n', 'n', 'y')
Check ((Patched $f1) -and (Patched $f2) -and $null -eq $global:reg[$SETKEY] -and -not $global:runs.Count -and $o -like "*Remove NVIDIA's guest driver too? ``[Y/n``]*") 'interactive uninstall did not follow each answer'

# uninstall -Yes: the originals go back, the setting is removed, then NVIDIA's uninstaller runs with -silent
Reset; $doYes = $true; $null = Text { Invoke-Install } @()
$doUninstall = $true; $global:runs = @()
$o = Text { Invoke-Install } @()
Check (-not (Patched $f1) -and -not (Patched $f2) -and -not $global:reg.Count -and $global:runs.Count -eq 1 -and $global:runs[0] -like '*-silent patched=False' -and $o -like '*Restart Windows*' -and $script:rc -eq 0) 'unattended uninstall did not restore the files, remove the setting and then the driver'

# uninstall -Yes -KeepDriver: our changes go, the driver stays
Reset; $doYes = $true; $null = Text { Invoke-Install } @()
$doUninstall = $true; $doKeep = $true; $global:runs = @()
$o = Text { Invoke-Install } @()
Check (-not (Patched $f1) -and -not $global:reg.Count -and -not $global:runs.Count) '-KeepDriver removed the driver'

# without NVIDIA's uninstaller entry the driver's INF is removed with pnputil
Reset; $doYes = $true; $null = Text { Invoke-Install } @()
$doUninstall = $true; $global:runs = @(); $global:unStr = $null
$o = Text { Invoke-Install } @()
Check ($global:runs.Count -eq 1 -and $global:runs[0] -like 'pnputil.exe /delete-driver oem1.inf /uninstall /force *') 'the pnputil fallback did not remove the INF'
# driver installs for the vGPU device: -Yes blocks them by the device's hardware IDs (most specific first), with
# DenyDeviceIDs=1 and DenyDeviceIDsRetroactive=0; a second run keeps the block and changes nothing
$BLK = "$DEVINST|DenyDeviceIDs"; $RETRO = "$DEVINST|DenyDeviceIDsRetroactive"
function ListIds { @(Get-RegValueNames $DEVINST_LIST | Sort-Object | ForEach-Object { $global:reg["$DEVINST_LIST|$_"] }) }
Reset; $doYes = $true
$o = Text { Invoke-Install } @()
Check ($global:reg[$BLK] -eq 1 -and $global:reg[$RETRO] -eq 0 -and ((ListIds) -join ',') -eq ($HWIDS -join ',') -and $global:reg["$DEVINST_LIST|1"] -eq $HWIDS[0] -and
	(Test-Path -LiteralPath $DRIVER_BLOCK_RECORD) -and $o -like '*Done:*driver installs for the NVIDIA vGPU device blocked*' -and $script:rc -eq 0) '-Yes did not block driver installs for the vGPU device by its hardware IDs'
$before = ($global:reg.Keys | Sort-Object | ForEach-Object { "$_=$($global:reg[$_])" }) -join ';'
$o = Text { Invoke-Install } @()
Check ((($global:reg.Keys | Sort-Object | ForEach-Object { "$_=$($global:reg[$_])" }) -join ';') -eq $before -and $o -like '*Already in place:*driver installs for the NVIDIA vGPU device blocked*') 'a second run changed the block'

# interactive: the question defaults to yes (Enter); n leaves the policy alone and the summary says so
Reset
$o = Text { Invoke-Install } @('y', 'y', '')
Check ($global:reg[$BLK] -eq 1 -and $o -like '*Block driver installs for the NVIDIA vGPU device? `[Y/n`]*') 'Enter did not block driver installs'
Reset
$o = Text { Invoke-Install } @('y', 'y', 'n')
Check ($null -eq $global:reg[$BLK] -and -not @(Get-RegValueNames $DEVINST_LIST).Count -and -not (Test-Path -LiteralPath $DRIVER_BLOCK_RECORD) -and $o -like '*Skipped:*Windows Update may replace the driver*') 'n changed the policy'

# /allowdriverupdates: no block; on a host with the tools' block, it is lifted
Reset; $doYes = $true; $doAllowUpdates = $true
$o = Text { Invoke-Install } @()
Check ($null -eq $global:reg[$BLK] -and -not @(Get-RegValueNames $DEVINST_LIST).Count -and $script:rc -eq 0) '/allowdriverupdates blocked driver installs'
Reset; $doYes = $true; $null = Text { Invoke-Install } @()
$doAllowUpdates = $true
$o = Text { Invoke-Install } @()
Check ($null -eq $global:reg[$BLK] -and $null -eq $global:reg[$RETRO] -and -not @(Get-RegValueNames $DEVINST_LIST).Count -and -not (Test-Path -LiteralPath $DRIVER_BLOCK_RECORD) -and $o -like '*allowed again*') '/allowdriverupdates did not lift the block'

# a replace lifts the block before NVIDIA's installer runs and sets it again afterwards
Reset; $doYes = $true; $null = Text { Invoke-Install } @()
$exe = MkDisc '999.3'; $global:runs = @(); $global:blockAtInstall = $null
$o = Text { Invoke-Install } @()
Check ($global:runs.Count -eq 2 -and $global:blockAtInstall -eq $false -and $global:reg[$BLK] -eq 1 -and ((ListIds) -join ',') -eq ($HWIDS -join ',') -and $o -like "*Lifted the tools' block*" -and $o -notlike '*block on driver installs is lifted*') 'replace did not lift the block for the installer and set it again'

# a present NVIDIA device without a driver (a new PCI layout): the block is lifted, devices are scanned, the block set again
Reset; $doYes = $true; $null = Text { Invoke-Install } @()
$global:undriven = $true
$o = Text { Invoke-Install } @()
Check ($global:scans -eq 1 -and $global:reg[$BLK] -eq 1 -and $o -like '*driver on a new NVIDIA device*') 'a device without a driver did not get the block lifted and a scan'

# only what the tools added: the owner's own list entry, DenyDeviceIDs=1 and DenyDeviceIDsRetroactive=0 stay through install and
# uninstall, and the keys that still hold values stay
Reset; $doYes = $true
$global:reg["$DEVINST_LIST|1"] = 'USB\VID_1234&PID_5678'; $global:reg[$BLK] = 1; $global:reg[$RETRO] = 0
$null = Text { Invoke-Install } @()
Check ($global:reg["$DEVINST_LIST|1"] -eq 'USB\VID_1234&PID_5678' -and $global:reg["$DEVINST_LIST|2"] -eq $HWIDS[0] -and $global:reg[$RETRO] -eq 0 -and
	-not @(Get-Content -LiteralPath $DRIVER_BLOCK_RECORD | Where-Object { $_ -like "set`t*" }).Count) 'the block changed the owner''s own policy values'
$doUninstall = $true
$o = Text { Invoke-Install } @()
Check ($global:reg["$DEVINST_LIST|1"] -eq 'USB\VID_1234&PID_5678' -and @(Get-RegValueNames $DEVINST_LIST).Count -eq 1 -and $global:reg[$BLK] -eq 1 -and $global:reg[$RETRO] -eq 0 -and
	-not $global:removedKeys.Count -and -not (Test-Path -LiteralPath $DRIVER_BLOCK_RECORD) -and $o -like '*driver installs for the NVIDIA vGPU device allowed again*') 'uninstall did not remove only what the tools added'

# the owner's own DenyDeviceIDsRetroactive=1 would remove the installed driver: no ID is added and the summary says why
Reset; $doYes = $true; $global:reg[$RETRO] = 1
$o = Text { Invoke-Install } @()
Check (-not @(Get-RegValueNames $DEVINST_LIST).Count -and $null -eq $global:reg[$BLK] -and $global:reg[$RETRO] -eq 1 -and -not (Test-Path -LiteralPath $DRIVER_BLOCK_RECORD) -and
	$o -like '*existing retroactive restriction would remove the installed driver*' -and $o -like '*Skipped:*DenyDeviceIDsRetroactive is 1, which would remove the installed driver*' -and $script:rc -eq 0) 'DenyDeviceIDsRetroactive=1: the IDs were added or the reason was not printed'

# uninstall puts back a policy value only while it still holds what the tools wrote
Reset; $doYes = $true; $null = Text { Invoke-Install } @()
$global:reg[$RETRO] = 1; $doUninstall = $true
$o = Text { Invoke-Install } @()
Check ($null -eq $global:reg[$BLK] -and $global:reg[$RETRO] -eq 1 -and -not @(Get-RegValueNames $DEVINST_LIST).Count) 'uninstall changed a policy value the owner set after the tools'
# no DeviceInstall key before: the keys the tools created are gone again after /allowdriverupdates and after uninstall
foreach ($lift in 'allow', 'uninstall') {
	Reset; $doYes = $true; $null = Text { Invoke-Install } @()
	Check ((Test-RegKey $DEVINST_LIST) -and $global:reg[$BLK] -eq 1) "the block did not create the policy keys ($lift)"
	if ($lift -eq 'allow') { $doAllowUpdates = $true } else { $doUninstall = $true }
	$o = Text { Invoke-Install } @()
	Check (-not (Test-RegKey $DEVINST_ROOT) -and ($global:removedKeys -join ',') -eq (@($DEVINST_LIST, $DEVINST, $DEVINST_ROOT) -join ',')) "lifting the block ($lift) left a policy key the tools created"
}
# a key the owner had stays, also when empty: an empty DenyDeviceIDs, an empty DeviceInstall
Reset; $doYes = $true; $global:keys[$DEVINST_LIST] = $true; $null = Text { Invoke-Install } @()
$doUninstall = $true; $o = Text { Invoke-Install } @()
Check ((Test-RegKey $DEVINST_LIST) -and -not @(Get-RegValueNames $DEVINST_LIST).Count -and -not $global:removedKeys.Count) 'uninstall removed the owner''s empty DenyDeviceIDs key'
Reset; $doYes = $true; $global:keys[$DEVINST_ROOT] = $true; $null = Text { Invoke-Install } @()
$doUninstall = $true; $o = Text { Invoke-Install } @()
Check ((Test-RegKey $DEVINST_ROOT) -and -not (Test-RegKey $DEVINST) -and ($global:removedKeys -join ',') -eq "$DEVINST_LIST,$DEVINST") 'uninstall removed the owner''s empty DeviceInstall key'
Reset; $doYes = $true; $null = Text { Invoke-Install } @()
$global:reg["$DEVINST|DenyUnspecified"] = 1; $doUninstall = $true; $o = Text { Invoke-Install } @()
Check (($global:removedKeys -join ',') -eq $DEVINST_LIST -and $global:reg["$DEVINST|DenyUnspecified"] -eq 1) 'uninstall removed a policy key that still holds a value'

# a run that lifted the block and ends before the block step says so: a device without a driver and none installed, a failing installer
Reset; $doYes = $true; $null = Text { Invoke-Install } @()
$global:undriven = $true; $global:hasDriver = $false
$o = Text { Invoke-Install } @()
Check ($script:rc -eq 1 -and $null -eq $global:reg[$BLK] -and $o -like '*Skipped:*the block on driver installs is lifted; run install.cmd again*') 'an early end after a lift did not say the block is lifted'
Reset; $doYes = $true; $null = Text { Invoke-Install } @()
$global:hasDriver = $false; $global:runRc = 7; $exe = MkDisc '999.1'
$o = Text { Invoke-Install } @()
Check ($script:rc -eq 7 -and $o -like '*installer failed (exit 7)*' -and $o -like '*Skipped:*the block on driver installs is lifted; run install.cmd again*') 'a failing installer after a lift did not say the block is lifted'

exit $fail
EOF2
"$pwsh" -NoProfile -File "$t/t.ps1" || { echo "windows install: FAILED"; exit 1; }
echo "windows install: all passed"
