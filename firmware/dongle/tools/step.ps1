# Timestamped step marker in logs\phase2\steps.log (written before each step). Usage: powershell -File step.ps1 "<text>"
param([string]$Text)
$log = Join-Path (Split-Path -Parent $PSScriptRoot) $(if ($env:DONGLE_STEPLOG) { $env:DONGLE_STEPLOG } else { 'logs\phase2\steps.log' })
$line = "{0} STEP {1}" -f (Get-Date -Format 's'), $Text
Add-Content -Encoding utf8 $log $line
$line
