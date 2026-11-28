@echo off
rem Builds build\splitwide.exe (Release). Needs VS 2022 Build Tools (C++) and CMake.
setlocal
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
set CMAKE="C:\Program Files\CMake\bin\cmake.exe"
%CMAKE% -S "%~dp0." -B "%~dp0build" -G "NMake Makefiles" -DCMAKE_BUILD_TYPE=Release || exit /b 1
%CMAKE% --build "%~dp0build"
