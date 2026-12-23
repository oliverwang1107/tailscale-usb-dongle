# Read-only snapshot of what a USB network card could disturb on this PC. Usage: .\netstate.ps1 <file>
param([string]$Out)
$t = @("== $(Get-Date -Format s)", '-- default routes')
$t += Get-NetRoute -DestinationPrefix 0.0.0.0/0, ::/0 -ErrorAction SilentlyContinue | Sort-Object InterfaceAlias | ForEach-Object { "$($_.DestinationPrefix) via $($_.NextHop) if '$($_.InterfaceAlias)' metric $($_.RouteMetric)+$($_.InterfaceMetric)" }
$t += '-- DNS servers'
$t += Get-DnsClientServerAddress | Where-Object ServerAddresses | Sort-Object InterfaceAlias, AddressFamily | ForEach-Object { "'$($_.InterfaceAlias)' $($_.ServerAddresses -join ',')" }
$t += '-- IPv4 addresses'
$t += Get-NetIPAddress -AddressFamily IPv4 | Where-Object AddressState -eq Preferred | Sort-Object InterfaceAlias | ForEach-Object { "'$($_.InterfaceAlias)' $($_.IPAddress)/$($_.PrefixLength)" }
$t += "-- route to 1.1.1.1: $((Find-NetRoute -RemoteIPAddress 1.1.1.1)[0].InterfaceAlias)"
$t | Set-Content -Encoding utf8 $Out
$t
