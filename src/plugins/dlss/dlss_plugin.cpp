// ============================================================================
// fcc_dlss_plugin.dll — NVIDIA DLSS/DLAA 独立插件 (#2100)
//
// 功能: Present 路径 sceneTex→backbuffer 的 AI 抗锯齿/超分, 替代内置 FXAA。
// 模式: DLAA (输入=输出分辨率, 纯 AI 抗锯齿+细节增强, 零管线改动)。
//
// 依赖: 用户自备 dlss.dll (NVIDIA NGX 生产库, 随支持 DLSS 的游戏分发;
//   放到 fcc.exe 同目录或 plugins\ 目录)。无 dlss.dll 时插件常驻但不激活
//   (内置 FXAA 不受影响), RPC dlss/status 可查原因。
//
// 激活链: LoadLibrary(dlss.dll) → NGX_D3D11_Init → CreateFeature(DLAA)
//   → register_upscaler(回调) — 全自动, 无需用户配置。
//
// AppID: NGX 要求应用签名白名单 (NVIDIA 开发者免费注册
//   https://developer.nvidia.com/dlss-getting-started)。
//   环境变量 FCC_DLSS_APPID 或 config.window.dlssAppId 覆盖默认值。
//   无有效 AppID 时 NVIDIA 驱动会拒绝 CreateFeature (插件报错并回退)。
// ============================================================================
#include "../fcc_plugin_api.h"

// windows.h 默认拉入 winsock.h, 其 BSD 遗留宏 #define s_host s_un.S_un_b.s_b2
// 会污染任意同名标识符 — LEAN_AND_MEAN 阻断 (NOMINMAX 已由构建命令行全局定义)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>

// ============================================================================
// NGX 最小接口定义 (NVSDK_NGX_D3D11.h 公开子集 — 动态加载, 不链 SDK)
// ============================================================================
typedef unsigned long long NVSDK_NGX_Result;
#define NVSDK_NGX_Result_Success ((NVSDK_NGX_Result)0x1)

typedef unsigned long long NVSDK_NGX_Version;
typedef unsigned long long NVSDK_NGX_ApplicationId;

typedef enum NVSDK_NGX_Feature {
    NVSDK_NGX_Feature_Reserved0 = 0,
    NVSDK_NGX_Feature_DLSS = 3,
} NVSDK_NGX_Feature;

typedef enum NVSDK_NGX_DLSS_Mode {
    NVSDK_NGX_DLSS_Mode_MaxQuality = 0,
    NVSDK_NGX_DLSS_Mode_Balanced = 1,
    NVSDK_NGX_DLSS_Mode_MaxPerformance = 2,
    NVSDK_NGX_DLSS_Mode_UltraPerformance = 3,
    NVSDK_NGX_DLSS_Mode_DLAA = 4,
} NVSDK_NGX_DLSS_Mode;

// NGX Parameter 虚表接口 (C++ 对象, dlss.dll 返回实例指针)
struct NVSDK_NGX_Parameter {
    virtual void Set(const char* name, void* value) = 0;
    virtual void Set(const char* name, float value) = 0;
    virtual void Set(const char* name, unsigned int value) = 0;
    virtual void Set(const char* name, int value) = 0;
    virtual void Set(const char* name, double value) = 0;
    virtual void Set(const char* name, unsigned long long value) = 0;
    virtual NVSDK_NGX_Result Get(const char* name, void** out) const = 0;
    virtual NVSDK_NGX_Result Get(const char* name, float* out) const = 0;
    virtual NVSDK_NGX_Result Get(const char* name, unsigned int* out) const = 0;
    virtual NVSDK_NGX_Result Get(const char* name, int* out) const = 0;
    virtual NVSDK_NGX_Result Get(const char* name, double* out) const = 0;
    virtual NVSDK_NGX_Result Get(const char* name, unsigned long long* out) const = 0;
    virtual void Reset() = 0;
};

typedef struct NVSDK_NGX_Handle { unsigned long long Id; } NVSDK_NGX_Handle;

// dlss.dll 导出签名 (NGX SDK 2.x/3.x 生产库)
typedef NVSDK_NGX_Result (*PFN_NGX_D3D11_Init)(
    NVSDK_NGX_ApplicationId appId, const wchar_t* appDataPath,
    ID3D11Device* device, const void* featureInfo,
    NVSDK_NGX_Version sdkVersion, void* privData);
typedef NVSDK_NGX_Result (*PFN_NGX_D3D11_Shutdown)(ID3D11Device* device);
typedef NVSDK_NGX_Result (*PFN_NGX_D3D11_GetCapabilityParameters)(
    ID3D11Device* device, NVSDK_NGX_Parameter** params);
typedef NVSDK_NGX_Result (*PFN_NGX_D3D11_CreateFeature)(
    ID3D11Device* device, NVSDK_NGX_Feature featureId, void* privData,
    NVSDK_NGX_Handle** outHandle);
typedef NVSDK_NGX_Result (*PFN_NGX_D3D11_ReleaseFeature)(
    NVSDK_NGX_Handle* handle);
typedef NVSDK_NGX_Result (*PFN_NGX_D3D11_EvaluateFeature)(
    ID3D11DeviceContext* ctx, NVSDK_NGX_Handle* handle,
    const NVSDK_NGX_Parameter* params, void* callback, void* callbackPayload);

// NGX 版本: (主版本<<32)|(次版本<<16) — 3.1.0 生产库接口布局
#define FCC_NGX_SDK_VERSION ((NVSDK_NGX_Version)(3ULL << 32 | 1ULL << 16))

// ============================================================================
// 插件状态
// ============================================================================
namespace {

const FccHostApi* s_fccHost = nullptr;
HMODULE s_dlss = nullptr;
PFN_NGX_D3D11_Init s_ngxInit = nullptr;
PFN_NGX_D3D11_Shutdown s_ngxShutdown = nullptr;
PFN_NGX_D3D11_GetCapabilityParameters s_ngxGetCaps = nullptr;
PFN_NGX_D3D11_CreateFeature s_ngxCreateFeature = nullptr;
PFN_NGX_D3D11_ReleaseFeature s_ngxReleaseFeature = nullptr;
PFN_NGX_D3D11_EvaluateFeature s_ngxEvaluate = nullptr;

ID3D11Device* s_device = nullptr;
ID3D11DeviceContext* s_ctx = nullptr;
NVSDK_NGX_Handle* s_feature = nullptr;
NVSDK_NGX_Parameter* s_params = nullptr;
ID3D11Texture2D* s_mvTex = nullptr;       // 全零运动矢量 (静态内容=正确值)
int s_mvW = 0, s_mvH = 0;
char s_status[256] = "未初始化";
bool s_active = false;                    // feature 就绪, 回调已注册
float s_sharpness = 0.0f;

void setStatus(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf_s(s_status, sizeof(s_status), _TRUNCATE, fmt, ap);
    va_end(ap);
    if (s_fccHost && s_fccHost->log) s_fccHost->log("[dlss] %s\n", s_status);
}

// s_status 安全嵌入 JSON 字符串值 (引号/反斜杠/控制字符转义)
const char* jsonEscapeStatus() {
    static char esc[512];
    const char* src = s_status;
    char* dst = esc;
    char* end = esc + sizeof(esc) - 6;
    while (*src && dst < end) {
        char c = *src++;
        if (c == '"' || c == '\\') { *dst++ = '\\'; *dst++ = c; }
        else if ((unsigned char)c < 0x20) { *dst++ = ' '; }  // 控制字符无害化
        else *dst++ = c;
    }
    *dst = 0;
    return esc;
}

// 探测 dlss.dll: 插件目录 → exe 目录 → exe\plugins
HMODULE findAndLoadDlss(std::wstring& outPath) {
    const wchar_t* kCandidates[] = { L"dlss.dll", L"plugins\\dlss.dll" };
    wchar_t exeDir[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exeDir, MAX_PATH);
    wchar_t* slash = wcsrchr(exeDir, L'\\');
    if (slash) *slash = 0;
    for (const wchar_t* rel : kCandidates) {
        std::wstring p = std::wstring(exeDir) + L"\\" + rel;
        HMODULE h = LoadLibraryW(p.c_str());
        if (h) { outPath = p; return h; }
    }
    // 进程工作目录 (开发环境)
    HMODULE h = LoadLibraryW(L"dlss.dll");
    if (h) { outPath = L"dlss.dll (cwd)"; return h; }
    return nullptr;
}

bool resolveExports() {
    s_ngxInit = (PFN_NGX_D3D11_Init)GetProcAddress(s_dlss, "NVSDK_NGX_D3D11_Init");
    s_ngxShutdown = (PFN_NGX_D3D11_Shutdown)GetProcAddress(s_dlss, "NVSDK_NGX_D3D11_Shutdown");
    s_ngxGetCaps = (PFN_NGX_D3D11_GetCapabilityParameters)GetProcAddress(
        s_dlss, "NVSDK_NGX_D3D11_GetCapabilityParameters");
    s_ngxCreateFeature = (PFN_NGX_D3D11_CreateFeature)GetProcAddress(
        s_dlss, "NVSDK_NGX_D3D11_CreateFeature");
    s_ngxReleaseFeature = (PFN_NGX_D3D11_ReleaseFeature)GetProcAddress(
        s_dlss, "NVSDK_NGX_D3D11_ReleaseFeature");
    s_ngxEvaluate = (PFN_NGX_D3D11_EvaluateFeature)GetProcAddress(
        s_dlss, "NVSDK_NGX_D3D11_EvaluateFeature");
    return s_ngxInit && s_ngxShutdown && s_ngxCreateFeature &&
           s_ngxReleaseFeature && s_ngxEvaluate;
}

void ensureMotionVectorTex(int w, int h) {
    if (s_mvTex && s_mvW == w && s_mvH == h) return;
    if (s_mvTex) { s_mvTex->Release(); s_mvTex = nullptr; }
    // 运动矢量格式: RG16F (每像素 2×half)
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = w > 4 ? w / 4 : w;   // 低分辨率 MV (DLSS 允许 1/4 尺寸)
    td.Height = h > 4 ? h / 4 : h;
    td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R16G16_FLOAT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (SUCCEEDED(s_device->CreateTexture2D(&td, nullptr, &s_mvTex))) {
        s_mvW = w; s_mvH = h;
        // 内容默认零 (静态内容 = 零运动矢量 = 物理正确)
    }
}

// v39 upscaler 回调 — 渲染线程同步调用
bool upscaleCb(void* device, void* context, void* srcTex, void* dstTex,
               int sw, int sh, int dw, int dh, bool reset) {
    if (!s_active || !s_feature || !s_params || !s_ngxEvaluate || !s_mvTex)
        return false;
    if (sw != dw || sh != dh) {
        // 目前仅 DLAA 同分辨率模式; 超分待 renderScale 管线
        return false;
    }
    ensureMotionVectorTex(sw, sh);
    s_params->Set("Color", (void*)srcTex);
    s_params->Set("Output", (void*)dstTex);
    s_params->Set("MotionVectors", (void*)s_mvTex);
    s_params->Set("Reset", reset ? 1 : 0);
    s_params->Set("Jitter_Offset_X", 0.0f);
    s_params->Set("Jitter_Offset_Y", 0.0f);
    s_params->Set("Sharpness", s_sharpness);
    s_params->Set("Width", (unsigned int)sw);
    s_params->Set("Height", (unsigned int)sh);
    NVSDK_NGX_Result r = s_ngxEvaluate((ID3D11DeviceContext*)context,
                                       s_feature, s_params, nullptr, nullptr);
    if (r != NVSDK_NGX_Result_Success) {
        // 驱动侧失败 (显存/WDDM 整理期等): 本帧回退内置 FXAA, 不禁用
        return false;
    }
    return true;
}

// DLSS RPC 域桥: status / set_sharpness / off / on
const char* rpcBridge(const char* domain, const char* op, const char* jsonArgs) {
    static char buf[512];
    if (strcmp(domain, "dlss") != 0) return nullptr;
    if (!strcmp(op, "status")) {
        _snprintf_s(buf, sizeof(buf), _TRUNCATE,
                    "{\"active\":%s,\"status\":\"%s\",\"sharpness\":%.2f}",
                    s_active ? "true" : "false", jsonEscapeStatus(), s_sharpness);
        return buf;
    }
    if (!strcmp(op, "set_sharpness")) {
        // jsonArgs 为宿主 dump 的 JSON 对象 {"value":0.5}
        if (jsonArgs) {
            const char* p = strstr(jsonArgs, "\"value\"");
            if (p) {
                p = strchr(p + 7, ':');
                float v = 0.0f;
                if (p && sscanf(p + 1, "%f", &v) == 1) {
                    if (v < 0) v = 0; if (v > 1) v = 1;
                    s_sharpness = v;
                }
            }
        }
        _snprintf_s(buf, sizeof(buf), _TRUNCATE, "{\"sharpness\":%.2f}", s_sharpness);
        return buf;
    }
    if (!strcmp(op, "off")) {
        if (s_fccHost && s_fccHost->version >= 39 && s_fccHost->register_upscaler) {
            s_fccHost->register_upscaler(nullptr);
            s_active = false;
            setStatus("已停用 (内置 FXAA 接管)");
        }
        _snprintf_s(buf, sizeof(buf), _TRUNCATE, "{\"active\":false}");
        return buf;
    }
    if (!strcmp(op, "on")) {
        if (s_feature && s_fccHost && s_fccHost->version >= 39 &&
            s_fccHost->register_upscaler) {
            s_fccHost->register_upscaler(upscaleCb);
            s_active = true;
            setStatus("已启用 (DLAA)");
        }
        _snprintf_s(buf, sizeof(buf), _TRUNCATE, "{\"active\":%s}", s_active ? "true" : "false");
        return buf;
    }
    return nullptr;
}

} // namespace

// ============================================================================
// Plugin entry
// ============================================================================
static bool dlssInit(const FccHostApi* host) {
    s_fccHost = host;
    if (!host) return false;

    // RPC 域注册 (dlss/status 等查询)
    if (host->version >= 37 && host->rpc_register_domains)
        host->rpc_register_domains("dlss", "dlss", rpcBridge);

    // D3D 设备
    if (host->version >= 4 && host->get_dx11_device) {
        host->get_dx11_device((void**)&s_device, (void**)&s_ctx);
    }
    if (!s_device || !s_ctx) {
        setStatus("无 D3D11 设备 (DX11 渲染未激活)");
        return true;   // 常驻, 状态可查
    }

    // dlss.dll 探测
    std::wstring dllPath;
    s_dlss = findAndLoadDlss(dllPath);
    if (!s_dlss) {
        char pathA[MAX_PATH] = {};
        WideCharToMultiByte(CP_UTF8, 0, dllPath.c_str(), -1, pathA, sizeof(pathA),
                            nullptr, nullptr);
        setStatus("未找到 dlss.dll — 放到 fcc.exe 目录或 plugins 目录 "
                  "(来源: 支持 DLSS 的游戏目录 / NVIDIA NGX SDK)");
        if (host->ui_show_toast)
            host->ui_show_toast("DLSS插件: 未找到 dlss.dll, 见 dlss/status");
        return true;   // 常驻等待用户放置
    }
    if (!resolveExports()) {
        setStatus("dlss.dll 导出缺失 (非 NGX 生产库?)");
        FreeLibrary(s_dlss); s_dlss = nullptr;
        return true;
    }

    // AppID (NVIDIA 签名白名单): config.window.dlssAppId 优先, 环境变量 FCC_DLSS_APPID 次之
    NVSDK_NGX_ApplicationId appId = 0;
    if (host->config_get_int)
        appId = (NVSDK_NGX_ApplicationId)host->config_get_int("config.window.dlssAppId");
    if (appId == 0) {
        char b[32] = {};
        if (GetEnvironmentVariableA("FCC_DLSS_APPID", b, sizeof(b)) && b[0])
            appId = _strtoui64(b, nullptr, 10);
    }

    // NGX 初始化 (appDataPath: exe 目录)
    wchar_t exeDir[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exeDir, MAX_PATH);
    wchar_t* slash = wcsrchr(exeDir, L'\\');
    if (slash) *slash = 0;
    NVSDK_NGX_Result r = s_ngxInit(appId, exeDir, s_device, nullptr,
                                   FCC_NGX_SDK_VERSION, nullptr);
    if (r != NVSDK_NGX_Result_Success) {
        setStatus("NGX Init 失败 (0x%llX) — 需 RTX GPU + 驱动 + AppID 签名",
                  (unsigned long long)r);
        FreeLibrary(s_dlss); s_dlss = nullptr;
        return true;   // 回退内置 FXAA, 常驻可查
    }

    // 能力参数 + DLAA feature 创建
    if (s_ngxGetCaps) {
        NVSDK_NGX_Parameter* caps = nullptr;
        if (s_ngxGetCaps(s_device, &caps) == NVSDK_NGX_Result_Success && caps)
            s_params = caps;
    }
    if (!s_params) {
        setStatus("GetCapabilityParameters 失败");
        return true;
    }
    // DLSS 创建参数: 输入尺寸=屏幕(DLAA 同分辨率), 模式=DLAA
    int w = 1920, h = 1080;
    if (s_fccHost->viewer_get_screen_size) s_fccHost->viewer_get_screen_size(&w, &h);
    s_params->Set("DLSS_Feature_Create_Input_Width", (unsigned int)w);
    s_params->Set("DLSS_Feature_Create_Input_Height", (unsigned int)h);
    s_params->Set("Width", (unsigned int)w);
    s_params->Set("Height", (unsigned int)h);
    s_params->Set("DLSS_Feature_Create_Flags", (int)0);   // LDR, 非抖动 MV
    s_params->Set("DLSS_Mode", (int)NVSDK_NGX_DLSS_Mode_DLAA);

    NVSDK_NGX_Handle* handle = nullptr;
    r = s_ngxCreateFeature(s_device, NVSDK_NGX_Feature_DLSS, nullptr, &handle);
    if (r != NVSDK_NGX_Result_Success || !handle) {
        setStatus("CreateFeature(DLAA) 失败 (0x%llX) — 无 AppID 签名时 "
                  "NVIDIA 驱动会拒绝; FCC_DLSS_APPID 可配置",
                  (unsigned long long)r);
        if (s_ngxShutdown) s_ngxShutdown(s_device);
        FreeLibrary(s_dlss); s_dlss = nullptr;
        return true;
    }
    s_feature = handle;

    // 激活: 注册 upscaler (自动设置 — 无需用户任何配置, AA 自动升级)
    if (host->version >= 39 && host->register_upscaler) {
        host->register_upscaler(upscaleCb);
        s_active = true;
        setStatus("DLAA 已激活 (%dx%d, sharpness=%.2f)", w, h, s_sharpness);
        if (host->ui_show_toast) host->ui_show_toast("DLSS: DLAA 已激活 (AI 抗锯齿)");
    } else {
        setStatus("宿主无 v39 upscaler 接口 (需 fcc 1.32.79+)");
    }
    return true;
}

static void dlssShutdown() {
    if (s_fccHost && s_fccHost->version >= 39 && s_fccHost->register_upscaler)
        s_fccHost->register_upscaler(nullptr);
    s_active = false;
    if (s_feature && s_ngxReleaseFeature) {
        s_ngxReleaseFeature(s_feature);
        s_feature = nullptr;
    }
    if (s_dlss && s_ngxShutdown && s_device)
        s_ngxShutdown(s_device);
    if (s_mvTex) { s_mvTex->Release(); s_mvTex = nullptr; }
    if (s_dlss) { FreeLibrary(s_dlss); s_dlss = nullptr; }
    s_device = nullptr; s_ctx = nullptr;
}

static const FccPluginApi s_api = {
    /* version    */ FCC_PLUGIN_API_VERSION,
    /* category   */ FCC_CAT_RENDERER,
    /* name       */ "dlss",
    /* description*/ "NVIDIA DLSS/DLAA AI抗锯齿 (自动替代FXAA; 需自备dlss.dll)",
    /* init       */ dlssInit,
    /* shutdown   */ dlssShutdown,
    /* update     */ nullptr,
    /* funcs      */ nullptr,
    /* handle_command */ nullptr,
    /* reserved   */ {},
};

// 导出: extern "C"同签名行 + linker pragma (webm插件同款;
// __declspec(dllexport)分行写法会触发 MSVC C2375 链接判定差异)
extern "C" const FccPluginApi* fcc_plugin_get_api(void) {
    return &s_api;
}
#pragma comment(linker, "/export:fcc_plugin_get_api")
