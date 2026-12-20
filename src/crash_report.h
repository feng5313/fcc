// ============================================================================
// crash_report.h — 崩溃捕获与上报（docs/pay.md §4.6 / §8 P6；R8）
// ============================================================================
// 明文白名单模块（docs/pay.md §3.1）：仅崩溃捕获与上传；
// 崩溃报告奖励/加星奖励机制已按作者要求移除（2026-10-20），本模块不再涉及
// 任何金额/资格语义。
//
// 边界与契约（红线）：
//   * GitHub PAT 经 DPAPI(CryptProtectData, CurrentUser) 加密存
//     %LOCALAPPDATA%\fcc\gh.token，仅供 plugin_market 等调用方提升 API 限流
//     （崩溃报告提交走 fcc.zyfun.com /api/v1/crash，无需 token）；token 与
//     报告内容绝不写日志（fcc_log）/git。
//   * 崩溃 filter（SetUnhandledExceptionFilter）内只做易失安全操作：
//     VirtualQuery / 受限静态缓冲 / 自写数字格式化（零 CRT/零堆/零锁/零网络）；
//     文件写入尽量简短，写失败放弃（__except 兜底，绝不二次崩溃）。
//     注：堆损坏 __fastfail 等绕过 SEH 的致命错误无法捕获（诚实声明）。
//   * 一切网络（站点 /api/v1/crash 提交）都在下次启动后的 worker 线程。
//   * 无网全静默：失败不弹窗，仅崩溃窗口状态行。
//   * 报告默认脱敏：当前文件名默认以 SHA-256 前 8 字节 hex 记录；用户可在
//     提交时勾选「附上原始文件名」（仅 basename，仅影响提交体，本地 .txt
//     恒存 file_hash 行；file_raw 行提交时按勾选保留）。
//
// 生命周期接线（main_dx11.cpp）：
//   * installFilter()：main() 极早期（backward::SignalHandling 之后 — UEF 后
//     装者生效；pay 篡改路径 rcCrashQuiet 仍可按 P2 设计覆盖本 filter）。
//   * startup()：settingsInit 之后（Env/标记检测/符号化/worker/测试钩子）。
//   * tick(currentFile)：renderer 每帧（upd::tick 之后）— 当前文件名无锁快照
//     （双缓冲，filter 侧免锁读取）。
//   * renderCrashReportWindow()：renderer 设置类窗口块内（独立窗口）。
//     （关于页「反馈与贡献」区块已按作者要求移除；token 配置入口在崩溃
//     窗口的可选折叠区，仅服务于插件市场限流）
//
// 实例归属：pending.flag = "<报告名>.txt\nexe=<崩溃实例 exe 目录 UTF-8>\n"；
// 启动加载时与当前 exe 目录比对，不匹配 → 跳过（保留 flag 给归属实例）；
// 无 exe 行 → 视为匹配。
// ============================================================================
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace crashrep {

// ---- 生命周期 ----
void installFilter();   // main 极早期：装 UEF + 缓存版本/系统信息 + 预建目录
void startup();         // settingsInit 后：标记检测/符号化/Env/worker/演练钩子
void tick(const std::string& currentFileUtf8);  // renderer 每帧（主线程）

// ---- 测试崩溃触发（--test-crash）----
// 3 个触发点轮流强制崩溃（工作线程/渲染帧/主循环），轮换序号持久化在
// crash 目录 testcrash.seq。用于端到端测试崩溃报告机制（每次栈不同）。
void setTestCrashEnabled(bool enabled);  // main 参数解析后调用
void testCrashFrameTick();  // renderer 渲染帧调用（渲染帧触发点）
void testCrashMainTick();   // main 主循环调用（主循环触发点）

// ---- UI ----
// 独立崩溃报告窗口（主线程调用）
void openCrashReportWindow();
// #9707/#9711: 看门狗卡死报告 — 重载 pending.flag 并打开崩溃报告窗
// (符号化 callstack + 提交 GitHub 流程复用; 主线程调用)
void openStallReport();
void closeCrashReportWindow();
bool isCrashReportWindowOpen();
bool isPointInCrashReportWindow(float x, float y);
bool getCrashReportWindowRect(float& left, float& top, float& right,
                              float& bottom);
void renderCrashReportWindow();  // renderer 设置类窗口块内每帧调用

// ---- 纯逻辑（核心与单测共用；无副作用）----

// 自含 SHA-256（明文白名单模块不依赖 pay_crypto）
void sha256(const void* data, size_t len, uint8_t out[32]);

// MSVC /MAP 文本解析：收集 (rva, name) 升序表；容错（垃圾行/无头/空文本 → false）。
// $ 前缀编译器标签（$LN../$T1 等编译器生成符号）被过滤 — 遮蔽真实函数名
struct MapSym {
    uint64_t rva;
    std::string name;
};
bool parseMapSymbols(const std::string& mapText, std::vector<MapSym>& out);

// 查找 addr 最近的 ≤ 符号 → "name+0xoff"；找不到返回 false
bool lookupSymbol(const std::vector<MapSym>& sorted, uint64_t rva,
                  std::string& out);

// 报告文本符号化（#9707 看门狗报告复用）：exe 帧附 " -> 可读名+0xoff"。
// expectMapHash 空 = 不校验 map 指纹（看门狗报告不携带 map_hash）。
std::string symbolizeText(const std::string& raw, const std::string& expectMapHash);

// MSVC 修饰名 → 人类可读名（dbghelp UnDecorateSymbolName NAME_ONLY，
// 动态加载 dbghelp.dll）；非修饰名/失败原样返回
std::string demangleMsvc(const std::string& decorated);

// 崩溃报告文本（filter 与测试同源构建器；零 CRT 依赖，截断安全）
struct StackFrameInput {
    uint64_t addr;      // 绝对地址（仅记录展示用）
    uint64_t rva;       // 相对模块基址偏移
    const char* mod;    // 模块 basename（如 "FanSeeSee.exe"）
};
struct ReportInput {
    const char* timeStr;      // "2026-09-14 01:23:45"
    const char* version;      // FCC_VERSION_STR
    const char* buildType;    // FCC_BUILD_TYPE
    const char* osVer;        // "Windows 10.0 build 26100"
    uint32_t excCode;         // 异常码
    uint64_t excAddr;         // 异常地址
    const char* excModule;    // 异常所在模块 basename（""=未知）
    uint64_t excRva;          // 相对模块偏移（0=未知）
    uint32_t threadId;        // 崩溃线程
    uint64_t physAvailMb, physTotalMb, virtAvailMb, virtTotalMb;
    const char* fileHash16;   // SHA-256(basename) 前 8 字节 hex16（""=无文件）
    const char* fileRaw;      // 原始 basename（""=无文件；提交时按勾选脱敏）
    const char* mapHash;      // exe 旁 fcc.map 的 SHA-256 前 8 字节
                              // hex16（""=无 map）— 符号化端据此确定 MAP 正确
    const StackFrameInput* frames;
    uint32_t frameCount;
};
size_t buildReportText(char* buf, size_t cap, const ReportInput& in);

// 站点提交成功响应（HTTP 201 body，{"id","html_url"}）→ html_url
bool parseIssueUrl(const std::string& json, std::string& url);

// DPAPI（CurrentUser）token 加解密；失败返回 false（不抛不崩）
bool protectToken(const std::string& pat, std::string& outBlob);
bool unprotectToken(const std::string& blob, std::string& outPat);

// 已配置的 GitHub PAT（进程内解密拷贝；未配置返回空串）。
// 供同进程明文模块（plugin_market 等 GitHub API 调用方）提升匿名限流；
// 调用方不得写日志/落盘（红线同本模块）。
std::string ghAuthToken();

// ---- 测试钩子（-DCRASH_TESTS -DCRASH_CORE_ONLY，交付版不含）----
#ifdef CRASH_TESTS
// http 注入：返回响应 body（可空串）；*status 出参=HTTP 状态码；
// 返回 nullptr = 传输层失败
void setHttpForTest(const char* (*fn)(const char* url, int& statusOut));
// 目录注入（crash 目录 + exe 目录 + exe 基名；隔离真实 %LOCALAPPDATA%）
void setDirsForTest(const char* crashDir, const char* exeDir,
                    const char* exeBaseName = nullptr);
// 手动驱动（core-only 无 worker/线程）
void startupCoreForTest();               // 标记检测+符号化（无 Env/线程）
void runSubmitForTest(bool attachRaw, const char* note);
void dismissPendingForTest();
void saveTokenForTest(const char* pat);
bool tokenFileExistsForTest();
void resetForTest();
const char* submitStateStrForTest();
const char* lastBodyForTest();           // 最近一次提交体（脱敏断言用）
const char* lastTitleForTest();
bool pendingLoadedForTest();
#endif

}  // namespace crashrep
