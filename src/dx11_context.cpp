// ============================================================================
// fcc — DX11 渲染上下文实现（C++ COM 虚函数调用）
// ============================================================================
#include "crt_safe.h"
#include "dx11_context.h"


#include "adaptive_quality.h" // (#2316) effectsDisabled: 直渲快速路径判定
#include "config.h"
#include "log.h"
#include "shader_manager.h"  // shader 外部化+热重载
#include "cache_paths.h"
#include "gl_gpu_route.h"    // GL/GPU 同卡判定与显示器路由(公共 header-only)
#include "gpu_profiler.h"    // GPU timestamp query pass级剖析
#include "scene_snapshot.h"  // (#2563) 共享场景快照 — 帧边界失效标记
#include "wake_registry.h"   // 序16: 唤醒源注册表(呈现域欠屏条件注册)
#include "warp_boot.h"       // (#2345) WARP首图先行呈现接管/拆卸
#include "photo_editor/editor.h" // (#2678) 编辑器模式判定(flipH渲染豁免)
#include <cstdio>
#include <process.h>   // (#2595) _beginthreadex — 8MB编译线程(cs_phys_fish深递归栈溢出根修)
#include <cmath>     // llround (#2354 拖动冻结平移位移换算)
#include <cstdarg>   // setLastShaderError va_list
#include <cstdlib>   // getenv (FCC_PRESENT_MODE)
#include <cstring>
#include <cwchar>    // swscanf (UserGpuPreferences 解析)
#include <algorithm> // std::max/min (#2131 pmode2 自适应due间隔)
#include <winreg.h>  // RegOpenKeyExW (UserGpuPreferences)
#include <dxgi1_3.h> // IDXGISwapChain2 帧延迟可等待对象 (#9656 pmode2)
#include <dxgi1_6.h> // IDXGIOutput6 HDR能力检测 (#2564)
#include <d3d11_4.h> // ID3D11Multithread (#2354 主设备跨线程串行化保护)
// (#2564) 老SDK头未定义 CheckColorSpaceSupport 支持位 — 值=1 (DXGI 规范)
#ifndef DXGI_COLOR_SPACE_SUPPORT_PRESENT
#define DXGI_COLOR_SPACE_SUPPORT_PRESENT 1
#endif
#include <psapi.h>   // (#2354) GetProcessMemoryInfo — 回读弃帧时打印进程/系统内存
#pragma comment(lib, "psapi.lib")

#include <mutex>     // s_lastErrMx
#include <atomic>
#include <thread>
#include "gen_warmup.h"    // (#3435) genwarm::genProgress/printMx — JIT flush 逐条进度行
#include "image_save.h"    // (#3435) cliPrint — JIT flush 逐条进度行
#include <condition_variable>
#include <deque>     // (#2655) bg kick 补编队列
#include <unordered_set>  // (#2655) bg kick 去重
#include <unordered_map>  // (#2655) 拒绝日志节流
#include <memory>    // std::make_shared (#2228 bg编译job产物)
#include <set>       // (#2235) gen自校验: 落盘路径登记
#include <map>       // (#2281 P2) bitblt backbuffer RTV 缓存
#include <map>       // (#2281 P2) bitblt backbuffer RTV 缓存
#include <string>
#include <vector>
#include <tmmintrin.h>  // (#2642) PMULHRSW/SSSE3 — 缩放冻结帧双线性向量化
#include <intrin.h>     // (#2642) __cpuid — SSSE3能力检测
#include <direct.h>     // (#2642取证) _mkdir — FCC_ZOOM_DUMP 导出目录

// 启动子阶段计时辅助（仅在dx11Init中使用）
#include "platform_time.h"
// (#2545) fccRunningUnderWine — wine 环境判定(UPLW 默认/DComp 降级判据)
#include "platform_win32.h"
// #2100二十二期: D3DCompile可合法阻塞主线程(大shader+系统负载时>5s),
// 看门狗误杀根修 — 编译窗口挂一次性长操作预算(纹理解码同款机制)
#include "watchdog.h"
// #2228 主线程运行期禁编译闸(onMainThread判定) + 后台编译换装 marshal
#include "main_dispatch.h"
#include "shader_build_boilerplate.h"   // #3112 五件套样板(hold组)

DX11Ctx g_dx11;

// #2228 帧循环运行期标志 — 置位后 dx11CompileShaderEx 对主线程 cache-miss
// 立即失败(不等 ShBuild 锁不编译): 运行期编译一律走后台 kick 路径,
// 主线程只做设备 Create(快/无锁)。启动期(帧循环未开)保持原同步行为。
static std::atomic<bool> s_frameLoopLive{false};
void dx11MarkFrameLoopLive() { s_frameLoopLive.store(true); }

// pmode2 帧节奏: 交换链帧延迟可等待对象(定义见后部 pk 状态块) —
// dx11Init 设置, dx11RenderDue 消费
static HANDLE& pkLatencyHandle();
static IDXGISwapChain*& pkLatencySc();
static bool& pkScWaitableFlag();
bool pkLatencySlotFree();

// (#2316 M档回退二分) 临时诊断开关 (定案后移除):
// FCC_PMODE0=0 — 禁用 pmode0 槽位门控 (恢复 10.53 行为: 恒渲染恒提交)
// FCC_LATENCY=N — 覆盖最大帧延迟 (默认 2, 设 3 恢复 10.53 管道深度)
static bool pmode0GateEnabled() {
    static int v = -1;
    if (v < 0) {
        v = 1;
        if (const char* e = fcc::envGet("FCC_PMODE0")) if (*e) v = atoi(e) ? 1 : 0;
    }
    return v != 0;
}
static int latencyCap() {
    static int v = -1;
    if (v < 0) {
        // (#2703风主令) 默认1: flip在途帧最浅 — GPU命令队列积压数百ms
        // (低特效UHD620+4K实测拖动中600-750ms)的根治之一; 深队列仅提升
        // 吞吐理论值, 实测presented=GPU消化率恒25fps(深浅同帧率), 浅队列
        // 纯赚交互延迟。FCC_LATENCY=2/3可回退(诊断)。
        v = 1;
        if (const char* e = fcc::envGet("FCC_LATENCY")) if (*e) v = atoi(e);
        if (v < 1) v = 1; if (v > 3) v = 3;
    }
    return v;
}

// sceneTex 创建后清零色 (预乘全透明) — #9656: 未定义内容在 DComp
// PREMULTIPLIED 呈现下呈不透明黑 ("启动黑屏几秒"根因)
static const float k_sceneInitClear[4] = { 0.f, 0.f, 0.f, 0.f };

// 快速渲染模式 — 无GPU(VM/BasicRenderDriver)时禁用特效、quad渲染
bool g_fastRenderMode = false;

// 延迟纹理销毁flush(定义在render_backend_dx11.cpp)
namespace render { void dx11FlushRetiredTextures(); }
// 左右翻转 — viewer状态 + FS层镜像翻转(定义在本文件后部)
#include "viewer.h"
#include "media_api.h"   // (#2665 P1b) widEmbed/视频区alpha洞判定
void dx11FsOverlayFlipH(float mirrorUC);

// (#2663) 鼠标屏幕px → DX backbuffer px 统一换算 (水波调用点/云层轨迹
// 交互共用; 风主令#12566: 复用单一实现, 不在消费方重复展开)
#include "mouse_sampler.h"
namespace editor { bool isEditorActive(); }  // photo_editor/editor.h
bool mouseScreenToDxPx(float& mx, float& my) {
    const mousesample::State& ms = mousesample::get();
    if (!ms.valid) return false;
    POINT pt{(LONG)ms.smX, (LONG)ms.smY};
    if (g_hwnd && ScreenToClient(g_hwnd, &pt)) {
        RECT rc = {};
        GetClientRect(g_hwnd, &rc);
        float cw = (float)(rc.right - rc.left);
        float ch = (float)(rc.bottom - rc.top);
        if (cw < 1.0f) cw = 1.0f;
        if (ch < 1.0f) ch = 1.0f;
        mx = (float)pt.x * (float)g_dx11.width / cw;
        my = (float)pt.y * (float)g_dx11.height / ch;
    } else {
        float sx = (float)(g_viewer.screenW > 0 ? g_viewer.screenW : g_dx11.width);
        float sy = (float)(g_viewer.screenH > 0 ? g_viewer.screenH : g_dx11.height);
        mx = ms.smX * (float)g_dx11.width / sx;
        my = ms.smY * (float)g_dx11.height / sy;
    }
    // flipH 镜像 (RT像素, 绕图像显示中心, 与 dx11FlipFrameH 同轴;
    // 编辑器模式不镜像 — 与渲染门禁一致)
    if (g_viewer.flipHRendered() && !editor::isEditorActive() &&
        g_viewer.screenW > 0.0f) {
        float sxScale = (float)g_dx11.width / g_viewer.screenW;
        float cxPx = (g_viewer.screenW * 0.5f + g_viewer.offsetX) * sxScale;
        mx = 2.0f * cxPx - mx;
    }
    return true;
}

// 动态加载函数指针
typedef HRESULT (WINAPI *PFN_D3D11CreateDevice)(
    IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT,
    const D3D_FEATURE_LEVEL*, UINT, UINT,
    ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
static PFN_D3D11CreateDevice s_pD3D11CreateDevice = nullptr;

typedef HRESULT (WINAPI *PFN_DCompositionCreateDevice)(IDXGIDevice*, REFIID, void**);
static PFN_DCompositionCreateDevice s_pDCompositionCreateDevice = nullptr;

typedef HRESULT (WINAPI *PFN_D3DCompile_)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*,
    ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
static PFN_D3DCompile_ s_pD3DCompile = nullptr;

static HMODULE g_d3d11dll = nullptr;
static HMODULE g_dcompdll = nullptr;
static HMODULE g_d3dcompilerdll = nullptr;

static const IID IID_ID3D11Texture2D_ = { 0x6f15aaf2, 0xd208, 0x4e89, { 0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c } };

static void loadDLLs() {
    if (g_d3d11dll) return;
    g_d3d11dll = LoadLibraryW(L"d3d11.dll");
    if (g_d3d11dll)
        s_pD3D11CreateDevice = (PFN_D3D11CreateDevice)GetProcAddress(g_d3d11dll, "D3D11CreateDevice");
    g_dcompdll = LoadLibraryW(L"dcomp.dll");
    if (g_dcompdll)
        s_pDCompositionCreateDevice = (PFN_DCompositionCreateDevice)GetProcAddress(g_dcompdll, "DCompositionCreateDevice");
    g_d3dcompilerdll = LoadLibraryW(L"d3dcompiler_47.dll");
    if (!g_d3dcompilerdll)
        g_d3dcompilerdll = LoadLibraryW(L"d3dcompiler_46.dll");
    if (g_d3dcompilerdll)
        s_pD3DCompile = (PFN_D3DCompile_)GetProcAddress(g_d3dcompilerdll, "D3DCompile");
    // (#2545) wine: 内置 d3dcompiler_47 基于 vkd3d-shader HLSL 前端(sm4 成熟/
    // sm5 持续完善中), fcc 运行期编译数百个复杂 CS/PS/BCn 存在编译差异风险 —
    // 检测加载的是否原生版(exe 目录内): wine 对 d3dcompiler 有 --prefer-native
    // 标记, 原生 DLL 放入 exe 目录即自动优先加载(无需改注册表)。
    if (g_d3dcompilerdll && fccRunningUnderWine()) {
        wchar_t dllPath[MAX_PATH] = {}, exeDir[MAX_PATH] = {};
        if (GetModuleFileNameW(g_d3dcompilerdll, dllPath, MAX_PATH) &&
            GetModuleFileNameW(nullptr, exeDir, MAX_PATH)) {
            wchar_t* slash = wcsrchr(exeDir, L'\\');
            if (slash) slash[1] = 0;
            char u8[MAX_PATH * 2] = {};
            WideCharToMultiByte(CP_UTF8, 0, dllPath, -1, u8, sizeof(u8),
                                nullptr, nullptr);
            if (slash && _wcsnicmp(dllPath, exeDir, wcslen(exeDir)) == 0) {
                LOGD("[DX11] wine: 原生 d3dcompiler 已加载(%s)\n", u8);
            } else {
                LOGW("[DX11] wine: d3dcompiler 非原生版(%s) — "
                         "建议将原生 d3dcompiler_47.dll(VC++ 可再发行文件)复制到 "
                         "exe 目录(--prefer-native 自动优先加载)\n", u8);
            }
        }
    }
}

// ============================================================================
// VM/软件渲染环境检测（Hyper-V 视频 / Microsoft Basic Render Driver）
// 该环境下 DComp(DCompositionDevice+CreateSwapChainForComposition) 内容不上屏，
// 须降级为 CreateSwapChainForHwnd 兼容路径。结果进程内缓存（适配器拓扑不变）。
// 通过独立 DXGI 工厂枚举适配器描述判断，不依赖 D3D 设备，可在窗口创建前调用。
// ============================================================================
// (#2220v3) 单适配器是否微软软件适配器(Hyper-V 视频/Basic Render Driver,
// ven=0x1414 微软; 名称兜底关键词防 ven 异常的瞬态)。
static bool isMicrosoftSoftwareAdapter(const DXGI_ADAPTER_DESC1& desc) {
    if (desc.VendorId == 0x1414) return true;
    if (wcsstr(desc.Description, L"Hyper-V") != nullptr) return true;
    if (wcsstr(desc.Description, L"Basic Render Driver") != nullptr) return true;
    return false;
}

// (#2220v3) 首个真实第三方硬件适配器 — 全枚举(不只适配器0): VM 显示子
// 系统会话瞬态下适配器0可能枚举异常/返回软件项, 真实拓扑须全量确认。
// 工厂创建失败/枚举0适配器/全微软软件 → nullptr(=无显卡)。
IDXGIAdapter1* dx11FindRealHardwareAdapter() {
    IDXGIAdapter1* found = nullptr;
    typedef HRESULT(WINAPI* PFN_CreateDXGIFactory1)(REFIID, void**);
    HMODULE dxgi = GetModuleHandleW(L"dxgi.dll");
    if (!dxgi) dxgi = LoadLibraryW(L"dxgi.dll");
    PFN_CreateDXGIFactory1 pCreateFactory = dxgi
        ? (PFN_CreateDXGIFactory1)GetProcAddress(dxgi, "CreateDXGIFactory1")
        : nullptr;
    if (!pCreateFactory) return nullptr;
    IDXGIFactory1* factory = nullptr;
    if (FAILED(pCreateFactory(__uuidof(IDXGIFactory1), (void**)&factory)) ||
        !factory)
        return nullptr;
    for (UINT i = 0; !found; i++) {
        IDXGIAdapter1* adapter = nullptr;
        if (FAILED(factory->EnumAdapters1(i, &adapter)) || !adapter) break;
        DXGI_ADAPTER_DESC1 desc = {};
        if (SUCCEEDED(adapter->GetDesc1(&desc)) &&
            !isMicrosoftSoftwareAdapter(desc)) {
            found = adapter;   // 转移引用, 调用方 Release
        } else {
            adapter->Release();
        }
    }
    factory->Release();
    return found;
}

// (#2283 C1) 进程内是否存在 NVIDIA 硬件适配器(ven=0x10DE)。SR 引擎(onnxruntime)
// 默认锁 NVIDIA CUDA EP(配置 sr.gpu_device="RTX 2080 Ti"); 纯 Intel/AMD 机器无
// CUDA → onnxruntime 回退 DML/Intel 驱动路径实测随机崩溃(Intel UHD620 igc64.dll
// shader 编译器 0xC0000005)。启动据此判定: 无 NVIDIA → 调用方强制禁 SR, 不进该路径。
bool dx11HasNvidiaAdapter() {
    typedef HRESULT(WINAPI* PFN_CreateDXGIFactory1)(REFIID, void**);
    HMODULE dxgi = GetModuleHandleW(L"dxgi.dll");
    if (!dxgi) dxgi = LoadLibraryW(L"dxgi.dll");
    PFN_CreateDXGIFactory1 pCreateFactory = dxgi
        ? (PFN_CreateDXGIFactory1)GetProcAddress(dxgi, "CreateDXGIFactory1")
        : nullptr;
    if (!pCreateFactory) return false;
    IDXGIFactory1* factory = nullptr;
    if (FAILED(pCreateFactory(__uuidof(IDXGIFactory1), (void**)&factory)) || !factory)
        return false;
    bool hasNvidia = false;
    for (UINT i = 0; !hasNvidia; i++) {
        IDXGIAdapter1* adapter = nullptr;
        if (FAILED(factory->EnumAdapters1(i, &adapter)) || !adapter) break;
        DXGI_ADAPTER_DESC1 desc = {};
        if (SUCCEEDED(adapter->GetDesc1(&desc)) && desc.VendorId == 0x10DE)
            hasNvidia = true;
        adapter->Release();
    }
    factory->Release();
    return hasNvidia;
}

// (#2354) 进程内是否存在 Intel 硬件适配器(ven=0x8086) — 同上枚举模式。
bool dx11HasIntelAdapter() {
    typedef HRESULT(WINAPI* PFN_CreateDXGIFactory1)(REFIID, void**);
    HMODULE dxgi = GetModuleHandleW(L"dxgi.dll");
    if (!dxgi) dxgi = LoadLibraryW(L"dxgi.dll");
    PFN_CreateDXGIFactory1 pCreateFactory = dxgi
        ? (PFN_CreateDXGIFactory1)GetProcAddress(dxgi, "CreateDXGIFactory1")
        : nullptr;
    if (!pCreateFactory) return false;
    IDXGIFactory1* factory = nullptr;
    if (FAILED(pCreateFactory(__uuidof(IDXGIFactory1), (void**)&factory)) || !factory)
        return false;
    bool hasIntel = false;
    for (UINT i = 0; !hasIntel; i++) {
        IDXGIAdapter1* adapter = nullptr;
        if (FAILED(factory->EnumAdapters1(i, &adapter)) || !adapter) break;
        DXGI_ADAPTER_DESC1 desc = {};
        if (SUCCEEDED(adapter->GetDesc1(&desc)) && desc.VendorId == 0x8086)
            hasIntel = true;
        adapter->Release();
    }
    factory->Release();
    return hasIntel;
}

// (#2678风主令) 低性能硬件判定 — 无显卡(全软件适配器)或集显级GPU: Intel UHD
// Graphics 620及相近/更低核显(共享显存, dedicated≤512MB), 无 NVIDIA 独显在场。
// NVIDIA 独显恒 false; 有 dedicated>512MB 硬件卡(Arc独显/AMD/Radeon独显等)
// 恒 false。消费点=呈现/性能语义(UPLW→DComp直呈·缩放平滑·信息栏呛断·视频硬件
// 直通): 该级硬件 UPLW CPU回读上屏实测卡死(xin UHD620 pres 199~526ms)。
// 特效默认关闭门槛(#2706=不超过 Intel HD Graphics 520)见 dx11FxLowEndGpu()。
bool dx11LowEndGpu() {
    static int v = -1;
    if (v >= 0) return v == 1;
    typedef HRESULT(WINAPI* PFN_CreateDXGIFactory1)(REFIID, void**);
    HMODULE dxgi = GetModuleHandleW(L"dxgi.dll");
    if (!dxgi) dxgi = LoadLibraryW(L"dxgi.dll");
    PFN_CreateDXGIFactory1 pCreateFactory = dxgi
        ? (PFN_CreateDXGIFactory1)GetProcAddress(dxgi, "CreateDXGIFactory1")
        : nullptr;
    if (!pCreateFactory) { v = 1; return true; }   // 无法枚举 → 按低性能保守
    IDXGIFactory1* factory = nullptr;
    if (FAILED(pCreateFactory(__uuidof(IDXGIFactory1), (void**)&factory)) || !factory) {
        v = 1;
        return true;
    }
    bool low = true;
    const unsigned long long kDiscMin = 512ull * 1024 * 1024;
    for (UINT i = 0; low; i++) {
        IDXGIAdapter1* adapter = nullptr;
        if (FAILED(factory->EnumAdapters1(i, &adapter)) || !adapter) break;
        DXGI_ADAPTER_DESC1 desc = {};
        if (SUCCEEDED(adapter->GetDesc1(&desc)) &&
            !isMicrosoftSoftwareAdapter(desc)) {
            if (desc.VendorId == 0x10DE || desc.DedicatedVideoMemory > kDiscMin)
                low = false;   // NVIDIA独显或大显存硬件卡 → 非低性能
        }
        adapter->Release();
    }
    factory->Release();
    v = low ? 1 : 0;
    LOGD("[DX11] 低性能硬件判定=%d (无卡/集显级→特效默认无)\n", v);
    return v == 1;
}

// ============================================================================
// (#2706风主令) 特效默认关闭门槛 — Intel HD Graphics 520(Skylake GT2, 12EU)
// 及更低性能才关特效。分档按 DXGI 适配器型号名(用户所见即判定依据):
//   Intel: Iris/Arc 系恒超过; UHD≥620 超过(UHD600/605/610/615=门槛内);
//          HD Graphics ≥530 超过(HD530/620/630), ≤520 门槛内; 通用无型号
//          "HD Graphics"名(Bay Trail/Braswell/Apollo 弱档)门槛内; 4位老命名
//          (Sandy/Ivy/Haswell/Broadwell)仅 4600/5600/6000(GT3级)算超过。
//   AMD:   Vega≥8 超过; R2/R3/R4/R5/R7/R9 老 APU 门槛内; Radeon Graphics/
//          6xxM/7xxM/8xxM(RDNA iGPU)超过; 其余未识别门槛内(保守)。
//   NVIDIA(vendor 0x10DE)或 dedicated>512MB 硬件卡 → 恒超过。
//   无硬件适配器(全软件)/无法枚举 → 门槛内(=无显卡)。
// ============================================================================
static bool wideNameHas(const wchar_t* s, const wchar_t* pat) {
    if (!s || !pat) return false;
    const size_t n = wcslen(pat);
    for (const wchar_t* p = s; *p; ++p)
        if (_wcsnicmp(p, pat, n) == 0) return true;
    return false;
}

// pat 之后的首个数字串(跨过空格/'P'等前缀: "UHD Graphics P630" → 630)。
static bool wideDigitsAfter(const wchar_t* s, const wchar_t* pat, int& out) {
    if (!s || !pat) return false;
    const size_t n = wcslen(pat);
    const wchar_t* p = nullptr;
    for (const wchar_t* q = s; *q; ++q) {
        if (_wcsnicmp(q, pat, n) == 0) { p = q + n; break; }
    }
    if (!p) return false;
    while (*p && (*p < L'0' || *p > L'9')) ++p;
    if (*p < L'0' || *p > L'9') return false;
    int val = 0, digits = 0;
    while (*p >= L'0' && *p <= L'9') { val = val * 10 + (*p - L'0'); ++p; ++digits; }
    out = val;
    return digits > 0;
}

bool dx11FxAdapterAtOrBelowHD520(unsigned long vendorId, const wchar_t* name,
                                 unsigned long long dedicated) {
    if (vendorId == 0x10DE) return false;               // NVIDIA 独显恒超过
    if (dedicated > 512ull * 1024 * 1024) return false; // >512MB 硬件卡恒超过
    if (vendorId == 0x8086) {
        if (wideNameHas(name, L"iris") || wideNameHas(name, L"arc")) return false;
        int m = -1;
        wideDigitsAfter(name, L"graphics", m);
        if (wideNameHas(name, L"uhd")) {
            if (m < 0) return false;  // 无型号数字的通用 UHD 名=10代及以后 → 超过
            return m < 620;           // UHD 600/605/610/615 = HD520级或更低
        }
        if (wideNameHas(name, L"hd graphics")) {
            if (m < 0) return true;   // 通用 HD Graphics 名 = 弱档 → 门槛内
            if (m < 1000) return m <= 520;  // HD520及更低=门槛内; 530/620/630=超过
            return !(m == 4600 || m == 5600 || m == 6000);  // 老命名仅 GT3 级达标
        }
        return true;                  // 未识别 Intel 名 → 保守关特效
    }
    if (vendorId == 0x1002) {
        int m = -1;
        if (wideDigitsAfter(name, L"vega", m)) return m < 8;  // Vega 8+ 超过
        if (wideNameHas(name, L"r2") || wideNameHas(name, L"r3") ||
            wideNameHas(name, L"r4") || wideNameHas(name, L"r5") ||
            wideNameHas(name, L"r7") || wideNameHas(name, L"r9"))
            return true;              // 老 APU R 系 = 弱档
        if (wideNameHas(name, L"radeon")) return false;  // RDNA iGPU(Radeon Graphics/6xxM+)
        return true;                  // 未识别 AMD 名 → 保守关特效
    }
    return true;                      // 其他厂商小显存适配器 → 保守关特效
}

// 特效默认关闭判定 — 全枚举硬件适配器(跳过微软软件适配器), 任一超过 HD520
// → false(不关特效)。窗口创建前可用, 结果进程内缓存(适配器拓扑不变)。
bool dx11FxLowEndGpu() {
    static int v = -1;
    if (v >= 0) return v == 1;
    typedef HRESULT(WINAPI* PFN_CreateDXGIFactory1)(REFIID, void**);
    HMODULE dxgi = GetModuleHandleW(L"dxgi.dll");
    if (!dxgi) dxgi = LoadLibraryW(L"dxgi.dll");
    PFN_CreateDXGIFactory1 pCreateFactory = dxgi
        ? (PFN_CreateDXGIFactory1)GetProcAddress(dxgi, "CreateDXGIFactory1")
        : nullptr;
    if (!pCreateFactory) { v = 1; return true; }   // 无法枚举 → 按门槛内保守
    IDXGIFactory1* factory = nullptr;
    if (FAILED(pCreateFactory(__uuidof(IDXGIFactory1), (void**)&factory)) ||
        !factory) {
        v = 1;
        return true;
    }
    bool within = true;
    for (UINT i = 0; within; i++) {
        IDXGIAdapter1* adapter = nullptr;
        if (FAILED(factory->EnumAdapters1(i, &adapter)) || !adapter) break;
        DXGI_ADAPTER_DESC1 desc = {};
        if (SUCCEEDED(adapter->GetDesc1(&desc)) &&
            !isMicrosoftSoftwareAdapter(desc)) {
            if (!dx11FxAdapterAtOrBelowHD520(desc.VendorId, desc.Description,
                                             desc.DedicatedVideoMemory))
                within = false;   // 性能超过 Intel HD Graphics 520 → 不关特效
        }
        adapter->Release();
    }
    factory->Release();
    v = within ? 1 : 0;
    LOGD("[DX11] 特效默认关闭门槛=%d (不超过HD Graphics 520/无卡→特效默认无)\n", v);
    return v == 1;
}

void dx11EnumerateHardwareAdapters(std::vector<Dx11AdapterInfo>& out) {
    out.clear();
    typedef HRESULT(WINAPI* PFN_CreateDXGIFactory1)(REFIID, void**);
    HMODULE dxgi = GetModuleHandleW(L"dxgi.dll");
    if (!dxgi) dxgi = LoadLibraryW(L"dxgi.dll");
    PFN_CreateDXGIFactory1 pCreateFactory = dxgi
        ? (PFN_CreateDXGIFactory1)GetProcAddress(dxgi, "CreateDXGIFactory1")
        : nullptr;
    if (!pCreateFactory) return;
    IDXGIFactory1* factory = nullptr;
    if (FAILED(pCreateFactory(__uuidof(IDXGIFactory1), (void**)&factory)) ||
        !factory)
        return;
    for (UINT i = 0;; i++) {
        IDXGIAdapter1* adapter = nullptr;
        if (FAILED(factory->EnumAdapters1(i, &adapter)) || !adapter) break;
        DXGI_ADAPTER_DESC1 desc = {};
        if (SUCCEEDED(adapter->GetDesc1(&desc)) &&
            !isMicrosoftSoftwareAdapter(desc)) {
            Dx11AdapterInfo info;
            char u8[256] = {};
            WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, u8,
                                (int)sizeof(u8), nullptr, nullptr);
            info.nameUtf8 = u8;
            info.vendorId = desc.VendorId;
            info.deviceId = desc.DeviceId;
            info.dedicated = desc.DedicatedVideoMemory;
            info.atOrBelowHd520 = dx11FxAdapterAtOrBelowHD520(
                desc.VendorId, desc.Description, desc.DedicatedVideoMemory);
            out.push_back(std::move(info));
        }
        adapter->Release();
    }
    factory->Release();
}


// (#12736风主令) 缩放平滑动画许可 — 见 dx11_context.h 声明处注释。
// 平滑推进靠逐帧 lerp(0.4/帧), 收敛需 ~10 帧: 低性能硬件/低帧率下这=数秒
// 的"缩放到位"延迟(风主斥"低帧率时不要搞什么狗屁平滑"), 一律一步到位。
bool dx11ZoomSmoothAllowed() {
    if (dx11LowEndGpu()) return false;
    const double fps = g_dx11.loopFps > 0.0
                           ? g_dx11.loopFps
                           : g_dx11.presentedFps;
    if (fps > 0.0 && fps < 30.0) return false;
    return true;
}

// (#2354风主20:40令建插线; #2428/#11424风主令定案默认化) UPLW立即呈现路径 —
// 见 dx11_context.h 头注。禁 DComp/present 呈现队列, 最新帧优先直呈。
bool dx11UplwActive() {
    if (dx11IsWarpSoftwareAdapter()) return true;
    static int v = -1;
    if (v < 0) {
        const char* e = fcc::envGet("FCC_INTEL_UPLW");
        // (#2545) 通用开关 FCC_UPLW（优先级最高）：=1 任意硬件强制 UPLW
        // （逐像素 alpha 立即呈现）；=0 任意硬件禁用（压制 Intel/wine 默认；
        // wine 下降级 blt+SLWA(255) 不透明 — 性能对照/诊断用）。
        const char* g = fcc::envGet("FCC_UPLW");
        if (g && *g == '1') {
            v = 1;
            LOGD("[DX11] FCC_UPLW=1: 强制UPLW立即呈现路径\n");
        } else if (g && *g == '0') {
            v = 0;
            LOGD("[DX11] FCC_UPLW=0: UPLW禁用%s\n",
                     fccRunningUnderWine() ? " (wine: 降级blt+SLWA(255)不透明)" : "");
        } else if (dx11HasIntelAdapter() && !dx11HasNvidiaAdapter() &&
                   !(e && *e == '0')) {
            // (#2678风主令) 低性能硬件(UHD620级集显)默认改走 DComp GPU合成直呈:
            // xin UHD620 实测 UPLW CPU回读上屏 pres=199~526ms/帧(fps 4~5, 鼠标
            // 消息积压=交互卡死真凶), 同机 DComp pres=0.26~0.66ms(fps 92~150)。
            // #2428 "Intel恒UPLW跟手"仅适用非低性能 iGPU; FCC_INTEL_UPLW=1 仍可
            // 强制 UPLW 作对照档。
            if (dx11LowEndGpu() && !(e && *e == '1')) {
                v = 0;
                LOGI("[DX11] 低性能Intel集显: DComp GPU合成直呈默认 (#2678, "
                         "UPLW回读pres实测200~526ms=交互卡顿真凶; "
                         "FCC_INTEL_UPLW=1 可回退UPLW)\n");
            } else {
                v = 1;
                if (e && *e == '1')
                    LOGD("[DX11] FCC_INTEL_UPLW=1: Intel UPLW立即呈现已为默认路径 (冗余)\n");
                else
                    LOGI("[DX11] Intel UPLW立即呈现默认启用 (#2428; "
                             "FCC_INTEL_UPLW=0 可回退DComp)\n");
            }
        } else if (fccRunningUnderWine()) {
            // (#2545) wine 默认 UPLW 逐像素呈现: wine dcomp 纯 stub(见
            // dx11DCompUnavailable)无法 DComp 透明合成; blt+SLWA(255) 不透明
            // 在真GPU(DXVK)上=旋转图黑角/阴影黑晕, 正是 #2354 已否定的"真GPU
            // 不如无GPU虚拟机"体验 — 沿用 Intel UPLW 同款成熟路径(逐像素
            // alpha+特效保留+拖动冻结帧零回读直呈)。静态看图零回读(变化才
            // 呈现); 特效动画每帧回读(wine 下 DXVK staging Map 通常数ms,
            // 慢驱动可手动降特效档)。FCC_UPLW=0 可选 blt 不透明对照。
            v = 1;
            LOGI("[DX11] wine UPLW立即呈现默认启用 (#2545; "
                     "FCC_UPLW=0 可降级blt不透明)\n");
        } else {
            v = 0;
        }
    }
    return v != 0;
}

// (#2545) DirectComposition 不可用判定 — 见 dx11_context.h 声明处注释。
// 粘滞缓存: 环境进程内不变。
bool dx11DCompUnavailable() {
    static int s_cached = -1;
    if (s_cached < 0) {
        const char* e = fcc::envGet("FCC_DCOMP_UNAVAILABLE");
        s_cached = (e && *e == '1') ? 1 : (fccRunningUnderWine() ? 1 : 0);
        if (s_cached)
            LOGW("[DX11] DComp不可用(%s): 呈现降级 — 不创建合成交换链/DComp对象\n",
                     (e && *e == '1') ? "FCC_DCOMP_UNAVAILABLE=1"
                                      : "wine dcomp stub");
    }
    return s_cached == 1;
}

// (#2354) 慢GPU迟滞锁存 — 见 dx11SlowGpuAdapt 声明处注释。
// 旧版 7 处消费者裸比较 presentedFps∈(0.1,45): pFps 跨 45 抖动(重载自激
// 振荡/启动瞬时低谷 17fps)时每帧翻转 → skyLo 1/4↔1/2 分率、march sp
// 25↔100、节流 10↔60Hz 反复跳变 = 分辨率低+疯狂闪烁(epyc 4K 实测)。
static double s_sgaStartT = -1.0;
static double s_sgaLastQT = -1.0;
static double s_sgaEma = 60.0;
static double s_sgaBelowAt = -1.0, s_sgaAboveAt = -1.0, s_sgaLatchedAt = -1.0;
static bool s_sgaLatched = false;

void dx11SlowGpuAdaptReset() {
    // 手动档位切换: 重置回未锁存重新评估(EMA 重播种 60)
    s_sgaLatched = false;
    s_sgaBelowAt = s_sgaAboveAt = s_sgaLatchedAt = -1.0;
    s_sgaEma = 60.0;
    s_sgaLastQT = -1.0;
}

bool dx11SlowGpuAdapt() {
    const double now = platformGetTime();
    if (s_sgaStartT < 0.0) s_sgaStartT = now;
    if (now - s_sgaStartT < 3.0) {   // 启动宽限 12s→3s (#3074): 编译/JIT 已由
                                      // #2228 闸+dispatch 预算闸分帧保帧率, 长宽
                                      // 限期反而让开图后慢帧期(风主"前10秒卡顿
                                      // "+90fps 稳态)迟迟不触发降分 — 违反"1秒
                                      // 内到达 150fps"令。3s 只挡首图装载风暴。
        s_sgaEma = 60.0;
        s_sgaLastQT = now;
        return false;
    }
    const double fps = g_dx11.presentedFps;
    if (fps > 0.5) {   // 有效呈现采样(静止残留 0 不采)
        const double dt = s_sgaLastQT > 0.0 ? fmin(now - s_sgaLastQT, 1.0) : 0.016;
        s_sgaEma += (fps - s_sgaEma) * (1.0 - exp(-dt / 0.5));   // EMA τ=0.5s (#3074: 2s→0.5s
    }                                                            // 加速收敛 — 风主令"1秒内到达
    s_sgaLastQT = now;                                           // 150fps", 90fps 级稳态 2s 内
                                                                 // 收敛进锁存判定)
    if (s_sgaLatched) {
        if (s_sgaEma >= 140.0) {  // (#3074) 原阈值55(半分RT iGPU档) — 锁存线
                                  // 提到95后 55 解除线会在降分恢复的 100fps 级
                                  // 场景立即满足 → 15s 解除→回全分→再锁存 =
                                  // 分辨率阶跃振荡。提到140: 降分后须真正达标
                                  // (≥150fps 级) 才回全分, 迟滞带 95↔140;
                                  // 持续 15s→3s(配合τ=0.5快速恢复, 迟滞带
                                  // 45fps 足防振荡)。
            if (s_sgaAboveAt < 0.0) s_sgaAboveAt = now;
            if (now - s_sgaAboveAt >= 3.0 && now - s_sgaLatchedAt >= 60.0) {
                s_sgaLatched = false;
                s_sgaBelowAt = s_sgaAboveAt = -1.0;
                LOGI("[slowGpu] 解除慢GPU锁存(EMA=%.1f, 恢复全分辨率/帧率)\n",
                         s_sgaEma);
            }
        } else {
            s_sgaAboveAt = -1.0;
        }
    } else {
        if (s_sgaEma < 95.0) {   // (#3074 风主令#15564: 150fps 达标线) 原阈值30
                                  // (iGPU 级慢) 对 90fps 级真 GPU 高特效场景永不
                                  // 触发 → 海洋半分/skyLo/march 降档链全部不生效,
                                  // 4K 高特效稳态 GPU~11ms=90fps 不达标。95:
                                  // EMA<95(90fps 场景覆盖, 正常 100+ 不误伤)
                                  // 持续 1s 锁存(原 4s; 配合 τ=0.5 加速, 开图
                                  // 满载 ~2s 内降分生效); 解除 140 持续 3s。
            if (s_sgaBelowAt < 0.0) s_sgaBelowAt = now;
            if (now - s_sgaBelowAt >= 1.0) {
                s_sgaLatched = true;
                s_sgaLatchedAt = now;
                s_sgaAboveAt = -1.0;
                LOGW("[slowGpu] 锁存慢GPU模式(EMA=%.1f 持续1s, "
                         "现仅诊断——渲染降分链已撤销(02b43c67b), "
                         "High档恒全分辨率)\n", s_sgaEma);
            }
        } else {
            s_sgaBelowAt = -1.0;
        }
    }
    return s_sgaLatched;
}

// (#3074) 慢帧分级 — 严重档(EMA<30, iGPU 级慢): 粒子频率降半等动效级
// 降档专用; 95 级锁存(150fps 达标线)已无渲染降分消费(半分撤销
// 02b43c67b/skyLo 裁定禁用/march 追赶归出图链), 仅诊断与锁存评估;
// 动效不随 95 级锁存变化 — 否则 90fps 级真 GPU 高特效场景粒子动效被
// 误减半(风主 #2354 已否决"全部机器粒子动效减半")。
bool dx11SlowGpuAdaptSevere() { return s_sgaEma < 30.0; }

bool dx11IsBasicRenderDriver() {
    // 纯硬件判定(纯VM/软件适配器) — (#2354风主令) iGPU门控分支已删:
    // 真GPU机恒 DComp 透明呈现+完整特效引擎(与NVIDIA机同流程), 特效档位
    // 由用户/aq自适应管理; 旧 fx==0→HWND+fastRenderMode 路径在真GPU上
    // =SLWA(255)不透明整窗黑屏+特效禁用("带GPU的电脑不如无GPU虚拟机",
    // 风主实测怒斥), fx=0的轻负载在 DComp 上本身即流畅(0.33.78安装版
    // 同构实证)。
    static int s_cached = -1;  // 1=是(粘滞); -1/0=未定 — 负解不缓存: 配置加载前
                               // (gen_warmup等)求值会把默认档误锁, 只提交正解
    if (s_cached == 1) return true;
    if (dx11IsWarpSoftwareAdapter()) {
        s_cached = 1;
        return true;
    }
    s_cached = 0;
    return false;
}

// (#2354/#11095) 纯软件适配器判定(WARP/BasicRenderDriver/进程内无任何真实
// 硬件适配器) — 呈现分叉判据: true=readback+UPLW(1.33.32级流畅基准, WARP=
// CPU光栅器, 像素数据本来就在CPU侧, 回读无GPU回传惩罚, 风主钦定); false=
// 真硬件机(fastRenderMode=iGPU门控命中) → swapchain Present 纯GPU零回读。
// 与 dx11IsBasicRenderDriver 的 VM 检测同源, 正解粘滞缓存独立。
bool dx11IsWarpSoftwareAdapter() {
    static int s_cached = -1;   // 1=VM(粘滞); 0=真硬件(粘滞 — 适配器拓扑
                                // 进程内不变, 负解也锁); -1=未定(仅dxgi.dll/
                                // 工厂创建失败这类瞬态不锁, 下次重试)
    if (s_cached >= 0) return s_cached == 1;

    bool isVM = false;
    typedef HRESULT(WINAPI* PFN_CreateDXGIFactory1)(REFIID, void**);
    HMODULE dxgi = GetModuleHandleW(L"dxgi.dll");
    if (!dxgi) dxgi = LoadLibraryW(L"dxgi.dll");
    PFN_CreateDXGIFactory1 pCreateFactory = dxgi
        ? (PFN_CreateDXGIFactory1)GetProcAddress(dxgi, "CreateDXGIFactory1")
        : nullptr;
    if (pCreateFactory) {
        IDXGIFactory1* factory = nullptr;
        if (SUCCEEDED(pCreateFactory(__uuidof(IDXGIFactory1), (void**)&factory)) && factory) {
            IDXGIAdapter1* adapter = nullptr;
            if (SUCCEEDED(factory->EnumAdapters1(0, &adapter)) && adapter) {
                DXGI_ADAPTER_DESC1 desc = {};
                if (SUCCEEDED(adapter->GetDesc1(&desc))) {
                    if (isMicrosoftSoftwareAdapter(desc))
                        isVM = true;
                    char name[128] = {};
                    WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name,
                                        sizeof(name), nullptr, nullptr);
                    LOGD("[DX11] 适配器0: ven=0x%04X %s%s\n", desc.VendorId, name,
                             isVM ? " (VM/BasicRenderDriver→HWND兼容模式)" : "");
                }
                adapter->Release();
            }
            factory->Release();
        }
        // (#2220v3) 加固: 适配器0未命中(枚举异常/瞬态)时全枚举兜底 — 进程内
        // 不存在任何真实硬件适配器(全微软软件/0适配器) 同样判 VM。
        if (!isVM) {
            IDXGIAdapter1* real = dx11FindRealHardwareAdapter();
            if (!real) {
                isVM = true;
                LOGW("[DX11] 无真实硬件适配器(全软件/枚举异常) → VM/软件渲染\n");
            } else {
                real->Release();
            }
        }
        // 枚举链完成 = 拓扑事实确定 → 粘滞(含负解)。dx11Present 每帧调用
        // 本函数(#2354呈现分叉): 负解不锁=真GPU机每帧 CreateDXGIFactory+
        // 全枚举+日志行(b11b6fb47回归, xin实测60条/s日志洪水+hot path开销)。
        s_cached = isVM ? 1 : 0;
    }
    return isVM;
}

// ============================================================================
// 用户 GPU preference 检测 — Windows 图形设置(显示→显卡)per-app 指定
// 注册表 HKCU\Software\Microsoft\DirectX\UserGpuPreferences:
//   "<exe完整路径>" = "SpecificAdapter=10DE&1E04&37C41458;GpuPreference=1073741824;"
// SpecificAdapter(指定特定卡, Win11新UI) 或 GpuPreference=1省电/2高性能(旧UI)
// 为用户显式选择。该机制把指定卡重排到 DXGI 枚举 index0（并注入虚拟
// 输出标记 primary），D3D11CreateDevice(nullptr) 随之落在指定卡上。
// ============================================================================
bool dx11HasUserGpuPreference() {
    static int s_cached = -1;   // -1=未检测 0=否 1=是
    if (s_cached >= 0) return s_cached != 0;
    bool explicitGpu = false;
    wchar_t exePath[1024] = {};
    if (GetModuleFileNameW(nullptr, exePath, 1024)) {
        HKEY hKey = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER,
                          L"Software\\Microsoft\\DirectX\\UserGpuPreferences",
                          0, KEY_READ, &hKey) == ERROR_SUCCESS) {
            wchar_t val[512] = {};
            DWORD size = sizeof(val);   // bytes
            if (RegQueryValueExW(hKey, exePath, nullptr, nullptr,
                                 (LPBYTE)val, &size) == ERROR_SUCCESS) {
                val[511] = 0;           // 防 REG_SZ 非 NUL 结尾
                // SpecificAdapter=VEN&DEV&SUBSYS → 指定特定卡(值非空才有效)
                const wchar_t* sa = wcsstr(val, L"SpecificAdapter=");
                if (sa && sa[16] != L';' && sa[16] != 0) explicitGpu = true;
                // GpuPreference=1省电/2高性能 → 显式档位; 0=系统自动(不算)
                const wchar_t* gp = wcsstr(val, L"GpuPreference=");
                if (gp) {
                    unsigned v = 0;
                    if (swscanf_s(gp + 14, L"%u", &v) == 1 && (v == 1 || v == 2))
                        explicitGpu = true;
                }
            }
            RegCloseKey(hKey);
        }
    }
    if (explicitGpu)
        LOGD("[DX11] 图形设置GPU preference已检出 → 设备遵循系统默认适配器\n");
    s_cached = explicitGpu ? 1 : 0;
    return explicitGpu;
}

const char* dx11DeviceAdapterName() { return g_dx11.deviceAdapterName; }

// (#2354 风主18:50令) Intel全线quad回退判据 — 见 dx11_context.h 头注。
// 结果粘滞缓存; 设备创建前 deviceVendorId=0 恒 false(创建后 quad 条件才消费)。
bool dx11IsIntelGpu() {
    static int v = -1;
    if (v < 0) {
        v = 0;
        if (g_dx11.deviceVendorId == 0x8086) {
            v = 1;
            // 逃生门: 诊断/Arc 强GPU用户 opt-in 恢复 mesh 布料变形路径
            if (const char* e = fcc::envGet("FCC_INTEL_MESH"))
                if (*e == '1') v = 0;
        }
    }
    return v != 0;
}

// (2026-11-01 事务#2544) FCC_FORCE_QUAD=1 逃生门 — 仅对未实证厂商(非
// 0x10DE/0x8086/0x1002, 即国产卡等)生效: 实机发现 VS 读 deform buffer
// 数据错乱(参照 Intel #2354 同类驱动缺陷: 图片裂2×2四块)时强制 quad
// 路径(无 deform 绑定=显示正确优先)。三大厂已有各自 mesh/quad 判定不受
// 影响。结果粘滞缓存; 设备创建前恒 false。
bool dx11ForceQuadRender() {
    static int v = -1;
    if (v < 0) {
        v = 0;
        if (g_dx11.deviceVendorId != 0x10DE &&  // NVIDIA
            g_dx11.deviceVendorId != 0x8086 &&  // Intel
            g_dx11.deviceVendorId != 0x1002 &&  // AMD
            g_dx11.deviceVendorId != 0) {
            const char* e = fcc::envGet("FCC_FORCE_QUAD");
            if (e && *e == '1') v = 1;
        }
    }
    return v != 0;
}

const char* dx11CurrentGlRenderer() {
    typedef const char* (*PFN_glGetString_)(unsigned int);
    static PFN_glGetString_ p = nullptr;
    if (!p) {
        HMODULE ogl = GetModuleHandleW(L"opengl32.dll");
        if (!ogl) ogl = LoadLibraryW(L"opengl32.dll");
        p = ogl ? (PFN_glGetString_)GetProcAddress(ogl, "glGetString") : nullptr;
    }
    return p ? (const char*)p(0x1F01 /*GL_RENDERER*/) : nullptr;
}

bool dx11GlSameAdapter(const char* glRenderer) {
    return glgpr::sameAdapter(glRenderer, g_dx11.deviceAdapterName);
}

// ============================================================================
// 显示适配器选择 — 设备应建在持有显示输出的GPU上
// D3D11CreateDevice(nullptr)=适配器0; 多卡时若适配器0无任何显示输出而显示器
// 接在另一块GPU上, DWM 需跨卡合成呈现(固定开销, 4K约数ms/帧, GPU被灌满)。
// 规则: 适配器0持有任一显示输出(笔记本Optimus等正常拓扑)→维持默认不变;
//       否则选持有主显示器(MonitorFromPoint(0,0))的硬件适配器。
// 例外: 用户图形设置GPU preference(见 dx11HasUserGpuPreference)时适配器0
//       即用户指定卡(系统已重排), 完全尊重 — 本函数的"切主显示器卡"优化
//       会把设备覆盖回显示卡(即"设置2080Ti仍用4090D渲染"bug)。
// 返回已AddRef的适配器(调用方Release); nullptr=维持默认。
// ============================================================================
static IDXGIAdapter1* pickDisplayAdapter() {
    // 用户显式指定 GPU → 系统已把指定卡重排到适配器0(且 D3D 默认设备
    // 落在该卡), 本函数的跨卡优化交还显示卡会覆盖用户选择 → 尊重默认
    if (dx11HasUserGpuPreference()) return nullptr;

    typedef HRESULT(WINAPI* PFN_CreateDXGIFactory1)(REFIID, void**);
    HMODULE dxgi = GetModuleHandleW(L"dxgi.dll");
    if (!dxgi) dxgi = LoadLibraryW(L"dxgi.dll");
    PFN_CreateDXGIFactory1 pCreateFactory = dxgi
        ? (PFN_CreateDXGIFactory1)GetProcAddress(dxgi, "CreateDXGIFactory1")
        : nullptr;
    if (!pCreateFactory) return nullptr;
    IDXGIFactory1* factory = nullptr;
    if (FAILED(pCreateFactory(__uuidof(IDXGIFactory1), (void**)&factory)) || !factory)
        return nullptr;

    HMONITOR primary = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    bool adapter0HasOutput = false;          // 适配器0持有输出→维持默认
    IDXGIAdapter1* primaryOwner = nullptr;   // 持有主显示器的硬件适配器
    IDXGIAdapter1* adapter = nullptr;
    for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 adesc = {};
        adapter->GetDesc1(&adesc);
        bool software = (adesc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ||
                        adesc.VendorId == 0x1414;  // 微软软件适配器
        bool ownsPrimary = false;
        IDXGIOutput* output = nullptr;
        for (UINT j = 0; adapter->EnumOutputs(j, &output) != DXGI_ERROR_NOT_FOUND; ++j) {
            DXGI_OUTPUT_DESC odesc = {};
            if (SUCCEEDED(output->GetDesc(&odesc)) && odesc.Monitor) {
                if (i == 0) adapter0HasOutput = true;
                if (odesc.Monitor == primary) ownsPrimary = true;
            }
            output->Release();
        }
        if (!software && ownsPrimary && !primaryOwner) {
            primaryOwner = adapter;  // 转移引用, 不Release
            break;
        }
        adapter->Release();
    }
    factory->Release();
    if (adapter0HasOutput && primaryOwner) {  // 适配器0正常带输出→维持默认
        primaryOwner->Release();
        return nullptr;
    }
    if (primaryOwner) {
        DXGI_ADAPTER_DESC1 d = {};
        primaryOwner->GetDesc1(&d);
        char name[128] = {};
        WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, name,
                            sizeof(name), nullptr, nullptr);
        LOGI("[DX11] 设备改用显示适配器: %s (适配器0无输出, 消除跨卡合成)\n", name);
    }
    return primaryOwner;
}

// ============================================================================
// 渲染目标卡的真实活动显示器原点 — GL 上下文跟随渲染卡的路由信息
// 目标卡 = pickDisplayAdapter() 裁定(含 GPU preference 尊重)结果; nullptr
// 时=适配器0。GL 隐藏窗口创建在该卡活动显示器坐标上时窗口 DC 绑定该卡
// (原生 WGL 无跨卡选择 API, NVIDIA 新驱动已移除 WGL_NV_gpu_affinity,
// 显示器路由是 GL 与渲染卡对齐的唯一途径, 见 gl_gpu_route.h)。
// ============================================================================
bool dx11RenderAdapterMonitorOrigin(LONG* x, LONG* y) {
    if (!x || !y) return false;
    *x = *y = 0;
    typedef HRESULT(WINAPI* PFN_CreateDXGIFactory1)(REFIID, void**);
    HMODULE dxgi = GetModuleHandleW(L"dxgi.dll");
    if (!dxgi) dxgi = LoadLibraryW(L"dxgi.dll");
    PFN_CreateDXGIFactory1 pCreateFactory = dxgi
        ? (PFN_CreateDXGIFactory1)GetProcAddress(dxgi, "CreateDXGIFactory1")
        : nullptr;
    if (!pCreateFactory) return false;
    IDXGIFactory1* factory = nullptr;
    if (FAILED(pCreateFactory(__uuidof(IDXGIFactory1), (void**)&factory)) || !factory)
        return false;

    // 目标卡: 用户 preference → 适配器0; 否则 pickDisplayAdapter 结果,
    // 其 nullptr(维持默认)同样=适配器0
    IDXGIAdapter1* target = dx11HasUserGpuPreference()
                                ? nullptr
                                : pickDisplayAdapter();
    if (!target) {
        if (FAILED(factory->EnumAdapters1(0, &target)) || !target) {
            factory->Release();
            return false;
        }
    }
    DXGI_ADAPTER_DESC1 desc = {};
    BOOL ok = SUCCEEDED(target->GetDesc1(&desc)) && desc.Description[0];
    target->Release();
    factory->Release();
    if (!ok) return false;
    char name[128] = {};
    WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name,
                        sizeof(name) - 1, nullptr, nullptr);
    return glgpr::adapterMonitorOrigin(name, x, y);
}



// ============================================================================
// 异步设备创建（与窗口创建并行执行）
// ============================================================================
#include <thread>
#include <atomic>
#include "platform_win32.h"  // gpuInitLockAcquire/Release (GPU驱动初始化串行锁)

// (#2345) 启动设备创建耗时记录 — main 首行的同步创建早于 logger 就绪，
// dbgPrint 被 --debug 开关丢弃 = "启动2秒"类投诉无据可查(历史 #9640/#2233
// 实测: 无争用421ms, 他进程满载时1.4~9.1s)。记录全局供 main 在 logger
// 就绪后补打印，与后续启动分项计时拼出完整画像。
double g_fccDevCreateMs = -1;     // D3D11CreateDevice 实测耗时(ms)
double g_fccDevLockWaitMs = -1;   // GPU 初始化串行锁等待(ms)
double g_fccDevPickMs = -1;       // (#2345) 适配器枚举/选择耗时(ms), 细分诊断

static std::atomic<bool> s_deviceCreating{false};
static std::atomic<bool> s_deviceCreated{false};

// (#2220) 设备实际特性级别 — 异步/同步创建成功时记录; dx11Init 据此对
// FL<11_0(不支持DX11, 如仅DX10老GPU)强制快速渲染模式(特效级别=无)
static std::atomic<D3D_FEATURE_LEVEL> s_deviceFL{D3D_FEATURE_LEVEL_11_0};
// #9640: D3D设备创建结束事件(manual-reset, 成败均set) — 粒子worker的GL链
// 等此事件后再取GPU初始化锁, 保证进程内 D3D先/GL后 严格有序: 消除两者在
// NV驱动全局锁上的同进程互踢交错(实测互踢下DX11 1.3-2.1s随机波动+
// CreateWindow 1.2-2.7s, AI推理负载下放大到十几秒且桌面忙碌)。出图链
// (dx11WaitDevice→SwapChain)只等D3D, 不再被GL拖累。
static HANDLE s_d3dCreateDone = nullptr;

static void ensureD3dDoneEvent() {
    if (!s_d3dCreateDone)
        s_d3dCreateDone = CreateEventW(nullptr, TRUE, FALSE, nullptr);
}
static void signalD3dCreateDone() {
    ensureD3dDoneEvent();
    SetEvent(s_d3dCreateDone);
}

void dx11WaitD3dCreateDone(DWORD timeoutMs) {
    ensureD3dDoneEvent();
    WaitForSingleObject(s_d3dCreateDone, timeoutMs);
}

// #2343: 主设备创建是否进行中 — 无头路径(--gen-thumb等)从未发起创建,
// d3dCreateDone事件永不置位; 消费方(gpu_scene worker)据此跳过等待,
// 仅在创建真正进行中才等(避免与主设备并发D3D创建互踢)。
bool dx11DeviceCreatePending() {
    return s_deviceCreating.load(std::memory_order_acquire);
}

// (#2345) 主D3D设备是否已就绪 — WARP首图先行据此判断NV设备状态
bool dx11DeviceCreated() {
    return s_deviceCreated.load(std::memory_order_acquire);
}
// ============================================================================
// (#2281 C2) 弱 iGPU 建着色器对象错峰门 — 见 dx11_context.h 声明处说明。
// 设计: 包装 g_dx11.device 为转发器(设备唯一创建口=createDeviceLocked,
// 运行期/gen 两路共用), 全部 Create*Shader/InputLayout 过进程级门, 其余
// 方法原样转发 → 零调用点修改、全覆盖、后续新增代码不可能绕过。
// ============================================================================
static std::mutex       s_gateMtx;           // 串行化所有建着色器对象调用
static double           s_gateLastMs = 0.0;  // 上次建对象耗时(>kGateJitMs=发生过驱动JIT)
// (事务#2544) 摘除机制引入运行期写入 → atomic: gate()入口无锁fast-path读
// 与锁内摘除写并发安全(relaxed足够: 单向false→true→false, 直通语义无跨变量依赖)
static std::atomic<bool> s_gateEnabled{false};
static int              s_gateCount = 0;     // 过门次数(诊断)
static double           s_gateSleepMs = 0.0; // 累计错峰sleep(诊断)
static int              s_gateSub10 = 0;     // 连续(<10ms)快速创建计数(自适应摘除)
static constexpr double kGateJitMs = 10.0;   // 超过=判定驱动JIT刚发生
static constexpr double kGateMaxGapMs = 80.0;
static constexpr int    kGateRetireAfter = 512;  // 摘除阈值: 全量shader家族规模

void dx11ShaderCreateGateStats(int* gatedCreates, double* sleepMs,
                               double* lastCreateMs) {
    std::lock_guard<std::mutex> lk(s_gateMtx);
    if (gatedCreates) *gatedCreates = s_gateCount;
    if (sleepMs)      *sleepMs = s_gateSleepMs;
    if (lastCreateMs) *lastCreateMs = s_gateLastMs;
}

// ============================================================================
// (#2281 leak-audit) D3D 资源创建累计计数 — 泄漏定位探针。
// 稳态(无档位切换/无resize/无热重载)下任何 Create* 计数持续增长
// = 存在每帧创建不释放的泄漏点。弱 iGPU(Intel)驱动给每个 D3D 对象
// 分配内核句柄+VA, 泄漏在 xin(UHD620)上表现为 VA/内存持续增长直至
// igc64.dll 崩溃; NVIDIA 上对象表膨胀同样有代价。计数器为原子累加,
// 经 perf/stats 的 d3dCreates 字段暴露, 两次采样差值即创建速率。
// ============================================================================
static std::atomic<uint64_t> s_d3dCreates[13] = {};
void dx11DeviceCreateAudit(uint64_t out[13]) {
    for (int i = 0; i < 13; i++) out[i] = s_d3dCreates[i].load(std::memory_order_relaxed);
}

// (#13762/#2808v4) 渲染线程安全版: 栈帧只抓RVA入无锁环形缓冲 —
// 零符号化/零IO/零动态加载。(v2/v3事故教训: 渲染线程dbghelp并发
// SymInitialize invade=TRUE, dbghelp非线程安全+loader lock交叉 →
// 渲染线程死锁画面冻结#13782, #2804回退v0.37.21。) 离线解析链:
// /rpc/perf/d3dtrace 导出 %TEMP%\fcc_d3dtrace.log(rpc线程做IO+模块名),
// 再用 fcc.map 符号化(temp/parse_map.py, 14:48已验证work)。
struct D3dTraceRec {
    std::atomic<uint32_t> seq;   // 0=写入中 1=就绪(覆盖前先归0)
    uint32_t tid;
    uint64_t tick;
    uint32_t kindTag;            // kind前4字节
    uint32_t n;
    void* frames[12];
};
static D3dTraceRec s_traceRing[4096];
static std::atomic<uint64_t> s_traceHead{0};
static void dx11TraceStack(const char* kind) {
    uint64_t i = s_traceHead.fetch_add(1, std::memory_order_relaxed);
    D3dTraceRec& r = s_traceRing[i & 4095];
    r.seq.store(0, std::memory_order_relaxed);
    r.tick = GetTickCount64();
    r.tid = GetCurrentThreadId();
    memcpy(&r.kindTag, kind, 4);
    r.n = CaptureStackBackTrace(2, 12, r.frames, nullptr);
    r.seq.store(1, std::memory_order_release);
}
// 导出(仅非渲染线程调用): 环形缓冲→文本(格式与parse_map.py兼容);
// 模块名/IO均在调用线程做。返回写出条数(-1=文件打不开)。
int dx11TraceDump(const wchar_t* path) {
    if (!path) return -1;
    FILE* f = fcc::wfopen(path, L"wb");
    if (!f) return -1;
    const uint64_t head = s_traceHead.load(std::memory_order_relaxed);
    const uint64_t start = head > 4096 ? head - 4096 : 0;
    int written = 0;
    for (uint64_t i = start; i < head; i++) {
        D3dTraceRec& r = s_traceRing[i & 4095];
        if (r.seq.load(std::memory_order_acquire) != 1) continue;
        char kind5[5] = {};
        memcpy(kind5, &r.kindTag, 4);
        fprintf(f, "[d3dtrace] #%llu tid=%lu tick=%llu %s:\n",
                (unsigned long long)i, r.tid, (unsigned long long)r.tick,
                kind5);
        for (uint32_t k = 0; k < r.n && k < 12; k++) {
            void* a = r.frames[k];
            HMODULE m = nullptr;
            if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                    GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                    (LPCWSTR)a, &m) && m) {
                wchar_t wmod[MAX_PATH] = {};
                GetModuleFileNameW(m, wmod, MAX_PATH);
                const wchar_t* base = wcsrchr(wmod, L'\\');
                base = base ? base + 1 : wmod;
                char mod[64] = "?";
                WideCharToMultiByte(CP_UTF8, 0, base, -1, mod, sizeof mod,
                                    nullptr, nullptr);
                fprintf(f, "  %s+0x%llx (%p)\n", mod,
                        (unsigned long long)((uintptr_t)a - (uintptr_t)m), a);
            } else {
                fprintf(f, "  %p\n", a);
            }
        }
        written++;
    }
    fclose(f);
    return written;
}
// (#2808) 采样: 启动期前8000次每16抽1(覆盖初始化链); env FCC_D3DTRACE=t/s
// 持续模式每kind每秒限4条 — churn≈88/s防刷盘; env首次调用时读一次。
static bool dx11TraceOn(char k) {
    static std::atomic<uint64_t> s_n{0};
    uint64_t i = s_n.fetch_add(1, std::memory_order_relaxed);
    if (i < 8000 && (i & 15) == 0) return true;
    static std::atomic<int> s_k{0};
    static std::atomic<bool> s_envDone{false};
    if (!s_envDone.load(std::memory_order_acquire)) {
        const char* e = fcc::envGet("FCC_D3DTRACE");
        if (e && *e) s_k.store(*e, std::memory_order_release);
        s_envDone.store(true, std::memory_order_release);
    }
    if (s_k.load(std::memory_order_acquire) != k) return false;
    static std::atomic<ULONGLONG> s_sec[2]{};
    static std::atomic<int> s_cnt[2]{};
    const int idx = (k == 's');
    const ULONGLONG sec = GetTickCount64() / 1000;
    if (s_sec[idx].load(std::memory_order_relaxed) != sec) {
        s_sec[idx].store(sec, std::memory_order_relaxed);
        s_cnt[idx].store(0, std::memory_order_relaxed);
    }
    return s_cnt[idx].fetch_add(1, std::memory_order_relaxed) < 4;
}

// 签名逐条对照 Windows SDK 10.0.26100.0 um/d3d11.h ID3D11Device(14303-14441行),
// `override` 提供编译期逐位校验 — 任何漂移直接编译失败而非运行期错位。
class FccPacedDevice : public ID3D11Device {
public:
    explicit FccPacedDevice(ID3D11Device* real) : m_real(real) {}
    ~FccPacedDevice() { if (m_real) m_real->Release(); }
    FccPacedDevice(const FccPacedDevice&) = delete;
    FccPacedDevice& operator=(const FccPacedDevice&) = delete;

    // ---- IUnknown: 本体接口返自身(保 COM 识别一致), 其余转发 real ----
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D11Device)) {
            *ppv = static_cast<ID3D11Device*>(this);
            AddRef();
            return S_OK;
        }
        return m_real->QueryInterface(riid, ppv);   // IDXGIDevice/Device1..5 等
    }
    ULONG STDMETHODCALLTYPE AddRef() override {
        return m_refs.fetch_add(1, std::memory_order_relaxed) + 1;
    }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG n = m_refs.fetch_sub(1, std::memory_order_acq_rel);
        if (n == 1) { delete this; return 0; }
        return n - 1;
    }

    // ---- ID3D11Device: 全部转发; 建着色器对象 8 方法过门 ----
    // (#2281 leak-audit) Create* 累计计数(稳态非零=泄漏嫌疑)
    HRESULT STDMETHODCALLTYPE CreateBuffer(const D3D11_BUFFER_DESC* pDesc, const D3D11_SUBRESOURCE_DATA* pInitialData, ID3D11Buffer** ppBuffer) override
        { ++s_d3dCreates[0]; return m_real->CreateBuffer(pDesc, pInitialData, ppBuffer); }
    HRESULT STDMETHODCALLTYPE CreateTexture1D(const D3D11_TEXTURE1D_DESC* pDesc, const D3D11_SUBRESOURCE_DATA* pInitialData, ID3D11Texture1D** ppTexture1D) override
        { ++s_d3dCreates[1]; return m_real->CreateTexture1D(pDesc, pInitialData, ppTexture1D); }
    HRESULT STDMETHODCALLTYPE CreateTexture2D(const D3D11_TEXTURE2D_DESC* pDesc, const D3D11_SUBRESOURCE_DATA* pInitialData, ID3D11Texture2D** ppTexture2D) override
        { ++s_d3dCreates[2]; if (dx11TraceOn('t')) dx11TraceStack("tex2d"); return m_real->CreateTexture2D(pDesc, pInitialData, ppTexture2D); }
    HRESULT STDMETHODCALLTYPE CreateTexture3D(const D3D11_TEXTURE3D_DESC* pDesc, const D3D11_SUBRESOURCE_DATA* pInitialData, ID3D11Texture3D** ppTexture3D) override
        { ++s_d3dCreates[3]; return m_real->CreateTexture3D(pDesc, pInitialData, ppTexture3D); }
    HRESULT STDMETHODCALLTYPE CreateShaderResourceView(ID3D11Resource* pResource, const D3D11_SHADER_RESOURCE_VIEW_DESC* pDesc, ID3D11ShaderResourceView** ppSRView) override
        { ++s_d3dCreates[4]; if (dx11TraceOn('s')) dx11TraceStack("srv"); return m_real->CreateShaderResourceView(pResource, pDesc, ppSRView); }
    HRESULT STDMETHODCALLTYPE CreateUnorderedAccessView(ID3D11Resource* pResource, const D3D11_UNORDERED_ACCESS_VIEW_DESC* pDesc, ID3D11UnorderedAccessView** ppUAView) override
        { ++s_d3dCreates[5]; return m_real->CreateUnorderedAccessView(pResource, pDesc, ppUAView); }
    HRESULT STDMETHODCALLTYPE CreateRenderTargetView(ID3D11Resource* pResource, const D3D11_RENDER_TARGET_VIEW_DESC* pDesc, ID3D11RenderTargetView** ppRTView) override
        { ++s_d3dCreates[6]; return m_real->CreateRenderTargetView(pResource, pDesc, ppRTView); }
    HRESULT STDMETHODCALLTYPE CreateDepthStencilView(ID3D11Resource* pResource, const D3D11_DEPTH_STENCIL_VIEW_DESC* pDesc, ID3D11DepthStencilView** ppDepthStencilView) override
        { ++s_d3dCreates[7]; return m_real->CreateDepthStencilView(pResource, pDesc, ppDepthStencilView); }
    HRESULT STDMETHODCALLTYPE CreateInputLayout(const D3D11_INPUT_ELEMENT_DESC* pInputElementDescs, UINT NumElements, const void* pShaderBytecodeWithInputSignature, SIZE_T BytecodeLength, ID3D11InputLayout** ppInputLayout) override
        { ++s_d3dCreates[11]; return gate([&]{ return m_real->CreateInputLayout(pInputElementDescs, NumElements, pShaderBytecodeWithInputSignature, BytecodeLength, ppInputLayout); }); }
    HRESULT STDMETHODCALLTYPE CreateVertexShader(const void* pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage* pClassLinkage, ID3D11VertexShader** ppVertexShader) override
        { ++s_d3dCreates[10]; return gate([&]{ return m_real->CreateVertexShader(pShaderBytecode, BytecodeLength, pClassLinkage, ppVertexShader); }); }
    HRESULT STDMETHODCALLTYPE CreateGeometryShader(const void* pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage* pClassLinkage, ID3D11GeometryShader** ppGeometryShader) override
        { ++s_d3dCreates[10]; return gate([&]{ return m_real->CreateGeometryShader(pShaderBytecode, BytecodeLength, pClassLinkage, ppGeometryShader); }); }
    HRESULT STDMETHODCALLTYPE CreateGeometryShaderWithStreamOutput(const void* pShaderBytecode, SIZE_T BytecodeLength, const D3D11_SO_DECLARATION_ENTRY* pSODeclaration, UINT NumEntries, const UINT* pBufferStrides, UINT NumStrides, UINT RasterizedStream, ID3D11ClassLinkage* pClassLinkage, ID3D11GeometryShader** ppGeometryShader) override
        { ++s_d3dCreates[10]; return gate([&]{ return m_real->CreateGeometryShaderWithStreamOutput(pShaderBytecode, BytecodeLength, pSODeclaration, NumEntries, pBufferStrides, NumStrides, RasterizedStream, pClassLinkage, ppGeometryShader); }); }
    HRESULT STDMETHODCALLTYPE CreatePixelShader(const void* pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage* pClassLinkage, ID3D11PixelShader** ppPixelShader) override
        { ++s_d3dCreates[10]; return gate([&]{ return m_real->CreatePixelShader(pShaderBytecode, BytecodeLength, pClassLinkage, ppPixelShader); }); }
    HRESULT STDMETHODCALLTYPE CreateHullShader(const void* pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage* pClassLinkage, ID3D11HullShader** ppHullShader) override
        { ++s_d3dCreates[10]; return gate([&]{ return m_real->CreateHullShader(pShaderBytecode, BytecodeLength, pClassLinkage, ppHullShader); }); }
    HRESULT STDMETHODCALLTYPE CreateDomainShader(const void* pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage* pClassLinkage, ID3D11DomainShader** ppDomainShader) override
        { ++s_d3dCreates[10]; return gate([&]{ return m_real->CreateDomainShader(pShaderBytecode, BytecodeLength, pClassLinkage, ppDomainShader); }); }
    HRESULT STDMETHODCALLTYPE CreateComputeShader(const void* pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage* pClassLinkage, ID3D11ComputeShader** ppComputeShader) override
        { ++s_d3dCreates[10]; return gate([&]{ return m_real->CreateComputeShader(pShaderBytecode, BytecodeLength, pClassLinkage, ppComputeShader); }); }
    HRESULT STDMETHODCALLTYPE CreateClassLinkage(ID3D11ClassLinkage** ppLinkage) override
        { ++s_d3dCreates[12]; return m_real->CreateClassLinkage(ppLinkage); }
    HRESULT STDMETHODCALLTYPE CreateBlendState(const D3D11_BLEND_DESC* pBlendStateDesc, ID3D11BlendState** ppBlendState) override
        { ++s_d3dCreates[9]; return m_real->CreateBlendState(pBlendStateDesc, ppBlendState); }
    HRESULT STDMETHODCALLTYPE CreateDepthStencilState(const D3D11_DEPTH_STENCIL_DESC* pDepthStencilDesc, ID3D11DepthStencilState** ppDepthStencilState) override
        { ++s_d3dCreates[9]; return m_real->CreateDepthStencilState(pDepthStencilDesc, ppDepthStencilState); }
    HRESULT STDMETHODCALLTYPE CreateRasterizerState(const D3D11_RASTERIZER_DESC* pRasterizerDesc, ID3D11RasterizerState** ppRasterizerState) override
        { ++s_d3dCreates[9]; return m_real->CreateRasterizerState(pRasterizerDesc, ppRasterizerState); }
    HRESULT STDMETHODCALLTYPE CreateSamplerState(const D3D11_SAMPLER_DESC* pSamplerDesc, ID3D11SamplerState** ppSamplerState) override
        { ++s_d3dCreates[9]; return m_real->CreateSamplerState(pSamplerDesc, ppSamplerState); }
    HRESULT STDMETHODCALLTYPE CreateQuery(const D3D11_QUERY_DESC* pQueryDesc, ID3D11Query** ppQuery) override
        { ++s_d3dCreates[8]; return m_real->CreateQuery(pQueryDesc, ppQuery); }
    HRESULT STDMETHODCALLTYPE CreatePredicate(const D3D11_QUERY_DESC* pPredicateDesc, ID3D11Predicate** ppPredicate) override
        { ++s_d3dCreates[8]; return m_real->CreatePredicate(pPredicateDesc, ppPredicate); }
    HRESULT STDMETHODCALLTYPE CreateCounter(const D3D11_COUNTER_DESC* pCounterDesc, ID3D11Counter** ppCounter) override
        { return m_real->CreateCounter(pCounterDesc, ppCounter); }
    HRESULT STDMETHODCALLTYPE CreateDeferredContext(UINT ContextFlags, ID3D11DeviceContext** ppDeferredContext) override
        { return m_real->CreateDeferredContext(ContextFlags, ppDeferredContext); }
    HRESULT STDMETHODCALLTYPE OpenSharedResource(HANDLE hResource, REFIID ReturnedInterface, void** ppResource) override
        { return m_real->OpenSharedResource(hResource, ReturnedInterface, ppResource); }
    HRESULT STDMETHODCALLTYPE CheckFormatSupport(DXGI_FORMAT Format, UINT* pFormatSupport) override
        { return m_real->CheckFormatSupport(Format, pFormatSupport); }
    HRESULT STDMETHODCALLTYPE CheckMultisampleQualityLevels(DXGI_FORMAT Format, UINT SampleCount, UINT* pNumQualityLevels) override
        { return m_real->CheckMultisampleQualityLevels(Format, SampleCount, pNumQualityLevels); }
    void STDMETHODCALLTYPE CheckCounterInfo(D3D11_COUNTER_INFO* pCounterInfo) override
        { m_real->CheckCounterInfo(pCounterInfo); }
    HRESULT STDMETHODCALLTYPE CheckCounter(const D3D11_COUNTER_DESC* pDesc, D3D11_COUNTER_TYPE* pType, UINT* pActiveCounters, LPSTR szName, UINT* pNameLength, LPSTR szUnits, UINT* pUnitsLength, LPSTR szDescription, UINT* pDescriptionLength) override
        { return m_real->CheckCounter(pDesc, pType, pActiveCounters, szName, pNameLength, szUnits, pUnitsLength, szDescription, pDescriptionLength); }
    HRESULT STDMETHODCALLTYPE CheckFeatureSupport(D3D11_FEATURE Feature, void* pFeatureSupportData, UINT FeatureSupportDataSize) override
        { return m_real->CheckFeatureSupport(Feature, pFeatureSupportData, FeatureSupportDataSize); }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, UINT* pDataSize, void* pData) override
        { return m_real->GetPrivateData(guid, pDataSize, pData); }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, UINT DataSize, const void* pData) override
        { return m_real->SetPrivateData(guid, DataSize, pData); }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID guid, const IUnknown* pData) override
        { return m_real->SetPrivateDataInterface(guid, pData); }
    D3D_FEATURE_LEVEL STDMETHODCALLTYPE GetFeatureLevel() override
        { return m_real->GetFeatureLevel(); }
    UINT STDMETHODCALLTYPE GetCreationFlags() override
        { return m_real->GetCreationFlags(); }
    HRESULT STDMETHODCALLTYPE GetDeviceRemovedReason() override
        { return m_real->GetDeviceRemovedReason(); }
    void STDMETHODCALLTYPE GetImmediateContext(ID3D11DeviceContext** ppImmediateContext) override
        { m_real->GetImmediateContext(ppImmediateContext); }
    HRESULT STDMETHODCALLTYPE SetExceptionMode(UINT RaiseFlags) override
        { return m_real->SetExceptionMode(RaiseFlags); }
    UINT STDMETHODCALLTYPE GetExceptionMode() override
        { return m_real->GetExceptionMode(); }

private:
    // 门: NVIDIA/强GPU直通; 否则串行+自适应间隔(上次创建>10ms=驱动JIT刚
    // 发生 → 等min(上次耗时,80ms)再建, 供驱动内部编译线程排空; 缓存命中
    // 亚毫秒零间隔)。持锁Sleep=其他建对象者同步排队, 正是错峰语义。
    // (2026-11-01 事务#2544) 自适应摘除: 连续512次创建全<10ms且从未Sleep
    // =驱动无JIT风暴(AMD新驱动/驱动成熟后的国产卡), 门退化为纯串行锁,
    // 摘除恢复#2349并行编译。任一次>10ms(JIT发生)或有过Sleep → 计数清零,
    // 弱驱动(错峰正收益方)永不摘除。
    template <typename F>
    HRESULT gate(F&& fn) {
        if (!s_gateEnabled) return fn();
        std::lock_guard<std::mutex> lk(s_gateMtx);
        if (s_gateLastMs > kGateJitMs) {
            double gap = std::min(s_gateLastMs, kGateMaxGapMs);
            if (gap >= 2.0) {
                Sleep((DWORD)gap);
                s_gateSleepMs += gap;
            }
            s_gateSub10 = 0;   // JIT发生: 重置连续快速计数
        }
        double t0 = platformGetTime();
        HRESULT hr = fn();
        s_gateLastMs = (platformGetTime() - t0) * 1000.0;
        ++s_gateCount;
        if (!s_gateEnabled) return hr;   // 上面Sleep期间他线程已摘除(锁内不会, 防御)
        if (s_gateLastMs < kGateJitMs) {
            if (++s_gateSub10 >= kGateRetireAfter && s_gateSleepMs < 1.0) {
                s_gateEnabled = false;
                LOGI("[DX11] 错峰门自适应摘除: 连续%d次创建全<%.0fms且零Sleep"
                         " — 驱动无JIT风暴, 恢复并行创建(过门%d次)\n",
                         kGateRetireAfter, kGateJitMs, s_gateCount);
            }
        } else {
            s_gateSub10 = 0;
        }
        return hr;
    }

    ID3D11Device*          m_real;
    std::atomic<ULONG>     m_refs{1};
};


ID3D11Device* dx11InstallPacedShaderGate(ID3D11Device* raw) {
    if (!raw) return raw;
    // (#2351) 软件adapter(WARP/BasicRender, win10基准机)无硬件JIT风暴, 错峰门
    // 对其纯伤害: gate持锁Sleep把#2349并行编译管线串行化(每shader+80ms) =
    // GUI安装向导分钟级才响应(风主实测"卡死"). 仅Intel/AMD实体弱GPU才错峰(#2281).
    bool softwareAdapter = false;
    {
        IDXGIDevice* dxgiDev = nullptr;
        IDXGIAdapter1* ad = nullptr;
        if (SUCCEEDED(raw->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgiDev)) &&
            dxgiDev) {
            if (SUCCEEDED(dxgiDev->GetParent(__uuidof(IDXGIAdapter1),
                                             (void**)&ad)) && ad) {
                DXGI_ADAPTER_DESC1 d = {};
                if (SUCCEEDED(ad->GetDesc1(&d)))
                    softwareAdapter = isMicrosoftSoftwareAdapter(d);
                ad->Release();
            }
            dxgiDev->Release();
        }
    }
    s_gateEnabled = !dx11HasNvidiaAdapter() && !softwareAdapter;
    LOGD("[DX11] C2建着色器错峰门: %s\n",
             s_gateEnabled ? "启用(无NVIDIA适配器)"
                           : (softwareAdapter ? "关闭(软件适配器WARP)" : "关闭(NVIDIA直通)"));
    return new FccPacedDevice(raw);   // 接管 raw 引用
}


// ============================================================================
// (#2354) D3D11 debug层诊断 — --dx-debug 开关
// 设备创建加 D3D11_CREATE_DEVICE_DEBUG + ID3D11InfoQueue 消息泵到 dbgPrint:
// 无效调用/线程违例/设备移除元凶API直接现形(win10纯VM安装器GUI死亡判读)。
// Graphics Tools 未装时带旗标创建失败 → 自动回退普通设备。
// ============================================================================
bool g_dxDebugLayer = false;   // main_dx11 argv 预扫描置位(--dx-debug)
static ID3D11InfoQueue* s_d3dInfoQueue = nullptr;
static bool s_dbgLayerActive = false;   // 实际挂上debug层(创建成功)

// 消息泵(主循环经 dx11Present 每帧调用, 内部0.5s限频; 每泵≤64条防洪水)
void dx11PumpDebugLayerLogs() {
    if (!s_d3dInfoQueue) return;
    static double s_lastPump = 0.0;
    double now = platformGetTime();
    if (s_lastPump > 0.0 && now - s_lastPump < 0.5) return;
    s_lastPump = now;
    UINT64 n = s_d3dInfoQueue->GetNumStoredMessagesAllowedByRetrievalFilter();
    if (n > 64) n = 64;
    for (UINT64 i = 0; i < n; i++) {
        SIZE_T len = 0;
        if (FAILED(s_d3dInfoQueue->GetMessageA(i, nullptr, &len)) || !len) break;
        std::vector<char> buf(len);
        D3D11_MESSAGE* m = (D3D11_MESSAGE*)buf.data();
        if (FAILED(s_d3dInfoQueue->GetMessageA(i, m, &len)) || !m->pDescription)
            break;
        LOGD("[D3D11DBG] %s\n", m->pDescription);
    }
    s_d3dInfoQueue->ClearStoredMessages();
}
static void setupDebugInfoQueue(ID3D11Device* rawDev) {
    if (!rawDev) return;
    ID3D11InfoQueue* iq = nullptr;
    if (SUCCEEDED(rawDev->QueryInterface(__uuidof(ID3D11InfoQueue),
                                         (void**)&iq)) && iq) {
        iq->SetMessageCountLimit((UINT64)-1);   // 不限存档量(泵会清)
        if (s_d3dInfoQueue) s_d3dInfoQueue->Release();
        s_d3dInfoQueue = iq;
        s_dbgLayerActive = true;
        LOGD("[DX11] debug层已激活: InfoQueue消息泵→dbgPrint\n");
    }
}

// (#2345) 轻量 VRAM dedicated 查询 — DXGI adapter desc(µs级, 进程内缓存一次)。
// 纹理缓存 VRAM 字节预算用。出图/驱逐等主线程路径禁止走 perf 快照取此值
// (epyc 实测: 其现场采样 = PDH GPU Engine 计数器首开~350ms + 全系统线程快照
// CreateToolhelp32 ~270ms，启动出图白付 600ms)。
uint64_t dx11AdapterDedicatedVram() {
    static uint64_t cached = 0;
    if (cached) return cached;
    if (!g_dx11.dxgiDevice) return 0;
    IDXGIAdapter* adapter = nullptr;
    if (FAILED(g_dx11.dxgiDevice->GetParent(__uuidof(IDXGIAdapter),
                                            (void**)&adapter)) || !adapter)
        return 0;
    DXGI_ADAPTER_DESC desc = {};
    if (SUCCEEDED(adapter->GetDesc(&desc)) && desc.DedicatedVideoMemory > 0)
        cached = (uint64_t)desc.DedicatedVideoMemory;   // 字节
    adapter->Release();
    return cached;
}

// (#2606#12285) UMA判定 — Intel核显(VendorId 0x8086)或 dedicated≤1GB 的
// 共享内存设备: "dedicated VRAM"是共享内存划扣的小假值, 纹理实际驻留系统
// 内存 → VRAM/纹理缓存预算应走启动空闲内存×2/3原则, 不得被假dedicated限死。
// 离散GPU(NVIDIA/AMD, dedicated≥2GB)返回false → 用 dedicated×0.9 真实VRAM。
bool dx11AdapterIsUMA() {
    static int cached = -1;
    if (cached >= 0) return cached != 0;
    if (!g_dx11.dxgiDevice) { cached = 0; return false; }
    IDXGIAdapter* adapter = nullptr;
    if (FAILED(g_dx11.dxgiDevice->GetParent(__uuidof(IDXGIAdapter),
                                            (void**)&adapter)) || !adapter) {
        cached = 0;
        return false;
    }
    DXGI_ADAPTER_DESC desc = {};
    bool uma = false;
    if (SUCCEEDED(adapter->GetDesc(&desc))) {
        uma = desc.VendorId == 0x8086 ||
              desc.DedicatedVideoMemory <= (1ull << 30);
    }
    adapter->Release();
    cached = uma ? 1 : 0;
    return uma;
}

// ============================================================================
// (#2354/#2361) gpuDbg — GPU 段计时基建
// D3D11 timestamp query 全异步: Begin/End 各入队一个 TIMESTAMP (End 即
// 记录, 无需 Begin 方法), DISJOINT 每帧一窗供频率换算+时钟连续性校验;
// 收割只轮询 DISJOINT (窗尾入队, 完成则窗内 timestamp 必已完成 — GPU
// 顺序执行), 一次读全槽。ring4 吸收 GPU 深队列延迟 (Intel Present 阻塞
// 85-94% 帧时间场景实测时间戳在 Present 前入队, 3 帧余量足够); 超时未
// 收割 entry 直接重置复用 (query 重入队合法, 旧数据作废, 计数不洪水)。
// 设备级错误 (GetData 失败/Disjoint=时钟跳变) entry 丢弃 — 诊断值不死等。
// ============================================================================
namespace {
struct GpuDbgEntry {
    ID3D11Query* dj = nullptr;             // 每帧 DISJOINT 频率窗
    ID3D11Query* tb[GPU_DBG_SLOTS] = {};   // 段首 timestamp
    ID3D11Query* te[GPU_DBG_SLOTS] = {};   // 段尾 timestamp
    uint8_t st[GPU_DBG_SLOTS] = {};        // 0=空 1=begun 2=ended
    bool djBegun = false;                  // 本帧窗已 Begin
    bool closed = false;                   // 窗已 End (帧界), 待收割
    bool collected = false;                // 已收割/已丢弃
};
GpuDbgEntry s_gpuDbgRing[GPU_DBG_RING];
int s_gpuDbgWr = 0;                 // 当前写入 entry
bool s_gpuDbgPool = false;          // query 池已建
bool s_gpuDbgFailed = false;        // CreateQuery 失败 → 永久 no-op
double s_gpuDbgMs[GPU_DBG_SLOTS];
unsigned s_gpuDbgDropped = 0;  // ring 满重置丢帧计数
char s_gpuDbgNames[GPU_DBG_SLOTS][24] = {};
bool s_gpuDbgNamed[GPU_DBG_SLOTS] = {};

const char* kGpuDbgSlotDesc[GPU_DBG_SLOTS] = {
    "particle_render", "fxaa", "sb_solver", "water_sim",
    "sky_micro", "atmos_comp", "rplSim", "rplRend",
    "sky_light", "sky_sky", "holdCap", "composite", "imgui", "ocRend",
};

struct GpuDbgMsInit {
    GpuDbgMsInit() { for (int i = 0; i < GPU_DBG_SLOTS; i++) s_gpuDbgMs[i] = -1.0; }
};
static GpuDbgMsInit s_gpuDbgMsInit;

void gpuDbgReleasePool() {
    for (auto& e : s_gpuDbgRing) {
        if (e.dj) { e.dj->Release(); e.dj = nullptr; }
        for (int i = 0; i < GPU_DBG_SLOTS; i++) {
            if (e.tb[i]) { e.tb[i]->Release(); e.tb[i] = nullptr; }
            if (e.te[i]) { e.te[i]->Release(); e.te[i] = nullptr; }
        }
        memset(e.st, 0, sizeof e.st);
        e.djBegun = e.closed = e.collected = false;
    }
    s_gpuDbgPool = s_gpuDbgFailed = false;
    s_gpuDbgWr = 0;
}
}  // namespace

void gpuDbgRegister(int slot, const char* name) {
    if (slot < 0 || slot >= GPU_DBG_SLOTS || !name) return;
    if (s_gpuDbgNamed[slot]) return;   // 幂等
    s_gpuDbgNamed[slot] = true;
    strncpy_s(s_gpuDbgNames[slot], sizeof(s_gpuDbgNames[slot]), name, _TRUNCATE);
    LOGD("[gpuDbg] slot%d 注册: %s (槽表默认名: %s)\n",
             slot, s_gpuDbgNames[slot], kGpuDbgSlotDesc[slot]);
}

void gpuDbgBegin(int slot) {
    if (slot < 0 || slot >= GPU_DBG_SLOTS || s_gpuDbgFailed ||
        !g_dx11.context)
        return;
    if (!s_gpuDbgPool) {
        // 惰性建池 (首次 Begin=主渲染线程, Create* 归 owner 铁律 #2217)
        s_gpuDbgPool = true;
        D3D11_QUERY_DESC ts = {};
        ts.Query = D3D11_QUERY_TIMESTAMP;
        D3D11_QUERY_DESC dj = {};
        dj.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
        for (auto& e : s_gpuDbgRing) {
            if (FAILED(g_dx11.device->CreateQuery(&dj, &e.dj))) {
                gpuDbgReleasePool();
                s_gpuDbgFailed = true;
                LOGW("[gpuDbg] CreateQuery(DISJOINT) 失败 → 基建禁用\n");
                return;
            }
            for (int i = 0; i < GPU_DBG_SLOTS; i++) {
                if (FAILED(g_dx11.device->CreateQuery(&ts, &e.tb[i])) ||
                    FAILED(g_dx11.device->CreateQuery(&ts, &e.te[i]))) {
                    gpuDbgReleasePool();
                    s_gpuDbgFailed = true;
                    LOGW("[gpuDbg] CreateQuery(TIMESTAMP) 失败 → 基建禁用\n");
                    return;
                }
            }
        }
        LOGI("[gpuDbg] query 池就绪: %d槽×%d环 (%d query)\n",
                 GPU_DBG_SLOTS, GPU_DBG_RING,
                 GPU_DBG_RING * (1 + GPU_DBG_SLOTS * 2));
    }
    GpuDbgEntry& e = s_gpuDbgRing[s_gpuDbgWr];
    if (!e.djBegun) {                      // 本帧首个段: 开 DISJOINT 窗
        g_dx11.context->Begin(e.dj);
        e.djBegun = true;
    }
    if (e.st[slot] == 0) {                 // 首对生效, 重复忽略
        g_dx11.context->End(e.tb[slot]);
        e.st[slot] = 1;
    }
}

void gpuDbgEnd(int slot) {
    if (slot < 0 || slot >= GPU_DBG_SLOTS || s_gpuDbgFailed ||
        !g_dx11.context)
        return;
    GpuDbgEntry& e = s_gpuDbgRing[s_gpuDbgWr];
    if (e.st[slot] == 1) {
        g_dx11.context->End(e.te[slot]);
        e.st[slot] = 2;
    }
}

void gpuDbgPoll() {
    if (s_gpuDbgFailed || !s_gpuDbgPool || !g_dx11.context) return;
    // A) 帧界: 关闭当前写入 entry 的 DISJOINT 窗, 推进 ring
    GpuDbgEntry& wr = s_gpuDbgRing[s_gpuDbgWr];
    if (wr.djBegun) {
        g_dx11.context->End(wr.dj);
        wr.closed = true;
        s_gpuDbgWr = (s_gpuDbgWr + 1) % GPU_DBG_RING;
        GpuDbgEntry& nx = s_gpuDbgRing[s_gpuDbgWr];
        if (nx.djBegun && !nx.collected) {
            // GPU 落后超 ring 深度: 该 entry 数据作废重置 (首次+每256次报告)
            s_gpuDbgDropped++;
            if (s_gpuDbgDropped == 1 || s_gpuDbgDropped % 256 == 0)
                LOGW("[gpuDbg] ring 满 (GPU落后>%d帧), 累计丢弃%u entry\n",
                         GPU_DBG_RING - 1, s_gpuDbgDropped);
        }
        nx.djBegun = nx.closed = nx.collected = false;
        memset(nx.st, 0, sizeof nx.st);
    }
    // B) 收割: 最老 entry 起, 顺序保证 S_FALSE 即后面全未完成
    for (int i = 1; i <= GPU_DBG_RING - 1; i++) {
        GpuDbgEntry& e = s_gpuDbgRing[(s_gpuDbgWr + i) % GPU_DBG_RING];
        if (!e.closed || e.collected) continue;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj;
        HRESULT hr = g_dx11.context->GetData(e.dj, &dj, sizeof dj, 0);
        if (hr == S_FALSE) return;                      // 下帧再试
        e.collected = true;
        if (FAILED(hr) || dj.Disjoint || !dj.Frequency) continue;  // 丢弃
        for (int s = 0; s < GPU_DBG_SLOTS; s++) {
            if (e.st[s] != 2) continue;
            UINT64 b = 0, t = 0;
            if (SUCCEEDED(g_dx11.context->GetData(e.tb[s], &b, sizeof b, 0)) &&
                SUCCEEDED(g_dx11.context->GetData(e.te[s], &t, sizeof t, 0))) {
                double ms = (double)(t - b) * 1000.0 / (double)dj.Frequency;
                s_gpuDbgMs[s] = ms;
                // (#2727诊断) 每槽1s聚合统计: avg/max/n 分布 — 区分"每帧都贵"
                // vs "少数帧尖峰"; FCC_GPUDBG_STAT=1 时每秒 printf 一行
                {
                    static bool s_statInit = false;
                    static bool s_statOn = false;
                    if (!s_statInit) {
                        s_statInit = true;
                        const char* ev = fcc::envGet("FCC_GPUDBG_STAT");
                        s_statOn = (ev && ev[0] == '1');
                    }
                    if (s_statOn) {
                        static double s_sum[GPU_DBG_SLOTS] = {};
                        static double s_max[GPU_DBG_SLOTS] = {};
                        static double s_min[GPU_DBG_SLOTS];
                        static int s_n[GPU_DBG_SLOTS] = {};
                        static bool s_minInit[GPU_DBG_SLOTS] = {};
                        static double s_winT = 0.0;
                        static bool s_winStarted = false;
                        static int s_totalFrames = 0;
                        if (!s_winStarted) {
                            s_winStarted = true;
                            s_winT = platformGetTime();
                            for (int k = 0; k < GPU_DBG_SLOTS; k++) s_min[k] = 1e9;
                        }
                        s_sum[s] += ms;
                        if (ms > s_max[s]) s_max[s] = ms;
                        if (ms < s_min[s]) s_min[s] = ms;
                        s_n[s]++;
                        if (s == 0) s_totalFrames++;
                        double now = platformGetTime();
                        if (now - s_winT >= 1.0) {
                            char buf[512];
                            int off = snprintf(buf, sizeof buf,
                                               "[gpuDbgStat] frames=%d", s_totalFrames);
                            for (int k = 0; k < GPU_DBG_SLOTS; k++) {
                                if (!s_n[k]) continue;
                                off += snprintf(buf + off, sizeof buf - off,
                                                " %s=%.2f/%.2f/%.2f(n=%d)",
                                                kGpuDbgSlotDesc[k],
                                                s_sum[k] / s_n[k], s_max[k],
                                                s_min[k], s_n[k]);
                            }
                            printf("%s\n", buf);
                            fflush(stdout);
                            memset(s_sum, 0, sizeof s_sum);
                            memset(s_max, 0, sizeof s_max);
                            for (int k = 0; k < GPU_DBG_SLOTS; k++) s_min[k] = 1e9;
                            memset(s_n, 0, sizeof s_n);
                            s_totalFrames = 0;
                            s_winT = now;
                        }
                    }
                }
                // (#2354) Intel 驱动怪癖诊断: 首次收割打印 raw ticks (t-b=0
                // 或换算异常时定位驱动 timestamp 语义)
                static bool s_rawDumped = false;
                if (!s_rawDumped && s == 0) {
                    s_rawDumped = true;
                    LOGD("[gpuDbg] raw诊断 slot0: dt=%llu ticks "
                             "freq=%llu Hz ms=%.3f\n",
                             (unsigned long long)(t - b),
                             (unsigned long long)dj.Frequency, ms);
                }
            }
        }
    }
}

double gpuDbgMs(int slot) {
    if (slot < 0 || slot >= GPU_DBG_SLOTS || s_gpuDbgFailed) return -1.0;
    return s_gpuDbgMs[slot];
}

// D3D11CreateDevice统一入口: GPU初始化串行锁内执行(短事务, 与GL创建互斥
// 消除驱动内交错; 本进程内D3D恒先于GL — worker等d3dCreateDone后才acquire,
// 见main_dx11.cpp worker链)。锁等待/创建分别计时。
// (#2573 r2) 清扫收窄: 删"内容含本映像名"的 per-app 条目 — ①per-app 设备创建
// blob(≤256KB, 4KB/64KB级, 实测内容含 "fcc.exe" ANSI 字样)全删; ②驱动 shader/PSO
// 编译缓存大容器按上限保留(#2819 起, 见下)。映像名动态取本进程
// GetModuleFileNameW basename(小写), 大小写不敏感搜索 ANSI 字节串。
// 读失败(被驱动锁定)保守跳过。FCC_NO_NV_CACHE_SWEEP=1 逃生门不变。
// (#2819) 大容器改"≤512MB保留/超限删": D3D11CreateDevice 在驱动内加载本应用
// 全部容器, GB级容器使设备创建恒 1.6~2.1s(epyc实测 含4GB稀疏容器=1687~2083ms,
// 移出=222~261ms, 48MB=236ms) — "WARP先行图后2s多才出DX图"根因。超限容器多为
// 开发期 shader 变体/多版本堆积, 删除仅换一次性驱动侧重编(实测删后首帧出图
// 0.4s, 特效初始化正常), 换来每次启动省1.8s。全量删除(r1)才是灾难:
// bf.fcc 实测 present 阻塞2544ms/帧时序SLOW2909ms、特效几十秒才显示。
// 进程内仅首次设备创建时执行一次。
// (#3087) 实测修正(梯度实验31轮: 删fcc自有304MB/他应用927.7MB/清空至
// 2.3MB, 设备创建恒430~680ms不变): DXCache条目量在1.3GB内不影响设备
// 创建 — 地板=WDDM系统负载固有成本(#2345), 全天随机1.5~2s尖峰=他GPU
// 应用活动(同目录状态535ms↔2084ms互现); #2819"4GB=1.7~2s"仅GB级显著。
// 但 #3081 让未超限族也逐卷读256KB内容确认 → 清扫441ms纯浪费在启动
// 关键路径 → DxMark 标记文件持久化确认结果, 热启动全命中免读降到ms级;
// LRU 恒保最新热族(删它=下次驱动全量重编→重写→再超限死循环)。
// (#3087) DxMark 标记文件: %LOCALAPPDATA%\fcc\dxmark.txt, 行式
// "name size mtimeH mtimeL conf"(conf=1本应用)。name+size+mtime全匹配才
// 信任缓存(驱动改写卷必更新size/mtime)。读写失败→全量读(安全降级, 首启/
// 标记丢失代价=一次性全量确认)。写回=本轮存活条目, 临时文件+MoveFileExW
// 原子替换(多实例并发最后写者赢, 同一目录状态语义幂等)。
struct DxMarkRec { ULONGLONG size, mtH, mtL; int conf; };
static std::wstring dxMarkPath() {
    wchar_t la[MAX_PATH] = {};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", la, MAX_PATH);
    if (!n || n >= MAX_PATH) return std::wstring();
    std::wstring dir = std::wstring(la, n) + L"\\FanSeeSee";
    CreateDirectoryW(dir.c_str(), nullptr);  // 幂等, 已存在无害
    return dir + L"\\dxmark.txt";
}
static bool dxMarkLoad(const std::wstring& path,
                       std::map<std::string, DxMarkRec>* out) {
    HANDLE fh = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (fh == INVALID_HANDLE_VALUE) return false;
    char buf[64 * 1024];   // 134条目级~6KB, 64KB防御上限(避免大栈分配)
    DWORD got = 0;
    BOOL rd = ReadFile(fh, buf, sizeof(buf) - 1, &got, nullptr);
    CloseHandle(fh);
    if (!rd) return false;
    buf[got] = 0;
    char name[64]; unsigned long long sz, h, l; int conf;
    for (char* ln = strtok(buf, "\r\n"); ln; ln = strtok(nullptr, "\r\n")) {
        if (sscanf(ln, "%63s %llu %llu %llu %d", name, &sz, &h, &l, &conf) == 5)
            (*out)[name] = DxMarkRec{ sz, h, l, conf };
    }
    return true;
}
static bool dxMarkSave(const std::wstring& path, const std::string& data) {
    std::wstring tmp = path + L".tmp";
    HANDLE fh = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (fh == INVALID_HANDLE_VALUE) return false;
    DWORD wr = 0;
    BOOL ok = WriteFile(fh, data.data(), (DWORD)data.size(), &wr, nullptr);
    CloseHandle(fh);
    if (!ok || wr != (DWORD)data.size()) { DeleteFileW(tmp.c_str()); return false; }
    return MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
}
static void nvDxCacheSweepBeforeDevice() {
    static std::atomic<bool> s_swept{false};
    if (s_swept.exchange(true, std::memory_order_relaxed)) return;
    if (fcc::envGet("FCC_NO_NV_CACHE_SWEEP")) {
        LOGD("[DX11] DXCache清扫: 已被FCC_NO_NV_CACHE_SWEEP禁用\n");
        return;
    }
    wchar_t base[MAX_PATH] = {};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
    if (!n || n >= MAX_PATH) return;
    // 本进程映像 basename → 小写 ANSI 字节串(如 "fcc.exe")
    wchar_t modw[MAX_PATH] = {};
    if (!GetModuleFileNameW(nullptr, modw, MAX_PATH)) return;
    const wchar_t* bn = wcsrchr(modw, L'\\');
    bn = bn ? bn + 1 : modw;
    char imgName[MAX_PATH] = {};
    int mlen = 0;
    for (const wchar_t* p = bn; *p && mlen < MAX_PATH - 1; ++p)
        imgName[mlen++] = (char)tolower((unsigned char)*p);
    if (mlen < 2) return;
    std::wstring dir = std::wstring(base, n) + L"\\NVIDIA\\DXCache";
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*.nvph").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    double t0 = platformGetTime();
    static const DWORD kMaxSmall = 256 * 1024;   // ≤此值=per-app设备创建blob
    static const ULONGLONG kMaxOwnContainer = 512ull * 1024 * 1024;  // (#2819)

    // (#3048) 容器族聚合: 新驱动把同一大容器的数据拆成多卷存储(文件名=
    // 15hex容器ID+末1hex卷号, 各卷≤512MB; 实测408da9cd+b615c83族的
    // a/b/c/d/e共5卷) — 旧"单文件>512MB才删"被拆卷绕过 → 容器族随
    // shader版本演进无限追加膨胀(实测4卷=1.5GB), D3D11CreateDevice在
    // 驱动内加载全部容器 → 设备创建430ms→~1s, WARP→DX11→特效→天空
    // 出图链全延迟(同#2819根因形态)。修: 族=前15hex相同的容器卷集合,
    // 族总量超限(或未拆卷单文件超限) → 整族进入删除候选。内容确认
    // 放宽为"族内任一卷含本映像名" — 拆卷后通常仅首卷头部含映像名,
    // 逐卷各自确认会漏删残卷。
    struct SweepEntry { std::wstring path, name; ULONGLONG sz; FILETIME ft;
                        int conf; bool markHit; bool dead; };
    std::vector<SweepEntry> smalls, bigs;          // bigs下标即族成员引用
    std::map<std::string, std::vector<size_t>> fam;  // 族键(前16hex)→卷索引
    // (#3087) DxMark预确认: name+size+mtime命中→缓存conf免读, 未命中下文读
    const std::wstring markPath = dxMarkPath();
    std::map<std::string, DxMarkRec> mark;
    dxMarkLoad(markPath, &mark);
    int markHit = 0, totalFiles = 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        const ULONGLONG sz = ((ULONGLONG)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
        SweepEntry e;
        e.path = dir + L"\\" + fd.cFileName;
        e.name = fd.cFileName;
        e.sz = sz;
        e.ft = fd.ftLastWriteTime;
        e.conf = -1; e.markHit = false; e.dead = false;
        ++totalFiles;
        char nbuf[64] = {};
        WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, nbuf,
                            sizeof(nbuf), nullptr, nullptr);
        auto it = mark.find(nbuf);
        if (it != mark.end() && it->second.size == sz &&
            it->second.mtH == (ULONGLONG)fd.ftLastWriteTime.dwHighDateTime &&
            it->second.mtL == (ULONGLONG)fd.ftLastWriteTime.dwLowDateTime) {
            e.conf = it->second.conf; e.markHit = true; ++markHit;
        }
        if (sz <= kMaxSmall) {   // per-app设备创建blob: 保持逐文件处理
            smalls.push_back(std::move(e));
            continue;
        }
        std::string key;         // 容器卷: 族键=文件名前15字符(小写, 容器ID)
        for (int i = 0; fd.cFileName[i] && i < 15; ++i)
            key.push_back((char)tolower((unsigned char)fd.cFileName[i]));
        fam[key].push_back(bigs.size());
        bigs.push_back(std::move(e));
    } while (FindNextFileW(h, &fd));
    FindClose(h);

    int del = 0, skip = 0, kept = 0, pruned = 0, prunedFam = 0;
    ULONGLONG prunedBytes = 0;

    // 头部256KB内容含本映像名(大小写不敏感) — 大容器只读头部
    auto contentHasImgName = [&](const std::wstring& p) -> bool {
        HANDLE fh = CreateFileW(p.c_str(), GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (fh == INVALID_HANDLE_VALUE) return false;
        char buf[256 * 1024];
        DWORD got = 0;
        BOOL rd = ReadFile(fh, buf, sizeof(buf), &got, nullptr);
        CloseHandle(fh);
        if (!rd || got < (DWORD)mlen) return false;
        for (DWORD i = 0; i + mlen <= got; ++i) {
            bool hit = true;
            for (int k = 0; k < mlen; ++k)
                if (tolower((unsigned char)buf[i + k]) != imgName[k]) { hit = false; break; }
            if (hit) return true;
        }
        return false;
    };
    // (#3087) 未命中mark的条目才读内容确认(读失败=0保守保留, 同原语义):
    // 热启动全命中 → 0次读 → 清扫ms级(原131条全读=441ms)
    for (auto& e : smalls)
        if (!e.markHit) e.conf = contentHasImgName(e.path) ? 1 : 0;
    for (auto& e : bigs)
        if (!e.markHit) e.conf = contentHasImgName(e.path) ? 1 : 0;
    auto tryDelete = [&](const std::wstring& p, ULONGLONG sz, bool big) -> bool {
        DWORD attr = GetFileAttributesW(p.c_str());
        if (attr != INVALID_FILE_ATTRIBUTES &&
            (attr & FILE_ATTRIBUTE_READONLY))
            SetFileAttributesW(p.c_str(), attr & ~FILE_ATTRIBUTE_READONLY);
        if (DeleteFileW(p.c_str())) {
            if (big) { ++pruned; prunedBytes += sz; }
            else ++del;
            return true;
        }
        ++skip;  // 他进程持有(在用) → 跳过
        return false;
    };

    // per-app blob(≤256KB): conf=1(内容含本映像名, #3087预确认)才删
    for (auto& e : smalls) {
        if (e.conf != 1) { ++kept; continue; }
        if (tryDelete(e.path, e.sz, false)) e.dead = true;
    }
    // 容器族: 未超限=热缓存不读不删; 超限(族总量或单卷) → 族内任一卷
    // 内容确认为本应用容器 → 整族删
    // (#3081) 新形态: #3048 族聚合修后驱动改为"每 shader 版本一族" —
    // 每族 256+16MB 级(<512MB 族上限)但**族数量膨胀**(本机实测 135 条目
    // /1.3GB 总量: 4×256MB 各自独立族 + 大量 16MB 族), 单族判定恒不触发
    // → 设备创建 535ms(健康 209-246 的 2 倍+, #3048 病理同曲线)。修:
    // 本应用确认族**总目录量**上限 768MB — 超限按族最新卷写入时间 LRU
    // 从旧到新删(旧版本 shader 容器, 删除仅换一次性驱动侧重编 #2819 实测
    // 0.4s; 当前版本热族恒最新恒保留)。
    // 内容确认含 fcc.exe 的实测族(256MB级)含新旧两个驱动版本容器(容器ID
    // 前缀不同+写入时间分层) — 上限 512MB 恰好放行"当前热版本", 触发时
    // LRU 删最旧=旧驱动版本残留族(删后本应用~256MB, 设备创建实测基线
    // 48MB=236ms/535ms@600MB 曲线插值~300ms)。
    static const ULONGLONG kMaxOwnTotal = 512ull * 1024 * 1024;
    struct OwnFam { std::vector<size_t> idx; ULONGLONG total; FILETIME newest; };
    std::vector<OwnFam> ownFams;
    ULONGLONG ownTotal = 0;
    auto ftLess = [](const FILETIME& a, const FILETIME& b) {
        return a.dwHighDateTime != b.dwHighDateTime
                   ? a.dwHighDateTime < b.dwHighDateTime
                   : a.dwLowDateTime < b.dwLowDateTime;
    };
    // (#3087) 族确认用预计算conf(枚举时mark/内容确认), 不再逐卷现场读
    auto famConfirmed = [&](const std::vector<size_t>& idx) {
        for (size_t i : idx)
            if (bigs[i].conf == 1) return true;
        return false;
    };
    for (const auto& kv : fam) {
        ULONGLONG total = 0;
        bool singleOver = false;
        FILETIME newest = {};
        for (size_t i : kv.second) {
            total += bigs[i].sz;
            if (bigs[i].sz > kMaxOwnContainer) singleOver = true;
            if (ftLess(newest, bigs[i].ft)) newest = bigs[i].ft;
        }
        if (total <= kMaxOwnContainer && !singleOver) {
            // 未超限族: 登记本应用确认族
            if (!famConfirmed(kv.second)) {   // 他应用容器族: 不动
                kept += (int)kv.second.size();
                continue;
            }
            OwnFam of;
            of.idx = kv.second;
            of.total = total;
            of.newest = newest;
            ownFams.push_back(std::move(of));
            ownTotal += total;
            kept += (int)kv.second.size();   // 先记 kept, LRU 删时改记 pruned
            continue;
        }
        if (!famConfirmed(kv.second)) {   // 他应用容器族: 不动
            kept += (int)kv.second.size();
            continue;
        }
        ++prunedFam;
        for (size_t i : kv.second)
            bigs[i].dead = tryDelete(bigs[i].path, bigs[i].sz, true);
    }
    // (#3081) 本应用容器总量 LRU: 超 512MB → 最旧确认族开始删到达标
    // (#3087) 末位最新热族恒不删: 删它=下次驱动全量重编→重写→再超限→再删
    // 死循环(每启一次付一次重编); 保它=稳态总量=max(最新热族, 上限)。
    if (ownTotal > kMaxOwnTotal) {
        std::sort(ownFams.begin(), ownFams.end(),
                  [&](const OwnFam& a, const OwnFam& b) { return ftLess(a.newest, b.newest); });
        int lruFam = 0;
        for (size_t fi = 0; fi + 1 < ownFams.size(); ++fi) {   // 末位=最新热族
            if (ownTotal <= kMaxOwnTotal) break;
            bool anyDeleted = false;
            for (size_t i : ownFams[fi].idx) {
                if (tryDelete(bigs[i].path, bigs[i].sz, true)) {
                    bigs[i].dead = true;
                    anyDeleted = true;
                }
                kept -= 1;
            }
            if (anyDeleted) { ++lruFam; ownTotal -= ownFams[fi].total; }
        }
        LOGW("[DX11] (#3081) 本应用容器总量%lluMB超%lluMB: LRU删最旧%d族"
                 "(保最新热族)\n",
                 (unsigned long long)(ownTotal / (1024 * 1024)),
                 (unsigned long long)(kMaxOwnTotal / (1024 * 1024)), lruFam);
    }
    // (#3087) 写回DxMark: 本轮存活条目(已删的不写), 下轮免全量读
    if (!markPath.empty() && totalFiles > 0) {
        std::string out;
        char line[256], nbuf[64];
        auto wrRec = [&](const SweepEntry& e) {
            WideCharToMultiByte(CP_UTF8, 0, e.name.c_str(), -1, nbuf,
                                sizeof(nbuf), nullptr, nullptr);
            snprintf(line, sizeof(line), "%s %llu %llu %llu %d\n", nbuf,
                     (unsigned long long)e.sz,
                     (unsigned long long)e.ft.dwHighDateTime,
                     (unsigned long long)e.ft.dwLowDateTime, e.conf);
            out += line;
        };
        for (const auto& e : smalls) if (!e.dead) wrRec(e);
        for (const auto& e : bigs) if (!e.dead) wrRec(e);
        dxMarkSave(markPath, out);
    }
    LOGI("[DX11] 启动清扫DXCache: per-app blob删=%d 超%dMB容器删=%d族/%d卷(%.1fMB) "
             "skip=%d kept=%d mark=%d/%d %.1fms\n", del,
             (int)(kMaxOwnContainer / (1024 * 1024)), prunedFam, pruned,
             (double)prunedBytes / (1024.0 * 1024.0), skip, kept,
             markHit, totalFiles, (platformGetTime() - t0) * 1000.0);
}

// ===== (#3423) 设备创建内部诊断: DLL加载通知追踪 =====
// 现象: xin(UHD620) D3D11CreateDevice 稳定1.87-1.9s, 同机python进程同参
// 数仅54ms(并发设备创建/CPU饱和/COM套间/MFTEnumEx/DEBUG层/DLL劫持/FL12_1
// 逐项排除)。追踪调用期间每个DLL加载事件+时刻: 有加载事件但调用久未
// 返回=LoaderLock等待(他线程持锁加载中); 零加载事件=内核/驱动内部等待。
struct DevDiagRec { double atMs; char name[40]; unsigned tid; void* ret[3]; };
struct DevDiag {
    static const int kMax = 96;
    DevDiagRec recs[kMax];
    volatile LONG n = 0;
    double t0 = 0;
    void* cookie = nullptr;
};
static DevDiag g_devDiag;
static void CALLBACK devDiagOnDll(ULONG reason, const void* data, void*) {
    if (reason != 1) return;  // 1=LDR_DLL_NOTIFICATION_REASON_LOADED
    // 布局: {ULONG Flags; UNICODE_STRING* Full; UNICODE_STRING* Base; ULONG Size;}
    struct US { unsigned short len, max; wchar_t* buf; };
    const struct { ULONG flags; US* full; US* base; ULONG size; }* d =
        (const decltype(d))data;
    LONG i = InterlockedIncrement(&g_devDiag.n) - 1;
    if (i < 0 || i >= DevDiag::kMax) return;
    g_devDiag.recs[i].atMs = (platformGetTime() - g_devDiag.t0) * 1000.0;
    g_devDiag.recs[i].tid = GetCurrentThreadId();  // 加载线程=LoaderLock持有者
    // 纯读栈抓3帧返回地址(回调持LoaderLock, 禁任何取锁调用; 模块名延后解析)
    CaptureStackBackTrace(1, 3, g_devDiag.recs[i].ret, nullptr);
    int n = 0;
    if (d->base && d->base->buf) {
        for (; n < 39 && n * 2 < (int)d->base->len; n++) {
            wchar_t c = d->base->buf[n];
            g_devDiag.recs[i].name[n] = (c > 32 && c < 127) ? (char)c : '?';
        }
    }
    g_devDiag.recs[i].name[n] = 0;
}
static void devDiagBegin() {
    g_devDiag.n = 0;
    g_devDiag.t0 = platformGetTime();
    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    if (!nt) return;
    auto reg = (long(WINAPI*)(ULONG, void*, void*, void**))GetProcAddress(
        nt, "LdrRegisterDllNotification");
    if (reg) reg(0, (void*)devDiagOnDll, nullptr, &g_devDiag.cookie);
}
static void devDiagEnd() {
    if (g_devDiag.cookie) {
        HMODULE nt = GetModuleHandleW(L"ntdll.dll");
        if (nt) {
            auto un = (long(WINAPI*)(void*))GetProcAddress(
                nt, "LdrUnregisterDllNotification");
            if (un) un(g_devDiag.cookie);
        }
        g_devDiag.cookie = nullptr;
    }
    LONG cnt = g_devDiag.n;
    if (cnt > DevDiag::kMax) cnt = DevDiag::kMax;
    for (LONG i = 0; i < cnt; i++) {
        // 栈帧模块解析(此刻无LoaderLock冲突, GetModuleHandleEx只查已加载表)
        char mods[3][24] = {"", "", ""};
        for (int f = 0; f < 3; f++) {
            HMODULE hm = nullptr;
            if (g_devDiag.recs[i].ret[f] &&
                GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                       GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   (LPCWSTR)g_devDiag.recs[i].ret[f], &hm) &&
                hm) {
                wchar_t bn[24];
                if (GetModuleBaseNameW(GetCurrentProcess(), hm, bn, 24))
                    WideCharToMultiByte(CP_UTF8, 0, bn, -1, mods[f], 24,
                                        nullptr, nullptr);
            }
        }
        LOGI("[#3423dev] +%7.1fms tid=%u DLL %s <- %s|%s|%s\n",
             g_devDiag.recs[i].atMs, g_devDiag.recs[i].tid,
             g_devDiag.recs[i].name, mods[0], mods[1], mods[2]);
    }
    if (cnt == 0)
        LOGI("[#3423dev] 调用期间零DLL加载(耗时=内核/驱动内部等待)\n");
}

static HRESULT createDeviceLocked(IDXGIAdapter1* selAd, double* lockWaitMs,
                                   double* devMs, D3D_FEATURE_LEVEL* flOut,
                                   bool forceWarp = false) {
    nvDxCacheSweepBeforeDevice();  // (#2573) 见上: 防per-app blob成熟税
    D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0 };
    double t0 = platformGetTime();
    const bool lk = gpuInitLockAcquire(8000);
    double t1 = platformGetTime();
    LOGI("[#3423dev] pre: igd10iumd64=%d igdusc64=%d libmpv=%d mpvPlugin=%d\n",
         GetModuleHandleW(L"igd10iumd64.dll") ? 1 : 0,
         GetModuleHandleW(L"igdusc64.dll") ? 1 : 0,
         GetModuleHandleW(L"libmpv-2.dll") ? 1 : 0,
         GetModuleHandleW(L"fcc_mpv_plugin.dll") ? 1 : 0);
    devDiagBegin();
    // (#2354) --dx-debug: 加DEBUG层旗标(Graphics Tools未装会失败→回退重试)
    // (#2345) 实测(本机制, 各变量3轮): GPU串行锁等待0ms、去掉VIDEO_SUPPORT、
    // feature level只留11_0、adapter传null — 设备创建均恒840~930ms, 即驱动层
    // 固有成本(WDDM下机器驻留~50进程GPU资源, 历史空闲421ms/重载1.4~9.1s同
    // 一曲线); 挪后台线程并行实测反而+130ms(#2233五轮"后台线程恒1400ms"再现)。
    // 结论: 本路径(主线程首行同步)已是最快, 耗时归属由 g_fccDevCreateMs 打印
    // 一眼定位, 不再徒劳调参。
    // (#2532) forceWarp: gen 暖机兜底 — 无真 GPU 机器 HARDWARE 类型失败时
    // 显式 WARP 设备 (WARP 类型要求 pAdapter=nullptr)。
    const D3D_DRIVER_TYPE drvType = forceWarp
        ? D3D_DRIVER_TYPE_WARP
        : (selAd ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE);
    UINT devFlags =
        // #10886 GPU直通录屏: VIDEO_SUPPORT解锁NV12纹理(合成RT+MF硬编输入),
        // BGRA_SUPPORT保B8G8R8A8纹理采样; 对普通渲染零影响
        D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    if (g_dxDebugLayer) devFlags |= D3D11_CREATE_DEVICE_DEBUG;
    HRESULT hr = s_pD3D11CreateDevice(forceWarp ? nullptr : selAd, drvType, nullptr,
        devFlags, fls, 2, D3D11_SDK_VERSION,
        &g_dx11.device, flOut, &g_dx11.context);
    if (FAILED(hr) && (devFlags & D3D11_CREATE_DEVICE_DEBUG)) {
        LOGW("[DX11] debug层设备创建失败 hr=0x%08X (Graphics Tools未装?), "
                 "回退普通设备\n", (unsigned)hr);
        devFlags &= ~D3D11_CREATE_DEVICE_DEBUG;
        hr = s_pD3D11CreateDevice(forceWarp ? nullptr : selAd, drvType, nullptr,
            devFlags, fls, 2, D3D11_SDK_VERSION,
            &g_dx11.device, flOut, &g_dx11.context);
    }
    double t2 = platformGetTime();
    devDiagEnd();   // (#3423) D3D11CreateDevice期间DLL加载事件dump
    if (lk) gpuInitLockRelease();
    // (#2354) debug层InfoQueue接管(须在包装前用raw设备QI)
    if (g_dxDebugLayer && SUCCEEDED(hr) && g_dx11.device)
        setupDebugInfoQueue(g_dx11.device);
    // (#2281 C2) 设备成功创建后挂错峰门包装器(建着色器对象串行+自适应
    // 间隔, 仅弱 iGPU 生效) — 本函数是设备唯一创建口, 运行期/gen 两路共用,
    // 包装后全局 g_dx11.device 即包装器, 58 处 Create*Shader 全部自动过门。
    if (SUCCEEDED(hr) && g_dx11.device) {
        // (#2354) 恢复运行时跨线程串行化保护(9acfe3b17曾以"worker已用专属
        // 设备"为由摘除 — 但#2349并行shader编译线程/粒子异步init线程/
        // hot-reload后台编译线程仍并发触碰主设备对象)。无保护并发触碰在
        // WARP上=内部状态竞争→GPU命令队列永久楔死: win10实测(CreateUAV返回
        // E_OUTOFMEMORY后)readback D3D11_QUERY_EVENT栅栏250ms超时持续32600+
        // 帧, presFps=0, 消息泵活着=安装器GUI"卡死"根因。真GPU驱动容忍,
        // 但D3D11规范跨线程用设备/立即上下文必须开启。锁开销µs级,安全第一。
        ID3D11Multithread* mt = nullptr;
        if (SUCCEEDED(g_dx11.device->QueryInterface(
                __uuidof(ID3D11Multithread), (void**)&mt))) {
            mt->SetMultithreadProtected(TRUE);
            mt->Release();
        }
        g_dx11.device = dx11InstallPacedShaderGate(g_dx11.device);
    }
    if (lockWaitMs) *lockWaitMs = (t1 - t0) * 1000.0;
    if (devMs) *devMs = (t2 - t1) * 1000.0;
    return hr;
}

// 设备创建工作体(调用线程执行; s_deviceCreating 已由入口置位):
// 创建+计时+就绪标记+d3dCreateDone 信号。
// (#2354) 快速渲染模式提前定案 — 消费方(粒子init线程)在 d3dCreateDone
// 信号后即刻读 g_fastRenderMode 决定是否做全量粒子GPU初始化, 必须在信号
// 时刻见到终值。旧置位点=dx11Init交换链段(实测晚于信号232ms+), WARP VM
// 上粒子init在门控生效前抢跑: 128MB+52MB+16MB池+CS+热重载+killAll零填充
// 风暴 → WARP设备内部分配失败(E_OUTOFMEMORY, 系统内存充足)→
// DEVICE_REMOVED → readback恒败 → UPLW永不上屏 = 安装器GUI冻结
// (win10两代包双会话帧17同时刻死亡铁证)。判据与dx11Init交换链分支完全
// 同源(软件适配器||FL<11_0), 设备创建完成即可知。
static void finalizeFastRenderModeEarly(D3D_FEATURE_LEVEL fl) {
    if (dx11IsBasicRenderDriver() || fl < D3D_FEATURE_LEVEL_11_0) {
        g_fastRenderMode = true;
        LOGI("[DX11] 快速渲染模式: 阴影/布料/柔体/粒子已禁用, quad网格渲染\n");
    }
}

// (#2354) 快速渲染模式终判 — 任意设备已建/配置已载时刻可安全调用:
// 标志已置位(设备创建早期定案[VM判据配置无关]或dx11Init交换链段置位),
// 或判据当下直接可算(与 dx11Init:946 同源: 软件适配器||FL<11_0; 负解
// 不粘滞, 配置加载前后求值不误锁)。kickParticleInitAsync门/粒子init
// 二次校验改用本判 — 消除"标志置位晚于kick(实测232ms)"的竞态窗口:
// WARP VM上粒子全量GPU init抢跑=killAll零填充风暴→WARP设备内部OOM→
// DEVICE_REMOVED→安装器GUI冻结(win10帧17双会话铁证)。
bool dx11FastRenderModeEffective() {
    if (g_fastRenderMode) {
        // (#2361) WARP(支持CS/PS 5_0)上用户授权档=粒子init放行: 池容量已按
        // 档分缩(aq::particlePoolCap, 低档26万≈32MB — 全量104万池实测设备
        // 楔死画面冻结); FL<11_0老GPU建不了特效shader恒旁路。
        if (aq::userFxAuthorized() && dx11IsWarpSoftwareAdapter()) return false;
        return true;
    }
    if (!s_deviceCreated.load(std::memory_order_acquire)) return false;
    D3D_FEATURE_LEVEL fl = s_deviceFL.load(std::memory_order_relaxed);
    return dx11IsBasicRenderDriver() || fl < D3D_FEATURE_LEVEL_11_0;
}

static void createDeviceWorker() {
    // #2233五轮根修: 此处曾提 THREAD_PRIORITY_HIGHEST(59b17bf75) —
    // 五轮探针A/B铁证(FCC_DEVPROBE): 后台线程恒 1385~1428ms, main线程
    // 恒 421~447ms(×3.2), HIGHEST/Normal/VEH/UEF/IO优先级/进程负载逐项
    // 排除后唯一稳定复现变量=线程身份(当年"负载下317ms"为环境侥幸)。
    // (#2345复测) 后台线程实测 536ms ≈ main线程 529ms — 旧结论已随驱动
    // 更新失效, 启动默认走 async(warpboot先行链路), Sync 仅诊断逃生门。
    if (!s_pD3D11CreateDevice) {
        LOGW("[DX11] async: D3D11CreateDevice 未加载\n");
        s_deviceCreating.store(false, std::memory_order_release);
        signalD3dCreateDone();
        return;
    }

    double tPick0 = platformGetTime();
    IDXGIAdapter1* selAd = pickDisplayAdapter();
    g_fccDevPickMs = (platformGetTime() - tPick0) * 1000.0;
    double lockWaitMs = 0, devMs = 0;
    D3D_FEATURE_LEVEL obtainedFL = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = createDeviceLocked(selAd, &lockWaitMs, &devMs, &obtainedFL);
    if (selAd) selAd->Release();
    g_fccDevCreateMs = devMs;         // (#2345) logger就绪前由此路径创建
    g_fccDevLockWaitMs = lockWaitMs;
    LOGI("[DX11] 设备创建 %.0fms (GPU锁等待%.0fms)\n", devMs, lockWaitMs);
    // #2345: 慢创建诊断 — >800ms 两类归因(#2819实测分离):
    // ①本应用 DXCache 容器超限(启动清扫已删>512MB者, 见"启动清扫DXCache"行,
    //   驱动在 CreateDevice 内加载容器 → GB级=1.7~2s);
    // ②他进程满载占用驱动(AI推理/另一fcc, 历史实测1.4~9.1s, #9640/#2233)。
    if (devMs > 800.0) {
      LOGW("[DX11] ⚠ 设备创建慢(%.0fms): 查上条清扫行 — 本应用DXCache容器"
               "过大(未被删=他进程持有或已≤512MB)或他进程GPU争用\n", devMs);
    }
    if (SUCCEEDED(hr)) {
        LOGI("[DX11] 异步设备创建成功 FL=0x%X\n", obtainedFL);
        s_deviceFL.store(obtainedFL, std::memory_order_relaxed);
        s_deviceCreated.store(true, std::memory_order_release);
        finalizeFastRenderModeEarly(obtainedFL);   // (#2354) 信号前定案
    } else {
        LOGW("[DX11] 异步设备创建失败: 0x%08lX\n", hr);
    }
    s_deviceCreating.store(false, std::memory_order_release);
    signalD3dCreateDone();  // 锁已释放, worker GL链可acquire
}

void dx11CreateDeviceAsync() {
    // (#2354自查) 以下两行守护曾在编辑事故中丢失: kick(3511)与后续3545两处
    // Async各起一个worker=双设备创建+g_dx11.device被覆盖+跨设备资源使用
    // → xin(Intel)安装器启动即AV崩溃(createStructUav)。守护与Sync入口同款。
    if (s_deviceCreated.load(std::memory_order_acquire)) return;
    if (s_deviceCreating.load(std::memory_order_acquire)) return;
    // 同步预加载DLL（~10ms）— 消除async线程内的串行延迟
    loadDLLs();

    s_deviceCreating.store(true, std::memory_order_release);

    std::thread([]() { createDeviceWorker(); }).detach();
}

// (#2345) 主设备创建唯一供warpboot的kick入口 — WARP先行设备建好后调用
// (进程内并发D3D设备创建互相阻塞, 必须WARP先建好NV后发起)。
namespace warpboot {
void warpbootKickMainDevice() { dx11CreateDeviceAsync(); }
}

// #2233五轮: 启动main线程同步创建 — 实测421~447ms/次 vs 后台线程恒
// 1400ms(线程身份根因, 见createDeviceWorker注释)。调用点须为无窗口期
// (main最前置, 无消息泵需求); 已在创建中(async先发)则泵消息等待收敛。
void dx11CreateDeviceSync() {
    if (s_deviceCreated.load(std::memory_order_acquire)) return;
    if (s_deviceCreating.load(std::memory_order_acquire)) {
        dx11WaitDevice();
        return;
    }
    loadDLLs();
    s_deviceCreating.store(true, std::memory_order_release);
    createDeviceWorker();
}

void dx11WaitDevice() {
    // #9640: 等设备期间泵消息 — 设备创建在GPU高负载(AI推理占满)下可达
    // 数秒~十几秒, 主线程原Sleep(1)自旋不取消息 → 窗口"未响应"+忙碌光标
    // 无法操作。PeekMessage维持窗口响应(可关闭/可交互); WM_QUIT跳过dispatch
    // (主流程消息循环稍后自取)。
    while (s_deviceCreating.load(std::memory_order_acquire)) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) break;
            // (#2345) WARP先行图活跃期: 旁听鼠标/键盘更新交互几何; 返回true=
            // 已消费(旋转键/滚轮)不再dispatch — 滞留主循环会被键绑定/ImGui
            // 二次处理(rotateBy90动画从0重转/双缩放)=接管后跳变
            if (warpboot::holdsPresentation() &&
                warpboot::pumpMessage(&msg))
                continue;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (warpboot::holdsPresentation()) warpboot::pumpFrame();
        warpboot::pumpDelayedPresent();   // (#2345大图) 阶段1就绪即补上屏
        // (#2345) 图片列表增量扫描即刻应用(扫描线程逐文件推送): WARP期
        // 换图键立刻有真实邻居, 不等主循环起来。主线程执行与主循环poll同线程串行。
        g_viewer.images.pollAsyncSort();
        // 序14: 设备创建结束事件(s_d3dCreateDone)或新消息即刻醒 — 替代固定 Sleep(8)；
        // 8ms 兜底维持 WARP 泵帧/列表扫描节奏（等待必须有界，绝不 INFINITE）。
        ensureD3dDoneEvent();
        DWORD wr = MsgWaitForMultipleObjects(1, &s_d3dCreateDone, FALSE, 8, QS_ALLINPUT);
        if (wr == WAIT_OBJECT_0) break;   // 设备创建结束(成败均置位)
    }
}

// ============================================================================
// (#2564) HDR 输出能力检测 — 窗口所在输出是否开启 HDR(G2084/P2020)
// env 覆盖: FCC_HDR=0 强制关(回归测试) / =1 强制开(无HDR屏开发验证)。
// 仅 DComp 合成路径调用 (HWND blt/UPLW 分支与 HDR 互斥)。
// ============================================================================
static bool dx11DetectHdrOutput(HWND hwnd) {
    const char* e = fcc::envGet("FCC_HDR");
    if (e && *e) {
        if (atoi(e) == 0) {
            LOGD("[DX11] #2564 FCC_HDR=0 强制 LDR 输出\n");
            return false;
        }
        LOGI("[DX11] #2564 FCC_HDR=1 强制 HDR 输出(开发验证, 显示器"
                 "未开HDR时画面为PQ直显会偏灰)\n");
        return true;
    }
    if (!g_dx11.dxgiFactory || !hwnd) return false;
    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    if (!mon) return false;
    IDXGIAdapter1* ad = nullptr;
    for (UINT i = 0;
         g_dx11.dxgiFactory->EnumAdapters1(i, &ad) != DXGI_ERROR_NOT_FOUND;
         i++) {
        IDXGIOutput* o = nullptr;
        for (UINT j = 0;
             ad->EnumOutputs(j, &o) != DXGI_ERROR_NOT_FOUND; j++) {
            DXGI_OUTPUT_DESC od = {};
            bool hit = SUCCEEDED(o->GetDesc(&od)) && od.Monitor == mon;
            if (hit) {
                IDXGIOutput6* o6 = nullptr;
                if (SUCCEEDED(o->QueryInterface(
                        __uuidof(IDXGIOutput6), (void**)&o6)) && o6) {
                    DXGI_OUTPUT_DESC1 d1 = {};
                    bool hdr = false;
                    if (SUCCEEDED(o6->GetDesc1(&d1))) {
                        hdr = d1.ColorSpace ==
                              DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
                        LOGI("[DX11] #2564 输出HDR=%s (MaxLum=%.0fnit "
                                 "MinLum=%.2fnit FullFrameLum=%.0fnit "
                                 "sRGBPrimary=%.2f,%.2f)\n",
                                 hdr ? "开" : "关",
                                 d1.MaxLuminance, d1.MinLuminance,
                                 d1.MaxFullFrameLuminance,
                                 d1.RedPrimary[0], d1.RedPrimary[1]);
                    }
                    o6->Release();
                    o->Release();
                    ad->Release();
                    return hdr;
                }
            }
            o->Release();
        }
        ad->Release();
    }
    return false;
}

bool dx11Init(HWND hwnd, int w, int h) {
    loadDLLs();
    if (!s_pD3D11CreateDevice) { LOGW("[DX11] D3D11CreateDevice 未加载\n"); return false; }

    double tInitStart = platformGetTime();

    // 1. 创建 D3D11 设备（如果异步已创建则跳过）
    HRESULT hr;
    if (!g_dx11.device) {
        // 等待异步设备创建完成
        dx11WaitDevice();
        if (!g_dx11.device) {
            // 同步fallback: 同样入GPU串行锁(#9640), 完成后set事件
            IDXGIAdapter1* selAd = pickDisplayAdapter();
            double lw = 0, dm = 0;
            D3D_FEATURE_LEVEL obtainedFL = D3D_FEATURE_LEVEL_11_0;
            hr = createDeviceLocked(selAd, &lw, &dm, &obtainedFL);
            if (SUCCEEDED(hr)) {
                s_deviceFL.store(obtainedFL, std::memory_order_relaxed);
                finalizeFastRenderModeEarly(obtainedFL);   // (#2354) 信号前定案
            }
            LOGW("[DX11] 同步fallback设备创建 hr=0x%08lX %.0fms (GPU锁等待%.0fms)\n",
                     hr, dm, lw);
            if (selAd) selAd->Release();
        }
        signalD3dCreateDone();
    }
    double tDevice = platformGetTime();

    // 2. DXGI 设备 + 工厂（使用 MinGW 标准 IID）
    hr = g_dx11.device->QueryInterface(__uuidof(IDXGIDevice), (void**)&g_dx11.dxgiDevice);
    if (FAILED(hr)) { LOGW("[DX11] QueryInterface IDXGIDevice 失败: 0x%08lX\n", hr); return false; }

    IDXGIAdapter* adapter = nullptr;
    g_dx11.dxgiDevice->GetParent(__uuidof(IDXGIAdapter), (void**)&adapter);
    if (adapter) {
        // 记录实际承载设备的适配器名(跨卡判定/诊断日志)
        DXGI_ADAPTER_DESC adesc = {};
        if (SUCCEEDED(adapter->GetDesc(&adesc)) && adesc.Description[0])
            WideCharToMultiByte(CP_UTF8, 0, adesc.Description, -1,
                                g_dx11.deviceAdapterName,
                                sizeof(g_dx11.deviceAdapterName) - 1,
                                nullptr, nullptr);
        g_dx11.deviceVendorId = adesc.VendorId;  // (#2354) 0x8086=Intel quad回退判据
        // 成员类型为 IDXGIFactory2*，必须查询 Factory2 接口（查询 Factory1
        // 会使指针指向 Factory1 vtable，后续虚调用越界）
        adapter->GetParent(__uuidof(IDXGIFactory2), (void**)&g_dx11.dxgiFactory);
        adapter->Release();
    }
    if (!g_dx11.dxgiFactory) { LOGW("[DX11] IDXGIFactory2 获取失败\n"); return false; }
    LOGI("[DX11] 设备适配器: %s%s\n", g_dx11.deviceAdapterName,
             dx11HasUserGpuPreference() ? " (图形设置指定)" : "");
    double tDxgi = platformGetTime();

    // 3. 交换链
    // Hyper-V视频/Basic Render Driver 下 DComp 内容不上屏 →
    // 降级为 CreateSwapChainForHwnd（DWM 重定向表面，兼容性最高，无逐像素alpha）
    // (#2220) 不支持DX11(设备特性级别<11_0, 如仅DX10老GPU)同样走 HWND 兼容:
    // FL<11_0 建不了 cs_5_0/ps_5_0 特效shader, 特效无法运行 → 与无显卡同
    // 策略(快速渲染模式, 特效级别=无, 全UI经 fastRenderBypass 禁止切换)。
    // (#2354风主令) 呈现分叉只按硬件: 纯VM(WARP)→readback+UPLW; 真GPU
    // (含iGPU)恒 DComp 透明合成 — iGPU门控(fx==0→HWND)已删: 真GPU上
    // HWND+SLWA(255)=整窗不透明黑屏+特效禁用(风主怒斥"带GPU的电脑不如
    // 无GPU虚拟机"), fx=0 轻负载在 DComp 上本身即流畅。
    // (#2545) DComp不可用(wine dcomp stub)追加: wine 真GPU(DXVK)默认走
    // dx11UplwActive 的 UPLW 分支(逐像素alpha, 特效保留); FCC_UPLW=0 对照
    // 档由此门进入 blt+SLWA(255) 不透明。
    D3D_FEATURE_LEVEL devFL = s_deviceFL.load(std::memory_order_relaxed);
    g_dx11.hwndSwapChain = dx11IsBasicRenderDriver() ||
                           (devFL < D3D_FEATURE_LEVEL_11_0) ||
                           dx11UplwActive() ||   // (#2354) Intel UPLW / (#2545) wine 默认
                           dx11DCompUnavailable();  // (#2545) wine dcomp stub(防 FCC_UPLW=0 漏网进 DComp 死路)
    // (#2564) HDR 输出: 仅 DComp 合成路径 + 显示器开 HDR(G2084/P2020) 时
    // 走 R10G10B10A2 10bit; 检测不到/创建失败/色彩空间不受支持 → 回退
    // 当前 B8G8R8A8 sRGB LDR 路径, 行为完全不变
    const bool hdrWant = !g_dx11.hwndSwapChain && dx11DetectHdrOutput(hwnd);
    DXGI_SWAP_CHAIN_DESC1 scd = {};
    scd.Width = w; scd.Height = h;
    scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    scd.SampleDesc.Count = 1;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount = 4;  // FLIP_DISCARD: 有效帧延迟 = BufferCount-1 = 3
    scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;  // Win10+: 更好的VSync支持
    if (g_dx11.hwndSwapChain) {
        // HWND交换链: 不透明（无DComp合成，逐像素alpha不可用）
        // (#2354/#11095) 真GPU机的fast模式呈现=本交换链 Present 纯GPU直呈
        // → blt模型(DISCARD)+BufferCount=1: 分层窗口(WS_EX_LAYERED+SLWA)上
        // blt经DWM重定向表面合成是Vista级最稳组合; flip模型在分层窗口上
        // 呈现不受支持(内容不上屏)。纯VM(WARP)走UPLW不经此链, 配置无副作用。
        scd.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
        scd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;   // blt: 分层窗口兼容
        scd.BufferCount = 1;  // blt模型固定1后备缓冲
        hr = g_dx11.dxgiFactory->CreateSwapChainForHwnd(
            (IUnknown*)g_dx11.device, hwnd, &scd, nullptr, nullptr, &g_dx11.swapChain);
        if (FAILED(hr)) {
            LOGW("[DX11] CreateSwapChainForHwnd 失败: 0x%08lX\n", hr);
            return false;
        }
        LOGI("[DX11] %s: HWND交换链%s (%dx%d)\n",
                 devFL < D3D_FEATURE_LEVEL_11_0 ? "不支持DX11(FL<11_0)"
                 : dx11UplwActive() ? "UPLW立即呈现(WARP/Intel/wine)"
                 : dx11DCompUnavailable() ? "DComp不可用(blt不透明)"
                 : "VM/iGPU门控",
                 dx11UplwActive() ? ", UPLW逐像素alpha呈现" : ", 不透明, blt直呈",
                 w, h);
        // 软件渲染性能极低 → 快速渲染模式(禁用阴影/布料/柔体/粒子,
        // 图片用4顶点quad渲染)。仅运行期标志, 不写g_config。
        // (#2354) 定案已提前至设备创建完成处(finalizeFastRenderModeEarly,
        // 消费方d3dCreateDone时序), 此处赋值=同判据幂等belt(打印去重)。
        // (#2354) Intel UPLW例外: 特效引擎保留(仅呈现层切UPLW, fastRenderMode
        // 不触发 — WARP是"软件渲染性能极低"才禁特效, iGPU共享内存回读无此问题)
        // (#2545) wine/DComp不可用真GPU(FL≥11_0)同理: DXVK=真硬件, 特效保留
        // (不透明 blt 对照档也保留特效); 仅 WARP/FL<11_0 维持原禁特效语义。
        const bool keepEffects = dx11DCompUnavailable() &&
                                 devFL >= D3D_FEATURE_LEVEL_11_0;
        if (!keepEffects && (!dx11UplwActive() || dx11IsWarpSoftwareAdapter()))
            g_fastRenderMode = true;
    } else {
        // 正常路径: 合成交换链（关键：PREMULTIPLIED Alpha，DWM 原生合成）
        scd.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
        if (hdrWant) scd.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
        // #9656 pmode2 帧节奏: FRAME_LATENCY_WAITABLE_OBJECT 标志 —
        // GetFrameLatencyWaitableObject() 无此标志必返回 NULL (实测句柄
        // 恒空 → 槽位探询退化为空转, 深争用下 DO_NOT_WAIT 失败风暴
        // fail=1062/3s 且失败本身阻塞1.5-6ms → loop 跌至424-671fps)
        auto createCompositionChain = [&](DXGI_FORMAT fmt) {
            scd.Format = fmt;
            scd.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
            hr = g_dx11.dxgiFactory->CreateSwapChainForComposition(
                (IUnknown*)g_dx11.device, &scd, nullptr, &g_dx11.swapChain);
            if (SUCCEEDED(hr)) return true;
            // 老驱动不支持该标志 → 无标志重试(退回 DO_NOT_WAIT 退避门控)
            scd.Flags = 0;
            hr = g_dx11.dxgiFactory->CreateSwapChainForComposition(
                (IUnknown*)g_dx11.device, &scd, nullptr, &g_dx11.swapChain);
            if (SUCCEEDED(hr)) {
                LOGW("[DX11] WAITABLE_OBJECT 标志不受支持, 退回退避门控\n");
                return true;
            }
            return false;
        };
        bool chainOk = createCompositionChain(
            hdrWant ? DXGI_FORMAT_R10G10B10A2_UNORM
                    : DXGI_FORMAT_B8G8R8A8_UNORM);
        bool hdrLive = hdrWant;
        if (!chainOk && hdrWant) {
            // (#2564) 10bit 创建失败 → 8bit 回退 (现行为完全一致)
            LOGW("[DX11] #2564 R10G10B10A2 交换链创建失败(0x%08lX), "
                     "回退 sRGB LDR\n", hr);
            hdrLive = false;
            chainOk = createCompositionChain(DXGI_FORMAT_B8G8R8A8_UNORM);
        }
        if (!chainOk) {
            LOGW("[DX11] CreateSwapChainForComposition 失败: 0x%08lX\n", hr);
            return false;
        }
        if (hdrLive) {
            // (#2564) 色彩空间 G2084/P2020 (HDR10): 不受支持 → 回退 LDR 重建
            bool csOk = false;
            IDXGISwapChain3* sc3 = nullptr;
            if (SUCCEEDED(g_dx11.swapChain->QueryInterface(
                    __uuidof(IDXGISwapChain3), (void**)&sc3)) && sc3) {
                UINT sup = 0;
                if (SUCCEEDED(sc3->CheckColorSpaceSupport(
                        DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020, &sup)) &&
                    (sup & DXGI_COLOR_SPACE_SUPPORT_PRESENT))
                    csOk = SUCCEEDED(sc3->SetColorSpace1(
                        DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020));
                sc3->Release();
            }
            if (!csOk) {
                LOGW("[DX11] #2564 G2084/P2020 色彩空间不受支持, "
                         "回退 sRGB LDR\n");
                SAFE_RELEASE(g_dx11.swapChain);
                hdrLive = false;
                chainOk = createCompositionChain(
                    DXGI_FORMAT_B8G8R8A8_UNORM);
                if (!chainOk) {
                    LOGW("[DX11] LDR 回退重建失败: 0x%08lX\n", hr);
                    return false;
                }
            }
        }
        g_dx11.hdrOut = hdrLive;
        LOGI("[DX11] #2564 HDR 输出%s (%s)\n",
                 hdrLive ? "开" : "关",
                 hdrLive ? "R10G10B10A2 + G2084/P2020, sceneTex=16F线性"
                         : "B8G8R8A8 sRGB, sceneTex=16F显示空间");
    }

    // 设置最大帧延迟=2 (#2316令3): 有效帧延迟 = min(SetMaximumFrameLatency, BufferCount-1)
    // #9656 时代 latency=3 (900fps 全速跑分优先, DWM 丢弃旧帧无妨);
    // (#2316令3) 反转优先级: 呈现延迟 > 循环全速 — xin PM 实测默认档
    // (fpsMode=1) submit 88fps vs presented 30fps = 66% 丢弃 + 24帧积压
    // 172ms 拖动延迟。latency=2 (在途≤2帧) + 槽位门控 (dx11RenderDue)
    // = 提交率对齐 DWM/GPU 消费率, 延迟 172ms→≤2×帧节拍 (~33ms@60Hz)
    IDXGIDevice1* dxgiDev1 = nullptr;
    if (SUCCEEDED(g_dx11.device->QueryInterface(__uuidof(IDXGIDevice1), (void**)&dxgiDev1)) && dxgiDev1) {
        // #2100 排队语义 Present + 浅队列: Present 在 latency 帧都在途时
        // 阻塞 (槽位门控下不会走到 — 预算内恒快速返回)
        dxgiDev1->SetMaximumFrameLatency(latencyCap());   // (#2316诊断) env可覆盖
        UINT actualLatency = 0;
        dxgiDev1->GetMaximumFrameLatency(&actualLatency);
        LOGI("[DX11] MaximumFrameLatency 设为%d, 实际=%u (BufferCount=%u)\n",
                 latencyCap(), actualLatency, scd.BufferCount);
        dxgiDev1->Release();
    }
    // #9656 pmode2 帧节奏: IDXGISwapChain2 帧延迟可等待对象 — 渲染前
    // WaitForSingleObject(h,0) 零成本探询延迟槽位(GPU 帧退役即出槽),
    // 槽空才渲染+Present → Present 永不阻塞主循环(实测 DO_NOT_WAIT 在
    // 队列满的深争用下失败返回本身也阻塞 1-2ms, fail=1270/3s → loop 585fps)。
    // 槽位信号按 GPU 帧退役率(350-1000/s)天然限速, 渲染率=min(槽位, 2ms门控)。
    {
        IDXGISwapChain2* sc2 = nullptr;
        if (SUCCEEDED(g_dx11.swapChain->QueryInterface(
                __uuidof(IDXGISwapChain2), (void**)&sc2)) && sc2) {
            sc2->SetMaximumFrameLatency(latencyCap());   // (#2316令3) 3→2: 在途≤2帧 (诊断env可覆盖)
            HANDLE h = sc2->GetFrameLatencyWaitableObject();
            // 句柄归交换链所有(不 CloseHandle); 交换链代次变化时 pkLatencyHandle 重取
            pkLatencyHandle() = h;
            pkLatencySc() = g_dx11.swapChain;
            // 无 WAITABLE_OBJECT 标志的交换链此处 h=NULL — 如实报告走兜底
            if (h) {
                pkScWaitableFlag() = true;
                LOGI("[DX11] FrameLatencyWaitableObject 就绪 (pmode2 帧节奏)\n");
            } else {
                LOGW("[DX11] waitable 句柄为 NULL — pmode2 回退退避门控\n");
            }
            sc2->Release();
        } else {
            LOGW("[DX11] IDXGISwapChain2 不可用 — pmode2 回退退避门控\n");
        }
    }
    double tSwapChain = platformGetTime();

    // (#2604) B路径修复: WARP先行图挂起中(大图解码慢于本NV设备创建,
    // dx11WaitDevice泵窗口已关闭, awaitPresent悬挂)→presented永远false→
    // 先行图永不上屏, 下方按"无先行"初始化(DComp裸SetRoot(NV))=启动期
    // 窗口透明露桌面直到主链含图帧(冷缓存4K图必现)。有界等待补屏(泵
    // 消息保窗口响应), 将竞争时序统一并入 presented→handoff(DComp)/
    // 直贴覆盖(UPLW) 的无缝接管路径。超时走原保底; 资源悬挂保留
    // (解码线程可能仍写staging, teardown=UAF风险, 安全第一)。
    if (warpboot::awaitPending()) {
        if (warpboot::waitForPresent(500))
            LOGI("[DX11] #2604 先行图补屏成功(B并入A: presented)\n");
        else
            LOGW("[DX11] #2604 先行图等待超时/失败 — 保底无先行初始化"
                     "(启动期或短暂露桌面)\n");
    }

    // 4. DirectComposition（仅正常合成路径；HWND兼容模式跳过）
    double tDComp = tSwapChain;
    if (!g_dx11.hwndSwapChain) {
    if (s_pDCompositionCreateDevice) {
        // (#2345) WARP先行接管: 复用warpboot持有的DComp设备+target(独立于
        // D3D设备创建), NV visual SetRoot 原子替换 WARP visual = 呈现无缝;
        // 不持有(常规启动/WARP先行未触发)则走原路径。
        bool warpHandoff = false;
        if (warpboot::holdsPresentation()) {
            void* hDev = nullptr, * hTarget = nullptr;
            warpboot::handoffComposition(&hDev, &hTarget);
            if (hDev && hTarget) {
                g_dx11.dcompDevice = (IDCompositionDevice*)hDev;
                g_dx11.dcompTarget = (IDCompositionTarget*)hTarget;
                warpHandoff = true;
                LOGI("[DX11] DComp接管: 复用WARP先行设备+target(无缝切换)\n");
            }
        }
        if (!warpHandoff) {
            hr = s_pDCompositionCreateDevice(g_dx11.dxgiDevice, __uuidof(IDCompositionDevice), (void**)&g_dx11.dcompDevice);
            if (FAILED(hr)) { LOGW("[DX11] DCompositionCreateDevice 失败\n"); return false; }

            hr = g_dx11.dcompDevice->CreateTargetForHwnd(hwnd, TRUE, &g_dx11.dcompTarget);
            if (FAILED(hr)) { LOGW("[DX11] CreateTargetForHwnd 失败\n"); return false; }
        }

        hr = g_dx11.dcompDevice->CreateVisual(&g_dx11.dcompVisual);
        if (FAILED(hr)) { LOGW("[DX11] CreateVisual 失败\n"); return false; }

        hr = g_dx11.dcompVisual->SetContent((IUnknown*)g_dx11.swapChain);
        if (FAILED(hr)) { LOGW("[DX11] SetContent 失败\n"); return false; }

        if (!warpHandoff) {
            hr = g_dx11.dcompTarget->SetRoot(g_dx11.dcompVisual);
            if (FAILED(hr)) { LOGW("[DX11] SetRoot 失败\n"); return false; }

            hr = g_dx11.dcompDevice->Commit();
            if (FAILED(hr)) { LOGW("[DX11] Commit 失败\n"); return false; }
        }
        // (#2345无缝接管) warpHandoff: 此处不SetRoot/不Commit — NV交换链
        // 尚未present(空内容), 立即换root=WARP图闪空帧。保持WARP visual
        // 显示, NV首帧present完成后(dx11Present末尾)原子切换并teardown。
    } else { LOGW("[DX11] dcomp.dll 不可用\n"); return false; }
    tDComp = platformGetTime();
    }

    // 5. RTV
    ID3D11Texture2D* backBuf = nullptr;
    hr = g_dx11.swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&backBuf);
    if (FAILED(hr)) { LOGW("[DX11] GetBuffer 失败\n"); return false; }

    hr = g_dx11.device->CreateRenderTargetView(backBuf, nullptr, &g_dx11.rtv);
    backBuf->Release();
    if (FAILED(hr)) { LOGW("[DX11] CreateRenderTargetView 失败\n"); return false; }
    double tRTV = platformGetTime();

    g_dx11.width = w; g_dx11.height = h;
    gpuprof::init(g_dx11.device);
    LOGI("[DX11] 初始化完成: %dx%d (设备=%.0fms DXGI=%.0fms SwapChain=%.0fms DComp=%.0fms RTV=%.0fms 总计=%.0fms)\n",
             w, h,
             (tDevice - tInitStart) * 1000,
             (tDxgi - tDevice) * 1000,
             (tSwapChain - tDxgi) * 1000,
             (tDComp - tSwapChain) * 1000,
             (tRTV - tDComp) * 1000,
             (tRTV - tInitStart) * 1000);

    // 6. 离屏场景RT (#9656: MSAA移除) — 全部渲染写 sceneTex,
    // dx11CompositeScene 出口blit(sceneTex→backbuffer)→Present。
    // (#2190: FXAA 已移除 — 离屏RT用于渲染/呈现分离架构本身)
    // (#2564 HDR收尾) 格式升 R16G16B16A16_FLOAT 消除逐pass 8bit量化:
    // LDR 模式语义=显示空间值(0-1, 与旧8bit逐pass量化同式, 全部采样点
    // 语义零变化); HDR 模式=线性光(>1可存, 出口blit统一ACES+PQ)。
    // 评估结论: 16F无sRGB视图, 全链维持shader端纯pow2.2约定(与现有
    // 散点采样点一致, 不引入硬件sRGB解码的toe段差异)。
    // 失败回退: rtv 保持 backbuffer 视图(直渲)
    {
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = w; td.Height = h;
        td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (SUCCEEDED(g_dx11.device->CreateTexture2D(&td, nullptr,
                                                     &g_dx11.sceneTex))) {
            g_dx11.device->CreateShaderResourceView(g_dx11.sceneTex, nullptr,
                                                    &g_dx11.sceneSrv);
            // rtv 从 backbuffer 视图切换到离屏视图 (backbuffer 视图释放)
            SAFE_RELEASE(g_dx11.rtv);
            if (SUCCEEDED(g_dx11.device->CreateRenderTargetView(
                    g_dx11.sceneTex, nullptr, &g_dx11.rtv)) && g_dx11.rtv) {
                // 清零 (全透明): 新建纹理内容未定义 — DComp PREMULTIPLIED 下
                // 随机 alpha>0 的未渲染区呈不透明黑 = "启动黑屏几秒"根因 (#9656)
                g_dx11.context->ClearRenderTargetView(g_dx11.rtv, k_sceneInitClear);
                LOGI("[DX11] 离屏场景RT就绪 (%dx%d)\n", w, h);
            } else {
                // RTV 创建失败: 回退 backbuffer 直渲
                SAFE_RELEASE(g_dx11.sceneTex);
                SAFE_RELEASE(g_dx11.sceneSrv);
                ID3D11Texture2D* backBuf = nullptr;
                g_dx11.swapChain->GetBuffer(0, IID_ID3D11Texture2D_,
                                            (void**)&backBuf);
                if (backBuf) {
                    g_dx11.device->CreateRenderTargetView(backBuf, nullptr,
                                                          &g_dx11.rtv);
                    backBuf->Release();
                }
            }
        }
    }

    return true;
}

// 左右翻转FB管线资源(定义见 dx11HoldFrameBlit 之后)
static void releaseFlipPipeline();

// (#2281 P2) bitblt 后备缓冲 UI 直绘 RTV 缓存: buffer指针→视图(缓存持有,
// 不每帧创建)。原实现每帧 CreateRTV+Release = 驱动对象 churn(epyc audit
// 实测稳态 ~93/s, 20min 累计11万) — NVIDIA 上驱动内部对象表膨胀同样有代价:
// 提交路径渐变慢 → 全管线减速(风主#10729实测 fps 500→300 渐降)。bitblt
// swapchain 的 buffer0 生命周期内稳定(GetBuffer(0)恒返同一纹理), 缓存即零
// churn; swapchain 重建(resize)/关停时清空。composite 仅主线程调用。
static std::map<ID3D11Texture2D*, ID3D11RenderTargetView*> s_bbRtvCache;
static ID3D11RenderTargetView* getBackbufRtv(ID3D11Texture2D* buf) {
    auto it = s_bbRtvCache.find(buf);
    if (it != s_bbRtvCache.end())
        return it->second;
    ID3D11RenderTargetView* rtv = nullptr;
    if (FAILED(g_dx11.device->CreateRenderTargetView(buf, nullptr, &rtv)) || !rtv)
        return nullptr;
    s_bbRtvCache[buf] = rtv;
    return rtv;
}
static void invalidateBackbufRtvCache(void) {
    for (auto& kv : s_bbRtvCache)
        kv.second->Release();
    s_bbRtvCache.clear();
}

// v39 插件上采样/抗锯齿器(#2100 DLSS插件) — 注册后优先于直拷
// (插件回调在渲染线程同步执行; 返回 false 逐帧回退内置路径)
static FccUpscaleFn s_upscalerFn = nullptr;
static bool s_upscalerReset = true;   // 尺寸/场景变化时置 true 供回调

void dx11RegisterUpscaler(FccUpscaleFn fn) {
    s_upscalerFn = fn;
    s_upscalerReset = true;   // 换实现时重置插件时序历史
    LOGI("[DX11] upscaler %s\n", fn ? "registered (DLSS/插件优先)" : "cleared (内置直拷)");
}
static void dx11UpscalerNotifyReset() { s_upscalerReset = true; }

// ============================================================================
// (#2564) 出口合成/UI离屏/FS镜像 — 资源状态块 (前置: dx11Resize/dx11Shutdown
// 释放点先于后部 composite 块定义处)
// ============================================================================
static ID3D11PixelShader*  s_exitPS   = nullptr;
static ID3D11SamplerState* s_exitSamp = nullptr;
static ID3D11Buffer*       s_exitCB   = nullptr;
static ID3D11Texture2D*    s_uiTex    = nullptr;   // ImGui 离屏层 (仅 HDR)
static ID3D11RenderTargetView* s_uiRtv = nullptr;
static ID3D11ShaderResourceView* s_uiSrv = nullptr;
static int                 s_uiW = 0, s_uiH = 0;
// 1x1 透明 dummy (HDR 且 uiTex 未就绪时占位 t1, 防 null SRV 采样 UB)
static ID3D11Texture2D*    s_uiDummy  = nullptr;
static ID3D11ShaderResourceView* s_uiDummySrv = nullptr;
static const float kPaperWhiteNits = 203.0f;   // sRGB 参考白 (ITU-R BT.2408)
static const float k_uiClear[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
// FS粒子层镜像 hold (8bit, 与 FS backbuffer 同格式 — 跨格式 CopyResource 非法)
static ID3D11Texture2D* s_fsHoldTex = nullptr;
static ID3D11ShaderResourceView* s_fsHoldSrv = nullptr;

bool dx11HdrOut() { return g_dx11.hdrOut; }

void dx11UiFrameRelease() {
    SAFE_RELEASE(s_uiSrv);
    SAFE_RELEASE(s_uiRtv);
    SAFE_RELEASE(s_uiTex);
    s_uiW = s_uiH = 0;
}

// (#13767) 信息栏 FPS 历史 FIFO (100ms 采样 × 4096)
constexpr int kFpsHistN = 4096;
static float s_fpsHist[kFpsHistN] = {};
static std::atomic<uint64_t> s_fpsHistSeq{0};
int dx11FpsHistCopy(float* out, int cap, uint64_t* seqOut) {
    uint64_t seq = s_fpsHistSeq.load(std::memory_order_relaxed);
    if (seqOut) *seqOut = seq;
    int n = (int)(seq < (uint64_t)kFpsHistN ? seq : kFpsHistN);
    if (n > cap) n = cap;
    // 时间序: 最旧→最新 (seq-n .. seq-1)
    for (int i = 0; i < n; i++)
        out[i] = s_fpsHist[(seq - (uint64_t)n + (uint64_t)i) % kFpsHistN];
    return n;
}

static void releaseFsHoldResources() {
    SAFE_RELEASE(s_fsHoldSrv);
    SAFE_RELEASE(s_fsHoldTex);
}

// 1x1 透明 dummy (主线程 Create* 直建, 与 hold 族查询化约束一致)
static bool ensureUiDummy() {
    if (s_uiDummySrv) return true;
    if (!g_dx11.device) return false;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = 1; td.Height = 1;
    td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    const uint32_t zero = 0;   // 透明黑
    D3D11_SUBRESOURCE_DATA init = { &zero, 4, 0 };
    if (SUCCEEDED(g_dx11.device->CreateTexture2D(&td, &init, &s_uiDummy)))
        g_dx11.device->CreateShaderResourceView(s_uiDummy, nullptr,
                                                &s_uiDummySrv);
    return s_uiDummySrv != nullptr;
}

// 呈现目标重建 — 离屏场景RT(sceneTex R16F + SRV + RTV, 预乘全透明清零), 失败
// 回退 backbuffer 直渲视图。语义同 dx11Init 第6步; dx11Resize 与 #2665 wid
// 合成路径换链后共用此实现（换交换链后旧 buffer/RTV 全部作废）。
static bool dx11RebuildSceneRT(int w, int h) {
    SAFE_RELEASE(g_dx11.rtv);
    SAFE_RELEASE(g_dx11.sceneSrv);
    SAFE_RELEASE(g_dx11.sceneTex);
    if (!g_dx11.device || w <= 0 || h <= 0) return false;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = (UINT)w; td.Height = (UINT)h;
    td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (SUCCEEDED(g_dx11.device->CreateTexture2D(&td, nullptr,
                                                 &g_dx11.sceneTex)) && g_dx11.sceneTex) {
        g_dx11.device->CreateShaderResourceView(g_dx11.sceneTex, nullptr,
                                                &g_dx11.sceneSrv);
        if (SUCCEEDED(g_dx11.device->CreateRenderTargetView(
                g_dx11.sceneTex, nullptr, &g_dx11.rtv)) && g_dx11.rtv) {
            g_dx11.context->ClearRenderTargetView(g_dx11.rtv, k_sceneInitClear);
            return true;
        }
        SAFE_RELEASE(g_dx11.sceneTex);
        SAFE_RELEASE(g_dx11.sceneSrv);
    }
    ID3D11Texture2D* backBuf = nullptr;   // 回退: backbuffer 直渲
    if (g_dx11.swapChain) {
        g_dx11.swapChain->GetBuffer(0, IID_ID3D11Texture2D_, (void**)&backBuf);
        if (backBuf) {
            g_dx11.device->CreateRenderTargetView(backBuf, nullptr, &g_dx11.rtv);
            backBuf->Release();
        }
    }
    return g_dx11.rtv != nullptr;
}

void dx11Resize(int w, int h) {
    if (!g_dx11.swapChain || (g_dx11.width == w && g_dx11.height == h)) return;    SAFE_RELEASE(g_dx11.rtv);
    SAFE_RELEASE(g_dx11.sceneSrv);
    SAFE_RELEASE(g_dx11.sceneTex);
    // #2100: ResizeBuffers (呈现线程已回退, 同步架构无并发)
    // WAITABLE_OBJECT 交换链必须传同标志否则 DXGI_ERROR_INVALIDCALL
    UINT rsFlags = pkScWaitableFlag() ? DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT : 0;
    HRESULT hr = g_dx11.swapChain->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, rsFlags);
    if (SUCCEEDED(hr) && pkScWaitableFlag()) {
        // ResizeBuffers 后按文档重取 waitable 句柄(句柄可能被重循环)
        IDXGISwapChain2* sc2 = nullptr;
        if (SUCCEEDED(g_dx11.swapChain->QueryInterface(
                __uuidof(IDXGISwapChain2), (void**)&sc2)) && sc2) {
            sc2->SetMaximumFrameLatency(latencyCap());   // (#2316令3) 3→2: 在途≤2帧 (诊断env可覆盖)
            pkLatencyHandle() = sc2->GetFrameLatencyWaitableObject();
            pkLatencySc() = g_dx11.swapChain;
            sc2->Release();
        }
    }
    if (SUCCEEDED(hr)) {
        invalidateBackbufRtvCache();  // (#2281 P2) 旧交换链 buffer 视图作废
        // (#2564) HDR: ResizeBuffers 后重申色彩空间 (状态理论保留, 防御重申)
        if (g_dx11.hdrOut) {
            IDXGISwapChain3* sc3 = nullptr;
            if (SUCCEEDED(g_dx11.swapChain->QueryInterface(
                    __uuidof(IDXGISwapChain3), (void**)&sc3)) && sc3) {
                sc3->SetColorSpace1(
                    DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
                sc3->Release();
            }
        }
        dx11UiFrameRelease();   // (#2564) ImGui 离屏 UI 层随尺寸重建
        // 场景RT重建(离屏 sceneTex, 失败回退 backbuffer 直渲) — helper见本文件上方
        dx11RebuildSceneRT(w, h);
        g_dx11.width = w; g_dx11.height = h;
        dx11HoldFrameInvalidate();
        dx11UpscalerNotifyReset();   // v39: 尺寸变化 → 插件(DLSS)重置时序历史
    }
}

void dx11Shutdown() {
    gpuprof::shutdown();
    gpuDbgReleasePool();     // (#2354) gpuDbg query 池先于 device 释放
    invalidateBackbufRtvCache();  // (#2281 P2) 视图须先于 device 释放
    dx11FsOverlayRelease(); // overlay交换链先于设备释放
    dx11HoldFrameInvalidate();
    releaseFlipPipeline();  // 翻转FB管线
    scenesnap::release();   // (#2563) 共享场景快照先于 device 释放
    releaseFsHoldResources();   // (#2564) FS镜像hold
    dx11UiFrameRelease();       // (#2564) ImGui离屏UI层
    SAFE_RELEASE(s_exitPS);
    SAFE_RELEASE(s_exitSamp);
    SAFE_RELEASE(s_exitCB);
    SAFE_RELEASE(s_uiDummySrv);
    SAFE_RELEASE(s_uiDummy);
    SAFE_RELEASE(g_dx11.rtv);
    SAFE_RELEASE(g_dx11.sceneSrv);
    SAFE_RELEASE(g_dx11.sceneTex);
    SAFE_RELEASE(g_dx11.dcompVisual);
    SAFE_RELEASE(g_dx11.dcompTarget);
    SAFE_RELEASE(g_dx11.dcompDevice);
    SAFE_RELEASE(g_dx11.swapChain);
    SAFE_RELEASE(g_dx11.dxgiFactory);
    SAFE_RELEASE(g_dx11.dxgiDevice);
    SAFE_RELEASE(g_dx11.context);
    SAFE_RELEASE(g_dx11.device);
    if (g_d3d11dll) { FreeLibrary(g_d3d11dll); g_d3d11dll = nullptr; }
    if (g_dcompdll) { FreeLibrary(g_dcompdll); g_dcompdll = nullptr; }
    if (g_d3dcompilerdll) { FreeLibrary(g_d3dcompilerdll); g_d3dcompilerdll = nullptr; }
}

// ============================================================================
// 全屏粒子全穿透overlay — DComp合成交换链 (GPU呈现, 零CPU拉伸)
// RT=窗口1:1(GPU纹理), 主线程仅 dx11UpdateTexture 上传(与图片粒子RT同量级
// 成本), 合成走DWM GPU; 不用 UPLW(4K全屏DIB逐帧CPU拷贝+系统重合成过慢)。
// ============================================================================

// render_backend_dx11.cpp 实现 (overlay绘制复用overlay VS/PS/混合态)
extern "C" void dx11DrawTexturedRectMaskedOnRTV(void *rtv, uint32_t texId, int x, int y,
                                                int w, int h, bool alphaBlend, bool flipY);

// overlay交换链内容是否已知为全透明帧 (true=无需ClearPresent早退)
// Present内容帧→false; ClearPresent→true; Release/重建→true(见各自实现)
static bool s_fsOvlContentEmpty = true;

bool dx11FsOverlayEnsure(HWND hwnd, int w, int h) {
    if (!g_dx11.device || !g_dx11.dcompDevice || !hwnd || w <= 0 || h <= 0)
        return false;
    if (g_dx11.fsSwapChain && g_dx11.fsRtv) {
        // 尺寸变化(主窗resize/显示器切换) → 重建交换链
        DXGI_SWAP_CHAIN_DESC1 cur = {};
        if (SUCCEEDED(g_dx11.fsSwapChain->GetDesc1(&cur)) &&
            (int)cur.Width == w && (int)cur.Height == h)
            return true;
        dx11FsOverlayRelease();
    }
    DXGI_SWAP_CHAIN_DESC1 scd = {};
    scd.Width = (UINT)w;
    scd.Height = (UINT)h;
    scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    scd.SampleDesc.Count = 1;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount = 2;
    scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    scd.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
    HRESULT hr = g_dx11.dxgiFactory->CreateSwapChainForComposition(
        (IUnknown *)g_dx11.device, &scd, nullptr, &g_dx11.fsSwapChain);
    if (FAILED(hr)) {
        LOGW("[DX11] FS overlay CreateSwapChainForComposition 失败: 0x%08lX\n",
                 (unsigned long)hr);
        return false;
    }
    hr = g_dx11.dcompDevice->CreateTargetForHwnd(hwnd, TRUE,
                                                 &g_dx11.fsDcompTarget);
    if (FAILED(hr)) {
        LOGW("[DX11] FS overlay CreateTargetForHwnd 失败: 0x%08lX\n",
                 (unsigned long)hr);
        dx11FsOverlayRelease();
        return false;
    }
    hr = g_dx11.dcompDevice->CreateVisual(&g_dx11.fsDcompVisual);
    if (SUCCEEDED(hr))
        hr = g_dx11.fsDcompVisual->SetContent((IUnknown *)g_dx11.fsSwapChain);
    if (SUCCEEDED(hr))
        hr = g_dx11.fsDcompTarget->SetRoot(g_dx11.fsDcompVisual);
    if (SUCCEEDED(hr))
        g_dx11.dcompDevice->Commit();
    if (FAILED(hr)) {
        LOGW("[DX11] FS overlay DComp visual 失败: 0x%08lX\n",
                 (unsigned long)hr);
        dx11FsOverlayRelease();
        return false;
    }
    ID3D11Texture2D *buf = nullptr;
    hr = g_dx11.fsSwapChain->GetBuffer(0, __uuidof(ID3D11Texture2D),
                                       (void **)&buf);
    if (SUCCEEDED(hr) && buf) {
        hr = g_dx11.device->CreateRenderTargetView(buf, nullptr, &g_dx11.fsRtv);
        buf->Release();
    }
    if (FAILED(hr) || !g_dx11.fsRtv) {
        LOGW("[DX11] FS overlay RTV 失败\n");
        dx11FsOverlayRelease();
        return false;
    }
    LOGI("[DX11] FS overlay 就绪: %dx%d\n", w, h);
    // 新交换链内容未定义(非空帧) — 置false让首次停用的ClearPresent
    // 兜底清一次(正常路径随后紧跟内容Present会再置false, 无行为差异)
    s_fsOvlContentEmpty = false;
    return true;
}

void dx11FsOverlayPresent(uint32_t texId, int w, int h) {
    if (!g_dx11.fsSwapChain || !g_dx11.fsRtv || !g_dx11.context)
        return;
    FLOAT clr[4] = {0, 0, 0, 0}; // 预乘透明
    g_dx11.context->ClearRenderTargetView(g_dx11.fsRtv, clr);
    // F#2173: flipY=true — FS层源=粒子RT SRV直通(顶行在前, 附录A#0);
    // 旧false对应GL PBO回读底行数据, DX直通后按顶行语义采样
    dx11DrawTexturedRectMaskedOnRTV(g_dx11.fsRtv, texId, 0, 0, w, h, true, true);
    // 左右翻转 — FS层与主RT同轴镜像(鱼群等FS内容对齐镜像水面)
    if (g_viewer.flipHRendered()) {
        float sxScale = (g_viewer.screenW > 0.0f)
                            ? (float)g_dx11.width / g_viewer.screenW
                            : 1.0f;
        float cxPx = (g_viewer.screenW * 0.5f + g_viewer.offsetX) * sxScale;
        dx11FsOverlayFlipH(cxPx / (float)g_dx11.width);
    }
    g_dx11.fsSwapChain->Present(0, 0);
    s_fsOvlContentEmpty = false; // 已呈现内容帧
}

// 呈现全透明帧并标记交换链为空 — 隐藏overlay前调用,
// 消除SW_HIDE期间DComp visual残留旧帧(下一会话SW_SHOWNA重显时DWM先合成
// 旧帧=闪现上次全屏粒子)。幂等: 已是空帧早退(停用期每帧调用零开销)。
void dx11FsOverlayClearPresent() {
    if (!g_dx11.fsSwapChain || !g_dx11.fsRtv || !g_dx11.context)
        return;
    if (s_fsOvlContentEmpty)
        return; // 交换链内容已是全透明, 无需重复Present
    FLOAT clr[4] = {0, 0, 0, 0}; // 预乘透明
    g_dx11.context->ClearRenderTargetView(g_dx11.fsRtv, clr);
    g_dx11.fsSwapChain->Present(0, 0);
    s_fsOvlContentEmpty = true;
}

void dx11FsOverlayRelease() {
    // 先解绑RTV防context持有释放后的视图
    if (g_dx11.context && g_dx11.fsRtv) {
        ID3D11RenderTargetView *nullRtv = nullptr;
        g_dx11.context->OMSetRenderTargets(1, &nullRtv, nullptr);
    }
    SAFE_RELEASE(g_dx11.fsRtv);
    SAFE_RELEASE(g_dx11.fsDcompVisual);
    SAFE_RELEASE(g_dx11.fsDcompTarget);
    SAFE_RELEASE(g_dx11.fsSwapChain);
    releaseFsHoldResources();   // (#2564) FS镜像hold与fsSwapChain同生命周期
    s_fsOvlContentEmpty = true; // 无交换链=无残留
}

// ============================================================================
// (#2316) 直渲后备缓冲快速路径
// 特效级别=无 且无 upscaler 插件时: 本帧跳过离屏 sceneTex 中转,
// 图片/hold/清屏直绘后备缓冲 — composite 的全屏 CopyResource(4K下
// ~66MB/帧显存带宽) 免除, 弱 iGPU 上省 1.5~2.5ms GPU。
// 安全性: 天空/海洋/水波/粒子/布料/摆动/挂饰等全部特效 pass 在
// fx=无 时经 effectsDisabled() 旁路不渲染, 无内容画错目标风险;
// 渲染顺序(图片→特效→UI)与原路径等价; alpha 清屏语义不变。
// ============================================================================
static bool s_directBB = false;   // 本帧直渲(dx11BeginFrame 更新)

static bool dx11UseDirectBackbuf() {
    if (g_fastRenderMode) return false;      // WARP: present 端回读 sceneTex
    // (#2564) HDR 禁直渲: HDR 时序=ImGui→uiTex→composite 出口合成(含UI),
    // 直渲帧 UI 落 uiTex 后无人合成 → 后备缓冲缺 UI。HDR 场景恒走 sceneTex。
    if (g_dx11.hdrOut) return false;
    // (#2550) UPLW 呈现禁用直渲: UPLW 架构=帧内容(图片+特效+UI)统一进
    // sceneTex — composite 对 UPLW 早退仅重绑 sceneTex(dx11CompositeScene),
    // present 端回读 sceneTex。直渲会把图片直绘 backbuffer → 图片与UI
    // 分裂在两纹理, 回读只见UI不见图片 → Intel 核显(启动默认档 fx=无即
    // 满足直渲条件)UPLW 上屏无画面。swapchain 在 UPLW 下闲置, 直渲省的
    // composite 拷贝本就被 UPLW 早退跳过, 禁用零性能损失。
    // (#2665) 判定用 dx11UplwPresentActive(): wid合成接管时像素流是GPU直呈,
    // 不再回读 sceneTex → 直渲(免全屏拷贝)成立且更省。
    if (dx11UplwPresentActive()) return false;
    if (!aq::effectsDisabled()) return false; // 仅特效全禁
    if (s_upscalerFn) return false;           // DLSS 插件链需 sceneTex 源
    return g_dx11.swapChain != nullptr && g_dx11.rtv != nullptr;
}

// (#3072②) 本帧直渲标志 (dx11BeginFrame 按 dx11UseDirectBackbuf 更新)
bool dx11FrameDirectBackbuf() { return s_directBB; }

// 本帧渲染目标视图: 直渲=backbuffer0(按指针缓存RTV), 否则 sceneTex
static ID3D11RenderTargetView* dx11FrameRTV() {
    if (!s_directBB) return g_dx11.rtv;
    ID3D11Texture2D* buf = nullptr;
    if (!g_dx11.swapChain ||
        FAILED(g_dx11.swapChain->GetBuffer(0, IID_ID3D11Texture2D_,
                                           (void**)&buf)) || !buf)
        return g_dx11.rtv;   // 失败安全回落
    ID3D11RenderTargetView* rtv = getBackbufRtv(buf);
    buf->Release();
    return rtv ? rtv : g_dx11.rtv;
}

// (#3082) 帧内墙钟 — 开图期一次性重成本 (PSO/驱动 JIT、大上传) 防同帧堆叠闸;
// 主循环每帧起点登记, 子系统据此把超预算的重工作顺延到下一帧。
static double s_frameWallStart = 0.0;
void dx11SetFrameWallStart(double t) { s_frameWallStart = t; }
double dx11FrameElapsedMs() {
    return s_frameWallStart > 0.0 ? (platformGetTime() - s_frameWallStart) * 1000.0 : 0.0;
}

void dx11BeginFrame() {
    // 先释放隔帧retire的纹理(上一帧已Present, GPU引用已解除)
    render::dx11FlushRetiredTextures();
    // #2563: 帧边界 — 基底重绘必然使共享场景快照全量过期
    // (#2795) 全帧全量失效免除: 图片区域每帧由 ps_light dirty(lbox) 链
    // 增量刷新 (覆盖图片 bbox); letterbox 区域无特效消费者采样且内容恒=
    // 清屏色 — 陈旧不可观测。原每帧 dirtyAll → ps_sky 首个 srv() 全屏 4K
    // CopyResource 重建 (~0.13ms/帧) 消灭。首帧/分辨率变化时仍全量
    // (resize 后旧尺寸快照区域失效); 稀有全屏写路径 (holdBlit 等) 各自
    // dirtyAll 声明 (#2569 探测防御保留)。
    static int s_snapEverW = 0, s_snapEverH = 0;
    if (s_snapEverW != g_dx11.width || s_snapEverH != g_dx11.height) {
        s_snapEverW = g_dx11.width;
        s_snapEverH = g_dx11.height;
        scenesnap::dirtyAll();
    }
    // #9656: MSAA 已移除 — 统一离屏 sceneTex 渲染 (合成直拷至 Present)
    // (#2316) 直渲后备缓冲快速路径: 特效全禁+无upscaler时本帧跳过
    // sceneTex 中转 (composite 的全屏 CopyResource 免除)
    s_directBB = dx11UseDirectBackbuf();
    ID3D11RenderTargetView* rtv = dx11FrameRTV();
    g_dx11.context->OMSetRenderTargets(1, &rtv, nullptr);
    D3D11_VIEWPORT vp = {};
    vp.Width = (float)g_dx11.width;
    vp.Height = (float)g_dx11.height;
    vp.MaxDepth = 1.0f;
    g_dx11.context->RSSetViewports(1, &vp);
    // (#2948架构纪律) 帧起点绑定屏障 — D3D11 context 绑定是粘性的, 上一帧他趟
    // 遗留的 CB/SRV 会被本帧"声明该槽位但未绑定"的 shader 读到(#2948: 粒子
    // ParticleMeshVSParams 留在 VS b1 → vs.hlsl DeformCB 误判 enabled → 底图整张
    // 不写 → sceneTex alpha 恒0 → 全窗半透明)。每帧把 VS/PS 的 b/t/s 全部置 null:
    // "未绑=读0"成为可预期语义, 跨帧遗留类问题从架构上归零; 每个 pass 必须自绑
    // 其 shader 用到的槽位(违规者由 dx11_slot_audit 检测报错)。6次批量调用µs级。
    // 诊断开关: FCC_BIND_BARRIER=0 关闭屏障(二分定位"依赖跨帧继承"的 pass 用)。
    static const bool s_barrierOn = [] {
        const char* e = fcc::envGet("FCC_BIND_BARRIER");
        return !(e && e[0] == '0');
    }();
    if (s_barrierOn) {
    static ID3D11ShaderResourceView* s_barSrv[64] = {};
    static ID3D11Buffer* s_barCb[16] = {};
    static ID3D11SamplerState* s_barSamp[16] = {};
    g_dx11.context->VSSetConstantBuffers(0, 16, s_barCb);
    g_dx11.context->PSSetConstantBuffers(0, 16, s_barCb);
    g_dx11.context->VSSetShaderResources(0, 64, s_barSrv);
    g_dx11.context->PSSetShaderResources(0, 64, s_barSrv);
    g_dx11.context->VSSetSamplers(0, 16, s_barSamp);
    g_dx11.context->PSSetSamplers(0, 16, s_barSamp);
    }
}

void dx11Clear(float r, float g, float b, float a) {
    float color[4] = { r, g, b, a };
    ID3D11RenderTargetView* rtv = dx11FrameRTV();
    if (!rtv) return;
    g_dx11.context->ClearRenderTargetView(rtv, color);
}

// ============================================================================
// 上一帧保持 — 禁止切换时 alpha=0 漏出桌面
// ============================================================================
static ID3D11Texture2D* s_holdTex = nullptr;
static ID3D11ShaderResourceView* s_holdSrv = nullptr;
static ID3D11VertexShader* s_holdVS = nullptr;
static ID3D11PixelShader* s_holdPS = nullptr;
static ID3D11SamplerState* s_holdSamp = nullptr;
static ID3D11BlendState* s_holdBlend = nullptr;
static ID3D11RasterizerState* s_holdRS = nullptr;
static ID3D11DepthStencilState* s_holdDSS = nullptr;
static int s_holdW = 0, s_holdH = 0;
static bool s_holdValid = false;
// #2228 hold/flip 后台编译闸+版本闸(声明前置: dx11HoldPipelineReload 用)
static fcc::shaderbg::Gate s_holdBgGate;   // #3112 五件套样板闸
static int s_holdTriedGen = -1;   // 已派发过的版本(失败后不再每帧重派)

// shader 源码外部化到 res/shaders/hlsl/backend/*.hlsl (经 shaderMgr 加载+热重载)

static void releaseHoldResources() {
    SAFE_RELEASE(s_holdSrv);
    SAFE_RELEASE(s_holdTex);
    s_holdW = s_holdH = 0;
    s_holdValid = false;
}

bool dx11HoldFrameValid() {
    return s_holdValid && s_holdTex && s_holdSrv &&
           s_holdW == g_dx11.width && s_holdH == g_dx11.height;
}

void dx11HoldFrameInvalidate() {
    releaseHoldResources();
}

// hold pipeline 热重载 — 释放旧 shader; #2228: kick 后台重建(主线程
// 不再 lazy 同步编译, ensure* 查询化见下)
void dx11HoldPipelineReload() {
    SAFE_RELEASE(s_holdVS);
    SAFE_RELEASE(s_holdPS);
    SAFE_RELEASE(s_holdSamp);
    SAFE_RELEASE(s_holdBlend);
    SAFE_RELEASE(s_holdRS);
    SAFE_RELEASE(s_holdDSS);
    releaseFlipPipeline();   // 翻转FB管线同组热重载
    s_holdTriedGen = -1;     // #2228 释放后强制允许重派(版本闸只防失败重试风暴)
    dx11HoldKickBgCompile(); // #2228 后台重建自愈(legacy回调路径)
}

static bool ensureHoldTex(int w, int h) {
    if (w < 1 || h < 1 || !g_dx11.device) return false;
    if (s_holdTex && s_holdW == w && s_holdH == h && s_holdSrv) return true;
    releaseHoldResources();
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = (UINT)w;
    td.Height = (UINT)h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    // (#2564) 与 sceneTex 同格式(16F) — CopyResource 源须同格式;
    // 语义随模式(显示空间/线性光), hold_ps 恒等直读零换算
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &s_holdTex)))
        return false;
    if (FAILED(g_dx11.device->CreateShaderResourceView(s_holdTex, nullptr, &s_holdSrv))) {
        SAFE_RELEASE(s_holdTex);
        return false;
    }
    s_holdW = w;
    s_holdH = h;
    return true;
}

static bool ensureHoldPipeline() {
    // #2228 查询化: 主线程永不做 D3DCompile(旧路径撞后台编译风暴的
    // ShBuild 锁每帧等10s=UI卡死根因)。有对象→继续; 无→kick 后台编译
    // +本帧跳过该 blit(编译完成 adopt 后自动恢复)。
    if (s_holdVS && s_holdPS && s_holdSamp && s_holdBlend) return true;
    if (!g_dx11.device) return false;
    dx11HoldKickBgCompile();
    return false;
}

void dx11HoldFrameCapture() {
    if (!g_dx11.context || !g_dx11.swapChain) return;
    // (#2795) hold 仅作切图/rebuild 过渡铺底 (dx11HoldFrameBlit, 无 ImGui)
    // — 4K 全屏 CopyResource ~0.18ms/帧无谓; 已有有效 hold 时每 8 帧抓
    // 一次 (≈125ms 新鲜度, 过渡铺底无感); 首帧/失效后立即抓
    static unsigned s_holdCapTick = 0;
    if (s_holdValid && ((++s_holdCapTick & 7u) != 0u)) return;
    s_holdCapTick = 0;
    int w = g_dx11.width, h = g_dx11.height;
    if (!ensureHoldTex(w, h)) return;

    ID3D11RenderTargetView* nullRtv = nullptr;
    g_dx11.context->OMSetRenderTargets(1, &nullRtv, nullptr);

    // #9656: MSAA 移除 — 离屏 sceneTex 直接拷贝 (无 resolve)
    // (#2316) 直渲路径: 本帧内容在后备缓冲, 从后备缓冲拷
    if (g_dx11.sceneTex && !s_directBB) {
        g_dx11.context->CopyResource(s_holdTex, g_dx11.sceneTex);
    } else {
        ID3D11Texture2D* backBuf = nullptr;
        if (FAILED(g_dx11.swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D),
                                                (void**)&backBuf)) ||
            !backBuf)
            return;
        g_dx11.context->CopyResource(s_holdTex, backBuf);
        backBuf->Release();
    }
    s_holdValid = true;

    // 恢复当前帧 RT (#2316: 直渲时为后备缓冲视图)
    ID3D11RenderTargetView* cur = dx11FrameRTV();
    g_dx11.context->OMSetRenderTargets(1, &cur, nullptr);
}

void dx11HoldFrameBlit() {
    if (!dx11HoldFrameValid() || !g_dx11.context) return;
    if (!ensureHoldPipeline()) return;
    ID3D11RenderTargetView* cur = dx11FrameRTV();   // (#2316) 直渲适配
    g_dx11.context->OMSetRenderTargets(1, &cur, nullptr);
    D3D11_VIEWPORT vp = {};
    vp.Width = (float)g_dx11.width;
    vp.Height = (float)g_dx11.height;
    vp.MaxDepth = 1.0f;
    g_dx11.context->RSSetViewports(1, &vp);
    g_dx11.context->OMSetBlendState(s_holdBlend, nullptr, 0xffffffff);
    g_dx11.context->OMSetDepthStencilState(s_holdDSS, 0);
    g_dx11.context->RSSetState(s_holdRS);
    g_dx11.context->IASetInputLayout(nullptr);
    g_dx11.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_dx11.context->VSSetShader(s_holdVS, nullptr, 0);
    g_dx11.context->PSSetShader(s_holdPS, nullptr, 0);
    g_dx11.context->PSSetShaderResources(0, 1, &s_holdSrv);
    g_dx11.context->PSSetSamplers(0, 1, &s_holdSamp);
    g_dx11.context->Draw(3, 0);
    ID3D11ShaderResourceView* nullSrv = nullptr;
    g_dx11.context->PSSetShaderResources(0, 1, &nullSrv);
    // (#2569) 写主 RT(hold铺底=全屏写) — 检测器实测(w3换图间隙帧): holdBlit
    // 后同帧仍有特效消费者(sky/ripples 的 srv()) → 非帧末安全区, 须全屏
    // 失效声明; note 先行保留"若 dirtyAll 被移除"的探测防御
    scenesnap::dbgNoteMainRtWrite("holdBlit");
    scenesnap::dirtyAll();
}

// ============================================================================
// 左右翻转 — 翻转渲染完成的FB(而非图片本身)。
// 主RT: 全部内容(图片+柔体+水波+摆动+挂饰+粒子overlay)画完后、hold/ImGui
// 之前镜像(见 main_dx11 调用点); FS粒子层: dx11FsOverlayPresent 内镜像。
// 镜像轴 = 图像显示中心(同旋转"绕中心变换"语义: isPointOnImage 等中心
// 对称命中测试不受影响; 曲线交互经 normalizedToScreen/screenToNormalized
// 的同轴镜像保持贴合)。水波/特效区域随内容一起镜像 → 整链一致。
// mirrorUC = 镜像轴归一化u(图像中心像素x / 窗口像素宽)。
// ============================================================================
static ID3D11VertexShader* s_flipVS = nullptr;
static ID3D11Buffer* s_flipCB = nullptr;

static void releaseFlipPipeline() {
    SAFE_RELEASE(s_flipVS);
    SAFE_RELEASE(s_flipCB);
}

static bool ensureFlipPipeline() {
    // #2228 查询化: 同 ensureHoldPipeline — 主线程零编译, 缺对象→kick后台
    if (s_flipVS && s_flipCB) return true;
    if (!g_dx11.device) return false;
    dx11HoldKickBgCompile();
    return false;
}

// ============================================================================
// #2228 hold/flip 管线后台编译 + 主线程换装 — blob 模式(同 ocean #2180:
// bg 零设备调用); 消除主线程帧路径同步编译(镜像开启时 dx11FlipFrameH/
// dx11FsOverlayFlipH 每帧走 ensure*, 旧路径撞后台编译风暴的 ShBuild
// 锁每帧等10s = UI卡死根因之一)。
// (闸变量 s_holdBgGate/s_holdTriedGen 声明见上方 hold 静态块)
// ============================================================================

bool dx11HoldTryBeginBgCompile() { return s_holdBgGate.tryBegin(); }
void dx11HoldEndBgCompile() { s_holdBgGate.end(); }

void Dx11HoldBuild::release() {
    if (vsB) vsB->Release();
    if (psB) psB->Release();
    if (flipB) flipB->Release();
    if (exitB) exitB->Release();
    *this = Dx11HoldBuild{};
}

// 任意线程: 纯 D3DCompile 产 blob (源码经 getSourceCopy 锁内拷贝)。
// (#2349) 3条并行编译(原逐条串行)。(#2564) +composite_exit_ps 出口合成(必需)。
bool dx11HoldCompileBg(Dx11HoldBuild& b) {
    std::string vsSrc, psSrc, flipSrc, exitSrc;
    if (!shaderMgr::getSourceCopy("hlsl/backend/hold_vs.hlsl", "dx11-hold",
                                  vsSrc) ||
        !shaderMgr::getSourceCopy("hlsl/backend/hold_ps.hlsl", "dx11-hold",
                                  psSrc) ||
        !shaderMgr::getSourceCopy("hlsl/backend/hold_vs_flip.hlsl", "dx11-hold",
                                  flipSrc) ||
        !shaderMgr::getSourceCopy("hlsl/backend/composite_exit_ps.hlsl",
                                  "dx11-hold", exitSrc)) {
        LOGW("[hold] 热重载bg: shader 源文件缺失\n");
        return false;
    }
    Dx11ShTask tasks[4];
    tasks[0].src = std::move(vsSrc);
    tasks[0].entry = "main"; tasks[0].target = "vs_5_0";
    tasks[1].src = std::move(psSrc);
    tasks[1].entry = "main"; tasks[1].target = "ps_5_0";
    tasks[2].src = std::move(flipSrc);
    tasks[2].entry = "main"; tasks[2].target = "vs_5_0";
    tasks[3].src = std::move(exitSrc);
    tasks[3].entry = "main"; tasks[3].target = "ps_5_0";
    std::vector<Dx11ShTask> tv(tasks, tasks + 4);
    std::vector<ID3DBlob*> blobs;
    dx11CompileShadersParallel(tv, blobs);
    b.release();
    if (!blobs[0] || !blobs[1] || !blobs[3]) {
        LOGW("[hold] 热重载bg: 主/出口 shader 编译失败, 保留旧shader\n");
        for (auto* p : blobs) if (p) p->Release();
        return false;
    }
    b.vsB = blobs[0];
    b.psB = blobs[1];
    // flip VS 可选: 失败只停用镜像blit, 不阻断 hold 主链
    if (blobs[2])
        b.flipB = blobs[2];
    else
        LOGW("[hold] flip VS bg 编译失败 (镜像blit本周期停用)\n");
    b.exitB = blobs[3];
    return true;
}

// 主线程: blob → 设备对象 + 换装 (全成功才替换; 失败自清保留旧)
void dx11HoldAdoptShaders(Dx11HoldBuild& b) {
    if (!g_dx11.device || !b.vsB || !b.psB || !b.exitB) {
        LOGW("[hold] 热重载: 换装产物不完整, 保留旧shader\n");
        b.release();
        return;
    }
    ID3D11VertexShader* vs = nullptr;
    if (FAILED(g_dx11.device->CreateVertexShader(
            b.vsB->GetBufferPointer(), b.vsB->GetBufferSize(), nullptr,
            &vs)) ||
        !vs) {
        b.release();
        LOGW("[hold] 主线程 VS Create 失败, 保留旧shader\n");
        return;
    }
    ID3D11PixelShader* ps = nullptr;
    if (FAILED(g_dx11.device->CreatePixelShader(
            b.psB->GetBufferPointer(), b.psB->GetBufferSize(), nullptr,
            &ps)) ||
        !ps) {
        vs->Release();
        b.release();
        LOGW("[hold] 主线程 PS Create 失败, 保留旧shader\n");
        return;
    }
    ID3D11PixelShader* exitPs = nullptr;
    if (FAILED(g_dx11.device->CreatePixelShader(
            b.exitB->GetBufferPointer(), b.exitB->GetBufferSize(), nullptr,
            &exitPs)) ||
        !exitPs) {
        vs->Release();
        ps->Release();
        b.release();
        LOGW("[hold] 主线程 出口PS Create 失败, 保留旧shader\n");
        return;
    }
    ID3D11VertexShader* flip = nullptr;
    if (b.flipB) {
        if (FAILED(g_dx11.device->CreateVertexShader(
                b.flipB->GetBufferPointer(), b.flipB->GetBufferSize(),
                nullptr, &flip)) ||
            !flip)
            LOGW("[hold] flip VS 主线程创建失败 (镜像blit保留旧)\n");
    }
    SAFE_RELEASE(s_holdVS);
    SAFE_RELEASE(s_holdPS);
    s_holdVS = vs;
    s_holdPS = ps;
    SAFE_RELEASE(s_exitPS);
    s_exitPS = exitPs;
    if (flip) {
        SAFE_RELEASE(s_flipVS);
        s_flipVS = flip;
    }
    // 配套状态对象 (幂等: 仅缺失时创建)
    if (!s_holdSamp) {
        D3D11_SAMPLER_DESC sd = {};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        g_dx11.device->CreateSamplerState(&sd, &s_holdSamp);
    }
    if (!s_holdBlend) {
        D3D11_BLEND_DESC bd = {};
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        g_dx11.device->CreateBlendState(&bd, &s_holdBlend);
    }
    if (!s_holdRS) {
        D3D11_RASTERIZER_DESC rd = {};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        g_dx11.device->CreateRasterizerState(&rd, &s_holdRS);
    }
    if (!s_holdDSS) {
        D3D11_DEPTH_STENCIL_DESC dd = {};
        dd.DepthEnable = FALSE;
        g_dx11.device->CreateDepthStencilState(&dd, &s_holdDSS);
    }
    if (!s_flipCB) {
        D3D11_BUFFER_DESC bd = {};
        bd.ByteWidth = 16;
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        g_dx11.device->CreateBuffer(&bd, nullptr, &s_flipCB);
    }
    b.release();   // blob 消费完毕释放
    LOGI("[hold] 热重载: shader 重建成功\n");
}

// 首编/缺失后台派发: 主线程 ensure*/warmUp 发现无可用 shader 时调用
void dx11HoldKickBgCompile() {
    fcc::shaderbg::kick<Dx11HoldBuild>(s_holdBgGate, s_holdTriedGen,
                                       dx11HoldCompileBg,
                                       dx11HoldAdoptShaders);
}

// 共用: 把指定SRV内容按镜像轴 blit 回 rtv (不透明替换, 状态同 dx11HoldFrameBlit)
// (#2564) srv 参数化: 主RT hold=16F / FS overlay hold=8bit(与各自 CopyResource
// 源同格式 — 跨格式 CopyResource 非法), 语义均为恒等直读
static void mirroredBlitToRtv(ID3D11RenderTargetView* rtv, float mirrorUC,
                              ID3D11ShaderResourceView* srv = nullptr) {
    if (!g_dx11.context || !rtv) return;
    if (!srv) srv = s_holdSrv;
    if (!srv) return;
    if (s_flipCB) {
        D3D11_MAPPED_SUBRESOURCE mapped;
        if (SUCCEEDED(g_dx11.context->Map(s_flipCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            float v[4] = { mirrorUC, 0.0f, 0.0f, 0.0f };
            memcpy(mapped.pData, v, sizeof(v));
            g_dx11.context->Unmap(s_flipCB, 0);
        }
    }
    g_dx11.context->OMSetRenderTargets(1, &rtv, nullptr);
    D3D11_VIEWPORT vp = {};
    vp.Width = (float)g_dx11.width;
    vp.Height = (float)g_dx11.height;
    vp.MaxDepth = 1.0f;
    g_dx11.context->RSSetViewports(1, &vp);
    g_dx11.context->OMSetBlendState(s_holdBlend, nullptr, 0xffffffff);
    g_dx11.context->OMSetDepthStencilState(s_holdDSS, 0);
    g_dx11.context->RSSetState(s_holdRS);
    g_dx11.context->IASetInputLayout(nullptr);
    g_dx11.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_dx11.context->VSSetShader(s_flipVS, nullptr, 0);
    if (s_flipCB)
        g_dx11.context->VSSetConstantBuffers(0, 1, &s_flipCB);
    g_dx11.context->PSSetShader(s_holdPS, nullptr, 0);
    g_dx11.context->PSSetShaderResources(0, 1, &srv);
    g_dx11.context->PSSetSamplers(0, 1, &s_holdSamp);
    g_dx11.context->Draw(3, 0);
    ID3D11ShaderResourceView* nullSrv = nullptr;
    g_dx11.context->PSSetShaderResources(0, 1, &nullSrv);
}

void dx11FlipFrameH(float mirrorUC) {
    if (!g_dx11.context || !g_dx11.swapChain) return;
    // 借用hold纹理抓取当前离屏RT内容
    // (主循环稍后会按同门禁重新capture最终帧, 此处仅作镜像源, 无副作用)
    dx11HoldFrameCapture();
    if (!dx11HoldFrameValid()) return;
    if (!ensureHoldPipeline() || !ensureFlipPipeline()) return;
    ID3D11RenderTargetView* cur = dx11FrameRTV();   // (#2316) 直渲适配
    mirroredBlitToRtv(cur, mirrorUC);
    // (#2569) 写主 RT(镜像blit, 帧末安全区) — 只 note 不 dirty (同 holdBlit)
    scenesnap::dbgNoteMainRtWrite("flipH");
}

// FS粒子层(独立交换链)镜像 — 与主RT同轴 (hold纹理定义见前置状态块)
void dx11FsOverlayFlipH(float mirrorUC) {
    if (!g_dx11.context || !g_dx11.fsSwapChain || !g_dx11.fsRtv) return;
    if (!ensureHoldPipeline() || !ensureFlipPipeline()) return;
    ID3D11Texture2D* fsBuf = nullptr;
    if (FAILED(g_dx11.fsSwapChain->GetBuffer(0, __uuidof(ID3D11Texture2D),
                                              (void**)&fsBuf)) || !fsBuf)
        return;
    if (!s_fsHoldTex) {
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = (UINT)g_dx11.width;
        td.Height = (UINT)g_dx11.height;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;   // 与 FS backbuffer 同格式
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        if (SUCCEEDED(g_dx11.device->CreateTexture2D(&td, nullptr,
                                                     &s_fsHoldTex)))
            g_dx11.device->CreateShaderResourceView(s_fsHoldTex, nullptr,
                                                    &s_fsHoldSrv);
        if (!s_fsHoldSrv) {
            releaseFsHoldResources();
            fsBuf->Release();
            return;
        }
    }
    ID3D11RenderTargetView* nullRtv = nullptr;
    g_dx11.context->OMSetRenderTargets(1, &nullRtv, nullptr);
    g_dx11.context->CopyResource(s_fsHoldTex, fsBuf);
    fsBuf->Release();
    mirroredBlitToRtv(g_dx11.fsRtv, mirrorUC, s_fsHoldSrv);
}

// ============================================================================
// (#2564) 全链统一出口合成 blit — sceneTex(R16G16B16A16_FLOAT) → 后备缓冲。
// sceneTex 升 16F 后跨格式 CopyResource 非法(源/目标格式必须一致) → 全屏
// triangle blit (composite_exit_ps.hlsl, 经 hold 族后台编译链产 PS):
//   LDR: 恒等直出 — 16F 显示值写 B8G8R8A8(硬件 round 量化, 与旧 8bit RT
//        逐 pass 写入同式; 中间精度升 16F = 色带消除, 对旧图仅 dither 级差)
//   HDR: ACES(与 skTonemap 同源 skAces) → UI over → pow(2.2) 回线性显示光
//        → 709→2020(BT.2087) → ×paper(203/10000) → PQ(ST2084) 10bit +
//        A2 alpha 有序 dither (ImGui 离屏 UI 合成; 回读端逆链见
//        dx11MapStagingToBgra R10G10B10A2 分支, 两端互逆)
// DX11 runtime sRGB view 评估结论: 16F 无 sRGB 视图; 全链维持 shader 端
// 纯 pow2.2 约定, 不引入硬件 sRGB 解码(toe 段差异破坏逐像素一致性)。
// ImGui 离屏 UI 帧开始: 绑定+清空 uiTex RTV (HDR 模式专用; LDR 返回 false)
bool dx11UiFrameBegin() {
    if (!g_dx11.hdrOut || !g_dx11.device || !g_dx11.context)
        return false;
    int w = g_dx11.width, h = g_dx11.height;
    if (s_uiTex && (s_uiW != w || s_uiH != h))
        dx11UiFrameRelease();
    if (!s_uiTex) {
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = (UINT)w;
        td.Height = (UINT)h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;   // ImGui 直绘显示域预乘
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &s_uiTex)))
            return false;
        g_dx11.device->CreateRenderTargetView(s_uiTex, nullptr, &s_uiRtv);
        g_dx11.device->CreateShaderResourceView(s_uiTex, nullptr, &s_uiSrv);
        if (!s_uiRtv || !s_uiSrv) { dx11UiFrameRelease(); return false; }
        s_uiW = w; s_uiH = h;
    }
    ensureUiDummy();
    ID3D11RenderTargetView* nullRtv = nullptr;
    g_dx11.context->OMSetRenderTargets(1, &nullRtv, nullptr);
    g_dx11.context->ClearRenderTargetView(s_uiRtv, k_uiClear);
    g_dx11.context->OMSetRenderTargets(1, &s_uiRtv, nullptr);
    D3D11_VIEWPORT vp = {};
    vp.Width = (float)w;
    vp.Height = (float)h;
    vp.MaxDepth = 1.0f;
    g_dx11.context->RSSetViewports(1, &vp);
    return true;
}

// 出口管线查询化 (对象缺失 → kick 后台编译, 本帧跳过合成=保持上一屏)
static bool ensureExitPipeline() {
    if (s_exitPS && s_exitSamp && s_exitCB && s_uiDummySrv) return true;
    if (!g_dx11.device) return false;
    // dummy/cb/sampler 是轻量设备对象 — 主线程直建 (Create* 快/无锁)
    ensureUiDummy();
    if (!s_exitSamp) {
        D3D11_SAMPLER_DESC sd = {};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;   // 1:1 blit 点采样
        sd.AddressU = sd.AddressV = sd.AddressW =
            D3D11_TEXTURE_ADDRESS_CLAMP;
        g_dx11.device->CreateSamplerState(&sd, &s_exitSamp);
    }
    if (!s_exitCB) {
        D3D11_BUFFER_DESC bd = {};
        bd.ByteWidth = 16;
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        g_dx11.device->CreateBuffer(&bd, nullptr, &s_exitCB);
    }
    if (!s_exitPS || !s_exitSamp || !s_exitCB || !s_uiDummySrv) {
        dx11HoldKickBgCompile();   // exit PS 在 hold 族后台编译 (见 adopt)
        return false;
    }
    return true;
}

// 出口 blit 执行: sceneTex(+HDR 时 uiTex) → rtv; 完成后 rtv 保持绑定
static void drawExitBlit(ID3D11RenderTargetView* rtv) {
    if (!g_dx11.context || !rtv || !g_dx11.sceneSrv) return;
    if (s_exitCB) {
        D3D11_MAPPED_SUBRESOURCE mp = {};
        if (SUCCEEDED(g_dx11.context->Map(s_exitCB, 0,
                                          D3D11_MAP_WRITE_DISCARD, 0, &mp))) {
            float v[4] = { g_dx11.hdrOut ? 1.0f : 0.0f,
                           kPaperWhiteNits, 0.0f, 0.0f };
            memcpy(mp.pData, v, sizeof(v));
            g_dx11.context->Unmap(s_exitCB, 0);
        }
    }
    ID3D11ShaderResourceView* srvs[2] = {
        g_dx11.sceneSrv,
        g_dx11.hdrOut ? (s_uiSrv ? s_uiSrv : s_uiDummySrv) : s_uiDummySrv };
    g_dx11.context->OMSetRenderTargets(1, &rtv, nullptr);
    D3D11_VIEWPORT vp = {};
    vp.Width = (float)g_dx11.width;
    vp.Height = (float)g_dx11.height;
    vp.MaxDepth = 1.0f;
    g_dx11.context->RSSetViewports(1, &vp);
    g_dx11.context->OMSetBlendState(s_holdBlend, nullptr, 0xffffffff);
    g_dx11.context->OMSetDepthStencilState(s_holdDSS, 0);
    g_dx11.context->RSSetState(s_holdRS);
    g_dx11.context->IASetInputLayout(nullptr);
    g_dx11.context->IASetPrimitiveTopology(
        D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_dx11.context->VSSetShader(s_holdVS, nullptr, 0);
    g_dx11.context->PSSetShader(s_exitPS, nullptr, 0);
    g_dx11.context->PSSetConstantBuffers(0, 1, &s_exitCB);
    g_dx11.context->PSSetShaderResources(0, 2, srvs);
    g_dx11.context->PSSetSamplers(0, 1, &s_exitSamp);
    g_dx11.context->Draw(3, 0);
    ID3D11ShaderResourceView* nullSrv[2] = { nullptr, nullptr };
    g_dx11.context->PSSetShaderResources(0, 2, nullSrv);
}

// (#2571) GPU 反色光标的落点 RT — 与 dx11CompositeScene/dx11Present 的上屏
// 路径严格一致。架构漂移回归修复: g_dx11.rtv 自离屏化起已是 sceneTex 视图,
// 光标若仍画它, composite 出口 blit 之后已无人消费 → 不上屏 (08-12 时
// g_dx11.rtv 曾是 backbuffer 语义, 当年正确)。
// ①纯WARP-fast/UPLW: present 回读 sceneTex 上屏, UI/光标统一画 sceneTex;
// ②HDR: backbuffer 是 PQ 编码域, 反色 blend(1-dst) 仅在感知域有意义 →
//   光标画 uiTex(sRGB 显示域), 出口 blit 随 UI 合成上屏 (调用点须在
//   dx11CompositeScene 之前);
// ③directBB/正常合成: 场景+UI 都已落 backbuffer → 光标画 buffer0。
ID3D11RenderTargetView* dx11CursorTargetRtv()
{
    if ((g_fastRenderMode && dx11IsWarpSoftwareAdapter()) || dx11UplwPresentActive())
        return g_dx11.rtv;                               // sceneTex (present 回读)
    if (dx11HdrOut())
        return s_uiRtv;                                  // HDR 离屏 UI 层
    if (!g_dx11.swapChain)
        return nullptr;
    ID3D11Texture2D* buf = nullptr;
    if (FAILED(g_dx11.swapChain->GetBuffer(0, IID_PPV_ARGS(&buf))) || !buf)
        return nullptr;
    ID3D11RenderTargetView* rtv = getBackbufRtv(buf);    // 指纹缓存, 内部持引用
    buf->Release();
    return rtv;
}

// #9656三改: 合成与呈现分离 — sceneTex → 后备缓冲 (出口 blit)。
// UI(ImGui) 在本函数之后直绘后备缓冲 (UI 文本清晰不被处理);
// (#2564) HDR 模式反转时序: ImGui 先画 uiTex (dx11UiFrameBegin), 本函数
// 合成 sceneTex+UI → 10bit 后备缓冲 (ACES+PQ 统一出口)。
// 完成后保持后备缓冲 RTV 绑定 (下一帧 dx11BeginFrame 重绑 sceneTex)。
// (#2354) 仅纯VM(WARP)快速模式: UI 保持画 sceneTex (UPLW端整体回读含UI);
// 真GPU fast(iGPU门控)与正常路径同走 sceneTex→backbuffer 出口blit+UI直绘BB。
void dx11CompositeScene() {
    if (g_fastRenderMode && dx11IsWarpSoftwareAdapter()) {
        if (g_dx11.rtv)
            g_dx11.context->OMSetRenderTargets(1, &g_dx11.rtv, nullptr);
        // (#2569) ImGui 随后直绘主 RT(帧末安全区) — 只 note 不 dirty
        scenesnap::dbgNoteMainRtWrite("uiMainRt");
        return;
    }
    // (#2354) Intel UPLW实验路径同款早退: UI 保持画 sceneTex (UPLW 端整体
    // 回读含UI, 见下方"仅纯VM快速模式"注) — 免 sceneTex→backbuffer 拷贝
    // (UPLW 模式 swapchain 闲置, 拷贝纯浪费)。(#2665) wid合成接管时不早退:
    // 像素流为 sceneTex→backbuffer→DComp 合成, UI 必须随 blit 上屏。
    if (dx11UplwPresentActive()) {
        if (g_dx11.rtv)
            g_dx11.context->OMSetRenderTargets(1, &g_dx11.rtv, nullptr);
        // (#2569) ImGui 随后直绘主 RT(帧末安全区) — 只 note 不 dirty
        scenesnap::dbgNoteMainRtWrite("uiMainRt");
        return;
    }
    // (#2316) 直渲快速路径: 本帧内容已在后备缓冲(UI随后直绘),
    // 跳过 sceneTex→backbuffer 全屏拷贝, 仅确保后备缓冲 RTV 绑定
    if (s_directBB) {
        ID3D11RenderTargetView* cur = dx11FrameRTV();
        if (cur)
            g_dx11.context->OMSetRenderTargets(1, &cur, nullptr);
        return;
    }
    if (!g_dx11.sceneTex || !g_dx11.swapChain) {
        // 早退: 保持 sceneTex RTV 绑定 (ImGui RenderDrawData 需非null RT)
        if (g_dx11.rtv)
            g_dx11.context->OMSetRenderTargets(1, &g_dx11.rtv, nullptr);
        return;
    }

    // 解绑RT (sceneTex 不能同时作为 RTV 绑定)
    ID3D11RenderTargetView* nullRtv = nullptr;
    g_dx11.context->OMSetRenderTargets(1, &nullRtv, nullptr);
    ID3D11Texture2D* backBuf = nullptr;
    if (SUCCEEDED(g_dx11.swapChain->GetBuffer(0, IID_ID3D11Texture2D_,
                                              (void**)&backBuf)) && backBuf) {
        bool done = false;
        // ① 插件 upscaler (#2100 DLSS: DLAA 模式 AI 抗锯齿)
        //    (#2564) HDR 跳过: 插件无 PQ 语义, 10bit 色彩空间由出口 blit 承担
        if (s_upscalerFn && g_dx11.sceneTex && !g_dx11.hdrOut) {
            done = s_upscalerFn(g_dx11.device, g_dx11.context,
                                g_dx11.sceneTex, backBuf,
                                g_dx11.width, g_dx11.height,
                                g_dx11.width, g_dx11.height,
                                s_upscalerReset);
            s_upscalerReset = false;
        }
        // ② 统一出口 blit (#2564: 16F 跨格式禁 CopyResource → composite_exit_ps;
        //    PS 未就绪(后台编译中)→跳过本帧合成, 屏幕保持上一帧, 编译完成自动恢复)
        if (!done && g_dx11.sceneTex && ensureExitPipeline()) {
            ID3D11RenderTargetView* bbRtv = getBackbufRtv(backBuf);
            // 视图须是 backBuf(buffer0) 的 — g_dx11.rtv 是 sceneTex 视图
            // (#2281 L1 事故复盘, 勿"优化"成绑 g_dx11.rtv)
            if (bbRtv)
                drawExitBlit(bbRtv);
        }
        // UI 直绘后备缓冲需 RTV 绑定 — (#2281 P2) 按 buffer 指针查缓存视图,
        // 消除每帧 CreateRTV+Release 驱动对象 churn(渐降根因)。
        ID3D11RenderTargetView* bbRtv2 = getBackbufRtv(backBuf);
        if (bbRtv2)
            g_dx11.context->OMSetRenderTargets(1, &bbRtv2, nullptr);
        backBuf->Release();
    }
}

// ============================================================================
// #2100 呈现线程分离回退 (30-66s 崩溃实测): Present 从辅助线程与主线程
// immediate context 渲染 backbuffer 并发 — d3d11 immediate context 非线程
// 安全, Present 内部 touch 的 buffer 状态与渲染竞态 = d3d11.dll+0x154A5A
// ACCESS_VIOLATION imgui 阶段崩溃风暴 (latency=1/3 均复现; 显存 95% 满的
// 共卡环境 Present 阻塞加长 → 竞态窗口暴涨)。回退主线程同步 Present。
//
// mode2 无限制行为 (#9656): 帧延迟槽位探询 (SwapChain2 waitable object,
// Wait(0) 零成本) + 2ms 成功间隔门控 — 槽空才渲染+Present(0,DO_NOT_WAIT),
// Present 永不阻塞主循环; 实测深争用下 DO_NOT_WAIT 失败返回本身也阻塞
// 1-2ms (fail=1270/3s, presAvg=1.43ms → loop 585fps), 槽位探询根治之。
// 无 SwapChain2 时回退: Present 失败→退避×1.5 封顶12ms。
// ============================================================================
namespace {
    // presentedFps: 主线程统计 (0.5s 窗口)
    double s_presentedFps = 0.0;
    // 输出刷新率观测缓存 — 诊断 env 键消费; 不再作显示钳制上限(#2404)
    double s_swapRefreshCap = 0.0;
    // (#2354) 帧退役交叉校验 — 消费帧延迟 signal 即一次管线完成(健康区
    // present≤刷新率时 signal=真实上屏), 与窗口计数对照验证模型。
    unsigned long long s_retireSigN = 0;   // 累计(单调)
    double s_retireFps = 0.0;              // 1s 窗口诊断
    unsigned long long s_retireWinPrev = 0;
    double s_retireWinT = 0.0;
    // (#2354) #10652 门槛语义消费的是"主循环率口径"(loopFps), 不得被钳制污染
    double s_loopFpsRaw = 0.0;   // dx11GetLoopFps() 返回值
    // (#2316令3) 最近一次帧计数时刻 — 静止时 dx11Present 不被调用,
    // presentedFps/loopFps 保持残留值 (rpc stats 冻结 bug 根源);
    // getter 供 stats 暴露 lastFrameAge, 消费端 age>1s 即知是残留
    double s_lastCountT = 0.0;
}

void dx11PresentSetPaused(bool paused) {
    // #2100 兼容空实现 (呈现线程已回退; debug_server 截图不再需要协调)
    (void)paused;
}

// ── pmode2 渲染门控节流器状态 ──
static double& pkLastOk() { static double v = -1e9; return v; }
static double& pkBackoff(){ static double v = 0.0;  return v; }
static double& pkLastTick(){ static double v = 0.0; return v; }
static bool&   pkDueFlag(){ static bool v = true;   return v; }
// #2131 成功 Present 耗时 EMA — GPU 慢时 Present(0) 排队阻塞等 DWM 取帧,
// 固定 2ms 间隔下每次阻塞都冻结主循环 (loop fps≈GPU 吞吐, 实测 5-17fps)。
// 由 EMA 自适应抬高 due 间隔: 渲染提交率对齐 GPU 吞吐 → Present 几乎不再
// 阻塞, 主循环在间隔期全速跑输入/逻辑/消息泵 (#9656 900fps 行为恢复);
// 呈现率不变 (帧仍逐个上屏, #2100 排队语义保留), GPU 快时 EMA→0 恒走 2ms。
static double& pkPresEma() { static double v = 0.0; return v; }
// (#2727) 节流权威源换成 GPU 真实帧跨度(gpuprof timestamp 3s窗 per-frame 均值, 秒) —
// 旧版用 Present 墙钟耗时学 EMA: 该耗时含 DWM retire 节拍(与 GPU 算力无关), EMA 越学越大
// → 提交间隔膨胀 → 350fps 缓降到 250fps(风主实测症状). GPU跨度无此污染且自平衡不缓降。
static double& pkGpuAvg() { static double v = 0.0; return v; }
static double& pkLastDueT() { static double v = -1e9; return v; }
static double& pkGapCur() { static double v = 0.0; return v; }   // 本轮计算出的放行间隔(秒)
static double& pkForceGap() { static double v = 0.0; return v; } // 内容变化强制放行间隔(秒)
static double& pkForceLastT() { static double v = 0.0; return v; }

// (#2727) 距离下次渲染放行的剩余时间(秒) — 主循环非渲染迭代精确预睡用。
// 旧版非渲染迭代一律睡 1/900=1.1ms: 渲染帧(0.35ms)+空转帧(1.1ms) 周期≈2.7ms,
// 真实渲染率被砍到 w3=370fps/t.jpg=770fps(GPU明明只花1.05/0.2ms)。
double dx11RenderDueRemainSec() {
    double now = platformGetTime();
    double r = 1e9;
    if (pkGapCur() > 0.0 && pkLastDueT() > -1e8)
        r = pkGapCur() - (now - pkLastDueT());
    if (pkForceGap() > 0.0 && pkForceLastT() > 0.0)
        r = std::min(r, pkForceGap() - (now - pkForceLastT()));
    return r > 0.0 ? r : 0.0;
}

// (#2727诊断) 节流决策实时读数 — 经 env 域读取(本进程归属明确; %TEMP%\fcc_log.txt
// 被多实例共享写, 日志解析无法区分被测实例)
namespace {
    double s_diagGpuSpanMs = 0.0;
    double s_diagGapMinMs = 0.0;
    double s_diagPresEmaMs = 0.0;
    double s_diagFenceSum = 0.0;   // 3s窗累计(窗末发布并清零)
    double s_diagFenceN = 0.0;
    double s_diagFenceAvg = 0.0;   // 窗发布值
    double s_diagWaitWin = 0.0;
    double s_diagSkipWin = 0.0;
}
double dx11DiagGpuSpanMs() { return s_diagGpuSpanMs; }
double dx11DiagGapMinMs() { return s_diagGapMinMs; }
double dx11DiagPresEmaMs() { return s_diagPresEmaMs; }
double dx11DiagFenceWaitAvgMs() { return s_diagFenceAvg; }
long long dx11DiagFenceWaitN() { return (long long)s_diagWaitWin; }
long long dx11DiagFenceSkipN() { return (long long)s_diagSkipWin; }
// 帧延迟可等待对象(句柄归交换链所有, 勿 CloseHandle); 交换链重建后代次失配→置空
static HANDLE& pkLatencyHandle() { static HANDLE v = nullptr; return v; }
static IDXGISwapChain*& pkLatencySc() { static IDXGISwapChain* v = nullptr; return v; }
// 交换链是否带 FRAME_LATENCY_WAITABLE_OBJECT 标志(RGBA ResizeBuffers 须同标志)
static bool& pkScWaitableFlag() { static bool v = false; return v; }

// 延迟槽位探询: 交换链代次一致且有句柄时 Wait(0) 零成本探询
// (GPU 帧退役即释放槽位信号, 按退役率 350-1000/s 天然限速)。
// 无句柄/代次失配 → 返回 true 走旧退避门控路径兜底。
bool pkLatencySlotFree() {
    HANDLE h = pkLatencyHandle();
    if (!h || pkLatencySc() != g_dx11.swapChain) return true;
    bool free = WaitForSingleObject(h, 0) == WAIT_OBJECT_0;
    if (free) {
        // (#2354) signal=帧退役(pipeline 完成一次) — 交叉校验计数:
        // 健康区(present≤刷新率)退役率=真实上屏率, 与窗口计数对照验证模型。
        s_retireSigN++;
        double nowR = platformGetTime();
        if (s_retireWinT <= 0.0) s_retireWinT = nowR;
        if (nowR - s_retireWinT >= 1.0) {
            s_retireFps = (double)(s_retireSigN - s_retireWinPrev) /
                          (nowR - s_retireWinT);
            s_retireWinPrev = s_retireSigN;
            s_retireWinT = nowR;
        }
    }
    return free;
}

// ── #3118 GPU栅栏状态(乒乓双槽) — dx11Present写End, dx11RenderDue门探询 ──
static int presentModeCached();   // (#3118) 门需先于定义处引用(presentMode路由)
namespace gpuFence {
    ID3D11Query* q[2] = {nullptr, nullptr};  // 乒乓双槽: present序号seq End进 q[seq&1]
    unsigned seq = 0;                        // present调用序号(End路由)
    unsigned ends[2] = {0, 0};               // 各槽End次数(warmup守卫)
    bool noFence() {                         // FCC_NO_GPU_FENCE=1 诊断: 全部背压旁路
        static bool v = [] {
            const char* e = fcc::envGet("FCC_NO_GPU_FENCE");
            return e && *e && atoi(e) != 0;
        }();
        return v;
    }
}

// (#3118) GPU管线背压门 — pmode2+真GPU的渲染放行门: 非阻塞探询(DONOTFLUSH)
// "上上帧渲染命令(End(N-2), 与延迟栅栏同槽)是否已在GPU完成"。未完成=在途
// 渲染命令已满2帧(N-1执行中+N将提交) → 本迭代跳过渲染, 主循环全速跑输入/
// 消息泵(#9656 900fps行为恢复, #2727 pmode2设计意图), 管线排空即恢复渲染。
// 深度2=完美重叠: GPU执行N-1与CPU渲染N并行, GPU零空转(门开时刻=N-2刚完成
// →GPU无缝进N-1)。与延迟栅栏(硬等待End(N-2))双保险: 队列深度≤2帧结构硬
// 上限不变(#2703)。GPU hang保护: 门连续关闭>500ms强制放行(栅栏0.5s超时
// 哲学, 栅栏兜底)。pmode0/WARP不经此门(立即栅栏, #2703原始行为位不变)。
static bool gpuPipelineGateClosed() {
    if (presentModeCached() != 2 || dx11IsWarpSoftwareAdapter() ||
        gpuFence::noFence())
        return false;
    const unsigned wIdx = (gpuFence::seq - 2u) & 1u;   // End(N-2)槽(=延迟栅栏同槽)
    if (!gpuFence::q[wIdx] || gpuFence::ends[wIdx] == 0 || !g_dx11.context)
        return false;
    BOOL done = FALSE;
    HRESULT hr = g_dx11.context->GetData(
        gpuFence::q[wIdx], &done, sizeof(done),
        (UINT)D3D11_ASYNC_GETDATA_DONOTFLUSH);
    static double s_closedSince = 0.0;
    double now = platformGetTime();
    if (hr == S_OK) {
        s_closedSince = 0.0;   // 上帧GPU命令已完成: 门开(重置关门计时)
        return false;
    }
    // S_FALSE: 上上帧渲染命令仍在GPU执行(N-1执行中+本帧将提交=在途满2帧),
    // 关门跳渲染
    if (s_closedSince <= 0.0) s_closedSince = now;
    if (now - s_closedSince > 0.5)
        return false;          // GPU hang保护: 强制放行(渲染照提交, 栅栏0.5s超时兜底)
    return true;
}

// ── #9656 pmode2 动态诊断 (3s 窗口): due/notDue/ok/fail/presMs/gap ──
namespace pkdiag {
    long long dueN = 0, notDueN = 0, okN = 0, failN = 0;
    long long slotN = 0, dnwN = 0;      // Present 走槽位/DO_NOT_WAIT 路径次数
    long long hrStill = 0, hrOther = 0; // 失败 hr 分类: WAS_STILL_DRAWING / 其它
    double presMsSum = 0, gapSum = 0, maxPresMs = 0;
    double winT = 0;
    // (#2354诊断) pmode0 对称统计 — 05:25 xin 实测 presentedFps>0 但 pmode2
    // 诊断零输出, 路径归属只能靠本统计分辨(主循环分段+due率+Present耗时)。
    long long p0DueN = 0, p0OkN = 0;    // pmode0: RenderDue放行/Present成功
    double p0PresMsSum = 0;
    double p0WinT = 0;
    void tick(bool due, double gap) {
        if (due) { dueN++; gapSum += gap; } else notDueN++;
    }
    void tickP0(bool due) { p0DueN += due ? 1 : 0; }
    void p0Result(double ms) {
        p0OkN++;
        p0PresMsSum += ms;
        double now = platformGetTime();
        if (p0WinT <= 0) p0WinT = now;
        if (now - p0WinT >= 3.0) {
            LOGD("[P0Diag] due=%lld ok=%lld presAvg=%.2fms (3s窗, pmode0路径)\n",
                     p0DueN, p0OkN,
                     p0OkN ? p0PresMsSum * 1000.0 / p0OkN : 0.0);
            p0DueN = p0OkN = 0;
            p0PresMsSum = 0;
            p0WinT = now;
        }
    }
    void presentResult(double ms, bool ok, bool slot, HRESULT hrFail) {
        presMsSum += ms; if (ms > maxPresMs) maxPresMs = ms;
        if (slot) slotN++; else dnwN++;
        if (ok) { okN++; }
        else {
            failN++;
            if (hrFail == DXGI_ERROR_WAS_STILL_DRAWING) hrStill++; else hrOther++;
        }
        double now = platformGetTime();
        if (winT <= 0) winT = now;
        if (now - winT >= 3.0) {
            LOGD("[P9Diag] iter=%lld due=%lld gapAvg=%.2fms notDue=%lld ok=%lld fail=%lld(still=%lld other=%lld) slot=%lld dnw=%lld presAvg=%.2fms presMax=%.2fms backoff=%.2fms retireFps=%.0f\n",
                     dueN + notDueN, dueN, dueN ? (gapSum * 1000.0 / dueN) : 0.0,
                     notDueN, okN, failN, hrStill, hrOther, slotN, dnwN,
                     (slotN + dnwN) ? presMsSum * 1000.0 / (slotN + dnwN) : 0.0,
                     maxPresMs * 1000.0, pkBackoff() * 1000.0, s_retireFps);
            dueN = notDueN = okN = failN = slotN = dnwN = hrStill = hrOther = 0;
            presMsSum = gapSum = maxPresMs = 0;
            winT = now;
        }
    }
}

static int presentModeCached() {
    // Present 路径: 0=垂直同步/自定义FPS上限档, 2=无限制档。
    // 动态跟随 fpsMode — 运行时切换 FPS 模式立即生效;
    // env FCC_PRESENT_MODE 设置时锁定为该值(诊断覆盖)。(#2404)
    static int envLock = -2;        // -2=env未读, -1=env未设置, >=0=锁定值
    if (envLock == -2) {
        const char* envVal = fcc::envGet("FCC_PRESENT_MODE");
        envLock = (envVal && *envVal) ? atoi(envVal) : -1;
    }
    int m = (envLock >= 0) ? envLock
                           : ((g_config.fpsMode == 2) ? 2 : 0);
    static int lastReported = -99;   // pmode 变化时打印一次(路径诊断)
    if (m != lastReported) {
        LOGI("[P9] presentMode=%d (env=%s fpsMode=%d)\n", m,
                 envLock >= 0 ? "locked" : "unset", g_config.fpsMode);
        lastReported = m;
    }
    return m;
}

// (#3363根修) 遮挡挂起检测态: DWM 对被完全遮挡/最小化窗口跳过合成 →
// retire 信号停/槽位永不释放 → 渲染停(风主多开 <3fps 实锤)。挂起帧计数>0 =
// 自适应态(dx11RenderDue 恒放行 + 主循环 30fps 节律地板, 风主令动态≥30);
// 快速帧递减恢复 vsync。导出 dx11PresentStalled() 供主循环节律消费。
static int s_presentStallFrames = 0;
bool dx11PresentStalled() { return s_presentStallFrames > 0; }

// 渲染门控:
// ① 垂直同步档(fpsMode=0, pmode0): 锁刷新率 — 重载恒渲染, 轻载槽位
//   探询防提交超前积压(#2316)。
// ② 自定义FPS上限档(fpsMode=1, pmode0): 恒渲染, 帧节奏由主循环
//   1/customFpsCap 预睡控制(#2404)。
// ③ 无限制档(fpsMode=2, pmode2): EMA 自适应间隔+退避, 不等槽位(槽位
//   节奏=DWM 消费率, 等它=锁死刷新率); Present(0) 排队阻塞反压自平衡
//   GPU 吞吐(#2131/#2404)。
// 防积压: Present 排队反压 + EMA 间隔 + 拖动期 RESTART/latency(1)(#2354)。
// 静止省电由主循环休眠段负责(静止时本函数不被调用)。
bool dx11RenderDue(bool contentChanged) {
    // (#3118) GPU管线背压门: pmode2真GPU下在途渲染命令满2帧时跳过本帧渲染,
    // 主循环全速跑输入/消息泵(loop fps与GPU吞吐解耦 — 动画内容(contentChanged
    // 恒true)force路径绕过一切gap节流的根因由此接管: 渲染提交率=GPU消化率
    // (结构性钳制), 输入泵率=CPU节奏)。管线排空(End(N-2)完成)即恢复渲染。
    if (gpuPipelineGateClosed()) {
        pkDueFlag() = false;
        return false;
    }
    if (contentChanged) {
        double nowF = platformGetTime();
        // 内容变化帧强制放行 — 间隔对齐 FPS 模式:
        //   垂直同步档 8ms(防DWM积压) / 自定义FPS上限档 0(节拍唯一权威=
        //   主循环 1/customFpsCap 预睡, 此处再加同周期门控会相位互拍跳帧)
        //   / 无限制档 0.8ms(#2727: 旧2ms下限把渲染率钳死在~400fps, 2080ti
        //   实测渲染帧CPU 0.09ms+GPU 0.19ms 全空闲, 真实渲染率被人为砍半
        //   以上; 0.8ms=1250fps 空转上限防全速烧核, GPU积压由栅栏背压钳制)
        // DWM 停止取帧时普通门控恒 false=画面定格死锁, 强制提交保活
        double gapMin = 0.008;
        if (!g_config.vsync) {
            if (presentModeCached() == 2)
                gapMin = 0.0008;
            else
                gapMin = 0.0;
        }
        pkForceGap() = gapMin;   // (#2727) 记录给主循环精确预睡
        bool force = pkForceLastT() <= 0.0 || (nowF - pkForceLastT()) >= gapMin;
        if (force) pkForceLastT() = nowF;
        pkDueFlag() = force;
        return force;
    }
    const int pmode = presentModeCached();
    if (!g_config.vsync) {
        if (pmode == 2) {
            // 无限制档: due 间隔 = max(0.8ms, Present耗时EMA×1.15+1ms),
            // Present 阻塞耗时学进 EMA → 间隔抬高 → 提交率对齐 GPU 消化率。
            // (#2727) EMA 是 GPU消化率自适应节流器, 不是可删的冗余: A/B实测
            // 删除后密集提交(0.8ms门控)致GPU命令队列堆积 → 栅栏等待+Present
            // 阻塞互相放大(w3.jpg 102fps vs 旧版153fps=-34%回归); 间隔略
            // 大于消化率让队列每帧排空=最优吞吐。改动仅: 硬下限 2ms→0.8ms
            // (旧下限把GPU快场景(t.jpg渲染帧0.09ms)钳死~400fps, 0.8ms=
            // 1250fps防烧核上限; EMA有效时(>3ms)仍接管节流, t.jpg/t+w3
            // 两场景同时达标)。EMA保留P9Diag诊断。
            double now = platformGetTime();
            if (pkLastTick() > 0.0) {
                double dt = now - pkLastTick();
                if (pkBackoff() > 0.0) {
                    pkBackoff() -= dt;
                    if (pkBackoff() < 0.0) pkBackoff() = 0.0;
                }
            }
            pkLastTick() = now;
            // (#2727根修) 撤销"gpuprof GPU跨度作节流权威": tot(timestamp段和)含GPU
            // 空泡 — DWM抢占/上下文切换/CPU提交间隙都被记进相邻段时长, 以它为
            // 间隔输入形成正反馈缓降(tot↑→间隔↑→提交变疏→空泡↑→tot↑…), 实测
            // w3.jpg 455fps缓降至250-275饱和, 且关云/关海洋/关光照/冻结tod均不
            // 止降(非渲染内容变化)。改回 Present EMA 兜底(#2131 原始设计):
            // Present(0)排队耗时直接反映GPU积压(队列满才阻塞) — 负反馈稳定;
            // GPU空闲场景(t.jpg) EMA≈0 → 0.8ms下限(1250fps空转上限, 放行基准
            // 已改"上次渲染提交时刻", 不再被DWM retire率615fps钳死)。
            // GPU跨度仍采集进 s_diagGpuSpanMs (诊断展示, 不再参与控制)。
            static double s_gpuReadT = 0.0;
            if (now - s_gpuReadT > 0.25) {
                s_gpuReadT = now;
                std::vector<std::string> lb;
                std::vector<double> av;
                double tot = -1.0;
                int n = 0;
                gpuprof::getLastWindowSnapshot(lb, av, tot, n);
                if (tot > 0.0 && n > 0) pkGpuAvg() = tot * 0.001;
            }
            double gapMin = 0.0008;   // 硬下限=1250fps空转上限(防全速烧核), 不再是400fps钳
            // DWM 反压兜底: Present 真的阻塞(队列满)时才抬高间隔 — 不再是常态钳制源
            if (pkPresEma() > 0.003)
                gapMin = std::max(gapMin, std::min(pkPresEma() * 1.15 + 0.001, 0.5));
            s_diagGpuSpanMs = pkGpuAvg() * 1000.0;
            s_diagGapMinMs = gapMin * 1000.0;
            s_diagPresEmaMs = pkPresEma() * 1000.0;
            pkGapCur() = gapMin;   // (#2727) 主循环精确预睡依据
            // (#2727) 放行门控基准=上次渲染提交时刻(旧版用上次Present成功时刻 →
            // 渲染率被上屏/DWM节拍钳死, GPU空闲时也只剩~615fps)
            double gapFromLast = now - pkLastDueT();
            bool due = gapFromLast >= gapMin && pkBackoff() <= 0.0;
            if (due) pkLastDueT() = now;
            pkDueFlag() = due;
            pkdiag::tick(due, gapFromLast);
            return due;
        }
        // 自定义FPS上限档: 恒渲染, 节奏由主循环 1/customFpsCap 预睡控制
        pkDueFlag() = true;
        pkdiag::tickP0(true);
        return true;
    }
    if (pmode != 2) {
        // 垂直同步档: 重载(任一特效开)恒渲染
        if (!aq::effectsDisabled()) {
            pkDueFlag() = true;
            pkdiag::tickP0(true);
            return true;
        }
        // FCC_PMODE0=0: 门控禁用, 恒渲染
        if (!pmode0GateEnabled()) {
            pkDueFlag() = true;
            pkdiag::tickP0(true);
            return true;
        }
        bool due = pkLatencySlotFree();
        // (#3363根修) 遮挡自适应: 被遮挡/最小化窗口 DWM 跳过合成 → retire 信号
        // 停 → 槽位永不释放 → 渲染停(风主多开 <3fps 实锤)。连续探询失败≥90次
        // (≈1.5s) 判遮挡 → 恒放行渲染 + 主循环 30fps 节律地板(风主令动态≥30);
        // 任一次成功(恢复可见)立即清零退回 vsync 节律。
        static int s_slotFailN = 0;
        if (due) {
            s_slotFailN = 0;
            s_presentStallFrames = 0;
        } else if (++s_slotFailN >= 90) {
            if (s_presentStallFrames < 2)
                LOGI("[P9] 槽位探询连续失败%d次 → 遮挡自适应(恒放行+30fps地板)\n",
                     s_slotFailN);
            s_presentStallFrames = 600;   // ~10s维持(@30fps)
            due = true;   // 恒放行: Present 恒 sync=0(5319 主循环恒传 0), 时钟照走
        }
        pkDueFlag() = due;
        pkdiag::tickP0(due);
        return due;
    }
    // 垂直同步 + env 强制 pmode2: 完整门控(间隔+退避+槽位)
    double now = platformGetTime();
    if (pkLastTick() > 0.0) {
        double dt = now - pkLastTick();
        if (pkBackoff() > 0.0) {
            pkBackoff() -= dt;
            if (pkBackoff() < 0.0) pkBackoff() = 0.0;
        }
    }
    pkLastTick() = now;
    double gapMin = 0.002;
    if (pkPresEma() > 0.003)
        gapMin = std::max(gapMin, std::min(pkPresEma() * 1.15 + 0.001, 0.5));
    bool gapOk = (now - pkLastOk()) >= gapMin;
    bool due = gapOk && pkBackoff() <= 0.0 && pkLatencySlotFree();
    pkDueFlag() = due;
    pkdiag::tick(due, now - pkLastOk());
    return due;
}

bool dx11PresentIdle() {
    return true;   // 同步架构: 调用点即帧尾, 无在途 Present
}

// (#2220) 帧率统计共用 — 快速渲染路径(WARP/UPLW)在 dx11Present 内提前
// return 到不了末尾统计, 信息栏 FPS 恒 0; 提取为函数, 两条路径都调用。
// presented=本帧真实上屏(swapchain: Present 成功; 快速路径: UPLW 执行)。
// swapchainPath=(#2354) true=DComp/交换链路径 — Present 返回即成功可超刷新率
// (FLIP_DISCARD 多余帧从未上屏), 显示层钳制到 DWM 合成节奏上限=输出刷新率;
// false=UPLW 快速路径 — doUplw 即真实执行率, 不钳制 (#10404 win10 基线)。
static void dx11CountFrameFps(bool presented, bool swapchainPath = true) {
    s_lastCountT = platformGetTime();   // (#2316令3) 静止判定: 最近计数时刻
    // 真实呈现帧计数 (0.5s 窗口) — 呈现率诊断 (日志 presFps)
    {
        double nowT2 = platformGetTime();
        static double s_winT = -1e9;
        static unsigned s_winN = 0;
        if (presented) s_winN++;
        if (s_winT < 0.0) s_winT = nowT2;
        if (nowT2 - s_winT >= 0.5) {
            s_presentedFps = (double)s_winN / (nowT2 - s_winT);
            s_winT = nowT2;
            s_winN = 0;
        }
        // 输出刷新率观测缓存(诊断 env 键 dx11RefreshCapHz 消费),
        // 30s 复查应对显示模式切换
        static double s_capLastT = -1e9;
        if (swapchainPath &&
            (s_swapRefreshCap <= 0.0 || nowT2 - s_capLastT > 30.0)) {
            int hz = dx11RefreshRateHz();
            if (hz > 0) {
                s_swapRefreshCap = (double)hz;
                s_capLastT = nowT2;
            }
        }
        // presentedFps = Present 成功节奏(每帧完整GPU渲染), 不钳制(#2404):
        // 垂直同步≈刷新率 / 自定义FPS上限≈customFpsCap / 无限制=真实提交率
        g_dx11.presentedFps = s_presentedFps;
    }
}

// (#15140) 主循环迭代率统计: 计数点从 dx11CountFrameFps(仅渲染帧)搬至主循环
// 顶每迭代 — 编辑器静止跳帧(edIdle 门 sleep+continue)与看图静态休眠迭代同样
// 计入, loopFps=主循环真实吞吐(无变化静止期≈空转率, 风主令 500+fps 口径);
// vsync/GPU 反压下迭代被 Present 步进, 本值=呈现率(#9656 口径不变)。
void dx11LoopIterationTick() {
    static double s_loopT = -1e9;
    static unsigned s_loopN = 0;
    s_loopN++;
    double now = platformGetTime();
    if (s_loopT < 0.0) s_loopT = now;
    if (now - s_loopT >= 1.0) {
        g_dx11.loopFps = (double)s_loopN / (now - s_loopT);
        s_loopT = now;
        s_loopN = 0;
    }
    // (#13767风主令) 信息栏 FPS 历史: 每 100ms 采样 loopFps 入 4096 环形
    // FIFO (≈410s), rpc perf/fps_hist 读取 — 性能分析用真实历史而非瞬时值
    {
        static double s_histT = -1e9;
        if (s_histT < 0.0) s_histT = now;
        if (now - s_histT >= 0.1) {
            s_histT = now;
            s_fpsHist[s_fpsHistSeq.fetch_add(1, std::memory_order_relaxed) %
                      kFpsHistN] = (float)g_dx11.loopFps;
        }
    }
}

// (#2220) 快速渲染路径"欠屏"标志 — 见 dx11_context.h 声明处注释。
// 写点: dx11Present 限频跳过变化帧/回读弃帧; 清点: 真实 UPLW 上屏 或
// 当前内容==已上屏内容(memcmp未变)。主循环休眠判定读它(禁止欠屏休眠)。
static std::atomic<bool> s_uplwOwed{false};
bool dx11FastPresentOwed() { return s_uplwOwed.load(std::memory_order_relaxed); }

// 序16: 呈现域唤醒源注册（欠屏禁止休眠）— 状态归本模块，条件也在本模块声明。
void dx11RegisterWakeSources() {
    wake::add("present.debt(#2220)", wake::kCatPresentDebt, wake::kSleepGate,
              [](const wake::FrameCtx&) { return s_uplwOwed.load(std::memory_order_relaxed); });
}

// (#2560) UPLW 冻结源/含图上屏状态 — dx11Present 内部写, 导出供主循环
// 渲染门控(uplwDragFreeze)与 warpboot 拆卸安全网(main_dx11 视觉出图打点)
// 查询, 声明见 dx11_context.h。
// s_uplwHasFrame: s_uplwBuf 已含"真实渲染含图帧"(textureId!=0 时回读成功)
//   — 拖动冻结平移的源有效性。零初始化/重建缓冲/无图帧回读均不可作冻结源
//   (无图空白帧冻结 → 平移帧全透明 → ULW 覆盖先行图 = "拖住WARP图不松开
//   DX图不显示"根因, r8 缺陷: 只查回读成功不查含图, 被接管初期无图帧污染)。
// s_uplwContentShown: UPLW 已真实上屏过含图帧(正常回读 doUplw 或冻结平移)。
static bool s_uplwHasFrame = false;
static bool s_uplwContentShown = false;
bool dx11UplwFreezeSourceValid() { return s_uplwHasFrame; }
bool dx11UplwContentShown() { return s_uplwContentShown; }

// (#2678) 屏幕静态确认 — UPLW路径memcmp脏检测(#10404)的镜像延伸: 连续
// s_staticRunMin 帧回读内容==已上屏内容(零欠屏)即"屏幕与最新渲染一致"。
// 主循环静态场景签名门(签名未变→跳过渲染与回读)用它作二次确认, 防签名
// 漏项(未建模的输出变化)误判静态 — memcmp是零漏检的权威。变化/弃帧/无图
// 帧/尺寸变化即清零(重建信任需重新连续帧确认)。
static int s_uplwStaticRun = 0;
static const int kStaticRunMin = 3;
// (#2678) UPLW 屏幕镜像缓冲 — doUplw 正常路径(#10404)、pan 平移帧、缩放冻结
// 重建三处呈现点共享: 呈现后 memcpy 维护 = 屏幕内容权威镜像; 任何呈现前
// memcmp 它做脏检测。旧版仅正常路径持有(块内static), pan/缩放帧呈现后镜像
// 停留旧内容 → 静止拖动期(dx=dy=0)每帧全量 UPLW 白耗 + 松手后首帧误判变。
static uint8_t* s_uplwPrev = nullptr;
static int s_prevW = 0, s_prevH = 0;
// (#2678) 呈现点统一维护镜像(懒分配): w/h 与当前回读面一致时 memcpy。
static void uplwMirrorEnsure(int w, int h) {
    if (!s_uplwPrev || s_prevW != w || s_prevH != h) {
        delete[] s_uplwPrev;
        s_uplwPrev = new (std::nothrow) uint8_t[(size_t)w * h * 4]();
        s_prevW = w; s_prevH = h;
        s_uplwStaticRun = 0;   // 尺寸变化=内容权威失效(同#2678旧逻辑)
    }
}
static void uplwMirrorPresented(const uint8_t* buf, int w, int h) {
    uplwMirrorEnsure(w, h);
    if (s_uplwPrev && buf)
        memcpy(s_uplwPrev, buf, (size_t)w * h * 4);
}
bool dx11ScreenStatic() {
    return s_uplwContentShown && !s_uplwOwed.load(std::memory_order_relaxed) &&
           s_uplwStaticRun >= kStaticRunMin;
}

// (#2560) 本帧渲染内容有效性 — main_dx11 display-gate 渲染段每帧经
// dx11UplwSetFrameContentValid 写入: true=本帧含有效画面(图片渲染分支/
// hold铺底/图片隐藏模式透明清屏), false=未就绪透明帧。接管初期纹理已就绪
// 但布料 mesh 未建(contentReady=false 且尚无 hold 帧)的透明帧若被 ULW
// 上屏 = 物理覆盖先行图 1-2 帧再被含图帧恢复 = WARP→DX 切换闪烁(风主
// 22:49 t.jpg 会话日志实证: 纹理就绪 08.378 → 布料就绪 08.407 透明窗口)。
// textureId 只证明"图已加载", 不证明"本帧画了图" — 本标志是权威。
static bool s_frameContentValid = false;
static bool s_everContentShown = false;   // (#3061风主令) 曾上屏过有效画面
void dx11UplwSetFrameContentValid(bool v) {
    s_frameContentValid = v;
    if (v) s_everContentShown = true;
}

// (#3061风主令#15467) fcc 未真正显示 UI/图片之前禁止截断输入 —
// 命中层消费: 首次有效画面上屏之前恒穿透(点击/滚轮直达下层窗口,
// 用户不被无画面窗口锁死); 显示过内容后恢复正常命中。
bool dx11EverContentShown() { return s_everContentShown; }

// ============================================================================
// (#2354/#11089) 交互拖动期呈现队列收缩 — DComp flip 队列(latency=2 + DWM
// 合成)使显示端恒吃 2-3 帧前旧图: 位置每帧都及时传到 GPU(拖动=每渲染帧
// GetCursorPos 绝对贴合, 见 input_handler), 但屏幕显示陈旧帧 = 图片逐帧
// 追赶鼠标体感。拖动开始:
//   ① 拖动首帧 Present 带 DXGI_PRESENT_RESTART 清空积压队列(仅 flip 模型
//      合成链; blt(HWND直呈)无此语义自动跳过);
//   ② SetMaximumFrameLatency(1) — 在途上限 1 帧(等待对象语义自动跟随),
//      拖动结束恢复 latencyCap()。
// UPLW 快速路径(纯VM)无 flip 队列, 内部直接忽略。
// ============================================================================
static bool s_dragActive = false;      // 当前拖动/缩放/旋转中
static bool s_dragRestart = false;     // 拖动首帧 RESTART 待消费
void dx11SetInteractiveDrag(bool active) {
    if (active == s_dragActive) return;
    s_dragActive = active;
    if (g_fastRenderMode && dx11IsWarpSoftwareAdapter()) return;  // UPLW无队列
    if (dx11UplwPresentActive()) return;  // (#2354) UPLW回读路径无flip队列; (#2665) wid合成期有队列须收缩
    // 交换链延迟切换: waitable 合成链走 SwapChain2; 无句柄(hwnd blt/老驱动)
    // 走设备级 IDXGIDevice1(SetMaximumFrameLatency 对 blt 同样生效)
    UINT lat = active ? 1u : (UINT)latencyCap();
    bool done = false;
    IDXGISwapChain2* sc2 = nullptr;
    if (g_dx11.swapChain &&
        SUCCEEDED(g_dx11.swapChain->QueryInterface(
            __uuidof(IDXGISwapChain2), (void**)&sc2)) && sc2) {
        done = SUCCEEDED(sc2->SetMaximumFrameLatency(lat));
        sc2->Release();
    }
    if (!done) {
        IDXGIDevice1* d1 = nullptr;
        if (g_dx11.device &&
            SUCCEEDED(g_dx11.device->QueryInterface(
                __uuidof(IDXGIDevice1), (void**)&d1)) && d1) {
            d1->SetMaximumFrameLatency(lat);
            d1->Release();
        }
    }
    // RESTART 仅 flip 模型有效; hwnd blt 直呈路径跳过(语义不存在, 传了
    // 可能 INVALID_CALL 反而断呈现)
    if (active && !g_dx11.hwndSwapChain) s_dragRestart = true;
    LOGI("[DX11] 交互拖动%s: 呈现队列 latency=%u%s\n",
             active ? "开始" : "结束", lat,
             s_dragRestart ? " + 首帧RESTART清积压" : "");
}

// ============================================================================
// (#2642) UPLW 缩放冻结帧 — 双缓冲合成体系(全新实现)
// 不变式: 屏幕内容的三种来源(渲染帧回读/拖动平移帧/缩放合成帧)各自维护
// "屏幕镜像"状态(s_uplwBufOnScreen/s_uplwScreenHasBar)与图片完整几何记录
// (s_imgGeom*); 缩放快照P只取"真正上屏的无栏渲染帧", 手势期间P只读、
// 背缓冲逐帧全量重建(拷贝P→图片旧位清透明[清在副本上!]→P采样缩放重画)。
// ============================================================================
// 最近一次真实上屏内容的图片完整几何(物理px, 不裁剪)与当时scale — 缩放
// 快照采样区/仿射基准(渲染帧与平移帧两处记录; 平移帧几何=冻结几何+位移)。
static double s_imgGeomL = 0, s_imgGeomT = 0, s_imgGeomR = 0, s_imgGeomB = 0;
static double s_imgGeomScale = 0;        // ≤0 = 无有效记录
// 屏幕内容镜像: s_uplwBuf==屏幕当前内容 / 屏幕内容含信息栏像素。
// 快照P与拖动冻结源都要求 onScreen&&!hasBar(干净渲染帧), 杜绝
// 从陈旧缓冲冻结(缩放后拖动图片缩回=变小)与栏像素烙进冻结源(残缺/残留)。
static bool s_uplwBufOnScreen = false;
static bool s_uplwScreenHasBar = false;
// 缩放冻结合成状态
static bool s_zoomFreezeFrame = false;   // 本帧走缩放合成(eval权威, present消费)
static bool s_zoomSnapReady = false;     // 快照P有效(手势重启期间连续复用)
static double s_zoomSnapL = 0, s_zoomSnapT = 0, s_zoomSnapR = 0, s_zoomSnapB = 0;
static double s_zoomSnapScale = 0;       // 快照时scale(仿射比例基准)
// 拖动冻结状态(present内消费)
static bool s_dragFreezeValid = false;
static double s_freezeOffX = 0, s_freezeOffY = 0;
static double s_frzGeomL = 0, s_frzGeomT = 0, s_frzGeomR = 0, s_frzGeomB = 0;
static double s_frzScale = 0;
// 冻结工作缓冲(拖动平移源 / 缩放只读快照P, 互斥)与回读缓冲
static uint8_t* s_uplwBuf = nullptr;
static int s_bufW = 0, s_bufH = 0;
static uint8_t* s_dragFreeze = nullptr;
static int s_frzW = 0, s_frzH = 0;
static RECT s_frzImgRect = {0, 0, 0, 0}; // 拖动平移的图片矩形(物理px∩屏)

// 滚轮手势停顿窗口(秒): 动画结束后短窗内保持合成, 连续滚轮间隙不落回
// 渲染帧(合成↔渲染交替=特效静止↔活动+两种采样器交替=闪烁沸腾)。
static const double kZoomSettleSec = 0.30;
static double s_zoomAnimLastT = 0;       // 最近一次 zoomAnimating=true 时刻

static bool uplwZoomGestureActive() {
    if (g_viewer.zoomAnimating) return true;
    return s_zoomAnimLastT > 0.0 &&
           platformGetTime() - s_zoomAnimLastT < kZoomSettleSec;
}

// (#2642) 缩放冻结帧逐帧eval — 主循环渲染段之前调用, 渲染门与 dx11Present
// 消费同一结果(两侧独立判定会错位: 门跳渲染而present走回读=读未渲染旧
// sceneTex 上屏=图片跳回旧缩放位=闪烁)。
void dx11UplwZoomFreezeEval() {
    // (#12736) 手势窗由"缩放终态推进"驱动 — 低性能硬件/低帧率即时缩放不置
    // zoomAnimating, 但滚轮连打期仍需合成帧覆盖(WARP回读/渲染成本), 停顿后
    // 补一帧锐化渲染; zoomAnimating(平滑档)同样续窗。
    static double s_lastScaleSeen = -1.0;
    const double scNow = (double)g_viewer.scale;
    if (g_viewer.zoomAnimating ||
        (s_lastScaleSeen >= 0.0 && scNow != s_lastScaleSeen))
        s_zoomAnimLastT = platformGetTime();
    s_lastScaleSeen = scNow;
    const bool gesture = uplwZoomGestureActive();
    // 低性能硬件缩放手势/拖动期信息栏一律不显示: 已在显示的立即关闭(冻结
    // 源/合成帧因此无栏像素=无需任何擦除), 再点亮由 showInfoBar 呛断
    // (dx11UplwBarChoked); 停顿/松手后恢复渲染, 信息栏按正常逻辑回归。
    if (dx11UplwPresentActive() && (gesture || g_viewer.isDragging) &&
        g_viewer.infoBarVisible) {
        g_viewer.infoBarVisible = false;
        g_viewer.needsUpdate = true;     // 尽快出一帧无栏渲染(作快照/冻结源)
    }
    const bool prev = s_zoomFreezeFrame;
    bool frame = false;
    if (dx11UplwPresentActive() && !g_viewer.isDragging && !g_viewer.imageHidden &&
        gesture && s_uplwHasFrame && !s_uplwScreenHasBar && s_dragFreeze &&
        s_frzW == g_dx11.width && s_frzH == g_dx11.height &&
        (s_zoomSnapReady || s_uplwBufOnScreen ||
         (s_uplwPrev && s_prevW == g_dx11.width && s_prevH == g_dx11.height)))
        frame = true;
    s_zoomFreezeFrame = frame;
    if (prev && !frame)
        g_viewer.needsUpdate = true;     // 手势结束: 补一帧锐化渲染
    if (!frame && !gesture)
        s_zoomSnapReady = false;         // 手势彻底结束: 快照作废
}

bool dx11UplwZoomFreezeFrame() { return s_zoomFreezeFrame; }

// (#2642) 信息栏呛断 — viewer.showInfoBar 每次调用查询: 低性能硬件(UPLW)缩放
// 手势窗口或拖动期间一律不点亮(冻结快照/合成帧恒无栏像素)。
bool dx11UplwBarChoked() {
    return dx11UplwPresentActive() &&
           (uplwZoomGestureActive() || g_viewer.isDragging);
}

// (#2642) 拖动冻结源就绪 — 屏幕当前内容==s_uplwBuf 且无栏(干净渲染帧/平移
// 帧)。未就绪时主循环不跳渲染、present走回读路径, 一帧当前状态无栏渲染
// 上屏后自动就绪 — 替代旧版"从陈旧缓冲冻结"(缩放后拖动图片缩回=变小
// 真凶)与"冻结源擦信息栏带"(吃图片顶部像素=残缺真凶), 两处擦除全部根除。
bool dx11UplwDragFreezeReady() {
    return s_uplwHasFrame && s_uplwBufOnScreen && !s_uplwScreenHasBar;
}

// (#2642) 图片完整显示几何(物理px, double, 不裁剪) — 拖动/缩放冻结共用
// 公式(中心=fbo/2+offset, 尺寸=base*scale, 旋转外接, 含阴影边距)取完整
// 几何不clamp: 图片超出/拖出屏幕时屏外部分无内容(快照边界外采样=透明),
// 但几何必须保持完整 — 裁剪矩形互映射会改变宽高比=缩放变形根源。
static void uplwImageGeomD(double* l, double* t, double* r, double* b) {
    extern bool imageShadowEnabled();
    float shPx = 0.0f;
    if (imageShadowEnabled() && !aq::shadowOff())
        shPx = g_config.shadowBlur + g_config.shadowSpread;
    const double dW = (double)g_viewer.baseW * g_viewer.scale;
    const double dH = (double)g_viewer.baseH * g_viewer.scale;
    const double rad = (double)g_viewer.rotation * 3.14159265358979 / 180.0;
    const double rc = cos(rad), rs = sin(rad);
    const double ex = (fabs(rc) * dW + fabs(rs) * dH) * 0.5 + shPx;
    const double ey = (fabs(rs) * dW + fabs(rc) * dH) * 0.5 + shPx;
    const double sc0 = (g_viewer.screenW > 0.0)
                           ? (double)g_dx11.width / g_viewer.screenW : 1.0;
    const double ccx =
        ((double)g_dx11.width * 0.5 + g_viewer.offsetX) * sc0;
    const double ccy =
        ((double)g_dx11.height * 0.5 + g_viewer.offsetY) * sc0;
    *l = ccx - ex; *t = ccy - ey; *r = ccx + ex; *b = ccy + ey;
}

// 几何矩形裁剪到屏(整数像素, 空矩形收敛到零宽高)
static void uplwGeomClipD(double l, double t, double r, double b,
                          int w, int h, RECT* out) {
    long x1 = (long)floor(l), y1 = (long)floor(t);
    long x2 = (long)ceil(r), y2 = (long)ceil(b);
    if (x1 < 0) x1 = 0;
    if (y1 < 0) y1 = 0;
    if (x2 > w) x2 = w;
    if (y2 > h) y2 = h;
    if (x2 < x1) x2 = x1;
    if (y2 < y1) y2 = y1;
    out->left = x1; out->top = y1; out->right = x2; out->bottom = y2;
}

// (#2642/#2678B) 缩放dst几何 — 直通当前真实渲染几何(uplwImageGeomD同MVP口径)。
// 旧版把快照矩形(含阴影边距sh_snap)按k缩放绕当前中心: 边距被放大为sh×k与
// 补锐化帧的真实sh差 → 手势结束图片跳位(风主#12722"缩放↔拖动衔接混乱"之一);
// 直通后动画全程=最终渲染位零跳变, 快照内容经composeScaleFrame仿射映射到真实
// 矩形(边距比例差<1%, 动画期欠采样不可感)。sl..sb/snapScale仅调用侧日志用。
static void uplwScaleDstGeom(double sl, double st, double sr, double sb,
                             double snapScale,
                             double* dl, double* dt, double* dr, double* db) {
    (void)sl; (void)st; (void)sr; (void)sb; (void)snapScale;
    uplwImageGeomD(dl, dt, dr, db);
}

// (#2642) 双线性子矩形缩放拷贝 — 平移帧矩形 memcpy 的缩放推广(平移=
// 缩放比1特例)。dst/src 均为全帧缓冲(BGRA预乘, 预乘空间线性插值语义
// 正确), dr/sr 为其内子矩形; 采样中心对齐+边缘clamp; 缩小时简单双线性
// (动画逐帧渐变, 欠采样不可感)。
// (#2642性能实测) 标量浮点版4K全屏8.3M像素 bl=63ms(pres≈88ms瓶颈) —
// SSSE3两遍法重写: ①水平gather先行(源行→dw宽中间行H, 采样地址16.16
// 定点单调步进) ②垂直16字节流式混合(H对→dst行); 工作量严格正比输出
// (缩小时不采无用列)。PMULHRSW 15位带舍入权重(wx·32768 钳≤32767, 对偶
// 32767-wx; fr=0边界 round(u·32767/32768)=u 无黑边), 两级8位中间值累积
// 误差≤2LSB(≈GPU双线性同级)。2006 Core2后全支持SSSE3; 检测失败(理论
// 不可达)回退标量。恒等缩放(scale=1.0动画首帧)特判行memcpy。行分段多
// 线程(dh≥96时min(核数,8)线程, 每线程独立H缓冲)。
static bool uplwSsse3Ok() {
    static const bool ok = [] {
        int info[4];
        __cpuid(info, 1);
        return (info[2] & (1 << 9)) != 0;   // ECX bit9 = SSSE3
    }();
    return ok;
}

// 水平混合一行: src(sw宽) 16.16定点采样 → dstH(dw宽) 中间8位
static void uplwBilinHRow(uint8_t* dstH, const uint8_t* src, int sw,
                          int dw, int64_t ax, int64_t fxq) {
    const __m128i zero = _mm_setzero_si128();
    uint8_t* o = dstH;
    for (int x = 0; x < dw; x++, ax += fxq, o += 4) {
        int x0 = (int)(ax >> 16);
        if (x0 < 0) x0 = 0;
        if (x0 > sw - 1) x0 = sw - 1;
        int x1 = x0 + 1;
        if (x1 > sw - 1) x1 = sw - 1;
        const int wB = (int)((unsigned)(ax & 0xffff) >> 1);  // 15位权重
        __m128i a = _mm_cvtsi32_si128(
            *(const int*)(src + (size_t)x0 * 4));
        __m128i b = _mm_cvtsi32_si128(
            *(const int*)(src + (size_t)x1 * 4));
        __m128i a16 = _mm_unpacklo_epi8(a, zero);
        __m128i b16 = _mm_unpacklo_epi8(b, zero);
        __m128i r16 = _mm_add_epi16(
            _mm_mulhrs_epi16(a16, _mm_set1_epi16((short)(32767 - wB))),
            _mm_mulhrs_epi16(b16, _mm_set1_epi16((short)wB)));
        *(int*)o = _mm_cvtsi128_si32(_mm_packus_epi16(r16, r16));
    }
}

// 垂直混合一行: H0/H1(dw宽) → dst, wy15=15位垂直权重, 16字节流式
static void uplwBilinVRow(uint8_t* dst, const uint8_t* h0,
                          const uint8_t* h1, int dw, int wy15) {
    const __m128i zero = _mm_setzero_si128();
    const __m128i wA = _mm_set1_epi16((short)(32767 - wy15));
    const __m128i wB = _mm_set1_epi16((short)wy15);
    const size_t nbytes = (size_t)dw * 4;
    const size_t n16 = nbytes / 16;
    for (size_t i = 0; i < n16; i++) {
        __m128i a = _mm_loadu_si128((const __m128i*)(h0 + i * 16));
        __m128i b = _mm_loadu_si128((const __m128i*)(h1 + i * 16));
        __m128i alo = _mm_unpacklo_epi8(a, zero);
        __m128i ahi = _mm_unpackhi_epi8(a, zero);
        __m128i blo = _mm_unpacklo_epi8(b, zero);
        __m128i bhi = _mm_unpackhi_epi8(b, zero);
        __m128i rlo = _mm_add_epi16(_mm_mulhrs_epi16(alo, wA),
                                    _mm_mulhrs_epi16(blo, wB));
        __m128i rhi = _mm_add_epi16(_mm_mulhrs_epi16(ahi, wA),
                                    _mm_mulhrs_epi16(bhi, wB));
        _mm_storeu_si128((__m128i*)(dst + i * 16),
                         _mm_packus_epi16(rlo, rhi));
    }
    // 尾部(≤12字节)标量
    for (size_t off = n16 * 16; off < nbytes; off += 4)
        for (int c = 0; c < 4; c++)
            dst[off + c] = (uint8_t)((h0[off + c] * (32767 - wy15) +
                                      h1[off + c] * wy15 + 16384) >> 15);
}

// (#2642) 均匀缩放重采样 — src=只读快照(全帧缓冲), 采样几何区
// [sxL,sxT,sxR,sxB](可越界), 写入dst几何区[dL,dT,dR,dB](∩屏)。
// 像素中心仿射: 采样坐标 = srcL + (dst像素中心-dL)·(srcW/dstW) - 0.5,
// 两轴同比例(fx==fy, 均匀k)=宽高比严格不变。垂直越界行(采样sy在快照
// [0,h)外)=整段透明 — 屏外内容快照本就没有, 停顿后的渲染帧自然揭示;
// 行内水平越界列钳到边缘列(仅屏幕边缘≤1px, 不可感)。预乘BGRA空间采样。
// SSSE3行原语(uplwBilinHRow/VRow)复用; dh≥96行分段多线程。
static void uplwBlitScaledF(uint8_t* dst, int w, int h, const uint8_t* src,
                            double sxL, double sxT, double sxR, double sxB,
                            double dL, double dT, double dR, double dB) {
    const double sw = sxR - sxL, sh = sxB - sxT;
    const double dw = dR - dL, dh = dB - dT;
    if (sw <= 0.0 || sh <= 0.0 || dw <= 0.0 || dh <= 0.0) return;
    const int dx0 = std::max(0, (int)floor(dL));
    const int dx1 = std::min(w, (int)ceil(dR));
    const int dy0 = std::max(0, (int)floor(dT));
    const int dy1 = std::min(h, (int)ceil(dB));
    if (dx1 <= dx0 || dy1 <= dy0) return;
    const double fx = sw / dw, fy = sh / dh;
    const int dwPix = dx1 - dx0;
    const size_t rowB = (size_t)w * 4;
    const bool sse = uplwSsse3Ok();
    const int64_t fxq = (int64_t)(fx * 65536.0 + 0.5);
    const int64_t ax0 =
        (int64_t)((sxL + ((double)dx0 + 0.5 - dL) * fx - 0.5) * 65536.0 + 0.5);
    auto rowJob = [&](int yb, int ye, uint8_t* H0, uint8_t* H1) {
        for (int y = yb; y < ye; y++) {
            uint8_t* dRow = dst + (size_t)y * rowB + (size_t)dx0 * 4;
            const double sy = sxT + ((double)y + 0.5 - dT) * fy - 0.5;
            const int y0 = (int)floor(sy);
            if (sy < -1.0 || sy > (double)h) {
                // 整行采样在快照外 → 透明(透桌面)
                memset(dRow, 0, (size_t)dwPix * 4);
                continue;
            }
            const double wy = sy - (double)y0;
            int ya = y0, yb2 = y0 + 1;
            if (ya < 0) ya = 0;               // 半覆盖: 钳边缘行(≤1px不可感)
            if (yb2 > h - 1) yb2 = h - 1;
            if (yb2 < 0) yb2 = 0;
            const uint8_t* s0 = src + (size_t)ya * rowB;
            const uint8_t* s1 = src + (size_t)yb2 * rowB;
            int wy15 = (int)(wy * 32767.0 + 0.5);
            if (wy15 < 0) wy15 = 0;
            if (wy15 > 32767) wy15 = 32767;
            if (!sse) {                        // 标量回退(理论不可达)
                const double wv0 = 1.0 - wy, wv1 = wy;
                const double sw1 = (double)w - 1.0;
                double sx = sxL + ((double)dx0 + 0.5 - dL) * fx - 0.5;
                uint8_t* o = dRow;
                for (int x = 0; x < dwPix; x++, sx += fx, o += 4) {
                    const double t =
                        sx < 0.0 ? 0.0 : (sx > sw1 ? sw1 : sx);
                    const int x0 = (int)t;
                    const int xa = (x0 + 1 < w) ? x0 + 1 : x0;
                    const double wxv = t - (double)x0;
                    const double a = 1.0 - wxv, b2 = wxv;
                    const uint8_t* p00 = s0 + (size_t)x0 * 4;
                    const uint8_t* p01 = s0 + (size_t)xa * 4;
                    const uint8_t* p10 = s1 + (size_t)x0 * 4;
                    const uint8_t* p11 = s1 + (size_t)xa * 4;
                    for (int c = 0; c < 4; c++)
                        o[c] = (uint8_t)(p00[c] * a * wv0 +
                                         p01[c] * b2 * wv0 +
                                         p10[c] * a * wv1 +
                                         p11[c] * b2 * wv1 + 0.5);
                }
            } else if (wy15 == 0 || ya == yb2) {
                uplwBilinHRow(dRow, s0, w, dwPix, ax0, fxq);
            } else {
                uplwBilinHRow(H0, s0, w, dwPix, ax0, fxq);
                uplwBilinHRow(H1, s1, w, dwPix, ax0, fxq);
                uplwBilinVRow(dRow, H0, H1, dwPix, wy15);
            }
        }
    };
    const unsigned hw = std::thread::hardware_concurrency();
    unsigned nt = (sse && (dy1 - dy0) >= 96 && hw > 1)
                      ? (hw < 8u ? hw : 8u) : 1u;
    if (nt <= 1u) {
        std::vector<uint8_t> hbuf((size_t)dwPix * 8);
        rowJob(dy0, dy1, hbuf.data(), hbuf.data() + (size_t)dwPix * 4);
        return;
    }
    std::vector<std::thread> pool;
    pool.reserve(nt - 1);
    std::vector<std::vector<uint8_t>> hbufs(nt);
    for (auto& hb : hbufs) hb.resize((size_t)dwPix * 8);
    const int step = (dy1 - dy0 + (int)nt - 1) / (int)nt;
    for (unsigned t = 0; t < nt; t++) {
        int yb = dy0 + (int)t * step, ye = yb + step;
        if (ye > dy1) ye = dy1;
        if (yb >= ye) break;
        uint8_t* H0 = hbufs[t].data();
        uint8_t* H1 = H0 + (size_t)dwPix * 4;
        if (t + 1 == nt) { rowJob(yb, ye, H0, H1); break; }  // 主线程末段
        pool.emplace_back([&rowJob, yb, ye, H0, H1] {
            rowJob(yb, ye, H0, H1);
        });
    }
    for (auto& th : pool) th.join();
}

// (#2642) 缩放冻结帧双缓冲合成 — snap=只读快照P(手势开始前真正上屏的无栏
// 渲染帧), dst=ULW背缓冲逐帧全量重建:
// ①背景=快照整帧逐行拷贝(特效静止), 图片旧位(src∩屏)清透明 — 清在dst
//   副本上, snap永不被写;
// ②图片=src几何区→dst几何区均匀缩放重采样(采样源=snap原样完整)。
// 旧擦除算法把快照本身清零后再从同一缓冲采样=采到全零=缩放期整张图片
// 消失、动画间隙渲染帧又出现=疯狂闪烁 — 双缓冲语义从结构上根除。
// dst全覆盖屏幕时跳过背景拷贝(blit输出覆盖全帧, 越界行写透明)。
static void uplwComposeScaleFrame(uint8_t* dst, int w, int h,
                                  const uint8_t* snap,
                                  double sl, double st, double sr, double sb,
                                  double dl, double dt, double dr, double db) {
    const size_t rowB = (size_t)w * 4;
    const bool fullCover =
        dl <= 0.0 && dt <= 0.0 && dr >= (double)w && db >= (double)h;
    if (!fullCover) {
        const int hx0 = sl < 0.0 ? 0 : (int)floor(sl);
        const int hx1 = sr > (double)w ? w : (int)ceil(sr);
        const int hy0 = st < 0.0 ? 0 : (int)floor(st);
        const int hy1 = sb > (double)h ? h : (int)ceil(sb);
        const bool hole = hx1 > hx0 && hy1 > hy0;
        for (int y = 0; y < h; y++) {
            uint8_t* d = dst + (size_t)y * rowB;
            const uint8_t* s = snap + (size_t)y * rowB;
            if (hole && y >= hy0 && y < hy1) {
                if (hx0 > 0) memcpy(d, s, (size_t)hx0 * 4);
                memset(d + (size_t)hx0 * 4, 0,
                       (size_t)(hx1 - hx0) * 4);
                if (hx1 < w)
                    memcpy(d + (size_t)hx1 * 4, s + (size_t)hx1 * 4,
                           (size_t)(w - hx1) * 4);
            } else {
                memcpy(d, s, rowB);
            }
        }
    }
    uplwBlitScaledF(dst, w, h, snap, sl, st, sr, sb, dl, dt, dr, db);
}

// (#2642取证) FCC_ZOOM_DUMP=N + FCC_ZOOM_DUMP_DIR=目录: 缩放合成帧(ULW
// 背缓冲=真实屏幕内容)逐帧写BMP — UPLW 内容不进 backbuffer, /screenshot
// 看不到合成画面, 缩放视觉验证必须走这里。0/缺省=关(零成本)。
static void uplwDumpFrame(const uint8_t* bgra, int w, int h, int frame) {
    static int s_max = -1;
    static std::string s_dir;
    if (s_max < 0) {
        const char* e = fcc::envGet("FCC_ZOOM_DUMP");
        s_max = (e && atoi(e) > 0) ? atoi(e) : 0;
        const char* d = fcc::envGet("FCC_ZOOM_DUMP_DIR");
        s_dir = (d && d[0]) ? d : "temp";
        if (s_max > 0) _mkdir(s_dir.c_str());
    }
    if (s_max <= 0 || frame <= 0 || frame > s_max || !bgra) return;
    // BGRA→BMP(BGR, 自下而上行序)
    std::vector<uint8_t> row((size_t)w * 3);
    const size_t dataB = row.size() * (size_t)h;
    const size_t off = 14 + 40;
    std::vector<uint8_t> hdr(off, 0);
    auto put16 = [&](size_t o, unsigned v) {
        hdr[o] = (uint8_t)(v & 0xff);
        hdr[o + 1] = (uint8_t)(v >> 8);
    };
    auto put32 = [&](size_t o, uint32_t v) {
        for (int i = 0; i < 4; i++) hdr[o + i] = (uint8_t)(v >> (i * 8));
    };
    hdr[0] = 'B'; hdr[1] = 'M';
    put32(2, (uint32_t)(off + dataB));
    put32(10, (uint32_t)off);
    put32(14, 40);
    put32(18, (uint32_t)w);
    put32(22, (uint32_t)h);
    put16(26, 1);
    put16(28, 24);
    put32(34, (uint32_t)dataB);
    put32(38, 2835); put32(42, 2835);
    char path[512];
    snprintf(path, sizeof(path), "%s\\zf%04d.bmp",
             s_dir.c_str(), frame);
    FILE* f = fcc::fileOpen(path, "wb");
    if (!f) return;
    fwrite(hdr.data(), 1, off, f);
    for (int y = h - 1; y >= 0; y--) {
        const uint8_t* s = bgra + (size_t)y * w * 4;
        for (int x = 0; x < w; x++) {
            row[(size_t)x * 3] = s[x * 4];
            row[(size_t)x * 3 + 1] = s[x * 4 + 1];
            row[(size_t)x * 3 + 2] = s[x * 4 + 2];
        }
        fwrite(row.data(), 1, row.size(), f);
    }
    fclose(f);
}

// (#2665 P1b) wid视频区alpha洞 — mpv自呈现窗(#2665 wid嵌入)位于layered主窗
// 之下, 主窗视频显示矩形内 alpha==0 像素合成即透出黑底盖住vid窗 → 提升为
// 预乘(0,0,0,1): UI/特效像素(alpha>0)原生浮vid之上(面板/菜单/信息栏可见),
// 透明洞像素 alpha=1 不穿透 → 鼠标归主窗(缩放/拖动/hover原路径零延迟)。
// 矩形=宿主视频显示矩形(wdAvoidImageRect同款公式, 逻辑→物理sc换算+rot swap)。
static void dx11WidHole(uint8_t* buf, int w, int h) {
    auto& v = g_viewer;
    // (#2665无缝切换) 同widNow口径widReady: UPLW粘滞回退场景下装载完成前
    // 不提升alpha(旧GL帧整幅正常显示), 装载完成帧才开洞
    if (!v.isVideo || !media::widReady() || v.baseW <= 0 || v.baseH <= 0 ||
        v.screenW <= 0)
        return;
    const float sc = (float)w / v.screenW;   // 逻辑→物理像素
    const float cx = (v.screenW * 0.5f + v.offsetX) * sc;
    const float cy = (v.screenH * 0.5f + v.offsetY) * sc;
    float hw = v.baseW * v.scale * 0.5f * sc;
    float hh = v.baseH * v.scale * 0.5f * sc;
    if (v.isRotated90()) std::swap(hw, hh);
    int x1 = std::max(0, (int)(cx - hw)), x2 = std::min(w, (int)(cx + hw));
    int y1 = std::max(0, (int)(cy - hh)), y2 = std::min(h, (int)(cy + hh));
    if (x2 <= x1 || y2 <= y1) return;
    for (int yy = y1; yy < y2; yy++) {
        uint8_t* row = buf + (size_t)yy * w * 4;
        for (int xx = x1; xx < x2; xx++) {
            uint8_t* p = row + xx * 4;
            if (!p[3])
                p[3] = 1;   // 仅透明像素; 预乘rgb=0保持(不可见残差)
        }
    }
}

// ============================================================================
// (#2665风主令) wid直通视频合成呈现路径 — 零回读根修
// wid嵌入时视频像素在插件vid窗自己的GPU呈现链里(不经宿主场景)。UPLW这条呈现
// 路径要求CPU位图 → 为UI上屏每帧把整幅场景GPU→CPU回读(Map): xin(4K + iGPU共享
// 内存 + mpv满载)实测400ms/帧 → 主循环2.5Hz → 鼠标消息积压丢失(面板不响应/
// 滚轮无效/右键不弹), 且直通本身失去意义。改为与NVIDIA机同构的已验证路径:
// 合成交换链(PREMULTIPLIED)+DirectComposition 直呈 — 场景在视频矩形处不画
// (alpha=0) → 下层vid窗透出满帧视频, UI(面板/右键菜单/信息栏)由DWM合成其上;
// 主窗 SLWA(255) → 整窗像素命中主窗(鼠标不再穿透到vid窗), 交互即时。
// ============================================================================
static bool s_widCompActive = false;
// (#2665根修) UPLW退役单向开关 — 首次wid合成进入即SetLayeredWindowAttributes
// (LWA_ALPHA)切属性模式, win32k规定SLWA与UpdateLayeredWindow不可混用 → 退出
// 后ULW静默失效=主窗黑屏(风主实测"关直通画面消失"; 无[UPLW]失败日志因ULW不
// 报错)。故UPLW单向退役: 进过一次wid后主窗恒走DComp合成交换链呈现(保留链,
// exit仅翻标志; DComp pres 0.26-0.66ms 远优于UPLW回读200-526ms=#2678风主令实测)。
static bool s_uplwRetired = false;
bool dx11WidCompositionActive() { return s_widCompActive; }
bool dx11UplwPresentActive() { return dx11UplwActive() && !s_widCompActive && !s_uplwRetired; }

// UPLW/回退直呈链 — blt(DISCARD)+BufferCount=1: 分层窗上 flip 模型内容不上屏,
// 故CPU位图路径必须 blt(语义同 dx11Init 第3步)。换链后旧 buffer 视图与场景RT
// 全部作废 → invalidateBackbufRtvCache + dx11RebuildSceneRT。
static bool dx11CreateHwndSwapChain(HWND hwnd) {
    if (!g_dx11.dxgiFactory || !hwnd) return false;
    SAFE_RELEASE(g_dx11.swapChain);
    DXGI_SWAP_CHAIN_DESC1 scd = {};
    scd.Width = (UINT)g_dx11.width;
    scd.Height = (UINT)g_dx11.height;
    scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    scd.SampleDesc.Count = 1;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount = 1;   // blt模型固定1后备缓冲
    scd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;   // blt: 分层窗口兼容(flip不上屏)
    scd.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
    scd.Flags = 0;   // 无翻转队列 → WAITABLE 语义不适用(回读端自行限频)
    HRESULT hr = g_dx11.dxgiFactory->CreateSwapChainForHwnd(
        (IUnknown*)g_dx11.device, hwnd, &scd, nullptr, nullptr, &g_dx11.swapChain);
    if (FAILED(hr) || !g_dx11.swapChain) {
        LOGW("[DX11] wid回退: CreateSwapChainForHwnd 失败 0x%08lX\n", hr);
        return false;
    }
    pkScWaitableFlag() = false;
    pkLatencyHandle() = nullptr;
    pkLatencySc() = nullptr;
    invalidateBackbufRtvCache();
    g_dx11.hwndSwapChain = true;
    return dx11RebuildSceneRT(g_dx11.width, g_dx11.height);
}

// 恢复设备级在途帧上限(拖动期曾收缩为1) — blt链无翻转队列, 设备级设置生效
static void dx11RestoreFrameLatency() {
    IDXGIDevice1* d1 = nullptr;
    if (g_dx11.device &&
        SUCCEEDED(g_dx11.device->QueryInterface(__uuidof(IDXGIDevice1), (void**)&d1)) && d1) {
        d1->SetMaximumFrameLatency((UINT)latencyCap());
        d1->Release();
    }
}

static bool dx11EnterWidComposition(HWND hwnd) {
    if (s_widCompActive) return true;
    // (#2665无缝切换) 启动即composition链的真GPU(epyc等非UPLW非WARP): 链规格
    // 与wid链完全同型(PREMULTIPLIED透明, dx11Init 1764行) — 无需重建! 重建
    // 空档=DComp visual断内容=黑屏(风主实测0.36.20"多了黑屏"); 只翻标志,
    // 挖洞由场景渲染按widReady开。HDR链(10bit)与UPLW链仍走原重建路径
    if (!g_dx11.hwndSwapChain && g_dx11.swapChain && g_dx11.dcompTarget &&
        g_dx11.dcompVisual && !g_dx11.hdrOut) {
        s_widCompActive = true;
        LOGI("[#2665] wid合成: 启动composition链原样复用(免重建免黑屏)\n");
        return true;
    }
    // (#2665根修) UPLW退役后二次进入: 合成交换链/DComp树仍在(exit不摘不释放),
    // 只需重申SLWA(255)+翻标志 — 重复CreateSwapChainForComposition会泄漏旧链
    if (s_uplwRetired && g_dx11.dcompTarget && g_dx11.dcompVisual &&
        g_dx11.swapChain && !g_dx11.hwndSwapChain) {
        SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
        s_uplwHasFrame = false;
        s_uplwBufOnScreen = false;
        s_uplwScreenHasBar = false;
        s_widCompActive = true;
        LOGI("[#2665] wid合成路径复用(链保留): UPLW已退役, 二次进入免重建\n");
        return true;
    }
    if (!g_dx11.device || !g_dx11.dxgiFactory || !hwnd) return false;
    if (dx11DCompUnavailable() || !s_pDCompositionCreateDevice) {
        LOGW("[#2665] wid合成不可用(DComp缺失/wine) — 保持UPLW回读路径\n");
        return false;
    }
    if (g_dx11.hdrOut) {
        // HDR 语义由 vid 窗自行呈现, 宿主UI走PQ合成链不适用 → 不切换路径
        LOGW("[#2665] HDR输出下wid保持UPLW回读路径(合成链为LDR 8bit)\n");
        return false;
    }
    SAFE_RELEASE(g_dx11.rtv);
    SAFE_RELEASE(g_dx11.swapChain);   // CPU位图直呈链退役(回读不再发生)

    DXGI_SWAP_CHAIN_DESC1 scd = {};
    scd.Width = (UINT)g_dx11.width;
    scd.Height = (UINT)g_dx11.height;
    scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    scd.SampleDesc.Count = 1;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount = 2;   // 浅队列: UI合成延迟≤1帧(交互优先于吞吐)
    scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    scd.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;   // alpha=0处透出下层vid窗
    scd.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    HRESULT hr = g_dx11.dxgiFactory->CreateSwapChainForComposition(
        (IUnknown*)g_dx11.device, &scd, nullptr, &g_dx11.swapChain);
    if (FAILED(hr)) {   // 老驱动不支持该标志 → 无标志重试(dx11Present退避门控兜底)
        scd.Flags = 0;
        hr = g_dx11.dxgiFactory->CreateSwapChainForComposition(
            (IUnknown*)g_dx11.device, &scd, nullptr, &g_dx11.swapChain);
    }
    bool chainOk = SUCCEEDED(hr) && g_dx11.swapChain;
    pkScWaitableFlag() = chainOk && scd.Flags != 0;   // ResizeBuffers 须传同标志
    if (chainOk) {
        IDXGISwapChain2* sc2 = nullptr;
        if (SUCCEEDED(g_dx11.swapChain->QueryInterface(
                __uuidof(IDXGISwapChain2), (void**)&sc2)) && sc2) {
            sc2->SetMaximumFrameLatency(1);   // wid期UI在途≤1帧(退出时恢复latencyCap)
            pkLatencyHandle() = sc2->GetFrameLatencyWaitableObject();
            pkLatencySc() = g_dx11.swapChain;
            sc2->Release();
        } else {
            pkLatencyHandle() = nullptr;
            pkLatencySc() = nullptr;
        }
        invalidateBackbufRtvCache();
        // DComp 树: device/target 复用(常规启动已建则不重建), visual 挂新链
        if (!g_dx11.dcompDevice) {
            hr = s_pDCompositionCreateDevice(g_dx11.dxgiDevice,
                                             __uuidof(IDCompositionDevice),
                                             (void**)&g_dx11.dcompDevice);
            chainOk = SUCCEEDED(hr) && g_dx11.dcompDevice != nullptr;
        }
        if (chainOk && !g_dx11.dcompTarget) {
            hr = g_dx11.dcompDevice->CreateTargetForHwnd(hwnd, TRUE, &g_dx11.dcompTarget);
            chainOk = SUCCEEDED(hr) && g_dx11.dcompTarget != nullptr;
        }
        SAFE_RELEASE(g_dx11.dcompVisual);
        if (chainOk) {
            hr = g_dx11.dcompDevice->CreateVisual(&g_dx11.dcompVisual);
            chainOk = SUCCEEDED(hr) && g_dx11.dcompVisual != nullptr;
        }
        if (chainOk)
            chainOk = SUCCEEDED(g_dx11.dcompVisual->SetContent((IUnknown*)g_dx11.swapChain));
        if (chainOk)
            chainOk = SUCCEEDED(g_dx11.dcompTarget->SetRoot(g_dx11.dcompVisual));
        if (chainOk)
            chainOk = SUCCEEDED(g_dx11.dcompDevice->Commit());
    }
    if (!chainOk || !dx11RebuildSceneRT(g_dx11.width, g_dx11.height)) {
        LOGW("[#2665] wid合成建立失败(0x%08lX) — 回退UPLW回读直呈\n", hr);
        SAFE_RELEASE(g_dx11.dcompVisual);
        if (!dx11CreateHwndSwapChain(hwnd)) return false;
        dx11RestoreFrameLatency();
        return false;
    }

    // 分层窗像素流交还DWM合成(位图模式→属性模式): alpha=255 使整窗像素命中
    // 主窗(缩放/拖动/右键/滚轮不再被vid窗吃掉), 透明处仅影响合成不影响命中。
    SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
    s_uplwRetired = true;   // (#2665根修) SLWA已设, ULW从此失效 — 单向退役UPLW
    s_uplwHasFrame = false;
    s_uplwBufOnScreen = false;
    s_uplwScreenHasBar = false;
    s_widCompActive = true;
    g_dx11.hwndSwapChain = false;
    LOGI("[#2665] wid合成路径启用: 合成交换链+DComp零回读(视频矩形透出vid窗)\n");
    return true;
}

static void dx11ExitWidComposition(HWND hwnd) {
    if (!s_widCompActive) return;
    s_widCompActive = false;
    // (#2665根修) 保留合成交换链+DComp树不摘 — 摘树+回退UPLW不可行:
    // enter时SLWA(LWA_ALPHA)已切属性模式, win32k禁SLWA与ULW混用 → UPLW的
    // UpdateLayeredWindow静默失效=主窗黑屏(风主实测"关直通画面消失")。
    // 且DComp pres 0.26-0.66ms远优于UPLW回读200-526ms(#2678风主令实测),
    // 主窗自首次wid起恒走合成交换链呈现(s_uplwRetired单向退役), 视频区
    // 挖洞随widEmbed=false消失=全窗UI正常合成。
    LOGI("[#2665] wid合成退出: 保留合成交换链呈现(UPLW已退役, 摘链回退"
             "UPLW会因SLWA/ULW互斥黑屏)\n");
}

// (#3363根修) 遮挡挂起检测态(声明与导出见 dx11RenderDue 上方)。
void dx11Present(int syncInterval) {    // (#2345) 首帧呈现时刻 — 启动端到端唯一客观口径("N秒才出图"类反馈定位)
    static bool s_bootPresentLogged = false;
    if (!s_bootPresentLogged) {
        s_bootPresentLogged = true;
        extern double g_fccBootT0;
        LOGI("[启动] 首次present: %.0fms (自main入口, 含设备创建%.0fms)\n",
                 (platformGetTime() - g_fccBootT0) * 1000.0, g_fccDevCreateMs);
    }
    // (#2703风主令) GPU栅栏背压 — present前等上一帧present之后的全部GPU命令
    // 完成: 渲染命令队列深度钳≈1帧, 积压根除/交互延迟≈1帧GPU+1帧DWM
    // (#2703语义保持)。D3D11 GetData 本就非阻塞(未就绪返回WAS_STILL_DRAWING,
    // flags仅控制是否flush)。(#2727实测) 等待时长≈DWM retire节拍(合成管线
    // buffer回收节奏 ~1.6ms): GPU渲染本身仅0.19ms(t.jpg), 但flip模型
    // backbuffer回收依赖DWM消费 — 栅栏等待呈现的是物理管线节拍, 非栅栏
    // 引入的串行损失(移除栅栏实测fps不变, 等待转移进Present阻塞)。
    // GPU hang超时500ms防死等。GPU慢(特效重)时此等待=GPU消化率背压。
    // (#3118) 延迟栅栏: 乒乓双query, pmode2+真GPU下等待目标延后一帧
    // (等End(N-2)而非End(N-1)) — CPU渲染帧N与GPU执行帧N-1重叠, 稳态
    // loop=1/max(CPU,GPU吞吐)精确对齐; 在途渲染命令≤2帧仍是结构硬上限
    // (等End(N-2)完成才放行本帧present提交, #2703防无界积压语义保持:
    // 750ms级积压需要无界队列, 深度2不可能)。WARP/pmode0维持立即栅栏
    // (#2703原语义, 交互延迟优先) — WARP帧时百ms级, 深度2=+1帧软件光栅
    // 延迟不可接受。实测基线(r.jpg fx3 pmode2): 延迟前 loop≈93/fenceWait
    // 10.5ms; FCC_NO_GPU_FENCE=1实测 loop反降至73.6(等待转入Present阻塞
    // +驱动层节流) — 无界提交更糟, 延迟栅栏是有界重叠的唯一定位点。
    // 状态(乒乓双槽)已提升至文件作用域 gpuFence 命名空间 — dx11RenderDue 的
    // GPU管线背压门(#3118)共享探询 End(N-1); 此处仅保留诊断计数为局部静态。
    static int s_fenceWaitN = 0, s_fenceSkipN = 0;   // (#2727) 栅栏决策计数(3s窗诊断)
    if (g_dx11.context && (gpuFence::q[0] || gpuFence::q[1])) {
        const bool s_noFence = gpuFence::noFence();
        // (#2703复现根修) 背压栅栏跳过条件收紧: 旧版 pkGpuAvg>1.2ms||presEma>1.2ms
        // 才等待 — gpuprof无数据(UHD620+低特效实测 pkGpuAvg恒0)且 pmode0 的
        // Present(0)非阻塞(presEma≈0) → 条件恒false → 栅栏恒跳过 → GPU命令
        // 队列积压750-840ms回归(xin 0.40.45实测static=750/drag=800ms, 风主
        // "延迟又巨大")。"无数据"≠"GPU快": 仅在**有数据且确证GPU快**(gpuAvg
        // ∈(0,1.2ms])时才允许跳过省flush; 无数据(保守等待)或慢(等待)。
        const bool gpuKnownFast =
            pkGpuAvg() > 0.0 && pkGpuAvg() <= 0.0012;
        const bool fenceWaitNeeded = !gpuKnownFast;
        // (#3118) 延迟栅栏适用域: pmode2(无限制吞吐档)+真GPU(非WARP);
        // 其余(pmode0/WARP)走立即栅栏(等End(N-1)) = #2703原始语义不变
        const bool delayedFence = presentModeCached() == 2 &&
                                  !dx11IsWarpSoftwareAdapter();
        // 等待目标槽: 延迟=本槽(seq&1, 上上次End即End(N-2));
        //           立即=对槽((seq-1)&1, 上次End即End(N-1))
        const unsigned wIdx =
            delayedFence ? (gpuFence::seq & 1u) : ((gpuFence::seq - 1u) & 1u);
        if (!s_noFence && fenceWaitNeeded && gpuFence::ends[wIdx] > 0) {
        s_fenceWaitN++;
        BOOL done = FALSE;
        auto tF0 = platformGetTime();
        bool first = true;
        for (;;) {
            // 首次探询带flush(把上帧End+present推给GPU触发执行); 未完成时
            // 后续自旋改DONOTFLUSH纯探询 — flags=0每次GetData都flush驱动
            // 队列, 紧密yield自旋=flush风暴(#2727实测t.jpg栅栏自旋1.05ms,
            // GPU帧时才0.185ms, 大头是flush驱动调用开销而非真等待)
            HRESULT fhr = g_dx11.context->GetData(
                gpuFence::q[wIdx], &done, sizeof(done),
                first ? 0u : (UINT)D3D11_ASYNC_GETDATA_DONOTFLUSH);
            first = false;
            if (fhr == S_OK) break;
            double waited = platformGetTime() - tF0;
            if (waited > 0.5) break;
            // (#2727) 短等(<0.3ms)快速自旋(GPU快时零延迟, t.jpg~0.2ms完成);
            // 长等切Sleep(1)真休眠 — 高特效下GPU帧时数ms, 紧密yield自旋
            // 每帧烧数ms CPU(实测w3.jpg waitAvg=7-8ms/帧=一核), 与渲染/GPU
            // 争资源反拖帧率; Sleep(1)唤醒粒度1ms对背压等待无感
            if (waited < 0.0003)
                std::this_thread::yield();
            else
                Sleep(1);
        }
        // (#2727诊断) 栅栏等待耗时 3s窗
        double tFW = platformGetTime() - tF0;
        static double s_fwSum = 0, s_fwMax = 0, s_fwWin = 0;
        static int s_fwN = 0;
        s_fwSum += tFW;
        s_fwN++;
        s_diagFenceSum += tFW;   // (#2727) env诊断用(本进程读数)
        s_diagFenceN++;
        if (tFW > s_fwMax) s_fwMax = tFW;
        double nwF = platformGetTime();
        if (nwF - s_fwWin >= 3.0) {
            LOGD("[FenceDiag] waitAvg=%.3fms waitMax=%.3fms n=%d (3s窗)\n",
                     s_fwN ? s_fwSum * 1000.0 / s_fwN : 0.0, s_fwMax * 1000.0, s_fwN);
            s_fwSum = s_fwMax = 0;
            s_fwN = 0;
            s_fwWin = nwF;
        }
        // (#2727) query 复用: EVENT query 可重复 End, 不每帧 Create/Release
        // (实测 d3dCreates.query 每会话数万次=驱动对象churn 增加GPU命令流
        // 噪声); 上帧已 S_OK(等待块保证)后 End 覆盖发出新信号点
        } else if (!s_noFence) {
            s_fenceSkipN++;   // GPU空闲: 免等待, 队列深度天然≤1(提交率已被GPU跨度钳)
        }  // !s_noFence
    }
    // (#2727诊断) GPU帧跨度 + 栅栏决策 3s窗(日志行 + env窗发布读数)
    {
        static double s_fdWin = 0.0;
        double nowFd = platformGetTime();
        if (nowFd - s_fdWin >= 3.0) {
            s_diagFenceAvg = s_diagFenceN > 0.0 ? s_diagFenceSum * 1000.0 / s_diagFenceN : 0.0;
            s_diagWaitWin = (double)s_fenceWaitN;
            s_diagSkipWin = (double)s_fenceSkipN;
            LOGD("[FenceDiag] gpuAvg=%.3fms wait=%d skip=%d waitAvg=%.3fms\n",
                     pkGpuAvg() * 1000.0, s_fenceWaitN, s_fenceSkipN, s_diagFenceAvg);
            s_fdWin = nowFd;
            s_fenceWaitN = 0;
            s_fenceSkipN = 0;
            s_diagFenceSum = 0.0;
            s_diagFenceN = 0.0;
        }
    }
    // (#2727根修) 栅栏事件: End 移到 present 之前 — 本帧渲染命令在进入
    // dx11Present 前已全部提交(stream顺序), 此处 End 只覆盖"渲染命令完成",
    // 不含 present 的 flip 交接: 旧版 End 在 present 后, fence 信号语义
    // 含 flip 交接(DWM retire 节拍), 把 #2703 的"渲染命令队列深度钳制"
    // 错误扩大到 flip 管线 — 防积压职责本应各管各的(渲染命令队列=栅栏,
    // flip在途=MaximumFrameLatency)。注: End 前移后吞吐不变(实测 t.jpg
    // ~615fps = DWM 合成管线 retire 率物理上限, GPU util 仅 8%,
    // FCC_LATENCY=2/移除栅栏均验证), 此改动的价值是语义正确+等待可归因。
    if (g_dx11.context && g_dx11.device) {
        // (#2727) query 持久创建一次复用; 每帧 End 覆盖发出新信号点
        // (#3118) End进本帧槽(seq&1): 延迟路径下帧将等本槽的"上上次"End —
        // 乒乓双槽保证任一时刻在途End≤2(帧N-1槽+帧N槽), 立即路径下帧等
        // 对槽的上次End(与旧单query语义等价: 等待块已S_OK保证本槽旧End完成)
        const unsigned eIdx = gpuFence::seq & 1u;
        if (!gpuFence::q[eIdx]) {
            D3D11_QUERY_DESC qd = {};
            qd.Query = D3D11_QUERY_EVENT;
            if (FAILED(g_dx11.device->CreateQuery(&qd, &gpuFence::q[eIdx])) ||
                !gpuFence::q[eIdx])
                gpuFence::q[eIdx] = nullptr;
        }
        if (gpuFence::q[eIdx]) {
            g_dx11.context->End(gpuFence::q[eIdx]);
            gpuFence::ends[eIdx]++;
        }
        gpuFence::seq++;
    }

    dx11PumpDebugLayerLogs();   // (#2354) D3D11 debug层消息泵(0.5s限频空转)
    // (#2354风主令) 呈现分叉只按硬件:
    // ① 纯VM(WARP/软件适配器): 保留 1.33.32 级 sceneTex 回读 → UPLW(无
    //    Present)。WARP=CPU光栅器, 像素数据本来就在CPU侧, 回读无GPU回传
    //    惩罚(风主钦定流畅基准)。UI 已由 dx11CompositeScene 保持画在
    //    sceneTex, 回读含 UI。
    // ② 真GPU(含iGPU)恒走下方通用 swapchain Present(DComp透明合成):
    //    零回读零拷贝+桌面透出+完整特效引擎 — iGPU门控(fx==0→HWND blt
    //    +SLWA(255))已删(真GPU整窗黑屏+特效禁用, 风主怒斥)。
    // (#2354插线; #2428风主令默认化) ②例外: Intel核显(无NVIDIA)默认走①同款
    // 立即呈现(FCC_INTEL_UPLW=0可回退) — iGPU共享内存回读近零成本, UPLW无
    // swapchain/DWM帧队列=拖动跟手(禁DComp/present呈现队列, 只使用最新帧);
    // 特效引擎保留(fastRenderMode不触发)。
    // (#2665风主令) wid直通视频: 呈现路径按状态翻转 — 合成交换链+DComp(零回读)
    // 接管期间主窗不走UPLW位图流(每帧整幅回读被mpv满载iGPU拖到400ms/帧=主循环
    // 2.5Hz=鼠标消息积压丢失的根因); vid窗关闭/退出wid后自动恢复UPLW(Intel默认)。
    // enter失败则粘滞回退(不再逐帧重试), wid翻转离开时复位允许再试。
    static bool s_widCompFailed = false;
    // (#2665无缝切换) 交接门控=widReady(嵌入且装载完成): 重建期(widEmbed已true
    // 但装载未完)主窗保持UPLW+旧GL帧冻结显示, FILE_LOADED帧才DComp交接+挖洞
    // (vid窗SHOW同帧) = 无空窗; 旧条件widEmbed在initBegin瞬间true=1s黑屏空窗。
    // (#2665双向无缝) 退出延迟到GL首帧: wid激活中(s_widCompActive)且GL新帧
    // 未上纹理(textureId==0, 开直通交接时已清)时保持widNow=true — DComp+透明
    // 视频区继续透出vid窗冻结画面; GL首帧上传后widNow=false退出合成(主窗新帧
    // 盖vid窗, 插件泵延迟隐藏vid窗) = 关直通零空窗
    const bool widNow = g_viewer.isVideo &&
        (media::widReady() || (s_widCompActive && g_viewer.textureId == 0));
    if (widNow != s_widCompActive) {
        if (widNow) {
            if (!s_widCompFailed && !dx11EnterWidComposition(g_hwnd))
                s_widCompFailed = true;
            // (#2665无缝切换) 交接帧原子清视频纹理: toggle起旧GL末帧冻结显示,
            // 至wid装载完成本帧清纹理(视频区转透明)+DComp激活+Present后vid窗
            // SHOW, 一个DWM合成周期完成新旧画面替换 = 零空窗; needsUpdate强制
            // 交接帧重绘(静止节流门下场景不刷=旧帧位图滞留盖vid窗)
            extern void releaseVideoDisplayTexture();
            releaseVideoDisplayTexture();
            g_viewer.needsUpdate = true;
        } else {
            dx11ExitWidComposition(g_hwnd);
            s_widCompFailed = false;
        }
    }
    if (dx11UplwPresentActive()) {
        extern void presentFastUplw(uint8_t* bgra);
        int w = g_dx11.width, h = g_dx11.height;
        bool doUplw = false;   // 提升作用域: 末尾帧率计数需要(=本帧是否上屏)
        if (w > 0 && h > 0) {
            // (#2354风主00:28令修复) 冻结缓冲与 s_uplwBuf 同生命周期预分配:
            // 拖动开始零 new/delete — xin 内存临界环境 33MB 分配触发硬页错误
            // 卡 ~1s(实测 mouseToPresent 987-1046ms 根因), 预分配后拖动首帧
            // 与 win10 同级(2.76ms 实证)。
            if (!s_uplwBuf || s_bufW != w || s_bufH != h) {
                delete[] s_uplwBuf;
                delete[] s_dragFreeze; s_dragFreeze = nullptr; s_frzW = 0;
                // (#2220) 零初始化: 回读弃帧时(查询超时)呈现上一帧内容,
                // 首帧即弃帧不呈现未初始化内存
                s_uplwBuf = new (std::nothrow) uint8_t[(size_t)w * h * 4]();
                s_dragFreeze = new (std::nothrow) uint8_t[(size_t)w * h * 4]();
                s_frzW = s_dragFreeze ? w : 0; s_frzH = s_dragFreeze ? h : 0;
                s_bufW = w; s_bufH = h;
                // (#2560) 新缓冲零初始化=冻结源失效(直至下次含图回读);
                // (#2642) 屏幕镜像/缩放快照/拖动冻结/几何记录全作废
                s_uplwHasFrame = false;
                s_uplwBufOnScreen = false;
                s_uplwScreenHasBar = false;
                s_zoomSnapReady = false;
                s_dragFreezeValid = false;
                s_zoomFreezeFrame = false;
                s_imgGeomScale = 0;
            }
            if (s_uplwBuf) {
                // (#2354风主22:53令) 拖动=冻结帧CPU平移+UPLW立即呈现。
                // GPU渲染整段跳过(main_dx11 uplwDragFreeze 门控: 图片/特效/
                // UI/composite 全不动 = sceneTex 冻结在拖动前最后帧, 含特效
                // 画面); 此处把冻结帧按拖动位移平移直呈 — 零回读(Intel Map
                // 病态死刑, 见 maptest 实锤)零GPU, 拖动延迟≈平移2ms+ULW 20ms。
                // (#2354风主00:28令) 平移帧清除 UI 区域(信息栏等快照跟随平移
                // =信息栏被拖着跑, 风主怒斥) — 拖动中信息栏不显示, 松手恢复。
                if (!g_viewer.isDragging) {
                    s_dragFreezeValid = false;   // 松手: 下帧恢复渲染+回读正常路径
                } else if (dx11UplwDragFreezeReady() && s_dragFreeze &&
                           s_frzW == w) {
                    // (#2642) 冻结源就绪门(dx11UplwDragFreezeReady): 屏幕当前
                    // 内容==s_uplwBuf 且无信息栏像素(干净帧)。未就绪(缩放合成
                    // 期/信息栏刚关闭/先行图期)→落入下方回读路径, 主循环拖动
                    // 门同样按就绪放行渲染, 一帧当前状态无栏渲染上屏后平移
                    // 接管 — 根除旧版两缺陷: 从陈旧缓冲冻结(缩放后拖动图片
                    // 缩回=变小)与冻结源擦信息栏带(图片顶部在栏下被擦成
                    // 透明=残缺)。信息栏由 eval 入口即关+showInfoBar 呛断,
                    // 拖动中恒无栏, 松手后恢复正常显示逻辑。
                    if (!s_dragFreezeValid) {
                        // 冻结源=s_uplwBuf(==屏幕内容, 无栏)
                        memcpy(s_dragFreeze, s_uplwBuf, (size_t)w * h * 4);
                        // P(s_dragFreeze)被平移源覆写 → 缩放快照作废(松手后
                        // 窗口内紧跟滚轮必须重新取样, 不得复用脏P)
                        s_zoomSnapReady = false;
                        // 图片完整几何(与源同帧)与平移矩形(∩屏)
                        uplwImageGeomD(&s_frzGeomL, &s_frzGeomT,
                                       &s_frzGeomR, &s_frzGeomB);
                        uplwGeomClipD(s_frzGeomL, s_frzGeomT,
                                      s_frzGeomR, s_frzGeomB, w, h,
                                      &s_frzImgRect);
                        s_frzScale = (double)g_viewer.scale;
                        s_freezeOffX = g_viewer.offsetX;
                        s_freezeOffY = g_viewer.offsetY;
                        s_dragFreezeValid = true;
                        LOGI("[UPLW] 拖动冻结帧就绪 (%dx%d imgRect=%ld,%ld"
                                 "-%ld,%ld)\n", w, h, s_frzImgRect.left,
                                 s_frzImgRect.top, s_frzImgRect.right,
                                 s_frzImgRect.bottom);
                    }
                    // offsetX/Y 为 screenW 坐标系 → 物理像素换算
                    double sc = (g_viewer.screenW > 0.0)
                                    ? (double)w / g_viewer.screenW : 1.0;
                    int dx = (int)llround(
                        (g_viewer.offsetX - s_freezeOffX) * sc);
                    int dy = (int)llround(
                        (g_viewer.offsetY - s_freezeOffY) * sc);
                    // 平移帧 = 全透明底 + 仅图片矩形(含阴影)位移拷贝 —
                    // 冻结源本无栏(就绪门保证), 无需任何擦除; 图片区域完整
                    memset(s_uplwBuf, 0, (size_t)w * h * 4);
                    const size_t rowB = (size_t)w * 4;
                    int sx1 = s_frzImgRect.left, sy1 = s_frzImgRect.top;
                    int sx2 = s_frzImgRect.right, sy2 = s_frzImgRect.bottom;
                    for (int sy = sy1; sy < sy2; sy++) {
                        int dyp = sy + dy;
                        if (dyp < 0 || dyp >= h) continue;
                        int dxp = sx1 + dx, cnt = sx2 - sx1;
                        // 左溢出: 目标裁掉的列数必须同步右移源起点 — 旧版源仍
                        // 从sx1取=屏幕左缘永远显示冻结矩形开头内容(图片位置不
                        // 更新+错位残缺, xin实锤 #2678问题3)
                        int srcx = sx1;
                        if (dxp < 0) { cnt += dxp; srcx -= dxp; dxp = 0; }
                        if (dxp + cnt > w) cnt = w - dxp;
                        if (cnt <= 0) continue;
                        memcpy(s_uplwBuf + (size_t)dyp * rowB +
                                   (size_t)dxp * 4,
                               s_dragFreeze + (size_t)sy * rowB +
                                   (size_t)srcx * 4,
                               (size_t)cnt * 4);
                    }
                    // (#2665 P1b) wid洞: 平移后矩形内透明像素a=1(鼠标不穿透,
                    // vid窗经洞透出); 旧洞位rgb=0残差不可见且随memset清除
                    dx11WidHole(s_uplwBuf, w, h);
                    // (#2678) pan帧脏检测: 内容==屏幕镜像(dx=dy=0 按下未动,
                    // 或 UP 丢失 isDragging 卡死期)且该内容已在屏 → 跳过本次
                    // UPLW 全量同步调用(VM 上 8MB≈40ms/帧白耗 = xin 静止期
                    // 卡死放大器)。memcmp(SSE 8MB≈0.5ms) 远廉于 UPLW。
                    if (s_uplwPrev && s_prevW == w && s_prevH == h &&
                        s_uplwBufOnScreen &&
                        memcmp(s_uplwBuf, s_uplwPrev,
                               (size_t)w * h * 4) == 0) {
                        // (#2678) 跳过=屏幕内容连续未变(与正常路径memcmp相等
                        // 分支同义) → 维护静态计数使 dx11ScreenStatic 闭合,
                        // 静态场景门生效(按住不动期主循环休眠, 鼠标动即醒)。
                        s_uplwOwed = false;
                        if (s_uplwStaticRun < 1000) s_uplwStaticRun++;
                        return;   // 屏幕已是该内容, 零系统调用零上传
                    }
                    presentFastUplw(s_uplwBuf);
                    s_uplwStaticRun = 0;   // (#2678) 呈现=内容变化, 连续未变链清零
                                                   // (与正常路径changed分支对齐)
                    uplwMirrorPresented(s_uplwBuf, w, h);   // (#2678) 统一镜像维护
                    // (#2560) 冻结源已验含图 → 平移帧=真实含图上屏
                    s_uplwContentShown = true;
                    // (#2642) 平移帧==屏幕内容(镜像成立, 无栏); 记录平移后
                    // 图片完整几何(累计位移) — 拖动中/松手后紧跟滚轮时缩放
                    // 快照采样区据此, 不错位
                    s_uplwBufOnScreen = true;
                    s_uplwScreenHasBar = false;
                    s_imgGeomL = s_frzGeomL + dx;
                    s_imgGeomT = s_frzGeomT + dy;
                    s_imgGeomR = s_frzGeomR + dx;
                    s_imgGeomB = s_frzGeomB + dy;
                    s_imgGeomScale = s_frzScale;
                    // (#2354) 平移帧节奏诊断(每30帧): 拖动延迟爬升定位
                    {
                        static int s_pdCnt = 0;
                        static double s_pdLast = 0.0;
                        double _pd0 = platformGetTime();
                        if (s_pdLast > 0.0 && (s_pdCnt++ % 30) == 0)
                            LOGD("[UPLW-pan] fr%d dt=%.2fms\n",
                                     s_pdCnt, (_pd0 - s_pdLast) * 1000.0);
                        s_pdLast = _pd0;
                    }
                    {   // (#2354) 拖动延迟测量链③呈现完成 — 仅拖动中打点:
                        // 松手后首帧(WARP慢渲染)会污染末值(实测954ms假象),
                        // 拖动中末值才是跟手性真实读数(1.88-2.29ms 实证)
                        extern double g_dragPresentT;
                        extern double g_dragMouseT;
                        if (g_dragMouseT > 0.0 && g_viewer.isDragging)
                            g_dragPresentT = platformGetTime();
                    }
                    dx11CountFrameFps(true, false);  // 平移帧=真实上屏
                    return;
                }
                // (#2642) UPLW缩放冻结帧 — 双缓冲逐帧全量重建合成上屏。
                // 本分支由 dx11UplwZoomFreezeEval 同源判定(s_zoomFreezeFrame)
                // 驱动(主循环渲染门消费同一结果: 手势窗内GPU渲染整段跳过,
                // 两侧独立判定会错位=闪烁)。双buffer语义:
                //   P = s_dragFreeze(只读快照 = 手势开始前真正上屏的无栏渲染帧,
                //       含特效画面, eval已验 onScreen&&!hasBar)
                //   dst = ULW背缓冲(逐帧全量重建: 拷贝P→图片旧位清透明[清在
                //       副本上]→从P完整采样按当前scale缩放重画)
                // 旧擦除算法把P的图片矩形清零后再从同一缓冲同矩形采样=采到
                // 全零透明 = 缩放期整张图片消失, 动画间隙渲染帧图片又出现
                // = 逐帧交替疯狂闪烁(win10实锤) — 双buffer从结构上根除。
                // 特效静止(背景=P)+图片跟手缩放; 手势窗停顿后 eval 置
                // needsUpdate 补一帧锐化渲染(同拖动松手语义)。
                if (s_zoomFreezeFrame) {
                    if (!s_zoomSnapReady) {
                        // (#2678B) 快照P=屏幕真实内容镜像 — uplwBits(DIB合成)期
                        // s_uplwBuf≠屏幕(旧版吃错缓冲=第二段手势内容错位真凶之一);
                        // 镜像在所有呈现点维护(s_uplwPrev==屏幕), 未就绪回退buf
                        const uint8_t* snapSrc =
                            (s_uplwPrev && s_prevW == w && s_prevH == h)
                                ? s_uplwPrev : s_uplwBuf;
                        memcpy(s_dragFreeze, snapSrc, (size_t)w * h * 4);
                        // 快照几何=最近上屏内容的图片完整几何记录(与P同源;
                        // 首帧动画已推进一步, 按快照时刻重算会错位=环带残影)
                        if (s_imgGeomScale > 0.0) {
                            s_zoomSnapL = s_imgGeomL;
                            s_zoomSnapT = s_imgGeomT;
                            s_zoomSnapR = s_imgGeomR;
                            s_zoomSnapB = s_imgGeomB;
                            s_zoomSnapScale = s_imgGeomScale;
                        } else {
                            uplwImageGeomD(&s_zoomSnapL, &s_zoomSnapT,
                                           &s_zoomSnapR, &s_zoomSnapB);
                            s_zoomSnapScale = (double)g_viewer.scale;
                        }
                        s_zoomSnapReady = true;
                        LOGI("[UPLW] 缩放冻结快照就绪 (%dx%d geom=%.0f,"
                                 "%.0f-%.0f,%.0f scale=%.3f src=%s)\n", w, h,
                                 s_zoomSnapL, s_zoomSnapT, s_zoomSnapR,
                                 s_zoomSnapB, s_zoomSnapScale,
                                 s_imgGeomScale > 0.0 ? "record" : "recompute");
                    }
                    // dst几何=快照几何×k(当前scale/快照scale), 中心=当前中心
                    double dL, dT, dR, dB;
                    uplwScaleDstGeom(s_zoomSnapL, s_zoomSnapT, s_zoomSnapR,
                                     s_zoomSnapB, s_zoomSnapScale,
                                     &dL, &dT, &dR, &dB);
                    // 合成直写DIB(免presentFastUplw内33MB memcpy); Begin
                    // 失败(理论不可达)回退s_uplwBuf原路径
                    extern uint8_t* platformUplwCompositeBegin(int w, int h);
                    extern void platformUplwFlush(int w, int h);
                    uint8_t* uplwBits = platformUplwCompositeBegin(w, h);
                    uint8_t* compDst = uplwBits ? uplwBits : s_uplwBuf;
                    double _zc0 = platformGetTime();
                    uplwComposeScaleFrame(compDst, w, h, s_dragFreeze,
                                          s_zoomSnapL, s_zoomSnapT,
                                          s_zoomSnapR, s_zoomSnapB,
                                          dL, dT, dR, dB);
                    // (#2665 P1b) wid洞: 缩放合成后当前视频矩形透明像素a=1
                    dx11WidHole(compDst, w, h);
                    double _zc1 = platformGetTime();
                    if (uplwBits) {
                        platformUplwFlush(w, h);
                        // 屏幕内容=合成帧(DIB), s_uplwBuf≠屏幕 → 镜像不成立
                        // (快照连续性由 s_zoomSnapReady 维持, 不据此重建)
                        s_uplwBufOnScreen = false;
                        uplwMirrorPresented(compDst, w, h);   // (#2678) 屏幕真实内容=合成帧
                    } else {
                        presentFastUplw(s_uplwBuf);
                        s_uplwBufOnScreen = true;
                        uplwMirrorPresented(s_uplwBuf, w, h);   // (#2678) 统一镜像维护
                    }
                    s_uplwScreenHasBar = false;   // 合成帧必无栏(快照无栏)
                    double _zc2 = platformGetTime();
                    static int s_zfCnt = 0;
                    if ((s_zfCnt++ % 30) == 0)
                        LOGD("[UPLW-zoom] fr%d cpy+bl=%.1fms ulw=%.1fms"
                                 " dst=%.0f,%.0f-%.0f,%.0f k=%.3f\n", s_zfCnt,
                                 (_zc1 - _zc0) * 1000.0,
                                 (_zc2 - _zc1) * 1000.0, dL, dT, dR, dB,
                                 (s_zoomSnapScale > 1e-4)
                                     ? (double)g_viewer.scale / s_zoomSnapScale
                                     : 1.0);
                    s_uplwContentShown = true;  // 快照已验含图=真实含图上屏
                    // (#2678B) 记录本帧几何+scale(与pan/正常路径同语义) —
                    // 旧版唯缩放冻结不更新 → 两段手势间快照重建基准停留旧位,
                    // 屏幕已是新缩放位 → 第二段手势大小/位置混乱(风主#12722真凶)
                    s_imgGeomL = dL; s_imgGeomT = dT;
                    s_imgGeomR = dR; s_imgGeomB = dB;
                    s_imgGeomScale = (double)g_viewer.scale;
                    uplwDumpFrame(compDst, w, h, s_zfCnt);  // 取证(env门控)
                    dx11CountFrameFps(true, false);  // 缩放帧=真实上屏
                    return;
                }
                // 冻结缓冲不可用: 落入下方正常回读路径兜底
                // (#2354) WARP=CPU光栅器回读即时; Intel真GPU=同步回读(驱动
                // staging完成报告病态: Map(DO_NOT_WAIT) 199/199恒WAS_STILL_
                // DRAWING、query永不done — 乒乓/查询路线全死刑, maptest实锤;
                // 同步Map静止负载≈24ms, 动画档限频33ms下可承载30fps特效档)
                bool fresh = dx11ReadbackFresh(s_uplwBuf, w, h);
                // (#2560) 无效画面帧不上屏 — ①textureId==0(接管初期/换图
                // 间隙); ②本帧渲染内容无效(s_frameContentValid=false: 纹理
                // 已就绪但布料 mesh 未建且无 hold 帧的透明底帧, 接管初期
                // 29ms 级窗口, r10 只查 textureId 拦不住 → 透明帧覆盖先行图
                // = WARP→DX 切换闪烁)。也不得置冻结源有效。语义=屏幕保持
                // 现状(先行图/上一屏), 非弃帧非欠屏。
                // (#2665 P1b) wid模式无宿主纹理(mpv自呈现窗) — textureId恒0
                // 不得误判"换图间隙"(否则UPLW永不上屏新内容=面板/菜单不出现、
                // 缩放拖动冻结判定失效卡死); 有图判定改dimsLoaded(插件上报
                // 视频尺寸=vid窗在展示)。
                const bool wid = g_viewer.isVideo && media::widEmbed();
                const bool noImgFrame =
                    fresh && ((wid ? !g_viewer.dimsLoaded : g_viewer.textureId == 0) ||
                              !s_frameContentValid);
                if (noImgFrame) fresh = false;
                if (fresh) {
                    s_uplwHasFrame = true;   // (#2560) 含图真实帧 → 冻结源自此有效
                    // (#2642) 记录本帧图片完整几何+当时scale — 缩放快照的
                    // 采样区/仿射基准(与缓冲内容同帧同源, 首帧动画已推进一步
                    // 时按快照时刻重算会错位=环带残影)
                    uplwImageGeomD(&s_imgGeomL, &s_imgGeomT,
                                   &s_imgGeomR, &s_imgGeomB);
                    s_imgGeomScale = (double)g_viewer.scale;
                }
                // (#2220) 交互区域 alpha≥1 提升 — ULW 层窗口的 OS 级命中测试
                // (WindowFromPoint/点击/滚轮投递)按[已呈现位图]逐像素 alpha:
                // alpha=0 → 穿透到下层窗口。区域(每帧权威更新)与内容 alpha
                // 脱节 = 交互死角: 信息栏隐藏后顶部触发条 alpha=0 → 贴顶悬停
                // 无法唤醒; UI 刚出现的呈现窗内点击穿透 — "第一次点击无反应,
                // 第二次点击才执行第一次的操作"根因(点击路由到下层窗口)。
                // 区域内真透明像素(纯黑)提升为 alpha=1(0.4% 不可见, 预乘一致,
                // 不改变画面); 加色发光像素(rgb>0,a=0)不动; 区域外不动。
                // (#2678) 门控: 仅真实回读帧(缓冲被新内容覆盖, 提升需重做)或
                // 矩形集合变化时扫描 — 4K 全矩形逐像素遍历在弃帧上是纯浪费
                // (缓冲未变, 提升结果仍在); xin pres 病理组成之一。
                {
                    extern int fccInteractiveRectsSnapshot(RECT* out,
                                                           int maxRects);
                    RECT rects[48];
                    int nR = fccInteractiveRectsSnapshot(rects, 48);
                    static RECT s_prevRects[48];
                    static int s_prevNR = -1;
                    bool rectsChanged = (nR != s_prevNR);
                    if (!rectsChanged) {
                        for (int i = 0; i < nR; i++) {
                            if (memcmp(&rects[i], &s_prevRects[i],
                                       sizeof(RECT))) {
                                rectsChanged = true;
                                break;
                            }
                        }
                    }
                    if (fresh || rectsChanged) {
                        s_prevNR = nR;
                        for (int ri = 0; ri < nR; ri++) {
                            s_prevRects[ri] = rects[ri];
                            int x1 = (int)rects[ri].left, y1 = (int)rects[ri].top;
                            int x2 = (int)rects[ri].right, y2 = (int)rects[ri].bottom;
                            if (x1 < 0) x1 = 0;
                            if (y1 < 0) y1 = 0;
                            if (x2 > w) x2 = w;
                            if (y2 > h) y2 = h;
                            for (int yy = y1; yy < y2; yy++) {
                                uint8_t* row = s_uplwBuf + (size_t)yy * w * 4;
                                for (int xx = x1; xx < x2; xx++) {
                                    uint8_t* p = row + xx * 4;
                                    if (!(p[0] | p[1] | p[2] | p[3]))
                                        p[3] = 1;
                                }
                            }
                        }
                        // (#2665 P1b) wid视频洞: 矩形内透明像素a=1 → vid窗经主窗透出
                        // 且鼠标不穿透(交互归主窗原路径); UI/特效像素保留原生合成在上
                        dx11WidHole(s_uplwBuf, w, h);
                    }
                }
                // (#10404) UPLW 脏检测 + 变化限频 — UPLW 是同步 win32k 调用,
                // VM(WARP/DWM软件合成)上 5-9ms/帧 + 忙时尖峰 30ms+; 旧版每帧
                // 无条件 memcpy 8MB + UPLW(静止画面也全链重跑), 菜单弹出/
                // 悬停期间每帧阻塞主线程 = 弹出卡顿 + 输入迟滞(交互卡死感)。
                // ① 回读内容全量比较(SSE memcmp 8MB≈0.5ms, 零漏检): 未变跳过
                //    UPLW, 静止时零系统调用
                // ② 有变化时限频 30fps(UPLW 间隔 ≥33ms): 动画流畅且 UPLW
                //    占用减半, 主循环消息泵延迟显著下降
                // (#2220) ③ 欠屏不变式: 被限频跳过的"已变化"帧与回读弃帧
                //    置 s_uplwOwed — 主循环休眠判定据此禁止休眠, 循环继续
                //    渲染至 ≥33ms 到期真实上屏。旧版无此保证: 变化帧被跳过
                //    后主循环随即休眠 → 最终帧永不呈现 → 屏幕冻结在旧位图
                //    (右键菜单点击项/点外关闭后菜单仍显示; 用户点"幽灵菜单"
                //    实际落到图片逻辑 = 鼠标事件混乱)。真上屏或内容回到已
                //    上屏状态(memcmp相等)时清欠屏。
                // (#2678) 镜像缓冲提升文件级(pan/缩放冻结/正常三呈现点共享),
                // 此处仅确保尺寸就绪(memcmp 前置: 尺寸变化重置静态计数)。
                uplwMirrorEnsure(w, h);
                doUplw = false;
                if (noImgFrame) {
                    s_uplwOwed = false;   // (#2560) 无图帧=屏幕保持现状, 无新内容可欠
                    s_uplwStaticRun = 0;
                } else if (!fresh) {
                    s_uplwOwed = true;   // 回读弃帧: 场景可能已领先屏幕
                    s_uplwStaticRun = 0;
                } else if (s_uplwPrev) {
                    bool changed = memcmp(s_uplwBuf, s_uplwPrev,
                                          (size_t)w * h * 4) != 0;
                    if (changed) {
                        s_uplwStaticRun = 0;
                        double now = platformGetTime();
                        static double s_uplwLastT = 0.0;
                        if (s_uplwLastT > 0.0 && now - s_uplwLastT < 0.033) {
                            s_uplwOwed = true;   // 限频跳过: 欠一次上屏
                        } else {
                            s_uplwLastT = now;
                            doUplw = true;
                        }
                    } else {
                        s_uplwOwed = false;  // 内容==已上屏 → 屏幕已正确
                        // (#2678) 静态计数(封顶防溢出) — dx11ScreenStatic消费
                        if (s_uplwStaticRun < 1000) s_uplwStaticRun++;
                    }
                } else {
                    doUplw = true;  // 脏跟踪缓冲不可用 → 兜底逐帧上屏
                    s_uplwStaticRun = 0;
                }
                if (doUplw) {
                    presentFastUplw(s_uplwBuf);
                    s_uplwContentShown = true;   // (#2560) doUplw 仅含图帧可达(noImgFrame已拦)
                    // (#2642) 屏幕内容==s_uplwBuf → 镜像成立; 栏状态=本帧
                    // infoBarVisible(渲染与呈现同帧同线程, 状态一致) — 缩放
                    // 快照/拖动冻结源就绪判定(dx11UplwDragFreezeReady/eval)
                    // 据此保证"干净帧"才可作冻结源
                    s_uplwBufOnScreen = true;
                    s_uplwScreenHasBar = g_viewer.infoBarVisible;
                    // (#2354) 拖动延迟测量链③呈现完成(UPLW路径)
                    {
                        extern double g_dragPresentT;
                        extern double g_dragMouseT;
                        if (g_dragMouseT > 0.0)
                            g_dragPresentT = platformGetTime();
                    }
                    if (s_uplwPrev) {
                        memcpy(s_uplwPrev, s_uplwBuf, (size_t)w * h * 4);
                        s_uplwOwed = false;  // 真实上屏 → 清欠屏
                    }
                    // 注: 此处 memcpy 即镜像维护(与 uplwMirrorPresented 同义,
                    // 保留原样以就近清欠屏; ensure 已在 memcmp 前完成分配)
                }
            }
        }
        // (#2220) 快速路径也计帧率 — presented=本帧 UPLW 实际上屏
        // (#2354) swapchainPath=false: UPLW 真实执行率不钳制 (win10 基线)
        dx11CountFrameFps(doUplw, false);
        return;
    }

    // Present(0) 排队语义: flip 插入 GPU 队列尾, 帧保证提交, DWM 按合成
    // 节奏取帧; 队列满时阻塞 = GPU/DWM 反压。(#2100)
    // pmode2(无限制档): EMA 间隔门控(#2131/#2404) — Present 阻塞耗时学进
    // EMA 抬高间隔, 提交率对齐 GPU 吞吐; GPU 快时 EMA≈0 恒 2ms(~500fps)。
    const int s_pmode = presentModeCached();  // 动态跟随 fpsMode
    bool presented = false;
    if (g_dx11.swapChain) {
        if (s_pmode == 2) {
            // 仅渲染帧到达此处(dx11RenderDue==true 才渲染+Present);
            // 未渲染帧直接跳过(backbuffer 无新内容, Present 无意义)
            if (pkDueFlag()) {
                double _p0 = platformGetTime();
                // (#2727+#3118) 呈现绝不阻塞主循环: pmode2门控管线下恒
                // DO_NOT_WAIT 快速交回 — 实测 waitable 槽位信号与 Present(0,0)
                // 的runtime内部节流相互独立(slot空时 Present(0,0) 仍可阻塞
                // ~1个DWM retire周期 9-12ms, GPU管线深时把loop重新钳死在GPU
                // 节拍); DO_NOT_WAIT 失败=本帧不上屏, backbuffer 内容保留,
                // 下次成功呈现携带最新渲染(#2354"只使用最新帧"语义)。
                // 槽位探询保留为 retire 率诊断计数(env dx11.retireFps)。
                // 拖动首帧例外: RESTART 必须落地清队(DO_NOT_WAIT 会跳过),
                // 一次性阻塞换队列清空(交互延迟优先)。
                bool slotPath = pkLatencyHandle() &&
                                pkLatencySc() == g_dx11.swapChain;
                static bool s_lastSlotPath = true;
                if (slotPath != s_lastSlotPath) {
                    LOGI("[P9Diag] slotPath翻转 -> %d (handle=%p scMatch=%d)\n",
                             (int)slotPath, (void*)pkLatencyHandle(),
                             (int)(pkLatencySc() == g_dx11.swapChain));
                    s_lastSlotPath = slotPath;
                }
                (void)pkLatencySlotFree();   // retire 率诊断计数(信号消费无副作用)
                UINT pflags = (UINT)DXGI_PRESENT_DO_NOT_WAIT;
                if (s_dragRestart) {   // (#2354) 拖动首帧: 清空积压队列
                    pflags = 0u | DXGI_PRESENT_RESTART;
                    s_dragRestart = false;
                }
                HRESULT hr = g_dx11.swapChain->Present(syncInterval, pflags);
                double _pMs = platformGetTime() - _p0;
                if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
                    // 兜底路径(无句柄): 退避节流
                    if (!slotPath) {
                        pkBackoff() = (pkBackoff() > 0.0 ? pkBackoff() * 1.5 : 0.001);
                        if (pkBackoff() > 0.012) pkBackoff() = 0.012;
                    }
                    pkdiag::presentResult(_pMs, false, slotPath, hr);
                } else if (SUCCEEDED(hr)) {
                    pkLastOk() = platformGetTime();
                    pkBackoff() = 0.0;
                    // #2131: 成功 Present 耗时进 EMA (α=1/4 快收敛,
                    // 负反馈自平衡: 间隔↑→缓冲深→Present快→EMA↓→间隔↓)
                    pkPresEma() += 0.25 * (_pMs - pkPresEma());
                    if (pkPresEma() < 0.0) pkPresEma() = 0.0;
                    presented = true;
                    // (#2354) 拖动延迟测量链③呈现完成(swapchain路径)
                    if (presented) {
                        extern double g_dragPresentT;
                        extern double g_dragMouseT;
                        if (g_dragMouseT > 0.0)
                            g_dragPresentT = platformGetTime();
                    }
                    pkdiag::presentResult(_pMs, true, slotPath, S_OK);
                } else {
                    pkdiag::presentResult(_pMs, false, slotPath, hr);
                }
            }
        } else {
            // pmode0(垂直同步/自定义FPS上限档): 渲染帧(dx11RenderDue 放行即
            // pkDueFlag)才 Present — 未渲染帧跳过(重复提交同一帧=纯队列
            // 浪费); 垂直同步档的槽位额度已由 dx11RenderDue 探询消耗
            if (pkDueFlag()) {
                UINT pflags = 0;
                if (s_dragRestart) {   // (#2354) 拖动首帧: 清空积压队列
                    pflags |= DXGI_PRESENT_RESTART;
                    s_dragRestart = false;
                }
                double _p0 = platformGetTime();
                // (#3363根修) 遮挡自适应: 挂起态 Present(0) 立即交回(不再挂 DWM
                // 合成队列), 主循环由 dx11PresentStalled() 抬 30fps 地板
                int syncEff = (s_presentStallFrames > 0) ? 0 : syncInterval;
                g_dx11.swapChain->Present(syncEff, pflags);
                double _pMs = platformGetTime() - _p0;
                if (_pMs > 0.080) {   // 挂起帧(≥80ms = DWM 跳合成特征)
                    if (s_presentStallFrames < 2)
                        LOGI("[P9] Present挂起%.0fms → 遮挡自适应(Present(0)+30fps地板)\n",
                             _pMs * 1000.0);
                    s_presentStallFrames = 600;   // ~10s维持(@30fps), 恢复可见快速退避
                } else if (_pMs < 0.020 && s_presentStallFrames > 0) {
                    s_presentStallFrames--;   // 恢复可见: 逐步退回 vsync 节律
                }
                pkdiag::p0Result(_pMs);
                presented = true;
                // (#2703) 拖动延迟测量链③呈现完成(pmode0路径) — 旧版仅
                // pmode2 有打点, fpsMode=1(自定义上限, 用户最常用)恒走
                // 此分支 → drag.mouseToPresentMs 恒 0 (xin 4K 实测)。
                {
                    extern double g_dragPresentT;
                    extern double g_dragMouseT;
                    if (g_dragMouseT > 0.0)
                        g_dragPresentT = platformGetTime();
                }
            }
        }
    }
    // (#2220) 帧率统计已提取为 dx11CountFrameFps(两条呈现路径共用)
    // (#2727) 栅栏 End 已前移到 present 前(见函数头部) — 本处不再重复 End
    dx11CountFrameFps(presented);
}

double dx11GetPresentedFps() {
    return g_dx11.presentedFps;
}

// 观测三元组(#2354) — raw=窗口计数(=presentedFps本体), retire=帧退役
// 信号率, cap=输出刷新率; env 键消费(帧率口径交叉诊断)
double dx11PresentedFpsRaw() { return s_presentedFps; }
double dx11RetireFps() { return s_retireFps; }
double dx11RefreshCapHz() { return s_swapRefreshCap; }

double dx11GetLoopFps() {
    return g_dx11.loopFps;
}

// (#2316令3) 距最近一次帧计数的秒数 — >1s = 渲染循环静止,
// 此时 presentedFps/loopFps 为残留值 (静止冻结 bug 的消费端判据)
double dx11GetLastFrameAge() {
    if (s_lastCountT <= 0.0) return 1e9;
    return platformGetTime() - s_lastCountT;
}

void dx11WaitForVBlank() {
    if (!g_dx11.swapChain) return;
    IDXGIOutput* output = nullptr;
    HRESULT hr = g_dx11.swapChain->GetContainingOutput(&output);
    if (FAILED(hr) || !output) {
        IDXGIAdapter* adapter = nullptr;
        IDXGIDevice* dxgiDev = nullptr;
        if (SUCCEEDED(g_dx11.device->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgiDev)) && dxgiDev) {
            dxgiDev->GetParent(__uuidof(IDXGIAdapter), (void**)&adapter);
            dxgiDev->Release();
        }
        if (adapter) {
            adapter->EnumOutputs(0, &output);
            adapter->Release();
        }
    }
    if (output) {
        output->WaitForVBlank();
        output->Release();
    }
}

// 当前输出刷新率(Hz)。结果缓存 — 输出拓扑变化极少, 每帧查询 GetDesc 有成本
int dx11RefreshRateHz() {
    static int s_cached = -1;
    if (s_cached > 0) return s_cached;
    if (!g_dx11.swapChain) return 0;
    IDXGIOutput* output = nullptr;
    HRESULT hr = g_dx11.swapChain->GetContainingOutput(&output);
    if (FAILED(hr) || !output) {
        IDXGIAdapter* adapter = nullptr;
        IDXGIDevice* dxgiDev = nullptr;
        if (SUCCEEDED(g_dx11.device->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgiDev)) && dxgiDev) {
            dxgiDev->GetParent(__uuidof(IDXGIAdapter), (void**)&adapter);
            dxgiDev->Release();
        }
        if (adapter) {
            adapter->EnumOutputs(0, &output);
            adapter->Release();
        }
    }
    if (!output) return 0;
    DXGI_OUTPUT_DESC desc = {};
    int hz = 0;
    if (SUCCEEDED(output->GetDesc(&desc)) && desc.DesktopCoordinates.right > desc.DesktopCoordinates.left) {
        // DesktopCoordinates 宽即当前模式水平分辨率; 取 DisplayMode 匹配
        UINT w = (UINT)(desc.DesktopCoordinates.right - desc.DesktopCoordinates.left);
        UINT h = (UINT)(desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top);
        IDXGIOutput1* o1 = nullptr;
        if (SUCCEEDED(output->QueryInterface(__uuidof(IDXGIOutput1), (void**)&o1)) && o1) {
            // 先试 B8G8R8A8_UNORM (与交换链一致), 再 R8G8B8A8
            const DXGI_FORMAT fmts[2] = { DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM };
            for (int f = 0; f < 2 && hz == 0; f++) {
                UINT n = 0;
                if (SUCCEEDED(o1->GetDisplayModeList(fmts[f], 0, &n, nullptr)) && n > 0) {
                    std::vector<DXGI_MODE_DESC> modes(n);
                    if (SUCCEEDED(o1->GetDisplayModeList(fmts[f], 0, &n, modes.data()))) {
                        int best = 0;
                        for (const auto& m : modes) {
                            if (m.Width == w && m.Height == h && (int)m.RefreshRate.Numerator > best &&
                                m.RefreshRate.Denominator > 0) {
                                // 四舍五入: 整数除法截断会把 59.94Hz→59
                                best = (int)((double)m.RefreshRate.Numerator /
                                             m.RefreshRate.Denominator + 0.5);
                            }
                        }
                        hz = best;
                    }
                }
            }
            o1->Release();
        }
    }
    output->Release();
    if (hz > 0) s_cached = hz;
    return hz;
}

// 共用: 从staging纹理读取像素到buffer — GPU完成度经查询事件有界轮询
// (#2220 v2) 无显卡VM(WARP/Hyper-V)卡死复盘(两代dump取证):
//   ① 旧 Map(D3D11_MAP_READ,0) 在 WARP 内核楔死时无限等待 → 主线程永久冻结;
//     首版 DO_NOT_WAIT 方案失败 — WARP 运行时对 READ|DO_NOT_WAIT 恒返回
//     E_INVALIDARG(该旗标语义仅对 WRITE 类映射有效), 首版"永久回退旧Map"
//     兜底等于永久恢复无界等待, 复现同样卡死(s_mapNoDnw=1 实锤)。
//   ② v2 改用 D3D11_QUERY_EVENT: End 后 GetData 轮询(S_FALSE=GPU未完成,
//     非阻塞, 全驱动通用无旗标歧义), S_OK 后 Map(READ,0) 即时完成。
//     250ms 预算超时 = WARP 楔死 → 弃本帧回读(画面保持上一帧), 主循环
//     照常泵消息, 对 WARP 任何状态主线程都不冻结。
// 返回新鲜度: true=本次拷贝成功落盘 buffer; false=弃帧(buffer保留旧内容)
// (#2354) 回读弃帧累计(原子) — readbackFromStaging 栅栏超时计数, env
// dx11.readbackSkips 消费: 持续增长=GPU命令队列楔死(消息泵活着画面冻结)。
static std::atomic<unsigned> s_readbackSkips{0};
unsigned dx11GetReadbackSkips() {
    return s_readbackSkips.load(std::memory_order_relaxed);
}

// (#2354) 最近一次回读 GetData 错误码(0=从未出错; 1=S_FALSE纯超时;
// DX错误码=设备级异常) — env dx11.lastGetDataHr 消费
static std::atomic<long> s_lastGetDataHr{0};
long dx11GetLastGetDataHr() {
    return s_lastGetDataHr.load(std::memory_order_relaxed);
}

// (#2354) 设备移除原因实时查询(0=无设备; S_OK=活; 0x887A0005=REMOVED等)
// — env dx11.deviceRemovedReason 消费, 远程判读GUI死亡用
unsigned dx11DeviceRemovedReasonLive() {
    if (!g_dx11.device) return 0;
    return (unsigned)g_dx11.device->GetDeviceRemovedReason();
}

// (#2564) CPU half→float (16F staging 回读换算用; 位运算无SSE依赖)
static float f16ToF32(unsigned short h) {
    unsigned short sign = (h >> 15) & 0x1u;
    unsigned short exp  = (h >> 10) & 0x1Fu;
    unsigned short man  = h & 0x3FFu;
    unsigned f;
    if (exp == 0) {
        if (man == 0) { f = sign << 31; }               // ±0
        else {                                          // 次正规 → 规格化
            exp = 127 - 15 + 1;
            while ((man & 0x400u) == 0) { man <<= 1; exp--; }
            man &= 0x3FFu;
            f = (sign << 31) | (exp << 23) | (man << 13);
        }
    } else if (exp == 31) {                             // Inf/NaN
        f = (sign << 31) | (0xFFu << 23) | (man << 13);
    } else {
        f = (sign << 31) | ((exp - 15 + 127) << 23) | (man << 13);
    }
    float out;
    memcpy(&out, &f, 4);
    return out;
}

// (#2564) SMPTE ST 2084 (PQ) 逆变换: PQ码值[0,1] → 线性(nit/10000)
static float pqDecode01(float v) {
    const float m1 = 2610.0f / 16384.0f;
    const float m2inv = 1.0f / (2523.0f / 4096.0f * 128.0f);
    const float c1 = 3424.0f / 4096.0f;
    const float c2 = 2413.0f / 4096.0f * 32.0f;
    const float c3 = 2392.0f / 4096.0f * 32.0f;
    if (v <= 0.0f) return 0.0f;
    float x = powf(v, m2inv);
    float num = (x > c1) ? (x - c1) : 0.0f;
    float den = c2 - c3 * x;
    if (den <= 0.0f) return 1.0f;
    return powf(num / den, 1.0f / m1);
}

static inline unsigned char toByte255(float v) {
    if (v <= 0.0f) return 0;
    if (v >= 1.0f) return 255;
    return (unsigned char)(v * 255.0f + 0.5f);
}

// (#2571) HDR 时 sceneTex=线性光(exposure 已施加, 可>1) — 回读字节消费方
// (截图/录制/debug_server/粒子暗部) 全按 LDR 显示域语义标定, 故施加与
// composite_exit_ps.hlsl HDR 前半段逐项一致的显示变换: ACES(Narkowicz,
// 常数与 sky_common.hlsl skAces 同源) → pow(1/2.2)。不含 UI over。
static inline float hdrLinToDisp01(float v) {
    if (v <= 0.0f) return 0.0f;
    float t = (v * (2.51f * v + 0.03f)) / (v * (2.43f * v + 0.59f) + 0.14f);
    if (t <= 0.0f) return 0.0f;
    if (t >= 1.0f) return 1.0f;
    return powf(t, 1.0f / 2.2f);
}

// staging → buffer 换算 (格式感知) — #2564 公共接口(debug_server快照共用):
//   B8G8R8A8        = memcpy (LDR 现行为, 字节序不变)
//   R16G16B16A16    = half→float→255 (sceneTex 16F 显示空间语义, UPLW/截图)
//   R10G10B10A2     = 10bit 解包 + PQ逆 → ÷paper 复原线性显示光 →
//                     2020→709(BT.2087, 与 sky_common.hlsl sk2020to709 同
//                     常数) → pow(1/2.2) sRGB 编码 (HDR 后备缓冲回读:
//                     录屏/截图消费 sRGB 域字节; 与编码端出口 blit 互逆)
bool dx11MapStagingToBgra(ID3D11Texture2D* staging, D3D11_MAPPED_SUBRESOURCE& mapped,
                          uint8_t* buffer, int w, int h) {
    D3D11_TEXTURE2D_DESC sd = {};
    staging->GetDesc(&sd);
    const int rowBytes = w * 4;
    if (sd.Format == DXGI_FORMAT_B8G8R8A8_UNORM) {
        for (int y = 0; y < h; y++)
            memcpy(buffer + y * rowBytes,
                   (uint8_t*)mapped.pData + y * mapped.RowPitch, rowBytes);
        return true;
    }
    if (sd.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
        // (#2571) LDR: sceneTex=显示空间, half→255 直转(原行为逐字节不变);
        // HDR: 线性光→ACES→pow(1/2.2) 显示域 — 修复 HDR 下截图/录制/粒子
        // 暗部源高亮钳 255 过曝 (alpha 不参与显示变换, 直转)
        const bool hdrLin = dx11HdrOut();
        for (int y = 0; y < h; y++) {
            const unsigned short* src = (const unsigned short*)
                ((const uint8_t*)mapped.pData + (size_t)y * mapped.RowPitch);
            uint8_t* dst = buffer + y * rowBytes;
            for (int x = 0; x < w; x++) {
                const unsigned short* p = src + x * 4;
                dst[x * 4 + 0] = toByte255(hdrLin ? hdrLinToDisp01(f16ToF32(p[2])) : f16ToF32(p[2]));   // B
                dst[x * 4 + 1] = toByte255(hdrLin ? hdrLinToDisp01(f16ToF32(p[1])) : f16ToF32(p[1]));   // G
                dst[x * 4 + 2] = toByte255(hdrLin ? hdrLinToDisp01(f16ToF32(p[0])) : f16ToF32(p[0]));   // R
                dst[x * 4 + 3] = toByte255(f16ToF32(p[3]));   // A
            }
        }
        return true;
    }
    if (sd.Format == DXGI_FORMAT_R10G10B10A2_UNORM) {
        // PQ⁻¹ → Y = lin2020×paper (编码端 composite_exit_ps.hlsl 出口
        // ×kPaperWhiteNits/10000); ÷paper 复原线性显示光 (1.0=参考白)
        const float paper = kPaperWhiteNits / 10000.0f;
        for (int y = 0; y < h; y++) {
            const uint32_t* src = (const uint32_t*)
                ((const uint8_t*)mapped.pData + (size_t)y * mapped.RowPitch);
            uint8_t* dst = buffer + y * rowBytes;
            for (int x = 0; x < w; x++) {
                uint32_t v = src[x];
                float vR = pqDecode01((float)((v >> 0) & 0x3FFu) / 1023.0f)
                           / paper;
                float vG = pqDecode01((float)((v >> 10) & 0x3FFu) / 1023.0f)
                           / paper;
                float vB = pqDecode01((float)((v >> 20) & 0x3FFu) / 1023.0f)
                           / paper;
                // 2020 → 709 (BT.2087 官方逆表, 与 sky_common.hlsl
                // sk2020to709 常数严格一致 — #2564 单一事实源)
                float r = 1.6605f * vR - 0.5876f * vG - 0.0728f * vB;
                float g = -0.1246f * vR + 1.1329f * vG - 0.0083f * vB;
                float b = -0.0182f * vR - 0.1006f * vG + 1.1187f * vB;
                float a = (float)((v >> 30) & 0x3u) / 3.0f;
                // 线性709 → pow(1/2.2) sRGB 编码 (与 LDR 显示域约定一致)
                dst[x * 4 + 0] = toByte255(powf(b > 0.0f ? b : 0.0f, 1.0f / 2.2f));
                dst[x * 4 + 1] = toByte255(powf(g > 0.0f ? g : 0.0f, 1.0f / 2.2f));
                dst[x * 4 + 2] = toByte255(powf(r > 0.0f ? r : 0.0f, 1.0f / 2.2f));
                dst[x * 4 + 3] = toByte255(a);
            }
        }
        return true;
    }
    return false;
}

static bool readbackFromStaging(ID3D11Texture2D* staging, uint8_t* buffer, int w, int h) {
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    // (#2354) 进程级缓存按设备代数键控: 设备重建后旧query属死设备,
    // 在新context上GetData=瞬间INVALID_CALL/DEVICE_REMOVED恒失败
    static ID3D11Query* s_fence = nullptr;   // 查询事件(尺寸无关, 进程级缓存)
    static ID3D11Device* s_fenceDev = nullptr;
    if (s_fence && s_fenceDev != g_dx11.device) {
        s_fence->Release();
        s_fence = nullptr;
        LOGW("[DX11] readback fence属旧设备, 按设备代数重建\n");
    }
    if (!s_fence) {
        D3D11_QUERY_DESC qd = {};
        qd.Query = D3D11_QUERY_EVENT;
        g_dx11.device->CreateQuery(&qd, &s_fence);
        s_fenceDev = g_dx11.device;
    }
    bool gpuDone = false;
    if (s_fence) {
        // End 栅栏含调用方已入队的 CopyResource — GetData 轮询其完成
        g_dx11.context->End(s_fence);
        const ULONGLONG t0 = GetTickCount64();
        for (;;) {
            HRESULT gh = g_dx11.context->GetData(s_fence, nullptr, 0, 0);
            if (gh == S_OK) { gpuDone = true; break; }
            if (gh != S_FALSE) {   // 设备移除等异常 → 弃帧(记录实码)
                s_lastGetDataHr.store((long)gh, std::memory_order_relaxed);
                break;
            }
            if (GetTickCount64() - t0 >= 250) {   // WARP楔死超时 → 弃帧
                s_lastGetDataHr.store((long)gh, std::memory_order_relaxed);
                break;
            }
            Sleep(1);
        }
    }
    if (!gpuDone) {
        // 弃帧: 画面保持上一帧, 主循环继续(消息泵不失响应)
        static unsigned s_readSkip = 0;
        ++s_readSkip;
        s_readbackSkips.store(s_readSkip, std::memory_order_relaxed);  // (#2354) env诊断
        if (s_readSkip == 1 || (s_readSkip % 600) == 0) {
            // (#2354) 取证级日志: GetData实码+设备移除原因+内存水位 —
            // 区分[设备移除/内核commit耗尽/纯WARP楔死]三态
            HRESULT removed =
                g_dx11.device ? g_dx11.device->GetDeviceRemovedReason() : E_FAIL;
            PROCESS_MEMORY_COUNTERS pmc = {};
            BOOL havePmc = GetProcessMemoryInfo(GetCurrentProcess(),
                                                &pmc, sizeof(pmc));
            MEMORYSTATUSEX ms = {};
            ms.dwLength = sizeof(ms);
            GlobalMemoryStatusEx(&ms);
            LOGW("[DX11] readback弃帧 (已跳过%u帧) GetData hr=0x%08lX "
                     "设备移除原因=0x%08lX ws=%luMB commit=%luMB "
                     "availPageFile=%lluMB availPhys=%lluMB\n",
                     s_readSkip,
                     (unsigned long)s_lastGetDataHr.load(
                         std::memory_order_relaxed),
                     (unsigned long)removed,
                     havePmc ? (unsigned long)(pmc.WorkingSetSize >> 20) : 0ul,
                     havePmc ? (unsigned long)(pmc.PagefileUsage >> 20) : 0ul,
                     (unsigned long long)(ms.ullAvailPageFile >> 20),
                     (unsigned long long)(ms.ullAvailPhys >> 20));
        }
        return false;
    }
    if (SUCCEEDED(g_dx11.context->Map(staging, 0, D3D11_MAP_READ, 0, &mapped))) {
        bool ok = dx11MapStagingToBgra(staging, mapped, buffer, w, h);
        g_dx11.context->Unmap(staging, 0);
        return ok;
    }
    return false;
}

// 共用: 创建staging纹理 (#2564: 格式参数化 — 须与 CopyResource 源同格式)
static ID3D11Texture2D* createStaging(int w, int h,
                                      DXGI_FORMAT fmt = DXGI_FORMAT_B8G8R8A8_UNORM) {
    D3D11_TEXTURE2D_DESC sd = {};
    sd.Width = w; sd.Height = h;
    sd.MipLevels = 1; sd.ArraySize = 1;
    sd.Format = fmt;
    sd.SampleDesc.Count = 1;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* staging = nullptr;
    g_dx11.device->CreateTexture2D(&sd, nullptr, &staging);
    return staging;
}

void dx11Readback(uint8_t* buffer, int w, int h) {  // 旧签名包装(新鲜度走 dx11ReadbackFresh)
    (void)dx11ReadbackFresh(buffer, w, h);
}


bool dx11ReadbackFresh(uint8_t* buffer, int w, int h) {
    if (!buffer || !g_dx11.context) return false;

    // 解绑RTV (CopyResource 要求源不被绑定为 RTV)
    ID3D11RenderTargetView* nullRtv = nullptr;
    g_dx11.context->OMSetRenderTargets(1, &nullRtv, nullptr);

    // #9656: 离屏 sceneTex 直拷 (当前帧内容); 无离屏时回退 backbuffer
    // (#2550) 回读源=本帧实际渲染目标: #2316 直渲(s_directBB)帧内容直绘
    // backbuffer, 恒读 sceneTex 拿 stale 旧帧(DComp机 fx=无 直渲组合下
    // 录屏/回读黑帧)。直渲帧场景与UI同在backbuffer, "仅渲染FB"语义在
    // 直渲下退化为含UI(新鲜性优先); UPLW 路径已禁直渲(dx11UseDirectBackbuf),
    // 恒 sceneTex 不受影响。
    ID3D11Texture2D* src = nullptr;
    ID3D11Texture2D* backBuf = nullptr;
    if (s_directBB && g_dx11.swapChain) {
        g_dx11.swapChain->GetBuffer(0, IID_ID3D11Texture2D_, (void**)&backBuf);
        if (backBuf) src = backBuf;
    }
    if (!src) src = g_dx11.sceneTex;
    if (!src) {
        if (!g_dx11.swapChain) return false;
        g_dx11.swapChain->GetBuffer(0, IID_ID3D11Texture2D_, (void**)&backBuf);
        src = backBuf;
        if (!src) return false;
    }

    // (#2220) staging 缓存(按尺寸/格式重建) — 旧版每帧 CreateTexture2D 新建
    // 8MB 级 staging再Release, 在 WARP/Hyper-V 上引发内核分配churn(实测
    // working set 1分钟 305→804MB + 内核态烧1核), 是无显卡VM渲染楔死的触发器。
    // (dx11CaptureBackground 同款缓存模式)
    // (#2354) 同步按设备代数键控 — 设备重建后旧staging属死设备
    // (#2564) 格式跟源: sceneTex=16F → staging 16F (16F→8bit 跨格式
    // CopyResource 非法); 换算在 mapStagingToBgra (half→BGRA)
    static ID3D11Texture2D* s_staging = nullptr;
    static int s_stgW = 0, s_stgH = 0;
    static DXGI_FORMAT s_stgFmt = DXGI_FORMAT_B8G8R8A8_UNORM;
    static ID3D11Device* s_stgDev = nullptr;
    D3D11_TEXTURE2D_DESC srcDesc = {};
    src->GetDesc(&srcDesc);
    if (s_staging && s_stgDev != g_dx11.device) {
        SAFE_RELEASE(s_staging);
        s_stgDev = nullptr;
    }
    if (s_stgW != w || s_stgH != h || s_stgFmt != srcDesc.Format) {
        SAFE_RELEASE(s_staging);
        s_staging = createStaging(w, h, srcDesc.Format);
        s_stgW = w; s_stgH = h;
        s_stgFmt = srcDesc.Format;
        s_stgDev = g_dx11.device;
    }
    bool fresh = false;
    if (s_staging) {
        g_dx11.context->CopyResource(s_staging, src);
        fresh = readbackFromStaging(s_staging, buffer, w, h);
    }
    if (backBuf) backBuf->Release();
    // 恢复离屏 RT 绑定 (#2316: 直渲时为后备缓冲视图)
    {
        ID3D11RenderTargetView* cur = dx11FrameRTV();
        if (cur)
            g_dx11.context->OMSetRenderTargets(1, &cur, nullptr);
    }
    return fresh;
}

// ── #13708-2 异步回读两阶段 (风主令: 缩略图更新完全异步):
//   主线程 Begin = CopyResource(µs级) 返回 staging(已AddRef);
//   主线程 TryFinish = 非阻塞 Map(DO_NOT_WAIT): GPU 未完成返回 false
//   (调用方下帧再试, 零等待), 完成则拷出+换算+Release+true。
//   GPU 深队列等待被摊到逐帧轮询 — 主线程永不阻塞 (#13708-2 卡死根修)。
//   缩放/编码/落盘/Shell失效等 CPU 重活由调用方转 worker 线程 ──
ID3D11Texture2D* dx11BeginReadbackAsync(int* outW, int* outH) {
    if (!g_dx11.context || !outW || !outH) return nullptr;
    // 源选择同 dx11ReadbackFresh (sceneTex 优先; 直渲帧 backbuffer)
    ID3D11Texture2D* src = nullptr;
    ID3D11Texture2D* backBuf = nullptr;
    if (s_directBB && g_dx11.swapChain) {
        g_dx11.swapChain->GetBuffer(0, IID_ID3D11Texture2D_, (void**)&backBuf);
        if (backBuf) src = backBuf;
    }
    if (!src) src = g_dx11.sceneTex;
    if (!src) {
        if (!g_dx11.swapChain) return nullptr;
        g_dx11.swapChain->GetBuffer(0, IID_ID3D11Texture2D_, (void**)&backBuf);
        src = backBuf;
        if (!src) return nullptr;
    }
    D3D11_TEXTURE2D_DESC srcDesc = {};
    src->GetDesc(&srcDesc);
    static ID3D11Texture2D* s_aStg = nullptr;
    static int s_aW = 0, s_aH = 0;
    static DXGI_FORMAT s_aFmt = DXGI_FORMAT_B8G8R8A8_UNORM;
    static ID3D11Device* s_aDev = nullptr;
    if (s_aStg && s_aDev != g_dx11.device) {
        SAFE_RELEASE(s_aStg);
        s_aDev = nullptr;
    }
    if (s_aW != (int)srcDesc.Width || s_aH != (int)srcDesc.Height ||
        s_aFmt != srcDesc.Format) {
        SAFE_RELEASE(s_aStg);
        s_aStg = createStaging((int)srcDesc.Width, (int)srcDesc.Height,
                               srcDesc.Format);
        s_aW = (int)srcDesc.Width; s_aH = (int)srcDesc.Height;
        s_aFmt = srcDesc.Format; s_aDev = g_dx11.device;
    }
    if (!s_aStg) {
        if (backBuf) backBuf->Release();
        return nullptr;
    }
    ID3D11RenderTargetView* nullRtv = nullptr;
    g_dx11.context->OMSetRenderTargets(1, &nullRtv, nullptr);
    g_dx11.context->CopyResource(s_aStg, src);
    {
        ID3D11RenderTargetView* cur = dx11FrameRTV();
        if (cur)
            g_dx11.context->OMSetRenderTargets(1, &cur, nullptr);
    }
    // (#2797) 立即提交命令到 GPU: Map(DO_NOT_WAIT) 不隐式 flush, Present 也
    // 不保证; 命令滞留 CPU 队列时 Map 永远 WAS_STILL_DRAWING → 采集超时
    // 删缓存不重建。Flush µs 级, 一次。
    g_dx11.context->Flush();
    if (backBuf) backBuf->Release();
    *outW = (int)srcDesc.Width;
    *outH = (int)srcDesc.Height;
    s_aStg->AddRef();   // worker 持有 (设备经纹理引用共存亡)
    return s_aStg;
}

bool dx11TryFinishReadbackAsync(ID3D11Texture2D* stg, uint8_t* bgraOut,
                                int w, int h) {
    if (!stg || !bgraOut) return false;
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    // 非阻塞: GPU 拷贝未完成 → WAS_STILL_DRAWING → false (调用方下帧再试)
    HRESULT hr = g_dx11.context->Map(stg, 0, D3D11_MAP_READ,
                                     D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
    if (FAILED(hr)) return false;    // 含 WAS_STILL_DRAWING / 设备异常
    bool ok = dx11MapStagingToBgra(stg, mapped, bgraOut, w, h);
    g_dx11.context->Unmap(stg, 0);
    stg->Release();
    return ok;
}

// #2304: 录制"含UI"回读 — 读 UI 实际落在哪个 RT 就读哪个(实 GPU=后备缓冲,
// WARP=sceneTex), 不假设平台分支。须在 ImGui RenderDrawData 之后、Present
// 之前调用(主循环完整帧时点); w/h 须等于源纹理尺寸(=当前 FB 尺寸)。
bool dx11ReadbackUI(uint8_t* buffer, int w, int h) {
    if (!buffer || !g_dx11.context) return false;

    ID3D11RenderTargetView* cur = nullptr;
    g_dx11.context->OMGetRenderTargets(1, &cur, nullptr);
    ID3D11Texture2D* src = nullptr;
    if (cur) cur->GetResource((ID3D11Resource**)&src);
    if (!src) {
        if (cur) cur->Release();
        return false;
    }
    D3D11_TEXTURE2D_DESC sd = {};
    src->GetDesc(&sd);
    if ((int)sd.Width != w || (int)sd.Height != h) {
        src->Release();
        if (cur) cur->Release();
        return false;  // 尺寸契约: 传源纹理实际尺寸
    }

    // staging 独立缓存(勿与 dx11ReadbackFresh 共用, 两者尺寸会互踢重建)
    // (#2354) 同步按设备代数键控 (#2564) 格式跟源(sd.Format)
    static ID3D11Texture2D* s_staging = nullptr;
    static int s_stgW = 0, s_stgH = 0;
    static DXGI_FORMAT s_stgFmt = DXGI_FORMAT_B8G8R8A8_UNORM;
    static ID3D11Device* s_stgDev = nullptr;
    if (s_staging && s_stgDev != g_dx11.device) {
        SAFE_RELEASE(s_staging);
        s_stgDev = nullptr;
    }
    if (s_stgW != w || s_stgH != h || s_stgFmt != sd.Format) {
        SAFE_RELEASE(s_staging);
        s_staging = createStaging(w, h, sd.Format);
        s_stgW = w; s_stgH = h;
        s_stgFmt = sd.Format;
        s_stgDev = g_dx11.device;
    }
    bool ok = false;
    if (s_staging) {
        ID3D11RenderTargetView* nullRtv = nullptr;
        g_dx11.context->OMSetRenderTargets(1, &nullRtv, nullptr);
        g_dx11.context->CopyResource(s_staging, src);
        ok = readbackFromStaging(s_staging, buffer, w, h);
        if (cur) g_dx11.context->OMSetRenderTargets(1, &cur, nullptr);
    }
    src->Release();
    if (cur) cur->Release();
    return ok;
}

// 从MSAA RT直接捕获背景, 不修改backbuffer (用于碰撞检测)
// 使用缓存纹理避免每帧分配, 低频更新避免GPU stall
void dx11CaptureBackground(uint8_t* buffer, int w, int h) {
    if (!buffer || !g_dx11.device) return;

    // (#2564) 缓存纹理 (尺寸/格式变化时重建; #2354 按设备代数键控)
    // resolveTex 格式跟源 (sceneTex=16F / backbuffer 8/10bit) — 跨格式
    // CopyResource 非法; mapStagingToBgra 按格式换算输出 sRGB 域字节
    static ID3D11Texture2D* s_resolveTex = nullptr;
    static ID3D11Texture2D* s_stagingTex = nullptr;
    static int s_texW = 0, s_texH = 0;
    static DXGI_FORMAT s_texFmt = DXGI_FORMAT_B8G8R8A8_UNORM;
    static ID3D11Device* s_capDev = nullptr;

    DXGI_FORMAT srcFmt = DXGI_FORMAT_B8G8R8A8_UNORM;
    if (g_dx11.sceneTex) {
        D3D11_TEXTURE2D_DESC d = {};
        g_dx11.sceneTex->GetDesc(&d);
        srcFmt = d.Format;
    } else if (g_dx11.swapChain) {
        ID3D11Texture2D* bb = nullptr;
        if (SUCCEEDED(g_dx11.swapChain->GetBuffer(
                0, IID_ID3D11Texture2D_, (void**)&bb)) && bb) {
            D3D11_TEXTURE2D_DESC d = {};
            bb->GetDesc(&d);
            srcFmt = d.Format;
            bb->Release();
        }
    }
    if ((s_resolveTex || s_stagingTex) && s_capDev != g_dx11.device) {
        SAFE_RELEASE(s_resolveTex);
        SAFE_RELEASE(s_stagingTex);
        s_capDev = nullptr;
    }
    if (s_texW != w || s_texH != h || s_texFmt != srcFmt) {
        SAFE_RELEASE(s_resolveTex);
        SAFE_RELEASE(s_stagingTex);
        s_texW = w; s_texH = h; s_texFmt = srcFmt;

        D3D11_TEXTURE2D_DESC rd = {};
        rd.Width = w; rd.Height = h;
        rd.MipLevels = 1; rd.ArraySize = 1;
        rd.Format = srcFmt;
        rd.SampleDesc.Count = 1;
        rd.Usage = D3D11_USAGE_DEFAULT;
        g_dx11.device->CreateTexture2D(&rd, nullptr, &s_resolveTex);

        rd.Usage = D3D11_USAGE_STAGING;
        rd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        g_dx11.device->CreateTexture2D(&rd, nullptr, &s_stagingTex);
        s_capDev = g_dx11.device;
    }
    if (!s_resolveTex || !s_stagingTex) return;

    // 解绑RTV (CopyResource 要求源不被绑定为RTV)
    ID3D11RenderTargetView* nullRtv = nullptr;
    g_dx11.context->OMSetRenderTargets(1, &nullRtv, nullptr);

    // #9656: 离屏 sceneTex 直拷 (不碰backbuffer); 无离屏回退 backbuffer
    if (g_dx11.sceneTex) {
        g_dx11.context->CopyResource(s_resolveTex, g_dx11.sceneTex);
    } else {
        ID3D11Texture2D* backBuf = nullptr;
        g_dx11.swapChain->GetBuffer(0, IID_ID3D11Texture2D_, (void**)&backBuf);
        if (backBuf) {
            g_dx11.context->CopyResource(s_resolveTex, backBuf);
            backBuf->Release();
        }
    }

    // 复制到staging并读取
    g_dx11.context->CopyResource(s_stagingTex, s_resolveTex);
    readbackFromStaging(s_stagingTex, buffer, w, h);
    // 恢复离屏 RT 绑定 (#2316: 直渲时为后备缓冲视图)
    {
        ID3D11RenderTargetView* cur = dx11FrameRTV();
        if (cur)
            g_dx11.context->OMSetRenderTargets(1, &cur, nullptr);
    }
}

// ============================================================================
// Shader Cache: 磁盘缓存编译后的 shader DXBC，避免每次启动重复 D3DCompile
// 查找顺序: 显式写入目录 → exe旁 .cache\shader_cache
// 文件名: {hash}_{target}.bin  hash = FNV-1a(source + entry + target)
// ============================================================================
#include <shlobj.h>
#include <windows.h>

static std::string s_shaderCacheWriteDir; // 非空 = 强制写入此目录

static bool ensureDirExists(const std::string& dir) {
    if (dir.empty()) return false;
    // 递归创建 (支持 .cache\shader_cache 多级) + Unicode路径支持
    auto mkdirWide = [](const std::string& path) {
        int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
        if (wlen <= 0) return (DWORD)INVALID_FILE_ATTRIBUTES;
        std::wstring wpath(wlen, 0);
        MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wlen);
        CreateDirectoryW(wpath.c_str(), nullptr);
        return GetFileAttributesW(wpath.c_str());
    };
    std::string accum;
    if (dir.size() >= 2 && dir[1] == ':') {
        accum = dir.substr(0, 3); // "X:\"
    } else if (dir.size() >= 2 && (dir[0] == '\\' || dir[0] == '/') && dir[1] == '\\') {
        // UNC path: \\server\share\...
        size_t pos = 0;
        int slashes = 0;
        for (size_t k = 0; k < dir.size(); k++) {
            if (dir[k] == '\\' || dir[k] == '/') { slashes++; if (slashes == 4) { pos = k; break; } }
        }
        accum = dir.substr(0, pos);
    } else {
        accum = ".";
    }
    // 逐级创建子目录
    size_t start = accum.size();
    while (start < dir.size()) {
        size_t pos = dir.find_first_of("\\/", start);
        if (pos == std::string::npos) pos = dir.size();
        if (pos > start) {
            accum = dir.substr(0, pos);
            mkdirWide(accum);
        }
        start = pos + 1;
    }
    DWORD attr = mkdirWide(dir);
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY);
}

static bool getBundledCacheDir(std::string& outDir) {
    std::string d = fccCacheDir();
    if (d.empty()) return false;
    for (char& c : d)
        if (c == '/') c = '\\';
    outDir = d + "\\shader_cache";
    return true;
}

bool dx11EnsureShaderCompiler() {
    loadDLLs();
    return s_pD3DCompile != nullptr;
}

void dx11SetShaderCacheWriteDir(const char* dir) {
    s_shaderCacheWriteDir = dir ? dir : "";
    if (!s_shaderCacheWriteDir.empty())
        ensureDirExists(s_shaderCacheWriteDir);
}

bool dx11GetBundledShaderCacheDir(char* out, size_t outSz) {
    if (!out || outSz == 0) return false;
    std::string dir;
    if (!getBundledCacheDir(dir)) return false;
    if (dir.size() + 1 > outSz) return false;
    memcpy(out, dir.c_str(), dir.size() + 1);
    return true;
}

static void collectSearchDirs(std::vector<std::string>& dirs) {
    dirs.clear();
    auto addUnique = [&](const std::string& d) {
        if (d.empty()) return;
        for (const auto& e : dirs) if (e == d) return;
        dirs.push_back(d);
    };
    if (!s_shaderCacheWriteDir.empty())
        addUnique(s_shaderCacheWriteDir);
    std::string bundled;
    if (getBundledCacheDir(bundled)) addUnique(bundled);
    // (#2424) 额外搜索目录(环境变量 FCC_SHADER_CACHE_EXTRA_SEARCH, 一次性
    // getenv): 安装器把安装程序 GUI 会话(特效运行)的临时缓存目录传给 gen
    // 子进程 — 会话期间已编条目直接 HIT, 消除"会话编一遍、gen 再编一遍"
    // 的重复编译。未设置=零行为变化。
    static const char* s_extra = fcc::envGet("FCC_SHADER_CACHE_EXTRA_SEARCH");
    if (s_extra && s_extra[0]) addUnique(s_extra);
}

static void collectWriteDirs(std::vector<std::string>& dirs) {
    dirs.clear();
    if (!s_shaderCacheWriteDir.empty()) {
        if (ensureDirExists(s_shaderCacheWriteDir))
            dirs.push_back(s_shaderCacheWriteDir);
        return;
    }
    // 默认写入 exe 旁 .cache\shader_cache
    // Program Files 下可能失败（只读），此时 cache 仅内存生效
    std::string bundled;
    if (getBundledCacheDir(bundled) && ensureDirExists(bundled))
        dirs.push_back(bundled);
}

// (#11678) 缓存键计算 — FNV-1a(source + entry + target [+ flags文本]
// [+ 宏对])。从 dx11CompileShaderEx 原位抽取: 编译出口与 peek 探测必须
// 严格同源, 两处各写一份必漂移(漂移=变体回退全部失效)。
static uint64_t shaderCacheHashOf(const char* src, const char* entry,
                                  const char* target, UINT flags,
                                  const Dx11ShMacro* macros, size_t nMacros) {
    size_t srcLen = strlen(src);
    uint64_t h = 0xcbf29ce484222325ULL;
    for (size_t i = 0; i < srcLen; i++) { h ^= (uint8_t)src[i]; h *= 0x100000001b3ULL; }
    for (const char* p = entry; *p; p++) { h ^= (uint8_t)*p; h *= 0x100000001b3ULL; }
    for (const char* p = target; *p; p++) { h ^= (uint8_t)*p; h *= 0x100000001b3ULL; }
    if (flags) {
        char fb[16];
        snprintf(fb, sizeof(fb), "|f%08x", flags);
        for (const char* p = fb; *p; p++) { h ^= (uint8_t)*p; h *= 0x100000001b3ULL; }
    }
    for (size_t i = 0; i < nMacros && macros; i++) {
        for (const char* p = macros[i].name.c_str(); *p; p++) { h ^= (uint8_t)*p; h *= 0x100000001b3ULL; }
        h ^= (uint8_t)'='; h *= 0x100000001b3ULL;
        for (const char* p = macros[i].def.c_str(); *p; p++) { h ^= (uint8_t)*p; h *= 0x100000001b3ULL; }
        h ^= (uint8_t)';'; h *= 0x100000001b3ULL;
    }
    return h;
}

// (#11678) 缓存路径(与装载/落盘同格式) — peek 与诊断共用
static void shaderCachePathOf(char* out, size_t outSz, const std::string& dir,
                              uint64_t h, const char* target) {
    snprintf(out, outSz, "%s\\%016llx_%s.bin", dir.c_str(),
             (unsigned long long)h, target);
}

bool dx11ShaderCachePeek(const char* src, const char* entry, const char* target,
                         UINT flags, const Dx11ShMacro* macros, size_t nMacros) {
    if (!src || !src[0] || !entry || !entry[0] || !target || !target[0])
        return false;
    uint64_t h = shaderCacheHashOf(src, entry, target, flags, macros, nMacros);
    std::vector<std::string> dirs;
    collectSearchDirs(dirs);
    for (const auto& cacheDir : dirs) {
        char cachePath[MAX_PATH];
        shaderCachePathOf(cachePath, sizeof(cachePath), cacheDir, h, target);
        wchar_t wPath[MAX_PATH];
        if (MultiByteToWideChar(CP_UTF8, 0, cachePath, -1, wPath, MAX_PATH) > 0 &&
            GetFileAttributesW(wPath) != INVALID_FILE_ATTRIBUTES)
            return true;
    }
    return false;
}

// (#2235) gen 自校验登记: gen 批处理模式每次落盘的目标路径全量登记,
// 进程出口逐条核对存在性 — 捕获"日志显示编完但文件缺失"的半热缓存
// (并发安装 remove_all 清目录 / fopen_s 静默写失败, 实测03:49安装: gen
// 打到 particle_hlsl 15/38 中断, 6 条有进度无文件)。运行期实例同样登记
// 但只在 gen 出口核对, 常规成本=每编译一次 set 插入。
static std::mutex s_cachePathsMtx;
static std::set<std::string> s_cachePathsWritten;

int dx11VerifyCacheFiles() {
    std::lock_guard<std::mutex> lk(s_cachePathsMtx);
    int missing = 0;
    for (const auto& p : s_cachePathsWritten) {
        FILE* fp = nullptr;
        if (fopen_s(&fp, p.c_str(), "rb") != 0) {
            ++missing;
            LOGD("[DX11] gen自校验: 缓存文件缺失 %s\n", p.c_str());
            continue;
        }
        fclose(fp);
    }
    return missing;
}

void dx11WriteCacheManifest() {
    // (#11678) gen_keys.txt: 本次进程全部落盘条目文件名清单, 原子写
    // (tmp+Move, 与 .bin 落盘同协议)。安装器 GC 据此判定"旧版本陈旧键"
    // (=在上次清单且不在本次清单) — 运行期编译的激活集变体键不在任何
    // 清单, 永不被 GC 误删(旧版按 mtime 整删=重装后首跑又冷编译)。
    if (s_shaderCacheWriteDir.empty()) return;   // 运行期(默认目录)无清单语义
    std::vector<std::string> names;
    {
        std::lock_guard<std::mutex> lk(s_cachePathsMtx);
        names.reserve(s_cachePathsWritten.size());
        for (const auto& p : s_cachePathsWritten) {
            size_t sl = p.find_last_of('\\');
            if (sl == std::string::npos) sl = p.find_last_of('/');
            names.push_back(sl == std::string::npos ? p : p.substr(sl + 1));
        }
    }
    if (!ensureDirExists(s_shaderCacheWriteDir)) return;
    char path[MAX_PATH], tmp[MAX_PATH + 24];
    snprintf(path, sizeof(path), "%s\\gen_keys.txt", s_shaderCacheWriteDir.c_str());
    snprintf(tmp, sizeof(tmp), "%s.%04lx.tmp", path,
             (unsigned long)(GetCurrentProcessId() & 0xffff));
    FILE* f = nullptr;
    if (fopen_s(&f, tmp, "wb") != 0 || !f) return;
    for (const auto& n : names) fprintf(f, "%s\n", n.c_str());
    fclose(f);
    wchar_t wSrc[MAX_PATH + 24], wDst[MAX_PATH];
    if (MultiByteToWideChar(CP_UTF8, 0, tmp, -1, wSrc, MAX_PATH + 24) > 0 &&
        MultiByteToWideChar(CP_UTF8, 0, path, -1, wDst, MAX_PATH) > 0) {
        if (!MoveFileExW(wSrc, wDst, MOVEFILE_REPLACE_EXISTING)) DeleteFileW(wSrc);
    } else {
        DeleteFileA(tmp);
    }
    LOGD("[DX11] gen 缓存清单: %d 条 -> gen_keys.txt\n", (int)names.size());
}

static bool tryLoadCachedBlob(const char* cachePath, uint64_t h, ID3DBlob** outBlob) {
    FILE* fp = nullptr;
    if (fopen_s(&fp, cachePath, "rb") != 0 || !fp) return false;
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (sz <= 8) { fclose(fp); return false; }
    uint64_t fileHash = 0;
    if (fread(&fileHash, 8, 1, fp) != 1 || fileHash != h) { fclose(fp); return false; }
    long bodySz = sz - 8;
    std::vector<uint8_t> buf((size_t)bodySz);
    if (fread(buf.data(), 1, (size_t)bodySz, fp) != (size_t)bodySz) { fclose(fp); return false; }
    fclose(fp);
    if (FAILED(D3DCreateBlob((SIZE_T)bodySz, outBlob))) return false;
    memcpy((*outBlob)->GetBufferPointer(), buf.data(), (size_t)bodySz);
    return true;
}

// 最近一次编译失败原因(线程安全) — 热重载toast报错用
static std::mutex s_lastErrMtx;
static std::string s_lastShaderError;
// 编译统计(F#2173: 接替glShaderCache::hit/miss/errorCount, hot_reload status消费)
static std::atomic<int> s_shHits{0}, s_shMisses{0}, s_shErrors{0};
static void setLastShaderError(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lk(s_lastErrMtx);
    s_lastShaderError = buf;
    s_shErrors.fetch_add(1, std::memory_order_relaxed);
}
const char* dx11LastShaderError() {
    std::lock_guard<std::mutex> lk(s_lastErrMtx);
    return s_lastShaderError.c_str();
}
void dx11CompileStats(int* hits, int* misses, int* errors) {
    if (hits) *hits = s_shHits.load(std::memory_order_relaxed);
    if (misses) *misses = s_shMisses.load(std::memory_order_relaxed);
    if (errors) *errors = s_shErrors.load(std::memory_order_relaxed);
}
// (#2661) optional 预编尝试失败回滚 — 见 dx11_context.h 声明处注释。
void dx11CompileErrRetract() {
    int e = s_shErrors.load(std::memory_order_relaxed);
    while (e > 0 &&
           !s_shErrors.compare_exchange_weak(e, e - 1, std::memory_order_relaxed))
        ;
}

// ============================================================================
// 安装期 gen 暖机(#2203) — 驱动 DXBC→ISA JIT 在安装进程内收取: blob 到手后
// 建对象即触发驱动编译(机器级驱动缓存随之落盘), 首跑零 JIT。仅 gen 进程置
// warm 标志(运行期恒 false=零变化); 设备由 dx11GenCreateDevice 无窗口创建。
// ============================================================================
static std::atomic<bool> s_warmMode{false};
static std::atomic<int> s_warmCreated{0}, s_warmSlow{0};
static std::atomic<long long> s_warmUs{0};   // 累计耗时(µs, 整数原子)
static std::mutex s_warmMtx;
static std::string s_warmSlowList;           // 单条>500ms 明细

void dx11SetCompileWarmMode(bool on) {
    s_warmMode.store(on, std::memory_order_relaxed);
}

void dx11WarmStats(int* created, int* slow, double* ms) {
    if (created) *created = s_warmCreated.load(std::memory_order_relaxed);
    if (slow) *slow = s_warmSlow.load(std::memory_order_relaxed);
    if (ms) *ms = (double)s_warmUs.load(std::memory_order_relaxed) / 1000.0;
}

const char* dx11WarmSlowList() {
    std::lock_guard<std::mutex> lk(s_warmMtx);
    return s_warmSlowList.c_str();
}

// (#2219/#2424) gen 安装期编译通知钩子: 仅 --gen-shader-cache 子进程注册,
// 运行期恒 nullptr = 零开销零行为变化(原子读+分支)。
static std::atomic<int> s_shCompiledTotal{0};
static std::atomic<void (*)(int, const char*, const char*, const char*, double,
                            bool)>
    s_compileNotifyCb{nullptr};
// (#2424) 线程编译标签 — 批量编译方(组循环/并行helper任务)设置, 随通知
// 上报供安装 UI 显示正在处理的 shader 文件; thread_local 并行编译互不串扰。
static thread_local const char* t_shLabel = nullptr;
void dx11SetCompileLabel(const char* label) { t_shLabel = label; }

// (#11678后续令) bg 编译子线程自降优先级 — 语义见 dx11_context.h 声明处。
void dx11ApplyBgCompilePriority() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
}
static void notifyCompileProgress(const char* entry, const char* target,
                                  double ms, bool hit) {
    void (*cb)(int, const char*, const char*, const char*, double, bool) =
        s_compileNotifyCb.load(std::memory_order_relaxed);
    if (!cb) return;
    int n = s_shCompiledTotal.fetch_add(1, std::memory_order_relaxed) + 1;
    cb(n, t_shLabel, entry, target, ms, hit);
}
// (#2494) 编译开始通知 — miss 即将 D3DCompile 时上报(cb 收 n=-1, ms=-1.0)。
// 大 shader 冷编译数十秒期间完成通知未到 → 安装 UI 进度/文件完全静止;
// 开始通知让安装器立即显示正在编译的文件(耗时计时驱动 UI 活性)。
// 不计 s_shCompiledTotal(完成计数语义不变), 不入正常耗时记录。
static void notifyCompileStart(const char* entry, const char* target) {
    void (*cb)(int, const char*, const char*, const char*, double, bool) =
        s_compileNotifyCb.load(std::memory_order_relaxed);
    if (!cb) return;
    cb(-1, t_shLabel, entry, target, -1.0, false);
}
void dx11SetCompileNotifyHook(void (*cb)(int, const char*, const char*,
                                         const char*, double, bool)) {
    s_compileNotifyCb.store(cb, std::memory_order_relaxed);
}
int dx11CompileProgressCount() {
    return s_shCompiledTotal.load(std::memory_order_relaxed);
}

// (#2260→#2349) 驱动 JIT 挂起收取表: warm 模式(gen 暖机进程)下编译产出
// blob 挂起登记, gen 段末 dx11FlushParallelJit 串行收取。#2217/#2228铁律:
// 编译(D3DCompile纯CPU)可任意并发, 设备 Create*(驱动JIT)必须串行错峰。
// (#3435) label = 编译线程源文件标签(t_shLabel, GENFILE 文件级显示/耗时
// 记录键), flush 逐条耗时行据此上报。
struct PendingJit { uint64_t h; std::string target; std::string label; ID3DBlob* blob; };
static std::mutex s_pendingJitMtx;
static std::vector<PendingJit> s_pendingJit;
static double warmDriverJit(uint64_t h, const char* target, ID3DBlob* blob);

// (#3435风主令·进度按文件耗时比例) JIT 机器级缓存命中判据(ms):
// UHD630 冷 JIT 平均 1.6s/条、热命中几 ms — 阈值区分 HIT(快=已缓存,
// timing 不覆盖冷编实测)/MISS(真 JIT, 记入耗时实测)。
static constexpr double kJitHitMs = 150.0;

int dx11FlushParallelJit() {
    std::vector<PendingJit> local;
    {
        std::lock_guard<std::mutex> lk(s_pendingJitMtx);
        local.swap(s_pendingJit);
    }
    if (local.empty()) return 0;
    // (#3435风主令) flush 段转移行: 安装器 GenSegDrive 接管 jit_flush 段
    // (逐条耗时驱动 — UHD630 串行 JIT 785s 曾全程纹丝不动)。泵后段 flush
    // 的 0.46 回退值被 genProgress 单调保护丢弃, 仅段转移语义需首处生效。
    genwarm::genProgress(0.46, "jit_flush", 0, (int)local.size());
    for (auto& p : local) {
        double ms = warmDriverJit(p.h, p.target.c_str(), p.blob);
        p.blob->Release();
        // 逐条耗时行(GENFILE 协议, id 前缀 jit: 与编译行键区分 — timing
        // kind3 实测入 bin, 下次安装 fileRefMs 命中=文件耗时比例进度)
        {
            std::lock_guard<std::mutex> lk(genwarm::printMx());
            cliPrint("GENFILE jit:%s %s %.1f %s\n",
                     p.label.empty() ? "unknown" : p.label.c_str(),
                     p.target.c_str(), ms > 0.0 ? ms : 0.0,
                     ms < kJitHitMs ? "HIT" : "MISS");
        }
    }
    return (int)local.size();
}

// 并行模式 JIT 挂起登记(blob AddRef 由挂起表持有, flush 时收取后 Release)
static void collectPendingJit(uint64_t h, const char* target, const char* label,
                              ID3DBlob* blob) {
    if (!blob) return;
    blob->AddRef();
    std::lock_guard<std::mutex> lk(s_pendingJitMtx);
    s_pendingJit.push_back({h, target, label ? label : "", blob});
}

// target 前缀→对象类型, 建后立即释放(JIT 账已付)。D3D 设备无 SINGLETHREADED
// 标志=Create* 线程安全, 编译线程可调。返回本条 Create* 耗时 ms(供 flush
// 逐条耗时行, #3435)。
static double warmDriverJit(uint64_t h, const char* target, ID3DBlob* blob) {
    if (!g_dx11.device || !blob) return 0.0;
    const bool isVs = (target[0] == 'v' && target[1] == 's');
    const bool isPs = (target[0] == 'p' && target[1] == 's');
    const bool isCs = (target[0] == 'c' && target[1] == 's');
    if (!isVs && !isPs && !isCs) return 0.0;
    double t0 = platformGetTime();
    HRESULT hr = E_INVALIDARG;
    if (isCs) {
        ID3D11ComputeShader* p = nullptr;
        hr = g_dx11.device->CreateComputeShader(blob->GetBufferPointer(),
                                                blob->GetBufferSize(), nullptr, &p);
        if (p) p->Release();
    } else if (isVs) {
        ID3D11VertexShader* p = nullptr;
        hr = g_dx11.device->CreateVertexShader(blob->GetBufferPointer(),
                                               blob->GetBufferSize(), nullptr, &p);
        if (p) p->Release();
    } else {
        ID3D11PixelShader* p = nullptr;
        hr = g_dx11.device->CreatePixelShader(blob->GetBufferPointer(),
                                              blob->GetBufferSize(), nullptr, &p);
        if (p) p->Release();
    }
    double ms = (platformGetTime() - t0) * 1000.0;
    s_warmCreated.fetch_add(1, std::memory_order_relaxed);
    s_warmUs.fetch_add((long long)(ms * 1000.0 + 0.5), std::memory_order_relaxed);
    if (FAILED(hr)) {
        LOGW("[DX11] 暖机建对象失败(%llu_%s): 0x%08lX\n",
                 (unsigned long long)h, target, (unsigned long)hr);
        return ms;
    }
    if (ms > 500.0) {
        s_warmSlow.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard<std::mutex> lk(s_warmMtx);
        char line[160];
        snprintf(line, sizeof(line), "slow JIT %llu_%s %.0f ms\n",
                 (unsigned long long)h, target, ms);
        s_warmSlowList += line;
    }
    return ms;
}

// (#2220v3.1) 设备渲染探针 — "设备能建" ≠ "渲染能完成": VM 显示子系统
// 瞬态下 DXGI 可枚举出假硬件适配器(GPU-PV 残留等), 其 CreateDevice 返回
// S_OK 但 GPU 命令永不完成(gen 暖机主线程等待楔死, PID 5364 dump 实锤;
// 同机同 exe 两次安装一次跳过一次误放行 = 枚举瞬态可复现)。探针 = tiny RT
// Clear + CopyResource(staging) + Query 事件 3s 有界轮询 + Map 读验证:
// 任一步超时/失败 = 设备不可用。资源创建失败时保守放行(不阻断真机)。
bool dx11ProbeDeviceRenderable(ID3D11Device* dev, ID3D11DeviceContext* ctx) {
    if (!dev || !ctx) return false;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = td.Height = 32;
    td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D* rt = nullptr;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &rt)) || !rt)
        return true;   // 环境异常时保守放行(真机不受影响)
    D3D11_TEXTURE2D_DESC sd = td;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* stg = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11Query* ev = nullptr;
    D3D11_QUERY_DESC qd = {};
    qd.Query = D3D11_QUERY_EVENT;
    bool renderDone = true;
    if (FAILED(dev->CreateTexture2D(&sd, nullptr, &stg)) || !stg ||
        FAILED(dev->CreateRenderTargetView(rt, nullptr, &rtv)) ||
        !rtv ||
        FAILED(dev->CreateQuery(&qd, &ev)) || !ev) {
        renderDone = true;   // 资源建不全 = 保守放行
    } else {
        // 0/1 分量 → 8bit 量化无舍入歧义: B=0x00 G=0xFF R=0x00 A=0xFF
        const float clr[4] = {0.f, 1.f, 0.f, 1.f};
        ctx->ClearRenderTargetView(rtv, clr);
        ctx->CopyResource(stg, rt);
        ctx->End(ev);
        // GPU 完成 3s 有界轮询(S_FALSE=在途; 楔死设备永不 S_OK)
        const ULONGLONG t0 = GetTickCount64();
        bool gpuDone = false;
        for (;;) {
            HRESULT gh = ctx->GetData(ev, nullptr, 0, 0);
            if (gh == S_OK) { gpuDone = true; break; }
            if (gh != S_FALSE) break;   // 设备移除等 → 失败
            if (GetTickCount64() - t0 >= 3000) break;
            Sleep(2);
        }
        if (gpuDone) {
            D3D11_MAPPED_SUBRESOURCE mp = {};
            if (SUCCEEDED(ctx->Map(stg, 0, D3D11_MAP_READ, 0, &mp))) {
                const UINT32 px = *(const UINT32*)mp.pData;   // BGRA 小端
                ctx->Unmap(stg, 0);
                // 期望 A=FF R=00 G=FF B=00 → 0xFF00FF00
                if (px != 0xFF00FF00) {
                    renderDone = false;
                    LOGW("[DX11] gen 探针像素校验失败 px=0x%08X\n", px);
                }
            } else {
                renderDone = false;
                LOGW("[DX11] gen 探针 Map 失败(GPU完成但读不回)\n");
            }
        } else {
            renderDone = false;
            LOGW("[DX11] gen 探针超时: 设备可建但渲染不完成"
                     "(VM 假适配器/楔死) → 跳过暖机\n");
        }
    }
    if (ev) ev->Release();
    if (rtv) rtv->Release();
    if (stg) stg->Release();
    rt->Release();
    return renderDone;
}

// gen 暖机链无窗口设备 — 复用运行期同款卡裁定(pickDisplayAdapter+GPU
// preference)与 GPU 串行锁, 仅 device+context(无交换链/DComp)。
bool dx11GenCreateDevice() {
    loadDLLs();
    if (!s_pD3D11CreateDevice) return false;
    if (g_dx11.device) return true;
    IDXGIAdapter1* selAd = pickDisplayAdapter();
    double lw = 0, dm = 0;
    D3D_FEATURE_LEVEL obtainedFL = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = createDeviceLocked(selAd, &lw, &dm, &obtainedFL);
    if (selAd) selAd->Release();
    // (#2532) WARP 兜底: 无真 GPU 机器上 HARDWARE 类型创建失败(个别 Windows
    // 形态的 Basic Render Driver 拒绝硬件路径) → 显式 WARP 设备重试 —
    // gen 泵只需可用设备建对象/编译落盘 (与运行期不同卡无妨, 磁盘缓存
    // 是驱动无关 DXBC); 仍失败走 SKIPPED 纯编译容错。
    if (FAILED(hr) && dx11IsBasicRenderDriver()) {
        LOGW("[DX11] gen HARDWARE 设备失败 hr=0x%08lX → WARP 兜底重试\n",
                 (unsigned long)hr);
        hr = createDeviceLocked(nullptr, &lw, &dm, &obtainedFL, /*forceWarp=*/true);
    }
    LOGI("[DX11] gen 设备创建 hr=0x%08lX %.0fms (GPU锁等待%.0fms) FL=0x%X\n",
             (unsigned long)hr, dm, lw, obtainedFL);
    if (FAILED(hr) || !g_dx11.device || !g_dx11.context) return false;
    // (#2220v3.1) 渲染探针失败 → 设备不可用, 销毁并报失败(gen 走 SKIPPED
    // 纯编译路径, 安装期对楔死设备零暴露)
    if (!dx11ProbeDeviceRenderable(g_dx11.device, g_dx11.context)) {
        SAFE_RELEASE(g_dx11.context);
        SAFE_RELEASE(g_dx11.device);
        return false;
    }
    return true;
}

// 磁盘缓存查找(searchDirs顺序探测) — 独立函数供两阶段复用(#2217):
// 拿锁前快查 + 持锁后double-check(等锁期间另一实例可能已把编译成果落盘)。
static bool loadShaderBlobFromDiskCache(uint64_t h, const char* target,
                                        ID3DBlob** outBlob) {
    std::vector<std::string> searchDirs;
    collectSearchDirs(searchDirs);
    bool hit = false;
    for (const auto& cacheDir : searchDirs) {
        char cachePath[MAX_PATH];
        shaderCachePathOf(cachePath, sizeof(cachePath), cacheDir, h, target);
        if (tryLoadCachedBlob(cachePath, h, outBlob))
            hit = true;
        if (hit) break;
    }
    // (#2655 诊断) 同hash 30s一条: 揭示查了哪些目录/文件为何不算命中
    if (!hit) {
        static std::mutex s_probeMtx;
        static std::unordered_map<uint64_t, double> s_probeLast;
        double nowT = platformGetTime();
        bool logIt = false;
        {
            std::lock_guard<std::mutex> lk(s_probeMtx);
            auto it = s_probeLast.find(h);
            if (it == s_probeLast.end() || nowT - it->second > 30.0) {
                s_probeLast[h] = nowT;
                logIt = true;
            }
        }
        if (logIt) {
            std::string dirs;
            for (const auto& d : searchDirs) {
                char cp[MAX_PATH];
                shaderCachePathOf(cp, sizeof(cp), d, h, target);
                dirs += "\n    ";
                dirs += cp;
                dirs += GetFileAttributesA(cp) != INVALID_FILE_ATTRIBUTES
                            ? " [file-exists]"
                            : " [absent]";
            }
            LOGD("[DX11] diskcache MISS h=%llx %s%s: %s\n",
                     (unsigned long long)h, target,
                     fcc::onMainThread() ? " (main)" : " (bg)",
                     dirs.c_str());
        }
    }
    return hit;
}

// (#2260→#2349) 原子落盘共用: 编译+落盘全程无锁(#2349 ShBuild锁协议退役)。
// tmp 带进程id+线程id唯一化 — 多线程/跨进程写同 hash 目标时 tmp 不重名
// (MoveFileExW 原子替换, 同 hash=同内容, 后写者幂等生效)。
static void writeBlobToDirs(uint64_t h, const char* target, ID3DBlob* blob,
                            bool loadedFromCache) {
    if (!blob || (loadedFromCache && s_shaderCacheWriteDir.empty())) return;
    std::vector<std::string> writeDirs;
    collectWriteDirs(writeDirs);
    for (const auto& cacheDir : writeDirs) {
        char cachePath[MAX_PATH];
        shaderCachePathOf(cachePath, sizeof(cachePath), cacheDir, h, target);
        {   // (#2235) 登记目标路径 — gen出口核对存在性(防半热缓存)
            std::lock_guard<std::mutex> lk(s_cachePathsMtx);
            s_cachePathsWritten.insert(cachePath);
        }
        FILE* fp = nullptr;
        // (#2247) 原子落盘: tmp+MoveFileExW替换 — 进程中途被杀/崩溃/
        // 断电不留半截.bin(加载端仅校验hash头, 半截文件=永久毒缓存)。
        // 替换失败(目标正被并发读者持有)删tmp保留旧版, 下次编译重写。
        char tmpPath[MAX_PATH + 24];
        snprintf(tmpPath, sizeof(tmpPath), "%s.%04lx%04x.tmp", cachePath,
                 (unsigned long)(GetCurrentProcessId() & 0xffff),
                 (unsigned)(GetCurrentThreadId() & 0xffff));
        if (fopen_s(&fp, tmpPath, "wb") == 0 && fp) {
            fwrite(&h, 8, 1, fp);
            fwrite(blob->GetBufferPointer(), 1, blob->GetBufferSize(), fp);
            fclose(fp);
            wchar_t wSrc[MAX_PATH + 24], wDst[MAX_PATH];
            if (MultiByteToWideChar(CP_UTF8, 0, tmpPath, -1, wSrc,
                                    MAX_PATH + 24) > 0 &&
                MultiByteToWideChar(CP_UTF8, 0, cachePath, -1, wDst,
                                    MAX_PATH) > 0) {
                if (!MoveFileExW(wSrc, wDst, MOVEFILE_REPLACE_EXISTING))
                    DeleteFileW(wSrc);
            } else {
                DeleteFileA(tmpPath);
            }
        }
    }
}

// #2235 取证诊断插桩: FCC_SRC_DUMP_DIR 置位 → 每次编译(命中与未命中都记)落盘
// <dir>\<hash16>_<entry>_<target>.src.txt(=参与寻址键的最终源全文, 同键=同内容
// 故重复调用重写无妨) + 追加 <dir>\_map.csv(hash,entry,target,flags,len,结果,
// main=主线程?,loop=帧循环已启动?)。
// (#11678后续令) main/loop 两列钉死"主线程同步编译"点位 — 所有编译必须
// 后台异步, 前台零卡顿的审计数据源(main=1&loop=1&MISS=运行期主线程
// 冷编=被#2228闸门拦的理论上不存在; main=1&loop=0=启动窗口期同步编译)。
// 用途: 钉死 gen 期与首跑期同一逻辑 shader 的拼接源字节差异点(内容寻址键漂移
// =首跑现场冷编译根因取证)。常规部署无该env=零成本。
static std::mutex s_srcDumpMtx;
static void srcDumpRecord(const char* src, size_t srcLen, const char* entry,
                          const char* target, UINT flags, uint64_t h, bool hit) {
    static const char* s_dumpDir = fcc::envGet("FCC_SRC_DUMP_DIR");
    const char* dir = s_dumpDir;
    if (!dir || !dir[0]) return;
    std::lock_guard<std::mutex> lk(s_srcDumpMtx);
    char pth[1200];
    snprintf(pth, sizeof(pth), "%s\\%016llx_%s_%s.src.txt", dir,
             (unsigned long long)h, entry, target);
    FILE* f = fcc::fileOpen(pth, "wb");
    if (f) {
        fwrite(src, 1, srcLen, f);
        fclose(f);
    }
    snprintf(pth, sizeof(pth), "%s\\_map.csv", dir);
    FILE* m = fcc::fileOpen(pth, "ab");
    if (m) {
        fprintf(m, "%016llx,%s,%s,0x%08x,%zu,%s,%d,%d\n",
                (unsigned long long)h, entry, target, flags, srcLen,
                hit ? "HIT" : "MISS", fcc::onMainThread() ? 1 : 0,
                s_frameLoopLive.load(std::memory_order_relaxed) ? 1 : 0);
        fclose(m);
    }
}

// (#2655) 运行期 miss 通用后台补编队列: 主线程被 #2228 拒绝时把条目投递
// 给本进程后台线程编译落盘 — 下一帧调用方重试即磁盘 HIT。此前"调用方
// kick 后台重试"是空头约定(ripple/粒子等只 destroy+下帧主线程重试 →
// 每帧拒绝风暴, 冷机器变体缺口永不自动补齐, xin 实测 8min 44870 次)。
// 去重: 同 hash 在编(queued)/已编完(done)/真失败(failed)均跳过; 队列上限
// 64 防失控。线程 detach — 进程退出随进程终止, started 标记防重复创建。
struct BgCompileJob {
    std::string src, entry, target;
    UINT flags = 0;
    std::vector<Dx11ShMacro> macros;
    uint64_t h = 0;
    // (#3081) 启动期限时同步等待的完成事件(可选): 编译结束(成功/失败)时
    // SetEvent+CloseHandle; ev 所有权归 worker(enqueue 拒绝路径在锁内关闭,
    // 等待方 WaitForSingleObject 返回 WAIT_FAILED=按超时处理, 不重复关闭)
    HANDLE doneEv = nullptr;
};
static std::mutex s_bgKickMtx;
static std::condition_variable s_bgKickCv;
static std::deque<BgCompileJob> s_bgKickQ;
static std::unordered_set<uint64_t> s_bgKickQueued, s_bgKickFailed;
static bool s_bgKickStarted = false;
static std::unordered_map<uint64_t, double> s_bgRejLogLast;  // 拒绝日志节流

static void bgKickWorker() {
    for (;;) {
        BgCompileJob job;
        {
            std::unique_lock<std::mutex> lk(s_bgKickMtx);
            s_bgKickCv.wait(lk, [] { return !s_bgKickQ.empty(); });
            job = std::move(s_bgKickQ.front());
            s_bgKickQ.pop_front();
        }
        // 后台线程: 不受 #2228 拒绝, 走正常编译+落盘路径
        ID3DBlob* blob = nullptr;
        const Dx11ShMacro* mac = job.macros.empty() ? nullptr : job.macros.data();
        const bool ok =
            dx11CompileShaderEx(job.src.c_str(), job.entry.c_str(), job.target.c_str(),
                                job.flags, &blob, mac, job.macros.size());
        if (blob) blob->Release();
        // (#3081) 通知启动期等待者(无论成败 — 失败时等待方重查 miss 走回退链)
        if (job.doneEv) {
            SetEvent(job.doneEv);
            CloseHandle(job.doneEv);
        }
        // (#2655) 同hash 60s 一条(done 不再拦截后每帧重投会重复打印)
        {
            std::lock_guard<std::mutex> lk2(s_bgKickMtx);
            auto it = s_bgRejLogLast.find(job.h);
            double nowT = platformGetTime();
            if (it == s_bgRejLogLast.end() || nowT - it->second >= 60.0) {
                s_bgRejLogLast[job.h] = nowT;
                std::string where;
                {
                    std::vector<std::string> sd;
                    collectSearchDirs(sd);
                    for (const auto& d : sd) {
                        char p[MAX_PATH];
                        shaderCachePathOf(p, sizeof(p), d, job.h, job.target.c_str());
                        if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) {
                            where = d;
                            break;
                        }
                    }
                }
                LOGD("[DX11] bg kick %s: %s/%s h=%llx foundIn=%s\n",
                         ok ? "compiled" : "FAILED", job.entry.c_str(),
                         job.target.c_str(), (unsigned long long)job.h,
                         where.empty() ? "(nowhere)" : where.c_str());
            }
        }
        std::lock_guard<std::mutex> lk(s_bgKickMtx);
        s_bgKickQueued.erase(job.h);
        if (!ok) s_bgKickFailed.insert(job.h);  // done 不入集: 允许重投兜底
    }
}

static void bgKickEnqueue(const char* src, const char* entry, const char* target,
                          UINT flags, const Dx11ShMacro* macros, size_t nMacros,
                          uint64_t h, HANDLE doneEv = nullptr) {
    std::lock_guard<std::mutex> lk(s_bgKickMtx);
    const char* why = nullptr;
    if (s_bgKickQueued.count(h)) why = "already-queued";
    else if (s_bgKickFailed.count(h)) why = "already-failed";
    // (#2655) 不拦 done: 编译成功落盘后主线程下帧即 HIT; 若因目录差异未
    // HIT, 重投重编兜底(每次仅 DXBC 秒级) — 防变体被 done 永久搁置
    else if (s_bgKickQ.size() >= 64) why = "queue-full";
    if (why) {
        if (doneEv) CloseHandle(doneEv);   // (#3081) 拒绝入队: ev 所有权退还关闭(等待方 Wait 得 WAIT_FAILED=按超时走)
        double nowT = platformGetTime();
        auto& last = s_bgRejLogLast[h];   // 复用拒绝日志节流表(30s同hash一条)
        if (nowT - last < 30.0) return;
        last = nowT;
        LOGD("[DX11] bg kick enqueue skipped (%s): %s/%s h=%llx\n", why, entry,
                 target, (unsigned long long)h);
        return;
    }
    BgCompileJob j;
    j.src = src;
    j.entry = entry;
    j.target = target;
    j.flags = flags;
    if (macros && nMacros) j.macros.assign(macros, macros + nMacros);
    j.h = h;
    j.doneEv = doneEv;
    s_bgKickQueued.insert(h);
    s_bgKickQ.push_back(std::move(j));
    if (!s_bgKickStarted) {
        s_bgKickStarted = true;
        // (#3081) 3 worker 并行: D3DCompile 纯CPU线程安全(#2260 gen 并行段
        // 长期实证; Create* 互踢铁律不受影响 — bg 只编译+落盘不建对象)。
        // 启动期多个 miss 变体并行补编, 出图链不再串行排队等(单线程时代
        // 多 miss 总时间=sum, 现=max); 冷机器变体缺口收敛×3。
        for (int i = 0; i < 3; i++) std::thread(bgKickWorker).detach();
    }
    s_bgKickCv.notify_all();
}

bool dx11CompileShaderEx(const char* src, const char* entry, const char* target,
                         UINT flags, ID3DBlob** outBlob,
                         const Dx11ShMacro* macros, size_t nMacros) {
    if (!s_pD3DCompile && !dx11EnsureShaderCompiler()) return false;
    if (!s_pD3DCompile || !outBlob) return false;
    // 源码/入口判空 — shaderMgr::getSource 对缺失文件(部署不全/shaders被删)
    // 返回 nullptr, 必须提前拦截报清晰错误返回 false,
    // 调用方走优雅降级(softbody CPU 回退等)。
    if (!src || !src[0] || !entry || !entry[0] || !target || !target[0]) {
        LOGW("[DX11] ERROR shader source/entry/target is NULL (shader "
                 "file missing — deployment error, shaders/ incomplete?)\n");
        setLastShaderError("shader source/entry/target is NULL (%s/%s — 文件缺失?)",
                           entry ? entry : "?", target ? target : "?");
        return false;
    }
    *outBlob = nullptr;

    // hash = FNV-1a(source + entry + target [+ flags文本] [+ 宏对])
    // flags≠0 时混入flags → 同源不同flag各自寻址(缓存互不串扰);
    // flags=0 保持原键(既有磁盘缓存命中保留, 零失效)。
    // 宏同样混入(#2349: cs_physics物种裁剪 — 激活集变化=新键重编)。
    // (#11678) 键计算抽至 shaderCacheHashOf — 与 dx11ShaderCachePeek
    // 严格同源(变体回退的探测键必须与编译键逐位一致)。
    uint64_t h = shaderCacheHashOf(src, entry, target, flags, macros, nMacros);
    size_t srcLen = strlen(src);

    // (#2349) 编译+落盘全程无锁: ①快查磁盘cache(另一实例/线程可能已编好
    // 同款落盘→直接用; gen搬运模式除外——命中仍需落盘显式目录); ②miss则
    // D3DCompile(纯CPU, d3dcompiler_47.dll 线程安全, #2260 gen 并行段长期
    // 实证); ③原子落盘(tmp 进程+线程唯一+MoveFileExW 替换, 同hash=同内容
    // 后写者幂等)。旧 #2217 ShBuild 目录锁协议退役: 它把运行期热重载多组
    // 并行编译强制串行化, 且等锁10s超时=失败→dirty保留→冷却重派→重试
    // 风暴(实测每15s一轮持续数小时); 驱动JIT并发风险(Create*互踢)由
    // "Create* 归 owner 主线程 adopt"铁律单独覆盖, 与编译无锁化无关。
    // (#2424) 本条耗时全程计时(磁盘装载+编译+落盘), GENFILE 上报用
    const double tAll0 = platformGetTime();
    bool loadedFromCache = loadShaderBlobFromDiskCache(h, target, outBlob);
    srcDumpRecord(src, srcLen, entry, target, flags, h, loadedFromCache);
    if (loadedFromCache) {
        s_shHits.fetch_add(1, std::memory_order_relaxed);
        if (s_shaderCacheWriteDir.empty()) {   // 非gen: 命中即用
            std::lock_guard<std::mutex> lk(s_lastErrMtx);
            s_lastShaderError.clear();   // 成功(缓存命中)清空
            notifyCompileProgress(entry, target,
                                  (platformGetTime() - tAll0) * 1000.0,
                                  true);   // (#2219) 计数在 return 前
            return true;
        }
        // gen搬运模式: 命中后仍落盘显式目录(下方写盘段)
    }
    // (#2228/#3074) 主线程运行期禁同步编译: 后台编译风暴期间主线程同步编译=UI
    // 卡死根因(cache miss 的 D3DCompile 数秒)。立即失败 — 调用方保留旧
    // shader/kick后台重试; 缓存命中(上方)不受影响(纯文件读, 快)。
    // (#3074) 启动期豁免(s_frameLoopLive=false)退役: "初次运行打开图片"场景
    // 首图装载在启动序列内(帧循环前)触发巨shader miss → 旧豁免放行主线程
    // 同步 D3DCompile(ps_sky 135KB 优化编译实测 12.9s)=窗口冻结十几秒(风主
    // 实测"卡死")。缓存命中的基本渲染 shader(gen 全量预热)不受本闸影响
    // (上方 HIT 直接返回); miss 条目一律 bg kick 异步补编, 调用方回退链
    // (sky/ripple/softbody 均有"失败保留旧/降级"路径)维持首帧可渲染, 编译
    // 完成后下帧 HIT 热换装 — 前台画面与交互永不因编译冻结。
    // (#3366) 闸门仅拦 miss: HIT=blob已在手(纯文件读), 必须直接走下方落盘/出口
    // 返回 true。旧代码 HIT 时仅 writeDir 空(gen 恒空)才提前返回, writeDir 非空
    // (安装器GUI重定向 %TEMP%\fcc_installer\.cache)落穿至此被拒 false →
    // DX11Backend::init compileShaders 失败 → "3D后端初始化失败" exit(-1),
    // 安装向导永不出窗(0.50.463 实测复现: 卡死/秒退)。与 dx11_context.h
    // #2228 契约"主线程+缓存 miss → 立即返回 false"对齐。
    if (!loadedFromCache && fcc::onMainThread()) {
        // (#3081 出图链回归修复) 启动期(帧循环未开)miss 变体限时同步等待:
        // 投递 bg 后主线程等最多 600ms — 普通变体(实测 100~300ms)编完即
        // 重查缓存 HIT 返回, 恢复 0.50.189 启动期同步编译的出图速度(bg
        // 单线程串行队列出图链不再逐个排队等; 3 worker 并行下更速);
        // 巨 shader(ps_sky 135KB 优化编译 12.9s)超时放行 bg 续编, 调用方
        // 回退链保持 #3074 "前台永不因编译冻结"成果 — 此期间 WARP 先行图
        // 已在屏, 等待最多 600ms/变体且立即返回降级渲染, 不冻结。
        // ev 所有权归 bg worker(enqueue 拒绝路径锁内关闭, Wait 返回
        // WAIT_FAILED=按超时处理); 帧循环开后维持 #3074 立即失败语义不变。
        if (!s_frameLoopLive.load()) {
            HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (ev) {
                bgKickEnqueue(src, entry, target, flags, macros, nMacros, h, ev);
                const DWORD w = WaitForSingleObject(ev, 600);
                if (w == WAIT_OBJECT_0) {
                    // bg 已编译落盘: 重查缓存(递归深度 1 防御 — bg 编译失败
                    // 时重查 miss 不再二次限时等待, 直接走通用拒绝返回)
                    thread_local int retryDepth = 0;
                    if (retryDepth == 0) {
                        ++retryDepth;
                        const bool ok = dx11CompileShaderEx(src, entry, target, flags,
                                                            outBlob, macros, nMacros);
                        --retryDepth;
                        if (ok) return true;
                    }
                } else {
                    LOGW("[DX11] 启动期限时等待超时(600ms)转后台: %s/%s\n",
                             entry, target);
                }
                // 超时/重查仍 miss: 走下方通用拒绝路径(bg 队列去重拦截重复投递)
            }
        }
        // (#2655) 投递后台补编队列(编译落盘后下帧重试即 HIT); 日志同hash
        // 30s 节流(冷机器变体补编期间曾每帧 2 条×8min 刷 4.5 万条)
        bgKickEnqueue(src, entry, target, flags, macros, nMacros, h);
        double nowT = platformGetTime();
        bool logIt = true;
        {
            std::lock_guard<std::mutex> lk(s_bgKickMtx);
            auto it = s_bgRejLogLast.find(h);
            if (it != s_bgRejLogLast.end() && nowT - it->second < 30.0) logIt = false;
            else s_bgRejLogLast[h] = nowT;
        }
        if (logIt)
            LOGD("[DX11] 主线程运行期编译拒绝(已投递后台kick): %s/%s\n",
                     entry, target);
        setLastShaderError(
            "main-thread runtime compile rejected (bg kick required): %s/%s",
            entry, target);
        return false;
    }
    if (!loadedFromCache) {
        s_shMisses.fetch_add(1, std::memory_order_relaxed);
        // 编译窗口看门狗预算: 主线程ensureShaders(自动重建组热重载下一帧)
        // 的D3DCompile属不可分片同步长操作, 大shader+系统高负载实测可>5s
        // (wd_20261006_172747: ps_clouds 5141ms被watchdog误杀)。
        // selfBudget只对已注册心跳的调用线程生效(主线程), 后台编译线程no-op。
        watchdog::selfBudget(30000);
        notifyCompileStart(entry, target);   // (#2494) 开始事件: UI 即显编译中文件
        // (#2349) 单条耗时诊断: >200ms 打印(大shader冷编/系统负载定位;
        // 源为拼接全源, srcLen 与耗时正相关性直接可见)
        const double tc0 = platformGetTime();
        // (#2349) 编译期宏 → D3D_SHADER_MACRO(栈上转换, 宏数有界)
        D3D_SHADER_MACRO dm[9];
        size_t nm = nMacros < 8 ? nMacros : 8;
        for (size_t i = 0; i < nm; i++) {
            dm[i].Name = macros[i].name.c_str();
            dm[i].Definition = macros[i].def.c_str();
        }
        dm[nm].Name = nullptr;
        dm[nm].Definition = nullptr;
        ID3DBlob* error = nullptr;
        HRESULT hr = s_pD3DCompile(src, strlen(src), nullptr, nm ? dm : nullptr,
                                   nullptr, entry, target, flags, 0, outBlob,
                                   &error);
        const double tcMs = (platformGetTime() - tc0) * 1000.0;
        if (tcMs > 200.0)
            LOGW("[DX11] D3DCompile slow: %s/%s %.0f ms (src %zu KB%s)\n",
                     entry, target, tcMs, srcLen / 1024,
                     (flags & 0x4) ? " skipOpt" : "");
        if (FAILED(hr)) {
            if (error) {
                LOGW("[DX11] 着色器编译失败(%s/%s): %.*s\n", entry, target,
                         (int)error->GetBufferSize(), (char*)error->GetBufferPointer());
                setLastShaderError("%s/%s: %.*s", entry, target,
                                   (int)error->GetBufferSize(),
                                   (char*)error->GetBufferPointer());
                error->Release();
            } else {
                setLastShaderError("%s/%s: D3DCompile hr=0x%08lX",
                                   entry, target, (unsigned long)hr);
            }
            return false;
        }
        if (error) error->Release();
    }

    // 写入磁盘:
    // - 显式 --gen-shader-cache 目录: 始终落盘（可从其它缓存搬运）
    // - 默认路径: 仅在 miss 后写入 TEMP / exe旁
    // (#2260) 原子落盘: tmp 进程+线程唯一化 + MoveFileExW 替换。
    writeBlobToDirs(h, target, *outBlob, loadedFromCache);

    // 安装期暖机(#2203): warm模式 → blob 挂起登记, gen 编译段末
    // dx11FlushParallelJit 串行收取(#2217: 并发建对象曾实测 NV 驱动机器级
    // 编译锁互踢卡死 — 磁盘缓存命中条目同样收取, 首跑直载 DXBC 也要付账)
    if (s_warmMode.load(std::memory_order_relaxed))
        collectPendingJit(h, target, t_shLabel, *outBlob);

    notifyCompileProgress(entry, target, (platformGetTime() - tAll0) * 1000.0,
                          loadedFromCache);   // (#2219) gen 进度: 编译出口计数(主路径)
    return true;
}

// flags=0 通道 — 与历史行为逐位一致(hash/缓存/D3DCompile flags全同)
bool dx11CompileShader(const char* src, const char* entry, const char* target,
                       ID3DBlob** outBlob) {
    return dx11CompileShaderEx(src, entry, target, 0, outBlob);
}

// (#2595) 编译线程栈=64MB虚拟保留(按需commit): d3dcompiler对cs_phys_fish编译单元
// 深递归**非确定性**(§4.1/§8既有记录"非确定性栈溢出") — 深度可超8MB(实测1MB/8MB
// 线程均C00000FD; SKIP/OPT均崩; python bench绿=浅样本); 其余单元<1MB, 保留不加码
static constexpr unsigned kCompileThreadStack = 64u * 1024u * 1024u;
// (#2595) 8MB编译线程 helper — 语义见 dx11_context.h 声明处(fish深递归栈溢出根修)
unsigned __stdcall dx11CompileThunk(void* fnStdFunctionPtr) {
    auto* fn = static_cast<std::function<void()>*>(fnStdFunctionPtr);
    (*fn)();
    delete fn;
    return 0;
}
HANDLE dx11SpawnCompileThread(unsigned (__stdcall *fn)(void*), void* arg) {
#ifdef _WIN32
    return (HANDLE)_beginthreadex(nullptr, kCompileThreadStack, fn, arg, 0, nullptr);
#else
    (void)fn; (void)arg;
    return nullptr;
#endif
}
void dx11RunCompileThread(std::function<void()> fn) {
#ifdef _WIN32
    HANDLE h = dx11SpawnCompileThread(&dx11CompileThunk,
                                      new std::function<void()>(std::move(fn)));
    if (h) CloseHandle(h);   // detach语义(任务队列自持生命周期)
#else
    std::thread(std::move(fn)).detach();   // 非Windows: 无栈控制机制, 原语义fallback
#endif
}

// (#2349) 批量并行编译 — 热重载各组共用: 调用方串行收集源码快照(拼接/
// 锁内拷贝), 编译段多线程分发(dx11CompileShaderEx 无锁, D3DCompile 纯CPU
// 并发安全 #2260 实证)。组内串行曾是大组(render 19条/particles 19条/
// contour 8条)热重载耗时主体; 组间并行由锁协议退役恢复(见
// dx11CompileShaderEx)。线程数与 #2260 runPrecTasksParallel 同款:
// min(hardware_concurrency-1, 8), 下限2, 上限条数。
bool dx11CompileShadersParallel(std::vector<Dx11ShTask>& tasks,
                                std::vector<ID3DBlob*>& blobs) {
    blobs.assign(tasks.size(), nullptr);
    if (tasks.empty()) return true;
    if (!s_pD3DCompile && !dx11EnsureShaderCompiler()) return false;
    if (!s_pD3DCompile) return false;
    std::atomic<size_t> next{0};
    std::atomic<int> failed{0};
    unsigned hw = std::thread::hardware_concurrency();
    int nThreads = (int)std::min<size_t>(
        tasks.size(),
        std::max<unsigned>(2, std::min<unsigned>(8, hw ? hw - 1 : 3)));
    // (#2517) WARP软件适配器: 强制单线程串行 — vCPU配额虚机上多编译线程
    // 饱和抢占, 高优先级主线程照样饿死17-24s(win10 VM watchdog实测, 优先
    // 级调度救不了vCPU层限流)。串行23条×~200ms级≈5s后台慢编, 不卡UI。
    if (dx11IsWarpSoftwareAdapter()) nThreads = 1;
    // 失败错误本地快照(#2421): 全局 s_lastShaderError 会被并行成功线程
    // 的缓存命中清空(3893) — 失败诊断被竞态吞掉(实测"编译失败: "空错误,
    // toast"(无错误详情)")。首个失败详情join后统一写回, 不动errors计数
    // (失败已在 dx11CompileShaderEx 内+1)。
    std::mutex failMtx;
    std::string firstFailErr;
    auto worker = [&]() {
        for (;;) {
            size_t i = next.fetch_add(1, std::memory_order_relaxed);
            if (i >= tasks.size()) return;
            auto& t = tasks[i];
            dx11SetCompileLabel(t.label.c_str());   // (#2424) 任务标签→GENFILE 上报(label自持)
            if (!dx11CompileShaderEx(t.src.c_str(), t.entry, t.target, t.flags,
                                     &blobs[i],
                                     t.macros.empty() ? nullptr : &t.macros[0],
                                     t.macros.size()) ||
                !blobs[i]) {
                failed.fetch_add(1, std::memory_order_relaxed);
                const char* e = dx11LastShaderError();
                std::string err = (e && *e) ? e : "(编译失败, 详情丢失)";
                LOGW("[DX11] parallel compile failed: %s/%s: %s\n",
                         t.entry, t.target, err.c_str());
                std::lock_guard<std::mutex> lk(failMtx);
                if (firstFailErr.empty()) firstFailErr = std::move(err);
            }
        }
    };
    // (#11678后续令) spawn 子线程低于正常优先级(满核编译争抢防饿死交互
    // 主线程, 弱机/VM可感); 调用线程不降(可能是主线程, 或优先级语义归调用方)。
    auto spawned = [&]() {
        dx11ApplyBgCompilePriority();
        worker();
    };
    // (#2595) spawn 子线程栈=64MB(std::thread默认1MB=d3dcompiler编cs_phys_fish
    // 深递归溢出C00000FD实测); trampoline+堆fn按helper约定(arg自释放)。
    // (#2595 P3补口) **全部**任务派给64MB编译线程, 调用线程只等 — 旧代码调用线程
    // 亲自下场跑worker(), 而调用方常是主线程(gen驱动/CMake STACK:8MB)或WARP单
    // 线程模式(nThreads=1时根本没人spawn): fish深递归落在8MB头上=实测C00000FD/
    // AV(2026-11-05 gen连崩3次=本口)。spawn全失败才回退调用线程执行(防御)。
    std::function<void()> spawnedFn(spawned);
    std::vector<HANDLE> hs;
    for (int i = 0; i < nThreads; i++) {
        auto* fnp = new std::function<void()>(spawnedFn);
        HANDLE h = dx11SpawnCompileThread(&dx11CompileThunk, fnp);
        if (!h) { delete fnp; continue; }   // spawn失败: 任务由其余线程接手(防御兜底)
        hs.push_back(h);
    }
    if (hs.empty()) worker();   // 一个都没起来: 调用线程兜底执行(现状语义)
    for (auto h : hs) { WaitForSingleObject(h, INFINITE); CloseHandle(h); }
    dx11SetCompileLabel(nullptr);   // 清标签(线程复用防串扰)
    if (failed.load(std::memory_order_relaxed) != 0) {
        std::lock_guard<std::mutex> lk(s_lastErrMtx);
        s_lastShaderError = firstFailErr;   // 写回首个失败详情(计数不重复)
    }
    return failed.load(std::memory_order_relaxed) == 0;
}

// (#2424) 组预编译并行辅助 — 各 precompileShaders 组内串行循环的统一并行
// 替代: 串行构建任务(含源码快照/label)后并行编译+释放 blob, 返回成功条数。
// 组内并行后, gen 主流程的 9 组可顺序派发(单池≤min(hw-1,8)线程满载,
// 无组间线程超订), 临界路径=单条最慢编译而非最慢组串行总时长。
int dx11PrecompileTasksParallel(std::vector<Dx11ShTask>& tasks) {
    // 空源/空入口条目过滤(与旧组循环 `if (!src) continue` 同语义)
    std::vector<Dx11ShTask> live;
    live.reserve(tasks.size());
    for (auto& t : tasks) {
        if (t.src.empty() || !t.entry || !t.entry[0] || !t.target ||
            !t.target[0])
            continue;
        live.push_back(std::move(t));
    }
    std::vector<ID3DBlob*> blobs;
    dx11CompileShadersParallel(live, blobs);
    int ok = 0;
    for (size_t i = 0; i < blobs.size(); i++) {
        if (blobs[i]) {
            ++ok;
            blobs[i]->Release();
        }
    }
    return ok;
}

