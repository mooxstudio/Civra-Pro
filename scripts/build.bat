@echo off
setlocal
for %%I in ("%~dp0..") do set "ROOT=%%~fI"
set "VCVARS=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
if not exist "%VCVARS%" (
  set "VCVARS=C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat"
)
call "%VCVARS%" >nul 2>&1

set "CFG=%1"
if "%CFG%"=="" set "CFG=Release"

msbuild "%ROOT%\src\ui\CivraWinUI.vcxproj" /restore /m /nologo /v:minimal ^
  /p:Configuration=%CFG% /p:Platform=x64
exit /b %ERRORLEVEL%
