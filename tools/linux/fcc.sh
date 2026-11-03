#!/bin/sh
# ============================================================================
# fcc Linux/wine 启动包装脚本 (#2545, 见 docs/wine-linux.md)
#
# 用法:
#   ./fcc.sh <图片或目录...>     例: ./fcc.sh ~/Pictures/wallpaper.jpg
#   ./fcc.sh --help              透传 fcc 参数(加 --exit-sec 5 可自动退出)
#
# 环境要求:
#   - wine ≥ 10 (推荐 winehq-stable 11.x), 64 位 prefix
#   - DXVK 3.x (d3d11.dll/dxgi.dll 放入 FCC_DIR, 见下方自动检测)
#   - 显卡驱动: NVIDIA 565+ / Mesa RADV·ANV 24.x+
#
# 可选环境变量:
#   FCC_DIR    fcc Windows 版目录(含 fcc.exe); 默认取脚本所在目录
#   WINE       wine 可执行文件; 默认 "wine"
#   FCC_UPLW   =0 时 fcc 用 blt+SLWA 不透明呈现(性能对照; 默认 UPLW 逐像素)
#   FCC_NO_DXVK=1  不强制 DXVK DLL 覆盖(回退 wine 内置 wined3d, 性能差)
#
# 首次运行会:
#   1. 创建独立 WINEPREFIX (~/.wine-fcc, 不污染默认 prefix)
#   2. 设置 Windows 10 模式
#   3. 若 FCC_DIR 存在 DXVK 的 d3d11.dll/dxgi.dll → 设置原生覆盖
#      (d3d11,dxgi=n,b; 未提供则用 wined3d, 仅建议轻量看图)
# ============================================================================
set -e

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
FCC_DIR="${FCC_DIR:-$SCRIPT_DIR}"
WINE="${WINE:-wine}"
export WINEPREFIX="${WINEPREFIX:-$HOME/.wine-fcc}"

if [ ! -f "$FCC_DIR/fcc.exe" ]; then
    echo "错误: $FCC_DIR/fcc.exe 不存在 (设置 FCC_DIR 指向 fcc Windows 版目录)" >&2
    exit 1
fi

# 首次初始化 prefix
if [ ! -d "$WINEPREFIX" ]; then
    echo "[fcc.sh] 初始化 WINEPREFIX=$WINEPREFIX (win10 模式)..."
    WINEDLLOVERRIDES="mscoree,mshtml=" $WINE wineboot -u >/dev/null 2>&1 || true
    $WINE winecfg -v win10 >/dev/null 2>&1 || true
fi

# DXVK 检测: exe 目录内的 d3d11.dll/dxgi.dll 即 DXVK(随包分发或手动放入)
if [ "$FCC_NO_DXVK" != "1" ] && [ -f "$FCC_DIR/d3d11.dll" ] && [ -f "$FCC_DIR/dxgi.dll" ]; then
    export WINEDLLOVERRIDES="d3d11,dxgi=n,b${WINEDLLOVERRIDES:+,$WINEDLLOVERRIDES}"
    echo "[fcc.sh] DXVK 原生覆盖已启用 (d3d11,dxgi=n,b)"
elif [ "$FCC_NO_DXVK" != "1" ]; then
    echo "[fcc.sh] 提示: 未检测到 DXVK (d3d11.dll/dxgi.dll), 使用 wine 内置 wined3d —" \
         "特效性能显著降低; 建议从 https://github.com/doitsujin/dxvk/releases" \
         "下载并将 x64/d3d11.dll x64/dxgi.dll 复制到 $FCC_DIR" >&2
fi

# 提示原生 d3dcompiler(wine 内置版基于 vkd3d-shader, 复杂 sm5 编译有差异风险)
if [ ! -f "$FCC_DIR/d3dcompiler_47.dll" ]; then
    echo "[fcc.sh] 提示: 建议将原生 d3dcompiler_47.dll (VC++ 可再发行文件) 复制到" \
         "$FCC_DIR — wine --prefer-native 自动优先加载, 消除 HLSL 编译差异" >&2
fi

exec $WINE "$FCC_DIR/fcc.exe" "$@"
