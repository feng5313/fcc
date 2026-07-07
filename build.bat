@echo off
cd /d "%~dp0"
if not exist build mkdir build
cd build
cmake .. -G "MinGW Makefiles"
cmake --build . -j --target icc
echo.
if exist icc.exe (echo BUILD OK) else (echo BUILD FAILED)
cd ..
