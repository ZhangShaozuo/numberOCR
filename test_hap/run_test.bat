@echo off
setlocal EnableExtensions DisableDelayedExpansion
cd /d "%~dp0" || exit /b 1
where python.exe >nul 2>nul || (echo Install Python 3.8+ first. & exit /b 1)
python -u tools\run_hap.py %*
exit /b %errorlevel%
