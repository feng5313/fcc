// fpk.cpp — 非压缩 ZIP 资源包: 扫描/映射/读取/.cache 持久化
#include "crt_safe.h"
#include "fpk.h"
#include "log.h"
#include "str_convert.h"
#include "zip_reader.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "self_installer.h"
#endif

namespace fpk {
namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

std::mutex g_mu;
std::mutex g_scanMu;
std::condition_variable g_cv;
std::atomic<bool> g_ready{false};
std::atomic<bool> g_inited{false};
std::atomic<bool> g_mapChanged{false};
std::atomic<bool> g_stop{false};
std::thread g_scanThr;

struct Ent {
    std::string virt;
    std::string packRel;
    std::string inner;
    uint64_t dataOff = 0;
    uint32_t size = 0;
    uint32_t csz = 0;
    int64_t mtime = 0;
    uint16_t method = 0;
    bool fromTail = false;  // 安装版 exe 尾部 payload, 不在磁盘
};

struct PackMeta {
    std::string rel;
    uint64_t fileMtime = 0;
    int64_t fileSize = 0;
    bool fromTail = false;
    std::vector<Ent> files;
};

std::string g_exeDir;
std::string g_resDir;  // 开发树项目 res/, 安装版空
std::vector<PackMeta> g_packs;
std::unordered_map<std::string, Ent> g_map;  // key=lower(virt)
unsigned g_gen = 0;
uint64_t g_fp = 0;
// 本地扩展目录附加包扫描根(#9320, 绝对路径 '/'): 顶层 *.fpk 挂载为
// packRel=绝对路径的包(virt=绝对路径域, 见 collectExtraPackFiles)
std::vector<std::string> g_extraDirs;
std::mutex g_extraMx;
// setExtraPackDirs是否已发布(启动期settingsInit先于fpk首扫不可保证):
// 未发布时首扫无本地目录源, 会把loadCache预挂载的本地包整包丢弃。
std::atomic<bool> g_extraPublished{false};
// loadCache结果诊断(doScan首扫打印一次 — init期打印早于--debug开关启用)
std::string g_cacheDiag;

void normSlash(std::string& s) {
    for (char& c : s)
        if (c == '\\') c = '/';
}

std::string toLower(std::string s) {
    for (char& c : s) {
        unsigned char u = (unsigned char)c;
        if (u >= 'A' && u <= 'Z') c = (char)(u + 32);
    }
    return s;
}

std::string joinPath(const std::string& a, const std::string& b) {
    if (a.empty()) return b;
    if (b.empty()) return a;
    if (a.back() == '/') return a + b;
    return a + "/" + b;
}

bool hasDotDot(const std::string& p) {
    size_t i = 0;
    while (i < p.size()) {
        size_t s = p.find('/', i);
        std::string part = p.substr(i, s == std::string::npos ? std::string::npos : s - i);
        if (part == "..") return true;
        if (s == std::string::npos) break;
        i = s + 1;
    }
    return false;
}

// 绝对路径判定(盘符或根斜杠; 与 toVirtKey/exeJoin 同一套判据)
bool isAbsPathStr(const std::string& p) {
    if (p.size() >= 2 && p[1] == ':') return true;
    return !p.empty() && p[0] == '/';
}

std::string exeDirUtf8() {
#ifdef _WIN32
    wchar_t wexe[MAX_PATH * 4];
    DWORD n = GetModuleFileNameW(nullptr, wexe, MAX_PATH * 4);
    if (n == 0 || n >= MAX_PATH * 4) return ".";
    std::wstring ws(wexe, n);
    size_t pos = ws.find_last_of(L"\\/");
    if (pos == std::wstring::npos) return ".";
    return fcc::wideToUtf8(ws.substr(0, pos));
#else
    return ".";
#endif
}

std::string cacheFile() {
    return joinPath(g_exeDir, ".cache/fpk_index.json");
}

bool ensureDir(const std::string& utf8Dir) {
#ifdef _WIN32
    std::wstring w = fcc::utf8ToWide(utf8Dir);
    if (CreateDirectoryW(w.c_str(), nullptr)) return true;
    return GetLastError() == ERROR_ALREADY_EXISTS;
#else
    return true;
#endif
}

#ifdef _WIN32
FILE* openUtf8(const std::string& path, const wchar_t* mode) {
    std::wstring w = fcc::utf8ToWide(path);
    return fcc::wfopen(w.c_str(), mode);
}
#else
FILE* openUtf8(const std::string& path, const char* mode) {
    return fcc::fileOpen(path.c_str(), mode);
}
#endif

bool readDisk(const std::string& path, std::vector<uint8_t>& out) {
#ifdef _WIN32
    FILE* f = openUtf8(path, L"rb");
#else
    FILE* f = openUtf8(path, "rb");
#endif
    if (!f) return false;
#ifdef _WIN32
    _fseeki64(f, 0, SEEK_END);
    int64_t sz = _ftelli64(f);
    _fseeki64(f, 0, SEEK_SET);
#else
    fseek(f, 0, SEEK_END);
    int64_t sz = ftell(f);
    fseek(f, 0, SEEK_SET);
#endif
    if (sz < 0) {
        fclose(f);
        return false;
    }
    out.resize((size_t)sz);
    size_t rd = sz ? fread(out.data(), 1, (size_t)sz, f) : 0;
    fclose(f);
    if (rd != (size_t)sz) {
        out.clear();
        return false;
    }
    return true;
}

bool diskExists(const std::string& path, bool wantDir) {
#ifdef _WIN32
    std::wstring w = fcc::utf8ToWide(path);
    DWORD a = GetFileAttributesW(w.c_str());
    if (a == INVALID_FILE_ATTRIBUTES) return false;
    bool isDir = (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
    return wantDir ? isDir : !isDir;
#else
    std::error_code ec;
    fs::path p = path;
    if (wantDir) return fs::is_directory(p, ec);
    return fs::is_regular_file(p, ec);
#endif
}

bool diskStat(const std::string& path, int64_t& mtimeUnix, int64_t& size) {
#ifdef _WIN32
    std::wstring w = fcc::utf8ToWide(path);
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!GetFileAttributesExW(w.c_str(), GetFileExInfoStandard, &fa)) return false;
    if (fa.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return false;
    ULARGE_INTEGER ft;
    ft.HighPart = fa.ftLastWriteTime.dwHighDateTime;
    ft.LowPart = fa.ftLastWriteTime.dwLowDateTime;
    mtimeUnix = (int64_t)(ft.QuadPart / 10000000ULL) - 11644473600LL;
    size = ((int64_t)fa.nFileSizeHigh << 32) | (int64_t)fa.nFileSizeLow;
    return true;
#else
    struct stat st;
    if (stat(path.c_str(), &st) != 0) return false;
    mtimeUnix = (int64_t)st.st_mtime;
    size = (int64_t)st.st_size;
    return true;
#endif
}

#ifdef _WIN32
bool diskFileSig(const std::string& path, uint64_t& ft, int64_t& size) {
    std::wstring w = fcc::utf8ToWide(path);
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!GetFileAttributesExW(w.c_str(), GetFileExInfoStandard, &fa)) return false;
    ULARGE_INTEGER u;
    u.HighPart = fa.ftLastWriteTime.dwHighDateTime;
    u.LowPart = fa.ftLastWriteTime.dwLowDateTime;
    ft = u.QuadPart;
    size = ((int64_t)fa.nFileSizeHigh << 32) | (int64_t)fa.nFileSizeLow;
    return true;
}
#endif

int64_t dosToUnix(uint16_t time, uint16_t date) {
#ifdef _WIN32
    SYSTEMTIME st{};
    st.wYear = (WORD)(((date >> 9) & 0x7F) + 1980);
    st.wMonth = (WORD)((date >> 5) & 0xF);
    st.wDay = (WORD)(date & 0x1F);
    st.wHour = (WORD)((time >> 11) & 0x1F);
    st.wMinute = (WORD)((time >> 5) & 0x3F);
    st.wSecond = (WORD)((time & 0x1F) * 2);
    FILETIME ft;
    if (!SystemTimeToFileTime(&st, &ft)) return 0;
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return (int64_t)(u.QuadPart / 10000000ULL) - 11644473600LL;
#else
    (void)time;
    (void)date;
    return 0;
#endif
}

int64_t extraUnixMtime(const uint8_t* extra, size_t extraLen, int64_t fallback) {
    size_t i = 0;
    while (i + 4 <= extraLen) {
        uint16_t id = (uint16_t)(extra[i] | (extra[i + 1] << 8));
        uint16_t sz = (uint16_t)(extra[i + 2] | (extra[i + 3] << 8));
        i += 4;
        if (i + sz > extraLen) break;
        if (id == 0x5455 && sz >= 5 && (extra[i] & 1)) {
            uint32_t mt = extra[i + 1] | ((uint32_t)extra[i + 2] << 8) |
                          ((uint32_t)extra[i + 3] << 16) | ((uint32_t)extra[i + 4] << 24);
            return (int64_t)(int32_t)mt;
        }
        i += sz;
    }
    return fallback;
}

uint16_t ru16(const uint8_t* p) {
    return (uint16_t)(p[0] | (p[1] << 8));
}
uint32_t ru32(const uint8_t* p) {
    return (uint32_t)(p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24));
}
uint64_t ru64(const uint8_t* p) {
    return (uint64_t)ru32(p) | ((uint64_t)ru32(p + 4) << 32);
}

bool freadAt(FILE* f, uint64_t off, void* buf, size_t n) {
#ifdef _WIN32
    if (_fseeki64(f, (int64_t)off, SEEK_SET) != 0) return false;
#else
    if (fseeko(f, (off_t)off, SEEK_SET) != 0) return false;
#endif
    return fread(buf, 1, n, f) == n;
}

struct ByteSrc {
    FILE* f = nullptr;
    const uint8_t* mem = nullptr;
    size_t memN = 0;
    bool read(uint64_t off, void* buf, size_t n) const {
        if (n == 0) return true;
        if (mem) {
            if (off > memN || n > memN - (size_t)off) return false;
            memcpy(buf, mem + (size_t)off, n);
            return true;
        }
        return f && freadAt(f, off, buf, n);
    }
};

bool parseZip64Extra(const uint8_t* extra, size_t extraLen, uint64_t& uncomp, uint64_t& comp,
                     uint64_t& localOff, bool needU, bool needC, bool needL) {
    size_t i = 0;
    while (i + 4 <= extraLen) {
        uint16_t id = ru16(extra + i);
        uint16_t sz = ru16(extra + i + 2);
        i += 4;
        if (i + sz > extraLen) break;
        if (id == 0x0001) {
            size_t p = 0;
            if (needU) {
                if (p + 8 > sz) return false;
                uncomp = ru64(extra + i + p);
                p += 8;
            }
            if (needC) {
                if (p + 8 > sz) return false;
                comp = ru64(extra + i + p);
                p += 8;
            }
            if (needL) {
                if (p + 8 > sz) return false;
                localOff = ru64(extra + i + p);
            }
            return true;
        }
        i += sz;
    }
    return !(needU || needC || needL);
}

bool parseCd(const ByteSrc& src, int64_t fileSize, std::vector<Ent>& files) {
    if (fileSize < 22) return false;
    const int64_t maxComment = 65535 + 22;
    int64_t scanLen = fileSize < maxComment ? fileSize : maxComment;
    std::vector<uint8_t> tail((size_t)scanLen);
    if (!src.read((uint64_t)(fileSize - scanLen), tail.data(), (size_t)scanLen)) return false;

    int64_t eocdRel = -1;
    for (int64_t i = scanLen - 22; i >= 0; --i) {
        if (tail[(size_t)i] == 0x50 && tail[(size_t)i + 1] == 0x4b &&
            tail[(size_t)i + 2] == 0x05 && tail[(size_t)i + 3] == 0x06) {
            eocdRel = i;
            break;
        }
    }
    if (eocdRel < 0) return false;
    const uint8_t* eocd = tail.data() + eocdRel;
    uint64_t nent = ru16(eocd + 10);
    uint64_t cdOff = ru32(eocd + 16);
    uint64_t cdSize = ru32(eocd + 12);

    int64_t eocdAbs = fileSize - scanLen + eocdRel;
    if (nent == 0xFFFF || cdOff == 0xFFFFFFFFu || cdSize == 0xFFFFFFFFu) {
        if (eocdRel >= 20) {
            const uint8_t* loc = tail.data() + (eocdRel - 20);
            if (loc[0] == 0x50 && loc[1] == 0x4b && loc[2] == 0x06 && loc[3] == 0x07) {
                uint64_t z64 = ru64(loc + 8);
                uint8_t zh[56];
                if (src.read(z64, zh, 56) && zh[0] == 0x50 && zh[1] == 0x4b &&
                    zh[2] == 0x06 && zh[3] == 0x06) {
                    nent = ru64(zh + 32);
                    cdSize = ru64(zh + 40);
                    cdOff = ru64(zh + 48);
                }
            }
        }
        (void)eocdAbs;
    }
    if (cdOff >= (uint64_t)fileSize || nent == 0) return nent == 0;
    if (cdSize > 64ull * 1024 * 1024) return false;

    std::vector<uint8_t> cd((size_t)cdSize);
    if (!src.read(cdOff, cd.data(), (size_t)cdSize)) return false;

    size_t pos = 0;
    files.reserve((size_t)nent);
    for (uint64_t i = 0; i < nent && pos + 46 <= cd.size(); i++) {
        if (cd[pos] != 0x50 || cd[pos + 1] != 0x4b || cd[pos + 2] != 0x01 ||
            cd[pos + 3] != 0x02)
            break;
        uint16_t method = ru16(cd.data() + pos + 10);
        uint16_t dosTime = ru16(cd.data() + pos + 12);
        uint16_t dosDate = ru16(cd.data() + pos + 14);
        uint64_t csz = ru32(cd.data() + pos + 20);
        uint64_t usz = ru32(cd.data() + pos + 24);
        uint16_t nameLen = ru16(cd.data() + pos + 28);
        uint16_t extraLen = ru16(cd.data() + pos + 30);
        uint16_t commentLen = ru16(cd.data() + pos + 32);
        uint64_t localOff = ru32(cd.data() + pos + 42);
        if (pos + 46 + nameLen > cd.size()) break;
        std::string name((const char*)cd.data() + pos + 46, nameLen);
        const uint8_t* extra = cd.data() + pos + 46 + nameLen;
        bool needU = usz == 0xFFFFFFFFu;
        bool needC = csz == 0xFFFFFFFFu;
        bool needL = localOff == 0xFFFFFFFFu;
        if (needU || needC || needL)
            parseZip64Extra(extra, extraLen, usz, csz, localOff, needU, needC, needL);
        int64_t mt = extraUnixMtime(extra, extraLen, dosToUnix(dosTime, dosDate));
        pos += 46 + nameLen + extraLen + commentLen;

        normSlash(name);
        while (!name.empty() && name[0] == '/') name.erase(name.begin());
        if (name.empty() || name.back() == '/') continue;
        if (hasDotDot(name)) continue;
        if (method != 0 && method != 8) continue;
        if (usz > 512ull * 1024 * 1024) continue;

        uint8_t lh[30];
        if (!src.read(localOff, lh, 30)) continue;
        if (lh[0] != 0x50 || lh[1] != 0x4b || lh[2] != 0x03 || lh[3] != 0x04) continue;
        uint16_t ln = ru16(lh + 26);
        uint16_t le = ru16(lh + 28);
        uint64_t dataOff = localOff + 30 + ln + le;

        Ent e;
        e.inner = std::move(name);
        e.dataOff = dataOff;
        e.size = (uint32_t)usz;
        e.csz = (uint32_t)csz;
        e.mtime = mt;
        e.method = method;
        files.push_back(std::move(e));
    }
    return true;
}

uint64_t fnv64(const void* data, size_t n, uint64_t h = 14695981039346656037ull) {
    const uint8_t* p = (const uint8_t*)data;
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

uint64_t fingerprint(const std::unordered_map<std::string, Ent>& m) {
    std::vector<std::string> keys;
    keys.reserve(m.size());
    for (auto& kv : m) keys.push_back(kv.first);
    std::sort(keys.begin(), keys.end());
    uint64_t h = 14695981039346656037ull;
    for (auto& k : keys) {
        h = fnv64(k.data(), k.size(), h);
        auto it = m.find(k);
        h = fnv64(it->second.packRel.data(), it->second.packRel.size(), h);
        h = fnv64(&it->second.dataOff, sizeof(it->second.dataOff), h);
        h = fnv64(&it->second.size, sizeof(it->second.size), h);
        h = fnv64(&it->second.mtime, sizeof(it->second.mtime), h);
        uint8_t tail = it->second.fromTail ? 1 : 0;
        h = fnv64(&tail, 1, h);
    }
    return h;
}

std::string virtOf(const std::string& packRel, const std::string& inner) {
    size_t slash = packRel.find_last_of('/');
    std::string dir = slash == std::string::npos ? std::string() : packRel.substr(0, slash);
    // 包位于 fpk/ 目录(exe/fpk/res.fpk, 本地扩展目录/fpk/res.fpk)时剥去
    // "fpk" 层: 包内 res/fcc.jpg 直挂宿主目录命名空间 — 开发直读与包内
    // 同一套路径(exe/fpk → virt=res/..., <本地目录>/fpk → virt=<本地目录>/...)
    size_t dsl = dir.find_last_of('/');
    std::string last = toLower(dsl == std::string::npos ? dir : dir.substr(dsl + 1));
    if (last == "fpk")
        dir = dsl == std::string::npos ? std::string() : dir.substr(0, dsl);
    std::string v = joinPath(dir, inner);
    // (#2613) 折叠中缀双斜杠 — dir 尾杠拼接可产生 "res//shaders" 类脏 virt,
    // 键匹配(遍历方按规范路径过滤)会被前缀比较静默击穿
    for (size_t dd; (dd = v.find("//")) != std::string::npos;)
        v.erase(dd, 1);
    return v;
}

void rebuildMap(std::vector<PackMeta>& packs, std::unordered_map<std::string, Ent>& map) {
    map.clear();
    for (auto& pk : packs) {
        for (auto& e : pk.files) {
            e.packRel = pk.rel;
            e.fromTail = pk.fromTail;
            e.virt = virtOf(pk.rel, e.inner);
            std::string key = toLower(e.virt);
            auto it = map.find(key);
            if (it == map.end() || e.mtime >= it->second.mtime) map[key] = e;
        }
    }
}

void applyIndex(std::vector<PackMeta> packs, bool markChanged) {
    std::unordered_map<std::string, Ent> map;
    rebuildMap(packs, map);
    uint64_t fp = fingerprint(map);
    std::lock_guard<std::mutex> lk(g_mu);
    bool ch = fp != g_fp || map.size() != g_map.size();
    g_packs = std::move(packs);
    g_map = std::move(map);
    if (ch) {
        g_fp = fp;
        g_gen++;
        if (markChanged) g_mapChanged.store(true);
    }
}

bool loadCache(std::vector<PackMeta>& packs) {
    packs.clear();
    g_cacheDiag.clear();
    std::vector<uint8_t> raw;
    if (!readDisk(cacheFile(), raw) || raw.empty()) {
        g_cacheDiag = "读取失败: " + cacheFile();
        return false;
    }
    try {
        json j = json::parse(raw.begin(), raw.end());
        if (j.value("v", 0) != 1) {
            g_cacheDiag = "版本不符 v=" + std::to_string(j.value("v", 0));
            return false;
        }
        bool installer = false;
#if defined(_WIN32) && defined(FCC_USE_DX11)
        installer = selfinst::isInstallerMode();
#endif
        for (auto& jp : j["packs"]) {
            PackMeta pk;
            pk.rel = jp.value("r", "");
            pk.fileMtime = jp.value("t", (uint64_t)0);
            pk.fileSize = jp.value("s", (int64_t)0);
            pk.fromTail = jp.value("tail", false);
            if (pk.fromTail && !installer) continue;
            for (auto& jf : jp["f"]) {
                if (!jf.is_array() || jf.size() < 5) continue;
                Ent e;
                e.inner = jf[0].get<std::string>();
                e.dataOff = jf[1].get<uint64_t>();
                e.size = jf[2].get<uint32_t>();
                e.mtime = jf[3].get<int64_t>();
                e.method = (uint16_t)jf[4].get<int>();
                e.csz = jf.size() > 5 ? jf[5].get<uint32_t>() : e.size;
                pk.files.push_back(std::move(e));
            }
            if (!pk.rel.empty()) packs.push_back(std::move(pk));
        }
        g_cacheDiag = "命中 packs=" + std::to_string(packs.size());
        return true;
    } catch (...) {
        g_cacheDiag = "JSON解析异常(" + std::to_string(raw.size()) + "B)";
        return false;
    }
}

void saveCacheTo(const std::string& exeDir, const std::vector<PackMeta>& packs, uint64_t fp) {
    json j;
    j["v"] = 1;
    j["fp"] = fp;
    j["packs"] = json::array();
    for (auto& pk : packs) {
        json jp;
        jp["r"] = pk.rel;
        jp["t"] = pk.fileMtime;
        jp["s"] = pk.fileSize;
        jp["tail"] = pk.fromTail;
        json arr = json::array();
        for (auto& e : pk.files) {
            arr.push_back(json::array({e.inner, e.dataOff, e.size, e.mtime, e.method, e.csz}));
        }
        jp["f"] = std::move(arr);
        j["packs"].push_back(std::move(jp));
    }
    std::string path = joinPath(exeDir, ".cache/fpk_index.json");
    ensureDir(joinPath(exeDir, ".cache"));
    std::string tmp = path + ".tmp";
    std::string body = j.dump();
#ifdef _WIN32
    FILE* f = openUtf8(tmp, L"wb");
#else
    FILE* f = openUtf8(tmp, "wb");
#endif
    if (!f) return;
    fwrite(body.data(), 1, body.size(), f);
    fclose(f);
#ifdef _WIN32
    std::wstring wdst = fcc::utf8ToWide(path);
    std::wstring wtmp = fcc::utf8ToWide(tmp);
    MoveFileExW(wtmp.c_str(), wdst.c_str(), MOVEFILE_REPLACE_EXISTING);
#else
    rename(tmp.c_str(), path.c_str());
#endif
}

void saveCache() {
    std::vector<PackMeta> packs;
    uint64_t fp = 0;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        packs = g_packs;
        fp = g_fp;
    }
    saveCacheTo(g_exeDir, packs, fp);
}

std::string relFromRoot(const fs::path& p, const std::string& rootUtf8) {
    std::error_code ec;
    fs::path root = fcc::utf8ToPath(rootUtf8);
    fs::path rel = fs::relative(p, root, ec);
    if (ec) return {};
    std::string s = fcc::pathToUtf8(rel);
    normSlash(s);
    return s;
}

bool pathHasCacheComp(const std::string& rel) {
    size_t i = 0;
    while (i < rel.size()) {
        size_t s = rel.find('/', i);
        std::string part = rel.substr(i, s == std::string::npos ? std::string::npos : s - i);
        if (toLower(part) == ".cache") return true;
        if (s == std::string::npos) break;
        i = s + 1;
    }
    return false;
}

bool isFpkName(const std::string& name) {
    if (name.size() < 4) return false;
    return toLower(name.substr(name.size() - 4)) == ".fpk";
}

void collectFpkFilesAt(const std::string& rootUtf8, bool recursive,
                       std::vector<std::pair<std::string, fs::path>>& out) {
    std::error_code ec;
    fs::path root = fcc::utf8ToPath(rootUtf8);
    if (!fs::exists(root, ec) || !fs::is_directory(root, ec)) return;
    if (!recursive) {
        for (fs::directory_iterator it(root, ec), end; it != end; it.increment(ec)) {
            if (ec) break;
            if (!it->is_regular_file(ec)) continue;
            std::string ext = fcc::pathToUtf8(it->path().extension());
            if (toLower(ext) != ".fpk") continue;
            std::string rel = relFromRoot(it->path(), rootUtf8);
            if (rel.empty() || pathHasCacheComp(rel)) continue;
            out.push_back({rel, it->path()});
        }
        return;
    }
    for (fs::recursive_directory_iterator it(root, ec), end; it != end; it.increment(ec)) {
        if (ec) break;
        std::string nm = fcc::pathFilenameToUtf8(it->path());
        if (!nm.empty() && nm[0] == '.') {
            if (it->is_directory(ec)) it.disable_recursion_pending();
            continue;
        }
        if (!it->is_regular_file(ec)) continue;
        std::string ext = fcc::pathToUtf8(it->path().extension());
        if (toLower(ext) != ".fpk") continue;
        std::string rel = relFromRoot(it->path(), rootUtf8);
        if (rel.empty() || pathHasCacheComp(rel)) continue;
        out.push_back({rel, it->path()});
    }
}

// 本地扩展目录附加包收集(定义见下)
void collectExtraPackFiles(std::vector<std::pair<std::string, fs::path>>& out);

void collectFpkFiles(std::vector<std::pair<std::string, fs::path>>& out) {
#if defined(_WIN32) && defined(FCC_USE_DX11)
    // 安装程序版 exe 多在下载目录: 禁止递归扫盘(会误收入无关 .fpk)。
    if (selfinst::isInstallerMode()) {
        collectFpkFilesAt(g_exeDir, false, out);
        collectExtraPackFiles(out);
        return;
    }
#endif
    collectFpkFilesAt(g_exeDir, true, out);
    collectExtraPackFiles(out);
}

// 本地扩展目录(#9320)顶层 *.fpk — packRel=绝对路径(readPacked 按原样
// 打开), virt=<包所在目录>/<包内路径>(绝对路径域): 扩展脚本以绝对路径
// (脚本自身路径推导)访问包内资源时, toVirtKey(绝对路径) 查找键与 virt
// 精确匹配 — 与 <exe>/extensions 磁盘扩展包同一资源链(fbx/贴图 vfs
// 回退)。跳过 exe 目录内的包(exe 递归扫描已收录, 防双 rel 重复索引)、
// .cache 组件路径与重复项。
void collectExtraPackFiles(std::vector<std::pair<std::string, fs::path>>& out) {
    std::vector<std::string> dirs;
    {
        std::lock_guard<std::mutex> lk(g_extraMx);
        dirs = g_extraDirs;
    }
    std::string exeL;
    if (!g_exeDir.empty()) {
        exeL = toLower(g_exeDir);
        if (exeL.back() != '/') exeL += '/';
    }
    for (const auto& dirU8 : dirs) {
        std::error_code ec;
        fs::path root = fcc::utf8ToPath(dirU8);
        if (!fs::exists(root, ec) || !fs::is_directory(root, ec)) continue;
        for (fs::directory_iterator it(root, ec), end; it != end; it.increment(ec)) {
            if (ec) break;
            if (!it->is_regular_file(ec)) continue;
            std::string ext = fcc::pathToUtf8(it->path().extension());
            if (toLower(ext) != ".fpk") continue;
            // 绝对路径(相对路径仅按 cwd 补全, 不做 junction 解引用 — 本地
            // 扩展目录允许 junction 挂载, virt 必须保持用户注册路径形态)
            fs::path absPath = it->path();
            if (absPath.is_relative()) absPath = fs::current_path(ec) / absPath;
            std::string abs = fcc::pathToUtf8(absPath);
            normSlash(abs);
            std::string absL = toLower(abs);
            if (!exeL.empty() && absL.rfind(exeL, 0) == 0) continue;
            if (pathHasCacheComp(abs)) continue;
            bool dup = false;
            for (const auto& fr : out) {
                std::string f = fcc::pathToUtf8(fr.second);
                normSlash(f);
                if (toLower(f) == absL) { dup = true; break; }
            }
            if (!dup) out.push_back({abs, absPath});
        }
    }
}

std::string toVirtKey(const std::string& path) {
    std::string p = path;
    normSlash(p);
    // (#2613) 折叠中缀连续斜杠 — VFS-only 域路径(root带尾杠拼接产生
    // "res/shaders//hlsl/...")与包内键("res/shaders/hlsl/...")必须同键
    while (true) {
        size_t d = p.find("//");
        if (d == std::string::npos) break;
        p.erase(d, 1);
    }
    while (p.size() >= 2 && p[0] == '.' && p[1] == '/') p.erase(0, 2);
    if (p.size() >= 2 && ((p[1] == ':') || (p.size() > 1 && p[0] == '/'))) {
        std::string exe = g_exeDir;
        normSlash(exe);
        while (exe.size() >= 2 && exe[exe.size() - 1] == '/' && exe[exe.size() - 2] != ':')
            exe.pop_back();   // 剥尾杠保前缀匹配语义一致
        std::string el = toLower(exe);
        std::string pl = toLower(p);
        if (pl.rfind(el, 0) == 0) {
            p = p.substr(exe.size());
            while (!p.empty() && p[0] == '/') p.erase(p.begin());
        }
    }
    while (!p.empty() && p.back() == '/') p.pop_back();
    return toLower(p);
}

std::string diskResOf(const std::string& path) {
    if (g_resDir.empty()) return {};
    std::string key = toVirtKey(path);
    if (key == "res") return g_resDir;
    if (key.size() > 4 && key.compare(0, 4, "res/") == 0)
        return joinPath(g_resDir, key.substr(4));
    return {};
}

bool tryResDir(const std::string& res) {
    return diskExists(joinPath(res, "fcc.jpg"), false) ||
           diskExists(joinPath(res, "shaders"), true) ||
           diskExists(joinPath(res, "i18n"), true);
}

// (#2424) 完整 res 特征: 出厂壁纸实存(项目 res 根必有; 残缺快照/裁剪
// 部署只有部分子目录) — 打包源与资源定位的强判定。
bool completeResDir(const std::string& res) {
    return diskExists(joinPath(res, "fcc.jpg"), false);
}

void discoverResDir() {
    g_resDir.clear();
    // (#2424) 完整优先两轮: exe 旁 res 可能是残缺快照(历史部署/调试
    // 残留, 仅部分子目录 — 会遮蔽向上的完整项目 res, makeInstaller 打出
    // 残缺 res.fpk → 安装缺 shader/i18n)。先以 fcc.jpg 实存严格探测
    // (exe 旁+向上各级), 全无再回落宽松三条件(兼容仅部署 shaders 的
    // 裁剪布局)。
    for (int pass = 0; pass < 2; pass++) {
        bool strict = (pass == 0);
        auto match = [&](const std::string& cand) {
            return strict ? completeResDir(cand) : tryResDir(cand);
        };
        std::string beside = joinPath(g_exeDir, "res");
        if (match(beside)) {
            g_resDir = beside;
            return;
        }
        std::string d = g_exeDir;
        for (int i = 0; i < 6; i++) {
            size_t p = d.find_last_of('/');
            if (p == std::string::npos || p == 0) break;
            d = d.substr(0, p);
            std::string cand = joinPath(d, "res");
            if (match(cand)) {
                g_resDir = cand;
                return;
            }
        }
    }
}

bool parseDiskPack(const fs::path& path, PackMeta& pk) {
#ifdef _WIN32
    FILE* f = openUtf8(fcc::pathToUtf8(path), L"rb");
#else
    FILE* f = openUtf8(fcc::pathToUtf8(path), "rb");
#endif
    if (!f) return false;
#ifdef _WIN32
    _fseeki64(f, 0, SEEK_END);
    int64_t sz = _ftelli64(f);
#else
    fseek(f, 0, SEEK_END);
    int64_t sz = ftell(f);
#endif
    ByteSrc src;
    src.f = f;
    bool ok = parseCd(src, sz, pk.files);
    fclose(f);
    return ok;
}

bool doScan(bool force) {
    std::vector<std::pair<std::string, fs::path>> found;
    collectFpkFiles(found);
    // 配置发布前的首扫兜底(settingsInit与fpk首扫线程竞态): 本地扩展目录
    // 尚未注入g_extraDirs → 首扫结果不含本地包 → loadCache预挂载的本地包
    // 被整包丢弃(空窗期扩展资源链断 + watcher 2s后重挂载toast"已重载:
    // 资源包")。未发布期间按盘上指纹保留既有绝对路径包(本地包rel=绝对
    // 路径, exe内包rel恒相对 — 精确区分); 发布后以extraDirs为准, 用户
    // 删除本地目录→重扫自然卸载。
    if (!g_extraPublished.load()) {
        std::lock_guard<std::mutex> lk(g_mu);
        for (const auto& pk : g_packs) {
            if (!isAbsPathStr(pk.rel) || pk.fromTail) continue;
            bool have = false;
            for (const auto& fr : found)
                if (toLower(fr.first) == toLower(pk.rel)) {
                    have = true;
                    break;
                }
            if (have) continue;
            uint64_t mt = 0;
            int64_t sz = 0;
            if (!diskFileSig(pk.rel, mt, sz) || mt != pk.fileMtime ||
                sz != pk.fileSize)
                continue;   // 盘上已变/已删: 不保留(以实盘为准)
            found.push_back({pk.rel, fcc::utf8ToPath(pk.rel)});
        }
    }
    {
        static bool s_diagOnce = false;
        if (!s_diagOnce) {
            s_diagOnce = true;
            if (!g_cacheDiag.empty())
                dbgPrint("[fpk] 启动缓存: %s\n", g_cacheDiag.c_str());
        }
    }
    std::unordered_map<std::string, PackMeta> oldByRel;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        for (auto& pk : g_packs) oldByRel[pk.rel] = pk;
    }

    std::vector<PackMeta> packs;
    packs.reserve(found.size());
    for (auto& fr : found) {
        PackMeta pk;
        pk.rel = fr.first;
#ifdef _WIN32
        if (!diskFileSig(fcc::pathToUtf8(fr.second), pk.fileMtime, pk.fileSize)) continue;
#else
        std::error_code ec;
        pk.fileSize = (int64_t)fs::file_size(fr.second, ec);
        pk.fileMtime = 0;
#endif
        auto oit = oldByRel.find(pk.rel);
        if (!force && oit != oldByRel.end() && !oit->second.fromTail &&
            oit->second.fileMtime == pk.fileMtime &&
            oit->second.fileSize == pk.fileSize) {
            pk.files = oit->second.files;
            packs.push_back(std::move(pk));
            continue;
        }
        if (!parseDiskPack(fr.second, pk)) {
            dbgPrint("[fpk] 解析失败: %s\n", pk.rel.c_str());
            continue;
        }
        dbgPrint("[fpk] 索引 %s (%zu 文件)\n", pk.rel.c_str(), pk.files.size());
        packs.push_back(std::move(pk));
    }

#if defined(_WIN32) && defined(FCC_USE_DX11)
    if (selfinst::isInstallerMode()) {
        std::unordered_set<std::string> have;
        for (auto& pk : packs) have.insert(toLower(pk.rel));
        uint64_t exeFt = 0;
        int64_t exeSz = 0;
        {
            wchar_t wexe[MAX_PATH * 4];
            DWORD n = GetModuleFileNameW(nullptr, wexe, MAX_PATH * 4);
            if (n && n < MAX_PATH * 4)
                diskFileSig(fcc::wideToUtf8(std::wstring(wexe, n)), exeFt, exeSz);
        }
        (void)exeSz;
        for (const auto& e : selfinst::files()) {
            if (!isFpkName(e.name) || pathHasCacheComp(e.name)) continue;
            if (have.count(toLower(e.name))) continue;
            PackMeta pk;
            pk.rel = e.name;
            pk.fromTail = true;
            pk.fileMtime = exeFt;
            pk.fileSize = (int64_t)e.size;
            auto oit = oldByRel.find(pk.rel);
            if (!force && oit != oldByRel.end() && oit->second.fromTail &&
                oit->second.fileMtime == pk.fileMtime &&
                oit->second.fileSize == pk.fileSize) {
                pk.files = oit->second.files;
                packs.push_back(std::move(pk));
                continue;
            }
            const uint8_t* blob = nullptr;
            uint64_t blobN = 0;
            if (!selfinst::fileBlob(e.name, &blob, &blobN) || !blob) continue;
            ByteSrc src;
            src.mem = blob;
            src.memN = (size_t)blobN;
            if (!parseCd(src, (int64_t)blobN, pk.files)) {
                dbgPrint("[fpk] 尾部解析失败: %s\n", pk.rel.c_str());
                continue;
            }
            dbgPrint("[fpk] 尾部索引 %s (%zu 文件)\n", pk.rel.c_str(), pk.files.size());
            packs.push_back(std::move(pk));
        }
    }
#endif

    uint64_t oldFp;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        oldFp = g_fp;
    }
    applyIndex(std::move(packs), g_ready.load());
    uint64_t newFp;
    int nfile, npack;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        newFp = g_fp;
        nfile = (int)g_map.size();
        npack = (int)g_packs.size();
    }
    bool ch = newFp != oldFp;
    if (ch) saveCache();
    dbgPrint("[fpk] 扫描完成 packs=%d files=%d changed=%d\n", npack, nfile, (int)ch);
    return ch;
}

const Ent* findLocked(const std::string& path) {
    auto it = g_map.find(toVirtKey(path));
    return it == g_map.end() ? nullptr : &it->second;
}

bool decodePacked(uint16_t method, const uint8_t* raw, size_t rawN, uint32_t uncomp,
                  std::vector<uint8_t>& out) {
    if (method == 0) {
        size_t n = rawN < uncomp ? rawN : (size_t)uncomp;
        out.assign(raw, raw + n);
        return true;
    }
    if (method == 8) {
        int outLen = 0;
        char* dec = stbi_zlib_decode_noheader_malloc((const char*)raw, (int)rawN, &outLen);
        if (!dec || outLen <= 0) {
            if (dec) stbi_image_free(dec);
            return false;
        }
        out.assign(dec, dec + outLen);
        stbi_image_free(dec);
        return true;
    }
    return false;
}

bool readPacked(const Ent& e, std::vector<uint8_t>& out) {
    uint32_t rawN = e.csz ? e.csz : e.size;
#if defined(_WIN32) && defined(FCC_USE_DX11)
    if (e.fromTail) {
        const uint8_t* blob = nullptr;
        uint64_t blobN = 0;
        if (!selfinst::fileBlob(e.packRel, &blob, &blobN) || !blob) return false;
        if (e.dataOff > blobN || rawN > blobN - e.dataOff) return false;
        return decodePacked(e.method, blob + e.dataOff, rawN, e.size, out);
    }
#endif
    // 本地扩展目录包: packRel=绝对路径, 按原样打开(不拼 exeDir)
    std::string pack = isAbsPathStr(e.packRel) ? e.packRel
                                               : joinPath(g_exeDir, e.packRel);
#ifdef _WIN32
    FILE* f = openUtf8(pack, L"rb");
#else
    FILE* f = openUtf8(pack, "rb");
#endif
    if (!f) return false;
    std::vector<uint8_t> raw(rawN);
    bool ok = rawN == 0 || freadAt(f, e.dataOff, raw.data(), raw.size());
    fclose(f);
    if (!ok) return false;
    return decodePacked(e.method, raw.data(), raw.size(), e.size, out);
}

void diskList(const std::string& dir, std::vector<DirEnt>& out) {
    std::error_code ec;
    fs::path p = fcc::utf8ToPath(dir);
    if (!fs::exists(p, ec) || !fs::is_directory(p, ec)) return;
    for (fs::directory_iterator it(p, ec), end; it != end; it.increment(ec)) {
        if (ec) break;
        DirEnt d;
        d.name = fcc::pathFilenameToUtf8(it->path());
        d.isDir = it->is_directory(ec);
        if (!d.isDir) {
            d.size = (int64_t)it->file_size(ec);
#ifdef _WIN32
            int64_t mt = 0, sz = 0;
            if (diskStat(fcc::pathToUtf8(it->path()), mt, sz)) d.mtimeUnix = mt;
#endif
        }
        out.push_back(std::move(d));
    }
}

uint32_t crc32Ieee(const uint8_t* d, size_t n) {
    static uint32_t table[256];
    static bool inited = false;
    if (!inited) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++)
                c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
        inited = true;
    }
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++)
        c = table[(c ^ d[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

void wu16(std::vector<uint8_t>& o, uint16_t v) {
    o.push_back((uint8_t)v);
    o.push_back((uint8_t)(v >> 8));
}
void wu32(std::vector<uint8_t>& o, uint32_t v) {
    o.push_back((uint8_t)v);
    o.push_back((uint8_t)(v >> 8));
    o.push_back((uint8_t)(v >> 16));
    o.push_back((uint8_t)(v >> 24));
}

void unixToDos(int64_t unixTs, uint16_t& time, uint16_t& date) {
    time = 0;
    date = (1 << 5) | 1;  // 1980-01-01
#ifdef _WIN32
    if (unixTs <= 0) return;
    FILETIME ft;
    ULARGE_INTEGER u;
    u.QuadPart = ((uint64_t)unixTs + 11644473600ULL) * 10000000ULL;
    ft.dwLowDateTime = u.LowPart;
    ft.dwHighDateTime = u.HighPart;
    SYSTEMTIME st;
    if (!FileTimeToSystemTime(&ft, &st)) return;
    int year = (int)st.wYear;
    if (year < 1980) year = 1980;
    date = (uint16_t)(((year - 1980) << 9) | (st.wMonth << 5) | st.wDay);
    time = (uint16_t)((st.wHour << 11) | (st.wMinute << 5) | (st.wSecond / 2));
#else
    (void)unixTs;
#endif
}

bool skipPackDirName(const std::string& name) {
    std::string n = toLower(name);
    return n == ".cache" || n == ".git" || n == "__pycache__";
}

bool skipPackFileName(const std::string& name) {
    std::string n = toLower(name);
    if (n == "fcc.ora" || n == "fcc.png" || n == "images.png" || n == "fcc.ico" ||
        n == "resource_msvc.rc" || n == "resource.rc.in")
        return true;
    if (!n.empty() && n[0] == '.') return true;
    auto has = [&](const char* sfx) {
        size_t nlen = n.size(), sl = strlen(sfx);
        return nlen >= sl && n.compare(nlen - sl, sl, sfx) == 0;
    };
    // (#2558) undo/redo 历史不入安装包(用户运行时数据, 体积大)
    if (has(".fcc.history.json")) return true;
    return has(".py") || has(".ora") || has(".rc") || has(".rc.in");
}

bool writeStoredZip(const std::vector<std::pair<std::string, std::string>>& files,
                    const std::string& outFpk) {
    // files: {inner path, disk path}
    struct Item {
        std::string name;
        std::vector<uint8_t> data;
        uint32_t crc = 0;
        int64_t mtime = 0;
        uint16_t dosTime = 0, dosDate = 0;
        uint32_t localOff = 0;
    };
    std::vector<Item> items;
    items.reserve(files.size());
    for (auto& fr : files) {
        Item it;
        it.name = fr.first;
        if (!readDisk(fr.second, it.data)) continue;
        it.crc = crc32Ieee(it.data.data(), it.data.size());
        int64_t sz = 0;
        if (!diskStat(fr.second, it.mtime, sz)) it.mtime = 0;
        unixToDos(it.mtime, it.dosTime, it.dosDate);
        items.push_back(std::move(it));
    }
    std::vector<uint8_t> out;
    out.reserve(64 * 1024);
    for (auto& it : items) {
        it.localOff = (uint32_t)out.size();
        uint16_t flags = 0x800;  // UTF-8 names
        uint8_t extra[9];
        extra[0] = 0x55;
        extra[1] = 0x54;
        extra[2] = 5;
        extra[3] = 0;
        extra[4] = 1;
        uint32_t mt = (uint32_t)it.mtime;
        extra[5] = (uint8_t)mt;
        extra[6] = (uint8_t)(mt >> 8);
        extra[7] = (uint8_t)(mt >> 16);
        extra[8] = (uint8_t)(mt >> 24);
        out.push_back('P');
        out.push_back('K');
        out.push_back(0x03);
        out.push_back(0x04);
        wu16(out, 20);
        wu16(out, flags);
        wu16(out, 0);
        wu16(out, it.dosTime);
        wu16(out, it.dosDate);
        wu32(out, it.crc);
        wu32(out, (uint32_t)it.data.size());
        wu32(out, (uint32_t)it.data.size());
        wu16(out, (uint16_t)it.name.size());
        wu16(out, 9);
        out.insert(out.end(), it.name.begin(), it.name.end());
        out.insert(out.end(), extra, extra + 9);
        out.insert(out.end(), it.data.begin(), it.data.end());
    }
    uint32_t cdOff = (uint32_t)out.size();
    for (auto& it : items) {
        uint16_t flags = 0x800;
        uint8_t extra[9];
        extra[0] = 0x55;
        extra[1] = 0x54;
        extra[2] = 5;
        extra[3] = 0;
        extra[4] = 1;
        uint32_t mt = (uint32_t)it.mtime;
        extra[5] = (uint8_t)mt;
        extra[6] = (uint8_t)(mt >> 8);
        extra[7] = (uint8_t)(mt >> 16);
        extra[8] = (uint8_t)(mt >> 24);
        out.push_back('P');
        out.push_back('K');
        out.push_back(0x01);
        out.push_back(0x02);
        wu16(out, 20);
        wu16(out, 20);
        wu16(out, flags);
        wu16(out, 0);
        wu16(out, it.dosTime);
        wu16(out, it.dosDate);
        wu32(out, it.crc);
        wu32(out, (uint32_t)it.data.size());
        wu32(out, (uint32_t)it.data.size());
        wu16(out, (uint16_t)it.name.size());
        wu16(out, 9);
        wu16(out, 0);
        wu16(out, 0);
        wu16(out, 0);
        wu32(out, 0);
        wu32(out, it.localOff);
        out.insert(out.end(), it.name.begin(), it.name.end());
        out.insert(out.end(), extra, extra + 9);
    }
    uint32_t cdSize = (uint32_t)out.size() - cdOff;
    out.push_back('P');
    out.push_back('K');
    out.push_back(0x05);
    out.push_back(0x06);
    wu16(out, 0);
    wu16(out, 0);
    wu16(out, (uint16_t)items.size());
    wu16(out, (uint16_t)items.size());
    wu32(out, cdSize);
    wu32(out, cdOff);
    wu16(out, 0);
#ifdef _WIN32
    FILE* f = openUtf8(outFpk, L"wb");
#else
    FILE* f = openUtf8(outFpk, "wb");
#endif
    if (!f) return false;
    size_t wr = fwrite(out.data(), 1, out.size(), f);
    fclose(f);
    return wr == out.size();
}

}  // namespace

void init() {
    if (g_inited.exchange(true)) return;
    g_exeDir = exeDirUtf8();
    normSlash(g_exeDir);
    discoverResDir();
#if defined(_WIN32) && defined(FCC_USE_DX11)
    (void)selfinst::isInstallerMode();
#endif
    std::vector<PackMeta> cached;
    bool had = loadCache(cached);
    if (had) {
        applyIndex(std::move(cached), false);
        dbgPrint("[fpk] 已加载缓存 packs=%d files=%d\n", packCount(), fileCount());
    }
    g_stop.store(false);
    g_scanThr = std::thread([] {
        {
            std::lock_guard<std::mutex> lk(g_scanMu);
            doScan(false);
        }
        g_ready.store(true);
        g_cv.notify_all();
    });
    if (!had) {
        std::unique_lock<std::mutex> lk(g_mu);
        g_cv.wait_for(lk, std::chrono::milliseconds(3000), [] { return g_ready.load(); });
    }
}

void shutdown() {
    g_stop.store(true);
    if (g_scanThr.joinable()) g_scanThr.join();
}

bool scan(bool force) {
    std::lock_guard<std::mutex> lk(g_scanMu);
    if (g_exeDir.empty()) {
        g_exeDir = exeDirUtf8();
        normSlash(g_exeDir);
        discoverResDir();
    }
    bool ch = doScan(force);
    g_ready.store(true);
    g_cv.notify_all();
    return ch;
}

// 用户本地扩展目录(#9320): 归一化去重存储(绝对路径 '/'); 空串剔除。
// 生效需随后 scan(false) — 调用方(settings 扩展页)增删目录后同步重扫。
void setExtraPackDirs(const std::vector<std::string>& dirsUtf8) {
    std::vector<std::string> norm;
    for (const auto& d : dirsUtf8) {
        if (d.empty()) continue;
        std::string s = d;
        normSlash(s);
        while (!s.empty() && s.back() == '/') s.pop_back();
        if (s.empty()) continue;
        bool dup = false;
        for (const auto& x : norm)
            if (toLower(x) == toLower(s)) { dup = true; break; }
        if (!dup) norm.push_back(std::move(s));
    }
    std::lock_guard<std::mutex> lk(g_extraMx);
    g_extraDirs = std::move(norm);
    g_extraPublished.store(true);   // 此后扫描以extraDirs为准(发布前保留兜底失效)
}

// 尽力扫描(try_lock 不等待): 启动期 settingsInit 发布本地扩展目录后调用
// — 初始扫描线程在途则跳过(由 watcher 周期扫描兜底), 已完成则立即挂载。
bool scanIdle(bool force) {
    std::unique_lock<std::mutex> lk(g_scanMu, std::try_to_lock);
    if (!lk.owns_lock()) return false;
    if (g_exeDir.empty()) {
        g_exeDir = exeDirUtf8();
        normSlash(g_exeDir);
        discoverResDir();
    }
    bool ch = doScan(force);
    g_ready.store(true);
    g_cv.notify_all();
    return true;
}

bool takeMapChanged() { return g_mapChanged.exchange(false); }
unsigned generation() { return g_gen; }
bool ready() { return g_ready.load(); }

bool exists(const std::string& path) {
    std::lock_guard<std::mutex> lk(g_mu);
    return findLocked(path) != nullptr;
}

bool dirExists(const std::string& path) {
    std::string key = toVirtKey(path);
    if (key.empty()) return false;
    if (key.back() != '/') key.push_back('/');
    std::lock_guard<std::mutex> lk(g_mu);
    for (auto& kv : g_map) {
        if (kv.first.rfind(key, 0) == 0) return true;
    }
    return false;
}

bool stat(const std::string& path, int64_t& mtimeUnix, int64_t& size) {
    std::lock_guard<std::mutex> lk(g_mu);
    const Ent* e = findLocked(path);
    if (!e) return false;
    mtimeUnix = e->mtime;
    size = (int64_t)e->size;
    return true;
}

bool read(const std::string& path, std::vector<uint8_t>& out) {
    Ent e;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        const Ent* p = findLocked(path);
        if (!p) return false;
        e = *p;
    }
    return readPacked(e, out);
}

void listDir(const std::string& dir, std::vector<DirEnt>& out) {
    out.clear();
    std::string prefix = toVirtKey(dir);
    if (!prefix.empty() && prefix.back() != '/') prefix.push_back('/');
    std::unordered_map<std::string, DirEnt> acc;
    std::lock_guard<std::mutex> lk(g_mu);
    for (auto& kv : g_map) {
        const std::string& virt = kv.second.virt;
        std::string vl = toLower(virt);
        if (!prefix.empty() && vl.rfind(prefix, 0) != 0) continue;
        std::string rest = virt.substr(prefix.size());
        size_t sl = rest.find('/');
        DirEnt d;
        if (sl == std::string::npos) {
            d.name = rest;
            d.isDir = false;
            d.size = kv.second.size;
            d.mtimeUnix = kv.second.mtime;
        } else {
            d.name = rest.substr(0, sl);
            d.isDir = true;
        }
        if (d.name.empty()) continue;
        std::string nk = toLower(d.name);
        auto it = acc.find(nk);
        if (it == acc.end())
            acc[nk] = std::move(d);
        else if (d.isDir)
            it->second.isDir = true;
        else if (!it->second.isDir && d.mtimeUnix >= it->second.mtimeUnix)
            it->second = std::move(d);
    }
    out.reserve(acc.size());
    for (auto& kv : acc) out.push_back(std::move(kv.second));
}

void forEachFile(const std::function<void(const FileInfo&)>& fn) {
    std::vector<FileInfo> snap;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        snap.reserve(g_map.size());
        for (auto& kv : g_map) {
            FileInfo fi;
            fi.virt = kv.second.virt;
            fi.packRel = kv.second.packRel;
            fi.dataOffset = kv.second.dataOff;
            fi.size = kv.second.size;
            fi.compSize = kv.second.csz;
            fi.mtimeUnix = kv.second.mtime;
            fi.method = kv.second.method;
            snap.push_back(std::move(fi));
        }
    }
    for (auto& fi : snap) fn(fi);
}

static std::string exeJoin(const std::string& path) {
    std::string p = path;
    normSlash(p);
    if (p.size() >= 2 && p[1] == ':') return path;
    if (!p.empty() && (p[0] == '/' || p[0] == '\\')) return path;
    return joinPath(g_exeDir, p);
}

bool vfsExists(const std::string& path) {
    if (diskExists(path, false)) return true;
    std::string alt = exeJoin(path);
    if (alt != path && diskExists(alt, false)) return true;
    std::string res = diskResOf(path);
    if (!res.empty() && res != path && res != alt && diskExists(res, false)) return true;
    return exists(path);
}

bool vfsDirExists(const std::string& path) {
    if (diskExists(path, true)) return true;
    std::string alt = exeJoin(path);
    if (alt != path && diskExists(alt, true)) return true;
    std::string res = diskResOf(path);
    if (!res.empty() && res != path && res != alt && diskExists(res, true)) return true;
    return dirExists(path);
}

bool vfsStat(const std::string& path, int64_t& mtimeUnix, int64_t& size) {
    if (diskStat(path, mtimeUnix, size)) return true;
    std::string alt = exeJoin(path);
    if (alt != path && diskStat(alt, mtimeUnix, size)) return true;
    std::string res = diskResOf(path);
    if (!res.empty() && res != path && res != alt && diskStat(res, mtimeUnix, size)) return true;
    return stat(path, mtimeUnix, size);
}

bool vfsRead(const std::string& path, std::vector<uint8_t>& out) {
    if (readDisk(path, out)) return true;
    std::string alt = exeJoin(path);
    if (alt != path && readDisk(alt, out)) return true;
    std::string res = diskResOf(path);
    if (!res.empty() && res != path && res != alt && readDisk(res, out)) return true;
    return read(path, out);
}

void vfsListDir(const std::string& dir, std::vector<DirEnt>& out) {
    std::vector<DirEnt> disk, pack;
    std::string diskDir = dir;
    if (!diskExists(dir, true)) {
        std::string alt = exeJoin(dir);
        if (alt != dir && diskExists(alt, true)) diskDir = alt;
        else {
            std::string res = diskResOf(dir);
            if (!res.empty() && diskExists(res, true)) diskDir = res;
        }
    }
    diskList(diskDir, disk);
    listDir(dir, pack);
    std::unordered_map<std::string, DirEnt> acc;
    for (auto& d : disk) acc[toLower(d.name)] = d;
    for (auto& d : pack) {
        std::string k = toLower(d.name);
        if (!acc.count(k)) acc[k] = d;
    }
    out.clear();
    out.reserve(acc.size());
    for (auto& kv : acc) out.push_back(std::move(kv.second));
}

int packCount() {
    std::lock_guard<std::mutex> lk(g_mu);
    return (int)g_packs.size();
}
int fileCount() {
    std::lock_guard<std::mutex> lk(g_mu);
    return (int)g_map.size();
}
std::string cachePath() { return cacheFile(); }

std::string projectResDir() { return g_resDir; }

std::string factoryImagePath() {
    std::string d = g_exeDir.empty() ? exeDirUtf8() : g_exeDir;
    normSlash(d);
    std::string beside = joinPath(d, "res/fcc.jpg");
    // 1. {exe}/res/fcc.jpg 磁盘存在(旁置 res) → 直接用
    if (diskExists(beside, false)) return beside;
    // 2. 开发树 res/(g_resDir) → 返回真实路径: 出厂图 sidecar
    //    读写直击开发目录, 杜绝 {exe}/res/.fcc_cache 调试残留遮蔽
    //    res/ 下最新出厂参数
    if (!g_resDir.empty()) {
        std::string dev = joinPath(g_resDir, "fcc.jpg");
        if (diskExists(dev, false)) return dev;
    }
    // 2b. (#2345) 向上探测开发树(要求 fcc.jpg 实存): g_resDir 可被旁置
    //     半残 res(仅 shaders/i18n — tryResDir 宽松判定也算命中)截断在
    //     {exe}/res, 其下无出厂图 → 旧代码落到末尾返回不存在的 beside
    //     = 无参数启动解码失败不显示默认图(风主22:10报)。
    {
        std::string up = d;
        for (int i = 0; i < 6; i++) {
            size_t p = up.find_last_of('/');
            if (p == std::string::npos || p == 0) break;
            up = up.substr(0, p);
            std::string cand = joinPath(up, "res/fcc.jpg");
            if (diskExists(cand, false)) return cand;
        }
    }
    // 3. (#2560任务2) 出厂图本地化到 %TEMP%\fcc_installer\res\
    //    (vfs 读取 fpk 包内原图幂等提取一次) — 用户编辑出厂图特效的
    //    sidecar 只写临时目录, 不再写 {exe}/res/.fcc_cache 污染
    //    exe 所在(多为下载/桌面)目录。原条件 selfinst::g_installerMode
    //    仅覆盖安装程序版自身; 安装后的 fcc.exe(无尾部, installerMode=
    //    false)同样只能从包内取 → 无参启动 WARP 首图先行(prepareAsyncKick
    //    需磁盘路径)同样依赖本地化 → 条件放宽到"包内可取即提取"。
    //    dev(有项目 res, 分支2已返回)与无包场景(vfsRead 失败回退 beside)
    //    均不受影响。
    {
        std::string troot = selfinst::installerTempRoot();
        if (!troot.empty()) {
            std::string local = joinPath(troot, "res/fcc.jpg");
            if (diskExists(local, false)) return local;
            std::vector<uint8_t> bytes;
            if (vfsRead("res/fcc.jpg", bytes) && !bytes.empty()) {
                std::error_code ec;
                fs::path lp = fcc::utf8ToPath(local);
                fs::create_directories(lp.parent_path(), ec);
                std::ofstream f(lp, std::ios::binary | std::ios::trunc);
                if (f) {
                    f.write((const char*)bytes.data(),
                            (std::streamsize)bytes.size());
                    if (f.good()) return local;
                }
            }
        }
    }
    return beside;
}

bool writeIndexAt(const std::string& destExeDir) {
    std::string dir = destExeDir;
    normSlash(dir);
    if (dir.empty()) return false;
    std::vector<std::pair<std::string, fs::path>> found;
    collectFpkFilesAt(dir, true, found);
    std::vector<PackMeta> packs;
    packs.reserve(found.size());
    for (auto& fr : found) {
        PackMeta pk;
        pk.rel = fr.first;
#ifdef _WIN32
        if (!diskFileSig(fcc::pathToUtf8(fr.second), pk.fileMtime, pk.fileSize)) continue;
#else
        std::error_code ec;
        pk.fileSize = (int64_t)fs::file_size(fr.second, ec);
        pk.fileMtime = 0;
#endif
        if (!parseDiskPack(fr.second, pk)) {
            dbgPrint("[fpk] 安装映射解析失败: %s\n", pk.rel.c_str());
            continue;
        }
        packs.push_back(std::move(pk));
    }
    std::unordered_map<std::string, Ent> map;
    rebuildMap(packs, map);
    uint64_t fp = fingerprint(map);
    saveCacheTo(dir, packs, fp);
    dbgPrint("[fpk] 已写映射表 %s packs=%d files=%d\n", dir.c_str(), (int)packs.size(),
             (int)map.size());
    return true;
}

bool packResFpk(const std::string& resDir, const std::string& outFpk) {
    std::string src = resDir;
    normSlash(src);
    if (src.empty() || !diskExists(src, true)) return false;
    std::error_code ec;
    fs::path root = fcc::utf8ToPath(src);
    fs::path parent = root.parent_path();
    std::vector<std::pair<std::string, std::string>> files;
    for (fs::recursive_directory_iterator it(root, ec), end; it != end; it.increment(ec)) {
        if (ec) break;
        std::string nm = fcc::pathFilenameToUtf8(it->path());
        if (it->is_directory(ec)) {
            if (skipPackDirName(nm)) it.disable_recursion_pending();
            // (#2480) res 顶层 import/ = 导入粒子模型副本目录 —
            // self_installer 内存条目通道(fcc.json重写+模型随行)单一事实源,
            // 防双重打包膨胀
            else if (toLower(nm) == "import") {
                std::error_code eq;
                if (fs::equivalent(it->path().parent_path(), root, eq))
                    it.disable_recursion_pending();
            }
            continue;
        }
        if (!it->is_regular_file(ec)) continue;
        if (skipPackFileName(nm)) continue;
        std::error_code rec;
        fs::path rel = fs::relative(it->path(), parent, rec);
        if (rec) continue;
        std::string inner = fcc::pathToUtf8(rel);
        normSlash(inner);
        if (inner.empty() || hasDotDot(inner)) continue;
        files.push_back({inner, fcc::pathToUtf8(it->path())});
    }
    size_t slash = outFpk.find_last_of("/\\");
    if (slash != std::string::npos) ensureDir(outFpk.substr(0, slash));
    if (!writeStoredZip(files, outFpk)) return false;
    // (#2424) 完整性校验: 残缺源(仅部分子目录的 res 快照)打出残缺包 =
    // 安装期 shader 编译失败/i18n 缺文案级事故。锚点三件: 出厂壁纸 +
    // i18n 目录 + 粒子 shader 目录(运行闭包硬需求), 缺任一拒绝产出。
    auto hasEntry = [&](const char* prefix) {
        for (auto& f : files)
            if (f.first.compare(0, strlen(prefix), prefix) == 0) return true;
        return false;
    };
    if (!hasEntry("res/fcc.jpg") || !hasEntry("res/i18n/") ||
        !hasEntry("res/shaders/hlsl/particle/")) {
        dbgPrint("[fpk] ERROR 打包完整性校验失败 %s (%zu 文件, 缺 fcc.jpg/"
                 "i18n/particle 锚点)\n",
                 outFpk.c_str(), files.size());
        return false;
    }
    dbgPrint("[fpk] 已打包 %s (%zu 文件)\n", outFpk.c_str(), files.size());
    return !files.empty();
}

}  // namespace fpk
