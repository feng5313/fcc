// ============================================================================
// fcc — 字体注册表实现
// 后台异步枚举系统字体，主线程增量加载到ImGui
// ============================================================================
#include "font_registry.h"
#include "config.h"
#include "log.h"
#include "platform_win32.h"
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
float g_lyricsDisplayX1 = 0.0f, g_lyricsDisplayX2 = 0.0f;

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
            if (ff.name == g_config.lyricsFontName) {
                // 缺失字体自动替补：不含CJK字形的字体回退到默认
                if (ff.font && ff.font->IsGlyphInFont(0x4E2D)) // '中'
                    return ff.font;
                return nullptr;
            }
    }
    return nullptr;
}

ImFont* getUIFont() {
    if (!g_config.uiFontName.empty()) {
        for (auto& ff : g_fontFamilies)
            if (ff.name == g_config.uiFontName) {
                // 缺失字体自动替补：检查是否包含基本CJK字形
                // 不含CJK字形的字体自动回退到默认字体（保证界面文字可读）
                if (ff.font && ff.font->IsGlyphInFont(0x4E2D)) // '中'
                    return ff.font;
                return nullptr; // 自动回退到默认字体
            }
    }
    return nullptr;
}

void refreshLyricsFontSelection() {
    // 无需操作，getLyricsFont() 按名称查找
    // 此函数保留供未来扩展（如通知UI更新等）
}

void loadDefaultFont() {
    ImGuiIO& io = ImGui::GetIO();
    ImGuiStyle& style = ImGui::GetStyle();

    io.Fonts->Flags |= ImFontAtlasFlags_NoBakedLines;
    style.AntiAliasedLinesUseTex = false;

    struct FontEntry { const wchar_t* path; const char* name; int fontNo; };
    FontEntry primaryFonts[] = {
        { L"C:\\Windows\\Fonts\\simsun.ttc", "NSimSun", 1 },
        { L"C:\\Windows\\Fonts\\msyh.ttc",   "YaHei",   0 },
        { L"C:\\Windows\\Fonts\\simhei.ttf", "SimHei",  0 },
    };
    bool fontLoaded = false;
    for (auto& fe : primaryFonts) {
        if (GetFileAttributesW(fe.path) != INVALID_FILE_ATTRIBUTES) {
            char utf8Path[MAX_PATH];
            WideCharToMultiByte(CP_UTF8, 0, fe.path, -1, utf8Path, MAX_PATH, nullptr, nullptr);
            ImFontConfig cfg;
            cfg.OversampleH = 1;
            cfg.OversampleV = 1;
            cfg.FontNo = fe.fontNo;
            cfg.FontLoaderFlags = ImGuiFreeTypeLoaderFlags_Bitmap |
                                  ImGuiFreeTypeLoaderFlags_LightHinting;
            io.Fonts->AddFontFromFileTTF(
                utf8Path, 0.0f, &cfg,
                io.Fonts->GetGlyphRangesChineseSimplifiedCommon());
            fontLoaded = true;
            break;
        }
    }
    if (!fontLoaded)
        io.Fonts->AddFontDefault();

    style.FontSizeBase = dpi((float)g_config.uiFontSize);
}

// ── Win32 字体枚举 ──
#ifdef _WIN32

struct EnumContext {
    std::vector<PendingFont> fonts;
    std::set<std::string> seenKeys;
};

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
    pf.hasBitmap = false;
    pf.filePath = "";
    ctx->fonts.push_back(pf);
    return 1;
}

// 中英文字体名别名表（GDI返回本地化名称，注册表可能用英文名称）
static const struct { const char* zh; const char* en; } s_fontAliases[] = {
    {"宋体",    "SimSun"},
    {"新宋体",  "NSimSun"},
    {"黑体",    "SimHei"},
    {"仿宋",    "FangSong"},
    {"仿宋_GB2312", "FangSong_GB2312"},
    {"楷体",    "KaiTi"},
    {"隶书",    "LiSu"},
    {"微软雅黑","Microsoft YaHei"},
    {"微软雅黑 Light", "Microsoft YaHei Light"},
    {"微软正黑","Microsoft JhengHei"},
    {"等线",    "DengXian"},
    {"等线 Light", "DengXian Light"},
    {"华文宋体","STSong"},
    {"华文黑体","STHeiti"},
    {"华文楷体","STKaiti"},
    {"华文仿宋","STFangsong"},
    {"华文隶书","STLiti"},
    {"幼圆",    "YouYuan"},
    {nullptr,  nullptr}
};

static std::string findFontFile(const std::string& fontName, int* outFontNo) {
    *outFontNo = 0;

    // 收集所有可能的名字变体（中英文）
    std::vector<std::wstring> nameVariants;
    auto addName = [&](const std::string& n) {
        wchar_t w[256];
        MultiByteToWideChar(CP_UTF8, 0, n.c_str(), -1, w, 256);
        nameVariants.push_back(w);
    };
    addName(fontName);
    // 查找别名
    for (int i = 0; s_fontAliases[i].zh; i++) {
        if (_stricmp(fontName.c_str(), s_fontAliases[i].zh) == 0)
            addName(s_fontAliases[i].en);
        else if (_stricmp(fontName.c_str(), s_fontAliases[i].en) == 0)
            addName(s_fontAliases[i].zh);
    }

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

            // 尝试所有名字变体匹配
            bool matched = false;
            for (auto& nv : nameVariants) {
                if (_wcsicmp(cleanName, nv.c_str()) == 0) {
                    matched = true;
                    break;
                }
            }
            if (!matched) {
                // 用 & 分割，检查每个部分
                wchar_t buf[512];
                wcscpy_s(buf, cleanName);
                wchar_t* ctx2 = nullptr;
                wchar_t* part = wcstok_s(buf, L"&", &ctx2);
                while (part && !matched) {
                    while (*part == L' ') part++;
                    wchar_t* end = part + wcslen(part);
                    while (end > part && *(end-1) == L' ') *(--end) = 0;
                    if (*part) {
                        for (auto& nv : nameVariants) {
                            if (_wcsicmp(part, nv.c_str()) == 0) {
                                matched = true;
                                break;
                            }
                        }
                    }
                    part = wcstok_s(nullptr, L"&", &ctx2);
                }
            }

            if (matched) {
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

    // 使用 DEFAULT_CHARSET 枚举所有字体（不按语言过滤，确保字体列表完整）
    BYTE targetCharset = DEFAULT_CHARSET;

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

bool pollFontLoading(int maxPerFrame) {
    if (!s_scanDone.load(std::memory_order_acquire)) return false;

    std::vector<PendingFont> pending;
    {
        std::lock_guard<std::mutex> lock(s_pendingMutex);
        if (maxPerFrame > 0 && (int)s_pendingFonts.size() > maxPerFrame) {
            // 只取前maxPerFrame个，剩余留在队列里下次处理
            pending.assign(s_pendingFonts.begin(), s_pendingFonts.begin() + maxPerFrame);
            s_pendingFonts.erase(s_pendingFonts.begin(), s_pendingFonts.begin() + maxPerFrame);
        } else {
            pending = std::move(s_pendingFonts);
            s_pendingFonts.clear();
        }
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

        // 与Windows系统行为一致：始终允许FreeType使用内嵌位图strikes
        // Bitmap flag → 不设FT_LOAD_NO_BITMAP → FreeType自动在有匹配strike的字号使用位图（像素点对点）
        //               同时设 FT_SIZE_REQUEST_TYPE_NOMINAL → 位图strike正确匹配
        // LightHinting → 无位图strike的字号用轮廓渲染+AA，质量好
        // 不设Monochrome → 轮廓glyph用FT_RENDER_MODE_NORMAL（有AA），位图strike本身已是栅格化无需AA
        cfg.FontLoaderFlags = ImGuiFreeTypeLoaderFlags_Bitmap |
                              ImGuiFreeTypeLoaderFlags_LightHinting;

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
        // 新版 imgui (1.92+) 有 RendererHasTextures 机制: AddFont 后 atlas 自动
        // 标记 WantCreate/WantUpdates, 由 RenderDrawData 内部 ImGui_ImplDX11_UpdateTexture
        // 重建. 不应再手动调 ImGui_ImplDX11_InvalidateDeviceObjects() ——
        // 老式手动失效会反复释放 VS/PS/VB/IB/CB/Sampler, 触发
        // ImGui_ImplDX11_SetupRenderState 中 device_ctx->Map(pVertexConstantBuffer)
        // 的 ACCESS_VIOLATION (D3DKMTOpenResource faultAddr=0xC9).
    }

    return added;
}

bool fontScanComplete() {
    return s_scanDone.load(std::memory_order_acquire);
}
