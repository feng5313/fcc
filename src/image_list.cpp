#include "image_list.h"
#include "config.h"
#include "log.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <nlohmann/json.hpp>

#include "cache_paths.h"  // fccEnsureHiddenDir: .fcc_cache 目录隐藏属性
#include "plugins/plugin_host.h"  // 多页页数查询(插件格式通用)
#include "fcp_format.h"   // (#3002) 原生多页 .fcc 轻量页号列表(viewerPageList)

#ifdef _WIN32
#include <windows.h>
#include <shlwapi.h>

#pragma comment(lib, "shlwapi.lib")
#endif

// 宽窄/路径编码转换：全局唯一定义
#include "str_convert.h"
using namespace fcc;  // pathToUtf8 / utf8ToPath

using json = nlohmann::json;

// ---- 目录级排序持久化 {dir}/.fcc_cache/fcc.json ----
// 只存列表排序规格（与每图 sidecar .fcc_cache/{名}.fcc.json 同目录不同文件）；
// 读写走宽字符路径（中文/unicode 目录安全）。
// P7: version 键占位(缺失=v1 历史档, 读端容错忽略); 未来更高版本不降级。
static constexpr int kDirSortSpecVersion = 1;
static fs::path dirSortSpecPath(const fs::path& dir) {
    return dir / ".fcc_cache" / "fcc.json";
}
static std::fstream openSpecFile(const fs::path& p, std::ios_base::openmode mode) {
#ifdef _WIN32
    return std::fstream(p.wstring(), mode);
#else
    return std::fstream(p.string(), mode);
#endif
}

// 载入目录持久化排序规格（主线程）：缺失/损坏/非法值 → 保持现值（默认名称升序）
void ImageList::loadDirSortSpec(const fs::path& dir) {
    if (dir.empty()) return;
    std::fstream ifs = openSpecFile(dirSortSpecPath(dir), std::ios::in);
    if (!ifs.is_open()) return;
    try {
        json j = json::parse(ifs);
        int mode = j.value("sortMode", 0);
        bool asc = j.value("sortAscending", true);
        if (mode < 0 || mode > (int)SortMode::Size) mode = 0;
        m_sortMode = mode;
        m_sortAscending = asc;
        if (m_list) {
            m_list->sortMode.store(mode, std::memory_order_relaxed);
            m_list->sortAsc.store(asc, std::memory_order_relaxed);
        }
        dbgPrint("[ImageList] dir sort spec loaded: mode=%d asc=%d (%s)\n",
                 mode, asc ? 1 : 0, pathToUtf8(dir).c_str());
    } catch (const std::exception& e) {
        dbgPrint("[ImageList] dir sort spec parse failed: %s\n", e.what());
    }
}

// 落盘当前排序规格（主线程）：合并既有键，只覆盖 sortMode/sortAscending；
// 只读卷/无权限 → 失败仅记日志（不影响本次会话排序）
void ImageList::saveDirSortSpec() const {
    if (m_dir.empty()) return;
    fccEnsureHiddenDir(m_dir / ".fcc_cache");
    json j = json::object();
    std::fstream ifs = openSpecFile(dirSortSpecPath(m_dir), std::ios::in);
    if (ifs.is_open()) {
        try {
            json old = json::parse(ifs);
            if (old.is_object()) j = old;
        } catch (const json::exception& e) {
            LOGW("[ImageList] saveDirSortSpec 旧排序spec损坏(覆盖重建): %s\n", e.what());
        } catch (const std::exception& e) {
            LOGW("[ImageList] saveDirSortSpec 读旧spec异常: %s\n", e.what());
        } catch (...) {
            LOGW("[ImageList] saveDirSortSpec 读旧spec未知异常(覆盖重建)\n");
        }
    }
    j["sortMode"] = m_sortMode;
    j["sortAscending"] = m_sortAscending;
    // P7: 落章 version(缺失/损坏才写, 未来更高版本不降级)
    if (!j.contains("version") || !j["version"].is_number_integer() ||
        j["version"].get<int>() < kDirSortSpecVersion)
        j["version"] = kDirSortSpecVersion;
    std::fstream ofs = openSpecFile(dirSortSpecPath(m_dir), std::ios::out | std::ios::trunc);
    if (!ofs.is_open()) {
        dbgPrint("[ImageList] dir sort spec write failed: %s\n",
                 pathToUtf8(m_dir).c_str());
        return;
    }
    ofs << j.dump(2);
    ofs.flush();
}

// entry()/source() 越界访问诊断 — 全进程限流(仅前8次), 定位越界调用方。
// 出现即说明有调用方在列表空/重排瞬态使用了残留索引(典型: currentIndex()==0 但
// entries 已被 pollAsyncSort 清空) — 越界时回退安全空条目。
void ImageList::entryOobDiag(int idx) const {
    static std::atomic<int> s_oobCount{0};
    if (s_oobCount.fetch_add(1, std::memory_order_relaxed) < 8)
        dbgPrint("[ImageList] OOB访问回退: idx=%d size=%zu current=%d "
                 "(调用方越界, 返回空条目 — 请修复调用方!)\n",
                 idx, entries.size(), currentIdx);
}

// source 串 → (物理路径, 页号): "#pN" 只在扩展名之后且其后为纯数字才算页键
// (文件名含 '#' 的普通条目/内嵌封面 "song.mp3#Cover 1" 不误判)。
// 凡拿 source 串做文件IO/扩展名分派/文档探测处必须先剥离(声明见 image_list.h)。
bool splitSourcePageKey(const std::string& source, std::string& realPath, int& page) {
    realPath = source;
    page = -1;
    auto dot = source.find_last_of('.');
    if (dot == std::string::npos) return false;
    auto hp = source.find("#p", dot);
    if (hp == std::string::npos) return false;
    size_t i = hp + 2;
    while (i < source.size() && source[i] >= '0' && source[i] <= '9') i++;
    if (i == hp + 2 || i != source.size()) return false;
    page = atoi(source.c_str() + hp + 2);
    realPath.resize(hp);
    return true;
}

#ifdef _WIN32
// Normalize for path equality: absolute, lowercase, '\\', no trailing slash.
// (#2678) 纯词法归一(零文件系统访问) — 旧版 fs::weakly_canonical 逐组件stat:
// 扫描线程每发现文件就发布全量快照, 主线程 pollAsyncSort 每轮对全部条目重算
// key = O(n²)次stat, HDD大目录(2183条)实测主线程停顿5.4s(首帧pre段被饿=出图
// 慢真凶之一)。词法归一(absolute仅相对路径拼cwd + lexically_normal消./..)对
// "已绝对+无符号链接"路径(扫描器枚举/CLI展开路径)与canonical等价。
static std::wstring normPathKey(const fs::path& p) {
    std::error_code ec;
    fs::path abs = p.is_relative() ? fs::absolute(p, ec) : p;
    if (ec) abs = p;
    std::wstring s = abs.lexically_normal().native();
    for (auto& c : s) {
        if (c == L'/') c = L'\\';
        else c = (wchar_t)towlower(c);
    }
    while (s.size() > 3 && (s.back() == L'\\' || s.back() == L'/')) s.pop_back();
    return s;
}

// ---- 多页文件逐页虚拟条目 (#pN) ----
// 多页文件在列表中展开为 N 个条目(path=物理路径, page=真实页号), 导航/预览条/
// 信息栏全部按普通条目工作(零格式知识); 解码/缓存键由调用方以 "#pN" 后缀唯一化。
// 页号来源: 插件多页格式(PDF/TIFF…) = page_count → 0..N-1; 原生 .fcc(FCP容器)
// = 图层归属属性 fcc_page(#2944, #3002风主令逐页看图) — 页号可含空洞, 列表按
// 升序去重的真实页号展开(空洞=该页无层, 不存在条目)。
// 查询结果按物理路径缓存(每文件只问一次)。

static std::string extLowerOf(const fs::path& p) {
    std::string s = pathToUtf8(p.extension());
    for (auto& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

static std::mutex s_pageListMu;
static std::unordered_map<std::string, std::vector<int>> s_pageListCache;

// 该文件的逐页页号列表(升序); 空 = 普通单条目(非多页/无页结构/查询失败)。
// 仅缓存非空结果(失败如启动早期插件未就绪 → 允许重试)。
static std::vector<int> pageListForFile(const fs::path& p) {
    std::string key = pathToUtf8(p);
    {
        std::lock_guard<std::mutex> lk(s_pageListMu);
        auto it = s_pageListCache.find(key);
        if (it != s_pageListCache.end()) return it->second;
    }
    extern bool isPluginImageFormat(const std::string& ext);
    std::string ext = extLowerOf(p);
    std::vector<int> pages;
    try {
        if (ext == ".fcc") {
            fcp::viewerPageList(key, pages);
        } else if (!ext.empty() && isPluginImageFormat(ext)) {
            int n = plugins().getPageCountForPath(key.c_str());
            for (int i = 0; i < n; i++) pages.push_back(i);
        }
    } catch (...) {
        pages.clear();
    }
    dbgPrint("[ImageList][pg] pageListForFile: %s ext=[%s] pages=%zu\n",
             key.c_str(), ext.c_str(), pages.size());
    if (!pages.empty()) {
        std::lock_guard<std::mutex> lk(s_pageListMu);
        s_pageListCache[key] = pages;
    }
    return pages;
}

// 展开一个物理文件到条目容器: 多页→N条(page=真实页号), 普通→1条(page=-1)
static void appendEntriesForFile(std::vector<ImageEntry>& outEntries,
                                  std::vector<std::string>& outSources,
                                  const fs::path& file) {
    std::error_code ec;
    fs::path abs = file.is_relative() ? fs::absolute(file, ec) : file;
    if (ec) abs = file;
    std::vector<int> pages = pageListForFile(file);
    dbgPrint("[ImageList][pg] appendEntries: %s ext=[%s] pages=%zu\n",
             pathToUtf8(file.filename()).c_str(), extLowerOf(file).c_str(), pages.size());
    if (pages.size() >= 2) {
        std::string base = pathToUtf8(abs);
        for (int pg : pages) {
            ImageEntry e;
            e.path = file;
            e.page = pg;
            outEntries.push_back(std::move(e));
            // source 串带 #pN 页键: v.currentSource/旋转/翻转/缓存/纹理键逐页唯一,
            // 同文件翻页不被"同图幂等"吞掉; 解码层剥后缀按页取内容
            outSources.push_back(base + "#p" + std::to_string(pg));
        }
    } else {
        ImageEntry e;
        e.path = file;
        outEntries.push_back(std::move(e));
        outSources.push_back(pathToUtf8(abs));
    }
}

// 与资源管理器「名称」列相同：StrCmpLogicalW 自然序（img2 < img10）
static int logicalPathCompare(const fs::path& a, const fs::path& b) {
    int cmp = StrCmpLogicalW(a.filename().c_str(), b.filename().c_str());
    if (cmp != 0) return cmp < 0 ? -1 : 1;
    cmp = StrCmpLogicalW(a.c_str(), b.c_str());
    return cmp < 0 ? -1 : (cmp > 0 ? 1 : 0);
}
static bool logicalPathLess(const fs::path& a, const fs::path& b) {
    return logicalPathCompare(a, b) < 0;
}
#else
static int logicalPathCompare(const fs::path& a, const fs::path& b) {
    int c = a.filename().native().compare(b.filename().native());
    if (c != 0) return c < 0 ? -1 : 1;
    c = a.native().compare(b.native());
    return c < 0 ? -1 : (c > 0 ? 1 : 0);
}
static bool logicalPathLess(const fs::path& a, const fs::path& b) {
    return logicalPathCompare(a, b) < 0;
}
#endif

// ── 多模式排序（#12470 预览条右键「排序」）───────────────────────────────
// 主键按方向（asc/ascend 或降序），次键恒为名称自然序升序（Explorer 行为）。
// stat 失败（虚拟路径/网络抖动）按 0 处理，排序内部自洽即可。
static int64_t fileMtimeSec(const fs::path& p) {
    std::error_code ec;
    auto t = fs::last_write_time(p, ec);
    if (ec) return 0;
    using namespace std::chrono;
    return duration_cast<seconds>(t.time_since_epoch()).count();
}
static uintmax_t fileSizeOr0(const fs::path& p) {
    std::error_code ec;
    uintmax_t s = fs::file_size(p, ec);
    return ec ? (uintmax_t)0 : s;
}

// decorate-sort-undecorate：时间/大小模式每文件仅 stat 一次（N 次而非
// O(N·logN) 次比较器内 stat — 冷缓存/网络目录下差距是秒级到分钟级）；
// 类型模式扩展名小写预计算（"JPG"与"jpg"同组，与 Explorer 一致）。
static void sortBySpec(std::vector<fs::path>& files, int mode, bool asc) {
    if (files.size() <= 1) return;
    struct Keyed {
        fs::path path;
        std::wstring extL;
        int64_t mtime = 0;
        uintmax_t size = 0;
    };
    const bool needTime = mode == (int)ImageList::SortMode::Time;
    const bool needSize = mode == (int)ImageList::SortMode::Size;
    const bool needExt  = mode == (int)ImageList::SortMode::Type;
    std::vector<Keyed> keyed;
    keyed.reserve(files.size());
    for (auto& p : files) {
        Keyed k;
        k.path = std::move(p);
        if (needTime) k.mtime = fileMtimeSec(k.path);
        if (needSize) k.size = fileSizeOr0(k.path);
        if (needExt) {
            k.extL = k.path.extension().native();
            for (auto& c : k.extL) c = (wchar_t)towlower(c);
        }
        keyed.push_back(std::move(k));
    }
    std::sort(keyed.begin(), keyed.end(), [&](const Keyed& a, const Keyed& b) {
        switch (mode) {
        case (int)ImageList::SortMode::Time:
            if (a.mtime != b.mtime) return asc ? a.mtime < b.mtime : a.mtime > b.mtime;
            break;
        case (int)ImageList::SortMode::Type: {
            int c = a.extL.compare(b.extL);
            if (c != 0) return asc ? c < 0 : c > 0;
            break;
        }
        case (int)ImageList::SortMode::Size:
            if (a.size != b.size) return asc ? a.size < b.size : a.size > b.size;
            break;
        default: {  // Name：整键比较器直接按方向
            int c = logicalPathCompare(a.path, b.path);
            return asc ? c < 0 : c > 0;
        }
        }
        return logicalPathLess(a.path, b.path);  // 次键恒名称升序
    });
    for (size_t i = 0; i < keyed.size(); ++i) files[i] = std::move(keyed[i].path);
}

static void sortProvisionalFast(std::vector<fs::path>& files, int mode, bool asc) {
    sortBySpec(files, mode, asc);
}

// UTF-8 字符串 → fs::path：由 str_convert.h 的 fcc::utf8ToPath 提供
// （image_list.h 中的声明改为包含 str_convert.h，见该文件）。

// Internal files/dirs created by fcc that should never appear in the image list.
// Matches: .fcc_cover_* (LEGACY video covers, v≤9 — kept only so old files stay
// hidden while waiting for one-time migration into .fcc_cache), .fcc.json,
// .icc.json, fcc.jpg, .fcc_cache/ (split configs + video/music thumbnail cache
// + video covers)
static bool isInternalFccFile(const fs::path& p) {
    std::string name = pathToUtf8(p.filename());
    if (name.empty()) return false;
    // .fcc_cache directory (split config files + cover thumbnails)
    if (name == ".fcc_cache") return true;
    if (name.size() >= 5 && name[0] == '.' &&
        (name.rfind(".fcc_", 0) == 0 || name == ".fcc.json" || name == ".icc.json"))
        return true;
    if (name == "fcc.jpg") return true;
    return false;
}

static const char* imageExtensions[] = {
    ".jpg", ".jpeg", ".png", ".gif", ".webp", ".avif", ".bmp", ".tga", ".tif", ".tiff",
    ".ico", ".svg", ".pcx",
    ".cur", ".ani", ".xcur",
    ".ora", ".fcc",
    ".psd", ".psb", // Photoshop 图层文档(psd_sdk: 图层级加载/编辑)
    ".fbx", // FBX 3D 模型（内置软渲染播放器）
    ".glb", ".gltf", // glb/glTF 3D 模型（fastgltf, 走 FBX 查看管线）
    // RAW 数码底片（LibRaw; 与 file_association.cpp kImageExts / raw_codec.cpp 同步）
    ".crw", ".cr2", ".cr3", ".nef", ".nrw", ".arw", ".srf", ".sr2", ".dng",
    ".raf", ".orf", ".rw2", ".raw", ".pef", ".ptx", ".kdc", ".dcr", ".mrw",
    ".srw", ".x3f", ".erf", ".3fr", ".fff", ".iiq", ".rwl", ".mos"
};

static const char* videoExtensions[] = {
    ".mp4", ".mkv", ".avi", ".mov", ".wmv", ".flv", ".webm", ".m4v", ".mpg",
    ".mpeg", ".ts", ".m2ts", ".3gp", ".vob", ".ogv", ".mts"
};
static constexpr int numVideoExtensions = sizeof(videoExtensions) / sizeof(videoExtensions[0]);

static const char* musicExtensions[] = {
    ".mp3", ".flac", ".wav", ".ogg", ".oga", ".m4a", ".aac", ".opus",
    ".wma", ".ape", ".mka", ".aiff", ".aif", ".amr", ".mid", ".midi",
    ".ac3", ".dts", ".alac", ".caf", ".cue"
};
static constexpr int numMusicExtensions = sizeof(musicExtensions) / sizeof(musicExtensions[0]);

static constexpr int numImageExtensions = sizeof(imageExtensions) / sizeof(imageExtensions[0]);

// 默认 true（向后兼容：MPV可用时视频视为图片加入列表）
bool ImageList::s_includeVideos = true;
bool ImageList::s_includeMusic = false;
bool ImageList::s_musicOnly = false;
bool ImageList::s_clothOnlyImages = false;

// 捕获构造线程为属主线程（g_viewer 全局于主线程构造 — 排序重排等
// 列表变更仅属主线程直接执行, 其余线程经 setSortMode 延迟请求）
ImageList::ImageList() : m_ownerTid(std::this_thread::get_id()) {}

bool ImageList::isClothEligible(const fs::path& p) {
    if (isVideoFile(p) || isMusicFile(p)) return false;
    std::string ext = p.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    // 动图走视频管线，无全图布料
    if (ext == ".gif") return false;
    // FBX 3D 模型纹理是软渲染产物, 不参与全图布料物理
    // glb/glTF 同理
    if (ext == ".fbx" || ext == ".glb" || ext == ".gltf") return false;
    // 内嵌图 / 静止图扩展名
    for (int i = 0; i < numImageExtensions; ++i) {
        if (ext == imageExtensions[i]) return true;
    }
    extern bool isPluginImageFormat(const std::string& ext);
    if (isPluginImageFormat(ext)) return true;
    std::string s = pathToUtf8(p);
    if (s.substr(0, 10) == "embedded:/") return true;
    return false;
}

bool ImageList::isImageFile(const fs::path& p) {
    std::string ext = p.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    // 音乐独占模式：仅接受音乐文件
    if (s_musicOnly) {
        for (int i = 0; i < numMusicExtensions; ++i) {
            if (ext == musicExtensions[i]) return true;
        }
        return false;
    }
    // --always-clothes: 严格只收可做全图布料的静止图
    if (s_clothOnlyImages)
        return isClothEligible(p);
    for (int i = 0; i < numImageExtensions; ++i) {
        if (ext == imageExtensions[i]) return true;
    }
    // Check plugin-registered file formats
    {
        extern bool isPluginImageFormat(const std::string& ext);
        if (isPluginImageFormat(ext)) return true;
    }
    if (!s_includeVideos) return false;  // MPV不可用时排除视频
    for (int i = 0; i < numVideoExtensions; ++i) {
        if (ext == videoExtensions[i]) return true;
    }
    if (!s_includeMusic) return false;  // 音乐文件按需加入列表
    for (int i = 0; i < numMusicExtensions; ++i) {
        if (ext == musicExtensions[i]) return true;
    }
    return false;
}

bool ImageList::isMusicFile(const fs::path& p) {
    std::string ext = p.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    for (int i = 0; i < numMusicExtensions; ++i) {
        if (ext == musicExtensions[i]) return true;
    }
    return false;
}

bool ImageList::isVideoFile(const fs::path& p) {
    std::string ext = p.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    for (int i = 0; i < numVideoExtensions; ++i) {
        if (ext == videoExtensions[i]) return true;
    }
    return false;
}

// FBX 3D 模型 — 已列于 imageExtensions（列表收录）, 但缩略图管线
// 需单独识别（thumbWorker 走 renderFbxThumbnail 软渲染而非图像解码）
// 含 glb/glTF（loadFbxScene 按扩展名分发 fastgltf 加载器）
bool ImageList::isFbxFile(const fs::path& p) {
    std::string ext = p.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return ext == ".fbx" || ext == ".glb" || ext == ".gltf";
}

void ImageList::buildSingle(const fs::path& inputPath) {
    cancelAsyncList();
    entries.clear();
    sources.clear();
    currentIdx = 0;

    ImageEntry e;
    e.path = inputPath;
    entries.push_back(e);
    sources.push_back(pathToUtf8(fs::absolute(inputPath)));

    // 虚拟路径（embedded://）保持原样
    std::string s = pathToUtf8(inputPath);
    if (s.substr(0, 10) == "embedded:/") {
        sources.back() = s;
        m_dir.clear();      // 虚拟路径无目录归属 → 不持久化排序
        return;
    }
    m_dir = inputPath.parent_path();
    loadDirSortSpec(m_dir);  // 同目录上次排序沿用（后续 addFile 也按此序插入）
}

// (#2923) 条目快照: 拷贝 (source 含 #pN 页键, 页号) + 当前索引。
// 主线程调用(宿主 v49 get_viewer_entries 经 mainThreadSync 路由)。
std::vector<ImageList::EntryInfo> ImageList::snapshotEntries(
    int* outCurrentIdx) const {
    std::vector<EntryInfo> out;
    out.reserve(entries.size());
    const size_t n = sources.size() < entries.size() ? sources.size()
                                                     : entries.size();
    for (size_t i = 0; i < n; ++i)
        out.push_back({sources[i], entries[i].page});
    if (outCurrentIdx) *outCurrentIdx = currentIdx;
    return out;
}

void ImageList::build(const fs::path& inputPath) {
    cancelAsyncList();
    entries.clear();
    sources.clear();
    currentIdx = 0;

    fs::path scanDir;
    fs::path seed;

    if (fs::is_directory(inputPath)) {
        scanDir = inputPath;
        // 主线程只取一张用于立刻显示，不扫全目录
        std::error_code ec;
        for (fs::directory_iterator it(inputPath, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code fec;
            if (it->is_regular_file(fec) && !fec && isImageFile(it->path())
                && !isInternalFccFile(it->path())) {
                seed = it->path();
                break;
            }
        }
    } else if (fs::exists(inputPath) && isImageFile(inputPath)) {
        seed = inputPath;
        scanDir = inputPath.parent_path();
    }

    if (seed.empty()) {
        m_dir.clear();
        return;
    }

    m_dir = scanDir;
    loadDirSortSpec(m_dir);  // 目录持久化排序 → 后台扫描按此规格排序

    // 多页插件格式 → 逐页虚拟条目(首图=第0页, 与后台扫描展开语义一致)
    appendEntriesForFile(entries, sources, seed);
    currentIdx = 0;

    if (fs::is_directory(scanDir))
        startAsyncScanAndSort(std::move(scanDir));
}

ImageList::~ImageList() {
    cancelAsyncList();
    if (m_listThread.joinable())
        m_listThread.join();
}

void ImageList::cancelAsyncList() {
    if (!m_list) return;
    m_list->gen.fetch_add(1, std::memory_order_relaxed);
    m_list->ready.store(false, std::memory_order_relaxed);
    // 旧扫描线程 gen 已失效不会清此标志（其发布段 gen 校验失败即返回）；
    // 新扫描启动时会重新置位。
    m_list->scanning.store(false, std::memory_order_relaxed);
}

void ImageList::startAsyncScanAndSort(fs::path dir) {
    if (!m_list) return;

    const uint64_t gen = m_list->gen.fetch_add(1, std::memory_order_relaxed) + 1;
    m_list->ready.store(false, std::memory_order_relaxed);
    m_list->scanning.store(true, std::memory_order_relaxed);

    auto state = m_list;
    if (m_listThread.joinable())
        m_listThread.detach();

    m_listThread = std::thread([state, dir = std::move(dir), gen]() mutable {
        std::vector<fs::path> files;
        std::error_code ec;
        for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code fec;
            if (it->is_regular_file(fec) && !fec && ImageList::isImageFile(it->path())
                && !isInternalFccFile(it->path())) {
                files.push_back(it->path());
                // (#2345风主令) 扫描期间增量同步列表(枚举序快照, 全目录扫完后
                // 排序的最终快照覆盖): 启动WARP期换图立刻有真实邻居(此前等全
                // 目录扫描+排序完才Applied, 大目录~1s窗口内换图换回自己="无
                // 反应")。pollAsyncSort按key幂等合并+按当前路径对齐索引, 主线程
                // poll应用(dx11WaitDevice泵/主循环)。
                // (#2678) 发布节流: 每发现kPublishBatch个文件发布一次全量快照
                // — 旧版逐文件发布, 主线程每轮poll对全部条目O(n)合并 = O(n²)
                // (2183文件目录实测主线程累计停顿5.4s, 首帧pre段被饿); 节流后
                // 发布轮次÷32, 邻居可见性延迟仅数十ms(扫描32文件耗时)。
                constexpr size_t kPublishBatch = 32;
                if (files.size() % kPublishBatch == 0 &&
                    gen == state->gen.load(std::memory_order_acquire)) {
                    std::lock_guard<std::mutex> lk(state->mu);
                    if (gen == state->gen.load(std::memory_order_relaxed)) {
                        state->pending = files;   // 全量快照(含刚发现的文件)
                        state->ready.store(true, std::memory_order_release);
                    }
                }
            }
        }
        // 排序时读取最新 spec（用户可能在扫描中切换排序模式）；
        // 按 GetDisplayName×N 极慢且无必要，名称逻辑序即 Explorer 项序。
        sortBySpec(files, state->sortMode.load(std::memory_order_relaxed),
                   state->sortAsc.load(std::memory_order_relaxed));
        dbgPrint("[ImageList] Async scan done (%zu files)\n", files.size());
        std::lock_guard<std::mutex> lk(state->mu);
        if (gen != state->gen.load(std::memory_order_relaxed))
            return;  // 已被取消/取代 — scanning 由新持有者管理
        state->pending = std::move(files);
        state->ready.store(true, std::memory_order_release);
        state->scanning.store(false, std::memory_order_release);
    });
    dbgPrint("[ImageList] Directory scan started async\n");
}

void ImageList::startAsyncSortOnly(fs::path dir, std::vector<fs::path> files) {
    if (files.size() <= 1 || !m_list) return;

    const uint64_t gen = m_list->gen.fetch_add(1, std::memory_order_relaxed) + 1;
    m_list->ready.store(false, std::memory_order_relaxed);

    auto state = m_list;
    const size_t nFiles = files.size();
    if (m_listThread.joinable())
        m_listThread.detach();

    m_listThread = std::thread([state, dir = std::move(dir), files = std::move(files), gen]() mutable {
        // 排序时读最新 spec：排序在途时切换模式，无需再 bump gen 重排
        sortBySpec(files, state->sortMode.load(std::memory_order_relaxed),
                   state->sortAsc.load(std::memory_order_relaxed));
        std::lock_guard<std::mutex> lk(state->mu);
        if (gen != state->gen.load(std::memory_order_relaxed))
            return;
        state->pending = std::move(files);
        state->ready.store(true, std::memory_order_release);
    });
    dbgPrint("[ImageList] Explorer sort started async (%zu files)\n", nFiles);
}

// (#12470) 设置排序模式并重排。当前项按路径锚定（applyPaths），下标更新后
// 胶片条/图片预读(preloadOrder)/视频预读(cur±1)/导航全部跟随新序。
// 非属主线程调用转为请求，由主线程 pollAsyncSort 下一帧应用（同
// navigate_to 的 deferredNavigateAbs 模式）— API 对任意线程安全。
void ImageList::setSortMode(int mode, bool ascending) {
    if (mode < 0 || mode > (int)SortMode::Size) return;
    if (std::this_thread::get_id() != m_ownerTid) {
        m_reqSortMode.store(mode, std::memory_order_relaxed);
        m_reqSortAsc.store(ascending, std::memory_order_relaxed);
        return;
    }
    applySortMode(mode, ascending);
}

void ImageList::applySortMode(int mode, bool ascending) {
    if (mode == m_sortMode && ascending == m_sortAscending) return;
    m_sortMode = mode;
    m_sortAscending = ascending;
    saveDirSortSpec();  // 目录级持久化：同目录下次打开沿用此排序
    if (!m_list) return;
    m_list->sortMode.store(mode, std::memory_order_relaxed);
    m_list->sortAsc.store(ascending, std::memory_order_relaxed);
    if (m_list->scanning.load(std::memory_order_acquire)) {
        // 目录扫描进行中：后台线程最终排序读取最新 spec，完成即按新序应用；
        // 不打断扫描（sort-only 的 gen bump 会丢弃扫描尚未发布的文件发现）。
        return;
    }
    if (entries.size() <= 1) return;
    std::vector<fs::path> paths;
    paths.reserve(entries.size());
    for (auto& e : entries) paths.push_back(e.path);
    startAsyncSortOnly(fs::path(), std::move(paths));
}

bool ImageList::applyPaths(const std::vector<fs::path>& paths) {
    if (paths.empty()) return false;

    struct Held {
        ImageEntry entry;
        std::string source;
    };

    // 条目唯一键: 物理路径归一化 + 多页虚拟条目追加 "#pN" 页后缀 —
    // 同文件不同页各自成条目(缓存/去重/锚点定位同键语义)。
    auto entryKey = [](const ImageEntry& e) {
        std::wstring key = normPathKey(e.path);
        if (e.page >= 0) {
            key += L"#p";
            key += std::to_wstring(e.page);
        }
        return key;
    };

    std::wstring curKey;
    if (currentIdx >= 0 && currentIdx < (int)entries.size())
        curKey = entryKey(entries[currentIdx]);

    std::vector<std::wstring> oldKeys;
    oldKeys.reserve(entries.size());
    std::unordered_map<std::wstring, Held> byKey;
    byKey.reserve(entries.size() * 2);
    for (int i = 0; i < (int)entries.size(); ++i) {
        std::wstring key = entryKey(entries[i]);
        oldKeys.push_back(key);
        Held h;
        h.entry = std::move(entries[i]);
        h.source = std::move(sources[i]);
        byKey.emplace(std::move(key), std::move(h));
    }

    std::vector<ImageEntry> newEntries;
    std::vector<std::string> newSources;
    newEntries.reserve(paths.size() + 1);
    newSources.reserve(paths.size() + 1);
    int newCurrent = 0;
    bool sawCurrent = false;
    std::vector<std::wstring> newKeys;
    newKeys.reserve(paths.size() + 1);
    std::unordered_set<std::wstring> newKeySet;

    auto appendOne = [&](const fs::path& p, int page) {
        std::wstring key = normPathKey(p);
        if (page >= 0) {
            key += L"#p";
            key += std::to_wstring(page);
        }
        if (!newKeySet.insert(key).second) return;  // (path,page) 去重
        auto it = byKey.find(key);
        if (it != byKey.end()) {
            newEntries.push_back(std::move(it->second.entry));
            newSources.push_back(std::move(it->second.source));
            byKey.erase(it);
        } else {
            ImageEntry e;
            e.path = p;
            e.page = page;
            newEntries.push_back(std::move(e));
            // (#2678) 扫描枚举路径本已绝对 — 仅相对路径才 absolute(免无谓调用);
            // 虚拟页条目 source 带 #pN 页键(与 appendEntriesForFile 同语义)
            std::error_code aec;
            fs::path abs = p.is_relative() ? fs::absolute(p, aec) : p;
            std::string src = pathToUtf8(abs);
            if (page >= 0) src += "#p" + std::to_string(page);
            newSources.push_back(std::move(src));
        }
        if (!curKey.empty() && key == curKey) {
            newCurrent = (int)newEntries.size() - 1;
            sawCurrent = true;
        }
        newKeys.push_back(std::move(key));
    };

    // 多页文件(插件格式/原生.fcc)展开为逐页条目; 普通文件单条目(page=-1)
    for (const auto& p : paths) {
        std::vector<int> pages = pageListForFile(p);
        dbgPrint("[ImageList][pg] applyPaths expand: %s ext=[%s] pages=%zu\n",
                 pathToUtf8(p.filename()).c_str(), extLowerOf(p).c_str(), pages.size());
        if (pages.size() >= 2) {
            for (int pg : pages) appendOne(p, pg);
        } else {
            appendOne(p, -1);
        }
    }

    // 当前文件若不在扫描结果中，插到开头以免丢锚点
    if (!curKey.empty() && !sawCurrent) {
        auto it = byKey.find(curKey);
        if (it != byKey.end()) {
            newEntries.insert(newEntries.begin(), std::move(it->second.entry));
            newSources.insert(newSources.begin(), std::move(it->second.source));
            newKeys.insert(newKeys.begin(), curKey);
            byKey.erase(it);
            newCurrent = 0;
            sawCurrent = true;
        }
    }

    if (newEntries.empty()) {
        entries.clear();
        sources.clear();
        currentIdx = 0;
        return true;
    }

    int finalCurrent = sawCurrent ? newCurrent : 0;
    if (finalCurrent < 0 || finalCurrent >= (int)newEntries.size())
        finalCurrent = 0;

    const bool sameOrder = (oldKeys == newKeys);
    entries = std::move(newEntries);
    sources = std::move(newSources);
    if (sameOrder && finalCurrent == currentIdx) {
        currentIdx = finalCurrent;
        return false;
    }
    currentIdx = finalCurrent;
    return true;
}

bool ImageList::pollAsyncSort() {
    // 主线程消费跨线程排序请求（debug-server lua worker 等入口）
    if (std::this_thread::get_id() == m_ownerTid) {
        int req = m_reqSortMode.exchange(-1, std::memory_order_acq_rel);
        if (req >= 0) applySortMode(req, m_reqSortAsc.load(std::memory_order_relaxed));
    }
    if (!m_list || !m_list->ready.load(std::memory_order_acquire))
        return false;

    std::vector<fs::path> ordered;
    {
        std::lock_guard<std::mutex> lk(m_list->mu);
        if (!m_list->ready.exchange(false, std::memory_order_acq_rel))
            return false;
        ordered = std::move(m_list->pending);
    }

    if (ordered.empty())
        return false;

    if (applyPaths(ordered)) {
        dbgPrint("[ImageList] Applied async list (%zu files, current=%d)\n",
                 entries.size(), currentIdx);
        return true;
    }
    return false;
}

int ImageList::setCurrentIndex(int idx) {
    if (entries.empty()) return 0;
    int n = (int)entries.size();
    currentIdx = ((idx % n) + n) % n;
    return currentIdx;
}

int ImageList::nextIndex(int direction) const {
    if (entries.empty()) return 0;
    int n = (int)entries.size();
    long long refPixels = 0;
    if (currentIdx >= 0 && currentIdx < n && entries[currentIdx].loaded && !entries[currentIdx].loadFailed) {
        refPixels = (long long)entries[currentIdx].naturalW * entries[currentIdx].naturalH;
    }

    int idx = ((currentIdx + direction) % n + n) % n;
    for (int tried = 0; tried < n; ++tried) {
        if (idx == currentIdx) return idx; // 循环回来了
        const auto& e = entries[idx];
        if (e.loadFailed) {
            // 跳过加载失败的
        } else if (e.loaded && refPixels > 0) {
            long long pixels = (long long)e.naturalW * e.naturalH;
            if (pixels < (long long)(refPixels * g_config.smallImageSkipRatio)) {
                // 太小了，跳过
            } else {
                return idx;
            }
        } else {
            // 尺寸未知，包含它
            return idx;
        }
        idx = ((idx + direction) % n + n) % n;
    }
    return currentIdx;
}

void ImageList::setDimensions(int idx, int w, int h) {
    if (idx < 0 || idx >= (int)entries.size()) return;
    entries[idx].naturalW = w;
    entries[idx].naturalH = h;
    entries[idx].loaded = true;
}

bool ImageList::isSmall(int idx, long long refPixels) const {
    if (idx < 0 || idx >= (int)entries.size()) return false;
    if (!entries[idx].loaded || entries[idx].loadFailed) return false;
    long long pixels = (long long)entries[idx].naturalW * entries[idx].naturalH;
    return pixels < (long long)(refPixels * g_config.smallImageSkipRatio);
}

std::vector<int> ImageList::preloadOrder(int maxCount) const {
    std::vector<int> result;
    if (entries.empty()) return result;
    int n = (int)entries.size();
    maxCount = std::min(maxCount, n);

    // 按距离 currentIdx 的循环距离排序
    // 优先级：两个方向距离1，然后距离2，依此类推
    for (int d = 1; d <= maxCount / 2 + 1 && (int)result.size() < maxCount; ++d) {
        int next = ((currentIdx + d) % n + n) % n;
        int prev = ((currentIdx - d) % n + n) % n;
        result.push_back(next);
        if ((int)result.size() < maxCount && prev != next)
            result.push_back(prev);
    }

    if ((int)result.size() > maxCount)
        result.resize(maxCount);
    return result;
}

int ImageList::removeAt(int idx) {
    if (entries.empty() || idx < 0 || idx >= (int)entries.size()) return currentIdx;
    entries.erase(entries.begin() + idx);
    sources.erase(sources.begin() + idx);
    if (entries.empty()) {
        currentIdx = 0;
        return 0;
    }
    // 调整当前索引
    if (idx < currentIdx) {
        currentIdx--;
    } else if (idx == currentIdx) {
        if (currentIdx >= (int)entries.size())
            currentIdx = 0;  // 回绕
    }
    return currentIdx;
}

// 文件改名(磁盘已重命名后调用): 原位更新条目路径与源字符串,
// 保持索引/尺寸等状态不变(与 removeAt+addFile 重排队不同 —
// 改名不应引起列表重排/当前索引漂移)
void ImageList::renameAt(int idx, const fs::path& newPath) {
    if (idx < 0 || idx >= (int)entries.size()) return;
    std::error_code ec;
    entries[idx].path = newPath;
    if (idx < (int)sources.size())
        sources[idx] = pathToUtf8(fs::absolute(newPath, ec));
}

// ============================================================================
// v4: Incremental add of plugin-supported files from directory
// ============================================================================
bool ImageList::contains(const fs::path& p) const {
    auto absP = fs::absolute(p);
    for (const auto& e : entries) {
        if (fs::absolute(e.path) == absP) return true;
    }
    return false;
}

static std::string extToLower(const fs::path& p) {
    std::string ext = p.extension().string();
    for (auto& c : ext) c = (char)std::tolower(c);
    return ext;
}

int ImageList::addPluginFiles(const fs::path& inputDir,
                              const std::vector<std::string>& extraExts) {
    if (extraExts.empty()) return 0;
    if (!fs::is_directory(inputDir)) return 0;

    // Build a quick lookup set for extra extensions
    std::vector<std::string> lowerExts;
    for (auto& e : extraExts) {
        std::string le = e;
        if (le.empty()) continue;
        if (le[0] != '.') le = "." + le;
        for (auto& c : le) c = (char)std::tolower(c);
        lowerExts.push_back(le);
    }

    int added = 0;
    for (const auto& entry : fs::directory_iterator(inputDir)) {
        if (!entry.is_regular_file()) continue;
        std::string ext = extToLower(entry.path());
        bool match = false;
        for (auto& le : lowerExts) {
            if (ext == le) { match = true; break; }
        }
        if (!match) continue;
        // 尊重当前列表模式（musicOnly/clothOnly/MPV 开关），与目录扫描、
        // addFile 一致：音乐模式不收图片/视频格式（如插件注册的 .webm），
        // clothOnly 不收视频/音乐，MPV 不可用时不收视频类扩展名
        if (!isImageFile(entry.path())) continue;
        if (isInternalFccFile(entry.path())) continue;  // .fcc_cache 等内部文件
        if (contains(entry.path())) continue;  // deduplicate

        // 多页插件格式 → 逐页虚拟条目
        appendEntriesForFile(entries, sources, entry.path());
        added++;
    }

    if (added > 0) {
        // 快速按当前排序 spec 重排立即生效（与后台排序同一比较器）
        std::vector<fs::path> paths;
        paths.reserve(entries.size());
        for (auto& e : entries) paths.push_back(e.path);
        sortProvisionalFast(paths, m_sortMode, m_sortAscending);
        applyPaths(paths);
        // 无条件触发异步精排（bump gen 打断在途扫描）：扫描线程的最终快照
        // 是其启动时的枚举视图，可能不含刚添加的文件 — 若让它发布，
        // applyPaths 会把不在快照里的新文件从列表中丢弃。
        startAsyncSortOnly(inputDir, std::move(paths));

        dbgPrint("[ImageList] Added %d plugin-format files from directory\n", added);
    }
    return added;
}

bool ImageList::addFile(const fs::path& p) {
    if (p.empty()) return false;
    std::error_code ec;
    if (!fs::exists(p, ec) || ec) return false;
    if (!isImageFile(p)) return false;       // 尊重 musicOnly/clothOnly/MPV 开关
    if (isInternalFccFile(p)) return false;  // .fcc_cache 等内部文件不入列表
    if (contains(p)) return false;           // 去重

    // 多页插件格式 → 逐页虚拟条目
    appendEntriesForFile(entries, sources, p);

    // 快速按当前排序 spec 重排立即生效；后台异步精排同 spec 对齐。
    // 无条件触发（bump gen 打断在途扫描）：在途扫描的最终快照可能不含
    // 该新文件，若由它发布，applyPaths 会把新文件从列表中丢弃。
    fs::path dir = p.parent_path();
    std::vector<fs::path> paths;
    paths.reserve(entries.size());
    for (auto& en : entries) paths.push_back(en.path);
    sortProvisionalFast(paths, m_sortMode, m_sortAscending);
    applyPaths(paths);
    if (fs::is_directory(dir, ec))
        startAsyncSortOnly(dir, std::move(paths));

    dbgPrint("[ImageList] Added runtime file: %s (total %zu)\n",
             pathToUtf8(p).c_str(), entries.size());
    return true;
}

// 按路径定位索引 — normPathKey归一化匹配(与contains/applyPaths同一
// 语义)。addFile存入sources的是fs::absolute(经GetFullPathNameW把'/'规范为'\'),
// 调用方若持正斜杠原串直比source(i)必然失配 → 必须走本归一化路径。
int ImageList::indexOfPath(const fs::path& p) const {
    if (p.empty() || entries.empty()) return -1;
    std::wstring key = normPathKey(p);
    int n = (int)entries.size();
#ifdef _WIN32
    for (int i = 0; i < n; i++)
        if (normPathKey(entries[i].path) == key) return i;
#else
    for (int i = 0; i < n; i++)
        if (entries[i].path == p) return i;
#endif
    return -1;
}
