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
#include <nlohmann/json.hpp>                 // JSON 语法检查(与编辑器 rpc 同源库)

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
    } else {            // 浅色背景 → 深色变体
        p.kw  = ImGui::GetColorU32(ImVec4(0.45f, 0.28f, 0.85f, 1.f));
        p.str = ImGui::GetColorU32(ImVec4(0.18f, 0.60f, 0.24f, 1.f));
        p.cmt = ImGui::GetColorU32(ImVec4(0.45f, 0.45f, 0.50f, 1.f));
        p.num = ImGui::GetColorU32(ImVec4(0.75f, 0.42f, 0.10f, 1.f));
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
    return Lang::Plain;
}

bool Editor(const char* label, char* buf, size_t bufSize, const ImVec2& size, Lang lang, bool readOnly) {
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

bool CheckSyntax(const char* text, Lang lang, std::string& err) {
    err.clear();
    if (!text || !text[0] || lang == Lang::Plain) return false;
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

} // namespace codeedit
