@echo off
setlocal
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0..\firmware\flash_firmware.ps1" %*
exit /b %errorlevel%
