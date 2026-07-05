@echo off
setlocal
python "%~dp0..\host-app\run_host.py" --smoke-test
exit /b %errorlevel%
