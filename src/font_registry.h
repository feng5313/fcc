#pragma once
// ============================================================================
// fcc — 字体注册表
// 后台异步枚举系统字体，主线程增量加载到ImGui
// 所有字体都用 Bitmap|LightHinting flags：
// 有内嵌位图strike的字号（如SimSun 12/14/16px）→ FreeType自动用位图（像素点对点，无AA）
// 无匹配strike的字号 → TrueType轮廓渲染+AA
// ============================================================================
#include "imgui.h"
#include <string>
#include <vector>
#include <atomic>
#include <mutex>

struct FontFamily {
    std::string name;       // 显示名称
    std::string filePath;   // TTF/TTC文件路径
    int         fontNo = 0; // TTC中的字体索引
    bool        hasBitmap = false; // 是否有内嵌位图strikes
    ImFont*     font = nullptr;
};

// 已加载到ImGui的字体注册表
extern std::vector<FontFamily> g_fontFamilies;

// 获取当前歌词使用的字体（根据 g_config.lyricsFontFamily）
ImFont* getLyricsFont();

// 获取当前UI使用的字体（根据 g_config.uiFontName，空=默认字体nullptr）
ImFont* getUIFont();

// 歌词显示区域的实际高度（动态计算，供窗口裁剪区域使用）
extern float g_lyricsDisplayHeight;
// 歌词显示区域的实际水平范围（动态计算，供窗口命中区域精确匹配歌词文字）
extern float g_lyricsDisplayX1, g_lyricsDisplayX2;

// ── 异步字体扫描 ──

/// 启动后台线程枚举系统字体
void startFontScan();

/// 每帧调用：检查后台扫描结果，增量加载新字体到ImGui
/// 返回 true 如果有新字体被加载（需要重建atlas）
/// maxPerFrame: 每次调用最多加载的字体数量（0=不限），避免单帧加载过多字体导致卡顿
bool pollFontLoading(int maxPerFrame = 0);

/// 后台扫描是否已完成
bool fontScanComplete();

/// 根据配置的字体名称查找ImFont（加载完成后自动匹配）
void refreshLyricsFontSelection();

/// 加载默认主字体到当前ImGui上下文（simsun.ttc fontNo=1 → msyh → simhei）
/// 在 ImGui::CreateContext() 之后、DX11初始化之前调用
/// 设置 style.FontSizeBase = dpi(g_config.uiFontSize)
void loadDefaultFont();