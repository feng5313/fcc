// ============================================================================
// crash_report.cpp — 崩溃捕获与奖励上报实现（docs/pay.md §4.6 / §8 P6；R8）
// ============================================================================
// 编译形态：
//   * fcc 主构建：全量（filter/worker/Env/UI）。
//   * 单测（-DCRASH_TESTS -DCRASH_CORE_ONLY）：纯逻辑核心 + 注入钩子
//     （http/目录/pay 回调），无 ImGui/Env/线程，绝不触碰真实
//     %LOCALAPPDATA% 与网络。
//
// 红线落实：
//   * filter 内零 CRT（自写 append 数字/字符串格式化）、零堆分配、零锁、
//     零网络；__except 兜底「写失败放弃不二次崩溃」。
//   * token 只经 DPAPI 落 %LOCALAPPDATA%\fcc\gh.token；日志仅记录状态变迁
//     与文件名（不含 token/报告内容）。
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <dbghelp.h>  // UnDecorateSymbolName (MSVC 修饰名 demangle)
#include <wincrypt.h>  // CryptProtectData / CryptUnprotectData (DPAPI)

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "crash_report.h"
#include "config.h"
#include "fcc_version.h"
#include "log.h"
#include "net/net_http.h"

#include <nlohmann/json.hpp>

#pragma comment(lib, "crypt32.lib")

#ifndef CRASH_CORE_ONLY
#include "env.h"
#include "i18n.h"
#include "imgui.h"
#include "pay/pay_stub.h"
#include "platform_win32.h"  // dpi()
#include "settings_ui.h"     // settingsSave()
#include "ui_theme.h"        // getAccentColor()
#include "viewer.h"          // showToast / displayQuadAABB
#endif

namespace crashrep {

// ============================================================================
// 常量与目录
// ============================================================================
namespace {

const char* kIssuesUrl = "https://api.github.com/repos/feng5313/fcc/issues";
const char* kStarUrl = "https://api.github.com/user/starred/feng5313/fcc";
const char* kRepoPage = "https://github.com/feng5313/fcc";
const uint32_t kHttpTimeoutMs = 20000;
const int kKeepReports = 10;              // crash 目录保留最近 N 份 .txt
const int kKeepMaps = 5;                  // 归档 map 保留最近 N 份（风主定量）
const int kStarFirstDelaySec = 5 * 60;    // 启动后 5 分钟首检（docs §4.6）
const int kStarFirstDelaySecMock = 5;     // mock：5 秒（便于观测）
const int kStarPeriodSec = 24 * 3600;     // 每 24h

std::wstring g_crashDirW;   // exe 目录\crash（开发版/安装版各自独立）
std::wstring g_tokenPathW;  // %LOCALAPPDATA%\fcc\gh.token
std::wstring g_exeDirW;
std::string g_exeBaseName;  // "fcc.exe"（小写，帧归属判定）

#ifdef CRASH_TESTS
std::wstring g_testCrashDir, g_testExeDir;
std::string g_testExeBase;
#endif

const std::wstring& crashDirW() {
#ifdef CRASH_TESTS
    if (!g_testCrashDir.empty()) return g_testCrashDir;
#endif
    return g_crashDirW;
}
const std::wstring& exeDirW() {
#ifdef CRASH_TESTS
    if (!g_testExeDir.empty()) return g_testExeDir;
#endif
    return g_exeDirW;
}
std::wstring tokenPathW() {
#ifdef CRASH_TESTS
    if (!g_testCrashDir.empty()) return g_testCrashDir + L"\\gh.token";
#endif
    return g_tokenPathW;
}

bool envFlag(const char* name) {
    char buf[8] = {};
    DWORD n = GetEnvironmentVariableA(name, buf, sizeof(buf));
    return n > 0 && n < sizeof(buf) && strcmp(buf, "1") == 0;
}

bool mockIssueEnabled() { return envFlag("FCC_CRASH_MOCK_ISSUE"); }
// 1=已加星(204) / 2=未加星(404)；其他=关闭
int mockStarMode() {
    char buf[8] = {};
    DWORD n = GetEnvironmentVariableA("FCC_CRASH_MOCK_STAR", buf, sizeof(buf));
    if (n == 0 || n >= sizeof(buf)) return 0;
    return strcmp(buf, "1") == 0 ? 1 : (strcmp(buf, "2") == 0 ? 2 : 0);
}

void resolveDirsReal() {
    if (!g_crashDirW.empty()) return;
    // 崩溃报告落 exe 目录的 crash 子目录 — 跟随实际
    // exe 位置(安装目录可自定义, 不假设 %LOCALAPPDATA%), 开发版/安装版/
    // 多安装实例各自独立互不混写。
    wchar_t exe[MAX_PATH * 4] = {};
    UINT n = GetModuleFileNameW(nullptr, exe, MAX_PATH * 4);
    if (n > 0 && n < MAX_PATH * 4) {
        std::wstring e(exe);
        size_t p = e.find_last_of(L'\\');
        if (p != std::wstring::npos) {
            g_exeDirW = e.substr(0, p);
            g_exeBaseName.clear();
            for (wchar_t c : e.substr(p + 1))
                if (c < 128) g_exeBaseName += (char)tolower((int)c);
            g_crashDirW = g_exeDirW + L"\\crash";
        }
    }
    // token 凭据仍按用户全局目录（与实例安装位置无关）
    wchar_t la[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", la, MAX_PATH) > 0)
        g_tokenPathW = std::wstring(la) + L"\\fcc\\gh.token";
}

void makeDirsFor(const std::wstring& fileFullPath) {
    for (size_t i = 0; i < fileFullPath.size(); i++)
        if (fileFullPath[i] == L'\\') {
            std::wstring part = fileFullPath.substr(0, i);
            if (!part.empty()) CreateDirectoryW(part.c_str(), nullptr);
        }
}

// ============================================================================
// 自含 SHA-256（白名单模块不依赖 pay_crypto；与 updater.cpp 同源实现）
// ============================================================================
struct Sha256 {
    uint32_t h[8];
    uint64_t len = 0;
    uint8_t buf[64];
    size_t bufLen = 0;

    Sha256() {
        static const uint32_t init[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372,
                                         0xa54ff53a, 0x510e527f, 0x9b05688c,
                                         0x1f83d9ab, 0x5be0cd19};
        memcpy(h, init, sizeof(h));
    }
    static uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
    void block(const uint8_t* p) {
        static const uint32_t k[64] = {
            0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,
            0x923f82a4,0xab1c5ed5,0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,
            0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,0xe49b69c1,0xefbe4786,
            0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
            0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,
            0x06ca6351,0x14292967,0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,
            0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,0xa2bfe8a1,0xa81a664b,
            0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
            0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,
            0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,
            0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
        uint32_t w[64];
        for (int i = 0; i < 16; i++)
            w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
                   ((uint32_t)p[i * 4 + 2] << 8) | (uint32_t)p[i * 4 + 3];
        for (int i = 16; i < 64; i++) {
            uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
        uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; i++) {
            uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            uint32_t ch = (e & f) ^ (~e & g);
            uint32_t t1 = hh + S1 + ch + k[i] + w[i];
            uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = S0 + maj;
            hh = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }
    void update(const void* data, size_t n) {
        const uint8_t* p = (const uint8_t*)data;
        len += n;
        while (n > 0) {
            size_t take = 64 - bufLen;
            if (take > n) take = n;
            memcpy(buf + bufLen, p, take);
            bufLen += take;
            p += take;
            n -= take;
            if (bufLen == 64) {
                block(buf);
                bufLen = 0;
            }
        }
    }
    void final(uint8_t out[32]) {
        uint64_t bits = len * 8;
        uint8_t pad = 0x80;
        update(&pad, 1);
        uint8_t z = 0;
        while (bufLen != 56) update(&z, 1);
        uint8_t lenb[8];
        for (int i = 0; i < 8; i++) lenb[i] = (uint8_t)(bits >> (56 - 8 * i));
        update(lenb, 8);
        for (int i = 0; i < 8; i++) {
            out[i * 4] = (uint8_t)(h[i] >> 24);
            out[i * 4 + 1] = (uint8_t)(h[i] >> 16);
            out[i * 4 + 2] = (uint8_t)(h[i] >> 8);
            out[i * 4 + 3] = (uint8_t)h[i];
        }
    }
};

void hex16Of(const uint8_t digest[32], char out[17]) {
    static const char* hexd = "0123456789abcdef";
    for (int i = 0; i < 8; i++) {
        out[i * 2] = hexd[digest[i] >> 4];
        out[i * 2 + 1] = hexd[digest[i] & 0xF];
    }
    out[16] = 0;
}

// exe 旁 map.hash（构建期 scripts/gen_map_hash.cmake 生成的
// fcc.map SHA-256 前 8 字节 hex16，随安装包分发；map 本体由安装器以
// fcc.map.lz(LZMS 压缩)携带，安装时解压还原到 exe 旁 → 安装版崩溃报告
// 可直接符号化为可读调用栈）。
// install 时在正常上下文预读到静态快照，filter 免文件 IO；报告 map_hash
// 行让符号化端（app 内 symbolizeText / scripts/crash_to_callstack.py）
// 确定所用 fcc.map 与崩溃实例是同一次链接产物。解析容错：只接受
// hex 字符，取前 16 个；缺失/垃圾内容 → 空串（报告 map_hash 行为空）。
char g_mapHash[17] = {};

bool readMapHashW(const std::wstring& path, char out[17]) {
    out[0] = 0;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    char buf[64];
    DWORD got = 0;
    BOOL ok = ReadFile(f, buf, sizeof(buf) - 1, &got, nullptr);
    CloseHandle(f);
    if (!ok || got == 0) return false;
    buf[got] = 0;
    static const char* hexd = "0123456789abcdef";
    int n = 0;
    for (const char* p = buf; *p && n < 16; p++) {
        char c = *p;
        int d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else continue;   // 跳过换行/空白等
        out[n++] = hexd[d];
    }
    out[n] = 0;
    return n == 16;
}

// ============================================================================
// 崩溃 filter：静态快照 + 零 CRT 写盘
// ============================================================================
constexpr size_t kMaxFrames = 64;
constexpr size_t kReportCap = 32 * 1024;

// install 时缓存（filter 内免环境查询）
wchar_t g_dirW[MAX_PATH] = {};      // crash 目录
char g_exeDirA[1024] = {};          // 本实例 exe 目录 UTF-8（flag 归属行）
char g_verBuf[40] = {};
char g_buildBuf[40] = {};
char g_osBuf[80] = {};
volatile LONG g_inFilter = 0;
typedef WORD(WINAPI* RtlCaptureStackBackTraceFn)(ULONG, ULONG, PVOID*, PULONG);
RtlCaptureStackBackTraceFn g_captureStack = nullptr;
#ifdef _M_X64
// 异常上下文锚定回溯（见 writeCrashReport）：以崩溃时刻 RIP/RSP 为锚的
// RtlVirtualUnwind 手工回溯，替代从 filter 自身帧出发的捕获
typedef PVOID(NTAPI* RtlVirtualUnwindFn)(DWORD, DWORD64, DWORD64,
                                         PRUNTIME_FUNCTION, PCONTEXT, PVOID*,
                                         PDWORD64, PKNONVOLATILE_CONTEXT_POINTERS);
typedef PRUNTIME_FUNCTION(NTAPI* RtlLookupFunctionEntryFn)(
    DWORD64, PDWORD64, PUNWIND_HISTORY_TABLE);
RtlVirtualUnwindFn g_vUnwind = nullptr;
RtlLookupFunctionEntryFn g_lookupEntry = nullptr;
CONTEXT g_unwindCtx = {};   // 回溯工作副本（g_inFilter 单飞；与 g_fr* 同暴露面）
#endif

// 当前文件名快照（双缓冲 + 索引翻转；渲染线程写，filter 免锁读）
struct FileSnap {
    char hash[17];
    char raw[280];
};
FileSnap g_fileSnaps[2] = {};
volatile LONG g_fileIdx = 0;

// 崩溃捕获缓存（filter 单飞互斥，静态即可）
uint64_t g_frAddr[kMaxFrames] = {};
char g_frMod[kMaxFrames][40] = {};
StackFrameInput g_frIn[kMaxFrames] = {};
char g_reportBuf[kReportCap] = {};

// #2236：报告机械帧剔除 — 报告自身函数（writeCrashReport/crashFilter）是
// 采集机械帧（回退捕获/合成异常路径会出现），不该进报告栈。两函数均为本文件
// 静态函数，installFilter 编译期取地址；回退路径按 [start, start+余量) 判定
//（余量=保守函数体上限：writeCrashReport ~4KB / crashFilter ~1KB，-O2 实测远小）。
uintptr_t g_wcrStart = 0;
uintptr_t g_cfStart = 0;
constexpr size_t kWcrSpan = 0x1000;
constexpr size_t kCfSpan = 0x400;

// ---- 零 CRT 追加格式化 ----
static char* apChr(char* p, char* e, char c) {
    if (p < e) *p++ = c;
    return p;
}
static char* apStr(char* p, char* e, const char* s) {
    if (!s) return p;
    while (*s && p < e) *p++ = *s++;
    return p;
}
static char* apDec(char* p, char* e, uint64_t v) {
    char t[24];
    int n = 0;
    do { t[n++] = (char)('0' + (v % 10)); v /= 10; } while (v);
    while (n > 0 && p < e) *p++ = t[--n];
    return p;
}
static char* apHex(char* p, char* e, uint64_t v, int digits) {
    for (int i = digits - 1; i >= 0 && p < e; i--) {
        int d = (int)((v >> (4 * i)) & 0xF);
        *p++ = (char)(d < 10 ? '0' + d : 'a' + d - 10);
    }
    return p;
}
// 宽字符 UTF-16 → UTF-8（零 CRT；代理对正确编码）
// skipSeparators=false 时保留完整路径，true 时取最后一段（basename）
static size_t wToUtf8(const wchar_t* path, char* out, size_t cap,
                      bool basenameOnly) {
    if (!path || cap == 0) return 0;
    const wchar_t* base = path;
    if (basenameOnly) {
        for (const wchar_t* q = path; *q; q++)
            if (*q == L'\\' || *q == L'/') base = q + 1;
    }
    size_t n = 0;
    for (const wchar_t* s = base; *s; s++) {
        unsigned cp = (unsigned)*s;
        if (cp >= 0xD800 && cp < 0xDC00 && s[1] >= 0xDC00 && s[1] < 0xE000) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + ((unsigned)s[1] - 0xDC00);
            s++;
        }
        if (cp < 0x80) { if (n + 1 < cap) out[n] = (char)cp; n += 1; }
        else if (cp < 0x800) { if (n + 2 < cap) { out[n] = (char)(0xC0 | (cp >> 6)); out[n + 1] = (char)(0x80 | (cp & 0x3F)); } n += 2; }
        else if (cp < 0x10000) { if (n + 3 < cap) { out[n] = (char)(0xE0 | (cp >> 12)); out[n + 1] = (char)(0x80 | ((cp >> 6) & 0x3F)); out[n + 2] = (char)(0x80 | (cp & 0x3F)); } n += 3; }
        else { if (n + 4 < cap) { out[n] = (char)(0xF0 | (cp >> 18)); out[n + 1] = (char)(0x80 | ((cp >> 12) & 0x3F)); out[n + 2] = (char)(0x80 | ((cp >> 6) & 0x3F)); out[n + 3] = (char)(0x80 | (cp & 0x3F)); } n += 4; }
    }
    if (n >= cap) n = cap - 1;
    out[n] = 0;
    return n;
}
static size_t wBaseToUtf8(const wchar_t* path, char* out, size_t cap) {
    return wToUtf8(path, out, cap, true);
}

// ---- filter 落盘（内核调用 + 静态缓冲；任何失败静默放弃）----
static bool filterWriteFile(const wchar_t* path, const void* data, DWORD len) {
    makeDirsFor(path);
    HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD wrote = 0;
    BOOL ok = WriteFile(f, data, len, &wrote, nullptr) && wrote == len;
    CloseHandle(f);
    return ok == TRUE;
}

static void buildTimestamp(SYSTEMTIME& st, char* timeStr, size_t cap,
                           wchar_t* wname, size_t wcap, uint32_t code) {
    char* p = timeStr;
    char* e = timeStr + cap - 1;
    auto dec2 = [&](DWORD v) {
        if (v < 10) p = apChr(p, e, '0');
        p = apDec(p, e, v);
    };
    p = apDec(p, e, st.wYear); p = apChr(p, e, '-');
    dec2(st.wMonth); p = apChr(p, e, '-');
    dec2(st.wDay);   p = apChr(p, e, ' ');
    dec2(st.wHour);  p = apChr(p, e, ':');
    dec2(st.wMinute); p = apChr(p, e, ':');
    dec2(st.wSecond);
    *p = 0;

    // 文件名：yyyyMMdd_HHmmss_<EXC8>.txt（秒级碰撞 → 异常码后缀保护）
    DWORD parts[6] = {st.wYear, st.wMonth, st.wDay,
                      st.wHour, st.wMinute, st.wSecond};
    int widths[6] = {4, 2, 2, 2, 2, 2};
    wchar_t* q = wname;
    wchar_t* qe = wname + wcap - 1;
    for (int i = 0; i < 6 && q < qe; i++) {
        DWORD div = 1;
        for (int k = 1; k < widths[i]; k++) div *= 10;
        for (int d = widths[i] - 1; d >= 0 && q < qe; d--) {
            DWORD m = 1;
            for (int k = 0; k < d; k++) m *= 10;
            *q++ = (wchar_t)(L'0' + ((parts[i] / m) % 10));
        }
        (void)div;
        if (i == 2 && q < qe) *q++ = L'_';
    }
    if (q < qe) *q++ = L'_';
    for (int i = 7; i >= 0 && q < qe; i--) {
        int d = (int)((code >> (4 * i)) & 0xF);
        *q++ = (wchar_t)(d < 10 ? L'0' + d : L'A' + d - 10);
    }
    *q = 0;
}

static void writeCrashReport(EXCEPTION_POINTERS* ep) {
    SYSTEMTIME st;
    GetLocalTime(&st);

    EXCEPTION_RECORD* er = ep ? ep->ExceptionRecord : nullptr;
    uint32_t code = er ? er->ExceptionCode : 0;
    uint64_t addr = er ? (uint64_t)(uintptr_t)er->ExceptionAddress : 0;

    // 异常地址归属模块（VirtualQuery → AllocationBase）
    char excMod[40] = {};
    uint64_t excBase = 0;
    MEMORY_BASIC_INFORMATION mbi;
    if (addr && VirtualQuery((void*)(uintptr_t)addr, &mbi, sizeof(mbi)) >= sizeof(mbi)
        && mbi.AllocationBase) {
        excBase = (uint64_t)(uintptr_t)mbi.AllocationBase;
        wchar_t wpath[MAX_PATH * 2] = {};
        if (GetModuleFileNameW((HMODULE)excBase, wpath, MAX_PATH * 2) > 0)
            wBaseToUtf8(wpath, excMod, sizeof(excMod));
    }

    // 栈回溯（≤64 帧；每帧归属模块 + rva）。
    // 锚点 = 异常上下文 ContextRecord（崩溃时刻 RIP/RSP）：从真实出错点起
    // 回溯，天然剔除报告与异常分发机械帧（writeCrashReport/crashFilter/
    // KERNELBASE/ntdll）。此前从 filter 自身帧捕获：NVIDIA 驱动线程等栈内
    // 无 fcc 帧的崩溃，可读调用栈/call chain 只剩报告机械帧（#2198）。
    // 无 ContextRecord（合成异常/--test-crash）或回溯 0 帧 → 回退
    // RtlCaptureStackBackTrace（含机械帧，保底）。
    ULONG n = 0;
    void* frames[kMaxFrames] = {};
#ifdef _M_X64
    CONTEXT* xc = ep ? ep->ContextRecord : nullptr;
    if (xc && g_vUnwind && g_lookupEntry && xc->Rip && xc->Rsp) {
        g_unwindCtx = *xc;
        uint64_t prevRsp = 0;
        for (ULONG i = 0; i < kMaxFrames; i++) {
            frames[n++] = (void*)(uintptr_t)g_unwindCtx.Rip;
            uint64_t rsp = g_unwindCtx.Rsp;
            // 栈可读性防护：后续 unwind/叶子启发式均需读 [rsp] 起栈内存
            MEMORY_BASIC_INFORMATION sm;
            if (rsp < 8 ||
                VirtualQuery((void*)(uintptr_t)rsp, &sm, sizeof(sm)) <
                    sizeof(sm) ||
                sm.State != MEM_COMMIT ||
                (sm.Protect & (PAGE_NOACCESS | PAGE_GUARD)) ||
                sm.Protect == PAGE_EXECUTE)
                break;
            DWORD64 imgBase = 0;
            PRUNTIME_FUNCTION fe =
                g_lookupEntry(g_unwindCtx.Rip, &imgBase, nullptr);
            uint64_t nextRip, nextRsp;
            if (fe) {
                // 返回值=SEH handler 地址（无 handler 的普通帧为 NULL，
                // 探针实测）——调用方上下文在更新后的 ContextRecord 里
                PVOID hd = nullptr;
                DWORD64 est = 0;
                g_vUnwind(0, imgBase, g_unwindCtx.Rip, fe, &g_unwindCtx, &hd,
                          &est, nullptr);
                nextRip = g_unwindCtx.Rip;
                nextRsp = g_unwindCtx.Rsp;
            } else {
                // 无 unwind 信息（叶子/JIT 码）：启发式 [rsp]=返回地址
                nextRip = *(uint64_t*)(uintptr_t)rsp;
                nextRsp = rsp + 8;
            }
            if (!nextRip || nextRsp <= prevRsp) break;  // 栈顶/无进展防护
            prevRsp = nextRsp;
            g_unwindCtx.Rip = nextRip;
            g_unwindCtx.Rsp = nextRsp;
        }
    }
#endif  // _M_X64
    if (n == 0 && g_captureStack)
        g_captureStack(0, (ULONG)kMaxFrames, frames, &n);
    // 帧归属模块（VirtualQuery → AllocationBase）+ 尾部无效帧修剪：
    // RtlCaptureStackBackTrace/叶子启发式在栈底之外仍会给出地址，这些地址
    // VirtualQuery 无法归属模块 → 从尾部截断连续空模块帧（中间夹杂的未知
    // 模块帧保留，原始地址输出仍有诊断价值）
    auto attributeFrames = [&](ULONG cnt) -> uint32_t {
        uint32_t frCount = 0;
        for (ULONG i = 0; i < cnt && i < kMaxFrames; i++) {
            uint64_t a = (uint64_t)(uintptr_t)frames[i];
            // #2236：采集侧剔除报告机械帧（writeCrashReport/crashFilter 自身帧）
            if ((g_wcrStart && a >= g_wcrStart && a < g_wcrStart + kWcrSpan) ||
                (g_cfStart && a >= g_cfStart && a < g_cfStart + kCfSpan))
                continue;
            uint64_t base = 0;
            char mod[40] = {};
            if (a && VirtualQuery((void*)(uintptr_t)a, &mbi, sizeof(mbi)) >= sizeof(mbi)
                && mbi.AllocationBase) {
                base = (uint64_t)(uintptr_t)mbi.AllocationBase;
                wchar_t wpath[MAX_PATH * 2] = {};
                if (GetModuleFileNameW((HMODULE)base, wpath, MAX_PATH * 2) > 0)
                    wBaseToUtf8(wpath, mod, sizeof(mod));
            }
            if (a >= base) {
                g_frAddr[frCount] = a;
                lstrcpynA(g_frMod[frCount], mod, (int)sizeof(g_frMod[0]));
                g_frIn[frCount].addr = a;
                g_frIn[frCount].rva = a - base;
                g_frIn[frCount].mod = g_frMod[frCount];
                frCount++;
            }
        }
        while (frCount > 0 && g_frMod[frCount - 1][0] == 0) frCount--;
        return frCount;
    };
    uint32_t frCount = attributeFrames(n);
    // 上下文回溯全帧无法归属（如 JIT 码崩溃且调用链全毁）→ 回退 filter
    // 自身帧捕获，保证报告可解析加载（栈含机械帧但胜于丢失）
    if (frCount == 0 && g_captureStack) {
        n = 0;
        g_captureStack(0, (ULONG)kMaxFrames, frames, &n);
        frCount = attributeFrames(n);
    }

    // 内存状态
    MEMORYSTATUSEX ms;
    ms.dwLength = sizeof(ms);
    GlobalMemoryStatusEx(&ms);

    // 当前文件快照（免锁读双缓冲活跃槽；撕裂读仅在写方并发翻转时出现，
    // 仅影响诊断展示字段，可接受）
    LONG idx = g_fileIdx;
    char hash16[17];
    char raw[280];
    for (int i = 0; i < 17; i++) hash16[i] = g_fileSnaps[idx].hash[i];
    for (int i = 0; i < 280; i++) raw[i] = g_fileSnaps[idx].raw[i];

    char timeStr[24];
    wchar_t wname[48];
    buildTimestamp(st, timeStr, sizeof(timeStr), wname, sizeof(wname) / 2, code);

    ReportInput ri;
    ri.timeStr = timeStr;
    ri.version = g_verBuf;
    ri.buildType = g_buildBuf;
    ri.osVer = g_osBuf;
    ri.excCode = code;
    ri.excAddr = addr;
    ri.excModule = excMod;
    ri.excRva = excBase ? (addr - excBase) : 0;
    ri.threadId = GetCurrentThreadId();
    ri.physAvailMb = ms.ullAvailPhys >> 20;
    ri.physTotalMb = ms.ullTotalPhys >> 20;
    ri.virtAvailMb = ms.ullAvailVirtual >> 20;
    ri.virtTotalMb = ms.ullTotalVirtual >> 20;
    ri.fileHash16 = hash16;
    ri.fileRaw = raw;
    ri.mapHash = g_mapHash;   // map 指纹（空=崩溃实例无 fcc.map）
    ri.frames = g_frIn;
    ri.frameCount = frCount;
    size_t len = buildReportText(g_reportBuf, sizeof(g_reportBuf), ri);

    wchar_t reportPath[MAX_PATH + 64];
    {
        wchar_t* p = reportPath;
        wchar_t* e = reportPath + MAX_PATH + 62;
        const wchar_t* d = g_dirW;
        while (*d && p < e) *p++ = *d++;
        if (p < e) *p++ = L'\\';
        const wchar_t* q = wname;
        while (*q && p < e) *p++ = *q++;
        const wchar_t* txt = L".txt";
        while (*txt && p < e) *p++ = *txt++;
        *p = 0;
    }
    if (!filterWriteFile(reportPath, g_reportBuf, (DWORD)len)) return;

    // 崩溃标记：首行 = 报告文件名；exe= 行 = 崩溃实例 exe 目录（归属过滤用）
    wchar_t flagPath[MAX_PATH + 32];
    {
        wchar_t* p = flagPath;
        wchar_t* e = flagPath + MAX_PATH + 30;
        const wchar_t* d = g_dirW;
        while (*d && p < e) *p++ = *d++;
        const wchar_t* t = L"\\pending.flag";
        while (*t && p < e) *p++ = *t++;
        *p = 0;
    }
    char flagBuf[1200];
    {
        char* p = flagBuf;
        char* e = flagBuf + sizeof(flagBuf) - 1;
        for (size_t nn = 0; wname[nn] && nn < 96; nn++)
            p = apChr(p, e, (char)wname[nn]);
        p = apStr(p, e, ".txt\n");
        if (g_exeDirA[0]) {
            p = apStr(p, e, "exe=");
            p = apStr(p, e, g_exeDirA);
            p = apChr(p, e, '\n');
        }
        *p = 0;
        filterWriteFile(flagPath, flagBuf, (DWORD)(p - flagBuf));
    }
}

static LONG WINAPI crashFilter(EXCEPTION_POINTERS* ep) {
    if (InterlockedExchange(&g_inFilter, 1))
        return EXCEPTION_CONTINUE_SEARCH;   // 重入（报告自身异常）→ 放弃
    __try {
        writeCrashReport(ep);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        // 红线：报告生成失败 → 静默放弃，绝不二次崩溃
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

}  // anonymous namespace

// ---- installFilter：main 极早期（backward::SignalHandling 之后调用）----
void installFilter() {
    resolveDirsReal();
    if (!g_crashDirW.empty()) {
        makeDirsFor(g_crashDirW + L"\\x");
        lstrcpynW(g_dirW, g_crashDirW.c_str(), MAX_PATH);
    }
    // exe 目录 UTF-8 预编码（filter 内零 CRT）
    if (!g_exeDirW.empty())
        wToUtf8(g_exeDirW.c_str(), g_exeDirA, sizeof(g_exeDirA), false);
    // exe 旁 map.hash 预读（正常上下文；filter 只读快照）
    if (!g_exeDirW.empty())
        readMapHashW(g_exeDirW + L"\\map.hash", g_mapHash);
    lstrcpynA(g_verBuf, FCC_VERSION_STR, sizeof(g_verBuf));
    lstrcpynA(g_buildBuf, FCC_BUILD_TYPE, sizeof(g_buildBuf));

    // 系统版本 + 栈回溯函数指针（RtlGetVersion 免 manifest 谎报）
    typedef LONG(WINAPI* RtlGetVersionFn)(PRTL_OSVERSIONINFOW);
    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    if (nt) {
        RtlGetVersionFn gv = (RtlGetVersionFn)GetProcAddress(nt, "RtlGetVersion");
        g_captureStack = (RtlCaptureStackBackTraceFn)GetProcAddress(
            nt, "RtlCaptureStackBackTrace");
#ifdef _M_X64
        g_vUnwind = (RtlVirtualUnwindFn)GetProcAddress(nt, "RtlVirtualUnwind");
        g_lookupEntry = (RtlLookupFunctionEntryFn)GetProcAddress(
            nt, "RtlLookupFunctionEntry");
#endif
        if (gv) {
            RTL_OSVERSIONINFOW vi;
            memset(&vi, 0, sizeof(vi));
            vi.dwOSVersionInfoSize = sizeof(vi);
            if (gv(&vi) == 0) {
                char* p = g_osBuf;
                char* e = g_osBuf + sizeof(g_osBuf) - 1;
                p = apStr(p, e, "Windows ");
                p = apDec(p, e, vi.dwMajorVersion);
                p = apChr(p, e, '.');
                p = apDec(p, e, vi.dwMinorVersion);
                p = apStr(p, e, " build ");
                p = apDec(p, e, vi.dwBuildNumber);
                *p = 0;
            }
        }
    }
    SetUnhandledExceptionFilter(crashFilter);
    // #2236：记录报告机械帧函数起始地址（采集侧剔除判据，编译期静态函数）
    g_wcrStart = (uintptr_t)(void *)&writeCrashReport;
    g_cfStart = (uintptr_t)(void *)&crashFilter;
}

// ============================================================================
// 纯逻辑：报告文本 / 指纹 / MAP 符号化 / JSON / DPAPI
// ============================================================================

// ---- buildReportText：filter 与测试同源（纯函数、无内核调用）----
size_t buildReportText(char* buf, size_t cap, const ReportInput& in) {
    if (!buf || cap == 0) return 0;
    char* p = buf;
    char* e = buf + cap - 1;
    auto modField = [&](const char* mod, uint64_t rva) {
        if (mod && mod[0]) {
            p = apStr(p, e, mod);
            p = apStr(p, e, "+");
            p = apHex(p, e, rva, 8);
        } else {
            p = apStr(p, e, "(unknown)");
        }
    };    p = apStr(p, e, "=== fcc crash report ===\n");
    p = apStr(p, e, "time: ");     p = apStr(p, e, in.timeStr);   p = apChr(p, e, '\n');
    p = apStr(p, e, "version: ");  p = apStr(p, e, in.version);   p = apChr(p, e, '\n');
    p = apStr(p, e, "build: ");    p = apStr(p, e, in.buildType); p = apChr(p, e, '\n');
    p = apStr(p, e, "os: ");       p = apStr(p, e, in.osVer);     p = apChr(p, e, '\n');
    p = apStr(p, e, "exc_code: "); p = apHex(p, e, in.excCode, 8); p = apChr(p, e, '\n');
    p = apStr(p, e, "exc_addr: "); p = apHex(p, e, in.excAddr, 16); p = apChr(p, e, '\n');
    p = apStr(p, e, "exc_module: "); modField(in.excModule, in.excRva); p = apChr(p, e, '\n');
    p = apStr(p, e, "thread: ");   p = apDec(p, e, in.threadId);  p = apChr(p, e, '\n');
    p = apStr(p, e, "mem_phys_mb: ");
    p = apDec(p, e, in.physAvailMb); p = apChr(p, e, '/');
    p = apDec(p, e, in.physTotalMb); p = apChr(p, e, '\n');
    p = apStr(p, e, "mem_virt_mb: ");
    p = apDec(p, e, in.virtAvailMb); p = apChr(p, e, '/');
    p = apDec(p, e, in.virtTotalMb); p = apChr(p, e, '\n');
    p = apStr(p, e, "file_hash: "); p = apStr(p, e, in.fileHash16); p = apChr(p, e, '\n');
    p = apStr(p, e, "file_raw: ");  p = apStr(p, e, in.fileRaw);   p = apChr(p, e, '\n');
    p = apStr(p, e, "map_hash: ");  p = apStr(p, e, in.mapHash ? in.mapHash : "");
    p = apChr(p, e, '\n');
    p = apStr(p, e, "stack:\n");
    for (uint32_t i = 0; i < in.frameCount && i < kMaxFrames; i++) {
        const StackFrameInput& f = in.frames[i];
        p = apChr(p, e, ' ');
        if (i < 10) p = apChr(p, e, ' ');
        p = apDec(p, e, i);
        p = apStr(p, e, ": ");
        if (f.mod && f.mod[0]) {
            p = apStr(p, e, f.mod);
            p = apStr(p, e, "+");
            p = apHex(p, e, f.rva, 8);
        } else {
            p = apHex(p, e, f.addr, 16);   // 模块未识别 → 原始地址（诊断价值优先）
        }
        p = apChr(p, e, '\n');
    }
    p = apStr(p, e, "=== end ===\n");
    *p = 0;
    return (size_t)(p - buf);
}

void sha256(const void* data, size_t len, uint8_t out[32]) {
    Sha256 h;
    h.update(data, len);
    h.final(out);
}

void stackFingerprint(const std::string& rawStackText, uint8_t fpOut[16]) {
    uint8_t d[32];
    sha256(rawStackText.data(), rawStackText.size(), d);
    memcpy(fpOut, d, 16);
}

namespace {

bool isHexDigitChar(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
           (c >= 'A' && c <= 'F');
}

// "Publics by Value" 符号行：` sect:off  name  Rva+Base [flags] [file]`
// [ls, le) 半开区间解析（免逐行 substr，27MB map 数十万行）
bool parseOneMapLine(const char* ls, const char* le, uint64_t& va,
                     std::string& name) {
    const char* p = ls;
    while (p < le && (*p == ' ' || *p == '\t')) p++;
    for (int h = 0; h < 4; h++)
        if (p + h >= le || !isHexDigitChar(p[h])) return false;
    if (p + 4 >= le || p[4] != ':') return false;
    p += 5;
    for (int o = 0; o < 8; o++)
        if (p + o >= le || !isHexDigitChar(p[o])) return false;
    p += 8;
    while (p < le && (*p == ' ' || *p == '\t')) p++;
    const char* ns = p;
    while (p < le && *p != ' ' && *p != '\t') p++;
    if (p == ns) return false;
    const char* ne = p;
    while (p < le && (*p == ' ' || *p == '\t')) p++;
    const char* vs = p;
    while (p < le && isHexDigitChar(*p)) p++;
    if (p - vs < 8 || p - vs > 16) return false;
    va = 0;
    for (const char* k = vs; k < p; k++) {
        char c = *k;
        int d = c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10;
        va = (va << 4) | (uint64_t)d;
    }
    name.assign(ns, (size_t)(ne - ns));
    return true;
}

// 行内子串查找（头两行可能在任意空白位置）
bool lineContains(const char* ls, const char* le, const char* needle) {
    size_t nl = strlen(needle);
    if (nl == 0 || (size_t)(le - ls) < nl) return false;
    for (const char* p = ls; p + nl <= le; p++)
        if (memcmp(p, needle, nl) == 0) return true;
    return false;
}

}  // anonymous namespace

bool parseMapSymbols(const std::string& mapText, std::vector<MapSym>& out) {
    out.clear();
    if (mapText.empty()) return false;
    uint64_t prefBase = 0;
    bool havePref = false;
    bool inPublics = false;
    const char* base = mapText.data();
    const char* end = base + mapText.size();
    const char* pos = base;
    while (pos <= end) {
        const char* eol =
            (const char*)memchr(pos, '\n', (size_t)(end - pos));
        if (!eol) eol = end;
        const char* ls = pos;
        const char* le = eol;
        if (le > ls && le[-1] == '\r') le--;
        if (!havePref && lineContains(ls, le, "Preferred load address is")) {
            // 行尾连续 hex 尾巴 = 基址（与 strtoull(尾串) 等价）
            const char* hs = le;
            while (hs > ls && isHexDigitChar(hs[-1])) hs--;
            if (hs < le && hs > ls && !isHexDigitChar(hs[-1])) {
                uint64_t v = 0;
                for (const char* k = hs; k < le; k++) {
                    char c = *k;
                    int d = c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10;
                    v = (v << 4) | (uint64_t)d;
                }
                prefBase = v;
                havePref = true;
            }
        }
        if (lineContains(ls, le, "Publics by Value")) inPublics = true;
        if (inPublics && havePref) {
            uint64_t va = 0;
            std::string name;
            if (parseOneMapLine(ls, le, va, name)) {
                // $LN../$T1/$pdata.. 编译器标签遮蔽真实函数符号 — 与
                // scripts/crash_to_callstack.py 默认行为一致过滤
                if (name.empty() || name[0] != '$') {
                    if (va >= prefBase && va - prefBase >= 0x1000) {
                        MapSym s;
                        s.rva = va - prefBase;
                        s.name = std::move(name);
                        out.push_back(std::move(s));
                    }
                }
            }
        }
        if (eol == end) break;
        pos = eol + 1;
    }
    if (out.empty()) return false;
    std::sort(out.begin(), out.end(),
              [](const MapSym& a, const MapSym& b) { return a.rva < b.rva; });
    return true;
}

bool lookupSymbol(const std::vector<MapSym>& sorted, uint64_t rva,
                  std::string& out) {
    if (sorted.empty() || rva < sorted.front().rva) return false;
    size_t lo = 0, hi = sorted.size();
    while (lo + 1 < hi) {
        size_t mid = (lo + hi) / 2;
        if (sorted[mid].rva <= rva) lo = mid;
        else hi = mid;
    }
    char off[32];
    snprintf(off, sizeof(off), "+0x%llx",
             (unsigned long long)(rva - sorted[lo].rva));
    out = sorted[lo].name + off;
    return true;
}

// MSVC 修饰名 → 人类可读名（dbghelp UnDecorateSymbolName, NAME_ONLY）。
// 非修饰名/失败原样返回。dbghelp 动态加载（单测二进制不链 dbghelp.lib，
// 且宿主进程可能尚未加载它）。调用点: startup 符号化（主线程）— dbghelp
// 非线程安全, 互斥锁内调用 + 结果缓存。
std::string demangleMsvc(const std::string& decorated) {
    if (decorated.empty() || decorated[0] != '?') return decorated;
    using UnDecorateFn = DWORD(WINAPI*)(PCSTR, PSTR, DWORD, DWORD);
    static UnDecorateFn s_fn = []() -> UnDecorateFn {
        HMODULE h = GetModuleHandleW(L"dbghelp.dll");
        if (!h) h = LoadLibraryW(L"dbghelp.dll");
        return h ? (UnDecorateFn)GetProcAddress(h, "UnDecorateSymbolName")
                 : nullptr;
    }();
    static std::mutex s_mx;
    static std::unordered_map<std::string, std::string> s_cache;
    std::lock_guard<std::mutex> lk(s_mx);
    auto it = s_cache.find(decorated);
    if (it != s_cache.end()) return it->second;
    std::string out = decorated;
    if (s_fn) {
        char buf[1024];
        if (s_fn(decorated.c_str(), buf, sizeof(buf), UNDNAME_NAME_ONLY) > 0)
            out = buf;
    }
    s_cache.emplace(decorated, out);
    return out;
}

bool parseIssueUrl(const std::string& json, std::string& url) {
    try {
        nlohmann::json j = nlohmann::json::parse(json);
        if (!j.is_object() || !j.contains("html_url") ||
            !j["html_url"].is_string())
            return false;
        url = j["html_url"].get<std::string>();
        return !url.empty();
    } catch (...) {
        return false;
    }
}

bool protectToken(const std::string& pat, std::string& outBlob) {
    DATA_BLOB in, out;
    in.pbData = (BYTE*)pat.data();
    in.cbData = (DWORD)pat.size();
    out.pbData = nullptr;
    out.cbData = 0;
    if (!CryptProtectData(&in, L"fcc-gh-token", nullptr, nullptr, nullptr,
                          CRYPTPROTECT_UI_FORBIDDEN, &out))
        return false;
    outBlob.assign((const char*)out.pbData, out.cbData);
    LocalFree(out.pbData);
    return true;
}

bool unprotectToken(const std::string& blob, std::string& outPat) {
    DATA_BLOB in, out;
    in.pbData = (BYTE*)blob.data();
    in.cbData = (DWORD)blob.size();
    out.pbData = nullptr;
    out.cbData = 0;
    if (!CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr,
                            CRYPTPROTECT_UI_FORBIDDEN, &out))
        return false;
    outPat.assign((const char*)out.pbData, out.cbData);
    LocalFree(out.pbData);
    return true;
}

// ============================================================================
// 文件与 token 存取（token 绝不写日志）
// ============================================================================
namespace {

bool readFileAllW(const std::wstring& path, std::string& out,
                  size_t maxLen = 1024 * 1024) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    out.clear();
    char buf[8192];
    DWORD got = 0;
    for (;;) {
        if (!ReadFile(f, buf, sizeof(buf), &got, nullptr)) { CloseHandle(f); return false; }
        if (got == 0) break;
        out.append(buf, got);
        if (out.size() > maxLen) { CloseHandle(f); return false; }
    }
    CloseHandle(f);
    return true;
}

bool writeFileAllW(const std::wstring& path, const void* data, size_t len) {
    makeDirsFor(path);
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD wrote = 0;
    BOOL ok = WriteFile(f, data, (DWORD)len, &wrote, nullptr) && wrote == len;
    CloseHandle(f);
    return ok == TRUE;
}

bool loadToken(std::string& pat) {
    std::string blob;
    if (!readFileAllW(tokenPathW(), blob)) return false;
    return unprotectToken(blob, pat);
}

bool saveToken(const std::string& pat) {
    if (pat.size() < 20 || pat.size() > 4096) return false;
    std::string blob;
    if (!protectToken(pat, blob)) return false;
    return writeFileAllW(tokenPathW(), blob.data(), blob.size());
}

void clearTokenFile() { DeleteFileW(tokenPathW().c_str()); }

bool tokenConfigured() {
    return GetFileAttributesW(tokenPathW().c_str()) != INVALID_FILE_ATTRIBUTES;
}

}  // anonymous namespace

// ============================================================================
// 待提交报告状态 + 加载/符号化 + 提交 + 加星检测
// ============================================================================
enum class SubmitState { Idle, Submitting, Ok, Dup, Failed };
enum class StarState { Unknown, Checking, Starred, NotStarred, Failed, NeedToken };

const char* submitStateName(SubmitState s) {
    switch (s) {
    case SubmitState::Idle: return "IDLE";
    case SubmitState::Submitting: return "SUBMITTING";
    case SubmitState::Ok: return "OK";
    case SubmitState::Dup: return "DUP";
    case SubmitState::Failed: return "FAILED";
    }
    return "IDLE";
}

const char* starStateName(StarState s) {
    switch (s) {
    case StarState::Unknown: return "UNKNOWN";
    case StarState::Checking: return "CHECKING";
    case StarState::Starred: return "STARRED";
    case StarState::NotStarred: return "NOT_STARRED";
    case StarState::Failed: return "FAILED";
    case StarState::NeedToken: return "NEED_TOKEN";
    }
    return "UNKNOWN";
}

struct Pending {
    bool has = false;
    std::string fileName;     // 报告 .txt 名（Env 展示；不含内容）
    std::string rawText;      // 原始报告全文（含 file_raw 行）
    std::string symText;      // 符号化后全文（预览/提交体基础）
    std::string rawStack;     // "mod+rva\n" 行（指纹源；与符号化无关→稳定）
    std::string mapHash;      // 报告 map_hash 行（空=崩溃实例无 map）
    std::string timeStr;
    std::string excCode;
    std::string stackFirst;
};

std::mutex g_stMx;                 // Pending / SubmitState / StarState 守卫
Pending g_pending;
SubmitState g_submitState = SubmitState::Idle;
StarState g_starState = StarState::Unknown;
std::string g_lastReportName;      // Env：最近加载/提交报告名
std::string g_lastBody;            // 测试断言用：最近提交体
std::string g_lastTitle;           // 测试断言用：最近提交标题
int g_mockIssueSeq = 1;

// pay 回调（生产=pay_stub；CRASH_TESTS 注入）
bool (*g_issuePay)(const char*, const uint8_t*) = nullptr;
void (*g_starPay)(bool) = nullptr;

#ifdef CRASH_TESTS
const char* (*g_testHttp)(const char* url, int& statusOut) = nullptr;
#endif

namespace {

std::string toLowerAsciiStr(std::string s) {
    for (auto& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

// 当前实例 exe 目录 UTF-8
std::string exeDirUtf8() {
    std::wstring w = exeDirW();
    if (w.empty()) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(),
                                nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::string();
    std::string out(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &out[0], n,
                        nullptr, nullptr);
    return out;
}

// 归属行比对：空行 = 无归属信息 → 匹配；否则与当前 exe 目录比对
// （大小写不敏感；非 ASCII 字节精确比对）
bool exeDirLineMatches(const std::string& exeLine) {
    if (exeLine.empty()) return true;
    std::string cur = toLowerAsciiStr(exeDirUtf8());
    if (cur.empty()) return true;
    return cur == toLowerAsciiStr(exeLine);
}

// 栈行解析：[空格*]帧号(1-3位数字)": "token。
// 兼容 buildReportText 的对齐输出（帧<10 双空格 / >=10 单空格）与
// 任意前导空格变体；其余格式（无帧号/无": "/空 token）一律拒绝。
// #2236：已符号化行 " N: mod+rva -> sym" 取 " -> " 前段 — 写回文件重解析
// 时指纹 token 仍 = 原始 mod+rva（指纹稳定、加载/提交流程幂等）。
static bool parseStackLineToken(const std::string& line, std::string& tok) {
    size_t i = 0;
    while (i < line.size() && line[i] == ' ') i++;
    size_t d = i;
    while (d < line.size() && d - i < 3 && isdigit((unsigned char)line[d])) d++;
    if (d == i || line.compare(d, 2, ": ") != 0) return false;
    tok = line.substr(d + 2);
    size_t arrow = tok.find(" -> ");
    if (arrow != std::string::npos) tok.resize(arrow);
    return !tok.empty();
}

bool parseReportText(const std::string& raw, Pending& p) {
    p.rawText = raw;
    p.rawStack.clear();
    p.timeStr.clear();
    p.excCode.clear();
    p.stackFirst.clear();
    bool haveExc = false;
    size_t pos = 0;
    while (pos <= raw.size()) {
        size_t eol = raw.find('\n', pos);
        if (eol == std::string::npos) eol = raw.size();
        std::string line = raw.substr(pos, eol - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("exc_code: ", 0) == 0) {
            p.excCode = line.substr(10);
            haveExc = true;
        } else if (line.rfind("time: ", 0) == 0) {
            p.timeStr = line.substr(6);
        } else if (line.rfind("map_hash: ", 0) == 0) {
            p.mapHash = line.substr(10);   // 空=崩溃实例无 map.hash
        } else {
            std::string tok;
            if (parseStackLineToken(line, tok) &&
                tok.find(' ') == std::string::npos &&
                tok.find('+') != std::string::npos) {
                p.rawStack += tok;
                p.rawStack += '\n';
                if (p.stackFirst.empty()) p.stackFirst = tok;
            }
        }
        if (eol == raw.size()) break;
        pos = eol + 1;
    }
    return haveExc && !p.excCode.empty() && !p.rawStack.empty();
}

namespace {
// "mangled+0xoff" → (mangled, "+0xoff")；后缀非纯 hex 不拆（修饰名中
// 可能含 '+'，仅认可恰好位于串尾且其后全为 hex 的拆分点）
bool splitSymOffset(const std::string& sym, std::string& name,
                    std::string& off) {
    size_t pl = sym.rfind("+0x");
    if (pl == std::string::npos) return false;
    for (size_t i = pl + 3; i < sym.size(); i++)
        if (!isHexDigitChar(sym[i])) return false;
    name = sym.substr(0, pl);
    off = sym.substr(pl);
    return true;
}

// #2236（消息#10502）安装端归档闭环：构建期 gen_map_hash.cmake 只给开发树
// 留 crash\maps\<指纹>.map（#2198）；升级安装覆盖 exe 旁 fcc.map 后，旧报告
// 的 map_hash 便永久失配。启动时把「当前构建指纹 + fcc.map」按指纹名落一份进
// crash\maps\ → 下次升级后本构建的报告仍可从符号化归档回退取回（#2230 铁律
// 「现存报告引用的指纹永不删」负责生命周期）。幂等：目标已存在则跳过。
void archiveCurrentMap() {
    if (crashDirW().empty() || exeDirW().empty()) return;
    std::string mh;
    if (!readFileAllW(exeDirW() + L"\\map.hash", mh, 64)) return;  // 空文件=无 map 构建
    std::string h;
    for (char c : mh) {
        if (c == '\n' || c == '\r' || c == ' ') continue;
        if (!isHexDigitChar(c)) return;   // 垃圾内容 → 放弃
        h += (char)tolower((unsigned char)c);
    }
    if (h.size() != 16) return;
    std::wstring dst = crashDirW() + L"\\maps\\";
    for (char c : h) dst += (wchar_t)c;
    dst += L".map";
    if (GetFileAttributesW(dst.c_str()) != INVALID_FILE_ATTRIBUTES) return;
    std::string mapText;
    if (!readFileAllW(exeDirW() + L"\\fcc.map", mapText, 32u * 1024 * 1024))
        return;
    if (mapText.empty()) return;
    if (writeFileAllW(dst, mapText.data(), mapText.size()))
        LOGI("[crash] startup archived current map: %s\n", h.c_str());
}

// #2236（消息#10502）启动符号化写回：崩溃 filter 落盘只有模块+RVA（红线：
// 零 CRT/零堆，崩溃上下文不能解析 27MB map），符号化结果过去只在弹窗/issue
// 提交体可见 — 现同步写回 txt 本体。只处理无既有标注的文件（幂等）；符号化
// 有真实命中（含 " -> " 标注行）才写回 — 指纹失配/无自有帧的报告保持原样
// （宁缺毋错，note 只进弹窗不进文件）。在 loadPendingAndSymbolize 之后执行：
// pending 内存状态（含指纹）基于原始文本计算，写回不影响本次提交流程。
void symbolizeReportsOnDisk() {
    const std::wstring& dir = crashDirW();
    if (dir.empty()) return;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*.txt").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    std::vector<std::wstring> names;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
            names.push_back(fd.cFileName);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    int done = 0;
    for (const auto& nm : names) {
        std::string raw;
        if (!readFileAllW(dir + L"\\" + nm, raw, 256 * 1024)) continue;
        if (raw.find(" -> ") != std::string::npos) continue;  // 已标注 → 跳过（幂等）
        // 报告头部 map_hash 行（16 hex；空 = 走 symbolizeText 免校验兼容路径）
        std::string mapHash;
        {
            size_t pos = 0;
            while (pos + 10 <= raw.size()) {
                size_t eol = raw.find('\n', pos);
                if (eol == std::string::npos) eol = raw.size();
                if (raw.compare(pos, 10, "map_hash: ") == 0) {
                    mapHash = raw.substr(pos + 10, eol - pos - 10);
                    if (!mapHash.empty() && mapHash.back() == '\r')
                        mapHash.pop_back();
                    break;
                }
                if (eol == raw.size()) break;
                pos = eol + 1;
            }
        }
        std::string sym = symbolizeText(raw, mapHash);
        if (sym.find(" -> ") == std::string::npos) continue;   // 无命中 → 原样保留
        if (writeFileAllW(dir + L"\\" + nm, sym.data(), sym.size())) done++;
    }
    if (done) LOGI("[crash] startup symbolize write-back: %d report file(s)\n", done);
}
}  // anonymous namespace

void loadPendingAndSymbolize() {
    std::lock_guard<std::mutex> lk(g_stMx);
    g_pending = Pending();
    const std::wstring& dir = crashDirW();
    if (dir.empty()) return;
    std::string flagText;
    if (!readFileAllW(dir + L"\\pending.flag", flagText)) return;
    // 首行 = 报告文件名；后续 "exe=<目录>" = 崩溃实例归属
    std::string nameA, exeLine;
    {
        size_t pos = 0;
        bool gotName = false;
        while (pos <= flagText.size()) {
            size_t eol = flagText.find('\n', pos);
            if (eol == std::string::npos) eol = flagText.size();
            std::string line = flagText.substr(pos, eol - pos);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (!line.empty()) {
                if (!gotName) {
                    // 首行 = 报告文件名（容错尾随空白）
                    while (!line.empty() &&
                           (line.back() == '\r' || line.back() == ' '))
                        line.pop_back();
                    nameA = line;
                    gotName = true;
                } else if (line.rfind("exe=", 0) == 0 &&
                           exeLine.empty()) {
                    exeLine = line.substr(4);
                    if (exeLine.size() > 1024) exeLine.resize(1024);
                }
            }
            if (eol == flagText.size()) break;
            pos = eol + 1;
        }
    }
    // 名字校验（防目录穿越/垃圾内容）
    if (nameA.empty() || nameA.size() > 96 ||
        nameA.find('\\') != std::string::npos ||
        nameA.find('/') != std::string::npos ||
        nameA.find("..") != std::string::npos) {
        LOGW("[crash] 待提交标记损坏(名字非法)，忽略: %.60s\n",
             nameA.c_str());
        return;
    }
    // 非本实例的崩溃不加载，保留标记给归属实例
    if (!exeDirLineMatches(exeLine)) {
        LOGI("[crash] 待提交报告归属其他实例，跳过\n");
        return;
    }
    std::string raw;
    std::wstring pathW;
    pathW.reserve(dir.size() + nameA.size() + 8);
    pathW = dir + L"\\";
    for (char c : nameA)
        if ((unsigned char)c < 128) pathW += (wchar_t)(unsigned char)c;
        else return;   // 非 ASCII 文件名（时间戳+hex 不可能）→ 拒绝
    if (!readFileAllW(pathW, raw)) {
        // 容错：旧/异构标记缺扩展名 → 补 .txt 重试一次
        if (nameA.size() < 4 || nameA.compare(nameA.size() - 4, 4, ".txt") != 0) {
            pathW += L".txt";
            if (!readFileAllW(pathW, raw)) {
                LOGW("[crash] 待提交报告文件缺失: %s\n", nameA.c_str());
                return;
            }
        } else {
            LOGW("[crash] 待提交报告文件缺失: %s\n", nameA.c_str());
            return;
        }
    }
    if (raw.size() > 256 * 1024) {
        LOGW("[crash] 待提交报告过大(%zu bytes)，忽略\n", raw.size());
        return;
    }
    Pending p;
    p.fileName = nameA;
    if (!parseReportText(raw, p)) {
        LOGW("[crash] 待提交报告解析失败(缺 exc_code/栈行): %s\n",
             nameA.c_str());
        return;
    }
    p.symText = symbolizeText(raw, p.mapHash);
    p.has = true;
    g_pending = p;
    g_lastReportName = nameA;
    LOGI("[crash] 检测到待提交崩溃报告: %s\n", nameA.c_str());
}

void clearPendingMarker() {
    DeleteFileW((crashDirW() + L"\\pending.flag").c_str());
}

// 现存报告(.txt, crash+wd_ 两家族)引用的 map 指纹集合 — 归档裁剪的
// 保留依据。指纹格式=16 hex（buildReportText 的 map_hash 行 / wd_ 报告
// 同款头部）；空指纹（无 map 构建）与垃圾内容忽略。
static void collectReferencedMapHashes(const std::wstring& dir,
                                       std::vector<std::string>& out) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*.txt").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::string text;
        // 上限与 loadPendingAndSymbolize 的报告尺寸约束一致（wd_ 报告
        // 带 [log tail] 可达数十 KB；map_hash 行位于 stack 前的头部）
        if (!readFileAllW(dir + L"\\" + fd.cFileName, text, 256 * 1024))
            continue;
        size_t pos = 0;
        while (pos + 10 <= text.size()) {
            size_t eol = text.find('\n', pos);
            if (eol == std::string::npos) eol = text.size();
            if (text.compare(pos, 10, "map_hash: ") == 0) {
                std::string v = text.substr(pos + 10, eol - pos - 10);
                if (!v.empty() && v.back() == '\r') v.pop_back();
                if (v.size() == 16) {
                    bool hex = true;
                    for (char c : v)
                        if (!isHexDigitChar(c)) { hex = false; break; }
                    if (hex) out.push_back(v);
                }
                break;   // 每份报告仅一行 map_hash（头部）
            }
            if (eol == text.size()) break;
            pos = eol + 1;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

// 归档 map 清理（独立于报告裁剪：无 .txt 也要执行）。构建期归档
// crash\maps\<hash>.map（gen_map_hash.cmake 每次重链自动留存）。
// #2230: 现存报告引用的指纹归档永不删 — 报告在 → 其所属构建的 map
// 必在，符号化归档回退（symbolizeText/crash_to_callstack.py）永不落空。
// 此前纯 mtime 留 kKeepMaps(5) 份：并行高频重链下几小时即冲光，留存
// 报告（kKeepReports=10 份）反而永远失配。未引用的按 mtime 保留最新
// kKeepMaps 份兜底（名字=指纹不可字典序，用 ftLastWriteTime）；
// startup 中符号化先于本函数，pending 报告的 map 必然还在。
static void pruneArchivedMaps(const std::wstring& dir) {
    std::wstring mdir = dir + L"\\maps";
    WIN32_FIND_DATAW md;
    HANDLE hm = FindFirstFileW((mdir + L"\\*.map").c_str(), &md);
    if (hm == INVALID_HANDLE_VALUE) return;
    std::vector<std::string> refs;
    collectReferencedMapHashes(dir, refs);
    struct MapEnt {
        std::wstring name;
        FILETIME ft;
        bool referenced;
    };
    std::vector<MapEnt> ents;
    do {
        if (md.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        MapEnt e{md.cFileName, md.ftLastWriteTime, false};
        // 归档名 = <指纹16hex>.map（小写）；其余形态(遗留/垃圾)视作未引用
        std::string stem;
        for (wchar_t c : e.name) {
            if (c == L'.') break;
            if (c < 128) stem += (char)tolower((int)c);
        }
        for (const std::string& r : refs)
            if (r == stem) { e.referenced = true; break; }
        ents.push_back(std::move(e));
    } while (FindNextFileW(hm, &md));
    FindClose(hm);
    // 未引用者按 mtime 从旧到新排序，超出 kKeepMaps 份的删除
    auto ftLess = [](const FILETIME& a, const FILETIME& b) {
        if (a.dwHighDateTime != b.dwHighDateTime)
            return a.dwHighDateTime < b.dwHighDateTime;
        return a.dwLowDateTime < b.dwLowDateTime;
    };
    std::vector<MapEnt*> unref;
    for (auto& e : ents)
        if (!e.referenced) unref.push_back(&e);
    if (unref.size() <= (size_t)kKeepMaps) return;
    std::sort(unref.begin(), unref.end(),
              [&](const MapEnt* a, const MapEnt* b) { return ftLess(a->ft, b->ft); });
    size_t del = unref.size() - (size_t)kKeepMaps;
    for (size_t i = 0; i < del; i++)
        DeleteFileW((mdir + L"\\" + unref[i]->name).c_str());
}

// 保留最近 kKeepReports 份 .txt（文件名字典序=时间序）；wd_ 卡死报告与
// 崩溃报告分家族各保留（互不挤占）
void pruneOldReports() {
    const std::wstring& dir = crashDirW();
    if (dir.empty()) return;
    pruneArchivedMaps(dir);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*.txt").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    std::vector<std::wstring> names;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
            names.push_back(fd.cFileName);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    // 分家族各保留 kKeepReports 份：wd_*(看门狗卡死报告)字典序恒排在
    // 崩溃报告(20*)之后，混排裁剪会把真实崩溃报告全部挤出（#2198）
    std::vector<std::wstring> crashNames, stallNames;
    for (auto& nm : names)
        (nm.rfind(L"wd_", 0) == 0 ? stallNames : crashNames)
            .push_back(std::move(nm));
    auto trim = [&](std::vector<std::wstring>& v) {
        if (v.size() <= (size_t)kKeepReports) return;
        std::sort(v.begin(), v.end());
        size_t del = v.size() - (size_t)kKeepReports;
        for (size_t i = 0; i < del; i++)
            DeleteFileW((dir + L"\\" + v[i]).c_str());
    };
    trim(crashNames);
    trim(stallNames);
}

// 脱敏(预览与提交体同源):
//  * 行内 Windows 路径(盘符:\ 或 UNC \\)整体替换为 "(.扩展名)"(无合理
//    扩展名则 "(path)") — 路径起点后吃除引号/圆括号外的全部字符(含
//    空格与中文文件名), 终点=引号/圆括号/行尾
//  * file_raw 行: 默认同样只留扩展名; 勾选附原始名(attachRaw)时保留
std::string applyPrivacy(const std::string& text, bool attachRaw) {
    auto scrubLine = [&](const std::string& line) -> std::string {
        std::string out;
        out.reserve(line.size());
        size_t i = 0;
        while (i < line.size()) {
            bool isPath = false;
            bool prevAlpha =
                i > 0 && isalpha((unsigned char)line[i - 1]);
            if (!prevAlpha && i + 2 < line.size() &&
                ((line[i] >= 'A' && line[i] <= 'Z') ||
                 (line[i] >= 'a' && line[i] <= 'z')) &&
                line[i + 1] == ':' &&
                (line[i + 2] == '\\' || line[i + 2] == '/')) {
                isPath = true;   // 盘符绝对路径(单字母, 排除 https:// 等 scheme)
            } else if (i == 0 && line.size() > 1 && line[0] == '\\' &&
                       line[1] == '\\') {
                isPath = true;   // UNC(仅行首, 避免误吞转义)
            }
            if (!isPath) {
                out += line[i];
                i++;
                continue;
            }
            size_t end = i;
            while (end < line.size() && line[end] != '"' && line[end] != '\'' &&
                   line[end] != '(' && line[end] != ')')
                end++;
            size_t adj = end;   // 剥尾部粘连标点
            while (adj > i && (line[adj - 1] == ',' || line[adj - 1] == ';' ||
                               line[adj - 1] == ':' || line[adj - 1] == ']'))
                adj--;
            std::string path = line.substr(i, adj - i);
            size_t dot = path.rfind('.');
            size_t slash = path.find_last_of("\\/");
            std::string repl = "(path)";
            if (dot != std::string::npos && dot > slash && dot + 1 < path.size()) {
                std::string ext = path.substr(dot + 1);
                bool okExt = ext.size() <= 8 && !ext.empty();
                for (char c : ext)
                    if (!isalnum((unsigned char)c)) { okExt = false; break; }
                if (okExt) repl = "(." + ext + ")";
            }
            out += repl;
            for (size_t k = adj; k < end; k++) out += line[k];
            i = end;
        }
        return out;
    };
    std::string out;
    out.reserve(text.size());
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t eol = text.find('\n', pos);
        if (eol == std::string::npos) eol = text.size();
        std::string line = text.substr(pos, eol - pos);
        if (line.rfind("file_raw: ", 0) == 0) {
            if (attachRaw) {
                out += line;
            } else {
                std::string raw = line.substr(9);
                size_t dot = raw.rfind('.');
                std::string ext = (dot != std::string::npos && dot + 1 < raw.size() &&
                                   raw.size() - dot - 1 <= 8)
                                      ? raw.substr(dot + 1)
                                      : std::string();
                bool okExt = !ext.empty();
                for (char c : ext)
                    if (!isalnum((unsigned char)c)) { okExt = false; break; }
                out += okExt ? "file_raw: (." + ext + ")" : "file_raw: (hidden)";
            }
            out += '\n';
        } else {
            out += scrubLine(line);
            out += '\n';
        }
        if (eol == text.size()) break;
        pos = eol + 1;
    }
    return out;
}

std::string buildSubmitBody(const std::string& symText, bool attachRaw,
                            const std::string& note) {
    std::string body = applyPrivacy(symText, attachRaw);
    body += "\n---- user note ----\n";
    body += note.empty() ? "(none)" : note;
    body += "\n";
    return body;
}

// ---- http 抽象（生产 net:: / 测试注入）----
struct SimpleResp {
    bool transport = false;   // false = 传输层失败
    int status = 0;
    std::string body;
};

SimpleResp httpDo(const std::string& url, const std::string& auth,
                  const std::string& body) {
    SimpleResp r;
#ifdef CRASH_TESTS
    if (g_testHttp) {
        const char* b = g_testHttp(url.c_str(), r.status);
        if (b) {
            r.transport = true;
            r.body = b;
        }
        return r;
    }
#endif
    net::HttpHeaders hdrs{{"Accept", "application/vnd.github+json"}};
    if (!auth.empty()) hdrs.push_back({"Authorization", auth});
    net::HttpResult res = body.empty() ? net::get(url, hdrs, kHttpTimeoutMs)
                                       : net::post(url, body, hdrs, kHttpTimeoutMs);
    if (res.err != 0) return r;
    r.transport = true;
    r.status = (int)res.status;
    r.body = std::move(res.body);
    return r;
}

void setSubmitState(SubmitState s) {
    std::lock_guard<std::mutex> lk(g_stMx);
    g_submitState = s;
}

void setStarState(StarState s) {
    std::lock_guard<std::mutex> lk(g_stMx);
    g_starState = s;
}

// ---- 提交（worker 线程 / 测试线程共用；网络仅在此处，主线程禁入）----
void runSubmitLocked(bool attachRaw, const std::string& note) {
    Pending p;
    {
        std::lock_guard<std::mutex> lk(g_stMx);
        if (!g_pending.has || g_submitState == SubmitState::Submitting) return;
        p = g_pending;
        g_submitState = SubmitState::Submitting;
    }
    LOGI("[crash] 开始提交崩溃报告 %s\n", p.fileName.c_str());

    std::string title =
        std::string("[crash] ") + FCC_VERSION_STR + " " + p.excCode;
    std::string body = buildSubmitBody(p.symText, attachRaw, note);
    {
        std::lock_guard<std::mutex> lk(g_stMx);
        g_lastBody = body;
        g_lastTitle = title;
    }

    std::string url;
    if (mockIssueEnabled()) {
        // 演练模式：假 201（不联网不校验 token）
        char n[16];
        snprintf(n, sizeof(n), "%d", g_mockIssueSeq++);
        url = std::string(kRepoPage) + "/issues/mock-" + n;
    } else {
        std::string pat;
        if (!loadToken(pat)) {
            setSubmitState(SubmitState::Failed);
            LOGW("[crash] 提交失败: 无 token\n");
            return;
        }
        std::string payload;
        try {
            nlohmann::json j;
            j["title"] = title;
            j["body"] = body;
            payload = j.dump();
        } catch (...) {
            setSubmitState(SubmitState::Failed);
            return;
        }
        SimpleResp r = httpDo(kIssuesUrl, "token " + pat, payload);
        if (!r.transport || r.status != 201) {
            setSubmitState(SubmitState::Failed);
            LOGW("[crash] issue 创建失败: transport=%d status=%d\n",
                 (int)r.transport, r.status);
            return;
        }
        if (!parseIssueUrl(r.body, url)) {
            setSubmitState(SubmitState::Failed);
            LOGW("[crash] 201 响应解析 html_url 失败\n");
            return;
        }
    }

    // 栈指纹 → 密文核账（同 fp 已奖励 → false → DUP 提示）
    uint8_t fp[16];
    stackFingerprint(p.rawStack, fp);
    bool accepted = g_issuePay ? g_issuePay(url.c_str(), fp) : false;
    if (accepted) {
        clearPendingMarker();
        std::lock_guard<std::mutex> lk(g_stMx);
        g_pending.has = false;
        g_submitState = SubmitState::Ok;
        LOGI("[crash] 提交成功并获奖励\n");
    } else {
        setSubmitState(SubmitState::Dup);
        LOGI("[crash] 提交成功但栈指纹已奖励过，拒绝重复\n");
    }
}

// ---- 加星检测（worker/测试共用；失败不改变现有状态=24h 离线宽限）----
void runStarCheckLocked(bool manual) {
    {
        std::lock_guard<std::mutex> lk(g_stMx);
        if (g_starState == StarState::Checking) return;
        g_starState = StarState::Checking;
    }
    int mock = mockStarMode();
    if (!mock && !tokenConfigured()) {
        setStarState(manual ? StarState::NeedToken : StarState::Unknown);
        return;
    }
    int status = 0;
    if (mock == 1) status = 204;
    else if (mock == 2) status = 404;
    else {
        std::string pat;
        if (!loadToken(pat)) {
            setStarState(manual ? StarState::NeedToken : StarState::Unknown);
            return;
        }
        SimpleResp r = httpDo(kStarUrl, "token " + pat, std::string());
        if (!r.transport) {
            setStarState(StarState::Failed);   // 无网：不动 pay 状态
            return;
        }
        status = r.status;
    }
    if (status != 204 && status != 404) {
        setStarState(StarState::Failed);
        return;
    }
    bool starred = (status == 204);
    if (g_starPay) g_starPay(starred);
    setStarState(starred ? StarState::Starred : StarState::NotStarred);
    LOGI("[crash] 加星检测: %s\n", starred ? "starred" : "not-starred");
}

// ---- --test-crash 状态（3 触发点轮换）----
bool g_testCrashEnabled = false;
uint32_t g_testCrashPoint = 0;      // 0=工作线程 1=渲染帧 2=主循环
uint32_t g_testCrashTick = 0;       // tick 计数（渲染帧/主循环触发点用）
bool g_testCrashFired = false;      // 只触发一次

// 强制崩溃（--test-crash）。
// 主循环整体包在 catch(...) 中（/EHa 下可接住硬件异常）且主线程注册了
// SEH→C++ 转换器 → SEH 异常到不了 UEF。故直接走 filter 同源报告落盘
// （栈回溯=当前真实调用栈，三点各不相同），再 fastfail 绕过所有
// handler 终止进程（__fastfail 不经过 UEF/catch，报告已手动落盘）。
// 落盘后重启一个不带 --test-crash 的新实例：它检测到待提交报告自动
// 弹出独立崩溃报告窗口，形成 崩溃→重启→弹窗 的完整演示链。
void testCrashNow(const char* pointName) {
    LOGI("[crash] --test-crash 触发点%s\n", pointName);
    EXCEPTION_RECORD rec = {};
    rec.ExceptionCode = EXCEPTION_INT_DIVIDE_BY_ZERO;
    rec.ExceptionFlags = EXCEPTION_NONCONTINUABLE;
    // 异常地址取本函数（模块内）→ 报告 exc_module 解析为 fcc.exe+RVA
    rec.ExceptionAddress = (PVOID)(uintptr_t)&testCrashNow;
    EXCEPTION_POINTERS ep = { &rec, nullptr };
    writeCrashReport(&ep);
    wchar_t exe[MAX_PATH * 4] = {};
    if (g_dirW[0] && GetModuleFileNameW(nullptr, exe, MAX_PATH * 4) > 0) {
        STARTUPINFOW si = {};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi = {};
        // 重启演示实例（不带 --test-crash）。先尝试脱离 job（防父 job
        // 结束时连带终止子进程）；job 不允许 breakaway → 降级普通重启。
        BOOL ok = CreateProcessW(nullptr, exe, nullptr, nullptr, FALSE,
                                 CREATE_BREAKAWAY_FROM_JOB, nullptr, nullptr,
                                 &si, &pi);
        if (!ok)
            ok = CreateProcessW(nullptr, exe, nullptr, nullptr, FALSE, 0,
                                nullptr, nullptr, &si, &pi);
        if (ok) {
            CloseHandle(pi.hProcess);
            CloseHandle(pi.hThread);
        } else {
            LOGW("[crash] --test-crash 重启实例失败 gle=%lu\n",
                 GetLastError());
        }
    }
    __fastfail(FAST_FAIL_FATAL_APP_EXIT);
}

// 轮换序号：crash 目录 testcrash.seq 读旧值 → (旧值+1)%3 写回
uint32_t testCrashRotateSeq() {
    const std::wstring& dir = crashDirW();
    if (dir.empty()) return 0;
    uint32_t prev = 0;
    HANDLE rf = CreateFileW((dir + L"\\testcrash.seq").c_str(), GENERIC_READ,
                            FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0,
                            nullptr);
    if (rf != INVALID_HANDLE_VALUE) {
        char buf[16] = {};
        DWORD got = 0;
        if (ReadFile(rf, buf, sizeof(buf) - 1, &got, nullptr) && got > 0)
            prev = (uint32_t)strtoul(buf, nullptr, 10);
        CloseHandle(rf);
    }
    uint32_t next = (prev + 1) % 3;
    HANDLE wf = CreateFileW((dir + L"\\testcrash.seq").c_str(), GENERIC_WRITE,
                            0, nullptr, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
    if (wf != INVALID_HANDLE_VALUE) {
        char buf[16];
        int n = snprintf(buf, sizeof(buf), "%u", next);
        DWORD wrote = 0;
        WriteFile(wf, buf, (DWORD)n, &wrote, nullptr);
        CloseHandle(wf);
    }
    return next;
}


}  // anonymous namespace
// 符号化：exe 模块帧附 " -> 可读名+0xoff"（demangleMsvc 反修饰），并标注
// exc_module 行、追加一键调用链与未符号化原因 note 行。
// map 缺失/未命中保持原样=容错。报告携带 map_hash(exe 旁 map.hash 的指纹)
// 时校验当前 fcc.map — 不符(崩溃后本地重编译过)则跳过符号化，宁缺毋错。
// #9707: 由匿名命名空间移至 crashrep 作用域导出(看门狗报告复用);
// 依赖的内部 helper 经未命名空间 using-directive 仍可见。
std::string symbolizeText(const std::string& raw, const std::string& expectMapHash) {
    std::string exeBase =
#ifdef CRASH_TESTS
        !g_testExeBase.empty() ? g_testExeBase :
#endif
        (!g_exeBaseName.empty() ? g_exeBaseName : std::string("fcc.exe"));
    std::vector<MapSym> syms;
    bool haveSyms = false;
    std::string note;   // 来源/未符号化说明行（随预览/提交体可见）
    {
        std::string mapText;
        if (!readFileAllW(exeDirW() + L"\\fcc.map", mapText, 32u * 1024 * 1024))
            note = "note: fcc.map not found next to exe - callstack shown as raw module+rva\n";
        else if (mapText.size() >= 32u * 1024 * 1024)
            note = "note: fcc.map too large - callstack shown as raw module+rva\n";
        else {
            // 指纹匹配当前 fcc.map → 直接用；不符（开发目录并行构建高频
            // 重链，崩溃到下次启动间常隔一次重链）→ 取构建期归档的崩溃
            // 构建专属 map（gen_map_hash.cmake 落 crash\maps\<hash>.map，
            // 内容指纹复核）精确符号化；归档缺失才宁缺毋错（#1923）
            bool useCurrent = true;
            if (!expectMapHash.empty()) {
                uint8_t d[32];
                sha256(mapText.data(), mapText.size(), d);
                char hex[17];
                hex16Of(d, hex);
                if (expectMapHash != hex) {
                    useCurrent = false;
                    std::wstring archW = crashDirW() + L"\\maps\\";
                    bool nameOk = !crashDirW().empty();
                    for (char c : expectMapHash) {
                        if ((unsigned char)c >= 128) { nameOk = false; break; }
                        archW += (wchar_t)(unsigned char)c;
                    }
                    std::string archText;
                    if (nameOk &&
                        readFileAllW(archW + L".map", archText,
                                     32u * 1024 * 1024)) {
                        sha256(archText.data(), archText.size(), d);
                        char ahex[17];
                        hex16Of(d, ahex);
                        if (expectMapHash == ahex) {
                            mapText.swap(archText);
                            useCurrent = true;
                            note = "note: exe rebuilt after crash - symbolized "
                                   "from archived build map\n";
                            LOGI("[crash] 指纹不符，使用归档 map 精确符号化\n");
                        }
                    }
                    if (!useCurrent) {
                        LOGW("[crash] fcc.map 指纹与报告不符且无归档 map，"
                             "跳过符号化\n");
                        note = "note: fcc.map fingerprint != report map_hash "
                               "(exe rebuilt after crash?) - callstack NOT "
                               "symbolized\n";
                    }
                }
            }
            if (useCurrent) {
                haveSyms = parseMapSymbols(mapText, syms);
                if (!haveSyms)
                    note = "note: fcc.map parse failed - callstack shown as raw module+rva\n";
            }
        }
    }
    std::vector<std::string> chain;   // 自有模块帧调用链（demangled，连续去重）
    std::string out;
    out.reserve(raw.size() + 512);
    size_t pos = 0;
    while (pos <= raw.size()) {
        size_t eol = raw.find('\n', pos);
        if (eol == std::string::npos) eol = raw.size();
        std::string line = raw.substr(pos, eol - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        out += line;
        // 已含 " -> " 标注的行跳过 — 启动写回文件重复符号化时幂等（#2236）
        if (haveSyms && line.find(" -> ") == std::string::npos) {
            // 栈帧行（" N: mod+rva"）或异常点行（"exc_module: mod+rva"）
            std::string tok;
            bool isFrame = parseStackLineToken(line, tok);
            if (!isFrame && line.rfind("exc_module: ", 0) == 0)
                tok = line.substr(12);
            if (!tok.empty()) {
                size_t plus = tok.rfind('+');
                if (plus != std::string::npos) {
                    std::string mod = toLowerAsciiStr(tok.substr(0, plus));
                    std::string rvaHex = tok.substr(plus + 1);
                    if (mod == exeBase &&
                        !rvaHex.empty() &&
                        rvaHex.find_first_not_of("0123456789abcdefABCDEF") ==
                            std::string::npos) {
                        uint64_t rva = strtoull(rvaHex.c_str(), nullptr, 16);
                        std::string sym;
                        if (lookupSymbol(syms, rva, sym)) {
                            std::string name, off;
                            if (splitSymOffset(sym, name, off)) {
                                std::string dm = demangleMsvc(name);
                                out += " -> ";
                                out += dm;
                                out += off;
                                // 报告机械帧不入调用链（#2198：旧格式报告
                                // 栈锚定 filter 自身帧，链=纯机械帧误导）
                                static const char* kMachinery[] = {
                                    "writeCrashReport", "crashFilter"};
                                bool machinery = false;
                                for (const char* m : kMachinery)
                                    if (dm.find(m) != std::string::npos)
                                        machinery = true;
                                if (isFrame && !machinery &&
                                    (chain.empty() || chain.back() != dm))
                                    chain.push_back(dm);
                            } else {
                                out += " -> ";
                                out += sym;
                            }
                        }
                    }
                }
            }
        }
        out += '\n';
        if (eol == raw.size()) break;
        pos = eol + 1;
    }
    if (chain.size() >= 2) {
        out += "\ncall chain: ";
        for (size_t i = 0; i < chain.size(); i++) {
            if (i) out += " <- ";
            out += chain[i];
        }
        out += '\n';
    }
    if (!note.empty()) out += note;
    return out;
}



// ============================================================================
// 生产接线：独立报告窗口 / 文件快照 / Env / worker / --test-crash
// ============================================================================
#ifndef CRASH_CORE_ONLY

namespace {

// ---- 崩溃报告窗口状态（仅主线程读写）----
bool g_winOpen = false;
ImVec2 g_winPos(0, 0);
ImVec2 g_winSize(0, 0);
bool g_winValid = false;

// 窗口持久输入缓冲（备注/附原始文件名/PAT 输入）
char s_note[1024] = {};
bool s_attachRaw = false;
char s_patInput[160] = {};

// 当前文件名无锁快照（渲染线程调用；filter 免锁读）
void updateFileSnapshot(const std::string& pathUtf8) {
    static std::string lastBase;
    std::string base;
    {
        size_t p = pathUtf8.find_last_of("/\\");
        base = p == std::string::npos ? pathUtf8 : pathUtf8.substr(p + 1);
    }
    if (base == lastBase) return;
    lastBase = base;
    uint8_t d[32];
    sha256(base.data(), base.size(), d);
    char hex[17];
    hex16Of(d, hex);
    LONG inactive = g_fileIdx ^ 1;
    FileSnap& s = g_fileSnaps[inactive];
    size_t n = base.size() < sizeof(s.raw) - 1 ? base.size() : sizeof(s.raw) - 1;
    memcpy(s.raw, base.data(), n);
    s.raw[n] = 0;
    memcpy(s.hash, hex, 17);
    InterlockedExchange(&g_fileIdx, inactive);
}

void registerCrashEnv() {
    Env::instance().registerString(
        "crash.lastReport",
        [] {
            std::lock_guard<std::mutex> lk(g_stMx);
            return g_lastReportName;
        },
        nullptr, "最近崩溃报告文件名(空=无)");
    Env::instance().registerBool(
        "crash.pending",
        [] {
            std::lock_guard<std::mutex> lk(g_stMx);
            return g_pending.has;
        },
        nullptr, "存在待提交崩溃报告");
    Env::instance().registerString(
        "crash.submitState",
        [] {
            std::lock_guard<std::mutex> lk(g_stMx);
            return std::string(submitStateName(g_submitState));
        },
        nullptr, "崩溃报告提交状态 IDLE/SUBMITTING/OK/DUP/FAILED");
    Env::instance().registerBool(
        "crash.winOpen",
        [] { return g_winOpen; },
        nullptr, "崩溃报告独立窗口打开");
    Env::instance().registerString(
        "star.state",
        [] {
            std::lock_guard<std::mutex> lk(g_stMx);
            return std::string(starStateName(g_starState));
        },
        nullptr, "加星检测状态 UNKNOWN/CHECKING/STARRED/NOT_STARRED/FAILED");
}

}  // anonymous namespace

void startup() {
    static bool s_done = false;
    if (s_done) return;
    s_done = true;

    resolveDirsReal();

    // #2233: 崩溃报告加载/符号化/归档移后台线程 — 磁盘每个报告符号化
    // ~370ms(27MB fcc.map 解析), 主线程同步跑 N 个直接拖慢启动出图
    // (实测10个报告≈3.4s)。后台完成后才弹崩溃窗(渐进, 不挡出图);
    // 内部顺序保持 归档→符号化→写回(1367注释依赖), 状态经 g_stMx 锁,
    // 写回幂等(#2236)。g_config 已由 settingsInit 先行加载(读安全)。
    std::thread([] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        loadPendingAndSymbolize();
        archiveCurrentMap();       // #2236 安装端按指纹自存档（写回前的归档闭环）
        symbolizeReportsOnDisk();  // #2236 符号化写回 txt 本体
        pruneOldReports();
        bool hasPending = false;
        {
            std::lock_guard<std::mutex> lk(g_stMx);
            hasPending = g_pending.has;
        }
        if (hasPending && !g_config.crashSilent) g_winOpen = true;
        if (hasPending && !g_config.crashSilent) g_winOpen = true;
        // 演练钩子②：FCC_CRASH_MOCK_ISSUE=1 → 3s 后自动提交待定报告（假 201）
        // (#2233 随符号化后台化迁移: hasPending 此刻才可靠)
        if (mockIssueEnabled() && hasPending) {
            std::thread([] {
                Sleep(3000);
                runSubmitLocked(false, "");
            }).detach();
            LOGI("[crash] FCC_CRASH_MOCK_ISSUE=1: 3s 后自动提交\n");
        }
    }).detach();

    // pay 回调接线（明文侧仅触发；奖励/窗口语义全在密文内核）
    g_issuePay = [](const char* url, const uint8_t fp[16]) {
        return pay::onIssueSubmitted(url, fp);
    };
    g_starPay = [](bool starred) { pay::reportStarCheck(starred); };

    registerCrashEnv();

    // --test-crash：3 触发点轮换（0=本处起线程延迟崩；1=渲染帧/2=主循环
    // 由各自 tick 计数触发）
    if (g_testCrashEnabled) {
        g_testCrashPoint = testCrashRotateSeq();
        LOGI("[crash] --test-crash 启用: 本轮触发点%u\n", g_testCrashPoint);
        if (g_testCrashPoint == 0) {
            std::thread([] {
                Sleep(3000);
                testCrashNow("0-工作线程");
            }).detach();
        }
    }

    // 演练钩子①：FCC_CRASH_TEST=1 → 5s 后主动除零（人为崩溃演练）
    if (envFlag("FCC_CRASH_TEST")) {
        std::thread([] {
            Sleep(5000);
            volatile int zero = 0;
            volatile int one = 1;
            volatile int x = one / zero;   // EXCEPTION_INT_DIVIDE_BY_ZERO → UEF
            (void)x;
        }).detach();
        LOGI("[crash] FCC_CRASH_TEST=1: 5s 后主动崩溃演练\n");
    }
    // 演练钩子②：FCC_CRASH_MOCK_ISSUE → 3s 后自动提交待定报告（假 201）
    // (#2233: 已随符号化后台化迁移至 startup 后台线程, hasPending 在彼处可靠)
    // worker：加星自动检测（+5min 首检，此后每 24h；有 token/mock 才做）
    std::thread([] {
        const bool fastMock = mockStarMode() != 0;
        const int first = fastMock ? kStarFirstDelaySecMock : kStarFirstDelaySec;
        auto t0 = std::chrono::steady_clock::now();
        auto lastCheck = t0 - std::chrono::seconds(kStarPeriodSec);
        bool ranFirst = false;
        for (;;) {
            Sleep(1000);
            auto now = std::chrono::steady_clock::now();
            if (!ranFirst) {
                if (std::chrono::duration_cast<std::chrono::seconds>(now - t0)
                        .count() < first)
                    continue;
                ranFirst = true;
            }
            if (std::chrono::duration_cast<std::chrono::seconds>(now - lastCheck)
                    .count() >= kStarPeriodSec) {
                lastCheck = now;
                if (mockStarMode() || tokenConfigured())
                    runStarCheckLocked(false);
            }
        }
    }).detach();
}

void tick(const std::string& currentFileUtf8) {
    updateFileSnapshot(currentFileUtf8);   // 双缓冲无锁快照
}

// ---- --test-crash（3 触发点轮换；main 传参 + 两个 tick 挂载点）----

void setTestCrashEnabled(bool enabled) { g_testCrashEnabled = enabled; }

void testCrashFrameTick() {
    if (!g_testCrashEnabled || g_testCrashPoint != 1 || g_testCrashFired)
        return;
    if (++g_testCrashTick >= 180) {
        g_testCrashFired = true;
        testCrashNow("1-渲染帧");
    }
}

void testCrashMainTick() {
    if (!g_testCrashEnabled || g_testCrashPoint != 2 || g_testCrashFired)
        return;
    if (++g_testCrashTick >= 180) {
        g_testCrashFired = true;
        testCrashNow("2-主循环");
    }
}

// ============================================================================
// UI：独立崩溃报告窗口 + 关于页「反馈与贡献/加星支持」区块
// ============================================================================

// ---- 窗口状态 API（主线程调用）----

void openCrashReportWindow() { g_winOpen = true; }
// #9707/#9711: 看门狗卡死报告入口 — 重载 pending.flag(看门狗落盘的
// wd_*.txt 崩溃兼容报告)并打开崩溃报告窗(符号化 callstack+提交流程全复用)。
// 主线程调用(左下角提示点击路径)。
void openStallReport() {
    loadPendingAndSymbolize();
    g_winOpen = true;
}
void closeCrashReportWindow() {
    g_winOpen = false;
    g_winValid = false;
}
bool isCrashReportWindowOpen() { return g_winOpen; }

bool isPointInCrashReportWindow(float x, float y) {
    if (!g_winValid) return false;
    return x >= g_winPos.x && x <= g_winPos.x + g_winSize.x &&
           y >= g_winPos.y && y <= g_winPos.y + g_winSize.y;
}

bool getCrashReportWindowRect(float& left, float& top, float& right,
                              float& bottom) {
    if (!g_winValid) return false;
    left = g_winPos.x;
    top = g_winPos.y;
    right = g_winPos.x + g_winSize.x;
    bottom = g_winPos.y + g_winSize.y;
    return true;
}

namespace {

// 报告预览逐行渲染（横向滚动：demangled 符号行可能长于窗口宽）
void renderPreviewLines(const std::string& preview, const char* childId) {
    if (ImGui::BeginChild(childId, ImVec2(0, dpi(170.0f)),
                          ImGuiChildFlags_Borders,
                          ImGuiWindowFlags_HorizontalScrollbar)) {
        size_t pos = 0;
        while (pos <= preview.size()) {
            size_t eol = preview.find('\n', pos);
            if (eol == std::string::npos) eol = preview.size();
            ImGui::TextUnformatted(preview.data() + pos, preview.data() + eol);
            if (eol == preview.size()) break;
            pos = eol + 1;
        }
    }
    ImGui::EndChild();
    // 右键菜单: 复制报告全文(EndChild 后 child 即 last item, hover 矩形=child)
    if (ImGui::BeginPopupContextItem((std::string(childId) + "_ctx").c_str())) {
        if (ImGui::MenuItem(_("复制"), "Ctrl+C", false, true))
            ImGui::SetClipboardText(preview.c_str());
        ImGui::EndPopup();
    }
}

// 提交状态行（Idle 时占一行空白，保持窗口高度稳定）
void renderSubmitStateLine(SubmitState ss) {
    switch (ss) {
    case SubmitState::Submitting:
        ImGui::TextDisabled("%s", _("crash.submitting"));
        break;
    case SubmitState::Ok:
        ImGui::TextColored(ImVec4(0.31f, 0.86f, 0.31f, 1.0f),
                           _("crash.submitted_reward"),
                           (int)pay::rewardRemainDays());
        break;
    case SubmitState::Dup:
        ImGui::TextColored(ImVec4(1.0f, 0.84f, 0.0f, 1.0f), "%s",
                           _("crash.submit_dup"));
        break;
    case SubmitState::Failed:
        ImGui::TextColored(ImVec4(0.90f, 0.30f, 0.30f, 1.0f), "%s",
                           _("crash.submit_failed"));
        break;
    default:
        ImGui::Dummy(ImVec2(0, ImGui::GetTextLineHeightWithSpacing()));
        break;
    }
}

// PAT 输入行（密码框 + 保存）
void renderPatInputRow() {
    ImGui::InputText("crash_pat", s_patInput, sizeof(s_patInput),
                     ImGuiInputTextFlags_Password);
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("%s", _("crash.token_input_hint"));
    ImGui::SameLine();
    bool canSave = strlen(s_patInput) >= 20;
    ImGui::BeginDisabled(!canSave);
    if (ImGui::Button(_("crash.token_save"), ImVec2(dpi(90.0f), 0))) {
        if (saveToken(std::string(s_patInput))) {
            memset(s_patInput, 0, sizeof(s_patInput));
            g_viewer.showToast(_("crash.token_saved"));
        } else {
            g_viewer.showToast(_("crash.token_save_failed"));
        }
    }
    ImGui::EndDisabled();
}

}  // anonymous namespace

// ---- 独立崩溃报告窗口 ----

void renderCrashReportWindow() {
    if (!g_winOpen) return;

    g_winValid = false;
    auto& v = g_viewer;

    // 状态快照（worker 线程改状态 → 主线程锁内取）
    bool hasPending = false;
    std::string timeStr, excCode, stackFirst, symText;
    SubmitState ss = SubmitState::Idle;
    {
        std::lock_guard<std::mutex> lk(g_stMx);
        hasPending = g_pending.has;
        timeStr = g_pending.timeStr;
        excCode = g_pending.excCode;
        stackFirst = g_pending.stackFirst;
        symText = g_pending.symText;
        ss = g_submitState;
    }

    // 几何：宽 dpi(560) 夹屏，高度自适应；首现居中图片中心（无图回退屏幕中心）
    ImGuiIO& io = ImGui::GetIO();
    float w = dpi(560.0f);
    if (w > io.DisplaySize.x * 0.92f) w = io.DisplaySize.x * 0.92f;
    float imgX, imgY, imgW, imgH;
    v.displayQuadAABB(imgX, imgY, imgW, imgH);
    float cx = (imgW > 0 && imgH > 0) ? imgX + imgW * 0.5f
                                      : io.DisplaySize.x * 0.5f;
    float cy = (imgW > 0 && imgH > 0) ? imgY + imgH * 0.5f
                                      : io.DisplaySize.y * 0.5f;
    ImGui::SetNextWindowPos(ImVec2(cx, cy), ImGuiCond_Appearing,
                            ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(w, 0), ImGuiCond_Appearing);
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoCollapse |
                             ImGuiWindowFlags_NoResize |
                             ImGuiWindowFlags_NoMove |
                             ImGuiWindowFlags_NoSavedSettings;
    bool open = true;
    char title[128];
    snprintf(title, sizeof(title), "%s###CrashReportWin", _("crash.win_title"));
    ImGui::Begin(title, &open, flags);
    if (!open) g_winOpen = false;

    // 记录矩形（供 isPointInCrashReportWindow / 命中区使用）
    g_winPos = ImGui::GetWindowPos();
    g_winSize = ImGui::GetWindowSize();
    g_winValid = true;

    if (hasPending) {
        ImGui::Text(_("crash.last_crash"),
                    timeStr.empty() ? "-" : timeStr.c_str(),
                    excCode.empty() ? "-" : excCode.c_str());
        if (!stackFirst.empty())
            ImGui::TextDisabled(_("crash.stack_first"), stackFirst.c_str());

        ImGui::TextDisabled("%s", _("crash.preview"));
        renderPreviewLines(applyPrivacy(symText, s_attachRaw),
                           "crash_preview_win");

        // 补充说明（可选）
        ImGui::InputTextMultiline("crash_note", s_note, sizeof(s_note),
                                  ImVec2(0, dpi(36.0f)));
        if (ImGui::IsItemHovered() && !s_note[0])
            ImGui::SetTooltip("%s", _("crash.note_hint"));

        ImGui::Checkbox(_("crash.attach_raw"), &s_attachRaw);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", _("crash.attach_raw_tooltip"));

        // token 缺失时内嵌配置（mock 演练免 token）
        if (!tokenConfigured() && !mockIssueEnabled()) {
            ImGui::Dummy(ImVec2(0, 4));
            ImGui::Separator();
            ImGui::Dummy(ImVec2(0, 4));
            ImGui::PushTextWrapPos(ImGui::GetContentRegionAvail().x);
            ImGui::TextDisabled("%s", _("crash.token_usage"));
            ImGui::TextUnformatted(_("crash.token_guide"));
            ImGui::PopTextWrapPos();
            renderPatInputRow();
            ImGui::Dummy(ImVec2(0, 4));
            ImGui::Separator();
            ImGui::Dummy(ImVec2(0, 4));
        }

        // 不再提示（持久化到 fcc.json）
        ImGui::Checkbox(_("crash.dont_remind"), &g_config.crashSilent);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", _("crash.dont_remind_tooltip"));
        if (ImGui::IsItemEdited()) settingsSave();

        // 提交 / 忽略（底部按钮组居中）
        bool busy = ss == SubmitState::Submitting;
        ImGui::BeginDisabled(busy);
        {
            const float bw1 = dpi(200.0f), bw2 = dpi(120.0f);
            const float avail = ImGui::GetContentRegionAvail().x;
            const float total = bw1 + ImGui::GetStyle().ItemSpacing.x + bw2;
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() +
                                 (avail - total) * 0.5f);
            if (ImGui::Button(_("crash.submit"), ImVec2(bw1, 0))) {
                bool attach = s_attachRaw;
                std::string note(s_note);
                std::thread([attach, note] { runSubmitLocked(attach, note); })
                    .detach();
            }
            ImGui::SameLine();
            if (ImGui::Button(_("crash.dismiss"), ImVec2(bw2, 0))) {
                // 忽略 = 丢弃待提交报告并直接关闭窗口（不留空状态窗口）
                clearPendingMarker();
                {
                    std::lock_guard<std::mutex> lk(g_stMx);
                    g_pending.has = false;
                }
                g_winOpen = false;
            }
        }
        ImGui::EndDisabled();

        renderSubmitStateLine(ss);
    } else {
        // 无待提交报告 = 提交流程已结束：只显示提交结果行，关闭收尾
        // （不显示"暂无待提交"空状态文本）
        const float bw = dpi(120.0f);
        const float avail = ImGui::GetContentRegionAvail().x;
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (avail - bw) * 0.5f);
        if (ImGui::Button(_("crash.close"), ImVec2(bw, 0)))
            g_winOpen = false;
        renderSubmitStateLine(ss);
    }

    ImGui::End();
}

// ---- 关于页「反馈与贡献」区块：GitHub 访问令牌管理 + 加星支持 ----

void renderAboutStarSection() {
    StarState st = StarState::Unknown;
    {
        std::lock_guard<std::mutex> lk(g_stMx);
        st = g_starState;
    }

    ImGui::Dummy(ImVec2(0, 6));
    ImGui::Separator();
    ImGui::Dummy(ImVec2(0, 4));
    ImGui::TextColored(getAccentColor(), "%s", _("crash.title"));

    // ---- GitHub 访问令牌（引导 + 保存/清除；token 绝不入日志/报告）----
    if (tokenConfigured()) {
        ImGui::TextColored(ImVec4(0.31f, 0.86f, 0.31f, 1.0f), "%s",
                           _("crash.token_configured"));
        ImGui::SameLine();
        if (ImGui::Button(_("crash.token_clear"), ImVec2(dpi(90.0f), 0)))
            clearTokenFile();
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", _("crash.token_usage"));
    } else {
        ImGui::PushTextWrapPos(ImGui::GetWindowContentRegionMax().x);
        ImGui::TextDisabled("%s", _("crash.token_usage"));
        ImGui::TextUnformatted(_("crash.token_guide"));
        ImGui::PopTextWrapPos();
        renderPatInputRow();
    }

    // ---- 加星支持 ----
    ImGui::Dummy(ImVec2(0, 6));
    ImGui::Separator();
    ImGui::Dummy(ImVec2(0, 4));
    ImGui::TextColored(getAccentColor(), "%s", _("star.title"));
    ImGui::PushTextWrapPos(ImGui::GetWindowContentRegionMax().x);
    ImGui::TextUnformatted(_("star.benefit"));
    ImGui::PopTextWrapPos();

    bool starBusy = st == StarState::Checking;
    ImGui::BeginDisabled(starBusy);
    if (ImGui::Button(_("star.check"), ImVec2(dpi(150.0f), 0)))
        std::thread([] { runStarCheckLocked(true); }).detach();
    ImGui::EndDisabled();

    switch (st) {
    case StarState::Checking:
        ImGui::TextDisabled("%s", _("star.checking"));
        break;
    case StarState::Starred:
        ImGui::TextColored(ImVec4(1.0f, 0.84f, 0.0f, 1.0f), "%s",
                           _("star.starred"));
        break;
    case StarState::NotStarred:
        ImGui::TextDisabled("%s", _("star.not_starred"));
        break;
    case StarState::Failed:
        ImGui::TextColored(ImVec4(0.90f, 0.30f, 0.30f, 1.0f), "%s",
                           _("star.check_failed"));
        break;
    case StarState::NeedToken:
        ImGui::TextDisabled("%s", _("star.need_token"));
        break;
    default:
        break;
    }
}

#else  // CRASH_CORE_ONLY

void startup() {}
void tick(const std::string&) {}
void openCrashReportWindow() {}
void openStallReport() {}
void closeCrashReportWindow() {}
bool isCrashReportWindowOpen() { return false; }
bool isPointInCrashReportWindow(float, float) { return false; }
bool getCrashReportWindowRect(float&, float&, float&, float&) {
    return false;
}
void renderCrashReportWindow() {}
void renderAboutStarSection() {}
void setTestCrashEnabled(bool) {}
void testCrashFrameTick() {}
void testCrashMainTick() {}

#endif  // CRASH_CORE_ONLY

// ============================================================================
// 测试钩子（-DCRASH_TESTS；交付版不含）
// ============================================================================
#ifdef CRASH_TESTS
void setHttpForTest(const char* (*fn)(const char*, int&)) { g_testHttp = fn; }

void setDirsForTest(const char* crashDir, const char* exeDir,
                    const char* exeBaseName) {
    g_testCrashDir.clear();
    g_testExeDir.clear();
    g_testExeBase.clear();
    if (crashDir && *crashDir)
        for (const char* p = crashDir; *p; p++)
            g_testCrashDir += (wchar_t)(unsigned char)*p;
    if (exeDir && *exeDir)
        for (const char* p = exeDir; *p; p++)
            g_testExeDir += (wchar_t)(unsigned char)*p;
    if (exeBaseName && *exeBaseName) {
        for (const char* p = exeBaseName; *p; p++)
            g_testExeBase += (char)tolower((unsigned char)*p);
    }
}

void setPayHooksForTest(bool (*issue)(const char*, const uint8_t*),
                        void (*star)(bool)) {
    g_issuePay = issue;
    g_starPay = star;
}

void startupCoreForTest() {
    resolveDirsReal();   // 解析 exeBaseName（map 帧归属判定用）
    loadPendingAndSymbolize();
    archiveCurrentMap();       // #2236（单测断言按指纹生成归档）
    symbolizeReportsOnDisk();  // #2236（单测断言写回/幂等）
    pruneOldReports();
}

void runSubmitForTest(bool attachRaw, const char* note) {
    runSubmitLocked(attachRaw, note ? std::string(note) : std::string());
}

void runStarCheckForTest() { runStarCheckLocked(true); }

void dismissPendingForTest() {
    clearPendingMarker();
    std::lock_guard<std::mutex> lk(g_stMx);
    g_pending.has = false;
}

void saveTokenForTest(const char* pat) { saveToken(std::string(pat ? pat : "")); }

bool tokenFileExistsForTest() { return tokenConfigured(); }

void resetForTest() {
    std::lock_guard<std::mutex> lk(g_stMx);
    g_pending = Pending();
    g_submitState = SubmitState::Idle;
    g_starState = StarState::Unknown;
    g_lastBody.clear();
    g_lastTitle.clear();
    g_lastReportName.clear();
    g_testHttp = nullptr;
    g_testCrashDir.clear();
    g_testExeDir.clear();
    g_testExeBase.clear();
    g_issuePay = nullptr;
    g_starPay = nullptr;
}

const char* submitStateStrForTest() {
    static thread_local std::string s;
    std::lock_guard<std::mutex> lk(g_stMx);
    s = submitStateName(g_submitState);
    return s.c_str();
}

const char* starStateStrForTest() {
    static thread_local std::string s;
    std::lock_guard<std::mutex> lk(g_stMx);
    s = starStateName(g_starState);
    return s.c_str();
}

const char* lastBodyForTest() {
    static thread_local std::string s;
    std::lock_guard<std::mutex> lk(g_stMx);
    s = g_lastBody;
    return s.c_str();
}

const char* lastTitleForTest() {
    static thread_local std::string s;
    std::lock_guard<std::mutex> lk(g_stMx);
    s = g_lastTitle;
    return s.c_str();
}

bool pendingLoadedForTest() {
    std::lock_guard<std::mutex> lk(g_stMx);
    return g_pending.has;
}
#endif

// 已配置的 GitHub PAT（进程内解密拷贝；未配置返回空串）。
// 供同进程模块（plugin_market）提升匿名 API 限流；不写日志/落盘。
std::string ghAuthToken() {
    std::string pat;
    loadToken(pat);
    return pat;
}

}  // namespace crashrep
