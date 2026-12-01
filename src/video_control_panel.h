#pragma once
// ============================================================================
// fcc — 视频播放控制面板 (ImGui)
// 鼠标悬停在视频下部时显示半透明控制条（定位在视频显示区域底部）
// ============================================================================

/// 渲染视频控制面板（在 renderFrame 的 ImGui::NewFrame 之后调用）
/// 返回 true 如果面板当前可见（用于命中区域更新）
bool renderVideoControlPanel();

/// 面板当前是否可见（含淡入淡出过渡期）
bool videoControlPanelVisible();

/// 获取面板所在的屏幕矩形（x, y, w, h），用于命中区域判断
void videoControlPanelRect(float& outX, float& outY, float& outW, float& outH);

/// 检查鼠标是否在视频面板的弹出框上
bool isMouseOnVideoPopup(float mx, float my);

/// (#2945) 媒体面板(视频/音乐/动画)与预览条窗口的显示层级：
/// panelAbove=true → 面板排在预览条之上(全屏底部悬停唤出时可见可点)，
/// 否则排在预览条之下。须在 Begin/End 之间调用。
void mediaPanelLayerAgainstFilmstrip(bool panelAbove);

/// 强制隐藏视频控制面板（关闭所有弹出框、alpha 归零）
void forceHideVideoControlPanel();

/// #2055: FBX/glb 3D查看模式左上角渲染调节面板（背景亮度/光照强度/AA）
/// 在 ImGui::NewFrame 之后调用; 仅 fbxPlayer.isLoaded() 时由 renderer 调用
void renderFbx3DPanel();
/// 鼠标是否在3D查看面板上（orbit拖拽/右键菜单避让）
bool isMouseOnFbx3DPanel(float mx, float my);
