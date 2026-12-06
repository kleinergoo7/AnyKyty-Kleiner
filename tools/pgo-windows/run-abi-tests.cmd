@echo off
setlocal
cd /d "%~dp0"
set "PATH=%CD%\libs;%PATH%"
if not exist "guest_sysv_variadic_abi_tests.exe" (
    echo guest_sysv_variadic_abi_tests.exe is missing.
    exit /b 1
)
guest_sysv_variadic_abi_tests.exe
if errorlevel 1 (
    echo SysV variadic ABI tests FAILED.
    exit /b 1
)
echo SysV variadic ABI tests passed.
