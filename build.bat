@echo off
setlocal enabledelayedexpansion

set "GXX="
set "WINDRES="

where g++.exe >nul 2>&1
if %errorlevel%==0 (
    set "GXX=g++.exe"
    set "WINDRES=windres.exe"
) else (
    for /d %%D in ("%LOCALAPPDATA%\Microsoft\WinGet\Packages\BrechtSanders.WinLibs.POSIX.UCRT*") do (
        if exist "%%D\mingw64\bin\g++.exe" (
            set "PATH=%%D\mingw64\bin;%PATH%"
            set "GXX=%%D\mingw64\bin\g++.exe"
            set "WINDRES=%%D\mingw64\bin\windres.exe"
        )
    )
)

if "%GXX%"=="" (
    echo [ERROR] g++.exe not found. Install WinLibs MinGW-w64:
    echo   winget install BrechtSanders.WinLibs.POSIX.UCRT
    exit /b 1
)

if not exist build_light mkdir build_light

echo [1/2] Compiling Win32 resources...
"%WINDRES%" -I res res\resource.rc -O coff -o build_light\resource.o
if errorlevel 1 exit /b 1

echo [2/2] Building standalone TAH_Light.exe...
"%GXX%" -std=c++17 -Os -s -Wall -Wextra ^
    -finput-charset=UTF-8 ^
    -DUNICODE -D_UNICODE -DWIN32_LEAN_AND_MEAN -DNOMINMAX -D_WIN32_WINNT=0x0A00 ^
    -ffunction-sections -fdata-sections ^
    -mwindows -municode -static ^
    -Wl,--gc-sections ^
    src\main.cpp ^
    src\config.cpp ^
    src\dark_ui.cpp ^
    src\gip_unlocker.cpp ^
    src\hid_client.cpp ^
    src\mic_monitor.cpp ^
    src\tray.cpp ^
    src\usb_tools.cpp ^
    build_light\resource.o ^
    -o TAH_Light.exe ^
    -lcomctl32 -ldwmapi -lshell32 -ladvapi32 -lole32 -lhid -lsetupapi -lwinmm -lcfgmgr32 -lpsapi -lgdi32 -luser32

if errorlevel 1 exit /b 1

for %%A in (TAH_Light.exe) do echo [OK] Built TAH_Light.exe (%%~zA bytes)
endlocal
