#pragma once
#include <string>
// ============================================================================
// thumb_gen_cli.h — fcc.exe 无头缩略图生成 CLI
// ============================================================================
// 用途: Windows 资源管理器 Shell 扩展 (FccThumb.dll) 的缓存 miss 后端。
// 语法:
//   fcc.exe --gen-thumb <path> [--thumb-size N] [--thumb-timeout-ms N]
//   fcc.exe --invalidate-thumb <path>   // (#13677) 只删除磁盘缩略图缓存(jpg/avif)
// 行为:
//   1. <path> 所在目录 .fcc_cache/<完整文件名含扩展名>.jpg 已存在且 mtime>=源文件 → 直接退出 0
//   2. 否则走应用内标准缩略图管线 (PluginHost::getThumbnailRaw):
//      视频/音乐(mpv 抽帧/封面)、fbx/glb/gltf(gpuscene GPU 渲染)、普通图像
//      (CPU 解码) — 统一写 .fcc_cache/<完整文件名>.jpg (缩略图缓存统一 JPEG)
//   3. 退出码: 0=缓存就绪(.jpg 可用), 1=失败
//   4. 顺带记录路径索引 (%TEMP%\.fcc_cache\paths.idx) — ShellExt 拿到的流
//      只有裸文件名(shell 不传目录, Win11 24H2 实测), 靠索引还原完整路径
//      → 源目录 .fcc_cache 与应用共用同一份缓存
// 约束: 无 UI、无窗口、不参与单实例互杀 (main 中于单实例检查前分发)。
// ============================================================================
namespace thumbgen {

/// main 早期分发入口: argv 含 --gen-thumb 时执行并返回 true (rc 填退出码)。
/// 调用方负责 fccForceExitNow(rc)。不含 --gen-thumb 时返回 false 不做任何事。
bool tryGenThumbCli(int argc, char** argv, int* rc);

/// 路径索引记录(线程安全, 内部去重): 预览条等应用侧处理文件时调用,
/// 使 ShellExt 能由裸文件名(+尺寸+mtime 校验)还原完整路径。
void recordPathIndexUtf8(const std::string& pathUtf8);

/// (#13677) 强制重建磁盘缩略图缓存 (.fcc_cache/<完整文件名>.jpg)，忽略"缓存已
/// 有效"快路径。图片保存/持久化后调用，使资源管理器与应用内预览条立即反映
/// 最新画面（含 fcc 未烘焙特效：图层调色/滤镜/美颜、sidecar 整图调色）。
/// 返回 true=缓存已写出。同步执行，建议在保存线程内调用。
bool regenThumbFile(const std::string& pathUtf8, int maxDim = 256, int timeoutMs = 30000);

/// (#13686) 令系统缩略图失效重取：重写源文件末字节（内容/大小不变）产生真实 FS 写事件
/// + SHChangeNotify。特效/旋转只写 sidecar(.fcc.json) 时源文件没有写事件 → Explorer 复用
/// 旧位图（实测只有写事件会让它重新向 provider 取图）。缩略图写盘/失效后调用。
void touchSourceFile(const std::string& pathUtf8);

/// (#2797) 抬升缓存文件 mtime ≥ max(源, sidecar) — touch 源后必须调用，
/// 否则 shell 扩展/预览线程 cacheFresh(ct≥st) 判 miss 派生重生成覆盖新封面。
/// cachePathUtf8 须为 .fcc_cache 下与源对应的缓存文件（如"设为封面"写的 jpg）。
void stampCacheNotOlderThan(const std::string& srcPathUtf8,
                            const std::string& cachePathUtf8);

/// (#13677) 失效磁盘缩略图缓存：删除源目录 .fcc_cache 与 %TEMP% 回退处的
/// <完整文件名>.jpg/.avif。特效参数只写 sidecar（源文件 mtime 不变）时必须删除旧
/// 缓存，下次读取（应用内预览线程 / 资源管理器派生 --gen-thumb）按当前数据重建。
void invalidateThumbFile(const std::string& pathUtf8);

/// (#3742) 系统缩略图是否被 Explorer 缓存为本程序占位图标（只读系统缩略图缓存，
/// 与自身图标做感知哈希比对；无缓存条目/真实图 → false）。
bool shellThumbIsPlaceholder(const std::string& pathUtf8);

/// (#3742) 若系统缩略图被缓存为占位图标则主动更新：触碰源文件产生真实写事件令缓存
/// 条目失效（Explorer 下次显示重新取图）+ 抬升缓存 mtime ≥ 源。更新后条目即消失，
/// 不会反复重复。cachePathUtf8 可为 null。
void refreshShellThumbIfPlaceholder(const std::string& srcPathUtf8, const char* cachePathUtf8);

/// (#3742) 对目录内已有缩略图缓存的文件逐个执行上述检测/更新；每目录每进程仅一次。
/// (#17388) 完全异步: 最低优先级后台线程 + 节流, 不占主界面线程、不争显示资源。
void refreshShellThumbsInDir(const std::string& dirUtf8);

/// (#17388) 进程退出前停止上述后台线程。
void stopShellThumbWorker();

/// (#13677) 用现成像素(RGBA, w*h*4)写磁盘缩略图缓存(.fcc_cache/<完整文件名>.jpg)。
/// 供应用内 GPU 合成帧采集（滤镜/调色/粒子/线框在 GPU 里，CPU 解码管线看不到）。
/// 源目录不可写时回退 %TEMP%\.fcc_cache；同时记录路径索引。返回 true=已写出。
bool writeThumbCache(const std::string& pathUtf8, const uint8_t* rgba, int w, int h);

}  // namespace thumbgen
