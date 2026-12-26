param(
	[string]$GamePath,
	[switch]$ShowFriends,
	[switch]$Overlay
)

$ErrorActionPreference = 'Stop'
$PublisherThumbprint = '75124CE39DA8C5ADCA4D2A9A2BB969F418B1B661'
$PayloadFiles = @('voice_login.exe', 'version.dll', 'vivoxsdk_x64.dll', 'UT4VoiceClient-GUI-Installer.exe', 'Start-UT4Voice.ps1')
$PackageFiles = $PayloadFiles + @('client-release.json', 'client-release.p7s')

function Get-Sha256Hash([string]$Path) {
	$stream = [IO.File]::OpenRead($Path)
	try {
		$sha256 = [Security.Cryptography.SHA256]::Create()
		try { return ([BitConverter]::ToString($sha256.ComputeHash($stream))).Replace('-', '') }
		finally { $sha256.Dispose() }
	} finally { $stream.Dispose() }
}

function Read-VerifiedManifest([string]$Directory) {
	Add-Type -AssemblyName System.Security
	$content = [IO.File]::ReadAllBytes((Join-Path $Directory 'client-release.json'))
	$signature = [IO.File]::ReadAllBytes((Join-Path $Directory 'client-release.p7s'))
	$cms = New-Object Security.Cryptography.Pkcs.SignedCms -ArgumentList @(
		(New-Object Security.Cryptography.Pkcs.ContentInfo -ArgumentList (,$content)), $true)
	$cms.Decode($signature)
	$cms.CheckSignature($true)
	if ($cms.SignerInfos.Count -ne 1 -or $cms.SignerInfos[0].Certificate.Thumbprint -ne $PublisherThumbprint) {
		throw 'The update was not signed by the expected publisher.'
	}
	$manifest = [Text.Encoding]::UTF8.GetString($content) | ConvertFrom-Json
	$null = [version]$manifest.version
	foreach ($name in $PayloadFiles) {
		if ($manifest.$name -notmatch '^[A-F0-9]{64}$') { throw "Missing signed hash for $name" }
	}
	return $manifest
}

function Test-UpdatePackage([string]$Directory) {
	$manifest = Read-VerifiedManifest $Directory
	foreach ($name in $PayloadFiles) {
		if ((Get-Sha256Hash (Join-Path $Directory $name)) -ne $manifest.$name) {
			throw "Update hash mismatch: $name"
		}
	}
	return $manifest
}

function Expand-UpdatePackage([string]$Archive, [string]$Destination) {
	Add-Type -AssemblyName System.IO.Compression.FileSystem
	$zip = [IO.Compression.ZipFile]::OpenRead($Archive)
	try {
		if ($zip.Entries.Count -ne $PackageFiles.Count) { throw 'Unexpected update archive contents.' }
		$names = @{}
		foreach ($entry in $zip.Entries) {
			if ($entry.FullName -cnotin $PackageFiles -or $names.ContainsKey($entry.FullName) -or
				$entry.Length -le 0 -or $entry.Length -gt 64MB) {
				throw 'Unsafe or unexpected update archive entry.'
			}
			$names[$entry.FullName] = $true
		}
		$null = New-Item -ItemType Directory -Path $Destination
		foreach ($entry in $zip.Entries) {
			[IO.Compression.ZipFileExtensions]::ExtractToFile($entry, (Join-Path $Destination $entry.FullName))
		}
	} finally { $zip.Dispose() }
}

function Install-LatestRelease([string]$InstalledDirectory, [string]$Executable) {
	$current = Read-VerifiedManifest $InstalledDirectory
	[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
	$headers = @{ 'User-Agent' = 'UT4VoiceClient-Updater'; 'Accept' = 'application/vnd.github+json' }
	$release = Invoke-RestMethod -Uri 'https://api.github.com/repos/CounterRebel/voicebypass-installer/releases/latest' -Headers $headers -TimeoutSec 15
	if ($release.draft -or $release.prerelease) { throw 'GitHub returned an unpublished or prerelease update.' }
	$assets = @($release.assets | Where-Object { $_.name -ceq 'UT4VoiceClient-update.zip' })
	if ($assets.Count -eq 0) { return }
	if ($assets.Count -ne 1) { throw 'The release has ambiguous update assets.' }
	$asset = $assets[0]
	$url = [uri]$asset.browser_download_url
	if ($url.Scheme -ne 'https' -or $url.Host -ne 'github.com' -or
		-not $url.AbsolutePath.StartsWith('/CounterRebel/voicebypass-installer/releases/download/', [StringComparison]::Ordinal) -or
		$asset.size -le 0 -or $asset.size -gt 100MB) {
		throw 'Unexpected update download URL or size.'
	}
	$identity = '{0}/{1}/{2}' -f $release.id, $asset.id, $asset.updated_at
	$statePath = Join-Path $InstalledDirectory 'update-state.json'
	if (Test-Path -LiteralPath $statePath) {
		$state = Get-Content -LiteralPath $statePath -Raw | ConvertFrom-Json
		if ($state.asset -eq $identity -and $state.version -eq $current.version) { return }
	}
	$staging = Join-Path $InstalledDirectory ('update-' + [guid]::NewGuid().ToString('N'))
	$null = New-Item -ItemType Directory -Path $staging
	try {
		$archive = Join-Path $staging 'update.zip'
		Invoke-WebRequest -UseBasicParsing -Uri $url.AbsoluteUri -OutFile $archive -TimeoutSec 120 -Headers $headers
		if ((Get-Item -LiteralPath $archive).Length -ne $asset.size) { throw 'The update download is incomplete.' }
		$package = Join-Path $staging 'package'
		Expand-UpdatePackage $archive $package
		$candidate = Test-UpdatePackage $package
		if ([version]$candidate.version -gt [version]$current.version) {
			$pending = @{ asset = $identity; version = $current.version; status = 'pending' }
			$pending | ConvertTo-Json | Set-Content -LiteralPath $statePath -Encoding UTF8
			try {
				$root = [IO.Path]::GetFullPath((Join-Path (Split-Path -Parent $Executable) '..\..\..'))
				$installer = Join-Path $package 'UT4VoiceClient-GUI-Installer.exe'
				$process = Start-Process -FilePath $installer -ArgumentList @('--update', ('"' + $root + '"')) -Verb RunAs -Wait -PassThru
				if ($process.ExitCode -eq 2) { throw 'The update installed, but voice account setup was not completed.' }
				if ($process.ExitCode -eq 3) { throw 'USER_DECLINED_UPDATE_REVERTED' }
				if ($process.ExitCode -ne 0) { throw "The update installer failed (exit $($process.ExitCode))." }
				$installed = Read-VerifiedManifest $InstalledDirectory
				if ($installed.version -ne $candidate.version) { throw 'The installed update version was not verified.' }
				$current = $installed
			} catch {
				Remove-Item -LiteralPath $statePath -ErrorAction SilentlyContinue
				throw
			}
		}
		@{ asset = $identity; version = $current.version } | ConvertTo-Json | Set-Content -LiteralPath $statePath -Encoding UTF8
	} finally {
		Remove-Item -LiteralPath $staging -Recurse -Force
	}
}

function Test-SavedVoiceAccount([string]$Directory) {
	$username = Join-Path $Directory 'username.bin'
	$password = Join-Path $Directory 'password.bin'
	return (Test-Path -LiteralPath $username -PathType Leaf) -and
		(Test-Path -LiteralPath $password -PathType Leaf) -and
		((Get-Item -LiteralPath $username).Length -gt 0) -and
		((Get-Item -LiteralPath $password).Length -gt 0)
}

function Test-UT4GameRunning {
	$names = @('UE4-Win64-Shipping', 'UnrealTournament-Win64-Shipping', 'UnrealTournament', 'UE4')
	foreach ($name in $names) {
		if (Get-Process -Name $name -ErrorAction SilentlyContinue) { return $true }
	}
	return $false
}

function Start-VoiceClient {
	Add-Type -AssemblyName System.Windows.Forms
	$directory = $PSScriptRoot
	$log = Join-Path $directory 'startup.log'
	$mutex = New-Object Threading.Mutex($false, 'Local\UT4VoiceClient-Start')
	$owned = $false
	try {
		$owned = $mutex.WaitOne(0)
		if (-not $owned) { throw 'UT4 Community Convergence Launcher is already starting or updating.' }
		if (-not (Test-Path -LiteralPath $GamePath -PathType Leaf) -or
			[IO.Path]::GetFileName($GamePath) -ne 'UE4-Win64-Shipping.exe' -or $GamePath.Contains('"')) {
			throw 'The UT4 executable path is invalid.'
		}
		if (Test-UT4GameRunning) { throw 'Close UT4 before starting or updating the voice client.' }
		try {
			Install-LatestRelease $directory $GamePath
			Add-Content -LiteralPath $log -Value ("{0:u} Update check completed." -f [datetime]::Now)
		} catch {
			if ($_.Exception.Message -eq 'USER_DECLINED_UPDATE_REVERTED') {
				$null = Start-Process -FilePath $GamePath
				return
			}
			Add-Content -LiteralPath $log -Value ("{0:u} Update failed: {1}" -f [datetime]::Now, $_.Exception.Message)
			$null = [Windows.Forms.MessageBox]::Show(
				"The launcher cannot start because it could not verify the latest update:`n`n$($_.Exception.Message)`n`nUT4 was not launched. Check your connection and try again.",
				'UT4 Community Convergence Launcher update', 'OK', 'Error')
			return
		}
		$launcher = Join-Path $directory 'voice_login.exe'
		if (-not (Test-SavedVoiceAccount $directory)) {
			$null = [Windows.Forms.MessageBox]::Show(
				"You are not logged in to UT4 Community Convergence Launcher. Sign in with UT4 Convergence Account Setup before playing. The master server must verify your account.",
				'UT4 Community Convergence Launcher - Login Required', 'OK', 'Warning')
			$null = Start-Process -FilePath $launcher
			return
		}
		$null = Start-Process -FilePath $launcher -ArgumentList @('--launch-game-ready', ('"' + $GamePath + '"')) -WindowStyle Hidden
		$scriptPath = Join-Path $directory 'Start-UT4Voice.ps1'
		$overlayArguments = '-NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File "{0}" -Overlay' -f $scriptPath
		$null = Start-Process -FilePath (Join-Path $PSHOME 'powershell.exe') -ArgumentList $overlayArguments -WindowStyle Hidden
	} catch {
		Add-Content -LiteralPath $log -Value ("{0:u} Startup failed: {1}" -f [datetime]::Now, $_.Exception.Message)
		$null = [Windows.Forms.MessageBox]::Show($_.Exception.Message, 'UT4 Community Convergence Launcher', 'OK', 'Error')
	} finally {
		if ($owned) { $mutex.ReleaseMutex() }
		$mutex.Dispose()
	}
}

function Invoke-FriendsRequest([string]$Method, [string]$Path, [string]$Authorization, [string]$Body) {
	Add-Type -AssemblyName System.Net.Http
	$handler = New-Object Net.Http.HttpClientHandler
	$handler.AllowAutoRedirect = $false
	$client = New-Object Net.Http.HttpClient($handler)
	$client.Timeout = [TimeSpan]::FromSeconds(15)
	$request = $null; $response = $null
	try {
		$uri = 'https://master-ut4.timiimit.com' + $Path
		$request = New-Object Net.Http.HttpRequestMessage([Net.Http.HttpMethod]::new($Method), $uri)
		if (-not [string]::IsNullOrWhiteSpace($Authorization) -and
			-not $request.Headers.TryAddWithoutValidation('Authorization', $Authorization)) { throw 'Could not set authentication header.' }
		if ($Method -eq 'POST') { $request.Content = New-Object Net.Http.StringContent($Body, [Text.Encoding]::UTF8, 'application/x-www-form-urlencoded') }
		try { $response = $client.SendAsync($request, [Net.Http.HttpCompletionOption]::ResponseHeadersRead).GetAwaiter().GetResult() }
		catch { throw 'Could not connect to the master server.' }
		if (-not $response.IsSuccessStatusCode) { throw "Master server returned HTTP $([int]$response.StatusCode)." }
		if ($Method -eq 'DELETE') { return '' }
		if ($response.Content.Headers.ContentLength -gt 1MB) { throw 'Master server response is too large.' }
		$stream = $response.Content.ReadAsStreamAsync().GetAwaiter().GetResult()
		$memory = New-Object IO.MemoryStream
		$cancel = New-Object Threading.CancellationTokenSource
		$cancel.CancelAfter(15000)
		try {
			$buffer = New-Object byte[] 8192
			while (($count = $stream.ReadAsync($buffer, 0, $buffer.Length, $cancel.Token).GetAwaiter().GetResult()) -gt 0) {
				if ($memory.Length + $count -gt 1MB) { throw 'Master server response is too large.' }
				$memory.Write($buffer, 0, $count)
			}
			return [Text.UTF8Encoding]::new($false, $true).GetString($memory.ToArray())
		} finally { $cancel.Dispose(); $memory.Dispose(); $stream.Dispose() }
	} finally {
		if ($response) { $response.Dispose() }
		if ($request) { $request.Dispose() }
		$client.Dispose(); $handler.Dispose()
	}
}

function Read-FriendsCredential([string]$Path) {
	Add-Type -AssemblyName System.Security
	if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) { throw 'No saved account found. Run UT4 Convergence Account Setup first.' }
	$size = (Get-Item -LiteralPath $Path).Length
	if ($size -le 0 -or $size -gt 65536) { throw 'Saved account data is invalid. Run UT4 Convergence Account Setup again.' }
	$encrypted = [IO.File]::ReadAllBytes($Path)
	if ($encrypted.Length -eq 0 -or $encrypted.Length -gt 65536) { throw 'Saved account data is invalid. Run UT4 Convergence Account Setup again.' }
	$plain = [Security.Cryptography.ProtectedData]::Unprotect($encrypted, $null, [Security.Cryptography.DataProtectionScope]::CurrentUser)
	try { return [Text.UTF8Encoding]::new($false, $true).GetString($plain) }
	finally { [Array]::Clear($plain, 0, $plain.Length) }
}

function Get-SavedFriendsCredential([string]$Name) {
	$local = [Environment]::GetFolderPath([Environment+SpecialFolder]::LocalApplicationData)
	if (-not $local) { throw 'Could not locate the saved voice account.' }
	return Read-FriendsCredential (Join-Path (Join-Path $local 'UT4VoiceClient') ($Name + '.bin'))
}

function Get-VoiceFriends([string]$Username, [string]$Password) {
	$basic = 'Basic MzRhMDJjZjhmNDQxNGUyOWIxNTkyMTg3NmRhMzZmOWE6ZGFhZmJjY2M3Mzc3NDUwMzlkZmZlNTNkOTRmYzc2Y2Y='
	$body = 'grant_type=password&username=' + [uri]::EscapeDataString($Username) + '&password=' + [uri]::EscapeDataString($Password)
	$token = $null
	try {
		$login = Invoke-FriendsRequest 'POST' '/account/api/oauth/token' $basic $body | ConvertFrom-Json
		$token = [string]$login.access_token
		$account = [string]$login.account_id
		if ($token -notmatch '^[A-Za-z0-9._~-]{1,2048}$' -or $account -notmatch '^[0-9a-fA-F]{32}$') { throw 'Master server returned an invalid login response.' }
		$auth = 'Bearer ' + $token
		$json = Invoke-FriendsRequest 'GET' ('/friends/api/public/friends/' + $account + '?includePending=true') $auth ''
		if (-not $json.TrimStart().StartsWith('[')) { throw 'Master server returned an invalid friends response.' }
		$parsedFriends = ConvertFrom-Json -InputObject $json
		$friends = @($parsedFriends)
		if ($friends.Count -gt 1000) { throw 'Master server returned too many friends.' }
		$ids = @{}; $ambiguousIds = @{}; $records = @()
		foreach ($friend in $friends) {
			$id = [string]$friend.accountId
			$status = [string]$friend.status
			$direction = [string]$friend.direction
			if ($id -notmatch '^[0-9a-fA-F]{32}$' -or $status -cnotin @('ACCEPTED','PENDING') -or $direction -cnotin @('INBOUND','OUTBOUND')) { continue }
			$key = $id.ToLowerInvariant()
			if ($ids.ContainsKey($key)) { $ambiguousIds[$key] = $true; continue }
			$ids[$key] = $true
			$records += [pscustomobject]@{ Id = $key; Status = $status; Direction = $direction }
		}
		$records = @($records | Where-Object { -not $ambiguousIds.ContainsKey($_.Id) })
		$names = @{}; $ambiguousNames = @{}
		for ($offset = 0; $offset -lt $records.Count; $offset += 50) {
			$end = [Math]::Min($offset + 49, $records.Count - 1)
			$query = ($records[$offset..$end] | ForEach-Object { 'accountId=' + $_.Id }) -join '&'
			$json = Invoke-FriendsRequest 'GET' ('/account/api/public/account?' + $query) $auth ''
			if (-not $json.TrimStart().StartsWith('[')) { throw 'Master server returned an invalid account response.' }
			$parsedAccounts = ConvertFrom-Json -InputObject $json
			foreach ($entry in @($parsedAccounts)) {
				$id = [string]$entry.id; $name = [string]$entry.displayName
				$key = $id.ToLowerInvariant()
				if (-not $ids.ContainsKey($key) -or [string]::IsNullOrWhiteSpace($name) -or $name.Length -gt 256) { continue }
				if ($names.ContainsKey($key)) { $names.Remove($key); $ambiguousNames[$key] = $true; continue }
				if (-not $ambiguousNames.ContainsKey($key)) { $names[$key] = $name }
			}
		}
		$result = foreach ($record in $records) {
			if (-not $names.ContainsKey($record.Id) -or $ambiguousNames.ContainsKey($record.Id)) { continue }
			$state = if ($record.Status -ceq 'ACCEPTED') { 'Friend' } elseif ($record.Direction -ceq 'INBOUND') { 'Incoming request' } else { 'Outgoing request' }
			[pscustomobject]@{ Id = $record.Id; Name = $names[$record.Id]; Status = $state }
		}
		return [pscustomobject]@{ Friends = @($result | Sort-Object Name); Warning = '' }
	} finally {
		if ($token -and $token -match '^[A-Za-z0-9._~-]{1,2048}$') {
			try { $null = Invoke-FriendsRequest 'DELETE' ('/account/api/oauth/sessions/kill/' + [uri]::EscapeDataString($token)) ('Bearer ' + $token) '' }
			catch { throw 'Could not close the temporary master server session; it will expire on the server.' }
		}
	}
}

function Invoke-VoicePresenceHelper([string]$Helper, [string]$AccountIds) {
	$output = @(& $Helper '--query-presence' $AccountIds 2>&1)
	return [pscustomobject]@{ ExitCode = $LASTEXITCODE; Output = $output }
}

function Get-VoicePresence([string[]]$AccountIds) {
	$online = @{}
	if ($AccountIds.Count -eq 0) { return $online }
	foreach ($name in @('VIVOX_RELAY_HOST', 'VIVOX_RELAY_PORT')) {
		if ([string]::IsNullOrWhiteSpace([Environment]::GetEnvironmentVariable($name, 'Process'))) {
			$value = [Environment]::GetEnvironmentVariable($name, 'User')
			if (-not [string]::IsNullOrWhiteSpace($value)) { [Environment]::SetEnvironmentVariable($name, $value, 'Process') }
		}
	}
	$helper = Join-Path $PSScriptRoot 'voice_login.exe'
	if (-not (Test-Path -LiteralPath $helper -PathType Leaf)) { throw 'The relay presence helper is missing. Repair the UT4 Community Convergence Launcher installation.' }
	for ($offset = 0; $offset -lt $AccountIds.Count; $offset += 75) {
		$end = [Math]::Min($offset + 74, $AccountIds.Count - 1)
		$batch = @($AccountIds[$offset..$end])
		$requested = @{}
		foreach ($id in $batch) {
			if ($id -notmatch '^[0-9a-fA-F]{32}$') { continue }
			$requested[$id.ToLowerInvariant()] = $true
		}
		$result = Invoke-VoicePresenceHelper $helper ($batch -join ',')
		if ($result.ExitCode -ne 0) {
			$detail = @($result.Output | ForEach-Object { $_.ToString() }) -join ' '
			if ([string]::IsNullOrWhiteSpace($detail)) { $detail = 'voice_login.exe failed without reporting a reason.' }
			throw "Relay presence lookup failed: $detail"
		}
		foreach ($line in @($result.Output)) {
			$id = ([string]$line).Trim().ToLowerInvariant()
			if ($id -match '^[0-9a-f]{32}$' -and $requested.ContainsKey($id)) { $online[$id] = $true }
		}
	}
	return $online
}

function Get-VoiceMatchPresence([string[]]$AccountIds) {
	$inMatch = @{}
	if ($AccountIds.Count -eq 0) { return $inMatch }
	$requested = @{}
	foreach ($id in $AccountIds) {
		if ($id -match '^[0-9a-fA-F]{32}$') { $requested[$id.ToLowerInvariant()] = $true }
	}
	$json = Invoke-FriendsRequest 'GET' '/ut/api/matchmaking/session/matchMakingRequest' '' ''
	if (-not $json.TrimStart().StartsWith('[')) { throw 'Master server returned an invalid match response.' }
	$serverList = ConvertFrom-Json -InputObject $json
	if ($serverList.Count -gt 1000) { throw 'Master server returned too many matches.' }
	$ambiguous = @{}
	foreach ($match in $serverList) {
		$matchingPlayers = @{}
		$validListing = $true
		foreach ($field in @('publicPlayers', 'privatePlayers')) {
			$players = $match.$field
			if ($null -eq $players -or $players -isnot [array]) { $validListing = $false; break }
			foreach ($id in $players) {
				$accountId = [string]$id
				if ($accountId -notmatch '^[0-9a-fA-F]{32}$') { continue }
				$key = $accountId.ToLowerInvariant()
				if ($requested.ContainsKey($key)) { $matchingPlayers[$key] = $true }
			}
		}
		if (-not $validListing -or $matchingPlayers.Count -eq 0) { continue }
		$serverId = [string]$match.id
		$address = [string]$match.serverAddress
		$port = 0
		$openPublicPlayers = 0
		$openPrivatePlayers = 0
		$parsedAddress = $null
		if ($serverId -notmatch '^[0-9a-fA-F]{32}$' -or
			-not [Net.IPAddress]::TryParse($address, [ref]$parsedAddress) -or
			$parsedAddress.AddressFamily -ne [Net.Sockets.AddressFamily]::InterNetwork -or
			-not [int]::TryParse([string]$match.serverPort, [ref]$port) -or $port -lt 1 -or $port -gt 65535 -or
			-not [int]::TryParse([string]$match.openPublicPlayers, [ref]$openPublicPlayers) -or $openPublicPlayers -lt 0 -or
			-not [int]::TryParse([string]$match.openPrivatePlayers, [ref]$openPrivatePlayers) -or $openPrivatePlayers -lt 0 -or
			$null -eq $match.allowJoinInProgress -or $match.allowJoinInProgress -isnot [bool]) { continue }
		$trustLevel = $null
		if ($match.attributes -and $null -ne $match.attributes.UT_SERVERTRUSTLEVEL_i) {
			$parsedTrust = 0
			if ([int]::TryParse([string]$match.attributes.UT_SERVERTRUSTLEVEL_i, [ref]$parsedTrust)) { $trustLevel = $parsedTrust }
		}
		foreach ($key in $matchingPlayers.Keys) {
			if ($ambiguous.ContainsKey($key)) { continue }
			if ($inMatch.ContainsKey($key)) { $inMatch.Remove($key); $ambiguous[$key] = $true; continue }
			$inMatch[$key] = [pscustomobject]@{
				Id = $serverId.ToLowerInvariant()
				Address = $parsedAddress.ToString()
				Port = $port
				ServerName = [string]$match.serverName
				OpenPublicPlayers = $openPublicPlayers
				OpenPrivatePlayers = $openPrivatePlayers
				IsFull = (($openPublicPlayers + $openPrivatePlayers) -eq 0)
				AllowJoinInProgress = [bool]$match.allowJoinInProgress
				TrustLevel = $trustLevel
			}
		}
	}
	return $inMatch
}

function Invoke-VoiceFriendJoinRequest([string]$Username, [string]$Password, [string]$ServerId) {
	if ($ServerId -notmatch '^[0-9a-fA-F]{32}$') { throw 'The selected match has an invalid session ID.' }
	$basic = 'Basic MzRhMDJjZjhmNDQxNGUyOWIxNTkyMTg3NmRhMzZmOWE6ZGFhZmJjY2M3Mzc3NDUwMzlkZmZlNTNkOTRmYzc2Y2Y='
	$body = 'grant_type=password&username=' + [uri]::EscapeDataString($Username) + '&password=' + [uri]::EscapeDataString($Password)
	$token = $null
	try {
		$login = Invoke-FriendsRequest 'POST' '/account/api/oauth/token' $basic $body | ConvertFrom-Json
		$token = [string]$login.access_token
		$account = [string]$login.account_id
		if ($token -notmatch '^[A-Za-z0-9._~-]{1,2048}$' -or $account -notmatch '^[0-9a-fA-F]{32}$') { throw 'Master server returned an invalid login response.' }
		$path = '/ut/api/matchmaking/session/' + $ServerId + '/join?accountId=' + $account
		$null = Invoke-FriendsRequest 'POST' $path ('Bearer ' + $token) ''
	} finally {
		if ($token -and $token -match '^[A-Za-z0-9._~-]{1,2048}$') {
			try { $null = Invoke-FriendsRequest 'DELETE' ('/account/api/oauth/sessions/kill/' + [uri]::EscapeDataString($token)) ('Bearer ' + $token) '' }
			catch { throw 'Could not close the temporary master server session; it will expire on the server.' }
		}
	}
}

function Get-VoiceJoinCommand([string]$Address, [int]$Port, [string]$FriendId) {
	$parsedAddress = $null
	if (-not [Net.IPAddress]::TryParse($Address, [ref]$parsedAddress) -or
		$parsedAddress.AddressFamily -ne [Net.Sockets.AddressFamily]::InterNetwork -or $Port -lt 1 -or $Port -gt 65535) {
		throw 'The selected match has invalid server connection details.'
	}
	if ($FriendId -notmatch '^[0-9a-fA-F]{32}$') { throw 'The selected friend has an invalid account ID.' }
	return 'open ' + $parsedAddress.ToString() + ':' + $Port + '?Friend=' + $FriendId.ToLowerInvariant()
}

function Send-VoiceJoinCommand([string]$Address, [int]$Port, [string]$FriendId) {
	$command = Get-VoiceJoinCommand $Address $Port $FriendId
	$game = @(Get-Process -Name 'UE4-Win64-Shipping', 'UnrealTournament-Win64-Shipping', 'UnrealTournament', 'UE4' -ErrorAction SilentlyContinue |
		Where-Object { $_.MainWindowHandle -ne 0 } | Select-Object -First 1)
	if ($game.Count -eq 0) { throw 'UT4 is not running with an active game window.' }
	if (-not ('VoiceFriendsInput' -as [type])) {
		Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class VoiceFriendsInput {
	[DllImport("user32.dll", SetLastError = true)] public static extern bool SetForegroundWindow(IntPtr handle);
	[DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
	[DllImport("user32.dll")] public static extern void keybd_event(byte key, byte scan, uint flags, UIntPtr extra);
	public const uint KEYEVENTF_KEYUP = 0x0002;
}
'@
	}
	if (-not [VoiceFriendsInput]::SetForegroundWindow($game[0].MainWindowHandle)) { throw 'Could not activate the UT4 window to send the join command.' }
	Start-Sleep -Milliseconds 300
	if ([VoiceFriendsInput]::GetForegroundWindow() -ne $game[0].MainWindowHandle) { throw 'UT4 did not become the active window; the join command was not sent.' }
	[VoiceFriendsInput]::keybd_event(0x10, 0, 0, [UIntPtr]::Zero)
	[VoiceFriendsInput]::keybd_event(0xC0, 0, 0, [UIntPtr]::Zero)
	[VoiceFriendsInput]::keybd_event(0xC0, 0, [VoiceFriendsInput]::KEYEVENTF_KEYUP, [UIntPtr]::Zero)
	[VoiceFriendsInput]::keybd_event(0x10, 0, [VoiceFriendsInput]::KEYEVENTF_KEYUP, [UIntPtr]::Zero)
	Start-Sleep -Milliseconds 250
	[Windows.Forms.SendKeys]::SendWait($command)
	[Windows.Forms.SendKeys]::SendWait('{ENTER}')
}

function Get-VoiceFriendsArtworkLocation {
	return 'https://www.gamersonlinux.com/forum/attachments/utfour-13-jpg.24566/'
}

function Update-VoiceFriendsArtwork($Form, $List, $Bottom, $Image) {
	if (-not $Image -or $Form.ClientSize.Width -le 0 -or $Form.ClientSize.Height -le 0 -or
		$List.Width -le 0 -or $List.Height -le 0 -or $Bottom.Width -le 0 -or $Bottom.Height -le 0) { return }
	$canvas = New-Object Drawing.Bitmap($Form.ClientSize.Width, $Form.ClientSize.Height)
	$graphics = [Drawing.Graphics]::FromImage($canvas)
	try {
		$graphics.InterpolationMode = [Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
		$graphics.DrawImage($Image, 0, 0, $canvas.Width, $canvas.Height)
		foreach ($control in @($List, $Bottom)) {
			$rect = New-Object Drawing.Rectangle($control.Left, $control.Top, $control.Width, $control.Height)
			$previous = $control.BackgroundImage
			$control.BackgroundImage = $canvas.Clone($rect, $canvas.PixelFormat)
			if ($previous) { $previous.Dispose() }
		}
		$List.Invalidate()
	} finally { $graphics.Dispose(); $canvas.Dispose() }
}

function Show-VoiceFriends([switch]$Overlay) {
	Add-Type -AssemblyName System.Windows.Forms
	Add-Type -AssemblyName System.Drawing
	if (-not ('VoiceFriendsListView' -as [type])) {
		Add-Type -ReferencedAssemblies System.Windows.Forms, System.Drawing -TypeDefinition @'
using System.Drawing;
using System.Drawing.Drawing2D;
using System.Windows.Forms;
public class VoiceFriendsListView : ListView {
	public VoiceFriendsListView() { OwnerDraw = true; }
	protected override void OnDrawColumnHeader(DrawListViewColumnHeaderEventArgs e) { e.DrawDefault = true; }
	protected override void OnDrawItem(DrawListViewItemEventArgs e) { if (View != View.Details) e.DrawDefault = true; }
	protected override void OnDrawSubItem(DrawListViewSubItemEventArgs e) {
		if (BackgroundImage == null) { e.DrawDefault = true; return; }
		if (e.Item.Selected && (Focused || !HideSelection)) {
			using (var brush = new SolidBrush(SystemColors.Highlight)) e.Graphics.FillRectangle(brush, e.Bounds);
		} else {
			GraphicsState state = e.Graphics.Save();
			e.Graphics.SetClip(e.Bounds);
			e.Graphics.DrawImageUnscaled(BackgroundImage, 0, 0);
			e.Graphics.Restore(state);
		}
		Rectangle text = e.Bounds;
		text.X += 3; text.Width = System.Math.Max(0, text.Width - 6);
		TextFormatFlags flags = TextFormatFlags.Left | TextFormatFlags.VerticalCenter | TextFormatFlags.SingleLine |
			TextFormatFlags.EndEllipsis | TextFormatFlags.NoPrefix | TextFormatFlags.PreserveGraphicsClipping;
		Rectangle shadow = text; shadow.Offset(1, 1);
		TextRenderer.DrawText(e.Graphics, e.SubItem.Text, Font, shadow, Color.Black, flags);
		TextRenderer.DrawText(e.Graphics, e.SubItem.Text, Font, text, Color.White, flags);
		if (e.ColumnIndex == 0 && e.Item.Focused && Focused) e.DrawFocusRectangle(e.Bounds);
	}
}
public class VoiceFriendsButton : Button {
	private bool hovered;
	private bool pressed;
	public VoiceFriendsButton() {
		SetStyle(ControlStyles.UserPaint | ControlStyles.AllPaintingInWmPaint | ControlStyles.OptimizedDoubleBuffer, true);
		FlatStyle = FlatStyle.Flat;
		UseVisualStyleBackColor = false;
	}
	protected override void OnMouseEnter(System.EventArgs e) { hovered = true; Invalidate(); base.OnMouseEnter(e); }
	protected override void OnMouseLeave(System.EventArgs e) { hovered = false; pressed = false; Invalidate(); base.OnMouseLeave(e); }
	protected override void OnMouseDown(MouseEventArgs e) { if (e.Button == MouseButtons.Left) { pressed = true; Invalidate(); } base.OnMouseDown(e); }
	protected override void OnMouseUp(MouseEventArgs e) { pressed = false; Invalidate(); base.OnMouseUp(e); }
	protected override void OnKeyDown(KeyEventArgs e) { if (e.KeyCode == Keys.Space) { pressed = true; Invalidate(); } base.OnKeyDown(e); }
	protected override void OnKeyUp(KeyEventArgs e) { if (e.KeyCode == Keys.Space) { pressed = false; Invalidate(); } base.OnKeyUp(e); }
	protected override void OnEnabledChanged(System.EventArgs e) { pressed = false; Invalidate(); base.OnEnabledChanged(e); }
	protected override void OnGotFocus(System.EventArgs e) { Invalidate(); base.OnGotFocus(e); }
	protected override void OnLostFocus(System.EventArgs e) { pressed = false; Invalidate(); base.OnLostFocus(e); }
	protected override void OnPaint(PaintEventArgs e) {
		bool highContrast = SystemInformation.HighContrast;
		Color fill = highContrast ? SystemColors.Control : !Enabled ? Color.FromArgb(56, 61, 68) :
			pressed ? Color.FromArgb(29, 82, 119) : hovered ? Color.FromArgb(50, 124, 166) : Color.FromArgb(36, 100, 140);
		Color border = highContrast ? SystemColors.ControlText : !Enabled ? Color.FromArgb(120, 127, 135) : Color.FromArgb(137, 200, 230);
		Color text = highContrast ? (Enabled ? SystemColors.ControlText : SystemColors.GrayText) :
			Enabled ? Color.White : Color.FromArgb(200, 205, 210);
		Rectangle rect = ClientRectangle; rect.Width--; rect.Height--;
		using (var brush = new SolidBrush(fill)) e.Graphics.FillRectangle(brush, ClientRectangle);
		using (var pen = new Pen(border)) e.Graphics.DrawRectangle(pen, rect);
		TextRenderer.DrawText(e.Graphics, Text, Font, ClientRectangle, text,
			TextFormatFlags.HorizontalCenter | TextFormatFlags.VerticalCenter | TextFormatFlags.SingleLine | TextFormatFlags.EndEllipsis);
		if (Focused && ShowFocusCues) ControlPaint.DrawFocusRectangle(e.Graphics, Rectangle.Inflate(rect, -4, -4), text, fill);
	}
}
'@
	}
	$form = New-Object Windows.Forms.Form
	$form.Text = 'Convergence Friends List'; $form.ClientSize = New-Object Drawing.Size(620, 420)
	$form.StartPosition = 'CenterScreen'; $form.MinimumSize = New-Object Drawing.Size(480, 320)
	if ($Overlay) {
		$workArea = [Windows.Forms.Screen]::PrimaryScreen.WorkingArea
		$form.StartPosition = 'Manual'; $form.Location = New-Object Drawing.Point([Math]::Max(0, $workArea.Right - 640), ($workArea.Top + 20))
	}
	$list = New-Object VoiceFriendsListView
	$list.View = 'Details'; $list.FullRowSelect = $true; $list.MultiSelect = $false; $list.Dock = 'Fill'
	$list.BackColor = [Drawing.Color]::FromArgb(20, 23, 28); $list.ForeColor = [Drawing.Color]::White
	$null =	$list.Columns.Add('Name', 210); $null = $list.Columns.Add('Relationship', 160); $null = $list.Columns.Add('Presence', 150); $null = $list.Columns.Add('Server trust', 100)
	$art = New-Object Windows.Forms.PictureBox; $art.Name = 'ArtworkImage'; $art.Visible = $false
	$bottom = New-Object Windows.Forms.Panel; $bottom.Name = 'FriendsActions'; $bottom.Dock = 'Bottom'; $bottom.Height = 105; $bottom.BackColor = [Drawing.Color]::FromArgb(20, 23, 28)
	$refresh = New-Object VoiceFriendsButton; $refresh.Text = 'Refresh'; $refresh.SetBounds(10, 7, 100, 28)
	$join = New-Object VoiceFriendsButton; $join.Text = "Join Friend's Match"; $join.SetBounds(120, 7, 180, 28); $join.Enabled = $false
	$label = New-Object Windows.Forms.Label; $label.Name = 'FriendsStatus'; $label.SetBounds(10, 41, 590, 25); $label.Anchor = 'Left, Right, Top'; $label.ForeColor = [Drawing.Color]::White; $label.BackColor = [Drawing.Color]::Transparent; $label.Text = 'Presence information is not available.'
	$temporary = New-Object Windows.Forms.Label; $temporary.Name = 'TemporaryNotice'; $temporary.SetBounds(10, 70, 590, 30); $temporary.Anchor = 'Left, Right, Top'; $temporary.ForeColor = [Drawing.Color]::White; $temporary.BackColor = [Drawing.Color]::Transparent; $temporary.Text = 'Temporary friends list until master server updates are available again.'
	$artStatus = New-Object Windows.Forms.Label; $artStatus.Name = 'ArtworkStatus'; $artStatus.SetBounds(390, 12, 210, 20); $artStatus.Anchor = 'Top, Right'; $artStatus.TextAlign = 'MiddleRight'; $artStatus.ForeColor = [Drawing.Color]::White; $artStatus.BackColor = [Drawing.Color]::Transparent; $artStatus.Text = 'Loading artwork...'
	$bottom.Controls.Add($refresh); $bottom.Controls.Add($join); $bottom.Controls.Add($label); $bottom.Controls.Add($temporary); $bottom.Controls.Add($artStatus); $form.Controls.Add($list); $form.Controls.Add($bottom); $form.Controls.Add($art)
	$art.Add_LoadCompleted({
		if ($form.IsDisposed -or $form.Disposing) { return }
		if ($_.Error -or $_.Cancelled) { $artStatus.Text = 'Artwork unavailable.' }
		else { Update-VoiceFriendsArtwork $form $list $bottom $art.Image; $artStatus.Visible = $false }
	})
	$form.Add_Resize({ if ($art.Image) { Update-VoiceFriendsArtwork $form $list $bottom $art.Image } })
	$cachedFriends = $null
	$joinMatch = {
		if (-not $list.SelectedItems.Count) { return }
		$selected = $list.SelectedItems[0]
		$friend = $selected.Tag.Friend
		if (-not $selected.Tag.Match) { return }
		$username = $null; $password = $null
		try {
			$matches = Get-VoiceMatchPresence -AccountIds @($friend.Id)
			$friendId = $friend.Id.ToLowerInvariant()
			if (-not $matches.ContainsKey($friendId)) {
				$label.Text = "`"$($friend.Name)`" is not in a match."
				return
			}
			$match = $matches[$friendId]
			if ($match.IsFull) {
				$label.Text = "The match with `"$($friend.Name)`" is full."
				return
			}
			if (-not $match.AllowJoinInProgress) {
				$null = [Windows.Forms.MessageBox]::Show($form, 'This match does not allow joining after it has started.', 'Convergence Friends List', 'OK', 'Information')
				return
			}
			$username = Get-SavedFriendsCredential 'username'; $password = Get-SavedFriendsCredential 'password'
			$null = Invoke-VoiceFriendJoinRequest $username $password $match.Id
			Send-VoiceJoinCommand $match.Address $match.Port $friend.Id
		} catch {
			if ($_.Exception.Message -match 'HTTP 404') { $label.Text = "`"$($friend.Name)`" is not in a match." }
			else { $null = [Windows.Forms.MessageBox]::Show($form, $_.Exception.Message, 'Convergence Friends List - Join Failed', 'OK', 'Error') }
		} finally { $username = $null; $password = $null }
	}
	$list.Add_SelectedIndexChanged({
		$join.Enabled = $false
		if ($list.SelectedItems.Count -gt 0) {
			$selected = $list.SelectedItems[0]
			$join.Enabled = ($null -ne $selected.Tag.Match -and $selected.Tag.Match.AllowJoinInProgress)
		}
	})
	$list.Add_DoubleClick({ & $joinMatch })
	$list.Add_KeyDown({ if ($_.KeyCode -eq [Windows.Forms.Keys]::Enter) { $_.Handled = $true; & $joinMatch } })
	$join.Add_Click({ & $joinMatch })
	$load = {
		param([bool]$ReloadFriends = $false, [bool]$ShowErrors = $false)
		$refresh.Enabled = $false; $join.Enabled = $false; $list.Items.Clear(); $label.Text = 'Loading friends and presence...'; $form.Refresh()
		$username = $null; $password = $null
		try {
			if ($ReloadFriends -or $null -eq $cachedFriends) {
				$username = Get-SavedFriendsCredential 'username'; $password = Get-SavedFriendsCredential 'password'
				$data = Get-VoiceFriends $username $password
				$cachedFriends = @($data.Friends)
			}
			$data = [pscustomobject]@{ Friends = @($cachedFriends) }
			$acceptedIds = @($data.Friends | Where-Object { $_.Status -ceq 'Friend' } | ForEach-Object { $_.Id })
			$presence = @{}
			$matchPresence = @{}
			$presenceErrors = @()
			if ($acceptedIds.Count -gt 0) {
				try { $presence = Get-VoicePresence -AccountIds $acceptedIds }
				catch { $presenceErrors += "relay: $($_.Exception.Message)" }
				try { $matchPresence = Get-VoiceMatchPresence -AccountIds $acceptedIds }
				catch { $presenceErrors += "match list: $($_.Exception.Message)" }
			}
			foreach ($friend in $data.Friends) {
				$item = New-Object Windows.Forms.ListViewItem($friend.Name)
				$null = $item.SubItems.Add($friend.Status)
				$friendId = $friend.Id.ToLowerInvariant()
				$friendMatch = if ($matchPresence.ContainsKey($friendId)) { $matchPresence[$friendId] } else { $null }
				$relayStatus = if ($friend.Status -cne 'Friend') { 'N/A' } elseif ($friendMatch) { 'Online (In Match)' } elseif ($presence.ContainsKey($friendId)) { 'Online (Voice Client)' } elseif ($presenceErrors.Count -gt 0) { 'Unknown' } else { 'Offline' }
				$trustStatus = if (-not $friendMatch) { 'N/A' } elseif ($null -eq $friendMatch.TrustLevel) { 'Unknown' } elseif ($friendMatch.TrustLevel -eq 0) { 'Epic-trusted' } elseif ($friendMatch.TrustLevel -eq 1) { 'Trusted' } else { 'Level ' + $friendMatch.TrustLevel }
				$item.Tag = [pscustomobject]@{ Friend = $friend; Match = $friendMatch }
				$null = $item.SubItems.Add($relayStatus); $null = $item.SubItems.Add($trustStatus); $null = $list.Items.Add($item)
			}
			if ($presenceErrors.Count -gt 0) { $label.Text = 'Some presence information is unavailable.' }
			elseif ($data.Friends.Count -eq 0) { $label.Text = 'No friends found.' }
			else { $label.Text = '' }
		} catch {
			$label.Text = 'Could not load friends.'
			if ($ShowErrors) { $null = [Windows.Forms.MessageBox]::Show($form, $_.Exception.Message, 'Convergence Friends List', 'OK', 'Error') }
		} finally { $username = $null; $password = $null; $refresh.Enabled = $true }
	}
	$timer = New-Object Windows.Forms.Timer; $timer.Interval = 30000
	$timer.Add_Tick({
		if ($Overlay -and -not (Test-UT4GameRunning)) { $form.Close(); return }
		if ($refresh.Enabled) { & $load $false $false }
	})
	$refresh.Add_Click({ & $load $true $true })
	$form.Add_Shown({
		try { $art.LoadAsync((Get-VoiceFriendsArtworkLocation)) }
		catch { $artStatus.Text = 'Artwork unavailable.' }
		& $load $true $true; $timer.Start()
	})
	try { $null = $form.ShowDialog() } finally {
		$timer.Stop(); $timer.Dispose(); $art.CancelAsync()
		if ($art.Image) { $art.Image.Dispose() }
		if ($list.BackgroundImage) { $list.BackgroundImage.Dispose() }
		if ($bottom.BackgroundImage) { $bottom.BackgroundImage.Dispose() }
		$form.Dispose()
	}
}

if ($MyInvocation.InvocationName -ne '.') {
	if ($ShowFriends) { Show-VoiceFriends -Overlay:$Overlay }
	elseif ($Overlay) {
		$deadline = [datetime]::UtcNow.AddMinutes(5)
		while (-not (Test-UT4GameRunning) -and [datetime]::UtcNow -lt $deadline) { Start-Sleep -Seconds 1 }
		if (Test-UT4GameRunning) { Show-VoiceFriends -Overlay }
	} else { Start-VoiceClient }
}
