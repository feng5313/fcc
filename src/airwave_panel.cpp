// ============================================================================
// airwave_panel.cpp — 声浪/声场设置面板 (主体内置版, 事务#1626)
//
// 从 fcc_mpv_plugin.dll 剥离。面板布局/自适应宽度/跟随逻辑/翻译键全部保持。
// 为保持行为完全一致, config读写与文本测量仍走 plugins().hostApi() 的
// config_get_*/config_set_*/ui_* 回调 (主体自调, 无跨DLL开销):
//   - config_set_float: 触发 per-image 声浪参数持久化(延迟写盘 .fcc.json)
//   - ui_begin/checkbox/slider 等: 内部已做 i18n 翻译 + ###窗口ID稳定
// ============================================================================
#include "airwave.h"
#include "config.h"
#include "curve.h"
#include "viewer.h"
#include "plugins/plugin_host.h"
#include "plugins/fcc_plugin_api.h"
#include "keybind_system.h"
#include "log.h"
#ifdef FCC_USE_DX11
#include "dx11_context.h" // g_fastRenderMode (#7815)
#endif

#include <imgui.h>
#include <cmath>
#include <algorithm>
#include <string>

namespace airwave {

// J键刚打开面板标记 (重置跟随位置)
bool g_airwavePanelJustOpened = false;

// ============================================================================
// J键绑定: 切换声浪监控面板
// ============================================================================
void registerAirwaveKeybinds() {
    auto airwavePanelCb = [](const char* /*actionId*/, void* /*userdata*/) {
#ifdef FCC_USE_DX11
        // #7815: 快速渲染模式(无GPU/VM)下声浪物理不初始化, J键禁用
        if (g_fastRenderMode) {
            dbgPrint("[声浪] 快速渲染模式: J键已禁用\n");
            return;
        }
#endif
        // #1684: 视频模式(视频/GIF动画)禁用音频分析与全图气动, J键一并禁用
        if (g_viewer.isVideo || g_viewer.isAnimatedGif) {
            dbgPrint("[声浪#1684] 视频模式: J键已禁用\n");
            return;
        }
        bool panelOpen = g_config.airwavePanelOpen;
        g_config.airwavePanelOpen = !panelOpen;
        if (!panelOpen)
            g_airwavePanelJustOpened = true;
        dbgPrint("[声浪] J键回调: 面板=%s\n", !panelOpen ? "打开" : "关闭");
    };
    keybinds().registerPluginAction(
        "toggle_airwave_panel", "声浪监控面板", "物理模拟",
        airwavePanelCb, nullptr);
    // GLFW_KEY_J = 74, no mods
    keybinds().registerPluginBinding(
        "toggle_airwave_panel", BindInputType::Keyboard,
        74 /*J*/, 0 /*no mods*/, "J");
}

// ============================================================================
// 面板绘制 — 在 renderer.cpp 的 ImGui 阶段调用 (插件UI广播之后)
// ============================================================================
void drawAirwavePanel() {
    const FccHostApi* s_hostApi = plugins().hostApi();
    if (!s_hostApi) return;

#ifdef FCC_USE_DX11
    // #7815: 快速渲染模式(无GPU/VM)下声浪物理不初始化, 面板不绘制
    if (g_fastRenderMode) return;
#endif

    // #1684: 视频模式(视频/GIF动画)禁用声浪/声场, 面板不绘制
    // (J键热键与右键菜单入口均已禁用; 此处为双保险, 兜底任何路径打开面板)
    if (g_viewer.isVideo || g_viewer.isAnimatedGif) return;

    // 面板在音乐模式下显示，或系统音频捕获可用时显示(图片模式)
    bool isMusic = g_viewer.isMusic;
    bool isSystemMode = g_airwave.isSystemMode();
    if (!isMusic && !isSystemMode)
        return;
    // 面板可见性由 airwavePanelOpen 决定 (与声浪开关独立)
    bool panelVisible = g_config.airwavePanelOpen;
    if (!panelVisible) return;
    if (!s_hostApi->ui_begin) return;

    // ── 面板定位: 跟随图片 + 可拖拽 + 边缘吸附 ──
    // 核心原理: 区分"用户拖拽面板" vs "图片移动导致跟随目标变化"
    //   记录每帧SetWindowPos设置的坐标(lastSetX/Y), 下一帧比较面板实际位置:
    //   - 实际位置 ≈ lastSet → 无人拖面板 → 继续跟随(即使图片在快速移动)
    //   - 实际位置 ≠ lastSet → 用户拖了面板 → 切换自由模式
    static float s_lastSetX = -1e9f, s_lastSetY = -1e9f;
    static bool s_userDragged = false;

    // J键刚打开: 重置到跟随模式 (面板初始位置在图片右侧)
    bool justOpened = g_airwavePanelJustOpened;
    if (g_airwavePanelJustOpened) {
        g_airwavePanelJustOpened = false;
        s_userDragged = false;
        s_lastSetX = -1e9f;
        s_lastSetY = -1e9f;
    }

    // ── 语言切换检测: 窗口标题翻译变化 → 重置跟随状态, 面板回到图片右侧 ──
    // (host的ui_begin已用###稳定窗口ID, 不会重建窗口; 此处为双保险:
    //  切语言瞬间若面板恰被拖离过, 也立即恢复跟随而非停在旧位置)
    if (s_hostApi->get_language) {
        static std::string s_lastLang;
        const char* curLang = s_hostApi->get_language();
        if (curLang && (!s_lastLang.empty() && s_lastLang != curLang)) {
            s_userDragged = false;      // 恢复跟随模式
            s_lastSetX = -1e9f;         // 清除基准 → 本帧直接吸附到图片右侧
            s_lastSetY = -1e9f;
        }
        if (curLang) s_lastLang = curLang;
    }

    float imgX = 20, imgY = 100, imgW = 300, imgH = 400;
    if (s_hostApi->image_get_rect)
        s_hostApi->image_get_rect(&imgX, &imgY, &imgW, &imgH);
    float screenW = 1920, screenH = 1080;
    if (s_hostApi->viewer_get_screen_size) {
        int sw, sh;
        s_hostApi->viewer_get_screen_size(&sw, &sh);
        screenW = (float)sw;
        screenH = (float)sh;
    }

    // ── 面板高度跟随图片显示高度 ──
    float desiredPanelH = imgH;

    // 自动关闭: 仅在图片尺寸变化时触发 (避免静态时反复关闭)
    static float s_prevImgW = -1.0f;
    bool imgWChanged = (s_prevImgW >= 0.0f && std::abs(imgW - s_prevImgW) > 1.0f);
    s_prevImgW = imgW;

    static float s_prevImgH = -1.0f;
    bool imgHChanged = (s_prevImgH >= 0.0f && std::abs(imgH - s_prevImgH) > 1.0f);
    s_prevImgH = imgH;
    bool imgScaleChanged = imgWChanged || imgHChanged;

    // ── 面板宽度自适应(语言+字号): 全部按"实测翻译后文本宽度"计算, 任何语言不溢出 ──
    // ui_calc_text_size已含i18n翻译, 且全局PushFont覆盖绘制 → 测量=实际渲染宽度。
    // ImGui默认样式与字号等比(DPI的ScaleAllSizes线性缩放, 比例恒定):
    //   WindowPadding.x=0.62H FramePadding.x=0.31H ItemSpacing.x=0.62H
    //   ItemInnerSpacing.x=0.31H 滚动条≈1.2H
    const float PANEL_W_BASE = s_hostApi->ui_px ? s_hostApi->ui_px(280) : 280.0f;
    float PANEL_W = PANEL_W_BASE;
    float maxSliderLabelW = 0;   // 本帧最长滑条label宽(翻译后), 供滑框宽度自适应
    float itemGap = 9.0f;        // 滑框-label间距兜底(ItemInnerSpacing.x估算)
    if (s_hostApi->ui_calc_text_size) {
        // 控件行: [声浪checkbox] [声场checkbox] [恢复默认button] 并排
        float wSw = 0, wSf = 0, wRb = 0, hTmp = 0;
        s_hostApi->ui_calc_text_size("声浪", &wSw, &hTmp);
        s_hostApi->ui_calc_text_size("声场", &wSf, &hTmp);
        s_hostApi->ui_calc_text_size("恢复默认", &wRb, &hTmp);
        // 底部指示器行: [律动] gap [重低音] 并排文本(法语Explosion de basses很长)
        float wBt = 0, wBs = 0, hTmp2 = 0;
        s_hostApi->ui_calc_text_size("律动", &wBt, &hTmp2);
        s_hostApi->ui_calc_text_size("重低音", &wBs, &hTmp2);
        float fontH = hTmp > 0 ? hTmp : 15.0f;
        float framePad = fontH * 0.31f;
        float itemSp = fontH * 0.62f;      // ItemSpacing.x (控件之间)
        float innerGap = fontH * 0.31f;    // ItemInnerSpacing.x (滑框/图框与label之间)
        float winPadX = fontH * 0.62f;     // WindowPadding.x
        float scrollReserve = fontH * 1.2f; // 垂直滚动条占用的内容区宽度
        float cbBox = fontH * 1.5f;  // checkbox勾选框边长(FrameHeight近似)
        float rowW = (cbBox + innerGap + wSw) + (cbBox + innerGap + wSf) +
                     (wRb + framePad * 2) + itemSp * 2 + winPadX * 2 +
                     scrollReserve + 4.0f;
        float indicRowW = wBt + wBs + itemSp + winPadX * 2 + scrollReserve + 4.0f;
        if (indicRowW > rowW) rowW = indicRowW;
        // 滑条行/曲线图行: [框] innerGap [label] — label渲染在框右侧(滑条与PlotEx同构,
        // imgui_widgets.cpp:8923 total_bb含ItemInnerSpacing.x+label宽), 取最长翻译label。
        // 各语言label长度差异大(如 全图气动→Full-image air drive/Schallwellenkraft)
        for (const char* lbl : {"力度系数", "力度方向", "持续时间", "波纹波长",
                                "波纹频率", "律动力度", "重低音力度", "全图气动",
                                "气动方向", "声浪力度", "低音能量", "综合强度"}) {
            float wLbl = 0, hLbl = 0;
            s_hostApi->ui_calc_text_size(lbl, &wLbl, &hLbl);
            if (wLbl > maxSliderLabelW) maxSliderLabelW = wLbl;
        }
        float minSliderFrame = s_hostApi->ui_px ? s_hostApi->ui_px(90) : 90.0f;
        // 滚动条必须计入: 窗口未禁用滚动条, 忽略时大字号下PANEL_W偏小,
        // sliderFrameW触及下限后 label仍会伸进滚动条区域被裁。
        float sliderRowW = maxSliderLabelW + innerGap + minSliderFrame +
                           winPadX * 2 + scrollReserve + 4.0f;
        if (sliderRowW > rowW) rowW = sliderRowW;
        if (rowW > PANEL_W) PANEL_W = rowW;
        // 滑框宽度计算用innerGap: label紧贴滑框(ItemInnerSpacing.x), 非ItemSpacing.x
        itemGap = innerGap;
    }
    const float PANEL_MARGIN = 8;
    // 自动关闭高度阈值也随字号缩放 (字体大时同样内容更高)
    const float PANEL_CLOSE_HEIGHT = s_hostApi->ui_px ? s_hostApi->ui_px(200) : 200.0f;

    // 检查水平空间: 右侧 imgX+imgW ~ screenW, 左侧 0 ~ imgX
    float rightSpace = screenW - (imgX + imgW);
    float leftSpace = imgX;
    bool horizontalFits = (rightSpace >= PANEL_W + PANEL_MARGIN) ||
                          (leftSpace >= PANEL_W + PANEL_MARGIN);

    // 高度太小 或 水平空间不够 → 自动关闭 (仅在图片缩放变化时)
    if (imgScaleChanged && (imgH < PANEL_CLOSE_HEIGHT || !horizontalFits)) {
        g_config.airwavePanelOpen = false;
        return;
    }

    // ── 预计算跟随位置 (在ui_begin之前, 用于消除首帧闪烁) ──
    float initPanelW = PANEL_W;
    float followX = imgX + imgW;
    float followY = imgY + imgH - desiredPanelH;
    if (followX + initPanelW > screenW) {
        followX = imgX - initPanelW - 8;
        if (followX < 4) followX = 4;
    }
    if (followY < 4) followY = 4;
    if (followY + desiredPanelH > screenH) followY = screenH - desiredPanelH - 4;

    // ui_begin: 刚打开时传入精确位置(无flag32→SetNextWindowPos在Begin内部生效, 消除首帧闪烁)
    //          正常运行时用flag32让位置由后续逻辑管理
    bool panelOpen;
    if (justOpened) {
        panelOpen = s_hostApi->ui_begin("声浪/声场设置##airwave", followX, followY, PANEL_W, desiredPanelH, 2);
    } else {
        panelOpen = s_hostApi->ui_begin("声浪/声场设置##airwave", 0, 0, PANEL_W, desiredPanelH, 2 | 32);
    }
    if (!panelOpen) {
        g_config.airwavePanelOpen = false;
        return;
    }

    // 面板宽高
    // panelW优先用读回的实际宽度(用户resize后保留), 但跟随模式每帧
    // 用ui_set_window_size刷新为本帧PANEL_W(见下方), 读回值仅滞后一帧
    float panelW = initPanelW, panelH = desiredPanelH;
    if (!s_userDragged) {
        panelW = PANEL_W;  // 跟随模式: 用本帧自适应宽度, 语言切换即时生效
    } else if (s_hostApi->ui_get_window_size) {
        float pw, ph;
        s_hostApi->ui_get_window_size(&pw, &ph);
        if (pw > 50) panelW = pw;  // 自由模式: 保留用户实际宽度
    }

    // 重新计算跟随位置 (用实际面板宽度, 因为窗口可能比初始280宽)
    followX = imgX + imgW;
    followY = imgY + imgH - panelH;  // 底部对齐
    if (followX + panelW > screenW) {
        followX = imgX - panelW - 8;
        if (followX < 4) followX = 4;
    }
    if (followY < 4) followY = 4;
    if (followY + panelH > screenH) followY = screenH - panelH - 4;

    // ── 位置管理 ──
    if (s_hostApi->ui_get_window_pos && s_hostApi->ui_set_window_pos) {
        float curWX, curWY;
        s_hostApi->ui_get_window_pos(&curWX, &curWY);

        if (!s_userDragged) {
            // 跟随模式: 检测用户是否拖拽了面板标题栏
            // 比较 curWX vs 上次设置的跟随位置(lastSetX), 不是当前followX
            // → 图片移动只改变followX, 不影响curWX, 因此不会误判
            if (s_lastSetX > -1e8f) {
                float dx = curWX - s_lastSetX;
                float dy = curWY - s_lastSetY;
                if (dx * dx + dy * dy > 10 * 10)
                    s_userDragged = true;
            }
            if (!s_userDragged) {
                s_hostApi->ui_set_window_pos(followX, followY);
                s_lastSetX = followX;
                s_lastSetY = followY;
            }
        } else {
            // 自由模式: 检测面板是否被拖回图片附近 → 吸附恢复跟随
            float dx = curWX - followX;
            float dy = curWY - followY;
            if (dx * dx + dy * dy < 120 * 120) {
                s_userDragged = false;
                s_hostApi->ui_set_window_pos(followX, followY);
                s_lastSetX = followX;
                s_lastSetY = followY;
            }
        }
    }

    // ── 面板尺寸跟随 (仅跟随模式) ──
    // 宽度用本帧自适应目标PANEL_W(非读回的陈旧值): 语言/字号切换时
    // PANEL_W即时变化, 窗口宽度随之更新 → 长翻译label不再溢出。
    // (ui_begin传的PANEL_W仅Appearing生效, 运行期必须此处主动刷新)
    // 高度跟随图片显示高度。用户拖走面板(自由模式)后不再覆盖, 可自由放置。
    if (!s_userDragged && s_hostApi->ui_set_window_size) {
        s_hostApi->ui_set_window_size(PANEL_W, desiredPanelH);
    }
    // 获取实际面板高度 (用于后续布局)
    if (s_hostApi->ui_get_window_size) {
        float pw, ph;
        s_hostApi->ui_get_window_size(&pw, &ph);
        panelH = ph;
    }

        // 声浪开关 + 声场开关 + 恢复默认 (声浪分析统一使用系统音频模式, 无"系统"开关)
        bool awEnabled = g_airwave.isEnabled();
        if (s_hostApi->ui_checkbox("声浪", &awEnabled)) {
            g_airwave.setEnabled(awEnabled);
            if (s_hostApi->config_set_bool)
                s_hostApi->config_set_bool("airwaveEnabled", awEnabled);
        }
        if (s_hostApi->ui_same_line) s_hostApi->ui_same_line();
        bool awSoundField = g_airwave.isSoundFieldEnabled();
        if (s_hostApi->ui_checkbox("声场", &awSoundField)) {
            g_airwave.setSoundField(awSoundField);
            if (s_hostApi->config_set_bool)
                s_hostApi->config_set_bool("airwaveSoundField", awSoundField);
        }
        if (s_hostApi->ui_same_line) s_hostApi->ui_same_line();
        if (s_hostApi->ui_button("恢复默认")) {
            // 全图气动: 有线框/水波/激活粒子→0; 无特效→音乐1/非音乐0
            // (#7965 非音乐模式默认关闭, 与setCurrentImage逻辑一致)
            bool hasCurves = hasSoftbodyCurves(g_overlay.currentCurves());
            bool hasRipple = hasWaterRippleEffect();
            bool hasParticles = hasActiveParticleEffect();
            float defIdle = (hasCurves || hasRipple || hasParticles)
                                ? 0.0f
                                : (g_viewer.isMusic ? 1.0f : 0.0f);
            const float defs[] = {1.0f, 0.16f, 0.4f, 2.0f, 50.0f, 100.0f, defIdle, 330.0f, 300.0f};
            const char* keys[] = {"airwaveVolume","airwaveDuration","airwaveWavelength","airwaveFrequency","airwaveBeatMult","airwaveBassMult","airwaveIdleMult","airwaveDirection","airwaveAeroDirection"};
            for (int i = 0; i < 9; i++)
                if (s_hostApi->config_set_float) s_hostApi->config_set_float(keys[i], defs[i]);
            g_airwave.setVolume(1.0f);
            g_airwave.setDuration(0.16f);
            g_airwave.setWavelength(0.4f);
            g_airwave.setFrequency(2.0f);
            g_airwave.setMultipliers(50.0f, 100.0f, defIdle);
            g_airwave.setDirection(330.0f);
            g_airwave.setAeroDirection(300.0f);
            if (s_hostApi->config_set_bool) s_hostApi->config_set_bool("airwaveSoundField", true);
            g_airwave.setSoundField(true);
        }

        s_hostApi->ui_separator();

        // ── 滑条宽度自适应(防文本溢出的根本手段) ──
        // ImGui滑条布局: [滑框(width)] gap(label宽) [label渲染在框右侧]
        // 默认滑框宽=窗口×0.65, 长翻译label(英/德语)叠加后超出内容区 → 文本溢出窗口被裁。
        // 显式指定: 滑框宽 = 内容区宽 - 本帧最长label宽 - 间隙 → 任何语言下
        // "滑框+最长label"恰好填满内容区, 文本永不溢出(短label行滑框偏宽, 视觉对齐)。
        float sliderFrameW = 0;
        if (s_hostApi->ui_set_next_item_width && s_hostApi->ui_get_content_region_avail) {
            float availW = 0, availH = 0;
            s_hostApi->ui_get_content_region_avail(&availW, &availH);
            float minFrame = s_hostApi->ui_px ? s_hostApi->ui_px(60) : 60.0f;
            sliderFrameW = availW - maxSliderLabelW - itemGap;
            if (sliderFrameW < minFrame) sliderFrameW = minFrame;
        }

        // 声浪总体参数
            float awVol = g_config.airwaveVolume;
            if (s_hostApi->ui_set_next_item_width && sliderFrameW > 0)
                s_hostApi->ui_set_next_item_width(sliderFrameW);
            if (s_hostApi->ui_slider_float("力度系数", &awVol, 0, 2)) {
                if (s_hostApi->config_set_float) s_hostApi->config_set_float("airwaveVolume", awVol);
                g_airwave.setVolume(awVol);
            }
            float awDir = g_config.airwaveDirection;
            if (s_hostApi->ui_set_next_item_width && sliderFrameW > 0)
                s_hostApi->ui_set_next_item_width(sliderFrameW);
            if (s_hostApi->ui_slider_float("力度方向(0~360°,-1随机)", &awDir, -1, 360)) {
                if (s_hostApi->config_set_float) s_hostApi->config_set_float("airwaveDirection", awDir);
                g_airwave.setDirection(awDir);
            }
            float awDur = g_config.airwaveDuration;
            if (s_hostApi->ui_set_next_item_width && sliderFrameW > 0)
                s_hostApi->ui_set_next_item_width(sliderFrameW);
            if (s_hostApi->ui_slider_float("持续时间", &awDur, 0, 0.5f)) {
                if (s_hostApi->config_set_float) s_hostApi->config_set_float("airwaveDuration", awDur);
                g_airwave.setDuration(awDur);
            }
            float awWL = g_config.airwaveWavelength;
            if (s_hostApi->ui_set_next_item_width && sliderFrameW > 0)
                s_hostApi->ui_set_next_item_width(sliderFrameW);
            if (s_hostApi->ui_slider_float("波纹波长", &awWL, 0.01f, 2.0f)) {
                if (s_hostApi->config_set_float) s_hostApi->config_set_float("airwaveWavelength", awWL);
                g_airwave.setWavelength(awWL);
            }
            float awFreq = g_config.airwaveFrequency;
            if (s_hostApi->ui_set_next_item_width && sliderFrameW > 0)
                s_hostApi->ui_set_next_item_width(sliderFrameW);
            if (s_hostApi->ui_slider_float("波纹频率", &awFreq, 0, 10)) {
                if (s_hostApi->config_set_float) s_hostApi->config_set_float("airwaveFrequency", awFreq);
                g_airwave.setFrequency(awFreq);
            }

            s_hostApi->ui_separator();

            // 力度倍率设置
            float beatMult = g_config.airwaveBeatMult;
            if (s_hostApi->ui_set_next_item_width && sliderFrameW > 0)
                s_hostApi->ui_set_next_item_width(sliderFrameW);
            if (s_hostApi->ui_slider_float("律动力度", &beatMult, 0, 100)) {
                if (s_hostApi->config_set_float) s_hostApi->config_set_float("airwaveBeatMult", beatMult);
            }
            float bassMult = g_config.airwaveBassMult;
            if (s_hostApi->ui_set_next_item_width && sliderFrameW > 0)
                s_hostApi->ui_set_next_item_width(sliderFrameW);
            if (s_hostApi->ui_slider_float("重低音力度", &bassMult, 0, 200)) {
                if (s_hostApi->config_set_float) s_hostApi->config_set_float("airwaveBassMult", bassMult);
            }
            // 全图气动: 始终可调, 有线框默认0但允许用户手动改
            float idleMult = g_config.airwaveIdleMult;
            if (s_hostApi->ui_set_next_item_width && sliderFrameW > 0)
                s_hostApi->ui_set_next_item_width(sliderFrameW);
            if (s_hostApi->ui_slider_float("全图气动", &idleMult, 0, 2)) {
                if (s_hostApi->config_set_float)
                    s_hostApi->config_set_float("airwaveIdleMult", idleMult);
            }
            float awAeroDir = g_config.airwaveAeroDirection;
            if (s_hostApi->ui_set_next_item_width && sliderFrameW > 0)
                s_hostApi->ui_set_next_item_width(sliderFrameW);
            if (s_hostApi->ui_slider_float("气动方向(0~360°,-1随机)", &awAeroDir, -1, 360)) {
                if (s_hostApi->config_set_float) s_hostApi->config_set_float("airwaveAeroDirection", awAeroDir);
                g_airwave.setAeroDirection(awAeroDir);
            }
            g_airwave.setMultipliers(beatMult, bassMult, idleMult);

            s_hostApi->ui_separator();

            // 实时曲线图 — 自适应高度: 单个曲线 min 8px, max 120px
            // 高度不够(单曲线<8px) → 隐藏所有曲线图, 仅保留控制面板
            bool showCurves = false;
            float plotH = 0;
            int histCount = g_airwave.getHistoryCount();
            int histOff = g_airwave.getHistoryOffset();

            if (s_hostApi->ui_get_content_region_avail) {
                float availW, availH;
                s_hostApi->ui_get_content_region_avail(&availW, &availH);
                // 底部指示器高度随字号缩放
                float reservedBottom = s_hostApi->ui_px ? s_hostApi->ui_px(30) : 30.0f;
                float usableH = availH - reservedBottom;
                plotH = usableH / 3.0f;
                float plotMaxH = s_hostApi->ui_px ? s_hostApi->ui_px(120) : 120.0f;
                float plotMinH = s_hostApi->ui_px ? s_hostApi->ui_px(8) : 8.0f;
                if (plotH > plotMaxH) plotH = plotMaxH;
                if (plotH >= plotMinH) showCurves = true;
            }

            if (showCurves && s_hostApi->ui_plot_lines_sized) {
                // 顺序: 声浪力度(上) → 低音能量(中) → 综合强度(下)
                // 图框宽度自适应: PlotEx与滑条同构(label渲染在图框右侧,
                // imgui_widgets.cpp:8923), 用与滑框相同的自适应宽度防翻译溢出。
                if (s_hostApi->ui_set_next_item_width && sliderFrameW > 0)
                    s_hostApi->ui_set_next_item_width(sliderFrameW);

                // 声浪力度: 自动scale
                float maxForce = 0;
                for (int i = 0; i < histCount; i++)
                    maxForce = std::max(maxForce, g_airwave.getForceHistory()[i]);
                if (maxForce < 1e-10f) maxForce = 1e-5f;
                s_hostApi->ui_plot_lines_sized("声浪力度", g_airwave.getForceHistory(),
                                         histCount, 0.0f, maxForce * 1.2f, nullptr, histOff, plotH);

                if (s_hostApi->ui_set_next_item_width && sliderFrameW > 0)
                    s_hostApi->ui_set_next_item_width(sliderFrameW);
                // 低音能量: scale自动找最大值
                float maxBass = 0;
                for (int i = 0; i < histCount; i++)
                    maxBass = std::max(maxBass, g_airwave.getBassHistory()[i]);
                if (maxBass < 1e-10f) maxBass = 1e-4f;
                s_hostApi->ui_plot_lines_sized("低音能量", g_airwave.getBassHistory(),
                                         histCount, 0.0f, maxBass * 1.2f, nullptr, histOff, plotH);

                if (s_hostApi->ui_set_next_item_width && sliderFrameW > 0)
                    s_hostApi->ui_set_next_item_width(sliderFrameW);
                s_hostApi->ui_plot_lines_sized("综合强度", g_airwave.getIntensityHistory(),
                                         histCount, 0.0f, 1.0f, nullptr, histOff, plotH);
            } else if (showCurves && s_hostApi->ui_plot_lines) {
                // 回退: 旧API固定高度
                // 声浪力度
                float maxForce = 0;
                for (int i = 0; i < histCount; i++)
                    maxForce = std::max(maxForce, g_airwave.getForceHistory()[i]);
                if (maxForce < 1e-10f) maxForce = 1e-5f;
                s_hostApi->ui_plot_lines("声浪力度", g_airwave.getForceHistory(),
                                         histCount, 0.0f, maxForce * 1.2f, nullptr, histOff);

                // 低音能量
                float maxBass = 0;
                for (int i = 0; i < histCount; i++)
                    maxBass = std::max(maxBass, g_airwave.getBassHistory()[i]);
                if (maxBass < 1e-10f) maxBass = 1e-4f;
                s_hostApi->ui_plot_lines("低音能量", g_airwave.getBassHistory(),
                                         histCount, 0.0f, maxBass * 1.2f, nullptr, histOff);

                s_hostApi->ui_plot_lines("综合强度", g_airwave.getIntensityHistory(),
                                         histCount, 0.0f, 1.0f, nullptr, histOff);
            }

            // 事件指示器: 律动 / 重低音 固定位置并排显示
            // 有事件→亮色, 无事件→暗色 (0.3秒平滑消退)
            // 独立检测beatFlag和bassBurstFlag, 不再互斥
            static double s_beatFlashTime = -10;
            static double s_bassFlashTime = -10;
            AnalysisResult aw = g_airwave.getAnalysis();
            double nowT = s_hostApi->ui_get_time ? s_hostApi->ui_get_time() : 0;
            if (aw.beatFlag)
                s_beatFlashTime = nowT;
            if (aw.bassBurstFlag)
                s_bassFlashTime = nowT;

            float beatAlpha = std::max(0.0f, 1.0f - (float)(nowT - s_beatFlashTime) / 0.3f);
            float bassAlpha = std::max(0.0f, 1.0f - (float)(nowT - s_bassFlashTime) / 0.3f);
            // 律动: 暗→亮 (0.2*0.4=暗灰 → 0.2*1=青蓝)
            s_hostApi->ui_text_colored(0.2f * (0.4f + 0.6f * beatAlpha),
                                        0.8f * (0.4f + 0.6f * beatAlpha),
                                        1.0f * (0.4f + 0.6f * beatAlpha), 1.0f, "律动");
            if (s_hostApi->ui_same_line) s_hostApi->ui_same_line();
            // 重低音: 暗→亮 (1.0*0.4=暗红 → 1.0*1=红)
            s_hostApi->ui_text_colored(1.0f * (0.4f + 0.6f * bassAlpha),
                                        0.2f * (0.4f + 0.6f * bassAlpha),
                                        0.1f * (0.4f + 0.6f * bassAlpha), 1.0f, "重低音");

        s_hostApi->ui_end();
}

} // namespace airwave
