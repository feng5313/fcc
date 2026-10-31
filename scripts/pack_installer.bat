@echo off
rem #2523: installer pack pipeline (called by the CMake "installer" target).
rem  1. Pre-sign every distributable in the staging layout - files enter the
rem     payload ZIP as-is, so signing BEFORE packing gives each extracted
rem     exe/dll a valid Authenticode signature (owner rule: every shipped
rem     executable is signed; SmartScreen shows "unknown publisher" for
rem     unsigned payloads).
rem  2. FCC_SIGN_INNER_CMD hook: fcc.exe --installer signs the base exe image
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
if not exist "%STAGING%\fcc.exe" (
    echo ERROR: staging fcc.exe not found: %STAGING%
    endlocal & exit /b 1
)

echo === Pre-signing installer payload ===
call :sign_one "%STAGING%\fcc_cli.exe" || (endlocal & exit /b 1)
call :sign_one "%STAGING%\FccThumb.dll" || (endlocal & exit /b 1)
call :sign_one "%STAGING%\uninstall.exe" || (endlocal & exit /b 1)
for %%D in ("%STAGING%\plugins\*.dll") do (
    call :sign_one "%%~fD" || (endlocal & exit /b 1)
)

echo === Generating self-contained installer: %OUT% ===
set "FCC_SIGN_INNER_CMD=%SF%"
"%STAGING%\fcc.exe" --installer "%OUT%"
set "RC=%errorlevel%"
set "FCC_SIGN_INNER_CMD="
if not "%RC%"=="0" (
    echo ERROR: fcc.exe --installer failed with %RC%
    endlocal & exit /b %RC%
)
endlocal & exit /b 0

:sign_one
if not exist "%~1" exit /b 0
call "%SF%" "%~1"
exit /b %errorlevel%
