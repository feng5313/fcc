// ============================================================================
// color_popup.cpp — 统一弹出调色板辅助组件实现
//
// 完全复用粒子面板自定义颜色调色板实现:
//   ColorButton(AlphaPreview|NoTooltip) → 点击 OpenPopup → BeginPopup
//   → ColorPicker4(DisplayHSV|AlphaBar)
//
// 注意: 不传 NoLabel flag → ColorPicker4 不渲染 "Current"/"Original" 英文标签。
// popup 状态由 ImGui 内部管理 (OpenPopup/BeginPopup/点击外部自动关闭)，
// 与 ImGui 内置 ColorEdit4 的 popup 机制完全一致，无自定义状态。
// ============================================================================
#include "color_popup.h"
#include "i18n.h" // _()

// 弹出调色板通用实现: 色块按钮已由调用方绘制/触发时使用
static bool popupPickerBody(const char* strId, float col[4],
                            const char* popupTitle) {
  if (popupTitle) {
    ImGui::TextUnformatted(_(popupTitle));
    ImGui::Separator();
  }
  // 与粒子面板完全一致: DisplayHSV + AlphaBar, 不传 NoLabel (避免 Current/Original)
  bool changed = false;
  if (ImGui::ColorPicker4(strId, col,
                          ImGuiColorEditFlags_DisplayHSV |
                              ImGuiColorEditFlags_AlphaBar))
    changed = true;
  return changed;
}

bool ColorPopupButton4(const char *strId, float col[4],
                       const char *popupTitle) {
  // 色块按钮 (粒子面板标准)
  ImVec4 btnColor(col[0], col[1], col[2], col[3]);
  float sz = ImGui::GetTextLineHeight() + 4.0f;
  bool clicked = ImGui::ColorButton(strId, btnColor,
                                    ImGuiColorEditFlags_AlphaPreview |
                                        ImGuiColorEditFlags_NoTooltip,
                                    ImVec2(sz, sz));
  // 点击按钮 → 打开 popup (与 ImGui 内置 ColorEdit4 完全一致)
  if (clicked)
    ImGui::OpenPopup(strId);
  bool changed = false;
  if (ImGui::BeginPopup(strId)) {
    if (popupPickerBody(strId, col, popupTitle))
      changed = true;
    ImGui::EndPopup();
  }
  return changed;
}

bool ColorPopupButton3(const char *strId, float col[3],
                       const char *popupTitle) {
  // 色块按钮 (粒子面板标准, 无 Alpha)
  ImVec4 btnColor(col[0], col[1], col[2], 1.0f);
  float sz = ImGui::GetTextLineHeight() + 4.0f;
  bool clicked = ImGui::ColorButton(strId, btnColor,
                                    ImGuiColorEditFlags_NoTooltip,
                                    ImVec2(sz, sz));
  if (clicked)
    ImGui::OpenPopup(strId);
  bool changed = false;
  if (ImGui::BeginPopup(strId)) {
    if (popupTitle) {
      ImGui::TextUnformatted(_(popupTitle));
      ImGui::Separator();
    }
    // RGB 版本: 不显示 AlphaBar
    if (ImGui::ColorPicker3(strId, col, ImGuiColorEditFlags_DisplayHSV))
      changed = true;
    ImGui::EndPopup();
  }
  return changed;
}

bool ColorPopupButton4WithPresets(const char *strId, float col[4],
                                  const char *popupTitle,
                                  const float (*presets)[4],
                                  int presetCount, int presetCols) {
  // 色块按钮 (粒子面板标准)
  ImVec4 btnColor(col[0], col[1], col[2], col[3]);
  float sz = ImGui::GetTextLineHeight() + 4.0f;
  bool clicked = ImGui::ColorButton(strId, btnColor,
                                    ImGuiColorEditFlags_AlphaPreview |
                                        ImGuiColorEditFlags_NoTooltip,
                                    ImVec2(sz, sz));
  if (clicked)
    ImGui::OpenPopup(strId);
  bool changed = false;
  if (ImGui::BeginPopup(strId)) {
    if (popupPickerBody(strId, col, popupTitle))
      changed = true;
    // 预设色块 (每行 presetCols 个)
    if (presets && presetCount > 0) {
      ImGui::Separator();
      for (int i = 0; i < presetCount; i++) {
        ImGui::PushID(i);
        ImVec4 pc(presets[i][0], presets[i][1], presets[i][2], presets[i][3]);
        if (ImGui::ColorButton("##preset", pc, ImGuiColorEditFlags_NoAlpha,
                               ImVec2(24, 24))) {
          col[0] = presets[i][0];
          col[1] = presets[i][1];
          col[2] = presets[i][2];
          col[3] = presets[i][3];
          changed = true;
        }
        ImGui::PopID();
        if ((i + 1) % presetCols != 0)
          ImGui::SameLine();
      }
    }
    ImGui::EndPopup();
  }
  return changed;
}

bool ColorPopupExternal4(const char *strId, bool clicked, float col[4],
                         const char *popupTitle) {
  if (clicked)
    ImGui::OpenPopup(strId);
  bool changed = false;
  if (ImGui::BeginPopup(strId)) {
    if (popupPickerBody(strId, col, popupTitle))
      changed = true;
    ImGui::EndPopup();
  }
  return changed;
}
