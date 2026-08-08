#pragma once
// ============================================================================
// fcc Photo Editor — UI Rendering & Input Handling
// 
// ImGui界面：工具栏、图层面板、属性面板、画布交互
// 输入处理：键鼠 + 触摸屏
// ============================================================================

#include "editor_core.h"

namespace editor {

// 每帧调用：更新编辑器输入和逻辑
void updateEditorInput();

// 检查上一帧updateEditor是否成功构建了ImGui DrawData（可安全RenderDrawData）
bool editorFrameBuilt();

// 每帧调用：渲染编辑器ImGui界面
void renderEditorUI();

// 编辑器工具栏
void renderToolbar();

// 图层面板
void renderLayerPanel();

// 属性面板（根据当前工具显示不同参数）
void renderPropertiesPanel();

// 调光调色面板
void renderAdjustPanel();

// 滤镜面板
void renderFilterPanel();

// 画布设置面板
void renderCanvasPanel();

// AI编辑面板
void renderAIPanel();

// 裁剪/画布调整面板
void renderCropPanel();

// 顶栏菜单栏
void renderMenuBar();

// 底部状态栏
void renderStatusBar();

// 触摸屏手势状态
struct TouchGestureState {
    bool active = false;
    bool panning = false;
    bool zooming = false;
    float startDist = 0;
    float startScale = 1.0f;
    float startX = 0, startY = 0;
    float startOffsetX = 0, startOffsetY = 0;
    int touchPoints = 0;
};
extern TouchGestureState g_touchGesture;

} // namespace editor
