@echo off
setlocal EnableExtensions
cd /d "%~dp0"
set "INPUT=%~1"
if not defined INPUT goto choose

if exist "%INPUT%\" (
  set "KIND=folder"
  set "GAMEDIR=%INPUT%"
  goto run
)
for %%A in ("%INPUT%") do set "INPUTDIR=%%~dpA"
if /i "%INPUT:~-4%"==".pkg" (
  set "KIND=pkg"
  goto run
)
if /i "%INPUT:~-4%"==".zar" (
  set "KIND=zar"
  set "GAMEDIR=%INPUTDIR%"
  goto run
)
rem A file was selected.  Use its folder: this is the common case when the
rem user picks eboot.bin or app0.zar through the file dialog.
set "KIND=folder"
set "GAMEDIR=%INPUTDIR%"
goto run

:choose
echo.
echo Select the game input:
echo   1. FPKG package (.pkg)
echo   2. ZArchive (app0.zar)
echo   3. Extracted game folder
echo.
choice /c 123 /n /m "Choice [1-3]: "
if errorlevel 3 goto choose_folder
if errorlevel 2 goto choose_zar
goto choose_pkg

:choose_pkg
for /f "usebackq delims=" %%I in (`powershell -NoProfile -ExecutionPolicy Bypass -Command "Add-Type -AssemblyName System.Windows.Forms; $d=New-Object System.Windows.Forms.OpenFileDialog; $d.Filter='FPKG (*.pkg)|*.pkg|All files (*.*)|*.*'; if($d.ShowDialog() -eq 'OK'){$d.FileName}"`) do set "INPUT=%%I"
if not defined INPUT goto cancelled
set "KIND=pkg"
goto run

:choose_zar
for /f "usebackq delims=" %%I in (`powershell -NoProfile -ExecutionPolicy Bypass -Command "Add-Type -AssemblyName System.Windows.Forms; $d=New-Object System.Windows.Forms.OpenFileDialog; $d.Filter='ZArchive (*.zar)|*.zar|All files (*.*)|*.*'; if($d.ShowDialog() -eq 'OK'){$d.FileName}"`) do set "INPUT=%%I"
if not defined INPUT goto cancelled
set "KIND=zar"
for %%A in ("%INPUT%") do set "GAMEDIR=%%~dpA"
goto run

:choose_folder
for /f "usebackq delims=" %%I in (`powershell -NoProfile -ExecutionPolicy Bypass -Command "Add-Type -AssemblyName System.Windows.Forms; $d=New-Object System.Windows.Forms.FolderBrowserDialog; $d.Description='Select the extracted game folder (or the folder containing app0.zar)'; if($d.ShowDialog() -eq 'OK'){$d.SelectedPath}"`) do set "INPUT=%%I"
if not defined INPUT goto cancelled
set "KIND=folder"
set "GAMEDIR=%INPUT%"
goto run

:cancelled
echo No input was selected.
pause
exit /b 1

:run
if "%KIND%"=="pkg" goto run_pkg
if "%GAMEDIR:~-1%"=="\" set "GAMEDIR=%GAMEDIR:~0,-1%"
if "%KIND%"=="zar" goto run_zar
goto run_folder

:run_pkg
"%~dp0python\python.exe" "%~dp0windows\prepare_gta6.py" --pkg "%INPUT%"
goto after

:run_zar
"%~dp0python\python.exe" "%~dp0windows\prepare_gta6.py" --zar "%INPUT%" --game-dir "%GAMEDIR%"
goto after

:run_folder
"%~dp0python\python.exe" "%~dp0windows\prepare_gta6.py" --game-dir "%GAMEDIR%"
goto after

:after
if errorlevel 1 (
  echo.
  echo Preparation failed. The messages above say why.
  pause
  exit /b 1
)
call "%~dp0run-gta6.cmd"
