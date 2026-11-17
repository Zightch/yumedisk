@echo off
setlocal
set "SCRIPT=%~dp0Remove-WindowsDriverPolicy.ps1"

net session >nul 2>&1
if errorlevel 1 (
    echo Requesting administrator privileges...
    powershell -NoProfile -Command "Start-Process -FilePath '%~f0' -Verb RunAs"
    exit /b
)

if not exist "%SCRIPT%" (
    echo [ERROR] Remove-WindowsDriverPolicy.ps1 not found next to this file.
    pause
    exit /b 1
)

cls
echo ============================================================
echo   Windows Driver Policy  -  removal tool
echo ============================================================
echo.
echo    [1] Dry run  - list target files, change nothing
echo    [2] Verify   - show current policy / device state
echo    [3] Apply    - backup and delete, reboot required
echo.
set /p CHOICE=Select 1/2/3 [default 1]:

if "%CHOICE%"=="2" (
    powershell -NoProfile -ExecutionPolicy Bypass -File "%SCRIPT%" -Verify
    goto end
)
if "%CHOICE%"=="3" (
    powershell -NoProfile -ExecutionPolicy Bypass -File "%SCRIPT%" -Apply
    goto end
)
powershell -NoProfile -ExecutionPolicy Bypass -File "%SCRIPT%"

:end
echo.
pause
