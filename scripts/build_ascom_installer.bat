@echo off
rem Build the AstroMount ASCOM driver installer (Windows).
rem Usage: scripts\build_ascom_installer.bat [Release^|Debug] [-Clean]
rem   -Clean  removes driver/installer bin^&obj first (fixes CS0579
rem           "Duplicate ... attribute" after a misconfigured build).

setlocal
set "PS1=%~dp0build_ascom_installer.ps1"
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%PS1%" %*
exit /b %ERRORLEVEL%
