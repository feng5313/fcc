// ============================================================================
// fcc — 渲染管线实现
// ============================================================================
#define IMGUI_DEFINE_MATH_OPERATORS
#include "crt_safe.h"
#include "renderer.h"
#include "viewer.h"
#include "config.h"
#include "ui_tooltip.h"  // uiTip: 悬浮提示自动换行(#2829); toast宽度 g_config.toastWidth
#include "tip_dismiss.h" // (#2836) toast「不再提示」链接矩形登记
#include "adaptive_quality.h" // 弱GPU自适应画质(阴影降级查询)
#include "dyn_mode.h"         // 动态模式(#3443: 信息栏档名/隐藏FPS段)
// 安装程序版"安装"入口/向导覆盖层(self_installer.cpp 提供)
extern "C" void selfInstOverlayHook();
extern "C" void selfInstWizardHook();  // 安装向导窗口(独立顶层, 可交互)
#include "curve.h"
#include "log.h"
#include "wake_registry.h"   // 序14: 首帧沿唤醒让路等待方
#include "texture_cache.h"  // destroyAnimOwnedTexture (动画纹理所有权)

#include "plugins/plugin_host.h"
#include "media_api.h"
#include "media_gate.h"   // #2654 mediaPlaybackPaused(视频/各内置动画播放器暂停态单源)
#include "video_control_panel.h"
#include "music_control_panel.h"
#include "settings_ui.h"
#include "self_installer.h"  // g_installerMode: 安装程序版特效文字不可点(#10892)
#include "input_handler.h"     // consumeCloseImGuiPopupsRequest (#2220 Esc关闭链)
#include "input_core.h"        // (#3049) 统一事件系统: 鼠标键电平单一真值
#include "llm/llm_ui.h"       // AI助手窗口(L键)
#include "cursor_cross.h"    // 十字定位光标渲染(#2299)
#include "i18n.h"
#include "ui_theme.h"
#include "ui_automation.h"  // 通用UI自动化: io事件注入pump+窗口快照(#2432)
#include "panel_snap.h"     // (#3070 F7) 面板单向宽度: 行内在需求桶每帧换帧
#include "fcc_version.h"
#include "image_decoder.h"
#include "fcp_format.h"   // (#2746) .fcc图层参数数值+解码侧图层缓存(看图侧GPU逐层起效)
#include "image_ops.h"    // imageOpsStopFcpAudio (进编辑模式停止fcp音频)
#include "js_facade.h"    // (#3363) QuickJS插件门面(SVG内嵌js脚本驱动)
#include "../3rd/nanosvg.h"      // (#3390动态渲染) mini-SVG物化光栅(实现于image_decoder TU)
#include "../3rd/nanosvgrast.h"  // (#3390) 直链nsvgCreateRasterizer/nsvgRasterize
#include <functional>     // (#3390) std::function递归物化
#include <list>           // (#3363) ViewerVecCacheEntry.jsSynth: 节点地址稳定(perCurve指针不悬垂)
#include <deque>          // (#3385) s_vsaSlots容器: push_back分段存储不迁移元素(槽内指针恒一致)
#include <unordered_set>  // (#3363) svgJsDrive旁路日志节流(id,attr去重)
#include <cstdio>         // (#3380) fprintf(stderr)诊断(LOGD/dbgPrint受g_debugEnabled抑制不可见)
#include "main_dispatch.h"  // (#15117) fcc::mainThreadPost: enter提取worker完成回主线程
#include "keybind_system.h" // shortcutForAction(#12484 信息栏隐藏开关tooltip键位)

// 粒子系统
#include "particle/particle_ui.h"
#include "font_registry.h"
#include "softbody_render.h"
#include "airwave.h"   // 声浪/声场面板(主体内置)
#include "weather_system.h"  // 天气/天空/海洋面板(主体内置)

// 照片编辑器
#include "photo_editor/editor_ui.h"
#include "photo_editor/editor.h"
#include "photo_editor/editor_paint.h"   // (#2749) 调色范围并集蒙版GPU构建(线框/蒙版图层)

#include "dx11_context.h"
#include "dx11_slot_audit.h"  // (#2948) 着色器槽位审计: CB违规 → 可见 toast
#include "dx11_sky.h"  // drawTrailDebugOverlay (#2663 云轨迹交互显示)
#include "warp_boot.h"   // (#2345) WARP先行期交互渲染前对齐
extern "C" uint32_t dx11CreateColorTexture(int w, int h);
extern "C" bool dx11CopyFromRawTexture(uint32_t dstId, void* srcTex2d);

#ifdef _WIN32
#include <windows.h>
#include <objbase.h>
#include <wincodec.h>
#include <propvarutil.h>
#include "platform_win32.h"
#include "desktop_wallpaper.h"
#else
#include "platform_win32.h"
#endif
// fs::path 文件名 → UTF-8：由 str_convert.h 提供
#include "str_convert.h"
using namespace fcc;

#include "imgui.h"
#include "imgui_internal.h"
#include "engine/engine_rpc.h"   // P1: uiDrawAll("/world/ui" 声明式面板)


#include "platform_time.h"

#include <mutex>
#include <set>
#include <thread>
#include <vector>

#include "pay/pay_stub.h" // 捐赠对话框每帧挂载点（实现位于密文模块）
#include "ext_pay.h"      // 插件/扩展付费对话框每帧渲染（插件单独收费）
#include "fcp_password_ui.h"   // (#3038) fcc加密密码框每帧渲染(任意模式)
#include "fcp_crypto.h"       // (#3036) needsPassword — 弹框取消后锁定档提示层
#include "image_list.h"       // (#3036) splitSourcePageKey — 提示层档路径拆分
#include "ui_theme.h"         // (#3036) mp系色+uiPx — 提示层fcc面板风格
#include "updater.h"      // 自动更新每帧 tick（Toast 派发/清理/更新后退出编排）
#include "crash_report.h"  // 崩溃报告每帧 tick（Toast 派发/当前文件名无锁快照）
#include "hot_reload_error.h"  // 热重载报错独立窗口渲染
#include "busy_indicator.h"    // #2103: 后台忙碌提示(图片左下角黑边黄字)
#include "corner_about.h"      // #3078 #15550: 图片左下角「风吹吹+版本」关于徽标
#include "capture_recorder.h"  // #2304: 截屏录屏面板每帧渲染+录制指示器
// #9707/#9711: 看门狗卡死提示(左下角, 点击→crashrep崩溃报告窗) — watchdog_ui.cpp
void settingsInitDefaults();   // settings_ui.cpp
engine::Node* ensureWatchdogBadgeNode();  // watchdog_ui.cpp (#2719 引擎化)

// GLFW类型(g_window)仅GL构建需要(glfw_impl后端); DX构建无GLFW(F#2173)

#include <algorithm>
#include <array>    // (#3390) ViewerVecCacheEntry.jsXfP/jsXfOinv矩阵缓存
#include <chrono>
#include <cmath>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

// 视频 FBO 的 GL 常量
#ifndef GL_FRAMEBUFFER
#define GL_FRAMEBUFFER 0x8D40
#endif
#ifndef GL_COLOR_ATTACHMENT0
#define GL_COLOR_ATTACHMENT0 0x8CE0
#endif
#ifndef GL_FRAMEBUFFER_COMPLETE
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#endif
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
#endif

// 本模块拥有的全局变量
// g_backend 在 render_backend.h 中声明
render::MeshHandle g_mesh = render::INVALID_MESH;
// renderFrame 内部分段诊断标记 (#9656 vsync切换卡顿定位:
// SLOW帧打印此标记 = 冻结发生时renderFrame执行到的段)
const char* g_rfStage = "";
// ui段细分标记 (#9656: u.renderFrame=renderFrame内部 / u.hitRegion=
// updateWindowHitRegion / u.frameLogic=跳帧路径updateViewerFrameLogic)
const char* g_uiStage = "";
// #9621: 视频首帧上屏信号（见 renderer.h 声明处注释）
std::atomic<bool> g_videoFirstFrameShown{false};

// 信息栏退出按钮矩形（每帧由 renderFrame 更新）
InfoBarCloseBtnRect g_infoBarCloseBtn;
// 信息栏最小化按钮矩形（每帧由 renderFrame 更新）
InfoBarMinBtnRect g_infoBarMinBtn;
// 信息栏可点击文字区域（滚轮模式、速退模式）
InfoBarClickRect g_infoBarWheelModeBtn;
InfoBarClickRect g_infoBarHideBtn; // 隐藏开关（顶置左侧）
InfoBarClickRect g_infoBarTopMostBtn;
InfoBarClickRect g_infoBarResidentBtn;
InfoBarClickRect g_infoBarFpsBtn;
InfoBarClickRect g_infoBarFxBtn; // 特效级别开关
InfoBarClickRect g_infoBarMultiInstBtn; // 多实例开关（设置"允许多开"）
InfoBarClickRect g_infoBarAboutBtn; // #10882: 应用名+版本号 → 设置「关于」页
// 信息栏文件名左侧导航三按钮（左切换/播放暂停/右切换）
InfoBarClickRect g_infoBarPrevBtn;
InfoBarClickRect g_infoBarPlayBtn;
InfoBarClickRect g_infoBarNextBtn;

// 图片区域右上角"最小化/关闭"按钮矩形（悬浮显示时由 renderFrame 更新）
ImgCornerBtnRect g_imgCornerMinBtn;
ImgCornerBtnRect g_imgCornerCloseBtn;
// Toast 提示框矩形（renderFrame 写入实测矩形, updateWindowHitRegion 消费）
InfoBarClickRect g_toastRect;
InfoBarClickRect g_hoverTipRect;   // (#2876) hover 提示面板实测矩形(拖动命中/窗口可见区)
// 图片右上角按钮淡入淡出状态（0=隐藏 1=完全显示）
static float s_imgCornerAlpha = 0.0f;
static double s_imgCornerLastT = 0.0f;

// ============================================================================
// (#2946 v52) 合成拖拽光标注入 — 调试/自动化取证通道
// 物理光标无法程序化移动(键鼠操控禁令), 渲染段拖拽位置即时重算
// (renderImage3D_Dynamic 内 "#2703风主令" 块)读物理 GetCursorPos —
// 合成拖拽注入的 offset 每渲染帧被它锚定回静止光标位置(实证: 42帧
// 截图零差异)。注入激活时该重算改用注入位置: offset = dragOffX +
// (注入光标 - dragStartX), 与真实拖拽同公式同数据源, 全管线(渲染/
// region/呈现/ImGui输入)等效真实路径。仅主线程读写(渲染线程=主线程)。
// ============================================================================
static bool s_dragCurInjActive = false;
static float s_dragCurInjX = 0.0f, s_dragCurInjY = 0.0f;
void fccSetDragCursorInject(bool active, float x, float y) {
    s_dragCurInjActive = active;
    s_dragCurInjX = x;
    s_dragCurInjY = y;
}
// 渲染段消费: 注入未激活返回 false(走物理 GetCursorPos)
bool fccDragCursorInject(POINT* pt) {
    if (!s_dragCurInjActive) return false;
    pt->x = (LONG)s_dragCurInjX;
    pt->y = (LONG)s_dragCurInjY;
    return true;
}

// 计算图片区域右上角按钮几何（旋转感知 AABB，钳制到屏幕内）
// 按钮条 = 关闭(右)+最小化(左) 两个 btnSize 正方形，内缩 4px 贴图片右上角；
// 小图自适应缩小（两按钮+边距能放进图片，最小 10px）；触发区 = 按钮条外扩 12px。
ImgCornerBtnGeom computeImgCornerBtnGeom() {
    ImgCornerBtnGeom g;
    auto& v = g_viewer;
    if (!v.dimsLoaded || v.baseW <= 0 || v.baseH <= 0 || !v.textureId)
        return g;
    if (editor::isEditorActive() || desktopWallpaperIsActive())
        return g;
    // 图片隐藏模式 — 图片不可见，右上角按钮无依附对象（防空白处悬浮按钮）
    if (v.imageHidden)
        return g;
    float ax, ay, aw, ah;
    v.displayQuadAABB(ax, ay, aw, ah); // 任意角度旋转的屏幕 AABB
    if (aw <= 1.0f || ah <= 1.0f)
        return g;
    constexpr float kInset = 4.0f;   // 与图片边缘的间距
    constexpr float kMinBtn = 10.0f; // 按钮最小边长
    // 按钮尺寸：同信息栏 24px；小图时按宽（两按钮）/高（一按钮）自适应缩小
    float bs = 24.0f;
    bs = std::min(bs, std::max(kMinBtn, (aw - kInset * 2.0f) * 0.5f));
    bs = std::min(bs, std::max(kMinBtn, ah - kInset * 2.0f));
    // 按钮条锚点（钳制到屏幕可见区，图片拖出屏幕时按钮仍可见可点）
    float stripR = std::min(ax + aw - kInset, v.screenW - 2.0f);
    float stripT = std::max(ay + kInset, 2.0f);
    g.btnSize = bs;
    g.stripR = stripR;
    g.stripT = stripT;
    constexpr float kZonePad = 12.0f; // 触发区外扩（隐藏时可"摸到"）
    g.zoneX1 = stripR - bs * 2.0f - kZonePad;
    g.zoneY1 = stripT - kZonePad;
    g.zoneX2 = stripR + kZonePad;
    g.zoneY2 = stripT + bs + kZonePad;
    g.available = true;
    return g;
}

// 鼠标是否处于图片右上角按钮触发区
// 信息栏可见时不触发（屏幕右上已有同款按钮，避免重叠）；鼠标在屏幕顶部
// 边缘触发条（信息栏即将显示, 贴顶触发区）也不触发。高度与
// viewer.h 的 kInfoBarTopEdgeH 保持一致。
bool imgCornerHovered() {
    auto& v = g_viewer;
    ImgCornerBtnGeom g = computeImgCornerBtnGeom();
    return g.available && !v.infoBarVisible && v.lastMouseY >= kInfoBarTopEdgeH &&
           v.lastMouseX >= g.zoneX1 && v.lastMouseX <= g.zoneX2 &&
           v.lastMouseY >= g.zoneY1 && v.lastMouseY <= g.zoneY2;
}

// (#2678) 右上角按钮悬浮淡入/淡出是否进行中 — 主循环静态场景签名门查询
// (动画未完成期间须连续渲染帧推进s_imgCornerAlpha, 不得静态休眠)。
bool imgCornerFadeAnimating() {
    return s_imgCornerAlpha != (imgCornerHovered() ? 1.0f : 0.0f);
}

// ============================================================================
// UI 主题 — 根据用户配置的背景色和文字色，设置 ImGui 全局颜色样式
// 在 ImGui::NewFrame() 后、所有窗口渲染前调用
//
// 设计原则：
//   1. 默认主题（黑底白字）== 修改前的 ImGui 默认样式（Dark 主题），
//      唯一例外: 面板表面色 alpha 归一为完全不透明（#2722 — 用户透明
//      通道 255 必须完全不透明, Dark 基准 WindowBg 自带 0.94 alpha）。
//      恢复默认 = 恢复修改前的界面外观，这是"最好的主题"。
//   2. 用户自定义 bg/text 时，以 Dark 主题为基准做色调变换：
//      - 背景类颜色跟随用户背景色偏移
//      - 文字类颜色跟随用户文字色偏移
//      - 强调色（滑块/按钮/勾选/标签头）保持 Dark 主题的蓝色系结构，
//        仅按背景明暗在亮蓝/深蓝之间切换，保证任意配色下控件可辨识。
// ============================================================================

// ImGui 默认（Dark）主题颜色快照，在 saveDefaultUITheme() 中保存
// （必须在任何样式修改前调用，否则快照不是"修改前"的默认值）
static ImVec4 s_defaultThemeColors[ImGuiCol_COUNT];
static bool s_defaultThemeSaved = false;

// (#2722) 面板表面色 alpha 归一为完全不透明。
// Dark 基准自带半透明: WindowBg/PopupBg=0.94, TitleBgCollapsed=0.51 —
// 快照原样保存会导致默认主题(=用户配置全默认,A=255)面板仍残留透明,
// 且比 A=254 的自定义主题(直接映射≈1.0)更透明。归一后默认/自定义路径
// 在 A=255 时均完全不透明, RGB 层次不受影响。
static void makeThemeSurfacesOpaque(ImVec4* colors) {
    for (ImGuiCol col : { ImGuiCol_WindowBg, ImGuiCol_PopupBg, ImGuiCol_TitleBg,
                          ImGuiCol_TitleBgActive, ImGuiCol_TitleBgCollapsed,
                          ImGuiCol_MenuBarBg })
        colors[col].w = 1.0f;
}

// (#4319) 风主令：任何弹窗/导航都不压暗背景（ImGui Dark 默认 Modal 0.35、
// NavWindowing 0.20 半透明黑遮罩，过时做法）。快照阶段归零 → 默认主题恢复路径、
// 自定义主题派生路径、applyUITheme 显式置零三处基准一致。
static void makeThemeNoDimBackground(ImVec4* colors) {
    colors[ImGuiCol_ModalWindowDimBg] = ImVec4(0, 0, 0, 0.0f);
    colors[ImGuiCol_NavWindowingDimBg] = ImVec4(0, 0, 0, 0.0f);
}

void saveDefaultUITheme() {
    const ImVec4* colors = ImGui::GetStyle().Colors;
    for (int i = 0; i < ImGuiCol_COUNT; i++)
        s_defaultThemeColors[i] = colors[i];
    makeThemeSurfacesOpaque(s_defaultThemeColors);
    makeThemeNoDimBackground(s_defaultThemeColors);
    s_defaultThemeSaved = true;
}

void restoreDefaultUITheme() {
    if (s_defaultThemeSaved) {
        ImVec4* colors = ImGui::GetStyle().Colors;
        for (int i = 0; i < ImGuiCol_COUNT; i++)
            colors[i] = s_defaultThemeColors[i];
    } else {
        // 未保存过快照（理论上不会发生）：直接用 ImGui 内置 Dark 主题
        ImGui::StyleColorsDark();
        makeThemeSurfacesOpaque(ImGui::GetStyle().Colors);
        makeThemeNoDimBackground(ImGui::GetStyle().Colors);
    }
}

// ============================================================================
// 面板自适应缩放 — 字体放大时面板固定像素尺寸等比放大, 防止内容被裁切
// 基准: 默认字号15px → 1.0
// ============================================================================
float uiPanelScale() {
    float base = 15.0f;
    int fs = g_config.uiFontSize > 0 ? g_config.uiFontSize : 15;
    float s = (float)fs / base;
    // 字号小于基准时不缩小面板(小字体不需要更小面板), 仅放大
    return s > 1.0f ? s : 1.0f;
}

float uiPx(float logicalPx) { return logicalPx * uiPanelScale(); }

// (#2581) 信息栏本体高度：渲染帧按主字体行高更新(>=32)，背景绘制与
// input_handler 热区判定共用，超大字体下确保文字完整落在背景内。
float g_infoBarH = 32.0f;

// 判断当前主题配置是否为"默认主题"（黑底白字 + 默认亮蓝强调色，全部不透明）
static bool isDefaultThemeConfig() {
    return g_config.themeBgR == 0 && g_config.themeBgG == 0 && g_config.themeBgB == 0 &&
           g_config.themeBgA == 255 &&
           g_config.themeTextR == 255 && g_config.themeTextG == 255 && g_config.themeTextB == 255 &&
           g_config.themeTextA == 255 &&
           g_config.themeAccentR == 66 && g_config.themeAccentG == 150 && g_config.themeAccentB == 250 &&
           g_config.themeAccentA == 255;
}

// 颜色亮度（0-1）
static float colorLum(const ImVec4& c) {
    return 0.299f * c.x + 0.587f * c.y + 0.114f * c.z;
}

static void applyUITheme() {
    // 只在主题色变化时重新设置（避免每帧重复计算所有颜色）
    static int s_lastBgR = -1, s_lastBgG = -1, s_lastBgB = -1, s_lastBgA = -1;
    static int s_lastTxR = -1, s_lastTxG = -1, s_lastTxB = -1, s_lastTxA = -1;
    static int s_lastAcR = -1, s_lastAcG = -1, s_lastAcB = -1, s_lastAcA = -1;
    if (s_lastBgR == g_config.themeBgR && s_lastBgG == g_config.themeBgG &&
        s_lastBgB == g_config.themeBgB && s_lastBgA == g_config.themeBgA &&
        s_lastTxR == g_config.themeTextR && s_lastTxG == g_config.themeTextG &&
        s_lastTxB == g_config.themeTextB && s_lastTxA == g_config.themeTextA &&
        s_lastAcR == g_config.themeAccentR && s_lastAcG == g_config.themeAccentG &&
        s_lastAcB == g_config.themeAccentB && s_lastAcA == g_config.themeAccentA)
        return;
    s_lastBgR = g_config.themeBgR; s_lastBgG = g_config.themeBgG; s_lastBgB = g_config.themeBgB; s_lastBgA = g_config.themeBgA;
    s_lastTxR = g_config.themeTextR; s_lastTxG = g_config.themeTextG; s_lastTxB = g_config.themeTextB; s_lastTxA = g_config.themeTextA;
    s_lastAcR = g_config.themeAccentR; s_lastAcG = g_config.themeAccentG; s_lastAcB = g_config.themeAccentB; s_lastAcA = g_config.themeAccentA;

    // 默认主题（黑底白字）→ 恢复修改前的 ImGui 默认样式
    if (isDefaultThemeConfig()) {
        restoreDefaultUITheme();
        return;
    }

    // 用户自定义主题 → 以 Dark 主题为基准做色调变换
    // 若快照缺失则先建立（保证算法可用）
    if (!s_defaultThemeSaved)
        saveDefaultUITheme();

    ImVec4 bg(g_config.themeBgR / 255.0f, g_config.themeBgG / 255.0f, g_config.themeBgB / 255.0f, g_config.themeBgA / 255.0f);
    ImVec4 text(g_config.themeTextR / 255.0f, g_config.themeTextG / 255.0f, g_config.themeTextB / 255.0f, g_config.themeTextA / 255.0f);
    // 用户自选的 Alpha 透明通道（0-1）。面板表面色（窗口/标题栏/弹窗）
    // 直接采用该透明度（255=完全不透明）；装饰性叠加色保留 Dark 基准
    // alpha 层次后再乘以用户为该色系选择的透明度。
    const float bgAlpha = g_config.themeBgA / 255.0f;
    const float txAlpha = g_config.themeTextA / 255.0f;
    const float acAlpha = g_config.themeAccentA / 255.0f;
    const float bgLum = colorLum(bg);
    const float txLum = colorLum(text);

    // mix: 线性插值两个颜色
    auto mix = [](const ImVec4& a, const ImVec4& b, float t) {
        return ImVec4(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, 1.0f);
    };
    // clamp 颜色分量到 [0,1]（保留 alpha）
    auto clampV = [](const ImVec4& v) {
        return ImVec4(std::clamp(v.x, 0.0f, 1.0f), std::clamp(v.y, 0.0f, 1.0f),
                      std::clamp(v.z, 0.0f, 1.0f), std::clamp(v.w, 0.0f, 1.0f));
    };
    // Dark 主题基准：背景基准 = 默认 WindowBg 的 RGB，文字基准 = 默认 Text 的 RGB
    const ImVec4& darkBg = s_defaultThemeColors[ImGuiCol_WindowBg];
    const ImVec4& darkText = s_defaultThemeColors[ImGuiCol_Text];
    // 背景/文字相对 Dark 基准的偏移量
    const ImVec4 bgOff(bg.x - darkBg.x, bg.y - darkBg.y, bg.z - darkBg.z, 0.0f);
    const ImVec4 txOff(text.x - darkText.x, text.y - darkText.y, text.z - darkText.z, 0.0f);

    // 对 Dark 主题颜色施加偏移（保留原 alpha 层次，再乘用户主题透明度 aMul）
    auto shiftBy = [&](ImGuiCol col, const ImVec4& off, float f = 1.0f, float aMul = 1.0f) {
        const ImVec4& c = s_defaultThemeColors[col];
        return clampV(ImVec4(c.x + off.x * f, c.y + off.y * f, c.z + off.z * f, c.w * aMul));
    };
    // 表面色直接采用用户主题透明度 — A=255 必须完全不透明
    // (Dark 基准 WindowBg/PopupBg 自带 0.94 alpha, 乘法缩放会使 255 仍残留透明)
    auto shiftA = [&](ImGuiCol col, const ImVec4& off, float f, float alpha) {
        const ImVec4& c = s_defaultThemeColors[col];
        return clampV(ImVec4(c.x + off.x * f, c.y + off.y * f, c.z + off.z * f, alpha));
    };
    // 透明度缩放 — 派生色保留自身 alpha 语义，乘用户自选的主题透明度
    auto withA = [](const ImVec4& c, float mul) {
        return ImVec4(c.x, c.y, c.z, c.w * mul);
    };

    // 用户选择的强调色（按钮/滑块/标签等控件色系）
    ImVec4 accent(g_config.themeAccentR / 255.0f, g_config.themeAccentG / 255.0f,
                  g_config.themeAccentB / 255.0f, 1.0f);
    // 背景较亮时加深强调色基准，保证控件在亮背景下可见
    if (bgLum > 0.55f && colorLum(accent) > bgLum - 0.18f)
        accent = clampV(mix(accent, ImVec4(0, 0, 0, 1), 0.18f));
    // 强调色明暗层次（保持色系、深浅分明，参照 Dark 主题的层次结构）：
    ImVec4 accentFaint = clampV(mix(accent, bg, 0.78f));  // 最淡：控件默认底
    ImVec4 accentSoft  = clampV(mix(accent, bg, 0.55f));  // 浅：按钮/滑块槽
    ImVec4 accentMid   = accent;                           // 基准：手柄/勾选/选中
    ImVec4 accentLight = clampV(mix(accent, ImVec4(1,1,1,1), 0.30f)); // 亮：悬停/激活
    ImVec4 accentDark  = clampV(mix(accent, ImVec4(0,0,0,1), 0.35f)); // 暗：按下/标题
    ImVec4 accentDeep  = clampV(mix(accent, ImVec4(0,0,0,1), 0.55f)); // 深：深背景

    // 滑块/手柄类强调色：必须与文字色形成足够对比，保证"滑块中间的文字"可读
    // 规则：若强调色与文字色亮度接近，则在保持色系的前提下加深/提亮
    ImVec4 grabCol = accentMid;
    {
        const float grabLum = colorLum(grabCol);
        const float lumDiff = fabsf(grabLum - txLum);
        if (lumDiff < 0.30f) {
            // 文字偏亮→深色grab，文字偏暗→亮色grab（保持强调色色系）
            grabCol = (txLum < 0.5f) ? accentLight : accentDark;
            if (fabsf(colorLum(grabCol) - txLum) < 0.25f)
                grabCol = (txLum < 0.5f) ? clampV(mix(accent, ImVec4(1, 1, 1, 1), 0.5f))
                                         : clampV(mix(accent, ImVec4(0, 0, 0, 1), 0.55f));
        }
    }

    // 滑块值文字：画在 FrameBg 上，必须与 FrameBg 有足够对比
    // 滑块背景 = 强调色系最淡层次（接近背景），保证文字清晰
    ImVec4 frameBg = accentFaint;
    {
        const float frameLum = colorLum(frameBg);
        const float lumDiff = fabsf(frameLum - txLum);
        if (lumDiff < 0.25f) {
            // 滑块背景与文字亮度太接近 → 向文字反方向调整
            frameBg = mix(frameBg, (txLum < 0.5f) ? ImVec4(1, 1, 1, 1) : ImVec4(0, 0, 0, 1), 0.45f);
        }
    }

    ImVec4* colors = ImGui::GetStyle().Colors;

    // ---- 文字类（跟随文字色偏移 + 文字透明度） ----
    colors[ImGuiCol_Text] = text;
    colors[ImGuiCol_TextDisabled] = shiftBy(ImGuiCol_TextDisabled, txOff, 0.8f, txAlpha);
    colors[ImGuiCol_InputTextCursor] = text;
    colors[ImGuiCol_PlotLines] = shiftBy(ImGuiCol_PlotLines, txOff, 0.7f, txAlpha);
    colors[ImGuiCol_PlotLinesHovered] = withA(grabCol, acAlpha);
    colors[ImGuiCol_PlotHistogram] = shiftBy(ImGuiCol_PlotHistogram, txOff, 0.6f, txAlpha);
    colors[ImGuiCol_PlotHistogramHovered] = withA(grabCol, acAlpha);
    colors[ImGuiCol_TextLink] = withA(grabCol, acAlpha);
    colors[ImGuiCol_TextSelectedBg] = shiftBy(ImGuiCol_TextSelectedBg, bgOff, 0.5f, bgAlpha);
    colors[ImGuiCol_TreeLines] = shiftBy(ImGuiCol_TreeLines, bgOff, 0.6f, bgAlpha);

    // ---- 背景类：窗口/标题栏/弹窗表面 alpha 直接采用用户背景透明度(A=255→完全不透明)；
    // 装饰性叠加色(文字选区/树线)保留 Dark 基准相对层次；控件背景用强调色层次 ----
    colors[ImGuiCol_WindowBg] = shiftA(ImGuiCol_WindowBg, bgOff, 1.0f, bgAlpha);
    colors[ImGuiCol_ChildBg] = s_defaultThemeColors[ImGuiCol_ChildBg];
    colors[ImGuiCol_PopupBg] = shiftA(ImGuiCol_PopupBg, bgOff, 1.0f, bgAlpha);
    colors[ImGuiCol_FrameBg] = withA(frameBg, acAlpha);    // 输入框/滑块背景（最淡）
    colors[ImGuiCol_FrameBgHovered] = withA(accentSoft, acAlpha);
    colors[ImGuiCol_FrameBgActive] = withA(accentMid, acAlpha);
    colors[ImGuiCol_TitleBg] = shiftA(ImGuiCol_TitleBg, bgOff, 1.0f, bgAlpha);
    colors[ImGuiCol_TitleBgActive] = withA(accentDark, acAlpha); // 激活标题栏（暗）
    colors[ImGuiCol_TitleBgCollapsed] = shiftA(ImGuiCol_TitleBgCollapsed, bgOff, 1.0f, bgAlpha);
    colors[ImGuiCol_MenuBarBg] = shiftA(ImGuiCol_MenuBarBg, bgOff, 1.0f, bgAlpha);
    colors[ImGuiCol_ScrollbarBg] = withA(mix(bg, accent, 0.08f), bgAlpha);
    colors[ImGuiCol_TableHeaderBg] = withA(accentSoft, acAlpha);
    colors[ImGuiCol_TableRowBg] = s_defaultThemeColors[ImGuiCol_TableRowBg];
    colors[ImGuiCol_TableRowBgAlt] = withA(mix(bg, accent, 0.05f), bgAlpha);
    colors[ImGuiCol_TableBorderStrong] = withA(mix(bg, accent, 0.35f), acAlpha);
    colors[ImGuiCol_TableBorderLight] = withA(mix(bg, accent, 0.20f), acAlpha);
    colors[ImGuiCol_DragDropTargetBg] = s_defaultThemeColors[ImGuiCol_DragDropTargetBg];

    // ---- 边框/分隔线/滚动条（强调色层次 + 强调透明度） ----
    colors[ImGuiCol_Border] = withA(mix(bg, accent, 0.35f), acAlpha);
    colors[ImGuiCol_BorderShadow] = s_defaultThemeColors[ImGuiCol_BorderShadow];
    colors[ImGuiCol_Separator] = withA(mix(bg, accent, 0.30f), acAlpha);
    colors[ImGuiCol_SeparatorHovered] = withA(accentLight, acAlpha);
    colors[ImGuiCol_SeparatorActive] = withA(accentMid, acAlpha);
    colors[ImGuiCol_ResizeGrip] = withA(accentFaint, acAlpha);
    colors[ImGuiCol_ResizeGripHovered] = withA(accentMid, acAlpha);
    colors[ImGuiCol_ResizeGripActive] = withA(accentLight, acAlpha);
    colors[ImGuiCol_ScrollbarGrab] = withA(accentSoft, acAlpha);
    colors[ImGuiCol_ScrollbarGrabHovered] = withA(accentMid, acAlpha);
    colors[ImGuiCol_ScrollbarGrabActive] = withA(accentLight, acAlpha);

    // ---- 强调类（层次分明：勾选/手柄亮、按钮中、按下暗、标题深；强调透明度） ----
    colors[ImGuiCol_CheckMark] = withA(grabCol, acAlpha);  // 勾选框（亮）
    colors[ImGuiCol_CheckboxSelectedBg] = withA(accentSoft, acAlpha);
    colors[ImGuiCol_SliderGrab] = withA(grabCol, acAlpha); // 滑块手柄（亮）
    colors[ImGuiCol_SliderGrabActive] = withA(clampV(mix(grabCol, text, 0.3f)), acAlpha);
    colors[ImGuiCol_Button] = withA(accentSoft, acAlpha);  // 按钮默认（浅）
    colors[ImGuiCol_ButtonHovered] = withA(accentLight, acAlpha); // 悬停（亮）
    colors[ImGuiCol_ButtonActive] = withA(accentDark, acAlpha); // 按下（暗）
    colors[ImGuiCol_Header] = withA(accentFaint, acAlpha); // 列表项/可折叠头（最淡）
    colors[ImGuiCol_HeaderHovered] = withA(accentSoft, acAlpha);
    colors[ImGuiCol_HeaderActive] = withA(accentMid, acAlpha);
    colors[ImGuiCol_Tab] = withA(accentFaint, acAlpha);    // Tab 未选中（最淡）
    colors[ImGuiCol_TabHovered] = withA(accentSoft, acAlpha);
    colors[ImGuiCol_TabSelected] = withA(accentMid, acAlpha); // Tab 选中（基准）
    colors[ImGuiCol_TabSelectedOverline] = withA(grabCol, acAlpha);
    colors[ImGuiCol_TabDimmed] = withA(mix(bg, accent, 0.10f), acAlpha);
    colors[ImGuiCol_TabDimmedSelected] = withA(accentFaint, acAlpha);
    colors[ImGuiCol_TabDimmedSelectedOverline] = s_defaultThemeColors[ImGuiCol_TabDimmedSelectedOverline];
    colors[ImGuiCol_DragDropTarget] = withA(clampV(mix(accentLight, ImVec4(1, 1, 1, 1), 0.3f)), acAlpha);
    colors[ImGuiCol_NavCursor] = withA(grabCol, acAlpha);
    colors[ImGuiCol_NavWindowingHighlight] = ImVec4(1, 1, 1, 0.7f);
    colors[ImGuiCol_NavWindowingDimBg] = ImVec4(0, 0, 0, 0.0f);
    colors[ImGuiCol_ModalWindowDimBg] = ImVec4(0, 0, 0, 0.0f);  // 风主令：弹窗不压暗图片(#4299/#4319)
    colors[ImGuiCol_UnsavedMarker] = s_defaultThemeColors[ImGuiCol_UnsavedMarker];
}

// ============================================================================
// UI 主题强调色 — 返回当前主题的强调色（用于分类标题等）
// 默认主题 → 默认亮蓝；自定义主题 → 用户选择的强调色
// ============================================================================
ImVec4 getAccentColor() {
    if (isDefaultThemeConfig())
        return ImVec4(0.26f, 0.59f, 0.98f, 1.0f);   // 默认亮蓝
    return ImVec4(g_config.themeAccentR / 255.0f, g_config.themeAccentG / 255.0f,
                  g_config.themeAccentB / 255.0f, g_config.themeAccentA / 255.0f);
}

// ============================================================================
// 媒体面板主题色 — 音乐/视频控制面板的主题派生颜色
// 默认主题 → 返回面板原始硬编码颜色（外观零变化）
// 自定义主题 → 由 themeBg/themeText/themeAccent 派生，保留原 alpha
// ============================================================================
static unsigned int mpMixU32(unsigned int a, unsigned int b, float t, int alpha) {
    // 线性插值 RGB，alpha 独立保留
    int ar = (int)((a      ) & 0xFF), ag = (int)((a >>  8) & 0xFF), ab = (int)((a >> 16) & 0xFF);
    int br = (int)((b      ) & 0xFF), bg = (int)((b >>  8) & 0xFF), bb = (int)((b >> 16) & 0xFF);
    int r = ar + (int)((br - ar) * t);
    int g = ag + (int)((bg - ag) * t);
    int bl = ab + (int)((bb - ab) * t);
    return ((unsigned int)alpha << 24) | ((unsigned int)bl << 16) | ((unsigned int)g << 8) | (unsigned int)r;
}
static unsigned int mpCol(int r, int g, int b, int a) {
    return ((unsigned int)a << 24) | ((unsigned int)b << 16) | ((unsigned int)g << 8) | (unsigned int)r;
}
// 用户主题基色（0-255）
static unsigned int mpThemeBg()  { return mpCol(g_config.themeBgR, g_config.themeBgG, g_config.themeBgB, 255); }
static unsigned int mpThemeText(){ return mpCol(g_config.themeTextR, g_config.themeTextG, g_config.themeTextB, 255); }
static unsigned int mpThemeAcc() { return mpCol(g_config.themeAccentR, g_config.themeAccentG, g_config.themeAccentB, 255); }
// 面板调用方 alpha（面板自身半透明语义）× 用户主题透明度（0-255）
static int mpScaleA(int a, int themeA) { return a * themeA / 255; }

// ---- 背景（背景系透明度） ----
unsigned int mpPanelBg(int a) {
    if (isDefaultThemeConfig()) return mpCol(10, 10, 15, a);
    return mpMixU32(mpThemeBg(), mpCol(255, 255, 255, 255), 0.04f, mpScaleA(a, g_config.themeBgA));
}
unsigned int mpPopupBg(int a) {
    if (isDefaultThemeConfig()) return mpCol(15, 15, 20, a);
    return mpMixU32(mpThemeBg(), mpCol(255, 255, 255, 255), 0.06f, mpScaleA(a, g_config.themeBgA));
}
unsigned int mpPopupBgSolid(int a) {
    if (isDefaultThemeConfig()) return mpCol(18, 18, 24, a);
    return mpMixU32(mpThemeBg(), mpCol(255, 255, 255, 255), 0.07f, mpScaleA(a, g_config.themeBgA));
}

// ---- 边框/分隔线（文字系透明度） ----
unsigned int mpBorder(int a) {
    if (isDefaultThemeConfig()) return mpCol(80, 80, 90, a);
    return mpMixU32(mpThemeBg(), mpThemeText(), 0.35f, mpScaleA(a, g_config.themeTextA));
}
unsigned int mpSeparator(int a) {
    if (isDefaultThemeConfig()) return mpCol(60, 60, 70, a);
    return mpMixU32(mpThemeBg(), mpThemeText(), 0.25f, mpScaleA(a, g_config.themeTextA));
}
unsigned int mpPopupBorder(int a) {
    if (isDefaultThemeConfig()) return mpCol(60, 60, 75, a);
    return mpMixU32(mpThemeBg(), mpThemeAcc(), 0.35f, mpScaleA(a, g_config.themeAccentA));
}

// ---- 文字（文字系透明度） ----
unsigned int mpText(int a) {
    if (isDefaultThemeConfig()) return mpCol(190, 190, 200, a);
    return mpMixU32(mpThemeBg(), mpThemeText(), 0.85f, mpScaleA(a, g_config.themeTextA));
}
unsigned int mpTextHi(int a) {
    if (isDefaultThemeConfig()) return mpCol(255, 255, 255, a);
    return mpCol(g_config.themeTextR, g_config.themeTextG, g_config.themeTextB, mpScaleA(a, g_config.themeTextA));
}
unsigned int mpTextDim(int a) {
    if (isDefaultThemeConfig()) return mpCol(160, 160, 170, a);
    return mpMixU32(mpThemeBg(), mpThemeText(), 0.70f, mpScaleA(a, g_config.themeTextA));
}
unsigned int mpTextDim2(int a) {
    if (isDefaultThemeConfig()) return mpCol(120, 120, 130, a);
    return mpMixU32(mpThemeBg(), mpThemeText(), 0.50f, mpScaleA(a, g_config.themeTextA));
}
unsigned int mpTitle(int a) {
    if (isDefaultThemeConfig()) return mpCol(180, 180, 195, a);
    return mpMixU32(mpThemeBg(), mpThemeText(), 0.85f, mpScaleA(a, g_config.themeTextA));
}

// ---- 图标与交互高亮（文字系透明度） ----
unsigned int mpIcon(int a) {
    if (isDefaultThemeConfig()) return mpCol(210, 210, 215, a);
    return mpMixU32(mpThemeBg(), mpThemeText(), 0.92f, mpScaleA(a, g_config.themeTextA));
}
unsigned int mpIconHi(int a) {
    if (isDefaultThemeConfig()) return mpCol(180, 180, 190, a);
    return mpMixU32(mpThemeBg(), mpThemeText(), 0.80f, mpScaleA(a, g_config.themeTextA));
}
unsigned int mpIconAux(int a) {  // 编辑器图标内辅助线(图层横线等)
    if (isDefaultThemeConfig()) return mpCol(168, 168, 168, a);
    return mpMixU32(mpThemeBg(), mpThemeText(), 0.62f, mpScaleA(a, g_config.themeTextA));
}
unsigned int mpIconAuxDim(int a) {  // 编辑器图标内暗辅助线(合并顶线)
    if (isDefaultThemeConfig()) return mpCol(100, 100, 110, a);
    return mpMixU32(mpThemeBg(), mpThemeText(), 0.40f, mpScaleA(a, g_config.themeTextA));
}
unsigned int mpHov(int a) {
    if (isDefaultThemeConfig()) return mpCol(255, 255, 255, a * 40 / 255);
    // 亮背景用暗高亮，暗背景用亮高亮（文字色即合适的"反色"基准）
    unsigned int hov = mpMixU32(mpThemeBg(), mpThemeText(), 0.16f, 255);
    int ar = (int)((hov) & 0xFF), ag = (int)((hov >> 8) & 0xFF), ab = (int)((hov >> 16) & 0xFF);
    return mpCol(ar, ag, ab, mpScaleA(a * 40 / 255, g_config.themeTextA));
}
unsigned int mpAct(int a) {
    if (isDefaultThemeConfig()) return mpCol(255, 255, 255, a * 70 / 255);
    unsigned int act = mpMixU32(mpThemeBg(), mpThemeText(), 0.28f, 255);
    int ar = (int)((act) & 0xFF), ag = (int)((act >> 8) & 0xFF), ab = (int)((act >> 16) & 0xFF);
    return mpCol(ar, ag, ab, mpScaleA(a * 70 / 255, g_config.themeTextA));
}

// ---- 选中项（强调系透明度） ----
unsigned int mpSelBg(int a) {
    if (isDefaultThemeConfig()) return mpCol(40, 60, 100, a);
    return mpMixU32(mpThemeBg(), mpThemeAcc(), 0.35f, mpScaleA(a, g_config.themeAccentA));
}
unsigned int mpSelFg(int a) {
    if (isDefaultThemeConfig()) return mpCol(80, 220, 80, a);
    return mpCol(g_config.themeAccentR, g_config.themeAccentG, g_config.themeAccentB, mpScaleA(a, g_config.themeAccentA));
}

// ---- 进度条/音量 ----
unsigned int mpTrack(int a) {
    if (isDefaultThemeConfig()) return mpCol(60, 60, 70, a);
    return mpMixU32(mpThemeBg(), mpThemeText(), 0.25f, mpScaleA(a, g_config.themeTextA));
}
unsigned int mpTrackFill(int a) {
    if (isDefaultThemeConfig()) return mpCol(180, 180, 190, a);
    return mpMixU32(mpThemeBg(), mpThemeAcc(), 0.75f, mpScaleA(a, g_config.themeAccentA));
}
unsigned int mpKnob(int a) {
    if (isDefaultThemeConfig()) return mpCol(230, 230, 235, a);
    return mpMixU32(mpThemeBg(), mpThemeText(), 0.94f, mpScaleA(a, g_config.themeTextA));
}

// ---- 均衡器滑块/按钮（强调系透明度） ----
unsigned int mpFrameBg(int a) {
    if (isDefaultThemeConfig()) return mpCol(35, 35, 45, a);
    return mpMixU32(mpThemeBg(), mpThemeAcc(), 0.12f, mpScaleA(a, g_config.themeAccentA));
}
unsigned int mpFrameBgHovered(int a) {
    if (isDefaultThemeConfig()) return mpCol(50, 50, 65, a);
    return mpMixU32(mpThemeBg(), mpThemeAcc(), 0.22f, mpScaleA(a, g_config.themeAccentA));
}
unsigned int mpFrameBgActive(int a) {
    if (isDefaultThemeConfig()) return mpCol(60, 60, 80, a);
    return mpMixU32(mpThemeBg(), mpThemeAcc(), 0.30f, mpScaleA(a, g_config.themeAccentA));
}
unsigned int mpBtn(int a) {
    if (isDefaultThemeConfig()) return mpCol(50, 50, 65, a);
    return mpMixU32(mpThemeBg(), mpThemeAcc(), 0.22f, mpScaleA(a, g_config.themeAccentA));
}
unsigned int mpBtnHovered(int a) {
    if (isDefaultThemeConfig()) return mpCol(70, 70, 90, a);
    return mpMixU32(mpThemeBg(), mpThemeAcc(), 0.38f, mpScaleA(a, g_config.themeAccentA));
}
unsigned int mpBtnActive(int a) {
    if (isDefaultThemeConfig()) return mpCol(90, 90, 110, a);
    return mpMixU32(mpThemeBg(), mpThemeAcc(), 0.50f, mpScaleA(a, g_config.themeAccentA));
}
unsigned int mpGrab(int a) {
    if (isDefaultThemeConfig()) return mpCol(100, 160, 220, a);
    return mpMixU32(mpThemeBg(), mpThemeAcc(), 0.80f, mpScaleA(a, g_config.themeAccentA));
}
unsigned int mpGrabActive(int a) {
    if (isDefaultThemeConfig()) return mpCol(130, 180, 240, a);
    return mpMixU32(mpThemeBg(), mpThemeAcc(), 0.90f, mpScaleA(a, g_config.themeAccentA));
}
unsigned int mpTextBtn(int a) {
    if (isDefaultThemeConfig()) return mpCol(200, 200, 210, a);
    return mpMixU32(mpThemeBg(), mpThemeText(), 0.90f, mpScaleA(a, g_config.themeTextA));
}

// ---- 功能语义色（蓝/绿信息色，随主题文字亮度自适应保证可见）----
static float mpLum(unsigned int c) {
    float r = (float)((c) & 0xFF) / 255.0f, g = (float)((c >> 8) & 0xFF) / 255.0f, b = (float)((c >> 16) & 0xFF) / 255.0f;
    return 0.299f * r + 0.587f * g + 0.114f * b;
}
static unsigned int mpLumAdapt(unsigned int c, int a) {
    // 与文字色亮度太接近时向文字反方向偏移，保证可辨识
    unsigned int tx = mpThemeText();
    if (std::abs(mpLum(c) - mpLum(tx)) > 0.18f) return ((unsigned int)mpScaleA(a, g_config.themeTextA) << 24) | (c & 0xFFFFFF);
    unsigned int adj = mpLum(tx) < 0.5f ? mpMixU32(c, mpCol(255, 255, 255, 255), 0.35f, 255)
                                        : mpMixU32(c, mpCol(0, 0, 0, 255), 0.40f, 255);
    return ((unsigned int)mpScaleA(a, g_config.themeTextA) << 24) | (adj & 0xFFFFFF);
}
unsigned int mpInfoBlue(int a) {
    if (isDefaultThemeConfig()) return mpCol(100, 200, 255, a);
    return mpLumAdapt(mpCol(90, 170, 255, 255), a);
}
unsigned int mpInfoGreen(int a) {
    if (isDefaultThemeConfig()) return mpCol(100, 220, 150, a);
    return mpLumAdapt(mpCol(90, 200, 140, 255), a);
}
unsigned int mpInfoRed(int a) {
    if (isDefaultThemeConfig()) return mpCol(255, 170, 160, a);
    return mpLumAdapt(mpCol(235, 120, 105, 255), a);
}
unsigned int mpEqPos(int a) {
    if (isDefaultThemeConfig()) return mpCol(100, 200, 120, a);
    return mpLumAdapt(mpCol(95, 195, 115, 255), a);
}
unsigned int mpEqPosHi(int a) {
    if (isDefaultThemeConfig()) return mpCol(130, 230, 150, a);
    return mpLumAdapt(mpCol(125, 225, 145, 255), a);
}
unsigned int mpEqNeg(int a) {
    if (isDefaultThemeConfig()) return mpCol(220, 160, 80, a);
    return mpLumAdapt(mpCol(230, 160, 70, 255), a);
}
unsigned int mpEqNegHi(int a) {
    if (isDefaultThemeConfig()) return mpCol(240, 180, 100, a);
    return mpLumAdapt(mpCol(245, 185, 95, 255), a);
}

// ============================================================================
// MVP 构建
// ============================================================================
void buildImageMVP_FBO(render::Mat4& mvp, float baseW, float baseH,
                       float scale, float rotDeg, float offX, float offY,
                       float fboW, float fboH, float shadowPx) {
    float dispW = baseW * scale;
    float dispH = baseH * scale;

    // 正交投影（基础2D渲染）
    render::Mat4 ortho;
    for (int i = 0; i < 16; ++i) ortho[i] = 0.0f;
    ortho[0] = 2.0f / fboW;
    ortho[5] = -2.0f / fboH;
    ortho[10] = 1.0f;
    ortho[12] = -1.0f;
    ortho[13] = 1.0f;
    ortho[15] = 1.0f;

    render::Mat4 T;
    render::mat4Identity(T);
    T[12] = fboW * 0.5f + offX;
    T[13] = fboH * 0.5f + offY;

    float rad = rotDeg * kPi / 180.0f;
    float rc = cosf(rad), rs = sinf(rad);
    render::Mat4 R;
    for (int i = 0; i < 16; ++i) R[i] = 0.0f;
    R[0] = rc;  R[1] = rs;
    R[4] = -rs; R[5] = rc;
    R[10] = 1.0f; R[15] = 1.0f;

    render::Mat4 S;
    for (int i = 0; i < 16; ++i) S[i] = 0.0f;
    S[0] = (dispW + shadowPx * 2.0f) * 0.5f;
    S[5] = (dispH + shadowPx * 2.0f) * 0.5f;
    S[10] = 1.0f; S[15] = 1.0f;

    render::Mat4 tmp, tmp2;
    render::mat4Mul(tmp, R, S);
    render::mat4Mul(tmp2, T, tmp);
    render::mat4Mul(mvp, ortho, tmp2);
}

// ============================================================================
// (#2746) .fcc图层调色参数看图侧GPU合成: 逐层原始像素 → GPU blur/调色/美颜 pass
// → alpha-over合成到outTex。与编辑模式同一shader链(纯GPU, 无CPU像素计算)
// outTex进程级复用(尺寸变化重建); 调用方按path+参数指纹缓存重算时机
// ============================================================================
// (#2921) 前向声明: 调色范围矢量隐式蒙版构建用到(定义在下方967)
static bool viewerVectorData(const fcp::FcpLayerRaw& l, editor::VectorCurveData& vd);

static bool fcpGpuCompositeLayers(const fcp::FcpLayerSet& ls, int rtW, int rtH,
                                  render::TexHandle& outTex) {
    auto* B = render::g_backend;
    if (!B || rtW <= 0 || rtH <= 0 || g_mesh == render::INVALID_MESH) return false;
    static render::TexHandle s_out = render::INVALID_TEX;
    static int s_outW = 0, s_outH = 0;
    static render::TexHandle s_tmpA = render::INVALID_TEX, s_tmpB = render::INVALID_TEX;
    // (#2749) base=图层原始像素(范围合成基线), blend=范围合成目的地(与A/B/base互不读写同纹理)
    static render::TexHandle s_tmpBase = render::INVALID_TEX, s_tmpBlend = render::INVALID_TEX;
    static int s_tmpW = 0, s_tmpH = 0;
    if (s_out == render::INVALID_TEX || s_outW != rtW || s_outH != rtH) {
        if (s_out != render::INVALID_TEX) B->destroyTexture(s_out);
        s_out = B->createStagingTexture(rtW, rtH);
        s_outW = rtW; s_outH = rtH;
        // (#2847) 调用方句柄与s_out同步: 重建即换新句柄(旧句柄已销毁)
        outTex = s_out;
    }
    if (s_out == render::INVALID_TEX) { outTex = render::INVALID_TEX; return false; }
    // (#15235风主令) 看图静态合成=「当前组」画面: 栈序首个帧组 + 首个页组视为
    // 可见后合成, 其他帧/页面一律不处理(不参与像素合成、不参与调色范围)。
    const fcp::FcpCurGroups curG = fcp::fcpStaticCurGroups(ls.layers);
    int maxW = 0, maxH = 0;
    for (const auto& l : ls.layers) {
        if (fcp::fcpStaticOtherGroup(l, curG)) continue;
        if (l.w > maxW) maxW = l.w; if (l.h > maxH) maxH = l.h;
    }
    if (maxW <= 0 || maxH <= 0) { outTex = s_out; return true; }
    if (s_tmpA == render::INVALID_TEX || s_tmpB == render::INVALID_TEX ||
        s_tmpBase == render::INVALID_TEX || s_tmpBlend == render::INVALID_TEX ||
        s_tmpW < maxW || s_tmpH < maxH) {
        if (s_tmpA != render::INVALID_TEX) B->destroyTexture(s_tmpA);
        if (s_tmpB != render::INVALID_TEX) B->destroyTexture(s_tmpB);
        if (s_tmpBase != render::INVALID_TEX) B->destroyTexture(s_tmpBase);
        if (s_tmpBlend != render::INVALID_TEX) B->destroyTexture(s_tmpBlend);
        s_tmpA = B->createStagingTexture(maxW, maxH);
        s_tmpB = B->createStagingTexture(maxW, maxH);
        s_tmpBase = B->createStagingTexture(maxW, maxH);
        s_tmpBlend = B->createStagingTexture(maxW, maxH);
        s_tmpW = maxW; s_tmpH = maxH;
        if (s_tmpA == render::INVALID_TEX || s_tmpB == render::INVALID_TEX ||
            s_tmpBase == render::INVALID_TEX || s_tmpBlend == render::INVALID_TEX) {
            outTex = render::INVALID_TEX;   // (#2847) 失败必须明确失效, 不得留陈旧内容
            return false;
        }
    }
    // 显示纹理可能被降采样(maxDim), 图层按画布→显示比例映射
    const float sx = ls.canvasW > 0 ? (float)rtW / (float)ls.canvasW : 1.f;
    const float sy = ls.canvasH > 0 ? (float)rtH / (float)ls.canvasH : sx;
    if (!B->beginPaintTarget(s_out)) return false;
    B->clearCurrentTarget(0.f, 0.f, 0.f, 0.f);
    B->setScissorRect(0, 0, 0, 0);
    B->setDeformBuffer(nullptr, 0);
    B->setBlendMode(0);   // Normal over(shader输出premul + ONE/INV_SRC_ALPHA)
    B->setNearestFilter(sx == 1.f && sy == 1.f);   // 1:1点对点; 降采样时线性
    // (#2749) 调色范围并集蒙版(画布空间): 被链接引用的缓存线框/蒙版层 → R8 RT
    // INVALID=不限制范围。一次构建供所有链接图层共用, 循环结束销毁。
    // (#2778/#2849) 统一算法: curve/curve-text层优先用fcc_curves锚点**纯GPU**
    // 光栅化(editor::rasterizeCurveAnchorsToRT, 与编辑模式rebuildCurveMasks-
    // FromAnchors同一实现, GPU纹理直用零CPU回读) — 持久化eraseMask位图仅
    // 无锚点/GPU未就绪时回退, 消除两模式形状差异(锚点=唯一权威)。
    render::TexHandle rangeMask = render::INVALID_TEX;
    {
        bool anyLinks = false;
        for (const auto& l : ls.layers)
            if (l.adj.any() && !l.maskLinks.empty() &&
                !fcp::fcpStaticOtherGroup(l, curG)) { anyLinks = true; break; }
        if (anyLinks) {
            std::vector<editor::MaskRefData> refs;
            for (const auto& ml : ls.layers) {
                if (ml.fccType != "mask" && ml.fccType != "curve" && ml.fccType != "curve-text") continue;
                if (fcp::fcpStaticOtherGroup(ml, curG)) continue;   // (#15235) 其他组范围源不参与
                // (#2750) 蒙版层=完整RGBA像素(直通alpha=强度); 线框层=锚点光栅化/eraseMask
                const bool isMaskL = (ml.fccType == "mask");
                if (ml.layerId == 0) continue;
                bool used = false;
                for (const auto& l : ls.layers) {
                    if (!l.adj.any() || l.maskLinks.empty()) continue;
                    if (fcp::fcpStaticOtherGroup(l, curG)) continue;  // (#15235) 非当前组图层不需要范围
                    if (std::find(l.maskLinks.begin(), l.maskLinks.end(), ml.layerId)
                        != l.maskLinks.end()) { used = true; break; }
                }
                if (!used) continue;
                editor::MaskRefData r;
                r.w = ml.w; r.h = ml.h; r.offX = ml.offX; r.offY = ml.offY;
                // 蒙版层不使用反相(与编辑器buildMaskUnionRT同口径)
                r.inverted = !isMaskL && ml.inverted;
                r.rgba = isMaskL ? &ml.rgba : nullptr;
                r.mask = isMaskL ? nullptr : &ml.eraseMask;
                // (#2921) 矢量图线框层: 隐式像素蒙版=完整矢量渲RGBA的alpha通道
                // (编辑模式rebuildCurveMasksFromAnchors同口径); 羽化=0(看图侧同
                // 旧rasterize口径)。失败/GPU未就绪回退持久化eraseMask位图
                // (=保存时矢量alpha落地副本, 语义一致)。
                if (!isMaskL && ml.vectorMode) {
                    editor::VectorCurveData vd;
                    if (viewerVectorData(ml, vd) &&
                        ml.w == ls.canvasW && ml.h == ls.canvasH) {
                        render::TexHandle vrt = B->createStagingTexture(ls.canvasW, ls.canvasH);
                        if (vrt != render::INVALID_TEX) {
                            if (editor::renderVectorCurvesToRT(ls.canvasW, ls.canvasH, vd, vrt)) {
                                render::TexHandle mrt = editor::vectorAlphaMaskRT(
                                        vrt, ls.canvasW, ls.canvasH, 0.f);
                                if (mrt != render::INVALID_TEX) {
                                    r.maskTex = (uint32_t)mrt;   // GPU直通
                                    r.maskTexOwned = true;
                                }
                            }
                            B->destroyTexture(vrt);
                        }
                    }
                } else if (!isMaskL && !ml.curves.empty()) {
                    // (#2778/#2849) 线框层: 锚点实时纯GPU光栅化(编辑模式同算法),
                    // R8 RT直入并集(零CPU位图/展开/上传)
                    std::vector<std::vector<std::pair<float,float>>> parsedAnchors;
                    std::vector<char> parsedRect, parsedInv, parsedOpen;
                    fcp::parseFccCurvesAttr(ml.curves, parsedAnchors, parsedRect, parsedInv,
                                            &parsedOpen);   // (#2820) 非闭合曲线不具限制范围
                    if (!parsedAnchors.empty()) {
                        std::vector<std::vector<ImVec2>> anchors;
                        anchors.reserve(parsedAnchors.size());
                        for (const auto& pa : parsedAnchors) {
                            std::vector<ImVec2> a;
                            a.reserve(pa.size());
                            for (const auto& pp : pa) a.push_back({pp.first, pp.second});
                            anchors.push_back(std::move(a));
                        }
                        bool anyCurve = false;
                        render::TexHandle rt = editor::rasterizeCurveAnchorsToRT(
                                anchors, parsedRect, parsedInv,
                                ls.canvasW, ls.canvasH, 0.f, &anyCurve,
                                &parsedOpen);   // (#2820/#13998) 排除非闭合曲线
                        if (rt != render::INVALID_TEX && anyCurve &&
                            ml.w == ls.canvasW && ml.h == ls.canvasH) {
                            r.maskTex = (uint32_t)rt;   // GPU直通(层w/h须=画布, 同旧尺寸校验口径)
                            r.maskTexOwned = true;
                        } else if (rt != render::INVALID_TEX) {
                            B->destroyTexture(rt);
                            if (anyCurve) r.mask = nullptr;   // 尺寸不匹配: 旧口径=该ref整体跳过
                            // anyCurve=false: 回退持久化位图(旧rasterize失败回退口径)
                        }
                        // rt=INVALID: GPU未就绪(已kick后台) — 回退持久化位图, 下次合成重试
                    }
                }
                // 数据有效性最终校验(与原口径一致; GPU直通ref放行)
                if (r.maskTex == 0) {
                    if (isMaskL ? (r.rgba == nullptr || ml.rgba.empty() ||
                                   (size_t)ml.w * ml.h * 4 != ml.rgba.size())
                                : (r.mask == nullptr || r.mask->empty()))
                        continue;
                }
                refs.push_back(r);
            }
            rangeMask = editor::buildMaskUnionRTFromData(ls.canvasW, ls.canvasH, refs);
        }
    }
    for (const auto& l : ls.layers) {   // bottom-up(同compositeFcp)
        // (#15159-3风主令) 动画标记关闭的帧组层: 不参与任何渲染(与compositeFcp同口径)
        if (!l.isAnimationFrame && l.animFrameIdx >= 0) continue;
        // (#15235风主令) 非当前帧组/页组 = 整组不处理(当前组视为可见)
        if (fcp::fcpStaticOtherGroup(l, curG)) continue;
        if (!l.visible || l.opacity <= 0.f || l.w <= 0 || l.h <= 0) continue;
        if (l.fccType == "mask") continue;
        // (#2847风主令) 线框层不参与合成像素: 矢量内容改由与图片编辑完全同构的
        // 显示RT在图片绘制后叠加(共用 vectorDisplaySuperSample +
        // ensureVectorDisplayRTShared + premul域直绘), 合成/调色链尺寸恒定 →
        // 缩放期零重建零CPU上传(#2846整链超采样=每手势多次数十MB纹理churn根修);
        // 非矢量线框层仅作调色范围限制(rangeMask)
        if (l.fccType == "curve" || l.fccType == "curve-text") continue;
        if (l.rgba.size() < (size_t)l.w * l.h * 4) continue;
        const auto& a = l.adj;
        B->updateTextureSubData(s_tmpBase, l.rgba.data(), 0, 0, l.w, l.h);
        render::TexHandle src = s_tmpBase;
        bool hasMask = !l.maskLinks.empty() && rangeMask != render::INVALID_TEX;
        if (a.any()) {
            // 效果链顺序=编辑器editorPreRenderAdjust: blur → 调色 → 磨皮 → 美颜
            if (a.br > 0.5f) {
                B->applyBlurPass(src, s_tmpA, l.w, l.h, a.br, 0);
                B->applyBlurPass(s_tmpA, s_tmpB, l.w, l.h, a.br, 1);
                src = s_tmpB;
            }
            bool hasBeauty = a.ys > 0.001f || a.yw > 0.001f ||
                             a.yr > 0.001f || a.ye > 0.001f;
            render::Backend::AdjustParams ap = {};
            ap.hdrExposure = a.he; ap.hdrHighlight = a.hh; ap.hdrShadow = a.hs;
            ap.bcBrightness = a.bb; ap.bcContrast = a.bc;
            ap.hslHue = a.sh; ap.hslSaturation = a.ss; ap.hslLightness = a.sl;
            ap.levelsBlack = a.lb; ap.levelsWhite = a.lw; ap.levelsGamma = a.lg;
            ap.cbTemp = a.ct; ap.cbTint = a.ci;
            ap.sharpenAmount = a.sa; ap.noiseAmount = a.na;
            ap.vignetteAmount = a.va; ap.vignetteSize = a.vs;
            ap.filmAmount = a.fa; ap.vintageAmount = a.vk; ap.scratchSeed = a.sd;
            ap.imgW = (float)l.w; ap.imgH = (float)l.h;
            // 管线只用 A/B ping-pong; s_tmpBase 保持基线, s_tmpBlend 专供范围合成
            render::TexHandle adjustDst = (src == s_tmpA) ? s_tmpB : s_tmpA;
            B->applyAdjustments(src, adjustDst, l.w, l.h, ap);
            src = adjustDst;
            if (hasBeauty) {
                if (a.ys > 0.001f) {
                    render::TexHandle sd = (src == s_tmpA) ? s_tmpB : s_tmpA;
                    B->applyBeautySmooth(src, sd, l.w, l.h, a.ys);
                    src = sd;
                }
                render::Backend::BeautyParams bp = {};
                bp.smooth = a.ys; bp.whiten = a.yw; bp.redden = a.yr;
                bp.sharpen = a.yp; bp.eyeBrighten = a.ye;
                bp.imgW = (float)l.w; bp.imgH = (float)l.h;
                render::TexHandle bdst = (src == s_tmpA) ? s_tmpB : s_tmpA;
                B->applyBeautyAdjust(src, bdst, l.w, l.h, bp);
                src = bdst;
            }
            // (#2749) 范围链接: 调色结果只作用于线框/蒙版并集内, 范围外保持基线像素
            if (hasMask) {
                render::Mat4 mvp;
                editor::buildLayerCanvasClipMVPFromRect(mvp, l.w, l.h, l.offX, l.offY,
                                                        ls.canvasW, ls.canvasH);
                if (!B->adjustMaskBlendPass(s_tmpBlend, s_tmpBase, src, rangeMask, &mvp)) {
                    dbgPrint("[renderer#2749] 调色范围合成PS未就绪: 本帧放弃(下帧重试)\n");
                    B->endPaintTarget();
                    outTex = render::INVALID_TEX;   // (#2847) 句柄已换代, 明确失效
                    return false;
                }
                src = s_tmpBlend;
            }
        }
        float lw = (float)l.w * sx, lh = (float)l.h * sy;
        render::Mat4 mvp;
        buildImageMVP_FBO(mvp, lw, lh, 1.0f, 0.0f,
                          (float)l.offX * sx + lw * 0.5f - rtW * 0.5f,
                          (float)l.offY * sy + lh * 0.5f - rtH * 0.5f,
                          (float)rtW, (float)rtH, 0.0f);
        B->renderMesh(g_mesh, src, mvp, l.opacity, 0, 0, 0);
    }
    B->setNearestFilter(false);
    B->endPaintTarget();
    if (rangeMask != render::INVALID_TEX) B->destroyTexture(rangeMask);   // (#2749)
    outTex = s_out;
    return true;
}

// ============================================================================
// (#2847风主令) 看图矢量线框层叠加 — 与图片编辑显示路径完全同构:
// 同一 vectorDisplaySuperSample 口径(画布×ss) + 同一 ensureVectorDisplayRTShared
// 缓存 + 同一 buildCanvasLayerShowMVP 数学 + 同一 premul域插值直绘。
// 纯GPU光栅化, 无CPU像素中转; 合成/调色链尺寸与缩放无关(不再整链超采样)。
// ============================================================================

// ============================================================================
// (#3042 S3) 看图侧 SVG SMIL/CSS 动画 — 按文档时间 svganim::docTime() 驱动。
// (#3092风主令) 解析缓存多槽化: 键=curves 串内容哈希(LRU 4), 存基础数据
// (播放期静态: 锚点+基础样式)+全轨道表+轨道映射+静态内容签名 —
// 旧单槽缓存在多层矢量文档下逐层互斥失效=每层每帧全量字符串解析(卡顿源);
// 现每帧只在统一渲染器 editor::svgAnimVectorDisplayFrame 内做轨道求值
// (GPU物化: 持久RT+静态几何+仿射/渐变uniform, 看图/编辑完全共用)。
// 槽内 perCurve 指针指入槽自身 tracks —— std::vector 移动保持内部 buffer
// 地址, 槽搬运后指针仍有效(旧数据销毁=整个槽被淘汰, 不再被引用)。
// ============================================================================
struct ViewerVecCacheEntry {
    uint64_t key = 0;                                    // curves 串内容哈希
    editor::VectorCurveData vd;                          // 基础数据(解析一次)
    std::vector<svganim::Track> tracks;                  // T token 全轨道表
    std::vector<std::vector<const svganim::Track*>> perCurve;   // 指入 tracks
    std::vector<svganim::Base> base;                     // 逐曲线 op 系基值
    bool anyAnim = false;
    double animDur = 0.0;                                // (#3282) SMIL/CSS 一轮时长(轨道最大结束时刻)
    uint64_t staticSig = 0;                              // 静态内容签名(共享缓存键)
    uint64_t use = 0;
    // (#3363) 内嵌JS驱动 — QuickJS插件可选/异步加载: hasJs=J token含脚本
    // (含插件缺席时也置位驱动时钟, tick空转安全); jsCtx=插件上下文键(空=未建,
    // 插件缺席/无脚本); idToCurve=元素id→曲线索引(vd序, 快照srcXml口径);
    // jsSynth=setAttribute 合成的离散轨道 — list节点地址稳定, push_back 不使
    // perCurve 内指针悬垂(tracks vector无此保证); jsGen=合成轨变更代(每次
    // 触碰递增, 渲染槽 gen 对齐判定 — 槽深拷贝隔离, 值变更须经 live-sync 回流)。
    bool hasJs = false;
    std::string jsCtx;
    std::unordered_map<std::string, std::vector<int>> idToCurve;
    // (#3363) 组id→后代叶曲线并集(e快照"p"链上溯): JS组级setAttribute(组transform/
    // opacity等)展开到组内全部后代叶(浏览器语义: 组属性影响子孙显示)
    std::unordered_map<std::string, std::vector<int>> groupDesc;
    // (#3426) id→"e"快照数组序(文档序): dyn挂载父相对rider前后判定(分层back/front)
    std::unordered_map<std::string, int> eIndexOf;
    // (#3363 stop-color/baseFrequency) defs引用映射: 渐变stop id→(渐变id, offset)
    // feTurbulence id→filter id; 渐变/filter id→引用曲线集(曲线srcXml fill/filter=
    // "url(#id)"提取) — JS驱动渐变stop色与毛绒噪声频率的目标解析。
    std::unordered_map<std::string, std::pair<std::string, float>> stopToGrad;
    std::unordered_map<std::string, std::string> turbToFilter;
    // (#3390) feDisplacementMap id→filter id — JS setAttribute('scale')目标解析
    // (毛绒抖动幅度轨, 仿turbToFilter)。
    std::unordered_map<std::string, std::string> dispToFilter;
    std::unordered_map<std::string, std::vector<int>> defToCurves;
    std::list<svganim::Track> jsSynth;
    uint64_t jsGen = 0;
    // (#3363交互) 元素命中表(绘制序, topmost=末位): id+归一化bbox(画布域,
    // 基础锚点静态包络, 含解码烘焙的静态transform)。事件时叠加 jsSynth 实时
    // transform(与渲染同矩阵语义) = 命中所见即所得。
    struct JsHit { std::string id; float x0 = 0, y0 = 0, x1 = 0, y1 = 0; int depth = 0; };
    std::vector<JsHit> jsHits;
    // (#3380) SVG文字图层 — 'X' token烘焙承载(复用fccedit::bakeTextItems现有文字机制,
    // 非glyph曲化): textItems=文字项(JS textContent更新源+重烘焙输入); textIdToIdx=元素id→
    // 索引(JS变更定位); textRgba=烘焙像素(canvasW*H*4 straight alpha); textTex=上屏纹理载体
    // (槽淘汰销毁); textDirty=textContent变更标记(下帧重烘焙)。文字经drawVectorLayerQuad叠加
    // 在矢量曲线之上(sr2.svg文字须在背景rect之上, 合成底图会被curve覆盖)。
    std::vector<fccedit::TextItem> textItems;
    std::unordered_map<std::string, int> textIdToIdx;
    std::vector<uint8_t> textRgba;
    int textCanvasW = 0, textCanvasH = 0;
    render::TexHandle textTex = render::INVALID_TEX;
    bool textDirty = false;
    float textBakeScale = 0.f;   // (#16366) 当前文字烘焙尺度(0=未按显示分辨率烘焙; overlay按此重光栅化)
    // (#3390动态渲染) JS createElementNS 动态元素 — 仿 textRgba overlay 模式:
    // jsElemsJson=e快照原文(静态attrs/渐变defs引用); jsElemAttrs/jsElemTag/jsElemParent=
    // 解析后的静态元素表(id→attrs/tag/父id, 慎勿与插件侧混淆); dynElems=动态元素状态
    // (tag/parent/attrs 全字符串直存 — 宿主物化渲染输入, 无白名单); dynOrder=创建序(z序);
    // jsGradDefs=渐变defs原文数组(J token "g", mini-SVG嵌入); jsDynTex=动态overlay
    // RT(#3406 GPU矢量管线dyn槽产物, 槽表所有权—此处仅弱引用, 淘汰由槽LRU管理);
    // jsDynDirty=重建dyn层标记。
    struct DynElem { std::string tag, parent;
                     std::map<std::string, std::string> attrs; };
    std::string jsElemsJson;
    std::unordered_map<std::string, std::map<std::string, std::string>> jsElemAttrs;
    std::unordered_map<std::string, std::string> jsElemTag;
    std::unordered_map<std::string, std::string> jsElemParent;
    std::vector<std::string> jsGradDefs;
    std::map<std::string, DynElem> dynElems;
    std::vector<std::string> dynOrder;
    std::map<std::string, std::pair<double, double>> jsCirclePos;   // (#3390) 圆当前位(cx,cy) — translate-delta合成用
    // (#3390) 静态元素transform锚点空间缓存: P=祖先静态链复合, Oinv=自身静态
    // transform逆。曲线锚点已烘焙 P∘O_static; JS setAttribute('transform')为
    // DOM整体替换语义(脚本写完整绝对变换) → 有效矩阵 M=P∘O_live∘O_static⁻¹∘P⁻¹
    // (仅替换自身静态, 祖先静态保留)。惰性计算一次。
    std::unordered_map<std::string, std::array<float, 6>> jsXfP, jsXfOinv;
    // (#3426) 静态祖先组opacity当前值(JS setAttribute更新): dyn物化时祖先链乘算
    // (nanosvg不继承组opacity→逐元素烘焙全链积; 星空#stars昼夜显隐根因)。
    std::unordered_map<std::string, float> jsDynParentOp;
    bool jsWarmed = false;   // (#3430) 首帧JS预热标记: JS驱动云opacity经异步worker+rAF时序前2帧jsDynParentOp空→云全白过亮闪烁, 首调用阻塞预热至基线就绪
    int jsDynW = 0, jsDynH = 0;
    render::TexHandle jsDynTex = render::INVALID_TEX;
    // (#3426) dyn分层shapes: back(挂载<rider,星空/虚线/树)置texB下; front(天气+UI控件)置texB上。
    render::TexHandle jsDynBackTex = render::INVALID_TEX;
    render::TexHandle jsDynFrontTex = render::INVALID_TEX;
    bool jsDynDirty = false;
    uint64_t dynRegionKey = 0;   // (#3430) dyn纹理构建时区域键: reg变→强制重建保纹理与绘制区域同步(防缩放期陈旧纹理错位闪烁)
    // (#3380) 动态文字分离overlay: dynElems text元素按显示分辨率独立烘焙(jsDynTex shapes
    // 保持1x每帧 — 动画场景每帧置脏, 整overlay高分辨率每帧重光栅=性能反模式)。
    // jsDynTextDirty=文字内容/结构变更标记(overlay静定帧重烘焙); jsDynTextBakeScale=当前烘焙尺度。
    std::vector<uint8_t> jsDynTextRgba;
    int jsDynTextCanvasW = 0, jsDynTextCanvasH = 0;
    render::TexHandle jsDynTextTex = render::INVALID_TEX;
    bool jsDynTextDirty = false;
    float jsDynTextBakeScale = 0.f;
    // (#3406) dyn文字烘焙目标=bbox子区域(非全画布): JS标签每帧位置动画时
    // 全画布33MB重光栅+上传=4K全屏31ms驱动stall(DEFAULT纹理UpdateSubresource
    // 等GPU释放)。bbox烘焙缩量+DYNAMIC Map路径(视频流同款)→每帧重烘~1ms级。
    // bbox宽高128px量化: 纯平移时尺寸稳定(纹理尺寸匹配免重建churn)。
    float jsDynTextBBoxX = 0.f, jsDynTextBBoxY = 0.f;
    float jsDynTextBBoxW = 0.f, jsDynTextBBoxH = 0.f;
};
// (#3385) 容器必须是deque(分段存储): push_back永不迁移既有ve元素 —
// ve->perCurve 指针与 ve->tracks 缓冲恒一致。禁止改回 std::vector:
// ViewerVecCacheEntry 含 std::list 成员(jsSynth, MSVC move-ctor非noexcept)
// → 隐式move非noexcept → vector扩容/erase迁移退化copy → tracks换缓冲而
// perCurve保留旧指针 = 悬垂(同 AnimVecSlot #3385 根因)。LRU淘汰用
// swap-and-pop(move-assign纯指针转移, 缓冲地址不变)。
static std::deque<ViewerVecCacheEntry> s_vsaSlots;      // LRU 4
static uint64_t s_vsaSlots_clock = 0;
// (#3363) 合成轨变更代时钟(全局单调): 任意 JS 层任一变更递增 → 渲染槽
// ownedSynth 与宿主 jsSynth 对齐的失效判定(值非时间函数, 不能靠 t 驱动)。
static uint64_t s_jsGenClock = 0;

static uint64_t svgHashStr(const std::string& s) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < s.size(); i++) { h ^= (uint64_t)(unsigned char)s[i]; h *= 1099511628211ull; }
    return h ? h : 1ull;
}
// srcXml 原生 opacity 系基础值(未设=1; 显示侧除权还原用)
static float svgBaseOp(const std::string& xml, const char* key) {
    std::string v;
    if (!xml.empty() && svganim::extractAttr(xml, key, v))
        return std::clamp((float)atof(v.c_str()), 0.f, 1.f);
    return 1.f;
}

// (#3380) 'X' token提取(SVG文字载荷) — 与svganim::extractJsToken同口径(前缀字符+无逗号+
// 百分号解码), 内联于此避免改svg_anim(#3363活跃区)。
static std::string svgExtractTextTokenInline(const std::string& curvesStr) {
    auto hexVal = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        return -1;
    };
    size_t p = 0;
    while (p < curvesStr.size()) {
        auto semi = curvesStr.find(';', p);
        std::string tok = (semi == std::string::npos) ? curvesStr.substr(p)
                                                      : curvesStr.substr(p, semi - p);
        if (!tok.empty() && tok[0] == 'X' && tok.find(',') == std::string::npos) {
            std::string s;
            for (size_t i = 1; i < tok.size(); i++) {
                if (tok[i] == '%' && i + 2 < tok.size()) {
                    int hi = hexVal(tok[i+1]), lo = hexVal(tok[i+2]);
                    if (hi >= 0 && lo >= 0) { s += (char)(hi * 16 + lo); i += 2; continue; }
                }
                s += tok[i];
            }
            return s;
        }
        if (semi == std::string::npos) break;
        p = semi + 1;
    }
    return std::string();
}

// (#3380) straight alpha → premultiplied(drawVectorLayerQuad premulSample=2采样域要求;
// bakeTextItems输出straight alpha, 矢量RT显示按premul直出采样, 不预乘AA边显亮晕)。
static void svgPremulRgba(std::vector<uint8_t>& rgba) {
    for (size_t i = 0; i + 3 < rgba.size(); i += 4) {
        unsigned a = rgba[i+3];
        rgba[i]   = (uint8_t)(rgba[i]   * a / 255);
        rgba[i+1] = (uint8_t)(rgba[i+1] * a / 255);
        rgba[i+2] = (uint8_t)(rgba[i+2] * a / 255);
    }
}

// (#16366) 文字按指定尺度重烘焙: TextItem副本缩放ts(绝对像素字段fontSizePx/letterSpacingPx/
// shadowDistPx/outlineWidthPx; x/y/w/h归一化自动随画布尺寸缩放), 烘焙到cw×ch缓冲→premul→
// 重建纹理。ve.textItems保持未缩放(JS textContent更新源+重烘焙输入)。
static void svgBakeTextAtScale(ViewerVecCacheEntry& ve, float ts, int cw, int ch) {
    if (ve.textItems.empty() || cw <= 0 || ch <= 0 || !render::g_backend) return;
    std::vector<fccedit::TextItem> scaled = ve.textItems;
    for (auto& ti : scaled) {
        ti.fontSizePx *= ts; ti.letterSpacingPx *= ts;
        ti.shadowDistPx *= ts; ti.outlineWidthPx *= ts;
        // (#16366居中根修) SVG看图文字锚点定位无框(it.w应=0): 初始烘焙bakeTextItems→fitTextItemBox
        // 会把it.w改成拟合框宽(非零, editor_text.cpp:1121)。重烘焙若沿用污染it.w→layoutTextItem
        // boxW=it.w·cw>0走框居中分支(居中到拟合框中心=锚点右侧boxW/2处)而非锚点居中→文字右偏
        // (sr2/test实测dx+73)。重置it.w/h=0恢复锚点语义(boxW=0→alignX锚点分支middle/end正确)。
        ti.w = 0.f; ti.h = 0.f;
    }
    ve.textRgba.assign((size_t)cw * (size_t)ch * 4, 0);
    fccedit::bakeTextItems(scaled, ve.textRgba.data(), cw, ch, nullptr);
    svgPremulRgba(ve.textRgba);   // straight→premul(premulSample=2采样域)
    if (ve.textTex != render::INVALID_TEX)   // 重建纹理(updateTextureSubData对createTexture纹理不可靠→显示陈旧)
        render::g_backend->destroyTexture(ve.textTex);
    ve.textTex = render::g_backend->createTexture(ve.textRgba.data(), cw, ch);
    ve.textCanvasW = cw; ve.textCanvasH = ch; ve.textBakeScale = ts;
}

// (#3380预防·方案1) 中心化重烘焙触发 — 显示分辨率重烘焙策略统一于此, 一处可审计:
// zoomSettled门(动画期不重烘焙避免卡顿) + 5%阈值(尺度变化>5%重烘焙, 风主#16386)
// + clampFullCanvasScale内存护栏(ts>1: ≤8x/16.7M像素/每边16384)。dirty强制按当前显示
// 尺度重烘焙(内容/结构变更, 缩放阈值未达)。返回目标烘焙尺度ts(>0=需重烘焙); 返0=不重烘焙。
// 契约: 任何新文字/内容渲染路径必须调本函数取得重烘焙决策 — 防漏接缩放重烘焙
// (#3380根因: #3390动态渲染复用烘焙→纹理模式却漏接此策略, 文字恒1x缩放永不重烘焙)。
static float viewerTextRebakeScale(float showScale, float curBakeScale, bool zoomSettled,
                                   bool dirty, int canvasW, int canvasH) {
    if (!zoomSettled) return 0.f;
    float ts = showScale;
    if (ts > 1.f) ts = editor::clampFullCanvasScale(ts, canvasW, canvasH);
    const bool scaleChanged = (curBakeScale <= 0.f || std::abs(ts - curBakeScale) > 0.05f * curBakeScale);
    return (scaleChanged || dirty) ? ts : 0.f;
}

// ============================================================================
// (#3390动态渲染) JS createElementNS 动态元素 overlay — 仿 textRgba 模式:
// 每帧(脏时)把动态元素树物化为 mini-SVG(渐变defs原文嵌入) → nanosvg光栅
// (与导入同源渲染器, 渐变/transform/不透明度语义一致) + 动态text元素走
// bakeTextItems(同X token口径: y=基线-0.8em, 锚点对齐) → premul → 纹理。
// 上屏由看图层循环在矢量层之上、静态文字之下叠加(同drawVectorLayerQuad)。
// ============================================================================
static void svgJsXmlEsc(std::string& o, const std::string& s) {
    for (char c : s) {
        switch (c) {
        case '&': o += "&amp;"; break;
        case '<': o += "&lt;"; break;
        case '>': o += "&gt;"; break;
        case '"': o += "&quot;"; break;
        default: o += c;
        }
    }
}
// fill 色值解析(#rgb/#rrggbb/常见命名色) → RGBA(255)。未识别=白(同SVG默认可见)。
static void svgJsParseColor(const std::string& s, uint8_t out[4]) {
    out[0] = out[1] = out[2] = 255; out[3] = 255;
    auto hexv = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    if (!s.empty() && s[0] == '#' && s.size() == 7) {
        int r = hexv(s[1]), g = hexv(s[3]), b = hexv(s[5]);
        if (r >= 0 && g >= 0 && b >= 0 &&
            hexv(s[2]) >= 0 && hexv(s[4]) >= 0 && hexv(s[6]) >= 0) {
            out[0] = (uint8_t)(r * 16 + hexv(s[2]));
            out[1] = (uint8_t)(g * 16 + hexv(s[4]));
            out[2] = (uint8_t)(b * 16 + hexv(s[6]));
        }
    } else if (!s.empty() && s[0] == '#' && s.size() == 4) {
        int r = hexv(s[1]), g = hexv(s[2]), b = hexv(s[3]);
        if (r >= 0 && g >= 0 && b >= 0) {
            out[0] = (uint8_t)(r * 17); out[1] = (uint8_t)(g * 17); out[2] = (uint8_t)(b * 17);
        }
    } else if (s == "white") {
        out[0] = out[1] = out[2] = 255;
    } else if (s == "black") {
        out[0] = out[1] = out[2] = 0;
    } else if (s == "red") {
        out[0] = 255; out[1] = out[2] = 0;
    }
}
// 动态overlay重光栅(脏时由svgJsDrive调用; 每帧全量物化 — 动画场景属性帧帧变)
// (#3406) mini-SVG(nsvgParse产物)→VectorCurveData+几何签名 — dyn层GPU化输入。
// anchors=固定密度展平折线(svgFlattenFixedSegs, 与主SVG导入同口径); 样式=
// NSVGpaint→VectorStyle(svgExtractVectors同源语义: 纯色=gc1gc2退化双端,
// 渐变=inv变换端点/≤16直取>16等距取stop/焦点偏移旁路)。组划分=转换侧sibling
// 决策: 相邻shape样式等价(原生域: paint类型+色/渐变id+stroke全参)且bbox不相
// 交→并入同组(fill的winding语义跨不相交形状拼接等价; 相邻序=合成序保持)。
// 几何签名=结构域(pts/closed/stroke几何参/可见性/组划分), 不含paint色值 —
// JS改渐变stop等纯样式帧签名不变→槽内组零重建+组级cov缓存命中仅shade重跑。
static void svgJsDynToCurveData(NSVGimage* img, int W, int H,
                                editor::VectorCurveData& vd, uint64_t& sigOut) {
    vd = editor::VectorCurveData{};
    uint64_t h = 1469598103934665603ull;   // FNV-1a
    auto hb = [&](const void* p, size_t n) {
        const uint8_t* b = (const uint8_t*)p;
        for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ull; }
    };
    // 组链状态(伪sibling决策): 组样式签名(shape原生域)+累计bbox(画布px)
    struct GrpKey {
        int fType = 0; unsigned fCol = 0; const char* fGrad = nullptr;
        int sType = 0; unsigned sCol = 0; const char* sGrad = nullptr;
        float sW = 0; int cap = 0, join = 0; float miter = 0;
        int dashN = 0; float dashOff = 0; float dash[8] = {};
        int fillRule = 0, paintOrder = 0; bool valid = false;
    } gk;
    float gb[4] = {1e30f, 1e30f, -1e30f, -1e30f};
    auto keyEq = [&gk](const NSVGshape* sh) {
        if (!gk.valid || gk.fType != sh->fill.type || gk.sType != sh->stroke.type)
            return false;
        if (gk.fType == NSVG_PAINT_COLOR && gk.fCol != sh->fill.color) return false;
        if (gk.fType >= NSVG_PAINT_LINEAR_GRADIENT &&
            strcmp(gk.fGrad, sh->fillGradient) != 0) return false;
        if (gk.sType == NSVG_PAINT_COLOR && gk.sCol != sh->stroke.color) return false;
        if (gk.sType >= NSVG_PAINT_LINEAR_GRADIENT &&
            strcmp(gk.sGrad, sh->strokeGradient) != 0) return false;
        if (gk.sW != sh->strokeWidth || gk.cap != sh->strokeLineCap ||
            gk.join != sh->strokeLineJoin || gk.miter != sh->miterLimit) return false;
        if (gk.dashN != sh->strokeDashCount || gk.dashOff != sh->strokeDashOffset)
            return false;
        if (gk.dashN > 0 &&
            memcmp(gk.dash, sh->strokeDashArray, sizeof(float) * gk.dashN) != 0)
            return false;
        return gk.fillRule == sh->fillRule && gk.paintOrder == sh->paintOrder;
    };
    for (NSVGshape* sh = img->shapes; sh; sh = sh->next) {
        const bool vis = (sh->flags & NSVG_FLAGS_VISIBLE) != 0;
        // ── 几何签名(结构域, 不含paint色值) ──
        hb(&vis, 1); hb(&sh->fillRule, 4); hb(&sh->paintOrder, 4);
        hb(&sh->strokeWidth, 4); hb(&sh->strokeLineCap, 4); hb(&sh->strokeLineJoin, 4);
        hb(&sh->miterLimit, 4); hb(&sh->strokeDashCount, 4); hb(&sh->strokeDashOffset, 4);
        if (sh->strokeDashCount > 0)
            hb(sh->strokeDashArray, sizeof(float) * std::min((int)sh->strokeDashCount, 8));
        for (NSVGpath* p = sh->paths; p; p = p->next) {
            hb(p->pts, sizeof(float) * (size_t)std::max(0, p->npts) * 2);
            hb(&p->closed, sizeof(p->closed));
        }
        if (!vis) continue;
        // ── 组链决策: 样式等价+bbox不相交→并入(伪sibling=1), 否则新组 ──
        bool join = keyEq(sh) &&
                    !(sh->bounds[2] < gb[0] || sh->bounds[0] > gb[2] ||
                      sh->bounds[3] < gb[1] || sh->bounds[1] > gb[3]);
        if (!join) {
            gk = GrpKey{}; gk.valid = true;
            gk.fType = sh->fill.type; gk.fCol = sh->fill.color;
            gk.fGrad = sh->fillGradient;
            gk.sType = sh->stroke.type; gk.sCol = sh->stroke.color;
            gk.sGrad = sh->strokeGradient;
            gk.sW = sh->strokeWidth; gk.cap = sh->strokeLineCap;
            gk.join = sh->strokeLineJoin; gk.miter = sh->miterLimit;
            gk.dashN = std::min((int)sh->strokeDashCount, 8);
            gk.dashOff = sh->strokeDashOffset;
            if (gk.dashN > 0) memcpy(gk.dash, sh->strokeDashArray, sizeof(float) * gk.dashN);
            gk.fillRule = sh->fillRule; gk.paintOrder = sh->paintOrder;
            gb[0] = sh->bounds[0]; gb[1] = sh->bounds[1];
            gb[2] = sh->bounds[2]; gb[3] = sh->bounds[3];
        } else {
            gb[0] = std::min(gb[0], sh->bounds[0]); gb[1] = std::min(gb[1], sh->bounds[1]);
            gb[2] = std::max(gb[2], sh->bounds[2]); gb[3] = std::max(gb[3], sh->bounds[3]);
        }
        // ── 样式(NSVGpaint→VectorStyle, 每子路径独立持有shape级副本) ──
        editor::Layer::VectorStyle st = {};
        st.svg = 1;
        st.fillRule = sh->fillRule; st.cap = sh->strokeLineCap;
        st.join = sh->strokeLineJoin; st.miter = sh->miterLimit;
        st.paintOrder = sh->paintOrder;
        // (#3406) opacity哨兵: buildSlot的入边资格查alpha端(gc[3]>0/st.opacity>0.01),
        // JS动画渐隐帧(alpha=0)会使edges被丢弃; 纯样式帧(alpha不进几何签名)组不重建
        // →元素永久丢失(天气/控件闪烁消失根因)。钳到≥1/255(视觉<0.4%不透明),
        // 真alpha归零语义交给shade的stopCol/opacity真值。
        const uint8_t kAlphaSentinel = 1;
        if (sh->fill.type == NSVG_PAINT_COLOR) {
            st.gradFill = 1;
            svgUnpackColor(sh->fill.color, sh->opacity, st.gc1);
            memcpy(st.gc2, st.gc1, 4);
            st.gc1[3] = std::max(st.gc1[3], kAlphaSentinel);
            st.gc2[3] = std::max(st.gc2[3], kAlphaSentinel);
        } else if (sh->fill.type == NSVG_PAINT_LINEAR_GRADIENT ||
                   sh->fill.type == NSVG_PAINT_RADIAL_GRADIENT) {
            NSVGgradient* g = sh->fill.gradient;
            if (g && g->nstops >= 1) {   // 空渐变=无填充语义
                st.gradFill = 1;
            // 2x3仿射逆/点变换(nanosvg内部函数static不可跨TU, 同数学自实现):
            // p'=[a c e; b d f]·p; inv=[d,-b,-c,a,(cf-de),(be-af)]/det
            const float* xf = g->xform;
            float det = xf[0] * xf[3] - xf[2] * xf[1];
            if (std::abs(det) < 1e-12f) det = 1e-12f;
            const float idet = 1.f / det;
            float inv[6] = {xf[3] * idet, -xf[1] * idet, -xf[2] * idet,
                            xf[0] * idet, (xf[2] * xf[5] - xf[3] * xf[4]) * idet,
                            (xf[1] * xf[4] - xf[0] * xf[5]) * idet};
            auto xfPt = [&](float x, float y, float& ox, float& oy) {
                ox = x * inv[0] + y * inv[2] + inv[4];
                oy = x * inv[1] + y * inv[3] + inv[5];
            };
            float ex0, ey0, ex1, ey1;
            if (sh->fill.type == NSVG_PAINT_RADIAL_GRADIENT) {
                st.gradMode = 1;
                xfPt(0.f, 0.f, ex0, ey0);   // 圆心
                xfPt(1.f, 0.f, ex1, ey1);   // 半径端点
                // 焦点旁路(同svgExtractVectors口径): grad->fx/fy=规范参数域偏移
                // (fx-cx)/r(#3904), ≠0 才启用, xfPt 还原绝对px
                float fox = g->fx, foy = g->fy;
                if (std::abs(fox) > 1e-4f || std::abs(foy) > 1e-4f) {
                    float ffx, ffy;
                    xfPt(fox, foy, ffx, ffy);
                    st.fx = ffx / W; st.fy = ffy / H;
                }
            } else {
                xfPt(0.f, 0.f, ex0, ey0);   // t=0 端
                xfPt(0.f, 1.f, ex1, ey1);   // t=1 端
            }
            st.gx1 = ex0 / W; st.gy1 = ey0 / H;
            st.gx2 = ex1 / W; st.gy2 = ey1 / H;
            st.spread = g->spread;
            svgUnpackColor(g->stops[0].color, sh->opacity, st.gc1);
            svgUnpackColor(g->stops[g->nstops - 1].color, sh->opacity, st.gc2);
            // (#3406) opacity哨兵(同纯色分支): 渐隐帧防edges丢弃
            st.gc1[3] = std::max(st.gc1[3], kAlphaSentinel);
            st.gc2[3] = std::max(st.gc2[3], kAlphaSentinel);
            // stops: ≤16直取 / >16等距取stop(保首尾, 同导入口径)
            int nst = g->nstops;
            if (nst >= 2) {
                if (nst <= 16) {
                    st.nstops = nst;
                    for (int i = 0; i < nst; i++) {
                        st.stopPos[i] = g->stops[i].offset;
                        svgUnpackColor(g->stops[i].color, sh->opacity, &st.stopCol[i * 4]);
                    }
                } else {
                    st.nstops = 16;
                    for (int i = 0; i < 16; i++) {
                        int k = (i == 15) ? nst - 1
                                          : (int)((long long)i * (nst - 1) / 15);
                        st.stopPos[i] = g->stops[k].offset;
                        svgUnpackColor(g->stops[k].color, sh->opacity, &st.stopCol[i * 4]);
                    }
                }
            }
            }
        }
        if (sh->stroke.type == NSVG_PAINT_COLOR) {
            uint8_t sc[4] = {0, 0, 0, 255};
            svgUnpackColor(sh->stroke.color, sh->opacity, sc);
            memcpy(st.color, sc, 4);
            st.size = std::max(sh->strokeWidth, 0.f);
            st.opacity = std::max(sc[3] / 255.f, 0.02f);   // 哨兵: buildSlot入边查>0.01
        } else if (sh->stroke.type == NSVG_PAINT_LINEAR_GRADIENT ||
                   sh->stroke.type == NSVG_PAINT_RADIAL_GRADIENT) {
            // 描边渐变→双端均值+max alpha近似(同导入口径)
            NSVGgradient* g = sh->stroke.gradient;
            if (g && g->nstops >= 1) {
                uint8_t c0[4], c1[4];
                svgUnpackColor(g->stops[0].color, sh->opacity, c0);
                svgUnpackColor(g->stops[g->nstops - 1].color, sh->opacity, c1);
                for (int i = 0; i < 3; i++) st.color[i] = (uint8_t)((c0[i] + c1[i]) / 2);
                st.color[3] = std::max(c0[3], c1[3]);
                st.size = std::max(sh->strokeWidth, 0.f);
                st.opacity = std::max(st.color[3] / 255.f, 0.02f);
            }
        } else {
            st.size = 0.f; st.opacity = 0.f;   // 无描边
        }
        st.dashCount = std::min((int)sh->strokeDashCount, 8);
        st.dashOff = sh->strokeDashOffset;
        if (st.dashCount > 0)
            memcpy(st.dash, sh->strokeDashArray, sizeof(float) * st.dashCount);
        // ── 子路径→曲线(sibling: shape组首0/其余1) ──
        bool firstPath = true;
        for (NSVGpath* p = sh->paths; p; p = p->next) {
            std::vector<float> flat;
            svgFlattenFixedSegs(p, 10, flat);   // 同kSvgGeoFlatPerSeg密度
            std::vector<editor::Layer::CurvePt> cps;
            cps.reserve(flat.size() / 2);
            // anchors=归一化域[0,1](sampleCurvePx: px=norm*canvas*ss-origin*ss)
            // — flatten输出为画布px, 必须除以画布宽高(否则坐标放大画布倍→
            // 形状全部飞出RT=画面元素大量丢失根因)
            const float invW = 1.f / std::max(1, W), invH = 1.f / std::max(1, H);
            for (size_t i = 0; i + 1 < flat.size(); i += 2)
                cps.push_back({flat[i] * invW, flat[i + 1] * invH, 1.f});
            bool closed = p->closed != 0;
            if (cps.size() < (closed ? 3u : 2u)) continue;
            vd.anchors.push_back(std::move(cps));
            vd.isRect.push_back(0);
            vd.isOpen.push_back(closed ? 0 : 1);
            vd.isInverted.push_back(0);
            editor::Layer::VectorStyle sst = st;
            sst.sibling = (firstPath && !join) ? 0 : 1;
            vd.styles.push_back(std::move(sst));
            firstPath = false;
        }
    }
    sigOut = h ? h : 1;
}

// (#3505) dyn元素子树隐藏判定: 自身或任一动态祖先 display:none/hidden 即隐藏。
// 物化剪枝/命中收集/文字烘焙三处同口径(旧实现仅查自身: 隐藏g的子元素被重新
// 挂根照常物化渲染与命中 — 车灯白天可见、控制面板折叠无效根因)。
static bool svgJsDynHidden(const ViewerVecCacheEntry& ve, const std::string& id) {
    std::string cur = id;
    for (int guard = 0; !cur.empty() && guard < 64; guard++) {
        auto de = ve.dynElems.find(cur);
        if (de == ve.dynElems.end()) break;
        auto it = de->second.attrs.find("display");
        if (it != de->second.attrs.end() &&
            (it->second == "none" || it->second == "hidden"))
            return true;
        cur = de->second.parent;
    }
    return false;
}

// (#3406) JS动态层overlay帧: 拼mini-SVG→nsvgParse→GPU矢量管线dyn槽(渲染时
// 调用, 区域/文档时间参数齐备)。dreg=显示区域(槽RT域口径), docTime=帧时间。
static void svgJsDynOverlayFrame(ViewerVecCacheEntry& ve,
                                  const editor::VectorDisplayRegion& dreg,
                                  double docTime) {
    if (!render::g_backend) return;
    const int W = ve.jsDynW, H = ve.jsDynH;
    if (W <= 0 || H <= 0) return;
    if (ve.dynElems.empty()) {   // 空树: 清纹理(槽RT为弱引用, 仅断开不动所有权)
        ve.jsDynTex = render::INVALID_TEX;
        ve.jsDynBackTex = render::INVALID_TEX;   // (#3426) dyn分层纹理同步清理
        ve.jsDynFrontTex = render::INVALID_TEX;
        if (ve.jsDynTextTex != render::INVALID_TEX) {   // (#3380) 动态文字纹理同步清理
            render::g_backend->destroyTexture(ve.jsDynTextTex);
            ve.jsDynTextTex = render::INVALID_TEX;
        }
        ve.jsDynTextRgba.clear();
        ve.jsDynTextBakeScale = 0.f;
        return;
    }
    // 子列表(创建序) — 仅动态父; 根=父为静态/脱挂(带静态祖先transform包装)。
    // display=none 子树剪枝(不物化, 不占命中): 自身或任一动态祖先隐藏即整枝剪除。
    std::unordered_map<std::string, int> ordOf;
    for (int k = 0; k < (int)ve.dynOrder.size(); k++) ordOf[ve.dynOrder[k]] = k;
    std::map<std::string, std::vector<std::pair<int, std::string>>> kidsOf;
    std::vector<std::pair<int, std::string>> roots;
    for (const auto& id : ve.dynOrder) {
        auto de = ve.dynElems.find(id);
        if (de == ve.dynElems.end() || svgJsDynHidden(ve, id)) continue;
        const ViewerVecCacheEntry::DynElem* e = &de->second;
        if (!e->parent.empty() && ve.dynElems.count(e->parent))
            kidsOf[e->parent].push_back({ordOf[id], id});
        else
            roots.push_back({ordOf[id], id});
    }
    for (auto& kv : kidsOf)
        std::sort(kv.second.begin(), kv.second.end(),
                  [](auto& a, auto& b) { return a.first < b.first; });
    std::sort(roots.begin(), roots.end(),
              [](auto& a, auto& b) { return a.first < b.first; });
    // 静态祖先transform复合(父链→根) — 与导入光栅坐标一致(先父后祖…根最后)
    auto rootXfOf = [&](const std::string& parentId) -> std::string {
        if (parentId.empty() || parentId == "@root") return {};
        float xf[6];
        svganim::svgXfIdentity(xf);
        bool any = false;
        std::string cur = parentId;
        int guard = 0;
        while (!cur.empty() && cur != "@root" && guard++ < 64) {
            auto aIt = ve.jsElemAttrs.find(cur);
            if (aIt != ve.jsElemAttrs.end()) {
                auto tIt = aIt->second.find("transform");
                if (tIt != aIt->second.end()) {
                    float M[6];
                    if (svganim::svgParseXform(M, tIt->second)) {
                        svganim::svgXfMul(xf, M);
                        any = true;
                    }
                }
            }
            auto pIt = ve.jsElemParent.find(cur);
            cur = (pIt == ve.jsElemParent.end()) ? std::string() : pIt->second;
        }
        if (!any) return {};
        char buf[160];
        snprintf(buf, sizeof buf, "matrix(%.4f,%.4f,%.4f,%.4f,%.4f,%.4f)",
                 xf[0], xf[1], xf[2], xf[3], xf[4], xf[5]);
        return buf;
    };
    // (#3426) 静态祖先链opacity乘积(JS更新值jsDynParentOp优先, 否则源attrs opacity):
    // dyn物化逐元素烘焙(nanosvg不继承组opacity; 星空#stars昼夜显隐根因)。
    auto staticAncOp = [&](const std::string& parentId) -> float {
        float op = 1.f;
        std::string cur = parentId;
        int guard = 0;
        while (!cur.empty() && cur != "@root" && guard++ < 64) {
            auto oIt = ve.jsDynParentOp.find(cur);
            if (oIt != ve.jsDynParentOp.end()) op *= oIt->second;
            else {
                auto aIt = ve.jsElemAttrs.find(cur);
                if (aIt != ve.jsElemAttrs.end()) {
                    auto tIt = aIt->second.find("opacity");
                    if (tIt != aIt->second.end()) op *= (float)atof(tIt->second.c_str());
                }
            }
            auto pIt = ve.jsElemParent.find(cur);
            cur = (pIt == ve.jsElemParent.end()) ? std::string() : pIt->second;
        }
        return op;
    };
    // (#3426) dyn分层: back(挂载<rider,星空/虚线/树)置texB下; front(天气+UI控件)置texB上。
    auto riderDomIt = ve.eIndexOf.find("rider");
    const int riderDom = (riderDomIt != ve.eIndexOf.end()) ? riderDomIt->second : -1;
    auto mountDomOf = [&](const std::string& rootId) -> int {
        auto de = ve.dynElems.find(rootId);
        std::string cur = (de != ve.dynElems.end()) ? de->second.parent : std::string();
        int guard = 0;
        while (!cur.empty() && cur != "@root" && guard++ < 64) {
            auto eIt = ve.eIndexOf.find(cur);
            if (eIt != ve.eIndexOf.end()) return eIt->second;
            auto pIt = ve.jsElemParent.find(cur);
            cur = (pIt == ve.jsElemParent.end()) ? std::string() : pIt->second;
        }
        return -1;
    };
    std::string bodyBack, bodyFront;
    std::function<void(const std::string&, const std::string&, float, std::string&)> emit =
        [&](const std::string& id, const std::string& xfWrap, float baseOp, std::string& out) {
            auto de = ve.dynElems.find(id);
            if (de == ve.dynElems.end()) return;
            const ViewerVecCacheEntry::DynElem* e = &de->second;
            // (#3426) 有效opacity = 自身opacity × 祖先链(baseOp=静态祖先+dyn父累积)
            float ownOp = 1.f;
            auto oIt = e->attrs.find("opacity");
            if (oIt != e->attrs.end()) ownOp = (float)atof(oIt->second.c_str());
            const float effOp = ownOp * baseOp;
            if (!xfWrap.empty())
                out += "<g transform=\"" + xfWrap + "\">";
            out += "<" + e->tag;
            for (const auto& kv : e->attrs) {
                if (kv.first == "textContent") continue;   // 文本=inner text
                if (kv.first == "display") continue;       // 剪枝已定可见性
                if (kv.first == "pointer-events") continue; // 命中层语义, 非光栅
                if (kv.first == "opacity") continue;       // (#3426) 统一用effOp输出
                out += " " + kv.first + "=\"";
                svgJsXmlEsc(out, kv.second);
                out += "\"";
            }
            if (effOp < 0.999f) {   // (#3426) opacity<1才输出(恒1零回归)
                out += " opacity=\"";
                out += std::to_string(effOp);
                out += "\"";
            }
            out += ">";
            auto kid = kidsOf.find(id);
            if (kid != kidsOf.end())
                for (auto& kp : kid->second) emit(kp.second, {}, effOp, out);
            auto tit = e->attrs.find("textContent");
            if (tit != e->attrs.end() && !tit->second.empty()) {
                if (kid == kidsOf.end())
                    svgJsXmlEsc(out, tit->second);   // 叶text: inner text
            }
            out += "</" + e->tag + ">";
            if (!xfWrap.empty()) out += "</g>";
        };
    for (auto& rp : roots) {
        auto de = ve.dynElems.find(rp.second);
        const float baseOp = (de != ve.dynElems.end()) ? staticAncOp(de->second.parent) : 1.f;
        const int md = mountDomOf(rp.second);
        std::string& out = (riderDom >= 0 && md >= 0 && md < riderDom) ? bodyBack : bodyFront;
        emit(rp.second, rootXfOf(rp.second), baseOp, out);
    }
    // (#3426) 两mini-SVG→两dyn槽纹理(back/front)。defs渐变原文嵌入(仅收集到的)。
    auto buildTex = [&](const std::string& bodyStr, uint64_t texKey) -> uint32_t {
        std::string xml =
            "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"" + std::to_string(W) +
            "\" height=\"" + std::to_string(H) + "\" viewBox=\"0 0 " +
            std::to_string(W) + " " + std::to_string(H) + "\">";
        for (const auto& gd : ve.jsGradDefs) xml += gd;
        xml += bodyStr;
        xml += "</svg>";
        std::vector<char> buf(xml.begin(), xml.end());
        buf.push_back('\0');
        NSVGimage* img = nsvgParse(buf.data(), "px", 96.f);
        if (!img)   // 仅失败时打(每帧LOGD=IO拖帧+日志爆炸, #3380遗留已删)
            LOGW("[svgjsdyn] mini-SVG parse失败 %zuB (dyn=%zu)\n",
                 xml.size(), ve.dynElems.size());
        if (!img) return render::INVALID_TEX;
        editor::VectorCurveData dvl;
        uint64_t dSig = 0;
        svgJsDynToCurveData(img, W, H, dvl, dSig);
        nsvgDelete(img);
        return editor::svgJsDynDisplayFrame(texKey, dvl, dSig, W, H, dreg, docTime);
    };
    ve.jsDynBackTex = buildTex(bodyBack, ve.key ^ 0x9E3779B97F4A7C15ull ^ 0x1ull);
    ve.jsDynFrontTex = buildTex(bodyFront, ve.key ^ 0x9E3779B97F4A7C15ull ^ 0x2ull);
    // (#3380) 动态文字已从shapes overlay分离 → svgJsBakeDynTextAtScale按显示分辨率独立烘焙
    // (nanosvg不渲染<text>, mini-SVG内text元素被解析器忽略, 无双影; dyn层=纯shapes)。
}

// (#3380) 动态文字按显示分辨率烘焙(与shapes overlay分离, 镜像静态文字svgBakeTextAtScale口径):
// TextItem副本fontSizePx缩放ts; x/y归一化分母不变(jsDynW/jsDynH), 画布cw×ch=jsDynW*ts×jsDynH*ts
// → bx=ti.x*cw=x*ts, by=ti.y*ch=(y-0.8fs)*ts(锚点语义保持)。烘焙→premul→重建纹理。
// ve.dynElems保持未缩放源(内容变更重烘焙输入)。titems空=无动态文字→清纹理。
static void svgJsBakeDynTextAtScale(ViewerVecCacheEntry& ve, float ts, int cw, int ch) {
    if (cw <= 0 || ch <= 0 || !render::g_backend) return;
    static fccedit::FontFaceRef s_dynFace;        // UI字体解析缓存(目录扫描贵)
    static std::string s_dynFaceFor;
    if (s_dynFaceFor != g_config.uiFontName) {
        s_dynFaceFor = g_config.uiFontName;
        s_dynFace = s_dynFaceFor.empty()
                        ? fccedit::FontFaceRef{}
                        : fccedit::ftResolveFontFace(s_dynFaceFor, 400, false);
    }
    std::vector<fccedit::TextItem> titems;
    for (const auto& id : ve.dynOrder) {
        auto de = ve.dynElems.find(id);
        if (de == ve.dynElems.end() || de->second.tag != "text") continue;
        const auto& at = de->second.attrs;
        if (svgJsDynHidden(ve, id)) continue;
        auto tit = at.find("textContent");
        if (tit == at.end() || tit->second.empty()) continue;
        float fs = (float)atof(at.count("font-size") ? at.at("font-size").c_str() : "16");
        if (fs <= 0.f) fs = 16.f;
        fccedit::TextItem ti;
        ti.x = (float)atof(at.count("x") ? at.at("x").c_str() : "0") / (float)ve.jsDynW;
        ti.y = ((float)atof(at.count("y") ? at.at("y").c_str() : "0") - 0.8f * fs) / (float)ve.jsDynH;
        ti.w = 0.f; ti.h = 0.f;   // 锚点语义(#16366: fitTextItemBox污染防护口径)
        ti.text = tit->second;
        ti.fontSizePx = fs * ts;   // (#3380) 按显示分辨率缩放
        ti.weight = (int)atof(at.count("font-weight") ? at.at("font-weight").c_str() : "400");
        ti.bold = (ti.weight >= 600) ? 1 : 0;
        {   auto it = at.find("font-style");
            ti.italic = (it != at.end() && it->second.find("italic") != std::string::npos) ? 1 : 0; }
        {   auto it = at.find("text-anchor");
            ti.textAlign = (it != at.end() && it->second == "middle") ? 1
                           : (it != at.end() && it->second == "end") ? 2 : 0; }
        ti.wrapMode = 1;
        {   uint8_t col[4];
            svgJsParseColor(at.count("fill") ? at.at("fill") : "#000", col);
            float op = 1.f;
            auto oit = at.find("opacity");
            if (oit != at.end()) op = (float)atof(oit->second.c_str());
            if (op < 0.f) op = 0.f;
            if (op > 1.f) op = 1.f;
            for (int k = 0; k < 3; k++) ti.color[k] = col[k];
            ti.color[3] = (uint8_t)(255.f * op + 0.5f); }
        if (!s_dynFace.path.empty()) {
            ti.fontPath = s_dynFace.path; ti.fontFace = s_dynFace.index;
        } else if (!s_dynFaceFor.empty()) {
            ti.fontFamily = s_dynFaceFor;
        }
        titems.push_back(std::move(ti));
    }
    if (titems.empty()) {   // 无动态文字: 清纹理/缓冲
        if (ve.jsDynTextTex != render::INVALID_TEX) {
            render::g_backend->destroyTexture(ve.jsDynTextTex);
            ve.jsDynTextTex = render::INVALID_TEX;
        }
        ve.jsDynTextRgba.clear();
        ve.jsDynTextBakeScale = 0.f;
        return;
    }
    // (#3406) 烘焙目标=文字联合bbox(非全画布): JS标签每帧位置动画→全画布33MB
    // 重光栅+DEFAULT纹理UpdateSubresource(纹理被GPU引用时驱动同步等待)
    // =4K全屏31ms睡眠stall(主线程CPU仅2ms实锤驱动等待)。bbox烘焙量缩数十倍
    // +DYNAMIC纹理Map(DISCARD)上传(视频流同款快路径)→每帧重烘~1ms级。
    // bbox宽高128px量化: 纯位置平移时RT尺寸稳定(尺寸匹配免重建防churn)。
    // (#3406) 恒走bbox子区域烘焙: warp/mesh载体由文字quad复合uvRect完成映射
    // (旧fullCanvas保守分支=4K全屏25.8ms烘焙stall残留, sr.svg看图即mesh载体)
    float bx0 = 1.f, by0 = 1.f, bx1 = 0.f, by1 = 0.f;
    int bw = 0, bh = 0;
    {
        float fsMax = 1.f;
        for (const auto& ti : titems)
            fsMax = std::max(fsMax, ti.fontSizePx / ts);   // 反推SVG域字号
        bx0 = 1.f; by0 = 1.f; bx1 = 0.f; by1 = 0.f;
        for (const auto& ti : titems) {
            const float fsN = ti.fontSizePx / ts;
            // 粗估文字宽(len×fs×1.0保守: 全角/宽字形足容) + text-anchor: 0左1中2右
            const float wN = (float)ti.text.size() * fsN * 1.0f / (float)ve.jsDynW;
            const float hN = fsN * 1.5f / (float)ve.jsDynH;
            float lx = ti.x, ux = ti.x;
            if (ti.textAlign == 0) ux += wN;
            else if (ti.textAlign == 1) { lx -= 0.5f * wN; ux += 0.5f * wN; }
            else lx -= wN;
            const float ly = ti.y - 0.5f * hN, uy = ti.y + hN;
            bx0 = std::min(bx0, lx); by0 = std::min(by0, ly);
            bx1 = std::max(bx1, ux); by1 = std::max(by1, uy);
        }
        // 外扩整字号余量(字形left bearing/伸部/宽估误差, #16615残缺根因) + clamp画布域
        const float pxN = 1.0f * fsMax / (float)ve.jsDynW;
        const float pyN = 1.0f * fsMax / (float)ve.jsDynH;
        bx0 = std::max(0.f, bx0 - pxN); by0 = std::max(0.f, by0 - pyN);
        bx1 = std::min(1.f, bx1 + pxN); by1 = std::min(1.f, by1 + pyN);
        if (bx1 <= bx0) { bx0 = 0.f; bx1 = 1.f; }
        if (by1 <= by0) { by0 = 0.f; by1 = 1.f; }
        // RT=精确bbox×ts(等向密度: 1RT像素=1/ts SVG单位, 字号fs×ts纵横恒
        // 正确); 不量化 — 位置平移不改bbox宽高(纹理免重建), 宽高只随内容
        // 变化才重建; 量化会破坏x/y等向密度=字形纵横失真(#16611错位根因2)。
        bw = std::min(std::max(2, (int)std::lround((bx1 - bx0) * (float)cw)), cw);
        bh = std::min(std::max(2, (int)std::lround((by1 - by0) * (float)ch)), ch);
        // ti重归一化到bbox域[0,1]: bakeTextItems内部 ti.x×W=RT像素
        // (错位根因1: 旧只减原点→ti.x∈[0,bboxWN]×RT宽=整体右/下偏移)
        const float bwn = std::max(bx1 - bx0, 1e-6f);
        const float bhn = std::max(by1 - by0, 1e-6f);
        for (auto& ti : titems) { ti.x = (ti.x - bx0) / bwn; ti.y = (ti.y - by0) / bhn; }
    }
    ve.jsDynTextRgba.assign((size_t)bw * (size_t)bh * 4, 0);
    fccedit::bakeTextItems(titems, ve.jsDynTextRgba.data(), bw, bh, nullptr);
    svgPremulRgba(ve.jsDynTextRgba);   // straight→premul(premulSample=2采样域)
    // (#3406) 纹理DYNAMIC化+自管重建: 尺寸变化时destroy+createStreamingTexture
    // (DYNAMIC, Map直写), 走updateTextureData尺寸匹配的Map(DISCARD)快路径;
    // 旧DEFAULT+UpdateSubresource在被GPU引用时驱动同步等待=31ms根因。
    if (ve.jsDynTextTex == render::INVALID_TEX ||
        ve.jsDynTextCanvasW != bw || ve.jsDynTextCanvasH != bh) {
        if (ve.jsDynTextTex != render::INVALID_TEX)
            render::g_backend->destroyTexture(ve.jsDynTextTex);
        ve.jsDynTextTex = render::g_backend->createStreamingTexture(bw, bh);
    }
    if (ve.jsDynTextTex != render::INVALID_TEX)
        render::g_backend->updateTextureData(ve.jsDynTextTex, ve.jsDynTextRgba.data(), bw, bh);
    ve.jsDynTextCanvasW = bw; ve.jsDynTextCanvasH = bh; ve.jsDynTextBakeScale = ts;
    ve.jsDynTextBBoxX = bx0; ve.jsDynTextBBoxY = by0;
    ve.jsDynTextBBoxW = bx1 - bx0; ve.jsDynTextBBoxH = by1 - by0;
}

// curves 内容 → 解析缓存(命中=零解析; miss=全量解析一次: vd+轨道+映射+签名)
static ViewerVecCacheEntry* getViewerVecCache(const fcp::FcpLayerRaw& l) {
    uint64_t key = svgHashStr(l.curves);
    for (auto& e : s_vsaSlots)
        if (e.key == key) { e.use = ++s_vsaSlots_clock; return &e; }
    editor::VectorCurveData vd;
    if (!viewerVectorData(l, vd)) return nullptr;        // 无有效曲线
    ViewerVecCacheEntry ns;
    ns.key = key;
    ns.vd = std::move(vd);
    std::string tok = svganim::extractAnimToken(l.curves);
    if (!tok.empty()) {
        auto tks = svganim::decodeAnimPayload(tok);
        for (auto& tr : tks) ns.tracks.push_back(std::move(tr));
    }
    // (#3363) 内嵌JS: 'J' token → QuickJS 插件上下文(异步建: worker线程执行
    // 脚本; setup 先于 tick/eval 入队, FIFO保序)。插件缺席=hasJs仍置位(时钟
    // 走动)但 jsCtx 空 → svgJsDrive 空转, SVG 静态显示安全降级。
    std::string jt = svganim::extractJsToken(l.curves);
    if (!jt.empty()) {
        nlohmann::json jp = nlohmann::json::parse(jt, nullptr, false);
        if (!jp.is_discarded() && jp.contains("s") && jp["s"].is_array() &&
            !jp["s"].empty()) {
            ns.hasJs = true;
            ns.jsCtx = "svg:" + std::to_string(key);
            ns.jsDynW = l.w; ns.jsDynH = l.h;   // (#3390) 动态overlay画布域=层画布
            // (#3390动态渲染) 保留元素快照/渐变defs: 静态元素attrs表(动态元素
            // 命中bbox祖先transform复合/静态基线属性) + defs渐变原文(mini-SVG嵌入,
            // 动态元素fill=url(#id)引用 — <stop>无id不在e快照, 原文捕获补齐)。
            ns.jsElemsJson = (jp.contains("e") && jp["e"].is_array())
                                  ? jp["e"].dump(-1, ' ', true) : "[]";
            if (jp.contains("g") && jp["g"].is_array())
                for (auto& gd : jp["g"])
                    if (gd.is_string()) ns.jsGradDefs.push_back(gd.get<std::string>());
            {
                nlohmann::json je = nlohmann::json::parse(ns.jsElemsJson, nullptr, false);
                if (!je.is_discarded() && je.is_array())
                    for (size_t ei = 0; ei < je.size(); ++ei) {
                        const auto& e = je[ei];
                        if (e.is_object() && e.contains("id")) {
                            std::string eid = e["id"].get<std::string>();
                            if (eid.empty()) continue;
                            ns.eIndexOf[eid] = (int)ei;   // (#3426) 文档序
                            std::string p = e.value("p", std::string());
                            if (!p.empty()) ns.jsElemParent[eid] = p;
                            ns.jsElemTag[eid] = e.value("tag", std::string());
                            if (e.contains("attrs") && e["attrs"].is_object())
                                for (auto it = e["attrs"].begin(); it != e["attrs"].end(); ++it)
                                    if (it.value().is_string())
                                        ns.jsElemAttrs[eid][it.key()] = it.value().get<std::string>();
                        }
                    }
            }
            if (js::available()) {
                std::string scripts;
                for (auto& s : jp["s"])
                    if (s.is_string()) scripts += s.get<std::string>() + "\n";
                std::string elems = (jp.contains("e") && jp["e"].is_array())
                                        ? jp["e"].dump(-1, ' ', true) : "[]";
                js::setupSvgContext(ns.jsCtx, elems, scripts);
            } else {
                LOGD("[svgjs] QuickJS插件缺席 — 内嵌脚本不执行(静态降级)\n");
            }
        }
    }
    {   // (#3380) SVG文字: 'X' token → fccedit::TextItem → bakeTextItems烘焙(复用现有文字机制,
        // 非glyph曲化)。烘焙像素存ve.textRgba+上屏纹理ve.textTex; drawViewerVectorOverlay经
        // drawVectorLayerQuad叠加在矢量曲线之上。JS textContent变更→svgJsDrive重烘焙(textDirty)。
        std::string xt = svgExtractTextTokenInline(l.curves);
        if (!xt.empty()) {
            nlohmann::json jx = nlohmann::json::parse(xt, nullptr, false);
            if (!jx.is_discarded() && jx.contains("t") && jx["t"].is_array()) {
                // (#16365) SVG文字用设置窗口界面字体: uiFontName非空→ftResolveFontFace
                // 解析Regular面(目录直扫+家族校验), ti.fontPath直开(gsInit路径①);
                // 粗体项经gsInit boldSynth合成加粗。解析失败回退家族名解析。
                fccedit::FontFaceRef uiFace;
                const std::string uiFont = g_config.uiFontName;
                if (!uiFont.empty()) uiFace = fccedit::ftResolveFontFace(uiFont, 400, false);
                for (const auto& e : jx["t"]) {
                    if (!e.is_object() || !e.contains("text")) continue;
                    fccedit::TextItem ti;
                    ti.x = (float)e.value("x", 0.0); ti.y = (float)e.value("y", 0.0);
                    ti.w = (float)e.value("w", 0.0); ti.h = (float)e.value("h", 0.0);
                    ti.text = e.value("text", "");
                    ti.fontFamily = e.value("font", "");
                    if (!uiFace.path.empty()) {   // (#16365) UI字体文件直开(粗体经gsInit合成加粗)
                        ti.fontPath = uiFace.path; ti.fontFace = uiFace.index;
                    } else if (!uiFont.empty())   // 解析失败: 回退家族名解析
                        ti.fontFamily = uiFont;
                    ti.fontSizePx = (float)e.value("size", 16.0);
                    ti.weight = e.value("weight", 400);
                    ti.bold = (ti.weight >= 600) ? 1 : 0;
                    ti.italic = e.value("italic", 0);
                    ti.textAlign = e.value("align", 0);
                    ti.letterSpacingPx = (float)e.value("ls", 0.0);
                    ti.wrapMode = 1;   // SVG绝对定位=不换行(同editorLoadSvgVector口径)
                    if (e.contains("color") && e["color"].is_array() && e["color"].size() >= 4)
                        for (int k = 0; k < 4; k++) ti.color[k] = (uint8_t)e["color"][k];
                    std::string eid = e.value("id", "");
                    if (!eid.empty()) ns.textIdToIdx[eid] = (int)ns.textItems.size();
                    ns.textItems.push_back(std::move(ti));
                }
                if (!ns.textItems.empty() && l.w > 0 && l.h > 0) {
                    ns.textCanvasW = l.w; ns.textCanvasH = l.h;
                    ns.textRgba.assign((size_t)l.w * (size_t)l.h * 4, 0);
                    fccedit::bakeTextItems(ns.textItems, ns.textRgba.data(), l.w, l.h, nullptr);
                    svgPremulRgba(ns.textRgba);   // (#3380) straight→premul(premulSample=2采样域)
                    if (render::g_backend) {
                        ns.textTex = render::g_backend->createTexture(ns.textRgba.data(), l.w, l.h);
                        ns.textBakeScale = 1.f;   // (#16366) 初始烘焙尺度=1(overlay按显示分辨率重光栅化)
                    }
                }
            }
        }
    }
    LOGD("[svganim] 看图轨道装载: T载荷=%zuB 轨道=%zu (curves=%zuB)\n",
             tok.size(), ns.tracks.size(), l.curves.size());
    {   // (#3158 诊断) 映射统计: targetCurves 总数 / 曲线域内命中数
        int tgSum = 0, inDom = 0;
        for (const auto& tr : ns.tracks) {
            tgSum += (int)tr.targetCurves.size();
            for (int ci : tr.targetCurves)
                if (ci >= 0 && ci < (int)ns.vd.styles.size()) inDom++;
        }
        LOGD("[svganim] 看图映射: 目标索引Σ=%d 域内=%d/曲线%zu 首轨目标=%d\n",
                 tgSum, inDom, ns.vd.styles.size(),
                 ns.tracks.empty() ? -1 : (int)ns.tracks[0].targetCurves.size());
    }
    const size_t n = ns.vd.styles.size();
    ns.perCurve.resize(n);
    ns.base.resize(n);
    for (size_t i = 0; i < n; i++) {
        // 同源拆分对(fill/stroke): srcXml 在首条 → 回溯最近 SVG 非空原文(同 shape)
        std::string sx = ns.vd.styles[i].srcXml;
        if (sx.empty()) {
            for (size_t k = i; k-- > 0; ) {
                const auto& prev = ns.vd.styles[k];
                if (prev.svg && !prev.srcXml.empty()) { sx = prev.srcXml; break; }
            }
        }
        ns.base[i].fillOp = svgBaseOp(sx, "fill-opacity");
        ns.base[i].strokeOp = svgBaseOp(sx, "stroke-opacity");
        ns.base[i].op = svgBaseOp(sx, "opacity");
    }
    for (auto& tr : ns.tracks) {
        std::vector<int> tg = tr.targetCurves;
        if (tg.empty() && !tr.targetId.empty()) {   // 旧档无映射: id 兜底解析
            for (size_t i = 0; i < n; i++) {
                std::string idv;
                if (!ns.vd.styles[i].srcXml.empty() &&
                    svganim::extractAttr(ns.vd.styles[i].srcXml, "id", idv) && idv == tr.targetId)
                    tg.push_back((int)i);
            }
        }
        for (int ci : tg) if (ci >= 0 && ci < (int)n) ns.perCurve[ci].push_back(&tr);
    }
    if (ns.hasJs) {   // (#3363) JS元素id → 曲线索引(合成轨道目标解析)
        // (#3363+/−) 父链表(hasJs块级: jsHits构建的depth计算同用)
        std::unordered_map<std::string, std::string> parentOf;
        for (size_t i = 0; i < n; i++) {
            std::string idv;
            if (!ns.vd.styles[i].srcXml.empty() &&
                svganim::extractAttr(ns.vd.styles[i].srcXml, "id", idv) && !idv.empty())
                ns.idToCurve[idv].push_back((int)i);
        }
        // (#3363) line 几何快照(data-fcc-line, line→path 转换时写入): 局部端点
        // +均匀烘焙矩阵解算 — JS setAttribute(x1/y1/x2/y2) 重建 geoKeys 锚点表的
        // 局部域基准。锚点=画布域(归一化×画布尺寸), 两点解 s=|p2-p1|/|l2-l1|,
        // t=p1-s·l1(均匀缩放+平移近似, 含viewBox缩放; 旋转线退化为近似)。
        for (size_t i = 0; i < n; i++) {
            auto& st = ns.vd.styles[i];
            std::string lg;
            if (st.srcXml.empty() ||
                !svganim::extractAttr(st.srcXml, "data-fcc-line", lg) || lg.empty())
                continue;
            if (i >= ns.vd.anchors.size() || ns.vd.anchors[i].size() < 2) continue;
            float lv[4] = {0, 0, 0, 0};
            {   // "x1,y1,x2,y2" 手动逗号分割(sscanf 规避 C4996)
                int vi = 0;
                size_t ps = 0;
                for (size_t q = 0; q <= lg.size() && vi < 4; q++) {
                    if (q == lg.size() || lg[q] == ',') {
                        lv[vi++] = (float)atof(lg.substr(ps, q - ps).c_str());
                        ps = q + 1;
                    }
                }
                if (vi != 4) continue;
            }
            float lx1 = lv[0], ly1 = lv[1], lx2 = lv[2], ly2 = lv[3];
            const auto& a0 = ns.vd.anchors[i].front();
            const auto& a1 = ns.vd.anchors[i].back();
            // SVG 矢量层=全画布层(l.w/h=画布尺寸, 锚点归一化分母同源)
            float p1x = a0.x * (float)l.w, p1y = a0.y * (float)l.h;
            float p2x = a1.x * (float)l.w, p2y = a1.y * (float)l.h;
            float dlx = lx2 - lx1, dly = ly2 - ly1;
            float dpx = p2x - p1x, dpy = p2y - p1y;
            float dl = std::sqrt(dlx * dlx + dly * dly);
            float dp = std::sqrt(dpx * dpx + dpy * dpy);
            if (dl < 1e-4f || dp < 1e-4f) continue;
            float s = dp / dl;
            st.isLine = true;
            st.lineL[0] = lx1; st.lineL[1] = ly1;
            st.lineL[2] = lx2; st.lineL[3] = ly2;
            st.lineMat[0] = s; st.lineMat[1] = 0.f;
            st.lineMat[2] = 0.f; st.lineMat[3] = s;
            st.lineMat[4] = p1x - s * lx1; st.lineMat[5] = p1y - s * ly1;
        }
        // (#3363) 组id→后代叶曲线并集: e快照"p"链上溯(带id叶) + 组元素"ci"精确
        // 曲线表(解码侧docShapeIdx区间匹配, 覆盖组内无id叶)。每叶沿链对每祖先并一次。
        {
            std::string jt2 = svganim::extractJsToken(l.curves);
            nlohmann::json jp2 = nlohmann::json::parse(jt2, nullptr, false);
            if (!jp2.is_discarded() && jp2.contains("e") && jp2["e"].is_array()) {
                for (const auto& el : jp2["e"]) {
                    if (el.is_object() && el.contains("id") && el.contains("p"))
                        parentOf[el["id"].get<std::string>()] =
                            el.value("p", std::string());
                    // 组元素ci: 精确后代曲线索引(无id叶也覆盖)
                    if (el.is_object() && el.contains("id") && el.contains("ci") &&
                        el["ci"].is_array() && !el["ci"].empty()) {
                        auto& vec = ns.groupDesc[el["id"].get<std::string>()];
                        for (const auto& c : el["ci"])
                            if (c.is_number_integer()) {
                                int ci = c.get<int>();
                                if (ci >= 0 && ci < (int)n) vec.push_back(ci);
                            }
                    }
                }
                for (const auto& kv : ns.idToCurve) {
                    std::string cur = kv.first;
                    for (int depth = 0; depth < 32; depth++) {   // 防环
                        auto it = parentOf.find(cur);
                        if (it == parentOf.end()) break;
                        cur = it->second;
                        if (cur.empty()) break;
                        auto& vec = ns.groupDesc[cur];
                        vec.insert(vec.end(), kv.second.begin(), kv.second.end());
                    }
                }
                // 去重(ci表与p链并集可能重复)
                for (auto& kv : ns.groupDesc) {
                    std::sort(kv.second.begin(), kv.second.end());
                    kv.second.erase(std::unique(kv.second.begin(), kv.second.end()),
                                    kv.second.end());
                }
                // (#3363) display:none 级联推导: 元素或祖先 display="none" → 其
                // 曲线集(groupDesc 后代并集/idToCurve 精确)标隐藏初态。渲染跳过
                // dispNone&&!animDispOn — JS 插件异步加载前不闪现, display 轨
                // 激活后显示(CPU animDispOn/GPU 组透明化双通道)。
                {
                    std::unordered_set<std::string> noneIds;
                    for (const auto& el : jp2["e"])
                        if (el.is_object() && el.contains("id") &&
                            el.contains("attrs") && el["attrs"].is_object() &&
                            el["attrs"].contains("display") &&
                            el["attrs"]["display"].is_string() &&
                            el["attrs"]["display"].get<std::string>() == "none")
                            noneIds.insert(el["id"].get<std::string>());
                    if (!noneIds.empty()) {
                        auto hiddenChain = [&](const std::string& id) {
                            std::string cur = id;
                            for (int depth = 0; depth < 32; depth++) {   // 防环
                                if (noneIds.count(cur)) return true;
                                auto it = parentOf.find(cur);
                                if (it == parentOf.end() || it->second.empty()) break;
                                cur = it->second;
                            }
                            return false;
                        };
                        for (const auto& el : jp2["e"]) {
                            if (!el.is_object() || !el.contains("id")) continue;
                            std::string eid = el["id"].get<std::string>();
                            if (!hiddenChain(eid)) continue;
                            auto mark = [&](const std::vector<int>& cs) {
                                for (int ci : cs)
                                    if (ci >= 0 && ci < (int)ns.vd.styles.size())
                                        ns.vd.styles[ci].dispNone = true;
                            };
                            auto git = ns.groupDesc.find(eid);
                            if (git != ns.groupDesc.end() && !git->second.empty())
                                mark(git->second);
                            else {
                                auto iit = ns.idToCurve.find(eid);
                                if (iit != ns.idToCurve.end()) mark(iit->second);
                            }
                        }
                    }
                }
                // (#3363 stop-color/baseFrequency) defs元素归属(e快照): stop id→
                // (渐变id=p, offset), feTurbulence id→filter id=p — JS驱动渐变stop
                // 色与毛绒噪声频率的目标解析链第一环。
                std::map<float, std::string> turbBaseToFilter;   // (#3363根修) turb初频(×2)→filter id
                for (const auto& el : jp2["e"]) {
                    if (!el.is_object() || !el.contains("tag") || !el.contains("id")) continue;
                    std::string tag = el["tag"].get<std::string>();
                    std::string eid = el["id"].get<std::string>();
                    std::string pid = el.value("p", std::string());
                    if (eid.empty() || pid.empty()) continue;
                    if (tag == "stop") {
                        float off = -1.f;   // 未解析=中间(旁路)
                        if (el.contains("attrs") && el["attrs"].is_object() &&
                            el["attrs"].contains("offset") && el["attrs"]["offset"].is_string()) {
                            std::string os = el["attrs"]["offset"].get<std::string>();
                            float f = (float)atof(os.c_str());
                            if (os.find('%') != std::string::npos) f *= 0.01f;   // 先归一后clamp
                            off = std::clamp(f, 0.f, 1.f);
                        }
                        ns.stopToGrad[eid] = {pid, off};
                } else if (tag == "feTurbulence") {
                    ns.turbToFilter[eid] = pid;
                    // (#3363根修) 初频收集(×2同#3208解码口径): 组级毛绒filter的
                    // 曲线归组依据(styles[i].furFreq同源解析匹配)
                    if (el.contains("attrs") && el["attrs"].is_object() &&
                        el["attrs"].contains("baseFrequency") &&
                        el["attrs"]["baseFrequency"].is_string()) {
                        const std::string& bf =
                            el["attrs"]["baseFrequency"].get<std::string>();
                        size_t sp2 = bf.find(' ');
                        float fr = (sp2 != std::string::npos)
                                       ? (float)(atof(bf.c_str()) +
                                                 atof(bf.c_str() + sp2 + 1)) * 0.5f
                                       : (float)atof(bf.c_str());
                        if (fr > 1e-4f) turbBaseToFilter[fr * 2.f] = pid;
                    }
                } else if (tag == "feDisplacementMap") {
                    // (#3390) feDisplacementMap id→filter id — JS scale轨目标解析
                    ns.dispToFilter[eid] = pid;
                }
                }
                // 曲线srcXml fill/filter="url(#id)" → 渐变/filter id→引用曲线集
                {
                    auto urlId = [](const std::string& v) {
                        if (v.size() > 6 && v.compare(0, 5, "url(#") == 0) {
                            size_t e = v.find(')', 5);
                            if (e != std::string::npos) return v.substr(5, e - 5);
                        }
                        return std::string();
                    };
                    for (size_t i = 0; i < n; i++) {
                        const std::string& sx = ns.vd.styles[i].srcXml;
                        if (sx.empty()) continue;
                        std::string v;
                        if (svganim::extractAttr(sx, "fill", v)) {
                            std::string gid = urlId(v);
                            if (!gid.empty()) ns.defToCurves[gid].push_back((int)i);
                        }
                        if (svganim::extractAttr(sx, "filter", v)) {
                            std::string fid = urlId(v);
                            if (!fid.empty()) ns.defToCurves[fid].push_back((int)i);
                        }
                    }
                    // (#3363根修) 组级毛绒filter补链: fur挂容器组(g filter=url(#fur),
                    // 曲线srcXml无filter属性, 载体token亦不携filter id) → 按初频匹配
                    // (styles[i].furFreq==turb初值×2, 同源同口径解析) → JS改
                    // baseFrequency 时组级毛绒目标可达(风主 sr2 furApply 无效实锤)
                    for (size_t i = 0; i < n; i++) {
                        float ff = ns.vd.styles[i].furFreq;
                        if (ff <= 1e-4f) continue;
                        auto bit = turbBaseToFilter.find(ff);
                        if (bit != turbBaseToFilter.end())
                            ns.defToCurves[bit->second].push_back((int)i);
                    }
                    for (auto& kv : ns.defToCurves) {   // 去重(一曲线可能双属性同引用)
                        std::sort(kv.second.begin(), kv.second.end());
                        kv.second.erase(std::unique(kv.second.begin(), kv.second.end()),
                                        kv.second.end());
                    }
                }
            }
        }
        // (#3363交互) 命中表: 元素曲线锚点包络(归一化)按最大曲线序(绘制序)排序
        {   std::vector<std::pair<int, ViewerVecCacheEntry::JsHit>> tmp;
            // (#3363+/−) 元素嵌套深度(父链长): 命中同区多元素时取最深层(DOM最内)
            auto depthOf = [&](const std::string& id) {
                int d = 0;
                std::string cur = id;
                for (int k = 0; k < 32; k++) {   // 防环
                    auto it = parentOf.find(cur);
                    if (it == parentOf.end()) break;
                    cur = it->second;
                    if (cur.empty()) break;
                    d++;
                }
                return d;
            };
            for (auto& kv : ns.idToCurve) {
                float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
                int maxCi = -1;
                for (int ci : kv.second) {
                    if (ci < 0 || ci >= (int)ns.vd.anchors.size()) continue;
                    if (ci > maxCi) maxCi = ci;
                    for (const auto& p : ns.vd.anchors[ci]) {
                        x0 = std::min(x0, p.x); y0 = std::min(y0, p.y);
                        x1 = std::max(x1, p.x); y1 = std::max(y1, p.y);
                    }
                }
                if (maxCi < 0 || x1 < x0 || y1 < y0) continue;
                tmp.push_back({maxCi, {kv.first, x0, y0, x1, y1, depthOf(kv.first)}});
            }
            // (#3363+/−修复) 组级命中条目: groupDesc容器组(按钮<g id=bsp>等——
            // 子shape无id不入idToCurve)以后代曲线并集bbox入表, 绘制序=后代maxCi。
            // 点击+/−按钮区(无id子rect)→命中组→组监听器直接触发; bw组子wr带id
            // 者组条目maxCi≥子条目(排序居后=topmost)→组优先命中, 与组监听语义
            // 一致; 子监听器经 parentOf 冒泡链兜底并存。
            for (auto& kv : ns.groupDesc) {
                float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
                int maxCi = -1;
                for (int ci : kv.second) {
                    if (ci < 0 || ci >= (int)ns.vd.anchors.size()) continue;
                    if (ci > maxCi) maxCi = ci;
                    for (const auto& p : ns.vd.anchors[ci]) {
                        x0 = std::min(x0, p.x); y0 = std::min(y0, p.y);
                        x1 = std::max(x1, p.x); y1 = std::max(y1, p.y);
                    }
                }
                if (maxCi < 0 || x1 < x0 || y1 < y0) continue;
                tmp.push_back({maxCi, {kv.first, x0, y0, x1, y1, depthOf(kv.first)}});
            }
            std::sort(tmp.begin(), tmp.end(),
                      [](const std::pair<int, ViewerVecCacheEntry::JsHit>& a,
                         const std::pair<int, ViewerVecCacheEntry::JsHit>& b) {
                          return a.first < b.first;
                      });
            for (auto& e : tmp) ns.jsHits.push_back(std::move(e.second));
        }
    }
    ns.anyAnim = !ns.tracks.empty() || ns.hasJs;
    if (ns.anyAnim) {   // (#3282) 一轮时长=各轨道最大结束时刻(repeatCount=-1按1轮计)
        for (const auto& tr : ns.tracks) {
            int rep = tr.repeatCount > 0 ? tr.repeatCount : 1;
            double e = (double)tr.begin + (double)tr.dur * rep;
            if (tr.end > 0.0 && e < (double)tr.end) e = (double)tr.end;
            if (e > ns.animDur) ns.animDur = e;
        }
    }
    ns.staticSig = editor::vectorCurveDataSignature(ns.vd);
    if (ns.staticSig == 0) ns.staticSig = 1;
    ns.use = ++s_vsaSlots_clock;
    constexpr size_t kMax = 4;   // 同屏矢量层(典型≤2)+编辑反馈余量
    if (s_vsaSlots.size() >= kMax) {
        // (#3385) swap-and-pop淘汰: 不用erase(deque erase会迁移victim一侧
        // 元素, copy-assign换tracks缓冲=perCurve指针失配)。move-assign对
        // vector<Track>是纯指针转移, 缓冲地址不变 → 被移槽保持一致。
        size_t victim = 0;
        for (size_t i = 1; i < s_vsaSlots.size(); i++)
            if (s_vsaSlots[i].use < s_vsaSlots[victim].use) victim = i;
        auto& v = s_vsaSlots[victim];
        if (!v.jsCtx.empty())   // (#3363) 上下文随槽淘汰销毁
            js::destroySvgContext(v.jsCtx);
        if (v.textTex != render::INVALID_TEX && render::g_backend)   // (#3380) 文字纹理随槽淘汰销毁
            render::g_backend->destroyTexture(v.textTex);
        if (v.jsDynTextTex != render::INVALID_TEX && render::g_backend)   // (#3380) 动态文字纹理随槽淘汰销毁
            render::g_backend->destroyTexture(v.jsDynTextTex);
        if (&v != &s_vsaSlots.back()) {
            ViewerVecCacheEntry dead = std::move(v);         // victim旧态暂存(pop后析构)
            v = std::move(s_vsaSlots.back());                // back槽整体转移(指针不变)
        }
        s_vsaSlots.pop_back();
    }
    s_vsaSlots.push_back(std::move(ns));
    return &s_vsaSlots.back();
}


// ============================================================================
// (#3363) SVG 内嵌 JS 驱动 — 每帧(渲染线程)调用于矢量层循环:
//   tick(jsCtx, docTime) 异步入队(QuickJS worker 执行到期 rAF/setTimeout) →
//   drain setAttribute 变更 → 合成离散轨道(复用 SMIL 求值/显示管线, 任意角
//   transform/颜色/透明度等属性面与 SMIL 动画同一实现)。
// 支持属性白名单 = applyTarget 值属性集: fill/stroke/opacity/fill-opacity/
// stroke-opacity/stroke-width/stroke-dashoffset/transform(函数列表)。
// 几何属性(d/points/viewBox 等)旁路(LOGD 一次); 组级 id 无直接曲线映射旁路。
// (id,attr) 命中既有合成轨 → 原位更新 keys[0].value(求值每帧取新值);
// 新建 → Track(discrete/单值/dur=1e9 恒活跃) + targetCurves + perCurve 登记。
// ============================================================================
static void svgJsDrive(ViewerVecCacheEntry& ve) {
    if (ve.jsCtx.empty() || !js::available()) return;   // 插件缺席: 静态降级
    // (#3430) 首帧预热: 云opacity经jsSynth离散轨由svgAnimVectorDisplayFrame应用; JS tick异步worker+rAF时序
    // 致前2帧无云opacity轨→云全白过亮→出图闪烁。首调用阻塞预热: 推进docTime触发rAF updateWeather写云opacity;
    // 变更累积不排空(树等动态元素@tag/@parent创建通知保留), 由下方正常drain+处理统一合成轨道, 首帧云即带正确opacity。
    if (!ve.jsWarmed) {
        ve.jsWarmed = true;
        for (int i = 0; i < 10; ++i) {
            js::tickSvgContext(ve.jsCtx, svganim::docTime() + 0.02);   // 推进JS时钟触发rAF回调(updateWeather写云opacity入变更队列)
            Sleep(1);   // 异步worker处理tick任务(每tick触发一轮rAF回调)
        }
    }
    js::tickSvgContext(ve.jsCtx, svganim::docTime());
    std::vector<js::Change> changes = js::drainChanges(ve.jsCtx);
    bool touched = false;   // (#3363) 合成轨被触碰 → jsGen 递增(槽 live-sync 依据)
    // (#3390) transform锚点空间校正(静态元素): 锚点已烘焙P∘O_static(自身静态
    // transform+祖先链), JS transform=DOM整体替换(脚本写完整绝对变换, 如
    // "translate(560,560) rotate(a)") → M=P∘O_live∘O_static⁻¹∘P⁻¹, 否则
    // O_static二次定位(实测车轮飞到(1120,1120)、尾巴散架)。P/O自快照惰性
    // 算一次; 平移共轭不变(cx/cy预转换的delta轨不受影响)。动态元素不在此列
    // (mini-SVG内nanosvg原生复合)。
    if (!changes.empty() && !ve.jsElemAttrs.empty()) {
        for (auto& ch : changes) {
            if (ch.attr != "transform") continue;
            if (ve.dynElems.count(ch.id)) continue;
            float live[6];
            if (!svganim::svgParseXform(live, ch.value)) continue;
            auto pit = ve.jsXfP.find(ch.id);
            if (pit == ve.jsXfP.end()) {
                float P[6], Os[6], Oinv[6];
                svganim::svgXfIdentity(P);
                svganim::svgXfIdentity(Os);
                {   auto aIt = ve.jsElemAttrs.find(ch.id);
                    if (aIt != ve.jsElemAttrs.end()) {
                        auto tIt = aIt->second.find("transform");
                        if (tIt != aIt->second.end())
                            (void)svganim::svgParseXform(Os, tIt->second);
                    } }
                if (!svganim::svgXfInvert(Oinv, Os)) { /* 退化: Oinv已置I */ }
                std::string cur;
                {   auto pp = ve.jsElemParent.find(ch.id);
                    cur = (pp == ve.jsElemParent.end()) ? std::string() : pp->second; }
                int guard = 0;
                while (!cur.empty() && cur != "@root" && guard++ < 64) {
                    auto aIt = ve.jsElemAttrs.find(cur);
                    if (aIt != ve.jsElemAttrs.end()) {
                        auto tIt = aIt->second.find("transform");
                        if (tIt != aIt->second.end()) {
                            float M[6];
                            if (svganim::svgParseXform(M, tIt->second))
                                svganim::svgXfMul(P, M);   // P = T_anc∘P (祖先在外)
                        }
                    }
                    auto pp = ve.jsElemParent.find(cur);
                    cur = (pp == ve.jsElemParent.end()) ? std::string() : pp->second;
                }
                ve.jsXfP[ch.id] = {P[0], P[1], P[2], P[3], P[4], P[5]};
                ve.jsXfOinv[ch.id] = {Oinv[0], Oinv[1], Oinv[2], Oinv[3], Oinv[4], Oinv[5]};
                pit = ve.jsXfP.find(ch.id);
            }
            float P[6], Oinv[6], Pinv[6];
            std::copy(pit->second.begin(), pit->second.end(), P);
            std::copy(ve.jsXfOinv[ch.id].begin(), ve.jsXfOinv[ch.id].end(), Oinv);
            (void)svganim::svgXfInvert(Pinv, P);   // 退化时Pinv=I
            // m = P⁻¹ → Oinv∘P⁻¹ → live∘Oinv∘P⁻¹ → P∘live∘Oinv∘P⁻¹
            float m[6];
            std::copy(Pinv, Pinv + 6, m);
            svganim::svgXfMul(m, Oinv);
            svganim::svgXfMul(m, live);
            svganim::svgXfMul(m, P);
            char buf[128];
            snprintf(buf, sizeof buf, "matrix(%.4f,%.4f,%.4f,%.4f,%.4f,%.4f)",
                     m[0], m[1], m[2], m[3], m[4], m[5]);
            ch.value = buf;
        }
    }
    // (#3390) cx/cy → translate-delta 预转换: 圆位移动画(太阳)不触碰几何
    // (SMIL r呼吸geo轨不冲突), 走既有 transform 合成轨(hit复用原位更新)。
    // 基线取快照attrs(ve.jsElemAttrs), 每帧增量维护当前位(同批 cx+cy 两条
    // 各自合成 translate — 后到者覆盖前者为完整双分量值)。
    if (!changes.empty() && !ve.jsElemAttrs.empty()) {
        for (auto& ch : changes) {
            if (ch.attr != "cx" && ch.attr != "cy") continue;
            if (ve.dynElems.count(ch.id)) continue;          // 动态元素走直存分支
            auto baseIt = ve.jsElemAttrs.find(ch.id);
            if (baseIt == ve.jsElemAttrs.end()) continue;
            double bx = 0, by = 0;                           // SVG默认 cx/cy=0
            auto bxc = baseIt->second.find("cx");
            auto byc = baseIt->second.find("cy");
            if (bxc != baseIt->second.end()) bx = atof(bxc->second.c_str());
            if (byc != baseIt->second.end()) by = atof(byc->second.c_str());
            auto& cur = [&]() -> std::pair<double, double>& {
                auto cit = ve.jsCirclePos.find(ch.id);
                if (cit == ve.jsCirclePos.end())
                    cit = ve.jsCirclePos.emplace(ch.id, std::make_pair(bx, by)).first;
                return cit->second;
            }();
            double nv = atof(ch.value.c_str());
            if (ch.attr == "cx") cur.first = nv; else cur.second = nv;
            double dx = cur.first - bx, dy = cur.second - by;
            char buf[96];
            snprintf(buf, sizeof buf, "translate(%.2f,%.2f)", dx, dy);
            ch.attr = "transform";
            ch.value = buf;
        }
    }
    for (const auto& ch : changes) {
        // (#3390动态渲染) 动态元素(createElementNS)分支: @tag/@parent=创建/挂载通知
        // (插件侧结构性变更, 白名单/合成轨体系不适用); 其余属性全字符串直存
        // (mini-SVG物化渲染输入 — 域内自由, 无白名单), 每变更置脏触发重光栅。
        if (ch.attr == "@tag" || ch.attr == "@parent") {
            auto de = ve.dynElems.find(ch.id);
            if (ch.attr == "@tag") {
                if (de == ve.dynElems.end()) {
                    ViewerVecCacheEntry::DynElem ne;
                    ne.tag = ch.value;
                    ve.dynElems[ch.id] = ne;
                    ve.dynOrder.push_back(ch.id);
                } else
                    de->second.tag = ch.value;
            } else if (de != ve.dynElems.end()) {
                de->second.parent = ch.value;   // 空=脱挂(不可见)
            }
            ve.jsDynDirty = true;
            ve.jsDynTextDirty = true;   // (#3380) 结构变更(创建/挂载/脱挂)罕见 → 文字纹理重烘焙
            continue;
        }
        auto deIt = ve.dynElems.find(ch.id);
        if (deIt != ve.dynElems.end()) {
            if (ch.value.empty())
                deIt->second.attrs.erase(ch.attr);   // removeAttribute(空value)语义
            else
                deIt->second.attrs[ch.attr] = ch.value;
            ve.jsDynDirty = true;
            // (#3380) text元素的任何属性变更(x/y/transform/fill/font-size/textContent/display等)
            // → 文字纹理重烘焙(静定帧消费)。位置/颜色变更同样须触发, 否则移动或变色文字
            // 冻结在旧位置旧颜色(分离前每帧烘入shapes缓冲无此问题)。非text元素属性变更不触发。
            if (deIt->second.tag == "text")
                ve.jsDynTextDirty = true;
            continue;
        }
        // (#3426) 静态祖先组opacity变更(JS setAttribute) → 记录当前值供dyn物化
        // 祖先链乘算(nanosvg不继承组opacity; 星空#stars昼夜显隐根因)。有dyn元素
        // 即置脏触发overlay重光栅(动画路径本每帧重渲, 额外开销可忽略)。
        if (ch.attr == "opacity" && !ve.dynElems.empty()) {
            ve.jsDynParentOp[ch.id] = (float)atof(ch.value.c_str());
            ve.jsDynDirty = true;
        }
        // (#3380) textContent变更 → 更新文字项 + bakeTextItems重烘焙(现有文字机制, 动态文字)。
        // 独立分支增量插入(#3363组级/白名单逻辑之前, 不重构其代码); textContent不走曲线轨道。
        if (ch.attr == "textContent") {
            auto tit = ve.textIdToIdx.find(ch.id);
            if (tit != ve.textIdToIdx.end()) {
                int idx = tit->second;
                if (idx >= 0 && idx < (int)ve.textItems.size()) {
                    ve.textItems[idx].text = ch.value;
                    if (!ve.textRgba.empty() && ve.textCanvasW > 0 && ve.textCanvasH > 0 && render::g_backend) {
                        // (#16366) 按当前烘焙尺度重烘焙(svgBakeTextAtScale统一路径, 保持显示分辨率)
                        svgBakeTextAtScale(ve, ve.textBakeScale > 0.f ? ve.textBakeScale : 1.f,
                                           ve.textCanvasW, ve.textCanvasH);
                    }
                }
            }
            continue;
        }
        // (#3505) 根<svg> playbackRate: JS调节文档时钟倍速(svganim::setSpeed, 与控制面板
        // 倍速同一接口) — SMIL/JS文档时间/rAF时间戳同步缩放, 供内嵌脚本做骑行速度调节。
        if (ch.attr == "playbackRate") {
            double rate = atof(ch.value.c_str());
            if (rate > 0.0) svganim::setSpeed(rate);
            continue;
        }
        static const char* const kJsAttrs[] = {
            "fill", "stroke", "opacity", "fill-opacity", "stroke-opacity",
            "stroke-width", "stroke-dashoffset", "transform",
            "stop-color", "base", "baseFrequency",
            "display", "x1", "y1", "x2", "y2",   // (#3363) display显隐 + line几何
            "cx", "cy", "d", "scale"             // (#3390) 圆位移(转translate轨)/路径d(geo轨)/位移滤镜scale
        };
        if (std::none_of(std::begin(kJsAttrs), std::end(kJsAttrs),
                         [&](const char* a) { return ch.attr == a; })) {
            static std::unordered_set<std::string> s_bypass1;   // 节流: 每(id,attr)一次
            if (s_bypass1.insert(ch.id + "#" + ch.attr).second)
                LOGD("[svgjs] 属性旁路(非显示轨道面): %s#%s\n", ch.id.c_str(), ch.attr.c_str());
            continue;
        }
        // (#3363 stop-color/baseFrequency) defs目标解析: 渐变stop色→fill-g1/g2轨
        // (双端覆盖, 中间stop二分近似); 毛绒"base"→baseFrequency轨。目标=引用该
        // 渐变/filter的曲线(defToCurves链); idToCurve/groupDesc不含defs内元素。
        std::string effAttr = ch.attr;
        const std::vector<int>* defTg = nullptr;
        bool defAttr = false;
        // (#3363) display 显隐: 值域预转换(none/hidden→"0", 其余→"1"), 走通用
        // 轨流程(targetCurves=id/组解析) — applyTarget display 分支消费。
        std::string jsVal = ch.value;
        if (ch.attr == "display")
            jsVal = (ch.value == "none" || ch.value == "hidden") ? "0" : "1";
        // (#3363) line 几何(x1/y1/x2/y2): geoKeys 锚点表通道(#3158 evalTrackGeo
        // 既有替换机制)。局部端点快照(lineL)更新单分量 → lineMat 正变换 → 2 点
        // 画布px 单帧 discrete 轨。applyTarget 值分支无此属性名=空贡献(几何由
        // 锚点替换通道独立生效)。
        if (ch.attr == "x1" || ch.attr == "y1" ||
            ch.attr == "x2" || ch.attr == "y2") {
            auto lit = ve.idToCurve.find(ch.id);
            if (lit == ve.idToCurve.end() || lit->second.empty()) continue;
            int lci = lit->second.front();
            if (lci < 0 || lci >= (int)ve.vd.styles.size() ||
                lci >= (int)ve.vd.anchors.size())
                continue;
            auto& lst = ve.vd.styles[lci];
            if (!lst.isLine) {   // 非 line→path 转换曲线: 旁路(每对一次)
                static std::unordered_set<std::string> s_geoBypass;
                if (s_geoBypass.insert(ch.id + "#" + ch.attr).second)
                    LOGD("[svgjs] line几何旁路(非line转换曲线): %s#%s\n",
                         ch.id.c_str(), ch.attr.c_str());
                continue;
            }
            int lidx = (ch.attr == "x1") ? 0 : (ch.attr == "y1") ? 1
                     : (ch.attr == "x2") ? 2 : 3;
            lst.lineL[lidx] = (float)atof(jsVal.c_str());
            float exy[2][2];
            for (int k = 0; k < 2; k++) {
                float lx = lst.lineL[k * 2], ly = lst.lineL[k * 2 + 1];
                const float* m = lst.lineMat;
                exy[k][0] = m[0] * lx + m[2] * ly + m[4];
                exy[k][1] = m[1] * lx + m[3] * ly + m[5];
            }
            svganim::Track* hit2 = nullptr;
            // (#3363) 单元素单几何轨(固定attribute): x2+y2 连续 setAttribute 共享
            // 一轨(lineL 快照全量正变换), 避免 svgAnimApplyToVectorData 多 geoKey
            // 轨取首生效时旧值轨遮蔽新值轨(x2 水平轨遮蔽 y2 倾斜轨实测)。
            for (auto& tr : ve.jsSynth)
                if (tr.targetId == ch.id && tr.attribute == "fcc-line-geo") { hit2 = &tr; break; }
            if (!hit2) {
                ve.jsSynth.emplace_back();
                hit2 = &ve.jsSynth.back();
                hit2->targetId = ch.id;
                hit2->attribute = "fcc-line-geo";
                hit2->dur = 1e9f;
                hit2->begin = 0.f;
                hit2->repeatCount = 1;
                hit2->keys.resize(1);
                hit2->keys[0].t = 0.f;
                hit2->keys[0].calcMode = 1;   // discrete
                hit2->targetCurves.push_back(lci);
                hit2->geoSubOf.push_back(0);
            }
            hit2->keys[0].value = jsVal;
            hit2->geoKeys.assign(1, std::vector<std::vector<float>>(
                1, std::vector<float>{exy[0][0], exy[0][1], exy[1][0], exy[1][1]}));
            touched = true;
            continue;
        }
        if (ch.attr == "stop-color") {
            auto sit = ve.stopToGrad.find(ch.id);
            if (sit != ve.stopToGrad.end()) {
                // 首末双端机制(fill-g1/g2): 中间stop旁路(观感由首末插值近似)
                if (sit->second.second <= 0.f || sit->second.second >= 1.f) {
                    auto dit = ve.defToCurves.find(sit->second.first);
                    if (dit != ve.defToCurves.end() && !dit->second.empty()) {
                        effAttr = (sit->second.second <= 0.f) ? "fill-g1" : "fill-g2";
                        defTg = &dit->second;
                        defAttr = true;
                    }
                } else {
                    static std::unordered_set<std::string> s_bypassMid;
                    if (s_bypassMid.insert(ch.id + "#" + ch.attr).second)
                        LOGD("[svgjs] 中间stop旁路(首末双端插值近似): %s#%s\n",
                             ch.id.c_str(), ch.attr.c_str());
                    continue;
                }
            }
        } else if (ch.attr == "d") {
            // (#3390) path d 几何形变(腿踏频): d串→flat锚点(画布px)→单帧geoKeys轨
            // (仿line-geo — evalTrackGeo既有锚点替换通道, 点数可变安全)。祖先
            // 静态transform复合(jsElemParent/jsElemAttrs链)与导入光栅坐标一致。
            auto dit0 = ve.idToCurve.find(ch.id);
            if (dit0 == ve.idToCurve.end() || dit0->second.empty()) continue;
            int dci = dit0->second.front();
            if (dci < 0 || dci >= (int)ve.vd.styles.size()) continue;
            float xf[6];
            svganim::svgXfIdentity(xf);
            {
                std::string cur = ch.id;
                int guard = 0;
                while (!cur.empty() && guard++ < 64) {
                    auto aIt = ve.jsElemAttrs.find(cur);
                    if (aIt != ve.jsElemAttrs.end()) {
                        auto tIt = aIt->second.find("transform");
                        if (tIt != aIt->second.end()) {
                            float M[6];
                            if (svganim::svgParseXform(M, tIt->second))
                                svganim::svgXfMul(xf, M);   // m=m∘M: 自身先, 祖先后
                        }
                    }
                    auto pIt = ve.jsElemParent.find(cur);
                    cur = (pIt == ve.jsElemParent.end()) ? std::string() : pIt->second;
                }
            }
            std::vector<float> pts;
            if (!svganim::svgFlattenPathD(jsVal, pts) || pts.size() < 4) continue;
            for (size_t q = 0; q + 1 < pts.size(); q += 2) {
                float x = pts[q], y = pts[q + 1];
                pts[q]     = xf[0] * x + xf[2] * y + xf[4];
                pts[q + 1] = xf[1] * x + xf[3] * y + xf[5];
            }
            svganim::Track* hitD = nullptr;
            for (auto& tr : ve.jsSynth)
                if (tr.targetId == ch.id && tr.attribute == "fcc-d-geo") { hitD = &tr; break; }
            if (!hitD) {
                ve.jsSynth.emplace_back();
                hitD = &ve.jsSynth.back();
                hitD->targetId = ch.id;
                hitD->attribute = "fcc-d-geo";
                hitD->dur = 1e9f;
                hitD->begin = 0.f;
                hitD->repeatCount = 1;
                hitD->keys.resize(1);
                hitD->keys[0].t = 0.f;
                hitD->keys[0].calcMode = 1;   // discrete
                hitD->targetCurves.push_back(dci);
                hitD->geoSubOf.push_back(0);
            }
            hitD->keys[0].value = jsVal;
            hitD->geoKeys.assign(1, std::vector<std::vector<float>>(1, std::move(pts)));
            touched = true;
            continue;
        } else if (ch.attr == "base" || ch.attr == "baseFrequency") {
            effAttr = "baseFrequency";
            auto tit = ve.turbToFilter.find(ch.id);
            if (tit != ve.turbToFilter.end()) {
                auto dit = ve.defToCurves.find(tit->second);
                if (dit != ve.defToCurves.end() && !dit->second.empty()) {
                    defTg = &dit->second;
                    defAttr = true;
                }
            }
        } else if (ch.attr == "scale") {
            // (#3390) feDisplacementMap scale 轨: effAttr改名"furScale"(仿
            // base→baseFrequency模式 — 消除与几何scale歧义: applyTarget的
            // isXform列表含"scale", 不改名则 filter scale 数值被解析成
            // scale(7)几何矩阵 → 组bbox×7飞出RT(gbudbg SKIP铁证))。
            // "furScale"不属transform类 → 数值分支写 ovr.furScale;
            // 目标=引用该 filter 的曲线(dispToFilter链)。
            auto dit2 = ve.dispToFilter.find(ch.id);
            if (dit2 != ve.dispToFilter.end()) {
                auto dit = ve.defToCurves.find(dit2->second);
                if (dit != ve.defToCurves.end() && !dit->second.empty()) {
                    effAttr = "furScale";
                    defTg = &dit->second;
                    defAttr = true;
                }
            }
        }
        svganim::Track* hit = nullptr;
        for (auto& tr : ve.jsSynth)
            if (tr.targetId == ch.id && tr.attribute == effAttr) { hit = &tr; break; }
        if (hit) {
            if (hit->keys.empty()) hit->keys.resize(1);
            hit->keys[0].value = jsVal;   // 原位更新(下帧求值生效; display已预转换)
            touched = true;
            continue;
        }
        auto it = ve.idToCurve.find(ch.id);
        const bool isGroup = (it == ve.idToCurve.end() || it->second.empty());
        if (!defAttr) {   // defs轨(stop-color/base)已定目标, 不走id/组解析
            if (isGroup) {   // (#3363) 组级变更: 展开到后代叶曲线并集
                auto git = ve.groupDesc.find(ch.id);
                if (git == ve.groupDesc.end() || git->second.empty()) {
                    static std::unordered_set<std::string> s_bypass2;   // 节流: 未知id每帧狂刷(sr2 12MB)
                    if (s_bypass2.insert(ch.id + "#" + ch.attr).second)
                        LOGD("[svgjs] 变更无目标曲线: %s#%s\n", ch.id.c_str(), ch.attr.c_str());
                    continue;
                }
                it = git;   // 组后代曲线集作目标
            }
        }
        ve.jsSynth.emplace_back();
        svganim::Track& tr = ve.jsSynth.back();
        tr.targetId = ch.id;
        tr.attribute = effAttr;   // defs映射后生效属性(fill-g1/g2/baseFrequency)
        tr.dur = 1e9f;             // 恒活跃区间 [0, dur) — 文档时间全程覆盖
        tr.begin = 0.f;
        tr.repeatCount = 1;
        tr.keys.resize(1);
        tr.keys[0].t = 0.f;
        tr.keys[0].calcMode = 1;   // discrete
        tr.keys[0].value = jsVal;
        tr.targetCurves = defAttr ? *defTg : it->second;   // defs轨=引用曲线/其余=id/组解析
        tr.jsGroupXf = isGroup && ch.attr == "transform";   // 组transform: 求值序先于叶轨(DOM层级)
        for (int ci : tr.targetCurves)
            if (ci >= 0 && ci < (int)ve.perCurve.size()) {
                if (tr.jsGroupXf) ve.perCurve[ci].insert(ve.perCurve[ci].begin(), &tr);
                else ve.perCurve[ci].push_back(&tr);
            }
        touched = true;
        LOGD("[svgjs] 合成轨道: %s#%s → %zu 曲线%s\n", ch.id.c_str(), effAttr.c_str(),
             tr.targetCurves.size(),
             defAttr ? "(defs引用)" : (isGroup ? "(组级)" : ""));
    }
    if (touched) ve.jsGen = ++s_jsGenClock;
    // (#3390/#3406) 动态元素脏 → 置位jsDynDirty, 物化在渲染点(svgJsDynOverlayFrame:
    // 拼mini-SVG→GPU矢量管线dyn槽 — 区域/文档时间参数在渲染点齐备)。变换轨的
    // jsGen不触发(动态overlay独立于主槽管线)。
}

// ============================================================================
// (#3363交互) SVG JS 事件交互 — 宿主输入 → 命中测试 → 插件 dispatch →
// 脚本回调 → setAttribute 变更回流渲染链(svgJsDrive drain → 槽同步 → 下帧上屏)。
//
// 命中快照: 渲染层循环逐帧维护(视图参数每帧刷新; 层集/摆放指纹变化时重建
// bbox 表值拷贝 — 脱离 ve 生命周期)。实时 transform 自 ve.jsSynth 读取(渲染
// 循环每帧 touch 的 LRU 槽, 事件时刻必存活; 查无时回退静态bbox — 包络含
// 解码烘焙静态transform)。
// 反变换(与 buildCanvasLayerShowMVP 正变换互逆): screen=(fbo/2+viewOff+anchor)
// + Rview·Rlayer·(Sview·Slayer·p), p=mesh[-1,1]映射层矩形/画布可见区域 →
// 逆: 平移撤销→Rview⁻¹→Rlayer⁻¹→÷(showScale·sx/sy)→+模型中心。
// ============================================================================
struct SvgJsHitLayer {
    std::string ctx;                            // 插件上下文键
    uint64_t key = 0;                           // ve键(事件时查活槽取实时transform)
    int canvasW = 0, canvasH = 0;
    float rcx = 0, rcy = 0;                     // MVP模型中心(画布px)
    float layerRot = 0, layerSX = 1, layerSY = 1;
    std::vector<ViewerVecCacheEntry::JsHit> hits;
};
static std::vector<SvgJsHitLayer> s_jsHitLayers;
static std::vector<SvgJsHitLayer> s_jsHitCur;        // 本帧收集器
static uint64_t s_jsHitFp = 0;                       // 层集/摆放指纹(≠=重建表)
static float s_jsHitFboW = 0, s_jsHitFboH = 0, s_jsHitOffX = 0, s_jsHitOffY = 0;
static float s_jsHitRot = 0, s_jsHitScale = 1;
static bool s_jsHitValid = false;

static const ViewerVecCacheEntry* svgJsFindVe(uint64_t key) {
    for (auto& e : s_vsaSlots)
        if (e.key == key) return &e;
    return nullptr;
}

// 元素命中: 静态bbox(画布px) ∪ jsSynth 实时transform(与渲染同一矩阵应用于
// 已烘焙锚点 — 命中所见即所得)
static bool svgJsHitRect(const ViewerVecCacheEntry* ve, const ViewerVecCacheEntry::JsHit& h,
                         int canvasW, int canvasH, float qx, float qy) {
    float x0 = h.x0 * (float)canvasW, y0 = h.y0 * (float)canvasH;
    float x1 = h.x1 * (float)canvasW, y1 = h.y1 * (float)canvasH;
    if (ve) {
        for (const auto& tr : ve->jsSynth) {
            if (tr.targetId != h.id || tr.attribute != "transform") continue;
            if (!tr.keys.empty()) {
                float m[6];
                if (svganim::parseXformMatrix(tr.keys[0].value, m)) {
                    float cxs[4] = {x0, x1, x1, x0}, cys[4] = {y0, y0, y1, y1};
                    float nx0 = 1e30f, ny0 = 1e30f, nx1 = -1e30f, ny1 = -1e30f;
                    for (int i = 0; i < 4; i++) {
                        float tx = m[0] * cxs[i] + m[2] * cys[i] + m[4];
                        float ty = m[1] * cxs[i] + m[3] * cys[i] + m[5];
                        nx0 = std::min(nx0, tx); ny0 = std::min(ny0, ty);
                        nx1 = std::max(nx1, tx); ny1 = std::max(ny1, ty);
                    }
                    x0 = nx0; y0 = ny0; x1 = nx1; y1 = ny1;
                }
            }
            break;   // (id,transform) 合成轨唯一
        }
    }
    return qx >= x0 && qx <= x1 && qy >= y0 && qy <= y1;
}

// (#3390动态渲染) 动态元素活值bbox: 从 ve.dynElems 实时状态计算(用户单位leaf
// bbox → 自身transform+动态父链+静态祖先链复合 → 画布px → 归一化)。命中即
// 所见即所得 — 移动中的滑杆knob/按钮bbox事件时刻为准(快照表仅登记存在+深度)。
// 返回 false=该元素不可命中(display=none剪枝已在收集侧; g/path无leaf bbox)。
static bool svgJsDynBBox(const ViewerVecCacheEntry& ve, const std::string& id,
                         float outN[4]) {
    auto de = ve.dynElems.find(id);
    if (de == ve.dynElems.end()) return false;
    const auto& e = de->second;
    const auto A = [&](const char* k, float def) -> float {
        auto it = e.attrs.find(k);
        return it != e.attrs.end() ? (float)atof(it->second.c_str()) : def;
    };
    float x0, y0, x1, y1;
    if (e.tag == "circle") {
        float cx = A("cx", 0), cy = A("cy", 0), r = A("r", 0);
        x0 = cx - r; y0 = cy - r; x1 = cx + r; y1 = cy + r;
    } else if (e.tag == "rect") {
        x0 = A("x", 0); y0 = A("y", 0);
        x1 = x0 + A("width", 0); y1 = y0 + A("height", 0);
    } else if (e.tag == "line") {
        x0 = std::min(A("x1", 0), A("x2", 0)); y0 = std::min(A("y1", 0), A("y2", 0));
        x1 = std::max(A("x1", 0), A("x2", 0)); y1 = std::max(A("y1", 0), A("y2", 0));
    } else if (e.tag == "text") {
        float fs = A("font-size", 16);
        if (fs <= 0.f) fs = 16.f;
        float tx = A("x", 0), ty = A("y", 0);
        auto tit = e.attrs.find("textContent");
        float tw = (tit != e.attrs.end()) ? 0.62f * fs * (float)tit->second.size() : 0.f;
        auto an = e.attrs.find("text-anchor");
        if (an != e.attrs.end() && an->second == "middle") tx -= tw * 0.5f;
        else if (an != e.attrs.end() && an->second == "end") tx -= tw;
        x0 = tx; y0 = ty - 0.8f * fs; x1 = tx + tw; y1 = ty + 0.25f * fs;
    } else {
        return false;   // g/path等: 无leaf bbox(命中经子叶)
    }
    // transform复合: 自身transform + 动态/静态父链(先自身后祖先 — DOM语义)
    float xf[6];
    svganim::svgXfIdentity(xf);
    auto applyOf = [&](const std::map<std::string, std::string>& attrs) {
        auto tIt = attrs.find("transform");
        if (tIt != attrs.end()) {
            float M[6];
            if (svganim::svgParseXform(M, tIt->second)) svganim::svgXfMul(xf, M);
        }
    };
    applyOf(e.attrs);
    std::string cur = e.parent;
    int guard = 0;
    while (!cur.empty() && cur != "@root" && guard++ < 64) {
        auto aIt = ve.jsElemAttrs.find(cur);
        if (aIt != ve.jsElemAttrs.end()) applyOf(aIt->second);
        auto pIt = ve.jsElemParent.find(cur);
        cur = (pIt == ve.jsElemParent.end()) ? std::string() : pIt->second;
    }
    const float cxs[4] = {x0, x1, x1, x0}, cys[4] = {y0, y0, y1, y1};
    float bx0 = 1e30f, by0 = 1e30f, bx1 = -1e30f, by1 = -1e30f;
    for (int k = 0; k < 4; k++) {
        float px = xf[0] * cxs[k] + xf[2] * cys[k] + xf[4];
        float py = xf[1] * cxs[k] + xf[3] * cys[k] + xf[5];
        bx0 = std::min(bx0, px); by0 = std::min(by0, py);
        bx1 = std::max(bx1, px); by1 = std::max(by1, py);
    }
    if (ve.jsDynW <= 0 || ve.jsDynH <= 0) return false;
    outN[0] = bx0 / (float)ve.jsDynW; outN[1] = by0 / (float)ve.jsDynH;
    outN[2] = bx1 / (float)ve.jsDynW; outN[3] = by1 / (float)ve.jsDynH;
    return true;
}

// 动态元素命中登记(每帧, 层循环调用): 存在+深度入表(值为快照占位 — 事件时
// svgJsDynBBox活值判定); depth=父链深+1(越深越内层, 与静态hits同消费口径)。
static void svgJsCollectDynHits(const ViewerVecCacheEntry& ve,
                                std::vector<ViewerVecCacheEntry::JsHit>& out) {
    for (const auto& id : ve.dynOrder) {
        auto de = ve.dynElems.find(id);
        if (de == ve.dynElems.end()) continue;
        const auto& e = de->second;
        if (svgJsDynHidden(ve, id)) continue;
        {   auto it = e.attrs.find("pointer-events");
            if (it != e.attrs.end() && it->second == "none") continue; }
        ViewerVecCacheEntry::JsHit h;
        h.id = id;
        float bb[4];
        if (!svgJsDynBBox(ve, id, bb)) continue;
        h.x0 = bb[0]; h.y0 = bb[1]; h.x1 = bb[2]; h.y1 = bb[3];
        int depth = 1;
        std::string cur = e.parent;
        int guard = 0;
        while (!cur.empty() && cur != "@root" && guard++ < 64) {
            depth++;
            auto pIt = ve.jsElemParent.find(cur);
            if (pIt == ve.jsElemParent.end()) break;
            cur = pIt->second;
        }
        h.depth = depth;
        out.push_back(std::move(h));
    }
}

// 动态元素活值命中判定(事件时刻): 表项深度 + 活值bbox
// (#3390根修) svgJsDynBBox 返回**归一化域**(outN=px/jsDynW), 静态表消费端
// svgJsHitRect 有 ×canvasW 换算 — 动态端漏乘: qx(画布px, 如 411) vs
// bb(0.29..0.34) 恒 false → 按钮全命中失败(pedbg hit=panel 铁证)。
static bool svgJsDynHitRectLive(const ViewerVecCacheEntry& ve,
                                 const ViewerVecCacheEntry::JsHit& h,
                                 float qx, float qy) {
    float bb[4];
    if (!svgJsDynBBox(ve, h.id, bb)) return false;
    const float cw = (float)ve.jsDynW, ch = (float)ve.jsDynH;
    return qx >= bb[0] * cw && qx <= bb[2] * cw &&
           qy >= bb[1] * ch && qy <= bb[3] * ch;
}

// (#3390 UI优先) 按下点命中SVG**动态交互元素**(JS createElementNS的滑杆/按钮) —
// 导出给 input_handler 的图片拖动启动判定: UI控件上的按下不启动视图pan
// (滑杆拖动与图片拖动冲突, 风主令: UI操作优先)。静态元素(松鼠/树等装饰,
// 无交互语义)不阻 pan — 图片拖动照常。
static std::pair<std::string, std::string> s_jsDown;   // ctx → 按下元素id(click配对/隐式捕获)
static bool s_jsDownDyn = false;                       // 按下元素是动态元素(UI控件)
namespace svgjs {
bool pointerCaptured() { return s_jsDownDyn; }
}  // namespace svgjs

// 指针事件处理(订阅回调, 主线程): 反变换→逐层命中(层序倒序=顶层优先, 层内
// 绘制序末位=元素 topmost)→按类型派发。坐标语义=SVG画布px(clientX/clientY)。
// click=down/up 同元素配对; dblclick=inputcore 双击语义事件(detail=2);
// hover 变迁发 mouseout/mouseleave→mouseover/mouseenter(跨层转换=旧层出+新层进)。
static void svgJsPointerEvent(const inputcore::Event& ev) {
    if (!s_jsHitValid || s_jsHitLayers.empty()) return;
    if (ev.type != inputcore::EvType::PointerMove &&
        ev.type != inputcore::EvType::PointerDown &&
        ev.type != inputcore::EvType::PointerUp &&
        ev.type != inputcore::EvType::DoubleClick)
        return;
    if (editor::isEditorActive()) return;           // 编辑模式输入归编辑器
    if (ImGui::GetIO().WantCaptureMouse) return;    // UI面板栈在顶: 不穿透
    static std::map<std::string, std::string> s_jsHover;    // ctx → hover元素id
    // (#3390) 隐式指针捕获: 按下落在元素上时, 拖动属于元素手势(滑杆拖拽) —
    // move/up 持续派发给按下目标(浏览器 pointer capture 语义)。捕获期豁免
    // 拖动手势护栏(否则按下移动即被吞, 滑杆永不响应)。
    const bool captured = !s_jsDown.first.empty() && !s_jsDown.second.empty();
    // 拖动手势期(平移/缩放视图)不派发元素事件(浏览器同口径: 拖动≠点击)
    if (!captured &&
        (inputcore::drag(VK_LBUTTON).down || inputcore::drag(VK_RBUTTON).down ||
         inputcore::drag(VK_MBUTTON).down))
        return;
    const float PI = kPi;
    const SvgJsHitLayer* hl = nullptr;
    const ViewerVecCacheEntry::JsHit* hit = nullptr;
    float qx = 0, qy = 0;
    for (auto it = s_jsHitLayers.rbegin(); it != s_jsHitLayers.rend(); ++it) {
        float dx = ev.x - (s_jsHitFboW * 0.5f + s_jsHitOffX);
        float dy = ev.y - (s_jsHitFboH * 0.5f + s_jsHitOffY);
        float vr = s_jsHitRot * PI / 180.f;
        float cv = std::cos(vr), sv = std::sin(vr);
        float ux = cv * dx + sv * dy, uy = -sv * dx + cv * dy;    // Rview⁻¹
        float wx = ux, wy = uy;
        if (std::abs(it->layerRot) > 0.01f) {                     // Rlayer⁻¹
            float lr = -it->layerRot * PI / 180.f;
            float cl = std::cos(lr), sl = std::sin(lr);
            wx = cl * ux + sl * uy;
            wy = -sl * ux + cl * uy;
        }
        qx = it->rcx + wx / (s_jsHitScale * it->layerSX);
        qy = it->rcy + wy / (s_jsHitScale * it->layerSY);
        const ViewerVecCacheEntry* ve = svgJsFindVe(it->key);
        const ViewerVecCacheEntry::JsHit* cand = nullptr;
        int candDepth = -1;
        // (#3363+/−) 同区多命中取最深嵌套(DOM最内层); 同深取后遍历(绘制序topmost)。
        // (#3390) 动态元素id走活值bbox(移动中的滑杆所见即所得)。
        for (const auto& h : it->hits) {
            bool inHit = (ve && ve->dynElems.count(h.id))
                             ? svgJsDynHitRectLive(*ve, h, qx, qy)
                             : svgJsHitRect(ve, h, it->canvasW, it->canvasH, qx, qy);
            if (inHit && h.depth >= candDepth) {
                cand = &h;
                candDepth = h.depth;
            }
        }
        if (cand) { hl = &*it; hit = cand; break; }
    }
    int button = 0;
    if (ev.code == VK_MBUTTON) button = 1;
    else if (ev.code == VK_RBUTTON) button = 2;
    auto dispatch = [&](const std::string& ctx, const std::string& targetId,
                        const char* type, int btn, int detail) {
        js::dispatchSvgEvent(ctx, targetId, type, (double)qx, (double)qy, btn, detail);
    };
    if (ev.type == inputcore::EvType::DoubleClick) {
        if (hit) dispatch(hl->ctx, hit->id, "dblclick", button, 2);
        return;
    }
    if (ev.type == inputcore::EvType::PointerMove) {
        if (captured) {
            // (#3390) 隐式捕获: move持续路由到按下目标(指针移出元素也派发)
            dispatch(s_jsDown.first, s_jsDown.second, "pointermove", button, 1);
            dispatch(s_jsDown.first, s_jsDown.second, "mousemove", button, 1);
            return;
        }
        std::string curCtx = hl ? hl->ctx : std::string();
        std::string curId = hit ? hit->id : std::string();
        for (auto it2 = s_jsHover.begin(); it2 != s_jsHover.end();) {
            if (!curId.empty() && it2->first == curCtx && it2->second == curId) {
                ++it2;
                continue;
            }
            dispatch(it2->first, it2->second, "mouseout", 0, 1);    // 离开旧hover
            dispatch(it2->first, it2->second, "mouseleave", 0, 1);
            it2 = s_jsHover.erase(it2);
        }
        if (hit) {
            if (s_jsHover.find(curCtx) == s_jsHover.end()) {   // 新进(含跨层)
                dispatch(curCtx, curId, "mouseover", 0, 1);
                dispatch(curCtx, curId, "mouseenter", 0, 1);
            }
            s_jsHover[curCtx] = curId;
            dispatch(curCtx, curId, "pointermove", button, 1);   // (#3390) pointer系列
            dispatch(curCtx, curId, "mousemove", button, 1);
        }
        return;
    }
    if (ev.type == inputcore::EvType::PointerDown) {
        s_jsDown = hit ? std::make_pair(hl->ctx, hit->id)
                       : std::make_pair(std::string(), std::string());
        s_jsDownDyn = false;
        if (hit) {
            // (#3390 UI优先) 动态元素(JS createElementNS=UI控件: 滑杆/按钮)
            // 才阻止图片拖动 — 静态元素(松鼠/树/道路装饰, 无交互语义)不阻pan
            const ViewerVecCacheEntry* ve = svgJsFindVe(hl->key);
            s_jsDownDyn = ve && ve->dynElems.count(hit->id) != 0;
            dispatch(hl->ctx, hit->id, "pointerdown", button, 1);   // (#3390) pointer系列
            dispatch(hl->ctx, hit->id, "mousedown", button, 1);
        }
        return;
    }
    // PointerUp: pointerup/mouseup + 同元素按下配对 → click。
    // (#3390) 捕获期路由到按下目标(指针移出元素释放仍有up/click — 滑杆结束拖拽)。
    const std::string upCtx = captured ? s_jsDown.first : (hit ? hl->ctx : std::string());
    const std::string upId = captured ? s_jsDown.second : (hit ? hit->id : std::string());
    if (!upId.empty()) {
        dispatch(upCtx, upId, "pointerup", button, 1);
        dispatch(upCtx, upId, "mouseup", button, 1);
        if (s_jsDown.first == upCtx && s_jsDown.second == upId)
            dispatch(upCtx, upId, "click", button, 1);
    }
    s_jsDown = std::make_pair(std::string(), std::string());
    s_jsDownDyn = false;
}

// 输入订阅懒注册(一次; 渲染层循环首帧触发): frameBegin 主线程回调旁路观察
static void svgJsEnsureSubscribed() {
    static bool s_sub = false;
    if (s_sub) return;
    s_sub = true;
    inputcore::subscribe("svgjs", [](const inputcore::Event& ev) -> bool {
        svgJsPointerEvent(ev);
        return false;   // 不消费: 手势/其他订阅者照常
    });
}

// .fcc矢量线框层条目 → VectorCurveData(锚点串+样式串; 有效性判据与编辑器统一)
// (#14519) 锚点压力第3值与prSz/prOp与编辑器加载链同口径(看图模式压感笔画
// 渲染与编辑模式一致 — 断链=看图恒满压/压感开关失效)
static bool viewerVectorData(const fcp::FcpLayerRaw& l, editor::VectorCurveData& vd) {
    std::vector<std::vector<std::pair<float, float>>> pa;
    std::vector<char> pr, pi, po;
    std::vector<std::string> ptoks;   // A2(#2859): 内嵌样式token
    std::vector<std::vector<float>> ppress;   // (#14519) 锚点压力
    std::vector<std::string> psrc;            // (#3042) D token SVG原文(动画内嵌解析/基础值)
    fcp::parseFccCurvesAttr(l.curves, pa, pr, pi, &po, &ptoks, &ppress, &psrc);
    if (pa.empty()) return false;
    {   // (#3158 诊断, 一次性) 段数/有效曲线数/skip 数(vd 丢失曲线定位)
        static int s_diagOnce = 0;
        int built = 0;
        for (size_t ci = 0; ci < pa.size(); ci++) {
            bool opc = (ci < po.size()) && po[ci];
            if (pa[ci].size() >= (opc ? 2u : 3u)) built++;
        }
        if (s_diagOnce < 4) {
            s_diagOnce++;
            LOGD("[svganim] vd诊断: 段=%zu 有效=%zu skip=%zu (open标记=%zu)\n",
                     pa.size(), (size_t)built, pa.size() - built, po.size());
        }
    }
    std::vector<fcp::FcpVectorStyle> vs;
    fcp::parseFccVStyleAttr(l.vstyles, vs);
    size_t lastKept = (size_t)-1;   // (#3182⑤) 上一幸存载体段序(sibling 链断防御)
    for (size_t ci = 0; ci < pa.size(); ci++) {
        bool opc = (ci < po.size()) && po[ci];
        if (pa[ci].size() < (opc ? 2 : 3)) continue;   // 闭合≥3 / 非闭合≥2
        std::vector<editor::Layer::CurvePt> cps;
        cps.reserve(pa[ci].size());
        for (size_t k = 0; k < pa[ci].size(); k++) {
            float ppr = (ci < ppress.size() && k < ppress[ci].size())
                            ? ppress[ci][k] : 1.f;
            cps.push_back({pa[ci][k].first, pa[ci][k].second, ppr});
        }
        vd.anchors.push_back(std::move(cps));
        vd.isRect.push_back(ci < pr.size() ? pr[ci] : 0);
        vd.isOpen.push_back(ci < po.size() ? po[ci] : 0);
        vd.isInverted.push_back(ci < pi.size() ? pi[ci] : 0);   // (#2852) 反相线框
        // A2(#2859): token优先(每曲线携带自己的样式), 无token/解码失败
        // 回退fcc_vstyle位置配对(旧档)
        fcp::FcpVectorStyle fv;
        bool tokOk = ci < ptoks.size() && !ptoks[ci].empty() &&
                     fcp::decodeVStyleToken(ptoks[ci], fv);
        if (!tokOk && ci < vs.size()) fv = vs[ci];
        editor::Layer::VectorStyle st;
        st.size = fv.size; st.hardness = fv.hardness; st.opacity = fv.opacity;
        st.shape = fv.shape; st.gradFill = (fv.fill != 0);
        memcpy(st.color, fv.line, 4);
        memcpy(st.gc1, fv.c1, 4); memcpy(st.gc2, fv.c2, 4);
        st.gx1 = fv.p[0]; st.gy1 = fv.p[1]; st.gx2 = fv.p[2]; st.gy2 = fv.p[3];
        st.gradMode = fv.mode;   // (#2858) 渐变模式
        st.prSz = fv.prSz != 0;  // (#14519) 压感调制(与编辑器加载同口径)
        st.prOp = fv.prOp != 0;
        // (#3040) SVG旁路字段透传(与editorLoadSvgVector逐字段同口径): 此前看图
        // 显示链丢失旁路 → 多stop/spread/焦点/paint-order/fill-rule/dash/cap/join
        // 全部退化为双端实线旧观感。
        st.svg = fv.svg; st.sibling = fv.sibling;
        // (#3182⑤) sibling 链断防御: sibling=1 语义=与载体前段同 shape; 前段被
        // skip 时链已断 → 升级为组首(0), 防止本 shape 曲线并入前组错用样式
        // (实测: line 零面积 fill 拆分被过滤后, 中线黄 dash 样式污染速度线白带)。
        if (st.sibling == 1 && lastKept != (size_t)-1 && lastKept + 1 != ci)
            st.sibling = 0;
        st.fillRule = fv.fillRule; st.cap = fv.cap; st.join = fv.join;
        st.miter = fv.miter; st.paintOrder = fv.paintOrder; st.spread = fv.spread;
        st.fx = fv.fx; st.fy = fv.fy;
        st.nstops = fv.nstops;
        memcpy(st.stopPos, fv.stopPos, sizeof(st.stopPos));
        memcpy(st.stopCol, fv.stopCol, sizeof(st.stopCol));
        st.snstops = fv.snstops;
        memcpy(st.sstopPos, fv.sstopPos, sizeof(st.sstopPos));
        memcpy(st.sstopCol, fv.sstopCol, sizeof(st.sstopCol));
        memcpy(st.sgx, fv.sgx, sizeof(st.sgx));
        st.smode = fv.smode;
        st.dashCount = fv.dashCount; st.dashOff = fv.dashOff;
        memcpy(st.dash, fv.dash, sizeof(st.dash));
        st.glowSigma = fv.glowSigma;   // (#3182④) 辉光σ透传(看图链)
        st.furScale = fv.furScale;     // (#3182①) 毛绒参数透传(看图链)
        st.furFreq = fv.furFreq;
        st.furOct = fv.furOct;         // (#3196) numOctaves透传
        st.furSeed = fv.furSeed;       // (#3199) seed透传
        st.shadowSigma = fv.shadowSigma;   // (#3199) feDropShadow组投影透传(看图链)
        st.shadowDx = fv.shadowDx;
        st.shadowDy = fv.shadowDy;
        memcpy(st.shadowCol, fv.shadowCol, 4);
        st.shadowGroup = fv.shadowGroup;
        // (#3042) SVG 原文透传(与 editorLoadSvgVector 同口径): 内嵌动画自解析、
        // opacity 系基础值除权、id 目标匹配的唯一来源
        if (ci < psrc.size() && !psrc[ci].empty()) {
            std::string sx;
            if (fcp::decodeSvgSrcToken(psrc[ci], sx)) st.srcXml = std::move(sx);
        }
        vd.styles.push_back(st);
        lastKept = ci;   // (#3182⑤) 链跟踪
    }
    return !vd.anchors.empty();
}

// (#2878) 看图侧缓存键已统一到 editor::vectorCurveDataSignature(渲染输入
// 规范哈希) ^ editor::regionMixKey — 旧viewerVecContentSig(字符串哈希)与
// 编辑侧layerVectorSignature(字段哈希)两套键值域不同=跨模式永不命中, 已删。

// (#3405) 看图侧矢量帧动画装载状态(原为drawViewerVectorOverlay函数内static,
// 提升文件级: 切换文档时clearVectorFrameAnim()从内存销毁——防动画面板残留
// +旧帧画面重叠)
static struct { uint64_t key = 0; bool anim = false; editor::EditorContext ctx;
                std::map<editor::Layer*, std::vector<svganim::Track>> tracks;
                std::map<const editor::Layer*, int> rawOf; } s_vfa;

void clearVectorFrameAnim() {      // (#3405) 切换文档: 从内存销毁矢量帧动画上下文
    s_vfa.key = 0;                 // 键归零: 同文档重载必走键变重建(时钟归零+帧表重登)
    s_vfa.anim = false;
    s_vfa.tracks.clear();          // 旧文档层轨道表(Layer*键随ctx销毁而失效)
    s_vfa.rawOf.clear();
    s_vfa.ctx.clearLayersForDocument();  // (#2745惯例)RAII释放旧层集+SVG动画轨道
    svganim::deactivate();         // 面板判定(hasFrameAnim||active)立即失效→面板关闭
}

// 图片绘制之后的矢量叠加(栈序=图层序; 显示口径与编辑模式同参同果)
// gestureActive=任意视图动画(缩放/拖动平移/旋转/Alt平移): 动画期区域量化到
// 固定网格→sig稳定零重渲(拖动平移旧版只看zoomAnimating → 视口四角逐帧亚
// 像素变化→sig逐帧变→RT逐帧重建churn); 静定后精确区域一次性重建
// (#2878十一轮·彻底统一) warpMvp=主图mvp时走mesh变形载体(g_mesh+deform,
// 矢量随布料与图内容逐位对齐), RT/MVP/区域/签名与平面quad**完全同口径** →
// 同一sig命中同一张RT(旧版WARP整画布独立RT+主图mvp阴影拉伸=第4种效果根源);
// warpPadX/Y=主图阴影pad(uvRect复合映射用, PS pad传0)
static void drawViewerVectorOverlay(const fcp::FcpLayerSet& ls, int fboW, int fboH,
                                    float showScale, float targetRatio, bool gestureActive,
                                    float viewRot, float viewOffX, float viewOffY,
                                    render::Mat4* warpMvp = nullptr,
                                    float warpPadX = 0.f, float warpPadY = 0.f) {
    auto* B = render::g_backend;
    if (!B || ls.canvasW <= 0 || ls.canvasH <= 0) return;
    const float ss = editor::vectorDisplaySuperSample(targetRatio, ls.canvasW, ls.canvasH,
                                                      gestureActive, 0);
    // (#16366风主#16397) 缩放静定检测: 仅showScale稳定≥100ms(无尺寸变化)才允许文字重烘焙,
    // 避免缩放动画期每帧重烘焙卡顿。全局缩放状态(动画影响所有层), 本函数每帧调用一次。
    static double s_settleLastT = -1e9;
    static float s_settleLastScale = -1.f;
    const double nowT = std::chrono::duration<double>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    if (s_settleLastScale < 0.f || std::abs(showScale - s_settleLastScale) > 1e-4f) {
        s_settleLastScale = showScale;
        s_settleLastT = nowT;
    }
    const bool zoomSettled = (nowT - s_settleLastT) >= 0.1;
    // (#2878风主令·四模式渲染统一) 换代清理+RT缓存全部移交进程级共享缓存
    // (editor::ensureVectorDisplayRTShared): 与编辑模式/WARP同一张RT
    // (同内容同区域键) → 所有模式渲染结果逐位一致; 旧s_slots独立缓存废除
    editor::vectorDisplayCacheReset(ls.fp, ls.canvasW, ls.canvasH);
    // 显示载体: mesh变形路径=g_mesh(deform buffer保持主图renderMesh后的
    // 全局状态=矢量随布料扭曲与图内容同步); 平面路径=编辑器quad+清deform。
    // 其余(RT/区域/MVP数学/签名/采样)四模式完全同一。
    const bool meshCarrier = (warpMvp != nullptr);
    render::MeshHandle mesh;
    if (meshCarrier) {
        mesh = g_mesh;
    } else {
        editor::initEditorMesh();
        mesh = editor::g_editorMesh;
        if (mesh == render::INVALID_MESH) mesh = g_mesh;
        B->setDeformBuffer(nullptr, 0);
    }
    B->setBlendMode(0);
    // 缩放到位/半整数倍=点对点最近邻(文字烘焙RT与编辑模式同一过滤判据);
    // (#3404) 曲线RT密度恒≥2×: 曲线quad恒线性(下采样=AA, 1:1=原值无损),
    // 在drawVectorLayerQuad调用处局部切换, 文字quad与本行默认维持原判据
    const float halfStep = std::round(showScale * 2.f) * 0.5f;
    const bool nearestByScale = showScale >= 1.0f ||
                                std::abs(showScale - halfStep) < 0.01f;
    B->setNearestFilter(nearestByScale);
    // (#3085 F11 统一链) .fcc 矢量帧动画 = **复用编辑播放装载求值链同一份代码**:
    // editorBuildFrameAnimCtx(轻量 ctx, 无像素) → editorFrameAnimTracks(轨道,
    // svgFrameDiffTracks 内核) → ensureSvgAnimVectorDisplay(t=docTime)。
    // 时钟: setActive→主循环 advanceClock→docTime; 只渲染素材宿主层(编辑播放同构,
    // 非宿主帧画面由轨道求值表达), 独立通道不走下方静态层循环。
    const uint64_t vfaKey = ls.sig ^ (ls.gen * 104729ull);
    if (vfaKey != s_vfa.key) {
        s_vfa.key = vfaKey;
        s_vfa.tracks.clear();
        s_vfa.rawOf.clear();
        s_vfa.anim = false;
        if (editor::editorBuildFrameAnimCtx(ls, s_vfa.ctx, s_vfa.rawOf)) {
            s_vfa.tracks = editor::editorFrameAnimTracks(s_vfa.ctx);
            s_vfa.anim = !s_vfa.tracks.empty();
            dbgPrint("[fcp#3085] 矢量帧动画统一链: 矢量帧层=%zu 宿主轨道集=%zu 画布=%dx%d\n",
                     s_vfa.rawOf.size(), s_vfa.tracks.size(), ls.canvasW, ls.canvasH);
        } else {
            s_vfa.anim = false;
        }
        // (#3085 F11) 一轮时长/帧时刻登记 → 看图控制面板(Kind=VecFrame)seek/步进
        if (s_vfa.anim) {
            const std::vector<float> durs = s_vfa.ctx.animFrameDurations();
            std::vector<double> tk;
            double acc = 0.0;
            for (float d : durs) { tk.push_back(acc); acc += (d > 0.f ? d : 1.0 / 12.0); }
            svganim::registerFrameAnim(acc, tk);
        } else {
            svganim::registerFrameAnim(0.0, std::vector<double>());
        }
    }
    if (s_vfa.anim) svganim::setActive(vfaKey, true);   // 键变=换文档时钟归零
    // (#3363交互) 输入订阅懒注册 + 本帧命中快照收集器复位
    svgJsEnsureSubscribed();
    s_jsHitCur.clear();
    // (#3085 F11) 宿主层渲染延后到静态循环之后调用: 公共背景矢量层先画 →
    // 帧动画素材在其上(与 .fcc 栈序 bottom-up 遮盖次序一致)。
    auto drawFrameAnimHosts = [&]() {
        if (!s_vfa.anim) return;
        const double tSvg = svganim::docTime();
        const float rs2 = editor::vectorDisplayRasterScale(ss, showScale);
        for (auto& kv : s_vfa.tracks) {
            editor::Layer* hl = kv.first;
            auto itR = s_vfa.rawOf.find(hl);
            if (itR == s_vfa.rawOf.end()) continue;
            const auto& l = ls.layers[itR->second];
            if (!l.visible || l.opacity <= 0.f || l.w <= 0 || l.h <= 0) continue;
            editor::VectorDisplayRegion reg;
            bool quadRegion = false;
            // (#3318) 图层有旋转/缩放变换时禁用画布对齐quadRegion快路径(该路径
            // drawVectorLayerQuad硬编码rot=0/scale=1丢弃变换) — 走全层路径应用变换
            const bool hasXf = std::abs(hl->rotation) > 0.01f ||
                               std::abs(hl->scaleX - 1.f) > 0.001f ||
                               std::abs(hl->scaleY - 1.f) > 0.001f;
            const bool aligned2 = !hasXf && (l.w == ls.canvasW && l.h == ls.canvasH &&
                                   l.offX == 0 && l.offY == 0);
            if (aligned2) {
                if (!editor::vectorDisplayRegion(ls.canvasW, ls.canvasH, rs2, viewRot,
                                                 viewOffX, viewOffY, fboW, fboH, reg,
                                                 showScale, gestureActive))
                    continue;   // 画布完全移出视口
                quadRegion = true;
            } else {
                const float sc = editor::clampFullCanvasScale(rs2, ls.canvasW, ls.canvasH);
                reg.x0 = 0.f; reg.y0 = 0.f;
                reg.x1 = (float)ls.canvasW; reg.y1 = (float)ls.canvasH;
                reg.rasterScale = sc;
                reg.W = (int)std::lround(ls.canvasW * (double)sc);
                reg.H = (int)std::lround(ls.canvasH * (double)sc);
                if (reg.W <= 0 || reg.H <= 0) continue;
            }
            // (#3318) allowHand=true: 统一链轨道=编辑器合成帧差异轨道
            // (svgFrameDiffTracks内核, 宿主层可为手绘帧层), 与编辑播放装载态
            // (editor.cpp播放链)同参一致 — 漏传则手绘矢量层(fcc_curves无srcXml)
            // 在ensureSvgAnimVectorDisplay内被svgOrigin守卫旁路回静态纹理
            // =看图模式矢量帧动画冻结(风主#16251"完全不动"根因)。
            uint32_t tex = editor::ensureSvgAnimVectorDisplay(
                *hl, ls.canvasW, ls.canvasH, reg, kv.second, tSvg, true);
            if (!tex) continue;
            float ur[4]; const float* uvRect = nullptr;
            if (meshCarrier && quadRegion && reg.W > 0 && reg.H > 0) {
                const float kx = (float)ls.canvasW * reg.rasterScale / (float)reg.W;
                const float ky = (float)ls.canvasH * reg.rasterScale / (float)reg.H;
                const float ix = 1.f / std::max(1.f - 2.f * warpPadX, 0.0001f);
                const float iy = 1.f / std::max(1.f - 2.f * warpPadY, 0.0001f);
                ur[0] = kx * ix;
                ur[1] = ky * iy;
                ur[2] = -(warpPadX * kx * ix + reg.x0 * reg.rasterScale / (float)reg.W);
                ur[3] = -(warpPadY * ky * iy + reg.y0 * reg.rasterScale / (float)reg.H);
                uvRect = ur;
            }
        // (#3404) 曲线RT密度≥2×: 恒线性(下采样=AA, 1:1=原值无损)
        B->setNearestFilter(false);
        editor::drawVectorLayerQuad(
            (render::TexHandle)tex, ls.canvasW, ls.canvasH, reg, quadRegion,
            fboW, fboH, showScale, viewRot, viewOffX, viewOffY,
            (float)l.w, (float)l.h, (float)l.offX, (float)l.offY,
            l.rotation, l.scaleX, l.scaleY,   // (#3318) 图层变换(旋转/缩放)应用
            mesh, warpMvp, uvRect, l.opacity);
        B->setNearestFilter(nearestByScale);
        }
    };
    const fcp::FcpCurGroups curG = fcp::fcpStaticCurGroups(ls.layers);
    // (#3092) 文档时钟激活键: 任一矢量层含轨道 → 以该层内容键激活(旧逐层
    // setActive 最后层覆盖=多层文档最后无动画层把时钟覆盖停走)
    uint64_t svgActiveKey = 0;
    bool svgActiveAny = false;
    double svgActiveDur = 0.0;   // (#3282) SMIL/CSS 一轮时长(各动画层取最大)
    for (const auto& l : ls.layers) {   // bottom-up(与编辑模式同一遮盖次序)
        // (#15159-3风主令) 动画标记关闭的帧组层: 不参与任何渲染(与compositeFcp同口径)
        if (!l.isAnimationFrame && l.animFrameIdx >= 0) continue;
        // (#3085 F11 统一链) 帧矢量层已由上方统一链逐帧求值渲染, 静态循环不得再画
        // (双画=残影); 非帧矢量层(公共背景)照常。
        if (s_vfa.anim && l.isAnimationFrame) continue;
        if (fcp::fcpStaticOtherGroup(l, curG)) continue;   // (#15235) 其他帧/页面不处理
        if (!l.visible || l.opacity <= 0.f || l.w <= 0 || l.h <= 0) continue;
        if ((l.fccType != "curve" && l.fccType != "curve-text") || !l.vectorMode) continue;
        // (#3092) 解析缓存(内容键命中=零解析; 旧版每帧全量字符串解析=卡顿源)
        ViewerVecCacheEntry* ve = getViewerVecCache(l);
        if (!ve) continue;
        if (ve->hasJs) svgJsDrive(*ve);   // (#3363) 内嵌JS: tick文档时钟+drain变更→合成轨道
        if (ve->anyAnim || svgActiveKey == 0) {
            svgActiveKey = ve->key;
            svgActiveAny = ve->anyAnim;
        }
        if (ve->anyAnim && ve->animDur > svgActiveDur) svgActiveDur = ve->animDur;
        // (#2847风主令) 光栅区域与编辑模式同口径: 画布对齐层=可见子区域×显示像素比
        // → 任意放大都清晰且内存由视口有界(旧"画布×ss≤16.7M像素"护栏=放大到一定
        // 比例矢量不再变清晰的根因); 非对齐层回退整幅画布+护栏系数
        // (#3318) 图层有旋转/缩放变换时禁用画布对齐快路径(丢弃layerRot/layerSX/
        // layerSY) — 走整层口径应用变换, 与帧动画宿主路径同数学
        const bool hasXf = std::abs(l.rotation) > 0.01f ||
                           std::abs(l.scaleX - 1.f) > 0.001f ||
                           std::abs(l.scaleY - 1.f) > 0.001f;
        const bool aligned = !hasXf && (l.w == ls.canvasW && l.h == ls.canvasH &&
                              l.offX == 0 && l.offY == 0);
        // 光栅系数封顶(与编辑同一口径): 不超过当前实际显示比 → RT内存由视口有界
        const float rs = editor::vectorDisplayRasterScale(ss, showScale);
        editor::VectorDisplayRegion reg;
        bool quadRegion = false;
        if (aligned) {
            if (!editor::vectorDisplayRegion(ls.canvasW, ls.canvasH, rs, viewRot,
                                              viewOffX, viewOffY, fboW, fboH, reg,
                                              showScale, gestureActive))
                continue;   // 画布完全移出视口: 无可见矢量
            quadRegion = true;
        } else {
            const float sc = editor::clampFullCanvasScale(rs, ls.canvasW, ls.canvasH);
            reg.x0 = 0.f; reg.y0 = 0.f;
            reg.x1 = (float)ls.canvasW; reg.y1 = (float)ls.canvasH;
            reg.rasterScale = sc;
            reg.W = (int)std::lround(ls.canvasW * (double)sc);
            reg.H = (int)std::lround(ls.canvasH * (double)sc);
            if (reg.W <= 0 || reg.H <= 0) continue;
        }
        // (#3363交互) 命中快照收集: 模型中心/层变换与渲染同一MVP口径(对齐层=
        // 可见区域中心; 非对齐=层矩形中心+层旋转缩放), bbox表值拷贝(事件时
        // 经 ve键 查活槽叠加实时transform)。(#3390) 动态元素登记(活值bbox事件
        // 时判定, 表项供深度/topmost序)。
        if (ve->hasJs && (!ve->jsHits.empty() || !ve->dynElems.empty())) {
            SvgJsHitLayer h;
            h.ctx = ve->jsCtx;
            h.key = ve->key;
            h.canvasW = ls.canvasW;
            h.canvasH = ls.canvasH;
            if (aligned) {
                h.rcx = reg.x0 + (reg.x1 - reg.x0) * 0.5f;
                h.rcy = reg.y0 + (reg.y1 - reg.y0) * 0.5f;
            } else {
                h.rcx = l.offX + l.w * 0.5f;
                h.rcy = l.offY + l.h * 0.5f;
                h.layerRot = l.rotation;
                h.layerSX = l.scaleX;
                h.layerSY = l.scaleY;
            }
            h.hits = ve->jsHits;
            svgJsCollectDynHits(*ve, h.hits);   // (#3390) 动态元素命中登记
            s_jsHitCur.push_back(std::move(h));
        }
        // (#3092) 上屏RT来源分流:
        //   动画层=统一动画渲染器(持久RT+GPU物化, 与编辑模式完全共用);
        //   静止层=内容规范签名+区域混入的共享缓存(跨模式命中同一张RT)。
        uint32_t tex = 0;
        // (#3426) 分层边界: rider组曲线起点(主subject)。dyn(星空/路边树/路面虚线)
        // 落texA与texB之间=松鼠下方。仅当存在dyn元素时启用(domSplit>0建texB)。
        int domSplit = 0;
        if (ve->hasJs && !ve->dynElems.empty()) {
            auto it = ve->groupDesc.find("rider");
            if (it != ve->groupDesc.end() && !it->second.empty()) {
                int mn = it->second.front();
                for (int ci : it->second) if (ci < mn) mn = ci;
                domSplit = mn;
            }
        }
        if (ve->anyAnim) {
            // (#3363) JS层传 live 表+gen → 渲染槽 ownedSynth 活性同步(值变更当帧回流);
            // 非JS层(纯SMIL)默认参数零影响。
            tex = editor::svgAnimVectorDisplayFrame(
                ve->key, ve->vd, ve->perCurve, ve->base, svganim::docTime(),
                ls.canvasW, ls.canvasH, reg, nullptr, nullptr,
                ve->hasJs ? &ve->jsSynth : nullptr, ve->hasJs ? ve->jsGen : 0,
                domSplit);
        } else {
            uint64_t sig = ve->staticSig ^ editor::regionMixKey(reg);
            if (sig == 0) sig = 1;
            tex = editor::ensureVectorDisplayRTShared(
                sig, ls.canvasW, ls.canvasH, ve->vd, reg);
        }
        if (!tex) continue;
        // (#2878十一轮) mesh载体: 顶点UV(0-1, 内容区=[pad,1-pad]由主图PS收缩)
        // → RT子区域texel仿射映射(主图阴影pad复合进uvRect, PS pad传0):
        //   tu = (u-pad)/(1-2pad)·canvasW → 画布像素, 再(x-x0)·rs/W → RT UV
        float ur[4]; const float* uvRect = nullptr;
        if (meshCarrier && quadRegion && reg.W > 0 && reg.H > 0) {
            const float kx = (float)ls.canvasW * reg.rasterScale / (float)reg.W;
            const float ky = (float)ls.canvasH * reg.rasterScale / (float)reg.H;
            const float ix = 1.f / std::max(1.f - 2.f * warpPadX, 0.0001f);
            const float iy = 1.f / std::max(1.f - 2.f * warpPadY, 0.0001f);
            ur[0] = kx * ix;
            ur[1] = ky * iy;
            ur[2] = -(warpPadX * kx * ix + reg.x0 * reg.rasterScale / (float)reg.W);
            ur[3] = -(warpPadY * ky * iy + reg.y0 * reg.rasterScale / (float)reg.H);
            uvRect = ur;
        }
        // (#2878十轮·风主令) 唯一上屏函数drawVectorLayerQuad: MVP数学+premul
        // 采样收敛(编辑/看图/WARP同一实现, 同一张RT); (#3318) fcp层变换字段
        // (fcc_scale_x/y/rotation)传入 — 图层变换在看图模式应用(与编辑同数学)
        // (#3404) 曲线RT密度≥2×: 恒线性(下采样=AA, 1:1=原值无损)
        B->setNearestFilter(false);
        editor::drawVectorLayerQuad(
            (render::TexHandle)tex, ls.canvasW, ls.canvasH, reg, quadRegion,
            fboW, fboH, showScale, viewRot, viewOffX, viewOffY,
            (float)l.w, (float)l.h, (float)l.offX, (float)l.offY,
            l.rotation, l.scaleX, l.scaleY,
            mesh, warpMvp, uvRect, l.opacity);
        B->setNearestFilter(nearestByScale);
        // (#3426) 分层: 文字叠加移至texB之后(dyn块后), 此处仅dyn overlay。
        // (#3390动态渲染) JS动态元素overlay: 曲线/静态文字之上(DOM创建序最末=
        // 顶层语义 — 控件/天气粒子不被静态内容遮挡)。全画布纹理同文字叠加口径。
        // (#3430根修) dyn纹理绑定构建时reg区域; reg变(缩放/平移)而JS无变更帧
        // (dirty=false)→旧区域纹理按新reg映射绘制=错位跳动闪烁。区域键变→强制重建
        // 保纹理与绘制区域同步(手势期reg量化稳定→零额外重建)。
        const uint64_t dynRKey = editor::regionMixKey(reg);
        if (ve->jsDynDirty || dynRKey != ve->dynRegionKey) {
            svgJsDynOverlayFrame(*ve, reg, svganim::docTime());
            ve->jsDynDirty = false;
            ve->dynRegionKey = dynRKey;
        } else {
            // 槽RT弱引用同步: 槽LRU淘汰(销毁RT)后句柄悬空→查槽刷新(无槽=跳过上屏)
            // (#3426) 稳定键(去regionMixKey)与svgJsDynOverlayFrame建槽键一致(back/front各^1/^2)。
            if (ve->jsDynBackTex != render::INVALID_TEX)
                ve->jsDynBackTex = editor::svgJsDynSlotTex(
                    ve->key ^ 0x9E3779B97F4A7C15ull ^ 0x1ull);
            if (ve->jsDynFrontTex != render::INVALID_TEX)
                ve->jsDynFrontTex = editor::svgJsDynSlotTex(
                    ve->key ^ 0x9E3779B97F4A7C15ull ^ 0x2ull);
        }
        // (#3426) dynBack(星空/路边树/路面虚线)置texA与texB之间=松鼠下方。
        // (#3430根修) dyn overlay=region尺寸RT(覆盖reg子区域), 与静态层同区域映射
        // (quadRegion+uvRect); 旧整画布quad+pad-only UV=子区域内容拉伸铺满整画布
        // =高缩放(300%+)路边树/UI控件shapes错位根因。
        if (ve->jsDynBackTex != render::INVALID_TEX) {
            editor::drawVectorLayerQuad(
                ve->jsDynBackTex, ls.canvasW, ls.canvasH, reg, quadRegion,
                fboW, fboH, showScale, viewRot, viewOffX, viewOffY,
                (float)ls.canvasW, (float)ls.canvasH, 0.f, 0.f,
                0.f, 1.f, 1.f,
                mesh, warpMvp, uvRect, l.opacity);
        }
        // (#3426) 分层: dyn文字(UI控件标签)烘焙+绘制移至text块之后(panel背景texB之上,
        // 防panel背景遮挡dyn标签)。dyn shapes(星空/虚线/树/天气)保持texA/texB间。
        // (#3426) 分层texB(主subject层rider+ambient+panel): dyn之上、文字之下。
        // 星空/路边树/路面虚线(dyn)落texA与texB之间=松鼠下方; texB=rider曲线域起。
        {
            uint32_t texB = editor::svgAnimVecTexBOf(ve->key, reg);
            if (texB) {
                B->setNearestFilter(false);
                editor::drawVectorLayerQuad(
                    (render::TexHandle)texB, ls.canvasW, ls.canvasH, reg, quadRegion,
                    fboW, fboH, showScale, viewRot, viewOffX, viewOffY,
                    (float)l.w, (float)l.h, (float)l.offX, (float)l.offY,
                    l.rotation, l.scaleX, l.scaleY,
                    mesh, warpMvp, uvRect, l.opacity);
                B->setNearestFilter(nearestByScale);
            }
        }
        // (#3380) SVG文字叠加(分层后移至texB之上): 烘焙文字纹理上屏盖在矢量曲线之上
        if (ve->textTex != render::INVALID_TEX) {
            if (!ve->textItems.empty()) {
                const float ts = viewerTextRebakeScale(showScale, ve->textBakeScale, zoomSettled, false,
                                                       ls.canvasW, ls.canvasH);
                if (ts > 0.f)
                    svgBakeTextAtScale(*ve, ts,
                                       (int)std::lround(ls.canvasW * (double)ts),
                                       (int)std::lround(ls.canvasH * (double)ts));
            }
            float tur[4]; const float* textUvRect = nullptr;
            if (meshCarrier) {
                const float ix = 1.f / std::max(1.f - 2.f * warpPadX, 0.0001f);
                const float iy = 1.f / std::max(1.f - 2.f * warpPadY, 0.0001f);
                tur[0] = ix; tur[1] = iy;
                tur[2] = -warpPadX * ix; tur[3] = -warpPadY * iy;
                textUvRect = tur;
            }
            editor::drawVectorLayerQuad(
                ve->textTex, ls.canvasW, ls.canvasH, reg, false,
                fboW, fboH, showScale, viewRot, viewOffX, viewOffY,
                (float)ls.canvasW, (float)ls.canvasH, 0.f, 0.f,
                0.f, 1.f, 1.f,
                mesh, warpMvp, textUvRect, l.opacity);
        }
        // (#3426) dyn文字(UI控件标签)烘焙+绘制: 移至text之后=panel背景texB之上(UI明亮不被遮挡)。
        {
            // (#3426) dynFront(天气+UI控件shapes:滑杆knob/按钮rect等)置text之后=panel背景之上。
            // (#3430根修) 同dynBack: region尺寸RT→静态层同款区域映射(quadRegion+uvRect)。
            if (ve->jsDynFrontTex != render::INVALID_TEX) {
                editor::drawVectorLayerQuad(
                    ve->jsDynFrontTex, ls.canvasW, ls.canvasH, reg, quadRegion,
                    fboW, fboH, showScale, viewRot, viewOffX, viewOffY,
                    (float)ls.canvasW, (float)ls.canvasH, 0.f, 0.f,
                    0.f, 1.f, 1.f,
                    mesh, warpMvp, uvRect, l.opacity);
            }
            const float dts = viewerTextRebakeScale(showScale, ve->jsDynTextBakeScale, zoomSettled,
                                                    ve->jsDynTextDirty, ve->jsDynW, ve->jsDynH);
            if (dts > 0.f) {
                svgJsBakeDynTextAtScale(*ve, dts,
                    (int)std::lround((double)ve->jsDynW * dts),
                    (int)std::lround((double)ve->jsDynH * dts));
                ve->jsDynTextDirty = false;
            }
            if (ve->jsDynTextTex != render::INVALID_TEX) {
                float dur[4]; const float* dynUvRect = nullptr;
                if (meshCarrier) {
                    const float ix = 1.f / std::max(1.f - 2.f * warpPadX, 0.0001f);
                    const float iy = 1.f / std::max(1.f - 2.f * warpPadY, 0.0001f);
                    dur[0] = ix; dur[1] = iy;
                    dur[2] = -warpPadX * ix; dur[3] = -warpPadY * iy;
                    dynUvRect = dur;
                }
                const float twN = (float)ve->jsDynTextCanvasW /
                    std::max(1.f, (float)ve->jsDynW * ve->jsDynTextBakeScale);
                const float thN = (float)ve->jsDynTextCanvasH /
                    std::max(1.f, (float)ve->jsDynH * ve->jsDynTextBakeScale);
                float tdur[4];
                const float* textUvRect = dynUvRect;
                if (meshCarrier && dynUvRect) {
                    const float isx = 1.f / std::max(twN, 1e-4f);
                    const float isy = 1.f / std::max(thN, 1e-4f);
                    tdur[0] = dynUvRect[0] * isx;
                    tdur[1] = dynUvRect[1] * isy;
                    tdur[2] = (dynUvRect[2] - ve->jsDynTextBBoxX) * isx;
                    tdur[3] = (dynUvRect[3] - ve->jsDynTextBBoxY) * isy;
                    textUvRect = tdur;
                }
                editor::drawVectorLayerQuad(
                    ve->jsDynTextTex, ls.canvasW, ls.canvasH, reg, false,
                    fboW, fboH, showScale, viewRot, viewOffX, viewOffY,
                    twN * (float)ls.canvasW, thN * (float)ls.canvasH,
                    ve->jsDynTextBBoxX * (float)ls.canvasW,
                    ve->jsDynTextBBoxY * (float)ls.canvasH,
                    0.f, 1.f, 1.f,
                    mesh, warpMvp, textUvRect, l.opacity);
            }
        }
    }
    // (#3363交互) 命中快照提交: 视图参数每帧刷新(平移/缩放/旋转实时跟随);
    // 层集+摆放指纹(键/画布/模型中心/层变换/元素数)变化才换表(值拷贝脱离
    // ve生命周期 — LRU淘汰不影响事件命中)。无JS层=失效(事件早退)。
    s_jsHitFboW = (float)fboW;
    s_jsHitFboH = (float)fboH;
    s_jsHitOffX = viewOffX;
    s_jsHitOffY = viewOffY;
    s_jsHitRot = viewRot;
    s_jsHitScale = showScale;
    {
        uint64_t fp = 1469598103934665603ull;
        auto mixb = [&fp](uint32_t b) { fp ^= (uint64_t)b; fp *= 1099511628211ull; };
        auto mixf = [&mixb](float f) { uint32_t b; memcpy(&b, &f, 4); mixb(b); };
        for (const auto& h : s_jsHitCur) {
            mixb((uint32_t)(h.key & 0xffffffffu));
            mixb((uint32_t)(h.key >> 32));
            mixb((uint32_t)h.canvasW);
            mixb((uint32_t)h.canvasH);
            mixf(h.rcx);
            mixf(h.rcy);
            mixf(h.layerRot);
            mixf(h.layerSX);
            mixf(h.layerSY);
            mixb((uint32_t)h.hits.size());
        }
        if (fp != s_jsHitFp) {
            s_jsHitLayers = std::move(s_jsHitCur);
            s_jsHitFp = fp;
        }
        s_jsHitValid = !s_jsHitLayers.empty();
    }
    // (#3085 F11) 统一链激活时时钟键归统一链: 静态层的 anyAnim=false 不得
    // 把 active 覆盖掉(否则帧动画时钟每帧归零=动画停走); 否则按静态矢量层
    // 内容键激活(#3092: 任一层含轨道=激活, 键变=换文档时钟归零)
    if (s_vfa.anim) svganim::setActive(vfaKey, true);
    else {   // (#3282) 无矢量层也调用(键0重置active, 防切图残留旧动画面板)
        svganim::setActive(svgActiveKey, svgActiveAny);
        if (svgActiveAny) svganim::setSmilDuration(svgActiveDur);
    }
    drawFrameAnimHosts();   // (#3085 F11) 帧矢量层=统一链逐帧求值(静态背景之上)
    B->setNearestFilter(false);
}

// ============================================================================
// 3D 图像渲染
// ============================================================================
// (#2834风主令) 退出编辑→看图无缝切换: 本帧看图侧是否已用编辑后的数据完成
// 重新渲染(显示纹理存活 + fcp图层合成/调色纹理与本帧内容一致 + 图层缓存为
// 退出后重新解码登记的代数) — 未就绪期间由编辑器场景FB 1:1覆盖上屏。
// (#2847) outDrawn=本帧是否真正绘制了可见内容(图片/编辑场景): 未绘制的帧
// 不得上屏(透明底=露出桌面闪烁)。早退路径打点诊断(限量)。
static void renderImageViewFrame(int winX, int winY, int fboW, int fboH,
                                 bool* outFresh, bool* outDrawn) {
    auto& v = g_viewer;
    static int s_blankDiag = 0;
    auto blankDiag = [&](const char* why) {
        if (s_blankDiag < 40) {
            s_blankDiag++;
            dbgPrint("[blankFrame#2847] %s: tex=%u dims=%d base=%dx%d scale=%.3f "
                     "editor=%d handover=%d comp=%u fcp=%u (本帧不上屏)\n",
                     why, (unsigned)(unsigned int)(intptr_t)v.textureId, (int)v.dimsLoaded,
                     v.baseW, v.baseH, v.scale, (int)editor::isEditorActive(),
                     (int)editor::exitHandoverActive(),
                     (unsigned)(editor::isEditorActive()
                                    ? editor::editorCtx().compositeTexHandle : 0),
                     0u);
        }
    };
    if (!render::g_backend || g_mesh == render::INVALID_MESH) { blankDiag("backend/mesh"); return; }
    // (#2678) 异步操作推进(备份回读/PNG收尾/笔画回读) — 每渲染帧必经,
    // 编辑器关闭后在飞回读也能收尾(内部全静态状态, 非编辑器模式无操作)
    editor::editorPollAsyncOps();
    // (#3326) 0字节文件无解码 dimsLoaded=false/textureId=0, 但编辑器空白文档
    // 已建合成纹理 — 看图底图早退判定豁免编辑器模式, 否则编辑器合成永不渲染(黑屏)
    if ((!v.dimsLoaded || v.baseW <= 0 || v.baseH <= 0) && !editor::isEditorActive()) { blankDiag("几何未就绪"); return; }
    if (!v.textureId && !editor::isEditorActive()) {
        // (#3452) wid嵌入视频: mpv自呈现到vid窗, 宿主textureId恒0(renderVideoFrame
        // wid分支只置dimsLoaded不设纹理)。图片区由vid窗覆盖, 主窗swapchain只需承载
        // UI(imgui面板/右键菜单/信息栏) — 标记已绘制放行Present。否则frameContentDrawn
        // =false→framePresentStep跳过dx11Present→UI永不上屏(全黑窗+面板/菜单全灭)。
        // #2847 tex=0早退未豁免wid嵌入, wid重启用(5de88555f)后暴露。图片quad无纹理
        // 可画, 直接跳过(同imageHidden语义)。
        if (v.isVideo && media::widEmbed()) {
            if (outDrawn) *outDrawn = true;
            return;
        }
        blankDiag("底图纹理缺失");
        return;
    }
    // (#3025) 悬垂纹理门禁 — 退出编辑链 invalidateTexture 已销毁缓存纹理,
    // showImage cache-miss 分支保留旧句柄+旧几何(解码期间延续画面口径);
    // 旧口径对"缓存仍存活"的普通切图成立, 对已销毁句柄=GPU采样未定义行为
    // (DComp 透明合成下透明/垃圾帧)且 outDrawn=true → Present=露桌面闪烁。
    // softbody mesh 侧 (#2825) 同款门禁早已有, 本主渲染路径漏网。早退→
    // 本帧无内容: 交接期 drawExitHandoverFB 仍覆盖上屏; 交接失效后未就绪
    // 帧跳 Present=屏幕保持上一画面(编辑器最后帧), 解码完成新帧直接上屏。
    // 豁免同 #2825 口径 + displayOverride: 视频/GIF/音乐流式纹理与播放器
    // 独占纹理(textureIsAnimOwned, 不入 g_textureCache 自管生命周期)不在
    // 缓存; 插件显示覆盖(音乐封面/PDF页等)纹理由 syncDisplayOverrideToViewer
    // 推送(dx11CreateTexture 直建不入缓存), 同主循环 skipVideoRender 豁免条件。
    // (#3061) FBX查看器背景纹理豁免 — bgTex由FbxPlayer自建
    // (dx11CreateTexture直建不入g_textureCache, 生命周期归player自管:
    // unload/迟到防御销毁时同步摘除textureId引用, 销毁者与引用者同源),
    // 不豁免则textureCacheAlive恒false→本帧恒判悬垂早退→drawn恒false
    // →Present恒跳过→3D模型画面永不上屏(glb/fbx打开全黑根因,
    // #3025引入回归; 同#2975动画独占纹理豁免, softbody#2825侧1632
    // 已有isLoaded直通豁免)。
    const bool fbxOwned =
        v.textureId != 0 && g_viewer.fbxPlayer.isLoaded() &&
        v.textureId == (ImTextureID)(intptr_t)g_viewer.fbxPlayer.backgroundTexId();
    if (!v.isVideo && !v.isAnimatedGif && !v.isMusic && !v.textureIsAnimOwned &&
        !plugins().isDisplayOverridden() && !fbxOwned && !editor::isEditorActive() &&
        !textureCacheAlive((unsigned int)(intptr_t)v.textureId)) {
        blankDiag("底图纹理悬垂(缓存已销毁,解码中)");
        return;
    }
    // 图片隐藏模式 — 跳过图片/阴影/编辑器图层绘制（覆盖 DX11 与 GL 路径）。
    // 帧缓冲已清为全透明（主循环 dx11Clear(0,0,0,0) / glClear 透明色），
    // ImGui 信息栏等 UI 照常绘制；全屏粒子在独立 overlay 窗口不受影响。
    if (v.imageHidden) { if (outDrawn) *outDrawn = true; return; }   // 语义正确=可上屏

    // 音乐封面保留纹理 alpha（透明 PNG）。视频帧无 alpha 语义：
    // GPU FBO 常写出 A=0，预乘后整帧变全透明 → 无画面。视频强制不透明。
    render::g_backend->setForceOpaque(v.isVideo || v.isAnimatedGif);

    render::TexHandle tex = (render::TexHandle)(intptr_t)v.textureId;

    // (#3487风主令) 1:1点对点吸附: 居中显示的图像边界常落在半像素界(如
    // (2160-867)/2=646.5), 线性采样下逐行与相邻行50/50混合 → 文字垂直发虚。
    // 静止(非拖动/非动画)、轴对齐(0°/180°)且显示尺寸为整数时, 偏移吸附到
    // 整数像素界(≤0.5px, 视觉不可感) — 纹素:像素1:1时线性采样落在纹素中心
    // =点对点。看图/编辑共用 v.offsetX/Y 唯一口径(syncEditorViewFromViewer
    // 镜像, 画布显示矩形与看图同为 dispW), 编辑器 pointToPoint 判据(左上角
    // 整数像素界)随之成立 → 两模式一致锐利, 无 #2951 模式间锐度跳变。
    // WARP先行窗口内不吸附(交互快照±0.5容差, 保持接管零跳变)。
    if (v.dimsLoaded && v.baseW > 0 && v.baseH > 0 && !v.isDragging &&
        !v.zoomAnimating && !v.rotAnimating && !v.offsetAnimating &&
        !warpboot::interactionAlignWindow() &&
        (v.rotation == 0 || v.rotation == 180)) {
        const float snapW = v.baseW * v.scale;
        const float snapH = v.baseH * v.scale;
        if (std::abs(snapW - std::round(snapW)) < 0.01f &&
            std::abs(snapH - std::round(snapH)) < 0.01f) {
            const float left = fboW * 0.5f + v.offsetX - snapW * 0.5f;
            const float top = fboH * 0.5f + v.offsetY - snapH * 0.5f;
            const float dx = std::round(left) - left;
            const float dy = std::round(top) - top;
            if (dx != 0.0f || dy != 0.0f) {
                v.offsetX += dx;  v.targetOffsetX += dx;
                v.offsetY += dy;  v.targetOffsetY += dy;
                v.needsUpdate = true;
            }
        }
    }

    // 编辑器模式: GPU逐图层渲染到中间纹理, 再合成到backbuffer
    // mask erase只影响中间纹理(图层像素), 不影响棋盘格底色
    bool editorGPUDrawn = false;
    if (editor::isEditorActive()) {
        // 确保编辑器专用网格已初始化 (4顶点quad, 替代512²物理变形网格)
        editor::initEditorMesh();
        // 编辑器模式下使用简单四边形网格(4顶点), 避免512x512物理变形网格开销
        render::MeshHandle editorMesh = editor::g_editorMesh;
        if (editorMesh == render::INVALID_MESH) editorMesh = g_mesh; // 安全回退

        // GPU调光调色: 在GPU渲染之前应用, 确保效果立即显示
        editor::editorPreRenderAdjust();

        // (#2678保留模式) GPU图层渲染进持久场景纹理(棋盘+阴影+图层全合成,
        // 脏矩形scissor重画; 静止期零重画) — 旧版每帧全屏多pass重绘
        editorGPUDrawn = editor::renderEditorLayers(winX, winY, fboW, fboH);
        if (editorGPUDrawn) {
            auto& ectx = editor::editorCtx();
            if (ectx.compositeTexHandle) {
                render::Mat4 compositeMvp;
                buildImageMVP_FBO(compositeMvp, (float)fboW, (float)fboH, 1.0f, 0.0f,
                                  0.0f, 0.0f, (float)fboW, (float)fboH, 0.0f);
                render::g_backend->setBlendMode(0); // 正常alpha blend
                render::g_backend->setNearestFilter(true); // 合成纹理1:1 blit, 像素点对点
                render::g_backend->renderMesh(editorMesh, (render::TexHandle)ectx.compositeTexHandle,
                                              compositeMvp, 1.0f, 0, 0, 0);
                render::g_backend->setNearestFilter(false); // 恢复线性过滤
                if (outDrawn) *outDrawn = true;   // (#2847) 编辑场景已上屏内容
            } else {
                blankDiag("编辑场景FB缺失");
            }
        }
    }

    // 追踪编辑器活跃状态: 必须在editorGPUDrawn的return之前执行
    // 否则编辑器关闭时无法检测到editorJustClosed, 看图模式不会重新加载JSON
    static bool s_adjPrevEditorActive = false;
    bool editorJustClosed = s_adjPrevEditorActive && !editor::isEditorActive();
    s_adjPrevEditorActive = editor::isEditorActive();

    if (editorGPUDrawn) return; // GPU已渲染完毕, 不再执行后续renderMesh

    // (#2834风主令) 退出编辑→看图无缝交接判据: 本帧是否已用**编辑后的数据**
    // 完成看图侧重新渲染(fcp合成/调色纹理均为新内容, 显示纹理存活)。
    // 未就绪期间 editor::drawExitHandoverFB 用编辑器场景FB 1:1覆盖上屏。
    bool fcpOk = true, adjOk = true, genOk = true;
    bool texOk = textureCacheAlive((unsigned int)v.textureId);

    // 看图模式GPU调色: 对当前图片纹理应用调光调色/滤镜
    // 创建/复用调色纹理, 从原始纹理GPU调色后用于渲染 (不修改缓存纹理)
    render::TexHandle renderTex = tex;
    // (#2847) .fcc图层集引用提到函数作用域: 矢量层在图片绘制后按编辑同构口径叠加
    std::shared_ptr<const fcp::FcpLayerSet> flsShared;
    {
        // 缓存: 仅在图片切换(index变化)或编辑器关闭时重新加载JSON
        // (避免每帧磁盘I/O导致帧率骤降)
        static int s_adjCachedIndex = -1;
        static std::string s_adjCachedPath;
        static editor::EditorAdjustData s_adjCachedData;
        static bool s_adjLiveHitPrev = false; // 上帧实时滤镜槽是否命中
        static uint64_t s_adjCachedGen = 0;   // adjust磁盘代数(写盘时递增)
        int curIdx = v.images.currentIndex();
        // adjust磁盘代数变化(面板"清除本图参数"等落盘) → 强制重载磁盘缓存
        uint64_t adjDiskGen = editor::adjustDiskGeneration();
        // 当前真实路径: 删除文件后 removeAt 返回的下标可能与原下标相同,
        // 只按index判断会停留在已删除图的陈旧路径(#2746: 残留该图调色效果)
        std::string realPath;
        if (curIdx >= 0 && curIdx < (int)v.images.size()) {
            const auto& entry = v.images.entry(curIdx);
#ifdef _WIN32
            std::wstring ws = entry.path.wstring();
            int len = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, nullptr, 0, nullptr, nullptr);
            if (len > 0) {
                realPath.resize(len - 1);
                WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, realPath.data(), len, nullptr, nullptr);
            }
#else
            realPath = entry.path.string();
#endif
        }
        // 实时滤镜槽(图片参数面板拖动中): 命中当前图则优先于磁盘缓存
        editor::EditorAdjustData liveAdj;
        bool liveHit = editor::getLiveAdjust(realPath, liveAdj);
        // (#3002风主令) 多页 .fcc 逐页条目: FCP 图层缓存键 = 完整 source(含 "#pN"
        // 页键, 与解码侧 cacheFcpLayers 同键) — 逐页各持「该页+公共层」图层集;
        // sidecar/adjust 仍按物理路径(文档级显示状态, 逐页共用)。
        std::string fcpKey = realPath;
        if (curIdx >= 0 && curIdx < (int)v.images.size()) {
            const std::string& src = v.images.source(curIdx);
            if (!src.empty()) fcpKey = src;
        }
        // 槽刚被清空(面板关闭, 槽内数据已由面板落盘) → 强制重载磁盘
        bool liveCleared = s_adjLiveHitPrev && !liveHit;
        if (realPath != s_adjCachedPath || editorJustClosed || liveCleared ||
            adjDiskGen != s_adjCachedGen) {
            s_adjCachedIndex = curIdx;
            s_adjCachedGen = adjDiskGen;
            s_adjCachedPath = realPath;
            editor::editorLoadAdjustDataForPath(s_adjCachedPath, s_adjCachedData);
            liveHit = editor::getLiveAdjust(s_adjCachedPath, liveAdj);
        }
        s_adjLiveHitPrev = liveHit;
        const auto& imgPath = s_adjCachedPath;
        int texW = 0, texH = 0;
        render::g_backend->getTextureSize(tex, texW, texH);

        // (#2746) .fcc图层调色参数起效: 图层里的未应用参数数值走GPU shader逐层合成
        // (与编辑模式同一管线, 纯GPU无CPU像素计算) — 按path+参数指纹缓存, 变化才重算
        static render::TexHandle s_fcpCompTex = render::INVALID_TEX;
        static int s_fcpCompW = 0, s_fcpCompH = 0;
        static std::string s_fcpCompPath;
        static uint64_t s_fcpCompFp = 0;
        static uint64_t s_fcpCompSig = 0;   // (#2834) 内容签名(编辑后像素/曲线变化检出的唯一依据)
        std::shared_ptr<const fcp::FcpLayerSet> fls;
        bool fcpCached = fcp::getCachedFcpLayers(fcpKey, fls);
        // (#2974风主令#15159) FCP动画播放器接管显示(纹理逐帧更新): 静态图层合成
        // 不得替换渲染源 — 帧层保存态hidden=编辑独显语义, 静态合成非动画画面
        // (卡首帧/黑屏实测铁证); 矢量叠加同跳过(帧画面已含矢量保存像素,叠加=双画)
        const bool fcpAnimPlaying =
            v.fcpPlayer.isLoaded() && v.fcpPlayer.isAnimated();
        if (fcpCached && !fcpAnimPlaying) flsShared = fls;   // (#2847) 图片绘制后的矢量叠加取用
        // (#2834风主令) 退出编辑回到看图: 必须用编辑后的数据重新渲染 —
        // 缓存的合成纹理是编辑前的画面, 参数指纹可能完全相同, 无条件丢弃重建
        if (editorJustClosed && s_fcpCompTex != render::INVALID_TEX) {
            render::g_backend->destroyTexture(s_fcpCompTex);
            s_fcpCompTex = render::INVALID_TEX;
            s_fcpCompW = 0; s_fcpCompH = 0;
            s_fcpCompPath.clear(); s_fcpCompFp = 0; s_fcpCompSig = 0;
        }
        if (fcpCached && fls->fp != 0 && texW > 0 && texH > 0 && !fcpAnimPlaying) {
            // (#2847风主令) 合成RT恒=底图纹理尺寸: 缩放期零重建/零逐层CPU上传
            // (#2846把整条合成+调色链按显示比例超采样 → 每次缩放到位销毁/重建
            // 数十MB纹理, 是看图缩放卡顿与闪烁的来源)。矢量清晰度改由与图片
            // 编辑同构的叠加RT(画布×ss)承担, 见 drawViewerVectorOverlay。
            const int crtW = texW, crtH = texH;
            if (s_fcpCompTex == render::INVALID_TEX || s_fcpCompW != crtW ||
                s_fcpCompH != crtH || s_fcpCompPath != fcpKey ||
                s_fcpCompFp != fls->fp || s_fcpCompSig != fls->sig) {
                if (fcpGpuCompositeLayers(*fls, crtW, crtH, s_fcpCompTex)) {
                    s_fcpCompW = crtW; s_fcpCompH = crtH;
                    s_fcpCompPath = fcpKey; s_fcpCompFp = fls->fp; s_fcpCompSig = fls->sig;
                    dbgPrint("[fcp#2746] 图层调色参数GPU合成 %dx%d layers=%zu fp=%llu sig=%llu\n",
                             crtW, crtH, fls->layers.size(), (unsigned long long)fls->fp,
                             (unsigned long long)fls->sig);
                }
            }
            if (s_fcpCompTex != render::INVALID_TEX && s_fcpCompPath == fcpKey &&
                s_fcpCompFp == fls->fp && s_fcpCompSig == fls->sig) renderTex = s_fcpCompTex;
        } else if (s_fcpCompTex != render::INVALID_TEX) {
            // 非.fcc/无未应用参数/切换或删除图片 → 残留合成纹理必须清除(否则效果串到下一图)
            render::g_backend->destroyTexture(s_fcpCompTex);
            s_fcpCompTex = render::INVALID_TEX;
            s_fcpCompW = 0; s_fcpCompH = 0; s_fcpCompFp = 0; s_fcpCompPath.clear();
            s_fcpCompSig = 0;
        }

        // (#2834) 交接就绪判定: 图层合成纹理须与本帧内容签名一致; .fcc 的图层缓存
        // 须为退出编辑器后重新解码登记的代数(旧条目=编辑前数据, 不能算就绪)
        // (#2974) 动画播放器接管显示: 播放器纹理即新鲜内容(fcpOk保持true),
        // 否则交接期等静态合成=永等非动画画面
        if (fcpCached && fls->fp != 0 && !fcpAnimPlaying)
            fcpOk = (s_fcpCompTex != render::INVALID_TEX && s_fcpCompPath == fcpKey &&
                     s_fcpCompSig == fls->sig);
        uint64_t reqGen = editor::exitHandoverFcpGen();
        genOk = reqGen == 0 || (fcpCached && fls->gen >= reqGen);

        // (#2846) 调色链RT尺寸=renderTex实际尺寸(矢量超采样合成时=s_fcpCompW/H):
        // 用texW/H会把超采样合成降采样回画布分辨率 → 矢量清晰丢失
        int compW = texW, compH = texH;
        if (renderTex != tex && renderTex != render::INVALID_TEX) {
            int rw = 0, rh = 0;
            render::g_backend->getTextureSize(renderTex, rw, rh);
            if (rw > 0 && rh > 0) { compW = rw; compH = rh; }
        }

        // 槽命中时用槽内新鲜数据(拖动中60fps实时), 否则用磁盘缓存
        const editor::EditorAdjustData& adjData = liveHit ? liveAdj : s_adjCachedData;
        if (!adjData.isDefault()) {
            // 需要调色: 创建临时纹理, GPU调色 (源=上面的图层合成纹理renderTex)
            static render::TexHandle s_viewerAdjTex = render::INVALID_TEX;
            static int s_viewerAdjW = 0, s_viewerAdjH = 0;
            static std::string s_viewerAdjPath;
            static editor::EditorAdjustData s_viewerAdjPrev;
            bool adjRecomputed = false;   // (#2834) 本帧是否重建了调色纹理内容
            if (compW > 0 && compH > 0) {
                bool needRecreate = (s_viewerAdjTex == render::INVALID_TEX) ||
                    s_viewerAdjW != compW || s_viewerAdjH != compH ||
                    s_viewerAdjPath != imgPath;
                // 编辑器刚关闭: 强制重新处理 (JSON可能已更新)
                bool paramsChanged = editorJustClosed;
                {
                    auto& a = adjData;
                    auto& p = s_viewerAdjPrev;
                    // (#2834) editorJustClosed 必须参与判定 — 旧版此赋值被块内
                    // 比较结果整体覆盖, "强制重渲"成了死代码, 编辑后的像素进不了
                    // 调色纹理(源纹理变了而参数未变 → 沿用编辑前的画面)
                    paramsChanged = editorJustClosed ||
                        a.hdr_exposure!=p.hdr_exposure || a.hdr_highlight!=p.hdr_highlight || a.hdr_shadow!=p.hdr_shadow ||
                        a.bc_brightness!=p.bc_brightness || a.bc_contrast!=p.bc_contrast ||
                        a.hsl_hue!=p.hsl_hue || a.hsl_saturation!=p.hsl_saturation || a.hsl_lightness!=p.hsl_lightness ||
                        a.levels_black!=p.levels_black || a.levels_white!=p.levels_white || a.levels_gamma!=p.levels_gamma ||
                        a.cb_temp!=p.cb_temp || a.cb_tint!=p.cb_tint ||
                        a.blur_radius!=p.blur_radius || a.sharpen_amount!=p.sharpen_amount ||
                        a.noise_amount!=p.noise_amount || a.vignette_amount!=p.vignette_amount || a.vignette_size!=p.vignette_size ||
                        a.film_amount!=p.film_amount || a.vintage_amount!=p.vintage_amount ||
                        a.scratch_seed!=p.scratch_seed ||
                        a.beauty_smooth!=p.beauty_smooth || a.beauty_whiten!=p.beauty_whiten ||
                        a.beauty_redden!=p.beauty_redden || a.beauty_sharpen!=p.beauty_sharpen ||
                        a.beauty_eye_brighten!=p.beauty_eye_brighten;
                }
                if (needRecreate || paramsChanged) {
                    if (needRecreate) {
                        if (s_viewerAdjTex != render::INVALID_TEX)
                            render::g_backend->destroyTexture(s_viewerAdjTex);
                        s_viewerAdjTex = render::g_backend->createStagingTexture(compW, compH);
                        s_viewerAdjW = compW; s_viewerAdjH = compH;
                        s_viewerAdjPath = imgPath;
                    }
                    auto& a = adjData;
                    bool hasBlur = a.blur_radius > 0.5f;
                    bool hasBeautySmooth = a.beauty_smooth > 0.001f;
                    bool hasBeautyAdjust = (a.beauty_whiten > 0.001f || a.beauty_redden > 0.001f ||
                                             a.beauty_sharpen > 0.001f || a.beauty_eye_brighten > 0.001f);
                    bool hasBeauty = hasBeautySmooth || hasBeautyAdjust;

                    // 临时纹理 (blur + beauty共用) — (#2846)尺寸随renderTex
                    // 实际尺寸(compW/H), 矢量超采样重建后必须同步重建否则降采样
                    static render::TexHandle s_vBlurA = render::INVALID_TEX;
                    static render::TexHandle s_vBlurB = render::INVALID_TEX;
                    static int s_vBlurW = 0, s_vBlurH = 0;
                    if (s_vBlurA == render::INVALID_TEX || s_vBlurW != compW ||
                        s_vBlurH != compH) {
                        if (s_vBlurA != render::INVALID_TEX) render::g_backend->destroyTexture(s_vBlurA);
                        if (s_vBlurB != render::INVALID_TEX) render::g_backend->destroyTexture(s_vBlurB);
                        s_vBlurA = render::g_backend->createStagingTexture(compW, compH);
                        s_vBlurB = render::g_backend->createStagingTexture(compW, compH);
                        s_vBlurW = compW; s_vBlurH = compH;
                    }

                    auto fillAdjustParams = [&]() {
                        render::Backend::AdjustParams ap = {};
                        ap.hdrExposure=a.hdr_exposure; ap.hdrHighlight=a.hdr_highlight; ap.hdrShadow=a.hdr_shadow;
                        ap.bcBrightness=a.bc_brightness; ap.bcContrast=a.bc_contrast;
                        ap.hslHue=a.hsl_hue; ap.hslSaturation=a.hsl_saturation; ap.hslLightness=a.hsl_lightness;
                        ap.levelsBlack=a.levels_black; ap.levelsWhite=a.levels_white; ap.levelsGamma=a.levels_gamma;
                        ap.cbTemp=a.cb_temp; ap.cbTint=a.cb_tint;
                        ap.sharpenAmount=a.sharpen_amount; ap.noiseAmount=a.noise_amount;
                        ap.vignetteAmount=a.vignette_amount; ap.vignetteSize=a.vignette_size;
                        ap.filmAmount=a.film_amount; ap.vintageAmount=a.vintage_amount;
                        ap.scratchSeed=a.scratch_seed;
                        ap.imgW=(float)compW; ap.imgH=(float)compH;
                        return ap;
                    };

                    // Step 1: 可选模糊 (源=renderTex, .fcc时已含图层效果)
                    render::TexHandle src = renderTex;
                    if (hasBlur) {
                        render::g_backend->applyBlurPass(renderTex, s_vBlurA, compW, compH, a.blur_radius, 0);
                        render::g_backend->applyBlurPass(s_vBlurA, s_vBlurB, compW, compH, a.blur_radius, 1);
                        src = s_vBlurB;
                    }

                    // Step 2: 调色 → 有美颜时输出到tempA, 否则直接到viewerAdjTex
                    render::TexHandle adjustDst = hasBeauty ? s_vBlurA : s_viewerAdjTex;
                    render::g_backend->applyAdjustments(src, adjustDst, compW, compH, fillAdjustParams());

                    // Step 3+4: 美颜处理
                    if (hasBeauty) {
                        render::TexHandle beautySrc = s_vBlurA;
                        if (hasBeautySmooth) {
                            render::g_backend->applyBeautySmooth(s_vBlurA, s_vBlurB, compW, compH, a.beauty_smooth);
                            beautySrc = s_vBlurB;
                        }
                        render::Backend::BeautyParams bp = {};
                        bp.smooth = a.beauty_smooth;
                        bp.whiten = a.beauty_whiten;
                        bp.redden = a.beauty_redden;
                        bp.sharpen = a.beauty_sharpen;
                        bp.eyeBrighten = a.beauty_eye_brighten;
                        bp.imgW = (float)compW; bp.imgH = (float)compH;
                        render::g_backend->applyBeautyAdjust(beautySrc, s_viewerAdjTex, compW, compH, bp);
                    }
                    s_viewerAdjPrev = adjData;
                    adjRecomputed = true;   // (#2834) 本帧调色纹理内容来自最新源像素
                }
                if (s_viewerAdjTex != render::INVALID_TEX)
                    renderTex = s_viewerAdjTex;
                adjOk = adjRecomputed || !editorJustClosed;  // (#2834) 重建过=一致; 非退出帧沿用缓存一致
            } else {
                adjOk = false;
            }
        } else {
            adjOk = true;   // (#2834) 无看图侧调色: 源纹理即显示内容
        }
    }

    // (#2834) 交接就绪结论(几何/网格绘制不影响数据一致性, 此处即可判定)
    if (outFresh) *outFresh = texOk && fcpOk && adjOk && genOk;

    // 自适应画质降级第1档=阴影关闭(运行时旁路, 不改用户配置)
    // imageShadowEnabled()=本图"设置"覆盖优先的阴影开关
    bool aqShadowOff = aq::shadowOff();
    float shadowPx = (imageShadowEnabled() && !aqShadowOff)
                         ? (g_config.shadowBlur + g_config.shadowSpread) : 0.0f;
    // 默认关闭 VR 重投影(视频分支按需开启; 防切图后旧参数残留)
    render::g_backend->setVrViewParams(0, 0, 0, 1.0f, 1.5707964f, 1.0f, 0.0f);
    // (#2345) WARP先行期交互对齐 — 首帧渲染前把viewer几何对齐到注入
    // 快照(拦截启动段对viewer几何的意外重置, 如showImage同图幂等分支),
    // 保证首帧MVP=用户交互最终视觉(与屏幕WARP图零跳变)。窗口期=WARP
    // 资源存活(接管后3帧teardown); 差异<0.5不写(用户接管后主动操作不受扰)。
    {
        float ox = 0, oy = 0, sc = 1, rot = 0;
        if (warpboot::interactionAlignWindow() &&
            warpboot::interactionSnapshot(&ox, &oy, &sc, &rot)) {
            bool fixed = false;
            if (fabsf(v.rotation - rot) > 0.5f) {
                dbgPrint("[warpboot] 渲染前对齐: rotation %.0f→%.0f "
                         "(拦截启动段重置)\n", v.rotation, rot);
                v.rotation = (int)rot; v.rotAnimTarget = rot;
                v.rotAnimating = false; fixed = true;
            }
            if (fabsf(v.offsetX - ox) > 0.5f) { v.offsetX = ox; v.targetOffsetX = ox; fixed = true; }
            if (fabsf(v.offsetY - oy) > 0.5f) { v.offsetY = oy; v.targetOffsetY = oy; fixed = true; }
            if (fabsf(v.scale - sc) > 0.005f)  { v.scale = sc; v.targetScale = sc; v.zoomAnimating = false; fixed = true; }
            if (fixed) v.needsUpdate = true;
        }
    }
    // (#2703风主令) 拖动期图片位置=渲染提交时刻的最新鼠标位置直接计算:
    // 主循环 input 阶段(帧开头)算的 offsetX 到渲染(帧末尾)之间隔着整帧的
    // 物理/特效耗时(低特效拖动期可达数百ms) → MVP 用的是几百ms前的鼠标位置
    // =拖动延迟巨大(渲染帧率不降也卡)。此处渲染时刻即时读硬件光标重算
    // (与 input_handler 拖动分支同公式同数据源, 松手零跳变), 图片位置更新
    // 率=渲染提交率, 25fps 渲染也即时跟随。水波/粒子 GPU 侧鼠标 uniform
    // 由 mousesample 每 90Hz 步进回写 lastMouseX/Y, 同样是最新位置。
    // (#2946 v52) 合成拖拽光标注入: 物理光标无法程序化移动(键鼠禁令),
    // 注入激活时本重算用注入位置 — 合成拖拽与真实拖拽同公式同数据源,
    // 全管线(渲染/region/呈现)走真实路径, 取证等效。仅限 isDragging
    // 手势内(#2703原语义): 非拖拽帧不得用陈旧 dragOff/dragStart 基准
    // 重算 — 否则打开图片即被"光标-按下基准"位移推出屏幕(风主#14989
    // 回归实锤, v52初版误删该条件)。
    if (v.isDragging) {
        POINT pt;
        extern bool fccDragCursorInject(POINT * pt);
        bool hasPt = fccDragCursorInject(&pt);
        if (!hasPt) {
          inputcore::cursor(&pt);  // (#3049) 统一光标真值(采样器同源)
          hasPt = inputcore::cursorValid();
        }
        if (hasPt) {
            float nx = (float)(v.dragOffX + (double)pt.x - v.dragStartX);
            float ny = (float)(v.dragOffY + (double)pt.y - v.dragStartY);
            if (nx != v.offsetX || ny != v.offsetY) {
                v.offsetX = nx;  v.offsetY = ny;
                v.targetOffsetX = nx;  v.targetOffsetY = ny;
                v.needsUpdate = true;
            }
        }
    }
    render::Mat4 mvp;
    buildImageMVP_FBO(mvp, v.baseW, v.baseH, v.scale, (float)v.rotation,
                      v.offsetX, v.offsetY, (float)fboW, (float)fboH, shadowPx);
    float dispW = v.baseW * v.scale;
    float dispH = v.baseH * v.scale;
    float shadowPadX = shadowPx / std::max(dispW + shadowPx * 2.0f, 1.0f);
    float shadowPadY = shadowPx / std::max(dispH + shadowPx * 2.0f, 1.0f);
    // (#3487) 1:1点对点采样(与编辑器pointToPoint判据同口径): 显示矩形与纹
    // 理纹素严格1:1且左上角在整数像素界 → 最近邻(两过滤同果=点对点, 防残差
    // 亚像素插值); 其余(降采样纹理/放大/非整数界/旋转)保持线性。
    bool pointToPoint = false;
    {
        int rw = 0, rh = 0;
        render::g_backend->getTextureSize(renderTex, rw, rh);
        const float pl = fboW * 0.5f + v.offsetX - dispW * 0.5f;
        const float pt = fboH * 0.5f + v.offsetY - dispH * 0.5f;
        pointToPoint = rw > 0 && rh > 0 &&
                       (v.rotation == 0 || v.rotation == 180) &&
                       std::abs(dispW - (float)rw) < 0.01f &&
                       std::abs(dispH - (float)rh) < 0.01f &&
                       std::abs(pl - std::round(pl)) < 1e-3f &&
                       std::abs(pt - std::round(pt)) < 1e-3f;
    }

    // (#2847风主令) 矢量线框层叠加(与图片编辑显示完全同构, 见 drawViewerVectorOverlay):
    // 画布→屏幕共用MVP数学 + 画布×ss共用显示RT + premul域插值
    // (#2878) warpMvp: WARP网格路径传主图MVP → 矢量overlay随布料物理变形
    // (#2878) 手势标志=缩放动画/拖动平移/旋转动画/Alt平移动画任一(动画期
    // 区域量化稳定+静定后一次精确重建)
    auto drawVecOverlay = [&](render::Mat4* warpMvp = nullptr,
                              float padX = 0.f, float padY = 0.f) {
        // (#3404) 矢量笔迹恒走GPU AA链(#3389超采样+Lanczos3下采样): 底图
        // (quick/hi-res合成)恒不含烘焙矢量(#3085口径), 与调色参数fp无关;
        // flsShared空=层缓存未就绪(解码中)或FCP动画播放(帧画面自带矢量),
        // 两种情况均无叠加数据, 跳过。
        if (!flsShared) return;
        const float cs = (float)std::max(1, flsShared->canvasW);
        const float showScale = v.baseW > 0 ? v.scale * v.baseW / cs : v.scale;
        const float targetRatio = v.baseW > 0 ? v.targetScale * v.baseW / cs : v.scale;
        bool gestureActive = v.zoomAnimating || v.isDragging ||
                             v.rotAnimating || v.offsetAnimating;
        drawViewerVectorOverlay(*flsShared, fboW, fboH, showScale, targetRatio,
                                gestureActive, (float)v.rotation,
                                v.offsetX, v.offsetY, warpMvp, padX, padY);
    };

    // 快速渲染模式(无GPU/VM) — 4顶点quad替代512²网格(26万顶点软光栅
    // 是WARP最大瓶颈), 且禁用阴影。quad无deform buffer绑定, 平面显示图片。
    // 特效全禁(fx_quality=0)时同样用quad — 布料/柔体已被effectsDisabled
    // 旁路禁用, 512²网格(26万顶点)的变形能力无意义, 纯浪费GPU顶点吞吐。
    // (#2361) 用户授权档(低/中/高)=真跑布料/柔体 → 恢复512²网格与阴影管线。
    extern bool g_fastRenderMode;
    extern bool dx11IsIntelGpu();  // (#2354风主18:50令) 定义在dx11_context.cpp
    extern bool dx11ForceQuadRender();  // (事务#2544) 国产卡deform错乱逃生门
    // (#2354) FCC_DBG_SKIP bit64 诊断: 强制quad — 22ms地板最后定位实验:
    // xin Intel@4K 海天 skip五段+deform禁后主循环282fps但presFps=11(retire
    // 25=GPU仍有~40ms), 剩余嫌疑=renderImage3D的512²mesh渲染图片本身
    // (特效开→恒renderImage3D路径); bit64强制quad(4顶点)看fps是否恢复=
    // mesh成本实锤→Intel授权档mesh降级/quad回退修复方向依据。120帧重读
    // env, 默认0零行为变化。
    static unsigned s_qBits = 0;
    static int s_qFrame = -999999;
    extern int g_frameNo;
    if (g_frameNo - s_qFrame >= 120) {
        s_qFrame = g_frameNo;
        const char* qb = fcc::envGet("FCC_DBG_SKIP");
        s_qBits = (qb && *qb) ? strtoul(qb, nullptr, 0) & 64u : 0u;
    }
    // 视频/动图无布料, 用 quad。音乐封面必须走布料网格, 否则物理/粒子全废。
    // (#2361风主17:01四方格止血) WARP授权档回退quad: 有粒子特效时图片裂成
    // 2×2四块(win10实锤截图, fx=0 quad正常/fx=1 mesh四块, 非确定复现=softbody
    // GPU deform初始化时序竞态嫌疑)。quad无deform buffer绑定=显示正确优先;
    // WARP软光栅上布料变形本就跑不动(16fps), mesh路径收益为负。真GPU不受影响。
    // (#2354风主18:50令) Intel全线同策: xin UHD620安装版(ed84c68e7守卫已含)
    // 仍四方格+拖动40ms延迟 — Intel驱动CS写入的deform buffer数据在VS读出
    // 端错乱(守卫的dispatch计数/容量全过=挡不住), 且512²mesh本身=GPU 40ms
    // 地板。显示正确优先, FCC_INTEL_MESH=1逃生门(诊断/Arc强卡opt-in)。
    // (!isMusic) 音乐封面例外: 布料网格+deform=声浪可视化核心(物理/粒子
    // 依赖网格拓扑, 上行注释"quad则物理/粒子全废") — 严禁功能倒退, 音乐
    // 模式保持完整mesh+deform路径。
    if (aq::fastRenderBypass() || aq::effectsDisabled() || g_fastRenderMode ||
        (dx11IsIntelGpu() && !v.isMusic) || s_qBits || v.isVideo ||
        v.isAnimatedGif ||
        (dx11ForceQuadRender() && !v.isMusic)) {  // (事务#2544) FCC_FORCE_QUAD
        // 阴影与网格拓扑无关: 是PS内UV边距带的高斯衰减输出(ps.hlsl/backend_fs.glsl),
        // quad同样成立; 且阴影只多画图像外一圈半透明像素, 无额外draw call,
        // 不损quad化省顶点的收益 → 视频模式用与图片模式一致判据(shadowEnabled&&!aqOff)。
        // (#2361) WARP软光栅逐像素exp()开销大 — 仅旁路态禁用, 授权档恢复。
        if (aq::fastRenderBypass()) shadowPx = 0.0f;  // MVP也不含阴影边距(与禁用阴影一致)
        buildImageMVP_FBO(mvp, v.baseW, v.baseH, v.scale, (float)v.rotation,
                          v.offsetX, v.offsetY, (float)fboW, (float)fboH,
                          shadowPx);
        shadowPadX = shadowPx / std::max(dispW + shadowPx * 2.0f, 1.0f);
        shadowPadY = shadowPx / std::max(dispH + shadowPx * 2.0f, 1.0f);

        // VR 立体重投影参数 — 正规VR眼镜渲染管线(贴球面+透视相机):
        // mpv 纹理此时是单眼镜像帧(stereo3d 分离), PS 内按投影模型(equirect180/
        // equirect360)反重映射到球面方向, 经 yaw/pitch 透视相机采样 → 无畸变输出,
        // 视角旋转=uniform 更新(零成本)。输出窗口=图片显示矩形(方形帧即方形窗)。
        {
            int vrMode = (v.isVideo || v.isAnimatedGif)
                             ? g_overlay.vrStereoModeFor(v.currentSource) : 0;
            float vrProj = 0.f;   // 0=关 1=equirect180(VR180) 2=equirect360
            if (vrMode == 3 || vrMode == 4) vrProj = 1.f;
            else if (vrMode == 5 || vrMode == 6) vrProj = 2.f;
            // 输出水平FOV可调(g_config.vrFovDeg, 菜单"VR/视野"): 透视自然度与
            // 视野宽度的权衡 — 小FOV边缘畸变小, 大FOV视野大但rectilinear拉伸感强。
            // 末两参: eyeHalf(占位, 未用) + outProj(输出投影,
            // 圆柱模式转动视角畸变恒定)。
            const float kDeg2Rad = kPi / 180.0f;
            float tanHalf = tanf(g_config.vrFovDeg * 0.5f * kDeg2Rad);
            render::g_backend->setVrViewParams(
                (int)vrProj, v.vrYaw, v.vrPitch, tanHalf, 1.5707964f,
                dispW > 1.0f ? dispH / dispW : 1.0f,
                g_config.vrOutProj == 1 ? 1.0f : 0.0f);
        }

        static render::MeshHandle s_fastQuad = render::INVALID_MESH;
        if (s_fastQuad == render::INVALID_MESH)
            s_fastQuad = render::g_backend->createQuadMesh();
        if (s_fastQuad != render::INVALID_MESH) {
            render::g_backend->setNearestFilter(pointToPoint);   // (#3487)1:1点对点
            render::g_backend->renderMesh(s_fastQuad, renderTex, mvp, 1.0f,
                                  shadowPadX, shadowPadY,
                                  (imageShadowEnabled() && !aqShadowOff && !aq::fastRenderBypass())
                                      ? g_config.shadowOpacity : 0.0f);
            render::g_backend->setNearestFilter(false);   // 恢复线性(矢量叠加默认口径)
            if (outDrawn) *outDrawn = true;
            drawVecOverlay();   // (#2847) 矢量层叠加(与编辑同构)
            return;
        }
    }

    render::g_backend->setNearestFilter(pointToPoint);   // (#3487)1:1点对点
    render::g_backend->renderMesh(g_mesh, renderTex, mvp, 1.0f,
                          shadowPadX, shadowPadY,
                          (imageShadowEnabled() && !aqShadowOff)
                              ? g_config.shadowOpacity : 0.0f);
    render::g_backend->setNearestFilter(false);   // 恢复线性(矢量叠加默认口径)
    if (outDrawn) *outDrawn = true;
    drawVecOverlay(&mvp, shadowPadX, shadowPadY);   // (#2878十一轮) mesh变形载体:
    // 主图mvp+pad复合uvRect采样与看图/编辑同一张区域RT(矢量随布料逐位对齐)
}

// (#2847) 返回true=本帧确有可见内容上屏(图片/编辑场景/退出交接覆盖任一)。
// 主循环据此决定是否Present — 未绘制的帧透明底=露出桌面(闪烁)。
bool renderImage3D_Dynamic(int winX, int winY, int fboW, int fboH) {
    bool viewFresh = false;
    bool drawn = false;
    renderImageViewFrame(winX, winY, fboW, fboH, &viewFresh, &drawn);
    // (#2834风主令) 退出编辑→看图无缝切换: 先用编辑模式的场景FB 1:1覆盖看图画面
    // (遮住尚未用编辑后数据重渲的旧内容), 看图侧重渲完成即释放交接。
    // (#2847) 释放还须本帧真画了内容 — 否则空帧释放=透明帧上屏露桌面
    if (editor::drawExitHandoverFB(winX, winY, fboW, fboH, viewFresh && drawn))
        drawn = true;
    return drawn;
}

// ============================================================================
// ImGui 帧渲染
// ============================================================================
static double getTimeNow() { return platformGetTime(); }

// (#2957) 看图模式 .fcc 画布旋转/翻转标记的评估状态(见 updateViewerFrameLogic):
// 评估幂等=每次从用户态权威源(imageRotations/overlay flip 每图持久化)重算,
// 不做账目式剥离 — enterEditor 清零 v.rotation 会打破账目(错减), 而权威源
// 始终自洽。gen=0 强制下次重新评估(enterEditor 经 viewerResetCanvasOrientEval)。
namespace {
std::string g_orientEvalPath;   // 本会话评估过的图(变化=新图重评估)
uint64_t g_orientEvalGen = 0;   // 评估时的缓存代数
}
void viewerResetCanvasOrientEval() { g_orientEvalGen = 0; }

// (#2957 #15089) 图片显示区域AABB统一口径(声明见 viewer.h)。编辑器态必须走画布
// 屏幕rect: 文档画布旋转/翻转标记在 ctx.canvasRot, 而 v.rotation 编辑态恒0 —
// 各处自带公式(v.baseW/baseH×scale + v.rotation)在编辑态给出未旋转矩形,
// F11截屏/窗口区域/缩略图按它裁切 → 旋转90°/270°文档画面残缺。
bool viewerImageAreaScreen(float& l, float& t, float& r, float& b) {
    const auto& v = g_viewer;
    if (!v.dimsLoaded || v.baseW <= 0 || v.baseH <= 0) return false;
    if (editor::isEditorActive()) {
        const auto& ctx = editor::editorCtx();
        if (ctx.canvasW > 0 && ctx.canvasH > 0) {
            float x, y, w, h;
            ctx.getCanvasScreenRect(x, y, w, h);   // 含画布旋转/翻转(90°/270°互换)
            l = x; t = y; r = x + w; b = y + h;
            return w > 0 && h > 0;
        }
    }
    float cx = v.screenW * 0.5f + v.offsetX;
    float cy = v.screenH * 0.5f + v.offsetY;
    float halfW = v.baseW * v.scale * 0.5f;
    float halfH = v.baseH * v.scale * 0.5f;
    float rad = (float)v.rotation * kPi / 180.0f;
    float c = fabsf(cosf(rad)), s = fabsf(sinf(rad));
    float bbW = halfW * c + halfH * s;
    float bbH = halfW * s + halfH * c;
    l = cx - bbW; t = cy - bbH; r = cx + bbW; b = cy + bbH;
    return bbW > 0 && bbH > 0;
}

void updateViewerFrameLogic() {
    auto& v = g_viewer;
    v.currentTime = getTimeNow();

    // (#2957) .fcc 文档画布旋转/翻转标记 → 看图显示基线(幂等):
    // 编辑器保存的标记在打开时并入 v.rotation/v.flipH(渲染与全部交互立即
    // 生效)。用户已动过旋转/翻转(每图持久化 imageRotations/flip 有记录)则
    // 尊重用户偏好不并入(用户显式回正=覆盖文档标记)。评估无条件从权威源
    // 重算用户态(v.rotation=持久化记录或0)再并入 — 幂等不叠加不残留,
    // enterEditor 清零/编辑保存重存(gen变化)后自动重新评估。
    // 触发: 切图(path变化)/图层缓存代数变化/编辑器进入(reset)。
    // 折算(看图帧级镜像链 MirrorX·T·R(vrot)·S ↔ 文档模型链 T·R(φ)·S·F):
    //   无翻转(φ,0,0)→(+φ,不翻); 双翻转F=R(180)→(φ+180,不翻);
    //   仅FH→(-φ,翻); 仅FV→(-φ-180,翻)。
    {
        if (v.currentSource != g_orientEvalPath) {
            g_orientEvalPath = v.currentSource;
            g_orientEvalGen = 0;   // 触发新图重新评估
            v.clearOrientFit();    // (#2957) 换图撤销上一图旋转溢出的收缩系数
        }
        uint64_t gen = fcp::fcpCacheGeneration();
        if (!editor::isEditorActive() && !v.currentSource.empty() &&
            v.dimsLoaded && gen != g_orientEvalGen) {
            g_orientEvalGen = gen;
            // 用户态权威源: 每图持久化(showImage 导航时 setCurrentImage 载入,
            // 用户按键旋转/翻转时同步写入) — 记录含并入量的绝对方向
            // (用户离开时的画面), 无记录=默认 0/无翻转。
            std::string normSrc = v.currentSource;
            for (auto& c : normSrc) if (c == '\\') c = '/';
            auto it = v.imageRotations.find(normSrc);
            bool userRotated = it != v.imageRotations.end();
            bool userFlipped = g_overlay.flipHFor(v.currentSource);
            v.rotation = userRotated ? it->second : 0;
            v.flipH = userFlipped;
            if (!userRotated && !userFlipped) {
                // 纯用户态=默认 → .fcc 文档标记并入(文档方向=显示基线)
                // (#3002) 逐页条目 source 含 "#pN": 画布标记是文档级属性, 按物理路径读
                std::string orientPath;
                int orientPage = -1;
                splitSourcePageKey(v.currentSource, orientPath, orientPage);
                std::string ext = orientPath;
                auto dot = ext.find_last_of('.');
                if (dot != std::string::npos) {
                    ext = ext.substr(dot);
                    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
                }
                fcp::FcpCanvasOrient co;
                if (ext == ".fcc" && fcp::loadFcpCanvasOrient(orientPath, co) &&
                    !co.isDefault()) {
                    int phi = co.rot;
                    int dRot; bool dFlip;
                    if (!co.flipH && !co.flipV)      { dRot = phi; dFlip = false; }
                    else if (co.flipH && co.flipV)   { dRot = phi + 180; dFlip = false; }
                    else if (co.flipH)               { dRot = -phi; dFlip = true; }
                    else                             { dRot = -phi - 180; dFlip = true; }
                    v.rotation = ((dRot % 360) + 360) % 360;
                    v.flipH = dFlip;
                    v.rotAnimTarget = (float)v.rotation;
                    v.rotAnimating = false;
                    v.needsUpdate = true;
                    dbgPrint("[viewer] .fcc画布标记并入: rot=%d flipH=%d(%s)\n",
                             (int)std::lround(v.rotation), v.flipH ? 1 : 0,
                             v.currentSource.c_str());
                }
            }
            // (#2957 #15079/#15082) 显示区域随旋转口径更新: 并入或用户记录得到的
            // rotation 使显示宽高互换, calcBaseSize未旋转口径溢出 → 缩到fitMargin
            // 可视区(只缩不放)。每次评估一次(非每帧), 幂等。
            v.refitScaleForOrient(v.isRotated90());
        }
    }

    // (#2957 #15089) 窗口尺寸变化 → 按当前显示方向重fit。calcBaseSize/收缩系数只在
    // 评估时点算过, 放大窗口后 base 变大而 90°/270° 显示宽高互换溢出无人修正 →
    // 画面被裁切(编辑器态合成角=viewer旋转+文档画布标记)。
    {
        static float s_orientFitW = 0.f, s_orientFitH = 0.f;
        if (v.screenW > 0 && v.screenH > 0 &&
            (v.screenW != s_orientFitW || v.screenH != s_orientFitH)) {
            s_orientFitW = v.screenW; s_orientFitH = v.screenH;
            bool rot90 = v.isRotated90();
            if (editor::isEditorActive()) {
                const auto& ctx = editor::editorCtx();
                int r = ((int)std::lround(ctx.edViewRotDeg()) % 360 + 360) % 360;
                rot90 = (r % 180) == 90;
            }
            v.refitScaleForOrient(rot90);
        }
    }

    // (#2948) 渲染绑定泄漏审计告警上屏: 渲染线程在 draw 前查到"shader 声明的 CB
    // 槽位未绑/尺寸不符(他趟遗留)"即投递摘要, 此处以橙条显示 — Release 下日志
    // 默认关闭, toast 是用户唯一可见通道(不再"静默渲染错误")。
    std::string slotWarn;
    if (dx11slot::takePendingWarning(slotWarn)) {
        v.showToast(slotWarn, 8.0, kToastColReloadFail, "slotcheck");
        dbgPrint("[slotcheck] 告警已投递 UI(toast): %s\n", slotWarn.c_str());   // 链路留痕
    }

    // 幻灯片模式 — 每间隔切下一张（图片/GIF/内置动画等看图内容）
    // 切到视频/音乐（showImage 同步置位 isVideo/isMusic）或进入编辑器时
    // 自动停止；列表空防御性停止。主循环脏标志已放行保证 tick 连续运行。
    if (v.slideshowActive) {
        if (editor::isEditorActive() || v.images.empty()) {
            v.slideshowActive = false;
            v.showToast(_("幻灯片: 关"));
            v.needsUpdate = true;
        } else if (v.isVideo || v.isMusic) {
            // 幻灯片自动切到媒体文件（或用户在幻灯片中切到）→ 停止，
            // 让视频/音乐按自身逻辑播放（避免3秒后被强行切走）
            v.slideshowActive = false;
            v.showToast(_("幻灯片: 关"));
            v.needsUpdate = true;
        } else if (v.currentTime >= v.slideshowNextTime) {
            showImageSkipSmall(1);
            // 计时重置在 showImage 内统一处理（手动切图同样重置）；
            // 单图列表/同图早退路径不会走到重置 → 此处兜底防每帧空调用
            if (v.currentTime >= v.slideshowNextTime)
                v.slideshowNextTime = v.currentTime +
                    std::max(1.0f, g_config.slideshowInterval);
        }
    }

    // 缩放动画
    if (v.zoomAnimating && !v.isDragging) {
        float lerp = 0.4f;
        float diff = v.targetScale - v.scale;
        if (std::abs(diff) < 0.001f) {
            v.scale = v.targetScale;
            v.zoomAnimating = false;
        } else {
            float oldScale = v.scale;
            v.scale += diff * lerp;
            // 编辑器模式: 严禁跳过50%整数倍(actualZoom空间), 若跨过则吸附
            if (editor::isEditorActive()) {
                float ratio = (v.currentNaturalW>0 && v.baseW>0) ?
                    (float)v.currentNaturalW / v.baseW : 1.0f;
                float oldZ = oldScale / ratio, newZ = v.scale / ratio;
                float lo = std::min(oldZ, newZ), hi = std::max(oldZ, newZ);
                float snapZ = std::ceil(lo * 2.f) * 0.5f;
                if (snapZ > lo + 0.001f && snapZ <= hi) {
                    if ((newZ < oldZ && snapZ < oldZ) || (newZ > oldZ && snapZ > oldZ))
                        v.scale = snapZ * ratio;
                }
            }
            float cx = v.screenW * 0.5f, cy = v.screenH * 0.5f;
            float mx = (float)v.zoomAnimMouseX, my = (float)v.zoomAnimMouseY;
            v.offsetX = mx - cx - (mx - cx - v.offsetX) * (1.0f + (v.scale - oldScale) / oldScale);
            v.offsetY = my - cy - (my - cy - v.offsetY) * (1.0f + (v.scale - oldScale) / oldScale);
        }
    } else if (v.isDragging && v.zoomAnimating) {
        v.zoomAnimating = false;
        v.scale = v.targetScale;
    }

    // 旋转动画
    if (v.rotAnimating) {
        float t = std::min((float)(v.currentTime - v.rotAnimStartTime) / g_config.zoomAnimDuration, 1.0f);
        float eased = 1.0f - (float)std::pow(1.0f - t, 3);
        v.rotation = (int)(v.rotAnimStartRot + (v.rotAnimTarget - v.rotAnimStartRot) * eased);
        if (t >= 1.0f) {
            // 归一化到 [0, 360)，避免负旋转角度导致后续取模判断出错
            v.rotation = ((int)std::round(v.rotAnimTarget) % 360 + 360) % 360;
            v.rotAnimating = false;
            // (#2797 风主令: 旋转完成后缩略图必须为最终角度) 旋转持久化与
            // 缩略图请求发生在动画启动时(0°附近), 动画期采集只截到中间
            // 角度; 结束沿触发终态采集(复用单入口, 1s 节流+尾随保证落实;
            // 视频wid直通无动画, 编辑器有自己的旋转保存链, 均跳过)。
            if (!v.isVideo && !v.currentSource.empty() && !editor::isEditorActive())
                capture::requestThumbnailUpdate(v.currentSource);
        }
    }

    // Alt+方向键平滑移动插值
    if (v.offsetAnimating) {
        float lerp = 0.35f;
        float dx = v.targetOffsetX - v.offsetX;
        float dy = v.targetOffsetY - v.offsetY;
        if (std::abs(dx) < 0.5f && std::abs(dy) < 0.5f) {
            v.offsetX = v.targetOffsetX;
            v.offsetY = v.targetOffsetY;
            v.offsetAnimating = false;
        } else {
            v.offsetX += dx * lerp;
            v.offsetY += dy * lerp;
        }
        v.needsUpdate = true;
    }

    // 信息栏：鼠标贴近屏幕顶部边缘(kInfoBarTopEdgeH=8px)时才显示（即使隐藏）
    // 触发区=屏幕顶部边缘条(8px)而非整个信息栏高度(32px), 避免鼠标经过
    // 信息栏区域底部/图片上部误弹出; 与 platform_win32 命中区域顶部触发条
    // 及 input_handler 贴顶唤醒一致。
    // 信息栏已显示时，鼠标悬停在信息栏本体(g_infoBarH，随字号自适应)上保持显示，
    // 防止阅读信息期间超时消失；移出后到时隐藏，需再贴顶重新触发。
    {
        float triggerH = v.infoBarVisible ? g_infoBarH : kInfoBarTopEdgeH;
        if (v.lastMouseY >= 0 && v.lastMouseY < triggerH &&
            v.lastMouseX >= 0 && v.lastMouseX < v.screenW) {
            v.showInfoBar();
        }
    }

    // 编辑器模式: 信息栏持续显示（自动隐藏但鼠标移动时刷新）
    if (editor::isEditorActive()) {
        v.showInfoBar();
    }

    // 图片隐藏模式的互斥场景自动恢复 —
    // 编辑器需要画布/图层可见；桌面壁纸模式图片即壁纸不可隐藏；
    // 设置类窗口被键盘误开（渲染已被跳过）→ 恢复图片避免"隐形窗口挡输入"。
    if (v.imageHidden && (editor::isEditorActive() || desktopWallpaperIsActive() ||
                          isSettingsOpen() || isPhysicsParamsOpen() ||
                          isCurvePhysicsOpen() || isAssocPromptOpen() ||
                          crashrep::isCrashReportWindowOpen())) {
        v.imageHidden = false;
        v.needsUpdate = true;
        dbgPrint("[#1857] 编辑器/壁纸/设置窗口激活，自动取消图片隐藏\n");
    }

    // 信息栏自动隐藏
    if (v.infoBarVisible && v.currentTime > v.infoBarHideTime)
        v.infoBarVisible = false;

    // 图片右上角最小化/关闭按钮 悬浮淡入/淡出
    // 唤醒：进入触发区时 input_handler(trackCursor) 置 needsUpdate；
    // 此处在渲染帧内推进透明度动画，动画未完成期间持续置 needsUpdate
    // （离开触发区后淡出仍能获得连续渲染帧）。
    {
        bool hovered = imgCornerHovered();
        float target = hovered ? 1.0f : 0.0f;
        if (s_imgCornerAlpha != target) {
            float dt = (float)(v.currentTime - s_imgCornerLastT);
            if (dt < 0.0f) dt = 0.0f;
            if (dt > 0.25f) dt = 0.25f;
            s_imgCornerLastT = v.currentTime;
            // 淡入 ~0.13s / 淡出 ~0.2s（线性），到达目标即吸附
            float speed = target > s_imgCornerAlpha ? 8.0f : 5.0f;
            float step = speed * dt;
            float diff = target - s_imgCornerAlpha;
            if (std::abs(diff) <= step)
                s_imgCornerAlpha = target;
            else
                s_imgCornerAlpha += (diff > 0.0f ? step : -step);
            v.needsUpdate = true; // 动画期间保持渲染
        } else {
            s_imgCornerLastT = v.currentTime;
        }
    }

    // (#3078 #15550) 图片左下角「关于」徽标淡入/淡出 — 同右上角按钮语义:
    // 进入触发区由输入路径(trackCursor)唤醒, 此处推进动画并续帧(离开后淡出)。
    cornerabout::tickFade();

    // FPS 计算（必须每展示帧计数，不能跟 ImGui 降频）
    // #9656 口径: 主循环率 (loopFps)。排队语义 Present 下主循环被 GPU 反压
    // 步进, 主循环率=呈现率, 单一数字诚实; FCC_PRESENT_MODE=2 渲染门控下
    // 主循环率=程序真实性能(输入响应/逻辑吞吐), 呈现率(presFps)日志诊断。
    {
        extern double dx11GetLoopFps();
        double lf = dx11GetLoopFps();
        if (lf > 0.0) v.fps = lf;
    }
}

// ============================================================================
// EXIF 后台读取（#2351 图片交互优先）
// 旧实现在 renderFrame 渲染关键路径同步跑 WIC 全流程（CreateDecoder +
// metadata 解析），每张新图首帧实测阻塞 100~160ms（弱 CPU + Defender
// 扫描放大）→ 看图翻页节奏被砸断。改为：LRU miss 时投递后台线程读取，
// 完成后经队列回主线程插 LRU 并 needsUpdate 刷新信息栏（首帧信息栏
// 暂无 EXIF 段，~百 ms 后自动补上，视觉无损）。
// ============================================================================
namespace {
struct ExifInfo {
    std::string camera;   // Make + Model
    std::string lens;     // LensModel
    std::string fnum;     // 光圈 f/x.x
    std::string exposure; // 快门速度
    std::string iso;      // ISO
    std::string focalLen; // 焦距 mm
    std::string dateTime; // 拍摄时间（EXIF DateTimeOriginal）
};
struct ExifEntry {
    fs::path::string_type pathNative;  // key: entry path native
    ExifInfo info;
    bool valid = false;
    std::string leftInfo;              // 预格式化显示串
};
std::vector<ExifEntry> s_exifLru;      // front = 最近使用（仅主线程）

std::mutex s_exifBgMu;
std::set<fs::path::string_type> s_exifBgInFlight;
std::vector<ExifEntry> s_exifBgDone;   // 后台完成队列（主线程消费）

/// WIC EXIF 读取 + leftInfo 预格式化（在工作线程执行）。
/// 读不到字段时 entry.valid=false（与旧同步实现语义一致）。
ExifEntry exifReadBackground(const fs::path::string_type& nativePath) {
    ExifEntry entry;
    entry.pathNative = nativePath;
#ifdef _WIN32
    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IWICImagingFactory* factory = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                  CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    if (SUCCEEDED(hr) && factory) {
        std::wstring wpath = nativePath;
        IWICBitmapDecoder* pDecoder = nullptr;
        hr = factory->CreateDecoderFromFilename(wpath.c_str(), nullptr,
              GENERIC_READ, WICDecodeMetadataCacheOnDemand, &pDecoder);
        if (SUCCEEDED(hr) && pDecoder) {
            IWICBitmapFrameDecode* pFrame = nullptr;
            if (SUCCEEDED(pDecoder->GetFrame(0, &pFrame)) && pFrame) {
                IWICMetadataQueryReader* pReader = nullptr;
                if (SUCCEEDED(pFrame->GetMetadataQueryReader(&pReader)) && pReader) {
                    PROPVARIANT pv;
                    // AI生成图(ComfyUI等)会把整份工作流JSON写进Make/Model
                    // (如 workflow:{"id":... 7KB+), 当相机型号显示会刷屏 —
                    // 合法相机/镜头字段是短的可打印字符串, 过滤JSON/超长/非打印
                    auto readStr = [&](const wchar_t* query, std::string& out) {
                        PropVariantInit(&pv);
                        if (SUCCEEDED(pReader->GetMetadataByName(query, &pv)) && pv.vt == VT_LPSTR) {
                            if (pv.pszVal) {
                                std::string s = pv.pszVal;
                                bool ok = s.size() <= 100; // 相机/镜头/时间字段不会超长
                                if (ok && (s.find('{') != std::string::npos ||
                                           s.rfind("workflow:", 0) == 0 ||
                                           s.rfind("prompt:", 0) == 0))
                                    ok = false;
                                if (ok) {
                                    for (unsigned char c : s) {
                                        if (c < 0x20 || c == 0x7F) { ok = false; break; }
                                    }
                                }
                                if (ok) out = s;
                            }
                        }
                        PropVariantClear(&pv);
                    };
                    auto readUI16 = [&](const wchar_t* query, std::string& out) {
                        PropVariantInit(&pv);
                        if (SUCCEEDED(pReader->GetMetadataByName(query, &pv)) && pv.vt == VT_UI2) {
                            char b[32]; snprintf(b, sizeof(b), "%u", pv.uiVal); out = b;
                        }
                        PropVariantClear(&pv);
                    };
                    auto readUI4 = [&](const wchar_t* query, std::string& out) {
                        PropVariantInit(&pv);
                        if (SUCCEEDED(pReader->GetMetadataByName(query, &pv)) && (pv.vt == VT_UI4 || pv.vt == VT_UI2)) {
                            unsigned val = (pv.vt == VT_UI4) ? pv.ulVal : pv.uiVal;
                            char b[32]; snprintf(b, sizeof(b), "%u", val); out = b;
                        }
                        PropVariantClear(&pv);
                    };
                    char tmp2[64];
                    auto readRational = [&](const wchar_t* query, std::string& out) {
                        PropVariantInit(&pv);
                        if (SUCCEEDED(pReader->GetMetadataByName(query, &pv)) && pv.vt == VT_UI8) {
                            ULARGE_INTEGER uli; uli.QuadPart = pv.uhVal.QuadPart;
                            unsigned num = uli.LowPart, den = uli.HighPart;
                            if (den > 0) {
                                if (num % den == 0)
                                    snprintf(tmp2, sizeof(tmp2), "%.0f", (double)num / den);
                                else
                                    snprintf(tmp2, sizeof(tmp2), "%.1f", (double)num / den);
                                out = tmp2;
                            }
                        }
                        PropVariantClear(&pv);
                    };

                    std::string make, model;
                    readStr(L"/app1/ifd/{ushort=271}", make);              // Make
                    readStr(L"/app1/ifd/{ushort=272}", model);             // Model
                    readStr(L"/app1/ifd/exif/{ushort=36867}", entry.info.dateTime); // DateTimeOriginal
                    // LensModel: may be in EXIF or in IFD depending on camera
                    readStr(L"/app1/ifd/exif/{ushort=42036}", entry.info.lens);
                    if (entry.info.lens.empty())
                        readStr(L"/app1/ifd/{ushort=42036}", entry.info.lens);

                    // RATIONAL fields: WIC returns VT_UI8 (hi=dword=denominator, lo=dword=numerator)
                    readRational(L"/app1/ifd/exif/{ushort=33437}", entry.info.fnum);      // FNumber
                    readRational(L"/app1/ifd/exif/{ushort=37386}", entry.info.focalLen);  // FocalLength

                    // ExposureTime is RATIONAL: format as "1/200" or "0.5" (与旧同步实现逐字一致)
                    {
                        PropVariantInit(&pv);
                        if (SUCCEEDED(pReader->GetMetadataByName(L"/app1/ifd/exif/{ushort=33434}", &pv)) && pv.vt == VT_UI8) {
                            ULARGE_INTEGER uli; uli.QuadPart = pv.uhVal.QuadPart;
                            unsigned num = uli.LowPart, den = uli.HighPart;
                            if (den > 0 && num > 0) {
                                if (num == 1) {
                                    snprintf(tmp2, sizeof(tmp2), "1/%d", den);
                                } else if (den == 1) {
                                    snprintf(tmp2, sizeof(tmp2), "%.1f", (double)num);
                                } else {
                                    // Try to express as 1/N (common for fast shutter)
                                    double val = (double)num / den;
                                    if (val < 1.0 && val > 0) {
                                        int inv = (int)(1.0 / val + 0.5);
                                        snprintf(tmp2, sizeof(tmp2), "1/%d", inv);
                                    } else {
                                        snprintf(tmp2, sizeof(tmp2), "%.1f", val);
                                    }
                                }
                                entry.info.exposure = tmp2;
                            }
                        }
                        PropVariantClear(&pv);
                    }

                    // ISOSpeedRatings: SHORT array, WIC returns VT_UI2
                    readUI16(L"/app1/ifd/exif/{ushort=34855}", entry.info.iso);

                    // 组合相机 = Make + Model
                    if (!model.empty()) {
                        entry.info.camera = make.empty() ? model : (make + " " + model);
                    } else if (!make.empty()) {
                        entry.info.camera = make;
                    }
                    pReader->Release();
                    entry.valid = true;
                }
                pFrame->Release();
            }
            pDecoder->Release();
        }
        factory->Release();
    }
    if (SUCCEEDED(hrCo)) CoUninitialize();
#endif
    // 预格式化显示串（字段格式化与旧同步实现一致）
    if (entry.valid) {
        // 光圈格式
        if (!entry.info.fnum.empty())
            entry.info.fnum = "f/" + entry.info.fnum;
        // 焦距单位
        if (!entry.info.focalLen.empty())
            entry.info.focalLen += "mm";
        // 快门格式
        if (!entry.info.exposure.empty())
            entry.info.exposure += "s";

        std::string& li = entry.leftInfo;
        const char* sep = "  |  ";
        if (!entry.info.camera.empty()) li += entry.info.camera;
        std::string params;
        auto appendP = [&](const std::string& x) {
            if (x.empty()) return;
            if (!params.empty()) params += " ";
            params += x;
        };
        appendP(entry.info.fnum);
        appendP(entry.info.exposure);
        if (!entry.info.iso.empty()) appendP("ISO" + entry.info.iso);
        appendP(entry.info.focalLen);
        if (!params.empty()) {
            if (!li.empty()) li += sep;
            li += params;
        }
        if (!entry.info.lens.empty()) {
            if (!li.empty()) li += sep;
            li += entry.info.lens;
        }
        if (!entry.info.dateTime.empty()) {
            if (!li.empty()) li += sep;
            li += entry.info.dateTime;
        }
    }
    return entry;
}

/// 投递后台 EXIF 读取（去重：在飞/已排队不重复）。仅主线程调用。
void exifRequestBackground(const fs::path::string_type& nativePath) {
    {
        std::lock_guard<std::mutex> lk(s_exifBgMu);
        if (s_exifBgInFlight.count(nativePath)) return;
        s_exifBgInFlight.insert(nativePath);
    }
    std::thread([nativePath]() {
        ExifEntry e = exifReadBackground(nativePath);
        std::lock_guard<std::mutex> lk(s_exifBgMu);
        s_exifBgDone.push_back(std::move(e));
    }).detach();
}
}  // namespace

bool shouldRebuildImGui(double now, double minIntervalSec) {
    static double s_lastBuild = -1e9;
    // (#2665风主令) 手势期(拖动/缩放/旋转/平移/曲线拖点)每圈建帧:
    // g_viewer.fps是滑动均值, 静止期主循环节拍250ms→fps≈4Hz, 拖动开始后
    // 均值恢复需数百ms, 期间ImGui建帧被钳4Hz=面板拖影/巨大延迟实锤
    // (视频渲染不依赖建帧=流畅, 面板4Hz=狗屎对比)。手势期主循环已由
    // vsync/内容帧节律限频(main_dx11 9107), 建帧不超频, 恒建=零延迟跟随。
    if (g_viewer.isDragging || g_viewer.zoomAnimating || g_viewer.rotAnimating ||
        g_viewer.offsetAnimating || g_overlay.isDraggingPoint ||
        g_overlay.isDraggingCurve || g_overlay.skyLineDragging) {
        s_lastBuild = now;
        return true;
    }
    // 图片/Present 可不限帧；ImGui 建帧单独限速：
    //   - 上限 120fps（minIntervalSec 默认 1/120）
    //   - 且不超过当前主循环 FPS（g_viewer.fps）
    constexpr double kImGuiMaxHz = 120.0;
    double maxHz = kImGuiMaxHz;
    if (minIntervalSec > 1e-6) {
        double fromArg = 1.0 / minIntervalSec;
        if (fromArg < maxHz)
            maxHz = fromArg;
    }
    double mainHz = g_viewer.fps;
    if (mainHz >= 1.0 && mainHz < maxHz)
        maxHz = mainHz;
    // (#2351 图片交互优先) 整体帧率<30 时 ImGui 建帧降到 15fps：
    // 弱 GPU 上 UI 建帧(ImGui NewFrame/Render/提交)挤占图片渲染预算，
    // 交互拖动/缩放优先保画面帧率；真实口径=呈现率（无样本回退主循环率）。
    {
        extern double dx11GetPresentedFps();
        double presHz = 0.0;
        presHz = dx11GetPresentedFps();
        double realHz = (presHz > 0.5) ? presHz : mainHz;
        if (realHz >= 1.0 && realHz < 30.0)
            maxHz = (maxHz > 15.0) ? 15.0 : maxHz;
    }
    if (maxHz < 1.0)
        maxHz = 1.0;
    const double interval = 1.0 / maxHz;
    if ((now - s_lastBuild) >= interval) {
        s_lastBuild = now;
        return true;
    }
    return false;
}

// ============================================================================
// (#12283) 视频画面真实上屏帧率 — 信息栏视频/动图模式数据源
// 口径: 主循环消费到"新视频帧"并写入显示纹理的节奏。renderVideoFrame 的
// frameRendered=true 仅在消费新帧时成立(三条消费路径均版本门控
// m_frameVersion!=m_consumedVersion, GL 版 renderToFBO 以
// MPV_RENDER_UPDATE_FRAME 门控)，消费后本渲染 pass 随即 Present 上屏
// → 消费节奏 = 画面实际更新上屏节奏。
// 与 mpv estimated-vf-fps(解码产出估计)的差异 — 本统计如实反映:
//   主循环节流跳帧 → 降低; 暂停/无新帧 → 归零(mpv 估计保持旧值, 不真实)。
// 截帧(input_handler)/插件回退(plugin_host)/壁纸(desktop_wallpaper)的
// renderToSW 调用不经 renderVideoFrame, 不污染本统计。
// ============================================================================
static double s_videoShownFps = 0.0;      // 当前窗口统计值
static double s_videoFrameWinT = -1e9;    // 1s 统计窗口起点
static unsigned s_videoFrameWinN = 0;     // 窗口内新帧计数
static double s_videoLastFrameT = -1e9;   // 最近一次新帧消费时刻
// (#2654) 本主循环迭代是否消费到新视频/动图帧(主线程单点, 取后即清)
static bool s_videoFrameConsumedThisIter = false;
bool consumeVideoFrameFlag() {
    const bool v = s_videoFrameConsumedThisIter;
    s_videoFrameConsumedThisIter = false;
    return v;
}
// 节拍门生效期: 播放中(非暂停)且最近0.3s内有新帧到达 — 此期间无新帧的迭代
// 不必Present(旧实现每迭代都Present=61次/s>刷新60, FLIP_DISCARD把未上屏的
// 解码帧挤掉→画面更新率掉到58~59); 暂停/无新帧期不生效(UI仍需持续上屏)。
bool videoPacingGateActive() {
    if (!(g_viewer.isVideo || g_viewer.isAnimatedGif)) return false;
    if (mediaPlaybackPaused()) return false;   // 暂停期UI需持续上屏(交互最高优先级)
    return platformGetTime() - s_videoLastFrameT < 0.30;
}

static void countVideoFrameShown() {
    double now = platformGetTime();
    s_videoLastFrameT = now;
    s_videoFrameConsumedThisIter = true;
    s_videoFrameWinN++;
    if (s_videoFrameWinT < 0.0) s_videoFrameWinT = now;
    if (now - s_videoFrameWinT >= 1.0) {
        s_videoShownFps = (double)s_videoFrameWinN / (now - s_videoFrameWinT);
        s_videoFrameWinT = now;
        s_videoFrameWinN = 0;
    }
}
static double videoShownFps() {
    // 暂停/停止: 超过 1.5s 无新帧 → 画面更新率=0(诚实读数,
    // 与图片模式静止 presentedFps=0 口径一致; 阈值 > 1s 窗口,
    // 低帧率视频(≥6fps)播放中不会误归零)
    if (platformGetTime() - s_videoLastFrameT > 1.5) return 0.0;
    return s_videoShownFps;
}
// 导出(env 诊断键 media.videoShownFps / 信息栏数据源)
double renderVideoShownFps() { return videoShownFps(); }

// (#2876) hover 提示弹出位置 — 精确复刻原 ImGui tooltip 位置算法
// (FindBestWindowPosForPopup tooltip 路径, imgui.cpp): 默认鼠标右下
// (16,10), 避让光标矩形(左上-16/-8~右下+24/+24), 空间不足按
// Right/Down/Up/Left 方向翻转, 全放不下回退鼠标+(2,2)。与原 tooltip 的
// 差异仅一点: 锚点用触发时鼠标位置(显示后不跟随鼠标移动, 风主令)。
static ImVec2 hoverTipPosLikeImGui(float mx, float my, float boxW, float boxH,
                                   float screenW, float screenH)
{
    const ImVec2 refPos(mx, my);
    const ImVec2 tooltipPos(mx + 16.0f, my + 10.0f);   // TOOLTIP_DEFAULT_OFFSET_MOUSE
    const ImVec2 outerMax(screenW, screenH);
    const ImVec2 baseClamped(
        ImClamp(tooltipPos.x, 0.0f, outerMax.x - boxW),
        ImClamp(tooltipPos.y, 0.0f, outerMax.y - boxH));
    // 光标避让矩形(硬编码, 同 imgui)
    const float avoidL = mx - 16.0f, avoidT = my - 8.0f;
    const float avoidR = mx + 24.0f, avoidB = my + 24.0f;
    const ImGuiDir dirs[4] = { ImGuiDir_Right, ImGuiDir_Down, ImGuiDir_Up, ImGuiDir_Left };
    for (ImGuiDir dir : dirs) {
        const float availW = (dir == ImGuiDir_Left ? avoidL : outerMax.x)
                           - (dir == ImGuiDir_Right ? avoidR : 0.0f);
        const float availH = (dir == ImGuiDir_Up ? avoidT : outerMax.y)
                           - (dir == ImGuiDir_Down ? avoidB : 0.0f);
        if (availW < boxW && (dir == ImGuiDir_Left || dir == ImGuiDir_Right)) continue;
        if (availH < boxH && (dir == ImGuiDir_Up || dir == ImGuiDir_Down)) continue;
        ImVec2 pos;
        pos.x = (dir == ImGuiDir_Left) ? avoidL - boxW
               : (dir == ImGuiDir_Right) ? avoidR : baseClamped.x;
        pos.y = (dir == ImGuiDir_Up) ? avoidT - boxH
               : (dir == ImGuiDir_Down) ? avoidB : baseClamped.y;
        pos.x = std::max(pos.x, 0.0f);
        pos.y = std::max(pos.y, 0.0f);
        return pos;
    }
    return refPos + ImVec2(2.0f, 2.0f);   // 无处可放: 鼠标+(2,2) (imgui fallback)
}

// (#2876) 通用提示面板绘制 — toast 与 hover 提示共用实现（风主令：hover 提示
// 的实现方式改用 toast 面板）。圆角面板+黄字换行+「不再提示」链接(0.8x 字号,
// #14459 比正文小一档再加大半个字号, 水平居中)。anchor=弹出锚点: hoverPos=true
// 时按原 ImGui tooltip 位置算法(鼠标右下/翻转, 见 hoverTipPosLikeImGui)定位,
// 否则按 toast 语义(锚点上方 20px 水平居中, 钳制屏幕与信息栏); 链接命中区
// 登记进 TipLinkRect(单槽: 同一时刻仅当前显示面板登记, WndProc 统一命中→
// tipDismiss); rectOut=面板实测矩形(拖动/链接/窗口可见区命中数据源)。
// (#2893) tipHash=提示身份哈希(showToast/showHoverTip 时计算: 稳定tipKey或
// 全文) — 点击「不再提示」屏蔽该身份; 动态文本(重载失败等)身份不随内容漂移。
static void drawTipPanel(const std::string& text, float anchorX, float anchorY,
                          float alpha, InfoBarClickRect& rectOut, bool hoverPos,
                          uint64_t tipHash)
{
    // #2829: 弹出提示宽度 — 文本超宽自动换行(设置→常规→显示, 默认360px、
    // 滑条80~800)。短文本 CalcTextSize/AddText 带 wrap_width 与原单行行为完全一致。
    const float wrapW = (float)std::max(80, g_config.toastWidth);
    ImVec2 ts = ImGui::CalcTextSize(text.c_str(), nullptr, false, wrapW);
    float padX = 24.0f, padY = 12.0f;
    ImFont* toastFont = ImGui::GetFont();
    float toastFs = ImGui::GetFontSize();
    const char* linkStr = _("不再提示");
    const float linkFs = toastFs * 0.8f;   // (#14459两轮: 0.7→0.75→0.8, 比正文小一档)
    const ImVec2 ls = toastFont->CalcTextSizeA(linkFs, FLT_MAX, 0.0f, linkStr);
    const float linkGap = toastFs * 0.35f;
    float boxW = std::max(ts.x, ls.x) + padX * 2.0f;
    float boxH = padY * 2.0f + ts.y + linkGap + ls.y;
    ImVec2 tp;
    if (hoverPos) {
        // (#2876) hover 提示: 原 ImGui tooltip 位置语义(鼠标右下+翻转钳制)
        tp = hoverTipPosLikeImGui(anchorX, anchorY, boxW, boxH,
                                  g_viewer.screenW, g_viewer.screenH);
    } else {
        // toast: 以锚点为中心水平居中，上方留20px间距；锚点=弹出位
        // (默认鼠标旁, #2868拖动后为持久锚点/拖动实时位置)
        float cx = anchorX;
        float cy = anchorY - 20.0f;
        // 钳制到屏幕边界
        float tpX = std::max(4.0f, std::min(cx - boxW * 0.5f, g_viewer.screenW - boxW - 4.0f));
        // 钳制到屏幕边界，信息栏可见时避免遮挡信息栏（顶部 32px）
        float minY = (g_viewer.infoBarVisible) ? (g_infoBarH + 4.0f) : 4.0f;
        float tpY = std::max(minY, cy - boxH);
        tp = ImVec2(tpX, tpY);
    }
    // 记录实测矩形(含钳制结果) — updateWindowHitRegion 据此并入窗口
    // 可见区域, 面板在图片/面板之外也能完整显示(修复长文本截断)
    rectOut.x1 = tp.x; rectOut.y1 = tp.y;
    rectOut.x2 = tp.x + boxW; rectOut.y2 = tp.y + boxH;
    rectOut.valid = true;
    ImDrawList* fgdl = ImGui::GetForegroundDrawList();
    // (#风主令) 底色与ImGui窗口底色一致, 1px灰色边框, 黄字黑边(8向阴影描边)
    // (#2881) 白色主题(亮底): 黑描边+黄字在亮底上不可读 → 正文改白边橙字、
    // 链接改白边蓝字。亮/暗按实际面板底色亮度判定(自定义亮底主题同样适配)。
    ImU32 bgCol = ImGui::GetColorU32(ImGuiCol_WindowBg);
    const float bgA0 = (float)((bgCol >> IM_COL32_A_SHIFT) & 0xFF) / 255.0f;  // 稳态底色不透明度
    ImU32 bgA = (ImU32)(((bgCol >> IM_COL32_A_SHIFT) & 0xFF) * alpha);
    bgCol = (bgCol & ~IM_COL32_A_MASK) | (bgA << IM_COL32_A_SHIFT);
    const float bgLum = (((bgCol      ) & 0xFF) * 0.299f +
                         ((bgCol >>  8) & 0xFF) * 0.587f +
                         ((bgCol >> 16) & 0xFF) * 0.114f) / 255.0f;
    const bool lightBg = bgLum > 0.5f;
    fgdl->AddRectFilled(tp, ImVec2(tp.x + boxW, tp.y + boxH), bgCol, 8.0f);
    fgdl->AddRect(tp, ImVec2(tp.x + boxW, tp.y + boxH),
        IM_COL32(128, 128, 128, (int)(255 * alpha)), 8.0f, 0, 1.0f);
    ImVec2 textPos(tp.x + padX, tp.y + padY);
    // (#2881风主反馈) 描边与底色淡出步调统一: 8向描边是叠层合成(同一像素被
    // k遍覆盖时累计不透明度=1-(1-a)^k), 线性缩小每遍a时描边实际淡出远慢于
    // 单次绘制的底色(角部k≈8几乎不淡)→尾段描边幽灵滞留、正文透出描边底色
    // =闪烁感。修正: 淡出尾段(f<0.6)把每遍alpha平滑过渡到反解曲线
    // a=1-(1-A_bg·f)^0.4(令k≈2.5的累计不透明度≈底色线性淡出), 稳态(f=1)
    // 保持原线性220, 起淡无跳变。描边色随底色亮度取白(亮)/黑(暗)。
    const float aLin = (220.0f / 255.0f) * alpha;
    const float aComp = 1.0f - powf(std::max(0.0f, 1.0f - bgA0 * alpha), 0.4f);
    const float tb = std::clamp((1.0f - alpha) / 0.4f, 0.0f, 1.0f);
    const float sBlend = tb * tb * (3.0f - 2.0f * tb);   // smoothstep尾段渐入
    const int outlineA = (int)(255.0f * ((1.0f - sBlend) * aLin + sBlend * aComp));
    ImU32 outlineCol = lightBg
        ? IM_COL32(255, 255, 255, outlineA)
        : IM_COL32(0, 0, 0, outlineA);
    for (int dx = -1; dx <= 1; dx++)
        for (int dy = -1; dy <= 1; dy++) {
            if (dx == 0 && dy == 0) continue;
            fgdl->AddText(toastFont, toastFs,
                ImVec2(textPos.x + (float)dx, textPos.y + (float)dy),
                outlineCol, text.c_str(), nullptr, wrapW);
        }
    fgdl->AddText(toastFont, toastFs, textPos,
        lightBg ? IM_COL32(191, 105, 0, (int)(255 * alpha))    // (#2881) 亮底橙字(亮度×0.75)
                : IM_COL32(255, 215, 0, (int)(255 * alpha)),   // 黄
        text.c_str(), nullptr, wrapW);
    // (#2836) 链接行(尾部)：8向描边同正文(黑/白随底色)保证可读；
    // (#2876) 水平居中显示于面板内
    const ImVec2 linkPos(tp.x + (boxW - ls.x) * 0.5f, textPos.y + ts.y + linkGap);
    const ImVec2 lmp = ImGui::GetIO().MousePos;
    const bool linkHov = (lmp.x >= linkPos.x && lmp.x <= linkPos.x + ls.x &&
                          lmp.y >= linkPos.y && lmp.y <= linkPos.y + ls.y);
    // (#2881) 亮底: 白边蓝字, 悬停深蓝(亮蓝在白底上对比不足); 暗底: 原亮蓝悬停
    const ImU32 linkCol = linkHov
        ? (lightBg ? IM_COL32(0, 110, 220, (int)(255 * alpha))
                   : IM_COL32(130, 202, 255, (int)(255 * alpha)))
        : IM_COL32(64, 156, 255, (int)(255 * alpha));    // 链接蓝
    for (int dx = -1; dx <= 1; dx++)
        for (int dy = -1; dy <= 1; dy++) {
            if (dx == 0 && dy == 0) continue;
            fgdl->AddText(toastFont, linkFs,
                ImVec2(linkPos.x + (float)dx, linkPos.y + (float)dy),
                outlineCol, linkStr);
        }
    fgdl->AddText(toastFont, linkFs, linkPos, linkCol, linkStr);
    // 链接下划线(命中区含下划线)
    const float undY = linkPos.y + ls.y + std::max(1.0f, linkFs * 0.10f);
    fgdl->AddLine(ImVec2(linkPos.x, undY), ImVec2(linkPos.x + ls.x, undY),
                  linkCol, std::max(1.0f, linkFs * 0.07f));
    // 登记链接矩形 — WndProc WM_LBUTTONDOWN 命中→屏蔽+吞消息(main_dx11)
    TipLinkRect tlr;
    tlr.x1 = linkPos.x; tlr.y1 = linkPos.y;
    tlr.x2 = linkPos.x + ls.x; tlr.y2 = undY + 2.0f;
    tlr.valid = true;
    tlr.hovered = linkHov;
    tlr.hash = tipHash;   // (#2893) 身份=showToast时计算(稳定tipKey/全文), 与过滤/登记一致
    tipToastLinkRectSet(tlr);
    // (#2998) 右上角红叉关闭按钮 — 点击隐藏当前提示面板(WndProc命中→
    // hideToast/hideHoverTip+吞消息, 两通道一并清理)。样式同图片右上角
    // 关闭钮(renderer图片角按钮): 红✕悬停加亮+半透明白底。按钮置于右上角
    // 内边距区(水平padX=24), 边长随字号16~20(4K屏可见), 不压正文(正文
    // 右缘=boxW-24, 按钮右缘=boxW-2)。
    {
        const float bs = std::min(std::max(16.0f, toastFs * 1.25f), 20.0f);
        const float bxm = 2.0f;
        const float x1 = tp.x + boxW - bs - bxm, y1 = tp.y + bxm;
        const float x2 = x1 + bs, y2 = y1 + bs;
        const ImVec2 xmp = ImGui::GetIO().MousePos;
        const bool xHov = (xmp.x >= x1 && xmp.x <= x2 &&
                           xmp.y >= y1 && xmp.y <= y2);
        if (xHov) {
            fgdl->AddRectFilled(ImVec2(x1, y1), ImVec2(x2, y2),
                                IM_COL32(255, 255, 255, (int)(50 * alpha)), 4.0f);
        }
        ImU32 xCol = xHov ? IM_COL32(255, 110, 110, (int)(255 * alpha))
                          : IM_COL32(220, 90, 90, (int)(230 * alpha));
        const float inset = bs * 0.28f;
        const float tk = std::max(1.5f, bs * 0.09f);
        fgdl->AddLine(ImVec2(x1 + inset, y1 + inset),
                      ImVec2(x2 - inset, y2 - inset), xCol, tk);
        fgdl->AddLine(ImVec2(x2 - inset, y1 + inset),
                      ImVec2(x1 + inset, y2 - inset), xCol, tk);
        // 登记红叉矩形 — WndProc WM_LBUTTONDOWN 命中→隐藏提示(吞消息)
        TipCloseRect tcr;
        tcr.x1 = x1; tcr.y1 = y1;
        tcr.x2 = x2; tcr.y2 = y2;
        tcr.valid = true;
        tcr.hovered = xHov;
        tipToastCloseRectSet(tcr);
    }
}

// ============================================================================
// renderFrame 域拆分(#3114 规矩; refine3项19 第2弹, 子事务#3308): 按渲染管线
// 域/段拆为独立小函数, renderFrame 保留管线编排。纯搬运不改逻辑:
// 搬运段以"别名引用"绑定原局部名(正文零改动), ViewerState 以参数传递
// (不新增 g_viewer 直接引用, AGENTS.md 规矩)。
// ============================================================================
static void rfImGuiNewFrame(ViewerState& v);        // ImGui帧开始(io尺寸/键态校正/uia泵)
static ImFont* rfThemeBegin();                      // 主题/字号/字体栈(g_rfStage=rf.theme)
static void rfMainWindowBegin(ViewerState& v);      // ##fcc 全屏窗口 Begin(g_rfStage=rf.imgwin)
static void rfImageOverlay(ViewerState& v);         // 图片占位+贝塞尔overlay
static void rfCrossCursorOverlay();                 // (#2963) 十字光标覆盖
static void rfInfoBar(ViewerState& v);              // 信息栏域(准备/布局/分段绘制)
static void rfImgCornerBtns(ViewerState& v);        // 图片右上角最小化/关闭按钮
static void rfToastAndHoverTips(ViewerState& v);    // 引导提示/toast/hover提示域
static void rfPopups(ViewerState& v);               // 弹窗/覆盖层域
static void rfPanels(ViewerState& v);               // 顶层窗口面板域
static void rfTick(ViewerState& v);                 // 每帧tick域
static void rfTickEditorEntry(ViewerState& v);      // tick域: 编辑器进入分发
static void rfTickAudioHeal();                      // tick域: 音频会话音量自愈
static void rfTickPersist();                        // tick域: 音量/均衡器持久化
static void rfImGuiRenderEnd(ImFont* uiFont);       // 帧结束(字体弹出/快照/Render/回放)

void renderFrame() {
    g_rfStage = "rf.logic";
    updateViewerFrameLogic();

    auto& v = g_viewer;

    rfImGuiNewFrame(v);   // ImGui帧开始(io尺寸/键态物理校正/uia泵)
    ImFont* uiFont = rfThemeBegin();   // 主题/字号/字体栈

    rfMainWindowBegin(v);   // ##fcc 全屏窗口 Begin

    rfImageOverlay(v);   // 图片占位+贝塞尔曲线overlay

    rfCrossCursorOverlay();   // (#2963) 十字光标

    rfInfoBar(v);   // 信息栏域(准备/布局/分段绘制)

    rfImgCornerBtns(v);   // 图片右上角最小化/关闭按钮

    rfToastAndHoverTips(v);   // 引导提示/toast/hover提示域(g_rfStage=rf.toast)

    rfPopups(v);   // 弹窗/覆盖层域(##fcc End)

    rfPanels(v);   // 顶层窗口面板域

    rfTick(v);   // 每帧tick域(设置落盘/更新/崩溃报告/编辑器进入/音频自愈/持久化)

    rfImGuiRenderEnd(uiFont);   // 帧结束(字体弹出/快照/Render/lua回放)
}
// ============================================================================
// 信息栏域(#3114 拆分): InfoBarCtx 每帧栈上上下文 + 分段函数(纯搬运)
// ============================================================================
struct InfoBarCtx {
    float alpha = 1.0f;
    int idx = 0;
    std::string fn;
    char info[512];
    char fpsStr[64];
    char suffixStr[128];
    const char* appName = "";
    const char* ver = "";
    char wheelHint[128], hideHint[128], topmostHint[128], residentHint[128], multiInstHint[128];
    const std::string* leftInfoPtr = nullptr;
    float baseSize = 0, centerFontH = 0;
    float appW = 0, verW = 0, spacerW = 0, nameVerGap = 0;
    float infoW = 0, fpsW = 0, suffixW = 0, wheelW = 0, hideW = 0;
    float topmostW = 0, residentW = 0, multiInstW = 0, dynW = 0;
    const char* dynLabels[3] = {}; // 动态模式档名(#3443): 静态/节能/动态
    int dynMode = 2;               // 当前动态模式档(0静态/1节能/2动态)
    bool hideFps = false;          // 静态/节能档隐藏FPS段(fpsMode强制垂直同步)
    bool hideMultiInst = false;    // (#3509) 音乐模式隐藏多实例段(不共享单实例判定)
    bool hideResident = false;     // (#17069) 音乐模式隐藏速退段(永不速退)
    float kFxGap = 20.0f, kSwGap = 14.0f;
    float kNavBtnS = 0, kNavBtnGap = 2.0f, kNavBtnsW = 0, kNavInfoGap = 10.0f;
    float startX = 0;
    ImVec2 mousePos;
};

// (#2876) 信息栏内 hover 提示统一走 toast 面板(原 renderFrame lambda, 纯搬运)
static void infoBarTooltip(const char* text) { uiTip("%s", text); }

// ── 信息栏准备: alpha/idx/文件名/info/fps/suffix/EXIF/应用名/开关文案 ──
static void rfInfoBarPrepare(ViewerState& v, InfoBarCtx& c) {
    float& alpha = c.alpha;
    alpha = 1.0f;
    float rem = (float)(v.infoBarHideTime - v.currentTime);
    if (rem < 0.3f) alpha = std::max(0.0f, rem / 0.3f);
    int& idx = c.idx;
    idx = v.images.currentIndex();
    // 文件名/路径仅(索引,path)变化时重建 — 避免每帧
    // pathFilenameToUtf8+wstring→UTF-8 转换共 2 次堆分配
    struct CurImgCache {
        std::wstring native;  // key: entry(idx).path.native()
        int idx = -2;         // key: 列表索引
        std::string fnUtf8;   // 文件名(信息栏最左)
        std::string pathUtf8; // 完整路径 UTF-8 (EXIF 缓存键)
    };
    static CurImgCache s_curImg;
    static std::string s_fnEditor;     // 编辑器模式文件名(独立缓存)
    static std::string s_fnEditorKey;  // key: sourceImagePath
    static bool s_fnEditorActive = false;

    std::string& fn = c.fn;
    if (editor::isEditorActive() && !editor::editorCtx().sourceImagePath.empty()) {
        const std::string& p = editor::editorCtx().sourceImagePath;
        if (!s_fnEditorActive || p != s_fnEditorKey) {
            s_fnEditorActive = true;
            s_fnEditorKey = p;
            // (#2635) sourceImagePath 是 UTF-8 — 经 utf8ToPath 中转
            // (隐式 fs::path(char*) 按 ACP 解释会在 GBK 系统中文路径抛异常)
            s_fnEditor = pathFilenameToUtf8(fcc::utf8ToPath(p));
        }
        fn = s_fnEditor;
    } else {
        s_fnEditorActive = false;
        // 先验索引 — 列表空/重排瞬态不走 entry() 回退路径(避免每帧OOB诊断)
        if (idx >= 0 && idx < (int)v.images.size()) {
            const fs::path& fp = v.images.entry(idx).path;
            const std::wstring& nat = fp.native();
            if (idx != s_curImg.idx || nat != s_curImg.native) {
                s_curImg.idx = idx;
                s_curImg.native = nat;
                s_curImg.fnUtf8 = pathFilenameToUtf8(fp);
                s_curImg.pathUtf8 = [&fp]() {
                    #ifdef _WIN32
                    std::string out;
                    int len = WideCharToMultiByte(CP_UTF8, 0, fp.c_str(), -1, nullptr, 0, nullptr, nullptr);
                    if (len > 0) {
                        out.resize(len - 1);
                        WideCharToMultiByte(CP_UTF8, 0, fp.c_str(), -1, out.data(), len, nullptr, nullptr);
                    }
                    return out;
                    #else
                    return fp.string();
                    #endif
                }();
            }
            fn = s_curImg.fnUtf8;
        }
    }
    char (&info)[512] = c.info;
    const char* typeTag = "";
    char volStr[32] = "";
    if (v.isVideo) { typeTag = _(" [视频]"); }
    else if (v.isAnimatedGif) { typeTag = _(" [动图]"); }
    if ((v.isVideo || v.isAnimatedGif) && media::available() && media::hasAudio()) {
        snprintf(volStr, sizeof(volStr), _("  音量:%d%%"), v.videoVolume);
    }
    char posStr[64] = "";
    if ((v.isVideo || v.isAnimatedGif) && media::available()) {
        double pos = media::position();
        double dur = media::duration();
        if (dur > 0) {
            int pct = (int)(pos / dur * 100);
            if (pct < 0) pct = 0; if (pct > 100) pct = 100;
            snprintf(posStr, sizeof(posStr), _("  %.1f/%.1f秒 (%d%%)"), pos, dur, pct);
        }
        double spd = media::speed();
        if (std::abs(spd - 1.0) > 0.01) {
            char spdStr[32]; snprintf(spdStr, sizeof(spdStr), _("  速度:%.0f%%"), spd * 100);
            strncat_s(posStr, sizeof(posStr), spdStr, _TRUNCATE);
        }
    }
    // 计算实际缩放百分比：显示像素 / 原始像素 × 100
    // baseW = origW * fitRatio, 显示宽度 = baseW * scale
    // 所以实际缩放 = fitRatio * scale = (baseW / currentNaturalW) * scale
    // (#2847风主令) 无限放大时 scale*100 远超 int 范围(实测scale=1.3e9 →
    // (int)溢出显示为负数): double计算, 溢出区间用浮点格式显示
    double zoomPct = (v.currentNaturalW > 0 && v.baseW > 0)
        ? (double)v.baseW / (double)v.currentNaturalW * (double)v.scale * 100.0
        : (double)v.scale * 100.0;
    char zoomStr[32];
    if (zoomPct > 2100000.0 || zoomPct < -2100000.0)
        snprintf(zoomStr, sizeof(zoomStr), _("%.2g%%"), zoomPct);
    else
        snprintf(zoomStr, sizeof(zoomStr), "%d%%", (int)std::round(zoomPct));

    // 尺寸显示：只显示原始尺寸（不显示降采样/小分辨率提示）
    // (#2957 #15079) 编辑器画布旋转90°/270°: 信息栏分辨率=显示尺寸宽高互换
    // (数据画布不变, 渲染GPU侧旋转 — 与主画面所见一致)
    char dimStr[64];
    int dnW = v.currentNaturalW, dnH = v.currentNaturalH;
    if (editor::isEditorActive() && editor::editorCtx().edViewRotated90())
        std::swap(dnW, dnH);
    snprintf(dimStr, sizeof(dimStr), "%dx%d", dnW, dnH);

    // FPS 始终显示（可点击切换模式）
    // suffix = volStr + posStr（FPS 之后的部分）
    char (&suffixStr)[128] = c.suffixStr;
    suffixStr[0] = '\0';
    if (volStr[0]) strncat_s(suffixStr, sizeof(suffixStr), volStr, _TRUNCATE);
    if (posStr[0]) strncat_s(suffixStr, sizeof(suffixStr), posStr, _TRUNCATE);
    // 文件名(fn)单独绘制于信息栏最左侧（EXIF左侧），
    // 中间段 info 仅保留 序号/类型/尺寸/缩放（其余布局不变）
    if (typeTag[0])
        snprintf(info, sizeof(info), "%d / %zu  %s  %s  %s  ",
                 idx + 1, v.images.size(), typeTag, dimStr, zoomStr);
    else
        snprintf(info, sizeof(info), "%d / %zu  %s  %s  ",
                 idx + 1, v.images.size(), dimStr, zoomStr);
    // 编辑器模式追加前，info 尾部需要给 FPS 留出 3 个空格的间隔
    // FPS 文字独立渲染（带颜色），便于点击检测
    char (&fpsStr)[64] = c.fpsStr;
    // 视频/动图模式显示"画面真实上屏帧率"（#12283: 主循环消费到新视频帧
    // 并写入显示纹理的实测节奏, 见 videoShownFps）。mpv estimated-vf-fps
    // 是解码产出估计: 节流跳帧/暂停时与画面实际更新不符(暂停保持旧值),
    // 已弃用。主循环迭代率在媒体模式可达数千 fps（无新帧快速空转），
    // 对用户无意义。
    // #9656: 后缀最差帧已删 (风主令) — 帧率本身必须真实: 单一数字即为诚实读数
    {
        // (#2678) fps 显示文本节流≤2Hz: 数字逐帧抖动会让 dx11ScreenStatic()
        // 的 memcmp 恒判"屏幕变化"→UPLW 静态场景门永不闭合(低配机每帧白耗
        // 渲染+回读)。仅节流显示缓存; 测量口径(dx11GetPresentedFps/
        // videoShownFps)不受影响。0.5s 刷新率对帧率读数足够。
        static char s_fpsText[32] = "";
        static double s_fpsTextAt = -1e9;
        double nowT = ImGui::GetTime();
        if (nowT - s_fpsTextAt >= 0.5) {
            s_fpsTextAt = nowT;
            float shownFps;
            if ((v.isVideo || v.isAnimatedGif) && media::available()) {
                if (v.isVideo && media::widEmbed()) {
                    // (#2665) wid直通: mpv自呈现, 宿主收不到新帧消费
                    // 事件, videoShownFps 恒0 — 改用 mpv 侧输出帧率:
                    // estimated-vf-fps(mpv呈现管线实测节奏, 含掉帧)
                    // 优先, 0(尚无估计)回落 contentFps(容器标称帧率)。
                    // 暂停显示0保持诚实。
                    double vf = media::estimatedFps();
                    shownFps = media::isPaused() ? 0.0f
                        : (float)(vf > 0.5 ? vf : media::contentFps());
                } else {
                    shownFps = (float)videoShownFps();  // 实测消费节奏(暂停=0, 诚实)
                }
                snprintf(s_fpsText, sizeof(s_fpsText), "%.0f FPS", shownFps);
            } else {
                // (#2350令/#11091) 只显示真实上屏帧率 (Present 实际完成节奏),
                // 永不回退主循环率 — win10 WARP楔死铁证: presFps=0 一帧未上屏
                // 而回退显示 loop=174 = 撒谎。pf≤0.5 显示 0(静止画面上屏率
                // 本来就是 0, 诚实); UPLW 路径此值=UPLW 真实执行率, 同义。
                // (#2955风主令) 静止省电态: 上屏率≈醒帧(<5fps)且主循环健康
                // (>60) → 显示"待机"(程序活着, 画面无变化不渲染);
                // 低上屏率但主循环也低 = 真卡顿, 仍显示真实上屏率(诚实口径)。
                extern double dx11GetPresentedFps();
                extern double dx11GetLoopFps();
                double pf = dx11GetPresentedFps();
                if (pf < 5.0 && dx11GetLoopFps() > 60.0) {
                    snprintf(s_fpsText, sizeof(s_fpsText), "%s", _("待机"));
                } else {
                    shownFps = (float)pf;
                    snprintf(s_fpsText, sizeof(s_fpsText), "%.0f FPS", shownFps);
                }
            }
        }
        snprintf(fpsStr, sizeof(fpsStr), "%s", s_fpsText);
    }
    // 编辑器模式: 追加编辑器状态到信息栏
    if (editor::isEditorActive()) {
        auto& ectx = editor::editorCtx();
        const char* tn = "?";
        switch (ectx.currentTool) {
            case editor::Tool::Brush: tn = _("画笔"); break;
            case editor::Tool::Eraser: tn = _("橡皮"); break;
            case editor::Tool::Fill: tn = _("填充"); break;
            case editor::Tool::Gradient: tn = _("渐变"); break;
            case editor::Tool::Text: tn = _("文字"); break;
            case editor::Tool::Eyedropper: tn = _("取色"); break;
            case editor::Tool::SelectRect: tn = _("矩形"); break;
            case editor::Tool::SelectEllipse: tn = _("椭圆"); break;
            case editor::Tool::SelectLasso: tn = _("套索"); break;
            case editor::Tool::SelectMagic: tn = _("魔术棒"); break;
            case editor::Tool::Move: tn = _("移动"); break;
            case editor::Tool::Hand: tn = _("平移"); break;
            case editor::Tool::Zoom: tn = _("缩放"); break;
            default: break;
        }
        char edInfo[256];
        // (#2957 #15079) 画布分辨率显示: 旋转90°/270°宽高互换(显示口径)
        int dispCW = ectx.canvasW, dispCH = ectx.canvasH;
        if (ectx.edViewRotated90()) std::swap(dispCW, dispCH);
        snprintf(edInfo, sizeof(edInfo), _("  [编辑] %s | %s:%dx%d | %s:%zu"),
                 tn, _("画布"), dispCW, dispCH, _("图层"), ectx.layers.size());
        strncat_s(info, sizeof(info), edInfo, _TRUNCATE);
    }
    // (#2581) 超大字体自适应：信息栏高度随主字体行高(文字y=3起+底部余量)，
    // 背景与热区判定(input_handler)共用 g_infoBarH，确保文字完整落在背景内。
    g_infoBarH = (std::max)(32.0f, ImGui::GetStyle().FontSizeBase + 10.0f);
    ImGui::GetForegroundDrawList()->AddRectFilled(
        ImVec2(0, 0), ImVec2(v.screenW, g_infoBarH),
        IM_COL32(0, 0, 0, (int)(180 * alpha)));

    // ── EXIF 数据准备（绘制于下方"最左组"文件名右侧）──
    // 音乐模式/内嵌图片(无真实文件)跳过 EXIF 读取
    // (#2351) WIC 读取已后台化（exifRequestBackground）：渲染路径零阻塞。
    // LRU miss 时投递后台读取，本帧信息栏暂无 EXIF 段；完成队列每帧
    // 消费，到货后插 LRU 并 needsUpdate 刷新信息栏（~百 ms，视觉无损）。
    static const std::string s_leftInfoEmpty;
    const std::string*& leftInfoPtr = c.leftInfoPtr;
    leftInfoPtr = &s_leftInfoEmpty;
    bool isEmbeddedPath = v.currentSource.size() >= 10 && v.currentSource.substr(0, 10) == "embedded:/";
    if (!v.isMusic && !isEmbeddedPath)
    {
        // 消费后台完成队列（仅主线程）
        {
            std::vector<ExifEntry> done;
            {
                std::lock_guard<std::mutex> lk(s_exifBgMu);
                if (!s_exifBgDone.empty()) done.swap(s_exifBgDone);
            }
            for (auto& e : done) {
                // 防重复：先移除同 key 旧条目再插队首
                for (size_t i = 0; i < s_exifLru.size();) {
                    if (s_exifLru[i].pathNative == e.pathNative)
                        s_exifLru.erase(s_exifLru.begin() + (long)i);
                    else ++i;
                }
                s_exifLru.insert(s_exifLru.begin(), std::move(e));
                v.needsUpdate = true;   // 信息栏刷新显示 EXIF
            }
            if (s_exifLru.size() > 8) s_exifLru.resize(8);
        }

        const auto& filePath = v.images.entry(idx).path;

        // LRU 查找(仅命中/未命中; 命中非队首时提升为 MRU)
        size_t lruHit = SIZE_MAX;
        for (size_t i = 0; i < s_exifLru.size(); i++) {
            if (s_exifLru[i].pathNative == filePath.native()) { lruHit = i; break; }
        }
        if (lruHit == SIZE_MAX) {
            // miss：投递后台读取（在飞去重），本帧用空 leftInfo
            exifRequestBackground(filePath.native());
        } else if (lruHit != 0) {
            ExifEntry entry = std::move(s_exifLru[lruHit]);
            s_exifLru.erase(s_exifLru.begin() + (long)lruHit);
            s_exifLru.insert(s_exifLru.begin(), std::move(entry));
        }
        if (!s_exifLru.empty() &&
            s_exifLru.front().pathNative == filePath.native())
            leftInfoPtr = &s_exifLru.front().leftInfo;  // valid=false 时为空串
        // 绘制于下方"最左组"（文件名右侧）
    }

    // 应用名（中文风吹吹/非中文FCC，绿色，字体15）
    std::string code = I18n::instance().currentLanguageCode();
    const char*& appName = c.appName;
    if (code == "zh_CN") appName = "风吹吹";
    else appName = "FCC";

    // 版本号（蓝色，字体12）
    const char*& ver = c.ver;
    ver = FCC_VERSION_STR;

    // 信息提示：分为 info + 滚轮模式 + 隐藏开关 + 顶置开关 + 速退模式 五段
    // 提示栈缓冲(避免每帧 3 个 std::string 拼接堆分配)
    // #2281 防误触: 开关组热区间用 kSwGap 真实间隙分隔(旧版前导空格
    // 计入自身热区=相邻热区零间隙, 连点时鼠标抖动1px即跨按钮 — 误触
    // "隐藏"开关致图片消失; 且组内文字宽度动态变化(FPS位数/suffix/档位
    // 名)使按钮位置漂移, 放大误触概率)
    char (&wheelHint)[128] = c.wheelHint;
    char (&hideHint)[128] = c.hideHint;
    char (&topmostHint)[128] = c.topmostHint;
    char (&residentHint)[128] = c.residentHint;
    char (&multiInstHint)[128] = c.multiInstHint;
    snprintf(wheelHint, sizeof(wheelHint), "%s",
             _(v.wheelMode == WheelMode::Zoom ? "滚轮缩放" : "滚轮切换"));
    // 隐藏开关文字（可点击切换，顶置左侧；当前运行隐藏态）
    snprintf(hideHint, sizeof(hideHint), "%s",
             _(v.imageHidden ? "隐藏: 开" : "隐藏: 关"));
    // 顶置开关文字（可点击切换；显示有效值 — 本图“设置”
    // 覆盖(settingsActive)优先，否则全局，与窗口实际z-order一致）
    snprintf(topmostHint, sizeof(topmostHint), "%s",
             _(imageAlwaysOnTop() ? "顶置: 开" : "顶置: 关"));
    // 速退开关文字（可点击切换；与隐藏/顶置/多实例同款「名: 开/关」口径）
    snprintf(residentHint, sizeof(residentHint), "%s",
             _(v.residentMode ? "速退: 关" : "速退: 开"));
    // 多实例开关文字（可点击切换设置窗口"允许多开"）
    snprintf(multiInstHint, sizeof(multiInstHint), "%s",
             _(g_config.allowMultiInstance ? "多实例: 开" : "多实例: 关"));
}

// ── 信息栏布局: 各段宽度/导航按钮槽位/中心起点 ──
static void rfInfoBarLayout(ViewerState& v, InfoBarCtx& c) {
    const char* appName = c.appName;
    const char* ver = c.ver;
    const char* info = c.info;
    const char* fpsStr = c.fpsStr;
    const char* suffixStr = c.suffixStr;
    // 计算各段宽度：appName + ver + 4空格 + info + wheelHint + topmostHint + residentHint
    float& baseSize = c.baseSize;
    baseSize = ImGui::GetStyle().FontSizeBase;
    ImGui::PushFont(nullptr, baseSize);
    float& appW = c.appW; appW = ImGui::CalcTextSize(appName).x;
    ImGui::PopFont();
    ImGui::PushFont(nullptr, baseSize * 0.8f);
    float& verW = c.verW; verW = ImGui::CalcTextSize(ver).x;
    ImGui::PopFont();
    ImGui::PushFont(nullptr, baseSize * 0.93f);
    float& infoW = c.infoW; infoW = ImGui::CalcTextSize(info).x;
    float& fpsW = c.fpsW; fpsW = ImGui::CalcTextSize(fpsStr).x;
    float& suffixW = c.suffixW; suffixW = suffixStr[0] ? ImGui::CalcTextSize(suffixStr).x : 0.0f;
    float& wheelW = c.wheelW; wheelW = ImGui::CalcTextSize(c.wheelHint).x;
    float& hideW = c.hideW; hideW = ImGui::CalcTextSize(c.hideHint).x; // 隐藏开关
    float& topmostW = c.topmostW; topmostW = ImGui::CalcTextSize(c.topmostHint).x;
    float& residentW = c.residentW; residentW = ImGui::CalcTextSize(c.residentHint).x;
    float& multiInstW = c.multiInstW; multiInstW = ImGui::CalcTextSize(c.multiInstHint).x;
    // 动态模式开关(FPS左侧, 左右各20px间隔) (#3443: 接管原特效级别设置位)
    // 禁止static缓存_()结果 — static数组仅首次执行时初始化,
    // 之后语言切换/翻译异步加载完成都不再更新;
    // 每帧查表(3次hash查询)开销可忽略, 与信息栏其他文案(_())同模式
    const char* (&dynLabels)[3] = c.dynLabels;
    dynLabels[0] = _("静态"); dynLabels[1] = _("节能"); dynLabels[2] = _("动态");
    int& dynMode = c.dynMode;
    dynMode = dynmode::mode();
    if (dynMode < 0 || dynMode > 2) dynMode = 2;
    float& dynW = c.dynW; dynW = ImGui::CalcTextSize(dynLabels[dynMode]).x;
    // 静态/节能档: 运行时强制垂直同步(#16890不持久化), 隐藏FPS段
    c.hideFps = dynmode::fpsModeForcedVsync();
    // (#3509) 音乐模式不共享单实例判定(音乐实例仅互杀), 多实例开关无意义 → 隐藏
    c.hideMultiInst = v.isMusic;
    // (#17069) 音乐模式永不速退(启动强制驻留), 速退开关无意义 → 隐藏
    c.hideResident = v.isMusic;
    float& kFxGap = c.kFxGap; kFxGap = 20.0f; // 左右间隔(像素)
    float& kSwGap = c.kSwGap; kSwGap = 14.0f; // #2281 开关组(fps..多实例)热区间真实间隙
    ImGui::PopFont();
    float& spacerW = c.spacerW; spacerW = ImGui::CalcTextSize("    ").x;
    float& nameVerGap = c.nameVerGap; nameVerGap = ImGui::CalcTextSize(" ").x;
    // 中间段 = appName + ver + 导航三按钮 + info(序号/类型/尺寸/缩放) + 动态模式
    //          + FPS(静态/节能隐藏) + ...
    // （文件名单独绘制于信息栏最左侧，见下方最左组）
    // (#2581) 超大字体自适应：导航图标按钮随主字体放大(24px基准)，不顶满信息栏
    float& kNavBtnS = c.kNavBtnS;
    kNavBtnS = ImClamp(ImGui::GetStyle().FontSizeBase * 1.5f, 24.0f, g_infoBarH - 4.0f);
    float& kNavBtnGap = c.kNavBtnGap; kNavBtnGap = 2.0f;
    float& kNavBtnsW = c.kNavBtnsW; kNavBtnsW = kNavBtnS * 3.0f + kNavBtnGap * 2.0f;
    float& kNavInfoGap = c.kNavInfoGap; kNavInfoGap = 10.0f;
    // (#17069) 隐藏resident/multiInst末段时扣除其宽度及对应尾部间隙(像素居中口径)
    float centerW = kNavBtnsW + kNavInfoGap + infoW + dynW + kFxGap * 2 +
                    (c.hideFps ? 0.0f : fpsW) +
                    suffixW + wheelW + hideW + topmostW +
                    (c.hideResident ? 0.0f : residentW) +
                    (c.hideMultiInst ? 0.0f : multiInstW) +
                    kSwGap * (5 - (c.hideResident ? 1 : 0) - (c.hideMultiInst ? 1 : 0));
    float totalW = appW + nameVerGap + verW + spacerW + centerW;
    float& startX = c.startX; startX = (v.screenW - totalW) * 0.5f;

    // 鼠标位置（用于检测 hover 变色）
    c.mousePos = ImGui::GetIO().MousePos;
}
// ── 信息栏绘制·左段: 应用名/版本(悬浮特效) + 最左组(文件名+EXIF) ──
static void rfInfoBarDrawLeft(ViewerState& v, InfoBarCtx& c, float& curX) {
    const float alpha = c.alpha;
    const float baseSize = c.baseSize;
    const float appW = c.appW, nameVerGap = c.nameVerGap, verW = c.verW;
    const float spacerW = c.spacerW, startX = c.startX;
    const ImVec2 mousePos = c.mousePos;
    const std::string& fn = c.fn;
    const std::string* leftInfoPtr = c.leftInfoPtr;

    // 绘制：appName(绿15粗体) + ver(蓝12) + 4空格 + info(白) + 滚轮模式 + 速退模式
    // #10882: appName+ver 可点击打开设置「关于」页(仅登记热区;
    // #15561 风主令: 悬浮不改变底色, 反馈由随机特效呈现(#3441: 8种))
    bool infoAboutHov = false;
    {
        float appLineH;
        ImGui::PushFont(nullptr, baseSize);
        appLineH = ImGui::GetTextLineHeight();
        ImGui::PopFont();
        float abX2 = startX + appW + nameVerGap + verW;
        float abY2 = 3.0f + appLineH;
        infoAboutHov = (mousePos.x >= startX && mousePos.x <= abX2 &&
                        mousePos.y >= 2.0f && mousePos.y <= abY2);
        g_infoBarAboutBtn.x1 = startX;
        g_infoBarAboutBtn.y1 = 2.0f;
        g_infoBarAboutBtn.x2 = abX2;
        g_infoBarAboutBtn.y2 = abY2;
        g_infoBarAboutBtn.valid = true;
    }
    // #15561(风主令): 信息栏「风吹吹+版本号」加随机悬浮特效(8种随机, #3441) —
    // 式样不变(baseSize 绿粗体名 + baseSize*0.8 蓝版本), 与左下角徽标/面板/关于页同源
    curX = cornerabout::drawNameVersion(ImGui::GetForegroundDrawList(), ImGui::GetTime(),
                                        curX, 3.0f, baseSize, baseSize * 0.8f, alpha,
                                        infoAboutHov, cornerabout::kSlotInfoBar);
    curX += verW + spacerW;

    // center 区（字体 0.93）
    ImGui::PushFont(nullptr, baseSize * 0.93f);
    float& centerFontH = c.centerFontH;
    centerFontH = ImGui::GetTextLineHeight();

    // ── 最左组: 文件名 + EXIF（文件名在信息栏最左侧, EXIF 在其右侧）──
    {
        constexpr float kLeftMargin = 10.0f; // 信息栏左缘留白（同原EXIF起点）
        ImDrawList* dl = ImGui::GetForegroundDrawList();
        // 文件名（白色 0.93 字号；长文件名尾部省略号截断防与中间段重叠）
        // 截断 O(n) CalcTextSizeA 循环仅(输入,宽度,字体)变化时重算 —
        // 避免每帧执行(信息栏可见时长文件名可达百次字形测量/帧)
        const char* fnStr = fn.c_str();
        float actualFnW = 0.0f;
        {
            ImFont* fi = ImGui::GetFont();
            float fis = ImGui::GetFontSize();
            float maxW = startX - kLeftMargin - 10.0f; // 距中间段(appName起点)留10px
            if (maxW < 40.0f) maxW = 40.0f;            // 极窄屏兜底：至少可读
            static std::string s_fnTruncIn, s_fnTruncDisp;
            static float s_fnTruncMaxW = -1.0f, s_fnTruncW = 0.0f, s_fnTruncSize = 0.0f;
            static const ImFont* s_fnTruncFont = nullptr;
            if (s_fnTruncIn != fnStr || s_fnTruncMaxW != maxW ||
                s_fnTruncFont != fi || s_fnTruncSize != fis) {
                s_fnTruncIn = fnStr; s_fnTruncMaxW = maxW;
                s_fnTruncFont = fi; s_fnTruncSize = fis;
                ImVec2 tsz = fi->CalcTextSizeA(fis, FLT_MAX, 0.0f, fnStr);
                if (tsz.x <= maxW) {
                    s_fnTruncDisp = fnStr;
                } else {
                    float ellW = fi->CalcTextSizeA(fis, FLT_MAX, 0.0f, "...").x;
                    float avail = maxW - ellW;
                    int len = (int)strlen(fnStr), cutBytes = 0;
                    for (int i = 0; i < len;) {
                        unsigned char c = (unsigned char)fnStr[i]; int cl = 1;
                        if (c >= 0xF0) cl = 4; else if (c >= 0xE0) cl = 3; else if (c >= 0xC0) cl = 2;
                        if (i + cl > len) break;
                        char tmp[512]; memcpy(tmp, fnStr, i + cl); tmp[i + cl] = 0;
                        if (fi->CalcTextSizeA(fis, FLT_MAX, 0.0f, tmp).x > avail) break;
                        cutBytes = i + cl; i += cl;
                    }
                    char disp[512];
                    snprintf(disp, sizeof(disp), "%.*s...", cutBytes, fnStr);
                    s_fnTruncDisp = disp;
                }
                s_fnTruncW = fi->CalcTextSizeA(fis, FLT_MAX, 0.0f, s_fnTruncDisp.c_str()).x;
            }
            actualFnW = s_fnTruncW;
            dl->AddText(fi, fis, ImVec2(kLeftMargin, 4.0f),
                        IM_COL32(255, 255, 255, (int)(255 * alpha)), s_fnTruncDisp.c_str());
        }
        float fnEnd = kLeftMargin + actualFnW;

        // EXIF（浅灰小字0.72，文件名右侧，垂直中心对齐；尾部截断防与中间段重叠）
        if (!leftInfoPtr->empty()) {
            ImGui::PushFont(nullptr, baseSize * 0.72f);
            float exifLineH = ImGui::GetTextLineHeight();
            float exifY = 4.0f + centerFontH * 0.5f - exifLineH * 0.5f;
            float exifX = fnEnd + 16.0f;
            float maxW = startX - exifX - 10.0f;
            if (maxW > 30.0f) {
                ImFont* ef = ImGui::GetFont();
                float efs = ImGui::GetFontSize();
                const char* leftInfo = leftInfoPtr->c_str();
                // 截断 O(n) CalcTextSizeA 循环仅(输入,宽度,字体)变化时重算
                static std::string s_exTruncIn, s_exTruncDisp;
                static float s_exTruncMaxW = -1.0f, s_exTruncW = 0.0f, s_exTruncSize = 0.0f;
                static const ImFont* s_exTruncFont = nullptr;
                if (s_exTruncIn != leftInfo || s_exTruncMaxW != maxW ||
                    s_exTruncFont != ef || s_exTruncSize != efs) {
                    s_exTruncIn = leftInfo; s_exTruncMaxW = maxW;
                    s_exTruncFont = ef; s_exTruncSize = efs;
                    ImVec2 tsz = ef->CalcTextSizeA(efs, FLT_MAX, 0.0f, leftInfo);
                    if (tsz.x <= maxW) {
                        s_exTruncDisp = leftInfo;
                    } else {
                        float ellW = ef->CalcTextSizeA(efs, FLT_MAX, 0.0f, "...").x;
                        float avail = maxW - ellW;
                        int len = (int)strlen(leftInfo), cutBytes = 0;
                        for (int i = 0; i < len;) {
                            unsigned char c = (unsigned char)leftInfo[i]; int cl = 1;
                            if (c >= 0xF0) cl = 4; else if (c >= 0xE0) cl = 3; else if (c >= 0xC0) cl = 2;
                            if (i + cl > len) break;
                            char tmp[512]; memcpy(tmp, leftInfo, i + cl); tmp[i + cl] = 0;
                            if (ef->CalcTextSizeA(efs, FLT_MAX, 0.0f, tmp).x > avail) break;
                            cutBytes = i + cl; i += cl;
                        }
                        char disp[512];
                        snprintf(disp, sizeof(disp), "%.*s...", cutBytes, leftInfo);
                        s_exTruncDisp = disp;
                    }
                    s_exTruncW = ef->CalcTextSizeA(efs, FLT_MAX, 0.0f, s_exTruncDisp.c_str()).x;
                }
                (void)s_exTruncW;
                ImU32 exifCol = IM_COL32(190, 190, 190, (int)(220 * alpha));
                dl->AddText(ef, efs, ImVec2(exifX, exifY), exifCol, s_exTruncDisp.c_str());
            }
            ImGui::PopFont();
        }
    }
}

// ── 信息栏绘制·导航三按钮 + info 文本 ──
static void rfInfoBarDrawNav(ViewerState& v, InfoBarCtx& c, float& curX) {
    const float alpha = c.alpha;
    const float centerFontH = c.centerFontH;
    const char* info = c.info;

    // ── 导航三按钮（左切换/播放暂停/右切换）─ ver之后 info(序号/类型/尺寸)之前 ──
    // 按钮样式参照音乐控制面板 iconBtn：hover 半透明高亮底 + 主题图标色；
    // 形状复用音乐面板 IC_Prev/IC_Play/IC_Pause/IC_Next。
    // 点击处理在 input_handler.cpp（矩形经 g_infoBarXxxBtn 传递）。
    // 垂直对齐: 按钮中心 = info 文字中心（文字 y=4 起、行高 centerFontH），
    // 尺寸随主字体放大(#2581)，若上下溢出信息栏(0~g_infoBarH)则按中心自适应缩小。
    {
        ImDrawList* dl = ImGui::GetForegroundDrawList();
        ImVec2 mp = ImGui::GetIO().MousePos;
        float textCY = 4.0f + centerFontH * 0.5f; // info 文字垂直中心
        float btnS = std::min(c.kNavBtnS,
            std::min(textCY - 1.0f, g_infoBarH - 1.0f - textCY) * 2.0f); // 完整落入栏内
        if (btnS < 10.0f) btnS = 10.0f;                       // 最小可点击尺寸
        float by1 = textCY - btnS * 0.5f;
        float by2 = textCY + btnS * 0.5f;
        int a8 = (int)(255 * alpha);
        // 播放/暂停语义（与点击行为严格对齐，见 input_handler.cpp）：
        // 媒体上下文=mpv视频/动图/音乐、fcp内嵌音频、动画fcp → 反映实际播放状态；
        // 纯图片模式（含内置GIF/WebP/Cursor/FBX看图动画）= 幻灯片开关状态
        bool mediaCtx = media::available() &&
            (v.isVideo || v.isAnimatedGif || v.isMusic ||
             v.fcpAudioActive || v.fcpAudioAnimMode);
        bool showPauseIcon;
        if (v.fcpAudioActive && media::available())
            showPauseIcon = !media::isPaused();         // fcp音频播放状态
        else if (v.fcpAudioAnimMode && v.fcpPlayer.isLoaded())
            showPauseIcon = !v.fcpPlayer.isPaused();    // 动画fcp播放状态
        else if (mediaCtx)
            showPauseIcon = !media::isPaused();         // mpv媒体播放状态
        else
            showPauseIcon = v.slideshowActive;          // 图片模式=幻灯片开关

        // 单个按钮绘制（kind: 0=左切换 1=播放暂停 2=右切换）
        auto drawNavBtn = [&](InfoBarClickRect* rect, float bx1, int kind) {
            float bx2 = bx1 + btnS;
            float cx = (bx1 + bx2) * 0.5f, cy = (by1 + by2) * 0.5f;
            bool hov = (mp.x >= bx1 && mp.x <= bx2 && mp.y >= by1 && mp.y <= by2);
            if (hov) {
                dl->AddRectFilled(ImVec2(bx1, by1), ImVec2(bx2, by2),
                                  mpHov(a8), 4.0f);
                const char* tip;
                switch (kind) {
                    case 0: tip = _("上一张"); break;
                    case 2: tip = _("下一张"); break;
                    default: tip = mediaCtx ? _("播放/暂停") : _("幻灯片"); break;
                }
                infoBarTooltip(tip);
            }
            ImU32 col = hov ? mpIconHi(a8) : mpIcon((int)(230 * alpha));
            // 图标几何（与音乐面板 iconBtn 完全一致的三角/竖条形状）
            float s = btnS * 0.35f;
            float h = s * 0.75f;
            auto tri = [&](float ox, bool right) {
                if (right) dl->AddTriangleFilled({ox - s * 0.5f, cy - h},
                                                 {ox - s * 0.5f, cy + h},
                                                 {ox + s * 0.6f, cy}, col);
                else dl->AddTriangleFilled({ox + s * 0.5f, cy - h},
                                           {ox + s * 0.5f, cy + h},
                                           {ox - s * 0.6f, cy}, col);
            };
            auto vb = [&](float x) { // 竖条：半高s*0.6 半宽s*0.075
                dl->AddRectFilled({x - s * 0.075f, cy - s * 0.6f},
                                  {x + s * 0.075f, cy + s * 0.6f}, col);
            };
            switch (kind) {
                case 0: vb(cx - s * 0.6f); tri(cx + s * 0.2f, false); break; // ◀|
                case 1:
                    if (showPauseIcon) { vb(cx - s * 0.3f); vb(cx + s * 0.3f); } // ⏸
                    else tri(cx, true);                                            // ▶
                    break;
                case 2: tri(cx - s * 0.2f, true); vb(cx + s * 0.6f); break;      // |▶
            }
            rect->x1 = bx1; rect->y1 = by1;
            rect->x2 = bx2; rect->y2 = by2;
            rect->valid = true;
        };

        // 实际按钮组宽 < 布局槽位(kNavBtnsW)时整组水平居中（间距均匀）
        float navStart = curX + (c.kNavBtnsW - (btnS * 3.0f + c.kNavBtnGap * 2.0f)) * 0.5f;
        drawNavBtn(&g_infoBarPrevBtn, navStart, 0);
        drawNavBtn(&g_infoBarPlayBtn, navStart + btnS + c.kNavBtnGap, 1);
        drawNavBtn(&g_infoBarNextBtn, navStart + (btnS + c.kNavBtnGap) * 2.0f, 2);
        curX += c.kNavBtnsW + c.kNavInfoGap;
    }

    // info 部分（序号/类型/尺寸/缩放，白色；文件名在最左组）
    ImGui::GetForegroundDrawList()->AddText(
        ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(curX, 4.0f),
        IM_COL32(255, 255, 255, (int)(255 * alpha)), info);
    curX += c.infoW;
}
// ── 信息栏绘制·开关组: 特效/FPS/suffix/滚轮/隐藏/顶置/速退/多实例 ──
static void rfInfoBarDrawSwitches(ViewerState& v, InfoBarCtx& c, float& curX) {
    const float alpha = c.alpha;
    const ImVec2 mousePos = c.mousePos;
    const float centerFontH = c.centerFontH;

    // 动态模式开关（FPS左侧, 可点击循环 静态→节能→动态→静态, 左右各20px间隔）
    // (#3443: 接管原特效级别设置位) #10892 安装程序版: 纯展示 — 无hover/tooltip/热区
    curX += c.kFxGap;
    {
        const bool dynInteractive = !selfinst::g_installerMode;
        float fx1 = curX, fy1 = 4.0f, fx2 = curX + c.dynW, fy2 = 4.0f + centerFontH;
        bool fxHov = dynInteractive &&
                     (mousePos.x >= fx1 && mousePos.x <= fx2 && mousePos.y >= fy1 && mousePos.y <= fy2);
        // 基色: 静态=灰 节能=绿 动态=蓝 (#16770 风主令配色)
        ImU32 dynBasic;
        switch (c.dynMode) {
            case 0:  dynBasic = IM_COL32(150, 150, 150, (int)(255 * alpha)); break; // 静态=灰
            case 1:  dynBasic = IM_COL32(80, 220, 80, (int)(255 * alpha)); break;   // 节能=绿
            default: dynBasic = IM_COL32(80, 160, 255, (int)(255 * alpha)); break;  // 动态=蓝
        }
        ImU32 dynCol = fxHov
            ? IM_COL32(255, 235, 120, (int)(255 * alpha))
            : dynBasic;
        if (fxHov) {
            // hover 高亮背景(#16769 风主令: 删除hover提示tooltip, 仅保留背景高亮)
            ImGui::GetForegroundDrawList()->AddRectFilled(
                ImVec2(fx1, fy1), ImVec2(fx2, fy2),
                IM_COL32(255, 255, 255, (int)(40 * alpha)), 3.0f);
        }
        ImGui::GetForegroundDrawList()->AddText(
            ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(curX, 4.0f),
            dynCol, c.dynLabels[c.dynMode]);
        // 记录点击区域(仅可交互版; 安装程序版保持 invalid,
        // input_handler 的 onFx 恒 false → 点击不触发切换)
        if (dynInteractive) {
            g_infoBarFxBtn.x1 = fx1; g_infoBarFxBtn.y1 = fy1;
            g_infoBarFxBtn.x2 = fx2; g_infoBarFxBtn.y2 = fy2;
            g_infoBarFxBtn.valid = true;
        }
    }
    curX += c.dynW + c.kFxGap;

    // FPS 部分（可点击，根据模式着色：0=绿, 1=蓝, 2=橙）
    // (#3443) 静态/节能档隐藏(fpsMode强制垂直同步, 无需调节)
    if (!c.hideFps) {
        float fx1 = curX, fy1 = 4.0f, fx2 = curX + c.fpsW, fy2 = 4.0f + centerFontH;
        bool fpsHov = (mousePos.x >= fx1 && mousePos.x <= fx2 && mousePos.y >= fy1 && mousePos.y <= fy2);
        // 根据 fpsMode 选择基色
        ImU32 fpsBaseCol;
        switch (g_config.fpsMode) {
            case 0: // 垂直同步 → 绿色
                fpsBaseCol = IM_COL32(80, 220, 80, (int)(255 * alpha));
                break;
            case 1: // 自定义FPS上限 → 蓝色
                fpsBaseCol = IM_COL32(80, 160, 255, (int)(255 * alpha));
                break;
            case 2: // 无限制 → 橙色
            default:
                fpsBaseCol = IM_COL32(255, 165, 30, (int)(255 * alpha));
                break;
        }
        // hover 时高亮加亮
        ImU32 fpsCol = fpsHov
            ? IM_COL32(255, 235, 120, (int)(255 * alpha))
            : fpsBaseCol;
        if (fpsHov) {
            ImGui::GetForegroundDrawList()->AddRectFilled(
                ImVec2(fx1, fy1), ImVec2(fx2, fy2),
                IM_COL32(255, 255, 255, (int)(40 * alpha)), 3.0f);
            // hover tooltip: 当前限帧模式(模式名与点击切换toast一致,
            // 自定义上限附具体值)
            const char* modeName = (g_config.fpsMode == 0) ? _("垂直同步")
                                 : (g_config.fpsMode == 1) ? _("自定义FPS上限")
                                                            : _("无限制");
            char tip[128];
            if (g_config.fpsMode == 1)
                snprintf(tip, sizeof(tip), "%s: %s %d", _("FPS模式"),
                         modeName, g_config.customFpsCap);
            else
                snprintf(tip, sizeof(tip), "%s: %s", _("FPS模式"), modeName);
            infoBarTooltip(tip);
        }
        ImGui::GetForegroundDrawList()->AddText(
            ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(curX, 4.0f),
            fpsCol, c.fpsStr);
        // 记录点击区域
        g_infoBarFpsBtn.x1 = fx1; g_infoBarFpsBtn.y1 = fy1;
        g_infoBarFpsBtn.x2 = fx2; g_infoBarFpsBtn.y2 = fy2;
        g_infoBarFpsBtn.valid = true;
        curX += c.fpsW;
    } else {
        g_infoBarFpsBtn.valid = false; // 隐藏: 无热区, 点击不触发切换
    }

    // suffix 部分（白色: 音量/进度等, 紧跟FPS的状态文字, 无热区）
    if (c.suffixStr[0]) {
        ImGui::GetForegroundDrawList()->AddText(
            ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(curX, 4.0f),
            IM_COL32(255, 255, 255, (int)(255 * alpha)), c.suffixStr);
        curX += c.suffixW;
    }
    curX += c.kSwGap;

    // 滚轮模式部分（可点击，hover 变色）
    {
        float wx1 = curX, wy1 = 4.0f, wx2 = curX + c.wheelW, wy2 = 4.0f + centerFontH;
        bool wheelHov = (mousePos.x >= wx1 && mousePos.x <= wx2 && mousePos.y >= wy1 && mousePos.y <= wy2);
        // hover 时黄色，否则白色
        ImU32 wheelCol = wheelHov
            ? IM_COL32(255, 210, 60, (int)(255 * alpha))
            : IM_COL32(255, 255, 255, (int)(255 * alpha));
        // hover 时半透明高亮背景
        if (wheelHov) {
            ImGui::GetForegroundDrawList()->AddRectFilled(
                ImVec2(wx1, wy1), ImVec2(wx2, wy2),
                IM_COL32(255, 255, 255, (int)(40 * alpha)), 3.0f);
            // (#3030 风主令) hover 提示: 当前滚轮模式 + 按住 Alt 临时交换
            infoBarTooltip(v.wheelMode == WheelMode::Zoom
                               ? _("滚轮缩放，Alt+滚轮切换")
                               : _("滚轮切换，Alt+滚轮缩放"));
        }
        ImGui::GetForegroundDrawList()->AddText(
            ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(curX, 4.0f),
            wheelCol, c.wheelHint);
        // 记录点击区域
        g_infoBarWheelModeBtn.x1 = wx1; g_infoBarWheelModeBtn.y1 = wy1;
        g_infoBarWheelModeBtn.x2 = wx2; g_infoBarWheelModeBtn.y2 = wy2;
        g_infoBarWheelModeBtn.valid = true;
    }
    curX += c.wheelW + c.kSwGap;

    // 隐藏开关部分（可点击，hover 变色；隐藏中=橙色，显示中=白色，
    // 同顶置配色。点击切换图片隐藏状态，处理在 input_handler.cpp）
    {
        float hx1 = curX, hy1 = 4.0f, hx2 = curX + c.hideW, hy2 = 4.0f + centerFontH;
        bool hideHov = (mousePos.x >= hx1 && mousePos.x <= hx2 && mousePos.y >= hy1 && mousePos.y <= hy2);
        ImU32 hideCol = hideHov
            ? IM_COL32(255, 210, 60, (int)(255 * alpha))
            : (v.imageHidden
                   ? IM_COL32(255, 165, 30, (int)(255 * alpha))
                   : IM_COL32(255, 255, 255, (int)(255 * alpha)));
        if (hideHov) {
            ImGui::GetForegroundDrawList()->AddRectFilled(
                ImVec2(hx1, hy1), ImVec2(hx2, hy2),
                IM_COL32(255, 255, 255, (int)(40 * alpha)), 3.0f);
            // tooltip: 动作说明 + 当前键位(toggle_image_hidden默认H, 键鼠设置可改绑)
            std::string scHide =
                keybinds().shortcutForAction("toggle_image_hidden");
            std::string tipHide = _s("图片隐藏开关");
            if (!scHide.empty())
                tipHide += " (" + scHide + ")";
            infoBarTooltip(tipHide.c_str());
        }
        ImGui::GetForegroundDrawList()->AddText(
            ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(curX, 4.0f),
            hideCol, c.hideHint);
        // 记录点击区域
        g_infoBarHideBtn.x1 = hx1; g_infoBarHideBtn.y1 = hy1;
        g_infoBarHideBtn.x2 = hx2; g_infoBarHideBtn.y2 = hy2;
        g_infoBarHideBtn.valid = true;
    }
    curX += c.hideW + c.kSwGap;

    // 顶置开关部分（可点击，hover 变色；开启=橙色，关闭=白色）
    {
        float tx1 = curX, ty1 = 4.0f, tx2 = curX + c.topmostW, ty2 = 4.0f + centerFontH;
        bool topHov = (mousePos.x >= tx1 && mousePos.x <= tx2 && mousePos.y >= ty1 && mousePos.y <= ty2);
        // hover 时黄色；开启时橙色，关闭时白色（有效值=本图覆盖优先）
        ImU32 topCol = topHov
            ? IM_COL32(255, 210, 60, (int)(255 * alpha))
            : (imageAlwaysOnTop()
                   ? IM_COL32(255, 165, 30, (int)(255 * alpha))
                   : IM_COL32(255, 255, 255, (int)(255 * alpha)));
        if (topHov) {
            ImGui::GetForegroundDrawList()->AddRectFilled(
                ImVec2(tx1, ty1), ImVec2(tx2, ty2),
                IM_COL32(255, 255, 255, (int)(40 * alpha)), 3.0f);
        }
        ImGui::GetForegroundDrawList()->AddText(
            ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(curX, 4.0f),
            topCol, c.topmostHint);
        // 记录点击区域
        g_infoBarTopMostBtn.x1 = tx1; g_infoBarTopMostBtn.y1 = ty1;
        g_infoBarTopMostBtn.x2 = tx2; g_infoBarTopMostBtn.y2 = ty2;
        g_infoBarTopMostBtn.valid = true;
    }
    curX += c.topmostW + c.kSwGap;

    // 速退开关部分（可点击切换；开启=橙色，关闭=白色，hover 黄色；
    // hover 提示"鼠标离开图片即退出"）
    // (#17069) 音乐模式永不速退(启动强制驻留), 开关无意义 → 整段隐藏, 热区不发布
    if (!c.hideResident) {
        float rx1 = curX, ry1 = 4.0f, rx2 = curX + c.residentW, ry2 = 4.0f + centerFontH;
        bool resHov = (mousePos.x >= rx1 && mousePos.x <= rx2 && mousePos.y >= ry1 && mousePos.y <= ry2);
        ImU32 resCol = resHov
            ? IM_COL32(255, 210, 60, (int)(255 * alpha))
            : (v.residentMode
                   ? IM_COL32(255, 255, 255, (int)(255 * alpha))
                   : IM_COL32(255, 165, 30, (int)(255 * alpha)));
        if (resHov) {
            ImGui::GetForegroundDrawList()->AddRectFilled(
                ImVec2(rx1, ry1), ImVec2(rx2, ry2),
                IM_COL32(255, 255, 255, (int)(40 * alpha)), 3.0f);
            infoBarTooltip(_("鼠标离开图片即退出"));
        }
        ImGui::GetForegroundDrawList()->AddText(
            ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(curX, 4.0f),
            resCol, c.residentHint);
        // 记录点击区域
        g_infoBarResidentBtn.x1 = rx1; g_infoBarResidentBtn.y1 = ry1;
        g_infoBarResidentBtn.x2 = rx2; g_infoBarResidentBtn.y2 = ry2;
        g_infoBarResidentBtn.valid = true;
    } else {
        g_infoBarResidentBtn.valid = false;
    }

    curX += c.residentW + c.kSwGap;

    // 多实例开关部分（可点击切换设置窗口"允许多开"；开=橙色，关=白色）
    // 单实例检查只在启动时执行 → 本开关只写配置并持久化，对之后
    // 新启动的实例生效（当前实例行为不变）
    // (#3509) 音乐模式不共享单实例判定(音乐实例仅互杀) → 整段隐藏, 热区不发布
    if (!c.hideMultiInst) {
        const bool miInteractive = !selfinst::g_installerMode;
        float mi1 = curX, my1 = 4.0f, mi2 = curX + c.multiInstW,
              my2 = 4.0f + centerFontH;
        bool miHov = miInteractive && (mousePos.x >= mi1 && mousePos.x <= mi2 &&
                                       mousePos.y >= my1 && mousePos.y <= my2);
        ImU32 miCol = miHov
            ? IM_COL32(255, 210, 60, (int)(255 * alpha))
            : (g_config.allowMultiInstance
                   ? IM_COL32(255, 165, 30, (int)(255 * alpha))
                   : IM_COL32(255, 255, 255, (int)(255 * alpha)));
        if (miHov) {
            ImGui::GetForegroundDrawList()->AddRectFilled(
                ImVec2(mi1, my1), ImVec2(mi2, my2),
                IM_COL32(255, 255, 255, (int)(40 * alpha)), 3.0f);
        }
        ImGui::GetForegroundDrawList()->AddText(
            ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(curX, 4.0f),
            miCol, c.multiInstHint);
        // 安装程序版不发布热区(同特效项)，点击不触发切换
        if (miInteractive) {
            g_infoBarMultiInstBtn.x1 = mi1; g_infoBarMultiInstBtn.y1 = my1;
            g_infoBarMultiInstBtn.x2 = mi2; g_infoBarMultiInstBtn.y2 = my2;
            g_infoBarMultiInstBtn.valid = true;
        }
    } else {
        g_infoBarMultiInstBtn.valid = false;
    }

    ImGui::PopFont(); // 0.93f
}

// ── 信息栏绘制·右上角最小化/关闭按钮 ──
static void rfInfoBarDrawCornerBtns(ViewerState& v, const InfoBarCtx& c) {
    const float alpha = c.alpha;

    // 右上角"最小化"按钮（—）：紧邻关闭按钮左侧
    {
        ImDrawList* dl = ImGui::GetForegroundDrawList();
        // (#2581) 超大字体自适应：按钮随主字体放大(24px基准)，垂直居中于自适应信息栏
        float btnSize = ImClamp(ImGui::GetStyle().FontSizeBase * 1.5f, 24.0f, g_infoBarH - 2.0f);
        float cx2 = v.screenW;                   // 关闭按钮右边缘 = 屏幕右边缘
        float cy2 = g_infoBarH * 0.5f + btnSize * 0.5f; // 垂直居中于信息栏
        // 最小化按钮在关闭按钮左侧
        float bx2 = cx2 - btnSize;
        float by2 = cy2;
        float bx1 = bx2 - btnSize;
        float by1 = by2 - btnSize;
        ImVec2 mp = ImGui::GetIO().MousePos;
        bool hov = (mp.x >= bx1 && mp.x <= bx2 && mp.y >= by1 && mp.y <= by2);
        if (hov) {
            dl->AddRectFilled(ImVec2(bx1, by1), ImVec2(bx2, by2),
                              IM_COL32(255, 255, 255, (int)(50 * alpha)), 4.0f);
        }
        // "—" 横线图标（浅灰白色，悬停时加亮）
        ImU32 minCol = hov ? IM_COL32(255, 255, 255, (int)(255 * alpha))
                           : IM_COL32(210, 210, 210, (int)(230 * alpha));
        float inset = btnSize * 0.28f;
        float tk = std::max(1.5f, btnSize * 0.09f);
        float midY = (by1 + by2) * 0.5f;
        dl->AddLine(ImVec2(bx1 + inset, midY),
                    ImVec2(bx2 - inset, midY), minCol, tk);
        g_infoBarMinBtn.x1 = bx1; g_infoBarMinBtn.y1 = by1;
        g_infoBarMinBtn.x2 = bx2; g_infoBarMinBtn.y2 = by2;
        g_infoBarMinBtn.valid = true;
    }

    // 右上角"退出"按钮（大叉 ✕）：红色 X 图标，鼠标悬停高亮，点击退出程序
    // 按钮右侧与信息栏右边缘对齐
    {
        ImDrawList* dl = ImGui::GetForegroundDrawList();
        // 按钮尺寸跟随信息栏高度(#2581 自适应，24px基准)，垂直居中于信息栏
        float btnSize = ImClamp(ImGui::GetStyle().FontSizeBase * 1.5f, 24.0f, g_infoBarH - 2.0f);
        float bx2 = v.screenW;                   // 右边贴齐信息栏右边缘
        float by2 = g_infoBarH * 0.5f + btnSize * 0.5f; // 垂直居中于信息栏
        float bx1 = bx2 - btnSize;
        float by1 = by2 - btnSize;
        // 悬停检测：使用 imgui 的全局鼠标位置（不受 NoInputs 影响）
        ImVec2 mp = ImGui::GetIO().MousePos;
        bool hov = (mp.x >= bx1 && mp.x <= bx2 && mp.y >= by1 && mp.y <= by2);
        // 背景：悬停时半透明白底
        if (hov) {
            dl->AddRectFilled(ImVec2(bx1, by1), ImVec2(bx2, by2),
                              IM_COL32(255, 255, 255, (int)(50 * alpha)), 4.0f);
        }
        // X 图标（红色，悬停时加亮）
        ImU32 xCol = hov ? IM_COL32(255, 110, 110, (int)(255 * alpha))
                         : IM_COL32(220, 90, 90, (int)(230 * alpha));
        float inset = btnSize * 0.28f;
        float tk = std::max(1.5f, btnSize * 0.09f);
        dl->AddLine(ImVec2(bx1 + inset, by1 + inset),
                    ImVec2(bx2 - inset, by2 - inset), xCol, tk);
        dl->AddLine(ImVec2(bx2 - inset, by1 + inset),
                    ImVec2(bx1 + inset, by2 - inset), xCol, tk);
        // 记录按钮矩形（屏幕坐标）供 input_handler.cpp 检测点击
        g_infoBarCloseBtn.x1 = bx1; g_infoBarCloseBtn.y1 = by1;
        g_infoBarCloseBtn.x2 = bx2; g_infoBarCloseBtn.y2 = by2;
        g_infoBarCloseBtn.valid = true;
    }
}

// ── 信息栏隐藏时按钮矩形无效 ──
static void rfInfoBarInvalidRects() {
    // 信息栏隐藏时按钮矩形无效
    g_infoBarCloseBtn.valid = false;
    g_infoBarMinBtn.valid = false;
    g_infoBarWheelModeBtn.valid = false;
    g_infoBarTopMostBtn.valid = false;
    g_infoBarResidentBtn.valid = false;
    g_infoBarFpsBtn.valid = false;
    g_infoBarFxBtn.valid = false;
    g_infoBarMultiInstBtn.valid = false;
    g_infoBarAboutBtn.valid = false;
    // 导航三按钮
    g_infoBarPrevBtn.valid = false;
    g_infoBarPlayBtn.valid = false;
    g_infoBarNextBtn.valid = false;
}

// ── 信息栏域编排 ──
static void rfInfoBar(ViewerState& v) {
    g_rfStage = "rf.infobar";
    if (v.infoBarVisible && !desktopWallpaperIsActive()) {
        InfoBarCtx c;
        rfInfoBarPrepare(v, c);
        rfInfoBarLayout(v, c);
        float curX = c.startX;
        rfInfoBarDrawLeft(v, c, curX);
        rfInfoBarDrawNav(v, c, curX);
        rfInfoBarDrawSwitches(v, c, curX);
        rfInfoBarDrawCornerBtns(v, c);
    } else {
        rfInfoBarInvalidRects();
    }
}
// ============================================================================
// renderFrame 管线域函数(#3114 拆分, 纯搬运)
// ============================================================================

// ── ImGui帧开始: io尺寸/键态物理校正/uia泵 ──
static void rfImGuiNewFrame(ViewerState& v) {
    // ImGui 帧
    extern void ImGui_ImplWin32_NewFrame();
    extern void ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui_ImplDX11_NewFrame();
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(v.screenW, v.screenH);
    io.DisplayFramebufferScale = ImVec2(1.0f, 1.0f);
#ifdef _WIN32
    // (#2220) 鼠标键态物理校正 — 消息驱动的 ImGui 键态在释放消息丢失时
    // (窗口失焦/最小化/切换瞬间的边角, 与上方 WndProc 捕获互补) 残留
    // MouseDown=true: 后续点击没有按下沿("第一次点击无反应"), 持续抑制
    // 图片交互("卡死"感)。物理键态与窗口消息路由无关, 每帧用它校正残留
    // (物理已释放而消息态仍按下 → 补发释放事件)。
    // uia注入期间跳过: 脚本自己管理按键生命周期, 防物理校正补发release
    // 打断注入的按住/拖动。
    // (#2952 D5) RPC input注入会话期同享跳过: PostMessage注入的按住态
    // 不对应物理按键(GetAsyncKeyState恒松开), 物理校正会把跨帧按住
    // (拖动语义)当残留清除 — #2951会话期注入序列独占io, 与uia同语义。
    // 会话超时后恢复校正 = 注入序列漏UP时残留按住态自愈(#2220原设计)。
    if (!uia::injectingMouse() && !editor::rpcInputSessionActive()) {
        bool physL = inputcore::mouseDown(VK_LBUTTON);   // (#3049) 统一核心电平
        bool physR = inputcore::mouseDown(VK_RBUTTON);
        bool physM = inputcore::mouseDown(VK_MBUTTON);
        if (io.MouseDown[0] && !physL) io.AddMouseButtonEvent(0, false);
        if (io.MouseDown[1] && !physR) io.AddMouseButtonEvent(1, false);
        if (io.MouseDown[2] && !physM) io.AddMouseButtonEvent(2, false);
    }
#endif
    uia::pumpEvents();   // 通用UI自动化: 到期注入事件发射(官方io事件队列)
    ImGui::NewFrame();
}

// ── 主题/字号/字体栈; 返回全局UI字体指针 ──
static ImFont* rfThemeBegin() {
    g_rfStage = "rf.theme";

    // #2220: 消费Esc弹窗关闭请求 — 必须在所有BeginPopup之前 → 当帧即关
    consumeCloseImGuiPopupsRequest();

    // 应用 UI 主题颜色（每帧，影响所有后续 ImGui 窗口/面板/弹窗）
    applyUITheme();

    // 每帧NewFrame后立即设置字号（直接修改当前帧生效的值；乘以系统 DPI）
    float uiSize = dpi((float)g_config.uiFontSize);
    ImGui::GetStyle().FontSizeBase = uiSize;
    // 通过PushFont(nullptr, size)强制将新字号应用到当前帧字体栈
    ImGui::PushFont(nullptr, uiSize);

    // 全局UI字体：若用户选择了非默认字体，应用到整个UI（歌词除外，歌词有自己的字体选择）
    ImFont* uiFont = getUIFont();
    if (uiFont)
        ImGui::PushFont(uiFont, uiSize);
    return uiFont;
}

// ── ##fcc 全屏窗口 Begin ──
static void rfMainWindowBegin(ViewerState& v) {
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar |
        ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoCollapse |
        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground |
        ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoInputs;

    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(ImVec2(v.screenW, v.screenH));
    // 真实窗口内边距快照：##fcc 压零后，作用域内 Begin 的 tooltip 窗口
    // (SetTooltip 继承当前样式栈) 需用它恢复，否则文字贴边、CJK 字形底部被裁剪
    const ImVec2 realWinPadding = ImGui::GetStyle().WindowPadding;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::Begin("##fcc", nullptr, flags);
    g_rfStage = "rf.imgwin";
}

// ── 图片占位 + 贝塞尔曲线overlay ──
static void rfImageOverlay(ViewerState& v) {
    if (v.dimsLoaded && v.baseW > 0 && v.baseH > 0 && v.textureId &&
        !v.imageHidden) { // 隐藏模式不建 ##img 占位/不画曲线overlay
        float imgX = (v.screenW - v.baseW) * 0.5f;
        float imgY = (v.screenH - v.baseH) * 0.5f;
        float dispW = v.baseW * v.scale;
        float dispH = v.baseH * v.scale;
        float cx = imgX + dispW * 0.5f + v.offsetX;
        float cy = imgY + dispH * 0.5f + v.offsetY;

        ImGui::SetCursorScreenPos(ImVec2(cx - dispW * 0.5f, cy - dispH * 0.5f));
        ImGui::InvisibleButton("##img", ImVec2(dispW, dispH));

        // 在图像上绘制贝塞尔曲线覆盖层（仅在visible时）
        if (g_overlay.visible) {
            ImDrawList* dl = ImGui::GetWindowDrawList();
            float ocx = v.screenW * 0.5f + v.offsetX;
            float ocy = v.screenH * 0.5f + v.offsetY;
            // 线框随图像镜像; (#2957) 编辑器画布旋转/翻转经折算口径
            // (editorOverlayRotDeg/FlipH: 画布方向→curve系rot/flip)
            drawOverlay(dl, ocx, ocy, dispW, dispH,
                        editor::editorOverlayRotDeg(),
                        (float)v.lastMouseX, (float)v.lastMouseY,
                        g_config.bezierHandleRadius,
                        editor::editorOverlayFlipH());
        }
    }
}

// ── (#2963) 十字光标(全局) ──
static void rfCrossCursorOverlay() {
    // (#2963) 十字光标(全局): 勾选且鼠标在画布上时(不限工具), 显示贯穿全图
    // 的单像素宽横竖参考线; 反色渲染同非矢量图线框(#14837): 白色+关线AA+
    // invertBlendOn/OffCb回调(result=1-dst)。画在##fcc层(后Begin的面板窗口
    // 自然遮挡, 与曲线overlay同层同语义); 环光标(drawInvertCursor GPU pass)
    // 与十字交叠处双重反转回原色(XOR语义)。绑定线框/预览模式抑制(同环)。
    if (editor::isEditorActive()) {
        auto& ectx = editor::editorCtx();
        if (ectx.cursor.crossCursor &&
            !ectx.brush.bindFrame && !ectx.previewMode) {
            float cbx, cby, cbw, cbh;
            ectx.getCanvasScreenRect(cbx, cby, cbw, cbh);
            if (cbw > 0 && cbh > 0) {
                const ImVec2& mp = ImGui::GetIO().MousePos;
                if (mp.x >= cbx && mp.x < cbx + cbw && mp.y >= cby && mp.y < cby + cbh) {
                    ImDrawList* cdl = ImGui::GetWindowDrawList();
                    // 单像素对齐: 线中心=像素列/行中心(floor+0.5), 关AA=精确1px硬边
                    const float lx = std::floor(mp.x) + 0.5f;
                    const float ly = std::floor(mp.y) + 0.5f;
                    cdl->AddCallback(invertBlendOnCb, nullptr);
                    const ImDrawListFlags prevFlags = cdl->Flags;
                    cdl->Flags &= ~(ImDrawListFlags_AntiAliasedLines |
                                    ImDrawListFlags_AntiAliasedLinesUseTex);
                    cdl->AddLine(ImVec2(lx, cby), ImVec2(lx, cby + cbh), IM_COL32_WHITE, 1.0f);
                    cdl->AddLine(ImVec2(cbx, ly), ImVec2(cbx + cbw, ly), IM_COL32_WHITE, 1.0f);
                    cdl->Flags = prevFlags;
                    cdl->AddCallback(invertBlendOffCb, nullptr);
                }
            }
        }
    }
}
// ── 图片区域右上角"最小化/关闭"按钮 ──
static void rfImgCornerBtns(ViewerState& v) {
    // 图片区域右上角"最小化/关闭"按钮 — 同信息栏右侧图标样式，
    // 默认隐藏，鼠标悬浮图片右上角触发区时淡入显示（见 computeImgCornerBtnGeom）。
    // 信息栏可见时不绘制（屏幕右上已有同款按钮，避免重叠）。
    // (#3366) 安装程序（非分享程序）红叉关闭按钮常态显示：hover 淡入仅保留给
    // 最小化；关闭 X 恒满 alpha（无悬停也可见可点），用户随时能关掉安装窗口。
    {
        ImgCornerBtnGeom geom = computeImgCornerBtnGeom();
        const bool installerCloseAlways =
            selfinst::g_installerMode && !selfinst::g_shareMode;
        bool show = geom.available && !v.infoBarVisible &&
                    (s_imgCornerAlpha > 0.01f || installerCloseAlways);
        if (show) {
            ImDrawList* dl = ImGui::GetWindowDrawList();
            float alpha = s_imgCornerAlpha;
            float closeAlpha = installerCloseAlways ? 1.0f : alpha;
            float bs = geom.btnSize;
            ImVec2 mp = ImGui::GetIO().MousePos;
            // 关闭（右）+ 最小化（左），两个相邻正方形贴图片右上角
            float closeX2 = geom.stripR, closeX1 = geom.stripR - bs;
            float minX2 = closeX1, minX1 = closeX1 - bs;
            float y1 = geom.stripT, y2 = geom.stripT + bs;

            // 最小化按钮 "—"（浅灰白横线，悬停加亮+半透明白底）
            // (#3366) 未淡入时（如安装器常态只显示关闭 X）不绘制、矩形无效
            // — 隐形按钮不可点，避免误触最小化。
            if (alpha > 0.01f) {
                bool hov = (mp.x >= minX1 && mp.x <= minX2 &&
                            mp.y >= y1 && mp.y <= y2);
                if (hov) {
                    dl->AddRectFilled(ImVec2(minX1, y1), ImVec2(minX2, y2),
                                      IM_COL32(255, 255, 255, (int)(50 * alpha)), 4.0f);
                }
                ImU32 minCol = hov ? IM_COL32(255, 255, 255, (int)(255 * alpha))
                                   : IM_COL32(210, 210, 210, (int)(230 * alpha));
                float inset = bs * 0.28f;
                float tk = std::max(1.5f, bs * 0.09f);
                float midY = (y1 + y2) * 0.5f;
                dl->AddLine(ImVec2(minX1 + inset, midY),
                            ImVec2(minX2 - inset, midY), minCol, tk);
                g_imgCornerMinBtn.x1 = minX1; g_imgCornerMinBtn.y1 = y1;
                g_imgCornerMinBtn.x2 = minX2; g_imgCornerMinBtn.y2 = y2;
                g_imgCornerMinBtn.valid = true;
            } else {
                g_imgCornerMinBtn.valid = false;
            }
            // 关闭按钮 "✕"（红色 X，悬停加亮+半透明白底）
            {
                bool hov = (mp.x >= closeX1 && mp.x <= closeX2 &&
                            mp.y >= y1 && mp.y <= y2);
                if (hov) {
                    dl->AddRectFilled(ImVec2(closeX1, y1), ImVec2(closeX2, y2),
                                      IM_COL32(255, 255, 255, (int)(50 * closeAlpha)), 4.0f);
                }
                ImU32 xCol = hov ? IM_COL32(255, 110, 110, (int)(255 * closeAlpha))
                                 : IM_COL32(220, 90, 90, (int)(230 * closeAlpha));
                float inset = bs * 0.28f;
                float tk = std::max(1.5f, bs * 0.09f);
                dl->AddLine(ImVec2(closeX1 + inset, y1 + inset),
                            ImVec2(closeX2 - inset, y2 - inset), xCol, tk);
                dl->AddLine(ImVec2(closeX2 - inset, y1 + inset),
                            ImVec2(closeX1 + inset, y2 - inset), xCol, tk);
                g_imgCornerCloseBtn.x1 = closeX1; g_imgCornerCloseBtn.y1 = y1;
                g_imgCornerCloseBtn.x2 = closeX2; g_imgCornerCloseBtn.y2 = y2;
                g_imgCornerCloseBtn.valid = true;
            }
        } else {
            // 隐藏/不可用时矩形无效（点击不拦截）
            g_imgCornerMinBtn.valid = false;
            g_imgCornerCloseBtn.valid = false;
        }
    }
}

// ── 引导提示 + toast + hover提示域 ──
static void rfToastAndHoverTips(ViewerState& v) {
    // (#3022 风主令#15341) 「按鼠标右键查看功能菜单。」引导 toast —
    // WARP 先行期 DX 帧不在前台(弹了看不见), 接管后才弹; 次数配额/每进程去重
    // 见 onboardMenuHintTick(settings_ui.cpp)。
    if (!warpboot::interactionActive())
        onboardMenuHintTick();

    // 提示文字（Toast）— 显示在鼠标光标上方
    // 用ForegroundDrawList绘制(最上层), 避免被编辑器工具面板等后绘制的窗口遮挡
    g_rfStage = "rf.toast";
    // (#2868风主令) toastHideTime一次性设定持续计时(不再顺延); 计时到但
    // 挂起(toastHoverHold: 悬停盒内/拖动中)→不消失全亮显示, 鼠标离开→立刻消失
    if (!v.toastText.empty() &&
        (v.currentTime < v.toastHideTime || v.toastHoverHold)) {
        // (#2868风主令) 悬停挽留=挂起而非顺延: toastHideTime持续计时不冻结,
        // 计时到鼠标仍在盒内(或拖动中, 拖到屏幕边缘钳制时鼠标可能在盒外)
        // → toastHoverHold挂起(全亮不消失); 鼠标离开 → 过期清理当帧执行,
        // toast立刻消失。悬停期间计时照走(风主令: 持续计时, 离开即走)。
        // (#2876) 面板绘制抽为 drawTipPanel(toast 与 hover 提示共用实现),
        // 盒内命中用上帧实测矩形(拖动中 dragging 兜底, 静止时矩形稳定)
        {
            const ImVec2 hmp = ImGui::GetIO().MousePos;
            const bool inBox =
                hmp.x >= g_toastRect.x1 && hmp.x <= g_toastRect.x2 &&
                hmp.y >= g_toastRect.y1 && hmp.y <= g_toastRect.y2;
            v.toastHoverHold = inBox || v.toastDragging;
        }
        // 挂起期(计时已到仍挽留)恒全亮不淡出; 正常期尾段120ms淡出
        // (#2881风主令: 0.3s→120ms) (计时已过但本帧仍进显示块的离开帧,
        // 差值为负→钳0, 下一帧即清理)
        float alpha = (!v.toastHoverHold && v.toastHideTime - v.currentTime < 0.12f)
            ? (float)std::max(0.0, (v.toastHideTime - v.currentTime) / 0.12) : 1.0f;
        drawTipPanel(v.toastText, v.toastX, v.toastY, alpha, g_toastRect, false,
                     v.toastTipHash);
    }

    // (#2876) hover 提示面板(实现=toast 面板, uiTip 统一入口) — toast 显示
    // 期间避让(操作反馈优先, 防面板重叠+「不再提示」链接槽冲突), toast 过期
    // 后悬停仍在则恢复显示。生命周期: 悬停期间 showHoverTip 逐帧刷新时长
    // (弹出位置固定, 不跟随鼠标); 离开 hover 目标不立刻消失, 按「弹出提示
    // 时长」定时消失; 悬停面板内/拖动中挂起挽留(同 toast 语义)。
    {
        const bool toastVisible = !v.toastText.empty() &&
            (v.currentTime < v.toastHideTime || v.toastHoverHold);
        if (!v.hoverTipText.empty() && !toastVisible &&
            (v.currentTime < v.hoverTipHideTime || v.hoverTipHoverHold)) {
            {
                const ImVec2 hmp = ImGui::GetIO().MousePos;
                const bool inBox =
                    hmp.x >= g_hoverTipRect.x1 && hmp.x <= g_hoverTipRect.x2 &&
                    hmp.y >= g_hoverTipRect.y1 && hmp.y <= g_hoverTipRect.y2;
                v.hoverTipHoverHold = inBox || v.hoverTipDragging;
            }
            // 挂起期恒全亮; 正常期尾段120ms淡出(与 toast 一致的消失体验,
            // #2881风主令: 0.3s→120ms)
            float alpha = (!v.hoverTipHoverHold &&
                           v.hoverTipHideTime - v.currentTime < 0.12f)
                ? (float)std::max(0.0, (v.hoverTipHideTime - v.currentTime) / 0.12)
                : 1.0f;
            drawTipPanel(v.hoverTipText, v.hoverTipX, v.hoverTipY, alpha,
                         g_hoverTipRect, true, v.hoverTipHash);
        } else if (!v.hoverTipText.empty()) {
            // toast 优先避让期: 面板不可见, 命中矩形失效(防拖动命中幽灵
            // 面板)、挂起解除(过期计时照走, 恢复显示时按悬停状态重判)
            if (g_hoverTipRect.valid) g_hoverTipRect.valid = false;
            v.hoverTipHoverHold = false;
        }
    }

    // Toast 过期后清空文本，触发 updateWindowHitRegion 移除 Toast 区域
    // (#2868风主令) 挂起挽留: 计时到但悬停/拖动中不清理; 挂起解除当帧
    // (鼠标离开)立即清理 → 计时到+离开=立刻消失。清理后挂起态复位。
    if (!v.toastText.empty() && v.currentTime >= v.toastHideTime &&
        !v.toastHoverHold) {
        v.toastText.clear();
        v.needsUpdate = true;
        g_toastRect.valid = false;   // 同步失效矩形, 命中区域立即移除 Toast
        v.toastHoverHold = false;
        // (#2836) 同步失效「不再提示」链接命中区
        TipLinkRect inv;             // 默认 valid=false
        tipToastLinkRectSet(inv);
        tipToastCloseRectSet(TipCloseRect());   // (#2998) 红叉命中区同步失效
    }

    // (#2876) hover 提示过期清理 — 同 toast 语义(定时到+无挽留→消失)。
    // 矩形/挂起/拖动同步复位(面板消失即中止拖动); 链接槽: toast 未显示时
    // 同步失效(本面板的链接遗留), toast 显示期间槽归 toast 登记不清。
    if (!v.hoverTipText.empty() && v.currentTime >= v.hoverTipHideTime &&
        !v.hoverTipHoverHold) {
        v.hoverTipText.clear();
        v.needsUpdate = true;
        g_hoverTipRect.valid = false;
        v.hoverTipHoverHold = false;
        v.hoverTipDragging = false;
        const bool toastVisible = !v.toastText.empty() &&
            (v.currentTime < v.toastHideTime || v.toastHoverHold);
        if (!toastVisible) {
            TipLinkRect inv;          // 默认 valid=false
            tipToastLinkRectSet(inv);
            tipToastCloseRectSet(TipCloseRect());   // (#2998) 红叉命中区同步失效
        }
    }
}
// ── 弹窗/覆盖层域(##fcc End) ──
static void rfPopups(ViewerState& v) {
    g_rfStage = "rf.popups";
    // 后台忙碌提示(#2103) — 图片左下角黑边黄字(热重载/编译Shader/插件/
    // 扩展/预加载图片/视频/缩略图)。前景绘制(最上层, 不被面板遮挡)。
    busy::draw();
    // (#3078 #15550) 图片左下角「风吹吹+版本」关于徽标 — 鼠标悬停时显示,
    // 点击→设置「关于」页; busy/看门狗提示占用同位时让位(hintOccupied)。
    cornerabout::draw();
    // #2503 鼠标扫掠轨迹可视化对比(风主令#11682): CPU轨迹 vs GPU判定轨迹
    particles::drawSweepDebugOverlay();
    // #2663 云轨迹交互显示(风主令#12567): 种子线轨迹+stamp半径圈, 与
    // 生成的云带同屏验证 (env weather.cloudTrailDebug)
    dx11sky::drawTrailDebugOverlay();
    // #2793 悬停星座即时信息: 星座连线+鼠标旁名称标签 (input_handler
    // setAstroHover 状态 → 前景层绘制; 星点σ×2 在 ps_sky GPU 侧)
    dx11sky::drawAstroOverlay();
    // (#2838) 线框控制点 hover 提示 — 统一 uiTip(#2876 走 toast 面板: 位置
    // 固定可拖动, 悬停期间持续显示, 离开后按「弹出提示时长」消退); 图片
    // 隐藏/桌面壁纸模式不显示。
    if (!v.imageHidden && !desktopWallpaperIsActive())
        drawCurveAnchorHoverTip();
    // #10645 退出确认弹窗(下载任务进行中拦截用户退出) — 无条件绘制
    // (桌面壁纸/图片隐藏模式也要能交互)
    drawExitConfirmPopup();
    // #9707 看门狗卡死提示 — #2719 P1 已引擎化为 WatchdogBadgeNode
    // (UiCustomWidget 挂 /world/ui/watchdog, 下方 engine::uiDrawAll 统一绘制)
    ensureWatchdogBadgeNode();
    // #3117 优化15 试点: 十字光标节点化(挂 /world/ui/cross, 属性反射可查改;
    // 绘制仍在下方 legacy cursor_cross::render() 调用点 — z-order/门控不变)
    cursor_cross::ensureWorldNode();
    // 引擎 UI 域(refine-plan P1): "/world/ui" 子树声明式面板逐帧绘制
    // (lua fcc.node:create("UiWindow",...) 即出窗口; 性能: 空子树≈零开销)
    {
        engine::UiContext uictx{&ImGui::GetIO(), ImGui::GetIO().DeltaTime};
        engine::uiDrawAll(uictx);
    }
    // 右键菜单（桌面壁纸模式不显示；图片隐藏模式一并隐藏弹窗）
    if (!desktopWallpaperIsActive() && !v.imageHidden) {
      extern void settingsTryOpenContextMenu();
      settingsTryOpenContextMenu();
      extern void renderContextMenu();
      renderContextMenu();
    }
    // 文件重命名对话框(F2/菜单"文件操作→文件改名") — 模态弹层无条件渲染
    // (图片隐藏/壁纸模式下也不悬挂已打开的对话框)
    {
      extern void renderRenameDialog();
      renderRenameDialog();
    }

    // 性能面板(F9)同属弹层 — 图片隐藏模式一并隐藏
    if (!v.imageHidden)
        drawPerfPanel();

    // 安装程序版"安装"文字入口(BackgroundDrawList 直绘, 任意位置安全)
    selfInstOverlayHook();

    ImGui::End();
    ImGui::PopStyleVar(2);
}

// ── 顶层窗口面板域 ──
static void rfPanels(ViewerState& v) {
    g_rfStage = "rf.panels";
    // 安装向导窗口(##fcc End 之后作为独立顶层窗口, 需要交互!)
    selfInstWizardHook();

    // 插件UI绘制回调（在##fcc窗口外部，作为独立顶层窗口）
    plugins().broadcastUIDraw();

    // 声浪/声场设置面板(主体内置) — 与插件面板同样的顶层窗口
    // 图片隐藏模式一并隐藏设置面板
    if (!v.imageHidden)
        airwave::drawAirwavePanel();

    // 天气/天空/海洋专业面板(主体内置) — 同样顶层窗口
    if (!v.imageHidden)
        weather::drawWeatherPanel();

    // 视频控制面板（独立窗口，在##fcc End之后创建，确保z-order在##fcc之上）
    // 桌面壁纸模式：隐藏所有面板/信息栏
    // 图片隐藏模式面板冻结跳过渲染（内部可见状态保持，恢复显示时原样回来）
    if (!desktopWallpaperIsActive() && !v.imageHidden) {
      // fcp音频/动画控制面板分发 —
      //   动画fcp(含帧动画, 有无音频均可)→视频面板控制(接管动画+内嵌音频:
      //     播放/seek/倍率/循环/帧步进; fcpAnimCtx在面板内部判定);
      //   非动画fcp但含音频元数据→音乐面板控制(音乐语义: 播放控制一致)
      //   fcpAudioActive由tryAutoPlayFcpAudio置位(有audio条目才会播), 优先于常规判定
      bool fcpMusicPanel = g_viewer.fcpAudioActive && !g_viewer.fcpAudioAnimMode;
      // 内置动画上下文(看图所有动画格式GIF/WebP/ANI/FCP + 预览模式)→视频面板
      bool animPanel = false;
      if (!fcpMusicPanel) {
          if (editor::isEditorActive())
              animPanel = (editor::editorPreviewPlayer() != nullptr);
          else
              animPanel = (g_viewer.fcpPlayer.isLoaded() && g_viewer.fcpPlayer.isAnimated()) ||
                          (g_viewer.gifPlayer.isLoaded() && g_viewer.gifPlayer.isAnimated()) ||
                          (g_viewer.webpPlayer.isLoaded() && g_viewer.webpPlayer.isAnimated()) ||
                          (g_viewer.cursorPlayer.isLoaded() && g_viewer.cursorPlayer.isAnimated());
      }
      if (animPanel) {
          renderVideoControlPanel();  // 内置动画 → 视频面板控制
      } else if (g_viewer.isMusic || fcpMusicPanel) {
          renderMusicLyrics();
          renderMusicControlPanel();
      }
      else
          renderVideoControlPanel();  // 内部isMedia含fcp音频分支(fcpAudioCtx)
      // #2055: FBX/glb 3D查看模式左上角渲染调节面板(背景亮度/光照强度/AA)
      if (g_viewer.fbxPlayer.isLoaded() && !editor::isEditorActive())
          renderFbx3DPanel();
      // fcp动画帧歌词 — 看图模式(fcpPlayer)或编辑器预览模式(查询editor)
      {
          std::string lyrics;
          if (!editor::isEditorActive()) {
              if (g_viewer.fcpPlayer.isLoaded() && g_viewer.fcpPlayer.isAnimated())
                  lyrics = g_viewer.fcpPlayer.frameLyrics();
          } else if (editor::editorIsPreviewMode()) {
              lyrics = editor::editorPreviewLyrics();
          }
          if (!lyrics.empty()) renderFcpFrameLyrics(lyrics);
          else renderFcpFrameLyrics("");   // 空调用清缓存(退出动画时移除歌词)
      }
    }

    // 设置窗口 / 关联提示 / 物理参数窗口（桌面壁纸模式不显示）
    // 图片隐藏模式设置类窗口不渲染（隐藏前不可能打开—点击被设置窗口
    // 拦截；隐藏期间键盘误开则由 updateViewerFrameLogic 自动恢复图片显示）
    if (!desktopWallpaperIsActive() && !v.imageHidden) {
      renderSettingsWindow();
      renderAssocPrompt();
      crashrep::renderCrashReportWindow();  // 崩溃+看门狗卡死报告(#9711共用)
      hotreload::renderErrorWindow();   // 热重载报错独立窗口(贴图片左侧)
      renderPhysicsParamsWindow();
      renderCurvePhysicsWindow();
      renderAutoFitContourWindow(); // 自动匹配轮廓参数调节
      llm::renderChatWindow();      // AI助手交互窗口(L键开关)
      cursor_cross::render();       // 十字定位光标(#2299, cursor域RPC控制)
      // 捐赠对话框（密文 pay_ui；w/h=图片内容矩形右下角，
      // 原点=窗口左上；无图片内容时传 0 → 不画角标，对话框照常）
      {
        float payCx = v.screenW * 0.5f + v.offsetX;
        float payCy = v.screenH * 0.5f + v.offsetY;
        float payHw = v.dimsLoaded ? v.baseW * v.scale * 0.5f : 0.0f;
        float payHh = v.dimsLoaded ? v.baseH * v.scale * 0.5f : 0.0f;
        pay::renderBadgeAndDialogs(ImGui::GetForegroundDrawList(),
                                   payCx + payHw, payCy + payHh);
      }
    }
    // 插件/扩展付费对话框(插件单独收费; 独立于主体通道; 任意模式照常弹出)
    extpay::renderDialog();

    // (#3038) fcc加密体系密码模态框(任意模式每帧; 看图gate与编辑器共用单例)。
    // 收割成功解锁 → 看图模式重调 showImage 走完整解码路径(会话已缓存密钥;
    // 编辑器载入在 ensureEditorInitialized 逐帧重试, pendingImagePath未清即自愈)。
    if (fcpui::renderPwdDialog() && !editor::isEditorActive()) {
        int curIdx = g_viewer.images.currentIndex();
        showImage(curIdx);
    }

    // (#3036风主令#15427) 密码框取消(Esc/取消按钮)=程序直接退出:
    // 无内容可显示的锁定态不再驻留任何窗口(旧提示层方案已按风主令废除)。
    // 编辑器保存校验弹框取消≠退出(仅放弃本次保存保住工作), 载入 gate 型
    // (ensureEditorInitialized 逐帧重试会在取消后重弹=死循环)同样退出根除。
    if (fcpui::pwdDialogJustCancelled() &&
        (!editor::isEditorActive() || editor::editorLoadPending())) {
        extern HWND g_hwnd;   // platform_win32.cpp
        if (g_hwnd) PostMessageW(g_hwnd, WM_CLOSE, 0, 0);
    }
}
// ── 每帧tick域: 设置落盘/更新/崩溃报告/粒子UI/截屏面板 ──
static void rfTick(ViewerState& v) {
    g_rfStage = "rf.tick";
    // 设置落盘 tick（500ms 节流合并）。无条件每帧调用——覆盖设置窗口
    // /右键菜单均已关闭、无帧末 flush 点驱动的场景（settingsSave 为纯置脏）。
    // 桌面壁纸模式的 persistConfig 走 settingsSaveNow 立即落盘，不依赖本 tick。
    settingsTick();

    // 自动更新主线程 tick（Toast 派发/一次性 %TEMP% 清理/INSTALLING 完成
    // 后的优雅退出）。轻量：常态仅两次原子/互斥读。
    upd::tick();

    // 崩溃报告主线程 tick（当前文件名双缓冲快照供 filter 免锁读）。
    // 轻量：常态一次字符串比较。
    crashrep::tick(g_viewer.currentSource);
    // --test-crash: 渲染帧触发点（每帧计数, 180帧≈3秒后强制崩溃）
    crashrep::testCrashFrameTick();

    // 粒子系统UI
    // 粒子控制面板随图隐藏（全屏粒子渲染在独立overlay不受影响）
    if (particles::g_particleUI && !v.imageHidden)
        particles::g_particleUI->renderUI();

    // 截屏录屏设置面板(#2304, 每帧调用; 录制指示器独立于面板可见性)
    capture::renderPanel();

    rfTickEditorEntry(v);
    rfTickAudioHeal();
    rfTickPersist();
}

// ── tick域: 编辑器进入分发 + 编辑器面板 + 画笔光标钩子 ──
static void rfTickEditorEntry(ViewerState& v) {
    // 照片编辑器面板 (在renderFrame内渲染, 非全屏模式)
    // 混合撤销/重做: 帧行末观察粒子持久化数据变化 —
    // imageParticles[currentImage]相对观察基准有变化时把"变化前状态"入栈。
    // 放在本帧全部面板/输入处理之后: 保证下帧输入阶段(线框pushUndo/undo等)
    // 观察基准永远新鲜, 混合时间线入栈顺序正确。
    g_overlay.observeParticlesForUndo();
    {
        extern bool g_pendingEnterEditor;
        extern std::string g_pendingEditorPath;
        // (#15117) 插件格式转换(PDF 等大文档提取, 秒级)移 worker 线程: 渲染帧
        // 不再同步等待(主线程冻结→帧率骤降/输入丢失), 完成后经 mainThreadPost
        // 回主线程 enterEditor。在飞期新请求只保留最新(与原同步版"最后按下者
        // 生效"语义一致), 完成回调置 busy=false 后由本帧循环捡起排队请求续跑。
        static std::atomic<bool> s_enterProjBusy{false};
        static std::string s_enterProjQueued;   // 仅主线程读写(渲染帧/完成回调)
        auto kick = [](std::string path) {
            s_enterProjBusy = true;
            std::thread([path = std::move(path)] {
                // v47 通用编辑提供者(#2938): 插件注册格式(PDF 等非原生格式)由
                // 插件转换产出可编辑 .fcc 工程(矢量曲线+图层); 原生格式返回
                // null 走原路径 — 宿主零插件格式知识。插件未就绪/不支持=直开。
                std::string p = path;
                if (char* proj = PluginHost::instance().makeEditProjectForPath(p.c_str())) {
                    p = proj;
                    free(proj);
                }
                fcc::mainThreadPost([p] {
                    editor::enterEditor(p);
                    s_enterProjBusy = false;
                });
            }).detach();
        };
        if (g_pendingEnterEditor) {
            g_pendingEnterEditor = false;
            std::string path = g_pendingEditorPath;
            g_pendingEditorPath.clear();
            imageOpsStopFcpAudio();   // 进编辑模式停止fcp音频(看图模式音频不带入编辑)
            if (s_enterProjBusy.load()) s_enterProjQueued = path;
            else kick(std::move(path));
        } else if (!s_enterProjQueued.empty() && !s_enterProjBusy.load()) {
            std::string q = std::move(s_enterProjQueued);
            s_enterProjQueued.clear();
            kick(std::move(q));
        }
        if (editor::isEditorActive()) {
            editor::renderEditorPanels();
        }
        // (#2880) GPU画笔光标帧钩子提升到renderFrame级无条件调用:
        // renderEditorPanels提前return(编辑器退出后整个if不进入/文档加载
        // 中/画布未就绪/layers空)时旧位置(面板内部)不跑, 残留active让
        // WM_SETCURSOR持续隐藏系统箭头 → 退出编辑模式后鼠标无光标无法
        // 操作。钩子内部自清残留状态并恢复箭头(转换帧显式SetCursor)。
        editor::editorUpdateBrushCursorFrame();
    }
}

// ── tick域: 音频会话音量自愈(#2154) ──
static void rfTickAudioHeal() {
    // 音频会话音量自愈(#2154): Windows音量混合器按应用**记忆**会话音量,
    // 被调低后 fcc 内部音量拉满实际输出仍偏小且用户难以自查(旧版仅一次性
    // toast 诊断 #2118, 不解决问题)。改为自动恢复100% — 输出音量完全由
    // fcc 自身音量控制(面板滑条/±键/静音)决定:
    //   * 首次采样<100% = Windows记忆值(上次运行被调低) → 立即恢复;
    //   * 运行中被外部调低(混合器实时拖动) → 值稳定5s后恢复(不打断拖动);
    //   * 值持续变化 = 拖动中, 顺延恢复时机。
    // 会话在首次实际出声后才存在: 无会话(-1)0.5s节流重试, 60s仍无会话放缓
    // 到5s(切歌/换设备后会话可再出现)。config.display.audio_session_heal
    // =false 关闭。不可用 media::hasAudio() 做前提: mpv aid 是 choice 属性,
    // FLAG 观察对 auto→1 不投递事件, 音乐模式恒 false(#2118 实测)。
    {
        static bool s_sesActive = false;    // 已见会话, 进入持续监控
        static double s_waitStart = -1.0;   // 媒体就绪后等待会话出现的起点
        static double s_nextTry = 0.0;      // 轮询节流
        static double s_devSince = -1.0;    // 会话音量低于100%起点(-1=未偏离)
        static float s_lastSv = -1.0f;      // 上次采样值(-1=尚无采样)
        const double kHealDelay = 5.0;      // 外部调整稳定后恢复延时(秒)
        if (media::available() && media::isReady() &&
            g_viewer.currentTime >= s_nextTry) {
            const double now = g_viewer.currentTime;
            if (s_waitStart < 0.0) s_waitStart = now;
            s_nextTry = now + (s_sesActive ? 2.0
                            : (now - s_waitStart > 60.0 ? 5.0 : 0.5));
            float sv = win32QueryAppSessionVolume();
            if (!g_config.audioSessionHeal) {
                s_devSince = -1.0;          // 自愈关闭: 仅重置状态不干预
            } else if (sv >= 0.0f) {
                if (!s_sesActive) {
                    s_sesActive = true;
                    LOGD("[音频] 会话音量监控启动: %.1f%%\n", sv * 100.0f);
                }
                if (sv < 0.995f) {
                    const bool firstSample = s_lastSv < 0.0f;
                    if (firstSample || std::abs(sv - s_lastSv) > 0.001f ||
                        s_devSince < 0.0)
                        s_devSince = now;
                    if (firstSample || now - s_devSince >= kHealDelay) {
                        int n = win32SetAppSessionVolume(1.0f);
                        if (n > 0) {
                            LOGD("[音频] 会话音量自愈: %.0f%%→100%%(%d个会话) "
                                 "[Windows音量混合器记忆值被调低, #2154]\n",
                                 sv * 100.0f, n);
                            s_devSince = -1.0;
                        }
                        // n==0: 设备切换等瞬态, 下轮重试
                    }
                } else {
                    s_devSince = -1.0;
                }
                s_lastSv = sv;
            }
        }
    }
}

// ── tick域: 音量/均衡器持久化(异步节流保存) ──
static void rfTickPersist() {
    // 音量持久化：运行时音量变化 → 异步保存到 fcc.json（避免每帧写文件）
    if (g_viewer.videoVolume != g_config.mediaVolume) {
        g_config.mediaVolume = g_viewer.videoVolume;
        static double s_lastVolSaveTime = 0;
        if (g_viewer.currentTime - s_lastVolSaveTime > 1.0) { // 最多每秒保存一次
            s_lastVolSaveTime = g_viewer.currentTime;
            settingsSave();
        }
    }
    // 均衡器持久化：运行时 balance/gains 变化 → 异步保存到 fcc.json
    {
        static float s_lastSavedBalance = 0.0f;
        static float s_lastSavedGains[EQ_BAND_COUNT] = {0,0,0,0,0,0,0,0,0,0};
        static double s_lastEqSaveTime = 0;
        bool eqDirty = false;
        if (g_config.audioBalance != s_lastSavedBalance) eqDirty = true;
        for (int i = 0; i < EQ_BAND_COUNT; i++) {
            if (g_config.eqGains[i] != s_lastSavedGains[i]) { eqDirty = true; break; }
        }
        if (eqDirty) {
            if (g_viewer.currentTime - s_lastEqSaveTime > 1.0) {
                s_lastEqSaveTime = g_viewer.currentTime;
                s_lastSavedBalance = g_config.audioBalance;
                memcpy(s_lastSavedGains, g_config.eqGains, sizeof(s_lastSavedGains));
                settingsSave();
            }
        } else {
            s_lastSavedBalance = g_config.audioBalance;
            memcpy(s_lastSavedGains, g_config.eqGains, sizeof(s_lastSavedGains));
        }
    }
}

// ── 帧结束: 字体弹出/快照/ImGui Render/lua回放 ──
static void rfImGuiRenderEnd(ImFont* uiFont) {
    g_rfStage = "rf.render";
    // 弹出全局UI字体
    if (uiFont)
        ImGui::PopFont();
    // 弹出字号PushFont
    ImGui::PopFont();

    g_rfStage = "rf.snapshot";
    uia::snapshotWindows();   // 通用UI自动化: 窗口树快照(ui.query数据源)
    psnap::advanceDemand();   // (#3070 F7) 单向宽度: 本帧登记的行需求转存给下一帧
    g_rfStage = "rf.igrender";
    ImGui::Render();
    {   // (#2748) lua跳帧整帧重放: skip帧把DrawData的CmdLists指向正常帧缓存的
        // 完整副本(下游RenderDrawData画上帧画面, 条不再整帧消失); 正常帧刷新缓存。
        extern std::atomic<int> g_luaReplayInjectFrames;   // plugin_host.cpp
        extern void fccLuaReplayApplyToDrawData(bool skipFrame);
        bool replayFrame = g_luaReplayInjectFrames.exchange(0) > 0;
        fccLuaReplayApplyToDrawData(replayFrame);
    }
    g_rfStage = "";
}

// ============================================================================
// 视频帧渲染（mpv → GL 纹理 via FBO）
// ============================================================================

// ── 音乐封面显示（封面完全由插件 display override 提供，
//    fcc.jpg 作为封面列表项由插件管理，切歌期间保持旧封面直到新封面一次性推送）──
#include "stb_image.h"
#include "math_const.h"   // refine4 P1-4: PI 常量单源


// 音乐模式：固定显示宽度，高度随封面宽高比变化
// 切换封面时宽度不变，只调整高度
// 同时补偿offsetY使图片底部（面板位置）不随高度变化而移动
static void applyMusicCoverSize(ViewerState& v, int texW, int texH) {
    if (texW <= 0 || texH <= 0) return;
    // 宽度目标 displayMode 感知（0=配置宽 1=全屏等比适配 2=原始像素1:1，
    // musicCoverTargetWidth 统一实现）。每次与当前baseW比对，偏差超阈值则纠正
    // （自愈）：a) 首次启动设置；b) 启动竞态——占位路径在插件封面列表就绪前label
    // 尚为空，误用musicCoverWidth，真实封面到达后此处自动纠正；
    // c) 运行中切换封面导致宽度源变化。
    // 三态切换(cycleDisplayMode)已按本目标落位 → 零偏差无操作，不再打架。
    // zoom只改scale不改baseW，故该自愈不会干扰用户缩放；设置滑条会同步更新
    // config+baseW，期望值一致不冲突。
    float wantW = musicCoverTargetWidth(texW, texH);
    if (wantW <= 0) return;
    if (!v.dimsLoaded || v.baseW < 1.0f || std::abs(v.baseW - wantW) > 0.5f) {
        v.baseW = wantW;
    }
    // 高度 = 宽度 / 宽高比（下方offsetY补偿使图片底部位置不随宽度/高度变化而跳动）
    float newBaseH = v.baseW * (float)texH / (float)texW;
    // 补偿offsetY：使图片底部位置不变（面板/歌词不随封面切换或占位→真实封面而跳动）
    // 图片底部 = screenH/2 + offsetY + baseH*scale/2
    // 保持底部不变：dOffsetY = -(newBaseH - oldBaseH)*scale/2
    if (v.baseH > 0 && std::abs(newBaseH - v.baseH) > 0.01f) {
        float dY = -(newBaseH - v.baseH) * v.scale * 0.5f;
        v.offsetY += dY;
        v.targetOffsetY = v.offsetY;
    }
    v.baseH = newBaseH;
    v.images.setDimensions(v.images.currentIndex(), texW, texH);
    v.currentTexW = texW; v.currentTexH = texH;
    v.currentNaturalW = texW; v.currentNaturalH = texH;
    v.imageDownsampled = false;
}


// File-level music cover state (resettable by plugin via invalidateMusicCoverTexture)
static bool s_musicHasCover = false;

// 视频显示纹理状态（供 releaseVideoDisplayTexture 释放）
static render::TexHandle s_videoTexFile = render::INVALID_TEX;
static int s_swWFile = 0, s_swHFile = 0;
static std::string s_videoTexSourceFile;

// 最近一次成功的视频 SW 帧（截帧 / 桌面背景用；不依赖未消费新帧）
static std::vector<uint8_t> s_lastVideoSwPixels;
static int s_lastVideoSwW = 0;
static int s_lastVideoSwH = 0;
static std::string s_lastVideoSwPath;

bool getLastVideoSWFrame(const uint8_t** outPixels, int* outW, int* outH) {
    // 路径必须与当前片源一致，避免切视频后仍返回邻居/上一文件帧
    if (s_lastVideoSwPath.empty() || s_lastVideoSwPath != g_viewer.currentSource)
        return false;
    if (s_lastVideoSwPixels.empty() || s_lastVideoSwW <= 0 || s_lastVideoSwH <= 0)
        return false;
    if (outPixels) *outPixels = s_lastVideoSwPixels.data();
    if (outW) *outW = s_lastVideoSwW;
    if (outH) *outH = s_lastVideoSwH;
    return true;
}

static void cacheLastVideoSWFrame(const uint8_t* px, int w, int h) {
    if (!px || w <= 0 || h <= 0) return;
    // 限频500ms — 此缓存仅供截帧/桌面壁纸/插件grab(非实时消费者),
    // 无需每帧刷新。4K 帧每次 33MB memcpy, 30fps 下白耗 ~1GB/s 内存带宽。
    static double s_lastCacheT = 0.0;
    double now = platformGetTime();
    if (now - s_lastCacheT < 0.5) return;
    s_lastCacheT = now;
    size_t n = (size_t)w * (size_t)h * 4;
    s_lastVideoSwPixels.resize(n);
    memcpy(s_lastVideoSwPixels.data(), px, n);
    s_lastVideoSwW = w;
    s_lastVideoSwH = h;
    s_lastVideoSwPath = g_viewer.currentSource;
}

void invalidateMusicCoverTexture() {
    s_musicHasCover = false;
}

// DX11 模式: 软件渲染 + 纹理上传
void renderVideoFrame() {
    auto& v = g_viewer;
    if (!media::available() || (!v.isVideo && !v.isAnimatedGif && !v.isMusic)) return;
    // 音乐画面唯一来源是插件 display override（MusicCover 封面列表 → 主体判定
    // 静态/动画形式）。mpv 把音频内嵌封面解码成一条单帧 albumart 视频轨，消费它
    // 会在 override 到位前把文件内嵌封面抢先上屏（先显示错误画面再切换）→ 不消费。
    if (v.isMusic) return;

    int vw = media::frameW();
    int vh = media::frameH();

    // (#2665) wid嵌入模式: mpv独立呈现到插件视频窗, 宿主取帧恒失败
    // (frameRendered=false) → 下方纹理驱动的尺寸更新不执行, baseW(视频
    // 显示矩形=插件wid窗跟随锚点)不更新。这里直接按插件上报的帧尺寸
    // 走同款尺寸逻辑; 纹理/尺寸语义与正常路径一致。
    if (media::widEmbed()) {
        if (vw > 0 && vh > 0 && (vw != v.currentNaturalW || vh != v.currentNaturalH)) {
            v.images.setDimensions(v.images.currentIndex(), vw, vh);
            if (!v.videoFullscreen) v.calcBaseSize(vw, vh);
            v.currentTexW = vw; v.currentTexH = vh;
            v.currentNaturalW = vw; v.currentNaturalH = vh;
            v.imageDownsampled = false;
            v.needsUpdate = true;
        }
        if (!v.dimsLoaded && vw > 0 && vh > 0) {
            v.dimsLoaded = true;
            if (!v.isMusic) v.showInfoBar();
        }
        return;
    }

    // 渲染分辨率：按需封顶以避免超分辨率SW渲染的巨大带宽浪费
    int renderW, renderH;
    {
        int origW = vw > 0 ? vw : v.currentNaturalW;
        int origH = vh > 0 ? vh : v.currentNaturalH;
        renderW = origW; renderH = origH;
        if (origW <= 0 || origH <= 0) {
            renderW = 1280; renderH = 720;  // 临时尺寸用于处理事件
        }
    }

    // SW渲染分辨率封顶：将渲染分辨率限制在屏幕显示所需的像素量。
    // 原理：SW渲染管线需要 YUV→RGBA转换(CPU) + GPU上传，每帧成本正比于像素数。
    //   2880×5120(5K) = 14.7M像素 → 每帧59MB RGBA，60fps下 = 3.5GB/s带宽
    //   封顶到屏幕分辨率(~1920×1080 = 2M像素)后 → 每帧~8MB，60fps下 = 0.5GB/s
    // 音乐封面不受此限（仅渲染一次，追求画质）。
    if (!v.isMusic) {
        // 封顶目标=「视频实际显示矩形」—
        // SW渲染管线成本正比于像素数(YUV→RGBA + 双memcpy + Map上传)。
        // 若按 screenW/H 封顶: 3840×2160 视频在非全屏窗口(如 1/2 面积)
        // 仍渲染全屏像素量, 多耗 ~50% CPU 带宽(4K 下每帧 33MB RGBA)。
        // 显示矩形 = baseW/baseH × scale(用户缩放), 全屏模式用 computeFullscreenSize。
        // 旋转90°时宽高互换(effNat); clamp 到屏幕尺寸(显示矩形不会超屏)。
        int maxW, maxH;
        if (v.videoFullscreen) {
            float fbw, fbh;
            v.computeFullscreenSize(fbw, fbh);
            maxW = (int)fbw; maxH = (int)fbh;
        } else {
            maxW = (int)(v.baseW * v.scale + 0.5f);
            maxH = (int)(v.baseH * v.scale + 0.5f);
            if (v.isRotated90() && !media::gpuPathActive()) std::swap(maxW, maxH);
            // GPU 路径不互换：纹理保持片源朝向，90° 由 MVP 在 GPU 上转；
            // 避免旋转时重建共享纹理（非 8 对齐尺寸 TexStorageMem 会失败）。
        }
        // 安全下限: baseW/H 或屏幕可能尚未初始化
        if (maxW < 320 || maxH < 240 || maxW > (int)v.screenW + 64 ||
            maxH > (int)v.screenH + 64) {
            maxW = (int)v.screenW;
            maxH = (int)v.screenH;
            if (maxW < 320) maxW = 1280;
            if (maxH < 240) maxH = 720;
        }
        // (#2654风主令) 不设SW路径分辨率硬上限: 旧1080p上限把4K屏全屏
        // 视频强制降到1080p=自动降低视频渲染分辨率, 明令禁止。SW渲染
        // 成本由显示矩形封顶(上方maxW/maxH)约束, 已不超显示所需像素量。

        // 滞后(±10%): 连续缩放/动画时显示矩形逐帧微变, 若每帧追新尺寸
        // 会每帧销毁重建流式纹理+mpv重渲染全帧。变化在带宽内保持旧封顶,
        // 超界才更新 — 缩放过程中纹理重建次数从每帧一次降到 ~7 次/2x zoom。
        static int s_capW = 0, s_capH = 0;
        if (s_capW > 0 && s_capH > 0 &&
            maxW * 10 >= s_capW * 9 && maxW * 10 <= s_capW * 11 &&
            maxH * 10 >= s_capH * 9 && maxH * 10 <= s_capH * 11) {
            maxW = s_capW; maxH = s_capH;
        } else {
            s_capW = maxW; s_capH = maxH;
        }

        if (renderW > maxW || renderH > maxH) {
            float scale = std::min((float)maxW / renderW, (float)maxH / renderH);
            renderW = std::max(2, (int)(renderW * scale));
            renderH = std::max(2, (int)(renderH * scale));
            // 偶数对齐（SW渲染器兼容性）
            renderW = (renderW + 1) & ~1;
            renderH = (renderH + 1) & ~1;
        }
    }

    // 软件渲染缓冲区(仅零拷贝路径不可用时回退使用)
    static std::vector<uint8_t> s_swPixels;
    // 视频纹理状态在文件级 s_videoTexFile/s_swWFile/s_swHFile/
    // s_videoTexSourceFile（releaseVideoDisplayTexture 需访问），函数内引用别名
    render::TexHandle& s_videoTex = s_videoTexFile;
    int& s_swW = s_swWFile;
    int& s_swH = s_swHFile;
    std::string& s_videoTexSource = s_videoTexSourceFile;

    // 音乐模式特殊处理：封面帧只渲染一次，之后不再覆盖
    static std::string s_musicCoverSource;
    static double s_musicLoadTime = 0;  // 记录音乐加载时间，用于宽限期
    if (v.isMusic) {
        // 切歌时重置封面状态
        if (s_musicCoverSource != v.currentSource) {
            s_musicHasCover = false;
            s_musicCoverSource = v.currentSource;
            s_musicLoadTime = v.currentTime;
        }
    } else {
        s_musicHasCover = false;
        s_musicCoverSource.clear();
    }

    // 片源变更：(#2635) 旧纹理续显 — 不销毁视频纹理、不清 textureId。
    // 新首帧未到达前 mediaReady 保持 true（dimsLoaded && textureId!=0），
    // 主循环正常渲染路径继续画上一视频画面：真无缝（用户始终看到「最后
    // 显示过的画面」，无快照铺底、无黑场、无来源不明帧）。新首帧到达后
    // 由下方 needNew/尺寸匹配路径流式更新或重建。
    if (s_videoTexSource != v.currentSource) {
        s_swW = 0; s_swH = 0;   // SW 渲染尺寸重新协商（新视频显示矩形/封顶）
        s_videoTexSource = v.currentSource;
        // 切到视频时，上一动画的独占纹理销毁（防泄漏/防旧动画帧残留）；
        // 视频纹理随后由 renderVideoFrame 自管（非 anim-owned）
        if (v.textureId && v.textureIsAnimOwned) {
            destroyAnimOwnedTexture((unsigned int)(intptr_t)v.textureId);
            v.textureIsAnimOwned = false;
            v.textureId = (ImTextureID)0;
        }
        // SW 缓存作废：截帧/桌面背景不再返回邻居帧
        s_lastVideoSwPixels.clear();
        s_lastVideoSwW = 0;
        s_lastVideoSwH = 0;
        s_lastVideoSwPath.clear();
    }

    // GPU：mutex 下 CopyResource 到稳定展示纹理（禁止直接采 interop 共享纹理）。
    bool frameRendered = false;
    bool gpuPresented = false;
    const uint8_t* slotPixels = nullptr;
    int slotW = renderW, slotH = renderH;
    if (media::gpuPathActive() && !v.isMusic) {
        void* gpuD3d = nullptr;
        int gw = renderW, gh = renderH;
        try {
            frameRendered = media::acquireGpuFrame(&gpuD3d, gw, gh) && gpuD3d;
        } catch (...) {
            frameRendered = false;
            gpuD3d = nullptr;
        }
        if (frameRendered) {
            renderW = gw;
            renderH = gh;
            if (!render::g_backend) { media::releaseGpuFrame(); return; }
            // 尺寸变化时"先建新纹理、拷贝成功后再换"——绝不在拷贝前销毁
            // 旧纹理: 拷贝一旦失败(尺寸过渡期 src<dst), v.textureId 将指向
            // 已销毁句柄 → 黑帧上屏。失败时 frameRendered=false, 本帧保持显示
            // 旧纹理(上一画面), 无缝等待下一帧。
            const bool needNew = (s_videoTex == render::INVALID_TEX ||
                                  s_swW != renderW || s_swH != renderH);
            render::TexHandle dstTex = s_videoTex;
            if (needNew && frameRendered) {
                dstTex = (render::TexHandle)dx11CreateColorTexture(renderW, renderH);
                if (dstTex == render::INVALID_TEX)
                    frameRendered = false;
            }
            bool copyOk = false;
            if (frameRendered)
                copyOk = dx11CopyFromRawTexture((uint32_t)dstTex, gpuD3d);
            media::releaseGpuFrame();
            if (frameRendered && copyOk) {
                if (needNew) {
                    dbgPrint("[视频] GPU展示纹理 %dx%d -> %dx%d\n", s_swW, s_swH, renderW, renderH);
                    if (s_videoTex != render::INVALID_TEX && s_videoTex != dstTex)
                        render::g_backend->destroyTexture(s_videoTex);
                    s_videoTex = dstTex;
                    s_swW = renderW;
                    s_swH = renderH;
                }
                gpuPresented = true;
            } else if (needNew && dstTex != render::INVALID_TEX && dstTex != s_videoTex) {
                render::g_backend->destroyTexture(dstTex); // 失败弃新, 旧纹理保留续显
            }
            frameRendered = gpuPresented;
        }
    } else
    if (!v.isMusic) {
        try {
            frameRendered = media::acquireNewSWFrame(&slotPixels, slotW, slotH);
        } catch (...) {
            frameRendered = false;
        }
    }
    if (frameRendered && slotPixels) {
        renderW = slotW; renderH = slotH;  // 以槽位实际尺寸为准(含 SW 自适应缩放)
        try {
            if (!render::g_backend) { media::releaseSWFrame(); return; }
            // 纹理尺寸匹配时用流式更新(DYNAMIC+Map DISCARD)，尺寸变化时重建
            if (s_videoTex == render::INVALID_TEX || s_swW != renderW || s_swH != renderH) {
                if (s_swW > 0 && s_swH > 0) {
                    static int s_texRebuilds = 0;
                    dbgPrint("[视频] 重建流式纹理 %dx%d→%dx%d (#%d)\n",
                             s_swW, s_swH, renderW, renderH, ++s_texRebuilds);
                }
                if (s_videoTex != render::INVALID_TEX)
                    render::g_backend->destroyTexture(s_videoTex);
                s_videoTex = render::g_backend->createStreamingTexture(renderW, renderH);
                render::g_backend->updateTextureData(s_videoTex, slotPixels, renderW, renderH);
                s_swW = renderW; s_swH = renderH;
            } else {
                render::g_backend->updateTextureData(s_videoTex, slotPixels, renderW, renderH);
            }
        } catch (...) {
            dbgPrint("[视频] 零拷贝纹理上传异常(已捕获)\n");
        }
        // 截帧缓存(限频)必须在 releaseSWFrame 之前 — release 后渲染线程即可复写槽位
        cacheLastVideoSWFrame(slotPixels, renderW, renderH);
        media::releaseSWFrame();
    } else if (!media::gpuPathActive()) {
        // 音乐封面 或 零拷贝暂无新帧/不可用 → 本地缓冲 + renderToSW
        // GPU 路径禁止走 SW：OpenGL render context 没有 SW 指针。
        size_t needSize = (size_t)renderW * renderH * 4;
        if (s_swPixels.size() < needSize) {
            try {
                s_swPixels.resize(needSize);
            } catch (const std::exception& e) {
                dbgPrint("[视频] SW缓冲区分配失败 %zux%u: %s\n", (size_t)renderW, (unsigned)renderH, e.what());
                return;
            }
        }
        try {
            frameRendered = media::renderToSW(s_swPixels.data(), renderW, renderH);
        } catch (const std::exception& e) {
            dbgPrint("[视频] renderToSW 异常(已捕获): %s\n", e.what());
        } catch (...) {
            dbgPrint("[视频] renderToSW 未知异常(已捕获)\n");
        }
        if (frameRendered)
            cacheLastVideoSWFrame(s_swPixels.data(), renderW, renderH);
    }

    if (v.isMusic && frameRendered) {
        s_musicHasCover = true;
    }

    // (#12283) 视频/动图消费到新帧并已写入显示纹理(GPU 路径含 copyOk,
    // SW 路径已上传) → 计入画面真实上屏帧率。音乐封面帧不计入。
    if (!v.isMusic && frameRendered)
        countVideoFrameShown();

    if (frameRendered) {
        // 仅音乐封面 / renderToSW 回退需要从 s_swPixels 上传。
        // GPU CopyResource 已写入 s_videoTex。零拷贝成功时 slotPixels 非空。
        if (!slotPixels && !gpuPresented) {
            if (!render::g_backend) return;
            // 纹理尺寸匹配时用流式更新(DYNAMIC+Map DISCARD)，尺寸变化时重建
            if (s_videoTex == render::INVALID_TEX || s_swW != renderW || s_swH != renderH) {
                if (s_videoTex != render::INVALID_TEX)
                    render::g_backend->destroyTexture(s_videoTex);
                // 视频使用流式纹理(DYNAMIC usage, Map/DISCARD更新)；
                // 音乐封面使用普通纹理(仅渲染一次，静态)
                if (v.isMusic) {
                    // mpv SW帧alpha通道无保证: 封面按真实alpha渲染(与看图模式一致,
                    // 透明PNG封面需透出窗口透明底), 故上传前归一化alpha=255,
                    // 避免mpv帧alpha未定义导致封面意外透明/消失
                    for (size_t i = 3; i < s_swPixels.size(); i += 4)
                        s_swPixels[i] = 255;
                    s_videoTex = render::g_backend->createTexture(s_swPixels.data(), renderW, renderH);
                } else {
                    s_videoTex = render::g_backend->createStreamingTexture(renderW, renderH);
                }
                // 首帧上传像素数据
                if (!v.isMusic)
                    render::g_backend->updateTextureData(s_videoTex, s_swPixels.data(), renderW, renderH);
                s_swW = renderW; s_swH = renderH;
            } else if (v.isMusic) {
                // mpv SW帧alpha归一化(见上), 同尺寸流式更新路径同样需要
                for (size_t i = 3; i < s_swPixels.size(); i += 4)
                    s_swPixels[i] = 255;
                render::g_backend->updateTextureData(s_videoTex, s_swPixels.data(), renderW, renderH);
            } else {
                render::g_backend->updateTextureData(s_videoTex, s_swPixels.data(), renderW, renderH);
            }
        }
        // 尺寸更新
        if (vw > 0 && vh > 0) {
            if (v.isMusic) {
                applyMusicCoverSize(v, vw, vh);
            } else if (vw != v.currentNaturalW || vh != v.currentNaturalH) {
                v.images.setDimensions(v.images.currentIndex(), vw, vh);
                if (!v.videoFullscreen)
                    v.calcBaseSize(vw, vh);
                v.currentTexW = vw; v.currentTexH = vh;
                v.currentNaturalW = vw; v.currentNaturalH = vh;
                v.imageDownsampled = false;
            }
        }
        v.textureId = (ImTextureID)(uintptr_t)s_videoTex;
        v.textureIsAnimOwned = false;  // 视频帧纹理归renderVideoFrame所有
        if (!v.isMusic) {
            static std::string s_loggedSource;
            if (s_loggedSource != v.currentSource) {
                s_loggedSource = v.currentSource;
                g_videoFirstFrameShown.store(true, std::memory_order_release);
                wake::notify();   // 序14: 首帧沿唤醒让路等待方(粒子init让路)
                dbgPrint("[视频] 首帧已上传: %dx%d gpu=%d zeroCopy=%d tex=%u src=%s\n",
                         renderW, renderH, (int)gpuPresented, (int)(slotPixels != nullptr),
                         (unsigned)s_videoTex, v.currentSource.c_str());
            }
        }
        if (!v.dimsLoaded) {
            v.dimsLoaded = true;
            if (!v.isMusic) v.showInfoBar();
        }
        v.needsUpdate = true;
    } else if (v.isMusic) {
        if (s_musicHasCover && s_videoTex != render::INVALID_TEX) {
            // mpv暂停无新帧，但已有封面纹理：保持使用
            v.textureId = (ImTextureID)(uintptr_t)s_videoTex;
            v.textureIsAnimOwned = false;
            v.needsUpdate = true;
        }
        // 注意: 不走 setMusicDefaultDisplay 兜底!
        // 封面显示完全由插件 display override → syncDisplayOverrideToViewer 提供。
        // 切歌期间保持旧封面（旧 override 纹理仍被持有），新封面一次性推送切换。
        // fcc.jpg 作为封面列表项由插件管理，无需主体另设兜底。
    }
}

// 释放视频显示纹理（DX11 实现）— 切离视频时由 showImage 调用
void releaseVideoDisplayTexture() {
    if (s_videoTexFile != render::INVALID_TEX && render::g_backend)
        render::g_backend->destroyTexture(s_videoTexFile);
    s_videoTexFile = render::INVALID_TEX;
    s_swWFile = 0; s_swHFile = 0;
    // 清 source 标记：切回视频时走"片源变更"路径重建流式纹理
    // （否则 s_videoTexSource==currentSource 会让 renderVideoFrame 复用
    //   已销毁/被动画覆盖的死纹理 → 无画面）
    s_videoTexSourceFile.clear();
    s_lastVideoSwPixels.clear();
    s_lastVideoSwW = 0;
    s_lastVideoSwH = 0;
    s_lastVideoSwPath.clear();
}
