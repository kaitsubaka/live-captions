@echo off
rem Sets up the MSVC x64 environment from whichever Visual Studio 2022 edition is installed.
set "VSDIR="
for /f "usebackq delims=" %%I in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -version [17.0^,18.0^) -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%I"
if not defined VSDIR echo Visual Studio 2022 Build Tools with C++ not found. Run setup.cmd. & exit /b 1
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
if not defined LIVE_CAPTIONS_TOOLS set "LIVE_CAPTIONS_TOOLS=%USERPROFILE%\tools"
exit /b 0
