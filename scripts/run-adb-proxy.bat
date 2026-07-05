@echo off
setlocal
cd /d "%~dp0..\host-app"
python wirehid_adb_proxy.py --adb-connect %*
exit /b %errorlevel%
