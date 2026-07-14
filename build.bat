@echo off
cd /d "%~dp0"

echo === Clean old build ===
rem if exist build rmdir /s /q build
mkdir build
cd build

echo === Copy resources ===
copy ..\res\icc.ico .\ >nul 2>&1

echo === CMake configure (MSVC / DX11 / Release) ===
cmake .. -G "Visual Studio 18 2026" -A x64 -DICC_USE_DX11=ON -DCMAKE_BUILD_TYPE=Release
if errorlevel 1 (
    echo CMAKE CONFIGURE FAILED
    exit /b 1
)

echo === Build (Release, parallel) ===
cmake --build . --config Release -- /m
if errorlevel 1 (
    echo BUILD FAILED
    exit /b 1
)
copy /y ..\icc.ini .\Release >nul 2>&1
echo.
echo === Copy to C:\Tools\icc ===
if not exist "C:\Tools\icc" mkdir "C:\Tools\icc"
copy /y Release\icc.exe "C:\Tools\icc\" >nul
rem Plugin DLLs + dependencies go to plugins subdirectory
if not exist "C:\Tools\icc\plugins" mkdir "C:\Tools\icc\plugins"
copy /y Release\icc_mpv_plugin.dll "C:\Tools\icc\plugins\" >nul 2>&1
copy /y "..\3rd\mpv\dll\libmpv-2.dll" "C:\Tools\icc\plugins\" >nul 2>&1
copy /y ..\icc.ini "C:\Tools\icc\" >nul

echo.
if exist "C:\Tools\icc\icc.exe" (echo BUILD OK - C:\Tools\icc\icc.exe) else (echo BUILD FAILED)

cd ..
