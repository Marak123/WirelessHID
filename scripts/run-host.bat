@echo off
setlocal
python "%~dp0..\host-app\run_host.py" %*
exit /b %errorlevel%
