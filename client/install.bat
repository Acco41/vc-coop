@echo off
rem Install the coop client for VC:MP.
rem
rem Creates %LOCALAPPDATA%\Vice City Multiplayer\0.4.7.C as a copy of the
rem official 0.4.7.1 folder, with VC:MP's game DLLs renamed to *.real.dll and
rem vccoop.dll put in their place. The browser only uses this folder for
rem servers that report version 0.4.7.C (the coop server); every other server
rem keeps using the untouched 0.4.7.1 folder.
rem
rem Uninstall: delete the 0.4.7.C folder.
setlocal
set "VCMP=%LOCALAPPDATA%\Vice City Multiplayer"
set "SRC=%VCMP%\0.4.7.1"
set "DST=%VCMP%\0.4.7.C"
set "DLL=%~dp0bin\vccoop.dll"

if not exist "%SRC%\vcmp-game.dll" (
    echo VC:MP 0.4.7.1 not found in "%SRC%". Join any official server once first.
    goto :failed
)
if not exist "%DLL%" (
    echo "%DLL%" not found. Run client\build.bat first.
    goto :failed
)

echo Copying 0.4.7.1 to 0.4.7.C...
xcopy "%SRC%" "%DST%\" /E /I /Y /Q >nul || goto :failed

for %%N in (vcmp-game vcmp-steam) do (
    copy /Y "%DST%\%%N.dll" "%DST%\%%N.real.dll" >nul || goto :failed
    copy /Y "%DLL%" "%DST%\%%N.dll" >nul || goto :failed
)

echo Coop client installed in "%DST%".
goto :pause


:failed
echo Install failed.
pause
exit /b 1

:pause
pause
exit /b 0