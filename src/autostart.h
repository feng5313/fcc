#pragma once
// ============================================================================
// autostart.h — (#16627) 登录自启动注册 (Windows)
//
// HKCU Run(当前用户, 无需提权) / HKLM Run(所有用户, 需管理员; 未提权时经
// ShellExecute runas 弹UAC提升权限子进程写入)。值数据 = exe路径 + 自定义参数
// (扩展/插件启动参数: --lua <script> / 插件子命令)。
// ============================================================================

#ifdef _WIN32

/// 注册/注销登录自启动。enabled=false 注销。argsUtf8: 附加exe参数(NULL/空=无)。
/// allUsers=true → HKLM(所有用户; 非管理员时弹UAC提升权限子进程写入, 返回true);
/// allUsers=false → HKCU(当前用户, 无需提权)。返回 true = 成功(含UAC已弹出)。
bool autostartSet(bool enabled, const char* argsUtf8, bool allUsers);

/// 是否已注册自启动(allUsers 选择 HKLM/HKCU 作用域)。
bool autostartIsRegistered(bool allUsers);

/// --autostart-elevate CLI 子进程主体: 写/删 HKLM 值后由调用方立即退出。
/// 返回 0=成功, 非0=失败。
int autostartElevateWrite(bool enabled, const char* argsUtf8);

/// (#16629) fcc卸载清理: 删除 HKCU + HKLM(尽力) Run "fcc" 值。
void autostartClearAll();

/// (#16629) 插件/扩展移除时: 若自启动参数引用该目标路径(大小写不敏感
/// 子串匹配, HKCU+HKLM尽力), 清除自启动项。返回 true=已清除。
bool autostartClearIfReferences(const std::wstring& targetPathW);

/// (#3494) 启动期迁移: HKCU Run "fcc"/"fcc_desktop_wallpaper" 与 HKLM Run "fcc"(尽力)
/// 引用同目录旧主程序名 fcc.exe 时改写为当前主程序路径(参数保留)。返回改写条数。
int autostartMigrateLegacyExePaths();

#endif // _WIN32