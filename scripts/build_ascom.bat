@echo off
rem Build the AstroMount ASCOM driver via PowerShell (Windows).
rem Usage: scripts\build_ascom.bat [Release^|Debug] [--no-package]

setlocal
set "PS1=%~dp0build_ascom.ps1"
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%PS1%" %*
exit /b %ERRORLEVEL%
