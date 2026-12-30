@echo off
rem Builds build\bin\hephaestus.exe. Needs the free "Build Tools for Visual Studio" with the C++ workload.
setlocal
cd /d "%~dp0.."
call scripts\env.cmd cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release %* || exit /b 1
call scripts\env.cmd cmake --build build || exit /b 1
echo.
echo Built build\bin\hephaestus.exe
