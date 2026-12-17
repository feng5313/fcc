@echo off
rem #2523: installer pack pipeline (called by the CMake "installer" target).
rem  1. Pre-sign every distributable in the staging layout - files enter the
rem     payload ZIP as-is, so signing BEFORE packing gives each extracted
rem     exe/dll a valid Authenticode signature (owner rule: every shipped
rem     executable is signed; SmartScreen shows "unknown publisher" for
rem     unsigned payloads).
rem  2. FCC_SIGN_INNER_CMD hook: FanSeeSee.exe --installer signs the base exe image
rem     (ZIP entry "e") right before embedding - after the hook the image is
rem     never modified again except by the trailer append, which happens on
rem     the INSTALLED copy only, so the "e" entry itself carries a valid
rem     signature.
rem  3. Generate the self-contained setup EXE.
rem Usage: pack_installer.bat <staging_dir> <output_exe>
setlocal
set "STAGING=%~1"
set "OUT=%~2"
set "SF=%~dp0sign_file.bat"
if "%STAGING%"=="" (
    echo ERROR: pack_installer.bat requires staging and output args
    endlocal & exit /b 1
)
if "%OUT%"=="" (
    echo ERROR: pack_installer.bat requires staging and output args
    endlocal & exit /b 1
)
if not exist "%STAGING%\FanSeeSee.exe" (
    echo ERROR: staging FanSeeSee.exe not found: %STAGING%
    endlocal & exit /b 1
)

echo === Pre-signing installer payload ===
rem (#3494) Main exe = FanSeeSee.exe (was fcc.exe), cli proxy = fcc.exe (was fcc_cli.exe)
call :sign_one "%STAGING%\fcc.exe" || (endlocal & exit /b 1)
call :sign_one "%STAGING%\FccThumb.dll" || (endlocal & exit /b 1)
call :sign_one "%STAGING%\uninstall.exe" || (endlocal & exit /b 1)
for %%D in ("%STAGING%\plugins\*.dll") do (
    call :sign_one "%%~fD" || (endlocal & exit /b 1)
)

echo === Generating self-contained installer: %OUT% ===
rem (#2552) Skip inner sign hook when no signing credential exists: the hook
rem round-trips the base exe through %TEMP% for nothing without a cert (script
rem leaves it unsigned, exit 0), and "process drops exe into %TEMP%" is the
rem classic Defender ML false-positive pattern (Trojan:Win32/Bearfoos.B!ml
rem quarantined fcc_sign_inner.exe 100% of the time, packing always failed).
rem With a cert configured the full signing flow stays unchanged.
if defined FCC_TS_VAULT    goto :inner_sign
if defined FCC_SIGN_PFX    goto :inner_sign
if defined FCC_SIGN_SHA1   goto :inner_sign
echo NOTE: no signing cert - skipping inner sign hook (no temp round-trip)
goto :after_inner_sign
:inner_sign
set "FCC_SIGN_INNER_CMD=%SF%"
:after_inner_sign
"%STAGING%\FanSeeSee.exe" --installer "%OUT%"
set "RC=%errorlevel%"
set "FCC_SIGN_INNER_CMD="
if not "%RC%"=="0" (
    echo ERROR: FanSeeSee.exe --installer failed with %RC%
    endlocal & exit /b %RC%
)
endlocal & exit /b 0

:sign_one
if not exist "%~1" exit /b 0
call "%SF%" "%~1"
exit /b %errorlevel%
