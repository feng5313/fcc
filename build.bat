@echo off
cd /d "%~dp0"

rem BUILD_CONFIG: Release / RelWithDebInfo / Debug
rem Default: RelWithDebInfo (with debug symbols for crash callstack)
if not defined BUILD_CONFIG set BUILD_CONFIG=RelWithDebInfo

echo === Regenerate icc_jpg.h from res/icc.jpg ===
python res\gen_icc_jpg.py
if errorlevel 1 (
    echo FAILED: gen_icc_jpg.py
    exit /b 1
)

echo === CMake configure (MSVC / DX11) ===
mkdir build
cd build

echo === Copy resources ===
copy ..\res\icc.ico .\ >nul 2>&1
cmake .. -G "Visual Studio 18 2026" -A x64 -DICC_USE_DX11=ON
if errorlevel 1 (
    echo CMAKE CONFIGURE FAILED
    exit /b 1
)

echo === Build (%BUILD_CONFIG%, parallel) ===
cmake --build . --config %BUILD_CONFIG% -- /m
if errorlevel 1 (
    echo BUILD FAILED
    exit /b 1
)
copy /y ..\icc.ini .\%BUILD_CONFIG% >nul 2>&1
echo.
echo === Copy to C:\Tools\icc ===
if not exist "C:\Tools\icc" mkdir "C:\Tools\icc"
copy /y %BUILD_CONFIG%\icc.exe "C:\Tools\icc\" >nul
copy /y %BUILD_CONFIG%\icc.pdb "C:\Tools\icc\" >nul 2>&1
rem Plugin DLLs + dependencies go to plugins subdirectory
if not exist "C:\Tools\icc\plugins" mkdir "C:\Tools\icc\plugins"
copy /y %BUILD_CONFIG%\icc_mpv_plugin.dll "C:\Tools\icc\plugins\" >nul 2>&1
copy /y "..\3rd\mpv\dll\libmpv-2.dll" "C:\Tools\icc\plugins\" >nul 2>&1
rem Python plugin (disabled by default; enable with -DICC_BUILD_PYTHON_PLUGIN=ON in cmake)
if exist "%BUILD_CONFIG%\plugins\icc_python_plugin.dll" (
    copy /y %BUILD_CONFIG%\plugins\icc_python_plugin.dll "C:\Tools\icc\plugins\" >nul 2>&1
)
if exist "%BUILD_CONFIG%\plugins\python" (
    xcopy /y /s /i "%BUILD_CONFIG%\plugins\python" "C:\Tools\icc\plugins\python\" >nul 2>&1
)
rem Scripts directory
if exist "%BUILD_CONFIG%\scripts" (
    xcopy /y /s /i "%BUILD_CONFIG%\scripts" "C:\Tools\icc\scripts\" >nul 2>&1
) else if exist "scripts" (
    xcopy /y /s /i "scripts" "C:\Tools\icc\scripts\" >nul 2>&1
)
copy /y ..\icc.ini "C:\Tools\icc\" >nul

echo.
if exist "C:\Tools\icc\icc.exe" (echo BUILD OK - C:\Tools\icc\icc.exe [%BUILD_CONFIG%]) else (echo BUILD FAILED)

cd ..
