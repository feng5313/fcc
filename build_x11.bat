@echo off
cd /d "%~dp0"
if not exist build_dx11 mkdir build_dx11
cd build_dx11
copy ..\res\icc.ico .\
copy /y ..\icc.ini .\ >nul 2>&1
cmake .. -G "MinGW Makefiles" -DICC_USE_DX11=ON
cmake --build . -j --target icc
echo.
if exist icc.exe (echo BUILD OK) else (echo BUILD FAILED)
cd ..
