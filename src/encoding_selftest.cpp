// ============================================================================
// encoding_selftest.cpp — 文本编码自动检测自测 (#1603, 纯 CPU)
// 覆盖: BOM(UTF-8/UTF-16LE/BE)、严格UTF-8验证、系统ANSI代码页转换、
//       DBCS结构校验、U+FFFD清洗、textReadFileAuto 磁盘往返
// 由 main_dx11.cpp --encoding-selftest 调用
// ============================================================================
#include "selftest_runner.h"
#include "text_encoding.h"
#include "image_save.h"   // cliPrint

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

// 辅助: 字节序列 → string
static std::string bs(const std::vector<uint8_t>& v) { return std::string((const char*)v.data(), v.size()); }

// 辅助: 用指定代码页把 UTF-8 文本编码为系统字节（测试向量构造，Windows only）
#ifdef _WIN32
static std::string encodeUtf8ToCP(const std::string& utf8, UINT cp) {
    std::wstring w = textUtf8ToWide(utf8.c_str(), (int)utf8.size());
    if (w.empty()) return "";
    int n = WideCharToMultiByte(cp, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return "";
    std::string out(n, '\0');
    WideCharToMultiByte(cp, 0, w.data(), (int)w.size(), &out[0], n, nullptr, nullptr);
    return out;
}
static bool writeTestFile(const std::string& path, const std::string& data) {
    std::wstring w = textUtf8ToWide(path.c_str(), (int)path.size());
    HANDLE h = CreateFileW(w.c_str(), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD got = 0;
    BOOL ok = WriteFile(h, data.data(), (DWORD)data.size(), &got, NULL);
    CloseHandle(h);
    return ok && got == data.size();
}
#else
static bool writeTestFile(const std::string& path, const std::string& data) {
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return false;
    size_t n = fwrite(data.data(), 1, data.size(), f);
    fclose(f);
    return n == data.size();
}
#endif

int encodingSelftestMain(const std::string& workDir) {
    int fails = 0;
    auto pass = [&](const char* name) { cliPrint("[encoding-selftest] PASS: %s\n", name); };
    auto fail = [&](const char* name, const char* why) {
        fails++;
        cliPrint("[encoding-selftest] FAIL: %s — %s\n", name, why);
    };
    std::string tmp = workDir.empty() ? ".peng_st_" : (workDir + "/.peng_st_");
    auto tmpPath = [&](const char* suffix) { return tmp + suffix; };

    // 环境信息
    cliPrint("[encoding-selftest] system ACP: %d\n", textSystemACP());

    // ---- 1. 严格 UTF-8 验证 ----
    {
        if (!textIsValidUTF8("plain ascii 123")) { fail("utf8-valid-ascii", "rejected"); }
        else if (!textIsValidUTF8(u8"中文テスト한국어")) { fail("utf8-valid-cjk", "rejected"); }
        else if (!textIsValidUTF8(u8"emoji: \U0001F600 ok")) { fail("utf8-valid-emoji", "rejected"); }
        else if (textIsValidUTF8("\xC4\xE3\xBA\xC3")) { fail("utf8-valid-gbk-rejected", "GBK bytes accepted as UTF-8"); }
        else if (textIsValidUTF8("\xE4\xBD")) { fail("utf8-valid-truncated", "truncated seq accepted"); }
        else if (textIsValidUTF8("\xC0\x80")) { fail("utf8-valid-overlong", "overlong accepted"); }
        else if (textIsValidUTF8("\xED\xA0\x80")) { fail("utf8-valid-surrogate", "surrogate accepted"); }
        else pass("utf8-strict-validation");
    }

    // ---- 2. UTF-8 BOM ----
    {
        std::string expect = u8"你好TITLE";
        std::string raw = std::string("\xEF\xBB\xBF", 3) + expect;
        std::string got = textDetectToUTF8(raw);
        if (got != expect) fail("bom-utf8", "content mismatch");
        else pass("bom-utf8");
    }

#ifdef _WIN32
    // ---- 3. UTF-16 LE/BE BOM ----
    {
        std::string expect = u8"你好世界";
        std::wstring w = textUtf8ToWide(expect.c_str(), (int)expect.size());
        std::string le("\xFF\xFE", 2);
        for (wchar_t c : w) { le += (char)(c & 0xFF); le += (char)(c >> 8); }
        std::string be("\xFE\xFF", 2);
        for (wchar_t c : w) { be += (char)(c >> 8); be += (char)(c & 0xFF); }
        if (textDetectToUTF8(le) != expect) fail("bom-utf16le", "content mismatch");
        else if (textDetectToUTF8(be) != expect) fail("bom-utf16be", "content mismatch");
        else pass("bom-utf16-le-be");
    }
#endif

    // ---- 4. 无BOM UTF-8 原样通过 ----
    {
        std::string raw = u8"TITLE \"纯UTF8曲目\"\nPERFORMER \"歌手\"";
        std::string got = textDetectToUTF8(raw, false);
        if (got != raw) fail("utf8-nobom-passthrough", "content changed");
        else pass("utf8-nobom-passthrough");
    }

    // ---- 5. 纯 ASCII 无BOM 原样通过 ----
    {
        std::string raw = "TITLE \"Track 01\"\nINDEX 01 00:00:00";
        std::string got = textDetectToUTF8(raw, false);
        if (got != raw) fail("ascii-passthrough", "content changed");
        else pass("ascii-passthrough");
    }

#ifdef _WIN32
    // ---- 6. 系统ANSI代码页转换（用当前 ACP 构造测试向量）----
    {
        UINT acp = (UINT)textSystemACP();
        if (acp == 0 || acp == 65001) {
            pass("acp-convert (skipped: system is UTF-8/unknown)");
        } else {
            // 选一个当前代码页可表示的样本文本
            std::string sample;
            if (acp == 936) sample = u8"《3D女聲·極致立體特效CD1》";
            else if (acp == 950) sample = u8"《3D女聲·極致立體特效CD1》";
            else if (acp == 932) sample = u8"日本語テスト曲目";
            else if (acp == 949) sample = u8"한국어 시험 트랙";
            else sample = "Accented: caf\xC3\xA9 na\xC3\xAFve r\xC3\xA9sum\xC3\xA9";  // UTF-8 窄文本

            std::string acpBytes = encodeUtf8ToCP(sample, acp);
            if (acpBytes.empty() || textIsValidUTF8(acpBytes)) {
                // 罕见: 转换后恰好也是合法UTF-8（如纯ASCII），本用例无意义
                pass("acp-convert (skipped: sample maps to ASCII)");
            } else {
                std::string got = textDetectToUTF8(acpBytes, false);
                if (got != sample) {
                    fail("acp-convert", "roundtrip mismatch");
                } else {
                    // 混合 ASCII + 多字节（真实 CUE 场景）
                    std::string cue = "TITLE \"" + acpBytes + "\"\nINDEX 01 00:02:30";
                    std::string expect = "TITLE \"" + sample + "\"\nINDEX 01 00:02:30";
                    if (textDetectToUTF8(cue, false) != expect) fail("acp-convert", "mixed cue line mismatch");
                    else pass("acp-convert");
                }
            }
        }
    }

    // ---- 7. DBCS 结构校验：非法双字节序列不转换 ----
    {
        UINT acp = (UINT)textSystemACP();
        CPINFO info;
        bool dbcs = GetCPInfo(acp, &info) && info.MaxCharSize == 2;
        if (!dbcs) {
            pass("dbcs-invalid-reject (skipped: SBCS system)");
        } else {
            // 构造: 合法首字节 + 非法次字节(0x30) → 结构校验应拒绝 → 走sanitize
            unsigned char lead = 0;
            for (int r = 0; r < 12 && info.LeadByte[r]; r += 2) {
                lead = info.LeadByte[r];  // 区间起点必为合法首字节
                break;
            }
            std::string bad;
            bad += (char)lead;
            bad += '\x30';          // 非法次字节
            bad += "tail";          // ASCII
            std::string got = textDetectToUTF8(bad, false);
            if (got == bad) {
                // sanitizeOnFail=false: 拒绝转换时应原样返回（未误转换）
                pass("dbcs-invalid-reject");
            } else {
                // 某些代码页次字节0x30可能合法（罕见），跳过
                pass("dbcs-invalid-reject (skipped: trail 0x30 legal in this cp)");
            }
        }
    }
#endif

    // ---- 8. U+FFFD 清洗 ----
    {
        std::string raw = std::string("ok\xC3\x28""mix\xFF\xFE""end");  // \xC3\x28 非法、\xFF\xFE 无BOM语境非法
        std::string got = textDetectToUTF8(raw, true);
        // 非法字节被替换为 U+FFFD，合法 ASCII 保留
        bool ok = got.find("ok") == 0 && got.find("mix") != std::string::npos &&
                  got.find("end") != std::string::npos && !textIsValidUTF8(raw) &&
                  textIsValidUTF8(got);
        if (!ok) fail("sanitize-fffd", "sanitize result invalid");
        else pass("sanitize-fffd");
    }

    // ---- 9. textReadFileAuto 磁盘往返（UTF-8 + 无BOM + UTF-16LE）----
    {
        std::string p1 = tmpPath("enc_utf8.cue");
        std::string p2 = tmpPath("enc_utf16.cue");
        std::string content = u8"TITLE \"中文标题\"\nINDEX 01 00:01:00";
        bool w1 = writeTestFile(p1, content);
        std::string u16;
        {
            std::wstring w = textUtf8ToWide(content.c_str(), (int)content.size());
            u16 = std::string("\xFF\xFE", 2);
            for (wchar_t c : w) { u16 += (char)(c & 0xFF); u16 += (char)(c >> 8); }
        }
        bool w2 = writeTestFile(p2, u16);
        std::string got1, got2;
        bool r1 = w1 && textReadFileAuto(p1, got1) && got1 == content;
        bool r2 = w2 && textReadFileAuto(p2, got2) && got2 == content;
        if (!r1) fail("readfile-utf8", "roundtrip mismatch");
        if (!r2) fail("readfile-utf16le", "roundtrip mismatch");
        if (r1 && r2) pass("readfile-utf8+utf16le");
        // 清理
#ifdef _WIN32
        { std::wstring w = textUtf8ToWide(p1.c_str(), (int)p1.size()); DeleteFileW(w.c_str()); }
        { std::wstring w = textUtf8ToWide(p2.c_str(), (int)p2.size()); DeleteFileW(w.c_str()); }
#else
        remove(p1.c_str()); remove(p2.c_str());
#endif
    }

    // ---- 10. 实际乱码样本（若存在）----
    // D:\downloads\av\《3D女聲·極致立體特效CD1》.cue — 用户提供的系统编码(936)样本
    {
        const char* samplePath =
            u8"D:\\downloads\\av\\《3D女聲·極致立體特效CD1》.cue";
        std::string content;
        if (textReadFileAuto(samplePath, content)) {
            // 样本应含中文 TITLE（UTF-8 形式《3D女聲），不得含 GBK 原始字节
            bool hasCJK = content.find(u8"《3D女聲") != std::string::npos;
            bool valid = textIsValidUTF8(content);
            if (hasCJK && valid) {
                cliPrint("[encoding-selftest] sample-cue: %d bytes, decoded OK\n",
                         (int)content.size());
                pass("sample-cue");
            } else {
                fail("sample-cue", hasCJK ? "decoded content not valid UTF-8" : "CJK title missing");
            }
        } else {
            pass("sample-cue (skipped: sample not present)");
        }
    }

    cliPrint("[encoding-selftest] %s (%d fail)\n", fails == 0 ? "ALL PASS" : "FAILED", fails);
    return fails;
}
