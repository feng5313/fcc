// ============================================================================
// self_installer.cpp — fcc 自安装单文件实现 (#1637)
// 尾部格式见 self_installer.h 头部注释。本文件编入 fcc 目标(仅 Windows)。
// ============================================================================
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>  // ShellExecuteExW (#1954 FccThumb.dll 提升 regsvr32 注册)
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <set>
#include <sstream>   // #1869: 安装器shader预编译失败摘要读文件(std::ostringstream)
#include <thread>

#include "self_installer.h"
#include "str_convert.h"
#include "log.h"
#include "i18n.h"
#include "image_save.h"  // cliPrint (#1637 消息#7757: --installer 静默输出)
#include "viewer.h"      // g_viewer (#1637: 图片右下角"安装"入口定位)
// 安装 GUI 依赖(必须在命名空间外 include: imgui.h 声明全局 operator new)
#include "imgui.h"
#include "imgui_internal.h"  // ImGuiWindow/GImGui (#7769 向导尺寸诊断探针)
#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"
#include "dx11_context.h"
#include "platform_win32.h"
#include "settings_ui.h"    // renderFileAssociationSection (#1637 向导复用设置窗口关联UI)
#include "file_association.h"
#include "fcc_version.h"
#include "stb_image.h"
#include <mmsystem.h>
#include <tlhelp32.h>
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM,
                                                             LPARAM);
// DX11 纹理管理接口（定义在 render_backend_dx11.cpp）
extern "C" uint32_t dx11CreateTexture(const uint8_t* rgba, int w, int h);
extern "C" void dx11DestroyTexture(uint32_t handle);
extern "C" void* dx11GetTextureSRV(uint32_t handle);

// 默认字体加载（定义在 font_registry.cpp, 载入 ImGui 主字体+中文)
void loadDefaultFont();

namespace fs = std::filesystem;

namespace selfinst {

// ============================================================================
// 常量
// ============================================================================
static const char kMagic[8] = {'F', 'C', 'C', 'I', 'N', 'S', 'T', '\0'};
static const uint32_t kFormatVersion = 1;
static const uint32_t kTrailerSize = 40;

// ============================================================================
// 尾部解析状态(进程生命周期单例, 惰性初始化)
// ============================================================================
struct State {
    std::mutex mtx;
    bool initDone = false;
    bool installerMode = false;
    uint64_t baseExeSize = 0;          // 原始 fcc.exe 大小(无尾部)
    uint64_t payloadSize = 0;
    std::vector<Entry> entries;
    std::vector<uint8_t> payload;      // 安装版: payload 常驻内存
};
static State g_state;

// 读整个自身 exe
static bool readSelfExe(std::vector<uint8_t>& out) {
    wchar_t wpath[MAX_PATH * 4];
    DWORD n = GetModuleFileNameW(nullptr, wpath, MAX_PATH * 4);
    if (n == 0 || n >= MAX_PATH * 4) return false;
    HANDLE h = CreateFileW(wpath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0) { CloseHandle(h); return false; }
    out.resize((size_t)sz.QuadPart);
    DWORD rd = 0;
    BOOL ok = ReadFile(h, out.data(), (DWORD)out.size(), &rd, nullptr);
    CloseHandle(h);
    return ok && rd == out.size();
}

// CRC-32 (IEEE 802.3, zlib 同款)。生成/校验共用, 独立实现避免链接依赖。
static uint32_t crc32Calc(const uint8_t* d, size_t n, uint32_t init = 0) {
    static uint32_t table[256];
    static bool tableInit = false;
    if (!tableInit) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++)
                c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
        tableInit = true;
    }
    uint32_t c = init ^ 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++)
        c = table[(c ^ d[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

static uint32_t rdU32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}
static uint64_t rdU64(const uint8_t* p) {
    return (uint64_t)rdU32(p) | ((uint64_t)rdU32(p + 4) << 32);
}
static void wrU32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static void wrU64(uint8_t* p, uint64_t v) {
    wrU32(p, (uint32_t)v); wrU32(p + 4, (uint32_t)(v >> 32));
}

// 惰性检测 + 解析
static const State& ensureDetected() {
    State& s = g_state;
    std::lock_guard<std::mutex> lk(s.mtx);
    if (s.initDone) return s;
    s.initDone = true;

    std::vector<uint8_t> exe;
    if (!readSelfExe(exe) || exe.size() < kTrailerSize) return s;
    size_t fsz = exe.size();
    const uint8_t* tr = exe.data() + fsz - kTrailerSize;
    if (memcmp(tr, kMagic, 8) != 0) {
        s.baseExeSize = fsz;   // 已安装版/普通版
        return s;
    }
    uint32_t ver = rdU32(tr + 8);
    uint64_t payloadSize = rdU64(tr + 12);
    uint64_t tableSize = rdU64(tr + 20);
    uint32_t fileCount = rdU32(tr + 28);
    uint32_t crc = rdU32(tr + 32);
    uint32_t trSz = rdU32(tr + 36);
    if (ver != kFormatVersion || trSz != kTrailerSize ||
        payloadSize > fsz || tableSize > fsz ||
        payloadSize + tableSize + kTrailerSize > fsz) {
        s.baseExeSize = fsz;
        dbgPrint("[selfinst] 尾部标记存在但格式非法, 按已安装版处理\n");
        return s;
    }
    const uint8_t* table = exe.data() + fsz - kTrailerSize - tableSize;
    const uint8_t* payload = exe.data() + fsz - kTrailerSize - tableSize - payloadSize;
    // CRC 校验(payload+table)
    uint32_t crcGot = crc32Calc(payload, (size_t)(payloadSize + tableSize));
    if (crcGot != crc) {
        s.baseExeSize = fsz;
        dbgPrint("[selfinst] 尾部 CRC 校验失败(%08x != %08x), 按已安装版处理\n",
                 crcGot, crc);
        return s;
    }
    // 解析文件表
    std::vector<Entry> entries;
    const uint8_t* p = table;
    const uint8_t* end = table + tableSize;
    bool ok = true;
    for (uint32_t i = 0; i < fileCount; i++) {
        if (p + 4 > end) { ok = false; break; }
        uint32_t nameLen = rdU32(p); p += 4;
        if (nameLen == 0 || nameLen > 4096 || p + nameLen + 16 > end) { ok = false; break; }
        Entry e;
        e.name.assign((const char*)p, nameLen);
        p += nameLen;
        e.offset = rdU64(p); p += 8;
        e.size = rdU64(p); p += 8;
        if (e.offset + e.size > payloadSize) { ok = false; break; }
        entries.push_back(std::move(e));
    }
    if (!ok || p != end) {
        s.baseExeSize = fsz;
        dbgPrint("[selfinst] 文件表解析失败, 按已安装版处理\n");
        return s;
    }
    s.installerMode = true;
    s.baseExeSize = fsz - kTrailerSize - tableSize - payloadSize;
    s.payloadSize = payloadSize;
    s.entries = std::move(entries);
    s.payload.assign(payload, payload + payloadSize);
    dbgPrint("[selfinst] 安装程序版: 基础exe=%llu 字节, 尾部 %llu 字节 / %u 文件\n",
             (unsigned long long)s.baseExeSize,
             (unsigned long long)(payloadSize + tableSize + kTrailerSize),
             (uint32_t)s.entries.size());
    return s;
}

bool isInstallerMode() { return ensureDetected().installerMode; }
const std::vector<Entry>& files() { return ensureDetected().entries; }
uint64_t baseExeSize() { return ensureDetected().baseExeSize; }

bool hasTailFile(const std::string& name) {
    if (!isInstallerMode()) return false;
    for (const auto& e : files())
        if (e.name == name) return true;
    return false;
}

bool readFile(const std::string& name, std::vector<uint8_t>& out) {
    const State& s = ensureDetected();
    for (const auto& e : s.entries)
        if (e.name == name) {
            out.assign(s.payload.data() + e.offset, s.payload.data() + e.offset + e.size);
            return true;
        }
    return false;
}

// ============================================================================
// 生成安装程序: --installer <target>
// 数据源(#1851 消息#8532 "重新打包安装程序"):
//  ①安装程序版自身尾部文件表(完整闭包; exe目录可能是下载盘不做磁盘收集)
//  ②磁盘 exe 目录(已安装版):
//     - 已安装布局(有 uninstall.exe/uninstall_manifest.txt): 全量收集
//       (程序+所有数据, 含用户新增额外脚本/Shader/数据; 仅排除缓存
//       .cache/.wallpaper/.fcc_cache 与运行期生成物 fcc.json 等)
//     - 开发树: 白名单(plugins/*.dll、lua/*.lua、shaders/**、i18n/**、
//       fcc_cli.exe/fcc.ico/uninstall.exe/LICENSE)
// 同名文件: 尾部优先(自身内容自洽), 磁盘版本仅在尾部缺失时补充。
// ============================================================================
static void collectDirFiles(const fs::path& dir, const std::string& prefix,
                            std::vector<std::pair<std::string, fs::path>>& out) {
    std::error_code ec;
    if (!fs::exists(dir, ec) || !fs::is_directory(dir, ec)) return;
    // 经典迭代器循环: .git跳过需调iterator的disable_recursion_pending,
    // range-for只暴露directory_entry拿不到iterator — 故不用range-for
    for (fs::recursive_directory_iterator it(dir, ec);
         it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) break;
        // #1873R8: 排除.git开发期版本库(扩展包仓克隆部署, 安装包不带仓库元数据)
        if (it->path().filename().generic_string() == ".git") {
            it.disable_recursion_pending();
            continue;
        }
        if (!it->is_regular_file(ec)) continue;
        std::string rel = it->path().lexically_relative(dir).generic_string();
        out.push_back({prefix + rel, it->path()});
    }
}

// 单个数据源条目: 名字 + 取内容函数
struct PackItem {
    std::string name;
    bool fromTail = false;       // true: 取自身尾部; false: 磁盘路径
    fs::path diskPath;
    uint64_t tailOffset = 0;
    uint64_t tailSize = 0;
};

std::string makeInstaller(const std::string& targetPath,
                          const std::function<void(float)>& progress) {
    const State& s = ensureDetected();

    // 1. 基础 exe = 自身(已安装版=全文件; 安装版=剥离旧尾)
    std::vector<uint8_t> exe;
    if (!readSelfExe(exe)) return _("错误: 无法读取自身 exe\n");
    if (s.installerMode) {
        if (s.baseExeSize == 0 || s.baseExeSize > exe.size())
            return _("错误: 自身尾部基础 exe 大小非法\n");
        exe.resize((size_t)s.baseExeSize);
    }
    if (progress) progress(0.02f);

    // 2. 收集数据源(#1851 消息#8532 "重新打包安装程序"):
    //    - 安装程序版: 仅尾部(尾部即当初 --installer 打包的完整闭包; 安装
    //      程序版的 exe 目录多为下载盘, 全量收集必误打包无关文件)
    //    - 已安装布局(有 uninstall.exe/uninstall_manifest.txt): 全量收集
    //      exe 目录(程序+所有数据, 含用户新增的额外脚本/Shader/数据, 仅
    //      排除缓存与运行期生成物)
    //    - 开发树: 白名单收集(build 产物目录含海量测试图/.lib/.map 垃圾)
    std::vector<PackItem> items;
    wchar_t wexe[MAX_PATH * 4];
    DWORD n = GetModuleFileNameW(nullptr, wexe, MAX_PATH * 4);
    if (n == 0) return _("错误: 无法确定 exe 路径\n");
    fs::path exeDir = fs::path(wexe).parent_path();
    // 2a. 自身尾部文件(安装版): 全部纳入, 尾部优先(与磁盘同名时去重保留尾部)
    for (const auto& e : s.entries)
        items.push_back({e.name, true, fs::path(), e.offset, e.size});
    // 2b. 磁盘 exe 目录(仅非安装程序版 — 见上)
    if (!s.installerMode) {
        std::vector<std::pair<std::string, fs::path>> disk;
        std::error_code ec;
        // 已安装布局判定: 卸载器或安装清单任一存在(#1786R3 起安装必写
        // 清单; 更早版本安装必有 uninstall.exe)
        bool installed = fs::exists(exeDir / "uninstall.exe", ec) ||
                         fs::exists(exeDir / "uninstall_manifest.txt", ec);
        if (installed) {
            // 全量递归收集 — 仅排除:
            //  · 缓存目录 .cache/.wallpaper/.fcc_cache(任意深度, fcc 自管)
            //  · 运行期生成文件: fcc.json/language.json(用户配置 — 卸载器
            //    #1648 永不删, 同理不打包, 免得装到新机覆盖他人配置)、
            //    uninstall_manifest.txt(安装时重新生成)、.fcc.json/.icc.json
            //    (图片同目录缓存)
            //  · 自身 fcc.exe(基础 exe 已单独作为包体) / 目标输出文件自身
            fs::path selfExe(wexe);
            fs::path targetP = fcc::utf8ToPath(targetPath);
            auto isExcludedName = [](const std::string& name) {
                return name == "fcc.json" || name == "language.json" ||
                       name == "uninstall_manifest.txt" ||
                       name == ".fcc.json" || name == ".icc.json";
            };
            std::function<void(const fs::path&, const std::string&)> sweep =
                [&](const fs::path& dir, const std::string& prefix) {
                    for (auto& entry : fs::directory_iterator(dir, ec)) {
                        if (ec) return;
                        std::error_code ec2;
                        std::string fname =
                            entry.path().filename().generic_string();
                        // 目录: 跳过缓存目录与.git开发期版本库(#1873R8扩展包
                        // 仓克隆部署树, 安装包不带仓库元数据); 不跟随符号链接(防循环)
                        if (entry.is_directory(ec2) && !entry.is_symlink(ec2)) {
                            if (fname == ".cache" || fname == ".wallpaper" ||
                                fname == ".fcc_cache" || fname == ".git")
                                continue;
                            sweep(entry.path(), prefix + fname + "/");
                            continue;
                        }
                        if (!entry.is_regular_file(ec2)) continue;
                        if (isExcludedName(fname)) continue;
                        std::error_code eqec;
                        if (fs::equivalent(entry.path(), selfExe, eqec))
                            continue;  // 自身 exe
                        if (entry.path() == targetP)
                            continue;  // 目标输出文件自身
                        disk.push_back({prefix + fname, entry.path()});
                    }
                };
            sweep(exeDir, "");
        } else {
            // 开发树白名单(原 #1637 逻辑, 保持不变)
            // fcc_cli.exe / fcc.ico / uninstall.exe / LICENSE(存在才收;
            // 用户协议页数据源 #7768/#7773)
            // map.hash(#1923): fcc.map 指纹 — 打包进安装包, 崩溃报告
            // 读取它记录 map_hash 行供符号化端校验(map 本体不进包)
            // FccThumb.dll(#1954): 资源管理器缩略图 Shell 扩展
            for (const char* f : {"fcc_cli.exe", "fcc.ico", "uninstall.exe",
                                  "LICENSE", "map.hash", "FccThumb.dll"}) {
                fs::path p = exeDir / f;
                if (fs::exists(p, ec) && fs::is_regular_file(p, ec)) {
                    disk.push_back({f, p});
                    continue;
                }
                // 开发树回退: exe 在 build\Release, LICENSE 在仓库根 — 向上最多3级查找
                if (strcmp(f, "LICENSE") == 0) {
                    fs::path q = exeDir;
                    for (int up = 0; up < 3; up++) {
                        q = q.parent_path();
                        fs::path cand = q / f;
                        if (fs::exists(cand, ec) && fs::is_regular_file(cand, ec)) {
                            disk.push_back({f, cand});
                            break;
                        }
                    }
                }
            }
            // plugins/*.dll (含 libmpv-2.dll)
            fs::path pluginsDir = exeDir / "plugins";
            if (fs::exists(pluginsDir, ec) && fs::is_directory(pluginsDir, ec)) {
                for (auto& entry : fs::directory_iterator(pluginsDir, ec)) {
                    if (ec) break;
                    if (!entry.is_regular_file(ec)) continue;
                    std::string ext = entry.path().extension().string();
                    for (auto& c : ext) c = (char)tolower((unsigned char)c);
                    if (ext != ".dll") continue;
                    disk.push_back({"plugins/" + entry.path().filename().generic_string(),
                                    entry.path()});
                }
            }
            // lua/*.lua
            fs::path luaDir = exeDir / "lua";
            if (fs::exists(luaDir, ec) && fs::is_directory(luaDir, ec)) {
                for (auto& entry : fs::directory_iterator(luaDir, ec)) {
                    if (ec) break;
                    if (!entry.is_regular_file(ec)) continue;
                    std::string ext = entry.path().extension().string();
                    for (auto& c : ext) c = (char)tolower((unsigned char)c);
                    if (ext != ".lua") continue;
                    disk.push_back({"lua/" + entry.path().filename().generic_string(),
                                    entry.path()});
                }
            }
            // shaders/** (递归)
            collectDirFiles(exeDir / "shaders", "shaders/", disk);
            // #1797 A2: i18n/*.json 翻译表(递归收集, 目录镜像 staging/i18n)
            collectDirFiles(exeDir / "i18n", "i18n/", disk);
            // #1916(风主#8833): 扩展包不再纳入安装器 — 旧#1873R8开发树回退
            // 收集逻辑已移除, 安装包不带extensions目录
        }
        for (auto& [name, path] : disk)
            items.push_back({name, false, path, 0, 0});
    }
    // 排序+去重(同名: 尾部条目排在磁盘前 → unique 保留尾部版本)
    std::stable_sort(items.begin(), items.end(),
                     [](const PackItem& a, const PackItem& b) {
                         if (a.name != b.name) return a.name < b.name;
                         return a.fromTail && !b.fromTail;
                     });
    items.erase(std::unique(items.begin(), items.end(),
                            [](const PackItem& a, const PackItem& b) {
                                return a.name == b.name;
                            }),
                items.end());

    if (items.empty())
        return _("错误: exe 目录下未找到任何可打包文件\n");

    // 3. 组装 payload + 文件表
    std::vector<uint8_t> payload, table;
    uint64_t off = 0;
    std::error_code ec;
    size_t itemIdx = 0;
    const size_t itemCount = items.size();
    for (const auto& it : items) {
        uint64_t sz = 0;
        uint64_t start = payload.size();
        if (it.fromTail) {
            sz = it.tailSize;
            payload.resize((size_t)(start + sz));
            memcpy(payload.data() + start, s.payload.data() + it.tailOffset,
                   (size_t)sz);
        } else {
            std::ifstream f(it.diskPath, std::ios::binary);
            if (!f) return _("错误: 无法读取文件: ") + it.name + "\n";
            sz = (uint64_t)fs::file_size(it.diskPath, ec);
            if (ec) return _("错误: 无法获取大小: ") + it.name + "\n";
            payload.resize((size_t)(start + sz));
            f.read((char*)payload.data() + start, (std::streamsize)sz);
            if ((uint64_t)f.gcount() != sz)
                return _("错误: 读取不完整: ") + it.name + "\n";
        }
        if (progress)
            progress(0.10f + 0.80f * (float)(itemIdx + 1) / (float)itemCount);
        ++itemIdx;
        // 表项
        uint8_t hb[4];
        wrU32(hb, (uint32_t)it.name.size());
        table.insert(table.end(), hb, hb + 4);
        table.insert(table.end(), it.name.begin(), it.name.end());
        uint8_t b[16];
        wrU64(b, off); wrU64(b + 8, sz);
        table.insert(table.end(), b, b + 16);
        off += sz;
    }

    // 4. 写 target: base exe + payload + table + trailer
    fs::path target = fcc::utf8ToPath(targetPath);
    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    if (!out) return _("错误: 无法创建目标文件: ") + targetPath + "\n";
    out.write((const char*)exe.data(), (std::streamsize)exe.size());
    out.write((const char*)payload.data(), (std::streamsize)payload.size());
    out.write((const char*)table.data(), (std::streamsize)table.size());
    // CRC32(payload||table) 一次性计算
    std::vector<uint8_t> pt(payload);
    pt.insert(pt.end(), table.begin(), table.end());
    uint32_t crc = crc32Calc(pt.data(), pt.size());
    uint8_t tr[kTrailerSize] = {};
    memcpy(tr, kMagic, 8);
    wrU32(tr + 8, kFormatVersion);
    wrU64(tr + 12, (uint64_t)payload.size());
    wrU64(tr + 20, (uint64_t)table.size());
    wrU32(tr + 28, (uint32_t)items.size());
    wrU32(tr + 32, crc);
    wrU32(tr + 36, kTrailerSize);
    out.write((const char*)tr, kTrailerSize);
    if (!out.good()) return _("错误: 写入目标文件失败: ") + targetPath + "\n";
    out.close();
    if (progress) progress(1.0f);

    char buf[512];
    // #7772: 管道模式(MSBuild 捕获自定义命令输出按 ACP 打回控制台)下
    // UTF-8 中文必乱码 → 真实控制台用翻译文案, 管道用英文。
    if (cliIsRealConsole()) {
        snprintf(buf, sizeof(buf),
                 _("安装程序已生成: %s\n基础 exe %llu 字节 + 附件 %llu 字节 (%zu 个文件)\n"),
                 targetPath.c_str(), (unsigned long long)exe.size(),
                 (unsigned long long)(payload.size() + table.size() + kTrailerSize),
                 items.size());
    } else {
        snprintf(buf, sizeof(buf),
                 "Installer generated: %s\nBase exe %llu bytes + payload %llu "
                 "bytes (%zu files)\n",
                 targetPath.c_str(), (unsigned long long)exe.size(),
                 (unsigned long long)(payload.size() + table.size() + kTrailerSize),
                 items.size());
    }
    cliPrint("%s", buf);
    return std::string();  // 成功
}

// ============================================================================
// 运行期钩子: 提取到临时目录
// ============================================================================
// 提取 dirPrefix/ 下的所有尾文件到 %TEMP%\fcc_self\, 返回该目录(UTF-8)。
// 幂等(已提取跳过); 失败返回空串。
static std::string extractToTemp(const std::string& dirPrefix) {
    if (!isInstallerMode()) return "";
    const State& s = ensureDetected();
    wchar_t wt[MAX_PATH];
    DWORD n = GetTempPathW(MAX_PATH, wt);
    if (n == 0 || n >= MAX_PATH) return "";
    fs::path root = fs::path(wt) / L"fcc_self";
    std::error_code ec;
    bool any = false;
    std::string prefix = dirPrefix.empty() ? "" : dirPrefix + "/";
    for (const auto& e : s.entries) {
        if (!dirPrefix.empty() &&
            (e.name.size() <= prefix.size() ||
             e.name.compare(0, prefix.size(), prefix) != 0))
            continue;
        fs::path dst = root / fcc::utf8ToPath(e.name);
        if (fs::exists(dst, ec) &&
            (uint64_t)fs::file_size(dst, ec) == e.size)
            continue;  // 已提取
        fs::create_directories(dst.parent_path(), ec);
        std::ofstream f(dst, std::ios::binary | std::ios::trunc);
        if (!f) continue;
        f.write((const char*)s.payload.data() + e.offset, (std::streamsize)e.size);
        any = true;
    }
    (void)any;
    return fcc::pathToUtf8(root);
}

std::string hookPluginsDir() { return extractToTemp("plugins"); }
std::string hookShaderRoot() {
    std::string root = extractToTemp("shaders");
    if (root.empty()) return "";
    // shader 管理器需要指向 shaders/ 本身
    return root + "/shaders";
}
std::string hookLuaDir() {
    std::string root = extractToTemp("lua");
    if (root.empty()) return "";
    return root + "/lua";
}

// C 导出: 供 fcc_lua_plugin.dll 等插件 DLL 动态查询(它们不链接主 exe 符号)
// 返回安装程序版提取出的 lua 脚本目录(UTF-8), 非安装版返回 nullptr。
// (调用方: 插件扫描线程; ensureDetected 内部 mutex 保证线程安全)
extern "C" __declspec(dllexport) const char* fccSelfInstLuaDir() {
    static std::mutex s_mx;
    static std::string s_cached;
    std::lock_guard<std::mutex> lk(s_mx);
    if (s_cached.empty()) s_cached = hookLuaDir();
    return s_cached.empty() ? nullptr : s_cached.c_str();
}

bool hasCliLikeArgs(int argc, char** argv) {
    for (int i = 1; i < argc; i++) {
        const char* a = argv[i];
        if (!a || !a[0]) continue;
        if (a[0] == '-' || a[0] == '/') return true;   // 选项
        // 位置参数: 视为文件/目录路径(安装 GUI 只在完全无参数时出现)
        return true;
    }
    return false;
}

// ============================================================================
// 安装 GUI — 见 self_installer_gui.inc (同一命名空间, 尾部 include;
// 其所需头文件已在文件顶部命名空间外包含)
// ============================================================================

#include "self_installer_gui.inc"

}  // namespace selfinst

#endif  // _WIN32

