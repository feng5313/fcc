// editor_text.cpp — (#2947) 文本图层: codec(与插件兼容) + GDI 排版 + CPU 特效烘焙
#include "editor_text.h"
#include "crt_safe.h"
#include "b64_util.h"   // #3301: b64::encode/decode 统一实现
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cctype>
#include <cmath>
#include <algorithm>
#include <map>
#include <mutex>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_SYNTHESIS_H
#include "math_const.h"   // refine4 P1-4: PI 常量单源
#endif

namespace fccedit {

// ---------------------------------------------------------------- base64
// #3301 → src/b64_util.h 统一实现; 原语义: 空格为非法字符(仅跳 =\n\r)
static const b64::DecodeOpts kTextB64 = [] {
    b64::DecodeOpts o;
    o.skipSpace = false;
    return o;
}();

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
    // (#2983) fontPath 不参与内容签名: 它是 fontFamily 的派生解析产物(惰性补齐),
    // 计入会让未编辑提取项在补齐路径后被误判已编辑(GDI 替换字面+写回重写=整页
    // 文字变粗/漂移); 插件 pdf_text_format::textBoxQuantHash 同步剔除。
    h = fnvStr(h, b.fontFamily);
    h = fnvI(h, q1e4(b.fontSizePx));
    h = fnvI(h, b.italic); h = fnvI(h, b.bold); h = fnvI(h, b.weight);
    // (#2983-R5) 排版参数无条件混入: 与插件 pdf_text_format::textBoxQuantHash
    // 同构契约(字段/顺序/量化一致, #2995 已按此实现) — 未编辑判定两侧必须相等;
    // 旧缓存由插件 pdf_extract_rev=2 重提取失效, 不靠条件哈希兼容
    h = fnvI(h, q1e4(b.letterSpacingPx)); h = fnvI(h, q1e4(b.lineHeightMul));
    h = fnvI(h, b.wrapMode); h = fnvI(h, b.textAlign);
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

// (#2983-R8) 渲染墨迹未变: 尾部空白差异不产生墨迹(尾部空格/换行等), 渲染管线
// (keep/bake/挖洞)据此保持 stratum 原样 → 像素逐位不变。写回仍按原文口径。
// (#2983-R13) 墨迹口径补全: 墨迹=渲染输出 = 文本内容 × 几何(x/y/w/h) × 样式
// (字号/字体/颜色/排版参数)。尾部空白不改墨迹 ✓, 但拖动文本框(x/y 变)改墨迹
// 位置、缩放改墨迹大小 — 旧实现只比 trimTail(text) → 拖动后仍判"未编辑" →
// stratum 保留原位旧墨 + bake 新位置 = 双份文字(双重渲染, 风主#15187 实锤)。
// 修正: 尾部空白豁免之外, 其余字段(几何/样式)必须与提取基线一致 — 用
// baseText 代换 text 后的 quantHash 与 originHash 全等判定(空格场景: 几何
// 未变 → 相等 → stratum 原样逐位不变; 拖动/缩放场景: 几何变 → 不等 → keep
// 剔除 → stratum 挖旧墨, 仅 bake 新位置)。
bool textItemInkUnedited(const TextItem& b) {
    if (textItemUnedited(b)) return true;
    if (b.originHash == 0 || !b.lines.empty()) return false;
    auto trimTail = [](const std::string& s) {
        size_t e = s.size();
        while (e > 0 && (unsigned char)s[e - 1] <= ' ') e--;
        return s.substr(0, e);
    };
    if (trimTail(b.text) != trimTail(b.baseText)) return false;
    TextItem c = b;               // text 归位(豁免尾部空白)后全字段比基线
    c.text = b.baseText;
    c.lines.clear();              // 派生缓存不参与签名
    return textItemQuantHash(c) == b.originHash;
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
        s += ";T:" + b64::encode((const uint8_t*)b.text.data(), b.text.size());
        // (#2952 R1) 基线文本(仅与当前 text 不同时写; 插件 pdf_text_format
        // parser 按 ";KEY:" 取值, 未知键忽略=向后兼容, 写回判定不受影响)
        if (!b.baseText.empty() && b.baseText != b.text)
            s += ";BT:" + b64::encode((const uint8_t*)b.baseText.data(), b.baseText.size());
        if (!b.fontPath.empty()) s += ";FP:" + b64::encode((const uint8_t*)b.fontPath.data(), b.fontPath.size());
        // (#2983) TTC 字面序号(纯 ttf 恒 0 不写; 插件 parser 未知键忽略=兼容)
        if (!b.fontPath.empty() && b.fontFace > 0) s += ";FI:" + std::to_string(b.fontFace);
        if (!b.fontFamily.empty()) s += ";FN:" + b64::encode((const uint8_t*)b.fontFamily.data(), b.fontFamily.size());
        s += ";S:" + f4(b.fontSizePx);
        s += ";IT:" + std::to_string(b.italic) + ";BL:" + std::to_string(b.bold);
        s += ";WT:" + std::to_string(b.weight);
        // (#2983-R5) 排版参数(插件 parser 未知键忽略=兼容; 写回侧同步)
        s += ";TP:" + f4(b.letterSpacingPx);
        s += ";LH:" + f4(b.lineHeightMul);
        s += ";WM:" + std::to_string(b.wrapMode);
        s += ";AL:" + std::to_string(b.textAlign);
        s += ";C:" + rgba(b.color);
        s += ";SH:" + f4(b.shadowAngleDeg) + "," + f4(b.shadowDistPx) + "," + rgba(b.shadowColor);
        s += ";OL:" + f4(b.outlineWidthPx) + "," + rgba(b.outlineColor);
        s += ";TF:";
        for (int i = 0; i < 16; i++) { if (i) s += ","; s += f4(b.transform[i]); }
        s += ";MS:" + std::to_string(b.materialSlot);
        // (#2983) OG 绝对值写出(x+dx, y+dy): 插件写回按绝对锚定位; 拖动后随框更新
        if (b.originDX >= 0.f && b.originDY >= 0.f &&
            b.x + b.originDX >= 0.f && b.y + b.originDY >= 0.f)
            s += ";OG:" + f4(b.x + b.originDX) + "," + f4(b.y + b.originDY);
        if (!b.lines.empty()) {
            std::string blob;
            for (const auto& ln : b.lines) {
                blob += f4(ln.x); blob += "\x01"; blob += f4(ln.y); blob += "\x01";
                blob += ln.text; blob += "\x02";
            }
            s += ";LS:" + b64::encode((const uint8_t*)blob.data(), blob.size());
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
            b.srcX0 = b.x; b.srcY0 = b.y; b.srcW0 = b.w; b.srcH0 = b.h;  // (#2983-R6) 基线框快照
            if (fieldVal(item, "T", v)) { std::string t; if (b64::decode(v, t, kTextB64)) b.text = std::move(t); }
            // (#2952 R1) BT=提取基线文本; 缺失(插件提取件/旧档)⇒ 基线=当前文本
            if (fieldVal(item, "BT", v)) { std::string t; if (b64::decode(v, t, kTextB64)) b.baseText = std::move(t); }
            else b.baseText = b.text;
            if (fieldVal(item, "FP", v)) { std::string t; if (b64::decode(v, t, kTextB64)) b.fontPath = std::move(t); }
            if (fieldVal(item, "FI", v)) b.fontFace = std::max(0, atoi(v.c_str()));
            if (fieldVal(item, "FN", v)) { std::string t; if (b64::decode(v, t, kTextB64)) b.fontFamily = std::move(t); }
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
            // (#2983-R5) 排版参数
            if (fieldVal(item, "TP", v)) b.letterSpacingPx = parseFloatSafe(v);
            if (fieldVal(item, "LH", v)) {
                float m = parseFloatSafe(v, 1.25f);
                b.lineHeightMul = (m >= 0.5f && m <= 10.f) ? m : 1.25f;
            }
            if (fieldVal(item, "WM", v)) b.wrapMode = std::max(0, atoi(v.c_str())) ? 1 : 0;
            if (fieldVal(item, "AL", v)) b.textAlign = std::max(0, std::min(2, atoi(v.c_str())));
            // (#2983) OG=首字符 origin 锚(绝对归一化)→存为相对框左上偏移;
            // 缺失/锚在框左上之前(旧数据被拖动过)⇒ 丢弃, 排版回退比例推算
            if (fieldVal(item, "OG", v)) {
                size_t c1 = v.find(',');
                if (c1 != std::string::npos) {
                    float ox = parseFloatSafe(v.substr(0, c1), -1.f);
                    float oy = parseFloatSafe(v.substr(c1 + 1), -1.f);
                    if (ox >= 0.f && oy >= 0.f) {
                        b.originDX = std::max(0.f, ox - b.x);
                        b.originDY = std::max(0.f, oy - b.y);
                    }
                }
            }
            if (fieldVal(item, "LS", v)) {
                std::string blob;
                if (b64::decode(v, blob, kTextB64)) {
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

// UTF-8 → UTF-32 codepoint 序列(astral emoji 完整保留, 不经 surrogate 拆裂)
static std::u32string u8toCp(const std::string& s) {
    std::u32string out;
    for (size_t i = 0; i < s.size();) {
        unsigned c = (unsigned char)s[i];
        uint32_t cp = c; size_t adv = 1;
        if (c >= 0xF0 && i + 3 < s.size()) { cp = ((c & 7) << 18) | ((s[i+1] & 63) << 12) | ((s[i+2] & 63) << 6) | (s[i+3] & 63); adv = 4; }
        else if (c >= 0xE0 && i + 2 < s.size()) { cp = ((c & 15) << 12) | ((s[i+1] & 63) << 6) | (s[i+2] & 63); adv = 3; }
        else if (c >= 0xC0 && i + 1 < s.size()) { cp = ((c & 31) << 6) | (s[i+1] & 63); adv = 2; }
        i += adv;
        out += (char32_t)cp;
    }
    return out;
}

// UTF-32 → UTF-8(含 astral 4 字节分支; 断行重组行文本用)
static std::string cpToU8(const std::u32string& s) {
    std::string out;
    for (char32_t c : s) {
        uint32_t cp = (uint32_t)c;
        if (cp < 0x80) out += (char)cp;
        else if (cp < 0x800) { out += (char)(0xC0 | (cp >> 6)); out += (char)(0x80 | (cp & 0x3F)); }
        else if (cp < 0x10000) { out += (char)(0xE0 | (cp >> 12)); out += (char)(0x80 | ((cp >> 6) & 0x3F)); out += (char)(0x80 | (cp & 0x3F)); }
        else { out += (char)(0xF0 | (cp >> 18)); out += (char)(0x80 | ((cp >> 12) & 0x3F)); out += (char)(0x80 | ((cp >> 6) & 0x3F)); out += (char)(0x80 | (cp & 0x3F)); }
    }
    return out;
}

// emoji 疑似段: 主字体缺字形时回退 seguiemj(COLR 彩色)。
// VS16(U+FE0F)/ZWJ(U+200D) 不在段内: 主字体无此字形 → 直接丢弃不占位
static bool isEmojiCp(uint32_t cp) {
    return (cp >= 0x1F000 && cp <= 0x1FAFF) ||   // SMP emoji 主体
           (cp >= 0x2600 && cp <= 0x27BF) ||     // ☀☕❤⚽ 等 BMP 符号 emoji
           (cp >= 0x2B00 && cp <= 0x2BFF);       // ⭐⬛ 等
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

// (#2983) 已安装 GDI 家族名解析: PDF 基名常为连写形式("MicrosoftYaHei"/
// "SegoeUI"/"CambriaMath"), Windows 家族名带空格("Microsoft YaHei"/
// "Segoe UI"/"Cambria Math") — CreateFontW 直接用连写名=映射失败回退默认
// 字体(字形外观变化/合成粗体=编辑后文本"变粗"根因)。枚举已装 TrueType
// 家族一次缓存, 按"去空格+忽略大小写"键匹配; 未命中原样返回(交 GDI 回退)。
static std::wstring resolveGdiFamily(const std::string& famRaw) {
    static std::mutex s_mtx;
    static std::map<std::string, std::wstring> s_cache;      // 原名→解析结果
    static std::map<std::string, std::wstring> s_normMap;    // 规范键→家族名
    static bool s_enumDone = false;
    std::lock_guard<std::mutex> lk(s_mtx);
    auto it = s_cache.find(famRaw);
    if (it != s_cache.end()) return it->second;
    if (!s_enumDone) {
        struct EnumCtx { std::vector<std::wstring>* out; };
        std::vector<std::wstring> installed;
        EnumCtx ec{&installed};
        HDC dc = GetDC(nullptr);
        if (dc) {
            LOGFONTW lf = {};
            lf.lfCharSet = DEFAULT_CHARSET;
            EnumFontFamiliesExW(dc, &lf,
                [](const LOGFONTW* lf, const TEXTMETRICW*, DWORD type, LPARAM lp) -> int {
                    auto* ctx = (EnumCtx*)lp;
                    // 只收 TrueType 家族(光栅/矢量设备字体不参与匹配)
                    if (type & TRUETYPE_FONTTYPE) ctx->out->push_back(lf->lfFaceName);
                    return TRUE;
                }, (LPARAM)&ec, 0);
            ReleaseDC(nullptr, dc);
        }
        auto normKey = [](const std::string& s) {
            std::string t;
            for (char c : s) {
                if (c == ' ' || c == '\t') continue;
                t += (char)tolower((unsigned char)c);
            }
            return t;
        };
        auto wToU8 = [](const std::wstring& s) -> std::string {
            if (s.empty()) return {};
            int nb = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(),
                                         nullptr, 0, nullptr, nullptr);
            if (nb <= 0) return {};
            std::string out((size_t)nb, 0);
            WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), &out[0], nb,
                                nullptr, nullptr);
            return out;
        };
        for (const auto& n : installed) {
            std::string u8 = wToU8(n);
            s_normMap[normKey(u8)] = n;
        }
        s_enumDone = true;
    }
    std::wstring best = u8toW(famRaw);
    std::string wantKey;
    for (char c : famRaw) {
        if (c == ' ' || c == '\t') continue;
        wantKey += (char)tolower((unsigned char)c);
    }
    auto f = s_normMap.find(wantKey);
    if (f != s_normMap.end()) best = f->second;
    s_cache[famRaw] = best;
    return best;
}

static HFONT makeItemFont(const TextItem& it) {
    std::wstring fam = resolveGdiFamily(resolveFaceName(it));
    LONG w = it.bold ? FW_BOLD : (it.weight >= 500 ? it.weight : FW_NORMAL);
    return CreateFontW(-std::max(1, (int)it.fontSizePx), 0, 0, 0, w,
                       it.italic ? TRUE : FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                       OUT_OUTLINE_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                       VARIABLE_PITCH, fam.c_str());
}

// 字形覆盖掩码(FreeType: 0..255; GDI GGO_GRAY8 兜底: 0..64)
struct GlyphMask {
    int w = 0, h = 0, pitch = 0;
    int ox = 0, oy = 0;          // 字形盒左上相对基线原点(oy 向上为正)
    int adv = 0;                 // 推进
    int scale = 255;             // 掩码满覆盖值
    std::vector<uint8_t> a;
    std::vector<uint8_t> rgba;   // 非空=彩色位图模式(seguiemj COLR 合成, RGBA 直通
                                 // alpha); 此时 a 闲置, stampGlyph 走彩色分支
};

static const MAT2& idMat() {
    static MAT2 m = {{0, 1}, {0, 0}, {0, 0}, {0, 1}};
    return m;
}

static bool glyphMask(HDC dc, uint32_t cp, GlyphMask& g) {
    if (cp > 0xFFFF) return false;   // GDI 兜底不支撑 astral(该路径仅 fontPath 缺失时罕见走到)
    wchar_t ch = (wchar_t)cp;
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
    g.scale = 64;
    return true;
}

// ---------------------------------------------------------------- 字形后端 (#2983)
// PDFium 就是 FreeType 光栅。旧编辑烘焙走 GDI GetGlyphOutline(GGO_GRAY8,
// ANTIALIASED_QUALITY): 无 gamma 校正 + hinting 口径不同, 同字号下笔画系统性
// 偏肥 ⇒ "原先非粗体的文本, 编辑后变成粗体"。改为按 fontPath(含粗体/斜体变体
// 文件)用 FreeType 取同一字面, 覆盖值直进 alpha ⇒ 与原文逐像素同肥瘦。
static std::recursive_mutex s_ftMtx;   // face 尺寸/变换是共享状态: 烘焙串行

struct GlyphSource {
    std::lock_guard<std::recursive_mutex> lk;
    FT_Face face = nullptr;   // 非空 = FreeType 后端
    HDC dc = nullptr;         // GDI 兜底(fontPath 缺失/加载失败)
    HFONT font = nullptr, prev = nullptr;
    bool boldSynth = false, italicSynth = false;
    float sizePx = 0.f;       // 当前字号(emoji 回退 face 字号同步用)
    GlyphSource() : lk(s_ftMtx) {}
};

static FT_Library ftLib() {
    static FT_Library lib = nullptr;
    static std::once_flag of;
    std::call_once(of, [] { FT_Init_FreeType(&lib); });
    return lib;
}

// fontPath+faceIndex → FT_Face(缓存; 失败缓存 nullptr 免反复试)
static FT_Face ftFaceCached(const std::string& path, int index) {
    static std::map<std::pair<std::string, int>, FT_Face> cache;
    static std::mutex mtx;
    std::lock_guard<std::mutex> lk(mtx);
    const auto key = std::make_pair(path, index);
    auto f = cache.find(key);
    if (f != cache.end()) return f->second;
    FT_Face face = nullptr;
    FT_Library lib = ftLib();
    if (lib) FT_New_Face(lib, path.c_str(), index, &face);
    cache[key] = face;
    return face;
}

bool ftHasBitmapStrikes(const std::string& path, int index) {
    FT_Face f = ftFaceCached(path, index);
    return f != nullptr && FT_HAS_FIXED_SIZES(f);
}

// (#2983) 规范键: 去空格/制表/连字符/下划线/点 + 小写 — PDF 连写名
// ("MicrosoftYaHei") 与系统两词名("Microsoft YaHei") 归一为同键
static std::string normFaceKey(const std::string& s) {
    std::string t;
    for (char c : s) {
        if (c == ' ' || c == '\t' || c == '-' || c == '_' || c == '.') continue;
        t += (char)tolower((unsigned char)c);
    }
    return t;
}

// 字面粗体位: BOLD 旗标或 style_name 含 "bold"(msyh/msyhbd 的 family_name 同为
// "Microsoft YaHei", 粗体区分只能靠这里)
static bool ftFaceBold(FT_Face f) {
    if (!f) return false;
    if (f->style_flags & FT_STYLE_FLAG_BOLD) return true;
    const std::string sn = f->style_name ? f->style_name : "";
    for (size_t i = 0; i + 4 <= sn.size(); i++)
        if (_strnicmp(sn.c_str() + i, "bold", 4) == 0) return true;
    return false;
}

// FT face 校验: family_name 命中键集之一 + 粗体位与请求一致
static bool ftFaceOk(FT_Face f, const std::vector<std::string>& famKeys, bool wantBold) {
    if (!f) return false;
    const std::string fk = normFaceKey(f->family_name ? f->family_name : "");
    if (fk.empty()) return false;
    for (const auto& k : famKeys)
        if (fk == k) return ftFaceBold(f) == wantBold;
    return false;
}

// 字体注册表条目(值名规范键 → 文件路径), 一次性枚举缓存 — 文件路径权威,
// 完全不经 GDI 家族匹配(本机实测 GDI 对 "Microsoft YaHei"+FW_NORMAL 错配
// msyhbd.ttc Bold 字面且 GetFontData 返回剥 TTC 头的错位数据)
struct RegFontEntry { std::string nameKey; std::string path; };
static const std::vector<RegFontEntry>& regFontList() {
    static std::vector<RegFontEntry> list;
    static std::once_flag of;
    std::call_once(of, [] {
        const HKEY roots[] = { HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER };
        for (HKEY root : roots) {
            HKEY hKey = nullptr;
            if (RegOpenKeyExW(root, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Fonts",
                              0, KEY_READ, &hKey) != ERROR_SUCCESS)
                continue;
            for (DWORD idx = 0;; idx++) {
                wchar_t name[512]; DWORD nameLen = 512;
                BYTE data[1024]; DWORD dataLen = sizeof data; DWORD type = 0;
                if (RegEnumValueW(hKey, idx, name, &nameLen, nullptr, &type,
                                  data, &dataLen) != ERROR_SUCCESS || type != REG_SZ)
                    break;
                // 值名复合形("Family & Family UI (TrueType)" 一个文件注册多家族) →
                // 按 & 拆分, 每段独立条目(缺这段: "Microsoft YaHei & Microsoft
                // YaHei UI" 整串成键, 基名匹配永远失败)
                wchar_t clean[512];
                wcscpy_s(clean, name);
                if (wchar_t* p = wcschr(clean, L'(')) *p = 0;
                wchar_t* seg = clean;
                while (seg && *seg) {
                    wchar_t* amp = wcschr(seg, L'&');
                    if (amp) *amp = 0;
                    int cl = (int)wcslen(seg);
                    while (cl > 0 && seg[cl - 1] == L' ') seg[--cl] = 0;
                    while (*seg == L' ') seg++;
                    if (*seg) {
                        char nb[512], pb[512];
                        int nn = WideCharToMultiByte(CP_UTF8, 0, seg, -1, nb, sizeof nb, nullptr, nullptr);
                        int pn = WideCharToMultiByte(CP_UTF8, 0, (wchar_t*)data, -1, pb, sizeof pb, nullptr, nullptr);
                        if (nn > 1 && pn > 1) {
                            std::string nk = normFaceKey(std::string(nb, nn - 1));
                            std::string up(pb, pn - 1);
                            if (!nk.empty() && !up.empty()) {
                                if (up.find(":\\") == std::string::npos &&
                                    up.find(":/") == std::string::npos) {
                                    wchar_t wd[MAX_PATH];
                                    GetWindowsDirectoryW(wd, MAX_PATH);
                                    char wb[MAX_PATH * 2];
                                    int wn = WideCharToMultiByte(CP_UTF8, 0, wd, -1, wb, sizeof wb, nullptr, nullptr);
                                    up = (wn > 1 ? std::string(wb, wn - 1) : std::string("C:\\Windows")) +
                                         "\\Fonts\\" + up;
                                }
                                list.push_back({nk, up});
                            }
                        }
                    }
                    seg = amp ? amp + 1 : nullptr;
                }
            }
            RegCloseKey(hKey);
        }
    });
    return list;
}

// (#2983) 家族名 → 键集: 剥 PDF 子集前缀/样式词的基名 + 中英别名(注册表键名
// 中文 Windows 为本地化名"微软雅黑", PDF 里是英文名 — 双向别名缺一不可)
static std::vector<std::string> fontFamilyKeys(std::string fam) {
    if (!fam.empty() && fam[0] == '/') fam.erase(0, 1);
    if (fam.size() > 7 && fam[6] == '+') {   // PDF 子集标记 ABCDEF+Face
        bool allUp = true;
        for (int i = 0; i < 6; i++)
            if (fam[i] < 'A' || fam[i] > 'Z') { allUp = false; break; }
        if (allUp) fam = fam.substr(7);
    }
    static const char* suffix[] = {"-BoldItalic", "-BoldOblique", "-Italic", "-Oblique",
                                   "-Bold", "-Black", "-Heavy", "-Regular", "-Medium"};
    for (int pass = 0; pass < 2; pass++)
        for (const char* s : suffix) {
            size_t p = fam.rfind(s);
            if (p != std::string::npos && p + strlen(s) == fam.size()) { fam.erase(p); break; }
        }
    std::string low = fam;
    for (char& c : low) c = (char)tolower((unsigned char)c);
    if (low == "helvetica" || low == "arialmt" || low == "liberation sans") fam = "Arial";
    else if (low == "times-roman" || low == "timesnewroman" || low == "timesnewromanps" ||
             low == "liberation serif") fam = "Times New Roman";
    else if (low == "courier" || low == "couriernew" || low == "couriernewps" ||
             low == "liberation mono") fam = "Courier New";
    static const struct { const char* zh; const char* en; } kAlias[] = {
        {"宋体", "SimSun"}, {"新宋体", "NSimSun"}, {"黑体", "SimHei"},
        {"仿宋", "FangSong"}, {"仿宋_GB2312", "FangSong_GB2312"}, {"楷体", "KaiTi"},
        {"隶书", "LiSu"}, {"微软雅黑", "Microsoft YaHei"},
        {"微软雅黑 Light", "Microsoft YaHei Light"}, {"微软正黑", "Microsoft JhengHei"},
        {"等线", "DengXian"}, {"等线 Light", "DengXian Light"}, {"华文宋体", "STSong"},
        {"华文黑体", "STHeiti"}, {"华文楷体", "STKaiti"}, {"华文仿宋", "STFangsong"},
        {"幼圆", "YouYuan"}, {nullptr, nullptr}
    };
    std::vector<std::string> keys;
    keys.push_back(normFaceKey(fam));
    for (int i = 0; kAlias[i].zh; i++) {
        const std::string zk = normFaceKey(kAlias[i].zh), ek = normFaceKey(kAlias[i].en);
        if (zk == keys[0]) keys.push_back(ek);
        else if (ek == keys[0]) keys.push_back(zk);
    }
    return keys;
}

// (#2983) Fonts 目录字体文件直扫(一次性缓存): 注册表值名可被第三方字体安装器
// 劫持(实测本机 "Microsoft YaHei & Microsoft YaHei UI (TrueType)" 键被改指
// ZyfunHuge_v1.15.ttf), 但真字体文件(msyh.ttc 等)仍在磁盘 — 文件系统才是
// 真源, 注册表候选 FT 校验全败后逐文件按 face family+粗体位匹配兜底
static const std::vector<std::string>& fontDirFiles() {
    static std::vector<std::string> files;
    static std::once_flag of;
    std::call_once(of, [] {
        auto addDir = [](const std::wstring& dir) {
            for (const wchar_t* pat : {L"*.ttf", L"*.ttc", L"*.otf"}) {
                WIN32_FIND_DATAW fd;
                HANDLE h = FindFirstFileW((dir + L"\\" + pat).c_str(), &fd);
                if (h == INVALID_HANDLE_VALUE) continue;
                do {
                    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                    const std::wstring p = dir + L"\\" + fd.cFileName;
                    char u8[MAX_PATH * 3];
                    if (WideCharToMultiByte(CP_UTF8, 0, p.c_str(), -1, u8, sizeof u8,
                                            nullptr, nullptr) > 1)
                        files.push_back(u8);
                } while (FindNextFileW(h, &fd));
                FindClose(h);
            }
        };
        wchar_t wd[MAX_PATH];
        GetWindowsDirectoryW(wd, MAX_PATH);
        addDir(std::wstring(wd) + L"\\Fonts");
        if (const wchar_t* ld = fcc::wenvGet(L"LOCALAPPDATA"))   // 用户安装字体目录
            addDir(std::wstring(ld) + L"\\Microsoft\\Windows\\Fonts");
    });
    return files;
}

// (#2983) FT 权威字面解析(注册表候选 + FT face 校验): 见 editor_text.h 注释
FontFaceRef ftResolveFontFace(const std::string& family, int wantWeight, bool italic) {
    static std::map<std::string, FontFaceRef> cache;
    static std::mutex mtx;
    (void)italic;   // 斜体字面不做强校验(多数中文字体无斜体面, gsGlyph 合成兜底)
    const bool wantBold = wantWeight >= 600;
    const std::string ckey = family + "|" + std::to_string(wantWeight) + "|" + (italic ? "1" : "0");
    {
        std::lock_guard<std::mutex> lk(mtx);
        auto f = cache.find(ckey);
        if (f != cache.end()) return f->second;
    }
    FontFaceRef out;
    const std::vector<std::string> keys = fontFamilyKeys(family);
    if (!keys.empty() && !keys[0].empty()) {
        // 候选注册表键: 粗体项先试 "基名+bold" 变体键(注册表 "微软雅黑 Bold" →
        // msyhbd.ttc), 都不行再试基名键(face 粗体位校验会拒掉错字重文件)
        std::vector<std::string> tryKeys;
        if (wantBold)
            for (const auto& k : keys) tryKeys.push_back(k + "bold");
        for (const auto& k : keys) tryKeys.push_back(k);
        std::vector<std::string> files;
        for (const auto& e : regFontList()) {
            for (const auto& k : tryKeys)
                if (e.nameKey == k) { files.push_back(e.path); break; }
        }
        for (const auto& path : files) {
            FT_Face probe = ftFaceCached(path, 0);
            if (!probe) continue;
            const int faces = std::max(1, (int)probe->num_faces);
            for (int i = 0; i < faces; i++) {
                FT_Face f = i == 0 ? probe : ftFaceCached(path, i);
                if (ftFaceOk(f, keys, wantBold)) {
                    out.path = path;
                    out.index = i;
                    break;
                }
            }
            if (!out.path.empty()) break;
        }
        // 注册表候选全败(键名被第三方字体劫持/无键) → Fonts 目录直扫兜底
        if (out.path.empty()) {
            for (const auto& path : fontDirFiles()) {
                FT_Face probe = ftFaceCached(path, 0);
                if (!probe) continue;
                const int faces = std::max(1, (int)probe->num_faces);
                for (int i = 0; i < faces; i++) {
                    FT_Face f = i == 0 ? probe : ftFaceCached(path, i);
                    if (ftFaceOk(f, keys, wantBold)) {
                        out.path = path;
                        out.index = i;
                        break;
                    }
                }
                if (!out.path.empty()) break;
            }
        }
    }
    std::lock_guard<std::mutex> lk(mtx);
    cache[ckey] = out;
    return out;
}

// (#2983) fontPath 可用性校验(FT 可加载 + family + 粗体位一致):
// 清洗历史工程属性串携带的 GDI 毒数据(剥头错位/字面错配)
bool fontPathUsable(const std::string& path, int faceIndex,
                    const std::string& family, int wantWeight, bool italic) {
    if (path.empty()) return false;
    const std::vector<std::string> keys = fontFamilyKeys(family);
    if (keys.empty() || keys[0].empty()) return false;
    FT_Face f = ftFaceCached(path, faceIndex);
    return ftFaceOk(f, keys, wantWeight >= 600 || (family.find("bold") != std::string::npos));
}

static void gsInit(GlyphSource& gs, const TextItem& it) {
    // (#2983) 字面解析链(全 FT 权威, 零 GDI 家族匹配):
    // ① fontPath+fontFace(UI 解析/序列化产物, 已过校验)
    // ② ftResolveFontFace(注册表键名 → 文件, face family+粗体位校验)
    // ③ 全部失败 → GDI 光栅兜底(tmWeight 校验, 错配换 simsun 常规 face 保底)
    FT_Face face = it.fontPath.empty() ? nullptr : ftFaceCached(it.fontPath, it.fontFace);
    if (!face) {
        const FontFaceRef r = ftResolveFontFace(it.fontFamily,
                                                it.bold ? 700 : it.weight, it.italic != 0);
        if (!r.path.empty()) face = ftFaceCached(r.path, r.index);
    }
    if (face && FT_Set_Char_Size(face, 0, (FT_Fixed)(it.fontSizePx * 64.0), 72, 72) == 0) {
        gs.face = face;
        gs.sizePx = it.fontSizePx;
        gs.boldSynth = (it.bold != 0 || it.weight >= 700) &&
                       (face->style_flags & FT_STYLE_FLAG_BOLD) == 0;
        gs.italicSynth = it.italic != 0 && (face->style_flags & FT_STYLE_FLAG_ITALIC) == 0;
        return;
    }
    gs.dc = GetDC(nullptr);
    gs.font = makeItemFont(it);
    gs.prev = (HFONT)SelectObject(gs.dc, gs.font);
    // (#2983) GDI 兜底防御: GDI 家族匹配可错配字重(实测 FW_NORMAL 请求被配
    // Bold face) — tmWeight 与请求严重不符时弃 GDI 字面, FT 直开宋体常规
    // face 保底(内容可见优先); 宋体不可用则维持 GDI(可见性底线)
    TEXTMETRICW tm = {};
    if (GetTextMetricsW(gs.dc, &tm) &&
        std::abs((int)tm.tmWeight - (it.bold ? 700 : std::max(400, it.weight))) > 250) {
        FT_Face fb = ftFaceCached("C:\\Windows\\Fonts\\simsun.ttc", 0);
        if (fb && FT_Set_Char_Size(fb, 0, (FT_Fixed)(it.fontSizePx * 64.0), 72, 72) == 0) {
            SelectObject(gs.dc, gs.prev);
            DeleteObject(gs.font);
            ReleaseDC(nullptr, gs.dc);
            gs.dc = nullptr; gs.font = nullptr; gs.prev = nullptr;
            gs.face = fb;
            gs.sizePx = it.fontSizePx;
            gs.boldSynth = (it.bold != 0 || it.weight >= 700) &&
                           (fb->style_flags & FT_STYLE_FLAG_BOLD) == 0;
            gs.italicSynth = it.italic != 0 && (fb->style_flags & FT_STYLE_FLAG_ITALIC) == 0;
            return;
        }
    }
}

static void gsDone(GlyphSource& gs) {
    if (gs.dc) {
        if (gs.prev) SelectObject(gs.dc, gs.prev);
        if (gs.font) DeleteObject(gs.font);
        ReleaseDC(nullptr, gs.dc);
    }
    gs.dc = nullptr; gs.font = nullptr; gs.prev = nullptr; gs.face = nullptr;
}

// emoji 回退 face: seguiemj.ttf(COLRv0 矢量彩色), 懒加载+失败永久缓存; 字号同步
// (调用方持有 s_ftMtx, 静态共享 face 安全)
static FT_Face ftEmojiFace(float sizePx) {
    static FT_Face face = nullptr;
    static bool tried = false;
    static float faceSize = 0.f;
    if (!tried) {
        tried = true;
        FT_Library lib = ftLib();
        if (lib && FT_New_Face(lib, "C:\\Windows\\Fonts\\seguiemj.ttf", 0, &face) != 0)
            face = nullptr;   // 缺失(Win7/精简系统): emoji 丢弃不占位, 与旧行为一致
    }
    if (!face) return nullptr;
    if (faceSize != sizePx) {
        if (FT_Set_Char_Size(face, 0, (FT_Fixed)(sizePx * 64.0), 72, 72) != 0) return nullptr;
        faceSize = sizePx;
    }
    return face;
}

static bool gsGlyph(GlyphSource& gs, uint32_t cp, GlyphMask& g) {
    if (!gs.face) return glyphMask(gs.dc, cp, g);
    FT_Matrix m;
    m.xx = 0x10000; m.xy = 0;
    m.yx = gs.italicSynth ? (FT_Fixed)(0.22 * 65536) : 0;   // 无斜体字面 → 合成斜切
    m.yy = 0x10000;
    FT_Set_Transform(gs.face, gs.italicSynth ? &m : nullptr, nullptr);
    // 默认 hinting 光栅(实测与 PDFium 覆盖一致 ±7%; FT_LOAD_NO_HINTING 会把笔画
    // 加肥 ~50% = "编辑后变粗")
    FT_Face useFace = gs.face;
    FT_Int32 flags = FT_LOAD_RENDER;
    bool emojiColor = false;
    // 主字体无 cmap 映射(FT_Get_Char_Index==0 → .notdef 空字形"成功"吞字)或加载失败
    if (FT_Get_Char_Index(gs.face, (FT_ULong)cp) == 0 ||
        FT_Load_Char(gs.face, (FT_ULong)cp, flags) != 0) {
        // 主字体缺字形: emoji 段回退 seguiemj COLR 彩色(不合成粗/斜体);
        // 其余 codepoint 维持"字形缺失不占位"口径
        if (!isEmojiCp(cp)) return false;
        useFace = ftEmojiFace(gs.sizePx);
        if (!useFace) return false;
        FT_Set_Transform(useFace, nullptr, nullptr);
        flags |= FT_LOAD_COLOR;   // COLR 逐层自动合成 → FT_PIXEL_MODE_BGRA
        emojiColor = true;
    }
    if (FT_Load_Char(useFace, (FT_ULong)cp, flags) != 0) return false;
    FT_GlyphSlot sl = useFace->glyph;
    if (!emojiColor && gs.boldSynth) FT_GlyphSlot_Embolden(sl);   // 无粗体字面 → 合成加粗(含推进)
    g.adv = (int)(sl->advance.x >> 6);
    const FT_Bitmap& bm = sl->bitmap;
    g.scale = 255;
    g.w = (int)bm.width; g.h = (int)bm.rows;
    g.ox = (int)sl->bitmap_left; g.oy = (int)sl->bitmap_top;
    if (bm.pixel_mode == FT_PIXEL_MODE_BGRA) {
        // COLR 彩色位图: 预乘 → 直通 alpha, RGBA 存储(mask 通道闲置)
        g.pitch = g.w * 4;
        g.rgba.resize((size_t)g.w * g.h * 4);
        auto demul = [](uint8_t c, uint8_t a) -> uint8_t {
            return (a == 0) ? 0 : (uint8_t)std::min(255, (int)(255.0f * c / (float)a + 0.5f));
        };
        for (int y = 0; y < g.h; y++) {
            const uint8_t* src = bm.buffer + (size_t)y * bm.pitch;
            uint8_t* dst = &g.rgba[(size_t)y * g.w * 4];
            for (int x = 0; x < g.w; x++) {
                uint8_t b = src[x*4+0], gg = src[x*4+1], r = src[x*4+2], a = src[x*4+3];
                dst[x*4+0] = demul(r, a); dst[x*4+1] = demul(gg, a);
                dst[x*4+2] = demul(b, a); dst[x*4+3] = a;
            }
        }
        return true;
    }
    if (bm.pixel_mode == FT_PIXEL_MODE_MONO) {
        // 内嵌位图strike(如ZyfunHuge/SimSun @12/14/16px): FreeType返回1位打包位图
        // (pitch=ceil(w/8)字节/行)。解包为灰度(0/255), 1字节/像素, pitch=w;
        // 自底向上(负pitch)按行翻转兼容。stampGlyph按灰度掩码读取。
        g.pitch = g.w;
        g.a.assign((size_t)g.w * (size_t)g.h, 0);
        const int sp = (int)bm.pitch;                 // 源stride(可负=自底向上)
        const int ap = sp >= 0 ? sp : -sp;
        for (int y = 0; y < g.h; y++) {
            const uint8_t* row = bm.buffer + (size_t)(sp >= 0 ? y : (g.h - 1 - y)) * (size_t)ap;
            uint8_t* dst = &g.a[(size_t)y * (size_t)g.w];
            for (int x = 0; x < g.w; x++)
                dst[x] = ((row[x >> 3] >> (7 - (x & 7))) & 1) ? 255 : 0;
        }
        return true;
    }
    g.pitch = (int)bm.pitch;
    const size_t bytes = (size_t)std::max(0, (int)bm.pitch) * (size_t)std::max(0, (int)bm.rows);
    g.a.assign(bm.buffer, bm.buffer + bytes);
    return true;
}

// 基线比例兜底(无 OG 锚时): FreeType 面度量 / GDI TEXTMETRIC
static float gsAscentRatio(GlyphSource& gs) {
    if (gs.face) {
        float tot = (float)gs.face->ascender + std::abs((float)gs.face->descender);
        return tot > 0.f ? (float)gs.face->ascender / tot : 0.8f;
    }
    TEXTMETRICW tm = {};
    BOOL ok = GetTextMetricsW(gs.dc, &tm);
    float tot = (float)tm.tmAscent + (float)tm.tmDescent;
    return (ok && tot > 0.f) ? (float)tm.tmAscent / tot : 0.8f;
}

// (#2951/#2983) 行内前缀测宽: 与排版/烘焙同一字形后端累加推进(光标定位与出图
// 字距严格一致; GDI GetTextExtent 含 kerning 会与 FreeType 推进口径偏离)
float textItemMeasureWidth(const TextItem& it, const std::string& utf8Prefix) {
    if (utf8Prefix.empty()) return 0.f;
    GlyphSource gs;
    gsInit(gs, it);
    float w = 0.f;
    for (uint32_t ch : u8toCp(utf8Prefix)) {
        GlyphMask g;
        if (gsGlyph(gs, ch, g)) w += (float)g.adv + it.letterSpacingPx;   // (#2983-R5)
    }
    gsDone(gs);
    return w;
}

// (#2983) transform 是否恒等(无旋转): OG 锚只在轴向文本有效
static bool txIdentity(const TextItem& it) {
    static const float kId[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    for (int i = 0; i < 16; i++)
        if (std::abs(it.transform[i] - kId[i]) > 1e-6f) return false;
    return true;
}

// (#2952 R1/#2983) 首行基线(画布像素): 提取项优先用插件序列化的 PDF 首字符
// origin 锚(";OG:"→相对框顶偏移)= 精确基线且随框拖动; 缺失(旧工程)回退
// ink bbox×字体 ascent/(ascent+descent) 比例推算(近似, 有纵向漂移);
// 新建项(无 srcRuns)= y + 0.8em
static float baselineWithDC(GlyphSource& gs, const TextItem& it, int canvasH) {
    if (!it.srcRuns.empty()) {
        if (it.originDY >= 0.f && txIdentity(it))
            return (it.y + it.originDY) * canvasH;   // (#2983) 锚随框移动(精确对位)
        if (it.h > 0.f)
            return it.y * canvasH + it.h * canvasH * gsAscentRatio(gs);
    }
    return it.y * canvasH + it.fontSizePx * 0.8f;
}

float textItemBaselinePx(const TextItem& it, int canvasH) {
    GlyphSource gs;
    gsInit(gs, it);
    float v = baselineWithDC(gs, it, canvasH);
    gsDone(gs);
    return v;
}

int layoutTextItem(TextItem& it, int canvasW, int canvasH) {
    it.lines.clear();
    if (canvasW <= 0 || canvasH <= 0 || it.fontSizePx < 1.f || it.text.empty()) return 0;
    GlyphSource gs;
    gsInit(gs, it);
    // (#2983) 行首起笔 x: 提取项优先 框左+origin 偏移(精确消灭 ink-left 与原点
    // left-bearing 差, 且随框拖动); 缺失/旋转回退框左(ink bbox left)
    const bool ogOk = !it.srcRuns.empty() && it.originDX >= 0.f && txIdentity(it);
    const float bx = ogOk ? (it.x + it.originDX) * canvasW : it.x * canvasW;
    // (#2952 R1) 换行宽=原框宽×1.03: 替换字面量宽与 PDF 推进宽度存在小差,
    // 严格框宽会把本来放得下的编辑文本腰斩(伪换行);
    // (#2983-R5) 不换行(wrapMode=1)→1e9 溢出延伸; 行距=字号×行距倍数
    // (#16190) noWrapNext(尾部键入/粘贴): 本次排版溢出延伸不换行, 框随fit加长
    const bool nw = it.noWrapNext; it.noWrapNext = false;
    const float bw = (it.wrapMode == 0 && it.w > 0.f && !nw) ? it.w * canvasW * 1.03f : 1e9f;
    const float lineH = it.fontSizePx * it.lineHeightMul;
    const float ls = it.letterSpacingPx;   // (#2983-R5) 字距: 每字符推进追加
    const float boxL = it.x * canvasW;                      // (#2983-R5) 对齐参考框左
    const float boxW = (it.w > 0.f) ? it.w * canvasW : 0.f; // (#2983-R5) 对齐参考宽
    // (#2983-R5) 行可视宽: 去尾随空格(无墨迹不占对齐宽), 末字符推进含字距(末
    // 字距不产生墨迹, 从行宽扣除; 与烘焙同一字形后端保证量宽=排版=出图)
    auto visWidth = [&gs, ls](const std::u32string& s) -> float {
        size_t e = s.size();
        while (e > 0 && s[e - 1] == U' ') e--;
        float w = 0.f;
        for (size_t k = 0; k < e; k++) {
            GlyphMask g;
            if (gsGlyph(gs, s[k], g)) w += (float)g.adv + ls;
        }
        return (e > 0) ? w - ls : 0.f;
    };
    // (#2983-R5) 行 x: 左=OG锚/框左; 居中/右=按可视宽在框内重定位(超框退化左)
    auto alignX = [&it, boxL, boxW, bx](float visW) -> float {
        if (boxW > 0.f && visW < boxW && it.textAlign > 0)
            return (it.textAlign == 1) ? boxL + (boxW - visW) * 0.5f
                                       : boxL + boxW - visW;
        // (#16375) SVG text-anchor: 无框宽(it.w=0,boxW==0)→锚点居中/右对齐(boxL=it.x*canvasW=锚点x像素)。
        // middle: 以锚点为中心(boxL-visW/2); end: 右缘对齐锚点(boxL-visW)。
        // boxW<=0守卫: 仅SVG文字(无框)走锚点; 编辑器有框文字(boxW>0)溢出仍return bx(原行为不变)。
        if (boxW <= 0.f && it.textAlign == 1) return boxL - visW * 0.5f;
        if (boxW <= 0.f && it.textAlign == 2) return boxL - visW;
        return bx;
    };
    float baseline = baselineWithDC(gs, it, canvasH);
    std::u32string full = u8toCp(it.text);   // astral emoji 完整保留(不经 surrogate 拆裂)
    // (#2952 R1) 未改文本的提取项: 单行直出, 不参与重排(消灭莫名换行, 与看图
    // PDFium 原文行结构一致)
    if (!it.srcRuns.empty() && it.text == it.baseText &&
        it.text.find('\n') == std::string::npos) {
        TextLine ln; ln.y = baseline; ln.text = it.text;
        ln.x = (it.textAlign != 0) ? alignX(visWidth(full)) : bx;   // (#2983-R5) 对齐
        it.lines.push_back(std::move(ln));
        gsDone(gs);
        return 1;
    }
    size_t s = 0;
    while (s <= full.size()) {
        size_t nl = full.find(U'\n', s);
        size_t segEnd = (nl == std::u32string::npos) ? full.size() : nl;
        size_t i = s;
        while (i < segEnd) {
            // 逐字累加推进(与烘焙同一字形/字距口径; 旧 GetTextExtent 前缀量宽
            // 含 kerning, 会把行腰斩或溢出)
            size_t j = i, lastFit = i, lastSpace = std::u32string::npos;
            float curW = 0.f;
            while (j < segEnd) {
                GlyphMask g;
                if (!gsGlyph(gs, (uint32_t)full[j], g)) { j++; lastFit = j; continue; }
                if (full[j] == U' ') lastSpace = j;
                if (curW + (float)g.adv + ls > bw && j > i) break;   // (#2983-R5) 含字距
                curW += (float)g.adv + ls;
                lastFit = ++j;
            }
            size_t cut = lastFit;
            if (cut < segEnd && lastSpace != std::u32string::npos && lastSpace + 1 > i && lastSpace + 1 <= cut)
                cut = lastSpace + 1;   // 空格优先断点
            if (cut == i) cut = i + 1; // 防死循环(超窄)
            TextLine ln;
            ln.x = (it.textAlign != 0) ? alignX(visWidth(full.substr(i, cut - i))) : bx;   // (#2983-R5) 对齐
            ln.y = baseline;
            ln.text = cpToU8(full.substr(i, cut - i));   // astral 4 字节完整编码(旧实现丢弃 surrogate)
            it.lines.push_back(std::move(ln));
            baseline += lineH;
            i = cut;
        }
        if (nl == std::u32string::npos) break;
        s = nl + 1;
        if (s == full.size()) { TextLine empty; empty.x = bx; empty.y = baseline; it.lines.push_back(std::move(empty)); }
    }
    gsDone(gs);
    return (int)it.lines.size();
}

// (#3287) 框尺寸贴合排版结果: w=最长行可视宽(去尾随空格), h=行数×行距。
// 键入/换行/面板改参后烘焙期调用 → 边框精确框住内部文本。
void fitTextItemBox(TextItem& it, int W, int H) {
    if (it.lines.empty() || W <= 0 || H <= 0) return;
    GlyphSource gs; gsInit(gs, it);
    float maxW = 0.f;
    for (const auto& ln : it.lines) {
        std::u32string s = u8toCp(ln.text);
        while (!s.empty() && s.back() == U' ') s.pop_back();   // 尾随空格无墨迹
        float w = 0.f;
        for (uint32_t c : s) {
            GlyphMask g;
            if (gsGlyph(gs, c, g)) w += (float)g.adv + it.letterSpacingPx;
        }
        maxW = std::max(maxW, w);
    }
    gsDone(gs);
    // (#16190) 适当加长: 光标竖线不超出框外; (#16191) 只扩不缩(用户手动调框保留)
    const float pad = it.fontSizePx * 0.25f;
    const float needW = maxW + pad, needH = (float)it.lines.size() * it.fontSizePx * it.lineHeightMul + pad;
    if (maxW > 0.f && needW > it.w * W) it.w = needW / W;
    if (needH > it.h * H) it.h = needH / H;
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

// 单字形盖章(掩码×颜色; 彩色位图 glyph: 填充 pass 用位图真彩, 阴影/描边用其
// alpha 作遮罩×pass 颜色)
static void stampGlyph(uint8_t* rgba, int W, int H, const GlyphMask& g,
                       float penX, float baseline, float offX, float offY,
                       const uint8_t col[4], bool useGlyphColor = false) {
    if (g.w <= 0 || g.h <= 0 || col[3] == 0) return;
    const float gx = penX + g.ox + offX;
    const float gy = baseline - g.oy + offY;
    if (!g.rgba.empty()) {
        const float aScale = (float)col[3] / 255.f;
        for (int iy = 0; iy < g.h; iy++) {
            const uint8_t* src = &g.rgba[(size_t)iy * g.w * 4];
            for (int ix = 0; ix < g.w; ix++) {
                uint8_t a = (uint8_t)(src[ix*4+3] * aScale);
                if (!a) continue;
                const uint8_t* rgb = useGlyphColor ? &src[ix*4] : col;
                blendPx(rgba, W, H, (int)(gx + ix + 0.5f), (int)(gy + iy + 0.5f),
                        rgb[0], rgb[1], rgb[2], a);
            }
        }
        return;
    }
    // 掩码满覆盖值(g.scale): FreeType 255 / GDI GGO_GRAY8 64 → alpha = 覆盖 × col[3]
    // (#15007) 旧式 /(255*64) 多除 255 → 满灰度 alpha≈1/255 字形全透明
    const float aScale = (float)col[3] / (float)std::max(1, g.scale);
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
    GlyphSource src;
    gsInit(src, work);
    const float PI = kPi;
    const float shadowDx = std::cos(work.shadowAngleDeg * PI / 180.f) * work.shadowDistPx;
    const float shadowDy = std::sin(work.shadowAngleDeg * PI / 180.f) * work.shadowDistPx;
    const int outlineR = (int)(work.outlineWidthPx + 0.5f);
    std::vector<std::vector<GlyphMask>> lineG;
    std::vector<float> pen0;
    for (const auto& ln : work.lines) {
        std::vector<GlyphMask> masks;
        for (uint32_t c : u8toCp(ln.text)) {
            GlyphMask g;
            if (!gsGlyph(src, c, g)) continue;   // 字形缺失: 不占位(与 PDFium 兜底同口径)
            masks.push_back(std::move(g));
        }
        lineG.push_back(std::move(masks));
        pen0.push_back(ln.x);
    }
    // pass1 阴影(方向/距离/颜色自定义; 硬阴影)
    if (work.shadowDistPx > 0.f && work.shadowColor[3] > 0)
        for (size_t li = 0; li < work.lines.size(); li++) {
            float pen = pen0[li];
            for (const auto& g : lineG[li]) {
                stampGlyph(rgba, W, H, g, pen, work.lines[li].y, shadowDx, shadowDy, work.shadowColor);
                pen += (float)g.adv + work.letterSpacingPx;   // (#2983-R5) 字距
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
                pen += (float)g.adv + work.letterSpacingPx;   // (#2983-R5) 字距
            }
        }
    // pass3 填充
    for (size_t li = 0; li < work.lines.size(); li++) {
        float pen = pen0[li];
        for (const auto& g : lineG[li]) {
            stampGlyph(rgba, W, H, g, pen, work.lines[li].y, 0, 0, work.color, true);
            pen += (float)g.adv + work.letterSpacingPx;   // (#2983-R5) 字距
        }
    }
    gsDone(src);
}

#else // !_WIN32

int layoutTextItem(TextItem& it, int, int) {
    it.lines.clear();
    if (it.text.empty()) return 0;
    TextLine ln; ln.x = it.x; ln.y = it.y + it.fontSizePx * 0.8f; ln.text = it.text;
    it.lines.push_back(std::move(ln));
    return 1;
}
void fitTextItemBox(TextItem& it, int W, int H) {
    if (it.lines.empty() || W <= 0 || H <= 0) return;
    it.h = (float)it.lines.size() * it.fontSizePx * it.lineHeightMul / H;
}
void bakeTextItem(uint8_t*, int, int, const TextItem&) {}
float textItemBaselinePx(const TextItem& it, int canvasH) {
    return it.y * canvasH + it.fontSizePx * 0.8f;
}
float textItemMeasureWidth(const TextItem&, const std::string&) { return 0.f; }
FontFaceRef ftResolveFontFace(const std::string&, int, bool) { return FontFaceRef(); }
bool fontPathUsable(const std::string&, int, const std::string&, int, bool) { return false; }
bool ftHasBitmapStrikes(const std::string&, int) { return false; }

#endif

void bakeTextItems(std::vector<TextItem>& items, uint8_t* rgba, int W, int H,
                   const std::vector<int>* bgApplied, bool clear) {
    if (!rgba || W <= 0 || H <= 0) return;
    if (clear) memset(rgba, 0, (size_t)W * H * 4);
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
        if (textItemInkUnedited(it) && !bgHadIt) continue;   // (#2983-R8) 墨迹口径: 尾部空白不烘焙
        layoutTextItem(it, W, H);
        fitTextItemBox(it, W, H);   // (#3287) 框贴合文本(边框/命中精确框住)
        bakeTextItem(rgba, W, H, it);
        // (#2947红线) 排版结果是派生缓存: 烘焙后清空 lines — 否则量化签名含 LS,
        // 提取项被误判"已编辑"(序列化多出 LS → 插件写回整页重写, 破坏未编辑跳过)
        it.lines.clear();
    }
}

} // namespace fccedit


