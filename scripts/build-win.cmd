@echo off
setlocal
set "EXITCODE=0"

pushd "%~dp0.." >nul 2>&1
if errorlevel 1 (
  echo ERROR: failed to enter repo root from "%~dp0.."
  exit /b 4
)

set "SRC=%CD%"
call "%SRC%\scripts\build-path.cmd"
set "OUTPUT_ROOT="
for /f "delims=" %%D in ('python -B scripts\build_root.py') do set "OUTPUT_ROOT=%%D"
if not defined OUTPUT_ROOT (
  echo ERROR: unable to resolve the build root
  set "EXITCODE=1"
  goto :cleanup
)

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
set "VSROOT="
if exist "%VSWHERE%" (
  for /f "usebackq tokens=* delims=" %%I in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do (
    set "VSROOT=%%I"
  )
)

if not defined VSROOT set "VSROOT=C:\Program Files\Microsoft Visual Studio\2022\Community"
if not exist "%VSROOT%\VC\Auxiliary\Build\vcvars64.bat" (
  echo ERROR: vcvars64.bat not found under "%VSROOT%"
  set "EXITCODE=2"
  goto :cleanup
)

call "%VSROOT%\VC\Auxiliary\Build\vcvars64.bat"
if errorlevel 1 (
  set "EXITCODE=1"
  goto :cleanup
)

if not defined VCPKG_ROOT set "VCPKG_ROOT=%VSROOT%\VC\vcpkg"
if not exist "%VCPKG_ROOT%\scripts\buildsystems\vcpkg.cmake" (
  echo ERROR: vcpkg toolchain not found: "%VCPKG_ROOT%\scripts\buildsystems\vcpkg.cmake"
  set "EXITCODE=3"
  goto :cleanup
)

set "BUILD=%OUTPUT_ROOT%\build-win"
set "CMAKE=%VSROOT%\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
set "NINJA=%VSROOT%\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe"
if not exist "%CMAKE%" set "CMAKE=cmake"
if not exist "%NINJA%" set "NINJA=ninja"

"%CMAKE%" -S "%SRC%" -B "%BUILD%" -G Ninja ^
  -DCMAKE_MAKE_PROGRAM="%NINJA%" ^
  -DCMAKE_TOOLCHAIN_FILE="%VCPKG_ROOT%\scripts\buildsystems\vcpkg.cmake" ^
  -DCMAKE_BUILD_TYPE=RelWithDebInfo ^
  -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
if errorlevel 1 (
  set "EXITCODE=1"
  goto :cleanup
)

"%CMAKE%" --build "%BUILD%"
if errorlevel 1 (
  set "EXITCODE=1"
  goto :cleanup
)

echo Built successfully: %BUILD%
goto :cleanup

:cleanup
popd >nul
exit /b %EXITCODE%
