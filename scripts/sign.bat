@echo off
REM ===========================================================================
REM  Civra - Authenticode signing helper
REM
REM  ASCII only - do not save this file as UTF-8 (cmd parses it as ANSI).
REM
REM  Usage:   sign.bat [file]        (default: build\bin\x64\Release\Civra Pro.exe)
REM
REM  Certificate
REM      Default: the first certificate.pfx found in a sub-folder of the project
REM      (the repo keeps it in the certificate folder), so the non-ASCII
REM      directory name is never hard-coded here. %CIVRA_CERT_PFX% overrides
REM      the path, e.g. a pfx issued by a public CA.
REM      Public CA / token: set CIVRA_CERT_SHA1 to the thumbprint of a
REM      certificate installed in a store (%CIVRA_CERT_STORE%, default My;
REM      CIVRA_CERT_MACHINE=1 selects LocalMachine). The private key then stays
REM      on the token/HSM - no pfx file and no password are involved.
REM      Chain: CIVRA_AC_CHAIN=<intermediate.crt> adds signtool /ac so the
REM      signature carries the issuing CA chain.
REM  Password
REM      %CIVRA_SIGN_PASSWORD%, else the "password : xxx" line of the .txt
REM      note stored next to the .pfx. Only used in pfx mode.
REM  Timestamp
REM      RFC3161 server (%CIVRA_TS_URL%, default DigiCert). Offline builds
REM      fall back to an untimestamped signature instead of failing.
REM  Skip
REM      set NOSIGN=1 to skip signing, set FORCE=1 to re-sign an already
REM      signed file.
REM
REM  Return codes: 0 = signed / intentionally skipped, 1 = signing failed.
REM
REM  IMPORTANT: the bundled certificate is SELF-SIGNED. It makes the file
REM  tamper-evident and shows a publisher name, but only on machines that
REM  trust the certificate - a signature alone does not buy SmartScreen
REM  reputation (that needs an OV/EV certificate from a public CA).
REM ===========================================================================
setlocal enabledelayedexpansion
for %%I in ("%~dp0..") do set "ROOT=%%~fI"
cd /d "%ROOT%"

if "%~1"=="" (
    set "TARGET=%ROOT%\build\bin\x64\Release\Civra Pro.exe"
) else (
    set "TARGET=%~f1"
)

if not exist "%TARGET%" (
    echo [x] sign: %TARGET% not found
    exit /b 1
)

if "%NOSIGN%"=="1" (
    echo [i] sign: NOSIGN=1, skipped
    exit /b 0
)

REM ---------------------------------------------------------------- skip if signed
set "SIGSTAT="
for /f "usebackq delims=" %%S in (`powershell -NoProfile -Command "try { (Get-AuthenticodeSignature -LiteralPath '%TARGET%').Status } catch { 'Unknown' }" 2^>nul`) do set "SIGSTAT=%%S"
if /i "%SIGSTAT%"=="NotSigned" set "SIGSTAT="
if defined SIGSTAT if not "%FORCE%"=="1" (
    echo [i] sign: already signed ^(%SIGSTAT%^), skipped - set FORCE=1 to re-sign
    exit /b 0
)

REM ------------------------------------------------------------- signer identity
REM Two ways to select the signing certificate:
REM   1) a pfx file (default, the self-signed fallback)
REM   2) a certificate already installed in a store (CIVRA_CERT_SHA1) - this is
REM      how a public CA token/HSM signs, the private key never leaves the device
set "SIGNARGS="
set "SIGNMODE="
if defined CIVRA_CERT_SHA1 goto HAVE_SIGNER

set "PFX=%CIVRA_CERT_PFX%"
if not defined PFX (
    for /d %%D in (*) do (
        if not defined PFX if exist "%%~fD\certificate.pfx" set "PFX=%%~fD\certificate.pfx"
    )
)
if not defined PFX (
    echo [warn] sign: no signer configured - set CIVRA_CERT_SHA1 or add a
    echo        certificate.pfx in a sub-folder; shipping unsigned
    exit /b 0
)
for %%F in ("%PFX%") do set "CERTDIR=%%~dpF"

set "PFXPASS=%CIVRA_SIGN_PASSWORD%"
if not defined PFXPASS (
    for %%T in ("%CERTDIR%*.txt") do (
        if not defined PFXPASS for /f "tokens=2 delims=: " %%P in ('findstr /i /b /c:"password" "%%~fT" 2^>nul') do set "PFXPASS=%%P"
    )
)
if not defined PFXPASS (
    echo [x] sign: no password - set CIVRA_SIGN_PASSWORD or add a "password : xxx" line
    echo          to the note stored next to certificate.pfx
    exit /b 1
)
set "SIGNARGS=/f "%PFX%" /p "%PFXPASS%""
set "SIGNMODE=pfx"

:HAVE_SIGNER
if not defined CIVRA_CERT_SHA1 goto CHAIN
set "STORE=My"
if defined CIVRA_CERT_STORE set "STORE=%CIVRA_CERT_STORE%"
set "STOREFLAG=/s %STORE%"
if "%CIVRA_CERT_MACHINE%"=="1" set "STOREFLAG=/sm /s %STORE%"
set "SIGNARGS=/sha1 %CIVRA_CERT_SHA1% %STOREFLAG%"
set "SIGNMODE=store"

:CHAIN
REM A public CA signature should carry the issuing CA chain; the self-signed
REM fallback has nothing to chain, so /ac stays optional and explicit.
if defined CIVRA_AC_CHAIN if exist "%CIVRA_AC_CHAIN%" set "SIGNARGS=%SIGNARGS% /ac "%CIVRA_AC_CHAIN%""

REM -------------------------------------------------------------------- signtool
set "SIGNTOOL="
if defined CIVRA_SIGNTOOL if exist "%CIVRA_SIGNTOOL%" set "SIGNTOOL=%CIVRA_SIGNTOOL%"
if not defined SIGNTOOL (
    for /f "delims=" %%S in ('dir /b /ad /o-n "C:\Program Files (x86)\Windows Kits\10\bin\10.*" 2^>nul') do (
        if not defined SIGNTOOL if exist "C:\Program Files (x86)\Windows Kits\10\bin\%%S\x64\signtool.exe" (
            set "SIGNTOOL=C:\Program Files (x86)\Windows Kits\10\bin\%%S\x64\signtool.exe"
        )
    )
)
if not defined SIGNTOOL (
    for /f "delims=" %%S in ('where signtool 2^>nul') do if not defined SIGNTOOL set "SIGNTOOL=%%S"
)
if not defined SIGNTOOL (
    echo [warn] sign: signtool.exe not found ^(install the Windows SDK^), shipping unsigned
    exit /b 0
)

REM ----------------------------------------------------------------------- sign
set "TSURL=%CIVRA_TS_URL%"
if not defined TSURL set "TSURL=http://timestamp.digicert.com"
set "SIGLOG=%TEMP%\civra_sign.log"

echo [*] sign: %SIGNTOOL%
if /i "%SIGNMODE%"=="store" (
    echo [*] sign: certificate %CIVRA_CERT_SHA1% from store %STORE%
) else (
    echo [*] sign: pfx %PFX%
)
echo [*] sign: timestamp %TSURL%
"%SIGNTOOL%" sign %SIGNARGS% /fd sha256 /tr "%TSURL%" /td sha256 "%TARGET%" >"%SIGLOG%" 2>&1
if errorlevel 1 (
    rem Only a timestamp problem deserves a retry - a bad signer (wrong password,
    rem missing certificate, unusable chain) must be reported as it is, not
    rem mislabelled as an unreachable timestamp server.
    findstr /i /c:"timestamp" "%SIGLOG%" >nul 2>nul
    if errorlevel 1 (
        echo [x] sign: failed
        type "%SIGLOG%"
        exit /b 1
    )
    echo [warn] sign: timestamp server unreachable, retrying without timestamp
    "%SIGNTOOL%" sign %SIGNARGS% /fd sha256 "%TARGET%" >"%SIGLOG%" 2>&1
    if errorlevel 1 (
        echo [x] sign: failed
        type "%SIGLOG%"
        exit /b 1
    )
)

REM --------------------------------------------------------------------- verify
set "SIGSTAT="
for /f "usebackq delims=" %%S in (`powershell -NoProfile -Command "(Get-AuthenticodeSignature -LiteralPath '%TARGET%').Status"`) do set "SIGSTAT=%%S"
if /i "%SIGSTAT%"=="Valid" (
    echo [ok] sign: signature valid ^(certificate trusted on this machine^)
) else (
    echo [ok] sign: signature embedded ^(status: %SIGSTAT%^)
    if /i "%SIGNMODE%"=="store" (
        echo [i] with a public CA certificate a non-Valid status usually means the
        echo     CA root is missing on this machine. The AIA extension of the chain
        echo     cert points at the root download URL - install it once.
    ) else (
        echo [i] that status is normal for a self-signed certificate: the root is
        echo     unknown here. Run the trust script in the certificate folder as
        echo     administrator to make this machine - and any other one that should
        echo     run Civra - show a verified publisher.
    )
)
del "%SIGLOG%" >nul 2>nul
exit /b 0
