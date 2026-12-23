param([Parameter(Mandatory)][string]$Name)
# -Name: one component cache per work package. Two first-time builds sharing a cache corrupt it (seen 2026-12-21).
# ESP-IDF v5.5.0 (esp32s3 + esp32p4 compilers). Use:  . <repo>\tools\idf55-env.ps1 -Name <package>
# Only changes the current PowerShell process.
Remove-Item Env:MSYSTEM -ErrorAction SilentlyContinue
$env:IDF_TOOLS_PATH = 'C:\Espressif'
if (-not $env:DONGLE_IDF55) { $env:DONGLE_IDF55 = "$env:USERPROFILE\esp\v5.5\esp-idf" }    # set it first if ESP-IDF v5.5.0 is elsewhere
$env:IDF_PATH = $env:DONGLE_IDF55
$env:ESP_IDF_VERSION = '5.5'
$env:IDF_PYTHON_ENV_PATH = 'C:\Espressif\python_env\idf5.5_py3.11_env'
$rom = Get-ChildItem 'C:\Espressif\tools\esp-rom-elfs' -Directory -ErrorAction SilentlyContinue | Select-Object -First 1
if ($rom) { $env:ESP_ROM_ELF_DIR = $rom.FullName + '\' }
$xt = (Get-ChildItem 'C:\Espressif\tools\xtensa-esp-elf' -Directory | Select-Object -First 1).FullName + '\xtensa-esp-elf\bin'
$rv = (Get-ChildItem 'C:\Espressif\tools\riscv32-esp-elf' -Directory | Select-Object -First 1).FullName + '\riscv32-esp-elf\bin'
$env:PATH = "$env:IDF_PYTHON_ENV_PATH\Scripts;$xt;$rv;C:\Espressif\tools\cmake\3.30.2\bin;C:\Espressif\tools\ninja\1.12.1;$env:PATH"
function global:idf.py { & "$env:IDF_PYTHON_ENV_PATH\Scripts\python.exe" "$env:IDF_PATH\tools\idf.py" @args }
$env:IDF_COMPONENT_CACHE_PATH = "$(Split-Path $PSScriptRoot)\.cache\55-$Name"
New-Item -ItemType Directory -Force $env:IDF_COMPONENT_CACHE_PATH | Out-Null
