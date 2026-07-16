// ============================================================================
// icc — 歌词显示模块实现
// LRC 解析 + ImGui 歌词叠层渲染
// ============================================================================
#include "lyrics.h"
#include "log.h"
#include "config.h"

#include "imgui.h"
#include "imgui_internal.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>

namespace lyrics {

// ════════════════════════════════════════════════════════════════════════════
// LRC 解析
// ════════════════════════════════════════════════════════════════════════════

// 去除 UTF-8 BOM
static void stripBOM(std::string& s) {
    if (s.size() >= 3 &&
        (unsigned char)s[0] == 0xEF &&
        (unsigned char)s[1] == 0xBB &&
        (unsigned char)s[2] == 0xBF) {
        s.erase(0, 3);
    }
}

// 解析单个时间戳 [mm:ss.xx] 或 [mm:ss] 或 [h:mm:ss.xx]
// 成功返回秒数，失败返回 -1
static double parseTimestamp(const char* str, int len) {
    // 格式: mm:ss.xx 或 mm:ss.xxx 或 mm:ss 或 h:mm:ss.xx
    int h = 0, m = 0;
    double s = 0;
    // 尝试 h:mm:ss
    if (sscanf(str, "%d:%d:%lf", &h, &m, &s) == 3) {
        return h * 3600.0 + m * 60.0 + s;
    }
    // 尝试 mm:ss
    if (sscanf(str, "%d:%lf", &m, &s) == 2) {
        return m * 60.0 + s;
    }
    return -1.0;
}

static Lyrics s_lyrics;

const Lyrics& current() { return s_lyrics; }

void clear() {
    s_lyrics.lines.clear();
    s_lyrics.title.clear();
    s_lyrics.artist.clear();
    s_lyrics.album.clear();
    s_lyrics.loaded = false;
}

void loadForFile(const std::string& musicPath) {
    clear();
    if (musicPath.empty()) return;

    // 替换扩展名为 .lrc
    std::string lrcPath = musicPath;
    size_t dot = lrcPath.find_last_of('.');
    if (dot == std::string::npos) return;
    lrcPath = lrcPath.substr(0, dot) + ".lrc";

    // 读取文件
    std::ifstream ifs(lrcPath, std::ios::binary);
    if (!ifs.is_open()) {
        dbgPrint("[歌词] 未找到歌词文件: %s\n", lrcPath.c_str());
        return;
    }

    std::string content((std::istreambuf_iterator<char>(ifs)),
                         std::istreambuf_iterator<char>());
    stripBOM(content);

    // 逐行解析
    std::istringstream iss(content);
    std::string line;
    while (std::getline(iss, line)) {
        // 去除行尾 \r
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;

        // 收集行内所有时间戳
        std::vector<double> stamps;
        size_t pos = 0;
        std::string text;

        while (pos < line.size() && line[pos] == '[') {
            size_t close = line.find(']', pos);
            if (close == std::string::npos) break;
            std::string token = line.substr(pos + 1, close - pos - 1);
            pos = close + 1;

            // 尝试解析为时间戳
            double t = parseTimestamp(token.c_str(), (int)token.size());
            if (t >= 0) {
                stamps.push_back(t);
            } else {
                // 元数据标签：[ti:xxx], [ar:xxx], [al:xxx], [by:xxx] 等
                size_t colon = token.find(':');
                if (colon != std::string::npos) {
                    std::string key = token.substr(0, colon);
                    std::string val = token.substr(colon + 1);
                    // trim
                    while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) val.erase(0, 1);
                    while (!val.empty() && (val.back() == ' ' || val.back() == '\t')) val.pop_back();
                    if (key == "ti") s_lyrics.title = val;
                    else if (key == "ar") s_lyrics.artist = val;
                    else if (key == "al") s_lyrics.album = val;
                }
                // 非时间戳且行首：整行是元数据，不作为歌词
                if (stamps.empty()) { text.clear(); break; }
            }
        }

        // 剩余部分是歌词文本
        if (pos < line.size()) {
            text = line.substr(pos);
        }

        // 为每个时间戳创建一行歌词
        for (double t : stamps) {
            Line l;
            l.time = t;
            l.text = text;
            s_lyrics.lines.push_back(l);
        }
    }

    // 按时间排序
    std::sort(s_lyrics.lines.begin(), s_lyrics.lines.end(),
              [](const Line& a, const Line& b) { return a.time < b.time; });

    s_lyrics.loaded = !s_lyrics.lines.empty();
    if (s_lyrics.loaded) {
        dbgPrint("[歌词] 已加载: %s (%zu 行)\n", lrcPath.c_str(), s_lyrics.lines.size());
    }
}

// ════════════════════════════════════════════════════════════════════════════
// 歌词渲染
// ════════════════════════════════════════════════════════════════════════════

// 平滑滚动动画状态
static double s_scrollY = 0.0;      // 当前滚动偏移（像素）
static double s_scrollTarget = 0.0;  // 目标滚动偏移
static int    s_curIdx = -1;         // 当前行索引

// 查找当前播放位置对应的歌词行索引
static int findCurrentLine(double pos) {
    if (s_lyrics.lines.empty()) return -1;
    int idx = -1;
    for (int i = 0; i < (int)s_lyrics.lines.size(); i++) {
        if (s_lyrics.lines[i].time <= pos + 0.02)  // 20ms 容差
            idx = i;
        else
            break;
    }
    return idx;
}

// 绘制带阴影的文字（居中）
static void drawTextCentered(ImDrawList* dl, ImFont* font, float fontSize,
                             float cx, float y, ImU32 col,
                             const char* text, float maxWidth = 0) {
    if (!text || !text[0]) return;

    ImVec2 ts = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, text);

    // 如果超出最大宽度，不截断（歌词应该完整显示）
    float startX = cx - ts.x * 0.5f;

    // 阴影（黑色偏移）
    ImU32 shadowCol = IM_COL32(0, 0, 0, (col >> IM_COL32_A_SHIFT) * 70 / 255);
    for (int dx = -1; dx <= 1; dx++) {
        for (int dy = -1; dy <= 1; dy++) {
            if (dx == 0 && dy == 0) continue;
            dl->AddText(font, fontSize, {startX + dx, y + dy}, shadowCol, text);
        }
    }
    // 主文字
    dl->AddText(font, fontSize, {startX, y}, col, text);
}

bool render(float screenW, float screenH, double /*currentTime*/,
            double musicPos, bool /*musicPaused*/) {
    if (!s_lyrics.loaded || s_lyrics.lines.empty()) return false;
    if (!g_config.lyricsEnabled) return false;

    // 查找当前行
    int idx = findCurrentLine(musicPos);
    if (idx < 0) idx = 0;  // 播放位置在第一行之前，显示第一行

    // 行切换时重置滚动目标
    if (idx != s_curIdx) {
        s_curIdx = idx;
    }

    // ── 布局参数 ──
    const int N = (int)s_lyrics.lines.size();
    int contextBefore = 4;   // 当前行上方显示行数
    int contextAfter  = 6;   // 当前行下方显示行数

    float cx = screenW * 0.5f;

    // 字体大小：当前行最大，上下行渐次缩小
    float curFontSize   = std::max(16.0f, screenH * 0.028f);  // 当前行
    float ctxFontSize   = curFontSize * 0.78f;                 // 上下文行
    float lineSpacing   = curFontSize * 1.6f;                   // 行间距
    float ctxSpacing    = ctxFontSize * 1.5f;

    // 当前行 Y 位置：屏幕中偏下（避开顶部信息栏和底部控制面板）
    float curY = screenH * 0.55f;

    // 平滑滚动：当前行位于固定位置，上下文行围绕它排列
    // 不需要复杂的滚动动画——直接以当前行为锚点绘制

    ImDrawList* dl = ImGui::GetWindowDrawList();

    // 半透明背景条（增加可读性）
    float bgTop = curY - curFontSize * 0.5f - contextBefore * ctxSpacing;
    float bgBot = curY + curFontSize * 1.5f + contextAfter * ctxSpacing;
    bgTop = std::max(0.0f, bgTop);
    bgBot = std::min(screenH, bgBot);

    // 当前行的淡入淡出：距切换时间越近，透明度越低
    double prevTime = (idx > 0) ? s_lyrics.lines[idx - 1].time : 0;
    double curTime  = s_lyrics.lines[idx].time;
    double nextTime = (idx < N - 1) ? s_lyrics.lines[idx + 1].time : curTime + 10;

    double sinceStart = musicPos - curTime;
    double tillEnd    = nextTime - musicPos;

    // 当前行淡入（前0.4秒）和淡出（后0.4秒）
    float curAlpha = 1.0f;
    float fadeInDur  = 0.4;
    float fadeOutDur = 0.4;
    if (sinceStart < fadeInDur) {
        curAlpha = (float)(sinceStart / fadeInDur);
    }
    if (tillEnd < fadeOutDur && nextTime > curTime) {
        curAlpha = std::min(curAlpha, (float)(tillEnd / fadeOutDur));
    }
    curAlpha = std::clamp(curAlpha, 0.0f, 1.0f);

    // 绘制当前行（高亮）
    {
        const char* text = s_lyrics.lines[idx].text.c_str();
        ImU32 col = IM_COL32(255, 255, 255, (int)(255 * curAlpha));
        drawTextCentered(dl, ImGui::GetFont(), curFontSize, cx, curY, col, text);
    }

    // 绘制上行（渐隐）
    float y = curY - ctxSpacing;
    for (int i = idx - 1; i >= 0 && i >= idx - contextBefore; i--) {
        float dist = (float)(idx - i);
        float alpha = std::max(0.0f, 1.0f - dist / (float)(contextBefore + 1));
        alpha = alpha * alpha;  // 平方衰减更快
        ImU32 col = IM_COL32(200, 200, 210, (int)(220 * alpha));
        drawTextCentered(dl, ImGui::GetFont(), ctxFontSize, cx, y, col,
                         s_lyrics.lines[i].text.c_str());
        y -= ctxSpacing;
        if (y < -ctxFontSize) break;
    }

    // 绘制下行（渐隐）
    y = curY + curFontSize + ctxSpacing * 0.5f;
    for (int i = idx + 1; i < N && i <= idx + contextAfter; i++) {
        float dist = (float)(i - idx);
        float alpha = std::max(0.0f, 1.0f - dist / (float)(contextAfter + 1));
        alpha = alpha * alpha;
        ImU32 col = IM_COL32(200, 200, 210, (int)(220 * alpha));
        drawTextCentered(dl, ImGui::GetFont(), ctxFontSize, cx, y, col,
                         s_lyrics.lines[i].text.c_str());
        y += ctxSpacing;
        if (y > screenH) break;
    }

    return true;
}

} // namespace lyrics
