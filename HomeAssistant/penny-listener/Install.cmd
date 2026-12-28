@echo off
cd /d "%~dp0"
where py >nul 2>nul || (echo Install Python 3.12 to 3.15 from python.org first, then run this again. & pause & exit /b 1)
py -3 install.py
pause
