#pragma once
// ============================================================================
// 统一滑动条/下拉框控件（带左右微调按钮）— 全项目行控件逻辑唯一实现处 (#2679/#14295)
//   < 按钮 + 滑条|下拉框 + > 按钮 + [右侧标签]；滑条微调步进恒为10的整数次方，
//   调节结果归整为步进的整数倍（滑条落值/按钮步进都对齐）；下拉框按 ±1 项步进。
// 各面板差异（宽度域、标签列宽、长按重复、disabled、副作用）由 Opts 表达。
// ============================================================================
#include <imgui.h>
#include <cmath>
#include <algorithm>
#include <cstring>
#include <string>

namespace uisl {

// (#3473) 剥离标签中的括号内容 "(…)"/"（…）"(含尾随空格): 括号描述是非中文译文
// 撑宽面板的瓶颈, 所有面板所有语言统一按剥离后的短文本计算宽度并显示。
// UTF-8 全角括号(（=EF BC 88, ）=EF BC 89)与 ASCII 括号均支持; 不嵌套(跳到匹配闭括号)。
inline std::string stripParens(const char *s) {
  if (!s) return {};
  // 解码一个 UTF-8 码点, 返回其字节数
  auto decode = [](const unsigned char *q, unsigned &cp) -> int {
    unsigned c = *q;
    if (c < 0x80) { cp = c; return 1; }
    int ex; unsigned acc;
    if ((c & 0xE0) == 0xC0) { ex = 1; acc = c & 0x1Fu; }
    else if ((c & 0xF0) == 0xE0) { ex = 2; acc = c & 0x0Fu; }
    else if ((c & 0xF8) == 0xF0) { ex = 3; acc = c & 0x07u; }
    else { cp = c; return 1; }
    for (int i = 1; i <= ex && q[i]; i++) acc = (acc << 6) | (q[i] & 0x3Fu);
    cp = acc; return ex + 1;
  };
  std::string out;
  const unsigned char *p = (const unsigned char *)s;
  while (*p) {
    unsigned cp; int n = decode(p, cp);
    if (cp == '(' || cp == 0xFF08) {
      const unsigned char *q = p + n;
      while (*q) { unsigned c2; int n2 = decode(q, c2); if (c2 == ')' || c2 == 0xFF09) break; q += n2; }
      if (*q) { unsigned c3; q += decode(q, c3); }  // 跳过闭括号
      p = q;
    } else {
      out.append((const char *)p, n);
      p += n;
    }
  }
  while (!out.empty() && out.back() == ' ') out.pop_back();  // 括号前通常有空格
  return out;
}

// 步进推导（也供调试/RPC查询）：期望步进 raw (=explicit>0 ? explicit : (mx-mn)/1000)
// → 最近的10的整数次方，且不低于 floor（默认由 fmt 小数位推导；整型→1）。
// floor 保证每次微调在显示精度上可见变化（如 0-360 显示 %.0f → 步进至少1）。
inline int fmtDecimals(const char *fmt) {
  if (!fmt) return -1;
  const char *dot = strchr(fmt, '.');
  if (!dot) return -1;  // "%d"/纯文本格式 → 无小数位信息
  int val = 0;
  for (int i = 1; dot[i] >= '0' && dot[i] <= '9'; i++)
    val = val * 10 + (dot[i] - '0');
  return val;
}

inline float alignedStep(float mn, float mx, const char *fmt, float explicitStep,
                         float stepFloor, bool isInt) {
  float raw = explicitStep > 0.0f ? explicitStep : (mx - mn) * 0.001f;
  int dec = fmtDecimals(fmt);
  // 显示精度决定步进下限：fmt含'.'→10^-dec（"%.0f"→1，整数显示必须整格变化）；
  // 无小数信息（"%d"/纯文本前缀）→整型滑条取1，浮点滑条不设下限
  float floorStep = stepFloor >= 0.0f
                        ? stepFloor
                        : (dec >= 0 ? (float)std::pow(10.0, -dec) : (isInt ? 1.0f : 0.0f));
  float s = raw > 0.0f ? (float)std::pow(10.0, std::floor(std::log10(raw) + 0.5)) : floorStep;
  if (s < floorStep) s = floorStep;  // floorStep 本身为10幂(或1) → 结果仍为10幂
  return s;
}

struct Opts {
  const char *fmt = nullptr;   // 显示格式；nullptr→默认("%.3f"/"%d")
  float step = 0.0f;           // >0: 显式期望步进(仍对齐到10幂)；0: 按(mx-mn)/1000推
  float stepFloor = -1.0f;     // >=0: 步进下限覆盖；-1: 由fmt精度推(整型→1)
  const char *shown = nullptr; // 显示标签；nullptr→label（label恒作 PushID 键）
  bool labelRight = true;      // false: 不输出右侧标签（调用方自备左右文字）
  float labelW = -1.0f;        // >=0: 固定标签列宽（列对齐）；-1: 按 shown 实测宽
  float labelPad = 0.0f;       // 右标签额外预留宽度（编辑器面板惯例 8）
  bool alignLabel = false;     // AlignTextToFramePadding（捕获面板惯例）
  bool useItemWidth = true;    // true: CalcItemWidth()扣两侧按钮；false: ContentRegionAvail 扣按钮+标签
  float width = -1.0f;         // >=0: 显式滑条宽（优先于两种推导，弹窗精确布局用）
  float widthRatioCap = 0.0f;  // >0: 滑条宽 ≤ avail*ratioCap-2*btnW-4（天气面板 62%）
  int popupMaxItems = -1;      // >=0: 下拉弹层最多显示n项(长列表全显, 同旧Combo第5参)
  bool repeat = true;          // 长按连续步进；false=单次点击（均衡器防爆音）
  bool disabled = false;       // BeginDisabled 包裹整行
};

struct Result {
  bool changed = false;   // 值真实变化（含拖动中；非每帧误报）
  bool stepped = false;   // 微调按钮点击（本次归整后的值已为步进整数倍）
  bool dragDone = false;  // 拖动结束(IsItemDeactivatedAfterEdit) — 落盘时机用
  bool hovered = false;   // 滑条本体 hover（组合控件后 IsItemHovered 指向末按钮）
};

bool sliderFloat(const char *label, float *v, float mn, float mx,
                 const Opts &o = {}, Result *res = nullptr);
bool sliderInt(const char *label, int *v, int mn, int mx, const Opts &o = {},
               Result *res = nullptr);
bool sliderDouble(const char *label, double *v, double mn, double mx,
                  const Opts &o = {}, Result *res = nullptr);

// 下拉框 + 左右微调按钮（布局/宽度/右侧标签与滑条同构）：
// items[i] = 第 i 项显示名，v = 选中下标 [0,count)（越界复位为 0）。
// < / > 按 ±1 项步进（长按重复，到头不动）；预览文本仅当帧渲染，临时指针可用。
bool comboInt(const char *label, int *v, const char *const *items, int count,
              const Opts &o = {}, Result *res = nullptr);

// ── (#3070 F7) 统一按钮行(全项目通用, 禁止再裸写"avail 填满 + SameLine 循环") ──
// 面板宽度自引用反馈环根因与根治口径见 panel_snap.h「面板宽度单向模式」注释。
// n 个等宽文本按钮铺满可用宽: 自动预留 n 个 ItemSpacing(含最后一次 SameLine 的尾随
// 推进) → 行总宽恒 ≤ avail; 标签走 _() i18n("##" 后缀只作 ID 不显示); hover 统一 tip。
// 同时把该行内在需求宽(n×最长按钮理想宽 + n×间距 + 面板左右内边距)登记到面板 pw
// 下限(psnap::noteDemand) → 长译文裁而不断, 也不会撑宽面板。返回被点按钮下标(-1=无)。
int buttonRow(const char *const *labels, int n, const char *tip = nullptr);

// 文本按钮显示宽("##" 后缀不显示) + 左右 FramePadding —— 自绘/自然宽按钮行登记需求用
float btnIdealW(const char *label);

}  // namespace uisl
