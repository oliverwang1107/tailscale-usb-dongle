#Requires -Version 5.1
<#
.SYNOPSIS
把這台電腦的網路分享給 Tailscale 隨身棒，並且只把 100.64.0.0/10 交給它。
.DESCRIPTION
需要系統管理員權限。預設路由和 DNS 伺服器不會變。隨身棒的韌體支援時，也讓 tailnet 裡的主機名稱可以用
（ssh 主機名稱）：只有這個 tailnet 的字尾會問隨身棒，其他名稱照舊。原始狀態存在 C:\Program Files\TsDongle\state.json，
Undo-Dongle.ps1 依它還原。先加 -Check 看會做哪些事。
.PARAMETER MacAddress
隨身棒網卡的 MAC。省略時找唯一一張 Espressif（USB VID_303A）的網卡。
.PARAMETER UsbId
用 USB 識別碼找，例如 'VID_303A&PID_4001'。
.PARAMETER SourceAdapter
要分享的網卡名稱，例如 'Ethernet'。省略時用目前預設路由的那張，乙太網路和 Wi-Fi 都可以。
.PARAMETER DongleIP
隨身棒的固定位址，預設 192.168.137.2。
.PARAMETER Check
只檢查並列出會做的事，不改任何東西，不需要管理員權限。
.PARAMETER Repair
把網路共用關掉再打開，並補上路由。重新插拔後不通時使用。
.PARAMETER TakeOverIcs
網路共用現在（或以前）給別張網卡用時，允許改給隨身棒。原本的設定會存檔，Undo-Dongle.ps1 會原樣恢復。
.PARAMETER InstallRepairTask
另外建立排程工作，開機和重新插上時自動修復。預設不建立。
.PARAMETER NoNames
不設定主機名稱（之前設定過的會移除），只用 100.x 位址。
.PARAMETER TailnetSuffix
tailnet 的 DNS 字尾。平常不用給，會向隨身棒問；只有字尾不是 <名稱>.ts.net（自架的控制伺服器）時才需要。
.PARAMETER Auto
內部使用：由排程工作呼叫。
#>
[CmdletBinding()]
param(
    [string]$MacAddress, [string]$UsbId, [string]$SourceAdapter, [string]$DongleIP, [string]$TailnetSuffix,
    [switch]$Check, [switch]$Repair, [switch]$InstallRepairTask, [switch]$TakeOverIcs, [switch]$NoNames, [switch]$Auto
)
. (Join-Path $PSScriptRoot 'DongleCommon.ps1')
$setupArgs = @{} + $PSBoundParameters
foreach ($k in 'Verbose', 'Debug', 'ErrorAction') { $setupArgs.Remove($k) }
exit (Invoke-Main { Invoke-DongleSetup @setupArgs -ScriptDir $PSScriptRoot })
