@echo off
rem Force MSVC toolchain (MSBuild/cl) English output (VSLANG=1033, ASCII-safe)
set VSLANG=1033
rem ============================================================================
rem libaom prebuild - build ownership lives HERE (build.bat calls it with the
rem active config), never inside the main build tree.
rem Output: 3rd\libavif\ext\aom\build.libavif\aom.lib, consumed by libavif's
rem LocalAom.cmake as an IMPORTED target -> the main tree holds no aom sources,
rem so day-to-day builds / reconfigures do zero third-party work.
rem Cache validity marker build.libavif\prebuild.marker records
rem   <config>;<cmake args>;<aom git rev>
rem and is rewritten after every successful build; a mismatch (config switch,
rem arg change, aom source update) triggers an incremental inner build - the
rem subtree keeps per-config obj dirs, so only the missing config compiles.
rem #2686: this used to be an ExternalProject in CMakeLists.txt; every main
rem configure rewrote custominfo/cfgcmd/cache-<cfg>.cmake, which cascaded the
rem step stamps and re-ran the inner aom MSBuild -> dozens of duplicate
rem "Building Custom Rule .../ext/aom/CMakeLists.txt" lines (the VS generator
rem attaches that rule to every aom target project) plus rtcd regeneration.
rem Control flow uses nested blocks, no goto labels: cmd's label lookup is
rem unreliable on LF-only batch files (this file is stored with LF endings).
rem NOTE: the arg list here is authoritative; LocalAom.cmake's FetchContent
rem fallback (aom.lib missing) uses libavif's own defaults.
rem ============================================================================
cd /d "%~dp0.."

set "AOM_CFG=Release"
if not "%~1"=="" set "AOM_CFG=%~1"

set "AOM_DIR=3rd\libavif\ext\aom"
set "AOM_OUT=%AOM_DIR%\build.libavif"
set "AOM_SUB=%AOM_OUT%\build"
set "AOM_LIB=%AOM_OUT%\aom.lib"
set "AOM_MARK=%AOM_OUT%\prebuild.marker"

if not exist "%AOM_DIR%\CMakeLists.txt" (
    echo ERROR: %AOM_DIR% missing - run build.bat first
    exit /b 1
)

rem Canonical configure args - this file is the single source of truth; the
rem marker records the fingerprint and CMakeLists.txt only consumes the lib.
rem SUPPRESS_REGENERATION: aom's configure rewrites config/*.cmake stamps right
rem next to generate.stamp, so ZERO_CHECK re-ran configure on every inner build
rem and recompiled all ~330 objects (and every aom project printed "Building
rem Custom Rule ext/aom/CMakeLists.txt"). Reconfiguration is explicit here, on
rem marker mismatch (config / args / aom revision), so regeneration is off.
set "AOM_ARGS=-DCMAKE_C_FLAGS:STRING=/utf-8 -DCMAKE_SUPPRESS_REGENERATION:BOOL=1 -DCONFIG_AV1_DECODER:BOOL=1 -DCONFIG_AV1_ENCODER:BOOL=1 -DCONFIG_PIC:BOOL=1 -DCONFIG_WEBM_IO:BOOL=0 -DCONFIG_LIBYUV:BOOL=1 -DENABLE_DOCS:BOOL=0 -DENABLE_EXAMPLES:BOOL=0 -DENABLE_TESTS:BOOL=0 -DENABLE_TESTDATA:BOOL=0 -DENABLE_TOOLS:BOOL=0 -DCMAKE_MSVC_RUNTIME_LIBRARY:STRING=MultiThreaded"

set "AOM_REV="
for /f "usebackq delims=" %%r in (`git -C "%AOM_DIR%" rev-parse HEAD 2^>nul`) do set "AOM_REV=%%r"

set "WANT=%AOM_CFG%;%AOM_ARGS%;%AOM_REV%"
set "HAVE="
if exist "%AOM_MARK%" for /f "usebackq delims=" %%m in ("%AOM_MARK%") do set "HAVE=%%m"

rem STATE: cached = marker matches, nothing to do; verify = lib present but no
rem marker (adopt it after an incremental build, no reconfigure); build = lib
rem missing or marker mismatch -> configure + incremental inner build.
set "STATE=build"
if exist "%AOM_LIB%" (
    if "%HAVE%"=="%WANT%" (
        echo OK: libaom prebuilt lib cached - %AOM_OUT%\aom.lib [%AOM_CFG%]
        exit /b 0
    )
    if not defined HAVE (
        set "STATE=verify"
        if not exist "%AOM_SUB%\CMakeCache.txt" set "STATE=build"
    )
)

if not "%STATE%"=="verify" (
    rem #2495: stale assembler self-heal - aom's find_program returns the cached
    rem CMAKE_ASM_NASM_COMPILER without existence checks, so a tool deleted from
    rem the machine (removed WinLibs or Strawberry yasm) FATALs the configure.
    rem Cache entries cannot be surgically edited: deleting only the value line
    rem leaves a dangling "//Path to a program." comment and CMake reports
    rem "Parse error in cache file", so drop the whole subbuild tree and
    rem reconfigure - an assembler change invalidates the asm objects anyway.
    set "AOM_CACHE=%AOM_SUB%\CMakeCache.txt"
    if exist "%AOM_CACHE%" (
        for /f "usebackq tokens=2 delims==" %%V in (`findstr /b /c:"CMAKE_ASM_NASM_COMPILER" "%AOM_CACHE%" 2^>nul`) do (
            if not exist "%%V" (
                echo WARNING: stale assembler %%V - dropping aom subbuild tree
                rmdir /s /q "%AOM_SUB%" 2>nul
            )
        )
    )

    rem cmake FORCE-updates the subtree cache with the canonical args; unchanged
    rem generated files keep their mtime so this is not a rebuild storm. A failed
    rem configure (torn cache from a concurrent or aborted run) wipes the tree and
    rem retries once.
    if not exist "%AOM_SUB%" mkdir "%AOM_SUB%"
    pushd "%AOM_SUB%"
    if errorlevel 1 (
        echo ERROR: failed to enter libaom build directory %AOM_SUB%
        exit /b 1
    )

    rem #1631 B2: CMake auto-picks the local VS generator; FCC_VS_GENERATOR overrides.
    if defined FCC_VS_GENERATOR (
        cmake ..\.. -G "%FCC_VS_GENERATOR%" -A x64 %AOM_ARGS%
    ) else (
        cmake ..\.. -A x64 %AOM_ARGS%
    )
    if errorlevel 1 (
        popd
        echo WARNING: aom configure failed - wiping subbuild tree, retrying once
        rmdir /s /q "%AOM_SUB%" 2>nul
        mkdir "%AOM_SUB%"
        pushd "%AOM_SUB%"
        if defined FCC_VS_GENERATOR (
            cmake ..\.. -G "%FCC_VS_GENERATOR%" -A x64 %AOM_ARGS%
        ) else (
            cmake ..\.. -A x64 %AOM_ARGS%
        )
        if errorlevel 1 (
            echo ERROR: libaom prebuilt configure failed after retry
            popd
            exit /b 1
        )
    )
) else (
    pushd "%AOM_SUB%"
    if errorlevel 1 (
        echo ERROR: failed to enter libaom build directory %AOM_SUB%
        exit /b 1
    )
)

echo === Building libaom prebuilt lib - %AOM_CFG% ^(incremental; full only on the first build of a config^) ===
rem /nologo: suppress MSBuild banner; /nr:false: no node reuse - reused MSBuild
rem   worker nodes linger and hold IntDir file handles -> LNK1104 on shared
rem   subbuild trees (aom build.libavif is shared across all configs/sessions)
rem /p:IgnoreWarnIntDirSharingDetected=true: #1656 suppress MSB8028.
rem TrackFileAccess must stay ON: with it off MSBuild treats every CustomBuild
rem rule as out of date, so rtcd headers regenerate on each pass and all ~330
rem objects recompile - the inner build would never be incremental.
cmake --build . --config %AOM_CFG% --target aom -- /nologo /m /nr:false /p:IgnoreWarnIntDirSharingDetected=true
if errorlevel 1 (
    echo ERROR: libaom prebuilt build failed
    popd
    exit /b 1
)
popd

rem copy_if_different: unchanged content leaves aom.lib mtime untouched, so the
rem main build tree sees no third-party change and relinks nothing.
cmake -E copy_if_different "%AOM_SUB%\%AOM_CFG%\aom.lib" "%AOM_LIB%"
if errorlevel 1 (
    echo ERROR: libaom prebuilt deploy failed
    exit /b 1
)
>"%AOM_MARK%" echo %WANT%
echo OK: libaom prebuilt lib deployed to %AOM_OUT%\aom.lib [%AOM_CFG%]
exit /b 0
