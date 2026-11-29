# driver-setting.ps1: the guest settings of the NVIDIA vGPU display adapter(s) of a Windows guest: RMSetVgpuGspPluginOffloadMode=0, and on
# a Blackwell vGPU also Rm4598628=0xbf5ae9c6 (the same value the host needs; linux/install.sh sets it the same way).
#   powershell -ExecutionPolicy Bypass -File driver-setting.ps1 apply    (run as administrator; install.cmd does this)
#   powershell -ExecutionPolicy Bypass -File driver-setting.ps1 status
# Without the first DWORD the adapter shows Code 43. Each DWORD must be in the adapter's display-class key AND in the nvlddmkm service key.
# Windows gives every device instance (a new VF, another PCI slot) its own class key. apply writes the values into the class key of
# every NVIDIA display device Windows knows, present or not (MatchingDeviceId pci\ven_10de*), so going back to an earlier slot
# finds them; a device instance that Windows creates later has no value until the tools run again. Only present devices are
# restarted. apply works while the device shows Code 43. uninstall.cmd offers to remove the values (Invoke-GspRemove); without
# them the adapter shows Code 43 again.
param([ValidateSet('apply', 'status')][string]$Action)
$ErrorActionPreference = 'Stop'
$NAME = 'RMSetVgpuGspPluginOffloadMode'
$BW_NAME = 'Rm4598628'
$BW_VALUE = [Convert]::ToUInt32('bf5ae9c6', 16)   # 0xbf5ae9c6; read back as Int32 by the registry cmdlets
$SVC = 'HKLM:\SYSTEM\CurrentControlSet\Services\nvlddmkm'
$CLASS = 'HKLM:\SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}'   # the display adapter class
function Get-RegVal($path, $name) { (Get-ItemProperty -LiteralPath $path -Name $name -ErrorAction SilentlyContinue).$name }
function Set-RegVal($path, $name, $value, $type) {
	if (-not (Test-Path -LiteralPath $path)) { New-Item -Path $path -Force | Out-Null }   # only for a missing key: -Force on an existing key clears its subkeys
	Set-ItemProperty -LiteralPath $path -Name $name -Value $value -Type $type
}
function Remove-RegVal($path, $name) { Remove-ItemProperty -LiteralPath $path -Name $name -ErrorAction SilentlyContinue }
function Get-RegSubkeys($path) { Get-ChildItem -LiteralPath $path -ErrorAction SilentlyContinue | ForEach-Object { $_.PSChildName } }
function Get-NvDisplayDevices {   # present NVIDIA display devices (also with Code 43), each with its class key resolved from the device
	foreach ($d in @(Get-PnpDevice -Class Display -PresentOnly -ErrorAction SilentlyContinue | Where-Object { $_.InstanceId -like 'PCI\VEN_10DE*' })) {
		$drv = (Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName DEVPKEY_Device_Driver -ErrorAction SilentlyContinue).Data
		if (-not $drv) { continue }   # no driver installed on this device yet
		[pscustomobject]@{ InstanceId = $d.InstanceId; Name = $d.FriendlyName; Status = "$($d.Status)"; ClassKey = 'HKLM:\SYSTEM\CurrentControlSet\Control\Class\' + $drv }
	}
}
function Get-NvClassKeys {   # the class key of every NVIDIA display device instance Windows knows, present or not
	foreach ($n in @(Get-RegSubkeys $CLASS)) {
		if ($n -notmatch '^\d{4}$') { continue }   # 0000, 0001...; not Properties
		if ("$(Get-RegVal "$CLASS\$n" 'MatchingDeviceId')" -like 'pci\ven_10de*') { "$CLASS\$n" }
	}
}
function Get-GuestKeys($devs) {   # the service key, the present devices' class keys and every other NVIDIA class key, each once
	$seen = @{}   # case-insensitive, like registry paths
	foreach ($k in @($SVC) + @($devs | ForEach-Object { $_.ClassKey }) + @(Get-NvClassKeys)) {
		if ($k -and -not $seen.ContainsKey($k)) { $seen[$k] = $true; $k }
	}
}
function Restart-NvDevice($id) { $o = & pnputil.exe /restart-device "$id" 2>&1; if ($LASTEXITCODE -ne 0) { throw "pnputil /restart-device failed ($LASTEXITCODE): $o" } }
function Test-BlackwellDevice($d) {   # a Blackwell vGPU shows the ID the host presents for every Blackwell card (10de:2bb5)
	"$($d.InstanceId)" -like 'PCI\VEN_10DE&DEV_2BB5*'
}
function Test-DwordIs($cur, [uint32]$want) { $null -ne $cur -and ([uint32]([int64]$cur -band 0xFFFFFFFFL)) -eq $want }
function Get-GuestDwords($devs) {   # the DWORDs to hold: the GSP setting always, Rm4598628 when a device is a Blackwell vGPU
	$w = @([pscustomobject]@{ Name = $NAME; Value = [uint32]0 })
	if (@($devs | Where-Object { Test-BlackwellDevice $_ }).Count) { $w += [pscustomobject]@{ Name = $BW_NAME; Value = $BW_VALUE } }
	$w
}
function Test-GuestDwordsNeeded($devs) {   # any key that does not hold every DWORD it should
	foreach ($t in @(Get-GuestKeys $devs)) {
		foreach ($w in @(Get-GuestDwords $devs)) { if (-not (Test-DwordIs (Get-RegVal $t $w.Name) $w.Value)) { return $true } }
	}
	$false
}
function Invoke-GspApply {
	$devs = @(Get-NvDisplayDevices)
	if (-not $devs.Count) { Write-Host 'No NVIDIA display adapter with an installed driver was found. Install the NVIDIA vGPU guest driver first, then run this again.'; return 1 }
	$changed = @{}
	foreach ($t in @(Get-GuestKeys $devs)) {
		foreach ($w in @(Get-GuestDwords $devs)) {
			if (Test-DwordIs (Get-RegVal $t $w.Name) $w.Value) { continue }   # idempotent: already set, nothing to write
			Set-RegVal $t $w.Name $w.Value DWord; $changed[$t] = $true
			Write-Host ('Set {0}=0x{1:x} in {2}' -f $w.Name, $w.Value, $t)
		}
	}
	if (-not $changed.Count) { Write-Host "$((@(Get-GuestDwords $devs) | ForEach-Object { $_.Name }) -join ', ') already set in every key." }
	# a present device is restarted when its key or the service key changed, or it is not OK; one that cannot be restarted is not a
	# failure: the setting is in the registry and a computer restart applies it
	foreach ($d in $devs) {
		if (-not $changed.ContainsKey($d.ClassKey) -and -not $changed.ContainsKey($SVC) -and $d.Status -eq 'OK') { Write-Host "$($d.Name): status OK, not restarted."; continue }
		try { Restart-NvDevice $d.InstanceId; Write-Host "$($d.Name): restarted." } catch { Write-Host "$($d.Name): could not be restarted ($_). Restart the computer to apply the setting." }
	}
	foreach ($d in @(Get-NvDisplayDevices)) { Write-Host "$($d.Name): status $($d.Status)" }
	0
}
function Test-GspPresent {   # any key that holds one of the values
	foreach ($t in @(Get-GuestKeys @(Get-NvDisplayDevices))) { foreach ($n in $NAME, $BW_NAME) { if ($null -ne (Get-RegVal $t $n)) { return $true } } }
	$false
}
function Invoke-GspRemove {   # removes both values from every key apply writes
	foreach ($t in @(Get-GuestKeys @(Get-NvDisplayDevices))) {
		foreach ($n in $NAME, $BW_NAME) { if ($null -ne (Get-RegVal $t $n)) { Remove-RegVal $t $n; Write-Host "Removed $n from $t" } }
	}
	0
}
function Get-GspStatus { Get-NvDisplayDevices | ForEach-Object { "$($_.Name) status=$($_.Status) class=$(Get-RegVal $_.ClassKey $NAME) $BW_NAME=$(Get-RegVal $_.ClassKey $BW_NAME)" }; "nvlddmkm=$(Get-RegVal $SVC $NAME) $BW_NAME=$(Get-RegVal $SVC $BW_NAME)" }
switch ($Action) {
	'apply' { exit (Invoke-GspApply) }
	'status' { Get-GspStatus }
}
