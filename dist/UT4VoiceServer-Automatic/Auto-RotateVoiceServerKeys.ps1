#Requires -RunAsAdministrator
[CmdletBinding()]
param(
	[ValidateRange(1, 3650)]
	[int]$RotationIntervalDays = 30,

	[ValidateRange(1, 720)]
	[int]$GracePeriodHours = 48
)

$ErrorActionPreference = 'Stop'
$root = Join-Path $env:ProgramFiles 'UT4VoiceServer'
$data = Join-Path $env:ProgramData 'UT4VoiceServer'
$rotateScript = Join-Path $root 'Rotate-VoiceServerKeys.ps1'
$relayKey = Join-Path $data 'relay-key.txt'
$ticketKey = Join-Path $data 'ticket-key.txt'
$relayKeyPrevious = Join-Path $data 'relay-key-previous.txt'
$ticketKeyPrevious = Join-Path $data 'ticket-key-previous.txt'
$rotationMarker = Join-Path $data 'key-rotation-started.txt'
$now = [DateTime]::UtcNow

if (-not (Test-Path -LiteralPath $rotateScript)) {
	throw "Key rotation script not found: $rotateScript"
}
if (-not (Test-Path -LiteralPath $relayKey) -or -not (Test-Path -LiteralPath $ticketKey)) {
	throw "Credential files not found under $data. Install the voice server first."
}

$previousKeysExist = (Test-Path -LiteralPath $relayKeyPrevious) -or (Test-Path -LiteralPath $ticketKeyPrevious)
if ($previousKeysExist) {
	if (-not (Test-Path -LiteralPath $rotationMarker)) {
		[IO.File]::WriteAllText($rotationMarker, $now.ToString('O'), [Text.Encoding]::ASCII)
		Write-Host "Existing rotation detected. Automatic finalization will occur after $GracePeriodHours hours."
		return
	}

	$started = [DateTime]::MinValue
	if (-not [DateTime]::TryParseExact(
		([IO.File]::ReadAllText($rotationMarker)).Trim(),
		'O',
		[Globalization.CultureInfo]::InvariantCulture,
		[Globalization.DateTimeStyles]::RoundtripKind,
		[ref]$started)) {
		throw "Invalid automatic rotation marker: $rotationMarker"
	}

	if ($now -lt $started.ToUniversalTime().AddHours($GracePeriodHours)) {
		Write-Host 'A key rotation is in its compatibility grace period; nothing to do.'
		return
	}

	& $rotateScript -Finalize
	Remove-Item -LiteralPath $rotationMarker -Force -ErrorAction SilentlyContinue
	Write-Host 'Automatic key rotation finalized.' -ForegroundColor Green
	return
}

Remove-Item -LiteralPath $rotationMarker -Force -ErrorAction SilentlyContinue
$keyFiles = Get-Item -LiteralPath $relayKey,$ticketKey
$lastRotation = ($keyFiles | Measure-Object -Property LastWriteTimeUtc -Maximum).Maximum
if ($now -lt $lastRotation.AddDays($RotationIntervalDays)) {
	Write-Host 'Keys are not due for rotation; nothing to do.'
	return
}

& $rotateScript
[IO.File]::WriteAllText($rotationMarker, $now.ToString('O'), [Text.Encoding]::ASCII)
Write-Host "Automatic key rotation started. Previous keys remain valid for $GracePeriodHours hours." -ForegroundColor Green
