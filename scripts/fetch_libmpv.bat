@echo off
rem ============================================================
rem fetch_libmpv.bat - download 3rd/mpv/libmpv-2.dll (dev build)
rem The dll (~119MB) exceeds the GitHub file size limit and is NOT in
rem the fcc-3rd-mpv submodule; fetch it on demand instead.
rem Default = public repo fcc-3rd-mpv release asset (the main fcc repo
rem is private - anonymous downloads would get 404).
rem gh-proxy.com mirror first (measured 119MB/33s; direct github asset
rem throttled to ~9KB/s on some routes). curl still aborts a source
rem when slower than 20KB/s for 60s (-y/-Y) and falls back.
rem Override everything with FCC_LIBMPV_URL (single source, no mirror).
rem ASCII-only + CRLF: cmd.exe misparses UTF-8 comments in .bat files.
rem ============================================================
setlocal
set "DLL=3rd\mpv\libmpv-2.dll"
if exist "%DLL%" (
    echo OK: %DLL% already present
    exit /b 0
)
set "GHURL=https://github.com/baowuchen/fcc-3rd-mpv/releases/latest/download/libmpv-2.dll"
set "SRC1=https://gh-proxy.com/%GHURL%"
set "SRC2=%GHURL%"
set "SRC3=https://ghproxy.net/%GHURL%"
if defined FCC_LIBMPV_URL (
    set "SRC1=%FCC_LIBMPV_URL%"
    set "SRC2="
    set "SRC3="
)
echo === Fetching libmpv-2.dll from %SRC1% ===
curl -L --fail -y 60 -Y 20480 -A fcc-fetch -o "%DLL%.part" "%SRC1%"
if not errorlevel 1 goto done
del /q "%DLL%.part" 2>nul
if not defined SRC2 goto fail
echo === Retrying: %SRC2% ===
curl -L --fail -y 60 -Y 20480 -A fcc-fetch -o "%DLL%.part" "%SRC2%"
if not errorlevel 1 goto done
del /q "%DLL%.part" 2>nul
if not defined SRC3 goto fail
echo === Retrying via mirror: %SRC3% ===
curl -L --fail -y 60 -Y 20480 -A fcc-fetch -o "%DLL%.part" "%SRC3%"
if not errorlevel 1 goto done
del /q "%DLL%.part" 2>nul
goto fail
:done
move /y "%DLL%.part" "%DLL%" >nul
echo OK: libmpv-2.dll fetched
endlocal
exit /b 0
:fail
echo ERROR: libmpv-2.dll download failed from all sources.
echo         Set FCC_LIBMPV_URL to a reachable mirror and retry.
echo         ^(without it, video plugin fcc_mpv_plugin.dll will fail to load^)
endlocal
exit /b 1
