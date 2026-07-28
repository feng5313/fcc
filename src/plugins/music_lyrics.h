#pragma once
// ============================================================================
// fcc MPV Plugin — 音乐歌词加载与同步显示
// 支持内嵌歌词(mpv metadata)和外部LRC文件，多源切换
// ============================================================================
#include <string>
#include <vector>
#include <cstdint>

// Forward declaration
class VideoPlayer;

// Plugin logging via host API (defined in mpv_plugin_impl.cpp)
void pluginLog(const char* fmt, ...);

class MusicLyrics {
public:
    /// 为音乐文件构建歌词：检测所有可用源（外部LRC + 内嵌）
    void build(const std::string& musicPath, VideoPlayer* player);

    /// 获取当前播放位置对应的歌词行（二分查找）
    std::string currentLine(double pos) const;

    /// 获取指定偏移量的歌词行（0=当前行，1=下一行，-1=上一行）
    std::string lineAtOffset(double pos, int offset) const;

    /// 当前选中的源是否有歌词
    bool hasLyrics() const;

    /// 是否为同步歌词（有时间戳）
    bool isSynced() const { return m_synced; }

    /// 歌词行数
    int count() const;

    /// 重置
    void reset();

    /// 上次构建的音乐文件路径
    const std::string& lastPath() const { return m_lastPath; }

    /// 构建代号（每次build+1）
    uint32_t buildGen() const { return m_buildGen; }

    // ── 多源管理 ──
    /// 源总数（含"无歌词"项 = 实际源数 + 1）
    int sourceCount() const;

    /// 获取源标签（idx 0="无歌词"，1+=实际源）
    std::string sourceLabel(int idx) const;

    /// 当前选中的源索引
    int selectedSource() const { return m_selectedSource; }

    /// 选择源（0=无歌词，1+=实际源）
    void selectSource(int idx);

    /// 是否需要重试加载内嵌歌词（metadata延迟可用）
    bool needsRetry() const;

    /// 重试加载内嵌歌词
    void tryEmbedded(VideoPlayer* player);

private:
    struct LyricLine {
        double time;      // 时间戳（秒），-1=无时间戳
        std::string text;
    };

    struct Source {
        std::string label;          // 显示名称
        std::vector<LyricLine> lines;
        bool synced = false;
    };

    std::vector<Source> m_sources;  // 检测到的歌词源（不含"无歌词"）
    int m_selectedSource = 0;       // 0=无歌词，1+=m_sources索引+1

    // 当前激活的缓存（由 m_selectedSource 映射）
    std::vector<LyricLine> m_lines;
    bool m_synced = false;

    std::string m_lastPath;
    uint32_t m_buildGen = 0;

    // 重试机制
    bool m_needRetry = false;
    int m_retryCount = 0;
    static constexpr int m_maxRetry = 150;
    bool m_fileDirectChecked = false;  // 文件直读已解析该格式（即使无歌词，也无须mpv重试）

    // 内部方法
    void refreshActiveLines();
    bool parseLRCInto(Source& dst, const std::string& content);
    bool detectLRCFile(const std::string& musicPath);
    void detectEmbedded(VideoPlayer* player);
    int findLineIndex(double pos) const;
};
