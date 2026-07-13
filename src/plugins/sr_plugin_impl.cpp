// ============================================================================
// icc SR Plugin Implementation — wraps SREngine with C API
// This file is compiled into icc_sr_plugin.dll
// ============================================================================
#include "sr_plugin_api.h"
#include "../sr_engine.h"

#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>

#include <cstring>
#include <mutex>
#include <unordered_map>
#include <string>

// ---- Internal: store SR pixel results for multi-level access ----
struct CachedPixels {
    cv::Mat bgr;   // BGR uint8
};

static std::mutex s_pixelCacheMutex;
static std::unordered_map<std::string, CachedPixels> s_pixelCache;

// ---- Helper: fill SrPluginResult from cv::Mat ----
static void fillResult(SrPluginResult* out, const std::string& key,
                       const cv::Mat& bgr, int srLevel) {
    memset(out, 0, sizeof(*out));
    strncpy(out->cacheKey, key.c_str(), sizeof(out->cacheKey) - 1);

    // Convert BGR → RGBA
    cv::Mat rgba;
    cv::cvtColor(bgr, rgba, cv::COLOR_BGR2RGBA);

    out->w = rgba.cols;
    out->h = rgba.rows;
    out->srLevel = srLevel;
    out->success = !rgba.empty();

    // Allocate and copy pixels
    size_t sz = (size_t)rgba.cols * rgba.rows * 4;
    out->rgbaPixels = (uint8_t*)malloc(sz);
    if (out->rgbaPixels && out->success) {
        memcpy(out->rgbaPixels, rgba.data, sz);
    }
}

// ============================================================================
// C API Implementation
// ============================================================================

extern "C" {

bool sr_plugin_init(const char* modelPath, const char* gpuDevice,
                    int tileSize, int tileOverlap, int memoryPct) {
    auto& engine = SREngine::instance();
    engine.setMemoryPct(memoryPct);
    return engine.init(modelPath, gpuDevice, tileSize, tileOverlap);
}

void sr_plugin_shutdown() {
    {
        std::lock_guard<std::mutex> lk(s_pixelCacheMutex);
        s_pixelCache.clear();
    }
    SREngine::instance().shutdown();
}

void sr_plugin_submit(const char* cacheKey,
                      const uint8_t* rgbaPixels, int texW, int texH,
                      int regionX, int regionY, int regionW, int regionH,
                      int srLevel, const char* imageSource) {
    if (!rgbaPixels || texW <= 0 || texH <= 0) return;

    // Clamp region
    int rx = std::max(0, std::min(regionX, texW - 1));
    int ry = std::max(0, std::min(regionY, texH - 1));
    int rw = std::min(regionW, texW - rx);
    int rh = std::min(regionH, texH - ry);
    if (rw < 8 || rh < 8) return;

    // Create RGBA Mat wrapping the input pixels
    cv::Mat rgba(texH, texW, CV_8UC4, (void*)rgbaPixels);
    // Extract region
    cv::Mat region = rgba(cv::Rect(rx, ry, rw, rh)).clone();
    // Convert to BGR
    cv::Mat bgr;
    cv::cvtColor(region, bgr, cv::COLOR_RGBA2BGR);

    // Submit to engine
    SRRequest req;
    req.cacheKey = cacheKey;
    req.inputRegion = bgr;
    req.srLevel = srLevel;
    req.srcX = rx;
    req.srcY = ry;
    req.srcW = rw;
    req.srcH = rh;
    req.imageSource = imageSource ? imageSource : "";
    SREngine::instance().submitRequest(req);
}

void sr_plugin_submit_multilevel(const char* cacheKey, const char* prevCacheKey,
                                 int regionX, int regionY, int regionW, int regionH,
                                 int srLevel, const char* imageSource) {
    // Get previous SR result from pixel cache
    cv::Mat prevBgr;
    {
        std::lock_guard<std::mutex> lk(s_pixelCacheMutex);
        auto it = s_pixelCache.find(prevCacheKey ? prevCacheKey : "");
        if (it == s_pixelCache.end()) return;
        prevBgr = it->second.bgr;
    }
    if (prevBgr.empty()) return;

    // Clamp region to previous result dimensions
    int rx = std::max(0, std::min(regionX, prevBgr.cols - 1));
    int ry = std::max(0, std::min(regionY, prevBgr.rows - 1));
    int rw = std::min(regionW, prevBgr.cols - rx);
    int rh = std::min(regionH, prevBgr.rows - ry);
    if (rw < 8 || rh < 8) return;

    // Extract region from previous SR result
    cv::Mat region = prevBgr(cv::Rect(rx, ry, rw, rh)).clone();

    // Submit to engine
    SRRequest req;
    req.cacheKey = cacheKey;
    req.inputRegion = region;
    req.srLevel = srLevel;
    req.srcX = rx;
    req.srcY = ry;
    req.srcW = rw;
    req.srcH = rh;
    req.imageSource = imageSource ? imageSource : "";
    SREngine::instance().submitRequest(req);
}

bool sr_plugin_has_result() {
    return SREngine::instance().hasResult();
}

bool sr_plugin_pop_result(SrPluginResult* out) {
    if (!out) return false;
    SRResult result = SREngine::instance().popResult();
    if (!result.success || result.output.empty()) {
        memset(out, 0, sizeof(*out));
        return false;
    }

    fillResult(out, result.cacheKey, result.output, result.srLevel);

    // Store in pixel cache for multi-level access
    {
        std::lock_guard<std::mutex> lk(s_pixelCacheMutex);
        CachedPixels cp;
        cp.bgr = result.output;
        s_pixelCache[result.cacheKey] = std::move(cp);
    }

    return true;
}

void sr_plugin_free_result(SrPluginResult* r) {
    if (r && r->rgbaPixels) {
        free(r->rgbaPixels);
        r->rgbaPixels = nullptr;
    }
}

bool sr_plugin_has_cached(const char* key) {
    return SREngine::instance().hasCached(key ? key : "");
}

bool sr_plugin_pop_cached(const char* key, SrPluginResult* out) {
    if (!out || !key) return false;
    const cv::Mat* cached = SREngine::instance().getCached(key);
    if (!cached || cached->empty()) return false;

    fillResult(out, key, *cached, 0);

    // Also store in pixel cache
    {
        std::lock_guard<std::mutex> lk(s_pixelCacheMutex);
        CachedPixels cp;
        cp.bgr = cached->clone();
        s_pixelCache[key] = std::move(cp);
    }

    return true;
}

void sr_plugin_clear_cache_for_image(const char* imageSource) {
    SREngine::instance().clearCacheForImage(imageSource ? imageSource : "");
}

void sr_plugin_clear_all_cache() {
    {
        std::lock_guard<std::mutex> lk(s_pixelCacheMutex);
        s_pixelCache.clear();
    }
    SREngine::instance().clearAllCache();
}

size_t sr_plugin_cache_size_bytes() {
    return SREngine::instance().cacheSizeBytes();
}

bool sr_plugin_is_busy() {
    return SREngine::instance().isBusy();
}

bool sr_plugin_is_ready() {
    return SREngine::instance().isReady();
}

bool sr_plugin_has_pending() {
    return SREngine::instance().hasPending();
}

} // extern "C"

// ============================================================================
// Standard icc Plugin API — icc_plugin_get_api()
// ============================================================================
#include "icc_plugin_api.h"

static const IccHostApi* s_hostApi = nullptr;

// Wrap legacy functions to standard void* interface
static bool std_ip_init(const char* modelPath, const char* gpuDevice,
                        int tileSize, int tileOverlap, int memoryPct) {
    return sr_plugin_init(modelPath, gpuDevice, tileSize, tileOverlap, memoryPct);
}
static void std_ip_shutdown() { sr_plugin_shutdown(); }
static void std_ip_submit(const char* key, const uint8_t* px, int tw, int th,
                          int rx, int ry, int rw, int rh, int lvl, const char* src) {
    sr_plugin_submit(key, px, tw, th, rx, ry, rw, rh, lvl, src);
}
static void std_ip_submit_ml(const char* key, const char* prevKey,
                             int rx, int ry, int rw, int rh, int lvl, const char* src) {
    sr_plugin_submit_multilevel(key, prevKey, rx, ry, rw, rh, lvl, src);
}
static bool std_ip_has_result() { return sr_plugin_has_result(); }
static bool std_ip_pop_result(void* out) { return sr_plugin_pop_result((SrPluginResult*)out); }
static void std_ip_free_result(void* r) { sr_plugin_free_result((SrPluginResult*)r); }
static bool std_ip_has_cached(const char* key) { return sr_plugin_has_cached(key); }
static bool std_ip_pop_cached(const char* key, void* out) { return sr_plugin_pop_cached(key, (SrPluginResult*)out); }
static void std_ip_clear_for(const char* src) { sr_plugin_clear_cache_for_image(src); }
static void std_ip_clear_all() { sr_plugin_clear_all_cache(); }
static size_t std_ip_cache_bytes() { return sr_plugin_cache_size_bytes(); }
static bool std_ip_is_busy() { return sr_plugin_is_busy(); }
static bool std_ip_is_ready() { return sr_plugin_is_ready(); }
static bool std_ip_has_pending() { return sr_plugin_has_pending(); }

static IccImageProcPluginFuncs s_imgProcFuncs = {
    std_ip_init, std_ip_shutdown,
    std_ip_submit, std_ip_submit_ml,
    std_ip_has_result, std_ip_pop_result, std_ip_free_result,
    std_ip_has_cached, std_ip_pop_cached,
    std_ip_clear_for, std_ip_clear_all, std_ip_cache_bytes,
    std_ip_is_busy, std_ip_is_ready, std_ip_has_pending
};

static bool std_plugin_init(const IccHostApi* host) {
    s_hostApi = host;
    return true;
}
static void std_plugin_shutdown() { s_hostApi = nullptr; }
static void std_plugin_update(double curTime) {}

static IccPluginApi s_pluginApi = {
    ICC_PLUGIN_API_VERSION,
    ICC_CAT_IMAGE_PROC,
    "opencv_sr",
    "OpenCV DNN/EDSR super-resolution plugin (CUDA support)",
    std_plugin_init, std_plugin_shutdown, std_plugin_update,
    &s_imgProcFuncs,
    {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr}
};

extern "C" const IccPluginApi* icc_plugin_get_api(void) {
    return &s_pluginApi;
}
