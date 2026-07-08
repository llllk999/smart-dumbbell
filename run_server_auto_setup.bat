@echo off
chcp 65001 >nul
title Smart Dumbbell Server

echo ==========================================
echo   Smart Dumbbell Training Server
echo   One-click Auto Setup + Run
echo ==========================================
echo.

cd /d "%~dp0"

echo Current directory:
echo %cd%
echo.

if not exist "backend\app\main.py" (
    echo [ERROR] This is not the project root directory.
    echo Put this BAT file in the folder containing backend, frontend, requirements.txt.
    pause
    exit /b 1
)

if not exist "requirements.txt" (
    echo [ERROR] requirements.txt not found.
    echo Please check whether you are in the correct project folder.
    pause
    exit /b 1
)

where python >nul 2>nul
if errorlevel 1 (
    where py >nul 2>nul
    if errorlevel 1 (
        echo [ERROR] Python not found.
        echo Please install Python and tick "Add Python to PATH".
        pause
        exit /b 1
    ) else (
        set "PYTHON_CMD=py -3"
    )
) else (
    set "PYTHON_CMD=python"
)

if not exist ".venv\Scripts\activate.bat" (
    echo [INFO] Python virtual environment .venv not found.
    echo [INFO] Creating .venv ...
    %PYTHON_CMD% -m venv .venv
    if errorlevel 1 (
        echo [ERROR] Failed to create virtual environment.
        echo Please check whether Python is installed correctly.
        pause
        exit /b 1
    )
)

echo [INFO] Activating virtual environment...
call ".venv\Scripts\activate.bat"
if errorlevel 1 (
    echo [ERROR] Failed to activate .venv.
    pause
    exit /b 1
)

echo [INFO] Checking Python dependencies...
python -m pip install -r requirements.txt
if errorlevel 1 (
    echo [ERROR] Failed to install dependencies.
    echo You can try: python -m pip install -i https://pypi.tuna.tsinghua.edu.cn/simple -r requirements.txt
    pause
    exit /b 1
)

if not exist ".env" (
    echo [INFO] .env not found. Creating .env from .env.example...
    copy ".env.example" ".env" >nul
    echo.
    echo Please fill VOLCENGINE_API_KEY in .env, save it, then close Notepad.
    notepad ".env"
)

echo.
echo Starting FastAPI server...
echo.
echo Web page:
echo http://127.0.0.1:8000/
echo.
echo API docs:
echo http://127.0.0.1:8000/docs
echo.
echo ESP32 should use your PC LAN IP, for example:
echo http://192.168.x.x:8000
echo.
echo Press Ctrl + C to stop the server.
echo ==========================================
echo.

cmd /c "timeout /t 3 >nul && start "" http://127.0.0.1:8000/"

uvicorn backend.app.main:app --host 0.0.0.0 --port 8000 --reload

pause
