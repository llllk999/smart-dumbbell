@echo off
chcp 65001 >nul
setlocal
cd /d "%~dp0\.."

if exist ".venv\Scripts\python.exe" (
    ".venv\Scripts\python.exe" tools\generate_local_voice_wavs.py
) else (
    python tools\generate_local_voice_wavs.py
)

pause
