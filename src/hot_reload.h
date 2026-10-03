#pragma once
#include <string>
#include <vector>
// ============================================================================
// hot_reload.h — 资源热重载中心
//
// 需求: 修改shader/lua/fbx/贴图后 ①不卡死(全部后台执行) ②单文件变化2秒内
// 更新完毕 ③10秒冷却防微小变化反复重载 ④完成重载后toast"xx文件已重载"。
//
// 架构:
//   - watcher线程(150ms): shaderMgr::pollEvents(静默0.5s去抖+10s冷却)→
//     按组后台重建; extensions/<pkg>/** 目录监视→按包重跑lua(fcc.lua_exec
//     →lua worker线程, 尾部fcc.show_toast=完成时刻准确)。
//   - 后台执行: DX11组(D3DCompile+设备Create线程安全)后台编译→fcc::
//     mainThreadPost主线程换装; particles组=专用GL后台线程(WGL共享ctx,
//     program对象跨ctx共享)编译→粒子owner线程毫秒级换装(旧program持续
//     渲染=画面不冻结)。
//   - 主线程兜底: diag legacy模式(无owner路由)经setParticlesLegacyFallback
//     走主线程同步路径(mainThreadPost)。
//
// 线程: init/shutdown主线程; 其余API见注释。 Marshal统一走
// fcc::mainThreadPost(主循环已有mainThreadPump, 无需独立泵)。
// ============================================================================
namespace hotreload {

/// 主线程调用一次(渲染器/插件加载后, 主循环开始前): 启动watcher+GL后台线程。
void init();

/// 主线程调用(主循环退出后, 粒子/GL worker销毁前): 停线程并join。
void shutdown();

#ifdef _WIN32
/// 粒子GL worker线程调用 — 交付"后台编译专用GL窗口"(worker线程内
/// glfwCreateWindow(share=worker窗口)创建后传出HWND+HGLRC)。后台编译
/// 线程仅对该ctx做MakeCurrent(program对象经GLFW共享链跨ctx可见;
/// 自建ctx+ShareLists在worker常驻ctx占用下ERROR_BUSY实测不可行)。
/// 传入的窗口所有权归热重载中心(进程生命周期, 不销毁)。
void setParticleShareGfx(void* hwnd, void* hglrc);
#endif

/// 注册particles组legacy兜底(主线程同步MakeCurrent+reloadPrograms,
/// 诊断模式无owner路由时使用)。fn须线程安全投递(内部经mainThreadPost)。
/// 返回1=已投递/执行(完成计数→toast); 0=粒子未就绪早退(不计数不发假
/// "已重载"toast, injectDirty保留由下轮冷却后重试)。
void setParticlesLegacyFallback(int (*fn)());

/// 请求强制扫描(Ctrl+L): 强制扫描 shader/lua/extensions/fpk,
/// 变更+新增文件立即热重载(绕过常规轮询的节流/静默窗/冷却)。任意线程
/// 可调(内部原子标志); watcher线程≤150ms内拾取执行。
void requestForceScan();

/// 同步watcher监视的本地扩展目录列表(#9320 localDirs, #2077修复①:
/// localDirs热重载盲区 — 本地扩展lua编辑无需重启即生效)。UTF8绝对路径;
/// 写入端=设置加载/addLocalPkgDir/removeLocalPkgDir(publishLocalExtensionDirsEnv
/// 单一漏斗), 读取端=watcher线程(内部互斥)。
void setLocalExtensionDirs(const std::vector<std::string>& dirsUtf8);

/// 运行期装载扩展包目录(#9320 本地扩展添加): 顶层 *.lua 按文件名排序
/// 经 luaExec 重跑 + lua.extensions 并入。任意线程可调。
void loadExtensionPackage(const std::string& pkgUtf8,
                          const std::string& dirUtf8);

/// 运行期卸载扩展包(磁盘删除/本地目录取消注册后清场; #2059):
/// 卸载该包脚本注册的回调(否则幽灵 on_update 永续触发) + 从
/// lua.extensions 摘除。dirPrefixUtf8 = 脚本来源目录前缀(尾部含分隔符)。
void unloadExtensionPackage(const std::string& pkgUtf8,
                            const std::string& dirPrefixUtf8);

/// 单文件内置lua脚本运行期装载(设置页勾选即时生效, #2059):
/// loadfile+执行+lua.extensions 并入; pathUtf8=真实加载路径(Env lua.scriptPaths)
void loadLuaScript(const std::string& pkgUtf8, const std::string& pathUtf8);

/// ---- 运行状态查询(#2077: rpc域 hotreload.status / 扩展等shader就绪判定) ----
struct Status {
    bool watcherLive = false;       // watcher线程运行中
    bool glThreadLive = false;      // GL后台编译线程运行中
    int inFlight = 0;               // 进行中的重载周期数(组未全部完成)
    std::string inFlightLabel;      // 在飞周期标签(#2103: 文件名/相对路径,
                                    //   多周期合并; 空=无)。编译着色器提示用。
    std::string lastLabel;          // 最近完成周期标签(空=尚无)
    bool lastOk = false;            // 最近完成周期成败
    double lastDoneAt = 0.0;        // 最近完成时刻(进程steady秒, 0=无)
    int shaderHits = 0;             // GL program binary缓存命中数
    int shaderMisses = 0;           // 完整编译数
    int shaderErrors = 0;           // 编译/链接失败数
    std::string lastShaderError;    // 最近一次失败infoLog(粘性)
};
Status status();

} // namespace hotreload
