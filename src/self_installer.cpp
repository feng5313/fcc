// ============================================================================
// self_installer.cpp — fcc 自安装单文件实现
// 尾部格式见 self_installer.h 头部注释。本文件编入 fcc 目标(仅 Windows)。
// ============================================================================
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include "crt_safe.h"
#include "crc32_util.h"   // (#3307) CRC32 统一实现
#include <windows.h>
#include <compressapi.h>  // Win32 Compression API (LZMS) — fcc.map 压缩进包
#include <shellapi.h>  // ShellExecuteExW (FccThumb.dll 提升 regsvr32 注册)
#include <shlobj.h>
#include "watchdog.h"  // ModalDialogGuard: 模态对话框期间代打主线程心跳(防误报"卡死"; gui.inc用)

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>  // (#3442) getenv (FCC_WIZ_PROMPT 调试钩子)
#include <ctime>
#include <cstring>
#include <fcntl.h>   // _O_APPEND/_O_TEXT (install_timing.log 共享打开兜底)
#include <io.h>      // _open_osfhandle/_fdopen (MSVC 声明在 io.h)
#include <errno.h>   // errno (打开失败诊断)
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <sstream>   // 安装器shader预编译失败摘要读文件(std::ostringstream)
#include <thread>
#include <atomic>    // (#2573) GPU缓存清理退出意愿标志

#include <nlohmann/json.hpp>  // (#2220) 无显卡机器安装后写默认特效级别=无(合并fcc.json)

#include "self_installer.h"
#include "app_names.h"      // #3494: 主程序/代理产物名(打包白名单/临时副本/驱动缓存清理)
#include "gen_seg_drive.h"  // (#2539) GenSegDrive 编译段文件级耗时进度驱动
#include "setup_zip.h"
#include "str_convert.h"
#include "log.h"
#include "i18n.h"
#include "image_save.h"  // cliPrint (--installer 静默输出)
#include "viewer.h"      // g_viewer (图片右下角"安装"入口定位)
#include "fpk.h"
#include "plugins/mpv_fetch.h"  // libmpv-2.dll 就绪检测(设置→扩展页下载共用)
// 安装 GUI 依赖(必须在命名空间外 include: imgui.h 声明全局 operator new)
#include "imgui.h"
#include "imgui_internal.h"  // ImGuiWindow/GImGui (向导尺寸诊断探针)
#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"
#include "dx11_context.h"
#include "platform_win32.h"
#include "settings_ui.h"    // renderFileAssociationSection (向导复用设置窗口关联UI)
#include "ui_tooltip.h"  // uiTip: 悬浮提示自动换行(#2829; self_installer_gui.inc用)
#include "adaptive_quality.h" // aq::mode/autoFx (#2344 安装默认特效级别检测)
#include "cache_paths.h"      // (#2655) fccCacheDir/fccExeDir (启动预热定位)
#include "file_association.h"
#include "fcc_version.h"
#include "pay/pay_site.h"     // telemetrySendAsync (安装遥测 #12413)
#include "stb_image.h"
#include <mmsystem.h>
#include <tlhelp32.h>
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "Cabinet.lib")  // Win32 Compression API (LZMS)

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM,
                                                             LPARAM);
// DX11 纹理管理接口（定义在 render_backend_dx11.cpp）
extern "C" uint32_t dx11CreateTexture(const uint8_t* rgba, int w, int h);
extern "C" void dx11DestroyTexture(uint32_t handle);
extern "C" void* dx11GetTextureSRV(uint32_t handle);

// 默认字体加载（定义在 font_registry.cpp, 载入 ImGui 主字体+中文)
void loadDefaultFont();

// (#2573) 启动设备创建实测耗时ms(dx11_context.cpp 全局定义); gui.inc 完成页
// 清理勾选框显示门槛用。必须在全局作用域 extern — 写进 selfinst 命名空间内
// 会解析成 selfinst::g_fccDevCreateMs (LNK2019)。
extern double g_fccDevCreateMs;

namespace fs = std::filesystem;

namespace selfinst {

// ============================================================================
// 常量
// ============================================================================
static const char kMagic[8] = {'F', 'C', 'C', 'I', 'N', 'S', 'T', '\0'};
static const uint32_t kFormatVersionV1 = 1;  // payload = 文件原始拼接
static const uint32_t kFormatVersion = 2;    // payload = ZIP 条目 "payload"
static const uint32_t kTrailerSize = 40;

extern "C" {
extern const unsigned char kInstallerStubBytes[];
extern const unsigned int kInstallerStubSize;
}

// ============================================================================
// 尾部解析状态(进程生命周期单例, 惰性初始化)
// ============================================================================
struct State {
    std::mutex mtx;
    bool initDone = false;
    bool installerMode = false;
    bool tailBroken = false;           // #2413: magic 命中但尾部校验失败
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

// CRC-32 (IEEE 802.3, zlib 同款)。生成/校验共用。
static uint32_t crc32Calc(const uint8_t* d, size_t n, uint32_t init = 0) {
    return crc32u::calc(d, n, init);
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

// ============================================================================
// .lz 压缩条目（Win32 Compression API / LZMS）
// ============================================================================
// #9662: fcc.map(Release /MAP, ~27MB)压缩到 ~2.3MB(LZMS 8.4%)打进安装包尾部,
// 安装时解压还原到安装目录 — 安装版崩溃报告据此符号化为可读调用栈
// (crashrep::symbolizeText 读 exe 旁 fcc.map; map.hash 指纹校验的是解压后
// 的 fcc.map, 语义不变)。
// 条目名约定: "<落盘真名>.lz"; blob = "FCLZ" magic(4B) + u64 原始大小 + LZMS流。
// 解压触发双判定(名字后缀 + blob magic): 收集到的用户自带普通 .lz 文件
// (magic 不符)按普通文件原样落盘, 不会误解压。
static const char kLzMagic[4] = {'F', 'C', 'L', 'Z'};
static const char* kLzSuffix = ".lz";

static bool isLzEntryName(const std::string& name) {
    return name.size() > 3 && name.compare(name.size() - 3, 3, kLzSuffix) == 0;
}

// 条目落盘名: .lz 条目去掉压缩后缀
static std::string entryDiskName(const std::string& name) {
    if (!isLzEntryName(name)) return name;
    return name.substr(0, name.size() - 3);
}

// blob 头校验: magic + u64 原始大小(非零且 <4GB)
static bool lzHeader(const uint8_t* p, size_t n, uint64_t& rawSize) {
    if (n < 12 || memcmp(p, kLzMagic, 4) != 0) return false;
    rawSize = rdU64(p + 4);
    return rawSize != 0 && rawSize < (1ull << 32);
}

// LZMS 压缩 → blob。空输入/失败返回 false。
static bool lzCompressBlob(const uint8_t* in, size_t n, std::vector<uint8_t>& out) {
    if (n == 0) return false;
    COMPRESSOR_HANDLE hc = nullptr;
    if (!CreateCompressor(COMPRESS_ALGORITHM_LZMS, nullptr, &hc)) return false;
    bool ok = false;
    do {
        SIZE_T need = 0;
        BOOL r = Compress(hc, in, n, nullptr, 0, &need);
        if (!r && GetLastError() != ERROR_INSUFFICIENT_BUFFER) break;
        if (need == 0) break;
        out.assign(12 + (size_t)need, 0);
        SIZE_T got = 0;
        if (!Compress(hc, in, n, out.data() + 12, need, &got)) break;
        memcpy(out.data(), kLzMagic, 4);
        wrU64(out.data() + 4, (uint64_t)n);
        out.resize(12 + (size_t)got);
        ok = true;
    } while (false);
    CloseCompressor(hc);
    return ok;
}

// blob 解压(magic 校验)。损坏/解压失败返回 false。
static bool lzDecompressBlob(const uint8_t* in, size_t n, std::vector<uint8_t>& out) {
    uint64_t raw = 0;
    if (!lzHeader(in, n, raw) || n <= 12) return false;
    DECOMPRESSOR_HANDLE hd = nullptr;
    if (!CreateDecompressor(COMPRESS_ALGORITHM_LZMS, nullptr, &hd)) return false;
    out.resize((size_t)raw);
    SIZE_T got = 0;
    BOOL ok = Decompress(hd, in + 12, n - 12, out.data(), (SIZE_T)raw, &got);
    CloseDecompressor(hd);
    return ok && got == (SIZE_T)raw;
}

// 条目落盘大小(安装后校验用): .lz = 解压后原始大小; 坏 blob 返回不可能
// 相等的值让校验失败暴露。
static uint64_t entryDiskSize(const State& s, const Entry& e) {
    if (!isLzEntryName(e.name)) return e.size;
    if (e.offset > s.payload.size() ||
        e.size > s.payload.size() - (size_t)e.offset) return e.size + 1;
    uint64_t raw = 0;
    if (!lzHeader(s.payload.data() + (size_t)e.offset, (size_t)e.size, raw))
        return e.size + 1;
    return raw;
}

// v2: 磁盘 payload 是 ZIP, 条目 "payload" 为文件原始拼接。
static bool inflatePayloadZip(const uint8_t* zip, size_t n, std::vector<uint8_t>& logical) {
    size_t zipStart = 0;
    std::vector<SetupZipEnt> ents;
    if (!setupZipLocate(zip, n, &zipStart) || zipStart != 0 ||
        !setupZipList(zip, n, zipStart, ents))
        return false;
    const SetupZipEnt* hit = nullptr;
    for (const auto& e : ents)
        if (strcmp(e.name, "payload") == 0) hit = &e;
    if (!hit) return false;
    return setupZipExtract(zip, n, *hit, logical);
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
    if ((ver != kFormatVersionV1 && ver != kFormatVersion) || trSz != kTrailerSize ||
        payloadSize > fsz || tableSize > fsz ||
        payloadSize + tableSize + kTrailerSize > fsz) {
        s.tailBroken = true;  // #2413
        s.baseExeSize = fsz;
        dbgPrint("[selfinst] 尾部标记存在但格式非法, 按已安装版处理\n");
        return s;
    }
    const uint8_t* table = exe.data() + fsz - kTrailerSize - tableSize;
    const uint8_t* payload = exe.data() + fsz - kTrailerSize - tableSize - payloadSize;
    // CRC 校验(磁盘上的 payload+table)
    uint32_t crcGot = crc32Calc(payload, (size_t)(payloadSize + tableSize));
    if (crcGot != crc) {
        s.tailBroken = true;  // #2413
        s.baseExeSize = fsz;
        dbgPrint("[selfinst] 尾部 CRC 校验失败(%08x != %08x), 按已安装版处理\n",
                 crcGot, crc);
        return s;
    }
    std::vector<uint8_t> logical;
    const uint8_t* logicalPtr = payload;
    uint64_t logicalSize = payloadSize;
    if (ver == kFormatVersion) {
        if (!inflatePayloadZip(payload, (size_t)payloadSize, logical)) {
            s.tailBroken = true;  // #2413
            s.baseExeSize = fsz;
            dbgPrint("[selfinst] 尾部 ZIP 解压失败, 按已安装版处理\n");
            return s;
        }
        logicalPtr = logical.data();
        logicalSize = logical.size();
    }
    // 解析文件表(偏移相对解压后的 payload)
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
        if (e.offset + e.size > logicalSize) { ok = false; break; }
        entries.push_back(std::move(e));
    }
    if (!ok || p != end) {
        s.tailBroken = true;  // #2413
        s.baseExeSize = fsz;
        dbgPrint("[selfinst] 文件表解析失败, 按已安装版处理\n");
        return s;
    }
    s.installerMode = true;
    s.baseExeSize = fsz - kTrailerSize - tableSize - payloadSize;
    s.payloadSize = logicalSize;
    s.entries = std::move(entries);
    if (ver == kFormatVersion)
        s.payload = std::move(logical);
    else
        s.payload.assign(logicalPtr, logicalPtr + logicalSize);
    dbgPrint("[selfinst] 安装程序版 v%u: 基础exe=%llu 字节, 尾部磁盘 %llu / 解压 %llu 字节 / %u 文件\n",
             ver, (unsigned long long)s.baseExeSize,
             (unsigned long long)(payloadSize + tableSize + kTrailerSize),
             (unsigned long long)logicalSize, (uint32_t)s.entries.size());
    return s;
}

bool isInstallerMode() { return ensureDetected().installerMode; }
const std::vector<Entry>& files() { return ensureDetected().entries; }
uint64_t baseExeSize() { return ensureDetected().baseExeSize; }

bool tailInvalid() {  // #2413
    ensureDetected();
    return g_state.tailBroken;
}

bool hasTailFile(const std::string& name) {
    if (!isInstallerMode()) return false;
    for (const auto& e : files())
        if (e.name == name) return true;
    return false;
}

bool fileBlob(const std::string& name, const uint8_t** data, uint64_t* size) {
    const State& s = ensureDetected();
    if (!s.installerMode) return false;
    for (const auto& e : s.entries) {
        if (e.name != name) continue;
        if (e.offset + e.size > s.payload.size()) return false;
        if (data) *data = s.payload.data() + (size_t)e.offset;
        if (size) *size = e.size;
        return true;
    }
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
// 数据源:
//  ①安装程序版自身尾部文件表(完整闭包; exe目录可能是下载盘不做磁盘收集)
//  ②磁盘 exe 目录(已安装版):
//     - 已安装布局(有 uninstall.exe/uninstall_manifest.txt): 全量收集
//       (程序+所有数据, 含用户新增的额外脚本/Shader/数据、#2480 导入粒子
//       副本 res/import/ 与 fcc.json; 仅排除缓存 .cache/.wallpaper/
//       .fcc_cache 与运行期生成物 language.json 等)
//     - 开发树: 白名单(plugins/*.dll、lua/*.lua、
//       *.fpk、fcc.exe(命令行代理)/fcc.ico/uninstall.exe/LICENSE; 无 res.fpk 时打包项目 res/)
// 同名文件: 尾部优先(自身内容自洽), 磁盘版本仅在尾部缺失时补充。
// ============================================================================

// 单个数据源条目: 名字 + 取内容函数
struct PackItem {
    std::string name;
    bool fromTail = false;       // true: 取自身尾部; false: 磁盘路径
    fs::path diskPath;
    uint64_t tailOffset = 0;
    uint64_t tailSize = 0;
    std::vector<uint8_t> memData;  // 内存条目(LZMS 压缩产物); 非空优先于其余来源
};

// 打包错误文案: cliCtx 且 stdout 是管道(典型: MSBuild 捕获自定义命令输出
// 按 ACP 解码打回控制台)时 UTF-8 中文必乱码 → 英文; 其余场景(真实控制台
// 交互 CLI / GUI 打包, 错误显示在界面上)用 i18n 翻译文案。
static std::string packErr(bool cliCtx, const char* cn, const char* en) {
    return (cliCtx && !cliIsRealConsole()) ? std::string(en)
                                           : std::string(_(cn));
}

std::string makeInstaller(const std::string& targetPath,
                          const std::function<void(float)>& progress,
                          bool cliCtx,
                          const std::vector<std::pair<std::string,
                              std::vector<uint8_t>>>* extraFiles) {
    const State& s = ensureDetected();

    // 1. 基础 exe = 自身(已安装版=全文件; 安装版=剥离旧尾)
    std::vector<uint8_t> exe;
    if (!readSelfExe(exe))
        return packErr(cliCtx, "错误: 无法读取自身 exe\n",
                       "ERROR: cannot read self exe\n");
    if (s.installerMode) {
        if (s.baseExeSize == 0 || s.baseExeSize > exe.size())
            return packErr(cliCtx, "错误: 自身尾部基础 exe 大小非法\n",
                           "ERROR: invalid base exe size in self tail\n");
        exe.resize((size_t)s.baseExeSize);
    }
    // #2523(风主令): 分发 exe 全签名 — 外部签名 hook。基础 exe(ZIP "e"
    // 条目)在嵌入前经 FCC_SIGN_INNER_CMD 指向的签名脚本(与 build.bat 共
    // 用的 scripts/sign_file.bat)签 Authenticode; hook 后映像不再被修
    // 改, "e" 条目即带有效签名。脚本退出非 0 = 签名失败, 中止打包(拒绝
    // 静默产出无签名包); 无证书时脚本 WARNING 退出 0, 映像保持未签(与
    // 旧流程一致)。
    if (const char* signScript = fcc::envGet("FCC_SIGN_INNER_CMD");
        signScript && *signScript) {
        wchar_t wtmp[MAX_PATH];
        DWORD tn = GetTempPathW(MAX_PATH, wtmp);
        if (tn == 0 || tn >= MAX_PATH)
            return packErr(cliCtx, "错误: 无法取得临时目录\n",
                           "ERROR: cannot get temp dir\n");
        // (#2592) 固定名 fcc_sign_inner.exe 在多事务并发构建(同一用户/同一
        // %TEMP%)时互斥碰撞: 一方 CreateFileW(share=0) 持有, 另一方直接
        // ERROR_SHARING_VIOLATION "cannot write signing temp file" 构建失败。
        // PID 后缀彻底消除并发撞名, 各路径仍统一 DeleteFileW 清理。
        std::wstring tmp = std::wstring(wtmp) + L"fcc_sign_inner_" +
                           std::to_wstring(GetCurrentProcessId()) + L".exe";
        {
            HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr,
                                   CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h == INVALID_HANDLE_VALUE)
                return packErr(cliCtx, "错误: 无法写签名临时文件\n",
                               "ERROR: cannot write signing temp file\n");
            DWORD wr = 0;
            BOOL wok = WriteFile(h, exe.data(), (DWORD)exe.size(), &wr, nullptr) &&
                       wr == (DWORD)exe.size();
            CloseHandle(h);
            if (!wok)
                return packErr(cliCtx, "错误: 无法写签名临时文件\n",
                               "ERROR: cannot write signing temp file\n");
        }
        std::wstring cmd = L"cmd.exe /c \"\"" +
                           fcc::utf8ToPath(signScript).wstring() +
                           L"\" \"" + tmp + L"\"\"";
        std::vector<wchar_t> cbuf(cmd.begin(), cmd.end());
        cbuf.push_back(0);
        STARTUPINFOW ssi{};
        ssi.cb = sizeof(ssi);
        PROCESS_INFORMATION spi{};
        if (!CreateProcessW(nullptr, cbuf.data(), nullptr, nullptr, FALSE,
                            CREATE_NO_WINDOW, nullptr, nullptr, &ssi, &spi)) {
            DeleteFileW(tmp.c_str());
            return packErr(cliCtx, "错误: 无法启动签名脚本\n",
                           "ERROR: cannot launch signing script\n");
        }
        CloseHandle(spi.hThread);
        WaitForSingleObject(spi.hProcess, 300000);  // 5min: 时间戳服务可达性
        DWORD src = 1;
        GetExitCodeProcess(spi.hProcess, &src);
        CloseHandle(spi.hProcess);
        if (src != 0) {
            DeleteFileW(tmp.c_str());
            return packErr(cliCtx, "错误: 基础 exe 签名失败\n",
                           "ERROR: base exe signing failed\n");
        }
        // 读回(无证书场景脚本跳过签名, 文件不变, 读回等价)
        HANDLE h = CreateFileW(tmp.c_str(), GENERIC_READ, FILE_SHARE_READ,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            DeleteFileW(tmp.c_str());
            return packErr(cliCtx, "错误: 无法读回签名结果\n",
                           "ERROR: cannot read back signed file\n");
        }
        LARGE_INTEGER ssz;
        BOOL ok = GetFileSizeEx(h, &ssz) && ssz.QuadPart > 0 &&
                  ssz.QuadPart < 512ll * 1024 * 1024;
        std::vector<uint8_t> signedExe;
        if (ok) {
            signedExe.resize((size_t)ssz.QuadPart);
            size_t got = 0;
            while (got < signedExe.size()) {
                DWORD rd = 0;
                DWORD chunk = (DWORD)std::min<size_t>(signedExe.size() - got, 1u << 30);
                if (!ReadFile(h, signedExe.data() + got, chunk, &rd, nullptr) ||
                    rd == 0) {
                    ok = FALSE;
                    break;
                }
                got += rd;
            }
        }
        CloseHandle(h);
        DeleteFileW(tmp.c_str());
        if (!ok || signedExe.empty())
            return packErr(cliCtx, "错误: 无法读回签名结果\n",
                           "ERROR: cannot read back signed file\n");
        exe = std::move(signedExe);
    }
    if (progress) progress(0.02f);

    // 2. 收集数据源:
    //    - 安装程序版: 仅尾部(尾部即当初 --installer 打包的完整闭包; 安装
    //      程序版的 exe 目录多为下载盘, 全量收集必误打包无关文件)
    //    - 已安装布局(有 uninstall.exe/uninstall_manifest.txt): 全量收集
    //      exe 目录(程序+所有数据, 含用户新增的额外脚本/Shader/数据, 仅
    //      排除缓存与运行期生成物)
    //    - 开发树: 白名单收集(build 产物目录含海量测试图/.lib/.map 垃圾)
    std::vector<PackItem> items;
    wchar_t wexe[MAX_PATH * 4];
    DWORD n = GetModuleFileNameW(nullptr, wexe, MAX_PATH * 4);
    if (n == 0)
        return packErr(cliCtx, "错误: 无法确定 exe 路径\n",
                       "ERROR: cannot determine exe path\n");
    fs::path exeDir = fs::path(wexe).parent_path();
    // 2a. 自身尾部文件(安装版): 全部纳入, 尾部优先(与磁盘同名时去重保留尾部)
    //     — share/* 分享挂载旧数据剔除不透传(#2410: 分享数据以本次制作为准,
    //       重新打包安装程序产出干净安装包)
    //     — install_timing.bin(#2424) 单独择优(见 2t), 不在此直接透传
    PackItem tailTiming;
    bool hasTailTiming = false;
    for (const auto& e : s.entries) {
        if (isShareEntryName(e.name)) continue;
        if (e.name == "install_timing.bin") {
            tailTiming = {e.name, true, fs::path(), e.offset, e.size};
            hasTailTiming = true;
            continue;
        }
        items.push_back({e.name, true, fs::path(), e.offset, e.size});
    }
    // 2z. 追加注入条目(#2410 制作分享程序): 内存字节(share/manifest.json、
    //     share/<媒体>、share/media.fcc.json、share/<bgm>、share/<cover>)
    if (extraFiles) {
        for (const auto& [name, bytes] : *extraFiles) {
            if (name.empty() || bytes.empty()) continue;
            PackItem it;
            it.name = name;
            it.memData = bytes;
            items.push_back(std::move(it));
        }
    }
    // 2b. 磁盘 exe 目录(仅非安装程序版 — 见上)
    if (!s.installerMode) {
        std::vector<std::pair<std::string, fs::path>> disk;
        std::error_code ec;
        // #2583: libmpv-2.dll 打包进安装程序(不再按需下载)。(#3023 风主令
        // #15343) 分享程序一律同带 — 图片分享也可挂背景音乐, 接收方运行/
        // 安装后都要有解码能力, 不再按 extraFiles(分享模式)排除。
        // 已安装布局判定: 卸载器或安装清单任一存在
        bool installed = fs::exists(exeDir / "uninstall.exe", ec) ||
                         fs::exists(exeDir / "uninstall_manifest.txt", ec);
        if (installed) {
            // 全量递归收集 — 仅排除:
            //  · 缓存目录 .cache/.wallpaper/.fcc_cache(任意深度, fcc 自管)
            //  · 运行期生成文件: language.json(#2624 已废除 — 老用户盘上
            //    遗留文件不打包, 免得装到新机成死文件)、uninstall_manifest.txt
            //    (安装时重新生成)、.fcc.json/.icc.json(图片同目录缓存)
            //  · 自身 fcc.exe(基础 exe 已单独作为包体) / 目标输出文件自身
            //  · #2480: fcc.json 不再排除 — 导入粒子特效(particle.imports
            //    + res/import/<ident>/ 模型副本)随包携带, 安装时与目标
            //    既有配置受控合并(用户配置优先, 见 gui.inc extractFccJson)
            fs::path selfExe(wexe);
            fs::path targetP = fcc::utf8ToPath(targetPath);
            auto isExcludedName = [](const std::string& name) {
                return name == "language.json" ||
                       name == "uninstall_manifest.txt" ||
                       name == ".fcc.json" || name == ".icc.json" ||
                       name == "libmpv-2.dll.new" ||     // 下载临时/中断
                       name == "libmpv-2.dll.new.part" ||  // 残留分块(42MB 级)
                       // (#3494) 改名前旧产物(旧版安装目录重打包场景): 旧代理及其 map、
                       // 旧主程序符号表(新主程序 map 为 FanSeeSee.map; 新代理 fcc.exe 的
                       // map 不随安装分发)。安装时由迁移步骤清理。
                       name == "fcc_cli.exe" || name == "fcc_cli.map" ||
                       name == "fcc.map";
            };
            std::function<void(const fs::path&, const std::string&)> sweep =
                [&](const fs::path& dir, const std::string& prefix) {
                    for (auto& entry : fs::directory_iterator(dir, ec)) {
                        if (ec) return;
                        std::error_code ec2;
                        std::string fname =
                            entry.path().filename().generic_string();
                        if (entry.is_directory(ec2) && !entry.is_symlink(ec2)) {
                            if (fname == ".cache" || fname == ".wallpaper" ||
                                fname == ".fcc_cache" || fname == ".git")
                                continue;
                            // shaders/i18n/ 全部由 fpk/res.fpk 承载 —
                            // staging 残留(增量收集不自清的死文件)与
                            // crash/(运行产物)一律排除, 防双重打包。
                            if (fname == "shaders" || fname == "i18n" ||
                                fname == "crash" || fname == "extensions")
                                continue;
                            sweep(entry.path(), prefix + fname + "/");
                            continue;
                        }
                        if (!entry.is_regular_file(ec2)) continue;
                        if (isExcludedName(fname)) continue;
                        // 构建期 stamp(增量标记, 非安装产物; 旧名 fcc.exe.stamp 一并排除)
                        if (fname == "FanSeeSee.exe.stamp" || fname == "fcc.exe.stamp")
                            continue;
                        std::error_code eqec;
                        if (fs::equivalent(entry.path(), selfExe, eqec))
                            continue;
                        if (entry.path() == targetP)
                            continue;
                        disk.push_back({prefix + fname, entry.path()});
                    }
                };
            sweep(exeDir, "");
        } else {
            // 开发树白名单
            // fcc.exe(命令行代理, #3494 原名 fcc_cli.exe) / fcc.ico / uninstall.exe /
            // LICENSE / README.md (存在才收; LICENSE=用户协议页数据源, README/许可清单=
            // 关于页第三方许可按钮与随安装文档)
            // map.hash: FanSeeSee.map 指纹 — 打包进安装包, 崩溃报告
            // 读取它记录 map_hash 行供符号化端校验
            // FanSeeSee.map: Release 链接器符号表(存在才收, 下方统一转 LZMS
            // 压缩条目 FanSeeSee.map.lz)
            // FccThumb.dll: 资源管理器缩略图 Shell 扩展
            for (const char* f : {appname::kCliExeA, "fcc.ico", "uninstall.exe",
                                  "LICENSE", "README.md", "map.hash",
                                  "FccThumb.dll", "FanSeeSee.map"}) {
                fs::path p = exeDir / f;
                if (fs::exists(p, ec) && fs::is_regular_file(p, ec)) {
                    disk.push_back({f, p});
                    continue;
                }
                // 开发树回退: exe 在 build\Release, LICENSE/README.md 在仓库根
                // — 向上最多3级查找
                if (strcmp(f, "LICENSE") == 0 || strcmp(f, "README.md") == 0) {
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
            // THIRD_PARTY_LICENSES.md — 第三方开源许可清单随安装器分发:
            // staging 命中(打包机)或开发树向上回源 3rd/
            {
                fs::path staged = exeDir / "THIRD_PARTY_LICENSES.md";
                if (fs::exists(staged, ec) && fs::is_regular_file(staged, ec)) {
                    disk.push_back({"THIRD_PARTY_LICENSES.md", staged});
                } else {
                    fs::path q = exeDir;
                    for (int up = 0; up < 6; up++) {
                        fs::path cand = q / "3rd" / "THIRD_PARTY_LICENSES.md";
                        if (fs::exists(cand, ec) &&
                            fs::is_regular_file(cand, ec)) {
                            disk.push_back({"THIRD_PARTY_LICENSES.md", cand});
                            break;
                        }
                        fs::path parent = q.parent_path();
                        if (parent == q) break;
                        q = parent;
                    }
                }
            }
            // plugins/*.dll (含 libmpv-2.dll — #2583 打包进安装程序;
            // #3023 起分享程序同带, 不再排除)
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
            // include/fcc_plugin_api.h — 插件API头文件随安装器分发(#2059):
            // staging 命中(打包机)或开发树向上回源 src/plugins/
            {
                fs::path staged = exeDir / "include" / "fcc_plugin_api.h";
                if (fs::exists(staged, ec) && fs::is_regular_file(staged, ec)) {
                    disk.push_back({"include/fcc_plugin_api.h", staged});
                } else {
                    fs::path q = exeDir;
                    for (int up = 0; up < 6; up++) {
                        fs::path cand = q / "src" / "plugins" /
                                        "fcc_plugin_api.h";
                        if (fs::exists(cand, ec) &&
                            fs::is_regular_file(cand, ec)) {
                            disk.push_back({"include/fcc_plugin_api.h", cand});
                            break;
                        }
                        fs::path parent = q.parent_path();
                        if (parent == q) break;
                        q = parent;
                    }
                }
            }
            // (#2480) fcc.json + res/import/** — 导入粒子特效自包含携带:
            // 开发树导入用原绝对路径, 打包时把模型+外部依赖(gltf buffers/
            // images uri、fbx 同级文件/textures子目录)统一**内存条目**收进
            // res/import/<ident>/(res.fpk 已排除 import/ 目录防双重打包),
            // fcc.json 记录 path **重写为相对路径**(接收方全新电脑
            // loadImportsJson 解析根=尾部提取目录 — 分享程序/安装程序运行
            // 期正确恢复特效)。packResFpk 在其后执行, items 收集顺序无碍。
            {
                fs::path cfg = exeDir / "fcc.json";
                std::error_code ec2;
                if (fs::exists(cfg, ec2) && fs::is_regular_file(cfg, ec2)) {
                    std::vector<uint8_t> raw;
                    {
                        std::ifstream f(cfg, std::ios::binary);
                        if (f) {
                            raw.resize((size_t)fs::file_size(cfg, ec2));
                            f.read((char*)raw.data(), (std::streamsize)raw.size());
                            raw.resize((size_t)f.gcount());
                        }
                    }
                    nlohmann::json j;
                    bool hasImports = false;
                    try {
                        j = nlohmann::json::parse(raw);
                        if (j.is_object() && j.contains("particle") &&
                            j["particle"].is_object() &&
                            j["particle"].contains("imports") &&
                            j["particle"]["imports"].is_string()) {
                            auto arr = nlohmann::json::parse(
                                j["particle"]["imports"].get<std::string>());
                            if (arr.is_array() && !arr.empty()) hasImports = true;
                            // 条目防重(name→已收; 同名同内容才复用)
                            std::map<std::string, std::vector<uint8_t>> memSeen;
                            auto memEnt = [&](const fs::path& src,
                                              const std::string& name) {
                                if (memSeen.count(name)) return;
                                std::error_code e3;
                                if (!fs::is_regular_file(src, e3)) return;
                                std::ifstream sf(src, std::ios::binary);
                                if (!sf) return;
                                std::vector<uint8_t> b(
                                    (size_t)fs::file_size(src, e3));
                                sf.read((char*)b.data(),
                                        (std::streamsize)b.size());
                                if ((size_t)sf.gcount() != b.size()) return;
                                memSeen[name] = b;
                                PackItem it;
                                it.name = name;
                                it.memData = std::move(b);
                                items.push_back(std::move(it));
                            };
                            if (hasImports) {
                                for (auto& r : arr) {
                                    std::string idn = r.value("ident", "");
                                    std::string pth = r.value("path", "");
                                    if (idn.empty() || pth.empty()) continue;
                                    fs::path src = fcc::utf8ToPath(pth);
                                    std::error_code e3;
                                    if (!fs::is_regular_file(src, e3)) continue;
                                    std::string dstDir = "res/import/" + idn;
                                    std::string dstName =
                                        dstDir + "/" + src.filename().generic_string();
                                    memEnt(src, dstName);
                                    // gltf: buffers/images 非 data:/网络/绝对 uri
                                    std::string extl = src.extension().string();
                                    for (auto& c : extl)
                                        c = (char)tolower((unsigned char)c);
                                    if (extl == ".gltf") {
                                        try {
                                            std::ifstream gf(src, std::ios::binary);
                                            auto gj = nlohmann::json::parse(gf);
                                            for (const char* sec :
                                                 {"buffers", "images"}) {
                                                if (!gj.contains(sec) ||
                                                    !gj[sec].is_array()) continue;
                                                for (const auto& el : gj[sec]) {
                                                    if (!el.contains("uri") ||
                                                        !el["uri"].is_string())
                                                        continue;
                                                    std::string u =
                                                        el["uri"].get<std::string>();
                                                    if (u.empty() ||
                                                        u.rfind("data:", 0) == 0 ||
                                                        u.rfind("http://", 0) == 0 ||
                                                        u.rfind("https://", 0) == 0 ||
                                                        (u.size() > 1 && u[1] == ':') ||
                                                        u[0] == '/' || u[0] == '\\')
                                                        continue;
                                                    bool badSeg = false;
                                                    size_t s2 = 0;
                                                    for (;;) {
                                                        size_t e4 = u.find('/', s2);
                                                        std::string seg = u.substr(
                                                            s2,
                                                            e4 == std::string::npos
                                                                ? std::string::npos
                                                                : e4 - s2);
                                                        if (seg.empty() || seg == "." ||
                                                            seg == "..") { badSeg = true; break; }
                                                        if (e4 == std::string::npos) break;
                                                        s2 = e4 + 1;
                                                    }
                                                    if (badSeg) continue;
                                                    memEnt(src.parent_path() /
                                                               fcc::utf8ToPath(u),
                                                           dstDir + "/" + u);
                                                }
                                            }
                                        } catch (const std::exception& e) {
                                            LOGW("[安装] gltf依赖收集异常(跳过随行文件): %s\n",
                                                 e.what());
                                        } catch (...) {
                                            LOGW("[安装] gltf依赖收集未知异常(跳过随行文件)\n");
                                        }
                                    } else if (extl == ".fbx") {
                                        // 运行期 tex_dirs=副本目录: 同级文件平铺
                                        // 随行 + textures/ 子目录(存在才收)
                                        for (auto& entry : fs::directory_iterator(
                                                 src.parent_path(), e3)) {
                                            if (e3) break;
                                            if (!entry.is_regular_file(e3)) continue;
                                            memEnt(entry.path(),
                                                   dstDir + "/" + entry.path()
                                                                .filename()
                                                                .generic_string());
                                        }
                                        fs::path txd =
                                            src.parent_path() / "textures";
                                        if (fs::is_directory(txd, e3))
                                            for (auto& entry : fs::directory_iterator(
                                                     txd, e3)) {
                                                if (e3) break;
                                                if (!entry.is_regular_file(e3))
                                                    continue;
                                                memEnt(entry.path(), dstDir + "/textures/" +
                                                           entry.path()
                                                               .filename()
                                                               .generic_string());
                                            }
                                    }
                                    // 记录 path 重写为相对路径(接收方解析根=提取目录)
                                    r["path"] = dstName;
                                }
                                j["particle"]["imports"] = arr.dump();
                            }
                        }
                    } catch (...) { j = nlohmann::json(); }
                    if (hasImports && j.is_object()) {
                        std::string out = j.dump(2) + "\n";
                        PackItem it;
                        it.name = "fcc.json";
                        it.memData.assign(out.begin(), out.end());
                        items.push_back(std::move(it));
                    } else if (fs::exists(cfg, ec)) {
                        disk.push_back({"fcc.json", cfg});   // 无导入记录: 原样
                    }
                }
            }
            // 项目 res/ → fpk/res.fpk (排除 ora/png/脚本等源文件, 含 .fcc_cache)
            // (#2424) 打包源必须**完整项目 res**: projectResDir 可能指向
            // exe 旁残缺快照(历史部署残留, 仅部分子目录 — 曾打出 169 文件
            // 残缺包: 缺 i18n/sounds/textures/fcc.jpg/新shader → 安装期
            // base=0 编译失败)。以 fcc.jpg+i18n 实存为完整特征, 不完整时
            // 向上探测完整 res; 找不到直接报错 — 宁不出包不出残缺包。
            {
                auto resComplete = [](const std::string& d) {
                    if (d.empty()) return false;
                    std::error_code ec;
                    return fs::exists(fcc::utf8ToPath(d + "/fcc.jpg"), ec) &&
                           fs::exists(fcc::utf8ToPath(d + "/i18n"), ec) &&
                           fs::is_directory(fcc::utf8ToPath(d + "/i18n"), ec);
                };
                std::string resSrc = fpk::projectResDir();
                if (!resComplete(resSrc)) {
                    fs::path q = exeDir;
                    for (int up = 0; up < 6; up++) {
                        std::error_code ec;
                        fs::path cand = q / "res";
                        if (fs::exists(cand / "fcc.jpg", ec) &&
                            fs::is_directory(cand / "i18n", ec)) {
                            resSrc = fcc::pathToUtf8(cand);
                            break;
                        }
                        fs::path parent = q.parent_path();
                        if (parent == q) break;
                        q = parent;
                    }
                }
                if (!resComplete(resSrc))
                    return packErr(cliCtx,
                                   "错误: 未找到完整 res 目录(fcc.jpg+i18n), "
                                   "拒绝打包残缺 res.fpk\n",
                                   "ERROR: complete res directory (fcc.jpg+"
                                   "i18n) not found, refusing to pack "
                                   "incomplete res.fpk\n");
                fs::path fpkOut = exeDir / "fpk" / "res.fpk";
                fs::create_directories(fpkOut.parent_path(), ec);
                if (!fpk::packResFpk(resSrc, fcc::pathToUtf8(fpkOut)))
                    return packErr(cliCtx, "错误: 打包 res.fpk 失败\n",
                                   "ERROR: failed to pack res.fpk\n");
                disk.push_back({"fpk/res.fpk", fpkOut});
            }
            // *.fpk 覆盖包(相对 exe; 跳过缓存/扩展包目录 — 扩展不进安装器)
            {
                std::function<void(const fs::path&, const std::string&)> sweepFpk =
                    [&](const fs::path& dir, const std::string& prefix) {
                        std::error_code ec2;
                        for (auto& entry : fs::directory_iterator(dir, ec2)) {
                            if (ec2) break;
                            std::string fname =
                                entry.path().filename().generic_string();
                            if (entry.is_directory(ec2) && !entry.is_symlink(ec2)) {
                                if (fname == ".cache" || fname == ".wallpaper" ||
                                    fname == ".fcc_cache" || fname == ".git" ||
                                    fname == "extensions")
                                    continue;
                                sweepFpk(entry.path(), prefix + fname + "/");
                                continue;
                            }
                            if (!entry.is_regular_file(ec2)) continue;
                            std::string ext = entry.path().extension().string();
                            for (auto& c : ext)
                                c = (char)tolower((unsigned char)c);
                            if (ext == ".fpk")
                                disk.push_back({prefix + fname, entry.path()});
                        }
                    };
                sweepFpk(exeDir, "");
            }
            // 扩展包不纳入安装器 — 安装包不带extensions目录
        }
        // FanSeeSee.map → LZMS 压缩条目 "FanSeeSee.map.lz"（#9662: map 本体压缩进包,
        // 安装时解压还原; 27MB → ~2.3MB。map.hash 校验的是解压后内容,
        // 语义不变; #3494 map 名随主程序改名, 旧版安装目录里的 fcc.map 为旧主程序
        // 符号表, 已由 isExcludedName 排除不再打包）。压缩失败=硬错误: 静默缺 map
        // 会让安装版崩溃报告退化为裸地址。开发树(白名单)与已安装布局(全量)在此
        // 统一处理; 尾部条目(重打包场景)已是压缩形态, 原样透传。
        for (auto& [name, path] : disk) {
            if (name != "FanSeeSee.map") continue;
            std::error_code cec;
            uint64_t msz = fs::file_size(path, cec);
            std::vector<uint8_t> raw;
            bool readOk = false;
            if (!cec && msz > 0 && msz < 256ull * 1024 * 1024) {
                raw.resize((size_t)msz);
                std::ifstream mf(path, std::ios::binary);
                if (mf) {
                    mf.read((char*)raw.data(), (std::streamsize)msz);
                    readOk = (uint64_t)mf.gcount() == msz;
                }
            }
            std::vector<uint8_t> comp;
            if (!readOk || !lzCompressBlob(raw.data(), raw.size(), comp))
                return packErr(cliCtx,
                               "错误: FanSeeSee.map 读取/压缩失败(崩溃符号表无法打包)\n",
                               "ERROR: FanSeeSee.map read/compress failed - crash "
                               "symbols not packed\n");
            PackItem it;
            it.name = "FanSeeSee.map.lz";
            it.memData = std::move(comp);
            items.push_back(std::move(it));
            name.clear();  // 已转压缩条目, 跳过普通落盘
        }
        for (auto& [name, path] : disk) {
            if (name.empty()) continue;
            items.push_back({name, false, path, 0, 0});
        }
    }

    // 2l. (#3023 风主令#15343) plugins/libmpv-2.dll 必带兜底: 上方磁盘收集只在
    //     "已安装布局 sweep / 开发树白名单"路径命中该 dll; 安装程序版
    //     (installerMode: 仅透传自身尾部, 不扫磁盘)重打包时若旧包未含 libmpv
    //     (分享程序等), 产出即整体缺失 → 接收方无视频/音乐解码能力。按
    //     exe目录plugins → 已安装 %LOCALAPPDATA%\FanSeeSee\plugins →
    //     %TEMP%\fcc_self\plugins 顺序探测本机合法副本补注(下载残留
    //     .new/.part 由 dllPresentIn 的大小判据天然排除)。
    {
        bool has = false;
        for (const auto& it : items)
            if (it.name == "plugins/libmpv-2.dll") { has = true; break; }
        if (!has) {
            std::vector<fs::path> probes;
            probes.push_back(exeDir / "plugins");
            wchar_t appdata[MAX_PATH];
            DWORD na = GetEnvironmentVariableW(L"LOCALAPPDATA", appdata, MAX_PATH);
            if (na > 0 && na < MAX_PATH)
                probes.push_back(fs::path(appdata) / L"FanSeeSee" / L"plugins");
            wchar_t wtL[MAX_PATH];
            DWORD nt = GetTempPathW(MAX_PATH, wtL);
            if (nt > 0 && nt < MAX_PATH)
                probes.push_back(fs::path(wtL) / L"fcc_self" / L"plugins");
            for (const auto& dir : probes) {
                std::string u = fcc::pathToUtf8(dir);
                if (!mpvfetch::dllPresentIn(u)) continue;
                items.push_back(
                    {"plugins/libmpv-2.dll", false, dir / L"libmpv-2.dll", 0, 0});
                std::error_code ecL;
                dbgPrint("[selfinst] 打包补注 libmpv-2.dll: %s (%.1fMB)\n",
                         u.c_str(),
                         (double)fs::file_size(dir / L"libmpv-2.dll", ecL) /
                             1048576.0);
                break;
            }
        }
    }

    // 2t. (#2424/#11420) 耗时记录条目 install_timing.bin 择优注入:
    //     已安装布局: 上方 sweep 已自动收集 exe 目录副本(用户机最可靠,
    //       同名去重规则保留磁盘版 — 分享程序/重打包即"再次打包之")
    //     开发树/安装程序版: 从 %TEMP%\fcc_installer\install_timing.bin
    //       注入(构建机实测); 尾部旧条目时间戳更新则透传旧条目
    {
        // 二进制头时间戳(offset16, u64 LE); 非法返回 0
        auto timingStampMs = [](const uint8_t* b, size_t n) -> uint64_t {
            if (n < 25 || memcmp(b, kInstTimingMagic, 8) != 0) return 0;
            uint64_t v = 0;
            for (int i = 0; i < 8; i++) v |= (uint64_t)b[16 + i] << (8 * i);
            return v;
        };
        std::vector<uint8_t> localBin;
        uint64_t localStamp = 0;
        wchar_t wtT[MAX_PATH];
        DWORD tnT = GetTempPathW(MAX_PATH, wtT);
        if (tnT > 0 && tnT < MAX_PATH) {
            std::ifstream tf(fs::path(wtT) / L"fcc_installer" /
                                 L"install_timing.bin",
                             std::ios::binary);
            if (tf) {
                tf.seekg(0, std::ios::end);
                auto sz = tf.tellg();
                if (sz >= 25 && sz < (std::streamoff)(1 << 20)) {
                    tf.seekg(0);
                    localBin.resize((size_t)sz);
                    tf.read((char*)localBin.data(), (std::streamsize)sz);
                    localStamp = timingStampMs(localBin.data(), localBin.size());
                    if (!localStamp) localBin.clear();
                }
            }
        }
        uint64_t tailStamp = 0;
        if (hasTailTiming && tailTiming.tailSize >= 25 &&
            tailTiming.tailOffset + 25 <= s.payload.size())
            tailStamp = timingStampMs(
                s.payload.data() + (size_t)tailTiming.tailOffset, 25);
        if (localStamp > tailStamp) {
            PackItem it;
            it.name = "install_timing.bin";
            it.memData = std::move(localBin);
            items.push_back(std::move(it));
            dbgPrint("[selfinst] 打包耗时记录: 注入本机最新记录 (%llu)\n",
                     (unsigned long long)localStamp);
        } else if (hasTailTiming) {
            items.push_back(std::move(tailTiming));   // 尾部旧条目透传
        }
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
        return packErr(cliCtx, "错误: exe 目录下未找到任何可打包文件\n",
                       "ERROR: no packable files found in exe directory\n");

    // 3. 组装 payload + 文件表
    std::vector<uint8_t> payload, table;
    uint64_t off = 0;
    std::error_code ec;
    size_t itemIdx = 0;
    const size_t itemCount = items.size();
    for (const auto& it : items) {
        uint64_t sz = 0;
        uint64_t start = payload.size();
        if (!it.memData.empty()) {
            sz = it.memData.size();
            payload.insert(payload.end(), it.memData.begin(), it.memData.end());
        } else if (it.fromTail) {
            sz = it.tailSize;
            payload.resize((size_t)(start + sz));
            memcpy(payload.data() + start, s.payload.data() + it.tailOffset,
                   (size_t)sz);
        } else {
            std::ifstream f(it.diskPath, std::ios::binary);
            if (!f)
                return packErr(cliCtx, "错误: 无法读取文件: ",
                               "ERROR: cannot read file: ") +
                       it.name + "\n";
            sz = (uint64_t)fs::file_size(it.diskPath, ec);
            if (ec)
                return packErr(cliCtx, "错误: 无法获取大小: ",
                               "ERROR: cannot get size: ") +
                       it.name + "\n";
            payload.resize((size_t)(start + sz));
            f.read((char*)payload.data() + start, (std::streamsize)sz);
            if ((uint64_t)f.gcount() != sz)
                return packErr(cliCtx, "错误: 读取不完整: ",
                               "ERROR: short read: ") +
                       it.name + "\n";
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
    // CreateFileW 而非 ofstream: 需要精确的 Win32 错误码定位打开失败原因。
    // 同名旧 exe 常被杀毒/索引器短暂独占, 或被运行中的安装包/并发构建占用
    // (sharing violation) — 占用类错误先短暂重试, 其余(路径/权限/盘满)立即报错。
    HANDLE hOut = INVALID_HANDLE_VALUE;
    DWORD openErr = 0;
    for (int attempt = 0; attempt < 10; ++attempt) {
        hOut = CreateFileW(target.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                           nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                           nullptr);
        if (hOut != INVALID_HANDLE_VALUE) break;
        openErr = GetLastError();
        if (openErr != ERROR_SHARING_VIOLATION &&
            openErr != ERROR_LOCK_VIOLATION && openErr != ERROR_ACCESS_DENIED)
            break;
        Sleep(200);
    }
    if (hOut == INVALID_HANDLE_VALUE) {
        char eb[96];
        snprintf(eb, sizeof(eb), " (Win32 error %lu)", (unsigned long)openErr);
        return packErr(cliCtx,
                       "错误: 无法创建目标文件 - 可能被占用(运行中的安装"
                       "包/杀毒扫描/并发构建): ",
                       "ERROR: cannot create target file - locked? running "
                       "installer/AV scan/concurrent build: ") +
               targetPath + eb + "\n";
    }
    // 逻辑 payload → ZIP 条目 "payload"。压不小则 setupZipWrite 自动 STORED。
    SetupZipItem zitem;
    zitem.name = "payload";
    zitem.data = payload.data();
    zitem.size = payload.size();
    zitem.store = false;
    std::vector<uint8_t> zipBytes;
    if (payload.size() > 0xFFFFFFFFu || !setupZipWrite(&zitem, 1, zipBytes))
        return packErr(cliCtx, "错误: 资源 ZIP 压缩失败\n",
                       "ERROR: resource zip compression failed\n");
    {
        std::vector<uint8_t> back;
        if (!inflatePayloadZip(zipBytes.data(), zipBytes.size(), back) || back != payload)
            return packErr(cliCtx, "错误: 资源 ZIP 回读校验失败\n",
                           "ERROR: resource zip round-trip check failed\n");
    }
    payload.clear();
    payload.shrink_to_fit();
    if (progress) progress(0.92f);

    // CRC32(磁盘 payload ZIP || table)
    std::vector<uint8_t> tail(zipBytes);
    tail.insert(tail.end(), table.begin(), table.end());
    uint32_t crc = crc32Calc(tail.data(), tail.size());
    uint8_t tr[kTrailerSize] = {};
    memcpy(tr, kMagic, 8);
    wrU32(tr + 8, kFormatVersion);
    wrU64(tr + 12, (uint64_t)zipBytes.size());
    wrU64(tr + 20, (uint64_t)table.size());
    wrU32(tr + 28, (uint32_t)items.size());
    wrU32(tr + 32, crc);
    wrU32(tr + 36, kTrailerSize);
    tail.insert(tail.end(), tr, tr + kTrailerSize);
    zipBytes.clear();
    zipBytes.shrink_to_fit();

    // 外壳: stub + ZIP("e"=基础 exe DEFLATE, "z"=内层尾部 STORED)
    if (kInstallerStubSize < 64)
        return packErr(cliCtx, "错误: 安装包外壳缺失\n",
                       "ERROR: installer stub missing\n");
    SetupZipItem outer[2];
    outer[0].name = "e";
    outer[0].data = exe.data();
    outer[0].size = exe.size();
    outer[0].store = false;
    outer[1].name = "z";
    outer[1].data = tail.data();
    outer[1].size = tail.size();
    outer[1].store = true;
    std::vector<uint8_t> outerZip;
    if (exe.size() > 0xFFFFFFFFu || tail.size() > 0xFFFFFFFFu ||
        !setupZipWrite(outer, 2, outerZip))
        return packErr(cliCtx, "错误: 安装包外壳压缩失败\n",
                       "ERROR: installer outer zip failed\n");
    {
        size_t zipStart = 0;
        std::vector<SetupZipEnt> ents;
        const SetupZipEnt *ee = nullptr, *ez = nullptr;
        std::vector<uint8_t> gotE, gotZ;
        if (!setupZipLocate(outerZip.data(), outerZip.size(), &zipStart) || zipStart != 0 ||
            !setupZipList(outerZip.data(), outerZip.size(), zipStart, ents))
            return packErr(cliCtx, "错误: 安装包外壳回读失败\n",
                           "ERROR: installer outer zip read-back failed\n");
        for (const auto& ent : ents) {
            if (strcmp(ent.name, "e") == 0) ee = &ent;
            if (strcmp(ent.name, "z") == 0) ez = &ent;
        }
        if (!ee || !ez ||
            !setupZipExtract(outerZip.data(), outerZip.size(), *ee, gotE) ||
            !setupZipExtract(outerZip.data(), outerZip.size(), *ez, gotZ) ||
            gotE != exe || gotZ != tail)
            return packErr(cliCtx, "错误: 安装包外壳回读校验失败\n",
                           "ERROR: installer outer zip round-trip check failed\n");
    }
    std::vector<uint8_t> sfx;
    sfx.reserve(kInstallerStubSize + outerZip.size());
    sfx.insert(sfx.end(), kInstallerStubBytes, kInstallerStubBytes + kInstallerStubSize);
    sfx.insert(sfx.end(), outerZip.begin(), outerZip.end());
    outerZip.clear();
    outerZip.shrink_to_fit();
    exe.clear();
    exe.shrink_to_fit();
    tail.clear();
    tail.shrink_to_fit();

    auto writeAll = [&](const void* p, size_t n) -> bool {
        const uint8_t* q = (const uint8_t*)p;
        while (n > 0) {
            DWORD chunk = n > 0x40000000u ? 0x40000000u : (DWORD)n;
            DWORD wrote = 0;
            if (!WriteFile(hOut, q, chunk, &wrote, nullptr) || wrote != chunk)
                return false;
            q += wrote;
            n -= wrote;
        }
        return true;
    };
    bool wok = writeAll(sfx.data(), sfx.size());
    if (!wok) {
        DWORD err = GetLastError();
        CloseHandle(hOut);
        char eb[96];
        snprintf(eb, sizeof(eb), " (Win32 error %lu)", (unsigned long)err);
        return packErr(cliCtx, "错误: 写入目标文件失败: ",
                       "ERROR: write to target file failed: ") +
               targetPath + eb + "\n";
    }
    CloseHandle(hOut);
    if (progress) progress(1.0f);

    // 结果文案仅 CLI(--installer)输出; GUI 打包由设置页进度/结果 UI 呈现。
    // 管道模式(MSBuild 捕获自定义命令输出按 ACP 打回控制台)下
    // UTF-8 中文必乱码 → 真实控制台用翻译文案, 管道用英文。
    if (cliCtx) {
        char buf[512];
        if (cliIsRealConsole()) {
            snprintf(buf, sizeof(buf),
                     _("安装程序已生成: %s\n安装包 %llu 字节 (%zu 个文件, ZIP)\n"),
                     targetPath.c_str(), (unsigned long long)sfx.size(), items.size());
        } else {
            snprintf(buf, sizeof(buf),
                     "Installer generated: %s\nPackage %llu bytes (%zu files, zip)\n",
                     targetPath.c_str(), (unsigned long long)sfx.size(), items.size());
        }
        cliPrint("%s", buf);
    }
    return std::string();  // 成功
}

// (#2560) 提取内容比对 — 磁盘已存在且同大小的条目, 读盘 CRC 与包内容
// CRC 比对(同大小不同内容 = 旧包提取残留被"仅大小幂等"跳过 → 版本混杂,
// shaders 新旧混编 undeclared 根因之一)。lz 条目按解压后内容比对。
// 读不了/不匹配返回 false → 重写。
static bool extractedContentMatch(const State& s, const Entry& e,
                                  const fs::path& dst) {
    std::error_code ec;
    if (!fs::exists(dst, ec) || !fs::is_regular_file(dst, ec)) return false;
    std::vector<uint8_t> disk;
    {
        std::ifstream f(dst, std::ios::binary);
        if (!f) return false;
        f.seekg(0, std::ios::end);
        auto sz = f.tellg();
        if (sz <= 0 || sz > (std::streamoff)(1ull << 31)) return false;
        disk.resize((size_t)sz);
        f.seekg(0);
        f.read((char*)disk.data(), (std::streamsize)disk.size());
        if (!f.good() && !f.eof()) return false;
    }
    uint32_t diskCrc = crc32Calc(disk.data(), disk.size());
    if (e.offset > s.payload.size() ||
        e.size > s.payload.size() - (size_t)e.offset)
        return false;
    if (isLzEntryName(e.name)) {
        std::vector<uint8_t> out;
        if (!lzDecompressBlob(s.payload.data() + (size_t)e.offset,
                              (size_t)e.size, out))
            return false;
        return out.size() == disk.size() &&
               crc32Calc(out.data(), out.size()) == diskCrc;
    }
    if (e.size != disk.size()) return false;
    return crc32Calc(s.payload.data() + (size_t)e.offset, (size_t)e.size) ==
           diskCrc;
}

// ============================================================================
// 运行期钩子: 提取到临时目录
// ============================================================================
// 提取 dirPrefix/ 下的所有尾文件到 %TEMP%\fcc_self\, 返回该目录(UTF-8)。
// 幂等(大小+内容CRC双校验, 已提取跳过); 失败返回空串。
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
    // (#2560) 镜像清理 — 提取目录中不在本次包清单内的同前缀文件删除,
    // 清理后的空目录一并删除: 旧包提取残留(包内已废除的文件)每次运行
    // 仍在目录里=脏目录; 同名旧内容被幂等跳过=版本混杂。与 hookLuaDir
    // 的 lua 特化清理同构, 通用化到任意前缀(仅动 dirPrefix 子树)。
    if (!dirPrefix.empty()) {
        std::set<std::string> pkgFiles;   // 相对 dirPrefix 的磁盘名(小写, '/'分隔)
        for (const auto& e : s.entries) {
            if (e.name.size() <= prefix.size() ||
                e.name.compare(0, prefix.size(), prefix) != 0)
                continue;
            if (e.name.size() >= 4) {
                std::string ext = e.name.substr(e.name.size() - 4);
                for (auto& c : ext) c = (char)tolower((unsigned char)c);
                if (ext == ".fpk") continue;   // 不落临时目录
            }
            std::string dn = entryDiskName(e.name).substr(prefix.size());
            std::string key;
            for (auto& c : dn) {
                if (c == '\\') c = '/';
                key += (char)tolower((unsigned char)c);
            }
            pkgFiles.insert(std::move(key));
        }
        std::function<void(const fs::path&)> sweep = [&](const fs::path& d) {
            std::error_code ec2;
            for (fs::directory_iterator it(d, ec2), end;
                 it != end && !ec2; it.increment(ec2)) {
                if (it->is_directory(ec2)) {
                    sweep(it->path());
                    std::error_code ec3;
                    fs::directory_iterator chk(it->path(), ec3);
                    if (!ec3 && chk == fs::directory_iterator()) {
                        fs::remove(it->path(), ec3);
                        dbgPrint("[selfinst] 清理包外空提取目录: %s\n",
                                 fcc::pathToUtf8(it->path()).c_str());
                    }
                } else if (it->is_regular_file(ec2)) {
                    std::string rel =
                        fcc::pathToUtf8(fs::relative(it->path(), root, ec2));
                    std::string key;
                    for (auto& c : rel) {
                        if (c == '\\') c = '/';
                        key += (char)tolower((unsigned char)c);
                    }
                    if (!pkgFiles.count(key)) {
                        fs::remove(it->path(), ec2);
                        dbgPrint("[selfinst] 清理包外提取残留: %s\n", rel.c_str());
                    }
                }
            }
        };
        std::error_code mkEc;
        fs::path sub = root / fcc::utf8ToPath(dirPrefix);
        if (fs::exists(sub, mkEc)) sweep(sub);
    }
    for (const auto& e : s.entries) {
        if (!dirPrefix.empty() &&
            (e.name.size() <= prefix.size() ||
             e.name.compare(0, prefix.size(), prefix) != 0))
            continue;
        // *.fpk 由 fpk 从 payload 零拷贝读取, 不落到临时目录
        if (e.name.size() >= 4) {
            std::string ext = e.name.substr(e.name.size() - 4);
            for (auto& c : ext) c = (char)tolower((unsigned char)c);
            if (ext == ".fpk") continue;
        }
        bool lz = isLzEntryName(e.name);
        fs::path dst = root / fcc::utf8ToPath(entryDiskName(e.name));
        if (fs::exists(dst, ec) &&
            (uint64_t)fs::file_size(dst, ec) == entryDiskSize(s, e) &&
            extractedContentMatch(s, e, dst))
            continue;  // 已提取(大小+内容CRC一致)
        fs::create_directories(dst.parent_path(), ec);
        std::ofstream f(dst, std::ios::binary | std::ios::trunc);
        if (!f) continue;
        if (lz) {
            std::vector<uint8_t> out;
            if (!lzDecompressBlob(s.payload.data() + e.offset,
                                  (size_t)e.size, out))
                continue;
            f.write((const char*)out.data(), (std::streamsize)out.size());
        } else {
            f.write((const char*)s.payload.data() + e.offset,
                    (std::streamsize)e.size);
        }
        any = true;
    }
    (void)any;
    return fcc::pathToUtf8(root);
}

std::string hookPluginsDir() { return extractToTemp("plugins"); }
std::string hookShaderRoot() {
    // shaders 已打进 fpk/res.fpk (virt=res/shaders); 仅旧包尾部仍有
    // shaders/** 时才提取到临时目录, 避免空目录挡住 vfs 回退。
    bool any = false;
    for (const auto& e : files()) {
        if (e.name.size() >= 8 && e.name.compare(0, 8, "shaders/") == 0) {
            any = true;
            break;
        }
    }
    if (!any) return "";
    std::string root = extractToTemp("shaders");
    if (root.empty()) return "";
    return root + "/shaders";
}
std::string hookLuaDir() {
    std::string root = extractToTemp("lua");
    if (root.empty()) return "";
    // (#2552) 提取目录=包镜像清单同步: extractToTemp只覆盖同名不删旧,
    // 包内已废除的lua脚本(旧版提取残留, 如particle-papers.lua)每次运行
    // 仍被lua插件全量加载(watchdog周期热重载失败重试+拖入后台shader
    // 编译, 弱机骚扰)。删除目录内不在本次包lua/清单中的.lua。
    {
        std::error_code ec;
        fs::path dir = fcc::utf8ToPath(root + "/lua");
        std::set<std::string> pkgLua;
        for (const auto& e : files()) {
            if (e.name.size() > 4 && e.name.compare(0, 4, "lua/") == 0 &&
                e.name.size() >= 8 &&
                _stricmp(e.name.c_str() + e.name.size() - 4, ".lua") == 0)
                pkgLua.insert(fcc::pathToUtf8(
                    fcc::utf8ToPath(entryDiskName(e.name)).filename()));
        }
        for (auto& entry : fs::directory_iterator(dir, ec)) {
            if (ec || !entry.is_regular_file(ec)) continue;
            std::string ext = fcc::pathToUtf8(entry.path().extension());
            if (ext.size() != 4 || _stricmp(ext.c_str(), ".lua") != 0)
                continue;
            std::string fn = fcc::pathToUtf8(entry.path().filename());
            if (!pkgLua.count(fn)) {
                fs::remove(entry.path(), ec);
                dbgPrint("[selfinst] 清理废除lua残留: %s\n", fn.c_str());
            }
        }
    }
    return root + "/lua";
}

std::string importAssetsRoot() {
    if (!isInstallerMode()) return "";
    // 尾部有 res/import/** 条目才提取(幂等); 返回解析根(%TEMP%\fcc_self)
    bool any = false;
    for (const auto& e : files()) {
        if (e.name.size() > 11 &&
            e.name.compare(0, 11, "res/import/") == 0) {
            any = true;
            break;
        }
    }
    if (!any) return "";
    return extractToTemp("res");
}

static bool cacheLooksWarm(const fs::path& p) {
    std::error_code ec;
    return fs::exists(p / "shader_lkg", ec) ||
           fs::exists(p / "particle_atlas.cache", ec) ||
           fs::exists(p / "shader_cache", ec);
}

std::string hookCacheDir() {
    if (!isInstallerMode()) return "";
    bool any = false;
    for (const auto& e : files()) {
        if (e.name.size() >= 7 && e.name.compare(0, 7, ".cache/") == 0) {
            any = true;
            break;
        }
    }
    if (any) {
        std::string root = extractToTemp(".cache");
        if (!root.empty()) {
            fs::path p = fcc::utf8ToPath(root + "/.cache");
            if (cacheLooksWarm(p)) return fcc::pathToUtf8(p);
        }
    }
    wchar_t appdata[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", appdata, MAX_PATH);
    if (n && n < MAX_PATH) {
        fs::path p = fs::path(appdata) / L"FanSeeSee" / L".cache";
        if (cacheLooksWarm(p)) return fcc::pathToUtf8(p);
    }
    return "";
}

static bool selfHasInstallerTrailer() {
    wchar_t wpath[MAX_PATH * 4];
    DWORD n = GetModuleFileNameW(nullptr, wpath, MAX_PATH * 4);
    if (n == 0 || n >= MAX_PATH * 4) return false;
    HANDLE h = CreateFileW(wpath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < (LONGLONG)kTrailerSize) {
        CloseHandle(h);
        return false;
    }
    LARGE_INTEGER off;
    off.QuadPart = sz.QuadPart - (LONGLONG)kTrailerSize;
    if (!SetFilePointerEx(h, off, nullptr, FILE_BEGIN)) {
        CloseHandle(h);
        return false;
    }
    uint8_t tr[kTrailerSize];
    DWORD rd = 0;
    BOOL ok = ReadFile(h, tr, kTrailerSize, &rd, nullptr);
    CloseHandle(h);
    return ok && rd == kTrailerSize && memcmp(tr, kMagic, 8) == 0;
}

bool hasInstallerTrailerLight() { return selfHasInstallerTrailer(); }

std::string installerTempRoot() {
    wchar_t wt[MAX_PATH];
    DWORD n = GetTempPathW(MAX_PATH, wt);
    if (n == 0 || n >= MAX_PATH) return "";
    std::error_code ec;
    fs::path root = fs::path(wt) / L"fcc_installer";
    fs::create_directories(root, ec);
    return fcc::pathToUtf8(root);
}

bool relaunchGuiAsFccExe(int argc, char** argv, int* childExit) {
    if (childExit) *childExit = 1;
    for (int i = 1; i < argc; i++) {
        const char* a = argv[i];
        if (!a) continue;
        if (_stricmp(a, "/S") == 0 || _stricmp(a, "-S") == 0) return false;
        if (!strcmp(a, "--installer") || !strcmp(a, "--gen-shader-cache") ||
            !strcmp(a, "--gen-gl-shader-cache") || !strcmp(a, "--shader_cache") ||
            !strcmp(a, "--screenshot") || !strcmp(a, "--update-download") ||
            !strncmp(a, "--convert", 9))
            return false;
    }
    wchar_t wself[MAX_PATH * 4];
    DWORD n = GetModuleFileNameW(nullptr, wself, MAX_PATH * 4);
    if (n == 0 || n >= MAX_PATH * 4) return false;
    const wchar_t* base = wself;
    for (const wchar_t* p = wself; *p; p++)
        if (*p == L'\\' || *p == L'/') base = p + 1;
    if (_wcsicmp(base, appname::kMainExeW) == 0) return false;
    if (!selfHasInstallerTrailer()) return false;

    wchar_t wtmp[MAX_PATH];
    DWORD tn = GetTempPathW(MAX_PATH, wtmp);
    if (tn == 0 || tn >= MAX_PATH) return false;
    fs::path dstDir = fs::path(wtmp) / L"fcc_setup_run";
    // (#3494) 临时副本沿用主程序产物名 FanSeeSee.exe(避免 fcc.exe 映像名触发 AppHelp)
    fs::path dst = dstDir / appname::kMainExeW;
    std::error_code ec;
    fs::create_directories(dstDir, ec);
    uint64_t srcSz = 0;
    {
        HANDLE h = CreateFileW(wself, GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER sz;
        BOOL ok = GetFileSizeEx(h, &sz);
        CloseHandle(h);
        if (!ok) return false;
        srcSz = (uint64_t)sz.QuadPart;
    }
    bool reuse = false;
    if (fs::exists(dst, ec)) {
        std::error_code tec1, tec2;
        uint64_t dstSz = (uint64_t)fs::file_size(dst, ec);
        auto dstT = fs::last_write_time(dst, tec1);
        auto srcT = fs::last_write_time(fs::path(wself), tec2);
        if (!ec && !tec1 && !tec2 && dstSz == srcSz && dstT >= srcT) reuse = true;
        else fs::remove(dst, ec);
    }
    if (!reuse) {
        if (!CreateHardLinkW(dst.c_str(), wself, nullptr) &&
            !CopyFileW(wself, dst.c_str(), FALSE))
            return false;
    }

    // #2523: 剥离 AppX(MSIX)/COM 激活注入的 "-ServerName:..." 宿主参数,
    // 与 installer_stub.cpp 的 stripActivationToken 对称(重命名 relaunch 场景)。
    std::wstring cmdBuf;
    {
        std::wstring raw = GetCommandLineW();
        size_t i = 0;
        const size_t n = raw.size();
        while (i < n) {
            bool quoted = false;
            std::wstring tok;
            while (i < n && (quoted || (raw[i] != L' ' && raw[i] != L'\t'))) {
                if (raw[i] == L'"') quoted = !quoted;
                tok += raw[i++];
            }
            while (i < n && (raw[i] == L' ' || raw[i] == L'\t')) ++i;
            const bool inject = tok.size() >= 12 &&
                                _wcsnicmp(tok.c_str(), L"-ServerName:", 12) == 0;
            if (!inject) {
                if (!cmdBuf.empty()) cmdBuf += L' ';
                cmdBuf += tok;
            }
        }
    }
    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    std::wstring dstW = dst.wstring();
    if (!CreateProcessW(dstW.c_str(), cmdBuf.data(), nullptr, nullptr, TRUE, 0,
                        nullptr, nullptr, &si, &pi))
        return false;
    CloseHandle(pi.hThread);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    if (childExit) *childExit = (int)code;
    return true;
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

// (#2573) 清理GPU驱动per-app缓存 — NV驱动设备创建时按映像名加载/校验per-app
// 分区, 多年积累=启动+1.4s(改名实验铁证: 同一探针名=fcc.exe恒~1540ms,
// 名=probe2.exe恒178ms); AMD DxCache机制同类(存在才清, 不存在跳过)。
// (#2573 r3 收窄) 原实现递归全删目录文件 — 实测灾难性副作用: NV DXCache/
// GLCache 同目录混存驱动 shader/PSO 编译缓存(16MB级容器, 安装时 gen 预
// 编译"装时编好"的全部成果+运行期逐场景积累): 全删=每次安装 gen 冷编译
// 卡几十秒(风主实测"安装程序启动卡死")+ 安装后 fcc 首跑全量重编卡几十
// 秒。收窄为与运行期启动清扫(dx11_context r2)同款精准策略: 只删
// "≤256KB 且内容含映像名(本进程 basename 或 fcc.exe, 小写 ANSI 不区分
// 大小写)"的 per-app 小条目; 大容器(shader 缓存)恒保留。只删文件,
// 不动目录本身(整目录被驱动持有—实测rename被拒)。返回删除文件数。
static int cleanGpuDriverCacheOneDir(const std::wstring& dir,
                                     const char* names[], int nameCnt) {
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) return 0;
    // 映像名 → 小写 ANSI 串
    static thread_local char s_names[4][MAX_PATH];
    static thread_local int s_lens[4];
    if (nameCnt > 4) nameCnt = 4;
    for (int i = 0; i < nameCnt; ++i) {
        s_lens[i] = 0;
        for (const char* p = names[i]; *p && s_lens[i] < MAX_PATH - 1; ++p)
            s_names[i][s_lens[i]++] = (char)tolower((unsigned char)*p);
    }
    int del = 0, skip = 0;
    static const unsigned long long kMaxSmall = 256ull * 1024ull;
    std::filesystem::recursive_directory_iterator it(
        dir, std::filesystem::directory_options::skip_permission_denied, ec), end;
    if (ec) return 0;
    for (; it != end; it.increment(ec)) {
        if (ec) break;
        std::error_code ec2;
        if (!it->is_regular_file(ec2) || ec2) continue;  // 只删文件, 目录保留
        // 大文件(shader 编译缓存容器)恒保留
        auto sz = it->file_size(ec2);
        if (ec2 || sz > kMaxSmall) continue;
        std::wstring wp = it->path().native();
        // 内容须含任一目标映像名(per-app blob)
        HANDLE fh = CreateFileW(wp.c_str(), GENERIC_READ, FILE_SHARE_READ,
                                nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
        if (fh == INVALID_HANDLE_VALUE) { ++skip; continue; }
        char buf[256 * 1024];
        DWORD got = 0;
        BOOL rd = ReadFile(fh, buf, sizeof(buf), &got, nullptr);
        CloseHandle(fh);
        bool hit = false;
        if (rd && got > 0) {
            for (int ni = 0; ni < nameCnt && !hit; ++ni) {
                const int L = s_lens[ni];
                if (L < 2 || (DWORD)L > got) continue;
                for (DWORD i = 0; i + L <= got && !hit; ++i) {
                    hit = true;
                    for (int k = 0; k < L; ++k)
                        if (tolower((unsigned char)buf[i + k]) !=
                            s_names[ni][k]) { hit = false; break; }
                }
            }
        }
        if (!hit) continue;
        DWORD attr = GetFileAttributesW(wp.c_str());
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_READONLY))
            SetFileAttributesW(wp.c_str(), attr & ~FILE_ATTRIBUTE_READONLY);
        if (!DeleteFileW(wp.c_str())) ++skip;  // 在用(驱动/他程序) → 跳过
        else ++del;
    }
    dbgPrint("[inst] 清理驱动缓存 %s: deleted=%d skipped=%d\n",
             std::filesystem::path(dir).u8string().c_str(), del, skip);
    return del;
}

int cleanGpuDriverCache() {
    wchar_t base[MAX_PATH] = {};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return 0;
    std::filesystem::path root(std::wstring(base, n));
    // 目标映像名: 本进程 basename(安装包任意名) + 安装目标 FanSeeSee.exe + 旧名 fcc.exe
    // (#3494: 旧版主程序以 fcc.exe 名义持有的驱动缓存条目, 覆盖安装时一并清理;
    // 新代理 fcc.exe 不用 D3D, 清其名下条目无副作用)
    char selfName[MAX_PATH] = {};
    {
        wchar_t modw[MAX_PATH] = {};
        if (GetModuleFileNameW(nullptr, modw, MAX_PATH)) {
            const wchar_t* bn = wcsrchr(modw, L'\\');
            bn = bn ? bn + 1 : modw;
            int m = WideCharToMultiByte(CP_ACP, 0, bn, -1, selfName,
                                        MAX_PATH, nullptr, nullptr);
            (void)m;
        }
    }
    std::vector<const char*> names;
    names.push_back(appname::kMainExeA);
    names.push_back(appname::kLegacyMainExeA);
    if (selfName[0] && _stricmp(selfName, appname::kMainExeA) != 0 &&
        _stricmp(selfName, appname::kLegacyMainExeA) != 0)
        names.push_back(selfName);
    const int nameCnt = (int)names.size();
    const std::filesystem::path targets[] = {root / L"NVIDIA\\DXCache",
                                             root / L"NVIDIA\\GLCache",
                                             root / L"AMD\\DxCache"};
    int totalDel = 0;
    for (const std::filesystem::path& dir : targets)
        totalDel += cleanGpuDriverCacheOneDir(dir.native(), names.data(), nameCnt);
    dbgPrint("[inst] GPU驱动缓存清理完成(per-app精准): deleted=%d\n", totalDel);
    return totalDel;
}

// (#2573风主令) 自锁根修 — 清理前先关设备: 本进程D3D设备在世时驱动以
// 本进程映像名持有DXCache条目映射, 直接DeleteFile必失败(17:52实测: 清理
// 删掉734个文件却跳过了fcc.exe名下自有条目=提速无效)。dx11Shutdown释放
// 设备→驱动解除映射→自有条目可删。仅出口路径调用(渲染后端随后销毁无碍)。
void cleanGpuDriverCacheAfterDeviceRelease() {
    dbgPrint("[inst] 清理前释放D3D设备(解除本映像名缓存条目映射)...\n");
    dx11Shutdown();
    cleanGpuDriverCache();
}

// 退出时清理意愿 — 完成页勾选框每帧刷新; flush由主循环退出分支消费
static std::atomic<bool> s_gpuCacheCleanWish{false};
void setGpuCacheCleanWish(bool on) {
    s_gpuCacheCleanWish.store(on, std::memory_order_relaxed);
}
void flushGpuCacheCleanOnExit() {
    if (!s_gpuCacheCleanWish.exchange(false, std::memory_order_relaxed))
        return;
    cleanGpuDriverCacheAfterDeviceRelease();
}

// ============================================================================
// 安装 GUI — 见 self_installer_gui.inc (同一命名空间, 尾部 include;
// 其所需头文件已在文件顶部命名空间外包含)
// ============================================================================

#include "self_installer_gui.inc"

}  // namespace selfinst

#endif  // _WIN32

