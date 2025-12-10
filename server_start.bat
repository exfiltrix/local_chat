@echo off
setlocal

REM Start server on given host/port (defaults below)
set "HOST=192.168.100.119"
set "PORT=5555"

echo Starting server on %HOST%:%PORT% ...
server.exe %HOST% %PORT%





