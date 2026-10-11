@echo off
rem ============================================================
rem fetch_nasm.bat - ensure an assembler (nasm or yasm) for libaom
rem aom_configure.cmake find_program()s yasm/nasm via PATH and via
rem $ENV{YASM_PATH}/$ENV{NASM_PATH} (search dirs). We download a
rem pinned, SHA256-verified archive, extract the exe into
rem build_tools\ and export NASM_PATH/YASM_PATH so aom finds it.
rem No global PATH pollution, no registry, no admin (winget is only
rem a fallback hint). Idempotent: already-on-PATH or already-extracted
rem => skip download.
rem Dual tool, dual source: nasm (official nasm.us direct; the nasm
rem GitHub repo has no release assets so no mirror) then yasm (GitHub
rem asset via gh-proxy, direct fallback). Either one is enough.
rem ASCII-only + CRLF: cmd.exe misparses UTF-8 comments in .bat (#1656).
rem ============================================================
setlocal
cd /d "%~dp0.."
set "ROOT=%CD%"

rem pin system tools by absolute path: build.bat prepends Git's usr\bin to PATH
rem for perl, and Git ships a GNU tar WITHOUT zip support there - a bare "tar"
rem or "curl" could resolve to Git's copies under PATH manipulation.
set "SYSCURL=%SystemRoot%\System32\curl.exe"
set "SYSTAR=%SystemRoot%\System32\tar.exe"

set "TOOLS=build_tools"
set "DL=%TOOLS%\_dl"

rem Pinned versions + SHA256 (verified 2026-10, see task #6)
set "NASM_VER=2.16.03"
set "NASM_SHA=3ee4782247bcb874378d02f7eab4e294a84d3d15f3f6ee2de2f47a46aa7226e6"
set "NASM_URL1=https://www.nasm.us/pub/nasm/releasebuilds/%NASM_VER%/win64/nasm-%NASM_VER%-win64.zip"
set "YASM_VER=1.3.0"
set "YASM_SHA=6d991ca77e3827aade0091c87c89cb4c9fa6ad097afcea95ea736482bae707e2"
set "YASM_URL1=https://gh-proxy.com/https://github.com/yasm/yasm/releases/download/v%YASM_VER%/vsyasm-%YASM_VER%-win64.zip"
set "YASM_URL2=https://github.com/yasm/yasm/releases/download/v%YASM_VER%/vsyasm-%YASM_VER%-win64.zip"
rem Single-source override (mirror for restricted networks), fetch_libmpv style
if defined FCC_NASM_URL (
    set "NASM_URL1=%FCC_NASM_URL%"
)
if defined FCC_YASM_URL (
    set "YASM_URL1=%FCC_YASM_URL%"
    set "YASM_URL2="
)

rem Idempotent: an assembler already on PATH => nothing to do
where nasm >nul 2>nul
if not errorlevel 1 (
    echo OK: nasm already on PATH - skip fetch
    goto :done
)
where yasm >nul 2>nul
if not errorlevel 1 (
    echo OK: yasm already on PATH - skip fetch
    goto :done
)

rem === nasm: use cached copy, else download+verify+extract ===
if exist "%TOOLS%\nasm\nasm.exe" (
    echo OK: nasm already fetched - %TOOLS%\nasm\nasm.exe
    goto :export_nasm
)
rem nasm zip extracts to nasm-<ver>\ (LICENSE/nasm.exe/ndisasm.exe)
call :fetch "%NASM_SHA%" "%NASM_URL1%" "" "%DL%\nasm"
if errorlevel 1 goto :try_yasm
if not exist "%DL%\nasm\nasm-%NASM_VER%\nasm.exe" (
    echo WARNING: nasm archive layout unexpected, no nasm.exe
    goto :try_yasm
)
if not exist "%TOOLS%\nasm" mkdir "%TOOLS%\nasm"
copy /y "%DL%\nasm\nasm-%NASM_VER%\nasm.exe"    "%TOOLS%\nasm\" >nul
copy /y "%DL%\nasm\nasm-%NASM_VER%\ndisasm.exe" "%TOOLS%\nasm\" >nul
if not exist "%TOOLS%\nasm\nasm.exe" (
    echo WARNING: nasm extracted but nasm.exe not found
    goto :try_yasm
)
goto :export_nasm

:try_yasm
rem === yasm: use cached copy, else download+verify+extract ===
rem GitHub yasm releases ship vsyasm-*-win64.zip (vsyasm.exe IS the yasm
rem command-line tool); aom find_program()s the name "yasm", so the exe is
rem installed as yasm.exe into build_tools\yasm.
if exist "%TOOLS%\yasm\yasm.exe" (
    echo OK: yasm already fetched - %TOOLS%\yasm\yasm.exe
    goto :export_yasm
)
rem yasm zip extracts flat (vsyasm.exe at archive root)
call :fetch "%YASM_SHA%" "%YASM_URL1%" "%YASM_URL2%" "%DL%\yasm"
if errorlevel 1 goto :fail
if not exist "%DL%\yasm\vsyasm.exe" (
    echo WARNING: yasm archive layout unexpected, no vsyasm.exe
    goto :fail
)
if not exist "%TOOLS%\yasm" mkdir "%TOOLS%\yasm"
copy /y "%DL%\yasm\vsyasm.exe" "%TOOLS%\yasm\yasm.exe" >nul
if not exist "%TOOLS%\yasm\yasm.exe" (
    echo WARNING: yasm extracted but vsyasm.exe not found
    goto :fail
)
goto :export_yasm

:export_nasm
rem export via endlocal so the caller (prebuild_aom.bat -> cmake) sees it
endlocal & set "NASM_PATH=%ROOT%\build_tools\nasm" & set "YASM_PATH="
goto :done

:export_yasm
endlocal & set "YASM_PATH=%ROOT%\build_tools\yasm" & set "NASM_PATH="
goto :done

:done
echo OK: assembler ready for libaom
exit /b 0

:fail
echo ERROR: no assembler available for libaom.
echo         Install one and re-run, e.g.:
echo           winget install NASM.NASM     ^(nasm, needs UAC^)
echo         or drop nasm.exe / vsyasm.exe on PATH.
echo         ^(or build without SIMD: -DAOM_TARGET_CPU=generic^)
exit /b 1

rem ============================================================
rem :fetch <sha256> <url1> <url2> <exdir> - download to %DL%, verify,
rem extract into <exdir>. Tries url2 if url1 fails; curl aborts a
rem stalled source (-y/-Y) and falls back. On success the extracted
rem tree is in <exdir>.
rem ============================================================
:fetch
setlocal
set "SHA=%~1"
set "U1=%~2"
set "U2=%~3"
set "EXD=%~4"
rem deterministic extract: start from an empty dir (avoids stale files)
if exist "%EXD%" rmdir /s /q "%EXD%"
mkdir "%EXD%"
if not exist "%DL%" mkdir "%DL%"
del /q "%DL%\dl.zip" 2>nul
del /q "%DL%\dl.zip.part" 2>nul
echo === Downloading %U1% ===
"%SYSCURL%" -L --fail -y 120 -Y 20480 -A fcc-fetch -o "%DL%\dl.zip.part" "%U1%"
if not errorlevel 1 goto fetch_got
if not defined U2 goto fetch_fail
del /q "%DL%\dl.zip.part" 2>nul
echo === Retrying: %U2% ===
"%SYSCURL%" -L --fail -y 120 -Y 20480 -A fcc-fetch -o "%DL%\dl.zip.part" "%U2%"
if not errorlevel 1 goto fetch_got
goto fetch_fail
:fetch_got
move /y "%DL%\dl.zip.part" "%DL%\dl.zip" >nul
rem SHA256 verify (strip certutil header/footer, keep only the hash line)
certutil -hashfile "%DL%\dl.zip" SHA256 | findstr /r /i "^[0-9a-f][0-9a-f][0-9a-f]" > "%DL%\sha.txt"
set /p GOTSHA=<"%DL%\sha.txt"
if /I not "%GOTSHA%"=="%SHA%" (
    echo ERROR: SHA256 mismatch: got %GOTSHA% want %SHA%
    goto fetch_fail
)
echo OK: SHA256 verified
"%SYSTAR%" -xf "%DL%\dl.zip" -C "%EXD%"
if errorlevel 1 goto fetch_fail
endlocal & exit /b 0
:fetch_fail
endlocal & exit /b 1
