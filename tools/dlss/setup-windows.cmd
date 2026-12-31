@echo off
setlocal DisableDelayedExpansion
rem Drag the game folder onto this file, or double-click to browse. No elevation.
set "pwsh=%ProgramFiles%\PowerShell\7\pwsh.exe"
if not exist "%pwsh%" (
  echo Install PowerShell 7.4 or later from https://aka.ms/powershell
  pause
  exit /b 1
)
if "%~1"=="" (
  "%pwsh%" -NoProfile -STA -File "%~dp0setup-windows.ps1" -Guided
) else (
  "%pwsh%" -NoProfile -STA -File "%~dp0setup-windows.ps1" -Guided -GameDir "%~f1\."
)
set "rc=%errorlevel%"
if not "%rc%"=="0" echo Setup did not finish. See the message above and tools\dlss\README.md.
pause
exit /b %rc%
