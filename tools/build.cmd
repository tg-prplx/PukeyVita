@echo off
setlocal
for /f "tokens=2 delims=:" %%c in ('chcp') do set "ORIGINAL_CP=%%c"
cd /d "%~dp0.." || exit /b 1
if /i "%~1"=="vita" goto vita
if not "%~1"=="" if /i not "%~1"=="pc" exit /b 2
set "FINDER=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%FINDER%" exit /b 3
for /f "tokens=*" %%i in ('"%FINDER%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath') do set "VSROOT=%%i"
call "%VSROOT%\Common7\Tools\VsDevCmd.bat" -arch=x64 -host_arch=x64 -no_logo || exit /b 4
chcp 65001 >nul
call :buildpc
set "RESULT=%ERRORLEVEL%"
chcp %ORIGINAL_CP% >nul
exit /b %RESULT%

:buildpc
cmake -S . -B build/pc -G Ninja -DCMAKE_BUILD_TYPE=Release || exit /b 5
cmake --build build/pc || exit /b 6
ctest --test-dir build/pc --output-on-failure || exit /b 7
exit /b 0

:vita
if exist ".sdk\vitasdk\bin\arm-vita-eabi-g++.exe" set "VITASDK=%CD%\.sdk\vitasdk"
if not exist "%VITASDK%\share\vita.toolchain.cmake" exit /b 8
set "FINDER=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if exist "%FINDER%" for /f "tokens=*" %%i in ('"%FINDER%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.CMake.Project -property installationPath') do set "VSROOT=%%i"
set "TOOLS=%VSROOT%\Common7\IDE\CommonExtensions\Microsoft\CMake"
set "PATH=%VITASDK%\bin;%TOOLS%\CMake\bin;%TOOLS%\Ninja;%PATH%"
set "VITASDK=%VITASDK:\=/%"
cmake -S . -B build/vita -G Ninja -DCMAKE_BUILD_TYPE=Release "-DCMAKE_TOOLCHAIN_FILE=%VITASDK%/share/vita.toolchain.cmake" || exit /b 9
cmake --build build/vita || exit /b 10
python tools/check_vpk.py build/vita/PukeyVita.vpk || exit /b 11
exit /b 0
