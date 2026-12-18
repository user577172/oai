[CmdletBinding()]
param(
    [string]$PortName = 'COM7',
    [switch]$Reregister,
    [ValidateRange(1, 100)][int]$Rounds = 4,
    [ValidateRange(0, 300)][int]$IntervalSeconds = 60
)

$ErrorActionPreference = 'Stop'
$dir = Join-Path $env:USERPROFILE 'log/oai/rf'
[IO.Directory]::CreateDirectory($dir) | Out-Null
$log = Join-Path $dir ("rm520n-data-{0:yyyyMMdd-HHmmss-fff}.log" -f (Get-Date))
Write-Output "Log $log"
$port = [IO.Ports.SerialPort]::new($PortName, 115200, 'None', 8, 'One')
$port.WriteTimeout = 2000

function Invoke-AT([string]$Command, [int]$Seconds = 5, [switch]$Ping) {
    $port.DiscardInBuffer()
    $port.Write($Command + [char]13)
    $timer = [Diagnostics.Stopwatch]::StartNew()
    $reply = ''
    $done = $false
    do {
        Start-Sleep -Milliseconds 100
        $reply += $port.ReadExisting()
        $errorReply = $reply -match '(?m)^(ERROR|\+CME ERROR[^\r\n]*)\s*$'
        if ($Ping) {
            $done = $reply -match '(?m)^\+QPING: \d+,\d+,\d+,\d+(?:,\d+,\d+,\d+)?\s*$'
        } else {
            $done = $reply -match '(?m)^OK\s*$'
        }
    } until ($done -or $errorReply -or $timer.Elapsed.TotalSeconds -ge $Seconds)
    "[{0:o}] {1}`n{2}" -f (Get-Date), $Command, $reply.Trim() | Out-File -LiteralPath $log -Append -Encoding utf8
    if (-not $done -or $errorReply) { throw "$Command failed or timed out. See $log" }
    return $reply
}

function Get-ContextAddress {
    $state = Invoke-AT 'AT+QIACT?'
    if ($state -match '(?m)^\+QIACT: 1,1,\d+,"(\d+\.\d+\.\d+\.\d+)"' -and $Matches[1] -ne '0.0.0.0') {
        return $Matches[1]
    }
}

try {
    $port.Open()
    if ($Reregister) {
        if (Get-ContextAddress) { $null = Invoke-AT 'AT+QIDEACT=1' 45 }
        $null = Invoke-AT 'AT+CFUN=0' 15
        if ((Invoke-AT 'AT+C5GREG?') -match '\+C5GREG: \d+,[15]\b') { throw 'UE is still registered' }
        Start-Sleep -Seconds 2
        $null = Invoke-AT 'AT+CFUN=1' 15
    }
    $deadline = (Get-Date).AddMinutes(3)
    while ((Invoke-AT 'AT+C5GREG?') -notmatch '\+C5GREG: \d+,[15]\b') {
        if ((Get-Date) -ge $deadline) { throw '5G registration timed out' }
        Start-Sleep -Seconds 1
    }
    for ($attempt = 1; $attempt -le 3 -and -not (Get-ContextAddress); $attempt++) {
        try {
            $null = Invoke-AT 'AT+QIACT=1' 155
        } catch {
            Write-Warning "Context activation attempt $attempt failed. See $log"
            if ($attempt -eq 3) { throw }
            $null = Invoke-AT 'AT+QIGETERROR'
            Start-Sleep -Seconds 5
        }
    }
    $ip = Get-ContextAddress
    if (-not $ip) { throw 'Context 1 did not acquire an IPv4 address' }
    Write-Output "UE IPv4 $ip"
    for ($round = 1; $round -le $Rounds; $round++) {
        if ($round -gt 1) { Start-Sleep -Seconds $IntervalSeconds }
        if ((Invoke-AT 'AT+C5GREG?') -notmatch '\+C5GREG: \d+,[15]\b' -or (Get-ContextAddress) -ne $ip) {
            throw "UE registration or address changed in round $round"
        }
        foreach ($target in @('www.baidu.com', '12.1.1.1')) {
            $reply = Invoke-AT ('AT+QPING=1,"{0}",5,4' -f $target) 32 -Ping
            if ($reply -notmatch '(?m)^\+QPING: \d+,(\d+),(\d+),(\d+)(?:,\d+,\d+,\d+)?\s*$') {
                throw "Missing ICMP result for $target"
            }
            $sent = [int]$Matches[1]
            $received = [int]$Matches[2]
            Write-Output ("{0:o} round {1} {2} -> {3} received {4}/{5}" -f (Get-Date), $round, $ip, $target, $received, $sent)
            if ($received -eq 0) { throw "$target returned no ICMP reply" }
        }
    }
    if ((Get-ContextAddress) -ne $ip) { throw 'Final UE address changed' }
} finally {
    $port.Dispose()
}
