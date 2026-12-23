# Quick check of a product image on the board, after login: console status, names, ping. Prints no tailnet names.
#   tools\m2_check.ps1 [-Mac d8:3b:da:00:00:a0] [-Peer 100.101.102.103] [-Rebind]
param([string]$Mac = 'd8:3b:da:00:00:a0', [string]$Peer = '100.101.102.103', [string]$Dongle = '192.168.137.2', [switch]$Rebind)
$ErrorActionPreference = 'Continue'
Set-Location (Split-Path $PSScriptRoot)
function Get-Console([string]$cmd, [int]$wait = 2) { & python tools\board.py --mac $Mac cmd $cmd --wait $wait | ForEach-Object { "$_" } }
function Hide-Name([string]$s) { ($s -split '\.' | ForEach-Object { if ($_.Length) { $_.Substring(0, 1) + '***' } }) -join '.' }

'== status'
Get-Console 'st' | Select-String 'TAILNET|UPLINK|WIN |DNS |NVS|NAPT|heap|HEAP|crash|LOGIN' | ForEach-Object { $_.Line.Trim() -replace '[A-Za-z0-9-]+\.[A-Za-z0-9-]+\.ts\.net', '<name>.ts.net' }
'== names (asked from the stick itself)'
$q = @{ Server = $Dongle; DnsOnly = $true; QuickTimeout = $true; ErrorAction = 'SilentlyContinue' }
$t = Resolve-DnsName info.ts-dongle.internal -Type TXT @q
"TXT info: $(if ($t.Strings) { (@($t.Strings) | ForEach-Object { $_ -replace '[A-Za-z0-9-]+\.ts\.net', '<tailnet>.ts.net' }) -join ' | ' } else { 'NO ANSWER' })"
$o = $Peer -split '\.'; $r = Resolve-DnsName "$($o[3]).$($o[2]).$($o[1]).$($o[0]).in-addr.arpa" -Type PTR @q
$n = @($r | Where-Object NameHost)[0].NameHost
if ($n) {
    "PTR ${Peer}: $(Hide-Name $n)"
    $a = Resolve-DnsName $n -Type A @q | Where-Object IPAddress
    "A of that name: $($a.IPAddress) $(if ($a.IPAddress -eq $Peer) { 'OK' } else { 'WRONG' })"
    $six = Resolve-DnsName $n -Type AAAA @q | Where-Object { $_.Type -eq 'AAAA' }
    "AAAA of that name: $(if ($six) { 'answered' } else { 'no address (expected)' })"
} else { "PTR ${Peer}: NO ANSWER" }
$x = Resolve-DnsName example.com -Type A -Server $Dongle -DnsOnly -QuickTimeout -ErrorAction SilentlyContinue -ErrorVariable e
"example.com from the stick: $(if ($x) { 'ANSWERED (wrong)' } else { 'refused (expected)' })"
'== ping'
$p = & ping.exe -n 10 -w 1000 $Peer; ($p | Select-String 'TTL=').Count.ToString() + '/10'; ($p | Select-Object -Last 1).Trim()
if ($Rebind) {
    '== rebind'
    Get-Console 'rebind' 12 | Select-String 'UPLINK|TAILNET|reconnect' | ForEach-Object { $_.Line.Trim() }
    $p = & ping.exe -n 10 -w 1000 $Peer; ($p | Select-String 'TTL=').Count.ToString() + '/10 after rebind'
    Get-Console 'stack' | Select-String 'dongle_link|dongle_dns' | ForEach-Object { $_.Line.Trim() }
}
