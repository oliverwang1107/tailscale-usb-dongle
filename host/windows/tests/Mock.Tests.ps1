#Requires -Version 5.1
# 用假的系統函式跑完整的設定與還原流程。不需要管理員權限，也不會碰到真正的系統：
# DongleCommon.ps1 裡每一個會讀寫系統的小函式都在這裡換掉，改成操作記憶體中的 $script:M。
# 這只驗證腳本的邏輯，不代表真正的 Windows 網路共用會照做。
# 用法：powershell -NoProfile -ExecutionPolicy Bypass -File tests\Mock.Tests.ps1
$ErrorActionPreference = 'Stop'
if (([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(544)) { throw '請不要用管理員權限執行這個測試（多一層保險）' }
. (Join-Path $PSScriptRoot '..\DongleCommon.ps1')

$E = '{AAAAAAAA-0000-0000-0000-000000000001}'; $W = '{AAAAAAAA-0000-0000-0000-000000000002}'
$S = '{AAAAAAAA-0000-0000-0000-000000000003}'; $V = '{AAAAAAAA-0000-0000-0000-000000000004}'
function New-Machine {
    $script:M = @{
        Admin = $true
        Adapters = @(
            [pscustomobject]@{ Name = 'Wi-Fi'; Description = 'Wi-Fi'; Guid = $W; Index = 22; Mac = 'AA-AA-AA-00-00-02'; Status = 'Up'; PnpId = 'PCI\X'; Virtual = $false }
            [pscustomobject]@{ Name = 'Ethernet'; Description = 'GbE'; Guid = $E; Index = 11; Mac = 'AA-AA-AA-00-00-01'; Status = 'Up'; PnpId = 'PCI\Y'; Virtual = $false }
            [pscustomobject]@{ Name = 'VMnet8'; Description = 'VMware'; Guid = $V; Index = 13; Mac = '00-50-56-C0-00-08'; Status = 'Up'; PnpId = 'ROOT\VMWARE'; Virtual = $true }
            [pscustomobject]@{ Name = 'Ethernet 5'; Description = 'UsbNcm Host Device'; Guid = $S; Index = 40; Mac = '02-E5-32-00-00-01'; Status = 'Up'; PnpId = 'USB\VID_303A&PID_4001&MI_00\7&1'; Virtual = $false })
        Dhcp = @{ $S = $true }; Static = @{ $S = @() }
        Addr = @{ 22 = '192.168.0.237'; 11 = '10.0.0.5'; 13 = '192.168.74.1'; 40 = '169.254.3.4' }
        Defaults = @(@{ I = 22; M = 45; G = '192.168.0.1' }, @{ I = 11; M = 25; G = '10.0.0.1' })
        Reg = @{ $E = @{ IP = $null; Mask = $null }; $W = @{ IP = $null; Mask = $null } }
        Persist = @(); Extra = @(); Role = @{ $E = 'None'; $W = 'None'; $S = 'None'; $V = 'None' }
        Reboot = $null; SvcStart = 'Manual'; SvcStatus = 'Running'; State = $null; Task = $false
        Arrival = (Get-Date).AddMinutes(-5); Writes = New-Object System.Collections.ArrayList; FailRoute = $false
        # Settle：共用打開後，位址還要被讀幾次才會變成可用；RouteIf：太早加的路由被放到哪張網卡；NeedIf：要指定網卡才加得對
        Settle = 0; Tentative = 0; RouteIf = $null; NeedIf = $false; Blocked = $false; IcsFail = 0; IcsIdx = @(); Leased = $false   # Leased：隨身棒自己發位址（測試版韌體）
        # 主機名稱。Info：隨身棒的回答；InfoAfter：前幾次先回答「還沒登入」；NrptBreak：Add、Remove 會出錯，Silent 是刪除沒有作用
        Nrpt = @(); NrptSeq = 0; NrptPolicy = $false; NrptBreak = ''; Suffix = @{ $E = ''; $W = ''; $S = ''; $V = '' }; SuffixList = @()
        Info = @{ Status = 'Ok'; Suffix = 'tail0a1b2c.ts.net'; Self = 'stick' }; InfoAfter = 0; Asked = 0; Lookup = $null
    }
}
# 整台假電腦的狀態攤成排序過的文字，用來比對還原前後
function Show-Machine {
    $m = $script:M
    @(
        $m.Adapters | ForEach-Object { "adapter $($_.Guid) $($_.Index) $($_.Status)" }
        foreach ($k in ($m.Reg.Keys | Sort-Object)) { "reg $k [$($m.Reg[$k].IP -join ',')] [$($m.Reg[$k].Mask -join ',')] $($null -eq $m.Reg[$k].IP)" }
        foreach ($t in 'Dhcp', 'Static', 'Addr', 'Role') { foreach ($k in ($m[$t].Keys | Sort-Object)) { "$t $k $($m[$t][$k] -join ',')" } }
        foreach ($r in ($m.Nrpt | Sort-Object Name)) { "nrpt $($r.Name) $($r.Namespace -join ',') $($r.Servers) $($r.Comment)" }
        foreach ($k in ($m.Suffix.Keys | Sort-Object)) { "suffix $k [$($m.Suffix[$k])]" }; "suffixlist $($m.SuffixList -join ',')"
        "persist $($m.Persist -join ',')"; "reboot [$($m.Reboot)] $($null -eq $m.Reboot)"
        "svc $($m.SvcStart) $($m.SvcStatus)"; "idx $($m.IcsIdx -join ',')"; "state $([bool]$m.State)"; "task $($m.Task)"
    ) -join "`n"
}
function Log([string]$w) { [void]$script:M.Writes.Add($w) }
function Idx([string]$guid) { ($script:M.Adapters | Where-Object { $_.Guid -eq $guid }).Index }

# --- 讀取 ---
function Test-Admin { $script:M.Admin }
function Get-Adapters { $script:M.Adapters }
function Get-V4Addresses {
    $busy = $script:M.Tentative -gt 0
    if ($busy) { $script:M.Tentative-- }
    foreach ($k in @($script:M.Addr.Keys)) {
        [pscustomobject]@{ Index = $k; Alias = "if$k"; IP = $script:M.Addr[$k]; Length = 24; Origin = $(if ($script:M.Leased -and $k -eq (Idx $S)) { 'Dhcp' } else { 'x' }); State = $(if ($busy -and $k -eq (Idx $S)) { 'Tentative' } else { 'Preferred' }) }
    }
}
function Get-V4Routes {
    foreach ($d in $script:M.Defaults) { [pscustomobject]@{ Prefix = '0.0.0.0/0'; NextHop = $d.G; Index = $d.I; Metric = $d.M } }
    if ($script:M.RouteIf) { foreach ($g in $script:M.Persist) { [pscustomobject]@{ Prefix = '100.64.0.0/10'; NextHop = $g; Index = $script:M.RouteIf; Metric = 26 } } }
    else { foreach ($g in $script:M.Persist) {   # 永久路由：閘道在哪張網卡的網段裡，就在哪張生效
        foreach ($k in @($script:M.Addr.Keys)) {
            if (($script:M.Addr[$k] -replace '\.\d+$') -eq ($g -replace '\.\d+$')) { [pscustomobject]@{ Prefix = '100.64.0.0/10'; NextHop = $g; Index = $k; Metric = 26 } }
        }
    } }
    $script:M.Extra
}
function Get-PersistentTailnetRoute { $script:M.Persist }
function Get-RouteFor([string]$Ip) {
    $r = @()
    if (Test-InTailnet $Ip) { $r = @(Get-V4Routes | Where-Object { $_.Prefix -eq '100.64.0.0/10' }) }
    if (-not $r.Count) { $r = @(Get-V4Routes | Where-Object { $_.Prefix -eq '0.0.0.0/0' } | Sort-Object Metric) }
    $r | Select-Object -First 1
}
function Get-DnsSummary([int]$Index) { 'dns' }
function Get-IcsConnections {
    if (-not $script:M.Admin) { return $null }
    , @($script:M.Adapters | ForEach-Object { [pscustomobject]@{ Name = $_.Name; Guid = $_.Guid; Role = $script:M.Role[$_.Guid]; Config = $null } })
}
function Get-IcsHint { 'Off' }
function Get-IcsHostAddress { '192.168.137.1' }
function Test-IcsForbiddenByPolicy { $false }
function Get-IcsServiceState { [pscustomobject]@{ StartType = $script:M.SvcStart; Status = $script:M.SvcStatus } }
function Get-RebootPersist { $script:M.Reboot }
function Get-AdapterIpConfig($Adapter) { [pscustomobject]@{ Dhcp = $script:M.Dhcp[$Adapter.Guid]; Static = @($script:M.Static[$Adapter.Guid]); NameServer = '' } }
function Get-ArrivalTime($Adapter) { $script:M.Arrival }
function Get-InterfaceRegIp([string]$Guid) { $r = $script:M.Reg[$Guid]; [pscustomobject]@{ IPAddress = $(if ($r) { $r.IP }); SubnetMask = $(if ($r) { $r.Mask }) } }
function Test-Ping([string]$Ip) { $false }
function Test-LocalBlock([string]$Ip) { $script:M.Blocked }
function Read-State { if ($script:M.State) { $script:M.State | ConvertFrom-Json } }
function Test-RepairTask { $script:M.Task }
function Get-Service { param($Name) }
function Get-NrptRules { $script:M.Nrpt }
function Test-NrptPolicy { $script:M.NrptPolicy }
function Get-AdapterSuffix([int]$Index) { $a = $script:M.Adapters | Where-Object { $_.Index -eq $Index }; if ($a) { $script:M.Suffix[$a.Guid] } else { '' } }
function Get-SuffixSearchList { $script:M.SuffixList }
function Get-DongleInfo([string]$Ip) {
    $script:M.Asked++
    if ($script:M.InfoAfter -gt 0) { $script:M.InfoAfter--; return [pscustomobject]@{ Status = 'NotReady'; Suffix = ''; Self = '' } }
    [pscustomobject]$script:M.Info
}
# 真實 Windows：符合規則字尾的名稱問規則的伺服器；短名稱先接上網卡的尾碼
function Resolve-HostName([string]$Name) {
    $ips = @()
    if ($script:M.Lookup) { $ips = @($script:M.Lookup) }
    else {
        if ($Name -notmatch '\.' -and $script:M.Suffix[$S] -and -not $script:M.SuffixList.Count) { $Name = "$Name.$($script:M.Suffix[$S])" }
        $hit = @($script:M.Nrpt | Where-Object { $r = $_; @($r.Namespace | Where-Object { $Name -like "*$_" }).Count })
        if ($hit.Count -eq 1 -and $hit[0].Servers -eq '192.168.137.2' -and -not $script:M.NrptPolicy) { $ips = @('100.70.1.2') }
    }
    [pscustomobject]@{ IPs = $ips; Ms = 3 }
}
# --- 寫入 ---
function Get-AllAdapterGuids { $script:M.Adapters | ForEach-Object { $_.Guid } }
function Get-IcsRecords {
    foreach ($k in @($script:M.Role.Keys)) { if ($script:M.Role[$k] -ne 'None') { [pscustomobject]@{ Name = "rec$k"; Guid = $k; Role = $script:M.Role[$k] } } }
}
function Clear-IcsRecord([string]$Guid) { Log "record del $Guid"; $script:M.Role[$Guid] = 'None' }
function Restart-IcsService { Log 'svc restart' }
function Get-IcsIndexes { $script:M.IcsIdx }
function Reset-IcsService { Log 'svc reset'; $script:M.IcsIdx = @() }
# 真實 Windows：兩邊都在才記下編號；全部關掉才清掉，但對外網卡已經不在時不會清
function Update-IcsIdx {
    $on = @(foreach ($a in $script:M.Adapters) { if ($script:M.Role[$a.Guid] -ne 'None') { $a.Index } })
    if ($on.Count -eq 2) { $script:M.IcsIdx = $on }
    elseif (-not $on.Count -and -not @($script:M.IcsIdx | Where-Object { $i = $_; -not @($script:M.Adapters | Where-Object { $_.Index -eq $i }).Count }).Count) { $script:M.IcsIdx = @() }
}
function Set-IcsRole($Connection, [string]$Role) {
    Log "ics $($Connection.Name) $Role"; $g = $Connection.Guid
    # 真實 Windows：有不存在的網卡佔著同一個角色時，開共用會失敗
    if ($Role -ne 'None' -and ($script:M.IcsFail -gt 0 -or @($script:M.IcsIdx | Where-Object { $i = $_; -not @($script:M.Adapters | Where-Object { $_.Index -eq $i }).Count }).Count -or @(Get-GhostIcsRecords (Get-IcsConnections) | Where-Object { $_.Role -eq $Role }).Count)) {
        $script:M.IcsFail--; throw 'An event was unable to invoke any of the subscribers (Exception from HRESULT: 0x80040201)'
    }
    $script:M.Role[$g] = $Role; Update-IcsIdx
    if ($g -eq $S) {
        if ($Role -eq 'Private') { $script:M.Dhcp[$g] = $false; $script:M.Static[$g] = @('192.168.137.1/24'); $script:M.Addr[(Idx $g)] = '192.168.137.1'; $script:M.Tentative = $script:M.Settle }
    }
}
function Set-RebootPersist($Value) { Log "reboot $Value"; $script:M.Reboot = $Value }
function Set-IcsServiceStart([string]$StartType) { Log "svc $StartType"; $script:M.SvcStart = $StartType }
function Stop-IcsService { Log 'svc stop'; $script:M.SvcStatus = 'Stopped' }
function Add-TailnetRoute([string]$Gateway, [int]$IfIndex = 0) {
    Log "route add $Gateway$(if ($IfIndex) { " if $IfIndex" })"
    if ($script:M.FailRoute) { return 'The route addition failed' }
    $script:M.Persist = @($Gateway)
    # 真實 Windows：位址還不能用時，閘道看起來在 Wi-Fi 那邊，路由就放到 Wi-Fi 上
    $script:M.RouteIf = $(if (($script:M.Tentative -gt 0 -or $script:M.NeedIf) -and -not $IfIndex) { 22 })
    'OK!'
}
function Remove-TailnetRoute([string]$Gateway) { Log "route del $Gateway"; $script:M.Persist = @(); $script:M.RouteIf = $null }
function Restore-AdapterIpConfig($Adapter, $Saved, [string]$IcsAddress) {
    Log 'ip restore'; $script:M.Dhcp[$Adapter.Guid] = $Saved.Dhcp; $script:M.Static[$Adapter.Guid] = @($Saved.Static)
    if ($Saved.Dhcp) { $script:M.Addr[$Adapter.Index] = '169.254.3.4' }
}
function Set-InterfaceRegIp([string]$Guid, $Reg) { Log "reg $Guid"; $script:M.Reg[$Guid] = @{ IP = $(if ($null -ne $Reg.IPAddress) { [string[]]$Reg.IPAddress }); Mask = $(if ($null -ne $Reg.SubnetMask) { [string[]]$Reg.SubnetMask }) } }
function Clear-StaleIcsAddress($Stale) { Log "clear $($Stale.Name)"; $script:M.Addr.Remove((Idx $Stale.Guid)); $script:M.Reg[$Stale.Guid] = @{ IP = $null; Mask = $null } }
function Write-State($State) { Log 'state'; $script:M.State = $State | ConvertTo-Json -Depth 5 }
function Remove-State { Log 'state del'; $script:M.State = $null }
function Register-RepairTask([string]$SourceDir) { Log 'task'; $script:M.Task = $true }
function Unregister-RepairTask { Log 'task del'; $script:M.Task = $false }
function Start-Sleep { }
function Add-NrptRule([string]$Suffix, [string]$Server) {
    Log "nrpt add $Suffix $Server"
    if ($script:M.NrptBreak -eq 'Add') { throw '加規則失敗' }
    $script:M.NrptSeq++; $n = "{BBBBBBBB-0000-0000-0000-$('{0:d12}' -f $script:M.NrptSeq)}"
    $script:M.Nrpt += [pscustomobject]@{ Name = $n; Namespace = @(".$Suffix"); Servers = $Server; Comment = $script:NrptComment }
    if ($script:M.NrptBreak -eq 'AddLate') { throw '加完才斷掉，沒有拿到 GUID' }
    $n
}
function Remove-NrptRule([string]$Name) {
    Log "nrpt del $Name"
    if ($script:M.NrptBreak -eq 'Remove') { throw '刪規則失敗' }
    if ($script:M.NrptBreak -ne 'Silent') { $script:M.Nrpt = @($script:M.Nrpt | Where-Object { $_.Name -ne $Name }) }
}
function Set-AdapterSuffix([int]$Index, [string]$Suffix) { Log "suffix $Index $Suffix"; $script:M.Suffix[($script:M.Adapters | Where-Object { $_.Index -eq $Index }).Guid] = $Suffix }

$script:Pass = 0; $script:Fail = 0
function Check([string]$Name, [bool]$Ok) {
    if ($Ok) { $script:Pass++; Write-Output "ok   $Name" } else { $script:Fail++; Write-Output "FAIL $Name" }
}
function Run([scriptblock]$b) { $script:Code = Invoke-Main $b 6> $script:LogFile; $script:Text = Get-Content $script:LogFile -Raw -Encoding Unicode }
$script:LogFile = [IO.Path]::GetTempFileName()

New-Machine; $before = Show-Machine
Run { Invoke-DongleSetup -Check }
Check '-Check 結束碼 0，沒有任何寫入' ($Code -eq 0 -and $M.Writes.Count -eq 0)
Check '自動找到 VID_303A 的網卡' ($Text -match 'Ethernet 5')
Check '選總 metric 最小的預設路由（Ethernet，不是 Wi-Fi）' ($Text -match '要分享的網路是「Ethernet」')
Run { Invoke-DongleSetup }
Check '設定成功' ($Code -eq 0)
Check '共用角色、路由、登錄檔、服務都對' ($M.Role[$E] -eq 'Public' -and $M.Role[$S] -eq 'Private' -and $M.Persist -eq '192.168.137.2' -and $M.Reboot -eq 1 -and $M.SvcStart -eq 'Automatic')
Check '預設不建立排程工作' (-not $M.Task)
$M.Writes.Clear(); $mid = $M.State; Run { Invoke-DongleSetup }
Check '重複執行只更新狀態檔' ($Code -eq 0 -and @($M.Writes | Where-Object { $_ -ne 'state' }).Count -eq 0)
Check '重複執行不會蓋掉原始狀態' (($M.State | ConvertFrom-Json).BeforeServiceStart -eq 'Manual' -and ($M.State | ConvertFrom-Json).BeforeDongleIp.Dhcp)
Run { Invoke-DongleSetup -DongleIP 192.168.137.9 }
Check '位址和之前不同時拒絕（4）' ($Code -eq 4)
Run { Invoke-DongleUndo }
Check '還原後和設定前完全相同' ($Code -eq 0 -and (Show-Machine) -eq $before)
Run { Invoke-DongleUndo }
Check '再還原一次也沒事' ($Code -eq 0)

Run { Invoke-DongleSetup -SourceAdapter 'Wi-Fi' -InstallRepairTask }
Check '-SourceAdapter 指定 Wi-Fi，並建立排程工作' ($Code -eq 0 -and $M.Role[$W] -eq 'Public' -and $M.Role[$E] -eq 'None' -and $M.Task)
Run { Invoke-DongleSetup }
Check '換成有線網路後重跑：共用來源跟著換' ($Code -eq 0 -and $M.Role[$W] -eq 'None' -and $M.Role[$E] -eq 'Public')

# 重新插拔：編號改變、共用名存實亡
($M.Adapters | Where-Object { $_.Guid -eq $S }).Index = 77; $M.Addr.Remove(40); $M.Addr[77] = '192.168.137.1'
$M.Writes.Clear(); Run { Invoke-DongleSetup -Repair -Auto }
Check '排程觸發但不是剛插上：什麼都不做（不會無窮迴圈）' ($Code -eq 0 -and $M.Writes.Count -eq 0)
$M.Arrival = (Get-Date).AddSeconds(1); Run { Invoke-DongleSetup -Repair -Auto }
Check '剛插上：共用關掉再打開' ($Code -eq 0 -and ($M.Writes -join ';') -match 'ics Ethernet 5 None.*ics Ethernet 5 Private')
$M.Arrival = (Get-Date).AddMinutes(-5); $M.Writes.Clear(); Run { Invoke-DongleSetup -Repair -Auto }
Check '修復後再觸發：什麼都不做' ($M.Writes.Count -eq 0)
$keep = $M.Adapters; $M.Adapters = @($keep | Where-Object { $_.Guid -ne $S }); Run { Invoke-DongleUndo }
Check '沒插著就還原：結束碼 5，保留狀態檔' ($Code -eq 5 -and $M.State)
$M.Adapters = $keep; Run { Invoke-DongleUndo }
$undoCode = $Code
($M.Adapters | Where-Object { $_.Guid -eq $S }).Index = 40; $M.Addr.Remove(77); $M.Addr[40] = '169.254.3.4'   # 編號換回來才好比對
Check '插回去再還原：和設定前完全相同' ($undoCode -eq 0 -and (Show-Machine) -eq $before)

New-Machine; $M.Role[$V] = 'Private'; $M.Role[$E] = 'Public'; Update-IcsIdx; $before = Show-Machine; Run { Invoke-DongleSetup }
Check '別人已經在用網路共用：停止（4），沒有任何寫入' ($Code -eq 4 -and $M.Writes.Count -eq 0 -and $Text -match 'VMnet8')
New-Machine; $M.Addr[12] = '100.80.1.2'; Run { Invoke-DongleSetup }
Check '官方 Tailscale 連線中：停止（3），沒有任何寫入' ($Code -eq 3 -and $M.Writes.Count -eq 0)
New-Machine; $M.Addr[6] = '192.168.137.1'; Run { Invoke-DongleSetup }
Check '行動熱點占用 192.168.137.1：停止（4）' ($Code -eq 4 -and $M.Writes.Count -eq 0)
New-Machine; $M.Adapters[1].Status = 'Disconnected'; $M.Defaults = @($M.Defaults[0]); $M.Addr[11] = '192.168.137.1'; Run { Invoke-DongleSetup }
Check '沒連線的網卡留著 192.168.137.1：停止（4），說明並提示 -TakeOverIcs' ($Code -eq 4 -and $M.Writes.Count -eq 0 -and $Text -match '-TakeOverIcs')
$M.Role[$V] = 'Private'; Run { Invoke-DongleSetup -Check }
Check '-Check 一次列出所有衝突，結束碼是第一個衝突的（4），沒有寫入' ($Code -eq 4 -and $M.Writes.Count -eq 0 -and $Text -match 'VMnet8' -and $Text -match 'route -p add')
New-Machine; $M.Defaults += @{ I = 40; M = 5; G = '192.168.137.9' }; Run { Invoke-DongleSetup }
Check '隨身棒給了預設閘道：停止（4）' ($Code -eq 4 -and $M.Writes.Count -eq 0)
New-Machine; $M.Leased = $true; $M.Addr[40] = '192.168.78.2'; Run { Invoke-DongleSetup }
Check '隨身棒裡是測試版韌體（自己發位址）：停止（4），沒有寫入' ($Code -eq 4 -and $M.Writes.Count -eq 0 -and $Text -match '測試版韌體')
Run { Invoke-DongleSetup -Check }
Check '-Check 也看得出測試版韌體' ($Code -eq 4 -and $M.Writes.Count -eq 0 -and $Text -match '192\.168\.78\.2')
New-Machine; $M.Persist = @('10.9.9.9'); Run { Invoke-DongleSetup }
Check '已有別人的永久路由：停止（4）' ($Code -eq 4 -and $M.Writes.Count -eq 0)
New-Machine; $M.Adapters = $M.Adapters[0..2]; Run { Invoke-DongleSetup }
Check '沒插隨身棒：結束碼 5' ($Code -eq 5 -and $M.Writes.Count -eq 0)
New-Machine; $M.Admin = $false; Run { Invoke-DongleSetup }
Check '沒有管理員權限：拒絕' ($Code -eq 1 -and $M.Writes.Count -eq 0)
New-Machine; $M.FailRoute = $true; $before = Show-Machine; Run { Invoke-DongleSetup }
Check '中途失敗：結束碼 1，自動還原到原狀' ($Code -eq 1 -and (Show-Machine) -eq $before)

Check '失敗時印出原因、當時的狀態和 route.exe 的訊息' ($Text -match '沒有走隨身棒' -and $Text -match '失敗當時的狀態' -and $Text -match 'The route addition failed')

# 2026-12-22 真實執行時失敗的情況：共用剛打開，位址還沒準備好
New-Machine; $M.Settle = 8; $before = Show-Machine; Run { Invoke-DongleSetup }
Check '位址要等一下才可用：先等，再加路由，一次就成功' ($Code -eq 0 -and @($M.Writes | Where-Object { $_ -like 'route add*' }).Count -eq 1 -and $null -eq $M.RouteIf)
Run { Invoke-DongleUndo }
Check '等待後成功的設定也能完全還原' ($Code -eq 0 -and (Show-Machine) -eq $before)
New-Machine; $M.Settle = 100000; $before = Show-Machine; Run { Invoke-DongleSetup }
Check '位址一直不能用：結束碼 1，說明原因，沒有加路由，自動還原' ($Code -eq 1 -and $Text -match '30 秒還不能用' -and -not @($M.Writes | Where-Object { $_ -like 'route add*' }).Count -and (Show-Machine) -eq $before)
New-Machine; $M.NeedIf = $true; $before = Show-Machine; Run { Invoke-DongleSetup }
Check '路由跑到 Wi-Fi 上：刪掉重試，最後一次指定網卡' ($Code -eq 0 -and $M.Writes -contains 'route add 192.168.137.2 if 40' -and (Get-RouteFor '100.64.0.1').Index -eq 40)
Run { Invoke-DongleUndo }
Check '重試後成功的設定也能完全還原' ($Code -eq 0 -and (Show-Machine) -eq $before)

# 2026-12-23 真實執行時遇到的情況：開著 VPN，共用來源變成 VPN，封包又被 VPN 擋在本機
New-Machine; $M.Blocked = $true; Run { Invoke-DongleSetup }
Check '封包被本機擋下：說是 VPN 或防火牆，不叫人去查韌體' ($Code -eq 0 -and $Text -match 'kill switch' -and $Text -notmatch '請確認韌體')
New-Machine; $M.Adapters[0].Virtual = $true; $M.Defaults[0].M = 1; Run { Invoke-DongleSetup }
Check 'VPN 開著（metric 最小）：選實體網卡當共用來源，並提醒' ($Code -eq 0 -and $M.Role[$E] -eq 'Public' -and $M.Role[$W] -eq 'None' -and $Text -match '可能是 VPN')
New-Machine; $M.Adapters[0].Virtual = $true; $M.Defaults = @($M.Defaults[0]); Run { Invoke-DongleSetup }
Check '只有虛擬網卡能上網（例如 Hyper-V 外部交換器）：還是可以用，並提醒' ($Code -eq 0 -and $M.Role[$W] -eq 'Public' -and $Text -match '這張是虛擬網卡')
New-Machine; $M.Adapters[0].Virtual = $true; $M.Defaults[0].M = 1; Run { Invoke-DongleSetup -SourceAdapter 'Wi-Fi' }
Check '用 -SourceAdapter 指定虛擬網卡：照使用者的選擇' ($Code -eq 0 -and $M.Role[$W] -eq 'Public')
# 共用來源（這裡用 $W 代表 VPN）的網卡消失
function Remove-Vpn { $M.Adapters = $M.Adapters[1..3]; $M.Defaults = @($M.Defaults[1]); $M.Addr.Remove(22) }
New-Machine; Remove-Vpn; $before = Show-Machine
New-Machine; Run { Invoke-DongleSetup -SourceAdapter 'Wi-Fi' }; Remove-Vpn; Run { Invoke-DongleUndo }
Check 'VPN 斷線後才還原：連看不到的共用紀錄也清掉，和設定前完全相同' ($Code -eq 0 -and (Show-Machine) -eq $before)
New-Machine; Remove-Vpn; $M.Role[$W] = 'Public'; $M.IcsIdx = @(40, 22); Run { Invoke-DongleSetup }
Check '有不存在的網卡留下的共用紀錄：沒有 -TakeOverIcs 就停止（4），沒有寫入' ($Code -eq 4 -and $M.Writes.Count -eq 0 -and $Text -match '已經不存在')
Run { Invoke-DongleSetup -TakeOverIcs }
Check '加 -TakeOverIcs：清掉那筆紀錄並設定成功' ($Code -eq 0 -and $M.Role[$W] -eq 'None' -and $M.Role[$E] -eq 'Public' -and $M.Role[$S] -eq 'Private')
New-Machine; Remove-Vpn; $M.IcsIdx = @(40, 22); Run { Invoke-DongleSetup -Check }
Check '只剩服務記著的舊編號（2026-12-23 第三次失敗）：-Check 看得出來，沒有寫入' ($Code -eq 0 -and $M.Writes.Count -eq 0 -and $Text -match '舊網卡編號')
Run { Invoke-DongleSetup }
Check '只剩舊編號：清掉後一次就開成功' ($Code -eq 0 -and $M.Writes -contains 'svc reset' -and $Text -notmatch '再試一次' -and $M.Role[$E] -eq 'Public')
New-Machine; $M.IcsFail = 2; Run { Invoke-DongleSetup }
Check '開共用暫時失敗兩次：重試後成功' ($Code -eq 0 -and @($M.Writes | Where-Object { $_ -like 'svc re*' }).Count -eq 1 -and $M.Role[$E] -eq 'Public')
New-Machine; $before = Show-Machine; $M.IcsFail = 9; Run { Invoke-DongleSetup }
Check '開共用一直失敗：結束碼 1，自動還原' ($Code -eq 1 -and (Show-Machine) -eq $before -and $Text -match '0x80040201')
New-Machine; Run { Invoke-DongleSetup -SourceAdapter 'Wi-Fi' }; Remove-Vpn
Run { Invoke-DongleSetup }
Check '原本的共用來源消失（VPN 斷線）後重跑：換成新的來源，不用加 -TakeOverIcs' ($Code -eq 0 -and $M.Role[$W] -eq 'None' -and $M.Role[$E] -eq 'Public' -and $M.Role[$S] -eq 'Private')

# 這台電腦的實際情況：Ethernet 沒接線，留著 192.168.137.1，登錄檔裡有 17 筆
New-Machine; $M.Adapters[1].Status = 'Disconnected'; $M.Defaults = @($M.Defaults[0]); $M.Addr[11] = '192.168.137.1'
$M.Reg[$E] = @{ IP = [string[]](@('192.168.137.1') * 17); Mask = [string[]](@('255.255.255.0') * 17) }
$before = Show-Machine; Run { Invoke-DongleSetup }
Check '以前的共用殘留（17 筆）：沒有 -TakeOverIcs 就停止（4），沒有寫入' ($Code -eq 4 -and $M.Writes.Count -eq 0 -and $Text -match '17 筆')
Run { Invoke-DongleSetup -TakeOverIcs }
Check '加 -TakeOverIcs：清掉殘留並設定成功' ($Code -eq 0 -and -not $M.Addr.ContainsKey(11) -and $null -eq $M.Reg[$E].IP -and $M.Role[$S] -eq 'Private' -and $M.Role[$W] -eq 'Public')
Check '狀態檔存了原本的 17 筆' (@(($M.State | ConvertFrom-Json).StaleIps[0].Reg.IPAddress).Count -eq 17)
$M.Writes.Clear(); Run { Invoke-DongleSetup }
Check '之後重跑不用再加 -TakeOverIcs' ($Code -eq 0)
Run { Invoke-DongleUndo }
$M.Addr[11] = '192.168.137.1'   # 作用中的位址要等網卡下次啟用才回來（真實 Windows 也是）
Check 'Undo：登錄檔原樣寫回，其他也和設定前相同' ($Code -eq 0 -and (Show-Machine) -eq $before)

New-Machine; $M.Role[$V] = 'Private'; $M.Role[$E] = 'Public'; Update-IcsIdx; $before = Show-Machine
Run { Invoke-DongleSetup -TakeOverIcs }
Check '目前的共用是 Ethernet → VMnet8，加 -TakeOverIcs 接手' ($Code -eq 0 -and $M.Role[$V] -eq 'None' -and $M.Role[$S] -eq 'Private' -and $M.Role[$E] -eq 'Public')
Run { Invoke-DongleUndo }
Check 'Undo：VMnet8 的共用開回來，和設定前完全相同' ($Code -eq 0 -and (Show-Machine) -eq $before)
New-Machine; $M.Role[$V] = 'Private'; $M.Role[$W] = 'Public'; Update-IcsIdx; $before = Show-Machine
Run { Invoke-DongleSetup -TakeOverIcs }
Check '目前的共用是 Wi-Fi → VMnet8（對外也不同），加 -TakeOverIcs 接手' ($Code -eq 0 -and $M.Role[$V] -eq 'None' -and $M.Role[$W] -eq 'None' -and $M.Role[$E] -eq 'Public')
Run { Invoke-DongleUndo }
Check 'Undo：兩邊都恢復，和設定前完全相同' ($Code -eq 0 -and (Show-Machine) -eq $before)

# ---------- tailnet 的主機名稱（NRPT 規則與網卡的 DNS 尾碼）----------
function NameWrites { @($M.Writes | Where-Object { $_ -match '^(nrpt|suffix)' }).Count }
function Rule([string]$Namespace, [string]$Server) { [pscustomobject]@{ Name = '{CCCCCCCC-0000-0000-0000-000000000001}'; Namespace = @($Namespace); Servers = $Server; Comment = '別人的' } }
$tn = 'tail0a1b2c.ts.net'
New-Machine; $M.Nrpt = @(Rule '.corp.example' '10.0.0.53'); $before = Show-Machine; Run { Invoke-DongleSetup }
Check '主機名稱：只加一條規則，只管 tailnet 的字尾，只問隨身棒' ($Code -eq 0 -and $M.Nrpt.Count -eq 2 -and "$($M.Nrpt[1].Namespace)" -eq ".$tn" -and $M.Nrpt[1].Servers -eq '192.168.137.2')
Check '主機名稱：尾碼只設在隨身棒的網卡，全域清單不動' ($M.Suffix[$S] -eq $tn -and -not $M.Suffix[$E] -and -not $M.Suffix[$W] -and -not $M.SuffixList.Count)
Check '主機名稱：狀態檔記下規則的 GUID，最後有實際查一次' (($M.State | ConvertFrom-Json).Names.RuleName -eq $M.Nrpt[1].Name -and $Text -match "查得到名稱，例如 stick\.$tn")
$M.Writes.Clear(); Run { Invoke-DongleSetup }
Check '主機名稱：重複執行不會加第二條' ($Code -eq 0 -and (NameWrites) -eq 0 -and $M.Nrpt.Count -eq 2)
$r = @(Test-DongleNames (Read-State) $M.Adapters[3] $true '')
Check 'Test：規則、完整名稱、短名稱都正常' ($r.Count -eq 3 -and -not @($r | Where-Object { $_.Level -ne 'Ok' }).Count)
$r = @(Test-DongleNames (Read-State) $M.Adapters[3] $true "nas.$tn")
Check 'Test：-Name 給完整名稱也可以' ("$($r.Text)" -match "nas\.$tn " -and "$($r.Text)" -notmatch "$tn\.$tn")
$M.Asked = 0; $r = @(Test-DongleNames (Read-State) $M.Adapters[3] $false '')
Check 'Test：隨身棒網卡沒有位址時不送查詢' ($M.Asked -eq 0 -and $r.Count -eq 1)
$M.Info.Suffix = 'new-name.ts.net'; $r = @(Test-DongleNames (Read-State) $M.Adapters[3] $true '')
Check 'Test：tailnet 改名看得出來' (@($r | Where-Object { $_.Level -eq 'Bad' -and $_.Text -match '字尾變了' }).Count -eq 1)
Run { Invoke-DongleSetup }
Check 'tailnet 改名後重跑：換掉自己的規則和尾碼，不留舊的' ($Code -eq 0 -and $M.Nrpt.Count -eq 2 -and "$($M.Nrpt[1].Namespace)" -eq '.new-name.ts.net' -and $M.Suffix[$S] -eq 'new-name.ts.net')
$M.Lookup = '203.0.113.9'; $r = @(Test-DongleNames (Read-State) $M.Adapters[3] $true '')
Check 'Test：查到的不是 tailnet 位址算異常' (@($r | Where-Object { $_.Level -eq 'Bad' }).Count -eq 2)
$M.Lookup = $null; $M.Nrpt += Rule '.new-name.ts.net' '100.100.100.100'; $r = @(Test-DongleNames (Read-State) $M.Adapters[3] $true '')
Check 'Test：有第二條相同字尾的規則算異常' (@($r | Where-Object { $_.Level -eq 'Bad' -and $_.Text -match '100\.100\.100\.100' }).Count -eq 1)
$M.Nrpt = @($M.Nrpt | Where-Object { $_.Servers -ne '100.100.100.100' }); Run { Invoke-DongleUndo }
Check '主機名稱：還原只刪自己的規則，和設定前完全相同' ($Code -eq 0 -and (Show-Machine) -eq $before)

New-Machine; $M.Nrpt = @(Rule ".$tn" '100.100.100.100'); $before = Show-Machine; Run { Invoke-DongleSetup }
Check '別人已有相同字尾的規則：說明、不改它、也不加；連線照樣設定好' ($Code -eq 0 -and (NameWrites) -eq 0 -and $Text -match '官方 Tailscale 的' -and $M.Role[$S] -eq 'Private')
Run { Invoke-DongleUndo }
Check '還原時也不碰別人的規則' ($Code -eq 0 -and (Show-Machine) -eq $before)
New-Machine; $M.NrptPolicy = $true; Run { Invoke-DongleSetup }
Check '群組原則有 NRPT 規則：說明，不加沒有用的規則' ($Code -eq 0 -and (NameWrites) -eq 0 -and $Text -match '群組原則')
New-Machine; $M.SuffixList = @('corp.example'); $before = Show-Machine; Run { Invoke-DongleSetup }
Check '有全域尾碼清單：不改它，只能用完整名稱' ($Code -eq 0 -and $M.Nrpt.Count -eq 1 -and -not $M.Suffix[$S] -and "$($M.SuffixList)" -eq 'corp.example' -and $Text -match '只能用完整名稱')
Run { Invoke-DongleUndo }; Check '…還原後和設定前相同' ($Code -eq 0 -and (Show-Machine) -eq $before)
New-Machine; $M.Suffix[$S] = 'lab.example'; $before = Show-Machine; Run { Invoke-DongleSetup }
Check '網卡已有別的尾碼：不改它' ($Code -eq 0 -and $M.Suffix[$S] -eq 'lab.example' -and $Text -match 'lab\.example')
Run { Invoke-DongleUndo }; Check '…還原後和設定前相同' ($Code -eq 0 -and (Show-Machine) -eq $before)

New-Machine; $M.Info.Status = 'NoAnswer'; $before = Show-Machine; Run { Invoke-DongleSetup }
Check '韌體不回答名稱（舊版）：連線照樣設定好，名稱沒有動' ($Code -eq 0 -and (NameWrites) -eq 0 -and $M.Asked -eq 3 -and $Text -match '沒有回答名稱查詢')
$M.Info.Status = 'Ok'; $M.InfoAfter = 5; Run { Invoke-DongleSetup }
Check '換新韌體後重跑：等它登入，再補上名稱' ($Code -eq 0 -and $M.Nrpt.Count -eq 1 -and $M.Suffix[$S] -eq $tn)
$M.Info.Status = 'NoAnswer'; Run { Invoke-DongleSetup }
Check '之後有一次問不到：已經設好的不會被拿掉' ($Code -eq 0 -and $M.Nrpt.Count -eq 1 -and $M.Suffix[$S] -eq $tn)
$M.Suffix[$S] = ''; $M.Asked = 0; Run { Invoke-DongleSetup -Repair }
Check '-Repair：補回不見的尾碼，不用再問隨身棒' ($Code -eq 0 -and $M.Suffix[$S] -eq $tn -and $M.Asked -eq 0)
Run { Invoke-DongleUndo }; Check '…還原後和設定前相同' ($Code -eq 0 -and (Show-Machine) -eq $before)
New-Machine; $M.InfoAfter = 999; Run { Invoke-DongleSetup }
Check '一直沒登入 tailnet：等到上限就放棄名稱，不算失敗' ($Code -eq 0 -and $M.Asked -eq 30 -and (NameWrites) -eq 0 -and $Text -match '還沒登入 tailnet')

foreach ($bad in 'com', 'example.com', 'ts.net', 'a.b.ts.net', '.ts.net', "x.ts.net`n", 'x y.ts.net', 'x.ts.net.', ('a' * 64 + '.ts.net'), '*.ts.net') {
    New-Machine; $M.Info.Suffix = $bad; Run { Invoke-DongleSetup }
    Check "隨身棒說的字尾不可信（$($bad.Substring(0, [Math]::Min(12, $bad.Length)).Trim())）：不加規則" ($Code -eq 0 -and (NameWrites) -eq 0 -and $Text -match '-TailnetSuffix')
}
New-Machine; $M.Info.Suffix = 'vpn.home.example'; $before = Show-Machine; Run { Invoke-DongleSetup -TailnetSuffix 'vpn.home.example' }
Check '-TailnetSuffix 指定自架的字尾：可以' ($Code -eq 0 -and "$($M.Nrpt.Namespace)" -eq '.vpn.home.example')
Run { Invoke-DongleUndo }; Check '…還原後和設定前相同' ($Code -eq 0 -and (Show-Machine) -eq $before)
New-Machine; Run { Invoke-DongleSetup -TailnetSuffix 'other.ts.net' }
Check '-TailnetSuffix 和隨身棒說的不同：不加規則' ($Code -eq 0 -and (NameWrites) -eq 0)

New-Machine; Run { Invoke-DongleSetup -NoNames }
Check '-NoNames：連線設定好，沒有規則' ($Code -eq 0 -and $M.Role[$S] -eq 'Private' -and (NameWrites) -eq 0 -and $M.Asked -eq 0)
$M.Arrival = (Get-Date).AddSeconds(5); Run { Invoke-DongleSetup -Repair -Auto }
Check '-NoNames 之後的自動修復：不會自己加上名稱' ($Code -eq 0 -and (NameWrites) -eq 0)
New-Machine; Run { Invoke-DongleSetup }; Run { Invoke-DongleSetup -NoNames }
Check '設定過再用 -NoNames：移除規則和尾碼，連線留著' ($Code -eq 0 -and -not $M.Nrpt.Count -and -not $M.Suffix[$S] -and $M.Role[$S] -eq 'Private')
$M.Writes.Clear(); Run { Invoke-DongleSetup -Check }
Check '-Check：說會加規則，但沒有寫入' ($Code -eq 0 -and $M.Writes.Count -eq 0 -and $Text -match "會執行\] 加一條 NRPT 規則：只有 \*\.$tn")

New-Machine; $before = Show-Machine; $M.NrptBreak = 'Add'; Run { Invoke-DongleSetup }
Check '加規則失敗：只提醒，連線不受影響' ($Code -eq 0 -and $Text -match '主機名稱沒有設定完成' -and $M.Role[$S] -eq 'Private')
$M.NrptBreak = ''; Run { Invoke-DongleUndo }; Check '…還原後和設定前相同' ($Code -eq 0 -and (Show-Machine) -eq $before)
New-Machine; $before = Show-Machine; $M.NrptBreak = 'AddLate'; Run { Invoke-DongleSetup }; $M.NrptBreak = ''
Check '規則加了但沒記到 GUID 就中斷' ($M.Nrpt.Count -eq 1 -and -not ($M.State | ConvertFrom-Json).Names.RuleName)
$keepState = $M.State; $keepNrpt = $M.Nrpt; Run { Invoke-DongleSetup }
Check '…重跑：認得是自己的，不會加第二條' ($Code -eq 0 -and $M.Nrpt.Count -eq 1 -and ($M.State | ConvertFrom-Json).Names.RuleName -eq $M.Nrpt[0].Name)
$M.State = $keepState; $M.Nrpt = $keepNrpt; $M.Suffix[$S] = ''; Run { Invoke-DongleUndo }
Check '…直接還原：也刪得掉，和設定前相同' ($Code -eq 0 -and (Show-Machine) -eq $before)

New-Machine; Run { Invoke-DongleSetup }; $M.Suffix[$S] = 'mine.example'; Run { Invoke-DongleUndo }
Check '使用者後來自己改了尾碼：還原不動它' ($Code -eq 0 -and $M.Suffix[$S] -eq 'mine.example' -and -not $M.Nrpt.Count)
foreach ($how in 'Remove', 'Silent') {
    New-Machine; Run { Invoke-DongleSetup }; $M.NrptBreak = $how; Run { Invoke-DongleUndo }
    Check "刪規則$(if ($how -eq 'Remove') { '失敗' } else { '其實沒作用' })：其他項目照樣還原，回報失敗（1），保留狀態檔" ($Code -eq 1 -and $M.State -and $Text -match '沒有還原成功：NRPT 規則' -and $M.Role[$S] -eq 'None' -and -not $M.Persist.Count)
}
New-Machine; $before = Show-Machine; Run { Invoke-DongleSetup }
$keep = $M.Adapters; $M.Adapters = $keep[0..2]; Run { Invoke-DongleUndo }
Check '沒插著就還原：規則先刪掉（名稱不會卡住），結束碼 5' ($Code -eq 5 -and -not $M.Nrpt.Count -and $M.State)
$M.Adapters = $keep; Run { Invoke-DongleUndo }; Check '…插回去再還原：和設定前相同' ($Code -eq 0 -and (Show-Machine) -eq $before)
New-Machine; $before = Show-Machine; Run { Invoke-DongleSetup -NoNames }
$old = $M.State | ConvertFrom-Json; $old.PSObject.Properties.Remove('Names'); $M.State = $old | ConvertTo-Json -Depth 5
$M.Suffix[$S] = $tn; Run { Invoke-DongleSetup }
Check '舊版的狀態檔（沒有 Names）：補上名稱；使用者自己設好的尾碼不算我們的' ($Code -eq 0 -and $M.Nrpt.Count -eq 1 -and -not ($M.State | ConvertFrom-Json).Names.SuffixSet)
Run { Invoke-DongleUndo }; Check '…還原後尾碼留著' ($Code -eq 0 -and $M.Suffix[$S] -eq $tn -and -not $M.Nrpt.Count)

# 放在最後：把寫入函式換成「沒有報錯但也沒作用」，還原必須看得出來
New-Machine; Run { Invoke-DongleSetup }
function Set-IcsRole($Connection, [string]$Role) { Log 'ics 假裝成功' }
Run { Invoke-DongleUndo }
Check '關閉共用其實沒生效時：還原回報失敗（1），保留狀態檔' ($Code -eq 1 -and $M.State -and $Text -match '沒有還原成功')

Remove-Item $script:LogFile
Write-Output "`n結果：$script:Pass 通過，$script:Fail 失敗"
exit [int]($script:Fail -gt 0)
