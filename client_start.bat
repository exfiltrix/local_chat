@echo off
setlocal

REM Set your username here (only A-Z/0-9/_ recommended)
set "USERNAME=myname"

REM Server address/port (change HOST if server IP changes)
set "HOST=192.168.100.119"
set "PORT=5555"

echo Connecting as %USERNAME% to %HOST%:%PORT% ...
client.exe %USERNAME% %HOST% %PORT%





