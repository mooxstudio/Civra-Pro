@echo off
REM ===========================================================================
REM  Trust the Civra code signing certificate on THIS machine
REM
REM  ASCII only - do not save this file as UTF-8 (cmd parses it as ANSI).
REM
REM  Civra is signed with a SELF-SIGNED certificate. Such a signature only
REM  counts as "valid" on machines that have the certificate installed, so run
REM  this script once (as administrator) on every machine that should run
REM  Civra without an "unknown publisher" prompt.
REM
REM    Root              - makes the signature chain verify
REM    TrustedPublisher  - makes the publisher show up as trusted
REM
REM  Only do this for machines you control, and only with a certificate you
REM  generated yourself: a trusted root is a strong trust statement.
REM ===========================================================================
setlocal
cd /d "%~dp0"

if not exist "certificate.pem" (
    echo [x] certificate.pem not found next to this script
    exit /b 1
)

net session >nul 2>nul
if errorlevel 1 (
    echo [x] administrator rights required - right-click this file and
    echo     choose "Run as administrator"
    exit /b 1
)

echo [*] Installing certificate into LocalMachine stores...
certutil -addstore -f Root "certificate.pem"
if errorlevel 1 (
    echo [x] adding to Trusted Root failed
    exit /b 1
)
certutil -addstore -f TrustedPublisher "certificate.pem"
if errorlevel 1 (
    echo [!] added to Trusted Root, but TrustedPublisher failed
)

echo.
echo [ok] Done. Verify with:
echo      signtool verify /pa "Civra Pro.exe"
endlocal
exit /b 0
