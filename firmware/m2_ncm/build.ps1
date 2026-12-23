# Build one variant. Usage: .\build.ps1 [-Variant recovery|<name>]   -> build_<name>\, uses sdkconfig.test_<name> when it exists.
param([string]$Variant = 'bench')
$ErrorActionPreference = 'Continue'
. "$PSScriptRoot\..\..\tools\idf55-env.ps1" -Name m2_ncm
$here = $PSScriptRoot
$extra = ''
if (Test-Path "$here\sdkconfig.test_$Variant") { $extra = "sdkconfig.test_$Variant" }
idf.py -C $here -B "$here\build_$Variant" -D "SDKCONFIG=$here\build_$Variant\sdkconfig" -D "EXTRA_DEFAULTS=$extra" -D IDF_TARGET=esp32s3 build
exit $LASTEXITCODE
