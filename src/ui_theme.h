#pragma once
// ============================================================================
// UI 主题辅助函数声明
// getAccentColor: 返回基于主题文字色派生的强调色（用于分类标题等）
// saveDefaultUITheme: 保存 ImGui 默认样式到快照（在 CreateContext 后调用）
// restoreDefaultUITheme: 恢复 ImGui 默认样式
// 实现在 renderer.cpp 中
// ============================================================================
struct ImVec4;  // 前向声明，避免引入 imgui.h

ImVec4 getAccentColor();

// 保存当前 ImGui 样式为"默认主题"快照（在 ImGui::CreateContext 后、任何修改前调用）
void saveDefaultUITheme();

// 恢复 ImGui 默认主题（Dark 主题快照）
void restoreDefaultUITheme();
