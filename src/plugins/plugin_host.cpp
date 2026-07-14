// ============================================================================
// icc Plugin Host — Standard plugin loading + legacy compatibility
// ============================================================================
#include "plugin_host.h"
#include "../log.h"
#include "../config.h"
#include "../viewer.h"
#include "../gl_helpers.h"
#include "../texture_cache.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <cstring>
#include <filesystem>
#include <fstream>

namespace fs = std::filesystem;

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
    if (strcmp(key, "keyHoldDelay") == 0) return g_config.keyHoldDelay;
    if (strcmp(key, "keyRepeatRate") == 0) return g_config.keyRepeatRate;
    if (strcmp(key, "rmbHoldDuration") == 0) return g_config.rmbHoldDuration;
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
    return 0.0f;
}
static int cb_config_get_int(const char* key) {
    if (strcmp(key, "preloadCount") == 0) return g_config.preloadCount;
    if (strcmp(key, "clickThresholdMs") == 0) return g_config.clickThresholdMs;
    if (strcmp(key, "infoBarDurationMs") == 0) return g_config.infoBarDurationMs;
    if (strcmp(key, "jpegQuality") == 0) return g_config.jpegQuality;
    if (strcmp(key, "videoPanelHeight") == 0) return g_config.videoPanelHeight;
    if (strcmp(key, "bezierControlPoints") == 0) return g_config.bezierControlPoints;
    if (strcmp(key, "physicsFps") == 0) return g_config.physicsFps;
    if (strcmp(key, "sbMeshDivisions") == 0) return g_config.sbMeshDivisions;
    if (strcmp(key, "meshDivisions") == 0) return g_config.meshDivisions;
    if (strcmp(key, "sbIterations") == 0) return g_config.sbIterations;
    if (strcmp(key, "sbCollisionIterations") == 0) return g_config.sbCollisionIterations;
    if (strcmp(key, "sbClothMeshDivisions") == 0) return g_config.sbClothMeshDivisions;
    return 0;
}
static bool cb_config_get_bool(const char* key) {
    if (strcmp(key, "shadowEnabled") == 0) return g_config.shadowEnabled;
    if (strcmp(key, "alwaysOnTop") == 0) return g_config.alwaysOnTop;
    if (strcmp(key, "vsync") == 0) return g_config.vsync;
    if (strcmp(key, "sbEnabled") == 0) return g_config.sbEnabled;
    if (strcmp(key, "clothEnabled") == 0) return g_config.clothEnabled;
    if (strcmp(key, "windEnabled") == 0) return g_config.windEnabled;
    if (strcmp(key, "mpvPluginEnabled") == 0) return g_config.mpvPluginEnabled;
    return false;
}
static void cb_config_set_float(const char* key, float val) {
    // Runtime config mutation — to be wired in task 6
}
static void cb_config_set_int(const char* key, int val) {
}
static void cb_config_set_bool(const char* key, bool val) {
}

// Viewer callbacks
static float cb_viewer_get_scale() { return g_viewer.scale; }
static void  cb_viewer_set_scale(float s) { g_viewer.targetScale = s; g_viewer.zoomAnimating = true; }
static float cb_viewer_get_offset_x() { return g_viewer.offsetX; }
static float cb_viewer_get_offset_y() { return g_viewer.offsetY; }
static void  cb_viewer_set_offset(float x, float y) { g_viewer.offsetX = x; g_viewer.offsetY = y; g_viewer.needsUpdate = true; }
static int   cb_viewer_get_rotation() { return g_viewer.rotation; }
static void  cb_viewer_set_rotation(int r) { g_viewer.rotation = r; g_viewer.needsUpdate = true; }
static void  cb_viewer_get_screen_size(int* w, int* h) { *w = (int)g_viewer.screenW; *h = (int)g_viewer.screenH; }
static void  cb_viewer_get_image_size(int* w, int* h) { *w = g_viewer.currentNaturalW; *h = g_viewer.currentNaturalH; }
static const char* cb_viewer_get_current_source() { return g_viewer.currentSource.c_str(); }
static void  cb_viewer_navigate(int delta) {
    int idx = g_viewer.images.currentIndex() + delta;
    if (idx >= 0 && idx < (int)g_viewer.images.size()) {
        // Will be handled by main loop
    }
}

// Texture callbacks
static const uint8_t* cb_get_texture_pixels(int* w, int* h) {
    if (w) *w = g_fboW;
    if (h) *h = g_fboH;
    return g_pixelBuffer;
}
static unsigned int cb_upload_texture(const uint8_t* rgba, int w, int h) {
    // TODO: implement via GL/DX11 texture creation
    return 0;
}
static void cb_free_texture(unsigned int id) {
    // TODO: implement
}

// Render hooks
static unsigned int cb_get_render_fbo() { return 0; }
static void cb_get_fbo_size(int* w, int* h) { *w = g_fboW; *h = g_fboH; }

// Video control
static void cb_video_play(const char* path) {}
static void cb_video_pause() {
    if (g_viewer.videoPlayer) g_viewer.videoPlayer->setPaused(true);
}
static void cb_video_resume() {
    if (g_viewer.videoPlayer) g_viewer.videoPlayer->setPaused(false);
}
static void cb_video_seek(double s) {
    if (g_viewer.videoPlayer) g_viewer.videoPlayer->seek(s);
}
static double cb_video_position() {
    return g_viewer.videoPlayer ? g_viewer.videoPlayer->position() : 0;
}
static double cb_video_duration() {
    return g_viewer.videoPlayer ? g_viewer.videoPlayer->duration() : 0;
}
static void cb_video_set_volume(int vol) {
    g_viewer.videoVolume = vol;
    if (g_viewer.videoPlayer) g_viewer.videoPlayer->setVolume(vol);
}

// Soft body
static void cb_softbody_poke(float x, float y, float strength) {}
static void cb_softbody_reset() {}
static void cb_softbody_set_enabled(bool enabled) {
    g_config.sbEnabled = enabled;
}

// UI hooks
static void cb_ui_register_menu(const char* label, void(*callback)(void*), void* userdata) {
    PluginHost::MenuItem item;
    item.label = label;
    item.callback = [callback, userdata]() { callback(userdata); };
    PluginHost::instance().menuItems().push_back(item);
}
static void cb_ui_show_toast(const char* text) {
    g_viewer.showToast(text);
}
static void cb_ui_register_draw(void(*callback)(void*), void* userdata) {
    PluginHost::instance().registerUIDraw(callback, userdata);
}

// Input hooks
static void cb_input_register(bool(*callback)(int,int,int,int,int,void*), void* userdata) {
    PluginHost::instance().registerInput(callback, userdata);
}
static void cb_input_inject_key(int key, bool down) {}
static void cb_input_inject_mouse(int x, int y, int button, bool down) {}
static void cb_input_inject_wheel(int delta) {}

// Logging
static void cb_log(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    char buf[4096];
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    dbgPrint("[Plugin] %s", buf);
}

// Python bridge — stub for now (will be implemented in python bridge)
static int cb_python_exec(const char* script) {
    return PluginHost::instance().pythonExec(script);
}
static int cb_python_exec_file(const char* path) {
    return PluginHost::instance().pythonExecFile(path);
}
static const char* cb_python_eval(const char* expr) {
    return PluginHost::instance().pythonEval(expr);
}
static void cb_python_register_event(const char* event_name) {}

// Window
static void cb_window_set_always_on_top(bool on_top) { g_config.alwaysOnTop = on_top; }
static void cb_window_set_opacity(float alpha) {}
static void cb_window_invalidate() { g_viewer.needsUpdate = true; }

// ============================================================================
// High-level UI drawing callbacks (v2) — wrap ImGui for plugin use
// Must be called within broadcastUIDraw (inside ImGui frame)
// ============================================================================
#include "imgui.h"

// Window flags: 1=NoResize, 2=NoCollapse, 4=NoMove, 8=AlwaysAutoResize, 16=NoScrollbar
static ImGuiWindowFlags decodeWinFlags(int flags) {
    ImGuiWindowFlags f = 0;
    if (flags & 1) f |= ImGuiWindowFlags_NoResize;
    if (flags & 2) f |= ImGuiWindowFlags_NoCollapse;
    if (flags & 4) f |= ImGuiWindowFlags_NoMove;
    if (flags & 8) f |= ImGuiWindowFlags_AlwaysAutoResize;
    if (flags & 16) f |= ImGuiWindowFlags_NoScrollbar;
    return f;
}

static bool cb_ui_begin(const char* title, float x, float y, float w, float h, int flags) {
    // 参照设置窗口: 位置用FirstUseEver, 大小用Appearing, 有大小约束
    if (x >= 0 && y >= 0) ImGui::SetNextWindowPos(ImVec2(x, y), ImGuiCond_FirstUseEver);
    if (w > 0 && h > 0) {
        ImGui::SetNextWindowSize(ImVec2(w, h), ImGuiCond_Appearing);
        ImGui::SetNextWindowSizeConstraints(ImVec2(200, 150), ImVec2(4096, 4096));
    }
    return ImGui::Begin(title, nullptr, decodeWinFlags(flags));
}
static void cb_ui_end() { ImGui::End(); }
static void cb_ui_text(const char* text) { ImGui::TextUnformatted(text); }
static void cb_ui_text_colored(float r, float g, float b, float a, const char* text) {
    ImGui::TextColored(ImVec4(r, g, b, a), "%s", text);
}
static bool cb_ui_button(const char* label) { return ImGui::Button(label); }
static void cb_ui_separator() { ImGui::Separator(); }
static void cb_ui_progress(float frac) { ImGui::ProgressBar(frac); }
static bool cb_ui_checkbox(const char* label, bool* v) { return ImGui::Checkbox(label, v); }
static bool cb_ui_slider_float(const char* label, float* v, float min, float max) {
    return ImGui::SliderFloat(label, v, min, max);
}
static bool cb_ui_slider_int(const char* label, int* v, int min, int max) {
    return ImGui::SliderInt(label, v, min, max);
}
static float cb_ui_get_time() { return (float)ImGui::GetTime(); }

// ---- v3: plugin interop ----
static const void* cb_find_plugin_funcs(int category) {
    auto* p = PluginHost::instance().findByCategory((IccPluginCategory)category);
    if (!p || !p->api) return nullptr;
    return p->api->funcs;
}
static const char* cb_get_plugin_name(int category) {
    auto* p = PluginHost::instance().findByCategory((IccPluginCategory)category);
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
    // 单实例检测(killExistingInstance)检查 icc_plugin_busy 属性跳过杀进程
    extern HWND g_hwnd;
    if (!g_hwnd) return;
    if (enabled) {
        SetPropW(g_hwnd, L"icc_plugin_busy", (HANDLE)1);
        dbgPrint("[Plugin] busy state ON: %s\n", name ? name : "?");
    } else {
        RemovePropW(g_hwnd, L"icc_plugin_busy");
        dbgPrint("[Plugin] busy state OFF: %s\n", name ? name : "?");
    }
#endif
}

// ============================================================================
// PluginHost implementation
// ============================================================================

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
    m_hostApi = std::make_unique<IccHostApi>();
    m_hostApi->version = ICC_PLUGIN_API_VERSION;
    m_hostApi->config_get_string = cb_config_get_string;
    m_hostApi->config_get_float = cb_config_get_float;
    m_hostApi->config_get_int = cb_config_get_int;
    m_hostApi->config_get_bool = cb_config_get_bool;
    m_hostApi->config_set_float = cb_config_set_float;
    m_hostApi->config_set_int = cb_config_set_int;
    m_hostApi->config_set_bool = cb_config_set_bool;
    m_hostApi->viewer_get_scale = cb_viewer_get_scale;
    m_hostApi->viewer_set_scale = cb_viewer_set_scale;
    m_hostApi->viewer_get_offset_x = cb_viewer_get_offset_x;
    m_hostApi->viewer_get_offset_y = cb_viewer_get_offset_y;
    m_hostApi->viewer_set_offset = cb_viewer_set_offset;
    m_hostApi->viewer_get_rotation = cb_viewer_get_rotation;
    m_hostApi->viewer_set_rotation = cb_viewer_set_rotation;
    m_hostApi->viewer_get_screen_size = cb_viewer_get_screen_size;
    m_hostApi->viewer_get_image_size = cb_viewer_get_image_size;
    m_hostApi->viewer_get_current_source = cb_viewer_get_current_source;
    m_hostApi->viewer_navigate = cb_viewer_navigate;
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
    m_hostApi->ui_show_toast = cb_ui_show_toast;
    m_hostApi->ui_register_draw = cb_ui_register_draw;
    m_hostApi->input_register = cb_input_register;
    m_hostApi->input_inject_key = cb_input_inject_key;
    m_hostApi->input_inject_mouse = cb_input_inject_mouse;
    m_hostApi->input_inject_wheel = cb_input_inject_wheel;
    m_hostApi->log = cb_log;
    m_hostApi->python_exec = cb_python_exec;
    m_hostApi->python_exec_file = cb_python_exec_file;
    m_hostApi->python_eval = cb_python_eval;
    m_hostApi->python_register_event = cb_python_register_event;
    m_hostApi->window_set_always_on_top = cb_window_set_always_on_top;
    m_hostApi->window_set_opacity = cb_window_set_opacity;
    m_hostApi->window_invalidate = cb_window_invalidate;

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

    // v3 plugin interop
    m_hostApi->find_plugin_funcs = cb_find_plugin_funcs;
    m_hostApi->get_plugin_name = cb_get_plugin_name;
    m_hostApi->get_original_pixels = cb_get_original_pixels;
    m_hostApi->set_busy_state = cb_set_busy_state;
}

// ============================================================================
// Plugin scanning
// ============================================================================

static std::string getExeDir() {
#ifdef _WIN32
    char path[MAX_PATH];
    if (GetModuleFileNameA(nullptr, path, MAX_PATH) > 0) {
        return std::string(fs::path(path).parent_path().string());
    }
#endif
    return ".";
}

void PluginHost::scanPlugins(const std::string& dir) {
    namespace fs = std::filesystem;
    if (!fs::exists(dir)) return;

#ifdef _WIN32
    // Ensure DLL search includes the plugin directory for dependency resolution
    SetDllDirectoryA(dir.c_str());
#endif

    for (auto& entry : fs::directory_iterator(dir)) {
        if (!entry.is_regular_file()) continue;
        auto ext = entry.path().extension().string();
        // Convert to lowercase
        std::string extLower;
        for (char c : ext) extLower += (char)tolower(c);

        if (extLower != ".dll") continue;

        std::string name = entry.path().filename().string();

        // Skip runtime dependency DLLs
        if (name.find("libmpv") != std::string::npos) continue;

        // Check if name starts with "icc_"
        if (name.find("icc_") != 0) continue;

        loadStandardPlugin(entry.path().string());
    }
}

// Scan plugins directory recursively (up to 2 levels deep)
// Level 0 = dir itself, Level 1 = dir's subdirectories
void PluginHost::scanPluginsRecursive(const std::string& dir, int maxDepth) {
    namespace fs = std::filesystem;
    if (!fs::exists(dir)) return;

    // Scan DLLs in this directory
    scanPlugins(dir);

    if (maxDepth <= 0) return;

    // Recurse into subdirectories
    for (auto& entry : fs::directory_iterator(dir)) {
        if (entry.is_directory()) {
            scanPluginsRecursive(entry.path().string(), maxDepth - 1);
        }
    }
}

bool PluginHost::loadStandardPlugin(const std::string& path) {
#ifdef _WIN32
    HMODULE dll = LoadLibraryA(path.c_str());
    if (!dll) {
        DWORD err = GetLastError();
        dbgPrint("[Plugin] Failed to load %s (GetLastError=%lu)\n", path.c_str(), err);
        if (err == 126) { // ERROR_MOD_NOT_FOUND
            dbgPrint("[Plugin] → Missing dependency DLL.\n");
        } else if (err == 193) { // ERROR_BAD_EXE_FORMAT
            dbgPrint("[Plugin] → Bad DLL format (32/64-bit mismatch?).\n");
        }
        return false;
    }

    // Find entry point
    typedef const IccPluginApi* (*GetApiFn)();
    auto getApi = (GetApiFn)GetProcAddress(dll, "icc_plugin_get_api");
    if (!getApi) {
        dbgPrint("[Plugin] %s: missing icc_plugin_get_api export, not a standard plugin\n",
                 fs::path(path).filename().string().c_str());
        FreeLibrary(dll);
        return false;
    }

    const IccPluginApi* api = getApi();
    if (!api || api->version != ICC_PLUGIN_API_VERSION) {
        dbgPrint("[Plugin] %s: API version mismatch (got %u, expected %d)\n",
                 fs::path(path).filename().string().c_str(),
                 api ? api->version : 0, ICC_PLUGIN_API_VERSION);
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
    p.name = api->name ? api->name : fs::path(path).stem().string();
    p.description = api->description ? api->description : "";
    p.category = api->category;
    p.api = api;
    p.dllHandle = dll;
    p.initialized = ok;

    dbgPrint("[Plugin] Loaded: %s (%s) [%d] %s\n",
             p.name.c_str(), p.description.c_str(), (int)p.category,
             ok ? "OK" : "INIT FAILED");

    m_plugins.push_back(std::move(p));

    // If it's a video plugin, capture its funcs and bridge to legacy table
    if (api->category == ICC_CAT_VIDEO && api->funcs) {
        const auto* vf = static_cast<const IccVideoPluginFuncs*>(api->funcs);
        m_videoFuncs = std::make_unique<IccVideoPluginFuncs>(*vf);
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
        BRIDGE_FN(render_to_fbo);
        BRIDGE_FN(render_to_sw);
        BRIDGE_FN(is_ready);
        BRIDGE_FN(has_video);
        BRIDGE_FN(has_audio);
        BRIDGE_FN(first_frame_ready);
        BRIDGE_FN(file_changed);
        BRIDGE_FN(frame_w);
        BRIDGE_FN(frame_h);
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
        BRIDGE_FN(track_count);
        BRIDGE_FN(track_info);
        BRIDGE_FN(set_sid);
        BRIDGE_FN(get_sid);
        BRIDGE_FN(set_aid);
        BRIDGE_FN(get_aid);
        BRIDGE_FN(audio_channels);
        BRIDGE_FN(set_audio_channels);
        BRIDGE_FN(audio_channel_mode);
        #undef BRIDGE_FN
        m_mpvDll = dll;  // Keep DLL handle for cleanup
        // Immediately set loaded flags — don't wait for async thread continuation
        m_mpvLoaded.store(true, std::memory_order_release);
        m_mpvLoading.store(false, std::memory_order_release);
        m_mpvFailed.store(false, std::memory_order_release);
        dbgPrint("[Plugin] Video plugin registered + legacy bridge: %s\n", p.name.c_str());
    }

    // Image processing plugin
    if (api->category == ICC_CAT_IMAGE_PROC && api->funcs) {
        const auto* ipf = static_cast<const IccImageProcPluginFuncs*>(api->funcs);
        m_imgProcFuncs = std::make_unique<IccImageProcPluginFuncs>(*ipf);
        dbgPrint("[Plugin] Image processing plugin registered: %s\n", p.name.c_str());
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
// Python bridge (basic embedding)
// ============================================================================

void PluginHost::initPython() {
    // Python is NOT loaded by main exe — it's a plugin's responsibility.
    // icc main exe must NOT depend on Python DLLs to avoid startup overhead.
    m_pythonInitialized = false;
}

int PluginHost::pythonExec(const char* script) {
    // TODO: implement via PyRun_SimpleString
    dbgPrint("[Plugin] pythonExec: %s\n", script);
    return 0;
}

int PluginHost::pythonExecFile(const char* path) {
    dbgPrint("[Plugin] pythonExecFile: %s\n", path);
    return 0;
}

const char* PluginHost::pythonEval(const char* expr) {
    m_pythonResult = "";
    return m_pythonResult.c_str();
}

// ============================================================================
// Update / event broadcast
// ============================================================================

void PluginHost::update(double curTime) {
    for (auto& p : m_plugins) {
        if (p.initialized && p.api && p.api->update) {
            p.api->update(curTime);
        }
    }
}

void PluginHost::broadcastInputEvent(int eventType, int key, int x, int y, int modifiers) {
    for (auto& cb : m_inputCallbacks) {
        if (cb.callback(eventType, key, x, y, modifiers, cb.userdata)) {
            break;  // Plugin consumed the event
        }
    }
}

void PluginHost::broadcastUIDraw() {
    for (auto& cb : m_uiDrawCallbacks) {
        cb.callback(cb.userdata);
    }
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

const LoadedPlugin* PluginHost::findByCategory(IccPluginCategory cat) const {
    for (auto& p : m_plugins) {
        if (p.category == cat && p.initialized) return &p;
    }
    return nullptr;
}

const IccVideoPluginFuncs* PluginHost::videoFuncs() const {
    return m_videoFuncs.get();
}

const IccImageProcPluginFuncs* PluginHost::imageProcFuncs() const {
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
    int waited = 0;
    while (m_mpvLoading.load(std::memory_order_acquire) && waited < timeoutMs) {
        Sleep(10); waited += 10;
    }
    return m_mpvLoaded.load(std::memory_order_acquire);
}

// ============================================================================
// Load / Unload — ALL plugin loading is async, never blocks startup
// ============================================================================

bool PluginHost::load(bool mpvEnabled) {
    dbgPrint("[Plugin] Starting async plugin loading (non-blocking)\n");

    m_pluginsScanning.store(true, std::memory_order_release);

    if (mpvEnabled) {
        m_mpvLoading.store(true, std::memory_order_release);
    }

    m_scanThread = std::thread([this, mpvEnabled]() {
        std::string exeDir = getExeDir();

        // 1. Scan exe directory (top-level DLLs)
        scanPlugins(exeDir);

        // 2. Scan plugins/ subdirectory recursively (2 levels: plugins/ + plugins/*/)
        std::string pluginsDir = exeDir + "\\plugins";
        scanPluginsRecursive(pluginsDir, 1);

        m_pluginsScanning.store(false, std::memory_order_release);

        // 3. Python bridge (non-blocking: just probe DLL availability)
        initPython();
    });
    m_scanThread.detach();

    return true;
}

void PluginHost::unload() {
#ifdef _WIN32
    // Wait for async scanning to finish
    while (m_pluginsScanning.load(std::memory_order_acquire)) Sleep(1);
    while (m_mpvLoading.load(std::memory_order_acquire)) Sleep(1);

    // Shutdown standard plugins
    for (auto& p : m_plugins) {
        if (p.initialized && p.api && p.api->shutdown) {
            p.api->shutdown();
        }
        if (p.dllHandle) FreeLibrary((HMODULE)p.dllHandle);
    }
    m_plugins.clear();

    m_mpvLoaded.store(false, std::memory_order_release);
    m_mpvFailed.store(false, std::memory_order_release);
    m_videoFuncs.reset();
    m_imgProcFuncs.reset();
}

void PluginHost::toggleMpv(bool enabled) {
    std::string exeDir = getExeDir();
    if (enabled && !mpvAvailable()) {
        // Re-scan all plugin locations
        scanPlugins(exeDir);
        std::string pluginsDir = exeDir + "\\plugins";
        scanPluginsRecursive(pluginsDir, 1);
    } else if (!enabled && mpvAvailable()) {
        // 清除图片列表中的视频
        for (int i = (int)g_viewer.images.size() - 1; i >= 0; i--) {
            if (ImageList::isVideoFile(g_viewer.images.entry(i).path)) {
                g_viewer.images.removeAt(i);
            }
        }
        // Unload mpv plugin
        for (auto it = m_plugins.begin(); it != m_plugins.end(); ) {
            if (it->category == ICC_CAT_VIDEO) {
                if (it->initialized && it->api && it->api->shutdown)
                    it->api->shutdown();
                if (it->dllHandle) FreeLibrary((HMODULE)it->dllHandle);
                it = m_plugins.erase(it);
            } else { ++it; }
        }
        if (m_mpvDll) { FreeLibrary((HMODULE)m_mpvDll); m_mpvDll = nullptr; }
        m_videoFuncs.reset();
        m_videoHandle = nullptr;
        m_mpvLoaded.store(false, std::memory_order_release);
    }
}

#endif
