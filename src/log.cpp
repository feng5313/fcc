// ============================================================================
// fcc — 统一日志实现
// 单一文件 %TEMP%\fcc_log.txt（追加, 跨会话保留, BOM 头）
// 行格式: "2026-10-02 08:15:33.123 [D/I/W] 文本"
// 大小控制(风主令#11045/#12459): 禁止压缩 — 主日志配额 128MB,
// 启动时/定期/写入量触发检查, 超限直接清空重建(BOM 空文件重新起步);
// %TEMP% 内全部 fcc 日志总预算 500MB — logHousekeepingTick() 定期(60s)
// 聚合清理(超配额主日志清空 + 其余最旧优先截断)。
// 内存环形缓冲(64k行)加速 tail; read/search 顺序扫描文件(调用前 flush)。
// 线程: 任意线程可写(互斥); 查询API线程安全。
// ============================================================================
#include "crt_safe.h"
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
#include <io.h>
#include <mutex>
#include <string>
#include <thread>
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

// 大小/节奏阈值集中一处(风主令#11045/#12459): 交付=constexpr; 单测
// (-DLOG_TESTS)可注入小阈值加速 — 只改参数, 逻辑路径与交付完全一致。
struct LogLimits {
    long long maxLogBytes;           // 主日志配额(超限清空重建, 禁止压缩)
    long long checkIntervalBytes;    // 写入量触发检查间隔
    double checkIntervalSec;         // 时间触发检查间隔
    long long totalBudgetBytes;      // %TEMP% 内全部 fcc 日志总预算
    long long housekeepTargetBytes;  // 超预算清理回落水位
    double housekeepIntervalSec;     // housekeeping 节流间隔
};
constexpr LogLimits kProdLogLimits = {
    128LL * 1024 * 1024,   // maxLogBytes(风主令#12459: 禁压缩, 最大128MB)
    32LL * 1024 * 1024,    // checkIntervalBytes
    60.0,                  // checkIntervalSec
    500LL * 1024 * 1024,   // totalBudgetBytes
    400LL * 1024 * 1024,   // housekeepTargetBytes
    60.0};                 // housekeepIntervalSec
#ifdef LOG_TESTS
LogLimits g_logLim = kProdLogLimits;  // 单测可改写
#else
const LogLimits& g_logLim = kProdLogLimits;  // 交付=只读引用(零开销)
#endif
constexpr size_t kRingMaxLines = 65536;                   // 环形缓冲行数上限
constexpr size_t kRingMaxBytes = 16 * 1024 * 1024;        // 环形缓冲字节上限
double g_housekeepLastTick = -1e9;  // logHousekeepingTick 上次运行(节流)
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

// ── (#2678) 异步文件写 — 关键路径零磁盘IO ─────────────────────────────────
// 旧模型: 日志锁内 fwrite+逐行fflush(同步磁盘IO) — 磁盘IO饱和时所有打日志的
// 线程排队/冻结(watchdog/debug-server/主循环全部依赖日志=全进程连锁死锁,
// xin实锤: 主线程卡stderr管道write, watchdog等日志锁, 40线程全冻结)。
// 新模型: 锁内只做 ring 更新+入队(内存操作); 后台线程批量 fwrite+单次
// fflush。锁序恒定 g_logMtx → g_fileMtx(单向, 无死锁)。
std::mutex g_fileMtx;                     // g_logFile 的所有IO操作
std::deque<std::string> g_logQueue;       // 待写盘行(含换行; 锁g_logMtx)
size_t g_logQueueBytes = 0;
constexpr size_t kQueueMaxBytes = 8 * 1024 * 1024;   // 待写盘上限(超限丢最旧)
uint64_t g_logQueueDropped = 0;           // 队列溢出丢弃行数(诊断)
std::condition_variable g_logCV;
std::thread g_logWriter;
std::atomic<bool> g_logWriterRunning{false};
std::atomic<uint64_t> g_logClearGen{0};     // 外部清空代数(externalClearLocked递增)
std::atomic<bool> g_writerBusy{false};     // 写线程持批在飞(flush未完成)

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

#ifdef LOG_TESTS
std::wstring g_testTempDirW;  // 单测沙箱目录(带尾反斜杠; 空=真实%TEMP%)
#endif

// %TEMP% 宽字符路径(带尾反斜杠; 失败返回空)
std::wstring tempDirW() {
#ifdef LOG_TESTS
    if (!g_testTempDirW.empty()) return g_testTempDirW;
#endif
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
    FILE* f = fcc::wfopen(wpath.c_str(), L"rb");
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

// drain=false(清空路径): 仅关文件不动队列 — 队列内容归属由调用方决定
// (内部清空:队列是触发行之后的行,须存活写新文件; 外部清空:先清队列再调)。
void closeLogFileLocked(bool drain = true) {
    // (#2678) 关闭前把待写队列落盘(锁序 log→file 恒定)
    if (drain && !g_logQueue.empty() && g_logFile) {
        std::deque<std::string> batch;
        batch.swap(g_logQueue);
        g_logQueueBytes = 0;
        std::lock_guard<std::mutex> flk(g_fileMtx);
        if (g_logFile) {   // 二次确认(持file锁后)
            for (auto& l : batch) {
                fwrite(l.data(), 1, l.size(), g_logFile);
                g_fileLines++;
                g_bytesSinceCheck += (long long)l.size();
            }
            fflush(g_logFile);
        }
    }
    if (g_logFile) {
        std::lock_guard<std::mutex> flk(g_fileMtx);
        fflush(g_logFile);
        fclose(g_logFile);
        g_logFile = nullptr;
    }
    g_logReady = false;
}

// 截断为 BOM 空文件 — housekeeping 截断他日志 / 主日志超限清空共用。
bool truncateToBomW(const std::wstring& path) {
    FILE* f = fcc::wfopen(path.c_str(), L"wb");
    if (!f) return false;
    fwrite("\xEF\xBB\xBF", 1, 3, f);
    fclose(f);
    return true;
}

// 清空主日志(禁止压缩 — 风主令#12459, 超限处理即整体清空重建):
// 重写为 BOM 空文件, 会话计数/行号基准/环形缓冲复位, 常开句柄自动重开。
// 调用方持有 g_logMtx。内部清空(写线程maybeCompact)与外部清空共用;
// 不动待写队列 — 归属由调用方决定(内部清空=存活行, 外部清空先清)。
bool clearLogFileLocked() {
    if (g_logPathW.empty()) return false;
    bool reopen = (g_logFile != nullptr) || g_debugEnabled.load();
    closeLogFileLocked(false);   // 仅关文件; 队列由调用方处置
    if (!truncateToBomW(g_logPathW)) {
        if (reopen) {
            std::lock_guard<std::mutex> flk(g_fileMtx);
            g_logFile = fcc::wfopen(g_logPathW.c_str(), L"ab");
            if (g_logFile) g_logReady = true;
        }
        return false;  // 清空失败保持原状, 下次再试
    }
    g_ring.clear();
    g_ringBytes = 0;
    g_fileLines = 0;
    g_sessionFirstFileLine = 1;
    g_sessionLines = 0;
    g_bytesSinceCheck = 0;
    if (reopen) {
        std::lock_guard<std::mutex> flk(g_fileMtx);
        g_logFile = fcc::wfopen(g_logPathW.c_str(), L"ab");
        if (g_logFile) g_logReady = true;
    }
    return true;
}

// (#2678) 外部清空(logClearAll/housekeeping): 清空时点之前的一切待落盘
// 内容(写线程在飞批+待写队列)一并作废。gen++先于close(锁序log→file恒定),
// 写线程在file锁内复查gen — 旧批行要么随旧文件被truncate消亡, 要么被
// 拦截, 绝不污染清空后的新文件。清空后新入队行正常写新文件。
bool externalClearLocked() {
    g_logClearGen.fetch_add(1);
    g_logQueue.clear();
    g_logQueueBytes = 0;
    return clearLogFileLocked();
}

// 定期/定量触发的大小检查(调用方持有 g_logMtx): 超配额 → 清空重建
// 返回true=本次触发了内部清空(调用方flushBatchToDisk据此重建ring)
bool maybeCompactLocked() {
    if (!g_logFile) return false;
    double now = nowSec();
    if (g_lastCheckTime == 0) g_lastCheckTime = now;
    if (g_bytesSinceCheck < g_logLim.checkIntervalBytes &&
        now - g_lastCheckTime < g_logLim.checkIntervalSec)
        return false;
    g_lastCheckTime = now;
    g_bytesSinceCheck = 0;
    long long size = 0;
    {
        std::lock_guard<std::mutex> flk(g_fileMtx);   // (#2678) 文件IO串行
        if (!g_logFile) return false;
        _fseeki64(g_logFile, 0, SEEK_END);
        size = _ftelli64(g_logFile);
    }   // 先释放file锁再clear(clear内部自取, 防同线程重锁死锁)
    if (size > g_logLim.maxLogBytes) return clearLogFileLocked();
    return false;
}

} // namespace

// (#2678) 后台写线程(定义在下方"核心写入"区, setDebugEnabled启动需要前向声明)
static void logWriterThread();

void setDebugEnabled(bool enabled, const std::string& logDir) {
    bool wasEnabled = g_debugEnabled.exchange(enabled);
    (void)wasEnabled;
#ifdef _WIN32
    if (!enabled) {
        // (#2678) 先停写线程(其退出前排空待写队列), 锁外join防锁交叉;
        // 再关文件(残留队列由close内drain兜底)
        g_logWriterRunning.store(false);
        g_logCV.notify_all();
        if (g_logWriter.joinable()) g_logWriter.join();
        std::lock_guard<std::mutex> lk(g_logMtx);
        closeLogFileLocked();
        return;  // 关闭: 保留文件内容(跨会话日志)
    }
    bool alreadyReady = false;
    {
        std::lock_guard<std::mutex> lk(g_logMtx);
        alreadyReady = g_logReady;
        if (alreadyReady) {
            // 已开启(幂等)
        } else {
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

    // 既有文件行数(供行号定位); 超限清空重建(禁止压缩 — 风主令#12459)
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
    bool truncated = false;
    if (existBytes > g_logLim.maxLogBytes) {
        // 清空为 BOM 空文件重新起步(此时未开常开句柄)
        truncated = truncateToBomW(wpath);
        if (truncated) existLines = 0;
    }

    // 常开追加句柄
    g_logFile = fcc::wfopen(wpath.c_str(), L"ab");
    if (!g_logFile) return;
    bool emptyFile = (existBytes == 0);
    // 全新 0 字节文件补 BOM; 清空重建的文件已含 BOM 不重复写
    // (#2678) 初始写入走file锁(与后台写线程串行)
    {
        std::lock_guard<std::mutex> flk(g_fileMtx);
        if (emptyFile && !truncated) fwrite("\xEF\xBB\xBF", 1, 3, g_logFile);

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
    }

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
        }  // else(!alreadyReady) — 初始化完成
    }  // g_logMtx 作用域
    // (#2678) 启动后台写线程(锁外); 幂等
    if (!g_logWriterRunning.exchange(true)) {
        g_logWriter = std::thread(logWriterThread);
    }
    g_logCV.notify_all();   // 唤醒消化队列(含刚入队的session分隔行)
#endif
}

std::string getLogDir() { return g_logDir; }

bool logDebugEnabled() { return g_debugEnabled.load(); }

std::string logFilePath() {
    std::lock_guard<std::mutex> lk(g_logMtx);
    return g_logPath;
}

// ── 核心写入 ───────────────────────────────────────────────────────────────
// (#2678) ring追加(seq=++g_sessionLines, 超限裁旧) — 入队与内部清空重建共用。
// line=含时间戳前缀的完整行(带\n); 调用方持有 g_logMtx。
static void ringAppendLocked(const std::string& line) {
    g_sessionLines++;
    std::string rt = line.substr(0, line.size() - 1);   // 去换行
    g_ringBytes += rt.size() + sizeof(std::string) + 16;
    g_ring.emplace_back(g_sessionLines, std::move(rt));
    while (g_ring.size() > kRingMaxLines || g_ringBytes > kRingMaxBytes) {
        if (g_ring.empty()) break;
        g_ringBytes -= (g_ring.front().second.size() + sizeof(std::string) + 16);
        g_ring.pop_front();
        g_ringDroppedOverflow = true;
    }
}

// (#2678) 批量落盘(锁外调用)。逐条 fwrite+逐条量检查 — 与旧同步模型的
// 清空触发时点严格一致(超限条本身被清, 其后条目保留写入新文件)。
// 外部清空(externalClearLocked)gen++先于其close(锁序log→file): 写线程在
// file锁内复查gen — 旧批行要么先持锁写入随后被truncate的旧文件(=丢弃),
// 要么被此检查拦截, 绝不污染清空后的新文件。
// 内部清空(本函数maybeCompact触发): 批次剩余+待写队列全部是触发行之后
// 的行 — 剩余继续写新文件, ring重建=剩余+队列重编号1..N(与同步模型
// 逐行写语义一致; ring在入队时登记, 不重建会丢失这批行)。
static void flushBatchToDisk(std::deque<std::string>& batch) {
    uint64_t gen0 = 0;
    {
        std::lock_guard<std::mutex> lk(g_logMtx);
        gen0 = g_logClearGen.load();
    }
    for (size_t i = 0; i < batch.size(); i++) {
        {
            std::lock_guard<std::mutex> flk(g_fileMtx);
            if (!g_logFile || g_logClearGen.load() != gen0) return;
            fwrite(batch[i].data(), 1, batch[i].size(), g_logFile);
            fflush(g_logFile);
        }
        {
            std::lock_guard<std::mutex> lk(g_logMtx);
            if (g_logClearGen.load() != gen0) return;  // 外部清空: 计数跳过(行已随旧文件消亡)
            g_fileLines++;
            g_bytesSinceCheck += (long long)batch[i].size();
            if (maybeCompactLocked()) {
                // 内部清空: ring已复位, 重建=批次剩余+待写队列(seq 1..N)
                for (size_t k = i + 1; k < batch.size(); k++)
                    ringAppendLocked(batch[k]);
                for (auto& q : g_logQueue) ringAppendLocked(q);
            }
        }
    }
}

// (#2678) 后台写线程: 批量落盘 + 低频大小检查。BELOW_NORMAL 不抢主线程CPU。
static void logWriterThread() {
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
    while (true) {
        std::deque<std::string> batch;
        {
            std::unique_lock<std::mutex> lk(g_logMtx);
            g_logCV.wait(lk, [] {
                return !g_logQueue.empty() || !g_logWriterRunning.load();
            });
            if (g_logQueue.empty()) return;   // stop且队列已清空
            batch.swap(g_logQueue);
            g_logQueueBytes = 0;
            g_writerBusy.store(true, std::memory_order_release);
        }
        flushBatchToDisk(batch);   // 逐条落盘+量检查(内部含maybeCompact)
        g_writerBusy.store(false, std::memory_order_release);
    }
}

// (#2678) 同步排干等待(查询/诊断路径用, 低频): 等写线程消化完队列+在飞
// 批次 — "队列空"不等于"已落盘"(写线程可能持批未完成, 计数未更新)。
// 只等不代写: 双flush并发会在file锁上逐行交错打乱文件行序(违反FIFO,
// 行号映射错乱); 超时(磁盘IO饱和等极端态)带积压返回 — 查询数据可能
// 滞后但恒一致(ring是tail权威), 查询线程绝不因此挂死。
static void drainLogQueue() {
    for (int i = 0; i < 2000; i++) {   // 最多~2s(写批毫秒级, 兜底防挂)
        bool idle;
        {
            std::lock_guard<std::mutex> lk(g_logMtx);
            idle = g_logQueue.empty() && !g_writerBusy.load(std::memory_order_acquire);
        }
        if (idle) return;
        Sleep(1);
    }
}

void logFlushSync() { drainLogQueue(); }

// 进程退出兜底: 停写线程(其退出前排空队列) — main后静态析构, 幂等
struct LogShutdownGuard {
    ~LogShutdownGuard() {
        g_logWriterRunning.store(false);
        g_logCV.notify_all();
        if (g_logWriter.joinable()) g_logWriter.join();
        std::lock_guard<std::mutex> flk(g_fileMtx);
        if (g_logFile) fflush(g_logFile);
    }
};
static LogShutdownGuard g_logShutdownGuard;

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

    // ring登记(不含换行) — 先于队列入队(line随后被move)
    ringAppendLocked(line);
    // (#2678) 入待写队列, 后台线程批量落盘 — 关键路径零磁盘IO
    g_logQueueBytes += line.size();
    g_logQueue.emplace_back(std::move(line));
    while (g_logQueueBytes > kQueueMaxBytes) {
        g_logQueueBytes -= g_logQueue.front().size();
        g_logQueue.pop_front();
        g_logQueueDropped++;
    }
    if (g_logQueue.size() == 1) g_logCV.notify_one();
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
    // (#2678) stderr同步写在管道满时永久阻塞(实测: start /b继承无读者
    // 管道→主线程卡write, watchdog/debug-server等日志锁→40线程全冻结)。
    // 仅交互控制台(FILE_TYPE_CHAR)输出; 管道/重定向/无效句柄跳过。
    static thread_local int t_stderrKind = -1;   // -1未查 0跳过 1输出
    if (t_stderrKind < 0) {
        HANDLE h = (HANDLE)_get_osfhandle(_fileno(stderr));
        t_stderrKind = (h != INVALID_HANDLE_VALUE &&
                        h != (HANDLE)-2 &&
                        GetFileType(h) == FILE_TYPE_CHAR) ? 1 : 0;
    }
    if (t_stderrKind == 1) {
        fwrite(buf, 1, (size_t)n, stderr);
        fflush(stderr);
    }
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
    drainLogQueue();   // (#2678) 排干待写队列, 保证文件统计最新
    std::lock_guard<std::mutex> lk(g_logMtx);
    info.path = g_logPath;
    info.fileLines = g_fileLines;
    info.sessionFirstFileLine = g_sessionFirstFileLine;
    info.sessionLines = g_sessionLines;
    info.ringDropped = g_ringDroppedOverflow;
    {
        std::lock_guard<std::mutex> flk(g_fileMtx);
        if (g_logFile) {
            fflush(g_logFile);
            _fseeki64(g_logFile, 0, SEEK_END);
            info.fileBytes = _ftelli64(g_logFile);
        }
    }
    return info;
}

std::vector<std::pair<long long, std::string>> logTailLines(int n) {
    std::vector<std::pair<long long, std::string>> out;
    if (n <= 0) return out;
    std::lock_guard<std::mutex> lk(g_logMtx);
    int count = 0;
    for (auto it = g_ring.rbegin(); it != g_ring.rend() && count < n; ++it, ++count)
        out.push_back(*it);
    std::reverse(out.begin(), out.end());
    return out;
}

std::vector<std::pair<long long, std::string>> logReadLines(long long fromLine, int n) {
    std::vector<std::pair<long long, std::string>> out;
    if (fromLine < 1 || n <= 0) return out;
    drainLogQueue();   // (#2678) 待写行落盘后再读文件
    std::lock_guard<std::mutex> lk(g_logMtx);
    if (!g_logFile || g_logPathW.empty()) return out;
    {
        std::lock_guard<std::mutex> flk(g_fileMtx);
        if (g_logFile) fflush(g_logFile);
    }
    FILE* f = fcc::wfopen(g_logPathW.c_str(), L"rb");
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
    drainLogQueue();   // (#2678) 待写行落盘后再搜文件
    std::lock_guard<std::mutex> lk(g_logMtx);
    if (!g_logFile || g_logPathW.empty()) return out;
    {
        std::lock_guard<std::mutex> flk(g_fileMtx);
        if (g_logFile) fflush(g_logFile);
    }
    FILE* f = fcc::wfopen(g_logPathW.c_str(), L"rb");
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
    return externalClearLocked();   // (#2678) 外部清空: gen++作废在飞批+清队列
}

// ── 定期日志维护(风主令#11045/#12459) ─────────────────────────────────────
// %TEMP% 内本程序全部日志(固定名清单 + fcc_*.log/fcc_*.txt 通配兜底, 含历史
// 版本遗留)总大小超 500MB 时:
//   1) 主日志 > 128MB 配额 → 清空重建(禁止压缩 — 风主令#12459;
//      句柄开着走会话感知清空);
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

    double now = nowSec();
    if (now - g_housekeepLastTick < g_logLim.housekeepIntervalSec) return;
    g_housekeepLastTick = now;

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
    if (total <= g_logLim.totalBudgetBytes) return;

    // 1) 主日志超配额 → 清空重建(会话感知优先; 禁止压缩 — 风主令#12459)
    for (auto& e : ents) {
        if (!e.isMain || e.size <= g_logLim.maxLogBytes) continue;
        {
            std::lock_guard<std::mutex> lk(g_logMtx);
            if (g_logReady) {
                externalClearLocked();   // (#2678) 外部清空: 作废在飞批+清队列
            } else {
                truncateToBomW(e.path);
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
    if (total <= g_logLim.housekeepTargetBytes) return;

    // 2) 其余日志最旧优先截断, 回落到水位
    std::sort(ents.begin(), ents.end(), [](const Ent& a, const Ent& b) {
        if (a.ft.dwHighDateTime != b.ft.dwHighDateTime)
            return a.ft.dwHighDateTime < b.ft.dwHighDateTime;
        return a.ft.dwLowDateTime < b.ft.dwLowDateTime;
    });
    for (const auto& e : ents) {
        if (total <= g_logLim.housekeepTargetBytes) break;
        if (e.isMain || e.size <= 0) continue;
        if (!truncateToBomW(e.path)) continue;
        total -= e.size;
    }

    // 3) 极端兜底: 仍超总预算(主日志清空失败等) → 清空主日志
    if (total > g_logLim.totalBudgetBytes) logClearAll();
#endif
}

// ============================================================================
// 测试钩子(-DLOG_TESTS; 交付版不含) — tests/log/log_tests.cpp 注入沙箱目录、
// 小阈值与状态重置; 逻辑路径与交付完全一致。
// ============================================================================
#ifdef LOG_TESTS
void setLogLimitsForTest(long long maxLogBytes, long long checkIntervalBytes,
                         double checkIntervalSec, long long totalBudgetBytes,
                         long long housekeepTargetBytes,
                         double housekeepIntervalSec) {
    g_logLim = {maxLogBytes, checkIntervalBytes, checkIntervalSec,
                totalBudgetBytes, housekeepTargetBytes, housekeepIntervalSec};
}

void setLogTempDirForTest(const char* utf8Dir) {
    g_testTempDirW.clear();
    if (!utf8Dir || !*utf8Dir) return;
    int n = MultiByteToWideChar(CP_UTF8, 0, utf8Dir, -1, nullptr, 0);
    if (n <= 1) return;
    std::wstring w((size_t)n - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8Dir, -1, w.data(), n);
    if (!w.empty() && w.back() != L'\\') w += L'\\';
    g_testTempDirW = w;
}

void resetLogHousekeepingForTest() { g_housekeepLastTick = -1e9; }

// (#2678) 异步写模型下单测直读文件前排干队列(与交付路径一致的同步点)
void logDrainForTest() { drainLogQueue(); }

void resetLogStateForTest() {
    std::lock_guard<std::mutex> lk(g_logMtx);
    closeLogFileLocked();
    g_logPath.clear();
    g_logDir.clear();
    g_logPathW.clear();
    g_fileLines = 0;
    g_sessionFirstFileLine = 0;
    g_sessionLines = 0;
    g_bytesSinceCheck = 0;
    g_lastCheckTime = 0;
    g_ringDroppedOverflow = false;
    g_ring.clear();
    g_ringBytes = 0;
    g_housekeepLastTick = -1e9;
}
#endif  // LOG_TESTS
