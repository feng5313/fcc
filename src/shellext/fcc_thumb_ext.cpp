// ============================================================================
// fcc_thumb_ext.cpp — Windows 资源管理器缩略图 Shell 扩展
// ============================================================================
// FccThumb.dll: IThumbnailProvider COM 组件。轻量设计（运行于 explorer 进程）:
//   1. 读 <dir>\.fcc_cache\<完整文件名>.jpg|.avif（mtime >= 源文件，与 fcc 应用
//      内缩略图缓存同规则）→ WIC 解码 → 缩放 → HBITMAP
//   2. 缓存 miss/过期 → 派生 <dll目录>\FanSeeSee.exe --gen-thumb（无头生成,
//      写回 .fcc_cache）→ ★完全非阻塞: 不等待生成进程, 立即返回无图;
//      gen 写完缓存后 touchSourceFile+SHChangeNotify → Explorer 自动失效重取
//      并发限流: 命名信号量 Local\FccThumbGenSem (2 并发), 零等待取槽,
//      满则本次跳过; 清理线程待进程退出释放槽位（风主令: 严禁拖慢 explorer）
//   3. WIC 解码 .jpg 系统必然可用; .avif 需 AV1 编解码器（--gen-thumb 恒补
//      写 .jpg, 保证 explorer 侧稳定出图）
// 注册: DllRegisterServer/DllUnregisterServer — HKLM 优先（Win11 24H2 下
//   per-user HKCU COM 服务器激活无效, COM 只认 HKLM; 需提升的 regsvr32 调用）,
//   无 HKLM 权限时回退 HKCU（旧 Windows 的 per-user COM 兼容）:
//   CLSID + <ext>\shellex\{BB2E617C-0920-11d1-9A0B-00C04FC2D6C1}
//   + SystemFileAssociations + Approved 列表。
// ============================================================================
#ifdef _MSC_VER
#pragma warning(disable : 4100)  // unreferenced formal parameter (COM 接口)
#endif

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <shlwapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <thumbcache.h>
#include <wincodec.h>
#include <ocidl.h>    // IPersistFile (shell 无流接口时回退调用 Load(完整路径))
#include <servprov.h> // IServiceProvider
#include <shellapi.h> // (#3355) ExtractIconExW fcc 图标占位位图

#include <new>
#include <cstdarg>
#include <cstdio>
#include <string>
#include <vector>
#include <mutex>    // (#3355) 缩略图生成请求队列同步

#include <cstring>
#include "../app_names.h"  // #3494: 主程序产物名(零依赖 constexpr)

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "uuid.lib")



// {E357FCCD-A995-4576-B01F-234630154E96} = IThumbnailProvider 关联键
static const wchar_t* kThumbProviderKey =
    L"{E357FCCD-A995-4576-B01F-234630154E96}";
// {BB2E617C-0920-11d1-9A0B-00C04FC2D6C1} = IExtractImage 关联键（★DarkThumbs
// 方案: 此契约下 shell 调 IPersistFile::Load(完整路径) + IExtractImage::Extract
// → 源目录 .fcc_cache 成立; IThumbnailProvider 契约只给裸名流, 无路径）
static const wchar_t* kExtractImageKey =
    L"{BB2E617C-0920-11d1-9A0B-00C04FC2D6C1}";

// fcc 缩略图提供者 CLSID（本 DLL 唯一 COM 类）
// {4E8A2C71-6B3F-4D9E-9A45-2F7C81D0E5B3}
static const CLSID CLSID_FccThumbnailProvider = {
    0x4E8A2C71, 0x6B3F, 0x4D9E, {0x9A, 0x45, 0x2F, 0x7C, 0x81, 0xD0, 0xE5, 0xB3}};
static const wchar_t* kClsidStr = L"{4E8A2C71-6B3F-4D9E-9A45-2F7C81D0E5B3}";
static const wchar_t* kFriendlyName = L"fcc Thumbnail Provider";

// fcc 支持的缩略图格式全集（与 ImageList 扩展名同步; 视频/音乐/
// webm 也显示 — 即使 Windows 有原生处理器, 显式 <ext>\shellex 键优先生效）
static const wchar_t* kThumbExts[] = {
    // 3D 模型（最高价值: 系统从不显示缩略图）
    L".fbx", L".glb", L".gltf",
    // 图像格式: Windows 无内建解码缩略图
    L".tga", L".pcx", L".ora", L".svg", L".cur", L".ani", L".xcur",
    L".avif", L".webp", L".fcc",
    // (#13677) 系统原生支持缩略图的位图格式也接管: fcc 有未烘焙特效(调光调色/
    // 滤镜/美颜等 sidecar 参数)时由 fcc 生成带特效缩略图; 无特效则 DLL 直接
    // WIC 解码源文件出图（与系统原生一致，不派生进程）
    L".jpg", L".jpeg", L".png", L".bmp", L".tif", L".tiff",
    // Photoshop 图层文档（Windows 无内建缩略图; psd_sdk 解码）
    L".psd", L".psb",
    // RAW 数码底片（LibRaw; 与 image_list.cpp imageExtensions 同步）
    L".crw", L".cr2", L".cr3", L".nef", L".nrw", L".arw", L".srf", L".sr2",
    L".dng", L".raf", L".orf", L".rw2", L".raw", L".pef", L".ptx", L".kdc",
    L".dcr", L".mrw", L".srw", L".x3f", L".erf", L".3fr", L".fff", L".iiq",
    L".rwl", L".mos",
    // 视频（全集, 含系统原生类型）
    L".mp4", L".mkv", L".avi", L".mov", L".wmv", L".webm", L".m4v",
    L".mpg", L".mpeg", L".ts", L".m2ts", L".mts", L".vob", L".3gp",
    L".flv", L".ogv",
    // 音乐（全集; .cue 文本清单无缩略图价值除外）
    L".mp3", L".flac", L".ogg", L".oga", L".m4a", L".wma", L".aac",
    L".ac3", L".dts", L".alac", L".caf", L".aiff", L".aif", L".amr",
    L".mid", L".midi", L".wav", L".ape", L".mka", L".opus",
};

// ---- 生成进程并发参数（#3355 完全非阻塞）----
static const int kMaxConcurrentGen = 2;        // 同时运行的 fcc.exe 生成进程数（零等待取槽, 满则跳过）
static const DWORD kGenCleanupWaitMs = 120000; // 清理线程等待上限（防进程挂起永久泄漏槽位）

HINSTANCE g_hinst = nullptr;
static LONG g_objCount = 0;
static LONG g_lockCount = 0;

// ============================================================================
// 缓存路径（与 plugin_host.cpp thumbWorker / thumb_gen_cli.cpp 同规则）
// ============================================================================
static std::wstring sanitizeStem(const std::wstring& fn) {
    std::wstring s = fn;
    for (auto& c : s)
        if (c == L':' || c == L'*' || c == L'?' || c == L'"' || c == L'<' ||
            c == L'>' || c == L'|')
            c = L'_';
    return s;
}

static void cachePathsFor(const std::wstring& filePath, std::wstring& jpgPath,
                          std::wstring& avifPath) {
    size_t slash = filePath.find_last_of(L"/\\");
    std::wstring dir = (slash != std::wstring::npos) ? filePath.substr(0, slash) : L".";
    std::wstring fn = (slash != std::wstring::npos) ? filePath.substr(slash + 1) : filePath;
    // (#2608) 键=完整文件名(含扩展名): <stem>.jpg 会与同 stem 的源目录真实
    // 图片及其 sidecar(.fcc.json)碰撞(test.mp4 封面 ↔ test.jpg 图片)
    std::wstring stem = sanitizeStem(fn);
    jpgPath = dir + L"\\.fcc_cache\\" + stem + L".jpg";
    avifPath = dir + L"\\.fcc_cache\\" + stem + L".avif";
}

// 文件 mtime（100ns ticks），不可读返回 false
static bool fileMtimeW(const std::wstring& path, ULONGLONG& out) {
    WIN32_FILE_ATTRIBUTE_DATA fa = {};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa)) return false;
    out = (((ULONGLONG)fa.ftLastWriteTime.dwHighDateTime) << 32) | fa.ftLastWriteTime.dwLowDateTime;
    return true;
}

// 特效参数 sidecar 路径: {dir}\.fcc_cache\{文件名}.fcc.json（editor::saveAdjustDataForPath
// / OverlayState::saveToJson 同规则 — 含 adjust/particles/physics/weather/settings）
static std::wstring sidecarPathFor(const std::wstring& srcPath) {
    size_t slash = srcPath.find_last_of(L"/\\");
    std::wstring dir = (slash != std::wstring::npos) ? srcPath.substr(0, slash) : L".";
    std::wstring fn = (slash != std::wstring::npos) ? srcPath.substr(slash + 1) : srcPath;
    return dir + L"\\.fcc_cache\\" + fn + L".fcc.json";
}

// 缩略图缓存路径集合（源目录 .fcc_cache + %TEMP% 回退 + sidecar）→ GetDateStamp 取最大 mtime
static void cacheCandidates(const std::wstring& srcPath, std::wstring& jpgPath,
                            std::wstring& avifPath, std::wstring& tmpJpg,
                            std::wstring& sidecar) {
    cachePathsFor(srcPath, jpgPath, avifPath);
    sidecar = sidecarPathFor(srcPath);
    tmpJpg.clear();
    wchar_t td[MAX_PATH] = {};
    if (GetTempPathW(MAX_PATH, td)) {
        std::wstring fn = jpgPath;
        size_t slash = fn.find_last_of(L"/\\");
        if (slash != std::wstring::npos) fn = fn.substr(slash + 1);
        tmpJpg = std::wstring(td) + L".fcc_cache\\" + fn;
    }
}

// (#13677) 系统原生可解码的位图扩展名（jpg/png/bmp/tiff）— 无 fcc 特效时直解出图
static bool isNativeBitmapExt(const std::wstring& path) {
    size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring::npos) return false;
    std::wstring e = path.substr(dot);
    for (auto& c : e)
        if (c >= L'A' && c <= L'Z') c = (wchar_t)(c - L'A' + L'a');
    return e == L".jpg" || e == L".jpeg" || e == L".png" || e == L".bmp" ||
           e == L".tif" || e == L".tiff";
}

// (#13677/#13686) sidecar 是否含“决定画面但未烘焙进源像素”的显示状态: adjust(调色/滤镜/
// 美颜) / rotation(看图旋转, 非0) / flipH(true) / particles / weather / ripple / curves /
// physics / airwave / shadow(粒子·天气·水波·矢量·布料·声波·阴影只在 GPU 合成帧里)。
// 命中 → 禁止 WIC 直解原始像素, 必须派生 --gen-thumb 走 CPU 效果链 + 旋转。
// 整文件读入(≤2MB)后按键名+值判定，避免分块重叠漏判。
static bool sidecarHasVisualState(const std::wstring& srcPath) {
    std::wstring sidecar = sidecarPathFor(srcPath);
    HANDLE h = CreateFileW(sidecar.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    std::string s;
    BYTE buf[4096];
    DWORD got = 0;
    for (int iter = 0; iter < 512; iter++) {   // 上限 2MB
        if (!ReadFile(h, buf, sizeof(buf), &got, nullptr) || got == 0) break;
        s.append((const char*)buf, got);
        if (got < sizeof(buf)) break;   // EOF
        if (s.size() >= 2u * 1024u * 1024u) break;
    }
    CloseHandle(h);
    if (s.empty()) return false;

    auto skipWs = [&](size_t i) {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) i++;
        return i;
    };
    auto has = [&](const char* key) { return s.find(key) != std::string::npos; };
    // (#4024) curve OverlayState::saveToJson 写的 curves(矢量曲线) / physics(布料 sb*/风
    // wind*，active=false 时 erase) / airwave(声波) / settings(shadow 阴影/sw* 声波) 与
    // adjust/particles/weather/ripple 同属"只在 GPU 合成帧里"的显示状态 — 必须一并识别，
    // 否则 WIC 直解原始像素把无特效原图固化进 Explorer thumbcache 覆盖 FB 特效缩略图。
    if (has("\"adjust\"") || has("\"particles\"") || has("\"weather\"") || has("\"ripple\"") ||
        has("\"curves\"") || has("\"physics\"") || has("\"airwave\"") || has("\"shadow\""))
        return true;

    // "rotation": <度数> — 归一化后非 0 才需旋转（0/360 = 原样）
    size_t pos = s.find("\"rotation\"");
    if (pos != std::string::npos) {
        pos = skipWs(pos + 10);
        if (pos < s.size() && s[pos] == ':') {
            pos = skipWs(pos + 1);
            double v = 0.0, frac = 0.1;
            bool neg = false;
            if (pos < s.size() && (s[pos] == '-' || s[pos] == '+')) { neg = (s[pos] == '-'); pos++; }
            while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') {
                v = v * 10.0 + (double)(s[pos] - '0'); pos++;
            }
            if (pos < s.size() && s[pos] == '.') {
                pos++;
                while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') {
                    v += (double)(s[pos] - '0') * frac; frac *= 0.1; pos++;
                }
            }
            if (neg) v = -v;
            while (v >= 360.0) v -= 360.0;
            while (v <= -360.0) v += 360.0;
            if (v != 0.0) return true;
        }
    }
    // "flipH": true → 需水平镜像（saveToJson 只在 true 时写该键）
    pos = s.find("\"flipH\"");
    if (pos != std::string::npos) {
        pos = skipWs(pos + 7);
        if (pos < s.size() && s[pos] == ':') {
            pos = skipWs(pos + 1);
            if (pos + 4 <= s.size() && s.compare(pos, 4, "true") == 0) return true;
        }
    }
    return false;
}

// ============================================================================
// WIC 解码 + 缩放 → 32bpp top-down HBITMAP
// ============================================================================
static HBITMAP decodeToHBITMAP(const std::wstring& path, int maxDim) {
    // 声明全部前置: goto 只前跳到 done, 不跨越任何初始化
    HBITMAP hbmp = nullptr;
    IWICImagingFactory* factory = nullptr;
    IWICBitmapDecoder* decoder = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICBitmapScaler* scaler = nullptr;
    IWICFormatConverter* converter = nullptr;
    IWICBitmapSource* source = nullptr;
    UINT w = 0, h = 0, tw = 0, th = 0, dstW = 0, dstH = 0, stride = 0;
    WICRect rc = {0, 0, 0, 0};
    void* bits = nullptr;
    BITMAPINFO bmi = {};
    HDC hdc = nullptr;
    HRESULT hr = S_OK;
    double s = 0.0;
    try {
        hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                              IID_PPV_ARGS(&factory));
        if (FAILED(hr) || !factory) return nullptr;
        hr = factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                                WICDecodeMetadataCacheOnDemand, &decoder);
        if (FAILED(hr) || !decoder) goto done;
        hr = decoder->GetFrame(0, &frame);
        if (FAILED(hr) || !frame) goto done;
        if (FAILED(frame->GetSize(&w, &h)) || w == 0 || h == 0) goto done;

        tw = w; th = h;
        if (maxDim > 0 && (w > (UINT)maxDim || h > (UINT)maxDim)) {
            s = (w >= h) ? (double)maxDim / w : (double)maxDim / h;
            tw = (UINT)(w * s + 0.5);
            th = (UINT)(h * s + 0.5);
            if (tw == 0) tw = 1;
            if (th == 0) th = 1;
        }

        source = frame;
        if (tw != w || th != h) {
            if (FAILED(factory->CreateBitmapScaler(&scaler))) goto done;
            if (FAILED(scaler->Initialize(frame, tw, th, WICBitmapInterpolationModeFant)))
                goto done;
            source = scaler;
        }
        if (FAILED(factory->CreateFormatConverter(&converter))) goto done;
        if (FAILED(converter->Initialize(source, GUID_WICPixelFormat32bppBGRA,
                                         WICBitmapDitherTypeNone, nullptr, 0.0,
                                         WICBitmapPaletteTypeCustom)))
            goto done;

        converter->GetSize(&dstW, &dstH);
        if (dstW == 0 || dstH == 0) goto done;

        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = (LONG)dstW;
        bmi.bmiHeader.biHeight = -(LONG)dstH;  // top-down
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        hdc = GetDC(nullptr);
        hbmp = CreateDIBSection(hdc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        ReleaseDC(nullptr, hdc);
        hdc = nullptr;
        if (!hbmp || !bits) {
            if (hbmp) { DeleteObject(hbmp); hbmp = nullptr; }
            goto done;
        }
        stride = dstW * 4;
        rc.X = 0; rc.Y = 0; rc.Width = (INT)dstW; rc.Height = (INT)dstH;
        hr = converter->CopyPixels(&rc, stride, stride * dstH, (BYTE*)bits);
        if (FAILED(hr)) {
            DeleteObject(hbmp);
            hbmp = nullptr;
        }
    } catch (...) {
        if (hdc) ReleaseDC(nullptr, hdc);
        if (hbmp) { DeleteObject(hbmp); hbmp = nullptr; }
    }
done:
    if (converter) converter->Release();
    if (scaler) scaler->Release();
    if (frame) frame->Release();
    if (decoder) decoder->Release();
    if (factory) factory->Release();
    return hbmp;
}

static std::wstring dllDirW();  // 前向声明(fccIconHBITMAP/trySpawnGen 使用, 定义见派生段)
static std::wstring mainExeInDllDir();  // (#3494) 前向声明(同上)

// ============================================================================
// (#3355) fcc 图标占位位图 — 缓存 miss 时立即返回（非阻塞占位图）
// 从 <dll目录>\FanSeeSee.exe 提取应用图标 → 缩放为 cx×cx 32bpp top-down HBITMAP。
// 图标句柄进程级缓存(DLL 常驻 explorer, 仅提取一次); 不透明纯白底(GetThumbnail/
// Extract 按 RGB 解释忽略 alpha, 透明底会显黑)。提取失败返回 nullptr(不出图, E_FAIL)。
// ============================================================================
static HBITMAP fccIconHBITMAP(int cx) {
    static HICON s_icon = nullptr;  // 进程级缓存(null=未提取)
    if (!s_icon) {
        std::wstring exe = mainExeInDllDir();
        HICON hIconLarge = nullptr;
        HICON hIconSmall = nullptr;
        UINT nIcons = exe.empty() ? 0
                                 : ExtractIconExW(exe.c_str(), 0, &hIconLarge, &hIconSmall, 1);
        if (nIcons > 0 && hIconLarge) s_icon = hIconLarge;  // 大图标句柄进程级缓存
        if (hIconSmall) DestroyIcon(hIconSmall);            // 小图标不用, 即释
    }
    if (!s_icon || cx <= 0) return nullptr;

    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = cx;
    bmi.bmiHeader.biHeight = -cx;  // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HDC hdc = GetDC(nullptr);
    HBITMAP hbmp = CreateDIBSection(hdc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, hdc);
    if (!hbmp || !bits) {
        if (hbmp) DeleteObject(hbmp);
        return nullptr;
    }
    memset(bits, 0xFF, (size_t)cx * cx * 4);  // 不透明纯白底(GetThumbnail/Extract 按 RGB 解释忽略 alpha, 透明底会显黑)
    HDC mem = CreateCompatibleDC(nullptr);
    if (!mem) {
        DeleteObject(hbmp);
        return nullptr;
    }
    HGDIOBJ old = SelectObject(mem, hbmp);
    DrawIconEx(mem, 0, 0, s_icon, cx, cx, 0, nullptr, DI_NORMAL);  // 图标缩放至 cx×cx
    SelectObject(mem, old);
    DeleteDC(mem);
    return hbmp;
}

// ============================================================================
// fcc.exe --gen-thumb 派生（#3355 完全非阻塞: 零等待取槽 + fire-and-forget）
// ============================================================================
static std::wstring dllDirW() {
    wchar_t buf[1024] = {};
    DWORD n = GetModuleFileNameW(g_hinst, buf, 1024);
    if (n == 0 || n >= 1024) return L"";
    std::wstring s(buf, n);
    size_t p = s.find_last_of(L'\\');
    return (p != std::wstring::npos) ? s.substr(0, p) : L"";
}

// (#3494) DLL 同目录的主程序: 优先 FanSeeSee.exe; 仅旧版布局(改名前, 无
// FanSeeSee.exe)回退 fcc.exe — 覆盖安装窗口期 explorer 内可能仍是旧版 DLL,
// 升级后 fcc.exe 是命令行代理(CONSOLE 子系统), 不能拿它派生 --gen-thumb。
static std::wstring mainExeInDllDir() {
    std::wstring dir = dllDirW();
    if (dir.empty()) return L"";
    std::wstring exe = dir + L"\\" + appname::kMainExeW;
    if (GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES)
        exe = dir + L"\\" + appname::kLegacyMainExeW;
    return exe;
}

// (#3355 自动排队) 缩略图生成请求队列: 缓存 miss 请求入队(去重), 槽位释放时
// 自动 drain — 并发生成进程恒 ≤ kMaxConcurrentGen(信号量限流), 请求绝不丢弃。
// 全部操作发生在 explorer DLL 进程内(单进程), std::mutex 同步即可; 队列仅在
// 槽位满时非空(生成进程活跃, 清理线程存活 → g_lockCount>0 防 DLL 卸载), 无丢失风险。
static std::vector<std::wstring> s_thumbQueue;
static std::mutex s_queueMutex;

static DWORD WINAPI genCleanupThread(LPVOID param);  // 前向声明(trySpawnGen 调用)
static void drainThumbQueue();  // 前向声明(清理线程调用)

// 尝试为 srcPath 派生生成进程(零等待取槽)。true=已派生; false=无槽位(调用方
// 保留队列, 清理线程稍后 drain)或派生失败。
static bool trySpawnGen(const std::wstring& srcPath) {
    std::wstring exe = mainExeInDllDir();
    if (exe.empty()) return false;
    DWORD attr = GetFileAttributesW(exe.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) return false;

    HANDLE sem = CreateSemaphoreW(nullptr, kMaxConcurrentGen, kMaxConcurrentGen,
                                  L"Local\\FccThumbGenSem");
    if (sem) {
        // 零等待取槽: 满则返回 false(保留队列, 清理线程槽位释放后 drain)
        DWORD w = WaitForSingleObject(sem, 0);
        if (w != WAIT_OBJECT_0 && w != WAIT_ABANDONED) {
            CloseHandle(sem);
            return false;
        }
    }

    std::wstring cmd = L"\"" + exe + L"\" --gen-thumb \"" + srcPath +
                       L"\" --thumb-size 256";
    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi = {};
    std::wstring mutableCmd = cmd;
    if (!CreateProcessW(nullptr, &mutableCmd[0], nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        if (sem) {
            ReleaseSemaphore(sem, 1, nullptr);
            CloseHandle(sem);
        }
        return false;
    }
    CloseHandle(pi.hThread);  // 线程句柄无用(只等进程退出)

    // ★完全非阻塞: 不等待生成进程 — Explorer 立即返回占位图标; 生成进程写完
    // 缓存后 touchSourceFile+SHChangeNotify 令 Explorer 自动失效重取(无需 F5)。
    // 清理线程待进程退出释放并发槽位并 drain 队列; g_lockCount 持有防 DLL 卸载。
    HANDLE* h = new (std::nothrow) HANDLE[2]{pi.hProcess, sem};
    if (!h) {
        CloseHandle(pi.hProcess);
        if (sem) {
            ReleaseSemaphore(sem, 1, nullptr);
            CloseHandle(sem);
        }
        return false;
    }
    InterlockedIncrement(&g_lockCount);  // 清理线程存活期防 DLL 卸载
    HANDLE th = CreateThread(nullptr, 0, genCleanupThread, h, 0, nullptr);
    if (th) {
        CloseHandle(th);
        return true;  // 清理线程接管 {hProcess, sem}
    }
    // 清理线程创建失败 → 本线程直接释放槽位(不泄漏; 并发限流暂时放宽)
    InterlockedDecrement(&g_lockCount);
    delete[] h;
    CloseHandle(pi.hProcess);
    if (sem) {
        ReleaseSemaphore(sem, 1, nullptr);
        CloseHandle(sem);
    }
    return false;
}

// (#3355 完全非阻塞) 清理线程: 等生成进程退出 → 释放并发槽位 → drain 队列。
// g_lockCount 在线程存活期持有(DllCanUnloadNow 不放行 DLL 卸载, 防代码段失效)。
// 有界等待防生成进程挂起永久泄漏槽位(超时直接释放, 至多短暂多一个并发)。
static DWORD WINAPI genCleanupThread(LPVOID param) {
    HANDLE* h = (HANDLE*)param;  // [0]=生成进程句柄, [1]=并发信号量(可空)
    WaitForSingleObject(h[0], kGenCleanupWaitMs);
    CloseHandle(h[0]);
    if (h[1]) {
        ReleaseSemaphore(h[1], 1, nullptr);
        CloseHandle(h[1]);
    }
    delete[] h;
    drainThumbQueue();  // 槽位释放 → drain 排队请求(须在解除卸载保护前执行)
    InterlockedDecrement(&g_lockCount);
    return 0;
}

// drain 队列至可用槽位: 逐项零等待取槽, 成功派生即出队; 无槽位则停止(剩余保留
// 队列, 清理线程槽位释放后继续 drain)。调用方持 s_queueMutex。
static void drainThumbQueue() {
    std::lock_guard<std::mutex> lk(s_queueMutex);
    while (!s_thumbQueue.empty()) {
        const std::wstring p = s_thumbQueue.front();
        if (!trySpawnGen(p)) break;  // 无槽位或派生失败 → 保留队列
        s_thumbQueue.erase(s_thumbQueue.begin());
    }
}

// 缓存 miss 入口: 入队(去重) + drain。produceThumb(explorer 请求线程)调用。
static void enqueueThumbRequest(const std::wstring& srcPath) {
    {
        std::lock_guard<std::mutex> lk(s_queueMutex);
        for (const auto& q : s_thumbQueue)
            if (q == srcPath) return;  // 已排队, 不重复
        s_thumbQueue.push_back(srcPath);
    }
    drainThumbQueue();
}

// ============================================================================
// 流 dump 回退（STATSTG.pwcsName 非完整路径时）
// 流内容 dump 到 %TEMP% 临时文件 → 后续按普通文件路径处理（--gen-thumb 按
// 扩展名分发管线）→ 需从魔数推断扩展名; 识别失败返回 nullptr（不出图, 无副作用）
// ============================================================================
static const wchar_t* inferExtFromMagic(const uint8_t* d, size_t n) {
    auto eq = [&](size_t off, const void* sig, size_t len) {
        return n >= off + len && memcmp(d + off, sig, len) == 0;
    };
    // 3D 模型
    if (eq(0, "glTF", 4)) return L".glb";
    if (eq(0, "Kaydara FBX Binary", 18)) return L".fbx";
    // ZIP 容器: .fcc(mimetype image/x-fcp) / .ora(mimetype image/openraster)
    if (eq(0, "PK\x03\x04", 4)) {
        size_t lim = n < 512 ? n : 512;
        for (size_t i = 0; i < lim; ++i) {
            if (eq(i, "image/x-fcp", 11)) return L".fcc";
            if (eq(i, "image/openraster", 16)) return L".ora";
        }
        return nullptr;  // 普通 zip 无法定位管线 → 不出图
    }
    // RIFF 族
    if (eq(0, "RIFF", 4)) {
        if (eq(8, "WEBP", 4)) return L".webp";
        if (eq(8, "ACON", 4)) return L".ani";
        if (eq(8, "WAVE", 4)) return L".wav";
        if (eq(8, "AVI ", 4)) return L".avi";
        return nullptr;
    }
    // ISO-BMFF (ftyp 在 4): avif/3gp/通用 mp4/m4a
    if (eq(4, "ftyp", 4)) {
        if (eq(8, "avif", 4) || eq(8, "avis", 4)) return L".avif";
        if (eq(8, "3gp", 3)) return L".3gp";
        if (eq(8, "M4A", 3)) return L".m4a";
        return L".mp4";  // isom/mp42/qt 等通用
    }
    if (eq(0, "Xcur", 4)) return L".xcur";
    if (eq(0, "FLV", 3)) return L".flv";
    if (eq(0, "\x00\x00\x01\xBA", 4)) return L".vob";  // MPEG-PS
    if (eq(0, "\x00\x00\x01\xB3", 4)) return L".mpeg";  // MPEG-视频序列头
    // MPEG-TS: 188 字节间隔 0x47 同步; m2ts 偏移 4
    if (n >= 189 && d[0] == 0x47 && d[188] == 0x47) return L".ts";
    if (n >= 193 && d[4] == 0x47 && d[192] == 0x47) return L".m2ts";
    // cur: 00 00 02 00（ico=01 00 系统原生）— 必须在 tga 启发式之前
    if (n >= 4 && d[0] == 0 && d[1] == 0 && d[2] == 2 && d[3] == 0)
        return L".cur";
    // tga: 无魔数, 头字段启发（idlen=0, cmap 0/1, 类型 1/2/3/9/10/11/32/33）
    if (n >= 18 && d[0] == 0 && d[1] <= 1 &&
        (d[2] == 1 || d[2] == 2 || d[2] == 3 || d[2] == 9 || d[2] == 10 ||
         d[2] == 11 || d[2] == 32 || d[2] == 33))
        return L".tga";
    // pcx: 0x0A 厂商 + 版本<=5 + 编码<=1 + 每像素位深
    if (n >= 4 && d[0] == 0x0A && d[1] <= 5 && d[2] <= 1 &&
        (d[3] == 1 || d[3] == 4 || d[3] == 8 || d[3] == 24))
        return L".pcx";
    // 音频
    if (eq(0, "fLaC", 4)) return L".flac";
    if (eq(0, "MThd", 4)) return L".mid";
    if (eq(0, "MAC ", 4)) return L".ape";
    if (eq(0, "caff", 4)) return L".caf";
    if (eq(0, "#!AMR", 5)) return L".amr";
    if (eq(0, "FORM", 4) && (eq(8, "AIFF", 4) || eq(8, "AIFC", 4)))
        return L".aiff";
    // ASF (wmv/wma): 头 GUID 75B22630-668E-11CF-A6D6-00AA00B62E5B
    if (eq(0, "\x30\x26\xB2\x75\x8E\x66\xCF\x11", 8)) return L".wmv";
    // EBML(matroska): 前 64 字节内 DocType "webm"/"matroska"
    if (eq(0, "\x1A\x45\xDF\xA3", 4)) {
        size_t lim = n < 64 ? n : 64;
        for (size_t i = 0; i + 4 <= lim; ++i)
            if (memcmp(d + i, "webm", 4) == 0) return L".webm";
        return L".mkv";  // matroska 通用(视频管线)
    }
    if (eq(0, "\x0B\x77", 2)) return L".ac3";
    if (eq(0, "\x7F\xFE\x80\x01", 4)) return L".dts";
    if (eq(0, "ID3", 3)) return L".mp3";
    if (n >= 2 && d[0] == 0xFF && (d[1] & 0xF6) == 0xF0)
        return L".aac";  // ADTS
    if (eq(0, "OggS", 4)) {
        size_t lim = n < 256 ? n : 256;
        bool theora = false, opus = false;
        for (size_t i = 0; i < lim; ++i) {
            if (eq(i, "theora", 6)) theora = true;
            if (eq(i, "OpusHead", 8)) opus = true;
        }
        if (theora) return L".ogv";
        if (opus) return L".opus";
        return L".ogg";  // vorbis → 音频管线
    }
    // 文本类: svg / ascii fbx / gltf(JSON)
    if (n >= 4) {
        size_t lim = n < 1024 ? n : 1024;
        bool isText = true;
        for (size_t i = 0; i < lim; ++i) {
            unsigned char c = d[i];
            if (c == 0 || (c < 0x09) || (c > 0x0D && c < 0x20)) {
                isText = false;
                break;
            }
        }
        if (isText) {
            auto has = [&](const char* needle, size_t len) {
                if (lim < len) return false;
                for (size_t i = 0; i + len <= lim; ++i)
                    if (memcmp(d + i, needle, len) == 0) return true;
                return false;
            };
            if (has("<svg", 4)) return L".svg";
            if (has("FBX", 3)) return L".fbx";  // ascii fbx: ';' 头注释含 FBX
            if (has("\"asset\"", 7)) return L".gltf";
        }
    }
    return nullptr;
}

// ---- 诊断日志（追加 %TEMP%\fccthumb_dbg.log, 封顶 256KB 防膨胀）----
// explorer 内运行的现场证据（pwcsName 实值/缓存命中/派生结果）。
// 默认不生成任何文件(风主令: 安装版不生成诊断日志) — 仅显式设置环境
// 变量 FCC_THUMB_LOG=1 后重启 explorer 才写(诊断指引用), 封顶 256KB。
static void thumbDbgLog(const char* fmt, ...) {
    static int s_enabled = -1;   // -1=env未读, 0=off, 1=on
    if (s_enabled < 0) {
        s_enabled = 0;
        char ev[16];
        // 返回值>缓冲区大小时为截断(值超长), 同样视为非"0"启用
        DWORD evn = GetEnvironmentVariableA("FCC_THUMB_LOG", ev, sizeof(ev));
        if (evn > sizeof(ev) || (evn > 0 && ev[0] != '0')) s_enabled = 1;
    }
    if (!s_enabled) return;
    wchar_t dirW[MAX_PATH] = {};
    if (!GetTempPathW(MAX_PATH, dirW)) return;
    std::wstring p = std::wstring(dirW) + L"fccthumb_dbg.log";
    HANDLE h = CreateFileW(p.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER sz{};
    GetFileSizeEx(h, &sz);
    if (sz.QuadPart > 256 * 1024) {  // 封顶: 丢弃避免 explorer 内无限增长
        CloseHandle(h);
        return;
    }
    char line[1024];
    SYSTEMTIME st{};
    GetLocalTime(&st);
    int n = snprintf(line, sizeof(line), "%02d:%02d:%02d.%03d [pid%lu] ", st.wHour,
                     st.wMinute, st.wSecond, st.wMilliseconds, GetCurrentProcessId());
    va_list ap;
    va_start(ap, fmt);
    int m = vsnprintf(line + n, sizeof(line) - n - 2, fmt, ap);
    va_end(ap);
    if (m < 0) m = 0;
    line[n + m] = '\n';
    line[n + m + 1] = '\0';
    DWORD w = 0;
    WriteFile(h, line, n + m + 1, &w, nullptr);
    CloseHandle(h);
}

// ---- 初始化模式开关 (%TEMP%\fccthumb_mode.txt 单数字, 进程内缓存) ----
// 默认 2 = 不暴露 IInitializeWithStream: IExtractImage 注册键契约下 shell
// 回退 IInitializeWithItem → SIGDN_FILESYSPATH 完整路径 → 源目录 .fcc_cache。
// 0=暴露流接口(流名只有裸文件名, 仅诊断用) 1/3=流初始化返回失败(诊断)。
static int g_initMode = -1;
static int initMode() {
    if (g_initMode < 0) {
        g_initMode = 2;
        wchar_t dir[MAX_PATH] = {};
        if (GetTempPathW(MAX_PATH, dir)) {
            HANDLE h = CreateFileW((std::wstring(dir) + L"fccthumb_mode.txt").c_str(),
                                   GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                                   nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                char b[8] = {};
                DWORD r = 0;
                if (ReadFile(h, b, 4, &r, nullptr) && r > 0) {
                    int v = atoi(b);
                    if (v >= 0 && v <= 3) g_initMode = v;
                }
                CloseHandle(h);
            }
        }
    }
    return g_initMode;
}

// ---- 路径索引: "size\tname\tpath" → shell 裸文件名还原完整路径 ----
// Win11 24H2 shell 只传裸文件名 → 源目录无从得知。
// fcc 应用侧(gen CLI / 预览条 thumbWorker)处理文件时把 name+size → 完整路径
// 写入 %TEMP%\.fcc_cache\paths.idx; DLL 侧查表+尺寸/mtime 双校验还原路径,
// 从而读/写源目录 .fcc_cache(与应用完全共用同一份缓存)。
// OS 自身重名无冲突: 系统 thumbcache 按完整路径哈希键控; 本索引 name+size
// 键 → 同名同尺寸异内容属边缘场景, mtime 校验兜底。
static bool resolvePathFromIndex(const std::wstring& name, ULONGLONG size,
                                 const FILETIME* mtime, std::wstring& outPath) {
    if (name.empty() || name.find_first_of(L"/\\") != std::wstring::npos)
        return false;  // 带路径的名不需要索引
    wchar_t dir[MAX_PATH] = {};
    if (!GetTempPathW(MAX_PATH, dir)) return false;
    HANDLE h = CreateFileW((std::wstring(dir) + L"\\.fcc_cache\\paths.idx").c_str(),
                           GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    std::string data;
    LARGE_INTEGER sz{};
    if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0 && sz.QuadPart < 8 * 1024 * 1024) {
        data.resize((size_t)sz.QuadPart);
        DWORD r = 0;
        if (!ReadFile(h, &data[0], (DWORD)data.size(), &r, nullptr) || r != data.size())
            data.clear();
    }
    CloseHandle(h);
    if (data.empty()) return false;
    // name → utf8 简易比对（索引行: size\thex? 不: size 十进制\tname\tpath）
    char nameA[520];
    int nA = WideCharToMultiByte(CP_UTF8, 0, name.c_str(), -1, nameA,
                                 (int)sizeof(nameA), nullptr, nullptr);
    if (nA <= 1) return false;
    nameA[nA - 1] = 0;
    char sizeA[24];
    snprintf(sizeA, sizeof(sizeA), "%llu", (unsigned long long)size);
    size_t pos = 0;
    bool hit = false;
    while (pos < data.size()) {
        size_t eol = data.find('\n', pos);
        if (eol == std::string::npos) eol = data.size();
        std::string line = data.substr(pos, eol - pos);
        pos = eol + 1;
        size_t t1 = line.find('\t');
        if (t1 == std::string::npos) continue;
        size_t t2 = line.find('\t', t1 + 1);
        if (t2 == std::string::npos) continue;
        if (line.substr(0, t1) != sizeA) continue;
        if (line.substr(t1 + 1, t2 - t1 - 1) != nameA) continue;
        // 命中 → 宽字符路径 + 存在性/尺寸/mtime 校验
        std::string p8 = line.substr(t2 + 1);
        if (p8.empty()) continue;
        wchar_t pw[1030];
        int nw = MultiByteToWideChar(CP_UTF8, 0, p8.c_str(), -1, pw,
                                     (int)(sizeof(pw) / sizeof(wchar_t)));
        if (nw <= 1) continue;
        pw[nw - 1] = 0;
        WIN32_FILE_ATTRIBUTE_DATA fa = {};
        if (!GetFileAttributesExW(pw, GetFileExInfoStandard, &fa)) continue;
        ULONGLONG fs = (((ULONGLONG)fa.nFileSizeHigh) << 32) | fa.nFileSizeLow;
        if (fs != size) continue;
        if (mtime && (mtime->dwLowDateTime != fa.ftLastWriteTime.dwLowDateTime ||
                      mtime->dwHighDateTime != fa.ftLastWriteTime.dwHighDateTime))
            continue;
        outPath = pw;
        hit = true;  // 不 break: 后行覆盖前行(最新写入优先)
    }
    return hit;
}

// ============================================================================
// COM 对象: FccThumbnailProvider
// ============================================================================
class FccThumbnailProvider : public IThumbnailProvider,
                             public IInitializeWithStream,
                             public IInitializeWithFile,
                             public IInitializeWithItem,
                             public IObjectWithSite,
                             public IPersistFile,
                             public IExtractImage2 {
public:
    FccThumbnailProvider() : m_ref(1) { InterlockedIncrement(&g_objCount); }
    ~FccThumbnailProvider() {
        // 流 dump 临时文件尽力清理（生成进程未读完时删除失败 → 留给系统清理）
        if (!m_tempDump.empty()) DeleteFileW(m_tempDump.c_str());
        InterlockedDecrement(&g_objCount);
    }

    // IUnknown
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IThumbnailProvider)) {
            *ppv = static_cast<IThumbnailProvider*>(this);
        } else if (IsEqualIID(riid, IID_IInitializeWithStream)) {
            if (initMode() != 0) {  // 默认不暴露: 逼 shell 走 Item(完整路径)
                *ppv = nullptr;
                return E_NOINTERFACE;
            }
            *ppv = static_cast<IInitializeWithStream*>(this);
        } else if (IsEqualIID(riid, IID_IInitializeWithFile)) {
            *ppv = static_cast<IInitializeWithFile*>(this);
        } else if (IsEqualIID(riid, IID_IInitializeWithItem)) {
            *ppv = static_cast<IInitializeWithItem*>(this);
        } else if (IsEqualIID(riid, IID_IObjectWithSite)) {
            *ppv = static_cast<IObjectWithSite*>(this);
        } else if (IsEqualIID(riid, IID_IPersistFile)) {
            // IExtractImage 契约: shell 经 Load 传入完整路径
            *ppv = static_cast<IPersistFile*>(this);
        } else if (IsEqualIID(riid, IID_IExtractImage) ||
                   IsEqualIID(riid, IID_IExtractImage2)) {
            *ppv = static_cast<IExtractImage2*>(this);
        } else {
            *ppv = nullptr;
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return (ULONG)InterlockedIncrement(&m_ref); }
    STDMETHODIMP_(ULONG) Release() override {
        LONG r = InterlockedDecrement(&m_ref);
        if (r == 0) delete this;
        return (ULONG)r;
    }

    // IInitializeWithStream: Win11 Shell 缩略图管线首选流初始化。
    // ① STATSTG.pwcsName 为完整路径 → 直接用（.fcc_cache 兄弟目录定位+生成）
    // ② 裸文件名(shell COM 代理传 "sample1.mp4" 无目录) → 扩展名已知,
    //    dump 到 %TEMP% 临时文件按名扩展名生成（魔数推断仅兜底无名流）
    // ③ 完全无名 → 魔数推断 dump
    STDMETHODIMP Initialize(IStream* pStream, DWORD) override {
        if (!pStream) return E_INVALIDARG;
        STATSTG st = {};
        HRESULT hr = pStream->Stat(&st, STATFLAG_DEFAULT);
        if (FAILED(hr)) {
            thumbDbgLog("init stream: Stat FAIL 0x%08lX", (unsigned long)hr);
            return E_FAIL;
        }
        std::wstring name = st.pwcsName ? st.pwcsName : L"";
        // 诊断: pwcsName 原样转储(不可打印字符以?显示) — 定位 shell 传名形态
        {
            char buf[512];
            int n = 0;
            for (size_t i = 0; i < name.size() && n < 200; ++i)
                buf[n++] = (name[i] >= 0x20 && name[i] < 0x7F) ? (char)name[i] : '?';
            buf[n] = 0;
            thumbDbgLog("init stream: name<%s> len=%zu size=%llu", buf, name.size(),
                        (unsigned long long)st.cbSize.QuadPart);
        }
        if (st.pwcsName) CoTaskMemFree(st.pwcsName);
        // ★ 探测: shell 包装流是否聚合底层文件流 → IPersistFile::GetCurFile
        // 可直接挖出完整路径（若成功则源目录 .fcc_cache 全链路成立）
        {
            IPersistFile* pf = nullptr;
            if (SUCCEEDED(pStream->QueryInterface(IID_IPersistFile,
                                                  (void**)&pf)) &&
                pf) {
                LPWSTR cur = nullptr;
                HRESULT h2 = pf->GetCurFile(&cur);
                if (SUCCEEDED(h2) && cur && cur[0]) {
                    thumbDbgLog("probe: IPersistFile -> %ls", cur);
                    m_path = cur;
                    CoTaskMemFree(cur);
                    pf->Release();
                    return S_OK;  // 完整路径到手
                }
                thumbDbgLog("probe: IPersistFile GetCurFile FAIL 0x%08lX",
                            (unsigned long)h2);
                pf->Release();
            }
        }
        if (name.size() >= 3 && name[1] == L':' &&
            (name[2] == L'\\' || name[2] == L'/')) {
            m_path = name;
            return S_OK;
        }
        // ★ 路径索引: 裸文件名+尺寸+mtime → 完整路径（fcc 应用侧记录）
        // → 后续全部按真实路径走（源目录 .fcc_cache 读写, 与应用共用）
        {
            std::wstring resolved;
            if (resolvePathFromIndex(name, st.cbSize.QuadPart, &st.mtime,
                                     resolved)) {
                m_path = resolved;
                thumbDbgLog("index: %ls -> %ls", name.c_str(), resolved.c_str());
                return S_OK;
            }
        }
        // 实验模式 1/3: 非路径名直接失败 → 观察 shell 是否回退 Item/File
        if (initMode() == 1) {
            thumbDbgLog("init stream: mode1 -> E_NOTIMPL");
            return E_NOTIMPL;
        }
        if (initMode() == 3) {
            thumbDbgLog("init stream: mode3 -> E_FAIL");
            return E_FAIL;
        }
        return initFromStreamDump(pStream, st.cbSize.QuadPart, name);
    }

    // 流 dump 回退（流式: 分块读→写, 内存恒定 ≤256KB — 巨文件不整读进内存）。
    // 顺序: ①键=名+STATSTG尺寸 → %TEMP% 缓存命中则零读取直接出图;
    // ②扩展名取流名(kThumbExts 内), 无名才读首 64KB 魔数推断;
    // ③流式 dump 到 %TEMP%\<key>.<ext> → gen 写 %TEMP%\.fcc_cache\<key>.jpg。
    // 键稳定 → 后续请求命中①不再 dump。超 512MB/识别失败 → E_FAIL(不出图)。
    HRESULT initFromStreamDump(IStream* pStream, ULONGLONG size,
                               const std::wstring& streamName) {
        if (size == 0 || size > (ULONGLONG)512 * 1024 * 1024) {
            thumbDbgLog("dump: reject size=%llu", (unsigned long long)size);
            return E_FAIL;
        }
        // 键: "fcct_"+裸文件名stem+尺寸hex（gen 侧从 dump 文件名算出同键缓存）
        std::wstring stem = streamName;
        {
            size_t slash = stem.find_last_of(L"/\\");
            if (slash != std::wstring::npos) stem = stem.substr(slash + 1);
            size_t dot = stem.rfind(L'.');
            if (dot != std::wstring::npos && dot > 0) stem.resize(dot);
            stem = sanitizeStem(stem);
        }
        wchar_t szHex[20] = {};
        swprintf(szHex, 20, L"_%08llX", (unsigned long long)size);
        std::wstring key = L"fcct_" + stem + szHex;

        wchar_t tmpDir[MAX_PATH] = {};
        if (!GetTempPathW(MAX_PATH, tmpDir)) return E_FAIL;

        // 扩展名: 流名（shell 代理传裸文件名, 名内扩展名可靠）优先
        std::wstring ext;
        bool extFromName = false;
        {
            size_t slash = streamName.find_last_of(L"/\\");
            std::wstring fn = (slash != std::wstring::npos)
                                  ? streamName.substr(slash + 1) : streamName;
            size_t dot = fn.rfind(L'.');
            if (dot != std::wstring::npos && dot > 0 &&
                fn.find_first_of(L"*?\"<>|", dot) == std::wstring::npos) {
                std::wstring e = fn.substr(dot);
                for (auto& c : e)
                    if (c >= L'A' && c <= L'Z') c = (wchar_t)(c - L'A' + L'a');
                for (const wchar_t* k : kThumbExts)
                    if (e == k) { ext = e; extFromName = true; break; }
            }
        }
        // 魔数兜底: 只读首 16KB（无名流时; 代理进程栈小 — 禁止大栈数组）
        static_assert(16 * 1024 + 64 * 1024 < 256 * 1024, "stack budget");
        uint8_t head[16 * 1024];
        size_t headGot = 0;
        if (ext.empty()) {
            ULONG n = 0;
            HRESULT hr = pStream->Read(head, sizeof(head), &n);
            if (FAILED(hr) || n == 0) return E_FAIL;
            headGot = n;
            const wchar_t* m = inferExtFromMagic(head, headGot);
            if (!m) {
                thumbDbgLog("dump: magic unknown (%zu head bytes)", headGot);
                return E_FAIL;  // 无法定位生成管线 → 不出图（无副作用）
            }
            ext = m;
        }

        // (#2608) %TEMP% 缓存命中检查 — gen 端缓存键=完整 dump 文件名(含
        // 扩展名)+".jpg"(cachePathsFor 新规则), 故此处键=key+ext+".jpg",
        // 且必须在 ext 推断之后
        std::wstring tmpCache = std::wstring(tmpDir) + L"\\.fcc_cache\\" + key +
                                ext + L".jpg";
        if (GetFileAttributesW(tmpCache.c_str()) != INVALID_FILE_ATTRIBUTES) {
            m_directCache = tmpCache;
            thumbDbgLog("dump: skip (%TEMP% cache hit) key=%ls", key.c_str());
            return S_OK;
        }

        // 流式 dump: %TEMP%\<key>.<ext>（首块 head 先写, 其余 64KB 循环 — 控栈）
        std::wstring out = std::wstring(tmpDir) + key + ext;
        HANDLE h = CreateFileW(out.c_str(), GENERIC_WRITE, 0, nullptr,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return E_FAIL;
        BOOL wok = TRUE;
        ULONGLONG dumped = 0;
        if (headGot > 0) {
            DWORD written = 0;
            wok = WriteFile(h, head, (DWORD)headGot, &written, nullptr) &&
                  written == headGot;
            dumped = headGot;
        }
        uint8_t chunk[64 * 1024];
        while (wok && dumped < size) {
            ULONG n = 0;
            HRESULT hr = pStream->Read(chunk, sizeof(chunk), &n);
            if (FAILED(hr)) break;
            if (n == 0) break;
            DWORD written = 0;
            wok = WriteFile(h, chunk, n, &written, nullptr) && written == n;
            dumped += n;
            if (hr == S_FALSE) break;  // 流结束
        }
        CloseHandle(h);
        if (!wok) {
            DeleteFileW(out.c_str());
            thumbDbgLog("dump: write FAIL");
            return E_FAIL;
        }
        m_path = out;
        m_tempDump = out;
        thumbDbgLog("dump: OK %ls (%llu bytes, ext %ls via %s) key=%ls",
                    out.c_str(), (unsigned long long)dumped, ext.c_str(),
                    extFromName ? "name" : "magic", key.c_str());
        return S_OK;
    }


    // IObjectWithSite: 探测 shell 是否传站点（站点可能暴露 IShellItem → 路径）
    STDMETHODIMP SetSite(IUnknown* pUnkSite) override {
        if (!pUnkSite) return S_OK;
        thumbDbgLog("site: SetSite(%p)", (void*)pUnkSite);
        IServiceProvider* sp = nullptr;
        if (SUCCEEDED(pUnkSite->QueryInterface(IID_IServiceProvider,
                                               (void**)&sp)) &&
            sp) {
            thumbDbgLog("site: has IServiceProvider");
            sp->Release();
        } else {
            thumbDbgLog("site: no IServiceProvider");
        }
        return S_OK;
    }
    STDMETHODIMP GetSite(REFIID riid, void** ppvSite) override {
        *ppvSite = nullptr;
        return E_FAIL;
    }

    // ---- IPersistFile: 无流接口时的初始化（Load 参数为完整路径）----
    STDMETHODIMP GetClassID(CLSID* pClassID) override {
        if (!pClassID) return E_POINTER;
        *pClassID = CLSID_FccThumbnailProvider;
        return S_OK;
    }
    STDMETHODIMP IsDirty() override { return S_FALSE; }
    STDMETHODIMP Load(LPCOLESTR pszFileName, DWORD dwMode) override {
        (void)dwMode;
        if (!pszFileName || !pszFileName[0]) return E_INVALIDARG;
        m_path = pszFileName;
        m_directCache.clear();
        thumbDbgLog("init persistfile: %ls", pszFileName);
        return S_OK;
    }
    STDMETHODIMP Save(LPCOLESTR, BOOL) override { return E_NOTIMPL; }
    STDMETHODIMP SaveCompleted(LPCOLESTR) override { return E_NOTIMPL; }
    STDMETHODIMP GetCurFile(LPOLESTR*) override { return E_NOTIMPL; }

    // ---- IExtractImage/2 (注册键 BB2E617C → shell 经 IPersistFile::Load
    // 拿完整路径后调 Extract; IEIFLAG_CACHE|REFRESH 允许系统缓存) ----
    STDMETHODIMP GetLocation(LPWSTR pszPathBuffer, DWORD cchMax,
                             DWORD* pdwPriority, const SIZE* prgSize,
                             DWORD dwRecClrDepth, DWORD* pdwFlags) override {
        (void)dwRecClrDepth;
        // (#3412) IExtractImage 契约: pszPathBuffer 是 shell 的图像去重标识(MSDN:
        // "identifies the image so you can avoid loading the same one more than once")。
        // 不填 → 所有走 IExtractImage 的图像共享空标识 → explorer 串图候选。
        // 填 m_path(完整路径) → 每文件唯一键, 同名不同后缀互不串。
        if (pszPathBuffer && cchMax > 0) {
            if (!m_path.empty()) {
                wcsncpy(pszPathBuffer, m_path.c_str(), cchMax - 1);
                pszPathBuffer[cchMax - 1] = 0;
            } else {
                pszPathBuffer[0] = 0;
            }
        }
        if (pdwPriority) *pdwPriority = 0;
        if (prgSize) m_extractSize = *prgSize;
        if (pdwFlags) *pdwFlags |= (IEIFLAG_CACHE | IEIFLAG_REFRESH);
        return S_OK;
    }
    STDMETHODIMP Extract(HBITMAP* phBmpThumbnail) override {
        if (!phBmpThumbnail) return E_POINTER;
        *phBmpThumbnail = nullptr;
        int cx = (m_extractSize.cx > 0) ? m_extractSize.cx : 256;
        thumbDbgLog("extract %dpx: %ls", cx, m_path.c_str());
        HBITMAP hb = produceThumb(cx);
        if (!hb) {
            thumbDbgLog("extract: FAIL");
            return E_FAIL;
        }
        *phBmpThumbnail = hb;
        return S_OK;
    }
    STDMETHODIMP GetDateStamp(FILETIME* pDateStamp) override {
        // 内容代际 → OS thumbcache 失效判定依据：取 max(源 mtime, 缩略图缓存 mtime)。
        // (#13677) 调色/滤镜/美颜参数只落 sidecar（源文件 mtime 不变）时，应用侧
        // 保存钩子重建的 .fcc_cache jpg 会抬高此值 → Explorer 失效旧位图并重取，
        // 缩略图立即反映最新特效，无需触碰源文件。
        if (!pDateStamp) return E_POINTER;
        ULONGLONG best = 0;
        if (!m_path.empty() && fileMtimeW(m_path, best)) {
            std::wstring jpgPath, avifPath, tmpJpg, sidecar;
            cacheCandidates(m_path, jpgPath, avifPath, tmpJpg, sidecar);
            ULONGLONG t = 0;
            if (fileMtimeW(jpgPath, t) && t > best) best = t;
            if (fileMtimeW(tmpJpg, t) && t > best) best = t;
            if (fileMtimeW(avifPath, t) && t > best) best = t;
            // (#13683) sidecar(粒子/滤镜/调色/物理/天气)落盘不改源文件 mtime，但它
            // 决定画面 → 计入代际，Explorer 才会失效旧位图并重新取缩略图
            if (fileMtimeW(sidecar, t) && t > best) best = t;
            pDateStamp->dwHighDateTime = (DWORD)(best >> 32);
            pDateStamp->dwLowDateTime = (DWORD)(best & 0xFFFFFFFFull);
            return S_OK;
        }
        if (!m_directCache.empty() && fileMtimeW(m_directCache, best)) {
            pDateStamp->dwHighDateTime = (DWORD)(best >> 32);
            pDateStamp->dwLowDateTime = (DWORD)(best & 0xFFFFFFFFull);
            return S_OK;
        }
        return E_FAIL;
    }

    // IInitializeWithFile
    STDMETHODIMP Initialize(LPCWSTR pszFilePath, DWORD) override {
        if (!pszFilePath || !pszFilePath[0]) return E_INVALIDARG;
        m_path = pszFilePath;
        m_directCache.clear();
        thumbDbgLog("init file: %ls", pszFilePath);
        return S_OK;
    }

    // IInitializeWithItem
    STDMETHODIMP Initialize(IShellItem* psi, DWORD) override {
        if (!psi) return E_INVALIDARG;
        LPWSTR p = nullptr;
        HRESULT hr = psi->GetDisplayName(SIGDN_FILESYSPATH, &p);
        if (SUCCEEDED(hr) && p) {
            m_path = p;
            CoTaskMemFree(p);
            m_directCache.clear();
            thumbDbgLog("init item: OK %ls", m_path.c_str());
            return S_OK;
        }
        thumbDbgLog("init item: GetDisplayName FAIL 0x%08lX", (unsigned long)hr);
        return FAILED(hr) ? hr : E_FAIL;
    }

    // IThumbnailProvider
    STDMETHODIMP GetThumbnail(UINT cx, HBITMAP* phbm, WTS_ALPHATYPE* pdwAlpha) override {
        if (!phbm) return E_POINTER;
        *phbm = nullptr;
        if (pdwAlpha) *pdwAlpha = WTSAT_RGB;
        HBITMAP hb = produceThumb((int)cx);
        if (!hb) return E_FAIL;
        *phbm = hb;
        return S_OK;
    }

    // 出图核心（IThumbnailProvider::GetThumbnail 与 IExtractImage::Extract 共用）:
    // 源目录 .fcc_cache 读 → 命中直出图; miss → ★完全非阻塞(#3355): 入队自动
    // 排队(≤2 并发生成进程) + 立即返回 fcc 图标占位, gen 写回缓存后通知重取。
    HBITMAP produceThumb(int cx) {
        // dump 回退的内容寻址缓存命中 → 直接出图（无源路径/mtime 可比）
        if (!m_directCache.empty() && m_path.empty()) {
            HBITMAP hb = decodeToHBITMAP(m_directCache, cx);
            if (hb) {
                thumbDbgLog("get %ux%u: direct %TEMP% cache HIT", cx, cx);
                return hb;
            }
            thumbDbgLog("get: direct cache decode FAIL");
        }
        if (m_path.empty()) return nullptr;

        std::wstring jpgPath, avifPath, tmpJpg, sidecar;
        cacheCandidates(m_path, jpgPath, avifPath, tmpJpg, sidecar);
        // 无写权限源目录的 %TEMP% 回退缓存（gen 侧写, 见 thumb_gen_cli）

        HBITMAP hb = nullptr;
        // (#4024) 磁盘缓存存在即出图，不再按 mtime 代际(ct>=st)判 miss：
        //   .fcc 容器把特效参数内嵌于源文件(改参=源 mtime 更新)，FB 采集有 1s 门控+回读
        //   延迟 → Explorer 收到写事件立即重取时 jpg 必然略旧于 src → 旧逻辑判 miss →
        //   返回空(Explorer 回退 fcc 图标=风主看到的"图标中间态") → 派生 --gen-thumb
        //   CPU 链(只烘焙 adjust/rotate/flip, 丢布料/粒子/天气等 GPU 特效)覆盖 FB 产物。
        //   缓存是"最近一次 FB 合成帧"真源，宁可稍旧也不退化为图标/无特效；Explorer 由
        //   GetDateStamp(max(src,jpg,sidecar)) 感知代际变化重取，应用 FB 写回新 jpg+touch
        //   后 Explorer 下一轮即拿到最新帧 — 最终一致。
        //   仅当缓存不存在(从未生成/被显式失效)才派生 gen。
        auto tryCache = [&](const std::wstring& p) -> HBITMAP {
            if (p.empty() || GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES) return nullptr;
            return decodeToHBITMAP(p, cx);
        };
        hb = tryCache(jpgPath);
        if (!hb) hb = tryCache(tmpJpg);
        if (!hb) hb = tryCache(avifPath);
        if (hb) return hb;

        // (#13677/#13686) 系统原生位图(jpg/png/bmp/tiff)且 sidecar 无待起效的显示状态 →
        // DLL 内 WIC 直解源文件出图（与系统原生缩略图一致，不派生 fcc.exe，
        // 避免大文件夹逐文件派生导致性能塌方）。有调色/旋转/翻转/粒子等视觉状态时
        // 才派生，由 --gen-thumb 跑 CPU 效果链产出带特效缩略图。
        if (isNativeBitmapExt(m_path) && !sidecarHasVisualState(m_path)) {
            hb = decodeToHBITMAP(m_path, cx);
            if (hb) {
                thumbDbgLog("get %ux%u: native bitmap direct decode", cx, cx);
                return hb;
            }
            thumbDbgLog("get: native decode FAIL -> gen fallback");
        }

        // 缓存 miss/过期/解码失败 → ★完全非阻塞(#3355): 入队(自动排队, ≤2并发), gen 进程
        // 写完缓存后 touchSourceFile+SHChangeNotify 令 Explorer 自动失效重取(无需 F5)。
        // (#3742) 不返回 fcc 图标占位: Explorer 会把提供者返回的任何位图缓存为该项的缩略图
        // 且此后不再询问, gen 一旦失败即永久停留为图标; 返回失败则 Explorer 回退到类型图标
        // 且不缓存, 下次刷新会重新询问(自愈)。绝不阻塞、绝不拖慢 Explorer。
        thumbDbgLog("get %ux%u: miss -> queue: %ls", cx, cx, m_path.c_str());
        enqueueThumbRequest(m_path);
        return nullptr;
    }

private:
    LONG m_ref;
    std::wstring m_path;
    std::wstring m_tempDump;    // 流 dump 临时文件（析构清理; 空=非 dump 路径）
    std::wstring m_directCache; // dump 回退的内容寻址缓存直读路径（%TEMP%）
    SIZE m_extractSize = {};    // IExtractImage::GetLocation 请求尺寸
};


// ============================================================================
// 类工厂
// ============================================================================
class FccThumbClassFactory : public IClassFactory {
public:
    FccThumbClassFactory() : m_ref(1) { InterlockedIncrement(&g_lockCount); }
    ~FccThumbClassFactory() { InterlockedDecrement(&g_lockCount); }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IClassFactory)) {
            *ppv = static_cast<IClassFactory*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return (ULONG)InterlockedIncrement(&m_ref); }
    STDMETHODIMP_(ULONG) Release() override {
        LONG r = InterlockedDecrement(&m_ref);
        if (r == 0) delete this;
        return (ULONG)r;
    }
    STDMETHODIMP CreateInstance(IUnknown* pOuter, REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (pOuter) return CLASS_E_NOAGGREGATION;
        FccThumbnailProvider* obj = new (std::nothrow) FccThumbnailProvider();
        if (!obj) return E_OUTOFMEMORY;
        HRESULT hr = obj->QueryInterface(riid, ppv);
        obj->Release();
        return hr;
    }
    STDMETHODIMP LockServer(BOOL fLock) override {
        if (fLock) InterlockedIncrement(&g_lockCount);
        else InterlockedDecrement(&g_lockCount);
        return S_OK;
    }

private:
    LONG m_ref;
};

// ============================================================================
// DLL 导出
// ============================================================================
extern "C" HRESULT STDAPICALLTYPE DllGetClassObject(REFCLSID rclsid, REFIID riid,
                                                    void** ppv) {
    if (!ppv) return E_POINTER;
    if (!IsEqualCLSID(rclsid, CLSID_FccThumbnailProvider)) return CLASS_E_CLASSNOTAVAILABLE;
    FccThumbClassFactory* cf = new (std::nothrow) FccThumbClassFactory();
    if (!cf) return E_OUTOFMEMORY;
    HRESULT hr = cf->QueryInterface(riid, ppv);
    cf->Release();
    return hr;
}

extern "C" HRESULT STDAPICALLTYPE DllCanUnloadNow() {
    return (g_objCount == 0 && g_lockCount == 0) ? S_OK : S_FALSE;
}

// ---- 注册表辅助 ----
// Win11 24H2: HKCU\Software\Classes\CLSID 的 per-user COM 服务器激活
// 无效(CoCreateInstance 报 REGDB_E_CLASSNOTREG), COM 激活只认 HKLM →
// 注册 HKLM 优先(需管理员/提升的 regsvr32), 无权限时回退 HKCU(旧系统兼容)
static bool regSetStr(HKEY root, const wchar_t* subkey, const wchar_t* valueName,
                      const wchar_t* value) {
    HKEY k = nullptr;
    if (RegCreateKeyExW(root, subkey, 0, nullptr, REG_OPTION_NON_VOLATILE, KEY_WRITE,
                        nullptr, &k, nullptr) != ERROR_SUCCESS)
        return false;
    LONG r = RegSetValueExW(k, valueName, 0, REG_SZ, (const BYTE*)value,
                            (DWORD)((wcslen(value) + 1) * sizeof(wchar_t)));
    RegCloseKey(k);
    return r == ERROR_SUCCESS;
}

static void regDelKeyTree(HKEY root, const wchar_t* subkey) {
    RegDeleteTreeW(root, subkey);
    RegDeleteKeyW(root, subkey);
}

static bool regGetStr(HKEY root, const wchar_t* subkey, const wchar_t* valueName,
                      wchar_t* out, DWORD outCch) {
    HKEY k = nullptr;
    if (RegOpenKeyExW(root, subkey, 0, KEY_QUERY_VALUE, &k) != ERROR_SUCCESS) return false;
    DWORD sz = outCch * sizeof(wchar_t);
    LONG r = RegQueryValueExW(k, valueName, nullptr, nullptr, (LPBYTE)out, &sz);
    RegCloseKey(k);
    return r == ERROR_SUCCESS;
}

// 探测 HKLM 写权限（提升的 regsvr32 / 管理员安装器）
static bool canWriteHklm() {
    HKEY k = nullptr;
    LONG r = RegCreateKeyExW(HKEY_LOCAL_MACHINE,
                             L"Software\\Classes\\CLSID", 0, nullptr,
                             REG_OPTION_NON_VOLATILE, KEY_SET_VALUE, nullptr, &k,
                             nullptr);
    if (r == ERROR_SUCCESS) {
        RegCloseKey(k);
        return true;
    }
    return false;
}

static HRESULT STDAPICALLTYPE DllRegisterServerImpl() {
    wchar_t dllPath[1024] = {};
    if (GetModuleFileNameW(g_hinst, dllPath, 1024) == 0) return E_FAIL;

    const bool hklm = canWriteHklm();
    const HKEY root = hklm ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER;
    const wchar_t* classesPrefix = hklm ? L"Software\\Classes\\" : L"Software\\Classes\\";

    // COM 服务器注册
    std::wstring clsidKey = std::wstring(classesPrefix) + L"CLSID\\";
    clsidKey += kClsidStr;
    regSetStr(root, clsidKey.c_str(), nullptr, kFriendlyName);
    if (!regSetStr(root, (clsidKey + L"\\InprocServer32").c_str(),
                   nullptr, dllPath))
        return E_FAIL;
    regSetStr(root, (clsidKey + L"\\InprocServer32").c_str(),
              L"ThreadingModel", L"Apartment");

    // 扩展名关联: 双契约键都注册（缺任一都会让 shell 走别的出图路径）
    //   IThumbnailProvider{E357FCCD} — Vista+ 缩略图主路径，存在时 Windows 不再用
    //     内建 WIC 解码(jpg/png/bmp/tiff 等“系统原生支持缩略图”的格式此前正是被内建
    //     解码抢走 → fcc 特效/旋转进不了资源管理器缩略图)。本类实现 IInitializeWithItem
    //     → Explorer 传 IShellItem(SIGDN_FILESYSPATH)=完整路径, 能定位源目录 .fcc_cache。
    //   IExtractImage{BB2E617C} — 图标/旧契约，IPersistFile::Load(完整路径)+Extract。
    for (const wchar_t* ext : kThumbExts) {
        std::wstring shellex = std::wstring(classesPrefix) + ext + L"\\shellex\\";
        std::wstring sfa = std::wstring(classesPrefix) +
                           L"SystemFileAssociations\\" + ext + L"\\ShellEx\\";
        regSetStr(root, (shellex + kExtractImageKey).c_str(), nullptr, kClsidStr);
        regSetStr(root, (sfa + kExtractImageKey).c_str(), nullptr, kClsidStr);
        regSetStr(root, (shellex + kThumbProviderKey).c_str(), nullptr, kClsidStr);
        regSetStr(root, (sfa + kThumbProviderKey).c_str(), nullptr, kClsidStr);
        // (#4024) ProgID 级：Explorer 解析缩略图 handler 时 ProgID\ShellEx 优先于 .ext\shellex。
        // fcc 把 .jpg 的默认 ProgID 改成 fcc.jpg 后该键缺失 → Explorer 按 OpenWithProgids
        // 回落 jpegfile 的微软 PhotoThumbnailProvider → WIC 直解原始像素，应用侧 FB 写出的
        // 带特效缓存永不生效（thumbcache 实测与原图 aHash 距离 0）。
        // ProgID 默认值可能写在 HKCU（文件关联按用户设置）→ 从 HKCR 合并视图读。
        wchar_t progId[128] = {};
        if (regGetStr(HKEY_CLASSES_ROOT, ext, nullptr, progId, 128) && progId[0]) {
            std::wstring prog = std::wstring(classesPrefix) + progId + L"\\ShellEx\\";
            regSetStr(root, (prog + kExtractImageKey).c_str(), nullptr, kClsidStr);
            regSetStr(root, (prog + kThumbProviderKey).c_str(), nullptr, kClsidStr);
        }
    }

    // Approved 列表（best-effort, 缺失不影响缩略图）
    regSetStr(root,
              hklm ? L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Shell Extensions\\Approved"
                   : L"Software\\Microsoft\\Windows\\CurrentVersion\\Shell Extensions\\Approved",
              kClsidStr, kFriendlyName);

    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return S_OK;
}

static HRESULT STDAPICALLTYPE DllUnregisterServerImpl() {
    // 两边都清（注册时写入的 hive 未知 → 双清保净）
    for (HKEY root : {HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER}) {
        std::wstring clsidKey = L"Software\\Classes\\CLSID\\";
        clsidKey += kClsidStr;
        regDelKeyTree(root, clsidKey.c_str());

        for (const wchar_t* ext : kThumbExts) {
            // 双契约键全清（注册键曾用 IThumbnailProvider, 现用 IExtractImage）
            std::wstring k1 = std::wstring(L"Software\\Classes\\") + ext + L"\\shellex\\";
            regDelKeyTree(root, (k1 + kThumbProviderKey).c_str());
            regDelKeyTree(root, (k1 + kExtractImageKey).c_str());
            std::wstring k2 =
                std::wstring(L"Software\\Classes\\SystemFileAssociations\\") + ext +
                L"\\ShellEx\\";
            regDelKeyTree(root, (k2 + kThumbProviderKey).c_str());
            regDelKeyTree(root, (k2 + kExtractImageKey).c_str());
            // (#4024) ProgID 级同清（值=本 CLSID 才删，不误删他人注册；ProgID 从 HKCR 合并视图读）
            wchar_t progId[128] = {};
            if (regGetStr(HKEY_CLASSES_ROOT, ext, nullptr, progId, 128) && progId[0]) {
                std::wstring prog = std::wstring(L"Software\\Classes\\") + progId + L"\\ShellEx\\";
                wchar_t cur[128] = {};
                for (const wchar_t* k : {kThumbProviderKey, kExtractImageKey}) {
                    if (regGetStr(root, (prog + k).c_str(), nullptr, cur, 128) &&
                        _wcsicmp(cur, kClsidStr) == 0)
                        regDelKeyTree(root, (prog + k).c_str());
                }
            }
        }

        HKEY k = nullptr;
        if (RegOpenKeyExW(root,
                          L"Software\\Microsoft\\Windows\\CurrentVersion\\Shell Extensions\\Approved",
                          0, DELETE | KEY_SET_VALUE, &k) == ERROR_SUCCESS) {
            RegDeleteValueW(k, kClsidStr);
            RegCloseKey(k);
        }
    }

    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return S_OK;
}

extern "C" HRESULT STDAPICALLTYPE DllRegisterServer() { return DllRegisterServerImpl(); }
extern "C" HRESULT STDAPICALLTYPE DllUnregisterServer() {
    return DllUnregisterServerImpl();
}

// ============================================================================
// DllMain
// ============================================================================
BOOL APIENTRY DllMain(HINSTANCE hinst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_hinst = hinst;
        DisableThreadLibraryCalls(hinst);
    }
    return TRUE;
}
