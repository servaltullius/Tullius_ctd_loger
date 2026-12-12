@echo off
rem Called inside the build scripts' SETLOCAL. vcvars64 needs reg.exe to
rem discover the SDK, but can report success without the SDK if it is missing.
setlocal DisableDelayedExpansion
if not defined PATH goto :system
set "pathStart=%PATH:~0,1%"
if not defined pathStart goto :oversized
for %%T in (reg.exe) do if not "%%~$PATH:T"=="" exit /b 0
:system
rem Expand after parsing so quoted paths containing ampersands survive.
endlocal
setlocal EnableDelayedExpansion
for /f "delims=" %%P in ("%SystemRoot%\System32;!PATH!") do endlocal & set "PATH=%%P"
exit /b 0

:oversized
rem cmd cannot expand an inherited PATH over 8191 characters. FOR's file
rem search can still find the caller's tools, preserving their selection.
set "shortPath=%SystemRoot%\System32;%SystemRoot%;%SystemRoot%\System32\WindowsPowerShell\v1.0"
for %%T in (python.exe git.exe dotnet.exe cmake.exe ninja.exe pwsh.exe) do call :append %%T
endlocal & set "PATH=%shortPath%"
exit /b 0

:append
for %%F in (%1) do if not "%%~$PATH:F"=="" for %%D in ("%%~$PATH:F") do set "shortPath=%shortPath%;%%~dpD"
exit /b 0
