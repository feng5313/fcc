@echo off
cd /d "%~dp0"

rem Usage: build.bat [Release|RelWithDebInfo|Debug]
rem 默认 Release。故意忽略环境变量 BUILD_CONFIG，避免被旧会话的 RelWithDebInfo 污染。
set "BUILD_CONFIG=Release"
if not "%~1"=="" set "BUILD_CONFIG=%~1"

echo === CMake configure (MSVC / DX11) [%BUILD_CONFIG%] ===
if not exist build mkdir build
cd build
echo === Copy resources ===
copy ..\res\fcc.ico .\ >nul 2>&1
rem fcc_jpg.h 由 CMake 生成到 build/，勿再写 src/
cmake .. -G "Visual Studio 18 2026" -A x64 -DFCC_USE_DX11=ON -DCMAKE_BUILD_TYPE=%BUILD_CONFIG%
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
echo === Generate local shader cache ===
if not exist "%BUILD_CONFIG%\shader_cache" mkdir "%BUILD_CONFIG%\shader_cache"
"%BUILD_CONFIG%\fcc.exe" --gen-shader-cache "%CD%\%BUILD_CONFIG%\shader_cache"
if errorlevel 1 (
    echo WARNING: shader cache generation failed
) else (
    echo OK: %BUILD_CONFIG%\shader_cache
)
echo.
echo === Copy to C:\Tools\fcc ===
rem 确保旧进程已退出, 否则copy会静默失败
taskkill /f /im fcc.exe >nul 2>&1
ping -n 3 127.0.0.1 >nul 2>&1
if not exist "C:\Tools\fcc" mkdir "C:\Tools\fcc"
copy /y %BUILD_CONFIG%\fcc.exe "C:\Tools\fcc\fcc.exe"
if errorlevel 1 echo WARNING: fcc.exe copy failed
if exist "%BUILD_CONFIG%\shader_cache" (
    if not exist "C:\Tools\fcc\shader_cache" mkdir "C:\Tools\fcc\shader_cache"
    xcopy /y /e /i "%BUILD_CONFIG%\shader_cache\*" "C:\Tools\fcc\shader_cache\" >nul
)
if /I "%BUILD_CONFIG%"=="Release" (
    rem Release 不生成/不部署 pdb；清掉旧的 RelWithDebInfo pdb 避免误导
    if exist "C:\Tools\fcc\fcc.pdb" del /f /q "C:\Tools\fcc\fcc.pdb" >nul 2>&1
) else (
    copy /y %BUILD_CONFIG%\fcc.pdb "C:\Tools\fcc\fcc.pdb" >nul 2>&1
)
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
