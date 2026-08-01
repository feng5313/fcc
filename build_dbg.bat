@echo off
cd /d "%~dp0"
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvarsall.bat" x64
if errorlevel 1 exit /b 1
if not exist build_dbg mkdir build_dbg
cd /d build_dbg
cmake .. -G "Visual Studio 18 2026" -A x64 -DFCC_USE_DX11=ON -DCMAKE_BUILD_TYPE=RelWithDebInfo
if errorlevel 1 exit /b 1
cmake --build . --config RelWithDebInfo -- /m
