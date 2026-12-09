rem Usage: install.bat [msix]
rem #3170 (refine2 P0-3): the install route runs a CTest gate before packaging
rem (build.bat installer path: fcc_tests build + ctest --test-dir . -C Release;
rem a red test aborts the install). This file just delegates to build.bat.
rem default: build + silent install of the FULLY-SIGNED setup EXE to
rem %%LOCALAPPDATA%%\fcc (#2627: EXE is the default route; installer builds
rem sign everything even without a production cert - local dev cert fallback
rem in build.bat, same as the msix route).
rem #2523 msix: build + official MSIX package, deploy it via Add-AppxPackage
rem and silently run the packaged setup EXE - the MSIX only delivers the
rem installer, the actual install UI and flow stay inside the setup wizard
rem (owner rule).
if /I "%~1"=="msix" (
    call build.bat install msix silent
) else (
    call build.bat install silent
)
