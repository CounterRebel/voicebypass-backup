$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$tokens = $null
$errors = $null
$source = Join-Path $PSScriptRoot 'Get-UT4RosterSnapshot.ps1'
$ast = [System.Management.Automation.Language.Parser]::ParseFile($source, [ref]$tokens, [ref]$errors)
if ($errors.Count -ne 0) { throw 'Roster diagnostic has syntax errors.' }
foreach ($name in @('Read-Pointer', 'Read-ConnectionEndpoint', 'Compare-NetworkLoad', 'Get-ObserverRoom', 'Read-Roster')) {
	$function = $ast.Find({ param($node) $node -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $node.Name -eq $name }, $true)
	if ($null -eq $function) { throw "Missing diagnostic function: $name" }
	Invoke-Expression $function.Extent.Text
}

$CompareGameLog = ''
$modules = @{
	'UE4-Engine-Win64-Shipping.dll' = [long]0x1000000
	'UE4-OnlineSubsystemMcp-Win64-Shipping.dll' = [long]0x2000000
}
$reader = [pscustomobject]@{ memory = @{} }
$reader | Add-Member ScriptMethod Read {
	param([long]$address, [int]$length)
	[byte[]]$bytes = [byte[]]::new($length)
	for ($i = 0; $i -lt $length; $i++) {
		$key = [long]($address + $i)
		if (-not $this.memory.ContainsKey($key)) { throw "Unreadable fixture address $key" }
		$bytes[$i] = $this.memory[$key]
	}
	return ,$bytes
}
function Write-Bytes([long]$address, [byte[]]$bytes) {
	for ($i = 0; $i -lt $bytes.Length; $i++) { $reader.memory[[long]($address + $i)] = $bytes[$i] }
}
function Write-Pointer([long]$address, [long]$value) { Write-Bytes $address ([BitConverter]::GetBytes($value)) }
function Set-Fixture {
	$reader.memory.Clear()
	$world = [long]0x3000000
	$state = [long]0x3100000
	$data = [long]0x3200000
	$driver = [long]0x3700000
	$connection = [long]0x3800000
	Write-Pointer ($modules['UE4-Engine-Win64-Shipping.dll'] + 0x19FFA08) $world
	Write-Pointer ($world + 0x38) $driver
	Write-Pointer ($driver + 0x70) $connection
	Write-Pointer ($connection + 0x58) $driver
	Write-Bytes ($connection + 0x124) ([BitConverter]::GetBytes([int]3))
	# Endpoint memory is read whenever the connection is open (not only when
	# comparing against a game log), so every fixture needs valid host/port
	# bytes, matching the dedicated network-load comparison test below.
	$hostText = 'example.test' + [char]0
	Write-Pointer ($connection + 0xB0) 0x3900000
	Write-Bytes ($connection + 0xB8) ([BitConverter]::GetBytes([int]$hostText.Length))
	Write-Bytes ($connection + 0xBC) ([BitConverter]::GetBytes([int]$hostText.Length))
	Write-Bytes ($connection + 0xC0) ([BitConverter]::GetBytes([int]7777))
	Write-Bytes 0x3900000 ([Text.Encoding]::Unicode.GetBytes($hostText))
	Write-Pointer ($world + 0xF8) $state
	Write-Pointer ($state + 0x3A0) $data
	Write-Bytes ($state + 0x3A8) ([BitConverter]::GetBytes([int]3))
	Write-Bytes ($state + 0x3AC) ([BitConverter]::GetBytes([int]3))
	for ($i = 0; $i -lt 3; $i++) {
		$player = [long](0x3300000 + $i * 0x1000)
		$team = [long](0x3400000 + $i * 0x1000)
		$id = [long](0x3500000 + $i * 0x1000)
		$text = [long](0x3600000 + $i * 0x1000)
		Write-Pointer ($data + $i * 8) $player
		Write-Pointer ($player + 0x440) $team
		Write-Bytes ($team + 0x390) ([byte[]]@($i % 2))
		Write-Bytes ($player + 0x3B4) ([byte[]]@(0))
		Write-Pointer ($player + 0x3E8) $id
		Write-Pointer $id ($modules['UE4-OnlineSubsystemMcp-Win64-Shipping.dll'] + 0x1E6938)
		Write-Pointer ($id + 0x18) $text
		Write-Bytes ($id + 0x20) ([BitConverter]::GetBytes([int]33))
		Write-Bytes ($id + 0x24) ([BitConverter]::GetBytes([int]33))
		$account = ('{0:x32}' -f ($i + 1)) + [char]0
		Write-Bytes $text ([Text.Encoding]::Unicode.GetBytes($account))
	}
	Write-Bytes (0x3302000 + 0x3B4) ([byte[]]@(4))
	Write-Pointer (0x3302000 + 0x3E8) 0
}
function Expect-Error([string]$message) {
	try { $null = Read-Roster } catch {
		if ($_.Exception.Message -eq $message) { return }
		throw
	}
	throw "Expected error: $message"
}

Set-Fixture
$result = Read-Roster
if ($result.players.Count -ne 2 -or $result.bots.Count -ne 1 -or
	$result.players[0].team -ne 0 -or $result.players[1].team -ne 1 -or $result.bots[0].team -ne 0) {
	throw 'Human and bot roster entries were not classified correctly.'
}
Write-Output 'PASS: human team identities and bot classification.'

if ($result.connectionState -ne 'open') { throw 'Open connection was not identified.' }
Set-Fixture
Write-Bytes (0x3800000 + 0x124) ([BitConverter]::GetBytes([int]0))
if ((Read-Roster).connectionState -ne 'invalid') { throw 'Invalid connection was not identified.' }
Set-Fixture
Write-Bytes (0x3800000 + 0x124) ([BitConverter]::GetBytes([int]1))
if ((Read-Roster).connectionState -ne 'closed') { throw 'Closed connection was not identified.' }
Set-Fixture
Write-Bytes (0x3800000 + 0x124) ([BitConverter]::GetBytes([int]2))
if ((Read-Roster).connectionState -ne 'pending') { throw 'Pending connection was not identified.' }
Set-Fixture
Write-Pointer (0x3700000 + 0x70) 0
if ((Read-Roster).connectionState -ne 'none') { throw 'Missing connection was not identified.' }
Set-Fixture
Write-Pointer (0x3000000 + 0x38) 0
if ((Read-Roster).connectionState -ne 'none') { throw 'Missing network driver was not identified.' }
Set-Fixture
Write-Pointer (0x3800000 + 0x58) 0
Expect-Error 'Inconsistent server connection.'
Set-Fixture
Write-Bytes (0x3800000 + 0x124) ([BitConverter]::GetBytes([int]4))
Expect-Error 'Invalid server connection state.'
Write-Output 'PASS: connection states and inconsistent data.'

Set-Fixture
$CompareGameLog = 'synthetic'
$hostText = 'example.test' + [char]0
Write-Pointer (0x3800000 + 0xB0) 0x3900000
Write-Bytes (0x3800000 + 0xB8) ([BitConverter]::GetBytes([int]$hostText.Length))
Write-Bytes (0x3800000 + 0xBC) ([BitConverter]::GetBytes([int]$hostText.Length))
Write-Bytes (0x3800000 + 0xC0) ([BitConverter]::GetBytes([int]7777))
Write-Bytes 0x3900000 ([Text.Encoding]::Unicode.GetBytes($hostText))
$endpoint = (Read-Roster).endpoint
if ((Compare-NetworkLoad $endpoint @('LogLoad: LoadMap: EXAMPLE.test:7777//Game/Map', 'LogLoad: LoadMap: /Game/Map')) -ne 'match') { throw 'Matching network endpoint was not recognized.' }
if ((Compare-NetworkLoad $endpoint @('LogLoad: LoadMap: example.test:7777//Game/Map', 'LogLoad: LoadMap: example.test:7778//Game/Other')) -ne 'mismatch') { throw 'Latest network endpoint mismatch was not recognized.' }
if ((Compare-NetworkLoad $endpoint @('LogLoad: LoadMap: example.test:07777//Game/Map')) -ne 'mismatch') { throw 'Different encoded room was treated as a match.' }
foreach ($ending in @('LogLoad: LoadMap: /Game/Other', 'LogLoad: LoadMap: /Game/Map?closed', 'LogLoad: LoadMap: malformed', 'LogLoad: LoadMap: example.test:0//Game/Map', 'LogLoad: LoadMap: example.test:65536//Game/Map')) {
	if ((Compare-NetworkLoad $endpoint @('LogLoad: LoadMap: example.test:7777//Game/Map', $ending)) -ne 'unavailable') { throw 'Stale or invalid network load was retained.' }
}
if ((Compare-NetworkLoad $endpoint @('LogLoad: LoadMap: /Game/Map')) -ne 'unavailable') { throw 'Missing network load was not recognized.' }
if ((Compare-NetworkLoad $null @('LogLoad: LoadMap: example.test:7777//Game/Map')) -ne 'unavailable') { throw 'Missing connection was not recognized.' }
Write-Bytes (0x3800000 + 0xC0) ([BitConverter]::GetBytes([int]0))
Expect-Error 'Invalid connection URL endpoint.'
Write-Bytes (0x3800000 + 0xC0) ([BitConverter]::GetBytes([int]7777))
Write-Bytes (0x3900000 + ($hostText.Length - 1) * 2) ([byte[]]@(1, 0))
Expect-Error 'Invalid connection URL host terminator.'
$CompareGameLog = ''
Write-Output 'PASS: private connection and network-load comparison.'

Set-Fixture
$observerRoom = Get-ObserverRoom (Read-Roster).endpoint
$expectedRoom = 'M' + (([Text.Encoding]::ASCII.GetBytes('example.test:7777') | ForEach-Object { '{0:x2}' -f $_ }) -join '')
if ($observerRoom -cne $expectedRoom) { throw 'Observer room did not match stub_sdk/match_room.h''s derivation.' }
if ($null -ne (Get-ObserverRoom $null)) { throw 'A missing endpoint produced an observer room.' }
if ($null -ne (Get-ObserverRoom ([pscustomobject]@{ host = ('a' * 26); port = 7777 }))) { throw 'An oversized endpoint produced an observer room.' }
Write-Output 'PASS: observer room derivation matches the game-side algorithm.'

Set-Fixture
Write-Pointer (0x3302000 + 0x3E8) 0x3502000
$result = Read-Roster
if ($result.players.Count -ne 2 -or $result.bots.Count -ne 1) { throw 'A bot with an identity was treated as a human.' }
Write-Output 'PASS: a bot with an identity remains a bot.'

Set-Fixture
Write-Bytes (0x3302000 + 0x3B4) ([byte[]]@(0))
Expect-Error 'A team player has no account identity object.'
Write-Output 'PASS: an unidentified non-bot is rejected.'

Set-Fixture
Write-Pointer 0x3501000 0
Expect-Error 'A team player has an unsupported account identity type.'
Write-Output 'PASS: an unsupported identity type is rejected.'

Set-Fixture
Write-Bytes 0x3601000 ([Text.Encoding]::Unicode.GetBytes(('0' * 31 + '1') + [char]0))
Expect-Error 'Invalid or duplicate account identity in roster.'
Write-Output 'PASS: duplicate human identities are rejected.'

Set-Fixture
Write-Bytes 0x3601000 ([Text.Encoding]::Unicode.GetBytes(('0' * 31 + 'z') + [char]0))
Expect-Error 'Invalid or duplicate account identity in roster.'
Write-Output 'PASS: malformed human identities are rejected.'

Set-Fixture
Write-Bytes (0x3302000 + 0x3B4) ([byte[]]@(0))
Write-Pointer (0x3302000 + 0x3E8) 0x3502000
$result = Read-Roster
if ($result.players.Count -ne 3 -or $result.bots.Count -ne 0) { throw 'A human replacing a bot was not included.' }
Write-Output 'PASS: human replacements are included.'
