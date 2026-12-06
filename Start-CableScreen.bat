@echo off
cd /d "%~dp0"
if exist ".venv\Scripts\python.exe" goto dependencies
where py >nul 2>nul
if not errorlevel 1 (
  py -3 -m venv .venv
  if not errorlevel 1 goto dependencies
)
where python >nul 2>nul
if not errorlevel 1 (
  python -m venv .venv
  if not errorlevel 1 goto dependencies
)
where python3 >nul 2>nul
if errorlevel 1 goto missing_python
python3 -m venv .venv
if errorlevel 1 goto failed
:dependencies
".venv\Scripts\python.exe" -m pip install -r requirements.txt
if errorlevel 1 goto failed
".venv\Scripts\python.exe" launcher.py
if errorlevel 1 goto failed
exit /b 0
:missing_python
echo Install Python for Windows from https://www.python.org/downloads/windows/
echo Enable Add Python to PATH in the installer, then run this file again.
pause
exit /b 1
:failed
echo Setup failed. Verify Python is installed and internet access is available.
pause
exit /b 1
