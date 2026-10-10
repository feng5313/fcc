@echo off
rem Force MSVC toolchain (MSBuild/cl) English output (VSLANG=1033, ASCII-safe)
set VSLANG=1033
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

if not exist "3rd\libavif\ext\aom\build.libavif\build\CMakeCache.txt" (
    if not exist "3rd\libavif\ext\aom\build.libavif\build" mkdir "3rd\libavif\ext\aom\build.libavif\build"
    pushd "3rd\libavif\ext\aom\build.libavif\build"
    rem #1631 B2: same as build.bat - CMake auto-picks local VS generator;
    rem FCC_VS_GENERATOR env can override. (#1656: keep ASCII-only comments)
    if defined FCC_VS_GENERATOR (
        cmake ..\.. -G "%FCC_VS_GENERATOR%" -A x64 ^
            -DAOM_TARGET_CPU=generic ^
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
            -DAOM_TARGET_CPU=generic ^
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
rem /nologo: suppress MSBuild banner; /p:IgnoreWarnIntDirSharingDetected: #1656
rem   suppress MSB8028 localized warning (aom per-target IntDir false positive)
cmake --build . --config Release --target aom -- /nologo /m /p:TrackFileAccess=false /p:IgnoreWarnIntDirSharingDetected=true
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
