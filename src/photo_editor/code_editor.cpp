// ============================================================================
// code_editor.cpp — (#15387) 元数据文本条目语法高亮编辑器实现
// 设计见 code_editor.h。分色 token 按行缓存; overlay 几何复刻 imgui
// InputTextEx multiline 绘制公式(draw_pos = frame.Min + child.DecoOuter +
// FramePadding - Scroll, draw_scroll={state.Scroll.x, 0}), 与光标/选区对齐。
// ============================================================================
#include "code_editor.h"

#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <vector>

#include "imgui_internal.h"                  // FindWindowByID/GetInputTextState/ImGuiWindow.Scroll/DecoOuter/ChildId
#include "../plugins/plugin_host.h"          // plugins().luaCheckSyntax() (#15387 lua插件导出桥)
#include <nlohmann/json.hpp>                 // JSON 语法检查/格式化(与编辑器 rpc 同源库)

#include <algorithm>                         // (#15445) find/replace 工具条
#include <regex>                             // (#15445) 查找正则(ECMAScript)
#include "../i18n.h"                         // _() 面板文案
#include "../ui_theme.h"                     // uiPx() 窗口尺寸(DPI 缩放)
#include "../ui_tooltip.h"                   // uiTip() 工具条提示
#include "../viewer.h"                       // g_viewer.showToast() 格式化失败提示
#include "../log.h"                          // LOGW(正则编译失败等非致命路径)

// ---------------------------------------------------------------------------
// Token 分段与缓存(UI线程独占; 按编辑器ID缓存, 文本哈希变化才重算)
// ---------------------------------------------------------------------------
namespace {

struct Seg { int start, len; ImU32 col; };   // start/len=相对 buffer 的字节偏移

struct CacheEntry {
    uint64_t hash = 0;
    codeedit::Lang lang = codeedit::Lang::Plain;
    std::vector<int> lineStart;              // 各行起始偏移('\n'分割, 末行=文尾)
    std::vector<std::vector<Seg>> segs;      // 与 lineStart 对齐(覆盖全部字符)
};

// (#15478风主令) 自维护选区/光标: 本 imgui fork 只有一个全局 InputTextState
// (imgui_internal.h:3800), 查找框取焦即夺走编辑器态, 且非激活期 imgui 不画选区
// (imgui_widgets.cpp:4718 RENDER_SELECTION_WHEN_INACTIVE=false) ⇒ 查找定位的选区由本
// 模块持有, 未激活时由 Editor() 按同一几何自绘高亮并把命中行滚进可视区。
struct SelfSel {
    ImGuiID id = 0;                 // 归属编辑器控件 ID(与控件同 PushID 作用域求得)
    int start = 0, end = 0;         // 字节选区(start <= end)
    bool valid = false;
    bool scrollReq = false;         // 需要把选区滚动到可视区
    int line = 1, col = 1;          // 光标行/列(1-based, 未激活时状态栏仍可用)
};
SelfSel s_self;

// 字节偏移 → 逻辑行下标(二分 lineStart)。
int lineIndexOf(const CacheEntry& c, int off) {
    int lo = 0, hi = (int)c.lineStart.size() - 1;
    while (lo < hi) {
        const int mid = (lo + hi + 1) / 2;
        if (c.lineStart[mid] <= off) lo = mid; else hi = mid - 1;
    }
    return lo;
}

// 字节偏移 → 列(行首起 UTF-8 字符计数, 1-based)。
int colOfLine(const char* buf, int lineOff, int off) {
    int col = 1;
    for (int i = lineOff; i < off; ) {
        unsigned int ch = 0;
        const int adv = ImTextCharFromUtf8(&ch, buf + i, buf + off);
        if (adv <= 0) break;
        i += adv; col++;
    }
    return col;
}

uint64_t hashText(const char* s) {
    uint64_t h = 14695981255409228386ull;    // FNV-1a 64
    for (; *s; ++s) { h ^= (uint8_t)*s; h *= 1099511628211ull; }
    return h;
}

// 配色: 依 FrameBg 亮度选亮/暗变体(深浅主题均可读)
struct Palette {
    ImU32 def, kw, str, cmt, num, lineNo;
    ImU32 tag, attr;      // (#15445) XML/HTML 标签名 / 属性名(YAML 键复用 kw)
    ImU32 gutter, curBg, lineNoCur, gutLine;   // (#15459) 行号槽底/当前行高亮/当前行号/槽分隔线
};

Palette makePalette() {
    const ImVec4 bg = ImGui::GetStyleColorVec4(ImGuiCol_FrameBg);
    const float lum = bg.x * 0.299f + bg.y * 0.587f + bg.z * 0.114f;
    Palette p;
    p.def = ImGui::GetColorU32(ImGuiCol_Text);
    if (lum < 0.5f) {   // 深色背景 → 亮色变体
        p.kw  = ImGui::GetColorU32(ImVec4(0.68f, 0.62f, 1.00f, 1.f));
        p.str = ImGui::GetColorU32(ImVec4(0.66f, 0.86f, 0.52f, 1.f));
        p.cmt = ImGui::GetColorU32(ImVec4(0.55f, 0.55f, 0.62f, 1.f));
        p.num = ImGui::GetColorU32(ImVec4(0.95f, 0.72f, 0.42f, 1.f));
        p.tag = ImGui::GetColorU32(ImVec4(0.55f, 0.80f, 1.00f, 1.f));
        p.attr= ImGui::GetColorU32(ImVec4(0.85f, 0.75f, 0.55f, 1.f));
        p.gutter = ImGui::GetColorU32(ImVec4(bg.x + 0.045f, bg.y + 0.045f, bg.z + 0.055f, 1.f));
        p.curBg  = ImGui::GetColorU32(ImVec4(1.f, 1.f, 1.f, 0.055f));
        p.gutLine= ImGui::GetColorU32(ImGuiCol_Border, 0.55f);
    } else {            // 浅色背景 → 深色变体
        p.kw  = ImGui::GetColorU32(ImVec4(0.45f, 0.28f, 0.85f, 1.f));
        p.str = ImGui::GetColorU32(ImVec4(0.18f, 0.60f, 0.24f, 1.f));
        p.cmt = ImGui::GetColorU32(ImVec4(0.45f, 0.45f, 0.50f, 1.f));
        p.num = ImGui::GetColorU32(ImVec4(0.75f, 0.42f, 0.10f, 1.f));
        p.tag = ImGui::GetColorU32(ImVec4(0.10f, 0.45f, 0.75f, 1.f));
        p.attr= ImGui::GetColorU32(ImVec4(0.60f, 0.45f, 0.15f, 1.f));
        p.gutter = ImGui::GetColorU32(ImVec4(bg.x - 0.040f, bg.y - 0.040f, bg.z - 0.045f, 1.f));
        p.curBg  = ImGui::GetColorU32(ImVec4(0.f, 0.f, 0.f, 0.055f));
        p.gutLine= ImGui::GetColorU32(ImGuiCol_Border, 0.45f);
    }
    p.lineNo = ImGui::GetColorU32(ImGuiCol_Text, 0.45f);
    p.lineNoCur = ImGui::GetColorU32(ImGuiCol_Text, 0.95f);
    return p;
}

// [start,end) 按换行拆成逐行段(跨行长注释/长字符串用); curLine 随换行推进
void emitRange(std::vector<std::vector<Seg>>& segs, int& curLine,
               int start, int end, const char* buf, ImU32 col) {
    int s = start;
    for (int i = start; i < end; ++i) {
        if (buf[i] == '\n') {
            if (i > s && curLine < (int)segs.size()) segs[curLine].push_back({ s, i - s, col });
            curLine++;
            s = i + 1;
        }
    }
    if (end > s && curLine < (int)segs.size()) segs[curLine].push_back({ s, end - s, col });
}

const char* kLuaKeywords[] = {
    "and","break","do","else","elseif","end","false","for","function","goto",
    "if","in","local","nil","not","or","return","then","until","while"
};

bool isWordChar(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || (unsigned char)c >= 0x80; }
bool isDigit(char c) { return c >= '0' && c <= '9'; }
bool isHexChar(char c) { return isDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }

// 长括号开启 "[["/[==[==]: 返回开括号总长(含等号与两括号), 0=不是
int longBracketOpen(const char* buf, int i, int n, int& eq) {
    eq = 0;
    if (i + 1 >= n || buf[i] != '[' || buf[i + 1] != '[') return 0;
    int j = i + 2;
    while (j < n && buf[j] == '=') { eq++; j++; }
    if (j < n && buf[j] == '[') return j + 1 - i;
    eq = 0;
    return 0;
}

// 从 i 起查找 "]=*]"(等号数=eq), 返回闭合结束后位置(跳过闭合), -1=未闭合
int longBracketCloseEnd(const char* buf, int i, int n, int eq) {
    for (int j = i; j + 1 < n; ++j) {
        if (buf[j] != ']') continue;
        int k = j + 1, e = 0;
        while (k < n && buf[k] == '=') { e++; k++; }
        if (e == eq && k < n && buf[k] == ']') return k + 1;
    }
    return -1;
}

void tokenizeLua(const char* buf, int n, std::vector<std::vector<Seg>>& segs) {
    const Palette pal = makePalette();
    int line = 0, i = 0;
    int defRun = -1;                 // 默认色连续段起点(-1=无)
    auto flushDef = [&](int end) {
        if (defRun >= 0 && end > defRun) emitRange(segs, line, defRun, end, buf, pal.def);
        defRun = -1;
    };
    enum State { Normal, LongComment, LongString } st = Normal;
    int longEq = 0;
    while (i < n) {
        if (st == LongComment || st == LongString) {
            flushDef(i);
            int closeEnd = longBracketCloseEnd(buf, i, n, longEq);
            int end = (closeEnd >= 0) ? closeEnd : n;
            emitRange(segs, line, i, end, buf, pal.cmt);   // 长串/长注释同灰色系
            st = Normal;
            i = end;
            continue;
        }
        char c = buf[i];
        if (c == '\n') { flushDef(i); line++; i++; continue; }
        if (c == '-' && i + 1 < n && buf[i + 1] == '-') {
            int eq = 0;
            int open = longBracketOpen(buf, i + 2, n, eq);
            if (open) { flushDef(i); st = LongComment; longEq = eq; i += 2 + open; continue; }
            flushDef(i);
            int e = i; while (e < n && buf[e] != '\n') e++;
            emitRange(segs, line, i, e, buf, pal.cmt);
            i = e;
            continue;
        }
        if (c == '[') {
            int eq = 0;
            int open = longBracketOpen(buf, i, n, eq);
            if (open) { flushDef(i); st = LongString; longEq = eq; i += open; continue; }
            defRun = (defRun < 0) ? i : defRun; i++; continue;
        }
        if (c == '"' || c == '\'') {
            flushDef(i);
            int e = i + 1;
            while (e < n && buf[e] != c && buf[e] != '\n') { if (buf[e] == '\\') e++; e++; }
            if (e < n && buf[e] == c) e++;
            emitRange(segs, line, i, e, buf, pal.str);
            i = e;
            continue;
        }
        if (isDigit(c) || (c == '.' && i + 1 < n && isDigit(buf[i + 1]))) {
            flushDef(i);
            int e = i;
            if (c == '0' && i + 1 < n && (buf[i + 1] == 'x' || buf[i + 1] == 'X')) {
                e += 2; while (e < n && isHexChar(buf[e])) e++;
            } else {
                if (buf[e] == '.') e++;
                while (e < n && (isDigit(buf[e]) || buf[e] == '.')) e++;
                if (e < n && (buf[e] == 'e' || buf[e] == 'E')) {
                    int k = e + 1; if (k < n && (buf[k] == '+' || buf[k] == '-')) k++;
                    if (k < n && isDigit(buf[k])) { e = k; while (e < n && isDigit(buf[e])) e++; }
                }
            }
            emitRange(segs, line, i, e, buf, pal.num);
            i = e;
            continue;
        }
        if (isWordChar(c)) {
            flushDef(i);
            int e = i; while (e < n && isWordChar(buf[e])) e++;
            bool kw = false;
            int len = e - i;
            for (const char* k : kLuaKeywords)
                if ((int)strlen(k) == len && !strncmp(buf + i, k, len)) { kw = true; break; }
            emitRange(segs, line, i, e, buf, kw ? pal.kw : pal.def);
            i = e;
            continue;
        }
        if (defRun < 0) defRun = i;   // 标点/空白: 默认色连续段
        i++;
    }
    flushDef(n);
}

void tokenizeJson(const char* buf, int n, std::vector<std::vector<Seg>>& segs) {
    const Palette pal = makePalette();
    int line = 0, i = 0;
    int defRun = -1;
    auto flushDef = [&](int end) {
        if (defRun >= 0 && end > defRun) emitRange(segs, line, defRun, end, buf, pal.def);
        defRun = -1;
    };
    while (i < n) {
        char c = buf[i];
        if (c == '\n') { flushDef(i); line++; i++; continue; }
        if (c == '"') {
            flushDef(i);
            int e = i + 1;
            while (e < n && buf[e] != '"' && buf[e] != '\n') { if (buf[e] == '\\') e++; e++; }
            if (e < n && buf[e] == '"') e++;
            // key 判定: 其后首个非空白是 ':' → 键色; 否则字符串色
            int k = e; while (k < n && (buf[k]==' '||buf[k]=='\t'||buf[k]=='\r'||buf[k]=='\n')) k++;
            emitRange(segs, line, i, e, buf, (k < n && buf[k] == ':') ? pal.kw : pal.str);
            i = e;
            continue;
        }
        if (isDigit(c) || (c == '-' && i + 1 < n && isDigit(buf[i + 1]))) {
            flushDef(i);
            int e = i + (c == '-' ? 1 : 0);
            while (e < n && isDigit(buf[e])) e++;
            if (e < n && buf[e] == '.') { e++; while (e < n && isDigit(buf[e])) e++; }
            if (e < n && (buf[e] == 'e' || buf[e] == 'E')) {
                int k = e + 1; if (k < n && (buf[k] == '+' || buf[k] == '-')) k++;
                if (k < n && isDigit(buf[k])) { e = k; while (e < n && isDigit(buf[e])) e++; }
            }
            emitRange(segs, line, i, e, buf, pal.num);
            i = e;
            continue;
        }
        if (isWordChar(c)) {
            flushDef(i);
            int e = i; while (e < n && isWordChar(buf[e])) e++;
            int len = e - i;
            bool lit = (len == 4 && (!strncmp(buf + i, "true", 4) || !strncmp(buf + i, "null", 4))) ||
                       (len == 5 && !strncmp(buf + i, "false", 5));
            emitRange(segs, line, i, e, buf, lit ? pal.kw : pal.def);
            i = e;
            continue;
        }
        if (defRun < 0) defRun = i;   // 结构符号/空白: 默认色
        i++;
    }
    flushDef(n);
}

// 从 i 起查找子串 pat(长度 plen), 返回起始位置; -1=未找到。
int findSub(const char* buf, int n, int i, const char* pat, int plen) {
    for (; i + plen <= n; ++i) if (!memcmp(buf + i, pat, plen)) return i;
    return -1;
}

// YAML 分色: 注释(#)/键(到冒号)/引号串/数字/布尔字面量 + 块标量(| >)整段串色。
void tokenizeYaml(const char* buf, int n, std::vector<std::vector<Seg>>& segs) {
    const Palette pal = makePalette();
    int line = 0, i = 0;
    int defRun = -1;
    auto flushDef = [&](int end) {
        if (defRun >= 0 && end > defRun) emitRange(segs, line, defRun, end, buf, pal.def);
        defRun = -1;
    };
    auto isNameChar = [](char c) { return isWordChar(c) || c == '-' || c == '.'; };
    int blockIndent = -1;              // 块标量生效缩进(-1=无)
    while (i < n) {
        if (buf[i] == '\n') { flushDef(i); line++; i++; continue; }
        // 行首缩进(块标量边界判定/键起始判定)
        int ls = i; while (ls > 0 && buf[ls - 1] != '\n') ls--;
        int indent = 0; while (ls + indent < i && buf[ls + indent] == ' ') indent++;
        if (blockIndent >= 0 && indent > blockIndent) {
            flushDef(i);
            int e = i; while (e < n && buf[e] != '\n') e++;
            emitRange(segs, line, i, e, buf, pal.str);
            i = e; continue;
        }
        blockIndent = -1;
        if (buf[i] == '#') {
            flushDef(i);
            int e = i; while (e < n && buf[e] != '\n') e++;
            emitRange(segs, line, i, e, buf, pal.cmt);
            i = e; continue;
        }
        if (buf[i] == '"' || buf[i] == '\'') {
            flushDef(i);
            char q = buf[i]; int e = i + 1;
            while (e < n && buf[e] != q && buf[e] != '\n') { if (buf[e] == '\\') e++; e++; }
            if (e < n && buf[e] == q) e++;
            emitRange(segs, line, i, e, buf, pal.str);
            i = e; continue;
        }
        // 键: 行首起连续名字符后紧跟 ':'(其后空白/行尾)
        if (ls == i && isNameChar(buf[i])) {
            int j = i; while (j < n && isNameChar(buf[j])) j++;
            if (j < n && buf[j] == ':' && (j + 1 >= n || buf[j + 1] == ' ' || buf[j + 1] == '\n' || buf[j + 1] == '\t')) {
                flushDef(i);
                emitRange(segs, line, i, j + 1, buf, pal.kw);      // 键含冒号
                i = j + 1;
                int k = i; while (k < n && buf[k] == ' ') k++;
                if (k < n && (buf[k] == '|' || buf[k] == '>')) blockIndent = indent;
                continue;
            }
            defRun = (defRun < 0) ? i : defRun; i = j; continue;
        }
        if (isDigit(buf[i]) || (buf[i] == '-' && i + 1 < n && isDigit(buf[i + 1]))) {
            flushDef(i);
            int e = i + (buf[i] == '-' ? 1 : 0);
            while (e < n && (isDigit(buf[e]) || buf[e] == '.' || buf[e] == 'e' || buf[e] == 'E' ||
                             buf[e] == '+' || buf[e] == '-')) e++;
            emitRange(segs, line, i, e, buf, pal.num);
            i = e; continue;
        }
        if (isWordChar(buf[i])) {
            flushDef(i);
            int e = i; while (e < n && isWordChar(buf[e])) e++;
            int len = e - i;
            bool lit = (len == 4 && (!strncmp(buf + i, "true", 4) || !strncmp(buf + i, "null", 4))) ||
                       (len == 5 && (!strncmp(buf + i, "false", 5) || !strncmp(buf + i, "yes", 5))) ||
                       (len == 2 && (!strncmp(buf + i, "no", 2)));
            emitRange(segs, line, i, e, buf, lit ? pal.kw : pal.def);
            i = e; continue;
        }
        if (defRun < 0) defRun = i;
        i++;
    }
    flushDef(n);
}

// XML/HTML 分色: 注释/声明/CDATA/标签名/属性名/属性值/实体。
void tokenizeXml(const char* buf, int n, std::vector<std::vector<Seg>>& segs) {
    const Palette pal = makePalette();
    int line = 0, i = 0;
    int defRun = -1;
    auto flushDef = [&](int end) {
        if (defRun >= 0 && end > defRun) emitRange(segs, line, defRun, end, buf, pal.def);
        defRun = -1;
    };
    auto isTagNameChar = [](char c) { return isWordChar(c) || c == '-' || c == '.' || c == ':'; };
    while (i < n) {
        char c = buf[i];
        if (c == '\n') { flushDef(i); line++; i++; continue; }
        if (c == '<' && i + 4 <= n && !memcmp(buf + i, "<!--", 4)) {
            flushDef(i);
            int close = findSub(buf, n, i + 4, "-->", 3);
            int e = (close >= 0) ? close + 3 : n;
            emitRange(segs, line, i, e, buf, pal.cmt);
            i = e; continue;
        }
        if (c == '<' && i + 1 < n && buf[i + 1] == '?') {
            flushDef(i);
            int close = findSub(buf, n, i + 2, "?>", 2);
            int e = (close >= 0) ? close + 2 : n;
            emitRange(segs, line, i, e, buf, pal.cmt);
            i = e; continue;
        }
        if (c == '<' && i + 9 <= n && !memcmp(buf + i, "<![CDATA[", 9)) {
            flushDef(i);
            int close = findSub(buf, n, i + 9, "]]>", 3);
            int e = (close >= 0) ? close + 3 : n;
            emitRange(segs, line, i, e, buf, pal.str);
            i = e; continue;
        }
        if (c == '<') {
            flushDef(i);
            emitRange(segs, line, i, i + 1, buf, pal.tag);
            int j = i + 1;
            if (j < n && buf[j] == '/') { emitRange(segs, line, j, j + 1, buf, pal.tag); j++; }
            int ts = j; while (j < n && isTagNameChar(buf[j])) j++;
            if (j > ts) emitRange(segs, line, ts, j, buf, pal.tag);
            i = j;
            while (i < n && buf[i] != '>') {                   // 属性区
                if (buf[i] == '\n') { flushDef(i); line++; i++; continue; }
                if (buf[i] == '"' || buf[i] == '\'') {
                    flushDef(i);
                    char q = buf[i]; int e = i + 1;
                    while (e < n && buf[e] != q && buf[e] != '\n') e++;
                    if (e < n && buf[e] == q) e++;
                    emitRange(segs, line, i, e, buf, pal.str);
                    i = e; continue;
                }
                if (isTagNameChar(buf[i])) {
                    flushDef(i);
                    int e = i; while (e < n && isTagNameChar(buf[e])) e++;
                    emitRange(segs, line, i, e, buf, pal.attr);
                    i = e; continue;
                }
                if (defRun < 0) defRun = i; i++;               // '='/空白
            }
            if (i < n && buf[i] == '>') { flushDef(i); emitRange(segs, line, i, i + 1, buf, pal.tag); i++; }
            continue;
        }
        if (c == '&') {                                        // 实体 &amp; &#10;
            flushDef(i);
            int e = i + 1; while (e < n && buf[e] != ';' && e - i < 12) e++;
            if (e < n && buf[e] == ';') e++;
            emitRange(segs, line, i, e, buf, pal.num);
            i = e; continue;
        }
        if (defRun < 0) defRun = i;                            // 文本节点
        i++;
    }
    flushDef(n);
}

CacheEntry& cacheFor(ImGuiID id, codeedit::Lang lang, const char* buf) {
    static std::unordered_map<ImGuiID, CacheEntry> s_cache;
    CacheEntry& c = s_cache[id];
    uint64_t h = hashText(buf);
    if (c.hash != h || c.lang != lang) {
        c.hash = h; c.lang = lang;
        c.lineStart.clear(); c.segs.clear();
        int n = (int)strlen(buf);
        int lines = 1, last = 0;
        for (int i = 0; i < n; ++i) if (buf[i] == '\n') { c.lineStart.push_back(last); last = i + 1; lines++; }
        c.lineStart.push_back(last);
        c.segs.resize(lines);
        if (lang == codeedit::Lang::Lua) tokenizeLua(buf, n, c.segs);
        else if (lang == codeedit::Lang::Json) tokenizeJson(buf, n, c.segs);
        else if (lang == codeedit::Lang::Yaml) tokenizeYaml(buf, n, c.segs);
        else if (lang == codeedit::Lang::Xml) tokenizeXml(buf, n, c.segs);
    }
    return c;
}

} // namespace

// ---------------------------------------------------------------------------
// 公开接口
// ---------------------------------------------------------------------------
namespace codeedit {

Lang LangFromName(const char* name) {
    if (!name) return Lang::Plain;
    size_t len = strlen(name);
    auto endsWithCi = [&](const char* suf) {
        size_t sl = strlen(suf);
        if (len < sl) return false;
        for (size_t i = 0; i < sl; ++i) {
            char a = name[len - sl + i];
            if (a >= 'A' && a <= 'Z') a += 32;
            if (a != suf[i]) return false;
        }
        return true;
    };
    if (endsWithCi(".lua")) return Lang::Lua;
    if (endsWithCi(".json")) return Lang::Json;
    if (endsWithCi(".yaml") || endsWithCi(".yml")) return Lang::Yaml;
    if (endsWithCi(".xml") || endsWithCi(".html") || endsWithCi(".htm")) return Lang::Xml;
    return Lang::Plain;
}

Lang LangResolve(Lang want, const char* name, const char* text) {
    if (want != Lang::Auto) return want;
    Lang byName = LangFromName(name);
    if (byName != Lang::Plain) return byName;
    // 内容嗅探: 首个非空白是 '{'/'[' → JSON(元数据条目常无扩展名)
    const char* p = text ? text : "";
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p == '{' || *p == '[') return Lang::Json;
    return Lang::Plain;
}

const char* LangLabel(Lang lang) {
    switch (lang) {
        case Lang::Auto: return _("自动");
        case Lang::Lua:  return "Lua";
        case Lang::Json: return "JSON";
        case Lang::Yaml: return "YAML";
        case Lang::Xml:  return "XML/HTML";
        case Lang::Plain: break;
    }
    return _("纯文本");
}

// (#15477风主令) 缓冲扩容回调: InputText 激活期按 buf_size 截断键入(缓冲容量==文本
// 长度时字符一律丢失), CallbackResize 让宿主 vector 随需增长。
static int InputTextResizeCb(ImGuiInputTextCallbackData* data) {
    if (data->EventFlag == ImGuiInputTextFlags_CallbackResize) {
        auto* v = static_cast<std::vector<char>*>(data->UserData);
        v->resize(data->BufSize);
        (*v)[data->BufSize - 1] = 0;
        data->Buf = v->data();
    }
    return 0;
}

bool Editor(const char* label, char* buf, size_t bufSize, const ImVec2& size,
            Lang lang, bool readOnly, std::vector<char>* grow) {
    if (lang == Lang::Auto) lang = Lang::Plain;   // Auto 由调用方解析(此处兜底不高亮)
    ImGuiStyle& style = ImGui::GetStyle();
    const float fs = ImGui::GetFontSize();
    const float gutW = ImGui::CalcTextSize("9999").x + style.FramePadding.x * 2;

    float w = size.x;
    if (w < 0) w = ImGui::GetContentRegionAvail().x;
    const float widgetW = ImMax(60.0f, w - gutW);

    // 行号列占位, 编辑器放其右侧
    ImGui::Dummy(ImVec2(gutW, 0));
    ImGui::SameLine(0, 1);

    // 透明文字: InputTextEx 见 text_col A_MASK==0 跳过正文绘制(光标/选区仍画)
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_TextDisabled, ImVec4(0, 0, 0, 0));
    const ImGuiInputTextFlags flags = readOnly
        ? ImGuiInputTextFlags_ReadOnly
        : (grow ? ImGuiInputTextFlags_CallbackResize : 0);
    bool edited = ImGui::InputTextMultiline(label, buf, bufSize, ImVec2(widgetW, size.y),
                                            flags, grow ? InputTextResizeCb : nullptr, grow);
    ImGui::PopStyleColor(2);
    if (grow) buf = grow->data();   // 扩容回调可能 realloc → 后续自绘取新指针

    const ImGuiID id = ImGui::GetID(label);
    // InputTextMultiline 的内部 child 窗口: 其 window->ID 是名称哈希
    // ("parent/label_%08x"), 控件 id 存于 ChildId(imgui_internal.h:2733) → 按
    // ChildId 匹配(FindWindowByID(GetID) 查不到)。
    ImGuiWindow* child = nullptr;
    for (ImGuiWindow* w : GImGui->Windows)   // GImGui: imgui_internal.h 全局上下文
        if (w->ChildId == id) { child = w; break; }
    if (!child) return edited;   // 被裁剪未渲染(子窗口缺席)/首帧

    const ImVec2 itemMin = ImGui::GetItemRectMin();
    const ImVec2 itemMax = ImGui::GetItemRectMax();
    ImGuiInputTextState* ts = ImGui::GetInputTextState(id);   // 紧随本控件=本帧状态(无其他输入件插入)
    const bool active = ImGui::IsItemActive();                // g.ActiveId==id(编辑态在手)

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const Palette pal = makePalette();
    const CacheEntry& c = cacheFor(id, lang, buf);
    const int nLines = (int)c.lineStart.size();
    const int textLen = (int)strlen(buf);

    // 选区镜像: 激活期以 imgui(点击/拖选)为准, 未激活期沿用自维护值(查找命中)。
    if (ts && ts->Stb) {
        s_self.id = id;
        if (active) { s_self.start = ts->GetSelectionStart(); s_self.end = ts->GetSelectionEnd(); }
        s_self.valid = true;
    } else if (s_self.valid && s_self.id == id) {
        s_self.start = ImClamp(s_self.start, 0, textLen);
        s_self.end = ImClamp(s_self.end, 0, textLen);
    } else {
        s_self.valid = false;
    }

    const float clipTop = itemMin.y + child->DecoOuterSizeY1;
    const float clipBot = itemMax.y - child->DecoOuterSizeY2;
    float sx = child->Scroll.x + (ts ? ts->Scroll.x : 0.f);
    float sy = child->Scroll.y;

    // 未激活(imgui 无光标, 不会跟随)时把选区滚进可视区 — 查找命中标点后可见。
    if (s_self.scrollReq && s_self.id == id) {
        s_self.scrollReq = false;
        if (!active && nLines > 0) {
            const int selLine = lineIndexOf(c, ImMin(s_self.start, textLen));
            const float viewH = clipBot - clipTop;
            const float yAbs = style.FramePadding.y + selLine * fs;   // 不含 Scroll 的文本坐标
            if (yAbs < sy + fs) child->Scroll.y = ImMax(0.f, yAbs - viewH * 0.35f);
            else if (yAbs + fs > sy + viewH) child->Scroll.y = yAbs + fs - viewH * 0.75f;
            const float xSel = ImGui::CalcTextSize(buf + c.lineStart[selLine],
                                                   buf + ImMin(s_self.start, textLen)).x;
            if (xSel < sx) child->Scroll.x = ImMax(0.f, xSel - widgetW * 0.25f);
            else if (xSel > sx + widgetW - fs * 4.f) child->Scroll.x = xSel - widgetW * 0.6f;
            sx = child->Scroll.x + (ts ? ts->Scroll.x : 0.f);
            sy = child->Scroll.y;
        }
    }

    // 复刻 imgui draw_pos(文本原点): frame.Min + DecoOuter + FramePadding - Scroll
    const ImVec2 origin(itemMin.x + child->DecoOuterSizeX1 + style.FramePadding.x - sx,
                        itemMin.y + child->DecoOuterSizeY1 + style.FramePadding.y - sy);

    int n0 = 0;
    if (sy > style.FramePadding.y) n0 = (int)((sy - style.FramePadding.y) / fs);
    int n1 = n0 + (int)((clipBot - clipTop) / fs) + 2;
    if (n1 > nLines) n1 = nLines;

    // 光标(激活=imgui 光标, 未激活=自维护选区起点)所在行: 二分 lineStart — 高亮+行号强调
    int caretLine = -1;
    const int caretOff = (ts && ts->Stb) ? ImClamp(ts->GetCursorPos(), 0, textLen)
        : (s_self.valid && s_self.id == id ? ImMin(s_self.start, textLen) : -1);
    if (caretOff >= 0 && nLines > 0) {
        caretLine = lineIndexOf(c, caretOff);
        s_self.line = caretLine + 1;
        s_self.col = colOfLine(buf, c.lineStart[caretLine], caretOff);
    }

    const float gutR = itemMin.x - 2.f;              // 行号槽范围(Dummy 列, 编辑器左缘外)
    const float gutL = itemMin.x - gutW - 6.f;
    // 底层: 行号槽底 + 槽/正文分隔线 + 当前行整行高亮(文字后画, 保证在上层)
    dl->AddRectFilled(ImVec2(gutL, clipTop), ImVec2(gutR, clipBot), pal.gutter);
    dl->AddLine(ImVec2(itemMin.x - 1.f, clipTop), ImVec2(itemMin.x - 1.f, clipBot), pal.gutLine);
    if (caretLine >= n0 && caretLine < n1) {
        const float y = origin.y + caretLine * fs;
        dl->AddRectFilled(ImVec2(gutL, y),
                          ImVec2(itemMax.x - child->DecoOuterSizeX2, y + fs), pal.curBg);
    }

    dl->PushClipRect(ImVec2(itemMin.x + child->DecoOuterSizeX1, clipTop),
                     ImVec2(itemMax.x - child->DecoOuterSizeX2, clipBot), true);
    // 查找命中高亮: imgui 仅在激活时画选区 ⇒ 未激活时按同一几何(行×CalcTextSize)自绘。
    if (!active && s_self.valid && s_self.id == id && s_self.end > s_self.start && nLines > 0) {
        const ImU32 selCol = ImGui::GetColorU32(ImGuiCol_TextSelectedBg);
        for (int ln = n0; ln < n1; ++ln) {
            const int ls = c.lineStart[ln];
            const int le = (ln + 1 < nLines) ? c.lineStart[ln + 1] : textLen;
            if (le <= s_self.start || ls >= s_self.end) continue;
            const int a = ImMax(s_self.start, ls);
            const int b = ImMin(s_self.end, le);
            const float y = origin.y + ln * fs;
            const float x0 = (a > ls) ? origin.x + ImGui::CalcTextSize(buf + ls, buf + a).x : origin.x;
            float x1 = origin.x + ImGui::CalcTextSize(buf + ls, buf + b).x;
            if (b == le && le > 0 && buf[le - 1] == '\n') x1 += 3.f;   // 跨行选区延伸到行尾
            dl->AddRectFilled(ImVec2(x0, y), ImVec2(ImMax(x1, x0 + 2.f), y + fs), selCol);
        }
    }
    for (int ln = n0; ln < n1; ++ln) {
        const float y = origin.y + ln * fs;
        const int ls = c.lineStart[ln];
        const int le = (ln + 1 < nLines) ? c.lineStart[ln + 1] : textLen;   // 含换行符(不画)
        float x = origin.x;
        if (lang == Lang::Plain) {   // 无 token 化: 整行默认色(覆盖全部可见字符)
            int drawLen = le - ls;
            if (drawLen > 0 && buf[ls + drawLen - 1] == '\r') drawLen--;
            if (drawLen > 0) dl->AddText(ImVec2(x, y), pal.def, buf + ls, buf + ls + drawLen);
            continue;
        }
        for (const Seg& s : c.segs[ln]) {
            int drawLen = s.len;
            const char* sp = buf + s.start;
            if (drawLen > 0 && sp[drawLen - 1] == '\r') drawLen--;          // \r(CRLF)不画
            if (drawLen <= 0) continue;
            dl->AddText(ImVec2(x, y), s.col, sp, sp + drawLen);
            x += ImGui::CalcTextSize(sp, sp + drawLen).x;                   // 同字体度量→与整行绘制对齐
        }
        (void)le;
    }
    dl->PopClipRect();

    // 行号列: 与文本行同 y, 右对齐贴编辑器左缘
    dl->PushClipRect(ImVec2(itemMin.x - gutW - 8, clipTop), ImVec2(itemMin.x - 2, clipBot), true);
    char numBuf[16];
    for (int ln = n0; ln < n1; ++ln) {
        snprintf(numBuf, sizeof(numBuf), "%d", ln + 1);
        const float nw = ImGui::CalcTextSize(numBuf).x;
        dl->AddText(ImVec2(itemMin.x - 6 - nw, origin.y + ln * fs),
                    ln == caretLine ? pal.lineNoCur : pal.lineNo, numBuf);
    }
    dl->PopClipRect();
    return edited;
}

// HTML 空元素(无闭合标签), XML 标签配对校验按空元素放行。
bool htmlVoidElement(const std::string& tag) {
    static const char* kVoid[] = {
        "area","base","br","col","embed","hr","img","input","link","meta",
        "param","source","track","wbr"
    };
    for (const char* v : kVoid) if (v == tag) return true;
    return false;
}

// XML/HTML 标签配对自校验(轻量): 跳过注释/PI/CDATA, 空元素与自闭合放行。
bool checkXmlTags(const char* text, std::string& err) {
    std::vector<std::pair<std::string, int>> stack;   // (标签名, 行号)
    int line = 1;
    for (int i = 0; text[i]; ++i) {
        if (text[i] == '\n') { line++; continue; }
        if (text[i] != '<') continue;
        if (!strncmp(text + i, "<!--", 4)) {
            int e = findSub(text, (int)strlen(text), i + 4, "-->", 3);
            if (e < 0) { err = _("注释未闭合"); return true; }
            for (int k = i; k < e; ++k) if (text[k] == '\n') line++;
            i = e + 2; continue;
        }
        if (text[i + 1] == '?') {
            int e = findSub(text, (int)strlen(text), i + 2, "?>", 2);
            if (e < 0) { err = _("处理指令未闭合"); return true; }
            for (int k = i; k < e; ++k) if (text[k] == '\n') line++;
            i = e + 1; continue;
        }
        if (!strncmp(text + i, "<![CDATA[", 9)) {
            int e = findSub(text, (int)strlen(text), i + 9, "]]>", 3);
            if (e < 0) { err = "CDATA"; return true; }
            for (int k = i; k < e; ++k) if (text[k] == '\n') line++;
            i = e + 2; continue;
        }
        int j = i + 1;
        bool closing = (text[j] == '/');
        if (closing) j++;
        int ts = j;
        while (text[j] && text[j] != '>' && text[j] != ' ' && text[j] != '\t' && text[j] != '\n' &&
               text[j] != '/' && text[j] != '?' && isWordChar(text[j])) j++;
        if (j == ts) continue;                       // '<' 后非标签名(文本里的裸 <)
        std::string tag(text + ts, text + j);
        int e = findSub(text, (int)strlen(text), j, ">", 1);
        if (e < 0) { err = _("标签未闭合"); return true; }
        bool selfClose = (e > 0 && text[e - 1] == '/');
        for (int k = i; k < e; ++k) if (text[k] == '\n') line++;
        if (closing) {
            if (stack.empty() || stack.back().first != tag) {
                char msg[192];
                snprintf(msg, sizeof(msg), _("行%d: </%s> 没有匹配的开始标签"), line, tag.c_str());
                err = msg; return true;
            }
            stack.pop_back();
        } else if (!selfClose && !htmlVoidElement(tag)) {
            stack.push_back({ tag, line });
        }
        i = e; continue;
    }
    if (!stack.empty()) {
        char msg[192];
        snprintf(msg, sizeof(msg), _("行%d: <%s> 未闭合"), stack.back().second, stack.back().first.c_str());
        err = msg; return true;
    }
    return false;
}

// YAML 轻量校验: 缩进制表符 + 流式括号/引号闭合(无 libyaml, 只报结构性错误)。
bool checkYamlText(const char* text, std::string& err) {
    int line = 1, depth = 0;
    bool inQuote = false; char q = 0;
    char errBuf[128];
    for (int i = 0; text[i]; ++i) {
        char c = text[i];
        if (c == '\n') { line++; inQuote = false; continue; }
        if (inQuote) {
            if (c == '\\') { i++; continue; }
            if (c == q) inQuote = false;
            continue;
        }
        if (c == '"' || c == '\'') { inQuote = true; q = c; continue; }
        // 注释: 跳到行尾前一字符(换行仍由主循环计数)
        if (c == '#') { while (text[i + 1] && text[i + 1] != '\n') i++; continue; }
        if (c == '[' || c == '{') depth++;
        else if (c == ']' || c == '}') {
            if (--depth < 0) {
                snprintf(errBuf, sizeof(errBuf), _("行%d: 多余的 ]/}"), line);
                err = errBuf; return true;
            }
        } else if (c == '\t') {
            // 制表符出现在缩进区(行首或其前只有空格) = YAML 非法缩进
            int k = i - 1;
            while (k >= 0 && text[k] == ' ') k--;
            if (k < 0 || text[k] == '\n') {
                snprintf(errBuf, sizeof(errBuf), _("行%d: 缩进不能使用制表符"), line);
                err = errBuf; return true;
            }
        }
    }
    if (depth > 0) {
        snprintf(errBuf, sizeof(errBuf), _("[/{ 未闭合(%d)"), depth);
        err = errBuf; return true;
    }
    return false;
}

bool CheckSyntax(const char* text, Lang lang, std::string& err) {
    err.clear();
    if (!text || !text[0] || lang == Lang::Plain || lang == Lang::Auto) return false;
    // 按内容哈希缓存(UI 每帧调用, 文本未变=复用上次结论; LuaJIT 编译与 json
    // parse 均只读, 64KB 上限内毫秒级, 缓存纯省重复开销)。
    static std::unordered_map<uint64_t, std::pair<bool, std::string>> s_chkCache;
    uint64_t h = hashText(text);
    h ^= (uint64_t)lang * 0x9ddfea08eb382d69ull;
    auto it = s_chkCache.find(h);
    if (it != s_chkCache.end()) { err = it->second.second; return it->second.first; }
    if (s_chkCache.size() > 64) s_chkCache.clear();   // UI 并发条目有限, 防累积
    bool bad = false;
    if (lang == Lang::Lua) {
        char buf[512];
        int r = plugins().luaCheckSyntax(text, buf, (int)sizeof(buf));
        if (r == 1) { err = buf; bad = true; }
        // -1=插件缺席/不可用 → 不缓存(插件可能稍后加载)
        if (r == -1) return false;
    } else if (lang == Lang::Xml) {
        bad = checkXmlTags(text, err);
    } else if (lang == Lang::Yaml) {
        bad = checkYamlText(text, err);
    } else {
        try {
            nlohmann::json parsed = nlohmann::json::parse(text);
            (void)parsed;   // 仅做有效性检查, 结果不消费(nodiscard 消声)
        } catch (const nlohmann::json::exception& e) {
            err = e.what();
            bad = true;
        }
    }
    s_chkCache[h] = { bad, err };
    return bad;
}

// ── (#15445) 标准编辑命令: 作用于 label 对应 InputText 状态 ──────────────
// imgui InputText 内部键码(imgui_widgets.cpp STB_TEXTEDIT_K_* 宏为文件局部
// 定义不导出; 取值自 1.90 起稳定, imgui 升级时须同步核对)。
static constexpr int kStbDelete = 0x200008;   // STB_TEXTEDIT_K_DELETE
static constexpr int kStbUndo   = 0x20000A;   // STB_TEXTEDIT_K_UNDO
static constexpr int kStbRedo   = 0x20000B;   // STB_TEXTEDIT_K_REDO

static ImGuiInputTextState* stateFor(const char* label) {
    return ImGui::GetInputTextState(ImGui::GetID(label));
}

// 选区(无选区=全文)复制到系统剪贴板(同 imgui Ctrl+C 语义)。
static bool copySelectionToClipboard(ImGuiInputTextState* st) {
    const int a = st->HasSelection() ? ImMin(st->GetSelectionStart(), st->GetSelectionEnd()) : 0;
    const int b = st->HasSelection() ? ImMax(st->GetSelectionStart(), st->GetSelectionEnd()) : st->TextLen;
    if (b <= a || !st->TextA.Data) return false;
    std::string s(st->TextA.Data + a, (size_t)(b - a));
    ImGui::SetClipboardText(s.c_str());
    return true;
}

bool stateAlive(const char* label) {
    ImGuiInputTextState* st = stateFor(label);
    return st && st->Stb != nullptr;
}

bool RunCmd(const char* label, Cmd cmd) {
    ImGuiInputTextState* st = stateFor(label);
    if (!st || !st->Stb) return false;
    const bool readOnly = (st->Flags & ImGuiInputTextFlags_ReadOnly) != 0;
    switch (cmd) {
        case Cmd::Undo:
        case Cmd::Redo:
            if (readOnly) return false;
            st->OnKeyPressed(cmd == Cmd::Undo ? kStbUndo : kStbRedo);
            st->ClearSelection();
            st->CursorAnimReset();
            st->CursorFollow = true;
            return true;
        case Cmd::SelectAll:                       // 只读也可全选(便于复制)
            st->SelectAll();
            st->CursorFollow = true;
            return true;
        case Cmd::Copy:
            return copySelectionToClipboard(st);
        case Cmd::Cut: {
            if (readOnly) return false;
            if (!copySelectionToClipboard(st)) return false;
            if (!st->HasSelection()) st->SelectAll();   // 无选区=剪切全文(同 imgui)
            st->OnKeyPressed(kStbDelete);
            st->CursorFollow = true;
            return true;
        }
        case Cmd::Paste: {
            if (readOnly) return false;
            const char* clip = ImGui::GetClipboardText();
            if (!clip || !clip[0]) return false;
            const char* clipEnd = clip + strlen(clip);
            for (const char* s = clip; s < clipEnd; ) {
                unsigned int ch = 0;
                int adv = ImTextCharFromUtf8(&ch, s, clipEnd);
                if (adv <= 0) break;                       // 非法 UTF-8: 停止(防死循环)
                s += adv;
                if (ch == '\r') continue;                  // CRLF→LF
                if (ch < 32 && ch != '\n' && ch != '\t') continue;
                st->OnCharPressed(ch);
            }
            st->CursorFollow = true;
            return true;
        }
    }
    return false;
}

Caret caretInfo(const char* label) {
    Caret c;
    ImGuiInputTextState* st = stateFor(label);
    if (st && st->Stb) {
        const char* txt = st->GetText();
        const int len = st->TextLen;
        const int pos = ImClamp(st->GetCursorPos(), 0, len);
        c.line = 1; c.col = 1;
        int lastNl = -1;
        for (int i = 0; i < pos; ++i) if (txt[i] == '\n') { c.line++; lastNl = i; }
        for (int i = lastNl + 1; i < pos; ) {
            unsigned int ch = 0;
            int adv = ImTextCharFromUtf8(&ch, txt + i, txt + len);
            if (adv <= 0) break;
            i += adv; c.col++;
        }
        const int a = st->GetSelectionStart(), b = st->GetSelectionEnd();
        c.selBytes = ImMax(0, b - a);
        c.valid = true;
        return c;
    }
    // 态被查找框夺走(#15478) → 回落自维护光标/选区(Editor() 每帧更新)。
    if (s_self.valid && s_self.id == ImGui::GetID(label)) {
        c.valid = true; c.line = s_self.line; c.col = s_self.col;
        c.selBytes = ImMax(0, s_self.end - s_self.start);
    }
    return c;
}

void selectRange(const char* label, int start, int end) {
    if (end < start) { const int t = start; start = end; end = t; }
    s_self.id = ImGui::GetID(label);
    s_self.start = start; s_self.end = end;
    s_self.valid = true; s_self.scrollReq = true;
    ImGuiInputTextState* st = stateFor(label);
    if (st && st->Stb) {                   // 编辑态在手: 同步 imgui(光标/选区/滚动跟随)
        const int a = ImClamp(start, 0, st->TextLen), b = ImClamp(end, 0, st->TextLen);
        st->SetSelection(a, b);
        st->CursorAnimReset();
        st->CursorFollow = true;
        // 本帧已请求重载缓冲(#15478): 重载会写回 ReloadSelection ⇒ 必须同步为本次选区,
        // 否则下一帧重载把选区拉回旧的光标位置(替换后定位失效)。
        if (st->WantReloadUserBuf) { st->ReloadSelectionStart = a; st->ReloadSelectionEnd = b; }
    }
}

bool selectionRange(const char* label, int* start, int* end) {
    if (!s_self.valid || s_self.id != ImGui::GetID(label)) return false;
    if (start) *start = s_self.start;
    if (end) *end = s_self.end;
    return true;
}

void clearSelection() { s_self = SelfSel{}; }

// ── (#15445) 查找/替换(UTF-8 字节偏移; 大小写折叠仅 ASCII, 非 ASCII 逐字节) ──
static bool isWordByte(unsigned char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           c == '_' || c >= 0x80;
}
// 大小写不敏感比较(#15478): 两侧都要折叠, 只折叠文本侧会让大写查找串永远匹配不到。
static bool foldEq(char a, char b) {
    if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
    if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
    return a == b;
}

int findMatch(const std::string& text, const std::string& needle, int from,
              const FindOpt& opt, int* matchLen, std::string* errOut) {
    if (matchLen) *matchLen = 0;
    if (needle.empty()) return -1;
    const int n = (int)text.size();
    if (from < 0) from = 0;
    auto boundaryOk = [&](int pos, int len) {
        if (!opt.wholeWord) return true;
        if (pos > 0 && isWordByte((unsigned char)text[pos - 1])) return false;
        if (pos + len < n && isWordByte((unsigned char)text[pos + len])) return false;
        return true;
    };
    if (opt.regex) {
        std::regex re;
        try {
            const auto flags = opt.matchCase ? std::regex::ECMAScript
                                             : (std::regex::ECMAScript | std::regex::icase);
            re.assign(needle, flags);
        } catch (const std::regex_error& e) {
            if (errOut) *errOut = e.what();
            return -1;
        }
        int probe = ImMin(from, n);
        while (probe <= n) {
            std::smatch m;
            if (!std::regex_search(text.begin() + probe, text.end(), m, re)) return -1;
            const int pos = probe + (int)m.position(0);
            const int len = (int)m.length(0);
            if (boundaryOk(pos, len)) { if (matchLen) *matchLen = len; return pos; }
            probe = pos + ImMax(1, len);           // 全词过滤: 从本次命中之后继续
        }
        return -1;
    }
    const int nl = (int)needle.size();
    for (int p = from; p + nl <= n; ++p) {
        bool eq = true;
        if (opt.matchCase) eq = (memcmp(text.data() + p, needle.data(), nl) == 0);
        else for (int k = 0; k < nl; ++k) if (!foldEq(text[p + k], needle[k])) { eq = false; break; }
        if (!eq || !boundaryOk(p, nl)) continue;
        if (matchLen) *matchLen = nl;
        return p;
    }
    return -1;
}

int countMatches(const std::string& text, const std::string& needle, const FindOpt& opt,
                 std::string* errOut) {
    int cnt = 0, pos = 0, len = 0;
    while (cnt < 100000) {
        int p = findMatch(text, needle, pos, opt, &len, errOut);
        if (p < 0) break;
        cnt++;
        pos = p + ImMax(1, len);
    }
    return cnt;
}

// ── (#15445) 专业文本编辑面板(独立窗口) ─────────────────────────────────
static int s_panelFocusFrame = -1;          // 面板持焦帧号(跨面板共用判定)
bool panelFocused() { return ImGui::GetFrameCount() == s_panelFocusFrame; }

// 写入编辑缓冲并让 InputText 下一帧重载(设置选区)。imgui 激活期间持有自身
// 副本(TextA), 外部改缓冲必须显式重载; 重载路径经 InputTextReconcileUndoState
// 压入撤销记录 ⇒ 替换/格式化可用 Ctrl+Z 回退。
static void reloadBuf(std::vector<char>& buf, const char* label, const std::string& text,
                      int selStart, int selEnd) {
    buf.assign(text.begin(), text.end());
    buf.push_back(0);
    if (ImGuiInputTextState* st = stateFor(label)) {
        st->WantReloadUserBuf = true;
        st->ReloadSelectionStart = ImClamp(selStart, 0, (int)text.size());
        st->ReloadSelectionEnd = ImClamp(selEnd, 0, (int)text.size());
    }
    // 自维护选区同步(态不在手时也要有正确的光标位置供后续查找定位)。
    s_self.id = ImGui::GetID(label);
    s_self.start = ImClamp(selStart, 0, (int)text.size());
    s_self.end = ImClamp(selEnd, 0, (int)text.size());
    s_self.valid = true;
}

bool EditorPanel(const char* id, PanelState& st, const std::string& entryName,
                 bool readOnly, std::vector<char>& buf, const PanelCallbacks& cb,
                 const char* hint) {
    ImGuiStyle& style = ImGui::GetStyle();
    ImGuiIO& io = ImGui::GetIO();

    // 条目切换 = 重新开窗(状态复位 + 记录原始内容供"已修改"判定)
    if (st.boundName != entryName) {
        st.boundName = entryName;
        const char* t0 = buf.empty() ? "" : buf.data();
        st.orig.assign(t0, t0 ? strlen(t0) : 0);   // 基准=实际内容(排除键入预留尾部)
        st.findOpen = false; st.replaceOpen = false;
        st.find[0] = 0; st.repl[0] = 0;
        st.opt = FindOpt{};
        st.langSel = (int)Lang::Auto; st.zoom = 1.0f;
        st.matches = -1; st.findErr.clear();
        st.gotoOpen = false; st.gotoLine = 1; st.findFocusReq = false;
        st.pending = 0; st.curMatch = 0; st.selStart = st.selEnd = -1;
        clearSelection();                    // 换条目 → 旧的自维护选区失效
        st.fresh = true;
    }

    const char* edLabel = "##codeEd";       // 编辑器控件标签(命令/选区同作用域取 ID)
    const char* bufText = buf.data() ? buf.data() : "";

    ImGui::PushID(id);
    const ImVec2 vp = ImGui::GetMainViewport()->Size;
    const ImVec2 winSz(uiPx(960), uiPx(680));
    // 首次开窗居中并钳在视口内(避免贴边被裁); 之后沿用用户拖动过的位置
    ImGui::SetNextWindowPos(ImVec2(ImMax(8.f, (vp.x - winSz.x) * 0.5f),
                                   ImMax(8.f, (vp.y - winSz.y) * 0.5f)), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(winSz, ImGuiCond_FirstUseEver);
    const std::string title = std::string(_("元数据文本编辑器")) + " — " + entryName;
    bool open = true;
    // MenuBar 标志必须开窗时声明, 否则 BeginMenuBar 返回 false(菜单不显示)
    if (!ImGui::Begin(title.c_str(), &open, ImGuiWindowFlags_MenuBar)) {          // 折叠: 不渲染但保留窗口
        ImGui::End();
        ImGui::PopID();
        st.focused = false;
        return open;
    }
    st.focused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
    if (st.focused) s_panelFocusFrame = ImGui::GetFrameCount();
    if (st.fresh) { ImGui::SetWindowFocus(); st.fresh = false; }   // 开窗即抢键盘焦点

    auto toolBtn = [&](const char* label_, const char* tip, bool enabled,
                       const std::function<void()>& fn) {
        ImGui::BeginDisabled(!enabled);
        if (ImGui::SmallButton(label_)) fn();
        if (tip && ImGui::IsItemHovered()) uiTip("%s", tip);
        ImGui::EndDisabled();
    };

    auto ensureMatches = [&]() {
        std::string needle(st.find);
        if (needle.empty()) { st.matches = 0; return; }
        if (st.matches >= 0) return;
        st.findErr.clear();
        st.matches = countMatches(std::string(bufText), needle, st.opt, &st.findErr);
    };
    // 命中序号(1-based): 统计 pos 之前的匹配数 → 查找条显示「i/N」。
    auto matchIndexAt = [&](const std::string& text, const std::string& needle, int pos) {
        int idx = 0, p = 0, len = 0;
        while (idx < 100000 && (p = findMatch(text, needle, p, st.opt, &len)) >= 0 && p < pos) {
            idx++; p += ImMax(1, len);
        }
        return idx + 1;
    };
    auto doFind = [&](bool next) {
        std::string needle(st.find);
        if (needle.empty()) { st.matches = 0; st.curMatch = 0; return; }
        std::string text(bufText);
        // 定位起点=自维护选区(#15478: imgui 单全局态被查找框夺走时同样有效)
        int sa = 0, sb = 0;
        const bool hasSel = selectionRange(edLabel, &sa, &sb);
        const int lo = hasSel ? ImMin(sa, sb) : 0;
        const int hi = hasSel ? ImMax(sa, sb) : 0;
        // 全文最后一个匹配(上一个方向环绕用)
        auto lastMatch = [&](int from, int* lenOut) {
            int q = from, len = 0, tail = -1, tlen = 0;
            while ((q = findMatch(text, needle, q, st.opt, &len)) >= 0) {
                tail = q; tlen = len; q += ImMax(1, len);
            }
            if (lenOut) *lenOut = tlen;
            return tail;
        };
        st.findErr.clear();
        int len = 0, pos = -1;
        if (next) {                                  // 下一个: 选区末端向后(到文末则环绕)
            pos = findMatch(text, needle, hi, st.opt, &len, &st.findErr);
            if (pos < 0) pos = findMatch(text, needle, 0, st.opt, &len, &st.findErr);
        } else {                                     // 上一个: 严格在选区起点之前的最后匹配
            int q = 0, l2 = 0;
            while ((q = findMatch(text, needle, q, st.opt, &l2, &st.findErr)) >= 0 && q < lo) {
                pos = q; len = l2; q += ImMax(1, l2);
            }
            if (pos < 0) pos = lastMatch(0, &len);   // 无(含起点=0) → 环绕到全文最后一处
        }
        if (pos < 0) { st.curMatch = 0; return; }
        selectRange(edLabel, pos, pos + len);
        st.curMatch = matchIndexAt(text, needle, pos);
    };
    auto replaceOne = [&]() {
        std::string needle(st.find), with(st.repl);
        if (needle.empty() || readOnly) return;
        std::string text(bufText);
        int sa = 0, sb = 0;
        const bool hasSel = selectionRange(edLabel, &sa, &sb);
        const int a = hasSel ? ImMin(sa, sb) : -1;
        const int b = hasSel ? ImMax(sa, sb) : -1;
        int len = 0;
        if (a >= 0 && b > a && findMatch(text, needle, a, st.opt, &len) == a && len == b - a) {
            std::string nt = text.substr(0, (size_t)a) + with + text.substr((size_t)b);
            const int caret = (int)(a + (int)with.size());
            // 先在替换后的文本里定位下一处, 再一次性写入缓冲+选区: 缓冲重载与选区同帧
            // 生效(#15478, 避免「写缓冲→定位」两次更新被下一帧重载拉回旧光标)。
            st.findErr.clear();
            int nl = 0, pos = findMatch(nt, needle, caret, st.opt, &nl);
            if (pos < 0) pos = findMatch(nt, needle, 0, st.opt, &nl);
            reloadBuf(buf, edLabel, nt, pos >= 0 ? pos : caret, pos >= 0 ? pos + nl : caret);
            bufText = buf.data();
            st.edited = true; st.matches = -1; st.curMatch = 0;
            if (pos >= 0) {
                selectRange(edLabel, pos, pos + nl);
                st.curMatch = matchIndexAt(nt, needle, pos);
            }
        } else {
            doFind(true);                                     // 选区不是匹配 → 先定位
        }
    };
    auto replaceAllHere = [&]() {
        std::string needle(st.find);
        if (needle.empty() || readOnly) return;
        std::string text(bufText);
        const int cnt = replaceAll(text, needle, std::string(st.repl), st.opt);
        if (cnt <= 0) { st.matches = 0; st.curMatch = 0; return; }
        reloadBuf(buf, edLabel, text, 0, 0);
        bufText = buf.data();
        st.edited = true; st.matches = 0; st.curMatch = 0;
    };

    bool wantClose = false;

    const Lang resolved = LangResolve((Lang)st.langSel, entryName.c_str(), bufText);
    const bool alive = stateAlive(edLabel);   // 菜单先于编辑器渲染 → 开窗首帧置灰
    // (#15478风主令) 查找/替换按钮可用性取决于查找串与表达式合法性, 不取决于 imgui 编辑
    // 态(本 fork 单全局态被查找框夺走 → 按钮置灰即风主所见「查找/替换无效」)。
    ensureMatches();
    const bool canFind = st.find[0] != 0 && st.findErr.empty();
    const bool canRepl = canFind && !readOnly;
    static const Lang kLangs[] = { Lang::Auto, Lang::Plain, Lang::Lua, Lang::Json,
                                   Lang::Yaml, Lang::Xml };

    auto fmtJson = [&]() {
        std::string text(bufText);
        try {
            nlohmann::json j = nlohmann::json::parse(text);
            std::string pretty = j.dump(2, ' ', false);   // ensure_ascii=false: 保留 UTF-8
            reloadBuf(buf, edLabel, pretty, 0, 0);
            bufText = buf.data();
            st.edited = true; st.matches = -1;
        } catch (const nlohmann::json::exception& e) {
            g_viewer.showToast(_("JSON 格式化失败"), 3.0);
            LOGW("[codeedit] JSON 格式化失败: %s\n", e.what());
        }
    };

    // ── 快捷键(本窗聚焦): Ctrl+F 查找 / Ctrl+H 替换 / Ctrl+Shift+F 格式化 /
    //    Ctrl+G 跳转行 / Ctrl+W 关闭 / F3·Shift+F3 上下一个匹配 / Ctrl++·-·0 字号 ──
    if (st.focused) {
        if (io.KeyCtrl && io.KeyShift && ImGui::IsKeyPressed(ImGuiKey_F, false)) {
            if (resolved == Lang::Json && !readOnly) st.pending = (int)Pend::FormatJson;
        } else if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_F, false)) { st.findOpen = true; st.findFocusReq = true; }
        else if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_H, false)) { st.findOpen = true; st.replaceOpen = true; st.findFocusReq = true; }
        else if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_G, false)) st.gotoOpen = true;
        else if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_W, false)) wantClose = true;
        // F3/Shift+F3 → 待执行(编辑器渲染后定位, #15478)
        else if (ImGui::IsKeyPressed(ImGuiKey_F3, false)) {
            st.findOpen = true;
            st.pending = (int)(io.KeyShift ? Pend::FindPrev : Pend::FindNext);
        }
        if (io.KeyCtrl && !io.KeyShift && !io.KeyAlt) {
            if (ImGui::IsKeyPressed(ImGuiKey_Equal, false)) st.zoom = ImMin(2.5f, st.zoom + 0.1f);
            else if (ImGui::IsKeyPressed(ImGuiKey_Minus, false)) st.zoom = ImMax(0.6f, st.zoom - 0.1f);
            else if (ImGui::IsKeyPressed(ImGuiKey_0, false)) st.zoom = 1.0f;
        }
    }

    // ── 菜单栏(标准编辑器结构: 文件/编辑/查找/视图, 命令带快捷键) ──
    auto mItem = [&](const char* lbl, const char* sc, bool enabled,
                     const std::function<void()>& fn) {
        if (ImGui::MenuItem(lbl, sc, false, enabled)) fn();
    };
    if (ImGui::BeginMenuBar()) {
        if (ImGui::BeginMenu(_("文件"))) {
            // (#15478风主令) 文件菜单项 = 导入/导出(关闭走窗口 X 或 Ctrl+W)
            mItem(_("导入"), nullptr, cb.onImport != nullptr, [&]{ if (cb.onImport) cb.onImport(); });
            mItem(_("导出"), nullptr, cb.onExport != nullptr, [&]{ if (cb.onExport) cb.onExport(); });
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu(_("编辑"))) {
            mItem(_("撤销"), "Ctrl+Z", alive && !readOnly, [&]{ RunCmd(edLabel, Cmd::Undo); });
            mItem(_("重做"), "Ctrl+Y", alive && !readOnly, [&]{ RunCmd(edLabel, Cmd::Redo); });
            ImGui::Separator();
            mItem(_("剪切"), "Ctrl+X", alive && !readOnly, [&]{ RunCmd(edLabel, Cmd::Cut); });
            mItem(_("复制"), "Ctrl+C", alive, [&]{ RunCmd(edLabel, Cmd::Copy); });
            mItem(_("粘贴"), "Ctrl+V", alive && !readOnly, [&]{ RunCmd(edLabel, Cmd::Paste); });
            mItem(_("全选"), "Ctrl+A", alive, [&]{ RunCmd(edLabel, Cmd::SelectAll); });
            if (resolved == Lang::Json && !readOnly) {
                ImGui::Separator();
                mItem(_("格式化"), "Ctrl+Shift+F", true, [&]{ st.pending = (int)Pend::FormatJson; });
            }
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu(_("查找"))) {
            mItem(_("查找…"), "Ctrl+F", true, [&]{ st.findOpen = true; st.findFocusReq = true; st.matches = -1; });
            mItem(_("替换…"), "Ctrl+H", true, [&]{ st.findOpen = true; st.replaceOpen = true; st.findFocusReq = true; st.matches = -1; });
            ImGui::Separator();
            mItem(_("查找下一个"), "F3", canFind, [&]{ st.pending = (int)Pend::FindNext; });
            mItem(_("查找上一个"), "Shift+F3", canFind, [&]{ st.pending = (int)Pend::FindPrev; });
            ImGui::Separator();
            mItem(_("替换当前"), nullptr, canRepl, [&]{ st.pending = (int)Pend::ReplaceOne; });
            mItem(_("全部替换"), nullptr, canRepl, [&]{ st.pending = (int)Pend::ReplaceAll; });
            ImGui::Separator();
            mItem(_("跳转行…"), "Ctrl+G", true, [&]{ st.gotoOpen = true; });
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu(_("视图"))) {
            for (int i = 0; i < 6; i++)     // 语法高亮语言(自动=按条目名/内容判定)
                if (ImGui::MenuItem(LangLabel(kLangs[i]), nullptr, st.langSel == i)) {
                    st.langSel = i; st.matches = -1;
                }
            ImGui::Separator();
            mItem(_("放大字号"), "Ctrl++", true, [&]{ st.zoom = ImMin(2.5f, st.zoom + 0.1f); });
            mItem(_("缩小字号"), "Ctrl+-", true, [&]{ st.zoom = ImMax(0.6f, st.zoom - 0.1f); });
            mItem(_("重置字号"), "Ctrl+0", true, [&]{ st.zoom = 1.0f; });
            ImGui::EndMenu();
        }
        ImGui::EndMenuBar();
    }

    // ── 查找/替换条(编辑区上方右对齐独立面板: 输入/上下一个/选项图标/命中数/替换) ──
    if (st.findOpen) {
        const float fs = ImGui::GetFontSize();
        const ImVec2 pad(uiPx(8), uiPx(6));
        const float rowH = ImGui::GetFrameHeight();          // 输入框/按钮行实际高(含 FramePadding)
        float boxH = pad.y * 2 + rowH + style.ItemSpacing.y + rowH;   // 查找行 + 选项行
        if (st.replaceOpen) boxH += style.ItemSpacing.y + rowH;      // 替换行
        if (!st.findErr.empty()) boxH += style.ItemSpacing.y + fs;   // 正则错误行
        // 余量: 复选框/小按钮实际占位与右侧命中统计可能换行, 不足会裁掉替换行(#15478)
        boxH += rowH * 0.6f;
        const float availW = ImGui::GetContentRegionAvail().x;
        const float boxW = ImMin(uiPx(580), availW);
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + availW - boxW);
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::GetStyleColorVec4(ImGuiCol_PopupBg));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, pad);
        // 无滚动条: 高度已按实际占位预留, 溢出直接裁剪比出现滚动条更干净
        if (ImGui::BeginChild("##edFindBox", ImVec2(boxW, boxH), true,
                              ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoScrollbar)) {
            const float wPrev = ImGui::CalcTextSize(_("上一个")).x + style.FramePadding.x * 2;
            const float wNext = ImGui::CalcTextSize(_("下一个")).x + style.FramePadding.x * 2;
            const float wX = ImGui::CalcTextSize("×").x + style.FramePadding.x * 2;
            ImGui::PushItemWidth(ImMax(uiPx(140), ImGui::GetContentRegionAvail().x - wPrev - wNext -
                                       wX - style.ItemSpacing.x * 3));
            if (st.findFocusReq) { ImGui::SetKeyboardFocusHere(-1); st.findFocusReq = false; }
            if (ImGui::InputTextWithHint("##edFind", _("查找内容"), st.find, sizeof(st.find)))
                st.matches = -1;
            if (ImGui::IsItemHovered()) uiTip("%s", _("Enter=下一个匹配 · Shift+Enter=上一个"));
            // 查找框持焦时 Enter/Shift+Enter = 定位下/上一个匹配(焦点留在查找框)
            if (ImGui::IsItemFocused() && ImGui::IsKeyPressed(ImGuiKey_Enter, false))
                st.pending = (int)(io.KeyShift ? Pend::FindPrev : Pend::FindNext);
            ImGui::PopItemWidth();
            ImGui::SameLine();
            toolBtn(_("上一个"), _("上一个匹配 (Shift+F3)"), canFind, [&]{ st.pending = (int)Pend::FindPrev; });
            ImGui::SameLine();
            toolBtn(_("下一个"), _("下一个匹配 (F3)"), canFind, [&]{ st.pending = (int)Pend::FindNext; });
            ImGui::SameLine();
            if (ImGui::SmallButton("×")) { st.findOpen = false; st.replaceOpen = false; }
            if (ImGui::IsItemHovered()) uiTip("%s", _("关闭查找条"));

            // 选项行: 图标式开关(Aa=区分大小写 / W=全词 / .*=正则 / 替换=显示替换行), 命中统计贴右缘
            bool optChanged = false;
            if (ImGui::Checkbox("Aa", &st.opt.matchCase)) optChanged = true;
            if (ImGui::IsItemHovered()) uiTip("%s", _("区分大小写"));
            ImGui::SameLine();
            if (ImGui::Checkbox("W", &st.opt.wholeWord)) optChanged = true;
            if (ImGui::IsItemHovered()) uiTip("%s", _("全词匹配"));
            ImGui::SameLine();
            if (ImGui::Checkbox(".*", &st.opt.regex)) optChanged = true;
            if (ImGui::IsItemHovered()) uiTip("%s", _("正则表达式"));
            ImGui::SameLine();
            // 「替换」模式开关与下方「替换」按钮同标签 ⇒ 同一 child 作用域内 ID 冲突
            // (风主报 imgui「Replace id 重复」)。开关自带独立 ID, 文案不变。
            ImGui::PushID("##replModeToggle");
            if (ImGui::Checkbox(_("替换"), &st.replaceOpen)) optChanged = true;
            ImGui::PopID();
            if (optChanged) st.matches = -1;
            ensureMatches();
            char m[48];
            const char* statTxt = nullptr;
            ImVec4 statCol(0.55f, 0.85f, 0.55f, 1.f);
            if (st.find[0] == 0) { statTxt = _("输入查找内容"); statCol = ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled); }
            else if (st.matches == 0) { statTxt = _("无匹配"); statCol = ImVec4(1.f, 0.45f, 0.40f, 1.f); }
            else if (st.curMatch > 0) { snprintf(m, sizeof(m), "%d/%d", st.curMatch, st.matches); statTxt = m; }
            else { snprintf(m, sizeof(m), _("命中 %d 处"), st.matches); statTxt = m; }
            {
                const float w = ImGui::CalcTextSize(statTxt).x;
                const float remain = ImGui::GetContentRegionAvail().x;
                if (remain > w) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + remain - w);
                ImGui::TextColored(statCol, "%s", statTxt);
            }
            if (!st.findErr.empty()) {
                ImGui::TextColored(ImVec4(1.f, 0.45f, 0.40f, 1.f), "%s", st.findErr.c_str());
            }

            if (st.replaceOpen) {
                const float wOne = ImGui::CalcTextSize(_("替换")).x + style.FramePadding.x * 2;
                const float wAll = ImGui::CalcTextSize(_("全部替换")).x + style.FramePadding.x * 2;
                ImGui::PushItemWidth(ImMax(uiPx(140), ImGui::GetContentRegionAvail().x - wOne - wAll -
                                           style.ItemSpacing.x * 2));
                ImGui::InputTextWithHint("##edRepl", _("替换为"), st.repl, sizeof(st.repl));
                ImGui::PopItemWidth();
                ImGui::SameLine();
                toolBtn(_("替换"), _("替换当前匹配并定位下一个"), canRepl,
                        [&]{ st.pending = (int)Pend::ReplaceOne; });
                ImGui::SameLine();
                toolBtn(_("全部替换"), _("替换全部匹配"), canRepl,
                        [&]{ st.pending = (int)Pend::ReplaceAll; });
            }
        }
        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
    }

    // ── 语法检查(#15478风主令): 不再每帧自动求值, 由状态栏「语法检查」按钮触发;
    //    结果显示在状态栏(有错误时按可用宽预留换行行数, 避免底部被裁) ──
    const float lineH = ImGui::GetTextLineHeight();
    float errH = 0;
    if (st.syntaxChecked && st.syntaxBad) {
        const std::string full = std::string(_("语法错误")) + ": " + st.syntaxErr;
        const float availW = ImMax(1.f, ImGui::GetContentRegionAvail().x);
        const int lines = 1 + (int)(ImGui::CalcTextSize(full.c_str()).x / availW);
        errH = lineH * lines + style.ItemSpacing.y;
    }

    // ── 底部固定区几何(#15478/#15480风主令): 以窗口可视底缘为锚自底向上定位每个元素,
    //    编辑区高度预留与区块顶同公式 → 按钮贴底完整可见且与编辑区之间不留空隙。 ──
    const float sp = style.ItemSpacing.y;
    const float clipBot = ImGui::GetWindowDrawList()->GetClipRectMax().y;
    const float contentMinX = ImGui::GetWindowContentRegionMin().x;
    const float btnRowH = ImGui::GetFrameHeight();
    const float yButtons = clipBot - style.WindowPadding.y - btnRowH;
    const float ySepBtns = yButtons - sp - 1.f;
    const float yStatus = ySepBtns - sp - lineH - errH - (hint ? lineH * 2 : 0.f);
    const float ySepTop = yStatus - sp - 1.f;
    const float reserve = clipBot - ySepTop;
    ImVec2 avail = ImGui::GetContentRegionAvail();
    const float edH = ImMax(lineH * 4, avail.y - reserve);
    if (st.zoom != 1.0f) ImGui::PushFont(nullptr, style.FontSizeBase * st.zoom);
    if (Editor(edLabel, buf.data(), buf.size(), ImVec2(-1, edH), resolved, readOnly, &buf)) {
        bufText = buf.data();
        st.edited = true; st.matches = -1;
    }
    if (st.zoom != 1.0f) ImGui::PopFont();
    bufText = buf.data();   // 扩容回调可能换掉缓冲指针(#15477)

    // (#15478风主令) 待执行动作统一在编辑器渲染之后运行: 缓冲/选区/imgui 态均为本帧最新
    // ⇒ 查找定位与替换确定生效(菜单与查找条渲染在编辑器之前, 直接执行用的是上一帧态)。
    if (st.pending) {
        const int act = st.pending;
        st.pending = 0;
        switch ((Pend)act) {
            case Pend::FindNext:   doFind(true); break;
            case Pend::FindPrev:   doFind(false); break;
            case Pend::ReplaceOne: replaceOne(); break;
            case Pend::ReplaceAll: replaceAllHere(); break;
            case Pend::FormatJson: fmtJson(); break;
            default: break;
        }
        bufText = buf.data();
    }
    // 选区/光标快照(rpc/状态栏验收)
    {
        int sa = 0, sb = 0;
        if (selectionRange(edLabel, &sa, &sb)) { st.selStart = sa; st.selEnd = sb; }
        else { st.selStart = st.selEnd = -1; }
        const Caret ct = caretInfo(edLabel);
        st.caretLine = ct.valid ? ct.line : 0;
        st.caretCol = ct.valid ? ct.col : 0;
    }

    // 底部区块起笔: 贴底固定(不随内容滚动)
    ImGui::SetCursorScreenPos(ImVec2(contentMinX, ySepTop));

    // ── 状态栏(贴底一行): 行列/选区 · 统计 · 语言 · 修改 · 语法 ──
    ImGui::Separator();
    Caret ct = caretInfo(edLabel);
    char head[128];
    if (ct.valid) snprintf(head, sizeof(head), _("行 %d · 列 %d · 选中 %d · "), ct.line, ct.col, ct.selBytes);
    else head[0] = 0;
    int totalLines = 1;
    for (const char* q = bufText; *q; ++q) if (*q == '\n') totalLines++;
    const size_t curLen = strlen(bufText);
    char tailStat[128];
    snprintf(tailStat, sizeof(tailStat), _("共 %d 行 / %zu B · %s"), totalLines, curLen, LangLabel(resolved));
    ImGui::TextDisabled("%s%s", head, tailStat);
    const bool modified = !readOnly &&
        (curLen != st.orig.size() || (curLen > 0 && memcmp(bufText, st.orig.data(), curLen) != 0));
    if (modified) { ImGui::SameLine(); ImGui::TextColored(ImVec4(0.45f, 0.75f, 1.f, 1.f), "%s", _("已修改")); }
    if (readOnly) { ImGui::SameLine(); ImGui::TextDisabled("%s", _("只读")); }
    if (st.syntaxChecked && st.checkedText != bufText) st.syntaxChecked = false;  // 内容改动→结果失效
    // 「语法检查」: 无边框超链接形式文字按钮, 紧随「已修改/只读」右侧(#15478风主令)
    {
        const char* lbl = _("语法检查");
        ImGui::SameLine(0, style.ItemSpacing.x * 2);
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.f, 0.f, 0.f, 0.f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.45f, 0.75f, 1.f, 0.20f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.45f, 0.75f, 1.f, 0.34f));
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.45f, 0.75f, 1.f, 1.f));   // 链接色
        if (ImGui::SmallButton(lbl)) {
            st.syntaxErr.clear();
            st.syntaxBad = (resolved != Lang::Plain && resolved != Lang::Auto) &&
                           CheckSyntax(bufText, resolved, st.syntaxErr);
            st.checkedText = bufText;
            st.syntaxChecked = true;
        }
        ImGui::PopStyleColor(4);   // 风主令: 不加 hover 提示(按钮自明)
    }
    if (st.syntaxChecked) {                     // 结果显示在状态栏(同一行, 长错误自动换行)
        ImGui::SameLine(0, style.ItemSpacing.x * 2);
        if (st.syntaxBad) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.f, 0.45f, 0.40f, 1.f));
            ImGui::TextWrapped("%s: %s", _("语法错误"), st.syntaxErr.c_str());
            ImGui::PopStyleColor();
        } else {
            ImGui::TextColored(ImVec4(0.55f, 0.85f, 0.55f, 1.f), "%s", _("语法通过"));
        }
    }

    // ── 底部按钮(#15478风主令): 仅「保存」「取消」, 居中, 贴窗底固定 ──
    if (hint) ImGui::TextWrapped("%s", hint);
    ImGui::SetCursorScreenPos(ImVec2(contentMinX, ySepBtns));
    ImGui::Separator();
    st.modified = modified;
    {
        const float wSave = ImGui::CalcTextSize(_("保存")).x + style.FramePadding.x * 2;
        const float wCancel = ImGui::CalcTextSize(_("取消")).x + style.FramePadding.x * 2;
        const float gap = uiPx(50);   // (#15480风主令) 「保存」「取消」间隔 50px
        const float total = (cb.onSave ? wSave + gap : 0.f) + wCancel;
        const float availW = ImGui::GetContentRegionAvail().x;
        if (availW > total) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (availW - total) * 0.5f);
        if (cb.onSave) {
            ImGui::BeginDisabled(readOnly);
            if (ImGui::Button(_("保存"))) { cb.onSave(); wantClose = true; }
            ImGui::EndDisabled();
            if (ImGui::IsItemHovered()) uiTip("%s", _("写回内容并关闭面板"));
            ImGui::SameLine(0, gap);   // (#15480风主令) 显式间隔 50px
        }
        if (ImGui::Button(_("取消"))) wantClose = true;
        if (ImGui::IsItemHovered()) uiTip("%s", _("放弃本次改动并关闭面板"));
    }
    // ── 跳转行(Ctrl+G): 模态输入, Enter/「跳转」定位光标(滚动跟随) ──
    if (st.gotoOpen) ImGui::OpenPopup(_("跳转行"));
    if (ImGui::BeginPopupModal(_("跳转行"), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        int maxLine = 1;
        for (const char* q = bufText; *q; ++q) if (*q == '\n') maxLine++;
        st.gotoLine = ImClamp(st.gotoLine, 1, maxLine);
        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere(0);
        char lbl[64];
        snprintf(lbl, sizeof(lbl), _("目标行 (1-%d)"), maxLine);
        ImGui::InputInt(lbl, &st.gotoLine);
        st.gotoLine = ImClamp(st.gotoLine, 1, maxLine);
        bool doJump = ImGui::IsKeyPressed(ImGuiKey_Enter, false);
        if (ImGui::Button(_("跳转"))) doJump = true;
        ImGui::SameLine();
        if (ImGui::Button(_("取消"))) { st.gotoOpen = false; ImGui::CloseCurrentPopup(); }
        if (doJump) {
            const int off = byteOffsetOfLine(bufText, st.gotoLine);
            selectRange(edLabel, off, off);
            st.gotoOpen = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    ImGui::End();
    ImGui::PopID();
    return open && !wantClose;
}

int byteOffsetOfLine(const char* text, int line) {
    if (!text || line <= 1) return 0;
    int off = 0, cur = 1;
    while (text[off] && cur < line) {
        if (text[off] == '\n') cur++;
        off++;
    }
    return off;   // 越界: text 末尾(空文本时 off=0)
}

int replaceAll(std::string& text, const std::string& needle, const std::string& repl,
               const FindOpt& opt) {
    if (needle.empty()) return 0;
    std::string out;
    out.reserve(text.size());
    size_t cur = 0;
    int cnt = 0, pos = 0, len = 0;
    while (cnt < 100000) {
        const int p = findMatch(text, needle, pos, opt, &len);
        if (p < 0) break;
        out.append(text.data() + cur, (size_t)(p - cur));
        out.append(repl);
        cur = (size_t)p + len;
        pos = p + ImMax(1, len);
        cnt++;
    }
    if (!cnt) return 0;
    out.append(text.data() + cur, text.size() - cur);
    text.swap(out);
    return cnt;
}

// ── (#15445) 纯逻辑自测: 查找/替换/语言判定/语法校验(rpc meta.selftest) ──
bool selfTest(std::string& report) {
    bool ok = true;
    auto check = [&](bool cond, const char* what) {
        if (!cond) { ok = false; report += "FAIL: "; report += what; report += "\n"; }
    };
    FindOpt plain, caseSens, word, reOpt;
    caseSens.matchCase = true; word.wholeWord = true; reOpt.regex = true;

    std::string t1 = "Hello WORLD hello";
    int len = 0;
    check(findMatch(t1, "hello", 0, plain, &len) == 0 && len == 5, "case-insensitive first match");
    check(findMatch(t1, "hello", 1, caseSens, &len) == 12 && len == 5, "case-sensitive match at tail");
    check(findMatch(t1, "xyz", 0, plain, &len) == -1, "miss returns -1");
    // #15478: 折叠必须两侧对称 — 大写/混合大小写查找串也要命中
    check(findMatch(t1, "HELLO", 0, plain, &len) == 0 && len == 5, "uppercase needle case-insensitive");
    check(findMatch(t1, "HeLlO", 1, plain, &len) == 12 && len == 5, "mixed-case needle case-insensitive");
    check(findMatch(t1, "WORLD", 0, plain, &len) == 6 && len == 5, "uppercase needle mid-text");
    check(findMatch(t1, "HELLO", 0, caseSens, &len) == -1, "case-sensitive uppercase misses lowercase");

    std::string t2 = "cat catalog";
    check(findMatch(t2, "cat", 0, plain, &len) == 0, "substring hit without word opt");
    check(findMatch(t2, "cat", 1, word, &len) == -1, "whole word skips inner occurrence");
    check(findMatch(t2, "catalog", 0, word, &len) == 4 && len == 7, "whole word hit at boundary");

    std::string t3 = "abc123def456";
    std::string err;
    check(findMatch(t3, "[0-9]+", 0, reOpt, &len, &err) == 3 && len == 3, "regex first run");
    check(findMatch(t3, "[0-9]+", 6, reOpt, &len, &err) == 9 && len == 3, "regex second run");
    check(findMatch(t3, "[", 0, reOpt, &len, &err) == -1 && !err.empty(), "invalid regex reports error");
    std::string t4 = t3;
    check(replaceAll(t4, "[0-9]+", "N", reOpt) == 2 && t4 == "abcNdefN", "regex replace all");

    std::string t5 = "ababab";
    check(replaceAll(t5, "ab", "c", plain) == 3 && t5 == "ccc", "replace all x3");
    std::string t6 = "aaa";
    check(replaceAll(t6, "aa", "b", plain) == 1 && t6 == "ba", "non-overlapping replace");
    std::string t7 = "abc";
    check(replaceAll(t7, "", "x", plain) == 0 && t7 == "abc", "empty needle no-op");

    const char* g1 = "a\nbb\nccc";
    check(byteOffsetOfLine(g1, 1) == 0, "goto line 1 -> 0");
    check(byteOffsetOfLine(g1, 2) == 2, "goto line 2 -> past first newline");
    check(byteOffsetOfLine(g1, 3) == 5, "goto line 3");
    check(byteOffsetOfLine(g1, 9) == (int)strlen(g1), "goto beyond end -> tail");
    check(byteOffsetOfLine("", 5) == 0, "goto empty text -> 0");

    check(LangFromName("startup.lua") == Lang::Lua, "lua suffix");
    check(LangFromName("cfg.JSON") == Lang::Json, "json suffix case-insensitive");
    check(LangFromName("meta.yml") == Lang::Yaml, "yaml suffix");
    check(LangFromName("page.HTML") == Lang::Xml, "html suffix");
    check(LangFromName("text01") == Lang::Plain, "unknown suffix -> plain");
    check(LangResolve(Lang::Auto, "text01", "  {\"a\":1}") == Lang::Json, "auto sniff json body");
    check(LangResolve(Lang::Auto, "a.lua", "x") == Lang::Lua, "auto by entry name");
    check(LangResolve(Lang::Yaml, "a.json", "{}") == Lang::Yaml, "explicit lang wins over name");

    err.clear();
    check(!CheckSyntax("{\"a\":1}", Lang::Json, err), "json valid");
    check(CheckSyntax("{", Lang::Json, err), "json invalid");
    err.clear();
    check(!CheckSyntax("<a></a>", Lang::Xml, err), "xml balanced");
    err.clear();
    check(CheckSyntax("<a></b>", Lang::Xml, err), "xml tag mismatch");
    err.clear();
    check(CheckSyntax("<a>", Lang::Xml, err), "xml unclosed tag");
    err.clear();
    check(!CheckSyntax("<br>\n<p></p>\n", Lang::Xml, err), "html void element accepted");
    err.clear();
    check(!CheckSyntax("a: 1\nb: [1, 2]\n", Lang::Yaml, err), "yaml valid");
    err.clear();
    check(CheckSyntax("a:\n\tb: 1\n", Lang::Yaml, err), "yaml tab indentation rejected");
    err.clear();
    check(CheckSyntax("a: [1, 2\n", Lang::Yaml, err), "yaml unclosed flow bracket");

    report += ok ? "selftest PASS\n" : "selftest FAIL\n";
    return ok;
}

} // namespace codeedit
