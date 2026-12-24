@echo off
setlocal
rem Run from an x64 Visual Studio 2022 developer command prompt (not MinGW).
if "%~3"=="" (
  echo Usage: %~nx0 DLSS-SDK-root Vulkan-include-dir output.dll [NR-SDK-root]
  exit /b 2
)
if /i not "%VSCMD_ARG_TGT_ARCH%"=="x64" (
  echo Open the x64 Native Tools Command Prompt for VS 2022. 1>&2
  exit /b 2
)
if not exist "%~1\include\nvsdk_ngx_helpers_vk.h" (
  echo NVIDIA SDK headers not found. 1>&2
  exit /b 2
)
if not exist "%~1\lib\Windows_x86_64\x64\nvsdk_ngx_s.lib" (
  echo NVIDIA x64 static library not found. 1>&2
  exit /b 2
)
if not exist "%~2\vulkan\vulkan.h" (
  echo Vulkan headers not found. 1>&2
  exit /b 2
)
set "nrflags="
if not "%~4"=="" (
  if not exist "%~4\include\nvsdk_ngx_helpers_dlssnr_vk.h" (
    echo Missing Neural Rendering headers under the fourth argument. 1>&2
    exit /b 2
  )
  rem Search the base SDK first: the separate NR package does not replace it.
  set nrflags=/DFTE_DLSS_NR /I"%~4\include"
)
if /i not "%~x3"==".dll" exit /b 2
if exist "%~f3" (
  echo Use a fresh DLL output path; refusing to overwrite an older bridge. 1>&2
  exit /b 2
)
if not exist "%~dp3." exit /b 2
cl /nologo /TC /std:c11 /O2 /MT /LD /I"%~1\include" /I"%~2" %nrflags% /Fo"%~dpn3.obj" "%~dp0ngx_sr.c" /link /OUT:"%~f3" /MACHINE:X64 "%~1\lib\Windows_x86_64\x64\nvsdk_ngx_s.lib" advapi32.lib wintrust.lib crypt32.lib version.lib shell32.lib ole32.lib shlwapi.lib
if errorlevel 1 exit /b %errorlevel%
if not exist "%~f3" exit /b 1
exit /b 0
