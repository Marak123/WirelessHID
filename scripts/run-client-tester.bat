@echo off
setlocal
python "%~dp0..\host-app\run_client_tester.py" %*
exit /b %errorlevel%
