@echo off
rem Test build without uiAccess: build-dev\splitwide.exe runs from anywhere, e.g. --list / --diag / --layout.
rem The overlay of this build stays below Task View; install the normal build with Install.cmd.
setlocal
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
set CMAKE="C:\Program Files\CMake\bin\cmake.exe"
%CMAKE% -S "%~dp0." -B "%~dp0build-dev" -G "NMake Makefiles" -DCMAKE_BUILD_TYPE=Release -DSPLITWIDE_UIACCESS=OFF || exit /b 1
%CMAKE% --build "%~dp0build-dev"
