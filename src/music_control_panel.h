#pragma once
// ============================================================================
// fcc — 音乐播放控制面板 (ImGui)
// 参照视频控制面板，适配音乐播放场景
// 包含音乐列表按钮和弹出选歌小窗
// ============================================================================
#include <string>

/// 渲染音乐控制面板（在 renderFrame 的 ImGui::NewFrame 之后调用）
/// 返回 true 如果面板当前可见
bool renderMusicControlPanel();

/// 面板当前是否可见
bool musicControlPanelVisible();

/// 获取面板所在的屏幕矩形（x, y, w, h）
void musicControlPanelRect(float& outX, float& outY, float& outW, float& outH);

/// 检查鼠标是否在音乐面板的弹出框上
bool isMouseOnMusicPopup(float mx, float my);

/// 强制隐藏音乐控制面板（关闭所有弹出框、alpha 归零）
void forceHideMusicControlPanel();

/// 渲染音乐歌词叠加层（在控制面板上方，画面底部）
void renderMusicLyrics();

/// #7412: 渲染fcp动画帧歌词(帧text元数据; 直到下一帧文本代替)
/// lyrics=当前帧文本(空=清除); 样式复用音乐歌词配置
void renderFcpFrameLyrics(const std::string& lyrics);
