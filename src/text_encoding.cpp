// ============================================================================
// text_encoding.cpp — 文本文件编码自动检测与转换 (共享模块)
// ============================================================================
#include "crt_safe.h"
#include "text_encoding.h"
#include <cstdio>
#include <cstring>
#include <cstdint>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

// ── 系统ANSI代码页（进程内缓存；i18n: 936=简中GBK 950=繁中Big5
//    932=日文Shift-JIS 949=韩文EUC-KR 1252=西欧…）──
int textSystemACP() {
#ifdef _WIN32
    static int cached = GetACP();
    return cached;
#else
    return 0;  // 非 Windows: 无系统代码页概念，文本默认 UTF-8
#endif
}

// ── 严格 UTF-8 验证（拒绝 overlong / UTF-16 代理对 / > U+10FFFF）──
bool textIsValidUTF8(const std::string& s) {
    size_t i = 0, n = s.size();
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        if (c <= 0x7F) {
            i++;
        } else if ((c & 0xE0) == 0xC0) {
            // 2-byte: 110xxxxx 10xxxxxx
            if (i + 1 >= n) return false;
            unsigned char c2 = (unsigned char)s[i + 1];
            if ((c2 & 0xC0) != 0x80) return false;
            if (c <= 0xC1) return false;              // overlong (编码值<0x80)
            i += 2;
        } else if ((c & 0xF0) == 0xE0) {
            // 3-byte: 1110xxxx 10xxxxxx 10xxxxxx
            if (i + 2 >= n) return false;
            unsigned char c2 = (unsigned char)s[i + 1];
            unsigned char c3 = (unsigned char)s[i + 2];
            if ((c2 & 0xC0) != 0x80 || (c3 & 0xC0) != 0x80) return false;
            unsigned cp = ((c & 0x0F) << 12) | ((c2 & 0x3F) << 6) | (c3 & 0x3F);
            if (cp < 0x800) return false;             // overlong
            if (cp >= 0xD800 && cp <= 0xDFFF) return false; // UTF-16 代理区
            i += 3;
        } else if ((c & 0xF8) == 0xF0) {
            // 4-byte: 11110xxx 10xxxxxx 10xxxxxx 10xxxxxx
            if (i + 3 >= n) return false;
            unsigned char c2 = (unsigned char)s[i + 1];
            unsigned char c3 = (unsigned char)s[i + 2];
            unsigned char c4 = (unsigned char)s[i + 3];
            if ((c2 & 0xC0) != 0x80 || (c3 & 0xC0) != 0x80 || (c4 & 0xC0) != 0x80)
                return false;
            unsigned cp = ((c & 0x07) << 18) | ((c2 & 0x3F) << 12) |
                          ((c3 & 0x3F) << 6) | (c4 & 0x3F);
            if (cp < 0x10000) return false;           // overlong
            if (cp > 0x10FFFF) return false;
            i += 4;
        } else {
            return false;  // 孤立延续字节 0x80-0xBF 或非法首字节 0xF8+
        }
    }
    return true;
}

// ── U+FFFD 清洗：非法 UTF-8 字节逐个替换为 EF BF BD ──
std::string textSanitizeUTF8(const std::string& s) {
    if (textIsValidUTF8(s)) return s;
    std::string out;
    out.reserve(s.size() + 8);
    size_t i = 0, n = s.size();
    static const char REPL[] = "\xEF\xBF\xBD";
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        size_t need = 0;
        if (c <= 0x7F) {
            out.push_back((char)c); i++; continue;
        } else if ((c & 0xE0) == 0xC0) need = 2;
        else if ((c & 0xF0) == 0xE0) need = 3;
        else if ((c & 0xF8) == 0xF0) need = 4;
        if (need == 0) { out.append(REPL, 3); i++; continue; }  // 孤立延续/非法首字节
        // 校验整个多字节序列
        bool ok = (i + need <= n);
        unsigned cp = 0;
        if (ok) {
            switch (need) {
            case 2: {
                unsigned char c2 = (unsigned char)s[i + 1];
                if ((c2 & 0xC0) != 0x80 || c <= 0xC1) ok = false;
                else cp = ((c & 0x1F) << 6) | (c2 & 0x3F);
                break; }
            case 3: {
                unsigned char c2 = (unsigned char)s[i + 1];
                unsigned char c3 = (unsigned char)s[i + 2];
                if ((c2 & 0xC0) != 0x80 || (c3 & 0xC0) != 0x80) ok = false;
                else {
                    cp = ((c & 0x0F) << 12) | ((c2 & 0x3F) << 6) | (c3 & 0x3F);
                    if (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF)) ok = false;
                }
                break; }
            case 4: {
                unsigned char c2 = (unsigned char)s[i + 1];
                unsigned char c3 = (unsigned char)s[i + 2];
                unsigned char c4 = (unsigned char)s[i + 3];
                if ((c2 & 0xC0) != 0x80 || (c3 & 0xC0) != 0x80 || (c4 & 0xC0) != 0x80)
                    ok = false;
                else {
                    cp = ((c & 0x07) << 18) | ((c2 & 0x3F) << 12) |
                         ((c3 & 0x3F) << 6) | (c4 & 0x3F);
                    if (cp < 0x10000 || cp > 0x10FFFF) ok = false;
                }
                break; }
            }
        }
        if (ok) {
            out.append(s, i, need);
            i += need;
        } else {
            out.append(REPL, 3);  // 仅替换首字节，后续字节各自重判
            i++;
        }
    }
    return out;
}

#ifdef _WIN32

// ── UTF-8 → UTF-16 ──
std::wstring textUtf8ToWide(const char* utf8, int len) {
    if (!utf8 || (len < 0 && utf8[0] == '\0')) return L"";
    if (len < 0) len = (int)strlen(utf8);
    if (len == 0) return L"";
    int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8, len, nullptr, 0);
    if (wlen <= 0) return L"";
    std::wstring wstr(wlen, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8, len, &wstr[0], wlen);
    return wstr;
}

// ── UTF-16 → UTF-8 ──
std::string textWideToUtf8(const wchar_t* ws, size_t len) {
    if (!ws || len == 0) return "";
    int ulen = WideCharToMultiByte(CP_UTF8, 0, ws, (int)len,
                                   nullptr, 0, nullptr, nullptr);
    if (ulen <= 0) return "";
    std::string utf8(ulen, '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, (int)len, &utf8[0], ulen, nullptr, nullptr);
    return utf8;
}

// ── 指定代码页 → UTF-8（严格模式，失败返回空）──
static std::string codepageToUTF8(const std::string& s, UINT cp) {
    if (s.empty()) return s;
    int wlen = MultiByteToWideChar(cp, MB_ERR_INVALID_CHARS,
                                   s.data(), (int)s.size(), nullptr, 0);
    if (wlen <= 0) return "";
    std::wstring wstr(wlen, L'\0');
    MultiByteToWideChar(cp, MB_ERR_INVALID_CHARS,
                        s.data(), (int)s.size(), &wstr[0], wlen);
    return textWideToUtf8(wstr.data(), wstr.size());
}

// ── DBCS 代码页结构校验：首字节落在 lead-byte 范围且次字节合法 ──
// 对 CJK 双字节代码页(932/936/949/950)避免把任意二进制当文本转换；
// SBCS 代码页(1252等)所有字节均合法，直接交给 MultiByteToWideChar 严格模式。
static bool isValidDBCS(const std::string& s, UINT cp) {
    CPINFO info;
    if (!GetCPInfo(cp, &info)) return false;
    bool isDBCS = info.MaxCharSize == 2;
    if (!isDBCS) return true;  // 单字节代码页：结构上恒合法
    size_t i = 0, n = s.size();
    bool hasMulti = false;
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        bool isLead = false;
        for (int r = 0; r < 12 && info.LeadByte[r]; r += 2) {
            if (c >= info.LeadByte[r] && c <= info.LeadByte[r + 1]) { isLead = true; break; }
        }
        if (isLead) {
            if (i + 1 >= n) return false;  // 尾部悬空首字节
            unsigned char t = (unsigned char)s[i + 1];
            // 次字节合法范围：0x40-0xFE（各CJK页公共约束，0x7F除外）
            if (t < 0x40 || t > 0xFE || t == 0x7F) return false;
            i += 2;
            hasMulti = true;
        } else {
            i++;  // ASCII/单字节区
        }
    }
    return hasMulti;  // 全 ASCII 时无需转换（上层 UTF-8 检查已处理）
}

#endif // _WIN32

// ── 仅系统 ANSI 代码页转换（供 ID3 encoding=0 等先于 Latin-1 尝试）──
std::string textTryACP(const std::string& raw) {
    if (raw.empty()) return raw;
#ifdef _WIN32
    UINT acp = (UINT)textSystemACP();
    if (acp == 0 || acp == 65001) return "";      // UTF-8 系统无需转换
    if (!isValidDBCS(raw, acp)) return "";        // DBCS 结构校验（SBCS 恒过）
    return codepageToUTF8(raw, acp);              // 严格转换，失败返回空
#else
    return "";
#endif
}

// ── 自动检测编码并转换为 UTF-8 ──
std::string textDetectToUTF8(const std::string& raw, bool sanitizeOnFail) {
    if (raw.empty()) return raw;

    // 1. UTF-8 BOM
    if (raw.size() >= 3 &&
        (unsigned char)raw[0] == 0xEF &&
        (unsigned char)raw[1] == 0xBB &&
        (unsigned char)raw[2] == 0xBF) {
        return raw.substr(3);
    }

#ifdef _WIN32
    // 2. UTF-16 LE BOM
    if (raw.size() >= 2 &&
        (unsigned char)raw[0] == 0xFF && (unsigned char)raw[1] == 0xFE) {
        const wchar_t* ws = (const wchar_t*)(raw.data() + 2);
        size_t wlen = (raw.size() - 2) / sizeof(wchar_t);
        return textWideToUtf8(ws, wlen);
    }
    // 3. UTF-16 BE BOM
    if (raw.size() >= 2 &&
        (unsigned char)raw[0] == 0xFE && (unsigned char)raw[1] == 0xFF) {
        size_t wlen = (raw.size() - 2) / 2;
        std::wstring swapped;
        swapped.reserve(wlen);
        for (size_t i = 2; i + 1 < raw.size(); i += 2)
            swapped.push_back((wchar_t)(((unsigned char)raw[i] << 8) | (unsigned char)raw[i + 1]));
        return textWideToUtf8(swapped.data(), swapped.size());
    }
#endif

    // 4. 严格 UTF-8 验证
    if (textIsValidUTF8(raw)) return raw;

#ifdef _WIN32
    // 5. 系统ANSI代码页（GetACP，i18n）
    {
        UINT acp = (UINT)textSystemACP();
        if (acp > 0 && acp != 65001) {  // 65001=UTF-8 已在步骤4排除
            if (isValidDBCS(raw, acp)) {
                std::string conv = codepageToUTF8(raw, acp);
                if (!conv.empty()) return conv;
            }
        }
    }
#else
    (void)0;
#endif

    // 6. 全部失败：清洗或原样返回
    return sanitizeOnFail ? textSanitizeUTF8(raw) : raw;
}

// ── 读文本文件（宽字符路径 + 编码自动检测）──
bool textReadFileAuto(const std::string& path, std::string& content) {
    if (path.empty()) return false;
#ifdef _WIN32
    std::wstring wpath = textUtf8ToWide(path.c_str(), (int)path.size());
    HANDLE h = CreateFileW(wpath.c_str(), GENERIC_READ, FILE_SHARE_READ, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > (LONGLONG)64 * 1024 * 1024) {
        CloseHandle(h);
        return false;
    }
    std::string raw((size_t)sz.QuadPart, '\0');
    DWORD got = 0;
    BOOL ok = ReadFile(h, raw.data(), (DWORD)raw.size(), &got, NULL);
    CloseHandle(h);
    if (!ok) return false;
    raw.resize(got);
    content = textDetectToUTF8(raw);
    return true;
#else
    FILE* f = fcc::fileOpen(path.c_str(), "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return false; }
    std::string raw((size_t)sz, '\0');
    size_t got = fread(&raw[0], 1, raw.size(), f);
    fclose(f);
    raw.resize(got);
    content = textDetectToUTF8(raw);
    return true;
#endif
}
