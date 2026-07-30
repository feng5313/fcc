#include "image_list.h"
#include "config.h"
#include "log.h"

#include <algorithm>
#include <cmath>

#ifdef _WIN32
#include <windows.h>
// MSVC下fs::path::string()返回系统代码页编码，需要转换为UTF-8
static std::string pathToUtf8(const fs::path& p) {
    std::wstring ws = p.wstring();
    if (ws.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (len <= 0) return p.string();
    std::string s(len - 1, 0);
    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, s.data(), len, nullptr, nullptr);
    return s;
}
#else
static std::string pathToUtf8(const fs::path& p) { return p.string(); }
#endif

// UTF-8 字符串 → fs::path（MSVC 用 wchar 中转；其他平台直接构造）
#ifdef _WIN32
fs::path utf8ToPath(const std::string& utf8) {
    if (utf8.empty()) return fs::path();
    int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, nullptr, 0);
    if (wlen <= 0) return fs::path();
    std::wstring ws(wlen - 1, 0);
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, ws.data(), wlen);
    return fs::path(ws);
}
#else
fs::path utf8ToPath(const std::string& utf8) { return fs::path(utf8); }
#endif

static const char* imageExtensions[] = {
    ".jpg", ".jpeg", ".png", ".gif", ".webp", ".bmp", ".tga", ".tif", ".tiff",
    ".ico", ".svg", ".pcx"
};

static const char* videoExtensions[] = {
    ".mp4", ".mkv", ".avi", ".mov", ".wmv", ".flv", ".webm", ".m4v", ".mpg",
    ".mpeg", ".ts", ".m2ts", ".3gp", ".vob", ".ogv", ".mts"
};
static constexpr int numVideoExtensions = sizeof(videoExtensions) / sizeof(videoExtensions[0]);

static const char* musicExtensions[] = {
    ".mp3", ".flac", ".wav", ".ogg", ".oga", ".m4a", ".aac", ".opus",
    ".wma", ".ape", ".mka", ".aiff", ".aif", ".amr", ".mid", ".midi",
    ".ac3", ".dts", ".alac", ".caf"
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

void ImageList::buildSingle(const fs::path& inputPath) {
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
    entries.clear();
    sources.clear();

    std::vector<fs::path> files;

    if (fs::is_directory(inputPath)) {
        for (const auto& entry : fs::directory_iterator(inputPath)) {
            if (entry.is_regular_file() && isImageFile(entry.path())) {
                files.push_back(entry.path());
            }
        }
    } else if (fs::exists(inputPath) && isImageFile(inputPath)) {
        // 单文件：尝试收集同目录所有图片，若目录不存在则仅用此文件
        fs::path dir = inputPath.parent_path();
        if (fs::is_directory(dir)) {
            for (const auto& entry : fs::directory_iterator(dir)) {
                if (entry.is_regular_file() && isImageFile(entry.path())) {
                    files.push_back(entry.path());
                }
            }
        }
        // 如果目录遍历失败或未找到图片，仅使用单个文件
        if (files.empty()) {
            files.push_back(inputPath);
        }
    }

    if (files.empty()) return;

    // 排序以确保一致的顺序
    std::sort(files.begin(), files.end());

    // 查找锚点文件（即输入文件）
    int anchorIdx = -1;
    if (fs::is_regular_file(inputPath)) {
        fs::path absInput = fs::absolute(inputPath);
        std::string b = pathToUtf8(absInput);
        std::transform(b.begin(), b.end(), b.begin(), [](unsigned char c){ return c == '/' ? '\\' : std::tolower(c); });
        for (int i = 0; i < (int)files.size(); ++i) {
            fs::path absFile = fs::absolute(files[i]);
            std::string a = pathToUtf8(absFile);
            std::transform(a.begin(), a.end(), a.begin(), [](unsigned char c){ return c == '/' ? '\\' : std::tolower(c); });
            if (a == b) {
                anchorIdx = i;
                break;
            }
        }
    }

    // 填充条目
    for (const auto& f : files) {
        ImageEntry e;
        e.path = f;
        entries.push_back(e);
        sources.push_back(pathToUtf8(fs::absolute(f)));
    }

    currentIdx = anchorIdx >= 0 ? anchorIdx : 0;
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
        if (contains(entry.path())) continue;  // deduplicate

        ImageEntry e;
        e.path = entry.path();
        entries.push_back(e);
        sources.push_back(pathToUtf8(fs::absolute(entry.path())));
        added++;
    }

    if (added > 0) {
        // Re-sort to maintain consistent ordering
        int n = (int)entries.size();
        std::vector<int> order(n);
        for (int i = 0; i < n; i++) order[i] = i;
        std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
            return entries[a].path < entries[b].path;
        });
        std::vector<ImageEntry> newEntries(n);
        std::vector<std::string> newSources(n);
        int newCurrent = 0;
        for (int i = 0; i < n; i++) {
            newEntries[i] = std::move(entries[order[i]]);
            newSources[i] = std::move(sources[order[i]]);
            if (order[i] == currentIdx) newCurrent = i;
        }
        entries = std::move(newEntries);
        sources = std::move(newSources);
        currentIdx = newCurrent;

        dbgPrint("[ImageList] Added %d plugin-format files from directory\n", added);
    }
    return added;
}
