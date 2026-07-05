@echo off
setlocal
cd /d "%~dp0.."
powershell -NoProfile -ExecutionPolicy Bypass -File ".\host-app\deploy\build_exe.ps1" %*
exit /b %ERRORLEVEL%
