// ============================================================================
// fcc — 字体注册表实现
// 后台异步枚举系统字体，主线程增量加载到ImGui
// ============================================================================
#include "font_registry.h"
#include "config.h"
#include "log.h"
#include "i18n.h"
#include "imgui_freetype.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <set>
#include <thread>
#include <algorithm>

// ── 全局变量定义 ──
std::vector<FontFamily> g_fontFamilies;
float g_lyricsDisplayHeight = 0.0f;

// ── 后台扫描状态 ──
struct PendingFont {
    std::string name;
    std::string filePath;
    int fontNo = 0;
    bool hasBitmap = false;
};

static std::mutex s_pendingMutex;
static std::vector<PendingFont> s_pendingFonts;
static std::atomic<bool> s_scanDone{false};
static std::atomic<bool> s_scanStarted{false};

ImFont* getLyricsFont() {
    if (!g_config.lyricsFontName.empty()) {
        for (auto& ff : g_fontFamilies)
            if (ff.name == g_config.lyricsFontName) return ff.font;
    }
    return nullptr;
}

void refreshLyricsFontSelection() {
    // 无需操作，getLyricsFont() 按名称查找
    // 此函数保留供未来扩展（如通知UI更新等）
}

// ── Win32 字体枚举 ──
#ifdef _WIN32

struct EnumContext {
    std::vector<PendingFont> fonts;
    std::set<std::string> seenKeys;
};

// 检查字体文件是否有bitmap strikes（简化判断：NSimSun/SimSun/msyh等已知有）
// 更可靠的方法：用FreeType检查，但这里简化为基于字体名的已知判断
static bool checkHasBitmap(const char* fontName) {
    // 已知有内嵌位图的字体
    const char* bitmapFonts[] = {
        "SimSun", "NSimSun", "SimSun-ExtB",
        "MingLiU", "PMingLiU", "MingLiU-ExtB",
        nullptr
    };
    for (int i = 0; bitmapFonts[i]; i++) {
        if (_stricmp(fontName, bitmapFonts[i]) == 0) return true;
    }
    return false;
}

static int CALLBACK enumFontCallback(LPLOGFONTW lplf, LPNEWTEXTMETRICW lpntm,
                                      DWORD fontType, LPARAM lParam) {
    if (fontType != TRUETYPE_FONTTYPE) return 1; // 只关心TrueType

    auto* ctx = (EnumContext*)lParam;
    LPENUMLOGFONTEXW lpelfe = (LPENUMLOGFONTEXW)lplf;
    const wchar_t* faceName = lpelfe->elfLogFont.lfFaceName;
    // 跳过以 @ 开头的字体（竖排版本）
    if (faceName[0] == L'@') return 1;

    // 转换字体名为 UTF-8
    char nameUtf8[256];
    WideCharToMultiByte(CP_UTF8, 0, faceName, -1, nameUtf8, sizeof(nameUtf8), nullptr, nullptr);

    // 去重（按字体名）
    std::string key(nameUtf8);
    std::transform(key.begin(), key.end(), key.begin(), ::tolower);
    if (ctx->seenKeys.count(key)) return 1;
    ctx->seenKeys.insert(key);

    PendingFont pf;
    pf.name = nameUtf8;
    pf.hasBitmap = checkHasBitmap(nameUtf8);
    // 文件路径稍后通过 GetFontData 或 GDI 的 AddFontResource 方式获取
    // 但这里我们用另一种方式：存储字体名，加载时通过 GDI 查找文件
    pf.filePath = ""; // 标记需要后续查找
    ctx->fonts.push_back(pf);
    return 1;
}

// 通过字体名查找文件路径（遍历注册表）
static std::string findFontFile(const std::string& fontName, int* outFontNo) {
    *outFontNo = 0;
    wchar_t faceNameW[256];
    MultiByteToWideChar(CP_UTF8, 0, fontName.c_str(), -1, faceNameW, 256);

    // 遍历 HKLM 和 HKCU 的 Fonts 注册表键
    struct RegKey { HKEY root; const wchar_t* path; };
    RegKey regKeys[] = {
        { HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Fonts" },
        { HKEY_CURRENT_USER,  L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Fonts" },
    };

    for (auto& rk : regKeys) {
        HKEY hKey;
        if (RegOpenKeyExW(rk.root, rk.path, 0, KEY_READ, &hKey) != ERROR_SUCCESS)
            continue;

        wchar_t valueName[512];
        DWORD valueLen;
        BYTE data[1024];
        DWORD dataLen;
        DWORD type;

        for (DWORD idx = 0; ; idx++) {
            valueLen = 512;
            dataLen = sizeof(data);
            if (RegEnumValueW(hKey, idx, valueName, &valueLen, nullptr,
                              &type, data, &dataLen) != ERROR_SUCCESS)
                break;

            // 去除值名中的 (TrueType) / (OpenType) 后缀
            wchar_t cleanName[512];
            wcscpy_s(cleanName, valueName);
            wchar_t* paren = wcschr(cleanName, L'(');
            if (paren) *paren = 0;
            // trim trailing spaces
            int cl = (int)wcslen(cleanName);
            while (cl > 0 && cleanName[cl-1] == L' ') cleanName[--cl] = 0;

            // 直接匹配 或 复合名中包含（&分隔，如 "Microsoft YaHei & Microsoft YaHei UI"）
            bool matched = (_wcsicmp(cleanName, faceNameW) == 0);
            if (!matched) {
                // 用 & 分割，检查每个部分
                wchar_t* ctx2 = nullptr;
                wchar_t* part = wcstok_s(cleanName, L"&", &ctx2);
                while (part) {
                    // trim spaces
                    while (*part == L' ') part++;
                    wchar_t* end = part + wcslen(part);
                    while (end > part && *(end-1) == L' ') *(--end) = 0;
                    if (*part && _wcsicmp(part, faceNameW) == 0) {
                        matched = true;
                        break;
                    }
                    part = wcstok_s(nullptr, L"&", &ctx2);
                }
            }

            if (matched) {
                // 找到匹配
                RegCloseKey(hKey);
                std::wstring filePathW((wchar_t*)data);
                // 如果不是绝对路径，加上 Fonts 目录
                if (filePathW.find(L":\\") == std::wstring::npos) {
                    wchar_t fontsDir[MAX_PATH];
                    GetWindowsDirectoryW(fontsDir, MAX_PATH);
                    wcscat_s(fontsDir, MAX_PATH, L"\\Fonts\\");
                    filePathW = std::wstring(fontsDir) + filePathW;
                }
                char utf8[MAX_PATH];
                WideCharToMultiByte(CP_UTF8, 0, filePathW.c_str(), -1, utf8, MAX_PATH, nullptr, nullptr);
                return utf8;
            }
        }
        RegCloseKey(hKey);
    }

    return "";
}

static void fontScanThread() {
    dbgPrint("[字体] 后台扫描系统字体开始\n");
    EnumContext ctx;

    // 根据当前语言选择合适的 charset 进行枚举
    std::string langCode = I18n::instance().currentLanguageCode();
    BYTE targetCharset;
    if (langCode == "zh_CN" || langCode == "zh_HK" || langCode == "ja_JP")
        targetCharset = GB2312_CHARSET;   // CJK 字体
    else
        targetCharset = ANSI_CHARSET;     // 西文字体也支持（大多含基础拉丁字母）

    HDC hdc = GetDC(nullptr);
    if (hdc) {
        LOGFONTW lf = {};
        lf.lfCharSet = targetCharset;
        lf.lfPitchAndFamily = 0;
        EnumFontFamiliesExW(hdc, &lf, (FONTENUMPROCW)enumFontCallback, (LPARAM)&ctx, 0);
        ReleaseDC(nullptr, hdc);
    }

    // 查找每个字体的文件路径
    int found = 0;
    for (auto& pf : ctx.fonts) {
        int fontNo = 0;
        std::string path = findFontFile(pf.name, &fontNo);
        if (!path.empty()) {
            pf.filePath = path;
            pf.fontNo = fontNo;
            found++;
        }
    }

    // 加入 pending 队列
    {
        std::lock_guard<std::mutex> lock(s_pendingMutex);
        s_pendingFonts = std::move(ctx.fonts);
    }

    s_scanDone.store(true, std::memory_order_release);
    dbgPrint("[字体] 后台扫描完成: %d 字体, %d 有文件路径\n", (int)ctx.fonts.size(), found);
}

#endif // _WIN32

void startFontScan() {
    if (s_scanStarted.exchange(true)) return; // 只启动一次
#ifdef _WIN32
    std::thread t(fontScanThread);
    t.detach();
#endif
}

bool pollFontLoading() {
    if (!s_scanDone.load(std::memory_order_acquire)) return false;

    std::vector<PendingFont> pending;
    {
        std::lock_guard<std::mutex> lock(s_pendingMutex);
        pending = std::move(s_pendingFonts);
        s_pendingFonts.clear();
    }
    if (pending.empty()) return false;

    // 增量加载字体到 ImGui
    ImGuiIO& io = ImGui::GetIO();
    bool added = false;
    std::set<std::string> loadedKeys;

    for (auto& pf : pending) {
        if (pf.filePath.empty()) continue; // 没找到文件路径

        // 去重
        std::string key = pf.filePath + ":" + std::to_string(pf.fontNo);
        if (loadedKeys.count(key)) continue;
        loadedKeys.insert(key);

        ImFontConfig cfg;
        cfg.OversampleH = 1;
        cfg.OversampleV = 1;
        cfg.FontNo = pf.fontNo;

        if (pf.hasBitmap) {
            // bitmap 字体：优先内嵌位图，Monochrome
            cfg.FontLoaderFlags = ImGuiFreeTypeLoaderFlags_Bitmap |
                                  ImGuiFreeTypeLoaderFlags_Monochrome |
                                  ImGuiFreeTypeLoaderFlags_MonoHinting;
        } else {
            // 非bitmap 字体：开启AA（LightHinting, 不设Monochrome）
            cfg.FontLoaderFlags = ImGuiFreeTypeLoaderFlags_LightHinting;
        }

        // 确认文件存在
#ifdef _WIN32
        wchar_t wpath[MAX_PATH];
        MultiByteToWideChar(CP_UTF8, 0, pf.filePath.c_str(), -1, wpath, MAX_PATH);
        if (GetFileAttributesW(wpath) == INVALID_FILE_ATTRIBUTES) continue;
#endif

        ImFont* font = io.Fonts->AddFontFromFileTTF(
            pf.filePath.c_str(), 0.0f, &cfg,
            io.Fonts->GetGlyphRangesChineseSimplifiedCommon());

        if (font) {
            g_fontFamilies.push_back({pf.name, pf.filePath, pf.fontNo, pf.hasBitmap, font});
            added = true;
            dbgPrint("[字体] 加载: %s (%s) bitmap=%d\n",
                     pf.name.c_str(), pf.filePath.c_str(), (int)pf.hasBitmap);
        }
    }

    if (added) {
        // 重建 ImGui DX11 atlas
#ifdef _WIN32
        extern void ImGui_ImplDX11_InvalidateDeviceObjects();
        ImGui_ImplDX11_InvalidateDeviceObjects();
#endif
    }

    return added;
}

bool fontScanComplete() {
    return s_scanDone.load(std::memory_order_acquire);
}
