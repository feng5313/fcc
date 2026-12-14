// ============================================================================
// corner_about.cpp — 图片左下角「风吹吹 + 版本号」关于徽标实现 (#3078 #15550)
// ============================================================================
#include "corner_about.h"

#include "viewer.h"             // g_viewer(图片内容矩形/显示状态)
#include "busy_indicator.h"     // busy::active() — 同位提示让位
#include "watchdog.h"           // watchdog::stallBadgeVisible() — 卡死提示让位
#include "i18n.h"               // I18n::instance().currentLanguageCode()
#include "settings_ui.h"        // openSettingsToAbout()
#include "self_installer.h"     // g_installerMode/g_shareMode — 安装/分享程序常态显示(#15557)
#include "fcc_version.h"        // FCC_VERSION_STR
#include "desktop_wallpaper.h"  // desktopWallpaperIsActive()
#include "video_control_panel.h"  // videoControlPanelVisible() — 底部媒体面板让位(#15870)
#include "music_control_panel.h"  // musicControlPanelVisible()
#include "imgui.h"              // ImDrawList / CalcTextSizeA / Style

#include <cfloat>
#include <cmath>
#include <cstring>   // memcpy(逐字切分)

namespace editor { bool isEditorActive(); }  // photo_editor/editor.h(前置声明避免头依赖)

namespace cornerabout {

const char* appName() {
    return (I18n::instance().currentLanguageCode() == "zh_CN") ? "风吹吹" : "FCC";
}
const char* version() { return FCC_VERSION_STR; }

namespace {

float s_alpha = 0.0f;    // 淡入/淡出进度(0=隐藏) — 同右上角按钮淡入语义
bool s_hover = false;    // 悬停态(触发区内且无遮挡)
bool s_uiBlocked = false;  // 光标落在任意 UI 面板窗口上(覆盖处不显示)
bool s_want = false;     // 本帧期望显示态(悬停或常态; tickFade 目标)
double s_lastT = 0.0;    // 上一动画帧时刻
HitRect s_hit;           // 绘制期发布的命中矩形

constexpr float kInset = 8.0f;     // 与图片边缘的间距(同 busy 徽标内缩)
constexpr float kPadX = 6.0f;      // 徽标背景左右内边距
constexpr float kPadY = 7.0f;      // 上下内边距(留悬浮波浪起伏余量)
constexpr float kZonePad = 12.0f;  // hover 触发区外扩(同右上角按钮"摸得到")

struct Layout {
    float x1 = 0, y1 = 0, x2 = 0, y2 = 0;    // 背景矩形
    float nameX = 0, nameY = 0;              // 应用名左上角(版本由绘制入口垂直居中)
    float namePx = 0, verPx = 0;             // 字号(同信息栏口径 baseSize / *0.8)
    bool ok = false;
};

// 徽标几何: 锚图片内容矩形左下角内侧(任意角度旋转取屏幕 AABB), 钳制到屏幕
// 可见区(图片被拖出屏幕时徽标仍可见可点)。字体未就绪/无图片/编辑器等不适用。
Layout computeLayout() {
    Layout L;
    const auto& v = g_viewer;
    if (!v.dimsLoaded || v.baseW <= 0 || v.baseH <= 0 || !v.textureId) return L;
    if (editor::isEditorActive() || desktopWallpaperIsActive() || v.imageHidden) return L;
    // 输入路径(trackCursor)可能在 ImGui 上下文建立前被调用 → 无上下文直接跳过
    if (ImGui::GetCurrentContext() == nullptr) return L;
    ImFont* font = ImGui::GetFont();
    if (!font) return L;

    const float baseSize = ImGui::GetStyle().FontSizeBase;   // 同信息栏主字号
    L.namePx = baseSize;
    L.verPx = baseSize * 0.8f;
    const char* nm = appName();
    const char* vr = version();

    const float nameW = font->CalcTextSizeA(L.namePx, FLT_MAX, 0.0f, nm).x;
    const float nameH = font->CalcTextSizeA(L.namePx, FLT_MAX, 0.0f, nm).y;
    const float verW = font->CalcTextSizeA(L.verPx, FLT_MAX, 0.0f, vr).x;
    const float gap = font->CalcTextSizeA(L.namePx, FLT_MAX, 0.0f, " ").x;

    float ax, ay, aw, ah;
    v.displayQuadAABB(ax, ay, aw, ah);
    if (aw <= 1.0f || ah <= 1.0f) return L;

    const float tw = nameW + gap + verW;
    L.x1 = ax + kInset;
    L.y2 = ay + ah - kInset;
    L.x2 = L.x1 + tw + kPadX * 2.0f;
    L.y1 = L.y2 - (nameH + kPadY * 2.0f);
    // 钳制(越界整体平移, 不裁剪尺寸)
    if (L.x1 < 4.0f) { float d = 4.0f - L.x1; L.x1 += d; L.x2 += d; }
    if (L.y1 < 4.0f) { float d = 4.0f - L.y1; L.y1 += d; L.y2 += d; }
    if (L.x2 > v.screenW - 4.0f) { float d = L.x2 - (v.screenW - 4.0f); L.x1 -= d; L.x2 -= d; }
    if (L.y2 > v.screenH - 4.0f) { float d = L.y2 - (v.screenH - 4.0f); L.y1 -= d; L.y2 -= d; }

    L.nameX = L.x1 + kPadX;
    L.nameY = L.y1 + kPadY;
    L.ok = true;
    return L;
}

// 同位提示占用(busy 忙碌 / 看门狗卡死) → 徽标让位(提示优先显示)
bool hintOccupied() { return busy::active() || watchdog::stallBadgeVisible(); }

// (#15870 风主令) 底部媒体控制面板显示期间(含淡入淡出过渡) → 徽标让位隐藏。
// 面板与徽标同处画面底部一隅: 音乐→音乐面板, 动画(GIF/WebP/FCP/FBX骨骼)与
// 视频→视频面板(renderer 统一分发), 常驻徽标(安装版/分享版/内嵌图)会与面板
// 视觉重叠遮挡。面板淡出归零后徽标自动恢复(恢复走淡入)。
bool mediaPanelShown() {
    return videoControlPanelVisible() || musicControlPanelVisible();
}

// 常态显示场景(#15557 风主令): 无文件参数启动(内嵌 fcc.jpg) / 安装程序版 /
// 分享程序 → 左下角「风吹吹+版本」按钮不依赖悬停常驻(同位有提示时自动隐藏,
// 提示消失后恢复)。普通看图模式仍为悬停才显示。
bool persistent() {
    // embeddedDisplay = 无参数启动(出厂内嵌图, main_dx11.cpp 置位; 开发构建
    // currentSource 为 res/fcc.jpg 真实路径, 字符串判定不可靠)
    return selfinst::g_installerMode || selfinst::g_shareMode || g_viewer.embeddedDisplay;
}

// ── 「风吹吹+版本号」式样与悬浮特效(#15559 #3441: 8种特效均匀随机) ──────────
HoverEff s_eff[kSlotCount] = {};     // 本次悬浮选定的特效
bool s_wasHov[kSlotCount] = {};      // 上一帧悬浮态(取进入沿)
double s_effT[kSlotCount] = {};      // 进入沿时刻(Queue 特效本地时间基准)
uint32_t s_rng = 0;                  // xorshift32 随机态

uint32_t rngNext() {
    if (!s_rng) s_rng = (uint32_t)(GetTickCount64() * 2654435761ull) | 1u;
    s_rng ^= s_rng << 13;
    s_rng ^= s_rng >> 17;
    s_rng ^= s_rng << 5;
    return s_rng;
}

// 进入悬浮沿在8种特效中均匀随机选一(悬浮期保持, 避免逐帧抖动); 离开即复位。
// t=当前时刻, 进入沿记录到 s_effT(Queue 特效以此为零点做逐字错峰滑入)
HoverEff updateEff(int slot, bool hovering, double t) {
    if (slot < 0 || slot >= kSlotCount) return HoverEff::None;
    if (hovering && !s_wasHov[slot]) {
        s_eff[slot] = (HoverEff)(1u + (rngNext() % (uint32_t)kHoverEffCount));
        s_effT[slot] = t;
    }
    if (!hovering) s_eff[slot] = HoverEff::None;
    s_wasHov[slot] = hovering;
    return hovering ? s_eff[slot] : HoverEff::None;
}

// UTF-8 首字符字节数(逐字着色/起伏的切分口径)
int utf8Len(unsigned char c) {
    return c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
}

// 彩虹字色: 整体流速 + 逐字相位(色彩沿文字流动)
ImU32 rainbowCol(double t, int idx, float alpha) {
    float h = (float)(t * 0.35 + idx * 0.075);
    h -= std::floor(h);
    float r, g, b;
    ImGui::ColorConvertHSVtoRGB(h, 0.85f, 1.0f, r, g, b);
    return IM_COL32((int)(r * 255), (int)(g * 255), (int)(b * 255), (int)(255 * alpha));
}

// 字色透明度缩放(特效亮度作用于 baseCol 的 alpha 通道)
ImU32 scaleAlpha(ImU32 col, float a) {
    int ba = (int)((col >> 24) & 0xFFu);
    return (col & 0x00FFFFFFu) | ((ImU32)(ba * a) << 24);
}

// 向白色混合(星闪的高光提亮)
ImU32 blendWhite(ImU32 col, float k) {
    int r = (col >> 16) & 0xFF, g = (col >> 8) & 0xFF, b = col & 0xFF;
    r += (int)((255 - r) * k); g += (int)((255 - g) * k); b += (int)((255 - b) * k);
    return IM_COL32(r, g, b, (int)((col >> 24) & 0xFFu));
}

// 单段文字绘制(粗体=偏移1px重绘, 同信息栏 #10882); eff=悬浮动态特效; 返回结束 x。
// effT=进入沿以来的本地秒数(Queue 特效零点; 其余特效不用)
float drawRun(ImDrawList* dl, double t, double effT, float x, float y, ImFont* font, float px,
              const char* s, ImU32 baseCol, float alpha, bool bold, HoverEff eff, int& idx) {
    if (eff == HoverEff::None) {
        dl->AddText(font, px, ImVec2(x, y), baseCol, s);
        if (bold) dl->AddText(font, px, ImVec2(x + 1.0f, y), baseCol, s);
        return x + font->CalcTextSizeA(px, FLT_MAX, 0.0f, s).x;
    }
    constexpr float kWaveAmp = 0.16f;   // 波浪振幅(×字号)
    const char* p = s;
    while (*p) {
        const int n = utf8Len((unsigned char)*p);
        char buf[5] = {};
        memcpy(buf, p, (size_t)n);
        const ImVec2 sz = font->CalcTextSizeA(px, FLT_MAX, 0.0f, buf);
        float ox = 0.0f, oy = 0.0f;
        float drawPx = px;   // 绘制字号(ScaleWave 逐字缩放; 步进仍按基准 px 防布局抖动)
        ImU32 col = baseCol;
        switch (eff) {
        case HoverEff::Wave:   // 波浪: 逐字垂直起伏
            oy = sinf((float)(t * 3.2) + (float)idx * 0.75f) * (px * kWaveAmp);
            break;
        case HoverEff::Rainbow:   // 彩虹: 逐字换色流动
            col = rainbowCol(t, idx, alpha);
            break;
        case HoverEff::Blink: {   // 闪烁: 逐字错相透明度闪动
            float f = sinf((float)(t * 9.0) + (float)idx * 2.4f);
            col = scaleAlpha(col, 0.35f + 0.65f * (0.5f + 0.5f * f));
            break;
        }
        case HoverEff::Jump:      // 跳动: 逐字垂直跳跃(|sin|弹跳, 振幅大于波浪)
            oy = -fabsf(sinf((float)(t * 4.2) + (float)idx * 0.9f)) * (px * 0.35f);
            break;
        case HoverEff::Shake: {   // 抖动: 伪随机 x/y 高频抖动
            ox = sinf((float)(t * 13.7) + (float)idx * 7.13f) * (px * 0.08f);
            oy = sinf((float)(t * 11.3) + (float)idx * 4.77f) * (px * 0.08f);
            break;
        }
        case HoverEff::ScaleWave: { // 缩放波浪: 逐字小幅缩放依次起伏成波(围绕垂直中心)
            float s = 1.0f + 0.12f * sinf((float)(t * 3.0) - (float)idx * 0.7f);
            drawPx = px * s;
            oy += (px - drawPx) * 0.5f;   // 顶对齐→缩放围绕垂直中心补偿
            break;
        }
        case HoverEff::Queue: { // 排队: 字符依次从右到左快速移动到位, 保持后依次向左移动淡出(周期循环)
            constexpr float kStag = 0.10f;     // 逐字错峰间隔(s)
            constexpr float kSlide = 0.22f;    // 滑入/滑出时长(s, 快速)
            constexpr float kExitBase = 1.90f; // 出场基准(末字到位+保持后)
            constexpr float kCycle = 3.60f;    // 周期(s)
            const float ct = fmodf((float)effT, kCycle);
            const float ei = (float)idx * kStag;   // 本字入场起步时刻
            float a = 1.0f;
            if (ct < ei) {                        // 未入场: 待命于右侧隐藏
                ox = px * 3.0f; a = 0.0f;
            } else if (ct < ei + kSlide) {        // 从右侧滑入到位(同步淡入)
                float p = (ct - ei) / kSlide;
                ox = (1.0f - p) * px * 3.0f; a = p;
            } else if (ct < kExitBase + ei) {     // 到位保持
                ox = 0.0f; a = 1.0f;
            } else if (ct < kExitBase + ei + kSlide) {  // 依次向左移动淡出
                float q = (ct - kExitBase - ei) / kSlide;
                ox = -q * px * 3.0f; a = 1.0f - q;
            } else {                              // 已淡出(周期尾)
                ox = -px * 3.0f; a = 0.0f;
            }
            col = scaleAlpha(col, a);
            break;
        }
        case HoverEff::Twinkle: { // 星闪: 逐字独立伪随机白色锐闪
            float f = sinf((float)(t * 5.0) + (float)idx * 31.7f);
            if (f > 0.0f) { float k = f * f; k *= k; col = blendWhite(col, k * k); }
            break;
        }
        }
        dl->AddText(font, drawPx, ImVec2(x + ox, y + oy), col, buf);
        if (bold) dl->AddText(font, drawPx, ImVec2(x + 1.0f + ox, y + oy), col, buf);
        x += sz.x;
        p += n;
        ++idx;
    }
    return x;
}

}  // namespace

float drawNameVersion(ImDrawList* dl, double t, float x, float y, float namePx, float verPx,
                      float alpha, bool hovering, int slot) {
    ImFont* font = ImGui::GetFont();
    if (!font) return x;
    const HoverEff eff = updateEff(slot, hovering, t);
    const double effT = t - s_effT[slot];   // 进入沿本地时间(Queue 零点)
    const int a = (int)(255.0f * alpha);
    const float nameH = font->CalcTextSizeA(namePx, FLT_MAX, 0.0f, appName()).y;
    const float verH = font->CalcTextSizeA(verPx, FLT_MAX, 0.0f, version()).y;
    int idx = 0;   // 逐字序号(特效相位; 名与版本连续计数=整体流动)
    const float nx = drawRun(dl, t, effT, x, y, font, namePx, appName(), IM_COL32(80, 220, 80, a),
                              alpha, true, eff, idx);
    const float gap = font->CalcTextSizeA(namePx, FLT_MAX, 0.0f, " ").x;
    return drawRun(dl, t, effT, nx + gap, y + (nameH - verH) * 0.5f, font, verPx, version(),
                    IM_COL32(80, 160, 255, a), alpha, false, eff, idx);
}

float nameLineHeight(float namePx) {
    ImFont* font = ImGui::GetFont();
    return font ? font->CalcTextSizeA(namePx, FLT_MAX, 0.0f, appName()).y : 0.0f;
}

HoverEff hoverEff(int slot, bool hovering) { return updateEff(slot, hovering, g_viewer.currentTime); }

float drawTextRun(ImDrawList* dl, double t, double effT, float x, float y, float px, const char* s,
                  ImU32 baseCol, float alpha, bool bold, HoverEff eff, int& idx) {
    ImFont* font = ImGui::GetFont();
    if (!font) return x;
    return drawRun(dl, t, effT, x, y, font, px, s, baseCol, alpha, bold, eff, idx);
}

bool updateHover(const POINT& cursor, bool uiBlocked) {
    s_uiBlocked = uiBlocked;
    const Layout L = computeLayout();
    bool hov = false;
    if (L.ok) {
        hov = (float)cursor.x >= L.x1 - kZonePad && (float)cursor.x <= L.x2 + kZonePad &&
              (float)cursor.y >= L.y1 - kZonePad && (float)cursor.y <= L.y2 + kZonePad;
    }
    s_hover = hov;

    // 期望显示态: 悬停(看图模式) 或 常态(内嵌图/安装版/分享版); 同位提示占用则让位。
    // (#15563 风主令修复) 光标落在任意 UI 面板上不再隐藏徽标 —— 面板通常在别处,
    // 旧条件使鼠标一碰到面板就消失; 覆盖处的点击交由 hitRect.valid=false 让位给面板。
    // (#15870 风主令) 底部媒体控制面板(音乐/动画/视频)显示期间徽标让位不显示
    // (与光标位置无关, 面板淡出后自动恢复)。
    const bool want = L.ok && !hintOccupied() && !mediaPanelShown() && (hov || persistent());
    // 翻转沿(熄灭或点亮)必须唤醒一帧: 静止场景主循环无渲染帧, 淡入/淡出动画
    // (tickFade)无从推进, 徽标会冻结在屏幕上(已呈现帧持久保持)。点亮沿同需
    // (面板/提示消失后徽标恢复淡入)。
    if (want != s_want) g_viewer.needsUpdate = true;
    s_want = want;
    return hov;
}

void tickFade() {
    const double t = g_viewer.currentTime;
    const float target = s_want ? 1.0f : 0.0f;
    if (s_alpha == target) { s_lastT = t; return; }
    float dt = (float)(t - s_lastT);
    if (dt < 0.0f) dt = 0.0f;
    if (dt > 0.25f) dt = 0.25f;   // 长帧(切图/卡顿)钳制, 防跳变
    s_lastT = t;
    const float speed = target > s_alpha ? 8.0f : 5.0f;   // 淡入~0.13s/淡出~0.2s
    const float step = speed * dt;
    const float diff = target - s_alpha;
    if (std::fabs(diff) <= step) s_alpha = target;
    else s_alpha += (diff > 0.0f ? step : -step);
    g_viewer.needsUpdate = true;  // 动画期续帧(离开触发区后淡出仍需帧擦除)
}

void draw() {
    s_hit = HitRect{};
    // 同位提示占用(busy/卡死)或底部媒体面板显示 → 立即让位不绘制(不与提示/
    // 面板交叉淡出); 仅鼠标离开(看图模式)时走淡出动画。其它 UI 面板覆盖不
    // 影响显示(#15563)。
    if (s_alpha <= 0.01f || hintOccupied() || mediaPanelShown()) return;
    const Layout L = computeLayout();
    if (!L.ok) return;

    // BackgroundDrawList(同 busy 徽标): 低于所有 ImGui 窗口/面板, 不被遮挡
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    const float a = s_alpha;
    dl->AddRectFilled(ImVec2(L.x1, L.y1), ImVec2(L.x2, L.y2),
                      IM_COL32(0, 0, 0, (int)(170 * a)), 4.0f);
    // 式样统一入口(绿粗体名 + 蓝版本, 悬浮随机8种特效) — #15559 与音乐/视频面板同源
    drawNameVersion(dl, g_viewer.currentTime, L.nameX, L.nameY, L.namePx, L.verPx, a,
                    s_hover, kSlotCorner);

    s_hit.x1 = L.x1; s_hit.y1 = L.y1; s_hit.x2 = L.x2; s_hit.y2 = L.y2;
    // 可点条件: 显示中且光标未被 ImGui 面板接管(面板覆盖处点击归面板, #15563)
    s_hit.valid = s_want && !s_uiBlocked;
}

const HitRect& hitRect() { return s_hit; }

}  // namespace cornerabout
