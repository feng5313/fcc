// =====================================================================================
// crash_tests.cpp — P6 崩溃收集与奖励单测（独立 main，不引 gtest；不接入 CMake 主目标）
// =====================================================================================
// 覆盖（docs/pay.md §7）：
//   1. MAP 符号化：真实格式 fixture → (rva,name) 表 + 最近符号查找；
//      容错：垃圾行/无 Publics 头/无 preferred load address/空文本
//   2. 报告文本生成快照：ReportInput → 确定性文本（同输入逐字节一致）
//   3. 指纹稳定性：同栈两次一致；异栈不同；空栈有定义值
//   4. DPAPI 加解密往返；损坏 blob 拒绝（不崩）
//   5. issue 201 响应 JSON 解析（html_url）；401/422 非 201 由状态机分支覆盖
//   6. mock http 注入提交流：201→接受→OK；pay 钩子拒绝→DUP；
//      401/422/传输失败→FAILED；file_raw 脱敏（不勾选剔除/勾选保留）；
//      title=[crash] ver code；pending.flag 清理
//   7. 加星检测：204→钩子(true)/STARRED；404→钩子(false)/NOT_STARRED；
//      500→FAILED 且钩子不调用；无 token→NEED_TOKEN
//   8. 实例归属：pending.flag exe= 行匹配当前 exe 目录才加载；不匹配跳过且
//      保留标记；无归属行（v1）兼容加载
//
// 编译运行：见 tests/crash/README.md（cl 命令行，产物 build_pay_tests/）。
// 工作目录全部位于 build_pay_tests\crash_work\（build_* 已 gitignore），
// 绝不触碰真实 %LOCALAPPDATA%\fcc 与网络。
// =====================================================================================
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define _WIN32_WINNT 0x0A00
#include <windows.h>

#include <cstdint>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "../../src/crash_report.h"
#include "../../src/fcc_version.h"

const char g_fcc_version[] = "9.9.9-crtests";
const char g_fcc_build_type[] = "Test";

// log.cpp 桩（测试不编 log.cpp；核心路径 LOGI/LOGW 静默）
void setDebugEnabled(bool, const std::string &) {}
bool logDebugEnabled() { return false; }
std::string getLogDir() { return {}; }
void dbgPrint(const char *, ...) {}
void dbgPrintLevel(int, const char *, ...) {}

// ---------------------------------------------------------------- 微型断言框架
static int g_pass = 0, g_fail = 0;
static void chk(bool ok, const char *expr, int line) {
    if (ok) { g_pass++; return; }
    g_fail++;
    printf("  [FAIL] line %d: %s\n", line, expr);
}
#define CHECK(cond) chk((cond) ? true : false, #cond, __LINE__)
#define CHECK_EQ_ULL(a, b) do { \
    unsigned long long _va = (unsigned long long)(a), _vb = (unsigned long long)(b); \
    chk(_va == _vb, #a " == " #b, __LINE__); \
    if (_va != _vb) printf("        got=%llu want=%llu\n", _va, _vb); \
} while (0)

static void banner(const char *name) { printf("[%s]\n", name); }

// ---------------------------------------------------------------- 测试工作目录
static std::filesystem::path g_work;   // build_pay_tests\crash_work
static std::filesystem::path g_crashDir;
static std::filesystem::path g_exeDir;

static void writeFileStr(const std::filesystem::path &p, const std::string &data) {
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << data;
}

static bool readFileStr(const std::filesystem::path &p, std::string &out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return true;
}

// ---------------------------------------------------------------- 注入：http / pay 钩子
static int g_httpStatus = 0;          // 注入响应状态码
static std::string g_httpBody;        // 注入响应体
static bool g_httpTransportFail = false;
static std::string g_httpLastUrl;     // 捕获请求 URL（断言 Authorization 之外的
                                      // URL 拼装正确性；header 注入层不可见）
static const char *injectHttp(const char *url, int &statusOut) {
    g_httpLastUrl = url ? url : "";
    if (g_httpTransportFail) return nullptr;
    statusOut = g_httpStatus;
    return g_httpBody.c_str();
}

static int g_issueCalls = 0;
static std::string g_issueLastUrl;
static uint8_t g_issueLastFp[16];
static bool g_issueAccept = true;
static bool injectIssuePay(const char *url, const uint8_t fp[16]) {
    g_issueCalls++;
    g_issueLastUrl = url ? url : "";
    memcpy(g_issueLastFp, fp, 16);
    return g_issueAccept;
}

static int g_starCalls = 0;
static bool g_starLastArg = false;
static void injectStarPay(bool starred) {
    g_starCalls++;
    g_starLastArg = starred;
}

// 标准测试开局：注入目录 + http + 钩子 + 清空状态
static void setupCommon() {
    crashrep::resetForTest();
    crashrep::setDirsForTest(g_crashDir.string().c_str(),
                             g_exeDir.string().c_str(), "fcc.exe");
    crashrep::setHttpForTest(injectHttp);
    crashrep::setPayHooksForTest(injectIssuePay, injectStarPay);
    g_httpStatus = 0;
    g_httpBody.clear();
    g_httpTransportFail = false;
    g_httpLastUrl.clear();
    g_issueCalls = 0;
    g_issueLastUrl.clear();
    memset(g_issueLastFp, 0, 16);
    g_issueAccept = true;
    g_starCalls = 0;
    g_starLastArg = false;
    std::error_code ec;
    std::filesystem::remove_all(g_crashDir, ec);
    // 隔离: 清上一用例注入 exe 目录的 fcc.map（"无 map" 用例依赖其缺席）
    std::filesystem::remove(g_exeDir / "fcc.map", ec);
}

// 制造一份「待提交报告 + 标记」（模拟 filter 落盘产物）。
// 栈行与 buildReportText 真实对齐格式一致：帧<10 双空格 / >=10 单空格。
// （2026-09-17 事故：fixture 曾手写单空格，掩盖 parseReportText 只认
//  单空格帧号导致生产报告帧 0-9 全部漏解析、崩溃报告永不弹窗。）
static const char *kSampleReport =
    "=== fcc crash report ===\n"
    "time: 2026-09-14 01:23:45\n"
    "version: 1.2.13\n"
    "build: Release\n"
    "os: Windows 10.0 build 26100\n"
    "exc_code: c0000094\n"
    "exc_addr: 00007ff6a81b2340\n"
    "exc_module: fcc.exe+0009a1b0\n"
    "thread: 8124\n"
    "mem_phys_mb: 16384/32768\n"
    "mem_virt_mb: 8192/134217727\n"
    "file_hash: 3f2a9c0d1b8e7f45\n"
    "file_raw: IMG_20260801.jpg\n"
    "stack:\n"
    "  0: fcc.exe+0009a1b0\n"
    "  1: fcc.exe+0009c2f8\n"
    "  2: ntdll.dll+001a2b3c\n"
    " 10: fcc.exe+0000200a\n"
    "=== end ===\n";

static void seedPending(const char *reportName = "20260914_012345_C0000094.txt") {
    writeFileStr(g_crashDir / reportName, kSampleReport);
    writeFileStr(g_crashDir / "pending.flag", std::string(reportName) + "\n");
}

// v2 标记：首行报告名 + exe= 归属行（崩溃实例 exe 目录）
static void seedPendingV2(const char *exeDir,
                          const char *reportName = "20260914_012345_C0000094.txt") {
    writeFileStr(g_crashDir / reportName, kSampleReport);
    writeFileStr(g_crashDir / "pending.flag",
                 std::string(reportName) + "\nexe=" + exeDir + "\n");
}

// MSVC /MAP x64 真实格式 fixture（节选；Preferred load address 0x140000000；
// Rva+Base 列为 16 位十六进制 VA；含 $ 编译器标签行 — 应被过滤）
static const char *kMapFixture =
    " fcc.exe\n"
    "\n"
    " Timestamp is 66e4a1b2 (Sat Sep 14 01:00:00 2026)\n"
    "\n"
    " Preferred load address is 0000000140000000\n"
    "\n"
    " Load address is   0000000140000000\n"
    "\n"
    " Section 1: (virtual address 00001000 - 000a1000)\n"
    " .text\n"
    "\n"
    " Address         Publics by Value           Rva+Base            Lib:Object\n"
    "\n"
    " 0001:00000100       _main                       0000000140001100 f   main.obj\n"
    " 0001:00000200       ?renderFrame@@YAXXZ         0000000140001200 f   renderer.obj\n"
    " garbage line without proper columns\n"
    " 0001:00000280       $LN12                       0000000140001280 f   renderer.obj\n"
    " 0001:000004a0       ?loadImage@@YAXXZ          00000001400014a0 f   image.obj\n"
    " 0001:0000a1b0      ?crashPoint@@YAXXZ         000000014000b1b0 f   test.obj\n"
    " 0002:00000100       ??_C@_0FI@abc@hello?$AA@   00000001400d1100     strings.obj\n"
    "\n"
    " Static symbols\n"
    "\n"
    " 0001:00000300       ?staticHelper@@YAXXZ       0000000140001300 f   renderer.obj\n";

// 归档 map fixture（#2198）：与 kMapFixture 关键 RVA 同布局但符号名不同
// （0xb1b0 处 archivedPoint vs crashPoint）→ 归档命中用例借此证明符号化
// 来源是 crash\maps\<hash>.map 归档而非当前 fcc.map
static const char *kMapFixture2 =
    " fcc.exe\n"
    "\n"
    " Timestamp is 66e4a1b9 (Sat Sep 14 01:00:07 2026)\n"
    "\n"
    " Preferred load address is 0000000140000000\n"
    "\n"
    " Section 1: (virtual address 00001000 - 000a1000)\n"
    " .text\n"
    "\n"
    " Address         Publics by Value           Rva+Base            Lib:Object\n"
    "\n"
    " 0001:00000100       _main                       0000000140001100 f   main.obj\n"
    " 0001:0000a1b0      ?archivedPoint@@YAXXZ      000000014000b1b0 f   test.obj\n";

// =====================================================================================
// T1 MAP 符号化
// =====================================================================================
static void testMapSymbolize() {
    banner("map symbolize: parse + nearest lookup + tolerance");

    std::vector<crashrep::MapSym> syms;
    CHECK(crashrep::parseMapSymbols(kMapFixture, syms));
    // 6 个合法行（垃圾行被跳过；含 Static symbols 段；$LN12 标签被过滤）
    CHECK_EQ_ULL(syms.size(), 6u);
    for (const auto &s : syms) CHECK(s.name.empty() || s.name[0] != '$');
    // 排序后首 = _main @ rva 0x1000（00001100-140000000=0x1100? 不对：
    // 0x1100 = 4352；验证：va 0x140001100 - pref 0x140000000 = 0x1100）
    CHECK_EQ_ULL(syms[0].rva, 0x1100u);
    CHECK(syms[0].name == "_main");
    CHECK_EQ_ULL(syms[1].rva, 0x1200u);
    CHECK(syms[1].name == "?renderFrame@@YAXXZ");
    CHECK_EQ_ULL(syms[2].rva, 0x1300u);   // Static symbols 段
    CHECK_EQ_ULL(syms[3].rva, 0x14a0u);
    CHECK_EQ_ULL(syms[4].rva, 0xb1b0u);
    CHECK_EQ_ULL(syms[5].rva, 0xd1100u);

    // 最近 ≤ 查找：命中 / 区间内 / 低于首符号 / 超出末符号
    std::string out;
    CHECK(crashrep::lookupSymbol(syms, 0x1100, out));
    CHECK(out == "_main+0x0");
    CHECK(crashrep::lookupSymbol(syms, 0x11ff, out));
    CHECK(out == "_main+0xff");
    CHECK(crashrep::lookupSymbol(syms, 0xb1b5, out));
    CHECK(out == "?crashPoint@@YAXXZ+0x5");
    CHECK(crashrep::lookupSymbol(syms, 0xffffffffffff, out));
    CHECK(out.rfind("?crashPoint@@YAXXZ", 0) == 0 || out.rfind("??_C@_0FI", 0) == 0);
    CHECK(!crashrep::lookupSymbol(syms, 0x10ff, out));   // 低于首符号 rva
    CHECK(!crashrep::lookupSymbol(syms, 0x1000, out));   // PE 头区（<0x1100）

    // 容错三态
    std::vector<crashrep::MapSym> bad;
    CHECK(!crashrep::parseMapSymbols("", bad));                       // 空文本
    CHECK(!crashrep::parseMapSymbols("no header\nno symbols", bad));  // 无 Publics
    CHECK(!crashrep::parseMapSymbols(
        "Preferred load address is 0000000140000000\n"
        " Address         Publics by Value           Rva+Base            Lib:Object\n"
        " nothing valid here\n", bad));                                // 头有但无符号行
    // 无 preferred load address 头 → 拒绝（无法换算 rva）
    CHECK(!crashrep::parseMapSymbols(
        " Address         Publics by Value           Rva+Base            Lib:Object\n"
        " 0001:00000100       _main    00001100 f   main.obj\n", bad));
}

// =====================================================================================
// T2 报告文本生成快照
// =====================================================================================
static void testReportTextSnapshot() {
    banner("report text: deterministic snapshot");

    crashrep::StackFrameInput frames[3];
    frames[0].addr = 0x7ff6a81b2340ull; frames[0].rva = 0x9a1b0; frames[0].mod = "fcc.exe";
    frames[1].addr = 0x7ff6a81c32f8ull; frames[1].rva = 0x9c2f8; frames[1].mod = "fcc.exe";
    frames[2].addr = 0x7ffa12345678ull; frames[2].rva = 0x1a2b3c; frames[2].mod = "ntdll.dll";

    crashrep::ReportInput ri;
    ri.timeStr = "2026-09-14 01:23:45";
    ri.version = "1.2.13";
    ri.buildType = "Release";
    ri.osVer = "Windows 10.0 build 26100";
    ri.excCode = 0xC0000094u;
    ri.excAddr = 0x7ff6a81b2340ull;
    ri.excModule = "fcc.exe";
    ri.excRva = 0x9a1b0;
    ri.threadId = 8124;
    ri.physAvailMb = 16384;
    ri.physTotalMb = 32768;
    ri.virtAvailMb = 8192;
    ri.virtTotalMb = 134217727;
    ri.fileHash16 = "3f2a9c0d1b8e7f45";
    ri.fileRaw = "IMG_20260801.jpg";
    ri.mapHash = "0123456789abcdef";   // exe 旁 map.hash 指纹
    ri.frames = frames;
    ri.frameCount = 3;

    char buf[8192];
    size_t n = crashrep::buildReportText(buf, sizeof(buf), ri);
    CHECK(n > 0 && n < sizeof(buf));

    const char *want =
        "=== fcc crash report ===\n"
        "time: 2026-09-14 01:23:45\n"
        "version: 1.2.13\n"
        "build: Release\n"
        "os: Windows 10.0 build 26100\n"
        "exc_code: c0000094\n"
        "exc_addr: 00007ff6a81b2340\n"
        "exc_module: fcc.exe+0009a1b0\n"
        "thread: 8124\n"
        "mem_phys_mb: 16384/32768\n"
        "mem_virt_mb: 8192/134217727\n"
        "file_hash: 3f2a9c0d1b8e7f45\n"
        "file_raw: IMG_20260801.jpg\n"
        "map_hash: 0123456789abcdef\n"
        "stack:\n"
        "  0: fcc.exe+0009a1b0\n"
        "  1: fcc.exe+0009c2f8\n"
        "  2: ntdll.dll+001a2b3c\n"
        "=== end ===\n";
    CHECK(strcmp(buf, want) == 0);
    if (strcmp(buf, want) != 0)
        printf("        got:\n%s", buf);

    // 边界：未知模块（excModule=""）→ (unknown)；空文件名；帧>10 的两位序号
    crashrep::StackFrameInput many[12];
    for (int i = 0; i < 12; i++) {
        many[i].addr = 0x1000 + i;
        many[i].rva = 0x2000 + i;
        many[i].mod = (i == 11) ? nullptr : "fcc.exe";
    }
    ri.frames = many;
    ri.frameCount = 12;
    ri.excModule = "";
    ri.fileHash16 = "";
    ri.fileRaw = "";
    ri.mapHash = "";   // 无 map.hash → 空 map_hash 行
    n = crashrep::buildReportText(buf, sizeof(buf), ri);
    CHECK(strstr(buf, "exc_module: (unknown)\n") != nullptr);
    CHECK(strstr(buf, "file_hash: \n") != nullptr);
    CHECK(strstr(buf, "map_hash: \n") != nullptr);
    CHECK(strstr(buf, " 11: 000000000000100b\n") != nullptr);  // 空 mod → 绝对地址
    CHECK(strstr(buf, " 10: fcc.exe+0000200a\n") != nullptr);

    // 截断安全：极小缓冲不越界
    char tiny[16];
    n = crashrep::buildReportText(tiny, sizeof(tiny), ri);
    CHECK(n <= sizeof(tiny) - 1);
    CHECK(tiny[sizeof(tiny) - 1] == 0);
}

// =====================================================================================
// T3 指纹稳定性
// =====================================================================================
static void testFingerprintStability() {
    banner("fingerprint: stable for same stack, differs across stacks");

    std::string s1 = "fcc.exe+0009a1b0\nfcc.exe+0009c2f8\nntdll.dll+001a2b3c\n";
    std::string s1b = "fcc.exe+0009a1b0\nfcc.exe+0009c2f8\nntdll.dll+001a2b3c\n";
    std::string s2 = "fcc.exe+0009a1b0\nfcc.exe+0009c2f9\nntdll.dll+001a2b3c\n";
    std::string empty;

    uint8_t f1[16], f1b[16], f2[16], fe[16];
    crashrep::stackFingerprint(s1, f1);
    crashrep::stackFingerprint(s1b, f1b);
    crashrep::stackFingerprint(s2, f2);
    crashrep::stackFingerprint(empty, fe);
    CHECK(memcmp(f1, f1b, 16) == 0);   // 同栈两次一致
    CHECK(memcmp(f1, f2, 16) != 0);    // 一帧之差即不同
    uint8_t z[16] = {};
    CHECK(memcmp(fe, z, 16) != 0);     // 空栈也有定义值（SHA256("") 前 16B）

    // 与自含 SHA-256 一致性：fp = sha256(stack)[0..16)
    uint8_t d[32];
    crashrep::sha256(s1.data(), s1.size(), d);
    CHECK(memcmp(f1, d, 16) == 0);

    // SHA-256 KAT（FIPS 180-4 "abc"）
    crashrep::sha256("abc", 3, d);
    static const char *kAbcHex =
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
    char hex[65];
    for (int i = 0; i < 32; i++) sprintf(hex + i * 2, "%02x", d[i]);
    CHECK(strcmp(hex, kAbcHex) == 0);
}

// =====================================================================================
// T4 DPAPI 加解密往返
// =====================================================================================
static void testDpapiRoundtrip() {
    banner("dpapi: protect/unprotect roundtrip + corrupt reject");

    std::string pat = "ghp_0123456789abcdefABCDEF0123456789abcdefAB";
    std::string blob, back;
    CHECK(crashrep::protectToken(pat, blob));
    CHECK(!blob.empty());
    CHECK(blob.find(pat) == std::string::npos);   // 密文不含明文
    CHECK(crashrep::unprotectToken(blob, back));
    CHECK(back == pat);

    // 空 token
    CHECK(crashrep::protectToken("", blob));
    CHECK(crashrep::unprotectToken(blob, back));
    CHECK(back.empty());

    // 损坏 blob → 拒绝（不崩）
    std::string corrupt = blob;
    if (corrupt.size() > 10) corrupt[corrupt.size() / 2] ^= 0xff;
    CHECK(!crashrep::unprotectToken(corrupt, back));
    CHECK(!crashrep::unprotectToken("garbage", back));
    CHECK(!crashrep::unprotectToken(std::string(), back));
}

// =====================================================================================
// T5 issue 响应 JSON 解析
// =====================================================================================
static void testParseIssueUrl() {
    banner("parse issue url: 201 body variants");

    std::string url;
    CHECK(crashrep::parseIssueUrl(
        "{\"id\":1,\"html_url\":\"https://github.com/feng5313/fcc/issues/42\","
        "\"title\":\"[crash] 1.2.13 c0000094\"}", url));
    CHECK(url == "https://github.com/feng5313/fcc/issues/42");

    CHECK(crashrep::parseIssueUrl("{\"html_url\":\"x\"}", url));
    CHECK(!crashrep::parseIssueUrl("{\"html_url\":\"\"}", url));       // 空 url
    CHECK(!crashrep::parseIssueUrl("{\"no_url\":1}", url));            // 缺键
    CHECK(!crashrep::parseIssueUrl("{\"html_url\":123}", url));        // 非字符串
    CHECK(!crashrep::parseIssueUrl("not json", url));                  // 非 JSON
    // 401/422 形态 body（message 文档）也无 html_url → false
    CHECK(!crashrep::parseIssueUrl(
        "{\"message\":\"Bad credentials\",\"documentation_url\":\"https://docs.github.com\"}", url));
}

// =====================================================================================
// T6 mock 提交流程（http 注入 + pay 钩子）
// =====================================================================================
static void testSubmitFlow() {
    banner("submit flow: 201/dup/401/422/transport + privacy redaction");

    // --- 201 → 接受 → OK；fp 已传给 pay 钩子；pending.flag 已清 ---
    setupCommon();
    seedPending();
    SetEnvironmentVariableA("FCC_CRASH_MOCK_ISSUE", "0");   // 确保走注入 http
    crashrep::saveTokenForTest("ghp_testToken_0123456789abcdef");
    CHECK(crashrep::tokenFileExistsForTest());

    g_httpStatus = 201;
    g_httpBody = "{\"html_url\":\"https://github.com/feng5313/fcc/issues/100\"}";
    crashrep::startupCoreForTest();
    CHECK(crashrep::pendingLoadedForTest());

    crashrep::runSubmitForTest(false, "happens on close");
    CHECK(strcmp(crashrep::submitStateStrForTest(), "OK") == 0);
    CHECK(g_issueCalls == 1);
    CHECK(g_issueLastUrl == "https://github.com/feng5313/fcc/issues/100");

    // fp = sha256(原始栈 mod+rva 文本)[0..16)（帧集与 kSampleReport 一致）
    std::string stackText =
        "fcc.exe+0009a1b0\nfcc.exe+0009c2f8\nntdll.dll+001a2b3c\n"
        "fcc.exe+0000200a\n";
    uint8_t want[16];
    crashrep::stackFingerprint(stackText, want);
    CHECK(memcmp(g_issueLastFp, want, 16) == 0);

    // 提交体：脱敏（file_raw 仅留扩展名，6d449fd9 默认脱敏为扩展名）+
    // 用户补充 + 无 token 泄漏
    std::string body = crashrep::lastBodyForTest();
    CHECK(body.find("file_raw: (.jpg)") != std::string::npos);
    CHECK(body.find("IMG_20260801") == std::string::npos);
    CHECK(body.find("file_hash: 3f2a9c0d1b8e7f45") != std::string::npos);
    CHECK(body.find("happens on close") != std::string::npos);
    CHECK(body.find("ghp_testToken") == std::string::npos);
    // 标题
    CHECK(strcmp(crashrep::lastTitleForTest(), "[crash] 9.9.9-crtests c0000094") == 0);
    // pending.flag 清理 + 提交后不再 pending
    CHECK(!std::filesystem::exists(g_crashDir / "pending.flag"));
    CHECK(!crashrep::pendingLoadedForTest());

    // --- 勾选 attach raw → 提交体含 file_raw 行 ---
    setupCommon();
    seedPending();
    crashrep::saveTokenForTest("ghp_testToken_0123456789abcdef");
    g_httpStatus = 201;
    g_httpBody = "{\"html_url\":\"https://github.com/feng5313/fcc/issues/101\"}";
    crashrep::startupCoreForTest();
    crashrep::runSubmitForTest(true, "");
    CHECK(strcmp(crashrep::submitStateStrForTest(), "OK") == 0);
    body = crashrep::lastBodyForTest();
    CHECK(body.find("file_raw: IMG_20260801.jpg") != std::string::npos);
    CHECK(body.find("(none)") != std::string::npos);   // 空补充说明占位

    // --- pay 钩子拒绝（重复指纹）→ DUP ---
    setupCommon();
    seedPending();
    crashrep::saveTokenForTest("ghp_testToken_0123456789abcdef");
    g_issueAccept = false;
    g_httpStatus = 201;
    g_httpBody = "{\"html_url\":\"https://github.com/feng5313/fcc/issues/102\"}";
    crashrep::startupCoreForTest();
    crashrep::runSubmitForTest(false, nullptr);
    CHECK(strcmp(crashrep::submitStateStrForTest(), "DUP") == 0);
    CHECK(g_issueCalls == 1);

    // --- 401（token 无效）→ FAILED；URL 已打到 api.github.com ---
    setupCommon();
    seedPending();
    crashrep::saveTokenForTest("ghp_invalidToken_0000000000");
    g_httpStatus = 401;
    g_httpBody = "{\"message\":\"Bad credentials\"}";
    crashrep::startupCoreForTest();
    crashrep::runSubmitForTest(false, nullptr);
    CHECK(strcmp(crashrep::submitStateStrForTest(), "FAILED") == 0);
    CHECK(g_issueCalls == 0);   // 未到 pay 核账
    CHECK(g_httpLastUrl == "https://api.github.com/repos/feng5313/fcc/issues");
    CHECK(std::filesystem::exists(g_crashDir / "pending.flag"));  // 保留可重试

    // --- 422（校验失败/重复 issue）→ FAILED ---
    setupCommon();
    seedPending();
    crashrep::saveTokenForTest("ghp_testToken_0123456789abcdef");
    g_httpStatus = 422;
    g_httpBody = "{\"message\":\"Validation Failed\"}";
    crashrep::startupCoreForTest();
    crashrep::runSubmitForTest(false, nullptr);
    CHECK(strcmp(crashrep::submitStateStrForTest(), "FAILED") == 0);

    // --- 传输层失败 → FAILED（静默可重试）---
    setupCommon();
    seedPending();
    crashrep::saveTokenForTest("ghp_testToken_0123456789abcdef");
    g_httpTransportFail = true;
    crashrep::startupCoreForTest();
    crashrep::runSubmitForTest(false, nullptr);
    CHECK(strcmp(crashrep::submitStateStrForTest(), "FAILED") == 0);

    // --- 无 token → FAILED（不发起网络）---
    setupCommon();
    seedPending();
    crashrep::startupCoreForTest();
    g_httpStatus = 201;
    g_httpBody = "{\"html_url\":\"https://github.com/feng5313/fcc/issues/103\"}";
    crashrep::runSubmitForTest(false, nullptr);
    CHECK(strcmp(crashrep::submitStateStrForTest(), "FAILED") == 0);
    CHECK(g_httpLastUrl.empty());   // 未发请求
    CHECK(g_issueCalls == 0);

    // --- 201 响应缺 html_url → FAILED ---
    setupCommon();
    seedPending();
    crashrep::saveTokenForTest("ghp_testToken_0123456789abcdef");
    g_httpStatus = 201;
    g_httpBody = "{\"id\":1}";
    crashrep::startupCoreForTest();
    crashrep::runSubmitForTest(false, nullptr);
    CHECK(strcmp(crashrep::submitStateStrForTest(), "FAILED") == 0);

    // --- pending.flag 指向不存在的报告 / 名字含路径穿越 → 忽略 ---
    setupCommon();
    writeFileStr(g_crashDir / "pending.flag", "..\\..\\evil.txt\n");
    crashrep::startupCoreForTest();
    CHECK(!crashrep::pendingLoadedForTest());
    setupCommon();
    writeFileStr(g_crashDir / "pending.flag", "nonexistent_report.txt\n");
    crashrep::startupCoreForTest();
    CHECK(!crashrep::pendingLoadedForTest());
    // 垃圾报告（缺 exc_code/stack）→ 忽略
    setupCommon();
    writeFileStr(g_crashDir / "20260914_010000_C0000005.txt", "garbage content\n");
    writeFileStr(g_crashDir / "pending.flag", "20260914_010000_C0000005.txt\n");
    crashrep::startupCoreForTest();
    CHECK(!crashrep::pendingLoadedForTest());

    // --- dismiss：清标记不清报告文件 ---
    setupCommon();
    seedPending();
    crashrep::startupCoreForTest();
    CHECK(crashrep::pendingLoadedForTest());
    crashrep::dismissPendingForTest();
    CHECK(!crashrep::pendingLoadedForTest());
    CHECK(std::filesystem::exists(
        g_crashDir / "20260914_012345_C0000094.txt"));
    CHECK(!std::filesystem::exists(g_crashDir / "pending.flag"));
}

// =====================================================================================
// T7 报告保留策略（最近 N 份）
// =====================================================================================
static void testPruneOldReports() {
    banner("retention: keep newest 10 reports");

    setupCommon();
    for (int i = 0; i < 14; i++) {
        char name[64];
        sprintf(name, "202601%02d_000000_C0000094.txt", i + 1);
        writeFileStr(g_crashDir / name, "x");
    }
    crashrep::startupCoreForTest();   // 无 pending.flag → 仅触发 prune
    int left = 0;
    for (int i = 0; i < 14; i++) {
        char name[64];
        sprintf(name, "202601%02d_000000_C0000094.txt", i + 1);
        if (std::filesystem::exists(g_crashDir / name)) left++;
    }
    CHECK_EQ_ULL(left, 10);
    // 最旧的 4 个被删、最新的 10 个保留
    CHECK(!std::filesystem::exists(g_crashDir / "20260101_000000_C0000094.txt"));
    CHECK(!std::filesystem::exists(g_crashDir / "20260104_000000_C0000094.txt"));
    CHECK(std::filesystem::exists(g_crashDir / "20260105_000000_C0000094.txt"));
    CHECK(std::filesystem::exists(g_crashDir / "20260114_000000_C0000094.txt"));

    // --- wd_ 卡死报告与崩溃报告分家族保留（#2198：wd_ 字典序靠后，
    //     混排裁剪曾把真实崩溃报告全部挤出）---
    banner("retention: wd_ stall reports kept separately");
    setupCommon();
    for (int i = 0; i < 14; i++) {
        char name[64];
        sprintf(name, "202602%02d_000000_C0000005.txt", i + 1);
        writeFileStr(g_crashDir / name, "x");
    }
    for (int i = 0; i < 6; i++) {
        char name[64];
        sprintf(name, "wd_202602%02d_000000.txt", i + 1);
        writeFileStr(g_crashDir / name, "x");
    }
    crashrep::startupCoreForTest();
    int cLeft = 0, wLeft = 0;
    for (int i = 0; i < 14; i++) {
        char name[64];
        sprintf(name, "202602%02d_000000_C0000005.txt", i + 1);
        if (std::filesystem::exists(g_crashDir / name)) cLeft++;
    }
    for (int i = 0; i < 6; i++) {
        char name[64];
        sprintf(name, "wd_202602%02d_000000.txt", i + 1);
        if (std::filesystem::exists(g_crashDir / name)) wLeft++;
    }
    CHECK_EQ_ULL(cLeft, 10);   // 崩溃报告 14→10，wd_ 不挤占其名额
    CHECK_EQ_ULL(wLeft, 6);    // wd_ 6 份全保留（未超 kKeepReports）
    // 崩溃报告最旧 4 份被裁、wd_ 最旧一份仍在
    CHECK(!std::filesystem::exists(g_crashDir / "20260201_000000_C0000005.txt"));
    CHECK(std::filesystem::exists(g_crashDir / "wd_20260201_000000.txt"));

    // --- 归档 map 保留（#2198 构建期归档，运行期按 mtime 留最新 5 份；
    //     名字=指纹不可字典序，靠 ftLastWriteTime 排序；风主定量 5 份）---
    banner("retention: archived maps keep newest 5 by mtime");
    setupCommon();
    std::filesystem::create_directories(g_crashDir / "maps");
    for (int i = 0; i < 12; i++) {
        char name[64];
        sprintf(name, "%016x.map", (unsigned)i);
        writeFileStr(g_crashDir / "maps" / name, "x");
        SleepEx(20, FALSE);   // 拉开 mtime
    }
    crashrep::startupCoreForTest();   // 无 pending.flag → 仅触发 prune
    int mLeft = 0;
    for (int i = 0; i < 12; i++) {
        char name[64];
        sprintf(name, "%016x.map", (unsigned)i);
        if (std::filesystem::exists(g_crashDir / "maps" / name)) mLeft++;
    }
    CHECK_EQ_ULL(mLeft, 5);

    // --- #2230: 报告驱动保留 — 现存 .txt 引用的指纹归档永不裁 ---
    // 12 份归档 mtime 递增（i=0 最旧），报告引用最旧的 0000..0100
    // （纯 mtime 留 5 模式下必被裁）→ 其保留，未引用的裁到 5 份兜底
    banner("retention: archived maps referenced by reports are kept");
    setupCommon();
    std::filesystem::create_directories(g_crashDir / "maps");
    for (int i = 0; i < 12; i++) {
        char name[64];
        sprintf(name, "%016x.map", 0x100u + (unsigned)i);
        writeFileStr(g_crashDir / "maps" / name, "x");
        SleepEx(20, FALSE);   // 拉开 mtime
    }
    writeFileStr(g_crashDir / "20260201_000000_C0000005.txt",
                 "=== fcc crash report ===\n"
                 "time: 2026-02-01 00:00:00\nversion: 1.2.13\nbuild: Release\n"
                 "exc_code: c0000005\nmap_hash: 0000000000000100\n"
                 "stack:\n  0: fcc.exe+00001000\n=== end ===\n");
    crashrep::startupCoreForTest();
    CHECK(std::filesystem::exists(g_crashDir / "maps" /
                                  "0000000000000100.map"));   // 被引用保留
    int mLeft2 = 0;
    for (int i = 0; i < 12; i++) {
        char name[64];
        sprintf(name, "%016x.map", 0x100u + (unsigned)i);
        if (std::filesystem::exists(g_crashDir / "maps" / name)) mLeft2++;
    }
    CHECK_EQ_ULL(mLeft2, 6);   // 5 兜底（未引用最新）+ 1 报告引用（最旧）
}

// =====================================================================================
// T8 加星检测
// =====================================================================================
static void testStarCheck() {
    banner("star check: 204/404/500/no-token + state mapping");

    // --- 无 token → NEED_TOKEN，不发网络不动 pay ---
    setupCommon();
    crashrep::runStarCheckForTest();
    CHECK(strcmp(crashrep::starStateStrForTest(), "NEED_TOKEN") == 0);
    CHECK(g_starCalls == 0);
    CHECK(g_httpLastUrl.empty());

    // --- 204 → pay(true) → STARRED ---
    setupCommon();
    crashrep::saveTokenForTest("ghp_testToken_0123456789abcdef");
    g_httpStatus = 204;
    g_httpBody = "";
    crashrep::runStarCheckForTest();
    CHECK(strcmp(crashrep::starStateStrForTest(), "STARRED") == 0);
    CHECK(g_starCalls == 1);
    CHECK(g_starLastArg == true);
    CHECK(g_httpLastUrl == "https://api.github.com/user/starred/feng5313/fcc");

    // --- 404 → pay(false) → NOT_STARRED ---
    setupCommon();
    crashrep::saveTokenForTest("ghp_testToken_0123456789abcdef");
    g_httpStatus = 404;
    g_httpBody = "";
    crashrep::runStarCheckForTest();
    CHECK(strcmp(crashrep::starStateStrForTest(), "NOT_STARRED") == 0);
    CHECK(g_starCalls == 1);
    CHECK(g_starLastArg == false);

    // --- 500 → FAILED，pay 不动（失败不改变现有状态）---
    setupCommon();
    crashrep::saveTokenForTest("ghp_testToken_0123456789abcdef");
    g_httpStatus = 500;
    g_httpBody = "{\"message\":\"boom\"}";
    crashrep::runStarCheckForTest();
    CHECK(strcmp(crashrep::starStateStrForTest(), "FAILED") == 0);
    CHECK(g_starCalls == 0);

    // --- 传输失败（无网）→ FAILED，pay 不动（24h 宽限语义）---
    setupCommon();
    crashrep::saveTokenForTest("ghp_testToken_0123456789abcdef");
    g_httpTransportFail = true;
    crashrep::runStarCheckForTest();
    CHECK(strcmp(crashrep::starStateStrForTest(), "FAILED") == 0);
    CHECK(g_starCalls == 0);
}

// =====================================================================================
// T9 MAP 符号化注入端到端（exe 目录 fixture → symText 标注）
// =====================================================================================
static void testSymbolizeEndToEnd() {
    banner("symbolize: exe-dir fcc.map enriches preview body (demangled)");

    setupCommon();
    seedPending();
    writeFileStr(g_exeDir / "fcc.map", kMapFixture);
    g_httpStatus = 201;
    g_httpBody = "{\"html_url\":\"https://github.com/feng5313/fcc/issues/200\"}";
    crashrep::saveTokenForTest("ghp_testToken_0123456789abcdef");
    crashrep::startupCoreForTest();
    CHECK(crashrep::pendingLoadedForTest());
    crashrep::runSubmitForTest(false, nullptr);
    CHECK(strcmp(crashrep::submitStateStrForTest(), "OK") == 0);
    std::string body = crashrep::lastBodyForTest();
    // fcc.exe 帧被标注为 demangled 名（排序表 0x1100,0x1200,0x1300,0x14a0,
    // 0xb1b0,0xd1100；0x9a1b0 落在 0xb1b0 区间 → crashPoint+0x8f000）
    CHECK(body.find("fcc.exe+0009a1b0 -> crashPoint+0x8f000") != std::string::npos);
    // exc_module 行同样标注（人类可读异常点）
    CHECK(body.find("exc_module: fcc.exe+0009a1b0 -> crashPoint+0x8f000") !=
          std::string::npos);
    // ntdll.dll 帧不标注
    CHECK(body.find("ntdll.dll+001a2b3c ->") == std::string::npos);

    // --- 报告 map_hash 与 exe 旁 fcc.map 指纹比对 ---
    // 上方 seedPending 的旧格式报告无 map_hash 行 → 跳过校验照常符号化
    // （向后兼容已隐式覆盖）。下面覆盖 正确指纹→符号化 / 错误指纹→跳过。
    uint8_t digest[32];
    crashrep::sha256(kMapFixture, strlen(kMapFixture), digest);
    char hex[17];
    for (int i = 0; i < 8; i++)
        snprintf(hex + i * 2, 3, "%02x", digest[i]);
    auto seedWithMapHash = [&](const char *mh, const char *name) {
        setupCommon();
        std::string rep = kSampleReport;
        std::string ins = mh ? std::string("map_hash: ") + mh + "\n" : "";
        rep.insert(rep.find("stack:\n"), ins);
        writeFileStr(g_crashDir / name, rep);
        writeFileStr(g_crashDir / "pending.flag", std::string(name) + "\n");
        writeFileStr(g_exeDir / "fcc.map", kMapFixture);
    };
    // 正确指纹 → 符号化生效
    seedWithMapHash(hex, "20260914_020000_C0000094.txt");
    g_httpStatus = 201;
    g_httpBody = "{\"html_url\":\"https://github.com/feng5313/fcc/issues/201\"}";
    crashrep::startupCoreForTest();
    CHECK(crashrep::pendingLoadedForTest());
    crashrep::runSubmitForTest(false, nullptr);
    body = crashrep::lastBodyForTest();
    CHECK(body.find("fcc.exe+0009a1b0 -> crashPoint+0x8f000") != std::string::npos);
    // 错误指纹且无归档 map → 宁缺毋错，跳过符号化（附 note 行说明原因）
    seedWithMapHash("ffffffffffffffff", "20260914_030000_C0000094.txt");
    g_httpStatus = 201;
    g_httpBody = "{\"html_url\":\"https://github.com/feng5313/fcc/issues/202\"}";
    crashrep::startupCoreForTest();
    CHECK(crashrep::pendingLoadedForTest());
    crashrep::runSubmitForTest(false, nullptr);
    body = crashrep::lastBodyForTest();
    CHECK(body.find("fcc.exe+0009a1b0 -> ") == std::string::npos);   // 原样无标注
    CHECK(body.find("fcc.exe+0009a1b0") != std::string::npos);       // 帧行仍在
    CHECK(body.find("note: fcc.map fingerprint != report map_hash") !=
          std::string::npos);                                        // 原因可见

    // --- 归档 map 命中（#2198）：构建期 gen_map_hash.cmake 按指纹归档
    // crash\maps\<hash>.map。当前 fcc.map(kMapFixture) 与报告指纹
    // (=kMapFixture2，并行事务已重链场景)不符，但归档存在 → 用崩溃构建
    // 专属 map 精确符号化（符号名来自归档 fixture2 而非当前 fixture1）
    {
        setupCommon();
        uint8_t d2[32];
        crashrep::sha256(kMapFixture2, strlen(kMapFixture2), d2);
        char hex2[17];
        for (int i = 0; i < 8; i++)
            snprintf(hex2 + i * 2, 3, "%02x", d2[i]);
        std::string rep = kSampleReport;
        rep.insert(rep.find("stack:\n"),
                   std::string("map_hash: ") + hex2 + "\n");
        writeFileStr(g_crashDir / "20260914_040000_C0000094.txt", rep);
        writeFileStr(g_crashDir / "pending.flag",
                     "20260914_040000_C0000094.txt\n");
        writeFileStr(g_exeDir / "fcc.map", kMapFixture);   // 当前=重链后
        std::filesystem::create_directories(g_crashDir / "maps");
        writeFileStr(g_crashDir / "maps" / (std::string(hex2) + ".map"),
                     kMapFixture2);                        // 归档=崩溃构建
        g_httpStatus = 201;
        g_httpBody = "{\"html_url\":\"https://github.com/feng5313/fcc/issues/203\"}";
        crashrep::startupCoreForTest();
        CHECK(crashrep::pendingLoadedForTest());
        crashrep::runSubmitForTest(false, nullptr);
        body = crashrep::lastBodyForTest();
        CHECK(body.find("fcc.exe+0009a1b0 -> archivedPoint+0x8f000") !=
              std::string::npos);   // 符号来自归档 map
        CHECK(body.find("crashPoint+0x8f000") == std::string::npos);
        CHECK(body.find("note: exe rebuilt after crash - symbolized "
                        "from archived build map") != std::string::npos);
    }

    // --- 一键调用链 + 无 map 时 note 行 ---
    // 多函数调用链：帧分别命中 _main(0x1100区) / renderFrame(0x1200区) /
    // loadImage(0x14a0区)，期望 "call chain: _main <- renderFrame <- loadImage"
    setupCommon();
    {
        std::string rep =
            "=== fcc crash report ===\n"
            "time: 2026-09-14 05:00:00\n"
            "version: 1.2.13\nbuild: Release\nos: Windows 10.0 build 26100\n"
            "exc_code: c0000005\nexc_addr: 00007ff6a81b2340\n"
            "exc_module: fcc.exe+00001205\nthread: 8124\n"
            "stack:\n"
            "  0: fcc.exe+00001205\n"
            "  1: fcc.exe+000014b0\n"
            "  2: fcc.exe+00001105\n"
            "  3: ntdll.dll+001a2b3c\n"
            "=== end ===\n";
        writeFileStr(g_crashDir / "20260914_050000_C0000005.txt", rep);
        writeFileStr(g_crashDir / "pending.flag",
                     "20260914_050000_C0000005.txt\n");
        writeFileStr(g_exeDir / "fcc.map", kMapFixture);
    }
    g_httpStatus = 201;
    g_httpBody = "{\"html_url\":\"https://github.com/feng5313/fcc/issues/203\"}";
    crashrep::startupCoreForTest();
    CHECK(crashrep::pendingLoadedForTest());
    crashrep::runSubmitForTest(false, nullptr);
    body = crashrep::lastBodyForTest();
    CHECK(body.find("exc_module: fcc.exe+00001205 -> renderFrame+0x5") !=
          std::string::npos);
    CHECK(body.find("call chain: renderFrame <- loadImage <- _main") !=
          std::string::npos);

    // 无 map：帧原样 + note 行说明（安装缺 map/误删场景）
    setupCommon();
    seedPending();
    g_httpStatus = 201;
    g_httpBody = "{\"html_url\":\"https://github.com/feng5313/fcc/issues/204\"}";
    crashrep::startupCoreForTest();
    crashrep::runSubmitForTest(false, nullptr);
    body = crashrep::lastBodyForTest();
    CHECK(body.find("note: fcc.map not found next to exe") != std::string::npos);
    CHECK(body.find("fcc.exe+0009a1b0 -> ") == std::string::npos);
}

// =====================================================================================
// T10 token 文件往返（DPAPI 落盘）
// =====================================================================================
static void testTokenFileRoundtrip() {
    banner("token file: save + exists (DPAPI blob on disk)");

    setupCommon();
    CHECK(!crashrep::tokenFileExistsForTest());
    crashrep::saveTokenForTest("ghp_t0k3n_ABCDEFGHIJKLMNOPQRST");
    CHECK(crashrep::tokenFileExistsForTest());
    // 落盘内容为 DPAPI 密文（不含明文 token）
    std::string raw;
    CHECK(readFileStr(g_crashDir / "gh.token", raw));
    CHECK(raw.find("ghp_t0k3n") == std::string::npos);
    // 过短 token 拒绝
    setupCommon();
    crashrep::saveTokenForTest("short");
    CHECK(!crashrep::tokenFileExistsForTest());
}

// =====================================================================================
// T11 实例归属（pending.flag exe= 行过滤）
// =====================================================================================
static void testInstanceAttribution() {
    banner("attribution: pending.flag exe= line gates loading");

    // v2 归属行 = 注入 exe 目录 → 加载
    setupCommon();
    seedPendingV2(g_exeDir.string().c_str());
    crashrep::startupCoreForTest();
    CHECK(crashrep::pendingLoadedForTest());
    CHECK(std::filesystem::exists(g_crashDir / "pending.flag"));

    // v2 大小写不敏感匹配 → 加载
    setupCommon();
    std::string upper = g_exeDir.string();
    for (auto &c : upper) c = (char)toupper((unsigned char)c);
    seedPendingV2(upper.c_str());
    crashrep::startupCoreForTest();
    CHECK(crashrep::pendingLoadedForTest());

    // v2 归属其他实例 → 不加载；标记与报告文件保留
    setupCommon();
    seedPendingV2("C:\\SomeOther\\fcc");
    crashrep::startupCoreForTest();
    CHECK(!crashrep::pendingLoadedForTest());
    CHECK(std::filesystem::exists(g_crashDir / "pending.flag"));
    CHECK(std::filesystem::exists(g_crashDir / "20260914_012345_C0000094.txt"));

    // v1 标记（无归属行）→ 兼容加载
    setupCommon();
    seedPending();
    crashrep::startupCoreForTest();
    CHECK(crashrep::pendingLoadedForTest());
}

// =====================================================================================
// T12 真实格式往返（buildReportText 落盘 → loadPending 必须可加载）
// =====================================================================================
// 回归防线：2026-09-17 事故中 parseReportText 栈行只认「单空格+1位帧号」，
// 而 buildReportText 帧<10 输出双空格 → 生产报告全部解析失败 → 崩溃报告
// 永不弹窗（单测 fixture 手写单空格掩盖了漂移）。本测试用生产构建器真实
// 输出走完整落盘/加载链路，帧 0 与帧 10+ 都必须解析成功。
static void testRealFormatRoundtrip() {
    banner("roundtrip: buildReportText output loads as pending");

    setupCommon();
    crashrep::StackFrameInput frames[12];
    for (int i = 0; i < 12; i++) {
        frames[i].addr = 0x7ff600000000ull + i * 0x100ull;
        frames[i].rva = 0x9a1b0 + i * 0x10ull;
        frames[i].mod = "fcc.exe";
    }
    crashrep::ReportInput ri;
    ri.timeStr = "2026-09-17 02:00:00";
    ri.version = "1.32.19";
    ri.buildType = "Release";
    ri.osVer = "Windows 10.0 build 26100";
    ri.excCode = 0xC0000094u;
    ri.excAddr = 0x7ff600009a1b0ull;
    ri.excModule = "fcc.exe";
    ri.excRva = 0x9a1b0;
    ri.threadId = 4321;
    ri.physAvailMb = 16384;
    ri.physTotalMb = 32768;
    ri.virtAvailMb = 8192;
    ri.virtTotalMb = 134217727;
    ri.fileHash16 = "b96e0a012eaa6fca";
    ri.fileRaw = "fcc.jpg";
    ri.mapHash = "";   // 该实例无 map.hash（exe 目录未放 map.hash）
    ri.frames = frames;
    ri.frameCount = 12;
    char buf[8192];
    size_t n = crashrep::buildReportText(buf, sizeof(buf), ri);
    CHECK(n > 0 && n < sizeof(buf));
    writeFileStr(g_crashDir / "20260917_020000_C0000094.txt",
                 std::string(buf, n));
    writeFileStr(g_crashDir / "pending.flag",
                 "20260917_020000_C0000094.txt\nexe=" +
                     g_exeDir.string() + "\n");
    crashrep::startupCoreForTest();
    CHECK(crashrep::pendingLoadedForTest());
}

// =====================================================================================
// T13 demangle（MSVC 修饰名 → 人类可读名）
// =====================================================================================
static void testDemangle() {
    banner("demangle: MSVC decorated -> human readable (dbghelp)");

    // void __cdecl crashPoint(void) → "crashPoint"
    CHECK(crashrep::demangleMsvc("?crashPoint@@YAXXZ") == "crashPoint");
    CHECK(crashrep::demangleMsvc("?renderFrame@@YAXXZ") == "renderFrame");
    CHECK(crashrep::demangleMsvc("?x@@YAXXZ") == "x");
    // 非修饰名（C 符号/绝对符号）原样返回
    CHECK(crashrep::demangleMsvc("_main") == "_main");
    CHECK(crashrep::demangleMsvc("malloc") == "malloc");
    // 空串原样
    CHECK(crashrep::demangleMsvc("").empty());
    // '?' 开头但非法修饰名 → dbghelp 失败原样返回或产生任意输出（不崩即可）
    std::string junk = "?@@@";
    std::string junkOut = crashrep::demangleMsvc(junk);
    (void)junkOut;   // 仅验证不崩溃
}

// =====================================================================================
// T14 大 map 读取回归（readFileAllW 1MB 上限曾挡住 27MB fcc.map）
// =====================================================================================
static void testLargeMapSymbolize() {
    banner("large map: >1MB fcc.map still loads and symbolizes");

    setupCommon();
    // 生成 ~2.5MB map（3.5 万符号行）：首符号 rva 0x1100 与 fixture 对齐
    std::string mapText;
    mapText.reserve(3u << 20);
    mapText +=
        " fcc.exe\n\n Timestamp is 66e4a1b2\n\n"
        " Preferred load address is 0000000140000000\n\n"
        " Address         Publics by Value           Rva+Base            Lib:Object\n\n";
    char line[160];
    for (int i = 0; i < 35000; i++) {
        // rva 从 0x1100 递增 0x10；VA = 0x140000000 + rva（16 位 hex）
        unsigned long long va = 0x140000000ull + 0x1100ull + (unsigned long long)i * 0x10;
        snprintf(line, sizeof(line),
                 " 0001:%08x       ?fn%05d@@YAXXZ         %016llx f   t.obj\n",
                 0x100 + i * 0x10, i, va);
        mapText += line;
    }
    CHECK(mapText.size() > 1024 * 1024);   // 确实超过旧 1MB 上限
    writeFileStr(g_exeDir / "fcc.map", mapText);
    // 报告帧 0 = rva 0x1100 → 首符号 fn00000+0x0；帧 1 落在 fn00001 区间
    writeFileStr(g_crashDir / "20260914_060000_C0000005.txt",
                 "=== fcc crash report ===\n"
                 "time: 2026-09-14 06:00:00\nversion: 1.2.13\nbuild: Release\n"
                 "exc_code: c0000005\nexc_addr: 00007ff6a81b2340\n"
                 "exc_module: fcc.exe+00001100\nthread: 8124\n"
                 "stack:\n"
                 "  0: fcc.exe+00001100\n"
                 "  1: fcc.exe+00001115\n"
                 "=== end ===\n");
    writeFileStr(g_crashDir / "pending.flag", "20260914_060000_C0000005.txt\n");
    g_httpStatus = 201;
    g_httpBody = "{\"html_url\":\"https://github.com/feng5313/fcc/issues/300\"}";
    crashrep::saveTokenForTest("ghp_testToken_0123456789abcdef");
    crashrep::startupCoreForTest();
    CHECK(crashrep::pendingLoadedForTest());
    crashrep::runSubmitForTest(false, nullptr);
    CHECK(strcmp(crashrep::submitStateStrForTest(), "OK") == 0);
    std::string body = crashrep::lastBodyForTest();
    CHECK(body.find("fcc.exe+00001100 -> fn00000+0x0") != std::string::npos);
    CHECK(body.find("fcc.exe+00001115 -> fn00001+0x5") != std::string::npos);
    CHECK(body.find("call chain: fn00000 <- fn00001") != std::string::npos);
}

// =====================================================================================
// T15 启动符号化写回 txt + 运行期归档闭环（#2236 消息#10502）
// =====================================================================================
static void testSymbolizeWriteBackToDisk() {
    banner("write-back: startup symbolizes report txt + archives map + idempotent");

    // kMapFixture 内容指纹（map.hash 格式 = SHA-256 前 8 字节 hex16）
    uint8_t digest[32];
    crashrep::sha256(kMapFixture, strlen(kMapFixture), digest);
    char hex[17];
    for (int i = 0; i < 8; i++) snprintf(hex + i * 2, 3, "%02x", digest[i]);
    const char *kSymMark = "fcc.exe+0009a1b0 -> crashPoint+0x8f000";

    auto seedWithHash = [&](const char *mh, const char *name) {
        std::string rep = kSampleReport;
        rep.insert(rep.find("stack:\n"), std::string("map_hash: ") + mh + "\n");
        writeFileStr(g_crashDir / name, rep);
    };

    setupCommon();
    seedWithHash(hex, "20260917_010000_C0000094.txt");
    writeFileStr(g_exeDir / "fcc.map", kMapFixture);
    crashrep::startupCoreForTest();
    std::string onDisk;
    CHECK(readFileStr(g_crashDir / "20260917_010000_C0000094.txt", onDisk));
    // 文件本体获得函数名标注（帧行 + exc_module 行 + 调用链），头部字段保留
    CHECK(onDisk.find(kSymMark) != std::string::npos);
    CHECK(onDisk.find("exc_module: fcc.exe+0009a1b0 -> crashPoint+0x8f000") !=
          std::string::npos);
    CHECK(onDisk.find("call chain:") != std::string::npos);
    CHECK(onDisk.find("map_hash: ") != std::string::npos);
    CHECK(onDisk.find("file_raw: IMG_20260801.jpg") != std::string::npos);

    // 幂等：再跑启动 → 文件内容逐字节不变
    const std::string written = onDisk;
    crashrep::startupCoreForTest();
    CHECK(readFileStr(g_crashDir / "20260917_010000_C0000094.txt", onDisk));
    CHECK(onDisk == written);

    // 写回后仍可加载为 pending（parseReportText 兼容标注行）；提交体指纹
    // = 原始未标注栈文本的指纹（DUP 判定不受写回影响 — 奖励去重红线）
    writeFileStr(g_crashDir / "pending.flag", "20260917_010000_C0000094.txt\n");
    g_httpStatus = 201;
    g_httpBody = "{\"html_url\":\"https://github.com/feng5313/fcc/issues/400\"}";
    crashrep::saveTokenForTest("ghp_testToken_0123456789abcdef");
    crashrep::startupCoreForTest();
    CHECK(crashrep::pendingLoadedForTest());
    crashrep::runSubmitForTest(false, nullptr);
    CHECK(strcmp(crashrep::submitStateStrForTest(), "OK") == 0);
    CHECK(strstr(crashrep::lastBodyForTest(), kSymMark) != nullptr);
    {
        // 期望指纹：kSampleReport 原始 mod+rva 栈（写回前 filter 落盘形态）
        const char *rawStack =
            "fcc.exe+0009a1b0\nfcc.exe+0009c2f8\nntdll.dll+001a2b3c\n"
            "fcc.exe+0000200a\n";
        uint8_t want[16];
        crashrep::stackFingerprint(rawStack, want);
        CHECK(memcmp(g_issueLastFp, want, 16) == 0);
    }

    // 指纹不符且无归档 → 宁缺毋错，文件保持原样（note 只进弹窗不进文件）
    setupCommon();
    seedWithHash("ffffffffffffffff", "20260917_020000_C0000094.txt");
    writeFileStr(g_exeDir / "fcc.map", kMapFixture);
    crashrep::startupCoreForTest();
    CHECK(readFileStr(g_crashDir / "20260917_020000_C0000094.txt", onDisk));
    CHECK(onDisk.find(" -> ") == std::string::npos);

    // 无自有模块帧（全系统 DLL）→ 无命中 → 原样保留
    setupCommon();
    std::string rep3 =
        "=== fcc crash report ===\ntime: x\nversion: 1\nbuild: Release\n"
        "os: Windows\nexc_code: c0000005\nexc_addr: 0\n"
        "exc_module: ntdll.dll+1\nthread: 1\nmem_phys_mb: 1/1\n"
        "mem_virt_mb: 1/1\nfile_hash: \nfile_raw: \nmap_hash: ";
    rep3 += std::string(hex) + "\nstack:\n  0: ntdll.dll+001a2b3c\n=== end ===\n";
    writeFileStr(g_crashDir / "20260917_030000_C0000005.txt", rep3);
    writeFileStr(g_exeDir / "fcc.map", kMapFixture);
    crashrep::startupCoreForTest();
    CHECK(readFileStr(g_crashDir / "20260917_030000_C0000005.txt", onDisk));
    CHECK(onDisk == rep3);

    // 报告机械帧整行剔除（#10511）：writeCrashReport/crashFilter 命中 →
    // 帧行/exc_module 行都不保留，只留有用的 callstack
    setupCommon();
    std::string map2 = std::string(kMapFixture) +
        " 0001:00000500       ?writeCrashReport@@YAXXZ      "
        "0000000140001500 f   cr.obj\n";
    uint8_t d3[32];
    crashrep::sha256(map2.data(), map2.size(), d3);
    char hex3[17];
    for (int i = 0; i < 8; i++) snprintf(hex3 + i * 2, 3, "%02x", d3[i]);
    std::string rep4 =
        "=== fcc crash report ===\ntime: x\nversion: 1\nbuild: Release\n"
        "os: Windows\nexc_code: c0000005\nexc_addr: 0\n"
        "exc_module: fcc.exe+00001500\nthread: 1\nmem_phys_mb: 1/1\n"
        "mem_virt_mb: 1/1\nfile_hash: \nfile_raw: \nmap_hash: " +
        std::string(hex3) + "\nstack:\n"
        "  0: fcc.exe+00001500\n"   // writeCrashReport 机械帧 → 整行剔除
        "  1: fcc.exe+00001200\n"   // renderFrame 有用 → 保留+标注
        "=== end ===\n";
    writeFileStr(g_crashDir / "20260917_040000_C0000005.txt", rep4);
    writeFileStr(g_exeDir / "fcc.map", map2);
    crashrep::startupCoreForTest();
    CHECK(readFileStr(g_crashDir / "20260917_040000_C0000005.txt", onDisk));
    CHECK(onDisk.find("  0: fcc.exe+00001500") == std::string::npos);
    CHECK(onDisk.find("exc_module: fcc.exe+00001500") == std::string::npos);
    CHECK(onDisk.find("  1: fcc.exe+00001200 -> renderFrame+0x0") !=
          std::string::npos);
    CHECK(onDisk.find("call chain:") == std::string::npos);  // 机械帧不入链
}

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    {
        wchar_t exe[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring dir(exe);
        size_t p = dir.find_last_of(L'\\');
        g_work = std::filesystem::path(dir.substr(0, p)) / L"crash_work";
        g_crashDir = g_work / L"crash";
        g_exeDir = g_work / L"exe";
    }
    std::error_code ec;
    std::filesystem::create_directories(g_work, ec);
    SetEnvironmentVariableA("FCC_CRASH_MOCK_ISSUE", "0");
    SetEnvironmentVariableA("FCC_CRASH_MOCK_STAR", "0");

    testMapSymbolize();
    testReportTextSnapshot();
    testFingerprintStability();
    testDpapiRoundtrip();
    testParseIssueUrl();
    testSubmitFlow();
    testPruneOldReports();
    testStarCheck();
    testSymbolizeEndToEnd();
    testTokenFileRoundtrip();
    testInstanceAttribution();
    testRealFormatRoundtrip();
    testDemangle();
    testLargeMapSymbolize();
    testSymbolizeWriteBackToDisk();

    // 收尾清理
    crashrep::resetForTest();
    std::filesystem::remove_all(g_work, ec);

    printf("\n=====================================================\n");
    printf("crash tests: %d passed, %d failed\n", g_pass, g_fail);
    printf("=====================================================\n");
    return g_fail == 0 ? 0 : 1;
}
