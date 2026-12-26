#Requires -RunAsAdministrator
[CmdletBinding()]
param(
	[switch]$Finalize
)
$ErrorActionPreference = 'Stop'
$root = Join-Path $env:ProgramFiles 'UT4VoiceServer'
$data = Join-Path $env:ProgramData 'UT4VoiceServer'
$relayPath = Join-Path $root 'relay_server.exe'
$ticketPath = Join-Path $root 'ticket_service.exe'
$relayKey = Join-Path $data 'relay-key.txt'
$ticketKey = Join-Path $data 'ticket-key.txt'
$relayKeyPrevious = Join-Path $data 'relay-key-previous.txt'
$ticketKeyPrevious = Join-Path $data 'ticket-key-previous.txt'

function Restart-VoiceTask([string]$TaskName, [int]$Port, [string]$ExePath) {
	Stop-ScheduledTask -TaskName $TaskName
	Start-Sleep -Seconds 2
	$listeners = @(Get-NetTCPConnection -LocalPort $Port -State Listen -ErrorAction SilentlyContinue)
	foreach ($listener in $listeners) {
		$process = Get-CimInstance Win32_Process -Filter "ProcessId = $($listener.OwningProcess)"
		if (-not $process -or $process.ExecutablePath -ine $ExePath) {
			throw "Port $Port is owned by an unexpected process (PID $($listener.OwningProcess)); $TaskName was not restarted."
		}
		Stop-Process -Id $listener.OwningProcess -Force -ErrorAction Stop
	}
	Start-ScheduledTask -TaskName $TaskName
	$ready = $false
	for ($i = 0; $i -lt 20; $i++) {
		Start-Sleep -Seconds 1
		$listeners = @(Get-NetTCPConnection -LocalPort $Port -State Listen -ErrorAction SilentlyContinue)
		foreach ($listener in $listeners) {
			$process = Get-CimInstance Win32_Process -Filter "ProcessId = $($listener.OwningProcess)"
			if ($process -and $process.ExecutablePath -ieq $ExePath) { $ready = $true }
		}
		if ($ready) { break }
	}
	if (-not $ready) { throw "$TaskName did not restart. Check $data for its log." }
}

if (-not (Test-Path -LiteralPath $relayKey) -or -not (Test-Path -LiteralPath $ticketKey)) {
	throw "Credential files not found under $data. Install the voice server first."
}

if ($Finalize) {
	if (-not (Test-Path -LiteralPath $relayKeyPrevious) -and -not (Test-Path -LiteralPath $ticketKeyPrevious)) {
		Write-Host 'No rotation is in progress; nothing to finalize.'
		return
	}
	Remove-Item -LiteralPath $relayKeyPrevious,$ticketKeyPrevious -Force -ErrorAction SilentlyContinue
	Restart-VoiceTask -TaskName 'UT4 Voice Relay' -Port 52020 -ExePath $relayPath
	Restart-VoiceTask -TaskName 'UT4 Voice Ticket Service' -Port 8743 -ExePath $ticketPath
	Write-Host 'Rotation finalized. The previous relay and ticket keys no longer authenticate; only the current keys are accepted.' -ForegroundColor Green
	return
}

if ((Test-Path -LiteralPath $relayKeyPrevious) -or (Test-Path -LiteralPath $ticketKeyPrevious)) {
	throw "A rotation is already in progress (previous key files exist under $data). Run with -Finalize to complete it before starting a new rotation."
}

function New-Key {
	$bytes = New-Object byte[] 32
	$rng = [Security.Cryptography.RandomNumberGenerator]::Create()
	try { $rng.GetBytes($bytes) } finally { $rng.Dispose() }
	$text = ($bytes | ForEach-Object { $_.ToString('x2') }) -join ''
	[Array]::Clear($bytes,0,$bytes.Length)
	return $text
}

Copy-Item -LiteralPath $relayKey -Destination $relayKeyPrevious -Force
Copy-Item -LiteralPath $ticketKey -Destination $ticketKeyPrevious -Force
[IO.File]::WriteAllText($relayKey, (New-Key))
[IO.File]::WriteAllText($ticketKey, (New-Key))

Restart-VoiceTask -TaskName 'UT4 Voice Relay' -Port 52020 -ExePath $relayPath
Restart-VoiceTask -TaskName 'UT4 Voice Ticket Service' -Port 8743 -ExePath $ticketPath

Write-Host 'New relay and ticket keys are active. The relay still accepts the previous keys so already-connected and mid-reconnect players are not dropped.' -ForegroundColor Green
Write-Host 'New enrollments (via /enroll) now receive the new keys immediately.'
Write-Host 'Once every player has reconnected at least once (a safe margin is 24-48 hours), run:'
Write-Host '  Rotate-VoiceServerKeys.ps1 -Finalize'
Write-Host 'to stop accepting the previous keys and complete the rotation.'
