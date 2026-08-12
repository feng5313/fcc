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

// ── 辅助：检测字符串是否为合法 UTF-8 ──
static bool isValidUTF8(const std::string& s) {
    size_t i = 0;
    while (i < s.size()) {
        unsigned char c = (unsigned char)s[i];
        if (c <= 0x7F) {
            // ASCII
            i++;
        } else if ((c & 0xE0) == 0xC0) {
            // 2-byte: 110xxxxx 10xxxxxx
            if (i + 1 >= s.size()) return false;
            unsigned char c2 = (unsigned char)s[i + 1];
            if ((c2 & 0xC0) != 0x80) return false;
            // 拒绝 overlong: 编码值必须 >= 0x80
            if (c <= 0xC1) return false;
            i += 2;
        } else if ((c & 0xF0) == 0xE0) {
            // 3-byte: 1110xxxx 10xxxxxx 10xxxxxx
            if (i + 2 >= s.size()) return false;
            unsigned char c2 = (unsigned char)s[i + 1];
            unsigned char c3 = (unsigned char)s[i + 2];
            if ((c2 & 0xC0) != 0x80 || (c3 & 0xC0) != 0x80) return false;
            // 拒绝 overlong 和 UTF-16 代理对 (U+D800–U+DFFF)
            unsigned cp = ((c & 0x0F) << 12) | ((c2 & 0x3F) << 6) | (c3 & 0x3F);
            if (cp < 0x800) return false;
            if (cp >= 0xD800 && cp <= 0xDFFF) return false;
            i += 3;
        } else if ((c & 0xF8) == 0xF0) {
            // 4-byte: 11110xxx 10xxxxxx 10xxxxxx 10xxxxxx
            if (i + 3 >= s.size()) return false;
            unsigned char c2 = (unsigned char)s[i + 1];
            unsigned char c3 = (unsigned char)s[i + 2];
            unsigned char c4 = (unsigned char)s[i + 3];
            if ((c2 & 0xC0) != 0x80 || (c3 & 0xC0) != 0x80 || (c4 & 0xC0) != 0x80) return false;
            // 拒绝 overlong 和 > U+10FFFF
            unsigned cp = ((c & 0x07) << 18) | ((c2 & 0x3F) << 12) |
                          ((c3 & 0x3F) << 6) | (c4 & 0x3F);
            if (cp < 0x10000) return false;
            if (cp > 0x10FFFF) return false;
            i += 4;
        } else {
            // 非法 UTF-8 起始字节 (0x80-0xBF 孤立延续字节, 或 0xF8+)
            return false;
        }
    }
    return true;
}

// ── 辅助：检测字节序列是否为合法 GBK ──
// GBK 编码规则: 单字节 0x00-0x7F (ASCII), 双字节 首字节 0x81-0xFE 次字节 0x40-0xFE (不含0x7F)
static bool isValidGBK(const std::string& s) {
    size_t i = 0;
    int multiByteCount = 0;
    while (i < s.size()) {
        unsigned char c = (unsigned char)s[i];
        if (c <= 0x7F) {
            // ASCII
            i++;
        } else if (c >= 0x81 && c <= 0xFE) {
            // 双字节首字节
            if (i + 1 >= s.size()) return false;
            unsigned char c2 = (unsigned char)s[i + 1];
            if (c2 < 0x40 || c2 > 0xFE || c2 == 0x7F) return false;
            i += 2;
            multiByteCount++;
        } else {
            // 非法字节
            return false;
        }
    }
    // 至少包含一个多字节字符才有意义做 GBK 转换
    return multiByteCount > 0;
}

#ifdef _WIN32
// ── 辅助：GBK(CP936) → UTF-8 转换 (Win32 API) ──
static std::string gbkToUTF8(const std::string& gbk) {
    if (gbk.empty()) return gbk;
    // GBK → UTF-16
    int wlen = MultiByteToWideChar(936, MB_ERR_INVALID_CHARS,
                                   gbk.data(), (int)gbk.size(),
                                   nullptr, 0);
    if (wlen <= 0) return "";  // 转换失败
    std::wstring wstr(wlen, L'\0');
    MultiByteToWideChar(936, MB_ERR_INVALID_CHARS,
                        gbk.data(), (int)gbk.size(),
                        &wstr[0], wlen);
    // UTF-16 → UTF-8
    int ulen = WideCharToMultiByte(CP_UTF8, 0,
                                   wstr.data(), (int)wstr.size(),
                                   nullptr, 0, nullptr, nullptr);
    if (ulen <= 0) return "";
    std::string utf8(ulen, '\0');
    WideCharToMultiByte(CP_UTF8, 0,
                        wstr.data(), (int)wstr.size(),
                        &utf8[0], ulen, nullptr, nullptr);
    return utf8;
}

// ── 辅助：UTF-16 → UTF-8 转换 (Win32 API) ──
static std::string utf16ToUTF8(const wchar_t* ws, size_t len) {
    if (!ws || len == 0) return "";
    int ulen = WideCharToMultiByte(CP_UTF8, 0,
                                   ws, (int)len,
                                   nullptr, 0, nullptr, nullptr);
    if (ulen <= 0) return "";
    std::string utf8(ulen, '\0');
    WideCharToMultiByte(CP_UTF8, 0,
                        ws, (int)len,
                        &utf8[0], ulen, nullptr, nullptr);
    return utf8;
}

// ── 辅助：UTF-8 → UTF-16(wstring) 转换 (Win32 API) ──
// 用于将 UTF-8 文件路径转换为 CreateFileW 所需的宽字符路径
static std::wstring utf8ToWide(const char* utf8, int len = -1) {
    if (!utf8 || (len < 0 && utf8[0] == '\0')) return L"";
    if (len < 0) len = (int)strlen(utf8);
    if (len == 0) return L"";
    int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8, len, nullptr, 0);
    if (wlen <= 0) return L"";
    std::wstring wstr(wlen, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8, len, &wstr[0], wlen);
    return wstr;
}
#endif

// ── 辅助：自动检测编码并转换为 UTF-8 ──
// 检测顺序: BOM → UTF-8 验证 → GBK 转换 → 原始回退
static std::string detectAndConvertToUTF8(const std::string& raw) {
    if (raw.empty()) return raw;

    // 1. 检测 UTF-8 BOM
    if (raw.size() >= 3 &&
        (unsigned char)raw[0] == 0xEF &&
        (unsigned char)raw[1] == 0xBB &&
        (unsigned char)raw[2] == 0xBF) {
        return raw.substr(3);
    }

#ifdef _WIN32
    // 2. 检测 UTF-16 LE BOM
    if (raw.size() >= 2 &&
        (unsigned char)raw[0] == 0xFF &&
        (unsigned char)raw[1] == 0xFE) {
        const wchar_t* ws = (const wchar_t*)(raw.data() + 2);
        size_t wlen = (raw.size() - 2) / sizeof(wchar_t);
        return utf16ToUTF8(ws, wlen);
    }
    // 3. 检测 UTF-16 BE BOM
    if (raw.size() >= 2 &&
        (unsigned char)raw[0] == 0xFE &&
        (unsigned char)raw[1] == 0xFF) {
        // UTF-16 BE: 需逐字节交换后转换
        size_t wlen = (raw.size() - 2) / 2;
        std::wstring swapped;
        swapped.reserve(wlen);
        for (size_t i = 2; i + 1 < raw.size(); i += 2) {
            wchar_t ch = ((unsigned char)raw[i] << 8) | (unsigned char)raw[i + 1];
            swapped.push_back(ch);
        }
        return utf16ToUTF8(swapped.data(), swapped.size());
    }
#endif

    // 4. 验证是否为合法 UTF-8（无需转换）
    if (isValidUTF8(raw)) {
        return raw;
    }

#ifdef _WIN32
    // 5. 尝试 GBK 解码
    if (isValidGBK(raw)) {
        std::string converted = gbkToUTF8(raw);
        if (!converted.empty()) {
            return converted;
        }
    }
#endif

    // 6. 全部失败：原样返回（best effort）
    return raw;
}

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
        // 使用 CreateFileW + UTF-8→UTF-16 路径转换，正确处理非 ASCII 路径（如中文目录/文件名）
        std::wstring wlrcPath = utf8ToWide(lrcPath.c_str(), (int)lrcPath.size());
        HANDLE h = CreateFileW(wlrcPath.c_str(), GENERIC_READ, FILE_SHARE_READ, NULL,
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
        // 自动检测编码并转换为 UTF-8（支持 UTF-8/UTF-16/GBK）
        content = detectAndConvertToUTF8(content);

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

// ── 检测内嵌歌词（直接从文件读取标签，不依赖 mpv metadata 时序）──
// 声明在 tag_reader.cpp 中
extern std::string readEmbeddedLyrics(const std::string& musicPath, bool* formatChecked);

void MusicLyrics::detectEmbedded(VideoPlayer* player) {
    // 方法1（优先）：直接从文件读取标签 — 即时、可靠、无时序依赖
    if (!m_lastPath.empty()) {
        bool fmtChecked = false;
        std::string lyrics = readEmbeddedLyrics(m_lastPath, &fmtChecked);
        if (fmtChecked) {
            m_fileDirectChecked = true; // 格式已解析，无论有无歌词都不需mpv重试
        }
        if (!lyrics.empty()) {
            // 防御性编码检测：内嵌歌词可能来自 GBK 编码的 tag
            lyrics = detectAndConvertToUTF8(lyrics);
            Source src;
            src.label = "Embedded";
            if (parseLRCInto(src, lyrics)) {
                pluginLog("[歌词] 检测到内嵌歌词 (文件直读, %d 行)\n", (int)src.lines.size());
                m_sources.push_back(std::move(src));
                return;
            } else {
                pluginLog("[歌词] 内嵌歌词解析失败 (parseLRCInto返回false, %zu bytes)\n", lyrics.size());
            }
        } else {
            pluginLog("[歌词] 文件直读无歌词 (fmtChecked=%d)\n", (int)fmtChecked);
        }
    }

    // 方法2（后备）：从 mpv metadata 读取 — 可能因时序问题返回空
    // 仅在文件直读未能确认格式时使用（如格式不支持或读取失败）
    if (!m_fileDirectChecked && player) {
        std::string lyrics = player->getLyricsMetadata();
        if (lyrics.empty()) return;
        lyrics = detectAndConvertToUTF8(lyrics);
        Source src;
        src.label = "Embedded";
        if (parseLRCInto(src, lyrics)) {
            pluginLog("[歌词] 检测到内嵌歌词 (mpv metadata, %d 行)\n", (int)src.lines.size());
            m_sources.push_back(std::move(src));
        }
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
    pluginLog("[歌词] build() 开始: path=%s player=%p\n", musicPath.c_str(), (void*)player);
    m_sources.clear();
    m_selectedSource = 0;
    m_lines.clear();
    m_synced = false;
    m_lastPath = musicPath;
    m_buildGen++;
    m_needRetry = false;
    m_retryCount = 0;
    m_fileDirectChecked = false;

    if (musicPath.empty()) return;

    // 检测外部LRC
    detectLRCFile(musicPath);

    // 检测内嵌歌词
    detectEmbedded(player);

    // MIDI 文件不可能有内嵌歌词（不是音频容器），直接标记已确认
    if (musicPath.size() >= 4) {
        std::string ext = musicPath.substr(musicPath.size() - 4);
        for (auto& c : ext) c = (char)tolower(c);
        if (ext == ".mid" || ext == "midi") {
            m_fileDirectChecked = true;
            m_needRetry = false;
        }
    }

    // 默认选中第一个源
    if (!m_sources.empty()) {
        m_selectedSource = 1;
        refreshActiveLines();
        pluginLog("[歌词] 默认选中源: %s (共 %d 源)\n",
                  m_sources[0].label.c_str(), (int)m_sources.size());
    } else if (!m_fileDirectChecked) {
        // 只有当文件直读未能确认格式时才需要重试（如格式不支持）
        m_needRetry = true;
        pluginLog("[歌词] 无可用源，内嵌歌词将重试 (格式未确认)\n");
    } else {
        pluginLog("[歌词] 无可用源 (文件已确认无内嵌歌词)\n");
    }
}

// ── 重试内嵌歌词 ──
void MusicLyrics::tryEmbedded(VideoPlayer* player) {
    m_retryCount++;
    // 已经有内嵌源了就不需要重试
    for (auto& s : m_sources)
        if (s.label == "Embedded") { m_needRetry = false; return; }

    if (!player) { m_needRetry = false; return; }

    // 诊断: 每30次重试输出一次日志
    if (m_retryCount % 30 == 1) {
        std::string meta = player->getLyricsMetadata();
        // 也检查 metadata 列表的原始键
        pluginLog("[歌词] 重试#%d getLyricsMetadata=%s\n", m_retryCount,
                  meta.empty() ? "empty" : "has data");
    }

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
    } else if (m_retryCount >= m_maxRetry) {
        pluginLog("[歌词] 内嵌歌词重试达到上限 (%d次)，放弃\n", m_maxRetry);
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
