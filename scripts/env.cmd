@echo off
setlocal
rem Puts the MSVC compiler, CMake and Ninja on PATH, then runs the given command.
rem Usage: scripts\env.cmd cmake --build build
set "HPVS="
for %%E in (BuildTools Community Professional Enterprise) do for %%V in (18 2022) do for %%P in ("%ProgramFiles%" "%ProgramFiles(x86)%") do (
  if not defined HPVS if exist "%%~P\Microsoft Visual Studio\%%V\%%E\VC\Auxiliary\Build\vcvarsall.bat" set "HPVS=%%~P\Microsoft Visual Studio\%%V\%%E"
)
if not defined HPVS (
  echo No Visual Studio C++ build tools found. Install "Desktop development with C++" from https://visualstudio.microsoft.com/downloads/ 1>&2
  exit /b 1
)
set "PATH=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer;%PATH%"
call "%HPVS%\VC\Auxiliary\Build\vcvarsall.bat" x64 >nul || exit /b 1
set "PATH=%HPVS%\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin;%HPVS%\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja;%PATH%"
%*
