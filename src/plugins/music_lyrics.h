#pragma once
// ============================================================================
// fcc MPV Plugin — 音乐歌词加载与同步显示
// 支持内嵌歌词(mpv metadata)和外部LRC文件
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
    /// 为音乐文件构建歌词：先尝试外部LRC文件，再尝试内嵌歌词
    void build(const std::string& musicPath, VideoPlayer* player);

    /// 获取当前播放位置对应的歌词行（二分查找）
    std::string currentLine(double pos) const;

    /// 获取指定偏移量的歌词行（0=当前行，1=下一行，-1=上一行）
    std::string lineAtOffset(double pos, int offset) const;

    /// 是否有歌词
    bool hasLyrics() const { return m_hasLyrics; }

    /// 是否为同步歌词（有时间戳）
    bool isSynced() const { return m_synced; }

    /// 歌词行数
    int count() const { return (int)m_lines.size(); }

    /// 重置
    void reset();

    /// 上次构建的音乐文件路径
    const std::string& lastPath() const { return m_lastPath; }

    /// 构建代号（每次build+1）
    uint32_t buildGen() const { return m_buildGen; }

    /// 是否需要重试加载内嵌歌词（metadata延迟可用）
    bool needsRetry() const { return m_needRetry && m_retryCount < m_maxRetry; }

    /// 重试加载内嵌歌词
    void tryEmbedded(VideoPlayer* player);

private:
    struct LyricLine {
        double time;      // 时间戳（秒），-1=无时间戳
        std::string text;
    };

    std::vector<LyricLine> m_lines;
    std::string m_lastPath;
    bool m_hasLyrics = false;
    bool m_synced = false;
    uint32_t m_buildGen = 0;

    // 重试机制：mpv metadata 可能延迟可用
    bool m_needRetry = false;
    int m_retryCount = 0;
    static constexpr int m_maxRetry = 150; // ~2.5秒 @60fps

    void parseLRC(const std::string& content);
    bool loadFromLRCFile(const std::string& musicPath);
    void loadFromEmbedded(VideoPlayer* player);

    /// 查找当前播放位置对应的行索引（-1=未找到）
    int findLineIndex(double pos) const;
};
