@echo off
setlocal
python "%~dp0..\host-app\build_native.py" %*
exit /b %errorlevel%
