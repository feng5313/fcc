#pragma once
#include <cstdarg>
#include <string>

/// 启用/禁用调试日志输出，logDir指定日志写入目录
void setDebugEnabled(bool enabled, const std::string& logDir = "");

/// 查询当前调试日志是否启用（默认关闭；仅 --debug/--log/--test-all/--auto-test 开启）
bool logDebugEnabled();

/// 获取日志目录（供崩溃处理器写 callstack 文件用）
std::string getLogDir();

/// 调试打印 — 在 debug 模式下输出（写日志文件 + stderr + OutputDebugString）
void dbgPrint(const char* fmt, ...);

// ============================================================================
// #1797 C2: 分级日志 LOGD / LOGI / LOGW
//   LOGD = debug 细节（默认与 dbgPrint 等价；诊断时优先过滤的对象）
//   LOGI = 一般信息（= dbgPrint 别名, 现有调用无需迁移）
//   LOGW = 警告/错误路径（debug 模式下带 [WARN] 前缀, 便于日志检索;
//          非 debug 模式与 dbgPrint 一致静默 — CLI 用户可见错误走 cliPrint）
// 全部级别在非 debug 模式下零格式化开销（dbgPrint 内部先查开关再 vsnprintf）。
// 新代码建议: 细粒度状态/周期性诊断用 LOGD, 正常流程节点用 LOGI,
// 失败/异常/降级路径用 LOGW。
// ============================================================================
void dbgPrintLevel(int level, const char* fmt, ...);

#define LOGD(...) dbgPrintLevel(0, __VA_ARGS__)
#define LOGI(...) dbgPrintLevel(1, __VA_ARGS__)
#define LOGW(...) dbgPrintLevel(2, __VA_ARGS__)
