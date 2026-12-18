// ============================================================================
// fcc — 字体注册表实现（懒加载模式）
// 后台异步枚举系统字体（仅查询），用户选用时按需加载字形到ImGui
// ============================================================================
#include "font_registry.h"
#include "config.h"
#include "log.h"
#include "photo_editor/editor_text.h"   // fccedit::ftResolveFontFace: FT权威字体文件解析(注册表→FT校验→Fonts目录直扫)
#include "worker_pool.h"   // #3115 命名线程生命周期（字体扫描线程入注册表，退出屏障有界回收）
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
#include <cstring>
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
static std::atomic<bool> s_listReady{false}; // 扫描结果已移入 g_fontFamilies 至少一次

// UI字形范围: ChineseSimplifiedCommon + 勾选标记。
// √(U+221A)是GB2312必含字形 — 所有合格UI字体(getUIFont按含'中'判定,
// 默认NSimSun亦然)必然有它, 用作排序菜单等"选中"标记(✔ U+2714 非
// GB2312, NSimSun等无此字形会渲染成'?')。✓/✔一并加入: 字体含有即
// 可用(缺失时FreeType跳过, 无副作用)。
static const ImWchar* uiGlyphRanges() {
    static ImVector<ImWchar> s_ranges;
    if (s_ranges.empty()) {
        const ImWchar* base =
            ImGui::GetIO().Fonts->GetGlyphRangesChineseSimplifiedCommon();
        for (const ImWchar* p = base; *p; p += 2) {
            s_ranges.push_back(p[0]);
            s_ranges.push_back(p[1]);
        }
        s_ranges.push_back(0x221A); s_ranges.push_back(0x221A);  // √ 勾选
        s_ranges.push_back(0x2713); s_ranges.push_back(0x2714);  // ✓✔(可选)
        s_ranges.push_back(0);  // 终止符
    }
    return s_ranges.Data;
}

// ── emoji 彩色回退（Segoe UI Emoji COLR→BGRA, docs/emoji.md）──

// 返回 Segoe UI Emoji 文件路径；Win10/11 恒带，精简系统缺失时返回空（保持现状）
static std::string findEmojiFontFile() {
    const wchar_t* candidates[] = {
        L"C:\\Windows\\Fonts\\seguiemj.ttf",      // Win10/11 标准
        L"C:\\Windows\\Fonts\\Seguiemj.ttf",      // 大小写兜底
    };
    for (auto* p : candidates) {
        if (GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES) {
            char utf8Path[MAX_PATH];
            WideCharToMultiByte(CP_UTF8, 0, p, -1, utf8Path, MAX_PATH, nullptr, nullptr);
            return utf8Path;
        }
    }
    return "";
}

// 给已加载字体挂 Segoe UI Emoji 彩色回退源；失败不影响主字体
static void mergeEmojiSource(ImFont* dstFont) {
    static std::string emojiPath = findEmojiFontFile();   // 进程内只探测一次
    if (emojiPath.empty() || !dstFont) return;
    ImFontConfig cfg;
    cfg.MergeMode = true;
    cfg.DstFont = dstFont;                                 // 显式指定，不依赖 Fonts.back()
    cfg.FontNo = 0;                                        // seguiemj.ttf 单 face
    cfg.FontLoaderFlags = ImGuiFreeTypeLoaderFlags_LoadColor;  // COLR→BGRA
    cfg.SizePixels = 0.0f;                                 // 继承主字体尺寸(动态字号联动)
    ImGui::GetIO().Fonts->AddFontFromFileTTF(emojiPath.c_str(), 0.0f, &cfg, nullptr);
}

// 默认主字体文件（loadDefaultFont 记录）: 用户选用无CJK字形的字体(如 Consolas)时作为中文回退源
static std::string s_defaultFontPath;
static int         s_defaultFontNo = 0;

// FreeType 加载标志: 仅对确有内嵌位图strike的字体(宋体等)启用 Bitmap 标志 —— imgui_freetype 随之改用
// NOMINAL 定尺寸(ascent+descent 随字体设计可远大于字号 → 文字整体下坠出框), 无strike字体必须用默认 REAL_DIM
static unsigned int fontLoaderFlags(const std::string& utf8Path, int fontNo, bool* outHasBitmap = nullptr) {
    bool strikes = fccedit::ftHasBitmapStrikes(utf8Path, fontNo);
    if (outHasBitmap) *outHasBitmap = strikes;
    return strikes ? (ImGuiFreeTypeLoaderFlags_Bitmap | ImGuiFreeTypeLoaderFlags_LightHinting)
                   : ImGuiFreeTypeLoaderFlags_LightHinting;
}

// 给不含CJK字形的字体挂默认CJK字体为回退源（英文走主字体，中文回退默认字体）；失败不影响主字体
static void mergeCjkFallbackSource(ImFont* dstFont) {
    if (s_defaultFontPath.empty() || !dstFont) return;
    ImFontConfig cfg;
    cfg.MergeMode = true;
    cfg.DstFont = dstFont;
    cfg.FontNo = s_defaultFontNo;
    cfg.OversampleH = 1;
    cfg.OversampleV = 1;
    cfg.FontLoaderFlags = fontLoaderFlags(s_defaultFontPath, s_defaultFontNo);
    cfg.SizePixels = 0.0f;
    ImGui::GetIO().Fonts->AddFontFromFileTTF(s_defaultFontPath.c_str(), 0.0f, &cfg, nullptr);
}

static bool fileExistsUtf8(const std::string& utf8Path) {
    if (utf8Path.empty()) return false;
    wchar_t wpath[MAX_PATH];
    if (!MultiByteToWideChar(CP_UTF8, 0, utf8Path.c_str(), -1, wpath, MAX_PATH)) return false;
    return GetFileAttributesW(wpath) != INVALID_FILE_ATTRIBUTES;
}

// ── 字体名称规范化 / 别名匹配 ──
// GDI 枚举返回本地化名称(中文系统 "微软雅黑")，配置/注册表可能用英文名
// 规范键 = 去空白/连字符/下划线/点 + 小写；再按别名表双向扩展

static std::string faceKey(const std::string& name) {
    std::string k;
    k.reserve(name.size());
    for (unsigned char c : name) {
        if (c == ' ' || c == '\t' || c == '-' || c == '_' || c == '.') continue;
        k.push_back((char)tolower(c));
    }
    return k;
}

// 中英文字体名别名表（GDI返回本地化名称，注册表/配置可能用英文名称）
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

// 名称 → 规范键集合（自身键 + 别名键）
static void addFaceKeys(const std::string& name, std::set<std::string>& keys) {
    std::string own = faceKey(name);
    if (own.empty()) return;
    keys.insert(own);
    for (int i = 0; s_fontAliases[i].zh; i++) {
        if      (own == faceKey(s_fontAliases[i].zh)) keys.insert(faceKey(s_fontAliases[i].en));
        else if (own == faceKey(s_fontAliases[i].en)) keys.insert(faceKey(s_fontAliases[i].zh));
    }
}

int findFontFamilyIndex(const std::string& name) {
    if (name.empty()) return -1;
    for (size_t i = 0; i < g_fontFamilies.size(); i++)
        if (g_fontFamilies[i].name == name) return (int)i; // 精确匹配优先
    std::set<std::string> want;
    addFaceKeys(name, want);
    if (want.empty()) return -1;
    for (size_t i = 0; i < g_fontFamilies.size(); i++) {
        std::set<std::string> have;
        addFaceKeys(g_fontFamilies[i].name, have);
        for (auto& k : want)
            if (have.count(k)) return (int)i;
    }
    return -1;
}

ImFont* ensureFontLoaded(const std::string& name) {
    int idx = findFontFamilyIndex(name);
    if (idx < 0) { // 未找到该字体: 扫描未完成时列表尚未就绪不报; 否则每个名字只记一次日志
        if (!fontScanComplete()) return nullptr;
        static std::set<std::string> s_loggedMissing;
        if (s_loggedMissing.insert(name).second)
            dbgPrint("[字体] 不可用(本机无此字体或无字体文件): %s\n", name.c_str());
        return nullptr;
    }
    FontFamily& ff = g_fontFamilies[idx];
    if (ff.font) return ff.font;         // 已加载，直接返回
    if (ff.loadFailed) return nullptr;   // 已失败，不逐帧重试
    ff.loadFailed = true;                // 先标记：下列任一失败路径日志只记一次，成功后清除

    if (ff.filePath.empty()) {
        dbgPrint("[字体] 懒加载失败(无字体文件): %s\n", name.c_str());
        return nullptr;
    }
    if (!fileExistsUtf8(ff.filePath)) {
        dbgPrint("[字体] 懒加载失败(文件不存在): %s (%s)\n", name.c_str(), ff.filePath.c_str());
        return nullptr;
    }

    ImFontConfig cfg;
    cfg.OversampleH = 1;
    cfg.OversampleV = 1;
    cfg.FontNo = ff.fontNo;
    cfg.FontLoaderFlags = fontLoaderFlags(ff.filePath, ff.fontNo, &ff.hasBitmap);

    ImFont* font = ImGui::GetIO().Fonts->AddFontFromFileTTF(
        ff.filePath.c_str(), 0.0f, &cfg,
        uiGlyphRanges());

    // 文件无法解析(非字体/损坏: FT FontSrcInit 失败无 loader 数据): 视为失败，
    // 避免 IsGlyphInFont 解引用空 face 崩溃 / 界面文字空白
    if (!font || font->Sources.Size == 0 || !font->Sources[0]->FontLoaderData) {
        dbgPrint("[字体] 懒加载失败(文件无法解析): %s (%s)\n", name.c_str(), ff.filePath.c_str());
        return nullptr;
    }

    mergeEmojiSource(font); // 挂 emoji 彩色回退源
    if (font->IsGlyphInFont(0x4E2D)) { // '中'
        dbgPrint("[字体] 懒加载: %s (%s)\n", ff.name.c_str(), ff.filePath.c_str());
    } else {
        mergeCjkFallbackSource(font); // 无CJK字形: 合并默认CJK字体为回退源，保证中文可读
        dbgPrint("[字体] 懒加载(拉丁主字体+CJK回退): %s (%s)\n", ff.name.c_str(), ff.filePath.c_str());
    }
    ff.font = font;
    ff.loadFailed = false;
    return font;
}

ImFont* getLyricsFont() {
    if (!g_config.lyricsFontName.empty()) {
        ImFont* font = ensureFontLoaded(g_config.lyricsFontName);
        // 仍不含CJK '中' 字形(无法合并回退源): 视为不可用，回退默认
        if (font && font->IsGlyphInFont(0x4E2D)) // '中'
            return font;
    }
    return nullptr;
}

ImFont* getUIFont() {
    if (!g_config.uiFontName.empty()) {
        ImFont* font = ensureFontLoaded(g_config.uiFontName);
        // 仍不含CJK '中' 字形(加载失败或无回退源): 自动回退到默认字体（保证界面文字可读）
        if (font && font->IsGlyphInFont(0x4E2D)) // '中'
            return font;
        return nullptr; // 自动回退到默认字体
    }
    return nullptr;
}

void refreshLyricsFontSelection() {
    // 无需操作，getLyricsFont() 按名称查找
    // 此函数保留供未来扩展（如通知UI更新等）
}

#ifdef _WIN32
static bool resolveFontFile(const std::string& faceName, std::string& outPath, int& outFontNo);
#endif

// CJK 回退字体候选(按优先级, 取第一个存在者): 默认字体不含CJK(非中文系统的系统字体/内置字体)时合并为回退源,
// 用户选用无CJK字体(如 Consolas)时亦用之 —— 保证中日韩界面文字在任何语言版系统上可读
static const struct { const char* path; int fontNo; } kCjkFallbackFonts[] = {
    { "C:\\Windows\\Fonts\\simsun.ttc",   1 }, // 新宋体 NSimSun(点阵)
    { "C:\\Windows\\Fonts\\msyh.ttc",     0 }, // 微软雅黑
    { "C:\\Windows\\Fonts\\simhei.ttf",   0 }, // 黑体
    { "C:\\Windows\\Fonts\\YuGothR.ttc",  0 }, // 日本語 Yu Gothic
    { "C:\\Windows\\Fonts\\malgun.ttf",   0 }, // 한국어 Malgun Gothic
    { "C:\\Windows\\Fonts\\msgothic.ttc", 0 }, // MS Gothic
};

// 系统界面字体名(任何语言版 Windows/Wine 都存在: zh-CN→Microsoft YaHei UI, en→Segoe UI, ja→Yu Gothic UI, ko→Malgun Gothic)
static std::string systemUiFontName() {
    NONCLIENTMETRICSW ncm = { sizeof(NONCLIENTMETRICSW) };
    if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0)) {
        const wchar_t* face = ncm.lfMessageFont.lfFaceName;
        if (face[0] && face[0] != L'@') {
            char utf8[128];
            WideCharToMultiByte(CP_UTF8, 0, face, -1, utf8, sizeof(utf8), nullptr, nullptr);
            return utf8;
        }
    }
    return "";
}

void loadDefaultFont() {
    ImGuiIO& io = ImGui::GetIO();
    ImGuiStyle& style = ImGui::GetStyle();

    io.Fonts->Flags |= ImFontAtlasFlags_NoBakedLines;
    style.AntiAliasedLinesUseTex = false;

    for (auto& fb : kCjkFallbackFonts) {
        if (fileExistsUtf8(fb.path)) {
            s_defaultFontPath = fb.path;
            s_defaultFontNo = fb.fontNo;
            break;
        }
    }

    // 默认字体候选: 固定中文字体 → 系统界面字体(任何语言版系统都存在) → 内置字体
    struct FontEntry { std::string path; std::string name; int fontNo; };
    std::vector<FontEntry> candidates = {
        { "C:\\Windows\\Fonts\\simsun.ttc",   "NSimSun",         1 },
        { "C:\\Windows\\Fonts\\msyh.ttc",     "Microsoft YaHei", 0 },
        { "C:\\Windows\\Fonts\\simhei.ttf",   "SimHei",          0 },
    };
    std::string sysName = systemUiFontName();
    if (!sysName.empty()) {
        std::string sysPath;
        int sysNo = 0;
#ifdef _WIN32
        if (resolveFontFile(sysName, sysPath, sysNo))
            candidates.push_back({ sysPath, sysName, sysNo });
#endif
    }

    bool fontLoaded = false;
    for (auto& fe : candidates) {
        if (!fileExistsUtf8(fe.path)) continue;
        bool hasBitmap = false;
        ImFontConfig cfg;
        cfg.OversampleH = 1;
        cfg.OversampleV = 1;
        cfg.FontNo = fe.fontNo;
        cfg.FontLoaderFlags = fontLoaderFlags(fe.path, fe.fontNo, &hasBitmap);
        ImFont* font = io.Fonts->AddFontFromFileTTF(
            fe.path.c_str(), 0.0f, &cfg,
            uiGlyphRanges());
        if (!font || font->Sources.Size == 0 || !font->Sources[0]->FontLoaderData)
            continue; // 无法解析 → 试下一个候选
        mergeEmojiSource(font); // 挂 emoji 彩色回退源
        // 默认字体不含CJK(如非中文系统的系统字体): 合并CJK回退源, 保证中日韩界面文字可读
        if (!font->IsGlyphInFont(0x4E2D) && !s_defaultFontPath.empty() &&
            _stricmp(s_defaultFontPath.c_str(), fe.path.c_str()) != 0)
            mergeCjkFallbackSource(font);
        // 注册到 g_fontFamilies，避免后续 ensureFontLoaded 重复加载同一文件
        g_fontFamilies.push_back({fe.name, fe.path, fe.fontNo, hasBitmap, font});
        dbgPrint("[字体] 默认字体: %s (%s%s)\n", fe.name.c_str(), fe.path.c_str(),
                 font->IsGlyphInFont(0x4E2D) ? "" : " +CJK回退");
        fontLoaded = true;
        break;
    }
    if (!fontLoaded) {
        ImFont* defFont = io.Fonts->AddFontDefault();
        if (defFont) {
            mergeEmojiSource(defFont); // 兜底字体同样挂 emoji 回退
            if (!s_defaultFontPath.empty()) mergeCjkFallbackSource(defFont); // 内置字体无CJK: 同样挂CJK回退
        }
        dbgPrint("[字体] 默认字体: 内置字体%s\n", s_defaultFontPath.empty() ? "" : " +CJK回退");
    }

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

// GDI 把粗体/斜体列为独立 face 名("Consolas Bold"): 剥离空格分隔的风格后缀 → 族名 + 字重/斜体
// (Light/Semibold 等是独立字体族有专属文件, 不剥)
static void splitGdiStyle(const std::string& faceName, std::string& family, int& weight, bool& italic) {
    family = faceName;
    weight = 400;
    italic = false;
    static const struct { const char* suf; int w; bool it; } styles[] = {
        { " Bold Italic",  700, true  },
        { " Bold Oblique", 700, true  },
        { " Bold",         700, false },
        { " Italic",       400, true  },
        { " Oblique",      400, true  },
    };
    for (auto& s : styles) {
        size_t n = strlen(s.suf);
        if (family.size() > n && _stricmp(family.c_str() + family.size() - n, s.suf) == 0) {
            family.erase(family.size() - n);
            weight = s.w;
            italic = s.it;
            return;
        }
    }
}

// 字体文件解析(FT 权威链优先): fccedit::ftResolveFontFace = 注册表键名候选 → FT 字面校验 → Fonts 目录直扫,
// 可应对注册表键被篡改指向已删文件(实测本机"微软雅黑"键)、HKCU 用户字体、TTC 多面索引; 失败再退回纯注册表值名匹配。
// 两者都要求文件存在。
static bool resolveFontFile(const std::string& faceName, std::string& outPath, int& outFontNo) {
    std::string family;
    int weight = 400;
    bool italic = false;
    splitGdiStyle(faceName, family, weight, italic);
    fccedit::FontFaceRef r = fccedit::ftResolveFontFace(family, weight, italic);
    if (!r.path.empty() && fileExistsUtf8(r.path)) {
        outPath = r.path;
        outFontNo = r.index;
        return true;
    }
    int no = 0;
    std::string legacy = findFontFile(faceName, &no);
    if (!legacy.empty() && fileExistsUtf8(legacy)) {
        outPath = legacy;
        outFontNo = no;
        return true;
    }
    return false;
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

    // 查找每个字体的文件路径（仅解析已存在的文件；找不到的不进入选择列表）
    const int total = (int)ctx.fonts.size();
    int found = 0;
    for (auto& pf : ctx.fonts) {
        std::string path;
        int fontNo = 0;
        if (resolveFontFile(pf.name, path, fontNo)) {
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
    dbgPrint("[字体] 后台扫描完成: %d 字体, %d 有字体文件\n", total, found);
}


#endif // _WIN32

void startFontScan() {
    if (s_scanStarted.exchange(true)) return; // 只启动一次
#ifdef _WIN32
    fcc::threads::spawn("font/scan", fontScanThread);   // #3115: 命名注册（枚举慢盘IO，退出屏障兜底回收）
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
    // 列表已就绪(扫描结果已移入 g_fontFamilies 至少一次): 之前的"未找到"不算不可用
    s_listReady.store(true, std::memory_order_release);
    if (pending.empty()) return false;

    // 仅填充字体列表（名称+路径），不加载字形（懒加载模式）
    int added = 0;
    std::set<std::string> seenPaths; // 按文件路径去重（同一TTC多个faceName）

    for (auto& pf : pending) {
        if (pf.filePath.empty()) continue; // 没找到可用字体文件

        // 去重：同一文件(不区分大小写)同一fontNo只注册一次
        std::string key = pf.filePath + ":" + std::to_string(pf.fontNo);
        std::transform(key.begin(), key.end(), key.begin(), ::tolower);
        if (seenPaths.count(key)) continue;
        seenPaths.insert(key);

        // 检查是否已存在（避免重复添加）
        bool exists = false;
        for (auto& ff : g_fontFamilies) {
            if (ff.fontNo == pf.fontNo && _stricmp(ff.filePath.c_str(), pf.filePath.c_str()) == 0) {
                // loadDefaultFont 预注册的默认字体用英文名: 换成系统显示名(如下拉框所见), 旧配置名经别名仍可匹配
                if (ff.font && ff.name != pf.name) ff.name = pf.name;
                exists = true;
                break;
            }
        }
        if (exists) continue;

        g_fontFamilies.push_back({pf.name, pf.filePath, pf.fontNo, pf.hasBitmap, nullptr});
        added++;
    }

    if (added) {
        dbgPrint("[字体] 注册: %d 个新字体到选择列表\n", added);
    }

    return added > 0;
}

bool fontScanComplete() {
    // 扫描完成且结果已移入列表：此后仍找不到的字体才算本机不可用
    return s_scanDone.load(std::memory_order_acquire) && s_listReady.load(std::memory_order_acquire);
}

// ============================================================================
// emoji 修饰序列规范化 — imgui/FreeType 无 shaping，变体/ZWJ 组合无法表达
// 移除: U+FE0F(VS16)、U+200D(ZWJ)、U+1F3FB..1F3FF(肤色)、U+1F1E6..1F1FF(国旗RI)
// 这些码点单独渲染为 '?' 或独立色块，过滤后退化为基础 emoji/组件
// ============================================================================
std::string sanitizeEmojiForImgui(const char* utf8) {
    if (!utf8) return "";
    std::string out;
    const size_t n = strlen(utf8);
    out.reserve(n);
    size_t i = 0;
    while (i < n) {
        const unsigned char c = (unsigned char)utf8[i];
        unsigned cp;
        int len;
        if (c < 0x80) {                                              // 1字节 ASCII
            cp = c; len = 1;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < n &&
                   ((unsigned char)utf8[i+1] & 0xC0) == 0x80) {      // 2字节
            cp = (unsigned((c & 0x1F)) << 6) | ((unsigned char)utf8[i+1] & 0x3F);
            len = 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < n &&
                   ((unsigned char)utf8[i+1] & 0xC0) == 0x80 &&
                   ((unsigned char)utf8[i+2] & 0xC0) == 0x80) {      // 3字节
            cp = (unsigned((c & 0x0F)) << 12) | (unsigned((unsigned char)utf8[i+1] & 0x3F) << 6) |
                 (unsigned((unsigned char)utf8[i+2]) & 0x3F);
            len = 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < n &&
                   ((unsigned char)utf8[i+1] & 0xC0) == 0x80 &&
                   ((unsigned char)utf8[i+2] & 0xC0) == 0x80 &&
                   ((unsigned char)utf8[i+3] & 0xC0) == 0x80) {      // 4字节(astral)
            cp = (unsigned((c & 0x07)) << 18) | (unsigned((unsigned char)utf8[i+1] & 0x3F) << 12) |
                 (unsigned((unsigned char)utf8[i+2] & 0x3F) << 6) | (unsigned((unsigned char)utf8[i+3]) & 0x3F);
            len = 4;
        } else {                                                     // 非法序列: 原字节保留
            cp = 0xFFFFFFFF; len = 1;
        }
        const bool drop =
            cp == 0xFE0F ||                                          // VS16 变体选择符
            cp == 0x200D ||                                          // ZWJ 零宽连接符
            (cp >= 0x1F3FB && cp <= 0x1F3FF) ||                      // 肤色修饰符
            (cp >= 0x1F1E6 && cp <= 0x1F1FF);                        // 国旗 Regional Indicator
        if (!drop) out.append(utf8 + i, (size_t)len);
        i += (size_t)len;
    }
    return out;
}
