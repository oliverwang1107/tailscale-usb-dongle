#Requires -Version 5.1
<#
.SYNOPSIS
只讀不改：檢查隨身棒的電腦端設定。全部正常時結束碼是 0，有問題是 1。
.DESCRIPTION
不需要管理員權限；有的話可以多檢查網路共用的狀態。
.PARAMETER Target
選用：一個 tailnet 節點的 100.x 位址，會 ping 它。
.PARAMETER Name
選用：一台 tailnet 機器的名稱，會查它的位址。省略時查隨身棒自己的名稱。
#>
[CmdletBinding()]
param([string]$MacAddress, [string]$UsbId, [string]$Target, [string]$Name)
. (Join-Path $PSScriptRoot 'DongleCommon.ps1')

$script:BadCount = 0
function Add-Bad([string]$m) { Write-Bad $m; $script:BadCount++ }

$code = Invoke-Main {
    $state = Read-State
    if (-not $state) { Add-Bad '還沒有設定過（找不到狀態檔），請先執行 Setup-Dongle.ps1' }
    if ($state -and -not $MacAddress -and -not $UsbId) { $MacAddress = $state.Mac }
    $icsIp = Get-IcsHostAddress
    $dongleIp = $(if ($state) { $state.DongleIP } else { $icsIp -replace '\.\d+$', '.2' })

    $f = Find-Dongle $MacAddress $UsbId
    $d = $f.Adapter
    $index = -1
    $hasIp = $false
    if (-not $d) { Add-Bad "用「$($f.How)」找到 $($f.Count) 張網卡，無法確定隨身棒。有插上嗎？" }
    else {
        $index = $d.Index
        if ($d.Status -eq 'Up') { Write-Ok "隨身棒「$($d.Name)」（$($d.Mac)）已連線" } else { Add-Bad "隨身棒「$($d.Name)」的狀態是 $($d.Status)" }
        if ($state -and $d.Guid -ne $state.DongleGuid) { Add-Bad 'Windows 把隨身棒當成新的網卡（GUID 變了），請重新執行 Setup-Dongle.ps1' }
        $hasIp = @(Get-V4Addresses | Where-Object { $_.Index -eq $index -and $_.IP -eq $icsIp }).Count -gt 0
        if ($hasIp) { Write-Ok "電腦端位址 $icsIp" }
        elseif ($state) { Add-Bad "隨身棒網卡上沒有 $icsIp，網路共用沒有生效。請執行 Setup-Dongle.ps1 -Repair" }
    }

    foreach ($ip in '100.64.0.1', '100.127.255.254') {
        $r = Get-RouteFor $ip
        if ($r -and $r.Index -eq $index) { Write-Ok "$ip 走隨身棒" } else { Add-Bad "$ip 沒有走隨身棒" }
    }
    $source = Find-Source '' $index
    $r = Get-RouteFor '1.1.1.1'
    if (-not $source -or -not $r) { Add-Bad '這台電腦沒有對外網路' }
    elseif ($r.Index -eq $index) { Add-Bad '一般上網的流量走到隨身棒了' }
    else { Write-Ok "一般上網走「$($source.Name)」，不經過隨身棒" }
    if ($state -and $source -and $source.Guid -ne $state.SourceGuid) {
        Add-Bad "目前上網用「$($source.Name)」，但分享的是「$($state.SourceName)」。請重新執行 Setup-Dongle.ps1"
    }

    if (@(Get-PersistentTailnetRoute) -contains $dongleIp) { Write-Ok '永久路由已保存' } else { Add-Bad '沒有永久路由，重開機後會失效' }
    if ((Get-RebootPersist) -eq 1 -and (Get-IcsServiceState).StartType -eq 'Automatic') { Write-Ok '重開機保留網路共用的設定都在' }
    else { Add-Bad '重開機後網路共用可能會失效（KB4055559 的設定不完整）' }

    $ics = Get-IcsConnections
    if ($null -eq $ics) { Write-Note '沒有管理員權限，略過網路共用的細部檢查' }
    else {
        $on = @($ics | Where-Object { $_.Role -ne 'None' })
        if (-not $on.Count) { Add-Bad '網路共用沒有開' }
        foreach ($x in $on) { Write-Note "網路共用：$(@{ Public = '對外'; Private = '對內' }[$x.Role]) =「$($x.Name)」" }
    }
    Write-Note "自動修復的排程工作：$(if (Test-RepairTask) { '有' } else { '沒有（預設）' })"

    $c = Get-TailnetConflict $index
    if ($c.Addresses.Count -or $c.Routes.Count) { Add-Bad '有別的網卡在用 100.64.0.0/10，最可能是官方 Tailscale 正在連線' }

    $blocked = $false
    if ($hasIp) {   # 沒有位址時不 ping，免得封包從一般網路送出去
        if (Test-Ping $dongleIp) { Write-Ok "ping 得到隨身棒 $dongleIp" } elseif ($blocked = Test-LocalBlock $dongleIp) { Add-Bad "ping 不到隨身棒 $dongleIp。$script:BlockedText" } else { Add-Bad "ping 不到隨身棒 $dongleIp（韌體還沒好，或固定 IP 不符）" }
    }
    foreach ($r in @(Test-DongleNames $state $d $hasIp $Name)) {
        switch ($r.Level) { 'Ok' { Write-Ok $r.Text } 'Note' { Write-Note $r.Text } 'Bad' { Add-Bad $r.Text } }
    }
    if ($Target) {
        if (-not (Test-InTailnet $Target)) { Stop-Dongle 2 "$Target 不是 tailnet 位址（100.64.0.0/10）" }
        if (Test-Ping $Target) { Write-Ok "ping 得到 tailnet 節點 $Target" } elseif ($blocked) { Add-Bad "ping 不到 $Target（原因同上）" } else { Add-Bad "ping 不到 $Target（先看隨身棒的日誌：是否已登入、ACL 是否允許）" }
    }
}
if ($code -ne 0) { exit $code }
if ($script:BadCount) { Write-Host "`n有 $script:BadCount 項異常。"; exit 1 }
Write-Host "`n全部正常。"
exit 0
