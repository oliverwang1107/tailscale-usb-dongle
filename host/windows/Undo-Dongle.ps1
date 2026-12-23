#Requires -Version 5.1
<#
.SYNOPSIS
還原 Setup-Dongle.ps1 做過的事：路由、網路共用、隨身棒的 IP 設定、主機名稱（NRPT 規則和 DNS 尾碼）、登錄檔、服務啟動類型、排程工作。
.DESCRIPTION
需要系統管理員權限，而且隨身棒要插著（沒插的話，網路共用和固定 IP 沒辦法還原）。
.PARAMETER Check
只列出會做的事，不改任何東西。
#>
[CmdletBinding()]
param([switch]$Check)
. (Join-Path $PSScriptRoot 'DongleCommon.ps1')
exit (Invoke-Main { Invoke-DongleUndo -Check:$Check })
