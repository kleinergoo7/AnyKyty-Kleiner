@echo off
setlocal EnableExtensions
cd /d "%~dp0"
set "INPUT=%~1"
set "GAMEDIR=%~2"
set "ZARDIR="
if not defined INPUT (
  for /f "usebackq delims=" %%I in (`powershell -NoProfile -ExecutionPolicy Bypass -Command "Add-Type -AssemblyName System.Windows.Forms; $d=New-Object System.Windows.Forms.OpenFileDialog; $d.Filter='ZArchive (*.zar)|*.zar|All files (*.*)|*.*'; if($d.ShowDialog() -eq 'OK'){$d.FileName}"`) do set "INPUT=%%I"
)
if not defined INPUT (
  echo No .zar was selected.
  pause
  exit /b 1
)
for %%A in ("%INPUT%") do set "ZARDIR=%%~dpA"
if not defined GAMEDIR set "GAMEDIR=%ZARDIR%"
if "%GAMEDIR:~-1%"=="\" set "GAMEDIR=%GAMEDIR:~0,-1%"
if not exist "%~dp0python\python.exe" (
  echo python\python.exe was not found next to this script.
  pause
  exit /b 1
)
"%~dp0python\python.exe" "%~dp0tools\zar_diag.py" --zar "%INPUT%" --game-dir "%GAMEDIR%" --output "%ZARDIR%zar-diag.log"
set "RESULT=%ERRORLEVEL%"
echo.
if exist "%ZARDIR%zar-diag.log" (
  echo Wrote %ZARDIR%zar-diag.log
  echo.
  type "%ZARDIR%zar-diag.log"
) else (
  echo No log was written. See the messages above.
)
echo.
pause
exit /b %RESULT%
