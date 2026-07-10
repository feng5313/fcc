@echo off
cd /d "%~dp0"
if not exist build_msvc mkdir build_msvc

REM Copy ini to build dir
copy /y ..\icc.ini .\build_msvc\ >nul 2>&1

REM Set up MSVC environment (VS2022 BuildTools)
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"

REM Set CUDA path (12.9 with cuDNN 9.24)
set "CUDA_PATH=C:\Program Files\NVIDIA GPU Computing Toolkit\CUDA\v12.9"
set "PATH=%CUDA_PATH%\bin;%PATH%"

REM CMake configure
cmake -B build_msvc -G "Visual Studio 17 2022" -A x64 -DCMAKE_SYSTEM_VERSION=10.0.22621.0
if %ERRORLEVEL% neq 0 (
    echo CMAKE CONFIGURE FAILED
    exit /b 1
)

REM Build all targets (icc + plugins)
cmake --build build_msvc --config Release --target icc -j 8
if %ERRORLEVEL% neq 0 (
    echo BUILD FAILED: icc
    exit /b 1
)

cmake --build build_msvc --config Release --target icc_mpv_plugin -j 8
if %ERRORLEVEL% neq 0 (
    echo BUILD FAILED: icc_mpv_plugin
    exit /b 1
)

cmake --build build_msvc --config Release --target icc_sr_plugin -j 8
if %ERRORLEVEL% neq 0 (
    echo BUILD FAILED: icc_sr_plugin
    exit /b 1
)

echo.
if exist build_msvc\Release\icc.exe (
    echo BUILD OK: build_msvc\Release\icc.exe
    echo   + build_msvc\Release\icc_sr_plugin.dll
    echo   + build_msvc\Release\icc_mpv_plugin.dll
    echo.
    echo NOTE: Run with CUDA DLLs in PATH:
    echo   set PATH=C:\Program Files\NVIDIA GPU Computing Toolkit\CUDA\v12.9\bin;%%PATH%%
    echo   build_msvc\Release\icc.exe image.png
) else (
    echo BUILD FAILED
)
