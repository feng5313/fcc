// ============================================================================
// fcc — 字体注册表实现（懒加载模式）
// 后台异步枚举系统字体（仅查询），用户选用时按需加载字形到ImGui
// ============================================================================
#include "font_registry.h"
#include "config.h"
#include "log.h"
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

ImFont* ensureFontLoaded(const std::string& name) {
    for (auto& ff : g_fontFamilies) {
        if (ff.name == name) {
            if (ff.font) return ff.font; // 已加载，直接返回
            // 懒加载：按需调用 AddFontFromFileTTF
            if (ff.filePath.empty()) return nullptr;
#ifdef _WIN32
            wchar_t wpath[MAX_PATH];
            MultiByteToWideChar(CP_UTF8, 0, ff.filePath.c_str(), -1, wpath, MAX_PATH);
            if (GetFileAttributesW(wpath) == INVALID_FILE_ATTRIBUTES) return nullptr;
#endif
            ImFontConfig cfg;
            cfg.OversampleH = 1;
            cfg.OversampleV = 1;
            cfg.FontNo = ff.fontNo;
            cfg.FontLoaderFlags = ImGuiFreeTypeLoaderFlags_Bitmap |
                                  ImGuiFreeTypeLoaderFlags_LightHinting;

            ImFont* font = ImGui::GetIO().Fonts->AddFontFromFileTTF(
                ff.filePath.c_str(), 0.0f, &cfg,
                uiGlyphRanges());

            if (font) {
                mergeEmojiSource(font); // 挂 emoji 彩色回退源
                ff.font = font;
                dbgPrint("[字体] 懒加载: %s (%s)\n", ff.name.c_str(), ff.filePath.c_str());
                return font;
            }
            return nullptr; // 加载失败
        }
    }
    return nullptr; // 未找到该字体
}

ImFont* getLyricsFont() {
    if (!g_config.lyricsFontName.empty()) {
        ImFont* font = ensureFontLoaded(g_config.lyricsFontName);
        // 缺失字体自动替补：不含CJK字形的字体回退到默认
        if (font && font->IsGlyphInFont(0x4E2D)) // '中'
            return font;
    }
    return nullptr;
}

ImFont* getUIFont() {
    if (!g_config.uiFontName.empty()) {
        ImFont* font = ensureFontLoaded(g_config.uiFontName);
        // 缺失字体自动替补：检查是否包含基本CJK字形
        // 不含CJK字形的字体自动回退到默认字体（保证界面文字可读）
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
            ImFont* font = io.Fonts->AddFontFromFileTTF(
                utf8Path, 0.0f, &cfg,
                uiGlyphRanges());
            if (font) {
                mergeEmojiSource(font); // 挂 emoji 彩色回退源
                // 注册到 g_fontFamilies，避免后续 ensureFontLoaded 重复加载同一文件
                g_fontFamilies.push_back({fe.name, utf8Path, fe.fontNo, false, font});
                fontLoaded = true;
                break;
            }
        }
    }
    if (!fontLoaded) {
        ImFont* defFont = io.Fonts->AddFontDefault();
        if (defFont) mergeEmojiSource(defFont); // 兜底字体同样挂 emoji 回退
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
    if (pending.empty()) return false;

    // 仅填充字体列表（名称+路径），不加载字形（懒加载模式）
    bool added = false;
    std::set<std::string> seenPaths; // 按文件路径去重（同一TTC多个faceName）

    for (auto& pf : pending) {
        if (pf.filePath.empty()) continue; // 没找到文件路径

        // 去重：同一文件同一fontNo只注册一次
        std::string key = pf.filePath + ":" + std::to_string(pf.fontNo);
        if (seenPaths.count(key)) continue;
        seenPaths.insert(key);

        // 检查是否已存在（避免重复添加）
        bool exists = false;
        for (auto& ff : g_fontFamilies) {
            if (ff.filePath == pf.filePath && ff.fontNo == pf.fontNo) { exists = true; break; }
        }
        if (exists) continue;

        g_fontFamilies.push_back({pf.name, pf.filePath, pf.fontNo, pf.hasBitmap, nullptr});
        added = true;
    }

    if (added) {
        dbgPrint("[字体] 注册: %d 个新字体到选择列表\n", (int)pending.size());
    }

    return added;
}

bool fontScanComplete() {
    return s_scanDone.load(std::memory_order_acquire);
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
