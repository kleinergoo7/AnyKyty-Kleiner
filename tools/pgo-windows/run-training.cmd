@echo off
setlocal EnableExtensions
cd /d "%~dp0"

if not exist "profiles" mkdir "profiles"

rem One raw profile per process. The LLVM runtime expands %p (pid), %m (module
rem signature) and %c (continuous mode); kyty_gpu.prx uses KYTY_PGO_DIR instead.
set "LLVM_PROFILE_FILE=profiles\anykyty-%%p-%%m.profraw"
set "KYTY_PGO_DIR=profiles"
set "KYTY_PGO_WRITE_SECONDS=10"
set "KYTY_PGO_DUMP_SECONDS=10"

echo AnyKyty Windows PGO training
echo ============================
echo Instrumented build. Profile files are written to:
echo   %CD%\profiles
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

if not exist "profiles\*.profraw" (
    echo.
    echo No .profraw files were found.
    echo Check that the workload loaded the files from this package's libs directory.
    pause
    exit /b 1
)

echo.
echo Packaging profiles...
powershell -NoProfile -ExecutionPolicy Bypass -Command "Compress-Archive -Path 'profiles\*' -DestinationPath 'anykyty-pgo-profiles.zip' -Force"
if errorlevel 1 (
    echo Failed to create anykyty-pgo-profiles.zip.
    pause
    exit /b 1
)

echo.
echo Done: %CD%\anykyty-pgo-profiles.zip
echo Return that file; do not merge or edit the .profraw files.
pause
