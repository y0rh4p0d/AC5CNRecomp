@echo off
cd /d "%~dp0"
set "ISO_PATH="
if not "%~1"=="" (
    if /i "%~x1"==".iso" (
        set "ISO_PATH=%~1"
        shift
    )
)
if "%ISO_PATH%"=="" (
    for %%F in ("*.iso") do if not defined ISO_PATH set "ISO_PATH=%%~fF"
)
if "%ISO_PATH%"=="" (
    echo Error: No .iso file found. Place your SLPS_254.18 / CN ISO next to play_cn.bat or drag it onto this script.
    pause
    exit /b 1
)
"build\x64\ac5.exe" --data generated_jp --disc "%ISO_PATH%" --watchdog 0 %1 %2 %3 %4 %5 %6
