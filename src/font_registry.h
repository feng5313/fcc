#pragma once
// ============================================================================
// fcc — 字体注册表（懒加载模式）
// 后台异步枚举系统字体（仅查询名称+路径），按需加载字形到ImGui
// 字体仅在用户实际选用时才调用 AddFontFromFileTTF（ensureFontLoaded）
// FreeType 加载标志: 确有内嵌位图strike的字体（如 SimSun 12/14/16px）用 Bitmap|LightHinting：
//   有匹配strike的字号 → FreeType自动用位图（像素点对点，无AA），无匹配strike的字号 → TrueType轮廓渲染+AA
// 其余字体用 LightHinting（默认 REAL_DIM 定尺寸，ascent+descent=字号；
//   Bitmap 标志会让 imgui_freetype 改用 NOMINAL 定尺寸，ascent+descent 随字体设计大于字号 → 文字下坠出框）
// 不含CJK字形的字体（如 Consolas）自动合并默认CJK字体为回退源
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
    bool        loadFailed = false; // 懒加载已失败(文件缺失/无法解析): 不逐帧重试, 日志只记一次
};

// 系统字体注册表（font==nullptr 表示尚未加载字形，调用 ensureFontLoaded 按需加载）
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

/// 启动后台线程枚举系统字体（仅查询名称和路径，不加载字形）
void startFontScan();

/// 每帧调用：将后台扫描结果（字体名称+路径）移入 g_fontFamilies（font=nullptr）
/// 返回 true 如果有新字体条目加入列表（UI下拉框需要刷新）
/// maxPerFrame: 每次调用最多移入的条目数（0=不限）
bool pollFontLoading(int maxPerFrame = 0);

/// 按需加载指定名称的字体到ImGui（懒加载）
/// 名称先精确匹配，再按规范化键+中英别名匹配（"Microsoft YaHei" ↔ "微软雅黑"）
/// 如果字体已在g_fontFamilies中且font!=nullptr，直接返回
/// 如果font==nullptr，调用AddFontFromFileTTF加载后返回ImFont*
/// 不含CJK字形的字体(如 Consolas)自动合并默认CJK字体为回退源(中文可读)
/// 如果找不到该字体或加载失败，返回nullptr
ImFont* ensureFontLoaded(const std::string& name);

/// 按名称/别名在 g_fontFamilies 中查找条目索引（设置下拉框选中项同步用），找不到返回 -1
int findFontFamilyIndex(const std::string& name);

/// 后台扫描是否已完成
bool fontScanComplete();

/// 根据配置的字体名称查找ImFont（加载完成后自动匹配）
void refreshLyricsFontSelection();

/// 加载默认主字体到当前ImGui上下文（simsun.ttc fontNo=1 → msyh → simhei）
/// 在 ImGui::CreateContext() 之后、DX11初始化之前调用
/// 设置 style.FontSizeBase = dpi(g_config.uiFontSize)
void loadDefaultFont();

/// 移除 imgui/shaping 无法表达的 emoji 修饰序列
/// (U+FE0F 变体选择符、U+200D ZWJ、U+1F3FB..1F3FF 肤色、U+1F1E6..1F1FF 国旗RI)
/// 用于歌词/媒体标题等第三方文本进入 imgui 前的规范化
std::string sanitizeEmojiForImgui(const char* utf8);