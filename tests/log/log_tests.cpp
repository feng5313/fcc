// ============================================================================
// tests/log — 日志大小控制/清理单元测试（风主令#11045/#12459 验收）
// 独立 main（仿 tests/crash，不引 gtest，不接入 CMake 主目标）：
// -DLOG_TESTS 编入 src/log.cpp 注入钩子（沙箱 %TEMP% + 小阈值），
// 不联网、不触碰真实 %TEMP% 与用户日志；工作目录 build_pay_tests\log_work\。
// 策略（#12459）：禁止压缩 — 主日志配额 128MB 超限直接清空重建(BOM)；
// 总预算 500MB / 回落水位 400MB / housekeeping 60s 节流。
// 小阈值（64KB配额/128KB总预算/96KB水位/4KB检查步进）与生产阈值走完全
// 相同逻辑路径，另含生产规模冒烟。
//
// 编译运行（MSVC 环境，仓库根目录执行）：
//   mkdir build_pay_tests 2>nul
//   cl /nologo /std:c++17 /utf-8 /W3 /EHsc /O2 /MT /DLOG_TESTS /D_CRT_SECURE_NO_WARNINGS ^
//      /Isrc tests\log\log_tests.cpp src\log.cpp ^
//      /Fe:build_pay_tests\log_tests.exe /Fo:build_pay_tests\log\
//   build_pay_tests\log_tests.exe            （可带参数只跑匹配场景, 如 s2）
// 退出码 0=全过，1=有失败；末行打印 `log tests: N passed, M failed`。
//
// 覆盖矩阵：
// | 场景 | 内容 |
// |------|------|
// | S1 启动超限清空 | >配额主日志启动即清空重建：BOM 唯一/旧内容全清/无压缩痕迹/会话行号从1起 |
// | S2 写入触发清空 | 配额内启动不清空；写满检查步进后超限→清空(非压缩)：旧行全清、会话计数/环形缓冲复位、后续写入正常、行号映射=file行1 |
// | S3 logClearAll | 清空=BOM(3B)、计数器/环形缓冲归零、清空后继续写 |
// | S4 housekeeping磁盘路径 | 日志未启用：主日志配额内不动；其余最旧优先截断回落水位；通配兜底计入；非fcc前缀/未登记日志不碰；同名目录跳过 |
// | S4b housekeeping清主日志 | 总量超预算且主日志超配额(日志未启用) → 主日志清空为BOM、较新他日志保留 |
// | S5 housekeeping会话路径 | 日志启用中主日志配额内：不清空, 最旧他日志截断；会话行全保留、行号映射不断 |
// | S5b 会话路径清主日志 | 写触发关闭下主日志超配额 → housekeeping会话感知清空(计数复位+重开句柄), 清空后继续写正常 |
// | S6 节流+预算内no-op | 60s 节流内超预算不动作；预算内不动作；节流解除后最旧优先清到位；主日志≤配额不清不截 |
// | S8 生产规模启动 | 135MB > 128MB 配额 → 启动清空重建(BOM+会话头+写入行, 秒级) |
// | S9 生产规模housekeeping | 530MB 总量 > 500MB 预算 → 超配额主日志(135MB)清空为3B, 385MB插件+10MB crash保留 |
// ============================================================================
#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "log.h"

// ── src/log.cpp 测试钩子（-DLOG_TESTS）─────────────────────────────────────
void setLogLimitsForTest(long long maxLogBytes, long long checkIntervalBytes,
                         double checkIntervalSec, long long totalBudgetBytes,
                         long long housekeepTargetBytes,
                         double housekeepIntervalSec);
void setLogTempDirForTest(const char* utf8Dir);
void resetLogHousekeepingForTest();
void resetLogStateForTest();
void logDrainForTest();   // (#2678) 异步写模型: 直读文件前排干待写队列

// ── 基础设施 ────────────────────────────────────────────────────────────────
static std::wstring g_sandboxW;    // 沙箱 %TEMP%（带尾反斜杠）
static std::string g_sandboxUtf8;  // 同上 UTF-8
static int g_pass = 0, g_fail = 0;

#define CHECK(cond, msg)                                                    \
    do {                                                                    \
        if (cond) {                                                         \
            g_pass++;                                                       \
        } else {                                                            \
            g_fail++;                                                       \
            printf("  [FAIL] %s:%d  %s\n", __func__, __LINE__, msg);        \
        }                                                                   \
    } while (0)

static void initSandbox() {
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring dir(exe);
    size_t slash = dir.find_last_of(L"\\/");
    dir = (slash == std::wstring::npos) ? L"." : dir.substr(0, slash);
    g_sandboxW = dir + L"\\log_work\\";
    std::wstring tmp = g_sandboxW.substr(0, g_sandboxW.size() - 1);
    g_sandboxUtf8.clear();
    for (wchar_t c : tmp) {
        if (c < 0x80) {
            g_sandboxUtf8 += (char)c;
        } else {  // 非 ASCII 路径按 UTF-8 展开（沙箱为本仓库 ASCII 路径，防御）
            g_sandboxUtf8 += '?';
        }
    }
}

static long long fileSizeW(const std::wstring& p) {
    logDrainForTest();   // (#2678) 异步写: 文件状态检查前先落盘
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fad)) return -1;
    if (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return -1;
    return ((long long)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
}

static std::string readAllW(const std::wstring& p) {
    logDrainForTest();   // (#2678) 异步写: 直读文件前先落盘
    FILE* f = _wfopen(p.c_str(), L"rb");
    if (!f) return {};
    std::string out;
    char buf[64 * 1024];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
    fclose(f);
    return out;
}

static std::vector<std::string> readLinesW(const std::wstring& p) {
    std::string raw = readAllW(p);
    std::vector<std::string> lines;
    if (raw.size() >= 3 && (unsigned char)raw[0] == 0xEF) raw.erase(0, 3);
    size_t start = 0;
    while (start <= raw.size()) {
        size_t nl = raw.find('\n', start);
        if (nl == std::string::npos) {
            if (start < raw.size()) lines.push_back(raw.substr(start));
            break;
        }
        std::string L = raw.substr(start, nl - start);
        if (!L.empty() && L.back() == '\r') L.pop_back();
        lines.push_back(L);
        start = nl + 1;
    }
    return lines;
}

static void setMtimeAge(const std::wstring& p, int ageSec) {
    HANDLE h = CreateFileW(p.c_str(), FILE_WRITE_ATTRIBUTES, 0, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    SYSTEMTIME st;
    GetSystemTime(&st);
    FILETIME ft;
    SystemTimeToFileTime(&st, &ft);
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    u.QuadPart -= (ULONGLONG)ageSec * 10000000ULL;
    ft.dwLowDateTime = u.LowPart;
    ft.dwHighDateTime = u.HighPart;
    SetFileTime(h, nullptr, nullptr, &ft);
    CloseHandle(h);
}

// 造一个"BOM + N 个定宽编号行"的日志文件，总字节数≈totalBytes。
// 行格式: tag + %06d + 填充，内容宽 lineW 字节（不含 \n）。
static void makeLog(const wchar_t* name, long long totalBytes, const char* tag,
                    int ageSec, size_t lineW) {
    std::wstring p = g_sandboxW + name;
    FILE* f = _wfopen(p.c_str(), L"wb");
    if (!f) {
        printf("  [FATAL] makeLog 无法创建 %ls\n", name);
        return;
    }
    fwrite("\xEF\xBB\xBF", 1, 3, f);
    long long lines = (totalBytes - 3) / ((long long)lineW + 1);
    std::string pad(lineW > strlen(tag) + 6 ? lineW - strlen(tag) - 6 : 0, 'x');
    char head[32];
    std::string line;
    line.reserve(lineW);
    for (long long i = 1; i <= lines; i++) {
        snprintf(head, sizeof(head), "%s%06lld", tag, i);
        line = head;
        line += pad;
        fwrite(line.data(), 1, line.size(), f);
        fputc('\n', f);
    }
    fclose(f);
    if (ageSec >= 0) setMtimeAge(p, ageSec);
}

// 每个场景前统一复位：关日志→清状态→设阈值→清空并重建沙箱→注入沙箱目录
static void resetAll(bool smallLimits) {
    setDebugEnabled(false);
    resetLogStateForTest();
    if (smallLimits)
        setLogLimitsForTest(64 * 1024, 4 * 1024, 3600.0,
                            128 * 1024, 96 * 1024, 60.0);
    else
        setLogLimitsForTest(128LL << 20, 32LL << 20, 60.0,
                            500LL << 20, 400LL << 20, 60.0);
    std::error_code ec;
    std::filesystem::remove_all(std::filesystem::path(g_sandboxW), ec);
    std::filesystem::create_directories(std::filesystem::path(g_sandboxW), ec);
    setLogTempDirForTest(g_sandboxUtf8.c_str());
}

// 调试转储: 沙箱文件清单 + 主日志头尾行 + LogInfo 计数
static void dumpState(const char* label) {
    printf("  ---- dump(%s) ----\n", label);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((g_sandboxW + L"*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            printf("    %-24ls %10lld B\n", fd.cFileName,
                   ((long long)fd.nFileSizeHigh << 32) | fd.nFileSizeLow);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    auto lines = readLinesW(g_sandboxW + L"fcc_log.txt");
    LogInfo info = logQueryInfo();
    printf("    main=%lld lines | info: bytes=%lld fileLines=%lld first=%lld sess=%lld\n",
           (long long)lines.size(), info.fileBytes, info.fileLines,
           info.sessionFirstFileLine, info.sessionLines);
    for (int i = 0; i < 3 && i < (int)lines.size(); i++)
        printf("    head[%d]: '%s'\n", i, lines[i].substr(0, 72).c_str());
    for (int i = (int)lines.size() - 6; i < (int)lines.size(); i++)
        if (i >= 3) printf("    tail[%d]: '%s'\n", i + 1, lines[i].substr(0, 72).c_str());
    printf("  ---- /dump ----\n");
}

static void reportScenario(const char* name, int passBefore, int failBefore) {
    printf("[%s] %s（本场景 %d 项断言）\n", name,
           g_fail == failBefore ? "PASS" : "FAIL", (g_pass - passBefore));
}

// ── S1 启动超限清空 ────────────────────────────────────────────────────────
static void s1_startupClear() {
    const char* S = "S1 启动超限清空";
    int p0 = g_pass, f0 = g_fail;
    printf("[%s] 沙箱内造 110KB 主日志(1000行) > 64KB 配额, 启动日志...\n", S);
    resetAll(true);
    makeLog(L"fcc_log.txt", 3 + 1000LL * 110, "LINE", 50, 109);
    setDebugEnabled(true);

    LogInfo info = logQueryInfo();
    CHECK(info.enabled, "调试日志已启用");
    CHECK(info.path.compare(0, g_sandboxUtf8.size(), g_sandboxUtf8) == 0,
          "日志路径在沙箱内(注入生效, 不碰真实%TEMP%)");

    std::wstring mainW = g_sandboxW + L"fcc_log.txt";
    LOGI("S1 msg one");
    LOGI("S1 msg two");
    LOGI("S1 msg three");
    info = logQueryInfo();

    std::string raw = readAllW(mainW);
    CHECK(raw.size() >= 3 && (unsigned char)raw[0] == 0xEF &&
              (unsigned char)raw[1] == 0xBB && (unsigned char)raw[2] == 0xBF,
          "文件以BOM开头");
    CHECK(raw.find("LINE000") == std::string::npos,
          "超限旧内容全部清除(清空重建, 非压缩)");
    CHECK(raw.find("compacted") == std::string::npos, "无压缩痕迹(禁止压缩)");
    CHECK(raw.find("\xEF\xBB\xBF", 3) == std::string::npos, "BOM 唯一(不重复写)");

    auto lines = readLinesW(mainW);
    CHECK(lines.size() == 5, "清空重建=空行+会话分隔+3条写入(共5行)");
    CHECK(lines[0].empty(), "首行=空行(会话分隔前导\\n)");
    CHECK(lines[1].find("fcc session") != std::string::npos, "次行=会话分隔行");
    CHECK(lines[2].find("S1 msg one") != std::string::npos, "第3行=首条写入");
    CHECK(info.sessionLines == 3, "会话行数=3");
    CHECK(info.sessionFirstFileLine == 3, "会话首行号=3(清空后从头起)");
    CHECK(info.fileLines == 5, "fileLines=5");
    auto t = logTailLines(3);
    CHECK(t.size() == 3 && t[0].first == 1 && t[2].first == 3, "环形缓冲 seq 1..3");
    auto r = logReadLines(info.sessionFirstFileLine, 1);
    CHECK(r.size() == 1 && r[0].second.find("S1 msg one") != std::string::npos,
          "会话行号映射到首条写入");
    CHECK(info.fileBytes == fileSizeW(mainW), "fileBytes 准确");
    reportScenario(S, p0, f0);
}

// ── S2 写入触发清空 ────────────────────────────────────────────────────────
static void s2_writeTriggerClear() {
    const char* S = "S2 写入触发清空";
    int p0 = g_pass, f0 = g_fail;
    printf("[%s] 造 64903B(<64KB 配额)主日志, 启动后写 45 条×~156B 触发 4KB 检查步进...\n", S);
    resetAll(true);
    makeLog(L"fcc_log.txt", 3 + 590LL * 110, "OLD", 50, 109);
    setDebugEnabled(true);
    std::wstring mainW = g_sandboxW + L"fcc_log.txt";
    auto lines0 = readLinesW(mainW);
    CHECK(!lines0.empty() && lines0[0].rfind("OLD000001", 0) == 0,
          "配额内启动不清空(旧行原样)");

    std::string m120(120, 'm');
    for (int i = 1; i <= 45; i++) LOGI("MSG%03d_%s", i, m120.c_str());
    // 第27条累计≥4KB触发检查: 69KB>64KB配额 → 清空重建; 其后18条+1条追加

    std::string raw = readAllW(mainW);
    CHECK(raw.find("OLD000") == std::string::npos, "超限后旧行全部清除");
    CHECK(raw.find("compacted") == std::string::npos, "无压缩痕迹(禁止压缩)");
    CHECK(raw.find("MSG001") == std::string::npos && raw.find("MSG027") == std::string::npos,
          "清空时点的会话行一并清除(整体清空)");
    CHECK(raw.find("MSG028") != std::string::npos &&
              raw.find("MSG045") != std::string::npos,
          "清空后的写入正常落盘");

    auto lines = readLinesW(mainW);
    CHECK(lines.size() == 18, "清空后=清空时点之后的18条MSG(18行)");
    LogInfo info = logQueryInfo();
    CHECK(info.sessionLines == 18, "会话计数随清空复位(18)");
    CHECK(info.sessionFirstFileLine == 1, "会话首行号复位=1");
    CHECK(info.fileLines == 18, "fileLines=18");
    CHECK(info.fileBytes == fileSizeW(mainW), "fileBytes 准确");
    auto r = logReadLines(1, 1);
    CHECK(r.size() == 1 && r[0].second.find("MSG028") != std::string::npos,
          "行号映射: 文件行1=清空后首条MSG028");
    auto t = logTailLines(18);
    CHECK(t.size() == 18 && t.front().first == 1 && t.back().first == 18,
          "环形缓冲随清空复位 seq 1..18");
    CHECK(t.back().second.find("MSG045") != std::string::npos, "最新写入在尾部");
    reportScenario(S, p0, f0);
}

// ── S3 logClearAll ─────────────────────────────────────────────────────────
static void s3_clearAll() {
    const char* S = "S3 logClearAll";
    int p0 = g_pass, f0 = g_fail;
    printf("[%s] 写 5 条 → 清空 → 再写...\n", S);
    resetAll(true);
    setDebugEnabled(true);
    std::wstring mainW = g_sandboxW + L"fcc_log.txt";
    for (int i = 1; i <= 5; i++) LOGI("C%d", i);
    CHECK(fileSizeW(mainW) > 100, "已写入内容");
    CHECK(logClearAll(), "logClearAll 返回成功");
    CHECK(fileSizeW(mainW) == 3, "清空 = BOM 3 字节");
    LogInfo info = logQueryInfo();
    CHECK(info.fileLines == 0 && info.sessionLines == 0 &&
              info.sessionFirstFileLine == 1,
          "计数器归零");
    CHECK(logTailLines(10).empty(), "环形缓冲已清");
    LOGI("post clear msg");
    info = logQueryInfo();
    CHECK(info.fileLines == 1 && info.sessionLines == 1, "清空后继续写计数正确");
    CHECK(readAllW(mainW).find("post clear msg") != std::string::npos,
          "清空后写入落盘");
    auto t1 = logTailLines(1);
    CHECK(t1.size() == 1 && t1[0].second.find("post clear msg") != std::string::npos,
          "tail 查询恢复");
    reportScenario(S, p0, f0);
}

// ── S4 housekeeping 磁盘路径(日志未启用, 主日志配额内) ────────────────────
static void s4_housekeepingDiskPath() {
    const char* S = "S4 housekeeping磁盘路径";
    int p0 = g_pass, f0 = g_fail;
    printf("[%s] 6 份 fcc 日志共 150KB > 128KB 预算, 主日志40KB配额内, 日志未启用...\n", S);
    resetAll(true);  // g_debugEnabled=false
    makeLog(L"fcc_plugin.log", 3 + 300LL * 100, "PLG", 600, 99);   // 最旧
    makeLog(L"fcc_legacy_video.log", 3 + 300LL * 100, "LGC", 500, 99); // 通配兜底
    makeLog(L"fcc_bake_diag.txt", 3 + 100LL * 100, "BAKE", 400, 99);
    makeLog(L"fccthumb_dbg.log", 3 + 100LL * 100, "THMB", 300, 99);
    makeLog(L"fcc_crash.txt", 3 + 300LL * 100, "CRSH", 200, 99);   // 最新他日志
    makeLog(L"fcc_log.txt", 3 + 400LL * 100, "OLD", 100, 99);      // 主日志(配额内)
    makeLog(L"unrelated.log", 3 + 500LL * 100, "UNRL", 90, 99);    // 非 fcc 前缀
    makeLog(L"fishsize_diag.txt", 3 + 80LL * 100, "FISH", 90, 99); // 未登记
    CreateDirectoryW((g_sandboxW + L"fcc_dir.log").c_str(), nullptr); // 同名目录

    resetLogHousekeepingForTest();
    logHousekeepingTick();

    CHECK(fileSizeW(g_sandboxW + L"fcc_plugin.log") == 3,
          "最旧(600s) fcc_plugin.log 截断为 BOM");
    CHECK(fileSizeW(g_sandboxW + L"fcc_legacy_video.log") == 3,
          "次旧(500s) fcc_*.log 通配兜底日志也截断");
    CHECK(fileSizeW(g_sandboxW + L"fcc_bake_diag.txt") == 3 + 100LL * 100,
          "较新(400s) bake 保留");
    CHECK(fileSizeW(g_sandboxW + L"fccthumb_dbg.log") == 3 + 100LL * 100,
          "较新(300s) thumb 保留");
    CHECK(fileSizeW(g_sandboxW + L"fcc_crash.txt") == 3 + 300LL * 100,
          "最新(200s) crash 保留");
    CHECK(fileSizeW(g_sandboxW + L"fcc_log.txt") == 3 + 400LL * 100,
          "主日志配额内(40KB≤64KB)既不清空也不截断");
    auto lines = readLinesW(g_sandboxW + L"fcc_log.txt");
    CHECK(!lines.empty() && lines[0].rfind("OLD000001", 0) == 0,
          "主日志内容原样保留");
    CHECK(fileSizeW(g_sandboxW + L"unrelated.log") == 3 + 500LL * 100,
          "非 fcc 前缀日志不碰");
    CHECK(fileSizeW(g_sandboxW + L"fishsize_diag.txt") == 3 + 80LL * 100,
          "未登记无前缀日志不碰");
    DWORD attr = GetFileAttributesW((g_sandboxW + L"fcc_dir.log").c_str());
    CHECK(attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY),
          "fcc_*.log 同名目录跳过不删");
    reportScenario(S, p0, f0);
}

// ── S4b housekeeping 清空超配额主日志(磁盘路径) ───────────────────────────
static void s4b_housekeepingClearMain() {
    const char* S = "S4b housekeeping清主日志";
    int p0 = g_pass, f0 = g_fail;
    printf("[%s] 主日志70KB(>64KB配额)+插件70KB=140KB>128KB预算, 日志未启用...\n", S);
    resetAll(true);
    makeLog(L"fcc_log.txt", 3 + 700LL * 100, "OLD", 100, 99);
    makeLog(L"fcc_plugin.log", 3 + 700LL * 100, "PLG", 50, 99);

    resetLogHousekeepingForTest();
    logHousekeepingTick();

    CHECK(fileSizeW(g_sandboxW + L"fcc_log.txt") == 3,
          "超配额主日志清空为BOM(总量回落≤水位, 禁止压缩)");
    CHECK(fileSizeW(g_sandboxW + L"fcc_plugin.log") == 3 + 700LL * 100,
          "清空主日志后已到水位, 较新插件日志保留");
    reportScenario(S, p0, f0);
}

// ── S5 housekeeping 会话路径(日志启用, 主日志配额内, 截最旧他日志) ────────
static void s5_housekeepingSessionPath() {
    const char* S = "S5 housekeeping会话路径";
    int p0 = g_pass, f0 = g_fail;
    printf("[%s] 日志启用中, 总量≈133KB>128KB预算, 主日志41.5KB配额内...\n", S);
    resetAll(true);
    makeLog(L"fcc_log.txt", 3 + 400LL * 100, "OLD", 100, 99); // 40KB≤64KB 不清空
    makeLog(L"fcc_plugin.log", 3 + 620LL * 100, "PLG", 600, 99);
    makeLog(L"fcc_crash.txt", 3 + 150LL * 100, "CRSH", 300, 99);
    makeLog(L"fcc_bake_diag.txt", 3 + 150LL * 100, "BAKE", 290, 99);
    setDebugEnabled(true);
    std::string s110(110, 's');
    for (int i = 1; i <= 10; i++) LOGI("SES%02d_%s", i, s110.c_str());

    resetLogHousekeepingForTest();
    logHousekeepingTick();

    std::wstring mainW = g_sandboxW + L"fcc_log.txt";
    auto lines = readLinesW(mainW);
    long long msz = fileSizeW(mainW);
    // 40KB旧行+分隔行(长度随pid位数57~64)+10条会话行(~145B/条)
    CHECK(msz >= 3 + 40000 + 57 + 1450 && msz <= 3 + 40000 + 64 + 1460,
          "主日志配额内不被清空(40KB旧行+分隔+10条会话行)");
    CHECK(fileSizeW(g_sandboxW + L"fcc_plugin.log") == 3,
          "最旧 plugin 截断为 BOM");
    CHECK(fileSizeW(g_sandboxW + L"fcc_crash.txt") == 3 + 150LL * 100 &&
              fileSizeW(g_sandboxW + L"fcc_bake_diag.txt") == 3 + 150LL * 100,
          "较新 crash/bake 保留");

    LogInfo info = logQueryInfo();
    CHECK(info.sessionLines == 10, "会话行数不变");
    CHECK(info.sessionFirstFileLine == 403, "会话首行号=403(400旧行+空行+分隔)");
    auto r = logReadLines(info.sessionFirstFileLine, 1);
    CHECK(r.size() == 1 && r[0].second.find("SES01") != std::string::npos,
          "会话首行映射 = SES01");
    int sesSeen = 0;
    for (auto& L : lines)
        if (L.find("SES") != std::string::npos) sesSeen++;
    CHECK(sesSeen == 10, "文件内 10 条会话行全保留");
    dumpState("S5");
    reportScenario(S, p0, f0);
}

// ── S5b 会话路径清空超配额主日志(写触发关闭) ──────────────────────────────
static void s5b_housekeepingSessionClear() {
    const char* S = "S5b 会话路径清主日志";
    int p0 = g_pass, f0 = g_fail;
    printf("[%s] 写触发关闭, 主日志写到≈80KB(>64KB配额), housekeeping会话感知清空...\n", S);
    resetAll(true);
    // 关闭写入量触发(步进设1GB), 只有 housekeeping 兜底
    setLogLimitsForTest(64 * 1024, 1LL << 30, 3600.0, 128 * 1024, 96 * 1024, 60.0);
    makeLog(L"fcc_log.txt", 3 + 500LL * 100, "OLD", 100, 99); // 50KB
    makeLog(L"fcc_plugin.log", 3 + 700LL * 100, "PLG", 50, 99);
    setDebugEnabled(true);
    std::string m120(120, 'm');
    for (int i = 1; i <= 200; i++) LOGI("W%03d_%s", i, m120.c_str()); // ≈31KB
    // 主日志≈50KB+31KB=81KB>64KB 配额(写触发已关, 未清)

    resetLogHousekeepingForTest();
    logHousekeepingTick();

    std::wstring mainW = g_sandboxW + L"fcc_log.txt";
    CHECK(fileSizeW(mainW) == 3, "超配额主日志被housekeeping清空为BOM");
    CHECK(fileSizeW(g_sandboxW + L"fcc_plugin.log") == 3 + 700LL * 100,
          "清空主日志后已到水位, 插件日志保留");
    LogInfo info = logQueryInfo();
    CHECK(info.sessionLines == 0 && info.fileLines == 0 &&
              info.sessionFirstFileLine == 1,
          "会话感知清空: 计数全部复位");
    LOGI("post clear write");
    info = logQueryInfo();
    CHECK(info.fileLines == 1 && info.sessionLines == 1, "清空后句柄已重开可写");
    auto r = logReadLines(1, 1);
    CHECK(r.size() == 1 && r[0].second.find("post clear write") != std::string::npos,
          "清空后写入落在文件行1");
    auto t = logTailLines(1);
    CHECK(t.size() == 1 && t[0].first == 1 &&
              t[0].second.find("post clear write") != std::string::npos,
          "环形缓冲复位后 seq 重新从1起");
    reportScenario(S, p0, f0);
}

// ── S6 节流 + 预算内 no-op ────────────────────────────────────────────────
static void s6_throttleAndNoop() {
    const char* S = "S6 节流与no-op";
    int p0 = g_pass, f0 = g_fail;
    printf("[%s] 预算内不动作 → 超预算后 60s 节流内不动作 → 解除后清到位...\n", S);
    resetAll(true);
    makeLog(L"fcc_log.txt", 3 + 100LL * 100, "MAIN", 10, 99);
    makeLog(L"fcc_plugin.log", 3 + 100LL * 100, "PLG", 5, 99);

    resetLogHousekeepingForTest();
    logHousekeepingTick();
    CHECK(fileSizeW(g_sandboxW + L"fcc_log.txt") == 3 + 100LL * 100 &&
              fileSizeW(g_sandboxW + L"fcc_plugin.log") == 3 + 100LL * 100,
          "总量 20KB < 128KB 预算: 不动作");

    makeLog(L"fcc_big.log", 3 + 1300LL * 100, "BIG", 1, 99); // 总量≈150KB 超预算
    logHousekeepingTick();  // 距上次 <60s: 被节流
    CHECK(fileSizeW(g_sandboxW + L"fcc_big.log") == 3 + 1300LL * 100 &&
              fileSizeW(g_sandboxW + L"fcc_plugin.log") == 3 + 100LL * 100,
          "60s 节流内超预算不动作(防抖)");

    resetLogHousekeepingForTest();
    logHousekeepingTick();
    // step1: 主日志 10KB ≤ 64KB 配额不清空; step2 最旧优先: plugin(5s)→big(1s)
    CHECK(fileSizeW(g_sandboxW + L"fcc_plugin.log") == 3, "节流解除后最旧 plugin 截断");
    CHECK(fileSizeW(g_sandboxW + L"fcc_big.log") == 3, "继续截断 big 回落到水位");
    CHECK(fileSizeW(g_sandboxW + L"fcc_log.txt") == 3 + 100LL * 100,
          "主日志 ≤ 配额时既不清空也不截断");
    reportScenario(S, p0, f0);
}

// ── S8 生产规模启动清空(128MB 配额) ───────────────────────────────────────
static void s8_prodScaleStartup() {
    const char* S = "S8 生产规模启动清空";
    int p0 = g_pass, f0 = g_fail;
    constexpr long long MB = 1024 * 1024;
    printf("[%s] 造 135MB 主日志 > 128MB 配额...\n", S);
    resetAll(false);
    makeLog(L"fcc_log.txt", 3 + 135000LL * 1000, "P", 50, 999);
    setDebugEnabled(true);
    std::wstring mainW = g_sandboxW + L"fcc_log.txt";
    LOGI("prod scale msg");
    long long sz = fileSizeW(mainW);
    CHECK(sz < 1024, "超配额启动即清空重建(文件<1KB)");
    std::string raw = readAllW(mainW);
    CHECK(raw.find("P000001") == std::string::npos, "135MB 旧内容全清");
    CHECK(raw.find("prod scale msg") != std::string::npos, "新会话写入正常");
    LogInfo info = logQueryInfo();
    CHECK(info.fileLines == 3 && info.sessionFirstFileLine == 3 &&
              info.sessionLines == 1,
          "清空后行号基准=3(空行+分隔+首条)");
    CHECK(info.fileBytes == sz, "fileBytes 准确");
    reportScenario(S, p0, f0);
}

// ── S9 生产规模 housekeeping(500MB 总预算) ────────────────────────────────
static void s9_prodScaleHousekeep() {
    const char* S = "S9 生产规模housekeeping";
    int p0 = g_pass, f0 = g_fail;
    printf("[%s] 造主日志135MB(>128MB配额)+插件385MB+crash10MB=530MB>500MB预算...\n", S);
    resetAll(false);
    makeLog(L"fcc_log.txt", 3 + 135000LL * 1000, "M", 100, 999);
    makeLog(L"fcc_plugin.log", 3 + 385000LL * 1000, "PLG", 600, 999);
    makeLog(L"fcc_crash.txt", 3 + 100000LL * 100, "CRSH", 200, 99);

    resetLogHousekeepingForTest();
    logHousekeepingTick();

    CHECK(fileSizeW(g_sandboxW + L"fcc_log.txt") == 3,
          "超配额(135MB>128MB)主日志清空为 BOM");
    CHECK(fileSizeW(g_sandboxW + L"fcc_plugin.log") == 3 + 385000LL * 1000,
          "清空后≈395MB≤400MB水位: 385MB 插件日志保留");
    CHECK(fileSizeW(g_sandboxW + L"fcc_crash.txt") == 3 + 100000LL * 100,
          "10MB 较新日志保留");
    reportScenario(S, p0, f0);
}

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    // log.cpp 的 dbgPrint 每行同步写 stderr（设计如此），测试静音防刷屏
    freopen("NUL", "w", stderr);
    initSandbox();
    const char* only = argc > 1 ? argv[1] : nullptr;
    printf("=== fcc 日志大小控制/清理 单元测试(禁压缩/128MB) ===\n沙箱: %s%s\n\n",
           g_sandboxUtf8.c_str(), only ? "（仅运行匹配场景）" : "");

    struct {
        const char* id;
        void (*fn)();
    } scenarios[] = {
        {"s1", s1_startupClear},          {"s2", s2_writeTriggerClear},
        {"s3", s3_clearAll},              {"s4", s4_housekeepingDiskPath},
        {"s4b", s4b_housekeepingClearMain}, {"s5", s5_housekeepingSessionPath},
        {"s5b", s5b_housekeepingSessionClear}, {"s6", s6_throttleAndNoop},
        {"s8", s8_prodScaleStartup},      {"s9", s9_prodScaleHousekeep}};
    for (auto& sc : scenarios) {
        if (only && _strnicmp(sc.id, only, strlen(only)) != 0) continue;
        sc.fn();
    }

    setDebugEnabled(false);
    resetLogStateForTest();
    setLogTempDirForTest("");  // 摘除沙箱注入
    if (getenv("FCC_LOG_TEST_KEEP") == nullptr) {
        std::error_code ec;
        std::filesystem::remove_all(std::filesystem::path(g_sandboxW), ec);
    } else {
        printf("\n(保留沙箱供检视: %s)\n", g_sandboxUtf8.c_str());
    }

    printf("\nlog tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
