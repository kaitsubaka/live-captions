@echo off
rem Installs Ollama and the translation model that config.json uses (about 2.5 GB, once).
set "OLLAMA=%LOCALAPPDATA%\Programs\Ollama\ollama.exe"
if not exist "%OLLAMA%" winget install --id Ollama.Ollama -e --accept-source-agreements --accept-package-agreements
if not exist "%OLLAMA%" echo Ollama was not installed. Get it from https://ollama.com/download and run this again. & pause & exit /b 1
"%OLLAMA%" pull qwen3:4b-instruct-2507-q4_K_M
if errorlevel 1 (echo The model download failed. Run this again to resume it.) else (echo Done. Now open start.cmd)
pause
