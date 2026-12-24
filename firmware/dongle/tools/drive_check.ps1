# The stick as Windows sees it: network card, console and drive, each with its driver running, and the drive's content.
# Changes nothing on the PC. Exit 1 if something is wrong.
#   tools\drive_check.ps1 -Mac d8:3b:da:00:00:a0 [-Seconds 40]
param([Parameter(Mandatory)][string]$Mac, [int]$Seconds = 40)
$ErrorActionPreference = 'Continue'
[Console]::OutputEncoding = [Text.Encoding]::UTF8
$serial = ($Mac -replace '[:-]', '').ToUpper(); $src = Join-Path $PSScriptRoot '..\..\..\host\windows'
$script:bad = 0
function Say([bool]$ok, [string]$m) { if (-not $ok) { $script:bad++ }; "$(if ($ok) { 'ok   ' } else { 'WRONG' }) $m" }
function Get-Parts {
    $root = Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object { $_.InstanceId -like "USB\VID_303A&PID_4001\$serial" }
    if (-not $root) { return @() }
    $kids = @((Get-PnpDeviceProperty -InstanceId $root.InstanceId -KeyName DEVPKEY_Device_Children -ErrorAction SilentlyContinue).Data | Where-Object { $_ })
    @($root) + @($kids | ForEach-Object { Get-PnpDevice -InstanceId $_ -ErrorAction SilentlyContinue })
}
$t0 = Get-Date
while ($true) {
    $parts = @(Get-Parts)
    $vol = Get-Volume -ErrorAction SilentlyContinue | Where-Object { $_.FileSystemLabel -eq 'TS-DONGLE' -and $_.DriveLetter } | Select-Object -First 1
    $done = $vol -and $parts.Count -ge 4 -and -not ($parts | Where-Object Status -ne 'OK')
    if ($done -or ((Get-Date) - $t0).TotalSeconds -gt $Seconds) { break }
    Start-Sleep -Milliseconds 500
}
"after $([int]((Get-Date) - $t0).TotalSeconds) s"
foreach ($p in $parts) { Say ($p.Status -eq 'OK') "$($p.Class) $($p.InstanceId -replace '^USB\\VID_303A&PID_4001', '' -replace $serial, '<serial>') $($p.FriendlyName) $(if ($p.Status -ne 'OK') { "problem $($p.Problem)" })" }
foreach ($want in @('Ports', 'MI_00'), @('Net', 'MI_02'), @('USB', 'MI_04')) {
    Say (@($parts | Where-Object { $_.Class -eq $want[0] -and $_.InstanceId -like "*$($want[1])*" }).Count -eq 1) "$($want[0]) on $($want[1])"
}
if (-not $vol) { Say $false 'no drive with the label TS-DONGLE' }
else {
    $d = "$($vol.DriveLetter):\"
    Say ($vol.FileSystem -like 'FAT*' -and $vol.HealthStatus -eq 'Healthy') "drive $d $($vol.FileSystem), $($vol.Size / 1KB) KB, $($vol.DriveType)"
    $see = @(Get-ChildItem $d | ForEach-Object Name); $all = @(Get-ChildItem $d -Force -File)
    Say (($see | Sort-Object) -join '|' -eq ((@('Setup.cmd', 'Undo.cmd', 'README.txt') | Sort-Object) -join '|')) "visible: $($see -join ', ')"
    # Explorer finds any name; cmd.exe, which runs the double-clicked file, does not (see make_drive.py)
    foreach ($f in $see) { Say ("$(& cmd.exe /d /c "if exist $d$f echo found")" -eq 'found') "cmd.exe finds $f" }
    $n = 0
    foreach ($f in $all | Where-Object { $_.Name -ne 'README.txt' }) {
        if ((Get-FileHash $f.FullName).Hash -eq (Get-FileHash (Join-Path $src $f.Name)).Hash) { $n++ } else { Say $false "$($f.Name) differs from host\windows" }
    }
    Say ($n -eq 7 -and $all.Count -eq 8) "$n of 7 scripts are the same as in host\windows"
    $w = try { [IO.File]::WriteAllText("${d}probe.txt", 'x'); 'written' } catch { $_.Exception.InnerException.Message }
    Say ($w -ne 'written' -and -not (Test-Path "${d}probe.txt")) "writing is refused: $w"
}
$h = & python (Join-Path $PSScriptRoot 'board.py') --mac $Mac cmd help --wait 1 2>&1 | ForEach-Object { "$_" }
Say ([bool]($h -match 'download \| reboot')) "console answers: $(($h | Select-Object -Last 1))"
"keyboards $(@(Get-PnpDevice -PresentOnly -Class Keyboard -ErrorAction SilentlyContinue).Count)"
if ($script:bad) { "$($script:bad) wrong"; exit 1 }
'all ok'
