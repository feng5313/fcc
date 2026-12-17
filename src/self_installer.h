// ============================================================================
// self_installer.h — fcc 自安装单文件支持
// ============================================================================
// 设计: 发行的 fcc-setup-*.exe 是自解压外壳
//   [installer_stub][ZIP: "e"=基础 fcc.exe(DEFLATE), "z"=内层尾部(STORED)]
// 外壳解压到 %TEMP%\fcc_setup_run\FanSeeSee.exe 再启动。内层才进入安装程序逻辑:
//
//   [原始 fcc.exe 字节][payload ZIP][文件表][40字节 trailer]
//
//   payload ZIP 单条目 "payload" = 各文件按表顺序拼接的原始字节(DEFLATE,
//   压不小则 STORED)。启动时解压一次进内存, 之后与未压缩尾部同一布局。
//   文件表项(变长): u32 nameLen | nameLen字节 UTF-8 名('/'目录分隔) |
//                   u64 offset(相对解压后 payload 起点) | u64 size
//   trailer(40字节定长, Little-Endian):
//     0..7   magic "FCCINST"
//     8..11  format version (写出=2; 1=payload 为原始拼接, 仍可读)
//     12..19 u64 payloadSize (v1=原始字节数, v2=磁盘上 payload ZIP 字节数)
//     20..27 u64 tableSize(所有表项字节之和)
//     28..31 u32 fileCount
//     32..35 u32 crc32(磁盘上的 payload+table)
//     36..39 u32 trailerSize(=40)
//
//   压缩条目(.lz): 名字以 ".lz" 结尾且 blob 以 "FCLZ" magic 开头的条目
//   为 LZMS 压缩(Win32 Compression API) — blob = magic(4B)+u64原始大小+
//   LZMS流, 安装时解压并按去后缀真名落盘(如 fcc.map.lz → fcc.map)。
//   现用于 fcc.map(Release 符号表, 27MB→~2.3MB, 崩溃报告符号化用)。
//
// - fcc.exe 启动时读自身末尾 40 字节判断安装版/已安装版 (selfInstDetect)
// - 安装版: plugins/lua 提取到临时目录; *.fpk 由 fpk 直接读 payload
// - 安装版无参数运行: 进入 imgui 安装界面, 提取全部文件到安装目录,
//   写出的 fcc.exe = 基础 exe(无尾部) → 安装后仍是已安装版
// - 已安装版可再次 `fcc.exe --installer <target>` 生成新的安装程序
// ============================================================================
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace selfinst {

// ── 检测与信息 ────────────────────────────────────────────────────────────

// 检测自身尾部标记。安装版返回 true 并加载尾部文件表(payload 保持内存驻留)。
// 线程安全(首次调用内部加锁); 非 Windows 恒 false。
bool isInstallerMode();

struct Entry {
    std::string name;     // UTF-8, '/' 分隔, 如 "plugins/libmpv-2.dll"
    uint64_t offset = 0;  // 相对 payload 起点
    uint64_t size = 0;
};

// 尾部文件表(仅安装版非空; isInstallerMode() 后有效)
const std::vector<Entry>& files();

// 读取尾部某文件内容(安装版)。找不到返回 false。
bool readFile(const std::string& name, std::vector<uint8_t>& out);

// 用户协议 i18n 组装文本(安装/分享向导协议页 + 设置 About 页共用):
// zh_CN = LICENSE 中文全文(缺失时概要兜底); 非中文 = 本地化概要 +
// "以中文版为准"条款 + "中文版："节头 + LICENSE 中文全文。
// 静态缓存 + 语言键控(切换语言后重新取用即重组)。
const std::string& userAgreementText();

// 基础 exe 大小(= 原始 fcc.exe 字节数; 已安装版=文件大小)
uint64_t baseExeSize();

// 轻量安装版判定(#11317): 仅读自身末尾 40 字节 magic, 不加载 payload —
// 崩溃处理器等内存敏感场景用; 正常路径用 isInstallerMode()。
bool hasInstallerTrailerLight();

// #2413: 尾部是否无效(末尾 FCCINST magic 命中但格式/CRC/ZIP/文件表任一
// 校验失败)。Release 自校验(FCC_SELF_SEAL)据此判篡改拒绝运行; 其余构建
// 沿用旧行为(降级为已安装版)。幂等(触发尾部解析)。
bool tailInvalid();

// (#11317风主令) 安装程序版运行期(非安装阶段)唯一可写根:
// %TEMP%\fcc_installer (配置/崩溃产物/shader缓存/出厂图本地化)。
// 幂等建目录; 失败返回空串(调用方回退原行为)。
std::string installerTempRoot();

// (#2573) 清理GPU驱动per-app缓存(纯缓存,驱动自动重建;只删目录下文件,
// 占用跳过)。NV驱动设备创建时按映像名加载/校验per-app分区, 多年积累
// =启动+1.4s(改名实验: 同探针名=fcc.exe恒~1540ms vs 新名178ms); AMD
// DxCache机制同类(存在才清)。安装向导完成页勾选框与静默安装共用。
// 返回删除文件数。
int cleanGpuDriverCache();

// (#2573风主令) 自锁根修 — 本进程D3D设备在世期间, 驱动以本进程映像名
// 持有DXCache条目映射 → 自己清理自己名下的条目必然DeleteFile失败。
// 出口路径专用: 先dx11Shutdown释放设备(驱动解除本映像名条目映射),
// 再执行清理。调用后渲染后端已销毁(进程即将退出)。
void cleanGpuDriverCacheAfterDeviceRelease();

// 完成页勾选框每帧刷新的"退出时清理"意愿(atomic); 任意退出路径
// (退出按钮/关窗/WM_CLOSE→shouldExit)统一由flush消费执行。
void setGpuCacheCleanWish(bool on);
void flushGpuCacheCleanOnExit();

// 尾部文件表是否含指定文件(如 "plugins/fcc_mpv_plugin.dll");
// 安装版 MPV 可用性预检用(未提取前磁盘必然不存在)。
bool hasTailFile(const std::string& name);

// 安装版: 返回尾部某文件在 payload 中的指针(零拷贝, 生命周期=进程)。
// 找不到返回 false。供 fpk 解析/读取附加的 .fpk。
bool fileBlob(const std::string& name, const uint8_t** data, uint64_t* size);

// 条目名是否属于分享挂载数据(#2410): 前缀 "share/"(manifest/媒体/侧车/
// bgm/封面)。分享程序 = 安装程序闭包 + share/* 条目; 安装(向导/静默)时
// share/* 不提取不落盘, 重打包(makeInstaller)时旧 share/* 剔除不透传。
inline bool isShareEntryName(const std::string& n) {
    return n.size() > 6 && n.compare(0, 6, "share/") == 0;
}

// (#2424) 安装耗时记录二进制 magic "FCITMG01" — <安装目录>\install_timing.bin
// 与安装包尾部同名条目共用; gui.inc 记录器与 makeInstaller 打包校验共用。
inline constexpr char kInstTimingMagic[8] = {'F', 'C', 'I', 'T', 'M', 'G',
                                             '0', '1'};

// ── 安装程序生成: --installer <target> ────────────────────────────────────

// 以"exe 目录"为安装源目录收集文件并生成安装程序到 target。
// extraFiles(可选, #2410 制作分享程序): 追加注入尾部的内存条目
// (名字约定 "share/*" — 见 isShareEntryName; makeWorker 组装)。
// 收集策略:
//   - 安装程序版自身(尾部已有文件表): 仅取尾部(其exe目录多为目的盘/下载
//     目录, 全量收集会误打包无关文件; 尾部即当初打包的完整闭包)
//   - 已安装布局(exe目录含 uninstall.exe / uninstall_manifest.txt):
//     全量收集 exe 目录(程序+所有数据, 含用户新增的额外脚本/Shader/数据),
//     仅排除缓存与运行期生成物: .cache/.wallpaper/.fcc_cache 目录(任意
//     深度)、language.json(#2624 已废除, 老用户遗留文件不打包)、
//     uninstall_manifest.txt(安装时重新生成)、.fcc.json/.icc.json(图片
//     缓存)、自身 exe、目标输出文件自身
//   - 开发树(无卸载器): 保持白名单收集(fcc.exe(代理)/fcc.ico/LICENSE/
//     plugins/*.dll/lua/*.lua/*.fpk), 避免把 build 产物目录
//     的测试图/.lib/.map 等垃圾打进安装包; LICENSE 向上最多3级查找;
//     无 fpk/res.fpk 时从项目 res/ 打包(排除 fcc.ora/fcc.png 等源文件)
//     *.fpk 递归收集但跳过 extensions/(扩展包不进安装器)
// 基础 exe = 自身剥离旧尾部(若自身已是安装版)。
// progress(可选): 打包进度回调(0..1, 工作线程调用; UI 进度条用)。
// cliCtx(可选): 命令行 --installer 场景(结果/错误经 cliPrint 输出):
//   stdout 为管道(典型: MSBuild 捕获自定义命令输出按 ACP 打回控制台)时
//   UTF-8 中文必乱码 → 自动改用英文文案; 真实控制台与 GUI 打包(错误显示
//   在界面)不受影响, 始终用 i18n 翻译文案。
// 返回空串=成功; 否则 UTF-8 错误消息。
std::string makeInstaller(const std::string& targetPath,
                          const std::function<void(float)>& progress = {},
                          bool cliCtx = false,
                          const std::vector<std::pair<std::string,
                              std::vector<uint8_t>>>* extraFiles = nullptr);

// ── 卸载清单(安装目录 uninstall_manifest.txt)────────────────────────────
// #2624: 清单以哨兵行 "#user-content" 分区 — 哨兵前=安装包文件(卸载删除),
// 哨兵后=用户域内容(市场插件/扩展, 卸载保留)。系统侧补录(如 libmpv 按需
// 下载)必须经本函数插到哨兵之前。清单不存在时静默 no-op。
void appendBeforeManifestSentinel(const std::string& manifestPathUtf8,
                                  const std::string& line);
extern const char* kManifestSentinel;

// ── 运行期加载钩子(安装版全功能运行) ──────────────────────────────────────

// 安装版: 提取 plugins/* 到临时目录并返回该目录(含 libmpv-2.dll, 供
// SetDllDirectory 解析依赖)。已安装版返回空串(调用方走磁盘 plugins/)。
std::string hookPluginsDir();

// 安装版: 提取 shaders/** 到临时目录并返回其根目录(UTF-8, '/'分隔)。
// 已安装版返回空串。
std::string hookShaderRoot();

// 安装版: 提取 lua/*.lua 到临时目录并返回该目录。
// 已安装版返回空串。
std::string hookLuaDir();

// (#2480) 安装程序版(分享程序运行态): 尾部 res/import/** (打包携带的
// 导入粒子模型副本)幂等提取到 %TEMP%\fcc_self\res\import\, 返回相对路径
// 解析根(%TEMP%\fcc_self — "res/import/..." 直拼即达); 尾部无该前缀条目
// 时返回空串。已安装版返回空串(模型已在安装目录)。
// 供 particle_import loadImportsJson 分享程序运行态启动重放。
std::string importAssetsRoot();

// 安装版运行期 .cache 根: 已安装 %LOCALAPPDATA%\fcc\.cache (若已预热)。
// 非安装版空串。安装包不打 .cache。
std::string hookCacheDir();

// 安装 GUI 以 fcc.exe 映像名重启动, 命中 NV 驱动 GLCache (按进程映像名分区)。
// 已是 fcc.exe, 或 /S --installer --gen-shader-cache 等 CLI, 返回 false。
// 拉起子进程并等到退出后返回 true, *childExit 为子进程退出码。
bool relaunchGuiAsFccExe(int argc, char** argv, int* childExit);

// ── 安装 GUI(安装版叠加入口 + 主窗口内向导覆盖层) ────────────────────────

// 安装程序版运行标志(main 启动时设置; 主界面据此叠加"安装"按钮)
extern bool g_installerMode;

// 分享程序运行标志(#2410, main 启动时由 shareprog::startupDetect 设置):
// 安装程序版尾部含 share/ 挂载媒体 → 启动重定向到提取的图片/音乐,
// 主界面右下角"安装"入口照常显示(附加"X"可隐藏)。
extern bool g_shareMode;
// 分享内容为音乐(需加载 mpv 插件; libmpv 缺失时本次先按演示图启动下载)
extern bool g_shareMusic;

// 静默安装(供 /S 参数): 无 UI 同步执行全部安装步骤(默认全选项),
// 返回 0=成功。仅在安装程序版有效(已安装版返回错误码)。
// fxUnlock(#2354风主令): /FX 参数=等效向导勾选"开启特效"(默认档无+解锁)。
int silentInstall(bool fxUnlock = false);

// 主界面右下角"安装"悬浮按钮 + 点击后的安装向导覆盖层
// (renderer.cpp renderFrame 内每帧调用; 仅安装版绘制;
//  extern "C" 桥接 selfInstOverlayHook 供 renderer.cpp 调用)
void installOverlayButton();

// #11852(风主令): 安装程序启动直接进入安装向导(用户协议页), 不停留在
// fcc.jpg 主界面等待点击右下角安装入口。main 在分享检测完成后调用;
// 分享程序模式(#2410 演示意图)不自动弹(右下角入口照常)。
void installerAutoOpenWizard();

// #11852: 向导覆盖层激活状态(#2540 内容矩形 uiBusy 判定用 — 向导窗口
// 大于图片区时强制扩全屏, 防 UPLW/小 backbuffer 裁掉向导)。
bool wizardOverlayActive();

// 命令行是否含 CLI 风格参数/子命令/文件路径(判定安装模式下的行为,
// 现安装版主流程与普通版一致, 保留供未来使用)
bool hasCliLikeArgs(int argc, char** argv);

// (#2655) GUI 启动后台 shader 预热: 冷缓存(shader_cache 无 gen_keys.txt)时
// 派生本 exe --gen-shader-cache 子进程全量预编+驱动JIT, 期间 aq::warmPending
// 特效全禁旁路, 编完自动恢复 — 根治 Intel/iGPU 老驱动冷编译数十秒/条导致的
// 启动卡死(主线程每帧上屏等待 GPU 队列, UI 永不显示)。实现见 gui.inc。
// force=true 忽略清单判据(运行期 miss 风暴兜底)。非 Windows/CLI 场景 no-op。
void startupShaderWarm(bool force = false);

// (#2758) 扩展资源后台预生成 — 扩展安装(market 下载)/本地添加/启停切换/atlas
// cache 失效自愈时调用: 后台派生本 exe --gen-shader-cache 子进程, 一次性生成
// 全部纹理 atlas cache(含扩展动态槽/法线槽)+mesh cache+预编译全部 shader(含扩
// 展注入版)。此后每次运行 atlas cache 直接命中 → 鱼类扩展等贴图零解码、注入
// shader 零现场编译。与 startupShaderWarm 的差异: 无 aq 特效抑制门(用户可能正
// 在观看刚装好的扩展效果), 经 ShInstall 目录锁与安装期/启动期预热互斥串行。
// reason 仅用于诊断日志。gen/CLI 子进程自身调用为 no-op(防递归派生)。
void extWarmSchedule(const char* reason = nullptr);

}  // namespace selfinst
