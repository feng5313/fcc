rem Usage: install.bat [msix]
rem default: build + silent install of the setup EXE to %%LOCALAPPDATA%%\fcc
rem #2523 msix: build + official MSIX package, deploy it via Add-AppxPackage
rem and LAUNCH the installer wizard - the MSIX only delivers the installer,
rem the actual install UI and flow stay inside the setup wizard (owner rule).
if /I "%~1"=="msix" (
    call build.bat install msix silent
) else (
    call build.bat install silent
)
