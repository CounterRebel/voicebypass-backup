@echo off
REM Convenience script for the isolated replacement-SDK test suites only.
REM It does NOT touch UT4, go.cmd, rollback.cmd, or the proxy project
REM (voicebypass.vcxproj); it only builds and runs the
REM standalone CMake projects under stub_sdk\ and audio\.
REM
REM Prerequisite: each build directory listed below must already have a
REM configured CMake cache (CMakeCache.txt). This script only builds and
REM tests existing configurations; it does not run `cmake` configure steps,
REM since the three configurations (default, synthetic-success opt-in, and
REM audio) need different generator/option choices made once up front.
REM
REM Usage: run-isolated-tests.cmd [Release|Debug]
REM Default configuration is Release.

setlocal
set CONFIG=%1
if "%CONFIG%"=="" set CONFIG=Release

set VCVARS="C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat"
set CMAKE="C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
set ROOT=%~dp0

call %VCVARS% >nul
if errorlevel 1 (
	echo Failed to initialize the MSVC build environment via vcvars64.bat.
	exit /b 1
)

set OVERALL=0

for %%D in ("stub_sdk\build" "stub_sdk\build-synthetic" "audio\build") do (
	echo.
	echo === Building and testing %%~D [%CONFIG%] ===
	pushd "%ROOT%%%~D"
	%CMAKE% --build . --config %CONFIG%
	if errorlevel 1 (
		echo Build failed for %%~D
		set OVERALL=1
	) else (
		ctest -C %CONFIG% --output-on-failure
		if errorlevel 1 set OVERALL=1
	)
	popd
)

echo.
if "%OVERALL%"=="0" (
	echo All isolated test suites passed.
) else (
	echo One or more isolated test suites failed. See output above.
)
exit /b %OVERALL%
