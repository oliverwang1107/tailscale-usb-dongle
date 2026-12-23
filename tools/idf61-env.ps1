param([Parameter(Mandatory)][string]$Name)
# -Name: one component cache per work package. Two first-time builds sharing a cache corrupt it (seen 2026-12-21).
# ESP-IDF v6.1.1 (esp32s3 compiler only). Use:  . <repo>\tools\idf61-env.ps1 -Name <package>
# Only changes the current PowerShell process. Same content as C:\esp\nomodem-env.ps1 (owned by another project, so not edited).
. C:\esp\nomodem-env.ps1
$env:IDF_COMPONENT_CACHE_PATH = "$(Split-Path $PSScriptRoot)\.cache\61-$Name"
New-Item -ItemType Directory -Force $env:IDF_COMPONENT_CACHE_PATH | Out-Null
