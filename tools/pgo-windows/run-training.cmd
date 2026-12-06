@echo off
setlocal EnableExtensions
cd /d "%~dp0"

for /f "delims=" %%i in ('powershell -NoProfile -Command "Get-Date -Format yyyyMMddTHHmmss"') do set "STAMP=%%i"
if "%STAMP%"=="" set "STAMP=run"
set "PROFILE_DIR=%CD%\profiles-%STAMP%"
mkdir "%PROFILE_DIR%" 2>nul

rem One raw profile per process. The LLVM runtime expands %p (pid), %m (module
rem signature) and %c (continuous mode); kyty_gpu.prx uses KYTY_PGO_DIR instead.
set "LLVM_PROFILE_FILE=%PROFILE_DIR%\anykyty-%%p-%%m.profraw"
set "KYTY_PGO_DIR=%PROFILE_DIR%"
set "KYTY_PGO_WRITE_SECONDS=10"
set "KYTY_PGO_DUMP_SECONDS=10"

echo AnyKyty Windows PGO training
echo ============================
echo Instrumented build. Profile files are written to:
echo   %PROFILE_DIR%
echo.
echo Run a representative workload: several titles, both graphics modes,
echo at least 60 seconds per scene. Exit the workload normally when done.
echo.

if exist "launcher\launcher.py" (
    where python >nul 2>nul
    if not errorlevel 1 (
        python "launcher\launcher.py"
    ) else (
        where py >nul 2>nul
        if not errorlevel 1 (
            py "launcher\launcher.py"
        ) else (
            echo Python 3 was not found. Run your normal AnyKyty workload
            echo from this directory instead, then press a key here.
            pause
        )
    )
) else (
    echo The launcher is not present. Run your normal AnyKyty workload
    echo from this directory, then press a key here.
    pause
)

if not exist "%PROFILE_DIR%\*.profraw" (
    echo.
    echo No .profraw files were found.
    echo Check that the workload loaded the files from this package's libs directory.
    pause
    exit /b 1
)

echo.
echo Packaging profiles...
set "ARCHIVE=%CD%\anykyty-pgo-profiles-%STAMP%.zip"
powershell -NoProfile -ExecutionPolicy Bypass -Command "Compress-Archive -Path '%PROFILE_DIR%\*' -DestinationPath '%ARCHIVE%' -Force"
if errorlevel 1 (
    echo Failed to create %ARCHIVE%.
    pause
    exit /b 1
)

echo.
echo Done: %ARCHIVE%
echo Return that file; do not merge or edit the .profraw files.
pause
