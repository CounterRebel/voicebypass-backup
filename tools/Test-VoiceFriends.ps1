$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'Start-UT4Voice.ps1')
$script:calls = @()
$script:friends = '[{"accountId":"11111111111111111111111111111111","status":"ACCEPTED","direction":"INBOUND"},{"accountId":"22222222222222222222222222222222","status":"PENDING","direction":"OUTBOUND"}]'
$script:accounts = '[{"id":"11111111111111111111111111111111","displayName":"Alice"},{"id":"22222222222222222222222222222222","displayName":"Zo\u00eb"}]'
$script:matchResponse = '[{"id":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa","serverName":"Fixture Match","serverAddress":"203.0.113.8","serverPort":7777,"openPublicPlayers":2,"openPrivatePlayers":0,"allowJoinInProgress":true,"attributes":{"UT_SERVERTRUSTLEVEL_i":1},"publicPlayers":["11111111111111111111111111111111"],"privatePlayers":["22222222222222222222222222222222"]}]'
$script:failCleanup = $false
function Invoke-FriendsRequest([string]$Method, [string]$Path, [string]$Authorization, [string]$Body) {
 $script:calls += [pscustomobject]@{ Method = $Method; Path = $Path; Auth = $Authorization; Body = $Body }
 if ($Method -eq 'POST') { return '{"access_token":"fixture-token","account_id":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"}' }
 if ($Method -eq 'DELETE') { if ($script:failCleanup) { throw 'cleanup failed' }; return '' }
 if ($Path -like '/friends/*') { return $script:friends }
 if ($Path -like '/account/api/public/account?*') { return $script:accounts }
 if ($Path -ceq '/ut/api/matchmaking/session/matchMakingRequest') { return $script:matchResponse }
 throw 'Unexpected request.'
}
function Assert-True([bool]$Value, [string]$Message) { if (-not $Value) { throw $Message }; Write-Output "PASS: $Message" }
function Assert-Rejected([scriptblock]$Action, [string]$Message) { $failed = $false; try { $null = & $Action } catch { $failed = $true }; Assert-True $failed $Message }
Add-Type -AssemblyName System.Security
$credentialFile = Join-Path ([IO.Path]::GetTempPath()) ('voice-friends-test-' + [guid]::NewGuid().ToString('N'))
try {
 $fixture = [Text.Encoding]::UTF8.GetBytes("synthetic-$([char]0xeb)")
 $encrypted = [Security.Cryptography.ProtectedData]::Protect($fixture, $null, [Security.Cryptography.DataProtectionScope]::CurrentUser)
 [IO.File]::WriteAllBytes($credentialFile, $encrypted)
 Assert-True ((Read-FriendsCredential $credentialFile) -ceq "synthetic-$([char]0xeb)") 'synthetic DPAPI credential is decoded as UTF-8'
 [IO.File]::WriteAllText($credentialFile, 'not DPAPI')
 Assert-Rejected { Read-FriendsCredential $credentialFile } 'corrupt credential is rejected'
} finally { if (Test-Path -LiteralPath $credentialFile) { Remove-Item -LiteralPath $credentialFile -Force } }
$result = Get-VoiceFriends 'user+name' 'p&ss'
Assert-True ($result.Friends.Count -eq 2 -and $result.Friends[0].Id -ceq '11111111111111111111111111111111' -and $result.Friends[0].Name -ceq 'Alice' -and $result.Friends[0].Status -ceq 'Friend' -and $result.Friends[1].Id -ceq '22222222222222222222222222222222' -and $result.Friends[1].Name -ceq "Zo$([char]0xeb)" -and $result.Friends[1].Status -ceq 'Outgoing request') 'friend IDs, names, and pending relationships are decoded and displayed'
Assert-True ($calls.Count -eq 4 -and $calls[0].Body -ceq 'grant_type=password&username=user%2Bname&password=p%26ss' -and $calls[1].Path -ceq '/friends/api/public/friends/aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa?includePending=true' -and $calls[2].Path -ceq '/account/api/public/account?accountId=11111111111111111111111111111111&accountId=22222222222222222222222222222222' -and $calls[3].Method -ceq 'DELETE') 'login, lookup, and temporary-session cleanup use expected requests'
$script:calls = @()
$matchPresence = Get-VoiceMatchPresence @('11111111111111111111111111111111', '22222222222222222222222222222222', '33333333333333333333333333333333')
Assert-True ($matchPresence.Count -eq 2 -and $matchPresence['11111111111111111111111111111111'].Id -ceq 'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa' -and $matchPresence['11111111111111111111111111111111'].Address -ceq '203.0.113.8' -and $matchPresence['11111111111111111111111111111111'].Port -eq 7777 -and -not $matchPresence['11111111111111111111111111111111'].IsFull -and $matchPresence['11111111111111111111111111111111'].OpenPublicPlayers -eq 2 -and $matchPresence['11111111111111111111111111111111'].TrustLevel -eq 1 -and $matchPresence['22222222222222222222222222222222'].AllowJoinInProgress -and $calls.Count -eq 1 -and $calls[0].Path -ceq '/ut/api/matchmaking/session/matchMakingRequest' -and [string]::IsNullOrEmpty($calls[0].Auth)) 'match lookup returns validated session, trust, and connection details for friend join'
$script:matchResponse = '[{"publicPlayers":[],"privatePlayers":[]}]'
$unrelatedMatch = Get-VoiceMatchPresence @('11111111111111111111111111111111')
Assert-True ($unrelatedMatch.Count -eq 0) 'unrelated server listings do not need join metadata'
$script:calls = @()
Assert-Rejected { Invoke-VoiceFriendJoinRequest 'user' 'pass' 'invalid' } 'invalid match session IDs are rejected before network requests'
Assert-True ($calls.Count -eq 0) 'invalid match IDs cause no authentication requests'
Invoke-VoiceFriendJoinRequest 'user' 'pass' 'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa'
Assert-True ($calls.Count -eq 3 -and $calls[0].Method -ceq 'POST' -and $calls[1].Path -ceq '/ut/api/matchmaking/session/aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa/join?accountId=aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa' -and $calls[1].Auth -ceq 'Bearer fixture-token' -and $calls[2].Method -ceq 'DELETE') 'friend join sends the authenticated account and selected match to the master server'
$script:matchResponse = '[{"id":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa","serverAddress":"203.0.113.8","serverPort":7777,"openPublicPlayers":0,"openPrivatePlayers":0,"allowJoinInProgress":true,"publicPlayers":["11111111111111111111111111111111"],"privatePlayers":[]}]'
$fullMatch = Get-VoiceMatchPresence @('11111111111111111111111111111111')
Assert-True ($fullMatch['11111111111111111111111111111111'].IsFull) 'match with no open public or private slots is marked full'
$script:matchResponse = '[{"id":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa","serverAddress":"203.0.113.8","serverPort":7777,"openPublicPlayers":1,"openPrivatePlayers":0,"allowJoinInProgress":true,"publicPlayers":["not-an-id"],"privatePlayers":[]},{"id":"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb","serverAddress":"203.0.113.8","serverPort":7777,"openPublicPlayers":1,"openPrivatePlayers":0,"allowJoinInProgress":true,"publicPlayers":["11111111111111111111111111111111"],"privatePlayers":[]}]'
$partialMatch = Get-VoiceMatchPresence @('11111111111111111111111111111111')
Assert-True ($partialMatch.Count -eq 1 -and $partialMatch.ContainsKey('11111111111111111111111111111111') -and $partialMatch['11111111111111111111111111111111'].Id -ceq 'bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb') 'malformed advertised player IDs are skipped without hiding valid presence'
$script:matchResponse = '[{"id":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa","serverAddress":"203.0.113.8;quit","serverPort":7777,"publicPlayers":["11111111111111111111111111111111"],"privatePlayers":[]}]'
$unsafeMatch = Get-VoiceMatchPresence @('11111111111111111111111111111111')
Assert-True ($unsafeMatch.Count -eq 0) 'unsafe server address is skipped instead of passed to the game console'
$command = Get-VoiceJoinCommand '203.0.113.8' 7777 'ABCDEF11111111111111111111111111'
Assert-True ($command -ceq 'open 203.0.113.8:7777?Friend=abcdef11111111111111111111111111') 'join command includes the selected friend account for hub match placement'
Assert-Rejected { Get-VoiceJoinCommand '203.0.113.8;quit' 7777 '11111111111111111111111111111111' } 'join command rejects an unsafe address'
Assert-Rejected { Get-VoiceJoinCommand '203.0.113.8' 0 '11111111111111111111111111111111' } 'join command rejects an invalid port'
Assert-Rejected { Get-VoiceJoinCommand '203.0.113.8' 7777 '11111111111111111111111111111111?quit' } 'join command rejects an unsafe friend ID'
$script:matchResponse = '[]'
$script:calls = @(); $script:friends = '[]'; $script:accounts = '[]'
$result = Get-VoiceFriends 'u' 'p'
Assert-True ($result.Friends.Count -eq 0 -and $calls.Count -eq 3 -and $calls[2].Method -ceq 'DELETE') 'empty friends list is valid and does not request names'
$script:calls = @(); $script:friends = '[{"accountId":"11111111111111111111111111111111","status":"PENDING","direction":"INBOUND"}]'; $script:accounts = '[{"id":"11111111111111111111111111111111","displayName":"Alice"}]'
$result = Get-VoiceFriends 'u' 'p'
Assert-True ($result.Friends.Count -eq 1 -and $result.Friends[0].Status -ceq 'Incoming request') 'single incoming request is displayed'
$script:friends = '[{"accountId":"not-an-id","status":"ACCEPTED","direction":"INBOUND"},{"accountId":"11111111111111111111111111111111","status":"ACCEPTED","direction":"INBOUND"}]'; $script:accounts = '[{"id":"11111111111111111111111111111111","displayName":"Alice"}]'
$result = Get-VoiceFriends 'u' 'p'
Assert-True ($result.Friends.Count -eq 1 -and $result.Friends[0].Name -ceq 'Alice') 'malformed friend records are skipped while valid friends remain'
$script:friends = '[{"accountId":"11111111111111111111111111111111","status":"ACCEPTED","direction":"INBOUND"},{"accountId":"11111111111111111111111111111111","status":"ACCEPTED","direction":"INBOUND"},{"accountId":"22222222222222222222222222222222","status":"ACCEPTED","direction":"INBOUND"}]'; $script:accounts = '[{"id":"11111111111111111111111111111111","displayName":"Alice"},{"id":"22222222222222222222222222222222","displayName":"Bob"}]'
$result = Get-VoiceFriends 'u' 'p'
Assert-True ($result.Friends.Count -eq 1 -and $result.Friends[0].Name -ceq 'Bob') 'duplicate friend records are skipped without hiding other friends'
$script:friends = '[{"accountId":"11111111111111111111111111111111","status":"ACCEPTED","direction":"INBOUND"},{"accountId":"22222222222222222222222222222222","status":"ACCEPTED","direction":"INBOUND"}]'; $script:accounts = '[{"id":"11111111111111111111111111111111","displayName":"Alice"}]'
$result = Get-VoiceFriends 'u' 'p'
Assert-True ($result.Friends.Count -eq 1 -and $result.Friends[0].Name -ceq 'Alice') 'unresolved friend names are skipped while resolved friends remain'
$script:accounts = '[{"id":"11111111111111111111111111111111","displayName":"Alice"}]'; $script:failCleanup = $true
Assert-Rejected { Get-VoiceFriends 'u' 'p' } 'session cleanup failure is surfaced'
$script:failCleanup = $false
$script:fixtureRows = @(1..51 | ForEach-Object { [pscustomobject]@{ accountId = $_.ToString('x32'); status = 'ACCEPTED'; direction = 'INBOUND' } })
$script:friends = ConvertTo-Json -InputObject $script:fixtureRows -Compress
$script:nameCalls = 0
function Invoke-FriendsRequest([string]$Method, [string]$Path, [string]$Authorization, [string]$Body) {
 if ($Method -eq 'POST') { return '{"access_token":"fixture-token","account_id":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"}' }
 if ($Method -eq 'DELETE') { return '' }
 if ($Path -like '/friends/*') { return $script:friends }
 if ($Path -like '/account/api/public/account?*') {
  $script:nameCalls++
  $query = $Path.Substring($Path.IndexOf('?') + 1)
  $entries = @($query.Split('&') | ForEach-Object { [pscustomobject]@{ id = $_.Substring(10); displayName = 'Player ' + $_.Substring(10) } })
  return ConvertTo-Json -InputObject $entries -Compress
  }
  if ($Path -ceq '/ut/api/matchmaking/session/matchMakingRequest') { return $script:matchResponse }
  throw 'Unexpected request.'
 }
 $result = Get-VoiceFriends 'u' 'p'
Assert-True ($result.Friends.Count -eq 51 -and $script:nameCalls -eq 2) 'name lookups are batched after 50 accounts'
$script:presenceCalls = @()
function Invoke-VoicePresenceHelper([string]$Helper, [string]$AccountIds) {
 $script:presenceCalls += $AccountIds
 $ids = @($AccountIds.Split(',') | Select-Object -First 1)
 return [pscustomobject]@{ ExitCode = 0; Output = $ids }
}
$presenceIds = @(1..76 | ForEach-Object { $_.ToString('x32') })
$presence = Get-VoicePresence $presenceIds
Assert-True ($presence.Count -eq 2 -and $presence.ContainsKey('00000000000000000000000000000001') -and $presence.ContainsKey('0000000000000000000000000000004c') -and $script:presenceCalls.Count -eq 2 -and $script:presenceCalls[0].Split(',').Count -eq 75 -and $script:presenceCalls[1].Split(',').Count -eq 1) 'relay presence lookup batches friend IDs at the protocol limit and validates online IDs'
function Invoke-VoicePresenceHelper([string]$Helper, [string]$AccountIds) {
 return [pscustomobject]@{ ExitCode = 1; Output = @('relay unavailable') }
}
Assert-Rejected { Get-VoicePresence @('00000000000000000000000000000001') } 'relay lookup failure is surfaced to the friends window'
function Invoke-VoicePresenceHelper([string]$Helper, [string]$AccountIds) {
 return [pscustomobject]@{ ExitCode = 0; Output = @('ffffffffffffffffffffffffffffffff') }
}
$presence = Get-VoicePresence @('00000000000000000000000000000001')
Assert-True ($presence.Count -eq 0) 'unexpected relay account IDs are ignored without failing the list'
$presence = Get-VoicePresence @('invalid','00000000000000000000000000000001')
Assert-True ($presence.Count -eq 0) 'malformed friend IDs are ignored before invoking the relay helper'
Write-Output 'All friends tests passed; no network or credentials used.'
