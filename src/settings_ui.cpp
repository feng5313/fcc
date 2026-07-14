// ============================================================================
// icc Settings UI Implementation
// ============================================================================
#include "settings_ui.h"
#include "viewer.h"
#include "i18n.h"
#include "keybind_system.h"
#include "input_handler.h" // saveVideoFrame
#include "plugins/plugin_host.h"
#include "image_ops.h"
#include "image_save.h"
#include "softbody_render.h"
#include "file_association.h"
#include "test_runner.h"
#include "log.h"

#include <nlohmann/json.hpp>
#include <imgui.h>
#include <algorithm>
#include <fstream>
#include <filesystem>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include "platform_win32.h"
#endif

using json = nlohmann::json;

// Globals
bool g_contextMenuTriggered = false;
float g_contextMenuX = 0, g_contextMenuY = 0;

// 右键菜单触发时的上下文快照（菜单弹出后 hoverCurveIdx 会失效）
static int s_menuCurveIdx = -1;       // 触发时悬停的曲线索引
static ImVec2 s_menuMouseNorm(0, 0);  // 触发时的归一化鼠标坐标

static bool s_settingsOpen = false;
static std::string s_jsonPath;       // icc.json path
static std::string s_langJsonPath;   // language.json path
static json s_userSettings;  // user overrides from icc.json

// Tab selection
enum class SettingsTab { General, Physics, Input, Plugins };
static SettingsTab s_currentTab = SettingsTab::General;
static bool s_forceTabSwitch = false;  // one-shot: force switch next frame

// Public version: open settings to a specific tab
void openSettingsToTab(int tab) {
    s_currentTab = static_cast<SettingsTab>(tab);
    s_forceTabSwitch = true;
    s_settingsOpen = true;
}
// Note: tab index 0=General, 1=Physics, 2=Input, 3=Plugins

// ============================================================================
// Load / Save icc.json
// ============================================================================
// Serialize g_config into JSON
static json configToJson() {
    json j;
    // Display
    j["display"]["preload_count"] = g_config.preloadCount;
    j["display"]["fit_margin"] = g_config.fitMargin;
    j["display"]["mesh_divisions"] = g_config.meshDivisions;
    j["display"]["info_bar_duration_ms"] = g_config.infoBarDurationMs;
    j["display"]["jpeg_quality"] = g_config.jpegQuality;
    j["display"]["video_panel_height"] = g_config.videoPanelHeight;
    // Shadow
    j["shadow"]["enabled"] = g_config.shadowEnabled;
    j["shadow"]["blur"] = g_config.shadowBlur;
    j["shadow"]["opacity"] = g_config.shadowOpacity;
    j["shadow"]["spread"] = g_config.shadowSpread;
    // Zoom
    j["zoom"]["min_scale"] = g_config.minScale;
    j["zoom"]["speed_factor"] = g_config.zoomSpeedFactor;
    j["zoom"]["wheel_factor"] = g_config.wheelZoomFactor;
    j["zoom"]["keyboard_factor"] = g_config.keyboardZoomFactor;
    j["zoom"]["ctrl_speed"] = g_config.ctrlZoomSpeed;
    j["zoom"]["anim_duration"] = g_config.zoomAnimDuration;
    // Interaction
    j["interaction"]["click_threshold_ms"] = g_config.clickThresholdMs;
    j["interaction"]["drag_threshold"] = g_config.dragThreshold;
    j["interaction"]["key_hold_delay"] = g_config.keyHoldDelay;
    j["interaction"]["key_repeat_rate"] = g_config.keyRepeatRate;
    j["interaction"]["small_image_skip_ratio"] = g_config.smallImageSkipRatio;
    // Physics - softbody
    j["softbody"]["enabled"] = g_config.sbEnabled;
    j["softbody"]["gravity"] = g_config.sbGravity;
    j["softbody"]["physics_fps"] = g_config.physicsFps;
    j["softbody"]["scale"] = g_config.sbScale;
    j["softbody"]["mass"] = g_config.sbMass;
    j["softbody"]["mesh_divisions"] = g_config.sbMeshDivisions;
    j["softbody"]["iterations"] = g_config.sbIterations;
    j["softbody"]["damping"] = g_config.sbDamping;
    j["softbody"]["stiffness"] = g_config.sbStiffness;
    j["softbody"]["spring_k"] = g_config.sbSpringK;
    j["softbody"]["dome_height"] = g_config.sbDomeHeight;
    j["softbody"]["collision_iterations"] = g_config.sbCollisionIterations;
    j["softbody"]["initial_impulse"] = g_config.sbInitialImpulse;
    j["softbody"]["poke_strength"] = g_config.sbPokeStrength;
    j["softbody"]["drag_influence"] = g_config.sbDragInfluence;
    j["softbody"]["nesting_mass_mult"] = g_config.sbNestingMassMult;
    j["softbody"]["max_stretch"] = g_config.sbMaxStretch;
    j["softbody"]["rmb_impulse"] = g_config.sbRmbImpulse;
    j["softbody"]["rmb_impulse_radius"] = g_config.sbRmbImpulseRadius;
    j["softbody"]["rmb_drag_break"] = g_config.sbRmbDragBreak;
    j["softbody"]["rmb_drag_radius"] = g_config.sbRmbDragRadius;
    j["softbody"]["rmb_drag_strength"] = g_config.sbRmbDragStrength;
    j["softbody"]["rmb_hold_duration"] = g_config.rmbHoldDuration;
    // Physics - cloth
    j["cloth"]["enabled"] = g_config.clothEnabled;
    j["cloth"]["mesh_divisions"] = g_config.sbClothMeshDivisions;
    j["cloth"]["mass"] = g_config.sbClothMass;
    j["cloth"]["damping"] = g_config.sbClothDamping;
    j["cloth"]["stiffness"] = g_config.sbClothStiffness;
    j["cloth"]["spring_k"] = g_config.sbClothSpringK;
    j["cloth"]["drag_influence"] = g_config.sbClothDragInfluence;
    j["cloth"]["initial_impulse"] = g_config.sbClothInitialImpulse;
    j["cloth"]["max_stretch"] = g_config.sbClothMaxStretch;
    j["cloth"]["rmb_drag_break"] = g_config.sbClothRmbDragBreak;
    j["cloth"]["rmb_drag_radius"] = g_config.sbClothRmbDragRadius;
    j["cloth"]["rmb_drag_strength"] = g_config.sbClothRmbDragStrength;
    j["cloth"]["rmb_impulse"] = g_config.sbClothRmbImpulse;
    j["cloth"]["rmb_impulse_radius"] = g_config.sbClothRmbImpulseRadius;
    // Wind
    j["wind"]["enabled"] = g_config.windEnabled;
    j["wind"]["interval_min"] = g_config.windIntervalMin;
    j["wind"]["interval_max"] = g_config.windIntervalMax;
    j["wind"]["force_min"] = g_config.windForceMin;
    j["wind"]["force_max"] = g_config.windForceMax;
    j["wind"]["duration"] = g_config.windDuration;
    j["wind"]["direction"] = g_config.windDirection;
    // Plugins
    j["plugins"]["opencv_enabled"] = g_config.opencvPluginEnabled;
    j["plugins"]["mpv_enabled"] = g_config.mpvPluginEnabled;
    j["video"]["frame_dir"] = g_config.videoFrameDir;
    // SR
    j["sr"]["enabled"] = g_config.srEnabled;
    j["sr"]["gpu_device"] = g_config.srGpuDevice;
    j["sr"]["trigger_zoom_fullscreen"] = g_config.srTriggerZoomFullscreen;
    j["sr"]["trigger_zoom_small"] = g_config.srTriggerZoomSmall;
    j["sr"]["idle_ms"] = g_config.srIdleMs;
    j["sr"]["model_path"] = g_config.srModelPath;
    j["sr"]["tile_size"] = g_config.srTileSize;
    j["sr"]["tile_overlap"] = g_config.srTileOverlap;
    j["sr"]["memory_pct"] = g_config.srMemoryPct;
    j["sr"]["scale_factor"] = g_config.srScaleFactor;
    // Window
    j["window"]["always_on_top"] = g_config.alwaysOnTop;
    j["window"]["vsync"] = g_config.vsync;
    j["window"]["cursor_hide_delay"] = g_config.cursorHideDelay;
    // Bezier
    j["bezier"]["control_points"] = g_config.bezierControlPoints;
    j["bezier"]["handle_radius"] = g_config.bezierHandleRadius;
    // Resident mode
    j["interaction"]["resident_hold_duration"] = g_config.residentHoldDuration;
    j["interaction"]["long_press_max_duration"] = g_config.longPressMaxDuration;
    // File association
    j["association"]["associate_images"] = g_config.associateImages;
    j["association"]["auto_images"] = g_config.autoAssociateImages;
    j["association"]["associate_videos"] = g_config.associateVideos;
    j["association"]["auto_videos"] = g_config.autoAssociateVideos;
    return j;
}

// Deserialize g_config from JSON (safe, with defaults)
static void jsonToConfig(const json& j) {
    if (!j.is_object()) return;
    auto get = [&](const char* cat, const char* key, auto def) {
        try {
            if (j.contains(cat) && j[cat].contains(key)) return j[cat][key].get<std::decay_t<decltype(def)>>();
        } catch (...) {}
        return def;
    };
    // Display
    g_config.preloadCount = get("display", "preload_count", g_config.preloadCount);
    g_config.fitMargin = get("display", "fit_margin", g_config.fitMargin);
    g_config.meshDivisions = get("display", "mesh_divisions", g_config.meshDivisions);
    g_config.infoBarDurationMs = get("display", "info_bar_duration_ms", g_config.infoBarDurationMs);
    g_config.jpegQuality = get("display", "jpeg_quality", g_config.jpegQuality);
    g_config.videoPanelHeight = get("display", "video_panel_height", g_config.videoPanelHeight);
    // Shadow
    g_config.shadowEnabled = get("shadow", "enabled", g_config.shadowEnabled);
    g_config.shadowBlur = get("shadow", "blur", g_config.shadowBlur);
    g_config.shadowOpacity = get("shadow", "opacity", g_config.shadowOpacity);
    g_config.shadowSpread = get("shadow", "spread", g_config.shadowSpread);
    // Zoom
    g_config.minScale = get("zoom", "min_scale", g_config.minScale);
    g_config.zoomSpeedFactor = get("zoom", "speed_factor", g_config.zoomSpeedFactor);
    g_config.wheelZoomFactor = get("zoom", "wheel_factor", g_config.wheelZoomFactor);
    g_config.keyboardZoomFactor = get("zoom", "keyboard_factor", g_config.keyboardZoomFactor);
    g_config.ctrlZoomSpeed = get("zoom", "ctrl_speed", g_config.ctrlZoomSpeed);
    g_config.zoomAnimDuration = get("zoom", "anim_duration", g_config.zoomAnimDuration);
    // Interaction
    g_config.clickThresholdMs = get("interaction", "click_threshold_ms", g_config.clickThresholdMs);
    g_config.dragThreshold = get("interaction", "drag_threshold", g_config.dragThreshold);
    g_config.keyHoldDelay = get("interaction", "key_hold_delay", g_config.keyHoldDelay);
    g_config.keyRepeatRate = get("interaction", "key_repeat_rate", g_config.keyRepeatRate);
    g_config.smallImageSkipRatio = get("interaction", "small_image_skip_ratio", g_config.smallImageSkipRatio);
    // Physics
    g_config.sbEnabled = get("softbody", "enabled", g_config.sbEnabled);
    g_config.sbGravity = get("softbody", "gravity", g_config.sbGravity);
    g_config.physicsFps = get("softbody", "physics_fps", g_config.physicsFps);
    g_config.sbScale = get("softbody", "scale", g_config.sbScale);
    g_config.sbMass = get("softbody", "mass", g_config.sbMass);
    g_config.sbMeshDivisions = get("softbody", "mesh_divisions", g_config.sbMeshDivisions);
    g_config.sbIterations = get("softbody", "iterations", g_config.sbIterations);
    g_config.sbDamping = get("softbody", "damping", g_config.sbDamping);
    g_config.sbStiffness = get("softbody", "stiffness", g_config.sbStiffness);
    g_config.sbSpringK = get("softbody", "spring_k", g_config.sbSpringK);
    g_config.sbDomeHeight = get("softbody", "dome_height", g_config.sbDomeHeight);
    g_config.sbCollisionIterations = get("softbody", "collision_iterations", g_config.sbCollisionIterations);
    g_config.sbInitialImpulse = get("softbody", "initial_impulse", g_config.sbInitialImpulse);
    g_config.sbPokeStrength = get("softbody", "poke_strength", g_config.sbPokeStrength);
    g_config.sbDragInfluence = get("softbody", "drag_influence", g_config.sbDragInfluence);
    g_config.sbNestingMassMult = get("softbody", "nesting_mass_mult", g_config.sbNestingMassMult);
    g_config.sbMaxStretch = get("softbody", "max_stretch", g_config.sbMaxStretch);
    g_config.sbRmbImpulse = get("softbody", "rmb_impulse", g_config.sbRmbImpulse);
    g_config.sbRmbImpulseRadius = get("softbody", "rmb_impulse_radius", g_config.sbRmbImpulseRadius);
    g_config.sbRmbDragBreak = get("softbody", "rmb_drag_break", g_config.sbRmbDragBreak);
    g_config.sbRmbDragRadius = get("softbody", "rmb_drag_radius", g_config.sbRmbDragRadius);
    g_config.sbRmbDragStrength = get("softbody", "rmb_drag_strength", g_config.sbRmbDragStrength);
    g_config.rmbHoldDuration = get("softbody", "rmb_hold_duration", g_config.rmbHoldDuration);
    // Cloth
    g_config.clothEnabled = get("cloth", "enabled", g_config.clothEnabled);
    g_config.sbClothMeshDivisions = get("cloth", "mesh_divisions", g_config.sbClothMeshDivisions);
    g_config.sbClothMass = get("cloth", "mass", g_config.sbClothMass);
    g_config.sbClothDamping = get("cloth", "damping", g_config.sbClothDamping);
    g_config.sbClothStiffness = get("cloth", "stiffness", g_config.sbClothStiffness);
    g_config.sbClothSpringK = get("cloth", "spring_k", g_config.sbClothSpringK);
    g_config.sbClothDragInfluence = get("cloth", "drag_influence", g_config.sbClothDragInfluence);
    g_config.sbClothInitialImpulse = get("cloth", "initial_impulse", g_config.sbClothInitialImpulse);
    g_config.sbClothMaxStretch = get("cloth", "max_stretch", g_config.sbClothMaxStretch);
    g_config.sbClothRmbDragBreak = get("cloth", "rmb_drag_break", g_config.sbClothRmbDragBreak);
    g_config.sbClothRmbDragRadius = get("cloth", "rmb_drag_radius", g_config.sbClothRmbDragRadius);
    g_config.sbClothRmbDragStrength = get("cloth", "rmb_drag_strength", g_config.sbClothRmbDragStrength);
    g_config.sbClothRmbImpulse = get("cloth", "rmb_impulse", g_config.sbClothRmbImpulse);
    g_config.sbClothRmbImpulseRadius = get("cloth", "rmb_impulse_radius", g_config.sbClothRmbImpulseRadius);
    // Wind
    g_config.windEnabled = get("wind", "enabled", g_config.windEnabled);
    g_config.windIntervalMin = get("wind", "interval_min", g_config.windIntervalMin);
    g_config.windIntervalMax = get("wind", "interval_max", g_config.windIntervalMax);
    g_config.windForceMin = get("wind", "force_min", g_config.windForceMin);
    g_config.windForceMax = get("wind", "force_max", g_config.windForceMax);
    g_config.windDuration = get("wind", "duration", g_config.windDuration);
    g_config.windDirection = get("wind", "direction", g_config.windDirection);
    // Plugins
    g_config.opencvPluginEnabled = get("plugins", "opencv_enabled", g_config.opencvPluginEnabled);
    g_config.mpvPluginEnabled = get("plugins", "mpv_enabled", g_config.mpvPluginEnabled);
    g_config.videoFrameDir = get("video", "frame_dir", g_config.videoFrameDir);
    // SR
    g_config.srEnabled = get("sr", "enabled", g_config.srEnabled);
    g_config.srGpuDevice = get("sr", "gpu_device", g_config.srGpuDevice);
    g_config.srTriggerZoomFullscreen = get("sr", "trigger_zoom_fullscreen", g_config.srTriggerZoomFullscreen);
    g_config.srTriggerZoomSmall = get("sr", "trigger_zoom_small", g_config.srTriggerZoomSmall);
    g_config.srIdleMs = get("sr", "idle_ms", g_config.srIdleMs);
    g_config.srModelPath = get("sr", "model_path", g_config.srModelPath);
    g_config.srTileSize = get("sr", "tile_size", g_config.srTileSize);
    g_config.srTileOverlap = get("sr", "tile_overlap", g_config.srTileOverlap);
    g_config.srMemoryPct = get("sr", "memory_pct", g_config.srMemoryPct);
    g_config.srScaleFactor = get("sr", "scale_factor", g_config.srScaleFactor);
    // Window
    g_config.alwaysOnTop = get("window", "always_on_top", g_config.alwaysOnTop);
    g_config.vsync = get("window", "vsync", g_config.vsync);
    g_config.cursorHideDelay = get("window", "cursor_hide_delay", g_config.cursorHideDelay);
    // Bezier
    g_config.bezierControlPoints = get("bezier", "control_points", g_config.bezierControlPoints);
    g_config.bezierHandleRadius = get("bezier", "handle_radius", g_config.bezierHandleRadius);
    // Resident mode
    g_config.residentHoldDuration = get("interaction", "resident_hold_duration", g_config.residentHoldDuration);
    g_config.longPressMaxDuration = get("interaction", "long_press_max_duration", g_config.longPressMaxDuration);
    // File association
    g_config.associateImages = get("association", "associate_images", g_config.associateImages);
    g_config.autoAssociateImages = get("association", "auto_images", g_config.autoAssociateImages);
    g_config.associateVideos = get("association", "associate_videos", g_config.associateVideos);
    g_config.autoAssociateVideos = get("association", "auto_videos", g_config.autoAssociateVideos);
}

void settingsInit(const std::string& exeDir) {
    s_jsonPath = exeDir + "\\icc.json";
    s_langJsonPath = exeDir + "\\language.json";

    // Load icc.json (user config overrides)
    if (std::filesystem::exists(s_jsonPath)) {
        try {
            std::ifstream ifs(s_jsonPath);
            ifs >> s_userSettings;
        } catch (...) {}
    }

    // Apply config overrides from icc.json to g_config
    jsonToConfig(s_userSettings);

    // icc.json有language字段→使用该语言, 否则保持系统检测语言
    if (s_userSettings.contains("language")) {
        I18n::instance().setLanguage(s_userSettings["language"].get<std::string>());
    }

    // Initialize key binding system and load from icc.json
    keybinds().init();
    keybinds().loadFromJson(s_jsonPath);
}

std::string settingsJsonPath() {
    return s_jsonPath;
}

void settingsSave() {
    if (s_jsonPath.empty()) return;
    try {
        // Merge g_config into s_userSettings
        json cfg = configToJson();
        for (auto& [key, val] : cfg.items()) {
            s_userSettings[key] = val;
        }
        // Merge key bindings into s_userSettings then write once
        json kbArr = json::array();
        for (auto& b : keybinds().bindings()) {
            if (keybinds().isFixedBinding(b.action)) continue;
            json el;
            el["type"] = (int)b.inputType;
            el["key"] = b.key;
            el["mods"] = b.modifiers;
            el["action"] = b.action;
            el["description"] = b.description;
            kbArr.push_back(el);
        }
        s_userSettings["keybindings"] = kbArr;
        std::ofstream ofs(s_jsonPath);
        ofs << s_userSettings.dump(2);
    } catch (...) {}
}

// Helper: get/set config value in icc.json
template<typename T>
static T getUserValue(const char* key, T defaultVal) {
    if (s_userSettings.contains(key)) return s_userSettings[key].get<T>();
    return defaultVal;
}

template<typename T>
static void setUserValue(const char* key, T val) {
    s_userSettings[key] = val;
}

// ============================================================================
// Window state
// ============================================================================
// Settings window rect — recorded each frame by renderSettingsWindow
static ImVec2 s_settingsWinPos(0, 0);
static ImVec2 s_settingsWinSize(0, 0);
static bool s_settingsWinValid = false;

bool isSettingsOpen() { return s_settingsOpen; }
void openSettings() { s_settingsOpen = true; }
void closeSettings() { s_settingsOpen = false; s_settingsWinValid = false; }
void toggleSettings() { s_settingsOpen = !s_settingsOpen; }

bool isPointInSettingsWindow(float x, float y) {
    if (!s_settingsWinValid) return false;
    return (x >= s_settingsWinPos.x && x <= s_settingsWinPos.x + s_settingsWinSize.x &&
            y >= s_settingsWinPos.y && y <= s_settingsWinPos.y + s_settingsWinSize.y);
}

bool isSettingsWinValid() { return s_settingsWinValid; }

bool getSettingsWindowRect(float& left, float& top, float& right, float& bottom) {
    if (!s_settingsWinValid) return false;
    left = s_settingsWinPos.x;
    top = s_settingsWinPos.y;
    right = s_settingsWinPos.x + s_settingsWinSize.x;
    bottom = s_settingsWinPos.y + s_settingsWinSize.y;
    return true;
}

// Config dirty flag — set by context menu / settings UI to trigger auto-save
static bool s_configDirty = false;

// ============================================================================
// Right-click context menu
// ============================================================================
// External flag: set by input handler when right-click is detected
// Called from inside the main ##icc ImGui window to open the popup properly
void settingsTryOpenContextMenu() {
    if (g_contextMenuTriggered) {
        // 快照右键菜单触发时的上下文（弹出后 hoverCurveIdx 会失效）
        s_menuCurveIdx = g_overlay.hoverCurveIdx;
        // 用触发时的屏幕坐标计算归一化坐标（粘贴位置基准）
        {
            auto& v = g_viewer;
            float dispW = v.baseW * v.scale;
            float dispH = v.baseH * v.scale;
            float cx = v.screenW * 0.5f + v.offsetX;
            float cy = v.screenH * 0.5f + v.offsetY;
            s_menuMouseNorm = screenToNormalized(
                ImVec2(g_contextMenuX, g_contextMenuY),
                cx, cy, dispW, dispH, (float)v.rotation);
        }
        ImGui::OpenPopup("##ContextMenu");
        g_contextMenuTriggered = false;
    }
}

// Check if any settings UI wants to capture mouse input
bool settingsConsumesInput() {
    return s_settingsOpen;
}

// Returns true if context menu popup is currently open
static bool s_contextMenuOpen = false;

void renderContextMenu() {
    auto& v = g_viewer;
    bool isVid = v.isVideo || v.isAnimatedGif;

    // 右键菜单样式：更大内边距+紧凑间距，参考专业看图软件
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f, 8.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(12.0f, 5.0f));
    if (ImGui::BeginPopup("##ContextMenu")) {
        s_contextMenuOpen = true;

        // ---- 导航 ----
        {
            std::string sc = keybinds().shortcutForAction("next_image");
            if (sc.empty()) sc = "→";
            if (ImGui::MenuItem(_("下一张"), sc.c_str())) {
                showImageSkipSmall(1);
                ImGui::CloseCurrentPopup();
            }
        }
        {
            std::string sc = keybinds().shortcutForAction("prev_image");
            if (sc.empty()) sc = "←";
            if (ImGui::MenuItem(_("上一张"), sc.c_str())) {
                showImageSkipSmall(-1);
                ImGui::CloseCurrentPopup();
            }
        }

        ImGui::Separator();

        // ---- 视图变换（子菜单） ----
        if (ImGui::BeginMenu(_("视图变换"))) {
            {
                std::string sc = keybinds().shortcutForAction("rotate_right");
                if (sc.empty()) sc = "R";
                if (ImGui::MenuItem(_("顺时针旋转90°"), sc.c_str())) {
                    rotateBy90(90.0f);
                    ImGui::CloseCurrentPopup();
                }
            }
            {
                std::string sc = keybinds().shortcutForAction("rotate_left");
                if (sc.empty()) sc = "Shift+R";
                if (ImGui::MenuItem(_("逆时针旋转90°"), sc.c_str())) {
                    rotateBy90(-90.0f);
                    ImGui::CloseCurrentPopup();
                }
            }
            ImGui::Separator();
            {
                std::string sc = keybinds().shortcutForAction("zoom_in");
                if (sc.empty()) sc = "+";
                if (ImGui::MenuItem(_("放大"), sc.c_str())) {
                    applyZoomFactor(g_config.keyboardZoomFactor);
                    ImGui::CloseCurrentPopup();
                }
            }
            {
                std::string sc = keybinds().shortcutForAction("zoom_out");
                if (sc.empty()) sc = "-";
                if (ImGui::MenuItem(_("缩小"), sc.c_str())) {
                    applyZoomFactor(1.0f / g_config.keyboardZoomFactor);
                    ImGui::CloseCurrentPopup();
                }
            }
            if (ImGui::MenuItem(_("适应窗口"), nullptr)) {
                v.targetScale = 0;  // 触发auto-fit
                v.offsetAnimating = true;
                v.targetOffsetX = 0;
                v.targetOffsetY = 0;
                v.needsUpdate = true;
                ImGui::CloseCurrentPopup();
            }
            if (ImGui::MenuItem(_("实际像素 1:1"), nullptr)) {
                v.targetScale = 1.0f;
                v.scale = 1.0f;
                v.targetOffsetX = 0;
                v.targetOffsetY = 0;
                v.offsetAnimating = true;
                v.needsUpdate = true;
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndMenu();
        }

        // ---- 视频控制（仅视频时显示） ----
        if (isVid && v.videoPlayer) {
            ImGui::Separator();
            if (ImGui::BeginMenu(_("视频控制"))) {
                {
                    std::string sc = keybinds().shortcutForAction("toggle_pause");
                    if (sc.empty()) sc = "Space";
                    if (ImGui::MenuItem(v.videoPlayer->isPaused() ? _("播放") : _("暂停"), sc.c_str())) {
                        v.videoPlayer->togglePause();
                        ImGui::CloseCurrentPopup();
                    }
                }
                ImGui::Separator();
                {
                    std::string sc = keybinds().shortcutForAction("video_seek_back");
                    if (sc.empty()) sc = "Shift+←";
                    if (ImGui::MenuItem(_("后退 5秒"), sc.c_str())) {
                        v.videoPlayer->seekRelative(-5.0);
                        ImGui::CloseCurrentPopup();
                    }
                }
                {
                    std::string sc = keybinds().shortcutForAction("video_seek_fwd");
                    if (sc.empty()) sc = "Shift+→";
                    if (ImGui::MenuItem(_("前进 5秒"), sc.c_str())) {
                        v.videoPlayer->seekRelative(5.0);
                        ImGui::CloseCurrentPopup();
                    }
                }
                ImGui::Separator();
                {
                    std::string sc = keybinds().shortcutForAction("video_speed_up");
                    if (sc.empty()) sc = "Shift+↑";
                    if (ImGui::MenuItem(_("加速"), sc.c_str())) {
                        double sp = v.videoPlayer->speed() + 0.1;
                        v.videoPlayer->setSpeed(sp);
                        char m[32]; snprintf(m, sizeof(m), "%.0f%%", sp * 100); v.showToast(m);
                        ImGui::CloseCurrentPopup();
                    }
                }
                {
                    std::string sc = keybinds().shortcutForAction("video_speed_dn");
                    if (sc.empty()) sc = "Shift+↓";
                    if (ImGui::MenuItem(_("减速"), sc.c_str())) {
                        double sp = v.videoPlayer->speed() - 0.1;
                        v.videoPlayer->setSpeed(sp);
                        char m[32]; snprintf(m, sizeof(m), "%.0f%%", sp * 100); v.showToast(m);
                        ImGui::CloseCurrentPopup();
                    }
                }
                ImGui::EndMenu();
            }
        }

        // ---- 柔体/布料/微风 ----
        ImGui::Separator();
        if (ImGui::MenuItem(_("柔体开关"), g_config.sbEnabled ? _("ON") : nullptr)) {
            g_config.sbEnabled = !g_config.sbEnabled;
            v.showToast(g_config.sbEnabled ? _("柔体: 开") : _("柔体: 关"));
            v.needsUpdate = true;
            s_configDirty = true;
            ImGui::CloseCurrentPopup();
        }
        if (ImGui::MenuItem(_("布料开关"), g_config.clothEnabled ? _("ON") : nullptr)) {
            g_config.clothEnabled = !g_config.clothEnabled;
            v.showToast(g_config.clothEnabled ? _("布料: 开") : _("布料: 关"));
            v.needsUpdate = true;
            s_configDirty = true;
            ImGui::CloseCurrentPopup();
        }
        if (ImGui::MenuItem(_("微风"), isWindEnabled() ? _("ON") : nullptr)) {
            bool enabled = toggleWind();
            g_config.windEnabled = enabled;  // 同步到config以持久化
            v.showToast(enabled ? _("微风开") : _("微风关"));
            v.needsUpdate = true;
            s_configDirty = true;
            ImGui::CloseCurrentPopup();
        }
        {
            std::string sc = keybinds().shortcutForAction("toggle_overlay");
            if (sc.empty()) sc = "B";
            if (ImGui::MenuItem(g_overlay.visible ? _("隐藏线框编辑") : _("线框编辑"), sc.c_str())) {
                g_overlay.toggleVisible();
                v.needsUpdate = true;
                ImGui::CloseCurrentPopup();
            }
        }

        // ---- 线框编辑模式：复制/剪切/粘贴/删除/撤销/重做 ----
        if (g_overlay.visible) {
            // 临时恢复 hoverCurveIdx 为菜单弹出时的快照值
            int savedHover = g_overlay.hoverCurveIdx;
            g_overlay.hoverCurveIdx = s_menuCurveIdx;

            // 判断右键单击时是否悬停在控制点上
            bool onCurve = (s_menuCurveIdx >= 0 && s_menuCurveIdx < (int)g_overlay.currentCurves().size());
            bool hasClipboard = !g_overlay.clipboard.empty();

            ImGui::Separator();
            {
                std::string sc = keybinds().shortcutForAction("copy_curve");
                if (sc.empty()) sc = "Ctrl+C";
                if (ImGui::MenuItem(_("复制曲线"), sc.c_str(), false, onCurve)) {
                    g_overlay.copyCurves();
                    v.showToast(_("已复制曲线"));
                    ImGui::CloseCurrentPopup();
                }
            }
            {
                std::string sc = keybinds().shortcutForAction("cut_curve");
                if (sc.empty()) sc = "Ctrl+X";
                if (ImGui::MenuItem(_("剪切曲线"), sc.c_str(), false, onCurve)) {
                    g_overlay.cutCurves();
                    v.showToast(_("已剪切曲线"));
                    v.needsUpdate = true;
                    ImGui::CloseCurrentPopup();
                }
            }
            {
                std::string sc = keybinds().shortcutForAction("paste_curve");
                if (sc.empty()) sc = "Ctrl+V";
                if (ImGui::MenuItem(_("粘贴曲线"), sc.c_str(), false, hasClipboard)) {
                    // 使用右键单击时的归一化坐标（非当前鼠标位置）
                    if (g_overlay.pasteCurves(s_menuMouseNorm)) {
                        v.showToast(_("已粘贴曲线"));
                        v.needsUpdate = true;
                    }
                    ImGui::CloseCurrentPopup();
                }
            }
            {
                std::string sc = keybinds().shortcutForAction("delete_curve");
                if (sc.empty()) sc = "D";
                if (ImGui::MenuItem(_("删除曲线"), sc.c_str(), false, onCurve)) {
                    g_overlay.deleteCurve(s_menuCurveIdx);
                    v.showToast(_("曲线已删除"));
                    v.needsUpdate = true;
                    ImGui::CloseCurrentPopup();
                }
            }
            ImGui::Separator();
            {
                std::string sc = keybinds().shortcutForAction("undo");
                if (sc.empty()) sc = "Ctrl+Z";
                if (ImGui::MenuItem(_("撤销"), sc.c_str())) {
                    if (g_overlay.undo()) {
                        v.showToast(_("撤销"));
                        v.needsUpdate = true;
                    }
                    ImGui::CloseCurrentPopup();
                }
            }
            {
                std::string sc = keybinds().shortcutForAction("redo");
                if (sc.empty()) sc = "Shift+Ctrl+Z";
                if (ImGui::MenuItem(_("重做"), sc.c_str())) {
                    if (g_overlay.redo()) {
                        v.showToast(_("重做"));
                        v.needsUpdate = true;
                    }
                    ImGui::CloseCurrentPopup();
                }
            }

            // 恢复真实 hoverCurveIdx
            g_overlay.hoverCurveIdx = savedHover;
        }
        {
            std::string sc = keybinds().shortcutForAction("screenshot");
            if (sc.empty()) sc = "F11";
            if ((v.isVideo || v.isAnimatedGif) && ImGui::MenuItem(_("视频截帧"), sc.c_str())) {
                saveVideoFrame();
                ImGui::CloseCurrentPopup();
            }
        }

        // ---- 文件操作 ----
        ImGui::Separator();
        if (ImGui::MenuItem(_("复制文件"), nullptr)) {
            std::string path = v.images.source(v.images.currentIndex());
            if (!path.empty()) {
                int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
                std::wstring wpath(wlen, 0);
                MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wlen);
                size_t dropSize = sizeof(DROPFILES) + wpath.size() * sizeof(wchar_t) + sizeof(wchar_t);
                HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, dropSize);
                if (hMem) {
                    auto* df = (DROPFILES*)GlobalLock(hMem);
                    memset(df, 0, dropSize);
                    df->pFiles = sizeof(DROPFILES);
                    df->fWide = TRUE;
                    wchar_t* dst = (wchar_t*)((char*)df + sizeof(DROPFILES));
                    wcscpy(dst, wpath.c_str());
                    dst[wpath.size()] = 0;
                    GlobalUnlock(hMem);
                    if (OpenClipboard(nullptr)) {
                        EmptyClipboard();
                        SetClipboardData(CF_HDROP, hMem);
                        CloseClipboard();
                        v.showToast(_("已复制"));
                    } else {
                        GlobalFree(hMem);
                    }
                }
            }
            ImGui::CloseCurrentPopup();
        }
        if (!isVid) {
            std::string sc = keybinds().shortcutForAction("save_image");
            if (sc.empty()) sc = "Ctrl+S";
            if (ImGui::MenuItem(_("格式转换"), sc.c_str())) {
                showSaveAsDialog();
                ImGui::CloseCurrentPopup();
            }
        }
        {
            std::string sc = keybinds().shortcutForAction("delete_file");
            if (sc.empty()) sc = "Del";
            if (ImGui::MenuItem(_("删除文件"), sc.c_str())) {
                std::string path = v.images.source(v.images.currentIndex());
                if (!path.empty()) {
                    int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
                    std::wstring wpath(wlen, 0);
                    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wlen);
                    wpath.push_back(L'\0');
                    SHFILEOPSTRUCTW fos = {};
                    fos.hwnd = nullptr;
                    fos.wFunc = FO_DELETE;
                    fos.pFrom = wpath.c_str();
                    fos.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT;
                    if (SHFileOperationW(&fos) == 0) {
                        int newIdx = v.images.removeAt(v.images.currentIndex());
                        if (v.images.empty()) v.shouldExit = true;
                        else { showImageSkipSmall(0); v.showToast(_("已删除")); }
                    }
                }
                ImGui::CloseCurrentPopup();
            }
        }

        // ---- 插件菜单项 ----
        if (!plugins().menuItems().empty()) {
            ImGui::Separator();
            for (auto& mi : plugins().menuItems()) {
                if (ImGui::MenuItem(mi.label.c_str())) {
                    mi.callback();
                    ImGui::CloseCurrentPopup();
                }
            }
        }

        // ---- 设置 ----
        ImGui::Separator();
        {
            std::string sc = keybinds().shortcutForAction("toggle_keybind_settings");
            if (sc.empty()) sc = "F1";
            if (ImGui::MenuItem(_("键鼠设置"), sc.c_str())) {
                openSettingsToTab(2);
                ImGui::CloseCurrentPopup();
            }
        }
        {
            std::string sc = keybinds().shortcutForAction("toggle_settings");
            if (sc.empty()) sc = "F10";
            if (ImGui::MenuItem(_("设置"), sc.c_str())) {
                openSettings();
                ImGui::CloseCurrentPopup();
            }
        }

        ImGui::Separator();
        {
            std::string sc = keybinds().shortcutForAction("exit_program");
            if (sc.empty()) sc = "Esc";
            if (ImGui::MenuItem(_("退出程序"), sc.c_str())) {
                v.shouldExit = true;
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::EndPopup();
    } else {
        s_contextMenuOpen = false;
    }
    ImGui::PopStyleVar(2);

    // Auto-save config if toggled from context menu (even when settings window is closed)
    if (s_configDirty) {
        s_configDirty = false;
        settingsSave();
    }
}

// ============================================================================
// Helper: slider with config binding — auto-save on change
// (s_configDirty defined above, before renderContextMenu)
// ============================================================================

static void configSliderFloat(const char* label, float* v, float min, float max, const char* fmt = "%.3f") {
    if (ImGui::SliderFloat(label, v, min, max, fmt)) s_configDirty = true;
}

static void configSliderInt(const char* label, int* v, int min, int max) {
    if (ImGui::SliderInt(label, v, min, max)) s_configDirty = true;
}

static void configCheckbox(const char* label, bool* v) {
    if (ImGui::Checkbox(label, v)) s_configDirty = true;
}

// ============================================================================
// Settings window
// ============================================================================
void renderSettingsWindow() {
    if (!s_settingsOpen) return;

    // 检测点击设置窗口外部 → 关闭设置窗口
    // 使用 GetCursorPos (屏幕坐标) 与记录的设置窗口rect比较
    // 这种方式不依赖 ImGui 的 WantCaptureMouse (因为 ##icc 全屏窗口总是捕获)
    {
        POINT cp;
        if (GetCursorPos(&cp)) {
            bool lmbDown = (GetAsyncKeyState(GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON) & 0x8000) != 0;
            // 使用VK_LBUTTON即可，swapbutton极少使用
            lmbDown = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
            static bool s_lmbWasDown = false;
            if (lmbDown && !s_lmbWasDown && s_settingsWinValid) {
                // 鼠标按下的位置不在设置窗口内 → 关闭
                float mx = (float)cp.x, my = (float)cp.y;
                bool inWindow = (mx >= s_settingsWinPos.x && mx <= s_settingsWinPos.x + s_settingsWinSize.x &&
                                 my >= s_settingsWinPos.y && my <= s_settingsWinPos.y + s_settingsWinSize.y);
                if (!inWindow) {
                    closeSettings();
                    s_lmbWasDown = lmbDown;
                    return;  // 窗口已关闭，不需要渲染
                }
            }
            s_lmbWasDown = lmbDown;
        }
    }

    s_settingsWinValid = false;

    auto& v = g_viewer;


    // 宽度默认800像素，高度默认1280像素，可调节
    float initW = 800.0f;
    float initH = 1280.0f;
    float imgCX = v.screenW * 0.5f + v.offsetX;
    float imgCY = v.screenH * 0.5f + v.offsetY;
    ImGui::SetNextWindowSize(ImVec2(initW, initH), ImGuiCond_Appearing);
    ImGui::SetNextWindowSizeConstraints(ImVec2(400, 300), ImVec2(v.screenW, v.screenH));
    ImGui::SetNextWindowPos(ImVec2(imgCX - initW * 0.5f, imgCY * 0.5f), ImGuiCond_FirstUseEver);

    ImGuiWindowFlags flags = ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoScrollbar;
    ImGui::Begin((std::string(_("设置")) + "###SettingsWin").c_str(), &s_settingsOpen, flags);

    // Record settings window rect for click-outside detection
    s_settingsWinPos = ImGui::GetWindowPos();
    s_settingsWinSize = ImGui::GetWindowSize();
    s_settingsWinValid = true;

    // 未激活标签页用灰色，激活的用蓝色，便于区分
    ImGui::PushStyleColor(ImGuiCol_Tab,       IM_COL32(80, 80, 80, 255));   // 未激活
    ImGui::PushStyleColor(ImGuiCol_TabHovered,IM_COL32(100,110,130,255));   // 悬停（未激活）
    ImGui::PushStyleColor(ImGuiCol_TabActive, IM_COL32(50, 90, 160, 255));  // 激活：蓝色

    if (ImGui::BeginTabBar("##SettingsTabs")) {
        // ---- 常规 (显示+缩放+阴影+交互+关联+语言) ----
        if (ImGui::BeginTabItem(_("常规"), nullptr,
            (s_forceTabSwitch && s_currentTab == SettingsTab::General) ? ImGuiTabItemFlags_SetSelected : 0)) {
            if (!s_forceTabSwitch) s_currentTab = SettingsTab::General;
            // 滑动条宽度=内容区50%
            float contentW = ImGui::GetWindowContentRegionMax().x - ImGui::GetWindowContentRegionMin().x;
            ImGui::PushItemWidth(contentW * 0.5f);

            // ---- 显示 ----
            ImGui::TextColored(ImVec4(0.6f,0.8f,1,1), _("显示"));
            configSliderInt(_("预加载数量"), &g_config.preloadCount, 0, 40);
            configSliderFloat(_("边距比例"), &g_config.fitMargin, 0.0f, 0.2f, "%.2f");
            configSliderInt(_("网格细分"), &g_config.meshDivisions, 0, 1024);
            configSliderInt(_("信息栏时长(ms)"), &g_config.infoBarDurationMs, 0, 2000);
            configSliderInt(_("JPEG质量"), &g_config.jpegQuality, 90, 100);
            configSliderInt(_("面板高度"), &g_config.videoPanelHeight, 16, 48);

            // ---- 阴影 ----
            ImGui::Separator();
            ImGui::TextColored(ImVec4(0.6f,0.8f,1,1), _("阴影"));
            configCheckbox(_("阴影开关"), &g_config.shadowEnabled);
            configSliderFloat(_("模糊半径"), &g_config.shadowBlur, 0.0f, 56.0f, "%.0f");
            configSliderFloat(_("不透明度"), &g_config.shadowOpacity, 0.0f, 0.72f, "%.2f");
            configSliderFloat(_("扩散范围"), &g_config.shadowSpread, 0.0f, 48.0f, "%.0f");

            // ---- 缩放 ----
            ImGui::Separator();
            ImGui::TextColored(ImVec4(0.6f,0.8f,1,1), _("缩放"));
            configSliderFloat(_("最小缩放"), &g_config.minScale, 0.0f, 0.2f, "%.2f");
            configSliderFloat(_("缩放速度"), &g_config.zoomSpeedFactor, 1.0f, 1.06f, "%.3f");
            configSliderFloat(_("键盘步进"), &g_config.keyboardZoomFactor, 1.0f, 1.4f, "%.2f");
            configSliderFloat(_("滚轮步进"), &g_config.wheelZoomFactor, 1.0f, 1.4f, "%.2f");
            configSliderFloat(_("Ctrl缩放速度"), &g_config.ctrlZoomSpeed, 0.0f, 0.4f, "%.2f");
            configSliderFloat(_("动画时长"), &g_config.zoomAnimDuration, 0.0f, 0.3f, "%.2f");

            // ---- 交互 ----
            ImGui::Separator();
            ImGui::TextColored(ImVec4(0.6f,0.8f,1,1), _("交互"));
            configSliderInt(_("点击阈值(ms)"), &g_config.clickThresholdMs, 100, 900);
            configSliderFloat(_("拖拽阈值"), &g_config.dragThreshold, 1.0f, 5.0f, "%.0f");
            configSliderFloat(_("长按延迟(秒)"), &g_config.keyHoldDelay, 0.1f, 0.5f, "%.1f");
            configSliderFloat(_("连续切图速率"), &g_config.keyRepeatRate, 0.0f, 40.0f, "%.0f");
            configSliderFloat(_("小图跳过阈值"), &g_config.smallImageSkipRatio, 0.0f, 1.0f, "%.2f");
            configSliderFloat(_("右键长按判定(秒)"), &g_config.rmbHoldDuration, 0.1f, 2.0f, "%.1f");
            configSliderFloat(_("驻留长按(秒)"), &g_config.residentHoldDuration, 0.1f, 2.0f, "%.1f");
            configSliderFloat(_("长按上限(秒)"), &g_config.longPressMaxDuration, 0.5f, 5.0f, "%.1f");

            // ---- 曲线 ----
            ImGui::Separator();
            ImGui::TextColored(ImVec4(0.6f,0.8f,1,1), _("贝塞尔曲线"));
            configSliderInt(_("贝塞尔控制点数"), &g_config.bezierControlPoints, 3, 64);
            configSliderFloat(_("控制点半径"), &g_config.bezierHandleRadius, 4.0f, 30.0f, "%.0f");

            // ---- 视频截帧 ----
            ImGui::Separator();
            ImGui::TextColored(ImVec4(0.6f,0.8f,1,1), _("视频截帧"));
            {
                char dirBuf[512] = {};
                if (!g_config.videoFrameDir.empty())
                    strncpy(dirBuf, g_config.videoFrameDir.c_str(), sizeof(dirBuf) - 1);
                ImGui::TextDisabled(_("留空=用户图片目录"));
                ImGui::PushItemWidth(contentW * 0.7f);
                if (ImGui::InputText(_("##frame_dir"), dirBuf, sizeof(dirBuf))) {
                    g_config.videoFrameDir = dirBuf;
                    settingsSave();
                }
                ImGui::PopItemWidth();
                ImGui::SameLine();
                if (ImGui::SmallButton(_("浏览..."))) {
#ifdef _WIN32
                    // 简单：打开目录选择对话框
                    // 用Win32 SHBrowseForFolder
                    BROWSEINFOW bi = {};
                    bi.hwndOwner = nullptr;
                    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
                    bi.lpszTitle = L"Select video frame save folder";
                    LPITEMIDLIST pidl = SHBrowseForFolderW(&bi);
                    if (pidl) {
                        wchar_t pathW[MAX_PATH];
                        if (SHGetPathFromIDListW(pidl, pathW)) {
                            int len = WideCharToMultiByte(CP_UTF8, 0, pathW, -1, nullptr, 0, nullptr, nullptr);
                            std::string s(len > 0 ? len - 1 : 0, '\0');
                            if (len > 1) WideCharToMultiByte(CP_UTF8, 0, pathW, -1, s.data(), len, nullptr, nullptr);
                            g_config.videoFrameDir = s;
                            settingsSave();
                        }
                        CoTaskMemFree(pidl);
                    }
#endif
                }
            }

            ImGui::Separator();
            ImGui::TextColored(ImVec4(0.6f,0.8f,1,1), _("窗口"));
            configCheckbox(_("始终置顶"), &g_config.alwaysOnTop);
            configCheckbox(_("垂直同步"), &g_config.vsync);
            configSliderFloat(_("鼠标隐藏延迟(秒)"), &g_config.cursorHideDelay, 0.0f, 10.0f, "%.1f");

            // ---- 文件关联 ----
            ImGui::Separator();
            ImGui::TextColored(ImVec4(0.6f,0.8f,1,1), _("文件关联"));
            {
                // 图片关联（即时生效）
                bool imgAssoc = g_config.associateImages;
                if (ImGui::Checkbox(_("关联图片文件"), &imgAssoc)) {
                    g_config.associateImages = imgAssoc;
                    s_configDirty = true;
                    if (imgAssoc) {
                        registerImageFileAssociationsAsync(getIccExePath());
                    } else {
                        unregisterImageFileAssociationsAsync();
                    }
                }
                // 图片自动（启动时注册）
                bool imgAuto = g_config.autoAssociateImages;
                if (ImGui::Checkbox(_("启动时自动注册图片关联"), &imgAuto)) {
                    g_config.autoAssociateImages = imgAuto;
                    s_configDirty = true;
                }
            }
            // 视频开关：仅MPV插件成功加载后才显示
            if (plugins().mpvAvailable()) {
                bool vidAssoc = g_config.associateVideos;
                if (ImGui::Checkbox(_("关联视频文件"), &vidAssoc)) {
                    g_config.associateVideos = vidAssoc;
                    s_configDirty = true;
                    if (vidAssoc) {
                        registerVideoFileAssociationsAsync(getIccExePath());
                    } else {
                        unregisterVideoFileAssociationsAsync();
                    }
                }
                bool vidAuto = g_config.autoAssociateVideos;
                if (ImGui::Checkbox(_("启动时自动注册视频关联"), &vidAuto)) {
                    g_config.autoAssociateVideos = vidAuto;
                    s_configDirty = true;
                }
            }

            ImGui::Separator();
            ImGui::TextColored(ImVec4(0.6f,0.8f,1,1), _("语言"));
            auto& langs = I18n::instance().availableLanguages();
            for (auto& [code, name] : langs) {
                bool selected = (I18n::instance().currentLanguageCode() == code);
                if (ImGui::RadioButton(name.c_str(), selected)) {
                    I18n::instance().setLanguage(code);
                    s_userSettings["language"] = code;
                    settingsSave();
                    I18n::instance().save(s_langJsonPath);
                }
                ImGui::SameLine();
            }
            ImGui::NewLine();
            ImGui::PopItemWidth();
            ImGui::EndTabItem();
        }

        // ---- 物理相关 (柔体+布料+微风) ----
        if (ImGui::BeginTabItem(_("物理"), nullptr,
            (s_forceTabSwitch && s_currentTab == SettingsTab::Physics) ? ImGuiTabItemFlags_SetSelected : 0)) {
            if (!s_forceTabSwitch) s_currentTab = SettingsTab::Physics;
            // 滑动条宽度=内容区50%
            float contentW2 = ImGui::GetWindowContentRegionMax().x - ImGui::GetWindowContentRegionMin().x;
            ImGui::PushItemWidth(contentW2 * 0.5f);
            ImGui::TextColored(ImVec4(0.6f,0.8f,1,1), _("柔体"));
            configCheckbox(_("柔体开关"), &g_config.sbEnabled);
            configSliderFloat(_("重力加速度"), &g_config.sbGravity, 0.0f, 19.6f, "%.1f");
            configSliderInt(_("物理帧率"), &g_config.physicsFps, 30, 150);
            configSliderFloat(_("物理缩放"), &g_config.sbScale, 0.01f, 0.53f, "%.3f");
            configSliderFloat(_("柔体质量"), &g_config.sbMass, 0.0f, 120.0f, "%.0f");
            configSliderInt(_("柔体网格"), &g_config.sbMeshDivisions, 0, 512);
            configSliderInt(_("约束迭代"), &g_config.sbIterations, 1, 7);
            configSliderFloat(_("阻尼比"), &g_config.sbDamping, 0.0f, 0.24f, "%.3f");
            configSliderFloat(_("刚度"), &g_config.sbStiffness, 0.2f, 1.0f, "%.2f");
            configSliderFloat(_("弹簧刚度"), &g_config.sbSpringK, 0.0f, 0.56f, "%.3f");
            configSliderFloat(_("穹顶高度"), &g_config.sbDomeHeight, 0.0f, 0.086f, "%.3f");
            configSliderInt(_("碰撞迭代"), &g_config.sbCollisionIterations, 0, 6);

            ImGui::Separator();
            ImGui::TextColored(ImVec4(0.6f,0.8f,1,1), _("柔体初始与交互"));
            configSliderFloat(_("初始冲量"), &g_config.sbInitialImpulse, 0.0f, 0.02f, "%.4f");
            configSliderFloat(_("戳刺力度"), &g_config.sbPokeStrength, 0.0f, 0.02f, "%.4f");
            configSliderFloat(_("拖拽惯性"), &g_config.sbDragInfluence, 0.0f, 5.0f, "%.2f");
            configSliderFloat(_("嵌套质量倍率"), &g_config.sbNestingMassMult, 1.0f, 10.0f, "%.1f");
            configSliderFloat(_("最大拉伸"), &g_config.sbMaxStretch, 1.0f, 2.0f, "%.2f");
            configSliderFloat(_("右键单击冲量"), &g_config.sbRmbImpulse, 0.0f, 0.05f, "%.4f");
            configSliderFloat(_("右键冲量半径"), &g_config.sbRmbImpulseRadius, 0.01f, 0.1f, "%.4f");
            configSliderFloat(_("右键拖拽截断"), &g_config.sbRmbDragBreak, 0.05f, 0.3f, "%.4f");
            configSliderFloat(_("右键拖拽半径"), &g_config.sbRmbDragRadius, 0.02f, 0.15f, "%.4f");
            configSliderFloat(_("右键拖拽力度"), &g_config.sbRmbDragStrength, 0.0f, 3.0f, "%.2f");

            ImGui::Separator();
            ImGui::TextColored(ImVec4(0.6f,0.8f,1,1), _("布料"));
            configCheckbox(_("布料开关"), &g_config.clothEnabled);
            configSliderInt(_("布料网格"), &g_config.sbClothMeshDivisions, 8, 120);
            configSliderFloat(_("布料质量"), &g_config.sbClothMass, 0.01f, 0.55f, "%.3f");
            configSliderFloat(_("布料阻尼"), &g_config.sbClothDamping, 0.0f, 0.56f, "%.3f");
            configSliderFloat(_("布料刚度"), &g_config.sbClothStiffness, 0.6f, 1.0f, "%.2f");
            configSliderFloat(_("布料弹簧"), &g_config.sbClothSpringK, 0.0f, 1.32f, "%.3f");
            configSliderFloat(_("布料拖拽惯性"), &g_config.sbClothDragInfluence, 0.0f, 12.0f, "%.1f");

            ImGui::Separator();
            ImGui::TextColored(ImVec4(0.6f,0.8f,1,1), _("布料初始与交互"));
            configSliderFloat(_("布料初始冲量"), &g_config.sbClothInitialImpulse, 0.0f, 0.02f, "%.4f");
            configSliderFloat(_("布料最大拉伸"), &g_config.sbClothMaxStretch, 1.0f, 2.0f, "%.2f");
            configSliderFloat(_("布料右键单击冲量"), &g_config.sbClothRmbImpulse, 0.0f, 0.05f, "%.4f");
            configSliderFloat(_("布料右键冲量半径"), &g_config.sbClothRmbImpulseRadius, 0.01f, 0.1f, "%.4f");
            configSliderFloat(_("布料右键拖拽截断"), &g_config.sbClothRmbDragBreak, 0.02f, 0.15f, "%.4f");
            configSliderFloat(_("布料右键拖拽半径"), &g_config.sbClothRmbDragRadius, 0.02f, 0.2f, "%.4f");
            configSliderFloat(_("布料右键拖拽力度"), &g_config.sbClothRmbDragStrength, 0.0f, 1.5f, "%.2f");

            ImGui::Separator();
            ImGui::TextColored(ImVec4(0.6f,0.8f,1,1), _("微风"));
            {
                bool windOn = isWindEnabled();
                if (ImGui::Checkbox(_("微风开关"), &windOn)) {
                    toggleWind();  // 同步运行时状态
                    g_config.windEnabled = isWindEnabled();  // 回写config持久化
                    s_configDirty = true;
                }
            }
            configSliderFloat(_("间隔最小(秒)"), &g_config.windIntervalMin, 0.0f, 60.0f, "%.1f");
            configSliderFloat(_("间隔最大(秒)"), &g_config.windIntervalMax, 0.0f, 60.0f, "%.1f");
            configSliderFloat(_("力度最小"), &g_config.windForceMin, 0.0f, 0.05f, "%.4f");
            configSliderFloat(_("力度最大"), &g_config.windForceMax, 0.0f, 0.05f, "%.4f");
            configSliderFloat(_("持续时间(秒)"), &g_config.windDuration, 0.1f, 3.0f, "%.1f");
            configSliderFloat(_("方向"), &g_config.windDirection, 0.0f, 12.0f, "%.0f");
            ImGui::PopItemWidth();
            ImGui::EndTabItem();
        }

        // ---- 键鼠设置 ----
        {
            ImGuiTabItemFlags inputFlags =
                (s_forceTabSwitch && s_currentTab == SettingsTab::Input) ? ImGuiTabItemFlags_SetSelected : 0;
            if (ImGui::BeginTabItem(_("键鼠设置"), nullptr, inputFlags)) {
                if (!s_forceTabSwitch) s_currentTab = SettingsTab::Input;
                keybinds().renderTab();
                ImGui::EndTabItem();
            }
        }

        // ---- 插件相关 ----
        if (ImGui::BeginTabItem(_("插件"), nullptr,
            (s_forceTabSwitch && s_currentTab == SettingsTab::Plugins) ? ImGuiTabItemFlags_SetSelected : 0)) {
            if (!s_forceTabSwitch) s_currentTab = SettingsTab::Plugins;
            ImGui::TextColored(ImVec4(0.6f,0.8f,1,1), _("插件开关"));
            if (ImGui::Checkbox(_("MPV视频插件"), &g_config.mpvPluginEnabled)) {
                plugins().toggleMpv(g_config.mpvPluginEnabled);
                settingsSave();
            }
            ImGui::Separator();
            ImGui::TextColored(ImVec4(0.6f,0.8f,1,1), _("已加载插件"));
            if (plugins().plugins().empty()) {
                ImGui::TextDisabled(_("  无"));
            }
            for (auto& p : plugins().plugins()) {
                ImGui::Bullet();
                ImGui::Text("%s: %s", p.name.c_str(), p.description.c_str());
                ImGui::SameLine();
                if (p.initialized) {
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.3f, 1.0f, 0.3f, 1));
                    ImGui::Text("%s", _("OK"));
                    ImGui::PopStyleColor();
                } else {
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.3f, 0.3f, 1));
                    ImGui::Text("%s", _("FAIL"));
                    ImGui::PopStyleColor();
                }
            }

            ImGui::Separator();
            ImGui::TextColored(ImVec4(0.6f,0.8f,1,1), "Plugin API Reference v3");
            ImGui::TextDisabled("Pure DLL plugins — no icc headers needed");

            static const char* s_apiRef = R"(# Entry Point
Every plugin DLL MUST export:
    const IccPluginApi* icc_plugin_get_api(void);
Return NULL on failure, the plugin will not be loaded.

# IccPluginApi Struct
    typedef struct IccPluginApi {
      uint32_t version;           // = ICC_PLUGIN_API_VERSION (3)
      IccPluginCategory category; // see below
      const char* name;           // e.g. "mpv_player"
      const char* description;
      bool (*init)(const IccHostApi* host);
      void (*shutdown)();
      void (*update)(double curTime);  // NULL if not needed
      const void* funcs;          // category-specific function table
      void* reserved[8];
    } IccPluginApi;

# Plugin Categories
    ICC_CAT_VIDEO       = 1   // video playback
    ICC_CAT_IMAGE_PROC  = 2   // image processing (SR/DNN)
    ICC_CAT_UI          = 3   // UI extensions
    ICC_CAT_INPUT       = 4   // input hooks
    ICC_CAT_SOFTBODY    = 5   // soft body
    ICC_CAT_RENDERER    = 6   // rendering hooks
    ICC_CAT_PYTHON      = 7   // Python script bridge
    ICC_CAT_CUSTOM      = 99  // custom

# IccHostApi — All Host Callbacks
## Config: config_get_string/float/int/bool(key) / config_set_*(key,val)
## Viewer: viewer_get/set_scale/offset/rotation, get_screen/image_size,
            get_current_source(), navigate(+1/-1)
## Texture: get_texture_pixels(&w,&h) — FBO pixels (screen resolution)
            get_original_pixels(&w,&h) — decoded image pixels (full resolution)
            upload_texture(rgba,w,h), free_texture(id)
## Render: get_render_fbo(), get_fbo_size(&w,&h)
## Video: video_play/pause/resume/seek, position/duration, set_volume
## Softbody: softbody_poke(x,y,strength), reset, set_enabled
## UI: ui_register_menu(label,cb,userdata), show_toast, register_draw(cb,ud)
## UI Drawing (v2): ui_begin(title,x,y,w,h,flags)/ui_end/ui_text/ui_text_colored
                     ui_button/ui_separator/ui_progress/ui_checkbox
                     ui_slider_float/ui_slider_int/ui_get_time
                     (call inside register_draw callback)
                     flags: 1=NoResize 2=NoCollapse 4=NoMove 8=AutoResize 16=NoScrollbar
## Input: input_register(cb,ud) cb(evt_type,key,x,y,mods,ud)
         evt: 0=key_down 1=key_up 2=mouse_move 3=mouse_down 4=mouse_up 5=wheel
         inject_key/mouse/wheel
## Log: log("fmt",...)
## Python: python_exec(script)/exec_file(path), eval(expr), register_event(name)
## Window: set_always_on_top, set_opacity, invalidate
## Plugin Interop (v3): find_plugin_funcs(category) → const void* funcs table
                        get_plugin_name(category) → const char*
                        set_busy_state(name, enabled) — prevents single-instance
                        kill, enables background join on exit

# Video Plugin (IccVideoPluginFuncs, category=ICC_CAT_VIDEO)
    create/destroy/init/shutdown(handle) / load_file(handle,path,start,paused)
    render_to_sw(handle,out,w,h) / render_to_fbo(handle,fbo,w,h)
    is_ready/has_video/has_audio/first_frame_ready/file_changed/frame_w/frame_h
    set_volume/volume/seek/seek_relative/set_speed/speed
    toggle_pause/set_paused/is_paused/duration/position/set_loop/loop
    track_count/track_info/set_sid/get_sid/set_aid/get_aid
    audio_channels/set_audio_channels/audio_channel_mode

# Image Processing (IccImageProcPluginFuncs, category=ICC_CAT_IMAGE_PROC)
    init(modelPath,gpuDevice,tileSize,tileOverlap,memPct)/shutdown()
    submit(key,rgba,tw,th,rx,ry,rw,rh,srLevel,src)
    submit_multilevel(key,prevKey,rx,ry,rw,rh,srLevel,src)
    has_result/pop_result/free_result/has_cached/pop_cached
    clear_cache_for_image/clear_all_cache/cache_size_bytes
    is_busy/is_ready/has_pending
    analyze_compare(origRgba,ow,oh, srRgba,sw,sh, rx,ry,rw,rh, outBuf,bufSize)
        → LR→EDSR→HD quality analysis (PSNR, sharpness, histogram)

# Minimal Example (my_plugin.c)
    // cl /LD my_plugin.c /Fe:my_plugin.dll
    #include "icc_plugin_api.h"
    static const IccHostApi* g_host;
    static bool init(const IccHostApi* h){g_host=h;h->log("loaded");return true;}
    static void shutdown(){g_host->log("unloaded");}
    static IccPluginApi api={ICC_PLUGIN_API_VERSION,ICC_CAT_CUSTOM,
        "my","Test plugin",init,shutdown,NULL,NULL};
    __declspec(dllexport) const IccPluginApi* icc_plugin_get_api(void){return &api;}
)";
            ImGui::PushStyleColor(ImGuiCol_FrameBg, IM_COL32(30,30,35,255));
            ImGui::InputTextMultiline("##apiRef", const_cast<char*>(s_apiRef),
                strlen(s_apiRef), ImVec2(-1, 300.0f),
                ImGuiInputTextFlags_ReadOnly);
            ImGui::PopStyleColor();

            ImGui::Separator();
            ImGui::TextDisabled(_("插件由独立DLL提供，放于exe同目录plugins子目录"));
            ImGui::EndTabItem();
        }

        s_forceTabSwitch = false;  // one-shot consumed
        ImGui::EndTabBar();
    }
    ImGui::PopStyleColor(3);

    ImGui::TextDisabled(_("设置改变即时生效，Esc关闭"));

    ImGui::End();

    // Auto-save: any slider/checkbox change writes to icc.json immediately
    if (s_configDirty) {
        s_configDirty = false;
        settingsSave();
    }
}
