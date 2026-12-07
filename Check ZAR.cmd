@echo off
cd /d "%~dp0"
AnyKyty.exe diag-gui
if errorlevel 1 pause
