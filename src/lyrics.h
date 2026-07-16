#pragma once
// ============================================================================
// icc — 歌词显示模块
// 自动加载同名 .lrc 文件，解析时间轴歌词
// 在音乐模式下用 ImGui 叠加渲染歌词（当前行高亮 + 上下文渐隐）
// ============================================================================
#include <string>
#include <vector>

namespace lyrics {

// ── 一行歌词 ──
struct Line {
    double time = 0.0;    // 开始时间（秒）
    std::string text;     // 歌词文本（UTF-8）
};

// ── 歌词数据 ──
struct Lyrics {
    std::vector<Line> lines;   // 按时间排序
    std::string title;         // [ti:] 标题
    std::string artist;        // [ar:] 艺术家
    std::string album;         // [al:] 专辑
    bool loaded = false;       // 是否成功加载

    bool empty() const { return lines.empty(); }
};

// ── 全局状态 ──

/// 当前歌词数据（只读访问）
const Lyrics& current();

/// 为指定音乐文件加载歌词
/// 自动查找同名 .lrc（替换扩展名）
/// 如果找不到则清空歌词
void loadForFile(const std::string& musicPath);

/// 清空歌词
void clear();

/// 歌词是否已加载且非空
inline bool available() { return current().loaded && !current().empty(); }

// ── 渲染 ──

/// 渲染歌词叠层（在 renderFrame 的 ImGui::NewFrame 之后调用）
/// 返回 true 如果有歌词被渲染
bool render(float screenW, float screenH, double currentTime,
            double musicPos, bool musicPaused);

} // namespace lyrics
