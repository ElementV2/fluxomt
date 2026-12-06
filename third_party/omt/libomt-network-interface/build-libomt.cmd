@echo off
rem Rebuilds FluxOMT's libomt.dll: libomtnet v1.0.0.19 + 0001-NetworkInterface-setting.patch
rem + 0002-Total-bytes-sent.patch + 0003-Receivers-count.patch + 0004-Send-drops.patch,
rem wrapped by libomt (commit bb4b67b, version 1.0.0.19), compiled with .NET 8 NativeAOT.
rem Needs: git, the .NET 8 SDK, Visual Studio 2022 C++ build tools.
rem Usage: build-libomt.cmd [work folder]   (default: %TEMP%\fluxomt-libomt)
setlocal
set "HERE=%~dp0"
set "WORK=%~1"
if "%WORK%"=="" set "WORK=%TEMP%\fluxomt-libomt"
if exist "%WORK%" rmdir /s /q "%WORK%"
mkdir "%WORK%" || exit /b 1
git clone -q --depth 1 --branch v1.0.0.19 https://github.com/openmediatransport/libomtnet.git "%WORK%\libomtnet" || exit /b 1
git clone -q https://github.com/openmediatransport/libomt.git "%WORK%\libomt" || exit /b 1
git -C "%WORK%\libomt" checkout -q bb4b67be8e5964f1017592b9fc5406495e704e5d || exit /b 1
git -C "%WORK%\libomtnet" apply --whitespace=nowarn "%HERE%0001-NetworkInterface-setting.patch" || exit /b 1
git -C "%WORK%\libomtnet" apply --whitespace=nowarn "%HERE%0002-Total-bytes-sent.patch" || exit /b 1
git -C "%WORK%\libomtnet" apply --whitespace=nowarn "%HERE%0003-Receivers-count.patch" || exit /b 1
git -C "%WORK%\libomtnet" apply --whitespace=nowarn "%HERE%0004-Send-drops.patch" || exit /b 1

set "PATH=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer;%PATH%"
call "%ProgramFiles(x86)%\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1
if errorlevel 1 call "%ProgramFiles%\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1
set DOTNET_CLI_TELEMETRY_OPTOUT=1
set DOTNET_NOLOGO=1
rem vcvars sets Platform=x64, which would move the libomtnet output away from where libomt looks for it
set Platform=
dotnet build "%WORK%\libomtnet\libomtnet.csproj" -c Release -f netstandard2.0 || exit /b 1
dotnet publish "%WORK%\libomt\libomt.csproj" -r win-x64 -c Release || exit /b 1
copy /y "%WORK%\libomt\bin\Release\net8.0\win-x64\publish\libomt.dll" "%HERE%..\libomt.dll" || exit /b 1
echo OK: %HERE%..\libomt.dll
