@echo off
cd /d "%~dp0"
AnyKyty.exe %*
if errorlevel 1 pause
