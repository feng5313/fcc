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

static bool s_settingsOpen = false;
static std::string s_jsonPath;       // icc.json path
static std::string s_langJsonPath;   // language.json path
static json s_userSettings;  // user overrides from icc.json

// Tab selection
enum class SettingsTab { Display, Physics, Input, Plugins };
static SettingsTab s_currentTab = SettingsTab::Display;
static bool s_forceTabSwitch = false;  // one-shot: force switch next frame

// Public version: open settings to a specific tab
void openSettingsToTab(int tab) {
    s_currentTab = static_cast<SettingsTab>(tab);
    s_forceTabSwitch = true;
    s_settingsOpen = true;
}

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
    // Physics - cloth
    j["cloth"]["enabled"] = g_config.clothEnabled;
    j["cloth"]["mesh_divisions"] = g_config.sbClothMeshDivisions;
    j["cloth"]["mass"] = g_config.sbClothMass;
    j["cloth"]["damping"] = g_config.sbClothDamping;
    j["cloth"]["stiffness"] = g_config.sbClothStiffness;
    j["cloth"]["spring_k"] = g_config.sbClothSpringK;
    j["cloth"]["drag_influence"] = g_config.sbClothDragInfluence;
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
    j["sr"]["idle_ms"] = g_config.srIdleMs;
    j["sr"]["tile_size"] = g_config.srTileSize;
    j["sr"]["tile_overlap"] = g_config.srTileOverlap;
    j["sr"]["scale_factor"] = g_config.srScaleFactor;
    // Window
    j["window"]["always_on_top"] = g_config.alwaysOnTop;
    j["window"]["vsync"] = g_config.vsync;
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
    // Cloth
    g_config.clothEnabled = get("cloth", "enabled", g_config.clothEnabled);
    g_config.sbClothMeshDivisions = get("cloth", "mesh_divisions", g_config.sbClothMeshDivisions);
    g_config.sbClothMass = get("cloth", "mass", g_config.sbClothMass);
    g_config.sbClothDamping = get("cloth", "damping", g_config.sbClothDamping);
    g_config.sbClothStiffness = get("cloth", "stiffness", g_config.sbClothStiffness);
    g_config.sbClothSpringK = get("cloth", "spring_k", g_config.sbClothSpringK);
    g_config.sbClothDragInfluence = get("cloth", "drag_influence", g_config.sbClothDragInfluence);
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
    g_config.srIdleMs = get("sr", "idle_ms", g_config.srIdleMs);
    g_config.srTileSize = get("sr", "tile_size", g_config.srTileSize);
    g_config.srTileOverlap = get("sr", "tile_overlap", g_config.srTileOverlap);
    g_config.srScaleFactor = get("sr", "scale_factor", g_config.srScaleFactor);
    // Window
    g_config.alwaysOnTop = get("window", "always_on_top", g_config.alwaysOnTop);
    g_config.vsync = get("window", "vsync", g_config.vsync);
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

    // i18n::init() already creates/loads language.json
    // Restore language from icc.json if set
    if (s_userSettings.contains("language")) {
        I18n::instance().setLanguage(s_userSettings["language"].get<std::string>());
    }

    // Initialize key binding system and load from icc.json
    keybinds().init();
    keybinds().loadFromJson(s_jsonPath);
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

// ============================================================================
// Right-click context menu
// ============================================================================
// External flag: set by input handler when right-click is detected
// Called from inside the main ##icc ImGui window to open the popup properly
void settingsTryOpenContextMenu() {
    if (g_contextMenuTriggered) {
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
        if (ImGui::MenuItem(_("下一张"), "→")) {
            showImageSkipSmall(1);
            ImGui::CloseCurrentPopup();
        }
        if (ImGui::MenuItem(_("上一张"), "←")) {
            showImageSkipSmall(-1);
            ImGui::CloseCurrentPopup();
        }

        ImGui::Separator();

        // ---- 视图变换（子菜单） ----
        if (ImGui::BeginMenu(_("视图变换"))) {  // 视图变换
            if (ImGui::MenuItem(_("顺时针旋转90°"), "R")) {
                rotateBy90(90.0f);
                ImGui::CloseCurrentPopup();
            }
            if (ImGui::MenuItem(_("逆时针旋转90°"), "Shift+R")) {
                rotateBy90(-90.0f);
                ImGui::CloseCurrentPopup();
            }
            ImGui::Separator();
            if (ImGui::MenuItem(_("放大"), "+")) {
                applyZoomFactor(g_config.keyboardZoomFactor);
                ImGui::CloseCurrentPopup();
            }
            if (ImGui::MenuItem(_("缩小"), "-")) {
                applyZoomFactor(1.0f / g_config.keyboardZoomFactor);
                ImGui::CloseCurrentPopup();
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
                if (ImGui::MenuItem(v.videoPlayer->isPaused() ? _("播放") : _("暂停"), "Space")) {
                    v.videoPlayer->togglePause();
                    ImGui::CloseCurrentPopup();
                }
                ImGui::Separator();
                if (ImGui::MenuItem(_("后退 5秒"), "Shift+←")) {
                    v.videoPlayer->seekRelative(-5.0);
                    ImGui::CloseCurrentPopup();
                }
                if (ImGui::MenuItem(_("前进 5秒"), "Shift+→")) {
                    v.videoPlayer->seekRelative(5.0);
                    ImGui::CloseCurrentPopup();
                }
                ImGui::Separator();
                if (ImGui::MenuItem(_("加速"), "Shift+↑")) {
                    double sp = v.videoPlayer->speed() + 0.1;
                    v.videoPlayer->setSpeed(sp);
                    char m[32]; snprintf(m, sizeof(m), "%.0f%%", sp * 100); v.showToast(m);
                    ImGui::CloseCurrentPopup();
                }
                if (ImGui::MenuItem(_("减速"), "Shift+↓")) {
                    double sp = v.videoPlayer->speed() - 0.1;
                    v.videoPlayer->setSpeed(sp);
                    char m[32]; snprintf(m, sizeof(m), "%.0f%%", sp * 100); v.showToast(m);
                    ImGui::CloseCurrentPopup();
                }
                ImGui::EndMenu();
            }
        }

        // ---- 柔体/布料/微风 ----
        ImGui::Separator();
        if (ImGui::MenuItem(_("柔体开关"), g_config.sbEnabled ? "ON" : nullptr)) {
            g_config.sbEnabled = !g_config.sbEnabled;
            v.showToast(g_config.sbEnabled ? _("柔体: 开") : _("柔体: 关"));
            v.needsUpdate = true;
            ImGui::CloseCurrentPopup();
        }
        if (ImGui::MenuItem(_("布料开关"), g_config.clothEnabled ? "ON" : nullptr)) {
            g_config.clothEnabled = !g_config.clothEnabled;
            v.showToast(g_config.clothEnabled ? _("布料: 开") : _("布料: 关"));
            v.needsUpdate = true;
            ImGui::CloseCurrentPopup();
        }
        if (ImGui::MenuItem(g_overlay.visible ? _("隐藏软体编辑") : _("软体编辑"), "B")) {
            g_overlay.toggleVisible();
            v.needsUpdate = true;
            ImGui::CloseCurrentPopup();
        }
        if ((v.isVideo || v.isAnimatedGif) && ImGui::MenuItem(_("视频截帧"), "F11")) {
            saveVideoFrame();
            ImGui::CloseCurrentPopup();
        }

        // ---- 文件操作 ----
        ImGui::Separator();
        if (ImGui::MenuItem(_("复制文件"), nullptr)) {  // 复制文件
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
            if (ImGui::MenuItem(_("另存为..."), "Ctrl+S")) {
                showSaveAsDialog();
                ImGui::CloseCurrentPopup();
            }
        }
        if (ImGui::MenuItem(_("删除文件"), "Del")) {  // 删除文件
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

        // ---- 设置 ----
        ImGui::Separator();
        if (ImGui::MenuItem(_("键鼠设置"), "F1")) {
            openSettingsToTab(2);
            ImGui::CloseCurrentPopup();
        }
        if (ImGui::MenuItem(_("设置"), "F10")) {
            openSettings();
            ImGui::CloseCurrentPopup();
        }

        ImGui::Separator();
        if (ImGui::MenuItem(_("退出程序"), "Esc")) {
            v.shouldExit = true;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    } else {
        s_contextMenuOpen = false;
    }
    ImGui::PopStyleVar(2);
}

// ============================================================================
// Helper: slider with config binding
// ============================================================================
static void configSliderFloat(const char* label, float* v, float min, float max, const char* fmt = "%.3f") {
    ImGui::SliderFloat(label, v, min, max, fmt);
}

static void configSliderInt(const char* label, int* v, int min, int max) {
    ImGui::SliderInt(label, v, min, max);
}

static void configCheckbox(const char* label, bool* v) {
    ImGui::Checkbox(label, v);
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
    float initW = std::min(1100.0f, v.screenW * 0.85f);
    float initH = std::min(750.0f, v.screenH * 0.8f);
    float imgCX = v.screenW * 0.5f + v.offsetX;
    float imgCY = v.screenH * 0.5f + v.offsetY;
    ImGui::SetNextWindowSize(ImVec2(initW, initH), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSizeConstraints(ImVec2(400, 350), ImVec2(v.screenW, v.screenH));
    ImGui::SetNextWindowPos(ImVec2(imgCX - initW * 0.5f, imgCY * 0.5f), ImGuiCond_FirstUseEver);

    ImGuiWindowFlags flags = ImGuiWindowFlags_NoCollapse;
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
        // ---- 显示相关 (显示+缩放+阴影+交互+语言) ----
        if (ImGui::BeginTabItem(_("显示"), nullptr,
            (s_forceTabSwitch && s_currentTab == SettingsTab::Display) ? ImGuiTabItemFlags_SetSelected : 0)) {
            if (!s_forceTabSwitch) s_currentTab = SettingsTab::Display;
            // 滑动条宽度=内容区50%
            float contentW = ImGui::GetWindowContentRegionMax().x - ImGui::GetWindowContentRegionMin().x;
            ImGui::PushItemWidth(contentW * 0.5f);
            ImGui::TextColored(ImVec4(0.6f,0.8f,1,1), _("显示"));
            configSliderInt(_("预加载数量"), &g_config.preloadCount, 0, 40);
            configSliderFloat(_("边距比例"), &g_config.fitMargin, 0.0f, 0.2f, "%.2f");
            configSliderInt(_("网格细分"), &g_config.meshDivisions, 0, 1024);
            configCheckbox(_("阴影开关"), &g_config.shadowEnabled);
            configSliderFloat(_("模糊半径"), &g_config.shadowBlur, 0.0f, 56.0f, "%.0f");
            configSliderFloat(_("不透明度"), &g_config.shadowOpacity, 0.0f, 0.72f, "%.2f");
            configSliderFloat(_("扩散范围"), &g_config.shadowSpread, 0.0f, 48.0f, "%.0f");
            configSliderInt(_("信息栏时长(ms)"), &g_config.infoBarDurationMs, 0, 2000);

            ImGui::Separator();
            ImGui::TextColored(ImVec4(0.6f,0.8f,1,1), _("缩放"));
            configSliderFloat(_("最小缩放"), &g_config.minScale, 0.0f, 0.2f, "%.2f");
            configSliderFloat(_("缩放速度"), &g_config.zoomSpeedFactor, 1.0f, 1.06f, "%.3f");
            configSliderFloat(_("键盘步进"), &g_config.keyboardZoomFactor, 1.0f, 1.4f, "%.2f");
            configSliderFloat(_("Ctrl缩放速度"), &g_config.ctrlZoomSpeed, 0.0f, 0.4f, "%.2f");
            configSliderFloat(_("动画时长"), &g_config.zoomAnimDuration, 0.0f, 0.3f, "%.2f");

            ImGui::Separator();
            ImGui::TextColored(ImVec4(0.6f,0.8f,1,1), _("交互"));
            configSliderInt(_("点击阈值(ms)"), &g_config.clickThresholdMs, 100, 900);
            configSliderFloat(_("拖拽阈值"), &g_config.dragThreshold, 1.0f, 5.0f, "%.0f");
            configSliderFloat(_("长按延迟(秒)"), &g_config.keyHoldDelay, 0.1f, 0.5f, "%.1f");
            configSliderFloat(_("连续切图速率"), &g_config.keyRepeatRate, 0.0f, 40.0f, "%.0f");
            configSliderInt(_("JPEG质量"), &g_config.jpegQuality, 90, 100);
            configSliderInt(_("面板高度"), &g_config.videoPanelHeight, 16, 48);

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
            ImGui::TextColored(ImVec4(0.6f,0.8f,1,1), _("布料"));
            configCheckbox(_("布料开关"), &g_config.clothEnabled);
            configSliderInt(_("布料网格"), &g_config.sbClothMeshDivisions, 8, 120);
            configSliderFloat(_("布料质量"), &g_config.sbClothMass, 0.01f, 0.55f, "%.3f");
            configSliderFloat(_("布料阻尼"), &g_config.sbClothDamping, 0.0f, 0.56f, "%.3f");
            configSliderFloat(_("布料刚度"), &g_config.sbClothStiffness, 0.6f, 1.0f, "%.2f");
            configSliderFloat(_("布料弹簧"), &g_config.sbClothSpringK, 0.0f, 1.32f, "%.3f");
            configSliderFloat(_("布料拖拽惯性"), &g_config.sbClothDragInfluence, 0.0f, 12.0f, "%.1f");

            ImGui::Separator();
            ImGui::TextColored(ImVec4(0.6f,0.8f,1,1), _("微风"));
            configCheckbox(_("微风开关"), &g_config.windEnabled);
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
            configCheckbox(_("MPV视频插件"), &g_config.mpvPluginEnabled);
            configCheckbox(_("OpenCV SR插件"), &g_config.opencvPluginEnabled);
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
                    ImGui::Text("OK");
                    ImGui::PopStyleColor();
                } else {
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.3f, 0.3f, 1));
                    ImGui::Text("FAIL");
                    ImGui::PopStyleColor();
                }
            }

            ImGui::Separator();
            ImGui::TextColored(ImVec4(0.6f,0.8f,1,1), _("插件API参考 v1"));
            ImGui::TextDisabled(_("供第三方开发者参考 —— 纯DLL插件，无需icc头文件"));

            // Scrollable API reference
            float availH = ImGui::GetContentRegionAvail().y - 30;
            ImGui::BeginChild("##PluginApiRef", ImVec2(0, std::max(200.0f, availH)), true);

            // --- Plugin entry point ---
            if (ImGui::CollapsingHeader(_("入口函数"), ImGuiTreeNodeFlags_DefaultOpen)) {
                ImGui::TextWrapped("const IccPluginApi* icc_plugin_get_api(void);");
                ImGui::BulletText("每个插件DLL必须导出此函数，返回静态 IccPluginApi 结构体指针");
                ImGui::BulletText("返回 NULL 表示初始化失败，插件将不会被加载");
            }

            // --- IccPluginApi ---
            if (ImGui::CollapsingHeader("IccPluginApi")) {
                ImGui::BeginChild("##api1", ImVec2(0, 180), true);
                ImGui::TextUnformatted(R"(typedef struct IccPluginApi {
  uint32_t version;         // = ICC_PLUGIN_API_VERSION (1)
  IccPluginCategory category; // 见下方分类表
  const char* name;          // 插件名 e.g. "my_plugin"
  const char* description;   // 插件描述
  bool (*init)(const IccHostApi* host);   // 初始化
  void (*shutdown)();                      // 卸载
  void (*update)(double curTime);          // 每帧调用(NULL=不需要)
  const void* funcs;          // 分类函数表指针
  void* reserved[8];          // 保留
}) IccPluginApi;)" );
                ImGui::EndChild();
            }

            // --- Categories ---
            if (ImGui::CollapsingHeader(_("插件分类"))) {
                ImGui::BulletText("ICC_CAT_VIDEO = 1    — 视频播放");
                ImGui::BulletText("ICC_CAT_IMAGE_PROC = 2 — 图像处理(SR/DNN)");
                ImGui::BulletText("ICC_CAT_UI = 3        — UI扩展");
                ImGui::BulletText("ICC_CAT_INPUT = 4     — 输入处理");
                ImGui::BulletText("ICC_CAT_SOFTBODY = 5  — 柔体物理");
                ImGui::BulletText("ICC_CAT_RENDERER = 6  — 渲染钩子");
                ImGui::BulletText("ICC_CAT_PYTHON = 7    — Python桥接");
                ImGui::BulletText("ICC_CAT_CUSTOM = 99   — 自定义");
            }

            // --- IccHostApi ---
            if (ImGui::CollapsingHeader("IccHostApi (_(宿主回调))")) {
                ImGui::TextWrapped("插件通过 init(host) 获得此结构体，可调用宿主所有功能");
                ImGui::BeginChild("##apihost", ImVec2(0, 400), true);
                ImGui::TextUnformatted(R"(// --- 配置读写 ---
config_get_string(key) / get_float / get_int / get_bool
config_set_float(key,val) / set_int / set_bool

// --- 查看器控制 ---
viewer_get_scale() / viewer_set_scale(s)
viewer_get_offset_x/y() / viewer_set_offset(x,y)
viewer_get_rotation() / viewer_set_rotation(rot)
viewer_get_screen_size(&w,&h) / get_image_size(&w,&h)
viewer_get_current_source() → 当前文件路径
viewer_navigate(delta)          → +1下一张,-1上一张

// --- 纹理操作 ---
get_texture_pixels(&w,&h) → 当前纹理RGBA(只读)
upload_texture(rgba,w,h)  → 上传纹理,返回ID
free_texture(id)           → 释放纹理

// --- 渲染 ---
get_render_fbo() → 当前FBO句柄
get_fbo_size(&w,&h)

// --- 视频控制 ---
video_play(path) / pause / resume / seek(sec)
video_position() / duration()
video_set_volume(vol)

// --- 柔体控制 ---
softbody_poke(x,y,strength) / reset / set_enabled(b)

// --- UI ---
ui_register_menu("label", callback, userdata)
ui_show_toast("text")
ui_register_draw(callback, userdata) ← 每帧ImGui回调

// --- 输入 ---
input_register(callback, userdata)
  callback(event_type,key,x,y,modifiers,userdata)
  event_type: 0=key_down 1=key_up 2=mouse_move
              3=mouse_down 4=mouse_up 5=wheel
input_inject_key(key,down) / inject_mouse(x,y,btn,down)
input_inject_wheel(delta)

// --- 日志 ---
log("fmt", ...)

// --- Python桥接 ---
python_exec(script) / exec_file(path)
python_eval(expr) → 返回值字符串
python_register_event("event_name")

// --- 窗口 ---
window_set_always_on_top(b) / set_opacity(alpha)
window_invalidate())" );
                ImGui::EndChild();
            }

            // --- Video plugin API ---
            if (ImGui::CollapsingHeader("IccVideoPluginFuncs (_(视频插件接口))")) {
                ImGui::TextWrapped("分类 ICC_CAT_VIDEO，funcs 指向此结构体");
                ImGui::BeginChild("##apivid", ImVec2(0, 200), true);
                ImGui::TextUnformatted(R"(create() → handle
destroy(handle)
init(handle, useDx11)
shutdown(handle)
load_file(handle, path, startTime, paused)
render_to_sw(handle, out, w, h)        → RGBA输出
render_to_fbo(handle, fbo, w, h)       → 渲染到FBO
is_ready / has_video / has_audio / first_frame_ready
file_changed / frame_w / frame_h
set_volume / volume / seek / seek_relative
set_speed / speed / toggle_pause / set_paused
is_paused / duration / position / set_loop / loop
track_count / track_info / set_sid / get_sid
set_aid / get_aid / audio_channels
set_audio_channels / audio_channel_mode)");
                ImGui::EndChild();
            }

            // --- Image proc plugin API ---
            if (ImGui::CollapsingHeader("IccImageProcPluginFuncs (_(图像处理插件接口))")) {
                ImGui::TextWrapped("分类 ICC_CAT_IMAGE_PROC，funcs 指向此结构体，用于SR/DNN/EDSR");
                ImGui::BeginChild("##apiimg", ImVec2(0, 180), true);
                ImGui::TextUnformatted(R"(init(modelPath, gpuDevice, tileSize, tileOverlap, memoryPct)
shutdown()
submit(cacheKey, rgba, texW, texH,
       regionX, regionY, regionW, regionH, srLevel, source)
submit_multilevel(cacheKey, prevKey,
                   rx, ry, rw, rh, srLevel, source)
has_result() / pop_result(out) / free_result(result)
has_cached(key) / pop_cached(key, out)
clear_cache_for_image(source) / clear_all_cache()
cache_size_bytes() / is_busy() / is_ready() / has_pending())");
                ImGui::EndChild();
            }

            // --- Minimal example ---
            if (ImGui::CollapsingHeader(_("最小示例插件"))) {
                ImGui::BeginChild("##apiex", ImVec2(0, 280), true);
                ImGui::TextUnformatted(R"(// my_plugin.c — 最小第三方插件
// 编译: cl /LD my_plugin.c /Fe:my_plugin.dll
#include "icc_plugin_api.h"  // 或手动定义结构体

static const IccHostApi* g_host = NULL;

static bool my_init(const IccHostApi* host) {
    g_host = host;
    host->log("[MyPlugin] loaded!");
    host->ui_show_toast("MyPlugin ready");
    return true;
}

static void my_shutdown() {
    g_host->log("[MyPlugin] unloaded");
}

static void my_update(double t) {
    // 每帧调用, 可读取/修改查看器状态
}

static IccPluginApi s_api = {
    .version = ICC_PLUGIN_API_VERSION,
    .category = ICC_CAT_CUSTOM,
    .name = "my_plugin",
    .description = "My third-party plugin",
    .init = my_init,
    .shutdown = my_shutdown,
    .update = my_update,
    .funcs = NULL,
};

__declspec(dllexport)
const IccPluginApi* icc_plugin_get_api(void) {
    return &s_api;
})");
                ImGui::EndChild();
            }

            ImGui::EndChild(); // ##PluginApiRef

            ImGui::Separator();
            ImGui::TextDisabled(_("插件由独立DLL提供，放于exe同目录plugins子目录"));
            ImGui::EndTabItem();
        }

        ImGui::EndTabBar();
    }
    ImGui::PopStyleColor(3);
    s_forceTabSwitch = false;  // one-shot consumed

    ImGui::TextDisabled(_("设置改变即时生效，Esc关闭"));

    ImGui::End();
}
