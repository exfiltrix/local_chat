@echo off
setlocal
REM Build standalone Release exes with static MSVC runtime into dist\
REM Usage: double-click or run from cmd/PowerShell

set "ROOT=%~dp0"
set "DIST=%ROOT%dist"
cd /d "%ROOT%" || exit /b 1

REM Clean and recreate dist
if exist "%DIST%" rmdir /s /q "%DIST%"
mkdir "%DIST%"

set "CLFLAGS=/nologo /std:c++17 /EHsc /O2 /DNDEBUG /MT"

echo [1/3] Building server.exe ...
cl %CLFLAGS% src\server.cpp ws2_32.lib /Fe:"%DIST%\server.exe"
if errorlevel 1 (
  echo Failed to build server.exe
  exit /b 1
)

echo [2/3] Building client.exe ...
cl %CLFLAGS% src\client.cpp ws2_32.lib /Fe:"%DIST%\client.exe"
if errorlevel 1 (
  echo Failed to build client.exe
  exit /b 1
)

echo [3/3] Copying helper scripts and README ...
copy /y "%ROOT%server_start.bat" "%DIST%\">nul
copy /y "%ROOT%client_start.bat" "%DIST%\">nul
copy /y "%ROOT%RUN.md" "%DIST%\">nul

echo.
echo Done. Files in %DIST%:
dir "%DIST%"
echo.
echo Launch: server_start.bat (server), client_start.bat (client)
pause
