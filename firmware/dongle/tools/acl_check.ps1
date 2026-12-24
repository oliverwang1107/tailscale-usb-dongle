# Does the tailnet policy limit the stick? Uses only ping and one port of the peer that is open there and must be blocked here.
# Run it before the limit as well (it must say WRONG ... connected): a firewall on the peer looks the same as the policy.
#   tools\acl_check.ps1 [-Peer 100.101.102.103] [-BlockedPort 5201]
param([string]$Peer = '100.101.102.103', [int]$BlockedPort = 5201)
$bad = 0
function Say($ok, $text) { if ($ok) { "ok    $text" } else { $script:bad++; "WRONG $text" } }
$via = (Find-NetRoute -RemoteIPAddress $Peer | Select-Object -First 1).InterfaceAlias
Say ((Get-NetAdapter -Name $via -ErrorAction SilentlyContinue).InterfaceDescription -like 'ESP32*') "the way to the peer is the stick ($via)"
$png = New-Object Net.NetworkInformation.Ping
$n = @(1..5 | Where-Object { $png.Send($Peer, 2000).Status -eq 'Success' }).Count
Say ($n -ge 4) "ping $n/5 (the stick is connected, the peer is there)"
$c = New-Object Net.Sockets.TcpClient; $t = [Diagnostics.Stopwatch]::StartNew()
$r = try { if ($c.ConnectAsync($Peer, $BlockedPort).Wait(6000)) { 'connected' } else { 'no answer' } } catch { "refused: $($_.Exception.GetBaseException().SocketErrorCode)" }
$c.Close()
# a refusal comes from the peer itself, so the packet got through; the policy drops without an answer
Say ($r -eq 'no answer' -or $r -like '*TimedOut') "port $BlockedPort is blocked: $r after $($t.ElapsedMilliseconds) ms"
if ($bad) { "$bad wrong"; exit 1 }
'all ok'
