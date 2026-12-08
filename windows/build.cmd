@echo off
rem Builds everything for Windows into out\:
rem   out\pero-host.exe      engine (C++, pen/touch injection, iPad link)
rem   out\app\Pero.exe       tray app + settings UI (C#/WPF, self-contained)
rem   out\PeroSetup.exe      per-user installer with both embedded
rem Needs Visual Studio 2022+ ("Desktop development with C++") and the .NET 10 SDK.
rem   build.cmd           full build
rem   build.cmd host      engine only (fast iteration on host.cpp)
setlocal
cd /d "%~dp0"
if defined VCINSTALLDIR goto build
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -property installationPath`) do set "VSDIR=%%i"
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
:build
if not exist out mkdir out
set CFLAGS=/nologo /O2 /EHsc /std:c++20 /utf-8 /W3 /DUNICODE /D_UNICODE /MT
rc /nologo /fo out\host.res host.rc || exit /b 1
cl %CFLAGS% host.cpp stream.cpp out\host.res /Fo:out\ /Fe:out\pero-host.exe /link /SUBSYSTEM:WINDOWS /MANIFEST:EMBED || exit /b 1
if /i "%~1"=="host" goto done
dotnet publish app\Pero.csproj -c Release -o out\app --nologo -v q || exit /b 1
copy /y out\pero-host.exe out\app\ >nul
rc /nologo /fo out\setup.res setup.rc || exit /b 1
cl %CFLAGS% setup.cpp out\setup.res /Fo:out\ /Fe:out\PeroSetup.exe /link /SUBSYSTEM:WINDOWS /MANIFEST:EMBED || exit /b 1
:done
echo BUILD OK
