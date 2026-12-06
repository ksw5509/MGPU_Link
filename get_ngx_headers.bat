@echo off
rem Downloads the NVIDIA NGX headers the build needs into addon\ext\ngx.
rem They are NVIDIA's and are not part of this repository: taken from the public repository
rem NVIDIA/DLSS at a pinned commit (the same one MGPU Bridge's VENDOR_LOCK.md names). Headers only.
setlocal
cd /d "%~dp0"
set "SHA=a291cc7d2cc642a51566f3dfd5376f635cd1b284"
set "DST=addon\ext\ngx"
where curl.exe >nul 2>&1
if errorlevel 1 goto :nocurl
if not exist "%DST%" mkdir "%DST%"
for %%f in (nvsdk_ngx.h nvsdk_ngx_defs.h nvsdk_ngx_defs_dlssd.h nvsdk_ngx_defs_dlssg.h nvsdk_ngx_defs_vk.h nvsdk_ngx_helpers.h nvsdk_ngx_helpers_dlssd.h nvsdk_ngx_helpers_dlssd_cuda.h nvsdk_ngx_helpers_dlssd_vk.h nvsdk_ngx_helpers_dlssg.h nvsdk_ngx_helpers_dlssg_vk.h nvsdk_ngx_helpers_vk.h nvsdk_ngx_params.h nvsdk_ngx_params_dlssd.h nvsdk_ngx_params_dlssg.h nvsdk_ngx_vk.h) do call :get %%f
if defined FAILED goto :fail
echo.
echo OK: the NGX headers are in %DST%. Now run build.bat.
goto :end

:get
if defined FAILED exit /b 1
echo %1
curl.exe -fsSL -o "%DST%\%1" "https://raw.githubusercontent.com/NVIDIA/DLSS/%SHA%/include/%1"
if errorlevel 1 set "FAILED=1"
exit /b 0

:fail
echo.
echo FAILED: a header could not be downloaded. Check the internet connection, or put the files of
echo https://github.com/NVIDIA/DLSS/tree/%SHA%/include into %DST% by hand.
goto :end

:nocurl
echo curl.exe was not found (it comes with Windows 10 1803 and later). Put the files of
echo https://github.com/NVIDIA/DLSS/tree/%SHA%/include into %DST% by hand.

:end
echo.
pause
endlocal
