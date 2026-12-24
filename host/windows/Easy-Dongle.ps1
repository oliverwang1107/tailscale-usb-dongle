#Requires -Version 5.1
<#
.SYNOPSIS
「Setup.cmd」和「Undo.cmd」點兩下後執行的流程，平常不用直接執行。
.DESCRIPTION
自己要求管理員權限，再呼叫 Setup / Test / Undo-Dongle.ps1。遇到隨身棒沒插、官方 Tailscale 連線中、網路共用給別張網卡用時，
說明並等使用者處理。過程存進同一個資料夾的 dongle.log，那裡不能寫（隨身棒的磁碟）就存到暫存資料夾。裡面有 tailnet 名稱，不要公開。
#>
[CmdletBinding()]
param([ValidateSet('Setup', 'Undo')][string]$Action = 'Setup')

# 測試（tests\Easy.Tests.ps1）會換掉這幾個小函式和 $script:Here
$script:Here = $PSScriptRoot
function Test-Elevated {
    (New-Object Security.Principal.WindowsPrincipal ([Security.Principal.WindowsIdentity]::GetCurrent())).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}
function Start-Elevated([string]$What) {
    $exe = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
    Start-Process $exe -Verb RunAs -ArgumentList "-NoProfile -ExecutionPolicy Bypass -File `"$PSCommandPath`" -Action $What"
}
function Read-Answer([string]$Question) { Read-Host $Question }
function Wait-Seconds([int]$Seconds) { Start-Sleep -Seconds $Seconds }

function Write-Title([string]$m) { Write-Host "`n== $m ==" -ForegroundColor Cyan }

# 執行同資料夾的腳本，回傳結束碼和全部文字；-Quiet 時不顯示
function Invoke-Step([string]$File, [hashtable]$Params = @{}, [switch]$Quiet) {
    $lines = New-Object System.Collections.Generic.List[object]
    $global:LASTEXITCODE = 1
    & (Join-Path $script:Here $File) @Params 6>&1 | ForEach-Object { $lines.Add($_); if (-not $Quiet) { Show-Line $_ } }
    [pscustomobject]@{ Code = $global:LASTEXITCODE; Lines = $lines; Text = ($lines | ForEach-Object { "$_" }) -join "`n" }
}
function Show-Line($Line) {
    $color = $(if ($Line -is [System.Management.Automation.InformationRecord]) { $Line.MessageData.ForegroundColor })
    if ($null -ne $color) { Write-Host "$Line" -ForegroundColor $color } else { Write-Host "$Line" }
}

# 檢查到正常為止；隨身棒剛設定好要幾秒到幾十秒才會連上
function Wait-Working([int]$Times) {
    for ($n = 1; ; $n++) {
        $t = Invoke-Step 'Test-Dongle.ps1' -Quiet
        if ($t.Code -eq 0 -or $n -ge $Times -or $t.Text -match 'VPN 或防火牆擋下|官方 Tailscale 正在連線') { return $t }
        Write-Host '  隨身棒還在連線，請稍等…'
        Wait-Seconds 5
    }
}

function Invoke-EasySetup {
    Write-Title '設定這台電腦'
    $p = @{}
    while ($true) {
        $s = Invoke-Step 'Setup-Dongle.ps1' $p
        if ($s.Code -eq 0) { break }
        if ($s.Code -eq 5) { [void](Read-Answer "`n請把隨身棒插上，等 5 秒，再按 Enter 重試（要放棄就關掉這個視窗）"); continue }
        if ($s.Code -eq 3) { [void](Read-Answer "`n請在工作列的 Tailscale 圖示選 Disconnect，再按 Enter 重試（要放棄就關掉這個視窗）"); continue }
        if ($s.Code -eq 4 -and -not $p.TakeOverIcs -and $s.Text -match '加 -TakeOverIcs') {
            if ((Read-Answer "`n上面標「注意」的網路共用會關掉，改給隨身棒用，還原時會恢復。輸入 Y 同意，直接按 Enter 取消") -match '^\s*[yY]\s*$') { $p.TakeOverIcs = $true; continue }
            Write-Host '已取消，沒有改任何東西。'
        }
        return $s.Code
    }

    Write-Title '檢查能不能用'
    $t = Wait-Working 6
    if ($s.Text -match '主機名稱這次沒有設定') {
        Write-Host '  補上主機名稱的設定'
        $s = Invoke-Step 'Setup-Dongle.ps1' $p
        if ($s.Code -eq 0) { $t = Wait-Working 2 }
    }
    if ($t.Code -ne 0 -and $t.Text -notmatch 'VPN 或防火牆擋下|官方 Tailscale 正在連線') {
        Write-Title '還沒有通，重新打開網路共用再試一次'
        $r = Invoke-Step 'Setup-Dongle.ps1' (@{ Repair = $true } + $p)
        $t = Wait-Working 6
    }
    $t.Lines | ForEach-Object { Show-Line $_ }
    if ($t.Code -eq 0) { Write-Host "`n設定完成，可以用了。例如：ssh 帳號@機器名稱" -ForegroundColor Green }
    else { Write-Host "`n設定做了，但檢查沒有全部通過，請看上面標「異常」的項目。" -ForegroundColor Yellow }
    $t.Code
}

function Invoke-EasyUndo {
    Write-Title '把這台電腦還原到設定前'
    while ($true) {
        $u = Invoke-Step 'Undo-Dongle.ps1'
        if ($u.Code -ne 5) { break }
        [void](Read-Answer "`n請把隨身棒插上，等 5 秒，再按 Enter 重試（要放棄就關掉這個視窗）")
    }
    if ($u.Code -eq 0) { Write-Host "`n還原完成，可以拔掉隨身棒了。" -ForegroundColor Green }
    else { Write-Host "`n還原沒有全部完成，請看上面的訊息。可以再點兩下「Undo」試一次。" -ForegroundColor Yellow }
    $u.Code
}

function Invoke-Easy([string]$What) {
    if (-not (Test-Elevated)) {
        Write-Host '接下來 Windows 會問「是否要允許此應用程式變更您的裝置？」，請按「是」。'
        try { Start-Elevated $What; return 0 }
        catch { Write-Host "`n沒有取得管理員權限，所以沒有改任何東西。" -ForegroundColor Yellow; [void](Read-Answer '按 Enter 關閉'); return 0 }
    }
    $log = $null
    foreach ($dir in $script:Here, $env:TEMP) {
        $log = Join-Path $dir 'dongle.log'
        # 先自己寫一次：從隨身棒的唯讀磁碟執行時，Start-Transcript 寫不進去也不會報錯；檔案有 UTF-8 標記，中文才不會變亂碼
        try { [IO.File]::AppendAllText($log, "`r`n", [Text.Encoding]::UTF8); [void](Start-Transcript -Path $log -Append -ErrorAction Stop); break } catch { $log = $null }
    }
    try { $code = $(if ($What -eq 'Undo') { Invoke-EasyUndo } else { Invoke-EasySetup }) }
    catch { $code = 1; Write-Host "`n未預期的錯誤：$($_.Exception.Message)" -ForegroundColor Red }
    if ($log) { [void](Stop-Transcript); Write-Host "`n過程存在：$log" }
    [void](Read-Answer '按 Enter 關閉')
    $code
}

if ($MyInvocation.InvocationName -ne '.') { exit (Invoke-Easy $Action) }
