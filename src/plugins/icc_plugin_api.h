// ============================================================================
// icc Plugin API v1 — Standard Third-Party Plugin Interface
//
// Design principles:
// 1. Pure DLL — no headers needed by plugin developers
// 2. Plugin exports ONE function: icc_plugin_get_api() returning a struct
// 3. Host provides an IccHostApi struct to the plugin for callbacks
// 4. ABI stable via explicit C interface + version field
//
// Plugin lifecycle:
//   1. Host LoadLibrary(plugin.dll)
//   2. Host calls icc_plugin_get_api() → gets IccPluginApi struct
//   3. Host calls api->init(hostApi) → plugin receives host callbacks
//   4. Host calls api->update() each frame (optional)
//   5. Host calls api->shutdown() on unload
//
// Plugin categories (set via api->category field after init):
//   video, image_processing, ui, input, softbody, renderer, custom
// ============================================================================
#pragma once
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// ============================================================================
// API Version
// ============================================================================
#define ICC_PLUGIN_API_VERSION 3

// Plugin categories
typedef enum {
    ICC_CAT_UNKNOWN      = 0,
    ICC_CAT_VIDEO        = 1,   // Video playback (like mpv)
    ICC_CAT_IMAGE_PROC   = 2,   // Image processing (like OpenCV/SR)
    ICC_CAT_UI           = 3,   // UI elements (menus, panels, overlays)
    ICC_CAT_INPUT        = 4,   // Input handling (keyboard/mouse hooks)
    ICC_CAT_SOFTBODY     = 5,   // Soft body physics
    ICC_CAT_RENDERER     = 6,   // Custom rendering hooks
    ICC_CAT_PYTHON       = 7,   // Python script bridge
    ICC_CAT_CUSTOM       = 99,  // Custom functionality
} IccPluginCategory;

// ============================================================================
// Host API — callbacks the plugin can call to control icc
// ============================================================================
typedef struct IccHostApi {
    uint32_t version;

    // ---- Config access ----
    // Get config value as string/float/int/bool by key name
    const char* (*config_get_string)(const char* key);
    float       (*config_get_float)(const char* key);
    int         (*config_get_int)(const char* key);
    bool        (*config_get_bool)(const char* key);
    // Set config value at runtime (hot reload)
    void        (*config_set_float)(const char* key, float val);
    void        (*config_set_int)(const char* key, int val);
    void        (*config_set_bool)(const char* key, bool val);

    // ---- Viewer / Display state ----
    float (*viewer_get_scale)();
    void  (*viewer_set_scale)(float s);
    float (*viewer_get_offset_x)();
    float (*viewer_get_offset_y)();
    void  (*viewer_set_offset)(float x, float y);
    int   (*viewer_get_rotation)();
    void  (*viewer_set_rotation)(int rot);
    void  (*viewer_get_screen_size)(int* w, int* h);
    void  (*viewer_get_image_size)(int* w, int* h);
    const char* (*viewer_get_current_source)();
    void  (*viewer_navigate)(int delta);  // +1 next, -1 prev

    // ---- Texture access ----
    // Returns current texture pixel data (RGBA, CPU-side)
    // Caller must NOT free; valid until next frame.
    const uint8_t* (*get_texture_pixels)(int* w, int* h);
    // Upload pixels as texture, returns texture id
    unsigned int   (*upload_texture)(const uint8_t* rgba, int w, int h);
    void           (*free_texture)(unsigned int id);

    // ---- Rendering hooks ----
    // Get current FBO for rendering
    unsigned int (*get_render_fbo)();
    // Get FBO dimensions
    void (*get_fbo_size)(int* w, int* h);

    // ---- Video control (if video plugin exists) ----
    void (*video_play)(const char* path);
    void (*video_pause)();
    void (*video_resume)();
    void (*video_seek)(double seconds);
    double (*video_position)();
    double (*video_duration)();
    void (*video_set_volume)(int vol);

    // ---- Soft body control ----
    void (*softbody_poke)(float x, float y, float strength);
    void (*softbody_reset)();
    void (*softbody_set_enabled)(bool enabled);

    // ---- UI hooks ----
    // Register a menu item shown in right-click context menu
    void (*ui_register_menu)(const char* label, void (*callback)(void*), void* userdata);
    // Show a toast message
    void (*ui_show_toast)(const char* text);
    // Register ImGui draw callback (called every frame during UI pass)
    void (*ui_register_draw)(void (*callback)(void*), void* userdata);

    // ---- Input hooks ----
    // Register keyboard/mouse event callback
    // callback receives: event_type, key, x, y, modifiers
    // event_type: 0=key_down, 1=key_up, 2=mouse_move, 3=mouse_down, 4=mouse_up, 5=wheel
    void (*input_register)(bool (*callback)(int event_type, int key, int x, int y, int modifiers, void*), void* userdata);
    // Simulate input (inject events)
    void (*input_inject_key)(int key, bool down);
    void (*input_inject_mouse)(int x, int y, int button, bool down);
    void (*input_inject_wheel)(int delta);

    // ---- Logging ----
    void (*log)(const char* fmt, ...);

    // ---- Python bridge ----
    // Execute a Python script string, returns 0 on success
    int  (*python_exec)(const char* script);
    // Execute a Python file, returns 0 on success
    int  (*python_exec_file)(const char* path);
    // Get a Python value as string
    const char* (*python_eval)(const char* expression);
    // Register a Python callback for an event name
    void (*python_register_event)(const char* event_name);

    // ---- Window control ----
    void (*window_set_always_on_top)(bool on_top);
    void (*window_set_opacity)(float alpha);
    void (*window_invalidate)();  // Force redraw

    // ---- High-level UI drawing (v2 additions) ----
    // These allow plugins to draw simple UI without linking ImGui.
    // Must be called inside a ui_register_draw callback.
    // Window flags bitmask: 1=NoResize, 2=NoCollapse, 4=NoMove, 8=AlwaysAutoResize
    bool  (*ui_begin)(const char* title, float x, float y, float w, float h, int flags);
    void  (*ui_end)();
    void  (*ui_text)(const char* text);
    void  (*ui_text_colored)(float r, float g, float b, float a, const char* text);
    bool  (*ui_button)(const char* label);
    void  (*ui_separator)();
    void  (*ui_progress)(float fraction);  // 0.0 ~ 1.0
    bool  (*ui_checkbox)(const char* label, bool* v);
    bool  (*ui_slider_float)(const char* label, float* v, float min, float max);
    bool  (*ui_slider_int)(const char* label, int* v, int min, int max);
    float (*ui_get_time)();  // current ImGui time

    // ---- v3 additions: plugin interop ----
    // Find another plugin's function table by category.
    const void* (*find_plugin_funcs)(int category);
    const char* (*get_plugin_name)(int category);
    // Get current image's original pixels (from decode cache, NOT FBO)
    const uint8_t* (*get_original_pixels)(int* w, int* h);
    // Set process busy state (prevents single-instance kill, enables background join on exit)
    // name: identifier string, enables: true=busy/false=idle
    void (*set_busy_state)(const char* name, bool enabled);

} IccHostApi;

// ============================================================================
// Plugin API — functions the plugin must implement
// ============================================================================
typedef struct IccPluginApi {
    uint32_t version;
    IccPluginCategory category;

    // Plugin name (e.g. "mpv_player", "opencv_sr", "my_plugin")
    const char* name;
    // Plugin description
    const char* description;

    // Lifecycle
    bool (*init)(const IccHostApi* host);
    void (*shutdown)();
    // Called every frame (optional, can be NULL)
    void (*update)(double curTime);

    // ---- Category-specific function pointer table ----
    // The host interprets these based on category:
    //
    // ICC_CAT_VIDEO: cast to IccVideoPluginFuncs*
    // ICC_CAT_IMAGE_PROC: cast to IccImageProcPluginFuncs*
    // others: currently unused, set to NULL
    const void* funcs;

    // Reserved for future use
    void* reserved[8];

} IccPluginApi;

// ============================================================================
// Category-specific function tables
// ============================================================================

// ---- Video plugin functions ----
typedef struct IccVideoPluginFuncs {
    void*  (*create)();
    void   (*destroy)(void* handle);
    bool   (*init)(void* handle, bool useDx11);
    void   (*shutdown)(void* handle);
    bool   (*load_file)(void* handle, const char* path, double startTime, bool paused);
    bool   (*render_to_sw)(void* handle, uint8_t* out, int w, int h);
    bool   (*render_to_fbo)(void* handle, unsigned int fbo, int w, int h);
    bool   (*is_ready)(void* handle);
    bool   (*has_video)(void* handle);
    bool   (*has_audio)(void* handle);
    bool   (*first_frame_ready)(void* handle);
    bool   (*file_changed)(void* handle);
    int    (*frame_w)(void* handle);
    int    (*frame_h)(void* handle);
    void   (*set_volume)(void* handle, int vol);
    int    (*volume)(void* handle);
    void   (*seek)(void* handle, double seconds);
    void   (*seek_relative)(void* handle, double delta);
    void   (*set_speed)(void* handle, double speed);
    double (*speed)(void* handle);
    void   (*toggle_pause)(void* handle);
    void   (*set_paused)(void* handle, bool paused);
    bool   (*is_paused)(void* handle);
    double (*duration)(void* handle);
    double (*position)(void* handle);
    void   (*set_loop)(void* handle, bool loop);
    bool   (*loop)(void* handle);
    int    (*track_count)(void* handle);
    bool   (*track_info)(void* handle, int idx,
                         char* type, int type_sz, int* id,
                         char* title, int title_sz, char* lang, int lang_sz, bool* selected);
    void   (*set_sid)(void* handle, int id);
    int    (*get_sid)(void* handle);
    void   (*set_aid)(void* handle, int id);
    int    (*get_aid)(void* handle);
    int    (*audio_channels)(void* handle);
    void   (*set_audio_channels)(void* handle, const char* mode);
    void   (*audio_channel_mode)(void* handle, char* buf, int sz);
} IccVideoPluginFuncs;

// ---- Image processing plugin functions ----
typedef struct IccImageProcPluginFuncs {
    bool   (*init)(const char* modelPath, const char* gpuDevice,
                   int tileSize, int tileOverlap, int memoryPct);
    void   (*shutdown)();
    void   (*submit)(const char* cacheKey,
                     const uint8_t* rgbaPixels, int texW, int texH,
                     int regionX, int regionY, int regionW, int regionH,
                     int srLevel, const char* imageSource);
    void   (*submit_multilevel)(const char* cacheKey, const char* prevCacheKey,
                                int regionX, int regionY, int regionW, int regionH,
                                int srLevel, const char* imageSource);
    bool   (*has_result)();
    bool   (*pop_result)(void* out);   // out = SrPluginResult-compatible struct
    void   (*free_result)(void* result);
    bool   (*has_cached)(const char* key);
    bool   (*pop_cached)(const char* key, void* out);
    void   (*clear_cache_for_image)(const char* imageSource);
    void   (*clear_all_cache)();
    size_t (*cache_size_bytes)();
    bool   (*is_busy)();
    bool   (*is_ready)();
    bool   (*has_pending)();

    // ---- v3: image analysis (OpenCV-powered, callable from host without OpenCV) ----
    // Analyze SR result quality by comparing original region with upscaled result.
    // origRgba: original image RGBA pixels (full texture)
    // srRgba: SR result RGBA pixels
    // regionX/Y/W/H: the region in origRgba that was upscaled
    // Returns analysis text in outBuf (JSON-like key=value pairs).
    // Returns true on success.
    bool (*analyze_compare)(const uint8_t* origRgba, int origW, int origH,
                            const uint8_t* srRgba, int srW, int srH,
                            int regionX, int regionY, int regionW, int regionH,
                            char* outBuf, int outBufSize);
} IccImageProcPluginFuncs;

// ============================================================================
// Entry point: Every plugin DLL must export this function
// Returns pointer to static IccPluginApi struct, or NULL on failure
// ============================================================================
const IccPluginApi* icc_plugin_get_api(void);

#ifdef __cplusplus
}
#endif
