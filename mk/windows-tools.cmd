@echo off
rem Finds a C++ compiler for host.mk, and says nothing when there is none.
rem   cl=, include= and lib= from Visual Studio, else gxx=1 when g++ is on PATH
rem The answer is one key=value word per line, with '?' standing for a space.
setlocal EnableExtensions DisableDelayedExpansion

where /q g++.exe
if not errorlevel 1 set "GXX=1"
rem Visual Studio's script fails on a PATH that is too long, and needs nothing but Windows itself.
set "PATH=%SystemRoot%\System32;%SystemRoot%;%SystemRoot%\System32\Wbem;%SystemRoot%\System32\WindowsPowerShell\v1.0"
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
set "VS="
if exist "%VSWHERE%" for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -prerelease -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS=%%i"
if not defined VS goto nocl
set "VSCMD_SKIP_SENDTELEMETRY=1"
set "INCLUDE="
set "LIB="
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>nul
set "CLEXE="
for %%i in (cl.exe) do set "CLEXE=%%~$PATH:i"
if not defined CLEXE goto nocl
set "CLEXE=%CLEXE:\=/%"
echo cl=%CLEXE: =?%
echo include=%INCLUDE: =?%
echo lib=%LIB: =?%
exit /b 0

:nocl
if defined GXX echo gxx=1
exit /b 0
