# TCP throughput PC <-> tailnet peer through the stick, and the D30 MSS clamp under real TCP (work package D).
# For the user to run. It needs a server that only the user can start on the peer, and iperf3 on this PC
# (not installed here on 2026-12-22). This script never connects anywhere until you press Enter for a run.
#
# On the peer (100.101.102.103), before every run:  iperf3 -s -1 -B 100.101.102.103
#   (-1: serve one test and exit; -B: listen on the tailnet address only)
# On this PC:
#   powershell -NoProfile -File tunnel_iperf.ps1 -Iperf C:\path\iperf3.exe -RouteOn
#
# -RouteOn sends "route 121" to the stick first (soft re-plug, the host gets 100.64.0.0/10 via the stick) and
# "route none" at the end; without it the route must already be there. Runs, each -Seconds long: PC->peer x
# -Runs, then peer->PC (-R) x -Runs. Saves every run's JSON, the stick's counters (FWD / MTU lines: mss_clamped
# must grow by about 2 per run, one SYN each way) and a summary under firmware\dongle\logs\phase3\iperf_<time>\.
# Changes nothing on this PC except what the stick's DHCP offers (the route, as in docs\reports\D2/D3).
param([string]$Iperf = 'iperf3', [string]$Peer = '100.101.102.103', [string]$Mac = 'd8:3b:da:00:00:a0',
      [int]$Seconds = 20, [int]$Runs = 3, [switch]$RouteOn)
$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $PSScriptRoot
$out = Join-Path $here ("logs\phase3\iperf_" + (Get-Date -Format 'yyyyMMdd_HHmmss'))
New-Item -ItemType Directory -Force $out | Out-Null
if (-not (Get-Command $Iperf -ErrorAction SilentlyContinue)) { throw "iperf3 not found ($Iperf): pass -Iperf C:\path\iperf3.exe" }
$py = Join-Path $env:LOCALAPPDATA 'Programs\Python\Python313\python.exe'
if (-not (Test-Path $py)) { $py = 'python' }
$board = Join-Path $PSScriptRoot 'board.py'
function Stick([string]$c, [string]$file) {
    & $py $board --mac $Mac cmd $c --wait 2.5 | Out-File -Encoding utf8 -Append (Join-Path $out $file)
}
function PeerRoute { Find-NetRoute -RemoteIPAddress $Peer -ErrorAction SilentlyContinue | Where-Object NextHop | Select-Object -First 1 }

$ts = Get-NetIPAddress -InterfaceAlias Tailscale -AddressFamily IPv4 -ErrorAction SilentlyContinue | Where-Object IPAddress -like '100.*'
if ($ts) { throw "this PC's own Tailscale has $($ts.IPAddress): it would also claim 100.64.0.0/10; not starting" }
if ($RouteOn) {
    Stick 'route 121' 'route_on.txt'
    for ($i = 0; $i -lt 60 -and (PeerRoute).DestinationPrefix -ne '100.64.0.0/10'; $i++) { Start-Sleep -Milliseconds 500 }
}
$r = PeerRoute
if ($r.DestinationPrefix -ne '100.64.0.0/10') {
    throw "no 100.64.0.0/10 route through the stick (got $($r.DestinationPrefix) via '$($r.InterfaceAlias)'): use -RouteOn"
}
"route: $($r.DestinationPrefix) via $($r.NextHop) if '$($r.InterfaceAlias)'" | Tee-Object (Join-Path $out 'route.txt')
Stick st 'stick_before.txt'
$sum = @()
try {
    foreach ($dir in @('up', 'down')) {
        for ($i = 1; $i -le $Runs; $i++) {
            Read-Host "Start 'iperf3 -s -1 -B $Peer' on the peer, then press Enter for run $dir $i" | Out-Null
            $f = Join-Path $out "$dir$i.json"
            $a = @('-c', $Peer, '-t', $Seconds, '-J')
            if ($dir -eq 'down') { $a += '-R' }
            & $Iperf @a | Out-File -Encoding utf8 $f
            try {
                $j = Get-Content $f -Raw | ConvertFrom-Json
                if ($j.error) { throw $j.error }
                $mbps = [math]::Round($j.end.sum_received.bits_per_second / 1e6, 2)
                $sum += "$dir run $i : $mbps Mbit/s received, retransmits $($j.end.sum_sent.retransmits), " +
                        "tcp_mss_default $($j.start.tcp_mss_default)"
            } catch { $sum += "$dir run $i : FAILED ($_)" }
            $sum[-1]
            Stick st "stick_after_$dir$i.txt"
        }
    }
} finally {
    Stick st 'stick_after.txt'
    if ($RouteOn) { Stick 'route none' 'route_off.txt' }
    $sum | Set-Content -Encoding utf8 (Join-Path $out 'summary.txt')
    Select-String -Path (Join-Path $out 'stick_*.txt') -Pattern ' MTU ' | ForEach-Object { $_.Line } |
        Set-Content -Encoding utf8 (Join-Path $out 'mss_counters.txt')
    "saved in $out"
}
