@echo off
setlocal
cd /d "%~dp0.."
powershell -NoProfile -ExecutionPolicy Bypass -File ".\host-app\deploy\uninstall_startup_task.ps1" %*
exit /b %ERRORLEVEL%
