#Requires -RunAsAdministrator
[CmdletBinding()]
param()

$ErrorActionPreference = 'Stop'
$port = 52020
$installDirectory = Join-Path $env:ProgramFiles 'UT4VoiceRelay'
$relaySource = Join-Path $PSScriptRoot 'relay_server.exe'
$relayDestination = Join-Path $installDirectory 'relay_server.exe'
$cleanupSource = Join-Path $PSScriptRoot 'Clear-RelayLog.ps1'
$cleanupDestination = Join-Path $installDirectory 'Clear-RelayLog.ps1'
$keyFile = Join-Path $installDirectory 'relay-key.txt'
$launcherFile = Join-Path $installDirectory 'Start-Relay.ps1'
$logFile = Join-Path $installDirectory 'relay.log'
$taskName = 'UT4 Voice Relay'
$logCleanupTaskName = 'UT4 Voice Relay Log Cleanup'
$firewallRuleName = 'UT4 Voice Relay TCP 52020'

if (-not (Test-Path -LiteralPath $relaySource)) {
	throw "relay_server.exe must be in the same folder as this installer."
}
if (-not (Test-Path -LiteralPath $cleanupSource)) {
	throw "Clear-RelayLog.ps1 must be in the same folder as this installer."
}

Write-Host 'Enter the existing 64-character relay key used by both UT4 clients.' -ForegroundColor Cyan
Write-Host 'Do not create a different key unless you will reinstall both clients.' -ForegroundColor Yellow
$secureKey = Read-Host 'Relay key' -AsSecureString
$keyPointer = [Runtime.InteropServices.Marshal]::SecureStringToBSTR($secureKey)
try {
	$relayKey = [Runtime.InteropServices.Marshal]::PtrToStringBSTR($keyPointer).Trim()
}
finally {
	[Runtime.InteropServices.Marshal]::ZeroFreeBSTR($keyPointer)
}

if ($relayKey -notmatch '^[0-9A-Fa-f]{64}$') {
	throw 'The relay key must contain exactly 64 hexadecimal characters.'
}

New-Item -ItemType Directory -Path $installDirectory -Force | Out-Null
Copy-Item -LiteralPath $relaySource -Destination $relayDestination -Force
Copy-Item -LiteralPath $cleanupSource -Destination $cleanupDestination -Force
[IO.File]::WriteAllText($keyFile, $relayKey, [Text.Encoding]::ASCII)
$relayKey = $null

& icacls.exe $keyFile /inheritance:r /grant:r '*S-1-5-18:F' '*S-1-5-32-544:F' | Out-Null
if ($LASTEXITCODE -ne 0) {
	throw 'Failed to secure relay-key.txt permissions.'
}

$launcher = @'
$ErrorActionPreference = 'Stop'
$installDirectory = Split-Path -Parent $PSCommandPath
$keyFile = Join-Path $installDirectory 'relay-key.txt'
$relayExecutable = Join-Path $installDirectory 'relay_server.exe'
$logFile = Join-Path $installDirectory 'relay.log'
$env:VIVOX_RELAY_KEY = ([IO.File]::ReadAllText($keyFile)).Trim()
& $relayExecutable 52020 0.0.0.0 *>> $logFile
exit $LASTEXITCODE
'@
[IO.File]::WriteAllText($launcherFile, $launcher, [Text.UTF8Encoding]::new($false))

Get-NetFirewallRule -DisplayName $firewallRuleName -ErrorAction SilentlyContinue | Remove-NetFirewallRule
New-NetFirewallRule -DisplayName $firewallRuleName -Direction Inbound -Action Allow -Protocol TCP -LocalPort $port -Profile Any | Out-Null

$action = New-ScheduledTaskAction -Execute 'powershell.exe' -Argument ('-NoProfile -ExecutionPolicy Bypass -File "{0}"' -f $launcherFile)
$trigger = New-ScheduledTaskTrigger -AtStartup
$principal = New-ScheduledTaskPrincipal -UserId 'SYSTEM' -LogonType ServiceAccount -RunLevel Highest
$settings = New-ScheduledTaskSettingsSet -RestartCount 3 -RestartInterval (New-TimeSpan -Minutes 1) -ExecutionTimeLimit ([TimeSpan]::Zero)
Register-ScheduledTask -TaskName $taskName -Action $action -Trigger $trigger -Principal $principal -Settings $settings -Force | Out-Null
Start-ScheduledTask -TaskName $taskName

$cleanupAction = New-ScheduledTaskAction -Execute 'powershell.exe' -Argument ('-NoProfile -ExecutionPolicy Bypass -File "{0}" -LogPath "{1}" -TaskName "{2}" -ProcessName "relay_server"' -f $cleanupDestination, $logFile, $taskName)
$cleanupTrigger = New-ScheduledTaskTrigger -Once -At (Get-Date).AddHours(48) -RepetitionInterval (New-TimeSpan -Hours 48) -RepetitionDuration (New-TimeSpan -Days 3650)
Register-ScheduledTask -TaskName $logCleanupTaskName -Action $cleanupAction -Trigger $cleanupTrigger -Principal $principal -Settings $settings -Force | Out-Null

$listener = $null
for ($attempt = 0; $attempt -lt 10 -and -not $listener; $attempt++) {
	Start-Sleep -Seconds 1
	$listener = Get-NetTCPConnection -LocalPort $port -State Listen -ErrorAction SilentlyContinue
}

if (-not $listener) {
	throw "The relay did not begin listening. Check $logFile"
}

Write-Host ''
Write-Host "Installed successfully. The encrypted relay is listening on TCP port $port." -ForegroundColor Green
Write-Host "Install folder: $installDirectory"
Write-Host "Log file: $logFile"
Write-Host 'It will start automatically whenever the VPS boots.'
Write-Host 'Use the VPS public IPv4 address as VIVOX_RELAY_HOST on both clients.' -ForegroundColor Cyan
