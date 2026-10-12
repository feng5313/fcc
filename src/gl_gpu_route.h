#pragma once
// ============================================================================
// gl_gpu_route.h — GL 上下文与渲染卡对齐的公共小工具（header-only，无链接依赖）
//
// 背景：Windows 原生 WGL 无法选择 GPU（窗口 DC 所在显示器决定 GL 上下文
// 所属物理 GPU；NVIDIA 新驱动已移除 WGL_NV_gpu_affinity，且桌面驱动无 EGL）。
// GL 与 D3D 设备跨卡时 WGL_NV_DX_interop 的 wglDXOpenDeviceNV 可能成功而
// Register/Lock 必失败（双 N 卡实测半失败态）→ interop 探测前必须同卡校验。
//
// 提供：
//   sameAdapter()          GL_RENDERER 与 DXGI 适配器名同卡判定
//   adapterMonitorOrigin() 适配器名 → 真实活动显示器桌面原点（GL 隐藏窗口
//                          创建在该坐标上即落在该卡，与 D3D 设备同卡对齐）
//
// 使用方：src/dx11_context.cpp（主渲染）、
// src/plugins/video_gpu_dx11.cpp（mpv 插件 DLL，无法链接主 exe 符号）、
// src/gpu_scene/gpu_scene.cpp。纯 Win32 API，任意已含 windows.h 处可用。
// (F#2173: particle_dx_interop.cpp 已随GL链移除; 主exe侧GL跟随选卡
//  消费方已不存在, 插件DLL保留现状)
// ============================================================================
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstring>

namespace glgpr {

/// GL_RENDERER（如 "NVIDIA GeForce RTX 4090 D/PCIe/SSE2"）与 DXGI 适配器名
/// （如 "NVIDIA GeForce RTX 4090 D"）是否同一物理 GPU。前缀匹配；
/// 任一侧为空返回 true（信息不足不拦截，保持调用方探测语义）。
inline bool sameAdapter(const char* glRenderer, const char* dxgiAdapterName) {
    if (!glRenderer || !*glRenderer || !dxgiAdapterName || !*dxgiAdapterName)
        return true;
    return strncmp(glRenderer, dxgiAdapterName, strlen(dxgiAdapterName)) == 0;
}

struct MonOriginCtx {
    const wchar_t* wantDevice;   // 目标 \\.\DISPLAYn
    LONG x = 0, y = 0;
    bool found = false;
};

inline BOOL CALLBACK monOriginEnumProc(HMONITOR mon, HDC, LPRECT, LPARAM lp) {
    auto* ctx = (MonOriginCtx*)lp;
    MONITORINFOEXW mi = {};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(mon, &mi) &&
        wcscmp(mi.szDevice, ctx->wantDevice) == 0) {
        ctx->x = mi.rcMonitor.left;
        ctx->y = mi.rcMonitor.top;
        ctx->found = true;
        return FALSE;   // 找到即停
    }
    return TRUE;
}

/// 适配器名（DXGI Description，UTF-8）→ 其持有的**真实活动**显示器桌面原点。
/// GL 隐藏窗口创建在该坐标上时，窗口 DC 绑定该卡 → GL 上下文与该卡 D3D
/// 设备同卡（interop 可用）。适配器无活动显示器（双卡副卡空接、或图形设置
/// GPU preference 注入的 DXGI 虚拟输出——GDI 层无 ACTIVE 设备）返回 false。
inline bool adapterMonitorOrigin(const char* adapterNameUtf8, LONG* outX, LONG* outY) {
    if (!adapterNameUtf8 || !*adapterNameUtf8 || !outX || !outY) return false;
    *outX = *outY = 0;
    wchar_t want[128] = {};
    if (!MultiByteToWideChar(CP_UTF8, 0, adapterNameUtf8, -1, want, 127))
        return false;
    // GDI DISPLAY_DEVICE.DeviceString 即适配器名（与 DXGI Description 一致）
    for (DWORD i = 0; i < 32; ++i) {
        DISPLAY_DEVICEW dd = {};
        dd.cb = sizeof(dd);
        if (!EnumDisplayDevicesW(nullptr, i, &dd, 0)) break;
        if (!dd.DeviceName[0] || wcscmp(dd.DeviceString, want) != 0) continue;
        if (!(dd.StateFlags & DISPLAY_DEVICE_ACTIVE) ||
            !(dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP))
            continue;   // 虚拟输出/未点亮接口
        MonOriginCtx ctx;
        ctx.wantDevice = dd.DeviceName;
        EnumDisplayMonitors(nullptr, nullptr, monOriginEnumProc, (LPARAM)&ctx);
        if (ctx.found) {
            *outX = ctx.x;
            *outY = ctx.y;
            return true;
        }
    }
    return false;
}

}  // namespace glgpr
