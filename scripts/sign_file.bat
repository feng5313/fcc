@echo off
rem #2523: Authenticode-sign one file (shared by build.bat :sign_step, the
rem MSIX pack step and the installer payload pre-sign via pack_installer).
rem Idempotent: skips files whose signature already verifies as Valid
rem (override with FCC_SIGN_FORCE=1). No cert configured = WARNING skip.
rem Usage: call scripts\sign_file.bat <file>
setlocal
set "SIGN_TARGET=%~1"
if "%SIGN_TARGET%"=="" (
    echo ERROR: sign_file.bat requires a file argument
    endlocal & exit /b 1
)
if not exist "%SIGN_TARGET%" (
    echo ERROR: sign target not found: %SIGN_TARGET%
    endlocal & exit /b 1
)
if not "%FCC_SIGN_FORCE%"=="1" (
    rem already-valid signature: skip (avoids redundant timestamp requests)
    powershell -NoProfile -Command "exit [int]((Get-AuthenticodeSignature '%SIGN_TARGET%').Status -ne 'Valid')" >nul 2>nul
    if not errorlevel 1 (
        echo OK: already signed, skipping: %SIGN_TARGET%
        endlocal & exit /b 0
    )
)
if defined FCC_TS_VAULT (
    where sign >nul 2>nul
    if errorlevel 1 (
        echo ERROR: Sign CLI not found - dotnet tool install --global sign --prerelease
        endlocal & exit /b 1
    )
    if not defined FCC_TS_CERT (
        echo ERROR: FCC_TS_CERT not set
        endlocal & exit /b 1
    )
    if not defined FCC_TS_TSA_URL set "FCC_TS_TSA_URL=http://timestamp.acf.microsoft.com"
    echo === Trusted Signing: %SIGN_TARGET% ===
    if defined FCC_TS_NAME (sign code azure-key-vault "%SIGN_TARGET%" -kvu "%FCC_TS_VAULT%" -kvc "%FCC_TS_CERT%" -an "%FCC_TS_NAME%" -fd sha256 -t "%FCC_TS_TSA_URL%") else (sign code azure-key-vault "%SIGN_TARGET%" -kvu "%FCC_TS_VAULT%" -kvc "%FCC_TS_CERT%" -fd sha256 -t "%FCC_TS_TSA_URL%")
    if errorlevel 1 (
        echo ERROR: Sign CLI failed on %SIGN_TARGET%
        endlocal & exit /b 1
    )
    echo OK: signed %SIGN_TARGET%
    endlocal & exit /b 0
)
if not defined FCC_SIGN_PFX (
    if not defined FCC_SIGN_SHA1 (
        echo WARNING: no signing cert - FCC_TS_VAULT / FCC_SIGN_PFX / FCC_SIGN_SHA1 not set, leaving %SIGN_TARGET% unsigned
        endlocal & exit /b 0
    )
)
if defined FCC_SIGN_PFX if not exist "%FCC_SIGN_PFX%" (
    echo ERROR: signing cert not found: %FCC_SIGN_PFX%
    endlocal & exit /b 1
)
set "SIGNTOOL="
for %%d in ("C:\Program Files (x86)\Windows Kits\10\bin" "C:\Program Files\Windows Kits\10\bin") do (
    if exist "%%~fd\x64\signtool.exe" set "SIGNTOOL=%%~fd\x64\signtool.exe"
)
if not defined SIGNTOOL (
    where signtool >nul 2>nul
    if errorlevel 1 (
        echo ERROR: signtool.exe not found - install Windows SDK 10
        endlocal & exit /b 1
    )
    set "SIGNTOOL=signtool.exe"
)
set "SIGN_ARGS=/fd SHA256 /tr http://timestamp.digicert.com /td SHA256"
if defined FCC_SIGN_PFX (
    set "SIGN_ARGS=/fd SHA256 /f "%FCC_SIGN_PFX%" /tr http://timestamp.digicert.com /td SHA256"
    if defined FCC_SIGN_PWD set "SIGN_ARGS=/fd SHA256 /f "%FCC_SIGN_PFX%" /p "%FCC_SIGN_PWD%" /tr http://timestamp.digicert.com /td SHA256"
) else (
    set "SIGN_ARGS=/fd SHA256 /sha1 %FCC_SIGN_SHA1% /tr http://timestamp.digicert.com /td SHA256"
)
echo === Authenticode sign: %SIGN_TARGET% ===
"%SIGNTOOL%" sign %SIGN_ARGS% "%SIGN_TARGET%"
if errorlevel 1 (
    echo ERROR: signtool failed on %SIGN_TARGET%
    endlocal & exit /b 1
)
echo OK: signed %SIGN_TARGET%
endlocal & exit /b 0
