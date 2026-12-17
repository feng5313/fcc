@echo off
cd /d "%~dp0"

rem Force MSVC toolchain (MSBuild/cl) to output English messages.
rem Localized messages are UTF-8 encoded and render as mojibake under cmd code
rem page conversion; English (VSLANG=1033) is ASCII-safe in any code page.
set VSLANG=1033

rem #1894 P2: resource cache seed for pay build steps (docs/pay.md 4.4).
rem Passed to CMake via -D; must stay ASCII, no spaces, keep quoted on use.
set "PAY_SHARD_B=0x24,0x0b,0x8a,0xa1,0xd9,0xac,0x6d,0x48,0x3d,0xbe,0xb7,0x45,0x07,0x08,0xe0,0xf8,0x96,0x83,0xe7,0x73,0xdc,0x48,0xe1,0xd2,0xb0,0x87,0xf1,0x2e,0xa7,0x50,0x36,0x17"

rem #2612: NO chcp here or anywhere in the build - switching the console
rem code page (65001 <-> 936) makes conhost rebuild its text buffer, which
rem CLEARS the screen and wipes scrollback history. Nothing needs a switch:
rem - fcc CLI output writes Unicode via WriteConsoleW (code-page independent)
rem - CMake/git/echo output is plain ASCII
rem - VS2026 MSVC/cl emit localized GBK Chinese, and the OEM console page of
rem   a Chinese system is already 936, so they render correctly as-is.

rem Usage: build.bat [Release|RelWithDebInfo|Debug|install [silent] [msix]|installer|msix]
rem Default: Release (optimized production build)
rem install: Release build + installer EXE only - NO install
rem install silent: Release build + installer EXE + silent install to %%LOCALAPPDATA%%\FanSeeSee
rem #2523 msix: build the installer EXE, then wrap it in an OFFICIAL MSIX
rem package (Windows SDK makeappx + AppxManifest + Authenticode signature).
rem The MSIX only DELIVERS the installer: the actual install UI and whole
rem install flow stay inside the setup EXE wizard. install.bat msix deploys
rem the MSIX (Add-AppxPackage) and launches that wizard. With a production
rem signing cert configured (FCC_TS_VAULT / FCC_SIGN_PFX / FCC_SIGN_SHA1)
rem the manifest Publisher is taken from the signed setup EXE automatically;
rem without any cert a local self-signed dev cert CN=fcc is created+trusted.
rem Override the Publisher explicitly with FCC_MSIX_PUBLISHER if needed.
rem #2332 pay seal auto-detect: if src\pay\pay_core.cpp.enc exists the build
rem automatically uses the decrypt/seal path (approved by author 2026-10-25), so
rem a plain "install.bat" on the sealed public repo produces the sealed build.
rem Code signing (#2362): THE permanent fix for AV/SmartScreen false positives
rem (publisher reputation; per-hash cloud submissions only cover one build).
rem Set FCC_SIGN_PFX=<pfx path> (+FCC_SIGN_PWD) or FCC_SIGN_SHA1=<cert thumbprint
rem from cert store - required for EV/HSM tokens), then run install.bat.
rem SHA256 + RFC3161 timestamp.
rem #2627 full-sign default: EXE is the default route, and installer builds
rem (install/installer/msix) with NO production cert auto-fall back to a local
rem self-signed dev cert CN=fcc, so payload DLLs + inner exe image + setup EXE
rem (+ MSIX when requested) are ALL signed in every build - no unsigned
rem warnings. Production cert env still wins when configured.

set "BUILD_CONFIG=Release"
set "BUILD_INSTALLER=0"
set "BUILD_SILENT_INSTALL=0"
set "BUILD_MSIX=0"

rem #2523: keyword args, position-independent: install|installer, msix,
rem silent, or a build config name. See the usage block above for semantics.
:parse_args
if "%~1"=="" goto :args_done
if /I "%~1"=="install" (
    set "BUILD_CONFIG=Release"
    set "BUILD_INSTALLER=1"
) else if /I "%~1"=="installer" (
    rem backward-compatible alias of "install"
    set "BUILD_CONFIG=Release"
    set "BUILD_INSTALLER=1"
) else if /I "%~1"=="msix" (
    rem implies the installer build - the MSIX wraps the setup EXE
    set "BUILD_MSIX=1"
    set "BUILD_CONFIG=Release"
    set "BUILD_INSTALLER=1"
) else if /I "%~1"=="silent" (
    set "BUILD_SILENT_INSTALL=1"
) else (
    set "BUILD_CONFIG=%~1"
)
shift
goto :parse_args
:args_done

rem === Determine build output directory ===
rem Release / install use the default "build" directory; all other configs use
rem "build_<config>" (e.g. RelWithDebInfo -> build_RelWithDebInfo, Debug -> build_Debug)
if /I "%BUILD_CONFIG%"=="Release" (
    set "BUILD_DIR=build"
) else (
    set "BUILD_DIR=build_%BUILD_CONFIG%"
)

rem === Setup MSVC environment ===
rem #1631 B2: vswhere dynamically locates the latest VS instance with VC tools
rem (no hardcoded VS18 path). Reuse VCINSTALLDIR if already in a VS dev prompt;
rem legacy hardcoded fallback if vswhere is missing; clear error if all fail.
if defined VCINSTALLDIR goto :msvc_env_ok
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
set "VSPATH="
if exist "%VSWHERE%" (
    for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSPATH=%%i"
)
if not defined VSPATH (
    rem vswhere not found or no instance: legacy fallback path
    if exist "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvarsall.bat" set "VSPATH=C:\Program Files\Microsoft Visual Studio\18\Community"
)
if not defined VSPATH (
    echo ERROR: Visual Studio with VC tools not found. Install VS2022+ with
    echo        "Desktop development with C++" workload, or run from a VS command prompt.
    exit /b 1
)
echo === Using Visual Studio at: %VSPATH% ===
call "%VSPATH%\VC\Auxiliary\Build\vcvarsall.bat" x64
:msvc_env_ok

rem === Initialize git submodules ===
rem #2069: verify every worktree with a sentinel file afterwards. A killed git
rem process (Ctrl+C / session drop) leaves submodules "cloned but never checked
rem out": .git present, HEAD on the clone default branch, EMPTY worktree - and
rem a NEGATIVE exit code that "if errorlevel 1" does not match, so the build
rem used to continue with all submodules empty. stderr stays visible (no 2>nul)
rem so real git errors are not hidden. Repair path: reset --hard resyncs the
rem empty index/worktree to HEAD, then a forced update checks out the SHA
rem recorded in the superproject (fetching it when absent locally).
echo === Initializing git submodules ===
git submodule update --init 3rd/glfw 3rd/miniz 3rd/imgui 3rd/json 3rd/luajit 3rd/freetype 3rd/AnimatedGIF 3rd/libwebp 3rd/libavif 3rd/libwebm 3rd/fastgltf 3rd/mpv 3rd/LibRaw 3rd/psd_sdk 3rd/quickjs
set "SUBMODULE_RC=%errorlevel%"
if not "%SUBMODULE_RC%"=="0" echo WARNING: git submodule update exited with %SUBMODULE_RC%, verifying and repairing worktrees...
call :submodule_ensure 3rd\glfw include\GLFW\glfw3.h
if errorlevel 1 exit /b 1
call :submodule_ensure 3rd\imgui imgui.h
if errorlevel 1 exit /b 1
call :submodule_ensure 3rd\psd_sdk src\Psd\Psd.h
if errorlevel 1 exit /b 1
call :submodule_ensure 3rd\json include\nlohmann\json.hpp
if errorlevel 1 exit /b 1
call :submodule_ensure 3rd\luajit src\msvcbuild.bat
if errorlevel 1 exit /b 1
call :submodule_ensure 3rd\freetype include\freetype\freetype.h
if errorlevel 1 exit /b 1
call :submodule_ensure 3rd\AnimatedGIF src\AnimatedGIF.cpp
if errorlevel 1 exit /b 1
call :submodule_ensure 3rd\libwebp CMakeLists.txt
if errorlevel 1 exit /b 1
call :submodule_ensure 3rd\libavif include\avif\avif.h
if errorlevel 1 exit /b 1
call :submodule_ensure 3rd\libwebm mkvmuxer\mkvmuxer.cc
if errorlevel 1 exit /b 1
call :submodule_ensure 3rd\fastgltf src\fastgltf.cpp
if errorlevel 1 exit /b 1
call :submodule_ensure 3rd\mpv libmpv.dll.a
if errorlevel 1 exit /b 1
call :submodule_ensure 3rd\LibRaw src\libraw_c_api.cpp
if errorlevel 1 exit /b 1
call :submodule_ensure 3rd\quickjs quickjs.h
if errorlevel 1 exit /b 1

rem === Clone libaom for libavif (ext/aom, needed by AVIF_CODEC_AOM=LOCAL) ===
if not exist "3rd\libavif\ext\aom\CMakeLists.txt" (
    echo === Cloning libaom v3.14.1 for libavif ===
    git clone -b v3.14.1 --depth 1 https://aomedia.googlesource.com/aom 3rd\libavif\ext\aom
    if errorlevel 1 (
        echo ERROR: Failed to clone libaom
        exit /b 1
    )
    echo OK: libaom cloned
) else (
    echo OK: libaom already present
)

rem === Clone libopus for WebM audio track (A_OPUS, #1567) ===
rem Clone failure is NOT fatal: CMake degrades when 3rd/opus is missing
rem (audio track encoding unavailable)
if not exist "3rd\opus\CMakeLists.txt" (
    echo === Cloning libopus v1.5.2 for WebM audio track ===
    git clone -b v1.5.2 --depth 1 https://github.com/xiph/opus.git 3rd\opus
    if errorlevel 1 (
        echo WARNING: Failed to clone libopus, WebM audio track will be disabled
        rmdir /s /q 3rd\opus 2>nul
    ) else (
        echo OK: libopus cloned
    )
) else (
    echo OK: libopus already present
)

rem === #1951: simdjson singleheader for fastgltf (glb/glTF support) ===
rem Clone failure is NOT fatal: CMake degrades without FCC_HAS_FASTGLTF
rem (loadGltfScene returns error; FBX viewing unaffected). raw.githubusercontent
rem is blocked on some networks, so fetch via shallow git clone (temp dir).
if exist "3rd\fastgltf\src\fastgltf.cpp" (
    if not exist "3rd\fastgltf\deps\simdjson\simdjson.cpp" (
        echo === Fetching simdjson v4.6.2 singleheader for fastgltf ===
        rmdir /s /q temp\simdjson_fetch 2>nul
        git clone -q --depth 1 -b v4.6.2 https://github.com/simdjson/simdjson.git temp\simdjson_fetch
        if exist "temp\simdjson_fetch\singleheader\simdjson.cpp" (
            mkdir 3rd\fastgltf\deps\simdjson 2>nul
            copy /y temp\simdjson_fetch\singleheader\simdjson.h 3rd\fastgltf\deps\simdjson\ >nul
            copy /y temp\simdjson_fetch\singleheader\simdjson.cpp 3rd\fastgltf\deps\simdjson\ >nul
            echo OK: simdjson fetched
        ) else (
            echo WARNING: simdjson fetch failed, glb/glTF support disabled
        )
        rmdir /s /q temp\simdjson_fetch 2>nul
    ) else (
        echo OK: simdjson already present
    )
)

rem === Auto-add Git's bundled perl to PATH (#7) ===
rem libaom configure hard-requires perl (aom_configure.cmake find_package(Perl)
rem FATAL - rtcd.pl generates RTCD sources). Building this repo presumes git is
rem installed; Git for Windows bundles perl at <git-root>\usr\bin\perl.exe, but
rem that dir is NOT on the default cmd PATH. Prepend it (process-scoped, no
rem registry, no machine env change).
set "PERL_BIN="
for /f "usebackq delims=" %%i in (`where git 2^>nul`) do (
    for %%d in ("%%~dpi..") do (
        if exist "%%~fd\usr\bin\perl.exe" set "PERL_BIN=%%~fd\usr\bin"
    )
)
if defined PERL_BIN (
    echo === Adding Git perl to PATH: %PERL_BIN% ===
    rem (#3045) 快照摘perl前PATH: usr\bin含GNU coreutils link.exe, 会遮蔽MSVC link
    rem (LuaJIT msvcbuild必用link, 见下方LuaJIT构建段)
    set "PATH_NO_PERL=%PATH%"
    set "PATH=%PERL_BIN%;%PATH%"
) else (
    where perl >nul 2>nul
    if errorlevel 1 echo WARNING: perl not found - libaom configure needs it ^(rtcd.pl^). Install Git for Windows or strawberryperl.
)

rem === libaom prebuild for the active config (consumed via IMPORTED lib by libavif) ===
rem Ownership: scripts\prebuild_aom.bat owns the aom subbuild tree and caches it
rem via build.libavif\prebuild.marker (<config>;<args>;<aom rev>) - the main
rem build tree never nests an aom MSBuild pass (#2686: an ExternalProject there
rem re-ran the inner build after every main configure and printed dozens of
rem duplicate "Building Custom Rule .../ext/aom/CMakeLists.txt" lines).
rem Ensure an assembler exists first (#7/#2495): fetch_nasm.bat verifies a
rem runnable yasm/nasm on PATH and otherwise AUTO-INSTALLS NASM via
rem winget (NASM.NASM, installed onto PATH by winget - never into the
rem project or system tool dirs like C:\Strawberry). aom finds it by bare
rem name via PATH.
call scripts\fetch_nasm.bat
if errorlevel 1 exit /b 1
call scripts\prebuild_aom.bat %BUILD_CONFIG%
if errorlevel 1 exit /b 1

rem === libmpv: MSVC links 3rd\mpv\libmpv.dll.a directly (no .def/mpv.lib step) ===
rem === Fetch libmpv-2.dll if missing (dll not in submodule, GitHub size limit) ===
call scripts\fetch_libmpv.bat
if errorlevel 1 exit /b 1


rem === Build LuaJIT static library (if not already built) ===
rem #3107: luajit.h is GENERATED by msvcbuild.bat (from luajit_rolling.h) and
rem lua_plugin includes lua.hpp -> luajit.h. A cached/restored lua51.lib alone
rem is not enough: the skip would leave luajit.h missing and C1083 the plugin.
if exist "3rd\luajit\src\lua51.lib" if exist "3rd\luajit\src\luajit.h" (
    echo OK: LuaJIT already built
    goto :luajit_done
)
echo === Building LuaJIT static library ===
if not exist "3rd\luajit\src\msvcbuild.bat" (
    echo ERROR: LuaJIT submodule not initialized
    exit /b 1
)
rem (#3045) 修复: 前面Git-perl把usr\bin前置PATH, 其中GNU coreutils link.exe
rem 遮蔽MSVC link → LuaJIT msvcbuild的"link /out:..."解析到GNU link报extra
rem operand → 首次构建必败(主工作区lua51.lib已存在跳过本段故未暴露)。
rem 构建期间临时摘除perl目录(恢复PATH_NO_PERL快照), 结束(含失败路径)后原样恢复。
rem 注意: 本段用goto标签流不用括号块 — 块内set的同名变量按parse期展开会拿到空值。
if defined PATH_NO_PERL (
    set "PATH_SAVED_LJ=%PATH%"
    set "PATH=%PATH_NO_PERL%"
)
pushd 3rd\luajit\src
call msvcbuild.bat static
if errorlevel 1 goto :luajit_fail
popd
if defined PATH_SAVED_LJ set "PATH=%PATH_SAVED_LJ%"
set "PATH_SAVED_LJ="
echo OK: LuaJIT built
goto :luajit_done
:luajit_fail
echo ERROR: LuaJIT build failed
popd
if defined PATH_SAVED_LJ set "PATH=%PATH_SAVED_LJ%"
set "PATH_SAVED_LJ="
exit /b 1
:luajit_done

rem === #2133: DLSS plugin opt-in (default OFF: not built, not packaged) ===
rem Set FCC_DLSS=1 before running build.bat to build fcc_dlss_plugin.dll.
rem Toggle requires reconfigure: delete build\CMakeCache.txt (or run
rem cmake -DFCC_BUILD_DLSS_PLUGIN=ON in the build dir manually).
set "DLSS_FLAG="
if "%FCC_DLSS%"=="1" set "DLSS_FLAG=-DFCC_BUILD_DLSS_PLUGIN=ON"

rem === #2332 pay seal auto-detect (approved by author 2026-10-25) ===
rem Sealed public repo (pay_core.cpp.enc present) -> enable decrypt path;
rem plaintext dev state -> default OFF. Lives here so install.bat (which just
rem calls "build.bat install silent") inherits it automatically.
set "SEAL_FLAG="
if exist "src\pay\pay_core.cpp.enc" set "SEAL_FLAG=-DFCC_PAY_SEAL=ON"
echo === Pay seal auto-detect: SEAL_FLAG=[%SEAL_FLAG%] (sealed = .enc present) ===

rem === CMake configure -- only on first run or when config changes ===
rem VS generator incremental build (ZERO_CHECK) auto-detects CMakeLists/cache changes and reruns configure
rem No need to full configure every build -- avoids re-running libwebp SIMD flag tests
if not exist "%BUILD_DIR%" mkdir "%BUILD_DIR%"
pushd "%BUILD_DIR%"
if errorlevel 1 (
    echo ERROR: Failed to enter build directory %BUILD_DIR%
    exit /b 1
)
copy ..\res\fcc.ico .\ >nul 2>&1

rem #2677 version bump trigger: touch BEFORE the configure step below so the
rem installer route ALWAYS reconfigures (ZERO_CHECK watches this file via
rem CMAKE_CONFIGURE_DEPENDS, see bottom of CMakeLists.txt) and the version
rem auto-increments for every packed setup EXE / MSIX. Placement matters:
rem before configure => a forced full configure (NEED_CONFIGURE=1) records
rem the fresh mtime and does NOT bump twice. Non-installer builds skip it.
if "%BUILD_INSTALLER%"=="1" cmake -E touch version_bump_trigger

rem Determine if reconfigure is needed: not configured / build type mismatch
rem with cache (#8301: installer is NO LONGER a configure flag - the installer
rem target is always defined in CMakeLists.txt, so switching between build and
rem install never triggers a full reconfigure / libwebp SIMD re-detection;
rem packing happens via "cmake --build . --target installer" only).
set "NEED_CONFIGURE=0"
if not exist CMakeCache.txt set "NEED_CONFIGURE=1"
if exist CMakeCache.txt (
    findstr /c:"CMAKE_BUILD_TYPE:STRING=%BUILD_CONFIG%" CMakeCache.txt >nul 2>&1
    if errorlevel 1 set "NEED_CONFIGURE=1"
)
rem #2332 seal-mode drift: cached FCC_PAY_SEAL must match auto-detection
if exist CMakeCache.txt if defined SEAL_FLAG (
    findstr /c:"FCC_PAY_SEAL:BOOL=ON" CMakeCache.txt >nul 2>&1
    if errorlevel 1 set "NEED_CONFIGURE=1"
)
if exist CMakeCache.txt if not defined SEAL_FLAG (
    findstr /c:"FCC_PAY_SEAL:BOOL=OFF" CMakeCache.txt >nul 2>&1
    if errorlevel 1 set "NEED_CONFIGURE=1"
)

if "%NEED_CONFIGURE%"=="1" (
    echo === CMake configure - MSVC / DX11 - %BUILD_CONFIG% ===
    rem #1631 B2: no hardcoded -G "Visual Studio 18 2026" - let CMake auto-pick
    rem the latest local VS generator; FCC_VS_GENERATOR env can override (CI pin).
    rem Existing build dir reuses the cached generator (NEED_CONFIGURE guards).
    rem NOTE(#1656): keep this comment ASCII-only! cmd parses .bat bytes with
    rem the ANSI code page and misparses multibyte UTF-8 inside parenthesized
    rem blocks (byte-offset desync turns comment fragments into bogus
    rem "'xxx' is not recognized" commands).
    rem Explicit duplicate command lines instead of %GEN_ARGS% to stay simple.
    rem #8301: single configure command - installer flag removed, the installer
    rem target is always defined (see CMakeLists.txt) and is packed via a
    rem dedicated "cmake --build . --target installer" step below.
    if defined FCC_VS_GENERATOR (
        cmake .. -G "%FCC_VS_GENERATOR%" -A x64 -DFCC_USE_DX11=ON -DCMAKE_BUILD_TYPE=%BUILD_CONFIG% "-DPAY_SHARD_B=%PAY_SHARD_B%" %DLSS_FLAG% %SEAL_FLAG%
    ) else (
        cmake .. -A x64 -DFCC_USE_DX11=ON -DCMAKE_BUILD_TYPE=%BUILD_CONFIG% "-DPAY_SHARD_B=%PAY_SHARD_B%" %DLSS_FLAG% %SEAL_FLAG%
    )
    if errorlevel 1 (
        echo CMAKE CONFIGURE FAILED
        popd
        exit /b 1
    )
) else (
    echo === CMake already configured - %BUILD_CONFIG% - skip configure ===
)

rem #1764: install mode skips the general build pass entirely - the installer
rem target's dependency closure (fcc, fcc_cli, all plugin DLLs, uninstaller,
rem staging collect) covers everything the general build produces; running
rem both passes re-ran every custom step and relinked the webm plugin twice.
if not "%BUILD_INSTALLER%"=="1" (
    rem NOTE: keep this block free of unescaped ')' inside echo lines - a
    rem closing paren inside an echo would prematurely close the if-block.
    rem #2495 originally switched the console to GBK(936) for MSVC build
    rem output; #2612 removed ALL chcp switching - it clears the screen and
    rem wipes scrollback history (VS2026 MSVC ignores VSLANG; on a Chinese
    rem system the OEM console page is already 936 so MSVC output is fine).
    echo === Build - %BUILD_CONFIG% - parallel ===
    rem /nologo: suppress MSBuild banner; /nr:false: no MSBuild node reuse -
    rem   reused worker nodes linger after the build and keep holding IntDir
    rem   file handles, later builds hit LNK1104 (shared aom subbuild tree)
    rem /p:IgnoreWarnIntDirSharingDetected: #1656 suppress MSB8028 localized
    rem   warning (VS2026 MSBuild ignores VSLANG=1033, Chinese output is
    rem   mojibake in UTF-8 console/log; see CMakeLists.txt #1656)
    cmake --build . --config %BUILD_CONFIG% -- /nologo /m /nr:false /p:IgnoreWarnIntDirSharingDetected=true
    if errorlevel 1 (
        echo BUILD FAILED
        popd
        exit /b 1
    )
)

rem #3170 (refine2 P0-3): CTest gate on the install route - run the unit test
rem suite BEFORE packaging/install so a red test blocks the shipped installer.
rem Installer mode skips the general build pass (#1764), so build the test exes
rem explicitly via the fcc_tests umbrella target first, then ctest. Tests are
rem pure-CPU and independent of fcc.exe (each links only its own TUs), so this
rem runs safely before the installer target build. ASCII-only block (#1656).
if "%BUILD_INSTALLER%"=="1" (
    echo === CTest gate - unit tests before packaging ===
    cmake --build . --config %BUILD_CONFIG% --target fcc_tests -- /nologo /m /nr:false /p:IgnoreWarnIntDirSharingDetected=true
    if errorlevel 1 (
        echo ERROR: test build failed
        popd
        exit /b 1
    )
    ctest --test-dir . -C %BUILD_CONFIG% --output-on-failure
    if errorlevel 1 (
        echo ERROR: ctest failed - install aborted before packaging
        popd
        exit /b 1
    )
    echo OK: ctest all green
)

rem #2523 (owner order: every distributed exe must be signed): when an
rem installer build (EXE or MSIX) has no real cert configured
rem (FCC_TS_VAULT/FCC_SIGN_PFX/FCC_SIGN_SHA1 all empty), create a local dev
rem cert CN=fcc up front and use it as the single signing cert for this
rem build - payload presign / inner e entries / setup EXE / MSIX package all
rem signed. #2627: extended from the msix route to the DEFAULT EXE route, so
rem a bare install.bat / build.bat install also emits fully signed artifacts
rem instead of unsigned WARNING skips.
rem NOTE: the assignment below must be a standalone line - inside a paren
rem block, %var% expands to the stale value (empty) from block parse time.
set "SIGN_DEV_PRE=0"
if "%BUILD_INSTALLER%"=="1" if not defined FCC_TS_VAULT if not defined FCC_SIGN_PFX if not defined FCC_SIGN_SHA1 set "SIGN_DEV_PRE=1"
if "%SIGN_DEV_PRE%"=="1" call :sign_devcert
if "%SIGN_DEV_PRE%"=="1" if errorlevel 1 (
    echo ERROR: signing dev certificate setup failed
    popd
    exit /b 1
)
if "%SIGN_DEV_PRE%"=="1" set "FCC_SIGN_SHA1=%MSIX_DEV_SHA1%"
if "%SIGN_DEV_PRE%"=="1" echo Signing mode: local dev cert CN=fcc ^(no production cert configured - dev fallback, #2627^)

if "%BUILD_INSTALLER%"=="1" (
    echo.
    echo === Clean old installer artifacts ===
    rem #2523 (owner order): keep exactly one setup EXE and one MSIX in the
    rem build dir - stale artifacts are wiped before every installer build.
    del /q fcc-setup-*-x64.exe 2>nul
    del /q fcc-setup-*-x64.exe.manifest 2>nul
    del /q fcc_uninstaller.exe.manifest 2>nul
    del /q fcc-*-x64.msix 2>nul
    rem Leftover = target exe held by a running installer or AV scan;
    rem fcc.exe --installer retries briefly, then fails with a Win32 error code.
    if exist fcc-setup-*-x64.exe echo WARNING: old setup EXE still locked - running installer or AV scan holds it
    if exist fcc-*-x64.msix echo WARNING: old MSIX still locked
    echo OK: old setup EXE, manifest and MSIX cleaned
    echo.
    echo === Build installer EXE - single pass, includes any stale targets ===
    rem #2495 originally switched to GBK(936) for MSVC output; #2612 removed
    rem ALL chcp switching - it clears the screen and wipes scrollback history
    rem (Chinese system OEM console page is already 936 = MSVC output is fine).
    rem /nr:false: no MSBuild node reuse (see comment above).
    cmake --build . --config %BUILD_CONFIG% --target installer -- /nologo /m /nr:false /p:IgnoreWarnIntDirSharingDetected=true
    if errorlevel 1 (
        echo ERROR: installer build failed
        popd
        exit /b 1
    )
    echo OK: installer EXE generated
    rem #2362/#2627: Authenticode-sign the setup EXE (a cert is always present
    rem for installer builds: production cert env or the dev-cert fallback)
    for %%F in (fcc-setup-*-x64.exe) do call :sign_step "%%~fF"
    if errorlevel 1 exit /b 1
    dir /b fcc-setup-*-x64.exe 2>nul
    rem #8849/#9662: FanSeeSee.map ships compressed inside the installer
    rem (.lz, LZMS ~8% of raw) and is decompressed at install time;
    rem the build-tree copy stays reachable for offline symbolization too.
    if exist "Release\FanSeeSee.map" (
        echo MAP OK - %CD%\Release\FanSeeSee.map
    ) else (
        echo WARNING: FanSeeSee.map missing - crash reports cannot be symbolized
    )
    rem #2523: wrap the signed setup EXE in an official MSIX package
    if "%BUILD_MSIX%"=="1" (
        echo.
        echo === MSIX package - official makeappx ===
        call :msix_pack
        if errorlevel 1 (
            popd
            exit /b 1
        )
    )
    if not "%BUILD_SILENT_INSTALL%"=="1" (
        echo Installer EXE built - NOT installed. Run install.bat to silently install.
        if "%BUILD_MSIX%"=="1" echo MSIX package built - NOT deployed. Run install.bat msix to deploy and launch the wizard.
        popd
        exit /b 0
    )
    rem #2523: MSIX mode replaces the setup /S install - deploy the package,
    rem then the packaged setup wizard performs the REAL install (GUI). No
    rem prewarm here: the wizard installs and prewarms by itself.
    if "%BUILD_MSIX%"=="1" (
        echo.
        echo === Deploy MSIX + launch installer wizard ===
        call :msix_install
        if errorlevel 1 (
            popd
            exit /b 1
        )
        popd
        exit /b 0
    )
    echo.
    echo === Silent install ===
    rem #8288: batch scripts must NOT kill fcc.exe processes. The installer EXE
    rem itself (/S -> installThread -> killOldInDir) kills ONLY fcc.exe located
    rem in the install dir via full-path match (#7794) - never blanket-kill
    rem other worktree/test instances.
    call :silent_install
    if errorlevel 1 (
        popd
        exit /b 1
    )
    echo OK: installed to %LOCALAPPDATA%\FanSeeSee
    rem #1939: install-phase cache prewarm - see :install_prewarm below.
    rem NOTE: keep this block ASCII-only without parens - multibyte UTF-8
    rem comments with parens break cmd block parsing under the ANSI code
    rem page, see #1656.
    call :install_prewarm
    popd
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
:install_prewarm
rem #1939/#2203: install-phase cache prewarm for the install dir - full pass:
rem DXBC bins + driver JIT on a windowless device + lua inject convergence +
rem atlas/mesh/perlin data caches.
rem #2424: CONDITIONAL - the installer /S gen now (a) retries incrementally
rem up to 3x with done-line completeness verification (#2235) and (b) keeps
rem the content-addressed shader cache across upgrades, so a second pass
rem after a SUCCESSFUL installer gen is pure duplicate work. The installer
rem writes %TEMP%\fcc_installer\last_gen_ok (1=complete); only interrupted
rem installs (stamp 0/missing) take this fallback pass.
if not exist "%LOCALAPPDATA%\FanSeeSee\FanSeeSee.exe" goto :install_prewarm_done
set "GEN_OK="
set "GEN_VER="
if exist "%TEMP%\fcc_installer\last_gen_ok" (
    for /f "usebackq tokens=1,2" %%a in ("%TEMP%\fcc_installer\last_gen_ok") do (
        set "GEN_OK=%%a"
        set "GEN_VER=%%b"
    )
)
rem (#2579) stamp must match THIS setup EXE version: a bare legacy "1" stamp
rem (or an old-version one) silently skipped prewarm on upgrades = new-version
rem shaders (e.g. fresh inject variants) never precompiled here, the whole cold
rem compile then lands in the install wizard (measured 114s stall) and first run.
set "SETUP_VER="
if defined SETUP_EXE for %%F in ("%SETUP_EXE%") do for /f "tokens=2 delims=-" %%v in ("%%~nF") do set "SETUP_VER=%%v"
if not "%GEN_OK%"=="1" goto :install_prewarm_run
if not defined SETUP_VER (
    echo OK: installer gen completed cache - skipping duplicate prewarm pass
    goto :install_prewarm_done
)
if "%GEN_VER%"=="%SETUP_VER%" (
    echo OK: installer gen %GEN_VER% completed cache - skipping duplicate prewarm pass
    goto :install_prewarm_done
)
:install_prewarm_run
echo === Install-phase cache prewarm (gen stamp %GEN_OK% ver=%GEN_VER%, setup ver=%SETUP_VER% - version changed) ===
rem #2210: the installer /S finalization (installThread step 3 also runs gen)
rem can race this gen on the shader_cache single-instance lock and exit
rem non-zero = spurious WARNING; the lock window is the few seconds of
rem installer finalization, covered by backoff retries (1s+3s+6s); if the
rem user is running the installed FanSeeSee.exe the lock is held forever, so
rem tolerate the final failure (runtime compiles on demand, #1708 design;
rem NOTE, not a WARNING).
"%LOCALAPPDATA%\FanSeeSee\FanSeeSee.exe" --gen-shader-cache "%LOCALAPPDATA%\FanSeeSee\.cache\shader_cache"
if errorlevel 1 (
    ping -n 2 127.0.0.1 >nul
    "%LOCALAPPDATA%\FanSeeSee\FanSeeSee.exe" --gen-shader-cache "%LOCALAPPDATA%\FanSeeSee\.cache\shader_cache"
    if errorlevel 1 (
        ping -n 4 127.0.0.1 >nul
        "%LOCALAPPDATA%\FanSeeSee\FanSeeSee.exe" --gen-shader-cache "%LOCALAPPDATA%\FanSeeSee\.cache\shader_cache"
        if errorlevel 1 (
            echo NOTE: install-phase gen skipped - cache locked, runtime compiles on demand
            goto :install_prewarm_done
        )
    )
)
echo OK: install cache prewarmed
:install_prewarm_done
exit /b 0

:msix_pack
rem #2523: wrap the freshly signed setup EXE in an official MSIX package.
rem The manifest Identity Publisher MUST equal the signing certificate
rem subject or Add-AppxPackage rejects the package. Detection order:
rem   1. FCC_MSIX_PUBLISHER env - explicit override
rem   2. Authenticode subject of the signed setup EXE (prod TS/PFX/SHA1 path)
rem   3. local self-signed dev cert CN=fcc (created+trusted by :sign_devcert)
set "MSIX_PUB="
if defined FCC_MSIX_PUBLISHER (
    if not defined FCC_TS_VAULT if not defined FCC_SIGN_PFX if not defined FCC_SIGN_SHA1 (
        echo ERROR: FCC_MSIX_PUBLISHER is set but no signing cert is configured - set FCC_SIGN_PFX / FCC_SIGN_SHA1 / FCC_TS_VAULT or unset FCC_MSIX_PUBLISHER
        exit /b 1
    )
    set "MSIX_PUB=%FCC_MSIX_PUBLISHER%"
)
if not defined MSIX_PUB (
    rem powershell.exe is the only built-in way to read a signature subject.
    rem Keep the for/set OUTSIDE the reading block: percent expansion happens
    rem when the block is parsed, so the value must exist before entry.
    set "MSIX_SIGNED_EXE="
    for %%F in (fcc-setup-*-x64.exe) do set "MSIX_SIGNED_EXE=%%~fF"
)
if not defined MSIX_PUB if defined MSIX_SIGNED_EXE (
    for /f "usebackq delims=" %%s in (`powershell -NoProfile -Command "(Get-AuthenticodeSignature '%MSIX_SIGNED_EXE%').SignerCertificate.Subject" 2^>nul`) do set "MSIX_PUB=%%s"
)
set "MSIX_DEV_MODE=0"
if not defined MSIX_PUB (
    rem prod cert configured but its subject was unreadable: refuse a silent
    rem dev-cert fallback - a publisher mismatch would break Add-AppxPackage
    if defined FCC_TS_VAULT echo ERROR: could not read the Trusted Signing subject from the signed setup EXE - set FCC_MSIX_PUBLISHER explicitly
    if defined FCC_SIGN_PFX echo ERROR: could not read the PFX signing subject from the signed setup EXE - set FCC_MSIX_PUBLISHER explicitly
    if defined FCC_SIGN_SHA1 echo ERROR: could not read the cert-store subject from the signed setup EXE - set FCC_MSIX_PUBLISHER explicitly
    if defined FCC_TS_VAULT exit /b 1
    if defined FCC_SIGN_PFX exit /b 1
    if defined FCC_SIGN_SHA1 exit /b 1
    set "MSIX_DEV_MODE=1"
    call :sign_devcert
    if errorlevel 1 exit /b 1
    set "MSIX_PUB=CN=fcc"
)
echo MSIX publisher: "%MSIX_PUB%"
python ..\scripts\make_msix.py --out . --publisher "%MSIX_PUB%"
if errorlevel 1 (
    echo ERROR: make_msix.py failed
    exit /b 1
)
rem an MSIX must be signed to be deployable - same signing machinery as the EXE
set "MSIX_FILE="
for %%F in (fcc-*-x64.msix) do set "MSIX_FILE=%%~fF"
if not defined MSIX_FILE (
    echo ERROR: fcc-*-x64.msix was not generated
    exit /b 1
)
rem goto-flow instead of one paren block: the dev branch sets/restores env
rem vars that must expand AFTER the call, percent expansion inside a single
rem block would snapshot stale values
if not "%MSIX_DEV_MODE%"=="1" goto :msix_pack_prodsign
set "MSIX_SAVE_SHA1=%FCC_SIGN_SHA1%"
set "FCC_SIGN_SHA1=%MSIX_DEV_SHA1%"
call :sign_step "%MSIX_FILE%"
if defined MSIX_SAVE_SHA1 (set "FCC_SIGN_SHA1=%MSIX_SAVE_SHA1%") else (set "FCC_SIGN_SHA1=")
if errorlevel 1 exit /b 1
goto :msix_pack_signed
:msix_pack_prodsign
call :sign_step "%MSIX_FILE%"
if errorlevel 1 exit /b 1
:msix_pack_signed
dir /b fcc-*-x64.msix 2>nul
echo OK: MSIX package generated
exit /b 0

:sign_devcert
rem #2523/#2627: ensure a local self-signed code-signing cert CN=fcc for dev
rem full-sign fallback (EXE installer default route and MSIX): created once
rem (3 years) in CurrentUser\My, then trusted via the TrustedPeople store
rem (machine store first, user store fallback without admin). Add-AppxPackage
rem requires the signer to be trusted; EXE signing only needs the private key.
set "MSIX_DEV_SHA1="
rem NOTE: no pipe chars in the powershell command - a caret-escaped ^| inside
rem a for /f backquote is NOT unescaped by cmd and breaks the pipeline.
for /f "usebackq delims=" %%t in (`powershell -NoProfile -Command "$best = $null; foreach ($x in Get-ChildItem Cert:\CurrentUser\My -CodeSigningCert) { if ($x.Subject -eq 'CN=fcc' -and $x.NotAfter -gt (Get-Date) -and (-not $best -or $x.NotAfter -gt $best.NotAfter)) { $best = $x } }; if ($best) { $best.Thumbprint }" 2^>nul`) do set "MSIX_DEV_SHA1=%%t"
if not defined MSIX_DEV_SHA1 (
    echo Creating self-signed MSIX dev certificate CN=fcc ...
    for /f "usebackq delims=" %%t in (`powershell -NoProfile -Command "$c = New-SelfSignedCertificate -Type Custom -Subject 'CN=fcc' -KeyUsage DigitalSignature -KeyAlgorithm RSA -KeyLength 2048 -NotAfter (Get-Date).AddYears(3) -CertStoreLocation 'Cert:\CurrentUser\My' -FriendlyName 'fcc MSIX dev signing' -TextExtension @('2.5.29.37={text}1.3.6.1.5.5.7.3.3','2.5.29.19={text}'); if ($c) { $c.Thumbprint }" 2^>nul`) do set "MSIX_DEV_SHA1=%%t"
)
if not defined MSIX_DEV_SHA1 (
    echo ERROR: self-signed dev certificate unavailable - powershell New-SelfSignedCertificate failed
    exit /b 1
)
set "MSIX_DEV_CER=%TEMP%\fcc_msix_dev.cer"
powershell -NoProfile -Command "Export-Certificate -Cert 'Cert:\CurrentUser\My\%MSIX_DEV_SHA1%' -FilePath '%MSIX_DEV_CER%'" >nul 2>nul
if not exist "%MSIX_DEV_CER%" (
    echo ERROR: failed to export the dev certificate
    exit /b 1
)
certutil -f -addstore TrustedPeople "%MSIX_DEV_CER%" >nul 2>&1
if errorlevel 1 (
    certutil -f -user -addstore TrustedPeople "%MSIX_DEV_CER%" >nul 2>&1
    if errorlevel 1 (
        echo ERROR: failed to trust the dev certificate in TrustedPeople
        exit /b 1
    )
)
echo OK: MSIX dev cert ready (sha1 %MSIX_DEV_SHA1%)
exit /b 0

:msix_install
rem #2523: deploy the MSIX (Add-AppxPackage - the only built-in MSIX
rem installer) and launch the packaged setup wizard. The wizard performs the
rem REAL install (GUI: directory choice, file copy, ARP registration) - the
rem MSIX itself only delivers the installer. -ForceApplicationShutdown only
rem stops a previously activated instance of THIS package, nothing else.
set "MSIX_FILE="
for %%F in (fcc-*-x64.msix) do set "MSIX_FILE=%%~fF"
if not defined MSIX_FILE (
    echo ERROR: fcc-*-x64.msix not found
    exit /b 1
)
echo Deploying "%MSIX_FILE%" ...
rem #2576: a rebuild always changes the MSIX content (fresh signature
rem timestamps), and same identity + same version + different content is
rem hard-blocked by AppX with 0x80073CFB. Pre-drop the installed package
rem when its version matches the new one; keep the drop-and-retry fallback
rem for any other Add failure. PowerShell non-terminating errors (what
rem Add-AppxPackage raises on deployment failure) still exit 0, so every
rem call forwards its real outcome via "exit [int](-not $?)".
set "MSIX_NEWVER="
for %%F in ("%MSIX_FILE%") do for /f "tokens=2 delims=-" %%v in ("%%~nF") do set "MSIX_NEWVER=%%v"
set "OLD_VER="
for /f "usebackq delims=" %%v in (`powershell -NoProfile -Command "(Get-AppxPackage fcc -ErrorAction SilentlyContinue).Version" 2^>nul`) do set "OLD_VER=%%v"
if defined OLD_VER if defined MSIX_NEWVER (
    echo %OLD_VER% | findstr /b /c:"%MSIX_NEWVER%." >nul && (
        echo NOTE: fcc %OLD_VER% already installed - dropping it first to avoid the same-version 0x80073CFB block
        powershell -NoProfile -Command "Get-AppxPackage fcc | Remove-AppxPackage; exit [int](-not $?)"
        if errorlevel 1 (
            rem retry once - a wizard app shutting down can hold the package briefly
            ping -n 3 127.0.0.1 >nul
            powershell -NoProfile -Command "Get-AppxPackage fcc | Remove-AppxPackage; exit [int](-not $?)"
            if errorlevel 1 (
                echo ERROR: Remove-AppxPackage failed - close any running fcc installer wizard, then retry
                exit /b 1
            )
        )
    )
)
powershell -NoProfile -ExecutionPolicy Bypass -Command "Add-AppxPackage -Path '%MSIX_FILE%' -ForceApplicationShutdown -ForceUpdateFromAnyVersion; exit [int](-not $?)"
if errorlevel 1 (
    rem fallback: whatever blocked the add (0x80073CFB included), drop and retry
    echo NOTE: Add-AppxPackage failed - removing the installed package and retrying ...
    powershell -NoProfile -Command "Get-AppxPackage fcc | Remove-AppxPackage; exit [int](-not $?)"
    powershell -NoProfile -ExecutionPolicy Bypass -Command "Add-AppxPackage -Path '%MSIX_FILE%' -ForceApplicationShutdown; exit [int](-not $?)"
    if errorlevel 1 (
        echo ERROR: Add-AppxPackage failed - untrusted signature or publisher mismatch
        exit /b 1
    )
)
set "MSIX_PFN="
for /f "usebackq delims=" %%p in (`powershell -NoProfile -Command "(Get-AppxPackage fcc).PackageFamilyName" 2^>nul`) do set "MSIX_PFN=%%p"
rem (#2579/#12080) install.bat msix must install SILENTLY after the build:
rem launching the GUI wizard left it sitting on the license page waiting for
rem clicks. The MSIX only delivers the installer - run the packaged
rem fcc-setup.exe with /S directly from the package install location instead.
set "MSIX_INSTALLLOC="
for /f "usebackq delims=" %%p in (`powershell -NoProfile -Command "(Get-AppxPackage fcc).InstallLocation" 2^>nul`) do set "MSIX_INSTALLLOC=%%p"
if defined MSIX_INSTALLLOC if exist "%MSIX_INSTALLLOC%\fcc-setup.exe" (
    echo Silent-installing via "%MSIX_INSTALLLOC%\fcc-setup.exe" /S ...
    start "" /wait "%MSIX_INSTALLLOC%\fcc-setup.exe" /S
    if errorlevel 1 goto msix_silent_failed
    echo OK: MSIX deployed and silently installed to LOCALAPPDATA\FanSeeSee
    exit /b 0
)
if defined MSIX_PFN (
    echo Launching installer wizard - shell:AppsFolder\%MSIX_PFN%!fcc ...
    start "" "shell:AppsFolder\%MSIX_PFN%!fcc"
    echo OK: MSIX deployed and wizard launched - finish the install in the wizard UI.
) else (
    echo OK: MSIX deployed - launch the installer from the Start menu entry "fcc".
)
exit /b 0

:msix_silent_failed
rem (#2592) real rc: %errorlevel% inside the parenthesized block above expanded
rem at parse time and printed a stale 0; after goto the line parses fresh. The
rem install MUST actually happen - a silent failure has to fail install.bat too.
echo WARNING: silent install failed rc=%errorlevel% - launch the wizard manually from the Start menu "fcc"
exit /b %errorlevel%

:after_silent_install

rem #1764: the explicit "Ensure local shader cache" step was removed - it is
rem now covered incrementally by the fcc_runtime_cache ALL target inside the
rem build (runs only when FanSeeSee.exe or res/shaders change, see CMakeLists.txt).
echo.
if exist "%BUILD_CONFIG%\FanSeeSee.exe" (
    echo BUILD OK - %CD%\%BUILD_CONFIG%\FanSeeSee.exe [%BUILD_CONFIG%]
    rem #8849: Release must emit FanSeeSee.map next to FanSeeSee.exe - linker /MAP is set
    rem for Release in CMakeLists.txt (#1637); crash reports (crashrep) and
    rem scripts/crash_to_callstack.py symbolize stack RVAs through this map.
    rem #9662: install packs it compressed (.lz) + decompresses on
    rem install - installed copies can symbolize their own crash reports.
    if /I "%BUILD_CONFIG%"=="Release" (
        if exist "%BUILD_CONFIG%\FanSeeSee.map" (
            echo MAP OK - %CD%\%BUILD_CONFIG%\FanSeeSee.map
        ) else (
            echo WARNING: FanSeeSee.map missing - crash reports cannot be symbolized
        )
    )
) else (
    echo BUILD FAILED
    popd
    exit /b 1
)
popd
exit /b 0

:submodule_ensure
rem %1 = submodule path, %2 = sentinel file proving a checked-out worktree
if exist "%~1\%~2" exit /b 0
echo WARNING: %~1 worktree incomplete (missing %~2), repairing...
if exist "%~1\.git" (
    rem cloned but never checked out: resync index/worktree to HEAD, then
    rem force-checkout the SHA recorded in the superproject index
    git -C "%~1" reset --hard
    git submodule update --init --force "%~1"
) else (
    rem not cloned at all: plain init clones and checks out
    git submodule update --init "%~1"
)
if exist "%~1\%~2" (
    echo OK: %~1 repaired
    exit /b 0
)
echo ERROR: %~1 repair failed - see git messages above.
echo        Manual fix: rmdir /s /q %~1 and rmdir /s /q .git\modules\%~1, then re-run.
exit /b 1

rem === #2362: optional Authenticode signing ===============================
rem Sign the final setup EXE (arg1 = file, resolved by caller). Two tested
rem paths: (A) signtool + FCC_SIGN_PFX (+FCC_SIGN_PWD) / FCC_SIGN_SHA1;
rem (B) Azure Trusted Signing via Sign CLI (personal-developer friendly):
rem FCC_TS_VAULT=https://<account>.<region>.attest.myshn.net + FCC_TS_CERT=
rem <profile>. Override TSA with FCC_TS_TSA_URL / FCC_SIGN_TSA_URL. Verified:
rem signtool+TSA(digicert) reachable from epyc; attest.myshn.net is NOT (sign
rem B from a network that reaches it, or behind proxy). No cert: WARNING skip.
rem Keep blocks ASCII-only, no parens inside rem/echo lines (see #1656).
rem #2523: the implementation moved to scripts\sign_file.bat (shared with
rem pack_installer.bat, which pre-signs every payload executable before
rem packing - owner rule: all shipped executables carry signatures).
:sign_step
call "%~dp0scripts\sign_file.bat" "%~1"
exit /b %errorlevel%

