@echo off
rem Force MSVC toolchain (MSBuild/cl) English output (VSLANG=1033, ASCII-safe)
set VSLANG=1033
rem #2495 originally switched the console to GBK(936) here because build.bat
rem had switched it to 65001 and VS2026 MSVC emits localized GBK Chinese.
rem #2612: ALL chcp switching removed - changing the console code page makes
rem conhost rebuild its text buffer = clears the screen + wipes scrollback.
rem On a Chinese system the OEM console page IS 936 already (VS2026 MSVC
rem output renders correctly); on the caller side build.bat no longer
rem switches to 65001 either (fcc CLI output uses WriteConsoleW).
rem ============================================================================
rem libaom one-time prebuild (shared by build.bat / build_dbg.bat)
rem Builds aom ONCE into 3rd\libavif\ext\aom\build.libavif\aom.lib; libavif then
rem consumes it via LocalAom.cmake IMPORTED branch, so aom (~330 objs) is never
rem rebuilt on day-to-day builds / reconfigures.
rem NOTE: cmake args MUST stay in sync with FCC_AOM_CACHE_ARGS in CMakeLists.txt!
rem ============================================================================
cd /d "%~dp0.."

if not exist "3rd\libavif\ext\aom\CMakeLists.txt" (
    echo ERROR: 3rd\libavif\ext\aom missing - run build.bat first
    exit /b 1
)

if exist "3rd\libavif\ext\aom\build.libavif\aom.lib" (
    echo OK: libaom prebuilt lib cached - build.libavif\aom.lib
    exit /b 0
)

rem #2495: purge stale assembler cache entries - aom's find_program returns
rem the cached CMAKE_ASM_NASM_COMPILER without existence checks, so a tool
rem deleted from the machine (removed Strawberry yasm) FATALs the configure.
set "AOM_CACHE=3rd\libavif\ext\aom\build.libavif\build\CMakeCache.txt"
if exist "%AOM_CACHE%" (
    findstr /b /c:"CMAKE_ASM_NASM_COMPILER" "%AOM_CACHE%" > "%TEMP%\fcc_asm_line.txt" 2>nul
    for /f "usebackq delims=" %%L in ("%TEMP%\fcc_asm_line.txt") do (
        for /f "tokens=2 delims==" %%V in ("%%L") do (
            if not exist "%%V" (
                echo WARNING: stale assembler %%V purged from aom cache
                findstr /v /b /c:"CMAKE_ASM_NASM_COMPILER" "%AOM_CACHE%" > "%AOM_CACHE%.new"
                move /y "%AOM_CACHE%.new" "%AOM_CACHE%" >nul
            )
        )
    )
    del "%TEMP%\fcc_asm_line.txt" 2>nul
)

if not exist "3rd\libavif\ext\aom\build.libavif\build\CMakeCache.txt" (
    if not exist "3rd\libavif\ext\aom\build.libavif\build" mkdir "3rd\libavif\ext\aom\build.libavif\build"
    pushd "3rd\libavif\ext\aom\build.libavif\build"
    rem #1631 B2: same as build.bat - CMake auto-picks local VS generator;
    rem FCC_VS_GENERATOR env can override. (#1656: keep ASCII-only comments)
    if defined FCC_VS_GENERATOR (
        cmake ..\.. -G "%FCC_VS_GENERATOR%" -A x64 ^
            -DCMAKE_C_FLAGS:STRING=/utf-8 ^
            -DCONFIG_AV1_DECODER:BOOL=1 ^
            -DCONFIG_AV1_ENCODER:BOOL=1 ^
            -DCONFIG_PIC:BOOL=1 ^
            -DCONFIG_WEBM_IO:BOOL=0 ^
            -DCONFIG_LIBYUV:BOOL=1 ^
            -DENABLE_DOCS:BOOL=0 ^
            -DENABLE_EXAMPLES:BOOL=0 ^
            -DENABLE_TESTS:BOOL=0 ^
            -DENABLE_TESTDATA:BOOL=0 ^
            -DENABLE_TOOLS:BOOL=0 ^
            -DCMAKE_MSVC_RUNTIME_LIBRARY:STRING=MultiThreaded
    ) else (
        cmake ..\.. -A x64 ^
            -DCMAKE_C_FLAGS:STRING=/utf-8 ^
            -DCONFIG_AV1_DECODER:BOOL=1 ^
            -DCONFIG_AV1_ENCODER:BOOL=1 ^
            -DCONFIG_PIC:BOOL=1 ^
            -DCONFIG_WEBM_IO:BOOL=0 ^
            -DCONFIG_LIBYUV:BOOL=1 ^
            -DENABLE_DOCS:BOOL=0 ^
            -DENABLE_EXAMPLES:BOOL=0 ^
            -DENABLE_TESTS:BOOL=0 ^
            -DENABLE_TESTDATA:BOOL=0 ^
            -DENABLE_TOOLS:BOOL=0 ^
            -DCMAKE_MSVC_RUNTIME_LIBRARY:STRING=MultiThreaded
    )
    if errorlevel 1 (
        echo ERROR: libaom prebuilt configure failed
        popd
        exit /b 1
    )
    popd
)

echo === Building libaom prebuilt lib - one-time, ~2-4 min ===
pushd "3rd\libavif\ext\aom\build.libavif\build"
if errorlevel 1 (
    echo ERROR: Failed to enter libaom build directory
    exit /b 1
)
rem /nologo: suppress MSBuild banner; /nr:false: no node reuse - reused MSBuild
rem   worker nodes linger and hold IntDir file handles -> LNK1104 on shared
rem   subbuild trees (aom build.libavif is shared across all configs/sessions)
rem /p:IgnoreWarnIntDirSharingDetected: #1656 suppress MSB8028 localized warning
cmake --build . --config Release --target aom -- /nologo /m /nr:false /p:TrackFileAccess=false /p:IgnoreWarnIntDirSharingDetected=true
if errorlevel 1 (
    echo ERROR: libaom prebuilt build failed
    popd
    exit /b 1
)
cmake -E copy_if_different "Release\aom.lib" "..\aom.lib"
if errorlevel 1 (
    echo ERROR: libaom prebuilt deploy failed
    popd
    exit /b 1
)
popd
echo OK: libaom prebuilt lib deployed to 3rd\libavif\ext\aom\build.libavif\aom.lib
exit /b 0
