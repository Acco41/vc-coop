@echo off
rem Build client\bin\vccoop.dll (32-bit, gta-vc.exe is x86) with MSVC 2022.
setlocal
cd /d "%~dp0"
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars32.bat" >nul || exit /b 1
if not exist bin mkdir bin
cl /nologo /LD /O2 /MT /EHsc /std:c++17 /W3 /D_CRT_SECURE_NO_WARNINGS /Fobin\ src\vccoop.cpp ..\shared\coop_core\ped_sync.cpp ..\shared\coop_core\ambient_sync.cpp ..\shared\coop_core\garage_sync.cpp /link /OUT:bin\vccoop.dll user32.lib kernel32.lib || exit /b 1
echo built client\bin\vccoop.dll
cl /nologo /O2 /MT /EHsc /std:c++17 /W3 /D_CRT_SECURE_NO_WARNINGS /Fobin\ src\launch.cpp /link /OUT:bin\vccoop_launch.exe kernel32.lib || exit /b 1
echo built client\bin\vccoop_launch.exe
