param(
	[string]$OutputDirectory = (Join-Path (Split-Path -Parent $PSScriptRoot) 'build-convergence-payload'),
	[string]$CMakeExecutable = 'cmake'
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$proxyBuild = Join-Path $OutputDirectory 'proxy'
$sdkBuild = Join-Path $OutputDirectory 'sdk'
$package = Join-Path $OutputDirectory 'Convergence.zip'

function Invoke-CMake([string[]]$Arguments) {
	& $CMakeExecutable @Arguments
	if ($LASTEXITCODE -ne 0) { throw "CMake failed with exit code $LASTEXITCODE." }
}

Invoke-CMake @('-S', $root, '-B', $proxyBuild, '-A', 'x64')
Invoke-CMake @('--build', $proxyBuild, '--config', 'Release', '--target', 'voicebypass')
Invoke-CMake @('-S', (Join-Path $root 'stub_sdk'), '-B', $sdkBuild, '-A', 'x64',
	'-DSTUB_CONNECTOR_CREATE_SUCCESS=ON', '-DSTUB_LOGIN_SUCCESS=ON',
	'-DSTUB_GROUP_CREATE_SUCCESS=ON', '-DSTUB_SESSION_ADD_SUCCESS=ON',
	'-DSTUB_TRANSMIT_ALL_SUCCESS=ON', '-DSTUB_PARTICIPANT_ADDED_SUCCESS=ON',
	'-DSTUB_REAL_AUDIO=ON')
Invoke-CMake @('--build', $sdkBuild, '--config', 'Release', '--target', 'vivoxsdk_x64')
$files = @((Join-Path $proxyBuild 'Release\version.dll'), (Join-Path $sdkBuild 'Release\vivoxsdk_x64.dll'))
foreach ($file in $files) {
	if (-not (Test-Path -LiteralPath $file -PathType Leaf)) { throw "Missing build output: $file" }
}
Invoke-CMake @("-DPROXY_FILE=$($files[0])", "-DSOURCE_DIR=$root", '-P', (Join-Path $root 'tools\check_proxy_no_probe.cmake'))
Compress-Archive -LiteralPath $files -DestinationPath $package -Force
Write-Output "Built $package"
Get-FileHash -LiteralPath ($files + $package) -Algorithm SHA256 | Format-Table -AutoSize
