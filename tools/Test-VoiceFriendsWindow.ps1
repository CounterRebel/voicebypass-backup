param([switch]$VerifyRenderedRows)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'Start-UT4Voice.ps1')
Add-Type -AssemblyName System.Windows.Forms
Add-Type -AssemblyName System.Drawing
$script:artworkPath = Join-Path ([IO.Path]::GetTempPath()) ('voice-friends-test-' + [guid]::NewGuid().ToString('N') + '.png')
$fixture = New-Object Drawing.Bitmap(20, 10)
$fixtureGraphics = [Drawing.Graphics]::FromImage($fixture)
try {
 $fixtureGraphics.FillRectangle([Drawing.Brushes]::Red, 0, 0, 10, 5)
 $fixtureGraphics.FillRectangle([Drawing.Brushes]::Lime, 10, 0, 10, 5)
 $fixtureGraphics.FillRectangle([Drawing.Brushes]::Blue, 0, 5, 10, 5)
 $fixtureGraphics.FillRectangle([Drawing.Brushes]::White, 10, 5, 10, 5)
 $fixture.Save($script:artworkPath, [Drawing.Imaging.ImageFormat]::Png)
} finally { $fixtureGraphics.Dispose(); $fixture.Dispose() }
function Get-VoiceFriendsArtworkLocation { return $script:artworkPath }
function Get-SavedFriendsCredential([string]$Name) { return 'synthetic' }
function Get-VoiceFriends([string]$Username, [string]$Password) {
 return [pscustomobject]@{ Friends = @([pscustomobject]@{ Id = '11111111111111111111111111111111'; Name = 'Alice'; Status = 'Friend' }, [pscustomobject]@{ Id = '22222222222222222222222222222222'; Name = 'Bob'; Status = 'Incoming request' }) }
}
function Get-VoicePresence([string[]]$AccountIds) {
 if ($script:presenceFailure) { throw 'fixture debug output from voice_login.exe' }
 return @{ '11111111111111111111111111111111' = $true }
}
function Get-VoiceMatchPresence([string[]]$AccountIds) {
 if ($script:friendMatchMissing) { return @{} }
 $openSlots = if ($script:friendMatchFull) { 0 } else { 2 }
 return @{ '11111111111111111111111111111111' = [pscustomobject]@{ Id = 'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa'; Address = '203.0.113.8'; Port = 7777; ServerName = 'Fixture Match'; OpenPublicPlayers = $openSlots; OpenPrivatePlayers = 0; IsFull = ($openSlots -eq 0); AllowJoinInProgress = $true; TrustLevel = 1 } }
}
function Confirm-VoiceFriendMatchJoin([string]$FriendName, $Match, $Owner) { throw 'Join must not request confirmation.' }
function Invoke-VoiceFriendJoinRequest([string]$Username, [string]$Password, [string]$ServerId) { $script:joinedSession = $ServerId }
function Send-VoiceJoinCommand([string]$Address, [int]$Port, [string]$FriendId) { $script:joinAddress = Get-VoiceJoinCommand $Address $Port $FriendId }
$script:joinedSession = $null
$script:joinAddress = $null
$script:friendMatchMissing = $false
$script:friendMatchFull = $false
$script:presenceFailure = $false
$script:observed = $false
$script:failure = $null
$script:ticks = 0
function Test-UT4GameRunning { return $true }
$timer = New-Object Windows.Forms.Timer
$timer.Interval = 200
$timer.Add_Tick({
 $window = @([Windows.Forms.Application]::OpenForms | Where-Object { $_.Text -eq 'Convergence Friends List' }) | Select-Object -First 1
 if (-not $window) { return }
 try {
  $script:ticks++
  $art = $window.Controls['ArtworkImage']; $panel = $window.Controls['FriendsActions']; $artStatus = $panel.Controls['ArtworkStatus']
  if ($artStatus.Visible) {
   if ($artStatus.Text -eq 'Artwork unavailable.' -or $script:ticks -gt 50) { throw 'Artwork did not load.' }
   return
  }
  $list = @($window.Controls | Where-Object { $_ -is [Windows.Forms.ListView] }) | Select-Object -First 1
  if (-not $art.Image -or -not $list.BackgroundImage -or -not $panel.BackgroundImage -or
      $list.BackgroundImage.Width -ne $list.Width -or $list.BackgroundImage.Height -ne $list.Height -or
      $panel.BackgroundImage.Width -ne $panel.Width -or $panel.BackgroundImage.Height -ne $panel.Height) { throw 'Artwork does not cover the list and footer.' }
  $window.ClientSize = New-Object Drawing.Size(700, 500)
  if ($list.BackgroundImage.Width -ne $list.Width -or $list.BackgroundImage.Height -ne $list.Height -or $panel.BackgroundImage.Width -ne $panel.Width) { throw 'Artwork did not resize with the window.' }
  if (-not $list.OwnerDraw) { throw 'Friend rows are not configured to draw over artwork.' }
  $red = $list.BackgroundImage.GetPixel([int]($list.Width * 0.1), [int]($list.Height * 0.1))
  $green = $list.BackgroundImage.GetPixel([int]($list.Width * 0.9), [int]($list.Height * 0.1))
  $blue = $panel.BackgroundImage.GetPixel([int]($panel.Width * 0.1), [int]($panel.Height * 0.8))
  $white = $panel.BackgroundImage.GetPixel([int]($panel.Width * 0.9), [int]($panel.Height * 0.8))
  if ($red.R -lt 240 -or $red.G -gt 10 -or $red.B -gt 10 -or
      $green.G -lt 240 -or $green.R -gt 10 -or $green.B -gt 10 -or
      $blue.B -lt 240 -or $blue.R -gt 10 -or $blue.G -gt 10 -or
      $white.R -lt 240 -or $white.G -lt 240 -or $white.B -lt 240) { throw 'The full image must cover the window without darkening or cropping.' }
  $label = $panel.Controls['FriendsStatus']
  $notice = $panel.Controls['TemporaryNotice']
  $join = @($panel.Controls | Where-Object { $_ -is [Windows.Forms.Button] -and $_.Text -eq "Join Friend's Match" }) | Select-Object -First 1
  $refresh = @($panel.Controls | Where-Object { $_ -is [Windows.Forms.Button] -and $_.Text -eq 'Refresh' }) | Select-Object -First 1
  if (-not $list -or $list.Items.Count -ne 2 -or -not $join -or -not $refresh -or -not $label) { throw 'Friends window controls are missing.' }
  if (-not $notice -or -not $notice.Visible -or $notice.Text -cne 'Temporary friends list until master server updates are available again.') { throw 'The temporary friends list notice is missing.' }
  if ($join -isnot [VoiceFriendsButton] -or $refresh -isnot [VoiceFriendsButton] -or -not $refresh.Enabled) { throw 'Action buttons are not styled or refresh is disabled.' }
  $buttonImage = New-Object Drawing.Bitmap($join.Width, $join.Height)
  try {
   $join.Enabled = $false; $join.DrawToBitmap($buttonImage, (New-Object Drawing.Rectangle(0, 0, $join.Width, $join.Height)))
   $disabledColor = $buttonImage.GetPixel(5, 5)
   $join.Enabled = $true; $join.DrawToBitmap($buttonImage, (New-Object Drawing.Rectangle(0, 0, $join.Width, $join.Height)))
   $enabledColor = $buttonImage.GetPixel(5, 5)
   if (-not [Windows.Forms.SystemInformation]::HighContrast -and ($disabledColor.ToArgb() -eq $enabledColor.ToArgb() -or $enabledColor.B -le $enabledColor.R)) { throw 'Action button states are not visually distinct.' }
  } finally { $buttonImage.Dispose(); $join.Enabled = $false }
  if ($VerifyRenderedRows) {
   $list.Items[0].Selected = $false; $list.Items[1].Selected = $false
   $window.TopMost = $true; $window.Activate(); $window.Refresh(); [Windows.Forms.Application]::DoEvents()
   $bounds = $list.Items[0].Bounds; $y = $bounds.Top + [int]($bounds.Height / 2)
   $sample = New-Object Drawing.Bitmap(1, 1); $screen = [Drawing.Graphics]::FromImage($sample)
   try {
    foreach ($x in @(180, 400, 580)) {
     $point = $list.PointToScreen((New-Object Drawing.Point($x, $y)))
     $screen.CopyFromScreen($point, [Drawing.Point]::Empty, (New-Object Drawing.Size(1, 1)))
     $pixel = $sample.GetPixel(0, 0); $expected = $list.BackgroundImage.GetPixel($x, $y)
     if ([Math]::Abs($pixel.R - $expected.R) -gt 5 -or [Math]::Abs($pixel.G - $expected.G) -gt 5 -or [Math]::Abs($pixel.B - $expected.B) -gt 5) { throw "Artwork is not visible behind populated column at x=$x`: $pixel" }
    }
    $list.Focus() | Out-Null; $list.Items[0].Selected = $true; $list.Refresh(); [Windows.Forms.Application]::DoEvents()
    $point = $list.PointToScreen((New-Object Drawing.Point(180, $y)))
    $screen.CopyFromScreen($point, [Drawing.Point]::Empty, (New-Object Drawing.Size(1, 1)))
    $pixel = $sample.GetPixel(0, 0); $highlight = [Drawing.SystemColors]::Highlight
    if ($pixel.ToArgb() -ne $highlight.ToArgb()) { throw 'Selected friend does not show a visible selection highlight.' }
   } finally { $window.TopMost = $false; $screen.Dispose(); $sample.Dispose() }
  }
  $list.Items[0].Selected = $true
  if ($list.Items[0].Text -cne 'Alice' -or $list.Items[0].SubItems[2].Text -cne 'Online (In Match)' -or $list.Items[1].SubItems[1].Text -cne 'Incoming request' -or $list.Items[1].SubItems[2].Text -cne 'N/A' -or $label.Text -cne '' -or $window.TopMost -or -not $join.Enabled) { throw 'Friends window contents or match join eligibility are incorrect.' }
  $list.Items[1].Selected = $true
  if ($join.Enabled) { throw 'Join button remained enabled for a friend without joinable match data.' }
  $list.Items[0].Selected = $true
  $join.PerformClick()
  if ($script:joinedSession -cne 'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa' -or $script:joinAddress -cne 'open 203.0.113.8:7777?Friend=11111111111111111111111111111111') { throw 'Join button did not register and hand off the selected friend match.' }
  $script:joinedSession = $null; $script:joinAddress = $null
  $onDoubleClick = [Windows.Forms.Control].GetMethod('OnDoubleClick', [Reflection.BindingFlags]'Instance,NonPublic')
  $null = $onDoubleClick.Invoke($list, @([EventArgs]::Empty))
  if ($script:joinedSession -cne 'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa' -or $script:joinAddress -cne 'open 203.0.113.8:7777?Friend=11111111111111111111111111111111') { throw 'Double-click did not register and hand off the selected friend match.' }
  $script:friendMatchMissing = $true
  $join.PerformClick()
  if ($label.Text -cne '"Alice" is not in a match.') { throw 'A friend with no match did not show their name in the inline note at the bottom of the window.' }
  $script:friendMatchMissing = $false
  $script:friendMatchFull = $true
  $join.PerformClick()
  if ($label.Text -cne 'The match with "Alice" is full.') { throw 'A full friend match did not show the full-match note in the window footer.' }
  $script:friendMatchFull = $false; $script:friendMatchMissing = $true; $script:presenceFailure = $true
  $refresh.PerformClick()
  if ($label.Text -cne 'Some presence information is unavailable.' -or $list.Items[0].SubItems[2].Text -cne 'Unknown') { throw 'Presence failure must show a simple notice and unknown presence, without technical details.' }
  $script:presenceFailure = $false; $script:friendMatchMissing = $false
  $refresh.PerformClick()
  if ($label.Text -cne '' -or $list.Items[0].SubItems[2].Text -cne 'Online (In Match)') { throw 'Presence recovery did not clear the notice and restore match presence.' }
  $script:observed = $true
 } catch { $script:failure = $_.Exception.Message }
 finally { if ($script:observed -or $script:failure) { $timer.Stop(); $window.Close() } }
})
$timer.Start()
try { Show-VoiceFriends -Overlay } finally { $timer.Stop(); $timer.Dispose(); Remove-Item -LiteralPath $script:artworkPath -Force }
if (-not $observed) { throw "Friends window test failed: $failure" }

$script:observed = $false; $script:failure = $null; $script:ticks = 0
$timer = New-Object Windows.Forms.Timer; $timer.Interval = 200
$timer.Add_Tick({
 $window = @([Windows.Forms.Application]::OpenForms | Where-Object { $_.Text -eq 'Convergence Friends List' }) | Select-Object -First 1
 if (-not $window) { return }
 try {
  $script:ticks++
  $status = $window.Controls['FriendsActions'].Controls['ArtworkStatus']
  if ($status.Visible -and $status.Text -eq 'Artwork unavailable.') { $script:observed = $true }
  elseif ($script:ticks -le 50) { return }
  else { throw 'Missing artwork did not report an error.' }
 } catch { $script:failure = $_.Exception.Message }
 finally { if ($script:observed -or $script:failure) { $timer.Stop(); $window.Close() } }
})
$timer.Start()
try { Show-VoiceFriends -Overlay } finally { $timer.Stop(); $timer.Dispose() }
if (-not $observed) { throw "Friends artwork failure test failed: $failure" }
Write-Output 'PASS: friends window displays artwork, handles missing artwork, and preserves presence and join behavior.'
