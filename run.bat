@echo off
rem ===== C Bank launcher for Windows =====
cd /d "%~dp0"

if exist bank.exe goto start

echo Building the bank server...
where gcc >nul 2>nul
if errorlevel 1 goto trycl
gcc -O2 -o bank.exe src\bank_server.c -lws2_32
goto built

:trycl
where cl >nul 2>nul
if errorlevel 1 goto nocompiler
cl /nologo /O2 /Fe:bank.exe src\bank_server.c ws2_32.lib
goto built

:built
if not exist bank.exe goto failed

:start
echo Starting... your browser will open automatically.
bank.exe
pause
goto :eof

:nocompiler
echo.
echo No C compiler was found on this PC.
echo Install one (free), then double-click run.bat again:
echo   Option A (easiest):  open Command Prompt and run
echo       winget install BrechtSanders.WinLibs.POSIX.UCRT
echo     then close and reopen this window.
echo   Option B: install MSYS2 or "Build Tools for Visual Studio".
echo.
pause
goto :eof

:failed
echo.
echo Build failed - see the messages above.
pause
