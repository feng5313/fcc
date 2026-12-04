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

uint64_t hashText(const char* s) {
    uint64_t h = 14695981255409228386ull;    // FNV-1a 64
    for (; *s; ++s) { h ^= (uint8_t)*s; h *= 1099511628211ull; }
    return h;
}

// 配色: 依 FrameBg 亮度选亮/暗变体(深浅主题均可读)
struct Palette {
    ImU32 def, kw, str, cmt, num, lineNo;
    ImU32 tag, attr;      // (#15445) XML/HTML 标签名 / 属性名(YAML 键复用 kw)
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
    } else {            // 浅色背景 → 深色变体
        p.kw  = ImGui::GetColorU32(ImVec4(0.45f, 0.28f, 0.85f, 1.f));
        p.str = ImGui::GetColorU32(ImVec4(0.18f, 0.60f, 0.24f, 1.f));
        p.cmt = ImGui::GetColorU32(ImVec4(0.45f, 0.45f, 0.50f, 1.f));
        p.num = ImGui::GetColorU32(ImVec4(0.75f, 0.42f, 0.10f, 1.f));
        p.tag = ImGui::GetColorU32(ImVec4(0.10f, 0.45f, 0.75f, 1.f));
        p.attr= ImGui::GetColorU32(ImVec4(0.60f, 0.45f, 0.15f, 1.f));
    }
    p.lineNo = ImGui::GetColorU32(ImGuiCol_Text, 0.45f);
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

bool Editor(const char* label, char* buf, size_t bufSize, const ImVec2& size, Lang lang, bool readOnly) {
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
    bool edited = ImGui::InputTextMultiline(label, buf, bufSize, ImVec2(widgetW, size.y),
                                            readOnly ? ImGuiInputTextFlags_ReadOnly : 0);
    ImGui::PopStyleColor(2);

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
    const float sx = child->Scroll.x + (ts ? ts->Scroll.x : 0.f);
    const float sy = child->Scroll.y;
    // 复刻 imgui draw_pos(文本原点): frame.Min + DecoOuter + FramePadding - Scroll
    const ImVec2 origin(itemMin.x + child->DecoOuterSizeX1 + style.FramePadding.x - sx,
                        itemMin.y + child->DecoOuterSizeY1 + style.FramePadding.y - sy);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const Palette pal = makePalette();
    const CacheEntry& c = cacheFor(id, lang, buf);
    const int nLines = (int)c.lineStart.size();
    const int textLen = (int)strlen(buf);

    const float clipTop = itemMin.y + child->DecoOuterSizeY1;
    const float clipBot = itemMax.y - child->DecoOuterSizeY2;
    int n0 = 0;
    if (sy > style.FramePadding.y) n0 = (int)((sy - style.FramePadding.y) / fs);
    int n1 = n0 + (int)((clipBot - clipTop) / fs) + 2;
    if (n1 > nLines) n1 = nLines;

    dl->PushClipRect(ImVec2(itemMin.x + child->DecoOuterSizeX1, clipTop),
                     ImVec2(itemMax.x - child->DecoOuterSizeX2, clipBot), true);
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
        dl->AddText(ImVec2(itemMin.x - 6 - nw, origin.y + ln * fs), pal.lineNo, numBuf);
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
    if (!st || !st->Stb) return c;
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

void selectRange(const char* label, int start, int end) {
    ImGuiInputTextState* st = stateFor(label);
    if (!st || !st->Stb) return;
    st->SetSelection(ImClamp(start, 0, st->TextLen), ImClamp(end, 0, st->TextLen));
    st->CursorAnimReset();
    st->CursorFollow = true;      // 滚动跟随(查找定位可见)
}

// ── (#15445) 查找/替换(UTF-8 字节偏移; 大小写折叠仅 ASCII, 非 ASCII 逐字节) ──
static bool isWordByte(unsigned char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           c == '_' || c >= 0x80;
}
static bool foldEq(char a, char b) {
    if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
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
}

bool EditorPanel(const char* id, PanelState& st, const std::string& entryName,
                 bool readOnly, std::vector<char>& buf, const PanelCallbacks& cb,
                 const char* hint) {
    ImGuiStyle& style = ImGui::GetStyle();
    ImGuiIO& io = ImGui::GetIO();

    // 条目切换 = 重新开窗(状态复位 + 记录原始内容供"已修改"/放弃修改)
    if (st.boundName != entryName) {
        st.boundName = entryName;
        st.orig.assign(buf.data() ? buf.data() : "", buf.empty() ? 0 : buf.size() - 1);
        st.findOpen = false; st.replaceOpen = false;
        st.find[0] = 0; st.repl[0] = 0;
        st.opt = FindOpt{};
        st.langSel = (int)Lang::Auto; st.zoom = 1.0f;
        st.matches = -1; st.findErr.clear();
        st.fresh = true;
    }

    const char* edLabel = "##codeEd";       // 编辑器控件标签(命令/选区同作用域取 ID)
    const char* bufText = buf.data() ? buf.data() : "";

    ImGui::PushID(id);
    ImGui::SetNextWindowSize(ImVec2(uiPx(860), uiPx(600)), ImGuiCond_FirstUseEver);
    const std::string title = std::string(_("元数据文本编辑器")) + " — " + entryName;
    bool open = true;
    if (!ImGui::Begin(title.c_str(), &open)) {          // 折叠: 不渲染但保留窗口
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
    auto doFind = [&](bool next) {
        std::string needle(st.find);
        if (needle.empty()) { st.matches = -1; ensureMatches(); return; }
        std::string text(bufText);
        ImGuiInputTextState* s = stateFor(edLabel);
        int from = 0;
        if (s) {
            const int a = s->GetSelectionStart(), b = s->GetSelectionEnd();
            from = next ? ImMax(a, b) : ImMin(a, b) - 1;      // 上一个: 选区起点前一位
            if (from < 0) from = 0;
        }
        st.findErr.clear();
        int len = 0;
        int pos = findMatch(text, needle, from, st.opt, &len, &st.findErr);
        if (pos < 0 && from > 0)                              // 环绕查找
            pos = findMatch(text, needle, 0, st.opt, &len, &st.findErr);
        if (pos >= 0) selectRange(edLabel, pos, pos + len);
    };
    auto replaceOne = [&]() {
        std::string needle(st.find), with(st.repl);
        if (needle.empty()) return;
        std::string text(bufText);
        ImGuiInputTextState* s = stateFor(edLabel);
        const int a = s ? ImMin(s->GetSelectionStart(), s->GetSelectionEnd()) : -1;
        const int b = s ? ImMax(s->GetSelectionStart(), s->GetSelectionEnd()) : -1;
        int len = 0;
        if (a >= 0 && b > a && findMatch(text, needle, a, st.opt, &len) == a && len == b - a) {
            std::string nt = text.substr(0, (size_t)a) + with + text.substr((size_t)b);
            reloadBuf(buf, edLabel, nt, (int)(a + (int)with.size()), (int)(a + (int)with.size()));
            bufText = buf.data();
            st.edited = true; st.matches = -1;
            doFind(true);                                     // 定位下一个匹配
        } else {
            doFind(true);                                     // 选区不是匹配 → 先定位
        }
    };
    auto replaceAllHere = [&]() {
        std::string needle(st.find);
        if (needle.empty()) return;
        std::string text(bufText);
        const int cnt = replaceAll(text, needle, std::string(st.repl), st.opt);
        if (cnt <= 0) { st.matches = 0; return; }
        reloadBuf(buf, edLabel, text, 0, 0);
        bufText = buf.data();
        st.edited = true; st.matches = -1;
    };

    // ── 快捷键(本窗聚焦时): Ctrl+F 查找 / Ctrl+H 替换 / F3 下一个 / Shift+F3 上一个 ──
    if (st.focused) {
        if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_F, false)) st.findOpen = true;
        else if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_H, false)) { st.findOpen = true; st.replaceOpen = true; }
        else if (ImGui::IsKeyPressed(ImGuiKey_F3, false)) { st.findOpen = true; ensureMatches(); doFind(!io.KeyShift); }
    }

    const Lang resolved = LangResolve((Lang)st.langSel, entryName.c_str(), bufText);
    const bool alive = stateAlive(edLabel);   // 工具条先于编辑器渲染 → 开窗首帧禁用

    // ── 工具条 ──
    toolBtn(_("撤销"), _("撤销 (Ctrl+Z)"), alive && !readOnly, [&]{ RunCmd(edLabel, Cmd::Undo); });
    ImGui::SameLine();
    toolBtn(_("重做"), _("重做 (Ctrl+Y)"), alive && !readOnly, [&]{ RunCmd(edLabel, Cmd::Redo); });
    ImGui::SameLine(); ImGui::TextDisabled("|"); ImGui::SameLine();
    toolBtn(_("剪切"), _("剪切 (Ctrl+X)"), alive && !readOnly, [&]{ RunCmd(edLabel, Cmd::Cut); });
    ImGui::SameLine();
    toolBtn(_("复制"), _("复制 (Ctrl+C)"), alive, [&]{ RunCmd(edLabel, Cmd::Copy); });
    ImGui::SameLine();
    toolBtn(_("粘贴"), _("粘贴 (Ctrl+V)"), alive && !readOnly, [&]{ RunCmd(edLabel, Cmd::Paste); });
    ImGui::SameLine();
    toolBtn(_("全选"), _("全选 (Ctrl+A)"), alive, [&]{ RunCmd(edLabel, Cmd::SelectAll); });
    ImGui::SameLine(); ImGui::TextDisabled("|"); ImGui::SameLine();
    toolBtn(_("查找/替换"), _("查找与替换 — Ctrl+F 查找 / Ctrl+H 替换 / F3 下一个"), true,
            [&]{ st.findOpen = !st.findOpen; st.matches = -1; });
    if (resolved == Lang::Json && !readOnly) {
        ImGui::SameLine(); ImGui::TextDisabled("|"); ImGui::SameLine();
        toolBtn(_("格式化"), _("按 2 空格缩进重排 JSON(Ctrl+Z 可撤销)"), true, [&]{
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
        });
    }
    ImGui::SameLine(); ImGui::TextDisabled("|"); ImGui::SameLine();
    {   // 语法高亮语言(自动=按条目名/内容判定)
        static const Lang kLangs[] = { Lang::Auto, Lang::Plain, Lang::Lua, Lang::Json,
                                       Lang::Yaml, Lang::Xml };
        const char* items[6];
        for (int i = 0; i < 6; i++) items[i] = LangLabel(kLangs[i]);
        ImGui::SetNextItemWidth(uiPx(120));
        if (ImGui::Combo("##edLang", &st.langSel, items, 6)) st.matches = -1;
        if (ImGui::IsItemHovered()) uiTip("%s", _("语法高亮语言"));
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("A-")) st.zoom = ImMax(0.6f, st.zoom - 0.1f);
    if (ImGui::IsItemHovered()) uiTip("%s", _("缩小字号"));
    ImGui::SameLine();
    if (ImGui::SmallButton("A+")) st.zoom = ImMin(2.5f, st.zoom + 0.1f);
    if (ImGui::IsItemHovered()) uiTip("%s", _("放大字号"));

    // ── 查找/替换区 ──
    if (st.findOpen) {
        ImGui::Separator();
        const float wPrev = ImGui::CalcTextSize(_("上一个")).x + style.FramePadding.x * 2;
        const float wNext = ImGui::CalcTextSize(_("下一个")).x + style.FramePadding.x * 2;
        ImGui::PushItemWidth(ImMax(uiPx(180), ImGui::GetContentRegionAvail().x - wPrev - wNext -
                                   style.ItemSpacing.x * 2));
        if (ImGui::InputTextWithHint("##edFind", _("查找内容"), st.find, sizeof(st.find)))
            st.matches = -1;
        ImGui::PopItemWidth();
        ImGui::SameLine();
        toolBtn(_("上一个"), _("上一个匹配 (Shift+F3)"), st.matches > 0, [&]{ ensureMatches(); doFind(false); });
        ImGui::SameLine();
        toolBtn(_("下一个"), _("下一个匹配 (F3)"), st.matches > 0, [&]{ ensureMatches(); doFind(true); });

        bool optChanged = false;
        if (ImGui::Checkbox(_("区分大小写"), &st.opt.matchCase)) optChanged = true;
        ImGui::SameLine();
        if (ImGui::Checkbox(_("全词匹配"), &st.opt.wholeWord)) optChanged = true;
        ImGui::SameLine();
        if (ImGui::Checkbox(_("正则表达式"), &st.opt.regex)) optChanged = true;
        ImGui::SameLine();
        if (ImGui::Checkbox(_("替换"), &st.replaceOpen)) optChanged = true;
        if (optChanged) st.matches = -1;
        ensureMatches();

        if (!st.findErr.empty()) {
            ImGui::TextColored(ImVec4(1.f, 0.45f, 0.40f, 1.f), "%s", st.findErr.c_str());
        } else if (st.find[0] == 0) {
            ImGui::TextDisabled("%s", _("输入查找内容"));
        } else if (st.matches == 0) {
            ImGui::TextColored(ImVec4(1.f, 0.45f, 0.40f, 1.f), "%s", _("无匹配"));
        } else {
            char m[64];
            snprintf(m, sizeof(m), _("命中 %d 处"), st.matches);
            ImGui::TextDisabled("%s", m);
        }

        if (st.replaceOpen) {
            const float wOne = ImGui::CalcTextSize(_("替换")).x + style.FramePadding.x * 2;
            const float wAll = ImGui::CalcTextSize(_("全部替换")).x + style.FramePadding.x * 2;
            ImGui::PushItemWidth(ImMax(uiPx(180), ImGui::GetContentRegionAvail().x - wOne - wAll -
                                       style.ItemSpacing.x * 2));
            ImGui::InputTextWithHint("##edRepl", _("替换为"), st.repl, sizeof(st.repl));
            ImGui::PopItemWidth();
            ImGui::SameLine();
            toolBtn(_("替换"), _("替换当前匹配并定位下一个(Ctrl+Z 可撤销)"),
                    alive && !readOnly && st.matches > 0, [&]{ replaceOne(); });
            ImGui::SameLine();
            toolBtn(_("全部替换"), _("替换全部匹配(Ctrl+Z 可撤销)"),
                    alive && !readOnly && st.matches > 0, [&]{ replaceAllHere(); });
        }
    }

    // ── 语法状态预先求值(按内容哈希缓存): 供编辑区高度预留 + 状态栏显示 ──
    const float lineH = ImGui::GetTextLineHeight();
    std::string serr;
    const bool syntaxBad = (resolved != Lang::Plain && resolved != Lang::Auto) &&
                           CheckSyntax(bufText, resolved, serr);
    float errH = 0;
    if (syntaxBad) {                       // 错误消息按可用宽换行行数估算(预留避免底部被裁)
        const std::string full = std::string(_("语法错误")) + ": " + serr;
        const float availW = ImMax(1.f, ImGui::GetContentRegionAvail().x);
        const int lines = 1 + (int)(ImGui::CalcTextSize(full.c_str()).x / availW);
        errH = lineH * lines + style.ItemSpacing.y;
    }

    // ── 高亮编辑区(字号可调, 行号列由 Editor 自绘) ──
    ImGui::Spacing();
    float reserve = lineH + style.ItemSpacing.y;                        // 状态栏
    if (syntaxBad) reserve += errH;                                     // 语法错误行
    if (cb.onExport || !readOnly) reserve += lineH + style.ItemSpacing.y * 3;   // 分隔线+底部按钮行
    if (hint) reserve += lineH * 2;                                     // 条目提示
    ImVec2 avail = ImGui::GetContentRegionAvail();
    const float edH = ImMax(lineH * 4, avail.y - reserve);
    if (st.zoom != 1.0f) ImGui::PushFont(nullptr, style.FontSizeBase * st.zoom);
    if (Editor(edLabel, buf.data(), buf.size(), ImVec2(-1, edH), resolved, readOnly)) {
        bufText = buf.data();
        st.edited = true; st.matches = -1;
    }
    if (st.zoom != 1.0f) ImGui::PopFont();

    // ── 状态栏: 行列/选区/统计 + 修改标记 + 语法状态 ──
    Caret ct = caretInfo(edLabel);
    char head[128];
    if (ct.valid) snprintf(head, sizeof(head), _("行 %d · 列 %d · 选中 %d · "), ct.line, ct.col, ct.selBytes);
    else head[0] = 0;
    int totalLines = 1;
    for (const char* q = bufText; *q; ++q) if (*q == '\n') totalLines++;
    char tailStat[96];
    snprintf(tailStat, sizeof(tailStat), _("共 %d 行 / %zu B"), totalLines, strlen(bufText));
    ImGui::TextDisabled("%s%s", head, tailStat);
    const size_t curLen = strlen(bufText);
    const bool modified = !readOnly &&
        (curLen != st.orig.size() || (curLen > 0 && memcmp(bufText, st.orig.data(), curLen) != 0));
    if (modified) { ImGui::SameLine(); ImGui::TextColored(ImVec4(0.45f, 0.75f, 1.f, 1.f), "%s", _("已修改")); }
    if (resolved != Lang::Plain && resolved != Lang::Auto) {
        if (syntaxBad) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.f, 0.45f, 0.40f, 1.f));
            ImGui::TextWrapped("%s: %s", _("语法错误"), serr.c_str());
            ImGui::PopStyleColor();
        } else {
            const char* ok = _("语法通过");
            float w = ImGui::CalcTextSize(ok).x;
            float remainW = ImGui::GetContentRegionAvail().x;
            if (remainW > w) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + remainW - w);
            ImGui::TextColored(ImVec4(0.55f, 0.85f, 0.55f, 1.f), "%s", ok);
        }
    }

    // ── 底部: 导出 / 放弃修改 / 关闭 ──
    if (hint) ImGui::TextWrapped("%s", hint);
    ImGui::Separator();
    bool wantClose = false;
    if (cb.onExport) {
        if (ImGui::Button(_("导出到文件"))) cb.onExport();
        if (ImGui::IsItemHovered()) uiTip("%s", _("把本条目内容导出为外部文件"));
    }
    if (modified) {
        ImGui::SameLine();
        toolBtn(_("放弃修改"), _("恢复到打开面板时的内容"), true, [&]{
            reloadBuf(buf, edLabel, st.orig, 0, 0);
            bufText = buf.data();
            st.edited = true; st.matches = -1;
        });
    }
    ImGui::SameLine();          // 与导出/放弃修改同行, 贴右缘(否则换行被裁)
    {
        const float wClose = ImGui::CalcTextSize(_("关闭")).x + style.FramePadding.x * 2;
        const float remainW = ImGui::GetContentRegionAvail().x;
        if (remainW > wClose) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + remainW - wClose);
        if (ImGui::Button(_("关闭"))) wantClose = true;
    }
    ImGui::End();
    ImGui::PopID();
    return open && !wantClose;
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
