@echo off
chcp 65001 >nul
cd /d "%~dp0"
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvarsall.bat" x64
if errorlevel 1 exit /b 1
rem libaom 一次性预构建（与 build.bat 共享，见 scripts/prebuild_aom.bat）
call scripts\prebuild_aom.bat
if errorlevel 1 exit /b 1
if not exist build_dbg mkdir build_dbg
cd /d build_dbg
rem 仅首次构建时configure (VS增量构建自动regeneration, 无需每次重跑libwebp SIMD测试)
if not exist CMakeCache.txt (
    cmake .. -G "Visual Studio 18 2026" -A x64 -DFCC_USE_DX11=ON -DCMAKE_BUILD_TYPE=RelWithDebInfo
    if errorlevel 1 exit /b 1
)
cmake --build . --config RelWithDebInfo -- /m
