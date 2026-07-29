@echo off
cd /d "%~dp0"

rem Usage: build.bat [Release|RelWithDebInfo|Debug|msi]
rem Default: RelWithDebInfo (optimized build with PDB for profiling)
rem msi:    Release build + MSI installer package (requires WiX Toolset v3.14)

set "BUILD_CONFIG=RelWithDebInfo"
set "BUILD_MSI=0"

if /I "%~1"=="msi" (
    set "BUILD_CONFIG=Release"
    set "BUILD_MSI=1"
) else if not "%~1"=="" (
    set "BUILD_CONFIG=%~1"
)

rem === Setup MSVC environment ===
if not defined VCINSTALLDIR (
    call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvarsall.bat" x64
)

rem === Build LuaJIT static library (if not already built) ===
if not exist "3rd\luajit\src\lua51.lib" (
    echo === Building LuaJIT static library ===
    if not exist "3rd\luajit\src\msvcbuild.bat" (
        echo === Initializing LuaJIT submodule ===
        git submodule update --init 3rd/luajit
        if errorlevel 1 (
            echo ERROR: Failed to init LuaJIT submodule
            exit /b 1
        )
    )
    pushd 3rd\luajit\src
    call msvcbuild.bat static
    if errorlevel 1 (
        echo ERROR: LuaJIT build failed
        popd
        exit /b 1
    )
    popd
    echo OK: LuaJIT built
) else (
    echo OK: LuaJIT already built
)

echo === CMake configure (MSVC / DX11) [%BUILD_CONFIG%] ===
if not exist build mkdir build
cd build
copy ..\res\fcc.ico .\ >nul 2>&1

if "%BUILD_MSI%"=="1" (
    cmake .. -G "Visual Studio 18 2026" -A x64 -DFCC_USE_DX11=ON -DCMAKE_BUILD_TYPE=%BUILD_CONFIG% -DFCC_BUILD_MSI=ON
) else (
    cmake .. -G "Visual Studio 18 2026" -A x64 -DFCC_USE_DX11=ON -DCMAKE_BUILD_TYPE=%BUILD_CONFIG%
)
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

if "%BUILD_MSI%"=="1" (
    echo.
    echo === Build MSI installer ===
    cmake --build . --config %BUILD_CONFIG% --target msi
    if errorlevel 1 (
        echo WARNING: MSI build failed
    ) else (
        echo OK: MSI installer generated
        dir /b fcc-*-x64.msi 2>nul
    )
    cd ..
    exit /b 0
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
    if exist "C:\Tools\fcc\fcc.pdb" del /f /q "C:\Tools\fcc\fcc.pdb" >nul 2>&1
) else (
    copy /y %BUILD_CONFIG%\fcc.pdb "C:\Tools\fcc\fcc.pdb" >nul 2>&1
    if exist "%BUILD_CONFIG%\plugins\fcc_mpv_plugin.pdb" copy /y "%BUILD_CONFIG%\plugins\fcc_mpv_plugin.pdb" "C:\Tools\fcc\plugins\" >nul 2>&1
    if exist "%BUILD_CONFIG%\plugins\fcc_lua_plugin.pdb" copy /y "%BUILD_CONFIG%\plugins\fcc_lua_plugin.pdb" "C:\Tools\fcc\plugins\" >nul 2>&1
)
rem Plugin DLLs
if not exist "C:\Tools\fcc\plugins" mkdir "C:\Tools\fcc\plugins"
copy /y "%BUILD_CONFIG%\plugins\fcc_mpv_plugin.dll" "C:\Tools\fcc\plugins\fcc_mpv_plugin.dll" >nul 2>&1
if not exist "C:\Tools\fcc\plugins\fcc_mpv_plugin.dll" copy /y "%BUILD_CONFIG%\fcc_mpv_plugin.dll" "C:\Tools\fcc\plugins\fcc_mpv_plugin.dll" >nul 2>&1
copy /y "..\3rd\mpv\dll\libmpv-2.dll" "C:\Tools\fcc\plugins\" >nul 2>&1
rem Lua plugin
if exist "%BUILD_CONFIG%\plugins\fcc_lua_plugin.dll" (
    copy /y "%BUILD_CONFIG%\plugins\fcc_lua_plugin.dll" "C:\Tools\fcc\plugins\fcc_lua_plugin.dll"
    echo OK: fcc_lua_plugin.dll deployed
) else if exist "%BUILD_CONFIG%\fcc_lua_plugin.dll" (
    copy /y "%BUILD_CONFIG%\fcc_lua_plugin.dll" "C:\Tools\fcc\plugins\fcc_lua_plugin.dll"
    echo OK: fcc_lua_plugin.dll deployed
) else (
    echo WARNING: fcc_lua_plugin.dll not found
)
rem Python plugin
if exist "%BUILD_CONFIG%\plugins\fcc_python_plugin.dll" (
    copy /y %BUILD_CONFIG%\plugins\fcc_python_plugin.dll "C:\Tools\fcc\plugins\" >nul 2>&1
)
if exist "%BUILD_CONFIG%\plugins\python" (
    xcopy /y /s /i "%BUILD_CONFIG%\plugins\python" "C:\Tools\fcc\plugins\python\" >nul 2>&1
)
rem Scripts directory (Lua scripts)
if exist "%BUILD_CONFIG%\scripts" (
    echo copy scripts
    xcopy /y /s /i "%BUILD_CONFIG%\scripts" "C:\Tools\fcc\scripts\" >nul 2>&1
) else if exist "..\scripts" (
    echo copy scripts
    xcopy /y /s /i "..\scripts" "C:\Tools\fcc\scripts\" >nul 2>&1
)
rem Firework sounds
if exist "..\res\sounds\firework\*.mp3" (
    if not exist "C:\Tools\fcc\res\sounds\firework" mkdir "C:\Tools\fcc\res\sounds\firework"
    copy /y "..\res\sounds\firework\*.mp3" "C:\Tools\fcc\res\sounds\firework\" >nul
)
echo.
if exist "C:\Tools\fcc\fcc.exe" (echo BUILD OK - C:\Tools\fcc\fcc.exe [%BUILD_CONFIG%]) else (echo BUILD FAILED)

cd ..
