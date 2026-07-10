// ============================================================================
// icc — SR 集成管理器实现 (plugin-based, no direct OpenCV dependency)
// ============================================================================
#include "sr_manager.h"
#include "config.h"
#include "viewer.h"
#include "texture_cache.h"
#include "image_decoder.h"
#include "render_backend.h"
#include "plugins/plugin_host.h"
#include "log.h"

#ifdef _WIN32
#include <windows.h>
#endif

#include <algorithm>
#include <cmath>
#include <filesystem>

namespace fs = std::filesystem;

SRManager g_srManager;

// ---- 内部工具 ----
static std::string makeCacheKey(const std::string& imagePath, int x, int y, int w, int h, int level) {
    char buf[512];
    snprintf(buf, sizeof(buf), "%s_%d_%d_%d_%d_L%d", imagePath.c_str(), x, y, w, h, level);
    return buf;
}

/// 获取像素缓存中的RGBA指针（线程安全）
static bool getPixelData(const std::string& imagePath, uint8_t*& outPixels, int& outW, int& outH) {
    PixelData pd;
    {
        std::lock_guard<std::mutex> lk(g_pixelMutex);
        auto it = g_pixelCache.find(imagePath);
        if (it == g_pixelCache.end()) return false;
        pd = it->second;
    }
    if (!pd.pixels || pd.w <= 0 || pd.h <= 0) return false;
    outPixels = pd.pixels->data();
    outW = pd.w;
    outH = pd.h;
    return true;
}

/// 检查是否应该触发SR
static bool shouldTriggerSR(double curTime) {
    auto& v = g_viewer;
    auto& sr = g_srManager;
    if (!sr.enabled || !sr.engineReady) return false;
    if (v.isVideo || v.isAnimatedGif) return false;
    if (!v.dimsLoaded || !v.textureId) return false;
    if (v.isDragging || v.zoomAnimating || v.rotAnimating) return false;
    if ((int)std::round(v.rotation) % 90 != 0) return false;
    if (g_overlay.isDrawing || g_overlay.isDraggingPoint || g_overlay.isDraggingCurve) return false;

    double idleTime = curTime - sr.lastInteractionTime;
    if (idleTime < g_config.srIdleMs / 1000.0) return false;

    float fitRatio = v.baseW / (float)v.currentNaturalW;
    float actualZoom = fitRatio * v.scale;

    float dispW = v.baseW * v.scale;
    float dispH = v.baseH * v.scale;

    bool exceedsFullscreen150 = (dispW >= v.screenW * g_config.srTriggerZoomFullscreen ||
                                  dispH >= v.screenH * g_config.srTriggerZoomFullscreen);
    bool notExceedBut200 = (dispW < v.screenW && dispH < v.screenH &&
                             actualZoom >= g_config.srTriggerZoomSmall);

    return exceedsFullscreen150 || notExceedBut200;
}

/// 计算当前屏幕可见区域在源纹理中的像素坐标
static void calcVisibleRegion(int& outX, int& outY, int& outW, int& outH) {
    auto& v = g_viewer;
    int texW = v.currentTexW;
    int texH = v.currentTexH;

    float cx = v.screenW * 0.5f + v.offsetX;
    float cy = v.screenH * 0.5f + v.offsetY;

    float dispW = v.baseW * v.scale;
    float dispH = v.baseH * v.scale;

    float screenToTexX = texW / dispW;
    float screenToTexY = texH / dispH;

    float texOriginX = cx - dispW * 0.5f;
    float texOriginY = cy - dispH * 0.5f;

    float visTexX = -texOriginX * screenToTexX;
    float visTexY = -texOriginY * screenToTexY;
    float visTexW = v.screenW * screenToTexX;
    float visTexH = v.screenH * screenToTexY;

    int x0 = std::max(0, (int)visTexX);
    int y0 = std::max(0, (int)visTexY);
    int x1 = std::min(texW, (int)(visTexX + visTexW));
    int y1 = std::min(texH, (int)(visTexY + visTexH));

    outX = x0; outY = y0;
    outW = x1 - x0; outH = y1 - y0;
}

// ---- 公共接口 ----
bool isSRAvailable() {
    return plugins().srAvailable();
}

void initSRManager() {
    auto& sr = g_srManager;
    sr.enabled = g_config.srEnabled;

    if (!sr.enabled) {
        dbgPrint("[SR] 功能已禁用\n");
        return;
    }

    auto* srPlugin = plugins().sr();
    if (!srPlugin) {
        dbgPrint("[SR] SR插件未加载，功能禁用\n");
        sr.enabled = false;
        return;
    }

    // 解析模型路径
    fs::path modelPath = g_config.srModelPath;
    if (!modelPath.is_absolute()) {
        fs::path resolved;
#ifdef _WIN32
        char exePath[MAX_PATH];
        if (GetModuleFileNameA(nullptr, exePath, MAX_PATH) > 0) {
            fs::path exeDir = fs::path(exePath).parent_path();
            fs::path dir = exeDir;
            for (int i = 0; i < 4 && resolved.empty(); i++) {
                fs::path tryPath = dir / modelPath;
                if (fs::exists(tryPath)) resolved = tryPath;
                dir = dir.parent_path();
            }
        }
#endif
        if (resolved.empty()) {
            fs::path tryPath = fs::current_path() / modelPath;
            if (fs::exists(tryPath)) resolved = tryPath;
        }
        if (!resolved.empty()) modelPath = resolved;
    }

    if (!fs::exists(modelPath)) {
        dbgPrint("[SR] 模型文件不存在: %s\n", modelPath.string().c_str());
        sr.enabled = false;
        return;
    }

    sr.engineReady = srPlugin->init(modelPath.string().c_str(),
                                     g_config.srGpuDevice.c_str(),
                                     g_config.srTileSize,
                                     g_config.srTileOverlap,
                                     g_config.srMemoryPct);
    if (!sr.engineReady) {
        dbgPrint("[SR] 引擎初始化失败，SR功能禁用\n");
        sr.enabled = false;
    }
}

void shutdownSRManager() {
    auto& sr = g_srManager;
    if (sr.srState.srTexHandle != render::INVALID_TEX && render::g_backend) {
        render::g_backend->destroyTexture(sr.srState.srTexHandle);
        sr.srState.srTexHandle = render::INVALID_TEX;
    }
    auto* srPlugin = plugins().sr();
    if (srPlugin) srPlugin->shutdown();
}

void onImageChangedSR() {
    auto& sr = g_srManager;
    auto& v = g_viewer;

    if (sr.srState.srTexHandle != render::INVALID_TEX) {
        if (render::g_backend) render::g_backend->destroyTexture(sr.srState.srTexHandle);
        sr.srState.srTexHandle = render::INVALID_TEX;
    }

    if (sr.currentLevel > 0 && sr.originalTextureId) {
        v.textureId = sr.originalTextureId;
        v.baseW = sr.originalBaseW;
        v.baseH = sr.originalBaseH;
        v.currentTexW = sr.originalTexW;
        v.currentTexH = sr.originalTexH;
    }

    sr.currentLevel = 0;
    sr.srState = SRLevelState();
    sr.triggerPending = false;
    sr.originalTexHandle = render::INVALID_TEX;
    sr.originalTextureId = 0;
}

void notifySRInteraction(double curTime) {
    g_srManager.lastInteractionTime = curTime;
    g_srManager.triggerPending = false;
}

static void applySRResult(const SrPluginResult& result) {
    auto& sr = g_srManager;
    auto& v = g_viewer;

    if (!result.success || !result.rgbaPixels) return;

    // Create texture from RGBA pixels
    render::TexHandle newTex = render::g_backend->createTexture(result.rgbaPixels, result.w, result.h);
    if (newTex == render::INVALID_TEX) {
        dbgPrint("[SR] 创建纹理失败\n");
        return;
    }

    // Save original state (first SR only)
    if (sr.currentLevel == 0) {
        sr.originalTextureId = v.textureId;
        sr.originalBaseW = v.baseW;
        sr.originalBaseH = v.baseH;
        sr.originalTexW = v.currentTexW;
        sr.originalTexH = v.currentTexH;
    }

    // Destroy old SR texture (multi-level)
    if (sr.srState.srTexHandle != render::INVALID_TEX) {
        render::g_backend->destroyTexture(sr.srState.srTexHandle);
    }

    int visX, visY, visW, visH;
    calcVisibleRegion(visX, visY, visW, visH);

    int srW = result.w;
    int srH = result.h;

    sr.srState.level = sr.currentLevel;
    sr.srState.savedScale = v.scale;
    sr.srState.savedBaseW = v.baseW;
    sr.srState.savedBaseH = v.baseH;
    sr.srState.savedOffsetX = v.offsetX;
    sr.srState.savedOffsetY = v.offsetY;
    sr.srState.savedTexW = v.currentTexW;
    sr.srState.savedTexH = v.currentTexH;
    sr.srState.srTexHandle = newTex;
    sr.srState.srTexW = srW;
    sr.srState.srTexH = srH;
    sr.srState.cacheKey = result.cacheKey;

    sr.srState.uvX = (float)visX / v.currentTexW;
    sr.srState.uvY = (float)visY / v.currentTexH;
    sr.srState.uvW = (float)visW / v.currentTexW;
    sr.srState.uvH = (float)visH / v.currentTexH;

    // Update viewer state
    float visibleBaseW = v.baseW * (float)visW / v.currentTexW;
    float visibleBaseH = v.baseH * (float)visH / v.currentTexH;
    v.baseW = visibleBaseW * g_config.srScaleFactor;
    v.baseH = visibleBaseH * g_config.srScaleFactor;

    v.scale = v.scale / g_config.srScaleFactor;
    v.targetScale = v.scale;

    // Calculate offset to keep screen position
    float dispW_old = sr.srState.savedBaseW * sr.srState.savedScale;
    float dispH_old = sr.srState.savedBaseH * sr.srState.savedScale;
    float visCenterTexX = visX + visW * 0.5f;
    float visCenterTexY = visY + visH * 0.5f;
    float regionCenterScreenX = (visCenterTexX / sr.srState.savedTexW - 0.5f) * dispW_old;
    float regionCenterScreenY = (visCenterTexY / sr.srState.savedTexH - 0.5f) * dispH_old;
    float screenCenterX = v.screenW * 0.5f + sr.srState.savedOffsetX + regionCenterScreenX;
    float screenCenterY = v.screenH * 0.5f + sr.srState.savedOffsetY + regionCenterScreenY;

    v.offsetX = screenCenterX - v.screenW * 0.5f;
    v.offsetY = screenCenterY - v.screenH * 0.5f;

    v.textureId = (ImTextureID)(uintptr_t)newTex;
    v.currentTexW = srW;
    v.currentTexH = srH;
    v.imageDownsampled = false;

    sr.currentLevel++;
    sr.totalUpscales++;
    v.needsUpdate = true;

    dbgPrint("[SR] 级别 %d 应用: %dx%d scale=%.2f offset=(%.0f,%.0f)\n",
             sr.currentLevel, srW, srH, v.scale, v.offsetX, v.offsetY);
}

void updateSR(double curTime) {
    auto& sr = g_srManager;
    if (!sr.enabled || !sr.engineReady) return;
    if (g_viewer.isVideo || g_viewer.isAnimatedGif) return;

    auto* srPlugin = plugins().sr();
    if (!srPlugin) return;

    // 1. Check for completed results
    while (srPlugin->has_result()) {
        SrPluginResult result;
        memset(&result, 0, sizeof(result));
        if (srPlugin->pop_result(&result) && result.success) {
            applySRResult(result);
        }
        srPlugin->free_result(&result);
    }

    // 2. Check trigger for new SR
    if (!srPlugin->is_busy() && !srPlugin->has_pending()) {
        if (shouldTriggerSR(curTime)) {
            auto& v = g_viewer;

            int visX, visY, visW, visH;
            calcVisibleRegion(visX, visY, visW, visH);

            if (visW >= 16 && visH >= 16) {
                std::string baseKey = (sr.currentLevel > 0)
                    ? (sr.srState.cacheKey + "_sr")
                    : v.currentSource;
                std::string cacheKey = makeCacheKey(baseKey, visX, visY, visW, visH, sr.currentLevel);

                // Check cache
                if (srPlugin->has_cached(cacheKey.c_str())) {
                    SrPluginResult cached;
                    memset(&cached, 0, sizeof(cached));
                    if (srPlugin->pop_cached(cacheKey.c_str(), &cached) && cached.success) {
                        applySRResult(cached);
                        dbgPrint("[SR] 命中缓存: %s\n", cacheKey.c_str());
                    }
                    srPlugin->free_result(&cached);
                } else {
                    if (sr.currentLevel > 0) {
                        // Multi-level: use previous SR result
                        srPlugin->submit_multilevel(cacheKey.c_str(),
                            sr.srState.cacheKey.c_str(),
                            visX, visY, visW, visH,
                            sr.currentLevel, v.currentSource.c_str());
                    } else {
                        // Level-0: get RGBA pixels from pixel cache
                        uint8_t* rgbaPixels = nullptr;
                        int texW = 0, texH = 0;
                        if (getPixelData(v.currentSource, rgbaPixels, texW, texH)) {
                            srPlugin->submit(cacheKey.c_str(),
                                rgbaPixels, texW, texH,
                                visX, visY, visW, visH,
                                sr.currentLevel, v.currentSource.c_str());
                        } else {
                            dbgPrint("[SR] 无法获取像素数据\n");
                        }
                    }
                    sr.lastInteractionTime = curTime;
                    dbgPrint("[SR] 提交请求: %s 区域=(%d,%d,%d,%d) 级别=%d\n",
                             cacheKey.c_str(), visX, visY, visW, visH, sr.currentLevel);
                }
            }
        }
    }
}

bool isSRActive() {
    return g_srManager.currentLevel > 0;
}

float getEffectiveScale() {
    if (!isSRActive()) return g_viewer.scale;
    return g_viewer.scale * std::pow((float)g_config.srScaleFactor, (float)g_srManager.currentLevel);
}
