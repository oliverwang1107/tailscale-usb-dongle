# Build the NVS encryption test app (work package nvsenc). Writes build\<Key>\ and build\<Key>.log. Never flashes.
#   .\build.ps1               fixed public test key, no eFuse needed     -> build\fixed
#   .\build.ps1 -Key hmac     HMAC key in eFuse BLOCK_KEY5                -> build\hmac
param([ValidateSet('fixed', 'hmac')][string]$Key = 'fixed')
$ErrorActionPreference = 'Continue'
$here = $PSScriptRoot
$k = $Key
. "$PSScriptRoot\..\..\tools\idf55-env.ps1" -Name nvsenc
$b = Join-Path $here "build\$k"
New-Item -ItemType Directory -Force $b | Out-Null
Remove-Item (Join-Path $b 'sdkconfig') -ErrorAction SilentlyContinue
# One build at a time on this PC, whichever copy of the tree it comes from (as firmware\dongle\build.ps1)
$lock = New-Object Threading.Mutex($false, 'Local\dongle-build')
try { [void]$lock.WaitOne() } catch [Threading.AbandonedMutexException] { }
idf.py -C $here -B $b -D "SDKCONFIG=$b\sdkconfig" -D "NVS_TEST_KEY=$k" -D IDF_TARGET=esp32s3 build *>&1 |
    Tee-Object -FilePath (Join-Path $here "build\$k.log") | Select-Object -Last 15
$rc = $LASTEXITCODE
$lock.ReleaseMutex()
if ($rc -ne 0) { Write-Output "BUILD FAILED ($rc)" }
exit $rc
