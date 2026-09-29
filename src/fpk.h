#pragma once
// fpk — 非压缩 ZIP 资源包。虚拟路径 = 包所在目录(相对 exe) + 包内路径;
// 例外: 包在 fpk/ 下(如 fpk/res.fpk)时虚拟路径=包内路径, 使 res/fcc.jpg
// 与 res/.fcc_cache/fcc.jpg.fcc.json 在开发直读与安装包内同一套路径。
// 安装版 FCCINST 尾部中的 *.fpk: packRel=表项名, 只解析该文件在 payload 中
// 的切片(禁止把 fcc.exe 当 zip 扫 EOCD)。磁盘文件优先于包内。
// 用户本地扩展目录(setExtraPackDirs)顶层 *.fpk: packRel=绝对路径,
// virt=<包所在目录>/<包内路径>(绝对路径域) — 扩展脚本以绝对路径 vfs
// 直达包内资源(磁盘优先, 包内回退)。
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace fpk {

struct FileInfo {
    std::string virt;     // 相对 exe, '/'
    std::string packRel;  // fpk 相对 exe
    uint64_t dataOffset = 0;
    uint32_t size = 0;
    uint32_t compSize = 0;
    int64_t mtimeUnix = 0;
    uint16_t method = 0;  // 0=STORED
};

struct DirEnt {
    std::string name;
    bool isDir = false;
    int64_t size = 0;
    int64_t mtimeUnix = 0;
};

void init();
void shutdown();
bool scan(bool force);          // true=映射有更新
bool takeMapChanged();          // 消费更新标志
unsigned generation();
bool ready();

// 用户本地扩展目录(#9320, 绝对路径数组): 各目录顶层 *.fpk 作为附加包源
// 挂载(packRel=绝对路径, virt=绝对路径域)。变更后需 scan(false) 生效。
void setExtraPackDirs(const std::vector<std::string>& dirsUtf8);
// 尽力扫描: 扫描锁空闲才执行(不等待); 返回是否已执行 — 启动期发布本地
// 扩展目录用(初始扫描在途时让位于 hotreload watcher 周期扫描兜底)。
bool scanIdle(bool force);

bool exists(const std::string& path);       // 仅包内
bool dirExists(const std::string& path);    // 仅包内前缀
bool stat(const std::string& path, int64_t& mtimeUnix, int64_t& size);
bool read(const std::string& path, std::vector<uint8_t>& out);
void listDir(const std::string& dir, std::vector<DirEnt>& out);
void forEachFile(const std::function<void(const FileInfo&)>& fn);

// 磁盘优先, 未命中再读包; 安装版尾部 .fpk 与磁盘包同一套虚拟路径。
bool vfsExists(const std::string& path);
bool vfsDirExists(const std::string& path);
bool vfsStat(const std::string& path, int64_t& mtimeUnix, int64_t& size);
bool vfsRead(const std::string& path, std::vector<uint8_t>& out);
void vfsListDir(const std::string& dir, std::vector<DirEnt>& out);

int packCount();
int fileCount();
std::string cachePath();

// 开发树: 向上探测到的项目 res/ 目录(安装版通常为空, 走 fpk)
std::string projectResDir();
// 无参数启动出厂图: 旁置 {exe}/res/fcc.jpg 或开发树 res/fcc.jpg 真实路径
// (sidecar 读写直击 res/); 均无(安装版)时为 {exe}/res/fcc.jpg 虚拟路径,
// 读取走 vfs(fpk), 用户编辑写 {exe}/res/.fcc_cache
std::string factoryImagePath();
// 安装目录写 .cache/fpk_index.json (不改当前进程映射)
bool writeIndexAt(const std::string& destExeDir);
// 把 res 目录打成 STORED zip, 包内路径为 res/...
bool packResFpk(const std::string& resDir, const std::string& outFpk);

}  // namespace fpk
