@echo off
rem ============================================================
rem fetch_nasm.bat - ensure an assembler (yasm/nasm) for libaom.
rem #2495: auto-install missing dependency via winget (NASM.NASM),
rem installed onto the user PATH by winget itself - NEVER into any
rem project dir, never into C:\Strawberry, no registry hacks here.
rem Usage afterwards: bare name (yasm/nasm found via PATH).
rem Idempotent: an assembler already on PATH (and runnable) => skip.
rem ASCII-only + CRLF (#1656).
rem ============================================================
setlocal EnableExtensions
cd /d "%~dp0.."

rem === Already on PATH and runnable? => done (bare-name usage) ===
where yasm >nul 2>nul
if not errorlevel 1 (
    yasm --version >nul 2>nul
    if not errorlevel 1 (
        echo OK: yasm on PATH
        endlocal
        exit /b 0
    )
)
where nasm >nul 2>nul
if not errorlevel 1 (
    nasm -v >nul 2>nul
    if not errorlevel 1 (
        echo OK: nasm on PATH
        endlocal
        exit /b 0
    )
)

rem === Auto-install NASM via winget (official NASM.NASM package) ===
where winget >nul 2>nul
if errorlevel 1 (
    echo ERROR: winget not found and no yasm/nasm on PATH.
    echo        Install App Installer from Microsoft Store, or run:
    echo          winget install NASM.NASM
    endlocal
    exit /b 1
)
echo === Installing NASM via winget ^(NASM.NASM^) ===
winget install --id NASM.NASM -e --silent --accept-source-agreements --accept-package-agreements
if errorlevel 1 (
    echo ERROR: winget install NASM.NASM failed ^(exit %errorlevel%^)
    echo        Check UAC prompt / network, or install manually:
    echo          winget install NASM.NASM
    endlocal
    exit /b 1
)
echo OK: NASM installed via winget

rem winget installer updated PATH in registry, NOT in this cmd session:
rem locate nasm.exe in the well-known install roots and refresh PATH.
set "NASM_DIR="
for %%p in ("%ProgramFiles%\NASM" "%LOCALAPPDATA%\bin\NASM") do (
    if exist "%%~p\nasm.exe" set "NASM_DIR=%%~p"
)
if not defined NASM_DIR (
    for /f "usebackq tokens=*" %%i in (`where /r "%ProgramFiles%" nasm.exe 2^>nul`) do (
        for %%d in ("%%~dpi") do set "NASM_DIR=%%~fd"
    )
)
if defined NASM_DIR (
    echo === Adding NASM to PATH for this session: %NASM_DIR% ===
    endlocal & set "PATH=%NASM_DIR%;%PATH%"
    exit /b 0
)

echo WARNING: NASM installed but nasm.exe not located - new terminals will find it on PATH
endlocal
exit /b 0
