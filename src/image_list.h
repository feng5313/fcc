#pragma once

#include <string>
#include <vector>
#include <unordered_map>
#include <filesystem>

namespace fs = std::filesystem;

/// UTF-8 字符串 → fs::path（MSVC 安全：通过 wchar 转换避免代码页问题）
fs::path utf8ToPath(const std::string& utf8);

struct ImageEntry {
    fs::path path;
    int naturalW = 0;
    int naturalH = 0;
    bool loaded = false;       // 尺寸已知
    bool loadFailed = false;
};

class ImageList {
public:
    // 从文件或目录路径构建列表
    // anchorFile 决定排序顺序（按距离排列）
    void build(const fs::path& inputPath);

    bool empty() const { return entries.empty(); }
    size_t size() const { return entries.size(); }

    static bool isImageFile(const fs::path& p);
    static bool isVideoFile(const fs::path& p);

    /// 控制视频文件是否视为"图片"加入列表
    /// MPV插件不可用时应设为 false
    static void setIncludeVideos(bool v) { s_includeVideos = v; }
    static bool includeVideos() { return s_includeVideos; }

    int currentIndex() const { return currentIdx; }
    int setCurrentIndex(int idx);

    // 获取上一张/下一张索引（循环环绕），跳过小图
    int nextIndex(int direction) const;

    const ImageEntry& entry(int idx) const { return entries[idx]; }
    ImageEntry& entry(int idx) { return entries[idx]; }

    const std::string& source(int idx) const { return sources[idx]; }

    // 加载后设置图像尺寸
    void setDimensions(int idx, int w, int h);

    // 检查 idx 处图片相对于参考像素数是否为"小图"
    bool isSmall(int idx, long long refPixels) const;

    // 预加载优先级列表：按从 currentIdx 循环距离排序的索引
    std::vector<int> preloadOrder(int maxCount) const;

    // 删除指定索引的条目，返回新的当前索引
    // 如果删除的是当前项，当前索引指向下一项（或回绕）
    int removeAt(int idx);

private:
    std::vector<ImageEntry> entries;
    std::vector<std::string> sources;  // EUI-NEO 图像源的绝对路径字符串
    int currentIdx = 0;
    static bool s_includeVideos;  // 默认 true（向后兼容）
};
