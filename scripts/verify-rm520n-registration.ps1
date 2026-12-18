#Requires -Version 5.1
param(
    [string]$PortName = 'COM7',
    [string]$InterfaceAlias = '手机网络',
    [ValidateRange(1, 100)][int]$Rounds = 5,
    [string]$LogRoot = (Join-Path $env:USERPROFILE 'log/oai/rf')
)

$ErrorActionPreference = 'Stop'
$runDir = Join-Path $LogRoot ('reregister-' + (Get-Date -Format 'yyyyMMdd-HHmmss-fff'))
New-Item -ItemType Directory -Path $runDir -ErrorAction Stop | Out-Null
Write-Output "Logs: $runDir"
$port = [IO.Ports.SerialPort]::new($PortName, 115200, 'None', 8, 'One')
$port.WriteTimeout = 2000

function Write-RoundLog([string]$Message) {
    Add-Content -LiteralPath $roundLog -Encoding UTF8 -Value $Message
}

function Invoke-AT([string]$Command, [int]$Timeout = 6) {
    $port.DiscardInBuffer()
    $port.Write($Command + [char]13)
    $reply = ''
    $deadline = (Get-Date).AddSeconds($Timeout)
    do {
        Start-Sleep -Milliseconds 100
        $reply += $port.ReadExisting()
        if ($reply -match '(?m)^(OK|ERROR|\+CME ERROR[^\r\n]*)\s*$') { break }
    } while ((Get-Date) -lt $deadline)
    Write-RoundLog ("[{0:o}] {1} {2}" -f (Get-Date), $Command, $reply.Trim())
    return $reply
}

function Set-NetworkSelection([int]$Mode, [int]$Timeout) {
    if ((Invoke-AT "AT+COPS=$Mode" $Timeout) -notmatch '(?m)^OK\s*$') {
        throw "AT+COPS=$Mode failed on $PortName"
    }
}

function Wait-Registration([string]$StatusPattern, [datetime]$Deadline) {
    do {
        if ((Invoke-AT 'AT+C5GREG?') -match $StatusPattern) { return }
        Start-Sleep -Seconds 1
    } while ((Get-Date) -lt $Deadline)
    throw "Registration wait expired ($StatusPattern)"
}

function Get-CellularIP {
    $reply = Invoke-AT 'AT+CGPADDR=1'
    if ($reply -notmatch '\+CGPADDR:\s*1,\s*"?(\d+(?:\.\d+){3})\b') { return }
    $modemIP = $Matches[1]
    $addresses = Get-NetIPAddress -AddressFamily IPv4 -InterfaceAlias $InterfaceAlias -ErrorAction SilentlyContinue
    if ($modemIP -ne '0.0.0.0' -and $addresses.IPAddress -contains $modemIP) { return $modemIP }
}

function Wait-CellularIP([datetime]$Registered) {
    $triedProfile = $false
    do {
        $ip = Get-CellularIP
        if ($ip) { return $ip }
        if (!$triedProfile -and (Get-Date) -gt $Registered.AddSeconds(12)) {
            $profiles = netsh mbn show profiles "interface=$InterfaceAlias" | Out-String
            if ($profiles -match '(?m)^\s*(!!##[^\r\n]+)\s*$') {
                $profileName = $Matches[1].Trim()
                Write-RoundLog (netsh mbn connect "interface=$InterfaceAlias" connmode=name "name=$profileName" | Out-String)
            }
            $triedProfile = $true
        }
        Start-Sleep -Seconds 2
    } while ((Get-Date) -lt $Registered.AddSeconds(150))
    throw "No matching IPv4 on the modem and $InterfaceAlias"
}

function Measure-Replies([string]$Source, [string]$Target, [int]$Round) {
    $result = ping.exe -4 -S $Source -l (72 + $Round) -n 5 -w 3000 $Target | Out-String
    $result | Out-File -LiteralPath (Join-Path $runDir "round-$Round-$Target.log") -Encoding UTF8
    # Each successful IPv4 echo reply includes TTL in both Chinese and English Windows.
    return [regex]::Matches($result, '(?im)^.*\bTTL\s*=\s*\d+.*$').Count
}

$registeredPattern = '\+C5GREG:\s*\d+,\s*[15]\b'
$roundLog = Join-Path $runDir 'setup.log'
try {
    $port.Open()
    for ($round = 1; $round -le $Rounds; $round++) {
        $roundLog = Join-Path $runDir "round-$round-ue.log"
        Set-NetworkSelection 2 30
        Wait-Registration '\+C5GREG:\s*\d+,\s*0\b' (Get-Date).AddSeconds(25)
        Start-Sleep -Seconds 3
        $on = Get-Date
        Set-NetworkSelection 0 60
        Wait-Registration $registeredPattern $on.AddSeconds(150)
        $registered = Get-Date
        $ip = Wait-CellularIP $registered
        $gotIP = Get-Date
        $upf = Measure-Replies $ip '12.1.1.1' $round
        $baidu = Measure-Replies $ip 'www.baidu.com' $round
        $summary = "round={0} IP={1} register_s={2:N1} ip_s={3:N1} UPF={4}/5 Baidu={5}/5" -f `
            $round, $ip, ($registered - $on).TotalSeconds, ($gotIP - $on).TotalSeconds, $upf, $baidu
        Write-RoundLog $summary
        Write-Output $summary
        if ((Invoke-AT 'AT+C5GREG?') -notmatch $registeredPattern -or (Get-CellularIP) -ne $ip) {
            throw "Round $round lost registration or IP"
        }
        if ($upf -eq 0 -or $baidu -eq 0) { throw "Round $round had an unreachable endpoint" }
    }
} catch {
    Write-RoundLog $_.ToString()
    throw
} finally {
    $port.Dispose()
}
