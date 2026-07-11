@echo off
cd /d "%~dp0"
if not exist build mkdir build
cd build
copy ..\res\icc.ico .\
copy /y ..\icc.ini .\ >nul 2>&1
cmake .. -G "MinGW Makefiles" -DICC_USE_DX11=ON
cmake --build . -j --target icc
echo.
if exist icc.exe (echo BUILD OK) else (echo BUILD FAILED)
taskkill /F /IM icc.exe >nul 2>&1
copy /y icc.exe c:\Tools\icc\
copy /y libmpv-2.dll c:\Tools\icc\
copy /y ..\icc.ini c:\Tools\icc\

cd ..
