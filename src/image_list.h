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
    // 排序对齐该目录 Windows 资源管理器当前视图顺序；若无打开窗口则用名称自然序
    void build(const fs::path& inputPath);

    // 仅加载单个文件，不扫描同目录（用于无参数启动内嵌图片）
    void buildSingle(const fs::path& inputPath);

    bool empty() const { return entries.empty(); }
    size_t size() const { return entries.size(); }

    static bool isImageFile(const fs::path& p);
    static bool isVideoFile(const fs::path& p);
    static bool isMusicFile(const fs::path& p);

    /// 控制视频文件是否视为"图片"加入列表
    /// MPV插件不可用时应设为 false
    static void setIncludeVideos(bool v) { s_includeVideos = v; }
    static bool includeVideos() { return s_includeVideos; }

    /// 控制音乐文件是否加入列表
    /// 根据命令行参数类型决定
    static void setIncludeMusic(bool v) { s_includeMusic = v; }
    static bool includeMusic() { return s_includeMusic; }

    /// 音乐独占模式：仅音乐文件加入列表（不包含图片/视频）
    /// 命令行参数为音乐文件时启用
    static void setMusicOnly(bool v) { s_musicOnly = v; }
    static bool musicOnly() { return s_musicOnly; }

    /// --always-clothes: 列表只收静止图（排除视频/音乐/动图 GIF）
    static void setClothOnlyImages(bool v) { s_clothOnlyImages = v; }
    static bool clothOnlyImages() { return s_clothOnlyImages; }

    /// 是否可作为全图布料展示（静止图；非视频/音乐/GIF）
    static bool isClothEligible(const fs::path& p);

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

    /// 增量添加目录中匹配插件扩展名的文件（v4）
    /// extraExts: 额外支持的扩展名列表（如 ".heic", ".avif"）
    /// inputDir: 要扫描的目录
    /// 返回新增的文件数
    int addPluginFiles(const fs::path& inputDir, const std::vector<std::string>& extraExts);

    /// 检查是否已包含某个路径（去重用）
    bool contains(const fs::path& p) const;

private:
    std::vector<ImageEntry> entries;
    std::vector<std::string> sources;  // EUI-NEO 图像源的绝对路径字符串
    int currentIdx = 0;
    static bool s_includeVideos;  // 默认 true（向后兼容）
    static bool s_includeMusic;   // 默认 false，按命令行参数类型决定
    static bool s_musicOnly;      // 默认 false，音乐独占模式
    static bool s_clothOnlyImages; // --always-clothes：仅静止图
};
