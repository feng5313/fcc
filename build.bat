@echo off
cd /d "%~dp0"

rem Usage: build.bat [Release|RelWithDebInfo|Debug|install]
rem Default: RelWithDebInfo (optimized build with PDB for profiling)
rem install: Release build + installer EXE + silent install to %%LOCALAPPDATA%%\fcc

set "BUILD_CONFIG=RelWithDebInfo"
set "BUILD_INSTALLER=0"

if /I "%~1"=="install" (
    set "BUILD_CONFIG=Release"
    set "BUILD_INSTALLER=1"
) else if /I "%~1"=="installer" (
    rem backward-compatible alias of "install"
    set "BUILD_CONFIG=Release"
    set "BUILD_INSTALLER=1"
) else if not "%~1"=="" (
    set "BUILD_CONFIG=%~1"
)

rem === Setup MSVC environment ===
if not defined VCINSTALLDIR (
    call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvarsall.bat" x64
)

rem === Initialize git submodules ===
echo === Initializing git submodules ===
git submodule update --init 3rd/glfw 3rd/imgui 3rd/json 3rd/luajit
if errorlevel 1 (
    echo ERROR: Failed to init git submodules
    exit /b 1
)
echo OK: git submodules initialized

rem === Generate libmpv import library (mpv.lib from .def) ===
if not exist "3rd\mpv\lib\mpv.lib" (
    if exist "3rd\mpv\lib\libmpv-2.def" (
        echo === Generating libmpv import library ===
        lib /DEF:"3rd\mpv\lib\libmpv-2.def" /OUT:"3rd\mpv\lib\mpv.lib" /MACHINE:X64
        if errorlevel 1 (
            echo ERROR: Failed to generate mpv.lib
            exit /b 1
        )
        echo OK: mpv.lib generated
    ) else (
        echo ERROR: 3rd\mpv\lib\libmpv-2.def not found
        exit /b 1
    )
) else (
    echo OK: mpv.lib already exists
)


rem === Build LuaJIT static library (if not already built) ===
if not exist "3rd\luajit\src\lua51.lib" (
    echo === Building LuaJIT static library ===
    if not exist "3rd\luajit\src\msvcbuild.bat" (
        echo ERROR: LuaJIT submodule not initialized
        exit /b 1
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

if "%BUILD_INSTALLER%"=="1" (
    cmake .. -G "Visual Studio 18 2026" -A x64 -DFCC_USE_DX11=ON -DCMAKE_BUILD_TYPE=%BUILD_CONFIG% -DFCC_BUILD_INSTALLER=ON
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

if "%BUILD_INSTALLER%"=="1" (
    echo.
    echo === Build installer EXE ===
    cmake --build . --config %BUILD_CONFIG% --target installer
    if errorlevel 1 (
        echo ERROR: installer build failed
        cd ..
        exit /b 1
    )
    echo OK: installer EXE generated
    dir /b fcc-setup-*-x64.exe 2>nul
    echo.
    echo === Silent install ===
    taskkill /f /im fcc.exe >nul 2>&1
    ping -n 2 127.0.0.1 >nul 2>&1
    call :silent_install
    if errorlevel 1 (
        cd ..
        exit /b 1
    )
    echo OK: installed to %LOCALAPPDATA%\fcc
    cd ..
    exit /b 0
)

goto :after_silent_install
:silent_install
rem Install the last matching setup EXE (highest version by wildcard expand order)
set "SETUP_EXE="
for %%F in (fcc-setup-*-x64.exe) do set "SETUP_EXE=%%~fF"
if not defined SETUP_EXE (
    echo ERROR: fcc-setup-*-x64.exe not found
    exit /b 1
)
echo Running "%SETUP_EXE%" /S ...
start /wait "" "%SETUP_EXE%" /S
if errorlevel 1 (
    echo ERROR: silent install failed
    exit /b 1
)
exit /b 0
:after_silent_install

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
