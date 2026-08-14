#pragma once
// ============================================================================
// color_popup.h — 统一弹出调色板辅助组件
//
// 完全复用粒子面板自定义颜色调色板实现（ColorPopupButton4 系列）:
//   ColorButton(AlphaPreview|NoTooltip) → 点击 OpenPopup → BeginPopup
//   → ColorPicker4(DisplayHSV|AlphaBar)
//
// 注意: 不传 NoLabel flag，因此 ColorPicker4 不会显示 "Current"/"Original"
// 英文标签（ImGui 仅在 NoLabel 时渲染这两个标签）。
// popupTitle 支持 i18n 翻译。
//
// 所有弹出调色板统一使用本组件，禁止各处重复实现 popup+picker 代码。
//
// 用法:
//   float col[4] = { r, g, b, a };
//   if (ColorPopupButton4("##myColor", col, _("颜色"))) {
//       // col 已更新，在此处理颜色变化回调
//   }
// ============================================================================

#include "imgui.h"

// ---------------------------------------------------------------------------
// RGBA 弹出调色板按钮 (带 Alpha 通道)
// strId: ImGui ID (##开头, 当前ID栈中唯一)
// col[4]: 当前颜色 (读/写, float 0~1 RGBA)
// popupTitle: popup 内标题 (nullptr=不显示, 传 _(...) 支持翻译)
// 返回: true=颜色发生了变化
// ---------------------------------------------------------------------------
bool ColorPopupButton4(const char* strId, float col[4],
                       const char* popupTitle = nullptr);

// ---------------------------------------------------------------------------
// RGB 弹出调色板按钮 (无 Alpha)
// strId: ImGui ID
// col[3]: 当前颜色 (读/写, float 0~1 RGB)
// popupTitle: popup 内标题 (nullptr=不显示, 传 _(...) 支持翻译)
// 返回: true=颜色发生了变化
// ---------------------------------------------------------------------------
bool ColorPopupButton3(const char* strId, float col[3],
                       const char* popupTitle = nullptr);

// ---------------------------------------------------------------------------
// RGBA 弹出调色板 + 预设色块
// 在 ColorPicker 下方附加一组预设色块供快速选择。
// strId: ImGui ID
// col[4]: 当前颜色 (读/写, float 0~1 RGBA)
// popupTitle: popup 内标题 (nullptr=不显示, 传 _(...) 支持翻译)
// presets: 预设颜色数组 (每项 float[4], RGBA 0~1)
// presetCount: 预设数量
// presetCols: 每行色块数 (默认6)
// 返回: true=颜色发生了变化 (含点击预设)
// ---------------------------------------------------------------------------
bool ColorPopupButton4WithPresets(const char* strId, float col[4],
                                  const char* popupTitle,
                                  const float (*presets)[4],
                                  int presetCount, int presetCols = 6);

// ---------------------------------------------------------------------------
// 外部触发 RGBA 弹出调色板 (自定义绘制色块按钮用)
// strId: ImGui ID
// clicked: 本帧是否点击了外部色块 (true=请求打开 popup)
// col[4]: 当前颜色 (读/写, float 0~1 RGBA)
// popupTitle: popup 内标题 (nullptr=不显示, 传 _(...) 支持翻译)
// 返回: true=颜色发生了变化
// ---------------------------------------------------------------------------
bool ColorPopupExternal4(const char* strId, bool clicked, float col[4],
                         const char* popupTitle = nullptr);
