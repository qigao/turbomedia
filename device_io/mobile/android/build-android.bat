@echo off
python "%~dp0..\build_sdk.py" android
exit /b %errorlevel%
