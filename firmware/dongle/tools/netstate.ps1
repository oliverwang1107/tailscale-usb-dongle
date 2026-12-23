# Read-only snapshot of this PC's network state (work package D, phase 2). Changes nothing.
# Usage: powershell -File netstate.ps1 <out.txt>
param([string]$Out)
$t = @("== $(Get-Date -Format s)")
$t += '-- IPv4 routes (all, ActiveStore)'
$t += Get-NetRoute -AddressFamily IPv4 -PolicyStore ActiveStore -ErrorAction SilentlyContinue |
      Where-Object { $_.DestinationPrefix -notmatch '^(224\.|255\.255\.255\.255)' } |
      Sort-Object InterfaceAlias, DestinationPrefix |
      ForEach-Object { "{0,-20} via {1,-15} if '{2}' metric {3}+{4} proto {5}" -f $_.DestinationPrefix, $_.NextHop, $_.InterfaceAlias, $_.RouteMetric, $_.InterfaceMetric, $_.Protocol }
$t += '-- IPv6 default routes'
$t += Get-NetRoute -DestinationPrefix ::/0 -ErrorAction SilentlyContinue | ForEach-Object { "::/0 via $($_.NextHop) if '$($_.InterfaceAlias)'" }
$t += '-- DNS servers, every adapter (empty = none)'
$t += Get-DnsClientServerAddress | Sort-Object InterfaceAlias, AddressFamily |
      ForEach-Object { "'{0}' {1}: {2}" -f $_.InterfaceAlias, $(if ($_.AddressFamily -eq 2) {'v4'} else {'v6'}), ($_.ServerAddresses -join ',') }
$t += '-- IPv4 addresses'
$t += Get-NetIPAddress -AddressFamily IPv4 | Sort-Object InterfaceAlias |
      ForEach-Object { "'$($_.InterfaceAlias)' $($_.IPAddress)/$($_.PrefixLength) $($_.PrefixOrigin) $($_.AddressState)" }
$t += '-- adapters'
$t += Get-NetAdapter | Sort-Object Name | ForEach-Object { "'$($_.Name)' [$($_.InterfaceDescription)] $($_.Status) mac $($_.MacAddress)" }
$t += '-- Tailscale on this PC (read only)'
$svc = Get-Service -Name Tailscale -ErrorAction SilentlyContinue
$t += $(if ($svc) { "service Tailscale: $($svc.Status), start $($svc.StartType)" } else { 'service Tailscale: not installed' })
$t += Get-NetAdapter | Where-Object InterfaceDescription -like '*Tailscale*' | ForEach-Object { "adapter '$($_.Name)': $($_.Status)" }
$t += "-- route to 1.1.1.1: $((Find-NetRoute -RemoteIPAddress 1.1.1.1 -ErrorAction SilentlyContinue)[0].InterfaceAlias)"
$t += "-- route to 100.101.102.103: $(((Find-NetRoute -RemoteIPAddress 100.101.102.103 -ErrorAction SilentlyContinue) | Where-Object NextHop | Select-Object -First 1 | ForEach-Object { "$($_.DestinationPrefix) via $($_.NextHop) if '$($_.InterfaceAlias)'" }))"
$t | Set-Content -Encoding utf8 $Out
$t
