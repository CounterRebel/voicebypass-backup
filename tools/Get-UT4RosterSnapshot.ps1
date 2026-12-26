[CmdletBinding()]
param(
	[Parameter(Mandatory = $true)]
	[ValidateRange(1, 2147483647)]
	[int]$ProcessId,

	[switch]$IncludeAccountIds,
	[string]$CompareGameLog
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

if (-not [Environment]::Is64BitProcess) {
	throw 'The roster probe requires 64-bit PowerShell.'
}

if (-not ('UT4RosterProcessReader' -as [type])) {
	Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;

public sealed class UT4RosterProcessReader : IDisposable {
	[DllImport("kernel32.dll", SetLastError = true)]
	private static extern IntPtr OpenProcess(uint access, bool inheritHandle, int processId);
	[DllImport("kernel32.dll", SetLastError = true)]
	private static extern bool ReadProcessMemory(IntPtr process, IntPtr address, byte[] buffer, UIntPtr length, out UIntPtr read);
	[DllImport("kernel32.dll", SetLastError = true)]
	private static extern bool CloseHandle(IntPtr handle);
	private IntPtr handle;

	public UT4RosterProcessReader(int processId) {
		handle = OpenProcess(0x410, false, processId);
		if (handle == IntPtr.Zero) throw new Win32Exception(Marshal.GetLastWin32Error(), "Cannot open game process for reading");
	}
	public byte[] Read(long address, int length) {
		if (address <= 0 || length <= 0) throw new ArgumentOutOfRangeException("address");
		var bytes = new byte[length];
		UIntPtr read;
		if (!ReadProcessMemory(handle, new IntPtr(address), bytes, (UIntPtr)(uint)length, out read) || read.ToUInt64() != (ulong)length)
			throw new Win32Exception(Marshal.GetLastWin32Error(), "Cannot read complete game state");
		return bytes;
	}
	public void Dispose() {
		if (handle != IntPtr.Zero) { CloseHandle(handle); handle = IntPtr.Zero; }
	}
}
'@
}

$expectedModules = @{
	'UE4-Engine-Win64-Shipping.dll' = 'C6A93784426F9FF6DA821531326ADF80AB9DC0EC91BA8F8B6561B061115EBF29'
	'UE4-UnrealTournament-Win64-Shipping.dll' = 'A775DE34B347437DB7A5913A2FF35863DF7838F7C596B3B51DE35271EF056485'
	'UE4-OnlineSubsystemMcp-Win64-Shipping.dll' = '4BF8A063CC4C2FF7E68F87EBD2B30083523F5295E0989869B9CF955029F40585'
}
$process = Get-Process -Id $ProcessId
if ($process.ProcessName -ne 'UE4-Win64-Shipping') {
	throw 'The specified process is not the supported UT4 client.'
}
$modules = @{}
foreach ($module in $process.Modules) {
	if ($expectedModules.ContainsKey($module.ModuleName)) {
		if ($modules.ContainsKey($module.ModuleName)) { throw 'Duplicate game module detected.' }
		if ((Get-FileHash -LiteralPath $module.FileName -Algorithm SHA256).Hash -ne $expectedModules[$module.ModuleName]) {
			throw "Unsupported game module: $($module.ModuleName)."
		}
		$modules[$module.ModuleName] = $module.BaseAddress.ToInt64()
	}
}
if ($modules.Count -ne $expectedModules.Count) { throw 'Required game modules are not loaded.' }

$reader = [UT4RosterProcessReader]::new($ProcessId)
function Read-Pointer([long]$Address) {
	return [BitConverter]::ToInt64($reader.Read($Address, 8), 0)
}
function Read-ConnectionEndpoint([long]$Connection) {
	$text = $reader.Read($Connection + 0xB0, 16)
	$address = [BitConverter]::ToInt64($text, 0)
	$length = [BitConverter]::ToInt32($text, 8)
	$capacity = [BitConverter]::ToInt32($text, 12)
	if ($length -lt 2 -or $length -gt 256 -or $capacity -lt $length -or $capacity -gt 1024) {
		throw 'Invalid connection URL host length.'
	}
	$raw = $reader.Read($address, $length * 2)
	if ($raw[-1] -ne 0 -or $raw[-2] -ne 0) { throw 'Invalid connection URL host terminator.' }
	$hostText = [Text.Encoding]::Unicode.GetString($raw, 0, ($length - 1) * 2)
	$port = [BitConverter]::ToInt32($reader.Read($Connection + 0xC0, 4), 0)
	if ($hostText -cnotmatch '^[A-Za-z0-9.-]+$' -or $port -lt 1 -or $port -gt 65535) {
		throw 'Invalid connection URL endpoint.'
	}
	return [pscustomobject]@{ host = $hostText.ToLowerInvariant(); port = $port }
}
function Compare-NetworkLoad($Endpoint, [string[]]$Lines) {
	if ($null -eq $Endpoint) { return 'unavailable' }
	$trackedEndpoint = $null
	$trackedMap = ''
	$marker = 'LogLoad: LoadMap: '
	foreach ($line in $Lines) {
		$begin = $line.IndexOf($marker, [StringComparison]::Ordinal)
		if ($begin -lt 0) { continue }
		$url = $line.Substring($begin + $marker.Length)
		$start = $url.IndexOf('/Game/', [StringComparison]::Ordinal)
		if ($start -lt 0) { $trackedEndpoint = $null; $trackedMap = ''; continue }
		$end = $url.IndexOfAny([char[]]"?`r`n ", $start)
		if ($end -lt 0) { $end = $url.Length }
		$map = $url.Substring($start, $end - $start)
		if ($start -eq 0) {
			if ($map -cne $trackedMap -or $url.Contains('?closed')) { $trackedEndpoint = $null }
		} else {
			$trackedEndpoint = $null
			if ($url[$start - 1] -eq '/') {
				$candidate = $url.Substring(0, $start - 1)
				if ($candidate.Length -le 30 -and $candidate -cmatch '^([A-Za-z0-9.-]+):([0-9]+)$') {
					$port = [uint64]0
					if ([uint64]::TryParse($Matches[2], [ref]$port) -and $port -ge 1 -and $port -le 65535) {
						$trackedEndpoint = $candidate.ToLowerInvariant()
					}
				}
			}
		}
		$trackedMap = $map
	}
	if ($null -eq $trackedEndpoint) { return 'unavailable' }
	if ($trackedEndpoint -ceq ($Endpoint.host.ToLowerInvariant() + ':' + $Endpoint.port)) { return 'match' }
	return 'mismatch'
}
function Get-ObserverRoom($Endpoint) {
	# Mirrors stub_sdk/match_room.h's room derivation exactly: "M" followed by
	# the lowercase host:port endpoint, hex-encoded one byte at a time. Using
	# the same algorithm against the same live connection endpoint is what
	# lets an observer report to the identical relay room a real player's
	# game-side Vivox stub already joins -- nothing here is independently
	# invented, it is a second reader of the one piece of ground truth
	# (the current server connection) that both paths already observe.
	if ($null -eq $Endpoint) { return $null }
	$text = $Endpoint.host.ToLowerInvariant() + ':' + $Endpoint.port
	if ($text.Length -lt 1 -or $text.Length -gt 30) { return $null }
	$builder = [Text.StringBuilder]::new()
	[void]$builder.Append('M')
	foreach ($byte in [Text.Encoding]::ASCII.GetBytes($text)) {
		[void]$builder.AppendFormat('{0:x2}', $byte)
	}
	return $builder.ToString()
}
function Read-Roster {
	$engine = $modules['UE4-Engine-Win64-Shipping.dll']
	$mcp = $modules['UE4-OnlineSubsystemMcp-Win64-Shipping.dll']
	$world = Read-Pointer ($engine + 0x19FFA08)
	if ($world -eq 0) { throw 'No game world is available.' }
	$driver = Read-Pointer ($world + 0x38)
	$connection = [long]0
	$connectionState = 'none'
	$endpoint = $null
	if ($driver -ne 0) {
		$connection = Read-Pointer ($driver + 0x70)
		if ($connection -ne 0) {
			if ((Read-Pointer ($connection + 0x58)) -ne $driver) { throw 'Inconsistent server connection.' }
			$connectionCode = [BitConverter]::ToInt32($reader.Read($connection + 0x124, 4), 0)
			if ($connectionCode -lt 0 -or $connectionCode -gt 3) { throw 'Invalid server connection state.' }
			$connectionState = @('invalid', 'closed', 'pending', 'open')[$connectionCode]
			if ($connectionState -eq 'open') { $endpoint = Read-ConnectionEndpoint $connection }
		}
	}
	$state = Read-Pointer ($world + 0xF8)
	if ($state -eq 0) { throw 'No game state is available.' }
	$array = $reader.Read($state + 0x3A0, 16)
	$data = [BitConverter]::ToInt64($array, 0)
	$count = [BitConverter]::ToInt32($array, 8)
	$capacity = [BitConverter]::ToInt32($array, 12)
	if ($count -lt 0 -or $count -gt 128 -or $capacity -lt $count -or $capacity -gt 1024) {
		throw 'Invalid or changing game roster.'
	}
	$players = @()
	$bots = @()
	$seen = @{}
	if ($count -gt 0) {
		$entries = $reader.Read($data, $count * 8)
		for ($i = 0; $i -lt $count; $i++) {
			$player = [BitConverter]::ToInt64($entries, $i * 8)
			if ($player -eq 0) { throw 'Invalid player state in roster.' }
			$teamObject = Read-Pointer ($player + 0x440)
			if ($teamObject -eq 0) { continue }
			$team = $reader.Read($teamObject + 0x390, 1)[0]
			if ($team -ne 0 -and $team -ne 1) { continue }
			# This bit is set by APlayerState::PostInitializeComponents in the supported engine build.
			if (($reader.Read($player + 0x3B4, 1)[0] -band 4) -ne 0) {
				$bots += [pscustomobject]@{ player = $player; team = [int]$team }
				continue
			}
			$idObject = Read-Pointer ($player + 0x3E8)
			if ($idObject -eq 0) {
				throw 'A team player has no account identity object.'
			}
			if ((Read-Pointer $idObject) -ne ($mcp + 0x1E6938)) {
				throw 'A team player has an unsupported account identity type.'
			}
			$text = $reader.Read($idObject + 0x18, 16)
			$address = [BitConverter]::ToInt64($text, 0)
			$length = [BitConverter]::ToInt32($text, 8)
			$max = [BitConverter]::ToInt32($text, 12)
			if ($length -ne 33 -or $max -lt $length -or $max -gt 256) { throw 'Invalid account identity length.' }
			$raw = $reader.Read($address, $length * 2)
			if ($raw[64] -ne 0 -or $raw[65] -ne 0) { throw 'Invalid account identity terminator.' }
			$account = [Text.Encoding]::Unicode.GetString($raw, 0, 64).ToLowerInvariant()
			if ($account -cnotmatch '^[0-9a-f]{32}$' -or $seen.ContainsKey($account)) {
				throw 'Invalid or duplicate account identity in roster.'
			}
			$seen[$account] = $true
			$players += [pscustomobject]@{ accountId = $account; team = [int]$team }
		}
	}
	return [pscustomobject]@{
		world = $world
		state = $state
		driver = $driver
		connection = $connection
		connectionState = $connectionState
		endpoint = $endpoint
		rosterData = $data
		rosterCount = $count
		players = @($players | Sort-Object accountId)
		bots = @($bots | Sort-Object player)
	}
}
try {
	$first = Read-Roster
	$second = Read-Roster
	if (($first | ConvertTo-Json -Depth 4 -Compress) -cne ($second | ConvertTo-Json -Depth 4 -Compress)) {
		throw 'Roster changed during sampling; retry the snapshot.'
	}
	$red = @($second.players | Where-Object team -eq 0).Count
	$blue = @($second.players | Where-Object team -eq 1).Count
	$result = [ordered]@{
		diagnosticOnly = $true
		observedAtUtc = [DateTime]::UtcNow.ToString('o')
		serverConnection = $second.connectionState
		red = $red
		blue = $blue
		teamBots = @($second.bots).Count
		otherRosterEntries = $second.rosterCount - $red - $blue
	}
	if ($CompareGameLog) {
		$lines = @(Get-Content -LiteralPath $CompareGameLog -ErrorAction Stop)
		$result.lastNetworkLoadComparison = Compare-NetworkLoad $second.endpoint $lines
	}
	if ($IncludeAccountIds) {
		$result.players = @($second.players)
		$result.room = Get-ObserverRoom $second.endpoint
	}
	[pscustomobject]$result | ConvertTo-Json -Depth 4 -Compress
} finally {
	$reader.Dispose()
}
