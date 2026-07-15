#pragma once
// ============================================================================
// icc — 音乐播放控制面板 (ImGui)
// 参照视频控制面板，适配音乐播放场景
// 包含音乐列表按钮和弹出选歌小窗
// ============================================================================

/// 渲染音乐控制面板（在 renderFrame 的 ImGui::NewFrame 之后调用）
/// 返回 true 如果面板当前可见
bool renderMusicControlPanel();

/// 面板当前是否可见
bool musicControlPanelVisible();

/// 获取面板所在的屏幕矩形（x, y, w, h）
void musicControlPanelRect(float& outX, float& outY, float& outW, float& outH);
