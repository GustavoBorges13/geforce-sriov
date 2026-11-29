#!/bin/sh
# SPDX-License-Identifier: MIT
# The Windows guest tools: the RMSetVgpuGspPluginOffloadMode step. The script runs under PowerShell 7 on
# Linux (pwsh) against in-memory stand-ins for the registry, the PnP cmdlets and pnputil.
# Designed to detect "Code 43 after any device-instance change": the DWORD lives in the class key of one
# device instance, so a new instance needs it again. The class key must be resolved from the device at run
# time, every NVIDIA display class key Windows knows (also of devices not present) must get the value, only present
# devices are restarted, a second run must change nothing, and the removal clears every key it wrote.
# GS_PWSH names another pwsh binary.
set -u
here=$(CDPATH="" cd -- "$(dirname -- "$0")" && pwd)
dir=$here/../../guest-tools/windows
pwsh=${GS_PWSH:-pwsh}
command -v "$pwsh" >/dev/null 2>&1 || { echo "windows tools: FAILED, needs pwsh (PowerShell 7) to run the Windows scripts; set GS_PWSH"; exit 1; }
t=$(mktemp -d) || exit 1
trap 'rm -rf "$t"' EXIT INT TERM
bad=0
export GS_DIR=$dir

# The guest setting.
cat >"$t/gsp.ps1" <<'EOF'
. (Join-Path $env:GS_DIR 'driver-setting.ps1')
$fail = 0
function Check($ok, $what) { if (-not $ok) { Write-Host "gsp: $what"; $script:fail = 1 } }
$CLS = 'HKLM:\SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}'
$global:reg = @{}; $global:writes = 0; $global:restarts = 0; $global:instance = '0007'; $global:status = 'Error'
function Get-RegVal($p, $n) { $global:reg["$p|$n"] }
function Set-RegVal($p, $n, $v, $type) { $global:reg["$p|$n"] = $v; $global:writes++ }
function Get-PnpDevice { [pscustomobject]@{ InstanceId = 'PCI\VEN_10DE&DEV_26B1&SUBSYS_00000000&REV_A1\3&0'; FriendlyName = 'NVIDIA RTX6000-Ada-2Q'; Status = $global:status }
	[pscustomobject]@{ InstanceId = 'ROOT\BASICDISPLAY\0000'; FriendlyName = 'Microsoft Basic Display Adapter'; Status = 'OK' } }
function Get-PnpDeviceProperty { [pscustomobject]@{ Data = '{4d36e968-e325-11ce-bfc1-08002be10318}\' + $global:instance } }
function Restart-NvDevice($id) { $global:restarts++; $global:status = 'OK' }
function Quiet($sb) { & $sb 6>$null }
function Key($n) { "$CLS\$n" }

# Code 43 device: the class key comes from the device, both keys get 0, the device is restarted.
$rc = Quiet { Invoke-GspApply }
Check ($rc -eq 0) 'apply on a Code 43 device did not succeed'
Check ($global:reg["$(Key '0007')|$NAME"] -eq 0) 'the DWORD is not in the class key resolved from the device'
Check ($global:reg["$SVC|$NAME"] -eq 0) 'the DWORD is not in the nvlddmkm service key'
Check (-not ($global:reg.Keys | Where-Object { $_ -like '*BASICDISPLAY*' -or $_ -like '*\0000|*' })) 'a non-NVIDIA display device was changed'
Check ($global:restarts -eq 1) 'the device was not restarted once'
Check (-not $global:reg.ContainsKey("$SVC|$BW_NAME") -and -not $global:reg.ContainsKey("$(Key '0007')|$BW_NAME")) 'an Ada device got the Blackwell DWORD'

# Second run: idempotent. Nothing written, nothing restarted.
$global:writes = 0
$rc = Quiet { Invoke-GspApply }
Check ($rc -eq 0 -and $global:writes -eq 0 -and $global:restarts -eq 1) 'a second apply changed something'

# New device instance (Code 43 again): the new class key gets the DWORD, the service key is left alone.
$global:instance = '0008'; $global:status = 'Error'; $global:writes = 0
$rc = Quiet { Invoke-GspApply }
Check ($global:reg["$(Key '0008')|$NAME"] -eq 0) 'the class key of the new device instance did not get the DWORD'
Check ($global:restarts -eq 2) 'the new device instance was not restarted'
Check ($global:writes -eq 1) 'apply for a new instance wrote more than the new key'

# A class key that holds another value gets 0.
$global:reg = @{}; $global:instance = '0009'; $global:status = 'OK'
$global:reg["$(Key '0009')|$NAME"] = 1
$rc = Quiet { Invoke-GspApply }
Check ($global:reg["$(Key '0009')|$NAME"] -eq 0) 'a class key holding 1 was not set to 0'

# A Blackwell vGPU (DEV_2BB5) also gets Rm4598628=0xbf5ae9c6 in both keys, once; the GSP DWORD stays 0.
function Get-PnpDevice { [pscustomobject]@{ InstanceId = 'PCI\VEN_10DE&DEV_2BB5&SUBSYS_204E10DE&REV_A1\3&0'; FriendlyName = 'NVIDIA RTX PRO 6000 Blackwell'; Status = 'OK' } }
$global:reg = @{}; $global:instance = '0010'; $global:writes = 0
$rc = Quiet { Invoke-GspApply }
Check ($rc -eq 0 -and $global:writes -eq 4) 'a Blackwell device did not get both DWORDs in both keys'
Check ([uint32]([int64]$global:reg["$SVC|$BW_NAME"] -band 0xFFFFFFFFL) -eq 3210406342 -and [uint32]([int64]$global:reg["$(Key '0010')|$BW_NAME"] -band 0xFFFFFFFFL) -eq 3210406342) 'Rm4598628 is not 0xbf5ae9c6'
Check ($global:reg["$SVC|$NAME"] -eq 0) 'the GSP DWORD was lost on a Blackwell device'
$global:writes = 0
$rc = Quiet { Invoke-GspApply }
Check ($rc -eq 0 -and $global:writes -eq 0) 'a second apply on a Blackwell device changed something'

# Every NVIDIA display class key gets the values, present or not (MatchingDeviceId pci\ven_10de*); another vendor's key and
# the Properties subkey are left alone; only the present device is restarted, and a second run writes nothing.
function Get-PnpDevice { [pscustomobject]@{ InstanceId = 'PCI\VEN_10DE&DEV_26B1&SUBSYS_00000000&REV_A1\3&0'; FriendlyName = 'NVIDIA RTX6000-Ada-2Q'; Status = 'OK' } }
function Get-RegSubkeys($p) { if ($p -eq $CLS) { '0003'; '0004'; '0007'; 'Properties' } }
$global:reg = @{ "$(Key '0003')|MatchingDeviceId" = 'pci\ven_10de&dev_26b1&subsys_00000000'; "$(Key '0004')|MatchingDeviceId" = 'pci\ven_1234&dev_1111'
	"$(Key '0007')|MatchingDeviceId" = 'pci\ven_10de&dev_26b1&subsys_00000000' }
$global:instance = '0007'; $global:writes = 0; $global:restarts = 0
$rc = Quiet { Invoke-GspApply }
Check ($rc -eq 0 -and $global:reg["$(Key '0003')|$NAME"] -eq 0 -and $global:reg["$(Key '0007')|$NAME"] -eq 0) 'a class key of a device that is not present did not get the value'
Check ($null -eq $global:reg["$(Key '0004')|$NAME"] -and -not ($global:reg.Keys | Where-Object { $_ -like '*Properties*' })) 'another vendor key or Properties was changed'
Check ($global:writes -eq 3 -and $global:restarts -eq 1) "not one write per key (service, 0003, 0007) and one restart: writes=$($global:writes) restarts=$($global:restarts)"
$global:writes = 0
$rc = Quiet { Invoke-GspApply }
Check ($rc -eq 0 -and $global:writes -eq 0 -and $global:restarts -eq 1) 'a second apply over every key changed something'
# a value written only to a key of a device that is not present restarts no present device
$global:reg.Remove("$(Key '0003')|$NAME")
$rc = Quiet { Invoke-GspApply }
Check ($global:reg["$(Key '0003')|$NAME"] -eq 0 -and $global:restarts -eq 1) 'a write to a non-present key restarted the present device'

# Removal (uninstall.cmd offers it): every key apply writes loses both values; nothing else changes.
function Remove-RegVal($p, $n) { $global:reg.Remove("$p|$n") }
Check (Test-GspPresent) 'the values were not seen before the removal'
$null = Quiet { Invoke-GspRemove }
Check (-not (Test-GspPresent) -and -not ($global:reg.Keys | Where-Object { $_ -like "*|$NAME" -or $_ -like "*|$BW_NAME" }) -and $global:reg["$(Key '0004')|MatchingDeviceId"]) 'the removal left a value or changed another one'

# No NVIDIA adapter: a plain failure, nothing written.
function Get-PnpDevice { [pscustomobject]@{ InstanceId = 'ROOT\BASICDISPLAY\0000'; FriendlyName = 'Microsoft Basic Display Adapter'; Status = 'OK' } }
$global:reg = @{}; $global:writes = 0
$rc = Quiet { Invoke-GspApply }
Check ($rc -eq 1 -and $global:writes -eq 0) 'no NVIDIA adapter was not a plain failure'
exit $fail
EOF
"$pwsh" -NoProfile -File "$t/gsp.ps1" || { echo "guest setting step failed"; bad=1; }

# Nothing of ours keeps running in the guest: the scripts create no scheduled task, service or startup entry.
if grep -Eqi 'Register-ScheduledTask|schtasks|New-Service|sc\.exe +create|CurrentVersion\\Run' "$dir"/*.ps1 "$here/../../guest-tools/install.cmd"; then echo "the Windows tools create something that runs later"; bad=1; fi

# The driver file servicing step: the package folder comes from the device, the original is saved once, the
# hash of the file on disk decides, and a failed replace puts the original back.
cat >"$t/drv.ps1" <<'EOF2'
$root = $env:GS_TMP
$sep = [IO.Path]::DirectorySeparatorChar
$env:ProgramData = Join-Path $root 'pd'
$env:SystemRoot = Join-Path $root 'win'
. (Join-Path $env:GS_DIR 'driver-file.ps1')
$fail = 0
function Check($ok, $what) { if (-not $ok) { Write-Host "driver-file: $what"; $script:fail = 1 } }
function Quiet($sb) { & $sb 6>$null }
$global:log = @(); $global:corrupt = $false
function Stop-NvService { $global:log += 'stop' }
function Start-NvService { $global:log += 'start' }
function Grant-FileAccess($p) { $global:log += 'grant' }
# a copy that writes the wrong bytes: the on-disk hash then differs from the source
function Copy-Item { param($LiteralPath, $Destination, [switch]$Force)
	if ($global:corrupt -and $LiteralPath -like '*src*') { [IO.File]::WriteAllText($Destination, 'garbage') } else { [IO.File]::Copy($LiteralPath, $Destination, $true) } }

# Device lookup: the DriverStore folder the NVIDIA adapter's drivers load from; a non-NVIDIA display adapter is ignored.
$pkgDir = Join-Path $STORE 'nv_dispi.inf_amd64_abc'
New-Item -ItemType Directory -Path $pkgDir -Force | Out-Null
function Get-CimInstance { [pscustomobject]@{ Name = 'Basic'; PNPDeviceID = 'ROOT\BASICDISPLAY\0000'; DriverVersion = '10.0.26100.1'; InstalledDisplayDrivers = $null }
	[pscustomobject]@{ Name = 'NVIDIA RTX6000-Ada-2Q'; PNPDeviceID = 'PCI\VEN_10DE&DEV_26B1\3&0'; DriverVersion = '32.0.15.6094'
		InstalledDisplayDrivers = 'C:\WINDOWS\System32\DriverStore\FileRepository\nv_dispi.inf_amd64_abc\nvldumdx.dll' } }
$pkg = Get-ActivePackage

# Replace / revert against real files.
$dll = Join-Path $pkgDir 'nvwgf2umx.dll'; $src1 = Join-Path $root 'src1'; $src2 = Join-Path $root 'src2'; $absent = Join-Path $root 'absent'
[IO.File]::WriteAllText($dll, 'original')
[IO.File]::WriteAllText($src1, 'replacement one')
[IO.File]::WriteAllText($src2, 'replacement two')
$h1 = Get-Sha256 $src1; $h0 = Get-Sha256 $dll
$saved = Join-Path (Join-Path $DATA '32.0.15.6094') 'nvwgf2umx.dll'

$rc = Quiet { Invoke-Replace 'nvwgf2umx.dll' $src1 }
Check ($rc -eq 0) 'replace did not succeed'
Check ((Get-Sha256 $dll) -eq $h1) 'the package file is not the source'
Check ((Get-Sha256 $saved) -eq $h0 -and (Read-SavedHash $saved) -eq $h0) 'the original was not saved with its SHA-256'
Check (($global:log -join ',') -eq 'stop,grant,grant,start') "service not stopped around the write, or access not granted to the file and its folder: $($global:log -join ',')"
Check ((@(Get-DriverFileStatus) -join "`n") -like '*nvwgf2umx.dll replaced*') 'status does not say replaced'

# A second replace keeps the first original.
$rc = Quiet { Invoke-Replace 'nvwgf2umx.dll' $src2 }
Check ($rc -eq 0 -and (Get-Sha256 $saved) -eq $h0) 'a second replace overwrote the saved original'

# A copy that does not verify: the original comes back, exit 1, service started again.
$global:corrupt = $true; $global:log = @()
$rc = Quiet { Invoke-Replace 'nvwgf2umx.dll' $src1 }
$global:corrupt = $false
Check ($rc -eq 1) 'a hash mismatch did not fail'
Check ((Get-Sha256 $dll) -eq $h0) 'a hash mismatch did not restore the original'
Check ($global:log[-1] -eq 'start') 'the service was not started after a failed replace'

# Revert from the replaced state.
[IO.File]::WriteAllText($dll, 'replacement one')
$rc = Quiet { Invoke-Revert 'nvwgf2umx.dll' }
Check ($rc -eq 0 -and (Get-Sha256 $dll) -eq $h0) 'revert did not restore the original'
Check ((@(Get-DriverFileStatus) -join "`n") -like '*nvwgf2umx.dll original*') 'status does not say original after revert'

# A mismatch on the very first replace restores the original.
Remove-Item -Recurse -Force $DATA
$global:corrupt = $true
$rc = Quiet { Invoke-Replace 'nvwgf2umx.dll' $src1 }
$global:corrupt = $false
Check ($rc -eq 1 -and (Get-Sha256 $dll) -eq $h0) 'a first replace that failed did not restore the original'

# Errors: unknown file, missing source, nothing saved, a path as -Name, a corrupted saved original.
Check ((Quiet { Invoke-Replace 'nope.dll' $src1 }) -eq 1) 'a file that is not in the package was not a failure'
Check ((Quiet { Invoke-Replace 'nvwgf2umx.dll' $absent }) -eq 1) 'a missing source was not a failure'
Remove-Item -Recurse -Force $DATA
Check ((Quiet { Invoke-Revert 'nvwgf2umx.dll' }) -eq 1) 'revert with nothing saved was not a failure'
$threw = $false; try { Test-FileName '..\x.dll' } catch { $threw = $true }
Check $threw 'a -Name with a folder was accepted'
Quiet { Invoke-Replace 'nvwgf2umx.dll' $src1 } | Out-Null
[IO.File]::WriteAllText($saved, 'tampered')
Check ((Quiet { Invoke-Revert 'nvwgf2umx.dll' }) -eq 1) 'a saved original that does not match its hash was used'

# A file that already is the source: nothing to do, and it is never saved as the original.
Remove-Item -Recurse -Force $DATA
[IO.File]::WriteAllText($dll, 'replacement one')
Check ((Quiet { Invoke-Replace 'nvwgf2umx.dll' $src1 }) -eq 0 -and -not (Test-Path -LiteralPath $saved)) 'a file that already is the source was saved as the original'
exit $fail
EOF2
GS_TMP=$t/drvroot
export GS_TMP
mkdir -p "$GS_TMP"
"$pwsh" -NoProfile -File "$t/drv.ps1" || { echo "driver file step failed"; bad=1; }

[ "$bad" = 0 ] || { echo "windows tools: FAILED"; exit 1; }
echo "windows tools: the guest setting is resolved per device, written to every NVIDIA class key, idempotent and removable; the driver file is replaced, verified and reverted"
