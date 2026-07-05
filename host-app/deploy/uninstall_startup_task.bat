@echo off
setlocal
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0uninstall_startup_task.ps1" %*
exit /b %ERRORLEVEL%
