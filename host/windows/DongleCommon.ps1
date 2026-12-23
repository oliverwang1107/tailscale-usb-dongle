# 隨身棒 Windows 腳本的共用函式，由 Setup / Undo / Test-Dongle.ps1 載入，不要直接執行。
# 只用 Windows PowerShell 5.1 內建功能。
#
# 結構：「讀取系統」和「改變系統」各自包成小函式，主流程只呼叫它們。
# tests\Mock.Tests.ps1 會換掉這些小函式，不需要管理員權限就能跑完整流程。

$script:TailnetPrefix = '100.64.0.0/10'
$script:TailnetNet = '100.64.0.0'
$script:TailnetMask = '255.192.0.0'
$script:EspressifVid = '303A'
$script:TaskName = 'TsDongle Repair'
$script:IcsKey = 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\SharedAccess'
$script:IcsParamKey = 'HKLM:\SYSTEM\CurrentControlSet\Services\SharedAccess\Parameters'
$script:TcpipKey = 'HKLM:\SYSTEM\CurrentControlSet\Services\Tcpip\Parameters'
$script:NrptPolicyKey = 'HKLM:\SOFTWARE\Policies\Microsoft\Windows NT\DNSClient\DnsPolicyConfig'
$script:NrptComment = 'TsDongle：只有這個 tailnet 的名稱問隨身棒。由 Setup-Dongle.ps1 建立，Undo-Dongle.ps1 會移除'
$script:InfoName = 'info.ts-dongle.internal'   # 隨身棒的韌體固定會回答這個名稱（components/dongle_dns）
# 狀態檔和給排程用的腳本放在 Program Files：一般使用者改不到，SYSTEM 執行才安全
$script:InstallDir = Join-Path $env:ProgramFiles 'TsDongle'
$script:StateFile = Join-Path $script:InstallDir 'state.json'
$script:CheckOnly = $false
$script:FirstConflict = 0

# ---------- 訊息與結束碼 ----------
# 0 成功、1 失敗、2 參數錯誤、3 官方 Tailscale 衝突、4 其他衝突、5 找不到隨身棒
function Write-Ok([string]$m) { Write-Host "  [好] $m" -ForegroundColor Green }
function Write-Note([string]$m) { Write-Host "  [說明] $m" }
function Write-Caution([string]$m) { Write-Host "  [注意] $m" -ForegroundColor Yellow }
function Write-Bad([string]$m) { Write-Host "  [異常] $m" -ForegroundColor Red }

function Stop-Dongle([int]$Code, [string]$Message) {
    $e = New-Object System.InvalidOperationException $Message
    $e.Data['DongleExit'] = $Code
    throw $e
}

# 衝突：實際執行時停止；-Check 時記下來、繼續檢查其他項目，最後用第一個衝突的結束碼結束
function Stop-OnConflict([int]$Code, [string]$Message) {
    if (-not $script:CheckOnly) { Stop-Dongle $Code $Message }
    Write-Caution "$Message`n         （實際執行時會在這裡停止，結束碼 $Code）"
    if (-not $script:FirstConflict) { $script:FirstConflict = $Code }
}

# 包住主流程：把錯誤變成看得懂的訊息和結束碼
function Invoke-Main([scriptblock]$Body) {
    try {
        & $Body | Out-Null   # 避免多餘的輸出混進結束碼
        return 0
    } catch {
        $code = $_.Exception.Data['DongleExit']
        if ($null -eq $code) {
            $code = 1
            Write-Host "`n[停止] 未預期的錯誤：$($_.Exception.Message)" -ForegroundColor Red
            Write-Host "  位置：$($_.InvocationInfo.PositionMessage)"
        } else {
            Write-Host "`n[停止] $($_.Exception.Message)" -ForegroundColor Red
        }
        return $code
    }
}

# 會改變系統的動作一律經過這裡；-Check 時只印出來
function Invoke-Change([string]$What, [scriptblock]$Do) {
    if ($script:CheckOnly) {
        Write-Host "  [會執行] $What" -ForegroundColor Cyan
    } else {
        Write-Host "  [執行] $What"
        & $Do
    }
}

function ConvertTo-NormalMac([string]$Mac) { ($Mac -replace '[:\-\.]', '').ToUpperInvariant() }

function ConvertTo-IpNumber([string]$Ip) {
    $b = [System.Net.IPAddress]::Parse($Ip).GetAddressBytes()
    [array]::Reverse($b)
    [BitConverter]::ToUInt32($b, 0)
}

function Test-InTailnet([string]$Ip) {
    $n = ConvertTo-IpNumber $Ip
    ($n -ge (ConvertTo-IpNumber '100.64.0.0')) -and ($n -le (ConvertTo-IpNumber '100.127.255.255'))
}

# ---------- 讀取系統 ----------
function Test-Admin {
    $p = New-Object Security.Principal.WindowsPrincipal ([Security.Principal.WindowsIdentity]::GetCurrent())
    $p.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Get-Adapters {
    Get-NetAdapter -ErrorAction SilentlyContinue | ForEach-Object {
        [pscustomobject]@{
            Name = $_.Name; Description = $_.InterfaceDescription; Guid = ([string]$_.InterfaceGuid).ToUpperInvariant()
            Index = [int]$_.ifIndex; Mac = [string]$_.MacAddress; Status = [string]$_.Status
            PnpId = [string]$_.PnPDeviceID; Virtual = [bool]$_.Virtual
        }
    }
}

function Get-V4Addresses {
    Get-NetIPAddress -AddressFamily IPv4 -PolicyStore ActiveStore -ErrorAction SilentlyContinue | ForEach-Object {
        [pscustomobject]@{ Index = [int]$_.InterfaceIndex; Alias = $_.InterfaceAlias; IP = $_.IPAddress; Length = [int]$_.PrefixLength; Origin = [string]$_.PrefixOrigin; State = [string]$_.AddressState }
    }
}

function Get-V4Routes {
    Get-NetRoute -AddressFamily IPv4 -PolicyStore ActiveStore -ErrorAction SilentlyContinue | ForEach-Object {
        [pscustomobject]@{ Prefix = $_.DestinationPrefix; NextHop = $_.NextHop; Index = [int]$_.ifIndex; Metric = [int]$_.RouteMetric + [int]$_.InterfaceMetric }
    }
}

# 永久路由：route -p 寫在登錄檔，值的名稱是「目的,遮罩,閘道,metric」
function Get-PersistentTailnetRoute {
    $names = @()
    $k = Get-Item "$script:TcpipKey\PersistentRoutes" -ErrorAction SilentlyContinue
    if ($k) { $names = @($k.GetValueNames()) }
    foreach ($n in $names) {
        $f = $n -split ','
        if ($f[0] -eq $script:TailnetNet -and $f[1] -eq $script:TailnetMask) { $f[2] }
    }
}

# 系統實際會把某個目的位址送去哪張網卡
function Get-RouteFor([string]$Ip) {
    $r = Find-NetRoute -RemoteIPAddress $Ip -ErrorAction SilentlyContinue | Where-Object { $_.PSObject.Properties['NextHop'] } | Select-Object -First 1
    if ($r) { [pscustomobject]@{ Index = [int]$r.InterfaceIndex; NextHop = [string]$r.NextHop } }
}

function Get-DnsSummary([int]$Index) {
    (Get-DnsClientServerAddress -InterfaceIndex $Index -AddressFamily IPv4 -ErrorAction SilentlyContinue).ServerAddresses -join ','
}

# 網際網路連線共用（ICS）的狀態。沒有管理員權限時列舉會是空的，回傳 $null 表示「不知道」。
function Get-IcsConnections {
    if (-not (Test-Admin)) { return $null }
    $share = New-Object -ComObject HNetCfg.HNetShare
    $list = foreach ($c in $share.EnumEveryConnection) {
        $p = $share.NetConnectionProps.Invoke($c)
        $cfg = $share.INetSharingConfigurationForINetConnection.Invoke($c)
        $role = 'None'
        if ($cfg.SharingEnabled) { if ([int]$cfg.SharingConnectionType -eq 0) { $role = 'Public' } else { $role = 'Private' } }
        [pscustomobject]@{ Name = $p.Name; Guid = ([string]$p.Guid).ToUpperInvariant(); Role = $role; Config = $cfg }
    }
    , @($list)
}

# Windows 自己存的網路共用紀錄。網卡消失後（例如 VPN 斷線）上面的介面就看不到它，紀錄卻還在，
# 之後替別張網卡開共用會失敗（0x80040201）。2026-12-23 實際遇到，微軟文件沒有寫
function Get-IcsRecords {
    Get-WmiObject -Namespace root\Microsoft\HomeNet -Class HNet_ConnectionProperties -ErrorAction SilentlyContinue |
        Where-Object { $_.IsIcsPublic -or $_.IsIcsPrivate } | ForEach-Object {
            if ([string]$_.Connection -match '(\{[0-9A-Fa-f\-]{36}\})') {
                $g = $Matches[1]
                $n = try { ([wmi]"\\.\root\Microsoft\HomeNet:HNet_Connection.Guid=`"$g`"").Name } catch { $g }
                [pscustomobject]@{ Name = $n; Guid = $g.ToUpperInvariant(); Role = $(if ($_.IsIcsPublic) { 'Public' } else { 'Private' }) }
            }
        }
}
# 其中網卡已經不存在的那些。要包含隱藏的網卡：「行動熱點」的網卡是隱藏的，不能當成不存在
function Get-AllAdapterGuids { Get-NetAdapter -IncludeHidden -ErrorAction SilentlyContinue | ForEach-Object { ([string]$_.InterfaceGuid).ToUpperInvariant() } }
function Get-GhostIcsRecords($Ics) {
    $present = @(Get-AllAdapterGuids) + @($Ics | Where-Object { $_ } | ForEach-Object { $_.Guid })
    Get-IcsRecords | Where-Object { $present -notcontains $_.Guid }
}

# 共用服務在登錄檔另外記著兩張網卡的編號，沒在共用時兩個都是 0xFFFFFFFF。
# 對外的網卡先消失、共用才關掉的話，編號會留著：服務會照舊編號恢復，新的共用也開不起來（2026-12-23 實際遇到）
function Get-IcsIndexes {
    $v = Get-ItemProperty $script:IcsKey -ErrorAction SilentlyContinue
    foreach ($n in 'PrivateIndex', 'PublicIndex') { if ($null -ne $v -and $null -ne $v.$n -and [uint32]$v.$n -ne [uint32]::MaxValue) { [uint32]$v.$n } }
}
# 紀錄裡沒有人在共用（不算 $Ghosts），服務卻還記著網卡編號
function Test-IcsIndexStale($Ghosts) {
    $g = @($Ghosts | Where-Object { $_ } | ForEach-Object { $_.Guid })
    @(Get-IcsIndexes).Count -gt 0 -and @(Get-IcsRecords | Where-Object { $g -notcontains $_.Guid }).Count -eq 0
}

# 沒有管理員權限時的替代線索：ICS 沒開的時候兩個值都是 0xFFFFFFFF（從這台電腦觀察到的，文件沒寫）
function Get-IcsHint {
    $v = Get-ItemProperty $script:IcsKey -ErrorAction SilentlyContinue
    if ($null -eq $v -or $null -eq $v.PrivateIndex) { return 'Unknown' }
    if ([uint32]$v.PrivateIndex -eq [uint32]::MaxValue) { return 'Off' }
    return 'On'
}

function Get-IcsHostAddress {
    $v = (Get-ItemProperty $script:IcsParamKey -ErrorAction SilentlyContinue).ScopeAddress
    if ($v) { $v } else { '192.168.137.1' }
}

function Test-IcsForbiddenByPolicy {
    $v = Get-ItemProperty 'HKLM:\SOFTWARE\Policies\Microsoft\Windows\Network Connections' -ErrorAction SilentlyContinue
    $null -ne $v -and $null -ne $v.NC_ShowSharedAccessUI -and $v.NC_ShowSharedAccessUI -eq 0
}

function Get-IcsServiceState {
    $s = Get-Service SharedAccess
    [pscustomobject]@{ StartType = [string]$s.StartType; Status = [string]$s.Status }
}

function Get-RebootPersist {
    (Get-ItemProperty $script:IcsKey -ErrorAction SilentlyContinue).EnableRebootPersistConnection
}

function Get-AdapterIpConfig($Adapter) {
    $if = Get-NetIPInterface -InterfaceIndex $Adapter.Index -AddressFamily IPv4 -ErrorAction SilentlyContinue
    $reg = Get-ItemProperty "$script:TcpipKey\Interfaces\$($Adapter.Guid)" -ErrorAction SilentlyContinue
    $static = @(Get-V4Addresses | Where-Object { $_.Index -eq $Adapter.Index -and $_.Origin -eq 'Manual' } | ForEach-Object { "$($_.IP)/$($_.Length)" })
    [pscustomobject]@{ Dhcp = ([string]$if.Dhcp -eq 'Enabled'); Static = $static; NameServer = [string]$reg.NameServer }
}

# 網卡在登錄檔裡的固定位址（原始值，包括重複的項目）。一般 DHCP 網卡沒有這兩個值。
function Get-InterfaceRegIp([string]$Guid) {
    $k = Get-Item "$script:TcpipKey\Interfaces\$Guid" -ErrorAction SilentlyContinue
    $r = [pscustomobject]@{ IPAddress = $null; SubnetMask = $null }
    if ($k) {
        if ($k.GetValueNames() -contains 'IPAddress') { $r.IPAddress = [string[]]$k.GetValue('IPAddress') }
        if ($k.GetValueNames() -contains 'SubnetMask') { $r.SubnetMask = [string[]]$k.GetValue('SubnetMask') }
    }
    $r
}

# 這次插上（或開機偵測到）的時間
function Get-ArrivalTime($Adapter) {
    (Get-PnpDeviceProperty -InstanceId $Adapter.PnpId -KeyName 'DEVPKEY_Device_LastArrivalDate' -ErrorAction SilentlyContinue).Data
}

# 名稱解析原則（NRPT）：哪些字尾要問哪一台 DNS 伺服器。這裡只列本機的規則
function Get-NrptRules {
    Get-DnsClientNrptRule -ErrorAction Stop | ForEach-Object {
        [pscustomobject]@{ Name = [string]$_.Name; Namespace = @($_.Namespace | ForEach-Object { "$_" }); Servers = (@($_.NameServers | Where-Object { $_ }) -join ','); Comment = [string]$_.Comment }
    }
}
# 群組原則只要有任何一條規則，Windows 就會忽略所有本機的規則
function Test-NrptPolicy { @(Get-ChildItem $script:NrptPolicyKey -ErrorAction SilentlyContinue).Count -gt 0 }
# 網卡自己的 DNS 尾碼：只打短名稱時，Windows 會把它接在後面再查一次。網卡拔掉就跟著失效
function Get-AdapterSuffix([int]$Index) { [string](Get-DnsClient -InterfaceIndex $Index -ErrorAction SilentlyContinue).ConnectionSpecificSuffix }
# 全域的尾碼清單。有設的話，Windows 只用它，不看各網卡的尾碼
function Get-SuffixSearchList { @((Get-DnsClientGlobalSetting -ErrorAction SilentlyContinue).SuffixSearchList | Where-Object { $_ }) }

# 直接問隨身棒：tailnet 的字尾和它自己的名稱。Status：Ok；NotReady = 還沒登入 tailnet；NoAnswer = 沒有回答
function Get-DongleInfo([string]$Ip) {
    $r = [pscustomobject]@{ Status = 'NoAnswer'; Suffix = ''; Self = '' }
    try {
        $t = @(Resolve-DnsName -Name $script:InfoName -Type TXT -Server $Ip -DnsOnly -NoHostsFile -QuickTimeout -ErrorAction Stop | ForEach-Object { $_.Strings })
        foreach ($s in $t) {
            if ($s -like 'suffix=*') { $r.Suffix = $s.Substring(7) }
            if ($s -like 'self=*') { $r.Self = $s.Substring(5) }
        }
        if ($r.Suffix) { $r.Status = 'Ok' }
    } catch {
        if ($_.Exception.NativeErrorCode -eq 9002) { $r.Status = 'NotReady' }   # DNS_ERROR_RCODE_SERVER_FAILURE
    }
    $r
}

# 和 ssh、瀏覽器用同一個系統函式（getaddrinfo）查名稱，並量時間
function Resolve-HostName([string]$Name) {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $ips = @(try { [Net.Dns]::GetHostAddresses($Name) | Where-Object { $_.AddressFamily -eq 'InterNetwork' } | ForEach-Object { [string]$_ } } catch { })
    [pscustomobject]@{ IPs = $ips; Ms = [int]$sw.ElapsedMilliseconds }
}

function Test-Ping([string]$Ip) { Test-Connection -ComputerName $Ip -Count 2 -Quiet -ErrorAction SilentlyContinue }
# 封包是不是在本機就被擋下（VPN 的 kill switch 或防火牆）。被擋時 connect 會立刻回報 10013（AccessDenied）。
# 只對隨身棒自己的位址用，不會連到別的機器
$script:BlockedText = '這台電腦的 VPN 或防火牆擋下了封包，根本沒送到隨身棒。最常見的是 VPN 的 kill switch（例如 ProtonVPN）。請先斷開 VPN；斷開後還是不通，再重跑設定'
function Test-LocalBlock([string]$Ip) {
    $s = New-Object Net.Sockets.TcpClient
    try { $null = $s.ConnectAsync($Ip, 9).Wait(1000); $false }
    catch {
        $e = $_.Exception; while ($e.InnerException) { $e = $e.InnerException }
        ($e -is [Net.Sockets.SocketException]) -and $e.SocketErrorCode -eq 'AccessDenied'
    } finally { $s.Close() }
}

# ---------- 改變系統 ----------
function Set-IcsRole($Connection, [string]$Role) {
    switch ($Role) {
        'Public' { $Connection.Config.EnableSharing(0) }
        'Private' { $Connection.Config.EnableSharing(1) }
        'None' { $Connection.Config.DisableSharing() }
    }
}

# 開共用偶爾會回報 0x80040201：重試，第二次失敗後重新啟動共用服務再試一次
function Enable-IcsRole($Connection, [string]$Role) {
    for ($try = 1; ; $try++) {
        try { Set-IcsRole $Connection $Role; return }
        catch {
            if ($try -ge 3 -or "$($_.Exception)" -notmatch '0x80040201') { throw }
            Write-Caution "第 $try 次開啟共用失敗（0x80040201），再試一次"
        }
        if ($try -eq 2) { if (@(Get-IcsRecords).Count) { Restart-IcsService } else { Reset-IcsService } }
        Start-Sleep -Seconds 3
        $now = Get-IcsConnections
        $again = $now | Where-Object { $_.Guid -eq $Connection.Guid } | Select-Object -First 1
        if ($again) { $Connection = $again }
    }
}
function Restart-IcsService { Restart-Service SharedAccess -Force }
# 服務停止後才改，否則它會把舊的寫回去
function Reset-IcsService {
    Stop-Service SharedAccess -Force
    foreach ($n in 'PrivateIndex', 'PublicIndex') { New-ItemProperty $script:IcsKey -Name $n -PropertyType DWord -Value ([uint32]::MaxValue) -Force | Out-Null }
    Start-Service SharedAccess
}

function Clear-IcsRecord([string]$Guid) {
    Get-WmiObject -Namespace root\Microsoft\HomeNet -Class HNet_ConnectionProperties |
        Where-Object { [string]$_.Connection -like "*$Guid*" } | ForEach-Object {
            $_.IsIcsPublic = $false; $_.IsIcsPrivate = $false; [void]$_.Put()
        }
}

# 把登錄檔的固定位址原樣寫回（Undo 用）
function Set-InterfaceRegIp([string]$Guid, $Reg) {
    $key = "$script:TcpipKey\Interfaces\$Guid"
    foreach ($n in 'IPAddress', 'SubnetMask') {
        if ($null -eq $Reg.$n) { Remove-ItemProperty $key -Name $n -ErrorAction SilentlyContinue }
        else { New-ItemProperty $key -Name $n -PropertyType MultiString -Value ([string[]]$Reg.$n) -Force | Out-Null }
    }
}

# 清掉以前網路共用留下的位址：作用中的設定和登錄檔裡的每一筆都要清，否則網卡下次啟用又會出現
function Clear-StaleIcsAddress($Stale) {
    $ad = Get-Adapters | Where-Object { $_.Guid -eq $Stale.Guid } | Select-Object -First 1
    if ($ad) { Remove-NetIPAddress -InterfaceIndex $ad.Index -IPAddress $Stale.IP -Confirm:$false -ErrorAction SilentlyContinue }
    $now = Get-InterfaceRegIp $Stale.Guid
    $ips = @(); $masks = @()
    for ($i = 0; $i -lt @($now.IPAddress).Count; $i++) {
        if (@($now.IPAddress)[$i] -ne $Stale.IP) { $ips += @($now.IPAddress)[$i]; $masks += @($now.SubnetMask)[$i] }
    }
    if ($ips.Count) { Set-InterfaceRegIp $Stale.Guid ([pscustomobject]@{ IPAddress = $ips; SubnetMask = $masks }) }
    else { Set-InterfaceRegIp $Stale.Guid ([pscustomobject]@{ IPAddress = $null; SubnetMask = $null }) }
}

function Set-RebootPersist($Value) {
    if ($null -eq $Value) {
        Remove-ItemProperty $script:IcsKey -Name EnableRebootPersistConnection -ErrorAction SilentlyContinue
    } else {
        New-ItemProperty $script:IcsKey -Name EnableRebootPersistConnection -PropertyType DWord -Value ([int]$Value) -Force | Out-Null
    }
}

function Set-IcsServiceStart([string]$StartType) { Set-Service SharedAccess -StartupType $StartType }
function Stop-IcsService { Stop-Service SharedAccess -Force -ErrorAction SilentlyContinue }

# 不指定 IF：網卡編號在重新插拔後可能改變，讓 Windows 依閘道自己找網卡
# 例外：重試到最後一次時才用 $IfIndex 指定網卡。登錄檔裡的永久路由本來就不含網卡編號。
# 傳回 route.exe 說的話，失敗時要印出來。
function Add-TailnetRoute([string]$Gateway, [int]$IfIndex = 0) {
    $a = @('-p', 'ADD', $script:TailnetNet, 'MASK', $script:TailnetMask, $Gateway, 'METRIC', '1')
    if ($IfIndex) { $a += @('IF', "$IfIndex") }
    (@(& route.exe @a) -join ' ').Trim()
}
function Remove-TailnetRoute([string]$Gateway) {
    $out = & route.exe DELETE $script:TailnetNet MASK $script:TailnetMask $Gateway
    Write-Verbose ($out -join ' ')
}

# 加一條只管這個字尾的規則，傳回它的名稱（GUID）。清快取：避免之前查不到的結果還留著
function Add-NrptRule([string]$Suffix, [string]$Server) {
    $r = Add-DnsClientNrptRule -Namespace ".$Suffix" -NameServers $Server -DisplayName 'TsDongle' -Comment $script:NrptComment -PassThru -ErrorAction Stop
    Clear-DnsClientCache -ErrorAction SilentlyContinue
    [string]$r.Name
}
function Remove-NrptRule([string]$Name) {
    Remove-DnsClientNrptRule -Name $Name -Force -ErrorAction Stop
    Clear-DnsClientCache -ErrorAction SilentlyContinue
}
function Set-AdapterSuffix([int]$Index, [string]$Suffix) {
    if ($Suffix) { Set-DnsClient -InterfaceIndex $Index -ConnectionSpecificSuffix $Suffix -ErrorAction Stop }
    else { Set-DnsClient -InterfaceIndex $Index -ResetConnectionSpecificSuffix -ErrorAction Stop }
}

function Restore-AdapterIpConfig($Adapter, $Saved, [string]$IcsAddress) {
    $now = Get-AdapterIpConfig $Adapter
    foreach ($a in $now.Static) {
        if ($Saved.Static -notcontains $a -and $a -like "$IcsAddress/*") {
            Remove-NetIPAddress -InterfaceIndex $Adapter.Index -IPAddress ($a -split '/')[0] -Confirm:$false
        }
    }
    if ($Saved.Dhcp) {
        if (-not $now.Dhcp) { Set-NetIPInterface -InterfaceIndex $Adapter.Index -AddressFamily IPv4 -Dhcp Enabled }
    } else {
        foreach ($a in $Saved.Static) {
            if ($now.Static -notcontains $a) {
                $p = $a -split '/'
                New-NetIPAddress -InterfaceIndex $Adapter.Index -IPAddress $p[0] -PrefixLength ([int]$p[1]) | Out-Null
            }
        }
    }
    if ($now.NameServer -ne $Saved.NameServer) {
        if ($Saved.NameServer) {
            Set-DnsClientServerAddress -InterfaceIndex $Adapter.Index -ServerAddresses ($Saved.NameServer -split '[, ]+')
        } else {
            Set-DnsClientServerAddress -InterfaceIndex $Adapter.Index -ResetServerAddresses
        }
    }
}

function Read-State {
    if (Test-Path $script:StateFile) { Get-Content $script:StateFile -Raw -Encoding UTF8 | ConvertFrom-Json }
}
function Write-State($State) {
    New-Item -ItemType Directory -Force $script:InstallDir | Out-Null
    $State | ConvertTo-Json -Depth 5 | Set-Content $script:StateFile -Encoding UTF8
}
function Remove-State {
    Remove-Item $script:StateFile -Force -ErrorAction SilentlyContinue
    if ((Test-Path $script:InstallDir) -and -not (Get-ChildItem $script:InstallDir -Force)) { Remove-Item $script:InstallDir -Force }
}

function Test-RepairTask { [bool](Get-ScheduledTask -TaskName $script:TaskName -ErrorAction SilentlyContinue) }

function Register-RepairTask([string]$SourceDir) {
    New-Item -ItemType Directory -Force $script:InstallDir | Out-Null
    foreach ($f in 'DongleCommon.ps1', 'Setup-Dongle.ps1') { Copy-Item (Join-Path $SourceDir $f) $script:InstallDir -Force }
    $cmd = '-NoProfile -NonInteractive -WindowStyle Hidden -ExecutionPolicy Bypass -File "{0}" -Repair -Auto' -f (Join-Path $script:InstallDir 'Setup-Dongle.ps1')
    $action = New-ScheduledTaskAction -Execute 'powershell.exe' -Argument $cmd
    $boot = New-ScheduledTaskTrigger -AtStartup
    $boot.Delay = 'PT45S'
    # 任何網路連上時都會記一筆 10000 事件；腳本自己判斷隨身棒是不是剛插上，不是就直接結束
    $class = Get-CimClass -Namespace Root/Microsoft/Windows/TaskScheduler -ClassName MSFT_TaskEventTrigger
    $evt = New-CimInstance -CimClass $class -ClientOnly
    $evt.Enabled = $true
    $evt.Subscription = '<QueryList><Query Id="0" Path="Microsoft-Windows-NetworkProfile/Operational"><Select Path="Microsoft-Windows-NetworkProfile/Operational">*[System[EventID=10000]]</Select></Query></QueryList>'
    $principal = New-ScheduledTaskPrincipal -UserId 'SYSTEM' -LogonType ServiceAccount -RunLevel Highest
    $settings = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -ExecutionTimeLimit (New-TimeSpan -Minutes 3) -MultipleInstances IgnoreNew
    Register-ScheduledTask -TaskName $script:TaskName -Action $action -Trigger $boot, $evt -Principal $principal -Settings $settings -Force `
        -Description '隨身棒重新插上後，修復網路共用與路由。由 Setup-Dongle.ps1 建立，Undo-Dongle.ps1 會移除。' | Out-Null
}

function Unregister-RepairTask {
    Unregister-ScheduledTask -TaskName $script:TaskName -Confirm:$false -ErrorAction SilentlyContinue
    foreach ($f in 'DongleCommon.ps1', 'Setup-Dongle.ps1') { Remove-Item (Join-Path $script:InstallDir $f) -Force -ErrorAction SilentlyContinue }
}

# ---------- 判斷 ----------
# Windows 套用網路設定需要幾秒，所以改完要等，不能馬上檢查。每 0.5 秒看一次。
function Wait-Until([scriptblock]$Test, [int]$Seconds) {
    for ($n = 0; $n -lt $Seconds * 2; $n++) {
        if (& $Test) { return $true }
        Start-Sleep -Milliseconds 500
    }
    [bool](& $Test)
}

# 位址要到 Preferred（重複位址檢查完成）才能用。在那之前加路由，Windows 會把它放到別張網卡或不生效
function Test-AddressReady([int]$Index, [string]$Ip) {
    @(Get-V4Addresses | Where-Object { $_.Index -eq $Index -and $_.IP -eq $Ip -and (-not $_.State -or $_.State -eq 'Preferred') }).Count -gt 0
}

# 失敗時、還原之前，把當時的網路狀態印出來，否則還原後就查不到原因了
function Write-NetworkDiagnostics([int]$DongleIndex, [string]$IcsNet) {
    try {
        Write-Host '  失敗當時的狀態（給除錯用）：'
        Get-V4Addresses | Where-Object { $_.Index -eq $DongleIndex -or $_.IP -like "$IcsNet.*" } | ForEach-Object { Write-Host "    位址 $($_.IP)/$($_.Length) 網卡 $($_.Index)「$($_.Alias)」 $($_.State)" }
        Get-V4Routes | Where-Object { $_.Prefix -eq $script:TailnetPrefix -or $_.Prefix -eq '0.0.0.0/0' -or $_.Prefix -like "$IcsNet.*" } | ForEach-Object { Write-Host "    路由 $($_.Prefix) → $($_.NextHop) 網卡 $($_.Index) metric $($_.Metric)" }
        Write-Host "    永久路由：$(@(Get-PersistentTailnetRoute) -join ', ')"
        Write-Host "    共用服務記著的網卡編號：$(@(Get-IcsIndexes) -join ', ')"
        Get-IcsRecords | ForEach-Object { Write-Host "    共用紀錄 $($_.Role)「$($_.Name)」$($_.Guid)" }
    } catch { Write-Host "    讀不到：$($_.Exception.Message)" }
}

# 找隨身棒：MAC 或 USB 識別碼。不用名稱和編號，因為換 USB 孔或重新插拔後會變。
function Find-Dongle([string]$MacAddress, [string]$UsbId) {
    $all = @(Get-Adapters)
    if ($MacAddress) {
        $want = ConvertTo-NormalMac $MacAddress
        if ($want -notmatch '^[0-9A-F]{12}$') { Stop-Dongle 2 "MAC 格式不對：$MacAddress" }
        # 有些虛擬網卡（例如 Tailscale）會回報格式不正確的 MAC，先排除
        $hit = @($all | Where-Object { $_.Mac -match '^([0-9A-Fa-f]{2}-){5}[0-9A-Fa-f]{2}$' -and (ConvertTo-NormalMac $_.Mac) -eq $want })
        $how = "MAC $MacAddress"
    } else {
        if (-not $UsbId) { $UsbId = "VID_$script:EspressifVid" }
        $hit = @($all | Where-Object { $_.PnpId -like "USB\*$UsbId*" })
        $how = "USB 識別碼 $UsbId"
    }
    [pscustomobject]@{ Adapter = $(if ($hit.Count -eq 1) { $hit[0] }); Count = $hit.Count; How = $how; All = $all }
}

# 對外網卡：IPv4 預設路由中總 metric 最小、而且不是隨身棒的那張。
# 實體網卡優先：VPN 的網卡斷線就消失，拿它當共用來源會留下清不掉的紀錄（2026-12-23 實際遇到）
function Find-Source([string]$Name, $DongleIndex) {
    $all = @(Get-Adapters)
    if ($Name) {
        $a = @($all | Where-Object { $_.Name -eq $Name })
        if ($a.Count -ne 1) { Stop-Dongle 2 "找不到名為「$Name」的網卡" }
        return $a[0]
    }
    $routes = @(Get-V4Routes | Where-Object { $_.Prefix -eq '0.0.0.0/0' -and $_.Index -ne $DongleIndex } | Sort-Object Metric)
    $found = @(foreach ($r in $routes) { $all | Where-Object { $_.Index -eq $r.Index } | Select-Object -First 1 })
    @($found | Where-Object { -not $_.Virtual }) + $found | Select-Object -First 1
}

function Get-TailnetConflict($DongleIndex) {
    $ad = @(Get-V4Addresses | Where-Object { $_.Index -ne $DongleIndex -and (Test-InTailnet $_.IP) })
    $rt = @(Get-V4Routes | Where-Object { $_.Index -ne $DongleIndex -and $_.Prefix -ne '0.0.0.0/0' -and (Test-InTailnet (($_.Prefix -split '/')[0])) })
    [pscustomobject]@{ Addresses = $ad; Routes = $rt }
}

# ---------- tailnet 裡的主機名稱 ----------
# 狀態檔的 Names：Suffix、Server = 規則的內容；RuleName = 規則的 GUID；SuffixSet = 隨身棒網卡的 DNS 尾碼是不是我們設的

# 隨身棒說的字尾會決定哪些查詢改成問它，不能照單全收：壞掉或被換掉的隨身棒可能會說 com。
# 只接受 <名稱>.ts.net；自架的控制伺服器用別的字尾，要使用者自己用 -TailnetSuffix 說出來
function Test-TailnetSuffix([string]$Suffix, [string]$Expected) {
    if ($Suffix.Length -gt 200 -or $Suffix -cnotmatch '\A[a-z0-9_-]{1,63}(\.[a-z0-9_-]{1,63})+\z') { return $false }
    if ($Expected) { return $Suffix -eq $Expected.Trim('.') }
    $Suffix -match '\A[a-z0-9-]+\.ts\.net\z'
}

# 共用剛打開時，隨身棒才剛有網路，登入 tailnet 要一點時間
function Wait-DongleInfo([string]$Ip) {
    $silent = 0
    for ($n = 0; $n -lt 30; $n++) {
        $i = Get-DongleInfo $Ip
        if ($i.Status -eq 'NoAnswer') { $silent++ }
        if ($i.Status -eq 'Ok' -or $silent -ge 3 -or $script:CheckOnly) { return $i }
        if ($n -eq 0) { Write-Note '等隨身棒登入 tailnet（最多約 90 秒）…' }
        Start-Sleep -Seconds 3
    }
    $i
}

# 我們加的那條規則。上次加到一半中斷、沒記到 GUID 時，用註解、字尾和伺服器來認
function Get-OwnNrptRule($Names) {
    if (-not $Names) { return }
    Get-NrptRules | Where-Object {
        if ($Names.RuleName) { $_.Name -eq $Names.RuleName }
        else { $_.Comment -eq $script:NrptComment -and $_.Namespace -contains ".$($Names.Suffix)" -and $_.Servers -eq $Names.Server }
    }
}

function Remove-DongleNames($Names, $Dongle) {
    if (-not $Names) { return }
    foreach ($r in @(Get-OwnNrptRule $Names)) { Invoke-Change "刪除 NRPT 規則：.$($Names.Suffix) → $($Names.Server)" { Remove-NrptRule $r.Name } }
    # 尾碼已經被改成別的，就不是我們的了，不動
    if ($Names.SuffixSet -and $Dongle -and (Get-AdapterSuffix $Dongle.Index) -eq $Names.Suffix) {
        Invoke-Change "清除「$($Dongle.Name)」的 DNS 尾碼 $($Names.Suffix)" { Set-AdapterSuffix $Dongle.Index '' }
    }
}

function Set-DongleNames($State, $Dongle, [string]$TailnetSuffix, [switch]$Repair, [switch]$NoNames) {
    if (-not $State.PSObject.Properties['Names']) { $State | Add-Member -NotePropertyName Names -NotePropertyValue $null }
    $save = { if (-not $script:CheckOnly) { Write-State $State } }
    if ($NoNames) {
        if ($State.Names) { Remove-DongleNames $State.Names $Dongle; $State.Names = $null; & $save }
        Write-Note '不設定主機名稱（-NoNames），只能用 100.x 位址'
        return
    }
    $self = ''
    if ($Repair) {   # 修復只補原本就有的，不重新問、也不換字尾
        if (-not $State.Names) { return }
        $suffix = $State.Names.Suffix
    } else {
        $i = Wait-DongleInfo $State.DongleIP
        if ($i.Status -ne 'Ok') {
            $why = $(if ($i.Status -eq 'NotReady') { '隨身棒還沒登入 tailnet' } else { '隨身棒沒有回答名稱查詢（韌體太舊，或 VPN、防火牆擋下 DNS）' })
            Write-Caution "$why。主機名稱這次沒有設定，用 100.x 位址不受影響。之後重新執行一次 Setup-Dongle.ps1 就會補上"
            return
        }
        $suffix = $i.Suffix; $self = $i.Self
        if (-not (Test-TailnetSuffix $suffix $TailnetSuffix)) {
            $shown = $(if ($suffix -match '\A[A-Za-z0-9._-]{1,200}\z') { $suffix } else { '（內容不正常）' })
            Write-Caution "隨身棒說 tailnet 的字尾是「$shown」，不是$(if ($TailnetSuffix) { "指定的 $TailnetSuffix" } else { '一般的 <名稱>.ts.net' })，所以沒有設定主機名稱。確定沒錯的話（例如自架的 Headscale），用 -TailnetSuffix 指定"
            return
        }
        Write-Ok "tailnet 的字尾是 $suffix"
    }
    if (Test-NrptPolicy) {
        Write-Caution '這台電腦的群組原則有 NRPT 規則（常見於公司的電腦），Windows 會因此忽略本機的規則，所以沒有設定主機名稱'
        return
    }
    if ($State.Names -and ($State.Names.Suffix -ne $suffix -or $State.Names.Server -ne $State.DongleIP)) {
        Write-Note "tailnet 的字尾從 $($State.Names.Suffix) 變成 $suffix"
        Remove-DongleNames $State.Names $Dongle
        $State.Names = $null; & $save
    }

    $mine = @(Get-OwnNrptRule $State.Names)
    $foreign = @(Get-NrptRules | Where-Object { @($mine | ForEach-Object { $_.Name }) -notcontains $_.Name -and ($_.Namespace -contains ".$suffix" -or $_.Namespace -contains $suffix) })
    if ($foreign.Count) {
        Write-Caution "已經有一條不是我們加的 NRPT 規則：$suffix → $($foreign[0].Servers)（$($foreign[0].Name)）$(if ($foreign[0].Servers -like '*100.100.100.100*') { '，是官方 Tailscale 的' })。沒有改它，也沒有設定主機名稱"
        return
    }
    # 先記下要做什麼再做：中途斷掉時 Undo 才認得
    if (-not $State.Names) { $State.Names = [pscustomobject]@{ Suffix = $suffix; Server = $State.DongleIP; RuleName = $null; SuffixSet = $false }; & $save }
    if ($mine.Count) { $State.Names.RuleName = $mine[0].Name; Write-Ok "NRPT 規則已經在：.$suffix → $($State.DongleIP)" }
    else {
        $State.Names.RuleName = $null
        Invoke-Change "加一條 NRPT 規則：只有 *.$suffix 問隨身棒 $($State.DongleIP)，其他名稱照舊" { $State.Names.RuleName = Add-NrptRule $suffix $State.DongleIP }
        Write-Note '副作用：有 NRPT 規則時，Chrome、Edge 和 Firefox 不會「自動」改用加密 DNS（自己手動指定的不受影響）'
    }
    & $save

    $now = Get-AdapterSuffix $Dongle.Index
    if (@(Get-SuffixSearchList).Count) { Write-Caution "這台電腦有設全域的 DNS 尾碼清單，Windows 不會看網卡自己的尾碼。沒有改它，所以只能用完整名稱（主機.$suffix）" }
    elseif ($now -and $now -ne $suffix) { Write-Caution "「$($Dongle.Name)」已經有別的 DNS 尾碼 $now，沒有改它，所以只能用完整名稱（主機.$suffix）" }
    elseif ($now) { Write-Ok "只打主機名稱也可以：「$($Dongle.Name)」的 DNS 尾碼是 $suffix" }
    else {
        $State.Names.SuffixSet = $true; & $save
        Invoke-Change "把「$($Dongle.Name)」的 DNS 尾碼設成 $suffix（只打主機名稱也找得到；拔掉隨身棒就跟著失效）" { Set-AdapterSuffix $Dongle.Index $suffix }
    }
    if ($script:CheckOnly -or -not $self) { return }
    if (Wait-Until { Test-InTailnetAll (Resolve-HostName "$self.$suffix").IPs } 5) { Write-Ok "查得到名稱，例如 $self.$suffix" }
    else { Write-Caution "規則加好了，但查不到 $self.$suffix。請執行 Test-Dongle.ps1 看細節" }
}
function Test-InTailnetAll($Ips) { @($Ips).Count -gt 0 -and @($Ips | Where-Object { -not (Test-InTailnet $_) }).Count -eq 0 }

# Test-Dongle.ps1 用：只讀不改。$Reachable：隨身棒網卡有位址，封包不會跑到別張網卡
function Test-DongleNames($State, $Dongle, [bool]$Reachable, [string]$Name) {
    $say = { param($Level, $Text) [pscustomobject]@{ Level = $Level; Text = $Text } }
    $n = $(if ($State) { $State.Names })
    if (-not $n) { & $say 'Note' '沒有設定主機名稱，只能用 100.x 位址（要用的話，重新執行 Setup-Dongle.ps1）'; return }
    $full = ".$($n.Suffix)"
    $own = @(Get-OwnNrptRule $n)
    if (Test-NrptPolicy) { & $say 'Bad' '群組原則有 NRPT 規則，Windows 會忽略本機的規則，主機名稱不會生效' }
    elseif (-not $own.Count) { & $say 'Bad' "NRPT 規則 $full 不見了，請重新執行 Setup-Dongle.ps1" }
    elseif ($own[0].Namespace -notcontains $full -or $own[0].Servers -ne $n.Server) { & $say 'Bad' "NRPT 規則被改過：$($own[0].Namespace -join ',') → $($own[0].Servers)" }
    else { & $say 'Ok' "NRPT 規則：$full → $($n.Server)" }
    $dup = @(Get-NrptRules | Where-Object { $_.Name -ne $own[0].Name -and ($_.Namespace -contains $full -or $_.Namespace -contains $n.Suffix) })
    if ($dup.Count) { & $say 'Bad' "還有另一條相同字尾的 NRPT 規則（→ $($dup[0].Servers)），兩條會互相衝突。官方 Tailscale 連線時會加這種規則" }
    if (-not $Dongle -or -not $Reachable) { return }
    $short = (Get-AdapterSuffix $Dongle.Index) -eq $n.Suffix -and -not @(Get-SuffixSearchList).Count
    if (-not $short) { & $say $(if ($n.SuffixSet) { 'Bad' } else { 'Note' }) '只打主機名稱不會通（網卡的 DNS 尾碼沒有生效），要用完整名稱' }

    $i = Get-DongleInfo $n.Server
    if ($i.Status -eq 'NotReady') { & $say 'Bad' '隨身棒還沒登入 tailnet，現在不知道任何名稱'; return }
    if ($i.Status -ne 'Ok') { & $say 'Bad' '隨身棒沒有回答名稱查詢（VPN 或防火牆擋下 DNS，或韌體換回舊版）'; return }
    if ($i.Suffix -ne $n.Suffix) { & $say 'Bad' "tailnet 的字尾變了，規則還是舊的 $($n.Suffix)。請重新執行 Setup-Dongle.ps1"; return }
    if (-not $Name) { $Name = $i.Self }
    $Name = $Name.TrimEnd('.')
    if ($Name -like "*$full") { $Name = $Name.Substring(0, $Name.Length - $full.Length) }
    foreach ($q in @("$Name$full") + @(if ($short) { $Name })) {
        $r = Resolve-HostName $q
        if (Test-InTailnetAll $r.IPs) { & $say 'Ok' "查名稱 $q → $($r.IPs -join ', ')（$($r.Ms) 毫秒）" }
        elseif ($r.IPs.Count) { & $say 'Bad' "查名稱 $q 得到 $($r.IPs -join ', ')，不是 tailnet 位址：別的 DNS、hosts 檔或區網裡有同名的機器" }
        else { & $say 'Bad' "查不到名稱 $q（$($r.Ms) 毫秒）" }
    }
}

# ---------- 設定 ----------
function Invoke-DongleSetup {
    param(
        [string]$MacAddress, [string]$UsbId, [string]$SourceAdapter, [string]$DongleIP, [string]$TailnetSuffix,
        [switch]$Check, [switch]$Repair, [switch]$Auto, [switch]$InstallRepairTask, [switch]$TakeOverIcs, [switch]$NoNames, [string]$ScriptDir
    )
    $ErrorActionPreference = 'Stop'
    $script:CheckOnly = [bool]$Check
    $script:FirstConflict = 0
    $admin = Test-Admin
    if (-not $Check -and -not $admin) { Stop-Dongle 1 '需要系統管理員權限。請用「以系統管理員身分執行」開啟 PowerShell，或加 -Check 只看不改' }
    if ($Check) { Write-Host '== 檢查模式：只列出會做的事，不會改任何東西 ==' }

    $state = $null
    if ($admin -or (Test-Path $script:StateFile)) { $state = Read-State }
    if ($Repair -and -not $state) {
        if ($Auto) { return }
        Stop-Dongle 1 '還沒有設定過，沒有東西可以修復。請先不加 -Repair 執行一次'
    }
    if ($state -and -not $MacAddress -and -not $UsbId) { $MacAddress = $state.Mac }

    # 1. 隨身棒
    Write-Host '1. 尋找隨身棒'
    $f = Find-Dongle $MacAddress $UsbId
    $dongle = $f.Adapter
    if (-not $dongle) {
        if ($Auto) { return }   # 排程觸發時沒插著是正常的
        Write-Host "   用「$($f.How)」找到 $($f.Count) 張。目前的網卡："
        $f.All | ForEach-Object { Write-Host "     $($_.Mac)  $($_.Status)  $($_.Name)（$($_.Description)）" }
        Stop-OnConflict 5 '無法確定哪一張是隨身棒。請插好後重試，或用 -MacAddress 指定'
    } else {
        Write-Ok "隨身棒是「$($dongle.Name)」（$($dongle.Mac)，編號 $($dongle.Index)，$($dongle.Status)）"
        if ($dongle.Status -ne 'Up') { Stop-OnConflict 5 '隨身棒的網卡還沒連線（不是 Up），請等它開好機再試' }
    }
    $dongleIndex = $(if ($dongle) { $dongle.Index } else { -1 })
    $dongleName = $(if ($dongle) { $dongle.Name } else { '（隨身棒）' })
    # 產品版韌體用固定位址，不會發位址給電腦；會發位址的是測試版，它不在 $DongleIP 上，設定完也不會通
    $leased = @(Get-V4Addresses | Where-Object { $_.Index -eq $dongleIndex -and $_.Origin -eq 'Dhcp' }) | Select-Object -First 1
    if ($leased) {
        if ($Auto) { return }
        Stop-OnConflict 4 "隨身棒自己發了位址 $($leased.IP) 給電腦，表示裡面是測試版韌體，設定完也不會通。請先燒產品版韌體"
    }

    # 排程觸發：只有隨身棒是在上次套用之後才插上的，才需要修復。
    # 沒有這個判斷的話，修復本身造成的網路事件會再觸發排程，變成無窮迴圈。
    if ($Auto) {
        $arrival = Get-ArrivalTime $dongle
        if ($arrival -and $state.LastApplied -and ([datetime]$arrival) -le ([datetime]$state.LastApplied)) { return }
    }

    # 2. 對外網卡與衝突
    Write-Host '2. 檢查對外網路與衝突'
    $source = Find-Source $SourceAdapter $dongleIndex
    if (-not $source) { Stop-Dongle 4 '這台電腦沒有 IPv4 預設路由，不知道要分享哪一張網卡。請先連上網路，或用 -SourceAdapter 指定' }
    if ($dongle -and $source.Index -eq $dongle.Index) { Stop-Dongle 2 '對外網卡和隨身棒不能是同一張' }
    Write-Ok "要分享的網路是「$($source.Name)」（$($source.Description)）"
    $now = Get-RouteFor '1.1.1.1'
    if (-not $source.Virtual -and $now -and $now.Index -ne $source.Index) { Write-Caution '目前上網走的是另一張網卡，可能是 VPN。VPN 開著時隨身棒可能不通，斷開就會恢復' }
    if ($source.Virtual) { Write-Caution '這張是虛擬網卡（VPN 或 Hyper-V）。如果不是你要的，請用 -SourceAdapter 指定' }
    if (@(Get-V4Routes | Where-Object { $_.Prefix -eq '0.0.0.0/0' -and $_.Index -eq $dongleIndex }).Count) {
        Stop-OnConflict 4 '隨身棒給了這台電腦預設閘道，會影響原本的上網。這是韌體的問題，請先修正韌體'
    }

    $c = Get-TailnetConflict $dongleIndex
    if ($c.Addresses.Count -or $c.Routes.Count) {
        $c.Addresses | ForEach-Object { Write-Caution "「$($_.Alias)」的位址 $($_.IP) 落在 $script:TailnetPrefix" }
        $c.Routes | Select-Object -First 3 | ForEach-Object { Write-Caution "已有路由 $($_.Prefix) → $($_.NextHop)（網卡編號 $($_.Index)）" }
        Stop-OnConflict 3 '已經有別的東西在用 100.64.0.0/10，最可能是官方 Tailscale 正在連線。請先在工作列圖示選 Disconnect，再重新執行。本腳本不會自動改動 Tailscale'
    } else {
        Write-Ok "沒有別的網卡在用 $script:TailnetPrefix"
        if (Get-Service Tailscale -ErrorAction SilentlyContinue) { Write-Caution '這台有裝官方 Tailscale，目前沒有連線。之後一旦連線，隨身棒就會失效' }
    }

    $icsIp = Get-IcsHostAddress
    $icsNet = $icsIp -replace '\.\d+$', ''
    if (-not $DongleIP) { $DongleIP = $(if ($state) { $state.DongleIP } else { "$icsNet.2" }) }
    if (($DongleIP -replace '\.\d+$', '') -ne $icsNet -or $DongleIP -eq $icsIp) { Stop-Dongle 2 "隨身棒位址 $DongleIP 必須在 $icsNet.0/24 裡，而且不能是 $icsIp" }
    if (Test-IcsForbiddenByPolicy) { Stop-OnConflict 4 '群組原則禁止使用網際網路連線共用（常見於公司或學校的電腦）' }

    # ICS 同時只允許一組「對外 + 對內」。現在或以前給別張網卡用的，只有加 -TakeOverIcs 才接手
    $ics = Get-IcsConnections
    $ours = @(); if ($state) { $ours = @($state.DongleGuid, $state.SourceGuid) }
    if ($dongle) { $ours += $dongle.Guid }
    $take = [pscustomobject]@{ Private = $null; Public = $null; Stale = @() }
    if ($null -eq $ics) {
        $hint = Get-IcsHint
        Write-Caution "沒有管理員權限，讀不到網路共用的詳細狀態。從登錄檔推測：$(@{ Off = '目前沒有開'; On = '已經有一組在用，實際執行時可能會停止'; Unknown = '不明' }[$hint])"
    } else {
        foreach ($x in $ics) {
            if ($x.Role -eq 'Private' -and $ours -notcontains $x.Guid) { $take.Private = $x }
            if ($x.Role -eq 'Public' -and $x.Guid -ne $source.Guid -and $ours -notcontains $x.Guid) { $take.Public = $x }
        }
    }
    $privIndex = -2
    if ($take.Private) { $privIndex = @(Get-Adapters | Where-Object { $_.Guid -eq $take.Private.Guid } | ForEach-Object { $_.Index }) + @(-2) | Select-Object -First 1 }
    foreach ($a in @(Get-V4Addresses | Where-Object { $_.Index -ne $dongleIndex -and $_.Index -ne $privIndex -and $_.IP -like "$icsNet.*" })) {
        $ad = Get-Adapters | Where-Object { $_.Index -eq $a.Index } | Select-Object -First 1
        $isUp = (-not $ad) -or $ad.Status -eq 'Up'   # 行動熱點的網卡是隱藏的，找不到就當成正在用
        if ($isUp) {
            Stop-OnConflict 4 "「$($a.Alias)」正在用 $($a.IP)，和網路共用的固定網段衝突。可能開著「行動熱點」，或它已經被共用"
        } elseif ($a.IP -eq $icsIp) {
            $take.Stale += [pscustomobject]@{ Guid = $ad.Guid; Name = $ad.Name; IP = $a.IP; Reg = (Get-InterfaceRegIp $ad.Guid) }
        } else {
            Stop-OnConflict 4 "「$($a.Alias)」設了固定位址 $($a.IP)，落在網路共用的網段 $icsNet.0/24 裡，請先確認它的用途"
        }
    }
    $need = @()
    if ($take.Private) { $need += "網路共用目前的對內網卡是「$($take.Private.Name)」，Windows 同時只允許一張。接手時會關掉它的共用" }
    if ($take.Public) { $need += "網路共用目前的對外網卡是「$($take.Public.Name)」，和要分享的「$($source.Name)」不同。接手時會關掉它的共用" }
    foreach ($x in $take.Stale) {
        $need += "「$($x.Name)」沒有連線，但留著固定位址 $($x.IP)（登錄檔裡有 $(@($x.Reg.IPAddress).Count) 筆）。這是以前把它當成網路共用的對內網卡留下的，會和這次的共用衝突。接手時會清掉這個殘留"
    }
    $ghosts = @(Get-GhostIcsRecords $ics)
    foreach ($x in $ghosts) {
        $need += "Windows 還記著「$($x.Name)」是網路共用的$(@{ Public = '對外'; Private = '對內' }[$x.Role])網卡，但它已經不存在（VPN 斷線後會這樣），會讓新的共用開不起來。接手時會清掉這筆紀錄，Undo 不會放回去"
    }
    if ($need.Count) {
        $need | ForEach-Object { Write-Caution $_ }
        # 之前已經同意接手過的同一張網卡，不用再加一次 -TakeOverIcs
        $prior = @(); if ($state) { $prior = @(@($state.TakenPrivate, $state.TakenPublic) + @($state.StaleIps) | Where-Object { $_ } | ForEach-Object { $_.Guid }) }
        $new = @(@($take.Private, $take.Public) + @($take.Stale) + @($ghosts | Where-Object { $ours -notcontains $_.Guid }) | Where-Object { $_ -and $prior -notcontains $_.Guid })
        if ($TakeOverIcs -or -not $new.Count) {
            Write-Note '會接手。原本的設定會存進狀態檔，Undo-Dongle.ps1 會原樣放回去'
        } else {
            Stop-OnConflict 4 '網路共用現在（或以前）是給別張網卡用的。為了不弄壞它，沒有做任何變更。確定要改給隨身棒用，加 -TakeOverIcs 再執行一次；Undo-Dongle.ps1 會把它恢復原狀'
        }
    } elseif ($null -ne $ics) {
        Write-Ok '沒有別人在用網路共用'
    }
    $persisted = @(Get-PersistentTailnetRoute)
    $other = @($persisted | Where-Object { $_ -ne $DongleIP })
    if ($other.Count) { Stop-OnConflict 4 "已經有一條永久路由 $script:TailnetPrefix → $($other[0])，請先確認它的用途" }

    # 3. 記下原始狀態（只在第一次）
    $svc = Get-IcsServiceState
    $fresh = $null -eq $state
    if ($fresh) {
        $state = [pscustomobject]@{
            Version = 1; Mac = $(if ($dongle) { $dongle.Mac }); DongleGuid = $(if ($dongle) { $dongle.Guid }); DongleIP = $DongleIP
            SourceGuid = $source.Guid; SourceName = $source.Name
            BeforeSourceRole = 'None'; BeforeDongleRole = 'None'
            BeforeDongleIp = $(if ($dongle) { Get-AdapterIpConfig $dongle })
            BeforeRebootPersist = Get-RebootPersist
            BeforeServiceStart = $svc.StartType; BeforeServiceStatus = $svc.Status
            BeforeRoute = ($persisted.Count -gt 0); LastApplied = $null
            TakenPrivate = $null; TakenPublic = $null; StaleIps = @()
        }
        foreach ($x in @($ics)) {
            if ($null -eq $x) { continue }
            if ($x.Guid -eq $source.Guid) { $state.BeforeSourceRole = $x.Role }
            if ($dongle -and $x.Guid -eq $dongle.Guid) { $state.BeforeDongleRole = $x.Role }
        }
    } elseif ($dongle -and $state.Mac -and (ConvertTo-NormalMac $state.Mac) -ne (ConvertTo-NormalMac $dongle.Mac)) {
        Stop-Dongle 4 "之前設定的是另一支隨身棒（$($state.Mac)）。請先執行 Undo-Dongle.ps1"
    } elseif ($state.DongleIP -ne $DongleIP) {
        Stop-Dongle 4 "之前設定的隨身棒位址是 $($state.DongleIP)。要改位址請先執行 Undo-Dongle.ps1"
    } else {
        Write-Note '之前設定過，這次只補上缺少的部分，原始狀態的紀錄不會被覆蓋'
    }
    foreach ($p in 'TakenPrivate', 'TakenPublic', 'StaleIps') {
        if (-not $state.PSObject.Properties[$p]) { $state | Add-Member -NotePropertyName $p -NotePropertyValue $null }
    }
    if ($take.Private -and -not $state.TakenPrivate) { $state.TakenPrivate = [pscustomobject]@{ Guid = $take.Private.Guid; Name = $take.Private.Name } }
    if ($take.Public -and -not $state.TakenPublic) { $state.TakenPublic = [pscustomobject]@{ Guid = $take.Public.Guid; Name = $take.Public.Name } }
    foreach ($x in $take.Stale) {
        $known = @($state.StaleIps | Where-Object { $_ })
        if (@($known | ForEach-Object { $_.Guid }) -notcontains $x.Guid) { $state.StaleIps = @($known) + $x }
    }
    $oldSource = $state.SourceGuid
    $state.SourceGuid = $source.Guid; $state.SourceName = $source.Name
    if ($dongle) { $state.DongleGuid = $dongle.Guid }
    $defaultBefore = Get-RouteFor '1.1.1.1'
    $dnsBefore = Get-DnsSummary $source.Index
    Invoke-Change "把原始狀態存到 $script:StateFile" { Write-State $state }

    # 4. 套用
    Write-Host '3. 套用設定'
    try {
        if ((Get-RebootPersist) -ne 1) { Invoke-Change '登錄檔 EnableRebootPersistConnection = 1（重開機後保留網路共用，KB4055559）' { Set-RebootPersist 1 } }
        if ($svc.StartType -ne 'Automatic') { Invoke-Change "SharedAccess 服務的啟動類型：$($svc.StartType) → Automatic" { Set-IcsServiceStart 'Automatic' } }

        if ($take.Private) { Invoke-Change "關閉「$($take.Private.Name)」的網路共用（對內；Undo 會開回來）" { Set-IcsRole $take.Private 'None' } }
        if ($take.Public) { Invoke-Change "關閉「$($take.Public.Name)」的網路共用（對外；Undo 會開回來）" { Set-IcsRole $take.Public 'None' } }
        foreach ($x in $take.Stale) {
            Invoke-Change "清除「$($x.Name)」殘留的 $($x.IP)（原本的登錄檔值已存進狀態檔，Undo 會原樣寫回）" { Clear-StaleIcsAddress $x }
        }

        foreach ($x in $ghosts) { Invoke-Change "清除已不存在的「$($x.Name)」留下的共用紀錄" { Clear-IcsRecord $x.Guid } }

        $src = $null; $dst = $null
        if ($ics) {
            $src = $ics | Where-Object { $_.Guid -eq $source.Guid } | Select-Object -First 1
            if ($dongle) { $dst = $ics | Where-Object { $_.Guid -eq $dongle.Guid } | Select-Object -First 1 }
            if (-not $Check -and (-not $src -or -not $dst)) { Stop-Dongle 1 '網路共用的清單裡找不到對外網卡或隨身棒，無法設定' }
        }
        $hasIcsIp = @(Get-V4Addresses | Where-Object { $_.Index -eq $dongleIndex -and $_.IP -eq $icsIp }).Count -gt 0
        $good = $src -and $dst -and $src.Role -eq 'Public' -and $dst.Role -eq 'Private' -and $hasIcsIp
        if ($good -and -not $Repair) {
            Write-Ok '網路共用已經開著'
        } else {
            # 先關再開：重新插拔後，設定看起來還在但實際不通，要這樣才會重新生效
            foreach ($x in @($ics)) {
                if ($null -eq $x -or $x.Role -eq 'None') { continue }
                if (@($source.Guid, $oldSource, $state.DongleGuid) -contains $x.Guid) {
                    Invoke-Change "關閉「$($x.Name)」的網路共用（準備重新開啟）" { Set-IcsRole $x 'None' }
                }
            }
            if (Test-IcsIndexStale $ghosts) { Invoke-Change '清除共用服務記著的舊網卡編號，並重新啟動服務' { Reset-IcsService } }
            Invoke-Change "開啟網路共用：對外「$($source.Name)」" { Enable-IcsRole $src 'Public' }
            Invoke-Change "開啟網路共用：對內「$dongleName」（Windows 會把它的位址設成 $icsIp/24）" { Enable-IcsRole $dst 'Private' }
            if (-not $Check) {
                if (-not (Wait-Until { Test-AddressReady $dongleIndex $icsIp } 30)) { Stop-Dongle 1 "網路共用開了，但「$dongleName」的位址 $icsIp 等了 30 秒還不能用" }
                Write-Ok "「$dongleName」的位址 $icsIp 可以用了"
            }
        }

        $active = @(Get-V4Routes | Where-Object { $_.Prefix -eq $script:TailnetPrefix -and $_.Index -eq $dongleIndex -and $_.NextHop -eq $DongleIP })
        if ($active.Count -and $persisted.Count) {
            Write-Ok '路由已經在'
        } else {
            Invoke-Change "route -p add $script:TailnetNet mask $script:TailnetMask $DongleIP（永久路由，不綁網卡編號）" {
                if ($persisted.Count) { Remove-TailnetRoute $DongleIP }
                for ($try = 1; $try -le 3; $try++) {
                    if ($try -gt 1) { Remove-TailnetRoute $DongleIP }
                    $said = Add-TailnetRoute $DongleIP $(if ($try -eq 3) { $dongleIndex } else { 0 })
                    if (Wait-Until { @(Get-V4Routes | Where-Object { $_.Prefix -eq $script:TailnetPrefix -and $_.Index -eq $dongleIndex -and $_.NextHop -eq $DongleIP }).Count -gt 0 } 5) { break }
                    Write-Caution "第 $try 次加路由沒有生效。route.exe 說：$said"
                }
            }
        }
        if ($InstallRepairTask) {
            Invoke-Change "建立排程工作「$script:TaskName」，並把腳本複製到 $script:InstallDir" { Register-RepairTask $ScriptDir }
        }
        if ($Check) {
            # 隨身棒通了才問得到字尾；第一次設定之前只能說會做什麼
            if ($dongle -and $hasIcsIp) { Set-DongleNames $state $dongle $TailnetSuffix -Repair:$Repair -NoNames:$NoNames }
            elseif (-not $NoNames) { Write-Host '  [會執行] 向隨身棒問 tailnet 的字尾，加一條只管這個字尾的 NRPT 規則，並設成隨身棒網卡的 DNS 尾碼（讓 ssh 主機名稱 可以用）' -ForegroundColor Cyan }
            Write-Host "`n檢查完成，沒有改任何東西。"
            if ($script:FirstConflict) { Stop-Dongle $script:FirstConflict '有衝突要先排除，見上面標「注意」的項目' }
            return
        }

        # 5. 驗證
        Write-Host '4. 驗證'
        foreach ($ip in '100.64.0.1', '100.127.255.254') {
            if (-not (Wait-Until { $r = Get-RouteFor $ip; $r -and $r.Index -eq $dongleIndex } 10)) { Stop-Dongle 1 "$ip 沒有走隨身棒，路由沒有生效" }
        }
        Write-Ok "$script:TailnetPrefix 走「$dongleName」→ $DongleIP"
        # 打開共用時，對外網卡會短暫重新辨識網路，所以給它時間恢復
        if ($defaultBefore -and -not (Wait-Until { $after = Get-RouteFor '1.1.1.1'; $after -and $after.Index -eq $defaultBefore.Index -and $after.NextHop -eq $defaultBefore.NextHop } 20)) { Stop-Dongle 1 '一般上網的路由變了，這不應該發生' }
        if (-not (Wait-Until { (Get-DnsSummary $source.Index) -eq $dnsBefore } 20)) { Stop-Dongle 1 '對外網卡的 DNS 變了，這不應該發生' }
        Write-Ok '一般上網的路由和 DNS 沒有變'
        $state.LastApplied = (Get-Date).ToString('o')
        Write-State $state
    } catch {
        if ($fresh -and -not $Check) {
            $err = $_
            Write-Host "`n[失敗] $($err.Exception.Message)" -ForegroundColor Red
            Write-NetworkDiagnostics $dongleIndex $icsNet
            Write-Host '正在還原到設定前的狀態…' -ForegroundColor Red
            try { Invoke-DongleUndo } catch { Write-Bad "自動還原沒有完成：$($_.Exception.Message)。請手動執行 Undo-Dongle.ps1" }
            throw $err
        }
        throw
    }
    if (Test-Ping $DongleIP) { Write-Ok "ping 得到隨身棒 $DongleIP" }
    elseif (Test-LocalBlock $DongleIP) { Write-Bad "ping 不到 $DongleIP。$script:BlockedText" }
    else { Write-Caution "ping 不到 $DongleIP。電腦端已設定完成；請確認韌體的固定 IP 是 $DongleIP/24、閘道是 $icsIp" }
    # 名稱是附加功能：失敗只提醒，不影響上面已經設定好的連線
    if (-not $Repair -or $state.Names) { Write-Host '5. 主機名稱' }
    try { Set-DongleNames $state $dongle $TailnetSuffix -Repair:$Repair -NoNames:$NoNames }
    catch { Write-Caution "主機名稱沒有設定完成：$($_.Exception.Message)。連線不受影響；可以再執行一次，或用 Undo-Dongle.ps1 還原" }
    Write-Host "`n完成。檢查：Test-Dongle.ps1；還原：Undo-Dongle.ps1"
}

# ---------- 還原 ----------
function Invoke-DongleUndo {
    param([switch]$Check)
    $ErrorActionPreference = 'Stop'
    $script:CheckOnly = [bool]$Check
    if (-not (Test-Admin)) { Stop-Dongle 1 '需要系統管理員權限。請用「以系統管理員身分執行」開啟 PowerShell' }
    $state = Read-State
    if (-not $state) { Write-Host "沒有找到設定紀錄（$script:StateFile），沒有東西要還原。"; return }

    if (Test-RepairTask) { Invoke-Change "移除排程工作「$script:TaskName」" { Unregister-RepairTask } }
    # 名稱先還原：規則還在、隨身棒已經不通的話，查 tailnet 的名稱會卡很久。失敗也要繼續還原其他項目，最後會列出來
    $dongle = Get-Adapters | Where-Object { $_.Guid -eq $state.DongleGuid } | Select-Object -First 1
    try { Remove-DongleNames $state.Names $dongle } catch { Write-Caution "主機名稱的設定沒有還原：$($_.Exception.Message)" }
    if (-not $state.BeforeRoute -and @(Get-PersistentTailnetRoute) -contains $state.DongleIP) {
        Invoke-Change "刪除路由 $script:TailnetPrefix → $($state.DongleIP)" { Remove-TailnetRoute $state.DongleIP }
    }

    # 關閉共用，或恢復成原本的角色
    $ics = Get-IcsConnections   # 先存進變數再列舉：它回傳的是包起來的陣列
    foreach ($x in $ics) {
        $want = $null
        if ($x.Guid -eq $state.DongleGuid) { $want = $state.BeforeDongleRole }
        if ($x.Guid -eq $state.SourceGuid) { $want = $state.BeforeSourceRole }
        if ($want -and $x.Role -ne $want) {
            $label = @{ None = '關閉'; Public = '對外'; Private = '對內' }[$want]
            Invoke-Change "「$($x.Name)」的網路共用 → $label" { Set-IcsRole $x $want }
        }
    }
    # 共用來源已經不存在（例如 VPN 斷線）：上面看不到它，直接清掉 Windows 留下的紀錄
    if ($state.BeforeSourceRole -eq 'None') {
        foreach ($x in @(Get-GhostIcsRecords $ics | Where-Object { $_.Guid -eq $state.SourceGuid })) {
            Invoke-Change "清除已不存在的「$($x.Name)」留下的共用紀錄" { Clear-IcsRecord $x.Guid }
        }
    }
    if (Test-IcsIndexStale) { Invoke-Change '清除共用服務記著的舊網卡編號，並重新啟動服務' { Reset-IcsService } }
    if ($dongle) {
        Invoke-Change "還原「$($dongle.Name)」的 IP 設定（$(if ($state.BeforeDongleIp.Dhcp) { '自動取得' } else { $state.BeforeDongleIp.Static -join ', ' })）" {
            Start-Sleep -Seconds 2   # 等網路共用服務放掉位址
            Restore-AdapterIpConfig $dongle $state.BeforeDongleIp (Get-IcsHostAddress)
        }
    }
    # 接手前給別張網卡用的網路共用：殘留位址原樣寫回，共用重新開啟
    foreach ($x in @($state.StaleIps | Where-Object { $_ })) {
        Invoke-Change "把「$($x.Name)」原本的 $($x.IP) 放回去（登錄檔原樣寫回，網卡下次啟用時生效）" { Set-InterfaceRegIp $x.Guid $x.Reg }
    }
    $ics = Get-IcsConnections
    foreach ($t in @(@{ S = $state.TakenPublic; R = 'Public'; L = '對外' }, @{ S = $state.TakenPrivate; R = 'Private'; L = '對內' })) {
        if (-not $t.S) { continue }
        $x = $ics | Where-Object { $_.Guid -eq $t.S.Guid } | Select-Object -First 1
        if ($x -and $x.Role -ne $t.R) { Invoke-Change "恢復「$($x.Name)」的網路共用（$($t.L)）" { Set-IcsRole $x $t.R } }
    }
    if ((Get-RebootPersist) -ne $state.BeforeRebootPersist) {
        Invoke-Change "還原登錄檔 EnableRebootPersistConnection（$(if ($null -eq $state.BeforeRebootPersist) { '原本沒有，刪除' } else { $state.BeforeRebootPersist })）" { Set-RebootPersist $state.BeforeRebootPersist }
    }
    $svc = Get-IcsServiceState
    if ($svc.StartType -ne $state.BeforeServiceStart) {
        Invoke-Change "SharedAccess 服務的啟動類型 → $($state.BeforeServiceStart)" { Set-IcsServiceStart $state.BeforeServiceStart }
    }
    if ($state.BeforeServiceStatus -eq 'Stopped' -and $svc.Status -ne 'Stopped') {
        Invoke-Change '停止 SharedAccess 服務（設定前是停止的）' { Stop-IcsService }
    }
    if ($Check) { Write-Host "`n檢查完成，沒有改任何東西。"; return }
    if (-not $dongle) {
        Stop-Dongle 5 '隨身棒沒有插著，它的網路共用和固定 IP 沒辦法還原，其他項目已還原。請插上隨身棒再執行一次'
    }
    # 重新讀一次確認，不靠「指令沒有報錯」判斷
    $left = @()
    $ics = Get-IcsConnections
    foreach ($x in $ics) {
        if ($x.Guid -eq $state.DongleGuid -and $x.Role -ne $state.BeforeDongleRole) { $left += "「$($x.Name)」的網路共用" }
        if ($x.Guid -eq $state.SourceGuid -and $x.Role -ne $state.BeforeSourceRole) { $left += "「$($x.Name)」的網路共用" }
    }
    if ($state.BeforeSourceRole -eq 'None' -and @(Get-GhostIcsRecords $ics | Where-Object { $_.Guid -eq $state.SourceGuid }).Count) { $left += "「$($state.SourceName)」留下的共用紀錄" }
    if (Test-IcsIndexStale) { $left += '共用服務記著的網卡編號' }
    if (@(Get-OwnNrptRule $state.Names).Count) { $left += "NRPT 規則 .$($state.Names.Suffix)" }
    if ($state.Names -and $state.Names.SuffixSet -and (Get-AdapterSuffix $dongle.Index) -eq $state.Names.Suffix) { $left += "「$($dongle.Name)」的 DNS 尾碼" }
    if (-not $state.BeforeRoute -and @(Get-PersistentTailnetRoute) -contains $state.DongleIP) { $left += '永久路由' }
    if ((Get-IcsServiceState).StartType -ne $state.BeforeServiceStart) { $left += 'SharedAccess 的啟動類型' }
    if ((Get-RebootPersist) -ne $state.BeforeRebootPersist) { $left += 'EnableRebootPersistConnection' }
    foreach ($t in @(@{ S = $state.TakenPublic; R = 'Public' }, @{ S = $state.TakenPrivate; R = 'Private' })) {
        if ($t.S -and @($ics | Where-Object { $_.Guid -eq $t.S.Guid -and $_.Role -eq $t.R }).Count -eq 0) { $left += "「$($t.S.Name)」的網路共用（找不到網卡或沒有開回來）" }
    }
    foreach ($x in @($state.StaleIps | Where-Object { $_ })) {
        $now = Get-InterfaceRegIp $x.Guid
        if ((@($now.IPAddress) -join ',') -ne (@($x.Reg.IPAddress) -join ',')) { $left += "「$($x.Name)」原本的位址設定" }
    }
    if ($left.Count) { Stop-Dongle 1 "這些項目沒有還原成功：$($left -join '、')。狀態檔保留著，可以再執行一次" }
    Remove-State
    Write-Host "`n已還原到設定前的狀態。"
}
