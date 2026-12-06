@echo off
setlocal
cd /d "%~dp0"
set "VSCMD_SKIP_SENDTELEMETRY=1"
set "MSBUILDDISABLENODEREUSE=1"
set "LOG=%~dp0build_log.txt"
if exist "%LOG%" del "%LOG%" >nul 2>&1

rem ---- ONE SOURCE FOLDER (2026-12-05) ----
rem The add-on's sources are in addon\ : the bridge's sources with this project's files over them, and the two things
rem its build used to download (addon\deps). The first run makes that folder out of the old places (..\_mgpu_src and
rem overrides, the same two copies the old build made into "stage" every time). After a good build, cleanup_old.bat
rem removes the old places.
if exist "addon\src\host_link.cpp" goto :unified
if not exist "..\_mgpu_src\src\gpu1_context.hpp" goto :nosource
if not exist "overrides\src\host_link.cpp" goto :nosource
echo First run: putting the add-on's sources into one folder (addon) ...
robocopy "..\_mgpu_src" "addon" /E /XD build host_probe /XF gpu1_context.cpp worker.cpp dllmain.cpp sl_camera.cpp sl_camera.hpp CMakeLists.txt build.bat *.addon64 build_log.txt build_log_b.txt /NFL /NDL /NJH /NJS /NP >nul
if errorlevel 8 goto :unifyfail
robocopy "overrides" "addon" /E /NFL /NDL /NJH /NJS /NP >nul
if errorlevel 8 goto :unifyfail
call :keepdeps "stage\build\ext"
call :keepdeps "..\_mgpu_src\build\ext"
if not exist "addon\src\host_link.cpp" goto :unifyfail
if not exist "addon\src\gpu1_context.hpp" goto :unifyfail
if not exist "addon\CMakeLists.txt" goto :unifyfail
echo   done: addon\ holds the add-on's sources now.
:unified

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" goto :novs
set "VSINSTALL="
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSINSTALL=%%i"
if not defined VSINSTALL goto :novs

echo Setting up Visual Studio environment...
call "%VSINSTALL%\Common7\Tools\VsDevCmd.bat" -arch=amd64 -host_arch=amd64 -no_logo >nul 2>&1
echo Building MGPU Link (the add-on and the output program). The first time takes a few minutes...
call :main > "%LOG%" 2>&1
if errorlevel 1 goto :buildfail
echo BUILD OK

rem ---- install: the add-on beside the game, the output program in its own folder ----
set "GAME=%~dp0.."
set "HOSTDIR=%GAME%\mgpu_host"
if not exist "%HOSTDIR%" mkdir "%HOSTDIR%"
if not exist "%HOSTDIR%\MFGUnlock-Streamline" mkdir "%HOSTDIR%\MFGUnlock-Streamline"
copy /y "addon\build\mgpu_bridge.addon64" "%GAME%\nvngx.dll_mgpu_link.addon64" >nul
if errorlevel 1 goto :copyfail
copy /y "host\build\mgpu_host.exe" "%HOSTDIR%\" >nul
if errorlevel 1 goto :copyfail
rem Other programs' files: only where the output program has none yet. Its folder keeps its own versions - MFG Unlock's
rem XeMFG DLSS-G takes libxess_fg.dll 1.3.1.78 and no other, and the game folder's copy is the game's own (Steam puts
rem it back when it verifies or moves the game; a build on 2026-12-03 copied that 1.3.1.68 over the right one).
for %%f in (dxgi.dll libxess_fg.dll libxell.dll nvngx_dlss.dll nvngx_dlssg.dll) do if not exist "%HOSTDIR%\%%f" call :one "%GAME%\%%f" "%HOSTDIR%"
for %%f in (sl.interposer.dll sl.common.dll sl.dlss_g.dll sl.reflex.dll sl.pcl.dll nvngx_dlssg.dll nvngx_dlss.dll) do if not exist "%HOSTDIR%\MFGUnlock-Streamline\%%f" call :one "%GAME%\%%f" "%HOSTDIR%\MFGUnlock-Streamline"
if not exist "%HOSTDIR%\ReShade.ini" copy /y "%~dp0host\host_ReShade.ini" "%HOSTDIR%\ReShade.ini" >nul
if not exist "%HOSTDIR%\MFGAdaUnlock.ini" copy /y "%~dp0host\host_MFGAdaUnlock.ini" "%HOSTDIR%\MFGAdaUnlock.ini" >nul
echo INSTALLED: the add-on is beside the game, the output program is in mgpu_host.
if exist "overrides" echo.
if exist "overrides" echo The old source folders are still there. Once the game runs well with this build, run cleanup_old.bat.
goto :end

:one
if exist "%~1" (copy /y "%~1" "%~2\" >nul) else (echo MISSING in the game folder: %~nx1)
exit /b 0

:keepdeps
if exist "%~1\imgui\imgui.h" if not exist "addon\deps\imgui\imgui.h" robocopy "%~1\imgui" "addon\deps\imgui" imgui.h imconfig.h /NFL /NDL /NJH /NJS /NP >nul
if exist "%~1\safetyhook\safetyhook-amalgamated-zydis.zip" if not exist "addon\deps\safetyhook\safetyhook-amalgamated-zydis.zip" robocopy "%~1\safetyhook" "addon\deps\safetyhook" safetyhook-amalgamated-zydis.zip /NFL /NDL /NJH /NJS /NP >nul
exit /b 0

:copyfail
echo COPY FAILED: close the game and run this again.
goto :end

:buildfail
echo BUILD FAILED: see build_log.txt
goto :end

:unifyfail
echo The sources could not be put into addon\ (a copy failed). Nothing else was changed; 1_build.bat still builds the old way.
goto :end

:nosource
echo The add-on's sources were not found: neither addon\src here, nor ..\_mgpu_src with overrides.
goto :end

:novs
echo Visual Studio with the C++ tools was not found.
goto :end

:main
echo [%date% %time%] MGPU Link build start
rem The game folder was moved (another drive, another path): CMake refuses a build folder made at the old path
rem ("the current CMakeCache.txt directory is different"). Such a folder is removed and made anew: a full rebuild.
call :fresh "addon\build" "%~dp0addon"
call :fresh "host\build" "%~dp0host"
rem what the add-on's build would otherwise download (two ImGui headers, the hook library's archive): from addon\deps,
rem where they are not in the build folder yet
if exist "addon\deps\imgui\imgui.h" robocopy "addon\deps\imgui" "addon\build\ext\imgui" imgui.h imconfig.h /XC /XN /XO /NFL /NDL /NJH /NJS /NP >nul
if exist "addon\deps\safetyhook\safetyhook-amalgamated-zydis.zip" robocopy "addon\deps\safetyhook" "addon\build\ext\safetyhook" safetyhook-amalgamated-zydis.zip /XC /XN /XO /NFL /NDL /NJH /NJS /NP >nul
echo ==== ADD-ON: CONFIGURE ====
cmake -S addon -B addon\build -A x64
if errorlevel 1 exit /b 4
echo ==== ADD-ON: BUILD ====
cmake --build addon\build --config Release --parallel -- /nr:false
if errorlevel 1 exit /b 5
if not exist "addon\build\mgpu_bridge.addon64" exit /b 6
echo ==== OUTPUT PROGRAM ====
cmake -S host -B host\build -A x64
if errorlevel 1 exit /b 7
cmake --build host\build --config Release -- /nr:false
if errorlevel 1 exit /b 8
if not exist "host\build\mgpu_host.exe" exit /b 9
echo ==== RESULT: BUILD OK ====
exit /b 0

:fresh
if not exist "%~1\CMakeCache.txt" exit /b 0
set "HERE=%~f2"
set "HERE=%HERE:\=/%"
findstr /L /I /C:"CMAKE_HOME_DIRECTORY:INTERNAL=%HERE%" "%~1\CMakeCache.txt" >nul 2>&1
if not errorlevel 1 exit /b 0
echo ==== %~1 was made at another path: removed, a full rebuild follows ====
rmdir /s /q "%~1"
exit /b 0

:end
echo.
pause
endlocal
