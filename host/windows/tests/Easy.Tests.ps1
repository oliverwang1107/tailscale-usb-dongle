#Requires -Version 5.1
# 測試 Easy-Dongle.ps1 和兩個 .cmd 的流程。Setup / Test / Undo-Dongle.ps1 換成照劇本回答的假腳本，不碰真正的系統，也不要求管理員權限。
# 用法：powershell -NoProfile -ExecutionPolicy Bypass -File tests\Easy.Tests.ps1
$ErrorActionPreference = 'Stop'
$src = Split-Path -Parent $PSScriptRoot
. (Join-Path $src 'Easy-Dongle.ps1')
$root = Join-Path $env:TEMP "easy-dongle-test-$PID"
$script:Here = Join-Path $root '有 空格 & 符號(1)'
[void](New-Item -ItemType Directory -Force $script:Here)

# 假腳本：每次執行拿劇本的下一行「結束碼|文字」，並記下參數；用和真正腳本相同的方式結束（exit (…)）
$fake = @'
param([switch]$TakeOverIcs, [switch]$Repair)
function Main($c, $m) { Write-Host $m -ForegroundColor Yellow; return [int]$c }
$me = [IO.Path]::GetFileNameWithoutExtension($PSCommandPath)
$global:EasyCalls += "$me$(if ($TakeOverIcs) { ' take' })$(if ($Repair) { ' repair' })"
$q = @($global:EasyPlay[$me])
if ($q.Count -gt 1) { $global:EasyPlay[$me] = $q[1..($q.Count - 1)] }
$c, $m = $q[0] -split '\|', 2
exit (Main $c $m)
'@
foreach ($n in 'Setup', 'Test', 'Undo') { Set-Content -Encoding UTF8 "$script:Here\$n-Dongle.ps1" $fake }

$script:Admin = $true; $script:Decline = $false; $script:Answers = @(); $script:Asked = @(); $script:Started = @(); $script:Pass = 0; $script:Fail = 0
function Test-Elevated { $script:Admin }
function Start-Elevated([string]$What) { if ($script:Decline) { throw 'declined' }; $script:Started += $What }
function Read-Answer([string]$Question) {
    $script:Asked += $Question
    if ($Question -like '*按 Enter 關閉*') { return '' }
    if (-not $script:Answers.Count) { throw "沒有預期會問：$Question" }
    $a, $rest = $script:Answers; $script:Answers = @($rest); $a
}
function Wait-Seconds([int]$Seconds) { }

function Play([string]$What, [string[]]$Setup = '0|ok', [string[]]$Test = '0|ok', [string[]]$Undo = '0|ok', [string[]]$Answers = @()) {
    $global:EasyCalls = @(); $global:EasyPlay = @{ 'Setup-Dongle' = $Setup; 'Test-Dongle' = $Test; 'Undo-Dongle' = $Undo }
    $script:Answers = @($Answers); $script:Asked = @(); $script:Started = @()
    $out = @(Invoke-Easy $What 6>&1)
    $script:Code = $out[-1]; $script:Text = ($out | ForEach-Object { "$_" }) -join "`n"
    $script:Calls = $global:EasyCalls -join ','
}
function Check([string]$Name, [bool]$Ok) {
    if ($Ok) { $script:Pass++; "ok    $Name" } else { $script:Fail++; "FAIL  $Name`n      code=$script:Code calls=$script:Calls asked=$($script:Asked.Count)`n$script:Text" }
}
$S = 'Setup-Dongle'; $T = 'Test-Dongle'; $U = 'Undo-Dongle'
$noName = '0|[注意] 隨身棒還沒登入 tailnet。主機名稱這次沒有設定，用 100.x 位址不受影響'
$take = '4|[停止] 網路共用現在（或以前）是給別張網卡用的。確定要改給隨身棒用，加 -TakeOverIcs 再執行一次'

Play Setup
Check '一次成功：設定、檢查各一次，沒有多問' ($Code -eq 0 -and $Calls -eq "$S,$T" -and $Text -match '設定完成' -and $Asked.Count -eq 1)
Check '…過程有存成檔案' ((Get-Content -Raw -Encoding UTF8 "$script:Here\dongle.log") -match '設定完成')
$temp = $env:TEMP; $env:TEMP = Join-Path $root 'temp'; [void](New-Item -ItemType Directory -Force $env:TEMP)
Remove-Item "$script:Here\dongle.log"; [void](New-Item -ItemType Directory "$script:Here\dongle.log")   # 這個名稱寫不進去，和唯讀的磁碟一樣
Play Setup
Check '資料夾不能寫：過程改存到暫存資料夾，並說出正確的位置' ($Code -eq 0 -and $Text.Contains("$env:TEMP\dongle.log") -and (Get-Content -Raw -Encoding UTF8 "$env:TEMP\dongle.log") -match '設定完成')
Remove-Item "$script:Here\dongle.log"; $env:TEMP = $temp
Play Setup -Setup '5|找到 0 張網卡', '5|找到 0 張網卡', '0|ok' -Answers '', ''
Check '沒插隨身棒：請使用者插上，重試到成功' ($Code -eq 0 -and $Calls -eq "$S,$S,$S,$T" -and $Asked[0] -match '插上')
Play Setup -Setup '3|官方 Tailscale 正在連線', '0|ok' -Answers ''
Check '官方 Tailscale 連線中：說明後重試' ($Code -eq 0 -and $Calls -eq "$S,$S,$T" -and $Asked[0] -match 'Disconnect')
Play Setup -Setup $take, '0|ok' -Answers 'y'
Check '網路共用給別人用，同意：才加 -TakeOverIcs' ($Code -eq 0 -and $Calls -eq "$S,$S take,$T")
foreach ($a in '', 'n', 'yes?') {
    Play Setup -Setup $take, '0|ok' -Answers $a
    Check "網路共用給別人用，回答「$a」：不接手，停止" ($Code -eq 4 -and $Calls -eq $S -and $Text -match '已取消')
}
Play Setup -Setup $take, $take -Answers 'y'
Check '同意後還是衝突：停止，不會一直問' ($Code -eq 4 -and $Calls -eq "$S,$S take")
Play Setup -Setup '4|可能開著「行動熱點」'
Check '其他衝突：直接停止，不檢查、不接手' ($Code -eq 4 -and $Calls -eq $S -and $Text -notmatch '設定完成')
Play Setup -Setup '1|網路共用開了，但位址不能用'
Check '設定失敗：回報失敗' ($Code -eq 1 -and $Calls -eq $S -and $Text -notmatch '設定完成')
Play Setup -Test '1|隨身棒還沒登入', '1|隨身棒還沒登入', '0|ok'
Check '隨身棒慢慢才連上：等到正常，不用修復' ($Code -eq 0 -and $Calls -eq "$S,$T,$T,$T")
Play Setup -Setup $noName, '0|ok'
Check '第一次沒設到名稱：連上後自動補一次' ($Code -eq 0 -and $Calls -eq "$S,$T,$S,$T")
Play Setup -Test (@('1|ping 不到隨身棒') * 6 + '0|ok')
Check '一直不通：修復一次後成功' ($Code -eq 0 -and $Calls -eq "$S,$((@($T) * 6) -join ','),$S repair,$T")
Play Setup -Setup $take, '0|ok' -Test (@('1|ping 不到隨身棒') * 6 + '0|ok') -Answers 'Y'
Check '…接手過的，修復時也帶著同意' ($Code -eq 0 -and $Calls -match "$S take repair")
Play Setup -Test '1|[異常] ping 不到隨身棒'
Check '修復後還是不通：回報失敗，列出異常，只修一次' ($Code -eq 1 -and @($Calls -split ',' | Where-Object { $_ -match 'repair' }).Count -eq 1 -and $Text -match '沒有全部通過' -and $Text -match 'ping 不到隨身棒')
Play Setup -Test '1|ping 不到。這台電腦的 VPN 或防火牆擋下了封包'
Check 'VPN 擋住：修復沒有用，馬上說明' ($Code -eq 1 -and $Calls -eq "$S,$T" -and $Text -match 'VPN 或防火牆')
Play Undo
Check '還原成功' ($Code -eq 0 -and $Calls -eq $U -and $Text -match '還原完成')
Play Undo -Undo '5|隨身棒沒有插著', '0|ok' -Answers ''
Check '沒插著就還原：請使用者插上再試' ($Code -eq 0 -and $Calls -eq "$U,$U")
Play Undo -Undo '1|這些項目沒有還原成功'
Check '還原失敗：回報失敗' ($Code -eq 1 -and $Calls -eq $U -and $Text -notmatch '還原完成')
$script:Admin = $false; Play Undo
Check '不是管理員：只要求權限，自己什麼都不做' ($Code -eq 0 -and $Calls -eq '' -and "$Started" -eq 'Undo')
$script:Decline = $true; Play Setup
Check '使用者按「否」：說明沒有改任何東西' ($Calls -eq '' -and $Text -match '沒有改任何東西')

# Easy-Dongle.ps1 靠這些訊息判斷下一步：真正的腳本改了文字，這裡要跟著失敗
$real = (Get-Content -Raw -Encoding UTF8 (Join-Path $src 'DongleCommon.ps1')) + (Get-Content -Raw -Encoding UTF8 (Join-Path $src 'Test-Dongle.ps1'))
foreach ($m in '加 -TakeOverIcs', '主機名稱這次沒有設定', 'VPN 或防火牆擋下', '官方 Tailscale 正在連線') { Check "真正的腳本有這句：$m" ($real.Contains($m)) }

# 真的從 .cmd 執行，只有 Easy-Dongle.ps1 是假的
foreach ($pair in @('Setup.cmd', 'Setup'), @('Undo.cmd', 'Undo')) {
    $cmd = Join-Path $script:Here $pair[0]; Copy-Item (Join-Path $src $pair[0]) $cmd
    Remove-Item "$script:Here\Easy-Dongle.ps1" -ErrorAction SilentlyContinue
    $psi = New-Object Diagnostics.ProcessStartInfo $cmd; $psi.UseShellExecute = $false; $psi.RedirectStandardInput = $true; $psi.RedirectStandardOutput = $true
    $psi.StandardOutputEncoding = [Text.Encoding]::UTF8; $psi.CreateNoWindow = $true
    $run = { $p = [Diagnostics.Process]::Start($psi); $p.StandardInput.WriteLine(''); $p.StandardInput.Close(); $script:Text = $p.StandardOutput.ReadToEnd(); $p.WaitForExit(); $script:Code = $p.ExitCode }
    & $run; Check "$($pair[0])：沒有解壓縮時會說明" ($Code -eq 1 -and $Text -match '解壓縮')
    Set-Content -Encoding UTF8 "$script:Here\Easy-Dongle.ps1" 'param($Action) [Console]::Out.WriteLine("ran $Action $PSScriptRoot"); exit 0'
    & $run; Check "$($pair[0])：帶對參數，路徑有空格和符號也可以" ($Code -eq 0 -and $Text -match "ran $($pair[1]) " -and $Text -match '\(1\)')
}
Remove-Item -Recurse -Force $root
"`n結果：$script:Pass 通過，$script:Fail 失敗"
exit [int]($script:Fail -gt 0)
