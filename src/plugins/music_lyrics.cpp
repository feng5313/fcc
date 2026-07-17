// ============================================================================
// fcc MPV Plugin — 音乐歌词加载与同步显示
// 支持内嵌歌词(mpv metadata)和外部LRC文件
// ============================================================================
#include "music_lyrics.h"
#include "video_player.h"
#include "../log.h"

#include <cstdio>
#include <cstring>
#include <cctype>
#include <algorithm>
#include <sstream>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

// ── 辅助：UTF-8安全的字符串trim ──
static std::string trimUTF8(const std::string& s) {
    size_t start = 0, end = s.size();
    while (start < end) {
        unsigned char c = (unsigned char)s[start];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') start++;
        else break;
    }
    while (end > start) {
        unsigned char c = (unsigned char)s[end - 1];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') end--;
        else break;
    }
    return s.substr(start, end - start);
}

// ── LRC格式解析 ──
// 格式：[mm:ss.xx]歌词文本，支持同一行多个时间戳
// 元数据标签：[ti:标题], [ar:歌手], [al:专辑], [by:制作], [offset:偏移]
void MusicLyrics::parseLRC(const std::string& content) {
    m_lines.clear();
    m_synced = false;

    // 解析 offset 标签（毫秒偏移，正值提前，负值延后）
    double offset = 0.0;

    std::istringstream iss(content);
    std::string line;
    while (std::getline(iss, line)) {
        // 去除行尾 \r
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;

        // 解析 [tag] 前缀
        std::vector<double> timestamps;
        std::string text;
        size_t pos = 0;

        while (pos < line.size() && line[pos] == '[') {
            size_t closePos = line.find(']', pos);
            if (closePos == std::string::npos) break;

            std::string tag = line.substr(pos + 1, closePos - pos - 1);
            pos = closePos + 1;

            // 尝试解析为时间戳 [mm:ss.xx] 或 [mm:ss]
            int mm = 0;
            double ss = 0.0;
            if (sscanf(tag.c_str(), "%d:%lf", &mm, &ss) == 2) {
                timestamps.push_back(mm * 60.0 + ss);
                m_synced = true;
            } else {
                // 非时间戳标签：检查是否为 offset
                if (tag.compare(0, 7, "offset:") == 0 ||
                    tag.compare(0, 7, "Offset:") == 0) {
                    offset = atof(tag.c_str() + 7) / 1000.0; // 转为秒
                }
                // 其他元数据标签（ti, ar, al, by 等）跳过
            }
        }

        // 剩余部分为歌词文本
        text = trimUTF8(line.substr(pos));
        if (text.empty() && timestamps.empty()) continue;

        if (timestamps.empty()) {
            // 无时间戳：如果是同步歌词中的无时间行，跳过
            // 如果整体是非同步的，存储为-1
            if (!m_synced && !text.empty()) {
                m_lines.push_back({-1.0, text});
            }
        } else {
            for (double ts : timestamps) {
                m_lines.push_back({ts + offset, text});
            }
        }
    }

    // 按时间戳排序
    if (m_synced) {
        std::sort(m_lines.begin(), m_lines.end(),
            [](const LyricLine& a, const LyricLine& b) {
                return a.time < b.time;
            });
    }

    m_hasLyrics = !m_lines.empty();
}

// ── 从外部LRC文件加载 ──
bool MusicLyrics::loadFromLRCFile(const std::string& musicPath) {
    // 替换扩展名为 .lrc
    size_t dotPos = musicPath.rfind('.');
    size_t sepPos = musicPath.find_last_of("/\\");
    // 确保dotPos在最后一个分隔符之后（是文件扩展名而非目录中的点）
    if (dotPos == std::string::npos || (sepPos != std::string::npos && dotPos < sepPos)) {
        dotPos = musicPath.size();
    }
    std::string basePath = musicPath.substr(0, dotPos);

    // 尝试 .lrc（小写）和 .LRC（大写）
    const char* exts[] = {".lrc", ".LRC", ".Lrc"};
    for (int i = 0; i < 3; i++) {
        std::string lrcPath = basePath + exts[i];
#ifdef _WIN32
        HANDLE h = CreateFileA(lrcPath.c_str(), GENERIC_READ, FILE_SHARE_READ, NULL,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (h == INVALID_HANDLE_VALUE) continue;
        DWORD sz = GetFileSize(h, NULL);
        if (sz == INVALID_FILE_SIZE || sz == 0) { CloseHandle(h); continue; }
        std::string content;
        content.resize(sz);
        DWORD read_ = 0;
        ReadFile(h, &content[0], sz, &read_, NULL);
        CloseHandle(h);
#else
        FILE* f = fopen(lrcPath.c_str(), "rb");
        if (!f) continue;
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (sz <= 0) { fclose(f); continue; }
        std::string content;
        content.resize(sz);
        size_t read_ = fread(&content[0], 1, sz, f);
        content.resize(read_);
        fclose(f);
#endif
        // 跳过 UTF-8 BOM
        if (content.size() >= 3 &&
            (unsigned char)content[0] == 0xEF &&
            (unsigned char)content[1] == 0xBB &&
            (unsigned char)content[2] == 0xBF) {
            content = content.substr(3);
        }

        pluginLog("[歌词] 从LRC文件加载: %s (%zu bytes)\n", lrcPath.c_str(), content.size());
        parseLRC(content);
        return m_hasLyrics;
    }
    return false;
}

// ── 从内嵌metadata加载 ──
void MusicLyrics::loadFromEmbedded(VideoPlayer* player) {
    if (!player) return;
    std::string lyrics = player->getLyricsMetadata();
    if (lyrics.empty()) return;
    pluginLog("[歌词] 从内嵌metadata加载 (%zu bytes)\n", lyrics.size());
    parseLRC(lyrics);
}

// ── 重试内嵌歌词 ──
void MusicLyrics::tryEmbedded(VideoPlayer* player) {
    m_retryCount++;
    if (m_hasLyrics) { m_needRetry = false; return; }
    if (!player) { m_needRetry = false; return; }

    loadFromEmbedded(player);
    if (m_hasLyrics) {
        pluginLog("[歌词] 内嵌歌词重试成功 (retry=%d)\n", m_retryCount);
        m_needRetry = false;
    }
    // 未成功则保持 m_needRetry=true，下帧继续
}

// ── 构建歌词 ──
void MusicLyrics::build(const std::string& musicPath, VideoPlayer* player) {
    m_lines.clear();
    m_hasLyrics = false;
    m_synced = false;
    m_lastPath = musicPath;
    m_buildGen++;
    m_needRetry = false;
    m_retryCount = 0;

    if (musicPath.empty()) return;

    // 1. 先尝试外部LRC文件（通常质量更高）
    if (loadFromLRCFile(musicPath)) {
        pluginLog("[歌词] 使用外部LRC文件: %d 行, synced=%d\n",
                  (int)m_lines.size(), (int)m_synced);
        return;
    }

    // 2. 尝试内嵌歌词
    loadFromEmbedded(player);
    if (m_hasLyrics) {
        pluginLog("[歌词] 使用内嵌歌词: %d 行, synced=%d\n",
                  (int)m_lines.size(), (int)m_synced);
        return;
    }

    // 3. 内嵌歌词暂时不可用（metadata可能延迟），标记重试
    m_needRetry = true;
    pluginLog("[歌词] 无LRC文件，内嵌歌词暂不可用，将重试\n");
}

void MusicLyrics::reset() {
    m_lines.clear();
    m_hasLyrics = false;
    m_synced = false;
    m_lastPath.clear();
    m_needRetry = false;
    m_retryCount = 0;
}

// ── 二分查找当前行索引 ──
int MusicLyrics::findLineIndex(double pos) const {
    if (m_lines.empty()) return -1;
    if (!m_synced) return -1;

    int lo = 0, hi = (int)m_lines.size() - 1;
    int result = -1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (m_lines[mid].time <= pos) {
            result = mid;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return result;
}

std::string MusicLyrics::currentLine(double pos) const {
    int idx = findLineIndex(pos);
    if (idx < 0) return "";
    return m_lines[idx].text;
}

std::string MusicLyrics::lineAtOffset(double pos, int offset) const {
    int idx = findLineIndex(pos);
    if (idx < 0) return "";
    int target = idx + offset;
    if (target < 0 || target >= (int)m_lines.size()) return "";
    return m_lines[target].text;
}
