@echo off
rem Double-click to start live captions. Options are passed through, e.g.: start.cmd --list-devices
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0start.ps1" %*
pause
