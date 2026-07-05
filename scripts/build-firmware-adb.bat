@echo off
setlocal
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0..\firmware\build_firmware_adb.ps1" %*
exit /b %errorlevel%
