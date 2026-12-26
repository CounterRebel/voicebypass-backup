[CmdletBinding()]
param(
	[string]$DataDirectory = (Join-Path $env:ProgramData 'UT4VoiceServer'),

	[string[]]$TaskNames = @('UT4 Voice Relay', 'UT4 Voice Ticket Service', 'UT4 Voice Ticket Service TLS Proxy'),

	[string[]]$ProcessNames = @('relay_server', 'ticket_service', 'caddy'),

	[string[]]$LogFiles = @('relay.log', 'relay-error.log', 'ticket_service.log', 'ticket_service-error.log', 'caddy-output.log', 'caddy.log')
)

$ErrorActionPreference = 'Stop'

# Each service keeps its own log file open for as long as it runs (Start-Process
# -RedirectStandardOutput/-RedirectStandardError in Start-VoiceServer.ps1).
# Truncating a log while its owning process still holds the handle can throw a
# sharing violation, or succeed in a way that silently and permanently breaks
# further logging for that process. The only reliable way to clear the logs is
# to stop every service, wait for their processes to actually exit, clear the
# files, then restart all three tasks.
foreach ($task in $TaskNames) {
	Stop-ScheduledTask -TaskName $task -ErrorAction SilentlyContinue
}

# Stopping the scheduled task only terminates the wrapper script's own process
# (Start-VoiceServer.ps1 -Mode ...). It does not reliably terminate the actual
# relay_server.exe/ticket_service.exe/caddy.exe children launched from it with
# -Wait, because each child gets its own handle to its log file and keeps
# writing (and keeps it locked) even after the wrapper is gone. Kill them
# directly and wait for the handles to actually be released.
$deadline = (Get-Date).AddSeconds(30)
while ((Get-Date) -lt $deadline) {
	$procs = Get-Process -Name $ProcessNames -ErrorAction SilentlyContinue
	if (-not $procs) { break }
	$procs | Stop-Process -Force -ErrorAction SilentlyContinue
	Start-Sleep -Milliseconds 200
}

try {
	foreach ($name in $LogFiles) {
		$path = Join-Path $DataDirectory $name
		if (Test-Path -LiteralPath $path) {
			Clear-Content -LiteralPath $path -Force
		}
	}
} finally {
	foreach ($task in $TaskNames) {
		Start-ScheduledTask -TaskName $task
	}
}
