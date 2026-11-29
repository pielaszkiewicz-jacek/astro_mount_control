@echo off
rem Run the AstroMount ASCOM installer with ExecutionPolicy Bypass.
rem Right-click -> "Run as administrator" (or start from an elevated prompt).

setlocal
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0install_ascom.ps1" %*
exit /b %ERRORLEVEL%
