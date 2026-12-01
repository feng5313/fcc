// editor_text.cpp — (#2947) 文本图层: codec(与插件兼容) + GDI 排版 + CPU 特效烘焙
#include "editor_text.h"
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cctype>
#include <cmath>
#include <algorithm>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

namespace fccedit {

// ---------------------------------------------------------------- base64
static const char* kB64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string b64Encode(const void* data, size_t len) {
    const uint8_t* p = (const uint8_t*)data;
    std::string s;
    s.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = (uint32_t)p[i] << 16;
        if (i + 1 < len) v |= (uint32_t)p[i + 1] << 8;
        if (i + 2 < len) v |= p[i + 2];
        s += kB64[(v >> 18) & 63];
        s += kB64[(v >> 12) & 63];
        s += (i + 1 < len) ? kB64[(v >> 6) & 63] : '=';
        s += (i + 2 < len) ? kB64[v & 63] : '=';
    }
    return s;
}

bool b64Decode(const std::string& s, std::string& out) {
    auto val = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    out.clear();
    int acc = 0, bits = 0;
    for (char c : s) {
        if (c == '=' || c == '\n' || c == '\r') continue;
        int v = val(c);
        if (v < 0) return false;
        acc = (acc << 6) | v; bits += 6;
        if (bits >= 8) { bits -= 8; out += (char)((acc >> bits) & 0xFF); }
    }
    return true;
}

// ---------------------------------------------------------------- 量化签名
static uint64_t fnv(uint64_t h, const void* data, size_t len) {
    const uint8_t* p = (const uint8_t*)data;
    for (size_t i = 0; i < len; i++) { h ^= p[i]; h *= 1099511628211ULL; }
    return h;
}
static uint64_t fnvStr(uint64_t h, const std::string& s) { return fnv(h, s.data(), s.size()); }
static uint64_t fnvI(uint64_t h, long long v) { return fnv(h, &v, sizeof v); }
static long long q1e4(float v) { return (long long)(v * 10000.f + (v >= 0 ? 0.5f : -0.5f)); }

uint64_t textItemQuantHash(const TextItem& b) {
    uint64_t h = 14695986419422450485ULL;
    h = fnvI(h, q1e4(b.x)); h = fnvI(h, q1e4(b.y));
    h = fnvI(h, q1e4(b.w)); h = fnvI(h, q1e4(b.h));
    h = fnvStr(h, b.text);
    h = fnvStr(h, b.fontPath);
    h = fnvStr(h, b.fontFamily);
    h = fnvI(h, q1e4(b.fontSizePx));
    h = fnvI(h, b.italic); h = fnvI(h, b.bold); h = fnvI(h, b.weight);
    h = fnv(h, b.color, 4);
    h = fnvI(h, q1e4(b.shadowAngleDeg)); h = fnvI(h, q1e4(b.shadowDistPx));
    h = fnv(h, b.shadowColor, 4);
    h = fnvI(h, q1e4(b.outlineWidthPx)); h = fnv(h, b.outlineColor, 4);
    for (int i = 0; i < 16; i++) h = fnvI(h, q1e4(b.transform[i]));
    h = fnvI(h, b.materialSlot);
    for (const auto& ln : b.lines) {
        h = fnvI(h, q1e4(ln.x)); h = fnvI(h, q1e4(ln.y));
        h = fnvI(h, (long long)ln.text.size());
        h = fnv(h, ln.text.data(), ln.text.size());
    }
    return h;
}

uint64_t textItemsQuantHash(const std::vector<TextItem>& items) {
    uint64_t h = 14695986419422450485ULL;
    for (const auto& b : items) { h = fnvI(h, (long long)b.srcRuns.size()); h = fnvI(h, (long long)textItemQuantHash(b)); }
    return h;
}

bool textItemUnedited(const TextItem& b) {
    if (b.originHash == 0) return false;
    if (!b.lines.empty()) return false;
    return b.originHash == textItemQuantHash(b);
}

// ---------------------------------------------------------------- 属性串编码
static std::string f4(float v) {
    // %.9g = float 精确往返(与插件 pdf_text_format 同构), 免疫 q1e4 量化边界抖动
    char buf[32]; snprintf(buf, sizeof buf, "%.9g", (double)v);
    return buf;
}
static std::string rgba(const uint8_t* c) {
    char buf[24]; snprintf(buf, sizeof buf, "%u,%u,%u,%u", c[0], c[1], c[2], c[3]);
    return buf;
}

std::string encodeTextItemsAttr(const std::vector<TextItem>& boxes) {
    std::string s;
    for (const auto& b : boxes) {
        if (!s.empty()) s += "|";
        s += "X:" + f4(b.x) + ";Y:" + f4(b.y) + ";W:" + f4(b.w) + ";H:" + f4(b.h);
        s += ";T:" + b64Encode(b.text.data(), b.text.size());
        // (#2952 R1) 基线文本(仅与当前 text 不同时写; 插件 pdf_text_format
        // parser 按 ";KEY:" 取值, 未知键忽略=向后兼容, 写回判定不受影响)
        if (!b.baseText.empty() && b.baseText != b.text)
            s += ";BT:" + b64Encode(b.baseText.data(), b.baseText.size());
        if (!b.fontPath.empty()) s += ";FP:" + b64Encode(b.fontPath.data(), b.fontPath.size());
        if (!b.fontFamily.empty()) s += ";FN:" + b64Encode(b.fontFamily.data(), b.fontFamily.size());
        s += ";S:" + f4(b.fontSizePx);
        s += ";IT:" + std::to_string(b.italic) + ";BL:" + std::to_string(b.bold);
        s += ";WT:" + std::to_string(b.weight);
        s += ";C:" + rgba(b.color);
        s += ";SH:" + f4(b.shadowAngleDeg) + "," + f4(b.shadowDistPx) + "," + rgba(b.shadowColor);
        s += ";OL:" + f4(b.outlineWidthPx) + "," + rgba(b.outlineColor);
        s += ";TF:";
        for (int i = 0; i < 16; i++) { if (i) s += ","; s += f4(b.transform[i]); }
        s += ";MS:" + std::to_string(b.materialSlot);
        if (!b.lines.empty()) {
            std::string blob;
            for (const auto& ln : b.lines) {
                blob += f4(ln.x); blob += "\x01"; blob += f4(ln.y); blob += "\x01";
                blob += ln.text; blob += "\x02";
            }
            s += ";LS:" + b64Encode(blob.data(), blob.size());
        }
        if (b.originHash) {
            char hex[20]; snprintf(hex, sizeof hex, "%llx", (unsigned long long)b.originHash);
            s += ";OH:";
            s += hex;
        }
        if (!b.srcRuns.empty()) {
            s += ";R:";
            for (size_t i = 0; i < b.srcRuns.size(); i++) {
                if (i) s += ",";
                char hex[20]; snprintf(hex, sizeof hex, "%llx", (unsigned long long)b.srcRuns[i].hash);
                s += std::to_string(b.srcRuns[i].objIndex) + ":" + hex;
            }
        }
    }
    return s;
}

// ---------------------------------------------------------------- 属性串解析
static bool fieldVal(const std::string& item, const std::string& key, std::string& out) {
    std::string pat = ";" + key + ":";
    size_t p = item.find(pat);
    if (p == std::string::npos) return false;
    size_t semi = item.find(';', p + pat.size());
    size_t end = semi == std::string::npos ? item.size() : semi;
    out = item.substr(p + pat.size(), end - (p + pat.size()));
    return true;
}

static float parseFloatSafe(const std::string& s, float dflt = 0.f) {
    if (s.empty()) return dflt;
    char* endp = nullptr; float v = strtof(s.c_str(), &endp);
    return endp == s.c_str() ? dflt : v;
}

static void parseRgba(const std::string& s, uint8_t* out) {
    unsigned v[4] = {0, 0, 0, 255};
    size_t p = 0;
    for (int i = 0; i < 4 && p <= s.size(); i++) {
        size_t c = s.find(',', p);
        v[i] = (unsigned)atoi(s.substr(p, c == std::string::npos ? std::string::npos : c - p).c_str()) & 0xFF;
        if (c == std::string::npos) p = s.size(); else p = c + 1;
    }
    out[0] = (uint8_t)v[0]; out[1] = (uint8_t)v[1]; out[2] = (uint8_t)v[2]; out[3] = (uint8_t)v[3];
}

bool parseTextItemsAttr(const std::string& attr, std::vector<TextItem>& out) {
    if (attr.empty()) return true;
    size_t p = 0;
    while (p <= attr.size()) {
        size_t bar = attr.find('|', p);
        std::string item = attr.substr(p, bar == std::string::npos ? std::string::npos : bar - p);
        if (!item.empty()) {
            item = ";" + item;   // 首字段统一 ";KEY:" 定位
            TextItem b;
            std::string v;
            if (fieldVal(item, "X", v)) b.x = parseFloatSafe(v);
            if (fieldVal(item, "Y", v)) b.y = parseFloatSafe(v);
            if (fieldVal(item, "W", v)) b.w = parseFloatSafe(v);
            if (fieldVal(item, "H", v)) b.h = parseFloatSafe(v);
            if (fieldVal(item, "T", v)) { std::string t; if (b64Decode(v, t)) b.text = std::move(t); }
            // (#2952 R1) BT=提取基线文本; 缺失(插件提取件/旧档)⇒ 基线=当前文本
            if (fieldVal(item, "BT", v)) { std::string t; if (b64Decode(v, t)) b.baseText = std::move(t); }
            else b.baseText = b.text;
            if (fieldVal(item, "FP", v)) { std::string t; if (b64Decode(v, t)) b.fontPath = std::move(t); }
            if (fieldVal(item, "FN", v)) { std::string t; if (b64Decode(v, t)) b.fontFamily = std::move(t); }
            if (fieldVal(item, "S", v)) b.fontSizePx = parseFloatSafe(v, 20.f);
            if (fieldVal(item, "IT", v)) b.italic = atoi(v.c_str());
            if (fieldVal(item, "BL", v)) b.bold = atoi(v.c_str());
            if (fieldVal(item, "WT", v)) b.weight = atoi(v.c_str());
            if (fieldVal(item, "C", v)) parseRgba(v, b.color);
            if (fieldVal(item, "SH", v)) {
                size_t c1 = v.find(',');
                size_t c2 = c1 == std::string::npos ? std::string::npos : v.find(',', c1 + 1);
                if (c1 != std::string::npos) b.shadowAngleDeg = parseFloatSafe(v.substr(0, c1));
                if (c2 != std::string::npos) {
                    b.shadowDistPx = parseFloatSafe(v.substr(c1 + 1, c2 - c1 - 1));
                    parseRgba(v.substr(c2 + 1), b.shadowColor);
                }
            }
            if (fieldVal(item, "OL", v)) {
                size_t c1 = v.find(',');
                if (c1 != std::string::npos) {
                    b.outlineWidthPx = parseFloatSafe(v.substr(0, c1));
                    parseRgba(v.substr(c1 + 1), b.outlineColor);
                }
            }
            if (fieldVal(item, "TF", v)) {
                size_t q = 0;
                for (int i = 0; i < 16 && q <= v.size(); i++) {
                    size_t c = v.find(',', q);
                    b.transform[i] = parseFloatSafe(v.substr(q, c == std::string::npos ? std::string::npos : c - q),
                                                   i % 5 == 0 ? 1.f : 0.f);
                    if (c == std::string::npos) q = v.size(); else q = c + 1;
                }
            }
            if (fieldVal(item, "MS", v)) b.materialSlot = atoi(v.c_str());
            if (fieldVal(item, "LS", v)) {
                std::string blob;
                if (b64Decode(v, blob)) {
                    size_t q = 0;
                    while (q < blob.size()) {
                        size_t s1 = blob.find('\x01', q);
                        if (s1 == std::string::npos) break;
                        size_t s2 = blob.find('\x01', s1 + 1);
                        if (s2 == std::string::npos) break;
                        size_t e = blob.find('\x02', s2 + 1);
                        if (e == std::string::npos) e = blob.size();
                        TextLine ln;
                        ln.x = parseFloatSafe(blob.substr(q, s1 - q));
                        ln.y = parseFloatSafe(blob.substr(s1 + 1, s2 - s1 - 1));
                        ln.text = blob.substr(s2 + 1, e - s2 - 1);
                        b.lines.push_back(std::move(ln));
                        q = e + 1;
                    }
                }
            }
            if (fieldVal(item, "OH", v)) b.originHash = strtoull(v.c_str(), nullptr, 16);
            if (fieldVal(item, "R", v)) {
                size_t q = 0;
                while (q < v.size()) {
                    size_t comma = v.find(',', q);
                    std::string tok = v.substr(q, comma == std::string::npos ? std::string::npos : comma - q);
                    size_t colon = tok.find(':');
                    if (colon != std::string::npos) {
                        TextRunSrc r;
                        r.objIndex = atoi(tok.c_str());
                        r.hash = strtoull(tok.c_str() + colon + 1, nullptr, 16);
                        b.srcRuns.push_back(r);
                    }
                    if (comma == std::string::npos) break;
                    q = comma + 1;
                }
            }
            out.push_back(std::move(b));
        }
        if (bar == std::string::npos) break;
        p = bar + 1;
    }
    return true;
}

// ---------------------------------------------------------------- 排版 + 烘焙 (GDI)
#ifdef _WIN32

static std::wstring u8toW(const std::string& s) {
    std::wstring w;
    for (size_t i = 0; i < s.size();) {
        unsigned c = (unsigned char)s[i];
        uint32_t cp = c; size_t adv = 1;
        if (c >= 0xF0 && i + 3 < s.size()) { cp = ((c & 7) << 18) | ((s[i+1] & 63) << 12) | ((s[i+2] & 63) << 6) | (s[i+3] & 63); adv = 4; }
        else if (c >= 0xE0 && i + 2 < s.size()) { cp = ((c & 15) << 12) | ((s[i+1] & 63) << 6) | (s[i+2] & 63); adv = 3; }
        else if (c >= 0xC0 && i + 1 < s.size()) { cp = ((c & 31) << 6) | (s[i+1] & 63); adv = 2; }
        i += adv;
        if (cp >= 0x10000) { w += (wchar_t)(0xD800 + ((cp - 0x10000) >> 10)); w += (wchar_t)(0xDC00 + ((cp - 0x10000) & 0x3FF)); }
        else w += (wchar_t)cp;
    }
    return w;
}

// PDF 字体名规范化: 去子集前缀(ABCDEF+)/'/' 与样式后缀, base14 别名映射到系统字体名
static std::string resolveFaceName(const TextItem& it) {
    // 家族名优先(UI 选择的系统字体名可靠); 空则用字体文件名去扩展名; 再空默认
    std::string fam = it.fontFamily;
    if (fam.empty() && !it.fontPath.empty()) {
        size_t slash = it.fontPath.find_last_of("\\/");
        std::string stem = it.fontPath.substr(slash == std::string::npos ? 0 : slash + 1);
        size_t dot = stem.find_last_of('.');
        if (dot != std::string::npos) stem = stem.substr(0, dot);
        fam = stem;
    }
    if (!fam.empty() && fam[0] == '/') fam.erase(0, 1);
    if (fam.size() > 7 && fam[6] == '+') {   // 子集标记 ABCDEF+Face
        bool allUp = true;
        for (int i = 0; i < 6; i++) if (fam[i] < 'A' || fam[i] > 'Z') { allUp = false; break; }
        if (allUp) fam = fam.substr(7);
    }
    static const char* suffix[] = {"-BoldItalic", "-BoldOblique", "-Italic", "-Oblique", "-Bold", "-Regular", "-Medium"};
    for (const char* s : suffix) {
        size_t p = fam.rfind(s);
        if (p != std::string::npos && p + strlen(s) == fam.size()) { fam.erase(p); break; }
    }
    std::string low = fam;
    for (char& c : low) c = (char)tolower((unsigned char)c);
    if (low == "helvetica" || low == "arialmt" || low == "liberation sans") fam = "Arial";
    else if (low == "times-roman" || low == "timesnewroman" || low == "liberation serif") fam = "Times New Roman";
    else if (low == "courier" || low == "couriernew" || low == "liberation mono") fam = "Courier New";
    else if (fam.empty()) fam = "Microsoft YaHei";
    return fam;
}

static HFONT makeItemFont(const TextItem& it) {
    std::wstring fam = u8toW(resolveFaceName(it));
    LONG w = it.bold ? FW_BOLD : (it.weight >= 500 ? it.weight : FW_NORMAL);
    return CreateFontW(-std::max(1, (int)it.fontSizePx), 0, 0, 0, w,
                       it.italic ? TRUE : FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                       OUT_OUTLINE_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                       VARIABLE_PITCH, fam.c_str());
}

// 灰度字形掩码(GGO_GRAY8: 0..64)
struct GlyphMask {
    int w = 0, h = 0, pitch = 0;
    int ox = 0, oy = 0;          // 字形盒左上相对基线原点(oy 向上为正)
    int adv = 0;                 // 推进
    std::vector<uint8_t> a;
};

static const MAT2& idMat() {
    static MAT2 m = {{0, 1}, {0, 0}, {0, 0}, {0, 1}};
    return m;
}

static bool glyphMask(HDC dc, wchar_t ch, GlyphMask& g) {
    GLYPHMETRICS gm = {};
    DWORD need = GetGlyphOutlineW(dc, ch, GGO_GRAY8_BITMAP, &gm, 0, nullptr, &idMat());
    if (need == GDI_ERROR) return false;
    g.adv = gm.gmCellIncX;
    if (need == 0) { g.w = g.h = g.pitch = 0; g.ox = g.oy = 0; return true; }
    g.a.resize(need);
    if (GetGlyphOutlineW(dc, ch, GGO_GRAY8_BITMAP, &gm, need, g.a.data(), &idMat()) == GDI_ERROR)
        return false;
    g.w = gm.gmBlackBoxX; g.h = gm.gmBlackBoxY;
    g.pitch = (g.w + 3) & ~3;
    g.ox = gm.gmptGlyphOrigin.x; g.oy = gm.gmptGlyphOrigin.y;
    return true;
}

// (#2951) 行内前缀测宽: 同款 GDI 字体(makeItemFont)量 UTF-8 前缀(光标定位)
float textItemMeasureWidth(const TextItem& it, const std::string& utf8Prefix) {
    if (utf8Prefix.empty()) return 0.f;
    HDC dc = GetDC(nullptr);
    HFONT f = makeItemFont(it);
    auto old = SelectObject(dc, f);
    SIZE sz = {};
    std::wstring w = u8toW(utf8Prefix);
    if (!w.empty()) GetTextExtentPoint32W(dc, w.c_str(), (int)w.size(), &sz);
    SelectObject(dc, old);
    DeleteObject(f);
    ReleaseDC(nullptr, dc);
    return (float)sz.cx;
}

// (#2952 R1) 首行基线(画布像素): 提取项按 PDF ink bbox(y=墨顶, h=墨高)×字体
// ascent/(ascent+descent) 比例还原(PDFium bbox=实际墨迹范围, 固定 0.8em 猜测
// =纵向错位→"排版与看图不一致"); 新建项(无 srcRuns)= y + 0.8em
static float baselineWithDC(HDC dc, const TextItem& it, int canvasH) {
    if (!it.srcRuns.empty() && it.h > 0.f) {
        TEXTMETRICW tm = {};
        BOOL ok = GetTextMetricsW(dc, &tm);
        float tot = (float)tm.tmAscent + (float)tm.tmDescent;
        float ratio = (ok && tot > 0.f) ? (float)tm.tmAscent / tot : 0.8f;
        return it.y * canvasH + it.h * canvasH * ratio;
    }
    return it.y * canvasH + it.fontSizePx * 0.8f;
}

float textItemBaselinePx(const TextItem& it, int canvasH) {
    HDC dc = GetDC(nullptr);
    HFONT f = makeItemFont(it);
    auto old = SelectObject(dc, f);
    float v = baselineWithDC(dc, it, canvasH);
    SelectObject(dc, old);
    DeleteObject(f);
    ReleaseDC(nullptr, dc);
    return v;
}

int layoutTextItem(TextItem& it, int canvasW, int canvasH) {
    it.lines.clear();
    if (canvasW <= 0 || canvasH <= 0 || it.fontSizePx < 1.f || it.text.empty()) return 0;    HDC dc = GetDC(nullptr);
    HFONT f = makeItemFont(it);
    auto old = SelectObject(dc, f);
    const float bx = it.x * canvasW;
    // (#2952 R1) 换行宽=原框宽×1.03: GDI 替换字体量宽与 PDF 推进宽度存在小差,
    // 严格框宽会把本来放得下的编辑文本腰斩(伪换行)
    const float bw = (it.w > 0.f) ? it.w * canvasW * 1.03f : 1e9f;   // w=0 → 不换行
    const float lineH = it.fontSizePx * 1.25f;
    float baseline = baselineWithDC(dc, it, canvasH);
    std::wstring full = u8toW(it.text);
    // (#2952 R1) 未改文本的提取项: 单行直出, 不参与重排(消灭莫名换行, 与看图
    // PDFium 原文行结构一致)
    if (!it.srcRuns.empty() && it.text == it.baseText &&
        it.text.find('\n') == std::string::npos) {
        TextLine ln; ln.x = bx; ln.y = baseline; ln.text = it.text;
        it.lines.push_back(std::move(ln));
        SelectObject(dc, old);
        DeleteObject(f);
        ReleaseDC(nullptr, dc);
        return 1;
    }
    size_t s = 0;
    while (s <= full.size()) {
        size_t nl = full.find(L'\n', s);
        size_t segEnd = (nl == std::wstring::npos) ? full.size() : nl;
        size_t i = s;
        while (i < segEnd) {
            size_t j = i, lastFit = i, lastSpace = std::wstring::npos;
            while (j < segEnd) {
                if (full[j] == L' ') lastSpace = j;
                SIZE sz = {};
                GetTextExtentPoint32W(dc, full.c_str() + i, (int)(j - i + 1), &sz);
                if (sz.cx > bw && j > i) break;
                lastFit = j + 1;
                j++;
            }
            size_t cut = lastFit;
            if (cut < segEnd && lastSpace != std::wstring::npos && lastSpace + 1 > i && lastSpace + 1 <= cut)
                cut = lastSpace + 1;   // 空格优先断点
            if (cut == i) cut = i + 1; // 防死循环(超窄)
            TextLine ln;
            ln.x = bx;
            ln.y = baseline;
            std::wstring seg = full.substr(i, cut - i);
            std::string u8;
            for (wchar_t wc : seg) {
                uint32_t cp = wc;
                if (cp >= 0xD800 && cp < 0xE000) continue;
                if (cp < 0x80) u8 += (char)cp;
                else if (cp < 0x800) { u8 += (char)(0xC0 | (cp >> 6)); u8 += (char)(0x80 | (cp & 0x3F)); }
                else { u8 += (char)(0xE0 | (cp >> 12)); u8 += (char)(0x80 | ((cp >> 6) & 0x3F)); u8 += (char)(0x80 | (cp & 0x3F)); }
            }
            ln.text = std::move(u8);
            it.lines.push_back(std::move(ln));
            baseline += lineH;
            i = cut;
        }
        if (nl == std::wstring::npos) break;
        s = nl + 1;
        if (s == full.size()) { TextLine empty; empty.x = bx; empty.y = baseline; it.lines.push_back(std::move(empty)); }
    }
    SelectObject(dc, old);
    DeleteObject(f);
    ReleaseDC(nullptr, dc);
    return (int)it.lines.size();
}

// src-over 像素混合
static void blendPx(uint8_t* rgba, int W, int H, int x, int y,
                    uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (a == 0 || x < 0 || y < 0 || x >= W || y >= H) return;
    uint8_t* p = rgba + ((size_t)y * W + x) * 4;
    if (p[3] == 0 || a == 255) {
        p[0] = r; p[1] = g; p[2] = b; p[3] = a;
        return;
    }
    int sa = a, da = p[3];
    int oa = sa + da * (255 - sa) / 255;
    if (oa <= 0) return;
    p[0] = (uint8_t)((r * sa + p[0] * da * (255 - sa) / 255) / oa);
    p[1] = (uint8_t)((g * sa + p[1] * da * (255 - sa) / 255) / oa);
    p[2] = (uint8_t)((b * sa + p[2] * da * (255 - sa) / 255) / oa);
    p[3] = (uint8_t)oa;
}

// 单字形盖章(掩码×颜色)
static void stampGlyph(uint8_t* rgba, int W, int H, const GlyphMask& g,
                       float penX, float baseline, float offX, float offY,
                       const uint8_t col[4]) {
    if (g.w <= 0 || g.h <= 0 || col[3] == 0) return;
    const float gx = penX + g.ox + offX;
    const float gy = baseline - g.oy + offY;
    // GGO_GRAY8 灰度值域 0..64(64=满覆盖): alpha = gray/64 × col[3]
    // (#15007) 旧式 /(255*64) 多除 255 → 满灰度 alpha≈1/255 字形全透明
    const float aScale = (float)col[3] / 64.f;
    for (int iy = 0; iy < g.h; iy++) {
        for (int ix = 0; ix < g.w; ix++) {
            uint8_t gray = g.a[(size_t)iy * g.pitch + ix];
            if (!gray) continue;
            int a = (int)(gray * aScale);
            if (a <= 0) continue;
            blendPx(rgba, W, H, (int)(gx + ix + 0.5f), (int)(gy + iy + 0.5f), col[0], col[1], col[2], (uint8_t)a);
        }
    }
}

void bakeTextItem(uint8_t* rgba, int W, int H, const TextItem& it) {
    if (!rgba || W <= 0 || H <= 0 || it.text.empty()) return;
    TextItem work = it;   // 无排版先排版(画布=W×H 像素)
    if (work.lines.empty()) layoutTextItem(work, W, H);
    if (work.lines.empty()) return;
    HDC dc = GetDC(nullptr);
    HFONT f = makeItemFont(work);
    auto old = SelectObject(dc, f);
    const float PI = 3.14159265f;
    const float shadowDx = std::cos(work.shadowAngleDeg * PI / 180.f) * work.shadowDistPx;
    const float shadowDy = std::sin(work.shadowAngleDeg * PI / 180.f) * work.shadowDistPx;
    const int outlineR = (int)(work.outlineWidthPx + 0.5f);
    std::vector<std::vector<GlyphMask>> lineG;
    std::vector<float> pen0;
    for (const auto& ln : work.lines) {
        std::vector<GlyphMask> gs;
        for (wchar_t c : u8toW(ln.text)) { GlyphMask g; glyphMask(dc, c, g); gs.push_back(std::move(g)); }
        lineG.push_back(std::move(gs));
        pen0.push_back(ln.x);
    }
    // pass1 阴影(方向/距离/颜色自定义; 硬阴影)
    if (work.shadowDistPx > 0.f && work.shadowColor[3] > 0)
        for (size_t li = 0; li < work.lines.size(); li++) {
            float pen = pen0[li];
            for (const auto& g : lineG[li]) {
                stampGlyph(rgba, W, H, g, pen, work.lines[li].y, shadowDx, shadowDy, work.shadowColor);
                pen += g.adv;
            }
        }
    // pass2 加边(8方向×1..r 环形盖章 = 实心描边)
    if (outlineR > 0 && work.outlineColor[3] > 0)
        for (size_t li = 0; li < work.lines.size(); li++) {
            float pen = pen0[li];
            for (const auto& g : lineG[li]) {
                for (int dir = 0; dir < 8; dir++) {
                    float dx = std::cos(dir * PI / 4.f), dy = std::sin(dir * PI / 4.f);
                    for (int r = 1; r <= outlineR; r++)
                        stampGlyph(rgba, W, H, g, pen, work.lines[li].y, dx * r, dy * r, work.outlineColor);
                }
                pen += g.adv;
            }
        }
    // pass3 填充
    for (size_t li = 0; li < work.lines.size(); li++) {
        float pen = pen0[li];
        for (const auto& g : lineG[li]) {
            stampGlyph(rgba, W, H, g, pen, work.lines[li].y, 0, 0, work.color);
            pen += g.adv;
        }
    }
    SelectObject(dc, old);
    DeleteObject(f);
    ReleaseDC(nullptr, dc);
}

#else // !_WIN32

int layoutTextItem(TextItem& it, int, int) {
    it.lines.clear();
    if (it.text.empty()) return 0;
    TextLine ln; ln.x = it.x; ln.y = it.y + it.fontSizePx * 0.8f; ln.text = it.text;
    it.lines.push_back(std::move(ln));
    return 1;
}
void bakeTextItem(uint8_t*, int, int, const TextItem&) {}
float textItemBaselinePx(const TextItem& it, int canvasH) {
    return it.y * canvasH + it.fontSizePx * 0.8f;
}

#endif

void bakeTextItems(std::vector<TextItem>& items, uint8_t* rgba, int W, int H,
                   const std::vector<int>* bgApplied) {
    if (!rgba || W <= 0 || H <= 0) return;
    memset(rgba, 0, (size_t)W * H * 4);
    for (auto& it : items) {
        // (#2952 R4 单一显示谓词状态机) 烘焙集 = 新建项(srcRuns 空) ∪ 已编辑
        // 提取项(签名偏离基线) ∪ "背景已删该对象但项回到未编辑态"过渡项
        // (bgApplied: undo 把文本改回原文时背景尚未恢复, 继续烘焙防文字消失)。
        // 其余未编辑提取项不烘焙: 原文由背景层 PDFium 同源渲染(与看图一致,
        // 不许 GDI 重排)。写回不受影响(boxes 全量序列化, 插件按 liveRuns 配对)。
        bool bgHadIt = false;
        if (bgApplied) {
            for (const auto& r : it.srcRuns) {
                if (r.objIndex < 0) continue;
                for (int v : *bgApplied)
                    if (v == r.objIndex) { bgHadIt = true; break; }
                if (bgHadIt) break;
            }
        }
        if (textItemUnedited(it) && !bgHadIt) continue;
        layoutTextItem(it, W, H);
        bakeTextItem(rgba, W, H, it);
        // (#2947红线) 排版结果是派生缓存: 烘焙后清空 lines — 否则量化签名含 LS,
        // 提取项被误判"已编辑"(序列化多出 LS → 插件写回整页重写, 破坏未编辑跳过)
        it.lines.clear();
    }
}

} // namespace fccedit


