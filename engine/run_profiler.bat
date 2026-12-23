@echo off
cd /d "%~dp0"
if exist RA3RevoEngine_p2.dll (
    move /y RA3RevoEngine_p2.dll RA3RevoEngine.dll >nul 2>&1
)
ra3revo_inject.exe --wait
pause
