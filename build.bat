@echo off
rem Builds Warp Lab with MSVC + CMake + Ninja.
rem   build.bat            -> bin\warplab.exe
rem   build.bat <folder>   -> <folder>\warplab.exe
rem Needs Visual Studio 2022 (or Build Tools) with "Desktop development with C++",
rem including the "C++ CMake tools for Windows" component, plus Git with Git LFS.
setlocal

call "%~dp0scripts\fetch-deps.bat" || exit /b 1

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (
    echo Visual Studio was not found. Install Visual Studio 2022 or its Build Tools with the C++ workload.
    exit /b 1
)
set "VSDIR="
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR (
    echo No Visual Studio installation with the C++ tools was found.
    exit /b 1
)
rem Newer Visual Studio versions call vswhere from inside vcvars and expect it on PATH.
set "PATH=%PATH%;%ProgramFiles(x86)%\Microsoft Visual Studio\Installer"
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1

set "OUT=%~1"
if "%OUT%"=="" set "OUT=bin"
rem Intermediate files go to build\ in this folder. Set WARPLAB_BUILD_DIR to put them elsewhere
rem (useful when this folder's path is long enough to hit the compiler's path limit).
set "BUILD=%WARPLAB_BUILD_DIR%"
if "%BUILD%"=="" set "BUILD=%~dp0build"

cmake -S "%~dp0." -B "%BUILD%" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_RUNTIME_OUTPUT_DIRECTORY="%~dp0%OUT%" || exit /b 1
cmake --build "%BUILD%" || exit /b 1
echo.
echo Built %~dp0%OUT%\warplab.exe
if not exist "%~dp0%OUT%\nvngx_latewarp.dll" (
    echo.
    echo NOTE: nvngx_latewarp.dll is not next to the exe, so Frame Warp will stay off.
    echo Run scripts\get-reflex2-files.cmd, then run build.bat again.
)
