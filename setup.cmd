@echo off
rem Builds live-captions from source on this PC: downloads every dependency and model, compiles, and
rem leaves a ready-to-use folder in dist\live-captions. Safe to run again: it skips what is done.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0scripts\setup.ps1" %*
pause
