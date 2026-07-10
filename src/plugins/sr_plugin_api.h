#pragma once
// ============================================================================
// icc SR Plugin API — C interface for EDSR super-resolution
// Plugin DLL (icc_sr_plugin.dll) implements these functions.
// Main app loads them via LoadLibrary + GetProcAddress.
// ============================================================================
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---- Result struct ----
typedef struct {
    char     cacheKey[512];
    uint8_t* rgbaPixels;   // RGBA uint8 (ready for GPU texture upload)
                             // Caller must free with sr_plugin_free_result()
    int      w;
    int      h;
    int      srLevel;
    bool     success;
} SrPluginResult;

// ---- Lifecycle ----
bool sr_plugin_init(const char* modelPath, const char* gpuDevice,
                    int tileSize, int tileOverlap, int memoryPct);
void sr_plugin_shutdown();

// ---- Async requests ----

// Level-0 request: submit from raw RGBA pixels (from main app's pixel cache)
// The plugin handles RGBA→BGR conversion, region extraction, and inference.
void sr_plugin_submit(const char* cacheKey,
                      const uint8_t* rgbaPixels, int texW, int texH,
                      int regionX, int regionY, int regionW, int regionH,
                      int srLevel, const char* imageSource);

// Multi-level request: submit from previous SR result (stored internally by plugin)
// prevCacheKey identifies the previous SR result to extract from.
void sr_plugin_submit_multilevel(const char* cacheKey, const char* prevCacheKey,
                                 int regionX, int regionY, int regionW, int regionH,
                                 int srLevel, const char* imageSource);

// ---- Results ----
bool sr_plugin_has_result();
bool sr_plugin_pop_result(SrPluginResult* out);
void sr_plugin_free_result(SrPluginResult* r);

// ---- Cache ----
bool sr_plugin_has_cached(const char* key);
bool sr_plugin_pop_cached(const char* key, SrPluginResult* out);
void sr_plugin_clear_cache_for_image(const char* imageSource);
void sr_plugin_clear_all_cache();
size_t sr_plugin_cache_size_bytes();

// ---- State ----
bool sr_plugin_is_busy();
bool sr_plugin_is_ready();
bool sr_plugin_has_pending();

#ifdef __cplusplus
}
#endif
