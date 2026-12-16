#pragma once
#include <cstdarg>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

/// 统一日志 — 单一文件 %TEMP%\fcc_log.txt（追加，跨会话保留）
/// 开启条件: --debug/--log / debug-server 运行中(F5/L/--debug-server 均触发) /
/// config.debug.log_always。非 debug 模式全部级别零格式化开销。
/// 大小控制(风主令#11045/#12459): 禁止压缩 — 主日志配额 128MB(超限直接
/// 清空重建, 启动+定期+写入量触发); %TEMP% 内全部 fcc 日志(固定清单+
/// fcc_*.log/txt通配兜底)总预算 500MB — logHousekeepingTick() 定期清理。
void setDebugEnabled(bool enabled, const std::string& logDir = "");

/// 查询当前调试日志是否启用（默认关闭）
bool logDebugEnabled();

/// 同步排干日志队列（等写线程落盘完毕）。TerminateProcess 退出路径不跑
/// 静态析构（LogShutdownGuard 失效）——stage 等短命进程退出前调用保诊断落盘。
void logFlushSync();

// (#2345) 启动关键路径细分打点(实现=main_dx11.cpp, 仅--debug打印; 任意线程可调)
void bootMark(const char* what);

/// 获取日志目录（供崩溃处理器写 callstack 文件用；与日志文件同目录）
std::string getLogDir();

/// 日志文件完整路径（未启用时返回空）
std::string logFilePath();

/// 定期日志维护（主循环每帧调用, 内部 60s 节流; 与日志开关无关）:
/// 统计 %TEMP% 内本程序全部已知日志文件总大小, 超 500MB 时先清空超配额
/// (128MB)主日志、再按最旧优先截断其余日志, 回落到 400MB 水位
/// （风主令#11045/#12459, 禁止压缩）。
void logHousekeepingTick();

// ============================================================================
// 日志查询 API — debug-server /rpc/log/* 与 HTTP /log* 共用
// 行号语义: logRead/logSearch 用「文件全局行号」(1 基, 覆盖全部会话);
// logTail 返回会话内 seq(1 基) + 对应文件行号估计。清空后文件行号复位,
// 估计值仅作参考。
// ============================================================================
struct LogInfo {
    bool enabled = false;
    std::string path;            // 日志文件路径
    long long fileBytes = 0;     // 当前文件大小
    long long fileLines = 0;     // 文件总行数(会话启动时扫描 + 增量计数)
    long long sessionFirstFileLine = 0; // 本会话首行的文件行号
    long long sessionLines = 0;  // 本会话已写行数
    long long ringDropped = 0;   // 环形缓冲挤掉的最旧行数
};
LogInfo logQueryInfo();

/// 尾部 N 行(内存环形缓冲, 无文件IO; 调用前自动 flush 保证最新)
std::vector<std::pair<long long, std::string>> logTailLines(int n);

/// 随机访问: 文件第 fromLine 行(1基)起 n 行(顺序扫描定位)
std::vector<std::pair<long long, std::string>> logReadLines(long long fromLine, int n);

/// 搜索: 大小写不敏感子串; fromEnd=true 从最新往回搜(环形缓冲优先);
/// 返回最多 limit 条 {文件行号, 行文本}
std::vector<std::pair<long long, std::string>> logSearchLines(const std::string& q,
                                                              int limit, bool fromEnd);

/// 清空日志文件 + 环形缓冲
bool logClearAll();

// ============================================================================
// 分级日志 LOGD / LOGI / LOGW
//   LOGD = debug 细节 / LOGI = 一般信息 / LOGW = 警告(带 [W] 标记)
// 非 debug 模式零开销（先查开关再格式化）。
// ============================================================================
void dbgPrint(const char* fmt, ...);
void dbgPrintLevel(int level, const char* fmt, ...);

#define LOGD(...) dbgPrintLevel(0, __VA_ARGS__)
#define LOGI(...) dbgPrintLevel(1, __VA_ARGS__)
#define LOGW(...) dbgPrintLevel(2, __VA_ARGS__)
