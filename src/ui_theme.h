#pragma once
// ============================================================================
// UI 主题辅助函数声明
// getAccentColor:  返回基于主题文字色派生的强调色（用于分类标题等）
// saveDefaultUITheme: 保存 ImGui 默认样式到快照（在 CreateContext 后调用）
// restoreDefaultUITheme: 恢复 ImGui 默认样式
// uiPanelScale: 面板自适应缩放系数（当前UI字号/基准15px; 字体放大时面板等比放大防裁切）
// uiPx: 逻辑像素 → 面板缩放像素（uiPanelScale × logicalPx）
// 实现在 renderer.cpp 中
// ============================================================================
struct ImVec4;  // 前向声明，避免引入 imgui.h

ImVec4 getAccentColor();

// 保存当前 ImGui 样式为"默认主题"快照（在 ImGui::CreateContext 后、任何修改前调用）
void saveDefaultUITheme();

// 恢复 ImGui 默认主题（Dark 主题快照）
void restoreDefaultUITheme();

// 面板自适应缩放: 基准字号15px → 1.0; uiFontSize=30 → 2.0
// 粒子/声浪/性能/图层/工具面板的固定像素尺寸应乘此系数, 字体放大时等比放大
float uiPanelScale();

// 逻辑像素(基准15px字号下的设计尺寸) → 实际像素
float uiPx(float logicalPx);
