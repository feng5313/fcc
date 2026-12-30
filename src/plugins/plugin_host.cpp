// ============================================================================
// fcc Plugin Host — Standard plugin loading + legacy compatibility
// ============================================================================
#include "crt_safe.h"
#include "plugin_host.h"
#include "input_core.h"  // (#3049) 统一事件系统: 键鼠状态查询单一真值
#include "../log.h"
#include "../panel_snap.h" // userResizingWindow: resize让位检测(#2651)
#include "../platform_time.h"
#include "../config.h"
#include "../viewer.h"
#include "../ui_theme.h"   // uiPx 面板自适应字号缩放
#include "../ui_slider.h"  // 统一滑条控件(#2679): 微调步进=10幂 + 数值归整到步进倍数
#include "../tex_limits.h"   // g_pixelBuffer / g_fboW / g_fboH (插件回读回调)
#include "../texture_cache.h"
#include "../softbody.h"
#include "../softbody_render.h"
#include "../curve.h"
#include "../video_control_panel.h"
#include "../media_api.h"
#include "../fcc_version.h"
#include "../keybind_system.h"
#include "../settings_ui.h"
#include "../i18n.h"
#include "../image_decoder.h"
#include "../photo_editor/editor.h"
#include "../image_save.h"
#include "../image_list.h"
#include "../image_ops.h"  // showImage() — needed by navigation callbacks
#include "../fbx_player.h" // renderFbxThumbnail — FBX 缩略图软渲染
#include "../font_registry.h"  // getUIFont() — for plugin font control
#include "../cpu_idle.h"
#include "../self_installer.h"  // 安装程序版插件目录钩子
#include "../str_convert.h"
#include "../thumb_gen_cli.h"  // recordPathIndexUtf8 路径索引
#include "../thumb_guard.h"   // (#15378) 加密fcc缩略图占位/加密层排除(落盘判定)
#include "../fx_cpu.h"         // (#13677) sidecar 未烘焙调色参数的 CPU 效果链
#include "../cache_paths.h"    // fccEnsureHiddenDir: .fcc_cache 目录隐藏
#include "../fpk.h"
#include "../input_events.h"   // cb_input_inject_key: glfw→vk反查+事件注入
#include "../main_dispatch.h"  // cb_input_inject_*: 主线程路由
#include "../particle/particle_ui.h"  // v35: markRpcCallerLuaWorker转发
#include "../file_association.h"  // v48: cb_register_system_association 走主体关联链
#ifdef _WIN32
#include "../platform_win32.h"  // v36: gpuInitLockAcquire/Release 锁桥
#include "../watchdog.h"       // v38: 看门狗心跳桥(cb_watchdog_register/beat)
#endif
#include "imgui.h"             // (#2748) lua窗口跳帧重放: DrawList缓存/前景层注入
#include "imgui_internal.h"    // (#2748) ImGuiContext.Windows/FindWindowByID/Active

#include "../dx11_context.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>  // SHChangeNotify (shell_refresh_thumbnail)
#include "../platform_win32.h"
#else
#include "../platform_win32.h"
#endif

#include <algorithm>
#include <cstring>
#include <cstdlib>
#include <cmath>
#include <cctype>
#include <string>
#include <unordered_map>
#include <filesystem>
#include <fstream>
#include <chrono>
#include <mutex>
#include <deque>
#include <map>
#include <set>
#include <condition_variable>

namespace fs = std::filesystem;

// fs::path → UTF-8 string：由 str_convert.h 提供
// (MSVC: .string() returns system codepage, not UTF-8)
#include "str_convert.h"
#include "wake_registry.h"   // 序14/16: 唤醒事件notify(异线程投递) + 注册表
using namespace fcc;

// ============================================================================
// Helper: check if extension is supported by a plugin (for image_list.cpp)
// ============================================================================
bool isPluginImageFormat(const std::string& ext) {
    return PluginHost::instance().isExtensionSupported(ext);
}

// ============================================================================
// Helper: find file format plugin decoder for an extension
// Returns const FccFileFormatPluginFuncs* or nullptr
// ============================================================================
const void* findPluginDecoder(const std::string& ext) {
    auto* ff = PluginHost::instance().findFileFormatPlugin(ext.c_str());
    return ff ? (const void*)ff : nullptr;
}

// ============================================================================
// Static buffer for config string returns
// ============================================================================
static thread_local std::string s_configStrBuf;

// ============================================================================
// Helper: GetProcAddress
// ============================================================================
#ifdef _WIN32
#define RESOLVE_FN(dll, type, name) (type)GetProcAddress((HMODULE)dll, name)
#else
#define RESOLVE_FN(dll, type, name) nullptr
#endif

// ============================================================================
// Host API callback implementations
// ============================================================================

static const char* cb_config_get_string(const char* key) {
    s_configStrBuf = "";
    return s_configStrBuf.c_str();
}
static float cb_config_get_float(const char* key) {
    if (strcmp(key, "sbGravity") == 0) return g_config.sbGravity;
    if (strcmp(key, "sbScale") == 0) return g_config.sbScale;
    if (strcmp(key, "sbMass") == 0) return g_config.sbMass;
    if (strcmp(key, "sbDamping") == 0) return g_config.sbDamping;
    if (strcmp(key, "sbStiffness") == 0) return g_config.sbStiffness;
    if (strcmp(key, "sbSpringK") == 0) return g_config.sbSpringK;
    if (strcmp(key, "sbPokeStrength") == 0) return g_config.sbPokeStrength;
    if (strcmp(key, "sbInitialImpulse") == 0) return g_config.sbInitialImpulse;
    if (strcmp(key, "sbDragInfluence") == 0) return g_config.sbDragInfluence;
    if (strcmp(key, "sbMaxStretch") == 0) return g_config.sbMaxStretch;
    if (strcmp(key, "fitMargin") == 0) return g_config.fitMargin;
    if (strcmp(key, "minScale") == 0) return g_config.minScale;
    if (strcmp(key, "zoomSpeedFactor") == 0) return g_config.zoomSpeedFactor;
    if (strcmp(key, "wheelZoomFactor") == 0) return g_config.wheelZoomFactor;
    if (strcmp(key, "keyboardZoomFactor") == 0) return g_config.keyboardZoomFactor;
    if (strcmp(key, "ctrlZoomSpeed") == 0) return g_config.ctrlZoomSpeed;
    if (strcmp(key, "shadowBlur") == 0) return g_config.shadowBlur;
    if (strcmp(key, "shadowOpacity") == 0) return g_config.shadowOpacity;
    if (strcmp(key, "shadowSpread") == 0) return g_config.shadowSpread;
    if (strcmp(key, "zoomAnimDuration") == 0) return g_config.zoomAnimDuration;
    if (strcmp(key, "dragThreshold") == 0) return g_config.dragThreshold;
    if (strcmp(key, "keyHoldDelay") == 0) return g_config.longPressHoldSec; // (#16994) 旧键名兼容
    if (strcmp(key, "keyRepeatRate") == 0) return g_config.keyRepeatRate;
    if (strcmp(key, "longPressHoldSec") == 0) return g_config.longPressHoldSec;
    if (strcmp(key, "rmbHoldDuration") == 0) return g_config.longPressHoldSec; // (#16994) 旧键名兼容
    if (strcmp(key, "sbDomeHeight") == 0) return g_config.sbDomeHeight;
    if (strcmp(key, "sbNestingMassMult") == 0) return g_config.sbNestingMassMult;
    if (strcmp(key, "sbRmbImpulse") == 0) return g_config.sbRmbImpulse;
    if (strcmp(key, "sbRmbImpulseRadius") == 0) return g_config.sbRmbImpulseRadius;
    if (strcmp(key, "sbRmbDragBreak") == 0) return g_config.sbRmbDragBreak;
    if (strcmp(key, "sbRmbDragRadius") == 0) return g_config.sbRmbDragRadius;
    if (strcmp(key, "sbRmbDragStrength") == 0) return g_config.sbRmbDragStrength;
    if (strcmp(key, "windIntervalMin") == 0) return g_config.windIntervalMin;
    if (strcmp(key, "windIntervalMax") == 0) return g_config.windIntervalMax;
    if (strcmp(key, "windForceMin") == 0) return g_config.windForceMin;
    if (strcmp(key, "windForceMax") == 0) return g_config.windForceMax;
    if (strcmp(key, "windDuration") == 0) return g_config.windDuration;
    if (strcmp(key, "windDirection") == 0) return g_config.windDirection;
    if (strcmp(key, "windConstant") == 0) return g_config.windConstant;
    if (strcmp(key, "windStrength") == 0) return g_config.windStrength;
    if (strcmp(key, "windTurbulence") == 0) return g_config.windTurbulence;
    // Cloth params
    if (strcmp(key, "sbClothMass") == 0) return g_config.sbClothMass;
    if (strcmp(key, "sbClothDamping") == 0) return g_config.sbClothDamping;
    if (strcmp(key, "sbClothSpringK") == 0) return g_config.sbClothSpringK;
    if (strcmp(key, "sbClothStiffness") == 0) return g_config.sbClothStiffness;
    if (strcmp(key, "sbClothDragInfluence") == 0) return g_config.sbClothDragInfluence;
    if (strcmp(key, "sbClothInitialImpulse") == 0) return g_config.sbClothInitialImpulse;
    if (strcmp(key, "sbClothRmbDragBreak") == 0) return g_config.sbClothRmbDragBreak;
    if (strcmp(key, "sbClothRmbDragRadius") == 0) return g_config.sbClothRmbDragRadius;
    if (strcmp(key, "sbClothRmbDragStrength") == 0) return g_config.sbClothRmbDragStrength;
    if (strcmp(key, "sbClothRmbImpulse") == 0) return g_config.sbClothRmbImpulse;
    if (strcmp(key, "sbClothRmbImpulseRadius") == 0) return g_config.sbClothRmbImpulseRadius;
    if (strcmp(key, "sbClothMaxStretch") == 0) return g_config.sbClothMaxStretch;
    // AirWave
    if (strcmp(key, "airwaveVolume") == 0) return g_config.airwaveVolume;
    if (strcmp(key, "airwaveBaseForce") == 0) return g_config.airwaveBaseForce;
    if (strcmp(key, "airwaveDuration") == 0) return g_config.airwaveDuration;
    if (strcmp(key, "airwaveWavelength") == 0) return g_config.airwaveWavelength;
    if (strcmp(key, "airwaveFrequency") == 0) return g_config.airwaveFrequency;
    if (strcmp(key, "airwaveBeatMult") == 0) return g_config.airwaveBeatMult;
    if (strcmp(key, "airwaveBassMult") == 0) return g_config.airwaveBassMult;
    if (strcmp(key, "airwaveIdleMult") == 0) return g_config.airwaveIdleMult;
    if (strcmp(key, "airwaveDirection") == 0) return g_config.airwaveDirection;
    if (strcmp(key, "airwaveAeroDirection") == 0) return g_config.airwaveAeroDirection;
    if (strcmp(key, "airwaveClothBoost") == 0) return g_config.airwaveClothBoost;
    if (strcmp(key, "forceFactor") == 0) return g_config.forceFactor;
    return 0.0f;
}
static int cb_config_get_int(const char* key) {
    if (strcmp(key, "preloadCount") == 0) return g_config.preloadCount;
    if (strcmp(key, "clickThresholdMs") == 0) return g_config.clickThresholdMs;
    if (strcmp(key, "infoBarDurationMs") == 0) return g_config.infoBarDurationMs;
    if (strcmp(key, "jpegQuality") == 0) return g_config.jpegQuality;
    if (strcmp(key, "videoPanelHeight") == 0) return dpii(g_config.videoPanelHeight);
    if (strcmp(key, "bezierControlPoints") == 0) return g_config.bezierControlPoints;
    if (strcmp(key, "physicsFps") == 0) return g_config.physicsFps;
    if (strcmp(key, "sbMeshDivisions") == 0) return g_config.sbMeshDivisions;
    if (strcmp(key, "meshDivisions") == 0) return g_config.meshDivisions;
    if (strcmp(key, "sbIterations") == 0) return g_config.sbIterations;
    if (strcmp(key, "sbCollisionIterations") == 0) return g_config.sbCollisionIterations;
    if (strcmp(key, "sbClothMeshDivisions") == 0) return g_config.sbClothMeshDivisions;
    if (strcmp(key, "music_cover_width") == 0) return g_config.musicCoverWidth;
    return 0;
}
// 编辑器状态查询（供插件 API 使用）
bool isEditorActive_forPlugin() { return editor::isEditorActive(); }

static bool cb_config_get_bool(const char* key) {
    // 扩展包开关约定键: "extension_enabled:<pkg>" — lua插件加载扩展包时
    // 查询(settings 扩展页勾选框 ↔ g_config.extensionSwitches 持久化)
    if (strncmp(key, "extension_enabled:", 18) == 0) {
        auto it = g_config.extensionSwitches.find(key + 18);
        return it == g_config.extensionSwitches.end() ? true : it->second;
    }
    // shadowEnabled 走 imageShadowEnabled() — 本图"设置"覆盖优先
    if (strcmp(key, "shadowEnabled") == 0) return imageShadowEnabled();
    if (strcmp(key, "alwaysOnTop") == 0) return g_config.alwaysOnTop;
    if (strcmp(key, "vsync") == 0) return g_config.vsync;
    if (strcmp(key, "sbEnabled") == 0) return g_config.sbEnabled;
    if (strcmp(key, "clothEnabled") == 0) return g_config.clothEnabled;
    if (strcmp(key, "windEnabled") == 0) return g_config.windEnabled;
    if (strcmp(key, "mpvPluginEnabled") == 0) return g_config.mpvPluginEnabled;
    if (strcmp(key, "luaEmbeddedScript") == 0) return g_config.luaEmbeddedScript;   // (#15387) 内嵌startup.lua开关
    if (strcmp(key, "musicCoverForceNone") == 0) return g_config.musicCoverForceNone;
    if (strcmp(key, "airwaveEnabled") == 0) return g_config.airwaveEnabled;
    if (strcmp(key, "airwavePanelOpen") == 0) return g_config.airwavePanelOpen;
    if (strcmp(key, "airwaveSoundField") == 0) return g_config.airwaveSoundField;
    if (strcmp(key, "allowAnyFileIO") == 0) return g_config.allowAnyFileIO;  // v54: 文件IO白名单开关
    if (strcmp(key, "__editor_active") == 0) {
        extern bool isEditorActive_forPlugin();
        return isEditorActive_forPlugin();
    }
    return false;
}
// 延迟保存标志: 声浪面板slider拖动时不立即写盘, 停止拖拽5ms后才保存
// 避免每帧双磁盘写入(settingsSave + saveToJson)导致UI卡死
static bool s_airwaveDirty = false;
static double s_airwaveDirtyTime = 0.0;

static void cb_config_set_float(const char* key, float val) {
    bool changed = false;
    // 声浪面板参数: 按图片持久化到 .fcc.json (除airwaveClothBoost/airwaveBaseForce外)
    // airwaveClothBoost 和 airwaveBaseForce 保持全局设置
    bool isAirwavePanel = (strcmp(key, "airwaveVolume") == 0 ||
                           strcmp(key, "airwaveDuration") == 0 ||
                           strcmp(key, "airwaveWavelength") == 0 ||
                           strcmp(key, "airwaveFrequency") == 0 ||
                           strcmp(key, "airwaveBeatMult") == 0 ||
                           strcmp(key, "airwaveBassMult") == 0 ||
                           strcmp(key, "airwaveIdleMult") == 0 ||
                           strcmp(key, "airwaveDirection") == 0 ||
                           strcmp(key, "airwaveAeroDirection") == 0);

    if (strcmp(key, "airwaveVolume") == 0) { g_config.airwaveVolume = val; changed = true; }
    else if (strcmp(key, "airwaveBaseForce") == 0) { g_config.airwaveBaseForce = val; changed = true; }
    else if (strcmp(key, "airwaveDuration") == 0) { g_config.airwaveDuration = val; changed = true; }
    else if (strcmp(key, "airwaveWavelength") == 0) { g_config.airwaveWavelength = val; changed = true; }
    else if (strcmp(key, "airwaveFrequency") == 0) { g_config.airwaveFrequency = val; changed = true; }
    else if (strcmp(key, "airwaveBeatMult") == 0) { g_config.airwaveBeatMult = val; changed = true; }
    else if (strcmp(key, "airwaveBassMult") == 0) { g_config.airwaveBassMult = val; changed = true; }
    else if (strcmp(key, "airwaveIdleMult") == 0) { g_config.airwaveIdleMult = val; changed = true; }
    else if (strcmp(key, "airwaveDirection") == 0) { g_config.airwaveDirection = val; changed = true; }
    else if (strcmp(key, "airwaveAeroDirection") == 0) { g_config.airwaveAeroDirection = val; changed = true; }
    else if (strcmp(key, "airwaveClothBoost") == 0) { g_config.airwaveClothBoost = val; changed = true; }

    if (changed) {
        if (isAirwavePanel && !g_overlay.currentImage.empty()) {
            auto &pp = g_overlay.imagePhysics[g_overlay.currentImage];
            // 仅在首次设置(既无物理覆盖也无声浪覆盖)时初始化默认值
            // 关键修复: 原条件 !pp.active 每次slider拖动都满足 → getGlobalPhysicsDefaults()
            // 重置所有声浪参数 → 用户调一个slider其余全恢复默认
            if (!pp.active && !pp.airwaveActive && !pp.settingsActive) {
                extern const PhysicsParams &getGlobalPhysicsDefaults();
                pp = getGlobalPhysicsDefaults();
                pp.active = false;
            }
            pp.airwaveActive = true;
            // 只更新当前拖拽的参数, 不影响其他已设置的参数
            if (strcmp(key, "airwaveVolume") == 0)          pp.airwaveVolume = val;
            else if (strcmp(key, "airwaveDuration") == 0)    pp.airwaveDuration = val;
            else if (strcmp(key, "airwaveWavelength") == 0)  pp.airwaveWavelength = val;
            else if (strcmp(key, "airwaveFrequency") == 0)   pp.airwaveFrequency = val;
            else if (strcmp(key, "airwaveBeatMult") == 0)    pp.airwaveBeatMult = val;
            else if (strcmp(key, "airwaveBassMult") == 0)    pp.airwaveBassMult = val;
            else if (strcmp(key, "airwaveIdleMult") == 0)    pp.airwaveIdleMult = val;
            else if (strcmp(key, "airwaveDirection") == 0)   pp.airwaveDirection = val;
            else if (strcmp(key, "airwaveAeroDirection") == 0) pp.airwaveAeroDirection = val;
        }
        // 标记需要延迟保存 (不立即写盘, 由 PluginHost::update 在5ms静默后统一保存)
        s_airwaveDirty = true;
        s_airwaveDirtyTime = 0.0; // 下次update时设置时间戳
    }
}
static void cb_config_set_int(const char* key, int val) {
}

static void cb_config_set_bool(const char* key, bool val) {
    bool changed = false;
    bool persist = true;
    if (strcmp(key, "musicCoverForceNone") == 0) {
        g_config.musicCoverForceNone = val; changed = true;
    } else if (strcmp(key, "airwaveEnabled") == 0) {
        setRuntimeAirwaveEnabled(val); // 含本图swActive覆盖路由(#10838)
        changed = true;
    } else if (strcmp(key, "airwavePanelOpen") == 0) {
        g_config.airwavePanelOpen = val; changed = true; persist = false;
    } else if (strcmp(key, "airwaveSoundField") == 0) {
        setRuntimeSoundFieldEnabled(val); // 含本图覆盖路由(#10838, 修复声浪面板声场切图回滚)
        changed = true;
    } else if (strcmp(key, "__plugin_fullscreen_ui") == 0) {
        g_viewer.pluginFullscreenUI = val; persist = false;
    } else if (strcmp(key, "luaEmbeddedScript") == 0) {   // (#15387) lua侧可关内嵌脚本自动执行
        g_config.luaEmbeddedScript = val; changed = true;
    }
    if (changed && persist) settingsSave();  // 同步到fcc.json
}
static void cb_config_set_float_runtime(const char* key, float val) {
    // Only update in-memory g_config, no persistence at all
    if (strcmp(key, "airwaveVolume") == 0) g_config.airwaveVolume = val;
    else if (strcmp(key, "airwaveBaseForce") == 0) g_config.airwaveBaseForce = val;
    else if (strcmp(key, "airwaveDuration") == 0) g_config.airwaveDuration = val;
    else if (strcmp(key, "airwaveWavelength") == 0) g_config.airwaveWavelength = val;
    else if (strcmp(key, "airwaveFrequency") == 0) g_config.airwaveFrequency = val;
    else if (strcmp(key, "airwaveBeatMult") == 0) g_config.airwaveBeatMult = val;
    else if (strcmp(key, "airwaveBassMult") == 0) g_config.airwaveBassMult = val;
    else if (strcmp(key, "airwaveIdleMult") == 0) g_config.airwaveIdleMult = val;
    else if (strcmp(key, "airwaveDirection") == 0) g_config.airwaveDirection = val;
    else if (strcmp(key, "airwaveAeroDirection") == 0) g_config.airwaveAeroDirection = val;
    else if (strcmp(key, "airwaveClothBoost") == 0) g_config.airwaveClothBoost = val;
}

// Viewer callbacks
// (refine4 P0-2) 线程约定: set_* 类回调任意线程可调 — 写路径经
// fcc::mainThreadPost 编组到主线程落地(lua worker 调 viewer_set_scale 等
// 不再与主线程渲染并发裸写 g_viewer 非原子字段); get_* 类无法异步返回值,
// 保持即时读 — **仅主线程调用**(约定与悬垂风险见 fcc_plugin_api.h
// viewer 段注释块)。
static float cb_viewer_get_scale() { return g_viewer.scale; }
static void  cb_viewer_set_scale(float s) {
    fcc::mainThreadPost([s] { g_viewer.targetScale = s; g_viewer.zoomAnimating = true; });
}
static void  cb_viewer_set_scale_direct(float s) {
    fcc::mainThreadPost([s] { g_viewer.scale = s; g_viewer.targetScale = s; g_viewer.zoomAnimating = false; });
}
static float cb_viewer_get_offset_x() { return g_viewer.offsetX; }
static float cb_viewer_get_offset_y() { return g_viewer.offsetY; }
static void  cb_viewer_set_offset(float x, float y) {
    fcc::mainThreadPost([x, y] {
        g_viewer.offsetX = x; g_viewer.offsetY = y;
        g_viewer.targetOffsetX = x; g_viewer.targetOffsetY = y;
        g_viewer.offsetAnimating = false;
        g_viewer.needsUpdate = true;
    });
}
// v50 (#2946 拖拽闪烁取证): 拖拽手势态程序化注入 — 渲染/region/呈现队列
// 走真实 isDragging 路径(物理 GetAsyncKeyState 无法被自动化合成)
// v51 (#2946二轮): 激活时同步刷新 mouseDownTime — 主循环看门狗对
// "物理左键未按下+mouseDownTime>0.5s"的 isDragging 每帧复位(真实拖拽
// WM_LBUTTONDOWN 会持续刷新按下时刻), 合成注入不刷新会被 0.5s 内秒杀
// → 上轮所有合成测试 drag 恒 false, isDragging=true 路径从未被覆盖
// (RgnDiag drag=0 铁证)。刷新后连续注入(<0.5s 间隔)期间手势态稳定。
static void  cb_viewer_set_dragging(bool active) {
    fcc::mainThreadPost([active] {
        g_viewer.isDragging = active;
        if (active) g_viewer.mouseDownTime = platformGetTime();
        g_viewer.needsUpdate = true;
    });
}
// v52 (#2946二轮): 合成拖拽光标注入 — 渲染段拖拽即时重算(#2703风主令块)
// 读物理 GetCursorPos, 合成 offset 每帧被锚定回静止光标(42帧截图零差异
// 铁证)。本钩子激活注入位置: 渲染段改读注入坐标, offset=dragOffX+(注入
// 光标-dragStartX), 与真实拖拽同公式同数据源。开启沿(非激活→激活且
// isDragging)同步初始化 dragStart/dragOff(等效真实按下沿), 注入位置
// 序列即光标轨迹。用法: set_dragging(true) → inject(x,y,true) 开启 →
// 高频 inject(x,y,true) 更新(每<0.5s 配合 set_dragging(true) 防看门狗)
// → 结束 set_dragging(false) + inject(0,0,false)。
static void cb_viewer_inject_cursor(float x, float y, bool active) {
    extern void fccSetDragCursorInject(bool, float, float);
    // (refine4 P0-2) 整体编组主线程: s_wasActive 沿状态与 g_viewer 写同线程
    fcc::mainThreadPost([x, y, active] {
        static bool s_wasActive = false;   // 仅主线程语义(取证通道)
        const bool opening = active && !s_wasActive;
        if (opening && g_viewer.isDragging) {
            // 开启沿: 等效 WM_LBUTTONDOWN 的按下时刻状态初始化
            g_viewer.dragStartX = x;
            g_viewer.dragStartY = y;
            g_viewer.dragOffX = g_viewer.offsetX;
            g_viewer.dragOffY = g_viewer.offsetY;
            g_viewer.hasDragged = false;
        }
        s_wasActive = active;
        fccSetDragCursorInject(active, x, y);
        g_viewer.needsUpdate = true;
    });
}
// v53 (#2946二轮取证): RPC合成拖拽三段沿 — 排队由主线程 processWin32Input
// 消费并执行与真实键鼠**同一实现**(fccDragBeginAt/fccDragMoveTo), 覆盖输入侧
// (含首次拖动 breakDisplayMode)与渲染段重算(注入光标)。任意线程可调。
static void cb_viewer_drag_press(double x, double y) {
    extern void fccRequestSynthDrag(int phase, double x, double y);
    fccRequestSynthDrag(1, x, y);
}
static void cb_viewer_drag_move(double x, double y) {
    extern void fccRequestSynthDrag(int phase, double x, double y);
    fccRequestSynthDrag(2, x, y);
}
static void cb_viewer_drag_release(void) {
    extern void fccRequestSynthDrag(int phase, double x, double y);
    fccRequestSynthDrag(3, 0.0, 0.0);
}
static int   cb_viewer_get_rotation() { return g_viewer.rotation; }
static void  cb_viewer_set_rotation(int r) {
    fcc::mainThreadPost([r] { g_viewer.rotation = r; g_viewer.needsUpdate = true; });
}
static void  cb_viewer_get_screen_size(int* w, int* h) { *w = (int)g_viewer.screenW; *h = (int)g_viewer.screenH; }
static void  cb_viewer_get_image_size(int* w, int* h) { *w = g_viewer.currentNaturalW; *h = g_viewer.currentNaturalH; }
static const char* cb_viewer_get_current_source() { return g_viewer.currentSource.c_str(); }
static void  cb_viewer_navigate(int delta) {
    if (delta == 0) return;
    // (refine4 P0-2) showImage 换图链(含 UI/解码副作用)必须主线程执行
    fcc::mainThreadPost([delta] {
        int n = (int)g_viewer.images.size();
        if (n == 0) return;
        int newIdx = g_viewer.images.currentIndex() + delta;
        while (newIdx < 0) newIdx += n;
        while (newIdx >= n) newIdx -= n;
        showImage(newIdx);
    });
}
// Music display size control
static void  cb_viewer_get_base_size(float* w, float* h) { *w = g_viewer.baseW; *h = g_viewer.baseH; }
static void  cb_viewer_set_base_size(float w, float h) {
    fcc::mainThreadPost([w, h] { g_viewer.baseW = w; g_viewer.baseH = h; g_viewer.needsUpdate = true; });
}
static bool  cb_viewer_get_music_fullscreen() { return g_viewer.musicFullscreen; }
static void  cb_viewer_set_music_fullscreen(bool fs) {
    fcc::mainThreadPost([fs] { g_viewer.musicFullscreen = fs; g_viewer.needsUpdate = true; });
}
static bool  cb_viewer_get_is_music() { return g_viewer.isMusic; }

// Texture callbacks
static const uint8_t* cb_get_texture_pixels(int* w, int* h) {
    if (w) *w = g_fboW;
    if (h) *h = g_fboH;
    return ensurePixelBuffer();   // (#3322) 懒分配: 无消费者时零常驻
}
// DX11 texture creation — forward declarations
extern "C" uint32_t dx11CreateTexture(const uint8_t* rgba, int w, int h);
extern "C" void dx11DestroyTexture(uint32_t handle);
extern "C" void* dx11GetTextureSRV(uint32_t handle);

// (refine3#5) dx11 纹理表(g_dx11Textures/g_nextTexId)仅主线程安全: Lua worker
// 等插件线程直接 create/destroy = 与主线程渲染并发写/迭代/重分配竞争。
// 非主线程调用经 mainThreadSync 编组到主线程(取消式超时安全, 见
// main_dispatch.h; Lua worker 持 g_luaRenderMutex 时主线程 render 回调
// try_lock 跳帧继续 pump, 双向无死锁)。主线程直通零开销; 超时(主循环未
// 泵达)返回0=既有失败语义, 调用方可重试。
static unsigned int texCreateOnMainThread(const uint8_t* rgba, int w, int h) {
    if (fcc::onMainThread()) return dx11CreateTexture(rgba, w, h);
    return fcc::mainThreadSync<unsigned int>(
        [rgba, w, h] { return dx11CreateTexture(rgba, w, h); }, 0, 2000);
}
static void texDestroyOnMainThread(unsigned int handle) {
    if (fcc::onMainThread()) { dx11DestroyTexture(handle); return; }
    fcc::mainThreadSync<bool>([handle] { dx11DestroyTexture(handle); return true; },
                              false, 2000);
}

static unsigned int cb_upload_texture(const uint8_t* rgba, int w, int h) {
    return texCreateOnMainThread(rgba, w, h);
}
static void cb_free_texture(unsigned int id) {
    texDestroyOnMainThread(id);
}

// Render hooks
static unsigned int cb_get_render_fbo() { return 0; }
static void cb_get_fbo_size(int* w, int* h) { *w = g_fboW; *h = g_fboH; }

// Video control
static void cb_video_play(const char* path) {}
static void cb_video_pause() {
    media::setPaused(true);
}
static void cb_video_resume() {
    media::setPaused(false);
}
static void cb_video_seek(double s) {
    media::seek(s);
}
static double cb_video_position() {
    return media::position();
}
static double cb_video_duration() {
    return media::duration();
}
static void cb_video_set_volume(int vol) {
    g_viewer.videoVolume = vol;
    media::setVolume(vol);
}

// Soft body
static void cb_softbody_poke(float x, float y, float strength) {}
static void cb_softbody_reset() {}
static void cb_softbody_set_enabled(bool enabled) {
    g_config.sbEnabled = enabled;
}

// UI hooks
static void cb_ui_register_menu(const char* label, void(*callback)(void*), void* userdata) {
    auto& items = PluginHost::instance().menuItems();
    // ImGui.MenuItem uses the visible label as its ID hash. Two items sharing
    // the same label cause an ID collision assertion. Dedup by label: refresh
    // the callback if the label already exists, otherwise append.
    for (auto& mi : items) {
        if (mi.label == label) {
            mi.callback = [callback, userdata]() { callback(userdata); };
            return;
        }
    }
    PluginHost::MenuItem item;
    item.label = label;
    item.callback = [callback, userdata]() { callback(userdata); };
    items.push_back(item);
}
static void cb_ui_set_menu_after(const char* label, const char* afterLabel) {
    if (!label) return;
    auto& items = PluginHost::instance().menuItems();
    for (auto& mi : items) {
        if (mi.label == label) {
            mi.afterLabel = afterLabel ? afterLabel : "";
            return;
        }
    }
}
static void cb_ui_set_menu_visible(const char* label, bool(*callback)(void*), void* userdata) {
    if (!label) return;
    auto& items = PluginHost::instance().menuItems();
    for (auto& mi : items) {
        if (mi.label == label) {
            if (callback)
                mi.visible = [callback, userdata]() -> bool { return callback(userdata); };
            else
                mi.visible = {};
            return;
        }
    }
}
static void cb_ui_show_toast(const char* text) {
    g_viewer.showToast(text);
}
static void cb_ui_register_draw(void(*callback)(void*), void* userdata) {
    PluginHost::instance().registerUIDraw(callback, userdata);
}
// v33: 绘制回调内报告活跃度(仅渲染线程broadcastUIDraw期间或插件初始化时调用)
static void cb_ui_draw_set_active(bool active) {
    PluginHost::instance().setDrawActive(active);
}

// v34: 扩展RPC域桥 — 插件注册; fccRpcDispatch未知域消费
static std::atomic<PluginHost::ExtRpcBridgeFn> s_extRpcBridge{nullptr};
void PluginHost::setExtRpcBridge(ExtRpcBridgeFn fn) {
    s_extRpcBridge.store(fn, std::memory_order_release);
}
PluginHost::ExtRpcBridgeFn PluginHost::extRpcBridge() {
    return s_extRpcBridge.load(std::memory_order_acquire);
}
static void cb_rpc_register_ext_bridge(PluginHost::ExtRpcBridgeFn bridge) {
    PluginHost::setExtRpcBridge(bridge);
}

// v37: 多插件RPC域注册表 — plugin.list/rpc_domains/call 数据源;
// 分发优先级: v37域名匹配 → v34单桥 → unknown domain
static std::mutex s_extRpcRegsMutex;
static std::vector<PluginHost::ExtRpcDomainReg> s_extRpcRegs;
void PluginHost::registerExtRpcDomains(const char* pluginName,
                                       const char* domainsCsv,
                                       ExtRpcBridgeFn bridge) {
    if (!pluginName || !pluginName[0]) return;
    std::lock_guard<std::mutex> lk(s_extRpcRegsMutex);
    auto it = std::find_if(s_extRpcRegs.begin(), s_extRpcRegs.end(),
        [&](const ExtRpcDomainReg& r) { return r.pluginName == pluginName; });
    if (!bridge) {   // 注销
        if (it != s_extRpcRegs.end()) s_extRpcRegs.erase(it);
        return;
    }
    ExtRpcDomainReg reg;
    reg.pluginName = pluginName;
    reg.domainsCsv = domainsCsv ? domainsCsv : "";
    reg.bridge = bridge;
    if (it != s_extRpcRegs.end()) *it = std::move(reg);   // 按名刷新
    else s_extRpcRegs.push_back(std::move(reg));
}
std::vector<PluginHost::ExtRpcDomainReg> PluginHost::extRpcDomainRegs() {
    std::lock_guard<std::mutex> lk(s_extRpcRegsMutex);
    return s_extRpcRegs;
}
PluginHost::ExtRpcBridgeFn PluginHost::findExtRpcDomainBridge(
        const char* domain, std::string* outPlugin) {
    if (!domain || !domain[0]) return nullptr;
    std::lock_guard<std::mutex> lk(s_extRpcRegsMutex);
    for (const auto& reg : s_extRpcRegs) {
        // csv内词匹配(按','切分, 忽略空词; 域名不含逗号)
        const char* p = reg.domainsCsv.c_str();
        while (p && *p) {
            const char* comma = strchr(p, ',');
            size_t len = comma ? (size_t)(comma - p) : strlen(p);
            if (len == strlen(domain) && strncmp(p, domain, len) == 0) {
                if (outPlugin) *outPlugin = reg.pluginName;
                return reg.bridge;
            }
            p = comma ? comma + 1 : nullptr;
        }
    }
    return nullptr;
}
static void cb_rpc_register_domains(const char* plugin_name,
                                    const char* domains_csv,
                                    PluginHost::ExtRpcBridgeFn bridge) {
    PluginHost::registerExtRpcDomains(plugin_name, domains_csv, bridge);
}

// v35: lua worker RPC调用者标记 — l_rpc入口置位, rpcOnOwnerSync据此短超时
static void cb_mark_rpc_caller_lua_worker() {
    particles::markRpcCallerLuaWorker();
}

// v36: GPU驱动初始化串行锁桥 — 视频插件GL ctx创建/rc_create与宿主粒子
// worker窗口创建在NV驱动全局锁上排队(同进程互踢根治, 见api头v36注释)
static bool cb_gpu_init_lock_acquire(int timeoutMs) {
#ifdef _WIN32
    return gpuInitLockAcquire(timeoutMs < 0 ? 0 : (DWORD)timeoutMs);
#else
    (void)timeoutMs;
    return false;
#endif
}
static void cb_gpu_init_lock_release() {
#ifdef _WIN32
    gpuInitLockRelease();
#endif
}

// v36: GL窗口创建阶段门 — 视频预读的mpv装载(解码器探测的驱动级D3D/CUDA
// 创建)须排在宿主窗口创建阶段后(并发=NV驱动全局锁互踢, 见api头v36注释)
static bool cb_gl_window_phase_wait(int timeoutMs) {
#ifdef _WIN32
    return glWindowPhaseWait(timeoutMs < 0 ? 0 : (DWORD)timeoutMs);
#else
    (void)timeoutMs;
    return true;
#endif
}

// v36: GL初始化风暴标记 — 宿主据此跳过SetWindowRgn(见api头v36注释)
static void cb_gl_storm_begin() {
#ifdef _WIN32
    glStormBegin();
#endif
}
static void cb_gl_storm_end() {
#ifdef _WIN32
    glStormEnd();
#endif
}

// v38: 看门狗心跳桥(#9707/#9710) — 插件线程注册/心跳, 宿主relaxed原子零成本
static int cb_watchdog_register(const char* name, const char* entry,
                                unsigned timeoutMs) {
#ifdef _WIN32
    return watchdog::registerThread(name, entry, timeoutMs);
#else
    (void)name; (void)entry; (void)timeoutMs;
    return -1;
#endif
}
static void cb_watchdog_beat(int slot) {
#ifdef _WIN32
    watchdog::beat(slot);
#endif
}
static void cb_watchdog_unregister(int slot) {
#ifdef _WIN32
    watchdog::markDead(slot);   // 线程退出停检(防悬空槽误报)
#endif
}
static void cb_watchdog_set_timeout(int slot, unsigned ms) {
#ifdef _WIN32
    watchdog::setTimeout(slot, ms);   // #9711 长操作预算窗口
#endif
}

// v39: 上采样/抗锯齿器挂载(#2100 DLSS插件) — 转发 dx11 侧 Present 路径钩子
static void cb_register_upscaler(FccUpscaleFn fn) {
    extern void dx11RegisterUpscaler(FccUpscaleFn);
    dx11RegisterUpscaler(fn);
}

// Input hooks
static void cb_input_register(bool(*callback)(int,int,int,int,int,void*), void* userdata) {
    PluginHost::instance().registerInput(callback, userdata);
}
// 程序化输入注入(调试/自动化通道) — 走主线程事件状态机
// (input_events 静态数组仅主线程安全); 与真实输入同链路:
// key → inputOnKeyMessage → processKeyboard边缘 → keybind/插件广播
static void cb_input_inject_key(int glfwKey, bool down) {
    fcc::mainThreadPost([glfwKey, down] {
        int vk = inputGlfwToVk(glfwKey);
        if (vk > 0) inputOnKeyMessage(vk, down, false);
    });
}
static void cb_input_inject_mouse(int x, int y, int button, bool down) {
    fcc::mainThreadPost([x, y, button, down] {
        PluginHost::instance().broadcastInputEvent(down ? 3 : 4, button,
                                                   x, y, 0);
    });
}
static void cb_input_inject_wheel(int delta) {
    fcc::mainThreadPost([delta] {
        POINT p;
        inputcore::cursor(&p);  // (#3049) 统一光标真值
        PluginHost::instance().broadcastInputEvent(5, delta,
                                                   (int)p.x, (int)p.y, 0);
    });
}

// v40: 输入状态查询(#10830) — 键盘单键(GLFW键码)/鼠标单键(0=L,1=M,2=R,
// 与events鼠标事件button编码一致)。(#3049) 统一走 input_core: 键盘=核心消息
// 态(WndProc驱动, 失焦清零), 鼠标=核心电平(消息驱动+电平对账) — 与宿主拖拽
// 判定同源, 且 RPC/自动化注入的电平对插件同样可见。worker只读bool, 容忍一帧陈旧。
static bool cb_key_down(int glfwKey) {
    int vk = inputGlfwToVk(glfwKey);
    if (vk <= 0) return false;
    return inputcore::keyDown(vk);
}
static bool cb_mouse_down(int button) {
    int vk = button == 0 ? VK_LBUTTON : button == 1 ? VK_MBUTTON
                        : button == 2 ? VK_RBUTTON : 0;
    if (!vk) return false;
    return inputcore::mouseDown(vk);
}

// Logging
static void cb_log(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    char buf[4096];
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    LOGD("[Plugin] %s", buf);
}

// Window
static void cb_window_set_always_on_top(bool on_top) {
    g_config.alwaysOnTop = on_top;
    applyAlwaysOnTop(); // 立即应用到窗口
}
static void cb_window_set_opacity(float alpha) {
    // Use layered window alpha if available
    extern HWND g_hwnd;
    if (g_hwnd && alpha >= 0.0f && alpha <= 1.0f) {
        LONG_PTR exStyle = GetWindowLongPtrW(g_hwnd, GWL_EXSTYLE);
        if (alpha < 1.0f) {
            SetWindowLongPtrW(g_hwnd, GWL_EXSTYLE, exStyle | WS_EX_LAYERED);
            SetLayeredWindowAttributes(g_hwnd, 0, (BYTE)(alpha * 255.0f), LWA_ALPHA);
        } else {
            SetWindowLongPtrW(g_hwnd, GWL_EXSTYLE, exStyle & ~WS_EX_LAYERED);
        }
    }
}
static void cb_window_invalidate() { g_viewer.needsUpdate = true; }

// ============================================================================
// (#3415) v55: 系统托盘 + 桌面快捷方式 — 全部经 mainThreadSync 编组主线程
// (托盘窗口主线程创建/主循环泵消息; 菜单回调本身在主线程执行)
// ============================================================================
#ifdef _WIN32
#include "../tray_icon.h"
#include "../autostart.h"   // (#16627) 登录自启动注册
static bool cb_tray_show(const char* icon, const char* tooltip) {
    std::string ic = icon ? icon : "";
    std::string tp = tooltip ? tooltip : "";
    return fcc::mainThreadSync<bool>([ic, tp] { return trayInstall(ic.c_str(), tp.c_str()); }, false);
}
static void cb_tray_hide() {
    fcc::mainThreadSync<bool>([] { trayUninstall(); return true; }, true);
}
static bool cb_tray_set_icon(const char* icon) {
    std::string ic = icon ? icon : "";
    return fcc::mainThreadSync<bool>([ic] { return traySetIcon(ic.c_str()); }, false);
}
static bool cb_tray_is_active() {
    return fcc::mainThreadSync<bool>([] { return trayIsActive(); }, false);
}
static void cb_tray_menu_add(const char* label, void (*fn)(void*), void* ud) {
    std::string lb = label ? label : "";
    fcc::mainThreadSync<bool>([lb, fn, ud] { trayMenuAdd(lb.c_str(), fn, ud); return true; }, true);
}
static void cb_tray_menu_separator() {
    fcc::mainThreadSync<bool>([] { trayMenuSeparator(); return true; }, true);
}
static void cb_tray_menu_clear() {
    fcc::mainThreadSync<bool>([] { trayMenuClear(); return true; }, true);
}
static void cb_tray_set_hover_events(void (*onEnter)(void*), void (*onLeave)(void*), void* ud) {
    fcc::mainThreadSync<bool>([onEnter, onLeave, ud] {
        traySetHoverEvents(onEnter, onLeave, ud); return true; }, true);
}
static bool cb_desktop_shortcut_create(const char* name, const char* args, const char* icon) {
    std::string n = name ? name : "";
    std::string a = args ? args : "";
    std::string ic = icon ? icon : "";
    return fcc::mainThreadSync<bool>([n, a, ic] {
        return trayCreateDesktopShortcut(n.c_str(), a.c_str(), ic.c_str()); }, false);
}
// (#16627) 登录自启动: HKCU/HKLM Run注册(HKLM非管理员经UAC提权子进程)
static bool cb_autostart_set(bool enabled, const char* args, bool allUsers) {
#ifdef _WIN32
    std::string a = args ? args : "";
    return autostartSet(enabled, a.c_str(), allUsers);
#else
    (void)enabled; (void)args; (void)allUsers; return false;
#endif
}
static bool cb_autostart_is_registered(bool allUsers) {
#ifdef _WIN32
    return autostartIsRegistered(allUsers);
#else
    (void)allUsers; return false;
#endif
}
// (#16628) 光标隐藏/显示(退出fcc强制恢复由cleanupPlatformWin32兜底)
static void cb_set_cursor_hidden(bool hidden) { fccSetCursorHidden(hidden); }
static bool cb_cursor_is_hidden() { return fccCursorHidden(); }
#else
static bool cb_tray_show(const char*, const char*) { return false; }
static void cb_tray_hide() {}
static bool cb_tray_set_icon(const char*) { return false; }
static bool cb_tray_is_active() { return false; }
static void cb_tray_menu_add(const char*, void (*)(void*), void*) {}
static void cb_tray_menu_separator() {}
static void cb_tray_menu_clear() {}
static void cb_tray_set_hover_events(void (*)(void*), void (*)(void*), void*) {}
static bool cb_desktop_shortcut_create(const char*, const char*, const char*) { return false; }
static bool cb_autostart_set(bool, const char*, bool) { return false; }
static bool cb_autostart_is_registered(bool) { return false; }
static void cb_set_cursor_hidden(bool) {}
static bool cb_cursor_is_hidden() { return false; }
#endif

// ============================================================================
// High-level UI drawing callbacks (v2) — wrap ImGui for plugin use
// Must be called within broadcastUIDraw (inside ImGui frame)
// ============================================================================
#include "imgui.h"
#include "imgui_internal.h"

// Window flags: 1=NoResize, 2=NoCollapse, 4=NoMove, 8=AlwaysAutoResize, 16=NoScrollbar,
//               32=NoSetPos, 64=NoTitleBar, 128=NoBackground, 256=NoInputs
static ImGuiWindowFlags decodeWinFlags(int flags) {
    ImGuiWindowFlags f = 0;
    if (flags & 1) f |= ImGuiWindowFlags_NoResize;
    if (flags & 2) f |= ImGuiWindowFlags_NoCollapse;
    if (flags & 4) f |= ImGuiWindowFlags_NoMove;
    if (flags & 8) f |= ImGuiWindowFlags_AlwaysAutoResize;
    if (flags & 16) f |= ImGuiWindowFlags_NoScrollbar;
    if (flags & 64) f |= ImGuiWindowFlags_NoTitleBar;
    if (flags & 128) f |= ImGuiWindowFlags_NoBackground;
    if (flags & 256) f |= ImGuiWindowFlags_NoInputs;
    return f;
}

static bool cb_ui_begin(const char* title, float x, float y, float w, float h, int flags) {
    // flags: 1=NoResize, 2=NoCollapse, 4=NoMove, 8=AlwaysAutoResize, 16=NoScrollbar
    //        32=不设置位置(让ImGui完全自管理)
    //        64=每帧强制pos+size(ImGuiCond_Always, 锚定窗口用 —
    //           Cond_Appearing只对新建窗口生效, 已存在窗口位置记忆优先)
    PluginHost::instance().notifyUIDrawActivity();   // v33: 有真实窗口绘制=活跃
    bool noSetPos = (flags & 32) != 0;
    bool alwaysAnchor = (flags & 64) != 0;
    if (!noSetPos && x >= 0 && y >= 0)
        ImGui::SetNextWindowPos(ImVec2(x, y),
            alwaysAnchor ? ImGuiCond_Always : ImGuiCond_Appearing);
    if (w > 0 && h > 0) {
        ImGui::SetNextWindowSize(ImVec2(w, h),
            alwaysAnchor ? ImGuiCond_Always : ImGuiCond_Appearing);
        // Remove the size constraint that was clamping to 4096 max —
        // fullscreen windows need actual screen dimensions.
        ImGui::SetNextWindowSizeConstraints(ImVec2(1, 1), ImVec2(16384, 16384));
    }
    // 用静态map存储每个窗口的open状态, 使X关闭按钮可用
    // 仅对插件窗口(含##)启用, 本体窗口保持原行为
    static std::unordered_map<std::string, bool> s_windowOpen;
    bool isPluginWin = (strchr(title, '#') != nullptr);
    if (isPluginWin) {
        auto it = s_windowOpen.find(title);
        if (it == s_windowOpen.end()) {
            s_windowOpen[title] = true;
            it = s_windowOpen.find(title);
        }
        // 插件显式调用ui_begin = 要显示窗口. 重置open=true.
        // X按钮关闭时返回false → 插件停止调用ui_begin → 窗口自然消失.
        // 下次插件再次调用ui_begin(如J键)时, 此处重置为true → 面板重新显示.
        it->second = true;
        // Translate display part before ##, keep ##ID part for window identity
        // ID稳定性: 使用"###"三井号 — ImGui只对###之后的部分做ID hash(imgui.cpp ImHashStr),
        // 语言切换时翻译后的显示标题变化但窗口ID不变 → 不会重置位置/视为新窗口。
        // (旧"##"两井号: ID hash包含翻译后全名, 切语言→新窗口→位置跳变)
        std::string titleStr(title);
        std::string translated = title;
        size_t pos = titleStr.find("##");
        if (pos != std::string::npos) {
            std::string displayPart(title, pos); // (s, count): 前 pos 字节
            std::string idPart(title + pos);     // 从 ## 开始到结尾
            // "##id" → "###id": ###后内容参与hash(与旧##的hash值不同, 首次运行视为新窗口, 无害)
            translated = std::string(_(displayPart.c_str())) + "#" + idPart;
        } else {
            translated = _(title);
        }
        bool ret = ImGui::Begin(translated.c_str(), &it->second, decodeWinFlags(flags));
        if (!it->second) {
            // 用户点了X → 窗口标记关闭, Begin返回true(本帧), 必须调End
            ImGui::End();
            return false;
        }
        return ret;
    }
    // Translate display part before ##, keep ##ID part for window identity
    // 同上: "###"确保语言切换时窗口ID稳定
    {
        std::string titleStr(title);
        std::string translated = _(title);
        size_t pos = titleStr.find("##");
        if (pos != std::string::npos) {
            std::string displayPart(title, 0, pos);
            std::string idPart(title + pos);
            translated = std::string(_(displayPart.c_str())) + "#" + idPart;
        }
        return ImGui::Begin(translated.c_str(), nullptr, decodeWinFlags(flags));
    }
}
static void cb_ui_end() { ImGui::End(); }
static void cb_ui_text(const char* text) { ImGui::TextUnformatted(_(text)); }
static void cb_ui_text_colored(float r, float g, float b, float a, const char* text) {
    ImGui::TextColored(ImVec4(r, g, b, a), "%s", _(text));
}

// Push the application's UI font (user-selected + configured size) onto the ImGui font stack.
// This ensures plugin-rendered text uses the same font as the main UI.
// If no custom UI font is set, pushes default font at uiFontSize (still ensures correct size).
static void cb_ui_push_font() {
    ImFont* uiFont = getUIFont();
    float sz = dpi((float)g_config.uiFontSize);
    if (uiFont) {
        ImGui::PushFont(uiFont, sz);
    } else {
        ImGui::PushFont(nullptr, sz);
    }
}
static void cb_ui_pop_font() { ImGui::PopFont(); }

// v26: 面板尺寸自适应字号缩放 (逻辑px × uiFontSize/15, ≥1.0)
static float cb_ui_px(float logicalPx) { return uiPx(logicalPx); }
// v27: 设置下一个提交控件(滑条/输入框等)的宽度。用于插件面板自适应:
// 长翻译文本(英/德语)时收窄交互框而不是让文本溢出面板。
static void cb_ui_set_next_item_width(float itemWidth) {
    ImGui::SetNextItemWidth(itemWidth);
}
static bool cb_ui_button(const char* label) { return ImGui::Button(_(label)); }
static void cb_ui_separator() { ImGui::Separator(); }
static void cb_ui_progress(float frac) { ImGui::ProgressBar(frac); }
static bool cb_ui_checkbox(const char* label, bool* v) { return ImGui::Checkbox(_(label), v); }

// 带左右微调按钮的滑条 (统一实现 uisl; CalcItemWidth()宽度域, 尊重插件经
// cb_ui_set_next_item_width 设置的宽度; label经_()翻译后显示, ##后缀截断)。
// API签名不变, 插件无需重新编译; 步进对齐10幂, 调节值归整为步进倍数
static bool cb_ui_slider_float(const char* label, float* v, float min, float max) {
    uisl::Opts o;
    o.shown = _(label);
    return uisl::sliderFloat(label, v, min, max, o);
}

static bool cb_ui_slider_int(const char* label, int* v, int min, int max) {
    uisl::Opts o;
    o.shown = _(label);
    return uisl::sliderInt(label, v, min, max, o);
}
static void cb_ui_plot_lines(const char* label, const float* values, int values_count,
                             float scale_min, float scale_max,
                             const char* overlay_text, int values_offset) {
    ImGui::PlotLines(_(label), values, values_count, values_offset,
                     overlay_text, scale_min, scale_max, ImVec2(0, 60));
}
static void cb_ui_get_content_region_avail(float* w, float* h) {
    ImVec2 sz = ImGui::GetContentRegionAvail();
    if (w) *w = sz.x;
    if (h) *h = sz.y;
}
static void cb_ui_plot_lines_sized(const char* label, const float* values, int values_count,
                                   float scale_min, float scale_max,
                                   const char* overlay_text, int values_offset,
                                   float height) {
    float h = (height > 0) ? height : 60.0f;
    ImGui::PlotLines(_(label), values, values_count, values_offset,
                     overlay_text, scale_min, scale_max, ImVec2(0, h));
}
static void cb_ui_set_window_size(float w, float h) {
    // 用户正在拖拽/resize当前窗口时, 不覆盖 — 让ImGui自由管理
    ImGuiWindow* win = ImGui::GetCurrentWindowRead();
    if (win && (psnap::userMovingWindow(win) || psnap::userResizingWindow(win))) return;
    ImGui::SetWindowSize(ImVec2(w, h));
}
static double cb_ui_get_time() {
    // 高精度计时器, 避免float精度丢失 (声浪累加器需要稳定的时间步)
    static double s_base = 0;
    if (s_base == 0) s_base = platformGetTime();
    return platformGetTime() - s_base;
}
static void cb_ui_same_line() { ImGui::SameLine(); }
static void cb_ui_get_window_pos(float* x, float* y) {
    ImVec2 p = ImGui::GetWindowPos();
    if (x) *x = p.x;
    if (y) *y = p.y;
}
static void cb_ui_get_window_size(float* w, float* h) {
    ImVec2 s = ImGui::GetWindowSize();
    if (w) *w = s.x;
    if (h) *h = s.y;
}
static void cb_ui_set_window_pos(float x, float y) {
    // 用户正在拖拽/resize当前窗口时, 不覆盖位置 — 让ImGui自由管理拖拽
    // 这样面板在跟随模式下也能被用户拖走/缩放(SetWindowPos不与ImGui冲突)
    ImGuiWindow* win = ImGui::GetCurrentWindowRead();
    if (win && (psnap::userMovingWindow(win) || psnap::userResizingWindow(win))) return;
    ImGui::SetWindowPos(ImVec2(x, y));
}
static bool cb_ui_is_window_hovered() {
    return ImGui::IsWindowHovered(ImGuiHoveredFlags_RootAndChildWindows);
}
static void cb_ui_image(unsigned int texture_id, float w, float h) {
    // DX11: must convert internal texture handle to SRV pointer for ImGui
    void* srv = dx11GetTextureSRV(texture_id);
    if (srv) {
        ImGui::Image((ImTextureID)(intptr_t)srv, ImVec2(w, h));
    }
}
static bool cb_ui_image_button(const char* label, unsigned int texture_id, float w, float h) {
    void* srv = dx11GetTextureSRV(texture_id);
    if (srv) {
        return ImGui::ImageButton(label, (ImTextureID)(intptr_t)srv, ImVec2(w, h));
    }
    return false;
}

// ============================================================================
// v8: Screen-space drawing callbacks
// MUST be called within broadcastUIDraw (render thread, inside ImGui frame)
// ============================================================================

// Helper: resolve a font by family name and push it at the desired size
static ImFont* resolveAndPushFont(const char* font_family, float size) {
    ImFont* font = nullptr;
    if (font_family && font_family[0]) {
        // Try to find a loaded font matching the family name
        ImGuiIO& io = ImGui::GetIO();
        for (int i = 0; i < io.Fonts->Fonts.Size; i++) {
            ImFont* f = io.Fonts->Fonts[i];
            const char* name = f->GetDebugName();
            if (name && strstr(name, font_family)) {
                font = f;
                break;
            }
        }
    }
    // PushFont(nullptr, size) = use default font at custom size (custom ImGui fork)
    ImGui::PushFont(font, size);
    return font ? font : ImGui::GetFont();
}

static void cb_draw_text_screen(const char* font_family, float x, float y, float size,
                                float r, float g, float b, float a, const char* text) {
    PluginHost::instance().notifyUIDrawActivity();   // v33
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    ImFont* font = resolveAndPushFont(font_family, size);
    ImU32 col = IM_COL32((int)(r*255.0f), (int)(g*255.0f), (int)(b*255.0f), (int)(a*255.0f));
    dl->AddText(font, size, ImVec2(x, y), col, text);
    ImGui::PopFont();
}

static void cb_draw_text_shadowed(const char* font_family, float x, float y, float size,
                                  float r, float g, float b, float a,
                                  float sr, float sg, float sb, float sa,
                                  float radius, const char* text) {
    PluginHost::instance().notifyUIDrawActivity();   // v33
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    ImFont* font = resolveAndPushFont(font_family, size);
    ImU32 mainCol = IM_COL32((int)(r*255.0f), (int)(g*255.0f), (int)(b*255.0f), (int)(a*255.0f));
    ImU32 shCol = IM_COL32((int)(sr*255.0f), (int)(sg*255.0f), (int)(sb*255.0f), (int)(sa*255.0f));
    int rad = (int)(radius + 0.5f);
    if (rad < 1) rad = 1;
    // Draw shadow text at offsets in a circle pattern
    for (int dx = -rad; dx <= rad; dx++) {
        for (int dy = -rad; dy <= rad; dy++) {
            if (dx == 0 && dy == 0) continue;
            // Only draw ring pixels (skip interior for efficiency with large radii)
            if (rad > 1 && dx*dx + dy*dy > rad*rad + rad) continue;
            dl->AddText(font, size, ImVec2(x + (float)dx, y + (float)dy), shCol, text);
        }
    }
    // Draw main text on top
    dl->AddText(font, size, ImVec2(x, y), mainCol, text);
    ImGui::PopFont();
}

static void cb_draw_rect_screen(float x, float y, float w, float h,
                                float r, float g, float b, float a) {
    PluginHost::instance().notifyUIDrawActivity();   // v33
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    ImU32 col = IM_COL32((int)(r*255.0f), (int)(g*255.0f), (int)(b*255.0f), (int)(a*255.0f));
    dl->AddRectFilled(ImVec2(x, y), ImVec2(x + w, y + h), col);
}

static float cb_calc_text_width(const char* text, float size) {
    // 与所有兄弟UI函数(cb_ui_button/checkbox/slider/text)保持一致: 先做i18n翻译再测量。
    // 否则插件按中文key宽度布局、却渲染翻译后(如英文更宽)的文本 → 英文溢出。
    // _(text)对非key的动态文本原样返回, 无副作用。
    ImGui::PushFont(nullptr, size);
    ImFont* font = ImGui::GetFont();
    float w = font->CalcTextSizeA(size, FLT_MAX, 0.0f, _(text)).x;
    ImGui::PopFont();
    return w;
}

static void cb_image_get_rect_lua(float* x, float* y, float* w, float* h) {
    // Same as cb_image_get_rect (aliased for Lua plugin)
    float cx = g_viewer.screenW * 0.5f + g_viewer.offsetX;
    float cy = g_viewer.screenH * 0.5f + g_viewer.offsetY;
    float dispW = g_viewer.baseW * g_viewer.scale;
    float dispH = g_viewer.baseH * g_viewer.scale;
    if (g_viewer.isRotated90()) std::swap(dispW, dispH);
    if (x) *x = cx - dispW * 0.5f;
    if (y) *y = cy - dispH * 0.5f;
    if (w) *w = dispW;
    if (h) *h = dispH;
}

// ============================================================================
// v9: Image browser API implementations
// ============================================================================

// Include stb_image_write for encoding (implementation is in image_save.cpp)
#include "vendored_stb_write.h"
#include "../avif_codec.h"

// stbi_write callback that writes directly to a FILE*
static void stbiFileWriteCb(void* ctx, void* data, int size) {
    FILE* f = (FILE*)ctx;
    fwrite(data, 1, size, f);
}

// Thread-safe buffer for decode_image_file (single static buffer, overwritten each call)
static std::vector<uint8_t> s_decodedPixels;
static std::mutex s_decodeMutex;

// v54 (#3367): 插件/RPC/Lua 真实FS文件IO白名单 — 目录 / .json / .lrc /
// fcc关联媒体扩展(内置getAllSupportedExts ∪ 插件注册格式isExtensionSupported)。
// 相对资源寻址路径(无盘符/非根起/无..): 读放行(exe/res/fpk包寻址语义),
// 写仍限类型白名单。设置常规页"安全"勾选框(security.allow_any_file_io)
// 放开为任意路径。任意线程可调。
static bool cb_io_allowed(const char* path_utf8, bool write) {
    if (g_config.allowAnyFileIO) return true;
    if (!path_utf8 || !*path_utf8) return false;
    const bool rooted = (path_utf8[0] == '/' || path_utf8[0] == '\\');
    const bool drive = (path_utf8[0] && path_utf8[1] == ':');
    const bool dotdot = strstr(path_utf8, "..") != nullptr;
    if (!rooted && !drive && !dotdot && !write) return true;  // 相对资源读
    static const std::set<std::string> kBuiltins = [] {
        std::set<std::string> s;
        for (const auto& e : getAllSupportedExts()) s.insert(e);
        return s;
    }();
    const fs::path fp = utf8ToPath(std::string(path_utf8));
    std::error_code ec;
    if (fs::is_directory(fp, ec)) return true;  // 目录类型
    if (!fp.has_extension()) return false;
    std::string ext = fp.extension().string();
    for (auto& c : ext) if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
    if (ext == ".json" || ext == ".lrc" || kBuiltins.count(ext)) return true;
    return PluginHost::instance().isExtensionSupported(ext);  // 插件注册格式(内部补点/小写)
}

static bool cb_decode_image_file(const char* path, int maxDim,
                                 uint8_t** outBuf, int* outW, int* outH) {
    if (!path || !outBuf || !outW || !outH) return false;
    if (!cb_io_allowed(path, false)) return false;  // v54: 真实FS读白名单
    std::string spath(path);
    // 文件大小保护 — 防止异常大文件耗尽内存导致UI卡死
    {
        fs::path fp = utf8ToPath(spath);
        if (fs::is_regular_file(fp)) {
            auto sz = fs::file_size(fp);
            if (sz > 100 * 1024 * 1024) { // 100MB 上限
                LOGW("[decode_image_file] 文件过大(%zuMB)，拒绝解码: %s\n",
                         (size_t)sz / (1024*1024), path);
                return false;
            }
        }
    }

    PixelData pd;
    {
        std::lock_guard<std::mutex> lk(s_decodeMutex);
        if (maxDim > 0)
            pd = decodeFileDownsampled(spath, maxDim);
        else
            pd = decodeFile(spath);
    }
    if (!pd.pixels || pd.w <= 0 || pd.h <= 0) return false;

    std::lock_guard<std::mutex> lk(s_decodeMutex);
    size_t sz = (size_t)pd.w * pd.h * 4;
    s_decodedPixels.assign(pd.pixels->data(), pd.pixels->data() + sz);
    *outBuf = s_decodedPixels.data();
    *outW = pd.w;
    *outH = pd.h;
    return true;
}
static void cb_free_decoded_pixels(uint8_t* buf) {
    // Data is managed by s_decodedPixels, nothing to free.
    // This is a no-op for API compatibility.
    (void)buf;
}

// v24: Per-thread buffer for decode_image_memory (overwritten each call —
// caller must copy immediately after the call returns).
// thread_local: coverBuildWorker (plugin) and thumbWorker (host) call this
// concurrently; per-thread buffers make cross-thread pointer races impossible.
static thread_local std::vector<uint8_t> s_decodedMemPixels;

static bool cb_decode_image_memory(const uint8_t* data, int size, int maxDim,
                                   uint8_t** outBuf, int* outW, int* outH,
                                   int* outOrigW, int* outOrigH) {
    if (!data || size <= 0 || !outBuf || !outW || !outH) return false;
    *outBuf = nullptr;
    *outW = *outH = 0;
    if (outOrigW) *outOrigW = 0;
    if (outOrigH) *outOrigH = 0;

    PixelData pd = decodeMemory(data, (size_t)size, maxDim);
    if (!pd.pixels || pd.w <= 0 || pd.h <= 0) return false;

    size_t sz = (size_t)pd.w * pd.h * 4;
    s_decodedMemPixels.assign(pd.pixels->data(), pd.pixels->data() + sz);
    *outBuf = s_decodedMemPixels.data();
    *outW = pd.w;
    *outH = pd.h;
    if (outOrigW) *outOrigW = pd.origW > 0 ? pd.origW : pd.w;
    if (outOrigH) *outOrigH = pd.origH > 0 ? pd.origH : pd.h;
    return true;
}

static bool cb_save_image_file(const char* path, const uint8_t* rgba, int w, int h,
                               const char* format, int quality) {
    if (!path || !rgba || w <= 0 || h <= 0 || !format) return false;
    if (!cb_io_allowed(path, true)) return false;  // v54: 真实FS写白名单

    // Convert path to wstring for _wfopen
    fs::path outPath = utf8ToPath(path);
    std::wstring outPathW = outPath.wstring();

    std::string fmt = format;
    for (auto& c : fmt) c = (char)tolower((unsigned char)c);

    int comp = 4;
    bool ok = false;

    // AVIF 优先 — 与缩略图磁盘缓存(thumbCacheEncodeWrite)同款编码器，
    // "设为封面"直写 .fcc_cache/<完整文件名>.avif 才能命中宿主首选缓存(避免
    // 旧 .avif 遮蔽新 .jpg)；Lua 侧失败时回退 jpeg。
    if (fmt == "avif") {
        int q = (quality > 0) ? quality : 85;
        auto bytes = avifc::encodeRGBA(rgba, w, h, q, false, 8);
        if (bytes.empty()) return false;
        FILE* f = fcc::wfopen(outPathW.c_str(), L"wb");
        if (!f) return false;
        ok = fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
        fclose(f);
        return ok;
    }

    FILE* f = fcc::wfopen(outPathW.c_str(), L"wb");
    if (!f) return false;

    if (fmt == "png") {
        ok = stbi_write_png_to_func(stbiFileWriteCb, f, w, h, comp, rgba, w * 4) != 0;
    } else if (fmt == "jpeg" || fmt == "jpg") {
        int q = (quality > 0) ? quality : 90;
        ok = stbi_write_jpg_to_func(stbiFileWriteCb, f, w, h, comp, rgba, q) != 0;
    } else if (fmt == "bmp") {
        ok = stbi_write_bmp_to_func(stbiFileWriteCb, f, w, h, comp, rgba) != 0;
    } else if (fmt == "tga") {
        ok = stbi_write_tga_to_func(stbiFileWriteCb, f, w, h, comp, rgba) != 0;
    }
    fclose(f);
    return ok;
}

// v31→#2797 (风主令: 视频/3D"设为封面"后系统缩略图必须更新): 纯
// SHChangeNotify 打不穿系统 thumbcache 的 (mtime,size) 签名(#13686 实测
// 铁律, 87eeca22b 误删击穿手段=封面后系统不更新根源) → 恢复真实写事件:
// touchSourceFile 重写源末字节(签名失效, Explorer 重取) + 封面 mtime 抬升
// ≥ 源新 mtime(shell 扩展 cacheFresh ct≥st 命中直读封面, 不派生渲染 —
// #13708 后 shell 扩展无重渲染风暴, touch 安全) + SHChangeNotify。
static void shellInvalidateThumb(const std::string& srcUtf8, const char* cachePathUtf8) {
    std::wstring src = utf8ToPath(srcUtf8).wstring();
    thumbgen::touchSourceFile(srcUtf8);   // 真实写事件 → 系统签名失效重取
    if (cachePathUtf8 && cachePathUtf8[0])
        thumbgen::stampCacheNotOlderThan(srcUtf8, cachePathUtf8);  // 缓存代际 ≥ 源
    SHChangeNotify(SHCNE_UPDATEITEM, SHCNF_PATHW, src.c_str(), nullptr);
}

static bool cb_shell_refresh_thumbnail(const char* sourcePath, const char* coverPath) {
    if (!sourcePath || !sourcePath[0]) return false;
    shellInvalidateThumb(sourcePath, coverPath);
    return true;
}

static int cb_list_files(const char* dir, const char* pattern,
                         char* outBuf, int outBufSize) {
    if (!dir || !outBuf || outBufSize <= 0) return -1;
    std::vector<fpk::DirEnt> ents;
    fpk::vfsListDir(dir, ents);
    if (ents.empty() && !fpk::vfsDirExists(dir)) return -1;
    std::vector<std::string> exts;
    if (pattern && *pattern && strcmp(pattern, "*") != 0) {
        std::string p(pattern);
        size_t pos = 0;
        while (pos < p.size()) {
            size_t sep = p.find(';', pos);
            std::string token = (sep == std::string::npos) ? p.substr(pos) : p.substr(pos, sep - pos);
            size_t dot = token.find('.');
            if (dot != std::string::npos) {
                std::string ext = token.substr(dot);
                for (auto& c : ext) c = (char)tolower((unsigned char)c);
                exts.push_back(ext);
            }
            if (sep == std::string::npos) break;
            pos = sep + 1;
        }
    }

    std::string json = "[";
    int count = 0;
    for (auto& entry : ents) {
        std::string name = entry.name;
        if (!exts.empty() && !entry.isDir) {
            std::string ext;
            size_t dot = name.rfind('.');
            if (dot != std::string::npos) {
                ext = name.substr(dot);
                for (auto& c : ext) c = (char)tolower((unsigned char)c);
            }
            bool match = false;
            for (auto& e : exts) {
                if (ext == e) { match = true; break; }
            }
            if (!match) continue;
        }
        if (count > 0) json += ",";
        json += "{\"name\":\"";
        for (char c : name) {
            if (c == '"' || c == '\\') json += '\\';
            json += c;
        }
        json += "\",\"size\":";
        json += std::to_string(entry.isDir ? 0 : entry.size);
        json += ",\"isDir\":";
        json += entry.isDir ? "true" : "false";
        json += "}";
        count++;
    }
    json += "]";

    if ((int)json.size() >= outBufSize) return -1;
    memcpy(outBuf, json.c_str(), json.size() + 1);
    return count;
}

static const char* cb_get_file_path_at(int index) {
    if (index < 0 || index >= (int)g_viewer.images.size()) return nullptr;
    // Use a thread-local string to ensure pointer validity
    thread_local std::string s_path;
    s_path = g_viewer.images.source(index);
    return s_path.c_str();
}

// ---- File system operations ----
static int64_t cb_get_file_size(const char* path) {
    if (!path) return -1;
    if (!cb_io_allowed(path, false)) return -1;  // v54: vfsStat含readDisk直读
    int64_t mt = 0, sz = 0;
    if (fpk::vfsStat(path, mt, sz)) return sz;
    return -1;
}
static int64_t cb_get_file_modified(const char* path) {
    if (!path) return -1;
    if (!cb_io_allowed(path, false)) return -1;  // v54: vfsStat含readDisk直读
    int64_t mt = 0, sz = 0;
    if (fpk::vfsStat(path, mt, sz)) return mt;
    return -1;
}

static int cb_vfs_read(const char* path, void* buf, int bufCap, int* outSize) {
    if (!path || !outSize) return -1;
    std::vector<uint8_t> data;
    if (!fpk::vfsRead(path, data)) return 0;
    if (data.size() > (size_t)0x7FFFFFFF) return -1;
    *outSize = (int)data.size();
    if (!buf || bufCap < *outSize) return 2;
    if (*outSize > 0) memcpy(buf, data.data(), (size_t)*outSize);
    return 1;
}
static int cb_vfs_exists(const char* path) {
    if (!path) return 0;
    return fpk::vfsExists(path) ? 1 : 0;
}
static int cb_vfs_stat(const char* path, int64_t* mtimeUnix, int64_t* size) {
    if (!path || !mtimeUnix || !size) return 0;
    return fpk::vfsStat(path, *mtimeUnix, *size) ? 1 : 0;
}
static int cb_vfs_list(const char* dir, char* outBuf, int outBufSize) {
    return cb_list_files(dir, "*", outBuf, outBufSize);
}
static bool cb_copy_file(const char* src, const char* dst) {
    if (!src || !dst) return false;
    if (!cb_io_allowed(src, false) || !cb_io_allowed(dst, true)) return false;  // v54: 白名单
    std::error_code ec;
    fs::copy_file(utf8ToPath(std::string(src)), utf8ToPath(std::string(dst)),
                  fs::copy_options::overwrite_existing, ec);
    return !ec;
}
static bool cb_move_file(const char* src, const char* dst) {
    if (!src || !dst) return false;
    if (!cb_io_allowed(src, false) || !cb_io_allowed(dst, true)) return false;  // v54: 白名单
    std::error_code ec;
    fs::rename(utf8ToPath(std::string(src)), utf8ToPath(std::string(dst)), ec);
    return !ec;
}
static bool cb_delete_file(const char* path) {
    if (!path) return false;
    if (!cb_io_allowed(path, true)) return false;  // v54: 白名单(目录亦放行)
    std::string spath(path);

    // 删除前释放活跃与预读槽对该文件的句柄（预览条开启时尤其必要）
    media::releasePath(spath);
#ifdef _WIN32
    Sleep(50);
#endif

#ifdef _WIN32
    int wlen = MultiByteToWideChar(CP_UTF8, 0, spath.c_str(), -1, nullptr, 0);
    std::wstring wpath(wlen, 0);
    MultiByteToWideChar(CP_UTF8, 0, spath.c_str(), -1, wpath.data(), wlen);
    wpath.push_back(L'\0');
    SHFILEOPSTRUCTW fos = {};
    // hwnd MUST be null here: calling SHFileOperation with the app hwnd from
    // inside an ImGui/plugin draw callback nests a message pump and deadlocks.
    fos.hwnd = nullptr;
    fos.wFunc = FO_DELETE;
    fos.pFrom = wpath.c_str();
    fos.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI;
    return SHFileOperationW(&fos) == 0;
#else
    std::error_code ec;
    return fs::remove(utf8ToPath(spath), ec);
#endif
}
static bool cb_create_dir(const char* path) {
    if (!path) return false;
    std::error_code ec;
    fs::create_directories(utf8ToPath(std::string(path)), ec);
    return !ec;
}

// ---- v10: Independent async thumbnail pipeline ----
// Separate from main preloader to avoid polluting g_pixelCache with tiny thumbnails.
// Uses its own thread + cache.
#include "../image_decoder.h"  // decodeFileDownsampled

// ---- 磁盘缩略图缓存编码/查找 (统一 JPEG) ----
// 缩略图缓存统一 JPEG q90: 兼容性最好(WIC/Shell 扩展直读), 不依赖 avif 编码
static bool thumbCacheEncodeWrite(const std::string& cachePath, const uint8_t* rgba,
                                  int w, int h) {
    std::vector<uint8_t> jpgBuf;
    auto captureFn = [](void* ctx, void* data, int size) {
        auto* p = (std::vector<uint8_t>*)ctx;
        p->insert(p->end(), (uint8_t*)data, (uint8_t*)data + size);
    };
    stbi_write_jpg_to_func(captureFn, &jpgBuf, w, h, 4, rgba, 90);
    if (jpgBuf.empty()) return false;
    int wlen = MultiByteToWideChar(CP_UTF8, 0, cachePath.c_str(), -1, nullptr, 0);
    std::wstring wPath(wlen > 0 ? wlen - 1 : 0, L'\0');
    if (wlen > 1)
        MultiByteToWideChar(CP_UTF8, 0, cachePath.c_str(), -1, wPath.data(), wlen);
    HANDLE hJ = CreateFileW(wPath.c_str(), GENERIC_WRITE, 0, nullptr,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hJ == INVALID_HANDLE_VALUE) return false;
    DWORD wr = 0;
    WriteFile(hJ, jpgBuf.data(), (DWORD)jpgBuf.size(), &wr, nullptr);
    CloseHandle(hJ);
    return true;
}

// 查找磁盘缓存: 统一 JPEG — 只查 <dir>\<fn>.jpg
// 返回空串 = 无缓存。目录存在时幂等补隐藏属性(老目录修复)。
static std::string thumbCacheFind(const std::string& cacheDir, const std::string& fn) {
    namespace fsf = std::filesystem;
    std::string p = cacheDir + "\\" + fn + ".jpg";
    std::error_code ec;
    fs::path dirP = utf8ToPath(cacheDir);
    if (fsf::exists(dirP, ec)) {
        fccEnsureHiddenDir(dirP);
        if (fsf::exists(utf8ToPath(p), ec)) return p;
    }
    return "";
}

// (#13683) 缓存新鲜度: mtime(cache) >= max(mtime(源), mtime(sidecar .fcc.json))。
// sidecar(调光调色/滤镜/粒子/物理/天气等)落盘不改源文件 mtime，但它决定画面 →
// 旧缓存必须判为失效并重新生成（与 Shell 扩展 cacheFresh 同语义）。
static bool thumbCacheFresh(const std::filesystem::path& cacheP,
                            const std::filesystem::path& srcP) {
    namespace fsf = std::filesystem;
    std::error_code ec;
    auto st = fsf::last_write_time(srcP, ec);
    if (ec) return false;
    auto ct = fsf::last_write_time(cacheP, ec);
    if (ec) return false;
    fsf::path sideP = srcP.parent_path() / ".fcc_cache" / (srcP.filename().wstring() + L".fcc.json");
    auto stSide = fsf::last_write_time(sideP, ec);
    if (!ec && stSide > st) st = stSide;
    return ct >= st;
}

struct ThumbEntry {
    std::vector<uint8_t> pixels;
    int w = 0, h = 0;
    int origW = 0, origH = 0;  // original image dimensions (before downsampling)
    double durationSec = -1.0; // media duration (music/video); <0 if unknown
    bool ready = false;
    bool failed = false;
    bool processing = false;  // being decoded by a worker thread
    uint64_t readySeq = 0;    // for LRU trim of unpolled ready entries
};

static std::unordered_map<std::string, ThumbEntry> s_thumbCache;
static std::mutex s_thumbMutex;
static std::atomic<uint64_t> s_thumbReadySeq{0};
static std::atomic<uint64_t> s_thumbTotalReady{0};   // cumulative completed (never decreases)
static std::atomic<uint64_t> s_thumbTotalFailed{0};  // cumulative failed
// Completion history for auto-test priority verification
static std::mutex s_completedMu;
static std::vector<std::string> s_completedOrder; // paths in completion order

struct ThumbReq {
    std::string path;
    int maxDim = 256;
    int priority = 0;   // higher = decode sooner
    uint64_t seq = 0;   // FIFO among equal priority
};
static std::deque<ThumbReq> s_thumbQueue;
static std::mutex s_thumbQueueMutex;

// (#2797) thumbnail 管线键规范化: '\'→'/' + ASCII 小写(文件系统大小写/斜杠
// 不敏感, UTF-8 多字节不受影响) — Lua(get_file_path)/capture(saveToJson)/
// rpc 等跨源请求键互认, 缓存条目不再因路径格式分裂。
static std::string normThumbKey(const std::string& p) {
    std::string s = p;
    for (auto& c : s) {
        if (c == '\\') c = '/';
        else if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    }
    return s;
}
static std::condition_variable s_thumbCV;
// 序14: 槽位释放沿/ready·failed发布沿等待条件（替代 Sleep 轮询）
static std::mutex s_thumbSlotMu;
static std::condition_variable s_thumbSlotCV;
static std::condition_variable s_thumbReadyCV;   // 等待者持 s_thumbMutex
// 序14: 插件扫描/mpv装载状态翻转沿（waitForScanDone/waitForMPV 用）
static std::mutex s_loadMu;
static std::condition_variable s_loadCV;
static std::atomic<bool> s_thumbThreadRunning{false};
static std::atomic<uint64_t> s_thumbSeq{0};
static std::vector<std::thread> s_thumbThreads;  // thread pool for parallel decode
// 线程池：12个线程覆盖视频抽帧（先第一帧快路径）
static const int THUMB_THREAD_COUNT = 12;
// 视频缩略图最大并发：mpv用SW渲染+3解码线程，轻量级。
// 12个并发配合先取第一帧策略。
static const int VIDEO_THUMB_MAX_CONCURRENT = 12;
// 主视频正在播放时，大幅降低并发抽帧数，避免SW解码线程与主播放器争抢CPU
// 导致播放越来越卡。暂停/无视频时恢复全速。
static const int VIDEO_THUMB_MAX_CONCURRENT_PLAYING = 2;
static int effectiveVideoThumbMaxConcurrent() {
    // (#2608) 主视频装载期(未出首帧)视频抽帧并发归零 — 12并发mpv抽帧风暴
    // 会饿死主视频首帧(实测首帧5s: 缩略图缓存全miss时全目录并发抽帧)。
    // 首帧出屏后恢复梯度: 播放中让路(2), 暂停/无视频全速(12)。
    // (#2635) 判据精准化: 旧判据 media::available()&&!firstFrameReady() 把
    // 插件已注册但无主媒体(CLI --gen-thumb / 看图模式)也判成装载期 → 并发
    // 恒 0 → 视频缩略图管线死锁(全目录缩略图失败)。改用 loadInFlight()
    // (装载请求真实在途); 老插件无导出时回退 false(全速, 不死锁)。
    if (media::loadInFlight())
        return 0;
    if (media::available() && media::hasVideo() && !media::isPaused())
        return VIDEO_THUMB_MAX_CONCURRENT_PLAYING;
    return VIDEO_THUMB_MAX_CONCURRENT;
}
// FBX 软渲染缩略图并发限制 — ufbx 解析+CPU 光栅化 CPU/内存密集
// （渲染段另有 fbx_render.cpp 进程级互斥; 此处限"同时解析"的峰值开销,
//  与查看器正在播放 fbx/视频时互不阻塞但让出 CPU）
static const int FBX_THUMB_MAX_CONCURRENT = 2;
static const int FBX_THUMB_MAX_CONCURRENT_PLAYING = 1; // 主视频播放中让路
static std::atomic<int> s_fbxThumbInFlight{0};
// FBX 加载中止标志（注意与 s_thumbThreadRunning 语义相反: 本标志 true=中止,
//  传给 loadFbxScene 的 abortFlag 在烘焙帧间检查点生效, 退出无需等大模型解析完）
static std::atomic<bool> s_fbxThumbAbort{false};
static int effectiveFbxThumbMaxConcurrent() {
    // (#2635) 让路限定真实视频播放中(有视频轨且非暂停) — 旧判据
    // available()&&!isPaused() 在 CLI/看图模式(m_paused 初值 false)误判
    // 为播放中。纯音乐播放(AO 轻量)也不再限制。
    if (media::available() && media::hasVideo() && !media::isPaused())
        return FBX_THUMB_MAX_CONCURRENT_PLAYING;
    return FBX_THUMB_MAX_CONCURRENT;
}
static const size_t THUMB_QUEUE_CAP = 512;
static const size_t THUMB_CACHE_MAX_ENTRIES = 512;
static const size_t THUMB_CACHE_MAX_BYTES = (size_t)96 * 1024 * 1024; // 未 poll 的 RGBA
static std::atomic<int> s_thumbActive{0};
static std::atomic<int> s_videoThumbInFlight{0};

// Drop ready/failed orphans when over budget (must hold s_thumbMutex).
// 优先踢 failed；ready 只踢最旧的，避免「解码完尚未 poll 就被丢掉 → 反复重解」
static void trimThumbCacheLocked() {
    for (int safety = 0; safety < 1000; safety++) {
        size_t bytes = 0;
        size_t readyOrFailed = 0;
        for (auto& [k, e] : s_thumbCache) {
            if (e.processing) continue;
            readyOrFailed++;
            bytes += e.pixels.size();
        }
        if (readyOrFailed <= THUMB_CACHE_MAX_ENTRIES && bytes <= THUMB_CACHE_MAX_BYTES)
            break;

        std::string victim;
        uint64_t oldest = ~uint64_t(0);
        bool foundFailed = false;
        for (auto& [k, e] : s_thumbCache) {
            if (e.processing) continue;
            if (e.failed) {
                victim = k;
                foundFailed = true;
                break;
            }
        }
        if (!foundFailed) {
            for (auto& [k, e] : s_thumbCache) {
                if (e.processing || !e.ready) continue;
                if (e.readySeq < oldest) {
                    oldest = e.readySeq;
                    victim = k;
                }
            }
        }
        if (victim.empty()) break;
        s_thumbCache.erase(victim);
    }
}

static void publishThumbReady(const std::string& path, std::vector<uint8_t>&& px,
                              int tw, int th, int ow, int oh, double durationSec) {
    std::string key = normThumbKey(path);   // (#2797) 跨源键互认
    std::lock_guard<std::mutex> lk(s_thumbMutex);
    auto& e = s_thumbCache[key];
    e.processing = false;
    e.failed = false;
    e.pixels = std::move(px);
    e.w = tw; e.h = th;
    e.origW = ow > 0 ? ow : tw;
    e.origH = oh > 0 ? oh : th;
    e.durationSec = durationSec;
    e.ready = true;
    e.readySeq = s_thumbReadySeq.fetch_add(1);
    s_thumbTotalReady.fetch_add(1);
    { std::lock_guard<std::mutex> lk2(s_completedMu);
        s_completedOrder.push_back(key);
        if (s_completedOrder.size() > 256) s_completedOrder.erase(s_completedOrder.begin(), s_completedOrder.begin() + 128); }
    trimThumbCacheLocked();
    s_thumbReadyCV.notify_all();   // 序14: 发布沿即时唤醒等待者（免10ms轮询）
}

static void publishThumbFailed(const std::string& path) {
    std::lock_guard<std::mutex> lk(s_thumbMutex);
    auto& e = s_thumbCache[normThumbKey(path)];   // (#2797)
    e.processing = false;
    e.failed = true;
    e.ready = false;
    e.pixels.clear();
    e.pixels.shrink_to_fit();
    s_thumbTotalFailed.fetch_add(1);
    trimThumbCacheLocked();
    s_thumbReadyCV.notify_all();   // 序14: 失败沿同样唤醒等待者（免轮询）
}

static bool acquireThumbSlot() {
    // 只要有空闲线程就行，不需要动态CPU预算
    // 视频并发由 VIDEO_THUMB_MAX_CONCURRENT 单独控制
    if (!s_thumbThreadRunning.load()) return false;
    int cur = s_thumbActive.load(std::memory_order_relaxed);
    if (cur < THUMB_THREAD_COUNT) {
        if (s_thumbActive.compare_exchange_weak(cur, cur + 1,
                std::memory_order_acq_rel, std::memory_order_relaxed))
            return true;
    }
    // 所有线程忙——等释放沿（序14: 条件变量即时醒，2ms兜底防漏通知）
    std::unique_lock<std::mutex> lk(s_thumbSlotMu);
    while (s_thumbThreadRunning.load()) {
        s_thumbSlotCV.wait_for(lk, std::chrono::milliseconds(2));
        cur = s_thumbActive.load(std::memory_order_relaxed);
        if (cur < THUMB_THREAD_COUNT) {
            if (s_thumbActive.compare_exchange_weak(cur, cur + 1,
                    std::memory_order_acq_rel, std::memory_order_relaxed))
                return true;
        }
    }
    return false;
}

static void releaseThumbSlot() {
    s_thumbActive.fetch_sub(1, std::memory_order_acq_rel);
    s_thumbSlotCV.notify_all();   // 序14: 槽位释放沿唤醒等待者
}

// Pop highest-priority request (stable FIFO on ties).
static bool popBestThumbReq(ThumbReq& out) {
    if (s_thumbQueue.empty()) return false;
    auto best = s_thumbQueue.begin();
    for (auto it = s_thumbQueue.begin() + 1; it != s_thumbQueue.end(); ++it) {
        if (it->priority > best->priority ||
            (it->priority == best->priority && it->seq < best->seq))
            best = it;
    }
    out = std::move(*best);
    s_thumbQueue.erase(best);
    return true;
}

static void trimThumbQueueLocked() {
    while (s_thumbQueue.size() > THUMB_QUEUE_CAP) {
        // 丢掉优先级最低（同等则最旧）的请求，避免滚动时队列爆炸
        auto worst = s_thumbQueue.begin();
        for (auto it = s_thumbQueue.begin() + 1; it != s_thumbQueue.end(); ++it) {
            if (it->priority < worst->priority ||
                (it->priority == worst->priority && it->seq < worst->seq))
                worst = it;
        }
        s_thumbQueue.erase(worst);
    }
}

/// Returns true if a NEW item was enqueued (caller should notify workers).
/// Returns false if the path was already queued (only priority/dim updated).
static bool enqueueThumbReq(const std::string& spath, int maxDim, int priority) {
    for (auto& q : s_thumbQueue) {
        if (q.path == spath) {
            if (priority > q.priority) q.priority = priority;
            if (maxDim > q.maxDim) q.maxDim = maxDim;
            return false;  // already queued, no need to wake workers
        }
    }
    ThumbReq req;
    req.path = spath;
    req.maxDim = maxDim;
    req.priority = priority;
    req.seq = s_thumbSeq.fetch_add(1);
    s_thumbQueue.push_back(std::move(req));
    trimThumbQueueLocked();
    return true;  // new item added, workers should be notified
}

// Forward decl — defined with music overlay helpers below
static bool cb_get_music_cover_label(const char* musicPath, char* buf, int bufSize);

// Bilinear downsample (nearest-neighbor thumbs look heavily aliased when zoomed).
static void thumbResizeBilinear(const uint8_t* src, int sw, int sh,
                                uint8_t* dst, int dw, int dh) {
    if (!src || !dst || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;
    const float xScale = (dw > 1) ? (float)(sw - 1) / (float)(dw - 1) : 0.f;
    const float yScale = (dh > 1) ? (float)(sh - 1) / (float)(dh - 1) : 0.f;
    for (int dy = 0; dy < dh; dy++) {
        float fy = dy * yScale;
        int y0 = (int)fy;
        int y1 = (y0 + 1 < sh) ? y0 + 1 : y0;
        float ty = fy - (float)y0;
        for (int dx = 0; dx < dw; dx++) {
            float fx = dx * xScale;
            int x0 = (int)fx;
            int x1 = (x0 + 1 < sw) ? x0 + 1 : x0;
            float tx = fx - (float)x0;
            const uint8_t* p00 = src + ((size_t)y0 * sw + x0) * 4;
            const uint8_t* p10 = src + ((size_t)y0 * sw + x1) * 4;
            const uint8_t* p01 = src + ((size_t)y1 * sw + x0) * 4;
            const uint8_t* p11 = src + ((size_t)y1 * sw + x1) * 4;
            uint8_t* out = dst + ((size_t)dy * dw + dx) * 4;
            for (int c = 0; c < 4; c++) {
                float top = p00[c] * (1.f - tx) + p10[c] * tx;
                float bot = p01[c] * (1.f - tx) + p11[c] * tx;
                out[c] = (uint8_t)(top * (1.f - ty) + bot * ty + 0.5f);
            }
        }
    }
}

static void thumbWorker() {
#ifdef _WIN32
    // 缩略图线程低于主线程和播放器，保证UI流畅和视频播放不卡顿
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
    while (s_thumbThreadRunning.load()) {
        ThumbReq item;
        {
            std::unique_lock<std::mutex> lk(s_thumbQueueMutex);
            s_thumbCV.wait_for(lk, std::chrono::milliseconds(30),
                [] { return !s_thumbQueue.empty() || !s_thumbThreadRunning.load(); });
            if (!s_thumbThreadRunning.load()) return;
            if (!popBestThumbReq(item)) continue;
        }
        // Check if already decoded or being processed by another thread
        {
            std::lock_guard<std::mutex> lk(s_thumbMutex);
            auto it = s_thumbCache.find(item.path);
            if (it != s_thumbCache.end() && (it->second.ready || it->second.failed || it->second.processing)) continue;
            s_thumbCache[item.path].processing = true;  // claim ownership
        }
        if (!acquireThumbSlot()) {
            std::lock_guard<std::mutex> lk(s_thumbMutex);
            auto it = s_thumbCache.find(item.path);
            if (it != s_thumbCache.end()) it->second.processing = false;
            return;
        }
        struct SlotGuard { ~SlotGuard() { releaseThumbSlot(); } } slotGuard;

        // 路径索引记录 — 应用侧处理过该文件 → ShellExt 可由裸文件名
        // (+尺寸+mtime) 还原完整路径 → explorer 与预览条共用源目录 .fcc_cache
        thumbgen::recordPathIndexUtf8(item.path);

        // 音乐文件: 封面提取（内嵌 → .fcc.json → fcc.jpg）
        if (ImageList::isMusicFile(utf8ToPath(item.path))) {
            // ---- Disk cache: .fcc_cache/<完整文件名>.jpg first ----
            // (#2608) 缓存键=完整文件名(含扩展名): 旧 <stem>.jpg 会与同 stem
            // 的源目录真实图片及其 sidecar(.fcc.json/.history.json)碰撞
            // (test.mp4 封面 ↔ test.jpg 图片), 也与图片自身缓存互踩 mtime。
            std::string mDir = item.path;
            size_t ms = mDir.find_last_of("/\\");
            std::string mParentDir = (ms != std::string::npos) ? mDir.substr(0, ms) : ".";
            std::string mFn = (ms != std::string::npos) ? mDir.substr(ms + 1) : mDir;
            for (auto& c : mFn)
                if (c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') c = '_';
            std::string mCacheDir = mParentDir + "\\.fcc_cache";
            std::string mCachePath = mCacheDir + "\\" + mFn + ".jpg";

            bool cacheHit = false;
            {
                namespace fsf = std::filesystem;
                auto musicFsPath = utf8ToPath(item.path);
                // .avif 优先, 旧 .jpg 缓存兼容
                std::string found = thumbCacheFind(mCacheDir, mFn);
                if (found.empty()) found = mCachePath;
                auto mCacheFsPath = utf8ToPath(found);
                std::error_code ec;
                if (!found.empty() && fsf::exists(mCacheFsPath, ec) && fsf::exists(musicFsPath, ec)) {
                    if (thumbCacheFresh(mCacheFsPath, musicFsPath)) {
                        PixelData cpd = decodeFileDownsampled(found, item.maxDim);
                        if (cpd.pixels && cpd.w > 0 && cpd.h > 0) {
                            size_t csz = (size_t)cpd.w * cpd.h * 4;
                            std::vector<uint8_t> cbuf(cpd.pixels->data(), cpd.pixels->data() + csz);
                            publishThumbReady(item.path, std::move(cbuf), cpd.w, cpd.h,
                                              cpd.origW, cpd.origH, -1.0);
                            cacheHit = true;
                        }
                    }
                }
            }
            if (cacheHit) continue;

            bool ok = false;
            uint8_t* px = nullptr;
            int tw = 0, th = 0, ow = 0, oh = 0;
            auto* mpv = PluginHost::instance().mpv();
            if (mpv && mpv->music_cover_thumbnail) {
                char savedLabel[512] = {};
                const char* labelArg = nullptr;
                if (cb_get_music_cover_label(item.path.c_str(), savedLabel, sizeof(savedLabel)))
                    labelArg = savedLabel;
                ok = mpv->music_cover_thumbnail(item.path.c_str(), labelArg, item.maxDim,
                                                &px, &tw, &th, &ow, &oh);
            }
            if (ok && px && tw > 0 && th > 0) {
                std::vector<uint8_t> buf(px, px + (size_t)tw * th * 4);
                free(px);
                // Save to disk cache (.fcc_cache/<filename>.avif; AVIF优先, JPEG回退)
                {
                    fccEnsureHiddenDir(utf8ToPath(mCacheDir));
                    thumbCacheEncodeWrite(mCachePath, buf.data(), tw, th);
                }
                publishThumbReady(item.path, std::move(buf), tw, th, ow, oh, -1.0);
            } else {
                if (px) free(px);
                publishThumbFailed(item.path);
            }
            continue;
        }
        // 视频缩略图：硬限制并发为VIDEO_THUMB_MAX_CONCURRENT
        // GPU硬件解码容量有限，过多并发mpv实例会导致播放卡顿+缩略图互相拖慢
        if (ImageList::isVideoFile(utf8ToPath(item.path))) {
            // ---- Disk cache: .fcc_cache/<完整文件名>.jpg first ----
            // (#2608) 键=完整文件名(含扩展名), 消除与同 stem 图片/sidecar 碰撞
            {
                std::string dir = item.path;
                size_t slash = dir.find_last_of("/\\");
                std::string parentDir = (slash != std::string::npos) ? dir.substr(0, slash) : ".";
                std::string fn = (slash != std::string::npos) ? dir.substr(slash + 1) : dir;
                // Sanitize filename for filesystem
                for (auto& c : fn)
                    if (c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') c = '_';
                std::string cacheDir = parentDir + "\\.fcc_cache";
                std::string cachePath = cacheDir + "\\" + fn + ".jpg";

                // Check if cache file exists and is recent enough (newer than video file)
                // 统一 JPEG 缩略图缓存
                namespace fsf = std::filesystem;
                auto videoPath = utf8ToPath(item.path);
                std::string found = thumbCacheFind(cacheDir, fn);
                if (found.empty()) found = cachePath;
                auto cacheFsPath = utf8ToPath(found);
                std::error_code ec;
                if (!found.empty() && fsf::exists(cacheFsPath, ec) && fsf::exists(videoPath, ec)) {
                    if (thumbCacheFresh(cacheFsPath, videoPath)) {
                        // (#3742) #2608 前的旧键缓存(<stem>.jpg)仍在 → 清理(Shell 扩展/预读均按新键)。
                        size_t dot = fn.find_last_of('.');
                        if (dot != std::string::npos && dot > 0) {
                            std::string legacy = cacheDir + "\\" + fn.substr(0, dot) + ".jpg";
                            if (legacy != found && fsf::exists(utf8ToPath(legacy), ec))
                                fsf::remove(utf8ToPath(legacy), ec);
                        }
                        // (#3742) 系统缩略图若被 Explorer 缓存为占位图标 → 主动更新(幂等)
                        thumbgen::refreshShellThumbIfPlaceholder(item.path, found.c_str());
                        // Load cached thumbnail
                        PixelData cpd = decodeFileDownsampled(found, item.maxDim);
                        if (cpd.pixels && cpd.w > 0 && cpd.h > 0) {
                            size_t sz = (size_t)cpd.w * cpd.h * 4;
                            std::vector<uint8_t> buf(cpd.pixels->data(), cpd.pixels->data() + sz);
                            publishThumbReady(item.path, std::move(buf), cpd.w, cpd.h,
                                              cpd.origW, cpd.origH, -1.0);
                            continue;  // skip video extraction
                        }
                    }
                }
            }

            int prev = s_videoThumbInFlight.fetch_add(1);
            if (prev >= effectiveVideoThumbMaxConcurrent()) {
                s_videoThumbInFlight.fetch_sub(1);
                {
                    std::lock_guard<std::mutex> lk(s_thumbMutex);
                    auto it = s_thumbCache.find(item.path);
                    if (it != s_thumbCache.end()) it->second.processing = false;
                }
                {
                    std::lock_guard<std::mutex> lk(s_thumbQueueMutex);
                    enqueueThumbReq(item.path, item.maxDim, item.priority);
                }
                // (#2608) 并发受限重试粒度: 主视频装载期并发=0, 2ms轮询×12线程
                // 纯锁竞争空转 → 15ms 粒度(出帧后 ≤15ms 内恢复抽帧)
                Sleep(15);
                continue;
            }
            bool ok = false;
            uint8_t* px = nullptr;
            int tw = 0, th = 0, ow = 0, oh = 0;
            auto* mpv = PluginHost::instance().mpv();
            // 视频条用较小 maxDim 加速 SW 缩放（显示端可双线性放大）
            const int vdim = item.maxDim > 0 ? std::min(item.maxDim, 192) : 192;
            LOGD("[thumbWorker] video: mpv=%p video_thumbnail=%p vdim=%d %s\n",
                     (void*)mpv, mpv ? (void*)mpv->video_thumbnail : nullptr,
                     vdim, item.path.c_str());
            if (mpv && mpv->video_thumbnail) {
                ok = mpv->video_thumbnail(item.path.c_str(), vdim,
                                          &px, &tw, &th, &ow, &oh);
            }
            s_videoThumbInFlight.fetch_sub(1);
            if (ok && px && tw > 0 && th > 0) {
                std::vector<uint8_t> buf(px, px + (size_t)tw * th * 4);
                free(px);
                // (#2797) 视频缩略图应用 sidecar 视觉状态(rotation/flipH) —
                // 与图片通用分支同语义: 旋转/翻转是显示级持久化状态, 不烘焙
                // 进源像素; 缩略图(cache+预览条+shell扩展读cache)必须体现。
                {
                    fxcpu::SidecarVisual vis;
                    if (fxcpu::sidecarVisualState(item.path, vis)) {
                        int rw = tw, rh = th;
                        if (fxcpu::rotateFlipRGBA(buf, rw, rh, vis.rotationDeg,
                                                  vis.flipH)) {
                            tw = rw;
                            th = rh;
                        }
                    }
                }
                // Save to disk cache (.fcc_cache/<filename>.avif; AVIF优先, JPEG回退)
                // Note: mpv renders top-to-bottom RGBA; encoders expect top-to-bottom too.
                // Do NOT flip — flipping was causing upside-down cached thumbnails.
                {
                    std::string vdir = item.path;
                    size_t sl = vdir.find_last_of("/\\");
                    std::string pDir = (sl != std::string::npos) ? vdir.substr(0, sl) : ".";
                    std::string vfn = (sl != std::string::npos) ? vdir.substr(sl + 1) : vdir;
                    // (#2608) 完整文件名(含扩展名), 与读取端键一致
                    for (auto& c : vfn)
                        if (c==':'||c=='*'||c=='?'||c=='"'||c=='<'||c=='>'||c=='|') c='_';
                    std::string cDir = pDir + "\\.fcc_cache";
                    std::string cPath = cDir + "\\" + vfn + ".jpg";
                    fccEnsureHiddenDir(utf8ToPath(cDir));
                    if (thumbCacheEncodeWrite(cPath, buf.data(), tw, th))
                        thumbgen::refreshShellThumbIfPlaceholder(item.path, cPath.c_str());  // 占位 → 主动刷新
                }
                publishThumbReady(item.path, std::move(buf), tw, th, ow, oh, -1.0);
            } else {
                if (px) free(px);
                publishThumbFailed(item.path);
            }
            continue;
        }
        // FBX 3D 模型缩略图 — CPU 软渲染首帧（16:9 黑底, 相机取景与
        // 查看器同参）+ .fcc_cache 磁盘缓存。fbx 非图像格式, 走通用解码必失败;
        // 大模型 ufbx 解析可达秒级 → 磁盘缓存（mtime 校验同视频/音乐）避免
        // 每次打开预览条都重新解析+渲染。
        if (ImageList::isFbxFile(utf8ToPath(item.path))) {
            // ---- Disk cache: 统一 JPEG .fcc_cache/<完整文件名>.jpg ----
            {
                std::string dir = item.path;
                size_t slash = dir.find_last_of("/\\");
                std::string parentDir = (slash != std::string::npos) ? dir.substr(0, slash) : ".";
                std::string fn = (slash != std::string::npos) ? dir.substr(slash + 1) : dir;
                // (#2608) 完整文件名(含扩展名), 消除 stem 碰撞
                for (auto& c : fn)
                    if (c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') c = '_';
                std::string cacheDir = parentDir + "\\.fcc_cache";
                std::string cachePath = cacheDir + "\\" + fn + ".jpg";
                namespace fsf = std::filesystem;
                auto fbxPath = utf8ToPath(item.path);
                std::string found = thumbCacheFind(cacheDir, fn);
                if (found.empty()) found = cachePath;
                auto cacheFsPath = utf8ToPath(found);
                std::error_code ec;
                if (!found.empty() && fsf::exists(cacheFsPath, ec) && fsf::exists(fbxPath, ec)) {
                    if (thumbCacheFresh(cacheFsPath, fbxPath)) {
                        PixelData cpd = decodeFileDownsampled(found, item.maxDim);
                        if (cpd.pixels && cpd.w > 0 && cpd.h > 0) {
                            size_t sz = (size_t)cpd.w * cpd.h * 4;
                            std::vector<uint8_t> buf(cpd.pixels->data(), cpd.pixels->data() + sz);
                            publishThumbReady(item.path, std::move(buf), cpd.w, cpd.h,
                                              cpd.origW, cpd.origH, -1.0);
                            continue;  // cache hit — skip soft render
                        }
                    }
                }
            }
            // 并发限制（解析+蒙皮 CPU/内存密集; 渲染段另有进程级互斥）。
            // 超限 → 释放所有权重新入队, 与视频分支同款排队模式。
            int prev = s_fbxThumbInFlight.fetch_add(1);
            if (prev >= effectiveFbxThumbMaxConcurrent()) {
                s_fbxThumbInFlight.fetch_sub(1);
                {
                    std::lock_guard<std::mutex> lk(s_thumbMutex);
                    auto it = s_thumbCache.find(item.path);
                    if (it != s_thumbCache.end()) it->second.processing = false;
                }
                {
                    std::lock_guard<std::mutex> lk(s_thumbQueueMutex);
                    enqueueThumbReq(item.path, item.maxDim, item.priority);
                }
                Sleep(2);
                continue;
            }
            std::vector<uint8_t> rgba;
            int tw = 0, th = 0;
            // 独立中止标志（语义: true=中止; s_thumbThreadRunning=true 是"运行中"）
            bool ok = renderFbxThumbnail(item.path, item.maxDim, rgba, tw, th,
                                         &s_fbxThumbAbort);
            s_fbxThumbInFlight.fetch_sub(1);
            if (ok && tw > 0 && th > 0 && rgba.size() == (size_t)tw * th * 4) {
                // 磁盘缓存（AVIF 优先, JPEG 回退）— origW/origH 传 0（fbx 无
                // 分辨率概念; publishThumbReady 内部回填渲染尺寸, Lua 端按
                // 扩展名特判不显示假分辨率）
                {
                    std::string dir = item.path;
                    size_t slash = dir.find_last_of("/\\");
                    std::string parentDir = (slash != std::string::npos) ? dir.substr(0, slash) : ".";
                    std::string fn = (slash != std::string::npos) ? dir.substr(slash + 1) : dir;
                    // (#2608) 完整文件名(含扩展名), 与读取端键一致
                    for (auto& c : fn)
                        if (c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') c = '_';
                    std::string cDir = parentDir + "\\.fcc_cache";
                    std::string cPath = cDir + "\\" + fn + ".jpg";
                    fccEnsureHiddenDir(utf8ToPath(cDir));
                    thumbCacheEncodeWrite(cPath, rgba.data(), tw, th);
                }
                publishThumbReady(item.path, std::move(rgba), tw, th, 0, 0, -1.0);
            } else {
                publishThumbFailed(item.path);
            }
            continue;
        }
        // Decode thumbnail at small size
        // (#2790) .fcc/.ora 缩略图需 CPU 效果链起效(调光调色/滤镜/美颜+范围链接)
        PixelData pd = decodeFileDownsampled(item.path, item.maxDim, true);
        if (!pd.pixels || pd.w <= 0 || pd.h <= 0) {
            publishThumbFailed(item.path);
            continue;
        }
        size_t sz = (size_t)pd.w * pd.h * 4;
        std::vector<uint8_t> buf(pd.pixels->data(), pd.pixels->data() + sz);
        // (#15378) 加密fcc探测(缩略图口径: 1=占位图/2=排除加密层) — 与落盘判定共用
        const int encFcc = thumbguard::fccEncKind(item.path);
        // (#13677/#13686) sidecar(.fcc_cache/{文件名}.fcc.json)里未起效的显示状态必须在
        // 预览条缩略图起效 — adjust(全图作用域，模糊按缩略比例折算) + rotation(顺时针)
        // + flipH，与 --gen-thumb/看图侧同语义
        // (#15378) 整档加密占位图(图标+锁)不适用视觉状态: 免调色/旋转扭曲占位画面
        fxcpu::SidecarVisual vis;
        if (encFcc != 1 && fxcpu::sidecarVisualState(item.path, vis)) {
            int origW = pd.origW > 0 ? pd.origW : pd.w;
            float sc = (origW > 0 && pd.w < origW) ? (float)pd.w / (float)origW : 1.f;
            if (sc > 0.f && sc < 1.f) vis.adj.br *= sc;
            if (vis.adj.any()) {
                std::vector<uint8_t> eff(sz);
                fxcpu::applyEffectChain(buf.data(), eff.data(), pd.w, pd.h, vis.adj);
                buf = std::move(eff);
            }
            int rw = pd.w, rh = pd.h;
            if (fxcpu::rotateFlipRGBA(buf, rw, rh, vis.rotationDeg, vis.flipH)) {
                pd.w = rw;
                pd.h = rh;
            }
        }
        // (#2962) 插件格式(PDF 等)缩略图落盘: Explorer 无原生解码, .fcc_cache
        // miss 即派生主程序 --gen-thumb(独立进程装载插件宿主, 实测数百 ms/文件)。
        // 应用内预览条已按 maxDim 出图 → 写同一份 .jpg 缓存, shell 侧直接命中。
        // 只有物理条目/首页(#p0)能代表整个文件; 后续页属文档内部内容不得写入。
        {
            std::string base = item.path;
            size_t dot = base.find_last_of('.');
            size_t hp = (dot != std::string::npos) ? base.find("#p", dot) : std::string::npos;
            int page = (hp != std::string::npos) ? atoi(base.c_str() + hp + 2) : -1;
            if (page <= 0) {
                std::string phys = (hp != std::string::npos) ? base.substr(0, hp) : base;
                // (#15378风主令) 加密fcc缩略图落盘: GPU采集链被加密guard拒绝,
                // .fcc_cache 只能由本线程/--gen-thumb 产出; 恒重建+touch失效
                // 重取(旧版缓存可能含解密内容, 自愈), Explorer(app存活3s等待
                // 窗)与系统缩略图共用。多页仅首页代表整个文件(同上规则)。
                if (encFcc != 0) {
                    if (!thumbgen::writeThumbCache(phys, buf.data(), pd.w, pd.h))
                        LOGW("[thumbWorker] (#15378) 加密fcc缩略图落盘失败: %s\n",
                                 phys.c_str());
                    else
                        LOGD("[thumbWorker] (#15378) 加密fcc缩略图落盘: %s (%dx%d)\n",
                                 phys.c_str(), pd.w, pd.h);
                }
                size_t sl = phys.find_last_of("/\\");
                std::string pDir = (sl != std::string::npos) ? phys.substr(0, sl) : ".";
                std::string fn = (sl != std::string::npos) ? phys.substr(sl + 1) : phys;
                std::string ext;
                size_t fd = fn.find_last_of('.');
                if (fd != std::string::npos) {
                    ext = fn.substr(fd);
                    for (auto& c : ext) c = (char)tolower((unsigned char)c);
                }
                if (!ext.empty() && isPluginImageFormat(ext)) {
                    for (auto& c : fn)
                        if (c == ':' || c == '*' || c == '?' || c == '"' || c == '<' ||
                            c == '>' || c == '|') c = '_';
                    std::string cDir = pDir + "\\.fcc_cache";
                    std::string cPath = cDir + "\\" + fn + ".jpg";
                    namespace fsf = std::filesystem;
                    std::error_code ec;
                    auto srcP = utf8ToPath(phys);
                    if (!thumbCacheFresh(utf8ToPath(cPath), srcP)) {
                        fccEnsureHiddenDir(utf8ToPath(cDir));
                        if (thumbCacheEncodeWrite(cPath, buf.data(), pd.w, pd.h))
                            LOGD("[thumbWorker] plugin thumb disk cache wrote: %s (%dx%d)\n",
                                     cPath.c_str(), pd.w, pd.h);
                    }
                }
            }
        }
        publishThumbReady(item.path, std::move(buf), pd.w, pd.h, pd.origW, pd.origH, -1.0);
    }
}

static void ensureThumbThread() {
    if (!s_thumbThreadRunning.load()) {
        s_thumbThreadRunning.store(true);
        s_fbxThumbAbort.store(false);  // 复位 FBX 加载中止标志
        s_thumbThreads.clear();
        for (int i = 0; i < THUMB_THREAD_COUNT; i++) {
            s_thumbThreads.emplace_back(thumbWorker);
        }
    }
}

static void cb_request_thumbnail_pri(const char* path, int maxDim, int priority) {
    if (!path || !path[0]) return;
    // (#2797) 缓存/队列键统一规范化(正斜杠+ASCII小写): 请求源多样 — Lua
    // (get_file_path 正斜杠) / capture 链(saveToJson 原始反斜杠) / RPC…
    // 旧实现按原样字符串键, 跨源互认失败(publish 一条代, revision/poll/drop
    // 查另一格式键恒 miss) → 预览条不刷新。解码走文件系统(大小写/斜杠不敏感)。
    std::string spath = normThumbKey(path);
    if (maxDim <= 0) maxDim = 256;
    {
        std::lock_guard<std::mutex> lk(s_thumbMutex);
        auto it = s_thumbCache.find(spath);
        if (it != s_thumbCache.end()) {
            // failed 允许重试；ready/processing 跳过
            if (it->second.ready || it->second.processing) return;
            if (it->second.failed) s_thumbCache.erase(it);
        }
    }
    bool newlyEnqueued = false;
    {
        std::lock_guard<std::mutex> lk(s_thumbQueueMutex);
        newlyEnqueued = enqueueThumbReq(spath, maxDim, priority);
    }
    ensureThumbThread();
    // 仅在新条目入队时唤醒worker，避免每帧重复notify_all惊群效应
    if (newlyEnqueued) s_thumbCV.notify_all();
}
static void cb_request_thumbnail(const char* path, int maxDim) {
    cb_request_thumbnail_pri(path, maxDim, 0);
}

static void cb_drop_thumbnail(const char* path) {
    if (!path || !path[0]) return;
    std::string spath = normThumbKey(path);   // (#2797) 跨源键互认
    {
        std::lock_guard<std::mutex> lk(s_thumbMutex);
        s_thumbCache.erase(spath);
    }
    {
        std::lock_guard<std::mutex> lk(s_thumbQueueMutex);
        for (auto it = s_thumbQueue.begin(); it != s_thumbQueue.end(); ) {
            if (it->path == spath) it = s_thumbQueue.erase(it);
            else ++it;
        }
    }
}

// (#13677) 保存后强制更新应用内缩略图: 清缓存条目 + 重新入队解码生成
void pluginsDropThumbnailCache(const std::string& pathUtf8) {
    if (pathUtf8.empty()) return;
    cb_drop_thumbnail(pathUtf8.c_str());
    cb_request_thumbnail_pri(pathUtf8.c_str(), 256, 1);
}

// Grab current video frame using the same proven pipeline as saveVideoFrame():
// 1) renderer cached SW frame, 2) player triple-buffer peek, 3) renderToSW fallback.
// bufSizeInBytes: capacity of outBuf (caller must pass correct size).
// Returns false if frame doesn't fit in buffer.
static bool cb_grab_video_frame(uint8_t* outBuf, int* outW, int* outH) {
    if (!outBuf || !outW || !outH) return false;
    *outW = 0; *outH = 0;

    // 1) Renderer cached frame (works even when paused)
    extern bool getLastVideoSWFrame(const uint8_t** outPixels, int* outWidth, int* outHeight);
    const uint8_t* cached = nullptr;
    int cw = 0, ch = 0;
    if (getLastVideoSWFrame(&cached, &cw, &ch) && cached && cw > 0 && ch > 0) {
        size_t sz = (size_t)cw * ch * 4;
        memcpy(outBuf, cached, sz);
        *outW = cw; *outH = ch;
        return true;
    }

    // 2) Player triple-buffer peek
    std::vector<uint8_t> pixels;
    if (media::copyLatestSW(pixels, cw, ch) && cw > 0 && ch > 0) {
        size_t sz = (size_t)cw * ch * 4;
        memcpy(outBuf, pixels.data(), sz);
        *outW = cw; *outH = ch;
        return true;
    }

    // 3) renderToSW fallback
    if (!media::available()) return false;
    cw = media::frameW();
    ch = media::frameH();
    if (cw <= 0 || ch <= 0) return false;
    {
        size_t sz = (size_t)cw * ch * 4;
        // Caller buffer may be too small — allocate temp if needed
        std::vector<uint8_t> tmp(sz);
        if (media::renderToSW(tmp.data(), cw, ch)) {
            memcpy(outBuf, tmp.data(), sz);
            *outW = cw; *outH = ch;
            return true;
        }
    }
    return false;
}

static unsigned int cb_poll_thumbnail(const char* path, int* outW, int* outH,
                                       int* outOrigW, int* outOrigH,
                                       double* outDurationSec) {
    if (outDurationSec) *outDurationSec = -1.0;
    if (!path || !path[0]) return 0;
    std::string spath = normThumbKey(path);   // (#2797) one-shot取件键与publish键一致
    ThumbEntry entry;
    bool found = false;
    {
        std::lock_guard<std::mutex> lk(s_thumbMutex);
        auto it = s_thumbCache.find(spath);
        if (it == s_thumbCache.end()) return 0;
        if (!it->second.ready) return 0;
        entry = it->second;
        // Remove from cache (one-shot: caller uploads to GPU)
        s_thumbCache.erase(it);
        found = true;
    }
    if (!found || entry.pixels.empty()) return 0;
    if (outDurationSec) *outDurationSec = entry.durationSec;
    // (refine3#5) Lua worker 线程可调 → GPU 上传编组到主线程(纹理表安全)
    unsigned int tex = texCreateOnMainThread(entry.pixels.data(), entry.w, entry.h);
    if (outW) *outW = entry.w;
    if (outH) *outH = entry.h;
    if (outOrigW) *outOrigW = entry.origW;
    if (outOrigH) *outOrigH = entry.origH;
    return tex;
}

static void cb_free_thumbnail(unsigned int texId) {
    if (!texId) return;
    texDestroyOnMainThread(texId);   // (refine3#5) 插件线程可调→编组主线程
}

// (#2797 v47) 缩略图代际查询: poll_thumbnail 是 one-shot(取走即删内存
// 条目), Lua 侧 ready 条目无法感知像素换代(旋转/特效/封面重建后 publish
// 新一代)。返回就绪条目 readySeq(>0=有新货), 0=无。内部持锁, 任意线程。
static uint64_t cb_thumbnail_revision(const char* path) {
    if (!path || !path[0]) return 0;
    std::lock_guard<std::mutex> lk(s_thumbMutex);
    auto it = s_thumbCache.find(normThumbKey(path));   // (#2797) 跨源键互认
    if (it == s_thumbCache.end() || !it->second.ready) return 0;
    return it->second.readySeq;
}

// ---- v11: ImGui layout API ----
static bool cb_ui_begin_child(const char* id, float w, float h, int border) {
    return ImGui::BeginChild(id, ImVec2(w, h), border != 0);
}
static void cb_ui_end_child() { ImGui::EndChild(); }
static void cb_ui_push_style_color(int target, float r, float g, float b, float a) {
    ImGui::PushStyleColor(target, ImVec4(r, g, b, a));
}
static void cb_ui_pop_style_color(int n) { ImGui::PopStyleColor(n > 0 ? n : 1); }
static void cb_ui_set_cursor_pos(float x, float y) { ImGui::SetCursorPos(ImVec2(x, y)); }
static void cb_ui_get_cursor_pos(float* x, float* y) {
    ImVec2 p = ImGui::GetCursorPos();
    if (x) *x = p.x; if (y) *y = p.y;
}
static void cb_ui_calc_text_size(const char* text, float* outW, float* outH) {
    // 与所有兄弟UI函数(cb_ui_button/checkbox/slider/text)保持一致: 先做i18n翻译再测量。
    // 声浪/声场面板按此API计算宽度, 若不翻译则按中文key宽度布局、却渲染翻译后(英文更宽)的文本 → 英文溢出。
    // _(text)对非key的动态文本原样返回, 无副作用。
    ImVec2 s = ImGui::CalcTextSize(_(text));
    if (outW) *outW = s.x; if (outH) *outH = s.y;
}
static void cb_ui_set_scroll_here_y(float centerRatio) { ImGui::SetScrollHereY(centerRatio); }
static bool cb_ui_invisible_button(const char* id, float w, float h) {
    return ImGui::InvisibleButton(id, ImVec2(w, h));
}
static void cb_ui_draw_rect_filled(float x, float y, float w, float h, float r, float g, float b, float a) {
    // x,y are window-local coordinates — SAME system as SetCursorPos.
    // SetCursorPos(local) → CursorPos = window->Pos - scroll + local
    // (imgui.cpp:11661, NO WindowPadding in this formula)
    PluginHost::instance().notifyUIDrawActivity();   // v33
    ImVec2 winPos = ImGui::GetWindowPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    float sx = winPos.x + x - ImGui::GetScrollX();
    float sy = winPos.y + y - ImGui::GetScrollY();
    dl->AddRectFilled(
        ImVec2(sx, sy),
        ImVec2(sx + w, sy + h),
        IM_COL32((int)(r*255), (int)(g*255), (int)(b*255), (int)(a*255)));
}
static void cb_ui_draw_rect_gradient_v(float x, float y, float w, float h,
                                       float r, float g, float b, float aTop, float aBottom) {
    if (w <= 0.f || h <= 0.f) return;
    PluginHost::instance().notifyUIDrawActivity();   // v33
    ImVec2 winPos = ImGui::GetWindowPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    float sx = winPos.x + x - ImGui::GetScrollX();
    float sy = winPos.y + y - ImGui::GetScrollY();
    int R = (int)(r * 255.f), G = (int)(g * 255.f), B = (int)(b * 255.f);
    ImU32 colTop = IM_COL32(R, G, B, (int)(aTop * 255.f));
    ImU32 colBot = IM_COL32(R, G, B, (int)(aBottom * 255.f));
    // TL, TR, BR, BL — vertical fade
    dl->AddRectFilledMultiColor(
        ImVec2(sx, sy), ImVec2(sx + w, sy + h),
        colTop, colTop, colBot, colBot);
}
static float cb_ui_get_scroll_y() {
    return ImGui::GetScrollY();
}
static bool cb_ui_input_text(const char* id, char* buf, int bufSize, const char* hint) {
    ImGuiInputTextFlags flags = ImGuiInputTextFlags_None;
    if (hint && hint[0]) {
        // Use ImGui input text with hint via BeginChild trick — actually just use InputTextWithHint
        return ImGui::InputTextWithHint(id, hint, buf, bufSize, flags);
    }
    return ImGui::InputText(id, buf, bufSize, flags);
}

// ---- v12: Popup / context menu / item state ----
static void cb_ui_open_popup(const char* id) {
    ImGui::OpenPopup(id);
}
static bool cb_ui_begin_popup(const char* id) {
    return ImGui::BeginPopup(id);
}
static void cb_ui_end_popup() {
    ImGui::EndPopup();
}
static bool cb_ui_menu_item(const char* label, const char* shortcut, bool selected, bool enabled) {
    return ImGui::MenuItem(label, shortcut, selected, enabled);
}
static bool cb_ui_selectable(const char* label, bool selected) {
    return ImGui::Selectable(label, selected);
}
static bool cb_ui_combo(const char* label, int* current, const char* items_separated_by_zeros) {
    return ImGui::Combo(label, current, items_separated_by_zeros);
}
static bool cb_ui_is_item_hovered() {
    return ImGui::IsItemHovered();
}
static bool cb_ui_is_item_double_clicked() {
    // ImGui 1.92+ removed IsItemDoubleClicked. Use IsItemHovered + IsMouseDoubleClicked.
    return ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
}

// ---- v13: Style variables and context menu ----
static void cb_ui_push_style_var_float(int target, float val) {
    ImGui::PushStyleVar(target, val);
}
static void cb_ui_push_style_var_vec2(int target, float x, float y) {
    ImGui::PushStyleVar(target, ImVec2(x, y));
}
static void cb_ui_pop_style_var(int n) {
    if (n > 0) ImGui::PopStyleVar(n);
}
static bool cb_ui_begin_popup_context_item(const char* id) {
    return ImGui::BeginPopupContextItem(id);
}

// ---- v42: Submenu + file-list sort (#12470) ----
static bool cb_ui_begin_menu(const char* label, bool enabled) {
    return ImGui::BeginMenu(label, enabled);
}
static void cb_ui_end_menu() {
    ImGui::EndMenu();
}
static void cb_sort_file_list(int mode, int ascending) {
    g_viewer.images.setSortMode(mode, ascending != 0);
}
static void cb_get_file_sort_spec(int* outMode, int* outAscending) {
    if (outMode) *outMode = g_viewer.images.sortMode();
    if (outAscending) *outAscending = g_viewer.images.sortAscending() ? 1 : 0;
}

// ---- v43: 最近提交项右侧的矢量对勾 (#12470续) ----
// ImGui::RenderCheckMark 同款纯矢量绘制(与 MenuItem selected 勾一致),
// 不依赖字体字形 — 任意语言/字体环境渲染一致。画在最近项矩形右缘内侧,
// 垂直居中(菜单项内文字之后)。
static void cb_ui_draw_item_checkmark() {
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    ImVec2 bmin = ImGui::GetItemRectMin();
    ImVec2 bmax = ImGui::GetItemRectMax();
    float h = bmax.y - bmin.y;
    if (h <= 0.0f) return;
    float sz = ImMin(h * 0.55f, ImGui::GetFontSize() * 1.1f);
    // 右缘内收: 对勾整体落在项右端, 与文本留出间距
    ImVec2 pos(bmax.x - sz * 1.05f, (bmin.y + bmax.y) * 0.5f - sz * 0.45f);
    ImGui::RenderCheckMark(window->DrawList, pos,
                           ImGui::GetColorU32(ImGuiCol_Text), sz);
}

// ---- v14: i18n and mouse position ----
static const char* cb_tr(const char* key) {
    return I18n::instance().tr(key);
}
static void cb_ui_get_mouse_pos(float* x, float* y) {
    ImVec2 p = ImGui::GetMousePos();
    if (x) *x = p.x;
    if (y) *y = p.y;
}
static float cb_ui_get_mouse_wheel() {
    return ImGui::GetIO().MouseWheel;
}
static bool cb_ui_key_ctrl() {
    return ImGui::GetIO().KeyCtrl;
}
// ---- v44: Shift键态 (#12488 滚轮缩放1像素步进) ----
static bool cb_ui_key_shift() {
    return ImGui::GetIO().KeyShift;
}
// ---- v45: 主窗口句柄 (#2665 wid视频窗整合) ----
extern HWND g_hwnd;   // platform_win32.cpp 全局主窗口
static void* cb_get_main_hwnd() {
#ifdef _WIN32
    return (void*)g_hwnd;
#else
    return nullptr;
#endif
}
static bool cb_ui_mouse_down(int button) {
    if (button < 0 || button > 4) return false;
    return ImGui::GetIO().MouseDown[button];
}
static const char* cb_get_language() {
    // currentLanguageCode() 返回临时 std::string, 直接 .c_str() 是悬空
    // 指针(#2133: weather.lua geoLang 经 fcc.get_language 读到垃圾字节)
    // — 存 thread_local 稳定缓冲(多线程调用无数据竞争)。
    static thread_local std::string s_lang;
    s_lang = I18n::instance().currentLanguageCode();
    return s_lang.c_str();
}
static void cb_add_translation(const char* lang_code, const char* key, const char* value) {
    I18n::instance().setTranslation(lang_code, key, value);
}
static int cb_remove_file_from_list(const char* path) {
    if (!path || !path[0]) return 0;
    std::string spath(path);
    // Find index by source path
    int targetIdx = -1;
    for (int i = 0; i < (int)g_viewer.images.size(); i++) {
        if (g_viewer.images.source(i) == spath) { targetIdx = i; break; }
    }
    if (targetIdx < 0) return 0;
    // 删除当前项时清 currentSource，避免 showImage 因下标未变而跳过加载
    if (targetIdx == g_viewer.images.currentIndex()) {
        g_viewer.currentSource.clear();
        g_viewer.dimsLoaded = false;
    }
    int newIdx = g_viewer.images.removeAt(targetIdx);
    if (g_viewer.images.empty()) {
        g_viewer.shouldExit = true;  // no files left — exit program
        return 1;
    }
    // Deferred navigation: set absolute target index for main loop consumption.
    // removeAt already adjusted currentIndex to newIdx, but the displayed image
    // hasn't changed yet. We need showImage(newIdx) to load the new current image.
    g_viewer.deferredNavigateAbs.store(newIdx, std::memory_order_relaxed);
    wake::notify();   // 序14/16: 异线程导航投递 → 休眠门即时醒消费
    return 0;
}

// v23: 运行期向文件列表添加单个媒体文件（编辑器「另存为」新文件 → 预览条）。
// 与 cb_remove_file_from_list 同线程（主线程 Lua on_render 回调内）调用；
// ImageList::addFile 内部完成校验/去重/逻辑重排，并保持当前项不变。
static bool cb_add_file_to_list(const char* path) {
    if (!path || !path[0]) return false;
    return g_viewer.images.addFile(utf8ToPath(std::string(path)));
}

// ---- v3: plugin interop ----
static const void* cb_find_plugin_funcs(int category) {
    auto* p = PluginHost::instance().findByCategory((FccPluginCategory)category);
    if (!p || !p->api) return nullptr;
    return p->api->funcs;
}
static const char* cb_get_plugin_name(int category) {
    auto* p = PluginHost::instance().findByCategory((FccPluginCategory)category);
    if (!p) return nullptr;
    return p->name.c_str();
}
static const uint8_t* cb_get_original_pixels(int* w, int* h) {
    auto& v = g_viewer;
    std::lock_guard<std::mutex> lk(g_pixelMutex);
    auto it = g_pixelCache.find(v.currentSource);
    if (it == g_pixelCache.end() || !it->second.pixels) return nullptr;
    if (w) *w = it->second.w;
    if (h) *h = it->second.h;
    return it->second.pixels->data();
}
static void cb_set_busy_state(const char* name, bool enabled) {
#ifdef _WIN32
    // 通过窗口属性实现进程间可见的忙碌状态
    // 单实例检测(killExistingInstance)检查 fcc_plugin_busy 属性跳过杀进程
    extern HWND g_hwnd;
    if (!g_hwnd) return;
    if (enabled) {
        SetPropW(g_hwnd, L"fcc_plugin_busy", (HANDLE)1);
        LOGD("[Plugin] busy state ON: %s\n", name ? name : "?");
    } else {
        RemovePropW(g_hwnd, L"fcc_plugin_busy");
        LOGD("[Plugin] busy state OFF: %s\n", name ? name : "?");
    }
#endif
}

// ============================================================================
// v4 Host API callback implementations
// ============================================================================

// ---- Command line access ----
static int cb_get_argc() {
    return PluginHost::instance().getArgc();
}
static const char* cb_get_argv(int index) {
    return PluginHost::instance().getArgv(index);
}
static bool cb_has_arg(const char* name) {
    return PluginHost::instance().hasArg(name);
}
static const char* cb_get_arg_value(const char* key) {
    return PluginHost::instance().getArgValue(key);
}

// ---- File format registration ----
static bool cb_register_format(const char* ext, int category) {
    if (!ext || !ext[0]) return false;
    PluginHost::instance().registerExtension(ext);
    LOGD("[Plugin] Registered format: %s (cat=%d)\n", ext, category);
    return true;
}
// v48 (#2940): 插件格式系统默认关联声明 — 主体侧走勾选同链(含UserChoice+
// Hash), 「自动」开关/用户意愿门控内聚在 registerPluginFormatSystemDefault;
// ext 由插件传入, 主体零格式知识。返回值见 fcc_plugin_api.h v48 注释。
static int cb_register_system_association(const char* ext) {
    if (!ext || !ext[0]) return 0;
    return registerPluginFormatSystemDefault(ext);
}
static int cb_get_registered_formats(char* outBuf, int bufSize) {
    if (!outBuf || bufSize <= 0) return 0;
    std::string result;
    for (auto& ext : PluginHost::instance().registeredExtensions()) {
        if ((int)(result.size() + ext.size() + 2) >= bufSize) break;
        result += ext + ";";
    }
    strncpy_s(outBuf, (size_t)bufSize, result.c_str(), _TRUNCATE);
    return (int)result.size();
}
static bool cb_is_format_supported(const char* ext) {
    if (!ext) return false;
    return PluginHost::instance().isExtensionSupported(ext);
}

// ---- Video control panel access ----
extern bool renderVideoControlPanel();  // forward declare
extern bool videoControlPanelVisible();
extern void videoControlPanelRect(float& x, float& y, float& w, float& h);

static void cb_video_panel_show(bool show) {
    // Force panel visibility state — actual panel auto-shows on hover
    // This sets a flag that the panel checks
    // For now, trigger via viewer state
    g_viewer.needsUpdate = true;
}
static bool cb_video_panel_is_visible() {
    return videoControlPanelVisible();
}
static void cb_video_panel_get_rect(float* x, float* y, float* w, float* h) {
    float rx, ry, rw, rh;
    videoControlPanelRect(rx, ry, rw, rh);
    if (x) *x = rx; if (y) *y = ry; if (w) *w = rw; if (h) *h = rh;
}
static void cb_image_get_rect(float* x, float* y, float* w, float* h) {
    // (#2665风主令修正) 任意角AABB口径(displayQuadAABB): 90°整数倍时=swap矩形
    // (与旧值一致), 任意角时=旋转后内容包围盒 — wid直通任意角旋转的vid窗矩形
    // 联动基础(旧isRotated90仅90°倍数, 任意角返回未旋转矩形=裁切狗屎已废弃)
    float ax = 0, ay = 0, aw = 0, ah = 0;
    g_viewer.displayQuadAABB(ax, ay, aw, ah);
    if (x) *x = ax;
    if (y) *y = ay;
    if (w) *w = aw;
    if (h) *h = ah;
}
static void cb_video_set_speed(double speed) {
    media::setSpeed(speed);
}
static double cb_video_get_speed() {
    return media::speed();
}
static void cb_video_set_loop(bool loop) {
    media::setLoop(loop);
}
static bool cb_video_get_loop() {
    return media::loop();
}
static void cb_video_set_paused(bool paused) {
    media::setPaused(paused);
}
static bool cb_video_is_paused() {
    return media::isPaused();
}
static void cb_video_frame_step(bool forward) {
    media::frameStep(forward);
}
static void cb_video_get_frame_size(int* w, int* h) {
    if (w) *w = media::frameW();
    if (h) *h = media::frameH();
}
static int cb_video_track_count() {
    return (int)media::getTracks().size();
}
static bool cb_video_track_info(int idx, char* type, int type_sz, int* id,
                                char* title, int title_sz, char* lang, int lang_sz, bool* selected) {
    auto tracks = media::getTracks();
    if (idx < 0 || idx >= (int)tracks.size()) return false;
    auto& t = tracks[idx];
    if (type && type_sz > 0) { strncpy_s(type, (size_t)type_sz, t.type, _TRUNCATE); }
    if (id) *id = t.id;
    if (title && title_sz > 0) { strncpy_s(title, (size_t)title_sz, t.title, _TRUNCATE); }
    if (lang && lang_sz > 0) { strncpy_s(lang, (size_t)lang_sz, t.lang, _TRUNCATE); }
    if (selected) *selected = t.selected;
    return true;
}
static void cb_video_set_sid(int id) { media::setSid(id); }
static int cb_video_get_sid() { return media::getSid(); }
static void cb_video_set_aid(int id) { media::setAid(id); }
static int cb_video_get_aid() { return media::getAid(); }
static const char* cb_video_tracks_json() {
    static std::string json;
    auto tracks = media::getTracks();
    json = "[";
    for (size_t i = 0; i < tracks.size(); i++) {
        auto& t = tracks[i];
        char buf[256];
        snprintf(buf, sizeof(buf),
            "%s{\"type\":\"%s\",\"id\":%d,\"title\":\"%s\",\"lang\":\"%s\",\"selected\":%s}",
            i > 0 ? "," : "",
            t.type, t.id, t.title, t.lang, t.selected ? "true" : "false");
        json += buf;
    }
    json += "]";
    return json.c_str();
}

// ---- Display content control ----
static bool cb_set_display_override(const uint8_t* rgba, int w, int h) {
    return PluginHost::instance().setDisplayOverride(rgba, w, h);
}
// v25: push pixels + source path; host decides presentation (animation etc.)
static bool cb_set_display_override_src(const uint8_t* rgba, int w, int h,
                                        const char* sourcePath) {
    return PluginHost::instance().setDisplayOverrideSrc(rgba, w, h, sourcePath);
}
static void cb_clear_display_override() {
    PluginHost::instance().clearDisplayOverride();
}
static bool cb_is_display_overridden() {
    return PluginHost::instance().isDisplayOverridden();
}
static void cb_invalidate_video_texture() {
    // Reset music cover state so renderVideoFrame re-renders the mpv cover
    extern void invalidateMusicCoverTexture();
    invalidateMusicCoverTexture();
    g_viewer.needsUpdate = true;
}
// DX11 texture creation — declarations already at top of file
static unsigned int cb_create_dx11_texture(const uint8_t* rgba, int w, int h) {
    return texCreateOnMainThread(rgba, w, h);   // (refine3#5) 编组主线程
}
static void cb_destroy_texture(unsigned int handle) {
    texDestroyOnMainThread(handle);   // (refine3#5) 编组主线程
}
static void cb_set_display_texture(unsigned int handle, int w, int h) {
    PluginHost::instance().setDisplayTextureHandle(handle, w, h);
}
static void cb_get_dx11_device(void** device, void** context) {
    if (device) *device = (void*)g_dx11.device;
    if (context) *context = (void*)g_dx11.context;
}
extern "C" uint64_t dx11CopyIssued();
extern "C" uint64_t dx11CopyCompleted();
static uint64_t cb_dx11_copy_issued() {
    return dx11CopyIssued();
}
static uint64_t cb_dx11_copy_completed() {
    return dx11CopyCompleted();
}

// ---- Physics system access ----
extern float g_sbGravity;
extern float g_sbMass;
extern float g_sbDamping;
extern float g_sbStiffness;
extern float g_sbSpringK;
extern int g_physDiv;
extern int g_particleCount;
extern float* g_physPositions;
extern float* g_physVelocities;
// These are defined in softbody.cpp — provide weak fallbacks
static void cb_physics_set_enabled(bool enabled) {
    g_config.sbEnabled = enabled;
}
static bool cb_physics_is_enabled() {
    return g_config.sbEnabled;
}
static void cb_physics_get_params(float* gravity, float* mass, float* damping,
                                   float* stiffness, float* springK) {
    if (gravity) *gravity = g_config.sbGravity;
    if (mass) *mass = g_config.sbMass;
    if (damping) *damping = g_config.sbDamping;
    if (stiffness) *stiffness = g_config.sbStiffness;
    if (springK) *springK = g_config.sbSpringK;
}
static void cb_physics_set_params(float gravity, float mass, float damping,
                                   float stiffness, float springK) {
    g_config.sbGravity = gravity;
    g_config.sbMass = mass;
    g_config.sbDamping = damping;
    g_config.sbStiffness = stiffness;
    g_config.sbSpringK = springK;
}
static int cb_physics_get_mesh_divisions() {
    extern SoftBodyDeformer g_softbody;
    extern std::recursive_mutex g_sbDataMutex; // lua worker线程API, 与主线程update互斥
    std::lock_guard<std::recursive_mutex> lk(g_sbDataMutex);
    return g_softbody.physDiv;
}
static bool cb_physics_has_curves() {
    return hasSoftbodyCurves(g_overlay.currentCurves());
}
static bool cb_physics_has_airwave_settings() {
    auto it = g_overlay.imagePhysics.find(g_overlay.currentImage);
    return it != g_overlay.imagePhysics.end() && it->second.airwaveActive;
}
static int cb_physics_get_particle_count() {
    extern SoftBodyDeformer g_softbody;
    extern std::recursive_mutex g_sbDataMutex; // lua worker线程API, 与主线程update互斥
    std::lock_guard<std::recursive_mutex> lk(g_sbDataMutex);
    return g_softbody.particleCount;
}
static const float* cb_physics_get_positions() {
    extern SoftBodyDeformer g_softbody;
    extern std::recursive_mutex g_sbDataMutex;
    // lua worker线程调用: 原样返回内部裸指针会在锁外被lua memcpy(VM崩溃风暴
    // 根修) — 改锁内快照(static缓冲仅本函数单线程访问=lua worker独占)。
    // memcpy from &particles[0].px — 逐字节保持原语义(含SBParticle stride怪癖)。
    static std::vector<float> snap;
    std::lock_guard<std::recursive_mutex> lk(g_sbDataMutex);
    if (g_softbody.particles.empty()) return nullptr;
    size_t bytes = g_softbody.particles.size() * 2 * sizeof(float);
    snap.resize(bytes / sizeof(float));
    memcpy(snap.data(), &g_softbody.particles[0].px, bytes); // 源区间⊂storage(size≥bytes) ✓
    return snap.data();
}
static const float* cb_physics_get_velocities() {
    // Velocities are computed from Verlet: v = (pos - prev) / dt
    // Not directly stored, return nullptr for now
    return nullptr;
}
static void cb_physics_apply_force(int idx, float fx, float fy) {
    extern SoftBodyDeformer g_softbody;
    extern std::recursive_mutex g_sbDataMutex; // lua worker线程API, 与主线程update互斥
    std::lock_guard<std::recursive_mutex> lk(g_sbDataMutex);
    if (idx < 0 || idx >= (int)g_softbody.particles.size()) return;
    // Approximate: apply as position offset scaled by inverse mass
    auto& p = g_softbody.particles[idx];
    p.px += fx * p.invMass * 0.001f;
    p.py += fy * p.invMass * 0.001f;
}
static void cb_physics_apply_impulse(int idx, float ix, float iy) {
    extern SoftBodyDeformer g_softbody;
    extern std::recursive_mutex g_sbDataMutex; // lua worker线程API, 与主线程update互斥
    std::lock_guard<std::recursive_mutex> lk(g_sbDataMutex);
    if (idx < 0 || idx >= (int)g_softbody.particles.size()) return;
    auto& p = g_softbody.particles[idx];
    // Apply impulse as position change (Verlet integration)
    p.prevX -= ix * p.invMass;
    p.prevY -= iy * p.invMass;
}
static void cb_physics_poke(float u, float v, float strength) {
    extern SoftBodyDeformer g_softbody;
    g_softbody.poke(u, v, strength);
}
static void cb_physics_reset() {
    extern SoftBodyDeformer g_softbody;
    g_softbody.reset();
}
static void cb_physics_set_wind(bool enabled, float force, float direction, float duration) {
    g_config.windEnabled = enabled;
    // 同步运行时开关 — 只写config不生效
    setWindEnabled(enabled);
    if (force > 0) { g_config.windForceMin = force; g_config.windForceMax = force; }
    if (direction >= 0) g_config.windDirection = direction;
    if (duration > 0) g_config.windDuration = duration;
}
static float cb_physics_max_displacement() {
    extern SoftBodyDeformer g_softbody;
    return g_softbody.maxDisplacement();
}
// 第二参数=世界Z分量(画面深处, 3D风向语义#11550; 旧2D Y分量已废除恒0)
static void cb_physics_set_direct_wind(bool active, float forceX, float forceZ,
                                        float wavelength, float frequency) {
    setDirectWind(active, forceX, forceZ, wavelength, frequency);
}
static void cb_physics_set_cloth_override(bool override_enabled) {
    setClothOverride(override_enabled);
}
static void cb_physics_set_cloth_force_disable(bool disabled) {
    setClothForceDisable(disabled);
}
// 第二参数=世界Z分量(画面深处, 3D风向语义#11550)
static void cb_physics_set_cloth_wind(bool active, float forceX, float forceZ) {
    setClothWind(active, forceX, forceZ);
}
static void cb_set_bass_burst_drive(float intensity01, float remainSec) {
    PluginHost::instance().setBassBurstDrive(intensity01, remainSec);
}

// ---- SoundField impact callbacks ----
static void cb_soundfield_impact(float x, float y, float force) {
    PluginHost::instance().addSoundFieldImpact(x, y, force);
}
static int cb_soundfield_consume(float* outBuf, int bufSize) {
    auto impacts = PluginHost::instance().consumeSoundFieldImpacts();
    int n = (int)impacts.size();
    if (n > bufSize / 3) n = bufSize / 3;  // limit to buffer capacity
    for (int i = 0; i < n; i++) {
        outBuf[i * 3 + 0] = std::get<0>(impacts[i]);
        outBuf[i * 3 + 1] = std::get<1>(impacts[i]);
        outBuf[i * 3 + 2] = std::get<2>(impacts[i]);
    }
    return n;
}

// ---- File operations ----
#ifdef _WIN32
#include <commdlg.h>
#endif
static thread_local std::string s_fileDialogBuf;

#ifdef _WIN32
// Convert a UTF-8 multi-string (double-null-terminated) to a UTF-16 multi-string.
// Each \0-separated component is independently converted.
static std::wstring utf8MultiToWide(const char* utf8Multi) {
    if (!utf8Multi || utf8Multi[0] == 0) return std::wstring(1, L'\0');
    std::wstring result;
    const char* p = utf8Multi;
    while (*p) {
        size_t segLen = strlen(p);
        int wlen = MultiByteToWideChar(CP_UTF8, 0, p, (int)segLen, nullptr, 0);
        std::wstring ws(wlen, 0);
        MultiByteToWideChar(CP_UTF8, 0, p, (int)segLen, ws.data(), wlen);
        result += ws;
        result.push_back(L'\0');
        p += segLen + 1;  // skip past the null terminator
    }
    result.push_back(L'\0');  // final terminating null for the multi-string
    return result;
}

// UTF-8 ↔ UTF-16 单串转换由 str_convert.h 提供
#endif  // _WIN32

static const char* cb_file_save_dialog(const char* filter, const char* defaultName) {
#ifdef _WIN32
    // Use Wide (Unicode) API to correctly handle non-ASCII file names
    std::wstring filterW = utf8MultiToWide(filter ? filter : "All Files\0*.*\0");
    std::wstring defaultNameW = utf8ToWide(defaultName);
    // 初始目录=当前查看/编辑图片目录
    std::wstring initDirW = utf8ToWide(fileDialogInitialDir().c_str());

    wchar_t szFile[MAX_PATH] = L"";
    if (!defaultNameW.empty())
        wcsncpy_s(szFile, MAX_PATH, defaultNameW.c_str(), _TRUNCATE);

    OwnedDialogTopmostGuard topmostGuard;  // 对话框后主窗 band 被迁移则恢复
    OPENFILENAMEW ofn = {};
    ofn.lStructSize    = sizeof(ofn);
    ofn.hwndOwner      = g_hwnd;  // owner=主窗: 顶置模式下对话框共享topmost band不被主窗盖住(GetActiveWindow可能为NULL)
    ofn.lpstrFile      = szFile;
    ofn.nMaxFile       = MAX_PATH;
    ofn.lpstrFilter    = filterW.c_str();
    ofn.lpstrInitialDir = initDirW.empty() ? nullptr : initDirW.c_str();
    ofn.nFilterIndex   = 1;
    ofn.Flags          = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
    // 模态期间帧循环暂停: 守卫代打主线程心跳(防误报"卡死"; 非主线程调用no-op)
    watchdog::ModalDialogGuard modalGuard;
    if (GetSaveFileNameW(&ofn)) {
        s_fileDialogBuf = wideToUtf8(szFile);
        return s_fileDialogBuf.c_str();
    }
#endif
    return nullptr;
}
static const char* cb_file_open_dialog(const char* filter) {
#ifdef _WIN32
    // Use Wide (Unicode) API to correctly handle non-ASCII file names
    std::wstring filterW = utf8MultiToWide(filter ? filter : "All Files\0*.*\0");
    // 初始目录=当前查看/编辑图片目录
    std::wstring initDirW = utf8ToWide(fileDialogInitialDir().c_str());

    wchar_t szFile[MAX_PATH] = L"";

    OwnedDialogTopmostGuard topmostGuard;  // 对话框后主窗 band 被迁移则恢复
    OPENFILENAMEW ofn = {};
    ofn.lStructSize    = sizeof(ofn);
    ofn.hwndOwner      = g_hwnd;  // owner=主窗: 顶置模式下对话框共享topmost band不被主窗盖住(GetActiveWindow可能为NULL)
    ofn.lpstrFile      = szFile;
    ofn.nMaxFile       = MAX_PATH;
    ofn.lpstrFilter    = filterW.c_str();
    ofn.lpstrInitialDir = initDirW.empty() ? nullptr : initDirW.c_str();
    ofn.nFilterIndex   = 1;
    ofn.Flags          = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    // 模态期间帧循环暂停: 守卫代打主线程心跳(防误报"卡死"; 非主线程调用no-op)
    watchdog::ModalDialogGuard modalGuard;
    if (GetOpenFileNameW(&ofn)) {
        s_fileDialogBuf = wideToUtf8(szFile);
        return s_fileDialogBuf.c_str();
    }
#endif
    return nullptr;
}
static const char* cb_get_current_file_path() {
    return g_viewer.currentSource.c_str();
}
static void cb_navigate_file(int delta) {
    // Navigate to image at (currentIndex + delta) within the image list
    if (delta == 0) return;
    int n = (int)g_viewer.images.size();
    if (n == 0) return;
    // Use deferred navigation: store delta for main loop to process.
    // This avoids blocking the render thread with synchronous showImage
    // (which does loadTextureSync + physics rebuild, potentially 100-500ms).
    g_viewer.deferredNavigateDelta.store(delta, std::memory_order_relaxed);
    wake::notify();   // 序14/16: 异线程导航投递 → 休眠门即时醒消费
}
static void cb_navigate_to(int idx) {
    // Navigate to absolute file index using deferred navigation
    int n = (int)g_viewer.images.size();
    if (n == 0) return;
    // Wrap around
    while (idx < 0) idx += n;
    while (idx >= n) idx -= n;
    // 预览条点选：目标最高优先，同时踢 ±1，下一帧 showImage / ←→ 可 promote
    if (media::available() && idx >= 0 && idx < n) {
        auto kick = [&](int i) {
            if (i < 0 || i >= n) return;
            const auto& ent = g_viewer.images.entry(i);
            std::string ext = ent.path.extension().string();
            for (char& c : ext) c = (char)tolower((unsigned char)c);
            if (!ImageList::isVideoFile(ent.path) && !ImageList::isMusicFile(ent.path))
                return;
            double startTime = -1.0;
            const std::string& src = g_viewer.images.source(i);
            if (!ImageList::isMusicFile(ent.path)) {
                auto it = g_viewer.videoPositions.find(src);
                if (it != g_viewer.videoPositions.end())
                    startTime = it->second;
            }
            media::prefetch(src, startTime);
        };
        // push_front：后调用优先级更高 → 先 ±1，最后目标
        if (n > 1) {
            kick((idx - 1 + n) % n);
            kick((idx + 1) % n);
        }
        kick(idx);
    }
    g_viewer.deferredNavigateAbs.store(idx, std::memory_order_relaxed);
    wake::notify();   // 序14/16: 异线程导航投递 → 休眠门即时醒消费
}
static int cb_get_file_count() {
    return (int)g_viewer.images.size();
}
static int cb_get_current_file_index() {
    return g_viewer.images.currentIndex();
}

// ---- Clipboard ----
static bool cb_clipboard_copy_image(const uint8_t* rgba, int w, int h) {
    if (!rgba || w <= 0 || h <= 0) return false;
#ifdef _WIN32
    extern HWND g_hwnd;
    if (!g_hwnd) return false;
    if (!OpenClipboard(g_hwnd)) return false;
    EmptyClipboard();
    // Build DIB (BITMAPINFOHEADER + pixel data, BGRA bottom-up)
    int rowSize = ((w * 32 + 31) / 32) * 4; // aligned to 4 bytes
    size_t imgSize = (size_t)rowSize * h;
    size_t total = sizeof(BITMAPINFOHEADER) + imgSize;
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, total);
    if (!hMem) { CloseClipboard(); return false; }
    uint8_t* p = (uint8_t*)GlobalLock(hMem);
    BITMAPINFOHEADER* bih = (BITMAPINFOHEADER*)p;
    memset(bih, 0, sizeof(*bih));
    bih->biSize = sizeof(BITMAPINFOHEADER);
    bih->biWidth = w;
    bih->biHeight = h; // positive = bottom-up
    bih->biPlanes = 1;
    bih->biBitCount = 32;
    bih->biCompression = BI_RGB;
    bih->biSizeImage = (DWORD)imgSize;
    // Copy rows bottom-up, converting RGBA→BGRA
    uint8_t* dst = p + sizeof(BITMAPINFOHEADER);
    for (int y = h - 1; y >= 0; y--) {
        const uint8_t* srcRow = rgba + (size_t)y * w * 4;
        uint8_t* dstRow = dst + (size_t)(h - 1 - y) * rowSize;
        for (int x = 0; x < w; x++) {
            dstRow[x * 4 + 0] = srcRow[x * 4 + 2]; // B
            dstRow[x * 4 + 1] = srcRow[x * 4 + 1]; // G
            dstRow[x * 4 + 2] = srcRow[x * 4 + 0]; // R
            dstRow[x * 4 + 3] = srcRow[x * 4 + 3]; // A
        }
    }
    GlobalUnlock(hMem);
    SetClipboardData(CF_DIB, hMem);
    CloseClipboard();
    return true;
#else
    return false;
#endif
}
static void cb_clipboard_copy_text(const char* text) {
#ifdef _WIN32
    if (!text) return;
    extern HWND g_hwnd;
    if (!OpenClipboard(g_hwnd)) return;
    EmptyClipboard();
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, strlen(text) + 1);
    if (hMem) {
        char* p = (char*)GlobalLock(hMem);
        strcpy_s(p, strlen(text) + 1, text);
        GlobalUnlock(hMem);
        SetClipboardData(CF_TEXT, hMem);
    }
    CloseClipboard();
#endif
}
static const char* cb_clipboard_get_text() {
#ifdef _WIN32
    extern HWND g_hwnd;
    static std::string s_clipText;
    if (!OpenClipboard(g_hwnd)) return nullptr;
    HANDLE hData = GetClipboardData(CF_TEXT);
    if (hData) {
        char* pszText = (char*)GlobalLock(hData);
        if (pszText) {
            s_clipText = pszText;
            GlobalUnlock(hData);
            CloseClipboard();
            return s_clipText.c_str();
        }
    }
    CloseClipboard();
#endif
    return nullptr;
}

// Copy file to system clipboard (CF_HDROP + CF_UNICODETEXT) — reuses platform_win32 impl
static bool cb_clipboard_copy_file(const char* utf8Path) {
#ifdef _WIN32
    if (!utf8Path || !utf8Path[0]) return false;
    return copyFileToClipboard(std::string(utf8Path));
#else
    return false;
#endif
}

// ---- System info ----
static const char* cb_get_fcc_version() {
    return FCC_VERSION_STR;
}
static const char* cb_get_exe_dir() {
    static std::string s_exeDir;
    if (s_exeDir.empty()) {
#ifdef _WIN32
        wchar_t wpath[MAX_PATH];
        if (GetModuleFileNameW(nullptr, wpath, MAX_PATH) > 0) {
            fs::path exePath(wpath);
            s_exeDir = pathToUtf8(exePath.parent_path());
        }
#endif
    }
    return s_exeDir.c_str();
}
static const char* cb_get_config_dir() {
    return cb_get_exe_dir();  // Same as exe dir for now
}

// Factory resources: vfs (开发直读 res/ 或安装包 fpk/res.fpk)
static std::mutex g_embMu;
static std::map<std::string, std::vector<uint8_t>> g_embBuf;

static const uint8_t* embLoad(const std::string& key, const std::string& virt, int* out_size) {
    std::lock_guard<std::mutex> lk(g_embMu);
    auto it = g_embBuf.find(key);
    if (it == g_embBuf.end()) {
        std::vector<uint8_t> bytes;
        fpk::vfsRead(virt, bytes);
        it = g_embBuf.emplace(key, std::move(bytes)).first;
    }
    if (out_size) *out_size = (int)it->second.size();
    return it->second.empty() ? nullptr : it->second.data();
}

static const uint8_t* cb_get_embedded_resource(const char* name, int* out_size) {
    if (!name) { if (out_size) *out_size = 0; return nullptr; }
    if (strcmp(name, "fcc.jpg") == 0)
        return embLoad("fcc.jpg", "res/fcc.jpg", out_size);
    size_t nlen = strlen(name);
    bool fw = nlen > 4 && strcmp(name + nlen - 4, ".mp3") == 0;
    if (fw) {
        std::string n = name;
        std::string virt;
        if (n.rfind("firework/", 0) == 0)
            virt = "res/sounds/" + n;
        else
            virt = "res/sounds/firework/" + n;
        return embLoad(std::string("fw:") + n, virt, out_size);
    }
    if (out_size) *out_size = 0;
    return nullptr;
}

namespace fcc_embedded {
    const unsigned char* jpgData() {
        int n = 0;
        return embLoad("fcc.jpg", "res/fcc.jpg", &n);
    }
    size_t jpgSize() {
        int n = 0;
        embLoad("fcc.jpg", "res/fcc.jpg", &n);
        return (size_t)n;
    }
    const char* metaData() {
        int n = 0;
        const uint8_t* p = embLoad("fcc.meta", "res/.fcc_cache/fcc.jpg.fcc.json", &n);
        return (const char*)p;
    }
    size_t metaSize() {
        int n = 0;
        embLoad("fcc.meta", "res/.fcc_cache/fcc.jpg.fcc.json", &n);
        return (size_t)n;
    }
}

// ---- v5: Keybind registration callbacks ----
static void cb_keybind_register_action(const char* actionId, const char* label,
                                       const char* category,
                                       void (*callback)(const char*, void*),
                                       void* userdata) {
    PluginHost::instance().registerPluginKeybindAction(actionId, label, category,
                                                        callback, userdata);
}
static void cb_keybind_register_binding(const char* actionId, int inputType,
                                        int key, int mods, const char* display) {
    PluginHost::instance().registerPluginKeybindBinding(actionId, inputType,
                                                         key, mods, display);
}

// ---- v5: Music cover overlay sync ----
// (image_ops.h already included at top)
static void cb_sync_music_overlay() {
    syncMusicOverlayKey();
    g_viewer.needsUpdate = true;
}

// ---- v29: Lyrics rebuild request ----
// Thread-safe enqueue; main thread consumes via PluginHost::consumeRebuildLyrics().
// MusicLyrics state is NOT thread-safe → never call musicLyricsBuild here directly.
static std::mutex s_rebuildLyricsMutex;
static std::vector<std::string> s_rebuildLyricsQueue;
static void cb_rebuild_lyrics(const char* musicPath) {
    if (!musicPath || !musicPath[0]) return;
    {std::lock_guard<std::mutex> lk(s_rebuildLyricsMutex);
     s_rebuildLyricsQueue.push_back(musicPath);}
}

// ---- v30: Env 单例 + 通用 RPC (线程安全, 静态缓冲立即拷贝语义) ----
#include "../env.h"
#include "../fcc_rpc.h"
#include <nlohmann/json.hpp>

// ---- v46: Node/Entity 引擎通用 JSON RPC (refine-plan P0) ----
#include "../engine/engine_rpc.h"
static const char* cb_engine_rpc(const char* op, const char* jsonArgs) {
    if (!op) return nullptr;
    return engine::engineRpcDispatch(op, jsonArgs);
}

// ---- v49: 查看器条目快照 (#2923 多页格式预览条通用数据源) ----
// mainThreadSync 路由主线程读列表(条目变更均发生在主线程) → JSON →
// 调用线程 thread_local 缓冲(调用方立即拷贝)。
static const char* cb_get_viewer_entries() {
    std::string json = fcc::mainThreadSync<std::string>([] {
        int cur = 0;
        auto snap = g_viewer.images.snapshotEntries(&cur);
        nlohmann::json j;
        j["count"] = (int)snap.size();
        j["current"] = cur;
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& e : snap)
            arr.push_back({{"src", e.source}, {"page", e.page}});
        j["entries"] = arr;
        return j.dump();
    }, std::string());
    static thread_local std::string s_viewerEntriesBuf;
    s_viewerEntriesBuf = std::move(json);
    return s_viewerEntriesBuf.c_str();
}

static thread_local std::string s_envStrBuf;
static const char* cb_env_get_json(const char* name) {
    if (!name) return nullptr;
    try {
        nlohmann::json v;
        if (!Env::instance().getJson(name, v)) return nullptr;
        s_envStrBuf = v.dump();
        return s_envStrBuf.c_str();
    } catch (...) {
        return nullptr;
    }
}
static int cb_env_set_json(const char* name, const char* jsonVal) {
    if (!name || !jsonVal) return -1;
    try {
        nlohmann::json v = nlohmann::json::parse(jsonVal, nullptr, false);
        if (v.is_discarded()) return -2;
        return Env::instance().setJson(name, v) ? 0 : -3;
    } catch (...) {
        return -4;
    }
}
static const char* cb_env_list_json(const char* prefix) {
    try {
        auto arr = Env::instance().listJson(prefix ? prefix : "");
        s_envStrBuf = arr.dump();
        return s_envStrBuf.c_str();
    } catch (...) {
        return nullptr;
    }
}
static const char* cb_fcc_rpc(const char* domain, const char* op,
                              const char* jsonArgs) {
    return fccRpcDispatch(domain, op, jsonArgs);
}

// ---- v5: Music cover label persistence ----
#include "../curve.h"
#include "../image_save.h"
static bool cb_get_music_cover_label(const char* musicPath, char* buf, int bufSize) {
    if (!musicPath || !buf || bufSize <= 0) return false;
    std::string normPath = musicPath;
    for (auto& c : normPath) if (c == '\\') c = '/';
    auto it = g_overlay.musicCoverLabels.find(normPath);
    if (it == g_overlay.musicCoverLabels.end() || it->second.empty()) return false;
    strncpy_s(buf, (size_t)bufSize, it->second.c_str(), _TRUNCATE);
    return true;
}
static void cb_set_music_cover_label(const char* musicPath, const char* label) {
    if (!musicPath || !label) return;
    std::string normPath = musicPath;
    for (auto& c : normPath) if (c == '\\') c = '/';
    g_overlay.musicCoverLabels[normPath] = label;
    // Persist: saveToJson rewrites entire .fcc.json for the directory.
    // Use the overlay key path if current (includes cover label), to also persist rotation.
    // Otherwise save via the music path (falls to saveToJson for non-image files).
    g_overlay.saveToJson(normPath);
}

// 全局访问器: 供 curve.cpp 读取当前音乐内嵌封面的原始编码数据
// 通过插件API获取当前封面(EMBEDDED类型)的JPEG/PNG字节，用于读取内嵌线框元数据
namespace music_cover_meta {
    bool getRawData(const uint8_t** outData, size_t* outSize) {
        auto& ph = PluginHost::instance();
        auto* mpv = ph.mpv();
        auto* vh = ph.videoHandle();
        if (!mpv || !vh || !mpv->music_cover_raw_data) return false;
        const uint8_t* data = nullptr;
        int size = 0;
        if (mpv->music_cover_raw_data((VideoPluginHandle*)vh, &data, &size) && data && size > 0) {
            *outData = data;
            *outSize = (size_t)size;
            return true;
        }
        return false;
    }
}

// ---- v41: i18n自定义语种注册 (#2400, append-only) ----
// add_language/load_language_file: I18n互斥锁保护, 任意线程可调(与v14
// add_translation同模型); list返回JSON静态thread_local缓冲(同cb_get_language);
// set_language持久化属settings主线程域 → 经mainThreadSync执行。
static void cb_add_language(const char* code, const char* name) {
    if (!code || !code[0]) return;
    I18n::instance().addLanguage(code, name ? name : "");
}
static bool cb_load_language_file_json(const char* path_utf8, const char* lang_code) {
    if (!path_utf8 || !path_utf8[0]) return false;
    if (!cb_io_allowed(path_utf8, false)) return false;  // v54: json在白名单,防御性检查
    return I18n::instance().loadLanguageFile(path_utf8, lang_code ? lang_code : "");
}
static const char* cb_list_languages_json() {
    static thread_local std::string s_buf;
    nlohmann::json j = nlohmann::json::array();
    for (auto& p : I18n::instance().availableLanguages())
        j.push_back({{"code", p.first}, {"name", p.second}});
    s_buf = j.dump();
    return s_buf.c_str();
}
static bool cb_set_language(const char* code) {
    if (!code || !code[0]) return false;
    std::string sc(code);
    return fcc::mainThreadSync<bool>([sc] { return settingsSetLanguage(sc); }, false);
}

PluginHost& PluginHost::instance() {
    static PluginHost inst;
    return inst;
}

PluginHost::PluginHost() {
    buildHostApi();
}

PluginHost::~PluginHost() {
    unload();
}

void PluginHost::buildHostApi() {
    m_hostApi = std::make_unique<FccHostApi>();
    m_hostApi->version = FCC_PLUGIN_API_VERSION;
    // Set config path for runtime config saves
    m_hostApi->version = FCC_PLUGIN_API_VERSION;
    m_hostApi->config_get_int = cb_config_get_int;
    m_hostApi->config_get_float = cb_config_get_float;
    m_hostApi->config_get_bool = cb_config_get_bool;
    m_hostApi->config_set_float = cb_config_set_float;
    m_hostApi->config_set_float_runtime = cb_config_set_float_runtime;
    m_hostApi->config_set_int = cb_config_set_int;
    m_hostApi->config_set_bool = cb_config_set_bool;
    m_hostApi->viewer_get_scale = cb_viewer_get_scale;
    m_hostApi->viewer_set_scale = cb_viewer_set_scale;
    m_hostApi->viewer_set_scale_direct = cb_viewer_set_scale_direct;
    m_hostApi->viewer_get_offset_x = cb_viewer_get_offset_x;
    m_hostApi->viewer_get_offset_y = cb_viewer_get_offset_y;
    m_hostApi->viewer_set_offset = cb_viewer_set_offset;
    m_hostApi->viewer_set_dragging = cb_viewer_set_dragging;   // v50 (#2946)
    m_hostApi->viewer_inject_cursor = cb_viewer_inject_cursor; // v52 (#2946二轮取证)
    m_hostApi->viewer_drag_press = cb_viewer_drag_press;      // v53 (#2946二轮取证)
    m_hostApi->viewer_drag_move = cb_viewer_drag_move;        // v53 (#2946二轮取证)
    m_hostApi->viewer_drag_release = cb_viewer_drag_release;  // v53 (#2946二轮取证)
    m_hostApi->viewer_get_rotation = cb_viewer_get_rotation;
    m_hostApi->viewer_set_rotation = cb_viewer_set_rotation;
    m_hostApi->viewer_get_screen_size = cb_viewer_get_screen_size;
    m_hostApi->viewer_get_image_size = cb_viewer_get_image_size;
    m_hostApi->viewer_get_current_source = cb_viewer_get_current_source;
    m_hostApi->viewer_navigate = cb_viewer_navigate;
    m_hostApi->viewer_get_base_size = cb_viewer_get_base_size;
    m_hostApi->viewer_set_base_size = cb_viewer_set_base_size;
    m_hostApi->viewer_get_music_fullscreen = cb_viewer_get_music_fullscreen;
    m_hostApi->viewer_set_music_fullscreen = cb_viewer_set_music_fullscreen;
    m_hostApi->viewer_get_is_music = cb_viewer_get_is_music;
    m_hostApi->get_texture_pixels = cb_get_texture_pixels;
    m_hostApi->upload_texture = cb_upload_texture;
    m_hostApi->free_texture = cb_free_texture;
    m_hostApi->get_render_fbo = cb_get_render_fbo;
    m_hostApi->get_fbo_size = cb_get_fbo_size;
    m_hostApi->video_play = cb_video_play;
    m_hostApi->video_pause = cb_video_pause;
    m_hostApi->video_resume = cb_video_resume;
    m_hostApi->video_seek = cb_video_seek;
    m_hostApi->video_position = cb_video_position;
    m_hostApi->video_duration = cb_video_duration;
    m_hostApi->video_set_volume = cb_video_set_volume;
    m_hostApi->softbody_poke = cb_softbody_poke;
    m_hostApi->softbody_reset = cb_softbody_reset;
    m_hostApi->softbody_set_enabled = cb_softbody_set_enabled;
    m_hostApi->ui_register_menu = cb_ui_register_menu;
    m_hostApi->ui_set_menu_after = cb_ui_set_menu_after;
    m_hostApi->ui_set_menu_visible = cb_ui_set_menu_visible;
    m_hostApi->ui_show_toast = cb_ui_show_toast;
    m_hostApi->ui_register_draw = cb_ui_register_draw;
    m_hostApi->ui_draw_set_active = cb_ui_draw_set_active;
    // v34: 扩展RPC域桥注册器(lua插件自注册RPC域)
    m_hostApi->rpc_register_ext_bridge = cb_rpc_register_ext_bridge;
    // v37: 多插件RPC域注册(plugin.list/rpc_domains/call数据源)
    m_hostApi->rpc_register_domains = cb_rpc_register_domains;
    // v35: lua worker RPC调用者标记(lua插件l_rpc入口调用)
    m_hostApi->mark_rpc_caller_lua_worker = cb_mark_rpc_caller_lua_worker;
    // v36: GPU驱动初始化串行锁桥(视频插件GL创建入锁与粒子worker排队)
    m_hostApi->gpu_init_lock_acquire = cb_gpu_init_lock_acquire;
    m_hostApi->gpu_init_lock_release = cb_gpu_init_lock_release;
    m_hostApi->gl_window_phase_wait = cb_gl_window_phase_wait;
    m_hostApi->gl_storm_begin = cb_gl_storm_begin;
    m_hostApi->gl_storm_end = cb_gl_storm_end;
    // v38: 看门狗心跳桥(#9707/#9710 — 插件线程经宿主relaxed原子心跳)
    m_hostApi->watchdog_register = cb_watchdog_register;
    m_hostApi->watchdog_beat = cb_watchdog_beat;
    m_hostApi->watchdog_unregister = cb_watchdog_unregister;
    m_hostApi->watchdog_set_timeout = cb_watchdog_set_timeout;
    // v39: 上采样/抗锯齿器挂载(#2100 DLSS插件 — Present路径sceneTex→backbuffer)
    m_hostApi->register_upscaler = cb_register_upscaler;
    // v40: 输入状态查询(#10830 — 键盘/鼠标单键电平)
    m_hostApi->key_down = cb_key_down;
    m_hostApi->mouse_down = cb_mouse_down;
    // v41 — i18n自定义语种注册 (#2400, append-only)
    m_hostApi->add_language = cb_add_language;
    m_hostApi->load_language_file_json = cb_load_language_file_json;
    m_hostApi->list_languages_json = cb_list_languages_json;
    m_hostApi->set_language = cb_set_language;
    m_hostApi->input_register = cb_input_register;
    m_hostApi->input_inject_key = cb_input_inject_key;
    m_hostApi->input_inject_mouse = cb_input_inject_mouse;
    m_hostApi->input_inject_wheel = cb_input_inject_wheel;
    m_hostApi->log = cb_log;
    m_hostApi->window_set_always_on_top = cb_window_set_always_on_top;
    m_hostApi->window_set_opacity = cb_window_set_opacity;
    m_hostApi->window_invalidate = cb_window_invalidate;

    // v55: 系统托盘 + 桌面快捷方式 (#3415, append-only)
    m_hostApi->tray_show = cb_tray_show;
    m_hostApi->tray_hide = cb_tray_hide;
    m_hostApi->tray_set_icon = cb_tray_set_icon;
    m_hostApi->tray_is_active = cb_tray_is_active;
    m_hostApi->tray_menu_add = cb_tray_menu_add;
    m_hostApi->tray_menu_separator = cb_tray_menu_separator;
    m_hostApi->tray_menu_clear = cb_tray_menu_clear;
    m_hostApi->tray_set_hover_events = cb_tray_set_hover_events;
    m_hostApi->desktop_shortcut_create = cb_desktop_shortcut_create;
    m_hostApi->autostart_set = cb_autostart_set;
    m_hostApi->autostart_is_registered = cb_autostart_is_registered;
    m_hostApi->set_cursor_hidden = cb_set_cursor_hidden;
    m_hostApi->cursor_is_hidden = cb_cursor_is_hidden;

    // v2 UI drawing callbacks
    m_hostApi->ui_begin = cb_ui_begin;
    m_hostApi->ui_end = cb_ui_end;
    m_hostApi->ui_text = cb_ui_text;
    m_hostApi->ui_text_colored = cb_ui_text_colored;
    m_hostApi->ui_button = cb_ui_button;
    m_hostApi->ui_separator = cb_ui_separator;
    m_hostApi->ui_progress = cb_ui_progress;
    m_hostApi->ui_checkbox = cb_ui_checkbox;
    m_hostApi->ui_slider_float = cb_ui_slider_float;
    m_hostApi->ui_slider_int = cb_ui_slider_int;
    m_hostApi->ui_get_time = cb_ui_get_time;
    m_hostApi->ui_plot_lines = cb_ui_plot_lines;
    m_hostApi->ui_same_line = cb_ui_same_line;
    m_hostApi->ui_get_window_pos = cb_ui_get_window_pos;
    m_hostApi->ui_get_window_size = cb_ui_get_window_size;
    m_hostApi->ui_set_window_pos = cb_ui_set_window_pos;
    m_hostApi->ui_is_window_hovered = cb_ui_is_window_hovered;
    m_hostApi->ui_image = cb_ui_image;
    m_hostApi->ui_image_button = cb_ui_image_button;

    // v3 plugin interop
    m_hostApi->find_plugin_funcs = cb_find_plugin_funcs;
    m_hostApi->get_plugin_name = cb_get_plugin_name;
    m_hostApi->get_original_pixels = cb_get_original_pixels;
    m_hostApi->set_busy_state = cb_set_busy_state;

    // v4 additions — command line
    m_hostApi->get_argc = cb_get_argc;
    m_hostApi->get_argv = cb_get_argv;
    m_hostApi->has_arg = cb_has_arg;
    m_hostApi->get_arg_value = cb_get_arg_value;

    // v4 — file format registration
    m_hostApi->register_format = cb_register_format;
    m_hostApi->get_registered_formats = cb_get_registered_formats;
    m_hostApi->is_format_supported = cb_is_format_supported;

    // v4 — video control panel
    m_hostApi->video_panel_show = cb_video_panel_show;
    m_hostApi->video_panel_is_visible = cb_video_panel_is_visible;
    m_hostApi->video_panel_get_rect = cb_video_panel_get_rect;
    m_hostApi->image_get_rect = cb_image_get_rect;
    m_hostApi->video_set_speed = cb_video_set_speed;
    m_hostApi->video_get_speed = cb_video_get_speed;
    m_hostApi->video_set_loop = cb_video_set_loop;
    m_hostApi->video_get_loop = cb_video_get_loop;
    m_hostApi->video_set_paused = cb_video_set_paused;
    m_hostApi->video_is_paused = cb_video_is_paused;
    m_hostApi->video_frame_step = cb_video_frame_step;
    m_hostApi->video_get_frame_size = cb_video_get_frame_size;
    m_hostApi->video_track_count = cb_video_track_count;
    m_hostApi->video_track_info = cb_video_track_info;
    m_hostApi->video_set_sid = cb_video_set_sid;
    m_hostApi->video_get_sid = cb_video_get_sid;
    m_hostApi->video_set_aid = cb_video_set_aid;
    m_hostApi->video_get_aid = cb_video_get_aid;
    m_hostApi->video_tracks_json = cb_video_tracks_json;

    // v4 — display content control
    m_hostApi->set_display_override = cb_set_display_override;
    m_hostApi->clear_display_override = cb_clear_display_override;
    m_hostApi->is_display_overridden = cb_is_display_overridden;
    m_hostApi->invalidate_video_texture = cb_invalidate_video_texture;
    m_hostApi->create_dx11_texture = cb_create_dx11_texture;
    m_hostApi->destroy_texture = cb_destroy_texture;
    m_hostApi->set_display_texture = cb_set_display_texture;
    m_hostApi->get_dx11_device = cb_get_dx11_device;
    m_hostApi->dx11_copy_issued = cb_dx11_copy_issued;
    m_hostApi->dx11_copy_completed = cb_dx11_copy_completed;

    // v4 — physics system
    m_hostApi->physics_set_enabled = cb_physics_set_enabled;
    m_hostApi->physics_is_enabled = cb_physics_is_enabled;
    m_hostApi->physics_get_params = cb_physics_get_params;
    m_hostApi->physics_set_params = cb_physics_set_params;
    m_hostApi->physics_get_mesh_divisions = cb_physics_get_mesh_divisions;
    m_hostApi->physics_get_particle_count = cb_physics_get_particle_count;
    m_hostApi->physics_get_positions = cb_physics_get_positions;
    m_hostApi->physics_get_velocities = cb_physics_get_velocities;
    m_hostApi->physics_apply_force = cb_physics_apply_force;
    m_hostApi->physics_apply_impulse = cb_physics_apply_impulse;
    m_hostApi->physics_poke = cb_physics_poke;
    m_hostApi->physics_reset = cb_physics_reset;
    m_hostApi->physics_set_wind = cb_physics_set_wind;
    m_hostApi->physics_max_displacement = cb_physics_max_displacement;
    m_hostApi->physics_set_direct_wind = cb_physics_set_direct_wind;
    m_hostApi->physics_set_cloth_override = cb_physics_set_cloth_override;
    m_hostApi->physics_set_cloth_force_disable = cb_physics_set_cloth_force_disable;
    m_hostApi->physics_set_cloth_wind = cb_physics_set_cloth_wind;
    m_hostApi->physics_has_curves = cb_physics_has_curves;
    m_hostApi->physics_has_airwave_settings = cb_physics_has_airwave_settings;

    // v4 — file operations
    m_hostApi->file_save_dialog = cb_file_save_dialog;
    m_hostApi->file_open_dialog = cb_file_open_dialog;
    m_hostApi->get_current_file_path = cb_get_current_file_path;
    m_hostApi->navigate_file = cb_navigate_file;
    m_hostApi->navigate_to = cb_navigate_to;
    m_hostApi->get_file_count = cb_get_file_count;
    m_hostApi->get_current_file_index = cb_get_current_file_index;

    // v4 — clipboard
    m_hostApi->clipboard_copy_image = cb_clipboard_copy_image;
    m_hostApi->clipboard_copy_text = cb_clipboard_copy_text;
    m_hostApi->clipboard_get_text = cb_clipboard_get_text;

    // v4 — system info
    m_hostApi->get_fcc_version = cb_get_fcc_version;
    m_hostApi->get_exe_dir = cb_get_exe_dir;
    m_hostApi->get_config_dir = cb_get_config_dir;
    m_hostApi->get_embedded_resource = cb_get_embedded_resource;

    // v5 — keybind registration
    m_hostApi->keybind_register_action = cb_keybind_register_action;
    m_hostApi->keybind_register_binding = cb_keybind_register_binding;
    m_hostApi->sync_music_overlay = cb_sync_music_overlay;
    m_hostApi->get_music_cover_label = cb_get_music_cover_label;
    m_hostApi->set_music_cover_label = cb_set_music_cover_label;

    // v6 — console output (same fd as cliPrint, bypasses CRT mismatch)
    m_hostApi->console_write = consoleWrite;

    // v7 — advanced UI helpers
    m_hostApi->ui_get_content_region_avail = cb_ui_get_content_region_avail;
    m_hostApi->ui_plot_lines_sized = cb_ui_plot_lines_sized;
    m_hostApi->ui_set_window_size = cb_ui_set_window_size;

    // v8 — screen-space drawing API
    m_hostApi->draw_text_screen = cb_draw_text_screen;
    m_hostApi->draw_text_shadowed = cb_draw_text_shadowed;
    m_hostApi->draw_rect_screen = cb_draw_rect_screen;
    m_hostApi->calc_text_width = cb_calc_text_width;
    m_hostApi->image_get_rect_lua = cb_image_get_rect_lua;

    // v9 — image browser API
    m_hostApi->decode_image_file = cb_decode_image_file;
    m_hostApi->free_decoded_pixels = cb_free_decoded_pixels;
    m_hostApi->save_image_file = cb_save_image_file;
    m_hostApi->list_files = cb_list_files;
    m_hostApi->get_file_path_at = cb_get_file_path_at;
    m_hostApi->get_file_size = cb_get_file_size;
    m_hostApi->get_file_modified = cb_get_file_modified;
    m_hostApi->copy_file = cb_copy_file;
    m_hostApi->move_file = cb_move_file;
    m_hostApi->delete_file = cb_delete_file;
    m_hostApi->create_dir = cb_create_dir;
    m_hostApi->io_allowed = cb_io_allowed;  // v54 (#3367): 文件IO白名单

    // v10: Independent async thumbnail pipeline
    m_hostApi->request_thumbnail = cb_request_thumbnail;
    m_hostApi->poll_thumbnail = cb_poll_thumbnail;
    m_hostApi->free_thumbnail = cb_free_thumbnail;
    m_hostApi->request_thumbnail_pri = cb_request_thumbnail_pri;
    m_hostApi->drop_thumbnail = cb_drop_thumbnail;
    m_hostApi->thumbnail_revision = cb_thumbnail_revision;  // v47 #2797 预览条代际刷新
    // v20: grab video frame
    m_hostApi->grab_video_frame = cb_grab_video_frame;
    m_hostApi->ui_begin_child = cb_ui_begin_child;
    m_hostApi->ui_end_child = cb_ui_end_child;
    m_hostApi->ui_push_style_color = cb_ui_push_style_color;
    m_hostApi->ui_pop_style_color = cb_ui_pop_style_color;
    m_hostApi->ui_set_cursor_pos = cb_ui_set_cursor_pos;
    m_hostApi->ui_get_cursor_pos = cb_ui_get_cursor_pos;
    m_hostApi->ui_calc_text_size = cb_ui_calc_text_size;
    m_hostApi->ui_set_scroll_here_y = cb_ui_set_scroll_here_y;
    m_hostApi->ui_invisible_button = cb_ui_invisible_button;
    m_hostApi->ui_draw_rect_filled = cb_ui_draw_rect_filled;
    m_hostApi->ui_get_scroll_y = cb_ui_get_scroll_y;
    m_hostApi->ui_input_text = cb_ui_input_text;
    // v12: popup/menu/item-state
    m_hostApi->ui_open_popup = cb_ui_open_popup;
    m_hostApi->ui_begin_popup = cb_ui_begin_popup;
    m_hostApi->ui_end_popup = cb_ui_end_popup;
    m_hostApi->ui_menu_item = cb_ui_menu_item;
    m_hostApi->ui_selectable = cb_ui_selectable;
    m_hostApi->ui_combo = cb_ui_combo;
    m_hostApi->ui_is_item_hovered = cb_ui_is_item_hovered;
    m_hostApi->ui_is_item_double_clicked = cb_ui_is_item_double_clicked;
    // v13: style variables and context menu
    m_hostApi->ui_push_style_var_float = cb_ui_push_style_var_float;
    m_hostApi->ui_push_style_var_vec2 = cb_ui_push_style_var_vec2;
    m_hostApi->ui_pop_style_var = cb_ui_pop_style_var;
    m_hostApi->ui_begin_popup_context_item = cb_ui_begin_popup_context_item;
    // v14: i18n and mouse position
    m_hostApi->tr = cb_tr;
    m_hostApi->ui_get_mouse_pos = cb_ui_get_mouse_pos;
    m_hostApi->get_language = cb_get_language;
    m_hostApi->add_translation = cb_add_translation;
    m_hostApi->remove_file_from_list = cb_remove_file_from_list;
    // v23 — runtime add file to image list (editor "Save As" → filmstrip)
    m_hostApi->add_file_to_list = cb_add_file_to_list;
    m_hostApi->ui_push_font = cb_ui_push_font;
    m_hostApi->ui_pop_font = cb_ui_pop_font;
    // v16 — append-only (keep ABI of prior fields stable)
    m_hostApi->set_bass_burst_drive = cb_set_bass_burst_drive;
    // v17 — mouse wheel / Ctrl for plugin UI
    m_hostApi->ui_get_mouse_wheel = cb_ui_get_mouse_wheel;
    m_hostApi->ui_key_ctrl = cb_ui_key_ctrl;
    // v18 — soft vertical gradient rect
    m_hostApi->ui_draw_rect_gradient_v = cb_ui_draw_rect_gradient_v;
    // v19 — priority thumbnail requests
    m_hostApi->request_thumbnail_pri = cb_request_thumbnail_pri;
    m_hostApi->drop_thumbnail = cb_drop_thumbnail;
    m_hostApi->grab_video_frame = cb_grab_video_frame;
    // v21 — soundfield impact
    m_hostApi->soundfield_impact = cb_soundfield_impact;
    m_hostApi->soundfield_consume = cb_soundfield_consume;
    // v22 — copy file to clipboard (CF_HDROP)
    m_hostApi->clipboard_copy_file = cb_clipboard_copy_file;
    // v24 — memory image decoding via host unified pipeline
    m_hostApi->decode_image_memory = cb_decode_image_memory;
    // v25 — display override with source path (host decides presentation)
    m_hostApi->set_display_override_src = cb_set_display_override_src;
    // v26 — panel size scaling for adaptive font size
    m_hostApi->ui_px = cb_ui_px;
    // v27 — per-item width control for adaptive plugin panels
    m_hostApi->ui_set_next_item_width = cb_ui_set_next_item_width;
    // v28 — mouse button state (filmstrip touch-style drag scrolling)
    m_hostApi->ui_mouse_down = cb_ui_mouse_down;
    // v29 — lyrics rebuild request (thread-safe enqueue)
    m_hostApi->rebuild_lyrics = cb_rebuild_lyrics;
    // v30 — Env 单例 + 通用 RPC
    m_hostApi->env_get_json = cb_env_get_json;
    m_hostApi->env_set_json = cb_env_set_json;
    m_hostApi->env_list_json = cb_env_list_json;
    m_hostApi->fcc_rpc = cb_fcc_rpc;
    // v31 — shell thumbnail refresh (设为封面后刷新资源管理器)
    m_hostApi->shell_refresh_thumbnail = cb_shell_refresh_thumbnail;
    // v32 — FPK/VFS
    m_hostApi->vfs_read = cb_vfs_read;
    m_hostApi->vfs_exists = cb_vfs_exists;
    m_hostApi->vfs_stat = cb_vfs_stat;
    m_hostApi->vfs_list = cb_vfs_list;
    // v42 — submenu + file-list sort (#12470 filmstrip sort menu)
    m_hostApi->ui_begin_menu = cb_ui_begin_menu;
    m_hostApi->ui_end_menu = cb_ui_end_menu;
    m_hostApi->sort_file_list = cb_sort_file_list;
    m_hostApi->get_file_sort_spec = cb_get_file_sort_spec;
    // v43 — vector checkmark right of last item (#12470续)
    m_hostApi->ui_draw_item_checkmark = cb_ui_draw_item_checkmark;
    // v44 — Shift key state (#12488 滚轮缩放1像素步进)
    m_hostApi->ui_key_shift = cb_ui_key_shift;
    // v45 — 主窗口句柄 (#2665 wid视频窗整合)
    m_hostApi->get_main_hwnd = cb_get_main_hwnd;
    // v46 — Node/Entity 引擎通用 JSON RPC(refine-plan P0)
    m_hostApi->engine_rpc = cb_engine_rpc;
    // v48 — 插件格式系统默认关联(#2940: 插件声明意图, 主体勾选同链设默认,
    // 「自动」开关/用户意愿门控内聚主体侧)
    m_hostApi->register_system_association = cb_register_system_association;
    m_hostApi->get_viewer_entries = cb_get_viewer_entries;  // v49 #2923 预览条条目快照
}

// ============================================================================
// Plugin scanning
// ============================================================================

static std::string getExeDir() {
#ifdef _WIN32
    wchar_t wpath[MAX_PATH];
    if (GetModuleFileNameW(nullptr, wpath, MAX_PATH) > 0) {
        return pathToUtf8(fs::path(wpath).parent_path());
    }
#endif
    return ".";
}

void PluginHost::scanPlugins(const std::string& dir) {
    namespace fs = std::filesystem;
    fs::path dirPath = utf8ToPath(dir);
    if (!fs::exists(dirPath)) return;

#ifdef _WIN32
    // Ensure DLL search includes the plugin directory for dependency resolution
    SetDllDirectoryW(dirPath.wstring().c_str());
#endif

    // 记录发现的插件供设置 UI 显示(与加载解耦, refreshDiscoveredDLLs 复用)
    discoverDLLsIn(dir);

    for (auto& entry : fs::directory_iterator(dirPath)) {
        if (!entry.is_regular_file()) continue;
        auto ext = entry.path().extension().string();
        // Convert to lowercase
        std::string extLower;
        for (char c : ext) extLower += (char)tolower(c);

        if (extLower != ".dll") continue;

        std::string name = pathToUtf8(entry.path().filename());

        // Skip runtime dependency DLLs
        if (name.find("libmpv") != std::string::npos) continue;

        // Check if name starts with "fcc_"
        if (name.find("fcc_") != 0) continue;

        // Check if this plugin is disabled via generic plugin switches
        auto it = g_config.pluginSwitches.find(name);
        bool enabled = (it == g_config.pluginSwitches.end()) ? true : it->second;

        // #10885: 内置插件永远启用(用户历史禁用配置不再生效)
        if (enabled) {
            static const char* const kBuiltinDlls[] = {
                "fcc_mpv_plugin.dll", "fcc_webm_plugin.dll",
                "fcc_lua_plugin.dll", "fcc_videoenc_plugin.dll"};
            for (auto* b : kBuiltinDlls) {
                if (_stricmp(name.c_str(), b) == 0) {
                    enabled = true;
                    break;
                }
            }
        }

        // Backward compat: old mpv_enabled flag
        if (name.find("mpv") != std::string::npos && !g_config.mpvPluginEnabled)
            enabled = false;

        if (!enabled) {
            LOGD("[Plugin] Skipping %s (disabled in settings)\n", name.c_str());
            continue;
        }

        loadStandardPlugin(pathToUtf8(entry.path()));
    }
}

// 仅发现补录(不加载): dir 内 fcc_*.dll(跳过 libmpv 依赖) 去重追加到
// m_discoveredDLLs。scanPlugins 与 refreshDiscoveredDLLs 共用。
void PluginHost::discoverDLLsIn(const std::string& dir) {
    namespace fs = std::filesystem;
    fs::path dirPath = utf8ToPath(dir);
    std::error_code ec;
    if (!fs::exists(dirPath, ec)) return;
    for (auto& entry : fs::directory_iterator(dirPath, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;
        std::string ext = entry.path().extension().string();
        for (auto& c : ext) c = (char)tolower((unsigned char)c);
        if (ext != ".dll") continue;
        std::string name = pathToUtf8(entry.path().filename());
        if (name.find("libmpv") != std::string::npos) continue;
        if (name.find("fcc_") != 0) continue;
        // 去重: rescan 追加不重复(ImGui.Checkbox 以文件名为 ID, 重名会碰撞)
        if (std::find(m_discoveredDLLs.begin(), m_discoveredDLLs.end(), name) ==
            m_discoveredDLLs.end()) {
            m_discoveredDLLs.push_back(name);
        }
    }
}

// 仅刷新发现清单(不加载): 市场下载插件落盘后设置页调用(UI线程)。
// 目录集合与 load() 启动扫描一致: exe目录 + plugins(安装版=hook临时目录,
// 递归1级) + 本地插件目录。启动扫描进行中跳过(m_discoveredDLLs 并发保护)。
void PluginHost::refreshDiscoveredDLLs() {
    if (m_pluginsScanning.load(std::memory_order_acquire)) return;
    std::string exeD = getExeDir();
    discoverDLLsIn(exeD);
    std::string pluginsDir = exeD + "\\plugins";
    {
        std::string hooked = selfinst::hookPluginsDir();
        if (!hooked.empty()) pluginsDir = hooked + "\\plugins";
    }
    discoverDLLsIn(pluginsDir);
    // plugins 一级子目录(镜像 scanPluginsRecursive 深度1)
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path pd = utf8ToPath(pluginsDir);
    for (fs::directory_iterator it(pd, ec), end; it != end && !ec; it.increment(ec)) {
        if (it->is_directory(ec)) discoverDLLsIn(pathToUtf8(it->path()));
    }
    for (auto& dir : g_config.localPluginDirs)
        if (!dir.empty()) discoverDLLsIn(dir);
}

// Scan plugins directory recursively (up to 2 levels deep)
// Level 0 = dir itself, Level 1 = dir's subdirectories
void PluginHost::scanPluginsRecursive(const std::string& dir, int maxDepth) {
    namespace fs = std::filesystem;
    fs::path dirPath = utf8ToPath(dir);
    if (!fs::exists(dirPath)) return;

    // Scan DLLs in this directory
    scanPlugins(dir);

    if (maxDepth <= 0) return;

    // Recurse into subdirectories
    for (auto& entry : fs::directory_iterator(dirPath)) {
        if (entry.is_directory()) {
            scanPluginsRecursive(pathToUtf8(entry.path()), maxDepth - 1);
        }
    }
}

bool PluginHost::loadStandardPlugin(const std::string& path) {
#ifdef _WIN32
    // Skip if already loaded (rescans — e.g. toggleMpv — would otherwise
    // double-register and corrupt bridged state like m_videoFuncs/m_videoHandle).
    {
        std::lock_guard<std::mutex> lk(m_pluginsMutex);   // (refine3#5) 与并发读共锁
        for (auto& existing : m_plugins) {
            if (existing.dllPath == path) {
                LOGD("[Plugin] Already loaded: %s (skipped)\n", path.c_str());
                return existing.initialized;
            }
        }
    }

    fs::path dllFsPath = utf8ToPath(path);
    HMODULE dll = LoadLibraryW(dllFsPath.wstring().c_str());
    if (!dll) {
        DWORD err = GetLastError();
        LOGW("[Plugin] Failed to load %s (GetLastError=%lu)\n", path.c_str(), err);
        if (err == 126) { // ERROR_MOD_NOT_FOUND
            LOGW("[Plugin] → Missing dependency DLL.\n");
        } else if (err == 193) { // ERROR_BAD_EXE_FORMAT
            LOGW("[Plugin] → Bad DLL format (32/64-bit mismatch?).\n");
        }
        return false;
    }

    // Find entry point
    typedef const FccPluginApi* (*GetApiFn)();
    auto getApi = (GetApiFn)GetProcAddress(dll, "fcc_plugin_get_api");
    if (!getApi) {
        LOGW("[Plugin] %s: missing fcc_plugin_get_api export, not a standard plugin\n",
                 pathToUtf8(utf8ToPath(path).filename()).c_str());
        FreeLibrary(dll);
        return false;
    }

    const FccPluginApi* api = getApi();
    // 版本检查采用向后兼容语义 —
    //  插件 version > host(其 FccHostApi 视图可能含 host 没有的尾部字段,
    //  init 时读越界) → 拒绝; 插件旧于 host(FccHostApi 尾部追加设计, 旧
    //  插件仅读其编译时可见的前段字段) → 接受。
    if (!api || api->version > FCC_PLUGIN_API_VERSION ||
        api->version < FCC_PLUGIN_API_VERSION_MIN) {
        LOGW("[Plugin] %s: API version incompatible (plugin %u, host %d, min %d)\n",
                 pathToUtf8(utf8ToPath(path).filename()).c_str(),
                 api ? api->version : 0, FCC_PLUGIN_API_VERSION,
                 FCC_PLUGIN_API_VERSION_MIN);
        FreeLibrary(dll);
        return false;
    }

    // Initialize plugin
    bool ok = false;
    if (api->init) {
        ok = api->init(m_hostApi.get());
    }

    LoadedPlugin p;
    p.dllPath = path;
    p.name = api->name ? api->name : pathToUtf8(utf8ToPath(path).stem());
    p.description = api->description ? api->description : "";
    p.category = api->category;
    p.api = api;
    p.dllHandle = dll;
    p.initialized = ok;

    LOGI("[Plugin] Loaded: %s (%s) [%d] %s\n",
             p.name.c_str(), p.description.c_str(), (int)p.category,
             ok ? "OK" : "INIT FAILED");

    // (refine3#5) push 与主线程 update 遍历/编辑线程索引并发 → 容器锁;
    // newIdx 同锁捕获(锁外再取 size() 可能已被并发 push 推走)。
    int newIdx = -1;
    {
        std::lock_guard<std::mutex> lk(m_pluginsMutex);
        newIdx = (int)m_plugins.size();
        m_plugins.push_back(std::move(p));
    }

    // If it's a video plugin, capture its funcs and bridge to legacy table
    if (api->category == FCC_CAT_VIDEO && api->funcs) {
        const auto* vf = static_cast<const FccVideoPluginFuncs*>(api->funcs);
        m_videoFuncs = std::make_unique<FccVideoPluginFuncs>(*vf);
        s_loadCV.notify_all();   // 序14: 视频插件可用沿唤醒等待者
        // Create video handle
        if (m_videoFuncs->create) {
            m_videoHandle = m_videoFuncs->create();
        }
        // Bridge standard API funcs to legacy MpvPluginFuncsLegacy
        // ABI-compatible: void* and VideoPluginHandle* are both just pointers
        #define BRIDGE_FN(field) m_mpvFuncs.field = (decltype(m_mpvFuncs.field))vf->field
        BRIDGE_FN(create);
        BRIDGE_FN(destroy);
        BRIDGE_FN(init);
        BRIDGE_FN(shutdown);
        BRIDGE_FN(load_file);
        m_mpvFuncs.try_promote = RESOLVE_FN(dll, decltype(m_mpvFuncs.try_promote), "vp_try_promote");
        m_mpvFuncs.prefetch = RESOLVE_FN(dll, decltype(m_mpvFuncs.prefetch), "vp_prefetch");
        m_mpvFuncs.prefetch_clear = RESOLVE_FN(dll, decltype(m_mpvFuncs.prefetch_clear), "vp_prefetch_clear");
        m_mpvFuncs.prefetch_focus = RESOLVE_FN(dll, decltype(m_mpvFuncs.prefetch_focus), "vp_prefetch_focus");
        m_mpvFuncs.is_prefetching = RESOLVE_FN(dll, decltype(m_mpvFuncs.is_prefetching), "vp_is_prefetching");
        m_mpvFuncs.release_path = RESOLVE_FN(dll, decltype(m_mpvFuncs.release_path), "vp_release_path");
        BRIDGE_FN(render_to_fbo);
        BRIDGE_FN(render_to_sw);
        m_mpvFuncs.acquire_new_sw = RESOLVE_FN(dll, decltype(m_mpvFuncs.acquire_new_sw), "vp_acquire_new_sw");
        m_mpvFuncs.release_sw = RESOLVE_FN(dll, decltype(m_mpvFuncs.release_sw), "vp_release_sw");
        m_mpvFuncs.copy_latest_sw = RESOLVE_FN(dll, decltype(m_mpvFuncs.copy_latest_sw), "vp_copy_latest_sw");
        m_mpvFuncs.gpu_path_active = RESOLVE_FN(dll, decltype(m_mpvFuncs.gpu_path_active), "vp_gpu_path_active");
        m_mpvFuncs.acquire_gpu_frame = RESOLVE_FN(dll, decltype(m_mpvFuncs.acquire_gpu_frame), "vp_acquire_gpu_frame");
        m_mpvFuncs.release_gpu_frame = RESOLVE_FN(dll, decltype(m_mpvFuncs.release_gpu_frame), "vp_release_gpu_frame");
        // (#2654) 发布唤醒事件句柄(可选导出; 老DLL=nullptr → 主循环节流回落纯deadline睡眠)
        m_mpvFuncs.frame_event = RESOLVE_FN(dll, decltype(m_mpvFuncs.frame_event), "vp_frame_event");
        // (#2654) 未消费帧查询(可选导出; 老DLL=nullptr → 走纯deadline节流)
        m_mpvFuncs.has_new_frame = RESOLVE_FN(dll, decltype(m_mpvFuncs.has_new_frame), "vp_has_new_frame");
        BRIDGE_FN(is_ready);
        BRIDGE_FN(has_video);
        BRIDGE_FN(has_audio);
        BRIDGE_FN(first_frame_ready);
        BRIDGE_FN(file_changed);
        BRIDGE_FN(frame_w);
        BRIDGE_FN(frame_h);
        m_mpvFuncs.estimated_vf_fps = RESOLVE_FN(dll, decltype(m_mpvFuncs.estimated_vf_fps), "vp_estimated_vf_fps");
        m_mpvFuncs.content_fps = RESOLVE_FN(dll, decltype(m_mpvFuncs.content_fps), "vp_content_fps");
        m_mpvFuncs.wid_embed = RESOLVE_FN(dll, decltype(m_mpvFuncs.wid_embed), "vp_wid_embed");
        // (#2665无缝切换) wid呈现接管(嵌入且装载完成) — 呈现链交接门控
        m_mpvFuncs.wid_ready = RESOLVE_FN(dll, decltype(m_mpvFuncs.wid_ready), "vp_wid_ready");
        m_mpvFuncs.set_transform = RESOLVE_FN(dll, decltype(m_mpvFuncs.set_transform), "vp_set_transform");
        // (#2665根修) vid窗跟随改主线程调用(可选导出, 老DLL=nullptr则不移动)
        m_mpvFuncs.wid_sync = RESOLVE_FN(dll, decltype(m_mpvFuncs.wid_sync), "vp_wid_sync");
        // (#2665风主令) 硬件直通开关下发(可选导出, 老DLL=nullptr则按集显启发式)
        m_mpvFuncs.set_direct_default =
            RESOLVE_FN(dll, decltype(m_mpvFuncs.set_direct_default), "vp_set_direct_default");
        // (#2665根修) 直通切换=重建播放器走首航路径(运行时vo切换已废弃)
        m_mpvFuncs.rebuild_player =
            RESOLVE_FN(dll, decltype(m_mpvFuncs.rebuild_player), "vp_rebuild_player");
        BRIDGE_FN(set_volume);
        BRIDGE_FN(volume);
        BRIDGE_FN(seek);
        BRIDGE_FN(seek_relative);
        BRIDGE_FN(set_speed);
        BRIDGE_FN(speed);
        BRIDGE_FN(toggle_pause);
        BRIDGE_FN(set_paused);
        BRIDGE_FN(is_paused);
        BRIDGE_FN(duration);
        BRIDGE_FN(position);
        BRIDGE_FN(set_loop);
        BRIDGE_FN(loop);
        m_mpvFuncs.eof_reached = RESOLVE_FN(dll, decltype(m_mpvFuncs.eof_reached), "vp_eof_reached");
        m_mpvFuncs.stop = RESOLVE_FN(dll, decltype(m_mpvFuncs.stop), "vp_stop");
        BRIDGE_FN(track_count);
        BRIDGE_FN(track_info);
        BRIDGE_FN(set_sid);
        BRIDGE_FN(get_sid);
        BRIDGE_FN(set_aid);
        BRIDGE_FN(get_aid);
        BRIDGE_FN(audio_channels);
        BRIDGE_FN(set_audio_channels);
        BRIDGE_FN(audio_channel_mode);
        m_mpvFuncs.set_audio_balance = RESOLVE_FN(dll, decltype(m_mpvFuncs.set_audio_balance), "vp_set_audio_balance");
        m_mpvFuncs.get_audio_balance = RESOLVE_FN(dll, decltype(m_mpvFuncs.get_audio_balance), "vp_get_audio_balance");
        m_mpvFuncs.set_equalizer = RESOLVE_FN(dll, decltype(m_mpvFuncs.set_equalizer), "vp_set_equalizer");
        // VR stereo mode (可选: 旧插件DLL无此导出 → 空指针, 调用侧判空)
        m_mpvFuncs.set_stereo_mode = RESOLVE_FN(dll, decltype(m_mpvFuncs.set_stereo_mode), "vp_set_stereo_mode");
        #undef BRIDGE_FN
        // Music cover browsing functions — loaded via GetProcAddress (not in standard API struct)
#ifdef _WIN32
        m_mpvFuncs.music_cover_build = RESOLVE_FN(dll, decltype(m_mpvFuncs.music_cover_build), "vp_music_cover_build");
        m_mpvFuncs.music_cover_navigate = RESOLVE_FN(dll, decltype(m_mpvFuncs.music_cover_navigate), "vp_music_cover_navigate");
        m_mpvFuncs.music_cover_get_pixels = RESOLVE_FN(dll, decltype(m_mpvFuncs.music_cover_get_pixels), "vp_music_cover_get_pixels");
        m_mpvFuncs.music_cover_index = RESOLVE_FN(dll, decltype(m_mpvFuncs.music_cover_index), "vp_music_cover_index");
        m_mpvFuncs.music_cover_count = RESOLVE_FN(dll, decltype(m_mpvFuncs.music_cover_count), "vp_music_cover_count");
        m_mpvFuncs.music_cover_label = RESOLVE_FN(dll, decltype(m_mpvFuncs.music_cover_label), "vp_music_cover_label");
        m_mpvFuncs.music_cover_source_path = RESOLVE_FN(dll, decltype(m_mpvFuncs.music_cover_source_path), "vp_music_cover_source_path");
        m_mpvFuncs.music_cover_reset = RESOLVE_FN(dll, decltype(m_mpvFuncs.music_cover_reset), "vp_music_cover_reset");
        m_mpvFuncs.music_cover_raw_data = RESOLVE_FN(dll, decltype(m_mpvFuncs.music_cover_raw_data), "vp_music_cover_raw_data");
        m_mpvFuncs.music_cover_select = RESOLVE_FN(dll, decltype(m_mpvFuncs.music_cover_select), "vp_music_cover_select");
        m_mpvFuncs.music_cover_item_source = RESOLVE_FN(dll, decltype(m_mpvFuncs.music_cover_item_source), "vp_music_cover_item_source");
        m_mpvFuncs.music_cover_item_label = RESOLVE_FN(dll, decltype(m_mpvFuncs.music_cover_item_label), "vp_music_cover_item_label");
        m_mpvFuncs.music_cover_load_file = RESOLVE_FN(dll, decltype(m_mpvFuncs.music_cover_load_file), "vp_music_cover_load_file");
        m_mpvFuncs.music_cover_set_none_mode = RESOLVE_FN(dll, decltype(m_mpvFuncs.music_cover_set_none_mode), "vp_music_cover_set_none_mode");
        m_mpvFuncs.music_cover_get_none_mode = RESOLVE_FN(dll, decltype(m_mpvFuncs.music_cover_get_none_mode), "vp_music_cover_get_none_mode");
        m_mpvFuncs.music_cover_thumbnail = RESOLVE_FN(dll, decltype(m_mpvFuncs.music_cover_thumbnail), "vp_music_cover_thumbnail");
        m_mpvFuncs.probe_duration = RESOLVE_FN(dll, decltype(m_mpvFuncs.probe_duration), "vp_probe_duration");
        m_mpvFuncs.video_thumbnail = RESOLVE_FN(dll, decltype(m_mpvFuncs.video_thumbnail), "vp_video_thumbnail");
        m_mpvFuncs.video_thumbnail_at = RESOLVE_FN(dll, decltype(m_mpvFuncs.video_thumbnail_at), "vp_video_thumbnail_at");
        // Music lyrics functions
        m_mpvFuncs.music_lyrics_build = RESOLVE_FN(dll, decltype(m_mpvFuncs.music_lyrics_build), "vp_music_lyrics_build");
        m_mpvFuncs.music_lyrics_has = RESOLVE_FN(dll, decltype(m_mpvFuncs.music_lyrics_has), "vp_music_lyrics_has");
        m_mpvFuncs.music_lyrics_synced = RESOLVE_FN(dll, decltype(m_mpvFuncs.music_lyrics_synced), "vp_music_lyrics_synced");
        m_mpvFuncs.music_lyrics_count = RESOLVE_FN(dll, decltype(m_mpvFuncs.music_lyrics_count), "vp_music_lyrics_count");
        m_mpvFuncs.music_lyrics_current_line = RESOLVE_FN(dll, decltype(m_mpvFuncs.music_lyrics_current_line), "vp_music_lyrics_current_line");
        m_mpvFuncs.music_lyrics_line_at_offset = RESOLVE_FN(dll, decltype(m_mpvFuncs.music_lyrics_line_at_offset), "vp_music_lyrics_line_at_offset");
        m_mpvFuncs.music_lyrics_source_count = RESOLVE_FN(dll, decltype(m_mpvFuncs.music_lyrics_source_count), "vp_music_lyrics_source_count");
        m_mpvFuncs.music_lyrics_source_label = RESOLVE_FN(dll, decltype(m_mpvFuncs.music_lyrics_source_label), "vp_music_lyrics_source_label");
        m_mpvFuncs.music_lyrics_selected_source = RESOLVE_FN(dll, decltype(m_mpvFuncs.music_lyrics_selected_source), "vp_music_lyrics_selected_source");
        m_mpvFuncs.music_lyrics_select_source = RESOLVE_FN(dll, decltype(m_mpvFuncs.music_lyrics_select_source), "vp_music_lyrics_select_source");
        m_mpvFuncs.music_lyrics_save_embedded = RESOLVE_FN(dll, decltype(m_mpvFuncs.music_lyrics_save_embedded), "vp_music_lyrics_save_embedded");
        m_mpvFuncs.music_cover_save_embedded = RESOLVE_FN(dll, decltype(m_mpvFuncs.music_cover_save_embedded), "vp_music_cover_save_embedded");

#endif
        m_mpvDll = dll;  // Keep DLL handle for cleanup
        // Immediately set loaded flags — don't wait for async thread continuation
        m_mpvLoaded.store(true, std::memory_order_release);
        m_mpvLoading.store(false, std::memory_order_release);
        m_mpvFailed.store(false, std::memory_order_release);
        s_loadCV.notify_all();   // 序14: mpv装载成功沿唤醒等待者
        LOGI("[Plugin] Video plugin registered + legacy bridge: %s\n", p.name.c_str());
    }

    // Image processing plugin
    if (api->category == FCC_CAT_IMAGE_PROC && api->funcs) {
        const auto* ipf = static_cast<const FccImageProcPluginFuncs*>(api->funcs);
        m_imgProcFuncs = std::make_unique<FccImageProcPluginFuncs>(*ipf);
        LOGI("[Plugin] Image processing plugin registered: %s\n", p.name.c_str());
    }

    // v4: File format plugin
    if (api->category == FCC_CAT_FILE_FORMAT && api->funcs) {
        // v47: 尾部追加了编辑提供者字段 — 旧版插件(v<=46)的 funcs 内存不含
        // 新字段, 整结构拷贝会越界读 → 按 api->version 截断拷贝(新字段留空)
        auto fff = std::make_unique<FccFileFormatPluginFuncs>();
        {
            size_t copyBytes = sizeof(FccFileFormatPluginFuncs);
            if (api->version < 47)
                copyBytes = offsetof(FccFileFormatPluginFuncs, make_edit_project);
            memcpy(fff.get(), api->funcs, copyBytes);
        }
        const auto* fffRaw = fff.get();
        m_fileFormatFuncs = std::move(fff);
        // Query supported extensions from the plugin
        // Common formats to probe:
        static const char* probeExts[] = {
            ".heic", ".heif", ".avif", ".jxl", ".hif", ".webp", ".webm",
            ".flac", ".ape", ".alac", ".m4a", ".ogg", ".opus", ".wav",
            ".pdf", ".psd", ".psb", ".tiff", ".dds", ".exr", ".hdr", ".raw",
            ".cr2", ".nef", ".arw", ".dng", ".rbg", ".xcf"
        };
        for (auto ext : probeExts) {
            if (fffRaw->can_handle && fffRaw->can_handle(ext)) {
                registerExtension(ext);
                {   // (refine3#5) 扩展名→插件索引登记(与容器写共锁; newIdx 为
                    // 本插件 push 时同锁捕获的索引, 不受后续并发 push 影响)
                    std::lock_guard<std::mutex> lk(m_pluginsMutex);
                    m_extToPluginIdx[ext] = newIdx;
                }
                LOGD("[Plugin] File format plugin supports: %s\n", ext);
            }
        }
        LOGI("[Plugin] File format plugin registered: %s\n", p.name.c_str());
    }

    // v4: Display/rendering plugin
    if (api->category == FCC_CAT_RENDERER && api->funcs) {
        const auto* df = static_cast<const FccDisplayPluginFuncs*>(api->funcs);
        m_displayFuncs = std::make_unique<FccDisplayPluginFuncs>(*df);
        LOGI("[Plugin] Display/rendering plugin registered: %s\n", p.name.c_str());
    }

    // v4: Physics plugin
    if ((api->category == FCC_CAT_PHYSICS || api->category == FCC_CAT_SOFTBODY) && api->funcs) {
        const auto* pf = static_cast<const FccPhysicsPluginFuncs*>(api->funcs);
        m_physicsFuncs = std::make_unique<FccPhysicsPluginFuncs>(*pf);
        LOGI("[Plugin] Physics plugin registered: %s\n", p.name.c_str());
    }

    return ok;
#else
    return false;
#endif
}

// ============================================================================
// Legacy loaders
// ============================================================================

// ============================================================================
// Update / event broadcast
// ============================================================================

void PluginHost::update(double curTime) {
    // 延迟保存声浪面板参数: slider停止拖拽5ms后才写盘
    // 避免拖拽期间每帧双磁盘写入导致UI卡死
    if (s_airwaveDirty) {
        if (s_airwaveDirtyTime == 0.0) s_airwaveDirtyTime = curTime;
        if (curTime - s_airwaveDirtyTime >= 0.005) {
            s_airwaveDirty = false;
            s_airwaveDirtyTime = 0.0;
            // 保存per-image声浪参数到 .fcc.json
            if (!g_overlay.currentImage.empty())
                g_overlay.saveToJson(g_overlay.currentImage);
            // 保存全局参数到 fcc.json (airwaveBaseForce, airwaveClothBoost等)
            settingsSave();
        }
    }

    // (refine3#5) 扫描线程并发 push_back 与本每帧遍历: 锁内快照, 锁外调插件
    // (持锁调 p.api->update → 插件回调重入本类 = 同线程重锁死锁)。
    std::vector<std::pair<const FccPluginApi*, std::string>> act;
    {
        std::lock_guard<std::mutex> lk(m_pluginsMutex);
        act.reserve(m_plugins.size());
        for (const auto& p : m_plugins)
            if (p.initialized && p.api && p.api->update)
                act.emplace_back(p.api, p.name);
    }
    for (auto& a : act) {
        // 逐插件 try/catch 定位每帧编码异常源（支持各种编码的系统）
        try {
            a.first->update(curTime);
        } catch (const std::exception& e) {
            LOGW("[PluginHost] 插件'%s' update异常: %s\n", a.second.c_str(), e.what());
            throw;
        } catch (...) {
            LOGW("[PluginHost] 插件'%s' update未知异常\n", a.second.c_str());
            throw;
        }
    }
}

// 返回true=有插件消费该事件(调用方可跳过默认处理)
bool PluginHost::broadcastInputEvent(int eventType, int key, int x, int y, int modifiers) {
    for (auto& cb : m_inputCallbacks) {
        if (cb.callback(eventType, key, x, y, modifiers, cb.userdata)) {
            return true;  // Plugin consumed the event
        }
    }
    return false;
}

// 事件类型100=捕获查询: 插件只读返回该键捕获位, 不入队不分发
bool PluginHost::queryInputCaptured(int key) {
    for (auto& cb : m_inputCallbacks) {
        if (cb.callback(100, key, 0, 0, 0, cb.userdata)) {
            return true;
        }
    }
    return false;
}

// 事件类型101=鼠标键位置捕获查询(#10830): 只读返回button在(x,y)处按下
// 是否会被capture订阅消费(带rect的capture只在矩形内消费), 不入队不分发
bool PluginHost::queryMouseCapturedAt(int button, int x, int y) {
    for (auto& cb : m_inputCallbacks) {
        if (cb.callback(101, button, x, y, 0, cb.userdata)) {
            return true;
        }
    }
    return false;
}

// ============================================================================
// (#2748) lua窗口跳帧重放 — 根治预览条等ImGui立即模式UI忽隐忽现闪烁。
// 因果: lua worker持锁busy>12ms → renderDrawCallback try_lock失败跳帧 →
// 本帧lua窗口不Begin(Active=false) → ImGui DrawData无条 → 上屏条消失一帧;
// 解码风暴期逐张解码逐帧触发 → 条以解码节拍4-6Hz忽隐忽现。
// 修复对称屏层drawQueue的s_lastDrawCmds重放: 正常帧缓存lua Begin窗口的
// DrawList(CloneOutput, 顶点为绝对屏幕坐标/纹理引用持久); skip帧(本帧lua
// 回调全部报告无绘制)把缓存注入前景层重放画面=视觉连续。渲染线程专用。
// ============================================================================
static std::unordered_map<ImGuiID, ImDrawList*> s_luaWinDrawCache;   // 上帧lua窗口绘制数据
static std::vector<ImGuiID>       s_luaWinIds;                       // 上帧lua窗口ID集合
std::atomic<int> g_luaReplayInjectFrames{0};   // [DIAG#2748RD] 本帧注入过的标志(Render侧验证用)
static std::vector<float> s_luaWinRects;   // [2748] 上帧lua窗口矩形(扁平x,y,w,h×N) — 命中区跳帧沿用

// platform_win32 命中区收集用: 跳帧帧lua窗口未Begin(Active=false)会被漏收集,
// targetRgn缩小 → SetWindowRgn裁掉条区域 = DWM层整条忽隐忽现(与DrawData重放
// 同源同语义: 画面与命中一起冻结)。返回扁平数组, N=x,y,w,h组数。
int fccLuaReplayGetLuaWinRects(const float** out) {
    if (s_luaWinRects.empty()) { *out = nullptr; return 0; }
    *out = s_luaWinRects.data();
    return (int)(s_luaWinRects.size() / 4);
}

// ── (#2748) 整帧DrawData缓存 — skip帧直接渲染上帧完整UI数据 ──────────────
// 前景层注入在fcc的复杂帧结构(轻量帧/门控)下不可靠, 改为渲染入口处整体
// 替换数据源: 正常帧Render后克隆完整DrawData(所有窗口列表深拷贝), skip帧
// RenderDrawData用缓存副本 → 屏幕完全保持上帧画面(条/面板/宿主UI全冻结)。
static ImDrawData        s_replayDD;           // 缓存副本(CmdLists指向下方克隆列表)
static ImVector<ImDrawList*> s_replayLists;    // 深拷贝列表(所有权)

void fccLuaReplayCacheDrawData() {
    ImDrawData* src = ImGui::GetDrawData();
    if (!src || !src->Valid || src->CmdLists.Size <= 0) return;
    for (ImDrawList* l : s_replayLists) IM_DELETE(l);
    s_replayLists.clear();
    s_replayDD = *src;                       // 标量字段(DisplaySize/Pos/Textures等)
    for (int i = 0; i < src->CmdLists.Size; i++) {
        ImDrawList* cl = src->CmdLists[i]->CloneOutput();
        s_replayLists.push_back(cl);
        s_replayDD.CmdLists.push_back(cl);
    }
    s_replayDD.CmdListsCount = s_replayDD.CmdLists.Size;
}

ImDrawData* fccLuaReplayTakeDrawData() {
    if (s_replayLists.Size <= 0) return nullptr;
    return &s_replayDD;
}

// (#2748) Render后调用: 正常帧刷新缓存; skip帧把当前DrawData的CmdLists整体
// 指向缓存副本 → 下游RenderDrawData(GetDrawData())画的就是上帧完整UI画面
// (条/面板/宿主UI全冻结一帧, 视觉连续, 根治lua跳帧的忽隐忽现闪烁)。
void fccLuaReplayApplyToDrawData(bool skipFrame) {
    if (!skipFrame) { fccLuaReplayCacheDrawData(); return; }
    if (s_replayLists.Size <= 0) return;             // 无缓存(条开前), 无从重放
    ImDrawData* dd = ImGui::GetDrawData();
    if (!dd || !dd->Valid) return;
    dd->CmdLists.clear();
    for (ImDrawList* l : s_replayLists) dd->CmdLists.push_back(l);
    dd->CmdListsCount = dd->CmdLists.Size;
    dd->TotalVtxCount = 0;
    dd->TotalIdxCount = 0;
    for (int i = 0; i < dd->CmdLists.Size; i++) {
        dd->TotalVtxCount += dd->CmdLists[i]->VtxBuffer.Size;
        dd->TotalIdxCount += dd->CmdLists[i]->IdxBuffer.Size;
    }
    dd->Valid = true;
}

static void luaReplayInject(const ImDrawList* src) {
    ImDrawList* fg = ImGui::GetForegroundDrawList();
    const unsigned vbBase = (unsigned)fg->VtxBuffer.Size;
    const unsigned ibBase = (unsigned)fg->IdxBuffer.Size;
    const int vbN = src->VtxBuffer.Size, ibN = src->IdxBuffer.Size;
    fg->VtxBuffer.resize(vbBase + vbN);
    memcpy(fg->VtxBuffer.Data + vbBase, src->VtxBuffer.Data, (size_t)vbN * sizeof(ImDrawVert));
    fg->IdxBuffer.resize(ibBase + ibN);
    memcpy(fg->IdxBuffer.Data + ibBase, src->IdxBuffer.Data, (size_t)ibN * sizeof(ImDrawIdx));
    const int cmdN = src->CmdBuffer.Size;
    for (int i = 0; i < cmdN; i++) {
        ImDrawCmd c = src->CmdBuffer[i];
        if (c.UserCallback) continue;   // lua不产生自定义回调; 跨帧指针不可重放
        c.VtxOffset += vbBase;
        c.IdxOffset += ibBase;
        fg->CmdBuffer.push_back(c);
    }
}

void PluginHost::broadcastUIDraw() {
    ImGuiContext* g = ImGui::GetCurrentContext();
    std::vector<ImGuiID> preActive;
    if (g) {
        preActive.reserve(64);
        for (ImGuiWindow* w : g->Windows)
            if (w->Active) preActive.push_back(w->ID);   // 广播前Active=宿主自绘UI
    }
    for (auto& cb : m_uiDrawCallbacks) {
        m_drawActivityCount = 0;
        m_drawActiveExplicit = -1;
        cb.callback(cb.userdata);
        // v33活跃度: 显式声明优先; 否则按实际绘制调用自动判定 —
        // 无绘制内容 → active=false → 主循环空闲休眠优化不再被恒真阻断
        cb.active = (m_drawActiveExplicit >= 0) ? (m_drawActiveExplicit != 0)
                                                : (m_drawActivityCount > 0);
    }
    if (!g) return;
    // 广播后diff: 新增Active窗口 = 本帧lua Begin的窗口
    std::vector<ImGuiID> luaNow;
    for (ImGuiWindow* w : g->Windows) {
        if (!w->Active) continue;
        if (std::find(preActive.begin(), preActive.end(), w->ID) != preActive.end())
            continue;
        luaNow.push_back(w->ID);
    }
    // skip判定: 本帧所有lua绘制回调报告无绘制(单lua插件=on_render被跳帧)
    bool luaSkipped = !m_uiDrawCallbacks.empty();
    for (auto& cb : m_uiDrawCallbacks)
        if (cb.active) { luaSkipped = false; break; }
    if (luaSkipped) {
        // 重放上帧lua窗口画面(条等UI保持可见, 不闪)
        for (ImGuiID id : s_luaWinIds) {
            auto it = s_luaWinDrawCache.find(id);
            if (it == s_luaWinDrawCache.end()) continue;
            ImGuiWindow* w = ImGui::FindWindowByID(id);
            if (w && w->Active) continue;   // 本帧实际有绘制(异常态), 不重放
            luaReplayInject(it->second);
            g_luaReplayInjectFrames.store(1);
        }
    } else {
    // 正常帧: 全清重建缓存(条关闭等场景自然失效, 无需TTL)
    for (auto& kv : s_luaWinDrawCache) IM_DELETE(kv.second);
    s_luaWinDrawCache.clear();
    s_luaWinRects.clear();
    s_luaWinIds = std::move(luaNow);
    for (ImGuiID id : s_luaWinIds) {
        ImGuiWindow* w = ImGui::FindWindowByID(id);
        if (w && !w->DrawList->VtxBuffer.empty()) {
            s_luaWinDrawCache.emplace(id, w->DrawList->CloneOutput());
            s_luaWinRects.push_back(w->Pos.x);
            s_luaWinRects.push_back(w->Pos.y);
            s_luaWinRects.push_back(w->Size.x);
            s_luaWinRects.push_back(w->Size.y);
        }
    }
    }
}

void PluginHost::setDrawActive(bool active) {
    m_drawActiveExplicit = active ? 1 : 0;   // 广播中=当前回调; 否则下次广播生效
}

// ---- Plugin callback registration ----
void PluginHost::registerUIDraw(void(*callback)(void*), void* userdata) {
    UIDrawCallback cb;
    cb.callback = callback;
    cb.userdata = userdata;
    m_uiDrawCallbacks.push_back(cb);
}

void PluginHost::registerInput(bool(*callback)(int,int,int,int,int,void*), void* userdata) {
    InputCallback cb;
    cb.callback = callback;
    cb.userdata = userdata;
    m_inputCallbacks.push_back(cb);
}

// ============================================================================
// Lookup helpers
// ============================================================================

// (refine3#5) 容器锁内查找; 返回指针在容器后续增长时悬垂(调用方立即取
// funcs/字段, 逃逸生命周期归 refine3 项9)。插件线程经 host API 回调可达。
const LoadedPlugin* PluginHost::findByCategory(FccPluginCategory cat) const {
    std::lock_guard<std::mutex> lk(m_pluginsMutex);
    for (auto& p : m_plugins) {
        if (p.category == cat && p.initialized) return &p;
    }
    return nullptr;
}

// (refine3#5) 快照拷贝(锁内), 供 RPC/枚举等跨线程读。
std::vector<LoadedPlugin> PluginHost::pluginsSnapshot() const {
    std::lock_guard<std::mutex> lk(m_pluginsMutex);
    return m_plugins;
}

const FccVideoPluginFuncs* PluginHost::videoFuncs() const {
    return m_videoFuncs.get();
}

const FccImageProcPluginFuncs* PluginHost::imageProcFuncs() const {
    return m_imgProcFuncs.get();
}

bool PluginHost::mpvAvailable() const {
    // Standard plugin loaded OR legacy loaded
    return m_videoFuncs != nullptr || m_mpvLoaded.load(std::memory_order_acquire);
}

bool PluginHost::mpvLoading() const {
    return m_mpvLoading.load(std::memory_order_acquire);
}

bool PluginHost::mpvFailed() const {
    return m_mpvFailed.load(std::memory_order_acquire);
}

bool PluginHost::waitForMPV(int timeoutMs) {
    if (m_videoFuncs) return true;
    if (m_mpvLoaded.load(std::memory_order_acquire)) return true;
    // 序14: 等装载/失败翻转沿（条件变量即时醒，替代 Sleep(10) 轮询）
    std::unique_lock<std::mutex> lk(s_loadMu);
    s_loadCV.wait_for(lk, std::chrono::milliseconds(timeoutMs), [this] {
        return m_mpvLoaded.load(std::memory_order_acquire) ||
               m_mpvFailed.load(std::memory_order_acquire) ||
               !m_mpvLoading.load(std::memory_order_acquire);
    });
    return m_mpvLoaded.load(std::memory_order_acquire);
}

// 序14: 等插件扫描结束（格式注册完成）— 启动期/CLI 用，翻转沿即时醒。
bool PluginHost::waitForScanDone(int timeoutMs) {
    if (m_pluginsScanned.load(std::memory_order_acquire)) return true;
    std::unique_lock<std::mutex> lk(s_loadMu);
    bool done = s_loadCV.wait_for(lk, std::chrono::milliseconds(timeoutMs), [this] {
        return !m_pluginsScanning.load(std::memory_order_acquire);
    });
    return done && m_pluginsScanned.load(std::memory_order_acquire);
}

// ============================================================================
// Load / Unload — ALL plugin loading is async, never blocks startup
// ============================================================================

bool PluginHost::load(bool mpvEnabled) {
    LOGI("[Plugin] Starting async plugin loading (non-blocking)\n");

    m_pluginsScanning.store(true, std::memory_order_release);

    if (mpvEnabled) {
        m_mpvLoading.store(true, std::memory_order_release);
    }

    m_scanEntry = fcc::threads::spawn("plugin/scan", [this, mpvEnabled]() {
        try {
        std::string exeDir = getExeDir();

        // 1. Scan exe directory (top-level DLLs)
        scanPlugins(exeDir);

        // 2. Scan plugins/ subdirectory recursively (2 levels: plugins/ + plugins/*/)
        // 安装程序版从 exe 尾部文件表提取 plugins/ 到临时目录加载
        std::string pluginsDir = exeDir + "\\plugins";
        {
            std::string hooked = selfinst::hookPluginsDir();
            if (!hooked.empty()) {
                pluginsDir = hooked + "\\plugins";
                SetDllDirectoryW(fcc::utf8ToWide(pluginsDir).c_str());
                LOGD("[Plugin] installer-mode plugins dir: %s\n",
                         pluginsDir.c_str());
            }
        }
        scanPluginsRecursive(pluginsDir, 1);

        // 2b. 用户添加的本地插件目录(config plugins.localDirs; #9320):
        // 扫描其根级 fcc_*.dll, 不复制不链接。scanPlugins 内部对每目录
        // SetDllDirectory → 目录内依赖 dll 同样可解析。
        for (auto& dir : g_config.localPluginDirs) {
            if (dir.empty()) continue;
            LOGD("[Plugin] scanning local plugin dir: %s\n", dir.c_str());
            scanPlugins(dir);
        }

        m_pluginsScanning.store(false, std::memory_order_release);

        // v4: Mark scanning complete (after all plugins loaded + formats registered)
        m_pluginsScanned.store(true, std::memory_order_release);
        s_loadCV.notify_all();   // 序14: 扫描完成沿唤醒等待者

        // If mpv was enabled but failed to load, mark as failed
        // (so callers can detect the failure instead of waiting forever)
        if (mpvEnabled && !mpvAvailable()) {
            m_mpvFailed.store(true, std::memory_order_release);
            m_mpvLoading.store(false, std::memory_order_release);
            s_loadCV.notify_all();   // 序14: mpv失败沿唤醒等待者
            LOGW("[Plugin] MPV plugin was requested but not loaded — marking as failed\n");
        }
        {
            auto registeredExts = registeredExtensions();  // 锁内快照(统一风格)
            if (!registeredExts.empty()) {
                LOGI("[Plugin] Scan complete, %zu custom format(s) registered: ",
                         (unsigned)registeredExts.size());
                for (auto& ext : registeredExts) LOGD("%s ", ext.c_str());
                LOGD("\n");
            }
        }
        } catch (const std::exception& e) {
            LOGW("[Plugin] Exception in scan thread: %s\n", e.what());
        } catch (...) {
            LOGW("[Plugin] Unknown exception in scan thread, forcing flags clear\n");
        }
        // Ensure all loading flags are cleared even on exception/early return
        m_pluginsScanning.store(false, std::memory_order_release);
        m_mpvLoading.store(false, std::memory_order_release);
        s_loadCV.notify_all();   // 序14: 兜底翻转沿（异常路径不白等超时）
    });

    return true;
}

// #3115: 卸载/退出前回收所有可能正在执行插件 DLL 代码的命名线程。
// 命名约定：凡调用插件函数指针的后台线程都用这些前缀 spawn（见 worker_pool.h）。
//   plugin/  mpv 退役销毁、封面预取、媒体面板内嵌保存
//   tex/     quick/hires/zoom 解码（插件矢量与自定义格式解码链）
//   editor/  PDF 分层渲染请求（makeEditProjectForPath 可达数十秒）
static void joinPluginUserThreads(int budgetMs) {
    for (const char* pfx : {"plugin/", "tex/", "editor/"}) {
        int left = fcc::threads::joinPrefix(pfx, budgetMs);
        if (left > 0)
            LOGW("[Plugin] %s 前缀 %d 个线程未在%dms内退出，已detach(插件DLL卸载期悬垂风险)\n",
                 pfx, left, budgetMs);
    }
}

void PluginHost::unload() {
#ifdef _WIN32
    thumbgen::stopShellThumbWorker();  // (#17388) 停系统缩略图检测后台线程

    // Stop thumbnail thread pool
    s_thumbThreadRunning.store(false);
    s_fbxThumbAbort.store(true);  // 中止进行中的 FBX 缩略图加载（烘焙帧间检查点）
    s_thumbCV.notify_all();
    for (auto& t : s_thumbThreads) {
        if (t.joinable()) t.join();
    }
    s_thumbThreads.clear();

    // Wait for async scanning to finish (with timeout to avoid hang)
    // 序14(#3116): 条件变量有界等待（翻转沿即时返回，5s兜底语义不变）
    waitForScanDone(5000);
    waitForMPV(5000);
    // #3115: 标志等待后真正 join 扫描线程 — 旧版只等标志然后 FreeLibrary，
    // 超时场景线程仍在 DLL 代码里执行 = use-after-free。
    if (m_scanEntry) {
        if (!fcc::threads::joinBounded(m_scanEntry, 3000))
            LOGW("[Plugin] scan线程未在3s内退出(卡在DLL加载/插件init)，已detach\n");
        m_scanEntry = nullptr;
    }
    joinPluginUserThreads(3000);

    // 先 join 异步 media::init 后台线程（若仍在 330ms 初始化窗口内，
    // 单实例杀旧实例路径正中此窗口）— 必须在销毁 video handle / FreeLibrary
    // 之前，否则线程还在 DLL 代码里执行 mpv_initialize → use-after-free。
    media::joinInitAsync();

    // 必须在 FreeLibrary 前销毁 video handle（其内含预读线程 / VideoPlayer）
    if (m_videoFuncs && m_videoHandle && m_videoFuncs->destroy) {
        m_videoFuncs->destroy(m_videoHandle);
        m_videoHandle = nullptr;
    }

    // Shutdown standard plugins — (refine3#5) 锁内快照, 锁外调插件, 锁内清
    {
        std::vector<LoadedPlugin> snap;
        {
            std::lock_guard<std::mutex> lk(m_pluginsMutex);
            snap = m_plugins;
        }
        for (auto& p : snap) {
            if (p.initialized && p.api && p.api->shutdown) {
                p.api->shutdown();
            }
            if (p.dllHandle) FreeLibrary((HMODULE)p.dllHandle);
        }
        {
            std::lock_guard<std::mutex> lk(m_pluginsMutex);
            m_plugins.clear();
        }
    }

    m_mpvDll = nullptr; // 已在上面 FreeLibrary（与 video 插件同一句柄）
    m_mpvLoaded.store(false, std::memory_order_release);
    m_mpvFailed.store(false, std::memory_order_release);
    m_videoFuncs.reset();
    m_imgProcFuncs.reset();
    m_fileFormatFuncs.reset();
    m_displayFuncs.reset();
    m_physicsFuncs.reset();
    {
        // 清空登记表: 锁内清+版本递增(消费方失效标记→快照重建为空)
        std::lock_guard<std::mutex> lk(m_registeredExtensionsMutex);
        m_registeredExtensions.clear();
        m_registeredExtensionsVersion.fetch_add(1, std::memory_order_release);
    }
    {   // (refine3#5) 与 m_plugins 容器共锁清空
        std::lock_guard<std::mutex> lk(m_pluginsMutex);
        m_extToPluginIdx.clear();
    }
    m_displayOverrideActive = false;
    m_displayOverridePixels.clear();
}

void PluginHost::toggleMpv(bool enabled) {
    std::string exeDir = getExeDir();
    if (enabled && !mpvAvailable()) {
        // Re-scan all plugin locations
        scanPlugins(exeDir);
        std::string pluginsDir = exeDir + "\\plugins";
        // 安装程序版 → 尾部提取的临时 plugins 目录
        {
            std::string hooked = selfinst::hookPluginsDir();
            if (!hooked.empty()) pluginsDir = hooked + "\\plugins";
        }
        scanPluginsRecursive(pluginsDir, 1);
    } else if (!enabled && mpvAvailable()) {
        // 清除图片列表中的视频
        for (int i = (int)g_viewer.images.size() - 1; i >= 0; i--) {
            if (ImageList::isVideoFile(g_viewer.images.entry(i).path)) {
                g_viewer.images.removeAt(i);
            }
        }
        // Unload mpv plugin
        if (m_videoFuncs && m_videoHandle && m_videoFuncs->destroy) {
            m_videoFuncs->destroy(m_videoHandle);
            m_videoHandle = nullptr;
        }
        // (refine3#5) 两阶段: 锁内收集 video 插件(api/dllHandle), 锁外调插件
        // (shutdown/FreeLibrary, 防重入死锁), 再锁内按类别擦除。
        struct VidPlugin { bool initialized; const FccPluginApi* api; void* dll; };
        std::vector<VidPlugin> vid;
        {
            std::lock_guard<std::mutex> lk(m_pluginsMutex);
            for (const auto& it : m_plugins)
                if (it.category == FCC_CAT_VIDEO)
                    vid.push_back({it.initialized, it.api, it.dllHandle});
        }
        for (auto& v : vid) {
            if (v.initialized && v.api && v.api->shutdown) v.api->shutdown();
            if (v.dll) FreeLibrary((HMODULE)v.dll);
        }
        {
            std::lock_guard<std::mutex> lk(m_pluginsMutex);
            m_plugins.erase(std::remove_if(m_plugins.begin(), m_plugins.end(),
                             [](const LoadedPlugin& p) { return p.category == FCC_CAT_VIDEO; }),
                            m_plugins.end());
        }
        m_mpvDll = nullptr;
        m_videoFuncs.reset();
        m_mpvLoaded.store(false, std::memory_order_release);
    }
}

// ============================================================================
// v4 PluginHost method implementations
// ============================================================================

const FccFileFormatPluginFuncs* PluginHost::fileFormatFuncs() const {
    return m_fileFormatFuncs.get();
}

const FccDisplayPluginFuncs* PluginHost::displayFuncs() const {
    return m_displayFuncs.get();
}

const FccPhysicsPluginFuncs* PluginHost::physicsFuncs() const {
    return m_physicsFuncs.get();
}

const FccFileFormatPluginFuncs* PluginHost::findFileFormatPlugin(const char* ext) const {
    if (!ext) return nullptr;
    // Convert to lowercase with dot
    std::string e = ext;
    if (e.empty()) return nullptr;
    if (e[0] != '.') e = "." + e;
    for (auto& c : e) c = (char)tolower(c);

    const FccFileFormatPluginFuncs* ff = nullptr;
    bool found = false;
    {   // (refine3#5) 容器锁内完成查找+索引取 funcs(指向 DLL 静态内存, 锁外安全)
        std::lock_guard<std::mutex> lk(m_pluginsMutex);
        auto it = m_extToPluginIdx.find(e);
        if (it != m_extToPluginIdx.end()) {
            found = true;
            int idx = it->second;
            if (idx >= 0 && idx < (int)m_plugins.size()) {
                const auto& p = m_plugins[idx];
                if (p.api && p.api->funcs && p.category == FCC_CAT_FILE_FORMAT)
                    ff = static_cast<const FccFileFormatPluginFuncs*>(p.api->funcs);
            }
        }
    }
    if (!found) return nullptr;   // 未登记扩展名(原语义: nullptr 非兜底)
    return ff ? ff : m_fileFormatFuncs.get();
}

char* PluginHost::makeEditProjectForPath(const char* path) {
    if (!path || !*path) return nullptr;
    const char* dot = strrchr(path, '.');
    if (!dot) return nullptr;
    std::string e = dot;
    for (auto& c : e) c = (char)tolower(c);
    // 剥离虚拟页后缀: 扩展名之后遇到的 "#" 起即 #pN 后缀
    auto hash = e.find('#');
    if (hash != std::string::npos) e.resize(hash);
    const FccFileFormatPluginFuncs* ff = nullptr;
    {   // (refine3#5) 容器锁内取 funcs(调用线程与扫描线程并发安全)
        std::lock_guard<std::mutex> lk(m_pluginsMutex);
        auto it = m_extToPluginIdx.find(e);
        if (it != m_extToPluginIdx.end()) {
            int idx = it->second;
            if (idx >= 0 && idx < (int)m_plugins.size()) {
                const auto& p = m_plugins[idx];
                if (p.api && p.category == FCC_CAT_FILE_FORMAT && p.api->version >= 47)
                    ff = static_cast<const FccFileFormatPluginFuncs*>(p.api->funcs);
            }
        }
    }
    // (#3026) 未登记扩展名(宿主原生 .fcc/.ora 等)不兜底调插件: 首个 v47 文件
    // 格式插件会按 stem 撞名命中自己的 .fcc_cache 派生缓存, 把用户打开的原生
    // 工程顶替成旧缓存(其编辑源 PDF 可能已删 → 保存写回必失败)。契约: 插件
    // 注册格式经登记表分发, 未登记 = 原生格式 → null 走宿主原路径。
    if (!ff || !ff->make_edit_project) return nullptr;
    // 原始 path(含 #pN)传给插件 — 插件自行解析页号
    // 注意: 插件返回静态/线程局部缓冲, 本函数立即 strdup 拷贝(锁外无竞态窗口
    // 的前提是插件缓冲 thread_local — pdf 插件 #2961 修复), 拷贝后再返回。
    const char* proj = ff->make_edit_project(path);
    if (!proj || !*proj) return nullptr;
    LOGI("[Plugin] 编辑工程已生成: %s\n", proj);
    char* out = _strdup(proj);
    return out;
}

bool PluginHost::saveBackToSource(const char* srcPath, const char* projPath) {
    if (!srcPath || !projPath) return false;
    const char* dot = strrchr(srcPath, '.');
    if (!dot) return false;
    std::string e = dot;
    for (auto& c : e) c = (char)tolower(c);
    // 剥离虚拟页后缀(同 makeEditProjectForPath)
    auto hash = e.find('#');
    if (hash != std::string::npos) e.resize(hash);
    const FccFileFormatPluginFuncs* ff = nullptr;
    {   // (refine3#5) 容器锁内取 funcs(调用线程与扫描线程并发安全)
        std::lock_guard<std::mutex> lk(m_pluginsMutex);
        auto it = m_extToPluginIdx.find(e);
        if (it != m_extToPluginIdx.end()) {
            int idx = it->second;
            if (idx >= 0 && idx < (int)m_plugins.size()) {
                const auto& p = m_plugins[idx];
                if (p.api && p.category == FCC_CAT_FILE_FORMAT && p.api->version >= 47)
                    ff = static_cast<const FccFileFormatPluginFuncs*>(p.api->funcs);
            }
        }
    }
    // (#3026) 同 makeEditProjectForPath: 未登记扩展名不兜底(找不到=不支持)
    if (!ff || !ff->save_back_to_source) return false;
    int ok = ff->save_back_to_source(srcPath, projPath);
    LOGI("[Plugin] 写回源文件 %s: %s\n", srcPath, ok ? "成功" : "失败");
    return ok != 0;
}

// 插件"可写回源格式": 遍历登记扩展名 → 定位其插件(须 v47 且 save_back_to_source
// 非空)。只读解码器(heic 类, 无写回)不进清单 → 保存对话框不出现该类型。
std::vector<PluginHost::EditProviderFormat> PluginHost::editProviderFormats() const {
    std::vector<EditProviderFormat> out;
    for (const auto& ext : registeredExtensions()) {   // 锁内快照(已规范小写带点)
        // (refine3#5) 容器锁内完成 ext→plugin 查找(段内无插件函数调用)
        std::lock_guard<std::mutex> lk(m_pluginsMutex);
        auto it = m_extToPluginIdx.find(ext);
        if (it == m_extToPluginIdx.end()) continue;
        int idx = it->second;
        if (idx < 0 || idx >= (int)m_plugins.size()) continue;
        const auto& p = m_plugins[idx];
        if (!p.api || !p.api->funcs || p.category != FCC_CAT_FILE_FORMAT ||
            p.api->version < 47) continue;
        const auto* ff = static_cast<const FccFileFormatPluginFuncs*>(p.api->funcs);
        if (!ff->save_back_to_source) continue;
        EditProviderFormat f;
        f.ext = ext;
        f.pluginName = p.name;
        out.push_back(std::move(f));
    }
    return out;
}

bool PluginHost::isEditProviderExt(const std::string& ext) const {
    std::string e = ext;
    if (e.empty()) return false;
    if (e[0] != '.') e = "." + e;
    for (auto& c : e) c = (char)tolower(c);
    auto hash = e.find('#');   // 虚拟页后缀(同 saveBackToSource 口径)
    if (hash != std::string::npos) e.resize(hash);
    for (const auto& f : editProviderFormats())
        if (f.ext == e) return true;
    return false;
}

// 通用多页页数查询: 扩展名→文件格式插件→page_count。路径可带 #pN 页
// 后缀(虚拟条目), 后缀在扩展名之前剥离。
int PluginHost::getPageCountForPath(const char* path) {
    if (!path || !*path) return 0;
    const char* dot = strrchr(path, '.');
    if (!dot) return 0;
    std::string e = dot;
    // 剥离虚拟页后缀: 扩展名起点之后遇到的 "#p" 即后缀起点
    auto hash = e.find('#');
    if (hash != std::string::npos) e.resize(hash);
    for (auto& c : e) c = (char)tolower(c);
    const FccFileFormatPluginFuncs* ff = nullptr;
    {   // (refine3#5) 容器锁内取 funcs(插件函数调用在锁外)
        std::lock_guard<std::mutex> lk(m_pluginsMutex);
        auto it = m_extToPluginIdx.find(e);
        if (it != m_extToPluginIdx.end()) {
            int idx = it->second;
            if (idx >= 0 && idx < (int)m_plugins.size()) {
                const auto& p = m_plugins[idx];
                if (p.api && p.category == FCC_CAT_FILE_FORMAT)
                    ff = static_cast<const FccFileFormatPluginFuncs*>(p.api->funcs);
            }
        }
    }
    // (#3026) 未登记扩展名不兜底(找不到=不支持)
    if (!ff || !ff->page_count) return 0;
    // 传给插件的路径剥掉 #pN 后缀(物理文件路径, 含扩展名)
    std::string realPath(path);
    auto hashPos = realPath.find("#p");
    if (hashPos != std::string::npos) realPath.resize(hashPos);
    const int n = ff->page_count(realPath.c_str());
    LOGD("[PluginHost][pg] getPageCountForPath: ext=[%s] real=%s → %d\n",
             e.c_str(), realPath.c_str(), n);
    return n;
}

// 通用指定页提取: 剥 #pN 后缀后调插件 extract_page(pageIndex)。
bool PluginHost::extractPageForPath(const char* path, int pageIndex,
                                    uint8_t** outPixels, int* outW, int* outH) {
    if (!path || pageIndex < 0 || !outPixels) return false;
    const char* dot = strrchr(path, '.');
    if (!dot) return false;
    std::string e = dot;
    auto hash = e.find('#');
    if (hash != std::string::npos) e.resize(hash);
    for (auto& c : e) c = (char)tolower(c);
    const FccFileFormatPluginFuncs* ff = nullptr;
    {   // (refine3#5) 容器锁内取 funcs(插件函数调用在锁外)
        std::lock_guard<std::mutex> lk(m_pluginsMutex);
        auto it = m_extToPluginIdx.find(e);
        if (it != m_extToPluginIdx.end()) {
            int idx = it->second;
            if (idx >= 0 && idx < (int)m_plugins.size()) {
                const auto& p = m_plugins[idx];
                if (p.api && p.category == FCC_CAT_FILE_FORMAT)
                    ff = static_cast<const FccFileFormatPluginFuncs*>(p.api->funcs);
            }
        }
    }
    // (#3026) 未登记扩展名不兜底(找不到=不支持)
    if (!ff || !ff->extract_page) return false;
    std::string realPath(path);
    auto hashPos = realPath.find("#p");
    if (hashPos != std::string::npos) realPath.resize(hashPos);
    return ff->extract_page(realPath.c_str(), pageIndex, outPixels, outW, outH);
}

bool PluginHost::isExtensionSupported(const std::string& ext) const {
    std::string e = ext;
    if (e.empty()) return false;
    if (e[0] != '.') e = "." + e;
    for (auto& c : e) c = (char)tolower(c);
    std::lock_guard<std::mutex> lk(m_registeredExtensionsMutex);
    for (auto& reg : m_registeredExtensions) {
        if (reg == e) return true;
    }
    return false;
}

std::vector<std::string> PluginHost::registeredExtensions() const {
    // 锁内拷贝快照: 与登记写入(扫描线程/toggleMpv重扫)互斥 —
    // 旧版返回裸引用供消费方遍历, 写入方并发push_back为数据竞争(UB)
    std::lock_guard<std::mutex> lk(m_registeredExtensionsMutex);
    return m_registeredExtensions;
}

void PluginHost::registerExtension(const std::string& ext) {
    std::string e = ext;
    if (e.empty()) return;
    if (e[0] != '.') e = "." + e;
    for (auto& c : e) c = (char)tolower(c);
    // push登记: 锁内去重写入+版本递增 — 登记时机=插件加载(register_format
    // 回调/格式探查)或运行期重扫; 版本号即消费方(设置UI)失效标记
    std::lock_guard<std::mutex> lk(m_registeredExtensionsMutex);
    for (auto& reg : m_registeredExtensions) {
        if (reg == e) return;
    }
    m_registeredExtensions.push_back(e);
    m_registeredExtensionsVersion.fetch_add(1, std::memory_order_release);
}

// ---- v5: Plugin keybind registration ----
void PluginHost::registerPluginKeybindAction(const char* actionId, const char* label,
                                              const char* category,
                                              void (*callback)(const char*, void*),
                                              void* userdata) {
    if (!actionId || !label || !category) return;
    keybinds().registerPluginAction(actionId, label, category, callback, userdata);
}

void PluginHost::registerPluginKeybindBinding(const char* actionId, int inputType,
                                               int key, int mods, const char* display) {
    if (!actionId || !display) return;
    BindInputType bit = BindInputType::Keyboard;
    if (inputType == 1) bit = BindInputType::Mouse;
    else if (inputType == 2) bit = BindInputType::Wheel;
    // (#3049 序3) 通用输入方式: 3=鼠标手势/4=手写笔/5=触摸/6=手柄(key=手势码或按钮索引)
    else if (inputType == 3) bit = BindInputType::Gesture;
    else if (inputType == 4) bit = BindInputType::Pen;
    else if (inputType == 5) bit = BindInputType::Touch;
    else if (inputType == 6) bit = BindInputType::Gamepad;
    keybinds().registerPluginBinding(actionId, bit, key, mods, display);
}

void PluginHost::setCommandLine(int argc, char** argv) {
    m_cmdLineArgs.clear();
    m_cmdLineArgPtrs.clear();
    for (int i = 0; i < argc && argv && argv[i]; i++) {
        m_cmdLineArgs.push_back(argv[i]);
    }
    for (auto& s : m_cmdLineArgs) {
        m_cmdLineArgPtrs.push_back(s.c_str());
    }
}

int PluginHost::getArgc() const {
    return (int)m_cmdLineArgPtrs.size();
}

const char* PluginHost::getArgv(int index) const {
    if (index < 0 || index >= (int)m_cmdLineArgPtrs.size()) return nullptr;
    return m_cmdLineArgPtrs[index];
}

bool PluginHost::hasArg(const char* name) const {
    if (!name) return false;
    std::string flag = name;
    if (flag[0] != '-') flag = "--" + flag;
    for (auto& arg : m_cmdLineArgs) {
        // Match --flag or --flag=anything
        if (arg == flag) return true;
        if (arg.size() > flag.size() && arg.compare(0, flag.size(), flag) == 0
            && arg[flag.size()] == '=') return true;
    }
    return false;
}

const char* PluginHost::getArgValue(const char* key) const {
    if (!key) return nullptr;
    std::string flag = key;
    if (flag[0] != '-') flag = "--" + flag;
    for (auto& arg : m_cmdLineArgs) {
        // Match --key=value
        if (arg.size() > flag.size() + 1
            && arg.compare(0, flag.size(), flag) == 0
            && arg[flag.size()] == '=') {
            size_t valStart = flag.size() + 1;
            // Return pointer into the stored string
            // Need to find the value part in m_cmdLineArgs (which owns the data)
            // This is safe as long as m_cmdLineArgs is not modified
            static thread_local std::string s_val;
            s_val = arg.substr(valStart);
            return s_val.c_str();
        }
    }
    return nullptr;
}

// ---- Display override support ----
bool PluginHost::setDisplayOverride(const uint8_t* rgba, int w, int h) {
    return setDisplayOverrideSrc(rgba, w, h, nullptr);
}

bool PluginHost::setDisplayOverrideSrc(const uint8_t* rgba, int w, int h,
                                       const char* sourcePath) {
    if (!rgba || w <= 0 || h <= 0) return false;
    const size_t size = (size_t)w * (size_t)h * 4u;
    // 相同像素不递增 version：避免音乐封面重复 set → musicOvrChanged → 柔体连环 rebuild
    if (m_displayOverrideActive && w == m_displayOverrideW &&
        h == m_displayOverrideH && m_displayOverridePixels.size() == size &&
        m_displayOverrideSource == (sourcePath ? sourcePath : "") &&
        memcmp(m_displayOverridePixels.data(), rgba, size) == 0) {
        return true;
    }
    m_displayOverridePixels.resize(size);
    memcpy(m_displayOverridePixels.data(), rgba, size);
    m_displayOverrideW = w;
    m_displayOverrideH = h;
    m_displayOverrideSource = sourcePath ? sourcePath : "";
    m_displayOverrideActive = true;
    m_displayOverrideVersion++;
    g_viewer.needsUpdate = true;
    return true;
}

void PluginHost::clearDisplayOverride() {
    m_displayOverrideActive = false;
    m_displayOverridePixels.clear();
    m_displayOverrideW = 0;
    m_displayOverrideH = 0;
    m_displayOverrideSource.clear();
    m_displayOverrideVersion++;
    g_viewer.needsUpdate = true;
}

const uint8_t* PluginHost::displayOverridePixels(int* w, int* h) const {
    if (!m_displayOverrideActive) return nullptr;
    if (w) *w = m_displayOverrideW;
    if (h) *h = m_displayOverrideH;
    return m_displayOverridePixels.data();
}

void PluginHost::setDisplayTextureHandle(unsigned int handle, int w, int h) {
    m_displayTexHandle = handle;
    m_displayTexW = w;
    m_displayTexH = h;
    g_viewer.needsUpdate = true;
}

void PluginHost::getDisplayTextureHandle(unsigned int* handle, int* w, int* h) const {
    if (handle) *handle = m_displayTexHandle;
    if (w) *w = m_displayTexW;
    if (h) *h = m_displayTexH;
}

void PluginHost::setBassBurstDrive(float intensity01, float remainSec) {
    if (remainSec <= 0.0f) {
        m_bassBurstIntensity = 0.0f;
        m_bassBurstRemain = 0.0f;
        return;
    }
    if (intensity01 < 0.0f) intensity01 = 0.0f;
    if (intensity01 > 1.0f) intensity01 = 1.0f;
    m_bassBurstIntensity = intensity01;
    m_bassBurstRemain = remainSec;
}

float PluginHost::bassBurstEmitMult() const {
    if (m_bassBurstRemain <= 0.0f) return 1.0f;
    // 树叶/花瓣等数量与发射率:
    //   低音力度较低 (t=0): 原×2 → ×3 → ×6
    //   低音力度最高 (t=1): 原×16 → ×2 → ×32
    return 6.0f + 26.0f * m_bassBurstIntensity;
}

// ---- SoundField impacts ----
void PluginHost::addSoundFieldImpact(float x, float y, float force) {
    std::lock_guard<std::mutex> lock(m_soundFieldMutex);
    m_soundFieldImpacts.emplace_back(x, y, force);
}

// ---- v29: Lyrics rebuild requests ----
std::vector<std::string> PluginHost::consumeRebuildLyrics() {
    std::lock_guard<std::mutex> lk(s_rebuildLyricsMutex);
    std::vector<std::string> out;
    out.swap(s_rebuildLyricsQueue);
    return out;
}

std::vector<std::tuple<float, float, float>> PluginHost::consumeSoundFieldImpacts() {
    std::lock_guard<std::mutex> lock(m_soundFieldMutex);
    std::vector<std::tuple<float, float, float>> result;
    result.swap(m_soundFieldImpacts);
    return result;
}

// ---- Physics plugin hooks ----
bool PluginHost::hasCustomPhysics() const {
    return m_physicsFuncs && m_physicsFuncs->custom_step;
}

bool PluginHost::customPhysicsStep(double curTime, float dt) {
    if (!hasCustomPhysics()) return false; // 当前无注册者=恒false路径
    extern SoftBodyDeformer g_softbody;
    // positions=内部裸指针交给插件回调 — 本函数只从主线程调用(main_dx11物理步),
    // 与 lua worker physics cb/异步rebuild move 竞争 g_softbody。锁序铁律
    // (softbody.h): s_rebuildMutex→sb; 主线程单拿sb无嵌套。回调内禁止拿任何其他锁。
    extern std::recursive_mutex g_sbDataMutex;
    std::lock_guard<std::recursive_mutex> lk(g_sbDataMutex);
    float* positions = g_softbody.particles.empty() ? nullptr : &g_softbody.particles[0].px;
    float* velocities = nullptr;  // Velocities computed implicitly in Verlet
    return m_physicsFuncs->custom_step(curTime, dt, positions, velocities,
                                       (int)g_softbody.particles.size());
}

void PluginHost::physicsPreUpdate(double curTime, float dt) {
    if (m_physicsFuncs && m_physicsFuncs->pre_update) {
        m_physicsFuncs->pre_update(curTime, dt);
    }
}

void PluginHost::physicsPostUpdate(double curTime, float dt) {
    if (m_physicsFuncs && m_physicsFuncs->post_update) {
        m_physicsFuncs->post_update(curTime, dt);
    }
}

// ---- v6: Command dispatch ----
int PluginHost::tryCommand(int argc, char** argv) {
    if (argc < 2 || argv[1][0] == '-') return -1;

    std::string subcmd = argv[1];
    // A subcommand has no path separators and no dot (not a filename)
    if (subcmd.find('/') != std::string::npos ||
        subcmd.find('\\') != std::string::npos ||
        subcmd.find('.') != std::string::npos)
        return -1;  // 像文件名而非子命令: 走正常启动流程

    // Synchronous plugin scan for command mode (no async thread, no window)
    setCommandLine(argc, argv);
    std::string exeDir = getExeDir();
    scanPlugins(exeDir);
    std::string pluginsDir = exeDir + "\\plugins";
    // 安装程序版 → 尾部提取的临时 plugins 目录
    {
        std::string hooked = selfinst::hookPluginsDir();
        if (!hooked.empty()) pluginsDir = hooked + "\\plugins";
    }
    scanPluginsRecursive(pluginsDir, 1);
    // 用户本地插件目录(#9320) — CLI 命令分发同样可见
    for (auto& dir : g_config.localPluginDirs) {
        if (!dir.empty()) scanPlugins(dir);
    }

    // Try each plugin's handle_command
    int r = dispatchCommand(argc, argv);
    if (r >= 0) {
        // Shutdown any initialized plugins — (refine3#5) 锁内快照/锁外调/锁内清
        std::vector<LoadedPlugin> snap;
        {
            std::lock_guard<std::mutex> lk(m_pluginsMutex);
            snap = m_plugins;
        }
        for (auto& p : snap) {
            if (p.initialized && p.api && p.api->shutdown)
                p.api->shutdown();
        }
        {
            std::lock_guard<std::mutex> lk(m_pluginsMutex);
            m_plugins.clear();
        }
        return r;  // 已处理: 透传插件命令退出码(#3110)
    }

    // Not handled — clean up and fall through to normal launch
    // (refine3#5) 锁内快照/锁外调/锁内清(与上分支同型)
    {
        std::vector<LoadedPlugin> snap;
        {
            std::lock_guard<std::mutex> lk(m_pluginsMutex);
            snap = m_plugins;
        }
        for (auto& p : snap) {
            if (p.initialized && p.api && p.api->shutdown)
                p.api->shutdown();
        }
        {
            std::lock_guard<std::mutex> lk(m_pluginsMutex);
            m_plugins.clear();
        }
    }
    return -1;  // 未处理: 走正常启动流程
}

int PluginHost::dispatchCommand(int argc, char** argv) {
    // (refine3#5) 锁内快照 api 指针(DLL 静态内存), 锁外调 handle_command
    std::vector<const FccPluginApi*> apis;
    {
        std::lock_guard<std::mutex> lk(m_pluginsMutex);
        apis.reserve(m_plugins.size());
        for (const auto& p : m_plugins)
            if (p.api) apis.push_back(p.api);
    }
    for (const FccPluginApi* api : apis) {
        if (!api->handle_command) continue;
        int r = api->handle_command(argc, argv);
        if (r >= 0) return r;  // handled (0=success, >0=error but recognized)
    }
    return -1;  // no plugin handled it
}

bool PluginHost::getThumbnailRaw(const char* path, int maxDim,
                                 std::vector<uint8_t>& outRgba, int& outW, int& outH,
                                 int timeoutMs) {
    if (!path || !path[0] || maxDim <= 0) return false;
    // (#3738) 等待/查找键必须与发布键同规范化: cb_request_thumbnail_pri 与
    // publishThumbReady/Failed 均以 normThumbKey('\''→'/' + 小写) 入键, 此处若用
    // 原样路径("C:\...")等待, 与规范化键("c:/...")永不匹配 → 恒超时(视频缩略图
    // --gen-thumb 每文件白耗满 timeoutMs)。
    std::string spath = normThumbKey(path);

    // 1. Request via the same pipeline the Lua filmstrip uses
    cb_request_thumbnail_pri(spath.c_str(), maxDim, 9999);

    // 2. Wait for completion — 序14: 条件变量等 ready/failed 发布沿（即时醒，
    //    替代 Sleep(10) 轮询；超时语义不变）
    ThumbEntry entry;
    std::unique_lock<std::mutex> lk(s_thumbMutex);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    bool settled = s_thumbReadyCV.wait_until(lk, deadline, [&spath] {
        auto it = s_thumbCache.find(spath);
        return it != s_thumbCache.end() && (it->second.ready || it->second.failed);
    });
    if (!settled) return false;
    auto it = s_thumbCache.find(spath);
    if (it == s_thumbCache.end()) return false;
    if (it->second.failed) {
        s_thumbCache.erase(it);
        return false;
    }
    entry = it->second;
    s_thumbCache.erase(it);   // Remove from cache (like poll does)
    outRgba = std::move(entry.pixels);
    outW = entry.w;
    outH = entry.h;
    return !outRgba.empty() && outW > 0 && outH > 0;
}

bool PluginHost::requestAndPollThumbnail(const char* path, int maxDim,
                                         unsigned int* outTexId, int* outW, int* outH,
                                         std::vector<uint8_t>* outPixels,
                                         int timeoutMs) {
    if (!path || !path[0] || maxDim <= 0 || !outTexId) return false;
    std::string spath = normThumbKey(path);  // (#3738) 同 getThumbnailRaw: 等待键须与发布键同规范化

    // 1. Request via the same pipeline the Lua filmstrip uses (request_thumbnail)
    cb_request_thumbnail_pri(spath.c_str(), maxDim, 9999);

    // 2. Wait for ready in the internal cache — 序14: 条件变量等发布沿（即时醒）
    std::unique_lock<std::mutex> lk(s_thumbMutex);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    bool settled = s_thumbReadyCV.wait_until(lk, deadline, [&spath] {
        auto it = s_thumbCache.find(spath);
        return it != s_thumbCache.end() && (it->second.ready || it->second.failed);
    });
    if (!settled) return false;
    auto cit = s_thumbCache.find(spath);
    if (cit == s_thumbCache.end()) return false;
    if (cit->second.failed) return false;
    // Copy pixels BEFORE polling (poll erases the cache entry)
    if (outPixels) *outPixels = cit->second.pixels;
    if (outW) *outW = cit->second.w;
    if (outH) *outH = cit->second.h;
    lk.unlock();

    // 3. Poll via the EXACT filmstrip function (poll_thumbnail → dx11CreateTexture)
    int w = 0, h = 0, ow = 0, oh = 0;
    double dur = -1.0;
    unsigned int tex = cb_poll_thumbnail(spath.c_str(), &w, &h, &ow, &oh, &dur);
    if (tex > 0) {
        *outTexId = tex;
        if (outW) *outW = w;
        if (outH) *outH = h;
        return true;
    }
    return false;
}

void PluginHost::requestThumbnailRaw(const char* path, int maxDim) {
    if (!path || !path[0]) return;
    if (maxDim <= 0) maxDim = 256;
    cb_request_thumbnail_pri(path, maxDim, 9999);
}

// (refine3#5) 容器锁内定位 lua_bridge 模块句柄; GetProcAddress/导出调用在锁外。
void* PluginHost::luaBridgeModule() const {
    std::lock_guard<std::mutex> lk(m_pluginsMutex);
    for (const auto& p : m_plugins)
        if (p.dllHandle && p.name == "lua_bridge") return p.dllHandle;
    return nullptr;
}

int64_t PluginHost::luaExec(const char* code) {
    if (!code || !code[0]) return -1;
    void* mod = luaBridgeModule();
    if (mod) {
        typedef int64_t(WINAPI* LUA_EXEC_FN)(const char*);
        auto fn = (LUA_EXEC_FN)GetProcAddress((HMODULE)mod, "fcc_lua_exec");
        if (fn) return fn(code);
    }
    return -1;
}

int64_t PluginHost::luaPoll(char* buf, int bufSize) {
    if (!buf || bufSize <= 0) return 0;
    void* mod = luaBridgeModule();
    if (mod) {
        typedef int64_t(WINAPI* LUA_POLL_FN)(char*, int);
        auto fn = (LUA_POLL_FN)GetProcAddress((HMODULE)mod, "fcc_lua_poll");
        if (fn) return fn(buf, bufSize);
    }
    return 0;
}

// (#15387) lua 语法检查转发: fcc_lua_check_syntax(插件内 scratch lua_State
// 仅编译)。-1=插件缺席/老 dll 无导出(调用方按不可判定处理, 不报错误)。
int PluginHost::luaCheckSyntax(const char* code, char* errBuf, int errSize) {
    if (!code || !errBuf || errSize <= 0) return -1;
    void* mod = luaBridgeModule();
    if (mod) {
        typedef int64_t(WINAPI* LUA_CHECK_FN)(const char*, char*, int);
        auto fn = (LUA_CHECK_FN)GetProcAddress((HMODULE)mod, "fcc_lua_check_syntax");
        if (fn) return (int)fn(code, errBuf, errSize);
    }
    return -1;
}

int PluginHost::luaBusy() const {
    void* mod = luaBridgeModule();
    if (mod) {
        typedef int64_t(WINAPI* LUA_BUSY_FN)(void);
        auto fn = (LUA_BUSY_FN)GetProcAddress((HMODULE)mod, "fcc_lua_busy");
        if (fn) return fn() > 0 ? 1 : 0;
    }
    return 0;
}

bool PluginHost::luaBootDone() const {
    // 无 lua 插件 / 老版 dll 无导出 → 视为完成(等不到信号, 由调用方
    // 超时+luaBusy 兜底, 不永久阻塞 gen 流程)。
    void* mod = luaBridgeModule();
    if (mod) {
        typedef int64_t(WINAPI* LUA_BOOT_DONE_FN)(void);
        auto fn =
            (LUA_BOOT_DONE_FN)GetProcAddress((HMODULE)mod, "fcc_lua_boot_done");
        if (fn) return fn() != 0;
    }
    return true;
}

void PluginHost::requestThumbnailPri(const char* path, int maxDim, int priority) {
    cb_request_thumbnail_pri(path, maxDim, priority);
}

// ---- Auto-test: thumbnail cache statistics ----
PluginHost::ThumbCacheStats PluginHost::getThumbCacheStats() {
    ThumbCacheStats s;
    {
        std::lock_guard<std::mutex> lk(s_thumbMutex);
        for (auto& [k, e] : s_thumbCache) {
            s.totalInCache++;
            if (e.ready) s.ready++;
            if (e.processing) s.processing++;
            if (e.failed) s.failed++;
        }
    }
    {
        std::lock_guard<std::mutex> lk(s_thumbQueueMutex);
        s.queueSize = (int)s_thumbQueue.size();
    }
    s.cumulativeReady = s_thumbTotalReady.load();
    s.cumulativeFailed = s_thumbTotalFailed.load();
    return s;
}

std::vector<std::string> PluginHost::getCompletedThumbPaths() {
    std::lock_guard<std::mutex> lk(s_completedMu);
    return s_completedOrder;
}

std::vector<std::string> PluginHost::sampleReadyThumbPaths(int maxCount) {
    std::vector<std::string> result;
    std::lock_guard<std::mutex> lk(s_thumbMutex);
    for (auto& [k, e] : s_thumbCache) {
        if (e.ready && !e.pixels.empty()) {
            result.push_back(k);
            if ((int)result.size() >= maxCount) break;
        }
    }
    return result;
}

bool PluginHost::peekThumbnailPixels(const char* path,
                                     std::vector<uint8_t>& outRgba, int& outW, int& outH) {
    if (!path || !path[0]) return false;
    std::string spath = normThumbKey(path);  // (#3738) 查找键须与发布键同规范化
    std::lock_guard<std::mutex> lk(s_thumbMutex);
    auto it = s_thumbCache.find(spath);
    if (it == s_thumbCache.end() || !it->second.ready) return false;
    outRgba = it->second.pixels;  // copy (don't consume)
    outW = it->second.w;
    outH = it->second.h;
    return !outRgba.empty() && outW > 0 && outH > 0;
}

#endif
