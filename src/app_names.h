// app_names.h — 可执行文件名单一事实源
// ============================================================================
// (#3494, 风主令) 主程序产物 FanSeeSee.exe(原 fcc.exe), 命令行代理 fcc.exe
// (原 fcc_cli.exe)。改名根因: Windows AppHelp 按映像名在 sysmain.sdb 匹配到同名
// 第三方兼容条目("Double-Take Failover Control Center"), 令进程内
// D3D11CreateDevice 慢 16 倍(xin 实测 2136ms vs 改名 70ms); 改名后宿主/mpv 自建
// 设备均恢复正常, 视频可见首帧 ~0.5s。
// 构建产物名在 CMakeLists.txt 的 OUTPUT_NAME 设置, 须与此处保持一致。
// 旧名仅用于覆盖安装迁移(旧版 fcc.exe 主程序 → 杀进程/关联重指/残留清理)。
// 注意: 旧主程序名 == 新代理名(fcc.exe), 凡按名字区分新旧进程处必须叠加
// 路径/文件大小/版本信息判据, 不得仅凭映像名。
#pragma once

namespace appname {

constexpr const wchar_t kMainExeW[] = L"FanSeeSee.exe";      // 主程序
constexpr const char* kMainExeA = "FanSeeSee.exe";
constexpr const wchar_t kCliExeW[] = L"fcc.exe";             // 命令行代理
constexpr const char* kCliExeA = "fcc.exe";
constexpr const wchar_t kLegacyMainExeW[] = L"fcc.exe";      // 旧版主程序名(迁移用)
constexpr const char* kLegacyMainExeA = "fcc.exe";
constexpr const wchar_t kLegacyCliExeW[] = L"fcc_cli.exe";   // 旧版代理名(残留清理)

constexpr const wchar_t kMainBaseW[] = L"FanSeeSee";         // 无扩展名(stem/map 名)
constexpr const wchar_t kCliBaseW[] = L"fcc";

}  // namespace appname
