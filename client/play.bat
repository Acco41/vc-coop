@echo off
rem Joins a coop server without the VC:MP browser.
rem Usage: play.bat NAME [HOST] [PORT]      (defaults: 127.0.0.1 8200)
rem Run install.bat first. NAME may not contain spaces or "-" (VC:MP's own
rem command-line parser stops there). Two windows on one PC: run it twice with
rem two names.
setlocal
set "NAME=%~1"
set "HOST=%~2"
set "PORT=%~3"
if "%NAME%"=="" set /p "NAME=Nickname: "
if "%HOST%"=="" set "HOST=127.0.0.1"
if "%PORT%"=="" set "PORT=8200"
rem The GTA VC 1.0 exe: set VC_GAME_EXE, or put `set "VC_GAME_EXE=..."` in
rem client\local.bat (not in git; see local.bat.example).
if exist "%~dp0local.bat" call "%~dp0local.bat"
if "%VC_GAME_EXE%"=="" (
    echo Set VC_GAME_EXE to your gta-vc.exe ^(see client\local.bat.example^).
    pause
    exit /b 1
)
set "GAME=%VC_GAME_EXE%"
set "DLL=%LOCALAPPDATA%\Vice City Multiplayer\0.4.7.C\vcmp-game.dll"
if not exist "%DLL%" (
    echo "%DLL%" not found: run client\install.bat first.
    pause
    exit /b 1
)
"%~dp0bin\vccoop_launch.exe" "%GAME%" "%DLL%" -c -h %HOST% -p %PORT% -n %NAME% || pause
