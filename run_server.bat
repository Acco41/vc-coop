@echo off
rem Build the coop plugin, then run the stock server with it (port 8200).
rem Run from anywhere: paths are relative to this file.
setlocal
cd /d "%~dp0"

if not exist "server\scm\models.txt" (
    echo Generating script data...
    python plugin\tools\gen_data.py || goto :failed
)

echo Building plugin...
"C:\Program Files\Git\bin\bash.exe" plugin/build.sh || goto :failed

echo Starting server on port 8200...
cd server
"%~dp0server\server64.exe"
goto :eof

:failed
echo.
echo Build failed, server not started.
pause
exit /b 1
