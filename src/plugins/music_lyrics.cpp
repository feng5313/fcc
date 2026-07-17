// ============================================================================
// fcc MPV Plugin — 音乐歌词加载与同步显示
// 支持内嵌歌词(mpv metadata)和外部LRC文件，多源切换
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

// ── LRC格式解析到指定Source ──
bool MusicLyrics::parseLRCInto(Source& dst, const std::string& content) {
    dst.lines.clear();
    dst.synced = false;
    double offset = 0.0;

    std::istringstream iss(content);
    std::string line;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;

        std::vector<double> timestamps;
        std::string text;
        size_t pos = 0;

        while (pos < line.size() && line[pos] == '[') {
            size_t closePos = line.find(']', pos);
            if (closePos == std::string::npos) break;
            std::string tag = line.substr(pos + 1, closePos - pos - 1);
            pos = closePos + 1;

            int mm = 0;
            double ss = 0.0;
            if (sscanf(tag.c_str(), "%d:%lf", &mm, &ss) == 2) {
                timestamps.push_back(mm * 60.0 + ss);
                dst.synced = true;
            } else {
                if (tag.compare(0, 7, "offset:") == 0 ||
                    tag.compare(0, 7, "Offset:") == 0) {
                    offset = atof(tag.c_str() + 7) / 1000.0;
                }
            }
        }

        text = trimUTF8(line.substr(pos));
        if (text.empty() && timestamps.empty()) continue;

        if (timestamps.empty()) {
            if (!dst.synced && !text.empty())
                dst.lines.push_back({-1.0, text});
        } else {
            // 跳过带时间戳但文字为空的条目
            // （LRC中这类行是间奏/排版标记，加入会污染歌词列表，
            //   导致"下一行"预览频繁返回空字符串）
            if (!text.empty()) {
                for (double ts : timestamps)
                    dst.lines.push_back({ts + offset, text});
            }
        }
    }

    if (dst.synced) {
        std::sort(dst.lines.begin(), dst.lines.end(),
            [](const LyricLine& a, const LyricLine& b) { return a.time < b.time; });
    }
    return !dst.lines.empty();
}

// ── 检测外部LRC文件 ──
bool MusicLyrics::detectLRCFile(const std::string& musicPath) {
    size_t dotPos = musicPath.rfind('.');
    size_t sepPos = musicPath.find_last_of("/\\");
    if (dotPos == std::string::npos || (sepPos != std::string::npos && dotPos < sepPos))
        dotPos = musicPath.size();
    std::string basePath = musicPath.substr(0, dotPos);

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
            (unsigned char)content[2] == 0xBF)
            content = content.substr(3);

        Source src;
        src.label = "LRC";
        if (parseLRCInto(src, content)) {
            pluginLog("[歌词] 检测到外部LRC: %s (%d 行)\n", lrcPath.c_str(), (int)src.lines.size());
            m_sources.push_back(std::move(src));
            return true;
        }
    }
    return false;
}

// ── 检测内嵌歌词 ──
void MusicLyrics::detectEmbedded(VideoPlayer* player) {
    if (!player) return;
    std::string lyrics = player->getLyricsMetadata();
    if (lyrics.empty()) return;
    Source src;
    src.label = "Embedded";
    if (parseLRCInto(src, lyrics)) {
        pluginLog("[歌词] 检测到内嵌歌词 (%d 行)\n", (int)src.lines.size());
        m_sources.push_back(std::move(src));
    }
}

// ── 刷新当前激活的歌词行 ──
void MusicLyrics::refreshActiveLines() {
    m_lines.clear();
    m_synced = false;
    if (m_selectedSource >= 1 && m_selectedSource <= (int)m_sources.size()) {
        m_lines = m_sources[m_selectedSource - 1].lines;
        m_synced = m_sources[m_selectedSource - 1].synced;
    }
}

// ── 构建歌词：检测所有源 ──
void MusicLyrics::build(const std::string& musicPath, VideoPlayer* player) {
    m_sources.clear();
    m_selectedSource = 0;
    m_lines.clear();
    m_synced = false;
    m_lastPath = musicPath;
    m_buildGen++;
    m_needRetry = false;
    m_retryCount = 0;

    if (musicPath.empty()) return;

    // 检测外部LRC
    detectLRCFile(musicPath);

    // 检测内嵌歌词
    detectEmbedded(player);

    // 默认选中第一个源
    if (!m_sources.empty()) {
        m_selectedSource = 1;
        refreshActiveLines();
        pluginLog("[歌词] 默认选中源: %s (共 %d 源)\n",
                  m_sources[0].label.c_str(), (int)m_sources.size());
    } else {
        // 内嵌歌词可能延迟可用
        m_needRetry = true;
        pluginLog("[歌词] 无可用源，内嵌歌词将重试\n");
    }
}

// ── 重试内嵌歌词 ──
void MusicLyrics::tryEmbedded(VideoPlayer* player) {
    m_retryCount++;
    // 已经有内嵌源了就不需要重试
    for (auto& s : m_sources)
        if (s.label == "Embedded") { m_needRetry = false; return; }

    if (!player) { m_needRetry = false; return; }

    // 检测内嵌
    int prevCount = (int)m_sources.size();
    detectEmbedded(player);

    if ((int)m_sources.size() > prevCount) {
        // 新检测到内嵌源
        pluginLog("[歌词] 内嵌歌词重试成功 (retry=%d)\n", m_retryCount);
        m_needRetry = false;
        // 如果当前选中的是无歌词(0)，自动切到新源
        if (m_selectedSource == 0 && !m_sources.empty()) {
            m_selectedSource = (int)m_sources.size(); // 选最新加入的内嵌源
            refreshActiveLines();
        }
    }
}

// ── 多源管理 ──
bool MusicLyrics::needsRetry() const {
    return m_needRetry && m_retryCount < m_maxRetry;
}

int MusicLyrics::sourceCount() const {
    return (int)m_sources.size() + 1; // +1 for "无歌词"
}

std::string MusicLyrics::sourceLabel(int idx) const {
    if (idx == 0) return "No Lyrics";  // UI层会i18n
    int srcIdx = idx - 1;
    if (srcIdx >= 0 && srcIdx < (int)m_sources.size())
        return m_sources[srcIdx].label;
    return "";
}

void MusicLyrics::selectSource(int idx) {
    if (idx >= 0 && idx <= (int)m_sources.size()) {
        m_selectedSource = idx;
        refreshActiveLines();
        pluginLog("[歌词] 切换到源: %d (%s)\n", idx,
                  idx == 0 ? "无歌词" : sourceLabel(idx).c_str());
    }
}

bool MusicLyrics::hasLyrics() const {
    return !m_lines.empty();
}

int MusicLyrics::count() const {
    return (int)m_lines.size();
}

void MusicLyrics::reset() {
    m_sources.clear();
    m_lines.clear();
    m_synced = false;
    m_selectedSource = 0;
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
