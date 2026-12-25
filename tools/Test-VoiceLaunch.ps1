$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'Start-UT4Voice.ps1')
$script:GamePath = 'C:\Fixture\UE4-Win64-Shipping.exe'
$script:launches = @()
$script:updates = @()
$script:events = @()
$script:declineUpdate = $false
function Test-Path { return $true }
function Test-UT4GameRunning { return $false }
function Test-SavedVoiceAccount([string]$Directory) { return $true }
function Add-Content { }
function Install-LatestRelease([string]$InstalledDirectory, [string]$Executable) {
	$script:events += 'update'
	$script:updates += [pscustomobject]@{ Directory = $InstalledDirectory; Executable = $Executable }
	if ($script:declineUpdate) { throw 'USER_DECLINED_UPDATE_REVERTED' }
}
function Start-Process {
	param([string]$FilePath, [string[]]$ArgumentList, [string]$WindowStyle)
	$script:events += 'start'
	$script:launches += [pscustomobject]@{ FilePath = $FilePath; Arguments = $ArgumentList }
}
Start-VoiceClient
if (($events -join ',') -cne 'update,start,start' -or
	$updates.Count -ne 1 -or $updates[0].Directory -ne $PSScriptRoot -or
	$updates[0].Executable -ne $GamePath -or $launches.Count -ne 2 -or
	[IO.Path]::GetFileName($launches[0].FilePath) -ne 'voice_login.exe' -or
	$launches[0].Arguments[0] -ne '--launch-game-ready' -or
	$launches[0].Arguments[1] -ne ('"' + $GamePath + '"') -or
	$launches[1].Arguments -notmatch '-Overlay') {
	throw 'The voice client did not check for updates and start the game helper and overlay as expected.'
}
Write-Output 'PASS: update check precedes the voice helper and overlay.'
$script:launches = @()
$script:events = @()
$script:declineUpdate = $true
Start-VoiceClient
if (($events -join ',') -cne 'update,start' -or $updates.Count -ne 2 -or
	$launches.Count -ne 1 -or $launches[0].FilePath -ne $GamePath) {
	throw 'Declining an update after restoration did not start only the game.'
}
Write-Output 'PASS: declining an update after restoration starts only the game.'
