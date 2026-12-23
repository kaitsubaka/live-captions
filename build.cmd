@echo off
rem Configures and builds bin\live-captions.exe (Release, MSVC + Ninja).
call "%~dp0scripts\vcvars.cmd" || exit /b 1
set CC=cl
set CXX=cl
cmake -S "%~dp0." -B "%~dp0build" -G Ninja -DCMAKE_BUILD_TYPE=Release "-DSDK_DIR=%LIVE_CAPTIONS_TOOLS:\=/%/sdk" || exit /b 1
cmake --build "%~dp0build" || exit /b 1
