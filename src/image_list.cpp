#include "image_list.h"
#include "config.h"
#include "log.h"

#include <algorithm>
#include <cmath>
#include <unordered_map>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#include <shlwapi.h>

#pragma comment(lib, "shlwapi.lib")
#endif

// 宽窄/路径编码转换：全局唯一定义
#include "str_convert.h"
using namespace fcc;  // pathToUtf8 / utf8ToPath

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

#ifdef _WIN32
// Normalize for path equality: absolute, lowercase, '\\', no trailing slash.
static std::wstring normPathKey(const fs::path& p) {
    std::error_code ec;
    fs::path abs = fs::weakly_canonical(p, ec);
    if (ec) abs = fs::absolute(p, ec);
    if (ec) abs = p;
    std::wstring s = abs.wstring();
    for (auto& c : s) {
        if (c == L'/') c = L'\\';
        else c = (wchar_t)towlower(c);
    }
    while (s.size() > 3 && (s.back() == L'\\' || s.back() == L'/')) s.pop_back();
    return s;
}

static bool logicalPathLess(const fs::path& a, const fs::path& b) {
    // 与资源管理器「名称」列相同：StrCmpLogicalW 自然序（img2 < img10）
    int cmp = StrCmpLogicalW(a.filename().c_str(), b.filename().c_str());
    if (cmp != 0) return cmp < 0;
    return StrCmpLogicalW(a.c_str(), b.c_str()) < 0;
}

// 按名称逻辑序即可。不必读 Explorer 窗口项序：GetDisplayName×N 极慢且无必要。
static void sortLikeFileExplorer(const fs::path&, std::vector<fs::path>& files) {
    if (files.size() <= 1) return;
    std::sort(files.begin(), files.end(), logicalPathLess);
}

static void sortProvisionalFast(std::vector<fs::path>& files) {
    sortLikeFileExplorer({}, files);
}
#else
static void sortLikeFileExplorer(const fs::path&, std::vector<fs::path>& files) {
    std::sort(files.begin(), files.end());
}

static void sortProvisionalFast(std::vector<fs::path>& files) {
    if (files.size() <= 1) return;
    std::sort(files.begin(), files.end());
}
#endif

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
    }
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

    if (seed.empty()) return;

    ImageEntry e;
    e.path = seed;
    entries.push_back(e);
    sources.push_back(pathToUtf8(fs::absolute(seed)));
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
}

void ImageList::startAsyncScanAndSort(fs::path dir) {
    if (!m_list) return;

    const uint64_t gen = m_list->gen.fetch_add(1, std::memory_order_relaxed) + 1;
    m_list->ready.store(false, std::memory_order_relaxed);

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
                // (#2345风主令) 每扫描到一个文件立即同步列表(枚举序快照,
                // 全目录扫完后排序的最终快照覆盖): 启动WARP期换图立刻有
                // 真实邻居(此前等全目录扫描+排序完才Applied, 大目录~1s窗口
                // 内换图换回自己="无反应")。pollAsyncSort按key幂等合并+按
                // 当前路径对齐索引, 主线程poll应用(dx11WaitDevice泵/主循环)。
                if (gen == state->gen.load(std::memory_order_acquire)) {
                    std::lock_guard<std::mutex> lk(state->mu);
                    if (gen == state->gen.load(std::memory_order_relaxed)) {
                        state->pending = files;   // 全量快照(含刚发现的文件)
                        state->ready.store(true, std::memory_order_release);
                    }
                }
            }
        }
        sortLikeFileExplorer(dir, files);
        dbgPrint("[ImageList] Async scan done (%zu files)\n", files.size());
        if (gen != state->gen.load(std::memory_order_acquire))
            return;
        std::lock_guard<std::mutex> lk(state->mu);
        if (gen != state->gen.load(std::memory_order_relaxed))
            return;
        state->pending = std::move(files);
        state->ready.store(true, std::memory_order_release);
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
        sortLikeFileExplorer(dir, files);
        if (gen != state->gen.load(std::memory_order_acquire))
            return;
        std::lock_guard<std::mutex> lk(state->mu);
        if (gen != state->gen.load(std::memory_order_relaxed))
            return;
        state->pending = std::move(files);
        state->ready.store(true, std::memory_order_release);
    });
    dbgPrint("[ImageList] Explorer sort started async (%zu files)\n", nFiles);
}

bool ImageList::applyPaths(const std::vector<fs::path>& paths) {
    if (paths.empty()) return false;

    struct Held {
        ImageEntry entry;
        std::string source;
    };

#ifdef _WIN32
    std::wstring curKey;
    if (currentIdx >= 0 && currentIdx < (int)entries.size())
        curKey = normPathKey(entries[currentIdx].path);
#else
    std::wstring curKey;
    if (currentIdx >= 0 && currentIdx < (int)entries.size())
        curKey = entries[currentIdx].path.wstring();
#endif

    std::vector<std::wstring> oldKeys;
    oldKeys.reserve(entries.size());
    std::unordered_map<std::wstring, Held> byKey;
    byKey.reserve(entries.size() * 2);
    for (int i = 0; i < (int)entries.size(); ++i) {
#ifdef _WIN32
        std::wstring key = normPathKey(entries[i].path);
#else
        std::wstring key = entries[i].path.wstring();
#endif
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

    auto appendPath = [&](const fs::path& p) {
#ifdef _WIN32
        std::wstring key = normPathKey(p);
#else
        std::wstring key = p.wstring();
#endif
        auto it = byKey.find(key);
        if (it != byKey.end()) {
            newEntries.push_back(std::move(it->second.entry));
            newSources.push_back(std::move(it->second.source));
            byKey.erase(it);
        } else {
            ImageEntry e;
            e.path = p;
            newEntries.push_back(std::move(e));
            newSources.push_back(pathToUtf8(fs::absolute(p)));
        }
        if (!curKey.empty() && key == curKey) {
            newCurrent = (int)newEntries.size() - 1;
            sawCurrent = true;
        }
        newKeys.push_back(std::move(key));
    };

    for (const auto& p : paths)
        appendPath(p);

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

        ImageEntry e;
        e.path = entry.path();
        entries.push_back(e);
        sources.push_back(pathToUtf8(fs::absolute(entry.path())));
        added++;
    }

    if (added > 0) {
        // 快速逻辑名重排；Explorer 视图顺序异步对齐
        std::vector<fs::path> paths;
        paths.reserve(entries.size());
        for (auto& e : entries) paths.push_back(e.path);
        sortProvisionalFast(paths);
        applyPaths(paths);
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

    ImageEntry e;
    e.path = p;
    entries.push_back(e);
    sources.push_back(pathToUtf8(fs::absolute(p, ec)));

    // 快速逻辑名重排立即生效；Explorer 精排后台异步对齐（同 addPluginFiles）
    fs::path dir = p.parent_path();
    std::vector<fs::path> paths;
    paths.reserve(entries.size());
    for (auto& en : entries) paths.push_back(en.path);
    sortProvisionalFast(paths);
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
