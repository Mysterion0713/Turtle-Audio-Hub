@echo off
cd /d "%~dp0"
if exist "%~dp0.venv\Scripts\pythonw.exe" goto launch_venv
start "" "pythonw.exe" "%~dp0main.py"
goto finish

:launch_venv
start "" "%~dp0.venv\Scripts\pythonw.exe" "%~dp0main.py"

:finish
