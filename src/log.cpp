// ============================================================================
// fcc — 统一日志实现
// 单一文件 %TEMP%\fcc_log.txt（追加, 跨会话保留, BOM 头）
// 行格式: "2026-10-02 08:15:33.123 [D/I/W] 文本"
// 大小控制(风主令#11045): 主日志配额 400MB — 启动时/定期/写入量触发检查,
// 超限压缩保留最新一半(200MB); %TEMP% 内全部 fcc 日志总预算 500MB —
// logHousekeepingTick() 定期(60s)聚合清理(压缩主日志+最旧优先截断其余)。
// 内存环形缓冲(64k行)加速 tail; read/search 顺序扫描文件(调用前 flush)。
// 线程: 任意线程可写(互斥); 查询API线程安全。
// ============================================================================
#include "log.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <cwchar>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace {

constexpr long long kMaxLogBytes = 400LL * 1024 * 1024;  // 主日志配额 400MB
constexpr long long kCompactKeepBytes = 200LL * 1024 * 1024; // 压缩保留最新 200MB
constexpr size_t kRingMaxLines = 65536;                   // 环形缓冲行数上限
constexpr size_t kRingMaxBytes = 16 * 1024 * 1024;        // 环形缓冲字节上限
constexpr long long kCheckIntervalBytes = 32LL * 1024 * 1024; // 每写32MB检查一次
constexpr double kCheckIntervalSec = 60.0;                // 每60s检查一次
// %TEMP% 内全部 fcc 日志总预算 500MB(风主令#11045); 超限清理回落到 400MB
// 水位(避免在预算边界反复触发)。
constexpr long long kTotalLogBudgetBytes = 500LL * 1024 * 1024;
constexpr long long kHousekeepTargetBytes = 400LL * 1024 * 1024;
constexpr double kHousekeepIntervalSec = 60.0;
// 本程序在 %TEMP% 产生的核心日志(固定名清单; housekeeping 另有 fcc_*.log/
// fcc_*.txt 通配兜底 — 无 fcc_ 前缀的日志(如 fishsize_diag.txt)必须登记
// 在此才会被计入总量预算)。
const wchar_t* const kFccLogNamesW[] = {
    L"fcc_log.txt",       // 主日志(本模块; --debug/--log/log_always)
    L"fcc_plugin.log",    // mpv 插件(plugins/mpv_plugin_impl.cpp; --debug/--log)
    L"fcc_crash.txt",     // VEH 崩溃记录(main_dx11.cpp; 仅崩溃时)
    L"fcc_bake_diag.txt", // 天空烘焙诊断(dx11_sky.cpp; 仅日志开启时)
    L"fccthumb_dbg.log",  // 缩略图Shell扩展诊断(shellext/fcc_thumb_ext.cpp;
                          // 仅FCC_THUMB_LOG=1时, 256KB封顶。前缀fccthumb_
                          // 不匹配通配, 须登记)
};
// 注: fcc_video_gpu.log / fishsize_diag.txt / fcc_devprobe.txt 等历史日志
// 的写入者已删除; 遗留文件由 fcc_*.log/txt 通配兜底计入预算并清理。

std::atomic<bool> g_debugEnabled{false};
std::string g_logPath;      // %TEMP%\fcc_log.txt (UTF-8, 展示/API用)
std::string g_logDir;       // %TEMP% (UTF-8)
std::wstring g_logPathW;    // 宽字符路径(文件IO用, 中文用户名可靠)
bool g_logReady = false;

std::mutex g_logMtx;     // 文件句柄+环形缓冲+计数
FILE* g_logFile = nullptr;   // 常开追加句柄(宽字符路径)
long long g_fileLines = 0;   // 文件总行数(会话启动扫描+增量)
long long g_sessionFirstFileLine = 0;
long long g_sessionLines = 0;
long long g_bytesSinceCheck = 0;
double g_lastCheckTime = 0;
bool g_ringDroppedOverflow = false;

// 环形缓冲: {会话行号(1基), 行文本(不含换行)}
std::deque<std::pair<long long, std::string>> g_ring;
size_t g_ringBytes = 0;

double nowSec() {
    static LARGE_INTEGER freq = {};
    static LARGE_INTEGER start = {};
    if (freq.QuadPart == 0) {
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&start);
    }
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (double)(t.QuadPart - start.QuadPart) / (double)freq.QuadPart;
}

// %TEMP% 宽字符路径(带尾反斜杠; 失败返回空)
std::wstring tempDirW() {
    wchar_t buf[MAX_PATH + 1] = {};
    DWORD len = GetTempPathW(MAX_PATH, buf);
    if (len == 0 || len >= MAX_PATH) return std::wstring();
    return std::wstring(buf, len);
}

// 宽字符 → UTF-8(展示/API路径; 失败返回空串)
std::string wideToUtf8(const std::wstring& w) {
    if (w.empty()) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(),
                                nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::string();
    std::string out((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), out.data(), n,
                        nullptr, nullptr);
    return out;
}

// 会话启动时扫描既有文件行数(无文件=0)。快扫: 分块统计 '\n'。
long long countFileLines(const std::wstring& wpath) {
    FILE* f = _wfopen(wpath.c_str(), L"rb");
    if (!f) return 0;
    long long lines = 0;
    char buf[64 * 1024];
    size_t n;
    long long total = 0;
    bool bomChecked = false;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        if (!bomChecked) {
            bomChecked = true;
            // 跳过BOM(不计行)
            if (n >= 3 && (unsigned char)buf[0] == 0xEF &&
                (unsigned char)buf[1] == 0xBB && (unsigned char)buf[2] == 0xBF)
                total = 3;
        }
        for (size_t i = 0; i < n; i++)
            if (buf[i] == '\n') lines++;
        total += (long long)n;
    }
    fclose(f);
    // 无尾换行的最后一行也计一行
    if (total > 3 && true) { /* 保守: 按换行计数, 误差≤1行 */ }
    return lines;
}

void closeLogFileLocked() {
    if (g_logFile) {
        fflush(g_logFile);
        fclose(g_logFile);
        g_logFile = nullptr;
    }
    g_logReady = false;
}

// 盘上压缩(无常开句柄场景): 保留最新 keepBytes(行边界对齐), 重写为
// BOM+tail。返回是否实际重写(文件≤keepBytes 或失败返回 false)。
// setDebugEnabled 启动预压缩与 logHousekeepingTick(日志未启用时)共用。
bool compactFileKeepTailW(const std::wstring& path, long long keepBytes) {
    FILE* fr = _wfopen(path.c_str(), L"rb");
    if (!fr) return false;
    _fseeki64(fr, 0, SEEK_END);
    long long size = _ftelli64(fr);
    if (size <= keepBytes) {
        fclose(fr);
        return false;
    }
    long long readFrom = size - keepBytes;
    if (readFrom < 0) readFrom = 0;
    _fseeki64(fr, readFrom, SEEK_SET);
    std::string tail;
    char buf[64 * 1024];
    size_t n;
    bool first = true;
    while ((n = fread(buf, 1, sizeof(buf), fr)) > 0) {
        tail.append(buf, n);
        if (first) {
            first = false;
            // 对齐到行边界(丢弃首行残段)
            size_t nl = tail.find('\n');
            if (nl != std::string::npos) tail.erase(0, nl + 1);
        }
    }
    fclose(fr);
    FILE* fw = _wfopen(path.c_str(), L"wb");
    if (!fw) return false;
    fwrite("\xEF\xBB\xBF", 1, 3, fw);
    fwrite(tail.data(), 1, tail.size(), fw);
    fclose(fw);
    return true;
}

// 压缩: 保留最新 kCompactKeepBytes(行边界对齐), 重写文件。
// 调用方持有 g_logMtx。
void compactLogFileLocked() {
    if (!g_logFile || g_logPathW.empty()) return;
    // 当前大小
    _fseeki64(g_logFile, 0, SEEK_END);
    long long size = _ftelli64(g_logFile);
    if (size <= kCompactKeepBytes) return;

    // 读尾部 keepBytes(跳到行边界)
    long long readFrom = size - kCompactKeepBytes;
    if (readFrom < 0) readFrom = 0;
    _fseeki64(g_logFile, readFrom, SEEK_SET);
    std::string tail;
    {
        char buf[64 * 1024];
        size_t n;
        bool first = true;
        while ((n = fread(buf, 1, sizeof(buf), g_logFile)) > 0) {
            tail.append(buf, n);
            if (first) {
                first = false;
                // 对齐到行边界(丢弃首行残段)
                size_t nl = tail.find('\n');
                if (nl != std::string::npos) tail.erase(0, nl + 1);
            }
        }
    }
    // 重写(先关句柄)
    closeLogFileLocked();
    const std::wstring& wpath = g_logPathW;
    FILE* f = _wfopen(wpath.c_str(), L"wb");
    if (!f) return;
    fwrite("\xEF\xBB\xBF", 1, 3, f);
    time_t now = time(nullptr);
    struct tm lt;
    localtime_s(&lt, &now);
    char hdr[160];
    int hn = snprintf(hdr, sizeof(hdr),
        "======== fcc log compacted %04d-%02d-%02d %02d:%02d:%02d "
        "(kept newest %lldMB) ========\n",
        lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday, lt.tm_hour, lt.tm_min,
        lt.tm_sec, kCompactKeepBytes / (1024 * 1024));
    if (hn > 0) fwrite(hdr, 1, (size_t)hn, f);
    fwrite(tail.data(), 1, tail.size(), f);
    fclose(f);

    // 重新打开 + 重计行数
    g_logFile = _wfopen(wpath.c_str(), L"ab");
    if (g_logFile) g_logReady = true;
    long long newLines = countFileLines(wpath);
    // 会话行号映射: 本会话行从压缩后文件的末尾继续
    g_fileLines = newLines;
    g_sessionFirstFileLine = newLines - g_sessionLines + 1;
    if (g_sessionFirstFileLine < 1) g_sessionFirstFileLine = 1;
    g_bytesSinceCheck = 0;
}

// 定期/定量触发的大小检查(调用方持有 g_logMtx)
void maybeCompactLocked() {
    if (!g_logFile) return;
    double now = nowSec();
    if (g_lastCheckTime == 0) g_lastCheckTime = now;
    if (g_bytesSinceCheck < kCheckIntervalBytes &&
        now - g_lastCheckTime < kCheckIntervalSec)
        return;
    g_lastCheckTime = now;
    g_bytesSinceCheck = 0;
    _fseeki64(g_logFile, 0, SEEK_END);
    long long size = _ftelli64(g_logFile);
    if (size > kMaxLogBytes) compactLogFileLocked();
}

} // namespace

void setDebugEnabled(bool enabled, const std::string& logDir) {
    bool wasEnabled = g_debugEnabled.exchange(enabled);
    (void)wasEnabled;
#ifdef _WIN32
    std::lock_guard<std::mutex> lk(g_logMtx);
    if (!enabled) {
        closeLogFileLocked();
        return;  // 关闭: 保留文件内容(跨会话日志)
    }
    if (g_logReady) return;  // 已开启(幂等)

    // 统一: 恒定 %TEMP%\fcc_log.txt, 忽略 logDir 参数(历史签名兼容)。
    // 宽字符取路径再转 UTF-8 — GetTempPathA+CP_UTF8 误把 ACP 字节当 UTF-8,
    // 中文用户名 %TEMP% 下 _wfopen 解码失败导致日志文件根本建不出来。
    (void)logDir;
    std::wstring tmpW = tempDirW();
    if (tmpW.empty()) return;
    std::wstring wpath = tmpW + L"fcc_log.txt";
    g_logDir = wideToUtf8(tmpW);
    g_logPath = wideToUtf8(wpath);
    g_logPathW = wpath;

    // 既有文件行数(供行号定位); 超限时先压缩
    long long existLines = countFileLines(wpath);
    HANDLE hProbe = CreateFileW(wpath.c_str(), GENERIC_READ, FILE_SHARE_READ,
                                nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                                nullptr);
    long long existBytes = 0;
    if (hProbe != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER sz;
        if (GetFileSizeEx(hProbe, &sz)) existBytes = sz.QuadPart;
        CloseHandle(hProbe);
    }
    if (existBytes > kMaxLogBytes) {
        // 预压缩: 保留最新一半(此时未开常开句柄)
        if (compactFileKeepTailW(wpath, kCompactKeepBytes))
            existLines = countFileLines(wpath);
    }

    // 常开追加句柄
    g_logFile = _wfopen(wpath.c_str(), L"ab");
    if (!g_logFile) return;
    bool emptyFile = (existBytes == 0);
    if (emptyFile) fwrite("\xEF\xBB\xBF", 1, 3, g_logFile);  // 新文件写BOM

    // 会话分隔线
    time_t now = time(nullptr);
    struct tm lt;
    localtime_s(&lt, &now);
    char header[192];
    int hn = snprintf(header, sizeof(header),
        "\n======== fcc session %04d-%02d-%02d %02d:%02d:%02d pid=%lu ========\n",
        lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday, lt.tm_hour, lt.tm_min,
        lt.tm_sec, GetCurrentProcessId());
    if (hn > 0) fwrite(header, 1, (size_t)hn, g_logFile);
    fflush(g_logFile);

    // 会话行号基准: 会话内容首行 = existLines+3 (BOM后空行+分隔行占2行)
    // seq 1基(环形缓冲), file_line(seq) = sessionFirstFileLine + seq - 1
    g_fileLines = existLines + 2;
    g_sessionFirstFileLine = existLines + 3;
    g_sessionLines = 0;
    g_ring.clear();
    g_ringBytes = 0;
    g_ringDroppedOverflow = false;
    g_bytesSinceCheck = 0;
    g_lastCheckTime = nowSec();
    g_logReady = true;
#endif
}

std::string getLogDir() { return g_logDir; }

bool logDebugEnabled() { return g_debugEnabled.load(); }

std::string logFilePath() {
    std::lock_guard<std::mutex> lk(g_logMtx);
    return g_logPath;
}

// ── 核心写入 ───────────────────────────────────────────────────────────────
static void logWriteLineLocked(int level, const char* text, size_t len) {
    // 时间戳前缀
    SYSTEMTIME st;
    GetLocalTime(&st);
    char prefix[48];
    int pn = snprintf(prefix, sizeof(prefix), "%04u-%02u-%02u %02u:%02u:%02u.%03u [%c] ",
                      st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute,
                      st.wSecond, st.wMilliseconds, "DIW"[level < 0 || level > 2 ? 1 : level]);
    std::string line;
    line.reserve(pn + len + 1);
    line.append(prefix, (size_t)(pn > 0 ? pn : 0));
    line.append(text, len);
    if (line.empty() || line.back() != '\n') line.push_back('\n');

    // 写文件(常开句柄, 逐行flush保崩溃可诊断)
    if (g_logFile) {
        fwrite(line.data(), 1, line.size(), g_logFile);
        fflush(g_logFile);
        g_bytesSinceCheck += (long long)line.size();
        g_fileLines++;
    }
    // 环形缓冲(不含换行)
    g_sessionLines++;
    std::string ringText = line.substr(0, line.size() - 1);
    g_ringBytes += ringText.size() + sizeof(std::string) + 16;
    g_ring.emplace_back(g_sessionLines, std::move(ringText));
    while (g_ring.size() > kRingMaxLines || g_ringBytes > kRingMaxBytes) {
        if (g_ring.empty()) break;
        g_ringBytes -= (g_ring.front().second.size() + sizeof(std::string) + 16);
        g_ring.pop_front();
        g_ringDroppedOverflow = true;
    }
    // 定期大小检查
    if (g_logFile) maybeCompactLocked();
}

// va_list 核心(供 dbgPrint/dbgPrintLevel 转发)
static void dbgPrintLevelV(int level, const char* fmt, va_list args) {
    char buf[4096];
    int n = vsnprintf(buf, sizeof(buf), fmt, args);
    if (n <= 0) return;
    if (n > (int)sizeof(buf) - 1) n = (int)sizeof(buf) - 1;

    {
        std::lock_guard<std::mutex> lk(g_logMtx);
        if (g_logReady) logWriteLineLocked(level, buf, (size_t)n);
    }
#ifdef _WIN32
    // 非debug写盘模式(理论上不会到这—调用方已查开关)只输出调试器
    OutputDebugStringA(buf);
    fwrite(buf, 1, (size_t)n, stderr);
    fflush(stderr);
#else
    fwrite(buf, 1, (size_t)n, stderr);
#endif
}

void dbgPrint(const char* fmt, ...) {
    // 先查开关再格式化 — 非 debug 模式跳过 4KB 栈 buffer 格式化开销
    if (!g_debugEnabled.load()) return;
    va_list args;
    va_start(args, fmt);
    dbgPrintLevelV(1, fmt, args);
    va_end(args);
}

void dbgPrintLevel(int level, const char* fmt, ...) {
    if (!g_debugEnabled.load()) return;
    va_list args;
    va_start(args, fmt);
    dbgPrintLevelV(level, fmt, args);
    va_end(args);
}

// ── 查询 API ───────────────────────────────────────────────────────────────
LogInfo logQueryInfo() {
    LogInfo info;
    info.enabled = g_debugEnabled.load();
    std::lock_guard<std::mutex> lk(g_logMtx);
    info.path = g_logPath;
    info.fileLines = g_fileLines;
    info.sessionFirstFileLine = g_sessionFirstFileLine;
    info.sessionLines = g_sessionLines;
    info.ringDropped = g_ringDroppedOverflow;
    if (g_logFile) {
        fflush(g_logFile);
        _fseeki64(g_logFile, 0, SEEK_END);
        info.fileBytes = _ftelli64(g_logFile);
    }
    return info;
}

std::vector<std::pair<long long, std::string>> logTailLines(int n) {
    std::vector<std::pair<long long, std::string>> out;
    if (n <= 0) return out;
    std::lock_guard<std::mutex> lk(g_logMtx);
    if (g_logFile) fflush(g_logFile);
    int count = 0;
    for (auto it = g_ring.rbegin(); it != g_ring.rend() && count < n; ++it, ++count)
        out.push_back(*it);
    std::reverse(out.begin(), out.end());
    return out;
}

std::vector<std::pair<long long, std::string>> logReadLines(long long fromLine, int n) {
    std::vector<std::pair<long long, std::string>> out;
    if (fromLine < 1 || n <= 0) return out;
    std::lock_guard<std::mutex> lk(g_logMtx);
    if (!g_logFile || g_logPathW.empty()) return out;
    fflush(g_logFile);
    FILE* f = _wfopen(g_logPathW.c_str(), L"rb");
    if (!f) return out;
    // 跳过BOM
    char bom[3];
    if (fread(bom, 1, 3, f) != 3 || (unsigned char)bom[0] != 0xEF) {
        // 无BOM: 回到开头
        _fseeki64(f, 0, SEEK_SET);
    }
    long long lineNo = 0;
    char buf[64 * 1024];
    std::string cur;
    size_t got;
    while (out.size() < (size_t)n && (got = fread(buf, 1, sizeof(buf), f)) > 0) {
        for (size_t i = 0; i < got; i++) {
            if (buf[i] == '\n') {
                lineNo++;
                if (lineNo >= fromLine) {
                    if (!cur.empty() && cur.back() == '\r') cur.pop_back();
                    out.emplace_back(lineNo, cur);
                    if (out.size() >= (size_t)n) break;
                }
                cur.clear();
            } else {
                cur.push_back(buf[i]);
            }
        }
        // 未到目标行前不累积cur
        if (lineNo < fromLine && cur.size() > 4096) cur.clear();
    }
    fclose(f);
    return out;
}

// 小写化辅助(ASCII; 中文UTF-8字节原样参与比较 — 搜索词原样匹配)
static bool containsCI(const std::string& hay, const std::string& needle) {
    if (needle.empty()) return true;
    if (hay.size() < needle.size()) return false;
    auto tolowerA = [](char c) -> char {
        return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
    };
    // ASCII快速路径: needle全ASCII
    bool ascii = true;
    for (char c : needle)
        if ((unsigned char)c >= 0x80) { ascii = false; break; }
    if (ascii) {
        size_t n = needle.size();
        for (size_t i = 0; i + n <= hay.size(); i++) {
            size_t j = 0;
            for (; j < n; j++)
                if (tolowerA(hay[i + j]) != tolowerA(needle[j])) break;
            if (j == n) return true;
        }
        return false;
    }
    return hay.find(needle) != std::string::npos;  // 非ASCII: 精确字节匹配
}

std::vector<std::pair<long long, std::string>> logSearchLines(const std::string& q,
                                                              int limit, bool fromEnd) {
    std::vector<std::pair<long long, std::string>> out;
    if (limit <= 0) limit = 100;
    std::lock_guard<std::mutex> lk(g_logMtx);
    if (!g_logFile || g_logPathW.empty()) return out;
    fflush(g_logFile);
    FILE* f = _wfopen(g_logPathW.c_str(), L"rb");
    if (!f) return out;
    char bom[3];
    if (fread(bom, 1, 3, f) != 3 || (unsigned char)bom[0] != 0xEF)
        _fseeki64(f, 0, SEEK_SET);
    long long lineNo = 0;
    char buf[64 * 1024];
    std::string cur;
    std::vector<std::pair<long long, std::string>> all;
    size_t got;
    while ((got = fread(buf, 1, sizeof(buf), f)) > 0) {
        for (size_t i = 0; i < got; i++) {
            if (buf[i] == '\n') {
                lineNo++;
                if (containsCI(cur, q)) {
                    if (!cur.empty() && cur.back() == '\r') cur.pop_back();
                    all.emplace_back(lineNo, cur);
                }
                cur.clear();
            } else {
                cur.push_back(buf[i]);
            }
        }
    }
    if (!cur.empty() && containsCI(cur, q)) {
        all.emplace_back(lineNo + 1, cur);
    }
    fclose(f);
    if (fromEnd) {
        // 取最新 limit 条(保持行号顺序)
        size_t start = all.size() > (size_t)limit ? all.size() - (size_t)limit : 0;
        for (size_t i = start; i < all.size(); i++) out.push_back(std::move(all[i]));
    } else {
        for (size_t i = 0; i < all.size() && i < (size_t)limit; i++)
            out.push_back(std::move(all[i]));
    }
    return out;
}

bool logClearAll() {
    std::lock_guard<std::mutex> lk(g_logMtx);
    if (g_logPathW.empty()) return false;
    closeLogFileLocked();
    FILE* f = _wfopen(g_logPathW.c_str(), L"wb");
    if (!f) return false;
    fwrite("\xEF\xBB\xBF", 1, 3, f);
    fclose(f);
    g_ring.clear();
    g_ringBytes = 0;
    g_fileLines = 0;
    g_sessionFirstFileLine = 1;
    g_sessionLines = 0;
    g_bytesSinceCheck = 0;
    // 日志仍启用则重开句柄
    if (g_debugEnabled.load()) {
        g_logFile = _wfopen(g_logPathW.c_str(), L"ab");
        if (g_logFile) g_logReady = true;
    }
    return true;
}

// ── 定期日志维护(风主令#11045) ─────────────────────────────────────────────
// %TEMP% 内本程序全部日志(固定名清单 + fcc_*.log/fcc_*.txt 通配兜底, 含历史
// 版本遗留)总大小超 500MB 时:
//   1) 主日志 > 200MB → 压缩保留最新一半(句柄开着走会话感知压缩);
//   2) 仍超 400MB 水位 → 其余日志按最后写入时间从旧到新截断(BOM空文件);
//   3) 极端兜底(理论上到不了): 全部截断后仍超 500MB 预算 → 清空主日志。
// 其他进程/本进程的 append 句柄经 _SH_DENYNO 共享, 截断后 CRT "a" 模式
// 每次写前强制 seek 到 EOF, 继续追加到新文件尾, 不需对方配合。
// 主循环每帧调用(内部 60s 节流 + 并发防重入), 与日志开关无关。
void logHousekeepingTick() {
#ifdef _WIN32
    static std::atomic<bool> s_busy{false};
    bool idle = false;
    if (!s_busy.compare_exchange_strong(idle, true)) return;
    struct BusyGuard {
        std::atomic<bool>& f;
        ~BusyGuard() { f.store(false); }
    } guard{s_busy};

    static double s_last = -1e9;
    double now = nowSec();
    if (now - s_last < kHousekeepIntervalSec) return;
    s_last = now;

    std::wstring tmp = tempDirW();
    if (tmp.empty()) return;

    struct Ent {
        std::wstring path;
        long long size;
        FILETIME ft;
        bool isMain;   // fcc_log.txt — 只能经压缩路径缩小(保行号映射)
    };
    std::vector<Ent> ents;
    long long total = 0;
    auto addEnt = [&](const std::wstring& p) {
        WIN32_FILE_ATTRIBUTE_DATA fad;
        if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fad))
            return;
        if (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return;
        long long sz = ((long long)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
        ents.push_back({p, sz, fad.ftLastWriteTime,
                        wcscmp(p.c_str() + tmp.size(), L"fcc_log.txt") == 0});
        total += sz;
    };
    for (const wchar_t* name : kFccLogNamesW) addEnt(tmp + name);
    // 通配兜底: %TEMP% 根下本程序命名域的 fcc_*.log / fcc_*.txt(含历史
    // 版本遗留与新模块未登记的日志)也计入预算; 不递归、不碰其它前缀。
    {
        WIN32_FIND_DATAW fd;
        size_t n0 = ents.size();
        for (const wchar_t* pat : {L"fcc_*.log", L"fcc_*.txt"}) {
            HANDLE h = FindFirstFileW((tmp + pat).c_str(), &fd);
            if (h == INVALID_HANDLE_VALUE) continue;
            do {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                std::wstring p = tmp + fd.cFileName;
                bool dup = false;
                for (size_t i = 0; i < ents.size() && !dup; i++)
                    if (_wcsicmp(ents[i].path.c_str(), p.c_str()) == 0) dup = true;
                if (!dup) addEnt(p);
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
        (void)n0;
    }
    if (total <= kTotalLogBudgetBytes) return;

    // 1) 主日志压缩(会话感知优先)
    for (auto& e : ents) {
        if (!e.isMain || e.size <= kCompactKeepBytes) continue;
        {
            std::lock_guard<std::mutex> lk(g_logMtx);
            if (g_logReady) {
                compactLogFileLocked();
            } else {
                compactFileKeepTailW(e.path, kCompactKeepBytes);
            }
        }
        WIN32_FILE_ATTRIBUTE_DATA fad;
        if (GetFileAttributesExW(e.path.c_str(), GetFileExInfoStandard, &fad)) {
            long long nsz =
                ((long long)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
            total += nsz - e.size;
            e.size = nsz;
        }
        break;  // 清单内主日志仅一份
    }
    if (total <= kHousekeepTargetBytes) return;

    // 2) 其余日志最旧优先截断, 回落到水位
    std::sort(ents.begin(), ents.end(), [](const Ent& a, const Ent& b) {
        if (a.ft.dwHighDateTime != b.ft.dwHighDateTime)
            return a.ft.dwHighDateTime < b.ft.dwHighDateTime;
        return a.ft.dwLowDateTime < b.ft.dwLowDateTime;
    });
    for (const auto& e : ents) {
        if (total <= kHousekeepTargetBytes) break;
        if (e.isMain || e.size <= 0) continue;
        FILE* f = _wfopen(e.path.c_str(), L"wb");
        if (!f) continue;
        fwrite("\xEF\xBB\xBF", 1, 3, f);
        fclose(f);
        total -= e.size;
    }

    // 3) 极端兜底: 仍超总预算(主日志压缩失败等) → 清空主日志
    if (total > kTotalLogBudgetBytes) logClearAll();
#endif
}
