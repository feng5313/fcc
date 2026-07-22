@echo off
cd /d "%~dp0"

rem BUILD_CONFIG: Release / RelWithDebInfo / Debug
rem Default: RelWithDebInfo (with debug symbols for crash callstack)
if not defined BUILD_CONFIG set BUILD_CONFIG=RelWithDebInfo

echo === Regenerate fcc_jpg.h from res/fcc.jpg ===
python res\gen_fcc_jpg.py
if errorlevel 1 (
    echo FAILED: gen_fcc_jpg.py
    exit /b 1
)

echo === CMake configure (MSVC / DX11) ===
if not exist build mkdir build
cd build

rem If CMakeCache.txt exists with a different generator, nuke everything
if exist CMakeCache.txt (
    findstr /c:"Visual Studio 18 2026" CMakeCache.txt >nul 2>&1
    if errorlevel 1 (
        echo === Clearing stale CMake cache (generator mismatch) ===
        cd ..
        rmdir /s /q build >nul 2>&1
        mkdir build
        cd build
    )
)

echo === Copy resources ===
copy ..\res\fcc.ico .\ >nul 2>&1
cmake .. -G "Visual Studio 18 2026" -A x64 -DFCC_USE_DX11=ON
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
echo.
echo === Copy to C:\Tools\fcc ===
rem 确保旧进程已退出, 否则copy会静默失败
taskkill /f /im fcc.exe >nul 2>&1
ping -n 3 127.0.0.1 >nul 2>&1
if not exist "C:\Tools\fcc" mkdir "C:\Tools\fcc"
copy /y %BUILD_CONFIG%\fcc.exe "C:\Tools\fcc\fcc.exe"
if errorlevel 1 echo WARNING: fcc.exe copy failed
copy /y %BUILD_CONFIG%\fcc.pdb "C:\Tools\fcc\fcc.pdb" >nul 2>&1
rem Plugin DLLs + dependencies go to plugins subdirectory
if not exist "C:\Tools\fcc\plugins" mkdir "C:\Tools\fcc\plugins"
copy /y %BUILD_CONFIG%\fcc_mpv_plugin.dll "C:\Tools\fcc\plugins\fcc_mpv_plugin.dll"
copy /y "..\3rd\mpv\dll\libmpv-2.dll" "C:\Tools\fcc\plugins\" >nul 2>&1
rem Python plugin (disabled by default; enable with -DFCC_BUILD_PYTHON_PLUGIN=ON in cmake)
if exist "%BUILD_CONFIG%\plugins\fcc_python_plugin.dll" (
    copy /y %BUILD_CONFIG%\plugins\fcc_python_plugin.dll "C:\Tools\fcc\plugins\" >nul 2>&1
)
if exist "%BUILD_CONFIG%\plugins\python" (
    echo copy python plugin
    xcopy /y /s /i "%BUILD_CONFIG%\plugins\python" "C:\Tools\fcc\plugins\python\" >nul 2>&1
)
rem Scripts directory
if exist "%BUILD_CONFIG%\scripts" (
    echo copy python scripts 
    xcopy /y /s /i "%BUILD_CONFIG%\scripts" "C:\Tools\fcc\scripts\" >nul 2>&1
) else if exist "scripts" (
    echo copy python scripts 
    xcopy /y /s /i "scripts" "C:\Tools\fcc\scripts\" >nul 2>&1
  )
echo.
if exist "C:\Tools\fcc\fcc.exe" (echo BUILD OK - C:\Tools\fcc\fcc.exe [%BUILD_CONFIG%]) else (echo BUILD FAILED)

cd ..
