// ============================================================================
// 统一滑动条控件实现 — 见 ui_slider.h (#2679)
// 滑条本体逻辑（布局/步进/归整）只在此处一份，各面板经 Opts 复用。
// ============================================================================
#include "ui_slider.h"

#include "i18n.h"          // _() 按钮行标签译文
#include "panel_snap.h"    // psnap::noteDemand 单向宽度模式需求登记(#3070 F7)
#include "ui_theme.h"      // uiPx 字号等比像素(#3473 滑条最小宽)
#include "ui_tooltip.h"    // uiTip 统一 hover 提示

#include <cfloat>
#include <type_traits>

namespace uisl {

// 微调按钮：repeat=true 长按连续步进（首次点击立即触发）
static bool stepBtn(const char *label, const ImVec2 &size, bool repeat) {
  if (repeat) {
    ImGui::PushButtonRepeat(true);
    bool clicked = ImGui::Button(label, size);
    ImGui::PopButtonRepeat();
    return clicked;
  }
  return ImGui::Button(label, size);
}

// 值归整到步进整数倍（就近）；倍数用整数运算，避免浮点残差累积。
// 边界非倍数时由调用方再 clamp 优先边界。
template <typename T>
static T snapVal(T v, float step) {
  long long k = std::llround((double)v / (double)step);
  return (T)((double)k * (double)step);
}

// 滑条宽度：显式 width 优先；useItemWidth→CalcItemWidth 域扣两侧按钮；
// 否则用 ContentRegionAvail 扣按钮+右标签预留（可选 ratioCap 上限）
// itemWidth: 调用方(rowImpl)在首个控件提交前捕获的 CalcItemWidth() —
// NextItemData(SetNextItemWidth) 会被本组合首个 ItemAdd(微调按钮)消费
// (imgui.cpp ItemAdd: "Lightweight clear of SetNextItemXXX data")，此处
// 再调 CalcItemWidth() 已回退 DC.ItemWidth，调用方设置的宽度将失效 (#2786)。
// 滑条最小宽(#3473): 非中文长译文使 labelReserve 增大吃掉可用宽, 滑条很短很丑;
// 以固定最小宽为下限(随字号等比)。面板宽侧经 noteDemand 登记 D+minSliderW 紧凑
// 撑宽(非翻倍凑"一半"), 行总宽 D+w 不超内容区不截断。150→100: 风主实测工具面板
// (长译文统一标签列主导)仍太宽空白多, 收窄面板同时保滑条可用(>65不很短)。
static float minSliderW() { return uiPx(100.0f); }

static float sliderWidth(const Opts &o, float btnW, float labelReserve,
                         float itemWidth) {
  if (o.width >= 0.0f) return (std::max)(40.0f, o.width);
  float w;
  if (o.useItemWidth) {
    // 调用方 PushItemWidth 显式定宽域(如半面板行宽): 行宽已由调用方给定,
    // 不得再套最小宽下限把滑条顶回致整行溢出面板(#3473)
    w = itemWidth - 2.0f * btnW - 4.0f;
  } else {
    float avail = ImGui::GetContentRegionAvail().x;
    float gaps = 2.0f * 2.0f + (o.labelRight ? ImGui::GetStyle().ItemSpacing.x : 0.0f);
    w = avail - 2.0f * btnW - labelReserve - gaps;
    if (o.widthRatioCap > 0.0f)
      w = (std::min)(w, avail * o.widthRatioCap - 2.0f * btnW - 4.0f);
    w = (std::max)(w, minSliderW());
  }
  return (std::max)(w, 40.0f);
}

// 右侧标签：shown 截断"##"后缀（行控件惯例，label本身含##隐藏标识）
static void drawLabelRight(const char *shown, const Opts &o) {
  ImGui::SameLine();
  if (o.alignLabel) ImGui::AlignTextToFramePadding();
  const char *hash = strstr(shown, "##");
  if (hash)
    ImGui::TextUnformatted(shown, hash);
  else
    ImGui::TextUnformatted(shown);
}

template <typename T>
static bool rowImpl(const char *label, T *v, T mn, T mx, const Opts &o,
                    Result *res, bool isInt, const char *defFmt) {
  const float btnW = ImGui::GetFrameHeight() * 0.7f;
  const char *fmt = o.fmt ? o.fmt : defFmt;
  const float step = alignedStep((float)mn, (float)mx, fmt, o.step, o.stepFloor, isInt);
  // (#3473) 标签剥离括号内容(非中文译文宽度瓶颈); PushID 仍用原 label 保 ID 稳定
  const std::string shownBuf = stripParens(o.shown ? o.shown : label);
  const char *shown = shownBuf.c_str();
  float labelReserve = 0.0f;
  if (o.labelRight) {
    const char *hash = strstr(shown, "##");
    // 预留必须覆盖实际渲染宽: 右侧标签按文本实测宽输出(无列裁剪), 长译文超过
    // 统一列宽时行总宽超出内容区 → AlwaysAutoResize 面板被撑宽 → avail 增大 →
    // 滑条又变宽, 每帧线性膨胀直到屏宽上限 (i18n 非 CJK 语言反馈环 bug)。
    float tw = ImGui::CalcTextSize(shown, hash).x;
    if (o.labelW >= 0.0f) tw = (std::max)(o.labelW, tw);
    labelReserve = tw + ImGui::GetStyle().ItemSpacing.x + o.labelPad;
  }
  // (#3473) 内在需求宽登记(F7单向模式, 见 panel_snap.h): 面板内容宽=D+minSliderW
  // (紧凑撑宽, 非翻倍凑一半); D=双微调按钮+间距+右标签预留(全由文字/样式实测,
  // 与面板宽无关→无自引用)。pw模式面板经 demandPrev 取用撑宽。
  if (!o.useItemWidth && o.width < 0.0f) {
    const float gaps = 4.0f + (o.labelRight ? ImGui::GetStyle().ItemSpacing.x : 0.0f);
    psnap::noteDemand(2.0f * btnW + gaps + labelReserve + minSliderW()
                      + ImGui::GetStyle().WindowPadding.x * 2.0f
                      + ImGui::GetStyle().ScrollbarSize);
  }
  const T prev = *v;
  bool stepped = false, dragDone = false, hovered = false, edit = false;

  if (o.disabled) ImGui::BeginDisabled();
  ImGui::PushID(label);
  // 宽度域在首个控件提交前捕获（见 sliderWidth 注释）：
  // 必须先于 stepBtn("<") 的 ItemAdd，否则 NextItemWidth 被消费
  const float itemWidth = ImGui::CalcItemWidth();
  if (stepBtn("<", {btnW, 0}, o.repeat)) {
    T nv = snapVal(std::clamp(*v - (T)step, mn, mx), step);
    *v = std::clamp(nv, mn, mx);
    stepped = true;
  }
  ImGui::SameLine(0, 2);
  ImGui::SetNextItemWidth(sliderWidth(o, btnW, labelReserve, itemWidth));
  if constexpr (std::is_same_v<T, int>)
    edit = ImGui::SliderInt("##s", v, mn, mx, fmt);
  else
    edit = ImGui::SliderFloat("##s", v, (float)mn, (float)mx, fmt);
  hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
  dragDone = ImGui::IsItemDeactivatedAfterEdit();
  if (edit)  // 拖动落值同样归整到步进网格（未触碰时保留原值，不误改持久化配置）
    *v = std::clamp(snapVal(*v, step), mn, mx);
  ImGui::SameLine(0, 2);
  if (stepBtn(">", {btnW, 0}, o.repeat)) {
    T nv = snapVal(std::clamp(*v + (T)step, mn, mx), step);
    *v = std::clamp(nv, mn, mx);
    stepped = true;
  }
  ImGui::PopID();
  if (o.disabled) ImGui::EndDisabled();
  if (o.labelRight) drawLabelRight(shown, o);

  const bool changed = (*v != prev);
  if (res) {
    res->changed = changed;
    res->stepped = stepped;
    res->dragDone = dragDone;
    res->hovered = hovered;
  }
  return changed;
}

bool sliderFloat(const char *label, float *v, float mn, float mx, const Opts &o,
                 Result *res) {
  return rowImpl(label, v, mn, mx, o, res, false, "%.3f");
}

bool sliderInt(const char *label, int *v, int mn, int mx, const Opts &o,
               Result *res) {
  return rowImpl(label, v, mn, mx, o, res, true, "%d");
}

// double：本 ImGui 版无 SliderDouble → float 中转，写回时按步进归整
bool sliderDouble(const char *label, double *v, double mn, double mx,
                  const Opts &o, Result *res) {
  float f = (float)*v;
  Result r;
  rowImpl(label, &f, (float)mn, (float)mx, o, &r, false, "%.3f");
  if (r.changed || r.stepped) {
    float step = alignedStep((float)mn, (float)mx, o.fmt ? o.fmt : "%.3f",
                             o.step, o.stepFloor, false);
    *v = snapVal((double)f, step);
  }
  if (res) *res = r;
  return r.changed;
}

// 下拉框 + 左右微调按钮 (#14295)：< ±1项 > + 下拉框 + [右侧标签]；
// 宽度域/按钮/标签布局与滑条完全同构（sliderWidth/drawLabelRight 复用）。
bool comboInt(const char *label, int *v, const char *const *items, int count,
              const Opts &o, Result *res) {
  if (!items || count <= 0) {
    if (res) *res = Result{};
    return false;
  }
  if (*v < 0 || *v >= count) *v = 0;  // 列表变短/初值越界复位
  const float btnW = ImGui::GetFrameHeight() * 0.7f;
  // (#3473) 标签剥离括号内容(非中文译文宽度瓶颈); PushID 仍用原 label 保 ID 稳定
  const std::string shownBuf = stripParens(o.shown ? o.shown : label);
  const char *shown = shownBuf.c_str();
  float labelReserve = 0.0f;
  if (o.labelRight) {
    const char *hash = strstr(shown, "##");
    // 预留必须覆盖实际渲染宽: 右侧标签按文本实测宽输出(无列裁剪), 长译文超过
    // 统一列宽时行总宽超出内容区 → AlwaysAutoResize 面板被撑宽 → avail 增大 →
    // 滑条又变宽, 每帧线性膨胀直到屏宽上限 (i18n 非 CJK 语言反馈环 bug)。
    float tw = ImGui::CalcTextSize(shown, hash).x;
    if (o.labelW >= 0.0f) tw = (std::max)(o.labelW, tw);
    labelReserve = tw + ImGui::GetStyle().ItemSpacing.x + o.labelPad;
  }
  // (#3473) 内在需求宽登记(与 rowImpl 同构, 见 panel_snap.h F7单向模式)
  if (!o.useItemWidth && o.width < 0.0f) {
    const float gaps = 4.0f + (o.labelRight ? ImGui::GetStyle().ItemSpacing.x : 0.0f);
    psnap::noteDemand(2.0f * btnW + gaps + labelReserve + minSliderW()
                      + ImGui::GetStyle().WindowPadding.x * 2.0f
                      + ImGui::GetStyle().ScrollbarSize);
  }
  const int prev = *v;
  bool stepped = false, hovered = false;

  if (o.disabled) ImGui::BeginDisabled();
  ImGui::PushID(label);
  // 宽度域须在首个 ItemAdd(微调按钮)前捕获（同 rowImpl，#2786）
  const float itemWidth = ImGui::CalcItemWidth();
  if (stepBtn("<", {btnW, 0}, o.repeat)) {
    if (*v > 0) { *v -= 1; stepped = true; }
  }
  ImGui::SameLine(0, 2);
  ImGui::SetNextItemWidth(sliderWidth(o, btnW, labelReserve, itemWidth));
  if (o.popupMaxItems >= 0) {  // 长列表全显(同旧 Combo popup_max_height_in_items)
    const ImGuiStyle &st = ImGui::GetStyle();
    const float maxH = (ImGui::GetFontSize() + st.ItemSpacing.y) *
                           (float)o.popupMaxItems -
                       st.ItemSpacing.y + st.WindowPadding.y * 2.0f;
    ImGui::SetNextWindowSizeConstraints(ImVec2(0, 0), ImVec2(FLT_MAX, maxH));
  }
  if (ImGui::BeginCombo("##c", items[*v] ? items[*v] : "")) {
    for (int i = 0; i < count; i++) {
      const bool sel = (*v == i);
      if (ImGui::Selectable(items[i] ? items[i] : "", sel)) *v = i;
      if (sel) ImGui::SetItemDefaultFocus();
    }
    ImGui::EndCombo();
  }
  // 弹层关闭时 LastItemData = 下拉框本体（悬停提示用）；开启时鼠标在弹层内，恒不记
  hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
  ImGui::SameLine(0, 2);
  if (stepBtn(">", {btnW, 0}, o.repeat)) {
    if (*v + 1 < count) { *v += 1; stepped = true; }
  }
  ImGui::PopID();
  if (o.disabled) ImGui::EndDisabled();
  if (o.labelRight) drawLabelRight(shown, o);

  const bool changed = (*v != prev);
  if (res) {
    res->changed = changed;
    res->stepped = stepped;
    res->hovered = hovered;
  }
  return changed;
}

// ── (#3070 F7) 统一按钮行(见 ui_slider.h 声明) ─────────────────────────────────
float btnIdealW(const char *label) {
  const char *hash = strstr(label, "##");   // "##" 后缀只作 ID, 不显示
  return ImGui::CalcTextSize(label, hash).x + ImGui::GetStyle().FramePadding.x * 2.0f;
}

int buttonRow(const char *const *labels, int n, const char *tip) {
  if (n <= 0) return -1;
  const ImGuiStyle &sty = ImGui::GetStyle();
  float maxIdeal = 0.0f;
  for (int i = 0; i < n; i++) maxIdeal = std::max(maxIdeal, btnIdealW(_(labels[i])));
  // 内在需求宽登记(面板宽度单向模式, 见 panel_snap.h): n×最长按钮 + n×间距 + 内边距
  psnap::noteDemand(n * maxIdeal + n * sty.ItemSpacing.x + sty.WindowPadding.x * 2.0f);
  float avail = ImGui::GetContentRegionAvail().x;
  float bw = std::max((avail - n * sty.ItemSpacing.x) / n, maxIdeal);
  int hit = -1;
  for (int i = 0; i < n; i++) {
    if (ImGui::Button(_(labels[i]), ImVec2(bw, 0))) hit = i;
    if (tip && ImGui::IsItemHovered()) uiTip("%s", tip);
    if (i + 1 < n) ImGui::SameLine(0, sty.ItemSpacing.x);   // 尾随间距已在 bw 里预留
  }
  return hit;
}

}  // namespace uisl
