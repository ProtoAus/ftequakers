@echo off
setlocal DisableDelayedExpansion
rem Personal, offline build. No downloads, installation into a game, or edits to an existing dlss folder.
if "%~4"=="" (
  echo Usage: %~nx0 DLSS-SDK-root Vulkan-include-dir NR-SDK-root fresh-output-folder
  exit /b 2
)
set "nr=%~3\lib\Windows_x86_64\rel\nvngx_dlssnr.dll"
set "out=%~f4"
if exist "%out%" (
  echo Choose a new output folder. Nothing was changed. 1>&2
  exit /b 2
)
if not exist "%nr%" (
  echo Missing the x64 release NR runtime in the extracted NVIDIA SDK. 1>&2
  exit /b 2
)
if not exist "%~3\LICENSE.txt" exit /b 2
if not exist "%~1\LICENSE.txt" exit /b 2
rem Validate NVIDIA's signature before staging any executable code from the NR package.
"%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -NonInteractive -Command "$ErrorActionPreference='Stop'; $s=Get-AuthenticodeSignature -LiteralPath $env:nr; if ($s.Status -ne 'Valid' -or $s.SignerCertificate.GetNameInfo('SimpleName',$false) -ne 'NVIDIA Corporation') {exit 1}"
if errorlevel 1 (
  echo Cannot verify the NVIDIA signature. Use a trusted, signed x64 release runtime. 1>&2
  exit /b 1
)
mkdir "%out%" || exit /b 1
call "%~dp0build-sr-windows.cmd" "%~1" "%~2" "%out%\fte-ngx-sr.dll" "%~3"
if errorlevel 1 exit /b 1
mkdir "%out%\staging" || exit /b 1
copy /b "%out%\fte-ngx-sr.dll" "%out%\staging\fte-ngx-sr.dll" >nul || exit /b 1
copy /b "%nr%" "%out%\staging\nvngx_dlssnr.dll" >nul || exit /b 1
copy /b "%~3\LICENSE.txt" "%out%\staging\LICENSE-NR.txt" >nul || exit /b 1
copy /b "%~1\LICENSE.txt" "%out%\staging\LICENSE-DLSS.txt" >nul || exit /b 1
ren "%out%\staging" dlss || exit /b 1
echo Ready for personal testing. Copy "%out%\dlss" beside the game executable.
echo For Super Resolution too, keep your existing nvngx_dlss.dll in dlss.
