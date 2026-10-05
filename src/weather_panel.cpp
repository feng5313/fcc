// ============================================================================
// weather_panel.cpp — 天气/天空/海洋 配置 UI (ImGui 分区, 双入口复用)
//
// 入口1: 局部物体属性面板 (settings_ui.cpp curve physics 窗口) — 选择
//        「天空」属性 → skySection(); 「水面」属性 → waterSection()
//        (水面可选 海洋/水波 两种模式)。
// 入口2: K键 / 右键菜单独立窗口 drawWeatherPanel() (分区组合)。
// 编辑直接写 weather::params() (主循环 autoSaveIfChanged 自动持久化到
// 本图 .fcc.json "weather" 节)。
// 特效质量跟随全局特效级别 (aq), 面板不再单独设置 (#2100 反馈#3)。
// ============================================================================
#include "weather_system.h"
#include "config.h"
#include "curve.h"            // hasSkySurfaceCurves/hasWaterSurfaceCurves
#include "viewer.h"
#include "i18n.h"             // _() 状态词条翻译
#include "keybind_system.h"
#include "log.h"
#include "imgui.h"
#ifdef FCC_USE_DX11
#include "dx11_context.h"     // g_fastRenderMode
#endif

#include <algorithm>   // std::clamp/std::max
#include <cmath>
#include <cstdio>
#include <cstring>    // strstr/strchr
#include <string>
#include <tuple>

extern ViewerState g_viewer;

namespace weather {
bool g_weatherPanelJustOpened = false;
} // namespace weather

void weatherTogglePanel() {
    g_config.weatherPanelOpen = !g_config.weatherPanelOpen;
    if (g_config.weatherPanelOpen)
        weather::g_weatherPanelJustOpened = true;
}

namespace weather {
namespace ui {

// ── 带左右微调按钮的滑条 (布局同特效/编辑器面板 pSliderFloat/sliderRow) ──
// [<按钮][滑条][>按钮][右侧标签]; 长按按 io.KeyRepeatRate 重复
static bool wRepeatButton(const char* label, const ImVec2& size) {
    ImGui::PushButtonRepeat(true);
    bool clicked = ImGui::Button(label, size);
    ImGui::PopButtonRepeat();
    return clicked;
}

// 滑条右侧的可见标签: label中"##"之前的部分
static void wLabelRight(const char* label) {
    const char* hash = strstr(label, "##");
    ImGui::SameLine();
    if (hash)
        ImGui::TextUnformatted(label, hash);
    else
        ImGui::TextUnformatted(label);
}

// fmt 小数位数 ("%d"→0, "%.0f"→0, "%.2f"→2): 取'.'后精度数值而非字符数
static int fmtDecimals(const char* fmt) {
    const char* dot = strchr(fmt, '.');
    if (!dot) return 0;
    int val = 0;
    for (int i = 1; dot[i] >= '0' && dot[i] <= '9'; i++)
        val = val * 10 + (dot[i] - '0');
    return val;
}

// 带左右微调按钮的浮点滑条 (滑条+按钮占可用宽度62%, 标签随其后)
// 步进=max(域宽/1000, fmt末位精度): 本面板域宽与显示精度不配套
// (如方位0-360显示%.0f, 域宽/1000=0.36点击后显示不变), 对齐末位保证每次点击可见变化
static bool sliderF(const char* label, float* v, float lo, float hi,
                    const char* fmt = "%.2f") {
    bool changed = false;
    float range = hi - lo;
    int dec = fmtDecimals(fmt);
    float step = dec > 0
        ? (std::max)(range * 0.001f, powf(10.0f, -(float)dec))
        : (float)(std::max)(1, (int)(range * 0.001f + 0.5f));
    float btnW = ImGui::GetFrameHeight() * 0.7f;
    float sliderW = (std::max)(
        ImGui::GetContentRegionAvail().x * 0.62f - 2.0f * btnW - 4.0f, 40.0f);
    ImGui::PushID(label);
    if (wRepeatButton("<", {btnW, 0})) {
        *v = std::clamp(*v - step, lo, hi);
        changed = true;
    }
    ImGui::SameLine(0, 2);
    ImGui::SetNextItemWidth(sliderW);
    changed = ImGui::SliderFloat("##s", v, lo, hi, fmt) || changed;
    ImGui::SameLine(0, 2);
    if (wRepeatButton(">", {btnW, 0})) {
        *v = std::clamp(*v + step, lo, hi);
        changed = true;
    }
    ImGui::PopID();
    wLabelRight(label);
    return changed;
}

static void sectionTitle(const char* title) {
    ImGui::TextColored(ImVec4(0.55f, 0.75f, 1.0f, 1.0f), "%s", title);
}

// ============================================================================
// 天空分区: 总开关 + 预设 + 时间昼夜 + 大气 + 体积云
// (局部物体属性=天空 / 独立面板共用)
// ============================================================================
void skySection() {
    Params& p = params();
    const State& st = state();

    bool sky = p.skyEnabled;
    if (ImGui::Checkbox(_("动态天空"), &sky)) p.skyEnabled = sky;
    ImGui::Separator();

    // ── 天气预设 ──
    sectionTitle(_("天气预设"));
    {
        int n = 0;
        const Preset* ps = builtinPresets(&n);
        float btnW = (ImGui::GetContentRegionAvail().x - 8.0f * 3) / 4.0f;
        for (int i = 0; i < n; i++) {
            if (i > 0 && i % 4 != 0) ImGui::SameLine();
            if (ImGui::Button(_(ps[i].name), ImVec2(btnW, 0)))
                applyBuiltinPreset(i);
        }
    }
    ImGui::Separator();

    // ── 时间 / 昼夜 ──
    sectionTitle(_("时间与昼夜"));
    sliderF(_("时刻 (0-24时)"), &p.timeOfDay, 0.0f, 24.0f, "%.1f");
    bool ac = p.autoCycle;
    if (ImGui::Checkbox(_("自动昼夜循环"), &ac)) p.autoCycle = ac;
    if (p.autoCycle)
        sliderF(_("循环速度 (秒/天)"), &p.cycleSecPerDay, 10.0f, 1200.0f, "%.0f");
    sliderF(_("太阳方位 (度)"), &p.sunAzimuth, 0.0f, 360.0f, "%.0f");
    sliderF(_("正午太阳高度 (度)"), &p.sunMaxElev, 10.0f, 88.0f, "%.0f");
    sliderF(_("月相 (0新月-1满月)"), &p.moonPhase, 0.0f, 1.0f);
    {
        const char* dayLabel = st.dayF > 0.75f ? _("白天")
                              : (st.dayF > 0.15f ? _("晨昏") : _("夜晚"));
        float elevDeg = asinf(st.sunDir[1]) * 57.2957795f;
        ImGui::TextColored(ImVec4(0.65f, 0.85f, 1.0f, 1.0f), "%s", dayLabel);
        ImGui::SameLine();
        ImGui::TextDisabled("  %.0f deg", elevDeg);
    }
    ImGui::Separator();

    // ── 天空 / 大气 ──
    sectionTitle(_("天空与大气"));
    sliderF(_("大气浑浊度"), &p.turbidity, 0.0f, 10.0f);
    sliderF(_("地平线雾"), &p.fogDensity, 0.0f, 1.0f);
    sliderF(_("星空强度"), &p.starIntensity, 0.0f, 2.0f);
    sliderF(_("曝光"), &p.exposure, 0.3f, 2.0f);
    ImGui::Separator();

    // ── 体积云 (质量跟随全局特效级别 — aq, 无独立档位) ──
    sectionTitle(_("体积云"));
    sliderF(_("云量覆盖率"), &p.cloudCoverage, 0.0f, 1.0f);
    sliderF(_("云密度"), &p.cloudDensity, 0.05f, 1.0f);
    sliderF(_("云底高度 (米)"), &p.cloudAltitude, 300.0f, 4000.0f, "%.0f");
    sliderF(_("云层厚度 (米)"), &p.cloudThickness, 100.0f, 2500.0f, "%.0f");
    sliderF(_("云细节侵蚀"), &p.cloudDetail, 0.0f, 2.0f);
    sliderF(_("云演化 (延时翻滚)"), &p.cloudEvolve, 0.0f, 5.0f, "%.2f");
    sliderF(_("云风速 (米/秒)"), &p.cloudWind, 0.0f, 300.0f, "%.0f");
    sliderF(_("云风向 (度)"), &p.cloudWindDir, 0.0f, 360.0f, "%.0f");
    ImGui::Separator();

    // ── 天气粒子联动 (#9632/#9656): 雨/雪/冰雹 + 强度滑条 + 闪电 ──
    sectionTitle(_("天气粒子 (雨/雪/冰雹/闪电)"));
    {
        static const char* pkNames[4] = {"关", "雨", "雪", "冰雹"};
        static const int pkKinds[4] = {0, 1, 3, 4};   // 2暴雨已删 (#9656)
        float btnW = (ImGui::GetContentRegionAvail().x - 8.0f * 3) / 4.0f;
        for (int i = 0; i < 4; i++) {
            if (i > 0) ImGui::SameLine();
            bool sel = (p.precipKind == pkKinds[i]);
            if (sel) ImGui::PushStyleColor(ImGuiCol_Button,
                                           ImVec4(0.35f, 0.55f, 0.85f, 1.0f));
            if (ImGui::Button(_(pkNames[i]), ImVec2(btnW, 0)))
                p.precipKind = pkKinds[i];
            if (sel) ImGui::PopStyleColor();
        }
        if (p.precipKind == 1 || p.precipKind == 3 || p.precipKind == 4)
            sliderF(_("降水强度"), &p.precipIntensity, 0.05f, 1.0f);
    }
    sliderF(_("闪电强度"), &p.lightning, 0.0f, 1.0f);
    if (st.flash > 0.01f) {
        ImGui::SameLine();
        ImGui::TextColored(ImVec4(1.0f, 1.0f, 0.75f, 1.0f), "%s", _("⚡闪"));
    }
    ImGui::Separator();

    // ── 高级 ──
    sectionTitle(_("高级"));
    sliderF(_("地平线位置 (-1=自动)"), &p.horizonV, -1.0f, 0.99f);
    sliderF(_("线框边缘融合"), &p.edgeFade, 0.0f, 1.0f);
    sliderF(_("场景光照影响"), &p.lightInfluence, 0.0f, 2.0f);
}

// ============================================================================
// 水面分区: 海洋/水波 模式选择 + 海洋参数 (局部物体属性=水面)
// ============================================================================
void waterSection() {
    Params& p = params();

    // 模式: 海洋(3D水体) / 水波(经典涟漪特效) — RadioButton 需 int* 目标
    sectionTitle(_("水面模式"));
    int oceanSel = p.oceanEnabled ? 1 : 0;
    ImGui::PushStyleColor(ImGuiCol_Text,
        oceanSel ? ImVec4(0.6f, 0.9f, 1.0f, 1.0f) : ImGui::GetStyleColorVec4(ImGuiCol_Text));
    ImGui::RadioButton(_("海洋 (3D水体)"), &oceanSel, 1);
    ImGui::SameLine();
    ImGui::RadioButton(_("水波 (涟漪特效)"), &oceanSel, 0);
    ImGui::PopStyleColor();
    p.oceanEnabled = (oceanSel == 1);
    if (oceanSel == 0) {
        ImGui::TextDisabled("%s", _("已切回经典水波折射 (交互/雨滴仍生效)"));
        return;
    }

    ImGui::Separator();
    sectionTitle(_("海洋/湖泊水体"));
    sliderF(_("波高 (米)"), &p.waveHeight, 0.0f, 2.0f);
    sliderF(_("波长 (米)"), &p.waveLength, 4.0f, 120.0f, "%.0f");
    sliderF(_("波峰陡度"), &p.waveChoppy, 0.0f, 2.0f);
    sliderF(_("细节波"), &p.waveDetail, 0.0f, 2.0f);
    sliderF(_("波速"), &p.waveSpeed, 0.1f, 3.0f);
    sliderF(_("相机离水高 (米)"), &p.camHeight, 1.0f, 30.0f, "%.0f");
    // 水色: 色相单旋钮驱动 浅/深水色 (湖绿→深海蓝全谱可达)
    {
        auto rgb2hue = [](float r, float g, float b) {
            float mx = r > g ? (r > b ? r : b) : (g > b ? g : b);
            float mn = r < g ? (r < b ? r : b) : (g < b ? g : b);
            float d = mx - mn;
            if (d < 1e-5f) return 0.5f;
            float h;
            if (mx == r) h = fmodf((g - b) / d, 6.0f);
            else if (mx == g) h = (b - r) / d + 2.0f;
            else h = (r - g) / d + 4.0f;
            h /= 6.0f;
            if (h < 0) h += 1.0f;
            return h;
        };
        auto hue2rgb = [](float h, float s, float l) {
            float c = (1.0f - fabsf(2.0f * l - 1.0f)) * s;
            float hp = fmodf(h * 6.0f + 6.0f, 6.0f);
            float x = c * (1.0f - fabsf(fmodf(hp, 2.0f) - 1.0f));
            float r, g, b;
            if (hp < 1)      { r = c; g = x; b = 0; }
            else if (hp < 2) { r = x; g = c; b = 0; }
            else if (hp < 3) { r = 0; g = c; b = x; }
            else if (hp < 4) { r = 0; g = x; b = c; }
            else if (hp < 5) { r = x; g = 0; b = c; }
            else             { r = c; g = 0; b = x; }
            float m = l - c * 0.5f;
            return std::make_tuple(r + m, g + m, b + m);
        };
        static float s_waterHue = -1.0f;
        static float s_knownShallow[3] = {-1, -1, -1};
        // 外部改色 (Env/预设/载图) → 重取色相基准
        if (s_knownShallow[0] != p.waterShallowR ||
            s_knownShallow[1] != p.waterShallowG ||
            s_knownShallow[2] != p.waterShallowB) {
            s_waterHue = rgb2hue(p.waterShallowR, p.waterShallowG, p.waterShallowB);
            s_knownShallow[0] = p.waterShallowR;
            s_knownShallow[1] = p.waterShallowG;
            s_knownShallow[2] = p.waterShallowB;
        }
        if (sliderF(_("水色色相 (湖绿→海蓝)"), &s_waterHue, 0.0f, 1.0f)) {
            float sr, sg, sb;
            std::tie(sr, sg, sb) = hue2rgb(s_waterHue, 0.55f, 0.34f);
            p.waterShallowR = sr; p.waterShallowG = sg; p.waterShallowB = sb;
            float dr, dg, db;
            std::tie(dr, dg, db) = hue2rgb(s_waterHue + 0.04f, 0.90f, 0.10f);
            p.waterDeepR = dr; p.waterDeepG = dg; p.waterDeepB = db;
            s_knownShallow[0] = p.waterShallowR;
            s_knownShallow[1] = p.waterShallowG;
            s_knownShallow[2] = p.waterShallowB;
        }
    }
    sliderF(_("清澈度"), &p.clarity, 0.0f, 1.0f);
    sliderF(_("反射强度"), &p.reflectionStr, 0.0f, 2.0f);
    sliderF(_("折射强度"), &p.refractionStr, 0.0f, 2.0f);
    sliderF(_("泡沫量"), &p.foamAmount, 0.0f, 2.0f);
    sliderF(_("太阳耀斑"), &p.sunGlitter, 0.0f, 0.5f);
    sliderF(_("交互波强度"), &p.rippleStr, 0.0f, 2.0f);
    sliderF(_("岸边泡沫宽"), &p.shoreFoamWidth, 0.0f, 0.15f, "%.3f");
}

} // namespace ui

// ============================================================================
// K键绑定: 切换天气面板
// ============================================================================
void registerWeatherKeybinds() {
    auto cb = [](const char* /*actionId*/, void* /*userdata*/) {
#ifdef FCC_USE_DX11
        // 快速渲染模式(无GPU/VM)下天空/海洋不可用
        if (g_fastRenderMode) {
            dbgPrint("[天气] 快速渲染模式: K键已禁用\n");
            return;
        }
#endif
        // 视频模式禁用 (天空/海洋为图片特效)
        if (g_viewer.isVideo || g_viewer.isAnimatedGif) {
            dbgPrint("[天气] 视频模式: Ctrl+W 已禁用\n");
            return;
        }
        weatherTogglePanel();
    };
    keybinds().registerPluginAction(
        "toggle_weather_panel", "天气/天空/海洋面板", "物理模拟",
        cb, nullptr);
    // #9656十一轮: 旧默认K绑定迁移 — 用户fcc.json存有K键旧绑定时
    // registerPluginBinding的hasExisting语义会跳过新默认注册, 风主按
    // Ctrl+W无反应的根因("一直漠视"其实是绑定迁移缺失); 识别旧默认
    // (K无修饰)改写为Ctrl+W, 用户自定义其他键不动
    {
        auto& bs = keybinds().bindings();
        for (int i = (int)bs.size() - 1; i >= 0; i--) {
            if (bs[i].action == "toggle_weather_panel" &&
                bs[i].key == 75 /*GLFW_KEY_K*/ &&
                bs[i].modifiers == BIND_MOD_NONE) {
                keybinds().removeBinding(i);
                KeyBinding nb{BindInputType::Keyboard, 87 /*W*/, BIND_MOD_CTRL,
                              "toggle_weather_panel", "Ctrl+W"};
                keybinds().addBinding(nb);
                dbgPrint("[天气] 旧K键绑定已迁移为Ctrl+W\n");
            }
        }
    }
    keybinds().registerPluginBinding(
        "toggle_weather_panel", BindInputType::Keyboard,
        87 /*W*/, 1 /*Ctrl*/, "Ctrl+W");   // #9661: K → Ctrl+W (K与标注等冲突)
}

// ============================================================================
// 独立面板 (K键 / 右键菜单) — 分区组合 (与局部物体属性面板同源)
// ============================================================================
void drawWeatherPanel() {
    if (!g_config.weatherPanelOpen) return;

#ifdef FCC_USE_DX11
    if (g_fastRenderMode) return;
#endif
    if (g_viewer.isVideo || g_viewer.isAnimatedGif || g_viewer.isMusic) return;

    // ── 面板定位: 跟随图片右侧 (K键打开时吸附, 可拖走) ──
    static float s_lastSetX = -1e9f, s_lastSetY = -1e9f;
    static bool s_userDragged = false;
    if (g_weatherPanelJustOpened) {
        g_weatherPanelJustOpened = false;
        s_userDragged = false;
        s_lastSetX = s_lastSetY = -1e9f;
    }

    float imgX = 20, imgY = 100, imgW = 300, imgH = 400;
    if (g_viewer.baseW > 0) {
        imgX = g_viewer.screenW * 0.5f + g_viewer.offsetX - g_viewer.baseW * g_viewer.scale * 0.5f;
        imgY = g_viewer.screenH * 0.5f + g_viewer.offsetY - g_viewer.baseH * g_viewer.scale * 0.5f;
        imgW = g_viewer.baseW * g_viewer.scale;
        imgH = g_viewer.baseH * g_viewer.scale;
    }
    const float PANEL_W = 360.0f;
    const float PANEL_H = 660.0f;
    float followX = imgX + imgW + 8.0f;
    float followY = imgY;
    if (followX + PANEL_W > g_viewer.screenW - 8.0f)
        followX = (imgX - PANEL_W - 8.0f > 8.0f) ? imgX - PANEL_W - 8.0f : 8.0f;
    if (followY + PANEL_H > g_viewer.screenH - 8.0f)
        followY = (g_viewer.screenH - 8.0f - PANEL_H);

    ImGui::SetNextWindowSize(ImVec2(PANEL_W, PANEL_H), ImGuiCond_Appearing);
    ImGui::SetNextWindowPos(ImVec2(followX, followY),
                            s_userDragged ? ImGuiCond_Once : ImGuiCond_Always);
    if (!ImGui::Begin("天气/天空/海洋设置##weather", &g_config.weatherPanelOpen,
                      ImGuiWindowFlags_NoCollapse)) {
        ImGui::End();
        return;
    }

    // 用户拖走后停止吸附
    if (!s_userDragged) {
        ImVec2 pos = ImGui::GetWindowPos();
        if (s_lastSetX > -1e8f && (fabsf(pos.x - s_lastSetX) > 2.0f ||
                                   fabsf(pos.y - s_lastSetY) > 2.0f)) {
            s_userDragged = true;
        } else {
            s_lastSetX = followX;
            s_lastSetY = followY;
        }
    }

    // 线框状态提示
    const bool hasSky = hasSkySurfaceCurves();
    const bool hasWater = hasWaterSurfaceCurves();
    if (!hasSky || !hasWater) {
        ImGui::TextColored(ImVec4(1.0f, 0.7f, 0.3f, 1.0f), "%s",
            !hasSky && !hasWater ? _("提示: 绘制「天空」「水面」线框后生效")
            : !hasSky ? _("提示: 绘制「天空」线框后天空生效")
                      : _("提示: 绘制「水面」线框后海洋生效"));
        ImGui::Separator();
    }

    ui::skySection();
    ImGui::Separator();
    ui::waterSection();

    ImGui::End();
}

} // namespace weather
