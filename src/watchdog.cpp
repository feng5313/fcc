// ============================================================================
// watchdog.cpp — 线程心跳/卡死看门狗实现 (#9707/#9710/#9711)
//
// 性能红线(#9710): 心跳=relaxed 原子 store; 看门狗 250ms Sleep BELOW_NORMAL;
// 本文件全部重活(栈采样/报告落盘/弹窗)都在"已确认卡死"的异常路径。
//
// 报告(#9711): 崩溃报告兼容格式(exc_code=e00d0001 + "N: mod+rva" 栈行) —
// crashrep::loadPendingAndSymbolize 解析+symbolizeText MAP 符号化+提交
// GitHub 流程全复用; 落盘后写 pending.flag, 下次启动崩溃报告窗自动弹出。
// ============================================================================
#include "watchdog.h"
#include "crash_report.h"
#include "fcc_version.h"
#include "log.h"
#include "worker_pool.h"   // #3115 命名线程生命周期（卡死弹窗线程入注册表）
#include "self_installer.h"  // g_installerMode: 安装程序版不弹卡死窗(#10892)
#include "str_convert.h"  // utf8ToWide: MessageBoxW 中文(MessageBoxA 按 ANSI 解释 UTF-8 必乱码)

#include <dbghelp.h>
#include <tlhelp32.h>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#pragma comment(lib, "dbghelp.lib")

namespace watchdog {

BeatSlot g_slots[kMaxThreads];
std::atomic<int> g_slotCount{0};
static std::atomic<bool> g_running{false};
static std::atomic<bool> g_stopReq{false};
static std::thread g_thread;
static std::atomic<int> g_mainSlotIdx{-1};

// ── 事件(后台线程卡死 → 主循环 UI 左下角提示) ─────────────────────────
static std::atomic<bool> g_stallEvent{false};
static std::mutex g_hintMx;
static std::string g_stallHint;

// ── 看门狗自保护: 单飞(同一时刻只做一次现场搜集/弹窗) ──────────────────
static std::atomic<bool> g_busy{false};
// 主线程系统弹窗互斥: 上一弹窗未关闭时不叠加新窗
static std::atomic<bool> g_popupActive{false};
// #10504 主线程弹窗二次确认: 首次触发只记日志, 心跳未恢复的第二次触发才
// 落盘+弹窗 — GPU 驱动对新 shader 首次调用的合法内核等待实测 5.0~9.1s,
// 单次越过 5s 阈值属瞬态不该弹系统窗打扰用户(6份误报报告全是此形态)。
static std::atomic<bool> g_mainConfirm{false};

// ── main_dx11 注入的钩子 ────────────────────────────────────────────────
static const char* (*g_currentFileHook)() = nullptr;
static void (*g_restartHook)(const char*) = nullptr;
static void (*g_forceExitHook)() = nullptr;
static bool (*g_avoidRectHook)(RECT&) = nullptr;
static std::atomic<uint64_t> g_suspendAllUntil{0};

// #9711: 看门狗卡死伪异常码(崩溃报告 exc_code 行; 与真实异常码区隔)
inline constexpr uint32_t kStallExcCode = 0xe00d0001;

// ── #3335 退出守卫 ───────────────────────────────────────────────────────
// 退出请求一经发出, "退出"必须兑现: 主线程卡死时 WM_CLOSE/shouldExit 排队
// 永不被消费(进程僵死/弹窗+人工强退), 退出清理步骤挂死时同样无人救援
// (suspendMainThreadCheck 已把主线程检测静默)。守卫=退出路径的递进式
// deadline: 入口 arm, 慢步骤 extend, 超预算由看门狗线程硬终止。
static std::atomic<uint64_t> g_exitDeadline{0};   // 0=未武装
static std::atomic<int> g_exitCode{0};

void armExitGuard(int exitCode, uint32_t budgetMs) {
    g_exitCode.store(exitCode, std::memory_order_relaxed);
    g_exitDeadline.store(GetTickCount64() + (budgetMs ? budgetMs : 8000),
                         std::memory_order_release);
}

void extendExitGuard(uint32_t budgetMs) {
    uint64_t d = g_exitDeadline.load(std::memory_order_acquire);
    if (!d) return;   // 未武装: 守卫只在退出路径生效
    g_exitDeadline.store(GetTickCount64() + (budgetMs ? budgetMs : 8000),
                         std::memory_order_release);
}

void disarmExitGuard() { g_exitDeadline.store(0, std::memory_order_release); }

// 看门狗主循环每轮调用(独立于 suspendAll — 退出期检测静默但守卫恒生效)。
static void exitGuardTick() {
    uint64_t d = g_exitDeadline.load(std::memory_order_acquire);
    if (!d) return;
    uint64_t now = GetTickCount64();
    if (now <= d) return;
    int code = g_exitCode.load(std::memory_order_relaxed);
    LOGW("[watchdog] 退出守卫: 退出请求后超预算(主线程卡死/清理步骤挂死), "
         "强制终止进程 exitCode=%d\n",
         code);
    dbgPrint("[watchdog] 退出守卫: 退出请求后超预算, 强制终止进程 exitCode=%d\n", code);
    TerminateProcess(GetCurrentProcess(), (UINT)code);
}

int registerThread(const char* name, const char* entry, uint32_t timeoutMs) {
    int idx = g_slotCount.fetch_add(1, std::memory_order_acq_rel);
    if (idx >= kMaxThreads) {
        g_slotCount.store(kMaxThreads, std::memory_order_release);
        return -1;
    }
    BeatSlot& s = g_slots[idx];
    s.name = name ? name : "?";
    s.entry = entry ? entry : "?";
    s.timeoutA.store(timeoutMs, std::memory_order_relaxed);
    s.bornMs.store(GetTickCount64(), std::memory_order_relaxed);
    s.lastBeat.store(GetTickCount64(), std::memory_order_relaxed);
    s.tid.store(GetCurrentThreadId(), std::memory_order_relaxed);
    s.reported.store(0, std::memory_order_relaxed);
    s.silenceUntil.store(0, std::memory_order_relaxed);  // 槽复用清残留静默
    return idx;
}

bool mainThreadAlive() {
    int idx = g_mainSlotIdx.load(std::memory_order_acquire);
    if (idx < 0) return true;   // 主线程未注册(极早期/已停) — 不下结论
    BeatSlot& s = g_slots[idx];
    uint64_t last = s.lastBeat.load(std::memory_order_relaxed);
    uint32_t to = s.timeoutA.load(std::memory_order_relaxed);
    return GetTickCount64() - last <= (uint64_t)to * 4 + 2000;
}

bool consumeStallEvent() {
    return g_stallEvent.exchange(false, std::memory_order_acq_rel);
}

std::string consumeStallHint() {
    std::lock_guard<std::mutex> lk(g_hintMx);
    std::string out;
    out.swap(g_stallHint);
    return out;
}

std::string stallSummary() {
    std::string out;
    uint64_t now = GetTickCount64();
    for (int i = 0; i < g_slotCount.load(std::memory_order_acquire); i++) {
        BeatSlot& s = g_slots[i];
        uint32_t to = s.timeoutA.load(std::memory_order_relaxed);
        if (!to) continue;
        if (s.reported.load(std::memory_order_relaxed)) continue;
        uint64_t age = now - s.lastBeat.load(std::memory_order_relaxed);
        if (age <= to) continue;
        char line[256];
        snprintf(line, sizeof(line), "%s: stalled %.1fs (timeout %ums)\n",
                 s.name, age / 1000.0, to);
        out += line;
    }
    return out;
}

bool testMode() {
    char buf[8] = {};
    DWORD n = GetEnvironmentVariableA("FCC_WATCHDOG_TEST", buf, sizeof(buf));
    return n > 0 && n < sizeof(buf) && strcmp(buf, "1") == 0;
}

// ============================================================================
// 现场搜集(仅异常路径 — 性能无关)
// ============================================================================
namespace {

// 目标线程栈采样: Suspend + StackWalk64(进程内符号已由 main_dx11 SEH 路径
// SymInitialize(GetCurrentProcess) 初始化; 未初始化时帧仍是 mod+rva 可落盘,
// 加载时 symbolizeText 用 MAP 符号化 — 崩溃报告同款链路)。
struct SampledStack {
    uint64_t rip = 0;
    uint64_t frames[24] = {};
    int nFrames = 0;
    bool ok = false;
};

bool sampleThreadStack(uint32_t tid, SampledStack& out) {
    HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, tid);
    if (!h) return false;
    if (SuspendThread(h) == (DWORD)-1) { CloseHandle(h); return false; }
    CONTEXT ctx{};
    ctx.ContextFlags = CONTEXT_FULL;
    bool ok = false;
    if (GetThreadContext(h, &ctx)) {
        out.rip = ctx.Rip;
        STACKFRAME64 sf{};
        sf.AddrPC.Mode = AddrModeFlat;
        sf.AddrStack.Mode = AddrModeFlat;
        sf.AddrFrame.Mode = AddrModeFlat;
        sf.AddrPC.Offset = ctx.Rip;
        sf.AddrStack.Offset = ctx.Rsp;
        sf.AddrFrame.Offset = ctx.Rbp;
        HANDLE hP = GetCurrentProcess();
        int n = 0;
        while (n < 24) {
            if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, hP, h, &sf, &ctx, nullptr,
                             SymFunctionTableAccess64, SymGetModuleBase64, nullptr))
                break;
            if (sf.AddrPC.Offset == 0) break;
            out.frames[n++] = sf.AddrPC.Offset;
            ok = true;
            if (sf.AddrFrame.Offset == 0 && n > 1) break;
        }
        out.nFrames = n;
    }
    ResumeThread(h);
    CloseHandle(h);
    out.ok = ok;
    return ok;
}

// 地址 → "mod+rva"(帧行 token); 未命中模块 → 16hex 原始地址
void frameToken(uint64_t addr, char* out, size_t cap) {
    HMODULE hm = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCWSTR)addr, &hm) &&
        hm) {
        wchar_t wpath[MAX_PATH] = {};
        if (GetModuleFileNameW(hm, wpath, MAX_PATH) > 0) {
            const wchar_t* base = wpath;
            for (const wchar_t* q = wpath; *q; q++)
                if (*q == L'\\' || *q == L'/') base = q + 1;
            char name[96] = "?";
            WideCharToMultiByte(CP_UTF8, 0, base, -1, name, 90, nullptr, nullptr);
            snprintf(out, cap, "%s+0x%llx", name,
                     (unsigned long long)(addr - (uint64_t)(uintptr_t)hm));
            return;
        }
    }
    snprintf(out, cap, "0x%llx", (unsigned long long)addr);
}

// ---- 崩溃报告兼容文本(#9711 复用 crashrep 加载/符号化/提交管线) ----
// 格式契约(crashrep::parseReportText): 必须含 "exc_code: " 行 + 至少一行
// " N: mod+rva" 栈帧; time/map_hash 可选; 其余行自由(诊断增强)。
std::string osVersionStr() {
    static std::string s_cached;
    if (!s_cached.empty()) return s_cached;
    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    if (!nt) return "Windows (unknown)";
    typedef LONG (WINAPI *RtlGetVersionFn)(void*);
    RtlGetVersionFn gv = (RtlGetVersionFn)GetProcAddress(nt, "RtlGetVersion");
    if (!gv) return "Windows (unknown)";
    RTL_OSVERSIONINFOW vi{};
    vi.dwOSVersionInfoSize = sizeof(vi);
    if (gv(&vi) == 0) {
        char b[96];
        snprintf(b, sizeof(b), "Windows %lu.%lu build %lu",
                 vi.dwMajorVersion, vi.dwMinorVersion, vi.dwBuildNumber);
        s_cached = b;
        return s_cached;
    }
    return "Windows (unknown)";
}

// exe 旁 map.hash(构建期生成, 16 hex) — 崩溃报告 map_hash 行同源
std::string readMapHash() {
    wchar_t exe[MAX_PATH * 4] = {};
    if (GetModuleFileNameW(nullptr, exe, MAX_PATH * 4) == 0) return "";
    std::wstring dir(exe);
    size_t p = dir.find_last_of(L'\\');
    if (p == std::wstring::npos) return "";
    HANDLE f = CreateFileW((dir.substr(0, p) + L"\\map.hash").c_str(),
                           GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return "";
    char buf[64] = {};
    DWORD got = 0;
    ReadFile(f, buf, sizeof(buf) - 1, &got, nullptr);
    CloseHandle(f);
    std::string h;
    for (char* q = buf; *q && h.size() < 16; q++)
        if ((*q >= '0' && *q <= '9') || (*q >= 'a' && *q <= 'f') ||
            (*q >= 'A' && *q <= 'F'))
            h += *q;
    return h;
}

// 卡死分类(#9707 第2点: 区分阻塞/死循环/慢)
enum class StallKind { Blocked, Spinning, Slow };
const char* stallKindStr(StallKind k) {
    switch (k) {
    case StallKind::Blocked: return "blocked (kernel wait / lock / IO)";
    case StallKind::Spinning: return "busy-loop (hot frame repeats)";
    case StallKind::Slow: return "slow (RIP moving, not stuck)";
    }
    return "?";
}

// 报告日志尾: 内存 ring 优先, 空时回读日志文件末 4KB 兜底
std::vector<std::pair<long long, std::string>> tailWithFileFallback(int n) {
    auto v = logTailLines(n);
    if (!v.empty()) return v;
    std::string p = logFilePath();
    if (p.empty()) return v;
    int wl = MultiByteToWideChar(CP_UTF8, 0, p.c_str(), -1, nullptr, 0);
    if (wl <= 0) return v;
    std::wstring wp(wl - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, p.c_str(), -1, wp.data(), wl);
    HANDLE f = CreateFileW(wp.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return v;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(f, &sz) || sz.QuadPart <= 0) { CloseHandle(f); return v; }
    const int64_t kTail = 4096;
    int64_t off = sz.QuadPart > kTail ? sz.QuadPart - kTail : 0;
    LARGE_INTEGER mv{};
    mv.QuadPart = off;
    SetFilePointerEx(f, mv, nullptr, FILE_BEGIN);
    char buf[kTail + 1];
    DWORD got = 0;
    if (!ReadFile(f, buf, (DWORD)(sz.QuadPart - off), &got, nullptr) || !got) {
        CloseHandle(f);
        return v;
    }
    CloseHandle(f);
    buf[got] = 0;
    std::vector<std::string> lines;
    char* ctx = nullptr;
    for (char* ln = strtok_s(buf, "\n", &ctx); ln;
         ln = strtok_s(nullptr, "\n", &ctx))
        lines.push_back(ln);
    if (off > 0 && !lines.empty()) lines.erase(lines.begin());  // 首行截半丢弃
    int start = (int)lines.size() > n ? (int)lines.size() - n : 0;
    std::vector<std::pair<long long, std::string>> out;
    for (int i = start; i < (int)lines.size(); i++)
        out.push_back({0, lines[i]});
    return out;
}

// 崩溃报告兼容全文: 标准 header + exc_code=e00d0001 + 3 轮栈 + 日志尾
std::string buildStallReport(BeatSlot& s, uint64_t stallMs, StallKind kind,
                             int hotFrameIdx, const SampledStack& st0,
                             const SampledStack& st1, const SampledStack& st2) {
    char buf[512];
    std::string out;
    out.reserve(6144);
    SYSTEMTIME st{};
    GetLocalTime(&st);

    // 当前文件(basename + hash16, 崩溃报告脱敏同款)
    const char* file = g_currentFileHook ? g_currentFileHook() : nullptr;
    std::string fileRaw, fileHash;
    if (file && file[0]) {
        const char* base = file;
        for (const char* q = file; *q; q++)
            if (*q == '/' || *q == '\\') base = q + 1;
        fileRaw = base;
        uint8_t d[32];
        crashrep::sha256(fileRaw.data(), fileRaw.size(), d);
        char hex[33];
        for (int i = 0; i < 16; i++)
            snprintf(hex + i * 2, 3, "%02x", d[i]);
        fileHash.assign(hex, 16);
    }

    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    GlobalMemoryStatusEx(&ms);

    char ripTok[48]{}, tok[160]{};
    frameToken(st0.ok ? st0.rip : 0, ripTok, sizeof(ripTok));

    snprintf(buf, sizeof(buf),
             "=== fcc stall report ===\n"
             "time: %04d-%02d-%02d %02d:%02d:%02d\n"
             "version: %s\n"
             "build: %s\n"
             "os: %s\n"
             "kind: watchdog-stall (thread-stuck)\n"
             "thread: %s (entry %s, tid %u)\n"
             "stall_ms: %llu (timeout %ums)\n"
             "symptom: %s\n",
             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
             FCC_VERSION_STR, FCC_BUILD_TYPE, osVersionStr().c_str(),
             s.name, s.entry, s.tid.load(std::memory_order_relaxed),
             (unsigned long long)stallMs,
             s.timeoutA.load(std::memory_order_relaxed),
             stallKindStr(kind));
    out += buf;
    if (hotFrameIdx >= 0) {
        frameToken(st0.frames[hotFrameIdx], tok, sizeof(tok));
        snprintf(buf, sizeof(buf), "hot_frame: %d: %s\n", hotFrameIdx, tok);
        out += buf;
    }
    snprintf(buf, sizeof(buf),
             "exc_code: %08x\n"
             "exc_addr: %016llx\n"
             "exc_module: %s\n"
             "mem_phys_mb: %lu/%lu\n"
             "mem_virt_mb: %lu/%lu\n"
             "file_hash: %s\n"
             "file_raw: %s\n"
             "map_hash: %s\n"
             "stack:\n",
             kStallExcCode,
             (unsigned long long)(st0.ok ? st0.rip : 0), ripTok,
             (unsigned long)(ms.ullAvailPhys >> 20),
             (unsigned long)(ms.ullTotalPhys >> 20),
             (unsigned long)(ms.ullAvailVirtual >> 20),
             (unsigned long)(ms.ullTotalVirtual >> 20),
             fileHash.c_str(), fileRaw.c_str(), readMapHash().c_str());
    out += buf;

    const SampledStack* sts[3] = {&st0, &st1, &st2};
    for (int round = 0; round < 3; round++) {
        if (round > 0) {
            snprintf(buf, sizeof(buf), "[stack snapshot %d/3]\n", round + 1);
            out += buf;
        }
        const SampledStack* stx = sts[round];
        if (!stx->ok) {
            out += " (snapshot failed)\n";
            continue;
        }
        for (int i = 0; i < stx->nFrames; i++) {
            frameToken(stx->frames[i], tok, sizeof(tok));
            snprintf(buf, sizeof(buf), " %s%d: %s\n", i < 10 ? " " : "", i, tok);
            out += buf;
        }
    }

    auto tail = tailWithFileFallback(30);
    out += "\n[log tail]\n";
    for (auto& [seq, text] : tail) {
        out += text;
        out += '\n';
    }
    out += "=== end ===\n";
    return out;
}

// 落盘 crash 目录 + pending.flag(崩溃报告管线: 下次启动自动弹窗/或
// crashrep::openStallReport() 即时重载)。复用 crashrep 目录约定(exe\crash)。
void saveReport(const std::string& text) {
    wchar_t exe[MAX_PATH * 4] = {};
    if (GetModuleFileNameW(nullptr, exe, MAX_PATH * 4) == 0) return;
    std::wstring dir(exe);
    size_t p = dir.find_last_of(L'\\');
    if (p == std::wstring::npos) return;
    dir = dir.substr(0, p) + L"\\crash";
    for (size_t i = 0; i < dir.size(); i++)
        if (dir[i] == L'\\' && i)
            CreateDirectoryW(dir.substr(0, i).c_str(), nullptr);
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t wname[96];
    swprintf(wname, 96, L"\\wd_%04d%02d%02d_%02d%02d%02d.txt",
             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    std::wstring path = dir + wname;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD wrote = 0;
    WriteFile(f, text.data(), (DWORD)text.size(), &wrote, nullptr);
    CloseHandle(f);
    // pending.flag(崩溃报告约定): 首行=报告文件名(ASCII), exe=<崩溃实例
    // exe 目录>(归属比对 — 注意是 exe 目录非 crash 目录, crashrep 的
    // exeDirLineMatches 与当前 exe 目录比对)
    char flag[1400];
    char nameA[96];
    WideCharToMultiByte(CP_UTF8, 0, wname + 1, -1, nameA, sizeof(nameA),
                        nullptr, nullptr);  // 去掉前导 '\'
    std::wstring exeDirW = dir.substr(0, dir.size() - 6);  // 去掉 "\crash"
    char exeA[1024] = {};
    WideCharToMultiByte(CP_UTF8, 0, exeDirW.c_str(), -1, exeA,
                        sizeof(exeA) - 64, nullptr, nullptr);
    snprintf(flag, sizeof(flag), "%s\nexe=%s\n", nameA, exeA);
    HANDLE ff = CreateFileW((dir + L"\\pending.flag").c_str(), GENERIC_WRITE,
                            0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                            nullptr);
    if (ff != INVALID_HANDLE_VALUE) {
        WriteFile(ff, flag, (DWORD)strlen(flag), &wrote, nullptr);
        CloseHandle(ff);
    }
}

// 主线程卡死时的系统窗(看门狗线程直接弹 — 它无其他职责)。
// 返回用户选择: 0=继续等待 1=强制退出 2=重启并重开当前文件。
// 自建窗口(非 MessageBox): 按钮文案自定义(MessageBox 固定; TaskDialog 需
// comctl32 v6 manifest 未启用)。尺寸随文本自适应; 布局基于客户区;
// 心跳恢复自动关闭; 尽量避开图片内容矩形摆放。
namespace wdpopup {
constexpr int IDBTN_FORCE = 101;
constexpr int IDBTN_RESTART = 102;
constexpr int IDBTN_WAIT = 103;
constexpr int IDC_TEXT = 200;
std::wstring g_text;
int g_result = 0;
uint64_t g_beat0 = 0;      // 打开时主线程心跳快照(恢复检测)
int g_mainIdx = -1;
int g_editW = 0, g_editH = 0;   // 预计算文本区客户尺寸

HFONT messageFont() {
    static HFONT f = [] {
        NONCLIENTMETRICSW nm{};
        nm.cbSize = sizeof(nm);
        SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(nm), &nm, 0);
        HFONT h = CreateFontIndirectW(&nm.lfMessageFont);
        return h ? h : (HFONT)GetStockObject(DEFAULT_GUI_FONT);
    }();
    return f;
}

LRESULT CALLBACK wndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_CREATE: {
        CREATESTRUCTW* cs = (CREATESTRUCTW*)l;
        HFONT font = messageFont();
        RECT rc;
        GetClientRect(h, &rc);   // 客户区(CREATESTRUCT 是窗口尺寸, 用它布局会越界)
        const int cw = rc.right, ch = rc.bottom;
        // 文本区: 只读多行 EDIT(自带选择+右键复制), 高度=预计算文本高
        HWND txt = CreateWindowExW(
            WS_EX_CLIENTEDGE, L"EDIT", g_text.c_str(),
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_MULTILINE | ES_READONLY |
                ES_AUTOVSCROLL,
            12, 12, cw - 24, g_editH, h, (HMENU)(INT_PTR)IDC_TEXT,
            cs->hInstance, nullptr);
        SendMessageW(txt, WM_SETFONT, (WPARAM)font, TRUE);
        // 按钮行: 强制退出 | 重启应用 | 继续等待(默认按钮+焦点)
        const wchar_t* caps[3] = {L"强制退出", L"重启应用", L"继续等待"};
        const int ids[3] = {IDBTN_FORCE, IDBTN_RESTART, IDBTN_WAIT};
        const int bw = 96, bh = 28, gap = 10;
        const int total = bw * 3 + gap * 2;
        int x = (cw - total) / 2, by = ch - bh - 12;
        for (int i = 0; i < 3; i++, x += bw + gap) {
            DWORD st = WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON;
            if (ids[i] == IDBTN_WAIT) st |= BS_DEFPUSHBUTTON;
            HWND b = CreateWindowExW(0, L"BUTTON", caps[i], st, x, by, bw, bh,
                                     h, (HMENU)(INT_PTR)ids[i], cs->hInstance,
                                     nullptr);
            SendMessageW(b, WM_SETFONT, (WPARAM)font, TRUE);
            if (ids[i] == IDBTN_WAIT) SetFocus(b);
        }
        SetTimer(h, 1, 500, nullptr);   // 卡死恢复自动关闭
        FLASHWINFO fi{};
        fi.cbSize = sizeof(fi);
        fi.hwnd = h;
        fi.dwFlags = FLASHW_ALL | FLASHW_TIMERNOFG;
        FlashWindowEx(&fi);
        return 0;
    }
    case WM_TIMER:
        // 主线程心跳恢复 = 卡死解除, 自动关闭(等同继续等待)
        if (g_mainIdx >= 0 && g_mainIdx < kMaxThreads &&
            g_slots[g_mainIdx].lastBeat.load(std::memory_order_relaxed) !=
                g_beat0) {
            KillTimer(h, 1);
            g_result = 0;
            DestroyWindow(h);
        }
        return 0;
    case WM_COMMAND:
        if (HIWORD(w) == BN_CLICKED) {
            g_result = LOWORD(w) == IDBTN_FORCE ? 1
                     : LOWORD(w) == IDBTN_RESTART ? 2 : 0;
            DestroyWindow(h);
        }
        return 0;
    case WM_CLOSE:
        g_result = 0;   // 关闭/Esc = 继续等待
        DestroyWindow(h);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}
}  // namespace wdpopup

// 自建窗口不可用(RegisterClass/CreateWindow 失败)时的回退:
// 描述转义式 MessageBoxW(W 版中文不乱码)
int popupFallback(const std::wstring& wmsg) {
    int r = MessageBoxW(nullptr, wmsg.c_str(), L"fcc 看门狗",
                        MB_YESNOCANCEL | MB_ICONWARNING |
                            MB_SETFOREGROUND | MB_TOPMOST);
    return r == IDYES ? 1 : r == IDNO ? 2 : 0;
}

// 文本区尺寸预估: 逐段测量, 目标宽内折行, 累计行数 → (宽, 高)
static void measureEditText(HFONT font, const std::wstring& text,
                            int& outW, int& outH) {
    HDC dc = GetDC(nullptr);
    HFONT old = (HFONT)SelectObject(dc, font);
    int lineH = 15;
    TEXTMETRICW tm{};
    if (GetTextMetricsW(dc, &tm)) lineH = tm.tmHeight + 1;
    const int maxW = 440, minW = 300;
    int lines = 0, worst = 0;
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t eol = text.find(L'\n', pos);
        if (eol == std::wstring::npos) eol = text.size();
        const wchar_t* seg = text.data() + pos;
        int segN = (int)(eol - pos);
        if (segN > 0) {
            SIZE sz{};
            GetTextExtentPoint32W(dc, seg, segN, &sz);
            if (sz.cx > worst) worst = sz.cx;
            lines += (sz.cx + maxW - 1) / maxW;   // 宽度折行(EDIT 自动换行)
            if (sz.cx <= maxW && (sz.cx + maxW - 1) / maxW == 0) lines += 1;
        } else {
            lines += 1;   // 空行
        }
        if (eol == text.size()) break;
        pos = eol + 1;
    }
    SelectObject(dc, old);
    ReleaseDC(nullptr, dc);
    outW = worst > maxW ? maxW : (worst < minW ? minW : worst);
    outH = lines * lineH + 8;
}

int popupFatal(const char* threadName, double stallSec, const char* fileUtf8) {
    // 先落盘由调用方完成(弹窗可能永远不返回 — 用户离开了)
    char msg[1024];
    if (fileUtf8 && fileUtf8[0]) {
        snprintf(msg, sizeof(msg),
                 "检测到线程卡死!\r\n\r\n线程: %s (卡死 %.1f 秒)\r\n当前文件: %s\r\n\r\n"
                 "报告已保存, 可在崩溃报告窗口提交。",
                 threadName, stallSec, fileUtf8);
    } else {
        snprintf(msg, sizeof(msg),
                 "检测到线程卡死!\r\n\r\n线程: %s (卡死 %.1f 秒)\r\n\r\n"
                 "报告已保存, 可在崩溃报告窗口提交。",
                 threadName, stallSec);
    }
    wdpopup::g_text = fcc::utf8ToWide(msg);
    wdpopup::g_result = 0;
    int mainIdx = g_mainSlotIdx.load(std::memory_order_acquire);
    wdpopup::g_mainIdx = mainIdx;
    wdpopup::g_beat0 = (mainIdx >= 0 && mainIdx < kMaxThreads)
                           ? g_slots[mainIdx].lastBeat.load(
                                 std::memory_order_relaxed)
                           : 0;
    measureEditText(wdpopup::messageFont(), wdpopup::g_text,
                    wdpopup::g_editW, wdpopup::g_editH);

    static bool s_reg = [] {
        WNDCLASSW wc{};
        wc.lpfnWndProc = wdpopup::wndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW);
        wc.hIcon = LoadIconW(nullptr, (LPCWSTR)IDI_WARNING);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        wc.lpszClassName = L"fcc_watchdog_popup";
        return RegisterClassW(&wc) != 0;
    }();
    if (!s_reg) return popupFallback(wdpopup::g_text);

    // 窗口尺寸: 客户区 = 文本区 + 边距 + 按钮行 → 反推窗口外框尺寸
    const int btnRow = 28 + 12 + 12;   // 按钮高 + 上下边距
    RECT wr{0, 0, wdpopup::g_editW + 24, wdpopup::g_editH + 12 + btnRow};
    AdjustWindowRectEx(&wr, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU, FALSE,
                       WS_EX_DLGMODALFRAME);
    const int W = wr.right - wr.left, H = wr.bottom - wr.top;

    // 位置: 避开图片内容矩形(非全屏图片模式), 其次工作区居中
    RECT wa{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    int sx = (int)wa.left + ((int)(wa.right - wa.left) - W) / 2;
    int sy = (int)wa.top + ((int)(wa.bottom - wa.top) - H) / 2;
    if (g_avoidRectHook) {
        RECT av{};
        if (g_avoidRectHook(av)) {
            auto fits = [&](int x, int y) {
                return x >= (int)wa.left && x + W <= (int)wa.right &&
                       y >= (int)wa.top && y + H <= (int)wa.bottom;
            };
            int cyAv = (int)av.top + ((int)(av.bottom - av.top) - H) / 2;
            int cxDiff = (int)(wa.right - wa.left) - W;
            if (fits((int)av.right + 8, cyAv)) {        // 右侧
                sx = (int)av.right + 8; sy = cyAv;
            } else if (fits((int)av.left - W - 8, cyAv)) {  // 左侧
                sx = (int)av.left - W - 8; sy = cyAv;
            } else if (fits(cxDiff / 2, (int)av.bottom + 8)) {  // 下方
                sy = (int)av.bottom + 8;
            } else if (fits(cxDiff / 2, (int)av.top - H - 8)) {  // 上方
                sy = (int)av.top - H - 8;
            }
        }
    }

    HWND h = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_DLGMODALFRAME, L"fcc_watchdog_popup",
        L"fcc 看门狗", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU, sx, sy, W, H,
        nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!h) return popupFallback(wdpopup::g_text);
    ShowWindow(h, SW_SHOW);
    SetForegroundWindow(h);
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(h, &m)) {   // Tab/Enter/Esc 对话框导航
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
    }
    return wdpopup::g_result;
}

}  // anonymous namespace

// ============================================================================
// 看门狗主循环
// ============================================================================
namespace {

void wdRequestRestart(const char* fileUtf8) {
    if (g_restartHook) g_restartHook(fileUtf8);
}
void wdRequestForceExit() {
    if (g_forceExitHook) g_forceExitHook();
    else TerminateProcess(GetCurrentProcess(), 1);  // 兜底: 主线程已死
}

void handleStuck(BeatSlot& s, int slotIdx) {
    if (g_busy.exchange(true, std::memory_order_acq_rel)) return;  // 单飞
    s.reported.store(1, std::memory_order_relaxed);
    const uint64_t tEnter = GetTickCount64();
    uint64_t stallMs = tEnter - s.lastBeat.load(std::memory_order_relaxed);
    // 3 轮采样(600ms 间隔) — 多次对比区分阻塞/死循环/慢(#9707 第2点)
    SampledStack st0{}, st1{}, st2{};
    uint32_t tid = s.tid.load(std::memory_order_relaxed);
    sampleThreadStack(tid, st0);
    Sleep(600);
    sampleThreadStack(tid, st1);
    Sleep(600);
    sampleThreadStack(tid, st2);
    // #9716 再确认: 采样期间心跳恢复 = 短暂卡顿已自愈, 非真卡死 —
    // 不打扰用户, 冷却重武装即可(采样仅 Suspend 微秒级, 不伤原线程流程)
    if (s.lastBeat.load(std::memory_order_relaxed) >= tEnter) {
        LOGW("[watchdog] 线程已自愈(采样期间恢复心跳): %s 卡了%.1fs\n",
             s.name, stallMs / 1000.0);
        s.reported.store(0, std::memory_order_relaxed);
        g_busy.store(false, std::memory_order_release);
        return;
    }
    const bool sameRip = st0.ok && st1.ok && st2.ok &&
                         st0.rip == st1.rip && st1.rip == st2.rip;
    // 死循环热点: 三轮中重复出现次数最多的帧
    int hotIdx = -1;
    if (!(st0.ok && st1.ok && st2.ok && sameRip)) {
        int best = 0;
        for (int i = 0; i < st0.nFrames && i < 24; i++) {
            int cnt = 0;
            for (int j = 0; j < st1.nFrames && j < 24; j++)
                if (st1.frames[j] == st0.frames[i]) cnt++;
            for (int j = 0; j < st2.nFrames && j < 24; j++)
                if (st2.frames[j] == st0.frames[i]) cnt++;
            if (cnt > best) { best = cnt; hotIdx = i; }
        }
    }
    // 分类: RIP 相同=阻塞; 热点帧重复=死循环; 否则=慢(非卡死)
    const StallKind kind = sameRip ? StallKind::Blocked
                         : hotIdx >= 0 ? StallKind::Spinning
                                       : StallKind::Slow;
    if (kind == StallKind::Slow) {
        // 慢而非卡: RIP 在移动=有进展, 仅日志记录, 静默 30s
        LOGW("[watchdog] 线程慢(非卡死): %s %.1fs无心跳, RIP在移动\n",
             s.name, stallMs / 1000.0);
        s.silenceUntil.store(GetTickCount64() + 30000,
                             std::memory_order_relaxed);
        g_busy.store(false, std::memory_order_release);
        return;
    }

    // #10504 主线程二次确认: NVIDIA 驱动对新 shader 首次调用的内核等待实测
    // 5.0~9.1s(6份报告同签名) > 5s 阈值 — 首报只记日志+短静默(不落盘: 免得
    // 下次启动弹崩溃报告窗); 期间心跳恢复=自愈; 停顿持续到第二次触发(累计
    // ~10s+, 真死锁场景)才落盘+弹系统窗。
    if (slotIdx == g_mainSlotIdx.load(std::memory_order_acquire) &&
        !g_mainConfirm.exchange(true, std::memory_order_acq_rel)) {
        LOGW("[watchdog] 主线程停顿%.1fs(首次, 待二次确认): %s\n",
             stallMs / 1000.0, s.name);
        s.reported.store(0, std::memory_order_relaxed);  // 允许第二次触发
        s.silenceUntil.store(GetTickCount64() + 6000,
                             std::memory_order_relaxed);
        g_busy.store(false, std::memory_order_release);
        return;
    }

    std::string report = buildStallReport(s, stallMs, kind, hotIdx, st0, st1, st2);
    // exe 帧附 MAP 函数名+偏移(系统模块帧 MAP 不含其符号, 保持 mod+rva)
    saveReport(crashrep::symbolizeText(report, readMapHash()));
    LOGW("[watchdog] 线程卡死已落盘(%s): %s stall=%.1fs — 崩溃报告窗可查/提交\n",
         kind == StallKind::Blocked ? "blocked" : "spinning",
         s.name, stallMs / 1000.0);

    if (slotIdx == g_mainSlotIdx.load(std::memory_order_acquire)) {
        // 主线程卡死: 系统窗(强退/重启/等待), 独立线程执行, 看门狗继续扫描
        s.silenceUntil.store(GetTickCount64() + 30000,
                             std::memory_order_relaxed);
        // #10892 安装程序版: 不弹卡死系统窗 — 报告已落盘, 用户可自行结束进程
        if (selfinst::g_installerMode) {
            LOGW("[watchdog] 安装程序版主线程卡死: 不弹系统窗(仅落盘)\n");
            g_busy.store(false, std::memory_order_release);
            return;
        }
        // 上一弹窗未关闭时不叠加新窗(报告已落盘可查)
        if (g_popupActive.exchange(true, std::memory_order_acq_rel)) {
            LOGW("[watchdog] 主线程卡死: 系统弹窗已存在, 本次仅落盘不重复弹\n");
            g_busy.store(false, std::memory_order_release);
            return;
        }
        const char* file = g_currentFileHook ? g_currentFileHook() : nullptr;
        const std::string name = s.name;
        const std::string fileStr = file ? file : "";
        const double stallSec = stallMs / 1000.0;
        const int idx = slotIdx;
        fcc::threads::spawn("watchdog/popup", [name, fileStr, stallSec, idx]() {
            int choice = popupFatal(name.c_str(), stallSec,
                                    fileStr.empty() ? nullptr : fileStr.c_str());
            g_popupActive.store(false, std::memory_order_release);
            g_mainConfirm.store(false, std::memory_order_release);  // #10504 弹窗关闭=episode结束复位
            if (choice == 1)
                wdRequestForceExit();
            else if (choice == 2)
                wdRequestRestart(fileStr.empty() ? nullptr : fileStr.c_str());
            // 0=继续等待: 静默期过后仍卡死可再触发
            (void)idx;
        });   // #3115: 命名注册（模态弹窗未答则退出屏障超时detach，不卡退出）
    } else {
        // 后台线程卡死 + 主线程活着: 提示事件 → 主循环左下角提示
        // (点击 → crashrep::openStallReport() 重载 pending 并开崩溃报告窗)
        if (mainThreadAlive()) {
            char hint[96];
            snprintf(hint, sizeof(hint), "%s 卡死 %.1fs", s.name,
                     stallMs / 1000.0);
            {
                std::lock_guard<std::mutex> lk(g_hintMx);
                g_stallHint = hint;
            }
            g_stallEvent.store(true, std::memory_order_release);
            s.silenceUntil.store(GetTickCount64() + 60000,
                                 std::memory_order_relaxed);
        }
    }
    g_busy.store(false, std::memory_order_release);
}

void watchdogMain() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    uint64_t lastTestInject = 0;
    while (!g_stopReq.load(std::memory_order_acquire)) {
        Sleep(250);
        if (g_stopReq.load(std::memory_order_acquire)) break;
        // #3335 退出守卫: 独立于全局静默窗口 — 退出期检测静默(防误报)但
        // 守卫恒生效(退出请求超预算=挂死, 终止是唯一出路)
        exitGuardTick();
        // 全局暂停窗口(热重载/Shader编译): 到期恢复, 卡死仅延迟检出
        if (GetTickCount64() <
            g_suspendAllUntil.load(std::memory_order_acquire))
            continue;
        // 测试模式: 周期注入假事件(验证 UI 提示/落盘/pending.flag 链路)
        if (testMode()) {
            uint64_t now = GetTickCount64();
            if (now - lastTestInject > 45000) {
                lastTestInject = now;
                // 崩溃报告兼容假报告(parseReportText 可解析 → 开窗全链路)
                char ver[160];
                snprintf(ver, sizeof(ver), "version: %s\nbuild: %s\n",
                         FCC_VERSION_STR, FCC_BUILD_TYPE);
                std::string fake =
                    std::string("=== fcc stall report ===\n"
                                "time: (test)\n") + ver +
                    "kind: watchdog-stall (thread-stuck)\n"
                    "thread: watchdog-test (entry FCC_WATCHDOG_TEST)\n"
                    "stall_ms: 4200 (timeout 500)\n"
                    "symptom: blocked (kernel wait / lock / IO)\n"
                    "exc_code: e00d0001\n"
                    "exc_addr: 0000000000000000\n"
                    "exc_module: ntdll.dll+0xa6b2c\n"
                    "stack:\n"
                    " 0: ntdll.dll+0xa6b2c\n"
                    " 1: ntdll.dll+0x5d4e1\n"
                     " 2: FanSeeSee.exe+0x123456\n";
                saveReport(fake);
                {
                    std::lock_guard<std::mutex> lk(g_hintMx);
                    g_stallHint = "watchdog-test 卡死 4.2s";
                }
                g_stallEvent.store(true, std::memory_order_release);
            }
        }
        int n = g_slotCount.load(std::memory_order_acquire);
        if (n > kMaxThreads) n = kMaxThreads;
        uint64_t now = GetTickCount64();
        for (int i = 0; i < n; i++) {
            BeatSlot& s = g_slots[i];
            uint32_t to = s.timeoutA.load(std::memory_order_relaxed);
            if (!to) continue;
            int rep = s.reported.load(std::memory_order_relaxed);
            if (rep == 2) continue;  // markDead: 线程已退出, 永不再检
            uint64_t last = s.lastBeat.load(std::memory_order_relaxed);
            uint64_t born = s.bornMs.load(std::memory_order_relaxed);
            // 生后宽限(首帧解码/rc首绑等已知冷启动): 10s 内 4× 预算
            uint64_t grace = (now - born < 10000) ? (uint64_t)to * 4 : to;
            // #10504 二次确认复位: 主线程心跳健康=上一停顿事件已结束
            if (i == g_mainSlotIdx.load(std::memory_order_acquire) &&
                last <= now && now - last <= grace)
                g_mainConfirm.store(false, std::memory_order_release);
            if (rep == 1) {
                // 已报过: 心跳间隔回到宽限内则重武装; 重报受 silenceUntil 管控
                if (last <= now && now - last <= grace)
                    s.reported.store(0, std::memory_order_relaxed);
                continue;
            }
            // last>now(时钟回拨/残留)不触发; 报告静默期/长操作预算内不触发
            if (last <= now && now - last > grace &&
                now >= s.silenceUntil.load(std::memory_order_relaxed) &&
                now >= s.budgetUntil.load(std::memory_order_relaxed))
                handleStuck(s, i);
        }
    }
}

}  // anonymous namespace

void start() {
    if (g_running.exchange(true, std::memory_order_acq_rel)) return;
    g_stopReq.store(false, std::memory_order_release);
    g_thread = std::thread(watchdogMain);
}

void stop() {
    if (!g_running.exchange(false, std::memory_order_acq_rel)) return;
    // (#3335) 退出守卫武装中: 看门狗线程必须活着(守卫靠它兑现"退出必须
    // 兑现"), detach 保留至进程终止; 兜底路径的慢步骤(粒子排空/热重载
    // shutdown 等)自行 extendExitGuard 续期预算。
    if (g_exitDeadline.load(std::memory_order_acquire) != 0) {
        LOGI("[watchdog] 退出守卫活跃, 看门狗线程保留至进程终止\n");
        g_stopReq.store(false, std::memory_order_release);
        if (g_thread.joinable()) g_thread.detach();
        return;
    }
    g_stopReq.store(true, std::memory_order_release);
    if (g_thread.joinable()) g_thread.join();
}

void setMainThreadSlot(int idx) { g_mainSlotIdx.store(idx, std::memory_order_release); }
void setCurrentFileHook(const char* (*hook)()) { g_currentFileHook = hook; }
void setRestartHook(void (*restart)(const char*)) { g_restartHook = restart; }
void setForceExitHook(void (*exitFn)()) { g_forceExitHook = exitFn; }
void setPopupAvoidRectHook(bool (*hook)(RECT&)) { g_avoidRectHook = hook; }

void suspendAll(uint32_t ms) {
    g_suspendAllUntil.store(ms ? GetTickCount64() + ms : 0,
                            std::memory_order_release);
}

void selfBudget(uint32_t ms) {
    uint32_t tid = GetCurrentThreadId();
    int n = g_slotCount.load(std::memory_order_acquire);
    if (n > kMaxThreads) n = kMaxThreads;
    for (int i = 0; i < n; i++) {
        if (g_slots[i].tid.load(std::memory_order_relaxed) == tid) {
            g_slots[i].budgetUntil.store(GetTickCount64() + ms,
                                         std::memory_order_relaxed);
            return;
        }
    }
}

void suspendMainThreadCheck() {
    int idx = g_mainSlotIdx.load(std::memory_order_acquire);
    if (idx < 0 || idx >= kMaxThreads) return;
    // 退出排空(钩子/配置落盘)可慢: 静默 1h 冻结检测
    g_slots[idx].silenceUntil.store(GetTickCount64() + 3600ull * 1000,
                                    std::memory_order_relaxed);
    g_slots[idx].reported.store(1, std::memory_order_relaxed);
}

// ── 主线程模态系统对话框心跳代理 ───────────────────────────────────────
// IFileSaveDialog/GetOpenFileNameW/SHBrowseForFolderW 等模态对话框在主线程
// 跑自己的消息泵: 帧循环暂停 → 主槽心跳停 → 用户选路径稍久即误报"卡死"
// (模态空闲时 RIP 恒在消息等待 syscall, 3 轮采样判 Blocked)。
// 代理机制: null-HWND SetTimer 回调由 DispatchMessage 分发 — 线程内任何
// 消息泵(含所有系统模态循环)都会分派线程定时器(editor_save_dialog.cpp
// 的扩展名轮询定时器同机制)。模态期间每 250ms 代打主槽心跳:
//   * 对话框泵消息=活着(用户慢慢选路径不误报)
//   * 模态循环真死锁(不泵消息)→定时器停发→心跳停→照常检出(不漏检)
// 非主线程调用 no-op(其模态不阻塞主线程帧循环)。
static std::atomic<int> g_modalDepth{0};
static UINT_PTR s_modalTimerId = 0;  // 仅主线程读写(enter/exit都在主线程)

static void CALLBACK modalBeatTimerProc(HWND, UINT, UINT_PTR, DWORD) {
    int idx = g_mainSlotIdx.load(std::memory_order_acquire);
    if (idx >= 0 && idx < kMaxThreads)
        g_slots[idx].lastBeat.store(GetTickCount64(), std::memory_order_relaxed);
}

void modalDialogEnter() {
    int idx = g_mainSlotIdx.load(std::memory_order_acquire);
    if (idx < 0 || idx >= kMaxThreads) return;      // 主线程未注册(极早期)
    if (g_slots[idx].tid.load(std::memory_order_relaxed) !=
        GetCurrentThreadId())
        return;  // 非主线程: no-op
    if (g_modalDepth.fetch_add(1, std::memory_order_acq_rel) == 0 &&
        !s_modalTimerId)
        s_modalTimerId = SetTimer(nullptr, 0, 250, modalBeatTimerProc);
}

void modalDialogExit() {
    if (g_modalDepth.load(std::memory_order_relaxed) <= 0) return;
    if (g_modalDepth.fetch_sub(1, std::memory_order_acq_rel) == 1 &&
        s_modalTimerId) {
        KillTimer(nullptr, s_modalTimerId);
        s_modalTimerId = 0;
    }
}

}  // namespace watchdog
