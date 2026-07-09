@echo off
cd /d "%~dp0"
if not exist build_msvc mkdir build_msvc
cd build_msvc
copy /y ..\icc.ini .\ >nul 2>&1

REM Set up MSVC environment
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat"

REM Set CUDA path
set "CUDA_PATH=C:\Program Files\NVIDIA GPU Computing Toolkit\CUDA\v12.4"
set "PATH=%CUDA_PATH%\bin;%PATH%"

cmake .. -G "Visual Studio 18 2026" -A x64 -DICC_USE_DX11=ON
cmake --build . --config Release --target icc

echo.
if exist Release\icc.exe (echo BUILD OK: Release\icc.exe) else (echo BUILD FAILED)
cd ..
