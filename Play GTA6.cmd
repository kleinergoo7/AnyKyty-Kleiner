@echo off
setlocal
cd /d "%~dp0"
set "INPUT=%~1"
if not defined INPUT (
  for /f "usebackq delims=" %%I in (`powershell -NoProfile -ExecutionPolicy Bypass -Command "Add-Type -AssemblyName System.Windows.Forms; $d=New-Object System.Windows.Forms.OpenFileDialog; $d.Filter='GTA6 package or extracted input (*.pkg;*.zar;*)|*.pkg;*.zar;*|FPKG (*.pkg)|*.pkg|ZArchive (*.zar)|*.zar|All files (*.*)|*.*'; if($d.ShowDialog() -eq 'OK'){$d.FileName}"`) do set "INPUT=%%I"
)
if not defined INPUT (
  echo No FPKG, extracted folder or app0.zar was selected.
  pause
  exit /b 1
)
set "INPUTDIR=%~dp1"
for %%A in ("%INPUT%") do set "INPUTDIR=%%~dpA"
if /i "%INPUT:~-4%"==".pkg" (
  "%~dp0python\python.exe" "%~dp0windows\prepare_gta6.py" --pkg "%INPUT%"
) else if /i "%INPUT:~-4%"==".zar" (
  "%~dp0python\python.exe" "%~dp0windows\prepare_gta6.py" --zar "%INPUT%" --game-dir "%INPUTDIR%"
) else (
  "%~dp0python\python.exe" "%~dp0windows\prepare_gta6.py" --game-dir "%INPUT%"
)
if errorlevel 1 (
  echo.
  echo Preparation failed. The messages above say why.
  pause
  exit /b 1
)
call "%~dp0run-gta6.cmd"
