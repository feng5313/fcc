@echo off
rem #2523: Authenticode-sign one file (shared by build.bat :sign_step, the
rem MSIX pack step and the installer payload pre-sign via pack_installer).
rem Idempotent: skips files whose signature already verifies as Valid
rem (override with FCC_SIGN_FORCE=1). No cert configured = WARNING skip.
rem #2576: RFC3161 timestamp failover across several public TSA servers.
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
rem #2576: modern SDK layout is bin\<version>\x64\signtool.exe - the flat
rem bin\x64 layout died with the Windows 7 kits, so the old probes always
rem missed and the script silently depended on vcvars having prepended the
rem SDK to PATH. Scan version dirs (name-descending = newest first for the
rem uniform 10.0.<build> scheme) before the PATH fallback.
set "SIGNTOOL="
for %%d in ("C:\Program Files (x86)\Windows Kits\10\bin" "C:\Program Files\Windows Kits\10\bin") do (
    if exist "%%~fd\x64\signtool.exe" set "SIGNTOOL=%%~fd\x64\signtool.exe"
    if not defined SIGNTOOL for /f "delims=" %%v in ('dir /b /ad /o-n "%%~fd" 2^>nul') do (
        if not defined SIGNTOOL if exist "%%~fd\%%v\x64\signtool.exe" set "SIGNTOOL=%%~fd\%%v\x64\signtool.exe"
    )
)
if not defined SIGNTOOL (
    where signtool >nul 2>nul
    if errorlevel 1 (
        echo ERROR: signtool.exe not found - install Windows SDK 10
        endlocal & exit /b 1
    )
    set "SIGNTOOL=signtool.exe"
)
rem #2576: RFC3161 TSA failover - the hardcoded single TSA
rem (timestamp.digicert.com) is intermittently unreachable and one outage
rem aborted the whole installer build. Try a list of public TSAs until one
rem signs. FCC_SIGN_TSA_URL (comma-separated) is prepended to the defaults,
rem not a full replacement - the failover backstop must stay.
rem FCC_SIGN_TSA_OK (remembered across calls within the same packing
rem session, e.g. pack_installer pre-signing ~10 files) puts the last
rem working server first so only the first file pays the probe cost.
set "TSA_LIST=http://timestamp.digicert.com,http://timestamp.sectigo.com,http://timestamp.globalsign.com/tsa/r6advanced,http://timestamp.trustprovider.com"
if defined FCC_SIGN_TSA_URL set "TSA_LIST=%FCC_SIGN_TSA_URL%,%TSA_LIST%"
if defined FCC_SIGN_TSA_OK set "TSA_LIST=%FCC_SIGN_TSA_OK%,%TSA_LIST%"
set "SIGN_BASE=/fd SHA256"
if defined FCC_SIGN_PFX (
    set "SIGN_BASE=/fd SHA256 /f "%FCC_SIGN_PFX%""
    if defined FCC_SIGN_PWD set "SIGN_BASE=/fd SHA256 /f "%FCC_SIGN_PFX%" /p "%FCC_SIGN_PWD%""
) else (
    set "SIGN_BASE=/fd SHA256 /sha1 %FCC_SIGN_SHA1%"
)
set "TSA_OK="
for %%T in (%TSA_LIST%) do if not defined TSA_OK (
    echo === Authenticode sign: %SIGN_TARGET% ^(TSA %%T^) ===
    "%SIGNTOOL%" sign %SIGN_BASE% /tr %%T /td SHA256 "%SIGN_TARGET%"
    if errorlevel 1 (
        echo WARN: TSA failed: %%T - trying next server
    ) else set "TSA_OK=%%T"
)
if not defined TSA_OK (
    echo ERROR: signtool failed on %SIGN_TARGET% - all TSA servers failed ^(tried: %TSA_LIST%^)
    rem #2576: a WinINET system proxy aimed at a dead / SOCKS-only port
    rem silently blackholes every TSA request while the servers are perfectly
    rem reachable directly (signtool routes timestamp traffic through the
    rem per-user proxy). Surface that case instead of a bare "unreachable".
    reg query "HKCU\Software\Microsoft\Windows\CurrentVersion\Internet Settings" /v ProxyEnable 2>nul | findstr /c:"0x1" >nul
    if not errorlevel 1 (
        echo HINT: the WinINET system proxy is ON - timestamp requests are routed
        echo       through it; a dead or SOCKS-only proxy port blackholes every
        echo       TSA server. Fix the proxy or add the TSA domains to the
        echo       ProxyOverride list ^(direct connection^). Current setting:
        reg query "HKCU\Software\Microsoft\Windows\CurrentVersion\Internet Settings" /v ProxyServer 2>nul | findstr /i "ProxyServer"
        rem #2610: one-shot fix below - print a copy-paste "reg add" that keeps
        rem the current ProxyOverride value and only APPENDS the TSA domains
        rem (direct connection). Proxy tools (v2rayN etc.) rewrite ProxyOverride
        rem when toggling the system proxy, which drops the exemption again;
        rem re-apply the printed command when this failure recurs.
        rem NOTE: keep every comment/echo in this file pure ASCII - cmd parses
        rem .bat under the ANSI code page and UTF-8 CJK bytes corrupt the
        rem bracket/percent structure (observed: "was unexpected at this time").
        set "TSA_PO="
        for /f "tokens=2*" %%k in ('reg query "HKCU\Software\Microsoft\Windows\CurrentVersion\Internet Settings" /v ProxyOverride 2^>nul ^| findstr /i "ProxyOverride"') do set "TSA_PO=%%l"
        if not defined TSA_PO set "TSA_PO=<local>"
        echo       "%TSA_PO%" | findstr /c:"timestamp.digicert.com" >nul
        if errorlevel 1 (
            echo FIX ^(copy-paste^):
            echo       reg add "HKCU\Software\Microsoft\Windows\CurrentVersion\Internet Settings" /v ProxyOverride /t REG_SZ /d "%TSA_PO%;timestamp.digicert.com;timestamp.sectigo.com;timestamp.globalsign.com;timestamp.trustprovider.com" /f
        ) else (
            echo       TSA domains already in ProxyOverride - proxy port itself is
            echo       dead? Check the proxy process or disable the system proxy.
        )
    )
    endlocal & exit /b 1
)
echo OK: signed %SIGN_TARGET% via %TSA_OK%
endlocal & set "FCC_SIGN_TSA_OK=%TSA_OK%" & exit /b 0
