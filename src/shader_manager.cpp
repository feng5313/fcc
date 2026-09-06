// ============================================================================
// shader_manager — 实现 (#1632)
// ============================================================================
#include "shader_manager.h"
#include "log.h"
#include "self_installer.h"  // #1637: 安装程序版 shader 根目录钩子

#include <cstdio>
#include <cstring>
#include <cstdint>
#include <string>
#include <vector>
#include <map>
#include <mutex>
#include <atomic>
#include <algorithm>
#ifdef _WIN32
#include <sys/stat.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#include <cstdio>
#endif

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace shaderMgr {

namespace {

struct ShaderEntry {
    std::string relPath;      // 规范化 (正斜杠)
    std::string fsPath;       // 实际文件系统路径 (正斜杠)
    std::string group;        // 逻辑组名
    std::string content;      // 缓存内容 (NUL 结尾由 c_str 保证)
    uint64_t mtime = 0;       // 上次 stat 的 mtime (100ns)
    int64_t size = -1;        // 上次 stat 的 size
    bool loaded = false;      // 是否已成功读盘
    bool dirty = false;       // poll 检测到变化待重建
};

struct GroupEntry {
    std::string name;
    RebuildFn fn = nullptr;
    void* userdata = nullptr;
};

std::mutex g_mutex;
std::map<std::string, ShaderEntry> g_entries;   // key = relPath (规范化)
std::map<std::string, GroupEntry> g_groups;     // key = 组名
std::string g_root;                             // shader 根目录 (正斜杠)
bool g_inited = false;
std::atomic<unsigned> g_version{0};
int g_reloadCount = 0;
double g_lastPollTime = 0.0;

// ---------------------------------------------------------------- 路径定位
static bool dirExists(const std::string& utf8Dir) {
#ifdef _WIN32
    int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8Dir.c_str(), -1, nullptr, 0);
    if (wlen <= 0) return false;
    std::wstring w(wlen, 0);
    MultiByteToWideChar(CP_UTF8, 0, utf8Dir.c_str(), -1, w.data(), wlen);
    DWORD a = GetFileAttributesW(w.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
#else
    return access(utf8Dir.c_str(), 0) == 0;
#endif
}

static std::string exeDirUtf8() {
#ifdef _WIN32
    wchar_t wexe[MAX_PATH * 2];
    DWORD n = GetModuleFileNameW(nullptr, wexe, MAX_PATH * 2);
    if (n == 0 || n >= MAX_PATH * 2) return std::string();
    std::wstring ws(wexe);
    size_t pos = ws.find_last_of(L'\\');
    if (pos == std::wstring::npos) return std::string();
    std::wstring dir = ws.substr(0, pos);
    int len = WideCharToMultiByte(CP_UTF8, 0, dir.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (len <= 0) return std::string();
    std::string out(len - 1, 0);
    WideCharToMultiByte(CP_UTF8, 0, dir.c_str(), -1, out.data(), len, nullptr, nullptr);
    return out;
#else
    return std::string();
#endif
}

static void normalizeSlashes(std::string& s) {
    for (auto& c : s)
        if (c == '\\') c = '/';
}

// 定位 shader 根目录。优先级: #1637 安装程序版尾部提取目录 →
// exe\shaders (安装/POST_BUILD) → exe\..\..\res\shaders (dev) → res\shaders (cwd)
static std::string locateRoot() {
    // #1637: 安装程序版 — 从 exe 尾部文件表提取 shaders/** 到临时目录
    {
        std::string hooked = selfinst::hookShaderRoot();
        if (!hooked.empty() && dirExists(hooked)) return hooked;
    }
    std::string exe = exeDirUtf8();
    if (!exe.empty()) {
        normalizeSlashes(exe);
        // #1778(风主"exe直接识别项目res, 复制个屁"): 开发树项目res**优先**
        // — 旧 exe/shaders 优先=改项目res不生效需手动复制到build; 现项目
        // res(若有)直接生效+热重载; 安装版无项目res回退exe/shaders不受影响
        size_t p1 = exe.find_last_of('/');
        if (p1 != std::string::npos) {
            std::string buildCfg = exe.substr(0, p1);          // .../build/Release
            size_t p2 = buildCfg.find_last_of('/');
            if (p2 != std::string::npos) {
                std::string buildDir = buildCfg.substr(0, p2); // .../build
                size_t p3 = buildDir.find_last_of('/');
                if (p3 != std::string::npos) {
                    std::string rootDir = buildDir.substr(0, p3);
                    std::string c2 = rootDir + "/res/shaders";
                    if (dirExists(c2)) return c2;
                }
                // 也支持 <root>\build\fcc.exe 布局
                std::string c2b = buildDir + "/../res/shaders";
                if (dirExists(c2b)) return c2b;
            }
        }
        std::string c1 = exe + "/shaders";
        if (dirExists(c1)) return c1;
    }
    if (dirExists("res/shaders")) return "res/shaders";
    return std::string();
}

// ---------------------------------------------------------------- stat/read
static bool statFile(const std::string& utf8Path, uint64_t& mtime, int64_t& size) {
#ifdef _WIN32
    int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8Path.c_str(), -1, nullptr, 0);
    if (wlen <= 0) return false;
    std::wstring w(wlen, 0);
    MultiByteToWideChar(CP_UTF8, 0, utf8Path.c_str(), -1, w.data(), wlen);
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!GetFileAttributesExW(w.c_str(), GetFileExInfoStandard, &fa)) return false;
    if (fa.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return false;
    ULARGE_INTEGER ul;
    ul.HighPart = fa.ftLastWriteTime.dwHighDateTime;
    ul.LowPart = fa.ftLastWriteTime.dwLowDateTime;
    mtime = ul.QuadPart;
    size = ((int64_t)fa.nFileSizeHigh << 32) | (int64_t)fa.nFileSizeLow;
    return true;
#else
    struct stat st;
    if (stat(utf8Path.c_str(), &st) != 0) return false;
    mtime = (uint64_t)st.st_mtime * 10000000ULL;
    size = st.st_size;
    return true;
#endif
}

static bool readFileUtf8(const std::string& utf8Path, std::string& out) {
#ifdef _WIN32
    int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8Path.c_str(), -1, nullptr, 0);
    if (wlen <= 0) return false;
    std::wstring w(wlen, 0);
    MultiByteToWideChar(CP_UTF8, 0, utf8Path.c_str(), -1, w.data(), wlen);
    HANDLE h = CreateFileW(w.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    out.clear();
    char buf[65536];
    DWORD rd = 0;
    while (ReadFile(h, buf, sizeof(buf), &rd, nullptr) && rd > 0)
        out.append(buf, rd);
    CloseHandle(h);
    return true;
#else
    FILE* fp = fopen(utf8Path.c_str(), "rb");
    if (!fp) return false;
    out.clear();
    char buf[65536];
    size_t rd;
    while ((rd = fread(buf, 1, sizeof(buf), fp)) > 0) out.append(buf, rd);
    fclose(fp);
    return true;
#endif
}

static double nowSec() {
#ifdef _WIN32
    static LARGE_INTEGER freq = {};
    LARGE_INTEGER c;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)freq.QuadPart;
#else
    return 0.0;
#endif
}

// init 的加锁版本 (调用方已持有 g_mutex)
static void initLocked() {
    if (g_inited) return;
    g_inited = true;
    g_root = locateRoot();
    dbgPrint("[shaderMgr] root=%s\n", g_root.empty() ? "<NOT FOUND>" : g_root.c_str());
}

} // namespace

// ---------------------------------------------------------------- public

void init() {
    std::lock_guard<std::mutex> lk(g_mutex);
    initLocked();
}

const char* getSource(const char* relPath, const char* group) {
    if (!relPath || !*relPath || !group || !*group) return nullptr;
    std::lock_guard<std::mutex> lk(g_mutex);
    initLocked();
    if (g_root.empty()) {
        dbgPrint("[shaderMgr] ERROR shader root not found for %s\n", relPath);
        return nullptr;
    }
    std::string key(relPath);
    normalizeSlashes(key);
    auto it = g_entries.find(key);
    if (it == g_entries.end()) {
        ShaderEntry e;
        e.relPath = key;
        e.fsPath = g_root + "/" + key;
        e.group = group;
        it = g_entries.emplace(key, std::move(e)).first;
    }
    ShaderEntry& e = it->second;
    if (!e.loaded) {
        std::string content;
        uint64_t mt;
        int64_t sz;
        if (!statFile(e.fsPath, mt, sz) || !readFileUtf8(e.fsPath, content)) {
            dbgPrint("[shaderMgr] ERROR cannot read %s (group=%s)\n",
                     e.fsPath.c_str(), group);
            return nullptr;
        }
        e.content = std::move(content);
        e.mtime = mt;
        e.size = sz;
        e.loaded = true;
    }
    return e.content.c_str();
}

void registerGroup(const char* name, RebuildFn fn, void* userdata) {
    if (!name || !fn) return;
    std::lock_guard<std::mutex> lk(g_mutex);
    GroupEntry g;
    g.name = name;
    g.fn = fn;
    g.userdata = userdata;
    g_groups[name] = g;
}

void pollHotReload() {
    // 节流: 500ms 检测一次
    double now = nowSec();
    if (now - g_lastPollTime < 0.5) return;
    g_lastPollTime = now;

    std::vector<GroupEntry> toRebuild;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        bool anyDirty = false;
        for (auto& kv : g_entries) {
            ShaderEntry& e = kv.second;
            uint64_t mt;
            int64_t sz;
            if (!statFile(e.fsPath, mt, sz)) continue;   // 暂时不可读: 不处理
            if (mt != e.mtime || sz != e.size) {
                std::string content;
                if (!readFileUtf8(e.fsPath, content)) continue;
                if (content != e.content) {
                    e.content = std::move(content);
                    e.mtime = mt;
                    e.size = sz;
                    e.dirty = true;
                    anyDirty = true;
                    dbgPrint("[shaderMgr] RELOAD %s (group=%s)\n",
                             e.relPath.c_str(), e.group.c_str());
                } else {
                    // touch-only (内容未变, 如仅保存时间戳变化)
                    e.mtime = mt;
                    e.size = sz;
                }
            }
        }
        if (!anyDirty) return;
        // 收集 dirty 文件涉及的组 (去重)
        for (auto& kv : g_entries) {
            if (!kv.second.dirty) continue;
            kv.second.dirty = false;
            auto git = g_groups.find(kv.second.group);
            if (git != g_groups.end()) {
                bool dup = false;
                for (auto& t : toRebuild)
                    if (t.name == git->second.name) { dup = true; break; }
                if (!dup) toRebuild.push_back(git->second);
            }
        }
        if (toRebuild.empty()) return;
        g_version.fetch_add(1);
        g_reloadCount++;
    }
    // 互斥锁外回调 (rebuild 内部会重新 getSource)
    for (auto& g : toRebuild) {
        dbgPrint("[shaderMgr] rebuild group '%s'\n", g.name.c_str());
        g.fn(g.userdata);
    }
}

unsigned version() { return g_version.load(); }
int reloadCount() { return g_reloadCount; }

} // namespace shaderMgr
