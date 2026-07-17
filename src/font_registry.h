#pragma once
// ============================================================================
// fcc — 字体注册表
// 启动时加载多个字体Family，供歌词等功能选用
// ============================================================================
#include "imgui.h"
#include <string>
#include <vector>

struct FontFamily {
    std::string name;     // 显示名称
    ImFont*     font = nullptr;
};

// 全局字体注册表
extern std::vector<FontFamily> g_fontFamilies;

// 获取当前歌词使用的字体（根据 g_config.lyricsFontFamily）
// 返回 nullptr 表示使用默认字体（ImGui::GetFont()）
ImFont* getLyricsFont();

// 歌词显示区域的实际高度（动态计算，供窗口裁剪区域使用）
extern float g_lyricsDisplayHeight;
