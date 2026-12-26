[CmdletBinding()]
param(
	[Parameter(Mandatory = $true)]
	[string]$LogPath
)

$ErrorActionPreference = 'Stop'

if (Test-Path -LiteralPath $LogPath) {
	Clear-Content -LiteralPath $LogPath -Force
}
