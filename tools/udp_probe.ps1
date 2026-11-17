# udp_probe.ps1 - Multi-port UDP listener incl. MA Net3 multicast capture
#
# Official MA Net3 (grandMA3 NPU traffic): UDP multicast port 30020,
# groups 236.4.1.0-3 (admin + session data), alternative base 239.4.1.x.
#
# Usage:
#   1. Stop NPU->DMX conversion in artnet_recorder_ui (frees 8837/9999),
#      and close the UDP debug assistant (it steals unicast packets).
#   2. powershell -ExecutionPolicy Bypass -File tools\udp_probe.ps1 -Seconds 120
#   3. On onPC (2.0.0.166): open Setup -> Network, delete + re-add NPU entry,
#      or just wait. Multicast admin traffic should appear immediately.
#   4. Any line with data tells you the port + real packet format.
#
# Params:
#   -Ports         unicast/broadcast port list
#   -McastGroups   multicast groups to join on -McastPort
#   -McastPort     MA Net3 port (default 30020)
#   -SourceFilter  only log lines whose source IP matches, e.g. '2.0.0.166'
#   -Seconds       run duration, 0 = until Ctrl+C

param(
    [int[]]$Ports = @(8837, 9999, 6454, 5568, 30021, 30022, 6000, 7000, 8000, 8080, 9000, 9001),
    [int]$McastPort = 30020,
    [string[]]$McastGroups = @("236.4.1.0","236.4.1.1","236.4.1.2","236.4.1.3","239.4.1.0","239.4.1.1","239.4.1.2","239.4.1.3"),
    [string]$SourceFilter = "",
    [int]$Seconds = 0
)

$ErrorActionPreference = "Continue"

function Log-Packet($portLabel, $bytes, $remoteEP) {
    if ($SourceFilter -ne "" -and $remoteEP.Address.ToString() -notlike $SourceFilter) { return }
    $n = [Math]::Min(95, $bytes.Length - 1)
    $hex = (($bytes[0..$n] | ForEach-Object { $_.ToString('x2') }) -join '')
    $line = "{0} | {1} <- {2} | len={3} | {4}"
    # Write-Output 便于 Tee-Object 落盘
    Write-Output ($line -f (Get-Date -Format 'HH:mm:ss.fff'), $portLabel, $remoteEP, $bytes.Length, $hex)
}

# ---- unicast/broadcast listeners (UdpClient, 100 ms blocking rotation) ----
$entries = @()
foreach ($p in $Ports) {
    try {
        $u = New-Object System.Net.Sockets.UdpClient([int]$p)
        $u.Client.ReceiveTimeout = 100
        $entries += [pscustomobject]@{ Port = [int]$p; Udp = $u }
        Write-Host ("LISTEN udp/{0}" -f $p)
    } catch {
        Write-Host ("BIND FAIL udp/{0} : {1}" -f $p, $_.Exception.Message)
    }
}

# ---- MA Net3 multicast listener (raw socket + group joins) ----
$mc = $null
try {
    $u = New-Object System.Net.Sockets.UdpClient
    $u.Client.SetSocketOption([System.Net.Sockets.SocketOptionLevel]::Socket,
                              [System.Net.Sockets.SocketOptionName]::ReuseAddress, $true)
    $u.Client.Bind((New-Object System.Net.IPEndPoint([System.Net.IPAddress]::Any, $McastPort)))
    $joined = @()
    foreach ($g in $McastGroups) {
        try { $u.JoinMulticastGroup([System.Net.IPAddress]::Parse($g)); $joined += $g } catch { Write-Host ("JOIN FAIL {0}: {1}" -f $g, $_.Exception.Message) }
    }
    $u.Client.ReceiveTimeout = 100
    $mc = [pscustomobject]@{ Udp = $u; Label = "mcast/$McastPort" }
    Write-Host ("LISTEN multicast :{0} groups={1}" -f $McastPort, ($joined -join ' '))
} catch {
    Write-Host ("MCAST BIND FAIL : {0}" -f $_.Exception.Message)
}

if ($entries.Count -eq 0 -and $null -eq $mc) { Write-Host "NO PORT BOUND"; exit 1 }

$end = if ($Seconds -gt 0) { (Get-Date).AddSeconds($Seconds) } else { $null }
$rem = New-Object System.Net.IPEndPoint([System.Net.IPAddress]::Any, 0)
Write-Host "--- listening, waiting for packets ---"

while ($true) {
    if ($null -ne $end -and (Get-Date) -gt $end) { break }
    foreach ($e in $entries) {
        $b = $null
        try { $b = $e.Udp.Receive([ref]$rem) } catch { $b = $null }
        if ($null -ne $b) { Log-Packet ("udp/{0}" -f $e.Port) $b $rem }
    }
    if ($null -ne $mc) {
        $b = $null
        try { $b = $mc.Udp.Receive([ref]$rem) } catch { $b = $null }
        if ($null -ne $b) { Log-Packet $mc.Label $b $rem }
    }
}

foreach ($e in $entries) { $e.Udp.Close() }
if ($null -ne $mc) { $mc.Udp.Close() }
Write-Host "--- done ---"
