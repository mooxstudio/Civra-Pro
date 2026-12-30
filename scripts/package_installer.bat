@echo off
rem ============================================================
rem  Civra installer package builder - entry point
rem
rem  Double-click  : full build + build installer
rem  From cmd      : package_installer.bat [-SkipBuild] [-NoSign]
rem                  [-TestInstall] [-NoCudaRuntime]
rem                  [-FfmpegDir dir] [-OutRoot dir]
rem
rem  Every argument is forwarded to package_installer.ps1, which does
rem  the actual work (build, stage payload, compile setup + uninstaller,
rem  sign, optional silent install/uninstall self-test).
rem  Output: <project>\Release\<version>-full\    (CivraSetup-<version>-full.exe + payload.dat)
rem          <project>\Release\<version>-update\  (CivraSetup-<version>-update.exe + payload.dat, no models)
rem ============================================================
setlocal EnableExtensions
cd /d "%~dp0"

set "RC=1"
set "PS1=%~dp0package_installer.ps1"
if not exist "%PS1%" (
    echo [x] package_installer.ps1 is missing next to this file.
    goto :end
)

set "PSEXE="
where powershell.exe >nul 2>nul && set "PSEXE=powershell.exe"
if not defined PSEXE where pwsh.exe >nul 2>nul && set "PSEXE=pwsh.exe"
if not defined PSEXE (
    echo [x] PowerShell not found in PATH.
    goto :end
)

echo.
echo  Civra installer package builder
echo  arguments: %*
echo.

"%PSEXE%" -NoProfile -ExecutionPolicy Bypass -File "%PS1%" %*
set "RC=%ERRORLEVEL%"

:end
echo.
if "%RC%"=="0" (
    echo [ok] package_installer.bat finished.
) else (
    echo [x] package_installer.bat failed, exit code %RC%.
)

rem Keep the window open only when launched by double-click.
rem Set CIVRA_NO_PAUSE=1 for scripted / CI use.
if not defined CIVRA_NO_PAUSE (
    echo %CMDCMDLINE% | find /i "%~nx0" >nul && pause
)
exit /b %RC%
