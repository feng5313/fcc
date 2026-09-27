@echo off
rem ============================================================
rem fetch_libmpv.bat - download 3rd/mpv/dll/libmpv-2.dll (dev build)
rem The dll (117MB) exceeds the GitHub file size limit and is NOT in
rem the fcc-3rd-mpv submodule; fetch it on demand instead.
rem Override URL via FCC_LIBMPV_URL (mirror / intranet testing).
rem ASCII-only + CRLF: cmd.exe misparses UTF-8 comments in .bat files.
rem ============================================================
setlocal
set "DLL=3rd\mpv\dll\libmpv-2.dll"
if exist "%DLL%" (
    echo OK: %DLL% already present
    exit /b 0
)
if not defined FCC_LIBMPV_URL set "FCC_LIBMPV_URL=https://github.com/baowuchen/fcc/releases/latest/download/libmpv-2.dll"
if not exist "3rd\mpv\dll" mkdir "3rd\mpv\dll"
echo === Fetching libmpv-2.dll from %FCC_LIBMPV_URL% ===
curl -L --fail --retry 3 -o "%DLL%.part" "%FCC_LIBMPV_URL%"
if errorlevel 1 (
    del /q "%DLL%.part" 2>nul
    echo ERROR: libmpv-2.dll download failed. Set FCC_LIBMPV_URL to a mirror and retry.
    echo         ^(without it, video plugin fcc_mpv_plugin.dll will fail to load^)
    exit /b 1
)
move /y "%DLL%.part" "%DLL%" >nul
echo OK: libmpv-2.dll fetched
endlocal
exit /b 0
