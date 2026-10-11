// ============================================================================
// fcc wrapper for vendored UserChoiceLatest hash (Win11 24H2+ 权威默认程序)
// upstream: https://github.com/cssxn/UserChoiceLatestHash (MIT, (c) 2026 cssxn)
// vendor 文件原样入库见本目录 VENDOR.md；本头为 fcc 侧接口。
// ============================================================================
#pragma once
#include <string>

namespace uclhash {

// 运行时上下文（本机注册表/令牌；失败返回 false）
bool GetMachineIdTrimmed(std::string& out);  // HKLM\SOFTWARE\Microsoft\SQMClient MachineID 去花括号
bool GetSidString(std::string& out);         // 当前进程令牌用户 SID 字符串

// canonical 拼接（上游 RegistryContext.cpp BuildCanonicalInput，
// mod_class=MachineID 末字符 ASCII %3 → 三种 salt/拼接序；返回整体小写）
std::string BuildCanonical(const std::string& machineIdTrimmed,
                           const std::string& extWithDot,
                           const std::string& tsHex,   // %08x%08x (SYSTEMTIME往返后)
                           const std::string& progid,
                           const std::string& sid);

// vendor 算法入口（输入 canonical 小写；输出 base64；失败返回空串）
std::string ComputeHash(const std::string& canonicalLower);

}  // namespace uclhash
