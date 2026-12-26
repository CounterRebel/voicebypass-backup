[CmdletBinding()]
param(
	[Parameter(Mandatory = $true)]
	[string]$LogPath,

	[Parameter(Mandatory = $true)]
	[string]$TaskName,

	# Name of the relay process (without .exe), used as a fallback kill target.
	[string]$ProcessName = 'relay_server'
)

$ErrorActionPreference = 'Stop'

# The relay process keeps its log file open for the entire time it runs, and
# PowerShell's own file-redirection handle for it is not reliably shareable:
# truncating or renaming the file while the relay is still writing to it can
# throw a sharing violation, or succeed in a way that silently and
# permanently breaks further logging for that process. The only reliable way
# to clear the log is to stop the relay first (releasing the handle), clear
# the file, then start it again. This causes a brief voice outage -- normally
# a few seconds -- every rotation.
Stop-ScheduledTask -TaskName $TaskName -ErrorAction SilentlyContinue

# Stopping the scheduled task only terminates the wrapper script's own
# process (Start-Relay.ps1). It does not reliably terminate relay_server.exe,
# which is launched from that script via '&' with its output redirected
# straight to the log file: the child gets its own handle to the file, so it
# keeps writing (and keeps the file locked) even after the wrapper is gone.
# Kill it directly and wait for the handle to actually be released.
$deadline = (Get-Date).AddSeconds(30)
while ((Get-Date) -lt $deadline) {
	$procs = Get-Process -Name $ProcessName -ErrorAction SilentlyContinue
	if (-not $procs) { break }
	$procs | Stop-Process -Force -ErrorAction SilentlyContinue
	Start-Sleep -Milliseconds 200
}

try {
	if (Test-Path -LiteralPath $LogPath) {
		Clear-Content -LiteralPath $LogPath -Force
	}
} finally {
	Start-ScheduledTask -TaskName $TaskName
}
