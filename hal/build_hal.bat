@echo off
setlocal
cd /d "%~dp0.."
set ZIG=python -m ziglang cc
%ZIG% -target aarch64-linux-musl -shared -fPIC -O2 -nostdlib -nostdinc -Wl,-soname,libc.so -o hal\stub\libc.so hal\stub\libc.c
if errorlevel 1 goto :err
%ZIG% -target aarch64-linux-musl -shared -fPIC -O2 -nostdlib -nostdinc -isystem hal\shim -I hal\include -Wl,--no-as-needed -Lhal\stub -l:libc.so -o hal\gps.default.so hal\gps_hal.c
if errorlevel 1 goto :err
echo BUILD OK
dir /b hal\gps.default.so
exit /b 0
:err
echo BUILD FAILED
exit /b 1