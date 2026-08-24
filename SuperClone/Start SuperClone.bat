@echo off
REM Double-click this. It just runs the PowerShell script next to it.
powershell -ExecutionPolicy Bypass -NoProfile -File "%~dp0Start SuperClone.ps1" %*
pause
