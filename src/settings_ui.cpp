// ============================================================================
// icc Settings UI Implementation
// ============================================================================
#include "settings_ui.h"
#include "viewer.h"
#include "i18n.h"
#include "keybind_system.h"
#include "plugins/plugin_host.h"
#include "log.h"

#include <nlohmann/json.hpp>
#include <imgui.h>
#include <algorithm>
#include <fstream>
#include <filesystem>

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

// ============================================================================
// Load / Save icc.json
// ============================================================================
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
        // Save key bindings too
        keybinds().saveToJson(s_jsonPath);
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
bool isSettingsOpen() { return s_settingsOpen; }
void openSettings() { s_settingsOpen = true; }
void closeSettings() { s_settingsOpen = false; }
void toggleSettings() { s_settingsOpen = !s_settingsOpen; }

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
    if (ImGui::BeginPopup("##ContextMenu")) {
        s_contextMenuOpen = true;
        if (ImGui::MenuItem(_("设置"), "F1")) {
            openSettings();
            ImGui::CloseCurrentPopup();
        }
        ImGui::Separator();
        if (ImGui::MenuItem(_("下一张"), "→")) {
            int idx = g_viewer.images.currentIndex() + 1;
            if (idx < (int)g_viewer.images.size()) {
                g_viewer.images.setCurrentIndex(idx);
                g_viewer.needsUpdate = true;
            }
            ImGui::CloseCurrentPopup();
        }
        if (ImGui::MenuItem(_("上一张"), "←")) {
            int idx = g_viewer.images.currentIndex() - 1;
            if (idx >= 0) {
                g_viewer.images.setCurrentIndex(idx);
                g_viewer.needsUpdate = true;
            }
            ImGui::CloseCurrentPopup();
        }
        ImGui::Separator();
        if (ImGui::MenuItem(_("旋转90度"), "R")) {
            extern void rotateBy90(float degrees);
            rotateBy90(90.0f);
            ImGui::CloseCurrentPopup();
        }
        ImGui::Separator();
        if (ImGui::MenuItem(_("退出程序"), "Esc")) {
            g_viewer.shouldExit = true;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    } else {
        s_contextMenuOpen = false;
    }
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

    auto& v = g_viewer;
    // Window size: responsive, centered
    float winW = std::min(900.0f, v.screenW * 0.8f);
    float winH = std::min(600.0f, v.screenH * 0.8f);
    ImGui::SetNextWindowSize(ImVec2(winW, winH), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowPos(ImVec2(v.screenW * 0.1f, v.screenH * 0.1f), ImGuiCond_FirstUseEver);

    ImGuiWindowFlags flags = ImGuiWindowFlags_NoCollapse;
    ImGui::Begin(_("设置"), &s_settingsOpen, flags);

    // Tab bar — 4 tabs only
    if (ImGui::BeginTabBar("##SettingsTabs")) {
        // ---- 显示相关 (显示+缩放+阴影+交互+语言) ----
        if (ImGui::BeginTabItem(_("显示"))) {
            s_currentTab = SettingsTab::Display;
            ImGui::BeginChild("##DisplayScroll", ImVec2(0, 0), false, ImGuiWindowFlags_AlwaysVerticalScrollbar);
            ImGui::TextColored(ImVec4(0.6f,0.8f,1,1), _("显示"));
            configSliderInt(_("预加载数量"), &g_config.preloadCount, 0, 100);
            configSliderFloat(_("边距比例"), &g_config.fitMargin, 0.0f, 0.5f, "%.2f");
            configSliderInt(_("网格细分"), &g_config.meshDivisions, 32, 1024);
            configCheckbox(_("阴影开关"), &g_config.shadowEnabled);
            configSliderFloat(_("模糊半径"), &g_config.shadowBlur, 0.0f, 100.0f, "%.0f");
            configSliderFloat(_("不透明度"), &g_config.shadowOpacity, 0.0f, 1.0f, "%.2f");
            configSliderFloat(_("扩散范围"), &g_config.shadowSpread, 0.0f, 100.0f, "%.0f");
            configSliderInt(_("信息栏时长(ms)"), &g_config.infoBarDurationMs, 0, 5000);

            ImGui::Separator();
            ImGui::TextColored(ImVec4(0.6f,0.8f,1,1), _("缩放"));
            configSliderFloat(_("最小缩放"), &g_config.minScale, 0.01f, 1.0f, "%.2f");
            configSliderFloat(_("缩放速度"), &g_config.zoomSpeedFactor, 1.0f, 1.2f, "%.3f");
            configSliderFloat(_("滚轮步进"), &g_config.wheelZoomFactor, 1.01f, 3.0f, "%.2f");
            configSliderFloat(_("键盘步进"), &g_config.keyboardZoomFactor, 1.01f, 3.0f, "%.2f");
            configSliderFloat(_("Ctrl缩放速度"), &g_config.ctrlZoomSpeed, 0.05f, 1.0f, "%.2f");
            configSliderFloat(_("动画时长"), &g_config.zoomAnimDuration, 0.0f, 1.0f, "%.2f");

            ImGui::Separator();
            ImGui::TextColored(ImVec4(0.6f,0.8f,1,1), _("交互"));
            configSliderInt(_("点击阈值(ms)"), &g_config.clickThresholdMs, 100, 2000);
            configSliderFloat(_("拖拽阈值"), &g_config.dragThreshold, 1.0f, 20.0f, "%.0f");
            configSliderFloat(_("长按延迟(秒)"), &g_config.keyHoldDelay, 0.1f, 2.0f, "%.1f");
            configSliderFloat(_("连续切图速率"), &g_config.keyRepeatRate, 1.0f, 60.0f, "%.0f");
            configSliderInt(_("JPEG质量"), &g_config.jpegQuality, 1, 100);
            configSliderInt(_("面板高度"), &g_config.videoPanelHeight, 16, 128);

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
            ImGui::EndChild();
            ImGui::EndTabItem();
        }

        // ---- 物理相关 (柔体+布料+微风) ----
        if (ImGui::BeginTabItem(_("物理"))) {
            s_currentTab = SettingsTab::Physics;
            ImGui::BeginChild("##PhysicsScroll", ImVec2(0, 0), false, ImGuiWindowFlags_AlwaysVerticalScrollbar);
            ImGui::TextColored(ImVec4(0.6f,0.8f,1,1), _("柔体"));
            configCheckbox(_("柔体开关"), &g_config.sbEnabled);
            configSliderFloat(_("重力加速度"), &g_config.sbGravity, 0.0f, 30.0f, "%.1f");
            configSliderInt(_("物理帧率"), &g_config.physicsFps, 30, 300);
            configSliderFloat(_("物理缩放"), &g_config.sbScale, 0.01f, 1.0f, "%.3f");
            configSliderFloat(_("柔体质量"), &g_config.sbMass, 1.0f, 200.0f, "%.0f");
            configSliderInt(_("柔体网格"), &g_config.sbMeshDivisions, 16, 512);
            configSliderInt(_("约束迭代"), &g_config.sbIterations, 1, 16);
            configSliderFloat(_("阻尼比"), &g_config.sbDamping, 0.0f, 1.0f, "%.3f");
            configSliderFloat(_("刚度"), &g_config.sbStiffness, 0.0f, 1.0f, "%.2f");
            configSliderFloat(_("弹簧刚度"), &g_config.sbSpringK, 0.0f, 2.0f, "%.3f");
            configSliderFloat(_("穹顶高度"), &g_config.sbDomeHeight, 0.0f, 0.2f, "%.3f");
            configSliderInt(_("碰撞迭代"), &g_config.sbCollisionIterations, 0, 10);

            ImGui::Separator();
            ImGui::TextColored(ImVec4(0.6f,0.8f,1,1), _("布料"));
            configCheckbox(_("布料开关"), &g_config.clothEnabled);
            configSliderInt(_("布料网格"), &g_config.sbClothMeshDivisions, 8, 128);
            configSliderFloat(_("布料质量"), &g_config.sbClothMass, 0.01f, 5.0f, "%.3f");
            configSliderFloat(_("布料阻尼"), &g_config.sbClothDamping, 0.0f, 1.0f, "%.3f");
            configSliderFloat(_("布料刚度"), &g_config.sbClothStiffness, 0.0f, 1.0f, "%.2f");
            configSliderFloat(_("布料弹簧"), &g_config.sbClothSpringK, 0.0f, 5.0f, "%.3f");
            configSliderFloat(_("布料拖拽惯性"), &g_config.sbClothDragInfluence, 0.0f, 20.0f, "%.1f");

            ImGui::Separator();
            ImGui::TextColored(ImVec4(0.6f,0.8f,1,1), _("微风"));
            configCheckbox(_("微风开关"), &g_config.windEnabled);
            configSliderFloat(_("间隔最小(秒)"), &g_config.windIntervalMin, 0.0f, 5.0f, "%.1f");
            configSliderFloat(_("间隔最大(秒)"), &g_config.windIntervalMax, 0.0f, 10.0f, "%.1f");
            configSliderFloat(_("力度最小"), &g_config.windForceMin, 0.0f, 0.01f, "%.5f");
            configSliderFloat(_("力度最大"), &g_config.windForceMax, 0.0f, 0.01f, "%.5f");
            configSliderFloat(_("持续时间(秒)"), &g_config.windDuration, 0.1f, 5.0f, "%.1f");
            configSliderFloat(_("方向"), &g_config.windDirection, 0.0f, 12.0f, "%.0f");
            ImGui::EndChild();
            ImGui::EndTabItem();
        }

        // ---- 键鼠设置 ----
        if (ImGui::BeginTabItem(_("键鼠设置"))) {
            s_currentTab = SettingsTab::Input;
            keybinds().renderTab();
            ImGui::EndTabItem();
        }

        // ---- 插件相关 ----
        if (ImGui::BeginTabItem(_("插件"))) {
            s_currentTab = SettingsTab::Plugins;
            configCheckbox(_("MPV视频插件"), &g_config.mpvPluginEnabled);
            configCheckbox(_("OpenCV SR插件"), &g_config.opencvPluginEnabled);
            ImGui::Separator();
            ImGui::TextDisabled(_("插件由独立DLL提供，放于exe同目录"));
            ImGui::Separator();
            ImGui::TextColored(ImVec4(0.6f,0.8f,1,1), _("已加载插件"));
            for (auto& p : plugins().plugins()) {
                ImGui::Text(" %s (%s) %s", p.name.c_str(), p.description.c_str(),
                           p.initialized ? "✅" : "❌");
            }
            ImGui::TextDisabled("MPV(legacy): %s", plugins().mpvAvailable() ? "✅" : "⏳");
            ImGui::EndTabItem();
        }

        ImGui::EndTabBar();
    }

    ImGui::Separator();

    // Bottom buttons
    if (ImGui::Button(_("关闭"), ImVec2(120, 0))) {
        closeSettings();
    }
    ImGui::SameLine();
    if (ImGui::Button(_("应用"), ImVec2(120, 0))) {
        settingsSave();
        v.needsUpdate = true;
    }

    ImGui::SameLine();
    ImGui::TextDisabled(_("设置改变即时生效，关闭后自动保存"));

    // Auto-save after 30 frames of no interaction
    static int s_lastFrameCount = 0;
    if (ImGui::IsAnyItemActive()) {
        s_lastFrameCount = ImGui::GetFrameCount();
    }
    if (s_lastFrameCount > 0 && ImGui::GetFrameCount() - s_lastFrameCount > 30) {
        settingsSave();
        v.needsUpdate = true;
        s_lastFrameCount = 0;
    }

    ImGui::End();
}
