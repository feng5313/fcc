// ============================================================================
// weather_panel.cpp — 天气/天空/海洋 专业配置面板
//
// K键 / 右键菜单「物理模拟→天气/天空/海洋设置」开关。
// 分区: 预设 / 时间与昼夜 / 天空大气 / 体积云 / 海洋水体 / 高级。
// 编辑直接写 weather::params() (主循环 autoSaveIfChanged 自动持久化到
// 本图 .fcc.json "weather" 节); hostApi ui_* 回调含 i18n。
// ============================================================================
#include "weather_system.h"
#include "config.h"
#include "curve.h"            // hasSkySurfaceCurves/hasWaterSurfaceCurves
#include "viewer.h"
#include "i18n.h"             // _() 状态词条翻译
#include "plugins/plugin_host.h"
#include "plugins/fcc_plugin_api.h"
#include "keybind_system.h"
#include "log.h"
#ifdef FCC_USE_DX11
#include "dx11_context.h"     // g_fastRenderMode
#endif

#include <cmath>
#include <cstdio>
#include <string>
#include <tuple>

extern ViewerState g_viewer;

namespace weather {
// K键刚打开面板标记 (重置跟随位置)
bool g_weatherPanelJustOpened = false;
} // namespace weather

// 面板开关 (全局函数 — settings_ui.cpp 右键菜单经 extern 调用)
void weatherTogglePanel() {
    g_config.weatherPanelOpen = !g_config.weatherPanelOpen;
    if (g_config.weatherPanelOpen)
        weather::g_weatherPanelJustOpened = true;
}

namespace weather {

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
            dbgPrint("[天气] 视频模式: K键已禁用\n");
            return;
        }
        weatherTogglePanel();
    };
    keybinds().registerPluginAction(
        "toggle_weather_panel", "天气/天空/海洋面板", "物理模拟",
        cb, nullptr);
    keybinds().registerPluginBinding(
        "toggle_weather_panel", BindInputType::Keyboard,
        75 /*K*/, 0 /*no mods*/, "K");
}

// ============================================================================
// 面板绘制 — renderer.cpp ImGui 阶段调用 (airwave 面板之后)
// ============================================================================
void drawWeatherPanel() {
    const FccHostApi* host = plugins().hostApi();
    if (!host || !host->ui_begin) return;
    if (!g_config.weatherPanelOpen) return;

#ifdef FCC_USE_DX11
    if (g_fastRenderMode) return;
#endif
    // 视频/动画模式无天气特效
    if (g_viewer.isVideo || g_viewer.isAnimatedGif || g_viewer.isMusic) return;

    Params& p = params();
    const State& st = state();

    // ── 面板定位: 跟随图片右侧 (K键打开时吸附, 可拖走) ──
    static float s_lastSetX = -1e9f, s_lastSetY = -1e9f;
    static bool s_userDragged = false;
    if (g_weatherPanelJustOpened) {
        g_weatherPanelJustOpened = false;
        s_userDragged = false;
        s_lastSetX = s_lastSetY = -1e9f;
    }

    float imgX = 20, imgY = 100, imgW = 300, imgH = 400;
    if (host->image_get_rect)
        host->image_get_rect(&imgX, &imgY, &imgW, &imgH);
    float screenW = 1920, screenH = 1080;
    if (host->viewer_get_screen_size) {
        int sw, sh;
        host->viewer_get_screen_size(&sw, &sh);
        screenW = (float)sw;
        screenH = (float)sh;
    }
    const float PANEL_W = host->ui_px ? host->ui_px(330) : 330.0f;
    const float PANEL_H = host->ui_px ? host->ui_px(620) : 620.0f;
    float followX = imgX + imgW + 8.0f;
    float followY = imgY;
    if (followX + PANEL_W > screenW - 8.0f)
        followX = (imgX - PANEL_W - 8.0f > 8.0f) ? imgX - PANEL_W - 8.0f : 8.0f;
    if (followY + PANEL_H > screenH - 8.0f)
        followY = (screenH - 8.0f - PANEL_H);

    int flags = 2 /*NoCollapse*/;
    float openX = followX, openY = followY;
    if (s_userDragged && host->ui_get_window_pos) {
        host->ui_get_window_pos(&openX, &openY);
        flags |= 32; // 不重定位 (保持用户拖放位置)
    }
    bool panelOpen = host->ui_begin("天气/天空/海洋设置##weather",
                                    openX, openY, PANEL_W, PANEL_H, flags);
    if (!panelOpen) {
        g_config.weatherPanelOpen = false;
        return;
    }

    // 用户拖拽检测: 位置偏离设定值 → 自由模式
    if (!s_userDragged && host->ui_get_window_pos && host->ui_set_window_pos) {
        float cx, cy;
        host->ui_get_window_pos(&cx, &cy);
        if (s_lastSetX > -1e8f && (fabsf(cx - s_lastSetX) > 2.0f ||
                                   fabsf(cy - s_lastSetY) > 2.0f)) {
            s_userDragged = true;   // 用户拖走 → 不再跟随
        } else {
            host->ui_set_window_pos(followX, followY);
            s_lastSetX = followX;
            s_lastSetY = followY;
        }
    }

    auto sliderF = [&](const char* label, float* v, float lo, float hi) {
        if (host->ui_set_next_item_width && host->ui_get_content_region_avail) {
            float availW = 0, availH = 0;
            host->ui_get_content_region_avail(&availW, &availH);
            float frame = availW - (host->ui_px ? host->ui_px(95) : 95.0f);
            if (frame > 40.0f) host->ui_set_next_item_width(frame);
        }
        return host->ui_slider_float(label, v, lo, hi);
    };

    // ── 线框状态提示 ──
    const bool hasSky = hasSkySurfaceCurves();
    const bool hasWater = hasWaterSurfaceCurves();
    if (!hasSky || !hasWater) {
        host->ui_text_colored(1.0f, 0.7f, 0.3f, 1.0f,
            !hasSky && !hasWater ? "提示: 绘制「天空」「水面」线框后生效"
            : !hasSky ? "提示: 绘制「天空」线框后天空生效"
                      : "提示: 绘制「水面」线框后海洋生效");
        host->ui_separator();
    }

    // ── 总开关 ──
    {
        bool sky = p.skyEnabled;
        if (host->ui_checkbox("动态天空", &sky)) p.skyEnabled = sky && hasSky;
        if (host->ui_same_line) host->ui_same_line();
        bool ocean = p.oceanEnabled;
        if (host->ui_checkbox("3D海洋水体", &ocean)) p.oceanEnabled = ocean && hasWater;
    }

    // ── 天气预设 ──
    host->ui_text_colored(0.55f, 0.75f, 1.0f, 1.0f, "天气预设");
    {
        int n = 0;
        const Preset* ps = builtinPresets(&n);
        for (int i = 0; i < n; i++) {
            if (i > 0 && host->ui_same_line) host->ui_same_line();
            if (host->ui_button(ps[i].name)) applyBuiltinPreset(i);
        }
    }
    host->ui_separator();

    // ── 时间 / 昼夜 ──
    host->ui_text_colored(0.55f, 0.75f, 1.0f, 1.0f, "时间与昼夜");
    {
        sliderF("时刻 (0-24时)", &p.timeOfDay, 0.0f, 24.0f);
        bool ac = p.autoCycle;
        if (host->ui_checkbox("自动昼夜循环", &ac)) p.autoCycle = ac;
        if (p.autoCycle)
            sliderF("循环速度 (秒/天)", &p.cycleSecPerDay, 10.0f, 1200.0f);
        sliderF("太阳方位 (度)", &p.sunAzimuth, 0.0f, 360.0f);
        sliderF("正午太阳高度 (度)", &p.sunMaxElev, 10.0f, 88.0f);
        sliderF("月相 (0新月-1满月)", &p.moonPhase, 0.0f, 1.0f);
        // 状态行: 昼夜状态(翻译词条) + 太阳高度(语言无关数字)
        {
            const char* dayLabel = st.dayF > 0.75f ? _("白天")
                                  : (st.dayF > 0.15f ? _("晨昏") : _("夜晚"));
            float elevDeg = asinf(st.sunDir[1]) * 57.2957795f;
            char info[64];
            snprintf(info, sizeof(info), "  %.0f deg", elevDeg);
            host->ui_text_colored(0.65f, 0.85f, 1.0f, 1.0f, dayLabel);
            if (host->ui_same_line) host->ui_same_line();
            host->ui_text(info);
        }
    }
    host->ui_separator();

    // ── 天空 / 大气 ──
    host->ui_text_colored(0.55f, 0.75f, 1.0f, 1.0f, "天空与大气");
    {
        sliderF("大气浑浊度", &p.turbidity, 1.5f, 10.0f);
        sliderF("地平线雾", &p.fogDensity, 0.0f, 1.0f);
        sliderF("星空强度", &p.starIntensity, 0.0f, 2.0f);
        sliderF("曝光", &p.exposure, 0.3f, 2.0f);
    }
    host->ui_separator();

    // ── 体积云 ──
    host->ui_text_colored(0.55f, 0.75f, 1.0f, 1.0f, "体积云");
    {
        sliderF("云量覆盖率", &p.cloudCoverage, 0.0f, 1.0f);
        sliderF("云密度", &p.cloudDensity, 0.05f, 1.0f);
        sliderF("云底高度 (米)", &p.cloudAltitude, 300.0f, 4000.0f);
        sliderF("云层厚度 (米)", &p.cloudThickness, 100.0f, 2500.0f);
        sliderF("云细节侵蚀", &p.cloudDetail, 0.0f, 2.0f);
        sliderF("云风速 (米/秒)", &p.cloudWind, 0.0f, 60.0f);
        sliderF("云风向 (度)", &p.cloudWindDir, 0.0f, 360.0f);
        // 云质量: 按钮组 (低/中/高/极高 — 分辨率与步数递增, 性能递减)
        {
            static const char* qNames[4] = {"低", "中", "高", "极高"};
            for (int i = 0; i < 4; i++) {
                if (i > 0 && host->ui_same_line) host->ui_same_line();
                char lbl[48];
                snprintf(lbl, sizeof(lbl), "%s%s", qNames[i],
                         p.cloudQuality == i ? " ✓" : "");
                if (host->ui_button(lbl)) p.cloudQuality = i;
            }
        }
    }
    host->ui_separator();

    // ── 海洋 / 湖泊 ──
    host->ui_text_colored(0.55f, 0.75f, 1.0f, 1.0f, "海洋/湖泊水体");
    {
        sliderF("波高 (米)", &p.waveHeight, 0.0f, 2.0f);
        sliderF("波长 (米)", &p.waveLength, 4.0f, 120.0f);
        sliderF("波峰陡度", &p.waveChoppy, 0.0f, 2.0f);
        sliderF("细节波", &p.waveDetail, 0.0f, 2.0f);
        sliderF("波速", &p.waveSpeed, 0.1f, 3.0f);
        sliderF("相机离水高 (米)", &p.camHeight, 1.0f, 30.0f);
        // 水色: 色相单旋钮驱动 浅/深水色 (湖绿→深海蓝全谱可达)
        // RGB→HSL 提取当前色相; 滑动时 HSL→RGB 回写浅水(s0.55,l0.34)/深水(s0.9,l0.10)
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
            if (sliderF("水色色相 (湖绿→海蓝)", &s_waterHue, 0.0f, 1.0f)) {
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
        sliderF("清澈度", &p.clarity, 0.0f, 1.0f);
        sliderF("反射强度", &p.reflectionStr, 0.0f, 2.0f);
        sliderF("折射强度", &p.refractionStr, 0.0f, 2.0f);
        sliderF("泡沫量", &p.foamAmount, 0.0f, 2.0f);
        sliderF("太阳耀斑", &p.sunGlitter, 0.0f, 2.0f);
        sliderF("交互波强度", &p.rippleStr, 0.0f, 2.0f);
        sliderF("岸边泡沫宽", &p.shoreFoamWidth, 0.0f, 0.15f);
    }
    host->ui_separator();

    // ── 高级 ──
    host->ui_text_colored(0.55f, 0.75f, 1.0f, 1.0f, "高级");
    {
        sliderF("地平线位置 (-1=自动)", &p.horizonV, -1.0f, 0.99f);
        sliderF("线框边缘融合", &p.edgeFade, 0.0f, 1.0f);
    }

    host->ui_end();
}

} // namespace weather
